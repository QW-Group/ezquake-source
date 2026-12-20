#include "quakedef.h"
#include "sb_list_dns.h"
#include <SDL3/SDL.h>

#include <ares.h>
#ifndef _WIN32
#include <errno.h>
#include <poll.h>
#endif

#define SB_DNS_WAIT_MS 50
#define SB_DNS_LOOKUP_MS 5000

typedef struct {
	qbool done;
	int status;
	netadr_t address;
} sb_dns_result_t;

// Initialize on the client thread before starting either browser worker that resolves names.
static qbool list_dns_available;

void SB_ListDNSInit(void)
{
	list_dns_available = ares_library_init(ARES_LIB_INIT_ALL) == ARES_SUCCESS;
}

void SB_ListDNSShutdown(void)
{
	if (list_dns_available) {
		ares_library_cleanup();
		list_dns_available = false;
	}
}

static void SB_ListDNSResult(void *data, int status, int timeouts, struct ares_addrinfo *info)
{
	sb_dns_result_t *result = data;
	(void)timeouts;

	if (status == ARES_SUCCESS && info) {
		const struct ares_addrinfo_node *node;

		for (node = info->nodes; node; node = node->ai_next) {
			struct sockaddr_storage storage = {0};
			netadr_t address;

			if ((node->ai_family != AF_INET && node->ai_family != AF_INET6) ||
			    node->ai_addrlen > sizeof(storage))
				continue;

			memcpy(&storage, node->ai_addr, node->ai_addrlen);
			SockadrToNetadr(&storage, &address);

			// Match NET_StringToAdrList when it is asked for a single address.
			if (result->address.type == NA_INVALID || address.type == NA_IP) {
				result->address = address;
			}
			if (address.type == NA_IP)
				break;
		}
	}
	if (info)
		ares_freeaddrinfo(info);
	result->status = status;
	result->done = true;
}

static qbool SB_ListDNSDone(const sb_dns_result_t *ipv4, const sb_dns_result_t *ipv6)
{
	return ipv4->address.type != NA_INVALID || (ipv4->done && ipv6->done);
}

static qbool SB_ListDNSPoll(ares_channel channel, const sb_dns_result_t *ipv4, const sb_dns_result_t *ipv6)
{
	struct timeval maximum = {0, SB_DNS_WAIT_MS * 1000}, timeout;
	const struct timeval *deadline = ares_timeout(channel, &maximum, &timeout);
	const int wait_ms = (int)(deadline->tv_sec * 1000 + (deadline->tv_usec + 999) / 1000);
	ares_socket_t sockets[ARES_GETSOCK_MAXNUM];
#ifdef _WIN32
	WSAPOLLFD pollfds[ARES_GETSOCK_MAXNUM];
#else
	struct pollfd pollfds[ARES_GETSOCK_MAXNUM];
#endif
	const unsigned int interests = (unsigned int)ares_getsock(channel, sockets, ARES_GETSOCK_MAXNUM);
	int i, count = 0, ready = 0;

	for (i = 0; i < ARES_GETSOCK_MAXNUM; i++) {
		short events = 0;

		if (interests & (1u << i))
			events |= POLLIN;
		if (interests & (1u << (i + ARES_GETSOCK_MAXNUM)))
			events |= POLLOUT;
		if (events) {
			pollfds[count].fd = sockets[i];
			pollfds[count].events = events;
			pollfds[count].revents = 0;
			count++;
		}
	}
	if (count) {
#ifdef _WIN32
		ready = WSAPoll(pollfds, count, wait_ms);
		if (ready == SOCKET_ERROR)
			return WSAGetLastError() == WSAEINTR;
#else
		ready = poll(pollfds, count, wait_ms);
		if (ready < 0)
			return errno == EINTR;
#endif
	}
	else {
		SDL_Delay(wait_ms);
	}

	if (!ready)
		ares_process_fd(channel, ARES_SOCKET_BAD, ARES_SOCKET_BAD);

	for (i = 0; ready && !SB_ListDNSDone(ipv4, ipv6) && i < count; i++) {
		const short events = pollfds[i].revents;
		const short error = POLLERR | POLLHUP | POLLNVAL;

		if (events) {
			ares_process_fd(channel,
				(events & (POLLIN | error)) ? pollfds[i].fd : ARES_SOCKET_BAD,
				(events & (POLLOUT | error)) ? pollfds[i].fd : ARES_SOCKET_BAD);
		}
	}
	return true;
}

static qbool SB_DNSRetryable(int status)
{
	return status != ARES_SUCCESS && status != ARES_ENOTFOUND &&
	       status != ARES_ENODATA && status != ARES_ENONAME;
}

static qbool SB_ResolveName(ares_channel channel, sb_server_name_t *name, unsigned int timeout_ms,
                            qbool (*cancelled)(void *), void *context)
{
	struct ares_addrinfo_hints hints = { 0 };
	sb_dns_result_t ipv4 = { 0 }, ipv6 = { 0 };
	Uint64 start = SDL_GetPerformanceCounter();
	Uint64 budget = SDL_GetPerformanceFrequency() * timeout_ms / 1000;

	if (cancelled(context))
		return false;
	hints.ai_socktype = SOCK_DGRAM;
	// Keep the status of each family. An empty AAAA response must not hide an A timeout or SERVFAIL.
	hints.ai_family = AF_INET;
	ares_getaddrinfo(channel, name->host, NULL, &hints, SB_ListDNSResult, &ipv4);
	hints.ai_family = AF_INET6;
	ares_getaddrinfo(channel, name->host, NULL, &hints, SB_ListDNSResult, &ipv6);
	while (!SB_ListDNSDone(&ipv4, &ipv6) && !cancelled(context) &&
	       SDL_GetPerformanceCounter() - start < budget && SB_ListDNSPoll(channel, &ipv4, &ipv6)) {
	}
	if (!(ipv4.done && ipv6.done))
		ares_cancel(channel);
	if (cancelled(context))
		return false;

	name->address = ipv4.address.type != NA_INVALID ? ipv4.address : ipv6.address;
	if (name->address.type != NA_INVALID)
		name->address.port = htons(name->port ? name->port : PORT_SERVER);
	else
		name->retryable = SB_DNSRetryable(ipv4.status) || SB_DNSRetryable(ipv6.status);
	return true;
}

qbool SB_ResolveListNames(sb_list_input_t *input, qbool (*cancelled)(void *), void *context)
{
	ares_channel channel;
	size_t i;
	qbool ok = true;

	if (!input->name_count)
		return true;
	if (!list_dns_available || ares_init(&channel) != ARES_SUCCESS) {
		for (i = 0; i < input->name_count; ++i)
			input->names[i].retryable = true;
		return !cancelled(context);
	}
	for (i = 0; ok && i < input->name_count; ++i)
		ok = SB_ResolveName(channel, &input->names[i], SB_DNS_LOOKUP_MS, cancelled, context);
	ares_destroy(channel);
	return ok;
}

qbool SB_ResolveListEndpoint(const char *text, unsigned short default_port, unsigned int timeout_ms,
                            netadr_t *address, qbool (*cancelled)(void *), void *context)
{
	sb_server_name_t name = { 0 };
	ares_channel channel;
	qbool ok;

	if (cancelled(context))
		return false;
	if (NET_ParseNumericAdr(text, address)) {
		if (!address->port)
			address->port = htons(default_port);
		return true;
	}
	if (!SB_ParseServerName(text, &name) || !list_dns_available || ares_init(&channel) != ARES_SUCCESS)
		return false;
	if (!name.port)
		name.port = default_port;
	ok = SB_ResolveName(channel, &name, timeout_ms, cancelled, context);
	ares_destroy(channel);
	if (!ok || name.address.type == NA_INVALID)
		return false;
	*address = name.address;
	return true;
}
