#include "quakedef.h"
#include "sb_backend.h"
#include "sb_list.h"
#include "sb_list_dns.h"
#include "sb_pingstatus.h"
#include "sb_route_cache.h"
#include "sb_route_worker.h"
#include "sb_source_file.h"
#include <SDL3/SDL.h>

// qwfwd's default listen port for a diagnostic address without a port.
#define SB_QWFWD_PORT 30000

typedef struct {
	size_t from;
	sb_route_edge_t edge;
} sb_route_link_t;

typedef struct {
	const sb_route_job_t *job;
	sb_route_link_t *links;
	size_t count, capacity;
	qbool failed;
} sb_route_builder_t;

// An edited route can use edges outside the shortest-path tree. Share the
// immutable graph with the browser until both readers release it.
typedef struct sb_route_history_s {
	SDL_AtomicInt references;
	uint64_t revision;
	size_t count;
	sb_route_node_t *nodes;
	sb_route_edge_t *edges;
	sb_pingstatus_result_t *measurements;
} sb_route_history_t;

typedef struct {
	netadr_t address;
	int rtt;
} sb_proxy_ping_t;

typedef enum {
	SB_PROXY_QUEUED, SB_PROXY_RUNNING, SB_PROXY_COMPLETE,
	SB_PROXY_BAD_ADDRESS, SB_PROXY_INTERRUPTED, SB_PROXY_FAILED
} sb_proxy_query_state_t;

typedef struct {
	sb_proxy_query_state_t state;
	sb_proxy_ping_t *pings;
	size_t count, capacity;
	qbool allocation_failed, interrupted;
	double query_interval;
	char address[];
} sb_proxy_query_t;

static struct {
	SDL_Mutex *exchange;
	SDL_Condition *wake;
	SDL_Thread *thread;
	uint64_t id;
	qbool stopping, startup_ready;
	sb_route_job_t *pending;
	sb_route_table_t completed;
	sb_proxy_query_t *proxy_query;
	char cache_path[MAX_OSPATH];
} sb_route_worker;

static int SB_CompareTarget(const void *address, const void *target)
{
	return SB_CompareAddresses(address, &((const sb_route_target_t *)target)->address);
}

const sb_route_target_t *SB_RouteFindTarget(const sb_route_job_t *job, const netadr_t *address)
{
	return bsearch(address, job->targets, job->count, sizeof(*job->targets), SB_CompareTarget);
}

static void SB_RouteLink(sb_route_builder_t *builder, size_t from, size_t to, unsigned rtt)
{
	if (builder->failed)
		return;
	if (builder->count == builder->capacity) {
		size_t capacity = builder->capacity ? builder->capacity * 2 : 256;
		sb_route_link_t *links;

		if (capacity < builder->capacity || capacity > SIZE_MAX / sizeof(*links) ||
		    !(links = realloc(builder->links, capacity * sizeof(*links)))) {
			builder->failed = true;
			return;
		}
		builder->links = links;
		builder->capacity = capacity;
	}
	builder->links[builder->count++] = (sb_route_link_t){ from, { to, rtt } };
}

static void SB_RouteRecord(void *context, size_t from, const netadr_t *address, int rtt)
{
	sb_route_builder_t *builder = context;
	const sb_route_job_t *job = builder->job;
	const sb_route_target_t *target = rtt >= 0 ? SB_RouteFindTarget(job, address) : NULL;

	if (target && (size_t)(target - job->targets + 1) != from)
		SB_RouteLink(builder, from, target - job->targets + 1, rtt);
}

static qbool SB_RouteCancelled(uint64_t id)
{
	qbool cancelled;

	SDL_LockMutex(sb_route_worker.exchange);
	cancelled = sb_route_worker.stopping || sb_route_worker.id != id;
	SDL_UnlockMutex(sb_route_worker.exchange);
	return cancelled;
}

static qbool SB_RouteBuildCancelled(void *context)
{
	const sb_route_builder_t *builder = context;

	return SB_RouteCancelled(builder->job->id);
}

static void SB_ProxyQueryFree(sb_proxy_query_t *query)
{
	if (query) {
		free(query->pings);
		free(query);
	}
}

static void SB_ProxyRecord(void *context, size_t from, const netadr_t *address, int rtt)
{
	sb_proxy_query_t *query = context;

	if (query->allocation_failed)
		return;
	if (query->count == query->capacity) {
		// The wire protocol bounds the number of records in a reply.
		size_t capacity = query->capacity ? query->capacity * 2 : 64;
		sb_proxy_ping_t *pings = realloc(query->pings, capacity * sizeof(*pings));

		if (!pings) {
			query->allocation_failed = true;
			return;
		}
		query->pings = pings;
		query->capacity = capacity;
	}
	query->pings[query->count++] = (sb_proxy_ping_t){ *address, rtt };
}

static qbool SB_ProxyQueryCancelled(void *context)
{
	sb_proxy_query_t *query = context;
	qbool cancelled;

	SDL_LockMutex(sb_route_worker.exchange);
	// Route and cache jobs take priority over a diagnostic already in flight.
	query->interrupted |= sb_route_worker.pending != NULL;
	cancelled = sb_route_worker.stopping || query->interrupted;
	SDL_UnlockMutex(sb_route_worker.exchange);
	return cancelled;
}

static void SB_ProxyQueryRun(sb_proxy_query_t *query)
{
	sb_route_target_t target = { .proxy = true };
	sb_proxy_query_state_t state = SB_PROXY_BAD_ADDRESS;

	if (SB_ResolveListEndpoint(query->address, SB_QWFWD_PORT, 5000, &target.address, SB_ProxyQueryCancelled, query)) {
		state = SB_PingstatusCollect(&target, 1, query->query_interval, SB_ProxyQueryCancelled, SB_ProxyRecord, query, NULL)
		        && !query->allocation_failed ? SB_PROXY_COMPLETE : SB_PROXY_FAILED;
	}
	SDL_LockMutex(sb_route_worker.exchange);
	query->state = query->interrupted ? SB_PROXY_INTERRUPTED : state;
	SDL_UnlockMutex(sb_route_worker.exchange);
}

static void SB_RouteHistoryFree(sb_route_history_t *history)
{
	if (!history || !SDL_AtomicDecRef(&history->references))
		return;
	free(history->measurements);
	free(history->nodes);
	free(history->edges);
	free(history);
}

static void SB_RouteCarryMeasurements(sb_route_builder_t *builder, sb_pingstatus_result_t *measurements,
                                      const sb_route_history_t *previous)
{
	const sb_route_job_t *job = builder->job;
	double now = SB_PingstatusNow();
	size_t i, j;

	if (!previous || previous->revision != job->history_revision || previous->count != job->count)
		return;
	// Both ends of every edge are indices into this exact address set.
	for (i = 0; i < job->count; ++i) {
		if (SB_CompareAddresses(&previous->nodes[i + 1].address, &job->targets[i].address))
			return;
	}
	for (i = 0; i < job->count; ++i) {
		const sb_pingstatus_result_t *old = &previous->measurements[i];
		const sb_route_node_t *node = &previous->nodes[i + 1];
		double age = now - old->received_at;

		if (!job->targets[i].proxy || job->targets[i].rtt < 0 ||
		    measurements[i].outcome != SB_PINGSTATUS_TIMEOUT || !node->edge_count ||
		    old->outcome != SB_PINGSTATUS_SUCCESS || old->carried || age < 0 || age > SB_PINGSTATUS_MAX_AGE)
			continue;

		measurements[i] = *old;
		measurements[i].carried = true;
		for (j = 0; j < node->edge_count; ++j) {
			const sb_route_edge_t *edge = &previous->edges[node->first_edge + j];

			SB_RouteLink(builder, i + 1, edge->to, edge->rtt);
		}
	}
}

static sb_route_result_t *SB_RouteFinish(const sb_route_builder_t *builder, sb_route_history_t *candidate,
                                         char *temporary, size_t capacity)
{
	const sb_route_job_t *job = builder->job;
	sb_route_snapshot_t snapshot = { .revision = job->id, .node_count = job->count + 1, .edge_count = builder->count };
	sb_route_node_t *nodes = calloc(snapshot.node_count, sizeof(*nodes));
	sb_route_edge_t *edges = calloc(snapshot.edge_count, sizeof(*edges));
	sb_route_result_t *result = NULL;
	size_t i, offset = 0;

	candidate->revision = job->history_revision;
	candidate->count = job->count;
	candidate->nodes = nodes;
	candidate->edges = edges;
	if (!nodes || (snapshot.edge_count && !edges))
		return NULL;
	for (i = 0; i < snapshot.edge_count; ++i)
		++nodes[builder->links[i].from].edge_count;
	for (i = 0; i < snapshot.node_count; ++i) {
		if (i)
			nodes[i].address = job->targets[i - 1].address;
		nodes[i].first_edge = offset;
		offset += nodes[i].edge_count;
		nodes[i].edge_count = 0;
	}
	for (i = 0; i < snapshot.edge_count; ++i) {
		const sb_route_link_t *link = &builder->links[i];
		sb_route_node_t *node = &nodes[link->from];

		edges[node->first_edge + node->edge_count++] = link->edge;
	}
	snapshot.nodes = nodes;
	snapshot.edges = edges;
	result = SB_RouteCompute(&snapshot);
	if (result && !SB_RouteCancelled(job->id) &&
	    !SB_RouteCacheStage(sb_route_worker.cache_path, &snapshot, candidate->measurements, temporary, capacity))
		temporary[0] = 0;
	return result;
}

uint32_t SB_RouteLegPing(const sb_route_table_t *table, size_t from, size_t to)
{
	const sb_route_history_t *history = table->history;
	const sb_route_node_t *node;
	size_t i;
	uint32_t best = SB_ROUTE_RTT_UNKNOWN;

	if (!history || from > history->count || to > history->count)
		return best;
	node = &history->nodes[from];
	for (i = 0; i < node->edge_count; ++i) {
		const sb_route_edge_t *edge = &history->edges[node->first_edge + i];

		if (edge->to == to && edge->rtt < best)
			best = edge->rtt;
	}
	return best;
}

void SB_RouteTableFree(sb_route_table_t *table)
{
	SB_RouteHistoryFree(table->history);
	free(table->job);
	free(table->result);
	*table = (sb_route_table_t){ 0 };
}

static uint64_t SB_RoutePublish(sb_route_table_t table, const char *temporary)
{
	uint64_t completion = 0;

	SDL_LockMutex(sb_route_worker.exchange);
	// An updated cache request uses the same ID and waits in pending.
	if (!sb_route_worker.stopping && table.id == sb_route_worker.id && (table.id || !sb_route_worker.pending)) {
		sb_route_table_t previous = sb_route_worker.completed;

		// Use the same generation check for the table and the atomic replacement on disk.
		if (temporary)
			SB_ReplaceFile(temporary, sb_route_worker.cache_path);
		if (table.result)
			completion = table.id;
		sb_route_worker.startup_ready = !table.id;
		sb_route_worker.completed = table;
		table = previous;
	}
	SDL_UnlockMutex(sb_route_worker.exchange);
	SB_RouteTableFree(&table);
	return completion;
}

static qbool SB_RouteCompletionUnread(uint64_t id)
{
	qbool unread;

	SDL_LockMutex(sb_route_worker.exchange);
	unread = !sb_route_worker.stopping && sb_route_worker.completed.id == id;
	SDL_UnlockMutex(sb_route_worker.exchange);
	return unread;
}

void SB_RouteWorkerFail(uint64_t id)
{
	SB_RoutePublish((sb_route_table_t){ .id = id }, NULL);
}

static sb_route_table_t SB_RouteLoadCache(const char *filter)
{
	sb_list_input_t ignored = { 0 };
	sb_route_table_t cached = { 0 };

	if (SB_ParseNumericAddressList(filter, &ignored))
		cached = SB_RouteCacheRead(sb_route_worker.cache_path, &ignored.numeric);
	SB_ListFree(&ignored);
	return cached;
}

static int SB_RouteWorker(void *unused)
{
	sb_route_history_t *previous = NULL;
	qbool proxy_notify = false;

	for (;;) {
		sb_route_history_t *candidate;
		sb_route_builder_t builder = { 0 };
		sb_route_table_t table = { 0 };
		sb_proxy_query_t *query = NULL;
		char temporary[MAX_OSPATH + 16] = { 0 };
		uint64_t completion;
		size_t i;

		SDL_LockMutex(sb_route_worker.exchange);
		while (!sb_route_worker.stopping && !sb_route_worker.pending &&
		       (!sb_route_worker.proxy_query || sb_route_worker.proxy_query->state != SB_PROXY_QUEUED)) {
			if (proxy_notify && sb_route_worker.proxy_query) {
				if (!SDL_WaitConditionTimeout(sb_route_worker.wake, sb_route_worker.exchange, 10))
					break;
			} else {
				proxy_notify = false;
				SDL_WaitCondition(sb_route_worker.wake, sb_route_worker.exchange);
			}
		}
		if (sb_route_worker.stopping) {
			SDL_UnlockMutex(sb_route_worker.exchange);
			SB_RouteHistoryFree(previous);
			return 0;
		}
		table.job = sb_route_worker.pending;
		sb_route_worker.pending = NULL;
		if (!table.job && sb_route_worker.proxy_query && sb_route_worker.proxy_query->state == SB_PROXY_QUEUED) {
			query = sb_route_worker.proxy_query;
			query->state = SB_PROXY_RUNNING;
		}
		SDL_UnlockMutex(sb_route_worker.exchange);

		if (query) {
			SB_ProxyQueryRun(query);
			proxy_notify = true;
		}
		if (proxy_notify && SB_BackendSignalCompletion())
			proxy_notify = false;
		if (!table.job)
			continue;
		table.id = table.job->id;
		if (table.job->cache_filter) {
			sb_route_table_t cached = SB_RouteLoadCache(table.job->cache_filter);

			free(table.job);
			SB_RoutePublish(cached, NULL);
			continue;
		}
		builder.job = table.job;
		for (i = 0; i < table.job->count; ++i) {
			if (table.job->targets[i].rtt >= 0)
				SB_RouteLink(&builder, 0, i + 1, table.job->targets[i].rtt);
		}
		candidate = calloc(1, sizeof(*candidate));
		if (candidate) {
			SDL_SetAtomicInt(&candidate->references, 1);
			candidate->measurements = calloc(table.job->count, sizeof(*candidate->measurements));
		}
		if (candidate && candidate->measurements && !builder.failed &&
		    SB_PingstatusCollect(table.job->targets, table.job->count, table.job->query_interval,
		                         SB_RouteBuildCancelled, SB_RouteRecord, &builder, candidate->measurements)) {
			SB_RouteCarryMeasurements(&builder, candidate->measurements, previous);
			if (!builder.failed)
				table.result = SB_RouteFinish(&builder, candidate, temporary, sizeof(temporary));
		}
		free(builder.links);

		if (table.result) {
			SDL_AtomicIncRef(&candidate->references);
			table.history = candidate;
		}
		completion = SB_RoutePublish(table, temporary[0] ? temporary : NULL);
		if (completion) {
			SB_RouteHistoryFree(previous);
			previous = NULL;
			if (candidate->count <= SB_ROUTE_CACHE_MAX_TARGETS && builder.count <= SB_ROUTE_CACHE_MAX_EDGES) {
				previous = candidate;
				candidate = NULL;
			}
		}
		SB_RouteHistoryFree(candidate);
		if (temporary[0])
			Sys_remove(temporary);
		// Retry a full SDL queue while this result still needs delivery.
		while (completion && SB_RouteCompletionUnread(completion) && !SB_BackendSignalCompletion())
			SDL_Delay(10);
	}
}

qbool SB_RouteWorkerInit(void)
{
	char path[MAX_OSPATH];

	if (sb_route_worker.thread)
		return true;
	// CL_Init has already changed to the base directory. Without a home directory
	// the client's own files are in ezquake below it.
	if (!FS_FormatOSPath(path, sizeof(path), "%s/browser_routes.cache", com_homedir[0] ? com_homedir : "ezquake") ||
	    !Sys_AbsolutePath(path, sb_route_worker.cache_path, sizeof(sb_route_worker.cache_path)))
		sb_route_worker.cache_path[0] = 0;
	sb_route_worker.exchange = SDL_CreateMutex();
	sb_route_worker.wake = SDL_CreateCondition();
	if (sb_route_worker.exchange && sb_route_worker.wake)
		sb_route_worker.thread = SDL_CreateThread(SB_RouteWorker, "server browser routes", NULL);
	if (!sb_route_worker.thread)
		SB_RouteWorkerShutdown();
	return sb_route_worker.thread != NULL;
}

void SB_RouteWorkerShutdown(void)
{
	if (sb_route_worker.thread) {
		SDL_LockMutex(sb_route_worker.exchange);
		sb_route_worker.stopping = true;
		SDL_SignalCondition(sb_route_worker.wake);
		SDL_UnlockMutex(sb_route_worker.exchange);
		SDL_WaitThread(sb_route_worker.thread, NULL);
	}
	free(sb_route_worker.pending);
	SB_ProxyQueryFree(sb_route_worker.proxy_query);
	SB_RouteTableFree(&sb_route_worker.completed);
	if (sb_route_worker.wake)
		SDL_DestroyCondition(sb_route_worker.wake);
	if (sb_route_worker.exchange)
		SDL_DestroyMutex(sb_route_worker.exchange);
	memset(&sb_route_worker, 0, sizeof(sb_route_worker));
}

void SB_RouteWorkerQueryProxy(const char *address, double query_interval)
{
	sb_proxy_query_t *query;
	size_t length = strlen(address) + 1;

	if (sb_route_worker.proxy_query) {
		Com_Printf("A proxy pingstatus query is already in progress.\n");
		return;
	}
	if (!SB_RouteWorkerInit() || !(query = calloc(1, sizeof(*query) + length))) {
		Com_Printf("Failed to start proxy pingstatus query\n");
		return;
	}
	memcpy(query->address, address, length);
	query->query_interval = query_interval;
	SDL_LockMutex(sb_route_worker.exchange);
	sb_route_worker.proxy_query = query;
	SDL_SignalCondition(sb_route_worker.wake);
	SDL_UnlockMutex(sb_route_worker.exchange);
}

void SB_RouteWorkerPrintProxyQuery(void)
{
	sb_proxy_query_t *query;
	size_t i;

	if (!sb_route_worker.proxy_query)
		return;
	SDL_LockMutex(sb_route_worker.exchange);
	query = sb_route_worker.proxy_query;
	if (query->state >= SB_PROXY_COMPLETE)
		sb_route_worker.proxy_query = NULL;
	else
		query = NULL;
	SDL_UnlockMutex(sb_route_worker.exchange);
	if (!query)
		return;

	switch (query->state) {
	case SB_PROXY_COMPLETE:
		Com_Printf("List:\n");
		for (i = 0; i < query->count; ++i) {
			const sb_proxy_ping_t *ping = &query->pings[i];

			if (ping->rtt >= 0)
				Com_Printf("%s   %d\n", NET_AdrToString(ping->address), ping->rtt);
			else
				Com_Printf("%s   pending\n", NET_AdrToString(ping->address));
		}
		Com_Printf("End of list.\n");
		break;
	case SB_PROXY_BAD_ADDRESS:
		Com_Printf("Invalid address\n");
		break;
	case SB_PROXY_INTERRUPTED:
		Com_Printf("Proxy pingstatus query interrupted by a route update.\n");
		break;
	default:
		Com_Printf("Proxy pingstatus query failed.\n");
		break;
	}
	SB_ProxyQueryFree(query);
}

static void SB_RouteWorkerReplace(uint64_t id, sb_route_job_t *job, qbool keep_startup_cache)
{
	sb_route_job_t *pending;
	sb_route_table_t completed;

	if (!sb_route_worker.thread) {
		free(job);
		return;
	}
	SDL_LockMutex(sb_route_worker.exchange);
	if (keep_startup_cache && !sb_route_worker.id) {
		SDL_UnlockMutex(sb_route_worker.exchange);
		return;
	}
	sb_route_worker.id = id;
	pending = sb_route_worker.pending;
	completed = sb_route_worker.completed;
	sb_route_worker.pending = job;
	sb_route_worker.completed = (sb_route_table_t){ 0 };
	sb_route_worker.startup_ready = false;
	if (job)
		SDL_SignalCondition(sb_route_worker.wake);
	SDL_UnlockMutex(sb_route_worker.exchange);
	free(pending);
	SB_RouteTableFree(&completed);
}

void SB_RouteWorkerInvalidate(uint64_t id, qbool keep_startup_cache)
{
	SB_RouteWorkerReplace(id, NULL, keep_startup_cache);
}

qbool SB_RouteWorkerLoadCache(const char *ignored_proxies)
{
	size_t length = strlen(ignored_proxies) + 1;
	sb_route_job_t *job = calloc(1, sizeof(*job) + length);
	qbool queued = job != NULL && sb_route_worker.thread != NULL;

	if (job) {
		char *filter = (char *)(job + 1);

		memcpy(filter, ignored_proxies, length);
		job->cache_filter = filter;
	}
	SB_RouteWorkerReplace(job ? 0 : UINT64_MAX, job, false);
	return queued;
}

void SB_RouteWorkerSubmit(sb_route_job_t *job)
{
	SDL_LockMutex(sb_route_worker.exchange);
	if (job->id == sb_route_worker.id) {
		sb_route_worker.pending = job;
		job = NULL;
		SDL_SignalCondition(sb_route_worker.wake);
	}
	SDL_UnlockMutex(sb_route_worker.exchange);
	free(job);
}

sb_route_table_t SB_RouteWorkerTake(void)
{
	sb_route_table_t completed = { 0 };

	if (!sb_route_worker.thread)
		return completed;
	SDL_LockMutex(sb_route_worker.exchange);
	if (sb_route_worker.completed.id) {
		completed = sb_route_worker.completed;
		sb_route_worker.completed = (sb_route_table_t){ 0 };
	}
	SDL_UnlockMutex(sb_route_worker.exchange);
	return completed;
}

qbool SB_RouteWorkerTakeStartup(sb_route_table_t *table)
{
	qbool ready;

	if (!sb_route_worker.thread)
		return false;
	SDL_LockMutex(sb_route_worker.exchange);
	ready = sb_route_worker.startup_ready;
	if (ready) {
		*table = sb_route_worker.completed;
		sb_route_worker.completed = (sb_route_table_t){ 0 };
		sb_route_worker.startup_ready = false;
	}
	SDL_UnlockMutex(sb_route_worker.exchange);
	return ready;
}
