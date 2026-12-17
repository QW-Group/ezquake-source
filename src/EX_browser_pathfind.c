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
#define PROXY_TCP_QUERY "pingstatus v=2\n"
#define PROXY_TCP_HEADER_LEN 11
#define PROXY_TCP_MAX_PAYLOAD (128 * 1024)
#define PROXY_TCP_CONNECT_TIMEOUT 1.5
#define PROXY_TCP_HEADER_TIMEOUT 3.5
#define PROXY_TCP_IDLE_TIMEOUT 2.0
#define PROXY_TCP_TOTAL_TIMEOUT 6.0
#define PROXY_TCP_MAX_ACTIVE 32
#define PROXY_MAX_SOCKETS min(64, FD_SETSIZE)
#define PROXY_REPLY_V2_UNKNOWN_RTT 0xffff
#define PROXY_LEGACY_HEADER_LEN 5
#define PROXY_REPLY_ENTRY_LEN 8
#define PROXY_REPLY_BUFFER_SIZE (PROXY_REPLY_ENTRY_LEN*MAX_SERVERS)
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

typedef enum {
	PROXY_TCP_PENDING,
	PROXY_TCP_CONNECTING,
	PROXY_TCP_SENDING,
	PROXY_TCP_READING,
	PROXY_UDP_FALLBACK,
	PROXY_QUERY_DONE,
} proxy_query_state_t;

typedef struct {
	double send_interval;
	double receive_timeout;
	int udp_passes;
} proxy_query_settings_t;

typedef struct {
	byte *data;
	size_t length;
	unsigned entries;
} proxy_query_reply_t;

typedef struct {
	netadr_t address;
	nodeid_t nodeid;
	socket_t sock;
	proxy_query_state_t state;
	double deadline;
	double tcp_started;
	int udp_attempts;
	size_t sent;
	byte header[PROXY_TCP_HEADER_LEN];
	size_t header_received;
	byte *payload;
	size_t payload_length;
	size_t payload_received;
	unsigned entries;
	proxy_query_reply_t *reply;
} proxy_query_request_t;

typedef struct {
	char *address;
	proxy_query_settings_t settings;
	proxy_query_reply_t reply;
	qbool resolved;
} proxy_list_query_t;

static ping_node_t *ping_nodes;
static int ping_nodes_capacity;
static nodeid_t ping_nodes_count = 0;
#define MAX_SERVERS_BLOCKSIZE (MAX_SERVERS*MAX_NONLEAVES)
static ping_neighbour_t* ping_neighbours;
static unsigned long ping_neighbours_max;
static nodeid_t ping_neighbours_count = 0;

static nodeid_t startnode_id = 0;

static SDL_AtomicInt building_pingtree;
static SDL_AtomicInt pingtree_built;
static SDL_AtomicInt pingtree_stopping;
// The refresh worker requests a build. Only the main thread starts it.
static SDL_AtomicInt pingtree_build_requested;
static SDL_Mutex *pingtree_read_lock;
static SDL_Thread *pingtree_thread;
static SDL_Thread *proxy_list_thread;
static SDL_AtomicInt proxy_list_done;
static proxy_list_query_t proxy_list_query;

static void SB_JoinThread(SDL_Thread **thread)
{
	if (*thread) {
		// A fatal error can enter shutdown from the worker itself.
		if (SDL_GetThreadID(*thread) != SDL_GetCurrentThreadID()) {
			SDL_WaitThread(*thread, NULL);
		}
		*thread = NULL;
	}
}

// Readers hold the mutex only while inspecting a completed graph. The builder
// sets its flag before modifying any nodes, and never holds the mutex on I/O.
static qbool SB_PingTree_Begin(void)
{
	qbool can_build;

	SDL_LockMutex(pingtree_read_lock);
	can_build = !SDL_GetAtomicInt(&building_pingtree);
	if (can_build) {
		SDL_SetAtomicInt(&building_pingtree, 1);
		SDL_SetAtomicInt(&pingtree_built, 0);
	}
	SDL_UnlockMutex(pingtree_read_lock);
	return can_build;
}

static qbool SB_PingTree_BeginRead(void)
{
	SDL_LockMutex(pingtree_read_lock);
	if (SDL_GetAtomicInt(&building_pingtree) || !SDL_GetAtomicInt(&pingtree_built)) {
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

static void SB_PingTree_AddServer(netadr_t address, int ping, qbool proxy, const char *ignored_proxies)
{
	if ((address.type == NA_IP || address.type == NA_IPV6) && ping >= 0 &&
		(!proxy || !strstr(ignored_proxies, NET_AdrToString(address)))) {
		nodeid_t id = SB_PingTree_AddNode(address, proxy);
		SB_PingTree_AddNeighbour(id, ping);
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

static uint32_t SB_Proxy_ReadBE(const byte *bytes, size_t count)
{
	uint32_t value = 0;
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

static socket_t SB_Proxy_OpenUDPSocket(const netadr_t *address, qbool quiet)
{
	struct sockaddr_storage peer;
	socklen_t length = NetadrToSockadr(address, &peer);
	socket_t sock;

	if (!length) {
		return INVALID_SOCKET;
	}
	sock = UDP_OpenSocketForFamilyEx(peer.ss_family, PORT_ANY, quiet);
	if (sock == INVALID_SOCKET) {
		return INVALID_SOCKET;
	}
#ifndef _WIN32
	if (sock >= FD_SETSIZE) {
		closesocket(sock);
		return INVALID_SOCKET;
	}
#endif
	if (connect(sock, (struct sockaddr *)&peer, length) == SOCKET_ERROR) {
		closesocket(sock);
		return INVALID_SOCKET;
	}
	return sock;
}

typedef struct {
	server_data *servers[MAX_SERVERS];
	int count;
	unsigned int generation;
} pingtree_server_list_t;

static void SB_PingTree_AddNodes(const pingtree_server_list_t *list, const char *ignored_proxies)
{
	int i;

	// add our neighbours - servers we directly ping
	ping_nodes[startnode_id].nlist_start = ping_neighbours_count;
	for (i = 0; i < list->count; i++) {
		const server_data *server = list->servers[i];
		SB_PingTree_AddServer(server->address, server->ping, server->qwfwd, ignored_proxies);
	}
	ping_nodes[startnode_id].nlist_end = ping_neighbours_count;
}

// Version 1 readers have a fixed-size route graph.
#define PROXY_SERIALIZE_FILE_VERSION 3
#define PROXY_SERIALIZE_V2_FILE_VERSION 2
#define PROXY_SERIALIZE_LEGACY_FILE_VERSION 1
#define PROXY_CACHE_SIGNATURE "QWPC"

// Keep the v1 IPv4 cache layout independent of netadr_t.
typedef struct {
	netadrtype_t type;
	byte ip[4];
	unsigned short port;
} proxy_cache_v1_addr_t;

typedef struct {
	byte family;
	byte address[16];
	byte port[2];
	byte scope[4];
} proxy_cache_endpoint_t;

// V3 starts with a big-endian direct-route count and these records.
typedef struct {
	proxy_cache_endpoint_t endpoint;
	byte ping[4];
	byte proxy;
} proxy_cache_direct_record_t;

// V2 and V3 share the reply records and end with a zero family byte.
// A zero entry count marks a legacy pingstatus payload.
typedef struct {
	proxy_cache_endpoint_t endpoint;
	byte length[4];
	byte entries[2];
} proxy_cache_reply_record_t;

static void SB_Proxylist_WriteBE(byte *field, size_t size, unsigned value)
{
	while (size) {
		field[--size] = (byte)(value & 0xff);
		value >>= 8;
	}
}

static proxy_cache_endpoint_t SB_Proxylist_PackEndpoint(const netadr_t *address)
{
	proxy_cache_endpoint_t cached = {0};
	const qbool ipv6 = address->type == NA_IPV6;

	cached.family = ipv6 ? 6 : 4;
	memcpy(cached.address, ipv6 ? address->ip6 : address->ip, ipv6 ? sizeof(address->ip6) : sizeof(address->ip));
	SB_Proxylist_WriteBE(cached.port, sizeof(cached.port), ntohs(address->port));
	SB_Proxylist_WriteBE(cached.scope, sizeof(cached.scope), ipv6 ? address->scope_id : 0);
	return cached;
}

static qbool SB_Proxylist_UnpackEndpoint(const proxy_cache_endpoint_t *cached, netadr_t *address)
{
	const qbool ipv6 = cached->family == 6;

	if (cached->family != 4 && !ipv6) {
		return false;
	}
	*address = (netadr_t){.type = ipv6 ? NA_IPV6 : NA_IP};
	address->port = htons((unsigned short)SB_Proxy_ReadBE(cached->port, sizeof(cached->port)));
	memcpy(ipv6 ? address->ip6 : address->ip, cached->address, ipv6 ? sizeof(address->ip6) : sizeof(address->ip));
	if (ipv6) {
		address->scope_id = SB_Proxy_ReadBE(cached->scope, sizeof(cached->scope));
	}
	return address->port != 0;
}

static void SB_Proxylist_Serialize_Start(FILE *f)
{
	const int version = PROXY_SERIALIZE_FILE_VERSION;
	const ping_node_t *start = &ping_nodes[startnode_id];
	byte count[2];
	nodeid_t edge;

	fwrite(&version, sizeof(version), 1, f);
	fwrite(PROXY_CACHE_SIGNATURE, sizeof(PROXY_CACHE_SIGNATURE) - 1, 1, f);
	SB_Proxylist_WriteBE(count, sizeof(count), start->nlist_end - start->nlist_start);
	fwrite(count, sizeof(count), 1, f);
	// Restore the direct edges from this graph, even if servers_data is from another refresh.
	for (edge = start->nlist_start; edge < start->nlist_end; edge++) {
		const ping_neighbour_t *neighbour = &ping_neighbours[edge];
		const ping_node_t *node = &ping_nodes[neighbour->id];
		proxy_cache_direct_record_t cached = {
			.endpoint = SB_Proxylist_PackEndpoint(&node->address),
			.proxy = node->proxy != 0,
		};

		SB_Proxylist_WriteBE(cached.ping, sizeof(cached.ping), neighbour->dist);
		fwrite(&cached, sizeof(cached), 1, f);
	}
}

static void SB_Proxylist_SerializeRecord(FILE *f, const netadr_t *proxy, size_t length, unsigned entries)
{
	proxy_cache_reply_record_t cached = {.endpoint = SB_Proxylist_PackEndpoint(proxy)};

	SB_Proxylist_WriteBE(cached.length, sizeof(cached.length), (unsigned)length);
	SB_Proxylist_WriteBE(cached.entries, sizeof(cached.entries), entries);
	fwrite(&cached, sizeof(cached), 1, f);
}

static void SB_Proxy_EndRequest(proxy_query_request_t *item, proxy_query_state_t state)
{
	if (item->sock != INVALID_SOCKET) {
		closesocket(item->sock);
		item->sock = INVALID_SOCKET;
	}
	Q_free(item->payload);
	item->state = state;
	item->deadline = 0;
}

static qbool SB_Proxy_TCPActive(const proxy_query_request_t *item)
{
	return item->state == PROXY_TCP_CONNECTING || item->state == PROXY_TCP_SENDING ||
		item->state == PROXY_TCP_READING;
}

static qbool SB_Proxy_WouldBlock(int error)
{
#ifdef _WIN32
	return error == WSAEWOULDBLOCK || error == WSAEINTR;
#else
	return error == EAGAIN || error == EWOULDBLOCK || error == EINTR;
#endif
}

static void SB_Proxy_StartTCP(proxy_query_request_t *item, double now)
{
	struct sockaddr_storage peer;
	socklen_t length = NetadrToSockadr(&item->address, &peer);

	item->state = PROXY_UDP_FALLBACK;
	if (!length) {
		return;
	}
	item->sock = TCP_OpenBrowserSocket(peer.ss_family);
	if (item->sock == INVALID_SOCKET) {
		return;
	}

#ifdef SO_NOSIGPIPE
	{
		int enabled = 1;

		if (setsockopt(item->sock, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&enabled, sizeof(enabled)) == SOCKET_ERROR) {
			SB_Proxy_EndRequest(item, PROXY_UDP_FALLBACK);
			return;
		}
	}
#endif

	item->tcp_started = now;
	if (connect(item->sock, (struct sockaddr *)&peer, length) == 0) {
		item->state = PROXY_TCP_SENDING;
		item->deadline = now + PROXY_TCP_HEADER_TIMEOUT;
	}
	else {
#ifdef _WIN32
		const int in_progress = WSAEWOULDBLOCK;
#else
		const int in_progress = EINPROGRESS;
#endif

		if (qerrno == in_progress) {
			item->state = PROXY_TCP_CONNECTING;
			item->deadline = now + PROXY_TCP_CONNECT_TIMEOUT;
		}
		else {
			SB_Proxy_EndRequest(item, PROXY_UDP_FALLBACK);
		}
	}
}

static void SB_Proxy_ReportReply(const byte *buf, size_t length, unsigned entries, proxy_ping_report_callback callback)
{
	if (entries) {
		SB_Proxy_ParseV2Entries(buf, length, entries, callback);
	}
	else if (length) {
		SB_Proxy_ParseReply(buf, length, callback);
	}
}

static void SB_Proxy_AcceptReply(proxy_query_request_t *item, const byte *buf, size_t length,
	unsigned entries, FILE *cache)
{
	if (item->reply) {
		if (item->payload) {
			item->reply->data = item->payload;
			item->payload = NULL;
		}
		else if (length) {
			item->reply->data = Q_malloc(length);
			memcpy(item->reply->data, buf, length);
		}
		item->reply->length = length;
		item->reply->entries = entries;
	}
	else {
		ping_nodes[item->nodeid].nlist_start = ping_neighbours_count;
		if (cache && length) {
			SB_Proxylist_SerializeRecord(cache, &item->address, length, entries);
			fwrite(buf, 1, length, cache);
		}
		SB_Proxy_ReportReply(buf, length, entries, SB_PingTree_AddProxyPing);
		ping_nodes[item->nodeid].nlist_end = ping_neighbours_count;
	}
	SB_Proxy_EndRequest(item, PROXY_QUERY_DONE);
}

static qbool SB_Proxy_ReadTCPBlock(socket_t sock, byte *buf, size_t length, size_t *received)
{
	int result = recv(sock, (char *)buf + *received, (int)(length - *received), 0);

	if (result <= 0) {
		return result == SOCKET_ERROR && SB_Proxy_WouldBlock(qerrno);
	}
	*received += result;
	return true;
}

static qbool SB_Proxy_ReadTCP(proxy_query_request_t *item, FILE *cache)
{
	const size_t received = item->header_received + item->payload_received;

	if (item->header_received < sizeof(item->header)) {
		if (!SB_Proxy_ReadTCPBlock(item->sock, item->header, sizeof(item->header), &item->header_received)) {
			return false;
		}
		if (item->header_received < sizeof(item->header)) {
			return true;
		}
		item->payload_length = SB_Proxy_ReadBE(item->header + 5, 4);
		item->entries = SB_Proxy_ReadBE(item->header + 9, 2);
		if (memcmp(item->header, "QWPS", 4) || item->header[4] != 2 ||
			item->payload_length > PROXY_TCP_MAX_PAYLOAD ||
			item->payload_length < item->entries * 9u || item->payload_length > item->entries * 21u) {
			return false;
		}
		if (item->payload_length) {
			item->payload = Q_malloc(item->payload_length);
		}
	}
	if (item->payload_received < item->payload_length &&
		!SB_Proxy_ReadTCPBlock(item->sock, item->payload, item->payload_length, &item->payload_received)) {
		return false;
	}
	if (item->payload_received == item->payload_length) {
		if (!SB_Proxy_ParseV2Entries(item->payload, item->payload_length, item->entries, NULL)) {
			return false;
		}
		SB_Proxy_AcceptReply(item, item->payload, item->payload_length, item->entries, cache);
	}
	else if (item->header_received + item->payload_received > received) {
		// Progress can extend the read deadline up to the total time limit.
		item->deadline = min(item->tcp_started + PROXY_TCP_TOTAL_TIMEOUT, Sys_DoubleTime() + PROXY_TCP_IDLE_TIMEOUT);
	}
	return true;
}

static qbool SB_Proxy_WriteTCP(proxy_query_request_t *item)
{
	const size_t length = sizeof(PROXY_TCP_QUERY) - 1;
#ifdef MSG_NOSIGNAL
	const int flags = MSG_NOSIGNAL;
#else
	const int flags = 0;
#endif
	int result;

	if (item->state == PROXY_TCP_CONNECTING) {
		int error;
		socklen_t size = sizeof(error);

		if (getsockopt(item->sock, SOL_SOCKET, SO_ERROR, (char *)&error, &size) == SOCKET_ERROR || error) {
			return false;
		}
		item->state = PROXY_TCP_SENDING;
		item->deadline = item->tcp_started + PROXY_TCP_HEADER_TIMEOUT;
	}
	result = send(item->sock, &PROXY_TCP_QUERY[item->sent], (int)(length - item->sent), flags);
	if (result <= 0) {
		return result == SOCKET_ERROR && SB_Proxy_WouldBlock(qerrno);
	}
	item->sent += result;
	if (item->sent == length) {
		item->state = PROXY_TCP_READING;
	}
	return true;
}

static void SB_Proxy_SendUDP(proxy_query_request_t *item, double now, double receive_timeout)
{
	if (item->sock == INVALID_SOCKET) {
		item->sock = SB_Proxy_OpenUDPSocket(&item->address, item->reply != NULL);
		if (item->sock == INVALID_SOCKET) {
			item->state = PROXY_QUERY_DONE;
			return;
		}
	}
	item->udp_attempts++;
	item->deadline = now + receive_timeout;
	if (send(item->sock, PROXY_PINGLIST_QUERY, sizeof(PROXY_PINGLIST_QUERY) - 1, 0) == SOCKET_ERROR && !item->reply) {
		Com_DPrintf("Proxy query send failed: %d\n", qerrno);
	}
}

static void SB_Proxy_ReadUDP(proxy_query_request_t *item, FILE *cache)
{
	byte buf[PROXY_LEGACY_HEADER_LEN + PROXY_REPLY_BUFFER_SIZE + 1];
	const int length = recv(item->sock, (char *)buf, sizeof(buf), 0);

	if (length >= PROXY_LEGACY_HEADER_LEN && (size_t)length < sizeof(buf) &&
		!memcmp(buf, "\xff\xff\xff\xffn", PROXY_LEGACY_HEADER_LEN)) {
		SB_Proxy_AcceptReply(item, buf + PROXY_LEGACY_HEADER_LEN, length - PROXY_LEGACY_HEADER_LEN,
			0, cache);
	}
}

static proxy_query_settings_t SB_Proxy_QuerySettings(void)
{
	return (proxy_query_settings_t) {
		.send_interval = 1.0 / max(1.0, sb_proxinfopersec.value),
		.receive_timeout = max(1, sb_proxtimeout.integer) / 1000.0,
		.udp_passes = sb_proxretries.integer,
	};
}

static qbool SB_Proxy_RunQueries(proxy_query_request_t *items, size_t count, FILE *cache,
	proxy_query_settings_t settings)
{
	double next_tcp_at = 0, next_udp_at = 0;
#ifdef _WIN32
	timerresolution_session_t timersession = {0, 0};
#endif
	qbool finished = false;
	size_t i;

	if (count && !items[0].reply) {
		Sys_TimerResolution_InitSession(&timersession);
		Sys_TimerResolution_RequestMinimum(&timersession);
	}
	while (!SDL_GetAtomicInt(&pingtree_stopping)) {
		const double now = Sys_DoubleTime();
		// Check for shutdown even when all remaining endpoints are silent.
		double wake_at = now + 0.1;
		proxy_query_request_t *tcp = NULL, *udp = NULL;
		size_t sockets = 0, tcp_active = 0, pending = 0;
		fd_set readfds, writefds, errorfds;
		int maxsock = 0, ready = 0;

		FD_ZERO(&readfds);
		FD_ZERO(&writefds);
		FD_ZERO(&errorfds);
		for (i = 0; i < count; i++) {
			proxy_query_request_t *item = &items[i];

			if (SB_Proxy_TCPActive(item) && item->deadline <= now) {
				SB_Proxy_EndRequest(item, PROXY_UDP_FALLBACK);
			}
			if (item->state == PROXY_UDP_FALLBACK && item->udp_attempts >= settings.udp_passes && item->deadline <= now) {
				SB_Proxy_EndRequest(item, PROXY_QUERY_DONE);
			}
			if (item->state == PROXY_QUERY_DONE) {
				continue;
			}
			pending++;
			if (item->state == PROXY_TCP_PENDING && !tcp) {
				tcp = item;
			}
			if (item->sock == INVALID_SOCKET) {
				continue;
			}

			sockets++;
#ifndef _WIN32
			maxsock = max(maxsock, item->sock);
#endif
			if (SB_Proxy_TCPActive(item)) {
				tcp_active++;
			}
			if (item->state == PROXY_TCP_CONNECTING || item->state == PROXY_TCP_SENDING) {
				FD_SET(item->sock, &writefds);
				// Winsock reports failed asynchronous connects in the exception set.
				FD_SET(item->sock, &errorfds);
			}
			else {
				FD_SET(item->sock, &readfds);
			}
			if (item->deadline > now) {
				wake_at = min(wake_at, item->deadline);
			}
		}
		if (!pending) {
			finished = true;
			break;
		}

		for (i = 0; i < count; i++) {
			proxy_query_request_t *item = &items[i];

			if (item->state != PROXY_UDP_FALLBACK || item->udp_attempts >= settings.udp_passes || item->deadline > now ||
				(sockets >= PROXY_MAX_SOCKETS && item->sock == INVALID_SOCKET)) {
				continue;
			}
			// Give new fallbacks a chance before sending retries.
			if (!udp || item->udp_attempts < udp->udp_attempts || (item->udp_attempts == udp->udp_attempts &&
				item->deadline < udp->deadline)) {
				udp = item;
			}
		}
		if (udp) {
			wake_at = min(wake_at, next_udp_at);
		}
		if (tcp && tcp_active < PROXY_TCP_MAX_ACTIVE && sockets < PROXY_MAX_SOCKETS) {
			wake_at = min(wake_at, next_tcp_at);
		}

		if (sockets) {
			const double remaining = max(0.0, wake_at - now);
			struct timeval timeout;

			timeout.tv_sec = (long)remaining;
			timeout.tv_usec = (long)((remaining - timeout.tv_sec) * 1000000.0);
			ready = select(maxsock + 1, &readfds, &writefds, &errorfds, &timeout);
			if (ready == SOCKET_ERROR) {
				if (SB_Proxy_WouldBlock(qerrno)) {
					continue;
				}
				break;
			}
		}
		else if (wake_at > now) {
			SDL_Delay((Uint32)ceil((wake_at - now) * 1000.0));
		}

		for (i = 0; ready > 0 && i < count; i++) {
			proxy_query_request_t *item = &items[i];
			qbool tcp_failed = false;
			const qbool was_tcp = SB_Proxy_TCPActive(item);

			if (item->sock == INVALID_SOCKET) {
				continue;
			}
			if (was_tcp && Sys_DoubleTime() >= item->deadline) {
				tcp_failed = true;
			}
			else if (FD_ISSET(item->sock, &errorfds)) {
				tcp_failed = true;
			}
			else if (FD_ISSET(item->sock, &writefds)) {
				tcp_failed = !SB_Proxy_WriteTCP(item);
			}
			else if (FD_ISSET(item->sock, &readfds)) {
				if (item->state == PROXY_TCP_READING) {
					tcp_failed = !SB_Proxy_ReadTCP(item, cache);
				}
				else {
					SB_Proxy_ReadUDP(item, cache);
				}
			}
			if (tcp_failed) {
				SB_Proxy_EndRequest(item, PROXY_UDP_FALLBACK);
			}
			if (item->sock == INVALID_SOCKET) {
				sockets--;
				if (was_tcp) {
					tcp_active--;
				}
			}
		}

		// TCP starts and legacy UDP sends are paced independently so an old proxy
		// can enter the fallback queue while other TCP connections are in flight.
		if (udp && udp->state == PROXY_UDP_FALLBACK && Sys_DoubleTime() >= next_udp_at) {
			const qbool opening = udp->sock == INVALID_SOCKET;

			SB_Proxy_SendUDP(udp, Sys_DoubleTime(), settings.receive_timeout);
			if (opening && udp->sock != INVALID_SOCKET) {
				sockets++;
			}
			next_udp_at = Sys_DoubleTime() + settings.send_interval;
		}
		if (tcp && tcp_active < PROXY_TCP_MAX_ACTIVE && sockets < PROXY_MAX_SOCKETS &&
			Sys_DoubleTime() >= next_tcp_at) {
			SB_Proxy_StartTCP(tcp, Sys_DoubleTime());
			next_tcp_at = Sys_DoubleTime() + settings.send_interval;
		}
	}
	Sys_TimerResolution_Clear(&timersession);
	for (i = 0; i < count; i++) {
		SB_Proxy_EndRequest(&items[i], PROXY_QUERY_DONE);
	}
	return finished;
}

static int SB_Proxy_QueryListWorker(void *arg)
{
	proxy_list_query_t *query = arg;
	proxy_query_request_t item = { .sock = INVALID_SOCKET, .reply = &query->reply };

	query->resolved = NET_StringToAdr(query->address, &item.address);
	if (query->resolved) {
		SB_Proxy_RunQueries(&item, 1, NULL, query->settings);
	}
	SDL_SetAtomicInt(&proxy_list_done, 1);
	return 0;
}

void SB_Proxy_QueryForPingList(const char *address)
{
	if (SDL_GetAtomicInt(&pingtree_stopping)) {
		return;
	}
	if (proxy_list_thread) {
		Com_Printf("A proxy pingstatus query is already in progress.\n");
		return;
	}

	proxy_list_query = (proxy_list_query_t) {
		.address = Q_strdup(address), .settings = SB_Proxy_QuerySettings(),
	};
	SDL_SetAtomicInt(&proxy_list_done, 0);
	proxy_list_thread = SDL_CreateThread(SB_Proxy_QueryListWorker, "proxy pingstatus", &proxy_list_query);
	if (!proxy_list_thread) {
		Q_free(proxy_list_query.address);
		Com_Printf("Failed to start proxy pingstatus query\n");
	}
}

void SB_Proxy_PollPingList(proxy_ping_report_callback callback)
{
	proxy_list_query_t completed;

	if (!proxy_list_thread || !SDL_GetAtomicInt(&proxy_list_done)) {
		return;
	}

	SB_JoinThread(&proxy_list_thread);
	completed = proxy_list_query;
	proxy_list_query = (proxy_list_query_t) {0};
	if (completed.resolved) {
		Com_Printf("List:\n");
		SB_Proxy_ReportReply(completed.reply.data, completed.reply.length, completed.reply.entries, callback);
		Com_Printf("End of list.\n");
	}
	else {
		Com_Printf("Invalid address\n");
	}
	Q_free(completed.reply.data);
	Q_free(completed.address);
}

typedef struct {
	char path[MAX_OSPATH];
	char temporary[MAX_OSPATH + 16];
} proxy_cache_write_t;

static void SB_PingTree_ScanProxies(proxy_cache_write_t *pending)
{
	proxy_query_request_t *items;
	size_t count = 0;
	int i;
	FILE *cache = NULL;
	qbool finished;

	for (i = 0; i < ping_nodes_count; i++) {
		if (ping_nodes[i].proxy) {
			count++;
		}
	}
	items = count ? Q_malloc(count * sizeof(*items)) : NULL;
	count = 0;
	for (i = 0; i < ping_nodes_count; i++) {
		if (ping_nodes[i].proxy) {
			items[count++] = (proxy_query_request_t) {
				.address = ping_nodes[i].address, .nodeid = i, .sock = INVALID_SOCKET,
			};
		}
	}

	if (sb_listcache.value) {
		snprintf(pending->path, sizeof(pending->path), "%s/proxies_data", com_homedir);
		for (i = 0; i < 1000; i++) {
			snprintf(pending->temporary, sizeof(pending->temporary), "%s-%d", pending->path, i);
			cache = Sys_FOpenExclusive(pending->temporary);
			if (cache || errno != EEXIST) {
				break;
			}
		}
		if (cache) {
			SB_Proxylist_Serialize_Start(cache);
		}
	}

	finished = !count || SB_Proxy_RunQueries(items, count, cache, SB_Proxy_QuerySettings());
	if (cache) {
		fputc(0, cache);
		finished = !ferror(cache) && finished;
		if (fclose(cache) != 0 || !finished) {
			Sys_remove(pending->temporary);
			pending->temporary[0] = 0;
		}
	}
	else {
		pending->temporary[0] = 0;
	}
	Q_free(items);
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

static qbool SB_PingTree_Phase1(const char *ignored_proxies, pingtree_server_list_t *list)
{
	SB_ServerList_Lock();
	if (SDL_GetAtomicInt(&pingtree_stopping)) {
		SB_ServerList_Unlock();
		return false;
	}
	list->generation = SB_ServerList_Generation();
	// A pending rebuild belongs to the UI. Collect a private list for the graph.
	if (SDL_GetAtomicInt(&rebuild_servers_list)) {
		list->count = SB_ServerList_Collect(list->servers);
	}
	else {
		list->count = serversn;
		memcpy(list->servers, servers, list->count * sizeof(list->servers[0]));
	}
	SB_PingTree_Clear();
	SB_PingTree_AddNodes(list, ignored_proxies);
	SB_ServerList_Unlock();
	return true;
}

static qbool SB_PingTree_Publish(const pingtree_server_list_t *list, proxy_cache_write_t *pending)
{
	int i;

	SB_ServerList_Lock();
	// Source changes can also free entries held in the local list.
	if (SDL_GetAtomicInt(&pingtree_stopping) || SB_ServerList_Generation() != list->generation) {
		SB_ServerList_Unlock();
		return false;
	}

	for (i = 0; i < list->count; i++) {
		server_data *server = list->servers[i];
		nodeid_t id = SB_PingTree_FindAddress(&server->address);
		if (id == INVALID_NODE || ping_nodes[id].prev == INVALID_NODE || ping_nodes[id].prev == startnode_id) continue;

		SB_Server_SetBestPing(server, ping_nodes[id].dist);
	}

	// The file is already closed. Replace it under the same lock as publication
	// so a change to the source list cannot slip in after the generation check.
	if (pending && pending->temporary[0]) {
#ifdef _WIN32
		if (MoveFileExA(pending->temporary, pending->path, MOVEFILE_REPLACE_EXISTING))
#else
		if (rename(pending->temporary, pending->path) == 0)
#endif
			pending->temporary[0] = 0;
	}
	SDL_SetAtomicInt(&pingtree_built, 1);
	SB_ServerList_Unlock();
	return true;
}

int SB_PingTree_Phase2(void *arg)
{
	char *ignored_proxies = arg;
	proxy_cache_write_t pending = {0};
	pingtree_server_list_t list;
	qbool prepared = SB_PingTree_Phase1(ignored_proxies, &list);
	qbool published = false;

	Q_free(ignored_proxies);
	if (prepared) {
		SB_PingTree_ScanProxies(&pending);
		if (!SDL_GetAtomicInt(&pingtree_stopping)) {
			SB_PingTree_Dijkstra();
			published = SB_PingTree_Publish(&list, &pending);
		}
	}
	if (pending.temporary[0]) {
		Sys_remove(pending.temporary);
	}
	if (!published) {
		SB_PingTree_RequestBuild();
	}
	SDL_LockMutex(pingtree_read_lock);
	SDL_SetAtomicInt(&building_pingtree, 0);
	SDL_UnlockMutex(pingtree_read_lock);
	if (published) {
		SB_QueueTrigger(SB_TRIGGER_NOTIFY_PINGTREE);
	}
	return 0;
}

/// Has the Ping Tree been already built?
qbool SB_PingTree_Built(void)
{
	return SDL_GetAtomicInt(&pingtree_built);
}

void SB_PingTree_RequestBuild(void)
{
	if (!SDL_GetAtomicInt(&pingtree_stopping)) {
		SDL_SetAtomicInt(&pingtree_build_requested, 1);
	}
}

void SB_PingTree_ProcessBuildRequest(void)
{
	if (!SDL_GetAtomicInt(&pingtree_stopping) && SDL_GetAtomicInt(&pingtree_build_requested) &&
		!SDL_GetAtomicInt(&building_pingtree) && !SB_ServerInfo_IsRefreshing() &&
		SDL_CompareAndSwapAtomicInt(&pingtree_build_requested, 1, 0)) {
		SB_PingTree_Build();
	}
}

/// Creates whole graph structure for looking up shortest paths to servers (ping-wise).
///
/// Grabs data from the server browser and then from the proxies.
void SB_PingTree_Build(void)
{
	char *ignored_proxies;

	if (SDL_GetAtomicInt(&pingtree_stopping)) {
		return;
	}
	if (SB_ServerInfo_IsRefreshing()) {
		SB_PingTree_RequestBuild();
		return;
	}
	if (!SB_PingTree_Begin()) {
		Com_Printf("Ping Tree is still being built...\n");
		return;
	}
	Com_Printf("Building the Ping Tree...\n");

	SB_JoinThread(&pingtree_thread);
	// Cvar changes can replace and free the string while the worker is preparing.
	ignored_proxies = Q_strdup(sb_ignore_proxy.string);
	pingtree_thread = SDL_CreateThread(SB_PingTree_Phase2, "ping tree", ignored_proxies);
	if (!pingtree_thread) {
		Q_free(ignored_proxies);
		Com_Printf("Failed to create SB_PingTree_Phase2 thread\n");
		SDL_SetAtomicInt(&building_pingtree, 0);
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
	SB_Proxy_ReportReply(buf, buflen, entries, SB_PingTree_AddProxyPing);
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

static qbool SB_Proxylist_UnserializeDirect(FILE *f, const char *ignored_proxies)
{
	byte count_field[2];
	unsigned count, i;

	if (fread(count_field, sizeof(count_field), 1, f) != 1) {
		return false;
	}
	count = SB_Proxy_ReadBE(count_field, sizeof(count_field));
	if (count > MAX_SERVERS) {
		return false;
	}

	SB_PingTree_Clear();
	ping_nodes[startnode_id].nlist_start = ping_neighbours_count;
	for (i = 0; i < count; i++) {
		proxy_cache_direct_record_t cached;
		netadr_t address;
		uint32_t ping;

		if (fread(&cached, sizeof(cached), 1, f) != 1 ||
			!SB_Proxylist_UnpackEndpoint(&cached.endpoint, &address) || cached.proxy > 1) {
			return false;
		}
		ping = SB_Proxy_ReadBE(cached.ping, sizeof(cached.ping));
		if (ping > INT_MAX) {
			return false;
		}
		SB_PingTree_AddServer(address, (int)ping, cached.proxy, ignored_proxies);
	}
	ping_nodes[startnode_id].nlist_end = ping_neighbours_count;
	return true;
}

static int SB_Proxylist_UnserializeReplies(FILE *f)
{
	int count = 0;

	for (;;) {
		proxy_cache_reply_record_t cached;
		byte buf[PROXY_TCP_MAX_PAYLOAD];
		netadr_t proxy;
		unsigned entries;
		size_t length, read = fread(&cached, 1, sizeof(cached), f);

		if (read == 1 && cached.endpoint.family == 0) {
			return count;
		}
		if (read != sizeof(cached) || !SB_Proxylist_UnpackEndpoint(&cached.endpoint, &proxy)) {
			return -3;
		}

		length = (size_t)SB_Proxy_ReadBE(cached.length, sizeof(cached.length));
		entries = (unsigned)SB_Proxy_ReadBE(cached.entries, sizeof(cached.entries));
		if (!length || length > sizeof(buf) || fread(buf, 1, length, f) != length ||
			(entries && !SB_Proxy_ParseV2Entries(buf, length, entries, NULL))) {
			return -3;
		}
		count += SB_Proxylist_LoadReply(&proxy, buf, length, entries);
	}
}

static int SB_Proxylist_Unserialize(FILE *f, const char *ignored_proxies, qbool *restored_direct)
{
	int version;
	char signature[sizeof(PROXY_CACHE_SIGNATURE) - 1];

	if (fread(&version, sizeof(version), 1, f) != 1) {
		return -1;
	}
	if (version == PROXY_SERIALIZE_LEGACY_FILE_VERSION) {
		return SB_Proxylist_UnserializeV1(f);
	}
	if (version != PROXY_SERIALIZE_FILE_VERSION && version != PROXY_SERIALIZE_V2_FILE_VERSION) {
		return -1;
	}
	if (fread(signature, sizeof(signature), 1, f) != 1 ||
		memcmp(signature, PROXY_CACHE_SIGNATURE, sizeof(signature))) {
		if (version == PROXY_SERIALIZE_V2_FILE_VERSION && fseek(f, sizeof(int), SEEK_SET) == 0) {
			return SB_Proxylist_UnserializeV1(f);
		}
		return -1;
	}
	if (version == PROXY_SERIALIZE_FILE_VERSION) {
		if (!SB_Proxylist_UnserializeDirect(f, ignored_proxies)) {
			return -3;
		}
		*restored_direct = true;
	}
	return SB_Proxylist_UnserializeReplies(f);
}

void SB_Proxylist_Unserialize_f(void)
{
	char filename[MAX_OSPATH] = {0};
	FILE *f;
	int err;
	pingtree_server_list_t list;
	qbool restored_direct = false;

	snprintf(&filename[0], sizeof(filename), "%s/%s", com_homedir, "proxies_data");

	if (!(f	= fopen(filename, "rb"))) {
		Com_Printf("Couldn't read %s.\n", filename);
		return;
	}

	if (!SB_PingTree_Begin()) {
		fclose(f);
		return;
	}
	if (SDL_GetAtomicInt(&rebuild_servers_list)) {
		Rebuild_Servers_List();
	}
	if (!SB_PingTree_Phase1(sb_ignore_proxy.string, &list)) {
		SB_PingTree_RequestBuild();
		SDL_SetAtomicInt(&building_pingtree, 0);
		fclose(f);
		return;
	}
	err = SB_Proxylist_Unserialize(f, sb_ignore_proxy.string, &restored_direct);
	if (err > 0) {
		Com_Printf("Successfully read %d proxies\n", err);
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
	if (err > 0 || (err == 0 && restored_direct)) {
		SB_PingTree_Dijkstra();
		if (!SB_PingTree_Publish(&list, NULL)) {
			SB_PingTree_RequestBuild();
		}
	}
	SDL_SetAtomicInt(&building_pingtree, 0);

	fclose(f);
}

qbool SB_PingTree_IsBuilding(void)
{
	return SDL_GetAtomicInt(&pingtree_build_requested) || SDL_GetAtomicInt(&building_pingtree);
}

void SB_PingTree_Init(void)
{
	SDL_SetAtomicInt(&pingtree_stopping, 0);
	pingtree_read_lock = SDL_CreateMutex();
	if (!pingtree_read_lock) {
		Sys_Error("Couldn't create ping tree mutex: %s", SDL_GetError());
	}
}

void SB_PingTree_Shutdown(void)
{
	SDL_SetAtomicInt(&pingtree_stopping, 1);
	SB_JoinThread(&pingtree_thread);
	SB_JoinThread(&proxy_list_thread);
	Q_free(proxy_list_query.reply.data);
	Q_free(proxy_list_query.address);
	Q_free(ping_nodes);
	Q_free(ping_neighbours);
	SDL_DestroyMutex(pingtree_read_lock);
}
