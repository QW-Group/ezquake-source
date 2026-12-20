#include "quakedef.h"
#include "sb_list_dns.h"
#include "sb_source_master.h"
#include <SDL3/SDL.h>
#ifndef _WIN32
#include <poll.h>
#endif

#define SB_MASTER_DNS_TIMEOUT_MS 1000
#define SB_MASTER_WAIT_MS 25
#define SB_MASTER_MAX_RECORDS 65536

enum {
	SB_MASTER_LEGACY = 1,
	SB_MASTER_EXTENDED = 2,
	SB_MASTER_BOTH = SB_MASTER_LEGACY | SB_MASTER_EXTENDED
};

static qbool SB_MasterSend(socket_t socket, unsigned int requests)
{
	static const char legacy[] = "c\n";
	static const char extended[] = "\xff\xff\xff\xff"
								   "getserversExt FTE-Quake 3 empty full ipv4 ipv6";
	qbool sent = false;

	// Legacy masters expect the trailing NUL.
	if ((requests & SB_MASTER_LEGACY) && send(socket, legacy, sizeof(legacy), 0) >= 0) {
		sent = true;
	}
	if ((requests & SB_MASTER_EXTENDED) && send(socket, extended, sizeof(extended) - 1, 0) >= 0) {
		sent = true;
	}
	return sent;
}

static qbool SB_MasterParse(const byte *packet, size_t length, sb_list_input_t *list, unsigned int *replies)
{
	static const char legacy[] = "\xff\xff\xff\xff"
								 "d\n";
	static const char extended[] = "\xff\xff\xff\xff"
								   "getserversExtResponse";
	static const char end_marker[] = "\\EOT\0\0"; // Allow up to three trailing zero bytes.
	static const byte padding[5] = { 0 };
	const size_t original_count = list->numeric.count;
	qbool extended_reply = false;

	if (length >= sizeof(legacy) - 1 && !memcmp(packet, legacy, sizeof(legacy) - 1)) {
		packet += sizeof(legacy) - 1;
		length -= sizeof(legacy) - 1;
	}
	else if (length >= sizeof(extended) - 1 && !memcmp(packet, extended, sizeof(extended) - 1)) {
		packet += sizeof(extended) - 1;
		length -= sizeof(extended) - 1;
		extended_reply = true;
	}
	else {
		return true;
	}

	while (length) {
		struct sockaddr_storage storage = { 0 };
		size_t ip_length = sizeof(struct in_addr);
		netadr_t address;

		if (length <= (extended_reply ? 1 : sizeof(padding)) && !memcmp(packet, padding, length)) {
			break;
		}
		if (extended_reply) {
			if (length >= sizeof("\\EOT") - 1 && length <= sizeof(end_marker) && !memcmp(packet, end_marker, length)) {
				break;
			}
			if (*packet == '/') {
				ip_length = sizeof(struct in6_addr);
			}
			else if (*packet != '\\') {
				goto malformed;
			}
			++packet;
			--length;
		}
		if (length < ip_length + sizeof(address.port)) {
			goto malformed;
		}
		if (ip_length == sizeof(struct in6_addr)) {
			struct sockaddr_in6 *ipv6 = (struct sockaddr_in6 *)&storage;

			ipv6->sin6_family = AF_INET6;
			memcpy(&ipv6->sin6_addr, packet, ip_length);
			memcpy(&ipv6->sin6_port, packet + ip_length, sizeof(ipv6->sin6_port));
		}
		else {
			struct sockaddr_in *ipv4 = (struct sockaddr_in *)&storage;

			ipv4->sin_family = AF_INET;
			memcpy(&ipv4->sin_addr, packet, ip_length);
			memcpy(&ipv4->sin_port, packet + ip_length, sizeof(ipv4->sin_port));
		}
		SockadrToNetadr(&storage, &address);
		if (address.port && list->numeric.count < SB_MASTER_MAX_RECORDS && !SB_ListAddNumeric(list, &address)) {
			return false;
		}
		packet += ip_length + sizeof(address.port);
		length -= ip_length + sizeof(address.port);
	}
	if (list->numeric.count > original_count) {
		*replies |= extended_reply ? SB_MASTER_EXTENDED : SB_MASTER_LEGACY;
	}
	return true;

malformed:
	list->numeric.count = original_count;
	return true;
}

static qbool SB_MasterCollect(socket_t socket, sb_list_input_t *list, const sb_master_settings_t *settings,
                              Uint64 start, qbool (*cancelled)(void *), void *context)
{
	byte packet[65536];
	unsigned int replies = 0, attempt = 1;

	while (!cancelled(context)) {
		const Uint64 elapsed = SDL_GetTicks() - start;
		int ready, wait_ms, length;
#ifdef _WIN32
		WSAPOLLFD fd = { .fd = socket, .events = POLLIN };
		const int interrupted = WSAEINTR;
#else
		struct pollfd fd = { .fd = socket, .events = POLLIN };
		const int interrupted = EINTR;
#endif

		if (elapsed >= settings->timeout_ms || list->numeric.count == SB_MASTER_MAX_RECORDS) {
			break;
		}
		wait_ms = min(SB_MASTER_WAIT_MS, settings->timeout_ms - elapsed);
		if (attempt < settings->attempts && replies != SB_MASTER_BOTH) {
			unsigned int next = settings->timeout_ms * attempt / settings->attempts;

			if (elapsed >= next) {
				SB_MasterSend(socket, SB_MASTER_BOTH & ~replies);
				// Skip elapsed slots after a scheduling delay instead of sending a burst.
				do {
					++attempt;
					next = settings->timeout_ms * attempt / settings->attempts;
				} while (next <= elapsed);
			}
			wait_ms = min(wait_ms, (int)(next - elapsed));
		}
#ifdef _WIN32
		ready = WSAPoll(&fd, 1, wait_ms);
#else
		ready = poll(&fd, 1, wait_ms);
#endif
		if (!ready || (ready == SOCKET_ERROR && qerrno == interrupted)) {
			continue;
		}
		if (ready == SOCKET_ERROR || !(fd.revents & POLLIN)) {
			break;
		}
		length = recv(socket, (char *)packet, sizeof(packet), 0);
		if (length < 0) {
			break;
		}
		if (!SB_MasterParse(packet, length, list, &replies)) {
			return false;
		}
	}
	return !cancelled(context) && list->numeric.count != 0;
}

qbool SB_MasterFetch(const char *location, sb_list_input_t *list, const sb_master_settings_t *settings,
                     qbool (*cancelled)(void *), void *context)
{
	netadr_t master;
	struct sockaddr_storage peer;
	socklen_t peer_length;
	socket_t socket;
	qbool ok;
	Uint64 start;

	if (!settings->attempts ||
	    !SB_ResolveListEndpoint(location, PORT_MASTER, SB_MASTER_DNS_TIMEOUT_MS, &master, cancelled, context)) {
		return false;
	}
	peer_length = NetadrToSockadr(&master, &peer);
	socket = UDP_OpenSocketForFamilyEx(peer.ss_family, PORT_ANY, true);
	if (socket == INVALID_SOCKET) {
		return false;
	}
	// The connected UDP socket accepts replies from this master only.
	ok = connect(socket, (struct sockaddr *)&peer, peer_length) == 0 && !cancelled(context);
	start = SDL_GetTicks();
	ok = ok && SB_MasterSend(socket, SB_MASTER_BOTH) &&
	     SB_MasterCollect(socket, list, settings, start, cancelled, context);
	closesocket(socket);
	if (ok) {
		SB_ListFinish(list);
	}
	return ok;
}
