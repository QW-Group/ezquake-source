#include "quakedef.h"
#include "sb_list.h"
#include "sb_route_cache.h"
#include <zlib.h>

// Fixed-width records. All integers use network byte order.
typedef struct {
	byte magic[8], targets[4], edges[4], direct[4], checksum[4];
} sb_cache_header_t;

typedef struct {
	byte family, address[16], port[2], scope[4], edge_count[4], unix_time[8], carried;
} sb_cache_target_t;

typedef struct {
	byte to[4], rtt[4];
} sb_cache_edge_t;

static const byte sb_cache_magic[] = { 'E', 'Z', 'Q', 'R', 'O', 'U', 'T', 2 };

static uint32_t SB_CacheRead32(const byte field[4])
{
	uint32_t value;

	memcpy(&value, field, sizeof(value));
	return ntohl(value);
}

static void SB_CacheWrite32(byte field[4], uint32_t value)
{
	value = htonl(value);
	memcpy(field, &value, sizeof(value));
}

static uint32_t SB_CacheChecksum(const sb_cache_header_t *header, const sb_cache_target_t *targets,
	size_t target_count, const sb_cache_edge_t *edges, size_t edge_count)
{
	uLong sum = crc32(0, (const Bytef *)header, offsetof(sb_cache_header_t, checksum));

	if (!target_count)
		return (uint32_t)sum;
	sum = crc32(sum, (const Bytef *)targets, (uInt)(target_count * sizeof(*targets)));
	return (uint32_t)crc32(sum, (const Bytef *)edges, (uInt)(edge_count * sizeof(*edges)));
}

static qbool SB_CacheDecodeTarget(const sb_cache_target_t *record, netadr_t *address)
{
	if (record->family == 4) {
		address->type = NA_IP;
		memcpy(address->ip, record->address, sizeof(address->ip));
	}
	else if (record->family == 6) {
		address->type = NA_IPV6;
		memcpy(address->ip6, record->address, sizeof(address->ip6));
		address->scope_id = SB_CacheRead32(record->scope);
	}
	else {
		return false;
	}
	memcpy(&address->port, record->port, sizeof(record->port));
	return address->port != 0;
}

static qbool SB_CacheEncodeTarget(sb_cache_target_t *record, const sb_route_node_t *node)
{
	const netadr_t *address = &node->address;

	if (address->type == NA_IP) {
		record->family = 4;
		memcpy(record->address, address->ip, sizeof(address->ip));
	}
	else if (address->type == NA_IPV6) {
		record->family = 6;
		memcpy(record->address, address->ip6, sizeof(address->ip6));
		SB_CacheWrite32(record->scope, address->scope_id);
	}
	else {
		return false;
	}
	memcpy(record->port, &address->port, sizeof(record->port));
	SB_CacheWrite32(record->edge_count, (uint32_t)node->edge_count);
	return address->port != 0;
}

static sb_route_table_t SB_CacheCompute(const sb_cache_target_t *targets, size_t target_count,
	const sb_cache_edge_t *saved_edges, size_t edge_count, size_t direct, const sb_addresses_t *ignored)
{
	sb_route_table_t table = { 0 };
	sb_route_node_t *nodes = calloc(target_count + 1, sizeof(*nodes));
	sb_route_edge_t *edges = malloc(edge_count * sizeof(*edges));
	sb_route_snapshot_t snapshot = { .node_count = target_count + 1, .edge_count = edge_count, .nodes = nodes, .edges = edges };
	time_t now = time(NULL);
	size_t i, offset = direct;

	if (!nodes || !edges) {
		goto done;
	}
	table.job = calloc(1, sizeof(*table.job) + target_count * sizeof(*table.job->targets));
	if (!table.job) {
		goto done;
	}
	table.job->count = target_count;
	nodes[0].edge_count = direct;
	for (i = 0; i < target_count; ++i) {
		sb_route_node_t *node = &nodes[i + 1];
		sb_route_target_t *target = &table.job->targets[i];

		node->first_edge = offset;
		node->edge_count = SB_CacheRead32(targets[i].edge_count);
		if (node->edge_count > edge_count - offset || !SB_CacheDecodeTarget(&targets[i], &node->address) ||
			(i && SB_CompareAddresses(&nodes[i].address, &node->address) >= 0)) {
			goto done;
		}
		target->address = node->address;
		target->rtt = -1;
		offset += node->edge_count;
		if (targets[i].carried > 1 || (targets[i].carried && !node->edge_count))
			goto done;
	}
	if (offset != edge_count) {
		goto done;
	}
	for (i = 0; i < edge_count; ++i) {
		size_t to = SB_CacheRead32(saved_edges[i].to);
		uint32_t rtt = SB_CacheRead32(saved_edges[i].rtt);

		if (!to || to > target_count || rtt >= UINT16_MAX) {
			goto done;
		}
		edges[i] = (sb_route_edge_t){ to, rtt };
		if (i < direct) {
			if (i && to <= edges[i - 1].to) {
				goto done;
			}
			table.job->targets[to - 1].rtt = (int)rtt;
		}
	}
	// Validate the full graph before filtering. Keep the saved offsets intact.
	for (i = 0; i < target_count; ++i) {
		sb_route_node_t *node = &nodes[i + 1];
		uint64_t measured = ((uint64_t)SB_CacheRead32(targets[i].unix_time) << 32) |
		                    SB_CacheRead32(targets[i].unix_time + 4);

		if (targets[i].carried && (!measured || now <= 0 || measured > (uint64_t)now ||
		                            (uint64_t)now - measured > SB_PINGSTATUS_MAX_AGE))
			node->edge_count = 0;
		if (node->edge_count && SB_AddressInList(ignored, &node->address))
			node->edge_count = 0;
		table.job->targets[i].proxy = node->edge_count != 0;
	}
	table.result = SB_RouteCompute(&snapshot);
done:
	if (!table.result) {
		SB_RouteTableFree(&table);
	}
	free(nodes);
	free(edges);
	return table;
}

sb_route_table_t SB_RouteCacheRead(const char *path, const sb_addresses_t *ignored)
{
	sb_route_table_t table = { 0 };
	sb_cache_header_t header;
	sb_cache_target_t *targets = NULL;
	sb_cache_edge_t *edges = NULL;
	FILE *file = *path ? Sys_FOpenRegular(path) : NULL;
	size_t target_count, edge_count, direct;

	if (!file) {
		return table;
	}
	if (fread(&header, sizeof(header), 1, file) != 1 || memcmp(header.magic, sb_cache_magic, sizeof(header.magic))) {
		goto done;
	}
	target_count = SB_CacheRead32(header.targets);
	edge_count = SB_CacheRead32(header.edges);
	direct = SB_CacheRead32(header.direct);
	if (target_count > SB_ROUTE_CACHE_MAX_TARGETS || edge_count > SB_ROUTE_CACHE_MAX_EDGES ||
	    direct > target_count || direct > edge_count || (!direct && (target_count || edge_count)))
		goto done;
	// Without a direct RTT the only valid record is a checksummed empty header.
	if (direct) {
		targets = malloc(target_count * sizeof(*targets));
		edges = malloc(edge_count * sizeof(*edges));
		if (!targets || !edges || fread(targets, sizeof(*targets), target_count, file) != target_count ||
		    fread(edges, sizeof(*edges), edge_count, file) != edge_count)
			goto done;
	}
	if (fgetc(file) == EOF && !ferror(file) &&
	    SB_CacheChecksum(&header, targets, target_count, edges, edge_count) == SB_CacheRead32(header.checksum) &&
	    direct)
		table = SB_CacheCompute(targets, target_count, edges, edge_count, direct, ignored);
done:
	free(targets);
	free(edges);
	fclose(file);
	return table;
}

qbool SB_RouteCacheStage(const char *path, const sb_route_snapshot_t *snapshot,
                        const sb_pingstatus_result_t *measurements, char *temporary, size_t capacity)
{
	const size_t direct = snapshot->nodes[0].edge_count;
	const size_t target_count = direct ? snapshot->node_count - 1 : 0;
	const size_t edge_count = direct ? snapshot->edge_count : 0;
	sb_cache_header_t header;
	sb_cache_target_t *targets = NULL;
	sb_cache_edge_t *edges = NULL;
	FILE *file = NULL;
	size_t i;
	unsigned int attempt;
	qbool ok = false;

	if (!*path || target_count > SB_ROUTE_CACHE_MAX_TARGETS || edge_count > SB_ROUTE_CACHE_MAX_EDGES)
		return false;
	if (direct) {
		targets = calloc(target_count, sizeof(*targets));
		edges = malloc(edge_count * sizeof(*edges));
		if (!targets || !edges)
			goto done;
	}
	for (i = 0; i < target_count; ++i) {
		SB_CacheWrite32(targets[i].unix_time, (uint32_t)(measurements[i].unix_time >> 32));
		SB_CacheWrite32(targets[i].unix_time + 4, (uint32_t)measurements[i].unix_time);
		targets[i].carried = measurements[i].carried;
		if (!SB_CacheEncodeTarget(&targets[i], &snapshot->nodes[i + 1])) {
			goto done;
		}
	}
	for (i = 0; i < edge_count; ++i) {
		SB_CacheWrite32(edges[i].to, (uint32_t)snapshot->edges[i].to);
		SB_CacheWrite32(edges[i].rtt, snapshot->edges[i].rtt);
	}
	memcpy(header.magic, sb_cache_magic, sizeof(header.magic));
	SB_CacheWrite32(header.targets, (uint32_t)target_count);
	SB_CacheWrite32(header.edges, (uint32_t)edge_count);
	SB_CacheWrite32(header.direct, (uint32_t)direct);
	SB_CacheWrite32(header.checksum, SB_CacheChecksum(&header, targets, target_count, edges, edge_count));
	for (attempt = 0; attempt < 100; ++attempt) {
		if (!FS_FormatOSPath(temporary, capacity, "%s-%u.tmp", path, attempt)) {
			goto done;
		}
		if (!attempt) {
			FS_CreatePath(temporary);
		}
		file = Sys_FOpenExclusive(temporary);
		if (file || errno != EEXIST) {
			break;
		}
	}
	if (file) {
		ok = fwrite(&header, sizeof(header), 1, file) == 1;
		if (ok && direct)
			ok = fwrite(targets, sizeof(*targets), target_count, file) == target_count &&
			     fwrite(edges, sizeof(*edges), edge_count, file) == edge_count;
		if (fclose(file) != 0) {
			ok = false;
		}
		if (!ok) {
			Sys_remove(temporary);
		}
	}
done:
	free(targets);
	free(edges);
	return ok;
}
