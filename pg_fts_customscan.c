/*-------------------------------------------------------------------------
 *
 * pg_fts_customscan.c
 *	  CustomScan providers for pg_fts:
 *	    1. COUNT pushdown -- answer  SELECT count(*) ... WHERE col @@@ q
 *	       from the bm25 index (VM-based bulk count) instead of a bitmap heap
 *	       scan, ~3x faster on a common term.
 *	    2. Before planning, give d <=> q the index's statistics (fts_bind_walker).
 *	    3. After planning, give the ordering scan its LIMIT and reuse its distance
 *	       (fts_planner, fts_executor_start).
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

#include <ctype.h>

#include "access/amapi.h"
#include "access/genam.h"
#include "access/relscan.h"
#include "access/attmap.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/index.h"
#include "catalog/namespace.h"
#include "catalog/pg_index.h"
#include "catalog/pg_inherits.h"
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
#include "nodes/supportnodes.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "parser/scansup.h"
#include "utils/catcache.h"
#include "utils/acl.h"
#include "executor/functions.h"
#include "funcapi.h"
#include "parser/analyze.h"
#include "parser/parse_node.h"
#include "tcop/tcopprot.h"
#include "utils/array.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/planmain.h"
#include "optimizer/planner.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteHandler.h"
#include "rewrite/rewriteManip.h"
#include "storage/proc.h"
#include "optimizer/tlist.h"
#include "miscadmin.h"
#include "catalog/pg_collation.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/plancache.h"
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
 * So before a statement is planned, every `<=>` in it whose document side is
 * covered by fts indexes gets those indexes attached to its query
 * (fts_query_bind).  fts_distance() and the ordering scan both take their
 * statistics from there.  The choice is made once, on the statement as written:
 * the planner copies, moves and simplifies expressions afterwards, and all
 * copies keep one value.
 *
 * It is usually one index.  A document that can come from several tables (an
 * inheritance parent, a UNION ALL) or that only partial indexes cover has
 * several, and their statistics are added up, as those of partitions are.
 */

/* fts_planner() calls in progress; 0 while the library loads during planning */
static int	fts_planning = 0;

/* Planning left a distance neutral that need not be: do not keep the plan. */
static bool fts_late_replan = false;

/*
 * Call fn(arg); false if it failed, and then that has no effect.
 *
 * Before planning we parse functions and evaluate constants that the planner may
 * never reach: an arm of a CASE, a column that nobody reads.  What fails there
 * must not fail the statement, and if the planner does get there it reports the
 * error itself.  Only the abort of a subtransaction cleans up after any error.
 *
 * To parse a function locks the tables in it (may_lock).  A statement that would
 * not reach them must not wait for DDL there, or deadlock with it, so give up
 * after 10 ms, and after 1 ms once that has happened.  The planner may reach them
 * after all; see fts_planner().
 *
 * In parallel mode a subtransaction cannot commit, since that starts a command.
 * It is rolled back then, which also drops the locks that fn took.
 */
static bool
fts_try(void (*fn) (void *), void *arg, bool may_lock)
{
	MemoryContext mcx = CurrentMemoryContext;
	ResourceOwner owner = CurrentResourceOwner;
	int			limit = fts_late_replan ? 1 : 10;
	volatile bool ok = false;

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(mcx);
	PG_TRY();
	{
		/* the end of the subtransaction restores it */
		if (may_lock && (LockTimeout == 0 || LockTimeout > limit))
			(void) set_config_option("lock_timeout", limit == 1 ? "1" : "10",
									 PGC_USERSET, PGC_S_SESSION, GUC_ACTION_SAVE,
									 true, 0, false);
		fn(arg);
		if (IsInParallelMode())
			RollbackAndReleaseCurrentSubTransaction();
		else
			ReleaseCurrentSubTransaction();
		ok = true;
	}
	PG_CATCH();
	{
		ErrorData  *edata;

		MemoryContextSwitchTo(mcx);
		edata = CopyErrorData();
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(mcx);
		CurrentResourceOwner = owner;
		if (edata->sqlerrcode == ERRCODE_QUERY_CANCELED)
			ReThrowError(edata);
		if (edata->sqlerrcode == ERRCODE_LOCK_NOT_AVAILABLE ||
			ERRCODE_TO_CATEGORY(edata->sqlerrcode) == ERRCODE_INSUFFICIENT_RESOURCES)
			fts_late_replan = true;
		FreeErrorData(edata);
	}
	PG_END_TRY();
	MemoryContextSwitchTo(mcx);
	CurrentResourceOwner = owner;
	return ok;
}

/* The indexes over one document expression of one table. */
typedef struct FtsFound
{
	Oid			relid;
	bool		inherited;		/* with those of its children */
	Node	   *doc;
	List	   *indexes;
} FtsFound;

/* What replacing calls of SQL functions needs; see "SQL functions" below. */
typedef struct FtsExpandContext
{
	List	   *found;			/* FtsFound: looked up for this statement */
	PlannerGlobal *glob;		/* collects what the plan depends on */
	bool		serial;			/* a function not marked parallel safe is gone */
	bool		fixed;			/* too late to replace any */
	List	   *active;			/* functions whose body is being looked at */
	List	   *done;			/* queries and functions in FROM already looked at */
	List	   *bodies;			/* queries that replaced a function in FROM ... */
	List	   *bodyfuncs;		/* ... and the OIDs of those functions */
} FtsExpandContext;

static void fts_expand_from_function(RangeTblEntry *rte, FtsExpandContext *ctx,
									 List *around);

/* One arm of a set operation, chosen while a document is followed to its table. */
typedef struct FtsArm
{
	Query	   *query;			/* the query that has the set operation */
	int			rtindex;		/* the arm's subquery in it */
} FtsArm;

typedef struct FtsDocContext
{
	FtsExpandContext *expand;
	List	   *arms;			/* FtsArm: choices made */
	Query	   *undecided;		/* out: a set operation with no choice made */
	int			budget;			/* nodes that may still be looked at: nested
								 * subqueries can double an expression at each
								 * level */
	/* the table that the document comes from */
	Query	   *query;
	Index		rti;
	bool		failed;
} FtsDocContext;

#define FTS_DOC_MAX_NODES	2000

/* A cast to or from a domain, or one that only renames the type, makes no other
 * document. */
static Node *
fts_strip_relabel(Node *node)
{
	while (node != NULL && (IsA(node, RelabelType) || IsA(node, CoerceToDomain)))
		node = IsA(node, RelabelType) ? (Node *) ((RelabelType *) node)->arg :
			(Node *) ((CoerceToDomain *) node)->arg;
	return node;
}

/*
 * Follow a column to where it comes from, through joins, subqueries and CTEs.
 * Returns a Var of a table, a whole-row Var, or the expression that computes the
 * column, or NULL if it has no single source.  *levels lists the query that the
 * expression stands in and the queries around it, innermost first, and is
 * updated to match the result.  A cast that only renames the type is dropped,
 * unless the column is `inside` an expression: an index expression has it there.
 */
static Node *
fts_follow_var(List **levels, Node *node, FtsDocContext *ctx, bool inside)
{
	for (;;)
	{
		Query	   *query;
		Query	   *sub = NULL;
		TargetEntry *tle;
		RangeTblEntry *rte;
		Var		   *var;
		ListCell   *lc;

		CHECK_FOR_INTERRUPTS();
		if (--ctx->budget < 0)
			return NULL;
		if (!inside)
			node = fts_strip_relabel(node);
		if (node != NULL && IsA(node, PlaceHolderVar))
		{
			node = (Node *) ((PlaceHolderVar *) node)->phexpr;
			continue;
		}
		if (node != NULL && IsA(node, SubLink) &&
			((SubLink *) node)->subLinkType == EXPR_SUBLINK)
		{
			sub = (Query *) ((SubLink *) node)->subselect;
			if (sub->setOperations != NULL || sub->commandType != CMD_SELECT)
				return NULL;
			*levels = lcons(sub, list_copy(*levels));
			node = (Node *) ((TargetEntry *) linitial(sub->targetList))->expr;
			continue;
		}
		if (node != NULL && IsA(node, FieldSelect))
		{
			FieldSelect *fs = (FieldSelect *) node;
			List	   *rowlevels = *levels;

			check_stack_depth();
			var = (Var *) fts_follow_var(&rowlevels, (Node *) fs->arg, ctx, inside);
			if (var == NULL)
				return NULL;
			if (!IsA(var, Var) || var->varattno != 0)
				return node;	/* a field of a column with a composite type */
			*levels = rowlevels;
			node = (Node *) makeVar(var->varno, fs->fieldnum, fs->resulttype,
									fs->resulttypmod, fs->resultcollid, 0);
		}
		if (node == NULL || !IsA(node, Var))
			return node;
		var = (Var *) node;
		if (var->varlevelsup >= (Index) list_length(*levels))
			return NULL;
		*levels = list_copy_tail(*levels, var->varlevelsup);
		query = (Query *) linitial(*levels);
		if (var->varattno < 0 || IS_SPECIAL_VARNO(var->varno) ||
			var->varno > list_length(query->rtable))
			return NULL;
		rte = rt_fetch(var->varno, query->rtable);
		if (var->varattno == 0 || rte->rtekind == RTE_RELATION)
			return (Node *) makeVar(var->varno, var->varattno, var->vartype,
									var->vartypmod, var->varcollid, 0);
		switch (rte->rtekind)
		{
			case RTE_JOIN:
				if (var->varattno > list_length(rte->joinaliasvars))
					return NULL;
				node = (Node *) list_nth(rte->joinaliasvars, var->varattno - 1);
				continue;
#if PG_VERSION_NUM >= 180000
			case RTE_GROUP:
				if (var->varattno > list_length(rte->groupexprs))
					return NULL;
				node = (Node *) list_nth(rte->groupexprs, var->varattno - 1);
				continue;
#endif
			case RTE_SUBQUERY:
				sub = rte->subquery;
				break;
			case RTE_CTE:
				/* a recursive reference adds no table to those of the other arm */
				if (rte->self_reference ||
					rte->ctelevelsup >= (Index) list_length(*levels))
					return NULL;
				*levels = list_copy_tail(*levels, rte->ctelevelsup);
				foreach(lc, ((Query *) linitial(*levels))->cteList)
				{
					CommonTableExpr *cte = (CommonTableExpr *) lfirst(lc);

					if (strcmp(cte->ctename, rte->ctename) == 0)
						sub = (Query *) cte->ctequery;
				}
				break;
			case RTE_FUNCTION:
				fts_expand_from_function(rte, ctx->expand, *levels);
				if (rte->rtekind == RTE_SUBQUERY)
					sub = rte->subquery;
				break;
			default:
				break;
		}
		if (sub == NULL || !IsA(sub, Query))
			return NULL;
		*levels = lcons(sub, *levels);
		if (sub->setOperations != NULL)
		{
			int			rtindex = 0;

			foreach(lc, ctx->arms)
				if (((FtsArm *) lfirst(lc))->query == sub)
					rtindex = ((FtsArm *) lfirst(lc))->rtindex;
			if (rtindex == 0)
			{
				ctx->undecided = sub;
				return NULL;
			}
			node = (Node *) makeVar(rtindex, var->varattno, var->vartype,
									var->vartypmod, var->varcollid, 0);
			continue;
		}
		tle = get_tle_by_resno(sub->commandType == CMD_SELECT ?
							   sub->targetList : sub->returningList, var->varattno);
		if (tle == NULL)
			return NULL;
		node = (Node *) tle->expr;
	}
}

typedef struct FtsBaseExprContext
{
	FtsDocContext *doc;
	List	   *levels;			/* where the expression stands */
} FtsBaseExprContext;

/*
 * Rewrite a document expression in terms of the one table it reads, as an index
 * expression is written.
 */
static Node *
fts_base_expr_mutator(Node *node, FtsBaseExprContext *ctx)
{
	FtsDocContext *doc = ctx->doc;

	if (node == NULL || doc->failed)
		return NULL;
	if (--doc->budget < 0)
	{
		doc->failed = true;
		return NULL;
	}
	if (IsA(node, PlaceHolderVar))
		return fts_base_expr_mutator((Node *) ((PlaceHolderVar *) node)->phexpr, ctx);
	if (IsA(node, Var) || IsA(node, FieldSelect) || IsA(node, SubLink))
	{
		List	   *levels = ctx->levels;
		Var		   *var = (Var *) fts_follow_var(&levels, node, doc, true);

		if (var == (Var *) node && IsA(node, FieldSelect))
			return expression_tree_mutator(node, fts_base_expr_mutator, ctx);
		if (var != NULL && !IsA(var, Var))
		{
			FtsBaseExprContext inner = {doc, levels};

			check_stack_depth();
			return fts_base_expr_mutator((Node *) var, &inner);
		}
		if (var == NULL || var->varattno == 0 ||
			rt_fetch(var->varno, ((Query *) linitial(levels))->rtable)->rtekind != RTE_RELATION ||
			(doc->query != NULL &&
			 (doc->query != (Query *) linitial(levels) || doc->rti != (Index) var->varno)))
		{
			doc->failed = true;
			return NULL;
		}
		doc->query = (Query *) linitial(levels);
		doc->rti = var->varno;
		var->varno = 1;
		return (Node *) var;
	}
	return expression_tree_mutator(node, fts_base_expr_mutator, ctx);
}

/* The fts indexes of one `<=>`. */
typedef struct FtsIndexSet
{
	FtsExpandContext *expand;
	Oid			am;				/* the access method fts */
	List	   *stats;			/* their statistics are added up */
	int			tries;			/* combinations of arms looked at */
} FtsIndexSet;

/* Two UNION ALLs in one document multiply. */
#define FTS_DOC_MAX_TRIES	1000

/*
 * Add the fts indexes of a table that cover `doc`.  One over the whole table is
 * enough: the newest, since an older one can still count deleted rows.  Else take
 * all partial ones.  Whether the statement stays within
 * their predicates does not matter: the proof can succeed for one copy of an
 * expression and fail for another, and a part of the table still tells rare
 * terms from common ones.
 *
 * The table can be one that the planner would not look at, such as another
 * partition.  To lock it would make the statement wait for DDL there, and DDL
 * that holds it and goes on to a table of the statement would deadlock.  So this
 * reads the catalogs only.  If an index goes away before its statistics are read,
 * they are left out (bm25_open_for_stats).  If something goes away while this
 * runs, it fails; see fts_lookup_indexes().
 */
static void
fts_add_table_indexes(Oid relid, Node *doc, FtsIndexSet *set)
{
	Relation	rel = RelationIdGetRelation(relid);
	List	   *indexes;
	List	   *partial = NIL;
	Oid			full = InvalidOid;
	ListCell   *lc;

	if (!RelationIsValid(rel))
		return;					/* dropped meanwhile */
	indexes = RelationGetIndexList(rel);
	RelationClose(rel);
	/* a cached plan is made again when an index comes or goes */
	set->expand->glob->relationOids =
		list_append_unique_oid(set->expand->glob->relationOids, relid);
	foreach(lc, indexes)
	{
		Oid			indexoid = lfirst_oid(lc);
		Relation	index;
		AttrNumber	att;

		index = RelationIdGetRelation(indexoid);
		if (!RelationIsValid(index))
			continue;
		att = index->rd_index->indkey.values[0];
		if (index->rd_rel->relam == set->am && index->rd_index->indisvalid &&
			(att != 0 ? IsA(doc, Var) && ((Var *) doc)->varattno == att :
			 equal(fts_strip_relabel(linitial(RelationGetIndexExpressions(index))), doc)))
		{
			if (RelationGetIndexPredicate(index) != NIL)
				partial = lappend_oid(partial, indexoid);
			else
				full = indexoid;
		}
		RelationClose(index);
	}
	list_free(indexes);
	if (OidIsValid(full))
		set->stats = list_append_unique_oid(set->stats, full);
	else
		set->stats = list_concat_unique_oid(set->stats, partial);
}

typedef struct FtsChildContext
{
	Oid			parent;
	Oid			child;
	bool		failed;
} FtsChildContext;

/* A document expression over a table, in terms of one of its children. */
static Node *
fts_child_expr_mutator(Node *node, FtsChildContext *ctx)
{
	if (node == NULL)
		return NULL;
	if (IsA(node, Var))
	{
		Var		   *var = (Var *) copyObject(node);
		char	   *name = get_attname(ctx->parent, var->varattno, true);

		var->varattno = name == NULL ? InvalidAttrNumber : get_attnum(ctx->child, name);
		if (var->varattno == InvalidAttrNumber)
			ctx->failed = true;
		return (Node *) var;
	}
	return expression_tree_mutator(node, fts_child_expr_mutator, ctx);
}

/* The planner leaves out temporary children of other sessions. */
static bool
fts_is_other_temp(Oid relid)
{
	return get_rel_persistence(relid) == RELPERSISTENCE_TEMP &&
		isOtherTempNamespace(get_rel_namespace(relid));
}

/* The same for a table and its inheritance children. */
static void
fts_add_inherited_indexes(Oid relid, Node *doc, FtsIndexSet *set)
{
	ListCell   *lc;

	foreach(lc, find_all_inheritors(relid, NoLock, NULL))
	{
		FtsChildContext ctx = {relid, lfirst_oid(lc), false};
		Node	   *childdoc = doc;

		CHECK_FOR_INTERRUPTS();
		/* the partitions of a partitioned child are in the list */
		if (get_rel_relkind(ctx.child) == RELKIND_PARTITIONED_TABLE ||
			fts_is_other_temp(ctx.child))
			continue;
		if (ctx.child != relid)
			childdoc = fts_child_expr_mutator(doc, &ctx);
		if (!ctx.failed)
			fts_add_table_indexes(ctx.child, childdoc, set);
	}
}

static void fts_add_doc_indexes(List *levels, Node *doc, List *arms,
								FtsIndexSet *set);

/* Add the indexes of every arm of a set operation. */
static void
fts_add_arm_indexes(Node *setop, Query *query, List *levels, Node *doc,
					List *arms, FtsIndexSet *set)
{
	check_stack_depth();
	if (IsA(setop, SetOperationStmt))
	{
		fts_add_arm_indexes(((SetOperationStmt *) setop)->larg, query, levels, doc,
							arms, set);
		fts_add_arm_indexes(((SetOperationStmt *) setop)->rarg, query, levels, doc,
							arms, set);
	}
	else
	{
		FtsArm		arm = {query, ((RangeTblRef *) setop)->rtindex};

		fts_add_doc_indexes(levels, doc, lcons(&arm, list_copy(arms)), set);
	}
}

typedef struct FtsLookup
{
	FtsFound   *f;
	FtsIndexSet set;
} FtsLookup;

static void
fts_lookup(void *arg)
{
	FtsLookup  *l = (FtsLookup *) arg;
	FtsFound   *f = l->f;
	char		relkind = get_rel_relkind(f->relid);

	l->set.stats = NIL;
	if (relkind == RELKIND_RELATION && f->inherited && has_subclass(f->relid))
		fts_add_inherited_indexes(f->relid, f->doc, &l->set);
	else
		fts_add_table_indexes(f->relid, f->doc, &l->set);
	/* partitions can have indexes without there being a (complete) one above */
	if (relkind == RELKIND_PARTITIONED_TABLE && l->set.stats == NIL)
		fts_add_inherited_indexes(f->relid, f->doc, &l->set);
}

/*
 * Add the indexes over `doc`, for a table with its children if `inherited`.  Most
 * of these are not locked, and a catalog lookup fails for what is dropped at that
 * moment.  So look again then; what is being dropped is soon gone.
 */
static void
fts_lookup_indexes(Oid relid, bool inherited, Node *doc, FtsIndexSet *set)
{
	FtsLookup	l = {NULL, *set};
	ListCell   *lc;
	int			i;

	foreach(lc, set->expand->found)
	{
		FtsFound   *f = (FtsFound *) lfirst(lc);

		if (f->relid == relid && f->inherited == inherited && equal(f->doc, doc))
			l.f = f;
	}
	if (l.f == NULL)
	{
		l.f = (FtsFound *) palloc0(sizeof(FtsFound));
		l.f->relid = relid;
		l.f->inherited = inherited;
		l.f->doc = doc;
		for (i = 0; i < 10 && !fts_try(fts_lookup, &l, false); i++)
			l.set.stats = NIL;
		l.f->indexes = l.set.stats;
		set->expand->found = lappend(set->expand->found, l.f);
	}
	set->stats = list_concat_unique_oid(set->stats, l.f->indexes);
}

static void
fts_simplify(void *arg)
{
	Node	  **node = (Node **) arg;

	*node = eval_const_expressions(NULL, *node);
}

/* Add the indexes that cover a document expression. */
static void
fts_add_doc_indexes(List *levels, Node *doc, List *arms, FtsIndexSet *set)
{
	FtsDocContext ctx = {0};
	FtsBaseExprContext base;
	RangeTblEntry *rte;
	Node	   *expr;

	if (++set->tries > FTS_DOC_MAX_TRIES)
		return;
	ctx.expand = set->expand;
	ctx.arms = arms;
	ctx.budget = FTS_DOC_MAX_NODES;
	base.doc = &ctx;
	base.levels = levels;
	expr = fts_follow_var(&base.levels, doc, &ctx, false);
	if (expr != NULL)
		expr = fts_base_expr_mutator(expr, &base);
	if (ctx.undecided != NULL)
	{
		fts_add_arm_indexes(ctx.undecided->setOperations, ctx.undecided, levels, doc,
							arms, set);
		return;
	}
	if (expr == NULL || ctx.failed || ctx.query == NULL)
		return;
	/* as RelationGetIndexExpressions() does */
	if (!IsA(expr, Var))
		(void) fts_try(fts_simplify, &expr, true);
	expr = fts_strip_relabel(expr);
	fix_opfuncids(expr);

	rte = rt_fetch(ctx.rti, ctx.query->rtable);
	fts_lookup_indexes(rte->relid, rte->inh, expr, set);
}

/* The indexes to take the statistics of a distance to `doc` from, or NIL. */
static List *
fts_covering_indexes(List *levels, Node *doc, FtsExpandContext *expand)
{
	FtsIndexSet set = {expand, get_index_am_oid("fts", true)};

	fts_add_doc_indexes(levels, doc, NIL, &set);
	return set.tries > FTS_DOC_MAX_TRIES ? NIL : set.stats;
}

/* The operands of a `<=>` of either argument order, or of the same function
 * written as a call; false if `node` is something else. */
static bool
fts_distance_args(Node *node, ListCell **doc, ListCell **query)
{
	List	   *args;
	bool		doc_first;

	if (IsA(node, FuncExpr))
	{
		args = ((FuncExpr *) node)->args;
		doc_first = fts_is_own_function(((FuncExpr *) node)->funcid, "fts_distance");
		if (list_length(args) != 2 ||
			(!doc_first && !fts_is_own_function(((FuncExpr *) node)->funcid,
												"fts_distance_commutator")))
			return false;
	}
	else if (fts_is_distance_op(node, &doc_first))
		args = ((OpExpr *) node)->args;
	else
		return false;
	*doc = doc_first ? list_head(args) : list_second_cell(args);
	*query = doc_first ? list_second_cell(args) : list_head(args);
	return true;
}

/* Is there a `<=>` in this, subqueries included? */
static bool
fts_has_distance_walker(Node *node, void *context)
{
	ListCell   *doc,
			   *query;

	if (node == NULL)
		return false;
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, fts_has_distance_walker, context, 0);
	return fts_distance_args(node, &doc, &query) ||
		expression_tree_walker(node, fts_has_distance_walker, context);
}

static bool
fts_is_bound_expr(Node *query)
{
	if (IsA(query, Const))
		return !((Const *) query)->constisnull &&
			fts_query_is_bound(DatumGetFtsQuery(((Const *) query)->constvalue));
	return IsA(query, FuncExpr) &&
		fts_is_own_function(((FuncExpr *) query)->funcid, "fts_query_with_statistics");
}

/* `query` with the indexes attached; NULL if they cannot be, or already are. */
static Node *
fts_bind_query_expr(Node *query, List *indexes, Oid distancefn)
{
	Oid			argtypes[2] = {exprType(query), INTERNALOID};
	int			n = list_length(indexes);
	Oid		   *oids;
	Datum	   *elems;
	Oid			bindfn;
	Const	   *which;
	int			i;

	if (n == 0 || fts_is_bound_expr(query) ||
		(IsA(query, Const) && ((Const *) query)->constisnull))
		return NULL;
	oids = (Oid *) palloc(n * sizeof(Oid));
	elems = (Datum *) palloc(n * sizeof(Datum));
	for (i = 0; i < n; i++)
	{
		oids[i] = list_nth_oid(indexes, i);
		elems[i] = ObjectIdGetDatum(oids[i]);
	}
	if (IsA(query, Const))
	{
		Const	   *c = (Const *) query;
		FtsQuery	q = DatumGetFtsQuery(c->constvalue);

		c = (Const *) copyObject(c);
		c->constvalue = PointerGetDatum(fts_query_bind(q, oids, n));
		return (Node *) c;
	}
	bindfn = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid,
							 CStringGetDatum("fts_query_with_statistics"),
							 PointerGetDatum(buildoidvector(argtypes, 2)),
							 ObjectIdGetDatum(get_func_namespace(distancefn)));
	if (!OidIsValid(bindfn))
		return NULL;
	if (n == 1)					/* as 1.19.0 has it, see FTS_QUERY_BOUND */
		which = makeConst(REGCLASSOID, -1, InvalidOid, sizeof(Oid), elems[0], false, true);
	else
		which = makeConst(REGCLASSARRAYOID, -1, InvalidOid, -1,
						  PointerGetDatum(construct_array(elems, n, REGCLASSOID, sizeof(Oid),
														  true, TYPALIGN_INT)),
						  false, false);

	/*
	 * postgres_fdw must not send this to another server, where the indexes do not
	 * exist.  It knows that of a regclass but not of a regclass[], so give the call
	 * a collation that its arguments do not have.
	 */
	return (Node *) makeFuncExpr(bindfn, argtypes[0], list_make2(query, which), InvalidOid,
								 n == 1 ? InvalidOid : DEFAULT_COLLATION_OID,
								 COERCE_EXPLICIT_CALL);
}

typedef struct FtsBindContext
{
	List	   *levels;			/* the queries around this, innermost first */
	FtsExpandContext *expand;
} FtsBindContext;

/* The planner ignores an unused CTE, even if it is not valid. */
static bool
fts_cte_is_planned(CommonTableExpr *cte)
{
	return cte->cterefcount > 0 || ((Query *) cte->ctequery)->commandType != CMD_SELECT;
}

/* Attach statistics to every `<=>` of a statement, in place. */
static bool
fts_bind_walker(Node *node, FtsBindContext *ctx)
{
	ListCell   *doc,
			   *query;
	ListCell   *lc;

	if (node == NULL)
		return false;
	if (IsA(node, Query))
	{
		FtsBindContext inner = {lcons(node, list_copy(ctx->levels)), ctx->expand};

		foreach(lc, ((Query *) node)->cteList)
			if (fts_cte_is_planned((CommonTableExpr *) lfirst(lc)))
				(void) fts_bind_walker(((CommonTableExpr *) lfirst(lc))->ctequery, &inner);
		return query_tree_walker((Query *) node, fts_bind_walker, &inner,
								 QTW_IGNORE_CTE_SUBQUERIES);
	}
	if (IsA(node, OnConflictExpr))
	{
		OnConflictExpr *oc = (OnConflictExpr *) node;

		/* the arbiter has to go on matching an index definition */
		return fts_bind_walker((Node *) oc->onConflictSet, ctx) ||
			fts_bind_walker(oc->onConflictWhere, ctx);
	}
	if (fts_distance_args(node, &doc, &query) && !fts_is_bound_expr((Node *) lfirst(query)))
	{
		Node	   *bound = fts_bind_query_expr((Node *) lfirst(query),
												fts_covering_indexes(ctx->levels, (Node *) lfirst(doc),
																	 ctx->expand),
												IsA(node, FuncExpr) ? ((FuncExpr *) node)->funcid :
												get_opcode(((OpExpr *) node)->opno));

		if (bound != NULL)
			lfirst(query) = bound;
	}
	return expression_tree_walker(node, fts_bind_walker, ctx);
}

/*
 * ===== SQL functions =====
 *
 * The planner replaces a call of a simple SQL function by its body.  A `<=>` in
 * the body, or one over the rows that a function in FROM returns, can only be
 * bound after that, so replace those calls before binding.  This uses the
 * planner's own functions and conditions, so it makes no other replacement than
 * the planner would.
 *
 * Other calls are left alone, and nothing is evaluated: the planner never looks
 * at some parts of a statement (an unused CTE, a subquery in a branch of CASE
 * that is not taken), and an error there would be a new one.  For the same reason
 * a function in FROM that has no `<=>` itself is only replaced once a document
 * turns out to come from it (fts_follow_var).
 */
static bool
fts_is_user_sql_function(Oid funcid)
{
	HeapTuple	tup;
	bool		result;

	if (funcid < FirstNormalObjectId)
		return false;
	tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcid));
	if (!HeapTupleIsValid(tup))
		return false;
	result = ((Form_pg_proc) GETSTRUCT(tup))->prolang == SQLlanguageId;
	ReleaseSysCache(tup);
	return result;
}

static bool fts_function_has_distance(Oid funcid, List **seen);

/* Is there a `<=>` in this, subqueries and the bodies of SQL functions included? */
static bool
fts_mentions_distance_walker(Node *node, List **seen)
{
	ListCell   *doc,
			   *query;

	if (node == NULL)
		return false;
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, fts_mentions_distance_walker, seen, 0);
	if (fts_distance_args(node, &doc, &query) ||
		(IsA(node, FuncExpr) && fts_function_has_distance(((FuncExpr *) node)->funcid, seen)) ||
		(IsA(node, OpExpr) && fts_function_has_distance(get_opcode(((OpExpr *) node)->opno), seen)))
		return true;
	return expression_tree_walker(node, fts_mentions_distance_walker, seen);
}

/*
 * The same for the text of a function.  This only looks for the operator and for
 * names of SQL functions before a parenthesis, whatever their schema.  It must
 * not fail for a body that is no longer valid, so it does not parse it.
 */
static bool
fts_text_has_distance(const char *src, List **seen)
{
	const char *p = src;

	if (strstr(src, "<=>") != NULL || strstr(src, "fts_distance") != NULL)
		return true;
	while (*p != '\0')
	{
		const char *start = p;
		char	   *name;
		CatCList   *list;
		List	   *funcs = NIL;
		ListCell   *lc;
		int			i;

		while (isalnum((unsigned char) *p) || *p == '_' || *p == '$' || IS_HIGHBIT_SET(*p))
			p++;
		if (p == start)
		{
			p++;
			continue;
		}
		name = (start > src && start[-1] == '"') ? pnstrdup(start, Min(p - start, NAMEDATALEN - 1)) :
			downcase_truncate_identifier(start, p - start, false);
		while (*p == '"' || isspace((unsigned char) *p))
			p++;
		if (*p != '(')
			continue;
		list = SearchSysCacheList1(PROCNAMEARGSNSP, CStringGetDatum(name));
		for (i = 0; i < list->n_members; i++)
			funcs = lappend_oid(funcs, ((Form_pg_proc) GETSTRUCT(&list->members[i]->tuple))->oid);
		ReleaseSysCacheList(list);
		foreach(lc, funcs)
			if (fts_function_has_distance(lfirst_oid(lc), seen))
				return true;
	}
	return false;
}

static bool
fts_function_has_distance(Oid funcid, List **seen)
{
	HeapTuple	tup;
	Datum		body;
	bool		isnull;
	bool		result;

	if (!fts_is_user_sql_function(funcid) || list_member_oid(*seen, funcid))
		return false;
	check_stack_depth();
	*seen = lappend_oid(*seen, funcid);
	tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcid));
	if (!HeapTupleIsValid(tup))
		return false;
	body = SysCacheGetAttr(PROCOID, tup, Anum_pg_proc_prosqlbody, &isnull);
	if (!isnull)
		result = fts_mentions_distance_walker(stringToNode(TextDatumGetCString(body)), seen);
	else
	{
		body = SysCacheGetAttr(PROCOID, tup, Anum_pg_proc_prosrc, &isnull);
		result = !isnull && fts_text_has_distance(TextDatumGetCString(body), seen);
	}
	ReleaseSysCache(tup);
	return result;
}

static PlannerInfo *
fts_expand_root(FtsExpandContext *ctx)
{
	PlannerInfo *root = makeNode(PlannerInfo);

	root->parse = makeNode(Query);
	root->glob = ctx->glob;
	root->query_level = 1;
	root->planner_cxt = CurrentMemoryContext;
	return root;
}

/* Puts the arguments of a call in place of the parameters of a function's body. */
typedef struct FtsArgContext
{
	List	   *args;
	int		   *uses;
} FtsArgContext;

static Node *
fts_put_args_mutator(Node *node, FtsArgContext *ctx)
{
	if (node == NULL)
		return NULL;
	if (IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXTERN)
	{
		int			i = ((Param *) node)->paramid - 1;

		if (i < 0 || i >= list_length(ctx->args))
			elog(ERROR, "invalid paramid: %d", i + 1);
		ctx->uses[i]++;
		return (Node *) copyObject(list_nth(ctx->args, i));
	}
	return expression_tree_mutator(node, fts_put_args_mutator, ctx);
}

/* A CaseTestExpr outside of its CASE: it cannot be moved into another one. */
static bool
fts_has_case_test_walker(Node *node, void *in_case)
{
	if (node == NULL)
		return false;
	if (IsA(node, CaseTestExpr))
		return in_case == NULL;
	if (IsA(node, CoerceToDomainValue))
		return true;
	if (IsA(node, ArrayCoerceExpr) ||
		(IsA(node, CaseExpr) && ((CaseExpr *) node)->arg != NULL))
		in_case = node;
	return expression_tree_walker(node, fts_has_case_test_walker, in_case);
}

/* The one query of an SQL function's body, analyzed, or NULL. */
static Query *
fts_function_query(HeapTuple tup, FuncExpr *call)
{
	bool		isnull;
	Datum		body = SysCacheGetAttr(PROCOID, tup, Anum_pg_proc_prosqlbody, &isnull);
	List	   *queries;
	Query	   *query;
	ParseState *pstate;
	char	   *src;

	if (!isnull)
	{
		Node	   *n = stringToNode(TextDatumGetCString(body));

		queries = IsA(n, List) ? linitial_node(List, (List *) n) : list_make1(n);
		return list_length(queries) == 1 ? (Query *) linitial(queries) : NULL;
	}
	src = TextDatumGetCString(SysCacheGetAttrNotNull(PROCOID, tup, Anum_pg_proc_prosrc));
	queries = pg_parse_query(src);
	if (list_length(queries) != 1)
		return NULL;
	pstate = make_parsestate(NULL);
	pstate->p_sourcetext = src;
	sql_fn_parser_setup(pstate, prepare_sql_fn_parse_info(tup, (Node *) call,
														 call->inputcollid));
	query = transformTopLevelStmt(pstate, linitial_node(RawStmt, queries));
	free_parsestate(pstate);
	return query;
}

/*
 * The expression that an SQL function is, or NULL if the planner would not put it
 * in place of a call: these are the conditions of inline_function().  That one
 * cannot be used, because it is only reached by simplifying the call, and with it
 * the arguments.
 */
static Node *
fts_function_expr(HeapTuple tup, FuncExpr *call)
{
	Form_pg_proc proc = (Form_pg_proc) GETSTRUCT(tup);
	Query	   *query;
	TupleDesc	rowdesc = NULL;
	List	   *queries;
	Node	   *expr;

	if (proc->prokind != PROKIND_FUNCTION || proc->prosecdef || proc->proretset ||
		proc->prorettype == RECORDOID ||
		!heap_attisnull(tup, Anum_pg_proc_proconfig, NULL) ||
		proc->pronargs != list_length(call->args) ||
		FmgrHookIsNeeded(proc->oid))
		return NULL;
	query = fts_function_query(tup, call);
	if (query == NULL || !IsA(query, Query) || query->commandType != CMD_SELECT ||
		query->hasAggs || query->hasWindowFuncs || query->hasTargetSRFs ||
		query->hasSubLinks || query->cteList || query->rtable ||
		query->jointree->fromlist || query->jointree->quals ||
		query->groupClause || query->groupingSets || query->havingQual ||
		query->windowClause || query->distinctClause || query->sortClause ||
		query->limitOffset || query->limitCount || query->setOperations ||
		list_length(query->targetList) != 1)
		return NULL;
	(void) get_expr_result_type((Node *) call, NULL, &rowdesc);
	queries = list_make1(query);
#if PG_VERSION_NUM >= 180000
	if (check_sql_fn_retval(list_make1(queries), call->funcresulttype, rowdesc,
							proc->prokind, false))
#else
	if (check_sql_fn_retval(list_make1(queries), call->funcresulttype, rowdesc,
							proc->prokind, false, NULL))
#endif
		return NULL;			/* returns a whole row */
	if (query != linitial(queries))
		return NULL;
	expr = (Node *) ((TargetEntry *) linitial(query->targetList))->expr;
	if (exprType(expr) != call->funcresulttype ||
		(proc->provolatile == PROVOLATILE_IMMUTABLE && contain_mutable_functions(expr)) ||
		(proc->provolatile == PROVOLATILE_STABLE && contain_volatile_functions(expr)) ||
		(proc->proisstrict && contain_nonstrict_functions(expr)))
		return NULL;
	return expr;
}

static Node *fts_expand_mutator(Node *node, FtsExpandContext *ctx);

typedef struct FtsInlineArgs
{
	HeapTuple	tup;			/* of a function that is called for a value */
	FuncExpr   *call;
	PlannerInfo *root;			/* for a function in FROM */
	RangeTblEntry *rte;
	Node	   *result;
} FtsInlineArgs;

static void
fts_inline(void *arg)
{
	FtsInlineArgs *in = (FtsInlineArgs *) arg;

	if (in->rte == NULL)
		in->result = fts_function_expr(in->tup, in->call);
	else
#if PG_VERSION_NUM >= 190000
		in->result = (Node *) inline_function_in_from(in->root, in->rte);
#else
		in->result = (Node *) inline_set_returning_function(in->root, in->rte);
#endif
}

/* An SQL function's expression in place of a call of it, or NULL. */
static Node *
fts_expand_call(Node *node, FtsExpandContext *ctx)
{
	FuncExpr   *call;
	HeapTuple	tup;
	FtsArgContext put;
	FtsInlineArgs in = {0};
	Node	   *expr;
	bool		strict;
	int			i;

	if (IsA(node, FuncExpr))
		call = (FuncExpr *) copyObject(node);
	else
	{
		OpExpr	   *op = (OpExpr *) node;

		call = makeFuncExpr(get_opcode(op->opno), op->opresulttype, op->args,
							op->opcollid, op->inputcollid, COERCE_EXPLICIT_CALL);
	}
	if (list_member_oid(ctx->active, call->funcid))
		return NULL;
	if (object_aclcheck(ProcedureRelationId, call->funcid, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
	{
		ctx->glob->dependsOnRole = true;	/* another role can have it replaced */
		return NULL;
	}
	tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(call->funcid));
	if (!HeapTupleIsValid(tup))
		return NULL;
	call->args = expand_function_arguments(call->args, false, call->funcresulttype, tup);
	strict = ((Form_pg_proc) GETSTRUCT(tup))->proisstrict;
	in.tup = tup;
	in.call = call;
	if (!fts_has_case_test_walker((Node *) call->args, NULL) && !fts_try(fts_inline, &in, true))
		in.result = NULL;
	expr = in.result;
	ReleaseSysCache(tup);
	if (expr == NULL)
		return NULL;

	put.args = call->args;
	put.uses = (int *) palloc0((list_length(call->args) + 1) * sizeof(int));
	expr = fts_put_args_mutator(expr, &put);
	for (i = 0; i < list_length(call->args); i++)
	{
		Node	   *arg = (Node *) list_nth(call->args, i);
		QualCost	cost;

		if (put.uses[i] == 0 && strict)
			return NULL;
		if (put.uses[i] <= 1)
			continue;
		if (contain_subplans(arg) || contain_volatile_functions(arg))
			return NULL;
		if (!contain_var_clause(arg) && !contain_mutable_functions(arg))
			continue;			/* the planner evaluates it before it counts */
		cost_qual_eval(&cost, list_make1(arg), NULL);
		if (cost.startup + cost.per_tuple > 10 * cpu_operator_cost)
			return NULL;
	}
	if (OidIsValid(call->funccollid) && OidIsValid(exprCollation(expr)) &&
		exprCollation(expr) != call->funccollid)
	{
		CollateExpr *coll = makeNode(CollateExpr);

		coll->arg = (Expr *) expr;
		coll->collOid = call->funccollid;
		coll->location = -1;
		expr = (Node *) coll;
	}

	ctx->active = lappend_oid(ctx->active, call->funcid);
	expr = fts_expand_mutator(expr, ctx);
	ctx->active = list_delete_last(ctx->active);
	if (!fts_has_distance_walker(expr, NULL))
		return NULL;
	record_plan_function_dependency(fts_expand_root(ctx), call->funcid);
	ctx->serial |= func_parallel(call->funcid) != PROPARALLEL_SAFE;
	return expr;
}

/*
 * Replace a function in FROM by its body, as preprocess_function_rtes() does, if
 * the body has a `<=>`, or if a document comes from it.  Then `around` is the
 * queries that it stands in, else NIL.
 */
static void
fts_expand_from_function(RangeTblEntry *rte, FtsExpandContext *ctx, List *around)
{
	RangeTblFunction *rtfunc = (RangeTblFunction *) linitial(rte->functions);
	FuncExpr   *call = (FuncExpr *) rtfunc->funcexpr;
	List	   *seen = NIL;
	bool		wanted = around != NIL;
	FtsInlineArgs in = {0};
	HeapTuple	tup;
	Query	   *body;
	ListCell   *lc,
			   *lc2;

	if (ctx->fixed || list_length(rte->functions) != 1 || !IsA(call, FuncExpr) ||
		!fts_is_user_sql_function(call->funcid) ||
		list_member_oid(ctx->active, call->funcid) ||
		!(wanted || fts_function_has_distance(call->funcid, &seen)) ||
		(wanted && list_member_ptr(ctx->done, rte)))
		return;
	/* once is enough for a function that calls itself */
	forboth(lc, ctx->bodies, lc2, ctx->bodyfuncs)
		if (lfirst_oid(lc2) == call->funcid && list_member_ptr(around, lfirst(lc)))
			return;
	if (wanted)
		ctx->done = lappend(ctx->done, rte);
	if (object_aclcheck(ProcedureRelationId, call->funcid, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
	{
		ctx->glob->dependsOnRole = true;	/* another role can have it replaced */
		return;
	}
	/* defaults and argument names, for which the planner relies on having
	 * simplified the call */
	tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(call->funcid));
	if (!HeapTupleIsValid(tup))
		return;
	call->args = expand_function_arguments(call->args, false, call->funcresulttype, tup);
	ReleaseSysCache(tup);
	in.root = fts_expand_root(ctx);
	in.rte = rte;
	if (!fts_try(fts_inline, &in, true))
		return;
	body = (Query *) in.result;
	if (body == NULL)
		return;
	if (IsInParallelMode())
		AcquireRewriteLocks(body, true, false); /* fts_try() dropped them */
	ctx->active = lappend_oid(ctx->active, call->funcid);
	body = (Query *) fts_expand_mutator((Node *) body, ctx);
	ctx->active = list_delete_last(ctx->active);
	if (!wanted && !fts_has_distance_walker((Node *) body, NULL))
		return;
	ctx->serial |= func_parallel(call->funcid) != PROPARALLEL_SAFE;
	rte->rtekind = RTE_SUBQUERY;
	rte->subquery = body;
	rte->security_barrier = false;
	rte->funcordinality = false;	/* rte->functions stays, see there */
	ctx->bodies = lappend(ctx->bodies, body);
	ctx->bodyfuncs = lappend_oid(ctx->bodyfuncs, call->funcid);
}

/* Which columns of its subqueries does a query use?  0 stands for the whole row. */
typedef struct FtsUsedContext
{
	Query	   *query;
	int			level;			/* of the node, below query */
	Bitmapset **used;			/* by range table index */
} FtsUsedContext;

static bool
fts_used_walker(Node *node, FtsUsedContext *ctx)
{
	if (node == NULL)
		return false;
	if (IsA(node, Var) && ((Var *) node)->varlevelsup == ctx->level)
	{
		Var		   *var = (Var *) node;
		RangeTblEntry *rte = rt_fetch(var->varno, ctx->query->rtable);

		if (rte->rtekind == RTE_SUBQUERY && var->varattno >= 0)
			ctx->used[var->varno] = bms_add_member(ctx->used[var->varno], var->varattno);
		else if (rte->rtekind == RTE_JOIN)
		{
			FtsUsedContext top = {ctx->query, 0, ctx->used};

			return fts_used_walker(var->varattno > 0 ?
								   (Node *) list_nth(rte->joinaliasvars, var->varattno - 1) :
								   (Node *) rte->joinaliasvars, &top);
		}
		return false;
	}
	if (IsA(node, Query))
	{
		FtsUsedContext inner = {ctx->query, ctx->level + 1, ctx->used};

		return query_tree_walker((Query *) node, fts_used_walker, &inner, 0);
	}
	return expression_tree_walker(node, fts_used_walker, ctx);
}

/*
 * Replace the columns that a query does not use from its subqueries (views, mostly)
 * by NULL, under the conditions of remove_unused_subquery_outputs().  The planner
 * does not look at them, so functions in them must not be parsed: that would lock
 * tables that the statement has nothing to do with.  A column without a `<=>` can
 * refer to one that has it, in a view over a view.
 */
static void
fts_drop_unused_columns(Query *query)
{
	FtsUsedContext ctx = {query, 0, NULL};
	ListCell   *lc,
			   *lc2;

	/* a row mark can need whole rows, and only the first arm of a set operation is
	 * referred to by its columns */
	if (query->commandType != CMD_SELECT || query->rowMarks != NIL ||
		query->setOperations != NULL)
		return;
	ctx.used = (Bitmapset **) palloc0((list_length(query->rtable) + 1) * sizeof(Bitmapset *));
	(void) query_tree_walker(query, fts_used_walker, &ctx, QTW_IGNORE_JOINALIASES);
	foreach(lc, query->rtable)
	{
		Query	   *sub = ((RangeTblEntry *) lfirst(lc))->subquery;
		Bitmapset  *used = ctx.used[foreach_current_index(lc) + 1];

		/* none if the planner has pulled it up */
		if (((RangeTblEntry *) lfirst(lc))->rtekind != RTE_SUBQUERY || sub == NULL ||
			sub->commandType != CMD_SELECT || sub->setOperations != NULL ||
			sub->distinctClause != NIL || bms_is_member(0, used))
			continue;
		foreach(lc2, sub->targetList)
		{
			TargetEntry *tle = (TargetEntry *) lfirst(lc2);
			Node	   *expr = (Node *) tle->expr;

			if (tle->resjunk || tle->ressortgroupref != 0 || bms_is_member(tle->resno, used) ||
				expression_returns_set(expr) || contain_volatile_functions(expr))
				continue;
			tle->expr = (Expr *) makeNullConst(exprType(expr), exprTypmod(expr),
											   exprCollation(expr));
		}
	}
}

/* Queries are changed in place. */
static Node *
fts_expand_mutator(Node *node, FtsExpandContext *ctx)
{
	Oid			funcid = InvalidOid;
	List	   *seen = NIL;

	if (node == NULL)
		return NULL;
	if (IsA(node, Query))
	{
		ListCell   *lc;

		if (list_member_ptr(ctx->done, node))
			return node;
		check_stack_depth();
		ctx->done = lappend(ctx->done, node);
		fts_drop_unused_columns((Query *) node);
		foreach(lc, ((Query *) node)->rtable)
			if (((RangeTblEntry *) lfirst(lc))->rtekind == RTE_FUNCTION)
				fts_expand_from_function((RangeTblEntry *) lfirst(lc), ctx, NIL);
		foreach(lc, ((Query *) node)->cteList)
		{
			CommonTableExpr *cte = (CommonTableExpr *) lfirst(lc);

			if (fts_cte_is_planned(cte))
				cte->ctequery = fts_expand_mutator(cte->ctequery, ctx);
		}
		return (Node *) query_tree_mutator((Query *) node, fts_expand_mutator, ctx,
										   QTW_DONT_COPY_QUERY | QTW_IGNORE_CTE_SUBQUERIES);
	}
	node = expression_tree_mutator(node, fts_expand_mutator, ctx);
	if (IsA(node, FuncExpr) && !((FuncExpr *) node)->funcretset)
		funcid = ((FuncExpr *) node)->funcid;
	else if (IsA(node, OpExpr) && !((OpExpr *) node)->opretset)
		funcid = get_opcode(((OpExpr *) node)->opno);
	if (OidIsValid(funcid) && fts_function_has_distance(funcid, &seen))
	{
		Node	   *body = fts_expand_call(node, ctx);

		if (body != NULL)
			return body;
	}
	return node;
}

static void
fts_bind_statement(Query *parse, FtsExpandContext *expand)
{
	FtsBindContext bind = {NIL, expand};

	(void) fts_expand_mutator((Node *) parse, expand);
	(void) fts_bind_walker((Node *) parse, &bind);
}

/*
 * ===== A session's first query =====
 *
 * If nothing has loaded this library, the planning of the session's first fts
 * query does, too late for fts_planner() to see that query.  The planner support
 * function of fts_distance() then does its work: the first `<=>` to be simplified
 * binds the whole statement in place, and every later one that is still unbound,
 * because the planner had copied it before, is bound as it is simplified.
 */

/* The planner run that this has seen, for comparison only, and if it is bound. */
static PlannerGlobal *fts_late_run = NULL;
static bool fts_late_bound = false;

/*
 * Would a `<=>` be simplified where its columns cannot be followed?  That happens
 * to an EXISTS subquery, which is also planned as an ANY; to arguments of a
 * function in FROM, while its subquery is pulled up; and to the arbiter of ON
 * CONFLICT, which must not be bound.  The distances of one statement must agree,
 * so all of them stay neutral then.
 */
static bool
fts_unsafe_late_walker(Node *node, void *context)
{
	ListCell   *lc;
	List	   *seen = NIL;

	if (node == NULL)
		return false;
	if (IsA(node, Query))
	{
		foreach(lc, ((Query *) node)->rtable)
		{
			RangeTblEntry *rte = (RangeTblEntry *) lfirst(lc);

			seen = NIL;
			if (rte->rtekind == RTE_FUNCTION &&
				fts_mentions_distance_walker((Node *) rte->functions, &seen))
				return true;
		}
		return query_tree_walker((Query *) node, fts_unsafe_late_walker, context, 0);
	}
	if (IsA(node, SubLink) && ((SubLink *) node)->subLinkType == EXISTS_SUBLINK &&
		fts_mentions_distance_walker(node, &seen))
		return true;
	if (IsA(node, OnConflictExpr) &&
		(fts_mentions_distance_walker((Node *) ((OnConflictExpr *) node)->arbiterElems, &seen) ||
		 fts_mentions_distance_walker(((OnConflictExpr *) node)->arbiterWhere, &seen)))
		return true;
	return expression_tree_walker(node, fts_unsafe_late_walker, context);
}

/*
 * Bind the query of each level that is being planned, as inner ones can be
 * copies.  Returns those queries, innermost first.
 */
static List *
fts_bind_late(PlannerInfo *root, FtsExpandContext *expand)
{
	FtsBindContext ctx = {NIL, expand};

	if (root == NULL)
		return NIL;
	ctx.levels = fts_bind_late(root->parent_root, expand);
	(void) fts_bind_walker((Node *) root->parse, &ctx);
	ctx.levels = lcons(root->parse, ctx.levels);
	(void) fts_bind_walker((Node *) root->append_rel_list, &ctx);
	return ctx.levels;
}

PG_FUNCTION_INFO_V1(fts_distance_support);
Datum
fts_distance_support(PG_FUNCTION_ARGS)
{
	SupportRequestSimplify *req = (SupportRequestSimplify *) PG_GETARG_POINTER(0);
	FuncExpr   *call;
	PlannerInfo *root;
	List	   *levels = NIL;
	ListCell   *lc;
	bool		doc_first;
	Node	   *doc;
	Node	   *query;
	Oid		   *argtypes;
	int			nargs;
	Oid			opno;
	OpExpr	   *op;
	FtsExpandContext expand = {0};

	/* with simple_rel_array set, this is an index expression or a constraint,
	 * which must go on matching what the statement says */
	if (!IsA(req, SupportRequestSimplify) || fts_planning > 0 ||
		req->root == NULL || req->root->simple_rel_array != NULL)
		PG_RETURN_POINTER(NULL);

	expand.glob = req->root->glob;
	if (req->root->glob != fts_late_run)
	{
		fts_late_run = req->root->glob;
		fts_late_bound = true;
		/* the planner works on an arm of a set operation without copying it, so leave
		 * the nodes of those queries where they are */
		for (root = req->root; root != NULL; root = root->parent_root)
			expand.done = lappend(expand.done, root->parse);
		for (root = req->root; root != NULL; root = root->parent_root)
		{
			/* the planner is done with the functions in FROM of this level */
			foreach(lc, root->parse->rtable)
				(void) fts_expand_mutator((Node *) ((RangeTblEntry *) lfirst(lc))->subquery, &expand);
			foreach(lc, root->parse->cteList)
				if (fts_cte_is_planned((CommonTableExpr *) lfirst(lc)))
					(void) fts_expand_mutator(((CommonTableExpr *) lfirst(lc))->ctequery, &expand);
			if (fts_unsafe_late_walker((Node *) root->parse, NULL))
				fts_late_bound = false;
		}
		if (fts_late_bound)
			(void) fts_bind_late(req->root, &expand);
		else
			fts_late_replan = true;
	}
	if (!fts_late_bound)
		PG_RETURN_POINTER(NULL);
	expand.fixed = true;		/* the planner has replaced functions by now */

	call = req->fcall;
	doc_first = fts_is_own_function(call->funcid, "fts_distance");
	doc = doc_first ? linitial(call->args) : lsecond(call->args);
	query = doc_first ? lsecond(call->args) : linitial(call->args);
	for (root = req->root; root != NULL; root = root->parent_root)
		levels = lappend(levels, root->parse);
	query = fts_bind_query_expr(query, fts_covering_indexes(levels, doc, &expand), call->funcid);
	/* the result has to be an operator, for an ordering scan to match it */
	(void) get_func_signature(call->funcid, &argtypes, &nargs);
	opno = GetSysCacheOid4(OPERNAMENSP, Anum_pg_operator_oid,
						   CStringGetDatum("<=>"),
						   ObjectIdGetDatum(argtypes[0]), ObjectIdGetDatum(argtypes[1]),
						   ObjectIdGetDatum(get_func_namespace(call->funcid)));
	if (query == NULL || !OidIsValid(opno))
		PG_RETURN_POINTER(NULL);
	op = (OpExpr *) make_opclause(opno, FLOAT8OID, false,
								  (Expr *) (doc_first ? doc : query),
								  (Expr *) (doc_first ? query : doc),
								  InvalidOid, call->inputcollid);
	set_opfuncid(op);
	PG_RETURN_POINTER(op);
}

/*
 * ===== Changes to finished plans =====
 *
 * The LIMIT hint above, and reuse of the ordering scan's distance.
 */
typedef void (*fts_plan_visitor) (Plan *plan, PlannedStmt *stmt);

static void
fts_walk_plan(Plan *plan, fts_plan_visitor visit, PlannedStmt *stmt)
{
	List	   *children = NIL;
	ListCell   *lc;

	if (plan == NULL)
		return;
	check_stack_depth();
	visit(plan, stmt);
	fts_walk_plan(outerPlan(plan), visit, stmt);
	fts_walk_plan(innerPlan(plan), visit, stmt);
	if (IsA(plan, Append))
		children = ((Append *) plan)->appendplans;
	else if (IsA(plan, MergeAppend))
		children = ((MergeAppend *) plan)->mergeplans;
	else if (IsA(plan, CustomScan))
		children = ((CustomScan *) plan)->custom_plans;
	else if (IsA(plan, SubqueryScan))
		fts_walk_plan(((SubqueryScan *) plan)->subplan, visit, stmt);
	foreach(lc, children)
		fts_walk_plan((Plan *) lfirst(lc), visit, stmt);
}

typedef struct FtsReuseContext
{
	Node	   *scanned;		/* the distance the scan computed */
	Node	   *commuted;		/* the same as the statement may have it */
	Node	   *repl;			/* what replaces it */
	Oid			distancefn;		/* a function of this library */
} FtsReuseContext;

static bool
fts_is_scanned(Node *node, FtsReuseContext *ctx)
{
	return equal(node, ctx->scanned) || equal(node, ctx->commuted);
}

/*
 * Can calling this function run a query, and with it another ordering scan?  Not
 * an immutable built-in function, nor one of this library (fts_snippet() beside
 * a ranked query is common).
 */
static bool
fts_function_runs_query(Oid funcid, void *context)
{
	Oid			own = ((FtsReuseContext *) context)->distancefn;
	HeapTuple	tup[2];
	Datum		lib[2] = {0};
	bool		isnull[2] = {true, true};
	bool		same = false;
	int			i;

	if (funcid == own)
		return false;
	if (funcid < FirstNormalObjectId)
		return func_volatile(funcid) != PROVOLATILE_IMMUTABLE;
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

/* Can evaluating this, apart from `scanned` itself, run a query?  Yes for every
 * kind of expression not known to be safe: domain checks, casts through text,
 * and subqueries all can. */
static bool
fts_may_run_query(Node *node, FtsReuseContext *ctx)
{
	if (node == NULL || fts_is_scanned(node, ctx))
		return false;
	switch (nodeTag(node))
	{
		case T_List:
		case T_TargetEntry:
		case T_Var:
		case T_Const:
		case T_RelabelType:
		case T_FuncExpr:
		case T_OpExpr:
		case T_DistinctExpr:
		case T_NullIfExpr:
		case T_ScalarArrayOpExpr:
		case T_BoolExpr:
		case T_NullTest:
		case T_BooleanTest:
		case T_CaseExpr:
		case T_CaseWhen:
		case T_CaseTestExpr:
		case T_CoalesceExpr:
		case T_ArrayExpr:
		case T_RowExpr:
			break;
		case T_Param:
			/* an uncorrelated subquery runs when its result is first asked for */
			return ((Param *) node)->paramkind != PARAM_EXTERN;
		default:
			return true;
	}
	return check_functions_in_node(node, fts_function_runs_query, ctx) ||
		expression_tree_walker(node, fts_may_run_query, ctx);
}

static bool
fts_has_scanned(Node *node, FtsReuseContext *ctx)
{
	if (node == NULL)
		return false;
	return fts_is_scanned(node, ctx) ||
		expression_tree_walker(node, fts_has_scanned, ctx);
}

static Node *
fts_replace_scanned(Node *node, FtsReuseContext *ctx)
{
	if (node == NULL)
		return NULL;
	if (fts_is_scanned(node, ctx))
		return (Node *) copyObject(ctx->repl);
	return expression_tree_mutator(node, fts_replace_scanned, ctx);
}

/*
 * An ordering scan has just computed the distance of the row it returns, and
 * leaves it where fts_current_distance() can read it: that saves re-reading and
 * re-scoring the document.  It is only valid until the next ordering scan step
 * in this backend, so not if something evaluated between the two could run a
 * query, and not when a row lock can re-evaluate the row without the scan.
 *
 * Where the distance is not bound to an index, the operator would give a neutral
 * value: a MergeAppend above cannot merge by it, and a filter on it contradicts
 * the distances returned.  The scan's own index is bound then, if the distance
 * cannot be reused.
 */
static void
fts_reuse_distance(IndexScan *scan, PlannedStmt *stmt)
{
	FtsReuseContext ctx = {0};
	OpExpr	   *orig;
	OpExpr	   *other;
	OpExpr	   *cond;
	Node	   *query;
	Node	   *bound;
	Oid			fn;
	bool		doc_first;
	bool		unsafe;
	MemoryContext old;

	if (list_length(scan->indexorderbyorig) != 1)
		return;
	orig = (OpExpr *) linitial(scan->indexorderbyorig);
	if (!fts_is_distance_op((Node *) orig, &doc_first))
		return;
	other = (OpExpr *) copyObject(orig);
	CommuteOpExpr(other);
	ctx.scanned = (Node *) orig;
	ctx.commuted = (Node *) other;
	/* if a join above computes the distance itself, the filter has to agree with it */
	if (!fts_has_scanned((Node *) scan->scan.plan.targetlist, &ctx))
		return;
	query = doc_first ? lsecond(orig->args) : linitial(orig->args);
	ctx.distancefn = OidIsValid(orig->opfuncid) ? orig->opfuncid : get_opcode(orig->opno);

	unsafe = stmt->commandType != CMD_SELECT || stmt->hasModifyingCTE ||
		stmt->rowMarks != NIL ||
		fts_may_run_query((Node *) scan->scan.plan.targetlist, &ctx) ||
		fts_may_run_query((Node *) scan->scan.plan.qual, &ctx);
	/* the condition is evaluated again too, unless it is one key with the query
	 * ranked by (bm25_rescan) */
	cond = scan->indexqual != NIL ? (OpExpr *) linitial(scan->indexqual) : NULL;
	if (cond != NULL &&
		!(list_length(scan->indexqual) == 1 && IsA(cond, OpExpr) && IsA(query, Const) &&
		  IsA(lsecond(cond->args), Const) &&
		  !((Const *) query)->constisnull && !((Const *) lsecond(cond->args))->constisnull &&
		  fts_query_same(DatumGetFtsQuery(((Const *) query)->constvalue),
						 DatumGetFtsQuery(((Const *) lsecond(cond->args))->constvalue))))
		unsafe |= fts_may_run_query((Node *) scan->indexqualorig, &ctx);

	fn = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid,
						 CStringGetDatum("fts_current_distance"),
						 PointerGetDatum(buildoidvector(NULL, 0)),
						 ObjectIdGetDatum(get_func_namespace(ctx.distancefn)));
	bound = fts_bind_query_expr(query, list_make1_oid(scan->indexid), ctx.distancefn);
	if (!unsafe && fts_is_own_function(fn, "fts_current_distance"))
		ctx.repl = (Node *) makeFuncExpr(fn, FLOAT8OID, NIL, InvalidOid, InvalidOid,
										 COERCE_EXPLICIT_CALL);
	else if (bound != NULL)
	{
		OpExpr	   *op = (OpExpr *) copyObject(orig);

		if (doc_first)
			lsecond(op->args) = bound;
		else
			linitial(op->args) = bound;
		ctx.repl = (Node *) op;
	}
	else
		return;
	old = MemoryContextSwitchTo(GetMemoryChunkContext(stmt));
	scan->scan.plan.targetlist = (List *)
		fts_replace_scanned((Node *) scan->scan.plan.targetlist, &ctx);
	scan->scan.plan.qual = (List *)
		fts_replace_scanned((Node *) scan->scan.plan.qual, &ctx);
	MemoryContextSwitchTo(old);
}

static void
fts_adjust_node(Plan *plan, PlannedStmt *stmt)
{
	if (IsA(plan, Limit) && outerPlan(plan) != NULL && IsA(outerPlan(plan), IndexScan) &&
		fts_is_bm25_indexscan((IndexScan *) outerPlan(plan)))
	{
		MemoryContext old = MemoryContextSwitchTo(GetMemoryChunkContext(stmt));

		fts_hint_indexscan((IndexScan *) outerPlan(plan), (Limit *) plan);
		MemoryContextSwitchTo(old);
	}
	if (IsA(plan, IndexScan) && ((IndexScan *) plan)->indexorderbyorig != NIL &&
		fts_is_bm25_indexscan((IndexScan *) plan))
		fts_reuse_distance((IndexScan *) plan, stmt);
}

/*
 * Adjust a finished plan in place.  A cached plan comes back here each time it is
 * executed; doing it twice changes nothing and allocates nothing in the plan's
 * memory.  The plan lists every function it calls that is not built in, so most
 * plans need only the first test.
 */
static void
fts_adjust_statement(PlannedStmt *stmt)
{
	ListCell   *lc;
	bool		calls_functions = false;

	foreach(lc, stmt->invalItems)
		if (((PlanInvalItem *) lfirst(lc))->cacheId == PROCOID)
			calls_functions = true;
	if (!calls_functions)
		return;
	fts_walk_plan(stmt->planTree, fts_adjust_node, stmt);
	foreach(lc, stmt->subplans)
		fts_walk_plan((Plan *) lfirst(lc), fts_adjust_node, stmt);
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
	FtsExpandContext expand;
	Query	   *again = NULL;
	bool		late = fts_late_replan;
	List	   *seen = NIL;

	/* most statements have no `<=>`, and most databases not the extension */
	if (OidIsValid(get_index_am_oid("fts", true)) &&
		fts_mentions_distance_walker((Node *) parse, &seen))
		again = copyObject(parse);

replan:
	memset(&expand, 0, sizeof(expand));
	fts_late_replan = false;
	fts_planning++;
	PG_TRY();
	{
		if (again != NULL)
		{
			expand.glob = makeNode(PlannerGlobal);
			fts_bind_statement(parse, &expand);
			if (expand.serial)
				cursorOptions &= ~CURSOR_OPT_PARALLEL_OK;
		}
#if PG_VERSION_NUM >= 190000
		stmt = prev_planner_hook
			? prev_planner_hook(parse, query_string, cursorOptions, boundParams, es)
			: standard_planner(parse, query_string, cursorOptions, boundParams, es);
#else
		stmt = prev_planner_hook
			? prev_planner_hook(parse, query_string, cursorOptions, boundParams)
			: standard_planner(parse, query_string, cursorOptions, boundParams);
#endif
	}
	PG_CATCH();
	{
		fts_planning--;
		fts_late_replan = late; /* the error can be caught in a function */
		PG_RE_THROW();
	}
	PG_END_TRY();
	fts_planning--;

	/*
	 * fts_try() gave up on a lock.  If the planner needed that one, it has waited
	 * for it and holds it now, so bind once more.  Else the statement does not need
	 * it, and the second plan is as good as any.
	 */
	if (fts_late_replan && again != NULL && parse != again)
	{
		parse = again;
		goto replan;
	}
	fts_late_replan = late;
	if (expand.glob != NULL)
	{
		stmt->invalItems = list_concat(stmt->invalItems, expand.glob->invalItems);
		stmt->relationOids = list_concat_unique_oid(stmt->relationOids,
													expand.glob->relationOids);
		stmt->dependsOnRole |= expand.glob->dependsOnRole;
	}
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
	/* a prepared statement or a function may have kept the plan; if this runs in the
	 * planning of another statement, fts_planner() is to see it there */
	if (fts_late_replan && fts_planning == 0)
	{
		fts_late_replan = false;
		ResetPlanCache();
	}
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
 * placed in a plan by fts_reuse_distance(), directly in the target list of the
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
							 "Ranked queries read the score bounds of all posting blocks first and visit the most promising ones first, skipping those that cannot enter the top-k.",
							 "Results are identical; off uses the docid-order paths (block-max WAND, MaxScore, or exhaustive scoring above pg_fts.dense_score_min_df).",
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
							"Per-backend memory budget (MB) for the document-length arrays and dictionary directories used by ranked scans; 0 disables.",
							"A dense array of an index segment's document lengths (1 byte per document and 4 per heap page) lets scoring read a length with two array reads. The server-wide copy (pg_fts.shared_doclen) does not count. Where a backend needs its own, a segment that does not fit reads lengths from the index pages.",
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
