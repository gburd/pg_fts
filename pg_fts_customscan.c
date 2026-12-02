/*-------------------------------------------------------------------------
 *
 * pg_fts_customscan.c
 *	  CustomScan providers for pg_fts:
 *	    1. COUNT pushdown -- answer  SELECT count(*) ... WHERE col @@@ q
 *	       from the bm25 index (VM-based bulk count) instead of a bitmap heap
 *	       scan, ~3x faster on a common term.
 *	    (later stages add a parallel ranked top-k CustomScan)
 *
 * The providers are installed by _PG_init via create_upper_paths_hook (count)
 * and set_rel_pathlist_hook (ranked).  They are strictly additive: a candidate
 * CustomPath is only *added* alongside the normal paths, so if anything about
 * the shape is unsupported we simply add nothing and the planner uses the
 * ordinary plan.  Nothing here changes results -- only the mechanism.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/amapi.h"
#include "access/genam.h"
#include "access/relscan.h"
#include "access/table.h"
#include "catalog/index.h"
#include "catalog/namespace.h"
#include "commands/defrem.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_type.h"
#include "executor/executor.h"
#include "utils/guc.h"
#include "executor/tuptable.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/pathnodes.h"
#include "nodes/plannodes.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/planmain.h"
#include "optimizer/planner.h"
#include "parser/parse_oper.h"
#include "parser/parse_type.h"
#include "parser/parsetree.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_language.h"
#include "catalog/pg_am.h"
#include "utils/selfuncs.h"
#include "optimizer/plancat.h"
#include "access/relation.h"

#include "pg_fts.h"
#include "pg_fts_am.h"			/* bm25_init_reloptions */

/* engine entry point implemented in pg_fts_am_scan.c (via pg_fts_am.c) */
extern int64 bm25_count_visible_oid(Oid indexoid, FtsQuery q);

PG_FUNCTION_INFO_V1(pg_fts_customscan_dummy);	/* keeps the file non-empty for old toolchains */
Datum
pg_fts_customscan_dummy(PG_FUNCTION_ARGS)
{
	PG_RETURN_NULL();
}

/* ---- saved previous hooks (chain, do not clobber) ---- */
static create_upper_paths_hook_type prev_upper_paths_hook = NULL;
static planner_hook_type prev_planner_hook = NULL;

/* cached OID of the @@@ (ftsdoc, ftsquery) operator; resolved lazily */
static Oid	fts_match_op = InvalidOid;

/*
 * ===== LIMIT hint for the ORDER BY <=> ordering scan (1.9.0) =====
 *
 * An index AM is never told the query's LIMIT, so bm25_gettuple used to compute
 * a fixed top-100 (and bm25_topk_visible over-fetched x4 on top: WAND top-400
 * for a LIMIT 10).  A deep k keeps WAND's threshold low and disables block
 * skipping.  After planning, walk the plan: for every  Limit -> IndexScan  on a
 * bm25 index whose single ORDER BY is  <expr> <=> <ftsquery Const>  and whose
 * LIMIT/OFFSET are constants, replace that Const with a COPY carrying
 * k = limit + offset in FtsQueryData.flags.
 *
 * Safety: the hint only sizes the FIRST batch.  bm25_gettuple's grow-and-
 * recompute path is unchanged, so an executor that pulls past k (a cursor, a
 * changed plan) still gets every row in exact order -- the hint can cost a
 * recompute, never a wrong or missing row.  The original Const is never written
 * (it may be shared with the plan cache); a fresh one replaces it.  Same
 * approach as pg_textsearch's tp_attach_seed_hint.
 */
static bool
fts_limit_const(Node *n, int64 *v)
{
	Const	   *c;

	if (n == NULL || !IsA(n, Const))
		return false;
	c = (Const *) n;
	if (c->constisnull || c->consttype != INT8OID)
		return false;
	*v = DatumGetInt64(c->constvalue);
	return true;
}

/*
 * The OID of pg_fts's own fts_current_distance(), resolved in the same schema
 * as the ftsquery type, and only if its C symbol is the one in this module
 * (pg_proc.prosrc = 'fts_current_distance', language C).  InvalidOid if the
 * installed SQL predates it -- score reuse is then simply off.
 */
static Oid
fts_lookup_current_distance_fn(void)
{
	Oid			typoid = TypenameGetTypid("ftsquery");
	Oid			nsp;
	Oid			fn;
	HeapTuple	tup;
	bool		ok = false;

	if (!OidIsValid(typoid))
		return InvalidOid;
	tup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typoid));
	if (!HeapTupleIsValid(tup))
		return InvalidOid;
	nsp = ((Form_pg_type) GETSTRUCT(tup))->typnamespace;
	ReleaseSysCache(tup);
	fn = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid,
						 CStringGetDatum("fts_current_distance"),
						 PointerGetDatum(buildoidvector(NULL, 0)),
						 ObjectIdGetDatum(nsp));
	if (!OidIsValid(fn))
		return InvalidOid;
	tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(fn));
	if (HeapTupleIsValid(tup))
	{
		Form_pg_proc p = (Form_pg_proc) GETSTRUCT(tup);
		bool		isnull;
		Datum		src = SysCacheGetAttr(PROCOID, tup, Anum_pg_proc_prosrc, &isnull);

		ok = (p->prolang == ClanguageId && p->prorettype == FLOAT8OID && !isnull &&
			  strcmp(TextDatumGetCString(src), "fts_current_distance") == 0);
		ReleaseSysCache(tup);
	}
	return ok ? fn : InvalidOid;
}

static bool
fts_is_bm25_indexscan(IndexScan *scan)
{
	Relation	irel;
	bool		isfts;

	irel = index_open(scan->indexid, NoLock);
	isfts = (irel->rd_indam != NULL && irel->rd_indam->amgettuple == bm25_gettuple);
	index_close(irel, NoLock);
	return isfts;
}

/*
 * Score reuse (1.9.0).  An ORDER BY <=> ordering scan computes each row's exact
 * distance from the index, but the planner also places the same `d <=> q`
 * expression in the scan's target list (it feeds the sort key / Limit), so the
 * executor RE-EVALUATED fts_distance per returned row: a heap detoast of the
 * whole ftsdoc plus a fresh BM25.  That was 28% of a rare-term ranked query
 * (perf, 2026-10-01).  Replace each target-list entry that is equal() to the
 * scan's own indexorderbyorig with fts_current_distance(), which returns the
 * distance bm25_gettuple stored for the current tuple.
 *
 * Exactness: only RESJUNK entries are replaced -- the copy the planner carries
 * purely as the sort key, never shown to the user.  A visible `d <=> q` keeps
 * fts_distance() (its N=1/avgdl=|D| neutral score), so no user-visible value
 * changes with the plan.  equal() to indexorderbyorig means it is the SAME
 * expression the index is ordering by, and bm25_gettuple sets
 * xs_recheckorderby = false, so the substituted value is the very Datum the
 * scan ordered on.  Only bm25 index scans are touched.
 */
static void
fts_reuse_distance(IndexScan *scan, Oid distfn)
{
	ListCell   *lc;
	Node	   *orig;

	if (list_length(scan->indexorderbyorig) != 1)
		return;
	orig = (Node *) linitial(scan->indexorderbyorig);
	foreach(lc, scan->scan.plan.targetlist)
	{
		TargetEntry *tle = (TargetEntry *) lfirst(lc);

		if (tle->resjunk && equal(tle->expr, orig))
			tle->expr = (Expr *) makeFuncExpr(distfn, FLOAT8OID, NIL,
											  InvalidOid, InvalidOid,
											  COERCE_EXPLICIT_CALL);
	}
}

static void
fts_hint_indexscan(IndexScan *scan, Limit *limit, Oid ftsqueryoid)
{
	int64		count,
				offset = 0,
				k;
	Node	   *expr;
	OpExpr	   *op;
	Const	   *orig,
			   *repl;
	FtsQuery	q;

	if (list_length(scan->indexorderby) != 1)
		return;
	if (!fts_limit_const(limit->limitCount, &count) || count <= 0)
		return;
	if (limit->limitOffset != NULL &&
		(!fts_limit_const(limit->limitOffset, &offset) || offset < 0))
		return;
	k = count + offset;
	if (k <= 0 || k > PG_UINT16_MAX)
		return;					/* deep page: leave the default batching alone */

	expr = (Node *) linitial(scan->indexorderby);
	if (!IsA(expr, OpExpr) || list_length(((OpExpr *) expr)->args) != 2)
		return;
	op = (OpExpr *) expr;
	if (!IsA(lsecond(op->args), Const))
		return;
	orig = (Const *) lsecond(op->args);
	if (orig->constisnull || orig->consttype != ftsqueryoid)
		return;

	q = (FtsQuery) DatumGetPointer(datumCopy(
		PointerGetDatum(PG_DETOAST_DATUM(orig->constvalue)), false, -1));
	q->flags = (uint16) k;
	repl = makeConst(orig->consttype, orig->consttypmod, orig->constcollid,
					 -1, PointerGetDatum(q), false, false);
	repl->location = orig->location;
	lsecond(op->args) = repl;
}

/*
 * Rewrite a wrong ranked plan into the correct ordering index scan (P1 fix,
 * reported by txfs19260817, 2026-11-25).
 *
 * ORDER BY d <=> q ranks by BM25 only through the fts index's ordering scan,
 * which reads the corpus statistics (each term's df, the average document
 * length) from the index.  The bare <=> operator that a Sort node evaluates
 * (fts_distance) has no corpus statistics -- it scores every term as if rare
 * and uses the document's own length as the average -- so it ranks
 * DIFFERENTLY.  When the planner costs a bitmap heap scan + Sort below the
 * ordering scan, which it does once the match set is small enough that sorting
 * it is cheap (e.g. LIMIT >= the match count), the query silently returns rows
 * out of BM25 order.  No cost estimate can prevent this reliably: core's
 * cost_index charges the per-tuple index-expression evaluation (a full detoast
 * and analyze of the document) on top of whatever the AM returns, so the
 * ordering scan can lose even when its own estimated cost is near zero.
 *
 * This pass runs on the finished plan and converts the one wrong shape back to
 * the right one.  It matches, exactly,
 *
 *   Sort (one key, sorting the <=> distance)
 *     -> Bitmap Heap Scan on relation R
 *          -> Bitmap Index Scan on a bm25 index over R
 *
 * and returns an equivalent Index Scan (Order By: d <=> q) in its place, built
 * entirely from nodes the planner already produced: the heap scan's target
 * list, quals, scanrelid and plan costs; the bitmap index scan's index OID and
 * index qual; the Sort key's <=> OpExpr as the index ORDER BY; and the Sort's
 * own sort-operator OID as indexorderbyops.  Nothing is reconstructed from the
 * catalog, so the result carries exactly the expressions the planner built.
 * The caller splices it where the Sort was; the score-reuse and LIMIT-hint
 * passes then run on it unchanged.
 *
 * It is deliberately narrow and returns NULL (leaving the planner's own,
 * documented-fallback plan in place) on anything it does not fully recognise:
 * more than one sort key, a parallel-aware subtree, a compound bitmap
 * (BitmapAnd/BitmapOr, i.e. more than one index), a non-bm25 index, a sort key
 * whose expression is not an OpExpr over that index, or a heap scan carrying a
 * filter beyond the bitmap recheck.  Every bail leaves the plan untouched.
 */
struct fts_indexvar_ctx
{
	Node	   *indexedexpr;		/* match this subtree (the indexed key) */
	Node	   *keyvar;			/* replace it with this INDEX_VAR Var */
};

/*
 * Expression mutator: replace every subtree equal() to ctx->indexedexpr with
 * ctx->keyvar.  Used to turn a table-Var qual/orderby into the INDEX_VAR form
 * an Index Scan needs for a single-column (expression) index.
 */
static Node *
fts_indexvar_mutator(Node *node, struct fts_indexvar_ctx *ctx)
{
	if (node == NULL)
		return NULL;
	if (equal(node, ctx->indexedexpr))
		return (Node *) copyObject(ctx->keyvar);
	return expression_tree_mutator(node, fts_indexvar_mutator, ctx);
}

static Node *
fts_subst_indexvar(Node *expr, Node *indexedexpr, Node *keyvar)
{
	struct fts_indexvar_ctx ctx;

	ctx.indexedexpr = indexedexpr;
	ctx.keyvar = keyvar;
	return fts_indexvar_mutator(expr, &ctx);
}

static Node *
fts_sort_key_expr(Sort *sort, AttrNumber *resno_out)
{
	/* The single sort key's expression, taken from the child target list by the
	 * Sort's sortColIdx.  NULL unless there is exactly one key. */
	AttrNumber	col;
	ListCell   *lc;

	if (sort->numCols != 1)
		return NULL;
	col = sort->sortColIdx[0];
	foreach(lc, sort->plan.lefttree->targetlist)
	{
		TargetEntry *tle = (TargetEntry *) lfirst(lc);

		if (tle->resno == col)
		{
			if (resno_out)
				*resno_out = col;
			return (Node *) tle->expr;
		}
	}
	return NULL;
}

static IndexScan *
fts_rewrite_sort_to_ordering(Sort *sort)
{
	Plan	   *child = sort->plan.lefttree;
	BitmapHeapScan *bhs;
	BitmapIndexScan *bis;
	Node	   *keyexpr;
	OpExpr	   *keyop;
	IndexScan  *iscan;

	/* exactly one sort key, over a Bitmap Heap Scan */
	if (child == NULL || !IsA(child, BitmapHeapScan))
		return NULL;
	bhs = (BitmapHeapScan *) child;

	/* the heap scan reads one index directly (its child is a Bitmap Index
	 * Scan, not a BitmapAnd/BitmapOr over several), and carries no filter
	 * beyond the bitmap recheck -- a Filter would be dropped by the rewrite */
	if (bhs->scan.plan.lefttree == NULL ||
		!IsA(bhs->scan.plan.lefttree, BitmapIndexScan) ||
		bhs->scan.plan.qual != NIL)
		return NULL;
	bis = (BitmapIndexScan *) bhs->scan.plan.lefttree;

	/* never touch a parallel-aware subtree: the ordering scan's batching is not
	 * parallel-aware, and splicing one under a Gather would be wrong */
	if (sort->plan.parallel_aware || bhs->scan.plan.parallel_aware ||
		bis->scan.plan.parallel_aware)
		return NULL;

	/* the index must be a bm25 index (its AM's amgettuple is bm25_gettuple) */
	{
		Relation	irel = index_open(bis->indexid, NoLock);
		bool		isfts = (irel->rd_indam != NULL &&
							 irel->rd_indam->amgettuple == bm25_gettuple);

		index_close(irel, NoLock);
		if (!isfts)
			return NULL;
	}

	/* the sort key is an OpExpr (the <=> distance); take it and the Sort's own
	 * sort operator so indexorderbyops matches what the planner would build */
	keyexpr = fts_sort_key_expr(sort, NULL);
	if (keyexpr == NULL || !IsA(keyexpr, OpExpr) ||
		list_length(((OpExpr *) keyexpr)->args) != 2)
		return NULL;
	keyop = (OpExpr *) keyexpr;

	/*
	 * The ordering scan emits tuples only in ASCENDING distance (most relevant
	 * first) with non-null distances, i.e. NULLS LAST, and bm25_gettuple sets
	 * xs_recheckorderby = false so the executor trusts that order.  Rewrite only
	 * an ascending sort: require the sort operator to be float8 `<` (the
	 * float_ops less-than, the operator create_indexscan_plan would place in
	 * indexorderbyops for this ORDER BY) and NULLS LAST.  A DESC ranked query
	 * (sort operator float8 `>`) or NULLS FIRST wants the opposite order, which
	 * the ordering scan cannot produce; leave it as the planner's Sort.
	 */
	if (sort->sortOperators[0] != Float8LessOperator || sort->nullsFirst[0])
		return NULL;
	/*
	 * Build the index ORDER BY and index qual in the INDEX_VAR form an Index
	 * Scan requires: each reference to the indexed key expression (the left
	 * argument of the @@@ condition, e.g. to_ftsdoc(body), or a plain column
	 * Var) becomes a Var with varno = INDEX_VAR, varattno = 1 (fts indexes are
	 * single-column).  This is the single-key case of what
	 * fix_indexqual_references does during normal index-scan planning; the
	 * IndexOptInfo it uses is gone post-planning, so do the one substitution by
	 * hand.  indexqualorig / indexorderbyorig keep the original table-Var form,
	 * which the AM recheck path expects.  The key expression is the left side
	 * of the bitmap index scan's ORIGINAL qual (indexqualorig), the indexed
	 * expression as written against the table; bail unless it is the single @@@
	 * OpExpr the fts opclass produces and the sort key keys on the same side.
	 */
	{
		Node	   *keyvar;
		OpExpr	   *origqual;
		Node	   *indexedexpr;
		OpExpr	   *orderby;
		Node	   *keyother;
		bool		ftsdoc_on_left;

		if (list_length(bis->indexqualorig) != 1 ||
			!IsA(linitial(bis->indexqualorig), OpExpr) ||
			list_length(((OpExpr *) linitial(bis->indexqualorig))->args) != 2)
			return NULL;
		origqual = (OpExpr *) linitial(bis->indexqualorig);
		indexedexpr = (Node *) linitial(origqual->args);

		/*
		 * The sort key must rank by the SAME indexed expression the @@@
		 * condition keys on.  <=> has a commutator, so the ftsdoc side may be
		 * either argument: the README form (ftsdoc <=> ftsquery) has it on the
		 * left, the commuted spelling (ftsquery <=> ftsdoc) on the right.  Accept
		 * whichever matches; bail if neither does (a different ORDER BY, not this
		 * index's).  keyother is the ftsquery side.
		 */
		if (equal(linitial(keyop->args), indexedexpr))
		{
			ftsdoc_on_left = true;
			keyother = (Node *) lsecond(keyop->args);
		}
		else if (equal(lsecond(keyop->args), indexedexpr))
		{
			ftsdoc_on_left = false;
			keyother = (Node *) linitial(keyop->args);
		}
		else
			return NULL;

		keyvar = (Node *) makeVar(INDEX_VAR, 1, exprType(indexedexpr),
								  exprTypmod(indexedexpr),
								  exprCollation(indexedexpr), 0);

		/*
		 * Build the index ORDER BY in the canonical ordering-scan form, the
		 * indexed side first: (INDEX_VAR <=> ftsquery).  The planner normalises a
		 * commuted sort key to this form too, so emit the operator whose LEFT
		 * input type is the indexed (ftsdoc) type: the sort key's own operator
		 * when the ftsdoc was already on the left, otherwise its commutator.
		 * indexorderbyorig keeps the sort key's original (table-Var) expression
		 * for the AM's recheck, exactly as the sort key was written.
		 */
		orderby = makeNode(OpExpr);
		if (ftsdoc_on_left)
		{
			orderby->opno = keyop->opno;
			orderby->opfuncid = keyop->opfuncid;
		}
		else
		{
			Oid			com = get_commutator(keyop->opno);

			if (!OidIsValid(com))
				return NULL;
			orderby->opno = com;
			orderby->opfuncid = get_opcode(com);
		}
		orderby->opresulttype = keyop->opresulttype;
		orderby->opretset = keyop->opretset;
		orderby->opcollid = keyop->opcollid;
		orderby->inputcollid = keyop->inputcollid;
		orderby->args = list_make2(keyvar, copyObject(keyother));
		orderby->location = keyop->location;

		iscan = makeNode(IndexScan);
		iscan->scan.plan.targetlist = bhs->scan.plan.targetlist;
		iscan->scan.plan.qual = NIL;
		iscan->scan.plan.lefttree = NULL;
		iscan->scan.plan.righttree = NULL;
		iscan->scan.plan.initPlan = bhs->scan.plan.initPlan;
		iscan->scan.plan.extParam = bhs->scan.plan.extParam;
		iscan->scan.plan.allParam = bhs->scan.plan.allParam;
		iscan->scan.plan.startup_cost = bhs->scan.plan.startup_cost;
		iscan->scan.plan.total_cost = sort->plan.total_cost;
		iscan->scan.plan.plan_rows = bhs->scan.plan.plan_rows;
		iscan->scan.plan.plan_width = bhs->scan.plan.plan_width;
		iscan->scan.plan.parallel_aware = false;
		iscan->scan.plan.parallel_safe = bhs->scan.plan.parallel_safe;
		iscan->scan.scanrelid = bhs->scan.scanrelid;
		iscan->indexid = bis->indexid;
		iscan->indexqual =
			list_make1(fts_subst_indexvar((Node *) copyObject(origqual),
									  indexedexpr, keyvar));
		iscan->indexqualorig = list_make1(copyObject(origqual));
		iscan->indexorderby = list_make1(orderby);
		iscan->indexorderbyorig = list_make1(copyObject(keyop));
		iscan->indexorderbyops = list_make1_oid(sort->sortOperators[0]);
		iscan->indexorderdir = ForwardScanDirection;
	}
	return iscan;
}

/*
 * If *slot points at a Sort that fts_rewrite_sort_to_ordering recognises,
 * replace it in place with the equivalent ordering Index Scan.  A no-op for
 * every other node.  The pattern match guarantees the Sort's output is
 * row-for-row the same set the Index Scan returns, now in true BM25 order.
 */
static void
fts_try_rewrite_child(Plan **slot)
{
	IndexScan  *iscan;

	if (slot == NULL || *slot == NULL || !IsA(*slot, Sort))
		return;
	iscan = fts_rewrite_sort_to_ordering((Sort *) *slot);
	if (iscan != NULL)
		*slot = (Plan *) iscan;
}

static void
fts_hint_walk(Plan *plan, Oid ftsqueryoid, Oid distfn)
{
	ListCell   *lc;

	if (plan == NULL)
		return;

	/*
	 * Before recursing, replace any child that is the wrong ranked plan (a Sort
	 * over a bm25 bitmap scan) with the correct ordering index scan.  The slot
	 * is rewritten in place so the parent points at the new Index Scan, and the
	 * score-reuse / LIMIT-hint passes below then see it like any other bm25
	 * ordering scan.  Done per child slot because a Sort can hang off either
	 * subtree or a list member (Append, MergeAppend, SubqueryScan, CustomScan).
	 */
	fts_try_rewrite_child(&plan->lefttree);
	fts_try_rewrite_child(&plan->righttree);

	if (IsA(plan, IndexScan) && ((IndexScan *) plan)->indexorderbyorig != NIL &&
		fts_is_bm25_indexscan((IndexScan *) plan) && OidIsValid(distfn))
		fts_reuse_distance((IndexScan *) plan, distfn);
	if (IsA(plan, Limit) && plan->lefttree != NULL && IsA(plan->lefttree, IndexScan) &&
		fts_is_bm25_indexscan((IndexScan *) plan->lefttree))
		fts_hint_indexscan((IndexScan *) plan->lefttree, (Limit *) plan, ftsqueryoid);
	fts_hint_walk(plan->lefttree, ftsqueryoid, distfn);
	fts_hint_walk(plan->righttree, ftsqueryoid, distfn);
	switch (nodeTag(plan))
	{
		case T_Append:
			foreach(lc, ((Append *) plan)->appendplans)
			{
				fts_try_rewrite_child((Plan **) &lfirst(lc));
				fts_hint_walk(lfirst(lc), ftsqueryoid, distfn);
			}
			break;
		case T_MergeAppend:
			foreach(lc, ((MergeAppend *) plan)->mergeplans)
			{
				fts_try_rewrite_child((Plan **) &lfirst(lc));
				fts_hint_walk(lfirst(lc), ftsqueryoid, distfn);
			}
			break;
		case T_SubqueryScan:
			fts_try_rewrite_child(&((SubqueryScan *) plan)->subplan);
			fts_hint_walk(((SubqueryScan *) plan)->subplan, ftsqueryoid, distfn);
			break;
		case T_CustomScan:
			foreach(lc, ((CustomScan *) plan)->custom_plans)
			{
				fts_try_rewrite_child((Plan **) &lfirst(lc));
				fts_hint_walk(lfirst(lc), ftsqueryoid, distfn);
			}
			break;
		default:
			break;
	}
}

static PlannedStmt *
#if PG_VERSION_NUM >= 190000
fts_planner(Query *parse, const char *query_string, int cursorOptions,
			ParamListInfo boundParams, ExplainState *es)
#else
fts_planner(Query *parse, const char *query_string, int cursorOptions,
			ParamListInfo boundParams)
#endif
{
	PlannedStmt *stmt;
	Oid			ftsqueryoid;
	ListCell   *lc;

#if PG_VERSION_NUM >= 190000
	stmt = prev_planner_hook
		? prev_planner_hook(parse, query_string, cursorOptions, boundParams, es)
		: standard_planner(parse, query_string, cursorOptions, boundParams, es);
#else
	stmt = prev_planner_hook
		? prev_planner_hook(parse, query_string, cursorOptions, boundParams)
		: standard_planner(parse, query_string, cursorOptions, boundParams);
#endif

	/* pg_fts not installed in this database / not visible: nothing to hint */
	ftsqueryoid = TypenameGetTypid("ftsquery");
	if (!OidIsValid(ftsqueryoid))
		return stmt;
	{
		/* fts_current_distance() exists from 1.9.0's SQL; on an older installed
		 * extension version it is absent and score reuse is simply skipped */
		Oid			distfn = fts_lookup_current_distance_fn();

		/* A ranked query with no LIMIT and no enclosing node leaves the Sort as
		 * the top plan node, which fts_hint_walk only ever sees as a parent, never
		 * as a child slot it can replace.  Offer the root (and each subplan root)
		 * to the rewrite here so a bare `... ORDER BY d <=> q` ranks correctly too. */
		fts_try_rewrite_child(&stmt->planTree);
		foreach(lc, stmt->subplans)
			fts_try_rewrite_child((Plan **) &lfirst(lc));

		fts_hint_walk(stmt->planTree, ftsqueryoid, distfn);
		foreach(lc, stmt->subplans)
			fts_hint_walk((Plan *) lfirst(lc), ftsqueryoid, distfn);
	}
	return stmt;
}

/*
 * A partial bm25 index on `rel` over `expr` whose predicate is EQUIVALENT to
 * the query's other quals (1.15.0, ROADMAP I17a), or InvalidOid.  A partial
 * index holds exactly the rows its predicate P admits, so its count of q is
 * the count of `P AND q`; that answers `R AND q` (R = the other quals) only
 * when every row satisfying R satisfies P (predOK: check_index_predicates has
 * proved R => P) and every row satisfying P satisfies R (proved here with the
 * same predicate prover, P => R).  Anything the prover cannot show either way
 * -- `id <= 50` against `id <= 100`, a Param, a volatile function -- leaves the
 * pushdown off and the count to the normal plan, as before.
 */
static Oid
fts_rel_partial_count_index(RelOptInfo *rel, Node *expr, List *others)
{
	Oid			ftsam = get_index_am_oid("fts", true);
	ListCell   *lc;

	if (!OidIsValid(ftsam) || contain_volatile_functions((Node *) others))
		return InvalidOid;
	foreach(lc, rel->indexlist)
	{
		IndexOptInfo *info = (IndexOptInfo *) lfirst(lc);

		if (info->relam != ftsam || info->hypothetical || info->pages == 0 ||
			info->ncolumns != 1 || info->indpred == NIL || !info->predOK)
			continue;
		if (!(info->indexkeys[0] != 0
			  ? (IsA(expr, Var) && ((Var *) expr)->varno == rel->relid &&
				 ((Var *) expr)->varattno == info->indexkeys[0])
			  : (info->indexprs != NIL && equal(linitial(info->indexprs), expr))))
			continue;
		if (predicate_implied_by(others, info->indpred, false))
			return info->indexoid;
	}
	return InvalidOid;
}

/*
 * The bm25 index on `rel` whose indexed expression is `expr`, or InvalidOid.
 * Taken from the planner's own list (rel->indexlist), which leaves out every
 * index a query must not read: one not yet valid (CREATE INDEX CONCURRENTLY in
 * progress -- its file can be empty -- or cancelled, so missing rows) and one
 * too new for this transaction's snapshot (indcheckxmin); its indexprs carry
 * rel's varno, so an expression index matches whatever RTE the table is.  Also
 * skipped: a hypothetical index, one with no blocks (a partitioned index has
 * no storage), and a partial index (it holds only the rows its predicate
 * admits) -- except that the estimator (estimate = true) may use a partial
 * index whose predicate the query implies (predOK), when the rel has no
 * non-partial one: see fts_matchsel.  The count pushdown takes a partial index
 * only through fts_rel_partial_count_index, when its predicate is equivalent
 * to the query's other quals (1.15.0).  1.14.0 and earlier walked
 * RelationGetIndexList, which includes all of these: wrong counts and planning
 * errors (CHANGELOG 1.14.1).  A get_relation_info_hook that prunes
 * rel->indexlist (pg_hint_plan) therefore disables the count pushdown and the
 * df estimate for that rel: safe fallback.
 */
static Oid
fts_rel_bm25_index(RelOptInfo *rel, Node *expr, bool estimate)
{
	Oid			ftsam = get_index_am_oid("fts", true);
	Oid			partial = InvalidOid;
	ListCell   *lc;

	if (!OidIsValid(ftsam))
		return InvalidOid;
	foreach(lc, rel->indexlist)
	{
		IndexOptInfo *info = (IndexOptInfo *) lfirst(lc);

		if (info->relam != ftsam || info->hypothetical ||
			info->pages == 0 || info->ncolumns != 1)
			continue;
		/* predOK is set by check_index_predicates, which set_plain_rel_size
		 * runs before set_baserel_size_estimates (PG 17, 18); before that it
		 * is false (plancat), so an earlier estimate falls back */
		if (info->indpred != NIL && !(estimate && info->predOK))
			continue;
		if (info->indexkeys[0] != 0
			? (IsA(expr, Var) && ((Var *) expr)->varno == rel->relid &&
			   ((Var *) expr)->varattno == info->indexkeys[0])
			: (info->indexprs != NIL && equal(linitial(info->indexprs), expr)))
		{
			if (info->indpred == NIL)
				return info->indexoid;
			if (!OidIsValid(partial))
				partial = info->indexoid;
		}
	}
	return partial;
}

/*
 * fts_matchsel(root, operator, args, varRelid) -> selectivity for `d @@@ q`.
 *
 * The RESTRICT estimator of the @@@ operators (SQL, 1.14.0).  It replaces
 * tsmatchsel, whose default (0.005, so 250 rows per 50k whatever the term) made
 * the planner choose a bitmap scan + Sort for `ORDER BY d <=> q LIMIT k` on an
 * expression index; the Sort then re-evaluated the index expression for every
 * matching row (I11: 21.6 s at 50k rows against 4-7 ms on the ordering scan).
 *
 * For a Const ftsquery whose other side names a bm25 index on the rel, the
 * selectivity is the query's df bound over the segment dictionaries divided by
 * the segment document count (bm25_estimate_matchfrac).  A partial index the
 * query's quals imply (predOK) is used too (1.14.3; 1.14.1-1.14.2 skipped it,
 * so a ranked query over a partial index planned Bitmap + Sort and ordered by
 * fts_distance's corpus-free score, Codeberg #8).  Its fraction is over the
 * predicate's rows and is returned unscaled: the planner multiplies it with
 * the selectivity of the quals that imply the predicate, so scaling it by the
 * index's share of the table would count the predicate twice.  Anything else -- a
 * non-Const query, no bm25 index on that column, a join clause, or a query the
 * segments cannot estimate (bm25_estimate_matchfrac returns -1) -- falls back
 * to tsmatchsel, the estimate before 1.14.0.
 */
PG_FUNCTION_INFO_V1(fts_matchsel);
Datum
fts_matchsel(PG_FUNCTION_ARGS)
{
	PlannerInfo *root = (PlannerInfo *) PG_GETARG_POINTER(0);
	List	   *args = (List *) PG_GETARG_POINTER(2);
	int			varRelid = PG_GETARG_INT32(3);
	Node	   *left,
			   *right,
			   *varside,
			   *constside;
	Const	   *qconst;
	VariableStatData vardata;
	Oid			indexoid = InvalidOid;
	double		frac = -1.0;

	if (list_length(args) != 2)
		return DirectFunctionCall4(tsmatchsel, PG_GETARG_DATUM(0), PG_GETARG_DATUM(1),
								   PG_GETARG_DATUM(2), PG_GETARG_DATUM(3));
	left = (Node *) linitial(args);
	right = (Node *) lsecond(args);

	/* one side a plan-time Const ftsquery, the other the indexed expression */
	if (IsA(right, Const) && !((Const *) right)->constisnull)
	{
		constside = right;
		varside = left;
	}
	else if (IsA(left, Const) && !((Const *) left)->constisnull)
	{
		constside = left;
		varside = right;
	}
	else
		goto fallback;
	qconst = (Const *) constside;

	/* a bm25 index on vardata.rel whose indexed expression is varside; a
	 * join rel (examine_variable with varRelid 0 over two rels) has none */
	examine_variable(root, varside, varRelid, &vardata);
	if (vardata.rel != NULL && IS_SIMPLE_REL(vardata.rel) &&
		vardata.rel->rtekind == RTE_RELATION)
		indexoid = fts_rel_bm25_index(vardata.rel, varside, true);
	ReleaseVariableStats(vardata);

	if (OidIsValid(indexoid))
		frac = bm25_estimate_matchfrac(indexoid,
									   (FtsQuery) DatumGetPointer(qconst->constvalue));
	if (frac >= 0.0)
	{
		CLAMP_PROBABILITY(frac);
		PG_RETURN_FLOAT8(frac);
	}
fallback:
	return DirectFunctionCall4(tsmatchsel, PG_GETARG_DATUM(0), PG_GETARG_DATUM(1),
							   PG_GETARG_DATUM(2), PG_GETARG_DATUM(3));
}

/*
 * fts_current_distance() -> float8: the exact <=> distance the bm25 ordering scan
 * stored for the tuple it most recently returned in this backend.  Only ever
 * placed in a plan by fts_reuse_distance(), directly in the target list of the
 * bm25 IndexScan that sets it, so it is read for the same tuple it was set for.
 * Not meant to be called by users (it is not exposed with a useful meaning
 * outside that position).
 */
PG_FUNCTION_INFO_V1(fts_current_distance);
Datum
fts_current_distance(PG_FUNCTION_ARGS)
{
	PG_RETURN_FLOAT8(fts_current_distance_value);
}

/* ===== count-pushdown CustomScan: path/plan/exec ===== */

typedef struct FtsCountScanState
{
	CustomScanState css;
	Oid			indexoid;
	FtsQuery	query;
	bool		done;
} FtsCountScanState;

static Plan *FtsCountPlanCustomPath(PlannerInfo *root, RelOptInfo *rel,
									struct CustomPath *best_path, List *tlist,
									List *clauses, List *custom_plans);
static Node *FtsCountCreateScanState(CustomScan *cscan);
static void FtsCountBeginScan(CustomScanState *node, EState *estate, int eflags);
static TupleTableSlot *FtsCountExecScan(CustomScanState *node);
static void FtsCountEndScan(CustomScanState *node);
static void FtsCountReScan(CustomScanState *node);

static const CustomPathMethods fts_count_path_methods = {
	.CustomName = "FtsCount",
	.PlanCustomPath = FtsCountPlanCustomPath,
};

static const CustomScanMethods fts_count_scan_methods = {
	.CustomName = "FtsCount",
	.CreateCustomScanState = FtsCountCreateScanState,
};

static const CustomExecMethods fts_count_exec_methods = {
	.CustomName = "FtsCount",
	.BeginCustomScan = FtsCountBeginScan,
	.ExecCustomScan = FtsCountExecScan,
	.EndCustomScan = FtsCountEndScan,
	.ReScanCustomScan = FtsCountReScan,
};

/*
 * Resolve the @@@ operator OID in the extension's schema.  Returns InvalidOid
 * if pg_fts's SQL objects are not installed in this database's search path
 * (then the pushdown simply never triggers).
 */
static Oid
fts_lookup_match_op(void)
{
	if (OidIsValid(fts_match_op))
		return fts_match_op;
	/* @@@ (ftsdoc, ftsquery) */
	fts_match_op = OpernameGetOprid(list_make1(makeString("@@@")),
									TypenameGetTypid("ftsdoc"),
									TypenameGetTypid("ftsquery"));
	return fts_match_op;
}

/*
 * If the RestrictInfo list contains exactly one clause of the form
 *   <indexable expr> @@@ <FtsQuery Const>
 * covered by a bm25 index on `rel`, return the index OID and the query Const;
 * else InvalidOid.
 */
static Oid
fts_find_pushdown_index(PlannerInfo *root, RelOptInfo *rel,
						List *baserestrictinfo, FtsQuery *query_out)
{
	Oid			matchop = fts_lookup_match_op();
	ListCell   *lc;
	OpExpr	   *matchclause = NULL;
	List	   *others = NIL;	/* the quals besides @@@ */

	if (!OidIsValid(matchop))
		return InvalidOid;
	if (rel->reloptkind != RELOPT_BASEREL || rel->rtekind != RTE_RELATION)
		return InvalidOid;

	/*
	 * Exactly one @@@ qual.  Any other quals must be EQUIVALENT to a partial
	 * index's predicate (1.15.0, ROADMAP I17a): see below.
	 */
	foreach(lc, baserestrictinfo)
	{
		RestrictInfo *ri = (RestrictInfo *) lfirst(lc);
		OpExpr	   *op = IsA(ri->clause, OpExpr) ? (OpExpr *) ri->clause : NULL;

		if (op != NULL && op->opno == matchop && list_length(op->args) == 2)
		{
			if (matchclause != NULL)
				return InvalidOid;	/* two @@@ quals */
			matchclause = op;
		}
		else
			others = lappend(others, ri->clause);
	}
	if (matchclause == NULL)
		return InvalidOid;

	/* the right-hand side must be a plan-time constant FtsQuery */
	{
		Node	   *rhs = (Node *) lsecond(matchclause->args);

		if (!IsA(rhs, Const) || ((Const *) rhs)->constisnull)
			return InvalidOid;
		*query_out = (FtsQuery) DatumGetPointer(((Const *) rhs)->constvalue);
	}

	/* a bm25 index on this rel whose expression is the LHS */
	if (others == NIL)
		return fts_rel_bm25_index(rel, (Node *) linitial(matchclause->args), false);
	return fts_rel_partial_count_index(rel, (Node *) linitial(matchclause->args), others);
}

/*
 * create_upper_paths_hook: at the GROUP/AGG stage, if the query is a bare
 * COUNT(*) over a single base rel whose only qual is `col @@@ q` with a bm25
 * index, add a CustomScan path that answers the count from the index.
 */
static void
fts_create_upper_paths(PlannerInfo *root, UpperRelationKind stage,
					   RelOptInfo *input_rel, RelOptInfo *output_rel,
					   void *extra)
{
	Query	   *parse = root->parse;
	RelOptInfo *baserel;
	Oid			indexoid;
	FtsQuery	query;
	CustomPath *cpath;

	if (prev_upper_paths_hook)
		prev_upper_paths_hook(root, stage, input_rel, output_rel, extra);

	if (stage != UPPERREL_GROUP_AGG)
		return;
	/* bare aggregate: exactly one COUNT(*), no GROUP BY / HAVING / DISTINCT / window / set-op */
	if (parse->groupClause || parse->groupingSets || parse->havingQual ||
		parse->distinctClause || parse->hasWindowFuncs || parse->setOperations ||
		parse->hasDistinctOn || list_length(parse->targetList) != 1)
		return;
	if (list_length(parse->rtable) != 1)
		return;
	{
		TargetEntry *te = (TargetEntry *) linitial(parse->targetList);
		Aggref	   *agg;

		if (!IsA(te->expr, Aggref))
			return;
		agg = (Aggref *) te->expr;
		/* count(*) : COUNT with no args, no FILTER, no DISTINCT, no ORDER BY */
		if (agg->aggfnoid != F_COUNT_ ||
			agg->args != NIL || agg->aggfilter != NULL ||
			agg->aggdistinct != NIL || agg->aggorder != NIL)
			return;
	}

	/* the single base rel */
	if (bms_num_members(input_rel->relids) != 1)
		return;
	baserel = find_base_rel(root, bms_singleton_member(input_rel->relids));
	indexoid = fts_find_pushdown_index(root, baserel, baserel->baserestrictinfo,
									   &query);
	if (!OidIsValid(indexoid))
		return;

	/* build the CustomPath -- rows=1.
	 *
	 * Cost model: the count is answered from the bm25 index + the visibility
	 * map (bm25_count_visible_oid), visiting NO heap tuples -- unlike the
	 * Bitmap Index Scan + Aggregate alternative, whose cost scales with the
	 * number of matching heap tuples it must fetch/recheck.  The old estimate
	 * (baserel->pages) priced this at the whole heap and always lost to the
	 * bitmap path even though the VM-based count is measurably faster on
	 * common terms.  Price it as a small dictionary/posting walk (a handful of
	 * index pages, VM-only) so the planner chooses the pushdown when it applies;
	 * this stays an underestimate of the true cost only relative to a full heap
	 * scan, and the pushdown is exact (index-native, no seq fallback). */
	cpath = makeNode(CustomPath);
	cpath->path.pathtype = T_CustomScan;
	cpath->path.parent = output_rel;
	cpath->path.pathtarget = output_rel->reltarget;
	cpath->path.param_info = NULL;
	cpath->path.rows = 1;
	{
		/* index-only walk: a few index pages + the VM, no heap-tuple visits.
		 * Price it at a small fraction of the heap so it beats the Bitmap Index
		 * Scan + Aggregate alternative (whose cost scales with matching-tuple
		 * fetches) yet still scales mildly with table size.  The pushdown is
		 * exact and index-native; this only changes the planner's choice
		 * between two correct count paths. */
		double		c = (double) baserel->pages * 0.01 + 1.0;

		cpath->path.startup_cost = 0.0;
		cpath->path.total_cost = c;
	}
	cpath->flags = 0;
	cpath->custom_paths = NIL;
	{
		/*
		 * Carry the query into the plan as a proper VARLENA Const, not a bare
		 * INTERNALOID pointer.  FtsQuery is a varlena blob; an INTERNALOID Const
		 * (pass-by-value, typlen 8) makes copyObject/the plan cache copy only the
		 * 8-byte POINTER, so a cached or re-executed plan (e.g. a count(*) inside
		 * a plpgsql loop) dereferences the query after its planning context is
		 * freed -- reading garbage (a bogus nitems), underflowing the RPN eval
		 * stack, and crashing (SIGSEGV) or returning wrong counts.  Storing it as
		 * a varlena Const (typlen -1, byval false) of the ftsquery type makes
		 * datumCopy() deep-copy the whole blob with the plan, so it lives exactly
		 * as long as the plan that references it.  Copy into the current (planner)
		 * context up front so the Const owns its own copy.
		 */
		Oid			ftsqueryoid = TypenameGetTypid("ftsquery");
		Datum		qcopy = datumCopy(PointerGetDatum(query), false, -1);

		cpath->custom_private =
			list_make2(makeInteger((int) indexoid),
					   makeConst(OidIsValid(ftsqueryoid) ? ftsqueryoid : BYTEAOID,
								 -1, InvalidOid, -1, qcopy, false, false));
	}
	cpath->methods = &fts_count_path_methods;
	add_path(output_rel, (Path *) cpath);
}

static Plan *
FtsCountPlanCustomPath(PlannerInfo *root, RelOptInfo *rel,
					   struct CustomPath *best_path, List *tlist,
					   List *clauses, List *custom_plans)
{
	CustomScan *cscan = makeNode(CustomScan);

	cscan->scan.plan.targetlist = tlist;
	cscan->scan.plan.qual = NIL;
	cscan->scan.scanrelid = 0;	/* no base rel scanned at exec time */
	cscan->custom_scan_tlist = tlist;
	cscan->custom_private = best_path->custom_private;
	cscan->methods = &fts_count_scan_methods;
	return &cscan->scan.plan;
}

static Node *
FtsCountCreateScanState(CustomScan *cscan)
{
	FtsCountScanState *st = (FtsCountScanState *) newNode(sizeof(FtsCountScanState),
														 T_CustomScanState);
	Const	   *qc;

	st->css.methods = &fts_count_exec_methods;
	st->indexoid = (Oid) intVal(linitial(cscan->custom_private));
	qc = (Const *) lsecond(cscan->custom_private);
	st->query = (FtsQuery) DatumGetPointer(qc->constvalue);
	st->done = false;
	return (Node *) st;
}

static void
FtsCountBeginScan(CustomScanState *node, EState *estate, int eflags)
{
	/* nothing to set up beyond the tuple slot the executor made */
}

static TupleTableSlot *
FtsCountExecScan(CustomScanState *node)
{
	FtsCountScanState *st = (FtsCountScanState *) node;
	TupleTableSlot *slot = node->ss.ps.ps_ResultTupleSlot;
	int64		c;

	if (st->done)
		return NULL;
	st->done = true;

	c = bm25_count_visible_oid(st->indexoid, st->query);

	ExecClearTuple(slot);
	slot->tts_values[0] = Int64GetDatum(c);
	slot->tts_isnull[0] = false;
	ExecStoreVirtualTuple(slot);
	return slot;
}

static void
FtsCountEndScan(CustomScanState *node)
{
}

static void
FtsCountReScan(CustomScanState *node)
{
	((FtsCountScanState *) node)->done = false;
}

/* ===== module init ===== */

void		_PG_init(void);

#ifdef PG_FTS_TEST_HOOKS
/*
 * Test-only: a scan pauses on this advisory key right after snapshotting the
 * metapage in bm25_collect_matches, so a concurrent session can free + recycle
 * the snapshotted segment's pages in exactly the vulnerable window (the A1
 * scan-vs-merge race).  0 = off (default, and the only value in production).
 * Guarded by -DPG_FTS_TEST_HOOKS so the hook does not exist in a normal build.
 */
int			pg_fts_test_pause_advisory_key = 0;
int			pg_fts_test_flush_pause_advisory_key = 0;
bool		pg_fts_test_cache_build_error = false;
#endif

void
_PG_init(void)
{
	RegisterXactCallback(bm25_maint_xact_reset, NULL);
	bm25_init_reloptions();
	RegisterCustomScanMethods(&fts_count_scan_methods);

	/*
	 * Cap (in MB) on the total index size for which an index BUILD finalizes to
	 * a single optimal segment.  Above this, the build stops at a bounded,
	 * size-tiered set of segments (LSM-style) so it always converges instead of
	 * doing one giant single-backend collapse that can run for hours on a huge,
	 * high-vocabulary corpus.  Ranked scans then traverse a bounded handful of
	 * segments (a small, fixed cost); run fts_merge() in a maintenance window to
	 * collapse to one when desired.  0 = always collapse (the historical behavior).
	 */
	DefineCustomIntVariable("pg_fts.build_collapse_max_mb",
							"Max total index size (MB) for which a build finalizes to a single segment; larger builds stop at a bounded tiered set.",
							"Above this, an index build leaves a bounded, size-tiered set of segments so it always converges; run fts_merge() to collapse to one. 0 = always collapse.",
							&pg_fts_build_collapse_max_mb,
							4096, 0, INT_MAX,
							PGC_USERSET, GUC_UNIT_MB, NULL, NULL, NULL);

	DefineCustomBoolVariable("pg_fts.bestfirst",
							 "Single-term, AND and phrase ranked queries visit posting blocks in descending score-bound order and stop as soon as no remaining block can enter the top-k.",
							 "Results are identical; off uses the docid-order paths (block-max WAND, or exhaustive scoring above pg_fts.dense_score_min_df).",
							 &pg_fts_bestfirst,
							 true,
							 PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomIntVariable("pg_fts.dense_score_min_df",
							"Single-term ranked queries on a term with at least this many postings (in one segment) are scored exhaustively instead of with block-max WAND; 0 disables.",
							"WAND prunes almost nothing for a very common term, so scoring every posting in a tight loop is faster; results are identical.",
							&pg_fts_dense_score_min_df,
							32768, 0, INT_MAX,
							PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomBoolVariable("pg_fts.shared_doclen",
							 "Keep one server-wide copy of each index segment's document-length array in shared memory, instead of one per backend.",
							 "Ranked results are identical either way; with many concurrent backends the shared copy is what keeps throughput from falling. Off restores the 1.9 per-backend copies.",
							 &pg_fts_shared_doclen,
							 true,
							 PGC_SUSET, 0, NULL, NULL, NULL);

	DefineCustomBoolVariable("pg_fts.lazy_phrase",
							 "Ranked phrase queries on a positions=on index check adjacency per candidate instead of building the full phrase match set first.",
							 "Results are identical; off restores the pre-1.9.1 collect-then-rank path.",
							 &pg_fts_lazy_phrase,
							 true,
							 PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomIntVariable("pg_fts.doclen_cache_mb",
							"Per-backend memory budget (MB) for the resident slot-indexed document-length arrays used by ranked scans; 0 disables.",
							"Each backend decodes an index's doclen sidecar once per segment-directory generation into a dense array (about 2.6 bytes per document) so scoring reads a document's length with two array reads. A segment that does not fit keeps the page-directory lookup.",
							&pg_fts_doclen_cache_mb,
							64, 0, 1024,
							PGC_USERSET, GUC_UNIT_MB, NULL, NULL, NULL);

	DefineCustomIntVariable("pg_fts.phrase_pos_budget_mb",
							"Per-segment memory budget (MB) for decoding a positional phrase/NEAR filter's posting lists; above it the segment falls back to the heap recheck.",
							"A positional phrase decodes every phrase term's full position list for a segment at once, so a common-word phrase can take tens of GB. When a segment's estimated positional decode exceeds this, the phrase is evaluated as AND for candidates and the heap recheck enforces adjacency (identical results, bounded memory); 0 disables the cap.",
							&pg_fts_phrase_pos_budget_mb,
							256, 0, INT_MAX,
							PGC_USERSET, GUC_UNIT_MB, NULL, NULL, NULL);

	DefineCustomIntVariable("pg_fts.pending_flush_threshold",
							"Pending documents past which an insert flushes the pending list into a segment; 0 disables.",
							"Ranked scans read every pending document, so a long pending list slows them in proportion. The insert that finds the list at this length flushes it (other inserters do not wait); 0 leaves flushing to VACUUM and fts_merge only.",
							&pg_fts_pending_flush_threshold,
							20000, 0, INT_MAX,
							PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomIntVariable("pg_fts.build_mem_ceiling_mb",
							"Per-participant build flush-budget growth ceiling (MB); 0 = 2*maintenance_work_mem.",
							"Raise to trade RAM for fewer, larger segments on a very large build so its segment count stays under the cap. Peak build memory is about (max_parallel_maintenance_workers + 1) * this. 0 keeps the memory-safe default ceiling.",
							&pg_fts_build_mem_ceiling_mb,
							0, 0, INT_MAX,
							PGC_USERSET, GUC_UNIT_MB, NULL, NULL, NULL);

#ifdef PG_FTS_TEST_HOOKS
	/*
	 * TEST-ONLY build.  This GUC only exists when compiled with
	 * -DPG_FTS_TEST_HOOKS (never in a release build recipe -- Makefile, meson,
	 * and flake all omit it).  Announce loudly at load so a test-hook build can
	 * never be mistaken for, or silently shipped as, a production build.
	 */
	ereport(WARNING,
			(errmsg("pg_fts was built with PG_FTS_TEST_HOOKS: this is a TEST build, not for production")));
	DefineCustomIntVariable("pg_fts.test_pause_advisory_key",
							"TEST-ONLY: advisory key a scan waits on mid-collect (0=off).",
							NULL,
							&pg_fts_test_pause_advisory_key,
							0, 0, INT_MAX,
							PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomIntVariable("pg_fts.test_flush_pause_advisory_key",
							"TEST-ONLY: advisory key a pending flush waits on after publishing its segment (0=off).",
							NULL,
							&pg_fts_test_flush_pause_advisory_key,
							0, 0, INT_MAX,
							PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomBoolVariable("pg_fts.test_cache_build_error",
							 "TEST-ONLY: raise an ERROR in the middle of the relcache cache rebuild.",
							 NULL,
							 &pg_fts_test_cache_build_error,
							 false,
							 PGC_USERSET, 0, NULL, NULL, NULL);
#endif

	prev_upper_paths_hook = create_upper_paths_hook;
	create_upper_paths_hook = fts_create_upper_paths;
	prev_planner_hook = planner_hook;
	planner_hook = fts_planner;
}
