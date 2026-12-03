/*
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
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

    
*/
// sv_master.c - send heartbeats to master server

#ifndef CLIENTONLY
#include "qwsvdef.h"

#define HEARTBEAT_SECONDS 300

netadr_t master_adr[MAX_MASTERS]; // address of group servers

static void Master_Send(char *data, int length, const char *description)
{
	int i;

	for (i = 0; i < MAX_MASTERS && master_adr[i].port; i++) {
		if (NET_SendUDPPacket(NS_SERVER, length, data, master_adr[i]))
			Con_Printf("Sending %s to %s\n", description, NET_AdrToString(master_adr[i]));
	}
}

/*
====================
SV_SetMaster_f

Make a master server current
====================
*/
void SV_SetMaster_f (void)
{
	char ping[] = {A2A_PING, 0};
	netadr_t addresses[MAX_MASTERS];
	int i, j, num_addresses, count = 0;

	memset(master_adr, 0, sizeof(master_adr));
	for (i = 1; i < Cmd_Argc(); i++) {
		if (!strcmp(Cmd_Argv(i), "none")) {
			memset(master_adr, 0, sizeof(master_adr));
			Con_Printf("Setting nomaster mode.\n");
			return;
		}
		num_addresses = NET_StringToAdrList(Cmd_Argv(i), addresses, MAX_MASTERS);
		if (!num_addresses) {
			Con_Printf("Couldn't resolve master server %s, skipping.\n", Cmd_Argv(i));
			continue;
		}
		for (j = 0; j < num_addresses; j++) {
			netadr_t adr = addresses[j];

			if (!adr.port)
				adr.port = htons(27000);
			if (NET_AdrInList(adr, master_adr, count))
				continue;
			if (count == MAX_MASTERS) {
				Con_Printf("Too many master servers, ignoring %s\n", NET_AdrToString(adr));
				continue;
			}
			master_adr[count++] = adr;
			Con_Printf("Master server at %s\n", NET_AdrToString(adr));
		}
	}

	Master_Send(ping, sizeof(ping), "ping");
	svs.last_heartbeat = -99999;
}

/*
==================
SV_Heartbeat_f
==================
*/
void SV_Heartbeat_f (void)
{
	svs.last_heartbeat = -99999;
}

/*
================
Master_Heartbeat

Send a message to the master every few minutes to
let it know we are alive, and log information
================
*/
void Master_Heartbeat (void)
{
	char string[2048];
	int active;
	int i, length;

	if (sv.state != ss_active)
		return;

	if (realtime - svs.last_heartbeat < HEARTBEAT_SECONDS)
		return; // not time to send yet

	svs.last_heartbeat = realtime;

	//
	// count active users
	//
	active = 0;
	for (i=0 ; i<MAX_CLIENTS ; i++)
		if (svs.clients[i].state == cs_connected ||
				svs.clients[i].state == cs_spawned )
			active++;

	svs.heartbeat_sequence++;
	length = snprintf (string, sizeof(string), "%c\n%i\n%i\n", S2M_HEARTBEAT,
		  svs.heartbeat_sequence, active);

	Master_Send(string, length, "heartbeat");
}

/*
=================
Master_Shutdown

Informs all masters that this server is going down
=================
*/
void Master_Shutdown (void)
{
	char shutdown[] = {S2M_SHUTDOWN, '\n'};

	Master_Send(shutdown, sizeof(shutdown), "shutdown");
}

#endif // !CLIENTONLY
