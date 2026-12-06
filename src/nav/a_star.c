/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2018-2026 Eduard Permyakov 
 *
 *  Permafrost Engine is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  Permafrost Engine is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 * 
 *  Linking this software statically or dynamically with other modules is making 
 *  a combined work based on this software. Thus, the terms and conditions of 
 *  the GNU General Public License cover the whole combination. 
 *  
 *  As a special exception, the copyright holders of Permafrost Engine give 
 *  you permission to link Permafrost Engine with independent modules to produce 
 *  an executable, regardless of the license terms of these independent 
 *  modules, and to copy and distribute the resulting executable under 
 *  terms of your choice, provided that you also meet, for each linked 
 *  independent module, the terms and conditions of the license of that 
 *  module. An independent module is a module which is not derived from 
 *  or based on Permafrost Engine. If you modify Permafrost Engine, you may 
 *  extend this exception to your version of Permafrost Engine, but you are not 
 *  obliged to do so. If you do not wish to do so, delete this exception 
 *  statement from your version.
 *
 */

#define MEM_FILE_SYS MEM_SYS_NAV
#define MEM_FILE_SUB MEM_SUB_NAV_A_STAR

#include "a_star.h"
#include "nav_private.h"
#include "../perf/public/perf.h"
#include "../lib/public/pqueue.h"
#include "../lib/public/khash.h"
#include "fieldcache.h"

#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <float.h>
#include <limits.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_NAV, MEM_SUB_NAV_A_STAR)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_NAV, MEM_SUB_NAV_A_STAR)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_NAV, MEM_SUB_NAV_A_STAR)


PQUEUE_TYPE(coord, struct coord)
PQUEUE_IMPL(static, coord, struct coord)

PQUEUE_TYPE(portal, struct portal_hop)
PQUEUE_IMPL(static, portal, struct portal_hop)

KHASH_MAP_INIT_INT64(key_coord, struct coord)
KHASH_MAP_INIT_INT64(key_portal, struct portal_hop)
KHASH_MAP_INIT_INT64(key_float, float)

#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define ARR_SIZE(a)         (sizeof(a)/sizeof(a[0]))
#define MAX_PORTAL_NEIGHBS  (256)

#define kh_put_val(name, table, key, val)               \
    do{                                                 \
        int ret;                                        \
        khiter_t k = kh_put(name, table, key, &ret);    \
        assert(ret != -1);                              \
        kh_value(table, k) = val;                       \
    }while(0)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

/* The last portal graph path search, when it found no path: having searched
 * all the graph its start tile reaches, it left a cost for every node reached.
 */
static struct exhausted_search{
    bool                       valid;
    const struct nav_private  *priv;
    enum nav_layer             layer;
    struct tile_desc           start_tile;
    khash_t(key_float)        *costs;
}s_exhausted;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static uint64_t coord_to_key(struct coord c)
{
    return (((uint64_t)c.r) << 32) | (((uint64_t)c.c) & ~((uint32_t)0));
}

static uint64_t phop_to_key(const struct portal_hop *ph)
{
    return (((uint64_t)ph->liid                   & 0xffff) << 48)
         | (((uint64_t)ph->portal->chunk.r        & 0xff  ) << 40)
         | (((uint64_t)ph->portal->chunk.c        & 0xff  ) << 32)
         | (((uint64_t)ph->portal->endpoints[0].r & 0xff  ) << 24)
         | (((uint64_t)ph->portal->endpoints[0].c & 0xff  ) << 16)
         | (((uint64_t)ph->portal->endpoints[1].r & 0xff  ) <<  8)
         | (((uint64_t)ph->portal->endpoints[1].c & 0xff  ) <<  0);
}

static int neighbours_grid(const uint8_t cost_field[FIELD_RES_R][FIELD_RES_C], 
                           const uint8_t road[FIELD_RES_R][FIELD_RES_C], struct coord coord, 
                           struct coord *out_neighbours, float *out_costs)
{
    int ret = 0;

    for(int r = -1; r <= 1; r++) {
    for(int c = -1; c <= 1; c++) {

        int abs_r = coord.r + r;
        int abs_c = coord.c + c;

        if(abs_r < 0 || abs_r >= FIELD_RES_R)
            continue;
        if(abs_c < 0 || abs_c >= FIELD_RES_C)
            continue;
        if(r == 0 && c == 0)
            continue;
        if(cost_field[abs_r][abs_c] == COST_IMPASSABLE)
            continue;

        bool diag = (r == c) || (r == -c);
        if(diag && cost_field[abs_r][coord.c] == COST_IMPASSABLE 
                && cost_field[coord.r][abs_c] == COST_IMPASSABLE)
            continue;
        float cost_mult = diag ? sqrt(2) : 1.0f;

        out_neighbours[ret] = (struct coord){abs_r, abs_c};
        out_costs[ret] = n_cell_cost(cost_field, road, abs_r, abs_c) * cost_mult;
        ret++;
    }}
    assert(ret < 9);
    return ret;
}

static bool portal_reachable_from_island(const struct nav_chunk *chunk, 
                                         const struct portal *port, uint16_t liid)
{
    for(int r = port->endpoints[0].r; r <= port->endpoints[1].r; r++) {
    for(int c = port->endpoints[0].c; c <= port->endpoints[1].c; c++) {

        uint16_t curr_liid = chunk->local_islands[r][c];
        if(curr_liid == liid)
            return true;
    }}
    return false;
}

static size_t portal_connected_liids(const struct nav_private *priv, enum nav_layer layer,
                                     const struct portal *port, uint16_t liid, uint16_t *out, size_t maxout)
{
    assert(maxout > 0);
    size_t ret = 0;

    const struct portal *conn = n_portal(priv, layer, port->connected);
    const struct nav_chunk *pchunk = &priv->chunks[layer][port->chunk.r * priv->width + port->chunk.c];
    const struct nav_chunk *cchunk = &priv->chunks[layer][conn->chunk.r * priv->width + conn->chunk.c];

    /* Paired portals are created in lockstep over the same span of the shared
     * chunk edge, so the tile directly beside a portal tile in the adjacent
     * chunk is the connected portal's tile at the same offset along the run.
     */
    int pdr = (port->endpoints[1].r > port->endpoints[0].r) ? 1 : 0;
    int pdc = (port->endpoints[1].c > port->endpoints[0].c) ? 1 : 0;
    int cdr = (conn->endpoints[1].r > conn->endpoints[0].r) ? 1 : 0;
    int cdc = (conn->endpoints[1].c > conn->endpoints[0].c) ? 1 : 0;
    int len = (port->endpoints[1].r - port->endpoints[0].r)
            + (port->endpoints[1].c - port->endpoints[0].c) + 1;

    for(int i = 0; i < len; i++) {

        if(ret == maxout)
            return ret;

        int r1 = port->endpoints[0].r + i * pdr;
        int c1 = port->endpoints[0].c + i * pdc;
        if(pchunk->local_islands[r1][c1] != liid)
            continue;

        int r2 = conn->endpoints[0].r + i * cdr;
        int c2 = conn->endpoints[0].c + i * cdc;
        uint16_t neighb_liid = cchunk->local_islands[r2][c2];
        if(neighb_liid == ISLAND_NONE)
            continue;

        bool contains = false;
        for(int j = 0; j < ret; j++) {
            if(out[j] == neighb_liid) {
                contains = true;
                break;
            }
        }
        if(!contains) {
            out[ret++] = neighb_liid;
        }
    }
    return ret;
}

static void skipped_add(vec_coord_t *skipped, struct coord chunk)
{
    for(int i = 0; i < vec_size(skipped); i++) {
        if(vec_AT(skipped, i).r == chunk.r && vec_AT(skipped, i).c == chunk.c)
            return;
    }
    vec_coord_push(skipped, chunk);
}

/* The 'liid' is the local island ID on the chunk that 'portal' is on 
 * from which we reached the portal. It is used for discriminating 
 * some portals which may not be reachable from that specific local island
 * and for computing the local IID of the 'next hop' portal. The 
 * local IID of the island on which we reach the neighbour portal will
 * be written to the corresponding index in the 'out_enter_liids' array.
 */
static int neighbours_portal_graph(const struct nav_private *priv, enum nav_layer layer,
                                   const struct portal *portal, uint16_t liid, bool roads,
                                   const struct portal **out_neighbours, float *out_costs, 
                                   uint16_t *out_enter_liids, size_t maxout,
                                   vec_coord_t *out_skipped)
{
    int ret = 0;
    const struct nav_chunk *chunk = 
        &priv->chunks[layer][portal->chunk.r * priv->width + portal->chunk.c];

    for(int i = 0; i < portal->num_neighbours; i++) {

        if(ret == maxout)
            return ret;

        const struct edge *edge = &portal->edges[i];
        if(edge->es == EDGE_STATE_BLOCKED) {
            if(out_skipped)
                skipped_add(out_skipped, portal->chunk);
            continue;
        }

        /* If the portal is not reachable from our source local island, then 
         * we can't use it 
         */
        if(!portal_reachable_from_island(chunk, n_portal(priv, layer, edge->neighbour), liid))
            continue;

        out_neighbours[ret] = n_portal(priv, layer, edge->neighbour);
        out_costs[ret] = roads ? edge->cost : edge->cost_plain;
        out_enter_liids[ret] = liid;
        ret++;
    }

    uint16_t conn_liids[MAX_PORTAL_NEIGHBS];
    size_t nconn = portal_connected_liids(priv, layer, portal, liid, conn_liids, ARR_SIZE(conn_liids));

    for(int i = 0; i < nconn; i++) {

        if(ret == maxout)
            return ret;

        out_neighbours[ret] = n_portal(priv, layer, portal->connected);
        out_costs[ret] = 1;
        out_enter_liids[ret] = conn_liids[i];
        ret++;
    }

    return ret;
}

static bool portal_path_found(const struct nav_private *priv, enum nav_layer layer,
                              khash_t(key_portal) *came_from, khash_t(key_float) *running_cost,
                              const struct portal *finish, uint16_t end_liid,
                              struct portal_hop *out_first)
{
    khiter_t k;
    const struct nav_chunk *chunk =
        &priv->chunks[layer][finish->chunk.r * priv->width + finish->chunk.c];

    struct portal_hop hop = (struct portal_hop){finish, end_liid};
    if((k = kh_get(key_portal, came_from, phop_to_key(&hop))) != kh_end(came_from)) {
        *out_first = hop;
        return true;
    }
    /* Frontier seeds are reached but have no came_from entry; a path whose
     * only node is a seed (the target portal is directly reachable from the
     * source tile) is still a found path. The backward walk terminates on the
     * came_from miss, yielding the single-hop path. */
    if((k = kh_get(key_float, running_cost, phop_to_key(&hop))) != kh_end(running_cost)) {
        *out_first = hop;
        return true;
    }
    return false;
}

static float heuristic(struct coord a, struct coord b, float D)
{
    /* Octile Distance:
     * Compute the number of steps you can take if you can't take
     * a diagonal, then subtract the steps you save by using the 
     * diagonal. Uses cost 'D' for orthogonal traversal of one tile.*/
    const float D2 = sqrt(2) * D;

    int dx = abs(a.r - b.r);
    int dy = abs(a.c - b.c);

    return D * (dx + dy) + (D2 - 2 * D) * MIN(dx, dy);
}

/* Add a constant pentalty to every portal node on top of the existing 
 * cost of the edge between two portals. This will prioritize paths
 * with the fewest number of hops over paths with the shortest distance,
 * unless the pentalty for doing this is significant. If this is increased 
 * such that the edge cost is insignificant in comparison, the pathfinding 
 * will essentially find the path with the fewest number of hops.
 * Since our costs are distances are between portal centers and thus not 
 * precise, this typically gives better behaviour overall.  */
static float portal_node_penalty(void)
{
    return sqrt(pow(FIELD_RES_R, 2.0f) + pow(FIELD_RES_C, 2.0f));
}

static bool hops_share_island(const struct portal_hop *a, const struct portal_hop *b)
{
    return a->portal->chunk.r == b->portal->chunk.r
        && a->portal->chunk.c == b->portal->chunk.c
        && a->liid == b->liid;
}

/* A path is walked with one flow field per chunk island, so one that leaves
 * an island and comes back to it (round an obstacle through the chunk next
 * door, cheap where roads make crossings cheap) cannot be followed: the
 * island's field would have to lead out and back in at once, and merged it
 * sends units back and forth across the border. Each such loop is cut out,
 * crossing the island in one go instead.
 */
static void path_drop_revisits(vec_portal_t *path)
{
    for(int i = 0; i < vec_size(path); i++) {

        int last = i;
        for(int j = vec_size(path) - 1; j > i + 1; j--) {
            if(hops_share_island(&vec_AT(path, i), &vec_AT(path, j))) {
                last = j;
                break;
            }
        }
        int ncut = last - i - 1;
        if(ncut <= 0)
            continue;
        for(int j = last; j < vec_size(path); j++) {
            vec_AT(path, j - ncut) = vec_AT(path, j);
        }
        path->size -= ncut;
    }
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool AStar_GridPath(struct fieldcache_ctx *cache,
                    struct coord start, struct coord finish, struct coord chunk,
                    const uint8_t cost_field[FIELD_RES_R][FIELD_RES_C], 
                    const uint8_t road[FIELD_RES_R][FIELD_RES_C],
                    enum nav_layer layer, vec_coord_t *out_path, float *out_cost)
{
    PERF_ENTER();
    /* The cheapest cell bounds the estimate, so that it stays admissible */
    const float D = road ? ROAD_COST_FACTOR : 1.0f;

    struct grid_path_desc gp = {0};
    vec_coord_init(&gp.path);
    vec_coord_resize(&gp.path, 512);

    if(cache && N_FC_GetGridPath(cache, start, finish, chunk, layer, &gp)) {

        if(!gp.exists)
            PERF_RETURN(false);

        *out_cost = gp.cost;
        vec_coord_copy(out_path, &gp.path);
        PERF_RETURN(true);
    }

    pq_coord_t          frontier;
    khash_t(key_coord) *came_from;
    khash_t(key_float) *running_cost;
    
    pq_coord_init(&frontier);
    if(NULL == (came_from = kh_init(key_coord)))
        goto fail_came_from;
    if(NULL == (running_cost = kh_init(key_float)))
        goto fail_running_cost;

    kh_resize(key_coord, came_from, 1024);
    kh_resize(key_float, running_cost, 1024);

    kh_put_val(key_float, running_cost, coord_to_key(start), 0.0f);
    pq_coord_push(&frontier, 0.0f, start);

    while(pq_size(&frontier) > 0) {

        struct coord curr;
        pq_coord_pop(&frontier, &curr);

        if(0 == memcmp(&curr, &finish, sizeof(struct coord)))
            break;

        struct coord neighbours[8];
        float neighbour_costs[8];
        int num_neighbours = neighbours_grid(cost_field, road, curr, neighbours, neighbour_costs);

        for(int i = 0; i < num_neighbours; i++) {

            struct coord *next = &neighbours[i];
            khiter_t k = kh_get(key_float, running_cost, coord_to_key(curr));
            assert(k != kh_end(running_cost));
            float new_cost = kh_value(running_cost, k) + neighbour_costs[i];

            if((k = kh_get(key_float, running_cost, coord_to_key(*next))) == kh_end(running_cost)
            || new_cost < kh_value(running_cost, k)) {

                kh_put_val(key_float, running_cost, coord_to_key(*next), new_cost);
                float priority = new_cost + heuristic(finish, *next, D);
                pq_coord_push(&frontier, priority, *next);
                kh_put_val(key_coord, came_from, coord_to_key(*next), curr);
            }
        }
    }
    
    if(kh_get(key_coord, came_from, coord_to_key(finish)) == kh_end(came_from))
        goto fail_find_path;

    vec_coord_reset(out_path);

    /* We have our path at this point. Walk backwards along the path to build a 
     * vector of the nodes along the path. */
    struct coord curr = finish;
    while(0 != memcmp(&curr, &start, sizeof(struct coord))) {

        vec_coord_push(out_path, curr);
        khiter_t k = kh_get(key_coord, came_from, coord_to_key(curr));
        assert(k != kh_end(came_from));
        curr = kh_value(came_from, k);
    }
    vec_coord_push(out_path, start);

    /* Reverse the path vector */
    for(int i = 0, j = vec_size(out_path) - 1; i < j; i++, j--) {
        struct coord tmp = vec_AT(out_path, i);
        vec_AT(out_path, i) = vec_AT(out_path, j);
        vec_AT(out_path, j) = tmp;
    }

    khiter_t k = kh_get(key_float, running_cost, coord_to_key(finish));
    assert(k != kh_end(running_cost));
    *out_cost = kh_value(running_cost, k);

    pq_coord_destroy(&frontier);
    kh_destroy(key_float, running_cost);
    kh_destroy(key_coord, came_from);

    /* Cache the result */
    gp.exists = true;
    vec_coord_copy(&gp.path, out_path);
    gp.cost = *out_cost;
    if(cache) {
        N_FC_PutGridPath(cache, start, finish, chunk, layer, &gp);
    }
    PERF_RETURN(true);

fail_find_path:
    gp.exists = false;
    if(cache) {
        N_FC_PutGridPath(cache, start, finish, chunk, layer, &gp);
    }

    pq_coord_destroy(&frontier);
    kh_destroy(key_float, running_cost);
fail_running_cost:
    kh_destroy(key_coord, came_from);
fail_came_from:
    PERF_RETURN(false);
}

/* Admissible octile estimate from a portal's midpoint to the goal tile, in
 * tile units (the minimum per-tile travel cost is 1).
 */
static float tile_octile_estimate(struct tile_desc tile, struct tile_desc end)
{
    int tr = tile.chunk_r * FIELD_RES_R + tile.tile_r;
    int tc = tile.chunk_c * FIELD_RES_C + tile.tile_c;
    int er = end.chunk_r * FIELD_RES_R + end.tile_r;
    int ec = end.chunk_c * FIELD_RES_C + end.tile_c;
    int dr = abs(tr - er), dc = abs(tc - ec);
    int dmin = (dr < dc) ? dr : dc;
    int dmax = (dr > dc) ? dr : dc;
    return (dmax - dmin) + dmin * 1.41421356f;
}

static float portal_octile_estimate(const struct portal *port, struct tile_desc end)
{
    int pr = port->chunk.r * FIELD_RES_R
           + (port->endpoints[0].r + port->endpoints[1].r) / 2;
    int pc = port->chunk.c * FIELD_RES_C
           + (port->endpoints[0].c + port->endpoints[1].c) / 2;
    int er = end.chunk_r * FIELD_RES_R + end.tile_r;
    int ec = end.chunk_c * FIELD_RES_C + end.tile_c;
    int dr = abs(pr - er), dc = abs(pc - ec);
    int dmin = (dr < dc) ? dr : dc;
    int dmax = (dr > dc) ? dr : dc;
    return (dmax - dmin) + dmin * 1.41421356f;
}

/* The cost from the start tile to the chunk's i-th portal: its travel cost when
 * the tile reaches the portal, else the octile estimate when the portal lies on
 * the start's closest pathable local island, as a tile blocked on this layer
 * has no travel costs of its own.
 */
static bool start_portal_cost(const struct nav_chunk *bchunk, int i, struct tile_desc start_tile,
                              uint16_t start_liid, bool roads, float *out_cost)
{
    const struct portal *port = &bchunk->portals[i];
    struct coord tile_coord = (struct coord){start_tile.tile_r, start_tile.tile_c};

    if(N_PortalReachableFromTile(port, tile_coord, bchunk)) {
        float cost = portal_cost_unpack(bchunk->portal_travel_costs[i][tile_coord.r][tile_coord.c]);
        if(cost != FLT_MAX) {
            /* The travel costs of a chunk with roads are along them */
            *out_cost = (roads || !bchunk->nroad) ? cost : portal_octile_estimate(port, start_tile);
            return true;
        }
    }
    if(!N_PortalReachableFromIsland(port, start_liid, bchunk))
        return false;
    *out_cost = portal_octile_estimate(port, start_tile);
    return true;
}

bool AStar_PortalGraphPath(struct tile_desc start_tile, struct tile_desc end_tile, 
                           const struct portal *finish, const struct nav_private *priv, 
                           enum nav_layer layer, bool roads, vec_portal_t *out_path, 
                           float *out_cost, vec_coord_t *out_skipped)
{
    PERF_ENTER();

    /* Only ever called from the serial navigation-fiber path-request flow, so
     * the tables can persist across calls instead of being rebuilt.
     */
    static khash_t(key_portal) *came_from;
    static khash_t(key_float)  *running_cost;
    
    pq_portal_t frontier;
    pq_portal_init(&frontier);
    s_exhausted.valid = false;
    if(!came_from) {
        if(NULL == (came_from = kh_init(key_portal)))
            goto fail_came_from;
        kh_resize(key_portal, came_from, 512);
    }
    if(!running_cost) {
        if(NULL == (running_cost = kh_init(key_float)))
            goto fail_came_from;
        kh_resize(key_float, running_cost, 512);
    }
    kh_clear(key_portal, came_from);
    kh_clear(key_float, running_cost);

    const struct nav_chunk *bchunk = &priv->chunks[layer][start_tile.chunk_r * priv->width + start_tile.chunk_c];
    uint16_t start_liid = N_ClosestPathableLocalIsland(priv, bchunk, start_tile);
    if(start_liid == ISLAND_NONE)
        goto fail_find_path;
    const float min_cell_cost = roads ? N_MinCellCost() : 1.0f;

    const struct nav_chunk *echunk = &priv->chunks[layer][end_tile.chunk_r * priv->width + end_tile.chunk_c];
    uint16_t end_liid = N_ClosestPathableLocalIsland(priv, echunk, end_tile);
    if(end_liid == ISLAND_NONE)
        goto fail_find_path;

    /* Initialize the frontier with the portals of the source chunk reachable
     * from the source tile or its closest pathable local island.
     */
    for(int i = 0; i < bchunk->num_portals; i++) {

        float cost;
        if(!start_portal_cost(bchunk, i, start_tile, start_liid, roads, &cost))
            continue;
        struct portal_hop hop = (struct portal_hop){&bchunk->portals[i], start_liid};
        kh_put_val(key_float, running_cost, phop_to_key(&hop), cost);
        pq_portal_push(&frontier, cost + min_cell_cost * portal_octile_estimate(&bchunk->portals[i], end_tile), hop);
    }

    while(pq_size(&frontier) > 0) {

        struct portal_hop curr;
        pq_portal_pop(&frontier, &curr);

        if(curr.portal == finish && curr.liid == end_liid)
            break;

        const struct portal *neighbours[MAX_PORTAL_NEIGHBS];
        float neighbour_costs[MAX_PORTAL_NEIGHBS];
        uint16_t neighb_enter_liids[MAX_PORTAL_NEIGHBS];

        int num_neighbours = neighbours_portal_graph(priv, layer, curr.portal, curr.liid, roads,
            neighbours, neighbour_costs, neighb_enter_liids, ARR_SIZE(neighbours), out_skipped);

        for(int i = 0; i < num_neighbours; i++) {

            const struct portal *next = neighbours[i];
            struct portal_hop next_hop = (struct portal_hop){next, neighb_enter_liids[i]};

            khiter_t k = kh_get(key_float, running_cost, phop_to_key(&curr));
            assert(k != kh_end(running_cost));
            float new_cost = kh_value(running_cost, k) + neighbour_costs[i] 
                           + min_cell_cost * portal_node_penalty();

            if((k = kh_get(key_float, running_cost, phop_to_key(&next_hop))) == kh_end(running_cost)
            || new_cost < kh_value(running_cost, k)) {

                kh_put_val(key_float, running_cost, phop_to_key(&next_hop), new_cost);
                float priority = new_cost + min_cell_cost * portal_octile_estimate(next, end_tile);
                pq_portal_push(&frontier, priority, next_hop);
                kh_put_val(key_portal, came_from, phop_to_key(&next_hop), curr);
            }
        }
    }
    
    struct portal_hop last;
    if(!portal_path_found(priv, layer, came_from, running_cost, finish, end_liid, &last)) {

        s_exhausted = (struct exhausted_search){true, priv, layer, start_tile, running_cost};
        goto fail_find_path;
    }

    vec_portal_reset(out_path);

    /* We have our path at this point. Walk backwards along the path to build a 
     * vector of the nodes along the path. */
    struct portal_hop curr = last;
    while(true) {

        vec_portal_push(out_path, curr);
        khiter_t k = kh_get(key_portal, came_from, phop_to_key(&curr));
        if(k == kh_end(came_from))
            break;
        curr = kh_value(came_from, k);
    }

    /* Reverse the path vector */
    for(int i = 0, j = vec_size(out_path) - 1; i < j; i++, j--) {
        struct portal_hop tmp = vec_AT(out_path, i);
        vec_AT(out_path, i) = vec_AT(out_path, j);
        vec_AT(out_path, j) = tmp;
    }
    path_drop_revisits(out_path);

    khiter_t k = kh_get(key_float, running_cost, phop_to_key(&last));
    assert(k != kh_end(running_cost));
    *out_cost = kh_value(running_cost, k);

    pq_portal_destroy(&frontier);

    PERF_RETURN(true);

fail_find_path:
    pq_portal_destroy(&frontier);
fail_came_from:
    PERF_RETURN(false);
}

bool AStar_PortalGraphLastReached(struct tile_desc start_tile, const struct portal_hop *finishes,
                                  size_t nfinish, const struct nav_private *priv, enum nav_layer layer,
                                  bool *out_reached)
{
    if(!s_exhausted.valid || s_exhausted.priv != priv || s_exhausted.layer != layer
    || memcmp(&s_exhausted.start_tile, &start_tile, sizeof(start_tile)))
        return false;

    for(size_t i = 0; i < nfinish; i++) {
        khiter_t k = kh_get(key_float, s_exhausted.costs, phop_to_key(&finishes[i]));
        out_reached[i] = (k != kh_end(s_exhausted.costs));
    }
    return true;
}

/* Admissible octile estimate from a portal's midpoint to the nearest tile of a
 * rectangle, in tile units of the whole map.
 */
static float portal_rect_estimate(const struct portal *port, int rmin, int cmin, int rmax, int cmax)
{
    int pr = port->chunk.r * FIELD_RES_R
           + (port->endpoints[0].r + port->endpoints[1].r) / 2;
    int pc = port->chunk.c * FIELD_RES_C
           + (port->endpoints[0].c + port->endpoints[1].c) / 2;
    int dr = (pr < rmin) ? rmin - pr : ((pr > rmax) ? pr - rmax : 0);
    int dc = (pc < cmin) ? cmin - pc : ((pc > cmax) ? pc - cmax : 0);
    int dmin = (dr < dc) ? dr : dc;
    int dmax = (dr > dc) ? dr : dc;
    return (dmax - dmin) + dmin * 1.41421356f;
}

void AStar_PortalGraphCosts(struct tile_desc start_tile, const struct portal_hop *finishes,
                            const struct tile_desc *end_tiles, size_t nfinish,
                            const struct nav_private *priv, enum nav_layer layer, bool roads,
                            float *out_costs)
{
    PERF_ENTER();

    /* Serial navigation-fiber only, like the path search above */
    static khash_t(key_float) *running_cost;
    pq_portal_t frontier;
    pq_portal_init(&frontier);

    for(size_t i = 0; i < nfinish; i++) {
        out_costs[i] = FLT_MAX;
    }
    if(nfinish == 0)
        goto out;

    if(!running_cost) {
        if(NULL == (running_cost = kh_init(key_float)))
            goto out;
        kh_resize(key_float, running_cost, 512);
    }
    kh_clear(key_float, running_cost);

    const struct nav_chunk *bchunk = &priv->chunks[layer][start_tile.chunk_r * priv->width + start_tile.chunk_c];
    uint16_t start_liid = N_ClosestPathableLocalIsland(priv, bchunk, start_tile);
    if(start_liid == ISLAND_NONE)
        goto out;
    const float min_cell_cost = roads ? N_MinCellCost() : 1.0f;

    int rmin = INT_MAX, cmin = INT_MAX, rmax = INT_MIN, cmax = INT_MIN;
    for(size_t i = 0; i < nfinish; i++) {
        int r = end_tiles[i].chunk_r * FIELD_RES_R + end_tiles[i].tile_r;
        int c = end_tiles[i].chunk_c * FIELD_RES_C + end_tiles[i].tile_c;
        rmin = (r < rmin) ? r : rmin;
        cmin = (c < cmin) ? c : cmin;
        rmax = (r > rmax) ? r : rmax;
        cmax = (c > cmax) ? c : cmax;
    }

    for(int i = 0; i < bchunk->num_portals; i++) {

        float cost;
        if(!start_portal_cost(bchunk, i, start_tile, start_liid, roads, &cost))
            continue;
        const struct portal *port = &bchunk->portals[i];
        struct portal_hop hop = (struct portal_hop){port, start_liid};
        kh_put_val(key_float, running_cost, phop_to_key(&hop), cost);
        pq_portal_push(&frontier, cost + min_cell_cost * portal_rect_estimate(port, rmin, cmin, rmax, cmax), hop);
    }

    size_t nleft = nfinish;
    while(nleft > 0 && pq_size(&frontier) > 0) {

        float prio;
        struct portal_hop curr;
        pq_portal_top_prio(&frontier, &prio);
        pq_portal_pop(&frontier, &curr);

        khiter_t k = kh_get(key_float, running_cost, phop_to_key(&curr));
        assert(k != kh_end(running_cost));
        float curr_cost = kh_value(running_cost, k);

        /* An entry pushed before its node's cost fell would only expand it again */
        if(prio > curr_cost + min_cell_cost * portal_rect_estimate(curr.portal, rmin, cmin, rmax, cmax))
            continue;

        for(size_t i = 0; i < nfinish; i++) {
            if(out_costs[i] == FLT_MAX && finishes[i].portal == curr.portal && finishes[i].liid == curr.liid) {
                out_costs[i] = curr_cost;
                nleft--;
            }
        }

        const struct portal *neighbours[MAX_PORTAL_NEIGHBS];
        float neighbour_costs[MAX_PORTAL_NEIGHBS];
        uint16_t neighb_enter_liids[MAX_PORTAL_NEIGHBS];

        int num_neighbours = neighbours_portal_graph(priv, layer, curr.portal, curr.liid, roads,
            neighbours, neighbour_costs, neighb_enter_liids, ARR_SIZE(neighbours), NULL);

        for(int i = 0; i < num_neighbours; i++) {

            const struct portal *next = neighbours[i];
            struct portal_hop next_hop = (struct portal_hop){next, neighb_enter_liids[i]};
            float new_cost = curr_cost + neighbour_costs[i] + min_cell_cost * portal_node_penalty();

            if((k = kh_get(key_float, running_cost, phop_to_key(&next_hop))) == kh_end(running_cost)
            || new_cost < kh_value(running_cost, k)) {

                kh_put_val(key_float, running_cost, phop_to_key(&next_hop), new_cost);
                float priority = new_cost + min_cell_cost * portal_rect_estimate(next, rmin, cmin, rmax, cmax);
                pq_portal_push(&frontier, priority, next_hop);
            }
        }
    }

out:
    pq_portal_destroy(&frontier);
    PERF_RETURN_VOID();
}

bool AStar_NearestReachablePortal(struct tile_desc start_tile, struct tile_desc goal_tile,
                                  const struct nav_private *priv, enum nav_layer layer,
                                  const struct portal **out_portal, struct tile_desc *out_tile)
{
    PERF_ENTER();
    /* Serial navigation-fiber only, like the path search above */
    static khash_t(key_float) *best_cost;
    pq_portal_t frontier;
    pq_portal_init(&frontier);

    if(!best_cost) {
        if(NULL == (best_cost = kh_init(key_float)))
            goto fail;
        kh_resize(key_float, best_cost, 512);
    }
    kh_clear(key_float, best_cost);

    const struct nav_chunk *bchunk = &priv->chunks[layer][start_tile.chunk_r * priv->width + start_tile.chunk_c];
    uint16_t start_liid = N_ClosestPathableLocalIsland(priv, bchunk, start_tile);
    if(start_liid == ISLAND_NONE)
        goto fail;

    for(int i = 0; i < bchunk->num_portals; i++) {

        float cost;
        if(!start_portal_cost(bchunk, i, start_tile, start_liid, true, &cost))
            continue;
        struct portal_hop hop = (struct portal_hop){&bchunk->portals[i], start_liid};
        kh_put_val(key_float, best_cost, phop_to_key(&hop), cost);
        pq_portal_push(&frontier, cost, hop);
    }

    /* Only a portal nearer the goal than the unit already stands is worth the trip */
    float best_est = tile_octile_estimate(start_tile, goal_tile);
    struct portal_hop best = {0};

    while(pq_size(&frontier) > 0) {

        struct portal_hop curr;
        pq_portal_pop(&frontier, &curr);

        float est = portal_octile_estimate(curr.portal, goal_tile);
        if(est < best_est) {
            best_est = est;
            best = curr;
        }

        khiter_t k = kh_get(key_float, best_cost, phop_to_key(&curr));
        assert(k != kh_end(best_cost));
        float curr_cost = kh_value(best_cost, k);

        const struct portal *neighbours[MAX_PORTAL_NEIGHBS];
        float neighbour_costs[MAX_PORTAL_NEIGHBS];
        uint16_t neighb_enter_liids[MAX_PORTAL_NEIGHBS];
        int num_neighbours = neighbours_portal_graph(priv, layer, curr.portal, curr.liid, true,
            neighbours, neighbour_costs, neighb_enter_liids, ARR_SIZE(neighbours), NULL);

        for(int i = 0; i < num_neighbours; i++) {

            struct portal_hop next_hop = (struct portal_hop){neighbours[i], neighb_enter_liids[i]};
            float new_cost = curr_cost + neighbour_costs[i] + portal_node_penalty();
            khiter_t n = kh_get(key_float, best_cost, phop_to_key(&next_hop));
            if(n != kh_end(best_cost) && kh_value(best_cost, n) <= new_cost)
                continue;
            kh_put_val(key_float, best_cost, phop_to_key(&next_hop), new_cost);
            pq_portal_push(&frontier, new_cost, next_hop);
        }
    }
    pq_portal_destroy(&frontier);

    if(!best.portal)
        PERF_RETURN(false);

    /* A tile of the portal on the side it was entered from */
    const struct portal *port = best.portal;
    const struct nav_chunk *pchunk = &priv->chunks[layer][port->chunk.r * priv->width + port->chunk.c];
    struct tile_desc tile = (struct tile_desc){
        port->chunk.r, port->chunk.c,
        (port->endpoints[0].r + port->endpoints[1].r) / 2,
        (port->endpoints[0].c + port->endpoints[1].c) / 2
    };
    for(int r = port->endpoints[0].r; r <= port->endpoints[1].r; r++) {
    for(int c = port->endpoints[0].c; c <= port->endpoints[1].c; c++) {
        if(pchunk->local_islands[r][c] == best.liid) {
            tile.tile_r = r;
            tile.tile_c = c;
            r = port->endpoints[1].r + 1;
            break;
        }
    }}

    *out_portal = port;
    *out_tile = tile;
    PERF_RETURN(true);

fail:
    pq_portal_destroy(&frontier);
    PERF_RETURN(false);
}
