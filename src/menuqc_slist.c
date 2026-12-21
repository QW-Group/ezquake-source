/*
menuqc_slist.c -- the server list builtins of menu.dat

The servers are the built-in browser's: the refresh is its own, and its sources
decide which servers there are. The masks, the sort and the view are the
module's alone. None of this is offered to csprogs.dat.
*/

#include "quakedef.h"
#include "sb_backend.h"
#include "sb_list.h"
#include "sb_serverinfo.h"
#include "sbar.h"
#include "pr1vm.h"
#include "csqc_vm.h"
#include "menuqc.h"

// The keys of the server list builtins.
enum {
	MENUQC_SLKEY_PING,
	MENUQC_SLKEY_MAP,
	MENUQC_SLKEY_NAME,
	MENUQC_SLKEY_ADDRESS,
	MENUQC_SLKEY_NUMPLAYERS,
	MENUQC_SLKEY_MAXPLAYERS,
	MENUQC_SLKEY_GAMEDIR,
	MENUQC_SLKEY_FREEPLAYERS,
	MENUQC_SLKEY_BASEGAME,
	MENUQC_SLKEY_FLAGS,
	MENUQC_SLKEY_TIMELIMIT,
	MENUQC_SLKEY_FRAGLIMIT,
	MENUQC_SLKEY_MOD,
	MENUQC_SLKEY_PROTOCOL,
	MENUQC_SLKEY_NUMBOTS,
	MENUQC_SLKEY_NUMSPECTATORS,
	MENUQC_SLKEY_NUMHUMANS,
	MENUQC_SLKEY_QCSTATUS,
	MENUQC_SLKEY_CATEGORY,
	MENUQC_SLKEY_ISFAVORITE,
	MENUQC_SLKEY_ISLOCAL,
	MENUQC_SLKEY_ISPROXY,
	MENUQC_SLKEY_SERVERINFO,
	MENUQC_SLKEY_TOOMANY,
	MENUQC_SLKEY_PLAYER0
};

// One key for each of 255 player slots, then the custom keys.
#define MENUQC_SLIST_PLAYERS 255
#define MENUQC_SLKEY_CUSTOM (MENUQC_SLKEY_PLAYER0 + MENUQC_SLIST_PLAYERS)

enum {
	MENUQC_SLTEST_CONTAINS,
	MENUQC_SLTEST_NOTCONTAIN,
	MENUQC_SLTEST_LESSEQUAL,
	MENUQC_SLTEST_LESS,
	MENUQC_SLTEST_EQUAL,
	MENUQC_SLTEST_GREATER,
	MENUQC_SLTEST_GREATEREQUAL,
	MENUQC_SLTEST_NOTEQUAL,
	MENUQC_SLTEST_STARTSWITH,
	MENUQC_SLTEST_NOTSTARTSWITH
};

// gethostcachevalue
enum {
	MENUQC_SLIST_VIEWCOUNT,
	MENUQC_SLIST_TOTALCOUNT,
	MENUQC_SLIST_MASTERQUERYCOUNT,
	MENUQC_SLIST_MASTERREPLYCOUNT,
	MENUQC_SLIST_SERVERQUERYCOUNT,
	MENUQC_SLIST_SERVERREPLYCOUNT,
	MENUQC_SLIST_SORTFIELD,
	MENUQC_SLIST_SORTDESCENDING
};

// Every server here answered a QuakeWorld status query.
#define MENUQC_SS_QUAKEWORLD 1
// The bits of the flags key.
#define MENUQC_SS_FTESERVER 16
#define MENUQC_SS_PROXY 256
#define MENUQC_SS_RELAY 512

#define MENUQC_PING_DEAD 0xffff
#define MENUQC_PING_MAX 0xfffd

#define MENUQC_SLIST_MASKS 8
#define MENUQC_SLIST_OR 512
#define MENUQC_SLIST_CUSTOMKEYS 64
#define MENUQC_SLIST_KEYNAME 256

// Our limits: a mask string and a key's text hold more than any server reply the browser accepts.
#define MENUQC_SLIST_TEXT 8192

// A server's summary. Its texts have room for what the browser keeps in sb_server_info_t.
typedef struct {
	char name[80];
	char map[32];
	char gamedir[16];
	char modname[16];
	char qcstatus[128];
	int special;
	int protocol;
	int players, maxplayers;
	int numspectators, numhumans, numbots;
	int ping;
	int tl, fl;
} menuqc_slist_info_t;

typedef struct {
	netadr_t adr;
	size_t order; // the browser's row when the view was made
	// The browser's revisions when info was read.
	uint64_t rows_revision, ping_revision, status_revision;
	menuqc_slist_info_t info;
} menuqc_slist_entry_t;

typedef struct {
	int field, op;
	qbool either; // passes when it or the masks before it pass
	int operandi;
	char operands[MENUQC_SLIST_TEXT];
} menuqc_slist_mask_t;

static menuqc_slist_entry_t *menuqc_slist_view;
static size_t menuqc_slist_viewcount;
static size_t menuqc_slist_viewsize; // entries allocated

// A purge hides the servers whose last answer came no later than this.
static double menuqc_slist_purged;

static menuqc_slist_mask_t menuqc_slist_masks[MENUQC_SLIST_MASKS];
static int menuqc_slist_nummasks;
static int menuqc_slist_sortfield;
static qbool menuqc_slist_descending;
static char menuqc_slist_keys[MENUQC_SLIST_CUSTOMKEYS][MENUQC_SLIST_KEYNAME];
static int menuqc_slist_numkeys;

static char menuqc_slist_text[MENUQC_SLIST_TEXT];

static const char *MenuQC_SlistValue(const sb_browser_row_t *sv, const char *key, char *out, size_t size)
{
	size_t length = 0;
	const char *value = SB_ServerInfoValue(sv->serverinfo, key, &length);

	out[0] = 0;
	if (value) {
		strlcpy(out, value, min(length + 1, size));
	}
	return out;
}

static qbool MenuQC_SlistCompareInt(int a, int b, int op)
{
	switch (op) {
		case MENUQC_SLTEST_CONTAINS: return (a & b) != 0;
		case MENUQC_SLTEST_NOTCONTAIN: return !(a & b);
		case MENUQC_SLTEST_LESSEQUAL: return a <= b;
		case MENUQC_SLTEST_LESS: return a < b;
		case MENUQC_SLTEST_STARTSWITH:
		case MENUQC_SLTEST_EQUAL: return a == b;
		case MENUQC_SLTEST_GREATER: return a > b;
		case MENUQC_SLTEST_GREATEREQUAL: return a >= b;
		case MENUQC_SLTEST_NOTSTARTSWITH:
		case MENUQC_SLTEST_NOTEQUAL: return a != b;
	}
	return false;
}

static qbool MenuQC_SlistCompareString(const char *a, const char *b, int op)
{
	switch (op) {
		case MENUQC_SLTEST_STARTSWITH: return !strncasecmp(a, b, strlen(b));
		case MENUQC_SLTEST_NOTSTARTSWITH: return strncasecmp(a, b, strlen(b)) != 0;
		case MENUQC_SLTEST_CONTAINS: return strstri(a, b) != NULL;
		case MENUQC_SLTEST_NOTCONTAIN: return !strstri(a, b);
		case MENUQC_SLTEST_LESSEQUAL: return strcasecmp(a, b) <= 0;
		case MENUQC_SLTEST_LESS: return strcasecmp(a, b) < 0;
		case MENUQC_SLTEST_EQUAL: return !strcasecmp(a, b);
		case MENUQC_SLTEST_GREATER: return strcasecmp(a, b) > 0;
		case MENUQC_SLTEST_GREATEREQUAL: return strcasecmp(a, b) >= 0;
		case MENUQC_SLTEST_NOTEQUAL: return strcasecmp(a, b) != 0;
	}
	return false;
}

// The address as text, without a port when it is 0.
static void MenuQC_SlistAddress(const netadr_t *adr, char *out, size_t size)
{
	strlcpy(out, adr->port ? NET_AdrToString(*adr) : NET_BaseAdrToString(*adr), size);
}

enum {
	MENUQC_PLAYER_HUMAN,
	MENUQC_PLAYER_SPECTATOR,
	MENUQC_PLAYER_BOT,
	MENUQC_PLAYER_OTHER // a bot that counts as a player only
};

// A spectator's line has a negative ping, or a ping of 0 and -9999 frags.
static qbool MenuQC_SlistSpectator(const sb_player_t *p)
{
	return p->ping < 0 || (p->spectator && p->frags == -9999);
}

static int MenuQC_SlistPlayerKind(const sb_player_t *p)
{
	if (!strncmp(p->name, "WallFly", 7) || !strcmp(p->name, "[ServeMe]")) {
		return MENUQC_PLAYER_OTHER;
	}
	if (p->ping == 807 || !strncmp(p->name, "BOT:", 4)) {
		return MENUQC_PLAYER_BOT;
	}
	return MenuQC_SlistSpectator(p) ? MENUQC_PLAYER_SPECTATOR : MENUQC_PLAYER_HUMAN;
}

// The order of the player keys: each player moves up past those with fewer frags, and a human past all others.
static int MenuQC_SlistSortPlayers(const sb_roster_t *roster, unsigned char order[MENUQC_SLIST_PLAYERS])
{
	const sb_player_t *p, *above;
	int count = (int)min(roster->count, MENUQC_SLIST_PLAYERS);
	int i, j, kind, kind_above;

	for (i = 0; i < count; i++) {
		p = &roster->players[i];
		kind = MenuQC_SlistPlayerKind(p);
		for (j = i; j > 0; j--) {
			above = &roster->players[order[j - 1]];
			kind_above = MenuQC_SlistPlayerKind(above);
			if (p->frags <= above->frags && (kind != MENUQC_PLAYER_HUMAN || kind_above == MENUQC_PLAYER_HUMAN)) {
				break;
			}
			order[j] = order[j - 1];
		}
		order[j] = (unsigned char)i;
	}
	return count;
}

static const sb_player_t *MenuQC_SlistPlayerAt(const sb_browser_row_t *sv, unsigned int index)
{
	unsigned char order[MENUQC_SLIST_PLAYERS];

	if (!sv->roster || index >= (unsigned int)MenuQC_SlistSortPlayers(sv->roster, order)) {
		return NULL;
	}
	return &sv->roster->players[order[index]];
}

static void MenuQC_SlistCountPlayers(const sb_browser_row_t *sv, menuqc_slist_info_t *info)
{
	int players = 0, humans = 0, spectators = 0, bots = 0;
	char value[32];
	size_t i;

	if (sv->roster && sv->roster->count) {
		for (i = 0; i < sv->roster->count; i++) {
			players++;
			switch (MenuQC_SlistPlayerKind(&sv->roster->players[i])) {
				case MENUQC_PLAYER_BOT: bots++; break;
				case MENUQC_PLAYER_SPECTATOR: spectators++; break;
				case MENUQC_PLAYER_HUMAN: humans++; break;
			}
		}
	}
	else if (sv->info.players > 0 || sv->info.spectators > 0) {
		// The browser counted the players and had no room for their names.
		humans = max(sv->info.players, 0);
		spectators = max(sv->info.spectators, 0);
		players = humans + spectators;
	}
	else {
		players = humans = max(atoi(MenuQC_SlistValue(sv, "clients", value, sizeof(value))), 0);
	}
	if (!bots) {
		bots = atoi(MenuQC_SlistValue(sv, "bots", value, sizeof(value)));
		bots = bound(0, bots, players);
		humans = max(humans - bots, 0);
	}
	// A module reads the players by these keys, and the custom keys come right after them.
	info->players = min(players, MENUQC_SLIST_PLAYERS);
	info->numhumans = humans;
	info->numspectators = spectators;
	info->numbots = bots;
}

static void MenuQC_SlistReadInfo(const sb_browser_row_t *sv, menuqc_slist_info_t *info)
{
	char version[32], value[32];
	int number;

	memset(info, 0, sizeof(*info));
	if (!*MenuQC_SlistValue(sv, "hostname", info->name, sizeof(info->name))) {
		MenuQC_SlistValue(sv, "sv_hostname", info->name, sizeof(info->name));
	}
	MenuQC_SlistValue(sv, "*version", version, sizeof(version));
	if (!strcmp(MenuQC_SlistValue(sv, "*distrib", value, sizeof(value)), "FTE") || !strncmp(version, "FTE", 3)) {
		info->special |= MENUQC_SS_FTESERVER;
	}
	info->protocol = atoi(MenuQC_SlistValue(sv, "protocol", value, sizeof(value)));
	number = atoi(MenuQC_SlistValue(sv, "maxclients", value, sizeof(value)));
	if (!number) {
		number = atoi(MenuQC_SlistValue(sv, "sv_maxclients", value, sizeof(value)));
	}
	info->maxplayers = max(number, 0);
	info->tl = atoi(MenuQC_SlistValue(sv, "timelimit", value, sizeof(value)));
	info->fl = atoi(MenuQC_SlistValue(sv, "fraglimit", value, sizeof(value)));

	if (*MenuQC_SlistValue(sv, "*qtv", value, sizeof(value)) || *MenuQC_SlistValue(sv, "*QTV", value, sizeof(value))) {
		info->special |= MENUQC_SS_PROXY | MENUQC_SS_FTESERVER;
	}
	else if (!strcmp(MenuQC_SlistValue(sv, "*progs", value, sizeof(value)), "666") && !strcmp(version, "2.91")) {
		info->special |= MENUQC_SS_PROXY;
	}
	else if (!strncmp(version, "qwfwd", 5)) {
		info->special |= MENUQC_SS_PROXY | MENUQC_SS_RELAY;
	}
	else if (!strncasecmp(version, "qtv ", 4)) {
		info->special |= MENUQC_SS_PROXY;
	}

	if (!*MenuQC_SlistValue(sv, "map", info->map, sizeof(info->map))) {
		MenuQC_SlistValue(sv, "mapname", info->map, sizeof(info->map));
	}
	if (!*MenuQC_SlistValue(sv, "*gamedir", info->gamedir, sizeof(info->gamedir)) &&
		!*MenuQC_SlistValue(sv, "gamedir", info->gamedir, sizeof(info->gamedir))) {
		MenuQC_SlistValue(sv, "modname", info->gamedir, sizeof(info->gamedir));
	}
	MenuQC_SlistValue(sv, "qcstatus", info->qcstatus, sizeof(info->qcstatus));
	MenuQC_SlistValue(sv, "modname", info->modname, sizeof(info->modname));

	MenuQC_SlistCountPlayers(sv, info);
	info->ping = sv->reply != SB_REPLIED || sv->rtt < 0 ? MENUQC_PING_DEAD : min(sv->rtt, MENUQC_PING_MAX);
}

// Player colours past 13 are drawn as 13, so the palette index stops at row 13.
static float MenuQC_SlistColour(int colour, int channel)
{
	int index = bound(0, Sbar_ColorForMap(colour), 13 * 16 + 8);

	return host_basepal ? host_basepal[index * 3 + channel] / 255.0f : 0;
}

static void MenuQC_SlistPlayer(const sb_player_t *p, char *out, size_t size)
{
	snprintf(out, size, "%i %i %g %i \"%s\" \"%s\" '%g %g %g' '%g %g %g'", p->userid, p->frags, (double)(float)p->minutes,
		p->ping, p->name, p->skin,
		MenuQC_SlistColour(p->top, 0), MenuQC_SlistColour(p->top, 1), MenuQC_SlistColour(p->top, 2),
		MenuQC_SlistColour(p->bottom, 0), MenuQC_SlistColour(p->bottom, 1), MenuQC_SlistColour(p->bottom, 2));
}

static float MenuQC_SlistNumber(const menuqc_slist_entry_t *e, const sb_browser_row_t *sv, int key);

// A key as text; sv is the entry's row while the server has answered, else NULL.
static void MenuQC_SlistString(const menuqc_slist_entry_t *e, const sb_browser_row_t *sv, int key, char *out, size_t size)
{
	unsigned int k = (unsigned int)key;
	const sb_player_t *p;

	out[0] = 0;
	if (!e) {
		return;
	}
	if (k >= MENUQC_SLKEY_CUSTOM) {
		k -= MENUQC_SLKEY_CUSTOM;
		if (sv && k < (unsigned int)menuqc_slist_numkeys) {
			MenuQC_SlistValue(sv, menuqc_slist_keys[k], out, size);
		}
		return;
	}
	if (k >= MENUQC_SLKEY_PLAYER0) {
		if (sv && (p = MenuQC_SlistPlayerAt(sv, k - MENUQC_SLKEY_PLAYER0))) {
			MenuQC_SlistPlayer(p, out, size);
		}
		return;
	}
	switch (k) {
		case MENUQC_SLKEY_MAP: strlcpy(out, e->info.map, size); break;
		case MENUQC_SLKEY_NAME: strlcpy(out, e->info.name, size); break;
		case MENUQC_SLKEY_ADDRESS: MenuQC_SlistAddress(&e->adr, out, size); break;
		case MENUQC_SLKEY_GAMEDIR: strlcpy(out, e->info.gamedir, size); break;
		case MENUQC_SLKEY_MOD: strlcpy(out, e->info.modname, size); break;
		case MENUQC_SLKEY_QCSTATUS: strlcpy(out, e->info.qcstatus, size); break;
		case MENUQC_SLKEY_SERVERINFO:
			if (sv) {
				strlcpy(out, sv->serverinfo, size);
			}
			break;
		case MENUQC_SLKEY_TOOMANY: break;
		default: snprintf(out, size, "%f", MenuQC_SlistNumber(e, sv, key)); break;
	}
}

static float MenuQC_SlistNumber(const menuqc_slist_entry_t *e, const sb_browser_row_t *sv, int key)
{
	const menuqc_slist_info_t *info;

	if (!e) {
		return -1;
	}
	info = &e->info;
	switch (key) {
		case MENUQC_SLKEY_PING: return info->ping;
		case MENUQC_SLKEY_NUMPLAYERS: return info->players;
		case MENUQC_SLKEY_MAXPLAYERS: return info->maxplayers;
		case MENUQC_SLKEY_FREEPLAYERS: return info->maxplayers - info->players;
		case MENUQC_SLKEY_BASEGAME: return MENUQC_SS_QUAKEWORLD;
		case MENUQC_SLKEY_FLAGS: return info->special;
		case MENUQC_SLKEY_TIMELIMIT: return info->tl;
		case MENUQC_SLKEY_FRAGLIMIT: return info->fl;
		case MENUQC_SLKEY_PROTOCOL: return info->protocol;
		case MENUQC_SLKEY_NUMBOTS: return info->numbots;
		case MENUQC_SLKEY_NUMHUMANS: return info->numhumans;
		case MENUQC_SLKEY_NUMSPECTATORS: return info->numspectators;
		case MENUQC_SLKEY_ISPROXY: return (info->special & MENUQC_SS_PROXY) != 0;
		// No server here is a favourite, local or in a category.
		case MENUQC_SLKEY_ISFAVORITE:
		case MENUQC_SLKEY_ISLOCAL:
		case MENUQC_SLKEY_CATEGORY:
		case MENUQC_SLKEY_TOOMANY: return 0;
	}
	// The text keys, the players and the custom keys.
	MenuQC_SlistString(e, sv, key, menuqc_slist_text, sizeof(menuqc_slist_text));
	return atof(menuqc_slist_text);
}

static qbool MenuQC_SlistPassesMasks(const menuqc_slist_entry_t *e, const sb_browser_row_t *sv)
{
	const menuqc_slist_info_t *info = &e->info;
	const menuqc_slist_mask_t *m;
	qbool pass = true, res;
	int i;

	for (i = 0; i < menuqc_slist_nummasks; i++) {
		m = &menuqc_slist_masks[i];
		switch (m->field) {
			case MENUQC_SLKEY_PING: res = MenuQC_SlistCompareInt(info->ping, m->operandi, m->op); break;
			case MENUQC_SLKEY_NUMPLAYERS: res = MenuQC_SlistCompareInt(info->players, m->operandi, m->op); break;
			case MENUQC_SLKEY_MAXPLAYERS: res = MenuQC_SlistCompareInt(info->maxplayers, m->operandi, m->op); break;
			case MENUQC_SLKEY_FREEPLAYERS: res = MenuQC_SlistCompareInt(info->maxplayers - info->players, m->operandi, m->op); break;
			case MENUQC_SLKEY_NUMBOTS: res = MenuQC_SlistCompareInt(info->numbots, m->operandi, m->op); break;
			case MENUQC_SLKEY_NUMHUMANS: res = MenuQC_SlistCompareInt(info->numhumans, m->operandi, m->op); break;
			case MENUQC_SLKEY_NUMSPECTATORS: res = MenuQC_SlistCompareInt(info->numspectators, m->operandi, m->op); break;
			case MENUQC_SLKEY_TIMELIMIT: res = MenuQC_SlistCompareInt(info->tl, m->operandi, m->op); break;
			case MENUQC_SLKEY_FRAGLIMIT: res = MenuQC_SlistCompareInt(info->fl, m->operandi, m->op); break;
			case MENUQC_SLKEY_PROTOCOL: res = MenuQC_SlistCompareInt(info->protocol, m->operandi, m->op); break;
			case MENUQC_SLKEY_MAP: res = MenuQC_SlistCompareString(info->map, m->operands, m->op); break;
			case MENUQC_SLKEY_NAME: res = MenuQC_SlistCompareString(info->name, m->operands, m->op); break;
			case MENUQC_SLKEY_GAMEDIR: res = MenuQC_SlistCompareString(info->gamedir, m->operands, m->op); break;
			case MENUQC_SLKEY_BASEGAME: res = MenuQC_SlistCompareInt(MENUQC_SS_QUAKEWORLD, m->operandi, m->op); break;
			case MENUQC_SLKEY_FLAGS: res = MenuQC_SlistCompareInt(info->special, m->operandi, m->op); break;
			case MENUQC_SLKEY_MOD: res = MenuQC_SlistCompareString(info->modname, m->operands, m->op); break;
			case MENUQC_SLKEY_QCSTATUS: res = MenuQC_SlistCompareString(info->qcstatus, m->operands, m->op); break;
			case MENUQC_SLKEY_ISFAVORITE:
			case MENUQC_SLKEY_ISLOCAL:
			case MENUQC_SLKEY_CATEGORY: res = MenuQC_SlistCompareInt(0, m->operandi, m->op); break;
			// The flag bit itself, not 0 or 1 as the key reads.
			case MENUQC_SLKEY_ISPROXY: res = MenuQC_SlistCompareInt(info->special & MENUQC_SS_PROXY, m->operandi, m->op); break;
			default:
				MenuQC_SlistString(e, sv, m->field, menuqc_slist_text, sizeof(menuqc_slist_text));
				res = MenuQC_SlistCompareString(menuqc_slist_text, m->operands, m->op);
				break;
		}
		if (m->either) {
			pass |= res;
		}
		else {
			pass &= res;
		}
	}
	return pass;
}

// Below zero when a comes first in ascending order.
static int MenuQC_SlistCompareKey(const menuqc_slist_entry_t *a, const menuqc_slist_entry_t *b)
{
	const menuqc_slist_info_t *x = &a->info, *y = &b->info;
	int va, vb;

	switch (menuqc_slist_sortfield) {
		case MENUQC_SLKEY_ADDRESS:
			if (a->adr.type != b->adr.type) {
				return a->adr.type < b->adr.type ? -1 : 1;
			}
			if (a->adr.type == NA_IP) {
				return memcmp(a->adr.ip, b->adr.ip, sizeof(a->adr.ip));
			}
			if (a->adr.type == NA_IPV6) {
				return memcmp(a->adr.ip6, b->adr.ip6, sizeof(a->adr.ip6));
			}
			return 0;
		case MENUQC_SLKEY_NAME: return strcasecmp(x->name, y->name);
		case MENUQC_SLKEY_MAP: return strcasecmp(x->map, y->map);
		case MENUQC_SLKEY_GAMEDIR: return strcasecmp(x->gamedir, y->gamedir);
		case MENUQC_SLKEY_FLAGS:
			va = x->special;
			vb = y->special;
			break;
		case MENUQC_SLKEY_FRAGLIMIT:
			va = x->fl;
			vb = y->fl;
			break;
		case MENUQC_SLKEY_FREEPLAYERS:
			va = x->maxplayers - x->players;
			vb = y->maxplayers - y->players;
			break;
		case MENUQC_SLKEY_MAXPLAYERS:
			va = x->maxplayers;
			vb = y->maxplayers;
			break;
		case MENUQC_SLKEY_NUMPLAYERS:
			va = x->players;
			vb = y->players;
			break;
		case MENUQC_SLKEY_NUMHUMANS:
			va = x->numhumans;
			vb = y->numhumans;
			break;
		case MENUQC_SLKEY_NUMSPECTATORS:
			va = x->numspectators;
			vb = y->numspectators;
			break;
		case MENUQC_SLKEY_NUMBOTS:
			va = x->numbots;
			vb = y->numbots;
			break;
		case MENUQC_SLKEY_PING:
			va = x->ping;
			vb = y->ping;
			break;
		case MENUQC_SLKEY_TIMELIMIT:
			va = x->tl;
			vb = y->tl;
			break;
		case MENUQC_SLKEY_ISPROXY:
			va = x->special & MENUQC_SS_PROXY;
			vb = y->special & MENUQC_SS_PROXY;
			break;
		default:
			// The other keys don't sort, and basegame, islocal and isfavorite are the same for every server.
			return 0;
	}
	return va < vb ? -1 : va > vb;
}

// Equal keys keep the list's order, which a descending sort reverses.
static int MenuQC_SlistSortCompare(const void *pa, const void *pb)
{
	const menuqc_slist_entry_t *a = pa, *b = pb;
	int c = MenuQC_SlistCompareKey(a, b);

	if (!c) {
		c = a->order < b->order ? -1 : a->order > b->order;
	}
	return menuqc_slist_descending ? -c : c;
}

static qbool MenuQC_SlistAnswered(const sb_browser_row_t *sv)
{
	return sv->status_replied && sv->serverinfo && sv->status_completed_at > menuqc_slist_purged;
}

static void MenuQC_SlistReadEntry(menuqc_slist_entry_t *e, const sb_browser_view_t *view, const sb_browser_row_t *sv)
{
	MenuQC_SlistReadInfo(sv, &e->info);
	e->rows_revision = view->rows_revision;
	e->ping_revision = view->ping_revision;
	e->status_revision = view->status_revision;
}

// The view: the servers that answered and pass the masks, in the sort's order.
static void MenuQC_SlistResort(void)
{
	const sb_browser_view_t *view = SB_BackendUpdateView();
	menuqc_slist_entry_t *e;
	size_t i;

	menuqc_slist_viewcount = 0;
	if (!view || !view->count) {
		return;
	}
	if (view->count > menuqc_slist_viewsize) {
		menuqc_slist_view = Q_realloc(menuqc_slist_view, view->count * sizeof(*menuqc_slist_view));
		menuqc_slist_viewsize = view->count;
	}
	for (i = 0; i < view->count; i++) {
		if (!MenuQC_SlistAnswered(&view->rows[i])) {
			continue;
		}
		e = &menuqc_slist_view[menuqc_slist_viewcount];
		e->adr = view->rows[i].address;
		e->order = i;
		MenuQC_SlistReadEntry(e, view, &view->rows[i]);
		if (MenuQC_SlistPassesMasks(e, &view->rows[i])) {
			menuqc_slist_viewcount++;
		}
	}
	qsort(menuqc_slist_view, menuqc_slist_viewcount, sizeof(*menuqc_slist_view), MenuQC_SlistSortCompare);
}

static int MenuQC_SlistCompareRow(const void *adr, const void *row)
{
	return SB_CompareAddresses(adr, &((const sb_browser_row_t *)row)->address);
}

/*
 The entry's row while its server has an answer, with the entry's summary brought up to date.
 An entry keeps the summary it last read while its server has none.
 The row is valid until the next backend call.
*/
static const sb_browser_row_t *MenuQC_SlistServer(menuqc_slist_entry_t *e)
{
	const sb_browser_view_t *view;
	const sb_browser_row_t *sv;

	if (!e || !(view = SB_BackendUpdateView()) || !view->count) {
		return NULL;
	}
	// The rows are sorted by address.
	sv = bsearch(&e->adr, view->rows, view->count, sizeof(*view->rows), MenuQC_SlistCompareRow);
	if (!sv || !MenuQC_SlistAnswered(sv)) {
		return NULL;
	}
	if (e->rows_revision != view->rows_revision || e->ping_revision != view->ping_revision ||
		e->status_revision != view->status_revision) {
		MenuQC_SlistReadEntry(e, view, sv);
	}
	return sv;
}

static menuqc_slist_entry_t *MenuQC_SlistEntry(float index)
{
	if (index != index || index <= -1 || index >= menuqc_slist_viewcount) {
		return NULL;
	}
	return &menuqc_slist_view[(int)index];
}

/* float(float type) gethostcachevalue = #611 */
static void MenuQC_Gethostcachevalue(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const sb_browser_view_t *view;

	if (!vm) {
		return;
	}
	vm->globals[OFS_RETURN] = 0;
	switch (Q_ftoi(vm->globals[OFS_PARM0])) {
		case MENUQC_SLIST_VIEWCOUNT: vm->globals[OFS_RETURN] = menuqc_slist_viewcount; break;
		case MENUQC_SLIST_TOTALCOUNT:
			view = SB_BackendUpdateView();
			vm->globals[OFS_RETURN] = view ? view->count : 0;
			break;
		case MENUQC_SLIST_SORTFIELD: vm->globals[OFS_RETURN] = menuqc_slist_sortfield; break;
		case MENUQC_SLIST_SORTDESCENDING: vm->globals[OFS_RETURN] = menuqc_slist_descending; break;
	}
}

/* string(float fld, float hostnr) gethostcachestring = #612 */
static void MenuQC_Gethostcachestring(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_slist_entry_t *e;
	const sb_browser_row_t *sv;

	if (!vm) {
		return;
	}
	e = MenuQC_SlistEntry(vm->globals[OFS_PARM1]);
	sv = MenuQC_SlistServer(e);
	MenuQC_SlistString(e, sv, Q_ftoi(vm->globals[OFS_PARM0]), menuqc_slist_text, sizeof(menuqc_slist_text));
	CSQCVM_SetRetStr(menuqc_slist_text);
}

/* void() resethostcachemasks = #615 */
static void MenuQC_Resethostcachemasks(void)
{
	menuqc_slist_nummasks = 0;
}

static menuqc_slist_mask_t *MenuQC_SlistAddMask(pr1vm_t *vm)
{
	menuqc_slist_mask_t *m;

	if (menuqc_slist_nummasks == MENUQC_SLIST_MASKS) {
		MenuQC_LimitMessage("MenuQC: more than %d server list masks, the rest are ignored\n", MENUQC_SLIST_MASKS);
		return NULL;
	}
	m = &menuqc_slist_masks[menuqc_slist_nummasks++];
	m->either = (Q_ftoi(vm->globals[OFS_PARM0]) & MENUQC_SLIST_OR) != 0;
	m->field = Q_ftoi(vm->globals[OFS_PARM1]);
	m->op = Q_ftoi(vm->globals[OFS_PARM3]);
	m->operands[0] = 0;
	return m;
}

/* void(float mask, float fld, string str, float op) sethostcachemaskstring = #616 */
static void MenuQC_Sethostcachemaskstring(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_slist_mask_t *m;
	const char *s;

	if (!vm || !(m = MenuQC_SlistAddMask(vm))) {
		return;
	}
	if ((s = CSQCVM_Str(OFS_PARM2))) {
		strlcpy(m->operands, s, sizeof(m->operands));
	}
	m->operandi = Q_ftoi((float)atof(m->operands));
}

/* void(float mask, float fld, float num, float op) sethostcachemasknumber = #617 */
static void MenuQC_Sethostcachemasknumber(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_slist_mask_t *m;

	if (!vm || !(m = MenuQC_SlistAddMask(vm))) {
		return;
	}
	m->operandi = Q_ftoi(vm->globals[OFS_PARM2]);
}

/* void() resorthostcache = #618 */
static void MenuQC_Resorthostcache(void)
{
	MenuQC_SlistResort();
}

/* void(float fld, float descending) sethostcachesort = #619 */
static void MenuQC_Sethostcachesort(void)
{
	pr1vm_t *vm = CSQCVM_Active();

	if (!vm) {
		return;
	}
	menuqc_slist_sortfield = Q_ftoi(vm->globals[OFS_PARM0]);
	menuqc_slist_descending = (Q_ftoi(vm->globals[OFS_PARM1]) & 1) != 0;
}

/*
 void(optional float purge) refreshhostcache = #620
 The browser's full refresh, sources first, unless one is running.
 Purge empties the view at once and hides every server until it answers again;
 without it the view is re-sorted.
*/
static void MenuQC_Refreshhostcache(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const sb_browser_view_t *view;
	double answered = 0;
	qbool running, started;
	size_t i;

	if (!vm) {
		return;
	}
	view = SB_BackendUpdateView();
	// An idle browser may be reading its cached lists, which is no refresh.
	running = view && view->status != SB_IDLE &&
		(view->source_pending || view->status == SB_POLLING || SB_BackendRoutePending());
	for (i = 0; view && i < view->count; i++) {
		answered = max(answered, view->rows[i].status_completed_at);
	}
	started = !running && SB_BackendRefreshCommand(NULL);
	if (vm->argc >= 1 && Q_ftoi(vm->globals[OFS_PARM0])) {
		if (started) {
			menuqc_slist_purged = answered;
		}
		menuqc_slist_viewcount = 0;
	}
	else {
		MenuQC_SlistResort();
	}
}

/* float(float fld, float hostnr) gethostcachenumber = #621 */
static void MenuQC_Gethostcachenumber(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_slist_entry_t *e;
	const sb_browser_row_t *sv;

	if (!vm) {
		return;
	}
	e = MenuQC_SlistEntry(vm->globals[OFS_PARM1]);
	sv = MenuQC_SlistServer(e);
	vm->globals[OFS_RETURN] = MenuQC_SlistNumber(e, sv, Q_ftoi(vm->globals[OFS_PARM0]));
}

static int MenuQC_SlistKeyForName(const char *name)
{
	static const struct {
		const char *name;
		int key;
	} named[] = {
		{ "map", MENUQC_SLKEY_MAP },
		{ "ping", MENUQC_SLKEY_PING },
		{ "name", MENUQC_SLKEY_NAME },
		{ "hostname", MENUQC_SLKEY_NAME },
		{ "address", MENUQC_SLKEY_ADDRESS },
		{ "cname", MENUQC_SLKEY_ADDRESS },
		{ "maxplayers", MENUQC_SLKEY_MAXPLAYERS },
		{ "numplayers", MENUQC_SLKEY_NUMPLAYERS },
		{ "freeplayers", MENUQC_SLKEY_FREEPLAYERS },
		{ "freeslots", MENUQC_SLKEY_FREEPLAYERS },
		{ "gamedir", MENUQC_SLKEY_GAMEDIR },
		{ "game", MENUQC_SLKEY_GAMEDIR },
		{ "*gamedir", MENUQC_SLKEY_GAMEDIR },
		{ "basegame", MENUQC_SLKEY_BASEGAME },
		{ "flags", MENUQC_SLKEY_FLAGS },
		{ "mod", MENUQC_SLKEY_MOD },
		{ "protocol", MENUQC_SLKEY_PROTOCOL },
		{ "numbots", MENUQC_SLKEY_NUMBOTS },
		{ "numhumans", MENUQC_SLKEY_NUMHUMANS },
		{ "numspectators", MENUQC_SLKEY_NUMSPECTATORS },
		{ "qcstatus", MENUQC_SLKEY_QCSTATUS },
		{ "isfavorite", MENUQC_SLKEY_ISFAVORITE },
		{ "islocal", MENUQC_SLKEY_ISLOCAL },
		{ "isproxy", MENUQC_SLKEY_ISPROXY },
		{ "category", MENUQC_SLKEY_CATEGORY },
		{ "serverinfo", MENUQC_SLKEY_SERVERINFO },
	};
	long number;
	int i;

	for (i = 0; i < (int)(sizeof(named) / sizeof(named[0])); i++) {
		if (!strcmp(name, named[i].name)) {
			return named[i].key;
		}
	}
	if (!strncmp(name, "player", 6)) {
		number = strtol(name + 6, NULL, 10);
		return MENUQC_SLKEY_PLAYER0 + (int)bound(-1000000000L, number, 1000000000L);
	}
	// Once the custom keys are full, every other name reads as the full mark, the known ones too.
	if (menuqc_slist_numkeys == MENUQC_SLIST_CUSTOMKEYS) {
		MenuQC_LimitMessage("MenuQC: %d custom server list keys in use, \"%s\" reads as nothing\n", MENUQC_SLIST_CUSTOMKEYS, name);
		return MENUQC_SLKEY_TOOMANY;
	}
	for (i = 0; i < menuqc_slist_numkeys; i++) {
		if (!strcmp(menuqc_slist_keys[i], name)) {
			return MENUQC_SLKEY_CUSTOM + i;
		}
	}
	strlcpy(menuqc_slist_keys[menuqc_slist_numkeys], name, sizeof(menuqc_slist_keys[0]));
	return MENUQC_SLKEY_CUSTOM + menuqc_slist_numkeys++;
}

/*
 float(string key) gethostcacheindexforkey = #622
 void(string key) addwantedhostcachekey = #623
 Every server's keys are known, so the wanted key is just looked up.
*/
static void MenuQC_Gethostcacheindexforkey(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const char *name;

	if (!vm) {
		return;
	}
	if (!(name = CSQCVM_Str(OFS_PARM0))) {
		name = "";
	}
	vm->globals[OFS_RETURN] = MenuQC_SlistKeyForName(name);
}

/* string() getextresponse = #624 */
static void MenuQC_Getextresponse(void)
{
	CSQCVM_SetRetStr(NULL);
}

/*
 string(string address, optional float defaultport) netaddress_resolve = #625
 Blocks until the name resolves; null when it doesn't, or when it is the local loopback.
*/
static void MenuQC_Netaddress_Resolve(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const char *s;
	char result[128];
	netadr_t adr;

	if (!vm) {
		return;
	}
	CSQCVM_SetRetStr(NULL);
	if (!(s = CSQCVM_Str(OFS_PARM0)) || !NET_StringToAdr(s, &adr) || adr.type == NA_LOOPBACK) {
		return;
	}
	if (!adr.port && vm->argc > 1) {
		adr.port = htons((unsigned short)Q_ftoi(vm->globals[OFS_PARM1]));
	}
	MenuQC_SlistAddress(&adr, result, sizeof(result));
	CSQCVM_SetRetStr(result);
}

void MenuQC_ClearServerList(void)
{
	Q_free(menuqc_slist_view);
	menuqc_slist_viewcount = menuqc_slist_viewsize = 0;
	menuqc_slist_purged = 0;
	menuqc_slist_nummasks = 0;
	menuqc_slist_sortfield = 0;
	menuqc_slist_descending = false;
	menuqc_slist_numkeys = 0;
}

void MenuQC_RegisterServerListBuiltins(pr1vm_t *vm)
{
	PR1VM_RegisterBuiltin(vm, 611, (builtin_t)MenuQC_Gethostcachevalue); // #611 float(float type) gethostcachevalue
	PR1VM_RegisterBuiltin(vm, 612, (builtin_t)MenuQC_Gethostcachestring); // #612 string(float fld, float hostnr) gethostcachestring
	PR1VM_RegisterBuiltin(vm, 615, (builtin_t)MenuQC_Resethostcachemasks); // #615 void() resethostcachemasks
	PR1VM_RegisterBuiltin(vm, 616, (builtin_t)MenuQC_Sethostcachemaskstring); // #616 void(float mask, float fld, string str, float op) sethostcachemaskstring
	PR1VM_RegisterBuiltin(vm, 617, (builtin_t)MenuQC_Sethostcachemasknumber); // #617 void(float mask, float fld, float num, float op) sethostcachemasknumber
	PR1VM_RegisterBuiltin(vm, 618, (builtin_t)MenuQC_Resorthostcache); // #618 void() resorthostcache
	PR1VM_RegisterBuiltin(vm, 619, (builtin_t)MenuQC_Sethostcachesort); // #619 void(float fld, float descending) sethostcachesort
	PR1VM_RegisterBuiltin(vm, 620, (builtin_t)MenuQC_Refreshhostcache); // #620 void(optional float purge) refreshhostcache
	PR1VM_RegisterBuiltin(vm, 621, (builtin_t)MenuQC_Gethostcachenumber); // #621 float(float fld, float hostnr) gethostcachenumber
	PR1VM_RegisterBuiltin(vm, 622, (builtin_t)MenuQC_Gethostcacheindexforkey); // #622 float(string key) gethostcacheindexforkey
	PR1VM_RegisterBuiltin(vm, 623, (builtin_t)MenuQC_Gethostcacheindexforkey); // #623 void(string key) addwantedhostcachekey
	PR1VM_RegisterBuiltin(vm, 624, (builtin_t)MenuQC_Getextresponse); // #624 string() getextresponse
	PR1VM_RegisterBuiltin(vm, 625, (builtin_t)MenuQC_Netaddress_Resolve); // #625 string(string address, optional float defaultport) netaddress_resolve
}
