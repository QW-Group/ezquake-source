/*
Copyright (C) 1996-1997 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.


*/
// net.c

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE // struct in6_pktinfo
#endif
#if defined(__APPLE__) && !defined(__APPLE_USE_RFC_3542)
#define __APPLE_USE_RFC_3542 // IPV6_RECVPKTINFO
#endif

#ifdef SERVERONLY
#include "qwsvdef.h"
#else
#include "quakedef.h"
#include "server.h"
#endif

#ifndef SERVERONLY
#include "utils.h"
#endif
#define MAX_STRINGS 16
#define NET_ADDRSTRLEN (INET6_ADDRSTRLEN + sizeof("%4294967295") + sizeof("[]:65535"))

static socket_t udp6_sockets[] = {INVALID_SOCKET, INVALID_SOCKET};
static qbool udp6_server_pktinfo;

#ifdef _WIN32
#include <mswsock.h>

static LPFN_WSARECVMSG net_wsarecvmsg;
WSADATA winsockdata;
#define EZ_TCP_WOULDBLOCK (WSAEWOULDBLOCK)
#else
#define EZ_TCP_WOULDBLOCK (EINPROGRESS)
#endif


#ifndef SERVERONLY
netadr_t	net_local_cl_ipadr;

static void cl_net_clientport_changed(cvar_t* var, char* value, qbool* cancel);
static cvar_t cl_net_clientport = { "cl_net_clientport", "27001", CVAR_AUTO, cl_net_clientport_changed };  // Was PORT_CLIENT in protocol.h

typedef struct {
	int port;
	double rtt;
} portpingprobe_t;

typedef struct {
	int thread_id;
	int num_ports;
	struct sockaddr_in *addr;
	portpingprobe_t *results;
} portpingprobe_worker_args_t;

typedef struct {
	char *target_addr;
	char *original_addr;
} portpingprobe_orchestrator_args_t;

static SDL_atomic_t portpingprobe_status;
static SDL_atomic_t portpingprobe_progress;

static void cl_portpingprobe_probes_changed(cvar_t *var, char *val, qbool *cancel);
static void cl_portpingprobe_port_probes_changed(cvar_t *var, char *val, qbool *cancel);
static cvar_t cl_portpingprobe_probes      = {"cl_portpingprobe_probes", "500", 0, cl_portpingprobe_probes_changed};
static cvar_t cl_portpingprobe_port_probes = {"cl_portpingprobe_port_probes", "1", 0, cl_portpingprobe_port_probes_changed};
static cvar_t cl_portpingprobe_enable      = {"cl_portpingprobe_enable", "0"};
static cvar_t cl_portpingprobe_delay       = {"cl_portpingprobe_delay",  "0"};

static double NET_PortPing(const struct sockaddr_in *srv_adr, const int probe_port);
static int NET_PortPingProbeWorker(void *data);
static SDL_Thread **NET_PortPingProbeInitWorkers(struct sockaddr_in *addr, int num_threads, portpingprobe_t *results);
static int NET_PortPingProbeOrchestrator(void *data);

#endif

#define MIN_TCP_TIMEOUT  500
#define MAX_TCP_TIMEOUT 5000
static cvar_t net_tcp_timeout = { "net_tcp_timeout", "2000" };

#ifndef CLIENTONLY
netadr_t	net_local_sv_ipadr;
static socket_t tcp_listeners[NET_TCP_LISTENERS] = {INVALID_SOCKET, INVALID_SOCKET};

cvar_t		sv_local_addr = {"sv_local_addr", "", CVAR_ROM};
#endif

netadr_t	net_from;
sizebuf_t	net_message;

static byte net_message_buffer[MSG_BUF_SIZE];

#ifdef EZQUAKE_CMDLINE_PARAMS_H
#define NET_IP_ARGUMENT cmdline_param_net_ipaddress
#define NET_SERVER_PORT_ARGUMENT cmdline_param_net_serverport
#else
#define NET_IP_ARGUMENT "-ip"
#define NET_SERVER_PORT_ARGUMENT "-port"
#endif

// forward definition.
qbool NET_GetPacketEx (netsrc_t netsrc, qbool delay);
void NET_SendPacketEx (netsrc_t netsrc, int length, void *data, netadr_t to, qbool delay);

#ifdef SERVERONLY
#define TCP_LISTEN_BACKLOG 2
#else
#define TCP_LISTEN_BACKLOG 1
#endif

//=============================================================================
//
// LOOPBACK defs.
//

#define MAX_LOOPBACK 4 // must be a power of two

typedef struct {
	byte	data[MAX_UDP_PACKET];
	int		datalen;
} loopmsg_t;

typedef struct {
	loopmsg_t	msgs[MAX_LOOPBACK];
	unsigned int	get, send;
} loopback_t;

loopback_t	loopbacks[2];

//=============================================================================
//
// Delayed packets, CLIENT ONLY.
//

#ifndef SERVERONLY

typedef struct packet_queue_s {
	cl_delayed_packet_t packets[CL_MAX_DELAYED_PACKETS];
	int head;
	int tail;
	qbool outgoing;
} packet_queue_t;

static packet_queue_t delay_queue_get;
static packet_queue_t delay_queue_send;

static inline void NET_PacketQueueSetNextIndex(int* index)
{
	*index = (*index + 1) % CL_MAX_DELAYED_PACKETS;
}

static qbool NET_PacketQueueRemove(packet_queue_t* queue, sizebuf_t* buffer, netadr_t* from_address)
{
	cl_delayed_packet_t* next = &queue->packets[queue->head];
	double time;

	// Empty queue
	if (!next->time) {
		return false;
	}

	// Not time yet
	time = Sys_DoubleTime();
	if (next->time > time) {
		return false;
	}

	SZ_Clear(buffer);
	SZ_Write(buffer, next->data, next->length);
	*from_address = next->addr;
	next->time = 0;

	NET_PacketQueueSetNextIndex(&queue->head);
	return true;
}

static qbool NET_PacketQueueAdd(packet_queue_t* queue, byte* data, int size, netadr_t addr)
{
	cl_delayed_packet_t* next = &queue->packets[queue->tail];
	float deviation = 0;
	float ms_delay;

	if (cl_delay_packet_dev.integer) {
		deviation = f_rnd(-bound(0, cl_delay_packet_dev.integer, CL_MAX_PACKET_DELAY_DEVIATION), bound(0, cl_delay_packet_dev.integer, CL_MAX_PACKET_DELAY_DEVIATION));
	}

	// If buffer is full, can't prevent packet loss - drop this packet
	if (next->time && queue->head == queue->tail) {
		return false;
	}

	// calculate delay based on settings
	if (cls.state != ca_active) {
		// not yet connected, go as fast as possible
		ms_delay = 0;
	}
	else if (cl_delay_packet_target.integer && *(int*)data != -1) {
		if (!queue->outgoing) {
			// dynamically change delay to target a particular latency
			int sequence_ack;
			int sequencemod;
			double expected_latency;

			MSG_BeginReading();
			MSG_ReadLong(); // sequence =
			sequence_ack = MSG_ReadLong();
			sequence_ack &= ~(1u << 31);

			sequencemod = sequence_ack & UPDATE_MASK;
			expected_latency = (cls.realtime - cl.frames[sequencemod].senttime) * 1000.0;

			ms_delay = max(0, cl_delay_packet_target.value - expected_latency + deviation);
		}
		else {
			// push some of the delay onto outgoing
			ms_delay = cls.latency / 2;
		}
	}
	else {
		// delay by constant amount
		ms_delay = bound(0, 0.5 * cl_delay_packet.integer + deviation, CL_MAX_PACKET_DELAY);
	}

	memmove(next->data, data, size);
	next->length = size;
	next->addr = addr;
	next->time = Sys_DoubleTime() + 0.001 * ms_delay;

	NET_PacketQueueSetNextIndex(&queue->tail);
	return true;
}

static cl_delayed_packet_t* NET_PacketQueuePeek(packet_queue_t* queue)
{
	cl_delayed_packet_t* next = &queue->packets[queue->head];

	// Empty queue
	if (!next->time)
		return NULL;

	return next;
}

static void NET_PacketQueueAdvance(packet_queue_t* queue)
{
	cl_delayed_packet_t* head = NET_PacketQueuePeek(queue);

	if (head != NULL)
	{
		head->time = 0;

		NET_PacketQueueSetNextIndex(&queue->head);
	}
}

#endif

//=============================================================================
//
// Geters.
//
#ifndef CLIENTONLY
int NET_UDPSVPort (void)
{
	return ntohs(net_local_sv_ipadr.port);
}
#endif

static socket_t NET_GetIPv4Socket(netsrc_t netsrc)
{
	if (netsrc == NS_SERVER)
	{
#ifdef CLIENTONLY
		Sys_Error("NET_GetPacket: Bad netsrc");
		return INVALID_SOCKET;
#else
		return svs.socketip;
#endif
	}
	else
	{
#ifdef SERVERONLY
		Sys_Error("NET_GetPacket: Bad netsrc");
		return INVALID_SOCKET;
#else
		return cls.socketip;
#endif
	}
}

//=============================================================================
//
// Converters.
//

socklen_t NetadrToSockadr (const netadr_t *a, struct sockaddr_storage *s)
{
	memset(s, 0, sizeof(*s));
	if (a->type == NA_IPV6) {
		struct sockaddr_in6 *addr = (struct sockaddr_in6 *)s;

		addr->sin6_family = AF_INET6;
		addr->sin6_port = a->port;
		addr->sin6_scope_id = a->scope_id;
		memcpy(&addr->sin6_addr, a->ip6, sizeof(a->ip6));
		return sizeof(*addr);
	}

	struct sockaddr_in *addr = (struct sockaddr_in *)s;
	addr->sin_family = AF_INET;
	addr->sin_port = a->port;
	memcpy(&addr->sin_addr, a->ip, sizeof(a->ip));
	return sizeof(*addr);
}

void SockadrToNetadr (const struct sockaddr_storage *s, netadr_t *a)
{
	memset(a, 0, sizeof(*a));
	if (s->ss_family == AF_INET) {
		const struct sockaddr_in *addr = (const struct sockaddr_in *)s;

		a->type = NA_IP;
		a->port = addr->sin_port;
		memcpy(a->ip, &addr->sin_addr, sizeof(a->ip));
	}
	else if (s->ss_family == AF_INET6) {
		const struct sockaddr_in6 *addr = (const struct sockaddr_in6 *)s;

		a->port = addr->sin6_port;
		if (IN6_IS_ADDR_V4MAPPED(&addr->sin6_addr)) {
			a->type = NA_IP;
			memcpy(a->ip, addr->sin6_addr.s6_addr + 12, sizeof(a->ip));
		}
		else {
			a->type = NA_IPV6;
			a->scope_id = addr->sin6_scope_id;
			memcpy(a->ip6, &addr->sin6_addr, sizeof(a->ip6));
		}
	}
}

//=============================================================================
//
// Comparators.
//

qbool NET_CompareBaseAdr (const netadr_t a, const netadr_t b)
{
	if (a.type != b.type) {
		return false;
	}
	if (a.type == NA_LOOPBACK) {
		return true;
	}
	if (a.type == NA_IPV6) {
		return a.scope_id == b.scope_id && memcmp(a.ip6, b.ip6, sizeof(a.ip6)) == 0;
	}
	return memcmp(a.ip, b.ip, sizeof(a.ip)) == 0;
}

qbool NET_CompareAdr (const netadr_t a, const netadr_t b)
{
	return (a.type == NA_LOOPBACK || a.port == b.port) && NET_CompareBaseAdr(a, b);
}

qbool NET_AdrInList(netadr_t adr, const netadr_t *list, int count)
{
	int i;

	for (i = 0; i < count; i++) {
		if (NET_CompareAdr(adr, list[i]))
			return true;
	}
	return false;
}

//=============================================================================
//
// Address formatting and resolution.
//

#ifdef _MSC_VER
#define NET_THREAD_LOCAL __declspec(thread)
#else
#define NET_THREAD_LOCAL _Thread_local
#endif

char *NET_BaseAdrToString (const netadr_t a)
{
	static NET_THREAD_LOCAL char s[MAX_STRINGS][NET_ADDRSTRLEN];
	static NET_THREAD_LOCAL int idx;
	char *text = s[idx++];

	if (idx == MAX_STRINGS) {
		idx = 0;
	}
	if (a.type == NA_LOOPBACK) {
		return "loopback";
	}
	if (a.type == NA_IPV6) {
		char ip[INET6_ADDRSTRLEN];

		if (!inet_ntop(AF_INET6, a.ip6, ip, sizeof(ip))) {
			return "";
		}
		if (a.scope_id) {
			snprintf(text, sizeof(s[0]), "%s%%%u", ip, a.scope_id);
		}
		else {
			strlcpy(text, ip, sizeof(s[0]));
		}
	}
	else {
		snprintf(text, sizeof(s[0]), "%u.%u.%u.%u", a.ip[0], a.ip[1], a.ip[2], a.ip[3]);
	}
	return text;
}

char *NET_AdrToString (const netadr_t a)
{
	static NET_THREAD_LOCAL char s[MAX_STRINGS][NET_ADDRSTRLEN];
	static NET_THREAD_LOCAL int idx;
	char *text = s[idx++];
	const char *ip = NET_BaseAdrToString(a);

	if (idx == MAX_STRINGS) {
		idx = 0;
	}
	if (a.type == NA_LOOPBACK) {
		return "loopback";
	}
	snprintf(text, sizeof(s[0]), a.type == NA_IPV6 ? "[%s]:%u" : "%s:%u", ip, ntohs(a.port));
	return text;
}

static int NET_ResolveAddresses(const char *s, netadr_t *out, int capacity, int family, int socktype, int flags)
{
	char host[256];
	size_t length;
	char *address = host;
	char *port = NULL;
	char *split;
	struct addrinfo hints = {0}, *results;
	const struct addrinfo *result;
	const netadrtype_t types[] = {NA_IP, NA_IPV6};
	size_t pass;
	int count = 0;

	length = strlcpy(host, s, sizeof(host));
	if (length >= sizeof(host)) {
		return 0;
	}
	// Server list files may have CRLF line endings.
	while (length && isspace((unsigned char)host[length - 1])) {
		host[--length] = 0;
	}

	if (host[0] == '[') {
		split = strchr(host, ']');
		if (!split || (split[1] && split[1] != ':') || family == AF_INET) {
			return 0;
		}
		*split = 0;
		address++;
		port = split[1] ? split + 2 : NULL;
		flags |= AI_NUMERICHOST;
	}
	else if ((split = strchr(host, ':')) && !strchr(split + 1, ':')) {
		*split = 0;
		port = split + 1;
	}

	if (!*address || (port && (!*port || strspn(port, "0123456789") != strlen(port) ||
	                         strtoul(port, NULL, 10) > 65535))) {
		return 0;
	}

	hints.ai_family = family;
	hints.ai_socktype = socktype;
	hints.ai_flags = AI_NUMERICSERV | flags;
	if (getaddrinfo(address, port, &hints, &results)) {
		return 0;
	}

	// Keep IPv4 preferred for callers that ask for just one address.
	for (pass = 0; pass < sizeof(types) / sizeof(types[0]) && count < capacity; pass++) {
		for (result = results; result && count < capacity; result = result->ai_next) {
			struct sockaddr_storage storage = {0};
			netadr_t adr;

			if ((result->ai_family != AF_INET && result->ai_family != AF_INET6) ||
			    result->ai_addrlen > sizeof(storage)) {
				continue;
			}
			memcpy(&storage, result->ai_addr, result->ai_addrlen);
			SockadrToNetadr(&storage, &adr);
			if (adr.type == types[pass] && !NET_AdrInList(adr, out, count))
				out[count++] = adr;
		}
	}
	freeaddrinfo(results);
	return count;
}

static qbool NET_ResolveAddress(const char *s, netadr_t *a, int family, int socktype)
{
#ifndef SERVERONLY
	if (!strcmp(s, "local")) {
		*a = (netadr_t){.type = NA_LOOPBACK};
		return true;
	}
#endif
	return NET_ResolveAddresses(s, a, 1, family, socktype, 0) != 0;
}

int NET_StringToAdrList(const char *s, netadr_t *out, int capacity)
{
	return NET_ResolveAddresses(s, out, capacity, AF_UNSPEC, SOCK_DGRAM, 0);
}

qbool NET_StringToAdr(const char *s, netadr_t *a)
{
	return NET_ResolveAddress(s, a, AF_INET, SOCK_DGRAM);
}

qbool NET_StringToUDPAdr(const char *s, netadr_t *a)
{
	return NET_ResolveAddress(s, a, AF_UNSPEC, SOCK_DGRAM);
}

qbool NET_StringToTCPAdr(const char *s, netadr_t *a)
{
	return NET_ResolveAddress(s, a, AF_UNSPEC, SOCK_STREAM);
}

qbool NET_ParseNumericAdr(const char *s, netadr_t *a)
{
	return NET_ResolveAddresses(s, a, 1, AF_UNSPEC, SOCK_DGRAM, AI_NUMERICHOST) != 0;
}

#ifndef SERVERONLY
qbool NET_StringToGameAdr(const char *s, netadr_t *a)
{
	int family = udp6_sockets[NS_CLIENT] == INVALID_SOCKET ? AF_INET : AF_UNSPEC;

	return NET_ResolveAddress(s, a, family, SOCK_DGRAM);
}
#endif

/*
=============================================================================
LOOPBACK BUFFERS FOR LOCAL PLAYER
=============================================================================
*/

qbool NET_GetLoopPacket (netsrc_t netsrc, netadr_t *from, sizebuf_t *message)
{
	int i;
	loopback_t *loop;

	loop = &loopbacks[netsrc];

	if (loop->send - loop->get > MAX_LOOPBACK)
		loop->get = loop->send - MAX_LOOPBACK;

	if (loop->get >= loop->send)
		return false;

	i = loop->get & (MAX_LOOPBACK-1);
	loop->get++;

	if (message->maxsize < loop->msgs[i].datalen)
		Sys_Error("NET_SendLoopPacket: Loopback buffer was too big");

	memcpy (message->data, loop->msgs[i].data, loop->msgs[i].datalen);
	message->cursize = loop->msgs[i].datalen;
	memset (from, 0, sizeof(*from));
	from->type = NA_LOOPBACK;
	return true;
}

void NET_SendLoopPacket (netsrc_t netsrc, int length, void *data, netadr_t to)
{
	int i;
	loopback_t *loop;

	loop = &loopbacks[netsrc ^ 1];

	i = loop->send & (MAX_LOOPBACK - 1);
	loop->send++;

	if (length > (int) sizeof(loop->msgs[i].data))
		Sys_Error ("NET_SendLoopPacket: length > %d", (int) sizeof(loop->msgs[i].data));

	memcpy (loop->msgs[i].data, data, length);
	loop->msgs[i].datalen = length;
}

void NET_ClearLoopback (void)
{
	loopbacks[0].send = loopbacks[0].get = 0;
	loopbacks[1].send = loopbacks[1].get = 0;
}

#ifndef CLIENTONLY
//=============================================================================
//
// SV TCP connection.
//

// allocate, may link it in, if requested
svtcpstream_t *sv_tcp_connection_new(socket_t sock, netadr_t from, char *buf, int buf_len, qbool link)
{
	svtcpstream_t *st = NULL;

	st = Q_malloc(sizeof(svtcpstream_t));
	st->waitingforprotocolconfirmation = true;
	st->socketnum = sock;
	st->remoteaddr = from;
	if (buf_len > 0 && buf_len < sizeof(st->inbuffer))
	{
		memmove(st->inbuffer, buf, buf_len);
		st->inlen = buf_len;
	}
	else
		st->drop = true; // yeah, funny

	// link it in if requested
	if (link)
	{
		st->next = svs.tcpstreams;
		svs.tcpstreams = st;
	}

	return st;
}

// free data, may unlink it out if requested
static void sv_tcp_connection_free(svtcpstream_t *drop, qbool unlink)
{
	if (!drop)
		return; // someone kidding us

	// unlink if requested
	if (unlink)
	{
		if (svs.tcpstreams == drop)
		{
			svs.tcpstreams = svs.tcpstreams->next;
		}
		else
		{
			svtcpstream_t *st = NULL;

			for (st = svs.tcpstreams; st; st = st->next)
			{
				if (st->next == drop)
				{
					st->next = st->next->next;
					break;
				}
			}
		}
	}

	// well, think socket may be zero, but most of the time zero is stdin fd, so better not close it
	if (drop->socketnum && drop->socketnum != INVALID_SOCKET)
		closesocket(drop->socketnum);

	Q_free(drop);
}

int sv_tcp_connection_count(void)
{
	svtcpstream_t *st = NULL;
	int cnt = 0;

	for (st = svs.tcpstreams; st; st = st->next)
		cnt++;

	return cnt;
}
#endif

//=============================================================================

#ifdef _WIN32
typedef WSACMSGHDR net_cmsghdr_t;
#define NET_CMSG_LEN WSA_CMSG_LEN
#define NET_CMSG_SPACE WSA_CMSG_SPACE
#define NET_CMSG_FIRSTHDR WSA_CMSG_FIRSTHDR
#define NET_CMSG_NXTHDR WSA_CMSG_NXTHDR
#define NET_CMSG_DATA WSA_CMSG_DATA
#else
typedef struct cmsghdr net_cmsghdr_t;
#define NET_CMSG_LEN CMSG_LEN
#define NET_CMSG_SPACE CMSG_SPACE
#define NET_CMSG_FIRSTHDR CMSG_FIRSTHDR
#define NET_CMSG_NXTHDR CMSG_NXTHDR
#define NET_CMSG_DATA CMSG_DATA
#endif

typedef union {
	net_cmsghdr_t alignment;
	unsigned char data[NET_CMSG_SPACE(sizeof(struct in6_pktinfo))];
} net_pktinfo_control_t;

static int NET_RecvIPv6Packet(socket_t socket, sizebuf_t *message, struct sockaddr_storage *from,
                             struct in6_pktinfo *pktinfo)
{
	net_pktinfo_control_t control;
	net_cmsghdr_t *cmsg;
	int received;
	int flags;
#ifdef _WIN32
	WSABUF payload = { (ULONG)message->maxsize, (char *)message->data };
	WSAMSG msg = {0};
	DWORD bytes;

	msg.name = (struct sockaddr *)from;
	msg.namelen = sizeof(*from);
	msg.lpBuffers = &payload;
	msg.dwBufferCount = 1;
	msg.Control.buf = (char *)control.data;
	msg.Control.len = sizeof(control.data);
	if (net_wsarecvmsg(socket, &msg, &bytes, NULL, NULL) == SOCKET_ERROR) {
		return SOCKET_ERROR;
	}
	received = (int)bytes;
	flags = (int)msg.dwFlags;
#else
	struct iovec payload = { message->data, (size_t)message->maxsize };
	struct msghdr msg = {0};

	msg.msg_name = from;
	msg.msg_namelen = sizeof(*from);
	msg.msg_iov = &payload;
	msg.msg_iovlen = 1;
	msg.msg_control = control.data;
	msg.msg_controllen = sizeof(control.data);
	received = (int)recvmsg(socket, &msg, 0);
	if (received == SOCKET_ERROR) {
		return SOCKET_ERROR;
	}
	flags = msg.msg_flags;
#endif

	if (!(flags & MSG_CTRUNC)) {
		for (cmsg = NET_CMSG_FIRSTHDR(&msg); cmsg; cmsg = NET_CMSG_NXTHDR(&msg, cmsg)) {
			if (cmsg->cmsg_level == IPPROTO_IPV6 && cmsg->cmsg_type == IPV6_PKTINFO &&
			    cmsg->cmsg_len >= NET_CMSG_LEN(sizeof(*pktinfo))) {
				memcpy(pktinfo, NET_CMSG_DATA(cmsg), sizeof(*pktinfo));
				break;
			}
		}
	}
	return received;
}

static qbool NET_ReadUDPPacket (socket_t socket, netadr_t *from_adr, sizebuf_t *message)
{
	int ret, err;
	struct sockaddr_storage from = {0};
	struct in6_pktinfo pktinfo = {0};

	if (socket == INVALID_SOCKET)
		return false;

	if (udp6_server_pktinfo && socket == udp6_sockets[NS_SERVER]) {
		ret = NET_RecvIPv6Packet(socket, message, &from, &pktinfo);
	}
	else {
		socklen_t fromlen = sizeof(from);

		ret = recvfrom(socket, (char *)message->data, message->maxsize, 0, (struct sockaddr *)&from, &fromlen);
	}
	SockadrToNetadr (&from, from_adr);

	if (ret == -1)
	{
		err = qerrno;

		if (err == EWOULDBLOCK)
			return false; // common error, does not spam in logs.

		if (err == EMSGSIZE)
		{
			Con_DPrintf ("Warning: Oversize packet from %s\n", NET_AdrToString (*from_adr));
			return false;
		}

		if (err == ECONNABORTED || err == ECONNRESET)
		{
			Con_DPrintf ("Connection lost or aborted\n");
			return false;
		}

		Con_Printf ("NET_GetPacket: UDP receive failed: (%i): %s\n", err, strerror(err));
		return false;
	}

	if (ret >= message->maxsize)
	{
		Con_Printf ("Oversize packet from %s\n", NET_AdrToString (*from_adr));
		return false;
	}

	if (from_adr->type == NA_IPV6 && pktinfo.ipi6_ifindex && !IN6_IS_ADDR_MULTICAST(&pktinfo.ipi6_addr)) {
		// Copy the reply source with the peer address, including when it is saved in a netchan.
		from_adr->reply_ip6 = pktinfo.ipi6_addr;
		from_adr->reply_ifindex = pktinfo.ipi6_ifindex;
	}
	message->cursize = ret;

	return ret;
}

static qbool NET_GetUDPPacket (netsrc_t netsrc, netadr_t *from, sizebuf_t *message)
{
	static qbool prefer_ipv6[2];
	socket_t ipv4 = NET_GetIPv4Socket(netsrc);
	socket_t ipv6 = udp6_sockets[netsrc];

	if (ipv6 == INVALID_SOCKET) {
		return NET_ReadUDPPacket(ipv4, from, message);
	}
	if (NET_ReadUDPPacket(prefer_ipv6[netsrc] ? ipv6 : ipv4, from, message)) {
		prefer_ipv6[netsrc] = !prefer_ipv6[netsrc];
		return true;
	}
	return NET_ReadUDPPacket(prefer_ipv6[netsrc] ? ipv4 : ipv6, from, message);
}

#ifndef SERVERONLY
qbool NET_GetTCPPacket_CL (netsrc_t netsrc, netadr_t *from, sizebuf_t *message)
{
	int ret, err;

	if (netsrc != NS_CLIENT || cls.sockettcp == INVALID_SOCKET)
		return false;

	ret = recv(cls.sockettcp, (char *) cls.tcpinbuffer + cls.tcpinlen, sizeof(cls.tcpinbuffer) - cls.tcpinlen, 0);

	// FIXME: should we check for ret == 0  for disconnect ???

	if (ret == -1)
	{
		err = qerrno;

		if (err == EWOULDBLOCK)
		{
			ret = 0; // hint for code below that it was not cricial error.
		}
		else if (err == ECONNABORTED || err == ECONNRESET)
		{
			Con_Printf ("Connection lost or aborted\n"); //server died/connection lost.
		}
		else
		{
			Con_Printf ("NET_GetPacket: Error (%i): %s\n", err, strerror(err));
		}

		if (ret)
		{
			// error detected, close socket then.
			closesocket(cls.sockettcp);
			cls.sockettcp = INVALID_SOCKET;
			return false;
		}
	}

	cls.tcpinlen += ret;

	if (cls.tcpinlen < 2)
		return false;

	message->cursize = BigShort(*(short*)cls.tcpinbuffer);
	if (message->cursize >= message->maxsize)
	{
		closesocket(cls.sockettcp);
		cls.sockettcp = INVALID_SOCKET;
		Con_Printf ("Warning: Oversize packet from %s\n", NET_AdrToString (cls.sockettcpdest));
		return false;
	}

	if (message->cursize + 2 > cls.tcpinlen)
	{
		//not enough buffered to read a packet out of it.
		return false;
	}

	memcpy(message->data, cls.tcpinbuffer + 2, message->cursize);
	memmove(cls.tcpinbuffer, cls.tcpinbuffer + message->cursize + 2, cls.tcpinlen - (message->cursize + 2));
	cls.tcpinlen -= message->cursize + 2;

	*from = cls.sockettcpdest;

	return true;
}
#endif

#ifndef CLIENTONLY
qbool NET_GetTCPPacket_SV (netsrc_t netsrc, netadr_t *from, sizebuf_t *message)
{
	int ret;
	float timeval = Sys_DoubleTime();
	svtcpstream_t *st = NULL, *next = NULL;

	if (netsrc != NS_SERVER)
		return false;

	for (st = svs.tcpstreams; st; st = next)
	{
		next = st->next;

		*from = st->remoteaddr;

		if (st->socketnum == INVALID_SOCKET || st->drop)
		{
			sv_tcp_connection_free(st, true); // free and unlink
			continue;
		}

		//due to the above checks about invalid sockets, the socket is always open for st below.

		// check for client timeout
		if (st->timeouttime < timeval)
		{
			st->drop = true;
			continue;
		}

		ret = recv(st->socketnum, st->inbuffer+st->inlen, sizeof(st->inbuffer)-st->inlen, 0);
		if (ret == 0)
		{
			// connection closed
			st->drop = true;
			continue;
		}
		else if (ret == -1)
		{
			int err = qerrno;

			if (err == EWOULDBLOCK)
			{
				ret = 0; // it's OK
			}
			else
			{
				if (err == ECONNABORTED || err == ECONNRESET)
				{
					Con_DPrintf ("Connection lost or aborted\n"); //server died/connection lost.
				}
				else
				{
					Con_DPrintf ("NET_GetPacket: Error (%i): %s\n", err, strerror(err));
				}

				st->drop = true;
				continue;
			}
		}
		else
		{
			// update timeout
			st->timeouttime = Sys_DoubleTime() + 10;
		}

		st->inlen += ret;

		if (st->waitingforprotocolconfirmation)
		{
			// not enough data
			if (st->inlen < 6)
				continue;

			if (strncmp(st->inbuffer, "qizmo\n", 6))
			{
				Con_Printf ("Unknown TCP client\n");
				st->drop = true;
				continue;
			}

			// remove leading 6 bytes
			memmove(st->inbuffer, st->inbuffer+6, st->inlen - (6));
			st->inlen -= 6;
			// confirmed
			st->waitingforprotocolconfirmation = false;
		}

		// need two bytes for packet len
		if (st->inlen < 2)
			continue;

		message->cursize = BigShort(*(short*)st->inbuffer);
		if (message->cursize < 0)
		{
			message->cursize = 0;
			Con_Printf ("Warning: malformed message from %s\n", NET_AdrToString (*from));
			st->drop = true;
			continue;
		}

		if (message->cursize >= message->maxsize)
		{
			Con_Printf ("Warning: Oversize packet from %s\n", NET_AdrToString (*from));
			st->drop = true;
			continue;
		}

		if (message->cursize + 2 > st->inlen)
		{
			//not enough buffered to read a packet out of it.
			continue;
		}

		memcpy(message->data, st->inbuffer + 2, message->cursize);
		memmove(st->inbuffer, st->inbuffer + message->cursize + 2, st->inlen - (message->cursize + 2));
		st->inlen -= message->cursize + 2;

		return true; // we got packet!
	}

	return false; // no packet received.
}
#endif

qbool NET_GetPacketEx (netsrc_t netsrc, qbool delay)
{
#ifndef SERVERONLY
	if (delay)
		return NET_PacketQueueRemove(&delay_queue_get, &net_message, &net_from);
#endif

#ifndef SERVERONLY
	if (NET_GetLoopPacket(netsrc, &net_from, &net_message))
		return true;
#endif

	if (NET_GetUDPPacket(netsrc, &net_from, &net_message))
		return true;

// TCPCONNECT -->
#ifndef SERVERONLY
	if (netsrc == NS_CLIENT && cls.sockettcp != INVALID_SOCKET && NET_GetTCPPacket_CL(netsrc, &net_from, &net_message))
		return true;
#endif

#ifndef CLIENTONLY
	if (netsrc == NS_SERVER && svs.tcpstreams && NET_GetTCPPacket_SV(netsrc, &net_from, &net_message))
		return true;
#endif
// <--TCPCONNECT

	return false;
}

qbool NET_GetPacket (netsrc_t netsrc)
{
#ifdef SERVERONLY
	qbool delay = false;
#else
	qbool delay = (netsrc == NS_CLIENT && (cl_delay_packet.integer || cl_delay_packet_target.integer));
#endif

	return NET_GetPacketEx (netsrc, delay);
}

//=============================================================================

#ifndef SERVERONLY
qbool NET_SendTCPPacket_CL (netsrc_t netsrc, int length, void *data, netadr_t to)
{
	unsigned short slen;

	if (netsrc != NS_CLIENT || cls.sockettcp == INVALID_SOCKET)
		return false;

	if (!NET_CompareAdr(to, cls.sockettcpdest))
		return false;

	// this goes to the server so send it via TCP.
	slen = BigShort((unsigned short)length);
	// FIXME: CHECK send() result, we use NON BLOCKIN MODE, FFS!
	send(cls.sockettcp, (char*)&slen, sizeof(slen), 0);
	send(cls.sockettcp, data, length, 0);

	return true;
}
#endif

#ifndef CLIENTONLY
qbool NET_SendTCPPacket_SV (netsrc_t netsrc, int length, void *data, netadr_t to)
{
	svtcpstream_t *st;

	if (netsrc != NS_SERVER)
		return false;

	for (st = svs.tcpstreams; st; st = st->next)
	{
		if (st->socketnum == INVALID_SOCKET)
			continue;

		if (NET_CompareAdr(to, st->remoteaddr))
		{
			int sent;
			unsigned short slen = BigShort((unsigned short)length);

			if (st->outlen + length + sizeof(slen) >= sizeof(st->outbuffer))
			{
				// not enough space, we overflowed
				break; // well, quake should resist to some packet lost.. so we just drop that packet.
			}

			// put data in buffer
			memmove(st->outbuffer + st->outlen, (char*)&slen, sizeof(slen));
			st->outlen += sizeof(slen);
			memmove(st->outbuffer + st->outlen, data, length);
			st->outlen += length;

			sent = send(st->socketnum, st->outbuffer, st->outlen, 0);

			if (sent == 0)
			{
				// think it's OK
			}
			else if (sent > 0) //we put some data through
			{ //move up the buffer
				st->outlen -= sent;
				memmove(st->outbuffer, st->outbuffer + sent, st->outlen);
			}
			else
			{ //error of some kind. would block or something
				if (qerrno != EWOULDBLOCK && qerrno != EAGAIN)
				{
					st->drop = true; // something cricial, drop than
				}
			}

			break;
		}
	}

	// 'st' will be not zero, if we found 'to' in 'svs.tcpstreams'.
	// That does not mean we actualy send packet, since there case of overflow, but who cares,
	// all is matter that we found such 'to' and tried to send packet.
	return !!st;
}
#endif

static int NET_SendIPv6Packet(socket_t socket, int length, void *data, struct sockaddr_storage *addr,
                              socklen_t addrlen, const netadr_t *to)
{
	net_pktinfo_control_t control = {0};
	net_cmsghdr_t *cmsg;
	struct in6_pktinfo pktinfo = {0};
#ifdef _WIN32
	WSABUF payload = { (ULONG)length, (char *)data };
	WSAMSG msg = {0};
	DWORD bytes;

	msg.name = (struct sockaddr *)addr;
	msg.namelen = addrlen;
	msg.lpBuffers = &payload;
	msg.dwBufferCount = 1;
	msg.Control.buf = (char *)control.data;
	msg.Control.len = sizeof(control.data);
#else
	struct iovec payload = { data, (size_t)length };
	struct msghdr msg = {0};

	msg.msg_name = addr;
	msg.msg_namelen = addrlen;
	msg.msg_iov = &payload;
	msg.msg_iovlen = 1;
	msg.msg_control = control.data;
	msg.msg_controllen = sizeof(control.data);
#endif

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = IPPROTO_IPV6;
	cmsg->cmsg_type = IPV6_PKTINFO;
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(pktinfo));
	pktinfo.ipi6_addr = to->reply_ip6;
	// A link-local source needs its zone. For global addresses let the routing table pick the interface.
	if (IN6_IS_ADDR_LINKLOCAL(&to->reply_ip6)) {
		pktinfo.ipi6_ifindex = to->reply_ifindex;
	}
	memcpy(NET_CMSG_DATA(cmsg), &pktinfo, sizeof(pktinfo));

#ifdef _WIN32
	if (WSASendMsg(socket, &msg, 0, &bytes, NULL, NULL) == SOCKET_ERROR) {
		return SOCKET_ERROR;
	}
	return (int)bytes;
#else
	return (int)sendmsg(socket, &msg, 0);
#endif
}

qbool NET_SendUDPPacket (netsrc_t netsrc, int length, void *data, netadr_t to)
{
	struct sockaddr_storage addr;
	socklen_t addrlen;
	int ret;
	socket_t socket = to.type == NA_IPV6 ? udp6_sockets[netsrc] : NET_GetIPv4Socket(netsrc);

	if (socket == INVALID_SOCKET)
		return false;

	addrlen = NetadrToSockadr(&to, &addr);
	if (netsrc == NS_SERVER && to.type == NA_IPV6 && to.reply_ifindex) {
		ret = NET_SendIPv6Packet(socket, length, data, &addr, addrlen, &to);
	}
	else {
		ret = sendto(socket, data, length, 0, (struct sockaddr *)&addr, addrlen);
	}
	if (ret == -1)
	{
		int err = qerrno;

		if (err == EWOULDBLOCK || err == ECONNREFUSED || err == EADDRNOTAVAIL)
			; // nothing
		else
			Con_Printf ("NET_SendPacket: UDP send: (%i): %s %llu\n", err, strerror(err), (unsigned long long)socket);
		return false;
	}

	return true;
}

void NET_SendPacketEx (netsrc_t netsrc, int length, void *data, netadr_t to, qbool delay)
{
#ifndef SERVERONLY
	if (delay)
	{
		NET_PacketQueueAdd (&delay_queue_send, data, length, to);
		return;
	}
#endif

#ifndef SERVERONLY
	if (to.type == NA_LOOPBACK)
	{
		NET_SendLoopPacket (netsrc, length, data, to);
		return;
	}
#endif

// TCPCONNECT -->
#ifndef SERVERONLY
	if (netsrc == NS_CLIENT && cls.sockettcp != INVALID_SOCKET && NET_SendTCPPacket_CL(netsrc, length, data, to))
		return;
#endif

#ifndef CLIENTONLY
	if (netsrc == NS_SERVER && svs.tcpstreams && NET_SendTCPPacket_SV(netsrc, length, data, to))
		return;
#endif
// <--TCPCONNECT

	NET_SendUDPPacket(netsrc, length, data, to);
}

void NET_SendPacket (netsrc_t netsrc, int length, void *data, netadr_t to)
{
#ifdef SERVERONLY
	qbool delay = false;
#else
	qbool delay = (netsrc == NS_CLIENT && cl_delay_packet.integer);
#endif

	NET_SendPacketEx (netsrc, length, data, to, delay);
}

#ifndef SERVERONLY
qbool CL_UnqueOutputPacket(qbool sendall)
{
	double time = 0;
	cl_delayed_packet_t* packet = NULL;
	qbool released = false;

	while ((packet = NET_PacketQueuePeek(&delay_queue_send)))
	{
		if (!time) {
			time = Sys_DoubleTime();
		}

		// Not yet ready to send
		if (packet->time > time && !sendall)
			break;

		// ok, send it
		NET_SendPacketEx(NS_CLIENT, packet->length, packet->data, packet->addr, false);

		// mark as unused slot
		NET_PacketQueueAdvance(&delay_queue_send);

		released = true;
	}

	return released;
}
#endif

//=============================================================================

qbool TCP_Set_KEEPALIVE(socket_t sock)
{
	int		iOptVal = 1;

	if (sock == INVALID_SOCKET) {
		Con_Printf("TCP_Set_KEEPALIVE: invalid socket\n");
		return false;
	}

	if (setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, (void*)&iOptVal, sizeof(iOptVal)) == SOCKET_ERROR) {
		Con_Printf ("TCP_Set_KEEPALIVE: setsockopt: (%i): %s\n", qerrno, strerror (qerrno));
		return false;
	}

#if defined(__linux__)

//	The time (in seconds) the connection needs to remain idle before TCP starts sending keepalive probes, 
//  if the socket option SO_KEEPALIVE has been set on this socket.

	iOptVal = 60;

	if (setsockopt(sock, SOL_TCP, TCP_KEEPIDLE, (void*)&iOptVal, sizeof(iOptVal)) == -1) {
		Con_Printf ("TCP_Set_KEEPALIVE: setsockopt TCP_KEEPIDLE: (%i): %s\n", qerrno, strerror(qerrno));
		return false;
	}

//  The time (in seconds) between individual keepalive probes.
	iOptVal = 30;

	if (setsockopt(sock, SOL_TCP, TCP_KEEPINTVL, (void*)&iOptVal, sizeof(iOptVal)) == -1) {
		Con_Printf ("TCP_Set_KEEPALIVE: setsockopt TCP_KEEPINTVL: (%i): %s\n", qerrno, strerror(qerrno));
		return false;
	}

//  The maximum number of keepalive probes TCP should send before dropping the connection. 
	iOptVal = 6;

	if (setsockopt(sock, SOL_TCP, TCP_KEEPCNT, (void*)&iOptVal, sizeof(iOptVal)) == -1) {
		Con_Printf ("TCP_Set_KEEPALIVE: setsockopt TCP_KEEPCNT: (%i): %s\n", qerrno, strerror(qerrno));
		return false;
	}
#else
	// FIXME: windows, bsd etc...
#endif

	return true;
}

socket_t TCP_OpenStream (netadr_t remoteaddr)
{
	unsigned long _true = true;
	socket_t newsocket;
	socklen_t address_size;
	struct sockaddr_storage qs;

	if (remoteaddr.type != NA_IP && remoteaddr.type != NA_IPV6) {
		return INVALID_SOCKET;
	}
	address_size = NetadrToSockadr(&remoteaddr, &qs);

	if ((newsocket = socket(qs.ss_family, SOCK_STREAM, IPPROTO_TCP)) == INVALID_SOCKET) {
		Con_Printf("TCP_OpenStream: socket: (%i): %s\n", qerrno, strerror(qerrno));
		return INVALID_SOCKET;
	}

	// Set socket to non-blocking
#if !defined(_WIN32)
	if ((fcntl(newsocket, F_SETFL, O_NONBLOCK)) == -1) { // O'Rly?! @@@
		Con_Printf("TCP_OpenStream: fcntl: (%i): %s\n", qerrno, strerror(qerrno));
		closesocket(newsocket);
		return INVALID_SOCKET;
	}
#endif

	if (ioctlsocket(newsocket, FIONBIO, &_true) == -1) { // make asynchronous
		Con_Printf("TCP_OpenStream: ioctl: (%i): %s\n", qerrno, strerror(qerrno));
		closesocket(newsocket);
		return INVALID_SOCKET;
	}

	if (connect (newsocket, (struct sockaddr *)&qs, address_size) == SOCKET_ERROR) {
		// Socket is non-blocking, so check if the error is just because it would block
		if (qerrno == EZ_TCP_WOULDBLOCK) {
			struct timeval t;
			fd_set socket_set;
			int timeout = bound(MIN_TCP_TIMEOUT, Q_atoi(net_tcp_timeout.string), MAX_TCP_TIMEOUT);

			t.tv_sec = timeout / 1000;
			t.tv_usec = (timeout % 1000) * 1000;

			FD_ZERO(&socket_set);
			FD_SET(newsocket, &socket_set);

#ifdef _WIN32
			if (select(0, NULL, &socket_set, NULL, &t) <= 0) {
#else
			if (select(newsocket + 1, NULL, &socket_set, NULL, &t) <= 0) {
#endif
				Con_Printf("TCP_OpenStream: connection timeout\n");
				closesocket(newsocket);
				return INVALID_SOCKET;
			}
			else {
				int error = SOCKET_ERROR;
#ifdef _WIN32
				int len = sizeof(error);
#else
				socklen_t len = sizeof(error);
#endif

				getsockopt(newsocket, SOL_SOCKET, SO_ERROR, (char*)&error, &len);
				if (error != 0) {
					Con_Printf("TCP_OpenStream: connect: (%i): %s\n", error, strerror(error));
					closesocket(newsocket);
					return INVALID_SOCKET;
				}
			}
		}
		else {
			Con_Printf("TCP_OpenStream: connect: (%i): %s\n", qerrno, strerror(qerrno));
			closesocket(newsocket);
			return INVALID_SOCKET;
		}
	}

	return newsocket;
}

#ifndef CLIENTONLY
static socket_t TCP_OpenListenSocket(socket_t game_socket, unsigned short port)
{
	socket_t newsocket;
	struct sockaddr_storage address = {0};
	socklen_t address_size = sizeof(address);
	unsigned long nonblocking = true;
	int ipv6_only = 1;

	// Match the game socket's interface and scope, and use the QTV port.
	if (getsockname(game_socket, (struct sockaddr *)&address, &address_size) == SOCKET_ERROR) {
		Con_Printf("TCP_OpenListenSocket: getsockname: %d\n", qerrno);
		return INVALID_SOCKET;
	}
	if (address.ss_family == AF_INET6) {
		((struct sockaddr_in6 *)&address)->sin6_port = htons(port);
	}
	else {
		((struct sockaddr_in *)&address)->sin_port = htons(port);
	}

	if ((newsocket = Sys_OpenSocket(address.ss_family, SOCK_STREAM, IPPROTO_TCP)) == INVALID_SOCKET) {
		Con_Printf ("TCP_OpenListenSocket: socket: (%i): %s\n", qerrno, strerror(qerrno));
		return INVALID_SOCKET;
	}

	if (address.ss_family == AF_INET6 &&
	    setsockopt(newsocket, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&ipv6_only, sizeof(ipv6_only)) == SOCKET_ERROR) {
		Con_Printf("TCP_OpenListenSocket: IPV6_V6ONLY: %d\n", qerrno);
		closesocket(newsocket);
		return INVALID_SOCKET;
	}

#if defined(SERVERONLY) && !defined(_WIN32)
	{
		int reuse = 1;

		// A restarted server must be able to listen while old QTV sockets are in TIME_WAIT.
		if (setsockopt(newsocket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == -1) {
			Con_Printf("TCP_OpenListenSocket: SO_REUSEADDR: (%i): %s\n", qerrno, strerror(qerrno));
			closesocket(newsocket);
			return INVALID_SOCKET;
		}
	}
#endif

#ifndef _WIN32
	if ((fcntl (newsocket, F_SETFL, O_NONBLOCK)) == -1) { // O'Rly?! @@@
		Con_Printf ("TCP_OpenListenSocket: fcntl: (%i): %s\n", qerrno, strerror(qerrno));
		closesocket(newsocket);
		return INVALID_SOCKET;
	}
#endif

	if (ioctlsocket (newsocket, FIONBIO, &nonblocking) == -1) { // make asynchronous
		Con_Printf ("TCP_OpenListenSocket: ioctl: (%i): %s\n", qerrno, strerror(qerrno));
		closesocket(newsocket);
		return INVALID_SOCKET;
	}

	if (bind(newsocket, (const struct sockaddr *)&address, address_size) == SOCKET_ERROR) {
		Con_Printf ("TCP_OpenListenSocket: bind: (%i): %s\n", qerrno, strerror(qerrno));
		closesocket(newsocket);
		return INVALID_SOCKET;
	}

	if (listen (newsocket, TCP_LISTEN_BACKLOG) == SOCKET_ERROR) {
		Con_Printf ("TCP_OpenListenSocket: listen: (%i): %s\n", qerrno, strerror(qerrno));
		closesocket(newsocket);
		return INVALID_SOCKET;
	}

	if (!TCP_Set_KEEPALIVE(newsocket)) {
		Con_Printf ("TCP_OpenListenSocket: TCP_Set_KEEPALIVE: failed\n");
		closesocket(newsocket);
		return INVALID_SOCKET;
	}

	return newsocket;
}
#endif

static socket_t NET_BindSocket(const struct sockaddr *address, socklen_t address_size, int type, qbool quiet)
{
	const int protocol = type == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP;
	const char *name = type == SOCK_DGRAM ? "UDP" : "TCP";
	socket_t socket = Sys_OpenSocket(address->sa_family, type, protocol);
	int ipv6_only = 1;
#ifdef _WIN32
	unsigned long nonblocking = 1;
#endif

	if (socket == INVALID_SOCKET) {
		if (!quiet) {
			Con_Printf("%s socket: %d\n", name, qerrno);
		}
		return INVALID_SOCKET;
	}

	if (address->sa_family == AF_INET6 &&
	    setsockopt(socket, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&ipv6_only, sizeof(ipv6_only)) == SOCKET_ERROR) {
		if (!quiet) {
			Con_Printf("%s IPV6_V6ONLY: %d\n", name, qerrno);
		}
		closesocket(socket);
		return INVALID_SOCKET;
	}

#ifdef _WIN32
	if (ioctlsocket(socket, FIONBIO, &nonblocking) == SOCKET_ERROR) {
#else
	if (fcntl(socket, F_SETFL, O_NONBLOCK) == SOCKET_ERROR) {
#endif
		if (!quiet) {
			Con_Printf("%s nonblocking setup: %d\n", name, qerrno);
		}
		closesocket(socket);
		return INVALID_SOCKET;
	}

	if (bind(socket, address, address_size) == SOCKET_ERROR) {
		if (!quiet) {
			Con_Printf("%s bind: %d\n", name, qerrno);
		}
		closesocket(socket);
		return INVALID_SOCKET;
	}
	return socket;
}

static socket_t NET_OpenSocketIPv4(unsigned short port, int type, qbool quiet)
{
	struct sockaddr_in address = {0};
	int i = COM_CheckParm(NET_IP_ARGUMENT);

	address.sin_family = AF_INET;
	address.sin_addr.s_addr = i && i + 1 < COM_Argc() ? inet_addr(COM_Argv(i + 1)) : INADDR_ANY;
	address.sin_port = port == PORT_ANY ? 0 : htons(port);
	return NET_BindSocket((const struct sockaddr *)&address, sizeof(address), type, quiet);
}

socket_t UDP_OpenSocket(unsigned short port)
{
	return NET_OpenSocketIPv4(port, SOCK_DGRAM, false);
}

static qbool NET_IPv6BindAddress(int ip6, netadr_t *address)
{
	*address = (netadr_t){.type = NA_IPV6};
	return !ip6 || (ip6 + 1 < COM_Argc() && COM_Argv(ip6 + 1)[0] != '[' && strchr(COM_Argv(ip6 + 1), ':') &&
	                NET_ResolveAddress(COM_Argv(ip6 + 1), address, AF_INET6, SOCK_DGRAM) &&
	                address->type == NA_IPV6 && !address->port);
}

#ifndef SERVERONLY
static socket_t NET_OpenBrowserSocket(int family, unsigned short port, int type, qbool quiet)
{
	socket_t sock;

	if (family == AF_INET) {
		sock = NET_OpenSocketIPv4(port, type, quiet);
	}
	else if (family == AF_INET6) {
		netadr_t bind_address;
		struct sockaddr_storage address;
		socklen_t size;
		int ip6 = COM_CheckParm(cmdline_param_net_ip6address);

		if ((!ip6 && COM_CheckParm(NET_IP_ARGUMENT)) || !NET_IPv6BindAddress(ip6, &bind_address))
			return INVALID_SOCKET;
		bind_address.port = port == PORT_ANY ? 0 : htons(port);
		size = NetadrToSockadr(&bind_address, &address);
		sock = NET_BindSocket((const struct sockaddr *)&address, size, type, quiet || !ip6);
	}
	else {
		return INVALID_SOCKET;
	}

#ifndef _WIN32
	// Browser queries wait on this descriptor with select().
	if (sock >= FD_SETSIZE) {
		closesocket(sock);
		return INVALID_SOCKET;
	}
#endif
	return sock;
}

socket_t TCP_OpenBrowserSocket(int family)
{
	return NET_OpenBrowserSocket(family, PORT_ANY, SOCK_STREAM, true);
}

socket_t UDP_OpenSocketForFamilyEx(int family, unsigned short port, qbool quiet)
{
	return NET_OpenBrowserSocket(family, port, SOCK_DGRAM, quiet);
}

socket_t UDP_OpenSocketForFamily(int family, unsigned short port)
{
	return UDP_OpenSocketForFamilyEx(family, port, false);
}
#endif

static qbool NET_OpenGameUDP(unsigned short port, socket_t *ipv4, socket_t *ipv6)
{
	struct sockaddr_in bound_address;
	socklen_t address_size = sizeof(bound_address);
	netadr_t bind_address;
	struct sockaddr_storage address;
	int ip6 = COM_CheckParm(cmdline_param_net_ip6address);

	*ipv4 = INVALID_SOCKET;
	*ipv6 = INVALID_SOCKET;
	if (!NET_IPv6BindAddress(ip6, &bind_address)) {
		Con_Printf("-ip6 requires an IPv6 address without a port\n");
		return false;
	}

	*ipv4 = UDP_OpenSocket(port);
	if (*ipv4 == INVALID_SOCKET) {
		return false;
	}
	// A configured IPv4 interface retains its IPv4-only behavior unless
	// an IPv6 interface is also specified.
	if (!ip6 && COM_CheckParm(NET_IP_ARGUMENT)) {
		return true;
	}
	if (getsockname(*ipv4, (struct sockaddr *)&bound_address, &address_size) != SOCKET_ERROR) {
		bind_address.port = bound_address.sin_port;
		address_size = NetadrToSockadr(&bind_address, &address);
		*ipv6 = NET_BindSocket((const struct sockaddr *)&address, address_size, SOCK_DGRAM, !ip6);
	}
	if (ip6 && *ipv6 == INVALID_SOCKET) {
		Con_Printf("Couldn't bind IPv6 game socket to %s\n", NET_AdrToString(bind_address));
		closesocket(*ipv4);
		*ipv4 = INVALID_SOCKET;
		return false;
	}
	return true;
}

#ifndef CLIENTONLY
qbool NET_GetServerIPv6Endpoint(const char *configured, netadr_t peer, netadr_t *endpoint)
{
	struct sockaddr_storage bound;
	socklen_t bound_size = sizeof(bound);
	struct in6_addr ip;
	unsigned short port;

	if (udp6_sockets[NS_SERVER] == INVALID_SOCKET ||
	    getsockname(udp6_sockets[NS_SERVER], (struct sockaddr *)&bound, &bound_size) == SOCKET_ERROR) {
		return false;
	}
	SockadrToNetadr(&bound, endpoint);
	port = endpoint->port;
	if (*configured && (!strchr(configured, ':') || strchr(configured, '%') ||
	                    !NET_ResolveAddress(configured, endpoint, AF_INET6, SOCK_DGRAM))) {
		return false;
	}
	if (endpoint->type != NA_IPV6 || endpoint->scope_id) {
		return false;
	}

	memcpy(&ip, endpoint->ip6, sizeof(ip));
	// The server cannot tell the client which interface to use for a link-local address.
	if (IN6_IS_ADDR_UNSPECIFIED(&ip) || IN6_IS_ADDR_MULTICAST(&ip) ||
	    IN6_IS_ADDR_LINKLOCAL(&ip) || (IN6_IS_ADDR_LOOPBACK(&ip) && !NET_CompareBaseAdr(*endpoint, peer))) {
		return false;
	}
	if (!endpoint->port) {
		endpoint->port = port;
	}
	return true;
}
#endif

static void NET_CloseUDPSocket(socket_t *socket)
{
	if (*socket != INVALID_SOCKET) {
		closesocket(*socket);
		*socket = INVALID_SOCKET;
	}
}

qbool NET_Sleep(int msec, qbool stdinissocket)
{
	struct timeval	timeout;
	fd_set			fdset;
	qbool			stdin_ready = false;
	int				maxfd = 0;

	FD_ZERO (&fdset);

	if (stdinissocket) {
		FD_SET (0, &fdset); // stdin is processed too (tends to be socket 0)
		maxfd = max(0, maxfd);
	}

#ifndef CLIENTONLY
	socket_t sockets[] = {svs.socketip, udp6_sockets[NS_SERVER]};
	size_t i;

	for (i = 0; i < sizeof(sockets) / sizeof(sockets[0]); ++i) {
		if (sockets[i] != INVALID_SOCKET) {
			FD_SET(sockets[i], &fdset);
#ifndef _WIN32
			maxfd = max(sockets[i], maxfd);
#endif
		}
	}
#endif

	timeout.tv_sec = msec/1000;
	timeout.tv_usec = (msec%1000)*1000;
	switch (select(maxfd + 1, &fdset, NULL, NULL, &timeout))
	{
		case -1:
		case  0:
			break;
		default:
			if (stdinissocket) {
				stdin_ready = FD_ISSET(0, &fdset);
			}
			break;
	}

	return stdin_ready;
}

void NET_GetLocalAddress (socket_t socket, netadr_t *out)
{
	char buff[512];
	struct sockaddr_storage address;
	socklen_t namelen;
	netadr_t adr = {0};
	qbool notvalid = false;

	strlcpy (buff, "localhost", sizeof (buff));
	gethostname (buff, sizeof (buff));
	buff[sizeof(buff) - 1] = 0;

	if (!NET_StringToAdr (buff, &adr))	//urm
		NET_StringToAdr ("127.0.0.1", &adr);

	namelen = sizeof(address);
	if (getsockname (socket, (struct sockaddr *)&address, &namelen) == -1) {
		notvalid = true;
		memset(&address, 0, sizeof(address));
		address.ss_family = AF_INET;
//		Sys_Error ("NET_Init: getsockname:", strerror(qerrno));
	}

	SockadrToNetadr(&address, out);
	if (!*(int*)out->ip)	//socket was set to auto
		*(int *)out->ip = *(int *)adr.ip;	//change it to what the machine says it is, rather than the socket.

#ifndef SERVERONLY
	if (notvalid)
		Com_Printf_State (PRINT_FAIL, "Couldn't detect local ip\n");
	else
		Com_Printf_State (PRINT_OK, "IP address %s\n", NET_AdrToString (*out));
#endif
}

void NET_Init (void)
{
#ifdef _WIN32
	WORD wVersionRequested;
	int r;

	wVersionRequested = MAKEWORD(2, 2);
	r = WSAStartup (wVersionRequested, &winsockdata);
	if (r)
		Sys_Error ("Winsock initialization failed.");
#endif

	// init the message buffer
	SZ_Init (&net_message, net_message_buffer, sizeof(net_message_buffer));

	Con_DPrintf("UDP Initialized\n");
	Cvar_Register(&net_tcp_timeout);

#ifndef SERVERONLY
	cls.socketip = INVALID_SOCKET;
// TCPCONNECT -->
	cls.sockettcp = INVALID_SOCKET;
// <--TCPCONNECT

	Cvar_Register(&cl_net_clientport);

	Cvar_Register(&cl_portpingprobe_delay);
	Cvar_Register(&cl_portpingprobe_enable);
	Cvar_Register(&cl_portpingprobe_probes);
	Cvar_Register(&cl_portpingprobe_port_probes);
	NET_SetPortPingProbeStatus(PORTPINGPROBE_READY);

	delay_queue_send.outgoing = true;
#endif

#ifndef CLIENTONLY
	Cvar_Register (&sv_local_addr);

	svs.socketip = INVALID_SOCKET;
#endif

#ifdef SERVERONLY
	// As client+server we init it in SV_SpawnServer().
	// As serveronly we do it here.
	NET_InitServer();
#endif
}

void NET_Shutdown (void)
{
#ifndef CLIENTONLY
	NET_CloseServer();
#endif

#ifndef SERVERONLY
	NET_CloseClient();
#endif

#ifdef _WIN32
	WSACleanup ();
#endif
}

#ifndef SERVERONLY
static void cl_net_clientport_changed(cvar_t* var, char* value, qbool* cancel)
{
	socket_t new_socket, new_socket6;
	int new_port = atoi(value);
	qbool set_auto = false;

	// No change
	if (new_port == var->integer) {
		*cancel = true;
		return;
	}

#ifndef CLIENTONLY
	// FIXME: Technically this could be changed on the command line or dynamically allocated
	//        no damage done if they do this when disconnected
	if (new_port == PORT_SERVER) {
		*cancel = true;
		Con_Printf("Port %i is reserved for the internal server.\n", new_port);
		return;
	}
#endif

	// In theory you could be connected to mvd...
	if (cls.state != ca_disconnected) {
		Con_Printf("You must be disconnected to change %s.\n", var->name);
		*cancel = true;
		return;
	}

	set_auto = new_port <= 0;
	if (!NET_OpenGameUDP(set_auto ? PORT_ANY : new_port, &new_socket, &new_socket6)) {
		Con_Printf("Unable to open new client sockets for port %d\n", new_port);
		*cancel = true;
		return;
	}

	NET_CloseUDPSocket(&cls.socketip);
	NET_CloseUDPSocket(&udp6_sockets[NS_CLIENT]);
	cls.socketip = new_socket;
	udp6_sockets[NS_CLIENT] = new_socket6;
	NET_GetLocalAddress(cls.socketip, &net_local_cl_ipadr);
	if (set_auto) {
		Com_Printf("Client port allocated: %i\n", ntohs(net_local_cl_ipadr.port));
		Cvar_AutoSetInt(var, ntohs(net_local_cl_ipadr.port));
	}
	else {
		Cvar_AutoReset(var);
	}
}

// This is called after config loaded
void NET_InitClient(void)
{
	int port = cl_net_clientport.integer;
	qbool set_auto = false;
	qbool set = (cls.socketip == INVALID_SOCKET);
	int p;

	// Allow user to override the config file
	p = COM_CheckParm(cmdline_param_net_clientport);
	if (p && p < COM_Argc()) {
		port = atoi(COM_Argv(p + 1));
		set_auto = true;
	}

	if (cls.socketip == INVALID_SOCKET && port > 0)
		NET_OpenGameUDP(port, &cls.socketip, &udp6_sockets[NS_CLIENT]);

	if (cls.socketip == INVALID_SOCKET) {
		NET_OpenGameUDP(PORT_ANY, &cls.socketip, &udp6_sockets[NS_CLIENT]);
		set_auto = true;
	}

	if (cls.socketip == INVALID_SOCKET) {
		Sys_Error("Couldn't allocate client socket");
		return;
	}

	// init the message buffer
	SZ_Init(&net_message, net_message_buffer, sizeof(net_message_buffer));

	// determine my name & address
	NET_GetLocalAddress(cls.socketip, &net_local_cl_ipadr);
	if (set) {
		if (set_auto) {
			Cvar_AutoSetInt(&cl_net_clientport, ntohs(net_local_cl_ipadr.port));
		}
		else {
			Cvar_AutoReset(&cl_net_clientport);
		}
	}

	Com_Printf_State(PRINT_OK, "Client port initialized: %i\n", ntohs(net_local_cl_ipadr.port));
}

void NET_CloseClient (void)
{
	NET_CloseUDPSocket(&cls.socketip);
	NET_CloseUDPSocket(&udp6_sockets[NS_CLIENT]);

// TCPCONNECT -->
	// FIXME: is it OK? Probably we should send disconnect?
	if (cls.sockettcp != INVALID_SOCKET) {
		closesocket(cls.sockettcp);
		cls.sockettcp = INVALID_SOCKET;
	}
// <--TCPCONNECT
}

qbool CL_QueInputPacket(void)
{
	if (!NET_GetPacketEx(NS_CLIENT, false))
		return false;

	return NET_PacketQueueAdd(&delay_queue_get, net_message.data, net_message.cursize, net_from);
}

void CL_ClearQueuedPackets(void)
{
	memset(&delay_queue_get, 0, sizeof(delay_queue_get));
	memset(&delay_queue_send, 0, sizeof(delay_queue_send));
	delay_queue_send.outgoing = true;
}
#endif

#ifndef CLIENTONLY
socket_t NET_GetTCPListenSocket(int index)
{
	return tcp_listeners[index];
}

qbool NET_HasTCPListenSocket(void)
{
	return tcp_listeners[0] != INVALID_SOCKET || tcp_listeners[1] != INVALID_SOCKET;
}

static socket_t NET_TCPGameSocket(int index)
{
	return index == 0 ? svs.socketip : udp6_sockets[NS_SERVER];
}

qbool NET_TCPListenSocketMissing(void)
{
	int i;

	for (i = 0; i < NET_TCP_LISTENERS; i++) {
		if (tcp_listeners[i] == INVALID_SOCKET && NET_TCPGameSocket(i) != INVALID_SOCKET) {
			return true;
		}
	}
	return false;
}

void NET_OpenServer_TCP(unsigned short port)
{
	int i;

	for (i = 0; i < NET_TCP_LISTENERS; i++) {
		socket_t game_socket = NET_TCPGameSocket(i);

		if (tcp_listeners[i] == INVALID_SOCKET && game_socket != INVALID_SOCKET) {
			tcp_listeners[i] = TCP_OpenListenSocket(game_socket, port);
			Con_Printf("%s server TCP port %u (IPv%d)\n",
			           tcp_listeners[i] != INVALID_SOCKET ? "Opening" : "Failed to open",
			           (unsigned int)port, i == 0 ? 4 : 6);
		}
	}
}

// Changing the port closes both listeners. A zero port disables them.
void NET_InitServer_TCP(unsigned short port)
{
	int i;

	if (NET_HasTCPListenSocket()) {
		Con_Printf("Server TCP port closed\n");
	}
	for (i = 0; i < NET_TCP_LISTENERS; i++) {
		if (tcp_listeners[i] != INVALID_SOCKET) {
			closesocket(tcp_listeners[i]);
			tcp_listeners[i] = INVALID_SOCKET;
		}
	}
	if (port) {
		NET_OpenServer_TCP(port);
	}
}

static qbool NET_EnableIPv6PacketInfo(socket_t socket)
{
	int enable = 1;
#ifdef _WIN32
	GUID recvmsg_id = WSAID_WSARECVMSG;
	DWORD bytes;

	if (WSAIoctl(socket, SIO_GET_EXTENSION_FUNCTION_POINTER, &recvmsg_id, sizeof(recvmsg_id),
	             &net_wsarecvmsg, sizeof(net_wsarecvmsg), &bytes, NULL, NULL) == SOCKET_ERROR) {
		return false;
	}
	return setsockopt(socket, IPPROTO_IPV6, IPV6_PKTINFO, (const char *)&enable, sizeof(enable)) != SOCKET_ERROR;
#else
	return setsockopt(socket, IPPROTO_IPV6, IPV6_RECVPKTINFO, &enable, sizeof(enable)) != SOCKET_ERROR;
#endif
}

void NET_InitServer (void)
{
	int port = PORT_SERVER;
	int p;

	p = COM_CheckParm (NET_SERVER_PORT_ARGUMENT);
	if (p && p < COM_Argc()) {
		port = atoi(COM_Argv(p+1));
	}

	if (svs.socketip == INVALID_SOCKET) {
		NET_OpenGameUDP(port, &svs.socketip, &udp6_sockets[NS_SERVER]);
		if (udp6_sockets[NS_SERVER] != INVALID_SOCKET) {
			udp6_server_pktinfo = NET_EnableIPv6PacketInfo(udp6_sockets[NS_SERVER]);
			if (!udp6_server_pktinfo) {
				Con_Printf("Couldn't enable IPv6 packet information (%d). Use -ip6 with a specific address on multi-address servers.\n",
				           qerrno);
			}
		}
	}

	if (svs.socketip != INVALID_SOCKET) {
		NET_GetLocalAddress (svs.socketip, &net_local_sv_ipadr);
		Cvar_SetROM (&sv_local_addr, NET_AdrToString (net_local_sv_ipadr));
	}
	else {
		// FIXME: is it right???
		Cvar_SetROM (&sv_local_addr, "");
	}

	if (svs.socketip == INVALID_SOCKET) {
#ifdef SERVERONLY
		Sys_Error
#else
		Con_Printf
#endif
			("WARNING: Couldn't allocate server socket\n");
	}

#ifndef SERVERONLY
	// init the message buffer
	SZ_Init (&net_message, net_message_buffer, sizeof(net_message_buffer));
#endif
}

void NET_CloseServer (void)
{
	NET_CloseUDPSocket(&svs.socketip);
	NET_CloseUDPSocket(&udp6_sockets[NS_SERVER]);
	udp6_server_pktinfo = false;

	net_local_sv_ipadr.type = NA_LOOPBACK; // FIXME: why not NA_INVALID?

// TCPCONNECT -->
	NET_InitServer_TCP(0);
// <--TCPCONNECT
}
#endif

#ifndef SERVERONLY
static void cl_portpingprobe_probes_changed(cvar_t *var, char *val, qbool *cancel)
{
	int probes = Q_atoi(val);

	if (probes < 1 || probes > 1000)
	{
		Com_Printf("The number of probes needs to be between 1 and 1000.\n");
		*cancel = true;
	}
}

static void cl_portpingprobe_port_probes_changed(cvar_t *var, char *val, qbool *cancel)
{
	int probes = Q_atoi(val);

	if (probes < 1 || probes > 5)
	{
		Com_Printf("The number of port probes needs to be between 1 and 5.\n");
		*cancel = true;
	}
}

static double NET_PortPing(const struct sockaddr_in *srv_adr, const int probe_port) {
	static char payload[] = {0xff, 0xff, 0xff, 0xff, 'p', 'i', 'n', 'g'};
	static struct timeval timeout = {1, 0};
	struct sockaddr_in cli_addr;
	double start;
	char buf;
	socket_t sock;
	int ret = -1;
#ifdef _WIN32
	static int timeout_ms = -1;

	if (timeout_ms == -1)
	{
		timeout_ms = timeout.tv_sec * 1000 + timeout.tv_usec / 1000;
	}
#endif

	if ((sock = socket(AF_INET, SOCK_DGRAM, 0)) == INVALID_SOCKET)
	{
		Com_Printf("NET_PortPing: Unable to initialize socket\n");
		return -1;
	}

#ifdef _WIN32
	if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms)) < 0)
#else
	if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
#endif
	{
		Com_Printf("NET_PortPing: Unable to set timeout on socket\n");
		goto cleanup;
	}

	memset(&cli_addr, 0, sizeof(cli_addr));
	cli_addr.sin_family = AF_INET;
	cli_addr.sin_addr.s_addr = INADDR_ANY;
	cli_addr.sin_port = htons(probe_port);

	if (bind(sock, (struct sockaddr *)&cli_addr, sizeof(cli_addr)) < 0)
	{
		Com_DPrintf("NET_PortPing: Port is already in use: %d\n", probe_port);
		goto cleanup;
	}

	start = Sys_DoubleTime();

	if ((ret = sendto(sock, payload, sizeof(payload), 0, (struct sockaddr *)srv_adr, sizeof(*srv_adr))) < 0)
	{
		Com_Printf("NET_PortPing: Unable to send data to the server from port %d\n", probe_port);
		goto cleanup;
	}

	// If this fails, it is an indication that we are being rate-limited by
	// a router along the way, so we'll pause for a while before proceeding.
	if ((ret = recvfrom(sock, &buf, sizeof(buf), 0, NULL, NULL)) <= 0)
	{
		Com_DPrintf("NET_PortPing: No data received from the server\n");
		Sys_MSleep(100);
		ret = -1;
	}

cleanup:
	closesocket(sock);

	return ret == -1 ? ret : Sys_DoubleTime() - start;
}

static int NET_PortPingProbeWorker(void *data)
{
	portpingprobe_worker_args_t *args = (portpingprobe_worker_args_t *)data;
	double rtt;
	int i, port;
	int *ports = Q_malloc(args->num_ports * sizeof(int));
	int num_probes = args->num_ports * cl_portpingprobe_port_probes.integer;

	Com_DPrintf("[%d]: Generating %d random ports\n", args->thread_id, args->num_ports);
	for (i = 0; i < args->num_ports; i++)
	{
		ports[i] = rand() % (65536 - 1024) + 1024;
	}

	Com_DPrintf("[%d]: Launching %d probes\n", args->thread_id, num_probes);
	for (i = 0; i < num_probes; i++)
	{
		port = ports[i % args->num_ports];
		rtt = NET_PortPing(args->addr, port);
		args->results[i].port = port;
		args->results[i].rtt = rtt;

		// If the client issues a new connection while a probe is in
		// progress or disconnects, we'll abort and exit gracefully.
		if (NET_GetPortPingProbeStatus() == PORTPINGPROBE_ABORT)
		{
			goto cleanup;
		}

		// If set, we'll sleep for delay number of ms before moving on
		// to the next iteration.
		if (cl_portpingprobe_delay.integer > 0)
		{
			Sys_MSleep(cl_portpingprobe_delay.integer);
		}

		Com_DPrintf("[%d]: Probing port %d: RTT = %f ms\n", args->thread_id, port, rtt*1000.0);

		// Increment the progress counter.
		SDL_AtomicIncRef(&portpingprobe_progress);
	}

cleanup:
	free(args);
	free(ports);

	return 0;
}

static SDL_Thread **NET_PortPingProbeInitWorkers(struct sockaddr_in *addr, int num_threads, portpingprobe_t *results)
{
	SDL_Thread **workers = Q_malloc(sizeof(SDL_Thread *) * num_threads);
	portpingprobe_worker_args_t *args;
	int i, j, num_probes, remaining_probes;

	// Calculate the number of probes each thread should perform.
	num_probes = num_threads == 1
		? cl_portpingprobe_probes.integer
		: cl_portpingprobe_probes.integer / num_threads;
	remaining_probes = num_threads == 1 ? 0 : cl_portpingprobe_probes.integer % num_threads;

	for (i = 0; i < num_threads; i++)
	{
		// The arguments we allocate here will be freed by the
		// NET_PortPingProbeWorker when it is finished. If we can't
		// create the thread, we'll free the current arguments here and
		// let the cleanup handle the previously created workers.
		args = Q_malloc(sizeof(portpingprobe_worker_args_t));
		args->addr = addr;
		args->thread_id = i;
		args->results = &results[i * num_probes * cl_portpingprobe_port_probes.integer];
		args->num_ports = num_probes + (i == num_threads - 1 ? remaining_probes : 0);

		workers[i] = Sys_CreateThread(NET_PortPingProbeWorker, args);
		if (!workers[i])
		{
			Com_Printf("NET_PortPingProbeInitWorkers: Failed to create worker thread %d\n", i);
			Q_free(args);
			goto cleanup;
		}
	}

	return workers;

cleanup:
	// If we've started some threads, we'll need to push the ABORT signal so
	// they are exited before we proceed with further cleanup.
	if (i > 0)
	{
		NET_SetPortPingProbeStatus(PORTPINGPROBE_ABORT);

		for (j = 0; j < i; j++)
		{
			SDL_WaitThread(workers[j], NULL);
		}
	}

	Q_free(workers);

	return NULL;
}

static int NET_PortPingProbeOrchestrator(void *data)
{
	portpingprobe_orchestrator_args_t *args = (portpingprobe_orchestrator_args_t *)data;
	portpingprobe_status_t status = PORTPINGPROBE_READY;
	portpingprobe_t *results = NULL;
	SDL_Thread **workers = NULL;
	struct sockaddr_in addr;
	netadr_t net_addr;
	double best_rtt = 100000;
	int best_port = cl_net_clientport.integer;
	int num_cores = SDL_GetCPUCount();
	int num_threads = num_cores - 4;
	int i;

	if (num_threads < 1)
	{
		num_threads = 1;
	}

	// Ensure that the target address is valid before we proceed.
	if (!NET_ResolveAddress(args->target_addr, &net_addr, AF_UNSPEC, SOCK_DGRAM))
	{
		Com_Printf("NET_PortPingProbeOrchestrator: Invalid address %s\n", args->target_addr);
		goto cleanup;
	}
	// The source-port probe is IPv4-only. Connect normally to IPv6 servers.
	if (net_addr.type == NA_IPV6) {
		Cbuf_AddText(va("connect %s\n", args->original_addr));
		status = PORTPINGPROBE_COMPLETED;
		goto cleanup;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = net_addr.port == 0 ? htons(27500) : net_addr.port;
	memcpy(&addr.sin_addr.s_addr, net_addr.ip, 4);

	// Allocate memory for the probe results.
	results = Q_malloc(sizeof(portpingprobe_t) * cl_portpingprobe_probes.integer * cl_portpingprobe_port_probes.integer);

	// Initialize the worker threads.
	workers = NET_PortPingProbeInitWorkers(&addr, num_threads, results);
	if (workers == NULL)
	{
		goto cleanup;
	}

	// Reset the progress counter. The worker threads will increment the
	// counter during the probing, and the results will be rendered using
	// the progress bar from console.c
	SDL_AtomicSet(&portpingprobe_progress, 0);

	Com_Printf("Probing %s to find the best source port (%d probes, %d threads, %d %s per port)\n",
		args->target_addr, cl_portpingprobe_probes.integer, num_threads,
		cl_portpingprobe_port_probes.integer,
		cl_portpingprobe_port_probes.integer == 1 ? "probe" : "probes");

	// Wait for the worker threads to finish; they will either finish when
	// all probes have been completed or if they are aborted by the user.
	for (i = 0; i < num_threads; i++)
	{
		SDL_WaitThread(workers[i], NULL);
	}

	// The probe was aborted. Let's clean up immediately and end the
	// orchestrator.
	if (NET_GetPortPingProbeStatus() == PORTPINGPROBE_ABORT)
	{
		Com_Printf("Port ping probe aborted\n");
		goto cleanup;
	}

	// Iterate over the results and select the port with the lowest latency.
	for (i = 0; i < cl_portpingprobe_probes.integer * cl_portpingprobe_port_probes.integer; i++)
	{
		Com_DPrintf("Results: index: %d, port: %d RTT: %f\n",
			i, results[i].port, results[i].rtt);

		if (results[i].rtt != -1 && results[i].rtt < best_rtt)
		{
			best_port = results[i].port;
			best_rtt = results[i].rtt;
		}
	}

	Com_Printf("Connecting to %s using source port %d (%.2f ms)\n",
		args->target_addr, best_port, best_rtt*1000.0);
	Cvar_SetValue(&cl_net_clientport, best_port);
	Cbuf_AddText(va("connect %s\n", args->original_addr));

	status = PORTPINGPROBE_COMPLETED;

cleanup:
	Q_free(workers);
	Q_free(results);
	Q_free(args->target_addr);
	Q_free(args->original_addr);
	Q_free(args);

	NET_SetPortPingProbeStatus(status);

	return 0;
}

qbool IsPortPingProbeEnabled(void)
{
	return cl_portpingprobe_enable.integer;
}

void NET_PortPingProbe(const char *target_addr, const char *original_addr)
{
	portpingprobe_orchestrator_args_t *args;

	// Ensure we are ready to start a new probe before we proceed.
	if (NET_GetPortPingProbeStatus() != PORTPINGPROBE_READY)
	{
		return;
	}

	// Set status to PROBING to ensure we aren't launching any more probes
	// when we're already working on one.
	NET_SetPortPingProbeStatus(PORTPINGPROBE_PROBING);

	// We need to allocate and copy the target and original addresses since
	// they will go out of scope as soon as the connect function ends. We'll
	// free the allocations once the worker function completes.
	args = Q_malloc(sizeof(portpingprobe_orchestrator_args_t));
	args->target_addr = Q_strdup(target_addr);
	args->original_addr = Q_strdup(original_addr);

	if (Sys_CreateDetachedThread(NET_PortPingProbeOrchestrator, (void *)args) < 0)
	{
		Com_Printf("NET_PortPingProbe: Unable to launch orchestrator thread\n");
	}
}

void NET_SetPortPingProbeStatus(const portpingprobe_status_t status)
{
	SDL_AtomicSet(&portpingprobe_status, (int)status);
}

portpingprobe_status_t NET_GetPortPingProbeStatus(void)
{
	return (portpingprobe_status_t)SDL_AtomicGet(&portpingprobe_status);
}

int NET_GetPortPingProbeProgress(void)
{
	return ((float)SDL_AtomicGet(&portpingprobe_progress) / (cl_portpingprobe_probes.integer * cl_portpingprobe_port_probes.integer)) * 100;
}
#endif
