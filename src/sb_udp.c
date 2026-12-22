#include "quakedef.h"
#include "sb_list.h"
#include "sb_backend.h"
#include "sb_route_worker.h"
#include "sb_udp.h"
#include "sb_serverinfo.h"
#include <SDL3/SDL.h>
#include <errno.h>
#include <limits.h>

#define SB_ICMP_PACKET_SIZE 16
#define SB_ICMP_TIMEOUT 0.75
#define SB_MAX_WAIT_MS 50
#define SB_RECEIVE_BATCH 64
#define SB_SINGLE_PORTS 16
#define SB_BULK_PORTS_PER_POLL (2 * SB_MAX_PING_ATTEMPTS)
#define SB_BULK_PORT_GROUP SB_UDP_SINGLE_COUNT

static const char sb_ping[] = { '\xff', '\xff', '\xff', '\xff', A2A_PING, '\n' };
static const char sb_status_full[] = "\xff\xff\xff\xff" "status 23\n";
static const char sb_status_short[] = "\xff\xff\xff\xff" "status 1\n";
static const char sb_status_header[] = { '\xff', '\xff', '\xff', '\xff', A2C_PRINT };

typedef enum {
	SB_QUERY_PING,
	SB_QUERY_STATUS,
	SB_QUERY_COUNT
} sb_query_kind_t;

typedef struct sb_probe_s sb_probe_t;

typedef struct {
	double sent;
	sb_probe_t *next;
	unsigned int attempt;
	qbool finished;
} sb_probe_query_t;

typedef struct {
	int minimum;
	unsigned int replies;
} sb_ping_samples_t;

struct sb_probe_s {
	netadr_t address;
	sb_probe_query_t query[SB_QUERY_COUNT];
	unsigned int ping_slot;
	qbool proxy, ignored_proxy;
	sb_ping_samples_t ping;
};

typedef struct {
	uint64_t id;
	size_t count, roster_bytes;
	sb_udp_poll_t mode;
	sb_udp_settings_t settings;
	qbool notify;
	sb_probe_t probes[];
} sb_udp_job_t;

typedef struct sb_socket_s {
	socket_t handle;
	double expires;
	sb_udp_single_t group;
	struct sb_socket_s *next;
} sb_socket_t;

typedef struct {
	sb_probe_t *head, *tail;
	size_t sent, left;
	double next_send, timeout, interval;
	unsigned int attempts;
	qbool prefer_retry;
} sb_bulk_schedule_t;

typedef struct {
	sb_udp_job_t *job;
	sb_bulk_schedule_t schedule[SB_QUERY_COUNT];
	sb_socket_t *sockets[SB_MAX_PING_ATTEMPTS][2];
	qbool tried[SB_MAX_PING_ATTEMPTS][2];
	qbool ports_reserved;
} sb_bulk_poll_t;

typedef struct {
	uint64_t id;
	netadr_t address;
	sb_socket_t *socket;
	double sent, deadline;
	unsigned int ping_attempt;
	sb_ping_samples_t ping;
	sb_udp_settings_t settings;
	qbool short_status;
} sb_single_poll_t;

typedef struct {
	uint64_t id;
	netadr_t address;
	sb_udp_settings_t settings;
	qbool short_status;
} sb_single_query_t;

typedef struct {
	sb_single_query_t query;
	sb_udp_card_result_t result;
} sb_single_request_t;

static struct {
	SDL_Mutex *mutex;
	SDL_Condition *wake;
	SDL_Thread *thread;
	uint64_t id;
	qbool stopping;
	sb_udp_job_t *pending;
	sb_udp_result_t *results;
	uint64_t results_id;
	size_t written;
	size_t read;
	sb_single_request_t single[SB_UDP_SINGLE_COUNT];
} sb_udp;

static double SB_Now(void)
{
	return (double)SDL_GetPerformanceCounter() / SDL_GetPerformanceFrequency();
}

static qbool SB_Current(uint64_t id)
{
	qbool current;
	SDL_LockMutex(sb_udp.mutex);
	current = sb_udp.id == id;
	SDL_UnlockMutex(sb_udp.mutex);
	return current;
}

static int SB_CompareProbes(const void *left, const void *right)
{
	return SB_CompareAddresses(&((const sb_probe_t *)left)->address, &((const sb_probe_t *)right)->address);
}

static sb_socket_t *SB_OpenSocket(int family, sb_udp_single_t group)
{
	sb_socket_t *socket = calloc(1, sizeof(*socket));

	if (socket) {
		socket->group = group;
		socket->handle = UDP_OpenSocketForFamilyEx(family, PORT_ANY, true);
		if (socket->handle == INVALID_SOCKET) {
			free(socket);
			return NULL;
		}
	}
	return socket;
}

static void SB_CloseSocket(sb_socket_t *socket)
{
	closesocket(socket->handle);
	free(socket);
}

static void SB_CloseExpired(sb_socket_t **retired, double now)
{
	sb_socket_t **link = retired;

	while (*link) {
		sb_socket_t *socket = *link;
		if (socket->expires <= now) {
			*link = socket->next;
			SB_CloseSocket(socket);
		} else {
			link = &socket->next;
		}
	}
}

static void SB_RetireSocket(sb_socket_t **retired, sb_socket_t *socket)
{
	if (socket) {
		// Keep the local port bound while replies can still be in flight.
		if (socket->group != SB_UDP_ICMP)
			socket->expires = max(socket->expires, SB_Now()) + 1.0;
		socket->next = *retired;
		*retired = socket;
	}
}

static double SB_PortReady(const sb_socket_t *retired, sb_udp_single_t group, size_t reserve, size_t limit)
{
	double next = HUGE_VAL;
	size_t used = reserve;

	for (; retired; retired = retired->next) {
		if (retired->group == group) {
			++used;
			next = min(next, retired->expires);
		}
	}
	return used > limit ? next : 0;
}

static qbool SB_PollCompletionUnread(uint64_t id)
{
	qbool unread;

	SDL_LockMutex(sb_udp.mutex);
	unread = !sb_udp.stopping && sb_udp.id == id && sb_udp.written != sb_udp.read;
	SDL_UnlockMutex(sb_udp.mutex);
	return unread;
}

static void SB_Publish(const sb_udp_job_t *job, const sb_udp_result_t *result)
{
	qbool accepted;

	SDL_LockMutex(sb_udp.mutex);
	accepted = sb_udp.id == job->id;
	if (accepted)
		sb_udp.results[sb_udp.written++] = *result;
	SDL_UnlockMutex(sb_udp.mutex);
	if (!accepted && result->kind == SB_UDP_STATUS) {
		free(result->data.status.roster);
		free(result->data.status.serverinfo);
	}
}

static void SB_RecordPing(sb_ping_samples_t *ping, double elapsed)
{
	int rtt = (int)(1000.0 * elapsed + 0.5);

	if (!ping->replies || rtt < ping->minimum)
		ping->minimum = rtt;
	++ping->replies;
}

static int SB_PingMinimum(const sb_ping_samples_t *ping)
{
	return ping->replies ? ping->minimum : -1;
}

static void SB_ReportPing(sb_bulk_poll_t *bulk, sb_probe_t *probe, sb_reply_t reply, double elapsed)
{
	sb_bulk_schedule_t *schedule = &bulk->schedule[SB_QUERY_PING];
	sb_probe_query_t *query = &probe->query[SB_QUERY_PING];
	qbool last = query->attempt == schedule->attempts || reply == SB_UNAVAILABLE;

	query->finished = true;
	if (reply == SB_REPLIED)
		SB_RecordPing(&probe->ping, elapsed);
	if (last)
		--schedule->left;
	// Publish the first sample immediately and at most one refinement per address.
	if ((reply == SB_REPLIED && probe->ping.replies == 1) || (last && probe->ping.replies != 1)) {
		const sb_udp_result_t result = {
			.kind = SB_UDP_PING, .index = probe - bulk->job->probes,
			.data.ping = { probe->ping.replies ? SB_REPLIED : reply, SB_PingMinimum(&probe->ping) }
		};
		SB_Publish(bulk->job, &result);
	}
}

static qbool SB_ReadStatusKey(const char *info, const char *key, char *out, size_t size)
{
	size_t key_length = strlen(key);

	while (*info == '\\') {
		const char *name = ++info;
		const char *value = strchr(name, '\\');

		if (!value)
			break;
		++value;
		info = value + strcspn(value, "\\");
		if ((size_t)(value - name - 1) == key_length && !memcmp(name, key, key_length)) {
			size_t length = min((size_t)(info - value), size - 1);
			size_t i;

			for (i = 0; i < length; ++i)
				out[i] = (unsigned char)value[i] < ' ' ? ' ' : value[i];
			out[length] = 0;
			return true;
		}
	}
	return false;
}

static char *SB_StatusInfo(char *packet, int length, size_t capacity, qbool short_status, char **players, char **carriage_return)
{
	char *info = packet + sizeof(sb_status_header);
	char *line_end;

	if (length <= (int)sizeof(sb_status_header) || (size_t)length >= capacity ||
	    memcmp(packet, sb_status_header, sizeof(sb_status_header)) || *info != '\\')
		return NULL;
	packet[length] = 0;
	line_end = strpbrk(info, "\r\n");
	if (line_end) {
		*players = line_end + (*line_end == '\r' && line_end[1] == '\n' ? 2 : 1);
		// Some servers include a roster even for status 1. Its absence is not a zero count.
		if (short_status && !**players)
			*players = NULL;
		if (*line_end == '\r')
			*carriage_return = line_end;
		*line_end = 0;
	}
	return SB_ServerInfoComplete(info) ? info : NULL;
}

static char *SB_CopyStatusInfo(char *info, char *carriage_return)
{
	// Legacy filters see the original bytes up to LF, including a trailing CR.
	if (carriage_return) {
		char *end;

		*carriage_return = '\r';
		end = strchr(carriage_return, '\n');
		if (end)
			*end = 0;
	}
	return SB_ServerInfoCopy(info);
}

static int SB_CompareCardRules(const void *left, const void *right)
{
	const char *a = *(const char *const *)left;
	const char *b = *(const char *const *)right;
	int result = strcasecmp(a, b);

	return result ? result : (a > b) - (a < b);
}

static sb_card_rules_t *SB_ParseCardRules(const char *info)
{
	const char *scan;
	size_t capacity = 0, bytes = strlen(info + 1) + 1;
	sb_card_rules_t *rules;
	char *key, *value;

	for (scan = info; *scan; ++scan)
		capacity += *scan == '\\';
	capacity /= 2;
	if (!capacity)
		return NULL;
	rules = malloc(sizeof(*rules) + capacity * sizeof(*rules->keys) + bytes);
	if (!rules)
		return NULL;
	rules->count = 0;
	key = (char *)(rules->keys + capacity);
	memcpy(key, info + 1, bytes);
	for (; rules->count < capacity; key = value + strlen(value) + 1) {
		char *end;

		value = strchr(key, '\\');
		if (!value)
			break;
		*value++ = 0;
		end = strchr(value, '\\');
		rules->keys[rules->count++] = key;
		if (!end)
			break;
		*end = 0;
	}
	if (rules->count > 1)
		qsort((void *)rules->keys, rules->count, sizeof(*rules->keys), SB_CompareCardRules);
	return rules;
}

static const char *SB_StatusNumber(const char *text, int *number)
{
	char *end;
	long value;

	errno = 0;
	value = strtol(text, &end, 10);
	if (end == text || errno == ERANGE || value < INT_MIN || value > INT_MAX ||
	    (*end && *end != ' ' && *end != '\t' && *end != '\r'))
		return NULL;
	*number = (int)value;
	return end;
}

// The card's scores follow the player records.
SDL_COMPILE_TIME_ASSERT(sb_card_score_alignment, sizeof(sb_player_t) % sizeof(size_t) == 0);

static sb_roster_t *SB_ParseRoster(char *lines, sb_server_info_t *status, size_t budget, qbool card)
{
	sb_roster_t *roster = NULL;
	sb_card_score_t *scores = NULL;
	const char *scan;
	size_t count = 0, index = 0, bytes;
	int players = 0, spectators = 0;

	if (!lines)
		return NULL;
	for (scan = lines; *scan; ++scan)
		count += *scan == '\n';
	if (scan != lines && scan[-1] != '\n')
		return NULL;
	bytes = sizeof(*roster) + count * (sizeof(*roster->players) + (card ? sizeof(*scores) : 0));
	if (bytes <= budget)
		roster = calloc(1, bytes);
	if (roster && card)
		scores = (sb_card_score_t *)(roster->players + count);
	while (*lines) {
		char *end = strchr(lines, '\n');
		const char *field, *name, *name_end, *skin, *skin_end;
		int userid, frags, ping, minutes, top, bottom;

		*end = 0;
		field = SB_StatusNumber(lines, &userid);
		if (field)
			field = SB_StatusNumber(field, &frags);
		if (field)
			field = SB_StatusNumber(field, &minutes);
		if (field)
			field = SB_StatusNumber(field, &ping);
		if (!field)
			goto invalid;
		name = field + strspn(field, " \t");
		if (*name != '"' || !(name_end = strchr(++name, '"')))
			goto invalid;
		field = name_end + 1;
		skin = field + strspn(field, " \t");
		if (*skin != '"' || !(skin_end = strchr(++skin, '"')))
			goto invalid;
		field = SB_StatusNumber(skin_end + 1, &top);
		if (field)
			field = SB_StatusNumber(field, &bottom);
		if (!field)
			goto invalid;
		if (roster) {
			sb_player_t *player = &roster->players[index];
			size_t length = name_end - name;

			if (scores) {
				const char *team = field + strspn(field, " \t");
				const char *team_end = *team == '"' ? strchr(team + 1, '"') : NULL;

				scores[index] = (sb_card_score_t){ index, frags, ping, minutes, top, bottom, { 0 } };
				if (team_end)
					memcpy(scores[index].team, team + 1, min((size_t)(team_end - team - 1), sizeof(scores[index].team) - 1));
			}
			++index;
			player->userid = userid;
			player->spectator = ping <= 0;
			player->frags = frags;
			player->minutes = minutes;
			player->ping = ping;
			player->top = top;
			player->bottom = bottom;
			memcpy(player->skin, skin, min((size_t)(skin_end - skin), sizeof(player->skin) - 1));
			if (player->spectator) {
				if (length >= 3 && !memcmp(name, "\\s\\", 3)) {
					name += 3;
					length -= 3;
				} else if (length > 3 && !memcmp(name_end - 3, "(s)", 3)) {
					length -= 3;
				}
			}
			memcpy(player->name, name, min(length, sizeof(player->name) - 1));
		}
		if (ping > 0)
			++players;
		else
			++spectators;
		lines = end + 1;
	}
	status->players = players;
	status->spectators = spectators;
	if (roster)
		roster->count = count;
	return roster;

invalid:
	free(roster);
	return NULL;
}

static qbool SB_StatusIsProxy(const char *info)
{
	char version[32] = { 0 };

	SB_ReadStatusKey(info, "*version", version, sizeof(version));
	return !strncmp(version, "qwfwd", 5);
}

static int SB_ReadStatusLimit(const char *info, const char *key)
{
	char text[32] = { 0 };
	const char *end;
	int value;

	SB_ReadStatusKey(info, key, text, sizeof(text));
	end = SB_StatusNumber(text, &value);
	return end && !*end && (size_t)(end - text) < sizeof(text) - 1 && value >= 0 ? value : -1;
}

static void SB_ReadServerInfo(const char *info, sb_server_info_t *status)
{
	qbool has_gamedir;

	SB_ReadStatusKey(info, "hostname", status->hostname, sizeof(status->hostname));
	SB_ReadStatusKey(info, "map", status->map, sizeof(status->map));
	has_gamedir = SB_ReadStatusKey(info, "*gamedir", status->gamedir, sizeof(status->gamedir));
	if (!has_gamedir) {
		char progs[16] = { 0 };

		SB_ReadStatusKey(info, "*progs", progs, sizeof(progs));
		status->qizmo = !strcmp(progs, "666");
	}
	if (status->qizmo)
		strlcpy(status->gamedir, "qizmo", sizeof(status->gamedir));
	else if (!status->gamedir[0])
		SB_ReadStatusKey(info, "gamedir", status->gamedir, sizeof(status->gamedir));
	status->maxclients = SB_ReadStatusLimit(info, "maxclients");
	status->fraglimit = SB_ReadStatusLimit(info, "fraglimit");
	status->timelimit = SB_ReadStatusLimit(info, "timelimit");
	status->players = status->spectators = -1;
	status->proxy = SB_StatusIsProxy(info);
}

static void SB_ReportStatus(sb_bulk_poll_t *bulk, sb_probe_t *probe, sb_reply_t reply, char *info, char *players, char *carriage_return)
{
	sb_udp_job_t *job = bulk->job;
	sb_udp_result_t result = {
		.kind = SB_UDP_STATUS,
		.data.status = { .reply = reply, .completed_at = SB_Now() },
		.index = probe - job->probes
	};
	sb_server_info_t *status = &result.data.status.info;

	if (info) {
		SB_ReadServerInfo(info, status);
		result.data.status.roster = SB_ParseRoster(players, status, SB_ROSTER_BUDGET - job->roster_bytes, false);
		// A malformed roster leaves counts unknown. A budget limit still gives valid counts.
		if (players && status->players < 0)
			return;
		job->roster_bytes += SB_RosterSize(result.data.status.roster);
		result.data.status.serverinfo = SB_CopyStatusInfo(info, carriage_return);
		probe->proxy = status->proxy;
	}
	probe->query[SB_QUERY_STATUS].finished = true;
	--bulk->schedule[SB_QUERY_STATUS].left;
	SB_Publish(job, &result);
}

static void SB_ReceiveBulk(sb_bulk_poll_t *bulk, socket_t socket, unsigned int slot)
{
	sb_udp_job_t *job = bulk->job;
	unsigned int i;

	for (i = 0; i < SB_RECEIVE_BATCH; ++i) {
		char packet[5000];
		struct sockaddr_storage peer = { 0 };
		socklen_t length = sizeof(peer);
		sb_probe_t key = { 0 }, *probe;
		sb_probe_query_t *query;
		sb_query_kind_t kind;
		int received = (int)recvfrom(socket, packet, sizeof(packet), 0, (struct sockaddr *)&peer, &length);
		double now;

		if (received < 0)
			return;
		SockadrToNetadr(&peer, &key.address);
		probe = bsearch(&key, job->probes, job->count, sizeof(*probe), SB_CompareProbes);
		if (!probe)
			continue;
		kind = received == 1 && packet[0] == A2A_ACK ? SB_QUERY_PING : SB_QUERY_STATUS;
		if (slot != (kind == SB_QUERY_PING ? probe->ping_slot : 0))
			continue;
		query = &probe->query[kind];
		now = SB_Now();
		if (!query->attempt || query->finished || now >= query->sent + bulk->schedule[kind].timeout)
			continue;
		if (kind == SB_QUERY_PING) {
			SB_ReportPing(bulk, probe, SB_REPLIED, now - query->sent);
		} else {
			// Status retries share the first socket. Accept the first usable
			// reply in this poll, even if an earlier request elicited it.
			qbool short_status = query->attempt > job->settings.status_attempts;
			char *players = NULL, *carriage_return = NULL;
			char *info = SB_StatusInfo(packet, received, sizeof(packet), short_status, &players, &carriage_return);

			if (info && (short_status || players))
				SB_ReportStatus(bulk, probe, SB_REPLIED, info, players, carriage_return);
		}
	}
}

void SB_UDPFreeSingleResult(sb_udp_card_result_t *result)
{
	free(result->roster);
	free(result->rules);
	free(result->serverinfo);
	result->serverinfo = NULL;
	result->roster = NULL;
	result->rules = NULL;
}

static void SB_ReportSingle(sb_udp_single_t target, uint64_t id, sb_udp_card_result_t *result)
{
	qbool accepted;

	if (target == SB_UDP_ROW || target == SB_UDP_CARD)
		result->completed_at = SB_Now();
	SDL_LockMutex(sb_udp.mutex);
	accepted = sb_udp.single[target].query.id == id && !sb_udp.stopping;
	if (accepted)
		sb_udp.single[target].result = *result;
	SDL_UnlockMutex(sb_udp.mutex);
	if (!accepted)
		SB_UDPFreeSingleResult(result);
}

static sb_socket_t *SB_SendSingle(sb_udp_single_t target, const netadr_t *address,
                                 const char *packet, int size, double *sent)
{
	struct sockaddr_storage peer;
	socklen_t length = NetadrToSockadr(address, &peer);
	sb_socket_t *socket = SB_OpenSocket(peer.ss_family, target);

	// Only the queried endpoint can reply on this socket.
	if (socket && connect(socket->handle, (struct sockaddr *)&peer, length) == 0) {
		if (sent)
			*sent = SB_Now();
		if (send(socket->handle, packet, size, 0) == size)
			return socket;
	}
	if (socket)
		SB_CloseSocket(socket);
	return NULL;
}

static sb_socket_t *SB_SendSingleStatus(sb_udp_single_t target, const netadr_t *address, qbool short_status)
{
	const char *packet = short_status ? sb_status_short : sb_status_full;
	int length = short_status ? sizeof(sb_status_short) - 1 : sizeof(sb_status_full) - 1;

	return SB_SendSingle(target, address, packet, length, NULL);
}

static void SB_StartAddPing(sb_single_poll_t *poll, const sb_socket_t *retired)
{
	if (!SB_PortReady(retired, SB_UDP_ADD_PING, 1, SB_SINGLE_PORTS)) {
		poll->socket = SB_SendSingle(SB_UDP_ADD_PING, &poll->address, sb_ping, sizeof(sb_ping), &poll->sent);
	}
	if (!poll->socket) {
		sb_udp_card_result_t result = {
			.reply = poll->ping.replies ? SB_REPLIED : SB_UNAVAILABLE, .rtt = SB_PingMinimum(&poll->ping)
		};
		SB_ReportSingle(SB_UDP_ADD_PING, poll->id, &result);
		return;
	}
	++poll->ping_attempt;
	poll->deadline = poll->sent + poll->settings.ping_timeout_ms / 1000.0;
	poll->socket->expires = poll->deadline;
}

static double SB_PollAddPing(sb_single_poll_t *poll, sb_socket_t **retired, double now)
{
	sb_udp_card_result_t result = { .reply = SB_TIMED_OUT };

	if (now < poll->deadline) {
		unsigned int i;

		for (i = 0; i < SB_RECEIVE_BATCH; ++i) {
			char packet[2];
			int received = (int)recv(poll->socket->handle, packet, sizeof(packet), 0);

			if (received < 0)
				break;
			if (received == 1 && packet[0] == A2A_ACK) {
				now = SB_Now();
				if (now < poll->deadline) {
					result.reply = SB_REPLIED;
					SB_RecordPing(&poll->ping, now - poll->sent);
				}
				break;
			}
		}
		if (result.reply != SB_REPLIED && now < poll->deadline)
			return poll->deadline;
	}
	SB_RetireSocket(retired, poll->socket);
	poll->socket = NULL;
	result.more_pings = poll->ping_attempt < poll->settings.ping_attempts;
	if (!result.more_pings || (result.reply == SB_REPLIED && poll->ping.replies == 1)) {
		if (poll->ping.replies) {
			result.reply = SB_REPLIED;
			result.rtt = SB_PingMinimum(&poll->ping);
		}
		SB_ReportSingle(SB_UDP_ADD_PING, poll->id, &result);
	}
	if (result.more_pings) {
		SB_StartAddPing(poll, *retired);
		return poll->socket ? poll->deadline : HUGE_VAL;
	}
	return HUGE_VAL;
}

static qbool SB_ReceiveSingle(const sb_single_poll_t *poll, qbool detailed, sb_udp_card_result_t *result)
{
	int i;

	for (i = 0; i < SB_RECEIVE_BATCH; ++i) {
		char packet[5000];
		int received = (int)recv(poll->socket->handle, packet, sizeof(packet), 0);
		char *info, *players = NULL, *carriage_return = NULL;
		sb_udp_card_result_t candidate = { 0 };

		if (received < 0)
			return false;
		info = SB_StatusInfo(packet, received, sizeof(packet), poll->short_status, &players, &carriage_return);
		if (!info)
			continue;
		SB_ReadServerInfo(info, &candidate.info);
		if (!candidate.info.hostname[0] && !candidate.info.map[0] && !candidate.info.proxy)
			continue;
		if (!players && !poll->short_status && (detailed || !candidate.info.proxy))
			continue;
		candidate.roster = SB_ParseRoster(players, &candidate.info, SB_ROSTER_BUDGET, detailed);
		if (players && candidate.info.players < 0)
			continue;
		if (detailed) {
			char teamplay[16];

			candidate.teamplay = SB_ReadStatusKey(info, "teamplay", teamplay, sizeof(teamplay)) &&
			                     teamplay[0] && strcmp(teamplay, "0");
			candidate.rules = SB_ParseCardRules(info);
		}
		candidate.serverinfo = SB_CopyStatusInfo(info, carriage_return);
		*result = candidate;
		return true;
	}
	return false;
}

static sb_socket_t *SB_SendEcho(sb_single_poll_t *poll)
{
	unsigned char echo[SB_ICMP_PACKET_SIZE] = { 8 }; // ICMP echo request
	struct sockaddr_storage peer;
	unsigned int sum = 0;
	socklen_t length;
	sb_socket_t *probe;
	size_t i;
#ifdef _WIN32
	unsigned long nonblocking = 1;
#else
	int nonblocking = 1;
#endif

	if (poll->address.type != NA_IP)
		return NULL;
	length = NetadrToSockadr(&poll->address, &peer);
	((struct sockaddr_in *)&peer)->sin_port = 0;
	probe = calloc(1, sizeof(*probe));
	if (!probe)
		return NULL;
	probe->handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
	probe->group = SB_UDP_ICMP;
	if (probe->handle == INVALID_SOCKET) {
		free(probe);
		return NULL;
	}
#ifndef _WIN32
	if (probe->handle >= FD_SETSIZE) {
		SB_CloseSocket(probe);
		return NULL;
	}
#endif

	// Datagram ICMP may replace the identifier. The echoed payload identifies the request.
	echo[6] = poll->id >> 8;
	echo[7] = poll->id;
	memcpy(echo + 8, &poll->id, sizeof(poll->id));
	for (i = 0; i < sizeof(echo); i += 2)
		sum += (echo[i] << 8) | echo[i + 1];
	sum = (sum & 0xffff) + (sum >> 16);
	sum = ~(sum + (sum >> 16));
	echo[2] = sum >> 8;
	echo[3] = sum;

	if (!ioctlsocket(probe->handle, FIONBIO, &nonblocking) &&
	    !connect(probe->handle, (struct sockaddr *)&peer, length)) {
		poll->sent = SB_Now();
		if (send(probe->handle, (const char *)echo, sizeof(echo), 0) == sizeof(echo))
			return probe;
	}
	SB_CloseSocket(probe);
	return NULL;
}

static qbool SB_ReceiveEcho(const sb_single_poll_t *poll)
{
	int i;

	for (i = 0; i < SB_RECEIVE_BATCH; ++i) {
		unsigned char packet[SB_ICMP_PACKET_SIZE + 60];
		int received = (int)recv(poll->socket->handle, (char *)packet, sizeof(packet), 0);
		int offset = 0;

		if (received <= 0)
			return false;
		// BSD-derived sockets may include the IPv4 header.
		if ((packet[0] >> 4) == 4) {
			offset = (packet[0] & 15) * 4;
			if (offset < 20)
				continue;
		}
		if (received >= offset + SB_ICMP_PACKET_SIZE && !packet[offset] && !packet[offset + 1] &&
		    !memcmp(packet + offset + 8, &poll->id, sizeof(poll->id)))
			return true;
	}
	return false;
}

static void SB_StartSingle(sb_udp_single_t target, sb_single_poll_t *poll, const sb_single_query_t *query,
                           const sb_socket_t *retired)
{
	sb_udp_card_result_t unavailable = { .reply = SB_UNAVAILABLE };

	*poll = (sb_single_poll_t){ .id = query->id, .address = query->address, .short_status = query->short_status,
	                           .settings = query->settings };
	if (poll->address.type == NA_INVALID)
		return;
	if (target == SB_UDP_ADD_PING) {
		SB_StartAddPing(poll, retired);
		return;
	}
	if (target == SB_UDP_ICMP)
		poll->socket = SB_SendEcho(poll);
	else if (!SB_PortReady(retired, target, poll->short_status ? 1 : 2, SB_SINGLE_PORTS))
		poll->socket = SB_SendSingleStatus(target, &poll->address, poll->short_status);
	if (poll->socket) {
		poll->deadline = target == SB_UDP_ICMP ? poll->sent + SB_ICMP_TIMEOUT : SB_Now() + poll->settings.status_timeout_ms * 0.0015;
		poll->socket->expires = poll->deadline;
	} else {
		SB_ReportSingle(target, poll->id, &unavailable);
	}
}

static double SB_PollSingle(sb_udp_single_t target, sb_single_poll_t *poll, sb_socket_t **retired, double now)
{
	sb_udp_card_result_t result = { 0 };
	double reply_deadline;

	if (!poll->socket)
		return HUGE_VAL;
	if (target == SB_UDP_ADD_PING)
		return SB_PollAddPing(poll, retired, now);
	reply_deadline = poll->short_status ? poll->deadline : poll->deadline - poll->settings.status_timeout_ms * 0.0005;
	if (target == SB_UDP_ICMP) {
		if (now >= poll->deadline)
			result.reply = SB_TIMED_OUT;
		else if (SB_ReceiveEcho(poll)) {
			result.reply = SB_REPLIED;
			result.rtt = (int)((SB_Now() - poll->sent) * 1000 + 0.5);
		} else {
			return poll->deadline;
		}
	} else if (now < reply_deadline) {
		if (!SB_ReceiveSingle(poll, target == SB_UDP_CARD, &result))
			return reply_deadline;
		result.reply = SB_REPLIED;
	} else if (!poll->short_status && now < poll->deadline) {
		// Keep the full-status port bound until the shared deadline.
		SB_RetireSocket(retired, poll->socket);
		poll->short_status = true;
		poll->socket = SB_SendSingleStatus(target, &poll->address, true);
		if (poll->socket) {
			poll->socket->expires = poll->deadline;
			return poll->deadline;
		}
		result.reply = SB_UNAVAILABLE;
	} else {
		result.reply = SB_TIMED_OUT;
	}
	SB_ReportSingle(target, poll->id, &result);
	SB_RetireSocket(retired, poll->socket);
	poll->socket = NULL;
	return HUGE_VAL;
}

static void SB_WaitForReplies(sb_bulk_poll_t *bulk, const sb_single_poll_t *single, double wait)
{
	typedef struct { sb_socket_t *socket; unsigned int slot; } sb_ready_socket_t;
	sb_ready_socket_t sockets[SB_UDP_SINGLE_COUNT + SB_BULK_PORTS_PER_POLL];
	int micros = (int)(bound(0, wait, SB_MAX_WAIT_MS / 1000.0) * 1000000);
	struct timeval timeout = { 0, micros };
	int nfds = 0;
	size_t i, count = 0, singles;
	unsigned int slot, family;
	fd_set reads;

	for (i = 0; i < SB_UDP_SINGLE_COUNT; ++i) {
		if (single[i].socket)
			sockets[count++] = (sb_ready_socket_t){ .socket = single[i].socket };
	}
	singles = count;
	for (slot = 0; slot < SB_MAX_PING_ATTEMPTS; ++slot) {
		for (family = 0; family < 2; ++family) {
			sb_socket_t *socket = bulk->sockets[slot][family];

			if (socket)
				sockets[count++] = (sb_ready_socket_t){ socket, slot };
		}
	}
	FD_ZERO(&reads);
	for (i = 0; i < count; ++i) {
		FD_SET(sockets[i].socket->handle, &reads);
#ifndef _WIN32
		nfds = max(nfds, sockets[i].socket->handle + 1);
#endif
	}
	if (!count) {
		SDL_Delay((micros + 999) / 1000);
	} else if (select(nfds, &reads, NULL, NULL, &timeout) > 0) {
		// The single requests read their sockets on the next pass.
		for (i = singles; i < count; ++i) {
			sb_ready_socket_t *ready = &sockets[i];

			if (FD_ISSET(ready->socket->handle, &reads))
				SB_ReceiveBulk(bulk, ready->socket->handle, ready->slot);
		}
	}
}

static void SB_StopBulk(sb_bulk_poll_t *bulk, sb_socket_t **retired)
{
	unsigned int slot;

	for (slot = 0; slot < SB_MAX_PING_ATTEMPTS; ++slot) {
		SB_RetireSocket(retired, bulk->sockets[slot][0]);
		SB_RetireSocket(retired, bulk->sockets[slot][1]);
	}
	free(bulk->job);
	memset(bulk, 0, sizeof(*bulk));
}

static void SB_StartBulk(sb_bulk_poll_t *bulk, sb_udp_job_t *job)
{
	const sb_udp_settings_t *settings = &job->settings;
	double now = SB_Now();

	bulk->job = job;
	if (job->mode != SB_UDP_POLL_STATUS) {
		bulk->schedule[SB_QUERY_PING] = (sb_bulk_schedule_t){
			.left = job->count, .next_send = now, .timeout = settings->ping_timeout_ms / 1000.0,
			.interval = 1.0 / settings->pings_per_second, .attempts = settings->ping_attempts
		};
	}
	if (settings->status_attempts) {
		bulk->schedule[SB_QUERY_STATUS] = (sb_bulk_schedule_t){
			.left = job->count, .next_send = now, .timeout = settings->status_timeout_ms / 1000.0,
			.interval = 1.0 / settings->statuses_per_second, .attempts = settings->status_attempts + 1
		};
	}
}

static void SB_SubmitRoutes(const sb_udp_job_t *job)
{
	sb_route_job_t *request;
	size_t i;

	if (job->count > (SIZE_MAX - sizeof(*request)) / sizeof(*request->targets) ||
	    !(request = malloc(sizeof(*request) + job->count * sizeof(*request->targets)))) {
		SB_RouteWorkerFail(job->id);
		return;
	}
	request->id = job->id;
	request->count = job->count;
	request->cache_filter = NULL;
	request->history_revision = job->settings.route_history_revision;
	request->query_interval = job->settings.proxy_query_interval;
	for (i = 0; i < job->count; ++i) {
		const sb_probe_t *probe = &job->probes[i];

		request->targets[i] = (sb_route_target_t){ probe->address, SB_PingMinimum(&probe->ping), probe->proxy && !probe->ignored_proxy };
	}
	SB_RouteWorkerSubmit(request);
}

static sb_probe_t *SB_RemovePending(sb_bulk_schedule_t *schedule, sb_query_kind_t kind)
{
	sb_probe_t *probe = schedule->head;

	schedule->head = probe->query[kind].next;
	if (!schedule->head)
		schedule->tail = NULL;
	probe->query[kind].next = NULL;
	return probe;
}

static void SB_FinishProbe(sb_bulk_poll_t *bulk, sb_probe_t *probe, sb_query_kind_t kind, sb_reply_t reply)
{
	if (kind == SB_QUERY_PING)
		SB_ReportPing(bulk, probe, reply, 0);
	else
		SB_ReportStatus(bulk, probe, reply, NULL, NULL, NULL);
}

static void SB_SendBulk(sb_bulk_poll_t *bulk, sb_probe_t *probe, sb_query_kind_t kind)
{
	sb_bulk_schedule_t *schedule = &bulk->schedule[kind];
	sb_probe_query_t *query = &probe->query[kind];
	qbool short_status = kind == SB_QUERY_STATUS && query->attempt == bulk->job->settings.status_attempts;
	const char *packet = kind == SB_QUERY_PING ? sb_ping : short_status ? sb_status_short : sb_status_full;
	int size = kind == SB_QUERY_PING ? sizeof(sb_ping) : short_status ? sizeof(sb_status_short) - 1 : sizeof(sb_status_full) - 1;
	struct sockaddr_storage peer;
	socklen_t length = NetadrToSockadr(&probe->address, &peer);
	unsigned int family = peer.ss_family == AF_INET6;
	unsigned int slot = 0;
	sb_socket_t **socket;

	// Share a UDP flow for status and successful pings. ACKs are unnumbered:
	// move off a timed-out port so a late reply cannot lower the next RTT.
	// As in the original browser, duplicates after a successful ACK are indistinguishable.
	if (kind == SB_QUERY_PING) {
		if (query->attempt && !query->finished)
			++probe->ping_slot;
		slot = probe->ping_slot;
	}
	socket = &bulk->sockets[slot][family];
	if (!bulk->tried[slot][family]) {
		bulk->tried[slot][family] = true;
		*socket = SB_OpenSocket(peer.ss_family, SB_BULK_PORT_GROUP);
	}
	query->sent = SB_Now();
	if (!*socket || sendto((*socket)->handle, packet, size, 0, (struct sockaddr *)&peer, length) != size) {
		SB_FinishProbe(bulk, probe, kind, SB_UNAVAILABLE);
		return;
	}
	query->finished = false;
	++query->attempt;
	(*socket)->expires = max((*socket)->expires, query->sent + schedule->timeout);
	// Each schedule uses one timeout, so deadlines follow send order.
	if (schedule->tail)
		schedule->tail->query[kind].next = probe;
	else
		schedule->head = probe;
	schedule->tail = probe;
}

static double SB_NextPending(sb_bulk_poll_t *bulk, sb_query_kind_t kind, double now)
{
	sb_bulk_schedule_t *schedule = &bulk->schedule[kind];

	while (schedule->head) {
		sb_probe_t *probe = schedule->head;
		const sb_probe_query_t *query = &probe->query[kind];
		double deadline = query->sent + schedule->timeout;

		// After an ACK there is no outstanding ping to wait for.
		if (kind == SB_QUERY_PING && query->finished && query->attempt < schedule->attempts)
			return 0;
		if (!query->finished) {
			if (now < deadline || query->attempt < schedule->attempts)
				return deadline;
			SB_FinishProbe(bulk, probe, kind, SB_TIMED_OUT);
		}
		SB_RemovePending(schedule, kind);
	}
	return HUGE_VAL;
}

static double SB_PollSchedule(sb_bulk_poll_t *bulk, sb_query_kind_t kind, double now)
{
	sb_bulk_schedule_t *schedule = &bulk->schedule[kind];
	double due;
	qbool primary, retry;

	if (!schedule->left)
		return HUGE_VAL;
	due = SB_NextPending(bulk, kind, now);
	primary = schedule->sent < bulk->job->count;
	retry = due <= now;
	if (now >= schedule->next_send && (primary || retry)) {
		sb_probe_t *probe;

		// Give every address its first measurement before starting another ping round.
		if (retry && (!primary || (kind == SB_QUERY_STATUS && schedule->prefer_retry))) {
			schedule->prefer_retry = false;
			probe = SB_RemovePending(schedule, kind);
		} else {
			schedule->prefer_retry = true;
			probe = &bulk->job->probes[schedule->sent++];
		}
		SB_SendBulk(bulk, probe, kind);
		schedule->next_send = SB_Now() + schedule->interval;
		due = SB_NextPending(bulk, kind, now);
	}
	if (schedule->sent < bulk->job->count || due <= now)
		return schedule->next_send;
	return due;
}

static double SB_PollBulk(sb_bulk_poll_t *bulk, sb_socket_t **retired, double now, uint64_t *completion)
{
	sb_udp_job_t *job = bulk->job;
	double ping, status;

	if (!job)
		return HUGE_VAL;
	// A send admitted before cancellation may still be in flight.
	if (!SB_Current(job->id)) {
		SB_StopBulk(bulk, retired);
		return HUGE_VAL;
	}
	if (!bulk->ports_reserved) {
		size_t reserve = 2 * max(1u, bulk->schedule[SB_QUERY_PING].attempts);
		double available = SB_PortReady(*retired, SB_BULK_PORT_GROUP, reserve, 2 * SB_BULK_PORTS_PER_POLL);

		if (available)
			return available;
		bulk->ports_reserved = true;
	}
	ping = SB_PollSchedule(bulk, SB_QUERY_PING, now);
	status = SB_PollSchedule(bulk, SB_QUERY_STATUS, now);
	if (!bulk->schedule[SB_QUERY_PING].left && !bulk->schedule[SB_QUERY_STATUS].left) {
		const sb_udp_result_t complete = { .kind = SB_UDP_COMPLETE };

		if (job->mode == SB_UDP_POLL_ROUTES)
			SB_SubmitRoutes(job);
		SB_Publish(job, &complete);
		if (job->notify)
			*completion = job->id;
		SB_StopBulk(bulk, retired);
		return HUGE_VAL;
	}
	return min(ping, status);
}

static qbool SB_SingleIdle(const sb_single_poll_t *single)
{
	sb_udp_single_t target;

	for (target = 0; target < SB_UDP_SINGLE_COUNT; ++target) {
		if (single[target].socket || single[target].id != sb_udp.single[target].query.id)
			return false;
	}
	return true;
}

static int SB_UDPWorker(void *unused)
{
	sb_socket_t *retired = NULL;
	sb_bulk_poll_t bulk = { 0 };
	sb_single_poll_t single[SB_UDP_SINGLE_COUNT] = { 0 };
	sb_udp_single_t target;
	uint64_t completion = 0;

	for (;;) {
		sb_udp_job_t *job;
		uint64_t job_id;
		sb_single_query_t queries[SB_UDP_SINGLE_COUNT];
		qbool stopping, active = false;
		double now, wake;

		SB_CloseExpired(&retired, SB_Now());
		SDL_LockMutex(sb_udp.mutex);
		while (!sb_udp.pending && !sb_udp.stopping && !bulk.job && !completion && SB_SingleIdle(single)) {
			if (retired) {
				SDL_WaitConditionTimeout(sb_udp.wake, sb_udp.mutex, SB_MAX_WAIT_MS);
				break;
			}
			SDL_WaitCondition(sb_udp.wake, sb_udp.mutex);
		}
		job = sb_udp.pending;
		sb_udp.pending = NULL;
		job_id = sb_udp.id;
		for (target = 0; target < SB_UDP_SINGLE_COUNT; ++target)
			queries[target] = sb_udp.single[target].query;
		stopping = sb_udp.stopping;
		SDL_UnlockMutex(sb_udp.mutex);

		if (stopping) {
			free(job);
			break;
		}
		if (bulk.job && bulk.job->id != job_id)
			SB_StopBulk(&bulk, &retired);
		if (job)
			SB_StartBulk(&bulk, job);
		now = SB_Now();
		wake = SB_PollBulk(&bulk, &retired, now, &completion);
		for (target = 0; target < SB_UDP_SINGLE_COUNT; ++target) {
			sb_single_poll_t *poll = &single[target];
			double single_wake;

			if (poll->id != queries[target].id) {
				SB_RetireSocket(&retired, poll->socket);
				SB_StartSingle(target, poll, &queries[target], retired);
			}
			single_wake = SB_PollSingle(target, poll, &retired, now);
			wake = min(wake, single_wake);
			active |= poll->socket != NULL;
		}
		if (completion) {
			if (!SB_PollCompletionUnread(completion) || SB_BackendSignalCompletion())
				completion = 0;
			else
				wake = min(wake, now + 0.01);
		}
		if (bulk.job || active || completion)
			SB_WaitForReplies(&bulk, single, wake - SB_Now());
	}
	SB_StopBulk(&bulk, &retired);
	for (target = 0; target < SB_UDP_SINGLE_COUNT; ++target)
		SB_RetireSocket(&retired, single[target].socket);
	SB_CloseExpired(&retired, HUGE_VAL);
	return 0;
}

qbool SB_UDPInit(void)
{
	sb_udp.mutex = SDL_CreateMutex();
	sb_udp.wake = SDL_CreateCondition();
	if (sb_udp.mutex && sb_udp.wake)
		sb_udp.thread = SDL_CreateThread(SB_UDPWorker, "server browser UDP", NULL);
	if (!sb_udp.thread) {
		SB_UDPShutdown();
		return false;
	}
	return true;
}

static void SB_FreeUnread(sb_udp_result_t *results, size_t read, size_t written)
{
	for (; read < written; ++read) {
		if (results[read].kind == SB_UDP_STATUS) {
			free(results[read].data.status.roster);
			free(results[read].data.status.serverinfo);
		}
	}
	free(results);
}

void SB_UDPShutdown(void)
{
	sb_udp_single_t target;

	if (sb_udp.thread) {
		SDL_LockMutex(sb_udp.mutex);
		sb_udp.stopping = true;
		++sb_udp.id;
		SDL_SignalCondition(sb_udp.wake);
		SDL_UnlockMutex(sb_udp.mutex);
		SDL_WaitThread(sb_udp.thread, NULL);
	}
	SB_FreeUnread(sb_udp.results, sb_udp.read, sb_udp.written);
	for (target = 0; target < SB_UDP_SINGLE_COUNT; ++target)
		SB_UDPFreeSingleResult(&sb_udp.single[target].result);
	if (sb_udp.wake)
		SDL_DestroyCondition(sb_udp.wake);
	if (sb_udp.mutex)
		SDL_DestroyMutex(sb_udp.mutex);
	memset(&sb_udp, 0, sizeof(sb_udp));
}

static uint64_t SB_UDPReplace(sb_udp_job_t *job, sb_udp_result_t *results, qbool keep_startup_cache)
{
	sb_udp_job_t *previous_job;
	sb_udp_result_t *previous_results = NULL;
	size_t previous_read = 0, previous_written = 0;
	uint64_t id;

	SDL_LockMutex(sb_udp.mutex);
	previous_job = sb_udp.pending;
	id = ++sb_udp.id;
	if (!job || job->mode != SB_UDP_POLL_STATUS)
		SB_RouteWorkerInvalidate(id, keep_startup_cache);
	if (job) {
		job->id = id;
		previous_results = sb_udp.results;
		previous_read = sb_udp.read;
		previous_written = sb_udp.written;
		sb_udp.results = results;
		sb_udp.results_id = id;
		sb_udp.written = sb_udp.read = 0;
	}
	sb_udp.pending = job;
	SDL_SignalCondition(sb_udp.wake);
	SDL_UnlockMutex(sb_udp.mutex);
	free(previous_job);
	SB_FreeUnread(previous_results, previous_read, previous_written);
	return id;
}

uint64_t SB_UDPStart(const netadr_t *addresses, size_t count, sb_udp_poll_t mode, qbool notify,
                    const char *ignored_proxies, const sb_udp_settings_t *settings)
{
	sb_udp_job_t *job;
	sb_udp_result_t *results;
	sb_list_input_t ignored = { 0 };
	size_t i;
	size_t results_per_address = mode == SB_UDP_POLL_STATUS ? 1 : 1 + min(2u, settings->ping_attempts);

	if (!sb_udp.thread || !count || count > (SIZE_MAX - sizeof(*job)) / sizeof(*job->probes) ||
	    count > (SIZE_MAX / sizeof(*results) - 1) / results_per_address)
		return 0;
	job = calloc(1, sizeof(*job) + count * sizeof(*job->probes));
	results = malloc((results_per_address * count + 1) * sizeof(*results));
	if (!job || !results || !SB_ParseNumericAddressList(ignored_proxies, &ignored)) {
		free(job);
		free(results);
		SB_ListFree(&ignored);
		return 0;
	}
	job->count = count;
	job->mode = mode;
	job->notify = notify;
	job->settings = *settings;
	for (i = 0; i < count; ++i)
		job->probes[i].address = addresses[i];
	if (ignored.numeric.count) {
		for (i = 0; i < count; ++i)
			job->probes[i].ignored_proxy = SB_AddressInList(&ignored.numeric, &addresses[i]);
	}
	SB_ListFree(&ignored);
	return SB_UDPReplace(job, results, !settings->status_attempts);
}

void SB_UDPCancel(qbool keep_startup_cache)
{
	if (sb_udp.thread)
		SB_UDPReplace(NULL, NULL, keep_startup_cache);
}

sb_udp_batch_t SB_UDPRead(uint64_t id)
{
	sb_udp_batch_t batch = { 0 };

	SDL_LockMutex(sb_udp.mutex);
	if (sb_udp.results_id == id && sb_udp.written != sb_udp.read) {
		batch.items = sb_udp.results + sb_udp.read;
		batch.count = sb_udp.written - sb_udp.read;
		sb_udp.read = sb_udp.written;
	}
	SDL_UnlockMutex(sb_udp.mutex);
	return batch;
}

static uint64_t SB_UDPRequest(sb_udp_single_t target, sb_single_query_t query)
{
	sb_single_request_t *request = &sb_udp.single[target];
	uint64_t id;
	sb_udp_card_result_t previous;

	if (!sb_udp.thread)
		return 0;
	SDL_LockMutex(sb_udp.mutex);
	id = query.id = request->query.id + 1;
	request->query = query;
	previous = request->result;
	request->result = (sb_udp_card_result_t){ .reply = SB_WAITING };
	SDL_SignalCondition(sb_udp.wake);
	SDL_UnlockMutex(sb_udp.mutex);
	SB_UDPFreeSingleResult(&previous);
	return id;
}

uint64_t SB_UDPRequestSingle(sb_udp_single_t target, const netadr_t *address, qbool short_status, unsigned int timeout_ms)
{
	sb_single_query_t query = { .short_status = short_status, .settings.status_timeout_ms = timeout_ms };

	if (address)
		query.address = *address;
	return SB_UDPRequest(target, query);
}

uint64_t SB_UDPRequestAddPing(const netadr_t *address, const sb_udp_settings_t *settings)
{
	sb_single_query_t query = { .address = *address, .settings = *settings };

	return SB_UDPRequest(SB_UDP_ADD_PING, query);
}

void SB_UDPCancelSingle(sb_udp_single_t target)
{
	SB_UDPRequestSingle(target, NULL, false, 0);
}

qbool SB_UDPReadSingle(sb_udp_single_t target, uint64_t id, sb_udp_card_result_t *result)
{
	sb_single_request_t *request = &sb_udp.single[target];
	qbool ready;

	SDL_LockMutex(sb_udp.mutex);
	ready = request->query.id == id && request->result.reply != SB_WAITING;
	if (ready) {
		*result = request->result;
		request->result = (sb_udp_card_result_t){ .reply = SB_WAITING };
	}
	SDL_UnlockMutex(sb_udp.mutex);
	return ready;
}
