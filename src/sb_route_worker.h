#ifndef SB_ROUTE_WORKER_H
#define SB_ROUTE_WORKER_H

#include "sb_routes.h"

typedef struct {
	netadr_t address;
	int rtt;
	qbool proxy;
} sb_route_target_t;

typedef struct {
	uint64_t id, history_revision;
	size_t count;
	const char *cache_filter;
	double query_interval;
	sb_route_target_t targets[];
} sb_route_job_t;

typedef struct {
	uint64_t id;
	sb_route_job_t *job;
	sb_route_result_t *result;
	struct sb_route_history_s *history; // Immutable measurements shared with the worker for live routes.
} sb_route_table_t;

qbool SB_RouteWorkerInit(void);
void SB_RouteWorkerShutdown(void);
void SB_RouteWorkerInvalidate(uint64_t id, qbool keep_startup_cache);
qbool SB_RouteWorkerLoadCache(const char *ignored_proxies);
// Takes ownership of the job. The targets must be sorted by address.
void SB_RouteWorkerSubmit(sb_route_job_t *job);
void SB_RouteWorkerFail(uint64_t id);
void SB_RouteWorkerQueryProxy(const char *address, double query_interval);
void SB_RouteWorkerPrintProxyQuery(void);
// Transfers ownership to the browser on the main thread.
sb_route_table_t SB_RouteWorkerTake(void);
qbool SB_RouteWorkerTakeStartup(sb_route_table_t *table);
const sb_route_target_t *SB_RouteFindTarget(const sb_route_job_t *job, const netadr_t *address);
uint32_t SB_RouteLegPing(const sb_route_table_t *table, size_t from, size_t to);
void SB_RouteTableFree(sb_route_table_t *table);

#endif
