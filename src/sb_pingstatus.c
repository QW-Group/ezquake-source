#include "quakedef.h"
#include "sb_pingstatus.h"
#include <SDL3/SDL.h>

#define SB_PINGSTATUS_SOCKETS min(32, FD_SETSIZE)
#define SB_PINGSTATUS_HEADER 11
#define SB_PINGSTATUS_MAX_PAYLOAD (128 * 1024)
#define SB_PINGSTATUS_MAX_UDP (1000 * 8 + 5)
#define SB_PINGSTATUS_UDP_ATTEMPTS 3
#define SB_PINGSTATUS_UNKNOWN 0xffff

typedef enum {
	SB_PS_CONNECT, SB_PS_SEND, SB_PS_READ, SB_PS_UDP
} sb_pingstatus_state_t;

typedef struct {
	socket_t socket;
	size_t from, sent, received, length, entries;
	unsigned udp_attempts;
	double started, deadline;
	sb_pingstatus_state_t state;
	byte header[SB_PINGSTATUS_HEADER];
	byte *payload;
	sb_pingstatus_result_t *result;
	qbool failed;
} sb_pingstatus_query_t;

double SB_PingstatusNow(void)
{
	return (double)SDL_GetPerformanceCounter() / SDL_GetPerformanceFrequency();
}

static unsigned SB_PingstatusBE(const byte *bytes, size_t count)
{
	unsigned value = 0;

	while (count--)
		value = (value << 8) | *bytes++;
	return value;
}

static qbool SB_PingstatusV2(const sb_pingstatus_query_t *query, sb_pingstatus_record_t record, void *context)
{
	const byte *entry = query->payload;
	size_t remaining = query->length, i;

	for (i = 0; i < query->entries; ++i) {
		netadr_t address = { 0 };
		size_t ip_len;
		unsigned rtt;

		if (!remaining || (entry[0] != 4 && entry[0] != 6))
			return false;
		ip_len = entry[0] == 4 ? sizeof(address.ip) : sizeof(address.ip6);
		if (remaining < 1 + ip_len + 4)
			return false;
		address.type = entry[0] == 4 ? NA_IP : NA_IPV6;
		memcpy(address.type == NA_IP ? address.ip : address.ip6, entry + 1, ip_len);
		address.port = htons(SB_PingstatusBE(entry + 1 + ip_len, 2));
		if (!address.port)
			return false;
		rtt = SB_PingstatusBE(entry + 3 + ip_len, 2);
		if (record)
			record(context, query->from, &address, rtt == SB_PINGSTATUS_UNKNOWN ? -1 : (int)rtt);
		entry += 1 + ip_len + 4;
		remaining -= 1 + ip_len + 4;
	}
	return remaining == 0;
}

static qbool SB_PingstatusWouldBlock(void)
{
#ifdef _WIN32
	return qerrno == WSAEWOULDBLOCK || qerrno == WSAEINTR;
#else
	return qerrno == EAGAIN || qerrno == EWOULDBLOCK || qerrno == EINTR;
#endif
}

static void SB_PingstatusClose(sb_pingstatus_query_t *query)
{
	if (query->socket != INVALID_SOCKET)
		closesocket(query->socket);
	query->socket = INVALID_SOCKET;
	free(query->payload);
	query->payload = NULL;
}

static void SB_PingstatusSuccess(sb_pingstatus_query_t *query)
{
	if (query->result) {
		time_t now = time(NULL);

		query->result->outcome = SB_PINGSTATUS_SUCCESS;
		query->result->received_at = SB_PingstatusNow();
		query->result->unix_time = now > 0 ? (uint64_t)now : 0;
	}
	SB_PingstatusClose(query);
}

static void SB_PingstatusSendUDP(sb_pingstatus_query_t *query, double now)
{
	static const char request[] = "\xff\xff\xff\xff" "pingstatus";

	++query->udp_attempts;
	query->deadline = now + 1.0;
	if (send(query->socket, request, sizeof(request) - 1, 0) != (int)sizeof(request) - 1)
		query->failed = true;
}

static void SB_PingstatusFallback(sb_pingstatus_query_t *query, const netadr_t *address)
{
	struct sockaddr_storage peer;
	socklen_t length = NetadrToSockadr(address, &peer);

	// A refused TCP connection is normal for legacy proxies. A partial or
	// malformed reply must not be mistaken for silence if UDP also fails.
	if (query->received || query->state == SB_PS_SEND)
		query->failed = true;
	SB_PingstatusClose(query);
	query->state = SB_PS_UDP;
	query->socket = UDP_OpenSocketForFamilyEx(peer.ss_family, PORT_ANY, true);
	if (query->socket == INVALID_SOCKET)
		return;
	if (connect(query->socket, (struct sockaddr *)&peer, length) == SOCKET_ERROR) {
		SB_PingstatusClose(query);
		return;
	}
	// The fallback is ready to send when the UDP rate allows it.
	query->deadline = 0;
}

static qbool SB_PingstatusStartTCP(sb_pingstatus_query_t *query, const netadr_t *address, double now)
{
	struct sockaddr_storage peer;
	socklen_t length = NetadrToSockadr(address, &peer);
#ifdef _WIN32
	const int in_progress = WSAEWOULDBLOCK;
#else
	const int in_progress = EINPROGRESS;
#endif

	query->socket = TCP_OpenBrowserSocket(peer.ss_family);
	if (query->socket == INVALID_SOCKET)
		return false;
#ifdef SO_NOSIGPIPE
	{
		int enabled = 1;

		if (setsockopt(query->socket, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&enabled, sizeof(enabled)) == SOCKET_ERROR)
			return false;
	}
#endif
	query->started = now;
	if (connect(query->socket, (struct sockaddr *)&peer, length) == 0) {
		query->state = SB_PS_SEND;
		query->deadline = now + 3.5;
		return true;
	}
	query->state = SB_PS_CONNECT;
	query->deadline = now + 1.5;
	return qerrno == in_progress;
}

static qbool SB_PingstatusWrite(sb_pingstatus_query_t *query)
{
	static const char request[] = "pingstatus v=2\n";
	const size_t length = sizeof(request) - 1;
#ifdef MSG_NOSIGNAL
	const int flags = MSG_NOSIGNAL;
#else
	const int flags = 0;
#endif
	int sent;

	if (query->state == SB_PS_CONNECT) {
		int error;
		socklen_t size = sizeof(error);

		if (getsockopt(query->socket, SOL_SOCKET, SO_ERROR, (char *)&error, &size) == SOCKET_ERROR || error)
			return false;
		query->state = SB_PS_SEND;
		query->deadline = query->started + 3.5;
	}
	sent = send(query->socket, request + query->sent, (int)(length - query->sent), flags);
	if (sent <= 0)
		return sent == SOCKET_ERROR && SB_PingstatusWouldBlock();
	query->sent += sent;
	if (query->sent == length)
		query->state = SB_PS_READ;
	return true;
}

static qbool SB_PingstatusReadTCP(sb_pingstatus_query_t *query, sb_pingstatus_record_t record, void *context, double now)
{
	size_t old = query->received;
	int received;

	if (old < sizeof(query->header)) {
		received = recv(query->socket, (char *)query->header + old, (int)(sizeof(query->header) - old), 0);
		if (received <= 0)
			return received == SOCKET_ERROR && SB_PingstatusWouldBlock();
		query->received += received;
		if (query->received < sizeof(query->header))
			return true;
		query->length = SB_PingstatusBE(query->header + 5, 4);
		query->entries = SB_PingstatusBE(query->header + 9, 2);
		if (memcmp(query->header, "QWPS", 4) || query->header[4] != 2 || query->length > SB_PINGSTATUS_MAX_PAYLOAD ||
		    query->length < query->entries * 9 || query->length > query->entries * 21)
			return false;
		if (query->length && !(query->payload = malloc(query->length)))
			return false;
	}
	if (query->received < sizeof(query->header) + query->length) {
		size_t offset = query->received - sizeof(query->header);

		received = recv(query->socket, (char *)query->payload + offset, (int)(query->length - offset), 0);
		if (received <= 0 && !(received == SOCKET_ERROR && SB_PingstatusWouldBlock()))
			return false;
		if (received > 0)
			query->received += received;
	}
	if (query->received == sizeof(query->header) + query->length) {
		// Validate the full payload before adding any of its edges.
		if (!SB_PingstatusV2(query, NULL, NULL))
			return false;
		SB_PingstatusV2(query, record, context);
		SB_PingstatusSuccess(query);
	} else if (query->received > old) {
		query->deadline = min(query->started + 6.0, now + 2.0);
	}
	return true;
}

static void SB_PingstatusReadUDP(sb_pingstatus_query_t *query, sb_pingstatus_record_t record, void *context)
{
	byte packet[SB_PINGSTATUS_MAX_UDP + 1];
	int length = recv(query->socket, (char *)packet, sizeof(packet), 0);
	int i;

	if (length == SOCKET_ERROR && SB_PingstatusWouldBlock())
		return;
	if (length < 5 || length > SB_PINGSTATUS_MAX_UDP || (length - 5) % 8 ||
	    memcmp(packet, "\xff\xff\xff\xffn", 5)) {
		query->failed = true;
		return;
	}
	for (i = 5; i < length; i += 8) {
		const byte *entry = packet + i;
		netadr_t address = { .type = NA_IP };
		unsigned rtt = entry[6] | (entry[7] << 8);

		memcpy(address.ip, entry, sizeof(address.ip));
		address.port = htons(entry[4] | (entry[5] << 8));
		if (rtt < 0x8000 && address.port)
			record(context, query->from, &address, (int)rtt);
	}
	SB_PingstatusSuccess(query);
}

qbool SB_PingstatusCollect(const sb_route_target_t *targets, size_t count, double query_interval,
                           qbool (*cancelled)(void *), sb_pingstatus_record_t record, void *context,
                           sb_pingstatus_result_t *results)
{
	sb_pingstatus_query_t slots[SB_PINGSTATUS_SOCKETS] = { 0 };
	double next_tcp = 0, next_udp = 0;
	size_t next = 0, i;
	qbool complete = false;

	if (results)
		memset(results, 0, count * sizeof(*results));
	for (i = 0; i < SB_PINGSTATUS_SOCKETS; ++i)
		slots[i].socket = INVALID_SOCKET;
	while (!cancelled(context)) {
		double now = SB_PingstatusNow(), wake_at, wait;
		sb_pingstatus_query_t *free_slot = NULL, *udp = NULL;
		int max_socket = 0, ready;
		qbool active = false, watching = false;
		fd_set reads, writes, errors;
		struct timeval timeout;

		for (i = 0; i < SB_PINGSTATUS_SOCKETS; ++i) {
			sb_pingstatus_query_t *query = &slots[i];

			if (query->socket != INVALID_SOCKET && query->deadline <= now) {
				if (query->state != SB_PS_UDP)
					SB_PingstatusFallback(query, &targets[query->from - 1].address);
				else if (query->udp_attempts >= SB_PINGSTATUS_UDP_ATTEMPTS) {
					if (query->result && !query->failed)
						query->result->outcome = SB_PINGSTATUS_TIMEOUT;
					SB_PingstatusClose(query);
				}
			}
			if (query->socket == INVALID_SOCKET) {
				if (!free_slot)
					free_slot = query;
			} else if (query->state == SB_PS_UDP && query->deadline <= now &&
			           (!udp || query->udp_attempts < udp->udp_attempts ||
			            (query->udp_attempts == udp->udp_attempts && query->deadline < udp->deadline))) {
				udp = query;
			}
		}
		// Use the last actual send or start, so a delayed wake cannot accumulate a burst.
		if (udp && next_udp <= now) {
			if (udp->udp_attempts)
				SB_PingstatusReadUDP(udp, record, context);
			if (udp->socket != INVALID_SOCKET) {
				SB_PingstatusSendUDP(udp, SB_PingstatusNow());
				next_udp = SB_PingstatusNow() + query_interval;
			}
		}
		while (next < count && !targets[next].proxy)
			++next;
		if (free_slot && next < count && next_tcp <= now) {
			const sb_route_target_t *target = &targets[next++];

			*free_slot = (sb_pingstatus_query_t){ .socket = INVALID_SOCKET, .from = next };
			if (results) {
				free_slot->result = &results[next - 1];
				free_slot->result->outcome = SB_PINGSTATUS_ERROR;
			}
			if (!SB_PingstatusStartTCP(free_slot, &target->address, SB_PingstatusNow()))
				SB_PingstatusFallback(free_slot, &target->address);
			next_tcp = SB_PingstatusNow() + query_interval;
		}

		// Recheck cancellation at least every 25 ms, even with no socket ready to read.
		wake_at = now + 0.025;
		FD_ZERO(&reads);
		FD_ZERO(&writes);
		FD_ZERO(&errors);
		for (i = 0; i < SB_PINGSTATUS_SOCKETS; ++i) {
			const sb_pingstatus_query_t *query = &slots[i];

			if (query->socket == INVALID_SOCKET) {
				if (next < count)
					wake_at = min(wake_at, next_tcp);
				continue;
			}
			active = true;
			if (query->state == SB_PS_UDP && query->deadline <= now) {
				wake_at = min(wake_at, next_udp);
				// A proxy can still answer while its next UDP attempt is waiting for the rate limit.
				if (!query->udp_attempts)
					continue;
			} else {
				wake_at = min(wake_at, query->deadline);
			}
			watching = true;
#ifndef _WIN32
			max_socket = max(max_socket, query->socket);
#endif
			if (query->state == SB_PS_CONNECT || query->state == SB_PS_SEND) {
				FD_SET(query->socket, &writes);
				FD_SET(query->socket, &errors);
			} else {
				FD_SET(query->socket, &reads);
			}
		}
		if (!active && next == count) {
			complete = true;
			break;
		}
		now = SB_PingstatusNow();
		wait = max(0.0, wake_at - now);
		if (!watching) {
			if (wait > 0)
				SDL_Delay((Uint32)ceil(wait * 1000));
			continue;
		}
		timeout = (struct timeval){ 0, (int)ceil(wait * 1000000) };
		ready = select(max_socket + 1, &reads, &writes, &errors, &timeout);
		if (ready == SOCKET_ERROR && !SB_PingstatusWouldBlock())
			break;
		now = SB_PingstatusNow();
		for (i = 0; ready > 0 && i < SB_PINGSTATUS_SOCKETS; ++i) {
			sb_pingstatus_query_t *query = &slots[i];
			qbool ok = true;

			if (query->socket == INVALID_SOCKET ||
			    (query->deadline <= now &&
			     (query->state != SB_PS_UDP || query->udp_attempts >= SB_PINGSTATUS_UDP_ATTEMPTS)))
				continue;
			if (FD_ISSET(query->socket, &errors))
				ok = false;
			else if (FD_ISSET(query->socket, &writes))
				ok = SB_PingstatusWrite(query);
			else if (FD_ISSET(query->socket, &reads)) {
				if (query->state == SB_PS_UDP)
					SB_PingstatusReadUDP(query, record, context);
				else
					ok = SB_PingstatusReadTCP(query, record, context, now);
			}
			if (!ok)
				SB_PingstatusFallback(query, &targets[query->from - 1].address);
		}
	}
	for (i = 0; i < SB_PINGSTATUS_SOCKETS; ++i)
		SB_PingstatusClose(&slots[i]);
	return complete;
}
