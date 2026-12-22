#ifndef SB_SOURCE_FILE_H
#define SB_SOURCE_FILE_H

#include "sb_list.h"
#include "sb_backend.h"

#define SB_CATALOG_LINE_SIZE (MAX_OSPATH + SB_SOURCE_NAME + 16)

qbool SB_AbsoluteFile(const char *path);
// Pass an empty list and release it with SB_ListFree, including after failure.
// Pass NULL for editable when reading a standalone list.
qbool SB_ListFileRead(const char *path, sb_list_input_t *list, qbool *editable);
qbool SB_ListReadGameFile(const char *path, sb_list_input_t *list);
qbool SB_ListFileWrite(const char *path, const sb_list_input_t *list);
typedef struct {
	char path[MAX_OSPATH];
	uint64_t device, id, changed;
	FILE *guard;
} sb_created_list_t;

qbool SB_NewListNameAllowed(const char *name);
qbool SB_CreateListFile(const char *name, sb_created_list_t *created);
qbool SB_CreatedListUnchanged(sb_created_list_t *created);
void SB_FinishListFile(sb_created_list_t *created, qbool saved);
qbool SB_ReplaceFile(const char *temporary, const char *path);
qbool SB_SourceCacheRead(const char *path, const char *location, sb_list_input_t *list, time_t *loaded);
qbool SB_SourceCacheStage(const char *path, const char *location, const sb_addresses_t *list, time_t loaded,
                          char *temporary, size_t capacity);
typedef struct {
	char *data;
	size_t length;
	qbool incomplete;
} sb_catalog_t;

// Returning false from accept skips a conflicting entry and prevents writeback.
qbool SB_CatalogRead(sb_catalog_t *catalog, qbool (*accept)(const sb_source_definition_t *, void *), void *context);
int SB_CatalogLine(const sb_source_definition_t *definition, char line[SB_CATALOG_LINE_SIZE]);
// On success the snapshot takes ownership of *data, including for empty catalogs.
qbool SB_CatalogWrite(sb_catalog_t *catalog, char **data, size_t length);

#endif
