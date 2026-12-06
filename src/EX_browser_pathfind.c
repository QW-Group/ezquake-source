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
#define PROXY_PINGLIST_QUERY_LEN (sizeof(PROXY_PINGLIST_QUERY)-1)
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

typedef struct proxy_query_request_t {
	socket_t sock;
	nodeid_t nodeid;
	qbool done;
} proxy_query_request_t;

typedef struct proxy_request_queue_t {
	proxy_query_request_t *data;
	size_t items;
	qbool sending_done; // sending thread ended
	qbool allrecved;	// all proxies have been successfully scanned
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
		nodeid_t id = SB_PingTree_AddNode(data->address, data->qwfwd && data->address.type == NA_IP);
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

void SB_Proxy_QueryForPingList(const netadr_t *address, proxy_ping_report_callback callback)
{
	byte buf[PROXY_REPLY_BUFFER_SIZE];
	char packet[] = PROXY_PINGLIST_QUERY;
	char adrstr[32];
	struct sockaddr_in addr_to, addr_from;
	struct timeval timeout;
	fd_set fd;
	socket_t sock;
	int i, ret;
	socklen_t inaddrlen;

	if (address->type != NA_IP) {
		return;
	}

	snprintf(&adrstr[0], sizeof(adrstr), "%d.%d.%d.%d", (int) address->ip[0], (int) address->ip[1], (int) address->ip[2], (int) address->ip[3]);

	addr_to.sin_addr.s_addr = inet_addr((const char *)adrstr);
	if (addr_to.sin_addr.s_addr == INADDR_NONE) {
		return;
	}
	addr_to.sin_family = AF_INET;
	addr_to.sin_port = address->port;

	sock = UDP_OpenSocket(PORT_ANY);
	for (i = 0; i < sb_proxretries.integer; i++) {
		ret = sendto(sock, packet, strlen(packet), 0, (struct sockaddr *)&addr_to, sizeof(struct sockaddr));
		if (ret == -1) // failure, try again
			continue;

_select:
		FD_ZERO(&fd);
		FD_SET(sock, &fd);
		timeout.tv_sec = 0;
		timeout.tv_usec = sb_proxtimeout.integer * 1000;
		ret = select(sock+1, &fd, NULL, NULL, &timeout);
		if (ret <= 0) { // timed out or error
			Com_DPrintf("select() gave errno = %d : %s\n", errno, strerror(errno));
			continue;
		}

		inaddrlen = sizeof(struct sockaddr_in);
		ret = recvfrom(sock, (char *) buf, sizeof(buf), 0, (struct sockaddr *)&addr_from, &inaddrlen);

		if (ret == -1) // failure, try again
			continue;
		if (addr_from.sin_addr.s_addr != addr_to.sin_addr.s_addr) // martian, discard and see if a valid response came in after it
			goto _select;
		if (strncmp("\xff\xff\xff\xffn", (char *) buf, 5) == 0)
			SB_Proxy_ParseReply(buf+5, ret-5, callback);

		break;
	}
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

static netadr_t SB_NodeNetadr_Get(nodeid_t id)
{
	return ping_nodes[id].address;
}

int SB_PingTree_SendQueryThread(void *thread_arg)
{
	proxy_request_queue *queue = (proxy_request_queue *) thread_arg;
	int i, ret;
	double interval_ms;
#ifdef _WIN32
	timerresolution_session_t timersession = {0, 0};
#endif

	// Null check for queue
	if (!queue) {
		Com_DPrintf("SB_PingTree_SendQueryThread: queue is NULL\n");
		return -1;
	}

	// Null check for queue data
	if (!queue->data) {
		Com_DPrintf("SB_PingTree_SendQueryThread: queue->data is NULL\n");
		return -1;
	}

	interval_ms = (1.0 / sb_proxinfopersec.value) * 1000.0;

	Sys_TimerResolution_InitSession(&timersession);
	Sys_TimerResolution_RequestMinimum(&timersession);

	for (i = 0; i < queue->items; i++) {
		if (!queue->data[i].done) {
			struct sockaddr_storage addr_to;
			netadr_t netadr;

			// Validate nodeid
			if (queue->data[i].nodeid < 0 || queue->data[i].nodeid >= ping_nodes_count) {
				Com_DPrintf("SB_PingTree_SendQueryThread: invalid nodeid %d\n", queue->data[i].nodeid);
				continue;
			}

			netadr = SB_NodeNetadr_Get(queue->data[i].nodeid);

			NetadrToSockadr(&netadr, &addr_to);
			ret = sendto(queue->data[i].sock,
				PROXY_PINGLIST_QUERY, PROXY_PINGLIST_QUERY_LEN, 0,
				(struct sockaddr *) &addr_to, sizeof (struct sockaddr));
			if (ret < 0) {
				Com_DPrintf("SB_PingTree_SendQueryThread sendto returned %d\n", ret);
			}
			Sys_MSleep(interval_ms);
		}

		if (queue->allrecved) break;
	}

	Sys_TimerResolution_Clear(&timersession);

	queue->sending_done = true;

	return 0;
}

// Version 1 readers have a fixed-size route graph.
#define PROXY_SERIALIZE_FILE_VERSION 2
#define PROXY_SERIALIZE_LEGACY_FILE_VERSION 1

// Keep the original IPv4 cache layout independent of netadr_t.
typedef struct {
	netadrtype_t type;
	byte ip[4];
	unsigned short port;
} proxy_cache_addr_t;

void SB_Proxylist_Serialize_Start(FILE *f)
{
	int version = PROXY_SERIALIZE_FILE_VERSION;

	// header
	// - version
	fwrite(&version, sizeof(int), 1, f);
}

void SB_Proxylist_Serialize_Reply(FILE *f, netadr_t proxy, void *buf, size_t buflen)
{
	proxy_cache_addr_t cached = {0};

	cached.type = proxy.type;
	memcpy(cached.ip, proxy.ip, sizeof(cached.ip));
	cached.port = proxy.port;
	fwrite(&cached, sizeof(cached), 1, f);
	fwrite(&buflen, sizeof(size_t), 1, f);
	fwrite(buf, buflen, 1, f);
}

void SB_Proxylist_Serialize_End(FILE *f)
{
	proxy_cache_addr_t invalid = {.type = NA_INVALID};

	fwrite(&invalid, sizeof(invalid), 1, f);
}

static qbool SB_PingTree_RecvQuery(proxy_request_queue *queue, FILE *f)
{
	qbool last_cycle = false;
	fd_set recvset;
	int maxsock = 0;
	int i, ret;
	struct timeval timeout;
	qbool allrecved = false;

	timeout.tv_sec = 0;
	timeout.tv_usec = sb_proxtimeout.integer * 1000;

	for (;;) {
		if (queue->sending_done) {
			last_cycle = true;
		}
		
		allrecved = true;
		FD_ZERO(&recvset);
		for (i = 0; i < queue->items; i++) {
			if (!queue->data[i].done) {
				socket_t sock = queue->data[i].sock;
				FD_SET(sock, &recvset);
#ifndef _WIN32
				if (sock > maxsock) {
					maxsock = sock;
				}
#endif
				allrecved = false;
			}
		}
		if (allrecved) {
			queue->allrecved = true;
			break;
		}

		ret = select((maxsock + 1), &recvset, NULL, NULL, &timeout);

		if (ret == 0 && last_cycle == true) {
			break; // ret = 0 means we got timeout
		}

		if (ret == 0) {
			continue; // not all proxies were queried yet
		}

		if (ret < 0) {
			Com_DPrintf("select returned %d\n", ret);
			break;
		}

		for (i = 0; i < queue->items; i++) {
			if (!queue->data[i].done && FD_ISSET(queue->data[i].sock, &recvset)) {
				byte buf[PROXY_REPLY_BUFFER_SIZE];
				struct sockaddr_storage addr_from;
				socklen_t addr_from_len = sizeof(struct sockaddr_in);

				ret = recvfrom(queue->data[i].sock, (char *) buf, PROXY_REPLY_BUFFER_SIZE, 0, (struct sockaddr *) &addr_from, &addr_from_len);
				if (ret == -1) {
					Com_DPrintf("SB_PingTree_RecvQuery recvfrom failed\n");
					continue;
				}

				if (strncmp("\xff\xff\xff\xffn", (char *) buf, 5) == 0) {
					nodeid_t id = queue->data[i].nodeid;
					queue->data[i].done = true;
					ping_nodes[id].nlist_start = ping_neighbours_count;
					if (f && ret > 5)
							SB_Proxylist_Serialize_Reply(f, SB_NodeNetadr_Get(id), buf+5, ret-5);
					SB_Proxy_ParseReply(buf+5, ret-5, SB_PingTree_AddProxyPing);
					ping_nodes[id].nlist_end = ping_neighbours_count;
				}
				else {
					Com_DPrintf("Invalid reply received\n");
				}
			}
		}
	}

	return allrecved;
}

static void SB_PingTree_ScanProxies(void)
{
	int i;
	proxy_request_queue *queue = NULL;
	size_t request = 0;
	FILE *f = NULL;

	// Allocate queue on heap
	queue = (proxy_request_queue *) Q_malloc(sizeof(proxy_request_queue));
	if (!queue) {
		Com_Printf("Failed to allocate memory for proxy request queue\n");
		return;
	}

	// Initialize queue fields
	queue->data = NULL;
	queue->items = 0;
	queue->sending_done = false;
	queue->allrecved = false;

	for (i = 0; i < ping_nodes_count; i++) {
		if (ping_nodes[i].proxy) {
			queue->items++;
		}
	}

	if (!queue->items) {
		Q_free(queue);
		return;
	}

	queue->data = (proxy_query_request_t *) Q_malloc(sizeof(proxy_query_request_t) * queue->items);
	if (!queue->data) {
		Com_Printf("Failed to allocate memory for proxy request data\n");
		Q_free(queue);
		return;
	}

	for (i = 0; i < ping_nodes_count; i++) {
		if (ping_nodes[i].proxy) {
			queue->data[request].done = false;
			queue->data[request].nodeid = i;
			queue->data[request].sock = UDP_OpenSocket(PORT_ANY);
			request++;
		}
	}

	if (sb_listcache.value) {
		char prx_data_path[MAX_OSPATH] = {0};

		snprintf(&prx_data_path[0], sizeof(prx_data_path), "%s/%s", com_homedir, "proxies_data");
		f = fopen(prx_data_path, "wb");
		if (f)
			SB_Proxylist_Serialize_Start(f);
	}

	for (i = 0; i < sb_proxretries.integer; i++) {
		queue->sending_done = false;
		if (Sys_CreateDetachedThread(SB_PingTree_SendQueryThread, (void *) queue) < 0) {
			Com_Printf("Failed to create SB_PingTree_SendQueryThread thread\n");
			// If thread creation fails, don't continue with this retry
			continue;
		}
		SB_PingTree_RecvQuery(queue, f);
		
		// Wait for the sending thread to complete before next retry
		while (!queue->sending_done) {
			Sys_MSleep(10);
		}
		
		if (queue->allrecved) {
			break;
		}
	}

	if (f) {
		SB_Proxylist_Serialize_End(f);
		fclose(f);
	}

	for (i = 0; i < queue->items; i++) {
		closesocket(queue->data[i].sock);
	}

	Q_free(queue->data);
	Q_free(queue);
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

int SB_Proxylist_Unserialize(FILE *f)
{
	int version, count = 0;

	if (fread(&version, sizeof(int), 1, f) != 1)
		return -1;
	if (version != PROXY_SERIALIZE_FILE_VERSION && version != PROXY_SERIALIZE_LEGACY_FILE_VERSION)
		return -1;

	while (!ferror(f) && !feof(f)) {
		proxy_cache_addr_t cached;
		netadr_t proxy = {0};
		size_t buflen;
		byte buf[PROXY_REPLY_BUFFER_SIZE];
		nodeid_t id;

		if (fread(&cached, sizeof(cached), 1, f) != 1)
			return -3;

		if (cached.type == NA_INVALID)
			break;
		if (cached.type != NA_IP)
			return -3;
		proxy.type = cached.type;
		memcpy(proxy.ip, cached.ip, sizeof(proxy.ip));
		proxy.port = cached.port;

		if (fread(&buflen, sizeof(size_t), 1, f) != 1)
			return -3;
		if (buflen > PROXY_REPLY_BUFFER_SIZE)
			return -3;
		if (fread(buf, buflen, 1, f) != 1)
			return -3;

		id = SB_PingTree_FindAddress(&proxy);
		if (id == INVALID_NODE || !ping_nodes[id].proxy)
			continue;

		ping_nodes[id].nlist_start = ping_neighbours_count;
		SB_Proxy_ParseReply(buf, buflen, SB_PingTree_AddProxyPing);
		ping_nodes[id].nlist_end = ping_neighbours_count;

		count++;
	}

	return count;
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
