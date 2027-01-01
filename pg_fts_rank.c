/*-------------------------------------------------------------------------
 *
 * pg_fts_rank.c
 *		BM25 / BM25F relevance scoring for pg_fts.
 *
 * Stage 4 of pg_fts.  Implements the Okapi BM25 score of a document against a
 * query.  BM25 needs corpus statistics that an ftsdoc alone does not carry:
 * the document count N, the average document length avgdl, and per-term
 * document frequency df.  The bm25 index access method maintains these (in its
 * metapage and dictionary), and the index scan paths score index-only; this
 * file computes the score from statistics supplied by the caller, which also
 * validates the scoring math by sequential scan and reproduces reference
 * scores (Lucene/bm25s) for conformance testing.
 *
 * Score:
 *	 score(D,Q) = sum_t IDF(t) * ( f(t,D)*(k1+1) )
 *							  / ( f(t,D) + k1*(1 - b + b*|D|/avgdl) )
 * with the Lucene-style IDF:
 *	 IDF(t) = ln(1 + (N - df + 0.5) / (df + 0.5))
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  pg_fts_rank.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "pg_fts.h"
#include "catalog/pg_type.h"
#include "utils/array.h"
#include "utils/builtins.h"

#define BM25_DEFAULT_K1		1.2
#define BM25_DEFAULT_B		0.75

/* IDF / scoring variants (matching common implementations) */
typedef enum BM25Variant
{
	BM25_LUCENE = 0,			/* ln(1 + (N-df+0.5)/(df+0.5)); always >= 0 */
	BM25_ROBERTSON,				/* classic ln((N-df+0.5)/(df+0.5)); can be < 0 */
	BM25_ATIRE,					/* ln(N/df) */
	BM25_BM25PLUS,				/* Lucene IDF + delta floor on tf term */
	BM25_BM25L					/* rank_bm25 BM25L: delta shift on the
								 * length-normalized tf (helps long docs) */
}			BM25Variant;

#define BM25PLUS_DELTA		1.0
#define BM25L_DELTA			0.5

static double
bm25_idf(BM25Variant v, double N, double df)
{
	if (df < 1.0)
		df = 1.0;
	if (df > N)
		df = N;

	switch (v)
	{
		case BM25_ROBERTSON:
			return log((N - df + 0.5) / (df + 0.5));
		case BM25_ATIRE:
			return log(N / df);
		case BM25_BM25L:
			/* rank_bm25 BM25L IDF: ln((N+1)/(df+0.5)) */
			return log((N + 1.0) / (df + 0.5));
		case BM25_LUCENE:
		case BM25_BM25PLUS:
		default:
			return log(1.0 + (N - df + 0.5) / (df + 0.5));
	}
}

/*
 * Collect the term operands referenced by a query, one entry per occurrence in
 * query order.  Operators are ignored and duplicates are NOT removed (so
 * 'alpha | alpha' yields two entries and scores alpha twice) -- BM25 sums over
 * the query's terms present in the document, regardless of the boolean
 * structure (matching Lucene, which scores the disjunction of query terms).
 */
int
fts_query_terms(FtsQuery q, const char ***terms_out, int **lens_out)
{
	const char **terms;
	int		   *lens;
	int			n = 0;
	uint32		i;

	terms = (const char **) palloc(q->nitems * sizeof(char *));
	lens = (int *) palloc(q->nitems * sizeof(int));

	for (i = 0; i < q->nitems; i++)
	{
		FtsQueryItem *it = &q->items[i];

		if (it->type == FTS_QI_VAL)
		{
			terms[n] = FTS_QUERY_ITEMTEXT(q, it);
			lens[n] = it->termlen;
			n++;
		}
	}
	*terms_out = terms;
	*lens_out = lens;
	return n;
}

/*
 * fts_bm25_score -- core scorer.
 *
 * dfs may be NULL, in which case every term is treated as having df = 1 (as if
 * it were rare); this yields a usable ranking when true df is unavailable.
 * When dfs is provided it holds ndfs entries, one per query term occurrence in
 * the order fts_query_terms() returns them; a term past the end of a short
 * array is treated as df = 1, like a NULL dfs (CHANGELOG 1.14.3).
 */
static double
fts_bm25_score(FtsDoc doc, FtsQuery q, double N, double avgdl,
			   const double *dfs, int ndfs, double k1, double b,
			   BM25Variant variant)
{
	const char **terms;
	int		   *lens;
	int			nterms;
	int			i;
	double		score = 0.0;
	double		dl = (double) doc->doclen;

	if (avgdl <= 0.0)
		avgdl = 1.0;

	nterms = fts_query_terms(q, &terms, &lens);

	for (i = 0; i < nterms; i++)
	{
		FtsTermEntry *e = fts_doc_lookup(doc, terms[i], lens[i]);
		double		tf;
		double		df;
		double		idf;
		double		norm;
		double		sat;

		if (e == NULL)
			continue;			/* term absent: contributes nothing */

		tf = (double) e->tf;
		df = (dfs != NULL && i < ndfs) ? dfs[i] : 1.0;
		idf = bm25_idf(variant, N, df);

		if (variant == BM25_BM25L)
		{
			/*
			 * BM25L: shift the LENGTH-NORMALIZED tf (ctd) by a delta before
			 * saturation, so long documents are not over-penalized.
			 *   ctd = tf / (1 - b + b*dl/avgdl)
			 *   sat = (k1+1)*(ctd+delta) / (k1 + ctd + delta)
			 */
			double		lennorm = 1.0 - b + b * dl / avgdl;
			double		ctd;

			if (lennorm <= 0.0)
				continue;
			ctd = tf / lennorm;
			sat = (k1 + 1.0) * (ctd + BM25L_DELTA) /
				(k1 + ctd + BM25L_DELTA);
			score += idf * sat;
			continue;
		}

		norm = tf + k1 * (1.0 - b + b * dl / avgdl);
		if (norm <= 0.0)
			continue;
		sat = (tf * (k1 + 1.0)) / norm;
		if (variant == BM25_BM25PLUS)
			sat += BM25PLUS_DELTA;	/* lower-bound the tf saturation */
		score += idf * sat;
	}

	pfree(terms);
	pfree(lens);
	return score;
}

/*
 * SQL: fts_bm25(doc, query, n_docs float8, avgdl float8 [, dfs float8[]])
 * Returns the BM25 score.  k1/b use the standard defaults.
 */
PG_FUNCTION_INFO_V1(fts_bm25);

Datum
fts_bm25(PG_FUNCTION_ARGS)
{
	FtsDoc		doc;
	FtsQuery	q;
	double		N;
	double		avgdl;
	double	   *dfs = NULL;
	int			ndfs = 0;
	double		score;

	/* non-STRICT because dfs is optional; guard the required args */
	if (PG_ARGISNULL(0) || PG_ARGISNULL(1) ||
		PG_ARGISNULL(2) || PG_ARGISNULL(3))
		PG_RETURN_NULL();

	doc = PG_GETARG_FTSDOC(0);
	q = PG_GETARG_FTSQUERY(1);
	N = PG_GETARG_FLOAT8(2);
	avgdl = PG_GETARG_FLOAT8(3);

	if (!PG_ARGISNULL(4))
	{
		ArrayType  *arr = PG_GETARG_ARRAYTYPE_P(4);
		Datum	   *elems;
		bool	   *nulls;
		int			i;

		if (ARR_ELEMTYPE(arr) != FLOAT8OID)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("dfs array must be float8[]")));
		deconstruct_array(arr, FLOAT8OID, 8, true, 'd',
						  &elems, &nulls, &ndfs);
		dfs = (double *) palloc(ndfs * sizeof(double));
		for (i = 0; i < ndfs; i++)
			dfs[i] = nulls[i] ? 1.0 : DatumGetFloat8(elems[i]);
	}

	if (N < 1.0)
		N = 1.0;

	score = fts_bm25_score(doc, q, N, avgdl, dfs, ndfs,
						   BM25_DEFAULT_K1, BM25_DEFAULT_B, BM25_LUCENE);

	PG_FREE_IF_COPY(doc, 0);
	PG_FREE_IF_COPY(q, 1);
	PG_RETURN_FLOAT8(score);
}

static BM25Variant
parse_variant(text *v)
{
	char	   *s = text_to_cstring(v);
	BM25Variant r = BM25_LUCENE;

	if (strcmp(s, "lucene") == 0)
		r = BM25_LUCENE;
	else if (strcmp(s, "robertson") == 0)
		r = BM25_ROBERTSON;
	else if (strcmp(s, "atire") == 0)
		r = BM25_ATIRE;
	else if (strcmp(s, "bm25+") == 0 || strcmp(s, "bm25plus") == 0)
		r = BM25_BM25PLUS;
	else if (strcmp(s, "bm25l") == 0 || strcmp(s, "l") == 0)
		r = BM25_BM25L;
	else
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("unknown bm25 variant \"%s\"", s),
				 errhint("Valid variants: lucene, robertson, atire, bm25+, bm25l.")));
	pfree(s);
	return r;
}

/*
 * SQL: fts_bm25_opts(doc, query, n_docs, avgdl, k1, b, variant, dfs)
 * Full-control scorer for reproducing reference implementations.
 */
PG_FUNCTION_INFO_V1(fts_bm25_opts);

Datum
fts_bm25_opts(PG_FUNCTION_ARGS)
{
	FtsDoc		doc;
	FtsQuery	q;
	double		N,
				avgdl,
				k1,
				b;
	BM25Variant variant;
	double	   *dfs = NULL;
	int			ndfs = 0;
	double		score;

	if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2) ||
		PG_ARGISNULL(3) || PG_ARGISNULL(4) || PG_ARGISNULL(5) ||
		PG_ARGISNULL(6))
		PG_RETURN_NULL();

	doc = PG_GETARG_FTSDOC(0);
	q = PG_GETARG_FTSQUERY(1);
	N = PG_GETARG_FLOAT8(2);
	avgdl = PG_GETARG_FLOAT8(3);
	k1 = PG_GETARG_FLOAT8(4);
	b = PG_GETARG_FLOAT8(5);
	variant = parse_variant(PG_GETARG_TEXT_PP(6));

	if (!PG_ARGISNULL(7))
	{
		ArrayType  *arr = PG_GETARG_ARRAYTYPE_P(7);
		Datum	   *elems;
		bool	   *nulls;
		int			i;

		if (ARR_ELEMTYPE(arr) != FLOAT8OID)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("dfs array must be float8[]")));
		deconstruct_array(arr, FLOAT8OID, 8, true, 'd',
						  &elems, &nulls, &ndfs);
		dfs = (double *) palloc(ndfs * sizeof(double));
		for (i = 0; i < ndfs; i++)
			dfs[i] = nulls[i] ? 1.0 : DatumGetFloat8(elems[i]);
	}

	if (N < 1.0)
		N = 1.0;

	score = fts_bm25_score(doc, q, N, avgdl, dfs, ndfs, k1, b, variant);

	PG_FREE_IF_COPY(doc, 0);
	PG_FREE_IF_COPY(q, 1);
	PG_RETURN_FLOAT8(score);
}

#include "utils/array.h"
#include "utils/memutils.h"
#include "utils/lsyscache.h"

/*
 * BM25F: multi-field BM25.  Per-field term frequencies are length-normalized
 * per field and combined with per-field weights *before* the tf-saturation
 * step, which is the Robertson/Zaragoza BM25F formulation (not a naive sum of
 * per-field BM25 scores):
 *
 *   tf~(t)      = sum_f w_f * f(t,D,f) / (1 - b + b * |D|_f / avgdl_f)
 *   score(D,Q)  = sum_t IDF(t) * tf~(t) * (k1+1) / (k1 + tf~(t))
 *
 * Inputs are parallel arrays over fields: one ftsdoc per field, one weight per
 * field, one avgdl per field.  IDF uses the summed df across fields (dfs is one
 * value per query term occurrence, as with fts_bm25).
 */
PG_FUNCTION_INFO_V1(fts_bm25f);

Datum
fts_bm25f(PG_FUNCTION_ARGS)
{
	ArrayType  *docsarr;
	FtsQuery	q;
	ArrayType  *warr;
	double		N;
	ArrayType  *avgdlarr;
	ArrayType  *dfsarr = NULL;
	Datum	   *docd;
	bool	   *docnull;
	int			nfields;
	Datum	   *wd;
	bool	   *wnull;
	int			nw;
	Datum	   *avgd;
	bool	   *avgnull;
	int			navg;
	double	   *dfs = NULL;
	int			ndfs = 0;
	const char **terms;
	int		   *lens;
	int			nterms;
	double		k1 = BM25_DEFAULT_K1;
	double		b = BM25_DEFAULT_B;
	double		score = 0.0;
	int			f,
				t;

	if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2) ||
		PG_ARGISNULL(3) || PG_ARGISNULL(4))
		PG_RETURN_NULL();

	docsarr = PG_GETARG_ARRAYTYPE_P(0);
	q = PG_GETARG_FTSQUERY(1);
	warr = PG_GETARG_ARRAYTYPE_P(2);
	N = PG_GETARG_FLOAT8(3);
	avgdlarr = PG_GETARG_ARRAYTYPE_P(4);

	if (N < 1.0)
		N = 1.0;

	deconstruct_array(docsarr, ARR_ELEMTYPE(docsarr),
					  -1, false, 'i', &docd, &docnull, &nfields);
	if (ARR_ELEMTYPE(warr) != FLOAT8OID || ARR_ELEMTYPE(avgdlarr) != FLOAT8OID)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("weights and avgdls must be float8[]")));
	deconstruct_array(warr, FLOAT8OID, 8, true, 'd', &wd, &wnull, &nw);
	deconstruct_array(avgdlarr, FLOAT8OID, 8, true, 'd', &avgd, &avgnull, &navg);

	if (nw != nfields || navg != nfields)
		ereport(ERROR,
				(errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
				 errmsg("docs, weights and avgdls must have the same length")));

	if (!PG_ARGISNULL(5))
	{
		Datum	   *de;
		bool	   *dn;
		int			i;

		dfsarr = PG_GETARG_ARRAYTYPE_P(5);
		if (ARR_ELEMTYPE(dfsarr) != FLOAT8OID)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("dfs array must be float8[]")));
		deconstruct_array(dfsarr, FLOAT8OID, 8, true, 'd', &de, &dn, &ndfs);
		dfs = (double *) palloc(ndfs * sizeof(double));
		for (i = 0; i < ndfs; i++)
			dfs[i] = dn[i] ? 1.0 : DatumGetFloat8(de[i]);
	}

	nterms = fts_query_terms(q, &terms, &lens);

	for (t = 0; t < nterms; t++)
	{
		double		tfw = 0.0;	/* weighted, length-normalized tf across fields */
		double		df = (dfs != NULL && t < ndfs) ? dfs[t] : 1.0;
		double		idf;

		for (f = 0; f < nfields; f++)
		{
			FtsDoc		doc;
			FtsTermEntry *e;
			double		avgdl = avgnull[f] ? 1.0 : DatumGetFloat8(avgd[f]);
			double		w = wnull[f] ? 1.0 : DatumGetFloat8(wd[f]);
			double		dl;

			if (docnull[f])
				continue;
			doc = (FtsDoc) PG_DETOAST_DATUM(docd[f]);
			dl = (double) doc->doclen;
			if (avgdl <= 0.0)
				avgdl = 1.0;
			e = fts_doc_lookup(doc, terms[t], lens[t]);
			if (e == NULL)
				continue;
			tfw += w * (double) e->tf / (1.0 - b + b * dl / avgdl);
		}

		if (tfw <= 0.0)
			continue;
		idf = bm25_idf(BM25_LUCENE, N, df);
		score += idf * tfw * (k1 + 1.0) / (k1 + tfw);
	}

	pfree(terms);
	pfree(lens);
	PG_FREE_IF_COPY(q, 1);
	PG_RETURN_FLOAT8(score);
}

/*
 * A copy of q that names the indexes whose statistics `<=>` scores with.  Only the
 * planner makes one, as an operand of `<=>`; it is never stored, sent or parsed.
 * See FTS_QUERY_BOUND for the trailer, which is not aligned.
 */
FtsQuery
fts_query_bind(FtsQuery q, const Oid *indexes, int n)
{
	Size		len = VARSIZE(q);
	Size		oidlen = n * sizeof(Oid);
	uint32		count = (uint32) n;
	FtsQuery	r = (FtsQuery) palloc(len + oidlen + sizeof(uint32));

	memcpy(r, q, len);
	memcpy((char *) r + len, indexes, oidlen);
	memcpy((char *) r + len + oidlen, &count, sizeof(uint32));
	SET_VARSIZE(r, len + oidlen + (n == 1 ? 0 : sizeof(uint32)));
	r->version |= n == 1 ? FTS_QUERY_BOUND : FTS_QUERY_BOUND_MANY;
	return r;
}

/* The length of the trailer, and the number of OIDs in it. */
static Size
fts_query_trailer(FtsQuery q, uint32 *count)
{
	*count = (q->version & FTS_QUERY_BOUND) ? 1 : 0;
	if (!(q->version & FTS_QUERY_BOUND_MANY))
		return *count * sizeof(Oid);
	memcpy(count, (char *) q + VARSIZE(q) - sizeof(uint32), sizeof(uint32));
	return *count * sizeof(Oid) + sizeof(uint32);
}

static Size
fts_query_trailer_len(FtsQuery q)
{
	uint32		count;

	return fts_query_trailer(q, &count);
}

/* The OIDs given to fts_query_bind(), or NIL. */
List *
fts_query_attached(FtsQuery q)
{
	uint32		count;
	Size		len = fts_query_trailer(q, &count);
	char	   *p = (char *) q + VARSIZE(q) - len;
	List	   *result = NIL;

	for (; count > 0; count--, p += sizeof(Oid))
	{
		Oid			oid;

		memcpy(&oid, p, sizeof(Oid));
		result = lappend_oid(result, oid);
	}
	return result;
}

/* Same query, whatever the planner attached to either: indexes, a LIMIT hint. */
bool
fts_query_same(FtsQuery a, FtsQuery b)
{
	Size		la = VARSIZE(a) - fts_query_trailer_len(a);
	Size		lb = VARSIZE(b) - fts_query_trailer_len(b);
	Size		off = offsetof(FtsQueryData, nitems);

	return la == lb && ((a->version ^ b->version) & ~(FTS_QUERY_BOUND | FTS_QUERY_BOUND_MANY)) == 0 &&
		memcmp((char *) a + off, (char *) b + off, la - off) == 0;
}

static bool
fts_same_statistics(FtsQuery a, FtsQuery b)
{
	Size		len = fts_query_trailer_len(a);

	return fts_query_same(a, b) && len == fts_query_trailer_len(b) &&
		memcmp((char *) a + VARSIZE(a) - len, (char *) b + VARSIZE(b) - len, len) == 0;
}

/* fts_query_bind() for a query that is not a constant.  Its second argument, a
 * regclass or a regclass[], is declared "internal" so that only the planner can
 * call it (fts_bind_query_expr). */
PG_FUNCTION_INFO_V1(fts_query_with_statistics);
Datum
fts_query_with_statistics(PG_FUNCTION_ARGS)
{
	FtsQuery	q = PG_GETARG_FTSQUERY(0);
	ArrayType  *arr;

	if (get_fn_expr_argtype(fcinfo->flinfo, 1) != REGCLASSARRAYOID)
	{
		Oid			indexoid = PG_GETARG_OID(1);

		PG_RETURN_FTSQUERY(fts_query_bind(q, &indexoid, 1));
	}
	arr = PG_GETARG_ARRAYTYPE_P(1);
	PG_RETURN_FTSQUERY(fts_query_bind(q, (Oid *) ARR_DATA_PTR(arr),
									  ArrayGetNItems(ARR_NDIM(arr), ARR_DIMS(arr))));
}

/*
 * Statistics loaded for `<=>`, shared by everything that computes a distance in one
 * execution of a statement.  A statement that writes changes the statistics while
 * it runs, and its distances must still agree.  Most recently used first.
 */
typedef struct FtsSharedStats
{
	struct FtsSharedStats *next;
	MemoryContext owner;		/* lives as long as the execution */
	MemoryContext cxt;			/* holds this and the statistics */
	FtsQuery	query;			/* what they were loaded for, indexes included */
	bool		known;			/* false: the indexes are gone */
	int			waits;			/* for locks, by this execution so far */
	FtsRankStats stats;
	MemoryContextCallback gone;
} FtsSharedStats;

/* The query can be a column, with another value in each row. */
#define FTS_SHARED_STATS_MAX	32

static FtsSharedStats *shared_stats = NULL;

static void
fts_shared_stats_unlink(void *arg)
{
	FtsSharedStats **p;

	for (p = &shared_stats; *p != NULL; p = &(*p)->next)
		if (*p == (FtsSharedStats *) arg)
		{
			*p = (*p)->next;
			return;
		}
}

/*
 * The statistics for q from the indexes attached to it, or NULL if they were all
 * dropped (under an open cursor).  `owner` is the memory context of the execution.
 */
const FtsRankStats *
fts_shared_rank_stats(MemoryContext owner, FtsQuery q)
{
	FtsSharedStats *c;
	FtsSharedStats *last = NULL;
	MemoryContext cxt,
				old;
	int			n = 0;
	int			waits = 0;

	for (c = shared_stats; c != NULL; c = c->next)
	{
		if (c->owner != owner)
			continue;
		waits = Max(waits, c->waits);
		if (fts_same_statistics(c->query, q))
		{
			if (c != shared_stats)
			{
				fts_shared_stats_unlink(c);
				c->next = shared_stats;
				shared_stats = c;
			}
			return c->known ? &c->stats : NULL;
		}
		last = c;
		n++;
	}
	if (n >= FTS_SHARED_STATS_MAX)
		MemoryContextDelete(last->cxt);

	cxt = AllocSetContextCreate(owner, "pg_fts distance statistics",
								ALLOCSET_SMALL_SIZES);
	old = MemoryContextSwitchTo(cxt);
	c = (FtsSharedStats *) palloc0(sizeof(FtsSharedStats));
	c->owner = owner;
	c->cxt = cxt;
	c->query = (FtsQuery) palloc(VARSIZE(q));
	memcpy(c->query, q, VARSIZE(q));
	c->known = bm25_rank_stats_attached(c->query, &c->stats, &waits);
	c->waits = waits;
	MemoryContextSwitchTo(old);
	c->gone.func = fts_shared_stats_unlink;
	c->gone.arg = c;
	MemoryContextRegisterResetCallback(cxt, &c->gone);
	c->next = shared_stats;
	shared_stats = c;
	return c->known ? &c->stats : NULL;
}

/*
 * Score for the `<=>` operator.  On its own the operator knows nothing about the
 * corpus, so it scores neutrally: every term as rare as any other, the document
 * of average length.  Where fts indexes cover the document expression, the planner
 * attaches them to the query (fts_bind_walker), and the score is then the BM25
 * that an ordering scan of them computes.
 */
static double
fts_distance_score(FunctionCallInfo fcinfo, FtsDoc doc, FtsQuery q)
{
	if (fts_query_is_bound(q))
	{
		const FtsRankStats *rs = fts_shared_rank_stats(fcinfo->flinfo->fn_mcxt, q);

		if (rs != NULL)
			return bm25_rank_doc(rs, doc);
	}
	return fts_bm25_score(doc, q, 1.0, (double) doc->doclen, NULL, 0,
						  BM25_DEFAULT_K1, BM25_DEFAULT_B, BM25_LUCENE);
}

/*
 * fts_distance(ftsdoc, ftsquery) -> float8: a BM25 *distance* (smaller = more
 * relevant), the function of the `<=>` operator.  Distance = 1/(1+score) maps
 * the unbounded BM25 score into (0,1], monotonically decreasing, so ascending
 * distance is descending relevance.
 */
PG_FUNCTION_INFO_V1(fts_distance);

Datum
fts_distance(PG_FUNCTION_ARGS)
{
	FtsDoc		doc;
	FtsQuery	q;
	double		score;

	if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
		PG_RETURN_NULL();
	doc = PG_GETARG_FTSDOC(0);
	q = PG_GETARG_FTSQUERY(1);
	score = fts_distance_score(fcinfo, doc, q);
	PG_FREE_IF_COPY(doc, 0);
	PG_FREE_IF_COPY(q, 1);
	PG_RETURN_FLOAT8(1.0 / (1.0 + score));
}

PG_FUNCTION_INFO_V1(fts_distance_commutator);

/* ftsquery <=> ftsdoc (commutator) */
Datum
fts_distance_commutator(PG_FUNCTION_ARGS)
{
	FtsQuery	q;
	FtsDoc		doc;
	double		score;

	if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
		PG_RETURN_NULL();
	q = PG_GETARG_FTSQUERY(0);
	doc = PG_GETARG_FTSDOC(1);
	score = fts_distance_score(fcinfo, doc, q);
	PG_FREE_IF_COPY(q, 0);
	PG_FREE_IF_COPY(doc, 1);
	PG_RETURN_FLOAT8(1.0 / (1.0 + score));
}
