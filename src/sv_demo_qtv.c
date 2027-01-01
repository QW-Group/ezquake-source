/*
This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the included (GNU.txt) GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

    
*/

//	sv_demo_qtv.c - misc QTV's code

#ifndef CLIENTONLY
#include "qwsvdef.h"
#include <limits.h>

#ifndef _WIN32
#include <poll.h>
#include <sys/un.h>
#endif

static void SV_ReverseAddressChanged(cvar_t *var, char *value, qbool *cancel);
void QTV_ReadInput(mvddest_t *d);

static cvar_t qtv_streamport     = {"qtv_streamport",      "0"};
static cvar_t qtv_maxstreams     = {"qtv_maxstreams",      "1"};
static cvar_t qtv_password       = {"qtv_password",         "", CVAR_NOTFROMSERVER | CVAR_NOUNSAFEEXPAND};
static cvar_t qtv_pendingtimeout = {"qtv_pendingtimeout",  "5"}; // 5  seconds must be enough
static cvar_t qtv_sayenabled     = {"qtv_sayenabled",      "0"}; // allow mod to override GameStarted() logic
cvar_t qtv_streamtimeout         = {"qtv_streamtimeout",  "45"}; // 45 seconds
static cvar_t qtv_reverse_address = {"qtv_reverse_address", "", CVAR_NOTFROMSERVER, SV_ReverseAddressChanged};

static unsigned short int	listenport		= 0;
static double				warned_time		= 0;

static qbool SV_QTVRetryIO(int error)
{
#ifdef _WIN32
	return error == WSAEWOULDBLOCK || error == WSAEINTR;
#else
	return error == EWOULDBLOCK || error == EAGAIN || error == EINTR;
#endif
}

static mvddest_t *SV_AllocStream(socket_t sock, netadr_t na)
{
	static int lastdest = 0;
	mvddest_t *dst;

	dst = (mvddest_t *) Q_malloc(sizeof(mvddest_t));
	dst->desttype = DEST_STREAM;
	dst->socket = sock;
	dst->maxcachesize = (int)qtv_stream_max_queue_size.value * 1024;
	dst->cachesize = min(dst->maxcachesize, 65536);
	dst->cache = Q_tryrealloc(NULL, dst->cachesize);
	if (!dst->cache) {
		Q_free(dst);
		return NULL;
	}
	memset(dst->cache, 0, dst->cachesize);
	dst->io_time = Sys_DoubleTime();
	dst->id = ++lastdest;
	dst->na = na;

	return dst;
}

static mvddest_t *SV_InitStream (socket_t socket1, netadr_t na, char *userinfo)
{
	int count;
	mvddest_t *dst;
	char name[sizeof(dst->qtvname)];
	char address[sizeof(dst->qtvaddress)];
	int streamid = 0;

	// extract name
	strlcpy(name, Info_ValueForKey(userinfo, "name"), sizeof(name));
	strlcpy(address, Info_ValueForKey(userinfo, "address"), sizeof(address));
	streamid = atoi(Info_ValueForKey(userinfo, "streamid"));

	count = 0;
	for (dst = demo.dest; dst; dst = dst->nextdest)
	{
		if (dst->desttype == DEST_STREAM && !dst->reverse)
		{
			if (name[0] && !strcasecmp(name, dst->qtvname))
				return NULL; // duplicate name, well empty names may still duplicates...

			count++;
		}
	}

	if ((int)qtv_maxstreams.value > 0 && count >= (int)qtv_maxstreams.value)
		return NULL; //sorry

	dst = SV_AllocStream(socket1, na);
	if (!dst) {
		return NULL;
	}

	strlcpy(dst->qtvname, name, sizeof(dst->qtvname));
	strlcpy(dst->qtvaddress, address, sizeof(dst->qtvaddress));
	dst->qtvstreamid = streamid;

	if (dst->qtvname[0])
		Con_Printf ("Connected to QTV(%s)\n", dst->qtvname);
	else
		Con_Printf ("Connected to QTV\n");

	return dst;
}

static void SV_MVD_InitPendingStream (socket_t socket1, netadr_t na, qbool must_be_qizmo_tcp_connect)
{
	mvdpendingdest_t *dst;
	unsigned int i;
	dst = (mvdpendingdest_t*) Q_malloc(sizeof(mvdpendingdest_t));
	dst->socket = socket1;
	dst->io_time = Sys_DoubleTime();
	dst->na = na;
	dst->must_be_qizmo_tcp_connect = must_be_qizmo_tcp_connect;

	for (i = 0; i < sizeof(dst->challenge)-1; i++)
		dst->challenge[i] = rand()%(127-33) + 33;	//generate a random challenge
	dst->challenge[i] = '\0';

	dst->nextdest = demo.pendingdest;
	demo.pendingdest = dst;
}

static void SV_MVDClosePullStreams(void)
{
	mvddest_t *d;
	mvdpendingdest_t *p;

	for (d = demo.dest; d; d = d->nextdest)
		if (!d->error && d->desttype == DEST_STREAM && !d->reverse)
			d->error = true; // mark demo stream dest to close later

	for (p = demo.pendingdest; p; p = p->nextdest)
		if (!p->error)
			p->error = true; // mark pending dest to close later
}

#define QTV_REVERSE_TIMEOUT_MS 5000
#define QTV_REVERSE_MAX_RETRY 8
#define QTV_REVERSE_KEY_SIZE 32
#define QTV_REVERSE_AUTH "HMAC-SHA3-256"
#define QTV_REVERSE_HELLO "QTV\nVERSION: 1\nREVERSE\n"

typedef struct {
	socket_t sock;
	struct sockaddr_storage peer;
	const char *error;
	char name[sizeof(((mvddest_t *)0)->qtvname)];
	char address[sizeof(((mvddest_t *)0)->qtvaddress)];
	int streamid;
	char input[MAX_PROXY_INBUFFER];
	int input_size;
} reverse_result_t;

static struct {
	double retry_at;
	double retry_delay;
	double connected_at;
	byte secret[QTV_REVERSE_KEY_SIZE];
	qbool has_secret;
	qbool streaming;
} reverse;

static struct {
	sys_mutex_t mutex;
	qbool mutex_initialized;
	// Game thread only. An attempt has started and its result has yet to be collected.
	qbool running;
	qbool discard_result;
	qbool result_ready;
	reverse_result_t result;
	// The worker reads this configuration snapshot until it publishes its result.
	char host[254]; // TCP host or absolute Unix socket path
	char service[6];
	byte secret[QTV_REVERSE_KEY_SIZE];
} reverse_job;

static int SV_ReverseNumber(const char *value, int max)
{
	int number = 0;

	for (; *value; value++) {
		int digit = *value - '0';

		if (digit < 0 || digit > 9 || number > (max - digit) / 10) {
			return 0;
		}
		number = number * 10 + digit;
	}
	return number;
}

static const char *SV_ReversePort(const char *address, size_t *host_size)
{
	const char *port = strrchr(address, ':');
	const char *p;
	qbool bracketed = address[0] == '[';

	if (!port || port == address || !SV_ReverseNumber(port + 1, 65535)) {
		return NULL;
	}
	if (bracketed && (port - address < 3 || port[-1] != ']')) {
		return NULL;
	}
	for (p = address + bracketed; p < port - bracketed; p++) {
		unsigned char ch = (unsigned char)*p;

		if (ch <= ' ' || ch == 127 || strchr("\"\\;@/?#[]", ch) || (!bracketed && ch == ':')) {
			return NULL;
		}
	}
	if (host_size) {
		*host_size = port - address - 2 * bracketed;
	}
	return port + 1;
}

#ifndef _WIN32
static const char *SV_ReverseUnixPath(const char *address)
{
	static const char prefix[] = "unix:";
	const char *path;

	if (strncmp(address, prefix, sizeof(prefix) - 1)) {
		return NULL;
	}
	path = address + sizeof(prefix) - 1;
	return path[0] == '/' && strlen(path) < sizeof(((struct sockaddr_un *)0)->sun_path) ? path : NULL;
}
#endif

static mvddest_t *SV_ReverseDest(void)
{
	mvddest_t *d;

	for (d = demo.dest; d; d = d->nextdest) {
		if (d->desttype == DEST_STREAM && d->reverse) {
			return d;
		}
	}
	return NULL;
}

static void SV_ReverseConfigChanged(void)
{
	mvddest_t *d = SV_ReverseDest();

	if (d) {
		d->error = true;
	}
	if (reverse_job.running) {
		Sys_MutexLock(&reverse_job.mutex);
		// A worker still in DNS or socket I/O closes its own socket on return.
		reverse_job.discard_result = true;
		if (reverse_job.result_ready && reverse_job.result.sock != INVALID_SOCKET) {
			closesocket(reverse_job.result.sock);
			reverse_job.result.sock = INVALID_SOCKET;
		}
		Sys_MutexUnlock(&reverse_job.mutex);
	}
	reverse.streaming = false;
	reverse.retry_at = 0;
	reverse.retry_delay = 0;
}

static void SV_ReverseAddressChanged(cvar_t *var, char *value, qbool *cancel)
{
	if (*value) {
		size_t host_size;
		qbool valid = SV_ReversePort(value, &host_size) && host_size < sizeof(reverse_job.host);

#ifndef _WIN32
		valid = valid || SV_ReverseUnixPath(value);
#endif
		if (!valid) {
			Con_Printf("qtv_reverse_address expects host:port or [IPv6]:port"
#ifndef _WIN32
			           ", or unix:/absolute/path within the platform socket path limit"
#endif
			           ".\n");
			*cancel = true;
			return;
		}
	}
	if (strcmp(var->string, value)) {
		SV_ReverseConfigChanged();
	}
}

static int SV_ReverseHexDigit(unsigned char digit)
{
	if (digit >= '0' && digit <= '9') {
		return digit - '0';
	}
	digit = tolower(digit);
	if (digit >= 'a' && digit <= 'f') {
		return digit - 'a' + 10;
	}
	return -1;
}

static qbool SV_ReverseDecode(const char *text, byte data[QTV_REVERSE_KEY_SIZE])
{
	int i;

	if (strlen(text) != 2 * QTV_REVERSE_KEY_SIZE) {
		return false;
	}
	for (i = 0; i < QTV_REVERSE_KEY_SIZE; i++) {
		int hi = SV_ReverseHexDigit(text[2 * i]);
		int lo = SV_ReverseHexDigit(text[2 * i + 1]);

		if (hi < 0 || lo < 0) {
			return false;
		}
		data[i] = (hi << 4) | lo;
	}
	return true;
}

static void SV_ReverseSecret_f(void)
{
	extern redirect_t sv_redirected;
	byte secret[QTV_REVERSE_KEY_SIZE];

	// The same executable can receive commands as a client or run local gamecode.
	if (sv_redirected != RD_NONE || (cbuf_current && cbuf_current != &cbuf_main)) {
		Con_Printf("Configure qtv_reverse_secret from a local configuration file.\n");
		return;
	}
	if (Cmd_Argc() != 2 || (*Cmd_Argv(1) && !SV_ReverseDecode(Cmd_Argv(1), secret))) {
		Con_Printf("Usage: qtv_reverse_secret <64 hex digits or \"\">\n");
		return;
	}
	if (!*Cmd_Argv(1)) {
		memset(reverse.secret, 0, sizeof(reverse.secret));
		reverse.has_secret = false;
	}
	else {
		if (reverse.has_secret && !memcmp(reverse.secret, secret, sizeof(secret))) {
			return;
		}
		memcpy(reverse.secret, secret, sizeof(reverse.secret));
		reverse.has_secret = true;
	}
	SV_ReverseConfigChanged();
}

static void SV_ReverseProof(const byte *secret, const byte *challenge, char *hex)
{
	static const char digits[] = "0123456789abcdef";
	// HMAC uses the SHA3-256 rate of 136 bytes as its block size.
	byte pad[136];
	byte inner[QTV_REVERSE_KEY_SIZE];
	sha3_context context;
	const byte *digest;
	int i;

	memset(pad, 0x36, sizeof(pad));
	for (i = 0; i < QTV_REVERSE_KEY_SIZE; i++) {
		pad[i] ^= secret[i];
	}
	sha3_Init256(&context);
	sha3_Update(&context, pad, sizeof(pad));
	sha3_Update(&context, challenge, QTV_REVERSE_KEY_SIZE);
	memcpy(inner, sha3_Finalize(&context), sizeof(inner));

	memset(pad, 0x5c, sizeof(pad));
	for (i = 0; i < QTV_REVERSE_KEY_SIZE; i++) {
		pad[i] ^= secret[i];
	}
	sha3_Init256(&context);
	sha3_Update(&context, pad, sizeof(pad));
	sha3_Update(&context, inner, sizeof(inner));
	digest = sha3_Finalize(&context);
	for (i = 0; i < QTV_REVERSE_KEY_SIZE; i++) {
		hex[2 * i] = digits[digest[i] >> 4];
		hex[2 * i + 1] = digits[digest[i] & 15];
	}
	hex[2 * QTV_REVERSE_KEY_SIZE] = '\0';
}

// Sys_DoubleTime uses mutable timer state on some platforms.
static uint64_t SV_ReverseClock(void)
{
#ifdef _WIN32
	return GetTickCount64();
#else
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
#endif
}

static void SV_ReverseFailed(double now, const char *reason)
{
	static uint32_t retry_random;
	double jitter;

	// Keep reconnect jitter independent of the game's random sequence.
	if (!retry_random) {
		retry_random = (uint32_t)Sys_TimestampMilliseconds() ^ ((uint32_t)net_local_sv_ipadr.port << 16);
	}
	retry_random = retry_random * 1664525u + 1013904223u;
	jitter = 0.8 + 0.2 * (retry_random / (double)UINT32_MAX);
	reverse.retry_delay = reverse.retry_delay ? min(2 * reverse.retry_delay, QTV_REVERSE_MAX_RETRY) : 1;
	reverse.retry_at = now + jitter * reverse.retry_delay;
	Con_Printf("Reverse QTV: %s, retrying in %.1f seconds.\n", reason, reverse.retry_at - now);
}

// Only the worker waits on the handshake socket.
static qbool SV_ReverseWait(socket_t sock, qbool writing, uint64_t deadline)
{
	for (;;) {
		uint64_t now = SV_ReverseClock();
		int ready, remaining;
#ifdef _WIN32
		fd_set sockets, errors;
		struct timeval timeout;
#else
		struct pollfd fd = {sock, writing ? POLLOUT : POLLIN, 0};
#endif

		if (now >= deadline) {
			return false;
		}
		remaining = (int)(deadline - now);
#ifdef _WIN32
		FD_ZERO(&sockets);
		FD_ZERO(&errors);
		FD_SET(sock, &sockets);
		FD_SET(sock, &errors);
		timeout.tv_sec = remaining / 1000;
		timeout.tv_usec = (remaining % 1000) * 1000;
		ready = select(0, writing ? NULL : &sockets, writing ? &sockets : NULL, &errors, &timeout);
#else
		ready = poll(&fd, 1, remaining);
#endif
		if (ready >= 0 || !SV_QTVRetryIO(qerrno)) {
			return ready > 0;
		}
	}
}

static qbool SV_ReverseConnect(socket_t sock, const struct sockaddr *address, socklen_t address_size, uint64_t deadline)
{
	unsigned long nonblocking = 1;
	int error;
	socklen_t error_size = sizeof(error);

	if (ioctlsocket(sock, FIONBIO, &nonblocking) == SOCKET_ERROR) {
		return false;
	}
	if (connect(sock, address, address_size) == 0) {
		return true;
	}
	error = qerrno;
#ifdef _WIN32
	if (error != WSAEWOULDBLOCK) {
#else
	if (error != EINPROGRESS && error != EINTR) {
#endif
		return false;
	}
	return SV_ReverseWait(sock, true, deadline) &&
	       getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&error, &error_size) == 0 && !error;
}

static qbool SV_ReverseDiscarded(void)
{
	qbool discard;

	Sys_MutexLock(&reverse_job.mutex);
	discard = reverse_job.discard_result;
	Sys_MutexUnlock(&reverse_job.mutex);
	return discard;
}

#ifndef _WIN32
static const char *SV_ReverseDialUnix(reverse_result_t *result)
{
	struct sockaddr_un address = {0};
	socket_t sock;

	address.sun_family = AF_UNIX;
	strlcpy(address.sun_path, reverse_job.host, sizeof(address.sun_path));
	sock = Sys_OpenSocket(AF_UNIX, SOCK_STREAM, 0);
	if (sock == INVALID_SOCKET) {
		return "could not open the proxy Unix socket";
	}
	if (SV_ReverseDiscarded() ||
	    !SV_ReverseConnect(sock, (const struct sockaddr *)&address, sizeof(address),
	                       SV_ReverseClock() + QTV_REVERSE_TIMEOUT_MS)) {
		closesocket(sock);
		return "could not connect to the proxy Unix socket";
	}
	result->sock = sock;
	result->peer.ss_family = AF_UNIX;
	return NULL;
}
#endif

static const char *SV_ReverseDial(reverse_result_t *result)
{
	const int families[] = {AF_INET, AF_INET6};
	struct addrinfo hints = {0};
	struct addrinfo *addresses, *address;
	size_t remaining = 0, i;
	uint64_t deadline;

#ifndef _WIN32
	if (reverse_job.host[0] == '/') {
		return SV_ReverseDialUnix(result);
	}
#endif
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_NUMERICSERV;
	if (getaddrinfo(reverse_job.host, reverse_job.service, &hints, &addresses)) {
		return "could not resolve the proxy address";
	}
	for (address = addresses; address; address = address->ai_next) {
		if (address->ai_family == AF_INET || address->ai_family == AF_INET6) {
			remaining++;
		}
	}

	deadline = SV_ReverseClock() + QTV_REVERSE_TIMEOUT_MS;
	// Preserve the IPv4 connection preference for hostnames with both families.
	for (i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
		for (address = addresses; address; address = address->ai_next) {
			struct sockaddr_storage peer = {0};
			socklen_t peer_size;
			uint64_t now, address_deadline;
			socket_t sock;

			if (address->ai_addrlen > sizeof(peer)) {
				continue;
			}
			peer_size = (socklen_t)address->ai_addrlen;
			memcpy(&peer, address->ai_addr, peer_size);
			// A mapped address needs an IPv4 socket on Windows.
			if (peer.ss_family == AF_INET6) {
				netadr_t netadr;

				SockadrToNetadr(&peer, &netadr);
				if (netadr.type == NA_IP) {
					peer_size = NetadrToSockadr(&netadr, &peer);
				}
			}
			if (peer.ss_family != families[i]) {
				continue;
			}
			now = SV_ReverseClock();
			if (now >= deadline || SV_ReverseDiscarded()) {
				goto done;
			}
			// Share the remaining time across both families.
			address_deadline = now + max(1, (deadline - now) / remaining);
			remaining--;
			sock = Sys_OpenSocket(peer.ss_family, SOCK_STREAM, address->ai_protocol);
			if (sock == INVALID_SOCKET) {
				continue;
			}
			if (SV_ReverseConnect(sock, (const struct sockaddr *)&peer, peer_size, address_deadline)) {
				result->sock = sock;
				result->peer = peer;
				goto done;
			}
			closesocket(sock);
		}
	}

done:
	freeaddrinfo(addresses);
	return result->sock == INVALID_SOCKET ? "could not connect to any proxy TCP address" : NULL;
}

// Read the expected set of fields once each, independent of their order.
static qbool SV_ReverseFields(char *header, const char *const *keys, char **values, int count)
{
	const char initial[] = "QTVSV 1\n";
	char *line, *end;
	int i;

	if (strncmp(header, initial, sizeof(initial) - 1)) {
		return false;
	}
	for (line = header + sizeof(initial) - 1; *line; line = end + 1) {
		end = strchr(line, '\n');
		if (!end) {
			return false;
		}
		*end = '\0';
		for (i = 0; i < count; i++) {
			size_t length = strlen(keys[i]);

			if (!strncmp(line, keys[i], length)) {
				if (values[i]) {
					return false;
				}
				values[i] = line + length;
				break;
			}
		}
		if (i == count) {
			return false;
		}
	}
	for (i = 0; i < count; i++) {
		if (!values[i]) {
			return false;
		}
	}
	return true;
}

static qbool SV_ReverseUserinfo(char *info, reverse_result_t *result)
{
	size_t length = strlen(info);
	char *key, *value, *next;

	if (length < 3 || info[0] != '"' || info[1] != '\\' || info[length - 1] != '"') {
		return false;
	}
	info[length - 1] = '\0';
	for (key = info + 2; key; key = next) {
		value = strchr(key, '\\');
		if (!value) {
			return false;
		}
		*value++ = '\0';
		for (next = value; *next && *next != '\\'; next++) {
			unsigned char ch = (unsigned char)*next;

			if (ch < ' ' || ch == 127 || ch == '"' || ch == ';') {
				return false;
			}
		}
		length = next - value;
		if (!length) {
			return false;
		}
		if (*next) {
			*next++ = '\0';
		}
		else {
			next = NULL;
		}

		if (!strcmp(key, "name") && !result->name[0] && length < sizeof(result->name)) {
			memcpy(result->name, value, length + 1);
		}
		else if (!strcmp(key, "address") && !result->address[0] && length < sizeof(result->address) &&
		         SV_ReversePort(value, NULL)) {
			memcpy(result->address, value, length + 1);
		}
		else if (!strcmp(key, "streamid") && !result->streamid) {
			result->streamid = SV_ReverseNumber(value, INT_MAX);
			if (!result->streamid) {
				return false;
			}
		}
		else {
			return false;
		}
	}
	return result->name[0] && result->address[0] && result->streamid;
}

static qbool SV_ReverseWrite(socket_t sock, const char *data, int size, uint64_t deadline)
{
	while (size && SV_ReverseWait(sock, true, deadline)) {
		int len = send(sock, data, size, 0);

		if (len < 0 && SV_QTVRetryIO(qerrno)) {
			continue;
		}
		if (len <= 0) {
			return false;
		}
		data += len;
		size -= len;
	}
	return size == 0;
}

// Return the header length, including the terminating blank line and excluding any tail.
static int SV_ReverseReadHeader(reverse_result_t *result, uint64_t deadline)
{
	char *input = result->input;

	result->input_size = 0;
	while (result->input_size < sizeof(result->input) && SV_ReverseWait(result->sock, false, deadline)) {
		int scan = max(0, result->input_size - 1);
		int len = recv(result->sock, input + result->input_size, sizeof(result->input) - result->input_size, 0);

		if (len < 0 && SV_QTVRetryIO(qerrno)) {
			continue;
		}
		if (len <= 0) {
			break;
		}
		result->input_size += len;
		for (; scan + 1 < result->input_size; scan++) {
			if (input[scan] == '\n' && input[scan + 1] == '\n') {
				if (memchr(input, '\0', scan + 2)) {
					return 0;
				}
				input[scan + 1] = '\0';
				return scan + 2;
			}
		}
	}
	return 0;
}

static qbool SV_ReverseRejected(const char *header)
{
	return !strncmp(header, "QTVSV 1\nPERROR:", sizeof("QTVSV 1\nPERROR:") - 1) ||
	       !strncmp(header, "QTVSV 1\nTERROR:", sizeof("QTVSV 1\nTERROR:") - 1);
}

static const char *SV_ReverseHandshake(reverse_result_t *result)
{
	static const char hello[] = QTV_REVERSE_HELLO "\n";
	static const char proof_format[] = QTV_REVERSE_HELLO "AUTH: " QTV_REVERSE_AUTH "\nRESPONSE: %s\n\n";
	static const char *const challenge_keys[] = {"AUTH: ", "CHALLENGE: "};
	static const char *const approval_keys[] = {"VERSION: ", "REVERSED", "USERINFO: "};
	char *challenge_fields[2] = {0}, *approval_fields[3] = {0};
	byte challenge[QTV_REVERSE_KEY_SIZE];
	char proof[2 * QTV_REVERSE_KEY_SIZE + 1];
	char response[sizeof(proof_format) + sizeof(proof)];
	uint64_t deadline = SV_ReverseClock() + QTV_REVERSE_TIMEOUT_MS;
	int size;

	if (!SV_ReverseWrite(result->sock, hello, sizeof(hello) - 1, deadline)) {
		return "could not send the reverse request";
	}
	size = SV_ReverseReadHeader(result, deadline);
	if (!size) {
		return "could not read the proxy challenge";
	}
	if (SV_ReverseRejected(result->input)) {
		return "the proxy rejected the reverse request";
	}
	if (size != result->input_size || !SV_ReverseFields(result->input, challenge_keys, challenge_fields, 2) ||
	    strcmp(challenge_fields[0], QTV_REVERSE_AUTH) || !SV_ReverseDecode(challenge_fields[1], challenge)) {
		return "invalid proxy challenge";
	}

	if (SV_ReverseDiscarded()) {
		return "configuration changed";
	}
	SV_ReverseProof(reverse_job.secret, challenge, proof);
	snprintf(response, sizeof(response), proof_format, proof);
	if (!SV_ReverseWrite(result->sock, response, strlen(response), deadline)) {
		return "could not send the reverse proof";
	}
	size = SV_ReverseReadHeader(result, deadline);
	if (!size) {
		return "could not read the proxy approval";
	}
	if (SV_ReverseRejected(result->input)) {
		return "the proxy refused the reverse stream";
	}
	if (!SV_ReverseFields(result->input, approval_keys, approval_fields, 3) ||
	    strcmp(approval_fields[0], "1") || approval_fields[1][0]) {
		return "invalid proxy approval";
	}
	if (!SV_ReverseUserinfo(approval_fields[2], result)) {
		return "invalid proxy USERINFO";
	}
	result->input_size -= size;
	memmove(result->input, result->input + size, result->input_size);
	return NULL;
}

static int SV_ReverseWorker(void *unused)
{
	reverse_result_t result = {0};

	result.sock = INVALID_SOCKET;
	result.error = SV_ReverseDial(&result);
	if (!result.error && !SV_ReverseDiscarded()) {
		result.error = SV_ReverseHandshake(&result);
	}
	Sys_MutexLock(&reverse_job.mutex);
	if ((result.error || reverse_job.discard_result) && result.sock != INVALID_SOCKET) {
		closesocket(result.sock);
		result.sock = INVALID_SOCKET;
	}
	memset(reverse_job.secret, 0, sizeof(reverse_job.secret));
	reverse_job.result = result;
	reverse_job.result_ready = true;
	Sys_MutexUnlock(&reverse_job.mutex);
	return 0;
}

// The recorder takes over the nonblocking socket only after the worker finishes.
static const char *SV_ReverseStartStream(const reverse_result_t *result, double now)
{
	char begin[] = "QTVSV 1\nBEGIN\n\n";
	mvddest_t *d;
	netadr_t na = {0};

	if (result->peer.ss_family == AF_INET || result->peer.ss_family == AF_INET6) {
		if (!TCP_Set_KEEPALIVE(result->sock)) {
			closesocket(result->sock);
			return "could not set TCP keepalive";
		}
		SockadrToNetadr(&result->peer, &na);
	}
	else {
		na.type = NA_LOOPBACK;
	}
	d = SV_AllocStream(result->sock, na);
	if (!d) {
		closesocket(result->sock);
		return "could not allocate the reverse destination";
	}
	d->reverse = true;
	memcpy(d->inbuffer, result->input, result->input_size);
	d->inbuffersize = result->input_size;
	if (!DemoWriteDest(begin, sizeof(begin) - 1, d) || !SV_MVD_Record(d, false)) {
		DestClose(d, false);
		return "could not start the reverse recording";
	}
	// Signon can stop the recorder and release its destinations.
	d = SV_ReverseDest();
	if (!d || d->error) {
		return "could not queue the initial signon";
	}
	strlcpy(d->qtvname, result->name, sizeof(d->qtvname));
	strlcpy(d->qtvaddress, result->address, sizeof(d->qtvaddress));
	d->qtvstreamid = result->streamid;
	reverse.streaming = true;
	reverse.connected_at = now;
	Con_Printf("Reverse QTV stream %d connected.\n", d->id);
	return NULL;
}

static void SV_ReverseCollect(double now)
{
	reverse_result_t result;
	qbool discard;
	const char *error;

	if (!Sys_MutexTryLock(&reverse_job.mutex)) {
		return;
	}
	if (!reverse_job.result_ready) {
		Sys_MutexUnlock(&reverse_job.mutex);
		return;
	}
	result = reverse_job.result;
	discard = reverse_job.discard_result;
	reverse_job.running = false;
	Sys_MutexUnlock(&reverse_job.mutex);

	if (discard || sv.demo_format < 0) {
		if (result.sock != INVALID_SOCKET) {
			closesocket(result.sock);
		}
		return;
	}
	error = result.error;
	if (!error) {
		error = SV_ReverseStartStream(&result, now);
	}
	if (error) {
		SV_ReverseFailed(now, error);
	}
}

static void SV_ReversePoll(void)
{
	const char *address = qtv_reverse_address.string;
#ifndef _WIN32
	const char *path;
#endif
	const char *port;
	size_t host_size;
	double now;

	if (!reverse_job.running && !reverse.streaming && !*address) {
		return;
	}
	now = Sys_DoubleTime();
	if (reverse_job.running) {
		SV_ReverseCollect(now);
		return;
	}
	if (reverse.streaming) {
		mvddest_t *d = SV_ReverseDest();

		if (d && !d->error) {
			QTV_ReadInput(d);
		}
		if (!d || d->error) {
			reverse.streaming = false;
			if (now - reverse.connected_at >= QTV_REVERSE_MAX_RETRY) {
				reverse.retry_delay = 0;
			}
			SV_ReverseFailed(now, "stream disconnected");
		}
		return;
	}
	if (!*address || !reverse.has_secret || now < reverse.retry_at || sv.demo_format < 0 || SV_ReverseDest()) {
		return;
	}

#ifndef _WIN32
	path = SV_ReverseUnixPath(address);
	if (path) {
		strlcpy(reverse_job.host, path, sizeof(reverse_job.host));
		reverse_job.service[0] = '\0';
	}
	else
#endif
	{
		port = SV_ReversePort(address, &host_size);
		if (!port || host_size >= sizeof(reverse_job.host)) {
			return;
		}
		memcpy(reverse_job.host, address + (address[0] == '['), host_size);
		reverse_job.host[host_size] = '\0';
		snprintf(reverse_job.service, sizeof(reverse_job.service), "%d", SV_ReverseNumber(port, 65535));
	}
	memcpy(reverse_job.secret, reverse.secret, sizeof(reverse_job.secret));
	reverse_job.discard_result = false;
	reverse_job.result_ready = false;
	if (!reverse_job.mutex_initialized) {
		if (!Sys_MutexInit(&reverse_job.mutex)) {
			memset(reverse_job.secret, 0, sizeof(reverse_job.secret));
			SV_ReverseFailed(now, "could not create the handshake mutex");
			return;
		}
		reverse_job.mutex_initialized = true;
	}
	if (Sys_CreateDetachedThread(SV_ReverseWorker, NULL)) {
		memset(reverse_job.secret, 0, sizeof(reverse_job.secret));
		SV_ReverseFailed(now, "could not start the handshake worker");
		return;
	}
	reverse_job.running = true;
}

void SV_QTV_ShutdownReverse(void)
{
	mvddest_t **link;

	SV_ReverseConfigChanged();
	for (link = &demo.dest; *link; link = &(*link)->nextdest) {
		mvddest_t *d = *link;

		if (d->desttype == DEST_STREAM && d->reverse) {
			*link = d->nextdest;
			DestClose(d, false);
			break;
		}
	}
}

static void SV_CheckQTVPort(void)
{
	// so user can't specify something stupid
	unsigned short int streamport = bound(0, (unsigned short int)qtv_streamport.value, 65534);

	if (streamport == listenport) {
		// Retry only the missing listener so streams on the other family keep running.
		if (streamport && NET_TCPListenSocketMissing() && warned_time + 10 < Sys_DoubleTime()) {
			warned_time = Sys_DoubleTime();
			NET_OpenServer_TCP(listenport);
		}
		return;
	}

	SV_MVDClosePullStreams();
	warned_time = Sys_DoubleTime();
	listenport = streamport;
	NET_InitServer_TCP(listenport);
}

static void SV_MVDStream_Accepted(socket_t client, const struct sockaddr_storage *addr)
{
	qbool must_be_qizmo_tcp_connect = false;
	netadr_t na;
	int count;
	mvddest_t *dest;
	unsigned long _true = true;

	if (ioctlsocket (client, FIONBIO, &_true) == SOCKET_ERROR) {
		Con_Printf ("SV_MVDStream_Poll: ioctl FIONBIO: (%i): %s\n", qerrno, strerror (qerrno));
		closesocket(client);
		return;
	}

	if (!TCP_Set_KEEPALIVE(client))
	{
		Con_Printf ("SV_MVDStream_Poll: TCP_Set_KEEPALIVE: failed\n");
		closesocket(client);
		return;
	}

	if ((int)qtv_maxstreams.value > 0)
	{
		count = 0;
		for (dest = demo.dest; dest; dest = dest->nextdest)
		{
			if (dest->desttype == DEST_STREAM && !dest->reverse)
			{
				count++;
			}
		}

		if (count >= (int)qtv_maxstreams.value)
		{
			// we use + 3 so there qizmo tcp connection have chance...
			if (count >= (int)qtv_maxstreams.value + 3)
			{
				//sorry, there really way too much connections
				char *goawaymessage = "QTVSV 1\nERROR: This server enforces a limit on the number of proxies connected at any one time. Please try again later\n\n";

				send(client, goawaymessage, strlen(goawaymessage), 0);
				closesocket(client);
				return;
			}
			else
			{
				// ok, give qizmo tcp connect a chance, but only and only for tcp connect
				must_be_qizmo_tcp_connect = true;
			}
		}
	}

	SockadrToNetadr(addr, &na);
	Con_Printf("MVD streaming client connected from %s\n", NET_AdrToString(na));

	SV_MVD_InitPendingStream(client, na, must_be_qizmo_tcp_connect);
}

void SV_MVDStream_Poll (void)
{
	int i;

	if (sv.state != ss_active)
		return;

	SV_ReversePoll();
	SV_CheckQTVPort();

	if (!NET_HasTCPListenSocket()) {
		SV_MVDClosePullStreams();
		return;
	}

	for (i = 0; i < NET_TCP_LISTENERS; i++) {
		socket_t listener = NET_GetTCPListenSocket(i);
		struct sockaddr_storage addr = {0};
		socklen_t addrlen = sizeof(addr);
		socket_t client;

		if (listener == INVALID_SOCKET)
			continue;

		client = Sys_AcceptSocket(listener, (struct sockaddr *)&addr, &addrlen);
		if (client != INVALID_SOCKET)
			SV_MVDStream_Accepted(client, &addr);
	}
}

void SV_MVD_RunPendingConnections (void)
{
	unsigned short ushort_result;
	char *e;
	int len;
	mvdpendingdest_t *p;
	mvdpendingdest_t *np;

	if (!demo.pendingdest)
		return;

	for (p = demo.pendingdest; p; p = p->nextdest)
		if (p->io_time + qtv_pendingtimeout.value <= Sys_DoubleTime())
		{
			Con_Printf("Pending dest timeout\n");
			p->error = true;
		}

	while (demo.pendingdest && demo.pendingdest->error)
	{
		np = demo.pendingdest->nextdest;

		if (demo.pendingdest->socket != INVALID_SOCKET)
			closesocket(demo.pendingdest->socket);
		Q_free(demo.pendingdest);
		demo.pendingdest = np;
	}

	for (p = demo.pendingdest; p && p->nextdest; p = p->nextdest)
	{
		if (p->nextdest->error)
		{
			np = p->nextdest->nextdest;
			if (p->nextdest->socket != INVALID_SOCKET)
				closesocket(p->nextdest->socket);
			Q_free(p->nextdest);
			p->nextdest = np;
		}
	}

	for (p = demo.pendingdest; p; p = p->nextdest)
	{
		if (p->outsize && !p->error)
		{
			len = send(p->socket, p->outbuffer, p->outsize, 0);

			if (len == 0) //client died
			{
//				p->error = true;
				// man says: The calls return the number of characters sent, or -1 if an error occurred.   
				// so 0 is legal or what?
			}
			else if (len > 0)	//we put some data through
			{
				p->io_time = Sys_DoubleTime(); // update IO activity

				//move up the buffer
				p->outsize -= len;
				memmove(p->outbuffer, p->outbuffer+len, p->outsize );

			}
			else
			{ //error of some kind. would block or something
				if (qerrno != EWOULDBLOCK && qerrno != EAGAIN)
					p->error = true;
			}
		}

		if (!p->error)
		{
			len = recv(p->socket, p->inbuffer + p->insize, sizeof(p->inbuffer) - p->insize - 1, 0);

			if (len > 0)
			{ //fixme: cope with extra \rs
				char *end;

				p->io_time = Sys_DoubleTime(); // update IO activity

				p->insize += len;
				p->inbuffer[p->insize] = 0;

// TCPCONNECT -->
// kinda hack to allow both qtv and qizmo tcp connection work on the same server port

				// check for qizmo tcp connection
				if (p->insize >=6)
				{
					if (strncmp(p->inbuffer, "qizmo\n", 6))
					{
						// no. seems it like QTV client... but if we expect qizmo so we better drop it ASAP
						if (p->must_be_qizmo_tcp_connect)
						{
							p->error = true;
							continue;
						}
					}
					else
					{
						// new qizmo tcpconnection

						extern svtcpstream_t *sv_tcp_connection_new(socket_t sock, netadr_t from, char *buf, int buf_len, qbool link);
						extern int sv_tcp_connection_count(void);

						svtcpstream_t *st = sv_tcp_connection_new(p->socket, p->na, p->inbuffer, p->insize, true);
						int _true = true;

						// set some timeout
						st->timeouttime = Sys_DoubleTime() + 10;
						// send protocol confirmation
						if (send(st->socketnum, "qizmo\n", 6, 0) != 6)
						{
							st->drop = true; // failed miserable to send some chunk of data				
						}

						if (sv_tcp_connection_count() >= MAX_CLIENTS)
						{
							st->drop = true;
						}

						if (setsockopt(st->socketnum, IPPROTO_TCP, TCP_NODELAY, (char *)&_true, sizeof(_true)) == -1)
						{
							Con_DPrintf ("SV_MVD_RunPendingConnections: setsockopt: (%i): %s\n", qerrno, strerror(qerrno));
						}

						p->error = true;
						p->socket = INVALID_SOCKET;	//so it's not cleared wrongly.
						continue;
					}
				}

				if (p->must_be_qizmo_tcp_connect)
					continue; // HACK, this stream should not be allowed but just checked ONLY AND ONLY for qizmo tcp connection
// <--TCPCONNECT

				for (end = p->inbuffer; ; end++)
				{
					if (*end == '\0')
					{
						end = NULL;
						break;	//not enough data
					}

					if (end[0] == '\n')
					{
						if (end[1] == '\n')
						{
							end[1] = '\0';
							break;
						}
					}
				}
				if (end)
				{ //we found the end of the header
					char *start, *lineend;
					int versiontouse = 0;
					int raw = 0;
					char password[256] = "";
					char userinfo[1024] = "";
					typedef enum {
						QTVAM_NONE,
						QTVAM_PLAIN,
						QTVAM_CCITT,
						QTVAM_MD4,
						QTVAM_SHA3_512,
					} authmethod_t;
					authmethod_t authmethod = QTVAM_NONE;
					start = p->inbuffer;

					lineend = strchr(start, '\n');
					if (!lineend)
					{
//						char *e;
//						e = "This is a QTV server.";
//						send(p->socket, e, strlen(e), 0);

						p->error = true;
						continue;
					}
					*lineend = '\0';
					COM_ParseToken(start, NULL);
					start = lineend+1;
					if (strcmp(com_token, "QTV"))
					{ //it's an error if it's not qtv.
						p->error = true;
						lineend = strchr(start, '\n');
						continue;
					}

					for(;;)
					{
						lineend = strchr(start, '\n');
						if (!lineend)
							break;
						*lineend = '\0';
						start = COM_ParseToken(start, NULL);
						if (*start == ':')
						{
//VERSION: a list of the different qtv protocols supported. Multiple versions can be specified. The first is assumed to be the prefered version.
//RAW: if non-zero, send only a raw mvd with no additional markup anywhere (for telnet use). Doesn't work with challenge-based auth, so will only be accepted when proxy passwords are not required.
//AUTH: specifies an auth method, the exact specs varies based on the method
//		PLAIN: the password is sent as a PASSWORD line
//		MD4: the server responds with an "AUTH: MD4\n" line as well as a "CHALLENGE: somerandomchallengestring\n" line, the client sends a new 'initial' request with CHALLENGE: MD4\nRESPONSE: hexbasedmd4checksumhere\n"
//		CCITT: same as md4, but using the CRC stuff common to all quake engines.
//		if the supported/allowed auth methods don't match, the connection is silently dropped.
//SOURCE: which stream to play from, DEFAULT is special. Without qualifiers, it's assumed to be a tcp address.
//COMPRESSION: Suggests a compression method (multiple are allowed). You'll get a COMPRESSION response, and compression will begin with the binary data.

							start = start+1;
							Con_Printf("qtv, got (%s) (%s)\n", com_token, start);
							if (!strcmp(com_token, "VERSION"))
							{
								start = COM_ParseToken(start, NULL);
								if (atoi(com_token) == 1)
									versiontouse = 1;
							}
							else if (!strcmp(com_token, "RAW"))
							{
								start = COM_ParseToken(start, NULL);
								raw = atoi(com_token);
							}
							else if (!strcmp(com_token, "PASSWORD"))
							{
								start = COM_ParseToken(start, NULL);
								strlcpy(password, com_token, sizeof(password));
							}
							else if (!strcmp(com_token, "AUTH"))
							{
								authmethod_t thisauth;
								start = COM_ParseToken(start, NULL);
								if (!strcmp(com_token, "NONE"))
									thisauth = QTVAM_PLAIN;
								else if (!strcmp(com_token, "PLAIN"))
									thisauth = QTVAM_PLAIN;
								else if (!strcmp(com_token, "CCITT"))
									thisauth = QTVAM_CCITT;
								else if (!strcmp(com_token, "MD4"))
									thisauth = QTVAM_MD4;
								else if (!strcmp(com_token, "SHA3_512"))
									thisauth = QTVAM_SHA3_512;
								else
								{
									thisauth = QTVAM_NONE;
									Con_DPrintf("qtv: received unrecognised auth method (%s)\n", com_token);
								}

								if (authmethod < thisauth)
									authmethod = thisauth;
							}
							else if (!strcmp(com_token, "SOURCE"))
							{
								//servers don't support source, and ignore it.
								//source is only useful for qtv proxy servers.
							}
							else if (!strcmp(com_token, "COMPRESSION"))
							{
								//compression not supported yet
							}
							else if (!strcmp(com_token, "USERINFO"))
							{
								start = COM_ParseToken(start, NULL);
								strlcpy(userinfo, com_token, sizeof(userinfo));
							}
							else
							{
								//not recognised.
							}
						}
						start = lineend+1;
					}

					len = (end - p->inbuffer)+2;
					p->insize -= len;
					memmove(p->inbuffer, p->inbuffer + len, p->insize);
					p->inbuffer[p->insize] = 0;

					e = NULL;
					if (p->hasauthed)
					{
					}
					else if (!*qtv_password.string)
						p->hasauthed = true; //no password, no need to auth.
					else if (*password)
					{
						switch (authmethod)
						{
						case QTVAM_NONE:
							e = ("QTVSV 1\n"
								 "PERROR: You need to provide a common auth method.\n\n");
							break;

						case QTVAM_PLAIN:
							p->hasauthed = !strcmp(qtv_password.string, password);
							break;

						case QTVAM_CCITT:
							CRC_Init(&ushort_result);
							CRC_AddBlock(&ushort_result, (byte *) p->challenge, strlen(p->challenge));
							CRC_AddBlock(&ushort_result, (byte *) qtv_password.string, strlen(qtv_password.string));
							p->hasauthed = (ushort_result == Q_atoi(password));
							break;

						case QTVAM_MD4:
							{
								char hash[512];
								int md4sum[4];
								
								snprintf (hash, sizeof(hash), "%s%s", p->challenge, qtv_password.string);
								Com_BlockFullChecksum (hash, strlen(hash), (unsigned char*)md4sum);
								snprintf (hash, sizeof(hash), "%X%X%X%X", md4sum[0], md4sum[1], md4sum[2], md4sum[3]);
								p->hasauthed = !strcmp(password, hash);
							}
							break;

						case QTVAM_SHA3_512:
							{
								sha3_context c;
								const uint8_t *byte_hash;
								char hash[SHA3_512_DIGEST_HEX_STR_SIZE] = {0};

								sha3_Init512(&c);
								sha3_Update(&c, p->challenge, strlen(p->challenge));
								sha3_Update(&c, qtv_password.string, strlen(qtv_password.string));
								byte_hash = sha3_Finalize(&c);
								sha3_512_ByteToHex(hash, byte_hash);
								p->hasauthed = !strcmp(password, hash);
							}
							break;

						default:
							e = ("QTVSV 1\n"
								 "PERROR: FTEQWSV bug detected.\n\n");
							break;
						}
						if (!p->hasauthed && !e)
						{
							if (raw)
								e = "";
							else
								e = ("QTVSV 1\n"
									 "PERROR: Bad password.\n\n");
						}
					}
					else
					{
						//no password, and not automagically authed
						switch (authmethod)
						{
						case QTVAM_NONE:
							if (raw)
								e = "";
							else
								e = ("QTVSV 1\n"
									 "PERROR: You need to provide a common auth method.\n\n");
							break;

						case QTVAM_PLAIN:
							p->hasauthed = !strcmp(qtv_password.string, password);
							break;

						case QTVAM_CCITT:
							e =	("QTVSV 1\n"
								"AUTH: CCITT\n"
								"CHALLENGE: ");

							send(p->socket, e, strlen(e), 0);
							send(p->socket, p->challenge, strlen(p->challenge), 0);
							e = "\n\n";
							send(p->socket, e, strlen(e), 0);
							continue;

						case QTVAM_MD4:
							e = ("QTVSV 1\n"
								"AUTH: MD4\n"
								"CHALLENGE: ");

							send(p->socket, e, strlen(e), 0);
							send(p->socket, p->challenge, strlen(p->challenge), 0);
							e = "\n\n";
							send(p->socket, e, strlen(e), 0);
							continue;

						case QTVAM_SHA3_512:
							e = ("QTVSV 1\n"
								"AUTH: SHA3_512\n"
								"CHALLENGE: ");

							send(p->socket, e, strlen(e), 0);
							send(p->socket, p->challenge, strlen(p->challenge), 0);
							e = "\n\n";
							send(p->socket, e, strlen(e), 0);
							continue;

						default:
							e = ("QTVSV 1\n"
								 "PERROR: FTEQWSV bug detected.\n\n");
							break;
						}
					}

					if (e)
					{
					}
					else if (!versiontouse)
					{
						e = ("QTVSV 1\n"
							 "PERROR: Incompatible version (valid version is v1)\n\n");
					}
					else if (sv.demo_format < 0)
					{
						e = "QTVSV 1\nTERROR: This map requires an unsupported recording format.\n\n";
					}
					else if (raw)
					{
						if (p->hasauthed == false)
						{
							e =	"";
						}
						else
						{
							mvddest_t *tmpdest;

							if ((tmpdest = SV_InitStream(p->socket, p->na, userinfo)))
							{
								if (!SV_MVD_Record(tmpdest, false))
									DestClose(tmpdest, false); // can't start record for some reason, close dest then

								p->socket = INVALID_SOCKET;	//so it's not cleared wrongly.
							}
							else
							{
								// RAW mode, can't sent error, right?
//								e = ("QTVSV 1\n"
//									"ERROR: Can't init stream, probably server reach a limit on the number of proxies connected at any one time.\n\n");
							}
						}
						p->error = true;
					}
					else
					{
						if (p->hasauthed == true)
						{
							mvddest_t *tmpdest;

							if ((tmpdest = SV_InitStream(p->socket, p->na, userinfo)))
							{
								e = ("QTVSV 1\n"
								 	"BEGIN\n\n");
								send(p->socket, e, strlen(e), 0);
								e = NULL;

								if (!SV_MVD_Record(tmpdest, false))
									DestClose(tmpdest, false); // can't start record for some reason, close dest then

								p->socket = INVALID_SOCKET;	//so it's not cleared wrongly.
							}
							else
							{
								e = ("QTVSV 1\n"
									"ERROR: Can't init stream, probably server reach a limit on the number of proxies connected at any one time.\n\n");
							}
						}
						else
						{
							e = ("QTVSV 1\n"
								"PERROR: You need to provide a password.\n\n");
						}
						p->error = true;
					}

					if (e)
					{
						send(p->socket, e, strlen(e), 0);
						p->error = true;
					}
				}
			}
			else if (len == 0)
				p->error = true;
			else
			{	//error of some kind. would block or something
				int err;
				err = qerrno;
				if (err != EWOULDBLOCK && err != EAGAIN)
					p->error = true;
			}
		}
	}
}

//============================================================
//
// QTV user input
//
//============================================================

// { qtv commands

// say [say_game] text
// say_team [say_game] text
// say_game text

void QTVcmd_Say_f(mvddest_t *d)
{
	qbool gameStarted;
	client_t *client;
	int		j;
	char	*p;
	char	text[1024], text2[1024], *cmd;

	if (Cmd_Argc () < 2)
		return;

	if (qtv_sayenabled.value || !strcasecmp(Info_ValueForKey(svs.info, "status"), "Countdown"))
		gameStarted	= false; // if status is "Countdown" then game is not started yet
	else
		gameStarted = GameStarted();

	p = Cmd_Args();

	if (*p == '"' && (j = strlen(p)) > 2)
	{
		p[j-1] = 0;
		p++;
	}

	cmd = Cmd_Argv(0);

	// strip leading say_game but not in case of "cmd say_game say_game"
	if (strcmp(cmd, "say_game") && !strncasecmp(p, "say_game ", sizeof("say_game ") - 1))
	{
		p += sizeof("say_game ") - 1;
	}

	if (!strcmp(cmd, "say_game"))
		cmd = "say"; // this makes qtv_%s_game looks right

	if (!strcmp(cmd, "say_team"))
		gameStarted = true; // send to specs only

	if (gameStarted)
		cmd = "say_team"; // we can accept only this command, since we will send to specs only

	// for clients and demo
	snprintf(text, sizeof(text), "#0:qtv_%s_game:#%d:%s: %s\n", cmd, d->id, d->qtvname, p);
	// for server console and logs
	snprintf(text2, sizeof(text2), "qtv: #0:qtv_%s_game:#%d:%s: %s\n", cmd, d->id, d->qtvname, p);

	for (j = 0, client = svs.clients; j < MAX_CLIENTS; j++, client++)
	{
		if (client->state != cs_spawned)
			continue;

		if (gameStarted && !client->spectator)
			continue; // game started, don't send QTV chat to players, specs still get QTV chat

		SV_ClientPrintf2(client, PRINT_CHAT, "%s", text);
	}

	if (sv.mvdrecording) {
		sizebuf_t		msg;
		byte			msg_buf[1024];

		SZ_InitEx(&msg, msg_buf, sizeof(msg_buf), true);
		MSG_WriteByte (&msg, svc_print);
		MSG_WriteByte (&msg, PRINT_CHAT);
		MSG_WriteString (&msg, text);

		DemoWriteQTV(&msg);
	}

	Sys_Printf("%s", text2);
	SV_Write_Log(CONSOLE_LOG, 1, text2);
}

// }

// {

static qtvuser_t *QTVsv_UserById(mvddest_t *d, int id)
{
	qtvuser_t *current;

	for (current = d->qtvuserlist; current; current = current->next)
		if (current->id == id)
			return current;

	return NULL;
}

static void QTVsv_SetUser(qtvuser_t *to, qtvuser_t *from)
{
	*to = *from;
}

static int QTVsv_UsersCount(mvddest_t *d)
{
	qtvuser_t *current;
	int c = 0;

	for (current = d->qtvuserlist; current; current = current->next)
		c++;

	return c;
}

// allocate data and set fields, perform linkage to qtvuserlist
// Well, instead of QTVsv_NewUser(int id, char *name, ...) I pass params with single qtvuser_t *user struct, well its OK for current struct.
static qtvuser_t *QTVsv_NewUser(mvddest_t *d, qtvuser_t *user)
{
	// check, may be user alredy exist, so reuse it
	qtvuser_t *newuser = QTVsv_UserById(d, user->id);

	if (!newuser)
	{
		// user does't exist, alloc data
		if (QTVsv_UsersCount(d) > 2048)
		{
			Con_Printf("QTVsv_NewUser: too much users, haxors? Dropping dest\n");
			d->error = true; // drop dest later
			return NULL;
		}

		newuser = Q_malloc(sizeof(*newuser)); // alloc

		QTVsv_SetUser(newuser, user);

		// perform linkage
		newuser->next = d->qtvuserlist;
		d->qtvuserlist = newuser;
	}
	else
	{
		// we do not need linkage, just save current
		qtvuser_t *oldnext = newuser->next; // we need save this before assign all fields

		QTVsv_SetUser(newuser, user);

		newuser->next = oldnext;
	}

	return newuser;
}

// free data, perform unlink if requested
static void QTVsv_FreeUser(mvddest_t *d, qtvuser_t *user, qbool unlink)
{
	if (!user)
		return;

	if (unlink)
	{
		qtvuser_t *next, *prev, *current;

		prev = NULL;
		current = d->qtvuserlist;

		for ( ; current; )
		{
			next = current->next;

			if (user == current)
			{
				if (prev)
					prev->next = next;
				else
					d->qtvuserlist = next;

				break;
			}

			prev = current;
			current = next;
		}
	}

	Q_free(user);
}

// free whole qtvuserlist
void QTVsv_FreeUserList(mvddest_t *d)
{
	qtvuser_t *next, *current;

	current = d->qtvuserlist;

	for ( ; current; current = next)
	{
		next = current->next;
		QTVsv_FreeUser(d, current, false);
	}

	d->qtvuserlist = NULL;
}

#define QTV_EVENT_PREFIX "QTV: "

static void QTVsv_EventToClients(qtvuser_t *user, qtvuserlist_t event)
{
	char buff[128], *qul;
	client_t *client;
	int i;

	snprintf(buff, sizeof(buff), "//qul %d %d \"%s\"\n", event, user->id, user->name);

	for (i = 0, client = svs.clients; i < MAX_CLIENTS; i++, client++)
	{
		// The initial list will already include changes made during signon.
		if (client->state < cs_preconnected || !client->qtv_userlist_ready)
		{
			continue;
		}

		if ((qul = Info_Get(&client->_userinfo_ctx_, "qul")) && *qul == '1')
		{
			ClientReliableWrite_Begin(client, svc_stufftext, 2 + strlen(buff));
			ClientReliableWrite_String(client, buff);
		}
	}
}


// user join qtv
void QTVsv_JoinEvent(mvddest_t *d, qtvuser_t *user)
{
	// make it optional message
//	if (!qtv_event_join.string[0])
//		return;

	// do not show "user joined" at moment of connection to QTV, it mostly QTV just spammed userlist to us.
//	if (cls.state <= ca_demostart)
//		return;

	if (QTVsv_UserById(d, user->id))
	{
		// we alredy have this user, do not double trigger
		return;
	}

	Con_Printf("%s%s: %s%s\n", QTV_EVENT_PREFIX, d->qtvname, user->name, /*qtv_event_join.string*/ " join");

	QTVsv_EventToClients(user, QUL_ADD);
}

// user leaved/left qtv
void QTVsv_LeaveEvent(mvddest_t *d, qtvuser_t *user)
{
	qtvuser_t *olduser;

	// make it optional message
//	if (!qtv_event_leave.string[0])
//		return;

	if (!(olduser = QTVsv_UserById(d, user->id)))
	{
		// we do not have this user
		return;
	}

	Con_Printf("%s%s: %s%s\n", QTV_EVENT_PREFIX, d->qtvname, olduser->name, /*qtv_event_leave.string*/ " left");

	QTVsv_EventToClients(user, QUL_DEL);
}

// user changed name on qtv
void QTVsv_ChangeEvent(mvddest_t *d, qtvuser_t *user)
{
	qtvuser_t *olduser;

	// well, too spammy, make it as option
//	if (!qtv_event_changename.string[0])
//		return;

	if (!(olduser = QTVsv_UserById(d, user->id)))
	{
		// we do not have this user yet
		Con_DPrintf("qtv: change event without olduser\n");
		return;
	}

	Con_Printf("%s%s: %s%s%s\n", QTV_EVENT_PREFIX, d->qtvname, olduser->name, /*qtv_event_changename.string*/ " changed name to ", user->name);

	QTVsv_EventToClients(user, QUL_CHANGE);
}

static void QTVcmd_QtvUserList_f(mvddest_t *d)
{
	qtvuser_t		tmpuser;
	qtvuserlist_t	action;
	int				cnt = 1;
	
	memset(&tmpuser, 0, sizeof(tmpuser));

	// action id [\"name\"]

//	Cmd_TokenizeString( s );

	action 		= atoi( Cmd_Argv( cnt++ ) );
	tmpuser.id	= atoi( Cmd_Argv( cnt++ ) );
	strlcpy(tmpuser.name, Cmd_Argv( cnt++ ), sizeof(tmpuser.name)); // name is optional in some cases

	switch ( action )
	{
		case QUL_ADD:
			QTVsv_JoinEvent(d, &tmpuser);
			QTVsv_NewUser(d, &tmpuser);

		break;
		
		case QUL_CHANGE:
			QTVsv_ChangeEvent(d, &tmpuser);
			QTVsv_NewUser(d, &tmpuser);

		break;

		case QUL_DEL:
			QTVsv_LeaveEvent(d, &tmpuser);
			QTVsv_FreeUser(d, QTVsv_UserById(d, tmpuser.id), true);

		break;

		default:
			Con_Printf("Parse_QtvUserList: unknown action %d\n", action);

		return;
	}
}

// this issued remotely by user
void Cmd_Qtvusers_f (void)
{
	mvddest_t *d;
	qbool found = false;

	for (d = demo.dest; d; d = d->nextdest)
	{
		qtvuser_t *current;
		int c;

		if (d->desttype != DEST_STREAM)
			continue;

		found = true;

		c = 0;
		Con_Printf ("Proxy name: %s, id: %d\n", d->qtvname, d->id);
		Con_Printf ("userid name\n");
		Con_Printf ("------ ----\n");

		for (current = d->qtvuserlist; current; current = current->next)
		{
			Con_Printf ("%6i %s\n", current->id, current->name);
			c++;
		}

		Con_Printf ("%i total users\n", c);
	}

	if (!found)
	{
		Con_Printf ("no QTVs connected\n");
		return;
	}
}


// }

char QTV_cmd[MAX_PROXY_INBUFFER]; // global so it does't allocated on stack, this save some CPU I think

typedef struct
{
	char	*name;
	void	(*func) (mvddest_t *d);
}
qtv_ucmd_t;

static qtv_ucmd_t ucmds[] =
{
	{"say", 			QTVcmd_Say_f},
	{"say_team",		QTVcmd_Say_f},
	{"say_game",		QTVcmd_Say_f},

	{"qul",				QTVcmd_QtvUserList_f},

	{NULL, NULL}
};

// { qtv utils

typedef struct {
	unsigned int readpos;
	unsigned int cursize;
	unsigned int maxsize;
	char *data;
	unsigned int startpos;
//	qbool overflowed;
//	qbool allowoverflow;
} netmsg_t;

static void InitNetMsg(netmsg_t *b, char *buffer, int bufferlength)
{
	memset(b, 0, sizeof(netmsg_t));

	b->data    = buffer;
	b->maxsize = bufferlength;
}

//probably not the place for these any more..
static unsigned char ReadByte(netmsg_t *b)
{
	if (b->readpos >= b->cursize)
	{
		b->readpos = b->cursize+1;
		return 0;
	}
	return b->data[b->readpos++];
}

static unsigned short ReadShort(netmsg_t *b)
{
	int b1, b2;
	b1 = ReadByte(b);
	b2 = ReadByte(b);

	return b1 | (b2<<8);
}

static void ReadString(netmsg_t *b, char *string, int maxlen)
{
	maxlen--;	//for null terminator
	while(maxlen)
	{
		*string = ReadByte(b);
		if (!*string)
			return;
		string++;
		maxlen--;
	}
	*string++ = '\0';	//add the null
}

// }

void QTV_ExecuteCmd(mvddest_t *d, char *cmd)
{
    char *arg0;
    qbool found = false;
	qtv_ucmd_t *u;

//	Sys_Printf("qtv cmd: %s\n", cmd);

	Cmd_TokenizeString (cmd);

	arg0 = Cmd_Argv(0);

//	Sys_RedirectStart(???);

	for (u = ucmds; u->name; u++)
	{
		if (!strcmp(arg0, u->name))
		{
			if (u->func)
				u->func(d);
			found = true;
			break;
		}
	}

	if (!found)
	{
		if (developer.value)
			Sys_Printf("Bad QTV command: %s\n", arg0);
	}

//	Sys_RedirectStop();
}

void QTV_ReadInput( mvddest_t *d )
{
	int len, parse_end, clc;
	netmsg_t buf;

	if (d->error)
		return;

	len = sizeof(d->inbuffer) - d->inbuffersize - 1; // -1 since it null terminated

	if (len)
	{
		len = recv(d->socket, d->inbuffer + d->inbuffersize, len, 0);

		if (len == 0 || (len < 0 && !SV_QTVRetryIO(qerrno)))
		{
			Sys_Printf("QTV_ReadInput: read error from QTV client, dropping\n");
			d->error = true;
			return;
		}
		else if (len < 0)
		{
			len = 0;
		}

		d->inbuffersize += len;
		d->inbuffer[d->inbuffersize] = 0; // null terminated
	}

	if (d->inbuffersize < 2)
		return; // we need at least size

	InitNetMsg(&buf, d->inbuffer, d->inbuffersize);
	buf.cursize	= d->inbuffersize; // we laredy have some data in buffer

	parse_end	= 0;

	while(buf.readpos < buf.cursize)
	{
//		Sys_Printf("%d %d\n", buf.readpos, buf.cursize);

		if (buf.readpos > buf.cursize)
		{
			d->error = true;
			Sys_Printf("QTV_ReadInput: Read past end of parse buffer\n");
			return;
		}

		buf.startpos = buf.readpos;

		if (buf.cursize - buf.startpos < 2)
			break; // we need at least size

		len = ReadShort(&buf);

		if (len > (int)sizeof(d->inbuffer) - 1 || len < 3)
		{
			d->error = true;
			Sys_Printf("QTV_ReadInput: can't handle such long/short message: %i\n", len);
			return;
		}

		if (len > buf.cursize - buf.startpos)
			break; // not enough data yet

		parse_end = buf.startpos + len; // so later we know which part of buffer we alredy served

		switch (clc = ReadByte(&buf))
		{
		#define qtv_clc_stringcmd    1

		case qtv_clc_stringcmd:
			QTV_cmd[0] = 0;
			ReadString(&buf, QTV_cmd, sizeof(QTV_cmd));
			QTV_ExecuteCmd(d, QTV_cmd);
			break;

		default:
			d->error = true;
			Sys_Printf("QTV_ReadInput: can't handle clc %i\n", clc);
			return;
		}
	}

	if (parse_end)
	{
		d->inbuffersize -= parse_end;
		memmove(d->inbuffer, d->inbuffer + parse_end, d->inbuffersize);
	}
}

void QTV_ReadDests( void )
{
	mvddest_t *d;

	for (d = demo.dest; d; d = d->nextdest)
	{
		if (d->desttype != DEST_STREAM || d->reverse)
			continue;

		if (d->error)
			continue;

		QTV_ReadInput(d);
	}
}

//============================================================ 




/*
void DemoWriteQTVTimePad (int msecs)	//broadcast to all proxies
{
	mvddest_t *d;
	unsigned char buffer[6];
	while (msecs > 0)
	{
		//duration
		if (msecs > 255)
			buffer[0] = 255;
		else
			buffer[0] = msecs;
		msecs -= buffer[0];
		//message type
		buffer[1] = dem_read;
		//length
		buffer[2] = 0;
		buffer[3] = 0;
		buffer[4] = 0;
		buffer[5] = 0;

		for (d = demo.dest; d; d = d->nextdest)
		{
			if (d->desttype == DEST_STREAM)
			{
				DemoWriteDest(buffer, sizeof(buffer), d);
			}
		}
	}
}
*/

//broadcast to all proxies
void DemoWriteQTV (sizebuf_t *msg)
{
	mvddest_t		*d;
	sizebuf_t		mvdheader;
	byte			mvdheader_buf[6];

	SZ_InitEx(&mvdheader, mvdheader_buf, sizeof(mvdheader_buf), false);

	//duration
	MSG_WriteByte (&mvdheader, 0);
	//message type
	MSG_WriteByte (&mvdheader, dem_all);
	//length
	MSG_WriteLong (&mvdheader, msg->cursize);

	for (d = demo.dest; d; d = d->nextdest)
	{
		if (d->desttype == DEST_STREAM)
		{
			DemoWriteDest(mvdheader.data, mvdheader.cursize, d);
			DemoWriteDest(msg->data, msg->cursize, d);
		}
	}
}

void Qtv_List_f(void)
{
	mvddest_t *d;
	int cnt;

	for (cnt = 0, d = demo.dest; d; d = d->nextdest)
	{
		if (d->desttype != DEST_STREAM)
			continue; // not qtv

		if (!cnt) // print banner
			Con_Printf ("QTV list:\n"
						"%4.4s %s\n", "#Id", "Addr");

		cnt++;

		Con_Printf ("%4d %s\n", d->id, NET_AdrToString(d->na));
	}

	if (!cnt)
		Con_Printf ("QTV list: empty\n");
}

// Very similar to Qtv_list_f, but for disconnected clients.
// Prints the stream lines only when print is set; returns their total length either way.
int QTV_Streams_List (qbool print)
{
	mvddest_t *dst;
	char *line;
	int len = 0;
	for (dst = demo.dest; dst; dst = dst->nextdest) {
		if (dst->desttype == DEST_STREAM && (!dst->reverse || (!dst->error && dst->qtvstreamid))) {
			int qtv_users = QTVsv_UsersCount (dst);

			if (dst->qtvaddress[0])
				line = va("qtv %d \"%s\" \"%d@%s\" %d\n", dst->id, dst->qtvname, dst->qtvstreamid, dst->qtvaddress, qtv_users);
			else
				line = va("qtv %d \"%s\" \"\" %d\n", dst->id, dst->qtvname, qtv_users);
			len += (int)strlen(line);
			if (print)
				SV_AddToRedirect(line);
		}
	}
	return len;
}

// Expose user list to disconnected clients.
void QTV_Streams_UserList (void)
{
	mvddest_t *dst;
	for (dst = demo.dest; dst; dst = dst->nextdest) {
		if (dst->desttype == DEST_STREAM && (!dst->reverse || (!dst->error && dst->qtvstreamid))) {
			qtvuser_t *current;

			SV_AddToRedirect(va("qtvusers %d", dst->id));
			for (current = dst->qtvuserlist; current; current = current->next)
				SV_AddToRedirect(va(" \"%s\"", current->name));
			SV_AddToRedirect("\n");
		}
	}
}


void QTV_Client_UserList (client_t *client)
{
	char buff[128];
	mvddest_t *dst;
	qtvuser_t *user;

	for (dst = demo.dest; dst; dst = dst->nextdest)
	{
		if (dst->desttype != DEST_STREAM)
		{
			continue;
		}

		for (user = dst->qtvuserlist; user; user = user->next)
		{
			snprintf(buff, sizeof(buff), "//qul %d %d \"%s\"\n", QUL_INIT, user->id, user->name);
			ClientReliableWrite_Begin(client, svc_stufftext, 2 + strlen(buff));
			ClientReliableWrite_String(client, buff);
		}
	}
}

void Qtv_Close_f(void)
{
	mvddest_t *d;
	int id, cnt;
	qbool all;

	if (Cmd_Argc() < 2 || !*Cmd_Argv(1))  // not less than one param, first param non empty
	{
		Con_Printf ("Usage: %s <#id | all>\n", Cmd_Argv(0));
		return;
	}

	for (d = demo.dest; d; d = d->nextdest)
		if (d->desttype == DEST_STREAM)
			break; // at least one qtv present

	if (!d) {
		Con_Printf ("QTV list alredy empty\n");
		return;
	}

	id  = atoi(Cmd_Argv(1));
	all = !strcasecmp(Cmd_Argv(1), "all");
	cnt = 0;

	for (d = demo.dest; d; d = d->nextdest)
	{
		if (d->desttype != DEST_STREAM)
			continue; // not qtv

		if (all || d->id == id) {
			Con_Printf ("QTV id:%d aka %s will be dropped asap\n", d->id, NET_AdrToString(d->na));
			d->error = true;
			cnt++;
		}
	}

	if (!cnt)
		Con_Printf ("QTV id:%d not found\n", id);
}

void Qtv_Status_f(void)
{
	int cnt;
	mvddest_t *d;
	mvdpendingdest_t *p;

	Con_Printf ("QTV status\n");
	Con_Printf ("Listen socket  : %s\n", NET_HasTCPListenSocket() ? "listen" : "invalid");
	Con_Printf ("Port           : %d\n", listenport);

	for (cnt = 0, d = demo.dest; d; d = d->nextdest)
		if (d->desttype == DEST_STREAM)
			cnt++;

	Con_Printf ("Streams        : %d\n", cnt);

	for (cnt = 0, p = demo.pendingdest; p; p = p->nextdest)
		cnt++;

	Con_Printf ("Pending streams: %d\n", cnt);
}

//====================================

void SV_QTV_Init(void)
{
	Cvar_Register (&qtv_streamport);
	Cvar_Register (&qtv_maxstreams);
	Cvar_Register (&qtv_password);
	Cvar_Register (&qtv_pendingtimeout);
	Cvar_Register (&qtv_streamtimeout);
	Cvar_Register (&qtv_stream_max_queue_size);
	Cvar_Register (&qtv_sayenabled);
	Cvar_Register (&qtv_reverse_address);
#ifndef SERVERONLY
	/* Early client configuration may predate registration and skip OnChange. */
	if (Cvar_ForceCallback(&qtv_stream_max_queue_size)) {
		Cvar_ResetVar(&qtv_stream_max_queue_size);
	}
	if (Cvar_ForceCallback(&qtv_reverse_address)) {
		Cvar_ResetVar(&qtv_reverse_address);
	}
#endif

	Cmd_AddCommand ("qtv_reverse_secret", SV_ReverseSecret_f);
	Cmd_AddCommand ("qtv_list", Qtv_List_f);
	Cmd_AddCommand ("qtv_close", Qtv_Close_f);
	Cmd_AddCommand ("qtv_status", Qtv_Status_f);
}

#endif // !CLIENTONLY
