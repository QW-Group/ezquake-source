/*
Copyright (C) 2011 johnnycz

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/
/**
	\file

	\brief
	Module for finding best connection to a server, ping-wise.

	\author johnnycz
**/

#include "quakedef.h"
#include <limits.h>
#include <inttypes.h>
#ifndef _WIN32
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <arpa/inet.h>
#include <errno.h>
#include <unistd.h>
#endif
#include "EX_browser.h"

// declared in EX_browser.c
extern cvar_t sb_proxinfopersec;
extern cvar_t sb_proxretries;
extern cvar_t sb_proxtimeout;
extern cvar_t sb_listcache;

// non-leaf = proxy (or users computer) = has more than 1 neighbour
// at the time of writing this code there were 10 active proxies around the world
#define MAX_NONLEAVES 40

#define PROXY_PINGLIST_QUERY "\xff\xff\xff\xffpingstatus"
#define PROXY_REPLY_ENTRY_LEN 8
#define PROXY_REPLY_BUFFER_SIZE (PROXY_REPLY_ENTRY_LEN*MAX_SERVERS)
#define PROXY_REPLY_V2 "\xff\xff\xff\xffpingstatusResponse v2\n"
#define PROXY_REPLY_V2_PREFIX_LEN (sizeof(PROXY_REPLY_V2) - 1)
#define PROXY_REPLY_V2_FIELDS_LEN 18
#define PROXY_REPLY_V2_COOKIE "\xff\xff\xff\xff" "p2c"
#define PROXY_REPLY_V2_RESTART "\xff\xff\xff\xff" "p2r"
#define PROXY_REPLY_V2_CONTROL_PREFIX_LEN (sizeof(PROXY_REPLY_V2_COOKIE) - 1)
#define PROXY_REPLY_V2_COOKIE_LEN (PROXY_REPLY_V2_CONTROL_PREFIX_LEN + 4 + 8)
#define PROXY_REPLY_V2_RESTART_LEN (PROXY_REPLY_V2_COOKIE_LEN + 4 + 8)
#define PROXY_V2_SERVER_REQUEST_BIT UINT32_C(0x80000000)
#define PROXY_V2_COOKIE_REFRESH_SECONDS 25 // The proxy accepts a new cookie for at least 30 seconds.
#define PROXY_REPLY_V2_DATAGRAM 1200
#define PROXY_REPLY_V2_MAX_PARTS 64
#define PROXY_REPLY_V2_UNKNOWN_RTT 0xffff
#define PROXY_QUERY_BUFFER_SIZE 160

// current amount of qw servers ~ 300... but neighbour count means MAX_SERVERS*MAX_NONLEAVES
#define INVALID_NODE (-1)
typedef int nodeid_t;

#define DIST_INFINITY INT_MAX
typedef int dist_t;

typedef struct ping_node_t {
	netadr_t address;
	nodeid_t prev;           // previous node on the shortest path
	nodeid_t nlist_start;    // index of the first neighbour
	nodeid_t nlist_end;      // index of the last neighbour + 1
	dist_t dist;              // distance (= ping)
	qbool visited;
	qbool proxy;
} ping_node_t;

typedef struct ping_neighbour_t {
	nodeid_t id;
	dist_t dist;
} ping_neighbour_t;

typedef struct {
	byte *data;
	size_t length;
	unsigned entries;
} proxy_reply_part_t;

typedef struct {
	uint32_t request_id;
	uint64_t cookie;
	double cookie_received_at;
	double followup_sent_at;
	qbool has_cookie;
	qbool refreshing_cookie;
	qbool restarted_this_pass;
	uint64_t snapshot_id;
	unsigned part_count;
	unsigned received;
	proxy_reply_part_t parts[PROXY_REPLY_V2_MAX_PARTS];
} proxy_reply_t;

typedef struct proxy_query_request_t {
	socket_t sock;
	nodeid_t nodeid;
	qbool done;
	qbool final_retry_sent;
	proxy_reply_t reply;
} proxy_query_request_t;

typedef struct proxy_request_queue_t {
	proxy_query_request_t *data;
	size_t items;
	double last_send_time;
} proxy_request_queue;

static ping_node_t *ping_nodes;
static int ping_nodes_capacity;
static nodeid_t ping_nodes_count = 0;
#define MAX_SERVERS_BLOCKSIZE (MAX_SERVERS*MAX_NONLEAVES)
static ping_neighbour_t* ping_neighbours;
static unsigned long ping_neighbours_max;
static nodeid_t ping_neighbours_count = 0;

static nodeid_t startnode_id = 0;

static SDL_atomic_t building_pingtree;
static SDL_atomic_t pingtree_built;
// The refresh worker requests a build. Only the main thread starts it.
static SDL_atomic_t pingtree_build_requested;
static SDL_mutex *pingtree_read_lock;
static SDL_Thread *pingtree_thread;

// Readers hold the mutex only while inspecting a completed graph. The builder
// sets its flag before modifying any nodes, and never holds the mutex on I/O.
static qbool SB_PingTree_Begin(void)
{
	qbool can_build;

	SDL_LockMutex(pingtree_read_lock);
	can_build = !SDL_AtomicGet(&building_pingtree);
	if (can_build) {
		SDL_AtomicSet(&building_pingtree, 1);
		SDL_AtomicSet(&pingtree_built, 0);
	}
	SDL_UnlockMutex(pingtree_read_lock);
	return can_build;
}

static qbool SB_PingTree_BeginRead(void)
{
	SDL_LockMutex(pingtree_read_lock);
	if (SDL_AtomicGet(&building_pingtree)) {
		SDL_UnlockMutex(pingtree_read_lock);
		return false;
	}
	return true;
}

static nodeid_t SB_PingTree_FindAddress(const netadr_t *address)
{
	nodeid_t id;

	for (id = 0; id < ping_nodes_count; id++) {
		if (NET_CompareAdr(ping_nodes[id].address, *address)) {
			return id;
		}
	}
	return INVALID_NODE;
}

static nodeid_t SB_PingTree_AddNode(netadr_t address, qbool proxy)
{
	nodeid_t id = SB_PingTree_FindAddress(&address);

	if (id != INVALID_NODE) {
		ping_nodes[id].proxy |= proxy;
		return id;
	}

	if (ping_nodes_count == ping_nodes_capacity) {
		ping_nodes_capacity += MAX_SERVERS;
		ping_nodes = Q_realloc(ping_nodes, ping_nodes_capacity * sizeof(*ping_nodes));
	}
	id = ping_nodes_count++;
	ping_nodes[id] = (ping_node_t){
		.address = address,
		.prev = INVALID_NODE,
		.nlist_start = INVALID_NODE,
		.nlist_end = INVALID_NODE,
		.dist = DIST_INFINITY,
		.proxy = proxy,
	};
	return id;
}

static void SB_PingTree_AddNeighbour(nodeid_t neighbour_id, dist_t dist)
{
	if (ping_neighbours_count == ping_neighbours_max) {
		ping_neighbours_max += MAX_SERVERS_BLOCKSIZE;
		ping_neighbours = Q_realloc(ping_neighbours, ping_neighbours_max * sizeof(*ping_neighbours));
	}
	ping_neighbours[ping_neighbours_count++] = (ping_neighbour_t){ neighbour_id, dist };
}

static void SB_PingTree_Clear(void)
{
	netadr_t local = {.type = NA_LOOPBACK};

	ping_nodes_count = 0;
	ping_neighbours_count = 0;
	startnode_id = SB_PingTree_AddNode(local, false);
}

static qbool SB_PingTree_IsServerDead(const server_data *data)
{
	return data->ping < 0;
}

static qbool SB_PingTree_IsProxyFiltered(const server_data *data, const char *ignored_proxies)
{
	return data->qwfwd && strstr(ignored_proxies, NET_AdrToString(data->address)) != NULL;
}

static void SB_PingTree_AddServer(const server_data *data, const char *ignored_proxies)
{
	if ((data->address.type == NA_IP || data->address.type == NA_IPV6) &&
		!SB_PingTree_IsServerDead(data) && !SB_PingTree_IsProxyFiltered(data, ignored_proxies)) {
		nodeid_t id = SB_PingTree_AddNode(data->address, data->qwfwd);
		SB_PingTree_AddNeighbour(id, data->ping);
	}
}

static void SB_PingTree_AddProxyPing(netadr_t address, int rtt)
{
	nodeid_t id = SB_PingTree_AddNode(address, false);

	if (rtt >= 0) {
		SB_PingTree_AddNeighbour(id, rtt);
	}
}

static void SB_Proxy_ParseReply(const byte *buf, size_t buflen, proxy_ping_report_callback callback)
{
	size_t entries = buflen / PROXY_REPLY_ENTRY_LEN;
	size_t i;

	Com_DPrintf("Reading %d entries from a proxy reply\n", (int)entries);

	for (i = 0; i < entries; i++, buf += PROXY_REPLY_ENTRY_LEN) {
		netadr_t address = {.type = NA_IP};
		int rtt = (short)(buf[6] | (buf[7] << 8));

		memcpy(address.ip, buf, sizeof(address.ip));
		address.port = htons(buf[4] | (buf[5] << 8));
		if (rtt >= 0 && address.port) {
			callback(address, rtt);
		}
	}
}

static uint64_t SB_Proxy_ReadBE(const byte *bytes, size_t count)
{
	uint64_t value = 0;
	size_t i;

	for (i = 0; i < count; i++) {
		value = (value << 8) | bytes[i];
	}
	return value;
}

static qbool SB_Proxy_ParseV2Entries(const byte *buf, size_t length, unsigned entries,
	proxy_ping_report_callback callback)
{
	unsigned i;

	for (i = 0; i < entries; i++) {
		netadr_t address = {0};
		size_t ip_len;
		unsigned rtt;

		if (!length || (buf[0] != 4 && buf[0] != 6)) {
			return false;
		}
		ip_len = buf[0] == 4 ? sizeof(address.ip) : sizeof(address.ip6);
		if (length < 1 + ip_len + 4) {
			return false;
		}
		address.type = buf[0] == 4 ? NA_IP : NA_IPV6;
		memcpy(address.type == NA_IP ? address.ip : address.ip6, buf + 1, ip_len);
		address.port = htons((unsigned short)SB_Proxy_ReadBE(buf + 1 + ip_len, 2));
		rtt = (unsigned)SB_Proxy_ReadBE(buf + 3 + ip_len, 2);
		if (!address.port) {
			return false;
		}
		if (callback) {
			callback(address, rtt == PROXY_REPLY_V2_UNKNOWN_RTT ? -1 : (int)rtt);
		}
		buf += 1 + ip_len + 4;
		length -= 1 + ip_len + 4;
	}
	return length == 0;
}

static qbool SB_Proxy_AddPart(proxy_reply_t *reply, const byte *buf, size_t length)
{
	const byte *fields;
	unsigned index, parts, entries;
	uint64_t snapshot_id;
	proxy_reply_part_t *part;

	if (!reply->has_cookie || reply->refreshing_cookie || length < PROXY_REPLY_V2_PREFIX_LEN + PROXY_REPLY_V2_FIELDS_LEN ||
		length > PROXY_REPLY_V2_DATAGRAM || memcmp(buf, PROXY_REPLY_V2, PROXY_REPLY_V2_PREFIX_LEN)) {
		return false;
	}

	fields = buf + PROXY_REPLY_V2_PREFIX_LEN;
	if (SB_Proxy_ReadBE(fields, 4) != reply->request_id) {
		return false;
	}
	snapshot_id = SB_Proxy_ReadBE(fields + 4, 8);
	index = (unsigned)SB_Proxy_ReadBE(fields + 12, 2);
	parts = (unsigned)SB_Proxy_ReadBE(fields + 14, 2);
	entries = (unsigned)SB_Proxy_ReadBE(fields + 16, 2);
	if (!index || index > parts || parts > PROXY_REPLY_V2_MAX_PARTS ||
		(reply->part_count && (snapshot_id != reply->snapshot_id || parts != reply->part_count))) {
		return false;
	}

	part = &reply->parts[index - 1];
	if (part->data) {
		return false;
	}
	buf = fields + PROXY_REPLY_V2_FIELDS_LEN;
	length -= PROXY_REPLY_V2_PREFIX_LEN + PROXY_REPLY_V2_FIELDS_LEN;
	if (!SB_Proxy_ParseV2Entries(buf, length, entries, NULL)) {
		return false;
	}

	reply->snapshot_id = snapshot_id;
	reply->part_count = parts;
	part->entries = entries;
	part->length = length;
	part->data = Q_malloc(max(1, length));
	memcpy(part->data, buf, length);
	return ++reply->received == reply->part_count;
}

static void SB_Proxy_ParseV2Reply(const proxy_reply_t *reply, proxy_ping_report_callback callback)
{
	unsigned i, entries = 0;

	for (i = 0; i < reply->part_count; i++) {
		const proxy_reply_part_t *part = &reply->parts[i];
		SB_Proxy_ParseV2Entries(part->data, part->length, part->entries, callback);
		entries += part->entries;
	}
	Com_DPrintf("Reading %u entries from a v2 proxy reply\n", entries);
}

static void SB_Proxy_ClearSnapshot(proxy_reply_t *reply)
{
	unsigned i;

	for (i = 0; i < reply->part_count; i++) {
		Q_free(reply->parts[i].data);
	}
	reply->snapshot_id = 0;
	reply->part_count = 0;
	reply->received = 0;
}

static void SB_Proxy_PrepareQuery(const proxy_reply_t *reply, char *request)
{
	uint64_t missing_parts = 0;
	unsigned i;

	if (!reply->has_cookie || reply->refreshing_cookie) {
		snprintf(request, PROXY_QUERY_BUFFER_SIZE, PROXY_PINGLIST_QUERY " v2 %08" PRIx32 "\n",
			reply->request_id);
		return;
	}
	if (!reply->part_count) {
		snprintf(request, PROXY_QUERY_BUFFER_SIZE, PROXY_PINGLIST_QUERY " v2 fetch %08" PRIx32
			" %016" PRIx64 "\n", reply->request_id, reply->cookie);
		return;
	}

	for (i = 0; i < reply->part_count; i++) {
		if (!reply->parts[i].data) {
			missing_parts |= UINT64_C(1) << i;
		}
	}
	snprintf(request, PROXY_QUERY_BUFFER_SIZE, PROXY_PINGLIST_QUERY " v2 retry %08" PRIx32
		" %016" PRIx64 " %016" PRIx64 " %016" PRIx64 "\n",
		reply->request_id, reply->snapshot_id, missing_parts, reply->cookie);
}

static uint32_t SB_Proxy_NextRequestID(void)
{
	static SDL_atomic_t request_id;

	// Reserve the high bit for IDs issued by the proxy during a restart.
	return ((uint32_t)SDL_AtomicAdd(&request_id, 1) + 1) & ~PROXY_V2_SERVER_REQUEST_BIT;
}

static qbool SB_Proxy_HandleControl(proxy_reply_t *reply, socket_t sock, const byte *buf, size_t length,
	qbool defer_followup)
{
	const byte *fields = buf + PROXY_REPLY_V2_CONTROL_PREFIX_LEN;
	const qbool restart = length == PROXY_REPLY_V2_RESTART_LEN &&
		!memcmp(buf, PROXY_REPLY_V2_RESTART, PROXY_REPLY_V2_CONTROL_PREFIX_LEN);
	char request[PROXY_QUERY_BUFFER_SIZE];
	uint64_t cookie;

	if ((!restart && (length != PROXY_REPLY_V2_COOKIE_LEN ||
			memcmp(buf, PROXY_REPLY_V2_COOKIE, PROXY_REPLY_V2_CONTROL_PREFIX_LEN))) ||
		SB_Proxy_ReadBE(fields, 4) != reply->request_id) {
		return false;
	}
	cookie = SB_Proxy_ReadBE(fields + 4, 8);
	if (restart) {
		const uint32_t new_id = (uint32_t)SB_Proxy_ReadBE(fields + 12, 4);

		if (!reply->has_cookie || reply->refreshing_cookie || reply->restarted_this_pass ||
			cookie != reply->cookie || new_id == reply->request_id) {
			return true;
		}
		// A new request ID keeps delayed parts from the old snapshot out of the new one.
		SB_Proxy_ClearSnapshot(reply);
		reply->request_id = new_id;
		cookie = SB_Proxy_ReadBE(fields + 16, 8);
		reply->restarted_this_pass = true;
	}
	else if (reply->has_cookie && !reply->refreshing_cookie) {
		return true;
	}

	reply->cookie = cookie;
	reply->cookie_received_at = Sys_DoubleTime();
	reply->has_cookie = true;
	reply->refreshing_cookie = false;
	if (defer_followup) {
		// The due request will use the new cookie.
		return true;
	}

	// Continue the exchange within the current pass.
	SB_Proxy_PrepareQuery(reply, request);
	if (send(sock, request, (int)strlen(request), 0) == SOCKET_ERROR) {
		Com_DPrintf("Proxy follow-up send failed: %d\n", qerrno);
	}
	else {
		reply->followup_sent_at = Sys_DoubleTime();
	}
	return true;
}

static void SB_Proxy_PreparePass(proxy_reply_t *reply)
{
	reply->restarted_this_pass = false;
	reply->followup_sent_at = 0;
	if (reply->has_cookie && !reply->refreshing_cookie &&
		Sys_DoubleTime() - reply->cookie_received_at >= PROXY_V2_COOKIE_REFRESH_SECONDS) {
		// A delayed challenge response from the previous request cannot refresh the cookie.
		reply->request_id = SB_Proxy_NextRequestID();
		reply->refreshing_cookie = true;
	}
}

static double SB_Proxy_FinalReceiveDeadline(double deadline, double receive_timeout, double followup_sent_at)
{
	// Give follow-up requests time to complete within two extra receive windows.
	return min(max(deadline, followup_sent_at + receive_timeout), deadline + 2 * receive_timeout);
}

static qbool SB_Proxy_RetryMissingParts(const proxy_reply_t *reply, socket_t sock)
{
	char request[PROXY_QUERY_BUFFER_SIZE];

	if (!reply->has_cookie || reply->refreshing_cookie || !reply->received || reply->received == reply->part_count) {
		return false;
	}
	SB_Proxy_PrepareQuery(reply, request);
	if (send(sock, request, (int)strlen(request), 0) == SOCKET_ERROR) {
		Com_DPrintf("Proxy final retry send failed: %d\n", qerrno);
		return false;
	}
	return true;
}

static socket_t SB_Proxy_OpenSocket(const netadr_t *address)
{
	struct sockaddr_storage peer;
	socklen_t length = NetadrToSockadr(address, &peer);
	socket_t sock;

	if (!length) {
		return INVALID_SOCKET;
	}
	sock = UDP_OpenSocketForFamily(peer.ss_family, PORT_ANY);
	if (sock != INVALID_SOCKET && connect(sock, (struct sockaddr *)&peer, length) == SOCKET_ERROR) {
		closesocket(sock);
		return INVALID_SOCKET;
	}
	return sock;
}

static qbool SB_Proxy_IsLegacyReply(const proxy_reply_t *reply, const byte *buf, size_t length)
{
	return !reply->part_count && length >= 5 &&
		!memcmp(buf, "\xff\xff\xff\xffn", 5);
}

void SB_Proxy_QueryForPingList(const netadr_t *address, proxy_ping_report_callback callback)
{
	proxy_reply_t reply = {.request_id = SB_Proxy_NextRequestID()};
	socket_t sock = SB_Proxy_OpenSocket(address);
	const int passes = sb_proxretries.integer;
	const double receive_timeout = max(0, sb_proxtimeout.integer) / 1000.0;
	int i;

	if (sock == INVALID_SOCKET) {
		return;
	}

	for (i = 0; i < passes; i++) {
		char request[PROXY_QUERY_BUFFER_SIZE];
		const double deadline = Sys_DoubleTime() + receive_timeout;
		const qbool last_pass = i + 1 == passes;
		double retry_deadline = 0;

		SB_Proxy_PreparePass(&reply);
		SB_Proxy_PrepareQuery(&reply, request);
		if (send(sock, request, (int)strlen(request), 0) == SOCKET_ERROR) {
			const int error = qerrno;
#ifdef _WIN32
			const qbool temporary = error == WSAEWOULDBLOCK || error == WSAEINTR || error == WSAENOBUFS;
#else
			const qbool temporary = error == EAGAIN || error == EWOULDBLOCK || error == EINTR || error == ENOBUFS;
#endif
			Com_DPrintf("Proxy query send failed: %d\n", error);
			// Pending parts can still arrive after a temporary send failure.
			if (!last_pass || !reply.received || reply.refreshing_cookie || !temporary) {
				continue;
			}
		}
		for (;;) {
			byte buf[PROXY_REPLY_BUFFER_SIZE];
			double receive_deadline = deadline, remaining;
			struct timeval timeout;
			fd_set fd;
			int ready = 0, received;

			if (retry_deadline) {
				receive_deadline = retry_deadline;
			}
			else if (last_pass) {
				receive_deadline = SB_Proxy_FinalReceiveDeadline(deadline, receive_timeout, reply.followup_sent_at);
			}
			remaining = receive_deadline - Sys_DoubleTime();
			if (remaining > 0) {
				timeout.tv_sec = (long)remaining;
				timeout.tv_usec = (long)((remaining - timeout.tv_sec) * 1000000.0);
				FD_ZERO(&fd);
				FD_SET(sock, &fd);
				ready = select((int)sock + 1, &fd, NULL, NULL, &timeout);
			}
			if (ready < 0) {
				break;
			}
			if (!ready) {
				if (!last_pass || retry_deadline || !receive_timeout || !SB_Proxy_RetryMissingParts(&reply, sock)) {
					break;
				}
				retry_deadline = Sys_DoubleTime() + receive_timeout;
				continue;
			}
			received = recv(sock, (char *)buf, sizeof(buf), 0);
			if (received < 0) {
				continue;
			}
			if (retry_deadline && Sys_DoubleTime() >= retry_deadline) {
				break;
			}
			if (SB_Proxy_HandleControl(&reply, sock, buf, received, false)) {
				continue;
			}
			if (SB_Proxy_IsLegacyReply(&reply, buf, received)) {
				SB_Proxy_ParseReply(buf + 5, received - 5, callback);
				goto done;
			}
			if (SB_Proxy_AddPart(&reply, buf, received)) {
				SB_Proxy_ParseV2Reply(&reply, callback);
				goto done;
			}
		}
	}

done:
	SB_Proxy_ClearSnapshot(&reply);
	closesocket(sock);
}

static void SB_PingTree_AddNodes(const char *ignored_proxies)
{
	int i;

	// add our neighbours - servers we directly ping
	SB_ServerList_Lock();
	ping_nodes[startnode_id].nlist_start = ping_neighbours_count;
	for (i = 0; i < serversn; i++) {
		SB_PingTree_AddServer(servers[i], ignored_proxies);
	}
	ping_nodes[startnode_id].nlist_end = ping_neighbours_count;
	SB_ServerList_Unlock();
}

// Version 1 readers have a fixed-size route graph.
#define PROXY_SERIALIZE_FILE_VERSION 2
#define PROXY_SERIALIZE_LEGACY_FILE_VERSION 1
#define PROXY_CACHE_SIGNATURE "QWPC"

// One cache record holds the concatenated payloads of a complete v2 reply.
#define PROXY_CACHE_BUFFER_SIZE \
	((PROXY_REPLY_V2_DATAGRAM - PROXY_REPLY_V2_PREFIX_LEN - PROXY_REPLY_V2_FIELDS_LEN) * PROXY_REPLY_V2_MAX_PARTS)

// Keep the v1 IPv4 cache layout independent of netadr_t.
typedef struct {
	netadrtype_t type;
	byte ip[4];
	unsigned short port;
} proxy_cache_v1_addr_t;

// The v2 signature is followed by records with big-endian fields and a final zero family byte.
// A zero entry count marks a legacy pingstatus payload. Other records contain typed v2 entries.
typedef struct {
	byte family;
	byte address[16];
	byte port[2];
	byte scope[4];
	byte length[4];
	byte entries[2];
} proxy_cache_v2_record_t;

static void SB_Proxylist_WriteBE(byte *field, size_t size, unsigned value)
{
	while (size) {
		field[--size] = (byte)(value & 0xff);
		value >>= 8;
	}
}

static void SB_Proxylist_Serialize_Start(FILE *f)
{
	int version = PROXY_SERIALIZE_FILE_VERSION;

	fwrite(&version, sizeof(version), 1, f);
	fwrite(PROXY_CACHE_SIGNATURE, sizeof(PROXY_CACHE_SIGNATURE) - 1, 1, f);
}

static void SB_Proxylist_SerializeRecord(FILE *f, const netadr_t *proxy, size_t length, unsigned entries)
{
	proxy_cache_v2_record_t cached = {0};
	const qbool ipv6 = proxy->type == NA_IPV6;

	cached.family = ipv6 ? 6 : 4;
	memcpy(cached.address, ipv6 ? proxy->ip6 : proxy->ip, ipv6 ? sizeof(proxy->ip6) : sizeof(proxy->ip));
	SB_Proxylist_WriteBE(cached.port, sizeof(cached.port), ntohs(proxy->port));
	SB_Proxylist_WriteBE(cached.scope, sizeof(cached.scope), ipv6 ? proxy->scope_id : 0);
	SB_Proxylist_WriteBE(cached.length, sizeof(cached.length), (unsigned)length);
	SB_Proxylist_WriteBE(cached.entries, sizeof(cached.entries), entries);
	fwrite(&cached, sizeof(cached), 1, f);
}

static void SB_Proxylist_SerializeV2Reply(FILE *f, const netadr_t *proxy, const proxy_reply_t *reply)
{
	size_t length = 0;
	unsigned entries = 0, i;

	for (i = 0; i < reply->part_count; i++) {
		length += reply->parts[i].length;
		entries += reply->parts[i].entries;
	}
	if (!entries) {
		return;
	}
	SB_Proxylist_SerializeRecord(f, proxy, length, entries);
	for (i = 0; i < reply->part_count; i++) {
		fwrite(reply->parts[i].data, 1, reply->parts[i].length, f);
	}
}

static qbool SB_PingTree_QueryPass(proxy_request_queue *queue, FILE *f, qbool last_pass)
{
	const double send_interval = 1.0 / max(1.0, sb_proxinfopersec.value);
	const double receive_timeout = max(0, sb_proxtimeout.integer) / 1000.0;
	size_t next = 0, i;
	double retry_deadline = 0;

	for (;;) {
		qbool all_received = true;
		qbool send_due;
		const double next_send_at = queue->last_send_time + send_interval;
		double latest_followup = 0;
		double deadline, remaining;
		struct timeval timeout;
		fd_set recvset;
		int maxsock = 0, ready = 0;

		// A reply can complete a proxy before its next scheduled request.
		while (next < queue->items && queue->data[next].done) {
			next++;
		}

		FD_ZERO(&recvset);
		for (i = 0; i < queue->items; i++) {
			proxy_query_request_t *item = &queue->data[i];
			if (!item->done && (!retry_deadline || item->final_retry_sent)) {
				FD_SET(item->sock, &recvset);
#ifndef _WIN32
				maxsock = max(maxsock, item->sock);
#endif
				if (last_pass) {
					latest_followup = max(latest_followup, item->reply.followup_sent_at);
				}
				all_received = false;
			}
		}
		if (all_received) {
			return true;
		}

		deadline = next < queue->items ? next_send_at : queue->last_send_time + receive_timeout;
		if (retry_deadline) {
			deadline = retry_deadline;
		}
		else if (last_pass && next == queue->items) {
			deadline = SB_Proxy_FinalReceiveDeadline(deadline, receive_timeout, latest_followup);
		}
		remaining = deadline - Sys_DoubleTime();
		send_due = next < queue->items && (!queue->last_send_time || remaining <= 0);
		if (send_due) {
			// Read one batch of ready replies before forming the scheduled request.
			remaining = 0;
		}
		if (send_due || remaining > 0 || !receive_timeout) {
			remaining = max(0, remaining);
			timeout.tv_sec = (long)remaining;
			timeout.tv_usec = (long)((remaining - timeout.tv_sec) * 1000000.0);
			ready = select(maxsock + 1, &recvset, NULL, NULL, &timeout);
		}
		if (ready < 0) {
#ifndef _WIN32
			if (errno == EINTR) {
				continue;
			}
#endif
			return false;
		}
		if (!ready && !send_due) {
			double cutoff;

			if (next < queue->items) {
				continue;
			}
			if (!last_pass || retry_deadline || !receive_timeout) {
				return false;
			}
			// The extra window is only for proxies with parts still missing.
			cutoff = Sys_DoubleTime() + receive_timeout;
			for (i = 0; i < queue->items && Sys_DoubleTime() < cutoff; i++) {
				proxy_query_request_t *item = &queue->data[i];
				if (!item->done && SB_Proxy_RetryMissingParts(&item->reply, item->sock)) {
					item->final_retry_sent = true;
					retry_deadline = cutoff;
				}
			}
			if (!retry_deadline) {
				return false;
			}
			continue;
		}

		for (i = 0; ready > 0 && i < queue->items; i++) {
			proxy_query_request_t *item = &queue->data[i];
			ping_node_t *node = &ping_nodes[item->nodeid];
			byte buf[PROXY_REPLY_BUFFER_SIZE];
			int received;
			qbool legacy;

			if (item->done || !FD_ISSET(item->sock, &recvset)) {
				continue;
			}
			received = recv(item->sock, (char *)buf, sizeof(buf), 0);
			if (received < 0) {
				continue;
			}

			if (retry_deadline && Sys_DoubleTime() >= retry_deadline) {
				return false;
			}
			if (SB_Proxy_HandleControl(&item->reply, item->sock, buf, received, send_due && i == next)) {
				continue;
			}
			legacy = SB_Proxy_IsLegacyReply(&item->reply, buf, received);
			if (!legacy && !SB_Proxy_AddPart(&item->reply, buf, received)) {
				continue;
			}

			// Publish only a complete reply. Save the index because parsing can grow the graph.
			ping_nodes[item->nodeid].nlist_start = ping_neighbours_count;
			if (legacy) {
				if (f && received > 5) {
					SB_Proxylist_SerializeRecord(f, &node->address, received - 5, 0);
					fwrite(buf + 5, 1, received - 5, f);
				}
				SB_Proxy_ParseReply(buf + 5, received - 5, SB_PingTree_AddProxyPing);
			}
			else {
				if (f) {
					SB_Proxylist_SerializeV2Reply(f, &node->address, &item->reply);
				}
				SB_Proxy_ParseV2Reply(&item->reply, SB_PingTree_AddProxyPing);
			}
			ping_nodes[item->nodeid].nlist_end = ping_neighbours_count;
			item->done = true;
			while (next < queue->items && queue->data[next].done) {
				next++;
			}
		}

		if (send_due && next < queue->items) {
			proxy_query_request_t *item = &queue->data[next++];
			char request[PROXY_QUERY_BUFFER_SIZE];

			SB_Proxy_PrepareQuery(&item->reply, request);
			if (send(item->sock, request, (int)strlen(request), 0) == SOCKET_ERROR) {
				Com_DPrintf("Proxy query send failed: %d\n", qerrno);
			}
			queue->last_send_time = Sys_DoubleTime();
		}
	}
}

static void SB_PingTree_ScanProxies(void)
{
	proxy_request_queue queue = {0};
	const int passes = sb_proxretries.integer;
	int i;
	size_t capacity = 0, index;
	FILE *f = NULL;
#ifdef _WIN32
	timerresolution_session_t timersession = {0, 0};
#endif

	for (i = 0; i < ping_nodes_count; i++) {
		if (ping_nodes[i].proxy) {
			capacity++;
		}
	}
	if (!capacity) {
		return;
	}

	queue.data = Q_malloc(capacity * sizeof(*queue.data));
	for (i = 0; i < ping_nodes_count; i++) {
		socket_t sock;
		if (!ping_nodes[i].proxy) {
			continue;
		}
		sock = SB_Proxy_OpenSocket(&ping_nodes[i].address);
#ifndef _WIN32
		if (sock >= FD_SETSIZE) {
			closesocket(sock);
			continue;
		}
#endif
		if (sock != INVALID_SOCKET) {
			proxy_query_request_t *item = &queue.data[queue.items++];
			item->sock = sock;
			item->nodeid = i;
			item->reply.request_id = SB_Proxy_NextRequestID();
		}
	}
	if (!queue.items) {
		Q_free(queue.data);
		return;
	}

	if (sb_listcache.value) {
		char path[MAX_OSPATH];
		snprintf(path, sizeof(path), "%s/proxies_data", com_homedir);
		f = fopen(path, "wb");
		if (f) {
			SB_Proxylist_Serialize_Start(f);
		}
	}

	Sys_TimerResolution_InitSession(&timersession);
	Sys_TimerResolution_RequestMinimum(&timersession);
	for (i = 0; i < passes; i++) {
		for (index = 0; index < queue.items; index++) {
			proxy_query_request_t *item = &queue.data[index];
			if (!item->done) {
				SB_Proxy_PreparePass(&item->reply);
			}
		}
		if (SB_PingTree_QueryPass(&queue, f, i + 1 == passes)) {
			break;
		}
	}
	Sys_TimerResolution_Clear(&timersession);

	if (f) {
		fputc(0, f);
		fclose(f);
	}
	for (index = 0; index < queue.items; index++) {
		SB_Proxy_ClearSnapshot(&queue.data[index].reply);
		closesocket(queue.data[index].sock);
	}
	Q_free(queue.data);
}

static nodeid_t SB_PingTree_NearestNodeGet(void)
{
	// XXX: implement using binary/fibonacci heap...
	int i;
	nodeid_t ret = INVALID_NODE;
	dist_t minimum = DIST_INFINITY;

	for (i = 0; i < ping_nodes_count; i++) {
		if (!ping_nodes[i].visited && ping_nodes[i].dist < minimum) {
			ret = i;
			minimum = ping_nodes[i].dist;
		}
	}

	return ret;
}

static void SB_PingTree_Dijkstra(void)
{
	int i;

	ping_nodes[startnode_id].dist = 0;

	for (;;) {
		nodeid_t cur = SB_PingTree_NearestNodeGet();
		if (cur == INVALID_NODE) break;

		ping_nodes[cur].visited = true;
		for (i = ping_nodes[cur].nlist_start; i < ping_nodes[cur].nlist_end; i++) {
			dist_t edge = ping_neighbours[i].dist;
			dist_t altdist = ping_nodes[cur].dist;

			if (altdist > DIST_INFINITY - edge) {
				continue;
			}
			altdist += edge;
			if (altdist < ping_nodes[ping_neighbours[i].id].dist) {
				// so-called Relax()
				ping_nodes[ping_neighbours[i].id].dist = altdist;
				ping_nodes[ping_neighbours[i].id].prev = cur;
			}
		}
	}
}

static void SB_PingTree_Phase1(const char *ignored_proxies)
{
	SB_PingTree_Clear();
	SB_PingTree_AddNodes(ignored_proxies);
}

static void SB_PingTree_UpdateServerList(void)
{
	int i;

	SB_ServerList_Lock();

	for (i = 0; i < serversn; i++) {
		nodeid_t id = SB_PingTree_FindAddress(&servers[i]->address);
		if (id == INVALID_NODE || ping_nodes[id].prev == INVALID_NODE || ping_nodes[id].prev == startnode_id) continue;

		SB_Server_SetBestPing(servers[i], ping_nodes[id].dist);
	}

	SB_ServerList_Unlock();
}

int SB_PingTree_Phase2(void *arg)
{
	char *ignored_proxies = arg;

	SB_PingTree_Phase1(ignored_proxies);
	Q_free(ignored_proxies);
	SB_PingTree_ScanProxies();
	SB_PingTree_Dijkstra();
	SB_PingTree_UpdateServerList();

	SDL_AtomicSet(&pingtree_built, 1);
	SDL_AtomicSet(&building_pingtree, 0);
	sb_queuedtriggers |= SB_TRIGGER_NOTIFY_PINGTREE;
	return 0;
}

/// Has the Ping Tree been already built?
qbool SB_PingTree_Built(void)
{
	return SDL_AtomicGet(&pingtree_built);
}

void SB_PingTree_RequestBuild(void)
{
	SDL_AtomicSet(&pingtree_build_requested, 1);
}

void SB_PingTree_ProcessBuildRequest(void)
{
	if (SDL_AtomicGet(&pingtree_build_requested) && SDL_AtomicCAS(&pingtree_build_requested, 1, 0)) {
		SB_PingTree_Build();
	}
}

static void SB_PingTree_Join(void)
{
	if (pingtree_thread) {
		// A fatal error can enter shutdown from the worker itself.
		if (SDL_GetThreadID(pingtree_thread) != SDL_ThreadID()) {
			SDL_WaitThread(pingtree_thread, NULL);
		}
		pingtree_thread = NULL;
	}
}

/// Creates whole graph structure for looking up shortest paths to servers (ping-wise).
///
/// Grabs data from the server browser and then from the proxies.
void SB_PingTree_Build(void)
{
	char *ignored_proxies;

	if (!SB_PingTree_Begin()) {
		Com_Printf("Ping Tree is still being built...\n");
		return;
	}
	Com_Printf("Building the Ping Tree...\n");

	SB_PingTree_Join();
	// Cvar changes can replace and free the string while the worker is preparing.
	ignored_proxies = Q_strdup(sb_ignore_proxy.string);
	pingtree_thread = SDL_CreateThread(SB_PingTree_Phase2, "ping tree", ignored_proxies);
	if (!pingtree_thread) {
		Q_free(ignored_proxies);
		Com_Printf("Failed to create SB_PingTree_Phase2 thread\n");
		SDL_AtomicSet(&building_pingtree, 0);
	}
}

/// Prints the shortest path to given IP address
void SB_PingTree_DumpPath(const netadr_t *addr)
{
	nodeid_t target;

	if (!SB_PingTree_BeginRead()) {
		return;
	}
	target = SB_PingTree_FindAddress(addr);

	if (target == INVALID_NODE || ping_nodes[target].prev == INVALID_NODE) {
		Com_Printf("No route found to given host\n");
	}
	else {
		nodeid_t current = target;

		Com_Printf("Shortest path length: %d ms\nRoute: \n", ping_nodes[current].dist);
		while (current != startnode_id && current != INVALID_NODE) {
			Com_Printf("%4d ms  %s\n", ping_nodes[current].dist,
				NET_AdrToString(ping_nodes[current].address));
			current = ping_nodes[current].prev;
		}
		Com_Printf("%4d ms  localhost (your machine)\n", 0);
	}
	SDL_UnlockMutex(pingtree_read_lock);
}

int SB_PingTree_GetPathLen(const netadr_t *addr)
{
	nodeid_t target, current;
	int proxies = 0;

	if (!SB_PingTree_BeginRead()) {
		return -1;
	}
	target = SB_PingTree_FindAddress(addr);
	if (target == INVALID_NODE || ping_nodes[target].prev == INVALID_NODE) {
		proxies = -1;
	}
	else {
		for (current = ping_nodes[target].prev; current != startnode_id && current != INVALID_NODE;
			current = ping_nodes[current].prev) {
			proxies++;
		}
	}
	SDL_UnlockMutex(pingtree_read_lock);
	return proxies;
}

/// Connects to given QW server using the best available route
void SB_PingTree_ConnectBestPath(const netadr_t *addr)
{
	extern cvar_t cl_proxyaddr;
	nodeid_t target = INVALID_NODE;
	qbool can_read = SB_PingTree_BeginRead();

	if (can_read) {
		target = SB_PingTree_FindAddress(addr);
	}
	if (target == INVALID_NODE || ping_nodes[target].prev == INVALID_NODE) {
		Com_Printf("No route found, trying to connect directly...\n");
		Cvar_Set(&cl_proxyaddr, "");
	}
	else if (ping_nodes[target].prev == startnode_id) {
		Com_Printf("Direct route is the best route, connecting directly...\n");
		Cvar_Set(&cl_proxyaddr, "");
	}
	else {
		char proxylist_buf[MAX_INFO_STRING] = "";
		nodeid_t current = ping_nodes[target].prev;
		int proxies = 0;

		while (current != startnode_id && current != INVALID_NODE) {
			const char *address = NET_AdrToString(ping_nodes[current].address);
			char route[sizeof(proxylist_buf)];
			int length = snprintf(route, sizeof(route), "%s%s%s", address, *proxylist_buf ? "@" : "", proxylist_buf);

			if (length < 0 || (size_t)length >= sizeof(route)) {
				Com_Printf("Proxy route is too long, connecting directly...\n");
				proxylist_buf[0] = 0;
				proxies = 0;
				break;
			}
			strlcpy(proxylist_buf, route, sizeof(proxylist_buf));

			proxies++;
			current = ping_nodes[current].prev;
		}
		
		if (proxies) {
			Com_Printf("Connecting using %d %s with best ping %d ms\n",
				proxies, ((proxies == 1) ? "proxy" : "proxies"), ping_nodes[target].dist);
		}
		Cvar_Set(&cl_proxyaddr, proxylist_buf);
	}

	if (can_read) {
		SDL_UnlockMutex(pingtree_read_lock);
	}
	Cbuf_AddText("connect ");
	Cbuf_AddText(NET_AdrToString(*addr));
	Cbuf_AddText("\n");
}

static qbool SB_Proxylist_LoadReply(const netadr_t *proxy, const byte *buf, size_t buflen, unsigned entries)
{
	const nodeid_t id = SB_PingTree_FindAddress(proxy);

	if (id == INVALID_NODE || !ping_nodes[id].proxy) {
		return false;
	}
	ping_nodes[id].nlist_start = ping_neighbours_count;
	if (entries) {
		SB_Proxy_ParseV2Entries(buf, buflen, entries, SB_PingTree_AddProxyPing);
	}
	else {
		SB_Proxy_ParseReply(buf, buflen, SB_PingTree_AddProxyPing);
	}
	ping_nodes[id].nlist_end = ping_neighbours_count;
	return true;
}

static int SB_Proxylist_UnserializeV1(FILE *f)
{
	int count = 0;

	for (;;) {
		proxy_cache_v1_addr_t cached;
		netadr_t proxy = {0};
		size_t buflen;
		byte buf[PROXY_REPLY_BUFFER_SIZE];

		if (fread(&cached, sizeof(cached), 1, f) != 1)
			return -3;

		if (cached.type == NA_INVALID)
			return count;
		if (cached.type != NA_IP)
			return -3;
		proxy.type = cached.type;
		memcpy(proxy.ip, cached.ip, sizeof(proxy.ip));
		proxy.port = cached.port;

		if (fread(&buflen, sizeof(size_t), 1, f) != 1)
			return -3;
		if (buflen > sizeof(buf))
			return -3;
		if (fread(buf, buflen, 1, f) != 1)
			return -3;

		count += SB_Proxylist_LoadReply(&proxy, buf, buflen, 0);
	}
}

static int SB_Proxylist_UnserializeV2(FILE *f)
{
	char signature[sizeof(PROXY_CACHE_SIGNATURE) - 1];
	int count = 0;

	if (fread(signature, sizeof(signature), 1, f) != 1 ||
		memcmp(signature, PROXY_CACHE_SIGNATURE, sizeof(signature))) {
		return -1;
	}

	for (;;) {
		proxy_cache_v2_record_t cached;
		byte buf[PROXY_CACHE_BUFFER_SIZE];
		netadr_t proxy = {0};
		unsigned entries;
		size_t length, read = fread(&cached, 1, sizeof(cached), f);

		if (read == 1 && cached.family == 0) {
			return count;
		}
		if (read != sizeof(cached) || (cached.family != 4 && cached.family != 6)) {
			return -3;
		}
		proxy.type = cached.family == 4 ? NA_IP : NA_IPV6;
		proxy.port = htons((unsigned short)SB_Proxy_ReadBE(cached.port, sizeof(cached.port)));
		if (proxy.type == NA_IPV6) {
			memcpy(proxy.ip6, cached.address, sizeof(proxy.ip6));
			proxy.scope_id = (unsigned)SB_Proxy_ReadBE(cached.scope, sizeof(cached.scope));
		}
		else {
			memcpy(proxy.ip, cached.address, sizeof(proxy.ip));
		}

		length = (size_t)SB_Proxy_ReadBE(cached.length, sizeof(cached.length));
		entries = (unsigned)SB_Proxy_ReadBE(cached.entries, sizeof(cached.entries));
		if (!proxy.port || !length || length > sizeof(buf) || fread(buf, 1, length, f) != length ||
			(entries && !SB_Proxy_ParseV2Entries(buf, length, entries, NULL))) {
			return -3;
		}
		count += SB_Proxylist_LoadReply(&proxy, buf, length, entries);
	}
}

static int SB_Proxylist_Unserialize(FILE *f)
{
	int version;

	if (fread(&version, sizeof(version), 1, f) != 1) {
		return -1;
	}
	if (version == PROXY_SERIALIZE_FILE_VERSION) {
		return SB_Proxylist_UnserializeV2(f);
	}
	if (version == PROXY_SERIALIZE_LEGACY_FILE_VERSION) {
		return SB_Proxylist_UnserializeV1(f);
	}
	return -1;
}

void SB_Proxylist_Unserialize_f(void)
{
	char filename[MAX_OSPATH] = {0};
	FILE *f;
	int err;
	
	snprintf(&filename[0], sizeof(filename), "%s/%s", com_homedir, "proxies_data");

	if (!(f	= fopen(filename, "rb"))) {
		Com_Printf("Couldn't read %s.\n", filename);
		return;
	}

	if (!SB_PingTree_Begin()) {
		fclose(f);
		return;
	}
	SB_PingTree_Phase1(sb_ignore_proxy.string);
	err = SB_Proxylist_Unserialize(f);
	if (err > 0) {
		Com_Printf("Successfully read %d proxies\n", err);
		SB_PingTree_Dijkstra();
		SB_PingTree_UpdateServerList();
		SDL_AtomicSet(&pingtree_built, 1);
	}
	else if (err == -1) {
		Com_Printf("Format didn't match\n");
	}
	else if (err == -3) {
		Com_Printf("Corrupted data\n");
	}
	else { // err == 0
		Com_Printf("No proxies read\n");
	}
	SDL_AtomicSet(&building_pingtree, 0);

	fclose(f);
}

qbool SB_PingTree_IsBuilding(void)
{
	return SDL_AtomicGet(&pingtree_build_requested) || SDL_AtomicGet(&building_pingtree);
}

void SB_PingTree_Init(void)
{
	pingtree_read_lock = SDL_CreateMutex();
	if (!pingtree_read_lock) {
		Sys_Error("Couldn't create ping tree mutex: %s", SDL_GetError());
	}
}

void SB_PingTree_Shutdown(void)
{
	SB_PingTree_Join();
	Q_free(ping_nodes);
	Q_free(ping_neighbours);
	SDL_DestroyMutex(pingtree_read_lock);
}
