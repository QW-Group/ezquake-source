/*
cl_http.h -- HTTP and HTTPS requests of the client

The requests run on the main thread and end in a callback from CL_HTTP_Frame.
Only http and https are followed, also after a redirect; certificates are
verified. An optional bearer token is confined to its HTTPS origin. Client only.
*/

#ifndef CL_HTTP_H
#define CL_HTTP_H

typedef enum {
	CL_HTTP_OK, // a reply came: status is its HTTP status
	CL_HTTP_DNS, // the host name did not resolve
	CL_HTTP_TIMEOUT, // no connection in time, too slow for too long, or the request's time ran out
	CL_HTTP_REFUSED, // the connection was refused
	CL_HTTP_CLOSED, // the connection broke before the reply was whole
	CL_HTTP_UNTRUSTED, // the certificate did not verify
	CL_HTTP_TOOLARGE, // the body passed a byte cap
	CL_HTTP_FAILED // any other failure
} cl_http_error_t;

// The end of a request, never after CL_HTTP_Cancel. data is the decoded body of a 2xx
// reply, NUL-terminated and the callback's to Q_free, else NULL.
typedef void (*cl_http_done_t)(void *ctx, int status, cl_http_error_t error, char *data, size_t len);

typedef struct cl_http_request_s {
	const char *url; // http:// or https://
	const char *auth_origin; // HTTPS origin without a trailing slash, or NULL
	const char *bearer; // copied on start, never sent to another origin
	const char *content_type; // NULL for a GET, else a POST of body
	const char *body;
	size_t body_len;
	size_t max_bytes; // a longer body fails the request
	int timeout; // seconds the whole request may take, 0 for no limit
	cl_http_done_t done;
	void *ctx;
} cl_http_request_t;

// An HTTPS origin with an optional port, without a path, query or fragment.
qbool CL_HTTP_ValidOrigin(const char *origin);

// The request's handle, 0 when it cannot be made.
unsigned int CL_HTTP_Start(const cl_http_request_t *request);
// No callback comes for the request; a handle that ended is ignored.
void CL_HTTP_Cancel(unsigned int handle);
// Runs the requests and calls back for those that ended.
void CL_HTTP_Frame(void);
// Cancels every request.
void CL_HTTP_Shutdown(void);

#endif /* CL_HTTP_H */
