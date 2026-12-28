#include "quakedef.h"
#include "sb_backend.h"
#include "sb_source_file.h"
#include "vfs.h"
#include "sb_source_worker.h"
#include "sb_list.h"
#include "sb_list_dns.h"
#include "sb_route_worker.h"
#include "teamplay.h"
#include <SDL3/SDL.h>
#include <inttypes.h>

typedef struct sb_source_s {
	struct sb_source_s *next;
	sb_browser_source_t info;
	uint64_t load_revision;
	qbool apply_on_failure, activation_pending, retry_if_empty;
	sb_addresses_t list;
	sb_list_input_t file_input, resolved_names;
	qbool game_file, relative_file, file_names_pending, load_cache_only;
	char location[MAX_OSPATH], path[MAX_OSPATH];
} sb_source_t;

typedef enum {
	SB_REFRESH_FILE,
	SB_REFRESH_SELECTION,
	SB_RESTORE_SELECTION,
	SB_SELECT_SOURCE,
	SB_TOGGLE_SOURCE,
	SB_MARK_SOURCES
} sb_command_kind_t;

typedef struct {
	sb_command_kind_t kind;
	sb_source_id_t source_id;
	const char *path;
	sb_source_marks_t marks;
} sb_command_t;

typedef struct sb_source_mark_s {
	struct sb_source_mark_s *next;
	char name[SB_SOURCE_NAME];
} sb_source_mark_t;

typedef enum {
	SB_KEEP_SOURCE_SELECTION,
	SB_CLEAR_SOURCE_SELECTION,
	SB_DEFAULT_SOURCE_SELECTION
} sb_source_selection_base_t;

// The client thread owns the catalog and view. File commands run on that
// thread, and the menu takes ownership of finished source requests.
static sb_source_t *sb_sources;
static sb_list_input_t sb_unbound;
static qbool sb_unbound_selected;
#define SB_UNBOUND_NAME "Unbound"
static uint64_t sb_add_revision;
static uint64_t sb_add_ping_id;
static netadr_t sb_added_address;
static sb_browser_view_t sb_view;
static size_t sb_roster_bytes;
static qbool sb_available;
static sb_catalog_t sb_catalog;
static qbool sb_catalog_read, sb_selection_pending, sb_retry_activation;

typedef enum {
	SB_LIST_NONE = 0,
	SB_LIST_SELECTION,
	SB_LIST_STANDALONE
} sb_list_origin_t;
static sb_list_origin_t sb_list_origin;

typedef enum {
	SB_LIST_PREPARE_FAILED,
	SB_LIST_LOAD_PENDING,
	SB_LIST_READY,
	SB_LIST_POLL_STARTED,
	SB_LIST_POLL_FAILED
} sb_list_result_t;

// Config commands run before the browser and its workers have been initialized.
static struct {
	sb_source_mark_t *marks;
	sb_source_selection_base_t base;
	qbool known;
} sb_source_config;
static uint64_t sb_poll_id, sb_route_id, sb_route_history_revision;
static qbool sb_poll_status, sb_startup_routes_pending;
static unsigned int sb_completion_event;
typedef struct {
	uint64_t id, poll_id;
	enum {
		SB_COMMAND_FILE,
		SB_COMMAND_INFO,
		SB_COMMAND_FULL,
		SB_COMMAND_SOURCES
	} kind;
	enum {
		SB_COMMAND_SOURCES_ONLY,
		SB_COMMAND_REFRESH_SOURCES,
		SB_COMMAND_DELIVER_SOURCES_ONLY,
		SB_COMMAND_DELIVER_REFRESH_SOURCES,
		SB_COMMAND_START_POLL,
		SB_COMMAND_FINAL_SOURCES,
		SB_COMMAND_ABORT_POLL,
		SB_COMMAND_INFO_SOURCES,
		SB_COMMAND_POLL,
		SB_COMMAND_DELIVER_REFRESH
	} stage;
} sb_refresh_command_t;
static sb_refresh_command_t sb_refresh_command;
static struct {
	uint64_t id;
	netadr_t address;
} sb_row_request;
static sb_source_id_t sb_next_source_id;
static uint64_t sb_next_load_revision, sb_standalone_revision;
static sb_route_table_t sb_routes;
// Per-destination choices belong to one published table, never to the shared ping tree.
static sb_proxy_route_t **sb_proxy_routes;
static void SB_IgnoreProxyChanged(cvar_t *var, char *value, qbool *cancel);
static void SB_MasterCacheChanged(cvar_t *var, char *value, qbool *cancel)
{
	SB_LoadSetMasterCache(Q_atof(value) != 0);
}

cvar_t sb_findroutes = { "sb_findroutes", "0" };
cvar_t sb_pings = { "sb_pings", "3" };
cvar_t sb_pingtimeout = { "sb_pingtimeout", "1000" };
cvar_t sb_pingspersec = { "sb_pingspersec", "300" };
cvar_t sb_inforetries = { "sb_inforetries", "3" };
cvar_t sb_infotimeout = { "sb_infotimeout", "1000" };
cvar_t sb_infospersec = { "sb_infospersec", "300" };
cvar_t sb_masterretries = { "sb_masterretries", "3" };
cvar_t sb_mastertimeout = { "sb_mastertimeout", "1000" };
static cvar_t sb_proxinfopersec = { "sb_proxinfopersec", "100" };
static cvar_t sb_ignore_proxy = { "sb_ignore_proxy", "", 0, SB_IgnoreProxyChanged };
static cvar_t sb_autoupdate = { "sb_autoupdate", "1" };
static cvar_t sb_mastercache = { "sb_mastercache", "1", 0, SB_MasterCacheChanged };
static cvar_t sb_sourcevalidity = { "sb_sourcevalidity", "30" };
static char sb_standalone_path[MAX_OSPATH];
static sb_list_input_t sb_standalone_names;

static qbool SB_CommandActive(void)
{
	return sb_refresh_command.id && sb_refresh_command.id == sb_view.id;
}

static void SB_RevokeRefreshCommand(void)
{
	sb_refresh_command = (sb_refresh_command_t){ 0 };
}

static qbool SB_FileCommandActive(void)
{
	return SB_CommandActive() && sb_refresh_command.kind == SB_COMMAND_FILE;
}

static qbool SB_PollCommandActive(void)
{
	return SB_CommandActive() && sb_refresh_command.stage == SB_COMMAND_POLL;
}

static qbool SB_SourcesCommandActive(void)
{
	return SB_CommandActive() && (sb_refresh_command.stage == SB_COMMAND_SOURCES_ONLY ||
	                              sb_refresh_command.stage == SB_COMMAND_REFRESH_SOURCES);
}

static qbool SB_PollQueued(void)
{
	return SB_CommandActive() && (sb_refresh_command.stage == SB_COMMAND_START_POLL ||
	                              sb_refresh_command.stage == SB_COMMAND_ABORT_POLL);
}

static qbool SB_WaitingForFinalSources(void)
{
	return SB_CommandActive() && sb_refresh_command.stage == SB_COMMAND_FINAL_SOURCES;
}

// Only the initial source phases can queue a trigger. Suppress automatic
// polls through delivery and any further loads selected by the trigger.
static qbool SB_DeferSelectionPoll(void)
{
	return SB_SourcesCommandActive() || SB_PollQueued() || SB_WaitingForFinalSources() ||
	       (SB_CommandActive() && (sb_refresh_command.stage == SB_COMMAND_DELIVER_REFRESH_SOURCES ||
	                               sb_refresh_command.stage == SB_COMMAND_DELIVER_SOURCES_ONLY));
}

static qbool SB_WaitingForInfoSources(void)
{
	return SB_CommandActive() && sb_refresh_command.stage == SB_COMMAND_INFO_SOURCES;
}

static qbool SB_SelectedCachePending(void)
{
	const sb_source_t *source;

	for (source = sb_sources; source && sb_view.source_pending; source = source->next) {
		if (source->info.selected && source->load_cache_only)
			return true;
	}
	return false;
}

static qbool SB_StatusNeedsFullRefresh(void)
{
	const sb_source_t *source;
	qbool cached = false;

	if (sb_list_origin == SB_LIST_SELECTION) {
		for (source = sb_sources; source; source = source->next) {
			if (!source->info.selected)
				continue;
			// A cancelled or failed reload leaves the last accepted file in use.
			if (source->info.kind == SB_SOURCE_FILE && source->info.last_loaded > 0)
				continue;
			// A passive restore skips file DNS even when another source supplied cached rows.
			if (source->file_names_pending && !source->load_revision)
				return true;
			// Retry a failed first load, but respect a successfully loaded empty list.
			if (!sb_view.count && (source->retry_if_empty || source->info.status == SB_SOURCE_FAILED) &&
			    (sb_view.status == SB_COMPLETE || sb_view.status == SB_SOURCE_ERROR || sb_view.status == SB_CANCELLED))
				return true;
			if (source->info.kind != SB_SOURCE_FILE && source->list.count)
				cached = true;
		}
	}
	if (sb_view.status != SB_IDLE)
		return !sb_view.rows_revision;
	return !sb_view.count || !cached;
}

static void SB_ReplaceSourceLoad(sb_source_t *source, sb_load_request_t *request);
static void SB_CancelRowStatus(void);
static void SB_StopPoll(void);
static void SB_FinishSourcesCommand(void);
static void SB_AbortSourcesCommand(void);
static void SB_StartFinalPoll(void);
static sb_list_result_t SB_StartStatusPoll(void);
static qbool SB_QueueSourceLoad(sb_source_t *source);
static void SB_TakeRoutes(void);
static void SB_TakeStartupRoutes(void);
static qbool SB_StartSourcesCommand(qbool refresh);
static qbool SB_ApplySourceUpdates(qbool updated, qbool poll);

static sb_source_t *SB_FindSource(const char *name)
{
	sb_source_t *source;

	for (source = sb_sources; source; source = source->next) {
		if (!strcasecmp(source->info.name, name))
			return source;
	}
	return NULL;
}

static sb_source_t *SB_FindSourceById(sb_source_id_t id)
{
	sb_source_t *source;

	for (source = sb_sources; source; source = source->next) {
		if (source->info.id == id)
			return source;
	}
	return NULL;
}

static qbool SB_SourceConfigPending(void)
{
	return sb_source_config.base != SB_KEEP_SOURCE_SELECTION || sb_source_config.marks != NULL;
}

static void SB_ClearSourceMarks(void)
{
	while (sb_source_config.marks) {
		sb_source_mark_t *mark = sb_source_config.marks;

		sb_source_config.marks = mark->next;
		Q_free(mark);
	}
}

static qbool SB_SourceMarked(const char *name)
{
	const sb_source_mark_t *mark;

	for (mark = sb_source_config.marks; mark; mark = mark->next) {
		if (!strcasecmp(mark->name, name))
			return true;
	}
	return false;
}

static void SB_SourceUnmarkAll_f(void)
{
	SB_ClearSourceMarks();
	sb_source_config.base = SB_CLEAR_SOURCE_SELECTION;
}

static void SB_QueueSourceMark(const char *name)
{
	sb_source_mark_t *mark;

	if (SB_SourceMarked(name))
		return;
	mark = Q_malloc(sizeof(*mark));
	strlcpy(mark->name, name, sizeof(mark->name));
	mark->next = sb_source_config.marks;
	sb_source_config.marks = mark;
}

static void SB_SourceMark_f(void)
{
	const char *name = Cmd_Argv(1);

	if (Cmd_Argc() != 2 || !*name || strlen(name) >= SB_SOURCE_NAME) {
		Com_Printf("Usage: sb_sourcemark <source-name>\n");
		return;
	}
	SB_QueueSourceMark(name);
}

void SB_BackendRegisterSourceCommands(void)
{
	Cmd_AddCommand("sb_sourceunmarkall", SB_SourceUnmarkAll_f);
	Cmd_AddCommand("sb_sourcemark", SB_SourceMark_f);
}

void SB_BackendResetSourceSelection(void)
{
	SB_ClearSourceMarks();
	sb_source_config.base = SB_DEFAULT_SOURCE_SELECTION;
}

static qbool SB_IsDefaultSource(const sb_source_t *source)
{
	return !strcmp(source->info.name, "id limbo") ||
	       !strcmp(source->info.name, "QuakeServers.net") ||
	       !strcmp(source->info.name, "Asgaard") ||
	       !strcmp(source->info.name, "Global");
}

static qbool SB_SourceSelectedByConfig(const sb_source_t *source, qbool use_defaults)
{
	return (use_defaults ? SB_IsDefaultSource(source) :
	        sb_source_config.base == SB_KEEP_SOURCE_SELECTION && source->info.selected) ||
	       SB_SourceMarked(source->info.name);
}

static qbool SB_UnboundSelectedByConfig(void)
{
	return (sb_source_config.base != SB_CLEAR_SOURCE_SELECTION && sb_unbound_selected) ||
	       SB_SourceMarked(SB_UNBOUND_NAME);
}

static qbool SB_SourceSelectionKnown(void)
{
	return sb_sources != NULL || sb_source_config.base == SB_CLEAR_SOURCE_SELECTION ||
	       (sb_source_config.base == SB_KEEP_SOURCE_SELECTION && sb_source_config.known);
}

static void SB_WriteSourceMark(FILE *file, const char *name)
{
	if (!strpbrk(name, "\"\r\n"))
		fprintf(file, "sb_sourcemark \"%s\"\n", name);
}

void SB_BackendWriteSourceSelection(FILE *file)
{
	const sb_source_t *source;
	qbool known = SB_SourceSelectionKnown();
	qbool use_defaults = sb_source_config.base == SB_DEFAULT_SOURCE_SELECTION;

	if (use_defaults && !sb_catalog_read) {
		// A partial catalog cannot describe the default selection.
		use_defaults = false;
		known = false;
	}
	if (!known && !sb_source_config.marks && !sb_unbound_selected)
		return;
	fputs("// Selected server browser sources\n", file);
	if (known)
		fputs("sb_sourceunmarkall\n", file);
	if (SB_UnboundSelectedByConfig())
		SB_WriteSourceMark(file, SB_UNBOUND_NAME);
	for (source = sb_sources; source; source = source->next) {
		if (SB_SourceSelectedByConfig(source, use_defaults))
			SB_WriteSourceMark(file, source->info.name);
	}
	if (!sb_catalog_read) {
		const sb_source_mark_t *mark;

		// Keep marks which still need a catalog lookup, without reading files during save.
		for (mark = sb_source_config.marks; mark; mark = mark->next) {
			if (!SB_FindSource(mark->name) && strcasecmp(mark->name, SB_UNBOUND_NAME))
				SB_WriteSourceMark(file, mark->name);
		}
	}
	fputc('\n', file);
}

static void SB_AcceptNames(sb_list_input_t *accepted, sb_list_input_t *input)
{
	SB_ListFree(accepted);
	accepted->names = input->names;
	accepted->name_count = input->name_count;
	input->names = NULL;
	input->name_count = input->name_capacity = 0;
}

static void SB_AcceptList(sb_source_t *source, sb_list_input_t *input, time_t completed_at)
{
	free(source->list.addresses);
	source->list = input->numeric;
	source->info.count = input->numeric.count;
	source->info.last_loaded = completed_at;
	input->numeric = (sb_addresses_t){ 0 };
	input->numeric_capacity = 0;
	SB_AcceptNames(&source->resolved_names, input);
}

static void SB_SetFileInput(sb_source_t *source, sb_list_input_t *input)
{
	SB_ListFree(&source->file_input);
	source->file_names_pending = input->name_count != 0;
	if (input->name_count) {
		source->file_input = *input;
		*input = (sb_list_input_t){ 0 };
	} else {
		SB_AcceptList(source, input, time(NULL));
		if (source->info.status != SB_SOURCE_LOADING)
			source->info.status = SB_SOURCE_READY;
	}
}

static void SB_ResolveSourceFile(sb_source_t *source)
{
	char loose[MAX_OSPATH], game[MAX_OSPATH];
	const char *path = source->location;
	FILE *file;

	source->game_file = false;
	source->path[0] = 0;
	if (source->relative_file) {
		if (!FS_FormatOSPath(game, sizeof(game), "sb/%s", path) ||
		    !FS_FormatOSPath(loose, sizeof(loose), "%s/ezquake/%s", com_basedir, game))
			return;
		file = Sys_FOpenRegular(loose);
		if (file)
			fclose(file);
		else if (errno == ENOENT) {
			char *p;

			source->game_file = true;
			strlcpy(source->path, game, sizeof(source->path));
			// FS_FLocateFile expects the same separators FS_OpenVFS uses internally.
			for (p = source->path; *p; ++p) {
				if (*p == '\\')
					*p = '/';
			}
			return;
		}
		path = loose;
	}
	if (!Sys_fullpath(source->path, path, sizeof(source->path)))
		strlcpy(source->path, path, sizeof(source->path));
}

static qbool SB_LoadSource(sb_source_t *source)
{
	sb_list_input_t list = { 0 };
	qbool ok, editable = false;

	SB_ResolveSourceFile(source);
	ok = *source->path && (source->game_file ? SB_ListReadGameFile(source->path, &list) :
	                       SB_ListFileRead(source->path, &list, &editable));
	source->info.editable = ok && editable;
	if (!ok) {
		SB_ListFree(&list);
		SB_ListFree(&source->file_input);
		source->file_names_pending = false;
		source->info.status = SB_SOURCE_FAILED;
		return false;
	}
	SB_SetFileInput(source, &list);
	return true;
}

static qbool SB_IsHTTP(const char *path)
{
	return !strncasecmp(path, "http://", 7) || !strncasecmp(path, "https://", 8);
}

static sb_source_definition_t SB_Definition(const sb_source_t *source)
{
	sb_source_definition_t definition = { .kind = source->info.kind, .relative_file = source->relative_file };

	strlcpy(definition.name, source->info.name, sizeof(definition.name));
	strlcpy(definition.location, source->location, sizeof(definition.location));
	return definition;
}

static void SB_FreeSource(sb_source_t *source)
{
	free(source->list.addresses);
	SB_ListFree(&source->file_input);
	SB_ListFree(&source->resolved_names);
	Q_free(source);
}

static sb_source_t *SB_NewSource(const sb_source_definition_t *definition)
{
	sb_source_t *source = Q_calloc(1, sizeof(*source));

	strlcpy(source->info.name, definition->name, sizeof(source->info.name));
	strlcpy(source->location, definition->location, sizeof(source->location));
	source->info.kind = definition->kind;
	source->relative_file = definition->relative_file;
	if (source->info.kind == SB_SOURCE_FILE)
		SB_LoadSource(source);
	else
		strlcpy(source->path, source->location, sizeof(source->path));
	return source;
}

static qbool SB_SameLocation(const sb_source_t *source, const sb_source_definition_t *definition)
{
	return source->info.kind == definition->kind && source->relative_file == definition->relative_file &&
	       !strcmp(source->location, definition->location);
}

static qbool SB_SameFilePath(const char *a, const char *b)
{
#ifdef _WIN32
	return !strcasecmp(a, b);
#else
	return !strcmp(a, b);
#endif
}

// A relative source may still be using FS_GAME when its local override appears.
static qbool SB_GameFileMatches(const char *game, const char *path)
{
	char loose[MAX_OSPATH], resolved[MAX_OSPATH];
	flocation_t loc;

	if (FS_FormatOSPath(loose, sizeof(loose), "%s/ezquake/%s", com_basedir, game) &&
	    (SB_SameFilePath(loose, path) ||
	     (Sys_fullpath(resolved, loose, sizeof(resolved)) && SB_SameFilePath(resolved, path))))
		return true;

	// An archive entry has no standalone file path.
	if (!FS_FLocateFile(game, &loc) || loc.search->funcs != &osfilefuncs ||
		!FS_FormatOSPath(loose, sizeof(loose), "%s/%s", (char *)loc.search->handle, loc.rawname)) {
		return false;
	}
	return SB_SameFilePath(Sys_fullpath(resolved, loose, sizeof(resolved)) ? resolved : loose, path);
}

static qbool SB_SourceConflict(const sb_source_t *source, const sb_source_t *other)
{
	if (!strcasecmp(source->info.name, other->info.name))
		return true;
	if (source->info.kind != other->info.kind)
		return false;
	if (source->relative_file == other->relative_file && !strcmp(source->location, other->location))
		return true;
	if (!*source->path || !*other->path)
		return false;
	if (source->info.kind != SB_SOURCE_FILE)
		return !strcmp(source->path, other->path);
	if (source->game_file != other->game_file)
		return source->game_file ? SB_GameFileMatches(source->path, other->path) :
		       SB_GameFileMatches(other->path, source->path);
	return SB_SameFilePath(source->path, other->path);
}

static sb_source_t *SB_RegisterSource(const sb_source_definition_t *definition)
{
	sb_source_t *source = SB_NewSource(definition), **last;

	if (source->info.status == SB_SOURCE_FAILED) {
		SB_FreeSource(source);
		return NULL;
	}
	for (last = &sb_sources; *last; last = &(*last)->next) {
		if (SB_SourceConflict(source, *last)) {
			SB_FreeSource(source);
			return NULL;
		}
	}
	source->info.selected = !sb_sources && !sb_source_config.known;
	source->info.id = ++sb_next_source_id;
	*last = source;
	return source;
}

static qbool SB_ReadDefinition(const sb_source_definition_t *definition, void *context)
{
	sb_source_t **pending = context;
	sb_source_t *source = SB_NewSource(definition), **last;

	for (last = pending; *last; last = &(*last)->next) {
		if (SB_SourceConflict(source, *last)) {
			Com_Printf("Duplicate source '%s' conflicts with '%s' in sources.txt, skipping\n",
			           source->info.name, (*last)->info.name);
			SB_FreeSource(source);
			return false;
		}
	}
	source->info.id = ++sb_next_source_id;
	*last = source;
	return true;
}

static qbool SB_ReadCatalog(void)
{
	sb_source_t *pending = NULL, **tail = &sb_sources;

	if (!SB_CatalogRead(&sb_catalog, SB_ReadDefinition, &pending)) {
		while (pending) {
			sb_source_t *next = pending->next;

			SB_FreeSource(pending);
			pending = next;
		}
		sb_view.catalog_error = true;
		return false;
	}
	// Disk definitions take precedence over conflicting early console additions.
	while (*tail) {
		sb_source_t *early = *tail, *disk = pending;

		while (disk && !SB_SourceConflict(disk, early))
			disk = disk->next;
		if (disk) {
			disk->info.selected |= early->info.selected;
			// Only the mark transfers. The disk definition has not had a load attempt.
			disk->activation_pending = disk->info.selected &&
			                           (disk->info.kind != SB_SOURCE_FILE || disk->file_names_pending);
			*tail = early->next;
			SB_ReplaceSourceLoad(early, NULL);
			SB_FreeSource(early);
		} else {
			tail = &early->next;
		}
	}
	*tail = pending;
	sb_catalog_read = true;
	sb_view.catalog_error = false;
	return true;
}

static qbool SB_ApplySourceConfig(qbool retry_catalog, qbool load_new, qbool *selection_changed)
{
	qbool ok = true;
	qbool had_sources = sb_sources != NULL;
	qbool loaded = !sb_catalog_read && (retry_catalog || !sb_view.catalog_error) && SB_ReadCatalog();
	sb_source_t *source;
	qbool changed = (loaded && sb_sources) || sb_source_config.base != SB_KEEP_SOURCE_SELECTION;
	qbool use_defaults = sb_source_config.base == SB_DEFAULT_SOURCE_SELECTION ||
	                     (!had_sources && !sb_source_config.known && sb_source_config.base == SB_KEEP_SOURCE_SELECTION);
	qbool unbound = SB_UnboundSelectedByConfig();

	if (selection_changed)
		*selection_changed = false;
	if (!sb_catalog_read || (!loaded && !SB_SourceConfigPending()))
		return sb_catalog_read;
	changed |= unbound != sb_unbound_selected && sb_unbound.numeric.count;
	sb_unbound_selected = unbound;
	for (source = sb_sources; source; source = source->next) {
		qbool selected = SB_SourceSelectedByConfig(source, use_defaults);
		qbool added = selected && !source->info.selected;

		changed |= selected != source->info.selected;
		source->info.selected = selected;
		// An early name lookup can apply the initial marks without starting any loads.
		if (!selected || added)
			source->activation_pending = selected && !load_new && !source->load_revision &&
			                             (source->file_names_pending ||
			                              (source->info.kind != SB_SOURCE_FILE && source->info.last_loaded <= 0));
		// An unchanged source already had its chance, including a failed attempt.
		if (load_new && ok && added && (source->file_names_pending || source->info.last_loaded <= 0))
			ok = SB_QueueSourceLoad(source);
	}
	sb_source_config.known = SB_SourceSelectionKnown();
	SB_ClearSourceMarks();
	sb_source_config.base = SB_KEEP_SOURCE_SELECTION;
	sb_selection_pending |= changed;
	if (selection_changed)
		*selection_changed = changed;
	return ok;
}

static qbool SB_PrepareSourceSelection(qbool retry_catalog)
{
	qbool changed;

	SB_ApplySourceConfig(retry_catalog, false, &changed);
	return changed;
}

static sb_browser_source_t SB_UnboundInfo(void)
{
	return (sb_browser_source_t){
		.id = SB_UNBOUND_SOURCE_ID, .name = SB_UNBOUND_NAME, .count = sb_unbound.numeric.count,
		.selected = sb_unbound_selected, .kind = SB_SOURCE_UNBOUND, .status = SB_SOURCE_READY
	};
}

static qbool SB_ApplySourceCommand(const sb_command_t *command)
{
	sb_source_t *source;
	qbool ok = true;

	if (command->kind == SB_RESTORE_SELECTION)
		return true;
	if (command->kind == SB_MARK_SOURCES) {
		if (sb_unbound.numeric.count)
			sb_unbound_selected = command->marks == SB_MARK_INVERT ? !sb_unbound_selected : command->marks == SB_MARK_ALL;
		for (source = sb_sources; source; source = source->next)
			source->info.selected = command->marks == SB_MARK_INVERT ? !source->info.selected : command->marks == SB_MARK_ALL;
		return true;
	}
	if (command->kind == SB_REFRESH_SELECTION) {
		for (source = sb_sources; source; source = source->next) {
			if (source->info.selected && source->info.kind == SB_SOURCE_FILE && !SB_LoadSource(source))
				ok = false;
		}
		return ok;
	}
	if (command->source_id == SB_UNBOUND_SOURCE_ID) {
		if (!sb_unbound.numeric.count)
			return false;
		sb_unbound_selected = command->kind == SB_SELECT_SOURCE || !sb_unbound_selected;
		return true;
	}
	source = SB_FindSourceById(command->source_id);
	if (!source)
		return false;
	if (command->kind == SB_SELECT_SOURCE) {
		sb_source_t *item;

		sb_unbound_selected = false;
		for (item = sb_sources; item; item = item->next)
			item->info.selected = item == source;
	} else {
		source->info.selected = !source->info.selected;
	}
	return true;
}

static qbool SB_Selection(sb_addresses_t *list)
{
	const sb_source_t *source;
	size_t count = sb_unbound_selected ? sb_unbound.numeric.count : 0;

	for (source = sb_sources; source; source = source->next) {
		if (!source->info.selected)
			continue;
		if (source->list.count > SIZE_MAX / sizeof(*list->addresses) - count)
			return false;
		count += source->list.count;
	}
	if (!count)
		return true;
	list->addresses = malloc(count * sizeof(*list->addresses));
	if (!list->addresses)
		return false;
	if (sb_unbound_selected && sb_unbound.numeric.count) {
		list->count = sb_unbound.numeric.count;
		memcpy(list->addresses, sb_unbound.numeric.addresses, list->count * sizeof(*list->addresses));
	}
	for (source = sb_sources; source; source = source->next) {
		if (source->info.selected && source->list.count) {
			memcpy(list->addresses + list->count, source->list.addresses, source->list.count * sizeof(*list->addresses));
			list->count += source->list.count;
		}
	}
	SB_SortUnique(list);
	return true;
}

static int SB_CompareRows(const void *address, const void *row)
{
	return SB_CompareAddresses(address, &((const sb_browser_row_t *)row)->address);
}

static size_t SB_SourceViewCount(qbool has_unbound)
{
	const sb_source_t *source;
	size_t count = has_unbound;

	for (source = sb_sources; source; source = source->next)
		++count;
	return count;
}

static qbool SB_UpdateSources(void)
{
	const sb_source_t *source;
	size_t count = SB_SourceViewCount(sb_unbound.numeric.count != 0), i;

	if (!count) {
		free(sb_view.sources);
		sb_view.sources = NULL;
		sb_view.source_count = 0;
	} else if (count != sb_view.source_count) {
		sb_browser_source_t *infos = realloc(sb_view.sources, count * sizeof(*infos));

		if (!infos)
			return false;
		sb_view.sources = infos;
		sb_view.source_count = count;
	}
	for (source = sb_sources, i = 0; source; source = source->next, ++i)
		sb_view.sources[i] = source->info;
	if (sb_unbound.numeric.count)
		sb_view.sources[i] = SB_UnboundInfo();
	++sb_view.source_revision;
	return true;
}

static qbool SB_SelectionChanged(const sb_addresses_t *list)
{
	size_t i;

	if (list->count != sb_view.count)
		return true;
	for (i = 0; i < list->count; ++i) {
		if (SB_CompareAddresses(&list->addresses[i], &sb_view.rows[i].address))
			return true;
	}
	return false;
}

static void SB_FreeRows(void)
{
	size_t i;

	for (i = 0; i < sb_view.count; ++i) {
		const sb_roster_t *roster = sb_view.rows[i].roster;

		sb_roster_bytes -= SB_RosterSize(roster);
		free((void *)roster);
		free(sb_view.rows[i].serverinfo);
	}
	free(sb_view.rows);
}

static const sb_server_info_t sb_unknown_info = {
	.players = -1, .spectators = -1, .maxclients = -1, .fraglimit = -1, .timelimit = -1
};

static qbool SB_CreateRows(const sb_addresses_t *list, sb_browser_row_t **out)
{
	sb_browser_row_t *rows = NULL;
	size_t i;

	if (list->count) {
		if (list->count > SIZE_MAX / sizeof(*rows))
			return false;
		rows = calloc(list->count, sizeof(*rows));
		if (!rows)
			return false;
	}
	for (i = 0; i < list->count; ++i) {
		rows[i].address = list->addresses[i];
		rows[i].info = sb_unknown_info;
	}
	*out = rows;
	return true;
}

unsigned int SB_BackendInfoTimeout(void)
{
	return bound(1, sb_infotimeout.integer, 60000);
}

static double SB_ProxyQueryInterval(void)
{
	return 1.0 / fmax(1.0, sb_proxinfopersec.value);
}

static sb_udp_settings_t SB_UDPSettings(void)
{
	return (sb_udp_settings_t){
		.ping_attempts = bound(1, sb_pings.integer, SB_MAX_PING_ATTEMPTS),
		.ping_timeout_ms = bound(1, sb_pingtimeout.integer, 60000),
		.pings_per_second = bound(1, sb_pingspersec.integer, 1000),
		.status_attempts = bound(0, sb_inforetries.integer, SB_MAX_STATUS_ATTEMPTS),
		.status_timeout_ms = SB_BackendInfoTimeout(),
		.statuses_per_second = bound(1, sb_infospersec.integer, 1000),
		.route_history_revision = sb_route_history_revision,
		.proxy_query_interval = SB_ProxyQueryInterval()
	};
}

static qbool SB_StartPoll(const sb_addresses_t *list)
{
	const sb_udp_settings_t settings = SB_UDPSettings();
	qbool routes;

	if (!list->count)
		return true;
	routes = settings.status_attempts && sb_findroutes.integer && SB_RouteWorkerInit();
	if (settings.status_attempts)
		sb_startup_routes_pending = false;
	sb_poll_id = SB_UDPStart(list->addresses, list->count, routes ? SB_UDP_POLL_ROUTES : SB_UDP_POLL_FULL,
	                       SB_PollCommandActive(), routes ? sb_ignore_proxy.string : "", &settings);
	if (SB_PollCommandActive())
		sb_refresh_command.poll_id = sb_poll_id;
	sb_route_id = routes ? sb_poll_id : 0;
	sb_poll_status = settings.status_attempts != 0;
	return sb_poll_id != 0;
}

static qbool SB_StartupRoutesMatch(const sb_route_table_t *table)
{
	size_t i;

	if (!sb_view.rows_revision)
		return true;
	if (table->job->count != sb_view.count)
		return false;
	for (i = 0; i < sb_view.count; ++i) {
		if (SB_CompareAddresses(&sb_view.rows[i].address, &table->job->targets[i].address))
			return false;
	}
	return true;
}

static void SB_ClearRoutes(void)
{
	size_t i;

	if (sb_proxy_routes) {
		for (i = 0; i < sb_routes.job->count; ++i)
			Q_free(sb_proxy_routes[i]);
		Q_free(sb_proxy_routes);
	}
	SB_RouteTableFree(&sb_routes);
}

static void SB_ValidateStartupRoutes(void)
{
	if (sb_routes.result && !sb_routes.id && !SB_SelectedCachePending() && !SB_StartupRoutesMatch(&sb_routes)) {
		SB_ClearRoutes();
		++sb_view.ping_revision;
	}
}

static void SB_DropStartupRoutes(void)
{
	if (sb_startup_routes_pending)
		SB_RouteWorkerInvalidate(UINT64_MAX, false);
	sb_startup_routes_pending = false;
	if (!sb_routes.id)
		SB_ClearRoutes();
}

static void SB_RecordRefreshCompletion(void)
{
	if (sb_view.status == SB_COMPLETE)
		sb_view.refresh_completed_at = Sys_DoubleTime();
}

static void SB_PublishRows(sb_browser_row_t *rows, size_t count, sb_status_t status, qbool keep_ping)
{
	size_t i;

	if (sb_view.count) {
		for (i = 0; i < count; ++i) {
			sb_browser_row_t *old = bsearch(&rows[i].address, sb_view.rows, sb_view.count, sizeof(*old), SB_CompareRows);

			if (old) {
				// Keep the last status until this endpoint gets its own result.
				rows[i] = *old;
				if (!keep_ping) {
					rows[i].reply = SB_WAITING;
					rows[i].rtt = 0;
				}
				old->roster = NULL;
				old->serverinfo = NULL;
			}
		}
	}
	SB_FreeRows();
	sb_view.rows = rows;
	sb_view.count = count;
	++sb_view.rows_revision;
	SB_ValidateStartupRoutes();
	sb_view.status = status == SB_POLLING && !count ? SB_COMPLETE : status;
	SB_RecordRefreshCompletion();
}

static void SB_SetListOrigin(sb_list_origin_t origin)
{
	sb_list_origin = origin;
	if (origin == SB_LIST_SELECTION)
		sb_selection_pending = false;
}

// Takes ownership of rows. The caller retains the address list.
static sb_list_result_t SB_CommitList(const sb_addresses_t *list, sb_browser_row_t *rows, sb_status_t status,
                                      qbool keep_ping, sb_list_origin_t origin)
{
	qbool changed = SB_SelectionChanged(list);
	qbool restoring_cache = status == SB_IDLE && (!sb_view.id || SB_WaitingForInfoSources());

	// Drain published replies on their original rows, even for an empty replacement.
	SB_StopPoll();
	if (changed)
		++sb_route_history_revision;
	// Startup routes are matched by address once all selected caches arrive.
	if (sb_routes.result && (!sb_findroutes.integer ||
	    (sb_routes.id ? changed : !restoring_cache && sb_inforetries.integer > 0)))
		SB_ClearRoutes();
	SB_SetListOrigin(origin);
	SB_PublishRows(rows, list->count, status, keep_ping || (sb_inforetries.integer <= 0 && !changed));
	if (status != SB_POLLING || !list->count)
		return SB_LIST_READY;
	if (!SB_StartPoll(list))
		return SB_LIST_POLL_FAILED;
	return SB_LIST_POLL_STARTED;
}

static sb_list_result_t SB_ShowList(const sb_addresses_t *list, sb_status_t status, qbool keep_ping,
                                    sb_list_origin_t origin)
{
	sb_browser_row_t *rows;

	if (!SB_CreateRows(list, &rows))
		return SB_LIST_PREPARE_FAILED;
	return SB_CommitList(list, rows, status, keep_ping, origin);
}

static qbool SB_ReplaceRoster(sb_browser_row_t *row, sb_roster_t *roster)
{
	const sb_roster_t *old = row->roster;
	size_t size = SB_RosterSize(roster);
	qbool changed;

	sb_roster_bytes -= SB_RosterSize(old);
	if (size > SB_ROSTER_BUDGET - sb_roster_bytes) {
		free(roster);
		roster = NULL;
		size = 0;
	}
	// The parser zeroes each roster allocation, including unused bytes in names and skins.
	changed = SB_RosterSize(old) != size || (size && memcmp(old, roster, size));
	free((void *)old);
	row->roster = roster;
	sb_roster_bytes += size;
	return changed;
}

static sb_browser_row_t *SB_FindRow(const netadr_t *address)
{
	return sb_view.count ? bsearch(address, sb_view.rows, sb_view.count, sizeof(*sb_view.rows), SB_CompareRows) : NULL;
}

static qbool SB_ReplaceServerInfo(sb_browser_row_t *row, char *serverinfo)
{
	qbool changed = row->serverinfo && serverinfo ? strcmp(row->serverinfo, serverinfo) != 0
	                                            : row->serverinfo != serverinfo;

	free(row->serverinfo);
	row->serverinfo = serverinfo;
	return changed;
}

// Consume both buffers even if a newer result was already applied from another UDP slot.
static qbool SB_ApplyStatus(sb_browser_row_t *row, const sb_udp_status_t *status)
{
	qbool replied = status->reply == SB_REPLIED;
	const sb_server_info_t *info = replied ? &status->info : &sb_unknown_info;
	double previous = row->status_completed_at;
	qbool changed;

	if (status->completed_at < previous) {
		free(status->roster);
		free(status->serverinfo);
		return false;
	}
	row->status_completed_at = status->completed_at;
	changed = SB_ReplaceRoster(row, status->roster);

	// Only a fresh reply can survive a timeout. Never keep actionable player IDs.
	if (row->status_replied && SB_RetainStatus(status->reply, status->completed_at, previous)) {
		row->status_replied = false;
		return true;
	}
	changed |= SB_ReplaceServerInfo(row, status->serverinfo);
	changed |= row->status_replied != replied ||
	           row->info.proxy != info->proxy || row->info.qizmo != info->qizmo ||
	           row->info.players != info->players || row->info.spectators != info->spectators ||
	           row->info.maxclients != info->maxclients || row->info.fraglimit != info->fraglimit ||
	           row->info.timelimit != info->timelimit || strcmp(row->info.hostname, info->hostname) ||
	           strcmp(row->info.map, info->map) || strcmp(row->info.gamedir, info->gamedir);
	row->info = *info;
	row->status_replied = replied;
	return changed;
}

void SB_BackendAcceptCardStatus(const netadr_t *address, uint64_t rows_revision, sb_udp_card_result_t *result)
{
	sb_browser_row_t *row = rows_revision == sb_view.rows_revision ? SB_FindRow(address) : NULL;
	sb_udp_status_t status = {
		.reply = result->reply, .completed_at = result->completed_at, .info = result->info,
		.serverinfo = result->serverinfo
	};
	size_t size = SB_RosterSize(result->roster);

	if (!row || result->reply != SB_REPLIED)
		return;
	// Keep a complete game status when the card's status 1 fallback omits the roster.
	if (row->status_replied && row->info.players >= 0 &&
	    result->info.players < 0 && !result->info.proxy && !result->info.qizmo)
		return;
	// Copy only the regular player records. The scores follow them in the card allocation.
	if (size) {
		status.roster = malloc(size);
		if (status.roster)
			memcpy(status.roster, result->roster, size);
	}
	result->serverinfo = NULL;
	if (SB_ApplyStatus(row, &status))
		++sb_view.status_revision;
}

static void SB_CancelRowStatus(void)
{
	if (sb_row_request.id) {
		SB_UDPCancelSingle(SB_UDP_ROW);
		sb_row_request.id = 0;
	}
}

static void SB_TakeRowStatus(void)
{
	sb_udp_card_result_t result;
	sb_browser_row_t *row;

	if (!sb_row_request.id || !SB_UDPReadSingle(SB_UDP_ROW, sb_row_request.id, &result))
		return;
	sb_row_request.id = 0;
	row = SB_FindRow(&sb_row_request.address);
	if (row) {
		const sb_udp_status_t status = {
			.reply = result.reply, .completed_at = result.completed_at, .info = result.info,
			.roster = result.roster, .serverinfo = result.serverinfo
		};

		if (SB_ApplyStatus(row, &status))
			++sb_view.status_revision;
		result.roster = NULL;
		result.serverinfo = NULL;
	}
	SB_UDPFreeSingleResult(&result);
}

static qbool SB_ApplyReplies(void)
{
	sb_udp_batch_t batch = SB_UDPRead(sb_poll_id);
	qbool ping_changed = false, status_changed = false, complete = false;
	size_t i;

	for (i = 0; i < batch.count; ++i) {
		const sb_udp_result_t *result = &batch.items[i];
		sb_browser_row_t *row;

		if (result->kind == SB_UDP_COMPLETE) {
			complete = true;
			break;
		}
		row = &sb_view.rows[result->index];
		if (result->kind == SB_UDP_PING) {
			row->reply = result->data.ping.reply;
			row->rtt = result->data.ping.rtt;
			ping_changed = true;
		} else {
			row->status_poll_id = sb_poll_id;
			status_changed |= SB_ApplyStatus(row, &result->data.status);
		}
	}
	if (ping_changed)
		++sb_view.ping_revision;
	if (status_changed)
		++sb_view.status_revision;
	return complete;
}

static qbool SB_QueueBrowserCommand(const char *command)
{
	size_t queued = cbuf_main.text_end - cbuf_main.text_start;

	if (strlen(command) > cbuf_main.maxsize - queued) {
		Com_Printf("Could not queue server browser completion\n");
		return false;
	}
	Cbuf_AddText(command);
	return true;
}

static void SB_FinishRefreshCommand(qbool success)
{
	if (!SB_PollCommandActive() || sb_refresh_command.poll_id || sb_poll_id || sb_standalone_revision)
		return;
	if (success && SB_QueueBrowserCommand(va("sb_finish_browser_command %" PRIu64 " refresh\n", sb_view.id)))
		sb_refresh_command.stage = SB_COMMAND_DELIVER_REFRESH;
	else
		SB_RevokeRefreshCommand();
}

// Only terminal outcomes can release the command. A pending DNS request or
// UDP pass retains its own revision or poll ID until the result is taken.
static void SB_HandleFileResult(sb_list_result_t result)
{
	switch (result) {
	case SB_LIST_PREPARE_FAILED:
		sb_view.status = SB_READ_ERROR;
		break;
	case SB_LIST_POLL_FAILED:
		sb_view.status = SB_POLL_ERROR;
		break;
	case SB_LIST_LOAD_PENDING:
	case SB_LIST_POLL_STARTED:
		return;
	case SB_LIST_READY:
		break;
	}
	SB_FinishRefreshCommand(result == SB_LIST_READY);
}

static void SB_TakePoll(void)
{
	if (sb_poll_id && SB_ApplyReplies()) {
		qbool owned = SB_PollCommandActive() && sb_refresh_command.poll_id == sb_poll_id;

		if (owned || sb_view.status == SB_POLLING)
			sb_view.status = SB_COMPLETE;
		sb_poll_id = 0;
		SB_RecordRefreshCompletion();
		if (owned) {
			sb_refresh_command.poll_id = 0;
			SB_FinishRefreshCommand(true);
		}
	}
}

void SB_BackendDumpPings(void)
{
	size_t i;

	SB_TakePoll();
	Com_Printf("// server ping dump\n// format: ip ping\n// protocol: UDP\n");
	for (i = 0; i < sb_view.count; ++i) {
		const sb_browser_row_t *row = &sb_view.rows[i];

		if (row->reply == SB_REPLIED && row->rtt >= 0 && row->rtt < 999)
			Com_Printf("%s %d\n", NET_AdrToString(row->address), row->rtt);
	}
}

static void SB_StopPoll(void)
{
	if (sb_poll_id && SB_PollCommandActive() && sb_refresh_command.poll_id == sb_poll_id)
		SB_RevokeRefreshCommand();
	SB_TakeRowStatus();
	SB_CancelRowStatus();
	// Cancel pending route work even if the direct RTT pass has completed.
	if (sb_poll_id || sb_route_id)
		SB_UDPCancel(sb_startup_routes_pending && sb_inforetries.integer <= 0);
	sb_route_id = 0;
	if (sb_poll_id) {
		// Take the observations already published by the old generation.
		SB_ApplyReplies();
		sb_poll_id = 0;
	}
}

// Called with prepared rows only when the selected address set changes.
static void SB_PublishSelection(const sb_addresses_t *list, sb_browser_row_t *rows, qbool poll)
{
	qbool defer = SB_DeferSelectionPoll() || SB_WaitingForInfoSources();
	sb_status_t status = !poll ? SB_IDLE : defer ? SB_COMPLETE : SB_POLLING;

	// A replacement from the menu cannot inherit even an already queued completion.
	if (SB_PollCommandActive() ||
	    (SB_CommandActive() && sb_refresh_command.stage == SB_COMMAND_DELIVER_REFRESH))
		SB_RevokeRefreshCommand();
	if (SB_CommitList(list, rows, status, true, SB_LIST_SELECTION) == SB_LIST_POLL_FAILED)
		sb_view.status = SB_POLL_ERROR;
}

static sb_load_request_t *SB_CreateLoad(const sb_source_t *source, const char *path)
{
	sb_source_kind_t kind = source ? source->info.kind : SB_SOURCE_FILE;
	const char *location = kind != SB_SOURCE_FILE ? source->path : (path ? path : "");
	sb_load_request_t *request = calloc(1, sizeof(*request) + strlen(location) + 1);

	if (!request)
		return NULL;
	if (!SB_LoadInit(sb_mastercache.value != 0) ||
	    (source && kind == SB_SOURCE_FILE && !SB_ListCopy(&request->list, &source->file_input)) ||
	    (source && kind == SB_SOURCE_HTTP && !SB_ListCopy(&request->previous_names, &source->resolved_names))) {
		SB_LoadFree(request);
		return NULL;
	}
	request->source_id = source ? source->info.id : 0;
	request->revision = ++sb_next_load_revision;
	request->kind = kind;
	if (kind == SB_SOURCE_MASTER) {
		request->master_settings = (sb_master_settings_t){
			.timeout_ms = bound(1, sb_mastertimeout.integer, 60000),
			.attempts = (unsigned int)ceil(bound(0, sb_masterretries.value, 10))
		};
		request->cache_only = !request->master_settings.attempts;
	}
	request->allow_cache = source && source->info.last_loaded <= 0;
	// A command may start waiting after a catalog request has left this thread.
	request->notify = source || (path && *path && SB_FileCommandActive());
	strcpy(request->location, location);
	return request;
}

// A nonzero slot is one outstanding request, including a completed result
// that the client thread has yet to accept.
static void SB_SetLoadRevision(uint64_t *slot, uint64_t revision)
{
	if (!*slot && revision)
		++sb_view.source_pending;
	else if (*slot && !revision)
		--sb_view.source_pending;
	*slot = revision;
}

static void SB_CancelStandaloneLoad(void)
{
	if (!sb_standalone_revision)
		return;
	SB_SetLoadRevision(&sb_standalone_revision, 0);
	SB_LoadUpdate(0, NULL);
	// The file may have stopped a poll without changing the displayed rows.
	if (!sb_poll_id && (sb_view.status == SB_POLLING || sb_view.status == SB_NOT_STARTED))
		sb_view.status = SB_CANCELLED;
}

static void SB_SupersedeFile(void)
{
	// A file command outlives its DNS request, through UDP and alias delivery.
	if (SB_FileCommandActive())
		SB_RevokeRefreshCommand();
	SB_CancelStandaloneLoad();
}

static void SB_SetSourceLoad(sb_source_t *source, sb_load_request_t *request)
{
	SB_SetLoadRevision(&source->load_revision, request ? request->revision : 0);
	source->activation_pending = false;
	source->apply_on_failure = false;
	if (request && request->passive_restore)
		request->cache_only = true;
	source->load_cache_only = request && request->cache_only;
}

typedef enum {
	SB_LOAD_CANCEL,
	SB_LOAD_CACHE_ONLY,
	SB_LOAD_REFRESH
} sb_load_mode_t;

static qbool SB_KeepLoadedMaster(const sb_source_t *source)
{
	return source->info.kind == SB_SOURCE_MASTER && sb_masterretries.value <= 0 && source->info.last_loaded > 0;
}

static void SB_ScheduleLoads(sb_load_mode_t mode)
{
	sb_load_request_t *requests = NULL, **tail = &requests;
	sb_source_t *source;

	SB_SetLoadRevision(&sb_standalone_revision, 0);
	for (source = sb_sources; source; source = source->next) {
		sb_load_request_t *request;
		qbool file = source->info.kind == SB_SOURCE_FILE;

		SB_SetSourceLoad(source, NULL);
		if (source->info.status == SB_SOURCE_LOADING)
			source->info.status = SB_SOURCE_READY;
		if (mode == SB_LOAD_CANCEL || SB_KeepLoadedMaster(source))
			continue;
		if (mode == SB_LOAD_CACHE_ONLY && (file || source->info.last_loaded > 0))
			continue;
		if (mode == SB_LOAD_REFRESH && (!source->info.selected || (file && !source->file_input.name_count)))
			continue;
		request = SB_CreateLoad(source, NULL);
		if (!request) {
			source->info.status = SB_SOURCE_FAILED;
			continue;
		}
		*tail = request;
		tail = &request->next;
		request->passive_restore = mode == SB_LOAD_CACHE_ONLY;
		source->info.status = SB_SOURCE_LOADING;
		SB_SetSourceLoad(source, request);
	}
	SB_LoadReplace(requests);
}

static void SB_ReplaceSourceLoad(sb_source_t *source, sb_load_request_t *request)
{
	// The replaced revision can no longer wake a waiting info command.
	if (source->info.selected && source->load_revision && SB_WaitingForInfoSources())
		SB_RevokeRefreshCommand();
	SB_SetSourceLoad(source, request);
	SB_LoadUpdate(source->info.id, request);
}

typedef struct {
	sb_browser_source_t *infos;
	size_t count;
	char *text;
	size_t length;
	sb_list_input_t selection;
	sb_browser_row_t *rows;
	qbool selection_changed;
} sb_catalog_edit_t;

static qbool SB_AppendAddresses(sb_list_input_t *list, const sb_addresses_t *addresses)
{
	size_t i;

	for (i = 0; i < addresses->count; ++i) {
		if (!SB_ListAddNumeric(list, &addresses->addresses[i]))
			return false;
	}
	return true;
}

// Walk the proposed catalog without linking a candidate into the live list.
// For an addition the last iteration substitutes replacement for the NULL tail.
static qbool SB_PrepareCatalogEdit(sb_catalog_edit_t *edit, const sb_source_t *previous,
                                   const sb_source_t *replacement, qbool check_selection, qbool apply_marks)
{
	const sb_source_t *source = sb_sources;
	size_t i, count = SB_SourceViewCount(false) + (replacement != NULL) - (previous != NULL);

	edit->count = count + (sb_unbound.numeric.count != 0);
	if (edit->count) {
		if (edit->count > SIZE_MAX / SB_CATALOG_LINE_SIZE || edit->count > SIZE_MAX / sizeof(*edit->infos))
			return false;
		edit->infos = malloc(edit->count * sizeof(*edit->infos));
		if (!edit->infos)
			return false;
	}
	edit->text = malloc(edit->count ? edit->count * SB_CATALOG_LINE_SIZE : 1);
	if (!edit->text)
		return false;
	for (i = 0; i < count; ++i, source = source->next) {
		sb_source_definition_t definition;
		int length;

		if (source == previous)
			source = replacement ? replacement : previous->next;
		definition = SB_Definition(source);
		length = SB_CatalogLine(&definition, edit->text + edit->length);
		if (!length)
			return false;
		edit->length += length;
		edit->infos[i] = source->info;
		if (apply_marks && source != replacement)
			edit->infos[i].selected = SB_SourceSelectedByConfig(source, sb_source_config.base == SB_DEFAULT_SOURCE_SELECTION);
		if (check_selection && edit->infos[i].selected && !SB_AppendAddresses(&edit->selection, &source->list))
			return false;
	}
	if (sb_unbound.numeric.count) {
		edit->infos[i] = SB_UnboundInfo();
		if (apply_marks && sb_source_config.base == SB_CLEAR_SOURCE_SELECTION)
			edit->infos[i].selected = false;
		if (check_selection && edit->infos[i].selected && !SB_AppendAddresses(&edit->selection, &sb_unbound.numeric))
			return false;
	}
	if (!check_selection)
		return true;
	SB_SortUnique(&edit->selection.numeric);
	edit->selection_changed = SB_SelectionChanged(&edit->selection.numeric);
	return !edit->selection_changed || SB_CreateRows(&edit->selection.numeric, &edit->rows);
}

qbool SB_BackendSourceDefinition(sb_source_id_t id, sb_source_definition_t *definition)
{
	const sb_source_t *source = SB_FindSourceById(id);

	if (!source)
		return false;
	*definition = SB_Definition(source);
	return true;
}

static qbool SB_SaveSource(sb_source_id_t id, const sb_source_definition_t *definition, qbool console)
{
	sb_source_t **slot = &sb_sources, *previous, *next, *replacement = NULL, rename;
	sb_load_request_t *request = NULL;
	sb_catalog_edit_t edit = { 0 };
	sb_created_list_t created = { 0 };
	qbool rename_only, affects_selection, loads_ok = true, saved = false;
	qbool apply_marks = console && SB_SourceConfigPending() && !SB_PollQueued() && !SB_WaitingForFinalSources();
	char line[SB_CATALOG_LINE_SIZE];

	if (!sb_available || !sb_catalog_read || sb_view.catalog_error || sb_catalog.incomplete || (!definition && !id) ||
	    (definition && !SB_CatalogLine(definition, line)))
		return false;
	if (console && SB_CommandActive() && sb_refresh_command.stage == SB_COMMAND_ABORT_POLL)
		return false;
	// Applying pending marks here could cancel a command even if saving fails.
	while (*slot && (!id || (*slot)->info.id != id))
		slot = &(*slot)->next;
	previous = *slot;
	if (id && !previous)
		return false;
	next = previous ? previous->next : NULL;
	rename_only = previous && definition && SB_SameLocation(previous, definition);
	if (rename_only) {
		rename = *previous;
		strlcpy(rename.info.name, definition->name, sizeof(rename.info.name));
		replacement = &rename;
	} else if (definition) {
		if (!console && !previous && definition->relative_file && !SB_NewListNameAllowed(definition->location))
			return false;
		replacement = SB_NewSource(definition);
		if (console && replacement->info.status == SB_SOURCE_FAILED)
			goto done;
		replacement->next = next;
		replacement->info.id = previous ? id : ++sb_next_source_id;
		replacement->info.selected = previous ? previous->info.selected : console || (!sb_sources && !sb_source_config.known);
		replacement->load_revision = previous ? previous->load_revision : 0;
		if (replacement->info.selected && (definition->kind != SB_SOURCE_FILE || replacement->file_input.name_count)) {
			request = SB_CreateLoad(replacement, NULL);
			if (!request)
				goto done;
			replacement->info.status = SB_SOURCE_LOADING;
		}
	}
	if (replacement) {
		const sb_source_t *source;

		for (source = sb_sources; source; source = source->next) {
			if (source != previous && SB_SourceConflict(replacement, source))
				goto done;
		}
	}
	affects_selection = !rename_only && ((previous && previous->info.selected) ||
	                                   (replacement && replacement->info.selected));
	if (!SB_PrepareCatalogEdit(&edit, previous, replacement, affects_selection, apply_marks))
		goto done;
	if (!console && !previous && replacement->relative_file && replacement->info.status == SB_SOURCE_FAILED) {
		// Never shadow an existing archive entry, even if it could not be read.
		if (replacement->game_file && !FS_FLocateFile(replacement->path, NULL)) {
			const sb_source_t *source;

			if (!SB_CreateListFile(replacement->location, &created) || !SB_LoadSource(replacement) ||
			    !replacement->info.editable || !SB_CreatedListUnchanged(&created))
				goto done;
			// Resolving the new local file can expose an absolute-path conflict.
			for (source = sb_sources; source; source = source->next) {
				if (SB_SourceConflict(replacement, source))
					goto done;
			}
			edit.infos[edit.count - (sb_unbound.numeric.count != 0) - 1] = replacement->info;
		}
	}
	if (!SB_CatalogWrite(&sb_catalog, &edit.text, edit.length))
		goto done;

	if (rename_only) {
		previous->info = rename.info;
	} else {
		*slot = replacement ? replacement : next;
		SB_ReplaceSourceLoad(replacement ? replacement : previous, request);
		if (previous)
			SB_FreeSource(previous);
	}
	// A FULL alias can still be building its selection. Its continuation
	// consumes all marks together, including the new source.
	if (console && SB_SourceConfigPending() && !SB_WaitingForFinalSources())
		SB_QueueSourceMark(replacement->info.name);
	if (apply_marks)
		loads_ok = SB_ApplySourceConfig(false, true, NULL);
	if (affects_selection) {
		SB_SupersedeFile();
		if (!SB_DeferSelectionPoll() && (edit.selection_changed || SB_WaitingForInfoSources()))
			++sb_view.id;
		if (!edit.selection_changed)
			SB_SetListOrigin(SB_LIST_SELECTION);
	}
	sb_source_config.known = true;
	free(sb_view.sources);
	sb_view.sources = edit.infos;
	sb_view.source_count = edit.count;
	if (apply_marks)
		SB_UpdateSources();
	else
		++sb_view.source_revision;
	if (edit.selection_changed)
		SB_PublishSelection(&edit.selection.numeric, edit.rows, true);
	if (!loads_ok) {
		sb_view.status = SB_SOURCE_ERROR;
		SB_AbortSourcesCommand();
	} else if (affects_selection) {
		// A synchronous replacement can retire the last selected request.
		SB_FinishSourcesCommand();
	}
	saved = true;

done:
	SB_FinishListFile(&created, saved);
	if (!saved) {
		if (replacement && !rename_only)
			SB_FreeSource(replacement);
		SB_LoadFree(request);
		free(edit.infos);
		free(edit.rows);
	}
	SB_ListFree(&edit.selection);
	free(edit.text);
	return saved;
}

qbool SB_BackendSaveSource(sb_source_id_t id, const sb_source_definition_t *definition)
{
	return SB_SaveSource(id, definition, false);
}

static qbool SB_RemoveFileAddress(sb_list_input_t *input, const netadr_t *address)
{
	size_t i, kept = 0;
	qbool changed = false;

	for (i = 0; i < input->numeric.count; ++i) {
		if (SB_CompareAddresses(&input->numeric.addresses[i], address))
			input->numeric.addresses[kept++] = input->numeric.addresses[i];
	}
	changed = kept != input->numeric.count;
	input->numeric.count = kept;
	for (i = 0, kept = 0; i < input->name_count; ++i) {
		if (SB_CompareAddresses(&input->names[i].address, address))
			input->names[kept++] = input->names[i];
	}
	changed |= kept != input->name_count;
	input->name_count = kept;
	return changed;
}

static qbool SB_SourceContainsElsewhere(const sb_source_t *removed_from, const netadr_t *address)
{
	const sb_source_t *source;

	if (SB_AddressInList(&sb_unbound.numeric, address))
		return true;
	for (source = sb_sources; source; source = source->next) {
		if (source != removed_from && SB_AddressInList(&source->list, address))
			return true;
	}
	return false;
}

static qbool SB_EditSource(sb_source_t *source, const netadr_t *address, qbool add)
{
	sb_list_input_t input = { 0 }, accepted = { 0 }, unbound = { 0 };
	sb_addresses_t selection = { 0 };
	sb_browser_row_t *rows = NULL;
	sb_browser_source_t *infos = NULL;
	size_t info_count = 0;
	sb_load_request_t *request = NULL;
	qbool move_unbound, editable = true, selected_changed = false, ok = false;

	if (!source || !source->info.editable || (address->type != NA_IP && address->type != NA_IPV6))
		return false;
	// Read the current file so an edit also preserves external additions.
	if (!SB_ListFileRead(source->path, &input, &editable) || !editable) {
		if (!editable) {
			source->info.editable = false;
			SB_UpdateSources();
		}
		goto done;
	}
	SB_ListReuseNames(&input, &source->resolved_names);
	if (add) {
		if (SB_AddressInList(&input.numeric, address)) {
			ok = true;
			goto done;
		}
		if (!SB_ListAddNumeric(&input, address))
			goto done;
		SB_SortUnique(&input.numeric);
	} else if (!SB_RemoveFileAddress(&input, address)) {
		ok = true;
		goto done;
	}
	if (!SB_ListCopy(&accepted, &input) || !SB_ListCollect(&accepted, NULL))
		goto done;
	move_unbound = !add && !SB_SourceContainsElsewhere(source, address);
	if (move_unbound) {
		if (!SB_ListCopy(&unbound, &sb_unbound) || !SB_ListAddNumeric(&unbound, address))
			goto done;
		SB_SortUnique(&unbound.numeric);
		info_count = SB_SourceViewCount(true);
		if (info_count != sb_view.source_count) {
			infos = malloc(info_count * sizeof(*infos));
			if (!infos)
				goto done;
		}
	}
	if (source->info.selected || (move_unbound && sb_unbound_selected)) {
		sb_addresses_t previous = source->list, previous_unbound = sb_unbound.numeric;
		qbool prepared;

		source->list = accepted.numeric;
		if (move_unbound)
			sb_unbound.numeric = unbound.numeric;
		prepared = SB_Selection(&selection);
		sb_unbound.numeric = previous_unbound;
		source->list = previous;
		if (!prepared)
			goto done;
		// The first explicit edit also publishes a valid empty selection.
		selected_changed = !sb_view.rows_revision || SB_SelectionChanged(&selection);
		if (selected_changed && !SB_CreateRows(&selection, &rows))
			goto done;
	}
	if (source->info.selected && input.name_count) {
		sb_source_t edited = *source;

		edited.file_input = input;
		request = SB_CreateLoad(&edited, NULL);
		if (!request)
			goto done;
	}
	if (!SB_ListFileWrite(source->path, &input))
		goto done;

	if (move_unbound) {
		SB_ListFree(&sb_unbound);
		sb_unbound = unbound;
		unbound = (sb_list_input_t){ 0 };
	}
	if (infos) {
		free(sb_view.sources);
		sb_view.sources = infos;
		sb_view.source_count = info_count;
		infos = NULL;
	}
	SB_AcceptList(source, &accepted, input.name_count ? source->info.last_loaded : time(NULL));
	source->file_names_pending = input.name_count != 0;
	SB_ListFree(&source->file_input);
	if (input.name_count) {
		source->file_input = input;
		input = (sb_list_input_t){ 0 };
	}
	source->info.status = request ? SB_SOURCE_LOADING : SB_SOURCE_READY;
	SB_ReplaceSourceLoad(source, request);
	request = NULL;
	if (source->info.selected || (move_unbound && sb_unbound_selected)) {
		SB_SupersedeFile();
		if (!selected_changed)
			SB_SetListOrigin(SB_LIST_SELECTION);
	}
	if (selected_changed) {
		if (!SB_DeferSelectionPoll())
			++sb_view.id;
		SB_PublishSelection(&selection, rows, true);
		rows = NULL;
	}
	SB_ApplySourceUpdates(false, false);
	ok = true;

done:
	SB_LoadFree(request);
	SB_ListFree(&input);
	SB_ListFree(&accepted);
	SB_ListFree(&unbound);
	free(selection.addresses);
	free(rows);
	free(infos);
	return ok;
}

static void SB_AcceptAddedServer(const netadr_t *address, qbool *selection_changed)
{
	const sb_udp_settings_t settings = SB_UDPSettings();
	qbool known = SB_AddressInList(&sb_unbound.numeric, address);

	if (!known) {
		if (!SB_ListAddNumeric(&sb_unbound, address)) {
			sb_view.add_status = SB_ADD_FAILED;
			return;
		}
		SB_SortUnique(&sb_unbound.numeric);
	}
	if (!known || !sb_unbound_selected) {
		// List the server at once, whatever was selected before.
		sb_unbound_selected = true;
		SB_SupersedeFile();
		if (SB_WaitingForInfoSources())
			SB_RevokeRefreshCommand();
		*selection_changed = true;
	}
	sb_added_address = *address;
	sb_add_ping_id = SB_UDPRequestAddPing(address, &settings);
	sb_view.add_status = SB_ADD_READY;
}

static void SB_AbortSourcesCommand(void)
{
	sb_source_t *source;
	qbool cancelled = false;

	// Source changes can also come from the alias before the queued poll.
	if (!SB_CommandActive() || sb_refresh_command.stage == SB_COMMAND_POLL ||
	    sb_refresh_command.stage == SB_COMMAND_DELIVER_REFRESH)
		return;
	// Keep the menu from applying marks until the sources alias has finished.
	if (SB_PollQueued())
		sb_refresh_command.stage = SB_COMMAND_ABORT_POLL;
	else
		SB_RevokeRefreshCommand();
	// A later batch must not restart polling after selection preparation failed.
	for (source = sb_sources; source; source = source->next) {
		if (source->info.selected && source->load_revision) {
			SB_ReplaceSourceLoad(source, NULL);
			source->info.status = SB_SOURCE_READY;
			cancelled = true;
		}
	}
	if (cancelled)
		SB_UpdateSources();
}

static qbool SB_SelectedLoadPending(void)
{
	const sb_source_t *source;

	for (source = sb_sources; source && sb_view.source_pending; source = source->next) {
		if (source->info.selected && source->load_revision)
			return true;
	}
	return false;
}

static void SB_FinishSourcesCommand(void)
{
	qbool final = SB_WaitingForFinalSources();

	if ((!final && !SB_SourcesCommandActive()) || SB_SelectedLoadPending())
		return;
	if (final) {
		SB_StartFinalPoll();
		return;
	}
	if (sb_refresh_command.kind == SB_COMMAND_SOURCES) {
		if (SB_QueueBrowserCommand(va("sb_finish_browser_command %" PRIu64 " sources\n", sb_view.id)))
			sb_refresh_command.stage = SB_COMMAND_DELIVER_SOURCES_ONLY;
		else
			SB_RevokeRefreshCommand();
	} else {
		// Run the guarded sources alias ahead of the UDP pass so its sb_refresh
		// sees the original command still pending.
		const char *command = va("sb_finish_browser_command %" PRIu64 " sources\n"
		                         "sb_finish_browser_command %" PRIu64 " poll\n",
		                         sb_view.id, sb_view.id);

		if (SB_QueueBrowserCommand(command)) {
			sb_refresh_command.stage = SB_COMMAND_DELIVER_REFRESH_SOURCES;
		} else {
			SB_RevokeRefreshCommand();
			sb_view.status = SB_POLL_ERROR;
		}
	}
}

static qbool SB_ReconcileSelection(const sb_addresses_t *selection, qbool poll)
{
	if ((poll && !sb_view.rows_revision) || SB_SelectionChanged(selection)) {
		sb_browser_row_t *rows;

		if (!SB_CreateRows(selection, &rows))
			return false;
		SB_PublishSelection(selection, rows, poll);
	} else if (sb_view.rows_revision || !SB_SelectedCachePending()) {
		SB_SetListOrigin(SB_LIST_SELECTION);
	}
	return true;
}

static qbool SB_ApplySourceUpdates(qbool updated, qbool poll)
{
	sb_addresses_t selection = { 0 };
	qbool ok;

	if (SB_CommandActive() && sb_refresh_command.stage == SB_COMMAND_ABORT_POLL)
		return false;
	ok = SB_UpdateSources();
	// The final batch is collected once by SB_StartFinalPoll.
	if (ok && updated && !SB_WaitingForFinalSources())
		ok = SB_Selection(&selection) && SB_ReconcileSelection(&selection, poll);
	free(selection.addresses);
	if (!ok) {
		sb_view.status = SB_SOURCE_ERROR;
		SB_AbortSourcesCommand();
	} else {
		// A synchronous edit or reload can retire the last DNS request.
		SB_FinishSourcesCommand();
	}
	return ok;
}

// The card queries the added server. Only a poll which is running, or the
// first one still to come, has to start again with the new row.
static void SB_ApplyAddedServer(qbool poll)
{
	sb_status_t status = sb_view.status;

	poll |= sb_autoupdate.integer && !sb_view.rows_revision;
	if (SB_ApplySourceUpdates(true, poll) && !poll)
		sb_view.status = status;
}

qbool SB_BackendSignalCompletion(void)
{
	SDL_Event event = { 0 };

	if (!sb_completion_event)
		return true; // Registration failed, so retrying the signal cannot help.
	event.type = sb_completion_event;
	// An event already queued can deliver all results published before this call.
	return SDL_HasEvent(event.type) || SDL_PeepEvents(&event, 1, SDL_ADDEVENT, 0, 0) == 1;
}

static qbool SB_StartStatusCommand(void)
{
	sb_list_result_t result = SB_StartStatusPoll();

	if (result != SB_LIST_POLL_STARTED)
		SB_FinishRefreshCommand(result == SB_LIST_READY);
	return result != SB_LIST_POLL_FAILED;
}

static void SB_ContinueInfoSources(void)
{
	qbool ok;

	if (!SB_WaitingForInfoSources() || SB_SelectedLoadPending())
		return;
	if (sb_inforetries.integer > 0 && SB_StatusNeedsFullRefresh()) {
		SB_DropStartupRoutes();
		SB_RevokeRefreshCommand();
		ok = SB_StartSourcesCommand(true);
	} else {
		sb_refresh_command.stage = SB_COMMAND_POLL;
		ok = SB_StartStatusCommand();
	}
	if (!ok)
		Com_Printf("Could not start server refresh\n");
}

static sb_list_result_t SB_AcceptStandaloneLoad(sb_load_request_t *item)
{
#ifdef _WIN32
	qbool same_path = !strcasecmp(sb_standalone_path, item->location);
#else
	qbool same_path = !strcmp(sb_standalone_path, item->location);
#endif
	const sb_list_input_t *previous = same_path ? &sb_standalone_names : NULL;

	sb_list_result_t result;

	SB_SetLoadRevision(&sb_standalone_revision, 0);
	if (!item->ok || !SB_ListCollect(&item->list, previous))
		return SB_LIST_PREPARE_FAILED;
	result = SB_ShowList(&item->list.numeric, SB_POLLING, false, SB_LIST_STANDALONE);
	// DNS history follows the published rows even if UDP could not start.
	if (result != SB_LIST_PREPARE_FAILED) {
		strlcpy(sb_standalone_path, item->location, sizeof(sb_standalone_path));
		SB_AcceptNames(&sb_standalone_names, &item->list);
	}
	return result;
}

// A failed file is fatal to an empty menu refresh only once all selected
// sources have had a chance to supply addresses.
static void SB_CheckEmptySelection(void)
{
	const sb_source_t *source;

	if (sb_view.count || sb_view.status != SB_COMPLETE || sb_list_origin != SB_LIST_SELECTION ||
	    SB_CommandActive() || SB_SelectedLoadPending())
		return;
	for (source = sb_sources; source; source = source->next) {
		if (source->info.selected && source->info.kind == SB_SOURCE_FILE && source->info.status == SB_SOURCE_FAILED) {
			sb_view.status = SB_SOURCE_ERROR;
			return;
		}
	}
}

static void SB_ApplyLoads(void)
{
	sb_load_request_t *done = SB_LoadTake(), *item, *standalone = NULL;
	qbool updated = false, poll = false, added = false;
	qbool sources_pending = sb_view.source_pending != 0, selected_done = false;

	if (!done)
		return;
	for (item = done; item; item = item->next) {
		sb_source_t *source;
		qbool apply_on_failure;

		if (item->source_id == SB_UNBOUND_SOURCE_ID) {
			if (item->revision != sb_add_revision)
				continue;
			sb_add_revision = 0;
			sb_view.add_status = SB_ADD_FAILED;
			if (item->ok && item->list.name_count == 1 && item->list.names[0].address.type != NA_INVALID)
				SB_AcceptAddedServer(&item->list.names[0].address, &added);
			continue;
		}
		if (!item->source_id) {
			standalone = item;
			continue;
		}
		source = SB_FindSourceById(item->source_id);
		if (!source || source->load_revision != item->revision)
			continue;
		selected_done |= source->info.selected;
		apply_on_failure = source->apply_on_failure;
		SB_SetSourceLoad(source, NULL);
		source->retry_if_empty = item->kind == SB_SOURCE_MASTER && item->cache_only && !item->ok;
		if (item->cached || (item->ok && (item->kind != SB_SOURCE_FILE ||
		                                  SB_ListCollect(&item->list, &source->resolved_names)))) {
			SB_AcceptList(source, &item->list, item->completed_at);
			source->file_names_pending = false;
			source->info.status = item->cached ? SB_SOURCE_FAILED : SB_SOURCE_READY;
			updated |= source->info.selected;
			// Zero master retries still allow an automatic game-server poll.
			// A pending info command owns the status pass for its caches.
			poll |= source->info.selected && !item->passive_restore &&
			        !(item->cache_only && SB_WaitingForInfoSources());
		} else {
			source->info.status = item->cache_only ? SB_SOURCE_READY : SB_SOURCE_FAILED;
			// A cache miss can finish an empty restore without publishing any rows.
			updated |= item->cache_only && source->info.selected && sb_selection_pending;
			if (apply_on_failure && source->info.selected && sb_list_origin == SB_LIST_STANDALONE &&
			    !SB_CommandActive() && !SB_SelectedLoadPending())
				updated = poll = true;
		}
	}
	// An Unbound addition in this batch takes precedence in either order.
	if (standalone && sb_standalone_revision && standalone->revision == sb_standalone_revision &&
	    SB_FileCommandActive() && sb_refresh_command.stage == SB_COMMAND_POLL) {
		SB_HandleFileResult(SB_AcceptStandaloneLoad(standalone));
	}
	SB_LoadFree(done);
	poll |= sb_poll_id || (sb_route_id && sb_findroutes.integer);
	if (added)
		SB_ApplyAddedServer(poll);
	else
		SB_ApplySourceUpdates(updated, poll);
	if (selected_done)
		SB_CheckEmptySelection();
	SB_ValidateStartupRoutes();
	SB_ContinueInfoSources();
	if (sources_pending && !sb_view.source_pending)
		SB_RecordRefreshCompletion();
}

void SB_BackendCompletionEvent(unsigned int type)
{
	if (type != sb_completion_event)
		return;
	if (SB_CommandActive()) {
		if (sb_poll_id)
			SB_TakePoll();
		if ((sb_view.source_pending || sb_add_revision) &&
		    (SB_DeferSelectionPoll() || SB_WaitingForInfoSources() || sb_standalone_revision))
			SB_ApplyLoads();
	}
	SB_TakeRoutes();
	SB_RouteWorkerPrintProxyQuery();
}

static sb_list_result_t SB_ShowStandaloneFile(const char *path)
{
	sb_list_input_t input = { 0 };
	sb_list_result_t result = SB_LIST_PREPARE_FAILED;

	if (!SB_ListFileRead(path, &input, NULL))
		goto done;
	if (input.name_count) {
		char canonical[MAX_OSPATH];
		const char *location = Sys_fullpath(canonical, path, sizeof(canonical));
		sb_load_request_t *request = SB_CreateLoad(NULL, location ? location : path);

		if (request) {
			request->list = input;
			SB_SetLoadRevision(&sb_standalone_revision, request->revision);
			SB_LoadReplace(request);
			return SB_LIST_LOAD_PENDING;
		}
	} else {
		result = SB_ShowList(&input.numeric, SB_POLLING, false, SB_LIST_STANDALONE);
		if (result != SB_LIST_PREPARE_FAILED) {
			SB_ListFree(&sb_standalone_names);
			sb_standalone_path[0] = 0;
		}
	}
done:
	SB_ListFree(&input);
	return result;
}

static qbool SB_StartSourceLoad(sb_source_t *source, qbool passive_restore)
{
	sb_load_request_t *request = SB_CreateLoad(source, NULL);

	if (!request) {
		source->info.status = SB_SOURCE_FAILED;
		return false;
	}
	request->passive_restore = passive_restore;
	source->info.status = SB_SOURCE_LOADING;
	SB_ReplaceSourceLoad(source, request);
	return true;
}

static qbool SB_QueueSourceLoad(sb_source_t *source)
{
	source->activation_pending = false;
	if ((source->load_revision && !source->load_cache_only) || SB_KeepLoadedMaster(source) ||
	    (source->info.kind == SB_SOURCE_FILE && !source->file_input.name_count))
		return true;
	return SB_StartSourceLoad(source, false);
}

static qbool SB_RefreshOneSource(sb_source_t *source, qbool *updated)
{
	if (source->info.selected) {
		SB_SupersedeFile();
		if (SB_WaitingForInfoSources())
			SB_RevokeRefreshCommand();
	}
	if (source->info.kind == SB_SOURCE_FILE) {
		if (source->load_revision) {
			SB_ReplaceSourceLoad(source, NULL);
			source->info.status = SB_SOURCE_READY;
		}
		if (!SB_LoadSource(source))
			return false;
		if (!source->file_input.name_count)
			*updated |= source->info.selected;
	}
	return SB_QueueSourceLoad(source);
}

static void SB_LoadSelection(void)
{
	sb_source_t *source;

	SB_SupersedeFile();
	for (source = sb_sources; source; source = source->next) {
		source->activation_pending = false;
		if (source->info.selected && source->info.status != SB_SOURCE_FAILED &&
		    (source->info.last_loaded <= 0 || source->file_names_pending))
			SB_QueueSourceLoad(source);
	}
	SB_ApplySourceUpdates(true, true);
}

static qbool SB_RunCommand(const sb_command_t *command)
{
	sb_addresses_t list = { 0 };
	qbool selection = command->kind != SB_REFRESH_FILE && command->kind != SB_REFRESH_SELECTION;

	if (selection && !SB_ApplySourceCommand(command)) {
		return false;
	}

	// A startup cache belongs to its own address list.
	if (!sb_view.id && sb_inforetries.integer > 0)
		SB_DropStartupRoutes();
	++sb_view.id;
	if (selection) {
		SB_LoadSelection();
		return true;
	}
	SB_StopPoll();
	if (command->kind == SB_REFRESH_FILE) {
		if (sb_view.source_pending) {
			SB_ScheduleLoads(SB_LOAD_CANCEL);
			SB_UpdateSources();
		}
		SB_HandleFileResult(SB_ShowStandaloneFile(command->path));
	} else {
		qbool files_ok = SB_ApplySourceCommand(command);
		sb_list_result_t result = SB_LIST_PREPARE_FAILED;

		SB_ScheduleLoads(SB_LOAD_REFRESH);
		if (SB_UpdateSources() && SB_Selection(&list)) {
			// A failed file keeps its last accepted list. Poll any usable addresses.
			result = SB_ShowList(&list, SB_POLLING, sb_view.source_pending || !files_ok, SB_LIST_SELECTION);
			if (result == SB_LIST_READY && !files_ok)
				SB_CheckEmptySelection();
		}
		if (result == SB_LIST_PREPARE_FAILED)
			sb_view.status = SB_SOURCE_ERROR;
		else if (result == SB_LIST_POLL_FAILED)
			sb_view.status = SB_POLL_ERROR;
	}
	free(list.addresses);
	return true;
}

static void SB_StartFinalPoll(void)
{
	sb_addresses_t selection = { 0 };

	if (!SB_Selection(&selection) || !SB_ReconcileSelection(&selection, true)) {
		sb_view.status = SB_SOURCE_ERROR;
		SB_AbortSourcesCommand();
	} else {
		// Even when the rows match, a previous menu poll is not this refresh.
		sb_refresh_command.stage = SB_COMMAND_POLL;
		SB_StopPoll();
		if (!selection.count) {
			sb_view.status = SB_COMPLETE;
			SB_RecordRefreshCompletion();
			SB_FinishRefreshCommand(true);
		} else if (!SB_StartPoll(&selection)) {
			sb_view.status = SB_POLL_ERROR;
			SB_FinishRefreshCommand(false);
			Com_Printf("Could not start server refresh\n");
		} else {
			sb_view.status = SB_POLLING;
		}
	}
	free(selection.addresses);
}

static void SB_ContinueRefresh(void)
{
	qbool aborted = sb_refresh_command.stage == SB_COMMAND_ABORT_POLL;

	// Consume the queued continuation before starting any loads. Only this
	// stage may progress directly to UDP without scheduling the alias again.
	sb_refresh_command.stage = SB_COMMAND_FINAL_SOURCES;
	if (!SB_ApplySourceConfig(false, !aborted, NULL) || aborted) {
		sb_view.status = SB_SOURCE_ERROR;
		SB_AbortSourcesCommand();
		SB_UpdateSources();
		return;
	}
	SB_ApplySourceUpdates(false, false);
}

static void SB_FinishBrowserCommand_f(void)
{
	const char *step = Cmd_Argv(2);

	if (cbuf_current != &cbuf_main || !SB_CommandActive() || Cmd_Argc() != 3 ||
	    strcmp(Cmd_Argv(1), va("%" PRIu64, sb_view.id)))
		return;
	if (!strcmp(step, "sources")) {
		if (sb_refresh_command.stage == SB_COMMAND_DELIVER_REFRESH_SOURCES)
			sb_refresh_command.stage = SB_COMMAND_START_POLL;
		else if (sb_refresh_command.stage == SB_COMMAND_DELIVER_SOURCES_ONLY) {
			// An edit can start a load after this buffer entry was queued.
			if (SB_SelectedLoadPending()) {
				sb_refresh_command.stage = SB_COMMAND_SOURCES_ONLY;
				return;
			}
			SB_RevokeRefreshCommand();
		} else {
			return;
		}
		TP_InsertTrigger("f_sbupdatesourcesdone");
	} else if (!strcmp(step, "refresh") && sb_refresh_command.stage == SB_COMMAND_DELIVER_REFRESH) {
		SB_RevokeRefreshCommand();
		TP_InsertTrigger("f_sbrefreshdone");
	} else if (!strcmp(step, "poll") && SB_PollQueued()) {
		SB_ContinueRefresh();
	}
}

static void SB_ProxyGetPings_f(void)
{
	if (Cmd_Argc() != 2) {
		Com_Printf("Usage: %s <ip>\n", Cmd_Argv(0));
		return;
	}
	if (!sb_completion_event) {
		Com_Printf("Failed to start proxy pingstatus query\n");
		return;
	}
	SB_RouteWorkerQueryProxy(Cmd_Argv(1), SB_ProxyQueryInterval());
}

qbool SB_BackendInit(void)
{
	Cvar_Register(&sb_findroutes);
	Cvar_Register(&sb_pings);
	Cvar_Register(&sb_pingtimeout);
	Cvar_Register(&sb_pingspersec);
	Cvar_Register(&sb_inforetries);
	Cvar_Register(&sb_infotimeout);
	Cvar_Register(&sb_infospersec);
	Cvar_Register(&sb_mastertimeout);
	Cvar_Register(&sb_masterretries);
	Cvar_Register(&sb_ignore_proxy);
	Cvar_Register(&sb_autoupdate);
	Cvar_Register(&sb_mastercache);
	Cvar_Register(&sb_sourcevalidity);
	Cvar_SetCurrentGroup(CVAR_GROUP_SERVER_BROWSER);
	Cvar_Register(&sb_proxinfopersec);
	Cvar_ResetCurrentGroup();
	Cmd_AddCommand("sb_finish_browser_command", SB_FinishBrowserCommand_f);
	Cmd_AddCommand("sb_proxygetpings", SB_ProxyGetPings_f);
	// Keep queued worker completions alive when vid_restart releases SDL video.
	if (!sb_completion_event && SDL_InitSubSystem(SDL_INIT_EVENTS)) {
		sb_completion_event = SDL_RegisterEvents(1);
		if (!sb_completion_event)
			SDL_QuitSubSystem(SDL_INIT_EVENTS);
	}
	SB_ListDNSInit();
	sb_available = SB_UDPInit();
	if (sb_available && SB_RouteWorkerInit())
		sb_startup_routes_pending = SB_RouteWorkerLoadCache(sb_ignore_proxy.string);
	return sb_available;
}

void SB_BackendShutdown(void)
{
	SB_UDPShutdown();
	SB_RouteWorkerShutdown();
	SB_ClearRoutes();
	SB_LoadShutdown();
	if (sb_completion_event) {
		SDL_QuitSubSystem(SDL_INIT_EVENTS);
		sb_completion_event = 0;
	}
	SB_ListDNSShutdown();
	SB_ListFree(&sb_unbound);
	sb_unbound_selected = false;
	sb_add_revision = 0;
	sb_add_ping_id = 0;
	sb_startup_routes_pending = false;
	sb_route_id = 0;
	SB_RevokeRefreshCommand();
	SB_ListFree(&sb_standalone_names);
	sb_standalone_path[0] = 0;
	while (sb_sources) {
		sb_source_t *source = sb_sources;

		sb_sources = source->next;
		SB_FreeSource(source);
	}
	free(sb_view.sources);
	SB_FreeRows();
	memset(&sb_view, 0, sizeof(sb_view));
	sb_poll_id = 0;
	sb_row_request.id = 0;
	sb_standalone_revision = 0;
	sb_available = false;
	free(sb_catalog.data);
	sb_catalog = (sb_catalog_t){ 0 };
	sb_catalog_read = sb_selection_pending = sb_retry_activation = false;
	sb_list_origin = SB_LIST_NONE;
	SB_ClearSourceMarks();
	sb_source_config.base = SB_KEEP_SOURCE_SELECTION;
	sb_source_config.known = false;
}

static qbool SB_Submit(sb_command_t command)
{
	char absolute[MAX_OSPATH];

	if (!sb_available)
		return false;
	if (command.kind == SB_REFRESH_FILE) {
		if (!Sys_AbsolutePath(command.path, absolute, sizeof(absolute)))
			return false;
		command.path = absolute;
	}
	return SB_RunCommand(&command);
}

qbool SB_BackendRefresh(const char *path)
{
	if (sb_available && !path) {
		qbool first_catalog = !sb_catalog_read;
		qbool changed = SB_PrepareSourceSelection(true);

		if (!sb_catalog_read)
			return false;
		if (first_catalog && changed)
			return SB_Submit((sb_command_t){ .kind = SB_RESTORE_SELECTION });
	}
	return SB_Submit((sb_command_t){ .kind = path ? SB_REFRESH_FILE : SB_REFRESH_SELECTION, .path = path });
}

qbool SB_BackendRefreshSource(sb_source_id_t id)
{
	sb_source_t *source = SB_FindSourceById(id);
	qbool updated = false, ok;

	if (!sb_available || !source)
		return false;
	ok = SB_RefreshOneSource(source, &updated);
	return SB_ApplySourceUpdates(updated, true) && ok;
}

qbool SB_BackendRefreshSources(qbool force)
{
	sb_source_t *source;
	qbool updated, apply_selection = false, ok = true;
	time_t now;

	if (!sb_available)
		return false;
	updated = !SB_PollQueued() && !SB_WaitingForFinalSources() && SB_PrepareSourceSelection(true);
	if (!sb_catalog_read)
		return false;
	if (updated)
		SB_SupersedeFile();
	// A failed publication may have consumed the marks without changing the rows.
	updated |= sb_view.status == SB_SOURCE_ERROR && !SB_FileCommandActive();
	if (!sb_view.id) {
		if (sb_inforetries.integer > 0)
			SB_DropStartupRoutes();
		++sb_view.id;
		updated = true;
	}
	now = time(NULL);
	for (source = sb_sources; source; source = source->next) {
		double age = difftime(now, source->info.last_loaded);

		if (!source->info.selected)
			continue;
		if (!force && source->info.kind == SB_SOURCE_MASTER && source->info.last_loaded > 0 &&
		    age >= 0 && age < sb_sourcevalidity.value * 60) {
			// Space still applies this selection even when no query is needed.
			if (SB_FileCommandActive() || sb_list_origin == SB_LIST_STANDALONE) {
				SB_SupersedeFile();
				apply_selection = true;
			}
			continue;
		}
		if (SB_SourcesCommandActive() && source->load_revision) {
			SB_ReplaceSourceLoad(source, NULL);
			source->info.status = SB_SOURCE_READY;
		}
		if (!SB_RefreshOneSource(source, &updated))
			ok = false;
	}
	// Keep the file's rows until the other selected loads finish. If the last
	// one fails, the skipped master's list is still available for this Space.
	if (apply_selection && !updated && !SB_DeferSelectionPoll()) {
		updated = true;
		for (source = sb_sources; source; source = source->next) {
			if (source->info.selected && source->load_revision) {
				source->apply_on_failure = true;
				updated = false;
			}
		}
	}
	return SB_ApplySourceUpdates(updated, true) && ok;
}

static qbool SB_StartSourcesCommand(qbool refresh)
{
	if (!sb_available || !sb_completion_event)
		return false;
	if (SB_CommandActive()) {
		Com_Printf("Server list refresh is still pending\n");
		return true;
	}
	if (!sb_view.id && sb_inforetries.integer > 0)
		SB_DropStartupRoutes();
	sb_refresh_command = (sb_refresh_command_t){
		.id = ++sb_view.id,
		.kind = refresh ? SB_COMMAND_FULL : SB_COMMAND_SOURCES,
		.stage = refresh ? SB_COMMAND_REFRESH_SOURCES : SB_COMMAND_SOURCES_ONLY
	};
	// An individual source may fail while the rest of the selection is usable.
	if (!SB_BackendRefreshSources(true) && (!sb_catalog_read || !SB_CommandActive())) {
		SB_RevokeRefreshCommand();
		return false;
	}
	return true;
}

void SB_BackendSourcesUpdate_f(void)
{
	if (!SB_StartSourcesCommand(false))
		Com_Printf("Could not start source update\n");
}

// A name lookup can prepare the catalog without publishing its selection.
static qbool SB_SelectionNeedsActivation(void)
{
	return sb_selection_pending && sb_list_origin != SB_LIST_STANDALONE && !SB_CommandActive();
}

// A file edit can publish a partial selection before the first menu visit.
static qbool SB_HasPendingActivation(void)
{
	const sb_source_t *source;

	if (sb_list_origin == SB_LIST_SELECTION && !sb_selection_pending) {
		for (source = sb_sources; source; source = source->next) {
			if (source->info.selected && source->activation_pending)
				return true;
		}
	}
	return false;
}

static qbool SB_ActivationBlocked(void)
{
	// Merging a passive cache during a poll would restart it with new rows.
	return SB_CommandActive() || (!sb_autoupdate.integer &&
	       (sb_poll_id || (sb_route_id && sb_findroutes.integer) || SB_SelectedLoadPending()));
}

static void SB_ActivateRemainingSources(void)
{
	sb_source_t *source;
	qbool passive = !sb_autoupdate.integer;

	sb_retry_activation = SB_ActivationBlocked();
	if (sb_retry_activation)
		return;
	for (source = sb_sources; source; source = source->next) {
		if (!source->activation_pending)
			continue;
		source->activation_pending = false;
		if (source->info.selected && (!passive || source->info.kind != SB_SOURCE_FILE))
			SB_StartSourceLoad(source, passive);
	}
	SB_UpdateSources();
}

qbool SB_BackendRefreshCommand(const char *argument)
{
	sb_refresh_command_t previous = sb_refresh_command;
	qbool status_only = argument && !strcmp(argument, "info");

	if (status_only && sb_inforetries.integer <= 0) {
		if (!sb_available)
			return false;
		if (sb_poll_id && !SB_CommandActive())
			SB_TakePoll();
		if (SB_CommandActive() || sb_poll_id)
			Com_Printf("Server list refresh is still pending\n");
		else
			TP_InsertTrigger("f_sbrefreshdone");
		return true;
	}
	if (!argument)
		return SB_StartSourcesCommand(true);
	if (!sb_available || !sb_completion_event)
		return false;
	if (status_only) {
		qbool apply_marks = sb_catalog_read && sb_list_origin == SB_LIST_SELECTION && SB_SourceConfigPending();

		// An ordinary menu poll may have finished while the menu was closed.
		if (sb_poll_id && !SB_CommandActive())
			SB_TakePoll();
		// Resolving an early source against the catalog may start a menu poll.
		if (!apply_marks && !SB_CommandActive() && !sb_poll_id && !sb_autoupdate.integer &&
		    (!sb_catalog_read || SB_SelectionNeedsActivation()))
			SB_BackendOpen();
		if (SB_CommandActive() || sb_poll_id || sb_standalone_revision) {
			Com_Printf("Server list refresh is still pending\n");
			return true;
		}
		if (!sb_autoupdate.integer && SB_HasPendingActivation()) {
			// A completed edit may still be waiting for the menu to take its DNS or routes.
			if (sb_view.source_pending)
				SB_ApplyLoads();
			SB_TakeRoutes();
			SB_ActivateRemainingSources();
			if (sb_retry_activation) {
				Com_Printf("Server list refresh is still pending\n");
				return true;
			}
		}
		if (apply_marks || (sb_list_origin != SB_LIST_STANDALONE && SB_SelectedLoadPending())) {
			// Replace passive cache requests before INFO takes ownership of the wait.
			if (apply_marks && !SB_ApplySourceConfig(false, true, NULL)) {
				sb_view.status = SB_SOURCE_ERROR;
				SB_UpdateSources();
				return false;
			}
			sb_refresh_command = (sb_refresh_command_t){
				.id = ++sb_view.id, .kind = SB_COMMAND_INFO, .stage = SB_COMMAND_INFO_SOURCES
			};
			// Publish under INFO so changing membership cannot start a ping pass.
			if (apply_marks && !SB_ApplySourceUpdates(true, true))
				return false;
			if (SB_SelectedLoadPending())
				SB_ApplyLoads();
			else
				SB_ContinueInfoSources();
			return true;
		}
		if (SB_StatusNeedsFullRefresh())
			return SB_StartSourcesCommand(true);
		sb_refresh_command = (sb_refresh_command_t){
			.id = ++sb_view.id, .kind = SB_COMMAND_INFO, .stage = SB_COMMAND_POLL
		};
		return SB_StartStatusCommand();
	}

	// Only rejection before SB_RunCommand advances the ID leaves the previous
	// command intact. An accepted file can fail before or after DNS completes.
	sb_refresh_command = (sb_refresh_command_t){
		.id = sb_view.id + 1, .kind = SB_COMMAND_FILE, .stage = SB_COMMAND_POLL
	};
	if (!SB_BackendRefresh(argument)) {
		sb_refresh_command = previous;
		return false;
	}
	return true;
}

static sb_list_result_t SB_StartStatusPoll(void)
{
	const sb_udp_settings_t settings = SB_UDPSettings();
	netadr_t *addresses;
	size_t i;

	if (!settings.status_attempts)
		return SB_LIST_READY;
	if (!sb_view.count) {
		sb_view.status = SB_COMPLETE;
		SB_RecordRefreshCompletion();
		return SB_LIST_READY;
	}

	addresses = Q_malloc(sb_view.count * sizeof(*addresses));
	for (i = 0; i < sb_view.count; ++i)
		addresses[i] = sb_view.rows[i].address;

	// A first route build needs direct pings, but must keep the current list.
	SB_TakeStartupRoutes();
	if (sb_findroutes.integer && !sb_routes.result && !sb_route_id) {
		SB_StartPoll(&(sb_addresses_t){ .addresses = addresses, .count = sb_view.count });
	} else {
		sb_poll_id = SB_UDPStart(addresses, sb_view.count, SB_UDP_POLL_STATUS, SB_PollCommandActive(), "", &settings);
		if (SB_PollCommandActive())
			sb_refresh_command.poll_id = sb_poll_id;
	}
	Q_free(addresses);
	if (!sb_poll_id) {
		sb_view.status = SB_POLL_ERROR;
		return SB_LIST_POLL_FAILED;
	}
	sb_poll_status = true;
	SB_TakeRowStatus();
	SB_CancelRowStatus();
	sb_view.status = SB_POLLING;
	return SB_LIST_POLL_STARTED;
}

qbool SB_BackendRefreshStatus(void)
{
	if (!sb_available)
		return false;
	if (sb_inforetries.integer <= 0 || sb_poll_id || sb_standalone_revision || SB_CommandActive())
		return true;
	if (SB_StatusNeedsFullRefresh() && (sb_view.status == SB_IDLE || !sb_view.source_pending))
		return SB_BackendRefresh(NULL);
	return SB_StartStatusPoll() != SB_LIST_POLL_FAILED;
}

qbool SB_BackendRefreshRowStatus(const netadr_t *address)
{
	const sb_browser_row_t *row = SB_FindRow(address);

	if (!row)
		return false;
	SB_TakeRowStatus();
	// The mass poll cannot publish another status for a row once it has
	// published that row's answer or timeout.
	if ((sb_poll_id && sb_poll_status && row->status_poll_id != sb_poll_id) ||
	    (sb_row_request.id && !SB_CompareAddresses(address, &sb_row_request.address)))
		return true;
	sb_row_request.id = SB_UDPRequestSingle(SB_UDP_ROW, address, row->info.proxy, SB_BackendInfoTimeout());
	sb_row_request.address = *address;
	return sb_row_request.id != 0;
}

qbool SB_BackendAddServer(const char *text)
{
	netadr_t address;
	qbool added = false;

	if (!sb_available)
		return false;
	SB_BackendCancelAdd();
	if (NET_ParseNumericAdr(text, &address)) {
		if (!address.port)
			address.port = htons(PORT_SERVER);
		SB_AcceptAddedServer(&address, &added);
		if (added)
			SB_ApplyAddedServer(sb_poll_id || (sb_route_id && sb_findroutes.integer));
		else
			SB_ApplySourceUpdates(false, false);
	} else {
		sb_load_request_t *request = SB_CreateLoad(NULL, "");

		if (!request)
			return false;
		if (!SB_ListAppendLine(&request->list, text) || request->list.name_count != 1) {
			SB_LoadFree(request);
			return false;
		}
		request->source_id = SB_UNBOUND_SOURCE_ID;
		sb_add_revision = request->revision;
		sb_view.add_status = SB_ADD_RESOLVING;
		SB_LoadUpdate(SB_UNBOUND_SOURCE_ID, request);
	}
	return sb_view.add_status != SB_ADD_FAILED;
}

void SB_BackendCancelAdd(void)
{
	if (sb_add_revision)
		SB_LoadUpdate(SB_UNBOUND_SOURCE_ID, NULL);
	sb_add_revision = 0;
	SB_BackendCancelAddedPing(sb_add_ping_id);
	sb_view.add_status = SB_ADD_IDLE;
}

qbool SB_BackendTakeAddedServer(netadr_t *address, uint64_t *ping_id)
{
	if (sb_view.add_status != SB_ADD_READY)
		return false;
	*address = sb_added_address;
	*ping_id = sb_add_ping_id;
	sb_view.add_status = SB_ADD_IDLE;
	return true;
}

qbool SB_BackendPollAddedPing(uint64_t ping_id, const netadr_t *address, int *rtt)
{
	sb_udp_card_result_t result;
	sb_browser_row_t *row;

	if (!ping_id || ping_id != sb_add_ping_id || SB_CompareAddresses(address, &sb_added_address) ||
	    !SB_UDPReadSingle(SB_UDP_ADD_PING, ping_id, &result))
		return false;
	*rtt = result.reply == SB_REPLIED ? result.rtt : -1;
	row = SB_FindRow(address);
	// A list poll has its own samples for the row.
	if (row && !sb_poll_id) {
		row->reply = result.reply;
		row->rtt = result.rtt;
		++sb_view.ping_revision;
	}
	SB_UDPFreeSingleResult(&result);
	if (result.more_pings)
		return false;
	sb_add_ping_id = 0;
	return true;
}

void SB_BackendCancelAddedPing(uint64_t ping_id)
{
	if (ping_id && ping_id == sb_add_ping_id) {
		sb_add_ping_id = 0;
		SB_UDPCancelSingle(SB_UDP_ADD_PING);
	}
}

void SB_BackendOpen(void)
{
	qbool first_catalog = !sb_catalog_read, selection_changed = false, before_refresh;

	if (!sb_available || SB_DeferSelectionPoll())
		return;
	if (!sb_catalog_read || SB_SourceConfigPending())
		selection_changed = SB_PrepareSourceSelection(false);
	// Opening the menu may populate Sources without applying it over an explicit file.
	if ((first_catalog || !selection_changed) && (SB_FileCommandActive() || sb_list_origin == SB_LIST_STANDALONE)) {
		// If realloc failed on first open, the view still has the old source count.
		if (sb_catalog_read && (first_catalog || sb_view.source_count != SB_SourceViewCount(sb_unbound.numeric.count != 0)))
			SB_UpdateSources();
		return;
	}
	if (!selection_changed && SB_HasPendingActivation()) {
		SB_ActivateRemainingSources();
		return;
	}
	if (SB_SelectionNeedsActivation())
		selection_changed = true;
	before_refresh = (!sb_view.rows_revision || sb_view.status == SB_IDLE) &&
	                 !sb_view.source_pending && !SB_CommandActive();
	if (selection_changed && !sb_autoupdate.integer &&
	    (before_refresh || (sb_view.status == SB_IDLE && !SB_CommandActive()))) {
		// Restore source membership without fetching lists or probing servers.
		sb_view.status = SB_IDLE;
		if (before_refresh)
			SB_ScheduleLoads(SB_LOAD_CACHE_ONLY);
		SB_ApplySourceUpdates(true, false);
		return;
	}
	if (sb_autoupdate.integer && sb_view.status == SB_IDLE && !SB_CommandActive())
		SB_Submit((sb_command_t){
			.kind = sb_view.rows_revision || sb_view.source_pending ? SB_REFRESH_SELECTION : SB_RESTORE_SELECTION
		});
	else if (selection_changed)
		SB_Submit((sb_command_t){ .kind = SB_RESTORE_SELECTION });
}

qbool SB_BackendAddSource(const char *name, const char *path, const char *type)
{
	sb_source_definition_t definition = { 0 };
	sb_source_t *added;
	char line[SB_CATALOG_LINE_SIZE];

	if (!sb_available || !name || !path ||
	    strlcpy(definition.name, name, sizeof(definition.name)) >= sizeof(definition.name) ||
	    strlcpy(definition.location, path, sizeof(definition.location)) >= sizeof(definition.location))
		return false;
	if (!type)
		definition.kind = SB_IsHTTP(path) ? SB_SOURCE_HTTP : SB_SOURCE_FILE;
	else if (!strcasecmp(type, "master"))
		definition.kind = SB_SOURCE_MASTER;
	else if (!strcasecmp(type, "url"))
		definition.kind = SB_SOURCE_HTTP;
	else if (!strcasecmp(type, "file"))
		definition.kind = SB_SOURCE_FILE;
	else
		return false;
	definition.relative_file = definition.kind == SB_SOURCE_FILE && !SB_AbsoluteFile(path);
	if (!SB_CatalogLine(&definition, line))
		return false;
	if (sb_catalog_read)
		return SB_SaveSource(0, &definition, true);
	if (sb_view.catalog_error)
		return false;
	added = SB_RegisterSource(&definition);
	if (!added)
		return false;
	return added->info.selected ? SB_Submit((sb_command_t){ .kind = SB_RESTORE_SELECTION }) : SB_UpdateSources();
}

static sb_source_t *SB_SourceForCommand(const char *name)
{
	if (!sb_available || !name || !*name || strlen(name) >= SB_SOURCE_NAME)
		return NULL;
	// Resolve early additions against disk before looking up an ID. Once
	// loaded, leave pending marks for the menu, refresh or explicit selection.
	if (!sb_catalog_read) {
		SB_PrepareSourceSelection(true);
		if (!sb_catalog_read || !SB_UpdateSources())
			return NULL;
	}
	return SB_FindSource(name);
}

qbool SB_BackendSelectSource(const char *name, qbool toggle)
{
	sb_source_t *source = SB_SourceForCommand(name);

	return source && SB_BackendSelectSourceById(source->info.id, toggle);
}

qbool SB_BackendSelectSourceById(sb_source_id_t id, qbool toggle)
{
	if (!sb_available || !id || (id == SB_UNBOUND_SOURCE_ID ? !sb_unbound.numeric.count : !SB_FindSourceById(id)))
		return false;
	if (SB_SourceConfigPending())
		SB_PrepareSourceSelection(false);
	return SB_Submit((sb_command_t){ .kind = toggle ? SB_TOGGLE_SOURCE : SB_SELECT_SOURCE, .source_id = id });
}

qbool SB_BackendMarkSources(sb_source_marks_t marks)
{
	if (!sb_available || !sb_catalog_read || (!sb_sources && !sb_unbound.numeric.count))
		return false;
	SB_PrepareSourceSelection(false);
	return SB_Submit((sb_command_t){ .kind = SB_MARK_SOURCES, .marks = marks });
}

qbool SB_BackendEditSource(const char *name, const netadr_t *address, qbool add)
{
	return SB_EditSource(SB_SourceForCommand(name), address, add);
}

qbool SB_BackendEditSourceById(sb_source_id_t id, const netadr_t *address, qbool add)
{
	return sb_available && SB_EditSource(SB_FindSourceById(id), address, add);
}

qbool SB_BackendSourceContains(sb_source_id_t id, const netadr_t *address)
{
	const sb_source_t *source = SB_FindSourceById(id);

	return id == SB_UNBOUND_SOURCE_ID ? SB_AddressInList(&sb_unbound.numeric, address) :
	       source && SB_AddressInList(&source->list, address);
}

void SB_BackendCancel(void)
{
	if (sb_available) {
		sb_source_t *source;

		sb_retry_activation = false;
		for (source = sb_sources; source; source = source->next) {
			source->activation_pending = false;
			if (source->load_revision && source->info.kind != SB_SOURCE_FILE && source->info.last_loaded <= 0)
				source->retry_if_empty = true;
		}
		++sb_route_history_revision;
		SB_RevokeRefreshCommand();
		++sb_view.id;
		SB_StopPoll();
		if (sb_startup_routes_pending)
			SB_RouteWorkerInvalidate(UINT64_MAX, false);
		sb_startup_routes_pending = false;
		SB_ClearRoutes();
		++sb_view.ping_revision;
		if (sb_view.source_pending) {
			SB_ScheduleLoads(SB_LOAD_CANCEL);
			SB_UpdateSources();
		}
		SB_BackendCancelAdd();
		sb_view.status = SB_CANCELLED;
	}
}

qbool SB_BackendCancelPending(void)
{
	if (!SB_CommandActive() && !sb_poll_id && !sb_row_request.id && !sb_view.source_pending && !SB_BackendRoutePending())
		return false;
	SB_BackendCancel();
	return true;
}

static void SB_IgnoreProxyChanged(cvar_t *var, char *value, qbool *cancel)
{
	if (!strcmp(var->string, value))
		return;
	++sb_route_history_revision;
	if (!sb_view.id)
		sb_startup_routes_pending = SB_RouteWorkerLoadCache(value);
	else {
		SB_RouteWorkerInvalidate(UINT64_MAX, false);
		sb_startup_routes_pending = false;
	}
	sb_route_id = 0;
	SB_ClearRoutes();
	++sb_view.ping_revision;
}

static void SB_TakeRoutes(void)
{
	sb_route_table_t table;

	if (!sb_findroutes.integer || !sb_route_id)
		return;
	table = SB_RouteWorkerTake();
	if (table.id == sb_route_id) {
		sb_route_id = 0;
		SB_RecordRefreshCompletion();
		if (table.result) {
			SB_ClearRoutes();
			sb_routes = table;
			++sb_view.ping_revision;
			Com_Printf("Ping tree has been created\n");
			return;
		}
	}
	SB_RouteTableFree(&table);
}

qbool SB_BackendRoutesEnabled(void)
{
	return sb_findroutes.integer != 0;
}

qbool SB_BackendRoutePending(void)
{
	return sb_findroutes.integer && (sb_view.source_pending || sb_route_id);
}

uint32_t SB_BackendRoutePing(size_t row)
{
	if (sb_findroutes.integer && sb_routes.result && row < sb_view.count && row < sb_routes.job->count &&
	    (sb_routes.id || !SB_CompareAddresses(&sb_view.rows[row].address, &sb_routes.job->targets[row].address))) {
		if (sb_proxy_routes && sb_proxy_routes[row])
			return sb_proxy_routes[row]->rtt;
		return sb_routes.result->routes[row + 1].rtt;
	}
	return SB_ROUTE_RTT_UNKNOWN;
}

static sb_proxy_route_t *SB_ProxyRoute(const netadr_t *address)
{
	const sb_route_target_t *target;
	const sb_route_entry_t *routes;
	sb_proxy_route_t *route;
	size_t index, node, count = 0;

	if (!sb_findroutes.integer || !sb_routes.result)
		return NULL;
	target = SB_RouteFindTarget(sb_routes.job, address);
	if (!target)
		return NULL;
	index = target - sb_routes.job->targets;
	if (sb_proxy_routes && sb_proxy_routes[index])
		return sb_proxy_routes[index];

	routes = sb_routes.result->routes;
	if (routes[index + 1].previous == SB_ROUTE_NO_NODE)
		return NULL;
	for (node = routes[index + 1].previous; node; node = routes[node].previous)
		++count;
	if (!sb_proxy_routes)
		sb_proxy_routes = Q_calloc(sb_routes.job->count, sizeof(*sb_proxy_routes));
	route = Q_malloc(sizeof(*route) + count * sizeof(*route->hops));
	route->id = sb_routes.id;
	route->destination = index + 1;
	route->count = count;
	route->rtt = routes[index + 1].rtt;
	for (node = routes[index + 1].previous; node; node = routes[node].previous)
		route->hops[--count] = (sb_proxy_hop_t){ node, routes[node].rtt, true };
	sb_proxy_routes[index] = route;
	return route;
}

const sb_proxy_route_t *SB_BackendProxyRoute(const netadr_t *address)
{
	return SB_ProxyRoute(address);
}

static uint32_t SB_ProxyPing(size_t from, size_t to, uint32_t rtt)
{
	uint32_t leg = SB_RouteLegPing(&sb_routes, from, to);

	if (leg >= SB_ROUTE_RTT_UNKNOWN - rtt)
		return SB_ROUTE_RTT_UNKNOWN;
	return rtt + leg;
}

qbool SB_BackendToggleHop(const netadr_t *address, uint64_t id, size_t hop)
{
	sb_proxy_route_t *route = SB_ProxyRoute(address);
	size_t i, from = 0;
	uint32_t rtt = 0;

	if (!route || !id || route->id != id || hop >= route->count || SB_BackendRoutePending())
		return false;
	route->hops[hop].enabled = !route->hops[hop].enabled;
	for (i = 0; i < route->count; ++i) {
		sb_proxy_hop_t *step = &route->hops[i];

		step->rtt = SB_ROUTE_RTT_UNKNOWN;
		if (step->enabled) {
			rtt = SB_ProxyPing(from, step->node, rtt);
			step->rtt = rtt;
			from = step->node;
		}
	}
	route->rtt = SB_ProxyPing(from, route->destination, rtt);
	++sb_view.ping_revision;
	return true;
}

qbool SB_BackendPublishedRoute(const netadr_t *address, char *path, size_t capacity, uint32_t *rtt)
{
	const sb_proxy_route_t *route = SB_ProxyRoute(address);
	size_t i, length = 0;

	if (!capacity)
		return false;
	path[0] = 0;
	if (!route)
		return false;
	for (i = 0; i < route->count; ++i) {
		const sb_proxy_hop_t *hop = &route->hops[i];
		const char *proxy;
		size_t proxy_len;

		if (!hop->enabled)
			continue;
		proxy = NET_AdrToString(sb_routes.job->targets[hop->node - 1].address);
		proxy_len = strlen(proxy);
		if (length + (length != 0) + proxy_len >= capacity) {
			path[0] = 0;
			return false;
		}
		if (length)
			path[length++] = '@';
		memcpy(path + length, proxy, proxy_len + 1);
		length += proxy_len;
	}
	if (rtt)
		*rtt = route->rtt;
	return true;
}

static void SB_TakeStartupRoutes(void)
{
	sb_route_table_t table;

	if (!sb_findroutes.integer || !sb_startup_routes_pending || SB_SelectedCachePending() || !SB_RouteWorkerTakeStartup(&table))
		return;
	sb_startup_routes_pending = false;
	if (table.result && SB_StartupRoutesMatch(&table)) {
		SB_ClearRoutes();
		sb_routes = table;
		++sb_view.ping_revision;
	} else {
		SB_RouteTableFree(&table);
	}
}

qbool SB_BackendRoute(const netadr_t *address, char *path, size_t capacity)
{
	if (!capacity)
		return false;
	if (sb_findroutes.integer) {
		// An explicit connectbr can accept completed sources with the menu closed.
		if (sb_view.source_pending)
			SB_ApplyLoads();
		SB_TakeRoutes();
		SB_TakeStartupRoutes();
	}
	return SB_BackendPublishedRoute(address, path, capacity, NULL);
}

static const sb_browser_view_t *SB_CurrentView(void)
{
	return sb_view.id || sb_view.source_revision || sb_view.status == SB_SOURCE_ERROR || sb_view.catalog_error ||
	       sb_unbound.numeric.count || sb_view.add_status != SB_ADD_IDLE ? &sb_view : NULL;
}

const sb_browser_view_t *SB_BackendUpdateView(void)
{
	if (sb_view.source_pending || sb_add_revision)
		SB_ApplyLoads();
	SB_TakePoll();
	SB_TakeRowStatus();
	SB_TakeRoutes();
	SB_TakeStartupRoutes();
	return SB_CurrentView();
}

const sb_browser_view_t *SB_BackendUpdateMenu(void)
{
	if (SB_SourceConfigPending())
		SB_BackendOpen();
	SB_BackendUpdateView();
	if (sb_retry_activation && !SB_ActivationBlocked()) {
		sb_retry_activation = false;
		if (SB_HasPendingActivation())
			SB_ActivateRemainingSources();
	}
	return SB_CurrentView();
}
