#ifndef SB_PINGSTATUS_H
#define SB_PINGSTATUS_H

#include "sb_route_worker.h"

#define SB_PINGSTATUS_MAX_AGE 60

typedef enum {
	SB_PINGSTATUS_SKIPPED, SB_PINGSTATUS_SUCCESS, SB_PINGSTATUS_TIMEOUT, SB_PINGSTATUS_ERROR
} sb_pingstatus_outcome_t;

typedef struct {
	sb_pingstatus_outcome_t outcome;
	double received_at;
	uint64_t unix_time;
	qbool carried;
} sb_pingstatus_result_t;

double SB_PingstatusNow(void);

// A negative RTT means the proxy has no measurement yet.
typedef void (*sb_pingstatus_record_t)(void *context, size_t from, const netadr_t *to, int rtt);

// Requests only confirmed proxies, with bounded TCP and legacy UDP waits.
// Optional results are indexed like targets, not the one-based graph nodes.
qbool SB_PingstatusCollect(const sb_route_target_t *targets, size_t count, double query_interval,
                           qbool (*cancelled)(void *), sb_pingstatus_record_t record, void *context,
                           sb_pingstatus_result_t *results);

#endif
