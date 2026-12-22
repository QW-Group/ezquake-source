#include "quakedef.h"
#include "sb_source_http.h"
#include <ctype.h>
#include <curl/curl.h>

#define SB_HTTP_MAX_BODY (1024 * 1024)

typedef struct {
	char *bytes;
	size_t used, capacity;
	qbool (*cancelled)(void *);
	void *context;
} sb_http_body_t;

static size_t SB_HTTPWrite(char *data, size_t size, size_t count, void *userdata)
{
	sb_http_body_t *body = userdata;
	size_t length, required;

	if (size && count > (SB_HTTP_MAX_BODY - body->used) / size)
		return 0;
	length = size * count;
	if (!length)
		return 0;

	required = body->used + length;
	if (required > body->capacity) {
		size_t capacity = max(required, min(SB_HTTP_MAX_BODY, max(4096, body->capacity * 2)));
		char *grown = realloc(body->bytes, capacity);

		if (!grown)
			return 0;
		body->bytes = grown;
		body->capacity = capacity;
	}
	memcpy(body->bytes + body->used, data, length);
	body->used = required;
	return length;
}

static qbool SB_HTTPParse(const sb_http_body_t *body, sb_list_input_t *list)
{
	size_t offset = 0;

	while (offset < body->used) {
		char line[SB_LIST_LINE_SIZE], *text = line;
		const char *start = body->bytes + offset;
		const char *end = memchr(start, '\n', body->used - offset);
		size_t length = end ? (size_t)(end - start) : body->used - offset;

		if (length >= sizeof(line) || memchr(start, 0, length))
			return false;
		memcpy(line, start, length);
		line[length] = 0;
		offset += length + (end != NULL);
		while (isspace((unsigned char)*text))
			++text;
		if (*text == '#' || (text[0] == '/' && text[1] == '/'))
			continue;
		if (!SB_ListAppendLine(list, text))
			return false;
	}
	SB_ListFinish(list);
	return true;
}

static int SB_HTTPProgress(void *userdata, curl_off_t total, curl_off_t received, curl_off_t upload, curl_off_t sent)
{
	const sb_http_body_t *body = userdata;

	return body->cancelled(body->context);
}

qbool SB_HTTPFetch(const char *url, sb_list_input_t *list, qbool (*cancelled)(void *), void *context)
{
	CURL *curl = curl_easy_init();
	sb_http_body_t body = { .cancelled = cancelled, .context = context };
	qbool ok = false;
	long status = 0;

	if (!curl)
		return false;
	// Shared builds can run with a libcurl older than the build headers.
	if (curl_easy_setopt(curl, CURLOPT_URL, url) != CURLE_OK ||
	    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS)) != CURLE_OK ||
	    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS)) != CURLE_OK) {
		curl_easy_cleanup(curl);
		return false;
	}
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
	curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, SB_HTTPWrite);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, SB_HTTPProgress);
	curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &body);
	if (curl_easy_perform(curl) == CURLE_OK && curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) == CURLE_OK &&
	    status == 200 && !cancelled(context))
		ok = SB_HTTPParse(&body, list);

	curl_easy_cleanup(curl);
	free(body.bytes);
	return ok;
}
