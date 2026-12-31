/*-------------------------------------------------------------------------
 *
 * pg_fts_migrate.c
 *		Migration helpers from the existing tsvector/tsquery stack to pg_fts.
 *
 * Stage 11 of pg_fts.  tsquery_to_ftsquery() mechanically converts a tsquery
 * into an ftsquery so existing queries port with minimal churn: & -> AND,
 * | -> OR, ! -> NOT, and the phrase operator <N> (OP_PHRASE) -> ftsquery
 * FTS_OP_EXACT preserving the token gap, so adjacency is carried over
 * faithfully.  A tsquery that ftsquery cannot express raises an error.
 *
 * tsquery is stored in prefix (Polish) order; ftsquery is postfix (RPN).  We
 * walk the tsquery tree recursively and emit postfix items.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  pg_fts_migrate.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "pg_fts.h"
#include "miscadmin.h"
#include "tsearch/ts_type.h"
#include "tsearch/ts_utils.h"
#include "utils/builtins.h"

/* An emitted ftsquery item, collected before flattening. */
typedef struct MigItem
{
	uint8		type;
	uint8		op;
	uint16		flags;
	uint32		distance;		/* exact token gap or term weight mask */
	char	   *term;			/* folded term (lowercased) for VAL items */
	int			termlen;
}			MigItem;

typedef struct MigState
{
	TSQuery		query;
	char	   *operands;		/* base of operand text */
	MigItem    *items;
	int			nitems;
	int			maxitems;
}			MigState;

static void
mig_emit(MigState *st, uint8 type, uint8 op, uint16 flags,
		 uint32 distance, char *term, int termlen)
{
	if (st->nitems >= st->maxitems)
	{
		st->maxitems = st->maxitems ? st->maxitems * 2 : 16;
		if (st->items == NULL)
			st->items = (MigItem *) palloc(st->maxitems * sizeof(MigItem));
		else
			st->items = (MigItem *) repalloc(st->items,
											 st->maxitems * sizeof(MigItem));
	}
	st->items[st->nitems].type = type;
	st->items[st->nitems].op = op;
	st->items[st->nitems].flags = flags;
	st->items[st->nitems].distance = distance;
	st->items[st->nitems].term = term;
	st->items[st->nitems].termlen = termlen;
	st->nitems++;
}

/*
 * Recursively walk the tsquery item at `item`, emitting postfix.  in_phrase: it
 * is an operand of a phrase operator, possibly through ORs and ANDs.
 *
 * An ftsquery phrase joins the places where its operands match, which AND and NOT
 * do not have.  PostgreSQL reads an AND there as "at the same position", which is
 * <0>, as long as each side is one position wide.  A NOT, or an AND over a longer
 * phrase, has no equivalent and used to give a query that never matched.
 */
static void
mig_walk(MigState *st, QueryItem *item, bool in_phrase, bool in_and)
{
	check_stack_depth();
	if (item->type == QI_VAL)
	{
		QueryOperand *op = &item->qoperand;
		char	   *src = st->operands + op->distance;
		char	   *folded = (char *) palloc(op->length);
		uint16		flags = op->prefix ? FTS_QF_PREFIX : 0;
		int			i;

		/* tsquery lexemes are already normalized; copy verbatim (they are the
		 * dictionary output, so no further folding is applied). */
		for (i = 0; i < (int) op->length; i++)
			folded[i] = src[i];
		if (op->weight != 0)
			flags |= FTS_QF_WEIGHTED;
		mig_emit(st, FTS_QI_VAL, 0, flags, op->weight, folded, op->length);
	}
	else						/* QI_OPR */
	{
		QueryOperator *op = &item->qoperator;

		if (op->oper == OP_NOT)
		{
			if (in_phrase)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("cannot convert a tsquery with NOT inside a phrase to ftsquery"),
						 errhint("Negate the whole phrase instead.")));
			/* NOT has a single (right) operand at item+1 */
			mig_walk(st, item + 1, false, false);
			mig_emit(st, FTS_QI_OPR, FTS_OP_NOT, 0, 0, NULL, 0);
		}
		else
		{
			QueryItem  *left = item + op->left;
			QueryItem  *right = item + 1;
			uint8		ftop;
			uint32		dist = 0;

			if (op->oper == OP_PHRASE && in_and)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("cannot convert a tsquery with a phrase under AND inside a phrase to ftsquery")));
			if (op->oper == OP_PHRASE)
				in_phrase = true;
			else if (op->oper == OP_AND)
				in_and = in_phrase;
			mig_walk(st, left, in_phrase, in_and);
			mig_walk(st, right, in_phrase, in_and);

			switch (op->oper)
			{
				case OP_AND:
					ftop = in_phrase ? FTS_OP_EXACT : FTS_OP_AND;
					break;
				case OP_OR:
					ftop = FTS_OP_OR;
					break;
				case OP_PHRASE:
					/* faithful: tsquery <N> -> ftsquery phrase with the same gap */
					ftop = FTS_OP_EXACT;
					dist = op->distance;
					break;
				default:
					ftop = FTS_OP_AND;
					break;
			}
			mig_emit(st, FTS_QI_OPR, ftop, 0, dist, NULL, 0);
		}
	}
}

PG_FUNCTION_INFO_V1(tsquery_to_ftsquery);

Datum
tsquery_to_ftsquery(PG_FUNCTION_ARGS)
{
	TSQuery		query = PG_GETARG_TSQUERY(0);
	MigState	st;
	FtsQuery	q;
	FtsQueryItem *items;
	char	   *textbase;
	Size		textbytes = 0;
	Size		total;
	uint32		off = 0;
	int			i;

	st.query = query;
	st.operands = GETOPERAND(query);
	st.items = NULL;
	st.nitems = 0;
	st.maxitems = 0;

	if (query->size > 0)
		mig_walk(&st, GETQUERY(query), false, false);

	for (i = 0; i < st.nitems; i++)
		if (st.items[i].type == FTS_QI_VAL)
			textbytes += st.items[i].termlen;

	total = FTS_QUERY_HDRSIZE +
		(Size) st.nitems * sizeof(FtsQueryItem) + textbytes;
	q = (FtsQuery) palloc0(total);
	SET_VARSIZE(q, total);
	q->version = FTS_QUERY_VERSION;
	q->flags = 0;
	q->nitems = st.nitems;

	items = q->items;
	textbase = FTS_QUERY_TEXTBASE(q);
	for (i = 0; i < st.nitems; i++)
	{
		items[i].type = st.items[i].type;
		items[i].op = st.items[i].op;
		items[i].flags = st.items[i].flags;
		items[i].distance = st.items[i].distance;
		if (st.items[i].type == FTS_QI_VAL)
		{
			items[i].termoff = off;
			items[i].termlen = st.items[i].termlen;
			memcpy(textbase + off, st.items[i].term, st.items[i].termlen);
			off += st.items[i].termlen;
		}
		else
		{
			items[i].termoff = 0;
			items[i].termlen = 0;
		}
	}

	PG_FREE_IF_COPY(query, 0);
	PG_RETURN_FTSQUERY(q);
}
