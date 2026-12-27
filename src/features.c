/*-------------------------------------------------------------------------
 *
 * features.c
 *		What an analyzed query contains: the features counted when it
 *		succeeds, and the attempts counted right away.
 *
 *-------------------------------------------------------------------------
 */
#include "pg_achievements.h"

#include "mb/pg_wchar.h"
#include "nodes/nodeFuncs.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"

#include "hooks.h"

/* JSONB operators: -> (text, int4), ->> (text, int4), @>, ? */
#define OID_JSONB_OBJECT_FIELD		3211
#define OID_JSONB_ARRAY_ELEMENT		3212
#define OID_JSONB_OBJECT_FIELD_TEXT 3477
#define OID_JSONB_ARRAY_ELEMENT_TEXT 3481
#define OID_JSONB_CONTAINS			3246
#define OID_JSONB_EXISTS			3247

/*
 * Features by query id.  A prepared statement is analyzed once and may run
 * any number of times later, in other transactions: its features can only
 * be found again through the query id the plan carries.  This needs query
 * ids, which _PG_init turns on with EnableQueryId() as pg_stat_statements
 * does; with compute_query_id = off only the execution that follows the
 * analysis counts.
 *
 * Every lookup or insert ticks feature_clock.  When the cache is full, the
 * entries not used during the last half of the capacity are dropped, so
 * the prepared statements a session keeps using stay.
 */
#define PGA_FEATURE_CACHE_SIZE 4096

typedef struct PgaFeatureEntry
{
	uint64		query_id;		/* hash key */
	uint64		last_used;		/* feature_clock of the last use */
	PgaFeatures features;
} PgaFeatureEntry;

static HTAB *feature_cache = NULL;
static uint64 feature_clock = 0;

/* walker state */
typedef struct PgaWalkContext
{
	PgaFeatures features;
	int			null_eq;
	int			cartesian;
	int			not_in;
	int			update_no_where;
	int			delete_no_where;
} PgaWalkContext;

/* One of the JSONB operators counted by jsonb_ops. */
static bool
pga_is_jsonb_op(Oid opno)
{
	switch (opno)
	{
		case OID_JSONB_OBJECT_FIELD:
		case OID_JSONB_ARRAY_ELEMENT:
		case OID_JSONB_OBJECT_FIELD_TEXT:
		case OID_JSONB_ARRAY_ELEMENT_TEXT:
		case OID_JSONB_CONTAINS:
		case OID_JSONB_EXISTS:
			return true;
		default:
			return false;
	}
}

/* "x = NULL": an equality operator with a NULL constant argument */
static bool
pga_is_null_equality(OpExpr *op)
{
	ListCell   *lc;
	bool		has_null = false;
	char	   *name;
	bool		result;

	if (list_length(op->args) != 2)
		return false;
	foreach(lc, op->args)
	{
		Node	   *arg = (Node *) lfirst(lc);

		while (arg && IsA(arg, RelabelType))
			arg = (Node *) ((RelabelType *) arg)->arg;
		if (arg && IsA(arg, Const) && ((Const *) arg)->constisnull)
			has_null = true;
	}
	if (!has_null)
		return false;

	name = get_opname(op->opno);
	result = (name != NULL && strcmp(name, "=") == 0);
	if (name)
		pfree(name);
	return result;
}

/* Range table entry of a plain table reference in a join tree, or NULL. */
static RangeTblEntry *
pga_plain_relation(Query *q, Node *item)
{
	RangeTblEntry *rte;

	if (item == NULL || !IsA(item, RangeTblRef))
		return NULL;
	rte = rt_fetch(((RangeTblRef *) item)->rtindex, q->rtable);
	return (rte->rtekind == RTE_RELATION && !rte->lateral) ? rte : NULL;
}

/*
 * Does the query join tables without any condition at all: "FROM a, b" or
 * "a CROSS JOIN b" with no WHERE clause?  Only plain tables count, so that
 * "FROM t, LATERAL f(t.x)" or "FROM t, generate_series(...)" do not.
 */
static bool
pga_is_cartesian(Query *q)
{
	ListCell   *lc;
	int			tables = 0;

	if (q->jointree == NULL || q->jointree->quals != NULL)
		return false;

	foreach(lc, q->jointree->fromlist)
	{
		Node	   *item = (Node *) lfirst(lc);

		if (pga_plain_relation(q, item) != NULL)
			tables++;
		else if (IsA(item, JoinExpr))
		{
			JoinExpr   *j = (JoinExpr *) item;

			if (j->jointype == JOIN_INNER && j->quals == NULL &&
				pga_plain_relation(q, j->larg) != NULL &&
				pga_plain_relation(q, j->rarg) != NULL)
				return true;
		}
	}
	return tables >= 2;
}

/*
 * Walk the analyzed query, including subqueries, CTEs and sublinks, and
 * collect the features counted by jsonb_ops, join_count_max, null_eq,
 * terminate_backend, listen_notify, cartesian_product, not_in_subquery and
 * the per-query flags.
 */
static bool
pga_walker(Node *node, void *context)
{
	PgaWalkContext *ctx = (PgaWalkContext *) context;

	if (node == NULL)
		return false;

	if (IsA(node, Query))
	{
		Query	   *q = (Query *) node;
		ListCell   *lc;

		PgaFeatures *f = &ctx->features;

		if (q->cteList != NIL)
			f->flags |= PF_CTE;
		if (q->hasRecursive)
			f->flags |= PF_RECURSIVE;
		if (q->hasWindowFuncs)
			f->flags |= PF_WINDOW;
		if (q->onConflict != NULL)
			f->flags |= PF_UPSERT;
		if (q->returningList != NIL)
			f->flags |= PF_RETURNING;
#if PG_VERSION_NUM >= 150000
		if (q->commandType == CMD_MERGE)
			f->flags |= PF_MERGE;
#endif
		if (q->groupingSets != NIL)
			f->flags |= PF_GROUPING;
		if (pga_is_cartesian(q))
			ctx->cartesian++;

		/* also inside a CTE: WITH x AS (UPDATE t SET ...) SELECT ... */
		if (q->commandType == CMD_UPDATE && q->jointree->quals == NULL)
			ctx->update_no_where++;
		if (q->commandType == CMD_DELETE && q->jointree->quals == NULL)
			ctx->delete_no_where++;

		foreach(lc, q->rowMarks)
		{
			RowMarkClause *rc = (RowMarkClause *) lfirst(lc);

			if (rc->waitPolicy == LockWaitSkip)
				f->flags |= PF_SKIP_LOCKED;
		}

		foreach(lc, q->rtable)
		{
			RangeTblEntry *rte = (RangeTblEntry *) lfirst(lc);

			if (rte->rtekind == RTE_JOIN)
				f->joins++;
			if (rte->lateral)
				f->flags |= PF_LATERAL;
		}

		return query_tree_walker(q, pga_walker, context, 0);
	}

	if (IsA(node, OpExpr))
	{
		OpExpr	   *op = (OpExpr *) node;

		if (pga_is_jsonb_op(op->opno))
			ctx->features.jsonb_ops++;
		else if (pga_is_null_equality(op))
			ctx->null_eq++;
	}
	else if (IsA(node, FuncExpr))
	{
		Oid			funcid = ((FuncExpr *) node)->funcid;

		if (funcid == F_PG_TERMINATE_BACKEND)
			ctx->features.terminate++;
		else if (funcid == F_PG_NOTIFY)
			ctx->features.notify++;
	}
	else if (IsA(node, BoolExpr) && ((BoolExpr *) node)->boolop == NOT_EXPR)
	{
		Node	   *arg = (Node *) linitial(((BoolExpr *) node)->args);

		/* "x NOT IN (SELECT ...)" is parsed as NOT (x = ANY (SELECT ...)) */
		if (IsA(arg, SubLink) && ((SubLink *) arg)->subLinkType == ANY_SUBLINK)
			ctx->not_in++;
	}

	return expression_tree_walker(node, pga_walker, context);
}

/*
 * After parse analysis "*" is already expanded into columns, but the Vars
 * created by the expansion keep the location of the "*" (or "t.*") in the
 * source text.  The text is only inspected, never stored.
 */
static bool
pga_has_select_star(ParseState *pstate, Query *query)
{
	const char *src = pstate->p_sourcetext;
	ListCell   *lc;
	size_t		srclen;

	if (src == NULL)
		return false;
	srclen = strlen(src);

	foreach(lc, query->targetList)
	{
		TargetEntry *te = (TargetEntry *) lfirst(lc);
		Var		   *var;
		const char *p;

		if (te->resjunk || te->expr == NULL || !IsA(te->expr, Var))
			continue;
		var = (Var *) te->expr;
		if (var->location < 0 || (size_t) var->location >= srclen)
			continue;

		/* skip an optional qualifier such as t. or "T". */
		p = src + var->location;
		while (*p && (isalnum((unsigned char) *p) || *p == '_' || *p == '$' ||
					  *p == '"' || *p == '.' || IS_HIGHBIT_SET(*p)))
			p++;
		if (*p == '*')
			return true;
	}
	return false;
}

/* Drop the cached features not used lately, see PgaFeatureEntry. */
static void
pga_trim_feature_cache(void)
{
	HASH_SEQ_STATUS status;
	PgaFeatureEntry *entry;

	hash_seq_init(&status, feature_cache);
	while ((entry = hash_seq_search(&status)) != NULL)
	{
		if (entry->last_used + PGA_FEATURE_CACHE_SIZE / 2 <= feature_clock)
			(void) hash_search(feature_cache, &entry->query_id, HASH_REMOVE, NULL);
	}
}

/* Remember the features of an analyzed query under its query id. */
static void
pga_remember_features(uint64 query_id, const PgaFeatures *features)
{
	PgaFeatureEntry *entry;

	if (query_id == UINT64CONST(0))
		return;

	if (feature_cache == NULL)
	{
		HASHCTL		ctl;

		memset(&ctl, 0, sizeof(ctl));
		ctl.keysize = sizeof(uint64);
		ctl.entrysize = sizeof(PgaFeatureEntry);
		ctl.hcxt = TopMemoryContext;
		feature_cache = hash_create("pg_achievements query features", 256,
									&ctl, HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}
	else if (hash_get_num_entries(feature_cache) >= PGA_FEATURE_CACHE_SIZE)
		pga_trim_feature_cache();

	entry = hash_search(feature_cache, &query_id, HASH_ENTER, NULL);
	entry->last_used = ++feature_clock;
	entry->features = *features;
}

/* Features remembered for a query id, or NULL. */
const PgaFeatures *
pga_lookup_features(uint64 query_id)
{
	PgaFeatureEntry *entry;

	if (query_id == UINT64CONST(0) || feature_cache == NULL)
		return NULL;
	entry = hash_search(feature_cache, &query_id, HASH_FIND, NULL);
	if (entry == NULL)
		return NULL;
	entry->last_used = ++feature_clock;
	return &entry->features;
}

/*
 * Inspect an analyzed query: fill in its features, remember them under its
 * query id, and bump the attempt counters.
 */
void
pga_inspect_query(ParseState *pstate, Query *query, PgaFeatures *features)
{
	PgaWalkContext ctx;

	memset(&ctx, 0, sizeof(ctx));
	(void) pga_walker((Node *) query, &ctx);

	*features = ctx.features;
	if (query->commandType == CMD_SELECT)
		features->flags |= PF_SELECT;
	pga_remember_features(query->queryId, features);

	/* counted immediately: the attempt is what matters */
	if (ctx.update_no_where > 0)
		pga_count(PGA_C_UPDATE_NO_WHERE, 1);
	if (ctx.delete_no_where > 0)
		pga_count(PGA_C_DELETE_NO_WHERE, 1);
	if (ctx.null_eq > 0)
		pga_count(PGA_C_NULL_EQ, 1);
	if (ctx.cartesian > 0)
		pga_count(PGA_C_CARTESIAN_PRODUCT, 1);
	if (ctx.not_in > 0)
		pga_count(PGA_C_NOT_IN_SUBQUERY, 1);
	if (query->commandType == CMD_SELECT &&
		pga_has_select_star(pstate, query))
		pga_count(PGA_C_SELECT_STAR, 1);
}
