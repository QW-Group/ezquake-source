#include "quakedef.h"
#include "sb_routes.h"

static size_t SB_RouteNearest(const size_t *remaining, size_t count, const sb_route_entry_t *routes)
{
	size_t i, nearest = SB_ROUTE_NO_NODE;
	uint32_t best = SB_ROUTE_RTT_UNKNOWN;

	for (i = 0; i < count; ++i) {
		uint32_t rtt = routes[remaining[i]].rtt;

		if (rtt < best || (nearest != SB_ROUTE_NO_NODE && rtt == best && remaining[i] < remaining[nearest])) {
			nearest = i;
			best = rtt;
		}
	}
	return nearest;
}

static void SB_RouteRelax(const sb_route_snapshot_t *snapshot, sb_route_entry_t *routes, size_t from)
{
	const sb_route_node_t *node = &snapshot->nodes[from];
	uint32_t rtt = routes[from].rtt;
	size_t i;

	for (i = 0; i < node->edge_count; ++i) {
		const sb_route_edge_t *edge = &snapshot->edges[node->first_edge + i];
		uint32_t next;

		if (edge->rtt >= SB_ROUTE_RTT_UNKNOWN - rtt)
			continue;
		next = rtt + edge->rtt;
		if (next < routes[edge->to].rtt) {
			routes[edge->to].rtt = next;
			routes[edge->to].previous = from;
		}
	}
}

static void SB_RouteDijkstra(const sb_route_snapshot_t *snapshot, sb_route_entry_t *routes,
                            size_t *remaining, size_t count)
{
	routes[0].rtt = 0;
	while (count) {
		size_t nearest = SB_RouteNearest(remaining, count, routes);
		size_t from;

		if (nearest == SB_ROUTE_NO_NODE)
			break;
		from = remaining[nearest];
		remaining[nearest] = remaining[--count];
		SB_RouteRelax(snapshot, routes, from);
	}
}

sb_route_result_t *SB_RouteCompute(const sb_route_snapshot_t *snapshot)
{
	sb_route_result_t *result;
	size_t *remaining;
	size_t i, count = 0;

	if (!snapshot || !snapshot->node_count || !snapshot->nodes ||
	    (snapshot->edge_count && !snapshot->edges) ||
	    snapshot->node_count > (SIZE_MAX - sizeof(*result)) / sizeof(*result->routes))
		return NULL;
	for (i = 0; i < snapshot->edge_count; ++i) {
		if (snapshot->edges[i].to >= snapshot->node_count)
			return NULL;
	}

	result = malloc(sizeof(*result) + snapshot->node_count * sizeof(*result->routes));
	remaining = malloc(snapshot->node_count * sizeof(*remaining));
	if (!result || !remaining)
		goto failed;

	result->revision = snapshot->revision;
	result->count = snapshot->node_count;
	for (i = 0; i < snapshot->node_count; ++i) {
		const sb_route_node_t *node = &snapshot->nodes[i];

		if (node->first_edge > snapshot->edge_count || node->edge_count > snapshot->edge_count - node->first_edge)
			goto failed;
		// Destinations without outgoing edges can receive a distance but never relax another node.
		if (node->edge_count)
			remaining[count++] = i;
		result->routes[i] = (sb_route_entry_t){ SB_ROUTE_RTT_UNKNOWN, SB_ROUTE_NO_NODE };
	}

	SB_RouteDijkstra(snapshot, result->routes, remaining, count);

	free(remaining);
	return result;
failed:
	free(remaining);
	free(result);
	return NULL;
}
