#include "quakedef.h"
#include "sb_list_dns.h"
#include "sb_source_file.h"
#include "sb_source_http.h"
#include "sb_source_master.h"
#include "sb_source_worker.h"
#include <SDL3/SDL.h>

static struct {
	SDL_Mutex *exchange;
	SDL_Condition *wake;
	SDL_Thread *worker;
	sb_load_request_t *active;
	sb_load_request_t *pending;
	sb_load_request_t *completed;
	qbool active_cancelled;
	qbool stopping;
	qbool master_cache;
	char cache_dir[MAX_OSPATH];
} sb_load;

void SB_LoadFree(sb_load_request_t *requests)
{
	while (requests) {
		sb_load_request_t *next = requests->next;

		SB_ListFree(&requests->list);
		SB_ListFree(&requests->previous_names);
		free(requests);
		requests = next;
	}
}

static qbool SB_LoadCancelled(void *unused)
{
	qbool cancelled;

	SDL_LockMutex(sb_load.exchange);
	cancelled = sb_load.stopping || sb_load.active_cancelled;
	SDL_UnlockMutex(sb_load.exchange);
	return cancelled;
}

static qbool SB_LoadFetch(sb_load_request_t *request)
{
	if (request->kind == SB_SOURCE_MASTER)
		return SB_MasterFetch(request->location, &request->list, &request->master_settings, SB_LoadCancelled, NULL);
	if (request->kind == SB_SOURCE_HTTP && !SB_HTTPFetch(request->location, &request->list, SB_LoadCancelled, NULL))
		return false;
	if (!SB_ResolveListNames(&request->list, SB_LoadCancelled, NULL))
		return false;
	if (request->kind != SB_SOURCE_HTTP)
		return true;

	// An empty HTTP list must not replace the last usable list or its cache.
	return SB_ListCollect(&request->list, &request->previous_names) && request->list.numeric.count > 0;
}

static qbool SB_LoadCachePath(sb_load_request_t *request, char *path, size_t capacity)
{
	unsigned char digest[16];
	char key[sizeof(digest) * 2 + 1];
	size_t i;

	if (request->kind == SB_SOURCE_FILE || !sb_load.cache_dir[0])
		return false;
	Com_BlockFullChecksum(request->location, (int)strlen(request->location), digest);
	for (i = 0; i < sizeof(digest); ++i)
		snprintf(key + 2 * i, 3, "%02x", (unsigned int)digest[i]);
	return FS_FormatOSPath(path, capacity, "%s/%s-%s", sb_load.cache_dir,
	                       request->kind == SB_SOURCE_HTTP ? "http" : "master", key);
}

static qbool SB_LoadCacheable(const sb_load_request_t *request)
{
	size_t i;

	// A temporary resolver failure must not overwrite previously saved addresses.
	for (i = 0; i < request->list.name_count; ++i) {
		const sb_server_name_t *name = &request->list.names[i];

		if (name->retryable && name->address.type == NA_INVALID)
			return false;
	}
	return true;
}

static qbool SB_LoadReadCache(sb_load_request_t *request, const char *path)
{
	sb_list_input_t cached = { 0 };

	if (!SB_SourceCacheRead(path, request->location, &cached, &request->completed_at))
		return false;
	SB_ListFree(&request->list);
	request->list = cached;
	return true;
}

static qbool SB_LoadMayStageCache(sb_source_kind_t kind)
{
	qbool allowed;

	SDL_LockMutex(sb_load.exchange);
	allowed = !sb_load.stopping && !sb_load.active_cancelled && (kind != SB_SOURCE_MASTER || sb_load.master_cache);
	SDL_UnlockMutex(sb_load.exchange);
	return allowed;
}

static qbool SB_LoadResult(sb_load_request_t *request, char *cache, size_t cache_size,
                            char *temporary, size_t temporary_size)
{
	qbool complete;

	if (request->cache_only) {
		request->ok = SB_LoadCachePath(request, cache, cache_size) && SB_LoadReadCache(request, cache);
		return false;
	}

	request->ok = SB_LoadFetch(request);
	complete = request->ok && (request->kind != SB_SOURCE_HTTP || SB_LoadCacheable(request));
	// If we already have a list, keep it until a refresh has resolved its names.
	if (!complete && !request->allow_cache)
		request->ok = false;
	if (request->ok)
		request->completed_at = time(NULL);
	SB_ListFree(&request->previous_names);
	if (!SB_LoadCachePath(request, cache, cache_size))
		return false;
	if (complete)
		return SB_LoadMayStageCache(request->kind) &&
		       SB_SourceCacheStage(cache, request->location, &request->list.numeric, request->completed_at,
		                           temporary, temporary_size);
	if (request->allow_cache && !SB_LoadCancelled(NULL))
		request->cached = SB_LoadReadCache(request, cache);
	return false;
}

static qbool SB_LoadHasCompletionToNotify(void)
{
	const sb_load_request_t *request;
	qbool pending;

	SDL_LockMutex(sb_load.exchange);
	for (request = sb_load.completed; request && !request->notify; request = request->next) {
	}
	pending = !sb_load.stopping && request != NULL;
	SDL_UnlockMutex(sb_load.exchange);
	return pending;
}

static int SB_LoadWorker(void *unused)
{
	for (;;) {
		sb_load_request_t *request;
		char cache[MAX_OSPATH], temporary[MAX_OSPATH + 32];
		qbool notify = false, staged, commit = false;

		SDL_LockMutex(sb_load.exchange);
		while (!sb_load.stopping && !sb_load.pending)
			SDL_WaitCondition(sb_load.wake, sb_load.exchange);
		if (sb_load.stopping) {
			SDL_UnlockMutex(sb_load.exchange);
			return 0;
		}
		request = sb_load.pending;
		sb_load.pending = request->next;
		sb_load.active = request;
		sb_load.active_cancelled = false;
		request->next = NULL;
		SDL_UnlockMutex(sb_load.exchange);

		staged = SB_LoadResult(request, cache, sizeof(cache), temporary, sizeof(temporary));
		SDL_LockMutex(sb_load.exchange);
		sb_load.active = NULL;
		if (!sb_load.stopping && !sb_load.active_cancelled) {
			commit = staged && (request->kind != SB_SOURCE_MASTER || sb_load.master_cache);
			request->next = sb_load.completed;
			sb_load.completed = request;
			notify = request->notify;
			request = NULL;
		}
		SDL_UnlockMutex(sb_load.exchange);
		// Once published, the single worker can commit in order without holding the exchange.
		if (commit)
			SB_ReplaceFile(temporary, cache);
		if (staged)
			Sys_remove(temporary);
		// If SDL's queue is full, retry from the worker until there is room or this work is cancelled.
		while (notify && SB_LoadHasCompletionToNotify() && !SB_BackendSignalCompletion())
			SDL_Delay(10);
		SB_LoadFree(request);
	}
}

qbool SB_LoadInit(qbool master_cache)
{
	char path[MAX_OSPATH];

	if (sb_load.worker)
		return true;

	sb_load.master_cache = master_cache;
	if (!FS_FormatOSPath(path, sizeof(path), "%s/ezquake/sb/source-cache", com_basedir) ||
	    !Sys_AbsolutePath(path, sb_load.cache_dir, sizeof(sb_load.cache_dir)))
		sb_load.cache_dir[0] = 0;
	sb_load.exchange = SDL_CreateMutex();
	sb_load.wake = SDL_CreateCondition();
	if (sb_load.exchange && sb_load.wake)
		sb_load.worker = SDL_CreateThread(SB_LoadWorker, "server browser sources", NULL);
	if (!sb_load.worker)
		SB_LoadShutdown();
	return sb_load.worker != NULL;
}

void SB_LoadSetMasterCache(qbool enabled)
{
	if (!sb_load.worker)
		return;
	SDL_LockMutex(sb_load.exchange);
	sb_load.master_cache = enabled;
	SDL_UnlockMutex(sb_load.exchange);
}

void SB_LoadShutdown(void)
{
	if (sb_load.worker) {
		SDL_LockMutex(sb_load.exchange);
		sb_load.stopping = true;
		SDL_SignalCondition(sb_load.wake);
		SDL_UnlockMutex(sb_load.exchange);
		SDL_WaitThread(sb_load.worker, NULL);
	}
	SB_LoadFree(sb_load.pending);
	SB_LoadFree(sb_load.completed);
	if (sb_load.wake)
		SDL_DestroyCondition(sb_load.wake);
	if (sb_load.exchange)
		SDL_DestroyMutex(sb_load.exchange);
	memset(&sb_load, 0, sizeof(sb_load));
}

static sb_load_request_t *SB_RemoveLoad(sb_load_request_t **slot, sb_source_id_t id)
{
	while (*slot) {
		sb_load_request_t *request = *slot;

		if (request->source_id == id) {
			*slot = request->next;
			request->next = NULL;
			return request;
		}
		slot = &request->next;
	}
	return NULL;
}

void SB_LoadReplace(sb_load_request_t *requests)
{
	sb_load_request_t *old_pending, *old_completed, *manual;

	if (!sb_load.worker) {
		SB_LoadFree(requests);
		return;
	}
	SDL_LockMutex(sb_load.exchange);
	// Catalog refreshes and standalone files do not replace the addserver request.
	manual = SB_RemoveLoad(&sb_load.pending, SB_UNBOUND_SOURCE_ID);
	old_pending = sb_load.pending;
	sb_load.pending = manual ? manual : requests;
	if (manual)
		manual->next = requests;
	manual = SB_RemoveLoad(&sb_load.completed, SB_UNBOUND_SOURCE_ID);
	old_completed = sb_load.completed;
	sb_load.completed = manual;
	if (!sb_load.active || sb_load.active->source_id != SB_UNBOUND_SOURCE_ID)
		sb_load.active_cancelled = true;
	SDL_SignalCondition(sb_load.wake);
	SDL_UnlockMutex(sb_load.exchange);
	SB_LoadFree(old_pending);
	SB_LoadFree(old_completed);
}

void SB_LoadUpdate(sb_source_id_t id, sb_load_request_t *request)
{
	sb_load_request_t *old_pending, *old_completed;

	if (!sb_load.worker) {
		SB_LoadFree(request);
		return;
	}
	SDL_LockMutex(sb_load.exchange);
	old_pending = SB_RemoveLoad(&sb_load.pending, id);
	old_completed = SB_RemoveLoad(&sb_load.completed, id);
	if (sb_load.active && sb_load.active->source_id == id)
		sb_load.active_cancelled = true;
	if (request) {
		request->next = sb_load.pending;
		sb_load.pending = request;
		SDL_SignalCondition(sb_load.wake);
	}
	SDL_UnlockMutex(sb_load.exchange);
	SB_LoadFree(old_pending);
	SB_LoadFree(old_completed);
}

sb_load_request_t *SB_LoadTake(void)
{
	sb_load_request_t *completed;

	SDL_LockMutex(sb_load.exchange);
	completed = sb_load.completed;
	sb_load.completed = NULL;
	SDL_UnlockMutex(sb_load.exchange);
	return completed;
}
