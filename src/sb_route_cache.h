#ifndef SB_ROUTE_CACHE_H
#define SB_ROUTE_CACHE_H

#include "sb_pingstatus.h"
#include "sb_list.h"

// Bound both the on-disk graph and the history retained between polls.
#define SB_ROUTE_CACHE_MAX_TARGETS 65535
#define SB_ROUTE_CACHE_MAX_EDGES (1024 * 1024)

sb_route_table_t SB_RouteCacheRead(const char *path, const sb_addresses_t *ignored);
// Writes a complete temporary file for an atomic replacement after the generation check.
qbool SB_RouteCacheStage(const char *path, const sb_route_snapshot_t *snapshot,
                        const sb_pingstatus_result_t *measurements, char *temporary, size_t capacity);

#endif
