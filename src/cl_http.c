/*
cl_http.c -- HTTP and HTTPS requests of the client

libcurl's multi interface, polled from the host frame while a request is on
its way. A 301, 302 or 303 is followed by hand, with the same method and body,
so that each new address is checked to be http or https.
*/

#include "quakedef.h"
#include <curl/curl.h>
#include "cl_http.h"

// Our limits: seconds to connect, and seconds below a byte a second.
#define CL_HTTP_CONNECT_TIMEOUT 16
#define CL_HTTP_STALL_TIMEOUT 32
// The most redirects one request follows.
#define CL_HTTP_REDIRECTS 10
// Our limit: bytes the replies on their way hold together. A growing buffer is at most
// twice its bytes, or 16 KiB, and is trimmed to them when handed over.
#define CL_HTTP_MEMORY (64 << 20)

typedef struct cl_http_s {
	unsigned int handle;
	CURL *curl;
	struct curl_slist *headers;
	int redirects;
	double deadline; // Sys_DoubleTime when the request's time runs out, 0 for none
	char *body; // the reply so far
	size_t len, cap; // len is counted against CL_HTTP_MEMORY
	size_t max_bytes;
	cl_http_error_t error; // why the write callback stopped the transfer
	qbool skipped; // the write callback stopped a body that is not kept
	char *auth_origin; // redirects must stay here when sending a bearer token
	char *location; // the reply's first Location header
	cl_http_done_t done;
	void *ctx;
	struct cl_http_s *next;
} cl_http_t;

static CURLM *cl_http_multi;
static cl_http_t *cl_http_active;
static unsigned int cl_http_last;
static size_t cl_http_memory;

static qbool CL_HTTP_Scheme(const char *url)
{
	return !strncasecmp(url, "http://", 7) || !strncasecmp(url, "https://", 8);
}

static qbool CL_HTTP_Success(long code)
{
	return code >= 200 && code <= 299;
}

// A header value without line breaks or other control characters.
static qbool CL_HTTP_HeaderValue(const char *s)
{
	for (; *s; s++) {
		if ((byte)*s < ' ' || *s == 127) {
			return false;
		}
	}
	return true;
}

qbool CL_HTTP_ValidOrigin(const char *origin)
{
	CURLU *u;
	qbool ok;

	if (strncasecmp(origin, "https://", 8) || !origin[8] || strpbrk(origin + 8, "/?#@\\%") || !CL_HTTP_HeaderValue(origin)) {
		return false;
	}
	if (!(u = curl_url())) {
		return false;
	}
	ok = curl_url_set(u, CURLUPART_URL, origin, CURLU_DISALLOW_USER) == CURLUE_OK;
	curl_url_cleanup(u);
	return ok;
}

// Require the whole authority, including any explicit port, on every hop.
static qbool CL_HTTP_AtOrigin(const char *url, const char *origin)
{
	size_t n = strlen(origin);

	return !strncasecmp(url, origin, n) && (!url[n] || strchr("/?#", url[n]));
}

static size_t CL_HTTP_Write(char *data, size_t size, size_t count, void *user)
{
	cl_http_t *r = (cl_http_t *)user;
	size_t len = size * count, need, limit, cap;
	long code = 0;

	curl_easy_getinfo(r->curl, CURLINFO_RESPONSE_CODE, &code);
	// Only a 2xx body is kept, so another reply ends here; its headers came before.
	if (!CL_HTTP_Success(code)) {
		r->skipped = true;
		return 0;
	}
	// Decoded bytes count, so a small gzip body cannot pass the caps.
	if (len > r->max_bytes - r->len || len > CL_HTTP_MEMORY - cl_http_memory) {
		r->error = CL_HTTP_TOOLARGE;
		return 0;
	}
	// Room for the bytes and a NUL, which counts against neither cap.
	need = r->len + len + 1;
	if (need > r->cap) {
		limit = (r->max_bytes < CL_HTTP_MEMORY ? r->max_bytes : CL_HTTP_MEMORY) + 1;
		cap = r->cap * 2 > need ? r->cap * 2 : need;
		if (cap < 16384) {
			cap = 16384;
		}
		if (cap > limit) {
			cap = limit;
		}
		r->body = (char *)Q_realloc(r->body, cap);
		r->cap = cap;
	}
	memcpy(r->body + r->len, data, len);
	r->len += len;
	cl_http_memory += len;
	return len;
}

// Keeps the Location, as a redirect whose body was stopped has none from libcurl.
static size_t CL_HTTP_Header(char *line, size_t size, size_t count, void *user)
{
	cl_http_t *r = (cl_http_t *)user;
	size_t len = size * count, start = 9;

	// Each reply, also an interim one, starts with its status line.
	if (len >= 5 && !strncmp(line, "HTTP/", 5)) {
		Q_free(r->location);
		r->location = NULL;
	}
	else if (!r->location && len > start && !strncasecmp(line, "Location:", start)) {
		while (start < len && (line[start] == ' ' || line[start] == '\t')) {
			start++;
		}
		while (len > start && (byte)line[len - 1] <= ' ') {
			len--;
		}
		if (len > start) {
			r->location = (char *)Q_malloc(len - start + 1);
			memcpy(r->location, line + start, len - start);
		}
	}
	return size * count;
}

// The Location resolved against the address that sent it, for Q_free; NULL for none.
static char *CL_HTTP_Location(cl_http_t *r)
{
	char *base = NULL, *url = NULL, *resolved = NULL;
	CURLU *u;

	if (!r->location || curl_easy_getinfo(r->curl, CURLINFO_EFFECTIVE_URL, &base) != CURLE_OK || !base || !(u = curl_url())) {
		return NULL;
	}
	if (curl_url_set(u, CURLUPART_URL, base, 0) == CURLUE_OK && curl_url_set(u, CURLUPART_URL, r->location, CURLU_NON_SUPPORT_SCHEME) == CURLUE_OK && curl_url_get(u, CURLUPART_URL, &url, 0) == CURLUE_OK) {
		resolved = Q_strdup(url);
	}
	curl_free(url);
	curl_url_cleanup(u);
	return resolved;
}

static void CL_HTTP_Free(cl_http_t *r)
{
	if (r->curl) {
		curl_multi_remove_handle(cl_http_multi, r->curl);
		curl_easy_cleanup(r->curl);
	}
	curl_slist_free_all(r->headers);
	Q_free(r->auth_origin);
	Q_free(r->location);
	if (r->body) {
		cl_http_memory -= r->len;
	}
	Q_free(r->body);
	Q_free(r);
}

static void CL_HTTP_Unlink(cl_http_t *r)
{
	cl_http_t **link;

	for (link = &cl_http_active; *link; link = &(*link)->next) {
		if (*link == r) {
			*link = r->next;
			break;
		}
	}
}

static cl_http_error_t CL_HTTP_Failure(cl_http_t *r, CURLcode result)
{
	if (r->error != CL_HTTP_OK) {
		return r->error;
	}
	switch (result) {
		case CURLE_COULDNT_RESOLVE_PROXY:
		case CURLE_COULDNT_RESOLVE_HOST:
			return CL_HTTP_DNS;
		case CURLE_OPERATION_TIMEDOUT:
			return CL_HTTP_TIMEOUT;
		case CURLE_COULDNT_CONNECT:
			return CL_HTTP_REFUSED;
		case CURLE_GOT_NOTHING:
		case CURLE_PARTIAL_FILE:
		case CURLE_RECV_ERROR:
		case CURLE_SEND_ERROR:
			return CL_HTTP_CLOSED;
		case CURLE_PEER_FAILED_VERIFICATION:
			return CL_HTTP_UNTRUSTED;
		default:
			return CL_HTTP_FAILED;
	}
}

// The same request again, to where a 301, 302 or 303 points, in the request's time
// left; with none left, result becomes a timeout.
static qbool CL_HTTP_Redirect(cl_http_t *r, CURLcode *result)
{
	char *url = CL_HTTP_Location(r);
	CURLcode set;
	long left = 0;

	if (!url || !CL_HTTP_Scheme(url) || (r->auth_origin && !CL_HTTP_AtOrigin(url, r->auth_origin)) || ++r->redirects > CL_HTTP_REDIRECTS) {
		Con_DPrintf("HTTP: redirect not followed\n");
		Q_free(url);
		return false;
	}
	if (r->deadline && (left = (long)((r->deadline - Sys_DoubleTime()) * 1000)) <= 0) {
		*result = CURLE_OPERATION_TIMEDOUT;
		Q_free(url);
		return false;
	}
	Q_free(r->location);
	r->location = NULL;
	r->skipped = false;
	curl_multi_remove_handle(cl_http_multi, r->curl);
	set = curl_easy_setopt(r->curl, CURLOPT_URL, url);
	Q_free(url);
	if (set == CURLE_OK && left) {
		set = curl_easy_setopt(r->curl, CURLOPT_TIMEOUT_MS, left);
	}
	return set == CURLE_OK && curl_multi_add_handle(cl_http_multi, r->curl) == CURLM_OK;
}

static void CL_HTTP_Finished(cl_http_t *r, CURLcode result)
{
	cl_http_error_t error = CL_HTTP_OK;
	char *data = NULL;
	long code = 0;

	// A body that is not kept was stopped on purpose.
	if (result == CURLE_WRITE_ERROR && r->skipped) {
		result = CURLE_OK;
	}
	curl_easy_getinfo(r->curl, CURLINFO_RESPONSE_CODE, &code);
	if (result == CURLE_OK && (code == 301 || code == 302 || code == 303) && CL_HTTP_Redirect(r, &result)) {
		return;
	}
	CL_HTTP_Unlink(r);
	if (result != CURLE_OK) {
		error = CL_HTTP_Failure(r, result);
		Con_DPrintf("HTTP: %s\n", curl_easy_strerror(result));
	}
	else if (CL_HTTP_Success(code)) {
		data = (char *)Q_realloc(r->body, r->len + 1);
		data[r->len] = 0;
		r->body = NULL;
		cl_http_memory -= r->len;
	}
	if (r->done) {
		r->done(r->ctx, (int)code, error, data, r->len);
	}
	else {
		Q_free(data);
	}
	CL_HTTP_Free(r);
}

void CL_HTTP_Frame(void)
{
	CURLMsg *msg;
	char *r;
	int running, queued;

	if (!cl_http_active) {
		return;
	}
	curl_multi_perform(cl_http_multi, &running);
	while ((msg = curl_multi_info_read(cl_http_multi, &queued))) {
		r = NULL;
		if (msg->msg == CURLMSG_DONE && curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &r) == CURLE_OK && r) {
			CL_HTTP_Finished((cl_http_t *)r, msg->data.result);
		}
	}
}

static cl_http_t *CL_HTTP_Find(unsigned int handle)
{
	cl_http_t *r = cl_http_active;

	while (r && r->handle != handle) {
		r = r->next;
	}
	return r;
}

void CL_HTTP_Cancel(unsigned int handle)
{
	cl_http_t *r = CL_HTTP_Find(handle);

	if (r) {
		CL_HTTP_Unlink(r);
		CL_HTTP_Free(r);
	}
}

void CL_HTTP_Shutdown(void)
{
	cl_http_t *r;

	while ((r = cl_http_active)) {
		cl_http_active = r->next;
		CL_HTTP_Free(r);
	}
	if (cl_http_multi) {
		curl_multi_cleanup(cl_http_multi);
		cl_http_multi = NULL;
	}
}

static qbool CL_HTTP_Setup(cl_http_t *r, const cl_http_request_t *q)
{
	CURL *c = r->curl;
	char *header;
	size_t len;

	if (curl_easy_setopt(c, CURLOPT_URL, q->url) != CURLE_OK) {
		return false;
	}
#if LIBCURL_VERSION_NUM >= 0x075500
	curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
#else
	curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
	curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
	curl_easy_setopt(c, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L);
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	// A gzip reply reaches the write callback decoded; nothing else is asked for.
	curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "gzip");
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, (long)CL_HTTP_CONNECT_TIMEOUT);
	curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
	curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, (long)CL_HTTP_STALL_TIMEOUT);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)(q->timeout > 0 ? q->timeout : 0));
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, CL_HTTP_Write);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, r);
	curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, CL_HTTP_Header);
	curl_easy_setopt(c, CURLOPT_HEADERDATA, r);
	curl_easy_setopt(c, CURLOPT_PRIVATE, (char *)r);
	if (q->auth_origin || q->bearer) {
		if (!q->auth_origin || !q->bearer || !*q->bearer || !CL_HTTP_HeaderValue(q->bearer) ||
			!CL_HTTP_ValidOrigin(q->auth_origin) || !CL_HTTP_AtOrigin(q->url, q->auth_origin)) {
			return false;
		}
		if (curl_easy_setopt(c, CURLOPT_HTTPAUTH, (long)CURLAUTH_BEARER) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_XOAUTH2_BEARER, q->bearer) != CURLE_OK) {
			return false;
		}
		r->auth_origin = Q_strdup(q->auth_origin);
	}
	if (!q->content_type) {
		return true;
	}
	len = strlen(q->content_type) + sizeof("Content-Type: ");
	header = (char *)Q_malloc(len);
	snprintf(header, len, "Content-Type: %s", q->content_type);
	r->headers = curl_slist_append(r->headers, header);
	Q_free(header);
	// The body goes with the request, without waiting for a 100 Continue.
	r->headers = curl_slist_append(r->headers, "Expect:");
	curl_easy_setopt(c, CURLOPT_HTTPHEADER, r->headers);
	curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)q->body_len);
	return curl_easy_setopt(c, CURLOPT_COPYPOSTFIELDS, q->body ? q->body : "") == CURLE_OK;
}

unsigned int CL_HTTP_Start(const cl_http_request_t *q)
{
	cl_http_t *r;

	if (!q->url || !CL_HTTP_Scheme(q->url) || (q->content_type && !CL_HTTP_HeaderValue(q->content_type))) {
		Con_DPrintf("HTTP: not an http or https request\n");
		return 0;
	}
	if (!cl_http_multi && !(cl_http_multi = curl_multi_init())) {
		return 0;
	}
	r = (cl_http_t *)Q_malloc(sizeof(*r));
	r->max_bytes = q->max_bytes;
	if (q->timeout > 0) {
		r->deadline = Sys_DoubleTime() + q->timeout;
	}
	r->done = q->done;
	r->ctx = q->ctx;
	if (!(r->curl = curl_easy_init()) || !CL_HTTP_Setup(r, q) || curl_multi_add_handle(cl_http_multi, r->curl) != CURLM_OK) {
		CL_HTTP_Free(r);
		return 0;
	}
	if (!++cl_http_last) {
		++cl_http_last;
	}
	r->handle = cl_http_last;
	r->next = cl_http_active;
	cl_http_active = r;
	return r->handle;
}
