/*
menuqc.h -- menu.dat, a QuakeC menu module on its own client VM

The module comes from the user's game directory, never from a map package. A
runtime error unloads it and the built-in menu stays in use. Client only.
*/

#ifndef MENUQC_H
#define MENUQC_H

struct pr1vm_s;
struct csqcvm_namedbuiltins_s;

void MenuQC_Init(void); // forceqmenu, menu_restart and menu_cmd
void MenuQC_Load(void); // load menu.dat and run m_init
void MenuQC_Shutdown(void); // run m_shutdown and free the module
// From Host_Error: inside a call of the module the error is the module's, and this does
// not return; it fails the module, which is unloaded without m_shutdown.
void MenuQC_HostErrorInCall(const char *msg);
void MenuQC_CvarChanged(const struct cvar_s *var); // the module's autocvar_ globals follow
// From FS_SetGamedir: the next MenuQC_Frame reloads when menu.dat changed.
void MenuQC_GamedirChanged(void);
void MenuQC_Frame(void);
void MenuQC_Draw(void); // m_draw, every frame, under a built-in menu page
void MenuQC_RendererRestarted(const char *description); // Menu_RendererRestarted
qbool MenuQC_Running(void); // inside a call of the module
qbool MenuQC_TakeKeyPress(void); // the module is told of a key or click, true once for each
// True while the module runs anything but m_draw: its 2D draws do nothing then.
qbool MenuQC_DrawBlocked(void);

// The module has the keys: it took the menu and no console or built-in page is over it.
qbool MenuQC_HasKeys(void);
// togglemenu: false when the built-in menu should handle it.
qbool MenuQC_ToggleMenu(void);
// The engine takes the menu away: m_toggle(0), and with force the module loses the keys.
void MenuQC_Close(qbool force);
// From Key_Event: true when the event is used up.
qbool MenuQC_KeyEvent(int key, int unichar, qbool down);
// A built-in page closed over the module's menu gives the keys back to it, not to the game.
void MenuQC_SyncKeyDest(void);
// SDL text input in UTF-8: true when it is the module's.
qbool MenuQC_TextInput(const char *text);
// Mouse motion in render-2D pixels, before it can turn the view.
void MenuQC_MouseMove(float dx, float dy);
// The mouse is a pointer to the module, not motion.
qbool MenuQC_MouseAbsolute(void);
// From SCR_DrawCursor: false when the engine cursor should be drawn.
qbool MenuQC_DrawCursor(void);

// m_consolecommand(line): true when the module handled the line.
qbool MenuQC_ConsoleCommand(const char *line);
// A built-in menu command: the module gets the line first, open runs when it declines.
void MenuQC_AddMenuCommand(char *name, xcommand_t open);
// From M_EnterMenu over a menu: the top page, which a page entered over the module is.
int MenuQC_TopMenu(int state, int top);
// A page going back to the main page: true when it left for the module's menu instead.
qbool MenuQC_LeavePage(int top);

// For the builtins.
// A limit of ours was hit: printed once for each fmt pointer until the module loads again.
void MenuQC_LimitMessage(const char *fmt, ...);
void MenuQC_RegisterCommand(const char *name); // registercommand
// A cvar not saved in the config; NULL when the name or one more cvar is refused.
struct cvar_s *MenuQC_CreateModCvar(const char *name, const char *value);
void MenuQC_SetKeyDest(qbool menu); // setkeydest 2 or 0
qbool MenuQC_KeyDestMenu(void); // getkeydest is 2
// clipboard_get: paste events at the start of the next frame, if the module has Menu_InputEvent.
void MenuQC_QueuePaste(const char *text);
// URI_Get_Callback(id, status, data, bytes) with self as given; false when the module is gone.
qbool MenuQC_UriGetCallback(float id, float status, char *data, int bytes, int self);

// menuqc_builtins.c
extern const struct csqcvm_namedbuiltins_s menuqc_named_builtins;
void MenuQC_RegisterBuiltins(struct pr1vm_s *vm);

// menuqc_files.c
void MenuQC_RegisterFileBuiltins(struct pr1vm_s *vm);
// Writes the files open for writing, then closes every file and search.
void MenuQC_CloseFiles(void);

// menuqc_slist.c
void MenuQC_RegisterServerListBuiltins(struct pr1vm_s *vm);
// Forgets the module's view, masks, sort and custom keys.
void MenuQC_ClearServerList(void);

// menuqc_auth.c
struct cl_http_request_s;
void MenuQC_AuthInit(void);
void MenuQC_AuthShutdown(void);
void MenuQC_RegisterAuthBuiltins(struct pr1vm_s *vm);
qbool MenuQC_Authenticate(struct cl_http_request_s *request, float keyid);

// menuqc_web.c
void MenuQC_RegisterWebBuiltins(struct pr1vm_s *vm);
// Passes each finished request to the module.
void MenuQC_WebFrame(void);
// Drops every request, none of them calls back.
void MenuQC_CancelRequests(void);

// menuqc_json.c
void MenuQC_RegisterJsonBuiltins(struct pr1vm_s *vm);
// Frees every document.
void MenuQC_CloseJson(void);

// menuqc_ents.c: entity 0 is the world.
void MenuQC_RegisterEntBuiltins(struct pr1vm_s *vm);
// After the loader, before m_init: the field table, the entity size and the world.
void MenuQC_InitEnts(struct pr1vm_s *vm);
void MenuQC_FreeEnts(void);
// Word offset of the first field of that name, -1 unless it has the type (ev_void: any).
// Look it up once after MenuQC_InitEnts; it holds until the module unloads.
int MenuQC_EntFieldOfs(const char *name, int type);
qbool MenuQC_EntIsFree(int entnum); // also for a number no entity has
// An entity's field words, NULL for a number no entity has had; valid until the next spawn.
float *MenuQC_EntFields(int entnum);
// Entity number of the entity argument at a globals offset (OFS_PARM0, ...); 0 for a bad value.
int MenuQC_EntOf(int ofs);

// menuqc_scene.c
void MenuQC_RegisterSceneBuiltins(struct pr1vm_s *vm);
// After MenuQC_InitEnts: the fields the model and scene builtins use.
void MenuQC_InitScene(void);
void MenuQC_FreeScene(void);

#endif /* MENUQC_H */
