/*-------------------------------------------------------------------------
 *
 * hooks.h
 *		Shared by the files that detect events: hooks.c, features.c and
 *		utility.c.
 *
 *-------------------------------------------------------------------------
 */
#ifndef PGA_HOOKS_H
#define PGA_HOOKS_H

#include "nodes/parsenodes.h"
#include "parser/parse_node.h"

/* structural features of an analyzed query, counted each time it succeeds */
#define PF_CTE			0x0001
#define PF_RECURSIVE	0x0002
#define PF_WINDOW		0x0004
#define PF_LATERAL		0x0008
#define PF_SELECT		0x0020
#define PF_UPSERT		0x0040
#define PF_RETURNING	0x0080
#define PF_MERGE		0x0100
#define PF_SKIP_LOCKED	0x0200
#define PF_GROUPING		0x0400

typedef struct PgaFeatures
{
	uint32		flags;			/* PF_* */
	int			joins;
	int			jsonb_ops;
	int			terminate;
	int			notify;			/* pg_notify() calls */
} PgaFeatures;

/* What a utility statement counts once it has succeeded. */
typedef struct PgaUtilityEvents
{
	int			n;
	PgaCounter	counters[8];
	int64		amounts[8];
} PgaUtilityEvents;

/* features.c */
extern void pga_inspect_query(ParseState *pstate, Query *query,
							  PgaFeatures *features);
extern const PgaFeatures *pga_lookup_features(uint64 query_id);

/* utility.c */
extern void pga_classify_utility(Node *parsetree, const char *queryString,
								 PgaUtilityEvents *ev);

/* hooks.c */
extern bool pga_is_friday_evening(void);

#endif							/* PGA_HOOKS_H */
