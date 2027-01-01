/*
menuqc_web.c -- the web requests of menu.dat

uri_get and uri_post on the client's HTTP requests. A reply waits for the next
MenuQC_Frame to reach URI_Get_Callback; the requests of a module that unloads
go with it. None of this is offered to csprogs.dat.
*/

#include "quakedef.h"
#include "pr1vm.h"
#include "csqc_vm.h"
#include "menuqc.h"
#include "cl_http.h"

// A request is refused while more than this many of the module's are on their way.
#define MENUQC_WEB_PENDING 32

// Our limits: bytes of one reply, and seconds a request may take.
#define MENUQC_WEB_REPLY (64 << 20)
#define MENUQC_WEB_TIMEOUT 64

// The callback's status for failures without an HTTP status.
#define MENUQC_WEB_TOOLARGE 413
#define MENUQC_WEB_DNSFAILURE 900
#define MENUQC_WEB_NORESPONSE 901
#define MENUQC_WEB_REFUSED 902
#define MENUQC_WEB_EOF 903
#define MENUQC_WEB_UNTRUSTED 905

typedef struct menuqc_request_s {
	unsigned int http; // the request while on its way
	float id;
	int self; // the module's self when it asked
	int status;
	char *data; // the body for the module, NULL for none
	size_t len;
	struct menuqc_request_s *next;
} menuqc_request_t;

extern cvar_t pr_enable_uriget;

static menuqc_request_t *menuqc_web_active;
static menuqc_request_t *menuqc_web_done; // finished, in the order they finished
static menuqc_request_t **menuqc_web_donetail = &menuqc_web_done;
static int menuqc_web_pending;

static int MenuQC_WebStatus(int status, cl_http_error_t error)
{
	switch (error) {
		case CL_HTTP_OK:
			return status == 200 ? 0 : status;
		case CL_HTTP_TOOLARGE:
			return MENUQC_WEB_TOOLARGE;
		case CL_HTTP_DNS:
			return MENUQC_WEB_DNSFAILURE;
		case CL_HTTP_TIMEOUT:
			return MENUQC_WEB_NORESPONSE;
		case CL_HTTP_REFUSED:
			return MENUQC_WEB_REFUSED;
		case CL_HTTP_CLOSED:
			return MENUQC_WEB_EOF;
		case CL_HTTP_UNTRUSTED:
			return MENUQC_WEB_UNTRUSTED;
		default:
			return 0; // no reason known
	}
}

static void MenuQC_WebDone(void *ctx, int status, cl_http_error_t error, char *data, size_t len)
{
	menuqc_request_t *r = (menuqc_request_t *)ctx, **link;

	for (link = &menuqc_web_active; *link; link = &(*link)->next) {
		if (*link == r) {
			*link = r->next;
			break;
		}
	}
	menuqc_web_pending--;
	r->status = MenuQC_WebStatus(status, error);
	// Only a 200, 201 or 202 reply has a body for the module.
	if (data && (status == 200 || status == 201 || status == 202)) {
		r->data = data;
		r->len = len;
	}
	else {
		Q_free(data);
	}
	r->next = NULL;
	*menuqc_web_donetail = r;
	menuqc_web_donetail = &r->next;
}

void MenuQC_WebFrame(void)
{
	menuqc_request_t *r;
	qbool alive;

	// An unloading module drops the rest of the queue.
	while ((r = menuqc_web_done)) {
		if (!(menuqc_web_done = r->next)) {
			menuqc_web_donetail = &menuqc_web_done;
		}
		alive = MenuQC_UriGetCallback(r->id, (float)r->status, r->data, (int)r->len, r->self);
		Q_free(r->data);
		Q_free(r);
		if (!alive) {
			break;
		}
	}
}

void MenuQC_CancelRequests(void)
{
	menuqc_request_t *r;

	while ((r = menuqc_web_active)) {
		menuqc_web_active = r->next;
		CL_HTTP_Cancel(r->http);
		Q_free(r);
	}
	while ((r = menuqc_web_done)) {
		menuqc_web_done = r->next;
		Q_free(r->data);
		Q_free(r);
	}
	menuqc_web_donetail = &menuqc_web_done;
	menuqc_web_pending = 0;
}

/*
 float(string url, float id, optional string content_type, optional string data, optional float strbuf, optional float keyid) uri_get = #513
 float(...) uri_post = #513
 1 when the request is on its way; URI_Get_Callback gets the reply. A content
 type makes it a POST of data, or of the strings in the buffer strbuf with data
 between them. A keyid from uri_auth_new or uri_auth_get selects a bearer token.
 Omit it or use -1 for an unauthenticated request.
*/
static void MenuQC_Uri_Get(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const char *url, *type = "", *data = "";
	char *joined = NULL;
	cl_http_request_t q;
	menuqc_request_t *r;
	float id;
	int self, buf;

	if (!vm) {
		return;
	}
	vm->globals[OFS_RETURN] = 0;
	if (!(url = CSQCVM_Str(OFS_PARM0))) {
		url = "";
	}
	id = vm->globals[OFS_PARM1];
	if (vm->argc > 2 && !(type = CSQCVM_Str(OFS_PARM2))) {
		type = "";
	}
	if (vm->argc > 3 && !(data = CSQCVM_Str(OFS_PARM3))) {
		data = "";
	}
	if (!pr_enable_uriget.value) {
		Con_Printf("%s: blocking \"%s\"\n", pr_enable_uriget.name, url);
		return;
	}
	if (menuqc_web_pending > MENUQC_WEB_PENDING) {
		Con_Printf("MenuQC: uri_get(\"%s\", %g): too many requests on their way\n", url, id);
		return;
	}
	memset(&q, 0, sizeof(q));
	q.url = url;
	if (vm->argc > 5 && !MenuQC_Authenticate(&q, vm->globals[OFS_PARM5])) {
		return;
	}
	if (*type && vm->argc > 4 && (buf = Q_ftoi(vm->globals[OFS_PARM4]))) {
		if (!(joined = CSQC_Client_BufImplode(vm, buf, data))) {
			Con_DPrintf("MenuQC: uri_post: no such string buffer\n");
			return;
		}
		data = joined;
	}
	self = PR1VM_FindGlobal(vm, "self");
	r = (menuqc_request_t *)Q_malloc(sizeof(*r));
	r->id = id;
	r->self = self >= 0 ? *(int *)&vm->globals[self] : 0;
	if (*type) {
		q.content_type = type;
		q.body = data;
		q.body_len = strlen(data);
	}
	q.max_bytes = MENUQC_WEB_REPLY;
	q.timeout = MENUQC_WEB_TIMEOUT;
	q.done = MenuQC_WebDone;
	q.ctx = r;
	r->http = CL_HTTP_Start(&q); // copies the body
	Q_free(joined);
	if (!r->http) {
		Q_free(r);
		return;
	}
	r->next = menuqc_web_active;
	menuqc_web_active = r;
	menuqc_web_pending++;
	vm->globals[OFS_RETURN] = 1;
}

void MenuQC_RegisterWebBuiltins(pr1vm_t *vm)
{
	MenuQC_RegisterAuthBuiltins(vm);
	PR1VM_RegisterBuiltin(vm, 513, (builtin_t)MenuQC_Uri_Get); // #513 float(string url, float id, optional string content_type, optional string data, optional float strbuf, optional float keyid) uri_get
}
