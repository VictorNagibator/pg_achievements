/*-------------------------------------------------------------------------
 *
 * hooks.c
 *		Event detection: parse analysis, utility commands, executor, errors,
 *		transactions and authentication.  What a query or a command contains
 *		is worked out in features.c and utility.c.
 *
 * Rules:
 *	- only top-level statements are counted unless track_nested is on;
 *	- update_no_where, delete_no_where, null_eq, select_star,
 *	  cartesian_product and not_in_subquery are counted at parse analysis
 *	  (the attempt matters); everything else derived from a query is kept as
 *	  "pending" and counted only when the statement finishes successfully
 *	  (ExecutorEnd or the end of ProcessUtility);
 *	- our own code runs inside PG_TRY: an internal failure prints a single
 *	  WARNING, disables tracking for the session and never breaks the user's
 *	  query.  Errors of the hooked functions themselves propagate unchanged,
 *	  and so do a query cancel and the like that arrive while our code runs
 *	  (see pga_error_is_for_user).
 *
 *-------------------------------------------------------------------------
 */
#include "pg_achievements.h"

#include "access/xact.h"
#include "executor/executor.h"
#include "libpq/auth.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "parser/analyze.h"
#include "tcop/utility.h"
#include "utils/builtins.h"
#include "utils/datetime.h"
#include "utils/elog.h"
#include "utils/rel.h"
#include "utils/timestamp.h"

#include "hooks.h"

/* PostgreSQL 19 passes the query jumble to post_parse_analyze_hook as const */
#if PG_VERSION_NUM >= 190000
typedef const JumbleState PgaJumbleState;
#else
typedef JumbleState PgaJumbleState;
#endif

static post_parse_analyze_hook_type prev_post_parse_analyze_hook = NULL;
static ProcessUtility_hook_type prev_ProcessUtility = NULL;
static ExecutorRun_hook_type prev_ExecutorRun = NULL;
static ExecutorFinish_hook_type prev_ExecutorFinish = NULL;
static ExecutorEnd_hook_type prev_ExecutorEnd = NULL;
static emit_log_hook_type prev_emit_log_hook = NULL;
static ClientAuthentication_hook_type prev_ClientAuthentication = NULL;

/* depth of executor / utility nesting, as in pg_stat_statements */
static int	nesting_level = 0;

/* the session has just authenticated: count "connect" at startup commit */
static bool startup_pending = false;

/*
 * Nesting level of the statement prepared by a top-level PREPARE or run by
 * a top-level EXECUTE, which counts like a top-level statement; -1 when
 * there is none.
 */
static int	execute_level = -1;

/*
 * Nesting level of the query run by a FETCH, whose rows are counted by
 * pga_ProcessUtility; -1 when there is none.
 */
static int	fetch_level = -1;

/*
 * The statement analyzed last at each nesting level, counted when it
 * succeeds.  "valid" is cleared once it has been counted.
 */
#define PGA_MAX_NESTING 32

typedef struct PgaPending
{
	bool		valid;
	uint64		query_id;		/* 0 if query ids are not computed */
	PgaFeatures features;
} PgaPending;

static PgaPending pending[PGA_MAX_NESTING];

/* Local wall-clock time of a statement, see pga_local_time() */
typedef struct PgaLocalTime
{
	int			hour;			/* -1 if the time could not be converted */
	int			minute;
	int			dow;			/* 0 = Sunday */
	int			mon;			/* 1..12 */
	int			mday;
	int32		day;			/* day number as returned by date2j() */
} PgaLocalTime;

/*
 * Is an error caught by PGA_GUARD not ours, but meant for the statement of
 * the user?  Catalog lookups in the hooks process interrupts and take locks,
 * so a cancel request, statement_timeout, lock_timeout, a deadlock or a
 * recovery conflict can strike there; swallowing it would let the statement
 * run on.  While interrupts are held off (transaction callbacks) none of
 * this can be delivered, and nothing may be thrown.
 */
static bool
pga_error_is_for_user(int sqlerrcode, uint32 holdoff_count)
{
	if (holdoff_count > 0)
		return false;
	return sqlerrcode == ERRCODE_QUERY_CANCELED ||
		sqlerrcode == ERRCODE_LOCK_NOT_AVAILABLE ||
		sqlerrcode == ERRCODE_T_R_DEADLOCK_DETECTED ||
		sqlerrcode == ERRCODE_T_R_SERIALIZATION_FAILURE;
}

/*
 * Run our own code so that its errors never reach the user, see above.
 *
 * Throwing an error zeroes the interrupt holdoff counters, on the assumption
 * that the transaction gets aborted.  We go on instead, possibly inside the
 * holdoff section of a commit or abort, whose RESUME_INTERRUPTS() would then
 * wrap the counter around and leave the session deaf to cancel requests: so
 * the counters are restored.
 */
#define PGA_GUARD_BEGIN \
	do { \
		uint32		pga_guard_holdoff = InterruptHoldoffCount; \
		uint32		pga_guard_cancel_holdoff = QueryCancelHoldoffCount; \
		MemoryContext pga_guard_cxt = CurrentMemoryContext; \
		PG_TRY(); \
		{

#define PGA_GUARD_END \
		} \
		PG_CATCH(); \
		{ \
			ErrorData  *pga_edata; \
			if (pga_error_is_for_user(geterrcode(), pga_guard_holdoff)) \
				PG_RE_THROW(); \
			InterruptHoldoffCount = pga_guard_holdoff; \
			QueryCancelHoldoffCount = pga_guard_cancel_holdoff; \
			MemoryContextSwitchTo(pga_guard_cxt); \
			pga_edata = CopyErrorData(); \
			FlushErrorState(); \
			if (pga_shared != NULL && LWLockHeldByMe(pga_shared->lock)) \
				LWLockRelease(pga_shared->lock); \
			if (pga_shared != NULL && LWLockHeldByMe(pga_shared->queue_lock)) \
				LWLockRelease(pga_shared->queue_lock); \
			pga_disable_session(pga_edata); \
			FreeErrorData(pga_edata); \
		} \
		PG_END_TRY(); \
	} while (0)

/*
 * Is the current nesting level counted: top level, the statement of a
 * top-level PREPARE or EXECUTE, or anything with track_nested?
 */
static inline bool
pga_level_tracked(void)
{
	return nesting_level == 0 || nesting_level == execute_level ||
		pga_track_nested;
}

/* Is the current nesting level that of a top-level statement? */
static inline bool
pga_level_top(void)
{
	return nesting_level == 0 || nesting_level == execute_level;
}

/* Pending features of the statement at the current nesting level. */
static inline PgaPending *
pga_pending_slot(void)
{
	return &pending[Min(nesting_level, PGA_MAX_NESTING - 1)];
}

/*
 * Local wall-clock time of a timestamp, in the session time zone.  All
 * fields but the minute are cached for the current hour to keep the hooks
 * cheap; the minute is derived from the offset into that hour.
 */
static void
pga_local_time(TimestampTz ts, PgaLocalTime *lt)
{
	static TimestampTz hour_start = 0;
	static TimestampTz hour_end = 0;
	static PgaLocalTime cached_lt = {-1};
	static pg_tz *c_tz = NULL;
	struct pg_tm tm;
	fsec_t		fsec;
	int			tz;

	if (!(ts >= hour_start && ts < hour_end && c_tz == session_timezone))
	{
		if (timestamp2tm(ts, &tz, &tm, &fsec, NULL, NULL) != 0)
		{
			memset(lt, 0, sizeof(*lt));
			lt->hour = -1;
			return;
		}

		cached_lt.hour = tm.tm_hour;
		cached_lt.day = date2j(tm.tm_year, tm.tm_mon, tm.tm_mday);
		cached_lt.dow = j2day(cached_lt.day);
		cached_lt.mon = tm.tm_mon;
		cached_lt.mday = tm.tm_mday;
		c_tz = session_timezone;
		hour_start = ts - ((int64) tm.tm_min * SECS_PER_MINUTE + tm.tm_sec) * USECS_PER_SEC - fsec;
		hour_end = hour_start + USECS_PER_HOUR;
	}

	*lt = cached_lt;
	lt->minute = (int) ((ts - hour_start) / USECS_PER_MINUTE);
}

/* time of the current statement, faked in test builds */
static TimestampTz
pga_statement_time(void)
{
#ifdef PGA_TESTING
	if (pga_test_now != NULL && pga_test_now[0] != '\0')
		return pga_now();
#endif
	return GetCurrentStatementStartTimestamp();
}

/* Statement started between 03:00 and 05:00 local time. */
static bool
pga_is_night(const PgaLocalTime *lt)
{
	return lt->hour >= 3 && lt->hour < 5;
}

/* Statement started in the very first minute of a year, local time. */
static bool
pga_is_new_year(const PgaLocalTime *lt)
{
	return lt->mon == 1 && lt->mday == 1 && lt->hour == 0 && lt->minute == 0;
}

/* Statement started on a Friday at 18:00 or later, local time. */
bool
pga_is_friday_evening(void)
{
	PgaLocalTime lt;

	pga_local_time(pga_statement_time(), &lt);
	return lt.dow == 5 && lt.hour >= 18;
}

/*
 * post_parse_analyze_hook: inspect every analyzed statement.  Attempt
 * counters are bumped here; the structural features are kept as pending
 * (and by query id) until the statement succeeds.
 */
static void
pga_post_parse_analyze(ParseState *pstate, Query *query, PgaJumbleState *jstate)
{
	if (prev_post_parse_analyze_hook)
		prev_post_parse_analyze_hook(pstate, query, jstate);

	if (!pga_tracking_active() || !pga_level_tracked())
		return;

	PGA_GUARD_BEGIN;
	{
		PgaPending *p = pga_pending_slot();

#ifdef PGA_TESTING
		if (pga_test_inject_error == PGA_INJECT_PARSE)
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("pg_achievements: injected error")));
		if (pga_test_inject_error == PGA_INJECT_CANCEL)
		{
			/* a cancel strikes once; RESET would not get past it otherwise */
			pga_test_inject_error = PGA_INJECT_OFF;
			ereport(ERROR,
					(errcode(ERRCODE_QUERY_CANCELED),
					 errmsg("pg_achievements: injected cancel")));
		}
#endif

		memset(p, 0, sizeof(PgaPending));

		if (pga_sync_role())
		{
			p->valid = true;
			p->query_id = query->queryId;

			if (query->commandType != CMD_UTILITY)
				pga_inspect_query(pstate, query, &p->features);
		}
	}
	PGA_GUARD_END;
}

/*
 * Count a statement that has just succeeded: its structural features (none
 * for a utility command), and what depends on the time it started.
 */
static void
pga_count_success(const PgaFeatures *f)
{
	PgaLocalTime lt;
	uint32		flags = f->flags;

	if (flags & PF_SELECT)
		pga_count(PGA_C_STMT_SELECT, 1);
	if (flags & PF_CTE)
		pga_count(PGA_C_CTE_ANY, 1);
	if (flags & PF_RECURSIVE)
		pga_count(PGA_C_CTE_RECURSIVE, 1);
	if (flags & PF_WINDOW)
		pga_count(PGA_C_WINDOW_FUNC, 1);
	if (flags & PF_LATERAL)
		pga_count(PGA_C_LATERAL, 1);
	if (f->jsonb_ops > 0)
		pga_count(PGA_C_JSONB_OPS, f->jsonb_ops);
	if (f->joins > 0)
		pga_count_max(PGA_C_JOIN_COUNT_MAX, f->joins);
	if (f->terminate > 0)
		pga_count(PGA_C_TERMINATE_BACKEND, f->terminate);
	if (flags & PF_UPSERT)
		pga_count(PGA_C_UPSERT, 1);
	if (flags & PF_RETURNING)
		pga_count(PGA_C_RETURNING, 1);
	if (flags & PF_MERGE)
		pga_count(PGA_C_MERGE, 1);
	if (flags & PF_SKIP_LOCKED)
		pga_count(PGA_C_SKIP_LOCKED, 1);
	if (flags & PF_GROUPING)
		pga_count(PGA_C_GROUPING_SETS, 1);
	if (f->notify > 0)
		pga_count(PGA_C_LISTEN_NOTIFY, f->notify);

	pga_local_time(pga_statement_time(), &lt);
	if (lt.hour < 0)
		return;
	if (pga_is_night(&lt))
		pga_count(PGA_C_NIGHT_QUERY, 1);
	if (pga_is_new_year(&lt))
		pga_count(PGA_C_NEW_YEAR_QUERY, 1);
	pga_note_active_day(lt.day);
}

/* Count the pending statement of a nesting level, if not done yet. */
static void
pga_apply_pending(PgaPending *p)
{
	if (!p->valid)
		return;
	p->valid = false;
	pga_count_success(&p->features);
}

/*
 * Count a statement the executor has finished.  It is usually the one
 * analyzed last at this level; otherwise (a prepared statement analyzed in
 * an earlier transaction) its features are looked up by query id.  If
 * they are unknown, only what depends on the time is counted.
 */
static void
pga_apply_executed(PlannedStmt *stmt)
{
	PgaPending *p = pga_pending_slot();
	const PgaFeatures *f;
	PgaFeatures none;

	if (p->valid && p->query_id == stmt->queryId)
	{
		pga_apply_pending(p);
		return;
	}
	if (!pga_sync_role())
		return;

	f = pga_lookup_features(stmt->queryId);
	if (f == NULL)
	{
		memset(&none, 0, sizeof(none));
		f = &none;
	}
	pga_count_success(f);
}

/*
 * Find a sequential scan of a big table (reltuples >= big_table_rows) in
 * the plan state tree; stops at the first one.
 */
static bool
pga_seqscan_walker(PlanState *ps, void *context)
{
	if (ps == NULL)
		return false;

	if (IsA(ps, SeqScanState))
	{
		Relation	rel = ((ScanState *) ps)->ss_currentRelation;

		if (rel != NULL && rel->rd_rel->reltuples >= (float4) pga_big_table_rows)
		{
			*(bool *) context = true;
			return true;
		}
	}
	return planstate_tree_walker(ps, pga_seqscan_walker, context);
}

/*
 * Are the rows of a statement counted by each ExecutorRun, rather than once
 * in ExecutorEnd?  A client may fetch a SELECT in portions (Execute messages
 * with a row limit, as JDBC does with setFetchSize): each portion is a call
 * of ExecutorRun that starts es_processed from zero, so at the end only the
 * last one is left there.  A statement that changes data always runs to
 * completion in one call, but may still fail in ExecutorFinish (AFTER
 * triggers), so its rows wait for ExecutorEnd.
 */
static inline bool
pga_rows_counted_by_run(QueryDesc *queryDesc)
{
	return queryDesc->operation == CMD_SELECT &&
		!queryDesc->plannedstmt->hasModifyingCTE;
}

/* Count the rows of the last ExecutorRun: returned, or affected by DML. */
static void
pga_count_rows(QueryDesc *queryDesc)
{
	if (queryDesc->estate != NULL && queryDesc->estate->es_processed > 0)
		pga_count(PGA_C_ROWS_PROCESSED,
				  (int64) Min(queryDesc->estate->es_processed,
							  (uint64) PG_INT64_MAX));
}

#if PG_VERSION_NUM >= 180000
static void
pga_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction, uint64 count)
#else
static void
pga_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction, uint64 count,
				bool execute_once)
#endif
{
	nesting_level++;
	PG_TRY();
	{
#if PG_VERSION_NUM >= 180000
		if (prev_ExecutorRun)
			prev_ExecutorRun(queryDesc, direction, count);
		else
			standard_ExecutorRun(queryDesc, direction, count);
#else
		if (prev_ExecutorRun)
			prev_ExecutorRun(queryDesc, direction, count, execute_once);
		else
			standard_ExecutorRun(queryDesc, direction, count, execute_once);
#endif
	}
	PG_FINALLY();
	{
		nesting_level--;
	}
	PG_END_TRY();

	/*
	 * Rows of cursors are counted when they are fetched, see
	 * pga_ProcessUtility.  That leaves out FETCH itself, and the commit that
	 * saves the rows of a WITH HOLD cursor in a tuplestore.  The commit runs
	 * after the COMMIT command, at level 0, where a plain SELECT goes to a
	 * tuplestore in no other case; EXECUTE uses one too, but at level 1.
	 */
	if (pga_tracking_active() && pga_level_tracked() &&
		nesting_level != fetch_level &&
		!(nesting_level == 0 && queryDesc->dest->mydest == DestTuplestore) &&
		pga_rows_counted_by_run(queryDesc))
	{
		PGA_GUARD_BEGIN;
		{
			if (pga_sync_role())
				pga_count_rows(queryDesc);
		}
		PGA_GUARD_END;
	}
}

static void
pga_ExecutorFinish(QueryDesc *queryDesc)
{
	nesting_level++;
	PG_TRY();
	{
		if (prev_ExecutorFinish)
			prev_ExecutorFinish(queryDesc);
		else
			standard_ExecutorFinish(queryDesc);
	}
	PG_FINALLY();
	{
		nesting_level--;
	}
	PG_END_TRY();
}

static void
pga_ExecutorEnd(QueryDesc *queryDesc)
{
	if (pga_tracking_active() && pga_level_tracked())
	{
		PGA_GUARD_BEGIN;
		{
			bool		big_seqscan = false;

			pga_apply_executed(queryDesc->plannedstmt);

			if (queryDesc->planstate != NULL)
			{
				(void) pga_seqscan_walker(queryDesc->planstate, &big_seqscan);
				if (big_seqscan)
					pga_count(PGA_C_SEQSCAN_BIG, 1);
			}

			if (!pga_rows_counted_by_run(queryDesc))
				pga_count_rows(queryDesc);

			if (pga_level_top())
			{
				TimestampTz now = GetCurrentTimestamp();
				int64		duration;

				duration = now - GetCurrentStatementStartTimestamp() +
					pga_duration_shift_us();
				if (duration >= 60 * USECS_PER_SEC)
					pga_count(PGA_C_QUERY_OVER_60S, 1);
				if (duration >= USECS_PER_HOUR)
					pga_count(PGA_C_QUERY_OVER_1H, 1);

				pga_maybe_flush_by_time(now);
			}
		}
		PGA_GUARD_END;
	}

	if (prev_ExecutorEnd)
		prev_ExecutorEnd(queryDesc);
	else
		standard_ExecutorEnd(queryDesc);
}

static void
pga_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
				   bool readOnlyTree, ProcessUtilityContext context,
				   ParamListInfo params, QueryEnvironment *queryEnv,
				   DestReceiver *dest, QueryCompletion *qc)
{
	PgaUtilityEvents ev;
	volatile bool track = false;	/* set inside PG_TRY, read after it */
	int			level = nesting_level;
	int			saved_execute_level = execute_level;
	int			saved_fetch_level = fetch_level;
	bool		is_execute = IsA(pstmt->utilityStmt, ExecuteStmt);
	bool		is_prepare = IsA(pstmt->utilityStmt, PrepareStmt);
	bool		is_fetch = IsA(pstmt->utilityStmt, FetchStmt);
	bool		top = pga_level_top();

	ev.n = 0;
	if (pga_tracking_active() && pga_level_tracked())
	{
		PGA_GUARD_BEGIN;
		{
			pga_classify_utility(pstmt->utilityStmt, queryString, &ev);
			track = true;
		}
		PGA_GUARD_END;
	}

	nesting_level++;

	/*
	 * PREPARE and EXECUTE are how a statement is sent, so the statement
	 * counts as if it had been sent at their level, as with the protocol
	 * messages Parse and Execute, which do not nest: PREPARE analyzes it
	 * (attempt counters, and its features for later executions), EXECUTE
	 * runs it.
	 */
	if ((is_execute || is_prepare) && top)
		execute_level = nesting_level;
	if (is_fetch)
		fetch_level = nesting_level;

	PG_TRY();
	{
		if (prev_ProcessUtility)
			prev_ProcessUtility(pstmt, queryString, readOnlyTree, context,
								params, queryEnv, dest, qc);
		else
			standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
									params, queryEnv, dest, qc);
	}
	PG_FINALLY();
	{
		nesting_level--;
		execute_level = saved_execute_level;
		fetch_level = saved_fetch_level;
	}
	PG_END_TRY();

	if (track && pga_tracking_active())
	{
		PGA_GUARD_BEGIN;
		{
			PgaPending *p = &pending[Min(level, PGA_MAX_NESTING - 1)];

			/* SET ROLE and friends switch the role events are counted for */
			(void) pga_sync_role();

			for (int i = 0; i < ev.n; i++)
				pga_count(ev.counters[i], ev.amounts[i]);

			/*
			 * Rows fetched from a cursor.  They are counted here and not in
			 * pga_ExecutorRun, because the executor does not run at all for
			 * a WITH HOLD cursor after the commit.  MOVE has another tag.
			 */
			if (is_fetch && qc != NULL && qc->commandTag == CMDTAG_FETCH)
				pga_count(PGA_C_ROWS_PROCESSED,
						  (int64) Min(qc->nprocessed, (uint64) PG_INT64_MAX));
			if (is_execute)
				p->valid = false;	/* the statement it ran has counted */
			else
				pga_apply_pending(p);

			if (level == 0)
				pga_maybe_flush_by_time(GetCurrentTimestamp());
		}
		PGA_GUARD_END;
	}
}

/*
 * emit_log_hook: count syntax errors, deadlocks, serialization failures,
 * missing tables and divisions by zero of this backend.
 */
static void
pga_emit_log(ErrorData *edata)
{
	if (prev_emit_log_hook)
		prev_emit_log_hook(edata);

	/* no allocation, no locks, no ereport here */
	if (edata->elevel == ERROR && pga_tracking_active())
		pga_count_error(edata->sqlerrcode);
}

/* ClientAuthentication_hook: note a successful login. */
static void
pga_client_authentication(Port *port, int status)
{
	if (prev_ClientAuthentication)
		prev_ClientAuthentication(port, status);

	/*
	 * The client is not ready for notices yet, and per-role settings such
	 * as opt_out are applied later: just remember to count the connection
	 * when the startup transaction commits.
	 */
	if (status == STATUS_OK)
		startup_pending = true;
}

/*
 * Transaction callback: count the connection at the end of the startup
 * transaction, check for rollbacks of old transactions, and flush local
 * deltas at every commit and abort.
 */
static void
pga_xact_callback(XactEvent event, void *arg)
{
	switch (event)
	{
		case XACT_EVENT_PRE_COMMIT:
			if (startup_pending)
			{
				startup_pending = false;
				if (pga_tracking_active())
				{
					PGA_GUARD_BEGIN;
					{
						if (pga_sync_role())
							pga_count(PGA_C_CONNECT, 1);
					}
					PGA_GUARD_END;
				}
			}
			break;

		case XACT_EVENT_COMMIT:
		case XACT_EVENT_PREPARE:
			memset(pending, 0, sizeof(pending));
			if (pga_shared != NULL && !pga_session_disabled)
			{
				PGA_GUARD_BEGIN;
				{
#ifdef PGA_TESTING
					if (pga_test_inject_error == PGA_INJECT_COMMIT)
						ereport(ERROR,
								(errcode(ERRCODE_INTERNAL_ERROR),
								 errmsg("pg_achievements: injected error")));
#endif
					pga_flush_local(pga_tracking_active());
				}
				PGA_GUARD_END;
			}
			break;

		case XACT_EVENT_ABORT:
			memset(pending, 0, sizeof(pending));
			if (pga_shared != NULL && !pga_session_disabled)
			{
				PGA_GUARD_BEGIN;
				{
					if (pga_tracking_active())
					{
						int64		age;

						age = GetCurrentTimestamp() -
							GetCurrentTransactionStartTimestamp() +
							pga_duration_shift_us();
						if (age >= USECS_PER_HOUR)
							pga_count(PGA_C_ROLLBACK_LONG_XACT, 1);
					}
					pga_flush_local(pga_tracking_active());
				}
				PGA_GUARD_END;
			}
			break;

		default:
			break;
	}
}

/*
 * Chain all hooks; previous hooks are always called, so other extensions
 * (pg_stat_statements, auto_explain) keep working in any preload order.
 */
void
pga_install_hooks(void)
{
	prev_post_parse_analyze_hook = post_parse_analyze_hook;
	post_parse_analyze_hook = pga_post_parse_analyze;
	prev_ProcessUtility = ProcessUtility_hook;
	ProcessUtility_hook = pga_ProcessUtility;
	prev_ExecutorRun = ExecutorRun_hook;
	ExecutorRun_hook = pga_ExecutorRun;
	prev_ExecutorFinish = ExecutorFinish_hook;
	ExecutorFinish_hook = pga_ExecutorFinish;
	prev_ExecutorEnd = ExecutorEnd_hook;
	ExecutorEnd_hook = pga_ExecutorEnd;
	prev_emit_log_hook = emit_log_hook;
	emit_log_hook = pga_emit_log;
	prev_ClientAuthentication = ClientAuthentication_hook;
	ClientAuthentication_hook = pga_client_authentication;

	RegisterXactCallback(pga_xact_callback, NULL);
}
