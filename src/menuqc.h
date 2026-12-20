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
// From FS_SetGamedir: the next MenuQC_Frame reloads when menu.dat changed.
void MenuQC_GamedirChanged(void);
void MenuQC_Frame(void);

// For the builtins.
// A limit of ours was hit: printed once for each fmt pointer until the module loads again.
void MenuQC_LimitMessage(const char *fmt, ...);

// menuqc_builtins.c
extern const struct csqcvm_namedbuiltins_s menuqc_named_builtins;
void MenuQC_RegisterBuiltins(struct pr1vm_s *vm);

#endif /* MENUQC_H */
