#ifndef SB_BACKEND_H
#define SB_BACKEND_H

#include "q_shared.h"
#include <time.h>
#include "cvar.h"
#include "sb_udp.h"
#include "sb_routes.h"

#define SB_SOURCE_NAME 64
typedef uint64_t sb_source_id_t;
#define SB_UNBOUND_SOURCE_ID UINT64_MAX

extern cvar_t sb_findroutes;
extern cvar_t sb_pings, sb_pingtimeout, sb_pingspersec;
extern cvar_t sb_inforetries, sb_infotimeout, sb_infospersec;
extern cvar_t sb_masterretries, sb_mastertimeout;
unsigned int SB_BackendInfoTimeout(void);

typedef enum {
	SB_NOT_STARTED, // SB_IDLE has restored a selection and refreshes on the next open.
	SB_POLLING,
	SB_COMPLETE,
	SB_CANCELLED,
	SB_READ_ERROR,
	SB_SOURCE_ERROR,
	SB_POLL_ERROR,
	SB_IDLE
} sb_status_t;

typedef struct {
	netadr_t address;
	sb_reply_t reply;
	int rtt;
	qbool status_replied;
	sb_server_info_t info;
	const sb_roster_t *roster;
	char *serverinfo;
	uint64_t status_poll_id;
	double status_completed_at;
} sb_browser_row_t;

// Both timestamps come from the UDP worker, even if the menu reads them later.
static inline qbool SB_RetainStatus(sb_reply_t reply, double completed_at, double received_at)
{
	return reply == SB_TIMED_OUT && completed_at >= received_at && completed_at - received_at <= 60.0;
}

typedef enum {
	SB_SOURCE_READY,
	SB_SOURCE_LOADING,
	SB_SOURCE_FAILED
} sb_source_status_t;

typedef enum {
	SB_SOURCE_FILE,
	SB_SOURCE_HTTP,
	SB_SOURCE_MASTER,
	SB_SOURCE_UNBOUND
} sb_source_kind_t;

typedef struct {
	char name[SB_SOURCE_NAME];
	char location[MAX_OSPATH];
	sb_source_kind_t kind;
	qbool relative_file;
} sb_source_definition_t;

typedef enum {
	SB_MARK_ALL,
	SB_MARK_NONE,
	SB_MARK_INVERT
} sb_source_marks_t;

typedef struct {
	sb_source_id_t id;
	char name[SB_SOURCE_NAME];
	size_t count;
	time_t last_loaded;
	qbool selected;
	qbool editable;
	sb_source_kind_t kind;
	sb_source_status_t status;
} sb_browser_source_t;

typedef enum {
	SB_ADD_IDLE,
	SB_ADD_RESOLVING,
	SB_ADD_READY,
	SB_ADD_FAILED
} sb_add_status_t;

typedef struct {
	uint64_t id;
	uint64_t rows_revision;
	uint64_t ping_revision;
	uint64_t status_revision;
	sb_status_t status;
	double refresh_completed_at;
	size_t count;
	sb_browser_row_t *rows;
	uint64_t source_revision;
	size_t source_count;
	sb_browser_source_t *sources;
	size_t source_pending;
	sb_add_status_t add_status;
	qbool catalog_error;
} sb_browser_view_t;

void SB_BackendRegisterSourceCommands(void);
void SB_BackendResetSourceSelection(void);
void SB_BackendWriteSourceSelection(FILE *file);
qbool SB_BackendInit(void);
void SB_BackendOpen(void);
void SB_BackendShutdown(void);
qbool SB_BackendRefresh(const char *path);
qbool SB_BackendRefreshCommand(const char *argument);
qbool SB_BackendRefreshStatus(void);
void SB_BackendDumpPings(void);
qbool SB_BackendRefreshSources(qbool force);
void SB_BackendSourcesUpdate_f(void);
// Returns false only if the SDL wake should be retried.
qbool SB_BackendSignalCompletion(void);
void SB_BackendCompletionEvent(unsigned int type);
qbool SB_BackendRefreshSource(sb_source_id_t id);
qbool SB_BackendRefreshRowStatus(const netadr_t *address);
// Moves only serverinfo into the list. The card keeps its detailed roster and rules.
void SB_BackendAcceptCardStatus(const netadr_t *address, uint64_t rows_revision, sb_udp_card_result_t *result);
qbool SB_BackendAddServer(const char *text);
void SB_BackendCancelAdd(void);
qbool SB_BackendTakeAddedServer(netadr_t *address, uint64_t *ping_id);
// Updates the direct RTT on the first reply. Returns true once sampling is complete.
qbool SB_BackendPollAddedPing(uint64_t ping_id, const netadr_t *address, int *rtt);
void SB_BackendCancelAddedPing(uint64_t ping_id);
qbool SB_BackendAddSource(const char *name, const char *path, const char *type);
qbool SB_BackendSelectSource(const char *name, qbool toggle);
qbool SB_BackendSelectSourceById(sb_source_id_t id, qbool toggle);
qbool SB_BackendMarkSources(sb_source_marks_t marks);
qbool SB_BackendSourceDefinition(sb_source_id_t id, sb_source_definition_t *definition);
// ID zero adds a source. A null definition deletes the given source.
qbool SB_BackendSaveSource(sb_source_id_t id, const sb_source_definition_t *definition);
qbool SB_BackendEditSource(const char *name, const netadr_t *address, qbool add);
qbool SB_BackendEditSourceById(sb_source_id_t id, const netadr_t *address, qbool add);
qbool SB_BackendSourceContains(sb_source_id_t id, const netadr_t *address);
void SB_BackendCancel(void);
qbool SB_BackendCancelPending(void);
// Apply pending results on the main thread and borrow the current view.
// Later updates and backend commands can change metadata or replace the arrays.
const sb_browser_view_t *SB_BackendUpdateView(void);
// For the open menu: also applies pending source marks, which may start loads and polls.
const sb_browser_view_t *SB_BackendUpdateMenu(void);
qbool SB_BackendRoutesEnabled(void);
qbool SB_BackendRoutePending(void);
uint32_t SB_BackendRoutePing(size_t row);

typedef struct {
	size_t node; // Live node N corresponds to browser row N - 1.
	uint32_t rtt;
	qbool enabled;
} sb_proxy_hop_t;

typedef struct {
	uint64_t id;
	size_t destination, count;
	uint32_t rtt;
	sb_proxy_hop_t hops[];
} sb_proxy_route_t;

// Borrowed until the route table changes. A zero ID marks the startup cache.
const sb_proxy_route_t *SB_BackendProxyRoute(const netadr_t *address);
qbool SB_BackendToggleHop(const netadr_t *address, uint64_t id, size_t hop);
// Returns an empty proxy chain when the selected route is direct.
qbool SB_BackendRoute(const netadr_t *address, char *path, size_t capacity);
qbool SB_BackendPublishedRoute(const netadr_t *address, char *path, size_t capacity, uint32_t *rtt);

#endif
