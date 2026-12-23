#ifndef SB_UDP_H
#define SB_UDP_H

#include "q_shared.h"
#include "net.h"

typedef enum {
	SB_WAITING,
	SB_REPLIED,
	SB_TIMED_OUT,
	SB_UNAVAILABLE
} sb_reply_t;

typedef struct {
	char hostname[64];
	char map[32], gamedir[16];
	int players, spectators, maxclients, fraglimit, timelimit; // -1 when unknown
	qbool proxy, qizmo;
} sb_server_info_t;

#define SB_ROSTER_BUDGET (16 * 1024 * 1024)

typedef struct {
	int userid;
	qbool spectator;
	int frags, minutes, ping, top, bottom; // As sent. A spectator's ping is usually negative.
	char name[64];
	char skin[28];
} sb_player_t;

typedef struct {
	size_t count;
	sb_player_t players[];
} sb_roster_t;

static inline size_t SB_RosterSize(const sb_roster_t *roster)
{
	return roster ? sizeof(*roster) + roster->count * sizeof(*roster->players) : 0;
}

typedef enum {
	SB_UDP_PING,
	SB_UDP_STATUS,
	SB_UDP_COMPLETE
} sb_udp_result_kind_t;

typedef struct {
	sb_reply_t reply;
	double completed_at;
	sb_server_info_t info;
	sb_roster_t *roster;
	char *serverinfo;
} sb_udp_status_t;

typedef struct {
	size_t index;
	sb_udp_result_kind_t kind;
	union {
		struct {
			sb_reply_t reply;
			int rtt;
		} ping;
		sb_udp_status_t status;
	} data;
} sb_udp_result_t;

typedef struct {
	const sb_udp_result_t *items;
	size_t count;
} sb_udp_batch_t;

typedef struct {
	size_t player;
	int frags, ping, minutes, top, bottom;
	char team[21];
} sb_card_score_t;

typedef struct {
	size_t count;
	const char *keys[]; // Each NUL-terminated key is followed by its value.
} sb_card_rules_t;

typedef struct {
	sb_reply_t reply;
	int rtt; // ICMP echo or UDP ping when adding a server
	qbool more_pings;
	sb_server_info_t info;
	sb_roster_t *roster;
	sb_card_rules_t *rules;
	char *serverinfo;
	qbool teamplay;
	double completed_at;
} sb_udp_card_result_t;

// Card rosters store the scores after the regular player records in the same allocation.
static inline const sb_card_score_t *SB_CardScores(const sb_udp_card_result_t *result)
{
	return (const sb_card_score_t *)(result->roster->players + result->roster->count);
}

typedef enum {
	SB_UDP_POLL_FULL,
	SB_UDP_POLL_ROUTES,
	SB_UDP_POLL_STATUS
} sb_udp_poll_t;

#define SB_MAX_PING_ATTEMPTS 6
#define SB_MAX_STATUS_ATTEMPTS 10

typedef struct {
	unsigned int ping_attempts, ping_timeout_ms, pings_per_second;
	unsigned int status_attempts, status_timeout_ms, statuses_per_second;
	uint64_t route_history_revision;
	double proxy_query_interval;
} sb_udp_settings_t;

// Start copies the sorted, unique endpoints. Results use indices into that input.
qbool SB_UDPInit(void);
void SB_UDPShutdown(void);
uint64_t SB_UDPStart(const netadr_t *addresses, size_t count, sb_udp_poll_t mode, qbool notify,
                    const char *ignored_proxies, const sb_udp_settings_t *settings);
void SB_UDPCancel(qbool keep_startup_cache);
// Borrow these records until the next start or shutdown. The caller owns their roster and serverinfo buffers.
sb_udp_batch_t SB_UDPRead(uint64_t id);
// Each caller has its own bounded slot. Starting a single request leaves the list poll running.
typedef enum {
	SB_UDP_CARD,
	SB_UDP_ROW,
	SB_UDP_ICMP,
	SB_UDP_ADD_PING,
	SB_UDP_SINGLE_COUNT
} sb_udp_single_t;

uint64_t SB_UDPRequestSingle(sb_udp_single_t target, const netadr_t *address, qbool short_status,
                             unsigned int timeout_ms);
uint64_t SB_UDPRequestAddPing(const netadr_t *address, const sb_udp_settings_t *settings);
void SB_UDPCancelSingle(sb_udp_single_t target);
// Take the result for this ID. The caller owns its buffers.
qbool SB_UDPReadSingle(sb_udp_single_t target, uint64_t id, sb_udp_card_result_t *result);
void SB_UDPFreeSingleResult(sb_udp_card_result_t *result);

#endif
