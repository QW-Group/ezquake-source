#ifndef SB_ROUTES_H
#define SB_ROUTES_H

#include <stddef.h>
#include <stdint.h>
#include "q_shared.h"
#include "net.h"

#define SB_ROUTE_NO_NODE SIZE_MAX
#define SB_ROUTE_RTT_UNKNOWN UINT32_MAX

typedef struct {
	netadr_t address;
	size_t first_edge, edge_count;
} sb_route_node_t;

typedef struct {
	size_t to;
	uint32_t rtt;
} sb_route_edge_t;

typedef struct {
	uint64_t revision;
	size_t node_count, edge_count;
	// Index zero is the local client. Each node describes its outgoing edges.
	const sb_route_node_t *nodes;
	const sb_route_edge_t *edges;
} sb_route_snapshot_t;

typedef struct {
	uint32_t rtt;
	size_t previous;
} sb_route_entry_t;

typedef struct {
	uint64_t revision;
	size_t count;
	sb_route_entry_t routes[];
} sb_route_result_t;

// The caller keeps the snapshot immutable during the calculation and owns the
// returned result. Result indices refer to the nodes in that snapshot.
sb_route_result_t *SB_RouteCompute(const sb_route_snapshot_t *snapshot);

#endif
