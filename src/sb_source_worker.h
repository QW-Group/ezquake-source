#ifndef SB_SOURCE_WORKER_H
#define SB_SOURCE_WORKER_H

#include "sb_backend.h"
#include "sb_list.h"
#include "sb_source_master.h"

typedef struct sb_load_request_s {
	struct sb_load_request_s *next;
	// Zero identifies sb_refresh <file>. SB_UNBOUND_SOURCE_ID identifies addserver.
	sb_source_id_t source_id;
	uint64_t revision;
	qbool ok, notify, allow_cache, cached;
	qbool cache_only;      // Do not fetch the source over the network.
	qbool passive_restore; // Restore membership without probing game servers.
	time_t completed_at;
	sb_source_kind_t kind;
	sb_master_settings_t master_settings;
	sb_list_input_t list;
	sb_list_input_t previous_names;
	char location[];
} sb_load_request_t;

qbool SB_LoadInit(qbool master_cache);
void SB_LoadSetMasterCache(qbool enabled);
void SB_LoadShutdown(void);
// Replaces catalog and standalone file requests, preserving an explicit addserver.
void SB_LoadReplace(sb_load_request_t *requests);
// Replaces one source's load. A NULL request cancels that source's load.
void SB_LoadUpdate(sb_source_id_t id, sb_load_request_t *request);
// Transfers ownership of the completed requests.
sb_load_request_t *SB_LoadTake(void);
void SB_LoadFree(sb_load_request_t *requests);

#endif
