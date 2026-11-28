
// central.c - communication with central server

#include "qwsvdef.h"
#include <curl/curl.h>
#ifndef SERVERONLY
#include "quakedef.h"
#endif

#if defined(_WIN32) && defined(SV_WINDOWS_MVDSV)
#pragma comment(lib, "libcurld.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "wldap32.lib")
#endif

#define GENERATE_CHALLENGE_PATH     "Authentication/GenerateChallenge"
#define CHALLENGETEXT_RESPONSE_PATH "Authentication/GenerateResponse"
#define VERIFY_RESPONSE_PATH        "Authentication/VerifyResponse"
#define CHECKIN_PATH                "ServerApi/Checkin"
#define MIN_CHECKIN_PERIOD          60

#ifndef SERVERONLY
// Have set this to read-only to stop this accidentally on-purpose being set to another site by someone else's config
static cvar_t cl_www_address = { "cl_www_address", "https://badplace.eu/", CVAR_ROM };
#else
static cvar_t sv_www_address = { "sv_www_address", "" };
static cvar_t sv_www_authkey = { "sv_www_authkey", "", CVAR_NOTFROMSERVER | CVAR_NOUNSAFEEXPAND };
static cvar_t sv_www_checkin_period = { "sv_www_checkin_period", "60" };

static void Web_ConstructServerURL(char* url, const char* path, int sizeof_url);
#endif

static CURLM* curl_handle = NULL;

static double last_checkin_time;

static void Web_ConstructGenericURL(const char* base_url, char* url, const char* path, int sizeof_url);

#define MAX_RESPONSE_LENGTH    (4096*2)

struct web_request_data_s;

typedef void(*web_response_func_t)(struct web_request_data_s* req, qbool valid);

#ifdef SERVERONLY
static void Web_SubmitRequestFormServer(const char* url, struct curl_httppost* first_form_ptr, struct curl_httppost* last_form_ptr, web_response_func_t callback, const char* requestId, void* internal_data);
#endif

typedef struct web_request_data_s {
	CURL*               handle;
	double              time_sent;

	// Keep room for the terminator after a full response.
	char                response[MAX_RESPONSE_LENGTH + 1];
	size_t              response_length;

	// form data
	struct curl_httppost *first_form_ptr;
	struct curl_httppost *last_form_ptr;

	// called when response complete
	web_response_func_t onCompleteCallback;
	void*               internal_data;
	char*               request_id;                 // if set, content will be passed to game-mod. will be Q_free()'d

	struct web_request_data_s* next;
} web_request_data_t;

static web_request_data_t* web_requests;

static size_t Web_StandardTokenWrite(void* buffer, size_t size, size_t nmemb, void* userp)
{
	web_request_data_t* data = (web_request_data_t*)userp;
	size_t available = MAX_RESPONSE_LENGTH - data->response_length;
	size_t length;

	if (size && nmemb > available / size) {
		Con_DPrintf("WWW: Response exceeds %d bytes\n", MAX_RESPONSE_LENGTH);
		return 0;
	}
	length = size * nmemb;
	if (length) {
		Con_DPrintf("WWW: response received, writing %zu bytes\n", length);
		memcpy(data->response + data->response_length, buffer, length);
		data->response_length += length;
		Con_DPrintf("WWW: response_length now %zu bytes\n", data->response_length);
	}
	return length;
}

static void Web_SubmitRequestFormGeneric(const char* url, struct curl_httppost* first_form_ptr, struct curl_httppost* last_form_ptr, web_response_func_t callback, const char* requestId, void* internal_data)
{
	CURL* req = curl_easy_init();
	web_request_data_t* data = (web_request_data_t*)Q_malloc(sizeof(web_request_data_t));

	data->onCompleteCallback = callback;
	data->time_sent = curtime;
	data->internal_data = internal_data;
	data->handle = req;
	data->request_id = requestId && requestId[0] ? Q_strdup(requestId) : NULL;
	data->first_form_ptr = first_form_ptr;

	curl_easy_setopt(req, CURLOPT_URL, url);
	curl_easy_setopt(req, CURLOPT_WRITEDATA, data);
	curl_easy_setopt(req, CURLOPT_WRITEFUNCTION, Web_StandardTokenWrite);
	if (first_form_ptr) {
		curl_easy_setopt(req, CURLOPT_POST, 1L);
		curl_easy_setopt(req, CURLOPT_HTTPPOST, first_form_ptr);
	}

	curl_multi_add_handle(curl_handle, req);
	data->next = web_requests;
	web_requests = data;
}


typedef struct response_field_s {
	const char* name;
	const char** value;
} response_field_t;

static int ProcessWebResponse(web_request_data_t* req, response_field_t* fields, int field_count)
{
	char* colon, *newline;
	char* start = req->response;
	int i;
	int total_fields = 0;

	// Response should be multiple lines, <Key>:<Value>\n
	// For multi-line values, prefix end of line with $
	while ((colon = strchr(start, ':'))) {
		newline = strchr(colon, '\n');
		if (newline) {
			while (newline && newline != colon + 1 && *(newline - 1) == '$') {
				*(newline - 1) = ' ';
				newline = strchr(newline + 1, '\n');
			}
			if (newline) {
				*newline = '\0';
			}
		}

		*colon = '\0';
		for (i = 0; i < field_count; ++i) {
			if (!strcmp(start, fields[i].name)) {
				*fields[i].value = colon + 1;
			}
		}

		if (newline == NULL) {
			break;
		}

		start = newline + 1;
		while (*start && (*start == 10 || *start == 13)) {
			++start;
		}
		++total_fields;
	}

	return total_fields;
}

#ifdef SERVERONLY
static int utf8Encode(char in, char* out1, char* out2) {
	if (in <= 0x7F) {
		// <= 127 is encoded as single byte, no translation
		*out1 = in;
		return 1;
	}
	else {
		// Two byte characters... 5 bits then 6
		*out1 = 0xC0 | ((in >> 6) & 0x1F);
		*out2 = 0x80 | (in & 0x3F);
		return 2;
	}
}

static void Auth_GenerateChallengeResponse(web_request_data_t* req, qbool valid)
{
	client_t* client = (client_t*) req->internal_data;
	const char* response = NULL;
	const char* challenge = NULL;
	const char* message = NULL;
	response_field_t fields[] = {
		{ "Result", &response },
		{ "Challenge", &challenge },
		{ "Message", &message }
	};

	if (client->login_request_time != req->time_sent) {
		// Ignore result, subsequent request sent
		return;
	}

	req->internal_data = NULL;
	if (!valid) {
		SV_ClientPrintf2(client, PRINT_HIGH, "Failure contacting central server.\n");
		return;
	}
	ProcessWebResponse(req, fields, sizeof(fields) / sizeof(fields[0]));

	if (response && !strcmp(response, "Success") && challenge) {
		char buffer[128];
		strlcpy(buffer, "//challenge ", sizeof(buffer));
		strlcat(buffer, challenge, sizeof(buffer));
		strlcat(buffer, "\n", sizeof(buffer));

		strlcpy(client->login_challenge, challenge, sizeof(client->login_challenge));
		SV_ClientPrintf2(client, PRINT_HIGH, "Challenge stored...\n", message);

		ClientReliableWrite_Begin (client, svc_stufftext, 2+strlen(buffer));
		ClientReliableWrite_String (client, buffer);
	}
	else if (message) {
		SV_ClientPrintf2(client, PRINT_HIGH, "Error: %s\n", message);
	}
	else {
		// Maybe add CURLOPT_ERRORBUFFER?
		SV_ClientPrintf2(client, PRINT_HIGH, "Error: unknown error\n");
	}
}

// Initial stage of login: ask server to create challenge/response pair
// Connected client to supply the response in order to prove identity
void Central_GenerateChallenge(client_t* client, const char* username, qbool during_login)
{
	char url[512];
	struct curl_httppost* first_form_ptr = NULL;
	struct curl_httppost* last_form_ptr = NULL;
	CURLFORMcode code;

	if (!sv_www_address.string[0]) {
		SV_ClientPrintf2(client, PRINT_HIGH, "Remote logins not supported on this server\n");
		return;
	}

	Web_ConstructServerURL(url, GENERATE_CHALLENGE_PATH, sizeof(url));

	code = curl_formadd(&first_form_ptr, &last_form_ptr,
		CURLFORM_PTRNAME, "userName",
		CURLFORM_COPYCONTENTS, username,
		CURLFORM_END
	);

	if (code != CURL_FORMADD_OK) {
		SV_ClientPrintf2(client, PRINT_HIGH, "Failed to generate challenge (0: %u)\n", code);
		return;
	}

	code = curl_formadd(&first_form_ptr, &last_form_ptr,
		CURLFORM_PTRNAME, "status",
		CURLFORM_COPYCONTENTS, during_login ? "0" : "1",
		CURLFORM_END
	);

	if (code != CURL_FORMADD_OK) {
		SV_ClientPrintf2(client, PRINT_HIGH, "Failed to generate challenge (1: %u)\n", code);
		return;
	}

	client->login_request_time = curtime;
	Web_SubmitRequestFormServer(url, first_form_ptr, last_form_ptr, Auth_GenerateChallengeResponse, NULL, client);
}

// Final stage of login: verify challenge/response with central server
void Auth_ProcessLoginAttempt(web_request_data_t* req, qbool valid)
{
	client_t* client = (client_t*) req->internal_data;
	const char* response = NULL;
	const char* login = NULL;
	const char* preferred_alias = NULL;
	const char* message = NULL;
	const char* flag = NULL;
	const char* confirmation = NULL;
	response_field_t fields[] = {
		{ "Result", &response },
		{ "Alias", &preferred_alias },
		{ "Login", &login },
		{ "Message", &message },
		{ "Flag", &flag },
		{ "Confirmation", &confirmation }
	};

	req->internal_data = NULL;
	if (client->login_request_time != req->time_sent) {
		// Ignore result, subsequent request sent
		return;
	}
	if (!valid) {
		SV_LoginWebFailed(client);
		return;
	}

	ProcessWebResponse(req, fields, sizeof(fields) / sizeof(fields[0]));

	if (response && !strcmp(response, "Success")) {
		if (login) {
			char oldval[MAX_EXT_INFO_STRING];

			strlcpy(oldval, Info_Get(&client->_userinfo_ctx_, "*auth"), sizeof(oldval));
			strlcpy(client->login, login, sizeof(client->login));

			Info_SetStar(&client->_userinfo_ctx_, "*auth", login);
			ProcessUserInfoChange(client, "*auth", oldval);
		}

		if (confirmation) {
			strlcpy(client->login_confirmation, confirmation, sizeof(client->login_confirmation));
		}

		{
			char oldval[MAX_EXT_INFO_STRING];

			flag = (flag ? flag : "");
			strlcpy(oldval, Info_Get(&client->_userinfo_ctx_, "*flag"), sizeof(oldval));
			strlcpy(client->login_flag, flag, sizeof(client->login_flag));
			Info_SetStar(&client->_userinfo_ctx_, "*flag", flag);
			ProcessUserInfoChange(client, "*flag", oldval);
		}

		preferred_alias = preferred_alias ? preferred_alias : login;
		if (preferred_alias) {
			strlcpy(client->login_alias, preferred_alias, sizeof(client->login_alias));
		}
		client->logged_in_via_web = true;

		SV_LoginWebCheck(client);
	}
	else if (message) {
		SV_ClientPrintf2(client, PRINT_HIGH, "Error: %s\n", message);
		SV_LoginWebFailed(client);
	}
	else {
		// Maybe add CURLOPT_ERRORBUFFER?
		SV_ClientPrintf2(client, PRINT_HIGH, "Error: unknown error (invalid response from server)\n");
		SV_LoginWebFailed(client);
	}
}

// Final stage of login: client has supplied response to challenge, now check with central server
void Central_VerifyChallengeResponse(client_t* client, const char* challenge, const char* response)
{
	char url[512];
	struct curl_httppost* first_form_ptr = NULL;
	struct curl_httppost* last_form_ptr = NULL;
	CURLFORMcode code;

	if (!sv_www_address.string[0]) {
		SV_ClientPrintf2(client, PRINT_HIGH, "Remote logins not supported on this server\n");
		return;
	}

	code = curl_formadd(&first_form_ptr, &last_form_ptr,
		CURLFORM_PTRNAME, "challenge",
		CURLFORM_COPYCONTENTS, challenge,
		CURLFORM_END
	);

	if (code != CURL_FORMADD_OK) {
		SV_ClientPrintf2(client, PRINT_HIGH, "Failed to generate request (1: %u)\n", code);
		return;
	}

	code = curl_formadd(&first_form_ptr, &last_form_ptr,
		CURLFORM_PTRNAME, "response",
		CURLFORM_COPYCONTENTS, response,
		CURLFORM_END
	);

	if (code != CURL_FORMADD_OK) {
		SV_ClientPrintf2(client, PRINT_HIGH, "Failed to generate request (2: %u)\n", code);
		return;
	}

	Web_ConstructServerURL(url, VERIFY_RESPONSE_PATH, sizeof(url));

	client->login_request_time = curtime;
	Web_SubmitRequestFormServer(url, first_form_ptr, last_form_ptr, Auth_ProcessLoginAttempt, NULL, client);
}

static qbool CheckFileExists(const char* path)
{
	FILE* f;
	if (!(f = fopen(path, "rb"))) {
		return false;
	}
	fclose(f);
	return true;
}

void Web_PostResponse(web_request_data_t* req, qbool valid)
{
	if (valid) {
		const char* broadcast = NULL;
		const char* upload = NULL;
		const char* uploadPath = NULL;

		response_field_t fields[] = {
			{ "Broadcast", &broadcast },
			{ "UploadPath", &uploadPath },
			{ "Upload", &upload }
		};

		Con_DPrintf("Response from web server:\n");
		Con_DPrintf("%s", req->response);

		ProcessWebResponse(req, fields, sizeof(fields) / sizeof(fields[0]));

		if (broadcast) {
			// Server is making announcement
			SV_BroadcastPrintfEx(PRINT_HIGH, 0, "%s\n", broadcast);
		}
		if (upload && uploadPath) {
			if (strstr(uploadPath, "//") || FS_UnsafeFilename(upload)) {
				Con_Printf("Upload request deemed unsafe, ignoring...\n");
			}
			else {
				if (!strncmp(upload, "demos/", 6)) {
					// Ok - could be demo_dir, or full path
					char demoName[MAX_OSPATH];

					if (sv_demoDir.string[0]) {
						char url[512];
						struct curl_httppost *first_form_ptr = NULL;
						struct curl_httppost *last_form_ptr = NULL;

						snprintf(demoName, sizeof(demoName), "%s/%s/%s", fs_gamedir, sv_demoDir.string, upload + 6);
						if (!CheckFileExists(demoName) && sv_demoDirAlt.string[0]) {
							snprintf(demoName, sizeof(demoName), "%s/%s/%s", fs_gamedir, sv_demoDirAlt.string, upload + 6);
						}

						if (CheckFileExists(demoName)) {
							Web_ConstructServerURL(url, uploadPath, sizeof(url));

							curl_formadd(&first_form_ptr, &last_form_ptr,
								CURLFORM_PTRNAME, "file",
								CURLFORM_FILE, demoName,
								CURLFORM_END
							);

							curl_formadd(&first_form_ptr, &last_form_ptr,
								CURLFORM_COPYNAME, "localPath",
								CURLFORM_COPYCONTENTS, upload,
								CURLFORM_END
							);

							Web_SubmitRequestFormServer(url, first_form_ptr, last_form_ptr, Web_PostResponse, "upload", NULL);
							Con_Printf("Uploading %s...\n", demoName);
						}
						else {
							Con_Printf("Couldn't find file %s, ignoring...\n", demoName);
						}
					}
				}
				else {
					Con_Printf("Upload request folder not authorised, ignoring...\n");
				}
			}
		}
	}
	else {
		Con_Printf("Failure contacting central server.\n");
	}

	if (req->internal_data) {
		Q_free(req->internal_data);
	}
}

static void Web_SubmitRequestFormServer(const char* url, struct curl_httppost *first_form_ptr, struct curl_httppost *last_form_ptr, web_response_func_t callback, const char* requestId, void* internal_data)
{
	curl_formadd(&first_form_ptr, &last_form_ptr,
		CURLFORM_PTRNAME, "authKey",
		CURLFORM_COPYCONTENTS, sv_www_authkey.string,
		CURLFORM_END
	);

	Web_SubmitRequestFormGeneric(url, first_form_ptr, last_form_ptr, callback, requestId, internal_data);
}

static void Web_ConstructServerURL(char* url, const char* path, int sizeof_url)
{
	Web_ConstructGenericURL(sv_www_address.string, url, path, sizeof_url);
}

static qbool Web_AddFormValue(struct curl_httppost **first_form_ptr, struct curl_httppost **last_form_ptr, const char *name, const char *value)
{
	char encoded_value[128];
	size_t encoded_length = 0;

	for (; *value && encoded_length < sizeof(encoded_value) - 2; ++value) {
		encoded_length += utf8Encode(*value, &encoded_value[encoded_length], &encoded_value[encoded_length + 1]);
	}
	encoded_value[encoded_length] = '\0';

	return curl_formadd(first_form_ptr, last_form_ptr,
		CURLFORM_COPYNAME, name,
		CURLFORM_COPYCONTENTS, encoded_value,
		CURLFORM_END
	) == CURL_FORMADD_OK;
}

static qbool Web_AddAuthInfo(struct curl_httppost **first_form_ptr, struct curl_httppost **last_form_ptr)
{
	int login_count = 0;
	char count[16];
	int i;

	for (i = 0; i < MAX_CLIENTS; ++i) {
		const client_t *client = &svs.clients[i];

		if (client->state <= cs_free || !client->login[0] || !client->logged_in_via_web) {
			continue;
		}
		if (!Web_AddFormValue(first_form_ptr, last_form_ptr, va("logins[%d].name", login_count), client->login)
			|| !Web_AddFormValue(first_form_ptr, last_form_ptr, va("logins[%d].token", login_count), client->login_confirmation)) {
			return false;
		}
		++login_count;
	}

	snprintf(count, sizeof(count), "%d", login_count);
	return Web_AddFormValue(first_form_ptr, last_form_ptr, "logincount", count);
}

static qbool Web_AddParametersToRequest(int first_param, struct curl_httppost **first_form_ptr, struct curl_httppost **last_form_ptr)
{
	int i;

	for (i = first_param; i < Cmd_Argc() - 1; i += 2) {
		const char *name = Cmd_Argv(i);
		const char *value = Cmd_Argv(i + 1);

		if (!strcmp(name, "*internal")) {
			if (!strcmp(value, "authinfo") && !Web_AddAuthInfo(first_form_ptr, last_form_ptr)) {
				return false;
			}
		}
		else if (!Web_AddFormValue(first_form_ptr, last_form_ptr, name, value)) {
			return false;
		}
	}
	return true;
}

static void Web_SendRequest_f(void)
{
	struct curl_httppost *first_form_ptr = NULL;
	struct curl_httppost *last_form_ptr = NULL;
	char url[512];

	if (!sv_www_address.string[0]) {
		Con_Printf("Address not set - functionality disabled\n");
		return;
	}

	if (Cmd_Argc() < 3) {
		Con_Printf("Usage: %s <url> <request-id> (<key> <value>)*\n", Cmd_Argv(0));
		return;
	}

	if (!Web_AddParametersToRequest(3, &first_form_ptr, &last_form_ptr)) {
		curl_formfree(first_form_ptr);
		Con_Printf("Request failed (adding to form)\n");
		return;
	}

	Web_ConstructServerURL(url, Cmd_Argv(1), sizeof(url));
	Web_SubmitRequestFormServer(url, first_form_ptr, last_form_ptr, Web_PostResponse, Cmd_Argv(2), NULL);
}

static void Web_PostFileRequest_f(void)
{
	struct curl_httppost* first_form_ptr = NULL;
	struct curl_httppost* last_form_ptr = NULL;
	char url[512];
	char path[MAX_OSPATH];
	char demo_path[MAX_OSPATH];
	int length;
	CURLFORMcode code = CURL_FORMADD_OK;
	const char* filename;

	if (!sv_www_address.string[0]) {
		Con_Printf("Address not set - functionality disabled\n");
		return;
	}

	if (Cmd_Argc() < 4) {
		Con_Printf("Usage: %s <url> <request-id> <file> (<key> <value>)*\n", Cmd_Argv(0));
		return;
	}

	filename = Cmd_Argv(3);
	if (filename[0] == '*' && filename[1] == '\0') {
		const char* demoname = SV_MVDDemoName();
		const char* sidecar;

		if (!sv.mvdrecording || !demoname) {
			Con_Printf("Not recording demo!\n");
			return;
		}

		sidecar = SV_MVDName2Txt(demoname);
		if (!sidecar) {
			Con_Printf("Filename invalid\n");
			return;
		}

		// The recorder appends the configured directory even if it starts with a slash.
		length = snprintf(demo_path, sizeof(demo_path), "%s/%s", sv_demoDir.string, sidecar);
		if (length < 0 || (size_t)length >= sizeof(demo_path)
			|| strstr(demo_path, "..") || FS_HasAmbiguousWindowsPath(demo_path)) {
			Con_Printf("Filename invalid\n");
			return;
		}

		filename = demo_path;
	} else if (FS_UnsafeFilename(filename) || FS_HasAmbiguousWindowsPath(filename)
		|| strstr(filename, ".cfg")
		|| !strcasecmp(COM_FileExtension(filename), "cfg")) {
		Con_Printf("Filename invalid\n");
		return;
	}

	length = snprintf(path, sizeof(path), "%s/%s", fs_gamedir, filename);
	if (length < 0 || (size_t)length >= sizeof(path)) {
		Con_Printf("Filename invalid\n");
		return;
	}

	Web_ConstructServerURL(url, Cmd_Argv(1), sizeof(url));

	if (!CheckFileExists(path)) {
		Con_Printf("Failed to open file\n");
		return;
	}

	code = curl_formadd(&first_form_ptr, &last_form_ptr,
		CURLFORM_PTRNAME, "file",
		CURLFORM_FILE, path,
		CURLFORM_END
	);

	if (code != CURL_FORMADD_OK) {
		Con_Printf("Failed to generate form (0: %u)\n", code);
		return;
	}

	if (!Web_AddParametersToRequest(4, &first_form_ptr, &last_form_ptr)) {
		curl_formfree(first_form_ptr);
		Con_Printf("Request failed (adding to form)\n");
		return;
	}

	Web_SubmitRequestFormServer(url, first_form_ptr, last_form_ptr, Web_PostResponse, Cmd_Argv(2), NULL);
}

static void Web_PeriodicCheck(qbool server_busy)
{
	if (sv_www_address.string[0] && !server_busy && curtime - last_checkin_time > max(MIN_CHECKIN_PERIOD, sv_www_checkin_period.value)) {
		char url[512];

		Web_ConstructServerURL(url, CHECKIN_PATH, sizeof(url));

		Web_SubmitRequestFormServer(url, NULL, NULL, Web_PostResponse, NULL, NULL);

		last_checkin_time = curtime;
	}
	else if (server_busy) {
		last_checkin_time = curtime;
	}
}
#else
#define Web_PeriodicCheck(...)
#endif // SERVERONLY

static void Web_ConstructGenericURL(const char* base_url, char* url, const char* path, int sizeof_url)
{
	strlcpy(url, base_url, sizeof_url);
	if (url[strlen(url) - 1] != '/') {
		strlcat(url, "/", sizeof_url);
	}
	while (*path == '/') {
		++path;
	}
	strlcat(url, path, sizeof_url);
}

void Central_ProcessResponses(void)
{
	CURLMsg* msg;
	int running_handles = 0;
	int messages_in_queue = 0;

	if (!curl_handle) {
		return;
	}

	if (!last_checkin_time) {
		last_checkin_time = curtime;
		return;
	}

	curl_multi_perform(curl_handle, &running_handles);

	while ((msg = curl_multi_info_read(curl_handle, &messages_in_queue))) {
		if (msg->msg == CURLMSG_DONE) {
			CURL* handle = msg->easy_handle;
			CURLcode result = msg->data.result;
			web_request_data_t** list_pointer = &web_requests;

			curl_multi_remove_handle(curl_handle, handle);

			while (*list_pointer) {
				web_request_data_t* this = *list_pointer;

				if (this->handle == handle) {
					// Remove from queue immediately
					*list_pointer = this->next;

					if (this->onCompleteCallback) {
						this->response[this->response_length] = '\0';
						if (result == CURLE_OK) {
							this->onCompleteCallback(this, true);
						}
						else {
							Con_DPrintf("ERROR: %s\n", curl_easy_strerror(result));
							this->onCompleteCallback(this, false);
						}
					}
					else {
						if (result != CURLE_OK) {
							Con_DPrintf("ERROR: %s\n", curl_easy_strerror(result));
						}
						else {
							Con_DPrintf("WEB OK, no callback\n");
						}
					}

					// free memory
					curl_formfree(this->first_form_ptr);
					Q_free(this->request_id);
					Q_free(this);

					break;
				}

				list_pointer = &this->next;
			}

			curl_easy_cleanup(handle);
		}
	}

	// Periodically check in when idle
	Web_PeriodicCheck(running_handles || GameStarted());
}

void Central_Shutdown(void)
{
	if (curl_handle) {
		curl_multi_cleanup(curl_handle);
		curl_handle = NULL;
#ifdef SERVERONLY
		curl_global_cleanup();
#endif
	}
}

void Central_Init(void)
{
#ifdef SERVERONLY
	Cvar_Register(&sv_www_address);
	Cvar_Register(&sv_www_authkey);
	Cvar_Register(&sv_www_checkin_period);
	if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
		return;
	}
#else
	Cvar_Register(&cl_www_address);
#endif

	curl_handle = curl_multi_init();

#ifdef SERVERONLY
	if (!curl_handle) {
		curl_global_cleanup();
		return;
	}
	Cmd_AddCommand("sv_web_get", Web_SendRequest_f);
	Cmd_AddCommand("sv_web_post", Web_SendRequest_f);
	Cmd_AddCommand("sv_web_postfile", Web_PostFileRequest_f);
#endif
}

#ifndef SERVERONLY
static void Web_ConstructClientURL(char* url, const char* path, int sizeof_url)
{
	Web_ConstructGenericURL(cl_www_address.string, url, path, sizeof_url);
}

// Web response to client asking for challenge response text
void Auth_FindChallengeResponse(web_request_data_t* req, qbool valid)
{
	const char* challengeText = req->request_id;
	const char* result = NULL;
	const char* responseText = NULL;
	const char* message = NULL;
	response_field_t fields[] = {
		{ "Result", &result },
		{ "Response", &responseText },
		{ "Message", &message }
	};

	if (strcmp(cl.auth_challenge, challengeText)) {
		// Ignore result, subsequent request sent
		return;
	}

	req->internal_data = NULL;
	ProcessWebResponse(req, fields, sizeof(fields) / sizeof(fields[0]));

	if (result && !strcmp(result, "Success") && responseText) {
		char buffer[256];

		strlcpy(buffer, "cmd login-response ", sizeof(buffer));
		strlcat(buffer, responseText, sizeof(buffer));
		strlcat(buffer, "\n", sizeof(buffer));

		Com_Printf("Responding to challenge...\n");

		Cbuf_AddTextEx(&cbuf_main, buffer);
	}
	else if (message) {
		Com_Printf("Error receiving challenge response: %s\n", message);
	}
	else {
		// Maybe add CURLOPT_ERRORBUFFER?
		Com_Printf("Error receiving challenge response: unknown error\n");
	}
}

// Called when //challenge received from server
void Central_FindChallengeResponse(const char* token, const char* challengeText)
{
	char url[512];
	struct curl_httppost* first_form_ptr = NULL;
	struct curl_httppost* last_form_ptr = NULL;
	CURLFORMcode code;
	SHA1_CTX context;
	unsigned char hash[DIGEST_SIZE];
	char hash_buffer[128] = { 0 };

	if (!cl_www_address.string[0]) {
		Com_Printf("cl_www_address not configured: please authenticate manually\n");
		return;
	}

	// FIXME: something stronger
	SHA1Init(&context);
	SHA1Update(&context, (unsigned char*)challengeText, strlen(challengeText));
	SHA1Update(&context, (unsigned char*)"^", 1);
	SHA1Update(&context, (unsigned char*)token, strlen(token));
	SHA1Final(hash, &context);

	strlcpy(hash_buffer, bin2hex(hash), sizeof(hash_buffer));

	code = curl_formadd(&first_form_ptr, &last_form_ptr,
		CURLFORM_PTRNAME, "hashalg",
		CURLFORM_COPYCONTENTS, "sha1",
		CURLFORM_END
	);
	if (code != CURL_FORMADD_OK) {
		curl_formfree(first_form_ptr);
		Con_Printf("Failed to generate form (0: %u)\n", code);
		return;
	}

	code = curl_formadd(&first_form_ptr, &last_form_ptr,
		CURLFORM_PTRNAME, "authKey",
		CURLFORM_COPYCONTENTS, hash_buffer,
		CURLFORM_END
	);
	if (code != CURL_FORMADD_OK) {
		curl_formfree(first_form_ptr);
		Con_Printf("Failed to generate form (0: %u)\n", code);
		return;
	}

	code = curl_formadd(&first_form_ptr, &last_form_ptr,
		CURLFORM_PTRNAME, "challenge",
		CURLFORM_COPYCONTENTS, challengeText,
		CURLFORM_END
	);
	if (code != CURL_FORMADD_OK) {
		curl_formfree(first_form_ptr);
		Con_Printf("Failed to generate form (0: %u)\n", code);
		return;
	}

	Web_ConstructClientURL(url, CHALLENGETEXT_RESPONSE_PATH, sizeof(url));

	Web_SubmitRequestFormGeneric(url, first_form_ptr, last_form_ptr, Auth_FindChallengeResponse, challengeText, NULL);
}
#endif
