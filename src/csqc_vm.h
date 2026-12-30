/*
csqc_vm.h -- client QuakeC VM plumbing shared by every client module

What each module keeps with its VM, the v6 progs loader with its `#0` name
table, and the builtin argument helpers of csqc_builtins.c. For client
translation units only.
*/

#ifndef CSQC_VM_H
#define CSQC_VM_H

#include "pr1vm.h"

// The mouse as one client module has it.
typedef struct csqcvm_mouse_s {
	qbool absolute; // it asked for a pointer position instead of motion
	char image[MAX_QPATH]; // its cursor
	float hotspot[2];
	float scale;
	float move_x, move_y; // motion since its last getmousepos, unscaled
} csqcvm_mouse_t;

void CSQCVM_SetCursor(csqcvm_mouse_t *mouse, const char *image, float hotspot_x, float hotspot_y, float scale);
// False when the image does not load; the image "none" draws nothing.
qbool CSQCVM_DrawCursor(const csqcvm_mouse_t *mouse);

// What one client VM instance keeps outside the shared pr1vm_t, so the core carries
// no client data: its strings, its temp strings and what its builtins work on.
// vm->host_udata points here.
typedef struct csqc_strpool_s {
	char *strtbl[MAX_PRSTR];
	char *newstrtbl[MAX_PRSTR];
	int numstr;
	// Temp-string table: tmp[0..tmphigh) slots, NULL = free (index on tmpfree).
	char **tmp;
	size_t *tmpsize; // bytes held per slot, NUL and padding included (sized maxtmp)
	byte *tmpmark;  // GC mark per slot (sized maxtmp)
	int *tmpfree;  // free-slot stack below tmphigh
	int numtmpfree;
	int tmphigh;  // slots ever handed out (high-water mark)
	int maxtmp;   // allocated capacity of tmp/tmpmark/tmpfree
	int numtmp;   // live temp strings
	int gc_threshold; // collect when numtmp exceeds this
	size_t tmpbytes; // bytes held by the live temp strings
	size_t gc_bytes; // or when tmpbytes exceeds this
	struct csqc_tokens_s *tokens; // this instance's tokenizer store, made on first use
	struct csqc_buf_s *bufs; // the module's string buffers, handle = index + 1
	int numbufs;
	const struct csqcvm_rules_s *rules; // set before the module runs
	struct csqcvm_autocvar_s *autocvars; // autocvar_ globals that follow a cvar
	int numautocvars, maxautocvars;
	struct csqcvm_ents_s *ents; // this instance's entities, bound by CSQCVM_InitEnts
	csqcvm_mouse_t mouse;
} csqc_strpool_t;

// What one kind of module may do in the builtins every client VM shares.
typedef struct csqcvm_rules_s {
	const char *label; // names the module in messages
	// A cvar made for the module, NULL when refused; only for a name not in use.
	struct cvar_s *(*create_cvar)(const char *name, const char *value);
	qbool (*allow_sound)(const char *name); // NULL: every sound
	// The module's commands run as the user's, so it may not read what set_tp keeps for
	// team messages.
	qbool hide_teamplay_cvars;
	// The bind of a key, NULL for none and for one the module may not see.
	char *(*get_bind)(int key);
	void (*set_bind)(int key, const char *binding);
	void (*limit_message)(const char *fmt, ...); // the module ran into one of our limits
	void (*fatal)(const char *msg); // a bad entity argument; NULL: PR_RunError
	// The cvar of an autocvar_ global when there is none yet, NULL when refused.
	struct cvar_s *(*create_autocvar)(const char *name, const char *value);
} csqcvm_rules_t;

// After the loader (PR1VM_UnLoad clears the binding); PR1VM_ClientSetString and
// CSQC_Client_GetString then reach the pool through vm->host_udata.
void CSQC_Client_BindStringPool(pr1vm_t *vm, csqc_strpool_t *pool);
void CSQC_Client_FreeTempStrings(csqc_strpool_t *pool); // module load / unload

// Stores s like PR1VM_ClientSetString, except that "" stays a non-null string.
void PR1VM_ClientSetNonNullString(pr1vm_t *vm, int *address, char *s);
// Stores len bytes of data, NULs included, as a non-null temp string.
void PR1VM_ClientSetTempBytes(pr1vm_t *vm, int *address, const char *data, size_t len);
// The bytes from a string word on and in *count how many may be read: a temp
// string with its padding or the rest of the string area; NULL for anything else.
const char *CSQC_Client_GetStringBytes(pr1vm_t *vm, int num, size_t *count);

// For a host_postcall hook: past the pool's threshold, marks the globals, then the
// host's roots in markroots (may be NULL) with CSQC_Client_MarkWords, and sweeps.
void CSQC_Client_CollectTemp(pr1vm_t *vm, void (*markroots)(pr1vm_t *vm, csqc_strpool_t *pool));
void CSQC_Client_MarkWords(csqc_strpool_t *pool, const int *w, size_t n);

// The string buffers of a module. A handle counts only in the VM that made it, and
// strings are copied in.
int CSQC_Client_BufCreate(pr1vm_t *vm);
void CSQC_Client_BufDel(pr1vm_t *vm, int handle);
int CSQC_Client_BufGetSize(pr1vm_t *vm, int handle);
int CSQC_Client_BufAdd(pr1vm_t *vm, int handle, const char *s, int order);
const char *CSQC_Client_BufGet(pr1vm_t *vm, int handle, int idx);
int CSQC_Client_BufSet(pr1vm_t *vm, int handle, int idx, const char *s);
int CSQC_Client_BufFree(pr1vm_t *vm, int handle, int idx);
int CSQC_Client_BufCopy(pr1vm_t *vm, int from, int to);
int CSQC_Client_BufSort(pr1vm_t *vm, int handle, int prefixlen, int backward);
// Heap result (caller frees), NULL for a bad handle.
char *CSQC_Client_BufImplode(pr1vm_t *vm, int handle, const char *glue);
void CSQC_Client_BufReset(csqc_strpool_t *pool); // module load / unload

qbool CSQCVM_CvarReadGuarded(pr1vm_t *vm, const struct cvar_s *v); // the module may not read it

// Module globals named autocvar_<cvar>, kept equal to the cvar's value.
void CSQCVM_FindAutocvars(pr1vm_t *vm); // after CSQC_Client_BindStringPool, makes missing cvars
void CSQCVM_AutocvarChanged(pr1vm_t *vm, const struct cvar_s *var);
void CSQCVM_ClearAutocvars(csqc_strpool_t *pool); // before unload, the names are the module's

typedef struct csqcvm_entstate_s {
	qbool used;
	double freetime; // on the table's clock, 0 when never or instantly freed
} csqcvm_entstate_t;

// Field types a compiler writes into a version 6 progs besides those of etype_t.
enum {
	CSQCVM_EV_INTEGER = 8,
	CSQCVM_EV_UINT
};

typedef struct csqcvm_entfield_s {
	const char *name;
	int type; // an etype_t without DEF_SAVEGLOBAL
	int ofs; // in words
} csqcvm_entfield_t;

// The entities of one client VM. What else an entity has in a VM, that VM keeps under
// the same number. Entity 0 is the world, always in use.
typedef struct csqcvm_ents_s {
	byte *data; // the fields of every entity, edict_size bytes each
	edict_t *edicts;
	csqcvm_entstate_t *state;
	int count; // entities 0 to count - 1 have been in use, no other has
	int limit; // vm->max_edicts, what there is room for, grows up to it
	double (*clock)(void); // what the reuse delay runs on
	csqcvm_entfield_t *fields; // what the module may ask about by number
	int numfields;
} csqcvm_ents_t;

// After the loader and CSQC_Client_BindStringPool: the field table, which the host may
// add to together with vm->edict_size, then the entities, room for that many at first.
void CSQCVM_InitEntFields(pr1vm_t *vm, csqcvm_ents_t *ents);
void CSQCVM_InitEnts(pr1vm_t *vm, csqcvm_ents_t *ents, int room, int limit, double (*clock)(void));
void CSQCVM_FreeEnts(csqcvm_ents_t *ents);
// The new entity with every field zero, 0 when the table is full. May move the fields.
int CSQCVM_EntAlloc(pr1vm_t *vm);
// Leaves the fields alone; false for the world and an entity not in use.
qbool CSQCVM_EntFree(pr1vm_t *vm, int e, qbool instant);
qbool CSQCVM_EntUsed(pr1vm_t *vm, int e);
const csqcvm_entfield_t *CSQCVM_EntFields(pr1vm_t *vm, int *count);
int CSQCVM_EntLimit(pr1vm_t *vm);
// The next entity in use after e, 0 after the last.
int CSQCVM_EntNext(pr1vm_t *vm, int e);
void CSQCVM_EntPrint(pr1vm_t *vm, int e); // the text of eprint
void CSQCVM_MarkEnts(pr1vm_t *vm, csqc_strpool_t *pool); // roots for CSQC_Client_CollectTemp

// `#0` name table of a client VM: listed names get their slot, any other name
// the unknown slot, whose builtin should abort the call.
typedef struct csqcvm_builtinname_s {
	const char *name;
	int num;
} csqcvm_builtinname_t;

typedef struct csqcvm_namedbuiltins_s {
	const csqcvm_builtinname_t *names; // ends with a NULL name
	int unknown;
	const char *kind; // developer message "Unknown <kind> builtin: <name>"
} csqcvm_namedbuiltins_t;

// The slot of each `#0` name, the same in every client VM that has the name. No
// module holds these numbers: they start above the numbers modules use (742 is
// the highest) and stay below the loader's limit (1024).
enum {
	CSQCVM_BUILTIN_NAMED_UNKNOWN = 960, // every name the VM does not have
	CSQCVM_BUILTIN_CHECKBUILTIN,
	CSQC_BUILTIN_ARGC,
	CSQC_BUILTIN_GETPLAYERKEYFLOAT,
	CSQC_BUILTIN_SERVERKEYFLOAT,
	CSQCVM_BUILTIN_LOGARITHM,
	CSQCVM_BUILTIN_STOI,
	CSQCVM_BUILTIN_ITOS,
	CSQCVM_BUILTIN_STOH,
	CSQCVM_BUILTIN_HTOS,
	CSQCVM_BUILTIN_FINDKEYSFORCOMMANDEX,
	CSQCVM_BUILTIN_GETCURSORMODE,
	MENUQC_BUILTIN_CLIPBOARD_SET,
	MENUQC_BUILTIN_SEARCH_GETFILESIZE,
	MENUQC_BUILTIN_SEARCH_GETFILEMTIME,
	MENUQC_BUILTIN_CLIPBOARD_GET,
	MENUQC_BUILTIN_JSON_PARSE,
	MENUQC_BUILTIN_JSON_FREE,
	MENUQC_BUILTIN_JSON_GET_VALUE_TYPE,
	MENUQC_BUILTIN_JSON_GET_INTEGER,
	MENUQC_BUILTIN_JSON_GET_FLOAT,
	MENUQC_BUILTIN_JSON_GET_STRING,
	MENUQC_BUILTIN_JSON_FIND_OBJECT_CHILD,
	MENUQC_BUILTIN_JSON_GET_LENGTH,
	MENUQC_BUILTIN_JSON_GET_CHILD_AT_INDEX,
	MENUQC_BUILTIN_JSON_GET_NAME,
	CSQCVM_BUILTIN_ITOF,
	CSQCVM_BUILTIN_FTOI,
	MENUQC_BUILTIN_FWRITE,
	MENUQC_BUILTIN_REMOVEINSTANT,
	MENUQC_BUILTIN_FINDENTITYFIELD,
	MENUQC_BUILTIN_ENTITYFIELDREF,
	MENUQC_BUILTIN_OPENURL,
	MENUQC_BUILTIN_URI_AUTH_NEW,
	MENUQC_BUILTIN_URI_AUTH_GET
};

extern const csqcvm_namedbuiltins_t csqcvm_csprogs_named; // csprogs.dat names

void CSQCVM_ResolveNamedBuiltins(pr1vm_t *vm, const csqcvm_namedbuiltins_t *named); // run by the loader

// Every member builtin of the extension is registered and no stub. menu: the VM has
// the menu numbers, and the name matches in any case.
qbool CSQCVM_HasExtension(pr1vm_t *vm, const char *name, qbool menu);

// The builtins menu.dat shares with csprogs.dat, under menu numbers.
void CSQCVM_RegisterMenuBuiltins(pr1vm_t *vm);

// Validates and loads a v6 progs and resolves its `#0` names; label starts the
// rejections ("CSQC: csprogs.dat"). The host pads vm->globals by two zero words.
// allow_no_fields accepts a module without entity fields (edict_size 0).
qbool PR1VM_LoadClientV6(pr1vm_t *vm, const byte *data, int filesize, const char *label, qbool allow_no_fields, const csqcvm_namedbuiltins_t *named);

// A name a module may give a cvar or a command: shorter than CSQCVM_MAX_NAME, and none
// of the characters that end or change a word on a command line or in a config.
#define CSQCVM_MAX_NAME 128
qbool CSQCVM_ValidName(const char *name);

// Our limits on the commands and the cvars one loaded module makes.
#define CSQCVM_MAX_COMMANDS 256
#define CSQCVM_MAX_CVARS 1024

// Builtin argument and return helpers on the executing VM (PR1VM_Active); idx
// counts arguments, ofs is a globals offset (OFS_PARM0, ...).
pr1vm_t *CSQCVM_Active(void);
char *CSQCVM_Str(int ofs);
void CSQCVM_SetRetStr(char *s);
char *CSQCVM_VarString(int first); // arguments first.. concatenated (static buffer)
// The field a .field argument names as a word offset; a bad one is fatal, -1 if that returns.
int CSQCVM_ArgField(int ofs, const char *func);
int CSQCVM_ArgInt(int idx);
char *CSQCVM_ArgStr(int idx);

// Out of range and NaN give INT_MIN, as an x86 conversion does.
int CSQCVM_DoubleToInt(double d);

// The view properties of setproperty and getproperty, by their standard numbers.
enum {
	VF_MIN = 1, // viewport top-left (x, y)
	VF_MIN_X = 2,
	VF_MIN_Y = 3,
	VF_SIZE = 4, // viewport (width, height)
	VF_SIZE_X = 5,
	VF_SIZE_Y = 6,
	VF_VIEWPORT = 7, // set as MIN and SIZE, read as SIZE
	VF_FOV = 8, // (fov_x, fov_y)
	VF_FOV_X = 9,
	VF_FOV_Y = 10,
	VF_ORIGIN = 11,
	VF_ORIGIN_X = 12,
	VF_ORIGIN_Y = 13,
	VF_ORIGIN_Z = 14,
	VF_ANGLES = 15,
	VF_ANGLES_X = 16,
	VF_ANGLES_Y = 17,
	VF_ANGLES_Z = 18,
	VF_DRAWWORLD = 19,
	VF_DRAWENGINESBAR = 20,
	VF_DRAWCROSSHAIR = 21,
	VF_CARTESIAN_ANGLES = 22,
	VF_MINDIST = 23,
	VF_MAXDIST = 24,
	VF_CL_VIEWANGLES = 33,
	VF_CL_VIEWANGLES_X = 34,
	VF_CL_VIEWANGLES_Y = 35,
	VF_CL_VIEWANGLES_Z = 36,
	VF_PERSPECTIVE = 200,
	VF_ACTIVESEAT = 202,
	VF_AFOV = 203,
	VF_SCREENVSIZE = 204,
	VF_SCREENPSIZE = 205,
	VF_VIEWENTITY = 206
};

// Bits of an entity's .renderflags. QuakeC calls them RF_*, which here names the
// renderer's own flags.
enum {
	CSQCRF_VIEWMODEL = 1,
	CSQCRF_ADDITIVE = 8,
	CSQCRF_NOSHADOW = 32
};

#endif /* CSQC_VM_H */
