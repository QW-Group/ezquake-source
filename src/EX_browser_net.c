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
#ifndef _WIN32
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <arpa/inet.h>
#include <errno.h>
#include <unistd.h>
#endif
#include "menu.h"
#include "EX_browser.h"
#include "sbar.h"
#include "keys.h"

extern qbool useNewPing;
int oldPingHost(const netadr_t *address, int count);
int oldPingHosts(server_data *servs[], int servsn, int count);
int PingHost(const netadr_t *address, int count, int time_out);
void PingHosts(server_data *servs[], int servsn, int count, int family);

// To prevent several Serverinfo threads to be started at the same time
static SDL_AtomicInt serverinfo_lock;

typedef struct infohost_s
{
    double lastsenttime;
    int phase;
} infohost;

static SDL_Thread *autoupdate_thread;
static SDL_Semaphore *autoupdate_wake;
static SDL_AtomicInt autoupdate_serverinfo;
static server_data *autoupdate_server;
static unsigned int autoupdate_generation;

#define SERVERINFO_REPLY_SIZE 5000
#define SERVERINFO_CANCEL_POLL_MS 100

static const char senddata[] = {255, 255, 255, 255, 's','t','a','t','u','s',' ','2','3','\n'};


int ReadInt (char *playerinfo, int *i)
{
    int s = 0, d = 0;
    char buf[100];
    while (playerinfo[s] == ' ')
        s++;
    while (playerinfo[s] != ' '  &&  playerinfo[s] != '\n'  &&  s < 99)
        buf[d++] = playerinfo[s++];

    buf[d] = 0;
    *i = atoi(buf);
    return s;
}


int ReadString (char *playerinfo, char *str)
{
    int s = 0, d = 0;
    while (playerinfo[s] == ' ')
        s++;
    if (playerinfo[s] == '\"') {
        s++;
        while (playerinfo[s] != '\"'  &&  playerinfo[s] != '\n'  &&   s < 99)
            str[d++] = playerinfo[s++];
        if (playerinfo[s] == '\"')
            s++;
    }

    str[d] = 0;
    return s;
}

char *ValueForKey(server_data *s, char *k)
{
    int i;
    for (i=0; i < s->keysn; i++)
        if (s->keys[i] && !strcmp(k, s->keys[i]))
            return s->values[i];

    return NULL;
}

void SetPing(server_data *s, int ping)
{
	SB_ServerList_Lock();
    if (ping < 0)
        strlcpy (s->display.ping, "n/a", sizeof (s->display.ping));
    else
        snprintf (s->display.ping, sizeof (s->display.ping), "%3d", ping > 999 ? 999 : ping);

    s->ping = ping;
	
	SB_Server_SetBestPing(s, -1);
	SB_ServerList_Unlock();
}

void SB_Server_SetBestPing(server_data *s, int bestping)
{
    if (bestping < 0)
        strlcpy (s->display.bestping, "n/a", sizeof (s->display.bestping));
    else
        snprintf (s->display.bestping, sizeof (s->display.bestping), "%3d", bestping > 999 ? 999 : bestping);

    s->bestping = bestping;
}

qbool SB_AllServersDead(void)
{
	int i;
	
	for (i = 0; i < serversn; i++) {
		if (servers[i]->ping != -1) {
			return false;
		}
	}
	
	return true;
}

qbool SB_IsServerQWfwd(server_data *s)
{
	char *ident_match = "qwfwd";
	size_t match_len = strlen(ident_match);
	char *ident_value = ValueForKey(s, "*version");
	
	if (ident_value) {
		return strncmp(ident_value, ident_match, match_len) == 0;
	}
	else
	{
		return false;
	}
}

void Parse_Serverinfo(server_data *s, char *info)
{
    int i, j;
    char *pinfo;
    char *tmp;

    s->passed_filters = 1;
    s->support_teams = false; // by default server does't support team info per player

    if (strncmp(info, "\xFF\xFF\xFF\xFFn", 5))
    {
        SetPing(s, -1);
        return;
    }

    pinfo = strchr(info, '\n');
    if (pinfo != NULL)
        *(pinfo++) = 0;

    info += 5;

    while (*info == '\\'  &&  s->keysn < MAX_KEYS)
    {
        char *i2, *i3;
        i2 = strchr(info+1, '\\');
        if (i2 == NULL)
            break;
        i3 = strchr(i2+1, '\\');
        if (i3 == NULL)
            i3 = info + strlen(info);

        s->keys[s->keysn] = (char *) Q_malloc(i2-info);
        strlcpy(s->keys[s->keysn], info+1, i2-info);

        s->values[s->keysn] = (char *) Q_malloc(i3-i2);
        strlcpy(s->values[s->keysn], i2+1, i3-i2);

        s->keysn++;

        info = i3;
    }

    // read players

    for (i = s->spectatorsn = s->playersn = 0; pinfo  &&  strchr(pinfo, '\n'); i++)
    {
        qbool spec;
        int id, frags, time, ping, slen;
        char name[100], skin[100], team[100];
        char *nameptr = name;
        int top, bottom;
        int pos;

        if (s->playersn + s->spectatorsn >= MAX_PLAYERS)
            break;  // man

        pos = 0;
        pos += ReadInt(pinfo+pos, &id);
        pos += ReadInt(pinfo+pos, &frags);
        pos += ReadInt(pinfo+pos, &time);
        pos += ReadInt(pinfo+pos, &ping);
        pos += ReadString(pinfo+pos, name);
        pos += ReadString(pinfo+pos, skin);
        pos += ReadInt(pinfo+pos, &top);
        pos += ReadInt(pinfo+pos, &bottom);
        pos += ReadString(pinfo+pos, team);

        if (team[0])
            s->support_teams = true; // seems server support team info per player

        if (ping > 0) { // seems player if relay on ping
            spec = false;
            s->playersn++;
        }
        else // spec
        {
            spec = true;
            slen = strlen(name);
            s->spectatorsn++;
            ping = -ping;

            if (name[0] == '\\' && name[1] == 's' && name[2] == '\\')
                nameptr = name+3; // strip \s\<name>
            else if (slen > 3 && name[slen-3] == '(' && name[slen-2] == 's' && name[slen-1] == ')')
                name[slen-3] = 0; // strip <name>(s) for old servers
        }

        s->players[i] = (playerinfo *)Q_malloc(sizeof(playerinfo));
        s->players[i]->id = id;
        s->players[i]->frags = frags;
        s->players[i]->time = time;
        s->players[i]->ping = ping;
        s->players[i]->spec = spec;

        s->players[i]->top = Sbar_ColorForMap(top);
        s->players[i]->bottom = Sbar_ColorForMap(bottom);

        strlcpy(s->players[i]->name, nameptr, sizeof(s->players[0]->name));
        strlcpy(s->players[i]->skin, skin, sizeof(s->players[0]->skin));
        strlcpy(s->players[i]->team, team, sizeof(s->players[0]->team));

        pinfo = strchr(pinfo, '\n') + 1;
    }

    {
    void *swap;
    int n;
    // sort players by frags
    n = s->playersn + s->spectatorsn - 2;
    for (i = 0; i <= n; i++)
        for (j = n; j >= i; j--)
            if (s->players[j] && s->players[j+1] && s->players[j]->frags < s->players[j+1]->frags)
            {
                swap = (void*)s->players[j];
                s->players[j] = s->players[j+1];
                s->players[j+1] = (playerinfo*)swap;
            }
    // sort keys
    n = s->keysn - 2;
    for (i = 0; i <= n; i++)
        for (j = n; j >= i; j--)
            if (strcasecmp(s->keys[j], s->keys[j+1]) > 0)
            {
                swap = (void*)s->keys[j];
                s->keys[j] = s->keys[j+1];
                s->keys[j+1] = (char*)swap;
                swap = (void*)s->values[j];
                s->values[j] = s->values[j+1];
                s->values[j+1] = (char*)swap;
            }
    }

    // fill-in display
	SB_ServerList_Lock();
	s->qwfwd = SB_IsServerQWfwd(s);
	SB_ServerList_Unlock();

    tmp = ValueForKey(s, "hostname");
    if (tmp != NULL)
        snprintf (s->display.name, sizeof (s->display.name),"%-.*s", COL_NAME, tmp);
    else
        return;

    tmp = ValueForKey(s, "fraglimit");
    if (tmp != NULL)
        snprintf(s->display.fraglimit, sizeof (s->display.fraglimit), "%*.*s", COL_FRAGLIMIT, COL_FRAGLIMIT, strlen(tmp) > COL_FRAGLIMIT ? "999" : tmp);

    tmp = ValueForKey(s, "timelimit");
    if (tmp != NULL)
        snprintf(s->display.timelimit, sizeof (s->display.timelimit), "%*.*s", COL_TIMELIMIT, COL_TIMELIMIT, strlen(tmp) > COL_TIMELIMIT ? "99" : tmp);

    tmp = ValueForKey(s, "*gamedir");
    s->qizmo = false;
    if (tmp != NULL)
        snprintf(s->display.gamedir, sizeof (s->display.gamedir) ,"%.*s", COL_GAMEDIR, tmp==NULL ? "" : tmp);
    else
    {
        tmp = ValueForKey(s, "*progs");
        if (tmp != NULL  &&  !strcmp(tmp, "666"))
        {
            snprintf(s->display.gamedir, sizeof (s->display.gamedir), "qizmo");
            s->qizmo = true;
        }
    }

    tmp = ValueForKey(s, "map");
    if (tmp != NULL)
        snprintf(s->display.map, sizeof (s->display.map), "%-.*s", COL_MAP, tmp==NULL ? "" : tmp);

    tmp = ValueForKey(s, "maxclients");
    if (!tmp || strlen(tmp) > 2)
        tmp = "99";
    i = s->playersn > 99 ? 99 : s->playersn;
    if (i < 1) { s->occupancy = SERVER_EMPTY; }
    else if (i > 0 && i < atoi(tmp)) { s->occupancy = SERVER_NONEMPTY; }
    else { s->occupancy = SERVER_FULL; }
    if (tmp != NULL)
        snprintf(s->display.players, sizeof (s->display.players), "%2d/%-2s", i, tmp==NULL ? "" : tmp);
}

static qbool SB_ReceiveServerInfo(const netadr_t *address, char *answer, qbool cancellable)
{
	struct sockaddr_storage server;
	socklen_t address_size = NetadrToSockadr(address, &server);
	socket_t sock = UDP_OpenSocketForFamily(server.ss_family, PORT_ANY);
	int remaining_ms, received = 0;
	double deadline;

	if (sock == INVALID_SOCKET)
		return false;

	// A connected UDP socket only receives replies from this server.
	if (connect(sock, (struct sockaddr *)&server, address_size) == SOCKET_ERROR ||
	    send(sock, senddata, sizeof(senddata), 0) == SOCKET_ERROR) {
		closesocket(sock);
		return false;
	}

	remaining_ms = (int)(1.5 * max(0, sb_infotimeout.value));
	deadline = cancellable ? Sys_DoubleTime() + remaining_ms / 1000.0 : 0;
	do {
		const int wait_ms = cancellable ? min(remaining_ms, SERVERINFO_CANCEL_POLL_MS) : remaining_ms;
		struct timeval timeout = {wait_ms / 1000, (wait_ms % 1000) * 1000};
		fd_set reads;
		int ready;

		if (cancellable && !SDL_GetAtomicInt(&autoupdate_serverinfo))
			break;

		FD_ZERO(&reads);
		FD_SET(sock, &reads);
		ready = select(sock + 1, &reads, NULL, NULL, &timeout);
		if (ready > 0)
			received = recv(sock, answer, SERVERINFO_REPLY_SIZE, 0);
		if (ready || !cancellable)
			break;

		remaining_ms = (int)ceil((deadline - Sys_DoubleTime()) * 1000.0);
	} while (remaining_ms > 0);

	closesocket(sock);
	if (received <= 0 || received >= SERVERINFO_REPLY_SIZE)
		return false;

	answer[received] = 0;
	return true;
}

static void SB_ApplyServerInfo(server_data *serv, char *answer)
{
	Reset_Server(serv);
	Parse_Serverinfo(serv, answer);
}

void GetServerInfo(server_data *serv)
{
	char answer[SERVERINFO_REPLY_SIZE];

	if (!SB_ReceiveServerInfo(&serv->address, answer, false))
		return;

	if (serverinfo_semaphore)
		SDL_WaitSemaphore(serverinfo_semaphore);
	SB_ApplyServerInfo(serv, answer);
	if (serverinfo_semaphore)
		SDL_SignalSemaphore(serverinfo_semaphore);
}

//
// Gets multiple server info simultaneously
//

static void GetServerInfos(server_data *servs[], int servsn, int family)
{
    infohost *hosts;   // 0 if not sent yet, -1 if data read
    double interval, lastsenttime;

    socket_t newsocket;
    struct sockaddr_storage dest;
    int ret, i, total, unanswered = 0;
    fd_set fd;
    struct timeval timeout;

    if (abort_ping)
        return;

    newsocket = UDP_OpenSocketForFamily(family, PORT_ANY);
    if (newsocket == INVALID_SOCKET) {
        for (i = 0; i < servsn; i++) {
            Reset_Server(servs[i]);
            SetPing(servs[i], -1);
        }
        return;
    }

    hosts = (infohost *) Q_malloc (servsn * sizeof(infohost));
    for (i=0; i < servsn; i++)
    {
        hosts[i].phase = 0;
        hosts[i].lastsenttime = -1000;
        Reset_Server(servs[i]);

        if (servs[i]->ping < 0 ||
            (sb_hidehighping.integer && servs[i]->ping > sb_pinglimit.integer))
            hosts[i].phase = -1;
        else
            unanswered++;
    }

    total = unanswered;
    interval = 1.0 / max(1, sb_infospersec.value);
    lastsenttime = Sys_DoubleTime() - interval;

    ping_pos = 0;

    while (unanswered && !abort_ping)
    {
        int index = -1;
        double time = Sys_DoubleTime();

        // if it is time to send next request
        if (time > lastsenttime + interval)
        {
            int finished = total - unanswered;
            int phase = (int)(sb_inforetries.value);

            // find next server to ask
            for (i=0; i < servsn; i++)
            {
                if (hosts[i].phase < phase  &&  hosts[i].phase >= 0  &&
                    time > hosts[i].lastsenttime + (sb_infotimeout.value / 1000))
                {
                    index = i;
                    phase = hosts[i].phase;
                }

                if (hosts[i].phase >= (int)sb_inforetries.value)
                    finished++;
            }
            ping_pos = finished / (double)total;
        }

        // check if we should finish
        if (index < 0)
            if (time > lastsenttime + 1.2 * (sb_infotimeout.value / 1000))
                break;

        // send status request
        if (index >= 0)
        {
            socklen_t address_size = NetadrToSockadr(&servs[index]->address, &dest);
            hosts[index].phase ++;
            hosts[index].lastsenttime = time;
            lastsenttime = time;

            ret = sendto(newsocket, senddata, sizeof(senddata), 0, (struct sockaddr *)&dest, address_size);
            if (ret == SOCKET_ERROR)
                Com_DPrintf("Server status sendto: %d\n", qerrno);
        }

        FD_ZERO(&fd);
        FD_SET(newsocket, &fd);
        timeout.tv_sec = 0;
        timeout.tv_usec = (long)(interval * 1000000.0 / 2);
        ret = select(newsocket + 1, &fd, NULL, NULL, &timeout);
        if (ret < 1)
            continue;

        {
            struct sockaddr_storage hostaddr;
            netadr_t from;
            socklen_t address_size = sizeof(hostaddr);
            char answer[5000];

            ret = recvfrom(newsocket, answer, sizeof(answer) - 1, 0, (struct sockaddr *)&hostaddr, &address_size);

            if (ret > 0)
            {
                answer[ret] = 0;
                SockadrToNetadr (&hostaddr, &from);

                for (i=0; i < servsn; i++)
                    if (hosts[i].phase > 0 && NET_CompareAdr(from, servs[i]->address))
                    {
                        hosts[i].phase = -1;
                        unanswered--;
                        Parse_Serverinfo(servs[i], answer);
                        break;
                    }
            }
        }
    }

    // Mark servers that did not answer the status request as unreachable.
    for (i=0; i < servsn; i++)
        if (servs[i]->keysn <= 0)
            SetPing(servs[i], -1);

    closesocket(newsocket);
    Q_free(hosts);
}

void GetServerPing(server_data *serv)
{
    int count = bound(1, sb_pings.integer, 10);
    int ping;

    if (useNewPing || serv->address.type == NA_IPV6)
        ping = PingHost(&serv->address, count, sb_pingtimeout.value);
    else
        ping = oldPingHost(&serv->address, count) - 1;

    SetPing(serv, ping);
}

static void RefreshServerFamily(netadrtype_t type, qbool ping)
{
    server_data *servs[MAX_SERVERS];
    int family = type == NA_IPV6 ? AF_INET6 : AF_INET;
    int i, count = 0;

    for (i = 0; i < serversn; i++) {
        if (servers[i]->address.type == type)
            servs[count++] = servers[i];
    }
    if (!count || abort_ping)
        return;

    if (!ping)
        GetServerInfos(servs, count, family);
    else if (type == NA_IP && !useNewPing)
        oldPingHosts(servs, count, sb_pings.integer);
    else
        PingHosts(servs, count, sb_pings.integer, family);
}

int GetServerPingsAndInfosProc(void * lpParameter)
{
	unsigned int SB_Sources_Marked_Count(void);
	extern cvar_t sb_listcache;
	extern void SB_Serverlist_Serialize_f(void);

	int full = (int)(uintptr_t)lpParameter;
    abort_ping = 0;

	if (full || serversn_passed == 0) {
		if (SB_Sources_Marked_Count() == 0) {
			// ensure some sources are marked, otherwise the refresh makes no sense
			MarkDefaultSources();
		}

		SB_Sources_Update(true);
		RefreshServerFamily(NA_IP, true);
		RefreshServerFamily(NA_IPV6, true);
	}

    if (!abort_ping)
    {
        ping_phase = 2;
        RefreshServerFamily(NA_IP, false);
        RefreshServerFamily(NA_IPV6, false);
    }

    /*
	if (abort_ping)
        Sys_MSleep(500);    // let the packets end the road
	*/

    resort_servers = 1;
    rebuild_all_players = 1;
    ping_phase = 0;

	SB_QueueTrigger(SB_TRIGGER_REFRESHDONE);

	if (sb_listcache.integer) {
		SB_Serverlist_Serialize_f();
	}

	// Publish the build request before allowing another refresh.
	if (sb_findroutes.integer && (full || !SB_PingTree_Built())) {
		SB_PingTree_RequestBuild();
	}

	SDL_SetAtomicInt(&serverinfo_lock, 0);
    return 0;
}

qbool SB_ServerInfo_IsRefreshing(void)
{
	return SDL_GetAtomicInt(&serverinfo_lock);
}

void GetServerPingsAndInfos(int full)
{
	if (SB_ServerInfo_IsRefreshing() || SB_PingTree_IsBuilding()) {
		Com_Printf("Server list refresh is still pending\n");
		return;
	}

	SDL_SetAtomicInt(&serverinfo_lock, 1);

	if (SDL_GetAtomicInt(&rebuild_servers_list))
		Rebuild_Servers_List();

	if (rebuild_all_players  &&  show_serverinfo == NULL)
		Rebuild_All_Players();

	if (serversn <= 0 || (sb_hidedead.integer == 0 && SB_AllServersDead())) {
		// there's a possibility that sources hasn't been queried yet
		// so let's do a full update, that ensures sources are updated
		full = true;
	}

	ping_phase = 1;
	ping_pos = 0;

	if (Sys_CreateDetachedThread (GetServerPingsAndInfosProc, (void *)(uintptr_t)full) < 0) {
		Com_Printf("Failed to create GetServerPingsAndInfosProc thread\n");
		SDL_SetAtomicInt(&serverinfo_lock, 0);
	}
}

void GetServerPingsAndInfos_f(void)
{
	qbool full = true;
	if (Cmd_Argc() > 0 && strcmp(Cmd_Argv(1), "info") == 0) {
		full = false;
	}
	GetServerPingsAndInfos(full);
}

//
// autoupdate serverinfo
//

static void SB_RefreshLiveServerInfo(void)
{
	char answer[SERVERINFO_REPLY_SIZE];
	netadr_t address;
	unsigned int generation;

	SDL_WaitSemaphore(serverinfo_semaphore);
	if (!autoupdate_server || !SDL_GetAtomicInt(&autoupdate_serverinfo)) {
		SDL_SignalSemaphore(serverinfo_semaphore);
		return;
	}
	address = autoupdate_server->address;
	generation = autoupdate_generation;
	SDL_SignalSemaphore(serverinfo_semaphore);

	// The UI can draw or change servers while the network request is pending.
	if (!SB_ReceiveServerInfo(&address, answer, true))
		return;

	SDL_WaitSemaphore(serverinfo_semaphore);
	if (generation == autoupdate_generation && SDL_GetAtomicInt(&autoupdate_serverinfo))
		SB_ApplyServerInfo(autoupdate_server, answer);
	SDL_SignalSemaphore(serverinfo_semaphore);
}

static int AutoupdateProc(void *unused)
{
    double lastupdatetime = -1;

    while (SDL_GetAtomicInt(&autoupdate_serverinfo))
    {
        double time = Sys_DoubleTime();

        if ((sb_liveupdate.integer > 0)  &&
            time >= lastupdatetime + sb_liveupdate.integer  &&
            key_dest == key_menu /* todo: add "on server list tab" condition here */)
        {
			SB_RefreshLiveServerInfo();
			lastupdatetime = time;
		}
		
		SDL_WaitSemaphoreTimeout(autoupdate_wake, 1000);
    }
    return 0;
}

void Start_Autoupdate(server_data *s)
{
	autoupdate_wake = SDL_CreateSemaphore(0);
	if (!autoupdate_wake) {
		Com_Printf("Failed to create server info wake semaphore\n");
		return;
	}

	autoupdate_server = s;
	SDL_SetAtomicInt(&autoupdate_serverinfo, 1);
	autoupdate_thread = SDL_CreateThread(AutoupdateProc, "server info", NULL);
	if (!autoupdate_thread) {
		SDL_SetAtomicInt(&autoupdate_serverinfo, 0);
		SDL_DestroySemaphore(autoupdate_wake);
		autoupdate_wake = NULL;
		Com_Printf("Failed to create AutoupdateProc thread\n");
	}
}

void Stop_Autoupdate(void)
{
	if (autoupdate_thread) {
		SDL_SetAtomicInt(&autoupdate_serverinfo, 0);
		SDL_SignalSemaphore(autoupdate_wake);
		SDL_WaitThread(autoupdate_thread, NULL);
		autoupdate_thread = NULL;
		SDL_DestroySemaphore(autoupdate_wake);
		autoupdate_wake = NULL;
	}
}

void Alter_Autoupdate(server_data *s)
{
	SDL_WaitSemaphore(serverinfo_semaphore);
	autoupdate_server = s;
	autoupdate_generation++;
	SDL_SignalSemaphore(serverinfo_semaphore);
}
