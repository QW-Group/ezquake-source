/*
 *  QW262
 *  Copyright (C) 2004  [sd] angel
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 *
 *
 */

#ifndef __PR2_H__
#define __PR2_H__


intptr_t PR2_GameSystemCalls( intptr_t *args );
extern cvar_t sv_progtype;
extern vm_t* sv_vm;


void		PR2_Init(void);
#define PR_Init PR2_Init
void		PR2_FS_CloseAll(void);
void		PR2_UnLoadProgs(void);
#define PR_UnLoadProgs PR2_UnLoadProgs
void		PR2_LoadProgs(void);
#define PR_LoadProgs PR2_LoadProgs
void		PR2_GameStartFrame(qbool isBotFrame);
#define PR_GameStartFrame PR2_GameStartFrame
void		PR2_LoadEnts(char *data);
#define PR_LoadEnts PR2_LoadEnts
void		PR2_GameClientConnect(int spec);
#define PR_GameClientConnect PR2_GameClientConnect
void		PR2_GamePutClientInServer(int spec);
#define PR_GamePutClientInServer PR2_GamePutClientInServer
void		PR2_GameClientDisconnect(int spec);
#define PR_GameClientDisconnect PR2_GameClientDisconnect
void		PR2_GameClientPreThink(int spec);
#define PR_GameClientPreThink PR2_GameClientPreThink
void		PR2_GameClientPostThink(int spec);
#define PR_GameClientPostThink PR2_GameClientPostThink
qbool		PR2_HasClientRunCommand(void);
#define PR_HasClientRunCommand PR2_HasClientRunCommand
void		PR2_GameClientRunCommand(int spec, int sequence);
#define PR_GameClientRunCommand PR2_GameClientRunCommand
qbool		PR2_ClientCmd(void);
#define PR_ClientCmd PR2_ClientCmd
void		PR2_ClientKill(void);
#define PR_ClientKill PR2_ClientKill
qbool		PR2_ClientSay(int isTeamSay, char *message);
#define PR_ClientSay PR2_ClientSay
void		PR2_GameSetNewParms(void);
#define PR_GameSetNewParms PR2_GameSetNewParms
void		PR2_GameSetChangeParms(void);
#define PR_GameSetChangeParms PR2_GameSetChangeParms
void		PR2_EdictTouch(func_t f);
#define PR_EdictTouch PR2_EdictTouch
void		PR2_EdictThink(func_t f);
#define PR_EdictThink PR2_EdictThink
void		PR2_EdictBlocked(func_t f);
#define PR_EdictBlocked PR2_EdictBlocked
qbool 		PR2_UserInfoChanged(int after);
#define PR_UserInfoChanged PR2_UserInfoChanged
void 		PR2_GameShutDown(void);
#define PR_GameShutDown PR2_GameShutDown
void 		PR2_GameConsoleCommand(void);
void		PR2_PausedTic(float duration);
#define PR_PausedTic PR2_PausedTic

char*		PR2_GetString(intptr_t reference);
const char *PR2_GetPointerStatString(const void *address);
//#define		PR_GetString PR2_GetString
char*       PR2_GetEntityString(string_t reference);
#define     PR_GetEntityString PR2_GetEntityString
void        PR2_SetEntityString(edict_t* ed, string_t* target, char* value);
void        PR2_SetGlobalString(string_t* target, char* value);
#define     PR_SetEntityString(entity, address, value) PR2_SetEntityString(entity, &address, value)
#define     PR_SetGlobalString(address, value) PR2_SetGlobalString(&address, value)
void		PR2_RunError(char *error, ...);
eval_t*		PR2_GetEdictFieldValue(edict_t *ed, char *field);
#define PR_GetEdictFieldValue PR2_GetEdictFieldValue
int			ED2_FindFieldOffset(char *field);
#define ED_FindFieldOffset ED2_FindFieldOffset
void 		PR2_InitProg(void);
#define PR_InitProg PR2_InitProg
void        PR2_ClearEdict(edict_t* e);
#define PR_ClearEdict PR2_ClearEdict

#ifdef SV_HAS_CSQC
qbool       PR2_SendEntity(edict_t* e, edict_t* to, uint64_t sendflags);
void        PR2_QCRequest(edict_t* cl_ent, int argcount);
#endif

#endif /* !__PR2_H__ */
