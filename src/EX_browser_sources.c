/*
Copyright (C) 2011 azazello and ezQuake team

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

#include "quakedef.h"
#include "fs.h"
#include <errno.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <arpa/inet.h>
#include <unistd.h>
#endif
#include <curl/curl.h>

#include "EX_browser.h"

#define SB_DATA_DIRECTORY "ezquake"
#define SOURCES_LIST_FILENAME "sb/sources.txt"

// Used by curl to read server lists from the web
struct curl_buf
{
	char *ptr;
	size_t len;
};

// sources table
source_data *sources[MAX_SOURCES];
int sourcesn;

source_data * Create_Source(void)
{
	source_data *s;
	s = (source_data *) Q_malloc(sizeof(source_data));
	s->serversn = 0;
	s->servers_allocated = 0;
	s->last_update.wYear = 0;
	s->name[0] = 0;
	s->checked = 0;
	s->servers = NULL;
	s->unique = source_unique++;
	return s;
}

void Reset_Source(source_data *s)
{
    int i;

	SB_ServerList_Lock();
	if (s->servers != NULL)
    {
		// The combined list can still contain these entries until it is rebuilt.
		if (s->serversn)
			SB_ServerList_Invalidate();
        for (i=0; i < s->serversn; i++)
            Q_free(s->servers[i]);
        Q_free(s->servers);
    }
	s->serversn = 0;
	s->servers_allocated = 0;
	s->last_update.wYear = 0;
	SB_ServerList_Unlock();
}

// used only for list re-loading
void Delete_Source(source_data *s)
{
    Reset_Source(s);
    Q_free(s);
}

static qbool SB_SourceFilePath(char *path, size_t size, const char *name)
{
	int length = snprintf(path, size, "%s/%s/%s", com_basedir, SB_DATA_DIRECTORY, name);

	return length >= 0 && (size_t)length < size;
}

static vfsfile_t *SB_OpenSourceFile(const char *name)
{
	char path[MAX_OSPATH];
	vfsfile_t *f;

	if (SB_SourceFilePath(path, sizeof(path), name)) {
		f = FS_OpenVFS(path, "rb", FS_NONE_OS);
		if (f)
			return f;
	}

	// Installations such as nQuake ship defaults in a mounted PK3.
	return FS_OpenVFS(name, "rb", FS_GAME);
}

static qbool SB_ReadListAddress(const char *line, netadr_t *addr, unsigned short default_port, qbool numeric_only)
{
	if (!(numeric_only ? NET_ParseNumericAdr(line, addr) : NET_StringToAdrList(line, addr, 1)))
		return false;
	if (!addr->port)
		addr->port = htons(default_port);
	return true;
}

// Returns true if the list should be rewritten with resolved addresses.
static qbool SB_ReadServerList(vfsfile_t *f, server_data **servers, int *pserversn, qbool numeric_only)
{
	char line[2048];
	qbool should_dump = false;

	if (!f)
		return false;

	while (*pserversn < MAX_SERVERS && VFS_GETS(f, line, sizeof(line))) {
		netadr_t addr;

		if (!SB_ReadListAddress(line, &addr, PORT_SERVER, numeric_only))
			continue;

		servers[(*pserversn)++] = Create_Server2(addr);
		if (addr.type == NA_IP && strspn(line, "0123456789.:\r\n") != strlen(line))
			should_dump = true;
	}
	VFS_CLOSE(f);
	return should_dump;
}

static qbool SB_URLCacheFilename(const char *url, char *name, size_t size)
{
	static const char prefix[] = "sb/cache/";
	static const char hex[] = "0123456789abcdef";
	size_t written = sizeof(prefix) - 1;

	if (size <= written)
		return false;
	memcpy(name, prefix, written);
	for (; *url; url++) {
		unsigned char c = (unsigned char)*url;

		if (isalnum(c) || c == '.') {
			if (size - written < 2)
				return false;
			name[written++] = c;
		}
		else {
			if (size - written < 4)
				return false;
			name[written++] = '_';
			name[written++] = hex[c / 16];
			name[written++] = hex[c % 16];
		}
	}
	name[written] = '\0';
	return true;
}

static void SB_MasterCacheFilename(const netadr_t master, char *name, size_t size)
{
	char host[INET6_ADDRSTRLEN + sizeof("%4294967295")], *p;
	char separator = master.type == NA_IPV6 ? ':' : '.';

	strlcpy(host, NET_BaseAdrToString(master), sizeof(host));
	// Preserve the existing IPv4 cache names and keep IPv6 names valid on Windows.
	for (p = host; *p; ++p) {
		if (*p == separator)
			*p = '_';
	}
	snprintf(name, size, "sb/cache/%s%s_[%u].txt", master.type == NA_IPV6 ? "ipv6_" : "",
	         host, ntohs(master.port));
}

static void Precache_Source(source_data *s)
{
	int i;
	char name[1024];
	char path[MAX_OSPATH];
	server_data *servers[MAX_SERVERS];
	int serversn = 0;
	SYSTEMTIME tm;

	if (s->type == type_url) {
		if (!SB_URLCacheFilename(s->address.url, name, sizeof(name)))
			return;
	}
	else if (s->type == type_master) {
		SB_MasterCacheFilename(s->address.address, name, sizeof(name));
	}
	else {
		return;
	}

	// Use the same cache file for the contents and the last update time.
	if (!SB_SourceFilePath(path, sizeof(path), name) || !GetFileLocalTime(path, &tm))
		return;

	// URL caches contain resolved addresses so browser startup never waits for DNS here.
	SB_ReadServerList(FS_OpenVFS(path, "rb", FS_NONE_OS), servers, &serversn, s->type == type_url);
	if (!serversn)
		return;

	Reset_Source(s);
	s->servers = (server_data **) Q_malloc(serversn * sizeof(server_data *));
	for (i = 0; i < serversn; i++)
		s->servers[i] = servers[i];
	s->serversn = serversn;
	s->servers_allocated = serversn;

	if (s->checked)
		SB_ServerList_Invalidate();

	s->last_update = tm;
}

static void SB_Process_URL_Buffer(char *list, server_data *servers[], int *serversn)
{
	netadr_t addr;
	char *line, *next;

	for (line = list; line && *serversn < MAX_SERVERS; line = next) {
		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		if (SB_ReadListAddress(line, &addr, PORT_SERVER, false))
			servers[(*serversn)++] = Create_Server2(addr);
	}
}

static struct curl_buf *curl_buf_init(void)
{
	// Q_malloc handles errors and exits on failure
	struct curl_buf *curl_buf = Q_malloc(sizeof(struct curl_buf));
	curl_buf->len = 0;
	curl_buf->ptr = Q_malloc(curl_buf->len + 1);
	return curl_buf;
}

static void curl_buf_deinit(struct curl_buf *curl_buf)
{
	Q_free(curl_buf->ptr);
	Q_free(curl_buf);
}

static size_t curl_write_func( void *ptr, size_t size, size_t nmemb, void* buf_)
{
	struct curl_buf * buf = (struct curl_buf *)buf_;
	size_t new_len = buf->len + size * nmemb;

	// not checking for realloc errors since Q_realloc will exit on failure
	buf->ptr = Q_realloc(buf->ptr, new_len + 1);

	memcpy(buf->ptr + buf->len, ptr, size * nmemb);
	buf->ptr[new_len] = '\0';
	buf->len = new_len;

	return size * nmemb;
}

static void SB_CacheURLSource(const source_data *s, server_data *servers[], int count)
{
	char name[MAX_OSPATH], path[MAX_OSPATH];
	char temporary[MAX_OSPATH + sizeof("-999") - 1];
	FILE *f = NULL;
	int directory_length, i;

	if (!SB_URLCacheFilename(s->address.url, name, sizeof(name)) || !SB_SourceFilePath(path, sizeof(path), name))
		return;

	// Keep the previous cache until the new list has been written completely.
	FS_CreatePath(path);
	directory_length = (int)(strrchr(path, '/') - path);
	// URL cache names always escape '-', so it identifies a temporary file.
	for (i = 0; i < 1000; i++) {
		int length = snprintf(temporary, sizeof(temporary), "%.*s/-%d", directory_length, path, i);

		if (length < 0 || (size_t)length >= sizeof(temporary))
			break;
		f = Sys_FOpenExclusive(temporary);
		if (f || errno != EEXIST)
			break;
	}
	if (!f) {
		Com_Printf("Couldn't create temporary server list cache for %s\n", s->name);
		return;
	}

	for (i = 0; i < count; i++) {
		if (fprintf(f, "%s\n", NET_AdrToString(servers[i]->address)) < 0)
			break;
	}
	if (fclose(f) == 0 && i == count) {
#ifdef _WIN32
		if (MoveFileExA(temporary, path, MOVEFILE_REPLACE_EXISTING))
#else
		if (rename(temporary, path) == 0)
#endif
			return;
	}
	Sys_remove(temporary);
	Com_Printf("Couldn't replace server list cache for %s\n", s->name);
}

static qbool SB_IsHTMLResponse(const struct curl_buf *curl_buf, const char *content_type)
{
	const unsigned char *body = (const unsigned char *)curl_buf->ptr;
	size_t offset = 0;

	if (content_type && (!strncasecmp(content_type, "text/html", 9) ||
	                     !strncasecmp(content_type, "application/xhtml+xml", 21)))
		return true;
	if (curl_buf->len >= 3 && !memcmp(body, "\xef\xbb\xbf", 3))
		offset = 3;
	while (offset < curl_buf->len && isspace(body[offset]))
		offset++;
	return offset < curl_buf->len && body[offset] == '<';
}

static struct curl_buf *SB_Retrieve_Data(const source_data *s)
{
	CURL *curl;
	CURLcode res;
	struct curl_buf *curl_buf;
	long response_code = 0;
	char *content_type = NULL;

	curl = curl_easy_init();
	if (curl) {
		curl_easy_setopt(curl, CURLOPT_URL, s->address.url);
		curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	}
	else {
		Com_Printf_State(PRINT_FAIL, "SB_Retrieve_Data() Can't init cURL\n");
		return NULL;
	}

	curl_buf = curl_buf_init();
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_func);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, curl_buf);

	res = curl_easy_perform(curl);
	if (res != CURLE_OK) {
		Com_Printf("SB_Retrieve_Data(): Could not read URL %s\n", s->address.url);
		goto reject;
	}
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
	if (response_code && (response_code < 200 || response_code >= 300)) {
		Com_Printf("Server list URL %s returned status %ld\n", s->address.url, response_code);
		goto reject;
	}
	curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type);
	if (SB_IsHTMLResponse(curl_buf, content_type)) {
		Com_Printf("Server list URL %s returned HTML\n", s->address.url);
		goto reject;
	}

	curl_easy_cleanup(curl);
	return curl_buf;

reject:
	curl_easy_cleanup(curl);
	curl_buf_deinit(curl_buf);
	return NULL;
}

static void SB_Update_Source_From_URL(const source_data *s, server_data *servers[],
	int *serversn)
{
	struct curl_buf *curl_buf;

	if (s->type != type_url) {
		Com_Printf_State(PRINT_FAIL, "SB_Update_Source_From_URL() Invalid argument\n");
		return;
	}

	// Retrieve servers
	curl_buf = SB_Retrieve_Data(s);
	if (curl_buf == NULL) {
		// SB_Retrieve_Data will print meaningful error message
		return;
	}

	if (curl_buf->len)
		SB_Process_URL_Buffer(curl_buf->ptr, servers, serversn);
	if (*serversn)
		SB_CacheURLSource(s, servers, *serversn);

	curl_buf_deinit(curl_buf);
}

static void SB_ParseMasterReply(const byte *packet, size_t length, server_data **servers, int *count)
{
	static const char legacy_header[] = "\xff\xff\xff\xff" "d\n";
	static const char extended_header[] = "\xff\xff\xff\xff" "getserversExtResponse";
	qbool extended;

	if (length >= sizeof(legacy_header) - 1 && !memcmp(packet, legacy_header, sizeof(legacy_header) - 1)) {
		extended = false;
		packet += sizeof(legacy_header) - 1;
		length -= sizeof(legacy_header) - 1;
	}
	else if (length >= sizeof(extended_header) - 1 && !memcmp(packet, extended_header, sizeof(extended_header) - 1)) {
		extended = true;
		packet += sizeof(extended_header) - 1;
		length -= sizeof(extended_header) - 1;
	}
	else {
		return;
	}

	while (length && *count < MAX_SERVERS) {
		struct sockaddr_storage endpoint = {0};
		size_t ip_len = sizeof(struct in_addr);
		netadr_t addr;
		int i;

		if (extended) {
			if (*packet == '/')
				ip_len = sizeof(struct in6_addr);
			else if (*packet != '\\')
				break;
			packet++;
			length--;
		}
		// A short final entry also covers the extended reply's trailing "\\EOT".
		if (length < ip_len + sizeof(addr.port))
			break;

		if (ip_len == sizeof(struct in6_addr)) {
			struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&endpoint;
			v6->sin6_family = AF_INET6;
			memcpy(&v6->sin6_addr, packet, ip_len);
			memcpy(&v6->sin6_port, packet + ip_len, sizeof(v6->sin6_port));
		}
		else {
			struct sockaddr_in *v4 = (struct sockaddr_in *)&endpoint;
			v4->sin_family = AF_INET;
			memcpy(&v4->sin_addr, packet, ip_len);
			memcpy(&v4->sin_port, packet + ip_len, sizeof(v4->sin_port));
		}
		SockadrToNetadr(&endpoint, &addr);
		packet += ip_len + sizeof(addr.port);
		length -= ip_len + sizeof(addr.port);

		if (!addr.port)
			continue;
		for (i = 0; i < *count; i++) {
			if (NET_CompareAdr(servers[i]->address, addr))
				break;
		}
		if (i == *count)
			servers[(*count)++] = Create_Server2(addr);
	}
}

static void SB_QueryMaster(const netadr_t master, server_data **servers, int *count)
{
	static const char legacy_query[] = "c\n";
	static const char extended_query[] = "\xff\xff\xff\xff" "getserversExt FTE-Quake 3 empty full ipv4 ipv6";
	struct sockaddr_storage dest;
	socklen_t dest_len = NetadrToSockadr(&master, &dest);
	socket_t sock = UDP_OpenSocketForFamily(dest.ss_family, PORT_ANY);
	qbool sent = false;
	double deadline, remaining;
	int i;

	if (sock == INVALID_SOCKET)
		return;
	for (i = 0; i < sb_masterretries.value; i++) {
		// QuakeWorld masters expect the trailing NUL in their three-byte query.
		if (sendto(sock, legacy_query, sizeof(legacy_query), 0, (struct sockaddr *)&dest, dest_len) >= 0)
			sent = true;
		if (sendto(sock, extended_query, sizeof(extended_query) - 1, 0, (struct sockaddr *)&dest, dest_len) >= 0)
			sent = true;
	}

	deadline = Sys_DoubleTime() + sb_mastertimeout.value / 1000.0;
	while (sent && *count < MAX_SERVERS && (remaining = deadline - Sys_DoubleTime()) > 0) {
		byte packet[65536];
		fd_set readfds;
		struct timeval tv;
		struct sockaddr_storage peer;
		socklen_t peer_len = sizeof(peer);
		netadr_t from;
		int length;

		FD_ZERO(&readfds);
		FD_SET(sock, &readfds);
		tv.tv_sec = (long)remaining;
		tv.tv_usec = (long)((remaining - tv.tv_sec) * 1000000);
		if (select(sock + 1, &readfds, NULL, NULL, &tv) <= 0)
			break;

		length = recvfrom(sock, (char *)packet, sizeof(packet), 0, (struct sockaddr *)&peer, &peer_len);
		if (length < 0)
			break;
		SockadrToNetadr(&peer, &from);
		if (NET_CompareAdr(master, from))
			SB_ParseMasterReply(packet, length, servers, count);
	}
	closesocket(sock);
}

void Update_Source(source_data *s)
{
	int i;
	qbool should_dump = false;
	server_data *servers[MAX_SERVERS];
	int serversn = 0;

	if (s->type == type_dummy)
		return;

	if (s->type == type_file)
	{
		// read servers from file
		char name[1024];
		snprintf(name, sizeof (name), "sb/%s", s->address.filename);
		should_dump = SB_ReadServerList(SB_OpenSourceFile(name), servers, &serversn, false);
		GetLocalTime(&(s->last_update));
	}

	if (s->type == type_url)
	{	
		SB_Update_Source_From_URL(s, servers, &serversn);
	}

	if (s->type == type_master)
		SB_QueryMaster(s->address.address, servers, &serversn);

	SB_ServerList_Lock();
	// copy all servers to source list
	if (serversn > 0)
	{
		Reset_Source(s);
		s->servers = Q_malloc((serversn + (s->type==type_file ? MAX_UNBOUND : 0)) * sizeof(server_data *));
		for (i=0; i < serversn; i++)
			s->servers[i] = servers[i];
		s->serversn = serversn;
		s->servers_allocated = serversn + (s->type == type_file ? MAX_UNBOUND : 0);

		if (s->checked)
			SB_ServerList_Invalidate();

		if (sb_mastercache.value)
		{
			DumpSource(s);
			should_dump = false;
		}
		GetLocalTime(&(s->last_update));
	}
	else {
		if (s->type == type_file)
		{
			Reset_Source(s);
			s->servers = Q_malloc(MAX_UNBOUND * sizeof(server_data *));
		}
	}

	SB_ServerList_Unlock();
	if (should_dump)
		DumpSource(s);
	//Com_Printf ("Updating %15.15s: %d servers\n", s->name, serversn);
}

int updating_sources = 0;
int source_full_update = 0;

source_data **psources;
int psourcesn;

int Update_Multiple_Sources_Proc(void * lpParameter)
{
	source_data *masters[MAX_SOURCES];
	SYSTEMTIME now;
	int today, i, count = 0;

	GetLocalTime(&now);
	today = now.wSecond + 60 * (now.wMinute + 60 * (now.wHour + 24 * now.wDay));
	for (i = 0; i < psourcesn; i++) {
		source_data *s = psources[i];

		if (!s->checked)
			continue;
		if (s->type == type_file || s->type == type_url) {
			Update_Source(s);
		}
		else if (s->type == type_master) {
			if (s->last_update.wYear && !source_full_update) {
				SYSTEMTIME last = s->last_update;
				int updated = last.wSecond + 60 * (last.wMinute + 60 * (last.wHour + 24 * last.wDay));

				if (today > updated && today < updated + sb_sourcevalidity.value * 60)
					continue;
			}
			masters[count++] = s;
		}
	}

	for (i = 0; i < count && !abort_ping; i++) {
		Update_Source(masters[i]);
		ping_pos = (i + 1) / (double)count;
	}

    updating_sources = 0;
	SB_QueueTrigger(SB_TRIGGER_SOURCESUPDATED);
    return 0;
}

void Update_Init(source_data *s[], int sn)
{
    psources = s;
    psourcesn = sn;

    abort_ping = 0;
    updating_sources = 1;
    ping_pos = 0;
}

// starts asynchronous sources update
void Update_Multiple_Sources_Begin(source_data *s[], int sn)
{
	Update_Init(s, sn);
	if (Sys_CreateDetachedThread(Update_Multiple_Sources_Proc, NULL) < 0) {
		Com_Printf("Failed to create Update_Multiple_Sources_Proc thread\n");
	}
}

// starts synchronous sources update
void Update_Multiple_Sources(source_data *s[], int sn)
{
	Update_Init(s, sn);
    Update_Multiple_Sources_Proc(NULL);
}

void SB_Sources_Update(qbool full)
{
	source_full_update = full;
	Update_Multiple_Sources(sources, sourcesn);
    if (SDL_GetAtomicInt(&rebuild_servers_list))
        Rebuild_Servers_List();
}

void SB_Sources_Update_Begin(qbool full)
{
	source_full_update = full;
	Update_Multiple_Sources_Begin(sources, sourcesn);
}

unsigned int SB_Sources_Marked_Count(void)
{
	int i;
	unsigned int ret = 0;

	for (i = 0; i < sourcesn; i++) {
		if (sources[i]->checked == 1) {
			ret++;
		}
	}

	return ret;
}

void Toggle_Source(source_data *s)
{
	SB_ServerList_Lock();
	s->checked = !s->checked;
	SB_ServerList_Invalidate();
	SB_ServerList_Unlock();
}

void Mark_Source(source_data *s)
{
	SB_ServerList_Lock();
	if (!s->checked) {
		s->checked = 1;
		SB_ServerList_Invalidate();
	}
	SB_ServerList_Unlock();
}

void Unmark_Source(source_data *s)
{
	SB_ServerList_Lock();
	if (s->checked) {
		s->checked = 0;
		SB_ServerList_Invalidate();
	}
	SB_ServerList_Unlock();
}

char * next_space(char *s)
{
    char *ret = s;
    while (*ret  &&  !isspace2(*ret))
        ret++;
    return ret;
}

char * next_nonspace(char *s)
{
    char *ret = s;
    while (*ret  &&  isspace2(*ret))
        ret++;
    return ret;
}

char * next_quote(char *s)
{
    char *ret = s;
    while (*ret  &&  *ret != '\"')
        ret++;
    return ret;
}

qbool SB_Sources_Dump(void)
{
	FILE *f;
	int i;

	if (!FS_FCreateFile(SOURCES_LIST_FILENAME, &f, SB_DATA_DIRECTORY, "wt")) {
		return false;
	}
 
	for (i = 0; i < sourcesn; i++) {
		sb_source_type_t type = sources[i]->type;

		if (type == type_master || type == type_file || type == type_url) {
			const char *typestr;
			const char *name = sources[i]->name;
			const char *loc;

			if (type == type_master) {
				typestr = "master";
				loc = NET_AdrToString(sources[i]->address.address);
			}
			else if (type == type_url) {
				typestr = "url";
				loc = sources[i]->address.url;
			}
			else {
				typestr = "file";
				loc = sources[i]->address.filename;
			}
			
			fprintf(f, "%s \"%s\" %s\n", typestr, name, loc);
		}
	}

	fclose(f);

	return true;
}

int SB_Source_Add(const char* name, const char* address, sb_source_type_t type)
{
	source_data *s;
	int pos;

	if (!*name || !*address || sourcesn >= MAX_SOURCES)
		return -1;

	// create new source
	s = Create_Source();
	s->type = type;
	strlcpy (s->name, name, sizeof (s->name));

	if (s->type == type_file) {
		strlcpy (s->address.filename, address, sizeof (s->address.filename));
	}
	else if (s->type == type_url) {
		strlcpy(s->address.url, address, sizeof(s->address.url));
	}
	else if (!SB_ReadListAddress(address, &s->address.address, PORT_MASTER, false)) {
		Delete_Source(s);
		return -1;
	}

	SB_ServerList_Lock();
	pos = sourcesn++;
	sources[pos] = s;
	s->checked = 1;
	SB_ServerList_Invalidate();
	SB_ServerList_Unlock();
	Update_Source(s);

	SB_Sources_Dump();

	return pos;
}

void SB_Source_Remove(int i)
{
	SB_ServerList_Lock();
	if (i < 0 || i >= sourcesn || sources[i]->type == type_dummy) {
		SB_ServerList_Unlock();
		return;
	}

	Q_free(sources[i]);

	// remove from SB
	if (i < sourcesn - 1)
	{
		memmove(sources+i,
				sources+i + 1,
				(sourcesn-i-1)*sizeof(*sources));
	}
	sourcesn--;
	SB_ServerList_Invalidate();
	SB_ServerList_Unlock();

	SB_Sources_Dump();
}

void Reload_Sources(void)
{
    int i;
	vfsfile_t *f;
	char ln[2048];
    source_data *s;

	SB_ServerList_Lock();
    for (i=0; i < sourcesn; i++)
        Delete_Source(sources[i]);
    sourcesn = 0;

    // create dummy unbound source
    sources[0] = Create_Source();
    sources[0]->type = type_dummy;
    strlcpy (sources[0]->name, "Unbound", sizeof (sources[0]->name));
    sources[0]->servers = (server_data **) Q_malloc(MAX_UNBOUND*sizeof(server_data *));
	sources[0]->serversn = 0;
	sources[0]->servers_allocated = MAX_UNBOUND;

	sourcesn = 1;

	f = SB_OpenSourceFile(SOURCES_LIST_FILENAME);
	if (!f) 
	{
        //Com_Printf ("sources file not found: %s\n", SOURCES_PATH);
		SB_ServerList_Unlock();
		return;
	}

    s = Create_Source();
    while (sourcesn < MAX_SOURCES && VFS_GETS(f, ln, sizeof(ln)))
    {
		char line[2048];
        char *p, *q;

        if (sscanf(ln, "%[ -~	]s", line) != 1) {
			continue;
		}

        p = next_nonspace(line);
        if (*p == '/')
            continue;   // comment
        q = next_space(p);

		if (!strncmp(p, "master", q-p)) {
            s->type = type_master;
		}
		else if (!strncmp(p, "file", q-p)) {
			s->type = type_file;
		}
		else if (!strncmp(p, "url", q-p)) {
			s->type = type_url;
		}
		else {
			continue;
		}

        p = next_nonspace(q);
        q = (*p == '\"') ? next_quote(++p) : next_space(p);

        if (q-p <= 0)
            continue;

        strlcpy (s->name, p, min(q-p+1, MAX_SOURCE_NAME+1));

        p = next_nonspace(q+1);
        q = next_space(p);
        *q = 0;

        if (q-p <= 0)
            continue;

        if (s->type == type_file)
            strlcpy (s->address.filename, p, sizeof (s->address.filename));
		else if (s->type == type_url)
			strlcpy (s->address.url, p, sizeof (s->address.url));
        else
            if (!SB_ReadListAddress(p, &s->address.address, PORT_MASTER, false))
                continue;

        sources[sourcesn] = Create_Source();
        i = sources[sourcesn]->unique;
        memcpy(sources[sourcesn], s, sizeof(source_data));
        sources[sourcesn]->unique = i;
        sourcesn++;
    }

    Delete_Source(s);
	VFS_CLOSE(f);

    //Com_Printf("Read %d sources for Server Browser\n", sourcesn);

    // update all file sources
    for (i=0; i < sourcesn; i++) {
        if (sources[i]->type == type_file)
            Update_Source(sources[i]);
        else if (sources[i]->type == type_master || sources[i]->type == type_url)
            Precache_Source(sources[i]);
    }

	SB_ServerList_Invalidate();
    resort_sources = 1;
	SB_ServerList_Unlock();
}

SDL_AtomicInt rebuild_servers_list;
static unsigned int serverlist_generation;
static server_data *collected_servers[MAX_SERVERS];
static int collected_servers_count = -1;

void SB_ServerList_Invalidate(void)
{
	serverlist_generation++;
	collected_servers_count = -1;
	SDL_SetAtomicInt(&rebuild_servers_list, 1);
}

unsigned int SB_ServerList_Generation(void)
{
	return serverlist_generation;
}

int SB_ServerList_Collect(server_data *list[MAX_SERVERS])
{
	int count = 0;
	int i, j;

	// The graph worker and the browser can share the collection for this generation.
	if (collected_servers_count >= 0) {
		memcpy(list, collected_servers, collected_servers_count * sizeof(list[0]));
		return collected_servers_count;
	}

	for (i = 0; i < sourcesn; i++) {
		const source_data *source = sources[i];
		if (!source->checked)
			continue;

		for (j = 0; j < source->serversn; j++) {
			server_data *server = source->servers[j];
			int k;

			if (!server)
				continue;

			for (k = 0; k < count; k++) {
				if (NET_CompareAdr(list[k]->address, server->address))
					break;
			}

			if (k == count && count < MAX_SERVERS)
				list[count++] = server;
		}
	}
	memcpy(collected_servers, list, count * sizeof(list[0]));
	collected_servers_count = count;
	return count;
}

void Rebuild_Servers_List(void)
{
	SB_ServerList_Lock();
	if (!SDL_GetAtomicInt(&rebuild_servers_list)) {
		SB_ServerList_Unlock();
		return;
	}
	serversn = SB_ServerList_Collect(servers);
	resort_servers = 1;
	rebuild_all_players = 1;
	Servers_pos = 0;
	serversn_passed = serversn;
	SDL_SetAtomicInt(&rebuild_servers_list, 0);

	SB_ServerList_Unlock();
}

void DumpSource(source_data *s)
{
    FILE *f;
    int i;
    char buf[1024];

    if (s->type == type_file)
        snprintf(buf, sizeof (buf), "sb/%s", s->address.filename);
    else if (s->type == type_master)
    {
        SB_MasterCacheFilename(s->address.address, buf, sizeof(buf));
    }
    else
        return;

//    f = fopen(buf, "wt");
//    if (f == NULL)
//        return;
    if (!FS_FCreateFile(buf, &f, SB_DATA_DIRECTORY, "wt"))
        return;

    for (i=0; i < s->serversn; i++)
        fprintf(f, "%s\n", NET_AdrToString(s->servers[i]->address));

    fclose(f);
}

void RemoveFromFileSource(source_data *source, server_data *serv)
{
	int i;

	SB_ServerList_Lock();
	for (i = 0; i < source->serversn; i++) {
		int j;
		qbool in_other_source = false;

		if (!NET_CompareAdr(source->servers[i]->address, serv->address)) {
			continue;
		}

		for (j = 0; j < sourcesn; j++) {
			if (source != sources[j] && IsInSource(sources[j], serv)) {
				in_other_source = true;
				break;
			}
		}

		if (i != source->serversn - 1) {
			memmove(source->servers + i, source->servers + i + 1,
			        (source->serversn - i - 1) * sizeof(*source->servers));
		}
		source->serversn--;
		SB_ServerList_Invalidate();

		if (!in_other_source) {
			source_data *unbound = sources[0];
			if (unbound->serversn < MAX_UNBOUND && !IsInSource(unbound, serv)) {
				unbound->servers[unbound->serversn++] = serv;
			}
			Mark_Source(unbound);
		}
		SB_ServerList_Unlock();

		DumpSource(source);
		return;
	}
	SB_ServerList_Unlock();
}

void AddToFileSource(source_data *source, server_data *serv)
{
	if (IsInSource(source, serv))
		return;

	SB_ServerList_Lock();

    // reallocate buffer if we've run out of space
	if (source->serversn >= source->servers_allocated) {
		int new_size = source->servers_allocated + 4;
		server_data** newlist = Q_malloc(new_size * sizeof(server_data*));

		memcpy(newlist, source->servers, sizeof(server_data*) * source->servers_allocated);
		Q_free(source->servers);
		source->servers = newlist;
		source->servers_allocated = new_size;
	}

	source->servers[source->serversn++] = Clone_Server(serv);
	SB_ServerList_Invalidate();

	SB_ServerList_Unlock();

	DumpSource(source);
	Mark_Source(sources[0]);
}
