/*-------------------------------------------------------------------------
 *
 * utility.c
 *		Which counters a utility command bumps, decided from its parse tree.
 *
 * Everything here runs before the command, on a parse tree nobody has
 * validated yet, and must not throw on bad input, see pga_classify_utility().
 *
 *-------------------------------------------------------------------------
 */
#include "pg_achievements.h"

#include "access/xact.h"
#include "catalog/namespace.h"
#include "catalog/pg_class.h"
#include "commands/dbcommands.h"
#if PG_VERSION_NUM >= 190000
#include "catalog/pg_database.h"	/* get_database_oid() moved here in 19 */
#endif
#include "commands/defrem.h"
#include "commands/extension.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "tcop/utility.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"

#include "hooks.h"

/* Remember a counter to bump after the utility command succeeds. */
static void
pga_add_event(PgaUtilityEvents *ev, PgaCounter c, int64 amount)
{
	if (ev->n < lengthof(ev->counters))
	{
		ev->counters[ev->n] = c;
		ev->amounts[ev->n] = amount;
		ev->n++;
	}
}

/*
 * Value of a boolean option such as EXPLAIN (ANALYZE) or VACUUM (FULL).
 *
 * This runs before the command, on a parse tree nobody has validated yet,
 * so it must never throw: defGetBoolean() would turn a typo of the user,
 * such as EXPLAIN (ANALYZE maybe), into an "internal error" that disables
 * tracking for the whole session.  An invalid value counts as off; the
 * command itself reports the error.  As in the commands, the last
 * occurrence of an option wins.
 */
static bool
pga_option_enabled(List *options, const char *name)
{
	ListCell   *lc;
	bool		result = false;

	foreach(lc, options)
	{
		DefElem    *opt = (DefElem *) lfirst(lc);
		bool		value;

		if (strcmp(opt->defname, name) != 0)
			continue;

		if (opt->arg == NULL)
			result = true;		/* bare option: EXPLAIN (ANALYZE) */
		else if (IsA(opt->arg, Integer))
			result = intVal(opt->arg) == 1;
#if PG_VERSION_NUM >= 150000
		else if (IsA(opt->arg, Boolean))
			result = boolVal(opt->arg);
#endif
		else if (IsA(opt->arg, String))
			result = parse_bool(strVal(opt->arg), &value) && value;
		else
			result = false;
	}
	return result;
}

/*
 * RangeVar of a possibly qualified name list, or NULL if the name has more
 * than three parts.  makeRangeVarFromNameList() throws in that case, and
 * this runs before the command has validated its own parse tree.
 */
static RangeVar *
pga_rangevar_from_names(List *names)
{
	if (list_length(names) < 1 || list_length(names) > 3)
		return NULL;
	return makeRangeVarFromNameList(names);
}

/*
 * Does a relation exist?  Never throws: a cross-database reference, which
 * RangeVarGetRelid() refuses with an error, simply does not exist here (the
 * command fails on it anyway).
 */
static bool
pga_relation_exists(RangeVar *rv)
{
	if (rv == NULL || rv->relname == NULL)
		return false;
	if (rv->catalogname != NULL &&
		strcmp(rv->catalogname, get_database_name(MyDatabaseId)) != 0)
		return false;
	return OidIsValid(RangeVarGetRelid(rv, NoLock, true));
}

/*
 * Would CREATE INDEX IF NOT EXISTS find its index already there?  The index
 * lives in the schema of its table.
 */
static bool
pga_index_exists(IndexStmt *stmt)
{
	Oid			relid;

	if (stmt->idxname == NULL || !pga_relation_exists(stmt->relation))
		return false;
	relid = RangeVarGetRelid(stmt->relation, NoLock, true);
	return OidIsValid(get_relname_relid(stmt->idxname, get_rel_namespace(relid)));
}

/*
 * Log level of a utility command, as GetCommandLogLevel() computes it, but
 * without throwing: for EXPLAIN that function parses the ANALYZE option
 * with defGetBoolean().  Only EXPLAIN ANALYZE of a DDL statement (CREATE
 * TABLE AS) is DDL, as there.
 */
static LogStmtLevel
pga_command_log_level(Node *parsetree)
{
	if (IsA(parsetree, ExplainStmt))
	{
		ExplainStmt *stmt = (ExplainStmt *) parsetree;

		if (!pga_option_enabled(stmt->options, "analyze"))
			return LOGSTMT_ALL;
		return pga_command_log_level(stmt->query);
	}
	return GetCommandLogLevel(parsetree);
}

/*
 * Does a name contain an emoji?  Only the common emoji blocks are checked:
 * Miscellaneous Symbols and Dingbats (U+2600..U+27BF) and everything from
 * Mahjong Tiles to Symbols and Pictographs Extended-A (U+1F000..U+1FAFF).
 */
static bool
pga_has_emoji(const char *name)
{
	const unsigned char *p = (const unsigned char *) name;

	if (name == NULL || GetDatabaseEncoding() != PG_UTF8)
		return false;

	while (*p)
	{
		int			len = pg_utf_mblen(p);
		pg_wchar	cp;

		if (len > 1 && pg_utf8_islegal(p, len))
		{
			cp = utf8_to_unicode(p);
			if ((cp >= 0x2600 && cp <= 0x27BF) || (cp >= 0x1F000 && cp <= 0x1FAFF))
				return true;
		}
		/* never step over the terminating zero */
		for (int i = 0; i < len && *p; i++)
			p++;
	}
	return false;
}

/*
 * Was a part of the (possibly qualified) name that starts at "location" in
 * the source text longer than NAMEDATALEN - 1 bytes?  The parser silently
 * truncates such identifiers (with a NOTICE that never reaches the log, so
 * emit_log_hook does not see it), and only the source text still has the
 * full name.  The text is only inspected, never stored.
 */
static bool
pga_name_truncated(const char *src, int location)
{
	const char *p;

	if (src == NULL || location < 0 || (size_t) location >= strlen(src))
		return false;

	p = src + location;
	for (;;)
	{
		int			len = 0;

		if (*p == '"')
		{
			/* quoted identifier, "" stands for one double quote */
			for (p++; *p; p++)
			{
				if (*p == '"')
				{
					if (p[1] != '"')
						break;
					p++;
				}
				len++;
			}
			if (*p != '"')
				return false;	/* unterminated: not our business */
			p++;
		}
		else
		{
			while (*p && (isalnum((unsigned char) *p) || *p == '_' || *p == '$' ||
						  IS_HIGHBIT_SET(*p)))
			{
				p++;
				len++;
			}
		}

		if (len >= NAMEDATALEN)
			return true;

		while (isspace((unsigned char) *p))
			p++;
		if (*p != '.')
			return false;
		p++;
		while (isspace((unsigned char) *p))
			p++;
	}
}

/* Count a table name with an emoji, or one that got truncated. */
static void
pga_check_table_name(RangeVar *rv, const char *queryString,
					 PgaUtilityEvents *ev)
{
	if (rv == NULL)
		return;
	if (pga_has_emoji(rv->relname))
		pga_add_event(ev, PGA_C_EMOJI_NAME, 1);
	if (pga_name_truncated(queryString, rv->location))
		pga_add_event(ev, PGA_C_LONG_NAME, 1);
}

/* ALTER SYSTEM SET pg_achievements.enabled = off (or false, 0, ...) */
static bool
pga_is_disable_attempt(AlterSystemStmt *stmt)
{
	VariableSetStmt *set = stmt->setstmt;
	A_Const    *con;
	bool		value;

	if (set == NULL || set->kind != VAR_SET_VALUE || set->name == NULL ||
		pg_strcasecmp(set->name, "pg_achievements.enabled") != 0 ||
		list_length(set->args) != 1 || !IsA(linitial(set->args), A_Const))
		return false;

	con = (A_Const *) linitial(set->args);
#if PG_VERSION_NUM >= 150000
	if (con->isnull)
		return false;
#else
	if (IsA(&con->val, Null))
		return false;
#endif
	if (IsA(&con->val, String))
		return parse_bool(strVal(&con->val), &value) && !value;
	if (IsA(&con->val, Integer))
		return intVal(&con->val) == 0;
	return false;
}

/*
 * Decide, before execution, which counters a utility command bumps.  It
 * must run before the command: IF EXISTS checks need the catalog state
 * before the DROP, and the parse tree may be gone afterwards.
 *
 * The parse tree has not been validated yet, so nothing here may throw on
 * bad input (see pga_option_enabled): an error would disable tracking for
 * the session, although only the command of the user is wrong.
 */
void
pga_classify_utility(Node *parsetree, const char *queryString,
					 PgaUtilityEvents *ev)
{
	switch (nodeTag(parsetree))
	{
		case T_ExplainStmt:
			pga_add_event(ev, PGA_C_EXPLAIN_ANY, 1);
			if (pga_option_enabled(((ExplainStmt *) parsetree)->options, "analyze"))
				pga_add_event(ev, PGA_C_EXPLAIN_ANALYZE, 1);
			break;

		case T_CreateStmt:
			{
				CreateStmt *stmt = (CreateStmt *) parsetree;

				/* CREATE TABLE IF NOT EXISTS of an existing table: nothing new */
				if (stmt->if_not_exists && pga_relation_exists(stmt->relation))
					break;
				pga_add_event(ev, PGA_C_CREATE_TABLE, 1);
				if (stmt->partspec != NULL || stmt->partbound != NULL)
					pga_add_event(ev, PGA_C_PARTITION_CREATE, 1);
				pga_check_table_name(stmt->relation, queryString, ev);
			}
			break;

		case T_CreateTableAsStmt:
			{
				CreateTableAsStmt *stmt = (CreateTableAsStmt *) parsetree;

				if (stmt->objtype == OBJECT_TABLE &&
					!(stmt->if_not_exists && pga_relation_exists(stmt->into->rel)))
				{
					pga_add_event(ev, PGA_C_CREATE_TABLE, 1);
					pga_check_table_name(stmt->into->rel, queryString, ev);
				}
			}
			break;

		case T_IndexStmt:
			{
				IndexStmt  *stmt = (IndexStmt *) parsetree;

				/* CREATE INDEX IF NOT EXISTS of an existing index */
				if (stmt->if_not_exists && pga_index_exists(stmt))
					break;
				pga_add_event(ev, PGA_C_CREATE_INDEX, 1);
				if (stmt->concurrent)
					pga_add_event(ev, PGA_C_CREATE_INDEX_CONCURRENTLY, 1);
			}
			break;

		case T_CreateFunctionStmt:
			pga_add_event(ev, PGA_C_CREATE_FUNCTION, 1);
			break;

		case T_CreateTrigStmt:
			pga_add_event(ev, PGA_C_CREATE_TRIGGER, 1);
			break;

		case T_CreateExtensionStmt:
			{
				CreateExtensionStmt *stmt = (CreateExtensionStmt *) parsetree;

				if (!OidIsValid(get_extension_oid(stmt->extname, true)))
					pga_add_event(ev, PGA_C_CREATE_EXTENSION, 1);
			}
			break;

		case T_DropStmt:
			{
				DropStmt   *stmt = (DropStmt *) parsetree;

				if (stmt->removeType == OBJECT_TABLE)
				{
					ListCell   *lc;
					int			n = 0;

					/* with IF EXISTS, count only the tables that exist */
					foreach(lc, stmt->objects)
					{
						RangeVar   *rv = pga_rangevar_from_names((List *) lfirst(lc));

						if (pga_relation_exists(rv))
							n++;
					}
					pga_add_event(ev, PGA_C_DROP_TABLE, n);
				}
			}
			break;

		case T_DropdbStmt:
			if (OidIsValid(get_database_oid(((DropdbStmt *) parsetree)->dbname, true)))
				pga_add_event(ev, PGA_C_DROP_DATABASE, 1);
			break;

		case T_TruncateStmt:
			pga_add_event(ev, PGA_C_TRUNCATE, 1);
			break;

		case T_VacuumStmt:
			{
				VacuumStmt *stmt = (VacuumStmt *) parsetree;

				if (stmt->is_vacuumcmd && pga_option_enabled(stmt->options, "full"))
					pga_add_event(ev, PGA_C_VACUUM_FULL, 1);
			}
			break;

		case T_TransactionStmt:
			{
				TransactionStmt *stmt = (TransactionStmt *) parsetree;

				/* a ROLLBACK outside of a transaction block only warns */
				if (stmt->kind == TRANS_STMT_ROLLBACK && IsTransactionBlock())
					pga_add_event(ev, PGA_C_ROLLBACK, 1);
				else if (stmt->kind == TRANS_STMT_ROLLBACK_TO)
					pga_add_event(ev, PGA_C_ROLLBACK_TO_SAVEPOINT, 1);
			}
			break;

		case T_CommentStmt:
			pga_add_event(ev, PGA_C_COMMENT_ON, 1);
			break;

		case T_RefreshMatViewStmt:
			if (((RefreshMatViewStmt *) parsetree)->concurrent)
				pga_add_event(ev, PGA_C_REFRESH_MATVIEW_CONCURRENTLY, 1);
			break;

		case T_CreatePolicyStmt:
			pga_add_event(ev, PGA_C_CREATE_POLICY, 1);
			break;

		case T_ListenStmt:
		case T_NotifyStmt:
			pga_add_event(ev, PGA_C_LISTEN_NOTIFY, 1);
			break;

		case T_LockStmt:
			if (((LockStmt *) parsetree)->mode == AccessExclusiveLock)
				pga_add_event(ev, PGA_C_LOCK_EXCLUSIVE, 1);
			break;

		case T_AlterSystemStmt:
			if (pga_is_disable_attempt((AlterSystemStmt *) parsetree))
				pga_add_event(ev, PGA_C_DISABLE_ATTEMPT, 1);
			break;

		default:
			break;
	}

	if (pga_command_log_level(parsetree) == LOGSTMT_DDL && pga_is_friday_evening())
		pga_add_event(ev, PGA_C_DDL_FRIDAY_EVENING, 1);
}
