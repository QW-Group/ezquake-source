/*
	version.c

	Build number and version strings

	Copyright (C) 1996-1997 Id Software, Inc.

	This program is free software; you can redistribute it and/or
	modify it under the terms of the GNU General Public License
	as published by the Free Software Foundation; either version 2
	of the License, or (at your option) any later version.

	This program is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

	See the GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with this program; if not, write to:

		Free Software Foundation, Inc.
		59 Temple Place - Suite 330
		Boston, MA  02111-1307, USA

	$Id: version.c,v 1.14 2007-05-28 10:47:36 johnnycz Exp $
*/

#include "common.h"
#include "version.h"

#ifndef SERVERONLY
#include <jansson.h>
#include "cl_http.h"

#define VERSION_UNKNOWN "Unknown"
#define VERSION_GITHUB_MAXLEN 32768 // ~2k @ ~2023
#define VERSION_GITHUB_TIMEOUT 64
#define VERSION_GITHUB_URL "https://api.github.com/repos/qw-group/ezquake-source/releases/latest"

static char version_latest[VERSION_MAX_LEN] = VERSION_UNKNOWN;
static unsigned int version_request; // 0 when none is on its way

static void VersionCheck_OnConfigChange(cvar_t *var, char *string, qbool *cancel);
static cvar_t allow_update_check  = {"sys_update_check",  "1", CVAR_NOTFROMSERVER, VersionCheck_OnConfigChange};
#endif
/*
=======================
CL_Version_f
======================
*/
void CL_Version_f (void)
{
	Com_Printf ("ezQuake %s\n", VersionString());
	Com_Printf ("Exe: "__DATE__" "__TIME__"\n");

#ifdef _DEBUG
	Con_Printf("debug build\n");
#endif

#ifdef __MINGW32__
	Con_Printf("Compiled with MinGW version: %i.%i\n",__MINGW32_MAJOR_VERSION, __MINGW32_MINOR_VERSION);
#endif

#ifdef __CYGWIN__
	Con_Printf("Compiled with Cygwin\n");
#endif

#ifdef __GNUC__
	Con_Printf("Compiled with GCC version: %i.%i.%i (%i)\n",__GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__, __VERSION__);

	#ifdef __OPTIMIZE__
		#ifdef __OPTIMIZE_SIZE__
			Con_Printf("GCC Optimization: Optimized for size\n");
		#else
			Con_Printf("GCC Optimization: Optimized for speed\n");
		#endif
	#endif

	#ifdef __NO_INLINE__
		Con_Printf("GCC Optimization: Functions currently not inlined into their callers\n");
	#else
		Con_Printf("GCC Optimization: Functions currently inlined into their callers\n");
	#endif
#endif

#ifdef _M_IX86
	Con_Printf("x86 code optimized for: ");

	if (_M_IX86 == 600) { Con_Printf("Pentium Pro, Pentium II and Pentium III"); }
	else if (_M_IX86 == 500) { Con_Printf("Pentium"); }
	else if (_M_IX86 == 400) { Con_Printf("486"); }
	else if (_M_IX86 == 300) { Con_Printf("386"); }
	else
	{
		Con_Printf("Unknown (%i)\n",_M_IX86);
	}

	Con_Printf("\n");
#endif

#ifdef _M_IX86_FP
	if (_M_IX86_FP == 0) { Con_Printf("SSE & SSE2 instructions disabled\n"); }
	else if (_M_IX86_FP == 1) { Con_Printf("SSE instructions enabled\n"); }
	else if (_M_IX86_FP == 2) { Con_Printf("SSE2 instructions enabled\n"); }
	else
	{
		Con_Printf("Unknown Arch specified: %i\n",_M_IX86_FP);
	}
#endif

#ifdef EZ_FREETYPE_SUPPORT
	Con_Printf("Portions of this software are copyright (c) 2018 The FreeType Project(www.freetype.org). All rights reserved.\n");
#endif
}

/*
=======================
VersionString
======================
*/
char *VersionString (void)
{
	static char str[64];

	snprintf (str, sizeof(str), "%s %s", VERSION_NUMBER, VERSION);

	return str;
}

char *VersionStringColour(void)
{
	static char str[64];

	snprintf (str, sizeof(str), "&c1e1%s&r %s", VERSION_NUMBER, VERSION);

	return str;
}

char *VersionStringFull (void)
{
	static char str[256];

	snprintf (str, sizeof(str), SERVER_NAME " %s " "(" QW_PLATFORM ")" "\n", VersionString());

	return str;
}

#ifndef SERVERONLY
static void VersionCheck_Done(void *ctx, int status, cl_http_error_t http_error, char *data, size_t len)
{
	json_error_t error;
	json_t *root, *tag_name;

	version_request = 0;

	if (!data)
	{
		Com_DPrintf("Could not fetch latest version: HTTP status %d\n", status);
		return;
	}

	root = json_loads(data, 0, &error);
	Q_free(data);
	if (!root)
	{
		Com_DPrintf("JSON decode failed: %s\n", error.text);
		return;
	}

	tag_name = json_object_get(root, "tag_name");
	if (json_is_string(tag_name))
	{
		strlcpy(version_latest, json_string_value(tag_name), VERSION_MAX_LEN);
	}
	else
	{
		Com_DPrintf("Version not found in GitHub response\n");
	}

	json_decref(root);
}

static void VersionCheck_Refresh(void)
{
	cl_http_request_t request = { 0 };

	if (version_request)
	{
		return;
	}

	request.url = VERSION_GITHUB_URL;
	request.user_agent = "Shub-Niggurath Inc"; // GitHub refuses a request without one
	request.max_bytes = VERSION_GITHUB_MAXLEN - 1;
	request.timeout = VERSION_GITHUB_TIMEOUT;
	request.done = VersionCheck_Done;
	version_request = CL_HTTP_Start(&request);
}

static void VersionCheck_OnConfigChange(cvar_t *cfg, char *string, qbool *cancel)
{
	if (strcmp(string, "0") == 0)
	{
		return;
	}

	VersionCheck_Refresh();
}

void VersionCheck_Init(void)
{
	Cvar_Register(&allow_update_check);
}
#endif

// The client update checker and the server share the same numeric version comparison.
typedef struct semantic_version_St
{
	int major;
	int minor;
	int patch;
} semantic_version_t;

// Read major.minor.patch and ignore suffixes such as "-dev".
static qbool SemanticVersionFromString(const char* value, semantic_version_t* version)
{
	int length;

	if (!value)
		return false;

	// Limit each component to nine digits so it fits in a signed 32-bit integer.
	if (sscanf(value, "%9d.%9d.%9d%n", &version->major, &version->minor, &version->patch, &length) != 3)
		return false;

	// %n records where parsing stopped. Reject a truncated patch or an extra component.
	return (size_t)length == strspn(value, "0123456789.");
}

static int Version_Compare(const semantic_version_t *a, const semantic_version_t *b)
{
	if (a->major != b->major) {
		return a->major - b->major;
	}
	if (a->minor != b->minor) {
		return a->minor - b->minor;
	}
	return a->patch - b->patch;
}

static qbool Version_MeetsMinimum(const char *value, const char *minimum, qbool inclusive)
{
	semantic_version_t current, required;
	int comparison;

	if (!SemanticVersionFromString(value, &current) ||
		!SemanticVersionFromString(minimum, &required)) {
		return false;
	}

	comparison = Version_Compare(&current, &required);
	return inclusive ? comparison >= 0 : comparison > 0;
}

// Each rule requires a client name, > or >=, and one minimum version.
static qbool Version_MatchesRule(const char *client_name, const char *version, const char *rule)
{
	size_t name_length;
	const char *end;
	qbool inclusive;

	rule += strspn(rule, " \t");
	name_length = strcspn(rule, " \t>");
	if (name_length != strlen(client_name) || strncasecmp(rule, client_name, name_length)) {
		return false;
	}

	rule += name_length;
	rule += strspn(rule, " \t");
	if (*rule != '>') {
		return false;
	}

	// Only whitespace may follow the minimum version.
	inclusive = rule[1] == '=';
	end = COM_Parse(rule + (inclusive ? 2 : 1));
	if (!end || strspn(end, " \t") != strlen(end)) {
		return false;
	}

	return Version_MeetsMinimum(version, com_token, inclusive);
}

// Match any of the rules separated by "||", e.g. "ezquake >= 3.6.7 || unezquake > 2.0.5".
qbool Version_MatchesRules(const char *client_name, const char *version, const char *rules)
{
	const char *separator;

	// Give COM_Parse one rule at a time without modifying the cvar.
	while ((separator = strstr(rules, "||"))) {
		char rule[MAX_COM_TOKEN];
		size_t length = separator - rules;

		if (length >= sizeof(rule)) {
			return false;
		}

		memcpy(rule, rules, length);
		rule[length] = '\0';

		if (Version_MatchesRule(client_name, version, rule)) {
			return true;
		}

		rules = separator + 2;
	}

	// The last rule is already null-terminated, so we can check it directly.
	return Version_MatchesRule(client_name, version, rules);
}

#ifndef SERVERONLY
// Assumes any failures = already on latest version to avoid erroneous showing of update message
static qbool VersionCheck_IsOutdated(const char recent_version[VERSION_MAX_LEN])
{
	semantic_version_t v1, v2;

	if (strcmp(recent_version, VERSION_UNKNOWN) == 0)
		return false;
	
	if (!SemanticVersionFromString(VERSION_NUMBER, &v1))
	{
		Com_DPrintf("Could not parse own version: %s", VERSION_NUMBER);
		return false;
	}

	if (!SemanticVersionFromString(recent_version, &v2))
	{
		Com_DPrintf("Could not parse recent version: %s", recent_version);
		return false;
	}

	return Version_Compare(&v1, &v2) < 0;
}

qbool VersionCheck_GetLatest(char dest[VERSION_MAX_LEN])
{
	strlcpy(dest, version_latest, VERSION_MAX_LEN);

	return VersionCheck_IsOutdated(dest);
}
#endif
