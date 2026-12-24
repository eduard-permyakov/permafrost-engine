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
#define MEM_FILE_SUB MEM_SUB_NAV_FIELD

#include "field.h"
#include "nav_private.h"
#include "../entity.h"
#include "../sched/public/sched.h"
#include "../perf/public/perf.h"
#include "../main.h"
#include "../map/public/tile.h"
#include "../game/public/game.h"
#include "../lib/public/pqueue.h"
#include "../perf/public/mem.h"

#include <string.h>
#include <assert.h>
#include <emmintrin.h>
#include <math.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_NAV, MEM_SUB_NAV_FIELD)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_NAV, MEM_SUB_NAV_FIELD)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_NAV, MEM_SUB_NAV_FIELD)


#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define MAX(a, b)           ((a) > (b) ? (a) : (b))
#define CLAMP(a, min, max)  (MIN(MAX((a), (min)), (max)))
#define ARR_SIZE(a)         (sizeof(a)/sizeof(a[0]))
#define MAX_ENTS_PER_CHUNK  (4096)
#define SOFT_BLOCK_COST_FACTOR (6.0f)
#define SEARCH_BUFFER       (16.0f)
#define IDX(r, width, c)    ((r) * (width) + (c))

PQUEUE_TYPE(coord, struct coord)
PQUEUE_IMPL(static, coord, struct coord)

/* In cells: how far from the destination its chunk's line of sight reaches 
 * when the chunk has roads */
#define LOS_ROAD_RADIUS (4)

PQUEUE_TYPE(td, struct tile_desc)
PQUEUE_IMPL(static, td, struct tile_desc)

KHASH_MAP_INIT_INT(aabb, struct aabb)
KHASH_MAP_INIT_INT(footprint, struct cluster_footprint)

struct box_xz{
    float x_min, x_max;
    float z_min, z_max;
};

struct region{
    /* Top-left coordinate */
    struct tile_desc base;
    size_t r, c;
};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static int manhattan_dist(struct coord a, struct coord b)
{
    int dr = abs(a.r - b.r);
    int dc = abs(a.c - b.c);
    return dr + dc;
}

static int field_compare_tiles(void *a, void *b)
{
    struct coord *ac = a;
    struct coord *bc = b;
    return !((bc->r == ac->r) && (bc->c == ac->c));
}

static int field_compare_tds(void *a, void *b)
{
    struct tile_desc *ac = a;
    struct tile_desc *bc = b;
    return !((bc->chunk_r == ac->chunk_r) 
          && (bc->chunk_c == ac->chunk_c)
          && (bc->tile_r  == ac->tile_r)
          && (bc->tile_c  == ac->tile_c));
}

static bool field_tile_passable(const struct nav_chunk *chunk, struct coord tile)
{
    if(chunk->cost_base[tile.r][tile.c] == COST_IMPASSABLE)
        return false;
    if(chunk->blockers[tile.r][tile.c] > 0)
        return false;
    if(N_TileInSlit(chunk, tile.r, tile.c))
        return false;
    return true;
}

static bool tile_outside_region(struct map_resolution res, struct region region, 
                                struct tile_desc td)
{
    int dr, dc;
    M_Tile_Distance(res, &region.base, &td, &dr, &dc);
    if(dr < 0 || dr >= region.r)
        return true;
    if(dc < 0 || dc >= region.c)
        return true;
    return false;
}

static bool ents_diplomacy_state(int fac_a, int fac_b,
                                 enum diplomacy_state *out,
                                 struct nav_unit_query_ctx *ctx)
{
    if(ctx) {
        assert(ARR_SIZE(*ctx->diptable) == MAX_FACTIONS);
        return G_GetDiplomacyStateFrom(
            (enum diplomacy_state (*)[MAX_FACTIONS])ctx->diptable, fac_a, fac_b, out);
    }else{
        return G_GetDiplomacyState(fac_a, fac_b, out);
    }
}

static uint16_t enemy_faction_from(int faction_id, struct nav_unit_query_ctx *ctx)
{
    uint16_t ret = 0;
    for(int i = 0; i < MAX_FACTIONS; i++) {

        enum diplomacy_state ds;
        if(!ents_diplomacy_state(i, faction_id, &ds, ctx))
            continue;
        if(ds != DIPLOMACY_STATE_WAR)
            continue;
        ret |= (0x1 << i);
    }
    return ret;
}

static uint16_t enemies_for_faction(int faction_id, struct nav_unit_query_ctx *ctx)
{
    uint16_t ret = 0;
    if(faction_id != FACTION_ID_NONE) {
        if(ctx) {
            ret = enemy_faction_from(faction_id, ctx);
        }else{
            ret = G_GetEnemyFactions(faction_id);
        }
    }
    return ret;
}

static bool field_tile_passable_no_enemies(
    const struct nav_chunk *chunk, 
    struct coord            tile, 
    uint16_t                enemies)
{
    if(chunk->cost_base[tile.r][tile.c] == COST_IMPASSABLE)
        return false;
    if(N_TileInSlit(chunk, tile.r, tile.c))
        return false;
    if(chunk->blockers[tile.r][tile.c] == 0)
        return true;

    for(int i = 0; i < MAX_FACTIONS; i++) {
        if(chunk->factions[i][tile.r][tile.c] && !(enemies & (0x1 << i)))
            return false;
    }
    return true;
}

/* The factions whose set aside ground a field keeps off: that of all of them for
 * a field made for no faction, else that of the factions not at war with its own */
static uint16_t field_soft_mask(int faction_id, uint16_t enemies)
{
    if(faction_id == FACTION_ID_NONE)
        return 0xffff;
    return ~enemies;
}

/* A field whose goal lies on set aside ground leads onto it */
static uint16_t field_soft_mask_for_goal(const struct nav_chunk *goal_chunk, struct coord goal,
                                         uint16_t soft_mask)
{
    if(goal_chunk->soft_blocks[goal.r][goal.c] & soft_mask)
        return 0;
    return soft_mask;
}

static int field_neighbours_grid(
    const struct nav_chunk    *chunk,
    struct coord               coord,
    bool                       only_passable,
    bool                       roads,
    int                        faction_id,
    uint16_t                   enemies,
    uint16_t                   soft_mask,
    struct coord              *out_neighbours,
    float                     *out_costs)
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
        if((r == c) || (r == -c)) /* diag */
            continue;

        if(only_passable) {
            bool passable;
            if(faction_id == FACTION_ID_NONE) {
                passable = field_tile_passable(chunk, (struct coord){abs_r, abs_c});
            }else{
                passable = field_tile_passable_no_enemies(chunk, (struct coord){abs_r, abs_c}, enemies);
            }
            if(!passable)
                continue;
        }

        out_neighbours[ret] = (struct coord){abs_r, abs_c};
        out_costs[ret] = n_cell_cost(chunk->cost_base, roads ? chunk->road : NULL, abs_r, abs_c);
        /* Set aside ground is to be kept off, not walled off: a way round is taken
         * where there is one near, and it is crossed where the only way in is over it */
        if(only_passable && (chunk->soft_blocks[abs_r][abs_c] & soft_mask))
            out_costs[ret] *= SOFT_BLOCK_COST_FACTOR;

        ret++;
    }}
    assert(ret < 9);
    return ret;
}

static int field_neighbours_grid_global(
    const struct nav_private *priv, 
    enum nav_layer            layer,
    struct tile_desc          coord, 
    bool                      only_passable, 
    uint16_t                  enemies,
    struct tile_desc         *out_neighbours, 
    float                    *out_costs)
{
    int ret = 0;

    struct map_resolution res;
    N_GetResolution(priv, &res);

    for(int r = -1; r <= 1; r++) {
    for(int c = -1; c <= 1; c++) {

        if(r == 0 && c == 0)
            continue;
        if((r == c) || (r == -c)) /* diag */
            continue;

        struct tile_desc curr = coord;
        if(!M_Tile_RelativeDesc(res, &curr, c, r))
            continue;

        struct nav_chunk *chunk 
            = &priv->chunks[layer][IDX(curr.chunk_r, priv->width, curr.chunk_c)];
        if(only_passable) {

            bool passable;
            struct coord tile = (struct coord){curr.tile_r, curr.tile_c};

            if(enemies == 0) {
                passable = field_tile_passable(chunk, tile);
            }else{
                passable = field_tile_passable_no_enemies(chunk, tile, enemies);
            }
            if(!passable)
                continue;
        }

        out_neighbours[ret] = curr;
        /* Region fields guide groups too, which keep off the roads */
        out_costs[ret] = n_cell_cost(chunk->cost_base, NULL, curr.tile_r, curr.tile_c);

        ret++;
    }}
    assert(ret < 9);
    return ret;
}

static int field_neighbours_grid_los(
    const struct nav_chunk    *chunk,
    const struct LOS_field    *los,
    int                        faction_id,
    struct coord            coord,
    uint16_t                   enemies,
    uint16_t                   soft_mask,
    struct coord              *out_neighbours,
    uint8_t                   *out_costs)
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
        if((r == c) || (r == -c)) /* diag */
            continue;
        if(los->field[abs_r][abs_c].wavefront_blocked)
            continue;

        out_neighbours[ret] = (struct coord){abs_r, abs_c};
        out_costs[ret] = chunk->cost_base[abs_r][abs_c];

        bool passable;
        if(faction_id == FACTION_ID_NONE) {
            passable = field_tile_passable(chunk, (struct coord){abs_r, abs_c});
        }else{
            passable = field_tile_passable_no_enemies(chunk, (struct coord){abs_r, abs_c}, enemies);
        }

        if(!passable || (chunk->soft_blocks[abs_r][abs_c] & soft_mask)) {
            out_costs[ret] = COST_IMPASSABLE;
        }
        ret++;
    }}
    assert(ret < 9);
    return ret;
}

static enum flow_dir field_flow_dir(
    const int    rdim,
    const int    cdim,
    const float  integration_field[], 
    struct coord coord)
{
    float min_cost = INFINITY;
    const int r = coord.r;
    const int c = coord.c;

    if(r > 0)
        min_cost = MIN(min_cost, integration_field[(r-1) * rdim + c]);

    if(r < (rdim-1))
        min_cost = MIN(min_cost, integration_field[(r+1) * rdim + c]);

    if(c > 0)
        min_cost = MIN(min_cost, integration_field[r * rdim + (c-1)]);

    if(c < (cdim-1))
        min_cost = MIN(min_cost, integration_field[r * rdim + (c + 1)]);

    /* Diagonal directions are allowed only when _both_ the side 
     * tiles sharing an edge with the corner tile are passable. 
     * This is so that the flow vector never causes an entity 
     * to move from a passable region to an impassable one. */

    if(r > 0 && c > 0
    && integration_field[(r-1) * rdim + c] < INFINITY
    && integration_field[r * rdim + (c-1)] < INFINITY)
        min_cost = MIN(min_cost, integration_field[(r-1) * rdim + (c-1)]);

    if(r > 0 && c < (cdim-1)
    && integration_field[(r-1) * rdim + c] < INFINITY
    && integration_field[r * rdim + (c + 1)] < INFINITY)
        min_cost = MIN(min_cost, integration_field[(r-1) * rdim + (c + 1)]);

    if(r < (rdim-1) && c > 0
    && integration_field[(r+1) * rdim + c] < INFINITY
    && integration_field[r * rdim + (c-1)] < INFINITY)
        min_cost = MIN(min_cost, integration_field[(r+1) * rdim + (c-1)]);

    if(r < (rdim-1) && c < (cdim-1)
    && integration_field[(r+1) * rdim + c] < INFINITY
    && integration_field[r * rdim + (c + 1)] < INFINITY)
        min_cost = MIN(min_cost, integration_field[(r+1) * rdim + (c+1)]);

    assert(min_cost < INFINITY);

    /* Prioritize the cardinal directions over the diagonal ones */
    if(r > 0 
    && integration_field[(r-1) * rdim + c] == min_cost)
        return FD_N; 
    else if(r < (rdim-1) 
    && integration_field[(r+1) * rdim + c] == min_cost)
        return FD_S;
    else if(c < (cdim-1) 
    && integration_field[r * rdim + (c+1)] == min_cost)
        return FD_E;
    else if(c > 0 
    && integration_field[r * rdim + (c-1)] == min_cost)
        return FD_W;
    else if(r > 0 && c > 0 
    && integration_field[(r-1) * rdim + (c-1)] == min_cost)
        return FD_NW; 
    else if(r > 0 && c < (cdim-1) 
    && integration_field[(r-1) * rdim + (c+1)] == min_cost)
        return FD_NE;
    else if(r < (rdim-1) && c > 0 
    && integration_field[(r+1) * rdim + (c-1)] == min_cost)
        return FD_SW;
    else if(r < (rdim-1) && c < (rdim-1) 
    && integration_field[(r+1) * rdim + (c+1)] == min_cost)
        return FD_SE;
    else {
        assert(0);
        return 0;
    }
}

static bool field_is_los_corner(
    struct coord  cell, 
    const uint8_t cost_field[FIELD_RES_R][FIELD_RES_C],
    const uint16_t blockers_field[FIELD_RES_R][FIELD_RES_C],
    const uint16_t soft_field[FIELD_RES_R][FIELD_RES_C],
    uint16_t       soft_mask)
{
    if(cell.r > 0 && cell.r < FIELD_RES_R-1) {

        bool left_blocked  = cost_field    [cell.r - 1][cell.c] == COST_IMPASSABLE
                          || blockers_field[cell.r - 1][cell.c] > 0
                          || (soft_field   [cell.r - 1][cell.c] & soft_mask);
        bool right_blocked = cost_field    [cell.r + 1][cell.c] == COST_IMPASSABLE
                          || blockers_field[cell.r + 1][cell.c] > 0
                          || (soft_field   [cell.r + 1][cell.c] & soft_mask);
        if(left_blocked ^ right_blocked)
            return true;
    }

    if(cell.c > 0 && cell.c < FIELD_RES_C-1) {

        bool top_blocked = cost_field    [cell.r][cell.c - 1] == COST_IMPASSABLE
                        || blockers_field[cell.r][cell.c - 1] > 0
                        || (soft_field   [cell.r][cell.c - 1] & soft_mask);
        bool bot_blocked = cost_field    [cell.r][cell.c + 1] == COST_IMPASSABLE
                        || blockers_field[cell.r][cell.c + 1] > 0
                        || (soft_field   [cell.r][cell.c + 1] & soft_mask);
        if(top_blocked ^ bot_blocked)
            return true;
    }
    
    return false;
}

static void field_create_wavefront_blocked_line(
    struct tile_desc          target, 
    struct tile_desc          corner, 
    const struct nav_private *priv, 
    vec3_t                    map_pos, 
    struct LOS_field         *out_los)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    /* First determine the slope of the LOS blocker line in the XZ plane */
    struct box target_bounds = M_Tile_Bounds(res, map_pos, target);
    struct box corner_bounds = M_Tile_Bounds(res, map_pos, corner);

    vec2_t target_center = (vec2_t){
        target_bounds.x - target_bounds.width / 2.0f,
        target_bounds.z + target_bounds.height / 2.0f
    };
    vec2_t corner_center = (vec2_t){
        corner_bounds.x - corner_bounds.width / 2.0f,
        corner_bounds.z + corner_bounds.height / 2.0f
    };

    vec2_t slope;
    PFM_Vec2_Sub(&target_center, &corner_center, &slope);
    PFM_Vec2_Normal(&slope, &slope);

    /* Now use Bresenham's line drawing algorithm to follow a line 
     * of the computed slope starting at the 'corner' until we hit the 
     * edge of the field. 
     * Multiply by 1_000 to convert slope to integer deltas, but keep 
     * 3 digits of precision after the decimal.*/
    int dx =  abs(slope.raw[0] * 1000);
    int dy = -abs(slope.raw[1] * 1000);
    int sx = slope.raw[0] > 0.0f ? 1 : -1;
    int sy = slope.raw[1] < 0.0f ? 1 : -1;
    int err = dx + dy, e2;

    struct coord curr = (struct coord){corner.tile_r, corner.tile_c};
    do {

        out_los->field[curr.r][curr.c].wavefront_blocked = 1;

        e2 = 2 * err;
        if(e2 >= dy) {
            err += dy;
            curr.c += sx;
        }
        if(e2 <= dx) {
            err += dx;
            curr.r += sy;
        }

    }while(curr.r >= 0 && curr.r < FIELD_RES_R && curr.c >= 0 && curr.c < FIELD_RES_C);
}

static void field_pad_wavefront(struct LOS_field *out_los)
{
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        if(out_los->field[r][c].wavefront_blocked) {
        
            for(int rr = r-1; rr <= r+1; rr++) {
            for(int cc = c-1; cc <= c+1; cc++) {
            
                if(rr < 0 || rr > FIELD_RES_R-1)
                    continue;
                if(cc < 0 || cc > FIELD_RES_C-1)
                    continue;
                out_los->field[rr][cc].visible = 0;
            }}
        }
    }}
}

static void field_build_integration(
    pq_coord_t                *frontier, 
    const struct nav_chunk    *chunk, 
    bool                       roads,
    int                        faction_id, 
    uint16_t                   soft_mask,
    const struct crowd_chunk  *crowd,
    struct nav_unit_query_ctx *ctx,
    float                      inout[FIELD_RES_R][FIELD_RES_C])
{
    uint16_t enemies = enemies_for_faction(faction_id, ctx);
    while(pq_size(frontier) > 0) {

        struct coord curr;
        pq_coord_pop(frontier, &curr);

        struct coord neighbours[8];
        float neighbour_costs[8];
        int num_neighbours = field_neighbours_grid(chunk, curr, true, roads, faction_id,
            enemies, soft_mask, neighbours, neighbour_costs);

        for(int i = 0; i < num_neighbours; i++) {

            float total_cost = inout[curr.r][curr.c]
                + neighbour_costs[i] * n_crowd_factor(crowd, neighbours[i].r, neighbours[i].c);
            if(total_cost < inout[neighbours[i].r][neighbours[i].c]) {

                inout[neighbours[i].r][neighbours[i].c] = total_cost;
                pq_coord_push(frontier, total_cost, neighbours[i]);
            }
        }
    }
}

/* Like 'field_build_integration', but supporting any sized square region 
 * which may straddle chunk boundaries.
 */
static void build_overlay_mask(const struct nav_cell_overlay *overlay,
                               struct map_resolution res, struct tile_desc base,
                               size_t rdim, size_t cdim, bool *out_mask)
{
    memset(out_mask, 0, rdim * cdim * sizeof(bool));
    if(!overlay)
        return;
    for(size_t i = 0; i < overlay->nblocked; i++) {
        int dr, dc;
        struct tile_desc tile = overlay->blocked[i];
        M_Tile_Distance(res, &base, &tile, &dr, &dc);
        if(dr >= 0 && dr < (int)rdim && dc >= 0 && dc < (int)cdim)
            out_mask[dr * rdim + dc] = true;
    }
}

/* The cost of entering each tile of the region, COST_IMPASSABLE for one that may
 * not be, in a grid 'w' across with a border of impassable tiles
 */
static void region_cost_grid(
    const struct nav_private *priv,
    enum nav_layer            layer,
    uint16_t                  enemies,
    struct region             region,
    const bool               *overlay_mask,
    int                       w,
    uint8_t                  *out)
{
    memset(out, COST_IMPASSABLE, (region.r + 2) * w);
    /* The base may lie outside the map */
    const int base_r = region.base.chunk_r * FIELD_RES_R + region.base.tile_r;
    const int base_c = region.base.chunk_c * FIELD_RES_C + region.base.tile_c;
    const int end_r = MIN(base_r + (int)region.r, (int)priv->height * FIELD_RES_R);
    const int end_c = MIN(base_c + (int)region.c, (int)priv->width * FIELD_RES_C);

    for(int r = MAX(base_r, 0); r < end_r; r++) {
    for(int c = MAX(base_c, 0); c < end_c; c++) {

        const int dr = r - base_r;
        const int dc = c - base_c;
        if(overlay_mask && overlay_mask[dr * region.r + dc])
            continue;

        const struct nav_chunk *chunk
            = &priv->chunks[layer][IDX(r / FIELD_RES_R, priv->width, c / FIELD_RES_C)];
        const struct coord tile = {r % FIELD_RES_R, c % FIELD_RES_C};
        const bool passable = (enemies == 0) ? field_tile_passable(chunk, tile)
                                             : field_tile_passable_no_enemies(chunk, tile, enemies);
        /* Region fields guide groups too, which keep off the roads: no road's cost here */
        if(passable)
            out[(dr + 1) * w + dc + 1] = chunk->cost_base[tile.r][tile.c];
    }}
}

/* Floods the region from the tiles of the frontier, each at no cost, into 'inout',
 * infinite elsewhere. A tile's cost is that of entering it, from whichever side, so
 * the first of its neighbours to be taken up gives it its least total: each tile is
 * queued once, in a ring of buckets by total. The frontier may name a tile twice.
 * Returns false if the flood was cut short by engine shutdown, leaving
 * the integration field incomplete. The caller must not derive a flow
 * field from it in that case. It does not yield: callers do so before they take
 * scratch for it, or as many as are queued would each hold theirs at once.
 * 'costs' (may be NULL) is the region's cost grid, in place of reading the map for it.
 */
static bool field_build_integration_region(
    pq_td_t                  *frontier,
    const struct nav_private *priv,
    enum nav_layer            layer,
    uint16_t                  enemies,
    struct region             region,
    float                     inout[],
    const bool               *overlay_mask,
    const uint8_t            *costs)
{
    /* More than any one tile's cost */
    enum{ NBUCKETS = COST_IMPASSABLE + 1 };
    /* No tile's cell: the border's corner ends a bucket's list */
    enum{ NOT_QUEUED = -1, LIST_END = 0 };

    if(Engine_ShuttingDown())
        return false;

    struct map_resolution res;
    N_GetResolution(priv, &res);

    const int w = region.c + 2;
    const size_t ncells = (region.r + 2) * w;
    int32_t *next = PF_MALLOC(ncells * (sizeof(int32_t) + sizeof(uint8_t)));
    if(!next)
        return false;
    uint8_t *cost = (uint8_t*)(next + ncells);
    if(costs) {
        memcpy(cost, costs, ncells);
    }else{
        region_cost_grid(priv, layer, enemies, region, overlay_mask, w, cost);
    }

    int32_t head[NBUCKETS] = {LIST_END};
    memset(next, 0xff, ncells * sizeof(int32_t));

    size_t nqueued = 0;
    while(pq_size(frontier) > 0) {

        struct tile_desc curr;
        pq_td_pop(frontier, &curr);

        int dr, dc;
        M_Tile_Distance(res, &region.base, &curr, &dr, &dc);
        assert(dr >= 0 && dr < region.r);
        assert(dc >= 0 && dc < region.c);
        assert(inout[dr * region.r + dc] == 0.0f);

        const int32_t cell = (dr + 1) * w + dc + 1;
        if(next[cell] != NOT_QUEUED)
            continue;
        cost[cell] = COST_IMPASSABLE;
        next[cell] = head[0];
        head[0] = cell;
        nqueued++;
    }

    const int32_t steps[] = {-w, -1, 1, w};
    for(uint32_t total = 0; nqueued > 0; total++) {

        int32_t *bucket = &head[total % NBUCKETS];
        while(*bucket != LIST_END) {

            const int32_t cell = *bucket;
            *bucket = next[cell];
            nqueued--;

            for(int i = 0; i < ARR_SIZE(steps); i++) {

                const int32_t neighb = cell + steps[i];
                if(cost[neighb] == COST_IMPASSABLE)
                    continue;

                const uint32_t neighb_total = total + cost[neighb];
                /* Taken: not to be queued again */
                cost[neighb] = COST_IMPASSABLE;
                inout[(neighb / w - 1) * region.r + (neighb % w - 1)] = neighb_total;

                int32_t *neighb_bucket = &head[neighb_total % NBUCKETS];
                next[neighb] = *neighb_bucket;
                *neighb_bucket = neighb;
                nqueued++;
            }
        }
    }

    PF_FREE(next);
    return true;
}

/* same as 'field_build_integration' but only impassable tiles 
 * will be added to the frontier 
 */
static void field_build_integration_nonpass(
    pq_coord_t                *frontier, 
    const struct nav_chunk    *chunk, 
    int                        faction_id, 
    struct nav_unit_query_ctx *ctx,
    float                      inout[FIELD_RES_R][FIELD_RES_C])
{
    uint16_t enemies = enemies_for_faction(faction_id, ctx);
    while(pq_size(frontier) > 0) {

        struct coord curr;
        pq_coord_pop(frontier, &curr);

        struct coord neighbours[8];
        float neighbour_costs[8];
        int num_neighbours = field_neighbours_grid(chunk, curr, false, false, faction_id,
            enemies, 0, neighbours, neighbour_costs);

        for(int i = 0; i < num_neighbours; i++) {

            if(field_tile_passable(chunk, neighbours[i]))
                continue;

            float total_cost = inout[curr.r][curr.c] + neighbour_costs[i];
            if(total_cost < inout[neighbours[i].r][neighbours[i].c]) {

                inout[neighbours[i].r][neighbours[i].c] = total_cost;
                pq_coord_push(frontier, total_cost, neighbours[i]);
            }
        }
    }
}

/* Like 'field_build_integration_nonpass', but supporting any sized square region 
 * which may straddle chunk boundaries.
 */
static bool field_build_integration_nonpass_region(
    pq_td_t                  *frontier,
    const struct nav_private *priv,
    enum nav_layer            layer,
    uint16_t                  enemies,
    struct region             region,
    float                     inout[],
    const bool               *overlay_mask)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    size_t nprocessed = 0;
    while(pq_size(frontier) > 0) {

        if((nprocessed++ % 1024) == 0) {
            if(Engine_ShuttingDown())
                return false;
            Sched_TryYield();
        }

        struct tile_desc curr;
        pq_td_pop(frontier, &curr);

        struct tile_desc neighbours[8];
        float neighbour_costs[8];
        int num_neighbours = field_neighbours_grid_global(priv, layer, curr, false, enemies, 
            neighbours, neighbour_costs);

        int dr, dc;
        M_Tile_Distance(res, &region.base, &curr, &dr, &dc);
        assert(dr >= 0 && dr < region.r);
        assert(dc >= 0 && dc < region.c);

        for(int i = 0; i < num_neighbours; i++) {

            struct tile_desc neighb = neighbours[i];
            if(tile_outside_region(res, region, neighb))
                continue;

            int neighb_dr, neighb_dc;
            M_Tile_Distance(res, &region.base, &neighb, &neighb_dr, &neighb_dc);
            assert(neighb_dr >= 0 && neighb_dr < region.r);
            assert(neighb_dc >= 0 && neighb_dc < region.c);

            bool overlay_blocked = overlay_mask
                                && overlay_mask[neighb_dr * region.r + neighb_dc];
            struct nav_chunk *curr_chunk =
                &priv->chunks[layer][neighb.chunk_r * priv->width + neighb.chunk_c];
            struct coord curr_coord = (struct coord){neighb.tile_r, neighb.tile_c};
            if(field_tile_passable(curr_chunk, curr_coord) && !overlay_blocked)
                continue;

            float total_cost = inout[dr * region.r + dc] + neighbour_costs[i];
            if(total_cost < inout[neighb_dr * region.r + neighb_dc]) {

                inout[neighb_dr * region.r + neighb_dc] = total_cost;
                pq_td_push(frontier, total_cost, neighb);
            }
        }
    }
    return true;
}

static void field_build_flow(float intf[FIELD_RES_R][FIELD_RES_C], struct flow_field *inout_flow)
{

    /* Build the flow field from the integration field. Don't touch any impassable tiles
     * as they may have already been set in the case that a single chunk is divided into
     * multiple passable 'islands', but a computed path takes us through more than one of
     * these 'islands'. */
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        if(intf[r][c] == INFINITY)
            continue;

        if(intf[r][c] == 0.0f) {

            inout_flow->field[r][c].dir_idx = FD_NONE;
            continue;
        }

        inout_flow->field[r][c].dir_idx = field_flow_dir(FIELD_RES_R, FIELD_RES_C, 
            (const float*)intf, (struct coord){r, c});
    }}
}

/* Like 'field_build_flow', but potentially having an integration field that is a different
 * size than the flow field. In case the integration field is bigger than the field size,
 * a subset starting at (roff, coff) is used for building the flow field.
 */
static void field_build_flow_region(
    int                rdim, 
    int                cdim, 
    int                roff,
    int                coff,
    float              intf[], 
    struct flow_field *inout_flow)
{
    for(int r = 0; r < MIN(FIELD_RES_R, rdim); r++) {
    for(int c = 0; c < MIN(FIELD_RES_C, cdim); c++) {

        int infr = r + roff;
        int infc = c + coff;

        if(intf[infr * rdim + infc] == INFINITY)
            continue;

        if(intf[infr * rdim + infc] == 0.0f) {

            inout_flow->field[r][c].dir_idx = FD_NONE;
            continue;
        }

        inout_flow->field[r][c].dir_idx = field_flow_dir(rdim ,cdim, 
            intf, (struct coord){infr, infc});
    }}
}

static void set_flow_cell(enum flow_dir value, int r, int c, int rdim, int cdim, uint8_t *buff)
{
    size_t row_size = rdim / 2;
    size_t aligned_c = (c - (c % 2)) / 2;
    size_t byte_index = r * row_size + aligned_c;
    if(c % 2 == 1) {
        buff[byte_index] = (buff[byte_index] & 0xf0) | (value << 0);
    }else{
        buff[byte_index] = (buff[byte_index] & 0x0f) | (value << 4);
    }
}

/* Build an arbitrary-sized flow field not aligned to chunk boundaries.
 */
/* Tiles whose directions are worked out at a time */
#define FLOW_LANES (4)

static __m128i flow_pick(__m128 which, enum flow_dir dir, __m128i other)
{
    const __m128i mask = _mm_castps_si128(which);
    return _mm_or_si128(_mm_and_si128(mask, _mm_set1_epi32(dir)), _mm_andnot_si128(mask, other));
}

/* A corner's cost where both the sides it lies between are open, INFINITY else */
static __m128 flow_corner(__m128 side_a, __m128 side_b, __m128 cost, __m128 inf)
{
    const __m128 open = _mm_and_ps(_mm_cmplt_ps(side_a, inf), _mm_cmplt_ps(side_b, inf));
    return _mm_or_ps(_mm_and_ps(open, cost), _mm_andnot_ps(open, inf));
}

/* A direction for every tile of a row, the one field_flow_dir gives: the least of
 * its neighbours' costs, a corner's only between two open sides, and the first of
 * them in its order that has it; none out of reach, and none where the field leads.
 * The rows have an impassable tile before the first and FLOW_LANES of them after
 * the last.
 */
static void field_flow_row(int cdim, const float *up, const float *mid, const float *down, int32_t *out)
{
    const __m128 inf = _mm_set1_ps(INFINITY);
    for(int c = 1; c <= cdim; c += FLOW_LANES) {

        const __m128 n = _mm_loadu_ps(up + c), s = _mm_loadu_ps(down + c);
        const __m128 w = _mm_loadu_ps(mid + c - 1), e = _mm_loadu_ps(mid + c + 1);
        const __m128 nw = _mm_loadu_ps(up + c - 1), ne = _mm_loadu_ps(up + c + 1);
        const __m128 sw = _mm_loadu_ps(down + c - 1), se = _mm_loadu_ps(down + c + 1);

        const __m128 sides = _mm_min_ps(_mm_min_ps(n, s), _mm_min_ps(e, w));
        const __m128 upper = _mm_min_ps(flow_corner(n, w, nw, inf), flow_corner(n, e, ne, inf));
        const __m128 lower = _mm_min_ps(flow_corner(s, w, sw, inf), flow_corner(s, e, se, inf));
        const __m128 least = _mm_min_ps(sides, _mm_min_ps(upper, lower));

        __m128i dir = _mm_set1_epi32(FD_SE);
        dir = flow_pick(_mm_cmpeq_ps(sw, least), FD_SW, dir);
        dir = flow_pick(_mm_cmpeq_ps(ne, least), FD_NE, dir);
        dir = flow_pick(_mm_cmpeq_ps(nw, least), FD_NW, dir);
        dir = flow_pick(_mm_cmpeq_ps(w, least), FD_W, dir);
        dir = flow_pick(_mm_cmpeq_ps(e, least), FD_E, dir);
        dir = flow_pick(_mm_cmpeq_ps(s, least), FD_S, dir);
        dir = flow_pick(_mm_cmpeq_ps(n, least), FD_N, dir);

        const __m128 here = _mm_loadu_ps(mid + c);
        const __m128 leads = _mm_and_ps(_mm_cmplt_ps(here, inf), _mm_cmpneq_ps(here, _mm_setzero_ps()));
        _mm_storeu_si128((__m128i*)(out + c), _mm_and_si128(_mm_castps_si128(leads), dir));
    }
}

static void field_build_flow_unaligned(
    int                rdim, 
    int                cdim, 
    float              intf[], 
    uint8_t           *out_flow)
{
    assert(rdim % 2 == 0);
    assert(cdim % 2 == 0);

    const size_t width = 1 + cdim + FLOW_LANES;
    float *rows = PF_MALLOC(width * (3 * sizeof(float) + sizeof(int32_t)));
    if(!rows)
        return;
    int32_t *dirs = (int32_t*)(rows + 3 * width);
    for(size_t i = 0; i < 3 * width; i++) {
        rows[i] = INFINITY;
    }
    float *up = rows, *mid = rows + width, *down = rows + 2 * width;
    memcpy(down + 1, intf, cdim * sizeof(float));

    for(int r = 0; r < rdim; r++) {

        float *spare = up;
        up = mid;
        mid = down;
        down = spare;
        if(r + 1 < rdim) {
            memcpy(down + 1, &intf[(r + 1) * rdim], cdim * sizeof(float));
        }else{
            for(size_t i = 0; i < width; i++) {
                down[i] = INFINITY;
            }
        }
        field_flow_row(cdim, up, mid, down, dirs);

        uint8_t *packed = &out_flow[r * (rdim / 2)];
        for(int c = 0; c < cdim / 2; c++) {
            packed[c] = (dirs[2 * c + 1] << 4) | dirs[2 * c + 2];
        }
    }
    PF_FREE(rows);
}

static enum flow_dir field_portal_dir(const struct nav_private *priv, enum nav_layer layer,
                                      const struct portal *port)
{
    const struct portal *conn = n_portal(priv, layer, port->connected);
    if(conn->chunk.r < port->chunk.r)
        return FD_N;
    if(conn->chunk.r > port->chunk.r)
        return FD_S;
    if(conn->chunk.c < port->chunk.c)
        return FD_W;
    assert(conn->chunk.c > port->chunk.c);
    return FD_E;
}

static void field_fixup_portal_edges(
    const struct nav_private *priv,
    enum nav_layer       layer,
    float                intf[FIELD_RES_R][FIELD_RES_C], 
    struct flow_field   *inout_flow,
    const struct portal *port)
{
    enum flow_dir dir = field_portal_dir(priv, layer, port);
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        if(intf[r][c] == 0.0f) {
            inout_flow->field[r][c].dir_idx = dir;
        }
    }}
}

static float field_octile(float dr, float dc)
{
    float lo = MIN(dr, dc), hi = MAX(dr, dc);
    return (hi - lo) + lo * 1.41421356f;
}

/* The way left from the tile over the border from this one, INFINITY for one
 * that does not lead on to where the path goes next */
static float field_cost_ahead(const struct nav_private *priv, enum nav_layer layer,
                              const struct portal_desc *pd, bool roads, enum flow_dir over, struct coord tile)
{
    const struct coord at = pd->next->chunk;
    const struct nav_chunk *chunk = &priv->chunks[layer][IDX(at.r, priv->width, at.c)];
    int r = tile.r, c = tile.c;
    if(over == FD_N) r = FIELD_RES_R - 1;
    if(over == FD_S) r = 0;
    if(over == FD_W) c = FIELD_RES_C - 1;
    if(over == FD_E) c = 0;

    if(pd->ahead < PORTAL_AHEAD_DEST(0, 0)) {
        int i = pd->ahead - PORTAL_AHEAD_PORTAL(0);
        if(i >= chunk->num_portals)
            return INFINITY;
        uint16_t cost = chunk->portal_travel_costs[i][r][c];
        if(cost == PORTAL_COST_UNREACHABLE)
            return INFINITY;
        if(roads || !chunk->nroad)
            return portal_cost_unpack(cost);
        /* The travel costs of a chunk with roads are along them */
        const struct portal *out = &chunk->portals[i];
        float dr = MAX(MAX(out->endpoints[0].r - r, r - out->endpoints[1].r), 0);
        float dc = MAX(MAX(out->endpoints[0].c - c, c - out->endpoints[1].c), 0);
        return field_octile(dr, dc);
    }
    int part = pd->ahead - PORTAL_AHEAD_DEST(0, 0);
    float step_r = (float)FIELD_RES_R / PORTAL_AHEAD_PARTS, step_c = (float)FIELD_RES_C / PORTAL_AHEAD_PARTS;
    float dr = fabsf((part / PORTAL_AHEAD_PARTS + 0.5f) * step_r - (r + 0.5f));
    float dc = fabsf((part % PORTAL_AHEAD_PARTS + 0.5f) * step_c - (c + 0.5f));
    return field_octile(dr, dc);
}

/* Weighs the tiles the border is crossed at by the way left from each, the
 * least of them nothing: without a way on from any, all alike. Drops those
 * with no way on from the list. */
static size_t field_seeds_ahead(const struct nav_private *priv, enum nav_layer layer,
                                const struct portal_desc *pd, bool roads, size_t ntiles,
                                struct coord tiles[], float out_costs[])
{
    enum flow_dir over = field_portal_dir(priv, layer, pd->port);
    float least = INFINITY;
    for(int i = 0; i < ntiles; i++) {
        out_costs[i] = field_cost_ahead(priv, layer, pd, roads, over, tiles[i]);
        least = MIN(least, out_costs[i]);
    }
    if(least == INFINITY) {
        memset(out_costs, 0, sizeof(float) * ntiles);
        return ntiles;
    }
    size_t ret = 0;
    for(int i = 0; i < ntiles; i++) {
        if(out_costs[i] == INFINITY)
            continue;
        tiles[ret] = tiles[i];
        out_costs[ret++] = out_costs[i] - least;
    }
    return ret;
}

/* The flow to the seeds: over the border at those no other is a shorter way from */
static void field_build_flow_over(const float intf[FIELD_RES_R][FIELD_RES_C],
                                  const float seeds[FIELD_RES_R][FIELD_RES_C],
                                  enum flow_dir over, struct flow_field *inout_flow)
{
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        if(intf[r][c] == INFINITY)
            continue;
        inout_flow->field[r][c].dir_idx = (intf[r][c] == seeds[r][c]) ? over
            : field_flow_dir(FIELD_RES_R, FIELD_RES_C, (const float*)intf, (struct coord){r, c});
    }}
}

static void field_chunk_bounds(vec3_t map_pos, struct coord chunk_coord, struct box_xz *out)
{
    size_t chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    size_t chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    int x_offset = -(chunk_coord.c * chunk_x_dim);
    int z_offset =  (chunk_coord.r * chunk_z_dim);

    out->x_max = map_pos.x + x_offset;
    out->x_min = out->x_max - chunk_x_dim;

    out->z_min = map_pos.z + z_offset;
    out->z_max = out->z_min + chunk_z_dim;
}

static int ent_faction_id(uint32_t uid, struct nav_unit_query_ctx *ctx)
{
    if(ctx) {
        return G_GetFactionIDFrom(ctx->faction_ids, uid);
    }else{
        return G_GetFactionID(uid);
    }
}

static uint32_t ent_flags(uint32_t uid, struct nav_unit_query_ctx *ctx)
{
    if(ctx) {
        return G_FlagsGetFrom(ctx->flags, uid);
    }else{
        return G_FlagsGet(uid);
    }
}

static bool ent_dying(uint32_t uid, struct nav_unit_query_ctx *ctx)
{
    if(ctx) {
        khiter_t k = kh_get(id, ctx->dying_set, uid);
        return (k != kh_end(ctx->dying_set));
    }else{
        return G_Combat_IsDying(uid);
    }
}

static void ent_curr_obb(uint32_t uid, struct obb *out, bool identity, 
                         struct nav_unit_query_ctx *ctx)
{
    if(ctx) {
        khiter_t k = kh_get(aabb, ctx->aabbs, uid);
        assert(k != kh_end(ctx->aabbs));
        struct aabb *aabb = &kh_value(ctx->aabbs, k);

        vec3_t pos = G_Pos_GetFrom(ctx->positions, uid);
        vec3_t scale = Entity_GetScaleFrom(ctx->transforms, uid);
        quat_t rot = Entity_GetRotFrom(ctx->transforms, uid);

        mat4x4_t model;
        Entity_ModelMatrixFrom(pos, rot, scale, &model);

        struct obb obb;
        Entity_CurrentOBBFrom(aabb, model, scale, out);
    }else{
        Entity_CurrentOBB(uid, out, identity);
    }
}

/* The buildings the target stands for, from the tick's snapshot or live */
static size_t ent_footprint(uint32_t uid, struct nav_unit_query_ctx *ctx, uint32_t out[])
{
    if(!ctx)
        return G_Cluster_Footprint(uid, CLUSTER_FOOTPRINT_MAX, out);
    if(!ctx->footprints)
        return 0;
    khiter_t k = kh_get(footprint, ctx->footprints, uid);
    if(k == kh_end(ctx->footprints))
        return 0;
    const struct cluster_footprint *fp = &kh_value(ctx->footprints, k);
    memcpy(out, fp->members, sizeof(uint32_t) * fp->nmembers);
    return fp->nmembers;
}

static vec2_t ent_pos_xz(uint32_t uid, struct nav_unit_query_ctx *ctx)
{
    if(ctx) {
        return G_Pos_GetXZFrom(ctx->positions, uid);
    }else{
        return G_Pos_GetXZ(uid);
    }
}

static float ent_sel_radius(uint32_t uid, struct nav_unit_query_ctx *ctx)
{
    if(ctx) {
        return G_GetSelectionRadiusFrom(ctx->sel_radiuses, uid);
    }else{
        return G_GetSelectionRadius(uid);
    }
}

static bool ent_player_visible(uint32_t uid, struct nav_unit_query_ctx *ctx)
{
    if(ctx) {
        struct obb obb;
        ent_curr_obb(uid, &obb, false, ctx);

        return G_Fog_ObjVisibleFrom(ctx->fog_state, ctx->fog_enabled, 
            ctx->player_controllable, &obb);
    }else{
        struct obb obb;
        Entity_CurrentOBB(uid, &obb, false);
        uint16_t pmask = G_GetPlayerControlledFactions();

        return G_Fog_ObjVisible(pmask, &obb);
    }
}

static bool field_enemy_ent(int faction_id, uint32_t ent, struct nav_unit_query_ctx *ctx)
{
    if(ent_faction_id(ent, ctx) == faction_id)
        return false;

    uint32_t flags = ent_flags(ent, ctx);
    if(!(flags & ENTITY_FLAG_COMBATABLE))
        return false;

    enum diplomacy_state ds;
    if(!ents_diplomacy_state(faction_id, ent_faction_id(ent, ctx), &ds, ctx))
        return false;

    if(ds != DIPLOMACY_STATE_WAR)
        return false;

    if(!ent_player_visible(ent, ctx))
        return false;

    return true;
}

static void qpush(struct tile_desc *q, size_t *qsize, int *head, int *tail, 
                   size_t nelems, struct tile_desc entry)
{
    assert(*qsize < nelems);

    ++(*tail);
    *tail = *tail % nelems;

    assert(*tail >= 0 && *tail < nelems);
    q[*tail] = entry;
    ++(*qsize);
}

static struct tile_desc qpop(struct tile_desc *q, size_t *qsize, int *head, int *tail, 
                              size_t nelems)
{
    assert(*qsize > 0);
    assert(*head >= 0 && *head < nelems);
    struct tile_desc ret = q[*head];
    ++(*head);
    *head = *head % nelems;
    --(*qsize);
    return ret;
}

static size_t field_closest_tiles_local(
    const struct nav_chunk *chunk, 
    struct coord            chunk_coord,
    struct coord            target, 
    uint16_t                local_iid, 
    uint16_t                global_iid,
    struct coord           *out, 
    size_t                  maxout)
{
    const size_t nelems = FIELD_RES_R * FIELD_RES_C;
    bool visited[FIELD_RES_R][FIELD_RES_C] = {0};
    struct tile_desc frontier[FIELD_RES_R * FIELD_RES_C];
    int fhead = 0, ftail = -1;
    size_t qsize = 0;

    size_t ret = 0;
    int first_mh_dist = -1;

    struct tile_desc target_tile = (struct tile_desc){
        chunk_coord.r, chunk_coord.c,
        target.r, target.c
    };
    qpush(frontier, &qsize, &fhead, &ftail, nelems, target_tile);
    visited[target.r][target.c] = true;

    while(qsize > 0) {

        struct tile_desc td = qpop(frontier, &qsize, &fhead, &ftail, nelems);
        struct coord curr = (struct coord){td.tile_r, td.tile_c};
        struct coord deltas[] = {
            { 0, -1},
            { 0, +1},
            {-1,  0},
            {+1,  0},
        };

        for(int i = 0; i < ARR_SIZE(deltas); i++) {

            struct coord neighb = (struct coord){
                curr.r + deltas[i].r,
                curr.c + deltas[i].c,
            };
            if(neighb.r < 0 || neighb.r >= FIELD_RES_R)
                continue;
            if(neighb.c < 0 || neighb.c >= FIELD_RES_C)
                continue;

            if(visited[neighb.r][neighb.c])
                continue;
            visited[neighb.r][neighb.c] = true;
            struct tile_desc ntd = (struct tile_desc){
                chunk_coord.r, chunk_coord.c,
                neighb.r, neighb.c
            };
            qpush(frontier, &qsize, &fhead, &ftail, nelems, ntd);
        }

        int mh_dist = manhattan_dist(target, curr);
        assert(mh_dist >= first_mh_dist);
        if(first_mh_dist > -1 && mh_dist > first_mh_dist) {
            assert(ret > 0);
            goto done; /* The mh distance is strictly increasing as we go outwards */
        }
        if(chunk->cost_base[curr.r][curr.c] == COST_IMPASSABLE)
            continue;
        if(chunk->blockers[curr.r][curr.c] > 0)
            continue;
        if(global_iid != ISLAND_NONE 
        && chunk->islands[curr.r][curr.c] != global_iid)
            continue;
        if(local_iid != ISLAND_NONE 
        && chunk->local_islands[curr.r][curr.c] != local_iid)
            continue;

        if(first_mh_dist == -1)
            first_mh_dist = mh_dist;

        out[ret++] = curr;
        if(ret == maxout)
            goto done;
    }

done:
    return ret;
}

static size_t field_tile_initial_frontier(
    struct coord               tile, 
    const struct nav_chunk    *chunk,
    bool                       ignoreblock, 
    int                        faction_id, 
    struct nav_unit_query_ctx *ctx,
    struct coord              *out, 
    size_t                     maxout)
{
    if(maxout == 0)
        return 0;

    uint16_t enemies = 0;
    if(faction_id != FACTION_ID_NONE) {
        enemies = enemies_for_faction(faction_id, ctx);
    }

    if(ignoreblock) {
        *out = tile;
        return 1;
    }

    if(faction_id == FACTION_ID_NONE) {
        if(!field_tile_passable(chunk, tile))
            return 0;
    }else{
        if(!field_tile_passable_no_enemies(chunk, tile, enemies))
            return 0;
    }

    /* The target tile is not blocked. Make it the frontier. */
    *out = tile;
    return 1;
}

static bool field_tile_adjacent_to_next_iid(
    const struct nav_private *priv, 
    enum nav_layer            layer, 
    struct portal_desc        pd, 
    int                       r, 
    int                       c)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    const struct nav_chunk *next_chunk = &priv->chunks[layer][pd.next->chunk.r * priv->width + pd.next->chunk.c];
    for(int r2 = pd.next->endpoints[0].r; r2 <= pd.next->endpoints[1].r; r2++) {
    for(int c2 = pd.next->endpoints[0].c; c2 <= pd.next->endpoints[1].c; c2++) {

        struct tile_desc curr_td = (struct tile_desc){pd.port->chunk.r, pd.port->chunk.c, r,  c };
        struct tile_desc next_td = (struct tile_desc){pd.next->chunk.r, pd.next->chunk.c, r2, c2};
        int dr, dc;
        M_Tile_Distance(res, &curr_td, &next_td, &dr, &dc);

        if(abs(dr) + abs(dc) == 1) {
            uint16_t neighb_liid = next_chunk->local_islands[r2][c2];
            if(neighb_liid == pd.next_iid) {
                return true;
            }
        }
    }}
    return false;
}

static size_t field_portal_initial_frontier(
    const struct nav_private  *priv,
    enum nav_layer             layer,
    struct portal_desc         pd,
    const struct nav_chunk    *chunk,
    bool                       ignoreblock, 
    int                        faction_id, 
    struct nav_unit_query_ctx *ctx,
    struct coord              *out, 
    size_t                     maxout)
{
    if(maxout == 0)
        return 0;

    uint16_t enemies = 0;
    if(faction_id != FACTION_ID_NONE) {
        enemies = enemies_for_faction(faction_id, ctx);
    }

    /* Set all non-blocked tiles of the portal as the frontier */
    int ret = 0;
    for(int r = pd.port->endpoints[0].r; r <= pd.port->endpoints[1].r; r++) {
    for(int c = pd.port->endpoints[0].c; c <= pd.port->endpoints[1].c; c++) {

        assert(chunk->cost_base[r][c] != COST_IMPASSABLE);

        bool passable;
        if(faction_id == FACTION_ID_NONE) {
            passable = field_tile_passable(chunk, (struct coord){r, c});
        }else{
            passable = field_tile_passable_no_enemies(chunk, (struct coord){r, c}, enemies);
        }
        if(!passable)
            continue;

        if(pd.port_iid != ISLAND_NONE && chunk->local_islands[r][c] != pd.port_iid)
            continue;

        if(!field_tile_adjacent_to_next_iid(priv, layer, pd, r, c))
            continue;

        out[ret++] = (struct coord){r, c};
        if(ret == maxout)
            return ret;
    }}

    return ret;
}

/* Whether the two portals of a chunk lie on the same border, end to end */
static bool field_portals_abut(const struct nav_private *priv, enum nav_layer layer,
                               const struct portal *a, const struct portal *b)
{
    const struct portal *aconn = n_portal(priv, layer, a->connected);
    const struct portal *bconn = n_portal(priv, layer, b->connected);
    if(aconn->chunk.r != bconn->chunk.r || aconn->chunk.c != bconn->chunk.c)
        return false;

    bool horizontal = (a->endpoints[0].r == a->endpoints[1].r)
                   && (b->endpoints[0].r == b->endpoints[1].r)
                   && (a->endpoints[0].r == b->endpoints[0].r);
    bool vertical = (a->endpoints[0].c == a->endpoints[1].c)
                 && (b->endpoints[0].c == b->endpoints[1].c)
                 && (a->endpoints[0].c == b->endpoints[0].c);
    if(horizontal) {
        return (a->endpoints[1].c + 1 == b->endpoints[0].c)
            || (b->endpoints[1].c + 1 == a->endpoints[0].c);
    }
    if(vertical) {
        return (a->endpoints[1].r + 1 == b->endpoints[0].r)
            || (b->endpoints[1].r + 1 == a->endpoints[0].r);
    }
    return false;
}

/* The tiles of the portals a road crossing split off the target portal's
 * stretch of border. A path that keeps off the roads may cross anywhere along
 * it, instead of squeezing through the narrow road crossing.
 */
static size_t field_portal_run_frontier(
    const struct nav_private  *priv,
    enum nav_layer             layer,
    struct portal_desc         pd,
    const struct nav_chunk    *chunk,
    bool                       ignoreblock,
    int                        faction_id,
    struct nav_unit_query_ctx *ctx,
    struct coord              *out,
    size_t                     maxout)
{
    bool in_run[MAX_PORTALS_PER_CHUNK] = {0};
    in_run[pd.port - chunk->portals] = true;

    bool grew = true;
    while(grew) {
        grew = false;
        for(int i = 0; i < chunk->num_portals; i++) {
            if(in_run[i])
                continue;
            for(int j = 0; j < chunk->num_portals; j++) {
                if(!in_run[j] || !field_portals_abut(priv, layer, &chunk->portals[i], &chunk->portals[j]))
                    continue;
                in_run[i] = grew = true;
                break;
            }
        }
    }

    size_t ret = 0;
    for(int i = 0; i < chunk->num_portals; i++) {

        if(!in_run[i] || &chunk->portals[i] == pd.port)
            continue;
        struct portal_desc sibling = (struct portal_desc){
            &chunk->portals[i],
            pd.port_iid,
            n_portal(priv, layer, chunk->portals[i].connected),
            pd.next_iid
        };
        ret += field_portal_initial_frontier(priv, layer, sibling, chunk, ignoreblock,
            faction_id, ctx, out + ret, maxout - ret);
    }
    return ret;
}

/* The body clearance a unit of the layer needs around a tile it is to stand on,
 * in tiles. Movable blockers are stamped at body size only, so that passing one
 * in a corridor stays possible; a tile a unit is sent to STOP on has to fit its
 * whole body, which on the wider layers means this ring of clear tiles too.
 */
static int field_layer_margin(enum nav_layer layer)
{
    switch(layer) {
    case NAV_LAYER_GROUND_3X3:
    case NAV_LAYER_WATER_3X3:
    case NAV_LAYER_AIR_3X3:
        return 1;
    case NAV_LAYER_GROUND_5X5:
    case NAV_LAYER_WATER_5X5:
    case NAV_LAYER_AIR_5X5:
        return 2;
    case NAV_LAYER_GROUND_7X7:
    case NAV_LAYER_WATER_7X7:
    case NAV_LAYER_AIR_7X7:
        return 3;
    default:
        return 0;
    }
}

/* Whether a unit of the layer could stand centered on the tile without its body
 * overlapping a blocker on a neighbouring one.
 */
static bool field_tile_occupiable(
    const struct nav_private *priv,
    enum nav_layer            layer,
    struct map_resolution     res,
    struct tile_desc          td)
{
    int margin = field_layer_margin(layer);
    for(int dr = -margin; dr <= margin; dr++) {
    for(int dc = -margin; dc <= margin; dc++) {

        if(dr == 0 && dc == 0)
            continue;
        struct tile_desc curr = td;
        if(!M_Tile_RelativeDesc(res, &curr, dc, dr))
            continue;
        const struct nav_chunk *chunk =
            &priv->chunks[layer][IDX(curr.chunk_r, priv->width, curr.chunk_c)];
        if(chunk->blockers[curr.tile_r][curr.tile_c] > 0)
            return false;
    }}
    return true;
}

/* Mark every tile of the region from which 'pos' is within 'range'. Only ground
 * a unit could stand on is marked: a seed inside a wall would let the flood spill
 * out of the wall's far side and route units straight through it, and a seed a
 * body's width from a parked unit would send the follower into it.
 */
static size_t field_stamp_firing_disc(
    const struct nav_private *priv,
    enum nav_layer            layer,
    vec3_t                    map_pos,
    struct tile_desc          base,
    int                       rdim,
    int                       cdim,
    vec2_t                    pos,
    float                     range,
    bool                     *inout_marked)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc centre;
    if(!M_Tile_DescForPoint2D(res, map_pos, pos, &centre))
        return 0;

    int cr, cc;
    M_Tile_Distance(res, &base, &centre, &cr, &cc);

    vec2_t dims = N_TileDims();
    int rad_r = (int)ceilf(range / dims.z);
    int rad_c = (int)ceilf(range / dims.x);
    size_t nmarked = 0;

    for(int dr = -rad_r; dr <= rad_r; dr++) {
    for(int dc = -rad_c; dc <= rad_c; dc++) {

        int r = cr + dr;
        int c = cc + dc;

        if(r < 0 || r >= rdim || c < 0 || c >= cdim)
            continue;
        if(inout_marked[r * rdim + c])
            continue;

        float dx = dc * dims.x;
        float dz = dr * dims.z;
        if(dx * dx + dz * dz > range * range)
            continue;

        struct tile_desc td = base;
        if(!M_Tile_RelativeDesc(res, &td, c, r))
            continue;

        const struct nav_chunk *chunk =
            &priv->chunks[layer][IDX(td.chunk_r, priv->width, td.chunk_c)];
        if(!field_tile_passable(chunk, (struct coord){td.tile_r, td.tile_c}))
            continue;
        if(!field_tile_occupiable(priv, layer, res, td))
            continue;

        inout_marked[r * rdim + c] = true;
        nmarked++;
    }}
    return nmarked;
}

static size_t field_enemies_initial_frontier(
    struct enemies_desc       *enemies, 
    const struct nav_private  *priv, 
    struct tile_desc           base,
    int                        rdim,
    int                        cdim,
    enum nav_layer             layer,
    struct nav_unit_query_ctx *ctx,
    struct tile_desc          *out, 
    size_t                     maxout)
{
    assert(Sched_UsingBigStack());

    struct box_xz bounds;
    field_chunk_bounds(enemies->map_pos, enemies->chunk, &bounds);
    float xlen = bounds.x_max - bounds.x_min;
    float zlen = bounds.z_max - bounds.z_min;

    /* An enemy standing outside the padded region still puts firing tiles
     * inside it, so the reach widens the search along with the padding.
     */
    float reach = enemies->range;

    STALLOC(uint32_t, ents, MAX_ENTS_PER_CHUNK);
    size_t num_ents;
    if(ctx) {
        num_ents = G_Pos_EntsInRectFrom(
            ctx->postree, ctx->flags,
            (vec2_t){bounds.x_min - xlen/2.0f - SEARCH_BUFFER - reach, 
                     bounds.z_min - zlen/2.0f - SEARCH_BUFFER - reach},
            (vec2_t){bounds.x_max + xlen/2.0f + SEARCH_BUFFER + reach, 
                     bounds.z_max + zlen/2.0f + SEARCH_BUFFER + reach},
            ents, MAX_ENTS_PER_CHUNK);
    }else{
        num_ents = G_Pos_EntsInRect(
            (vec2_t){bounds.x_min - xlen/2.0f - SEARCH_BUFFER - reach, 
                     bounds.z_min - zlen/2.0f - SEARCH_BUFFER - reach},
            (vec2_t){bounds.x_max + xlen/2.0f + SEARCH_BUFFER + reach, 
                     bounds.z_max + zlen/2.0f + SEARCH_BUFFER + reach},
            ents, MAX_ENTS_PER_CHUNK);
    }

    struct map_resolution res;
    N_GetResolution(priv, &res);

    STALLOC(bool, has_enemy, rdim * cdim);
    memset(has_enemy, 0, sizeof(bool) * rdim * cdim);
    size_t nmarked = 0;

    for(int i = 0; i < num_ents; i++) {

        /* A melee packs thousands of enemies into the search rect; stay
         * preemptible so the per-frame worker quiesce is never held up.
         */
        if(i && (i & 63) == 0)
            Sched_TryYield();

        uint32_t curr_enemy = ents[i];
        if(!field_enemy_ent(enemies->faction_id, curr_enemy, ctx))
            continue;
        if(ent_dying(curr_enemy, ctx))
            continue;

        /* A zero-reach field guides units to touch their target, and nothing on
         * a ground or water layer can touch a flyer. Seeding one anyway walks
         * the melee crowd to beneath it, where it stands and mills about. The
         * reach-seeded fields keep flyers, since a shot can connect.
         */
        if(reach == 0.0f
        && layer < NAV_LAYER_AIR_1X1
        && (ent_flags(curr_enemy, ctx) & ENTITY_FLAG_AIR))
            continue;

        if(reach > 0.0f) {

            nmarked += field_stamp_firing_disc(priv, layer, enemies->map_pos, base,
                rdim, cdim, ent_pos_xz(curr_enemy, ctx), reach, has_enemy);

            /* Reaches overlap heavily in a crowd, so the region saturates long
             * before the enemies run out.
             */
            if(nmarked == (size_t)(rdim * cdim))
                break;
            continue;
        }

        struct tile_desc tds[512];
        int ntds;
        if(ent_flags(curr_enemy, ctx) & ENTITY_FLAG_BUILDING) {

            struct obb obb;
            ent_curr_obb(curr_enemy, &obb, true, ctx);
            ntds = M_Tile_AllUnderObj(enemies->map_pos, res, &obb, tds, ARR_SIZE(tds));
        }else{
            ntds = M_Tile_AllUnderCircle(res, ent_pos_xz(curr_enemy, ctx),
                ent_sel_radius(curr_enemy, ctx), enemies->map_pos, tds, ARR_SIZE(tds));
        }

        for(int ring = 0; ring < field_layer_margin(layer); ring++) {
            ntds += M_Tile_Contour(ntds, tds, res, tds + ntds, ARR_SIZE(tds) - ntds);
        }

        for(int j = 0; j < ntds; j++) {

            int dr, dc;
            struct tile_desc curr_td = tds[j];

            M_Tile_Distance(res, &base, &curr_td, &dr, &dc);
            if(dr < 0 || dr >= rdim)
                continue;
            if(dc < 0 || dc >= cdim)
                continue;
            has_enemy[dr * rdim + dc] = true;
        }
    }

    int ret = 0;
    for(int r = 0; r < rdim; r++) {
    for(int c = 0; c < cdim; c++) {
        
        if(ret == maxout)
            goto out;
        if(!has_enemy[r * rdim + c])
            continue;

        struct tile_desc td = base;
        bool status = M_Tile_RelativeDesc(res, &td, c, r);
        assert(status);
        out[ret++] = td;
    }}

out:
    STFREE(ents);
    STFREE(has_enemy);
    return ret;
}

static size_t field_entity_initial_frontier(
    struct entity_desc        *target, 
    const struct nav_private  *priv, 
    struct tile_desc           base,
    int                        rdim,
    int                        cdim,
    enum nav_layer             layer,
    struct nav_unit_query_ctx *ctx,
    struct tile_desc          *out, 
    size_t                     maxout)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    int ntds;
    /* Room for a whole cluster footprint with its rings */
    struct tile_desc tds[1024 * CLUSTER_FOOTPRINT_MAX];
    uint32_t ent = target->target;

    /* A reach turns the goal from the entity's edge into its in-range set:
     * every open tile the entity can be fired on from. Parked shooters drop
     * their tiles out of the seeding on rebuild, so the field walks the rest
     * of the attackers to the slots still free.
     */
    if(target->range > 0.0f) {

        STALLOC(bool, marked, rdim * cdim);
        memset(marked, 0, sizeof(bool) * rdim * cdim);
        field_stamp_firing_disc(priv, layer, target->map_pos, base, rdim, cdim,
            ent_pos_xz(ent, ctx), target->range, marked);

        int ret = 0;
        for(int r = 0; r < rdim && ret < maxout; r++) {
        for(int c = 0; c < cdim && ret < maxout; c++) {

            if(!marked[r * rdim + c])
                continue;
            struct tile_desc td = base;
            if(!M_Tile_RelativeDesc(res, &td, c, r))
                continue;
            out[ret++] = td;
        }}
        STFREE(marked);
        return ret;
    }

    if(ent_flags(ent, ctx) & ENTITY_FLAG_BUILDING) {

        uint32_t members[CLUSTER_FOOTPRINT_MAX];
        size_t nmembers = target->footprint ? ent_footprint(ent, ctx, members) : 0;
        if(nmembers == 0) {
            members[0] = ent;
            nmembers = 1;
        }
        ntds = 0;
        for(int i = 0; i < nmembers && ntds < ARR_SIZE(tds); i++) {
            struct obb obb;
            ent_curr_obb(members[i], &obb, true, ctx);
            ntds += M_Tile_AllUnderObj(target->map_pos, res, &obb, tds + ntds, ARR_SIZE(tds) - ntds);
        }
    }else{
        ntds = M_Tile_AllUnderCircle(res, ent_pos_xz(ent, ctx),
            ent_sel_radius(ent, ctx), target->map_pos, tds, ARR_SIZE(tds));
    }

    for(int ring = 0; ring < field_layer_margin(layer); ring++) {
        ntds += M_Tile_Contour(ntds, tds, res, tds + ntds, ARR_SIZE(tds) - ntds);
    }

    int ret = 0;
    for(int i = 0; i < ntds; i++) {

        if(ret == maxout)
            break;

        int dr, dc;
        M_Tile_Distance(res, &base, &tds[i], &dr, &dc);
        if(dr < 0 || dr >= rdim)
            continue;
        if(dc < 0 || dc >= cdim)
            continue;
        out[ret++] = tds[i];
    }
    return ret;
}

static size_t field_initial_frontier(
    enum nav_layer             layer,
    struct field_target        target, 
    const struct nav_chunk    *chunk, 
    const struct nav_private  *priv,
    bool                       ignoreblock, 
    int                        faction_id,
    struct nav_unit_query_ctx *ctx,
    struct coord              *init_frontier, 
    size_t                     maxout)
{
    size_t ninit = 0;
    switch(target.type) {
    case TARGET_PORTAL:

        ninit = field_portal_initial_frontier(priv, layer, target.pd, chunk, ignoreblock,
            faction_id, ctx, init_frontier, maxout);
        if(!target.roads && chunk->nroad > 0) {
            ninit += field_portal_run_frontier(priv, layer, target.pd, chunk, ignoreblock,
                faction_id, ctx, init_frontier + ninit, maxout - ninit);
        }
        break;

    case TARGET_TILE:

        ninit = field_tile_initial_frontier(target.tile, chunk, ignoreblock, 
            faction_id, ctx, init_frontier, maxout);
        break;

    case TARGET_ENEMIES:
    case TARGET_ENTITY:
        /* Requires special handling */
        assert(0);
        break;

    default: assert(0);
    }
    return ninit;
}

static void field_fixup(
    const struct nav_private *priv,
    enum nav_layer          layer,
    struct field_target     target, 
    float                   integration_field[FIELD_RES_R][FIELD_RES_C],
    struct flow_field      *inout_flow, 
    const struct nav_chunk *chunk)
{
    if(target.type == TARGET_PORTAL) {
        field_fixup_portal_edges(priv, layer, integration_field, inout_flow, target.pd.port); 
    }

    if(target.type == TARGET_PORTALMASK) {

        for(int i = 0; i < chunk->num_portals; i++) {

            if(!(target.portalmask & (((uint64_t)1) << i)))
                continue;
            field_fixup_portal_edges(priv, layer, integration_field, inout_flow, &chunk->portals[i]);
        }
    }
}

static size_t visited_idx(struct map_resolution res, struct region region, struct tile_desc curr)
{
    int dr, dc;
    M_Tile_Distance(res, &region.base, &curr, &dr, &dc);
    return (dr * region.c + dc);
}

/* Returns all pathable tiles surrounding an impassable island 
 * that 'start' is a part of. 
 */
static size_t field_passable_frontier(
    const struct nav_private *priv, 
    enum nav_layer            layer,
    struct tile_desc          start, 
    struct region             region,
    struct tile_desc         *out, 
    size_t                    maxout,
    void                     *workspace,
    size_t                    ws_size)
{
    size_t ret = 0;

    struct map_resolution res;
    N_GetResolution(priv, &res);

    /* The caller picked 'start' from an earlier view of the map state. Units
     * are dynamic blockers, so by the time we run here the tile may lie outside
     * the region or have become passable; clamp and degrade gracefully.
     */
    int sdr, sdc;
    M_Tile_Distance(res, &region.base, &start, &sdr, &sdc);
    sdr = CLAMP(sdr, 0, (int)region.r - 1);
    sdc = CLAMP(sdc, 0, (int)region.c - 1);
    struct tile_desc clamped = region.base;
    if(!M_Tile_RelativeDesc(res, &clamped, sdc, sdr))
        return 0;
    start = clamped;

    struct nav_chunk *start_chunk =
        &priv->chunks[layer][start.chunk_r * priv->width + start.chunk_c];
    struct coord start_coord = (struct coord){start.tile_r, start.tile_c};
    if(field_tile_passable(start_chunk, start_coord)) {
        if(maxout == 0)
            return 0;
        out[0] = start;
        return 1;
    }

    const size_t nelems = pow(MAX(region.r, region.c), 2.0f);

    /* Allow worker threads to use thread-local workspace memory
     * for stack allocations when this routine is running in task
     * context.
     */
    bool *visited = NULL;
    struct tile_desc *frontier = NULL;
    if(!workspace) {
        visited = PF_MALLOC(sizeof(bool) * nelems);
        frontier = PF_MALLOC(sizeof(struct tile_desc) * nelems);
    }else{
        assert(ws_size >= (sizeof(bool) + sizeof(struct tile_desc)) * nelems + 16);
        visited = workspace;
        assert(((uintptr_t)visited) % sizeof(bool) == 0);
        /* Align the 'frontier' pointer */
        char *tmp = (void*)(((char*)workspace) + (sizeof(bool) * nelems));
        tmp += 16;
        tmp = (char*)(((uintptr_t)tmp) & ~0xf);
        frontier = (void*)tmp;
        assert(((uintptr_t)frontier) % 16 == 0);
    }
    memset(visited, 0, nelems * sizeof(bool));

    int fhead = 0, ftail = -1;
    size_t qsize = 0;

    qpush(frontier, &qsize, &fhead, &ftail, nelems, start);
    visited[visited_idx(res, region, start)] = true;

    while(qsize > 0) {
    
        struct tile_desc curr = qpop(frontier, &qsize, &fhead, &ftail, nelems);
        struct coord deltas[] = {
            { 0, -1},
            { 0, +1},
            {-1,  0},
            {+1,  0},
        };

        struct nav_chunk *curr_chunk = 
            &priv->chunks[layer][curr.chunk_r * priv->width + curr.chunk_c];
        struct coord curr_coord = (struct coord){curr.tile_r, curr.tile_c};
        if(field_tile_passable(curr_chunk, curr_coord)) {

            out[ret++] = curr;
            if(ret == maxout)
                return ret;
            continue;
        }

        for(int i = 0; i < ARR_SIZE(deltas); i++) {

            struct tile_desc neighb = curr;
            if(!M_Tile_RelativeDesc(res, &neighb, deltas[i].c, deltas[i].r))
                continue;
            if(tile_outside_region(res, region, neighb))
                continue;

            if(visited[visited_idx(res, region, neighb)])
                continue;
            visited[visited_idx(res, region, neighb)] = true;

            assert(neighb.chunk_r < res.chunk_w);
            assert(neighb.chunk_c < res.chunk_h);
            qpush(frontier, &qsize, &fhead, &ftail, nelems, neighb);
        }
    }
    if(!workspace) {
        PF_FREE(visited);
        PF_FREE(frontier);
    }
    return ret;
}

/* The seed tiles inside the chunk are the field's goal: a unit standing on
 * one is where the field leads, not off it.
 */
static void field_mark_goals(struct flow_field *inout_flow, struct map_resolution res,
                             struct tile_desc base, const struct tile_desc *seeds, size_t nseeds,
                             int roff, int coff)
{
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {
        inout_flow->field[r][c].goal = 0;
    }}
    for(size_t i = 0; i < nseeds; i++) {
        int dr, dc;
        struct tile_desc seed = seeds[i];
        M_Tile_Distance(res, &base, &seed, &dr, &dc);
        dr -= roff;
        dc -= coff;
        if(dr < 0 || dr >= FIELD_RES_R || dc < 0 || dc >= FIELD_RES_C)
            continue;
        inout_flow->field[dr][dc].goal = 1;
    }
}

/* Update the field to guide towards the nearest possible enemy of the 
 * specified faction.
 */
static void field_update_enemies(
    struct coord               chunk_coord, 
    const struct nav_private  *priv, 
    enum nav_layer             layer, 
    struct enemies_desc        target, 
    struct nav_unit_query_ctx *ctx,
    struct flow_field         *inout_flow)
{
    /* Higher-priority tasks are not kept waiting for a worker by many fields in a row */
    Sched_TryYield();

    struct map_resolution res;
    N_GetResolution(priv, &res);

    pq_td_t frontier;
    pq_td_init(&frontier);

    /* Make the integration field have a padding of of half a chunk width/length 
     * on every side of it. Initially, we will build a flow field with this 'padding'
     * around it, but then we will cut out the center FIELD_RES_R * FIELD_RES_C 
     * region and use that as the final field. The purpose of this is to consider 
     * enemies which are immediately outside the chunk bounds and also guide towards
     * them if they are optimal targets. 
     */
    const int rdim = (priv->height > 1) ? FIELD_RES_R * 2 + (FIELD_RES_R % 2) : FIELD_RES_R;
    const int cdim = (priv->width  > 1) ? FIELD_RES_C * 2 + (FIELD_RES_C % 2) : FIELD_RES_C;

    STALLOC(float, integration_field, rdim * cdim);
    for(int r = 0; r < rdim; r++) {
    for(int c = 0; c < cdim; c++) {
        integration_field[r * rdim + c] = INFINITY;
    }}

    struct tile_desc base = (struct tile_desc){
        .chunk_r = (chunk_coord.r > 0) ? chunk_coord.r - 1 : chunk_coord.r,
        .chunk_c = (chunk_coord.c > 0) ? chunk_coord.c - 1 : chunk_coord.c,
        .tile_r  = (chunk_coord.r > 0) ? FIELD_RES_R / 2 + (FIELD_RES_R % 2) : 0,
        .tile_c  = (chunk_coord.c > 0) ? FIELD_RES_C / 2 + (FIELD_RES_C % 2) : 0,
    };

    STALLOC(struct tile_desc, init_frontier, rdim * cdim);
    size_t ninit = field_enemies_initial_frontier(&target, priv, base, rdim, cdim,
        layer, ctx, init_frontier, rdim * cdim);

    for(int i = 0; i < ninit; i++) {

        struct tile_desc curr = init_frontier[i];

        int dr, dc;
        M_Tile_Distance(res, &base, &curr, &dr, &dc);
        assert(dr >= 0 && dr < rdim);
        assert(dc >= 0 && dc < cdim);

        pq_td_push(&frontier, 0.0f, curr); 
        integration_field[dr * rdim + dc] = 0.0f;
    }

    inout_flow->target = (struct field_target){
        .type = TARGET_ENEMIES,
        .enemies = target
    };

    const int roff = (chunk_coord.r > 0) ? FIELD_RES_R / 2 + (FIELD_RES_R % 2) : 0;
    const int coff = (chunk_coord.c > 0) ? FIELD_RES_C / 2 + (FIELD_RES_C % 2) : 0;

    struct region region = (struct region){base, rdim, cdim};
    if(field_build_integration_region(&frontier, priv, layer, 0,
        region, integration_field, NULL, NULL)) {
        field_build_flow_region(rdim, cdim, roff, coff, integration_field, inout_flow);
    }
    field_mark_goals(inout_flow, res, base, init_frontier, ninit, roff, coff);

    STFREE(integration_field);
    STFREE(init_frontier);
    pq_td_destroy(&frontier);
}

/* Update the field to guide towards the nearest possible tile which is 
 * adjacent to one of the tiles occupied by the specified entity.
 */
static void field_update_entity(
    struct coord              chunk_coord, 
    const struct nav_private *priv, 
    enum nav_layer            layer, 
    struct entity_desc        target, 
    struct nav_unit_query_ctx *ctx,
    struct flow_field         *inout_flow)
{
    /* Higher-priority tasks are not kept waiting for a worker by many fields in a row */
    Sched_TryYield();

    struct map_resolution res;
    N_GetResolution(priv, &res);

    pq_td_t frontier;
    pq_td_init(&frontier);

    const int rdim = (priv->height > 1) ? FIELD_RES_R * 2 + (FIELD_RES_R % 2) : FIELD_RES_R;
    const int cdim = (priv->width  > 1) ? FIELD_RES_C * 2 + (FIELD_RES_C % 2) : FIELD_RES_C;

    STALLOC(float, integration_field, rdim * cdim);
    for(int r = 0; r < rdim; r++) {
    for(int c = 0; c < cdim; c++) {
        integration_field[r * rdim + c] = INFINITY;
    }}

    struct tile_desc base = (struct tile_desc){
        .chunk_r = (chunk_coord.r > 0) ? chunk_coord.r - 1 : chunk_coord.r,
        .chunk_c = (chunk_coord.c > 0) ? chunk_coord.c - 1 : chunk_coord.c,
        .tile_r  = (chunk_coord.r > 0) ? FIELD_RES_R / 2 + (FIELD_RES_R % 2) : 0,
        .tile_c  = (chunk_coord.c > 0) ? FIELD_RES_C / 2 + (FIELD_RES_C % 2) : 0,
    };

    STALLOC(struct tile_desc, init_frontier, rdim * cdim);
    size_t ninit = field_entity_initial_frontier(&target, priv, base, rdim, cdim,
        layer, ctx, init_frontier, rdim * cdim);

    for(int i = 0; i < ninit; i++) {

        struct tile_desc curr = init_frontier[i];

        int dr, dc;
        M_Tile_Distance(res, &base, &curr, &dr, &dc);
        assert(dr >= 0 && dr < rdim);
        assert(dc >= 0 && dc < cdim);

        pq_td_push(&frontier, 0.0f, curr); 
        integration_field[dr * rdim + dc] = 0.0f;
    }

    struct entity_desc stored = target;
    stored.built_pos = ent_pos_xz(target.target, ctx);
    stored.age = 0;
    inout_flow->target = (struct field_target){
        .type = TARGET_ENTITY,
        .ent = stored
    };

    const int roff = (chunk_coord.r > 0) ? FIELD_RES_R / 2 + (FIELD_RES_R % 2) : 0;
    const int coff = (chunk_coord.c > 0) ? FIELD_RES_C / 2 + (FIELD_RES_C % 2) : 0;

    struct region region = (struct region){base, rdim, cdim};
    if(field_build_integration_region(&frontier, priv, layer, 0, region, integration_field, NULL, NULL)) {
        field_build_flow_region(rdim, cdim, roff, coff, integration_field, inout_flow);
    }
    field_mark_goals(inout_flow, res, base, init_frontier, ninit, roff, coff);

    STFREE(integration_field);
    STFREE(init_frontier);
    pq_td_destroy(&frontier);
}

/* The cost-zero frontier for a zone field: the open (passable, unoccupied)
 * tiles within 'radius' of the centre, reached from the centre through other
 * open tiles. Flooding only through open tiles keeps the seeds a single
 * connected component, so a static obstacle can't seed an unreachable pocket
 * behind it.
 */
static size_t field_zone_initial_frontier(
    const struct zone_desc    *zone,
    const struct nav_private  *priv,
    struct tile_desc           base,
    int                        rdim,
    int                        cdim,
    enum nav_layer             layer,
    struct tile_desc          *out,
    size_t                     maxout)
{
    assert(Sched_UsingBigStack());

    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct region region = (struct region){base, rdim, cdim};
    struct tile_desc centre = zone->centre;

    /* Start the flood from the centre. A neighbouring chunk whose padded build
     * region does not even contain the centre cannot hold part of a footprint grown
     * from it, so it yields no seeds; otherwise its flood would start at a clamped
     * edge and seed tiles unrelated to the goal.
     */
    int cdr, cdc;
    M_Tile_Distance(res, &base, &centre, &cdr, &cdc);
    if(cdr < 0 || cdr >= rdim || cdc < 0 || cdc >= cdim)
        return 0;
    struct tile_desc centre_tile = base;
    M_Tile_RelativeDesc(res, &centre_tile, cdc, cdr);

    pq_td_t frontier;
    pq_td_init(&frontier);

    STALLOC(bool, visited, rdim * cdim);
    memset(visited, 0, sizeof(bool) * rdim * cdim);

    const struct coord deltas[] = {
        { 0, -1}, { 0, +1}, {-1,  0}, {+1,  0},
        {-1, -1}, {-1, +1}, {+1, -1}, {+1, +1},
    };

    /* Snap to the single nearest open tile, stepping through blockers from an occupied or
     * walled centre (settling units may have filled the goal, or the goal may be on a
     * blocker). Committing to one open seed keeps the footprint on one side of a wall;
     * seeding every open tile the step-through reaches would straddle it.
     */
    visited[cdr * rdim + cdc] = true;
    pq_td_push(&frontier, 0.0f, centre_tile);
    struct tile_desc start;
    bool have_start = false;
    while(pq_size(&frontier) > 0) {

        struct tile_desc curr;
        pq_td_pop(&frontier, &curr);

        const struct nav_chunk *chunk =
            &priv->chunks[layer][IDX(curr.chunk_r, priv->width, curr.chunk_c)];
        if(field_tile_passable(chunk, (struct coord){curr.tile_r, curr.tile_c})) {
            start = curr;
            have_start = true;
            break;
        }

        for(int i = 0; i < ARR_SIZE(deltas); i++) {

            struct tile_desc neighb = curr;
            if(!M_Tile_RelativeDesc(res, &neighb, deltas[i].c, deltas[i].r))
                continue;
            if(tile_outside_region(res, region, neighb))
                continue;

            int dr, dc;
            M_Tile_Distance(res, &base, &neighb, &dr, &dc);
            if(visited[dr * rdim + dc])
                continue;
            visited[dr * rdim + dc] = true;

            int ndr, ndc;
            M_Tile_Distance(res, &centre, &neighb, &ndr, &ndc);
            pq_td_push(&frontier, (float)(ndr * ndr + ndc * ndc), neighb);
        }
    }

    if(!have_start) {
        STFREE(visited);
        pq_td_destroy(&frontier);
        return 0;
    }

    /* Flood the connected open footprint from that single seed, best-first by distance
     * from the centre and open-only, so it bends around a wall but never crosses one.
     */
    pq_td_clear(&frontier);
    memset(visited, 0, sizeof(bool) * rdim * cdim);
    int sdr, sdc;
    M_Tile_Distance(res, &base, &start, &sdr, &sdc);
    visited[sdr * rdim + sdc] = true;
    pq_td_push(&frontier, 0.0f, start);

    size_t ret = 0;
    while(pq_size(&frontier) > 0 && ret < maxout) {

        struct tile_desc curr;
        pq_td_pop(&frontier, &curr);

        const struct nav_chunk *chunk =
            &priv->chunks[layer][IDX(curr.chunk_r, priv->width, curr.chunk_c)];
        if(field_tile_passable(chunk, (struct coord){curr.tile_r, curr.tile_c}))
            out[ret++] = curr;

        for(int i = 0; i < ARR_SIZE(deltas); i++) {

            struct tile_desc neighb = curr;
            if(!M_Tile_RelativeDesc(res, &neighb, deltas[i].c, deltas[i].r))
                continue;
            if(tile_outside_region(res, region, neighb))
                continue;

            int dr, dc;
            M_Tile_Distance(res, &base, &neighb, &dr, &dc);
            if(visited[dr * rdim + dc])
                continue;
            visited[dr * rdim + dc] = true;

            const struct nav_chunk *nchunk =
                &priv->chunks[layer][IDX(neighb.chunk_r, priv->width, neighb.chunk_c)];
            if(!field_tile_passable(nchunk, (struct coord){neighb.tile_r, neighb.tile_c}))
                continue;

            int ndr, ndc;
            M_Tile_Distance(res, &centre, &neighb, &ndr, &ndc);
            pq_td_push(&frontier, (float)(ndr * ndr + ndc * ndc), neighb);
        }
    }

    STFREE(visited);
    pq_td_destroy(&frontier);
    return ret;
}

static void field_update_zone(
    struct coord              chunk_coord,
    const struct nav_private *priv,
    enum nav_layer            layer,
    struct zone_desc          target,
    struct flow_field         *inout_flow)
{
    /* Higher-priority tasks are not kept waiting for a worker by many fields in a row */
    Sched_TryYield();

    struct map_resolution res;
    N_GetResolution(priv, &res);

    pq_td_t frontier;
    pq_td_init(&frontier);

    const int rdim = (priv->height > 1) ? FIELD_RES_R * 2 + (FIELD_RES_R % 2) : FIELD_RES_R;
    const int cdim = (priv->width  > 1) ? FIELD_RES_C * 2 + (FIELD_RES_C % 2) : FIELD_RES_C;

    STALLOC(float, integration_field, rdim * cdim);
    for(int r = 0; r < rdim; r++) {
    for(int c = 0; c < cdim; c++) {
        integration_field[r * rdim + c] = INFINITY;
    }}

    struct tile_desc base = (struct tile_desc){
        .chunk_r = (chunk_coord.r > 0) ? chunk_coord.r - 1 : chunk_coord.r,
        .chunk_c = (chunk_coord.c > 0) ? chunk_coord.c - 1 : chunk_coord.c,
        .tile_r  = (chunk_coord.r > 0) ? FIELD_RES_R / 2 + (FIELD_RES_R % 2) : 0,
        .tile_c  = (chunk_coord.c > 0) ? FIELD_RES_C / 2 + (FIELD_RES_C % 2) : 0,
    };

    /* Collect a constant tile budget (the ideal disc's area) rather than radius-clipping,
     * so a wall cutting the disc reshapes the footprint into adjoining open space instead
     * of shrinking it. Matches the movement-side slot flood (arrival_region_area). */
    size_t budget = (size_t)(M_PI * target.radius * target.radius + 0.5);
    if(budget > (size_t)(rdim * cdim))
        budget = rdim * cdim;

    STALLOC(struct tile_desc, init_frontier, rdim * cdim);
    size_t ninit = field_zone_initial_frontier(&target, priv, base, rdim, cdim,
        layer, init_frontier, budget);

    for(int i = 0; i < ninit; i++) {

        struct tile_desc curr = init_frontier[i];

        int dr, dc;
        M_Tile_Distance(res, &base, &curr, &dr, &dc);
        assert(dr >= 0 && dr < rdim);
        assert(dc >= 0 && dc < cdim);

        pq_td_push(&frontier, 0.0f, curr);
        integration_field[dr * rdim + dc] = 0.0f;
    }

    inout_flow->target = (struct field_target){
        .type = TARGET_ZONE,
        .zone = target
    };

    const int roff = (chunk_coord.r > 0) ? FIELD_RES_R / 2 + (FIELD_RES_R % 2) : 0;
    const int coff = (chunk_coord.c > 0) ? FIELD_RES_C / 2 + (FIELD_RES_C % 2) : 0;

    struct region region = (struct region){base, rdim, cdim};
    if(field_build_integration_region(&frontier, priv, layer, 0, region, integration_field, NULL, NULL)) {
        field_build_flow_region(rdim, cdim, roff, coff, integration_field, inout_flow);
    }

    STFREE(integration_field);
    STFREE(init_frontier);
    pq_td_destroy(&frontier);
}

static struct region clamped_region(struct nav_private *priv, size_t rdim, size_t cdim,
                                    struct tile_desc center)
{
    /* Find the clamped base of the field */
    struct map_resolution res;
    N_GetResolution(priv, &res);

    bool exists;
    struct tile_desc base, baser = center, basec = center;
    exists = M_Tile_RelativeDesc(res, &baser, 0, -(rdim / 2));
    if(!exists) {
        base.chunk_r = 0;
        base.tile_r = 0;
    }else{
        base.chunk_r = baser.chunk_r;
        base.tile_r = baser.tile_r;
    }

    exists = M_Tile_RelativeDesc(res, &basec, -(cdim / 2), 0);
    if(!exists) {
        base.chunk_c = 0;
        base.tile_c = 0;
    }else{
        base.chunk_c = basec.chunk_c;
        base.tile_c = basec.tile_c;
    }

    struct tile_desc end, endr = center, endc = center;
    exists = M_Tile_RelativeDesc(res, &endr, 0, (rdim / 2));
    if(!exists) {
        end.chunk_r = res.chunk_h - 1;
        end.tile_r = res.tile_h - 1;
    }else{
        end.chunk_r = endr.chunk_r;
        end.tile_r  = endr.tile_r;
    }

    exists = M_Tile_RelativeDesc(res, &endc, (cdim / 2), 0);
    if(!exists) {
        end.chunk_c = res.chunk_w - 1;
        end.tile_c = res.tile_h - 1;
    }else{
        end.chunk_c = endc.chunk_c;
        end.tile_c = endc.tile_c;
    }

    int dr, dc;
    M_Tile_Distance(res, &base, &end, &dr, &dc);

    return (struct region){
        .base = base, 
        .r = dr, 
        .c = dc
    };
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

ff_id_t N_FlowFieldID(struct coord chunk, struct field_target target, enum nav_layer layer)
{
    if(target.type == TARGET_PORTAL) {

        return (((uint64_t)layer)                          << 60)
             | (((uint64_t)target.roads)                   << 59)
             | (((uint64_t)target.type)                    << 56)
             | (((uint64_t)target.pd.ahead >> 4)           << 52)
             | (((uint64_t)target.pd.next_iid & 0xf)       << 48)
             | (((uint64_t)target.pd.ahead & 0xf)          << 44)
             | (((uint64_t)target.pd.port_iid & 0xf)       << 40)
             | (((uint64_t)target.pd.port->endpoints[0].r) << 34)
             | (((uint64_t)target.pd.port->endpoints[0].c) << 28)
             | (((uint64_t)target.pd.port->endpoints[1].r) << 22)
             | (((uint64_t)target.pd.port->endpoints[1].c) << 16)
             | (((uint64_t)chunk.r)                        <<  8)
             | (((uint64_t)chunk.c)                        <<  0);

    }else if(target.type == TARGET_TILE) {

        return (((uint64_t)layer)                          << 60)
             | (((uint64_t)target.roads)                   << 59)
             | (((uint64_t)target.type)                    << 56)
             | (((uint64_t)target.tile.r)                  << 24)
             | (((uint64_t)target.tile.c)                  << 16)
             | (((uint64_t)chunk.r)                        <<  8)
             | (((uint64_t)chunk.c)                        <<  0);

    }else if(target.type == TARGET_ENEMIES) {

        return (((uint64_t)layer)                          << 60)
             | (((uint64_t)target.type)                    << 56)
             | (((uint64_t)target.enemies.range)           << 32)
             | (((uint64_t)target.enemies.faction_id)      << 24)
             | (((uint64_t)chunk.r)                        <<  8)
             | (((uint64_t)chunk.c)                        <<  0);

    }else if(target.type == TARGET_ENTITY) {
    
        return (((uint64_t)layer)                          << 60)
             | (((uint64_t)target.type)                    << 56)
             | (((uint64_t)!!target.ent.footprint)         << 55)
             | (((uint64_t)target.ent.target)              << 24)
             | (((uint64_t)(uint8_t)(target.ent.range / 4.0f)) << 16)
             | (((uint64_t)chunk.r)                        <<  8)
             | (((uint64_t)chunk.c)                        <<  0);

    }else if(target.type == TARGET_ZONE) {

        return (((uint64_t)layer)                              << 60)
             | (((uint64_t)target.type)                        << 56)
             | (((uint64_t)(target.zone.radius        & 0xff)) << 44)
             | (((uint64_t)(target.zone.centre.tile_c  & 0x3f)) << 38)
             | (((uint64_t)(target.zone.centre.tile_r  & 0x3f)) << 32)
             | (((uint64_t)(target.zone.centre.chunk_c & 0xff)) << 24)
             | (((uint64_t)(target.zone.centre.chunk_r & 0xff)) << 16)
             | (((uint64_t)chunk.r)                            <<  8)
             | (((uint64_t)chunk.c)                            <<  0);

    }else {
        assert(0);
        return 0;
    }
}

enum nav_layer N_FlowFieldLayer(ff_id_t id)
{
    return (id >> 60);
}

int N_FlowFieldTargetType(ff_id_t id)
{
    return (id >> 56) & 0x7;
}

void N_FlowFieldInit(struct coord chunk_coord, struct flow_field *out)
{
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        out->field[r][c].dir_idx = FD_NONE;
    }}
    out->chunk = chunk_coord;
    out->patched = 0;
}

void N_FlowFieldUpdate(
    struct coord               chunk_coord, 
    const struct nav_private  *priv, 
    int                        faction_id,
    enum nav_layer             layer, 
    struct field_target        target, 
    const struct crowd_chunk  *crowd,
    struct nav_unit_query_ctx *ctx,
    struct flow_field         *inout_flow)
{
    PERF_ENTER();
    if(target.type == TARGET_ENEMIES) {
        field_update_enemies(chunk_coord, priv, layer, target.enemies, ctx, inout_flow);
        PERF_RETURN_VOID();
    }

    if(target.type == TARGET_ENTITY) {
        field_update_entity(chunk_coord, priv, layer, target.ent, ctx, inout_flow);
        PERF_RETURN_VOID();
    }

    if(target.type == TARGET_ZONE) {
        field_update_zone(chunk_coord, priv, layer, target.zone, inout_flow);
        PERF_RETURN_VOID();
    }

    const struct nav_chunk *chunk = &priv->chunks[layer][IDX(chunk_coord.r, priv->width, chunk_coord.c)];
    pq_coord_t frontier;
    pq_coord_init(&frontier);

    float integration_field[FIELD_RES_R][FIELD_RES_C];
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {
        integration_field[r][c] = INFINITY;
    }}

    uint16_t soft_mask = field_soft_mask(faction_id, enemies_for_faction(faction_id, ctx));
    if(target.type == TARGET_TILE) {
        soft_mask = field_soft_mask_for_goal(chunk, target.tile, soft_mask);
    }

    struct coord init_frontier[FIELD_RES_R * FIELD_RES_C];
    size_t ninit = field_initial_frontier(layer, target, chunk, priv, false, faction_id,
        ctx, init_frontier, ARR_SIZE(init_frontier));

    /* An empty frontier means the goal is occupied rather than unreachable.
     * Seed it anyway so the surrounding tiles guide units to the ring around
     * it, instead of leaving the whole field void. Ground set aside around
     * the goal would seal the seed in, so it is crossed.
     */
    if(!ninit) {
        ninit = field_initial_frontier(layer, target, chunk, priv, true, faction_id,
            ctx, init_frontier, ARR_SIZE(init_frontier));
        soft_mask = 0;
    }

    /* A crowd does better over the whole width of the border than all at its best spot */
    const bool looks_ahead = (target.type == TARGET_PORTAL && target.pd.ahead != PORTAL_AHEAD_NONE && !crowd);
    float costs[FIELD_RES_R + FIELD_RES_C];
    float seeds[FIELD_RES_R][FIELD_RES_C];
    if(looks_ahead) {
        assert(ninit <= ARR_SIZE(costs));
        ninit = field_seeds_ahead(priv, layer, &target.pd, target.roads, ninit, init_frontier, costs);
        memcpy(seeds, integration_field, sizeof(seeds));
    }
    for(int i = 0; i < ninit; i++) {

        struct coord curr = init_frontier[i];
        float cost = looks_ahead ? costs[i] : 0.0f;
        if(looks_ahead) {
            seeds[curr.r][curr.c] = cost;
        }
        pq_coord_push(&frontier, cost, curr);
        integration_field[curr.r][curr.c] = cost;
    }

    inout_flow->target = target;
    field_build_integration(&frontier, chunk, target.roads, faction_id, soft_mask, crowd, ctx,
        integration_field);
    if(looks_ahead) {
        field_build_flow_over(integration_field, seeds, field_portal_dir(priv, layer, target.pd.port), inout_flow);
        pq_coord_destroy(&frontier);
        PERF_RETURN_VOID();
    }
    field_build_flow(integration_field, inout_flow);
    field_fixup(priv, layer, target, integration_field, inout_flow, chunk);

    pq_coord_destroy(&frontier);
    PERF_RETURN_VOID();
}

/* The tiles of the island nearest the entity, for a chunk that holds none of
 * its tiles: the field then leads to the side of the chunk facing it */
static size_t field_entity_nearest_island_tiles(
    const struct nav_private  *priv,
    const struct nav_chunk    *chunk,
    struct coord               chunk_coord,
    const struct entity_desc  *ent,
    uint16_t                   local_iid,
    struct nav_unit_query_ctx *ctx,
    struct coord              *out,
    size_t                     maxout)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);
    vec2_t target = ent_pos_xz(ent->target, ctx);

    float dists[FIELD_RES_R][FIELD_RES_C];
    float min_dist = INFINITY;
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        dists[r][c] = INFINITY;
        if(chunk->local_islands[r][c] != local_iid)
            continue;
        struct tile_desc td = (struct tile_desc){chunk_coord.r, chunk_coord.c, r, c};
        struct box bounds = M_Tile_Bounds(res, ent->map_pos, td);
        vec2_t centre = (vec2_t){
            bounds.x - bounds.width / 2.0f,
            bounds.z + bounds.height / 2.0f
        };
        vec2_t delta;
        PFM_Vec2_Sub(&target, &centre, &delta);
        dists[r][c] = PFM_Vec2_Len(&delta);
        min_dist = MIN(min_dist, dists[r][c]);
    }}

    size_t ret = 0;
    float band = min_dist + res.field_w / 2.0f;
    for(int r = 0; r < FIELD_RES_R && ret < maxout; r++) {
    for(int c = 0; c < FIELD_RES_C && ret < maxout; c++) {
        if(dists[r][c] <= band) {
            out[ret++] = (struct coord){r, c};
        }
    }}
    return ret;
}

void N_FlowFieldUpdateIslandToNearest(
    uint16_t                   local_iid,
    const struct nav_private  *priv,
    enum nav_layer             layer,
    int                        faction_id,
    struct nav_unit_query_ctx *ctx,
    struct flow_field         *inout_flow)
{
    struct coord chunk_coord = inout_flow->chunk;
    const struct nav_chunk *chunk = &priv->chunks[layer][IDX(chunk_coord.r, priv->width, chunk_coord.c)];

    struct tile_desc base = (struct tile_desc){
        .chunk_r = chunk_coord.r,
        .chunk_c = chunk_coord.c,
        .tile_r  = 0,
        .tile_c  = 0,
    };

    pq_coord_t frontier;
    pq_coord_init(&frontier);

    struct coord init_frontier[FIELD_RES_R * FIELD_RES_C];
    size_t ninit = 0;
    uint16_t soft_mask = field_soft_mask(faction_id, enemies_for_faction(faction_id, ctx));

    if(inout_flow->target.type == TARGET_ENEMIES) {

        struct tile_desc enemies_init_frontier[FIELD_RES_R * FIELD_RES_C];
        size_t ntds = field_enemies_initial_frontier(&inout_flow->target.enemies, priv, base,
            FIELD_RES_R, FIELD_RES_C, layer, ctx, enemies_init_frontier, ARR_SIZE(enemies_init_frontier));
        for(int i = 0; i < ntds; i++) {
            init_frontier[ninit++] = (struct coord){
                enemies_init_frontier[i].tile_r,
                enemies_init_frontier[i].tile_c,
            };
        }
        assert(ninit == ntds);

    }else if(inout_flow->target.type == TARGET_ENTITY) {

        struct tile_desc entity_init_frontier[FIELD_RES_R * FIELD_RES_C];
        size_t ntds = field_entity_initial_frontier(&inout_flow->target.ent, priv, base,
            FIELD_RES_R, FIELD_RES_C, layer, ctx, entity_init_frontier, ARR_SIZE(entity_init_frontier));
        for(int i = 0; i < ntds; i++) {
            init_frontier[ninit++] = (struct coord){
                entity_init_frontier[i].tile_r,
                entity_init_frontier[i].tile_c,
            };
        }
        assert(ninit == ntds);
        if(!ninit) {
            ninit = field_entity_nearest_island_tiles(priv, chunk, chunk_coord,
                &inout_flow->target.ent, local_iid, ctx, init_frontier, ARR_SIZE(init_frontier));
        }

    }else{
        if(inout_flow->target.type == TARGET_TILE) {
            soft_mask = field_soft_mask_for_goal(chunk, inout_flow->target.tile, soft_mask);
        }
        ninit = field_initial_frontier(layer, inout_flow->target, chunk, priv, false, faction_id,
            ctx, init_frontier, ARR_SIZE(init_frontier));
        /* If there were no tiles in the initial frontier, that means the target
         * was completely blocked off.
         */
        if(!ninit) {
            ninit = field_initial_frontier(layer, inout_flow->target, chunk, priv, true, faction_id,
                ctx, init_frontier, ARR_SIZE(init_frontier));
            soft_mask = 0;
        }
    }

    /* The new frontier can have some duplicate coordinates. */
    int min_mh_dist = INT_MAX;
    struct coord new_init_frontier[FIELD_RES_R * FIELD_RES_C];
    size_t new_ninit = 0;

    for(int i = 0; i < ninit; i++) {

        struct coord curr = init_frontier[i];
        uint16_t curr_giid = chunk->islands[curr.r][curr.c];
        uint16_t curr_liid = chunk->local_islands[curr.r][curr.c];

        /* In case any part of the frontier has tiles matching the desired local ID,
         * then only include those tiles. This means at least some part of the frontier
         * is reachable from the specified island.
         */
        if(curr_liid == local_iid) {
            if(min_mh_dist > 0)
                new_ninit = 0;
            min_mh_dist = 0;
            new_init_frontier[new_ninit++] = curr;
            continue;
        }

        struct coord tmp[FIELD_RES_R * FIELD_RES_C];
        int nextra = field_closest_tiles_local(chunk, chunk_coord, curr, local_iid, curr_giid,
            tmp, ARR_SIZE(tmp) - new_ninit);
        if(!nextra)
            continue;

        int mh_dist = manhattan_dist(tmp[0], curr);
        if(mh_dist < min_mh_dist) {
            min_mh_dist = mh_dist;
            new_ninit = 0;
        }

        if(mh_dist > min_mh_dist)
            continue;

        memcpy(new_init_frontier + new_ninit, tmp, nextra * sizeof(struct coord));
        new_ninit += nextra;
    }

    float integration_field[FIELD_RES_R][FIELD_RES_C];
    for(int r = 0; r < FIELD_RES_R; r++)
        for(int c = 0; c < FIELD_RES_C; c++)
            integration_field[r][c] = INFINITY;

    for(int i = 0; i < new_ninit; i++) {

        struct coord curr = new_init_frontier[i];
        pq_coord_push(&frontier, 0.0f, curr);
        integration_field[curr.r][curr.c] = 0.0f;
    }

    field_build_integration(&frontier, chunk, inout_flow->target.roads, faction_id, soft_mask, NULL, ctx,
        integration_field);
    field_build_flow(integration_field, inout_flow);
    field_fixup(priv, layer, inout_flow->target, integration_field, inout_flow, chunk);

    pq_coord_destroy(&frontier);
}

void N_LOSFieldCreate(
    dest_id_t                  id, 
    struct coord               chunk_coord, 
    struct tile_desc           target,
    const struct nav_private  *priv, 
    vec3_t                     map_pos, 
    struct nav_unit_query_ctx *ctx,
    struct LOS_field          *out_los, 
    const struct LOS_field    *prev_los)
{
    int faction_id = N_DestFactionID(id);
    out_los->chunk = chunk_coord;
    memset(out_los->field, 0x00, sizeof(out_los->field));

    pq_coord_t frontier;
    pq_coord_init(&frontier);
    /* O(1) membership test for the frontier; the priority-queue linear scan
     * made the flood quadratic.
     */
    bool in_frontier[FIELD_RES_R][FIELD_RES_C];
    memset(in_frontier, 0, sizeof(in_frontier));
    const struct nav_chunk *chunk = &priv->chunks[N_DestLayer(id)]
                                                 [chunk_coord.r * priv->width + chunk_coord.c];

    float integration_field[FIELD_RES_R][FIELD_RES_C];
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {
        integration_field[r][c] = INFINITY; 
    }}

    /* Case 1: LOS for the destination chunk */
    if(chunk_coord.r == target.chunk_r && chunk_coord.c == target.chunk_c) {

        pq_coord_push(&frontier, 0.0f, (struct coord){target.tile_r, target.tile_c});
        in_frontier[target.tile_r][target.tile_c] = true;
        integration_field[target.tile_r][target.tile_c] = 0.0f;
        assert(NULL == prev_los);

    /* Case 2: LOS for a chunk other than the destination chunk 
     * In this case, carry over the 'visible' and 'wavefront blocked' flags from 
     * the shared edge with the previous chunk. Then treat each tile with the 
     * 'wavefront blocked' flag as a LOS corner. This will make the LOS seamless
     * accross chunk borders. */
    }else{

        assert(prev_los);
        /* A road may well be a cheaper way on than the straight line, so units
         * crossing a chunk with roads follow the flow field there instead. */
        if(chunk->nroad > 0 && N_DestUsesRoads(id)) {
            pq_coord_destroy(&frontier);
            return;
        }

        bool horizontal = {0};
        int curr_edge_idx = {0};
        int prev_edge_idx = {0};

        if(prev_los->chunk.r < chunk_coord.r) {

            horizontal = false;
            curr_edge_idx = 0;
            prev_edge_idx = FIELD_RES_R-1;

        }else if(prev_los->chunk.r > chunk_coord.r) {

            horizontal = false;
            curr_edge_idx = FIELD_RES_R-1;
            prev_edge_idx = 0;

        }else if(prev_los->chunk.c < chunk_coord.c) {

            horizontal = true;
            curr_edge_idx = 0;
            prev_edge_idx = FIELD_RES_C-1;

        }else if(prev_los->chunk.c > chunk_coord.c) {

            horizontal = true;
            curr_edge_idx = FIELD_RES_C-1;
            prev_edge_idx = 0;

        }else{
            assert(0);
        }

        if(horizontal) {

            for(int r = 0; r < FIELD_RES_R; r++) {

                out_los->field[r][curr_edge_idx] = prev_los->field[r][prev_edge_idx];
                if(out_los->field[r][curr_edge_idx].wavefront_blocked) {

                    struct tile_desc src_desc = (struct tile_desc) {
                        chunk_coord.r, chunk_coord.c, 
                        r, curr_edge_idx
                    };
                    field_create_wavefront_blocked_line(target, src_desc, priv, map_pos, out_los);
                }
                if(out_los->field[r][curr_edge_idx].visible) {

                    pq_coord_push(&frontier, 0.0f, (struct coord){r, curr_edge_idx});
                    in_frontier[r][curr_edge_idx] = true;
                    integration_field[r][curr_edge_idx] = 0.0f;
                }
            }
        }else{
        
            for(int c = 0; c < FIELD_RES_C; c++) {

                out_los->field[curr_edge_idx][c] = prev_los->field[prev_edge_idx][c];
                if(out_los->field[curr_edge_idx][c].wavefront_blocked) {

                    struct tile_desc src_desc = (struct tile_desc) {
                        chunk_coord.r, chunk_coord.c, 
                        curr_edge_idx, c
                    };
                    field_create_wavefront_blocked_line(target, src_desc, priv, map_pos, out_los);
                }
                if(out_los->field[curr_edge_idx][c].visible) {

                    pq_coord_push(&frontier, 0.0f, (struct coord){curr_edge_idx, c});
                    in_frontier[curr_edge_idx][c] = true;
                    integration_field[curr_edge_idx][c] = 0.0f; 
                }
            }
        }
    }

    uint16_t enemies = 0;
    if(faction_id != FACTION_ID_NONE) {
        enemies = enemy_faction_from(faction_id, ctx);
    }
    const struct nav_chunk *goal_chunk = &priv->chunks[N_DestLayer(id)]
                                                      [target.chunk_r * priv->width + target.chunk_c];
    uint16_t soft_mask = field_soft_mask_for_goal(goal_chunk, (struct coord){target.tile_r, target.tile_c},
        field_soft_mask(faction_id, enemies));

    /* With roads in the destination's chunk, only the last stretch is walked
     * in a straight line: farther out a road may be the cheaper way. */
    bool near_only = (chunk->nroad > 0 && N_DestUsesRoads(id));
    const int near_r2 = LOS_ROAD_RADIUS * LOS_ROAD_RADIUS;

    while(pq_size(&frontier) > 0) {

        struct coord curr;
        pq_coord_pop(&frontier, &curr);
        in_frontier[curr.r][curr.c] = false;

        struct coord neighbours[8];
        uint8_t neighbour_costs[8];
        int num_neighbours = field_neighbours_grid_los(chunk, out_los, faction_id,
            curr, enemies, soft_mask, neighbours, neighbour_costs);

        for(int i = 0; i < num_neighbours; i++) {

            int nr = neighbours[i].r, nc = neighbours[i].c;
            if(neighbour_costs[i] > 1) {
                
                if(!field_is_los_corner(neighbours[i], chunk->cost_base, chunk->blockers,
                                        chunk->soft_blocks, soft_mask))
                    continue;

                struct tile_desc src_desc = (struct tile_desc) {
                    .chunk_r = chunk_coord.r,
                    .chunk_c = chunk_coord.c,
                    .tile_r = neighbours[i].r,
                    .tile_c = neighbours[i].c
                };
                field_create_wavefront_blocked_line(target, src_desc, priv, map_pos, out_los);
            }else{

                if(near_only) {
                    int dr = nr - target.tile_r, dc = nc - target.tile_c;
                    if(dr * dr + dc * dc > near_r2)
                        continue;
                }

                float new_cost = integration_field[curr.r][curr.c] + 1;
                out_los->field[nr][nc].visible = 1;

                if(new_cost < integration_field[neighbours[i].r][neighbours[i].c]) {

                    integration_field[nr][nc] = new_cost;
                    if(!in_frontier[nr][nc]) {
                        pq_coord_push(&frontier, new_cost, neighbours[i]);
                        in_frontier[nr][nc] = true;
                    }
                }
            }
        }
    }
    pq_coord_destroy(&frontier);

    /* Add a single tile-wide padding of invisible tiles around the wavefront. This is 
     * because we want to be conservative and not mark any tiles visible from which we
     * can't raycast to the destination point from any point within the tile without 
     * the ray going over impassable terrain. This is a nice property for the movement
     * code. */
    field_pad_wavefront(out_los);
}

enum flow_dir N_FlowFieldEscapeDir(struct coord start, const struct flow_field *ff)
{
    /* Prefer the smallest Euclidean distance among the tiles the BFS reaches: a
     * chebyshev BFS scores a diagonal step like a cardinal one and breaks ties
     * toward the first-enumerated neighbour, leaning a packed formation diagonally. */
    static const struct coord neighb[8] = {
        {-1, -1}, {-1, 0}, {-1, 1}, {0, -1}, {0, 1}, {1, -1}, {1, 0}, {1, 1}
    };
    static const enum flow_dir neighb_dir[8] = {
        FD_NW, FD_N, FD_NE, FD_W, FD_E, FD_SW, FD_S, FD_SE
    };

    struct bfs_node{ struct coord tile; enum flow_dir first; int ring; };
    bool visited[FIELD_RES_R * FIELD_RES_C] = {0};
    struct bfs_node queue[FIELD_RES_R * FIELD_RES_C];
    size_t head = 0, tail = 0;

    visited[start.r * FIELD_RES_C + start.c] = true;
    for(int i = 0; i < 8; i++) {
        int nr = start.r + neighb[i].r, nc = start.c + neighb[i].c;
        if(nr < 0 || nr >= FIELD_RES_R || nc < 0 || nc >= FIELD_RES_C)
            continue;
        visited[nr * FIELD_RES_C + nc] = true;
        queue[tail++] = (struct bfs_node){ (struct coord){nr, nc}, neighb_dir[i], 1 };
    }

    int best_dist2 = INT_MAX;
    enum flow_dir best = FD_NONE;
    while(head < tail) {
        struct bfs_node node = queue[head++];
        /* Ring-ordered: once ring^2 exceeds the best distance, nothing farther is closer. */
        if((long)node.ring * node.ring > best_dist2)
            break;
        if(ff->field[node.tile.r][node.tile.c].dir_idx != FD_NONE) {
            int dr = node.tile.r - start.r, dc = node.tile.c - start.c;
            int dist2 = dr * dr + dc * dc;
            if(dist2 < best_dist2) {
                best_dist2 = dist2;
                best = node.first;
            }
            continue;
        }
        for(int i = 0; i < 8; i++) {
            int nr = node.tile.r + neighb[i].r, nc = node.tile.c + neighb[i].c;
            if(nr < 0 || nr >= FIELD_RES_R || nc < 0 || nc >= FIELD_RES_C)
                continue;
            if(visited[nr * FIELD_RES_C + nc])
                continue;
            visited[nr * FIELD_RES_C + nc] = true;
            queue[tail++] = (struct bfs_node){ (struct coord){nr, nc}, node.first, node.ring + 1 };
        }
    }
    return best;
}

/* How far each tile that does not flow is from the nearest one that does, over ground clear of
 * terrain and buildings, whoever stands on it. INFINITY where there is no such way; the tiles
 * that flow are at 0.
 */
static void field_walk_dist(const struct flow_field *ff, const struct nav_chunk *chunk,
                            float out_dist[FIELD_RES_R][FIELD_RES_C])
{
    enum{ CARDINAL = 5, DIAGONAL = 7, NBUCKETS = DIAGONAL + 1, UNREACHED = UINT16_MAX };
    enum{ NCELLS = FIELD_RES_R * FIELD_RES_C };

    bool open[FIELD_RES_R][FIELD_RES_C];
    uint16_t dist[FIELD_RES_R][FIELD_RES_C];
    /* A tile is listed again for each time it is come to by a shorter way, at most once a
     * neighbour, and only taken up at its shortest */
    struct{ uint16_t cell; int32_t next; }nodes[NCELLS * 9];
    int32_t head[NBUCKETS];
    size_t nnodes = 0, nlisted = 0;
    memset(head, 0xff, sizeof(head));

    for(int r = 0; r < FIELD_RES_R; r++)
    for(int c = 0; c < FIELD_RES_C; c++) {
        bool flows = (ff->field[r][c].dir_idx != FD_NONE);
        open[r][c] = flows || (!n_tile_walled(chunk, r, c) && !N_TileInSlit(chunk, r, c));
        dist[r][c] = flows ? 0 : UNREACHED;
        if(flows) {
            nodes[nnodes].cell = r * FIELD_RES_C + c;
            nodes[nnodes].next = head[0];
            head[0] = nnodes++;
            nlisted++;
        }
    }

    for(int d = 0; nlisted > 0; d++) {
        while(head[d % NBUCKETS] != -1) {

            int32_t node = head[d % NBUCKETS];
            head[d % NBUCKETS] = nodes[node].next;
            nlisted--;

            const int r = nodes[node].cell / FIELD_RES_C, c = nodes[node].cell % FIELD_RES_C;
            if(dist[r][c] != d)
                continue;

            for(int dr = -1; dr <= 1; dr++)
            for(int dc = -1; dc <= 1; dc++) {
                const int nr = r + dr, nc = c + dc;
                if(nr < 0 || nr >= FIELD_RES_R || nc < 0 || nc >= FIELD_RES_C || !open[nr][nc])
                    continue;
                if(dr && dc && (!open[r][nc] || !open[nr][c]))
                    continue;
                const int nd = d + ((dr && dc) ? DIAGONAL : CARDINAL);
                if(nd >= dist[nr][nc])
                    continue;
                assert(nnodes < ARR_SIZE(nodes));
                dist[nr][nc] = nd;
                nodes[nnodes].cell = nr * FIELD_RES_C + nc;
                nodes[nnodes].next = head[nd % NBUCKETS];
                head[nd % NBUCKETS] = nnodes++;
                nlisted++;
            }
        }
    }

    for(int r = 0; r < FIELD_RES_R; r++)
    for(int c = 0; c < FIELD_RES_C; c++)
        out_dist[r][c] = (dist[r][c] == UNREACHED) ? INFINITY : dist[r][c];
}

void N_FlowFieldPatchBlocked(struct flow_field *ff, const struct nav_chunk *chunk)
{
    /* Each blocked tile flows down the gradient (field_flow_dir) toward the nearest
     * flowing one: by the way a unit could walk there with no others about, or, where
     * the buildings leave none, by the octile distance across them, which a symmetric
     * two-pass chamfer finds without the diagonal lean a chebyshev BFS would give. A
     * tile a flowing neighbour flows into is a sink, left blocked so units settle on it. */
    static const struct coord neighb[8] = {
        {-1, -1}, {-1, 0}, {-1, 1}, {0, -1}, {0, 1}, {1, -1}, {1, 0}, {1, 1}
    };
    static const enum flow_dir toward_parent[8] = {
        FD_SE, FD_S, FD_SW, FD_E, FD_W, FD_NE, FD_N, FD_NW
    };
    const float diag = 1.41421356f;

    float dist[FIELD_RES_R][FIELD_RES_C];
    for(int r = 0; r < FIELD_RES_R; r++)
    for(int c = 0; c < FIELD_RES_C; c++)
        dist[r][c] = (ff->field[r][c].dir_idx != FD_NONE) ? 0.0f : INFINITY;

    for(int r = 0; r < FIELD_RES_R; r++)
    for(int c = 0; c < FIELD_RES_C; c++) {
        float d = dist[r][c];
        if(r > 0)                      d = MIN(d, dist[r-1][c] + 1.0f);
        if(r > 0 && c > 0)             d = MIN(d, dist[r-1][c-1] + diag);
        if(r > 0 && c < FIELD_RES_C-1) d = MIN(d, dist[r-1][c+1] + diag);
        if(c > 0)                      d = MIN(d, dist[r][c-1] + 1.0f);
        dist[r][c] = d;
    }
    for(int r = FIELD_RES_R-1; r >= 0; r--)
    for(int c = FIELD_RES_C-1; c >= 0; c--) {
        float d = dist[r][c];
        if(r < FIELD_RES_R-1)                      d = MIN(d, dist[r+1][c] + 1.0f);
        if(r < FIELD_RES_R-1 && c < FIELD_RES_C-1) d = MIN(d, dist[r+1][c+1] + diag);
        if(r < FIELD_RES_R-1 && c > 0)             d = MIN(d, dist[r+1][c-1] + diag);
        if(c < FIELD_RES_C-1)                      d = MIN(d, dist[r][c+1] + 1.0f);
        dist[r][c] = d;
    }

    /* Mark sinks from the original field, before any patched direction is written. */
    bool is_sink[FIELD_RES_R][FIELD_RES_C] = {0};
    for(int r = 0; r < FIELD_RES_R; r++)
    for(int c = 0; c < FIELD_RES_C; c++) {
        if(ff->field[r][c].dir_idx != FD_NONE)
            continue;
        for(int i = 0; i < 8; i++) {
            int nr = r + neighb[i].r, nc = c + neighb[i].c;
            if(nr < 0 || nr >= FIELD_RES_R || nc < 0 || nc >= FIELD_RES_C)
                continue;
            if(ff->field[nr][nc].dir_idx != FD_NONE
            && ff->field[nr][nc].dir_idx == toward_parent[i]) {
                is_sink[r][c] = true;
                break;
            }
        }
    }

    float walk[FIELD_RES_R][FIELD_RES_C];
    field_walk_dist(ff, chunk, walk);

    for(int r = 0; r < FIELD_RES_R; r++)
    for(int c = 0; c < FIELD_RES_C; c++) {
        if(ff->field[r][c].dir_idx != FD_NONE || is_sink[r][c] || dist[r][c] == INFINITY)
            continue;
        const float *by = (walk[r][c] < INFINITY) ? (const float*)walk : (const float*)dist;
        ff->field[r][c].dir_idx = field_flow_dir(FIELD_RES_R, FIELD_RES_C, by, (struct coord){r, c});
    }
    ff->patched = true;
}

vec2_t N_FlowDir(enum flow_dir dir)
{
    #define INV_SQRT2 (0.70710678f)
    static const vec2_t s_flow_dir_lookup[9] = {
        [FD_NONE] = {  0.0f,       0.0f      },
        [FD_NW]   = {  INV_SQRT2, -INV_SQRT2 },
        [FD_N]    = {  0.0f,      -1.0f      },
        [FD_NE]   = { -INV_SQRT2, -INV_SQRT2 },
        [FD_W]    = {  1.0f,       0.0f      },
        [FD_E]    = { -1.0f,       0.0f      },
        [FD_SW]   = {  INV_SQRT2,  INV_SQRT2 },
        [FD_S]    = {  0.0f,       1.0f      },
        [FD_SE]   = { -INV_SQRT2,  INV_SQRT2 },
    };
    #undef INV_SQRT2
    return s_flow_dir_lookup[dir];
}

/* The least corner of the field about the centre, which may lie outside the map. Clamped
 * to hold the target, to account for off-by-one errors due to rounding and binning.
 */
static struct tile_desc cell_field_base(struct map_resolution res, size_t rdim, size_t cdim,
                                        struct tile_desc target, struct tile_desc center)
{
    int base_abs_r = center.chunk_r * res.tile_h + center.tile_r - (int)(rdim / 2);
    int base_abs_c = center.chunk_c * res.tile_w + center.tile_c - (int)(cdim / 2);

    int target_abs_r = target.chunk_r * res.tile_h + target.tile_r;
    int target_abs_c = target.chunk_c * res.tile_w + target.tile_c;
    if((target_abs_r - base_abs_r) >= (int)rdim) {
        base_abs_r = target_abs_r - ((int)rdim - 1);
    }
    if((target_abs_c - base_abs_c) >= (int)cdim) {
        base_abs_c = target_abs_c - ((int)cdim - 1);
    }
    return (struct tile_desc){
        base_abs_r / res.tile_h,
        base_abs_c / res.tile_w,
        base_abs_r % res.tile_h,
        base_abs_c % res.tile_w,
    };
}

size_t N_CellCostGridSize(size_t rdim, size_t cdim)
{
    return (rdim + 2) * (cdim + 2);
}

bool N_CellCostGridServes(void *nav_private, size_t rdim, size_t cdim,
                          struct tile_desc target, struct tile_desc center)
{
    struct map_resolution res;
    N_GetResolution(nav_private, &res);
    struct tile_desc own = cell_field_base(res, rdim, cdim, target, center);
    struct tile_desc shared = cell_field_base(res, rdim, cdim, center, center);
    return 0 == memcmp(&own, &shared, sizeof(own));
}

bool N_CellCostGridCreate(void *nav_private, size_t rdim, size_t cdim,
                          enum nav_layer layer, uint16_t enemies, struct tile_desc center,
                          const struct nav_cell_overlay *overlay, uint8_t *out)
{
    struct map_resolution res;
    N_GetResolution(nav_private, &res);
    struct region region = {cell_field_base(res, rdim, cdim, center, center), rdim, cdim};

    bool *overlay_mask = NULL;
    if(overlay && overlay->nblocked > 0) {
        overlay_mask = PF_MALLOC(rdim * cdim * sizeof(bool));
        if(!overlay_mask)
            return false;
        build_overlay_mask(overlay, res, region.base, rdim, cdim, overlay_mask);
    }
    region_cost_grid(nav_private, layer, enemies, region, overlay_mask, cdim + 2, out);
    PF_FREE(overlay_mask);
    return true;
}

void N_CellArrivalFieldCreate(void *nav_private, size_t rdim, size_t cdim,
                              enum nav_layer layer, uint16_t enemies,
                              struct tile_desc target, struct tile_desc center,
                              uint8_t *out, void *workspace, size_t workspace_size,
                              const struct nav_cell_overlay *overlay, const uint8_t *costs)
{
    PERF_ENTER();
    assert(rdim % 2 == 0);
    assert(cdim % 2 == 0);

    size_t out_size = (rdim * cdim) / 2;
    memset(out, 0, out_size);

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    pq_td_t frontier;
    pq_td_init(&frontier);

    size_t integration_field_size = sizeof(float) * rdim * cdim;
    assert(workspace_size >= integration_field_size);
    float *integration_field = workspace;
    assert(((uintptr_t)integration_field) % sizeof(float) == 0);

    for(int r = 0; r < rdim; r++) {
    for(int c = 0; c < cdim; c++) {
        integration_field[r * rdim + c] = INFINITY;
    }}

    struct tile_desc base = cell_field_base(res, rdim, cdim, target, center);

    int dr, dc;
    M_Tile_Distance(res, &base, &target, &dr, &dc);
    assert(dr >= 0 && dr < rdim);
    assert(dc >= 0 && dc < cdim);

    pq_td_push(&frontier, 0.0f, target); 
    integration_field[dr * rdim + dc] = 0.0f;

    struct region region = (struct region){base, rdim, cdim};

    bool *overlay_mask = NULL;
    if(!costs && overlay && overlay->nblocked > 0) {
        assert(workspace_size >= integration_field_size + rdim * cdim * sizeof(bool));
        overlay_mask = (bool*)(integration_field + rdim * cdim);
        build_overlay_mask(overlay, res, base, rdim, cdim, overlay_mask);
    }

    if(field_build_integration_region(&frontier, priv, layer, enemies, region,
        integration_field, overlay_mask, costs)) {
        field_build_flow_unaligned(rdim, cdim, integration_field, out);
    }

    pq_td_destroy(&frontier);
    PERF_RETURN_VOID();
}

void N_GroupArrivalFieldCreate(void *nav_private, size_t rdim, size_t cdim,
                               enum nav_layer layer, uint16_t enemies, vec3_t map_pos,
                               const vec2_t *targets, size_t ntargets, vec2_t center,
                               uint8_t *out, void *workspace, size_t workspace_size,
                               const struct nav_cell_overlay *overlay)
{
    PERF_ENTER();
    assert(rdim % 2 == 0);
    assert(cdim % 2 == 0);

    size_t out_size = (rdim * cdim) / 2;
    memset(out, 0, out_size);

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    pq_td_t frontier;
    pq_td_init(&frontier);

    size_t integration_field_size = sizeof(float) * rdim * cdim;
    assert(workspace_size >= integration_field_size);
    float *integration_field = workspace;
    assert(((uintptr_t)integration_field) % sizeof(float) == 0);

    for(int r = 0; r < rdim; r++) {
    for(int c = 0; c < cdim; c++) {
        integration_field[r * rdim + c] = INFINITY;
    }}

    struct tile_desc center_td;
    if(!M_Tile_DescForPoint2D(res, map_pos, center, &center_td)) {
        pq_td_destroy(&frontier);
        PERF_RETURN_VOID();
    }

    int base_abs_r = center_td.chunk_r * res.tile_h + center_td.tile_r - (rdim / 2);
    int base_abs_c = center_td.chunk_c * res.tile_w + center_td.tile_c - (cdim / 2);

    /* The 'base' coordinate may fall outside the map bounds. */
    struct tile_desc base = (struct tile_desc){
        base_abs_r / res.tile_h,
        base_abs_c / res.tile_w,
        base_abs_r % res.tile_h,
        base_abs_c % res.tile_w,
    };
    struct region region = (struct region){base, rdim, cdim};

    /* Seed the frontier with every target (open slot) at cost 0, so the field
     * flows to the nearest one.
     */
    for(size_t i = 0; i < ntargets; i++) {
        struct tile_desc target;
        if(!M_Tile_DescForPoint2D(res, map_pos, targets[i], &target))
            continue;
        if(tile_outside_region(res, region, target))
            continue;
        int dr, dc;
        M_Tile_Distance(res, &base, &target, &dr, &dc);
        pq_td_push(&frontier, 0.0f, target);
        integration_field[dr * rdim + dc] = 0.0f;
    }

    bool *overlay_mask = NULL;
    if(overlay && overlay->nblocked > 0) {
        assert(workspace_size >= integration_field_size + rdim * cdim * sizeof(bool));
        overlay_mask = (bool*)(integration_field + rdim * cdim);
        build_overlay_mask(overlay, res, base, rdim, cdim, overlay_mask);
    }

    if(field_build_integration_region(&frontier, priv, layer, enemies, region,
        integration_field, overlay_mask, NULL)) {
        field_build_flow_unaligned(rdim, cdim, integration_field, out);
    }

    pq_td_destroy(&frontier);
    PERF_RETURN_VOID();
}

void N_CellArrivalFieldUpdateToNearestPathable(void *nav_private, size_t rdim, size_t cdim,
                              enum nav_layer layer, uint16_t enemies,
                              struct tile_desc start, struct tile_desc center,
                              uint8_t *inout, void *workspace, size_t workspace_size,
                              const struct nav_cell_overlay *overlay)
{
    struct nav_private *priv = nav_private;
    size_t integration_field_size = sizeof(float) * rdim * cdim;

    float *integration_field = workspace;
    assert(((uintptr_t)integration_field) % sizeof(float) == 0);
    assert(workspace_size >= integration_field_size);

    workspace_size -= integration_field_size;
    workspace = ((char*)workspace) + integration_field_size;
    assert(((uintptr_t)workspace) % sizeof(float) == 0);

    size_t frontier_size = sizeof(struct tile_desc) * rdim * cdim;
    assert(workspace_size >= frontier_size * 2);

    /* Align the 'frontier' pointer */
    char *tmp = workspace;
    tmp += 16;
    tmp = (char*)(((uintptr_t)tmp) & ~0xf);

    struct tile_desc *init_frontier = (void*)tmp;
    assert(((uintptr_t)init_frontier) % 16 == 0);

    size_t delta = (char*)init_frontier - (char*)workspace;
    workspace_size -= delta;
    workspace_size -= frontier_size;
    workspace = ((char*)init_frontier) + frontier_size;

    struct region clamped = clamped_region(priv, rdim, cdim, center);
    size_t ninit = field_passable_frontier(priv, layer, start, 
        clamped, init_frontier, rdim * cdim, workspace, workspace_size);

    pq_td_t frontier;
    pq_td_init(&frontier);

    for(int r = 0; r < rdim; r++) {
    for(int c = 0; c < cdim; c++) {
        integration_field[r * rdim + c] = INFINITY;
    }}

    /* Find the clamped minimum coordinate of the field. Note that the 'base'
     * coordinate may fall outside the map bounds.
     */
    struct map_resolution res;
    N_GetResolution(priv, &res);

    int abs_r = center.chunk_r * res.tile_h + center.tile_r - (rdim / 2);
    int abs_c = center.chunk_c * res.tile_w + center.tile_c - (cdim / 2);
    struct tile_desc base = (struct tile_desc){
        abs_r / res.tile_h,
        abs_c / res.tile_w,
        abs_r % res.tile_h,
        abs_c % res.tile_w,
    };

    for(int i = 0; i < ninit; i++) {

        int dr, dc;
        M_Tile_Distance(res, &base, &init_frontier[i], &dr, &dc);
        /* Skip any tiles that don't fall within the bounds */
        if(dr < 0 || dr >= rdim)
            continue;
        if(dc < 0 || dc >= cdim)
            continue;
        assert(dr >= 0 && dr < rdim);
        assert(dc >= 0 && dc < cdim);

        pq_td_push(&frontier, 0.0f, init_frontier[i]);
        integration_field[dr * rdim + dc] = 0.0f;
    }

    struct region region = (struct region){base, rdim, cdim};

    bool *overlay_mask = NULL;
    if(overlay && overlay->nblocked > 0) {
        assert(workspace_size >= rdim * cdim * sizeof(bool));
        overlay_mask = (bool*)workspace;
        build_overlay_mask(overlay, res, base, rdim, cdim, overlay_mask);
    }

    if(field_build_integration_nonpass_region(&frontier, priv, layer, enemies,
        region, integration_field, overlay_mask)) {

        for(int r = 0; r < rdim; r++) {
        for(int c = 0; c < cdim; c++) {

            struct tile_desc curr = base;
            bool exists = M_Tile_RelativeDesc(res, &curr, c, r);
            if(!exists)
                continue;

            if(integration_field[r * rdim + c] == INFINITY)
                continue;
            if(integration_field[r * rdim + c] == 0.0f)
                continue;

            enum flow_dir dir = field_flow_dir(rdim, cdim, (const float *)integration_field,
                (struct coord){r, c});
            set_flow_cell(dir, r, c, rdim, cdim, inout);
        }}
    }

    pq_td_destroy(&frontier);
}

