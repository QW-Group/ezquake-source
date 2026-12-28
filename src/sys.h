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
// sys.h -- non-portable functions

#include <stdint.h>
#include <stdio.h>

#include "q_platform.h"

#ifndef SERVERONLY
#define Sys_MSleep(x) SDL_Delay(x)
#elif defined(_WIN32)
#define Sys_MSleep(x) Sleep(x)
#else
#define Sys_MSleep(x) usleep((x) * 1000)
#endif

#ifndef _WIN32
#define DWORD unsigned int
#define WINAPI
#ifndef MAX_PATH
	#define MAX_PATH (1024)
#endif
#define _MAX_FNAME 1024
#define _MAX_EXT 64
#define _MAX_DIR 1024

typedef void *DL_t;
#else
typedef HMODULE DL_t;
#endif

DL_t Sys_DLOpen(const char *path);
qbool Sys_DLClose(DL_t dl);
void *Sys_DLProc(DL_t dl, const char *name);

#include "localtime.h"

#if defined(SERVERONLY) && defined(_WIN32)
typedef CRITICAL_SECTION sys_mutex_t;
#elif defined(SERVERONLY)
#include <pthread.h>
typedef pthread_mutex_t sys_mutex_t;
#else
#include <SDL3/SDL.h>
typedef SDL_Mutex *sys_mutex_t;
#endif

qbool Sys_MutexInit(sys_mutex_t *mutex);
void Sys_MutexLock(sys_mutex_t *mutex);
void Sys_MutexUnlock(sys_mutex_t *mutex);
qbool Sys_MutexTryLock(sys_mutex_t *mutex);

// create detached thread
int  Sys_CreateDetachedThread(int (*func)(void *), void *data);

// create thread
#ifndef SERVERONLY
SDL_Thread *Sys_CreateThread(int (*func)(void *), void *data);
#endif

#define MAX_PATH_LENGTH 1024

// A name belongs to its iterator until the next call to Next or Close.
// Request metadata separately so name-only searches need no stat calls.
typedef struct sys_dir_s sys_dir_t;
typedef struct {
	int64_t size;
	time_t mtime;
	qbool directory;
	qbool hidden;
} sys_dirinfo_t;

// Open: 1 on success, 0 if the path is missing or not a directory, -1 on error.
// Next: 1 for an entry, 0 at the end, -1 on error. Includes dot entries.
int Sys_DirOpen(const char *path, sys_dir_t **out);
int Sys_DirNext(sys_dir_t *dir, const char **name);
qbool Sys_DirInfo(sys_dir_t *dir, sys_dirinfo_t *info);
#ifdef _WIN32
// FindFirstFile already reports the link itself.
#define Sys_DirIsSymlink(dir) false
#else
qbool Sys_DirIsSymlink(sys_dir_t *dir);
#endif
void Sys_DirClose(sys_dir_t *dir);

typedef struct sys_dirent_s
{
    int directory;
    int hidden;
    char fname[MAX_PATH_LENGTH];
    unsigned int size;
    SYSTEMTIME time;
} sys_dirent; 

#ifdef _WIN32
typedef HANDLE SysDirEnumHandle;
#else
typedef unsigned long SysDirEnumHandle;
#endif

char *Sys_fullpath(char *absPath, const char *relPath, int maxLength);
// Resolves against the current directory. The path need not exist.
qbool Sys_AbsolutePath(const char *path, char *absolute, size_t size);
SysDirEnumHandle  Sys_ReadDirFirst(sys_dirent *);               // 0 if failed
int            Sys_ReadDirNext(SysDirEnumHandle, sys_dirent *); // 0 if failed (EOF)
void           Sys_ReadDirClose(SysDirEnumHandle);
int    Sys_chdir (const char *path);
char * Sys_getcwd (char *buf, int bufsize);


// file IO
void Sys_mkdir (const char *path);
int Sys_remove (char *path);
// Opens a regular file for binary reading.
FILE *Sys_FOpenRegular(const char *path);
// Creates a new binary file for writing. On failure, returns NULL and sets errno.
FILE *Sys_FOpenExclusive(const char *path);
// Returns zero on success, EEXIST if the destination exists, or another error.
int Sys_RenameNoReplace(const char *source, const char *destination);
typedef int (*sys_enum_cb_t)(char *name, int64_t size, void *data);

// Zero stops the search at the callback's request. A partial listing
// still permits continuing the search but cannot rule out a file.
#define SYS_ENUM_INCOMPLETE (-1)
int Sys_EnumerateFiles(const char *gpath, const char *match, sys_enum_cb_t func, void *parm);

// an error will cause the entire program to exit
void Sys_Error (const char *error, ...);

// send text to the console
void Sys_Printf (char *fmt, ...);

void Sys_Quit (void);

double Sys_DoubleTime (void);
uint64_t Sys_TimestampMilliseconds(void);


// Perform Key_Event() callbacks until the input que is empty
void Sys_SendKeyEvents (void);
// Some events (mouse wheel in particular) we won't get a secondary 'up/stop' event, so
//   we flag & execute them here, after any commands have been sent to the server
void Sys_SendDeferredKeyEvents(void);

void Sys_Init (void);

#ifdef SERVERONLY
char *Sys_ConsoleInput(void);
void Sys_Restart(void);
#ifndef _WIN32
void Sys_ExecServer(char **argv);
#endif
#endif

wchar *Sys_GetClipboardTextW(void);
void Sys_CopyToClipboard(const char *);

void Sys_GetFullExePath(char *path, unsigned int path_length, int long_name);

// Inter Process Call functions.
void Sys_InitIPC(void);
void Sys_ReadIPC(void);
void Sys_CloseIPC(void);
unsigned int Sys_SendIPC(const char *buf);
void Sys_RegisterQWURLProtocol_f(void);

// Semaphore functions
#ifdef _WIN32
typedef HANDLE sem_t;
#else
#include <semaphore.h>
#endif
int Sys_SemInit(sem_t *sem, int value, int max_value);
int Sys_SemWait(sem_t *sem);
int Sys_SemPost(sem_t *sem);
int Sys_SemDestroy(sem_t *sem);

// Timer Resolution
// On windows to Sleep(1) really take only 1 ms it is necessary to explicitly request
// such a high precision, otherwise the thread would sleep for much higher time (materials mention 18 ms or 50 ms)
// This interface allows to request a temporary increased resolution of the timer device
typedef struct timerresolution_session_s {
	int set;
	unsigned int interval;
} timerresolution_session_t;

#ifdef _WIN32

// for initialization of the session structure
void Sys_TimerResolution_InitSession(timerresolution_session_t * s);

// request minimum timer resolution for given session
// call this before a block in which you are using Sleep() with low argument value
void Sys_TimerResolution_RequestMinimum(timerresolution_session_t * s);

// release the requested resolution for this session
// lets timer device use lower resolution
// always call this after you don't need precise Sleep anymore!
void Sys_TimerResolution_Clear(timerresolution_session_t * s);

// Cancel deadkey combination for keyboards where console toggle is also deadkey
void Sys_CancelDeadKey (void);

void Sys_CheckQWProtocolHandler(void);

#else // NOT _WIN32 below

// not implemented on other platforms
#define Sys_CheckQWProtocolHandler(x)
#define Sys_TimerResolution_InitSession(x)
#define Sys_TimerResolution_RequestMinimum(x)
#define Sys_TimerResolution_Clear(x)

#endif

// MVDSV compatibility

#define MAX_DIRFILES 4096
#define MAX_DEMO_NAME 196

typedef struct
{
	char	name[MAX_DEMO_NAME];
	int64_t size;
	int	time;
	qbool	isdir; //bliP: list dir
} file_t;

typedef struct
{
	file_t *files;
	int64_t size; // summed over all files, which can exceed 2 GB
	int	numfiles;
	int	numdirs;
	qbool matched; // Includes names too long to store in files.
	qbool names_incomplete; // Some matching names could not be reported.
	qbool incomplete; // Some names or their metadata are missing.
} dir_t;

#ifdef _WIN32
#define Sys_OpenSocket(family, type, protocol) \
	WSASocket((family), (type), (protocol), NULL, 0, WSA_FLAG_NO_HANDLE_INHERIT | WSA_FLAG_OVERLAPPED)
#define Sys_AcceptSocket accept
#define Sys_RunCommand system
#else
#include <sys/socket.h>
int Sys_OpenSocket(int family, int type, int protocol);
int Sys_AcceptSocket(int listener, struct sockaddr *address, socklen_t *length);
int Sys_RunCommand(const char *command);
#endif
int		Sys_Script (const char *path, const char *args);

int		Sys_rmdir (const char *path);
dir_t	Sys_listdir (const char *path, const char *ext, int sort_type);
dir_t	Sys_listdir_no_metadata (const char *path, const char *ext);

int		Sys_compare_by_date (const void *a, const void *b);
int		Sys_compare_by_name (const void *a, const void *b);
#define SORT_NO			0
#define SORT_BY_DATE	1
#define SORT_BY_NAME	2

#define ARRAY_LEN(x)		(sizeof(x) / sizeof(*(x)))

// library loading.

typedef struct
{
	void **funcptr;
	char *name;
} dllfunction_t;

typedef void *dllhandle_t;

dllhandle_t *Sys_LoadLibrary(const char *name, dllfunction_t *funcs);
void Sys_CloseLibrary(dllhandle_t *lib);
void *Sys_GetAddressForName(dllhandle_t *module, const char *exportname);

void Sys_CvarInit(void);

const char* Sys_FontsDirectory(void);
const char* Sys_HomeDirectory(void);
