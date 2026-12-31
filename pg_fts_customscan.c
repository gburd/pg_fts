/*-------------------------------------------------------------------------
 *
 * pg_fts_customscan.c
 *	  CustomScan providers for pg_fts:
 *	    1. COUNT pushdown -- answer  SELECT count(*) ... WHERE col @@@ q
 *	       from the bm25 index (VM-based bulk count) instead of a bitmap heap
 *	       scan, ~3x faster on a common term.
 *	    2. After planning, give ORDER BY d <=> q the index's statistics and the
 *	       scan's LIMIT (fts_planner, fts_executor_start).
 *
 * The provider is installed by _PG_init via create_upper_paths_hook.  It is
 * strictly additive: a candidate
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
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "optimizer/tlist.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_language.h"
#include "catalog/pg_am.h"
#include "utils/selfuncs.h"
#include "utils/spccache.h"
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
static set_rel_pathlist_hook_type prev_rel_pathlist_hook = NULL;
static ExecutorStart_hook_type prev_executor_start_hook = NULL;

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
 * Is funcid pg_fts's own C function `symbol`?  Decided from pg_proc, not by
 * looking a name up, so it holds whatever the search_path is.
 */
static bool
fts_is_own_function(Oid funcid, const char *symbol)
{
	HeapTuple	tup;
	bool		isnull;
	bool		ok;
	Datum		src;

	if (funcid < FirstNormalObjectId)
		return false;
	tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcid));
	if (!HeapTupleIsValid(tup))
		return false;
	src = SysCacheGetAttr(PROCOID, tup, Anum_pg_proc_prosrc, &isnull);
	ok = ((Form_pg_proc) GETSTRUCT(tup))->prolang == ClanguageId && !isnull &&
		strcmp(TextDatumGetCString(src), symbol) == 0;
	ReleaseSysCache(tup);
	return ok;
}

/* Is this expression pg_fts's `ftsdoc <=> ftsquery`, in either argument order? */
static bool
fts_is_distance_op(Node *node, bool *doc_first)
{
	OpExpr	   *op = (OpExpr *) node;
	Oid			fn;

	if (!IsA(node, OpExpr) || list_length(op->args) != 2 ||
		op->opresulttype != FLOAT8OID)
		return false;
	fn = OidIsValid(op->opfuncid) ? op->opfuncid : get_opcode(op->opno);
	*doc_first = fts_is_own_function(fn, "fts_distance");
	return *doc_first || fts_is_own_function(fn, "fts_distance_commutator");
}

static bool
fts_is_bm25_indexscan(IndexScan *scan)
{
	Relation	irel;
	bool		isfts;

	/* a cached plan starts with its tables locked but not yet its indexes */
	irel = index_open(scan->indexid, AccessShareLock);
	isfts = (irel->rd_indam != NULL && irel->rd_indam->amgettuple == bm25_gettuple);
	index_close(irel, NoLock);
	return isfts;
}

/* Is this path an fts index scan that returns rows in `<=>` order? */
static bool
fts_is_ordering_path(Path *path)
{
	IndexPath  *ipath = (IndexPath *) path;
	bool		doc_first;

	return IsA(path, IndexPath) && ipath->indexorderbys != NIL &&
		fts_is_distance_op((Node *) linitial(ipath->indexorderbys), &doc_first);
}

static void
fts_hint_indexscan(IndexScan *scan, Limit *limit)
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
	if (orig->constisnull)
		return;

	q = (FtsQuery) PG_DETOAST_DATUM(orig->constvalue);
	if (q->flags == (uint16) k)
		return;					/* this plan was already hinted */
	q = (FtsQuery) DatumGetPointer(datumCopy(PointerGetDatum(q), false, -1));
	q->flags = (uint16) k;
	repl = makeConst(orig->consttype, orig->consttypmod, orig->constcollid,
					 -1, PointerGetDatum(q), false, false);
	repl->location = orig->location;
	lsecond(op->args) = repl;
}

/*
 * ===== Corpus statistics for `ftsdoc <=> ftsquery` =====
 *
 * The operator sees one document and one query, so on its own it can only give
 * a neutral score: every term counts as equally rare.  The ordering scan ranks
 * with the index's statistics.  A plan that sorts instead (LIMIT near the match
 * count, a filter with its own index, a second sort key, DESC, a join) would
 * therefore return a different order, and no cost estimate can rule those plans
 * out.
 *
 * So once the plan is final, every `<=>` whose document side is an expression
 * an fts index covers gets that index as a hidden third argument, and
 * fts_distance() then scores with the index's statistics.  The plan's shape is
 * never changed.  All of a plan's expressions must be treated alike: a join on
 * the distance compares two of them.  A `<=>` no index covers, or one computed
 * above an Append (each child has its own index), keeps the neutral score.
 */
typedef struct FtsAdjust
{
	PlannedStmt *stmt;
	MemoryContext plancxt;		/* where the plan lives */
	List	   *params;			/* FtsParamSource, once params_known */
	bool		params_known;
} FtsAdjust;

/* Where the value of an executor parameter comes from. */
typedef struct FtsParamSource
{
	int			paramid;
	Plan	   *plan;			/* node that computes it */
	Node	   *expr;
} FtsParamSource;

typedef struct FtsBaseContext
{
	FtsAdjust  *adj;
	Plan	   *plan;			/* node the expression belongs to */
	bool		excluded;		/* its INNER_VARs are ON CONFLICT's EXCLUDED */
	Plan	   *scan;			/* out: scan node its Vars come from */
	Index		rti;			/* out: that scan's range table index */
	bool		failed;
} FtsBaseContext;

typedef void (*fts_plan_visitor) (Plan *plan, FtsAdjust *adj);

static void
fts_walk_plan(Plan *plan, fts_plan_visitor visit, FtsAdjust *adj)
{
	List	   *children = NIL;
	ListCell   *lc;

	if (plan == NULL)
		return;
	check_stack_depth();
	visit(plan, adj);
	fts_walk_plan(outerPlan(plan), visit, adj);
	fts_walk_plan(innerPlan(plan), visit, adj);
	if (IsA(plan, Append))
		children = ((Append *) plan)->appendplans;
	else if (IsA(plan, MergeAppend))
		children = ((MergeAppend *) plan)->mergeplans;
	else if (IsA(plan, BitmapAnd))
		children = ((BitmapAnd *) plan)->bitmapplans;
	else if (IsA(plan, BitmapOr))
		children = ((BitmapOr *) plan)->bitmapplans;
	else if (IsA(plan, CustomScan))
		children = ((CustomScan *) plan)->custom_plans;
	else if (IsA(plan, SubqueryScan))
		fts_walk_plan(((SubqueryScan *) plan)->subplan, visit, adj);
	foreach(lc, children)
		fts_walk_plan((Plan *) lfirst(lc), visit, adj);
}

static void
fts_walk_statement(fts_plan_visitor visit, FtsAdjust *adj)
{
	ListCell   *lc;

	fts_walk_plan(adj->stmt->planTree, visit, adj);
	foreach(lc, adj->stmt->subplans)
		fts_walk_plan((Plan *) lfirst(lc), visit, adj);
}

/* The fields of a plan node that hold expressions evaluated per row. */
static List *
fts_plan_exprs(Plan *plan)
{
	List	   *r = list_make2(&plan->targetlist, &plan->qual);

	switch (nodeTag(plan))
	{
		case T_NestLoop:
			r = lappend(r, &((Join *) plan)->joinqual);
			break;
		case T_MergeJoin:
			r = lappend(r, &((Join *) plan)->joinqual);
			r = lappend(r, &((MergeJoin *) plan)->mergeclauses);
			break;
		case T_HashJoin:
			r = lappend(r, &((Join *) plan)->joinqual);
			r = lappend(r, &((HashJoin *) plan)->hashclauses);
			r = lappend(r, &((HashJoin *) plan)->hashkeys);
			break;
		case T_Hash:
			r = lappend(r, &((Hash *) plan)->hashkeys);
			break;
		case T_IndexScan:
			r = lappend(r, &((IndexScan *) plan)->indexqual);
			r = lappend(r, &((IndexScan *) plan)->indexqualorig);
			break;
		case T_IndexOnlyScan:
			r = lappend(r, &((IndexOnlyScan *) plan)->indexqual);
			r = lappend(r, &((IndexOnlyScan *) plan)->recheckqual);
			break;
		case T_BitmapIndexScan:
			r = lappend(r, &((BitmapIndexScan *) plan)->indexqual);
			r = lappend(r, &((BitmapIndexScan *) plan)->indexqualorig);
			break;
		case T_BitmapHeapScan:
			r = lappend(r, &((BitmapHeapScan *) plan)->bitmapqualorig);
			break;
		case T_FunctionScan:
			r = lappend(r, &((FunctionScan *) plan)->functions);
			break;
		case T_ValuesScan:
			r = lappend(r, &((ValuesScan *) plan)->values_lists);
			break;
		case T_ModifyTable:
			r = lappend(r, &((ModifyTable *) plan)->returningLists);
			r = lappend(r, &((ModifyTable *) plan)->mergeActionLists);
			r = lappend(r, &((ModifyTable *) plan)->onConflictSet);
			r = lappend(r, &((ModifyTable *) plan)->onConflictWhere);
			break;
		default:
			break;
	}
	return r;
}

static void
fts_add_param_source(FtsAdjust *adj, int paramid, Plan *plan, Node *expr)
{
	FtsParamSource *src = (FtsParamSource *) palloc(sizeof(FtsParamSource));

	src->paramid = paramid;
	src->plan = plan;
	src->expr = expr;
	adj->params = lappend(adj->params, src);
}

typedef struct FtsSubPlanContext
{
	FtsAdjust  *adj;
	Plan	   *plan;
} FtsSubPlanContext;

static bool
fts_subplan_params_walker(Node *node, FtsSubPlanContext *ctx)
{
	if (node == NULL)
		return false;
	if (IsA(node, SubPlan))
	{
		ListCell   *id,
				   *arg;

		forboth(id, ((SubPlan *) node)->parParam, arg, ((SubPlan *) node)->args)
			fts_add_param_source(ctx->adj, lfirst_int(id), ctx->plan, (Node *) lfirst(arg));
	}
	return expression_tree_walker(node, fts_subplan_params_walker, ctx);
}

/* What a plan node passes down: a nested loop to its inner side, a correlated
 * subquery's caller to the subquery. */
static void
fts_collect_params(Plan *plan, FtsAdjust *adj)
{
	FtsSubPlanContext ctx;
	ListCell   *lc;

	if (IsA(plan, NestLoop))
		foreach(lc, ((NestLoop *) plan)->nestParams)
		{
			NestLoopParam *nlp = (NestLoopParam *) lfirst(lc);

			fts_add_param_source(adj, nlp->paramno, plan, (Node *) nlp->paramval);
		}
	ctx.adj = adj;
	ctx.plan = plan;
	foreach(lc, fts_plan_exprs(plan))
		(void) fts_subplan_params_walker(*(Node **) lfirst(lc), &ctx);
}

/* The source of a parameter that is set before its reader runs, or NULL. */
static FtsParamSource *
fts_param_source(FtsAdjust *adj, Param *param)
{
	ListCell   *lc;

	if (param->paramkind != PARAM_EXEC)
		return NULL;
	if (!adj->params_known)
	{
		adj->params_known = true;
		fts_walk_statement(fts_collect_params, adj);
	}
	foreach(lc, adj->params)
		if (((FtsParamSource *) lfirst(lc))->paramid == param->paramid)
			return (FtsParamSource *) lfirst(lc);
	return NULL;
}

/* Rewrite an expression of a plan node in terms of the table it reads. */
static Node *
fts_base_expr_mutator(Node *node, FtsBaseContext *ctx)
{
	Plan	   *plan = ctx->plan;
	Plan	   *child = NULL;	/* the node whose output `expr` belongs to */
	Node	   *expr = NULL;
	bool		excluded = ctx->excluded;
	Node	   *result;

	if (node == NULL || ctx->failed)
		return NULL;
	if (IsA(node, Param))
	{
		FtsParamSource *src = fts_param_source(ctx->adj, (Param *) node);

		if (src == NULL)
			return (Node *) copyObject(node);
		child = src->plan;
		expr = src->expr;
	}
	else if (IsA(node, Var))
	{
		Var		   *var = (Var *) node;
		List	   *tlist = NIL;
		TargetEntry *tle;

		if (var->varno == INDEX_VAR)
		{
			child = plan;
			if (IsA(plan, IndexOnlyScan))
				tlist = ((IndexOnlyScan *) plan)->indextlist;
		}
		else
		{
			if (var->varno == OUTER_VAR)
				child = outerPlan(plan);
			else if (var->varno == INNER_VAR)
				child = !IsA(plan, ModifyTable) ? innerPlan(plan) :
					excluded ? NULL : outerPlan(plan);	/* MERGE's source */
			else if (IsA(plan, SubqueryScan))
				child = ((SubqueryScan *) plan)->subplan;
			else if (IsA(plan, CteScan))
				child = (Plan *) list_nth(ctx->adj->stmt->subplans,
										  ((CteScan *) plan)->ctePlanId - 1);
			else if (ctx->rti == 0 || ctx->rti == (Index) var->varno)
			{
				ctx->rti = var->varno;
				ctx->scan = plan;
				var = (Var *) copyObject(var);
#if PG_VERSION_NUM >= 180000
				var->varreturningtype = VAR_RETURNING_DEFAULT;
#endif
				return (Node *) var;
			}
			/* the arms of a recursive query can read different tables */
			if (child != NULL && !IsA(child, RecursiveUnion))
				tlist = child->targetlist;
		}
		tle = get_tle_by_resno(tlist, var->varattno);
		if (tle != NULL)
			expr = (Node *) tle->expr;
	}
	else
		return expression_tree_mutator(node, fts_base_expr_mutator, ctx);

	if (expr == NULL)
	{
		ctx->failed = true;
		return NULL;
	}
	ctx->plan = child;
	ctx->excluded = false;
	result = fts_base_expr_mutator(expr, ctx);
	ctx->plan = plan;
	ctx->excluded = excluded;
	return result;
}

/* Does the plan below a table scan read this index? */
static bool
fts_scan_uses_index(Plan *plan, Oid indexoid)
{
	List	   *children = NIL;
	ListCell   *lc;

	if (plan == NULL)
		return false;
	if (IsA(plan, IndexScan))
		return ((IndexScan *) plan)->indexid == indexoid;
	if (IsA(plan, BitmapIndexScan))
		return ((BitmapIndexScan *) plan)->indexid == indexoid;
	if (IsA(plan, BitmapAnd))
		children = ((BitmapAnd *) plan)->bitmapplans;
	else if (IsA(plan, BitmapOr))
		children = ((BitmapOr *) plan)->bitmapplans;
	else if (IsA(plan, BitmapHeapScan))
		return fts_scan_uses_index(outerPlan(plan), indexoid);
	foreach(lc, children)
		if (fts_scan_uses_index((Plan *) lfirst(lc), indexoid))
			return true;
	return false;
}

/* Do a table scan's conditions admit only rows this index holds? */
static bool
fts_scan_within_index(Plan *scan, Index rti, Relation irel)
{
	List	   *predicate = RelationGetIndexPredicate(irel);
	List	   *quals = scan->qual;

	if (predicate == NIL)
		return true;
	if (IsA(scan, IndexScan))
		quals = list_concat_copy(quals, ((IndexScan *) scan)->indexqualorig);
	else if (IsA(scan, BitmapHeapScan))
		quals = list_concat_copy(quals, ((BitmapHeapScan *) scan)->bitmapqualorig);
	ChangeVarNodes((Node *) predicate, 1, rti, 0);
	return predicate_implied_by(predicate, quals, false);
}

/*
 * The fts index whose statistics score `doc`, an expression of ctx->plan, or
 * InvalidOid.  The index the plan reads wins.  Another one must hold every row
 * the scan can return.
 */
static Oid
fts_rank_index(FtsBaseContext *ctx, Node *doc)
{
	RangeTblEntry *rte;
	Relation	rel;
	List	   *indexes;
	ListCell   *lc;
	Oid			found = InvalidOid;

	doc = fts_base_expr_mutator(doc, ctx);
	if (ctx->failed || ctx->rti == 0)
		return InvalidOid;
	rte = rt_fetch(ctx->rti, ctx->adj->stmt->rtable);
	if (rte->rtekind != RTE_RELATION ||
		(rte->relkind != RELKIND_RELATION && rte->relkind != RELKIND_MATVIEW))
		return InvalidOid;

	rel = table_open(rte->relid, AccessShareLock);
	indexes = RelationGetIndexList(rel);
	foreach(lc, indexes)
	{
		Relation	irel = index_open(lfirst_oid(lc), AccessShareLock);
		Oid			indexoid = RelationGetRelid(irel);
		bool		used = fts_scan_uses_index(ctx->scan, indexoid);

		if (irel->rd_indam->amgettuple == bm25_gettuple &&
			irel->rd_index->indisvalid && (used || !OidIsValid(found)))
		{
			AttrNumber	att = irel->rd_index->indkey.values[0];
			bool		match;

			if (att != 0)
			{
				Node	   *col = doc;

				while (IsA(col, RelabelType))	/* a domain over ftsdoc */
					col = (Node *) ((RelabelType *) col)->arg;
				match = IsA(col, Var) && ((Var *) col)->varattno == att;
			}
			else
			{
				Node	   *expr = (Node *) linitial(RelationGetIndexExpressions(irel));

				ChangeVarNodes(expr, 1, ctx->rti, 0);
				match = equal(expr, doc);
			}
			if (match && (used || fts_scan_within_index(ctx->scan, ctx->rti, irel)))
				found = indexoid;
		}
		index_close(irel, NoLock);
		if (used && found == indexoid)
			break;
	}
	list_free(indexes);
	table_close(rel, NoLock);
	return found;
}

typedef struct FtsRankContext
{
	FtsAdjust  *adj;
	Plan	   *plan;
	bool		excluded;		/* see FtsBaseContext */
	Node	   *scanned;		/* the distance this ordering scan already
								 * computed and may hand over, else NULL */
	Oid			currentfn;		/* fts_current_distance() */
	Oid			distancefn;		/* the operator's function in `scanned` */
} FtsRankContext;

/*
 * Can calling this function run a query, and with it another ordering scan?
 * Of the built-in functions only volatile ones can (ts_rewrite(), for example).
 * Any other might, unless it is in this library (fts_snippet() beside a ranked
 * query is common).
 */
static bool
fts_function_runs_query(Oid funcid, void *context)
{
	Oid			own = ((FtsRankContext *) context)->distancefn;
	HeapTuple	tup[2];
	Datum		lib[2] = {0};
	bool		isnull[2] = {true, true};
	bool		same = false;
	int			i;

	if (funcid == own)
		return false;
	if (funcid < FirstNormalObjectId)
		return func_volatile(funcid) == PROVOLATILE_VOLATILE;
	for (i = 0; i < 2; i++)
	{
		tup[i] = SearchSysCache1(PROCOID, ObjectIdGetDatum(i == 0 ? funcid : own));
		if (HeapTupleIsValid(tup[i]))
			lib[i] = SysCacheGetAttr(PROCOID, tup[i], Anum_pg_proc_probin, &isnull[i]);
	}
	if (!isnull[0] && !isnull[1])
		same = strcmp(TextDatumGetCString(lib[0]), TextDatumGetCString(lib[1])) == 0;
	for (i = 0; i < 2; i++)
		if (HeapTupleIsValid(tup[i]))
			ReleaseSysCache(tup[i]);
	return !same;
}

/* Can evaluating this, apart from `scanned` itself, run a query? */
static bool
fts_may_run_query(Node *node, FtsRankContext *ctx)
{
	if (node == NULL || equal(node, ctx->scanned))
		return false;
	if (IsA(node, SubPlan) || IsA(node, AlternativeSubPlan) ||
		check_functions_in_node(node, fts_function_runs_query, ctx))
		return true;
	/* an uncorrelated subquery runs when its result is first asked for */
	if (IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXEC &&
		fts_param_source(ctx->adj, (Param *) node) == NULL)
		return true;
	return expression_tree_walker(node, fts_may_run_query, ctx);
}

/*
 * An ordering scan has just computed the distance of the row it returns, and
 * leaves it where fts_current_distance() can read it: that saves re-reading and
 * re-scoring the document.  It is only valid until the next ordering scan step
 * in this backend, so not if something evaluated between the two could run a
 * query, and not when a row lock can re-evaluate the row without the scan.
 */
static void
fts_allow_reuse(FtsRankContext *ctx)
{
	IndexScan  *scan = (IndexScan *) ctx->plan;
	PlannedStmt *stmt = ctx->adj->stmt;
	OpExpr	   *orig;
	OpExpr	   *cond;
	Oid			fn;
	bool		doc_first;
	bool		unsafe;

	if (!IsA(scan, IndexScan) || list_length(scan->indexorderbyorig) != 1 ||
		!fts_is_bm25_indexscan(scan) || stmt->commandType != CMD_SELECT ||
		stmt->hasModifyingCTE || stmt->rowMarks != NIL)
		return;
	orig = (OpExpr *) linitial(scan->indexorderbyorig);
	if (!fts_is_distance_op((Node *) orig, &doc_first))
		return;
	ctx->distancefn = orig->opfuncid;
	ctx->scanned = (Node *) orig;
	unsafe = fts_may_run_query((Node *) scan->scan.plan.targetlist, ctx) ||
		fts_may_run_query((Node *) scan->scan.plan.qual, ctx);

	/* the condition is evaluated again too, unless it is one key with the query
	 * ranked by (bm25_rescan) */
	cond = scan->indexqual != NIL ? (OpExpr *) linitial(scan->indexqual) : NULL;
	if (cond != NULL &&
		!(list_length(scan->indexqual) == 1 && IsA(cond, OpExpr) &&
		  equal(lsecond(cond->args), doc_first ? lsecond(orig->args) : linitial(orig->args))))
		unsafe |= fts_may_run_query((Node *) scan->indexqualorig, ctx);

	fn = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid,
						 CStringGetDatum("fts_current_distance"),
						 PointerGetDatum(buildoidvector(NULL, 0)),
						 ObjectIdGetDatum(get_func_namespace(orig->opfuncid)));
	if (!unsafe && fts_is_own_function(fn, "fts_current_distance"))
		ctx->currentfn = fn;	/* absent before 1.9.0's SQL */
	else
		ctx->scanned = NULL;
}

static bool
fts_has_distance_walker(Node *node, void *context)
{
	bool		doc_first;

	if (node == NULL)
		return false;
	if (fts_is_distance_op(node, &doc_first))
		return true;
	return expression_tree_walker(node, fts_has_distance_walker, context);
}

/* The call that replaces this expression, or NULL to leave it alone. */
static Node *
fts_ranked_call(Node *node, FtsRankContext *ctx)
{
	OpExpr	   *op = (OpExpr *) node;
	FtsBaseContext base = {0};
	bool		doc_first;
	Oid			indexoid;

	if (!fts_is_distance_op(node, &doc_first))
		return NULL;
	if (ctx->scanned != NULL && equal(node, ctx->scanned))
		return (Node *) makeFuncExpr(ctx->currentfn, FLOAT8OID, NIL,
									 InvalidOid, InvalidOid,
									 COERCE_EXPLICIT_CALL);
	base.adj = ctx->adj;
	base.plan = ctx->plan;
	base.excluded = ctx->excluded;
	indexoid = fts_rank_index(&base, doc_first ? linitial(op->args) : lsecond(op->args));
	if (!OidIsValid(indexoid))
		return NULL;
	return (Node *) makeFuncExpr(op->opfuncid, FLOAT8OID,
								 lappend((List *) copyObject(op->args),
										 makeConst(REGCLASSOID, -1, InvalidOid,
												   sizeof(Oid),
												   ObjectIdGetDatum(indexoid),
												   false, true)),
								 InvalidOid, op->inputcollid,
								 COERCE_EXPLICIT_CALL);
}

static bool
fts_has_ranked_walker(Node *node, FtsRankContext *ctx)
{
	if (node == NULL)
		return false;
	if (fts_ranked_call(node, ctx) != NULL)
		return true;
	return expression_tree_walker(node, fts_has_ranked_walker, ctx);
}

static Node *
fts_rank_mutator(Node *node, FtsRankContext *ctx)
{
	Node	   *call;

	if (node == NULL)
		return NULL;
	call = fts_ranked_call(node, ctx);
	if (call != NULL)
		return call;
	return expression_tree_mutator(node, fts_rank_mutator, ctx);
}

static void
fts_adjust_node(Plan *plan, FtsAdjust *adj)
{
	FtsRankContext ctx = {0};
	MemoryContext old;
	ListCell   *lc;

	ctx.adj = adj;
	ctx.plan = plan;
	if (IsA(plan, Limit) && outerPlan(plan) != NULL && IsA(outerPlan(plan), IndexScan) &&
		fts_is_bm25_indexscan((IndexScan *) outerPlan(plan)))
	{
		old = MemoryContextSwitchTo(adj->plancxt);
		fts_hint_indexscan((IndexScan *) outerPlan(plan), (Limit *) plan);
		MemoryContextSwitchTo(old);
	}

	foreach(lc, fts_plan_exprs(plan))
	{
		Node	  **field = (Node **) lfirst(lc);

		if (!fts_has_distance_walker(*field, NULL))
			continue;
		ctx.scanned = NULL;
		if (field == (Node **) &plan->targetlist)
			fts_allow_reuse(&ctx);
		ctx.excluded = IsA(plan, ModifyTable) &&
			(field == (Node **) &((ModifyTable *) plan)->onConflictSet ||
			 field == &((ModifyTable *) plan)->onConflictWhere);
		/* only if something changes, so that adjusting a cached plan again
		 * allocates nothing in the plan's memory */
		if (!fts_has_ranked_walker(*field, &ctx))
			continue;
		old = MemoryContextSwitchTo(adj->plancxt);
		*field = fts_rank_mutator(*field, &ctx);
		MemoryContextSwitchTo(old);
	}
}

/*
 * Adjust a finished plan in place.  Doing it twice changes nothing.  The plan
 * lists every function it calls that is not built in, so most plans need only
 * the first test.
 */
static void
fts_adjust_statement(PlannedStmt *stmt)
{
	FtsAdjust	adj = {0};
	MemoryContext work,
				old;
	ListCell   *lc;
	bool		calls_functions = false;

	foreach(lc, stmt->invalItems)
		if (((PlanInvalItem *) lfirst(lc))->cacheId == PROCOID)
			calls_functions = true;
	if (!calls_functions)
		return;
	adj.stmt = stmt;
	adj.plancxt = GetMemoryChunkContext(stmt);
	work = AllocSetContextCreate(CurrentMemoryContext, "pg_fts plan adjustment",
								 ALLOCSET_SMALL_SIZES);
	old = MemoryContextSwitchTo(work);
	fts_walk_statement(fts_adjust_node, &adj);
	MemoryContextSwitchTo(old);
	MemoryContextDelete(work);
}

/*
 * Where an ordering scan is possible, every other plan has to read and score
 * each matching document to sort by `<=>`.  The planner does not know that a
 * document is usually stored out of line, so charge those plans one page read
 * per row.  This cannot be done in bm25_costestimate: the planner builds the
 * bitmap path from the ordering path and its cost.
 */
static void
fts_set_rel_pathlist(PlannerInfo *root, RelOptInfo *rel, Index rti,
					 RangeTblEntry *rte)
{
	bool		has_ordering = false;
	double		page_cost;
	ListCell   *lc;

	if (prev_rel_pathlist_hook)
		prev_rel_pathlist_hook(root, rel, rti, rte);
	if (rte->rtekind != RTE_RELATION)
		return;
	foreach(lc, rel->pathlist)
		if (fts_is_ordering_path((Path *) lfirst(lc)))
			has_ordering = true;
	if (!has_ordering)
		return;

	get_tablespace_page_costs(rel->reltablespace, &page_cost, NULL);
	foreach(lc, rel->pathlist)
	{
		Path	   *path = (Path *) lfirst(lc);

		if (!fts_is_ordering_path(path))
			path->total_cost += path->rows * page_cost;
	}
	foreach(lc, rel->partial_pathlist)
	{
		Path	   *path = (Path *) lfirst(lc);

		path->total_cost += path->rows * page_cost;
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

#if PG_VERSION_NUM >= 190000
	stmt = prev_planner_hook
		? prev_planner_hook(parse, query_string, cursorOptions, boundParams, es)
		: standard_planner(parse, query_string, cursorOptions, boundParams, es);
#else
	stmt = prev_planner_hook
		? prev_planner_hook(parse, query_string, cursorOptions, boundParams)
		: standard_planner(parse, query_string, cursorOptions, boundParams);
#endif
	fts_adjust_statement(stmt);
	return stmt;
}

/*
 * Without shared_preload_libraries this library is loaded while a session's
 * first fts query is being planned, too late for fts_planner to see that plan.
 * Its execution starts after the load, so adjust it here.
 */
static void
fts_executor_start(QueryDesc *queryDesc, int eflags)
{
	fts_adjust_statement(queryDesc->plannedstmt);
	if (prev_executor_start_hook)
		prev_executor_start_hook(queryDesc, eflags);
	else
		standard_ExecutorStart(queryDesc, eflags);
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
	{
		/*
		 * Not where row-level security or a security-barrier view hides rows:
		 * EXPLAIN shows the estimate, which would tell how often a word occurs in
		 * them.  Core's estimators ignore statistics there for the same reason.
		 */
		if (planner_rt_fetch(vardata.rel->relid, root)->securityQuals == NIL)
			indexoid = fts_rel_bm25_index(vardata.rel, varside, true);
	}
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
 * placed in a plan by fts_rank_mutator(), directly in the target list of the
 * bm25 IndexScan that sets it, so it is read for the same tuple it was set for.
 * Not meant to be called by users (it is not exposed with a useful meaning
 * outside that position).
 */
PG_FUNCTION_INFO_V1(fts_current_distance);
Datum
fts_current_distance(PG_FUNCTION_ARGS)
{
	if (fts_current_distance_isnull)
		PG_RETURN_NULL();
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
 * If the RestrictInfo list contains exactly one clause of the form
 *   <indexable expr> @@@ <FtsQuery Const>
 * covered by a bm25 index on `rel`, return the index OID and the query Const;
 * else InvalidOid.
 */
static Oid
fts_find_pushdown_index(PlannerInfo *root, RelOptInfo *rel,
						List *baserestrictinfo, Const **query_out)
{
	ListCell   *lc;
	OpExpr	   *matchclause = NULL;
	List	   *others = NIL;	/* the quals besides @@@ */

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

		if (op != NULL && list_length(op->args) == 2 &&
			fts_is_own_function(get_opcode(op->opno), "fts_match"))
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
		*query_out = (Const *) rhs;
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
	Const	   *query;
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
	if (planner_rt_fetch(baserel->relid, root)->tablesample != NULL)
		return;					/* the index counts the whole table */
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
		 * as long as the plan that references it.
		 */
		cpath->custom_private = list_make2(makeInteger((int) indexoid),
										   copyObject(query));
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
	prev_rel_pathlist_hook = set_rel_pathlist_hook;
	set_rel_pathlist_hook = fts_set_rel_pathlist;
	prev_planner_hook = planner_hook;
	planner_hook = fts_planner;
	prev_executor_start_hook = ExecutorStart_hook;
	ExecutorStart_hook = fts_executor_start;
}
