/*
Copyright (C) 2011 ezQuake team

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
#include "utils.h"
#include "keys.h"
#include "sbar.h"
#include "sb_list.h"
#include "sb_serverinfo.h"
#include "settings.h"
#include "settings_page.h"
#include "Ctrl.h"
#include "Ctrl_EditBox.h"
#include "menu.h"
#include "gl_model.h"
#include "menu_browser_common.h"
#include "menu_browser_servers.h"
#include "qsound.h"
#include <inttypes.h>

#define SB_SORT_INTERVAL 0.1
#define SB_COMPLETE_LABEL_TIME 3.0
#define SB_ADDRESS_COLUMNS 22 // IPv4:port and one space before the next column
#define SB_PING_COLUMNS 5
#define SB_GAMEDIR_COLUMNS 8
#define SB_MAP_COLUMNS 8
#define SB_PLAYERS_COLUMNS 7
#define SB_FRAGLIMIT_COLUMNS 4
#define SB_TIMELIMIT_COLUMNS 3

#ifdef __APPLE__
#define SB_SERVER_EDIT_HINT SB_HELP_KEY("Ctrl+N") " Add  " SB_HELP_KEY("Ctrl+D") " Remove"
#define SB_SERVER_EDIT_KEYS "Ctrl+N/D"
#else
#define SB_SERVER_EDIT_HINT SB_HELP_KEY("Ins") " Add  " SB_HELP_KEY("Del") " Remove"
#define SB_SERVER_EDIT_KEYS "Ins/Del"
#endif

static qbool browser_available;
static const sb_browser_view_t *(*take_view)(void);
static const sb_browser_view_t *browser_view;
static size_t first_server;
static size_t server_cursor;
static netadr_t server_selection;
static netadr_t drawn_server;
static char server_search[65];
static qbool server_search_active;
static uint64_t server_options_revision;
static sb_info_filter_t *server_info_filter;

extern cvar_t cl_proxyaddr;

static void Servers_OptionsChanged(cvar_t *var, char *value, qbool *cancel)
{
	++server_options_revision;
}

static void Servers_InfoFilterChanged(cvar_t *var, char *value, qbool *cancel)
{
	SB_InfoFilterFree(server_info_filter);
	server_info_filter = SB_InfoFilterCompile(value);
	Servers_OptionsChanged(var, value, cancel);
}

static cvar_t sb_info_filter = { "sb_info_filter", "", 0, Servers_InfoFilterChanged };
static cvar_t sb_liveupdate = { "sb_liveupdate", "2" };
static cvar_t sb_autohide = { "sb_autohide", "1" };
static cvar_t sb_hideempty = { "sb_hideempty", "1", 0, Servers_OptionsChanged };
static cvar_t sb_hidenotempty = { "sb_hidenotempty", "0", 0, Servers_OptionsChanged };
static cvar_t sb_hidefull = { "sb_hidefull", "0", 0, Servers_OptionsChanged };
static cvar_t sb_hidedead = { "sb_hidedead", "1", 0, Servers_OptionsChanged };
static cvar_t sb_hidehighping = { "sb_hidehighping", "0", 0, Servers_OptionsChanged };
static cvar_t sb_pinglimit = { "sb_pinglimit", "80", 0, Servers_OptionsChanged };
static cvar_t sb_showproxies = { "sb_showproxies", "0", 0, Servers_OptionsChanged };
static cvar_t sb_sortservers = { "sb_sortservers", "32", 0, Servers_OptionsChanged };
static cvar_t sb_sortplayers = { "sb_sortplayers", "92" };
static cvar_t sb_status = { "sb_status", "1" };
cvar_t sb_showhelp = { "sb_showhelp", "1" };
static cvar_t sb_showaddress = { "sb_showaddress", "0" };
static cvar_t sb_showping = { "sb_showping", "1" };
static cvar_t sb_showmap = { "sb_showmap", "1" };
static cvar_t sb_showplayers = { "sb_showplayers", "1" };
static cvar_t sb_showgamedir = { "sb_showgamedir", "0" };
static cvar_t sb_showfraglimit = { "sb_showfraglimit", "0" };
static cvar_t sb_showtimelimit = { "sb_showtimelimit", "0" };

enum {
	SB_COL_NAME, SB_COL_ADDRESS, SB_COL_PING, SB_COL_GAMEDIR, SB_COL_MAP, SB_COL_PLAYERS,
	SB_COL_FRAGLIMIT, SB_COL_TIMELIMIT, SB_COL_COUNT
};

static const struct {
	const char *label;
	cvar_t *show;
	char key;
	int width;
} server_columns[SB_COL_COUNT] = {
	{ "Name", NULL, '1', 0 },
	{ "Address", &sb_showaddress, '2', SB_ADDRESS_COLUMNS },
	{ "Ping", &sb_showping, '3', SB_PING_COLUMNS },
	{ "Gamedir", &sb_showgamedir, '4', SB_GAMEDIR_COLUMNS },
	{ "Map", &sb_showmap, '5', SB_MAP_COLUMNS },
	{ "Players", &sb_showplayers, '6', SB_PLAYERS_COLUMNS },
	{ "FL", &sb_showfraglimit, '7', SB_FRAGLIMIT_COLUMNS },
	{ "TL", &sb_showtimelimit, '8', SB_TIMELIMIT_COLUMNS },
};

typedef struct {
	netadr_t address;
	int userid;
} sb_player_target_t;

typedef struct {
	size_t server, player;
	int userid;
	uint32_t ping;
} sb_player_index_t;

static struct {
	sb_player_index_t *rows;
	size_t capacity, count, cursor, first;
	uint64_t rows_revision, status_revision, ping_revision;
	sb_player_target_t selection;
	char sort[32], search[65];
	double next_sort;
} player_order;
static sb_player_target_t drawn_player;

static struct {
	int width[SB_COL_COUNT], x[SB_COL_COUNT], y, hovered;
} server_header = { .hovered = -1 };

typedef union {
	netadr_t address;
	sb_player_target_t player;
} drawn_browser_row_t;

static struct {
	drawn_browser_row_t items[SB_MENU_HEIGHT / 8];
	size_t count;
	int width, top, page;
} drawn_rows;

typedef enum {
	SB_CLICK_NONE, SB_CLICK_SERVER, SB_CLICK_PLAYER, SB_CLICK_COLUMN,
	SB_CLICK_CARD_TAB, SB_CLICK_CARD_SOURCE, SB_CLICK_CARD_SORT, SB_CLICK_CARD_PROXY
} sb_click_kind_t;

typedef enum { SB_CARD_PLAYERS, SB_CARD_INFO, SB_CARD_SOURCES, SB_CARD_PROXIES, SB_CARD_TAB_COUNT } sb_card_tab_t;
typedef enum {
	SB_CARD_SORT_NONE, SB_CARD_SORT_FRAGS_DESC, SB_CARD_SORT_FRAGS_ASC, SB_CARD_SORT_TEAM_DESC, SB_CARD_SORT_TEAM_ASC
} sb_card_player_sort_t;
typedef struct {
	const sb_card_score_t *example;
	int64_t frags;
} sb_card_team_t;

typedef struct {
	const sb_card_score_t *score;
	const sb_card_team_t *team;
} sb_card_player_row_t;

#define SB_CARD_MAX_SOURCE_ROWS 11
#define SB_CARD_FRAG_COLUMN 7
#define SB_CARD_SORT_WIDTH 5
#define SB_CARD_MAX_SCORE_TEAMS 4
// Gap, table heading and one row below an open card.
#define SB_CARD_MIN_TABLE_SPACE (4 + 8 + 8)

static struct {
	sb_click_kind_t kind;
	drawn_browser_row_t row;
	int left, right, y, column;
	uint64_t card_id;
	sb_source_id_t source_id;
	uint64_t route_id;
	size_t hop;
} browser_click;

// Menu state is owned by the main thread.
typedef struct {
	size_t index;
	uint32_t ping;
	sb_reply_t reply;
} server_order_row_t;

static struct {
	server_order_row_t *rows;
	size_t capacity, count;
	uint64_t rows_revision, ping_revision, status_revision, options_revision;
	qbool routes_enabled;
	double next_sort;
	char sort[32];
} server_order;

static struct {
	qbool open, unbound, stale;
	int page;
	uint64_t id, request, request_rows_revision;
	uint64_t add_ping;
	int add_rtt;
	double last_request;
	netadr_t address;
	sb_udp_card_result_t result;
	sb_card_player_row_t *player_rows;
	sb_card_team_t *teams;
	size_t team_count;
	int frag_width;
	qbool named_teams;
	sb_card_tab_t tab;
	sb_card_player_sort_t player_sort, sorted_by;
	size_t first;
	sb_source_id_t source;
	uint64_t route_id;
	size_t hop;
	qbool source_error;
} server_card;
#define SB_ICMP_SAMPLES 32

static struct {
	qbool active;
	uint64_t request;
	double next_probe;
	sb_reply_t reply;
	size_t written;
	int rtt[SB_ICMP_SAMPLES];
} card_icmp;

static struct {
	uint64_t id;
	netadr_t address;
	sb_card_tab_t tab;
	int left, right, top, bottom, tabs_y, rows_y;
	int tab_left[SB_CARD_TAB_COUNT], tab_right[SB_CARD_TAB_COUNT];
	int players_header_y, frag_width;
	qbool team_column;
	size_t visible, count, source_count;
	sb_source_id_t sources[SB_CARD_MAX_SOURCE_ROWS], selected_source;
	uint64_t route_id;
	size_t first_hop, hop_count;
} drawn_card;

static struct {
	qbool open, add, failed;
	netadr_t address;
	CEditBox input;
	size_t cursor, first, count;
	sb_source_id_t drawn_source;
} address_edit;

static settings_page browser_options;
static const char *proxy_visibility[] = { "Hide", "Show", "Only proxies" };
static setting browser_options_arr[] = {
	ADDSET_SEPARATOR("Server Filters"),
	ADDSET_BOOL("Hide Empty", sb_hideempty),
	ADDSET_BOOL("Hide Full", sb_hidefull),
	ADDSET_BOOL("Hide Not Empty", sb_hidenotempty),
	ADDSET_BOOL("Hide Dead", sb_hidedead),
	ADDSET_BOOL("Hide High Ping", sb_hidehighping),
	ADDSET_NUMBER("Ping Limit", sb_pinglimit, 0, 1000, 5),
	ADDSET_NAMED("Show Proxies", sb_showproxies, proxy_visibility),

	ADDSET_SEPARATOR("Display Columns"),
	ADDSET_BOOL("Show Ping", sb_showping),
	ADDSET_BOOL("Show Map", sb_showmap),
	ADDSET_BOOL("Show Gamedir", sb_showgamedir),
	ADDSET_BOOL("Show Players", sb_showplayers),
	ADDSET_BOOL("Show Timelimit", sb_showtimelimit),
	ADDSET_BOOL("Show Fraglimit", sb_showfraglimit),
	ADDSET_BOOL("Show Server Address", sb_showaddress),

	ADDSET_SEPARATOR("Display"),
	ADDSET_BOOL("Server Status", sb_status),
	ADDSET_BOOL("Show help", sb_showhelp),

	ADDSET_SEPARATOR("Network Filters"),
	ADDSET_NUMBER("Ping Timeout", sb_pingtimeout, 50, 1000, 50),
	ADDSET_NUMBER("Pings Per Server", sb_pings, 1, 5, 1),
	ADDSET_NUMBER("Pings Per Second", sb_pingspersec, 10, 300, 10),
	ADDSET_NUMBER("Master Timeout", sb_mastertimeout, 50, 1000, 50),
	ADDSET_NUMBER("Master Retries", sb_masterretries, 1, 5, 1),
	ADDSET_NUMBER("Info Timeout", sb_infotimeout, 50, 1000, 50),
	ADDSET_NUMBER("Info Retries", sb_inforetries, 0, 4, 1),
	ADDSET_NUMBER("Infos Per Second", sb_infospersec, 10, 1000, 10),
	ADDSET_BOOL("Find best routes", sb_findroutes),
};

static qbool Servers_PassesStandardFilters(const sb_browser_row_t *row)
{
	const sb_server_info_t *info = &row->info;
	qbool occupied = info->players > 0 || info->spectators > 0;
	qbool proxy = info->proxy || info->qizmo;

	if ((sb_showproxies.integer == 0 && proxy) || (sb_showproxies.integer == 2 && !proxy))
		return false;
	if (sb_hidedead.integer && row->reply != SB_REPLIED && !row->status_replied)
		return false;
	if (!proxy && (occupied ? sb_hidenotempty.integer : sb_hideempty.integer))
		return false;
	if (sb_hidefull.integer && info->maxclients >= 0 && info->players >= info->maxclients)
		return false;
	if (sb_hidehighping.integer && row->reply == SB_REPLIED && row->rtt > sb_pinglimit.integer)
		return false;
	return !server_search[0] || strstri(info->hostname, server_search) != NULL;
}

static qbool Servers_IsVisible(const sb_browser_row_t *row)
{
	return Servers_PassesStandardFilters(row) && SB_InfoFilterPasses(server_info_filter, row->serverinfo);
}

static int Servers_CompareAddress(const void *address, const void *row)
{
	return SB_CompareAddresses(address, &((const sb_browser_row_t *)row)->address);
}

static const sb_browser_row_t *Browser_FindServer(const sb_browser_view_t *view, const netadr_t *address)
{
	if (!view || !view->count || address->type == NA_INVALID)
		return NULL;
	return bsearch(address, view->rows, view->count, sizeof(*view->rows), Servers_CompareAddress);
}

static const sb_browser_row_t *Servers_FindVisibleServer(const netadr_t *address)
{
	const sb_browser_row_t *row = Browser_FindServer(browser_view, address);

	return row && Servers_IsVisible(row) ? row : NULL;
}

static qbool Browser_CardTargetAvailable(void)
{
	if (server_card.unbound)
		return SB_BackendSourceContains(SB_UNBOUND_SOURCE_ID, &server_card.address);
	// Filters control navigation, but an open card follows its address until it leaves the list.
	return Browser_FindServer(browser_view, &server_card.address) != NULL;
}

static void Browser_TakeView(void)
{
	browser_view = take_view();
	if (server_card.open && !Browser_CardTargetAvailable())
		Menu_BrowserServers_CloseCard();
}

typedef enum { SB_EMPTY, SB_FULL, SB_OCCUPIED } sb_occupancy_t;

static sb_occupancy_t Servers_Occupancy(const sb_server_info_t *info)
{
	if (info->players <= 0)
		return SB_EMPTY;
	return info->maxclients >= 0 && info->players >= info->maxclients ? SB_FULL : SB_OCCUPIED;
}

static int Browser_CompareServersBy(char key, const sb_server_info_t *a, const sb_server_info_t *b,
                                    int address_order, int ping_order)
{
	switch (key) {
		case '1': return strcasecmp(a->hostname, b->hostname);
		case '2': return address_order;
		case '3': return ping_order;
		case '4': return Q_strcmp2(a->gamedir, b->gamedir);
		case '5': return Q_strcmp2(a->map, b->map);
		case '6': return a->players - b->players;
		case '7': return min(a->fraglimit, 999) - min(b->fraglimit, 999);
		case '8': return min(a->timelimit, 99) - min(b->timelimit, 99);
		default: return 0;
	}
}

static int Servers_Compare(const void *left, const void *right)
{
	const server_order_row_t *a = left;
	const server_order_row_t *b = right;
	const sb_server_info_t *a_info = &browser_view->rows[a->index].info;
	const sb_server_info_t *b_info = &browser_view->rows[b->index].info;
	const char *key;
	qbool descending = false;
	int address_order = (a->index > b->index) - (a->index < b->index);
	int ping_order = (a->ping > b->ping) - (a->ping < b->ping);

	if ((a->ping == SB_ROUTE_RTT_UNKNOWN) != (b->ping == SB_ROUTE_RTT_UNKNOWN))
		return a->ping == SB_ROUTE_RTT_UNKNOWN ? 1 : -1;
	if (!server_order.sort[0]) {
		sb_occupancy_t a_occupancy = Servers_Occupancy(a_info);
		sb_occupancy_t b_occupancy = Servers_Occupancy(b_info);

		if (a_occupancy != b_occupancy)
			return (int)b_occupancy - (int)a_occupancy;
		if (a_occupancy == SB_FULL && a_info->players != b_info->players)
			return b_info->players - a_info->players;
		return ping_order ? ping_order : address_order;
	}
	for (key = server_order.sort; *key; ++key) {
		int result;

		if (*key == '-') {
			descending = true;
			continue;
		}
		result = Browser_CompareServersBy(*key, a_info, b_info, address_order, ping_order);
		if (result)
			return descending ? -result : result;
		descending = false;
	}
	return address_order;
}

static void Servers_UpdateOrder(void)
{
	qbool routes_enabled = SB_BackendRoutesEnabled();
	qbool order_changed = server_order.rows_revision != browser_view->rows_revision ||
	                      server_order.routes_enabled != routes_enabled ||
	                      server_order.options_revision != server_options_revision;
	size_t count = browser_view->count, i;
	double now;

	if (!order_changed && server_order.ping_revision == browser_view->ping_revision &&
	    server_order.status_revision == browser_view->status_revision)
		return;
	now = Sys_DoubleTime();
	if (!order_changed && browser_view->status == SB_POLLING && now < server_order.next_sort)
		return;

	if (count > server_order.capacity) {
		Q_free(server_order.rows);
		server_order.rows = Q_malloc(count * sizeof(*server_order.rows));
		server_order.capacity = count;
	}
	// Publish the order and the displayed RTT together. Indices refer to the address-ordered view.
	server_order.count = 0;
	for (i = 0; i < count; ++i) {
		const sb_browser_row_t *row = &browser_view->rows[i];
		uint32_t ping;

		if (!Servers_IsVisible(row))
			continue;
		ping = SB_BackendRoutePing(i);
		if (ping == SB_ROUTE_RTT_UNKNOWN && row->reply == SB_REPLIED)
			ping = (uint32_t)row->rtt;
		server_order.rows[server_order.count++] = (server_order_row_t){ i, ping, row->reply };
	}
	strlcpy(server_order.sort, sb_sortservers.string, sizeof(server_order.sort));
	if (server_order.count > 1)
		qsort(server_order.rows, server_order.count, sizeof(*server_order.rows), Servers_Compare);
	server_order.rows_revision = browser_view->rows_revision;
	server_order.ping_revision = browser_view->ping_revision;
	server_order.status_revision = browser_view->status_revision;
	server_order.options_revision = server_options_revision;
	server_order.routes_enabled = routes_enabled;
	server_order.next_sort = now + SB_SORT_INTERVAL;
}

static void Servers_UpdateCursor(void)
{
	const sb_browser_row_t *selected;
	size_t i, index;

	if (server_selection.type != NA_INVALID && server_cursor < server_order.count &&
	    !SB_CompareAddresses(&server_selection, &browser_view->rows[server_order.rows[server_cursor].index].address))
		return;

	selected = Servers_FindVisibleServer(&server_selection);
	if (selected) {
		index = selected - browser_view->rows;
		for (i = 0; i < server_order.count; ++i) {
			if (server_order.rows[i].index == index) {
				server_cursor = i;
				return;
			}
		}
	}
	if (!server_card.open)
		server_selection.type = NA_INVALID;
	server_cursor = 0;
}

static qbool Servers_CursorVisible(void)
{
	const sb_browser_row_t *row = &browser_view->rows[server_order.rows[server_cursor].index];

	return !server_card.open || !SB_CompareAddresses(&server_card.address, &row->address);
}

static qbool Browser_CardIsProxy(void)
{
	const sb_browser_row_t *row = Browser_FindServer(browser_view, &server_card.address);

	return server_card.result.info.proxy || (row && row->info.proxy);
}

static void Browser_StartCardStatus(void)
{
	server_card.request_rows_revision = browser_view ? browser_view->rows_revision : 0;
	server_card.request = SB_UDPRequestSingle(SB_UDP_CARD, &server_card.address, false, SB_BackendInfoTimeout());
	server_card.last_request = cls.realtime;
}

static void Browser_ClearCardPlayers(void)
{
	Q_free(server_card.player_rows);
	Q_free(server_card.teams);
	server_card.team_count = 0;
	server_card.named_teams = false;
	server_card.sorted_by = SB_CARD_SORT_NONE;
}

static void Browser_TakeCardStatus(void)
{
	sb_udp_card_result_t result;

	if (!server_card.request)
		return;
	if (browser_view && server_card.request_rows_revision != browser_view->rows_revision) {
		Browser_StartCardStatus();
		return;
	}
	if (!SB_UDPReadSingle(SB_UDP_CARD, server_card.request, &result))
		return;
	server_card.request = 0;
	SB_BackendAcceptCardStatus(&server_card.address, server_card.request_rows_revision, &result);
	if (!server_card.stale && server_card.result.reply == SB_REPLIED &&
	    SB_RetainStatus(result.reply, result.completed_at, server_card.result.completed_at)) {
		server_card.stale = true;
		SB_UDPFreeSingleResult(&result);
		return;
	}
	server_card.stale = false;
	Browser_ClearCardPlayers();
	SB_UDPFreeSingleResult(&server_card.result);
	server_card.result = result;
}

static void Browser_StopCardIcmp(void)
{
	if (card_icmp.request)
		SB_UDPCancelSingle(SB_UDP_ICMP);
	memset(&card_icmp, 0, sizeof(card_icmp));
}

static void Browser_OpenCard(int page, netadr_t address)
{
	Browser_StopCardIcmp();
	SB_BackendCancelAddedPing(server_card.add_ping);
	server_card.add_ping = 0;
	server_card.add_rtt = -1;
	Browser_ClearCardPlayers();
	SB_UDPFreeSingleResult(&server_card.result);
	if (!server_card.open)
		server_card.player_sort = SB_CARD_SORT_NONE;
	server_card.open = true;
	server_card.stale = false;
	server_card.unbound = false;
	server_card.page = page;
	server_card.address = address;
	server_card.first = 0;
	server_card.route_id = 0;
	server_card.source = 0;
	server_card.source_error = false;
	drawn_card.address.type = NA_INVALID;
	++server_card.id;
	Browser_StartCardStatus();
	server_card.result = (sb_udp_card_result_t){ .reply = server_card.request ? SB_WAITING : SB_UNAVAILABLE };
}

static void Servers_OpenCard(netadr_t address)
{
	server_selection = address;
	Browser_OpenCard(SBPG_SERVERS, address);
}

static void Servers_OpenVisibleCard(netadr_t address)
{
	if (Servers_FindVisibleServer(&address))
		Servers_OpenCard(address);
}

qbool Menu_BrowserServers_CloseCard(void)
{
	if (!server_card.open)
		return false;

	server_card.open = false;
	server_card.stale = false;
	drawn_server.type = NA_INVALID;
	SB_BackendCancelAddedPing(server_card.add_ping);
	server_card.add_ping = 0;
	Browser_StopCardIcmp();
	Menu_BrowserServers_CloseAddressEdit();
	if (server_card.request)
		SB_UDPCancelSingle(SB_UDP_CARD);
	server_card.request = 0;
	Browser_ClearCardPlayers();
	SB_UDPFreeSingleResult(&server_card.result);
	return true;
}

static const char *Servers_ProxyToken(const char *chain, const char *address)
{
	size_t length = strlen(address);
	const char *token = chain;

	while (token) {
		const char *end = strchr(token, '@');

		if ((end ? (size_t)(end - token) : strlen(token)) == length && !strncmp(token, address, length))
			return token;
		token = end ? end + 1 : NULL;
	}
	return NULL;
}

static void Servers_ToggleProxy(const netadr_t *address)
{
	const char *chain = cl_proxyaddr.string;
	const char *endpoint = NET_AdrToString(*address);
	const char *token = Servers_ProxyToken(chain, endpoint);
	size_t size = strlen(chain) + strlen(endpoint) + 2;
	char *next = Q_malloc(size);

	if (token) {
		const char *tail = token + strlen(endpoint);

		if (*tail)
			++tail;
		else if (token != chain)
			--token;
		memcpy(next, chain, token - chain);
		strlcpy(next + (token - chain), tail, size - (token - chain));
	} else {
		snprintf(next, size, "%s%s%s", chain, *chain ? "@" : "", endpoint);
	}
	Cvar_Set(&cl_proxyaddr, next);
	Q_free(next);
}

qbool Menu_BrowserServers_CloseAddressEdit(void)
{
	if (!address_edit.open)
		return false;
	address_edit.open = false;
	return true;
}

static qbool Browser_AddressEditSource(const sb_browser_source_t *source)
{
	return source->editable && SB_BackendSourceContains(source->id, &address_edit.address);
}

static qbool Browser_DrawAddressEdit(int x, int y, int w, int h)
{
	int columns = max(1, w / 8 - 2);
	int row_y = y + 56, bottom;
	size_t i, ordinal = 0, visible;
	const char *address;
	const char *hint = address_edit.add ? SB_HELP_KEY("Enter") " Add  " SB_HELP_KEY("Esc") " Cancel"
	                                    : SB_HELP_KEY("Enter") " Save  " SB_HELP_KEY("Esc") " Cancel";

	if (!address_edit.open)
		return false;
	bottom = Browser_DrawHelp(x, y + h, w, &hint, 1);
	x += 8;
	UI_Print(x, y + 8, address_edit.add ? "Add server" : "Remove server from file source", true);
	if (address_edit.add) {
		UI_Print(x, y + 24, "Address", true);
		address_edit.input.width = max(1, columns - 9);
		CEditBox_Draw(&address_edit.input, x + 72, y + 24, true);
		if (address_edit.failed)
			UI_Print(x, y + 48, "Could not add server", true);
		return true;
	}
	address = NET_AdrToString(address_edit.address);
	UI_Print(x, y + 24, va("%.*s", columns, address), false);
	if (strlen(address) > (size_t)columns)
		UI_Print(x, y + 32, va("%.*s", columns, address + columns), false);
	address_edit.drawn_source = 0;
	address_edit.count = 0;
	for (i = 0; browser_view && i < browser_view->source_count; ++i)
		address_edit.count += Browser_AddressEditSource(&browser_view->sources[i]);
	if (!address_edit.count) {
		UI_Print(x, row_y, "No editable source contains this server", false);
		return true;
	}
	if (address_edit.failed) {
		bottom -= 8;
		UI_Print(x, bottom, "Could not save server list", true);
	}
	visible = max(1, (bottom - row_y) / 8);
	address_edit.cursor = min(address_edit.cursor, address_edit.count - 1);
	address_edit.first = min(address_edit.first, address_edit.cursor);
	if (address_edit.cursor - address_edit.first >= visible)
		address_edit.first = address_edit.cursor - visible + 1;
	for (i = 0; i < browser_view->source_count && ordinal < address_edit.first + visible; ++i) {
		const sb_browser_source_t *source = &browser_view->sources[i];
		qbool selected;

		if (!Browser_AddressEditSource(source))
			continue;
		selected = ordinal == address_edit.cursor;
		if (ordinal++ < address_edit.first)
			continue;
		if (selected)
			address_edit.drawn_source = source->id;
		UI_Print(x, row_y, va("%c %.*s", selected ? '>' : ' ', max(0, columns - 2), source->name), selected);
		row_y += 8;
	}
	return true;
}

static qbool Browser_AddressEditKey(int key, wchar unichar, int page)
{
	if (!address_edit.open) {
		qbool add = key == K_INS || (keydown[K_CTRL] && key == 'n');
		qbool remove = key == K_DEL || (keydown[K_CTRL] && key == 'd');
		netadr_t address = drawn_server;

		if ((!add && !remove) || page != SBPG_SERVERS || server_card.open || drawn_card.address.type != NA_INVALID)
			return false;
		Browser_TakeView();
		if (remove && !Servers_FindVisibleServer(&address))
			return true;
		memset(&address_edit, 0, sizeof(address_edit));
		address_edit.open = true;
		address_edit.add = add;
		address_edit.address = address;
		CEditBox_Init(&address_edit.input, 1, MAX_EDITTEXT);
		Menu_BrowserServers_CancelClick();
		return true;
	}
	if (address_edit.add) {
		if (key == K_ENTER) {
			address_edit.failed = !SB_BackendAddServer(address_edit.input.text);
			if (!address_edit.failed)
				Menu_BrowserServers_CloseAddressEdit();
		} else {
			CEditBox_Key(&address_edit.input, key, unichar ? unichar : key);
		}
		return true;
	}
	if (key == K_ENTER && address_edit.drawn_source) {
		size_t i;

		Browser_TakeView();
		if (!address_edit.open)
			return true;
		if (!Servers_FindVisibleServer(&address_edit.address)) {
			Menu_BrowserServers_CloseAddressEdit();
			return true;
		}
		for (i = 0; browser_view && i < browser_view->source_count; ++i) {
			const sb_browser_source_t *source = &browser_view->sources[i];

			if (source->id != address_edit.drawn_source || !Browser_AddressEditSource(source))
				continue;
			if (SB_BackendEditSourceById(source->id, &address_edit.address, false))
				Menu_BrowserServers_ResetInput();
			else
				address_edit.failed = true;
			return true;
		}
	} else if (Browser_MoveCursor(key, address_edit.count, &address_edit.cursor, false)) {
		address_edit.drawn_source = 0;
	}
	return true;
}

static qbool Browser_CardMatchesDraw(void)
{
	return server_card.open && drawn_card.address.type != NA_INVALID && server_card.id == drawn_card.id &&
	       server_card.tab == drawn_card.tab && !SB_CompareAddresses(&server_card.address, &drawn_card.address);
}

static qbool Browser_CardTabContains(int tab, double x, double y)
{
	return y >= drawn_card.tabs_y && y < drawn_card.tabs_y + LETTERHEIGHT &&
	       x >= drawn_card.tab_left[tab] && x < drawn_card.tab_right[tab];
}

static int Browser_CardTeamColumn(void)
{
	return SB_CARD_FRAG_COLUMN + drawn_card.frag_width + 1;
}

static int Browser_CardSortAt(double x, double y)
{
	double column = (x - drawn_card.left - LETTERWIDTH) / LETTERWIDTH;
	int team_column = Browser_CardTeamColumn();

	if (drawn_card.players_header_y < 0 || y < drawn_card.players_header_y ||
	    y >= drawn_card.players_header_y + LETTERHEIGHT)
		return -1;
	if (column >= SB_CARD_FRAG_COLUMN && column < team_column)
		return SB_CARD_FRAG_COLUMN;
	if (drawn_card.team_column && column >= team_column && column < team_column + SB_CARD_SORT_WIDTH)
		return team_column;
	return -1;
}

static void Browser_CardSelectTab(sb_card_tab_t tab)
{
	if (server_card.tab == tab)
		return;
	server_card.tab = tab;
	server_card.route_id = 0;
	server_card.first = 0;
	server_card.source_error = false;
	drawn_card.address.type = NA_INVALID;
	drawn_rows.page = -1;
	browser_click.kind = SB_CLICK_NONE;
}

static size_t Browser_CardSourceIndex(void)
{
	size_t i;

	for (i = 0; browser_view && i < browser_view->source_count; ++i) {
		if (browser_view->sources[i].id == server_card.source)
			return i;
	}
	return 0;
}

static void Browser_DrawCardSources(int x, int y, int columns, size_t cursor)
{
	size_t i;
	const char *error = server_card.source_error ? "Could not save server list" : NULL;

	if (error)
		UI_Print(x, y - 8, error, true);
	drawn_card.count = browser_view->source_count;
	if (!drawn_card.count) {
		if (!error)
			UI_Print(x, y, "No sources", false);
		return;
	}
	server_card.source = browser_view->sources[cursor].id;
	server_card.first = min(server_card.first, cursor);
	if (cursor - server_card.first >= drawn_card.visible)
		server_card.first = cursor - drawn_card.visible + 1;
	for (i = server_card.first; i < drawn_card.count && drawn_card.source_count < drawn_card.visible; ++i) {
		const sb_browser_source_t *source = &browser_view->sources[i];
		qbool present = SB_BackendSourceContains(source->id, &server_card.address);
		qbool selected = source->id == server_card.source;
		int row_y = y + Browser_RowOffset(drawn_card.source_count);

		drawn_card.sources[drawn_card.source_count++] = source->id;
		if (selected) {
			drawn_card.selected_source = source->id;
		}
		Browser_TableRow(x, row_y, columns * 8, i, selected, 3);
		UI_Print(x, row_y, va("[%c] %.*s%s", present ? 'x' : ' ', max(0, columns - 9), source->name,
		                      source->editable ? "" : " (ro)"), false);
	}
}

static qbool Browser_SameTeam(const sb_card_score_t *a, const sb_card_score_t *b, qbool names)
{
	if (names)
		return !strcmp(a->team, b->team);
	return Sbar_ColorForMap(a->top) == Sbar_ColorForMap(b->top) &&
	       Sbar_ColorForMap(a->bottom) == Sbar_ColorForMap(b->bottom);
}

static void Browser_BuildCardPlayerRows(void)
{
	const sb_udp_card_result_t *result = &server_card.result;
	const sb_roster_t *roster = result->roster;
	const sb_card_score_t *scores = SB_CardScores(result);
	size_t i;

	server_card.player_rows = Q_malloc(roster->count * sizeof(*server_card.player_rows));
	server_card.frag_width = 4;
	for (i = 0; i < roster->count; ++i) {
		const sb_card_score_t *score = &scores[i];

		server_card.player_rows[i] = (sb_card_player_row_t){ .score = score };
		if (!roster->players[score->player].spectator) {
			int digits = (int)strlen(va("%d", score->frags));

			server_card.frag_width = max(server_card.frag_width, digits);
		}
	}
	if (!result->info.players || !result->teamplay || !strcmp(result->info.gamedir, "qizmo"))
		return;
	for (i = 0; i < roster->count && !server_card.named_teams; ++i)
		server_card.named_teams = !roster->players[scores[i].player].spectator && scores[i].team[0] != 0;

	server_card.teams = Q_calloc(roster->count, sizeof(*server_card.teams));
	for (i = 0; i < roster->count; ++i) {
		const sb_card_score_t *score = &scores[i];
		size_t team;
		sb_card_team_t *entry;

		if (roster->players[score->player].spectator)
			continue;
		for (team = 0; team < server_card.team_count; ++team) {
			if (Browser_SameTeam(server_card.teams[team].example, score, server_card.named_teams))
				break;
		}
		entry = &server_card.teams[team];
		if (team == server_card.team_count) {
			++server_card.team_count;
			entry->example = score;
		} else if (score->frags > entry->example->frags) {
			entry->example = score;
		}
		entry->frags += score->frags;
		server_card.player_rows[i].team = entry;
	}
}

static int Browser_CompareTeams(const sb_card_team_t *a, const sb_card_team_t *b, qbool ascending)
{
	int by_name;

	if (a->frags != b->frags) {
		int by_score = a->frags > b->frags ? -1 : 1;

		return ascending ? -by_score : by_score;
	}
	by_name = strcmp(a->example->team, b->example->team);
	if (by_name)
		return by_name;
	// Unnamed teams use their leading player's score and roster position to break ties.
	if (a->example->frags != b->example->frags)
		return a->example->frags > b->example->frags ? -1 : 1;
	return (a->example->player > b->example->player) - (a->example->player < b->example->player);
}

static void Browser_DrawScoreColors(int x, int y, int width, const sb_card_score_t *colors)
{
	Draw_Fill(x, y + 1, width, 4, Sbar_ColorForMap(colors->top));
	Draw_Fill(x, y + 5, width, 3, Sbar_ColorForMap(colors->bottom));
}

typedef struct {
	const sb_card_team_t *team;
	char total[sizeof("-9223372036854775808")];
	int digits, name_length;
} sb_card_team_score_t;

typedef struct {
	int count, gap;
	qbool show_label;
} sb_card_score_line_t;

static qbool Browser_FitCardScoreLine(sb_card_team_score_t *scores, int count, int columns, qbool show_label,
                                    sb_card_score_line_t *line)
{
	int length = (count - 1) * 2;
	int i, name_limit = 4;

	for (i = 0; i < count; ++i) {
		scores[i].name_length = min((int)strlen(scores[i].team->example->team), name_limit);
		length += scores[i].name_length + (scores[i].name_length != 0) + scores[i].digits;
	}
	*line = (sb_card_score_line_t){ count, 2, show_label && length + 7 <= columns };
	if (length > columns) {
		line->gap = 1;
		length -= count - 1;
	}
	for (; length > columns && name_limit > 0; --name_limit) {
		for (i = 0; i < count; ++i) {
			if (scores[i].name_length == name_limit) {
				--scores[i].name_length;
				length -= 1 + (scores[i].name_length == 0);
			}
		}
	}
	return length <= columns;
}

static size_t Browser_LayoutTeamScore(int columns, qbool ascending, sb_card_team_score_t *scores, sb_card_score_line_t *lines)
{
	int team_count = (int)server_card.team_count;
	int first_count = (team_count + 1) / 2;
	int i;

	for (i = 0; i < team_count; ++i) {
		const sb_card_team_t *team = &server_card.teams[i];
		int previous = i;

		while (previous > 0 && Browser_CompareTeams(team, scores[previous - 1].team, ascending) < 0) {
			scores[previous].team = scores[previous - 1].team;
			--previous;
		}
		scores[previous].team = team;
	}
	for (i = 0; i < team_count; ++i)
		scores[i].digits = snprintf(scores[i].total, sizeof(scores[i].total), "%" PRId64, scores[i].team->frags);
	if (Browser_FitCardScoreLine(scores, team_count, columns, true, &lines[0]))
		return 1;
	if (Browser_FitCardScoreLine(scores, first_count, columns, false, &lines[0]) &&
	    Browser_FitCardScoreLine(scores + first_count, team_count - first_count, columns, false, &lines[1]))
		return 2;
	return 0;
}

static void Browser_DrawTeamScoreLine(int x, int y, const sb_card_team_score_t *scores, const sb_card_score_line_t *line)
{
	int i;

	if (line->show_label) {
		UI_Print(x, y, "score:", false);
		x += 7 * LETTERWIDTH;
	}
	for (i = 0; i < line->count; ++i) {
		const sb_card_team_score_t *score = &scores[i];

		if (score->name_length) {
			UI_Print(x, y, va("%.*s", score->name_length, score->team->example->team), false);
			x += (score->name_length + 1) * LETTERWIDTH;
		}
		Browser_DrawScoreColors(x, y, score->digits * LETTERWIDTH, score->team->example);
		UI_Print(x, y, score->total, false);
		x += (score->digits + line->gap) * LETTERWIDTH;
	}
}

static sb_card_player_sort_t Browser_CardPlayerSort(void)
{
	if (server_card.player_sort == SB_CARD_SORT_NONE)
		return drawn_card.team_column ? SB_CARD_SORT_TEAM_DESC : SB_CARD_SORT_FRAGS_DESC;
	if (!drawn_card.team_column && (server_card.player_sort == SB_CARD_SORT_TEAM_ASC ||
	                               server_card.player_sort == SB_CARD_SORT_TEAM_DESC))
		return SB_CARD_SORT_FRAGS_DESC;
	return server_card.player_sort;
}

static int Browser_CompareCardScores(const void *left, const void *right)
{
	const sb_card_player_row_t *row_a = left, *row_b = right;
	const sb_card_score_t *a = row_a->score, *b = row_b->score;
	const sb_roster_t *roster = server_card.result.roster;
	qbool a_spectator = roster->players[a->player].spectator;
	qbool b_spectator = roster->players[b->player].spectator;
	sb_card_player_sort_t sort = server_card.sorted_by;

	if (a_spectator != b_spectator)
		return a_spectator ? 1 : -1;
	if (a_spectator)
		return (a->player > b->player) - (a->player < b->player);
	if ((sort == SB_CARD_SORT_TEAM_ASC || sort == SB_CARD_SORT_TEAM_DESC) && row_a->team != row_b->team)
		return Browser_CompareTeams(row_a->team, row_b->team, sort == SB_CARD_SORT_TEAM_ASC);
	if (a->frags != b->frags) {
		int frags = a->frags > b->frags ? -1 : 1;

		return sort == SB_CARD_SORT_FRAGS_ASC ? -frags : frags;
	}
	return (a->player > b->player) - (a->player < b->player);
}

static void Browser_DrawCardPlayerHeading(int x, int y, const char *label, qbool active, qbool ascending, qbool hovered)
{
	if (active) {
		color_t light = hovered ? RGBA_TO_COLOR(255, 255, 225, 255) : RGBA_TO_COLOR(255, 246, 190, 255);
		color_t dark = hovered ? RGBA_TO_COLOR(175, 111, 75, 255) : RGBA_TO_COLOR(133, 74, 40, 255);

		Draw_StringVerticalGradient(x, y, label, ascending ? light : dark, ascending ? dark : light);
		// The caret sits high in its glyph, so center the mirrored version separately.
		Draw_SizedCharacter(x + (SB_CARD_SORT_WIDTH - 1) * LETTERWIDTH + 1, y + (ascending ? 1 : 0),
		                    '^' | 128, 6, LETTERHEIGHT - 1, !ascending);
	} else {
		UI_Print(x, y, label, !hovered);
	}
}

static void Browser_DrawCardPlayers(int x, int y, int columns, int hovered_column)
{
	const sb_udp_card_result_t *result = &server_card.result;
	const sb_roster_t *roster = result->roster;
	sb_card_player_sort_t sort = Browser_CardPlayerSort();
	qbool grouped = sort == SB_CARD_SORT_TEAM_ASC || sort == SB_CARD_SORT_TEAM_DESC;
	qbool show_team = drawn_card.team_column;
	sb_card_team_score_t team_scores[SB_CARD_MAX_SCORE_TEAMS];
	sb_card_score_line_t score_lines[2];
	size_t score_rows = 0;
	int team_column = Browser_CardTeamColumn();
	int name_column = team_column + (show_team ? SB_CARD_SORT_WIDTH : 0);
	int range_column = columns;
	const char *range = NULL;
	size_t i;

	if (!roster || !roster->count) {
		UI_Print(x, y, roster ? "No players or spectators" : "Player list unavailable", false);
		return;
	}
	if (server_card.sorted_by != sort) {
		server_card.sorted_by = sort;
		qsort(server_card.player_rows, roster->count, sizeof(*server_card.player_rows), Browser_CompareCardScores);
	}
	if (drawn_card.visible > 1 && server_card.team_count >= 2 && server_card.team_count <= SB_CARD_MAX_SCORE_TEAMS) {
		score_rows = Browser_LayoutTeamScore(columns, sort == SB_CARD_SORT_TEAM_ASC, team_scores, score_lines);
		if (score_rows >= drawn_card.visible)
			score_rows = 0;
		drawn_card.visible -= score_rows;
	}
	drawn_card.count = roster->count;
	server_card.first = min(server_card.first, drawn_card.count - min(drawn_card.visible, drawn_card.count));
	UI_Print(x, y, "png tm", true);
	Browser_DrawCardPlayerHeading(x + SB_CARD_FRAG_COLUMN * LETTERWIDTH, y, "frag", !grouped,
	                              sort == SB_CARD_SORT_FRAGS_ASC, hovered_column == SB_CARD_FRAG_COLUMN);
	if (show_team)
		Browser_DrawCardPlayerHeading(x + team_column * LETTERWIDTH, y, "team", grouped,
		                              sort == SB_CARD_SORT_TEAM_ASC, hovered_column == team_column);
	if (drawn_card.visible < drawn_card.count) {
		const char *text = va("%zu-%zu/%zu", server_card.first + 1, server_card.first + drawn_card.visible, drawn_card.count);
		int position = columns - (int)strlen(text);

		if (position >= name_column) {
			range = text;
			range_column = position;
		}
	}
	if (name_column + 4 <= range_column)
		UI_Print(x + name_column * LETTERWIDTH, y, "name", true);
	if (range)
		UI_Print(x + range_column * LETTERWIDTH, y, range, true);
	for (i = server_card.first; i < drawn_card.count && i - server_card.first < drawn_card.visible; ++i) {
		const sb_card_player_row_t *row = &server_card.player_rows[i];
		const sb_card_score_t *score = row->score;
		const sb_player_t *player = &roster->players[score->player];
		int row_y = y + 8 + Browser_RowOffset(i - server_card.first);
		const char *frags = "spec";
		int ping = (int)min(999, score->ping < 0 ? -(int64_t)score->ping : (int64_t)score->ping);

		if (!player->spectator) {
			const sb_card_score_t *colors = score;

			if (score_rows && server_card.team_count == 2 && show_team)
				colors = row->team->example;
			Browser_DrawScoreColors(x + SB_CARD_FRAG_COLUMN * LETTERWIDTH, row_y, drawn_card.frag_width * LETTERWIDTH, colors);
			frags = va("%d", score->frags);
		}
		if (show_team)
			UI_Print(x, row_y, va("%3d %2d %*s %-4.4s %.*s", ping, bound(0, score->minutes, 99),
			                      drawn_card.frag_width, frags, score->team, columns - name_column, player->name), false);
		else
			UI_Print(x, row_y, va("%3d %2d %*s %.*s", ping, bound(0, score->minutes, 99),
			                      drawn_card.frag_width, frags, columns - name_column, player->name), false);
	}
	if (score_rows) {
		int score_y = y + LETTERHEIGHT + Browser_RowOffset(drawn_card.visible);

		Browser_DrawTeamScoreLine(x, score_y, team_scores, &score_lines[0]);
		if (score_rows == 2)
			Browser_DrawTeamScoreLine(x, score_y + LETTERHEIGHT, team_scores + score_lines[0].count, &score_lines[1]);
	}
}

static qbool Browser_CardRoute(char *path, size_t capacity, uint32_t *rtt)
{
	const sb_browser_row_t *row;

	if (SB_BackendPublishedRoute(&server_card.address, path, capacity, rtt)) {
		if (!*path && server_card.add_rtt >= 0)
			*rtt = server_card.add_rtt;
		return true;
	}
	if (server_card.add_rtt >= 0) {
		*rtt = server_card.add_rtt;
		return true;
	}
	row = Browser_FindServer(browser_view, &server_card.address);
	if (!row || row->reply != SB_REPLIED)
		return false;
	*rtt = row->rtt;
	return true;
}

static const char *Browser_RoutePingText(uint32_t rtt)
{
	return rtt == SB_ROUTE_RTT_UNKNOWN ? "-" : va("%" PRIu32 " ms", rtt);
}

static void Browser_ApplyCardProxies(void)
{
	char path[MAX_INFO_STRING];

	if (SB_BackendPublishedRoute(&server_card.address, path, sizeof(path), NULL) && strcmp(cl_proxyaddr.string, path))
		Cvar_Set(&cl_proxyaddr, path);
}

static void Browser_ToggleCardHop(uint64_t id, size_t hop)
{
	if (SB_BackendToggleHop(&server_card.address, id, hop)) {
		server_card.hop = hop;
		Browser_ApplyCardProxies();
	}
}

static void Browser_DrawCardProxies(int x, int y, int columns)
{
	const sb_proxy_route_t *route;
	int ping_x = x + (columns - 7) * 8;
	size_t total_rows = min(2, drawn_card.visible - 1);
	size_t i;

	if (!SB_BackendRoutesEnabled()) {
		UI_Print(x, y, "you got to enable sb_findroutes", false);
		return;
	}
	if (SB_BackendRoutePending()) {
		UI_Print(x, y, "Calculating routes...", false);
		return;
	}
	route = SB_BackendProxyRoute(&server_card.address);
	if (!route || !route->id) {
		if (sb_inforetries.integer <= 0) {
			UI_Print(x, y, "Set sb_inforetries above 0", false);
			UI_Print(x, y + 8, "and refresh the servers.", false);
		} else if (columns >= 38) {
			UI_Print(x, y, "update the servers to use this feature", false);
		} else {
			UI_Print(x, y, "update the servers to use this", false);
			UI_Print(x, y + 8, "feature", false);
		}
		return;
	}
	if (server_card.route_id != route->id) {
		server_card.route_id = route->id;
		server_card.hop = server_card.first = 0;
		Browser_ApplyCardProxies();
	}
	if (!route->count) {
		UI_Print(x, y, va("Direct connection, %s", Browser_RoutePingText(route->rtt)), false);
		return;
	}
	drawn_card.route_id = route->id;
	drawn_card.count = route->count;
	// Keep one hop visible and leave a blank row above the total when space allows.
	drawn_card.visible -= total_rows;
	server_card.first = min(server_card.first, server_card.hop);
	if (server_card.hop - server_card.first >= drawn_card.visible)
		server_card.first = server_card.hop - drawn_card.visible + 1;
	drawn_card.first_hop = server_card.first;
	UI_Print(x, y, " Hop Hostname", true);
	UI_Print(ping_x, y, "Ping", true);
	for (i = server_card.first; i < route->count && drawn_card.hop_count < drawn_card.visible; ++i) {
		const sb_proxy_hop_t *hop = &route->hops[i];
		const sb_browser_row_t *row = &browser_view->rows[hop->node - 1];
		const char *name = row->info.hostname[0] ? row->info.hostname : NET_AdrToString(row->address);
		int row_y = y + 8 + Browser_RowOffset(drawn_card.hop_count);

		++drawn_card.hop_count;
		Browser_TableRow(x, row_y, columns * 8, i, i == server_card.hop, 0);
		UI_Print(x + 8, row_y, va("%3zu %.*s", i + 1, columns - 13, name), hop->enabled);
		UI_Print(ping_x, row_y, Browser_RoutePingText(hop->rtt), hop->enabled);
	}
	if (total_rows) {
		int total_y = y + Browser_RowOffset(drawn_card.hop_count + total_rows);

		UI_Print(x, total_y, "Calculated ping", true);
		UI_Print(ping_x, total_y, Browser_RoutePingText(route->rtt), true);
	}
}

static void Browser_PrintCardRoute(void)
{
	char path[MAX_INFO_STRING];
	uint32_t rtt;

	if (Browser_CardRoute(path, sizeof(path), &rtt))
		Com_Printf("Route to %s: %s (%s)\n", NET_AdrToString(server_card.address), path[0] ? path : "Direct", Browser_RoutePingText(rtt));
	else
		Com_Printf("No route to %s\n", NET_AdrToString(server_card.address));
}

static void Browser_DrawCardInfo(int x, int y, int columns)
{
	const sb_card_rules_t *rules = server_card.result.rules;
	char path[MAX_INFO_STRING], summary[32] = "-", direct[16];
	uint32_t rtt;
	size_t i;
	int key_columns = min(16, columns / 2);
	qbool show_direct = false;
	size_t fixed;

	if (Browser_CardRoute(path, sizeof(path), &rtt)) {
		if (*path) {
			const char *hop;
			unsigned int hops = 1;

			for (hop = path; *hop; ++hop)
				hops += *hop == '@';
			snprintf(summary, sizeof(summary), "%u via proxy, %s", hops, Browser_RoutePingText(rtt));
			show_direct = server_card.add_rtt >= 0;
		} else {
			snprintf(summary, sizeof(summary), "Direct, %s", Browser_RoutePingText(rtt));
		}
	}
	fixed = show_direct ? 2 : 1;
	snprintf(direct, sizeof(direct), "%d ms", server_card.add_rtt);
	drawn_card.count = fixed + (rules ? rules->count : 0);
	server_card.first = min(server_card.first, drawn_card.count - min(drawn_card.visible, drawn_card.count));
	for (i = server_card.first; i < drawn_card.count && i - server_card.first < drawn_card.visible; ++i) {
		const char *name = i >= fixed ? rules->keys[i - fixed] : i ? "direct ping" : "route";
		const char *value = i >= fixed ? name + strlen(name) + 1 : i ? direct : summary;
		int row_y = y + Browser_RowOffset(i - server_card.first);

		UI_Print(x, row_y, va("%.*s", key_columns - 1, name), false);
		UI_Print(x + key_columns * 8, row_y, va("%.*s", columns - key_columns, value), false);
	}
}

static void Browser_DrawCardIcmp(int x, int y, int columns)
{
	sb_udp_card_result_t result;
	int height = min(24, drawn_card.bottom - drawn_card.rows_y - 26);
	size_t count, i;

	if (card_icmp.request && SB_UDPReadSingle(SB_UDP_ICMP, card_icmp.request, &result)) {
		card_icmp.request = 0;
		card_icmp.reply = result.reply;
		if (result.reply != SB_UNAVAILABLE)
			card_icmp.rtt[card_icmp.written++ % SB_ICMP_SAMPLES] = result.reply == SB_REPLIED ? result.rtt : -1;
		SB_UDPFreeSingleResult(&result);
	}
	if (card_icmp.reply == SB_UNAVAILABLE) {
		UI_Print(x, y, "IPv4 ICMP unavailable", false);
		return;
	}
	if (!card_icmp.request && cls.realtime >= card_icmp.next_probe) {
		card_icmp.request = SB_UDPRequestSingle(SB_UDP_ICMP, &server_card.address, false, 0);
		card_icmp.next_probe = cls.realtime + 0.25;
	}
	if (card_icmp.reply == SB_REPLIED) {
		int rtt = card_icmp.rtt[(card_icmp.written - 1) % SB_ICMP_SAMPLES];

		UI_Print(x, y, va("IPv4 ICMP  %d ms", rtt), false);
	} else {
		UI_Print(x, y, card_icmp.reply == SB_TIMED_OUT ? "IPv4 ICMP  no reply" : "IPv4 ICMP  waiting", false);
	}
	count = min((size_t)columns, min(card_icmp.written, SB_ICMP_SAMPLES));
	for (i = 0; height > 0 && i < count; ++i) {
		int rtt = card_icmp.rtt[(card_icmp.written - count + i) % SB_ICMP_SAMPLES];
		int pixels = rtt < 0 ? height : max(1, min(rtt, 200) * height / 200);
		color_t color = rtt < 0 ? RGBA_TO_COLOR(190, 75, 65, 255) : RGBA_TO_COLOR(112, 169, 85, 255);

		UI_DrawColoredAlphaBox(x + (int)i * 8, y + 10 + height - pixels, 6, pixels, color);
	}
}

static int Browser_DrawCard(int x, int y, int w, int *list_bottom)
{
	static const char *notes[] = { "Waiting for server info", "", "No status reply", "Status unavailable" };
	static const char *const shortcuts[] = {
		SB_HELP_KEY("J") " Join  " SB_HELP_KEY("O") " Observe  " SB_HELP_KEY("Q") " QTV",
		SB_HELP_KEY("C") " Copy server   " SB_HELP_KEY("V") " Chat",
		SB_HELP_KEY("Ctrl+C") " Address  " SB_HELP_KEY("Ctrl+V") " Team",
		SB_HELP_KEY("N") " Direct  " SB_HELP_KEY("I") " Route  " SB_HELP_KEY("T") " Test",
	};
	static const char *const compact[] = {
		SB_HELP_KEY("J") " Join " SB_HELP_KEY("O") " Observe " SB_HELP_KEY("Q") " QTV " SB_HELP_KEY("T") " Test",
		SB_HELP_KEY("C") " Copy " SB_HELP_KEY("Ctrl+C") " Address " SB_HELP_KEY("N") " Direct",
		SB_HELP_KEY("V") " Chat " SB_HELP_KEY("Ctrl+V") " Team " SB_HELP_KEY("I") " Route",
	};
	static const char *const route_shortcuts[] = {
		SB_HELP_KEY("Enter") " Toggle  " SB_HELP_KEY("J") " Join  " SB_HELP_KEY("O") " Observe",
		SB_HELP_KEY("Up/Down") " Select hop  " SB_HELP_KEY("N") " Direct",
		SB_HELP_KEY("Ctrl+Up/Down") " Change server",
	};
	static const char *const source_shortcuts[] = { SB_HELP_KEY("Enter") " Toggle", SB_SERVER_EDIT_HINT };
	enum { shortcut_rows = sizeof(shortcuts) / sizeof(shortcuts[0]), compact_rows = sizeof(compact) / sizeof(compact[0]) };
	sb_udp_card_result_t *result = &server_card.result;
	const char *address = NET_AdrToString(server_card.address);
	const char *action = shortcuts[0];
	const char *proxy_shortcuts[] = { NULL, shortcuts[0], shortcuts[3], shortcuts[1] };
	const char *const *help = &action;
	int page_height = *list_bottom - y;
	int width = min((w - 16) / 8 * 8, 320), columns = width / 8 - 2;
	int left = (w - width) / 2, tab_x = left + width / 2, i, card_x;
	const char *const tabs[SB_CARD_TAB_COUNT] = { "players", columns < 37 ? "info" : "serverinfo", "sources", "proxies" };
	qbool sources = server_card.tab == SB_CARD_SOURCES && !card_icmp.active;
	qbool proxy;
	const int title_y = 4, address_y = title_y + 8, tabs_y = address_y + 16, gap = 2;
	const int body_y = tabs_y + 10, rows_y = body_y + 8;
	int help_rows = 1, help_count = 1, card_rows, body_space;
	size_t address_first, source_index = 0;

	if (columns < 32)
		return y;
	memset(&drawn_card, 0, sizeof(drawn_card));
	drawn_card.players_header_y = -1;
	drawn_card.id = server_card.id;
	drawn_card.address = server_card.address;
	drawn_card.tab = server_card.tab;
	drawn_card.left = left;
	drawn_card.right = left + width;
	drawn_card.top = title_y - 2;
	// Reserve two address lines and keep the footer height independent of the current tab.
	drawn_card.tabs_y = tabs_y;
	drawn_card.rows_y = sources && !server_card.source_error ? body_y : rows_y;
	body_space = page_height - rows_y - SB_CARD_MIN_TABLE_SPACE - gap;
	if (body_space >= 11 * 8 + Browser_HelpHeight(shortcut_rows))
		help_rows = shortcut_rows;
	else if (w / 8 - 2 >= (int)strlen(compact[0]) && body_space >= 9 * 8 + Browser_HelpHeight(compact_rows))
		help_rows = compact_rows;
	// Fit a 4v4 roster with its score when possible. Share extra height with the list below.
	card_rows = max(1, (body_space - Browser_HelpHeight(help_rows)) / 8);
	card_rows = min(card_rows, max(9, page_height / 16));
	drawn_card.bottom = rows_y + card_rows * 8 + gap;
	drawn_card.visible = card_rows;
	if (sources)
		drawn_card.visible = min(card_rows + !server_card.source_error, SB_CARD_MAX_SOURCE_ROWS);
	else if (server_card.tab == SB_CARD_INFO && !card_icmp.active)
		++drawn_card.visible;

	Browser_TakeCardStatus();
	if (SB_BackendPollAddedPing(server_card.add_ping, &server_card.address, &server_card.add_rtt))
		server_card.add_ping = 0;
	proxy = Browser_CardIsProxy();
	if (!server_card.request && sb_liveupdate.integer > 0 &&
	    cls.realtime >= server_card.last_request + sb_liveupdate.integer)
		Browser_StartCardStatus();
	address_first = min(strlen(address), (size_t)columns);
	if (address[address_first]) {
		size_t split = address_first;

		// Keep the closing bracket and port together when wrapping IPv6.
		while (split && (address[split - 1] != ':' || (split > 1 && address[split - 2] == ']')))
			--split;
		if (split && strlen(address + split) <= (size_t)columns)
			address_first = split;
	}
	if (sources) {
		source_index = Browser_CardSourceIndex();
		if (browser_view->source_count && browser_view->sources[source_index].editable) {
			help = source_shortcuts;
			help_count = sizeof(source_shortcuts) / sizeof(source_shortcuts[0]);
		} else {
			action = SB_HELP_KEY("Tab") " Next tab";
		}
	} else if (server_card.tab == SB_CARD_PROXIES && !card_icmp.active) {
		help = route_shortcuts;
		help_count = sizeof(route_shortcuts) / sizeof(route_shortcuts[0]);
	} else if (proxy && !card_icmp.active) {
		proxy_shortcuts[0] = Servers_ProxyToken(cl_proxyaddr.string, address) ?
		                     SB_HELP_KEY("Enter/X") " Remove proxy" : SB_HELP_KEY("Enter/X") " Add proxy";
		help = proxy_shortcuts;
		help_count = sizeof(proxy_shortcuts) / sizeof(proxy_shortcuts[0]);
	} else if (!card_icmp.active && help_rows > 1) {
		help = help_rows == shortcut_rows ? shortcuts : compact;
		help_count = help_rows;
	}

	UI_DrawColoredAlphaBox(x + left, y + drawn_card.top, width, drawn_card.bottom - drawn_card.top, RGBA_TO_COLOR(92, 75, 43, 220));
	UI_DrawColoredAlphaBox(x + left + 1, y + drawn_card.top + 1, width - 2, drawn_card.bottom - drawn_card.top - 2,
	                       RGBA_TO_COLOR(24, 21, 18, 245));
	UI_Print_Center(x + left, y + title_y, width, server_card.stale ?
	                va("[stale] %.*s", columns - 8, result->info.hostname) : va("%.*s", columns, result->info.hostname), false);
	UI_Print_Center(x + left, y + address_y, width, va("%.*s", (int)address_first, address), false);
	if (address[address_first])
		UI_Print_Center(x + left, y + address_y + 8, width, va("%.*s", columns, address + address_first), false);
	// One space between tabs and brackets around the active label.
	tab_x -= (SB_CARD_TAB_COUNT - 1 + 2) * 4;
	for (i = 0; i < SB_CARD_TAB_COUNT; ++i)
		tab_x -= strlen(tabs[i]) * 4;
	for (i = 0; i < SB_CARD_TAB_COUNT; ++i) {
		const char *label = tabs[i];
		qbool active = i == server_card.tab;
		int tab_width = ((int)strlen(label) + (active ? 2 : 0)) * 8;

		drawn_card.tab_left[i] = tab_x;
		drawn_card.tab_right[i] = tab_x + tab_width;
		UI_Print(x + tab_x, y + drawn_card.tabs_y, active ? va(SB_HELP_KEY("%s"), label) : label,
		         active || Browser_CardTabContains(i, scr_pointer_state.x - x, scr_pointer_state.y - y));
		tab_x += tab_width + 8;
	}
	UI_DrawColoredAlphaBox(x + left + 8, y + drawn_card.tabs_y + 8, width - 16, 1, RGBA_TO_COLOR(115, 93, 65, 255));
	card_x = x + left + 8;
	if (card_icmp.active) {
		Browser_DrawCardIcmp(card_x, y + body_y, columns);
		action = SB_HELP_KEY("T") " Close connection test";
	} else if (server_card.tab == SB_CARD_SOURCES) {
		Browser_DrawCardSources(card_x, y + drawn_card.rows_y, columns, source_index);
	} else if (server_card.tab == SB_CARD_PROXIES) {
		Browser_DrawCardProxies(card_x, y + body_y, columns);
	} else if (result->reply != SB_REPLIED) {
		UI_Print(card_x, y + body_y, notes[result->reply], false);
	} else if (server_card.tab == SB_CARD_INFO) {
		Browser_DrawCardInfo(card_x, y + body_y, columns);
	} else {
		if (result->roster && result->roster->count) {
			if (!server_card.player_rows)
				Browser_BuildCardPlayerRows();
			drawn_card.players_header_y = body_y;
			drawn_card.frag_width = server_card.frag_width;
			drawn_card.team_column = drawn_card.visible > 1 && server_card.named_teams;
		}
		Browser_DrawCardPlayers(card_x, y + body_y, columns,
		                        Browser_CardSortAt(scr_pointer_state.x - x, scr_pointer_state.y - y));
	}
	*list_bottom = Browser_DrawHelpRows(x, *list_bottom, w, help, help_count, help_rows);
	return y + drawn_card.bottom;
}

static const char *Servers_PingColor(uint32_t ping)
{
	// The stock browser groups RTT in 77 Hz frames.
	static const char *colors[] = { "1f0", "3d0", "790", "880", "a60", "d30" };
	size_t frames = (size_t)(ping * (77.0 / 1000.0));

	return frames >= 10 ? "f00" : colors[min(frames, 5)];
}

static void Servers_FormatPlayers(const sb_server_info_t *info, char *out, size_t size)
{
	if (info->players >= 0 && info->maxclients >= 0)
		snprintf(out, size, "%d/%d", info->players, info->maxclients);
	else if (info->players >= 0)
		snprintf(out, size, "%d", info->players);
	else
		strlcpy(out, "-", size);
}

static void Servers_DrawRow(int x, int y, int columns, size_t i)
{
	static const char *reply[] = { "Wait", "", "-", "N/A" };
	static const char *const occupancy_colors[] = {
		[SB_EMPTY] = "00f", [SB_OCCUPIED] = "0f0", [SB_FULL] = "f00",
	};
	const server_order_row_t *item = &server_order.rows[i];
	const sb_browser_row_t *row = &browser_view->rows[item->index];
	const sb_server_info_t *info = &row->info;
	qbool selected = i == server_cursor && Servers_CursorVisible();
	char name[80], players[24];
	int ping_x = x + server_header.x[SB_COL_PING];
	int map_x = x + server_header.x[SB_COL_MAP];
	int players_x = x + server_header.x[SB_COL_PLAYERS];

	if (selected)
		drawn_server = row->address;
	if (!selected && info->qizmo) {
		UI_DrawColoredAlphaBox(x, y, columns * 8, 8, RGBA_TO_COLOR(25, 25, 75, 255));
	} else if (!selected && info->proxy) {
		qbool marked = Servers_ProxyToken(cl_proxyaddr.string, NET_AdrToString(row->address)) != NULL;

		UI_DrawColoredAlphaBox(x, y, columns * 8, 8, marked ? RGBA_TO_COLOR(25, 120, 40, 255) : RGBA_TO_COLOR(25, 50, 25, 255));
	} else {
		Browser_TableRow(x, y, columns * 8, i, selected, server_header.width[SB_COL_NAME] - 1);
	}
	snprintf(name, sizeof(name), "%.*s", max(0, server_header.width[SB_COL_NAME] - 1),
	         info->hostname[0] ? info->hostname : NET_AdrToString(row->address));
	UI_Print(x, y, name, selected);
	if (server_header.width[SB_COL_ADDRESS])
		UI_Print(x + server_header.x[SB_COL_ADDRESS], y,
		         va("%.*s", server_header.width[SB_COL_ADDRESS] - 1, NET_AdrToString(row->address)), false);
	if (server_header.width[SB_COL_PING]) {
		if (item->ping == SB_ROUTE_RTT_UNKNOWN)
			UI_Print(ping_x, y, va("%*s", SB_PING_COLUMNS - 1,
			         item->reply == SB_WAITING && (browser_view->status == SB_IDLE || row->status_replied) ? "-" : reply[item->reply]), false);
		else if (item->ping > 9999)
			UI_Print(ping_x, y, "10k+", false);
		else
			UI_Print(ping_x, y, va("&c%s%*u&r", Servers_PingColor(item->ping), SB_PING_COLUMNS - 1, (unsigned)item->ping), false);
	}
	if (server_header.width[SB_COL_GAMEDIR])
		UI_Print(x + server_header.x[SB_COL_GAMEDIR], y,
		         va("%.*s", SB_GAMEDIR_COLUMNS - 1, info->gamedir[0] ? info->gamedir : "-"), false);
	if (server_header.width[SB_COL_MAP])
		UI_Print(map_x, y, va("%.*s", SB_MAP_COLUMNS, info->map[0] ? info->map : "-"), false);
	if (server_header.width[SB_COL_PLAYERS]) {
		Servers_FormatPlayers(info, players, sizeof(players));
		if (info->players >= 0 && strlen(players) <= SB_PLAYERS_COLUMNS) {
			const char *color = row->status_replied ? occupancy_colors[Servers_Occupancy(info)] : "888";

			UI_Print(players_x, y, va("&c%s%*s&r", color, SB_PLAYERS_COLUMNS, players), false);
		} else {
			UI_Print(players_x, y, va("%*s", SB_PLAYERS_COLUMNS, "-"), false);
		}
	}
	if (server_header.width[SB_COL_FRAGLIMIT])
		UI_Print(x + server_header.x[SB_COL_FRAGLIMIT], y,
		         info->fraglimit < 0 ? "-" : va(row->status_replied ? "%3d" : "&c888%3d&r", min(info->fraglimit, 999)), false);
	if (server_header.width[SB_COL_TIMELIMIT])
		UI_Print(x + server_header.x[SB_COL_TIMELIMIT], y,
		         info->timelimit < 0 ? "-" : va(row->status_replied ? "%2d" : "&c888%2d&r", min(info->timelimit, 99)), false);
}

static void Servers_DrawHeader(int x, int y, int columns)
{
	int i, remaining = columns, offset = 0;

	Browser_TableHeader(x, y, columns * 8);
	// Fit the usual columns first and give Address the remaining space.
	for (i = SB_COL_COUNT - 1; i > SB_COL_NAME; --i) {
		int width = server_columns[i].show->integer ? server_columns[i].width : 0;

		if (i == SB_COL_ADDRESS)
			width = min(width, max(0, remaining - 5));
		server_header.width[i] = width && remaining - width >= 5 && width >= (int)strlen(server_columns[i].label) ? width : 0;
		remaining -= server_header.width[i];
	}
	server_header.width[SB_COL_NAME] = remaining;
	for (i = 0; i < SB_COL_COUNT; ++i) {
		int width = server_header.width[i];

		server_header.x[i] = offset * 8;
		if (width) {
			int label_x = x + server_header.x[i];

			if (i == server_header.hovered)
				UI_DrawColoredAlphaBox(label_x, y, width * 8, 8, RGBA_TO_COLOR(70, 70, 70, 210));
			if (i == SB_COL_FRAGLIMIT)
				label_x += LETTERWIDTH;
			UI_Print(label_x, y, va("%.*s", width, server_columns[i].label), true);
		}
		offset += width;
	}
}

static void Browser_ClearDrawnTargets(void)
{
	drawn_card.address.type = NA_INVALID;
	drawn_server.type = NA_INVALID;
	drawn_player.address.type = NA_INVALID;
	drawn_rows.count = 0;
	drawn_rows.page = -1;
	server_header.y = -1;
}

static void Servers_Draw(int x, int y, int w, int h, CTab_t *tab, CTabPage_t *page)
{
	static const char *const status[] = {
		[SB_POLLING] = "polling",
		[SB_COMPLETE] = "complete",
		[SB_CANCELLED] = "cancelled",
		[SB_READ_ERROR] = "list read failed",
		[SB_SOURCE_ERROR] = "file source failed",
		[SB_POLL_ERROR] = "could not start poll",
		[SB_IDLE] = "ready",
	};
	const char *const shortcuts[] = {
		SB_HELP_KEY(SB_SERVER_EDIT_KEYS) " Add/Remove  " SB_HELP_KEY("Enter") " Info",
		server_search_active ? SB_HELP_KEY("Bksp") " Clear  " SB_HELP_KEY("Ctrl+Space") " Refresh"
		                     : SB_HELP_KEY("Space") " Status  " SB_HELP_KEY("Ctrl+Space") " Refresh",
	};
	size_t count, i, visible;
	int columns = max(0, w / 8);
	int header_y = y, row_y, list_bottom = y + h;
	const char *notice = NULL;
	netadr_t added;
	uint64_t added_ping;

	Browser_ClearDrawnTargets();
	drawn_rows.page = page->id;
	Browser_TakeView();
	if (SB_BackendTakeAddedServer(&added, &added_ping)) {
		Servers_OpenCard(added);
		server_card.unbound = true;
		server_card.add_ping = added_ping;
	}
	if (Browser_DrawAddressEdit(x, y, w, h))
		return;
	if (!columns)
		return;
	if (server_card.open) {
		header_y = Browser_DrawCard(x, y, w, &list_bottom) + 4;
	} else {
		list_bottom = Browser_DrawHelp(x, y + h, w, shortcuts, sizeof(shortcuts) / sizeof(shortcuts[0]));
		if (server_search_active)
			notice = va("Search: %s", server_search[0] ? server_search : "_");
		else if (browser_view && browser_view->add_status == SB_ADD_RESOLVING)
			notice = "Resolving server name...";
		else if (browser_view && browser_view->add_status == SB_ADD_FAILED)
			notice = "Could not resolve server name";
		if (notice) {
			list_bottom -= 8;
			UI_Print(x, list_bottom, va("%.*s", columns, notice), false);
		}
	}
	if (!browser_view) {
		UI_Print_Center(x, y + 8, w, browser_available ? "Use sb_refresh <file>" : "Server list unavailable", false);
		return;
	}
	if (browser_view->count)
		Servers_UpdateOrder();
	count = browser_view->count ? server_order.count : 0;
	if (!server_card.open) {
		// An open page is about to start its first poll.
		sb_status_t phase = browser_view->status == SB_NOT_STARTED ? SB_POLLING : browser_view->status;
		const char *label = status[phase];

		if (phase == SB_IDLE || phase == SB_COMPLETE || phase == SB_POLLING) {
			if (browser_view->source_pending)
				label = "loading sources";
			else if (phase != SB_POLLING && SB_BackendRoutePending())
				label = "finding routes";
			else if (phase == SB_COMPLETE && Sys_DoubleTime() - browser_view->refresh_completed_at >= SB_COMPLETE_LABEL_TIME)
				label = NULL;
		}
		if (label)
			CTab_SetSeparatorLeftLabel(tab, label);
	}
	if (browser_view->status == SB_IDLE && !count && !browser_view->source_pending && !server_card.open) {
		UI_Print_Center(x, y + 8, w, "No servers to show", false);
		return;
	}
	if (!count) {
		if (!server_card.open)
			server_selection.type = NA_INVALID;
		server_cursor = first_server = 0;
		return;
	}
	Servers_UpdateCursor();
	if (Servers_CursorVisible())
		CTab_SetSeparatorRightLabel(tab, va("%" PRIu64 "/%" PRIu64, (uint64_t)server_cursor + 1, (uint64_t)count));
	row_y = header_y + 8;
	visible = max(0, (list_bottom - row_y) / 8);
	Servers_DrawHeader(x, header_y, columns);
	server_header.y = header_y - y;
	first_server = min(first_server, server_cursor);
	first_server = min(first_server, count - min(count, visible));
	if (visible && server_cursor - first_server >= visible)
		first_server = server_cursor - visible + 1;
	drawn_rows.top = row_y - y;
	drawn_rows.width = columns * 8;
	for (i = first_server; i < count && i - first_server < visible; ++i) {
		drawn_rows.items[drawn_rows.count++].address = browser_view->rows[server_order.rows[i].index].address;
		Servers_DrawRow(x, row_y, columns, i);
		row_y += 8;
	}
}

static void Browser_JoinServer(netadr_t address, qbool observe, qbool direct, const char *gamedir)
{
	if (direct)
		Cvar_Set(&cl_proxyaddr, "");
	if (!direct && SB_BackendRoutesEnabled())
		Cbuf_AddText(va("spectator %d\nconnectbr %s\n", observe, NET_AdrToString(address)));
	else
		Cbuf_AddText(va("%s %s\n", observe ? "observe" : "join", NET_AdrToString(address)));
	if (sb_autohide.value && (sb_autohide.value > 1 || strcmp(gamedir, "qizmo")))
		M_LeaveMenus();
}

static void Browser_ShareServer(netadr_t address, const char *name, int key)
{
	char text[192], *ch;
	const char *endpoint = NET_AdrToString(address);

	if (key == 'c') {
		if (keydown[K_CTRL] || !name[0])
			strlcpy(text, endpoint, sizeof(text));
		else
			snprintf(text, sizeof(text), "%s (%s)", name, endpoint);
		CopyToClipboard(text);
		return;
	}
	// Start with an endpoint so a server name cannot act as a proxy chat prefix.
	if (name[0])
		snprintf(text, sizeof(text), "%s (%s)", endpoint, name);
	else
		strlcpy(text, endpoint, sizeof(text));
	// Server names are data. Prevent command quoting and chat markup from interpreting them.
	for (ch = text + strlen(endpoint); *ch; ++ch) {
		if (*ch == '"')
			*ch = '\'';
		else if (*ch == '%' || *ch == '$')
			*ch = '?';
		else if ((unsigned char)*ch < ' ')
			*ch = ' ';
	}
	Cbuf_AddText(va("%s \"%s\"\n", keydown[K_CTRL] ? "say_team" : "say", text));
}

static void Browser_MoveCard(int key)
{
	size_t position;
	const sb_browser_row_t *row;
	qbool advance;

	if (!browser_view || !browser_view->count)
		return;
	Servers_UpdateOrder();
	if (!server_order.count)
		return;
	for (position = 0; position < server_order.count; ++position) {
		row = &browser_view->rows[server_order.rows[position].index];
		if (!SB_CompareAddresses(&row->address, &server_card.address))
			break;
	}
	advance = position != server_order.count;
	if (!advance)
		position = key == K_UPARROW || key == K_PGUP || key == K_MWHEELUP ? server_order.count - 1 : 0;

	for (;;) {
		size_t previous = position;

		if (advance) {
			Browser_MoveCursor(key, server_order.count, &position, true);
			if (position == previous)
				return;
		}
		row = &browser_view->rows[server_order.rows[position].index];
		if (Servers_FindVisibleServer(&row->address)) {
			server_selection = row->address;
			Browser_OpenCard(server_card.page, row->address);
			return;
		}
		advance = true;
	}
}

static qbool Browser_CardKey(int key)
{
	qbool enter = key == K_ENTER || key == 'x';
	qbool proxies = server_card.tab == SB_CARD_PROXIES && !card_icmp.active;
	qbool direct = key == 'n';
	qbool action = enter || direct || key == 'j' || key == 'p' || key == 'o' || key == 's';
	qbool add = key == K_INS || (keydown[K_CTRL] && key == 'n');
	qbool remove = key == K_DEL || (keydown[K_CTRL] && key == 'd');
	size_t cursor;

	if (!server_card.open)
		return drawn_card.address.type != NA_INVALID && (action || add || remove);
	if (key == K_BACKSPACE) {
		Menu_BrowserServers_CloseCard();
		return true;
	}
	if (key == K_TAB || key == K_LEFTARROW || key == K_RIGHTARROW) {
		int direction = key == K_LEFTARROW || (key == K_TAB && keydown[K_SHIFT]) ? -1 : 1;

		Browser_CardSelectTab((server_card.tab + SB_CARD_TAB_COUNT + direction) % SB_CARD_TAB_COUNT);
		return true;
	}
	Browser_TakeView();
	if (!Browser_CardMatchesDraw())
		return true;
	if (proxies && !keydown[K_CTRL]) {
		if (Browser_MoveCursor(key, drawn_card.count, &server_card.hop, true))
			return true;
		if (enter) {
			Browser_ToggleCardHop(drawn_card.route_id, server_card.hop);
			return true;
		}
	}
	if ((!keydown[K_CTRL] || proxies) &&
	    (key == K_UPARROW || key == K_DOWNARROW || key == K_PGUP || key == K_PGDN ||
	     key == K_MWHEELUP || key == K_MWHEELDOWN)) {
		Browser_MoveCard(key);
		return true;
	}
	if (key == K_MWHEELUP || key == K_MWHEELDOWN)
		key = key == K_MWHEELUP ? K_UPARROW : K_DOWNARROW;
	if (server_card.tab == SB_CARD_SOURCES) {
		const sb_browser_source_t *source;

		if (browser_view->source_count) {
			cursor = Browser_CardSourceIndex();
			source = &browser_view->sources[cursor];
			if (Browser_MoveCursor(key, browser_view->source_count, &cursor, false)) {
				server_card.source = browser_view->sources[cursor].id;
				drawn_card.selected_source = 0;
				server_card.source_error = false;
				return true;
			}
			if ((add || remove || (key == K_ENTER && !keydown[K_CTRL])) &&
			    source->editable && source->id == drawn_card.selected_source) {
				qbool present = SB_BackendSourceContains(source->id, &server_card.address);
				qbool wanted = key == K_ENTER ? !present : add;

				if (wanted != present)
					server_card.source_error = !SB_BackendEditSourceById(source->id, &server_card.address, wanted);
			}
		}
		if (enter || add || remove)
			return true;
	}
	if (key == 'c' || key == 'v') {
		const sb_browser_row_t *row = Browser_FindServer(browser_view, &server_card.address);
		const char *name = server_card.result.info.hostname;

		if (!*name && row)
			name = row->info.hostname;
		Browser_ShareServer(drawn_card.address, name, key);
		return true;
	}
	if (key == 't') {
		if (card_icmp.active) {
			Browser_StopCardIcmp();
		} else {
			card_icmp.active = true;
			card_icmp.reply = server_card.address.type == NA_IP ? SB_WAITING : SB_UNAVAILABLE;
		}
		return true;
	}
	if (key == 'i') {
		Browser_PrintCardRoute();
		return true;
	}
	if (key == 'q') {
		Cbuf_AddText(va("observeqtv %s\n", NET_AdrToString(drawn_card.address)));
		return true;
	}
	if (action) {
		qbool observe = key == 'o' || key == 's' || (enter && keydown[K_CTRL]);

		Browser_TakeCardStatus();
		if (direct && (keydown[K_CTRL] || keydown[K_ALT]) && !Browser_CardIsProxy())
			return true;
		if (enter && !proxies && Browser_CardIsProxy()) {
			Servers_ToggleProxy(&drawn_card.address);
			Menu_BrowserServers_CloseCard();
			S_LocalSound("misc/menu1.wav");
		} else {
			const sb_browser_row_t *row = Browser_FindServer(browser_view, &drawn_card.address);
			const char *gamedir = server_card.result.reply == SB_REPLIED ? server_card.result.info.gamedir :
			                      row ? row->info.gamedir : "";

			Browser_JoinServer(drawn_card.address, observe, direct, gamedir);
		}
	} else if (server_card.tab != SB_CARD_SOURCES && !proxies) {
		size_t positions = drawn_card.count - min(drawn_card.visible, drawn_card.count) + 1;

		Browser_MoveCursor(key, positions, &server_card.first, false);
	}
	return true;
}

static int Servers_Key(int key, wchar unichar, CTab_t *tab, CTabPage_t *page)
{
	const netadr_t *address;
	size_t previous, i;

	if (Browser_AddressEditKey(key, unichar, SBPG_SERVERS))
		return true;
	if (keydown[K_ALT] || keydown[K_CTRL]) {
		for (i = 0; i < SB_COL_COUNT; ++i) {
			if (key != server_columns[i].key)
				continue;
			if (keydown[K_ALT])
				Browser_ToggleSort(&sb_sortservers, key);
			else if (server_columns[i].show)
				Cvar_Toggle(server_columns[i].show);
			return true;
		}
	}
	if (key == K_SPACE && (!server_search_active || keydown[K_CTRL] || keydown[K_ALT] || server_card.open)) {
		if (!server_card.open) {
			if (keydown[K_CTRL])
				SB_BackendRefresh(NULL);
			else
				SB_BackendRefreshStatus();
		}
		return true;
	}

	if (Browser_CardKey(key))
		return true;

	if (!server_card.open) {
		qbool join = key == 'j' || key == 'p';
		qbool observe = key == 'o' || key == 's';

		if (key == K_BACKSPACE && !server_search_active && SB_BackendCancelPending())
			return true;
		if (key == K_BACKSPACE || (key == 'f' && keydown[K_CTRL])) {
			server_search[0] = 0;
			server_search_active = key != K_BACKSPACE;
			++server_options_revision;
			return true;
		}
		if ((join || observe || key == 'r' || key == 'c' || key == 'v') && (keydown[K_CTRL] || keydown[K_ALT])) {
			const sb_browser_row_t *row;

			Browser_TakeView();
			row = Servers_FindVisibleServer(&drawn_server);
			if (row) {
				if (join || observe)
					Browser_JoinServer(row->address, observe, false, row->info.gamedir);
				else if (key == 'r')
					SB_BackendRefreshRowStatus(&row->address);
				else
					Browser_ShareServer(row->address, row->info.hostname, key);
			}
			return true;
		}
		if (key >= ' ' && key <= '}' && !keydown[K_CTRL] && !keydown[K_ALT]) {
			size_t length = strlen(server_search);

			if (length + 1 < sizeof(server_search)) {
				server_search[length] = key;
				server_search[length + 1] = 0;
				++server_options_revision;
			}
			server_search_active = true;
			return true;
		}
	}

	Browser_TakeView();
	if (key == K_ENTER) {
		Servers_OpenVisibleCard(drawn_server);
		return true;
	}
	if (!browser_view || !server_order.count || server_order.rows_revision != browser_view->rows_revision) {
		size_t unused = 0;
		return Browser_MoveCursor(key, 0, &unused, false);
	}
	Servers_UpdateCursor();
	previous = server_cursor;
	if (!Browser_MoveCursor(key, server_order.count, &server_cursor, server_card.open))
		return false;
	address = &browser_view->rows[server_order.rows[server_cursor].index].address;
	if (!Servers_FindVisibleServer(address)) {
		server_cursor = previous;
		return true;
	}
	if (!server_card.open && (key == K_MWHEELUP || key == K_MWHEELDOWN))
		Browser_MoveCursor(key, server_order.count, &first_server, false);
	server_selection = *address;
	if (server_card.open && previous != server_cursor)
		Servers_OpenCard(server_selection);
	return true;
}

static const sb_player_t *Players_At(const sb_player_index_t *index)
{
	return &browser_view->rows[index->server].roster->players[index->player];
}

static int Players_CompareNames(const char *a, const char *b)
{
	char left[sizeof(((sb_player_t *)0)->name)], right[sizeof(left)];

	strlcpy(left, a, sizeof(left));
	strlcpy(right, b, sizeof(right));
	FunToSort(left);
	FunToSort(right);
	return strcmp(left, right);
}

static int Players_Compare(const void *left, const void *right)
{
	const sb_player_index_t *a = left;
	const sb_player_index_t *b = right;
	const sb_server_info_t *a_info = &browser_view->rows[a->server].info;
	const sb_server_info_t *b_info = &browser_view->rows[b->server].info;
	int address_order = (a->server > b->server) - (a->server < b->server);
	int ping_order = (a->ping > b->ping) - (a->ping < b->ping);
	const char *key;
	qbool descending = false;

	if ((a->ping == SB_ROUTE_RTT_UNKNOWN) != (b->ping == SB_ROUTE_RTT_UNKNOWN))
		return a->ping == SB_ROUTE_RTT_UNKNOWN ? 1 : -1;
	for (key = player_order.sort; *key; ++key) {
		int result;

		if (*key == '-') {
			descending = true;
			continue;
		}
		if (*key == '9')
			result = Players_CompareNames(Players_At(a)->name, Players_At(b)->name);
		else if (*key == '1')
			result = Players_CompareNames(a_info->hostname, b_info->hostname);
		else
			result = Browser_CompareServersBy(*key, a_info, b_info, address_order, ping_order);
		if (result)
			return descending ? -result : result;
		descending = false;
	}
	return address_order ? address_order : (a->player > b->player) - (a->player < b->player);
}

// A row can get a new roster while the order is still waiting for its next sort.
static const sb_player_t *Players_Current(const sb_roster_t *roster, const sb_player_index_t *index)
{
	size_t i;

	if (!roster)
		return NULL;
	if (index->player < roster->count && roster->players[index->player].userid == index->userid)
		return &roster->players[index->player];
	for (i = 0; i < roster->count; ++i) {
		if (roster->players[i].userid == index->userid)
			return &roster->players[i];
	}
	return NULL;
}

static void Players_UpdateCursor(void)
{
	size_t i;
	const sb_player_target_t *target = &player_order.selection;

	if (target->address.type != NA_INVALID && player_order.cursor < player_order.count) {
		const sb_player_index_t *index = &player_order.rows[player_order.cursor];

		if (target->userid == index->userid &&
		    !SB_CompareAddresses(&target->address, &browser_view->rows[index->server].address))
			return;
	}
	for (i = 0; target->address.type != NA_INVALID && i < player_order.count; ++i) {
		const sb_player_index_t *index = &player_order.rows[i];

		if (target->userid == index->userid &&
		    !SB_CompareAddresses(&target->address, &browser_view->rows[index->server].address)) {
			player_order.cursor = i;
			return;
		}
	}
	player_order.cursor = 0;
	player_order.selection.address.type = NA_INVALID;
}

static void Players_UpdateOrder(qbool immediate)
{
	size_t count = 0, i, j;
	qbool rows_changed, sort_changed;
	double now;

	if (!browser_view) {
		player_order.count = 0;
		return;
	}
	rows_changed = player_order.rows_revision != browser_view->rows_revision;
	sort_changed = strncmp(player_order.sort, sb_sortplayers.string, sizeof(player_order.sort) - 1) != 0;
	if (!rows_changed && !sort_changed && player_order.status_revision == browser_view->status_revision &&
	    player_order.ping_revision == browser_view->ping_revision) {
		Players_UpdateCursor();
		return;
	}
	now = Sys_DoubleTime();
	if (!immediate && !rows_changed && !sort_changed && browser_view->status == SB_POLLING && now < player_order.next_sort) {
		Players_UpdateCursor();
		return;
	}
	for (i = 0; i < browser_view->count; ++i) {
		const sb_roster_t *roster = browser_view->rows[i].roster;

		if (roster)
			count += roster->count;
	}
	if (count > player_order.capacity) {
		Q_free(player_order.rows);
		player_order.rows = Q_malloc(count * sizeof(*player_order.rows));
		player_order.capacity = count;
	}
	player_order.count = 0;
	for (i = 0; i < browser_view->count; ++i) {
		const sb_browser_row_t *row = &browser_view->rows[i];
		const sb_roster_t *roster = row->roster;
		uint32_t ping;

		if (!roster || !roster->count)
			continue;
		ping = row->reply == SB_REPLIED ? (uint32_t)row->rtt : SB_ROUTE_RTT_UNKNOWN;
		for (j = 0; j < roster->count; ++j)
			player_order.rows[player_order.count++] = (sb_player_index_t){ i, j, roster->players[j].userid, ping };
	}
	strlcpy(player_order.sort, sb_sortplayers.string, sizeof(player_order.sort));
	if (count > 1)
		qsort(player_order.rows, count, sizeof(*player_order.rows), Players_Compare);
	player_order.rows_revision = browser_view->rows_revision;
	player_order.status_revision = browser_view->status_revision;
	player_order.ping_revision = browser_view->ping_revision;
	player_order.next_sort = now + SB_SORT_INTERVAL;
	Players_UpdateCursor();
}

static const sb_browser_row_t *Players_FindTarget(const sb_player_target_t *target)
{
	const sb_browser_row_t *row = Browser_FindServer(browser_view, &target->address);
	size_t i;

	for (i = 0; row && row->roster && i < row->roster->count; ++i) {
		if (row->roster->players[i].userid == target->userid)
			return row;
	}
	return NULL;
}

static void Players_FormatServerDetails(char *text, size_t size)
{
	static const char separator[] = " \x85 ";
	const sb_player_index_t *index;
	const sb_browser_row_t *row;
	const sb_server_info_t *info;
	char players[24] = "";

	if (!sb_status.integer || !player_order.count)
		return;
	index = &player_order.rows[player_order.cursor];
	row = &browser_view->rows[index->server];
	if (!Players_Current(row->roster, index))
		return;

	info = &row->info;
	if (info->players >= 0)
		Servers_FormatPlayers(info, players, sizeof(players));
	snprintf(text, size, "%.8s%s%.8s%s%s%s",
	         info->gamedir, info->gamedir[0] && info->map[0] ? separator : "", info->map,
	         (info->gamedir[0] || info->map[0]) && players[0] ? separator : "",
	         players, players[0] ? " players" : "");
}

static void Players_Draw(int x, int y, int w, int h, CTab_t *tab, CTabPage_t *page)
{
	static const char *const shortcuts[] = {
		SB_HELP_KEY("Alt") " Find " SB_HELP_KEY("Enter") " Info " SB_HELP_KEY("Ins") " Locate",
	};
	int columns = max(0, w / 8), ping_column = columns - SB_PING_COLUMNS;
	int name_columns = max(0, ping_column / 2);
	int header_y = y, row_y, list_bottom = y + h;
	size_t i, visible;

	Browser_ClearDrawnTargets();
	drawn_rows.page = page->id;
	Browser_TakeView();
	if (browser_click.kind == SB_CLICK_PLAYER && !Players_FindTarget(&browser_click.row.player))
		Menu_BrowserServers_CancelClick();
	if (Browser_DrawAddressEdit(x, y, w, h))
		return;
	Players_UpdateOrder(false);
	if (!name_columns)
		return;
	if (server_card.open) {
		header_y = Browser_DrawCard(x, y, w, &list_bottom) + 4;
	} else {
		char details[64] = "";

		Players_FormatServerDetails(details, sizeof(details));
		list_bottom = Browser_DrawFooter(x, y + h, w, details, shortcuts, 1, 1);
		if (player_order.search[0] || !player_order.count) {
			list_bottom -= 8;
			Browser_TableHeader(x, list_bottom, columns * 8);
			UI_Print(x, list_bottom, va("%.*s", columns, player_order.search[0] ? player_order.search : "No players"), false);
		}
	}
	row_y = header_y + 8;
	Browser_TableHeader(x, header_y, columns * 8);
	UI_Print(x, header_y, va("%.*s", name_columns, "Player"), true);
	UI_Print(x + name_columns * 8, header_y, va("%.*s", ping_column - name_columns, "Server"), true);
	UI_Print(x + ping_column * 8, header_y, "Ping", true);
	visible = max(0, (list_bottom - row_y) / 8);
	player_order.first = min(player_order.first, player_order.cursor);
	player_order.first = min(player_order.first, player_order.count - min(player_order.count, visible));
	if (visible && player_order.cursor - player_order.first >= visible)
		player_order.first = player_order.cursor - visible + 1;
	drawn_rows.top = row_y - y;
	drawn_rows.width = columns * 8;
	for (i = player_order.first; i < player_order.count && i - player_order.first < visible; ++i) {
		const sb_player_index_t *index = &player_order.rows[i];
		const sb_browser_row_t *row = &browser_view->rows[index->server];
		const sb_player_t *player = Players_Current(row->roster, index);
		sb_player_target_t target = { row->address, index->userid };
		char name[sizeof(player->name) + sizeof("[S] ")];

		if (!player)
			continue;
		drawn_rows.items[drawn_rows.count++].player = target;
		if (i == player_order.cursor) {
			drawn_player = target;
			CTab_SetSeparatorRightLabel(tab, va("%" PRIu64 "/%" PRIu64, (uint64_t)i + 1, (uint64_t)player_order.count));
		}
		Browser_TableRow(x, row_y, columns * 8, i, i == player_order.cursor, name_columns - 1);
		snprintf(name, sizeof(name), "%s%s", player->spectator ? "[S] " : "", player->name);
		UI_Print(x, row_y, va("%.*s", name_columns - 1, name), false);
		UI_Print(x + name_columns * 8, row_y, va("%.*s", ping_column - name_columns - 1,
		         row->info.hostname[0] ? row->info.hostname : NET_AdrToString(row->address)), false);
		UI_Print(x + ping_column * 8, row_y, index->ping == SB_ROUTE_RTT_UNKNOWN ? "-" :
		         index->ping > 9999 ? "10k+" :
		         va("&c%s%4u&r", Servers_PingColor(index->ping), (unsigned)index->ping), false);
		row_y += 8;
	}
}

static void Players_Activate(sb_player_target_t target, int key, CTab_t *tab)
{
	const sb_browser_row_t *row;

	Browser_TakeView();
	row = Players_FindTarget(&target);
	if (!row)
		return;
	player_order.selection = target;
	if (key == K_ENTER)
		Browser_OpenCard(SBPG_PLAYERS, target.address);
	else if (key == K_INS) {
		server_selection.type = NA_INVALID;
		if (Servers_FindVisibleServer(&target.address))
			server_selection = target.address;
		CTab_SetCurrentId(tab, SBPG_SERVERS);
	} else if (key == 'c' || key == 'v') {
		Browser_ShareServer(row->address, row->info.hostname, key);
	} else {
		Browser_JoinServer(target.address, key == 'o' || key == 's', false, row->info.gamedir);
	}
}

static int Players_Key(int key, wchar unichar, CTab_t *tab, CTabPage_t *page)
{
	if (Browser_AddressEditKey(key, unichar, SBPG_PLAYERS))
		return true;
	if (Browser_CardKey(key))
		return true;
	if (key == K_MWHEELUP || key == K_MWHEELDOWN)
		key = key == K_MWHEELUP ? K_UPARROW : K_DOWNARROW;
	if (key == K_SPACE && (!player_order.search[0] || keydown[K_CTRL])) {
		if (keydown[K_CTRL])
			SB_BackendRefresh(NULL);
		else
			SB_BackendRefreshStatus();
		return true;
	}
	if (key == K_BACKSPACE) {
		if (player_order.search[0])
			player_order.search[0] = 0;
		else
			SB_BackendCancelPending();
		return true;
	}
	if (key >= ' ' && key <= '}' && !keydown[K_CTRL] && (keydown[K_ALT] || player_order.search[0])) {
		size_t i, length = strlen(player_order.search);

		if (length + 1 < sizeof(player_order.search)) {
			player_order.search[length] = tolower(key);
			player_order.search[length + 1] = 0;
		}
		Browser_TakeView();
		Players_UpdateOrder(true);
		for (i = 0; i < player_order.count; ++i) {
			size_t position = (player_order.cursor + i) % player_order.count;
			const sb_player_index_t *index = &player_order.rows[position];
			const sb_player_t *player = Players_At(index);

			char name[sizeof(player->name)];

			strlcpy(name, player->name, sizeof(name));
			FunToSort(name);
			if (strstr(name, player_order.search)) {
				player_order.cursor = position;
				player_order.selection = (sb_player_target_t){ browser_view->rows[index->server].address, player->userid };
				break;
			}
		}
		return true;
	}
	if (key >= '1' && key <= '9') {
		Browser_ToggleSort(&sb_sortplayers, key);
		return true;
	}
	if (key == K_ENTER || key == K_INS || key == 'j' || key == 'p' || key == 'o' || key == 's' || key == 'c' || key == 'v') {
		Players_Activate(drawn_player, key, tab);
		return true;
	}
	Browser_TakeView();
	Players_UpdateOrder(true);
	if (!Browser_MoveCursor(key, player_order.count, &player_order.cursor, false))
		return false;
	if (player_order.count) {
		const sb_player_index_t *index = &player_order.rows[player_order.cursor];

		player_order.selection = (sb_player_target_t){ browser_view->rows[index->server].address, Players_At(index)->userid };
	}
	return true;
}

static qbool Browser_CardMouseEvent(const mouse_state_t *ms)
{
	qbool captured = browser_click.kind == SB_CLICK_CARD_TAB || browser_click.kind == SB_CLICK_CARD_SOURCE ||
	                 browser_click.kind == SB_CLICK_CARD_SORT || browser_click.kind == SB_CLICK_CARD_PROXY;
	qbool inside = Browser_CardMatchesDraw() && ms->x >= drawn_card.left && ms->x < drawn_card.right &&
	               ms->y >= drawn_card.top && ms->y < drawn_card.bottom;

	if (inside && (ms->button_down == K_MWHEELUP || ms->button_down == K_MWHEELDOWN))
		return Browser_CardKey(ms->button_down);
	if (ms->button_down == 1 && inside) {
		int i, column = Browser_CardSortAt(ms->x, ms->y);

		if (column >= 0) {
			int width = column == SB_CARD_FRAG_COLUMN ? drawn_card.frag_width + 1 : SB_CARD_SORT_WIDTH;

			browser_click.kind = SB_CLICK_CARD_SORT;
			browser_click.card_id = drawn_card.id;
			browser_click.column = column;
			browser_click.left = drawn_card.left + (column + 1) * LETTERWIDTH;
			browser_click.right = browser_click.left + width * LETTERWIDTH;
			browser_click.y = drawn_card.players_header_y;
			return true;
		}
		for (i = 0; i < SB_CARD_TAB_COUNT; ++i) {
			if (!Browser_CardTabContains(i, ms->x, ms->y))
				continue;
			browser_click.kind = SB_CLICK_CARD_TAB;
			browser_click.card_id = drawn_card.id;
			browser_click.column = i;
			browser_click.left = drawn_card.tab_left[i];
			browser_click.right = drawn_card.tab_right[i];
			browser_click.y = drawn_card.tabs_y;
			return true;
		}
		if (drawn_card.tab == SB_CARD_PROXIES && ms->y >= drawn_card.rows_y &&
		    ms->y < drawn_card.rows_y + drawn_card.hop_count * 8) {
			int row = (ms->y - drawn_card.rows_y) / 8;

			browser_click.kind = SB_CLICK_CARD_PROXY;
			browser_click.card_id = drawn_card.id;
			browser_click.route_id = drawn_card.route_id;
			browser_click.hop = drawn_card.first_hop + row;
			browser_click.left = drawn_card.left;
			browser_click.right = drawn_card.right;
			browser_click.y = drawn_card.rows_y + row * 8;
		}
		if (drawn_card.tab == SB_CARD_SOURCES && ms->y >= drawn_card.rows_y &&
		    ms->y < drawn_card.rows_y + drawn_card.source_count * 8) {
			int row = (ms->y - drawn_card.rows_y) / 8;

			browser_click.kind = SB_CLICK_CARD_SOURCE;
			browser_click.card_id = drawn_card.id;
			browser_click.source_id = drawn_card.sources[row];
			browser_click.left = drawn_card.left;
			browser_click.right = drawn_card.right;
			browser_click.y = drawn_card.rows_y + row * 8;
		}
	}
	if (ms->button_up == 1 && captured && inside && browser_click.card_id == drawn_card.id &&
	    ms->x >= browser_click.left && ms->x < browser_click.right &&
	    ms->y >= browser_click.y && ms->y < browser_click.y + 8) {
		if (browser_click.kind == SB_CLICK_CARD_TAB) {
			Browser_CardSelectTab(browser_click.column);
		} else if (browser_click.kind == SB_CLICK_CARD_PROXY) {
			Browser_TakeView();
			if (Browser_CardMatchesDraw() && drawn_card.route_id == browser_click.route_id &&
			    browser_click.y >= drawn_card.rows_y && browser_click.y < drawn_card.rows_y + drawn_card.hop_count * 8 &&
			    browser_click.hop == drawn_card.first_hop + (browser_click.y - drawn_card.rows_y) / 8)
				Browser_ToggleCardHop(browser_click.route_id, browser_click.hop);
		} else if (browser_click.kind == SB_CLICK_CARD_SORT) {
			if (Browser_CardSortAt(ms->x, ms->y) == browser_click.column) {
				sb_card_player_sort_t sort = Browser_CardPlayerSort();

				if (browser_click.column != SB_CARD_FRAG_COLUMN)
					server_card.player_sort = sort == SB_CARD_SORT_TEAM_DESC ? SB_CARD_SORT_TEAM_ASC : SB_CARD_SORT_TEAM_DESC;
				else
					server_card.player_sort = sort == SB_CARD_SORT_FRAGS_DESC ? SB_CARD_SORT_FRAGS_ASC : SB_CARD_SORT_FRAGS_DESC;
				server_card.first = 0;
			}
		} else {
			size_t i;

			Browser_TakeView();
			for (i = 0; Browser_CardMatchesDraw() && i < browser_view->source_count; ++i) {
				if (browser_view->sources[i].id == browser_click.source_id) {
					server_card.source = browser_click.source_id;
					drawn_card.selected_source = 0;
					server_card.source_error = false;
					break;
				}
			}
		}
	}
	return captured || inside;
}

static int Servers_ColumnAt(int x)
{
	int column;

	for (column = 0; column < SB_COL_COUNT; ++column) {
		int left = server_header.x[column];

		if (x >= left && x < left + server_header.width[column] * 8)
			return column;
	}
	return -1;
}

static qbool Browser_RowMouseEvent(const mouse_state_t *ms, sb_click_kind_t kind)
{
	int page = kind == SB_CLICK_SERVER ? SBPG_SERVERS : SBPG_PLAYERS;
	qbool captured = browser_click.kind == kind || (kind == SB_CLICK_SERVER && browser_click.kind == SB_CLICK_COLUMN);

	if (address_edit.open)
		return true;
	// Give a captured list row priority when releasing over the card.
	if (!(captured && ms->button_up == 1) && Browser_CardMouseEvent(ms))
		return true;
	if (drawn_rows.page != page)
		return false;
	if (ms->button_down == 1) {
		size_t row;

		if (kind == SB_CLICK_SERVER && server_header.y >= 0 && ms->y >= server_header.y && ms->y < server_header.y + 8) {
			int column = Servers_ColumnAt(ms->x);

			if (column >= 0) {
				browser_click.kind = SB_CLICK_COLUMN;
				browser_click.column = column;
				browser_click.left = server_header.x[column];
				browser_click.right = browser_click.left + server_header.width[column] * 8;
				browser_click.y = server_header.y;
				return true;
			}
		}
		if (ms->x < 0 || ms->x >= drawn_rows.width || ms->y < drawn_rows.top ||
		    ms->y >= drawn_rows.top + drawn_rows.count * 8)
			return false;
		row = (size_t)(ms->y - drawn_rows.top) / 8;
		browser_click.kind = kind;
		browser_click.row = drawn_rows.items[row];
		browser_click.left = 0;
		browser_click.right = drawn_rows.width;
		browser_click.y = drawn_rows.top + Browser_RowOffset(row);
		return true;
	}
	if (ms->button_up != 1 || !captured ||
	    ms->x < browser_click.left || ms->x >= browser_click.right || ms->y < browser_click.y || ms->y >= browser_click.y + 8)
		return false;

	if (browser_click.kind == SB_CLICK_COLUMN) {
		Browser_ToggleSort(&sb_sortservers, server_columns[browser_click.column].key);
	} else if (kind == SB_CLICK_PLAYER) {
		Players_Activate(browser_click.row.player, K_ENTER, NULL);
	} else {
		Browser_TakeView();
		Servers_OpenVisibleCard(browser_click.row.address);
	}
	return true;
}

static qbool Servers_Mouse_Event(const mouse_state_t *ms)
{
	if (!server_card.open && !address_edit.open && drawn_rows.page == SBPG_SERVERS &&
	    !ms->buttons[1] && !ms->button_down && !ms->button_up &&
	    (ms->x != ms->x_old || ms->y != ms->y_old)) {
		server_header.hovered = -1;
		if (server_header.y >= 0 && ms->y >= server_header.y && ms->y < server_header.y + 8)
			server_header.hovered = Servers_ColumnAt(ms->x);
		else if (ms->x >= 0 && ms->x < drawn_rows.width && ms->y >= drawn_rows.top &&
		         ms->y < drawn_rows.top + drawn_rows.count * 8) {
			size_t row = (size_t)(ms->y - drawn_rows.top) / 8;
			const netadr_t *address = &drawn_rows.items[row].address;

			if (Servers_FindVisibleServer(address))
				server_selection = *address;
		}
	}
	return Browser_RowMouseEvent(ms, SB_CLICK_SERVER);
}

void Menu_BrowserServers_ClearHover(void)
{
	server_header.hovered = -1;
}

static qbool Players_Mouse_Event(const mouse_state_t *ms)
{
	if (!server_card.open && !address_edit.open && drawn_rows.page == SBPG_PLAYERS && Browser_MouseMoved(ms) &&
	    ms->x >= 0 && ms->x < drawn_rows.width && ms->y >= drawn_rows.top && ms->y < drawn_rows.top + drawn_rows.count * 8) {
		size_t row = (size_t)(ms->y - drawn_rows.top) / 8;

		player_order.selection = drawn_player = drawn_rows.items[row].player;
		return true;
	}
	return Browser_RowMouseEvent(ms, SB_CLICK_PLAYER);
}

static qbool BrowserSettings_Mouse_Event(const mouse_state_t *ms)
{
	return Settings_Mouse_Event(&browser_options, ms);
}

static int BrowserSettings_Key(int key, wchar unichar, CTab_t *tab, CTabPage_t *page)
{
	return Settings_Key(&browser_options, key, unichar);
}

static void BrowserSettings_Draw(int x, int y, int w, int h, CTab_t *tab, CTabPage_t *page)
{
	Settings_Draw(x, y, w, h, &browser_options);
}

static const CTabPage_Handlers_t sb_servers_handlers = { .draw = Servers_Draw, .key = Servers_Key, .mousemove = Servers_Mouse_Event };
static const CTabPage_Handlers_t sb_players_handlers = { .draw = Players_Draw, .key = Players_Key, .mousemove = Players_Mouse_Event };
static const CTabPage_Handlers_t sb_settings_handlers = { .draw = BrowserSettings_Draw, .key = BrowserSettings_Key, .mousemove = BrowserSettings_Mouse_Event };

void Menu_BrowserServers_Init(qbool available, const sb_browser_view_t *(*update_view)(void))
{
	cvar_t *options[] = {
		&sb_hideempty, &sb_hidenotempty, &sb_hidefull, &sb_hidedead, &sb_hidehighping, &sb_pinglimit,
		&sb_showproxies, &sb_sortservers, &sb_status, &sb_showhelp, &sb_showaddress, &sb_showping, &sb_showmap, &sb_showplayers,
		&sb_liveupdate, &sb_autohide, &sb_showgamedir, &sb_showfraglimit, &sb_showtimelimit, &sb_sortplayers, &sb_info_filter,
	};
	size_t i;

	Cvar_SetCurrentGroup(CVAR_GROUP_SERVER_BROWSER);
	for (i = 0; i < sizeof(options) / sizeof(options[0]); ++i)
		Cvar_Register(options[i]);
	Cvar_ResetCurrentGroup();

	browser_available = available;
	take_view = update_view;
	Settings_Page_Init(browser_options, browser_options_arr);
	browser_options.compact_help = &sb_showhelp;
}

const CTabPage_Handlers_t *Menu_BrowserServers_Handlers(int page)
{
	switch (page) {
		case SBPG_SERVERS: return &sb_servers_handlers;
		case SBPG_PLAYERS: return &sb_players_handlers;
		case SBPG_OPTIONS: return &sb_settings_handlers;
	}
	return NULL;
}

void Menu_BrowserServers_CancelClick(void)
{
	browser_click.kind = SB_CLICK_NONE;
	browser_options.scrollbar->mouselocked = false;
}

void Menu_BrowserServers_ResetInput(void)
{
	server_header.hovered = -1;
	Menu_BrowserServers_CloseAddressEdit();
	Browser_ClearDrawnTargets();
	Menu_BrowserServers_CancelClick();
}

void Menu_BrowserServers_Shutdown(void)
{
	Menu_BrowserServers_CloseCard();
	SB_InfoFilterFree(server_info_filter);
	server_info_filter = NULL;
	browser_view = NULL;
	Q_free(server_order.rows);
	Q_free(player_order.rows);
	memset(&server_order, 0, sizeof(server_order));
	memset(&player_order, 0, sizeof(player_order));
	Settings_Shutdown(&browser_options);
}
