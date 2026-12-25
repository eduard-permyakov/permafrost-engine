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
#define MEM_FILE_SUB MEM_SUB_NAV_DISPATCH

#include "public/nav.h"
#include "nav_private.h"
#include "a_star.h"
#include "field.h"
#include "fieldcache.h"
#include "crowd.h"
#include "../map/public/tile.h"
#include "../game/public/game.h"
#include "../move/public/movement.h"
#include "../render/public/render.h"
#include "../render/public/render_ctrl.h"
#include "../perf/public/mem.h"
#include "../lib/public/pf_cow_region.h"
#include "../lib/public/queue.h"
#include "../lib/public/pqueue.h"
#include "../lib/public/pf_string.h"
#include "../phys/public/collision.h"
#include "../lib/public/pf_math.h"
#include "../entity.h"
#include "../event/public/event.h"
#include "../main.h"
#include "../perf/public/perf.h"
#include "../sched/public/sched.h"
#include "../ui/public/ui.h"
#include "../camera/public/camera.h"
#include "../lib/public/lockfree.h"

#include <stdlib.h>
#include <stdbool.h>
#include <assert.h>
#include <string.h>
#include <float.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_NAV, MEM_SUB_NAV_DISPATCH)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_NAV, MEM_SUB_NAV_DISPATCH)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_NAV, MEM_SUB_NAV_DISPATCH)

bool M_TileAdjacentToWater(const struct map *map, const struct tile_desc *td);
bool M_TileAdjacentToLand(const struct map *map, const struct tile_desc *td);

static bool n_closest_pathable_tile(const struct nav_private *priv, const struct nav_chunk *chunk,
                                    struct tile_desc target, bool static_only, struct tile_desc *out);
static bool n_statically_joined(const struct nav_chunk *chunk, struct coord a, struct coord b);
struct island_ref;
static int  n_island_components(struct nav_private *priv, enum nav_layer layer,
                                struct island_ref isl, int maxout, int out[]);
static bool n_islands_connected(struct nav_private *priv, enum nav_layer layer,
                                struct island_ref a, struct island_ref b);
static bool n_closest_connected_tile(struct nav_private *priv, enum nav_layer layer,
                                     struct tile_desc target, struct island_ref from,
                                     struct tile_desc *out);
static void n_static_reach(const struct nav_chunk *chunk, struct coord from,
                           bool out_mask[FIELD_RES_R][FIELD_RES_C]);
static bool n_closest_open_tile(const struct nav_private *priv, const struct nav_chunk *chunk,
                                struct tile_desc target, bool static_only,
                                const bool prefer[FIELD_RES_R][FIELD_RES_C],
                                const struct tile_desc *near, struct tile_desc *out);
static uint16_t n_lookup_island(const struct nav_private *priv, enum nav_layer layer,
                                struct tile_desc tile);
static void n_share_dest_field(struct nav_private *priv, dest_id_t ret, struct coord chunk,
                               uint16_t from_iid, uint16_t to_iid);
static bool n_ground_layer(enum nav_layer layer);
static bool field_work_pending(ff_id_t ffid);
struct field_work_in;
static void field_submit_work(struct field_work_in entry);
static void field_submit_merge(struct field_work_in entry, const struct flow_field *base);
static void field_finish_pending_merge(ff_id_t ffid);
static int  field_pending_merge_slot(ff_id_t ffid);
static void field_submit_slot(struct field_work_in entry, const struct flow_field *base);
static void field_release_slot(size_t idx);
static bool los_work_pending(dest_id_t id, struct coord chunk);
static void los_defer_create(struct nav_private *priv, vec3_t map_pos, dest_id_t id,
                             struct coord chunk_coord, struct tile_desc dst_desc,
                             const struct coord *prev_coord);

#define IDX(r, width, c)   ((r) * (width) + (c))
#define PUBLISH_SPAN_PAGES (256)
/* With more than one chunk in this many changed, no page of the writer is kept */
#define PUBLISH_KEEP_FRACTION    (4)
#define ARR_SIZE(a)              (sizeof(a)/sizeof(a[0]))

#define MIN(a, b)                ((a) < (b) ? (a) : (b))
#define MAX(a, b)                ((a) > (b) ? (a) : (b))
#define CLAMP(a, min, max)       (MIN(MAX((a), (min)), (max)))

#define EPSILON                  (1.0f / 1024)
#define MAX_FIELD_TASKS          (512)
#define MAX_LOS_CHAINS           (128)
#define MAX_LOS_ENTRIES          (512)
/* A destination ID's layer field holds the ground layers of paths taking the
 * roads from this value on */
#define DEST_ROADS_LAYER_BASE    (12)
/* How far a non-collidable building's edge is drawn in before the cells under
 * it are taken, so one on a cell boundary takes none of its neighbour's */
#define FOOTPRINT_INSET          (0.05f)

QUEUE_TYPE(td, struct tile_desc)
QUEUE_IMPL(static, td, struct tile_desc)

QUEUE_TYPE(coord, struct coord)
QUEUE_IMPL(static, coord, struct coord)

PQUEUE_TYPE(td, struct tile_desc)
PQUEUE_IMPL(static, td, struct tile_desc)

/* A chunk's local island, which portal components join to the others */
struct island_ref{
    struct coord chunk;
    uint16_t     liid;
};

struct cost_coord{
    float        cost;
    struct coord coord;
};

QUEUE_TYPE(cc, struct cost_coord)
QUEUE_IMPL(static, cc, struct cost_coord)

PQUEUE_TYPE(coord, struct coord)
PQUEUE_IMPL(static, coord, struct coord)

enum edge_type{
    EDGE_BOT   = (1 << 0),
    EDGE_LEFT  = (1 << 1),
    EDGE_RIGHT = (1 << 2),
    EDGE_TOP   = (1 << 3),
};

struct field_work_in{
    struct nav_private *priv;
    struct coord        chunk;
    struct field_target target;
    int                 faction_id;
    enum nav_layer      layer;
    ff_id_t             id;
    /* Flood into a copy of another field of the chunk instead of a fresh one */
    bool                merge;
    /* A merge into a merge still in flight: that one's slot plus one, else 0 */
    size_t              base_slot;
    /* The crowd on the chunk as it was asked for: the build may go on while
     * the next tick is made ready */
    bool                crowded;
    struct crowd_chunk  crowd;
};

struct field_work_out{
    struct flow_field field;
};

VEC_TYPE(in, struct field_work_in)
VEC_IMPL(static inline, in, struct field_work_in)

VEC_TYPE(out, struct field_work_out)
VEC_IMPL(static inline, out, struct field_work_out)

struct fc_inval_cmd{
    struct coord   chunk;
    enum nav_layer layer;
    int            width;
    int            height;
    bool           through;
    bool           opened;
    /* Only the crowd on the chunk is another */
    bool           crowd;
    /* Every field, as they are built otherwise from now on */
    bool           all;
};
VEC_TYPE(inval, struct fc_inval_cmd)
VEC_IMPL(static inline, inval, struct fc_inval_cmd)

/* Field-cache invalidation commands accumulated by N_Update on the main thread
 * and drained by the navigation tick task via N_ApplyDeferredInvalidations. */
static vec_inval_t s_pending_inval;
static bool        s_full_layer[NAV_LAYER_MAX];
/* Whether a field to a portal weighs where to cross by the way beyond it */
static bool        s_look_ahead = true;
static bool        s_look_ahead_set = true;
/* Whether fields keep off crowded ground */
static bool        s_crowd_spread = true;
static bool        s_crowd_spread_set = true;
/* Layers whose portal components are recomputed this update */
static bool        s_components_dirty[NAV_LAYER_MAX];
/* Road cells on the live map's 1x1 ground layer */
static int s_road_cells;

VEC_TYPE(crange, struct cow_range)
VEC_IMPL(static inline, crange, struct cow_range)

/* A dirty chunk of a layer, brought up to date on its own: its local islands
 * and the states of its portals' edges, which read and write no other chunk's
 */
struct chunk_update{
    struct nav_private *priv;
    enum nav_layer      layer;
    struct coord        coord;
    bool                islands;
    int                 nflipped;
    int                 nopened;
};

VEC_TYPE(cupd, struct chunk_update)
VEC_IMPL(static inline, cupd, struct chunk_update)

/* The dirty chunks of every layer, in layer order and then in the order of
 * each layer's dirty set
 */
static vec_cupd_t   s_chunk_updates;

/* Scratch list of writer byte-ranges to publish to the canonical each tick. */
static vec_crange_t s_pub_ranges;
/* The portals whose component changed in the layer's last recomputation, by chunk */
static vec_crange_t s_component_ranges[NAV_LAYER_MAX];
/* The ranges to publish as disjoint spans of whole pages, each published on its own */
static vec_crange_t s_pub_spans;

KHASH_SET_INIT_INT64(ffpend)

struct field_work{
    vec_in_t        in;
    vec_out_t       out;
    size_t          nwork;
    /* ff_ids with a queued job, mirroring 'in' (the linear pending scan is
     * O(nwork) per dispatch at 10k units)
     */
    khash_t(ffpend) *pending;
    uint32_t        tids[MAX_FIELD_TASKS];
    struct future   futures[MAX_FIELD_TASKS];
    /* Slot bookkeeping: a rebuild of a field the cache still holds may run
     * past the tick's join (the stale copy serves meanwhile) and keeps its
     * slot until the next join. */
    bool            occupied[MAX_FIELD_TASKS];
    bool            carried[MAX_FIELD_TASKS];
    uint32_t        carried_tick[MAX_FIELD_TASKS];
    size_t          args[MAX_FIELD_TASKS];
    size_t          high;
};

static uint32_t s_field_tick;

/* A deferred LOS field build. The LOS wavefront is carried across chunk borders,
 * so each field depends on its predecessor along the portal path: an index into
 * the owning chain when the predecessor is built this window, else a pointer into
 * the cache (stable, as the cache is only mutated once the floods complete).
 */
struct los_work_entry{
    struct coord            chunk;
    struct tile_desc        target;
    int                     prev_idx;
    const struct LOS_field *prev;
    int                     next;
    struct LOS_field        out;
};

/* All deferred builds for one destination, flooded in record order by a single
 * task so every entry's intra-chain predecessor is complete before it is read.
 */
struct los_chain{
    dest_id_t id;
    int       head;
    int       tail;
};

KHASH_MAP_INIT_INT64(lospend, int)
KHASH_MAP_INIT_INT(loschain, int)

/* LOS chain builds recorded by the navigation task's serial loops, flooded on
 * the worker pool and published to the field cache at the join.
 */
struct los_work{
    struct nav_private    *priv;
    vec3_t                 map_pos;
    struct los_work_entry *entries;
    size_t                 nentries;
    struct los_chain       chains[MAX_LOS_CHAINS];
    size_t                 nchains;
    khash_t(lospend)      *pending;     /* (dest, chunk) -> entry index */
    khash_t(loschain)     *chain_index; /* dest -> chain index */
    uint32_t               tids[MAX_LOS_CHAINS];
    struct future          futures[MAX_LOS_CHAINS];
};

__KHASH_IMPL(coord, static inline, khint32_t, struct coord, 1, kh_int_hash_func, kh_int_hash_equal)
__KHASH_IMPL(softref, static inline, khint64_t, uint16_t, 1, kh_int64_hash_func, kh_int64_hash_equal)
KHASH_SET_INIT_INT64(td)

/* How far a ball flood looks for open ground when its goal tile is taken */
#define OPEN_TILE_SEARCH_RINGS   (16)
/* How far from a unit to look for the free ground it is judged to stand on */
#define REACH_NOW_SRC_RINGS      (4)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static struct field_work s_field_work;
static struct los_work   s_los_work;

/* Per-tick field churn diagnostics for the perf window; reset at the top of
 * the nav tick in N_ApplyDeferredInvalidations. */
static struct nav_tick_diag s_tick_diag;
/* Pool-task accounting for the tick diag: written by worker tasks, so atomic */
static int                      s_field_us_sum;
static int                      s_field_us_max;
static int                      s_nfield_tasks;
static int                      s_chain_us_sum;
static int                      s_chain_us_max;
static int                      s_nchain_tasks;
static uint64_t                 s_field_dispatch_pc;
static uint64_t                 s_chain_dispatch_pc;

static void task_time_note(int *sum, int *max, int *count, uint64_t t0)
{
    int us = (SDL_GetPerformanceCounter() - t0) * 1000000 / SDL_GetPerformanceFrequency();
    LF_FADD(sum, us, LF_SC);
    LF_FADD(count, 1, LF_SC);
    int curr = LF_LOAD(max, LF_SC);
    while(us > curr && !LF_CAS(max, &curr, us, LF_SC, LF_SC))
        curr = LF_LOAD(max, LF_SC);
}

/* Per-tick memo of the portal-graph solve in n_request_path, keyed by
 * (src chunk, src local island, dest id). During a storm thousands of units
 * share a handful of these keys; the snapshot's chunks are immutable for the
 * tick, so the solve outcome can be replayed. Only used on the navigation
 * tick task: main-thread requests run against the live context, whose chunk
 * state the memo does not describe.
 */
enum astar_memo_outcome{
    MEMO_PATH,       /* proceed to the backward walk with the stored path */
    MEMO_TRUE_EARLY, /* return true without building any fields */
    MEMO_FALSE,      /* return false */
};

struct astar_memo_entry{
    enum astar_memo_outcome outcome;
    struct tile_desc        dst_desc;
    vec_portal_t            path;    /* valid for MEMO_PATH only */
};

KHASH_MAP_INIT_INT64(astar_memo, struct astar_memo_entry)
static khash_t(astar_memo) *s_astar_memo;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static uint64_t td_key(const struct tile_desc *td)
{
    return (((uint64_t)td->chunk_r << 48)
          | ((uint64_t)td->chunk_c << 32)
          | ((uint64_t)td->tile_r  << 16)
          | ((uint64_t)td->tile_c  <<  0));
}

static bool n_tile_pathable(const struct tile *tile)
{
    if(!tile->pathable)
        return false;
    if(tile->base_height < -1)
        return false;
    if(tile->type != TILETYPE_FLAT && tile->ramp_height > 1)
        return false;
    return true;
}

static bool n_tile_water_pathable(const struct tile *tile)
{
    if(!tile->pathable)
        return false;
    if(tile->base_height + tile->ramp_height > -1)
        return false;
    return true;
}

static bool n_tile_blocked(struct nav_private *priv, enum nav_layer layer, 
                           const struct tile_desc td)
{
    struct nav_chunk *chunk = &priv->chunks[layer]
                                           [IDX(td.chunk_r, priv->width, td.chunk_c)];
    if(chunk->cost_base[td.tile_r][td.tile_c] == COST_IMPASSABLE)
        return true;
    if(chunk->blockers[td.tile_r][td.tile_c] > 0)
        return true;
    return false;
}

static bool n_tile_reserved(struct nav_private *priv, enum nav_layer layer,
                            const struct tile_desc td)
{
    struct nav_chunk *chunk = &priv->chunks[layer]
                                           [IDX(td.chunk_r, priv->width, td.chunk_c)];
    return chunk->reserved[td.tile_r][td.tile_c] > 0;
}

static struct map_resolution n_res(void *nav_private)
{
    struct nav_private *priv = nav_private;
    return (struct map_resolution){
        priv->width, priv->height,
        FIELD_RES_C, FIELD_RES_R,
        X_COORDS_PER_TILE * TILES_PER_CHUNK_WIDTH,
        Z_COORDS_PER_TILE * TILES_PER_CHUNK_HEIGHT
    };
}

static bool n_height_pathable(enum nav_layer layer, int height)
{
    if(layer >= NAV_LAYER_WATER_1X1 && layer <= NAV_LAYER_WATER_7X7)
        return (height <= -1);
    if(layer >= NAV_LAYER_AIR_1X1 && layer <= NAV_LAYER_AIR_7X7)
        return true;
    return (height >= -1);
}

static void n_set_cost_for_tile(enum nav_layer layer, struct nav_chunk *chunk, 
                                size_t chunk_w, size_t chunk_h,
                                size_t tile_r,  size_t tile_c,
                                const struct tile *tile)
{
    assert(FIELD_RES_R / chunk_h == 2);
    assert(FIELD_RES_C / chunk_w == 2);

    const int (*tile_path_map)[2] = {0};
    const int clear[2][2] = {
        {0,0}, 
        {0,0},
    };
    const int bl[2][2] = {
        {0,0}, 
        {1,0},
    };
    const int br[2][2] = {
        {0,0}, 
        {0,1},
    };
    const int tl[2][2] = {
        {1,0}, 
        {0,0},
    };
    const int tr[2][2] = {
        {0,1}, 
        {0,0},
    };

    switch(tile->type) {
    case TILETYPE_FLAT:
    case TILETYPE_RAMP_SN:
    case TILETYPE_RAMP_NS:
    case TILETYPE_RAMP_EW:
    case TILETYPE_RAMP_WE:
        tile_path_map = clear;
        break;
    case TILETYPE_CORNER_CONCAVE_SW:
    case TILETYPE_CORNER_CONVEX_NE:
        tile_path_map = bl;
        break;
    case TILETYPE_CORNER_CONCAVE_SE:
    case TILETYPE_CORNER_CONVEX_NW:
        tile_path_map = br;
        break;
    case TILETYPE_CORNER_CONCAVE_NW:
    case TILETYPE_CORNER_CONVEX_SE:
        tile_path_map = tl;
        break;
    case TILETYPE_CORNER_CONCAVE_NE:
    case TILETYPE_CORNER_CONVEX_SW:
        tile_path_map = tr;
        break;
    default: assert(0);
    }

    size_t r_base = tile_r * 2;
    size_t c_base = tile_c * 2;

    for(int r = 0; r < 2; r++) {
    for(int c = 0; c < 2; c++) {

        bool pathable = false;
        if(layer >= 0 && layer <= NAV_LAYER_GROUND_7X7)
            pathable = n_tile_pathable(tile);
        if(layer >= NAV_LAYER_WATER_1X1 && layer <= NAV_LAYER_WATER_7X7)
            pathable = n_tile_water_pathable(tile);
        if(layer >= NAV_LAYER_AIR_1X1 && layer <= NAV_LAYER_AIR_7X7)
            pathable = true;

        float corner_height = M_Tile_HeightAtPos(tile, c, r);
        chunk->cost_base[r_base + r][c_base + c] = 
              pathable                                                       ? 1 
            : tile_path_map[r][c] && n_height_pathable(layer, corner_height) ? 1
            : COST_IMPASSABLE;
    }}
}

static void n_clear_cost_for_tile(struct nav_chunk *chunk, 
                                  size_t chunk_w, size_t chunk_h,
                                  size_t tile_r,  size_t tile_c)
{
    assert(FIELD_RES_R / chunk_h == 2);
    assert(FIELD_RES_C / chunk_w == 2);

    size_t r_base = tile_r * 2;
    size_t c_base = tile_c * 2;

    for(int r = 0; r < 2; r++) {
    for(int c = 0; c < 2; c++) {

        chunk->cost_base[r_base + r][c_base + c] = 0;
    }}
}

static void n_set_cost_edge(struct nav_chunk *chunk,
                            size_t chunk_w, size_t chunk_h,
                            size_t tile_r,  size_t tile_c,
                            enum edge_type edge)
{
    assert(FIELD_RES_R / chunk_h == 2);
    assert(FIELD_RES_C / chunk_w == 2);

    const int (*tile_path_map)[2] = (int[2][2]){
        {0,0}, 
        {0,0},
    };
    const int bot[2][2] = {
        {0,0}, 
        {1,1},
    };
    const int top[2][2] = {
        {1,1}, 
        {0,0},
    };
    const int left[2][2] = {
        {1,0}, 
        {1,0},
    };
    const int right[2][2] = {
        {0,1}, 
        {0,1},
    };

    switch(edge){
    case EDGE_BOT:
        tile_path_map = bot;
        break;
    case EDGE_TOP:
        tile_path_map = top;
        break;
    case EDGE_LEFT:
        tile_path_map = left;
        break;
    case EDGE_RIGHT:
        tile_path_map = right;
        break;
    default: 
        assert(0);
    }

    size_t r_base = tile_r * 2;
    size_t c_base = tile_c * 2;

    for(int r = 0; r < 2; r++) {
    for(int c = 0; c < 2; c++) {

        if(!tile_path_map[r][c])
            chunk->cost_base[r_base + r][c_base + c] = COST_IMPASSABLE;
    }}
}

static bool n_cliff_edge(const struct tile *a, const struct tile *b)
{
    if(!a || !b)
        return false;

    if(a->type != TILETYPE_FLAT || b->type != TILETYPE_FLAT)
        return false;

    return (a->base_height != b->base_height);
}

static void n_make_cliff_edges(struct nav_private *priv, const struct tile **tiles,
                               enum nav_layer layer, size_t chunk_w, size_t chunk_h)
{
    for(int r = 0; r < priv->height; r++) {
    for(int c = 0; c < priv->width; c++) {
            
        struct nav_chunk *curr_chunk = &priv->chunks[layer]
                                                    [IDX(r, priv->width, c)];

        const struct tile *bot_tiles = (r < priv->height-1)  ? tiles[IDX(r+1, priv->width, c)] : NULL;
        const struct tile *top_tiles = (r > 0)               ? tiles[IDX(r-1, priv->width, c)] : NULL;
        const struct tile *right_tiles = (c < priv->width-1) ? tiles[IDX(r, priv->width, c+1)] : NULL;
        const struct tile *left_tiles = (c > 0)              ? tiles[IDX(r, priv->width, c-1)] : NULL;

        for(int chr = 0; chr < chunk_h; chr++) {
        for(int chc = 0; chc < chunk_w; chc++) {

            const struct tile *curr_tile = &tiles[IDX(r, priv->width, c)][IDX(chr, chunk_w, chc)];
            const struct tile *bot_tile   = (chr < chunk_h-1) ? curr_tile + chunk_w 
                                          : bot_tiles         ? &bot_tiles[IDX(0, chunk_w, chc)]
                                          : NULL;
            const struct tile *top_tile   = (chr > 0)         ? curr_tile - chunk_w
                                          : top_tiles         ? &top_tiles[IDX(chunk_h-1, chunk_w, chc)]
                                          : NULL;
            const struct tile *left_tile  = (chc > 0)         ? curr_tile - 1 
                                          : left_tiles        ? &left_tiles[IDX(chr, chunk_w, chunk_w-1)]
                                          : NULL;
            const struct tile *right_tile = (chc < chunk_w-1) ? curr_tile + 1 
                                          : right_tiles       ? &right_tiles[IDX(chr, chunk_w, 0)]
                                          : NULL;

            if(n_cliff_edge(curr_tile, bot_tile))
                n_set_cost_edge(curr_chunk, chunk_w, chunk_h, chr, chc, EDGE_BOT);

            if(n_cliff_edge(curr_tile, top_tile))
                n_set_cost_edge(curr_chunk, chunk_w, chunk_h, chr, chc, EDGE_TOP);

            if(n_cliff_edge(curr_tile, left_tile))
                n_set_cost_edge(curr_chunk, chunk_w, chunk_h, chr, chc, EDGE_LEFT);

            if(n_cliff_edge(curr_tile, right_tile))
                n_set_cost_edge(curr_chunk, chunk_w, chunk_h, chr, chc, EDGE_RIGHT);
        }}
    }}
}

static int n_layer_rings(enum nav_layer layer)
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

/* Impassable terrain grows by the layer's clearance rings, the same rings a
 * blocker stamp gets, so a wide body is never routed against a cliff or
 * shore its centre could touch but its body could not.
 */
static void n_erode_impassable(struct nav_private *priv, enum nav_layer layer)
{
    int rings = n_layer_rings(layer);
    if(rings == 0)
        return;

    size_t rows = priv->height * FIELD_RES_R;
    size_t cols = priv->width * FIELD_RES_C;
    uint8_t *eroded = PF_MALLOC(rows * cols);
    if(!eroded)
        return;
    memset(eroded, 0, rows * cols);

    for(int chunk_r = 0; chunk_r < priv->height; chunk_r++) {
    for(int chunk_c = 0; chunk_c < priv->width;  chunk_c++) {
        struct nav_chunk *chunk = &priv->chunks[layer][IDX(chunk_r, priv->width, chunk_c)];
        for(int r = 0; r < FIELD_RES_R; r++) {
        for(int c = 0; c < FIELD_RES_C; c++) {
            if(chunk->cost_base[r][c] != COST_IMPASSABLE)
                continue;
            int abs_r = chunk_r * FIELD_RES_R + r;
            int abs_c = chunk_c * FIELD_RES_C + c;
            for(int dr = -rings; dr <= rings; dr++) {
            for(int dc = -rings; dc <= rings; dc++) {
                int nr = abs_r + dr, nc = abs_c + dc;
                if(nr < 0 || nr >= (int)rows || nc < 0 || nc >= (int)cols)
                    continue;
                eroded[nr * cols + nc] = 1;
            }}
        }}
    }}

    for(size_t abs_r = 0; abs_r < rows; abs_r++) {
    for(size_t abs_c = 0; abs_c < cols; abs_c++) {
        if(!eroded[abs_r * cols + abs_c])
            continue;
        struct nav_chunk *chunk = &priv->chunks[layer][IDX(abs_r / FIELD_RES_R, priv->width,
            abs_c / FIELD_RES_C)];
        chunk->cost_base[abs_r % FIELD_RES_R][abs_c % FIELD_RES_C] = COST_IMPASSABLE;
    }}
    PF_FREE(eroded);
}

/* A border splits into no more portals at road crossings than this, so that 
 * a chunk can never run out of portals. */
#define MAX_ROAD_SPLIT_SPANS (12)

struct border_span{
    int begin, end; /* inclusive, along the border */
};

static int n_border_fixed_idx(enum edge_type type)
{
    return type == EDGE_TOP   ? 0
         : type == EDGE_BOT   ? FIELD_RES_R-1
         : type == EDGE_LEFT  ? 0
         : type == EDGE_RIGHT ? FIELD_RES_C-1
         : (assert(0), 0);
}

static struct coord n_border_cell(enum edge_type type, int i)
{
    int fixed = n_border_fixed_idx(type);
    return (type & (EDGE_TOP | EDGE_BOT)) ? (struct coord){fixed, i}
                                          : (struct coord){i, fixed};
}

/* Where the border between two chunks may be crossed, as maximal runs of cells. 
 * A run is split where a road crossing (a road cell on both sides) begins or 
 * ends, so that a road gets a portal of its own. Depends on nothing but the two 
 * chunks' cells along the border, so both sides always agree on the spans.
 */
static size_t n_border_spans(const struct nav_chunk *a, enum edge_type a_type,
                             const struct nav_chunk *b, enum edge_type b_type,
                             struct border_span *out)
{
    size_t line_len = (a_type & (EDGE_BOT | EDGE_TOP)) ? FIELD_RES_C : FIELD_RES_R;
    int keys[FIELD_RES_R > FIELD_RES_C ? FIELD_RES_R : FIELD_RES_C];

    for(int split = 1; split >= 0; split--) {

        for(int i = 0; i < line_len; i++) {

            struct coord ac = n_border_cell(a_type, i);
            struct coord bc = n_border_cell(b_type, i);
            bool can_cross = a->cost_base[ac.r][ac.c] != COST_IMPASSABLE 
                          && b->cost_base[bc.r][bc.c] != COST_IMPASSABLE;
            bool road = split && a->road[ac.r][ac.c] && b->road[bc.r][bc.c];
            keys[i] = !can_cross ? 0 : (road ? 2 : 1);
        }

        size_t ret = 0;
        for(int i = 0; i < line_len; i++) {

            if(keys[i] == 0)
                continue;
            if(i > 0 && keys[i - 1] == keys[i])
                continue;
            int end = i;
            while(end + 1 < line_len && keys[end + 1] == keys[i])
                end++;
            out[ret++] = (struct border_span){i, end};
        }

        bool has_roads = a->nroad && b->nroad;
        if(!split || !has_roads || ret <= MAX_ROAD_SPLIT_SPANS)
            return ret;
    }
    assert(0);
    return 0;
}

static void n_link_chunks(struct nav_chunk *a, enum edge_type a_type, struct coord a_coord,
                          struct nav_chunk *b, enum edge_type b_type, struct coord b_coord,
                          size_t width)
{
    assert(((a_type | b_type) == (EDGE_BOT | EDGE_TOP)) || ((a_type | b_type) == (EDGE_LEFT | EDGE_RIGHT)));

    struct border_span spans[FIELD_RES_R > FIELD_RES_C ? FIELD_RES_R : FIELD_RES_C];
    size_t nspans = n_border_spans(a, a_type, b, b_type, spans);

    for(int i = 0; i < nspans; i++) {

        a->portals[a->num_portals] = (struct portal) {
            .component_id   = 0,
            .chunk          = a_coord,
            .endpoints[0]   = n_border_cell(a_type, spans[i].begin),
            .endpoints[1]   = n_border_cell(a_type, spans[i].end),
            .num_neighbours = 0,
            .connected      = portal_ref_make(IDX(b_coord.r, width, b_coord.c), b->num_portals)
        };
        b->portals[b->num_portals] = (struct portal) {
            .component_id   = 0,
            .chunk          = b_coord,
            .endpoints[0]   = n_border_cell(b_type, spans[i].begin),
            .endpoints[1]   = n_border_cell(b_type, spans[i].end),
            .num_neighbours = 0,
            .connected      = portal_ref_make(IDX(a_coord.r, width, a_coord.c), a->num_portals)
        };

        a->num_portals++;
        b->num_portals++;

        assert(a->num_portals <= MAX_PORTALS_PER_CHUNK);
        assert(b->num_portals <= MAX_PORTALS_PER_CHUNK);
    }
}

static void n_create_portals(struct nav_private *priv, enum nav_layer layer)
{
    size_t n_links = 0;

    for(int r = 0; r < priv->height; r++) {
    for(int c = 0; c < priv->width;  c++) {
        
        struct nav_chunk *curr = &priv->chunks[layer][IDX(r, priv->width, c)];
        struct nav_chunk *bot = (r < priv->height-1) 
                              ? &priv->chunks[layer][IDX(r+1, priv->width, c)] 
                              : NULL;
        struct nav_chunk *right = (c < priv->width-1) 
                                ? &priv->chunks[layer][IDX(r, priv->width, c+1)] 
                                : NULL;

        if(bot) {
            n_link_chunks(curr, EDGE_BOT,
                (struct coord){r, c}, bot, EDGE_TOP, (struct coord){r+1, c}, priv->width);
        }
        if(right) {
            n_link_chunks(curr, EDGE_RIGHT,
                (struct coord){r, c}, right, EDGE_LEFT, (struct coord){r, c+1}, priv->width);
        }

        n_links += (!!bot + !!right);
    }}

    assert(n_links == (priv->height)*(priv->width-1) + (priv->width)*(priv->height-1));
}

/* The grid path cache is keyed without the roads, so only road-free chunks may
 * use it, and only from the thread that owns it.
 */
static void n_link_chunk_portals(struct nav_private *priv, struct nav_chunk *chunk, 
                                 struct coord chunk_coord, enum nav_layer layer,
                                 bool may_cache)
{
    vec_coord_t path;
    vec_coord_init(&path);
    struct fieldcache_ctx *cache = (may_cache && chunk->nroad == 0) ? priv->fieldcache : NULL;
    const uint8_t (*road)[FIELD_RES_C] = chunk->nroad ? chunk->road : NULL;

    for(int i = 0; i < chunk->num_portals; i++) {

        struct portal *port = &chunk->portals[i];
        for(int j = 0; j < chunk->num_portals; j++) {

            if(i == j)
                continue;

            struct portal *link_candidate = &chunk->portals[j];
            struct coord a = (struct coord){
                (port->endpoints[0].r + port->endpoints[1].r) / 2,
                (port->endpoints[0].c + port->endpoints[1].c) / 2,
            };
            struct coord b = (struct coord){
                (link_candidate->endpoints[0].r + link_candidate->endpoints[1].r) / 2,
                (link_candidate->endpoints[0].c + link_candidate->endpoints[1].c) / 2,
            };

            float cost;
            bool has_path = AStar_GridPath(cache, a, b, chunk_coord, chunk->cost_base, 
                road, layer, &path, &cost);
            if(has_path) {
                port->edges[port->num_neighbours] = (struct edge){
                    EDGE_STATE_ACTIVE,
                    portal_ref_make(IDX(chunk_coord.r, priv->width, chunk_coord.c), j),
                    cost,
                    cost
                };
                port->num_neighbours++;    
            }
            Sched_TryYield();
        }
    }

    vec_coord_destroy(&path);
}

/* Portals that can reach one another get the same number. Only the numbers that change
 * are written, as a write costs a private copy of its page and the publishing of it;
 * their chunks are left in 's_component_ranges'.
 */
static void n_update_components(struct nav_private *priv, enum nav_layer layer)
{
    struct nav_chunk *chunks = priv->chunks[layer];
    size_t nchunks = priv->width * priv->height;
    size_t nrefs = nchunks << PORTAL_REF_PORTAL_BITS;
    vec_crange_t *ranges = &s_component_ranges[layer];
    vec_crange_reset(ranges);

    int *ids = calloc(nrefs, sizeof(int));
    portal_ref *stack = malloc(nrefs * sizeof(portal_ref));
    if(!ids || !stack) {
        fprintf(stderr, "Out of memory for the components of navigation layer %d.\n", layer);
        abort();
    }

    int comp_id = 0;
    for(size_t c = 0; c < nchunks; c++) {
    for(int p = 0; p < chunks[c].num_portals; p++) {

        comp_id++;
        portal_ref start = portal_ref_make(c, p);
        if(ids[start] != 0)
            continue;

        size_t depth = 0;
        ids[start] = comp_id;
        stack[depth++] = start;
        while(depth > 0) {

            const struct portal *port = n_portal(priv, layer, stack[--depth]);
            if(port->connected != PORTAL_REF_NONE && ids[port->connected] == 0) {
                ids[port->connected] = comp_id;
                stack[depth++] = port->connected;
            }
            for(int i = 0; i < port->num_neighbours; i++) {
                portal_ref next = port->edges[i].neighbour;
                if(port->edges[i].es == EDGE_STATE_BLOCKED || ids[next] != 0)
                    continue;
                ids[next] = comp_id;
                stack[depth++] = next;
            }
        }
    }}

    for(size_t c = 0; c < nchunks; c++) {
        bool changed = false;
        for(int p = 0; p < chunks[c].num_portals; p++) {
            int id = ids[portal_ref_make(c, p)];
            if(chunks[c].portals[p].component_id != id) {
                chunks[c].portals[p].component_id = id;
                changed = true;
            }
        }
        if(changed) {
            vec_crange_push(ranges, (struct cow_range){
                (layer * nchunks + c) * sizeof(struct nav_chunk) + offsetof(struct nav_chunk, portals),
                sizeof(chunks[c].portals)
            });
        }
    }
    free(ids);
    free(stack);
}

/* The local islands that a portal's non-blocked tiles lie on, each once */
struct port_islands{
    int      n;
    uint16_t ids[MAX(FIELD_RES_R, FIELD_RES_C)];
};

static void n_port_islands(const struct portal *port, const struct nav_chunk *chunk,
                           struct port_islands *out)
{
    out->n = 0;
    for(int r = port->endpoints[0].r; r <= port->endpoints[1].r; r++) {
    for(int c = port->endpoints[0].c; c <= port->endpoints[1].c; c++) {

        uint16_t id = chunk->local_islands[r][c];
        if(chunk->blockers[r][c] > 0 || id == ISLAND_NONE)
            continue;
        int i = 0;
        while(i < out->n && out->ids[i] != id)
            i++;
        if(i == out->n) {
            assert(out->n < ARR_SIZE(out->ids));
            out->ids[out->n++] = id;
        }
    }}
}

/* Two portals are considered reachable from one another if they
 * have at least one local island ID in common between their 
 * non-blocked tiles. */
static bool n_local_ports_connected(const struct port_islands *a, const struct port_islands *b)
{
    for(int i = 0; i < a->n; i++) {
    for(int j = 0; j < b->n; j++) {
        if(a->ids[i] == b->ids[j])
            return true;
    }}
    return false;
}

static int n_update_edge_states(struct nav_private *priv, enum nav_layer layer,
                                struct nav_chunk *chunk, int *out_opened)
{
    int ret = 0;
    struct port_islands islands[MAX_PORTALS_PER_CHUNK];
    for(int i = 0; i < chunk->num_portals; i++) {
        n_port_islands(&chunk->portals[i], chunk, &islands[i]);
    }
    for(int i = 0; i < chunk->num_portals; i++) {

        struct portal *port = &chunk->portals[i];

        for(int j = 0; j < port->num_neighbours; j++) {

            /* A portal's neighbours are of its own chunk */
            const struct portal *neighb = n_portal(priv, layer, port->edges[j].neighbour);
            assert(neighb >= chunk->portals && neighb < chunk->portals + chunk->num_portals);
            bool conn = n_local_ports_connected(&islands[i], &islands[neighb - chunk->portals]);

            enum edge_state new_es = conn ? EDGE_STATE_ACTIVE : EDGE_STATE_BLOCKED;
            enum edge_state old_es = port->edges[j].es;

            if(new_es != old_es) {
                port->edges[j].es = new_es;
                ret++;
                if(out_opened && new_es == EDGE_STATE_ACTIVE)
                    (*out_opened)++;
            }
        }
    }

    return ret;
}

static void n_update_all_edge_states(struct nav_private *priv, enum nav_layer layer)
{
    size_t nchunks = priv->width * priv->height;
    for(int i = 0; i < nchunks; i++) {
        struct nav_chunk *chunk = &priv->chunks[layer][i];
        n_update_edge_states(priv, layer, chunk, NULL);
    }
}

static void n_render_grid_path(struct nav_chunk *chunk, mat4x4_t *chunk_model,
                               const struct map *map, vec_coord_t *path, vec3_t color)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    STALLOC(vec2_t, corners_buff, 4 * vec_size(path));
    STALLOC(vec3_t, colors_buff, vec_size(path));

    vec2_t *corners_base = corners_buff;
    vec3_t *colors_base = colors_buff; 

    for(int i = 0, r = vec_AT(path, i).r, c = vec_AT(path, i).c; 
        i < vec_size(path); 
        i++, r = vec_AT(path, i).r, c = vec_AT(path, i).c) {

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim, 
                               -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim, 
                               -chunk_z_dim, chunk_z_dim);

        *corners_base++ = (vec2_t){square_x, square_z};
        *corners_base++ = (vec2_t){square_x, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z};

        *colors_base++ = color;
    }

    assert(colors_base == colors_buff + vec_size(path));
    assert(corners_base == corners_buff + 4 * vec_size(path));

    size_t count = vec_size(path);
    bool on_water_surface = false;
    R_PushCmd((struct rcmd){
        .func = R_GL_DrawMapOverlayQuads,
        .nargs = 6,
        .args = {
            R_PushArg(corners_buff, sizeof(vec2_t) * 4 * vec_size(path)),
            R_PushArg(colors_buff, sizeof(vec3_t) * vec_size(path)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            R_PushArg(&on_water_surface, sizeof(bool)),
            (void*)G_GetPrevTickMap(),
        },
    });

    STFREE(corners_buff);
    STFREE(colors_buff);
}

static void n_render_portals(const struct nav_chunk *chunk, mat4x4_t *chunk_model,
                             const struct map *map, vec3_t color)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    vec2_t corners_buff[4 * (2 * FIELD_RES_C + 2 * FIELD_RES_R)];
    vec3_t colors_buff[2 * FIELD_RES_C + 2 * FIELD_RES_R];
    size_t num_tiles = 0;

    vec2_t *corners_base = corners_buff;
    vec3_t *colors_base = colors_buff; 

    for(int i = 0; i < chunk->num_portals; i++) {
        
        const struct portal *port = &chunk->portals[i];
        int r_start = MIN(port->endpoints[0].r, port->endpoints[1].r);
        int r_end = MAX(port->endpoints[0].r, port->endpoints[1].r);

        for(int r = r_start; r <= r_end; r++) {

            int c_start = MIN(port->endpoints[0].c, port->endpoints[1].c);
            int c_end = MAX(port->endpoints[0].c, port->endpoints[1].c);
            for(int c = c_start; c <= c_end; c++) {

                float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
                float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
                float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim, 
                                       -chunk_x_dim, chunk_x_dim);
                float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim, 
                                       -chunk_z_dim, chunk_z_dim);

                *corners_base++ = (vec2_t){square_x, square_z};
                *corners_base++ = (vec2_t){square_x, square_z + square_z_len};
                *corners_base++ = (vec2_t){square_x - square_x_len, square_z + square_z_len};
                *corners_base++ = (vec2_t){square_x - square_x_len, square_z};

                *colors_base++ = color;
                num_tiles++;
            }
        }
    }

    bool on_water_surface = false;
    R_PushCmd((struct rcmd){
        .func = R_GL_DrawMapOverlayQuads,
        .nargs = 6,
        .args = {
            R_PushArg(corners_buff, sizeof(corners_buff)),
            R_PushArg(colors_buff, sizeof(colors_buff)),
            R_PushArg(&num_tiles, sizeof(num_tiles)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            R_PushArg(&on_water_surface, sizeof(bool)),
            (void*)G_GetPrevTickMap(),
        },
    });
}

static dest_id_t n_dest_id(struct tile_desc dst_desc, enum nav_layer layer, int faction_id)
{
    assert(dst_desc.chunk_r <= 0x3f);
    assert(dst_desc.chunk_c <= 0x3f);
    assert(dst_desc.tile_r <= 0x3f);
    assert(dst_desc.tile_c <= 0x3f);
    assert(layer <= 0xf);
    assert(faction_id <= 0xf);

    return (((uint32_t)dst_desc.chunk_r & 0x3f) << 26)
         | (((uint32_t)dst_desc.chunk_c & 0x3f) << 20)
         | (((uint32_t)dst_desc.tile_r  & 0x3f) << 14)
         | (((uint32_t)dst_desc.tile_c  & 0x3f) <<  8)
         | (((uint32_t)layer            & 0x0f) <<  4)
         | (((uint32_t)faction_id       & 0x0f) <<  0);
}

static dest_id_t n_dest_id_with_roads(dest_id_t id)
{
    enum nav_layer layer = N_DestLayer(id);
    if(!n_ground_layer(layer))
        return id;
    return (id & ~((dest_id_t)0xf << 4)) | ((dest_id_t)(layer + DEST_ROADS_LAYER_BASE) << 4);
}

static void n_visit_island(struct nav_private *priv, uint16_t id, 
                           struct tile_desc start, enum nav_layer layer)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct nav_chunk *chunk 
        = &priv->chunks[layer][IDX(start.chunk_r, priv->width, start.chunk_c)];
    chunk->islands[start.tile_r][start.tile_c] = id;

    queue_td_t frontier;
    queue_td_init(&frontier, 1024);
    queue_td_push(&frontier, &start);

    while(queue_size(frontier) > 0) {
    
        struct tile_desc curr;
        queue_td_pop(&frontier, &curr);

        struct coord deltas[] = {
            { 0, -1},
            { 0, +1},
            {-1,  0},
            {+1,  0},
        };

        for(int i = 0; i < ARR_SIZE(deltas); i++) {
        
            struct tile_desc neighb = curr;
            if(!M_Tile_RelativeDesc(res, &neighb, deltas[i].c, deltas[i].r))
                continue;

            assert(memcmp(&curr, &neighb, sizeof(struct tile_desc)) != 0);
            chunk = &priv->chunks[layer][IDX(neighb.chunk_r, priv->width, neighb.chunk_c)];

            if(chunk->islands[neighb.tile_r][neighb.tile_c] == ISLAND_NONE
            && chunk->cost_base[neighb.tile_r][neighb.tile_c] != COST_IMPASSABLE) {
            
                chunk->islands[neighb.tile_r][neighb.tile_c] = id;
                queue_td_push(&frontier, &neighb);
            }
        }
    }

    queue_td_destroy(&frontier);
}

/* A stretch of free tiles in one row of a chunk */
struct island_run{
    uint8_t  r, begin, end;
    uint16_t root;
};

static int n_run_root(struct island_run *runs, int i)
{
    while(runs[i].root != i) {
        runs[i].root = runs[runs[i].root].root;
        i = runs[i].root;
    }
    return i;
}

/* The chunk's free tiles as runs in scan order. The root of each is the first run of
 * the island it lies on, tiles being connected over their sides.
 */
static int n_island_runs(const struct nav_chunk *chunk, struct island_run *out)
{
    int n = 0, above = 0;
    for(int r = 0; r < FIELD_RES_R; r++) {

        int row = n;
        for(int c = 0; c < FIELD_RES_C; c++) {

            if(chunk->cost_base[r][c] == COST_IMPASSABLE || chunk->blockers[r][c] > 0
            || N_TileInSlit(chunk, r, c))
                continue;
            if(n > row && out[n - 1].end == c - 1) {
                out[n - 1].end = c;
                continue;
            }
            out[n] = (struct island_run){r, c, c, n};
            n++;
        }

        for(int i = row, j = above; i < n && j < row;) {
            if(out[i].begin <= out[j].end && out[j].begin <= out[i].end) {
                int a = n_run_root(out, i), b = n_run_root(out, j);
                out[MAX(a, b)].root = MIN(a, b);
            }
            if(out[i].end < out[j].end)
                i++;
            else
                j++;
        }
        above = row;
    }
    return n;
}

static bool enemy_ent(uint32_t ent, void *arg)
{
    int faction_id = (uintptr_t)arg;
    enum diplomacy_state ds;

    if(!(G_FlagsGet(ent) & ENTITY_FLAG_COMBATABLE))
        return false;
    if(G_GetFactionID(ent) == faction_id)
        return false;

    bool result = G_GetDiplomacyState(G_GetFactionID(ent), faction_id, &ds);
    assert(result);
    return (ds == DIPLOMACY_STATE_WAR);
}

/* An island keeps its id across a recompute when its first tile's old id
 * is still free, so what is keyed on an island outlives the stamps that
 * come and go around it. Fragments of a split island take the lowest free
 * ids after the one that kept the old id.
 */
static void n_update_local_islands(struct nav_chunk *chunk, bool keep)
{
    enum { MAX_RUNS = FIELD_RES_R * (FIELD_RES_C / 2), MAX_LOCAL_ISLANDS = FIELD_RES_R * FIELD_RES_C };
    struct island_run runs[MAX_RUNS];
    int nruns = n_island_runs(chunk, runs);

    /* With 'keep' an island keeps the ID its first tile had, unless an earlier one took it */
    bool taken[MAX_LOCAL_ISLANDS + 1] = {0};
    uint16_t ids[MAX_RUNS];
    for(int i = 0; i < nruns; i++) {
        ids[i] = 0;
        if(!keep || runs[i].root != i)
            continue;
        uint16_t id = chunk->local_islands[runs[i].r][runs[i].begin];
        if(id >= 1 && id <= MAX_LOCAL_ISLANDS && !taken[id]) {
            ids[i] = id;
            taken[id] = true;
        }
    }
    uint16_t next = 1;
    for(int i = 0; i < nruns; i++) {
        if(runs[i].root != i || ids[i] != 0)
            continue;
        while(taken[next])
            next++;
        ids[i] = next;
        taken[next] = true;
    }

    /* Rows that stay the same are not written, see 'n_update_components' */
    for(int r = 0, i = 0; r < FIELD_RES_R; r++) {
        uint16_t row[FIELD_RES_C];
        memset(row, 0xff, sizeof(row));
        for(; i < nruns && runs[i].r == r; i++) {
            uint16_t id = ids[n_run_root(runs, i)];
            for(int c = runs[i].begin; c <= runs[i].end; c++) {
                row[c] = id;
            }
        }
        if(memcmp(row, chunk->local_islands[r], sizeof(row)) != 0)
            memcpy(chunk->local_islands[r], row, sizeof(row));
    }
}

static void n_update_local_island_field(struct nav_private *priv, enum nav_layer layer)
{
    for(int chunk_r = 0; chunk_r < priv->height; chunk_r++) {
    for(int chunk_c = 0; chunk_c < priv->width;  chunk_c++) {

        struct nav_chunk *curr_chunk = &priv->chunks[layer][IDX(chunk_r, priv->width, chunk_c)];
        n_update_local_islands(curr_chunk, true);
    }}
}

static void n_update_dirty_local_islands(void *nav_private, enum nav_layer layer)
{
    struct nav_private *priv = nav_private;
    if(!priv->local_islands_dirty[layer])
        return;

    khash_t(coord) *set = priv->dirty_chunks[layer];
    for(int i = kh_begin(set); i != kh_end(set); i++) {

        if(!kh_exist(set, i))
            continue;

        uint32_t key = kh_key(set, i);
        struct coord curr = (struct coord){ key >> 16, key & 0xffff };

        struct nav_chunk *chunk = &priv->chunks[layer][IDX(curr.r, priv->width, curr.c)];
        n_update_local_islands(chunk, true);
    }
    priv->local_islands_dirty[layer] = false;
}

static void n_update_blockers(struct nav_private *priv, enum nav_layer layer, int faction_id,
                              struct tile_desc *tds, size_t ntds, int ref_delta, bool is_static)
{
    if(!(priv->layer_mask & (1u << layer)))
        return;
    if(faction_id < 0 || faction_id >= MAX_FACTIONS)
        return;

    const struct nav_window window = priv->window;
    khash_t(coord) *set = priv->dirty_chunks[layer];
    struct nav_chunk *chunk = NULL;
    int chunk_r = -1, chunk_c = -1;
    bool dirtied = false;

    for(int i = 0; i < ntds; i++) {

        const struct tile_desc curr = tds[i];
        /* The tiles come in runs of one chunk */
        if(curr.chunk_r != chunk_r || curr.chunk_c != chunk_c) {
            chunk_r = curr.chunk_r;
            chunk_c = curr.chunk_c;
            const bool inside = (chunk_r >= window.min_r && chunk_r <= window.max_r
                              && chunk_c >= window.min_c && chunk_c <= window.max_c);
            chunk = inside ? &priv->chunks[layer][IDX(chunk_r, priv->width, chunk_c)] : NULL;
            dirtied = false;
        }
        if(!chunk)
            continue;

        const int prev_val = chunk->blockers[curr.tile_r][curr.tile_c];
        const int val = prev_val + ref_delta;
        assert(val >= 0);
        assert(val < 16383);

        chunk->blockers[curr.tile_r][curr.tile_c] = val;
        chunk->factions[faction_id][curr.tile_r][curr.tile_c] += ref_delta;
        if(is_static)
            chunk->static_blockers[curr.tile_r][curr.tile_c] += ref_delta;

        if(val == 0 && prev_val > 0)
            chunk->freed_gen[curr.tile_r / FREED_CELL_TILES][curr.tile_c / FREED_CELL_TILES]++;
        /* The tile changed states between occupied/non-occupied */
        if(!!val != !!prev_val && !dirtied) {

            int ret;
            uint32_t key = ((((uint32_t)chunk_r) & 0xffff) << 16)
                          | (((uint32_t)chunk_c) & 0xffff);

            kh_put(coord, set, key, &ret);
            assert(ret != -1);

            priv->local_islands_dirty[layer] = true;
            priv->edge_chunks_dirty[layer] = true;
            dirtied = true;
        }
    }
}

static void n_update_blockers_circle_ground(struct nav_private *priv, vec2_t xz_pos, float range, 
                                            int faction_id, vec3_t map_pos, int ref_delta,
                                            bool dilate)
{
    struct tile_desc tds[1024];
    int ntds = M_Tile_AllUnderCircle(n_res(priv), xz_pos, range, map_pos, tds, ARR_SIZE(tds));
    n_update_blockers(priv, NAV_LAYER_GROUND_1X1, faction_id, tds, ntds, ref_delta, false);

    /* A movable blocker is another unit standing in the way rather than geometry.
     * The rings exist so a wide unit is guaranteed to clear a corner of the
     * terrain; applied to a neighbour they make it a tile thicker than its body
     * on every layer above 1X1, which is enough for a crowd to seal the gaps it
     * would otherwise leave. Unit spacing is resolved by the velocity solve, so
     * the body itself is all the field needs to know about.
     */
    if(!dilate) {
        n_update_blockers(priv, NAV_LAYER_GROUND_3X3, faction_id, tds, ntds, ref_delta, false);
        n_update_blockers(priv, NAV_LAYER_GROUND_5X5, faction_id, tds, ntds, ref_delta, false);
        n_update_blockers(priv, NAV_LAYER_GROUND_7X7, faction_id, tds, ntds, ref_delta, false);
        return;
    }

    struct tile_desc outline3x3[1024];
    int noutline3x3 = M_Tile_Contour(ntds, tds, n_res(priv), outline3x3, ARR_SIZE(outline3x3));
    n_update_blockers(priv, NAV_LAYER_GROUND_3X3, faction_id, tds, ntds, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_GROUND_3X3, faction_id, outline3x3, noutline3x3, ref_delta, false);

    struct tile_desc outline5x5[1024];
    int noutline5x5 = M_Tile_Contour(noutline3x3, outline3x3, n_res(priv), outline5x5, 
        ARR_SIZE(outline5x5));
    n_update_blockers(priv, NAV_LAYER_GROUND_5X5, faction_id, tds, ntds, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_GROUND_5X5, faction_id, outline3x3, noutline3x3, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_GROUND_5X5, faction_id, outline5x5, noutline5x5, ref_delta, false);

    struct tile_desc outline7x7[1024];
    int noutline7x7 = M_Tile_Contour(noutline5x5, outline5x5, n_res(priv), outline7x7, 
        ARR_SIZE(outline7x7));
    n_update_blockers(priv, NAV_LAYER_GROUND_7X7, faction_id, tds, ntds, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_GROUND_7X7, faction_id, outline3x3, noutline3x3, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_GROUND_7X7, faction_id, outline5x5, noutline5x5, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_GROUND_7X7, faction_id, outline7x7, noutline7x7, ref_delta, false);
}

static void n_update_blockers_circle_water(struct nav_private *priv, vec2_t xz_pos, float range, 
                                           int faction_id, vec3_t map_pos, int ref_delta,
                                            bool dilate)
{
    struct tile_desc tds[1024];
    int ntds = M_Tile_AllUnderCircle(n_res(priv), xz_pos, range, map_pos, tds, ARR_SIZE(tds));
    n_update_blockers(priv, NAV_LAYER_WATER_1X1, faction_id, tds, ntds, ref_delta, false);

    /* A movable blocker is another unit standing in the way rather than geometry.
     * The rings exist so a wide unit is guaranteed to clear a corner of the
     * terrain; applied to a neighbour they make it a tile thicker than its body
     * on every layer above 1X1, which is enough for a crowd to seal the gaps it
     * would otherwise leave. Unit spacing is resolved by the velocity solve, so
     * the body itself is all the field needs to know about.
     */
    if(!dilate) {
        n_update_blockers(priv, NAV_LAYER_WATER_3X3, faction_id, tds, ntds, ref_delta, false);
        n_update_blockers(priv, NAV_LAYER_WATER_5X5, faction_id, tds, ntds, ref_delta, false);
        n_update_blockers(priv, NAV_LAYER_WATER_7X7, faction_id, tds, ntds, ref_delta, false);
        return;
    }

    struct tile_desc outline3x3[1024];
    int noutline3x3 = M_Tile_Contour(ntds, tds, n_res(priv), outline3x3, ARR_SIZE(outline3x3));
    n_update_blockers(priv, NAV_LAYER_WATER_3X3, faction_id, tds, ntds, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_WATER_3X3, faction_id, outline3x3, noutline3x3, ref_delta, false);

    struct tile_desc outline5x5[1024];
    int noutline5x5 = M_Tile_Contour(noutline3x3, outline3x3, n_res(priv), outline5x5, 
        ARR_SIZE(outline5x5));
    n_update_blockers(priv, NAV_LAYER_WATER_5X5, faction_id, tds, ntds, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_WATER_5X5, faction_id, outline3x3, noutline3x3, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_WATER_5X5, faction_id, outline5x5, noutline5x5, ref_delta, false);

    struct tile_desc outline7x7[1024];
    int noutline7x7 = M_Tile_Contour(noutline5x5, outline5x5, n_res(priv), outline7x7, 
        ARR_SIZE(outline7x7));
    n_update_blockers(priv, NAV_LAYER_WATER_7X7, faction_id, tds, ntds, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_WATER_7X7, faction_id, outline3x3, noutline3x3, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_WATER_7X7, faction_id, outline5x5, noutline5x5, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_WATER_7X7, faction_id, outline7x7, noutline7x7, ref_delta, false);
}

static void n_update_blockers_circle_air(struct nav_private *priv, vec2_t xz_pos, float range, 
                                         int faction_id, vec3_t map_pos, int ref_delta,
                                            bool dilate)
{
    struct tile_desc tds[1024];
    int ntds = M_Tile_AllUnderCircle(n_res(priv), xz_pos, range, map_pos, tds, ARR_SIZE(tds));
    n_update_blockers(priv, NAV_LAYER_AIR_1X1, faction_id, tds, ntds, ref_delta, false);

    /* A movable blocker is another unit standing in the way rather than geometry.
     * The rings exist so a wide unit is guaranteed to clear a corner of the
     * terrain; applied to a neighbour they make it a tile thicker than its body
     * on every layer above 1X1, which is enough for a crowd to seal the gaps it
     * would otherwise leave. Unit spacing is resolved by the velocity solve, so
     * the body itself is all the field needs to know about.
     */
    if(!dilate) {
        n_update_blockers(priv, NAV_LAYER_AIR_3X3, faction_id, tds, ntds, ref_delta, false);
        n_update_blockers(priv, NAV_LAYER_AIR_5X5, faction_id, tds, ntds, ref_delta, false);
        n_update_blockers(priv, NAV_LAYER_AIR_7X7, faction_id, tds, ntds, ref_delta, false);
        return;
    }

    struct tile_desc outline3x3[1024];
    int noutline3x3 = M_Tile_Contour(ntds, tds, n_res(priv), outline3x3, ARR_SIZE(outline3x3));
    n_update_blockers(priv, NAV_LAYER_AIR_3X3, faction_id, tds, ntds, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_AIR_3X3, faction_id, outline3x3, noutline3x3, ref_delta, false);

    struct tile_desc outline5x5[1024];
    int noutline5x5 = M_Tile_Contour(noutline3x3, outline3x3, n_res(priv), outline5x5, 
        ARR_SIZE(outline5x5));
    n_update_blockers(priv, NAV_LAYER_AIR_5X5, faction_id, tds, ntds, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_AIR_5X5, faction_id, outline3x3, noutline3x3, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_AIR_5X5, faction_id, outline5x5, noutline5x5, ref_delta, false);

    struct tile_desc outline7x7[1024];
    int noutline7x7 = M_Tile_Contour(noutline5x5, outline5x5, n_res(priv), outline7x7, 
        ARR_SIZE(outline7x7));
    n_update_blockers(priv, NAV_LAYER_AIR_7X7, faction_id, tds, ntds, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_AIR_7X7, faction_id, outline3x3, noutline3x3, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_AIR_7X7, faction_id, outline5x5, noutline5x5, ref_delta, false);
    n_update_blockers(priv, NAV_LAYER_AIR_7X7, faction_id, outline7x7, noutline7x7, ref_delta, false);
}

static void n_update_reserved(struct nav_private *priv, enum nav_layer layer,
                              struct tile_desc *tds, size_t ntds, int ref_delta)
{
    if(!(priv->layer_mask & (1u << layer)))
        return;

    for(int i = 0; i < ntds; i++) {

        struct tile_desc curr = tds[i];
        if(curr.chunk_r < priv->window.min_r || curr.chunk_r > priv->window.max_r
        || curr.chunk_c < priv->window.min_c || curr.chunk_c > priv->window.max_c)
            continue;

        struct nav_chunk *chunk =
            &priv->chunks[layer][IDX(curr.chunk_r, priv->width, curr.chunk_c)];
        assert(ref_delta < 0 ? chunk->reserved[curr.tile_r][curr.tile_c] >= -ref_delta : true);
        chunk->reserved[curr.tile_r][curr.tile_c] += ref_delta;
    }
}

/* A reservation is the stamp the body will make once parked: the disc on the
 * class's 1X1 layer and the disc plus one ring per width step on the wider
 * ones, matching n_update_blockers_circle_*.
 */
static void n_update_reserved_circle(struct nav_private *priv, vec2_t xz_pos, float range,
                                     vec3_t map_pos, int ref_delta,
                                     const enum nav_layer layers[4])
{
    struct tile_desc tds[1024];
    int ntds = M_Tile_AllUnderCircle(n_res(priv), xz_pos, range, map_pos, tds, ARR_SIZE(tds));

    struct tile_desc outlines[3][1024];
    size_t noutlines[3];
    noutlines[0] = M_Tile_Contour(ntds, tds, n_res(priv), outlines[0], ARR_SIZE(outlines[0]));
    noutlines[1] = M_Tile_Contour(noutlines[0], outlines[0], n_res(priv), outlines[1],
        ARR_SIZE(outlines[1]));
    noutlines[2] = M_Tile_Contour(noutlines[1], outlines[1], n_res(priv), outlines[2],
        ARR_SIZE(outlines[2]));

    for(int i = 0; i < 4; i++) {
        n_update_reserved(priv, layers[i], tds, ntds, ref_delta);
        for(int ring = 0; ring < i; ring++) {
            n_update_reserved(priv, layers[i], outlines[ring], noutlines[ring], ref_delta);
        }
    }
}

static void n_update_reserved_class(struct nav_private *priv, vec2_t xz_pos, float range,
                                    enum nav_layer layer, vec3_t map_pos, int ref_delta)
{
    static const enum nav_layer ground[4] = {
        NAV_LAYER_GROUND_1X1, NAV_LAYER_GROUND_3X3, NAV_LAYER_GROUND_5X5, NAV_LAYER_GROUND_7X7
    };
    static const enum nav_layer water[4] = {
        NAV_LAYER_WATER_1X1, NAV_LAYER_WATER_3X3, NAV_LAYER_WATER_5X5, NAV_LAYER_WATER_7X7
    };
    static const enum nav_layer air[4] = {
        NAV_LAYER_AIR_1X1, NAV_LAYER_AIR_3X3, NAV_LAYER_AIR_5X5, NAV_LAYER_AIR_7X7
    };
    if(layer >= NAV_LAYER_AIR_1X1) {
        n_update_reserved_circle(priv, xz_pos, range, map_pos, ref_delta, air);
    }else{
        n_update_reserved_circle(priv, xz_pos, range, map_pos, ref_delta, water);
        n_update_reserved_circle(priv, xz_pos, range, map_pos, ref_delta, ground);
    }
}

static void n_update_blockers_obb_ground(struct nav_private *priv, const struct obb *obb, 
                                         int faction_id, vec3_t map_pos, int ref_delta)
{
    struct tile_desc tds[1024];
    int ntds = M_Tile_AllUnderObj(map_pos, n_res(priv), obb, tds, ARR_SIZE(tds));
    n_update_blockers(priv, NAV_LAYER_GROUND_1X1, faction_id, tds, ntds, ref_delta, true);

    struct tile_desc outline3x3[1024];
    int noutline3x3 = M_Tile_Contour(ntds, tds, n_res(priv), outline3x3, ARR_SIZE(outline3x3));
    n_update_blockers(priv, NAV_LAYER_GROUND_3X3, faction_id, tds, ntds, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_GROUND_3X3, faction_id, outline3x3, noutline3x3, ref_delta, true);

    struct tile_desc outline5x5[1024];
    int noutline5x5 = M_Tile_Contour(noutline3x3, outline3x3, n_res(priv), outline5x5, ARR_SIZE(outline5x5));
    n_update_blockers(priv, NAV_LAYER_GROUND_5X5, faction_id, tds, ntds, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_GROUND_5X5, faction_id, outline3x3, noutline3x3, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_GROUND_5X5, faction_id, outline5x5, noutline5x5, ref_delta, true);

    struct tile_desc outline7x7[1024];
    int noutline7x7 = M_Tile_Contour(noutline5x5, outline5x5, n_res(priv), outline7x7, ARR_SIZE(outline7x7));
    n_update_blockers(priv, NAV_LAYER_GROUND_7X7, faction_id, tds, ntds, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_GROUND_7X7, faction_id, outline3x3, noutline3x3, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_GROUND_7X7, faction_id, outline5x5, noutline5x5, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_GROUND_7X7, faction_id, outline7x7, noutline7x7, ref_delta, true);
}

static void n_update_blockers_obb_water(struct nav_private *priv, const struct obb *obb, 
                                        int faction_id, vec3_t map_pos, int ref_delta)
{
    struct tile_desc tds[1024];
    int ntds = M_Tile_AllUnderObj(map_pos, n_res(priv), obb, tds, ARR_SIZE(tds));
    n_update_blockers(priv, NAV_LAYER_WATER_1X1, faction_id, tds, ntds, ref_delta, true);

    struct tile_desc outline3x3[1024];
    int noutline3x3 = M_Tile_Contour(ntds, tds, n_res(priv), outline3x3, ARR_SIZE(outline3x3));
    n_update_blockers(priv, NAV_LAYER_WATER_3X3, faction_id, tds, ntds, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_WATER_3X3, faction_id, outline3x3, noutline3x3, ref_delta, true);

    struct tile_desc outline5x5[1024];
    int noutline5x5 = M_Tile_Contour(noutline3x3, outline3x3, n_res(priv), outline5x5, ARR_SIZE(outline5x5));
    n_update_blockers(priv, NAV_LAYER_WATER_5X5, faction_id, tds, ntds, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_WATER_5X5, faction_id, outline3x3, noutline3x3, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_WATER_5X5, faction_id, outline5x5, noutline5x5, ref_delta, true);

    struct tile_desc outline7x7[1024];
    int noutline7x7 = M_Tile_Contour(noutline5x5, outline5x5, n_res(priv), outline7x7, ARR_SIZE(outline7x7));
    n_update_blockers(priv, NAV_LAYER_WATER_7X7, faction_id, tds, ntds, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_WATER_7X7, faction_id, outline3x3, noutline3x3, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_WATER_7X7, faction_id, outline5x5, noutline5x5, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_WATER_7X7, faction_id, outline7x7, noutline7x7, ref_delta, true);
}

static void n_update_blockers_obb_air(struct nav_private *priv, const struct obb *obb, 
                                      int faction_id, vec3_t map_pos, int ref_delta)
{
    struct tile_desc tds[1024];
    int ntds = M_Tile_AllUnderObj(map_pos, n_res(priv), obb, tds, ARR_SIZE(tds));
    n_update_blockers(priv, NAV_LAYER_AIR_1X1, faction_id, tds, ntds, ref_delta, true);

    struct tile_desc outline3x3[1024];
    int noutline3x3 = M_Tile_Contour(ntds, tds, n_res(priv), outline3x3, ARR_SIZE(outline3x3));
    n_update_blockers(priv, NAV_LAYER_AIR_3X3, faction_id, tds, ntds, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_AIR_3X3, faction_id, outline3x3, noutline3x3, ref_delta, true);

    struct tile_desc outline5x5[1024];
    int noutline5x5 = M_Tile_Contour(noutline3x3, outline3x3, n_res(priv), outline5x5, ARR_SIZE(outline5x5));
    n_update_blockers(priv, NAV_LAYER_AIR_5X5, faction_id, tds, ntds, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_AIR_5X5, faction_id, outline3x3, noutline3x3, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_AIR_5X5, faction_id, outline5x5, noutline5x5, ref_delta, true);

    struct tile_desc outline7x7[1024];
    int noutline7x7 = M_Tile_Contour(noutline5x5, outline5x5, n_res(priv), outline7x7, ARR_SIZE(outline7x7));
    n_update_blockers(priv, NAV_LAYER_AIR_7X7, faction_id, tds, ntds, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_AIR_7X7, faction_id, outline3x3, noutline3x3, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_AIR_7X7, faction_id, outline5x5, noutline5x5, ref_delta, true);
    n_update_blockers(priv, NAV_LAYER_AIR_7X7, faction_id, outline7x7, noutline7x7, ref_delta, true);
}

static uint64_t n_soft_ref_key(enum nav_layer layer, struct tile_desc td, int faction_id)
{
    return (((uint64_t)layer          & 0xff)   << 56)
         | (((uint64_t)td.chunk_r     & 0xffff) << 40)
         | (((uint64_t)td.chunk_c     & 0xffff) << 24)
         | (((uint64_t)td.tile_r      & 0xff)   << 16)
         | (((uint64_t)td.tile_c      & 0xff)   <<  8)
         | (((uint64_t)faction_id     & 0xff)   <<  0);
}

static void n_update_soft_blocks(struct nav_private *priv, enum nav_layer layer, int faction_id,
                                 struct tile_desc *tds, size_t ntds, int ref_delta)
{
    if(!(priv->layer_mask & (1u << layer)))
        return;

    for(int i = 0; i < ntds; i++) {

        struct tile_desc curr = tds[i];
        if(curr.chunk_r < priv->window.min_r || curr.chunk_r > priv->window.max_r
        || curr.chunk_c < priv->window.min_c || curr.chunk_c > priv->window.max_c)
            continue;

        uint64_t key = n_soft_ref_key(layer, curr, faction_id);
        khiter_t k = kh_get(softref, priv->soft_refs, key);
        int refs = (k == kh_end(priv->soft_refs)) ? 0 : kh_value(priv->soft_refs, k);
        assert(refs + ref_delta >= 0);
        refs = MAX(refs + ref_delta, 0);

        if(refs == 0) {
            if(k != kh_end(priv->soft_refs))
                kh_del(softref, priv->soft_refs, k);
        }else{
            int status;
            k = kh_put(softref, priv->soft_refs, key, &status);
            if(status == -1)
                continue;
            kh_value(priv->soft_refs, k) = refs;
        }

        struct nav_chunk *chunk =
            &priv->chunks[layer][IDX(curr.chunk_r, priv->width, curr.chunk_c)];
        uint16_t prev = chunk->soft_blocks[curr.tile_r][curr.tile_c];
        if(refs) {
            chunk->soft_blocks[curr.tile_r][curr.tile_c] |= (0x1 << faction_id);
        }else{
            chunk->soft_blocks[curr.tile_r][curr.tile_c] &= ~(0x1 << faction_id);
        }
        if(chunk->soft_blocks[curr.tile_r][curr.tile_c] == prev)
            continue;

        /* The fields over the chunk are stale and its new state is to be published */
        int ret;
        uint32_t chunk_key = ((((uint32_t)curr.chunk_r) & 0xffff) << 16)
                           | (((uint32_t)curr.chunk_c) & 0xffff);
        kh_put(coord, priv->dirty_chunks[layer], chunk_key, &ret);
        assert(ret != -1);
    }
}

/* A reservation covers the same tiles on every layer as the blockers of a
 * building with the same footprint, matching n_update_blockers_obb_*.
 */
static void n_update_soft_blocks_obb(struct nav_private *priv, const struct obb *obb,
                                     int faction_id, vec3_t map_pos, int ref_delta,
                                     const enum nav_layer layers[4])
{
    struct tile_desc tds[1024];
    int ntds = M_Tile_AllUnderObj(map_pos, n_res(priv), obb, tds, ARR_SIZE(tds));

    struct tile_desc outlines[3][1024];
    size_t noutlines[3];
    noutlines[0] = M_Tile_Contour(ntds, tds, n_res(priv), outlines[0], ARR_SIZE(outlines[0]));
    noutlines[1] = M_Tile_Contour(noutlines[0], outlines[0], n_res(priv), outlines[1],
        ARR_SIZE(outlines[1]));
    noutlines[2] = M_Tile_Contour(noutlines[1], outlines[1], n_res(priv), outlines[2],
        ARR_SIZE(outlines[2]));

    for(int i = 0; i < 4; i++) {
        n_update_soft_blocks(priv, layers[i], faction_id, tds, ntds, ref_delta);
        for(int ring = 0; ring < i; ring++) {
            n_update_soft_blocks(priv, layers[i], faction_id, outlines[ring], noutlines[ring],
                ref_delta);
        }
    }
}

static void n_update_soft_blocks_class(struct nav_private *priv, const struct obb *obb,
                                       int faction_id, uint32_t flags, vec3_t map_pos,
                                       int ref_delta)
{
    static const enum nav_layer ground[4] = {
        NAV_LAYER_GROUND_1X1, NAV_LAYER_GROUND_3X3, NAV_LAYER_GROUND_5X5, NAV_LAYER_GROUND_7X7
    };
    static const enum nav_layer water[4] = {
        NAV_LAYER_WATER_1X1, NAV_LAYER_WATER_3X3, NAV_LAYER_WATER_5X5, NAV_LAYER_WATER_7X7
    };
    static const enum nav_layer air[4] = {
        NAV_LAYER_AIR_1X1, NAV_LAYER_AIR_3X3, NAV_LAYER_AIR_5X5, NAV_LAYER_AIR_7X7
    };
    if(faction_id < 0 || faction_id >= MAX_FACTIONS)
        return;
    if(flags & ENTITY_FLAG_AIR) {
        n_update_soft_blocks_obb(priv, obb, faction_id, map_pos, ref_delta, air);
    }else{
        n_update_soft_blocks_obb(priv, obb, faction_id, map_pos, ref_delta, water);
        n_update_soft_blocks_obb(priv, obb, faction_id, map_pos, ref_delta, ground);
    }
}

static int chebyshev_dist(struct tile_desc a, struct tile_desc b)
{
    int dr = abs(
        (a.chunk_r * FIELD_RES_R + a.tile_r)
      - (b.chunk_r * FIELD_RES_R + b.tile_r)
    );
    int dc = abs(
        (a.chunk_c * FIELD_RES_C + a.tile_c)
      - (b.chunk_c * FIELD_RES_C + b.tile_c)
    );
    return MAX(dr, dc);
}

static bool tile_touches_any(struct tile_desc td, size_t ntiles, const struct tile_desc tds[])
{
    for(int i = 0; i < ntiles; i++) {
        if(chebyshev_dist(td, tds[i]) <= 1)
            return true;
    }
    return false;
}

/* The tiles a search outward from a tile has reached: a bit each for those
 * about where it set out, and one for every tile of the map once it goes
 * further */
#define VISITED_WINDOW (128)

struct visited_tiles{
    struct map_resolution res;
    int                   r0, c0;
    uint64_t              near[VISITED_WINDOW * VISITED_WINDOW / 64];
    uint64_t             *far;
    bool                  far_failed;
};

static void visited_init(struct visited_tiles *v, struct map_resolution res, struct tile_desc centre)
{
    v->res = res;
    v->r0 = centre.chunk_r * res.tile_h + centre.tile_r - VISITED_WINDOW / 2;
    v->c0 = centre.chunk_c * res.tile_w + centre.tile_c - VISITED_WINDOW / 2;
    memset(v->near, 0, sizeof(v->near));
    v->far = NULL;
    v->far_failed = false;
}

static void visited_destroy(struct visited_tiles *v)
{
    PF_FREE(v->far);
}

/* Marks the tile at a row and column of the whole map as reached. False where
 * it already was */
static inline bool visited_reach(struct visited_tiles *v, int r, int c)
{
    unsigned nr = r - v->r0, nc = c - v->c0;
    uint64_t *word, bit;

    if(nr < VISITED_WINDOW && nc < VISITED_WINDOW) {
        word = &v->near[(nr * VISITED_WINDOW + nc) / 64];
        bit = 1ull << (nc % 64);
    }else{
        if(!v->far) {
            if(v->far_failed)
                return false;
            size_t ntiles = v->res.chunk_w * v->res.tile_w * v->res.chunk_h * v->res.tile_h;
            v->far = PF_CALLOC((ntiles + 63) / 64, sizeof(uint64_t));
            v->far_failed = (v->far == NULL);
            if(!v->far)
                return false;
        }
        size_t idx = (size_t)r * v->res.chunk_w * v->res.tile_w + c;
        word = &v->far[idx / 64];
        bit = 1ull << (idx % 64);
    }
    if(*word & bit)
        return false;
    *word |= bit;
    return true;
}

/* A set of the map's tiles, a bit each over the rectangle that bounds them */
struct tile_set{
    struct map_resolution res;
    int                   r0, c0;
    int                   nrows, ncols;
    uint64_t             *bits;
};

/* An empty set that can hold the tiles within 'margin' of the given ones */
static bool tile_set_init(struct tile_set *set, struct map_resolution res, size_t ntiles,
                          const struct tile_desc tds[], int margin)
{
    int rmin = INT_MAX, cmin = INT_MAX, rmax = INT_MIN, cmax = INT_MIN;
    for(int i = 0; i < ntiles; i++) {
        int r = tds[i].chunk_r * res.tile_h + tds[i].tile_r;
        int c = tds[i].chunk_c * res.tile_w + tds[i].tile_c;
        rmin = MIN(rmin, r);
        cmin = MIN(cmin, c);
        rmax = MAX(rmax, r);
        cmax = MAX(cmax, c);
    }
    set->res = res;
    set->r0 = rmin - margin;
    set->c0 = cmin - margin;
    set->nrows = (ntiles > 0) ? rmax - rmin + 1 + 2 * margin : 0;
    set->ncols = (ntiles > 0) ? cmax - cmin + 1 + 2 * margin : 0;
    set->bits = PF_CALLOC((set->nrows * set->ncols + 63) / 64 + 1, sizeof(uint64_t));
    return (set->bits != NULL);
}

static void tile_set_destroy(struct tile_set *set)
{
    PF_FREE(set->bits);
}

static int tile_set_idx(const struct tile_set *set, int abs_r, int abs_c)
{
    int r = abs_r - set->r0;
    int c = abs_c - set->c0;
    if(r < 0 || r >= set->nrows || c < 0 || c >= set->ncols)
        return -1;
    return r * set->ncols + c;
}

static void tile_set_add(struct tile_set *set, struct tile_desc td)
{
    int idx = tile_set_idx(set, td.chunk_r * set->res.tile_h + td.tile_r,
        td.chunk_c * set->res.tile_w + td.tile_c);
    assert(idx >= 0);
    set->bits[idx / 64] |= (1ull << (idx % 64));
}

static bool tile_set_has(const struct tile_set *set, int abs_r, int abs_c)
{
    int idx = tile_set_idx(set, abs_r, abs_c);
    if(idx < 0)
        return false;
    return set->bits[idx / 64] & (1ull << (idx % 64));
}

/* A tile by its row and column of the whole map, as the searches step from one to
 * the next: the chunk that holds it, and its place there */
struct abs_tile{
    const struct nav_chunk *chunk;
    int                     r, c;
};

static inline struct abs_tile n_abs_tile(const struct nav_private *priv, enum nav_layer layer,
                                         unsigned abs_r, unsigned abs_c)
{
    return (struct abs_tile){
        &priv->chunks[layer][IDX(abs_r / FIELD_RES_R, priv->width, abs_c / FIELD_RES_C)],
        abs_r % FIELD_RES_R,
        abs_c % FIELD_RES_C
    };
}

static struct coord n_abs_coord(struct tile_desc td)
{
    return (struct coord){
        td.chunk_r * FIELD_RES_R + td.tile_r,
        td.chunk_c * FIELD_RES_C + td.tile_c
    };
}

/* The closest tiles of the island to the target tile, searched outward from it.
 * Standing bodies are passed over, so that a tile beyond a crowd is found;
 * walls are not, save those of 'through', the footprint the search sets out
 * from, so that no tile is found on the far side of a wall or of the building
 * next door */
static int n_closest_island_tiles(const struct nav_private *priv, 
                                  enum nav_layer layer, struct tile_desc target, 
                                  uint16_t global_iid, bool ignore_blockers,
                                  const struct tile_set *through,
                                  struct tile_desc *out, int maxout)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    const int nrows = priv->height * FIELD_RES_R;
    const int ncols = priv->width * FIELD_RES_C;
    struct coord from = n_abs_coord(target);

    /* Not a flag for every tile of the map: the search mostly ends a few
     * tiles out, and clearing the map's worth each time was most of its cost */
    struct visited_tiles visited;
    visited_init(&visited, res, target);
    visited_reach(&visited, from.r, from.c);

    queue_coord_t frontier;
    queue_coord_init(&frontier, 1024);
    queue_coord_push(&frontier, &from);

    int ret = 0;
    int first_mh_dist = -1;

    static const struct coord deltas[] = {
        { 0, -1},
        { 0, +1},
        {-1,  0},
        {+1,  0},
        {-1, -1},
        {-1,  1},
        { 1, -1},
        { 1,  1},
    };

    while(queue_size(frontier) > 0) {
    
        struct coord curr;
        queue_coord_pop(&frontier, &curr);

        for(int i = 0; i < ARR_SIZE(deltas); i++) {
        
            struct coord neighb = {curr.r + deltas[i].r, curr.c + deltas[i].c};
            if(neighb.r < 0 || neighb.r >= nrows || neighb.c < 0 || neighb.c >= ncols)
                continue;
            if(!visited_reach(&visited, neighb.r, neighb.c))
                continue;

            struct abs_tile tile = n_abs_tile(priv, layer, neighb.r, neighb.c);
            bool skip = (tile.chunk->islands[tile.r][tile.c] != global_iid)
                     || (!ignore_blockers && tile.chunk->blockers[tile.r][tile.c] > 0);

            int mh_dist = abs(neighb.r - from.r) + abs(neighb.c - from.c);
            if(first_mh_dist > 0 && mh_dist > first_mh_dist)
                goto done; /* The mh distance is strictly increasing as we go outwards */

            if(!skip) {
            
                assert(ret < maxout);
                out[ret++] = (struct tile_desc){
                    neighb.r / FIELD_RES_R, neighb.c / FIELD_RES_C, tile.r, tile.c
                };

                if(first_mh_dist == -1)
                    first_mh_dist = mh_dist;
                if(ret == maxout)
                    goto done;
            }

            /* Without tiles to go through, a search that sets out inside a wall
             * goes through that wall until it is out: walled tiles are only
             * reached from walled ones back to the start */
            if(n_tile_walled(tile.chunk, tile.r, tile.c)) {
                if(through) {
                    if(!tile_set_has(through, neighb.r, neighb.c))
                        continue;
                }else{
                    struct abs_tile prev = n_abs_tile(priv, layer, curr.r, curr.c);
                    if(!n_tile_walled(prev.chunk, prev.r, prev.c))
                        continue;
                }
            }
            queue_coord_push(&frontier, &neighb);
        }
    }

done:
    visited_destroy(&visited);
    queue_coord_destroy(&frontier);
    return ret; 
}

/* Road cells make the costs uneven, so a chunk with roads needs a proper 
 * Dijkstra flood where a plain breadth-first one did. */
static void n_build_road_portal_travel_index(struct nav_chunk *chunk)
{
    pq_coord_t frontier;
    pq_coord_init(&frontier);

    for(int pi = 0; pi < chunk->num_portals; pi++) {

        float dist[FIELD_RES_R][FIELD_RES_C];
        for(int r = 0; r < FIELD_RES_R; r++) {
        for(int c = 0; c < FIELD_RES_C; c++) {

            dist[r][c] = FLT_MAX;
            chunk->portal_travel_costs[pi][r][c] = PORTAL_COST_UNREACHABLE;
        }}

        const struct portal *port = &chunk->portals[pi];
        for(int r = port->endpoints[0].r; r <= port->endpoints[1].r; r++) {
        for(int c = port->endpoints[0].c; c <= port->endpoints[1].c; c++) {

            dist[r][c] = 0.0f;
            pq_coord_push(&frontier, 0.0f, (struct coord){r, c});
        }}

        while(pq_size(&frontier) > 0) {

            float cost;
            struct coord curr;
            pq_coord_top_prio(&frontier, &cost);
            pq_coord_pop(&frontier, &curr);
            if(cost > dist[curr.r][curr.c])
                continue;

            chunk->portal_travel_costs[pi][curr.r][curr.c] = portal_cost_pack(cost);

            struct coord neighbours[8];
            float costs[8];
            int num_neighbours = N_GridNeighbours(chunk->cost_base, chunk->road, curr, 
                neighbours, costs);

            for(int i = 0; i < num_neighbours; i++) {

                struct coord next = neighbours[i];
                float next_cost = cost + costs[i];
                if(next_cost >= dist[next.r][next.c])
                    continue;
                dist[next.r][next.c] = next_cost;
                pq_coord_push(&frontier, next_cost, next);
            }
        }
    }

    pq_coord_destroy(&frontier);
}

static void n_build_portal_travel_index(struct nav_chunk *chunk)
{
    if(chunk->nroad > 0) {
        n_build_road_portal_travel_index(chunk);
        return;
    }

    queue_cc_t frontier;
    queue_cc_init(&frontier, 1024);

    for(int pi = 0; pi < chunk->num_portals; pi++) {

        bool visited[FIELD_RES_R][FIELD_RES_C] = {0};
        assert(queue_size(frontier) == 0);

        for(int r = 0; r < FIELD_RES_R; r++) {
        for(int c = 0; c < FIELD_RES_C; c++) {

            chunk->portal_travel_costs[pi][r][c] = PORTAL_COST_UNREACHABLE;
        }}

        const struct portal *port = &chunk->portals[pi];
        for(int r = port->endpoints[0].r; r <= port->endpoints[1].r; r++) {
        for(int c = port->endpoints[0].c; c <= port->endpoints[1].c; c++) {

            struct cost_coord cc = (struct cost_coord){0.0f, (struct coord){r,c}};
            queue_cc_push(&frontier, &cc);
            visited[r][c] = true;
        }}

        while(queue_size(frontier) > 0) {

            struct cost_coord curr;
            queue_cc_pop(&frontier, &curr);

            chunk->portal_travel_costs[pi][curr.coord.r][curr.coord.c] = portal_cost_pack(curr.cost);

            struct coord neighbours[8];
            float costs[8];
            int num_neighbours = N_GridNeighbours(chunk->cost_base, NULL, curr.coord, neighbours, costs);

            for(int i = 0; i < num_neighbours; i++) {

                if(visited[neighbours[i].r][neighbours[i].c])
                    continue;

                struct cost_coord cc = (struct cost_coord){curr.cost + costs[i], neighbours[i]};
                queue_cc_push(&frontier, &cc);
                visited[neighbours[i].r][neighbours[i].c] = true;
            }
        }
    }

    queue_cc_destroy(&frontier);
}

/* The cost of the cheapest way from anywhere on the portal to every tile of its
 * chunk, as if the chunk had no roads */
static void n_plain_dist_from_portal(const struct nav_chunk *chunk, const struct portal *port,
                                     pq_coord_t *frontier, float out[FIELD_RES_R][FIELD_RES_C])
{
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {
        out[r][c] = FLT_MAX;
    }}

    for(int r = port->endpoints[0].r; r <= port->endpoints[1].r; r++) {
    for(int c = port->endpoints[0].c; c <= port->endpoints[1].c; c++) {
        out[r][c] = 0.0f;
        pq_coord_push(frontier, 0.0f, (struct coord){r, c});
    }}

    while(pq_size(frontier) > 0) {

        float cost;
        struct coord curr;
        pq_coord_top_prio(frontier, &cost);
        pq_coord_pop(frontier, &curr);
        if(cost > out[curr.r][curr.c])
            continue;

        struct coord neighbours[8];
        float costs[8];
        int num_neighbours = N_GridNeighbours(chunk->cost_base, NULL, curr, neighbours, costs);

        for(int i = 0; i < num_neighbours; i++) {

            struct coord next = neighbours[i];
            float next_cost = cost + costs[i];
            if(next_cost >= out[next.r][next.c])
                continue;
            out[next.r][next.c] = next_cost;
            pq_coord_push(frontier, next_cost, next);
        }
    }
}

/* Links the portals of a chunk with roads, from its travel index: the cost of
 * an edge is that of the cheapest way from anywhere on one portal to anywhere 
 * on the other. Roads split portals into narrow road crossings and wide spans
 * around them, whose midpoints can lie far from where they are crossed. 
 */
static void n_link_road_chunk_portals(struct nav_private *priv, struct nav_chunk *chunk,
                                      struct coord chunk_coord)
{
    int chunk_idx = IDX(chunk_coord.r, priv->width, chunk_coord.c);
    pq_coord_t frontier;
    pq_coord_init(&frontier);

    for(int i = 0; i < chunk->num_portals; i++) {

        struct portal *port = &chunk->portals[i];
        port->num_neighbours = 0;

        float plain[FIELD_RES_R][FIELD_RES_C];
        n_plain_dist_from_portal(chunk, port, &frontier, plain);

        for(int j = 0; j < chunk->num_portals; j++) {

            if(i == j)
                continue;
            const struct portal *other = &chunk->portals[j];
            uint16_t best = PORTAL_COST_UNREACHABLE;
            float best_plain = FLT_MAX;

            for(int r = other->endpoints[0].r; r <= other->endpoints[1].r; r++) {
            for(int c = other->endpoints[0].c; c <= other->endpoints[1].c; c++) {
                best = MIN(best, chunk->portal_travel_costs[i][r][c]);
                best_plain = MIN(best_plain, plain[r][c]);
            }}
            if(best == PORTAL_COST_UNREACHABLE)
                continue;

            port->edges[port->num_neighbours++] = (struct edge){
                EDGE_STATE_ACTIVE,
                portal_ref_make(chunk_idx, j),
                portal_cost_unpack(best),
                best_plain
            };
        }
    }
    pq_coord_destroy(&frontier);
}

static const struct portal *n_closest_reachable_portal(const struct nav_chunk *chunk, 
                                                       struct coord start, bool unblocked)
{
    const struct portal *ret = NULL;
    float min_cost = FLT_MAX;

    for(int i = 0; i < chunk->num_portals; i++) {

        const struct portal *curr = &chunk->portals[i];
        float cost = portal_cost_unpack(chunk->portal_travel_costs[i][start.r][start.c]);

        if(unblocked && !N_PortalReachableFromTile(curr, start, chunk))
            continue;

        if(cost < min_cost) {
            ret = curr;
            min_cost = cost;
        }
    }
    if(ret || unblocked)
        return ret;

    /* A tile blocked on this layer has no travel costs; take the nearest portal */
    for(int i = 0; i < chunk->num_portals; i++) {
        const struct portal *curr = &chunk->portals[i];
        int dr = abs((curr->endpoints[0].r + curr->endpoints[1].r) / 2 - start.r);
        int dc = abs((curr->endpoints[0].c + curr->endpoints[1].c) / 2 - start.c);
        float dist = MAX(dr, dc) + MIN(dr, dc) * 0.41421356f;
        if(dist < min_cost) {
            ret = curr;
            min_cost = dist;
        }
    }
    return ret;
}

static bool arr_contains(uint16_t *array, size_t size, int elem)
{
    for(int i = 0; i < size; i++) {
        if(array[i] == elem) 
            return true;
    }
    return false;
}

static const struct portal *n_closest_reachable_from_location(struct nav_private *priv, 
                                                              enum nav_layer layer,
                                                              const struct nav_chunk *chunk, 
                                                              struct tile_desc loc,
                                                              struct tile_desc *out_nearest)
{
    PERF_ENTER();

    /* Portals lie along the chunk's edges, so their tiles number at most the edges' lengths */
    struct tile_desc tiles[2 * (FIELD_RES_R + FIELD_RES_C)];
    struct portal_hop finishes[ARR_SIZE(tiles)];
    float costs[ARR_SIZE(tiles)];
    size_t ncand = 0;

    for(int i = 0; i < chunk->num_portals; i++) {

        uint16_t liids[64];
        size_t nliids = 0;
        const struct portal *port = &chunk->portals[i];

        for(int r = port->endpoints[0].r; r <= port->endpoints[1].r; r++) {
        for(int c = port->endpoints[0].c; c <= port->endpoints[1].c; c++) {

            struct tile_desc curr = (struct tile_desc){port->chunk.r, port->chunk.c, r, c};
            uint16_t curr_liid = chunk->local_islands[r][c];

            if(!arr_contains(liids, nliids, curr_liid) && nliids < ARR_SIZE(liids)) {
                liids[nliids++] = curr_liid;
                uint16_t end_liid = N_ClosestPathableLocalIsland(priv, chunk, curr);
                if(end_liid == ISLAND_NONE)
                    continue;
                assert(ncand < ARR_SIZE(tiles));
                tiles[ncand] = curr;
                finishes[ncand] = (struct portal_hop){port, end_liid};
                ncand++;
            }
        }}
    }

    /* Past a search from 'loc' that found no path, only the candidates it reached
     * can be; the search for them then ends once it has found them all
     */
    bool reached[ARR_SIZE(tiles)];
    if(AStar_PortalGraphLastReached(loc, finishes, ncand, priv, layer, reached)) {
        size_t nreached = 0;
        for(size_t i = 0; i < ncand; i++) {
            if(!reached[i])
                continue;
            tiles[nreached] = tiles[i];
            finishes[nreached] = finishes[i];
            nreached++;
        }
        ncand = nreached;
    }

    s_tick_diag.nastar++;
    AStar_PortalGraphCosts(loc, finishes, tiles, ncand, priv, layer, true, costs);

    float shortest_dist = FLT_MAX;
    const struct portal *ret = NULL;
    struct tile_desc nearest = {0};

    for(size_t i = 0; i < ncand; i++) {
        if(costs[i] < shortest_dist) {
            nearest = tiles[i];
            shortest_dist = costs[i];
            ret = finishes[i].portal;
        }
    }

    if(ret) {
        *out_nearest = nearest;
    }
    PERF_RETURN(ret);
}

static void chunk_bounds(vec3_t map_pos, struct coord chunk, 
                         vec2_t *out_xz_min, vec2_t *out_xz_max)
{
    out_xz_min->x = map_pos.x - (chunk.c + 1) * X_COORDS_PER_TILE * TILES_PER_CHUNK_WIDTH;
    out_xz_max->x = map_pos.x - (chunk.c + 0) * X_COORDS_PER_TILE * TILES_PER_CHUNK_WIDTH;

    out_xz_min->z = map_pos.z + (chunk.r + 0) * Z_COORDS_PER_TILE * TILES_PER_CHUNK_HEIGHT;
    out_xz_max->z = map_pos.z + (chunk.r + 1) * Z_COORDS_PER_TILE * TILES_PER_CHUNK_HEIGHT;
}

/* Every set bit in the returned value represents the index of a portal 
 * in the chunk that we can path to to find enemies on the other side. 
 */
static uint64_t n_enemy_seek_portalmask(const struct nav_private *priv, enum nav_layer layer,
                                        vec3_t map_pos, struct coord chunk, int faction_id)
{
    bool top = false, bot = false, left = false, right = false;

    uint32_t ents[1];
    vec2_t xz_min, xz_max;
    struct coord curr;

    if(chunk.r > 0) {

        curr = (struct coord){chunk.r - 1, chunk.c};
        chunk_bounds(map_pos, curr, &xz_min, &xz_max);

        top = (G_Pos_EntsInRectWithPred(xz_min, xz_max, ents, ARR_SIZE(ents), 
            enemy_ent, (void*)(uintptr_t)faction_id) > 0);
    }

    if(chunk.r < FIELD_RES_R-1) {

        curr = (struct coord){chunk.r + 1, chunk.c};
        chunk_bounds(map_pos, curr, &xz_min, &xz_max);

        bot = (G_Pos_EntsInRectWithPred(xz_min, xz_max, ents, ARR_SIZE(ents), 
            enemy_ent, (void*)(uintptr_t)faction_id) > 0);
    }

    if(chunk.c > 0) {

        curr = (struct coord){chunk.r, chunk.c - 1};
        chunk_bounds(map_pos, curr, &xz_min, &xz_max);

        left = (G_Pos_EntsInRectWithPred(xz_min, xz_max, ents, ARR_SIZE(ents), 
            enemy_ent, (void*)(uintptr_t)faction_id) > 0);
    }

    if(chunk.c < FIELD_RES_C-1) {

        curr = (struct coord){chunk.r, chunk.c + 1};
        chunk_bounds(map_pos, curr, &xz_min, &xz_max);

        right = (G_Pos_EntsInRectWithPred(xz_min, xz_max, ents, ARR_SIZE(ents), 
            enemy_ent, (void*)(uintptr_t)faction_id) > 0);
    }

    uint64_t ret = 0;
    const struct nav_chunk *nchunk = &priv->chunks[layer]
                                                  [IDX(chunk.r, priv->width, chunk.c)];

    for(int i = 0; i < nchunk->num_portals; i++) {

        const struct portal *curr = &nchunk->portals[i];

        if(top && curr->endpoints[0].r == 0 
               && curr->endpoints[1].r == 0)
            ret |= (((uint64_t)1) << i);

        if(bot && curr->endpoints[0].r == FIELD_RES_R-1 
               && curr->endpoints[1].r == FIELD_RES_R-1)
            ret |= (((uint64_t)1) << i);

        if(left && curr->endpoints[0].c == 0 
                && curr->endpoints[1].c == 0)
            ret |= (((uint64_t)1) << i);

        if(right && curr->endpoints[0].c == FIELD_RES_C-1 
                 && curr->endpoints[1].c == FIELD_RES_C-1)
            ret |= (((uint64_t)1) << i);
    }

    return ret;
}

/* Returns true if, in the abscence of any blockers, the tiles would be on the same local island */
static bool n_normally_reachable(const struct nav_chunk *chunk, struct coord a, struct coord b)
{
    for(int i = 0; i < chunk->num_portals; i++) {
    
        bool areach = (chunk->portal_travel_costs[i][a.r][a.c] != PORTAL_COST_UNREACHABLE);
        bool breach = (chunk->portal_travel_costs[i][b.r][b.c] != PORTAL_COST_UNREACHABLE);
        if(areach != breach)
            return false;
    }
    return true;
}

/* Returns true if the tile is blocked off from all portals by blockers */
static bool n_blocked_off(const struct nav_chunk *chunk, struct coord tile)
{
    for(int i = 0; i < chunk->num_portals; i++) {
        const struct portal *curr = &chunk->portals[i];
        if(N_PortalReachableFromTile(curr, tile, chunk))
            return false;
    }
    return true;
}

static bool n_moving_entity(uint32_t ent, void *arg)
{
    const uint16_t *factions = arg;
    if(factions && !(*factions & (0x1 << G_GetFactionID(ent))))
        return false;
    return !Move_Still(ent);
}

/* A site laying a road is marked over its tile from the start, and nothing
 * may be built over it before it is founded either */
static bool n_non_collidable_building(uint32_t ent, void *arg)
{
    uint32_t flags = G_FlagsGet(ent);
    return  (flags & (ENTITY_FLAG_BUILDING)
        && !(flags & (ENTITY_FLAG_COLLISION | ENTITY_FLAG_ZOMBIE))
        && (G_Building_IsFounded(ent) || G_Building_GetPathable(ent)));
}

static khash_t(td) *n_moving_entities_tileset(struct nav_private *priv, vec3_t map_pos, 
                                              const struct obb *area, const uint16_t *factions)
{
    assert(Sched_UsingBigStack());

    struct map_resolution res;
    N_GetResolution(priv, &res);

    vec2_t center_xz = (vec2_t){area->center.x, area->center.z};
    float radius = MAX(area->half_lengths[0] * 1.5f, area->half_lengths[2] * 1.5f);

    uint32_t ents[1024];
    size_t nents = G_Pos_EntsInCircleWithPred(center_xz, radius, ents, 
        ARR_SIZE(ents), n_moving_entity, (void*)factions);

    khash_t(td) *ret = kh_init(td);
    if(!ret)
        return NULL;

    for(int i = 0; i < nents; i++) {

        vec2_t xz_pos = G_Pos_GetXZ(ents[i]);
        struct tile_desc tile;

        bool result = M_Tile_DescForPoint2D(res, map_pos, xz_pos, &tile);
        assert(result);

        int status;
        kh_put(td, ret, td_key(&tile), &status);
    }

    return ret;
}

/* The founding check (a negative 'faction_id') is held up by any unit on the
 * tile. Placement is held up only by enemies and by ground set aside for
 * another building, as the placing faction and its allies are cleared away.
 */
static bool n_tile_obstructs_building(const struct nav_chunk *chunk, struct tile_desc td,
                                      int faction_id, uint16_t enemies, bool reserved)
{
    if(faction_id < 0)
        return chunk->blockers[td.tile_r][td.tile_c] > 0;
    if(chunk->static_blockers[td.tile_r][td.tile_c] 
    || (reserved && chunk->soft_blocks[td.tile_r][td.tile_c]))
        return true;
    for(int i = 0; i < MAX_FACTIONS; i++) {
        if((enemies & (0x1 << i)) && chunk->factions[i][td.tile_r][td.tile_c])
            return true;
    }
    return false;
}

static khash_t(td) *n_non_collidable_buildings_tileset(struct nav_private *priv, vec3_t map_pos,
                                                       const struct obb *area)
{
    assert(Sched_UsingBigStack());

    struct map_resolution res;
    N_GetResolution(priv, &res);

    vec2_t center_xz = (vec2_t){area->center.x, area->center.z};
    float radius = MAX(area->half_lengths[0] + 50.0f, area->half_lengths[2] + 50.0f);

    uint32_t ents[1024];
    size_t nents = G_Pos_EntsInCircleWithPred(center_xz, radius, ents, 
        ARR_SIZE(ents), n_non_collidable_building, NULL);

    khash_t(td) *ret = kh_init(td);
    if(!ret)
        return NULL;

    for(int i = 0; i < nents; i++) {

        struct obb obb;
        Entity_InsetOBB(ents[i], FOOTPRINT_INSET, &obb);

        struct tile_desc tds[1024];
        size_t ntiles = M_Tile_AllUnderObj(map_pos, res, &obb, tds, ARR_SIZE(tds));

        for(int j = 0; j < ntiles; j++) {
            int status;
            kh_put(td, ret, td_key(&tds[j]), &status);
        }
    }
    return ret;
}

/* Whether any tile of the island lies on or beside the footprint. Where none
 * does, the footprint cannot be come up to from the island, and nothing of
 * the island is to be found by searching outward from it */
static bool n_island_beside(const struct nav_private *priv, enum nav_layer layer, 
                            uint16_t global_iid, size_t ntiles, const struct tile_desc tds[])
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    for(int i = 0; i < ntiles; i++) {
        for(int dr = -1; dr <= 1; dr++) {
        for(int dc = -1; dc <= 1; dc++) {
            struct tile_desc td = tds[i];
            if(!M_Tile_RelativeDesc(res, &td, dc, dr))
                continue;
            const struct nav_chunk *chunk = 
                &priv->chunks[layer][IDX(td.chunk_r, priv->width, td.chunk_c)];
            if(chunk->islands[td.tile_r][td.tile_c] == global_iid)
                return true;
        }}
    }
    return false;
}

static bool n_island_tile_free(struct abs_tile tile, uint16_t global_iid)
{
    return tile.chunk->islands[tile.r][tile.c] == global_iid
        && tile.chunk->blockers[tile.r][tile.c] == 0;
}

/* Whether a search outward from the whole footprint at once, by the rules of
 * 'n_closest_island_tiles', comes on a free tile of the island. Where it does
 * not, no search from one of the footprint's tiles can, and each of them
 * would cover the same ground to learn it */
static bool n_free_island_tile_about(const struct nav_private *priv, enum nav_layer layer,
                                     uint16_t global_iid, const struct tile_set *through,
                                     size_t ntiles, const struct tile_desc tds[])
{
    if(ntiles == 0)
        return false;

    struct map_resolution res;
    N_GetResolution(priv, &res);

    const int nrows = priv->height * FIELD_RES_R;
    const int ncols = priv->width * FIELD_RES_C;

    struct visited_tiles visited;
    visited_init(&visited, res, tds[0]);

    queue_coord_t frontier;
    queue_coord_init(&frontier, 1024);

    bool ret = false;
    for(int i = 0; i < ntiles; i++) {
        struct coord from = n_abs_coord(tds[i]);
        if(n_island_tile_free(n_abs_tile(priv, layer, from.r, from.c), global_iid)) {
            ret = true;
            goto done;
        }
        visited_reach(&visited, from.r, from.c);
        queue_coord_push(&frontier, &from);
    }

    while(queue_size(frontier) > 0) {

        struct coord curr;
        queue_coord_pop(&frontier, &curr);

        for(int r = MAX(curr.r - 1, 0); r <= MIN(curr.r + 1, nrows - 1); r++) {
        for(int c = MAX(curr.c - 1, 0); c <= MIN(curr.c + 1, ncols - 1); c++) {

            if(!visited_reach(&visited, r, c))
                continue;

            struct abs_tile tile = n_abs_tile(priv, layer, r, c);
            if(n_island_tile_free(tile, global_iid)) {
                ret = true;
                goto done;
            }
            if(n_tile_walled(tile.chunk, tile.r, tile.c)
            && (!through || !tile_set_has(through, r, c)))
                continue;
            queue_coord_push(&frontier, &(struct coord){r, c});
        }}
    }

done:
    visited_destroy(&visited);
    queue_coord_destroy(&frontier);
    return ret;
}

static uint16_t n_island_at(const struct nav_private *priv, enum nav_layer layer,
                            vec3_t map_pos, vec2_t xz_pos)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc td;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz_pos, &td);
    assert(result);
    return priv->chunks[layer][IDX(td.chunk_r, priv->width, td.chunk_c)].islands[td.tile_r][td.tile_c];
}

/* The answers for those of the sources that stand on the island. The searches
 * outward from the footprint are the same for each of them */
static void n_closest_adjacent_pos_island(const struct nav_private *priv, enum nav_layer layer,
                                          vec3_t map_pos, uint16_t iid, size_t nsrcs,
                                          const vec2_t xz_srcs[], const uint16_t src_iids[],
                                          size_t ntiles, const struct tile_desc tds[], bool yields,
                                          bool out_found[], vec2_t out[])
{
    /* A building on other land, a workshop across the water: asked about
     * every time a post or a store there is offered */
    if(!n_island_beside(priv, layer, iid, ntiles, tds))
        return;

    struct map_resolution res;
    N_GetResolution(priv, &res);

    /* The footprint, and the ring about it the layer's stamp is dilated by,
     * which the search may pass through on its way out */
    const int rings = n_layer_rings(layer);
    struct tile_set footprint;
    if(!tile_set_init(&footprint, res, ntiles, tds, rings))
        return;
    for(int i = 0; i < ntiles; i++) {
        for(int dr = -rings; dr <= rings; dr++) {
        for(int dc = -rings; dc <= rings; dc++) {
            struct tile_desc td = tds[i];
            if(!M_Tile_RelativeDesc(res, &td, dc, dr))
                continue;
            tile_set_add(&footprint, td);
        }}
    }

    if(!n_free_island_tile_about(priv, layer, iid, &footprint, ntiles, tds)) {
        tile_set_destroy(&footprint);
        return;
    }

    vec2_t tile_dims = N_TileDims();
    float min_dist[ADJACENT_POS_MAX_SRCS];
    struct tile_desc min_td[ADJACENT_POS_MAX_SRCS];
    for(int j = 0; j < nsrcs; j++) {
        min_dist[j] = INFINITY;
    }

    for(int i = 0; i < ntiles; i++) {

        struct tile_desc td;
        int ntd = n_closest_island_tiles(priv, layer, tds[i], iid, false, &footprint, &td, 1);
        if(yields)
            Sched_TryYield();
        if(!ntd)
            continue;

        vec2_t tile_center = (vec2_t){
            map_pos.x - (td.chunk_c * FIELD_RES_C + td.tile_c) * tile_dims.x,
            map_pos.z + (td.chunk_r * FIELD_RES_R + td.tile_r) * tile_dims.z,
        };
        for(int j = 0; j < nsrcs; j++) {

            if(src_iids[j] != iid)
                continue;
            vec2_t delta;
            PFM_Vec2_Sub((vec2_t*)&xz_srcs[j], &tile_center, &delta);

            float dist = PFM_Vec2_Len(&delta);
            if(dist < min_dist[j]) {
                min_dist[j] = dist;
                min_td[j] = td;
                out[j] = tile_center;
                out_found[j] = true;
            }
        }
    }

    /* The ground beside the footprint may be taken by standing bodies, which
     * the search passes over: the closest tile then lies out past them, and
     * the unit waits there for a place. With no such ground in its island
     * at all, bodies or no bodies, the building cannot be come up to, and
     * there is nowhere to make for */
    bool asked = false, any = false;
    for(int j = 0; j < nsrcs; j++) {

        if(src_iids[j] != iid || !out_found[j] || tile_touches_any(min_td[j], ntiles, tds))
            continue;
        for(int i = 0; i < ntiles && !any && !asked; i++) {
            struct tile_desc td;
            any = n_closest_island_tiles(priv, layer, tds[i], iid, true, &footprint, &td, 1)
               && chebyshev_dist(td, tds[i]) <= 1;
            if(yields)
                Sched_TryYield();
        }
        asked = true;
        out_found[j] = any;
    }
    tile_set_destroy(&footprint);
}

void n_closest_adjacent_pos(void *nav_private, enum nav_layer layer, vec3_t map_pos, 
                            size_t nsrcs, const vec2_t xz_srcs[], 
                            size_t ntiles, const struct tile_desc tds[], bool yields,
                            bool out_found[], vec2_t out[])
{
    struct nav_private *priv = nav_private;
    assert(nsrcs <= ADJACENT_POS_MAX_SRCS);

    uint16_t iids[ADJACENT_POS_MAX_SRCS];
    for(int j = 0; j < nsrcs; j++) {
        iids[j] = n_island_at(priv, layer, map_pos, xz_srcs[j]);
        out_found[j] = false;
    }

    for(int j = 0; j < nsrcs; j++) {
        bool done = false;
        for(int k = 0; k < j && !done; k++) {
            done = (iids[k] == iids[j]);
        }
        if(!done) {
            n_closest_adjacent_pos_island(priv, layer, map_pos, iids[j], nsrcs, xz_srcs, iids,
                ntiles, tds, yields, out_found, out);
        }
    }
}

static bool n_objects_adjacent(void *nav_private, vec3_t map_pos, vec2_t xz_pos, 
                               float radius, size_t ntiles, const struct tile_desc tds[])
{
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tds_ent[2048];
    size_t ntiles_ent = M_Tile_AllUnderCircle(n_res(priv), xz_pos, 
        radius, map_pos, tds_ent, ARR_SIZE(tds_ent));

    for(int i = 0; i < ntiles; i++) {
    for(int j = 0; j < ntiles_ent; j++) {
    
        size_t arow = tds[i].chunk_r * FIELD_RES_R + tds[i].tile_r;
        size_t acol = tds[i].chunk_c * FIELD_RES_C + tds[i].tile_c;

        size_t brow = tds_ent[j].chunk_r * FIELD_RES_R + tds_ent[j].tile_r;
        size_t bcol = tds_ent[j].chunk_c * FIELD_RES_C + tds_ent[j].tile_c;

        if(abs(brow - arow) <= 1 && abs(bcol - acol) <= 1)
            return true;
    }}
    return false;
}

static void n_update_portals(struct nav_private *priv, enum nav_layer layer)
{
    for(int chunk_r = 0; chunk_r < priv->height; chunk_r++){
    for(int chunk_c = 0; chunk_c < priv->width; chunk_c++){
            
        struct nav_chunk *curr_chunk = &priv->chunks[layer][IDX(chunk_r, priv->width, chunk_c)];
        curr_chunk->num_portals = 0;
    }}
    
    n_create_portals(priv, layer);

    for(int chunk_r = 0; chunk_r < priv->height; chunk_r++){
    for(int chunk_c = 0; chunk_c < priv->width; chunk_c++){
            
        struct nav_chunk *curr_chunk = &priv->chunks[layer]
                                                    [IDX(chunk_r, priv->width, chunk_c)];
        if(curr_chunk->nroad) {
            n_build_portal_travel_index(curr_chunk);
            n_link_road_chunk_portals(priv, curr_chunk, (struct coord){chunk_r, chunk_c});
        }else{
            n_link_chunk_portals(priv, curr_chunk, (struct coord){chunk_r, chunk_c}, layer, true);
            n_build_portal_travel_index(curr_chunk);
        }
    }}
}

/*****************************************************************************/
/* ROADS                                                                     */
/*****************************************************************************/

static bool n_ground_layer(enum nav_layer layer)
{
    return layer >= NAV_LAYER_GROUND_1X1 && layer <= NAV_LAYER_GROUND_7X7;
}

static uint32_t n_chunk_key(struct coord chunk)
{
    return (((uint32_t)chunk.r) << 16) | (((uint32_t)chunk.c) & 0xffff);
}

static bool n_set_has(khash_t(coord) *set, struct coord chunk)
{
    return kh_get(coord, set, n_chunk_key(chunk)) != kh_end(set);
}

static void n_set_add(khash_t(coord) *set, struct coord chunk)
{
    int ret;
    kh_put(coord, set, n_chunk_key(chunk), &ret);
    assert(ret != -1);
}

struct border_nb{
    enum edge_type type, nb_type;
    int            dr, dc;
};

static const struct border_nb s_borders[4] = {
    {EDGE_TOP,   EDGE_BOT,   -1,  0},
    {EDGE_BOT,   EDGE_TOP,   +1,  0},
    {EDGE_LEFT,  EDGE_RIGHT,  0, -1},
    {EDGE_RIGHT, EDGE_LEFT,   0, +1},
};

static bool n_chunk_exists(const struct nav_private *priv, struct coord chunk)
{
    return chunk.r >= 0 && chunk.r < priv->height && chunk.c >= 0 && chunk.c < priv->width;
}

static struct nav_chunk *n_chunk_at(struct nav_private *priv, enum nav_layer layer, struct coord chunk)
{
    return &priv->chunks[layer][IDX(chunk.r, priv->width, chunk.c)];
}

/* Whether the portals the chunk has toward its neighbour no longer match the 
 * spans of their shared border. */
static bool n_border_changed(struct nav_private *priv, enum nav_layer layer,
                             struct coord chunk, const struct border_nb *bd)
{
    struct coord nb = (struct coord){chunk.r + bd->dr, chunk.c + bd->dc};
    struct nav_chunk *a = n_chunk_at(priv, layer, chunk);
    struct nav_chunk *b = n_chunk_at(priv, layer, nb);

    struct border_span spans[FIELD_RES_R > FIELD_RES_C ? FIELD_RES_R : FIELD_RES_C];
    size_t nspans = n_border_spans(a, bd->type, b, bd->nb_type, spans);

    size_t nmatched = 0;
    int nb_idx = IDX(nb.r, priv->width, nb.c);
    for(int i = 0; i < a->num_portals; i++) {

        const struct portal *port = &a->portals[i];
        if(port->connected == PORTAL_REF_NONE)
            continue;
        if((port->connected >> PORTAL_REF_PORTAL_BITS) != nb_idx)
            continue;

        bool found = false;
        for(int j = 0; j < nspans; j++) {
            struct coord first = n_border_cell(bd->type, spans[j].begin);
            struct coord last = n_border_cell(bd->type, spans[j].end);
            if(0 == memcmp(&first, &port->endpoints[0], sizeof(first))
            && 0 == memcmp(&last, &port->endpoints[1], sizeof(last))) {
                found = true;
                break;
            }
        }
        if(!found)
            return true;
        nmatched++;
    }
    return nmatched != nspans;
}

/* Creates the chunk's own side of the portals toward a neighbour outside the 
 * window, whose portals stay as they are and are linked back to the new ones.
 */
static void n_link_chunks_one_side(struct nav_private *priv, enum nav_layer layer,
                                   struct coord chunk, const struct border_nb *bd)
{
    struct coord nb = (struct coord){chunk.r + bd->dr, chunk.c + bd->dc};
    struct nav_chunk *a = n_chunk_at(priv, layer, chunk);
    struct nav_chunk *b = n_chunk_at(priv, layer, nb);
    int a_idx = IDX(chunk.r, priv->width, chunk.c);
    int b_idx = IDX(nb.r, priv->width, nb.c);

    struct border_span spans[FIELD_RES_R > FIELD_RES_C ? FIELD_RES_R : FIELD_RES_C];
    size_t nspans = n_border_spans(a, bd->type, b, bd->nb_type, spans);

    for(int i = 0; i < nspans; i++) {

        struct coord b_first = n_border_cell(bd->nb_type, spans[i].begin);
        struct coord b_last = n_border_cell(bd->nb_type, spans[i].end);
        portal_ref connected = PORTAL_REF_NONE;

        for(int j = 0; j < b->num_portals; j++) {
            struct portal *other = &b->portals[j];
            if(other->connected == PORTAL_REF_NONE
            || (other->connected >> PORTAL_REF_PORTAL_BITS) != a_idx)
                continue;
            if(0 != memcmp(&b_first, &other->endpoints[0], sizeof(b_first))
            || 0 != memcmp(&b_last, &other->endpoints[1], sizeof(b_last)))
                continue;
            other->connected = portal_ref_make(a_idx, a->num_portals);
            connected = portal_ref_make(b_idx, j);
            break;
        }
        assert(connected != PORTAL_REF_NONE);

        a->portals[a->num_portals] = (struct portal) {
            .component_id   = 0,
            .chunk          = chunk,
            .endpoints[0]   = n_border_cell(bd->type, spans[i].begin),
            .endpoints[1]   = n_border_cell(bd->type, spans[i].end),
            .num_neighbours = 0,
            .connected      = connected
        };
        a->num_portals++;
        assert(a->num_portals <= MAX_PORTALS_PER_CHUNK);
    }
}

/* Same edges as 'n_link_chunk_portals' for a chunk without roads, from one 
 * flood per portal instead of a search per pair of portals, and without 
 * touching the grid path cache.
 */
static void n_link_chunk_portals_flood(struct nav_private *priv, struct nav_chunk *chunk,
                                       struct coord chunk_coord)
{
    assert(chunk->nroad == 0);
    int chunk_idx = IDX(chunk_coord.r, priv->width, chunk_coord.c);
    pq_coord_t frontier;
    pq_coord_init(&frontier);

    for(int i = 0; i < chunk->num_portals; i++) {

        struct portal *port = &chunk->portals[i];
        port->num_neighbours = 0;

        float dist[FIELD_RES_R][FIELD_RES_C];
        for(int r = 0; r < FIELD_RES_R; r++) {
        for(int c = 0; c < FIELD_RES_C; c++) {
            dist[r][c] = FLT_MAX;
        }}

        struct coord start = (struct coord){
            (port->endpoints[0].r + port->endpoints[1].r) / 2,
            (port->endpoints[0].c + port->endpoints[1].c) / 2,
        };
        dist[start.r][start.c] = 0.0f;
        pq_coord_push(&frontier, 0.0f, start);

        while(pq_size(&frontier) > 0) {

            float cost;
            struct coord curr;
            pq_coord_top_prio(&frontier, &cost);
            pq_coord_pop(&frontier, &curr);
            if(cost > dist[curr.r][curr.c])
                continue;

            struct coord neighbours[8];
            float costs[8];
            int num_neighbours = N_GridNeighbours(chunk->cost_base, NULL, curr, neighbours, costs);

            for(int j = 0; j < num_neighbours; j++) {
                struct coord next = neighbours[j];
                float next_cost = cost + costs[j];
                if(next_cost >= dist[next.r][next.c])
                    continue;
                dist[next.r][next.c] = next_cost;
                pq_coord_push(&frontier, next_cost, next);
            }
        }

        for(int j = 0; j < chunk->num_portals; j++) {

            if(i == j)
                continue;
            const struct portal *other = &chunk->portals[j];
            struct coord end = (struct coord){
                (other->endpoints[0].r + other->endpoints[1].r) / 2,
                (other->endpoints[0].c + other->endpoints[1].c) / 2,
            };
            if(dist[end.r][end.c] == FLT_MAX)
                continue;
            port->edges[port->num_neighbours++] = (struct edge){
                EDGE_STATE_ACTIVE,
                portal_ref_make(chunk_idx, j),
                dist[end.r][end.c],
                dist[end.r][end.c]
            };
        }
    }
    pq_coord_destroy(&frontier);
}

/* Recreates the portals of the chunks whose roads changed, and of the 
 * neighbours whose shared border changed with them. The portals of every 
 * other chunk keep their indices; only their links back into the window are 
 * redone. Returns the number of chunks in the window, written to 'out'. Their
 * portals still have to be linked.
 */
static size_t n_recreate_road_window(struct nav_private *priv, enum nav_layer layer,
                                    const struct coord *dirty, size_t ndirty,
                                    struct coord *out, size_t maxout)
{
    khash_t(coord) *window = kh_init(coord);
    if(!window)
        return 0;

    size_t nwindow = 0;
    for(int i = 0; i < ndirty && nwindow < maxout; i++) {
        if(n_set_has(window, dirty[i]))
            continue;
        n_set_add(window, dirty[i]);
        out[nwindow++] = dirty[i];
    }

    for(int i = 0; i < ndirty; i++) {
        for(int b = 0; b < ARR_SIZE(s_borders); b++) {

            struct coord nb = (struct coord){dirty[i].r + s_borders[b].dr, dirty[i].c + s_borders[b].dc};
            if(!n_chunk_exists(priv, nb) || n_set_has(window, nb))
                continue;
            if(!n_border_changed(priv, layer, dirty[i], &s_borders[b]))
                continue;
            if(nwindow == maxout)
                continue;
            n_set_add(window, nb);
            out[nwindow++] = nb;
        }
    }

    for(int i = 0; i < nwindow; i++) {
        n_chunk_at(priv, layer, out[i])->num_portals = 0;
    }

    for(int i = 0; i < nwindow; i++) {
        for(int b = 0; b < ARR_SIZE(s_borders); b++) {

            const struct border_nb *bd = &s_borders[b];
            struct coord nb = (struct coord){out[i].r + bd->dr, out[i].c + bd->dc};
            if(!n_chunk_exists(priv, nb))
                continue;

            if(!n_set_has(window, nb)) {
                n_link_chunks_one_side(priv, layer, out[i], bd);
                continue;
            }
            /* Both sides are in the window: link the pair once */
            if(IDX(out[i].r, priv->width, out[i].c) > IDX(nb.r, priv->width, nb.c))
                continue;
            n_link_chunks(n_chunk_at(priv, layer, out[i]), bd->type, out[i],
                n_chunk_at(priv, layer, nb), bd->nb_type, nb, priv->width);
        }
    }

    kh_destroy(coord, window);
    return nwindow;
}

struct road_relink{
    struct nav_private *priv;
    enum nav_layer      layer;
    struct coord        chunk;
};

static void n_relink_range(int begin, int end, void *arg)
{
    struct road_relink *items = arg;
    for(int i = begin; i <= end; i++) {

        struct nav_private *priv = items[i].priv;
        struct nav_chunk *chunk = n_chunk_at(priv, items[i].layer, items[i].chunk);
        if(chunk->nroad) {
            n_build_portal_travel_index(chunk);
            n_link_road_chunk_portals(priv, chunk, items[i].chunk);
        }else{
            n_link_chunk_portals_flood(priv, chunk, items[i].chunk);
            n_build_portal_travel_index(chunk);
        }
        n_update_edge_states(priv, items[i].layer, chunk, NULL);
    }
}

/* Brings the portals of every ground layer up to date with the road cells, 
 * and queues the invalidation of the fields that crossed the rebuilt chunks.
 */
static void n_apply_road_changes(struct nav_private *priv)
{
    const int nlayers = NAV_LAYER_GROUND_7X7 - NAV_LAYER_GROUND_1X1 + 1;
    size_t ndirty = kh_size(priv->road_dirty);
    STALLOC(struct coord, dirty, ndirty);
    STALLOC(struct coord, window, nlayers * ndirty * 5);
    STALLOC(struct road_relink, items, nlayers * ndirty * 5);
    size_t nitems = 0;

    size_t n = 0;
    for(int i = kh_begin(priv->road_dirty); i != kh_end(priv->road_dirty); i++) {
        if(!kh_exist(priv->road_dirty, i))
            continue;
        uint32_t key = kh_key(priv->road_dirty, i);
        dirty[n++] = (struct coord){ key >> 16, key & 0xffff };
    }
    assert(n == ndirty);

    for(int layer = NAV_LAYER_GROUND_1X1; layer <= NAV_LAYER_GROUND_7X7; layer++) {

        struct coord *lwindow = window + (layer - NAV_LAYER_GROUND_1X1) * ndirty * 5;
        size_t nwindow = n_recreate_road_window(priv, layer, dirty, ndirty, lwindow, ndirty * 5);
        for(int i = 0; i < nwindow; i++) {
            items[nitems++] = (struct road_relink){priv, layer, lwindow[i]};
            vec_inval_push(&s_pending_inval, (struct fc_inval_cmd){
                .chunk   = lwindow[i],
                .layer   = layer,
                .width   = priv->width,
                .height  = priv->height,
                .through = true,
                .opened  = true
            });
        }
        s_full_layer[layer] = true;
    }

    /* Every chunk of every layer is linked on its own */
    Sched_ParallelFor(n_relink_range, items, nitems, 1);
    for(int layer = NAV_LAYER_GROUND_1X1; layer <= NAV_LAYER_GROUND_7X7; layer++) {
        n_update_components(priv, layer);
    }

    kh_clear(coord, priv->road_dirty);
    STFREE(items);
    STFREE(window);
    STFREE(dirty);
}

static uint16_t n_group_root(uint16_t *groups, uint16_t id)
{
    while(groups[id] != id) {
        groups[id] = groups[groups[id]];
        id = groups[id];
    }
    return id;
}

static void n_update_island_groups(struct nav_private *priv, enum nav_layer layer, size_t nislands)
{
    PF_FREE(priv->island_groups[layer]);
    priv->island_groups[layer] = NULL;
    /* More than there are ids for, and some share one */
    if(nislands >= ISLAND_NONE)
        return;
    uint16_t *groups = PF_MALLOC(sizeof(uint16_t) * (nislands + 1));
    priv->island_groups[layer] = groups;
    if(!groups)
        return;
    for(size_t i = 0; i < nislands; i++) {
        groups[i] = i;
    }

    const int nrows = priv->height * FIELD_RES_R;
    const int ncols = priv->width * FIELD_RES_C;
    for(int chunk_r = 0; chunk_r < priv->height; chunk_r++) {
    for(int chunk_c = 0; chunk_c < priv->width;  chunk_c++) {

        const struct nav_chunk *chunk = &priv->chunks[layer][IDX(chunk_r, priv->width, chunk_c)];
        for(int r = 0; r < FIELD_RES_R; r++) {
        for(int c = 0; c < FIELD_RES_C; c++) {

            uint16_t iid = chunk->islands[r][c];
            if(iid == ISLAND_NONE)
                continue;
            for(int dc = -1; dc <= 1; dc += 2) {

                uint16_t other;
                if(r + 1 < FIELD_RES_R && c + dc >= 0 && c + dc < FIELD_RES_C) {
                    other = chunk->islands[r + 1][c + dc];
                }else{
                    int abs_r = chunk_r * FIELD_RES_R + r + 1;
                    int abs_c = chunk_c * FIELD_RES_C + c + dc;
                    if(abs_r >= nrows || abs_c < 0 || abs_c >= ncols)
                        continue;
                    struct abs_tile tile = n_abs_tile(priv, layer, abs_r, abs_c);
                    other = tile.chunk->islands[tile.r][tile.c];
                }
                if(other == ISLAND_NONE || other == iid)
                    continue;
                uint16_t a = n_group_root(groups, iid), b = n_group_root(groups, other);
                groups[MAX(a, b)] = MIN(a, b);
            }
        }}
    }}
    for(size_t i = 0; i < nislands; i++) {
        groups[i] = n_group_root(groups, i);
    }
}

static void n_update_island_field(struct nav_private *priv, enum nav_layer layer)
{
    /* We assign a unique ID to each set of tiles that are mutually connected
     * (i.e. are on the same 'island'). The tile's 'island ID' can then be 
     * queried from the 'islands' field using the coordinate. 
     * To build the field, we treat every tile in the cost field as a node in
     * a graph, with cardinally adjacent pathable tiles being the 'neighbors'. 
     * Then we solve an instance of the 'coonected components' problem. 
     */

    uint16_t island_id = 0;
    size_t nislands = 0;

    for(int chunk_r = 0; chunk_r < priv->height; chunk_r++) {
    for(int chunk_c = 0; chunk_c < priv->width;  chunk_c++) {

        /* Initialize every node as 'unvisited' */
        struct nav_chunk *curr_chunk = &priv->chunks[layer]
                                                    [IDX(chunk_r, priv->width, chunk_c)];
        memset(curr_chunk->islands, 0xff, sizeof(curr_chunk->islands));
    }}

    for(int chunk_r = 0; chunk_r < priv->height; chunk_r++) {
    for(int chunk_c = 0; chunk_c < priv->width;  chunk_c++) {

        struct nav_chunk *curr_chunk = &priv->chunks[layer]
                                                    [IDX(chunk_r, priv->width, chunk_c)];

        for(int tile_r = 0; tile_r < FIELD_RES_R; tile_r++) {
        for(int tile_c = 0; tile_c < FIELD_RES_C; tile_c++) {

            if(curr_chunk->islands[tile_r][tile_c] != ISLAND_NONE)
                continue;

            if(curr_chunk->cost_base[tile_r][tile_c] == COST_IMPASSABLE)
                continue;

            struct tile_desc td = {chunk_r, chunk_c, tile_r, tile_c};
            n_visit_island(priv, island_id, td, layer);
            island_id++;
            nislands++;
        }}
    }}
    n_update_island_groups(priv, layer, nislands);
}

static bool on_nav_task(void)
{
    uint32_t tid = N_FC_NavTaskTID();
    return (tid != NULL_TID) && (Sched_ActiveTID() == tid);
}

/* Queues a flow-field build on the async pool instead of flooding it inline
 * on the navigation fiber. Returns false when the pool is full, in which case
 * the caller floods inline as before. The result becomes resident at the next
 * N_AwaitAsyncFields join, which runs before any consumer of the field.
 */
static bool n_request_async_flow(struct nav_private *priv, struct coord chunk,
                                 struct field_target target, int faction_id,
                                 enum nav_layer layer, ff_id_t ffid)
{
    if(field_work_pending(ffid))
        return true;

    if(s_field_work.nwork == MAX_FIELD_TASKS)
        return false;

    field_submit_work((struct field_work_in){
        .priv = priv,
        .chunk = chunk,
        .target = target,
        .faction_id = faction_id,
        .layer = layer,
        .id = ffid
    });
    return true;
}

static uint64_t astar_memo_key(struct tile_desc src, uint16_t src_liid, dest_id_t dest)
{
    return ((uint64_t)src.chunk_r << 58)
         | ((uint64_t)src.chunk_c << 52)
         | ((uint64_t)src_liid    << 32)
         | ((uint64_t)dest);
}

static void astar_memo_store(uint64_t key, enum astar_memo_outcome outcome,
                             struct tile_desc dst_desc, const vec_portal_t *path)
{
    struct astar_memo_entry entry = (struct astar_memo_entry){
        .outcome = outcome,
        .dst_desc = dst_desc,
    };
    if(outcome == MEMO_PATH) {
        vec_portal_init(&entry.path);
        if(!vec_portal_resize(&entry.path, vec_size(path)))
            return;
        for(int i = 0; i < vec_size(path); i++) {
            vec_portal_push(&entry.path, vec_AT(path, i));
        }
    }

    int status;
    khiter_t k = kh_put(astar_memo, s_astar_memo, key, &status);
    if(status <= 0) {
        if(outcome == MEMO_PATH)
            vec_portal_destroy(&entry.path);
        return;
    }
    kh_value(s_astar_memo, k) = entry;
}

static void astar_memo_clear(void)
{
    struct astar_memo_entry entry;
    kh_foreach_value(s_astar_memo, entry, {
        if(entry.outcome == MEMO_PATH) {
            vec_portal_destroy(&entry.path);
        }
    });
    kh_clear(astar_memo, s_astar_memo);
}

static bool field_has_flow(const struct flow_field *ff)
{
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {
        if(ff->field[r][c].dir_idx != FD_NONE)
            return true;
    }}
    return false;
}

/* Commit fields pre-patched: blocker churn invalidates and rebuilds corridor
 * fields near-continuously while packed columns march, and an unpatched field
 * makes every unit standing on a blocked tile re-request the patch service
 * after every rebuild. Wholly empty fields are left for the per-unit
 * island-to-nearest fallback.
 */
static void field_patch_blocked(const struct nav_private *priv, enum nav_layer layer,
                                struct flow_field *ff)
{
    if(field_has_flow(ff)) {
        N_FlowFieldPatchBlocked(ff, &priv->chunks[layer][IDX(ff->chunk.r, priv->width, ff->chunk.c)]);
    }
}

/* Whether the sight field is missing, or its rebuild due since what stands about has changed */
static bool n_los_field_wanted(struct nav_private *priv, dest_id_t id, struct coord chunk)
{
    return !N_FC_ContainsLOSField(priv->fieldcache, id, chunk)
        || N_FC_DestLOSRebuildDue(priv->fieldcache, id, chunk);
}

/* The destination chunk's field toward the destination tile and, unless the
 * tile stands in for an unreachable one, its LOS field.
 */
static void n_build_dest_fields(struct nav_private *priv, vec3_t map_pos, enum nav_layer layer,
                                int faction_id, dest_id_t ret, struct tile_desc dst_desc,
                                bool on_task, bool with_los)
{
    /* Even if a mapping exists, the actual flow field may have been evicted from
     * the cache, due to space constraints or invalidation, or be served stale
     * with its rate-capped rebuild now due. */
    ff_id_t id;
    uint16_t dst_iid = n_lookup_island(priv, layer, dst_desc);
    if(!N_FC_GetDestFFMapping(priv->fieldcache, ret, (struct coord){dst_desc.chunk_r, dst_desc.chunk_c},
                              dst_iid, &id)
    || !N_FC_ContainsFlowField(priv->fieldcache, id)
    || N_FC_FlowFieldRebuildDue(priv->fieldcache, id)) {

        struct field_target target = (struct field_target){
            .type = TARGET_TILE,
            .tile = (struct coord){dst_desc.tile_r, dst_desc.tile_c},
            .roads = N_DestUsesRoads(ret)
        };

        struct flow_field ff;
        id = N_FlowFieldID((struct coord){dst_desc.chunk_r, dst_desc.chunk_c}, target, layer);

        struct coord chunk = (struct coord){dst_desc.chunk_r, dst_desc.chunk_c};
        if((!N_FC_ContainsFlowField(priv->fieldcache, id)
            || N_FC_FlowFieldRebuildDue(priv->fieldcache, id))
        && !(on_task && n_request_async_flow(priv, chunk, target, faction_id, layer, id))) {

            N_FlowFieldInit(chunk, &ff);
            uint64_t iff_t0 = SDL_GetPerformanceCounter();
            N_FlowFieldUpdate(chunk, priv, faction_id, layer, target, N_Crowd_At(priv->width, chunk),
                priv->unit_query_ctx, &ff);
            s_tick_diag.ninline_flood++;
            s_tick_diag.inline_flood_us += (SDL_GetPerformanceCounter() - iff_t0) * 1000000
                                         / SDL_GetPerformanceFrequency();
            field_patch_blocked(priv, layer, &ff);
            N_FC_PutFlowField(priv->fieldcache, id, &ff);
        }

        N_FC_PutDestFFMapping(priv->fieldcache, ret, 
            (struct coord){dst_desc.chunk_r, dst_desc.chunk_c}, dst_iid, id);
    }

    /* Create the LOS field for the destination chunk, if necessary */
    struct coord dst_chunk_coord = (struct coord){dst_desc.chunk_r, dst_desc.chunk_c};
    if(with_los
    && n_los_field_wanted(priv, ret, dst_chunk_coord)
    && !(on_task && los_work_pending(ret, dst_chunk_coord))) {

        if(on_task) {
            los_defer_create(priv, map_pos, ret, dst_chunk_coord, dst_desc, NULL);
        }else{
            struct LOS_field lf;
            N_LOSFieldCreate(ret, dst_chunk_coord, dst_desc, priv, map_pos,
                priv->unit_query_ctx, &lf, NULL);
            N_FC_PutLOSField(priv->fieldcache, ret, dst_chunk_coord, &lf);
        }
    }
}

/* Where the path goes on to from the chunk it gets into by the hop's portal */
static uint8_t n_portal_ahead(const struct nav_private *priv, enum nav_layer layer, const vec_portal_t *path,
                              int hop, struct tile_desc dst, bool roads)
{
    /* A town's traffic does better over the whole width of its streets */
    if(!s_look_ahead || roads)
        return PORTAL_AHEAD_NONE;

    vec_portal_t *hops = (vec_portal_t*)path;
    const struct portal *in = n_portal(priv, layer, vec_AT(hops, hop).portal->connected);
    /* Into a crowd over the whole width of the border, not all at its best spot */
    if(N_Crowd_At(priv->width, in->chunk))
        return PORTAL_AHEAD_NONE;
    int last = hop;
    while(last + 1 < vec_size(path) && vec_AT(hops, last + 1).portal->chunk.r == in->chunk.r
    && vec_AT(hops, last + 1).portal->chunk.c == in->chunk.c) {
        last++;
    }
    if(last == vec_size(path) - 1) {
        if(dst.chunk_r != in->chunk.r || dst.chunk_c != in->chunk.c)
            return PORTAL_AHEAD_NONE;
        return PORTAL_AHEAD_DEST(dst.tile_r, dst.tile_c);
    }
    const struct portal *out = vec_AT(hops, last).portal;
    if(last == hop || out == in)
        return PORTAL_AHEAD_NONE;
    const struct nav_chunk *chunk = &priv->chunks[layer][IDX(in->chunk.r, priv->width, in->chunk.c)];
    return PORTAL_AHEAD_PORTAL(out - chunk->portals);
}

static bool n_request_path_impl(void *nav_private, vec2_t xz_src, vec2_t xz_dest, int faction_id,
                           vec3_t map_pos, enum nav_layer layer, bool roads, dest_id_t *out_dest_id)
{
    PERF_ENTER();

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    bool result;
    (void)result;
    /* On the navigation task, the portal solve is memoized per tick and flow
     * floods are deferred to the async pool; main-thread requests run fully
     * inline against the live context. */
    bool on_task = on_nav_task();

    uint64_t prep_t0 = SDL_GetPerformanceCounter();
    n_update_dirty_local_islands(nav_private, layer);
    if(priv->edge_states_dirty[layer]) {
        n_update_all_edge_states(priv, layer);
        priv->edge_states_dirty[layer] = false;
        priv->edge_chunks_dirty[layer] = false;
    }else if(priv->edge_chunks_dirty[layer]) {

        khash_t(coord) *set = priv->dirty_chunks[layer];
        for(khiter_t k = kh_begin(set); k != kh_end(set); k++) {

            if(!kh_exist(set, k))
                continue;

            uint32_t key = kh_key(set, k);
            struct coord curr = (struct coord){ key >> 16, key & 0xffff };
            n_update_edge_states(priv, layer,
                &priv->chunks[layer][IDX(curr.r, priv->width, curr.c)], NULL);
        }
        priv->edge_chunks_dirty[layer] = false;
    }
    s_tick_diag.req_prep_us += (SDL_GetPerformanceCounter() - prep_t0) * 1000000
                             / SDL_GetPerformanceFrequency();

    /* Convert source and destination positions to tile coordinates */
    struct tile_desc src_desc, dst_desc;
    result = M_Tile_DescForPoint2D(res, map_pos, xz_src, &src_desc);
    assert(result);
    result = M_Tile_DescForPoint2D(res, map_pos, xz_dest, &dst_desc);
    assert(result);
    struct tile_desc orig_dst_desc = dst_desc;

    dest_id_t ret = n_dest_id(dst_desc, layer, faction_id);
    if(roads) {
        ret = n_dest_id_with_roads(ret);
    }

    /* Handle the case where no path exists between the source and destination 
     * (i.e. they are on different 'islands'). 
     */
    const struct nav_chunk *src_chunk = 
        &priv->chunks[layer][src_desc.chunk_r * priv->width + src_desc.chunk_c];
    const struct nav_chunk *dst_chunk = 
        &priv->chunks[layer][dst_desc.chunk_r * priv->width + dst_desc.chunk_c];

    uint16_t src_iid = src_chunk->islands[src_desc.tile_r][src_desc.tile_c];
    uint16_t dst_iid = dst_chunk->islands[dst_desc.tile_r][dst_desc.tile_c];

    if(src_iid != dst_iid) {
        PERF_RETURN(false);
    }

    /* A destination inside a building resolves to the open ground nearest it, which
     * may be a pocket the buildings about it shut in: then the unit is sent to the
     * nearest ground it can get to instead. One parted from it only by bodies keeps
     * its destination, to get as close as it can and wait on them. */
    bool dst_walled = n_tile_walled(dst_chunk, dst_desc.tile_r, dst_desc.tile_c);
    struct island_ref src_isl = (struct island_ref){
        (struct coord){src_desc.chunk_r, src_desc.chunk_c},
        N_ClosestPathableLocalIsland(priv, src_chunk, src_desc)
    };
    struct island_ref dst_isl = (struct island_ref){
        (struct coord){dst_desc.chunk_r, dst_desc.chunk_c},
        N_ClosestPathableLocalIsland(priv, dst_chunk, dst_desc)
    };
    struct tile_desc reachable_dst;
    if(dst_walled && src_isl.liid != ISLAND_NONE && !n_islands_connected(priv, layer, src_isl, dst_isl)
    && n_closest_connected_tile(priv, layer, dst_desc, src_isl, &reachable_dst)) {
        dst_desc = reachable_dst;
        dst_chunk = &priv->chunks[layer][dst_desc.chunk_r * priv->width + dst_desc.chunk_c];
        ret = n_dest_id(dst_desc, layer, faction_id);
        if(roads) {
            ret = n_dest_id_with_roads(ret);
        }
    }

    n_build_dest_fields(priv, map_pos, layer, faction_id, ret, dst_desc, on_task, true);

    /* Source and destination positions are in the same chunk, and a path exists
     * between them. In this case, we only need a single flow field. .
     */
    if(src_desc.chunk_r == dst_desc.chunk_r && src_desc.chunk_c == dst_desc.chunk_c
    && N_ClosestPathableLocalIsland(priv, src_chunk, src_desc) 
    == N_ClosestPathableLocalIsland(priv, dst_chunk, dst_desc)) {

        *out_dest_id = ret;
        PERF_RETURN(true);
    }

    /* If the source and destination are on the same chunk and, in the absence of blockers,
     * would be reachable from one another, that means that the destination is blocked in
     * by blockers. In this case, get as close as possible. 
     */
    /* The destination tile itself may lie inside a building: what must be
     * reachable is the pathable ground nearest it.
     */
    struct tile_desc dst_ground = dst_desc;
    bool same_chunk = src_desc.chunk_r == dst_desc.chunk_r && src_desc.chunk_c == dst_desc.chunk_c;
    bool src_reach[FIELD_RES_R][FIELD_RES_C];
    if(same_chunk) {
        n_static_reach(src_chunk, (struct coord){src_desc.tile_r, src_desc.tile_c}, src_reach);
        n_closest_open_tile(priv, dst_chunk, dst_desc, false, src_reach, &src_desc, &dst_ground);
    }else{
        n_closest_open_tile(priv, dst_chunk, dst_desc, false, NULL, &src_desc, &dst_ground);
    }
    uint16_t src_iid_l = N_ClosestPathableLocalIsland(priv, src_chunk, src_desc);
    uint16_t dst_iid_l = N_ClosestPathableLocalIsland(priv, dst_chunk, dst_desc);
    struct coord dst_chunk_c = (struct coord){dst_desc.chunk_r, dst_desc.chunk_c};

    if(src_desc.chunk_r == dst_desc.chunk_r && src_desc.chunk_c == dst_desc.chunk_c) {

        bool either_blocked = n_blocked_off(src_chunk, 
                                (struct coord){src_desc.tile_r, src_desc.tile_c})
                           || n_blocked_off(src_chunk, 
                                (struct coord){dst_ground.tile_r, dst_ground.tile_c});

        /* Parted only by bodies, the unit gets as close as it can and waits
         * on them; parted by buildings, it must go out and around.
         */
        struct tile_desc dst_static = dst_desc;
        n_closest_open_tile(priv, dst_chunk, dst_desc, true, src_reach, &src_desc, &dst_static);
        bool joined = src_reach[dst_static.tile_r][dst_static.tile_c];
        (void)either_blocked;

        if(joined) {

            n_share_dest_field(priv, ret, dst_chunk_c, dst_iid_l, src_iid_l);
            *out_dest_id = ret;
            PERF_RETURN(true);
        }
    }

    float cost;
    vec_portal_t path;
    vec_portal_init(&path);
    const struct portal *dst_port = NULL;

    uint64_t memo_key = 0;

    /* A route that ends at a stand-in for the ordered destination is served
     * stale and retried; the memo restores its stand-in tile.
     */
    bool surrogate = false;

    bool use_memo = on_task;
    if(use_memo) {

        uint16_t src_liid = N_ClosestPathableLocalIsland(priv, src_chunk, src_desc);
        memo_key = astar_memo_key(src_desc, src_liid, ret);

        khiter_t k = kh_get(astar_memo, s_astar_memo, memo_key);
        if(k != kh_end(s_astar_memo)) {

            s_tick_diag.nastar_memo++;
            const struct astar_memo_entry *entry = &kh_value(s_astar_memo, k);
            switch(entry->outcome) {
            case MEMO_TRUE_EARLY:
                n_share_dest_field(priv, ret, dst_chunk_c, dst_iid_l, src_iid_l);
                vec_portal_destroy(&path);
                *out_dest_id = ret;
                PERF_RETURN(true);
            case MEMO_FALSE:
                vec_portal_destroy(&path);
                PERF_RETURN(false);
            case MEMO_PATH:
                dst_desc = entry->dst_desc;
                vec_portal_resize(&path, vec_size(&entry->path));
                for(int i = 0; i < vec_size(&entry->path); i++) {
                    vec_portal_push(&path, vec_AT(&entry->path, i));
                }
                /* The reconstructed path always ends at the portal the solve
                 * targeted. */
                dst_port = vec_AT(&path, vec_size(&path) - 1).portal;
                goto walk;
            }
        }
    }

    dst_port = n_closest_reachable_portal(dst_chunk,
        (struct coord){dst_ground.tile_r, dst_ground.tile_c}, true);
    if(!dst_port) {
        dst_port = n_closest_reachable_portal(dst_chunk,
            (struct coord){dst_desc.tile_r, dst_desc.tile_c}, false);
    }

    if(!dst_port) {
        if(use_memo)
            astar_memo_store(memo_key, MEMO_FALSE, dst_desc, NULL);
        vec_portal_destroy(&path);
        PERF_RETURN(false);
    }

    vec_coord_t skipped;
    vec_coord_init(&skipped);

    s_tick_diag.nastar++;
    uint64_t astar_t0 = SDL_GetPerformanceCounter();
    bool path_exists = AStar_PortalGraphPath(src_desc, dst_desc, dst_port,
        priv, layer, roads, &path, &cost, &skipped);
    s_tick_diag.astar_us += (SDL_GetPerformanceCounter() - astar_t0) * 1000000
                          / SDL_GetPerformanceFrequency();
    if(!path_exists) {

        /* if we didn't find a path to the 'closest portal' to the destination, that must mean 
         * that the portal is severed by blockers. Try to find a more suitable target. 
         */
        struct tile_desc orig_dst = dst_desc;
        dst_port = n_closest_reachable_from_location(priv, layer, dst_chunk, src_desc, &dst_desc);

        /* When we are already on the desination chunk but the closest portal to the target is 
         * on another island, it is not guaranteed that it will lead to to the target. Resort 
         * to getting maximally close on this chunk.
         */
        if(N_ClosestPathableLocalIsland(priv, dst_chunk, dst_desc)
        != N_ClosestPathableLocalIsland(priv, dst_chunk, orig_dst)
        && (src_desc.chunk_r == dst_desc.chunk_r && src_desc.chunk_c == dst_desc.chunk_c)) {

            n_share_dest_field(priv, ret, dst_chunk_c, dst_iid_l, src_iid_l);
            if(use_memo)
                astar_memo_store(memo_key, MEMO_TRUE_EARLY, dst_desc, NULL);
            vec_portal_destroy(&path);
            vec_coord_destroy(&skipped);
            *out_dest_id = ret;
            PERF_RETURN(true);
        }

        if(dst_port) {
            s_tick_diag.nastar++;
            uint64_t retry_t0 = SDL_GetPerformanceCounter();
            path_exists = AStar_PortalGraphPath(src_desc, dst_desc, dst_port,
                priv, layer, roads, &path, &cost, &skipped);
            s_tick_diag.astar_us += (SDL_GetPerformanceCounter() - retry_t0) * 1000000
                                  / SDL_GetPerformanceFrequency();
        }
    }

    /* Blockers have severed every portal route to the destination. Rather than
     * leave the unit without a field, route it to the reachable portal nearest
     * the goal; those fields are served stale, so the true route is retried
     * once the blockers move.
     */
    if(!path_exists
    && !(src_desc.chunk_r == dst_desc.chunk_r && src_desc.chunk_c == dst_desc.chunk_c)) {

        const struct portal *near_port;
        struct tile_desc near_tile;
        if(AStar_NearestReachablePortal(src_desc, orig_dst_desc, priv, layer, &near_port, &near_tile)) {
            s_tick_diag.nastar++;
            uint64_t near_t0 = SDL_GetPerformanceCounter();
            path_exists = AStar_PortalGraphPath(src_desc, near_tile, near_port,
                priv, layer, roads, &path, &cost, &skipped);
            s_tick_diag.astar_us += (SDL_GetPerformanceCounter() - near_t0) * 1000000
                                  / SDL_GetPerformanceFrequency();
            if(path_exists) {
                dst_desc = near_tile;
                dst_port = near_port;
                dst_chunk = &priv->chunks[layer][dst_desc.chunk_r * priv->width + dst_desc.chunk_c];
                n_build_dest_fields(priv, map_pos, layer, faction_id, ret, dst_desc, on_task, false);
            }
        }
    }

    if(!path_exists) {
        vec_portal_destroy(&path);
        vec_coord_destroy(&skipped);

        /* If the source and destination are on the same chunk, then there is nothing left for us
         * to do but get as close as possible */
        if(src_desc.chunk_r == dst_desc.chunk_r && src_desc.chunk_c == dst_desc.chunk_c) {
            if(use_memo)
                astar_memo_store(memo_key, MEMO_TRUE_EARLY, dst_desc, NULL);
            *out_dest_id = ret;
            PERF_RETURN(true);
        }else{
            if(use_memo)
                astar_memo_store(memo_key, MEMO_FALSE, dst_desc, NULL);
            PERF_RETURN(false);
        }
    }

    if(use_memo)
        astar_memo_store(memo_key, MEMO_PATH, dst_desc, &path);
    if(vec_size(&skipped) > 0) {
        N_FC_RegisterDetour(priv->fieldcache, ret, &vec_AT(&skipped, 0), vec_size(&skipped));
    }
    vec_coord_destroy(&skipped);

walk:;
    surrogate = (dst_desc.chunk_r != orig_dst_desc.chunk_r || dst_desc.chunk_c != orig_dst_desc.chunk_c
              || dst_desc.tile_r != orig_dst_desc.tile_r || dst_desc.tile_c != orig_dst_desc.tile_c);
    uint64_t walk_t0 = SDL_GetPerformanceCounter();
    struct coord prev_los_coord = (struct coord){dst_desc.chunk_r, dst_desc.chunk_c};

    /* Traverse the portal path _backwards_ and generate the required fields, 
     * If they are not already cached. Add the results to the fieldcache. */
    for(int i = vec_size(&path)-1; i > 0; i--) {

        int next_hop_idx = i;
        /* If the very first hop takes us into another chunk, that means that the 'nearest portal'
         * to the source borders the 'next' chunk already. In this case, we must remember to
         * still generate a flow field for the current chunk steering to this portal. 
         */
        if(i == 1 && (vec_AT(&path, i).portal->chunk.r != src_desc.chunk_r 
                   || vec_AT(&path, i).portal->chunk.c != src_desc.chunk_c)) {
            next_hop_idx = 0;
        }

        struct portal_hop curr_hop = vec_AT(&path, MAX(next_hop_idx - 1, 0));
        struct portal_hop next_hop = vec_AT(&path, next_hop_idx);

        if(n_portal(priv, layer, curr_hop.portal->connected) == next_hop.portal)
            continue;

        /* Since we are moving from 'closest portal' to 'closest portal', it 
         * may be possible that the very last hop takes us from another portal in the 
         * destination chunk to the destination portal. This is not needed and will
         * overwrite the destination flow field made earlier. 
         */
        if(curr_hop.portal->chunk.r == dst_desc.chunk_r 
        && curr_hop.portal->chunk.c == dst_desc.chunk_c
        && next_hop.portal == dst_port
        && next_hop.liid == N_ClosestPathableLocalIsland(priv, dst_chunk, dst_desc)) {
            continue;
        }

        struct coord chunk_coord = curr_hop.portal->chunk;
        struct field_target target = (struct field_target){
            .type = TARGET_PORTAL,
            .pd = (struct portal_desc){
                next_hop.portal, 
                next_hop.liid,
                n_portal(priv, layer, next_hop.portal->connected),
                (i < vec_size(&path)-1) ? vec_AT(&path, next_hop_idx + 1).liid 
                                        : N_ClosestPathableLocalIsland(priv, dst_chunk, dst_desc),
                n_portal_ahead(priv, layer, &path, next_hop_idx, dst_desc, roads)
            },
            .roads = roads
        };

        ff_id_t new_id = N_FlowFieldID(chunk_coord, target, layer);
        ff_id_t exist_id;
        struct flow_field ff;

        if(on_task && N_FC_GetDestFFMapping(priv->fieldcache, ret, chunk_coord, next_hop.liid, &exist_id)
        && exist_id != new_id && field_work_pending(exist_id)) {

            int base = field_pending_merge_slot(exist_id);
            if(base >= 0 && (field_work_pending(new_id) || s_field_work.nwork < MAX_FIELD_TASKS)) {
                if(!field_work_pending(new_id)) {
                    field_submit_slot((struct field_work_in){
                        .priv = priv,
                        .chunk = chunk_coord,
                        .target = target,
                        .faction_id = faction_id,
                        .layer = layer,
                        .id = new_id,
                        .merge = true,
                        .base_slot = (size_t)base + 1
                    }, NULL);
                }
                N_FC_PutDestFFMapping(priv->fieldcache, ret, chunk_coord, next_hop.liid, new_id);
                goto ff_exists;
            }
            field_finish_pending_merge(exist_id);
        }

        if(N_FC_GetDestFFMapping(priv->fieldcache, ret, chunk_coord, next_hop.liid, &exist_id)
        && N_FC_ContainsFlowField(priv->fieldcache, exist_id)) {

            /* Already made; a due stale-served field falls through. */
            if(new_id == exist_id
            && !N_FC_FlowFieldRebuildDue(priv->fieldcache, exist_id))
                goto ff_exists;

            /* On the tick task a due rebuild of the same field goes to the pool
             * like the destination chunk's, and the stale copy serves meanwhile.
             */
            if(new_id == exist_id && on_task
            && n_request_async_flow(priv, chunk_coord, target, faction_id, layer, new_id))
                goto ff_exists;

            /* This is the edge case when a path to a particular target takes us through
             * the same chunk more than once. This can happen if a chunk is divided into
             * 'islands' by unpathable barriers. 
             */
            const struct flow_field *exist_ff  = N_FC_FlowFieldAt(priv->fieldcache, exist_id);

            /* On the tick task the merge floods on the pool, from a copy taken
             * now, and lands at the same join as the other deferred floods. */
            if(on_task && (field_work_pending(new_id) || s_field_work.nwork < MAX_FIELD_TASKS)) {
                if(!field_work_pending(new_id)) {
                    field_submit_merge((struct field_work_in){
                        .priv = priv,
                        .chunk = chunk_coord,
                        .target = target,
                        .faction_id = faction_id,
                        .layer = layer,
                        .id = new_id
                    }, exist_ff);
                }
                N_FC_PutDestFFMapping(priv->fieldcache, ret, chunk_coord, next_hop.liid, new_id);
                goto ff_exists;
            }

            memcpy(&ff, exist_ff, sizeof(struct flow_field));
            ff.patched = 0;

            uint64_t iff_t0 = SDL_GetPerformanceCounter();
            N_FlowFieldUpdate(chunk_coord, priv, faction_id, layer, target, N_Crowd_At(priv->width, chunk_coord),
                priv->unit_query_ctx, &ff);
            s_tick_diag.ninline_flood++;
            s_tick_diag.inline_flood_us += (SDL_GetPerformanceCounter() - iff_t0) * 1000000
                                         / SDL_GetPerformanceFrequency();
            field_patch_blocked(priv, layer, &ff);
            /* We set the updated flow field for the new (least recently used) key. Since in
             * this case more than one flowfield ID maps to the same field but we only keep
             * one of the IDs, it may be possible that the same flowfield will be redundantly
             * updated at a later time. However, this is largely inconsequential.
             */
            N_FC_PutDestFFMapping(priv->fieldcache, ret, chunk_coord, next_hop.liid, new_id);
            N_FC_PutFlowField(priv->fieldcache, new_id, &ff);

            goto ff_exists;
        }

        N_FC_PutDestFFMapping(priv->fieldcache, ret, chunk_coord, next_hop.liid, new_id);
        if((!N_FC_ContainsFlowField(priv->fieldcache, new_id)
            || N_FC_FlowFieldRebuildDue(priv->fieldcache, new_id))
        && !(on_task && n_request_async_flow(priv, chunk_coord, target, faction_id, layer, new_id))) {

            N_FlowFieldInit(chunk_coord, &ff);
            uint64_t iff_t0 = SDL_GetPerformanceCounter();
            N_FlowFieldUpdate(chunk_coord, priv, faction_id, layer, target, N_Crowd_At(priv->width, chunk_coord),
                priv->unit_query_ctx, &ff);
            s_tick_diag.ninline_flood++;
            s_tick_diag.inline_flood_us += (SDL_GetPerformanceCounter() - iff_t0) * 1000000
                                         / SDL_GetPerformanceFrequency();
            field_patch_blocked(priv, layer, &ff);
            N_FC_PutFlowField(priv->fieldcache, new_id, &ff);
        }

    ff_exists:
        assert(N_FC_ContainsFlowField(priv->fieldcache, new_id) || field_work_pending(new_id));
        /* Reference field in the cache */
        (void)N_FC_FlowFieldAt(priv->fieldcache, new_id);

        if(!surrogate
        && n_los_field_wanted(priv, ret, chunk_coord)
        && !(on_task && los_work_pending(ret, chunk_coord))) {

            assert((abs(prev_los_coord.r - chunk_coord.r) 
                  + abs(prev_los_coord.c - chunk_coord.c)) == 1);
            assert(N_FC_ContainsLOSField(priv->fieldcache, ret, prev_los_coord)
                || (on_task && los_work_pending(ret, prev_los_coord)));

            if(on_task) {
                los_defer_create(priv, map_pos, ret, chunk_coord, dst_desc, &prev_los_coord);
            }else{
                const struct LOS_field *prev_los = N_FC_LOSFieldAt(priv->fieldcache, ret, prev_los_coord);
                assert(prev_los);
                assert(prev_los->chunk.r == prev_los_coord.r && prev_los->chunk.c == prev_los_coord.c);

                struct LOS_field lf;
                N_LOSFieldCreate(ret, chunk_coord, dst_desc, priv, map_pos, priv->unit_query_ctx, &lf, prev_los);
                N_FC_PutLOSField(priv->fieldcache, ret, chunk_coord, &lf);
            }
        }

        prev_los_coord = chunk_coord;
    }
    if(surrogate) {
        ff_id_t stale_id;
        struct coord ends[2] = {{src_desc.chunk_r, src_desc.chunk_c}, {dst_desc.chunk_r, dst_desc.chunk_c}};
        uint16_t end_iids[2] = {src_iid_l, n_lookup_island(priv, layer, dst_desc)};
        for(int i = 0; i < ARR_SIZE(ends); i++) {
            if(N_FC_GetDestFFMapping(priv->fieldcache, ret, ends[i], end_iids[i], &stale_id))
                N_FC_MarkFlowFieldStale(priv->fieldcache, stale_id);
        }
        for(int i = 0; i < vec_size(&path); i++) {
            if(N_FC_GetDestFFMapping(priv->fieldcache, ret, vec_AT(&path, i).portal->chunk,
                                     vec_AT(&path, i).liid, &stale_id))
                N_FC_MarkFlowFieldStale(priv->fieldcache, stale_id);
        }
    }
    vec_portal_destroy(&path);

    s_tick_diag.req_walk_us += (SDL_GetPerformanceCounter() - walk_t0) * 1000000
                             / SDL_GetPerformanceFrequency();
    *out_dest_id = ret; 
    PERF_RETURN(true);
}

static bool n_request_path(void *nav_private, vec2_t xz_src, vec2_t xz_dest, int faction_id,
                           vec3_t map_pos, enum nav_layer layer, bool roads, dest_id_t *out_dest_id)
{
    uint64_t t0 = SDL_GetPerformanceCounter();
    bool ret = n_request_path_impl(nav_private, xz_src, xz_dest, faction_id, map_pos, layer,
                                   roads, out_dest_id);
    s_tick_diag.req_total_us += (SDL_GetPerformanceCounter() - t0) * 1000000
                              / SDL_GetPerformanceFrequency();
    s_tick_diag.nreq++;
    return ret;
}

static struct result field_task(void *arg)
{
    uint64_t t0 = SDL_GetPerformanceCounter();
    size_t *index = arg;
    struct field_work_in *in = &vec_AT(&s_field_work.in, *index);
    struct field_work_out *out = &vec_AT(&s_field_work.out, *index);

    if(in->merge && in->base_slot) {
        size_t base = in->base_slot - 1;
        Sched_AwaitAll(&s_field_work.tids[base], &s_field_work.futures[base], 1);
        out->field = vec_AT(&s_field_work.out, base).field;
        out->field.patched = 0;
    }else if(!in->merge) {
        N_FlowFieldInit(in->chunk, &out->field);
    }
    N_FlowFieldUpdate(in->chunk, in->priv, in->faction_id, in->layer, in->target,
        in->crowded ? &in->crowd : NULL, in->priv->unit_query_ctx, &out->field);

    if(in->target.type != TARGET_ZONE) {
        field_patch_blocked(in->priv, in->layer, &out->field);
    }

    Perf_NavParallelAddSince(t0);
    task_time_note(&s_field_us_sum, &s_field_us_max, &s_nfield_tasks, t0);
    return NULL_RESULT;
}

static bool field_work_pending(ff_id_t ffid)
{
    khiter_t k = kh_get(ffpend, s_field_work.pending, ffid);
    return (k != kh_end(s_field_work.pending));
}

/* Submits the last-pushed field work entry to the task pool. On task pool
 * exhaustion the field is computed inline, keeping the in/out/future arrays
 * index-paired either way.
 */
static void field_submit_slot(struct field_work_in entry, const struct flow_field *base)
{
    if(s_field_dispatch_pc == 0)
        s_field_dispatch_pc = SDL_GetPerformanceCounter();

    size_t idx = 0;
    while(idx < MAX_FIELD_TASKS && s_field_work.occupied[idx])
        idx++;
    assert(idx < MAX_FIELD_TASKS);
    const struct crowd_chunk *crowd = N_Crowd_At(entry.priv->width, entry.chunk);
    entry.crowded = (crowd != NULL);
    if(crowd) {
        entry.crowd = *crowd;
    }
    vec_AT(&s_field_work.in, idx) = entry;
    s_field_work.occupied[idx] = true;
    s_field_work.carried[idx] = false;
    s_field_work.nwork++;
    s_field_work.high = MAX(s_field_work.high, idx + 1);

    int put_status;
    kh_put(ffpend, s_field_work.pending, entry.id, &put_status);
    assert(put_status != -1);
    size_t *arg = &s_field_work.args[idx];
    *arg = idx;

    if(base) {
        vec_AT(&s_field_work.out, idx).field = *base;
        vec_AT(&s_field_work.out, idx).field.patched = 0;
    }

    LF_STORE(&s_field_work.futures[idx].status, FUTURE_INCOMPLETE, LF_SC);
    s_field_work.tids[idx] = Sched_Create(1, field_task, arg,
            "nav::field_task", &s_field_work.futures[idx], TASK_BIG_STACK);
    if(s_field_work.tids[idx] == NULL_TID) {
        field_task(arg);
        LF_STORE(&s_field_work.futures[idx].status, FUTURE_COMPLETE, LF_SC);
    }
}

static void field_submit_work(struct field_work_in entry)
{
    field_submit_slot(entry, NULL);
}

static void field_submit_merge(struct field_work_in entry, const struct flow_field *base)
{
    entry.merge = true;
    field_submit_slot(entry, base);
}

static int field_pending_merge_slot(ff_id_t ffid)
{
    for(size_t idx = 0; idx < s_field_work.high; idx++) {
        if(!s_field_work.occupied[idx] || !vec_AT(&s_field_work.in, idx).merge)
            continue;
        if(vec_AT(&s_field_work.in, idx).id == ffid)
            return (int)idx;
    }
    return -1;
}

/* With the pool full, a merge that a later hop merges into again is finished
 * here, as the inline merge it replaces always was. The slot stays occupied
 * until the join: a chained merge may still read it. */
static void field_finish_pending_merge(ff_id_t ffid)
{
    int idx = field_pending_merge_slot(ffid);
    if(idx < 0)
        return;
    Sched_AwaitAll(&s_field_work.tids[idx], &s_field_work.futures[idx], 1);
    N_FC_PutFlowField(N_FC_GetSingleton(), ffid, &vec_AT(&s_field_work.out, idx).field);
}

static void field_release_slot(size_t idx)
{
    khiter_t k = kh_get(ffpend, s_field_work.pending, vec_AT(&s_field_work.in, idx).id);
    if(k != kh_end(s_field_work.pending))
        kh_del(ffpend, s_field_work.pending, k);
    s_field_work.occupied[idx] = false;
    s_field_work.carried[idx] = false;
    s_field_work.nwork--;
    while(s_field_work.high > 0 && !s_field_work.occupied[s_field_work.high - 1])
        s_field_work.high--;
}

/* Every slot, carried ones included, and the slots are freed: nothing is
 * put in the cache, so this is for shutdown and state clears only. */
static void field_join_work(void)
{
    for(size_t idx = 0; idx < s_field_work.high; idx++) {
        if(!s_field_work.occupied[idx])
            continue;
        Sched_AwaitAll(&s_field_work.tids[idx], &s_field_work.futures[idx], 1);
        field_release_slot(idx);
    }
}

static uint64_t los_pending_key(dest_id_t id, struct coord chunk)
{
    return (((uint64_t)id) << 32) | ((uint64_t)chunk.r << 16) | (uint64_t)chunk.c;
}

static bool los_work_pending(dest_id_t id, struct coord chunk)
{
    khiter_t k = kh_get(lospend, s_los_work.pending, los_pending_key(id, chunk));
    return (k != kh_end(s_los_work.pending));
}

static struct result los_chain_task(void *arg)
{
    uint64_t t0 = SDL_GetPerformanceCounter();
    struct los_chain *chain = arg;

    for(int idx = chain->head; idx != -1; idx = s_los_work.entries[idx].next) {

        struct los_work_entry *e = &s_los_work.entries[idx];
        const struct LOS_field *prev = (e->prev_idx != -1)
                                     ? &s_los_work.entries[e->prev_idx].out
                                     : e->prev;
        N_LOSFieldCreate(chain->id, e->chunk, e->target, s_los_work.priv,
            s_los_work.map_pos, s_los_work.priv->unit_query_ctx, &e->out, prev);
        Sched_TryYield();
    }
    Perf_NavParallelAddSince(t0);
    task_time_note(&s_chain_us_sum, &s_chain_us_max, &s_nchain_tasks, t0);
    return NULL_RESULT;
}

/* On task pool exhaustion the chain is flooded inline, which stays safe: it
 * reads only its own entries and cache-resident predecessors.
 */
static void los_submit_chain(size_t idx)
{
    struct los_chain *chain = &s_los_work.chains[idx];
    LF_STORE(&s_los_work.futures[idx].status, FUTURE_INCOMPLETE, LF_SC);
    s_los_work.tids[idx] = Sched_Create(1, los_chain_task, chain,
        "nav::los_chain_task", &s_los_work.futures[idx], TASK_BIG_STACK);
    if(s_los_work.tids[idx] == NULL_TID) {
        los_chain_task(chain);
        LF_STORE(&s_los_work.futures[idx].status, FUTURE_COMPLETE, LF_SC);
    }
}

static void los_publish_chains(void)
{
    struct nav_private *priv = s_los_work.priv;
    for(size_t i = 0; i < s_los_work.nchains; i++) {

        struct los_chain *chain = &s_los_work.chains[i];
        for(int idx = chain->head; idx != -1; idx = s_los_work.entries[idx].next) {
            struct los_work_entry *e = &s_los_work.entries[idx];
            N_FC_PutLOSField(priv->fieldcache, chain->id, e->chunk, &e->out);
        }
    }
    s_los_work.nentries = 0;
    s_los_work.nchains = 0;
    s_los_work.priv = NULL;
    kh_clear(lospend, s_los_work.pending);
    kh_clear(loschain, s_los_work.chain_index);
}

static void los_flush_chains(void)
{
    N_DispatchLOSChains();
    N_FinishLOSChains();
}

/* Records a LOS field build in place of the serial loops' inline flood. Cached
 * predecessor pointers stay valid until the floods read them: every publish is
 * preceded by a join of all recorded entries, so no capture outlives a cache
 * mutation.
 */
static void los_defer_create(struct nav_private *priv, vec3_t map_pos, dest_id_t id,
                             struct coord chunk_coord, struct tile_desc dst_desc,
                             const struct coord *prev_coord)
{
    khiter_t k = kh_get(loschain, s_los_work.chain_index, id);
    bool new_chain = (k == kh_end(s_los_work.chain_index));

    if(s_los_work.nentries == MAX_LOS_ENTRIES
    || (new_chain && s_los_work.nchains == MAX_LOS_CHAINS)) {
        los_flush_chains();
        new_chain = true;
    }

    s_los_work.priv = priv;
    s_los_work.map_pos = map_pos;

    int chain_idx;
    if(new_chain) {
        chain_idx = s_los_work.nchains++;
        s_los_work.chains[chain_idx] = (struct los_chain){
            .id = id,
            .head = -1,
            .tail = -1
        };
        int status;
        k = kh_put(loschain, s_los_work.chain_index, id, &status);
        assert(status != -1);
        kh_value(s_los_work.chain_index, k) = chain_idx;
    }else{
        chain_idx = kh_value(s_los_work.chain_index, k);
    }
    struct los_chain *chain = &s_los_work.chains[chain_idx];

    int idx = s_los_work.nentries++;
    struct los_work_entry *e = &s_los_work.entries[idx];
    e->chunk = chunk_coord;
    e->target = dst_desc;
    e->prev_idx = -1;
    e->prev = NULL;
    e->next = -1;

    if(prev_coord) {
        khiter_t p = kh_get(lospend, s_los_work.pending, los_pending_key(id, *prev_coord));
        if(p != kh_end(s_los_work.pending)) {
            e->prev_idx = kh_value(s_los_work.pending, p);
        }else{
            e->prev = N_FC_PeekLOSField(priv->fieldcache, id, *prev_coord);
            assert(e->prev);
        }
    }

    if(chain->tail != -1) {
        s_los_work.entries[chain->tail].next = idx;
    }else{
        chain->head = idx;
    }
    chain->tail = idx;

    int status;
    khiter_t pk = kh_put(lospend, s_los_work.pending, los_pending_key(id, chunk_coord), &status);
    assert(status != -1);
    kh_value(s_los_work.pending, pk) = idx;
}

static vec2_t tile_center_location(struct nav_private *priv, vec3_t map_pos, struct tile_desc td)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct box bounds = M_Tile_Bounds(res, map_pos, td);
    return (vec2_t){
        bounds.x - bounds.width / 2.0f,
        bounds.z + bounds.height / 2.0f
    };
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool N_Init(void)
{
    memset(&s_field_work, 0, sizeof(s_field_work));
    /* Slots are addressed by index from task args and read by carried floods
     * across ticks, so the arrays are allocated once and never move.
     */
    vec_in_init(&s_field_work.in);
    vec_out_init(&s_field_work.out);
    if(!vec_in_resize(&s_field_work.in, MAX_FIELD_TASKS)
    || !vec_out_resize(&s_field_work.out, MAX_FIELD_TASKS))
        goto fail_alloc;

    if(NULL == (s_field_work.pending = kh_init(ffpend)))
        goto fail_alloc;

    memset(&s_los_work, 0, sizeof(s_los_work));
    if(NULL == (s_los_work.entries = PF_MALLOC(MAX_LOS_ENTRIES * sizeof(struct los_work_entry))))
        goto fail_alloc;

    if(NULL == (s_los_work.pending = kh_init(lospend)))
        goto fail_alloc;

    if(NULL == (s_los_work.chain_index = kh_init(loschain)))
        goto fail_alloc;

    if(NULL == (s_astar_memo = kh_init(astar_memo)))
        goto fail_alloc;

    vec_inval_init(&s_pending_inval);
    vec_cupd_init(&s_chunk_updates);
    vec_crange_init(&s_pub_ranges);
    vec_crange_init(&s_pub_spans);
    for(int i = 0; i < NAV_LAYER_MAX; i++)
        vec_crange_init(&s_component_ranges[i]);

    if(!N_FC_InitSingleton())
        goto fail_alloc;

    return true;

fail_alloc:
    N_Shutdown();
    return false;
}

struct publish_ctx{
    struct pf_cow_region   *cow;
    const struct cow_range *spans;
};

static int cmp_range_off(const void *a, const void *b)
{
    size_t oa = ((const struct cow_range*)a)->off, ob = ((const struct cow_range*)b)->off;
    return (oa > ob) - (oa < ob);
}

static void n_publish_range(int begin, int end, void *arg)
{
    const struct publish_ctx *ctx = arg;
    pf_cow_publish(ctx->cow, ctx->spans + begin, end - begin + 1);
}

/* The ranges are cut into spans of whole pages that share none, published in
 * parallel.
 */
static void nav_publish(struct nav_private *priv, struct cow_range *ranges, size_t n)
{
    if(!priv->cow)
        return;

    size_t ps = pf_cow_page_size();
    qsort(ranges, n, sizeof(struct cow_range), cmp_range_off);
    vec_crange_reset(&s_pub_spans);

    size_t done = 0;
    for(size_t i = 0; i < n; i++) {
        size_t begin = MAX(ranges[i].off & ~(ps - 1), done);
        size_t end = (ranges[i].off + ranges[i].len + ps - 1) & ~(ps - 1);
        for(size_t off = begin; off < end; off += PUBLISH_SPAN_PAGES * ps) {
            vec_crange_push(&s_pub_spans, (struct cow_range){
                off, MIN(PUBLISH_SPAN_PAGES * ps, end - off), ranges[i].keep
            });
        }
        done = MAX(done, end);
    }

    struct publish_ctx ctx = {
        .cow = priv->cow,
        .spans = vec_size(&s_pub_spans) ? &vec_AT(&s_pub_spans, 0) : NULL
    };
    Sched_ParallelFor(n_publish_range, &ctx, vec_size(&s_pub_spans), 1);
    /* The writer base can move on reset (Windows); re-derive the live chunk pointers. */
    struct nav_chunk *wbase = pf_cow_writer_base(priv->cow);
    size_t layer_chunks = priv->width * priv->height;
    for(int i = 0; i < NAV_LAYER_MAX; i++)
        priv->chunks[i] = wbase + i * layer_chunks;
}

static void n_update_chunk_range(int begin, int end, void *arg)
{
    struct chunk_update *updates = arg;
    for(int i = begin; i <= end; i++) {

        struct chunk_update *cu = &updates[i];
        struct nav_chunk *chunk = &cu->priv->chunks[cu->layer]
                                                   [IDX(cu->coord.r, cu->priv->width, cu->coord.c)];
        if(cu->islands) {
            n_update_local_islands(chunk, true);
        }
        cu->nopened = 0;
        cu->nflipped = n_update_edge_states(cu->priv, cu->layer, chunk, &cu->nopened);
    }
}

static void n_update_components_range(int begin, int end, void *arg)
{
    struct nav_private *priv = arg;
    for(int layer = begin; layer <= end; layer++) {
        if(s_components_dirty[layer]) {
            n_update_components(priv, layer);
        }
    }
}

bool N_UpdatePending(void *nav_private)
{
    struct nav_private *priv = nav_private;
    if(kh_size(priv->road_dirty) > 0)
        return true;
    for(int layer = 0; layer < NAV_LAYER_MAX; layer++) {
        if(kh_size(priv->dirty_chunks[layer]) > 0 || priv->edge_chunks_dirty[layer])
            return true;
    }
    return false;
}

void N_Update(void *nav_private)
{
    PERF_ENTER();

    struct nav_private *priv = nav_private;
    size_t layer_chunks = priv->width * priv->height;
    bool *full_layer = s_full_layer;
    memset(s_full_layer, 0, sizeof(s_full_layer));

    if(kh_size(priv->road_dirty) > 0) {
        PERF_PUSH("roads");
        n_apply_road_changes(priv);
        PERF_POP();
    }

    PERF_PUSH("recompute");
    vec_cupd_reset(&s_chunk_updates);
    for(int layer = 0; layer < NAV_LAYER_MAX; layer++) {

        khash_t(coord) *set = priv->dirty_chunks[layer];
        for(int i = kh_begin(set); i != kh_end(set); i++) {

            if(!kh_exist(set, i))
                continue;

            uint32_t key = kh_key(set, i);
            vec_cupd_push(&s_chunk_updates, (struct chunk_update){
                .priv    = priv,
                .layer   = layer,
                .coord   = (struct coord){ key >> 16, key & 0xffff },
                .islands = priv->local_islands_dirty[layer]
            });
        }
        priv->local_islands_dirty[layer] = false;
    }

    size_t nupdates = vec_size(&s_chunk_updates);
    Sched_ParallelFor(n_update_chunk_range, nupdates ? &vec_AT(&s_chunk_updates, 0) : NULL,
        nupdates, 1);

    size_t next = 0;
    for(int layer = 0; layer < NAV_LAYER_MAX; layer++) {

        s_components_dirty[layer] = false;
        for(; next < nupdates && vec_AT(&s_chunk_updates, next).layer == layer; next++) {

            const struct chunk_update *cu = &vec_AT(&s_chunk_updates, next);
            if(cu->nflipped)
                s_components_dirty[layer] = true;

            /* Defer field-cache invalidation to the navigation tick task, which
             * owns the cache (drained in N_ApplyDeferredInvalidations).
             */
            vec_inval_push(&s_pending_inval, (struct fc_inval_cmd){
                .chunk   = cu->coord,
                .layer   = layer,
                .width   = priv->width,
                .height  = priv->height,
                .through = (cu->nflipped != 0),
                .opened  = (cu->nopened != 0)
            });
        }
        /* The per-dirty-chunk sweep above reconciled every flipped chunk. */
        priv->edge_chunks_dirty[layer] = false;
    }
    Sched_ParallelFor(n_update_components_range, priv, NAV_LAYER_MAX, 1);
    PERF_POP();

    /* Commit the writer view's changes to the canonical so snapshot readers see
     * them: whole layers where roads changed, and elsewhere the dirty chunks and
     * those with a portal whose component changed. */
    PERF_PUSH("publish");
    /* The tiles' counts change every tick where units stand, so the writer keeps those
     * pages; not after a load, which touches those of the whole map. */
    bool keep = nupdates <= NAV_LAYER_MAX * layer_chunks / PUBLISH_KEEP_FRACTION;
    vec_crange_reset(&s_pub_ranges);
    for(int layer = 0; layer < NAV_LAYER_MAX; layer++) {

        if(full_layer[layer]) {
            vec_crange_push(&s_pub_ranges, (struct cow_range){
                (size_t)layer * layer_chunks * sizeof(struct nav_chunk),
                layer_chunks * sizeof(struct nav_chunk)
            });
            continue;
        }

        if(s_components_dirty[layer]) {
            const vec_crange_t *changed = &s_component_ranges[layer];
            for(int i = 0; i < vec_size(changed); i++) {
                vec_crange_push(&s_pub_ranges, vec_AT(changed, i));
            }
        }

        khash_t(coord) *set = priv->dirty_chunks[layer];
        for(int i = kh_begin(set); i != kh_end(set); i++) {
            if(!kh_exist(set, i))
                continue;
            uint32_t key = kh_key(set, i);
            struct coord curr = (struct coord){ key >> 16, key & 0xffff };
            size_t idx = IDX(curr.r, priv->width, curr.c);
            size_t off = ((size_t)layer * layer_chunks + idx) * sizeof(struct nav_chunk);
            size_t counts = offsetof(struct nav_chunk, blockers);
            vec_crange_push(&s_pub_ranges, (struct cow_range){ off, counts, false });
            vec_crange_push(&s_pub_ranges, (struct cow_range){
                off + counts, sizeof(struct nav_chunk) - counts, keep
            });
        }
    }

    size_t nranges = vec_size(&s_pub_ranges);
    nav_publish(priv, nranges ? &vec_AT(&s_pub_ranges, 0) : NULL, nranges);
    PERF_POP();

    for(int layer = 0; layer < NAV_LAYER_MAX; layer++)
        kh_clear(coord, priv->dirty_chunks[layer]);

    PERF_RETURN_VOID();
}

void N_ApplyDeferredInvalidations(void)
{
    memset(&s_tick_diag, 0, sizeof(s_tick_diag));
    s_field_dispatch_pc = 0;
    s_field_tick++;
    LF_STORE(&s_field_us_sum, 0, LF_SC);
    LF_STORE(&s_field_us_max, 0, LF_SC);
    LF_STORE(&s_nfield_tasks, 0, LF_SC);
    LF_STORE(&s_chain_us_sum, 0, LF_SC);
    LF_STORE(&s_chain_us_max, 0, LF_SC);
    LF_STORE(&s_nchain_tasks, 0, LF_SC);
    astar_memo_clear();

    struct fieldcache_ctx *fc = N_FC_GetSingleton();
    N_FC_TickAdvance(fc);
    s_tick_diag.inval_surround += N_FC_InvalidateDynamicSurroundFields(fc);

    for(int i = 0; i < vec_size(&s_pending_inval); i++) {

        const struct fc_inval_cmd *cmd = &vec_AT(&s_pending_inval, i);
        if(cmd->all) {
            field_join_work();
            N_FC_ClearAll(fc);
            continue;
        }
        if(cmd->crowd) {
            N_FC_RefreshAtChunk(fc, cmd->chunk);
            continue;
        }
        N_FC_InvalidateAllAtChunk(fc, cmd->chunk, cmd->layer);
        s_tick_diag.inval_enemy += N_FC_InvalidateNeighbourEnemySeekFields(fc,
            cmd->width, cmd->height, cmd->chunk, cmd->layer);
        if(cmd->through)
            N_FC_InvalidateAllThroughChunk(fc, cmd->chunk, cmd->layer);
        if(cmd->opened)
            N_FC_MarkDetoursOpened(fc, cmd->chunk, cmd->layer);
    }
    vec_inval_reset(&s_pending_inval);
}

void N_GetTickDiag(struct nav_tick_diag *out)
{
    s_tick_diag.nfield_tasks = LF_LOAD(&s_nfield_tasks, LF_SC);
    s_tick_diag.field_us_sum = LF_LOAD(&s_field_us_sum, LF_SC);
    s_tick_diag.field_us_max = LF_LOAD(&s_field_us_max, LF_SC);
    s_tick_diag.nchain_tasks = LF_LOAD(&s_nchain_tasks, LF_SC);
    s_tick_diag.chain_us_sum = LF_LOAD(&s_chain_us_sum, LF_SC);
    s_tick_diag.chain_us_max = LF_LOAD(&s_chain_us_max, LF_SC);
    *out = s_tick_diag;
}

void N_Shutdown(void)
{
    field_join_work();
    astar_memo_clear();
    kh_destroy(astar_memo, s_astar_memo);
    N_FC_ShutdownSingleton();
    vec_inval_destroy(&s_pending_inval);
    vec_cupd_destroy(&s_chunk_updates);
    for(int i = 0; i < NAV_LAYER_MAX; i++)
        vec_crange_destroy(&s_component_ranges[i]);
    vec_crange_destroy(&s_pub_ranges);
    vec_crange_destroy(&s_pub_spans);
    N_Crowd_Shutdown();
    kh_destroy(ffpend, s_field_work.pending);
    vec_in_destroy(&s_field_work.in);
    vec_out_destroy(&s_field_work.out);
    kh_destroy(loschain, s_los_work.chain_index);
    kh_destroy(lospend, s_los_work.pending);
    PF_FREE(s_los_work.entries);
}

/* The tick's task may be reading either: both take effect between two ticks */
void N_SetLookAhead(bool on)
{
    s_look_ahead_set = on;
}

void N_SetCrowdSpread(bool on)
{
    s_crowd_spread_set = on;
}

static void n_crowd_changed(struct coord chunk, void *arg)
{
    (void)arg;
    vec_inval_push(&s_pending_inval, (struct fc_inval_cmd){ .chunk = chunk, .crowd = true });
}

bool N_CrowdSampleDue(void)
{
    return s_crowd_spread && N_Crowd_SampleDue();
}

void N_CrowdAdd(void *nav_private, vec3_t map_pos, vec2_t xz_pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);
    struct tile_desc td;
    if(M_Tile_DescForPoint2D(res, map_pos, xz_pos, &td)) {
        N_Crowd_Add(priv->width, priv->height, td);
    }
}

void N_CrowdTick(void *nav_private)
{
    struct nav_private *priv = nav_private;
    if(s_crowd_spread != s_crowd_spread_set || s_look_ahead != s_look_ahead_set) {
        s_crowd_spread = s_crowd_spread_set;
        s_look_ahead = s_look_ahead_set;
        N_Crowd_Clear();
        vec_inval_push(&s_pending_inval, (struct fc_inval_cmd){ .all = true });
    }
    if(s_crowd_spread) {
        N_Crowd_Tick(priv->width, priv->height, n_crowd_changed, NULL);
    }
}

uint64_t N_CrowdDetHash(const char *dump)
{
    (void)dump;
    return N_Crowd_DetHash();
}

void N_ClearState(void)
{
    N_SaveBarrier();
}

void N_SaveBarrier(void)
{
    field_join_work();
    astar_memo_clear();
    vec_inval_reset(&s_pending_inval);
    N_FC_ClearAll(N_FC_GetSingleton());
    N_Crowd_Clear();
}

void N_DestroyCtx(void *nav_private)
{
    assert(nav_private);
    struct nav_private *priv = nav_private;

    for(int i = 0; i < NAV_LAYER_MAX; i++) {
        kh_destroy(coord, priv->dirty_chunks[i]);
    }
    kh_destroy(coord, priv->road_dirty);
    kh_destroy(softref, priv->soft_refs);
}

bool N_InitCtx(void *nav_private)
{
    assert(nav_private);
    struct nav_private *priv = nav_private;
    memset(priv, 0, sizeof(struct nav_private));

    /* Every navigation context shares the one task-owned field cache. */
    priv->fieldcache = N_FC_GetSingleton();
    assert(priv->fieldcache);

    for(int i = 0; i < NAV_LAYER_MAX; i++) {
        if((priv->dirty_chunks[i] = kh_init(coord)) == NULL)
            goto fail_alloc;
        priv->edge_states_dirty[i] = true;
    }
    if((priv->road_dirty = kh_init(coord)) == NULL)
        goto fail_alloc;
    if((priv->soft_refs = kh_init(softref)) == NULL)
        goto fail_alloc;
    return true;

fail_alloc:
    N_DestroyCtx(priv);
    return false;
}

void N_ClearCtx(void *nav_private)
{
    assert(nav_private);
    struct nav_private *priv = nav_private;

    for(int i = 0; i < NAV_LAYER_MAX; i++) {
        priv->local_islands_dirty[i] = false;
        priv->edge_states_dirty[i] = true;
        priv->edge_chunks_dirty[i] = false;
        kh_clear(coord, priv->dirty_chunks[i]);
    }
    kh_clear(coord, priv->road_dirty);
    kh_clear(softref, priv->soft_refs);

    N_FC_ClearAll(priv->fieldcache);
    N_FC_ClearStats(priv->fieldcache);
}

void *N_NewCtxForMapData(size_t w, size_t h, size_t chunk_w, size_t chunk_h,
                         const struct tile **chunk_tiles, bool update)
{
    struct nav_private *ret;
    ret = PF_MALLOC(sizeof(struct nav_private));
    if(!ret)
        goto fail_alloc;
    memset(ret->island_groups, 0, sizeof(ret->island_groups));

    if(!N_InitCtx(ret))
        goto fail_init_ctx;

    ret->width = w;
    ret->height = h;
    ret->layer_mask = NAV_LAYER_MASK_ALL;
    LF_STORE(&s_road_cells, 0, LF_SC);
    ret->window = (struct nav_window){0, 0, (int)h - 1, (int)w - 1};

    /* One copy-on-write region holds all layers' chunks (inlined portal_travel_costs
     * makes each chunk self-contained). The live nav builds/mutates the private writer
     * view; snapshots read the canonical view, refreshed by N_PublishLive. */
    ret->cow = pf_cow_create(NAV_LAYER_MAX * w * h * sizeof(struct nav_chunk));
    if(!ret->cow)
        goto fail_alloc_chunks;
    struct nav_chunk *chunkmem = pf_cow_writer_base(ret->cow);
    for(int i = 0; i < NAV_LAYER_MAX; i++)
        ret->chunks[i] = chunkmem + i * (w * h);

    assert(FIELD_RES_R >= chunk_h && FIELD_RES_R % chunk_h == 0);
    assert(FIELD_RES_C >= chunk_w && FIELD_RES_C % chunk_w == 0);

    for(int layer = 0; layer < NAV_LAYER_MAX; layer++) {
    
        /* First build the base cost field based on terrain */
        for(int chunk_r = 0; chunk_r < ret->height; chunk_r++){
        for(int chunk_c = 0; chunk_c < ret->width;  chunk_c++){

            struct nav_chunk *curr_chunk = &ret->chunks[layer][IDX(chunk_r, ret->width, chunk_c)];
            const struct tile *curr_tiles = chunk_tiles[IDX(chunk_r, ret->width, chunk_c)];
            curr_chunk->num_portals = 0;
            memset(curr_chunk->road, 0, sizeof(curr_chunk->road));
            curr_chunk->nroad = 0;
            curr_chunk->close_slits = (layer == NAV_LAYER_GROUND_1X1);

            for(int tile_r = 0; tile_r < chunk_h; tile_r++) {
            for(int tile_c = 0; tile_c < chunk_w; tile_c++) {

                if(update) {
                    const struct tile *curr_tile = &curr_tiles[tile_r * chunk_w + tile_c];
                    n_set_cost_for_tile(layer, curr_chunk, chunk_w, chunk_h, 
                        tile_r, tile_c, curr_tile);
                }else{
                    n_clear_cost_for_tile(curr_chunk, chunk_w, chunk_h, tile_r, tile_c);
                }
            }}
            memset(curr_chunk->blockers, 0, sizeof(curr_chunk->blockers));
            memset(curr_chunk->static_blockers, 0, sizeof(curr_chunk->static_blockers));
            memset(curr_chunk->reserved, 0, sizeof(curr_chunk->reserved));
            memset(curr_chunk->soft_blocks, 0, sizeof(curr_chunk->soft_blocks));
            memset(curr_chunk->factions, 0, sizeof(curr_chunk->factions));
        }}

        n_make_cliff_edges(ret, chunk_tiles, layer, chunk_w, chunk_h);
        n_erode_impassable(ret, layer);
        n_update_portals(ret, layer);
        n_update_island_field(ret, layer);
        n_update_local_island_field(ret, layer);
    }

    ret->unit_query_ctx = NULL;
    /* Make the freshly-built writer view visible to snapshot readers. */
    N_PublishLive(ret);
    return ret;

fail_alloc_chunks:
fail_init_ctx:
    N_FreeCtx(ret);
fail_alloc:
    return NULL;
}

void N_FreeCtx(void *nav_private)
{
    assert(nav_private);
    struct nav_private *priv = nav_private;

    N_DestroyCtx(priv);

    for(int i = 0; i < NAV_LAYER_MAX; i++) {
        PF_FREE(priv->island_groups[i]);
    }
    pf_cow_destroy(priv->cow);
    PF_FREE(nav_private);
}

void *N_NewReaderCtx(const void *live_nav)
{
    const struct nav_private *live = live_nav;
    struct nav_private *r = PF_MALLOC(sizeof(struct nav_private));
    if(!r)
        return NULL;

    *r = *live;
    r->cow = NULL;
    r->unit_query_ctx = NULL;
    r->soft_refs = NULL;

    struct nav_chunk *cbase = (struct nav_chunk*)pf_cow_reader_base(live->cow);
    size_t layer_chunks = live->width * live->height;
    /* A reader sees the published chunks, whose islands and edges were
     * brought up to date when they were published; the writer's pending
     * changes, and the sets that track them, are not its own.
     */
    for(int i = 0; i < NAV_LAYER_MAX; i++) {
        r->chunks[i] = cbase + i * layer_chunks;
        r->dirty_chunks[i] = NULL;
        r->island_groups[i] = NULL;
        r->local_islands_dirty[i] = false;
        r->edge_chunks_dirty[i] = false;
    }
    return r;
}

void N_FreeReaderCtx(void *reader_nav)
{
    PF_FREE(reader_nav);
}

void N_PublishLive(void *nav_private)
{
    struct nav_private *priv = nav_private;
    if(!priv->cow)
        return;
    struct cow_range full = {
        0, NAV_LAYER_MAX * priv->width * priv->height * sizeof(struct nav_chunk)
    };
    nav_publish(priv, &full, 1);
}

void N_SetNavUnitQueryCtx(void *nav_private, struct nav_unit_query_ctx *ctx)
{
    assert(nav_private);
    struct nav_private *priv = nav_private;
    priv->unit_query_ctx = ctx;
}

size_t N_CostBaseBufferSize(void *nav_private)
{
    struct nav_private *priv = nav_private;
    size_t nlayers = NAV_LAYER_MAX;

    struct map_resolution res;
    N_GetResolution(priv, &res);

    size_t chunk_size = sizeof(((struct nav_chunk*)NULL)->cost_base);
    return (nlayers * res.chunk_w * res.chunk_h * chunk_size);
}

size_t N_BlockersBufferSize(void *nav_private)
{
    struct nav_private *priv = nav_private;
    size_t nlayers = NAV_LAYER_MAX;

    struct map_resolution res;
    N_GetResolution(priv, &res);

    size_t chunk_size = sizeof(((struct nav_chunk*)NULL)->blockers);
    return (nlayers * res.chunk_w * res.chunk_h * chunk_size);
}

size_t N_CopyCostBasePacked(void *nav_private, void *out, size_t maxout)
{
    size_t ret = 0;
    struct nav_private *priv = nav_private;
    unsigned char *cursor = out;

    struct map_resolution res;
    N_GetResolution(priv, &res);

    for(enum nav_layer layer = 0; layer < NAV_LAYER_MAX; layer++) {

        /* Store each layer's chunks in row-major order. This way
         * we can index it later in the same way.
         */
        for(int chunk_r = 0; chunk_r < res.chunk_h; chunk_r++) {
        for(int chunk_c = 0; chunk_c < res.chunk_w; chunk_c++) {
            const struct nav_chunk *chunk = &priv->chunks[layer]
                                                         [IDX(chunk_r, priv->width, chunk_c)];
            size_t copy_size = sizeof(chunk->cost_base);
            if(ret + copy_size > maxout)
                return ret;

            memcpy(cursor, &chunk->cost_base, copy_size);
            ret += copy_size;
            cursor += copy_size;
        }}
    }
    return ret;
}

size_t N_CopyBlockersPacked(void *nav_private, void *out, size_t maxout)
{
    size_t ret = 0;
    struct nav_private *priv = nav_private;
    unsigned char *cursor = out;

    struct map_resolution res;
    N_GetResolution(priv, &res);

    for(enum nav_layer layer = 0; layer < NAV_LAYER_MAX; layer++) {

        /* Store each layer's chunks in row-major order. This way
         * we can index it later in the same way.
         */
        for(int chunk_r = 0; chunk_r < res.chunk_h; chunk_r++) {
        for(int chunk_c = 0; chunk_c < res.chunk_w; chunk_c++) {
            const struct nav_chunk *chunk = &priv->chunks[layer]
                                                         [IDX(chunk_r, priv->width, chunk_c)];
            size_t copy_size = sizeof(chunk->blockers);
            if(ret + copy_size > maxout)
                return ret;

            memcpy(cursor, &chunk->blockers, copy_size);
            ret += copy_size;
            cursor += copy_size;
        }}
    }
    return ret;
}

void N_RenderOverlayText(const char *text, vec4_t map_pos, 
                         mat4x4_t *model, mat4x4_t *view, mat4x4_t *proj)
{
    vec2_t vres = UI_GetTextVres();
    vec2_t adj_vres = UI_ArAdjustedVRes(vres);

    vec4_t ws_pos_homo;
    PFM_Mat4x4_Mult4x1(model, &map_pos, &ws_pos_homo);
    ws_pos_homo.x /= ws_pos_homo.w;
    ws_pos_homo.z /= ws_pos_homo.w;

    vec4_t clip, tmp;
    PFM_Mat4x4_Mult4x1(view, &ws_pos_homo, &tmp);
    PFM_Mat4x4_Mult4x1(proj, &tmp, &clip);
    vec3_t ndc = (vec3_t){ 
        clip.x / clip.w, 
        clip.y / clip.w, 
        clip.z / clip.w
    };

    float screen_x = (ndc.x + 1.0f) * adj_vres.x/2.0f;
    float screen_y = adj_vres.y - ((ndc.y + 1.0f) * adj_vres.y/2.0f);

    float len = strlen(text) * 8.0f;
    struct rect bounds = (struct rect){screen_x - len/2.0f, screen_y, len, 25};
    UI_DrawText(text, bounds, (struct rgba){255, 0, 0, 255});
}

void N_RenderPathableChunk(void *nav_private, mat4x4_t *chunk_model,
                           const struct map *map, int chunk_r, int chunk_c,
                           enum nav_layer layer)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const struct nav_private *priv = nav_private;
    assert(chunk_r < priv->height);
    assert(chunk_c < priv->width);

    vec2_t corners_buff[4 * FIELD_RES_R * FIELD_RES_C];
    vec3_t colors_buff[FIELD_RES_R * FIELD_RES_C];

    const struct nav_chunk *chunk = &priv->chunks[layer]
                                                 [IDX(chunk_r, priv->width, chunk_c)];

    n_render_portals(chunk, chunk_model, map, (vec3_t){1.0f, 1.0f, 0.0f});

    vec2_t *corners_base = corners_buff;
    vec3_t *colors_base = colors_buff; 

    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim, 
                               -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim, 
                               -chunk_z_dim, chunk_z_dim);

        *corners_base++ = (vec2_t){square_x, square_z};
        *corners_base++ = (vec2_t){square_x, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z};

        *colors_base++ = chunk->cost_base[r][c] == COST_IMPASSABLE ? (vec3_t){1.0f, 0.0f, 0.0f}
                                                                   : (vec3_t){0.0f, 1.0f, 0.0f};
    }}

    assert(colors_base == colors_buff + ARR_SIZE(colors_buff));
    assert(corners_base == corners_buff + ARR_SIZE(corners_buff));

    size_t count = FIELD_RES_R * FIELD_RES_C;
    bool on_water_surface = false;
    R_PushCmd((struct rcmd){
        .func = R_GL_DrawMapOverlayQuads,
        .nargs = 6,
        .args = {
            R_PushArg(corners_buff, sizeof(corners_buff)),
            R_PushArg(colors_buff, sizeof(colors_buff)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            R_PushArg(&on_water_surface, sizeof(bool)),
            (void*)G_GetPrevTickMap(),
        },
    });
}

void N_RenderPathFlowField(void *nav_private, const struct map *map, 
                           mat4x4_t *chunk_model, int chunk_r, int chunk_c, 
                           dest_id_t id)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const struct nav_private *priv = nav_private;
    assert(chunk_r < priv->height);
    assert(chunk_c < priv->width);

    vec2_t positions_buff[FIELD_RES_R * FIELD_RES_C];
    vec2_t dirs_buff[FIELD_RES_R * FIELD_RES_C];

    ff_id_t field_id;
    bool found = false;
    for(uint16_t iid = 0; iid < 64 && !found; iid++) {
        found = N_FC_GetDestFFMapping(priv->fieldcache, id, (struct coord){chunk_r, chunk_c},
                                      iid, &field_id);
    }
    if(!found)
        return;
    const struct flow_field *ff = N_FC_FlowFieldAt(priv->fieldcache, field_id);
    if(!ff)
        return;

    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim, 
                               -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim, 
                               -chunk_z_dim, chunk_z_dim);

        positions_buff[r * FIELD_RES_C + c] = (vec2_t){
            square_x - square_x_len / 2.0f,
            square_z + square_z_len / 2.0f
        };
        dirs_buff[r * FIELD_RES_C + c] = N_FlowDir(ff->field[r][c].dir_idx);
    }}

    size_t count = FIELD_RES_R * FIELD_RES_C;
    R_PushCmd((struct rcmd){
        .func = R_GL_DrawFlowField,
        .nargs = 5,
        .args = {
            R_PushArg(positions_buff, sizeof(positions_buff)),
            R_PushArg(dirs_buff, sizeof(dirs_buff)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            (void*)G_GetPrevTickMap(),
        },
    });
}

void N_RenderLOSField(void *nav_private, const struct map *map, mat4x4_t *chunk_model, 
                      int chunk_r, int chunk_c, dest_id_t id)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const struct nav_private *priv = nav_private;
    assert(chunk_r < priv->height);
    assert(chunk_c < priv->width);

    vec2_t corners_buff[4 * FIELD_RES_R * FIELD_RES_C];
    vec3_t colors_buff[FIELD_RES_R * FIELD_RES_C];

    if(!N_FC_ContainsLOSField(priv->fieldcache, id, (struct coord){chunk_r, chunk_c}))
        return;

    const struct LOS_field *lf = N_FC_LOSFieldAt(priv->fieldcache, id, (struct coord){chunk_r, chunk_c});
    if(!lf)
        return;

    vec2_t *corners_base = corners_buff;
    vec3_t *colors_base = colors_buff; 

    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim, 
                               -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim, 
                               -chunk_z_dim, chunk_z_dim);

        *corners_base++ = (vec2_t){square_x, square_z};
        *corners_base++ = (vec2_t){square_x, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z};

        *colors_base++ = lf->field[r][c].visible ? (vec3_t){1.0f, 1.0f, 0.0f}
                                                 : (vec3_t){0.0f, 0.0f, 0.0f};
    }}

    assert(colors_base == colors_buff + ARR_SIZE(colors_buff));
    assert(corners_base == corners_buff + ARR_SIZE(corners_buff));

    size_t count = FIELD_RES_R * FIELD_RES_C;
    bool on_water_surface = false;
    R_PushCmd((struct rcmd){
        .func = R_GL_DrawMapOverlayQuads,
        .nargs = 6,
        .args = {
            R_PushArg(corners_buff, sizeof(corners_buff)),
            R_PushArg(colors_buff, sizeof(colors_buff)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            R_PushArg(&on_water_surface, sizeof(bool)),
            (void*)G_GetPrevTickMap(),
        },
    });
}

void N_RenderEnemySeekField(void *nav_private, const struct map *map, mat4x4_t *chunk_model, 
                            int chunk_r, int chunk_c, enum nav_layer layer, int faction_id)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const struct nav_private *priv = nav_private;
    assert(chunk_r < priv->height);
    assert(chunk_c < priv->width);

    vec2_t positions_buff[FIELD_RES_R * FIELD_RES_C];
    vec2_t dirs_buff[FIELD_RES_R * FIELD_RES_C];

    vec2_t corners_buff[4 * FIELD_RES_R * FIELD_RES_C];
    vec3_t colors_buff[FIELD_RES_R * FIELD_RES_C];

    vec2_t *corners_base = corners_buff;
    vec3_t *colors_base = colors_buff; 

    struct field_target target = (struct field_target){
        .type = TARGET_ENEMIES,
        .enemies.faction_id = faction_id,
        /* rest of the fields are unused */
    };
    ff_id_t ffid = N_FlowFieldID((struct coord){chunk_r, chunk_c}, target, layer);
    if(!N_FC_ContainsFlowField(priv->fieldcache, ffid))
        return;

    const struct flow_field *ff = N_FC_FlowFieldAt(priv->fieldcache, ffid);
    if(!ff)
        return;

    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim, 
                               -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim, 
                               -chunk_z_dim, chunk_z_dim);

        positions_buff[r * FIELD_RES_C + c] = (vec2_t){
            square_x - square_x_len / 2.0f,
            square_z + square_z_len / 2.0f
        };
        dirs_buff[r * FIELD_RES_C + c] = N_FlowDir(ff->field[r][c].dir_idx);

        *corners_base++ = (vec2_t){square_x, square_z};
        *corners_base++ = (vec2_t){square_x, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z};

        *colors_base++ = ff->field[r][c].dir_idx == FD_NONE ? (vec3_t){1.0f, 0.0f, 0.0f}
                                                            : (vec3_t){0.0f, 1.0f, 0.0f};
    }}

    assert(colors_base == colors_buff + ARR_SIZE(colors_buff));
    assert(corners_base == corners_buff + ARR_SIZE(corners_buff));

    size_t count = FIELD_RES_R * FIELD_RES_C;
    R_PushCmd((struct rcmd){
        .func = R_GL_DrawFlowField,
        .nargs = 5,
        .args = {
            R_PushArg(positions_buff, sizeof(positions_buff)),
            R_PushArg(dirs_buff, sizeof(dirs_buff)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            (void*)G_GetPrevTickMap(),
        },
    });
    bool on_water_surface = false;
    R_PushCmd((struct rcmd){
        .func = R_GL_DrawMapOverlayQuads,
        .nargs = 6,
        .args = {
            R_PushArg(corners_buff, sizeof(corners_buff)),
            R_PushArg(colors_buff, sizeof(colors_buff)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            R_PushArg(&on_water_surface, sizeof(bool)),
            (void*)G_GetPrevTickMap(),
        },
    });
}

void N_RenderGroupArrivalField(void *nav_private, vec3_t map_pos, mat4x4_t *chunk_model,
                               int chunk_r, int chunk_c, enum nav_layer layer,
                               vec2_t centre_pos, uint16_t radius, dest_id_t dest_id)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const struct nav_private *priv = nav_private;
    assert(chunk_r < priv->height);
    assert(chunk_c < priv->width);

    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc centre_tile;
    if(!M_Tile_DescForPoint2D(res, map_pos, centre_pos, &centre_tile))
        return;

    /* The LOS field (tiles visible from the goal) is planned with the path, so it is
     * cached well before the zone field, which is only built for chunks a unit actually
     * pulls it in (and in-LOS units go straight, so they never do). Render the two
     * independently: the yellow LOS wedge shows during the approach, the green flow and
     * blue sinks appear once the zone field exists.
     */
    const struct LOS_field *lf = NULL;
    if(N_FC_ContainsLOSField(priv->fieldcache, dest_id, (struct coord){chunk_r, chunk_c}))
        lf = N_FC_LOSFieldAt(priv->fieldcache, dest_id, (struct coord){chunk_r, chunk_c});

    struct field_target target = (struct field_target){
        .type = TARGET_ZONE,
        .zone.centre = centre_tile,
        .zone.radius = radius
    };
    ff_id_t ffid = N_FlowFieldID((struct coord){chunk_r, chunk_c}, target, layer);
    const struct flow_field *ff = NULL;
    if(N_FC_ContainsFlowField(priv->fieldcache, ffid)) {
        ff = N_FC_FlowFieldAt(priv->fieldcache, ffid);
        /* A degenerate field (every cell a sink) means no reachable seeds; ignore it. */
        bool has_flow = false;
        for(int r = 0; ff && r < FIELD_RES_R && !has_flow; r++) {
        for(int c = 0; c < FIELD_RES_C && !has_flow; c++) {
            if(ff->field[r][c].dir_idx != FD_NONE)
                has_flow = true;
        }}
        if(!has_flow)
            ff = NULL;
    }

    if(!ff && !lf)
        return;

    vec2_t positions_buff[FIELD_RES_R * FIELD_RES_C];
    vec2_t dirs_buff[FIELD_RES_R * FIELD_RES_C];
    vec2_t corners_buff[4 * FIELD_RES_R * FIELD_RES_C];
    vec3_t colors_buff[FIELD_RES_R * FIELD_RES_C];

    int nquads = 0;
    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim,
                               -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim,
                               -chunk_z_dim, chunk_z_dim);

        positions_buff[r * FIELD_RES_C + c] = (vec2_t){
            square_x - square_x_len / 2.0f,
            square_z + square_z_len / 2.0f
        };
        dirs_buff[r * FIELD_RES_C + c] = ff ? N_FlowDir(ff->field[r][c].dir_idx)
                                            : (vec2_t){0.0f, 0.0f};

        /* Blue: cost-zero sinks (open goal tiles). Red: blocked or impassable tiles,
         * which a unit can never stand on. Both carry FD_NONE in the flow field, so they
         * are split here by an explicit blocked test. Yellow: tiles in line of sight of
         * the goal. Green: tiles that flow toward the sinks. A tile with neither a flow
         * field nor LOS is left undrawn.
         */
        vec3_t color;
        bool draw = true;
        if(ff && ff->field[r][c].dir_idx == FD_NONE) {
            struct tile_desc td = {.chunk_r = chunk_r, .chunk_c = chunk_c,
                                   .tile_r = r, .tile_c = c};
            color = n_tile_blocked((struct nav_private*)nav_private, layer, td)
                  ? (vec3_t){1.0f, 0.0f, 0.0f}
                  : (vec3_t){0.0f, 0.0f, 1.0f};
        }
        else if(lf && lf->field[r][c].visible)
            color = (vec3_t){1.0f, 1.0f, 0.0f};
        else if(ff)
            color = (vec3_t){0.0f, 1.0f, 0.0f};
        else
            draw = false;

        if(draw) {
            corners_buff[nquads * 4 + 0] = (vec2_t){square_x, square_z};
            corners_buff[nquads * 4 + 1] = (vec2_t){square_x, square_z + square_z_len};
            corners_buff[nquads * 4 + 2] = (vec2_t){square_x - square_x_len, square_z + square_z_len};
            corners_buff[nquads * 4 + 3] = (vec2_t){square_x - square_x_len, square_z};
            colors_buff[nquads] = color;
            nquads++;
        }
    }}

    if(ff) {
        size_t count = FIELD_RES_R * FIELD_RES_C;
        R_PushCmd((struct rcmd){
            .func = R_GL_DrawFlowField,
            .nargs = 5,
            .args = {
                R_PushArg(positions_buff, sizeof(positions_buff)),
                R_PushArg(dirs_buff, sizeof(dirs_buff)),
                R_PushArg(&count, sizeof(count)),
                R_PushArg(chunk_model, sizeof(*chunk_model)),
                (void*)G_GetPrevTickMap(),
            },
        });
    }
    if(nquads > 0) {
        bool on_water_surface = false;
        size_t qcount = nquads;
        R_PushCmd((struct rcmd){
            .func = R_GL_DrawMapOverlayQuads,
            .nargs = 6,
            .args = {
                R_PushArg(corners_buff, sizeof(vec2_t) * 4 * nquads),
                R_PushArg(colors_buff, sizeof(vec3_t) * nquads),
                R_PushArg(&qcount, sizeof(qcount)),
                R_PushArg(chunk_model, sizeof(*chunk_model)),
                R_PushArg(&on_water_surface, sizeof(bool)),
                (void*)G_GetPrevTickMap(),
            },
        });
    }
}

void N_RenderSurroundField(void *nav_private, const struct map *map, mat4x4_t *chunk_model, 
                           int chunk_r, int chunk_c, enum nav_layer layer, uint32_t ent, float range)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const struct nav_private *priv = nav_private;
    assert(chunk_r < priv->height);
    assert(chunk_c < priv->width);

    vec2_t positions_buff[FIELD_RES_R * FIELD_RES_C];
    vec2_t dirs_buff[FIELD_RES_R * FIELD_RES_C];

    struct field_target target = (struct field_target){
        .type = TARGET_ENTITY,
        .ent.target = ent,
        .ent.range = range,
        /* rest of the fields are unused */
    };
    ff_id_t ffid = N_FlowFieldID((struct coord){chunk_r, chunk_c}, target, layer);
    const struct flow_field *ff = N_FC_FlowFieldAt(priv->fieldcache, ffid);
    if(!ff)
        return;

    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim, 
                               -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim, 
                               -chunk_z_dim, chunk_z_dim);

        positions_buff[r * FIELD_RES_C + c] = (vec2_t){
            square_x - square_x_len / 2.0f,
            square_z + square_z_len / 2.0f
        };
        dirs_buff[r * FIELD_RES_C + c] = N_FlowDir(ff->field[r][c].dir_idx);
    }}

    size_t count = FIELD_RES_R * FIELD_RES_C;
    R_PushCmd((struct rcmd){
        .func = R_GL_DrawFlowField,
        .nargs = 5,
        .args = {
            R_PushArg(positions_buff, sizeof(positions_buff)),
            R_PushArg(dirs_buff, sizeof(dirs_buff)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            (void*)G_GetPrevTickMap(),
        },
    });
}

void N_RenderNavigationBlockers(void *nav_private, const struct map *map, 
                                mat4x4_t *chunk_model, int chunk_r, int chunk_c,
                                enum nav_layer layer)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const struct nav_private *priv = nav_private;
    assert(chunk_r < priv->height);
    assert(chunk_c < priv->width);

    vec2_t corners_buff[4 * FIELD_RES_R * FIELD_RES_C];
    vec3_t colors_buff[FIELD_RES_R * FIELD_RES_C];

    const struct nav_chunk *chunk = &priv->chunks[layer]
                                                 [IDX(chunk_r, priv->width, chunk_c)];

    vec2_t *corners_base = corners_buff;
    vec3_t *colors_base = colors_buff; 

    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim, -chunk_x_dim, 
                               chunk_x_dim);
        float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim, -chunk_z_dim, 
                               chunk_z_dim);

        *corners_base++ = (vec2_t){square_x, square_z};
        *corners_base++ = (vec2_t){square_x, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z};

        *colors_base++ = chunk->blockers[r][c] ? (vec3_t){1.0f, 0.0f, 0.0f}
                       : chunk->reserved[r][c] ? (vec3_t){1.0f, 1.0f, 0.0f}
                                               : (vec3_t){0.0f, 1.0f, 0.0f};
    }}

    assert(colors_base == colors_buff + ARR_SIZE(colors_buff));
    assert(corners_base == corners_buff + ARR_SIZE(corners_buff));

    size_t count = FIELD_RES_R * FIELD_RES_C;
    bool on_water_surface = false;
    R_PushCmd((struct rcmd){
        .func = R_GL_DrawMapOverlayQuads,
        .nargs = 6,
        .args = {
            R_PushArg(corners_buff, sizeof(corners_buff)),
            R_PushArg(colors_buff, sizeof(colors_buff)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            R_PushArg(&on_water_surface, sizeof(bool)),
            (void*)G_GetPrevTickMap(),
        },
    });
}

void N_RenderMapCover(void *nav_private, const struct map *map,
                      mat4x4_t *chunk_model, int chunk_r, int chunk_c)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    vec2_t corners_buff[4 * TILES_PER_CHUNK_HEIGHT * TILES_PER_CHUNK_WIDTH];
    vec3_t colors_buff[TILES_PER_CHUNK_HEIGHT * TILES_PER_CHUNK_WIDTH];

    vec2_t *corners_base = corners_buff;
    vec3_t *colors_base = colors_buff;

    for(int r = 0; r < TILES_PER_CHUNK_HEIGHT; r++) {
    for(int c = 0; c < TILES_PER_CHUNK_WIDTH; c++) {

        float square_x_len = (1.0f / TILES_PER_CHUNK_WIDTH)  * chunk_x_dim;
        float square_z_len = (1.0f / TILES_PER_CHUNK_HEIGHT) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / TILES_PER_CHUNK_WIDTH)  * chunk_x_dim, -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP( (((float)r) / TILES_PER_CHUNK_HEIGHT) * chunk_z_dim, -chunk_z_dim, chunk_z_dim);

        *corners_base++ = (vec2_t){square_x,                  square_z               };
        *corners_base++ = (vec2_t){square_x,                  square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len,   square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len,   square_z               };

        struct tile_desc td = {chunk_r, chunk_c, r, c};
        struct tile *tile = NULL;
        M_TileForDesc(map, td, &tile);
        assert(tile);

        switch(tile->cover) {
        case TILE_COVER_GRASS_FULL:
            *colors_base++ = (vec3_t){0.0f, 1.0f, 0.0f};
            break;
        case TILE_COVER_GRASS_SPARSE:
            *colors_base++ = (vec3_t){1.0f, 1.0f, 0.0f};
            break;
        default:
            *colors_base++ = (vec3_t){1.0f, 0.0f, 0.0f};
            break;
        }
    }}

    assert(colors_base == colors_buff + ARR_SIZE(colors_buff));
    assert(corners_base == corners_buff + ARR_SIZE(corners_buff));

    size_t count = TILES_PER_CHUNK_HEIGHT * TILES_PER_CHUNK_WIDTH;
    bool on_water_surface = false;
    R_PushCmd((struct rcmd){
        .func = R_GL_DrawMapOverlayQuads,
        .nargs = 6,
        .args = {
            R_PushArg(corners_buff, sizeof(corners_buff)),
            R_PushArg(colors_buff, sizeof(colors_buff)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            R_PushArg(&on_water_surface, sizeof(bool)),
            (void*)G_GetPrevTickMap(),
        },
    });
}

void N_RenderBuildableTiles(void *nav_private, const struct map *map,
                            mat4x4_t *chunk_model, int chunk_r, int chunk_c,
                            const struct obb *obb, enum nav_layer layer, 
                            bool blocked, bool allow_shore, int faction_id, bool blocked_on_top)
{
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    const struct nav_chunk *chunk = &priv->chunks[layer]
                                                 [IDX(chunk_r, priv->width, chunk_c)];

    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    struct map_resolution res;
    N_GetResolution(priv, &res);
    vec3_t map_pos = M_GetPos(map);

    struct map_resolution tile_res;
    M_GetResolution(map, &tile_res);

    struct tile_desc tds[2048];
    size_t ntiles = M_Tile_AllUnderObj(map_pos, res, obb, tds, ARR_SIZE(tds));

    uint16_t enemies = (faction_id < 0) ? 0 : G_GetEnemyFactions(faction_id);
    khash_t(td) *tileset = n_moving_entities_tileset(priv, map_pos, obb,
        (faction_id < 0) ? NULL : &enemies);
    assert(tileset);

    khash_t(td) *building_tileset = n_non_collidable_buildings_tileset(priv, map_pos, obb);
    assert(building_tileset);

    vec2_t corners_buff[4 * FIELD_RES_R * FIELD_RES_C];
    vec3_t colors_buff[FIELD_RES_R * FIELD_RES_C];

    size_t count = 0;
    vec2_t *corners_base = corners_buff;
    vec3_t *colors_base = colors_buff; 

    for(int i = 0; i < ntiles; i++) {

        if(tds[i].chunk_r != chunk_r || tds[i].chunk_c != chunk_c)
            continue;

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)tds[i].tile_c) / FIELD_RES_C) * chunk_x_dim, 
                               -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP((((float)tds[i].tile_r) / FIELD_RES_R) * chunk_z_dim, 
                               -chunk_z_dim, chunk_z_dim);

        *corners_base++ = (vec2_t){square_x, square_z};
        *corners_base++ = (vec2_t){square_x, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z + square_z_len};
        *corners_base++ = (vec2_t){square_x - square_x_len, square_z};

        vec4_t center_homo = (vec4_t) {
            square_x - square_x_len / 2.0,
            0.0,
            square_z + square_z_len / 2.0,
            1.0
        };
        vec4_t ws_center_homo;
        PFM_Mat4x4_Mult4x1(chunk_model, &center_homo, &ws_center_homo);
        ws_center_homo.x /= ws_center_homo.w;
        ws_center_homo.z /= ws_center_homo.w;

        struct tile_desc map_td = (struct tile_desc){
            tds[i].chunk_r,
            tds[i].chunk_c,
            tds[i].tile_r / ((float)res.tile_h) * tile_res.tile_h,
            tds[i].tile_c / ((float)res.tile_w) * tile_res.tile_w
        };
        struct tile *tile = NULL;
        M_TileForDesc(map, map_td, &tile);
        assert(tile);
        bool shore = (tile->ramp_height > 1) && (tile->base_height < 0);

        if((n_tile_obstructs_building(chunk, tds[i], faction_id, enemies, true)
        || chunk->road[tds[i].tile_r][tds[i].tile_c]
        || ((allow_shore ? !shore : true) && chunk->cost_base[tds[i].tile_r][tds[i].tile_c] == COST_IMPASSABLE)
        || !G_Fog_PlayerExplored((vec2_t){ws_center_homo.x, ws_center_homo.z})
        || (kh_get(td, tileset, td_key(tds + i)) != kh_end(tileset))
        || (kh_get(td, building_tileset, td_key(tds + i)) != kh_end(building_tileset))) 
        || blocked) {
            *colors_base++ = (vec3_t){1.0f, 0.0f, 0.0f};
        }else if(blocked_on_top) {
            corners_base -= 4;
            continue;
        }else{
            *colors_base++ = (vec3_t){0.0f, 1.0f, 0.0f};
        }
        count++;
    }
    PF_FREE(tileset);
    PF_FREE(building_tileset);

    bool on_water_surface = true;
    R_PushCmd((struct rcmd){
        .func = blocked_on_top ? R_GL_DrawMapOverlayQuadsOnTop : R_GL_DrawMapOverlayQuads,
        .nargs = 6,
        .args = {
            R_PushArg(corners_buff, sizeof(corners_buff)),
            R_PushArg(colors_buff, sizeof(colors_buff)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(chunk_model, sizeof(*chunk_model)),
            R_PushArg(&on_water_surface, sizeof(bool)),
            (void*)G_GetPrevTickMap(),
        },
    });
}

void N_RenderIslandIDs(void *nav_private, const struct map *map, 
                       const struct camera *cam, mat4x4_t *chunk_model, 
                       int chunk_r, int chunk_c, enum nav_layer layer)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const struct nav_private *priv = nav_private;
    assert(chunk_r < priv->height);
    assert(chunk_c < priv->width);

    mat4x4_t view, proj;
    Camera_MakeViewMat(cam, &view); 
    Camera_MakeProjMat(cam, &proj);

    const struct nav_chunk *chunk = &priv->chunks[layer]
                                                 [IDX(chunk_r, priv->width, chunk_c)];

    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim, 
                               -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim, 
                               -chunk_z_dim, chunk_z_dim);

        vec4_t center_homo = (vec4_t) {
            square_x - square_x_len / 2.0,
            0.0,
            square_z + square_z_len / 2.0,
            1.0
        };

        char text[8];
        pf_snprintf(text, sizeof(text), "%d", chunk->islands[r][c]);
        N_RenderOverlayText(text, center_homo, chunk_model, &view, &proj);
    }}
}

void N_RenderLocalIslandIDs(void *nav_private, const struct map *map, 
                            const struct camera *cam, mat4x4_t *chunk_model, 
                            int chunk_r, int chunk_c, enum nav_layer layer)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const struct nav_private *priv = nav_private;
    assert(chunk_r < priv->height);
    assert(chunk_c < priv->width);

    mat4x4_t view, proj;
    Camera_MakeViewMat(cam, &view); 
    Camera_MakeProjMat(cam, &proj);

    const struct nav_chunk *chunk = &priv->chunks[layer]
                                                 [IDX(chunk_r, priv->width, chunk_c)];

    for(int r = 0; r < FIELD_RES_R; r++) {
    for(int c = 0; c < FIELD_RES_C; c++) {

        float square_x_len = (1.0f / FIELD_RES_C) * chunk_x_dim;
        float square_z_len = (1.0f / FIELD_RES_R) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / FIELD_RES_C) * chunk_x_dim, 
                               -chunk_x_dim, chunk_x_dim);
        float square_z = CLAMP((((float)r) / FIELD_RES_R) * chunk_z_dim, 
                               -chunk_z_dim, chunk_z_dim);

        vec4_t center_homo = (vec4_t) {
            square_x - square_x_len / 2.0,
            0.0,
            square_z + square_z_len / 2.0,
            1.0
        };

        char text[8];
        pf_snprintf(text, sizeof(text), "%d", chunk->local_islands[r][c]);
        N_RenderOverlayText(text, center_homo, chunk_model, &view, &proj);
    }}
}

void N_RenderNavigationPortals(void *nav_private, const struct map *map, 
                               mat4x4_t *chunk_model, int chunk_r, int chunk_c,
                               enum nav_layer layer)
{
    struct nav_private *priv = nav_private;
    struct nav_chunk *chunk = &priv->chunks[layer]
                                           [IDX(chunk_r, priv->width, chunk_c)];

    n_render_portals(chunk, chunk_model, map, (vec3_t){0.0f, 0.0f, 1.0f});

    vec_coord_t path;
    vec_coord_init(&path);

    for(int i = 0; i < chunk->num_portals; i++) {

        struct portal *port = &chunk->portals[i];

        for(int j = 0; j < port->num_neighbours; j++) {

            struct portal *neighb = n_portal(priv, layer, port->edges[j].neighbour);
            struct coord a = (struct coord){
                (port->endpoints[0].r + port->endpoints[1].r) / 2,
                (port->endpoints[0].c + port->endpoints[1].c) / 2,
            };
            struct coord b = (struct coord){
                (neighb->endpoints[0].r + neighb->endpoints[1].r) / 2,
                (neighb->endpoints[0].c + neighb->endpoints[1].c) / 2,
            };

            vec3_t link_color = port->edges[j].es == EDGE_STATE_ACTIVE  
                              ? (vec3_t){0.0f, 1.0f, 0.0f} 
                              : port->edges[j].es == EDGE_STATE_BLOCKED 
                              ? (vec3_t){1.0f, 0.0f, 0.0f}
                              : (assert(0), (vec3_t){0});

            float cost;
            bool has_path = AStar_GridPath(NULL, a, b, (struct coord){chunk_r, chunk_c}, 
                chunk->cost_base, chunk->nroad ? chunk->road : NULL, layer, &path, &cost);
            assert(has_path);
            n_render_grid_path(chunk, chunk_model, map, &path, link_color);
        }
    }

    vec_coord_destroy(&path);
}

void N_CutoutStaticObject(void *nav_private, vec3_t map_pos, const struct obb *obb)
{
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tds[2048];
    size_t ntiles = M_Tile_AllUnderObj(map_pos, res, obb, tds, ARR_SIZE(tds));

    /* The cutout earns the same clearance rings as any other impassable
     * terrain on the wide layers.
     */
    struct tile_desc outlines[3][2048];
    size_t noutlines[3];
    noutlines[0] = M_Tile_Contour(ntiles, tds, res, outlines[0], ARR_SIZE(outlines[0]));
    noutlines[1] = M_Tile_Contour(noutlines[0], outlines[0], res, outlines[1], ARR_SIZE(outlines[1]));
    noutlines[2] = M_Tile_Contour(noutlines[1], outlines[1], res, outlines[2], ARR_SIZE(outlines[2]));

    for(int layer = 0; layer < NAV_LAYER_MAX; layer++) {
        /* Do not cut out from air layers */
        if(layer >= NAV_LAYER_AIR_1X1 && layer <= NAV_LAYER_AIR_7X7)
            continue;
        for(int i = 0; i < ntiles; i++) {

            priv->chunks[layer][IDX(tds[i].chunk_r, priv->width, tds[i].chunk_c)]
                .cost_base[tds[i].tile_r][tds[i].tile_c] = COST_IMPASSABLE;
        }
        for(int ring = 0; ring < n_layer_rings(layer); ring++) {
            for(size_t i = 0; i < noutlines[ring]; i++) {
                struct tile_desc td = outlines[ring][i];
                priv->chunks[layer][IDX(td.chunk_r, priv->width, td.chunk_c)]
                    .cost_base[td.tile_r][td.tile_c] = COST_IMPASSABLE;
            }
        }
        priv->edge_states_dirty[layer] = true;
    }
}

void N_SetRoadCells(void *nav_private, vec3_t map_pos, vec2_t xz_min, vec2_t xz_max, bool on)
{
    ASSERT_IN_MAIN_THREAD();
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    /* Cells whose centres lie inside the rectangle */
    const float inset = 0.25f * X_COORDS_PER_TILE;
    struct tile_desc corners[2];
    if(!M_Tile_DescForPoint2D(res, map_pos, (vec2_t){xz_min.x + inset, xz_min.z + inset}, &corners[0]))
        return;
    if(!M_Tile_DescForPoint2D(res, map_pos, (vec2_t){xz_max.x - inset, xz_max.z - inset}, &corners[1]))
        return;

    int abs_r[2], abs_c[2];
    for(int i = 0; i < 2; i++) {
        abs_r[i] = corners[i].chunk_r * res.tile_h + corners[i].tile_r;
        abs_c[i] = corners[i].chunk_c * res.tile_w + corners[i].tile_c;
    }

    int delta = 0;
    for(int r = MIN(abs_r[0], abs_r[1]); r <= MAX(abs_r[0], abs_r[1]); r++) {
    for(int c = MIN(abs_c[0], abs_c[1]); c <= MAX(abs_c[0], abs_c[1]); c++) {

        struct coord chunk = (struct coord){r / res.tile_h, c / res.tile_w};
        struct coord cell = (struct coord){r % res.tile_h, c % res.tile_w};

        for(int layer = 0; layer < NAV_LAYER_MAX; layer++) {

            if(!n_ground_layer(layer))
                continue;
            struct nav_chunk *curr = n_chunk_at(priv, layer, chunk);
            if(!!curr->road[cell.r][cell.c] == on)
                continue;

            curr->road[cell.r][cell.c] = on;
            curr->nroad += on ? 1 : -1;
            if(layer == NAV_LAYER_GROUND_1X1)
                delta += on ? 1 : -1;
            n_set_add(priv->road_dirty, chunk);
        }
    }}
    LF_FADD(&s_road_cells, delta, LF_SC);
}

bool N_RoadSpan(void *nav_private, vec3_t map_pos, vec2_t xz, vec2_t across, float max_dist,
                float *out_left, float *out_right)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    const float step = X_COORDS_PER_TILE / 2.0f;
    float len = PFM_Vec2_Len(&across);
    if(len < EPSILON)
        return false;
    vec2_t dir = (vec2_t){across.x / len, across.z / len};

    for(int side = 0; side < 2; side++) {

        float sign = side ? 1.0f : -1.0f;
        float reach = 0.0f;
        for(float d = 0.0f; d <= max_dist; d += step) {

            vec2_t p = (vec2_t){xz.x + dir.x * d * sign, xz.z + dir.z * d * sign};
            struct tile_desc td;
            if(!M_Tile_DescForPoint2D(res, map_pos, p, &td))
                break;
            const struct nav_chunk *chunk = &priv->chunks[NAV_LAYER_GROUND_1X1]
                                                         [IDX(td.chunk_r, priv->width, td.chunk_c)];
            if(!chunk->road[td.tile_r][td.tile_c]) {
                if(d == 0.0f)
                    return false;
                break;
            }
            reach = d;
        }
        if(side) {
            *out_right = reach;
        }else{
            *out_left = reach;
        }
    }
    return true;
}

bool N_OnRoad(void *nav_private, vec3_t map_pos, vec2_t xz)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc td;
    if(!M_Tile_DescForPoint2D(res, map_pos, xz, &td))
        return false;
    const struct nav_chunk *chunk = &priv->chunks[NAV_LAYER_GROUND_1X1]
                                                 [IDX(td.chunk_r, priv->width, td.chunk_c)];
    return chunk->road[td.tile_r][td.tile_c];
}

float N_MinCellCost(void)
{
    return LF_LOAD(&s_road_cells, LF_SC) > 0 ? ROAD_COST_FACTOR : 1.0f;
}

void N_UpdatePortals(void *nav_private)
{
    struct nav_private *priv = nav_private;
    for(int layer = 0; layer < NAV_LAYER_MAX; layer++) {
        n_update_portals(priv, layer);
        priv->edge_states_dirty[layer] = true;
    }
    /* Portal rebuild touches the whole map; commit it all to the canonical. */
    N_PublishLive(nav_private);
}

void N_UpdateIslandsField(void *nav_private)
{
    for(int layer = 0; layer < NAV_LAYER_MAX; layer++) {
        n_update_island_field(nav_private, layer);
    }
}

void N_RenumberLocalIslands(void *nav_private)
{
    struct nav_private *priv = nav_private;
    for(int layer = 0; layer < NAV_LAYER_MAX; layer++) {
        for(size_t i = 0; i < priv->width * priv->height; i++) {
            n_update_local_islands(&priv->chunks[layer][i], false);
        }
    }
    N_PublishLive(nav_private);
}

dest_id_t N_DestIDForPos(void *nav_private, vec3_t map_pos, vec2_t xz_pos, enum nav_layer layer)
{
    struct tile_desc td;
    bool result = M_Tile_DescForPoint2D(n_res(nav_private), map_pos, xz_pos, &td);
    assert(result);

    return n_dest_id(td, layer, FACTION_ID_NONE);
}

dest_id_t N_DestIDForPosAttacking(void *nav_private, vec3_t map_pos, vec2_t xz_pos, 
                                  enum nav_layer layer, int faction_id)
{
    struct tile_desc td;
    bool result = M_Tile_DescForPoint2D(n_res(nav_private), map_pos, xz_pos, &td);
    assert(result);

    return n_dest_id(td, layer, faction_id);
}

bool N_RequestPath(void *nav_private, vec2_t xz_src, vec2_t xz_dest, 
                   vec3_t map_pos, enum nav_layer layer, dest_id_t *out_dest_id)
{
    return n_request_path(nav_private, xz_src, xz_dest, FACTION_ID_NONE, 
                          map_pos, layer, false, out_dest_id);
}

bool N_RequestPathAttacking(void *nav_private, vec2_t xz_src, vec2_t xz_dest, 
                            int faction_id, vec3_t map_pos, enum nav_layer layer, 
                            dest_id_t *out_dest_id)
{
    return n_request_path(nav_private, xz_src, xz_dest, faction_id, 
                          map_pos, layer, false, out_dest_id);
}

/* Bilinearly blend the flow directions of the four tiles bracketing 'curr_pos', so a
 * unit straddling a discontinuity in the quantised field (the cardinal-first staircase)
 * follows the averaged heading rather than snapping onto a single-tile lane. Samples on
 * impassable/unreachable tiles (FD_NONE) or in chunks whose field is not cached are
 * dropped, and the remaining weights renormalise via the final normalise.
 */
static vec2_t n_interpolated_flow_dir(struct nav_private *priv, struct target target,
                                      struct map_resolution res, vec3_t map_pos,
                                      vec2_t curr_pos, const struct flow_field *base_ff,
                                      struct tile_desc base_tile, bool peek)
{
    struct box bounds = M_Tile_Bounds(res, map_pos, base_tile);
    vec2_t centre = (vec2_t){bounds.x - bounds.width / 2.0f,
                             bounds.z + bounds.height / 2.0f};
    float dx = curr_pos.x - centre.x;
    float dz = curr_pos.z - centre.z;

    int dc = (dx < 0.0f) ? 1 : -1;
    int dr = (dz > 0.0f) ? 1 : -1;
    float wc = MIN(fabs(dx) / bounds.width,  1.0f);
    float wr = MIN(fabs(dz) / bounds.height, 1.0f);

    const int   sdc[4] = {0, dc, 0,  dc};
    const int   sdr[4] = {0, 0,  dr, dr};
    const float sw [4] = {(1.0f - wc) * (1.0f - wr), wc * (1.0f - wr),
                          (1.0f - wc) * wr,          wc * wr};

    vec2_t acc = (vec2_t){0.0f, 0.0f};
    float wsum = 0.0f;

    for(int i = 0; i < 4; i++) {

        if(sw[i] <= 0.0f)
            continue;

        struct tile_desc td = base_tile;
        if(!M_Tile_RelativeDesc(res, &td, sdc[i], sdr[i]))
            continue;

        const struct flow_field *ff = base_ff;
        if(td.chunk_r != base_tile.chunk_r || td.chunk_c != base_tile.chunk_c) {
            ff_id_t ffid;
            struct coord nchunk = (struct coord){td.chunk_r, td.chunk_c};
            if(target.kind == TARGET_KIND_ENEMY_SEEK
            || target.kind == TARGET_KIND_SURROUND) {
                /* A neighbour chunk's enemy-seek or surround field is routinely
                 * absent or stale (rebuilt only by units standing in it);
                 * blending it in deflects units along the boundary. Home chunk
                 * only. */
                continue;
            }else if(peek) {
                if(!N_FC_PeekDestFFMapping(priv->fieldcache, target.point_seek.dest_id,
                    nchunk, n_lookup_island(priv, N_DestLayer(target.point_seek.dest_id), td), &ffid))
                    continue;
                ff = N_FC_PeekFlowField(priv->fieldcache, ffid);
            }else{
                if(!N_FC_GetDestFFMapping(priv->fieldcache, target.point_seek.dest_id,
                    nchunk, n_lookup_island(priv, N_DestLayer(target.point_seek.dest_id), td), &ffid))
                    continue;
                ff = N_FC_FlowFieldAt(priv->fieldcache, ffid);
            }
            if(!ff)
                continue;
        }

        enum flow_dir dir = ff->field[td.tile_r][td.tile_c].dir_idx;
        if(dir == FD_NONE)
            continue;

        vec2_t fd = N_FlowDir(dir), scaled;
        PFM_Vec2_Scale(&fd, sw[i], &scaled);
        PFM_Vec2_Add(&acc, &scaled, &acc);
        wsum += sw[i];
    }

    /* On a watershed (opposite dirs blending to nearly nothing) the residual
     * must not be renormalised into a confident direction; the tile's own
     * sample is the honest answer, unless it is void: that is a stamp hole to
     * blend over, so zero only when the whole neighbourhood is void.
     */
    if(wsum < 1e-6f || PFM_Vec2_Len(&acc) < 0.35f * wsum) {
        enum flow_dir own = base_ff->field[base_tile.tile_r][base_tile.tile_c].dir_idx;
        if(own != FD_NONE || wsum < 1e-6f)
            return N_FlowDir(own);
    }

    PFM_Vec2_Normal(&acc, &acc);
    return acc;
}

enum nav_path_need N_PathNeed(void *nav_private, vec3_t map_pos, struct target target, vec2_t xz)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz, &tile);
    assert(result);
    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};

    enum nav_layer layer;
    ff_id_t ffid;
    bool due = false;
    switch(target.kind) {
    case TARGET_KIND_POINT_SEEK:
        layer = N_DestLayer(target.point_seek.dest_id);
        if(!N_FC_PeekDestFFMapping(priv->fieldcache, target.point_seek.dest_id, chunk,
                                   n_lookup_island(priv, layer, tile), &ffid))
            return PATH_NEED_FIELD;
        /* A due stale-served field is serviced via the budgeted loop. */
        due = N_FC_FlowFieldRebuildDue(priv->fieldcache, ffid);
        break;
    case TARGET_KIND_ENEMY_SEEK:
        layer = target.enemy_seek.layer;
        ffid = N_FlowFieldID(chunk, (struct field_target){
            .type = TARGET_ENEMIES,
            .enemies.faction_id = target.enemy_seek.faction_id,
            .enemies.range = target.enemy_seek.range,
            .enemies.map_pos = map_pos,
            .enemies.chunk = chunk
        }, layer);
        break;
    case TARGET_KIND_SURROUND:
        layer = target.surround.layer;
        ffid = N_FlowFieldID(chunk, (struct field_target){
            .type = TARGET_ENTITY,
            .ent.target = target.surround.uid,
            .ent.map_pos = map_pos,
            .ent.range = target.surround.range,
            .ent.footprint = target.surround.footprint
        }, layer);
        break;
    default:
        assert(0);
        return PATH_NEED_FIELD;
    }

    const struct flow_field *ff = N_FC_PeekFlowField(priv->fieldcache, ffid);
    if((!ff || due) && field_work_pending(ffid))
        return PATH_NEED_PENDING;
    if(!ff)
        return PATH_NEED_FIELD;
    enum nav_path_need served = due ? PATH_NEED_REFRESH : PATH_NEED_NONE;
    if(ff->field[tile.tile_r][tile.tile_c].dir_idx == FD_NONE) {
        /* No flow here: an impassable tile (ISLAND_NONE) needs no build, since the
         * desired-velocity phase steers off it read-only; a passable tile cut off
         * from the target needs the field patched once.
         */
        const struct nav_chunk *nchunk =
            &priv->chunks[layer][IDX(tile.chunk_r, priv->width, tile.chunk_c)];
        if(nchunk->local_islands[tile.tile_r][tile.tile_c] == ISLAND_NONE)
            return served;
        return ff->patched ? served : PATH_NEED_FIELD;
    }
    return served;
}

vec2_t N_DesiredVelocityForTargetCached(void *nav_private, vec3_t map_pos, struct target target, vec2_t xz)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz, &tile);
    assert(result);
    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};

    enum nav_layer layer;
    ff_id_t ffid;
    if(target.kind == TARGET_KIND_POINT_SEEK) {
        layer = N_DestLayer(target.point_seek.dest_id);
        /* The field can be legitimately absent: an unreachable destination leaves
         * n_request_path unable to build it. Treat that as zero velocity.
         */
        if(!N_FC_PeekDestFFMapping(priv->fieldcache, target.point_seek.dest_id, chunk,
                                   n_lookup_island(priv, layer, tile), &ffid))
            return (vec2_t){0.0f, 0.0f};
    }else if(target.kind == TARGET_KIND_ENEMY_SEEK) {
        layer = target.enemy_seek.layer;
        ffid = N_FlowFieldID(chunk, (struct field_target){
            .type = TARGET_ENEMIES,
            .enemies.faction_id = target.enemy_seek.faction_id,
            .enemies.range = target.enemy_seek.range,
            .enemies.map_pos = map_pos,
            .enemies.chunk = chunk
        }, layer);
    }else{
        assert(target.kind == TARGET_KIND_SURROUND);
        layer = target.surround.layer;
        ffid = N_FlowFieldID(chunk, (struct field_target){
            .type = TARGET_ENTITY,
            .ent.target = target.surround.uid,
            .ent.map_pos = map_pos,
            .ent.range = target.surround.range,
            .ent.footprint = target.surround.footprint
        }, layer);
    }

    const struct flow_field *ff = N_FC_PeekFlowField(priv->fieldcache, ffid);
    if(!ff)
        return (vec2_t){0.0f, 0.0f};

    if(ff->field[tile.tile_r][tile.tile_c].dir_idx == FD_NONE) {
        /* No flow here: an impassable tile (ISLAND_NONE) is escaped read-only
         * toward the nearest flowing tile; a passable tile was patched in the build
         * phase, so one still empty here is the destination and stops the unit.
         */
        const struct nav_chunk *nchunk =
            &priv->chunks[layer][IDX(tile.chunk_r, priv->width, tile.chunk_c)];
        if(nchunk->local_islands[tile.tile_r][tile.tile_c] == ISLAND_NONE)
            return N_FlowDir(N_FlowFieldEscapeDir((struct coord){tile.tile_r, tile.tile_c}, ff));
        return (vec2_t){0.0f, 0.0f};
    }

    return n_interpolated_flow_dir(priv, target, res, map_pos, xz, ff, tile, true);
}

int N_FlowFieldDirAt(void *nav_private, vec3_t map_pos, struct target target, vec2_t xz)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    if(!M_Tile_DescForPoint2D(res, map_pos, xz, &tile))
        return -1;
    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};

    ff_id_t ffid;
    if(target.kind == TARGET_KIND_POINT_SEEK) {
        if(!N_FC_PeekDestFFMapping(priv->fieldcache, target.point_seek.dest_id, chunk,
                n_lookup_island(priv, N_DestLayer(target.point_seek.dest_id), tile), &ffid))
            return -1;
    }else if(target.kind == TARGET_KIND_ENEMY_SEEK) {
        ffid = N_FlowFieldID(chunk, (struct field_target){
            .type = TARGET_ENEMIES,
            .enemies.faction_id = target.enemy_seek.faction_id,
            .enemies.range = target.enemy_seek.range,
            .enemies.map_pos = map_pos,
            .enemies.chunk = chunk
        }, target.enemy_seek.layer);
    }else{
        assert(target.kind == TARGET_KIND_SURROUND);
        ffid = N_FlowFieldID(chunk, (struct field_target){
            .type = TARGET_ENTITY,
            .ent.target = target.surround.uid,
            .ent.map_pos = map_pos,
            .ent.range = target.surround.range,
            .ent.footprint = target.surround.footprint
        }, target.surround.layer);
    }

    const struct flow_field *ff = N_FC_PeekFlowField(priv->fieldcache, ffid);
    if(!ff)
        return -1;
    return ff->field[tile.tile_r][tile.tile_c].dir_idx;
}

bool N_FlowFieldPathLength(void *nav_private, vec3_t map_pos, struct target target, vec2_t xz,
                           int max_steps, float *out_len, vec2_t *out_end_xz, bool *out_capped)
{
    static const struct coord dir_delta[] = {
        [FD_NW] = {-1, -1}, [FD_N]  = {-1, 0}, [FD_NE] = {-1, 1}, [FD_W]  = {0, -1},
        [FD_E]  = { 0,  1}, [FD_SW] = { 1,-1}, [FD_S]  = { 1, 0}, [FD_SE] = {1,  1}
    };
    assert(target.kind == TARGET_KIND_ENEMY_SEEK);

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz, &tile);
    assert(result);
    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};

    ff_id_t ffid = N_FlowFieldID(chunk, (struct field_target){
        .type = TARGET_ENEMIES,
        .enemies.faction_id = target.enemy_seek.faction_id,
        .enemies.range = target.enemy_seek.range,
        .enemies.map_pos = map_pos,
        .enemies.chunk = chunk
    }, target.enemy_seek.layer);

    const struct flow_field *ff = N_FC_PeekFlowField(priv->fieldcache, ffid);
    if(!ff || ff->field[tile.tile_r][tile.tile_c].dir_idx == FD_NONE)
        return false;

    /* The flow is a strict descent, so the walk ends at a seed tile, at the
     * chunk edge (the padded build points edge tiles at enemies outside) or
     * at the step cap.
     */
    vec2_t dims = N_TileDims();
    float len = 0.0f;
    *out_capped = false;

    for(int step = 0; ; step++) {
        enum flow_dir dir = ff->field[tile.tile_r][tile.tile_c].dir_idx;
        if(dir == FD_NONE)
            break;
        if(step == max_steps) {
            *out_capped = true;
            break;
        }
        struct coord delta = dir_delta[dir];
        struct tile_desc next = tile;
        if(!M_Tile_RelativeDesc(res, &next, delta.c, delta.r)
        || next.chunk_r != chunk.r || next.chunk_c != chunk.c)
            break;
        float dx = delta.c * dims.x, dz = delta.r * dims.z;
        len += sqrtf(dx * dx + dz * dz);
        tile = next;
    }

    struct box bounds = M_Tile_Bounds(res, map_pos, tile);
    *out_end_xz = (vec2_t){bounds.x - bounds.width / 2.0f, bounds.z + bounds.height / 2.0f};
    *out_len = len;
    return true;
}

void N_ServicePathRequest(void *nav_private, vec3_t map_pos, struct target target, vec2_t xz)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz, &tile);
    assert(result);
    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};

    enum nav_layer layer;
    int faction_id;
    ff_id_t ffid;

    if(target.kind == TARGET_KIND_POINT_SEEK) {

        dest_id_t id = target.point_seek.dest_id;
        layer = N_DestLayer(id);
        faction_id = N_DestFactionID(id);

        /* A destination walled in since the order resolves to the nearest ground
         * the unit can reach, whose fields are kept under that ground's id */
        if(!N_FC_GetDestFFMapping(priv->fieldcache, id, chunk, n_lookup_island(priv, layer, tile), &ffid)) {
            dest_id_t ret;
            if(!n_request_path(nav_private, xz, target.point_seek.dest_xz, faction_id, map_pos, layer,
                               N_DestUsesRoads(id), &ret))
                return;
            if(!N_FC_GetDestFFMapping(priv->fieldcache, ret, chunk, n_lookup_island(priv, layer, tile), &ffid))
                return;
        }
        const struct flow_field *cur = N_FC_FlowFieldAt(priv->fieldcache, ffid);
        if(!cur || cur->field[tile.tile_r][tile.tile_c].dir_idx == FD_NONE
        || N_FC_FlowFieldRebuildDue(priv->fieldcache, ffid)) {
            dest_id_t ret;
            if(!n_request_path(nav_private, xz, target.point_seek.dest_xz, faction_id, map_pos, layer,
                               N_DestUsesRoads(id), &ret))
                return;
            if(!N_FC_GetDestFFMapping(priv->fieldcache, ret, chunk, n_lookup_island(priv, layer, tile), &ffid))
                return;
        }
    }else{

        struct field_target ft;
        if(target.kind == TARGET_KIND_ENEMY_SEEK) {
            layer = target.enemy_seek.layer;
            faction_id = target.enemy_seek.faction_id;
            ft = (struct field_target){
                .type = TARGET_ENEMIES,
                .enemies.faction_id = faction_id,
                .enemies.map_pos = map_pos,
                .enemies.chunk = chunk,
                .enemies.range = target.enemy_seek.range
            };
        }else{
            assert(target.kind == TARGET_KIND_SURROUND);
            layer = target.surround.layer;
            faction_id = target.surround.faction_id;
            ft = (struct field_target){
                .type = TARGET_ENTITY,
                .ent.target = target.surround.uid,
                .ent.map_pos = map_pos,
                .ent.range = target.surround.range,
                .ent.footprint = target.surround.footprint
            };
        }
        ffid = N_FlowFieldID(chunk, ft, layer);
        if(!N_FC_ContainsFlowField(priv->fieldcache, ffid)) {
            struct flow_field built;
            N_FlowFieldInit(chunk, &built);
            N_FlowFieldUpdate(chunk, priv, faction_id, layer, ft, NULL, priv->unit_query_ctx, &built);
            field_patch_blocked(priv, layer, &built);
            N_FC_PutFlowField(priv->fieldcache, ffid, &built);
            s_tick_diag.svc_sync++;
        }
    }

    /* The unit is on a passable tile with no flow. When the field carries flow
     * elsewhere, fill the blocked tiles toward the nearest flowing one in a single
     * cheap pass that the rest read for free. When the field is wholly empty (the
     * target was sealed off by a crowd of blockers, so its seed could not
     * propagate), the patch has nothing to work from; rebuild toward the nearest
     * tiles of the unit's own island instead. Impassable tiles (ISLAND_NONE) are
     * steered off read-only in the desired-velocity phase, not handled here.
     */
    const struct flow_field *ff = N_FC_FlowFieldAt(priv->fieldcache, ffid);
    if(!ff || ff->patched || ff->field[tile.tile_r][tile.tile_c].dir_idx != FD_NONE)
        return;

    const struct nav_chunk *nchunk =
        &priv->chunks[layer][IDX(tile.chunk_r, priv->width, tile.chunk_c)];
    if(nchunk->local_islands[tile.tile_r][tile.tile_c] == ISLAND_NONE)
        return;

    bool has_flow = false;
    for(int r = 0; r < FIELD_RES_R && !has_flow; r++) {
        for(int c = 0; c < FIELD_RES_C; c++) {
            if(ff->field[r][c].dir_idx != FD_NONE) {
                has_flow = true;
                break;
            }
        }
    }

    struct flow_field rebuilt = *ff;
    if(has_flow) {
        field_patch_blocked(priv, layer, &rebuilt);
    }else{
        uint16_t local_iid = nchunk->local_islands[tile.tile_r][tile.tile_c];
        N_FlowFieldUpdateIslandToNearest(local_iid, priv, layer, faction_id,
            priv->unit_query_ctx, &rebuilt);
        /* Completing the island rebuild with the patch pass gives the other
         * islands' units flow as well and marks the field patched, so one
         * service resolves the sealed chunk instead of one per island. */
        field_patch_blocked(priv, layer, &rebuilt);
    }
    N_FC_PutFlowField(priv->fieldcache, ffid, &rebuilt);
    s_tick_diag.svc_patch++;
}

bool N_DesiredGroupArrivalVelocity(vec2_t curr_pos, void *nav_private, enum nav_layer layer,
                                   vec3_t map_pos, vec2_t centre_pos, uint16_t radius,
                                   vec2_t *out_vel, bool *out_at_slot)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    *out_vel = (vec2_t){0.0f, 0.0f};
    *out_at_slot = false;

    struct tile_desc tile, centre_tile;
    if(!M_Tile_DescForPoint2D(res, map_pos, curr_pos, &tile))
        return false;
    if(!M_Tile_DescForPoint2D(res, map_pos, centre_pos, &centre_tile))
        return false;

    struct field_target target = (struct field_target){
        .type = TARGET_ZONE,
        .zone.centre = centre_tile,
        .zone.radius = radius
    };
    ff_id_t ffid = N_FlowFieldID((struct coord){tile.chunk_r, tile.chunk_c}, target, layer);

    const struct flow_field *ff = N_FC_PeekFlowField(priv->fieldcache, ffid);
    if(!ff)
        return false;

    enum flow_dir dir = ff->field[tile.tile_r][tile.tile_c].dir_idx;
    *out_vel = N_FlowDir(dir);

    /* A sink (no outgoing direction) within the disc is an open arrival slot. */
    if(dir == FD_NONE) {
        int dr, dc;
        M_Tile_Distance(res, &centre_tile, &tile, &dr, &dc);
        *out_at_slot = (dr * dr + dc * dc) <= ((int)radius * (int)radius);
    }
    return true;
}

/* Floods carried before the current tick: the movement gamestate ring
 * refills their copies next. The tick's own join already waited for them,
 * so this finds nothing in steady state. */
void N_JoinStaleCarriedAsyncFields(void)
{
    for(size_t idx = 0; idx < s_field_work.high; idx++) {
        if(!s_field_work.occupied[idx] || !s_field_work.carried[idx])
            continue;
        if(s_field_work.carried_tick[idx] == s_field_tick)
            continue;
        Sched_AwaitAll(&s_field_work.tids[idx], &s_field_work.futures[idx], 1);
    }
}

/* Before the tables the carried floods read are reused: wait for them,
 * leaving their results in their slots for the next tick's join. */
void N_JoinCarriedAsyncFields(void)
{
    for(size_t idx = 0; idx < s_field_work.high; idx++) {
        if(!s_field_work.occupied[idx] || !s_field_work.carried[idx])
            continue;
        Sched_AwaitAll(&s_field_work.tids[idx], &s_field_work.futures[idx], 1);
    }
}

void N_RequestAsyncEnemySeekField(vec2_t curr_pos, void *nav_private, enum nav_layer layer,
                                  vec3_t map_pos, int faction_id, float range)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    n_update_dirty_local_islands(nav_private, layer);

    struct tile_desc curr_tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, curr_pos, &curr_tile);
    assert(result);

    struct coord chunk = (struct coord){curr_tile.chunk_r, curr_tile.chunk_c};

    struct field_target target = (struct field_target){
        .type = TARGET_ENEMIES,
        .enemies.faction_id = faction_id,
        .enemies.map_pos = map_pos,
        .enemies.chunk = chunk,
        .enemies.range = range
    };

    ff_id_t ffid = N_FlowFieldID(chunk, target, layer);
    if(N_FC_ContainsFlowField(priv->fieldcache, ffid)
    && !N_FC_FlowFieldRebuildDue(priv->fieldcache, ffid))
       return;

    /* We'll compute the missing field on-demand later */
    if(s_field_work.nwork == MAX_FIELD_TASKS)
        return;

    if(field_work_pending(ffid))
        return;

    field_submit_work((struct field_work_in){
        .priv = priv,
        .chunk = chunk,
        .target = target,
        .faction_id = faction_id,
        .layer = layer,
        .id = ffid
    });
}

void N_RequestAsyncSurroundField(vec2_t curr_pos, void *nav_private, enum nav_layer layer,
                                 vec3_t map_pos, uint32_t ent, int faction_id, float range,
                                 bool footprint)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    n_update_dirty_local_islands(nav_private, layer);

    struct tile_desc curr_tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, curr_pos, &curr_tile);
    assert(result);

    struct coord chunk = (struct coord){curr_tile.chunk_r, curr_tile.chunk_c};

    struct field_target target = (struct field_target){
        .type = TARGET_ENTITY,
        .ent.target = ent,
        .ent.map_pos = map_pos,
        .ent.range = range,
        .ent.footprint = footprint,
    };

    ff_id_t ffid = N_FlowFieldID(chunk, target, layer);
    if(N_FC_ContainsFlowField(priv->fieldcache, ffid))
       return;

    /* We'll compute the missing field on-demand later */
    if(s_field_work.nwork == MAX_FIELD_TASKS)
        return;

    if(field_work_pending(ffid))
        return;

    field_submit_work((struct field_work_in){
        .priv = priv,
        .chunk = chunk,
        .target = target,
        .faction_id = faction_id,
        .layer = layer,
        .id = ffid
    });
}

void N_RequestAsyncGroupArrivalField(vec2_t curr_pos, void *nav_private, enum nav_layer layer,
                                     vec3_t map_pos, vec2_t centre_pos, uint16_t radius)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc curr_tile, centre_tile;
    if(!M_Tile_DescForPoint2D(res, map_pos, curr_pos, &curr_tile))
        return;
    if(!M_Tile_DescForPoint2D(res, map_pos, centre_pos, &centre_tile))
        return;

    /* The footprint may span several chunks, each with a field of its own that is
     * keyed, cached and invalidated independently. The constant-area flood can spill
     * past the nominal radius when a wall boxes it in (up to roughly 2x into a corner),
     * so the reach is widened to cover the spilled tiles. */
    int reach = 2 * radius;
    int centre_gr = centre_tile.chunk_r * (int)res.tile_h + centre_tile.tile_r;
    int centre_gc = centre_tile.chunk_c * (int)res.tile_w + centre_tile.tile_c;
    int min_cr = CLAMP((centre_gr - reach) / (int)res.tile_h, 0, (int)res.chunk_h - 1);
    int max_cr = CLAMP((centre_gr + reach) / (int)res.tile_h, 0, (int)res.chunk_h - 1);
    int min_cc = CLAMP((centre_gc - reach) / (int)res.tile_w, 0, (int)res.chunk_w - 1);
    int max_cc = CLAMP((centre_gc + reach) / (int)res.tile_w, 0, (int)res.chunk_w - 1);

    if(curr_tile.chunk_r < min_cr || curr_tile.chunk_r > max_cr
    || curr_tile.chunk_c < min_cc || curr_tile.chunk_c > max_cc)
        return;

    n_update_dirty_local_islands(nav_private, layer);

    struct coord chunk = (struct coord){curr_tile.chunk_r, curr_tile.chunk_c};
    struct field_target target = (struct field_target){
        .type = TARGET_ZONE,
        .zone.centre = centre_tile,
        .zone.radius = radius
    };

    ff_id_t ffid = N_FlowFieldID(chunk, target, layer);
    if(N_FC_ContainsFlowField(priv->fieldcache, ffid))
        return;

    /* We'll compute the missing field on-demand later */
    if(s_field_work.nwork == MAX_FIELD_TASKS)
        return;

    if(field_work_pending(ffid))
        return;

    field_submit_work((struct field_work_in){
        .priv = priv,
        .chunk = chunk,
        .target = target,
        .faction_id = 0,
        .layer = layer,
        .id = ffid
    });
}

void N_AwaitAsyncFields(void)
{
    for(size_t i = 0; i < s_field_work.high; i++) {
        if(!s_field_work.occupied[i])
            continue;
        /* A carried slot's snapshot may be gone by now; the cache is shared. */
        struct field_work_in *in = &vec_AT(&s_field_work.in, i);
        struct field_work_out *out = &vec_AT(&s_field_work.out, i);

        /* Every field is waited for at the join: one left running past it
         * would be taken up when a later join found it done.
         */
        if(!Sched_FutureIsReady(&s_field_work.futures[i])) {
            Sched_AwaitAll(&s_field_work.tids[i], &s_field_work.futures[i], 1);
        }
        N_FC_PutFlowField(N_FC_GetSingleton(), in->id, &out->field);

        switch(in->target.type) {
        case TARGET_ENEMIES: s_tick_diag.enemy_built++;    break;
        case TARGET_ENTITY:  s_tick_diag.surround_built++; break;
        case TARGET_ZONE:    s_tick_diag.zone_built++;     break;
        case TARGET_PORTAL:
        case TARGET_TILE:    s_tick_diag.pseek_built++;    break;
        default:;
        }
        field_release_slot(i);
    }
    if(s_field_dispatch_pc) {
        s_tick_diag.field_wall_us += (SDL_GetPerformanceCounter() - s_field_dispatch_pc)
                                   * 1000000 / SDL_GetPerformanceFrequency();
    }
}

void N_DispatchLOSChains(void)
{
    s_chain_dispatch_pc = SDL_GetPerformanceCounter();
    for(size_t i = 0; i < s_los_work.nchains; i++) {
        los_submit_chain(i);
    }
}

void N_FinishLOSChains(void)
{
    if(s_los_work.nchains == 0)
        return;
    Sched_AwaitAll(s_los_work.tids, s_los_work.futures, s_los_work.nchains);
    s_tick_diag.chain_wall_us += (SDL_GetPerformanceCounter() - s_chain_dispatch_pc)
                               * 1000000 / SDL_GetPerformanceFrequency();
    los_publish_chains();
}

void N_InvalidateZoneFieldsAt(void *nav_private, vec3_t map_pos, vec2_t xz_pos,
                              enum nav_layer layer)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc td;
    if(!M_Tile_DescForPoint2D(res, map_pos, xz_pos, &td))
        return;

    /* A zone field is built over a padded region reaching into the neighbouring
     * chunks, so a blocker change here can stale the arrival fields of the whole
     * 3x3 block of chunks around it. */
    for(int dr = -1; dr <= 1; dr++) {
    for(int dc = -1; dc <= 1; dc++) {

        int cr = td.chunk_r + dr;
        int cc = td.chunk_c + dc;
        if(cr < 0 || cr >= (int)res.chunk_h || cc < 0 || cc >= (int)res.chunk_w)
            continue;
        N_FC_InvalidateZoneFieldsAtChunk(priv->fieldcache, (struct coord){cr, cc}, layer);
    }}
}

bool N_HasEntityLOS(vec2_t curr_pos, uint32_t ent, void *nav_private, 
                    enum nav_layer layer, vec3_t map_pos)
{
    vec2_t ent_pos = G_Pos_GetXZ(ent);
    bool result = false;

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct line_seg_2d line = (struct line_seg_2d){
        ent_pos.x, ent_pos.z,
        curr_pos.x, curr_pos.z
    };

    const size_t count = ceil(sqrt(pow(FIELD_RES_R, 2) + pow(FIELD_RES_C, 2)));
    STALLOC(struct tile_desc, tds, count);
    size_t ntds = M_Tile_LineSupercoverTilesSorted(res, map_pos, line, tds, count);

    for(int i = 0; i < ntds; i++) {
        if(n_tile_blocked(priv, layer, tds[i]))
            goto out;
    }
    result = true;

out:
    STFREE(tds);
    return result;
}

bool N_HasDestLOS(dest_id_t id, vec2_t curr_pos, void *nav_private, vec3_t map_pos, vec2_t xz_dest)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, curr_pos, &tile);
    assert(result);

    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};

    /* Build the dest's LOS (and flow) field for the chunk the unit is on, on-demand, as a
     * point move does when entering a new chunk. An in-region arrival unit beelines to its
     * slot rather than point-seeking, so it never triggers this build itself; without it the
     * chunk's LOS stays unbuilt and the arrival deceleration breaks at the chunk seam. */
    if(!N_FC_ContainsLOSField(priv->fieldcache, id, chunk)) {
        dest_id_t ret;
        if(!n_request_path(priv, curr_pos, xz_dest, N_DestFactionID(id), map_pos,
                           N_DestLayer(id), N_DestUsesRoads(id), &ret)
        || !N_FC_ContainsLOSField(priv->fieldcache, id, chunk))
            return false;
    }

    const struct LOS_field *lf = N_FC_LOSFieldAt(priv->fieldcache, id, chunk);
    assert(lf);
    return lf->field[tile.tile_r][tile.tile_c].visible;
}

bool N_DestLOSRebuildDue(dest_id_t id, vec2_t curr_pos, void *nav_private, vec3_t map_pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, curr_pos, &tile);
    assert(result);
    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};

    return N_FC_DestLOSRebuildDue(priv->fieldcache, id, chunk);
}

bool N_HasDestLOSCached(dest_id_t id, vec2_t curr_pos, void *nav_private, vec3_t map_pos,
                        bool *out_present)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, curr_pos, &tile);
    assert(result);
    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};

    const struct LOS_field *lf = N_FC_PeekLOSField(priv->fieldcache, id, chunk);
    if(!lf) {
        *out_present = false;
        return false;
    }
    *out_present = true;
    return lf->field[tile.tile_r][tile.tile_c].visible;
}

bool N_DestLOSPending(dest_id_t id, vec2_t curr_pos, void *nav_private, vec3_t map_pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, curr_pos, &tile);
    assert(result);

    return los_work_pending(id, (struct coord){tile.chunk_r, tile.chunk_c});
}

enum los_ensure_result N_EnsureDestLOS(dest_id_t id, vec2_t curr_pos, void *nav_private,
                                       vec3_t map_pos, vec2_t xz_dest, bool *out_vis)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, curr_pos, &tile);
    assert(result);
    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};

    if(!N_FC_DestLOSRebuildDue(priv->fieldcache, id, chunk)
    && N_FC_ContainsLOSField(priv->fieldcache, id, chunk)) {
        const struct LOS_field *lf = N_FC_LOSFieldAt(priv->fieldcache, id, chunk);
        *out_vis = lf->field[tile.tile_r][tile.tile_c].visible;
        return LOS_ENSURE_ANSWER;
    }
    if(los_work_pending(id, chunk))
        return LOS_ENSURE_DEFERRED;

    dest_id_t ret;
    if(!n_request_path(priv, curr_pos, xz_dest, N_DestFactionID(id), map_pos,
                       N_DestLayer(id), N_DestUsesRoads(id), &ret))
        return LOS_ENSURE_FAIL;

    /* A field made again is not to be answered for by the one it replaces */
    if(los_work_pending(id, chunk))
        return LOS_ENSURE_DEFERRED;
    /* A capacity flush inside the request may have published the field already */
    if(N_FC_ContainsLOSField(priv->fieldcache, id, chunk)) {
        const struct LOS_field *lf = N_FC_LOSFieldAt(priv->fieldcache, id, chunk);
        *out_vis = lf->field[tile.tile_r][tile.tile_c].visible;
        return LOS_ENSURE_ANSWER;
    }
    return LOS_ENSURE_FAIL;
}

bool N_PositionPathable(vec2_t xz_pos, enum nav_layer layer, void *nav_private, vec3_t map_pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz_pos, &tile);
    assert(result);

    const struct nav_chunk *chunk = &priv->chunks[layer]
                                                 [IDX(tile.chunk_r, priv->width, tile.chunk_c)];
    return chunk->cost_base[tile.tile_r][tile.tile_c] != COST_IMPASSABLE;
}

int N_BlockedTilesAround(void *nav_private, vec3_t map_pos, int layer, vec2_t xz,
                         float reach, vec2_t *out_centres, int max, int *out_nterrain)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc base;
    if(!M_Tile_DescForPoint2D(res, map_pos, xz, &base))
        return 0;

    vec2_t dims = N_TileDims();
    int span = (int)ceilf(reach / dims.x);
    int ret = 0;
    if(out_nterrain)
        *out_nterrain = 0;

    for(int dr = -span; dr <= span; dr++) {
    for(int dc = -span; dc <= span; dc++) {

        if(ret == max)
            return ret;

        struct tile_desc td = base;
        if(!M_Tile_RelativeDesc(res, &td, dc, dr))
            continue;

        const struct nav_chunk *chunk =
            &priv->chunks[layer][IDX(td.chunk_r, priv->width, td.chunk_c)];
        if(chunk->cost_base[td.tile_r][td.tile_c] != COST_IMPASSABLE
        && chunk->blockers[td.tile_r][td.tile_c] == 0)
            continue;

        struct box bounds = M_Tile_Bounds(res, map_pos, td);
        vec2_t centre = (vec2_t){bounds.x - bounds.width / 2.0f,
                                 bounds.z + bounds.height / 2.0f};
        vec2_t diff;
        PFM_Vec2_Sub(&centre, &xz, &diff);
        if(PFM_Vec2_Len(&diff) > reach)
            continue;

        if(out_nterrain && chunk->cost_base[td.tile_r][td.tile_c] == COST_IMPASSABLE)
            (*out_nterrain)++;
        out_centres[ret++] = centre;
    }}
    return ret;
}

void N_TilePatch(void *nav_private, int layer, int row0, int col0, int dim,
                 uint32_t *out_words)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    int nrows = res.chunk_h * res.tile_h;
    int ncols = res.chunk_w * res.tile_w;
    memset(out_words, 0, ((dim * dim * 2 + 31) / 32) * sizeof(uint32_t));

    for(int r = 0; r < dim; r++) {
    for(int c = 0; c < dim; c++) {

        int row = row0 + r;
        int col = col0 + c;
        if(row < 0 || col < 0 || row >= nrows || col >= ncols)
            continue;

        const struct nav_chunk *chunk = &priv->chunks[layer]
            [IDX(row / res.tile_h, priv->width, col / res.tile_w)];
        int tr = row % res.tile_h, tc = col % res.tile_w;
        unsigned bit = (unsigned)(r * dim + c) * 2;
        if(chunk->cost_base[tr][tc] != COST_IMPASSABLE)
            out_words[bit / 32] |= 1u << (bit % 32);
        if(chunk->blockers[tr][tc] > 0)
            out_words[bit / 32] |= 2u << (bit % 32);
    }}
}

uint32_t N_CellFreedGeneration(void *nav_private, vec3_t map_pos, enum nav_layer layer,
                               vec2_t xz_pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    if(!M_Tile_DescForPoint2D(res, map_pos, xz_pos, &tile))
        return 0;

    const struct nav_chunk *chunk =
        &priv->chunks[layer][IDX(tile.chunk_r, priv->width, tile.chunk_c)];
    return chunk->freed_gen[tile.tile_r / FREED_CELL_TILES][tile.tile_c / FREED_CELL_TILES];
}

bool N_PositionBlocked(vec2_t xz_pos, enum nav_layer layer, void *nav_private, vec3_t map_pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz_pos, &tile);
    assert(result);

    const struct nav_chunk *chunk = 
        &priv->chunks[layer][IDX(tile.chunk_r, priv->width, tile.chunk_c)];
    return chunk->blockers[tile.tile_r][tile.tile_c] > 0;
}

/* Diagnostic: the local island id of the tile under a point, or -1 for none */
int N_PositionLocalIsland(vec2_t xz_pos, enum nav_layer layer, void *nav_private, vec3_t map_pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz_pos, &tile);
    assert(result);

    const struct nav_chunk *chunk =
        &priv->chunks[layer][IDX(tile.chunk_r, priv->width, tile.chunk_c)];
    uint16_t iid = chunk->local_islands[tile.tile_r][tile.tile_c];
    return (iid == ISLAND_NONE) ? -1 : (int)iid;
}

void N_PositionTileReport(vec2_t xz_pos, enum nav_layer layer, void *nav_private, vec3_t map_pos,
                          struct nav_tile_report *out)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz_pos, &tile);
    assert(result);

    const struct nav_chunk *chunk =
        &priv->chunks[layer][IDX(tile.chunk_r, priv->width, tile.chunk_c)];
    int r = tile.tile_r, c = tile.tile_c;
    uint16_t liid = chunk->local_islands[r][c];
    uint16_t giid = chunk->islands[r][c];
    *out = (struct nav_tile_report){
        .pathable = (chunk->cost_base[r][c] != COST_IMPASSABLE),
        .blockers = chunk->blockers[r][c],
        .static_blockers = chunk->static_blockers[r][c],
        .slit = N_TileInSlit(chunk, r, c),
        .local_island = (liid == ISLAND_NONE) ? -1 : (int)liid,
        .global_island = (giid == ISLAND_NONE) ? -1 : (int)giid,
    };
}

/* Diagnostic: whether the tile under a point lies in one of its chunk's portals */
bool N_PositionIsPortal(vec2_t xz_pos, enum nav_layer layer, void *nav_private, vec3_t map_pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz_pos, &tile);
    assert(result);

    const struct nav_chunk *chunk =
        &priv->chunks[layer][IDX(tile.chunk_r, priv->width, tile.chunk_c)];
    for(int i = 0; i < chunk->num_portals; i++) {
        const struct portal *port = &chunk->portals[i];
        if(tile.tile_r >= port->endpoints[0].r && tile.tile_r <= port->endpoints[1].r
        && tile.tile_c >= port->endpoints[0].c && tile.tile_c <= port->endpoints[1].c)
            return true;
    }
    return false;
}

vec2_t N_ClosestReachableDest(void *nav_private, enum nav_layer layer, vec3_t map_pos, vec2_t xz_src, vec2_t xz_dst)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    bool result;
    (void)result;

    /* Convert source and destination positions to tile coordinates */
    struct tile_desc src_desc, dst_desc;
    result = M_Tile_DescForPoint2D(res, map_pos, xz_src, &src_desc);
    assert(result);
    result = M_Tile_DescForPoint2D(res, map_pos, xz_dst, &dst_desc);
    assert(result);

    const struct nav_chunk *src_chunk = 
        &priv->chunks[layer][src_desc.chunk_r * priv->width + src_desc.chunk_c];
    const struct nav_chunk *dst_chunk = 
        &priv->chunks[layer][dst_desc.chunk_r * priv->width + dst_desc.chunk_c];

    uint16_t src_iid = src_chunk->islands[src_desc.tile_r][src_desc.tile_c];
    uint16_t dst_iid = dst_chunk->islands[dst_desc.tile_r][dst_desc.tile_c];

    if(src_iid == dst_iid)
        return xz_dst;

    /* From open ground the search below is held in by the walls, and would
     * flood all of the ground there is before it finds nothing */
    const uint16_t *groups = priv->island_groups[layer];
    if(groups && src_iid != ISLAND_NONE && dst_iid != ISLAND_NONE
    && !n_tile_walled(dst_chunk, dst_desc.tile_r, dst_desc.tile_c)
    && groups[src_iid] != groups[dst_iid])
        return xz_src;

    /* Get the worldspace coordinates of the tile's center */
    vec2_t tile_dims = N_TileDims(); 
    struct tile_desc closest_td;
    int ntd = n_closest_island_tiles(priv, layer, dst_desc, src_iid, true, NULL, &closest_td, 1);
    if(!ntd)
        return xz_src;
     
    vec2_t ret = {
        map_pos.x - (closest_td.chunk_c * FIELD_RES_C + closest_td.tile_c + 0.5f) * tile_dims.x,
        map_pos.z + (closest_td.chunk_r * FIELD_RES_R + closest_td.tile_r + 0.5f) * tile_dims.z,
    };
    return ret;
}

bool N_ClosestPathable(void *nav_private, enum nav_layer layer, 
                       vec3_t map_pos, vec2_t xz_src, vec2_t *out)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    bool result;
    (void)result;

    /* Convert source position to tile coordinates */
    struct tile_desc src_desc;
    result = M_Tile_DescForPoint2D(res, map_pos, xz_src, &src_desc);
    assert(result);

    if(!n_tile_blocked(priv, layer, src_desc)) {
        *out = xz_src;
        return true;
    }

    bool ret = false;
    queue_td_t frontier;
    queue_td_init(&frontier, 1024);
    queue_td_push(&frontier, &src_desc);

    khash_t(td) *visited = kh_init(td);

    while(queue_size(frontier) > 0) {

        struct tile_desc curr;
        queue_td_pop(&frontier, &curr);

        if(!n_tile_blocked(priv, layer, curr)) {
            struct box bounds = M_Tile_Bounds(res, map_pos, curr);
            *out = (vec2_t) { bounds.x, bounds.z };
            ret = true;
            goto done;
        }

        struct coord deltas[] = {
            { 0, -1},
            { 0, +1},
            {-1,  0},
            {+1,  0},
        };

        for(int i = 0; i < ARR_SIZE(deltas); i++) {
        
            struct tile_desc neighb = curr;
            if(!M_Tile_RelativeDesc(res, &neighb, deltas[i].c, deltas[i].r))
                continue;

            if(kh_get(td, visited, td_key(&neighb)) != kh_end(visited))
                continue;

            kh_put(td, visited, td_key(&neighb), &(int){0});
            queue_td_push(&frontier, &neighb);
        }
    }

done:
    kh_destroy(td, visited);
    queue_td_destroy(&frontier);
    return ret;
}

/* The nearest tile to 'center' that is neither blocked nor reserved, by
 * Chebyshev ring, within the search reach.
 */
static bool n_nearest_open_tile(struct nav_private *priv, enum nav_layer layer,
                                struct map_resolution res, struct tile_desc center,
                                struct tile_desc *out)
{
    for(int ring = 1; ring <= OPEN_TILE_SEARCH_RINGS; ring++) {
        for(int dr = -ring; dr <= ring; dr++) {
        for(int dc = -ring; dc <= ring; dc++) {
            if(MAX(abs(dr), abs(dc)) != ring)
                continue;
            struct tile_desc curr = center;
            if(!M_Tile_RelativeDesc(res, &curr, dc, dr))
                continue;
            if(n_tile_blocked(priv, layer, curr) || n_tile_reserved(priv, layer, curr))
                continue;
            *out = curr;
            return true;
        }}
    }
    return false;
}

int N_ClosestConnectedPathableTiles(void *nav_private, enum nav_layer layer,
                            vec3_t map_pos, vec2_t xz_center, vec2_t *out, int maxout,
                            float max_radius)
{
    if(maxout <= 0)
        return 0;

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc center;
    if(!M_Tile_DescForPoint2D(res, map_pos, xz_center, &center))
        return 0;

    /* A goal under a body or another group's ground seeds the flood from the
     * nearest open tile, so that the footprint forms beside it instead of not
     * at all.
     */
    if(n_tile_blocked(priv, layer, center) || n_tile_reserved(priv, layer, center)) {
        if(!n_nearest_open_tile(priv, layer, res, center, &center))
            return 0;
    }

    vec2_t tile_dims = N_TileDims();

    /* Best-first flood from the goal that only expands through reachable (non-
     * blocked) tiles, popping the nearest by Euclidean distance. This yields a
     * single connected, round disk that bends to fit the reachable side of an
     * obstacle - the allocation is never severed by a blocker, and the goal tile
     * itself is included.
     */
    pq_td_t frontier;
    pq_td_init(&frontier);
    khash_t(td) *visited = kh_init(td);

    int status;
    kh_put(td, visited, td_key(&center), &status);
    pq_td_push(&frontier, 0.0f, center);

    const struct coord deltas[] = {
        { 0, -1}, { 0, +1}, {-1, 0}, {+1, 0},
        {-1, -1}, {-1, +1}, {+1, -1}, {+1, +1},
    };

    int n = 0;
    while(pq_size(&frontier) > 0 && n < maxout) {

        struct tile_desc curr;
        pq_td_pop(&frontier, &curr);

        /* Best-first pops nearest-first, so once the closest remaining tile is past the
         * cap every later one is too: stop. This keeps the footprint a compact blob
         * adjoining the goal rather than spilling a thin arm around a wall (which stranded
         * surplus units without a reachable slot); when boxed in it yields less than the
         * full area budget instead of wrapping the obstacle. */
        if(max_radius > 0.0f) {
            float cx = map_pos.x - (curr.chunk_c * FIELD_RES_C + curr.tile_c + 0.5f) * tile_dims.x;
            float cz = map_pos.z + (curr.chunk_r * FIELD_RES_R + curr.tile_r + 0.5f) * tile_dims.z;
            float dx = cx - xz_center.x, dz = cz - xz_center.z;
            if(dx * dx + dz * dz > max_radius * max_radius)
                break;
        }

        if(!n_tile_blocked(priv, layer, curr) && !n_tile_reserved(priv, layer, curr)) {
            out[n++] = (vec2_t){
                map_pos.x - (curr.chunk_c * FIELD_RES_C + curr.tile_c + 0.5f) * tile_dims.x,
                map_pos.z + (curr.chunk_r * FIELD_RES_R + curr.tile_r + 0.5f) * tile_dims.z,
            };
        }

        for(int i = 0; i < ARR_SIZE(deltas); i++) {

            struct tile_desc nb = curr;
            if(!M_Tile_RelativeDesc(res, &nb, deltas[i].c, deltas[i].r))
                continue;
            if(kh_get(td, visited, td_key(&nb)) != kh_end(visited))
                continue;
            kh_put(td, visited, td_key(&nb), &status);
            if(n_tile_blocked(priv, layer, nb) || n_tile_reserved(priv, layer, nb))
                continue;

            vec2_t p = (vec2_t){
                map_pos.x - (nb.chunk_c * FIELD_RES_C + nb.tile_c + 0.5f) * tile_dims.x,
                map_pos.z + (nb.chunk_r * FIELD_RES_R + nb.tile_r + 0.5f) * tile_dims.z,
            };
            float dx = p.x - xz_center.x;
            float dz = p.z - xz_center.z;
            pq_td_push(&frontier, dx * dx + dz * dz, nb);
        }
    }

    kh_destroy(td, visited);
    pq_td_destroy(&frontier);
    return n;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t ka = *(const uint64_t*)a, kb = *(const uint64_t*)b;
    return (ka > kb) - (ka < kb);
}

static bool region_keys_contain(const uint64_t *keys, size_t num, uint64_t k)
{
    size_t lo = 0, hi = num;
    while(lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if(keys[mid] == k)
            return true;
        if(keys[mid] < k)
            lo = mid + 1;
        else
            hi = mid;
    }
    return false;
}

/* Convert each world position to its tile key, writing a sorted set for membership
 * queries by N_SegmentWithinRegion. Positions off the map are dropped. Returns the
 * number of keys written. */
size_t N_TileKeysForPositions(void *nav_private, vec3_t map_pos, const vec2_t *positions,
                              size_t n, uint64_t *out)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    size_t cnt = 0;
    for(size_t i = 0; i < n; i++) {
        struct tile_desc td;
        if(!M_Tile_DescForPoint2D(res, map_pos, positions[i], &td))
            continue;
        out[cnt++] = td_key(&td);
    }
    qsort(out, cnt, sizeof(uint64_t), cmp_u64);
    return cnt;
}

/* True if every tile the segment from 'a' to 'b' crosses is in the sorted key set
 * 'keys'. The set is the static-open footprint snapshot, so settling units (inside it)
 * never make this fail, while a wall (outside it) does: used to decide whether a unit
 * can head straight to its slot or must route around. */
bool N_SegmentWithinRegion(void *nav_private, vec3_t map_pos, vec2_t a, vec2_t b,
                           const uint64_t *keys, size_t num)
{
    if(num == 0)
        return false;

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tda, tdb;
    if(!M_Tile_DescForPoint2D(res, map_pos, a, &tda))
        return false;
    if(!M_Tile_DescForPoint2D(res, map_pos, b, &tdb))
        return false;

    int dr, dc;
    M_Tile_Distance(res, &tda, &tdb, &dr, &dc);
    size_t count = (size_t)(abs(dr) + abs(dc)) + 2;

    struct line_seg_2d line = (struct line_seg_2d){a.x, a.z, b.x, b.z};
    STALLOC(struct tile_desc, tds, count);
    size_t ntds = M_Tile_LineSupercoverTilesSorted(res, map_pos, line, tds, count);

    bool result = true;
    for(size_t i = 0; i < ntds; i++) {
        if(!region_keys_contain(keys, num, td_key(&tds[i]))) {
            result = false;
            break;
        }
    }
    STFREE(tds);
    return result;
}

static void td_from_key(uint64_t k, struct tile_desc *out)
{
    out->chunk_r = (int)((k >> 48) & 0xffff);
    out->chunk_c = (int)((k >> 32) & 0xffff);
    out->tile_r  = (int)((k >> 16) & 0xffff);
    out->tile_c  = (int)((k >>  0) & 0xffff);
}

static int region_key_index(const uint64_t *keys, size_t num, uint64_t k)
{
    size_t lo = 0, hi = num;
    while(lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if(keys[mid] == k)
            return (int)mid;
        if(keys[mid] < k)
            lo = mid + 1;
        else
            hi = mid;
    }
    return -1;
}

/* For each query position, the 4-connected geodesic distance (in tiles) of its tile from
 * the region tile nearest 'entry', flooding only through tiles of the sorted key set
 * 'keys'. The flood follows the walkable footprint around corners and holes, so a caller
 * can rank slots farthest-from-entry-first. Off-region or unreachable queries get -1;
 * returns the largest distance written (-1 if none). */
int N_RegionGeodesicDist(void *nav_private, vec3_t map_pos,
                         const uint64_t *keys, size_t num_keys, vec2_t entry,
                         const vec2_t *queries, size_t num_queries, int *out_dist)
{
    for(size_t i = 0; i < num_queries; i++)
        out_dist[i] = -1;
    if(num_keys == 0)
        return -1;

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);
    vec2_t tile_dims = N_TileDims();

    /* Source = the region tile whose centre is nearest where the units enter. */
    int src = 0;
    float bestd = INFINITY;
    for(size_t i = 0; i < num_keys; i++) {
        struct tile_desc td;
        td_from_key(keys[i], &td);
        float cx = map_pos.x - (td.chunk_c * FIELD_RES_C + td.tile_c + 0.5f) * tile_dims.x;
        float cz = map_pos.z + (td.chunk_r * FIELD_RES_R + td.tile_r + 0.5f) * tile_dims.z;
        float dx = cx - entry.x, dz = cz - entry.z;
        float dd = dx * dx + dz * dz;
        if(dd < bestd) {
            bestd = dd;
            src = (int)i;
        }
    }

    STALLOC(int, dist, num_keys);
    STALLOC(int, queue, num_keys);
    for(size_t i = 0; i < num_keys; i++)
        dist[i] = -1;
    int head = 0, tail = 0;
    dist[src] = 0;
    queue[tail++] = src;

    const struct coord deltas[] = {{0, -1}, {0, +1}, {-1, 0}, {+1, 0}};
    while(head < tail) {
        int ci = queue[head++];
        struct tile_desc td;
        td_from_key(keys[ci], &td);
        for(int d = 0; d < 4; d++) {
            struct tile_desc nb = td;
            if(!M_Tile_RelativeDesc(res, &nb, deltas[d].c, deltas[d].r))
                continue;
            int ni = region_key_index(keys, num_keys, td_key(&nb));
            if(ni < 0 || dist[ni] >= 0)
                continue;
            dist[ni] = dist[ci] + 1;
            queue[tail++] = ni;
        }
    }

    int result = -1;
    for(size_t q = 0; q < num_queries; q++) {
        struct tile_desc td;
        if(!M_Tile_DescForPoint2D(res, map_pos, queries[q], &td))
            continue;
        int idx = region_key_index(keys, num_keys, td_key(&td));
        if(idx >= 0 && dist[idx] >= 0) {
            out_dist[q] = dist[idx];
            if(dist[idx] > result)
                result = dist[idx];
        }
    }

    STFREE(queue);
    STFREE(dist);
    return result;
}

vec2_t N_ClosestPointAdjacentToLand(const struct map *map, void *nav_private,
                                    vec3_t map_pos, vec2_t pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    bool result;
    (void)result;

    struct tile_desc src_desc;
    result = M_Tile_DescForPoint2D(res, map_pos, pos, &src_desc);
    assert(result);

    if(M_TileAdjacentToLand(map, &src_desc))
        return tile_center_location(priv, map_pos, src_desc);

    vec2_t ret = pos;
    queue_td_t frontier;
    queue_td_init(&frontier, 1024);
    queue_td_push(&frontier, &src_desc);

    khash_t(td) *visited = kh_init(td);

    while(queue_size(frontier) > 0) {

        struct tile_desc curr;
        queue_td_pop(&frontier, &curr);

        if(M_TileAdjacentToLand(map, &curr)) {
            ret = tile_center_location(priv, map_pos, curr);
            goto done;
        }

        struct coord deltas[] = {
            { 0, -1},
            { 0, +1},
            {-1,  0},
            {+1,  0},
        };

        for(int i = 0; i < ARR_SIZE(deltas); i++) {
        
            struct tile_desc neighb = curr;
            if(!M_Tile_RelativeDesc(res, &neighb, deltas[i].c, deltas[i].r))
                continue;

            if(kh_get(td, visited, td_key(&neighb)) != kh_end(visited))
                continue;

            kh_put(td, visited, td_key(&neighb), &(int){0});
            queue_td_push(&frontier, &neighb);
        }
    }

done:
    kh_destroy(td, visited);
    queue_td_destroy(&frontier);
    return ret;
}

vec2_t N_ClosestPointAdjacentToIsland(void *nav_private, vec3_t map_pos, 
                                      vec2_t pos, vec2_t island_pos, enum nav_layer layer)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    bool result;
    (void)result;

    struct tile_desc src_desc;
    result = M_Tile_DescForPoint2D(res, map_pos, pos, &src_desc);
    assert(result);

    struct tile_desc dst_desc;
    result = M_Tile_DescForPoint2D(res, map_pos, island_pos, &dst_desc);
    assert(result);

    const struct nav_chunk *dst_chunk = 
        &priv->chunks[layer][dst_desc.chunk_r * priv->width + dst_desc.chunk_c];
    uint16_t target_iid = dst_chunk->islands[dst_desc.tile_r][dst_desc.tile_c];

    vec2_t ret = pos;
    queue_td_t frontier;
    queue_td_init(&frontier, 1024);
    queue_td_push(&frontier, &src_desc);

    khash_t(td) *visited = kh_init(td);

    while(queue_size(frontier) > 0) {

        struct tile_desc curr;
        queue_td_pop(&frontier, &curr);

        const struct nav_chunk *curr_chunk = 
            &priv->chunks[layer][curr.chunk_r * priv->width + curr.chunk_c];
        uint16_t curr_iid = curr_chunk->islands[curr.tile_r][curr.tile_c];

        if(curr_iid == target_iid) {
            ret = tile_center_location(priv, map_pos, curr);
            goto done;
        }

        struct coord deltas[] = {
            { 0, -1},
            { 0, +1},
            {-1,  0},
            {+1,  0},
        };

        for(int i = 0; i < ARR_SIZE(deltas); i++) {
        
            struct tile_desc neighb = curr;
            if(!M_Tile_RelativeDesc(res, &neighb, deltas[i].c, deltas[i].r))
                continue;

            if(kh_get(td, visited, td_key(&neighb)) != kh_end(visited))
                continue;

            kh_put(td, visited, td_key(&neighb), &(int){0});
            queue_td_push(&frontier, &neighb);
        }
    }

done:
    kh_destroy(td, visited);
    queue_td_destroy(&frontier);
    return ret;
}

bool N_LocationsReachable(void *nav_private, enum nav_layer layer, 
                          vec3_t map_pos, vec2_t a, vec2_t b)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    /* A point off the map reaches nothing */
    struct tile_desc src_desc, dst_desc;
    if(!M_Tile_DescForPoint2D(res, map_pos, a, &src_desc))
        return false;
    if(!M_Tile_DescForPoint2D(res, map_pos, b, &dst_desc))
        return false;

    const struct nav_chunk *src_chunk = &priv->chunks[layer][src_desc.chunk_r * priv->width + src_desc.chunk_c];
    const struct nav_chunk *dst_chunk = &priv->chunks[layer][dst_desc.chunk_r * priv->width + dst_desc.chunk_c];

    uint16_t src_iid = src_chunk->islands[src_desc.tile_r][src_desc.tile_c];
    uint16_t dst_iid = dst_chunk->islands[dst_desc.tile_r][dst_desc.tile_c];

    if(src_iid != dst_iid)
        return false;

    return true;
}

void N_ClosestReachableAdjacentPosStatic(void *nav_private, enum nav_layer layer, vec3_t map_pos, 
                                         size_t nsrcs, const vec2_t xz_srcs[], 
                                         const struct obb *target, bool yields,
                                         bool out_found[], vec2_t out[])
{
    PERF_ENTER();
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tds[2048];
    size_t ntiles = M_Tile_AllUnderObj(map_pos, res, target, tds, ARR_SIZE(tds));

    n_closest_adjacent_pos(priv, layer, map_pos, nsrcs, xz_srcs, ntiles, tds, yields, out_found, out);
    PERF_RETURN_VOID();
}

void N_ClosestReachableAdjacentPosDynamic(void *nav_private, enum nav_layer layer, vec3_t map_pos, 
                                         size_t nsrcs, const vec2_t xz_srcs[], 
                                         vec2_t xz_pos, float radius, bool yields,
                                         bool out_found[], vec2_t out[])
{
    PERF_ENTER();
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct tile_desc tds[2048];
    size_t ntiles = M_Tile_AllUnderCircle(n_res(priv), xz_pos, radius, map_pos, tds, ARR_SIZE(tds));

    n_closest_adjacent_pos(priv, layer, map_pos, nsrcs, xz_srcs, ntiles, tds, yields, out_found, out);
    PERF_RETURN_VOID();
}

vec2_t N_TileDims(void)
{
    float x_ratio = (float)TILES_PER_CHUNK_WIDTH / FIELD_RES_C;
    float z_ratio = (float)TILES_PER_CHUNK_HEIGHT / FIELD_RES_R;
    return (vec2_t) {
        x_ratio * X_COORDS_PER_TILE,
        z_ratio * Z_COORDS_PER_TILE
    };
}

void N_BlockersIncref(vec2_t xz_pos, float range, int faction_id, uint32_t flags,
                      vec3_t map_pos, void *nav_private)
{
    /* A standing unit earns the rings too: without them the wide layers read
     * a parked crowd as a sieve of body-width gaps and route bodies into
     * slots they cannot fit.
     */
    bool dilate = true;

    if(flags & ENTITY_FLAG_AIR) {
        n_update_blockers_circle_air(nav_private, xz_pos, range, faction_id, map_pos, +1, dilate);
    }else{
        n_update_blockers_circle_water(nav_private, xz_pos, range, faction_id, map_pos, +1, dilate);
        n_update_blockers_circle_ground(nav_private, xz_pos, range, faction_id, map_pos, +1, dilate);
    }
}

void N_BlockersDecref(vec2_t xz_pos, float range, int faction_id, uint32_t flags,
                      vec3_t map_pos, void *nav_private)
{
    bool dilate = true;

    if(flags & ENTITY_FLAG_AIR) {
        n_update_blockers_circle_air(nav_private, xz_pos, range, faction_id, map_pos, -1, dilate);
    }else{
        n_update_blockers_circle_water(nav_private, xz_pos, range, faction_id, map_pos, -1, dilate);
        n_update_blockers_circle_ground(nav_private, xz_pos, range, faction_id, map_pos, -1, dilate);
    }
}

static void n_update_static_circle(struct nav_private *priv, vec2_t xz_pos, float range,
                                   vec3_t map_pos, int ref_delta)
{
    if(!(priv->layer_mask & (1u << NAV_LAYER_GROUND_1X1)))
        return;

    struct tile_desc tds[1024];
    int ntds = M_Tile_AllUnderCircle(n_res(priv), xz_pos, range, map_pos, tds, ARR_SIZE(tds));

    for(int i = 0; i < ntds; i++) {
        struct tile_desc curr = tds[i];
        if(curr.chunk_r < priv->window.min_r || curr.chunk_r > priv->window.max_r
        || curr.chunk_c < priv->window.min_c || curr.chunk_c > priv->window.max_c)
            continue;
        struct nav_chunk *chunk = 
            &priv->chunks[NAV_LAYER_GROUND_1X1][IDX(curr.chunk_r, priv->width, curr.chunk_c)];
        chunk->static_blockers[curr.tile_r][curr.tile_c] += ref_delta;
    }
}

void N_StaticMarkIncref(vec2_t xz_pos, float range, vec3_t map_pos, void *nav_private)
{
    n_update_static_circle(nav_private, xz_pos, range, map_pos, +1);
}

void N_StaticMarkDecref(vec2_t xz_pos, float range, vec3_t map_pos, void *nav_private)
{
    n_update_static_circle(nav_private, xz_pos, range, map_pos, -1);
}

void N_ReserveIncref(vec2_t xz_pos, float range, enum nav_layer layer, vec3_t map_pos,
                     void *nav_private)
{
    n_update_reserved_class(nav_private, xz_pos, range, layer, map_pos, +1);
}

void N_ReserveDecref(vec2_t xz_pos, float range, enum nav_layer layer, vec3_t map_pos,
                     void *nav_private)
{
    n_update_reserved_class(nav_private, xz_pos, range, layer, map_pos, -1);
}

void N_BlockersIncrefOBB(void *nav_private, int faction_id, uint32_t flags,
                         vec3_t map_pos, const struct obb *obb)
{
    if(flags & ENTITY_FLAG_AIR) {
        n_update_blockers_obb_air(nav_private, obb, faction_id, map_pos, +1);
    }else{
        n_update_blockers_obb_water(nav_private, obb, faction_id, map_pos, +1);
        n_update_blockers_obb_ground(nav_private, obb, faction_id, map_pos, +1);
    }
}

void N_BlockersDecrefOBB(void *nav_private, int faction_id, uint32_t flags,
                         vec3_t map_pos, const struct obb *obb)
{
    if(flags & ENTITY_FLAG_AIR) {
        n_update_blockers_obb_air(nav_private, obb, faction_id, map_pos, -1);
    }else{
        n_update_blockers_obb_water(nav_private, obb, faction_id, map_pos, -1);
        n_update_blockers_obb_ground(nav_private, obb, faction_id, map_pos, -1);
    }
}

void N_SoftBlockIncrefOBB(void *nav_private, int faction_id, uint32_t flags,
                          vec3_t map_pos, const struct obb *obb)
{
    n_update_soft_blocks_class(nav_private, obb, faction_id, flags, map_pos, +1);
}

void N_SoftBlockDecrefOBB(void *nav_private, int faction_id, uint32_t flags,
                          vec3_t map_pos, const struct obb *obb)
{
    n_update_soft_blocks_class(nav_private, obb, faction_id, flags, map_pos, -1);
}

bool N_IsMaximallyClose(void *nav_private, enum nav_layer layer, vec3_t map_pos, 
                        vec2_t xz_pos, vec2_t xz_dest, float tolerance)
{
    PERF_ENTER();

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc dest_td;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz_dest, &dest_td);
    assert(result);

    struct tile_desc tds[FIELD_RES_R*2 + FIELD_RES_C*2];
    struct nav_chunk *chunk = &priv->chunks[layer]
                                           [IDX(dest_td.chunk_r, priv->width, dest_td.chunk_c)];

    uint16_t giid = chunk->islands[dest_td.tile_r][dest_td.tile_c];
    int ntds = n_closest_island_tiles(priv, layer, dest_td, giid, false, NULL, tds, ARR_SIZE(tds));

    for(int i = 0; i < ntds; i++) {

        struct tile_desc *td = &tds[i];
        vec2_t tile_dims = N_TileDims();
        vec2_t tile_center = (vec2_t){
            map_pos.x - (td->chunk_c * FIELD_RES_C + td->tile_c) * tile_dims.x,
            map_pos.z + (td->chunk_r * FIELD_RES_R + td->tile_r) * tile_dims.z,
        };
        vec2_t delta;
        PFM_Vec2_Sub(&tile_center, &xz_pos, &delta);

        if(PFM_Vec2_Len(&delta) <= tolerance)
            PERF_RETURN(true);
    }

    PERF_RETURN(false);
}

bool N_IsAdjacentToImpassable(void *nav_private, enum nav_layer layer, vec3_t map_pos, vec2_t xz_pos)
{
    PERF_ENTER();

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc curr_td;
    bool result = M_Tile_DescForPoint2D(res, map_pos, xz_pos, &curr_td);
    assert(result);

    for(int dr = -1; dr <= 1; dr++) {
    for(int dc = -1; dc <= 1; dc++) {
        if((dr == dc) || (dr == -dc)) /* diag */
            continue;
        struct tile_desc td = curr_td;
        if(!M_Tile_RelativeDesc(res, &td, dc, dr))
            continue;
        if(n_tile_blocked(priv, layer, td))
            PERF_RETURN(true);
    }}

    PERF_RETURN(false);
}

bool N_IsAdjacentToIsland(void *nav_private, enum nav_layer layer, vec3_t map_pos, vec2_t xz_pos,
                          float radius, vec2_t island_pos)
{
    PERF_ENTER();
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc target_td;
    bool result = M_Tile_DescForPoint2D(res, map_pos, island_pos, &target_td);
    assert(result);

    const struct nav_chunk *target_chunk = 
        &priv->chunks[layer][IDX(target_td.chunk_r, priv->width, target_td.chunk_c)];
    uint16_t target_iid = target_chunk->islands[target_td.tile_r][target_td.tile_c];

    struct tile_desc tds[2048];
    size_t ntiles = M_Tile_AllUnderCircle(res, xz_pos, radius, 
        map_pos, tds, ARR_SIZE(tds));

    for(int i = 0; i < ntiles; i++) {

        for(int dr = -1; dr <= 1; dr++) {
        for(int dc = -1; dc <= 1; dc++) {
            struct tile_desc td = tds[i];
            if(!M_Tile_RelativeDesc(res, &td, dc, dr))
                continue;

            const struct nav_chunk *curr_chunk = 
                &priv->chunks[layer][IDX(td.chunk_r, priv->width, td.chunk_c)];
            uint16_t curr_iid = curr_chunk->islands[td.tile_r][td.tile_c];
            if(curr_iid == target_iid)
                PERF_RETURN(true);
        }}
    }

    PERF_RETURN(false);
}

bool N_IsAdjacentToIslandOBB(void *nav_private, enum nav_layer layer, vec3_t map_pos,
                             const struct obb *obb, vec2_t island_pos)
{
    PERF_ENTER();
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc target_td;
    bool result = M_Tile_DescForPoint2D(res, map_pos, island_pos, &target_td);
    assert(result);

    const struct nav_chunk *target_chunk = 
        &priv->chunks[layer][IDX(target_td.chunk_r, priv->width, target_td.chunk_c)];
    uint16_t target_iid = target_chunk->islands[target_td.tile_r][target_td.tile_c];

    struct tile_desc tds[2048];
    size_t ntiles = M_Tile_AllUnderObj(map_pos, res, obb, tds, ARR_SIZE(tds));
    /* A wide body's island stops its clearance short of the object's edge */
    const int reach = 1 + n_layer_rings(layer);

    for(int i = 0; i < ntiles; i++) {

        for(int dr = -reach; dr <= reach; dr++) {
        for(int dc = -reach; dc <= reach; dc++) {
            struct tile_desc td = tds[i];
            if(!M_Tile_RelativeDesc(res, &td, dc, dr))
                continue;

            const struct nav_chunk *curr_chunk = 
                &priv->chunks[layer][IDX(td.chunk_r, priv->width, td.chunk_c)];
            uint16_t curr_iid = curr_chunk->islands[td.tile_r][td.tile_c];
            if(curr_iid == target_iid)
                PERF_RETURN(true);
        }}
    }

    PERF_RETURN(false);
}

/* The components of the portals the chunk's local island touches */
static int n_island_components(struct nav_private *priv, enum nav_layer layer,
                               struct island_ref isl, int maxout, int out[])
{
    const struct nav_chunk *chunk = &priv->chunks[layer][IDX(isl.chunk.r, priv->width, isl.chunk.c)];
    int ret = 0;
    for(int i = 0; i < chunk->num_portals && ret < maxout; i++) {
        const struct portal *port = &chunk->portals[i];
        if(!N_PortalReachableFromIsland(port, isl.liid, chunk))
            continue;
        out[ret++] = port->component_id;
    }
    return ret;
}

/* Whether a unit on one island can walk to the other: the same island, or
 * islands whose portals the components join */
static bool n_islands_connected(struct nav_private *priv, enum nav_layer layer,
                                struct island_ref a, struct island_ref b)
{
    enum{ MAX_COMPONENTS = 64 };
    if(a.liid == ISLAND_NONE || b.liid == ISLAND_NONE)
        return false;
    if(a.liid == b.liid && a.chunk.r == b.chunk.r && a.chunk.c == b.chunk.c)
        return true;
    int acomps[MAX_COMPONENTS], bcomps[MAX_COMPONENTS];
    int na = n_island_components(priv, layer, a, MAX_COMPONENTS, acomps);
    int nb = n_island_components(priv, layer, b, MAX_COMPONENTS, bcomps);
    for(int i = 0; i < na; i++) {
    for(int j = 0; j < nb; j++) {
        if(acomps[i] == bcomps[j])
            return true;
    }}
    return false;
}

/* The open tile nearest the target that a unit on 'from' can walk to, found in
 * rings out from it across chunk borders: a target inside a building resolves
 * to the side the unit can get to, not to a pocket shut in by the buildings
 * about it */
static bool n_closest_connected_tile(struct nav_private *priv, enum nav_layer layer,
                                     struct tile_desc target, struct island_ref from,
                                     struct tile_desc *out)
{
    enum{ REACH = 32, DIM = 2 * REACH + 1 };
    struct map_resolution res;
    N_GetResolution(priv, &res);

    bool *visited = PF_CALLOC(DIM * DIM, sizeof(bool));
    struct coord *queue = PF_MALLOC(DIM * DIM * sizeof(struct coord));
    if(!visited || !queue) {
        PF_FREE(visited);
        PF_FREE(queue);
        return false;
    }

    static const struct coord deltas[4] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
    size_t head = 0, tail = 0;
    queue[tail++] = (struct coord){0, 0};
    visited[REACH * DIM + REACH] = true;
    bool found = false;

    while(head < tail && !found) {
        struct coord off = queue[head++];
        struct tile_desc td = target;
        if(!M_Tile_RelativeDesc(res, &td, off.c, off.r))
            continue;

        const struct nav_chunk *chunk = &priv->chunks[layer][IDX(td.chunk_r, priv->width, td.chunk_c)];
        struct island_ref isl = (struct island_ref){
            (struct coord){td.chunk_r, td.chunk_c},
            chunk->local_islands[td.tile_r][td.tile_c]
        };
        if(n_islands_connected(priv, layer, from, isl)) {
            *out = td;
            found = true;
            break;
        }

        for(int i = 0; i < 4; i++) {
            struct coord next = (struct coord){off.r + deltas[i].r, off.c + deltas[i].c};
            if(abs(next.r) > REACH || abs(next.c) > REACH)
                continue;
            size_t idx = (next.r + REACH) * DIM + (next.c + REACH);
            if(visited[idx])
                continue;
            visited[idx] = true;
            queue[tail++] = next;
        }
    }

    PF_FREE(visited);
    PF_FREE(queue);
    return found;
}

/* The local island of the free tile nearest the point, within 'reach' tiles: a
 * standing unit's own tile lies under its own stamp. A hole that the units about
 * it shut in, with no way out of its own, is passed over for ground that has one */
static bool n_free_island_near(struct nav_private *priv, enum nav_layer layer, vec3_t map_pos,
                               vec2_t xz, int reach, struct island_ref *out)
{
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc base;
    if(!M_Tile_DescForPoint2D(res, map_pos, xz, &base))
        return false;

    bool shut_in = false;
    struct tile_desc hole;

    for(int ring = 0; ring <= reach; ring++) {
    for(int dr = -ring; dr <= ring; dr++) {
    for(int dc = -ring; dc <= ring; dc++) {

        if(abs(dr) != ring && abs(dc) != ring)
            continue;
        struct tile_desc td = base;
        if(!M_Tile_RelativeDesc(res, &td, dc, dr))
            continue;
        const struct nav_chunk *chunk = &priv->chunks[layer][IDX(td.chunk_r, priv->width, td.chunk_c)];
        uint16_t liid = chunk->local_islands[td.tile_r][td.tile_c];
        if(liid == ISLAND_NONE)
            continue;

        struct island_ref isl = (struct island_ref){(struct coord){td.chunk_r, td.chunk_c}, liid};
        if(shut_in && isl.liid == out->liid && isl.chunk.r == out->chunk.r && isl.chunk.c == out->chunk.c)
            continue;
        int comp;
        bool leads_out = n_island_components(priv, layer, isl, 1, &comp) > 0;
        if(!shut_in) {
            *out = isl;
            if(leads_out)
                return true;
            shut_in = true;
            hole = td;
            continue;
        }
        if(leads_out && td.chunk_r == hole.chunk_r && td.chunk_c == hole.chunk_c
        && n_statically_joined(chunk, (struct coord){hole.tile_r, hole.tile_c},
                               (struct coord){td.tile_r, td.tile_c})) {
            *out = isl;
            return true;
        }
    }}}
    return shut_in;
}

uint64_t N_ReachNowSourceKey(void *nav_private, enum nav_layer layer, vec3_t map_pos, vec2_t xz_src)
{
    struct nav_private *priv = nav_private;
    struct island_ref src;
    if(!n_free_island_near(priv, layer, map_pos, xz_src, REACH_NOW_SRC_RINGS, &src))
        return 0;
    return 1
        + (((uint64_t)layer) << 56)
        + (((uint64_t)src.chunk.r) << 40)
        + (((uint64_t)src.chunk.c) << 24)
        + src.liid;
}

bool N_ObjReachableNowOBB(void *nav_private, enum nav_layer layer, vec3_t map_pos,
                          vec2_t xz_src, const struct obb *obb)
{
    PERF_ENTER();
    assert(Sched_UsingBigStack());

    enum{ MAX_COMPONENTS = 64, MAX_ISLANDS = 32, CROWD_RINGS = 2, FIRST_TILES = 4 };
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    /* With no free ground about it to judge from, the unit is taken at its word */
    struct island_ref src;
    if(!n_free_island_near(priv, layer, map_pos, xz_src, REACH_NOW_SRC_RINGS, &src))
        PERF_RETURN(true);

    int src_comps[MAX_COMPONENTS];
    int nsrc = n_island_components(priv, layer, src, MAX_COMPONENTS, src_comps);

    struct tile_desc tds[2048];
    /* Any one tile settles it, and the first few along a wall nearly always do:
     * the rest of the footprint is only found when they have not */
    size_t ntiles = M_Tile_AllUnderObj(map_pos, res, obb, tds, FIRST_TILES);
    /* Past a ring of units standing at its walls, which step aside, but not past
     * the next building over */
    const int reach = 1 + n_layer_rings(layer) + CROWD_RINGS;

    struct island_ref seen[MAX_ISLANDS];
    int nseen = 0;

    for(int i = 0; i < ntiles; i++) {
        if(i == FIRST_TILES - 1) {
            ntiles = M_Tile_AllUnderObj(map_pos, res, obb, tds, ARR_SIZE(tds));
        }
        for(int dr = -reach; dr <= reach; dr++) {
        for(int dc = -reach; dc <= reach; dc++) {

            struct tile_desc td = tds[i];
            if(!M_Tile_RelativeDesc(res, &td, dc, dr))
                continue;
            const struct nav_chunk *chunk = &priv->chunks[layer][IDX(td.chunk_r, priv->width, td.chunk_c)];
            uint16_t liid = chunk->local_islands[td.tile_r][td.tile_c];
            /* Ground held by standing units alone is open as far as the
             * buildings go: a store with a crowd about it is not walled in.
             * A slit between two walls is not held by anyone, but no unit
             * of the layer gets into it either
             */
            if(liid == ISLAND_NONE) {
                if(!n_tile_walled(chunk, td.tile_r, td.tile_c)
                && !N_TileInSlit(chunk, td.tile_r, td.tile_c))
                    PERF_RETURN(true);
                continue;
            }
            struct island_ref isl = (struct island_ref){(struct coord){td.chunk_r, td.chunk_c}, liid};

            bool known = false;
            for(int j = 0; j < nseen && !known; j++) {
                known = seen[j].liid == isl.liid
                     && seen[j].chunk.r == isl.chunk.r && seen[j].chunk.c == isl.chunk.c;
            }
            if(known)
                continue;
            if(nseen < MAX_ISLANDS)
                seen[nseen++] = isl;

            if(isl.liid == src.liid && isl.chunk.r == src.chunk.r && isl.chunk.c == src.chunk.c)
                PERF_RETURN(true);

            int comps[MAX_COMPONENTS];
            int ncomps = n_island_components(priv, layer, isl, MAX_COMPONENTS, comps);
            for(int j = 0; j < ncomps; j++) {
            for(int k = 0; k < nsrc; k++) {
                if(comps[j] == src_comps[k])
                    PERF_RETURN(true);
            }}
        }}
    }
    PERF_RETURN(false);
}

bool N_PortalReachableFromIsland(const struct portal *port, uint16_t liid,
                                 const struct nav_chunk *chunk)
{
    for(int r = port->endpoints[0].r; r <= port->endpoints[1].r; r++) {
    for(int c = port->endpoints[0].c; c <= port->endpoints[1].c; c++) {
        if(chunk->local_islands[r][c] == liid)
            return true;
    }}
    return false;
}

bool N_PortalReachableFromTile(const struct portal *port, struct coord tile, 
                               const struct nav_chunk *chunk)
{
    for(int r = port->endpoints[0].r; r <= port->endpoints[1].r; r++) {
    for(int c = port->endpoints[0].c; c <= port->endpoints[1].c; c++) {

        if(chunk->local_islands[r][c] == ISLAND_NONE)
            continue;

        /* Do a sweep of the 3x3 area around the target tile,
         * to see if any adjacent tile can be reached. This
         * helps fix those cases where the tile directly under
         * an entity is also retained by a different nearby
         * entity and, thus, is considered 'unreachable'. 
         */
        for(int r1 = tile.r - 1; r1 <= tile.r + 1; r1++) {
        for(int c1 = tile.c - 1; c1 <= tile.c + 1; c1++) {

            if(r1 < 0 || r1 >= FIELD_RES_R)
                continue;
            if(c1 < 0 || c1 >= FIELD_RES_C)
                continue;
            if(chunk->local_islands[r][c] == chunk->local_islands[r1][c1])
                return true;
        }}
    }}
    return false;
}

int N_GridNeighbours(const uint8_t cost_field[FIELD_RES_R][FIELD_RES_C], 
                     const uint8_t road[FIELD_RES_R][FIELD_RES_C], struct coord coord, 
                     struct coord out_neighbours[], float out_costs[])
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

bool N_ObjAdjacentToStatic(void *nav_private, vec3_t map_pos, uint32_t ent, const struct obb *stat)
{
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tds_stat[2048];
    size_t ntiles_stat = M_Tile_AllUnderObj(map_pos, res, stat, tds_stat, ARR_SIZE(tds_stat));

    vec2_t pos = G_Pos_GetXZ(ent);
    float radius = G_GetSelectionRadius(ent);

    return n_objects_adjacent(nav_private, map_pos, pos, radius, ntiles_stat, tds_stat);
}

bool N_ObjAdjacentToStaticWith(void *nav_private, vec3_t map_pos, vec2_t xz_pos, float radius,
                               const struct obb *stat)
{
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tds_stat[2048];
    size_t ntiles_stat = M_Tile_AllUnderObj(map_pos, res, stat, tds_stat, ARR_SIZE(tds_stat));
    return n_objects_adjacent(nav_private, map_pos, xz_pos, radius, ntiles_stat, tds_stat);
}

bool N_ObjAdjacentToDynamic(void *nav_private, vec3_t map_pos, uint32_t ent, 
                            vec2_t xz_pos, float radius)
{
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tds_dyn[2048];
    size_t ntiles_dyn = M_Tile_AllUnderCircle(n_res(priv), xz_pos, radius, 
        map_pos, tds_dyn, ARR_SIZE(tds_dyn));

    vec2_t pos = G_Pos_GetXZ(ent);
    float ent_radius = G_GetSelectionRadius(ent);

    return n_objects_adjacent(nav_private, map_pos, pos, ent_radius, ntiles_dyn, tds_dyn);
}

bool N_ObjAdjacentToDynamicWith(void *nav_private, vec3_t map_pos, 
                                vec2_t xz_pos_a, float radius_a,
                                vec2_t xz_pos_b, float radius_b)
{
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tds_dyn[2048];
    size_t ntiles_dyn = M_Tile_AllUnderCircle(n_res(priv), xz_pos_b, radius_b, 
        map_pos, tds_dyn, ARR_SIZE(tds_dyn));

    return n_objects_adjacent(nav_private, map_pos, xz_pos_a, radius_a, ntiles_dyn, tds_dyn);
}

void N_GetResolution(const void *nav_private, struct map_resolution *out)
{
    const struct nav_private *priv = nav_private;

    out->chunk_w = priv->width;
    out->chunk_h = priv->height;
    out->tile_w = FIELD_RES_C;
    out->tile_h = FIELD_RES_R;
    out->field_w = X_COORDS_PER_TILE * TILES_PER_CHUNK_WIDTH;
    out->field_h = Z_COORDS_PER_TILE * TILES_PER_CHUNK_HEIGHT;
}

bool N_ObjectBuildable(void *nav_private, const struct map *map, enum nav_layer layer, 
                       bool allow_shore, int faction_id, bool reserved, vec3_t map_pos, 
                       const struct obb *obb)
{
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct map_resolution tile_res;
    M_GetResolution(map, &tile_res);

    struct tile_desc tds[2048];
    size_t ntiles = M_Tile_AllUnderObj(map_pos, res, obb, tds, ARR_SIZE(tds));

    uint16_t enemies = (faction_id < 0) ? 0 : G_GetEnemyFactions(faction_id);
    khash_t(td) *tileset = n_moving_entities_tileset(priv, map_pos, obb,
        (faction_id < 0) ? NULL : &enemies);
    assert(tileset);

    khash_t(td) *building_tileset = n_non_collidable_buildings_tileset(priv, map_pos, obb);
    assert(building_tileset);

    bool ret = false;
    for(int i = 0; i < ntiles; i++) {

        const struct nav_chunk *chunk = 
            &priv->chunks[layer][IDX(tds[i].chunk_r, priv->width, tds[i].chunk_c)];
        struct box bounds = M_Tile_Bounds(res, map_pos, tds[i]);
        vec2_t center = (vec2_t){
            bounds.x - bounds.width / 2.0f,
            bounds.z + bounds.height / 2.0f
        };

        struct tile_desc map_td = (struct tile_desc){
            tds[i].chunk_r,
            tds[i].chunk_c,
            tds[i].tile_r / ((float)res.tile_h) * tile_res.tile_h,
            tds[i].tile_c / ((float)res.tile_w) * tile_res.tile_w
        };
        struct tile *tile = NULL;
        M_TileForDesc(map, map_td, &tile);
        assert(tile);
        bool shore = (tile->ramp_height > 1) && (tile->base_height < 0);
    
        if(n_tile_obstructs_building(chunk, tds[i], faction_id, enemies, reserved)
        || chunk->road[tds[i].tile_r][tds[i].tile_c]
        || ((allow_shore ? !shore : true) && chunk->cost_base[tds[i].tile_r][tds[i].tile_c] == COST_IMPASSABLE)
        || !G_Fog_PlayerExplored((vec2_t){center.x, center.z})
        || (kh_get(td, tileset, td_key(tds + i)) != kh_end(tileset))
        || (kh_get(td, building_tileset, td_key(tds + i)) != kh_end(building_tileset))) {
            goto out;
        }
    }
    ret = true;
out:
    PF_FREE(tileset);
    PF_FREE(building_tileset);
    return ret;
}

bool N_ObjectPermanentlyBuildable(void *nav_private, const struct map *map, enum nav_layer layer,
                                  vec3_t map_pos, const struct obb *obb)
{
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tds[2048];
    size_t ntiles = M_Tile_AllUnderObj(map_pos, res, obb, tds, ARR_SIZE(tds));

    khash_t(td) *building_tileset = n_non_collidable_buildings_tileset(priv, map_pos, obb);
    assert(building_tileset);

    bool ret = false;
    for(int i = 0; i < ntiles; i++) {

        const struct nav_chunk *chunk = 
            &priv->chunks[layer][IDX(tds[i].chunk_r, priv->width, tds[i].chunk_c)];
        struct box bounds = M_Tile_Bounds(res, map_pos, tds[i]);
        vec2_t center = (vec2_t){
            bounds.x - bounds.width / 2.0f,
            bounds.z + bounds.height / 2.0f
        };

        if(chunk->static_blockers[tds[i].tile_r][tds[i].tile_c]
        || chunk->soft_blocks[tds[i].tile_r][tds[i].tile_c]
        || chunk->cost_base[tds[i].tile_r][tds[i].tile_c] == COST_IMPASSABLE
        || !G_Fog_PlayerExplored((vec2_t){center.x, center.z})
        || (kh_get(td, building_tileset, td_key(tds + i)) != kh_end(building_tileset))) {
            goto out;
        }
    }
    ret = true;
out:
    PF_FREE(building_tileset);
    return ret;
}

enum nav_layer N_DestLayer(dest_id_t id)
{
    int layer = (id >> 4) & 0xf;
    return (layer >= DEST_ROADS_LAYER_BASE) ? (layer - DEST_ROADS_LAYER_BASE) : layer;
}

bool N_DestUsesRoads(dest_id_t id)
{
    return (((id >> 4) & 0xf) >= DEST_ROADS_LAYER_BASE);
}

dest_id_t N_DestIDWithRoads(dest_id_t id)
{
    /* Without roads, the paths are the same either way: keep to one */
    if(LF_LOAD(&s_road_cells, LF_SC) == 0)
        return id;
    return n_dest_id_with_roads(id);
}

int N_DestFactionID(dest_id_t id)
{
    return (id & 0xf);
}

bool N_DestIDIsAttacking(dest_id_t id)
{
    return (N_DestFactionID(id) != FACTION_ID_NONE);
}

enum range_field_state N_EnemyRangeFieldState(void *nav_private, vec3_t map_pos, enum nav_layer layer,
                           int faction_id, float range, vec2_t xz_pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    if(!M_Tile_DescForPoint2D(res, map_pos, xz_pos, &tile))
        return RANGE_FIELD_ABSENT;

    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};
    ff_id_t ffid = N_FlowFieldID(chunk, (struct field_target){
        .type = TARGET_ENEMIES,
        .enemies.faction_id = faction_id,
        .enemies.map_pos = map_pos,
        .enemies.chunk = chunk,
        .enemies.range = range
    }, layer);


    const struct flow_field *ff = N_FC_PeekFlowField(priv->fieldcache, ffid);
    if(!ff)
        return RANGE_FIELD_ABSENT;
    if(ff->field[tile.tile_r][tile.tile_c].dir_idx != FD_NONE)
        return RANGE_FIELD_FLOW;
    return ff->field[tile.tile_r][tile.tile_c].goal ? RANGE_FIELD_AT_GOAL : RANGE_FIELD_VOID;
}

enum range_field_state N_EntityRangeFieldState(void *nav_private, vec3_t map_pos, enum nav_layer layer,
                            uint32_t ent, float range, vec2_t xz_pos)
{
    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    struct tile_desc tile;
    if(!M_Tile_DescForPoint2D(res, map_pos, xz_pos, &tile))
        return RANGE_FIELD_ABSENT;

    struct coord chunk = (struct coord){tile.chunk_r, tile.chunk_c};
    ff_id_t ffid = N_FlowFieldID(chunk, (struct field_target){
        .type = TARGET_ENTITY,
        .ent.target = ent,
        .ent.map_pos = map_pos,
        .ent.range = range
    }, layer);


    const struct flow_field *ff = N_FC_PeekFlowField(priv->fieldcache, ffid);
    if(!ff)
        return RANGE_FIELD_ABSENT;
    if(ff->field[tile.tile_r][tile.tile_c].dir_idx != FD_NONE)
        return RANGE_FIELD_FLOW;
    return ff->field[tile.tile_r][tile.tile_c].goal ? RANGE_FIELD_AT_GOAL : RANGE_FIELD_VOID;
}

vec2_t N_ClosestReachableInRange(void *nav_private, vec3_t map_pos, 
                                 vec2_t xz_src, vec2_t xz_target, 
                                 float range, enum nav_layer layer)
{
    assert(Sched_UsingBigStack());

    struct nav_private *priv = nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);

    bool result;
    (void)result;

    /* Convert source position to tile coordinates */
    struct tile_desc src_desc;
    result = M_Tile_DescForPoint2D(res, map_pos, xz_src, &src_desc);
    assert(result);

    const struct nav_chunk *src_chunk = 
        &priv->chunks[layer][src_desc.chunk_r * priv->width + src_desc.chunk_c];
    uint16_t src_iid = src_chunk->islands[src_desc.tile_r][src_desc.tile_c];

    const vec2_t tile_dims = N_TileDims();
    const int nrows = priv->height * FIELD_RES_R;
    const int ncols = priv->width * FIELD_RES_C;
    const float row0 = map_pos.z, col0 = map_pos.x;

    int minr = MAX((int)floorf((xz_target.z - range - row0) / tile_dims.z), 0);
    int maxr = MIN((int)floorf((xz_target.z + range - row0) / tile_dims.z), nrows - 1);
    int minc = MAX((int)floorf((col0 - xz_target.x - range) / tile_dims.x), 0);
    int maxc = MIN((int)floorf((col0 - xz_target.x + range) / tile_dims.x), ncols - 1);

    /* Pick out the closest one in range that's on the same global island (i.e. potentially
     * reachable). The reach may take in thousands of tiles, nearly all of which are ruled
     * out by their distance alone. */
    float min_dist = INFINITY;
    vec2_t nearest_pos;

    for(int r = minr; r <= maxr; r++) {

        float z = row0 + r * tile_dims.z;
        float near_z = CLAMP(xz_target.z, z, z + tile_dims.z);
        float dz = near_z - xz_target.z;
        float src_dz = z - xz_src.z;
        if(src_dz * src_dz >= min_dist)
            continue;

        for(int c = minc; c <= maxc; c++) {

            float x = col0 - c * tile_dims.x;
            float src_dx = x - xz_src.x;
            float dist = src_dx * src_dx + src_dz * src_dz;
            if(dist >= min_dist)
                continue;

            float near_x = CLAMP(xz_target.x, x - tile_dims.x, x);
            float dx = near_x - xz_target.x;
            if(dx * dx + dz * dz > range * range)
                continue;

            const struct nav_chunk *curr_chunk = &priv->chunks[layer]
                [(r / FIELD_RES_R) * priv->width + (c / FIELD_RES_C)];
            if(curr_chunk->islands[r % FIELD_RES_R][c % FIELD_RES_C] != src_iid)
                continue;

            min_dist = dist;
            nearest_pos = (vec2_t){x, z};
        }
    }

    /* If there are absolutely no tiles that are even potentially reachable, return the 
     * target location. The pathing request there will get the entity maximally close */
    if(min_dist == INFINITY) {
        return xz_target;
    }

    return nearest_pos;
}

/* Whether a unit fits on the tile once no other stands there: not on terrain, buildings and
 * static props, nor in a slit between them. */
static bool n_static_passable(const struct nav_chunk *chunk, struct coord tile)
{
    return !n_tile_walled(chunk, tile.r, tile.c) && !N_TileInSlit(chunk, tile.r, tile.c);
}

static bool n_tile_open(const struct nav_chunk *chunk, struct coord tile, bool static_only)
{
    return static_only ? n_static_passable(chunk, tile)
                       : chunk->local_islands[tile.r][tile.c] != ISLAND_NONE;
}

/* The open tile nearest the target: the target itself when it is open, else
 * one of the ring of open tiles a cardinal flood out from it meets first.
 * Among the ring, a tile in the preferred set beats one outside it, and the
 * one nearest the 'near' tile beats the rest, so a target inside a
 * building's footprint resolves to the side of the building the unit
 * stands on. Open means on a local island, or with static_only, merely
 * clear of the ground that never moves.
 */
static bool n_closest_open_tile(const struct nav_private *priv, const struct nav_chunk *chunk,
                                struct tile_desc target, bool static_only,
                                const bool prefer[FIELD_RES_R][FIELD_RES_C],
                                const struct tile_desc *near, struct tile_desc *out)
{
    struct coord tc = (struct coord){target.tile_r, target.tile_c};
    if(n_tile_open(chunk, tc, static_only)) {
        *out = target;
        return true;
    }

    /* The near tile in this chunk's tile frame, which may fall outside it */
    long near_r = 0, near_c = 0;
    if(near) {
        near_r = ((long)near->chunk_r - target.chunk_r) * FIELD_RES_R + near->tile_r;
        near_c = ((long)near->chunk_c - target.chunk_c) * FIELD_RES_C + near->tile_c;
    }

    static const struct coord deltas[4] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
    bool visited[FIELD_RES_R][FIELD_RES_C] = {0};
    struct coord queue[FIELD_RES_R * FIELD_RES_C];
    int depth[FIELD_RES_R * FIELD_RES_C];
    size_t head = 0, tail = 0;
    queue[tail] = tc;
    depth[tail++] = 0;
    visited[tc.r][tc.c] = true;

    bool found = false;
    int ring_depth = 0;
    bool best_pref = false;
    long best_d2 = 0;
    struct coord best = tc;

    while(head < tail) {
        struct coord curr = queue[head];
        int d = depth[head++];
        if(found && d > ring_depth + 2)
            break;

        for(int i = 0; i < 4; i++) {
            struct coord n = (struct coord){curr.r + deltas[i].r, curr.c + deltas[i].c};
            if(n.r < 0 || n.r >= FIELD_RES_R || n.c < 0 || n.c >= FIELD_RES_C)
                continue;
            if(visited[n.r][n.c])
                continue;
            visited[n.r][n.c] = true;
            queue[tail] = n;
            depth[tail++] = d + 1;

            if(!n_tile_open(chunk, n, static_only))
                continue;

            bool pref = prefer ? prefer[n.r][n.c] : false;
            long d2 = near ? (near_r - n.r) * (near_r - n.r) + (near_c - n.c) * (near_c - n.c) : 0;
            if(!found) {
                found = true;
                ring_depth = d + 1;
                best = n;
                best_pref = pref;
                best_d2 = d2;
            }else if((pref && !best_pref) || (pref == best_pref && d2 < best_d2)) {
                best = n;
                best_pref = pref;
                best_d2 = d2;
            }
        }
    }

    if(!found)
        return false;
    *out = target;
    out->tile_r = best.r;
    out->tile_c = best.c;
    return true;
}

static bool n_closest_pathable_tile(const struct nav_private *priv, const struct nav_chunk *chunk,
                                    struct tile_desc target, bool static_only, struct tile_desc *out)
{
    return n_closest_open_tile(priv, chunk, target, static_only, NULL, NULL, out);
}

uint16_t N_ClosestPathableLocalIsland(const struct nav_private *priv, const struct nav_chunk *chunk, 
                                      struct tile_desc target)
{
    struct tile_desc tile;
    if(!n_closest_pathable_tile(priv, chunk, target, false, &tile))
        return ISLAND_NONE;
    return chunk->local_islands[tile.tile_r][tile.tile_c];
}

/* The tiles of a chunk a unit on a tile can reach over the ground that
 * never moves: buildings part them for good, bodies only for a while.
 */
static void n_static_reach(const struct nav_chunk *chunk, struct coord from,
                           bool out_mask[FIELD_RES_R][FIELD_RES_C])
{
    memset(out_mask, 0, sizeof(bool) * FIELD_RES_R * FIELD_RES_C);
    if(!n_static_passable(chunk, from))
        return;

    struct coord queue[FIELD_RES_R * FIELD_RES_C];
    size_t head = 0, tail = 0;
    queue[tail++] = from;
    out_mask[from.r][from.c] = true;

    const struct coord deltas[4] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
    while(head < tail) {
        struct coord curr = queue[head++];
        for(int i = 0; i < 4; i++) {
            struct coord n = (struct coord){curr.r + deltas[i].r, curr.c + deltas[i].c};
            if(n.r < 0 || n.r >= FIELD_RES_R || n.c < 0 || n.c >= FIELD_RES_C)
                continue;
            if(out_mask[n.r][n.c] || !n_static_passable(chunk, n))
                continue;
            out_mask[n.r][n.c] = true;
            queue[tail++] = n;
        }
    }
}

static bool n_statically_joined(const struct nav_chunk *chunk, struct coord a, struct coord b)
{
    bool mask[FIELD_RES_R][FIELD_RES_C];
    n_static_reach(chunk, a, mask);
    return mask[b.r][b.c];
}

/* The island a destination field lookup keys on for a tile: its own, or the
 * nearest pathable one when it lies on blocked ground.
 */
static uint16_t n_lookup_island(const struct nav_private *priv, enum nav_layer layer,
                                struct tile_desc tile)
{
    const struct nav_chunk *chunk =
        &priv->chunks[layer][IDX(tile.chunk_r, priv->width, tile.chunk_c)];
    return N_ClosestPathableLocalIsland(priv, chunk, tile);
}

/* A unit on another island of the destination's chunk that can get no
 * nearer follows the destination field, which the patch carries as far as
 * it goes: the field answers under the unit's island too.
 */
static void n_share_dest_field(struct nav_private *priv, dest_id_t ret, struct coord chunk,
                               uint16_t from_iid, uint16_t to_iid)
{
    ff_id_t id;
    if(from_iid != to_iid
    && N_FC_GetDestFFMapping(priv->fieldcache, ret, chunk, from_iid, &id))
        N_FC_PutDestFFMapping(priv->fieldcache, ret, chunk, to_iid, id);
}

void N_CopyIslandsFieldView(void *nav_private, vec2_t center, vec3_t map_pos, int nrows, int ncols,
                            enum nav_layer layer, uint16_t *out_field)
{
    struct nav_private *priv = (struct nav_private*)nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);
    struct tile_desc center_tile;
    M_Tile_DescForPoint2D(res, map_pos, center, &center_tile);
    uint16_t *rows = out_field;

    for(int r = 0; r < nrows; r++) {
    for(int c = 0; c < ncols; c++) {

        int dr = (nrows / 2) - r;
        int dc = (ncols / 2) - c;

        struct tile_desc curr = center_tile;
        bool exists = M_Tile_RelativeDesc(res, &curr, dc, dr);
        if(!exists) {
            rows[IDX(r, ncols, c)] = ISLAND_NONE;
            continue;
        }

        struct nav_chunk *chunk
            = &priv->chunks[layer][IDX(curr.chunk_r, priv->width, curr.chunk_c)];
        rows[IDX(r, ncols, c)] = chunk->islands[curr.tile_r][curr.tile_c];
    }}
}

/* Whether every body on the tile belongs to one of the 'enemies' factions. */
static bool n_tile_enemies_only(const struct nav_chunk *chunk, int r, int c, uint16_t enemies)
{
    for(int i = 0; i < MAX_FACTIONS; i++) {
        if(chunk->factions[i][r][c] && !(enemies & (0x1 << i)))
            return false;
    }
    return true;
}

void N_CopyBlockedFieldView(void *nav_private, vec2_t center, vec3_t map_pos, int nrows, int ncols,
                            enum nav_layer layer, bool with_reserved, uint16_t enemies,
                            uint8_t *out_field)
{
    struct nav_private *priv = (struct nav_private*)nav_private;
    struct map_resolution res;
    N_GetResolution(priv, &res);
    struct tile_desc center_tile;
    M_Tile_DescForPoint2D(res, map_pos, center, &center_tile);

    for(int r = 0; r < nrows; r++) {
    for(int c = 0; c < ncols; c++) {

        int dr = (nrows / 2) - r;
        int dc = (ncols / 2) - c;

        struct tile_desc curr = center_tile;
        bool exists = M_Tile_RelativeDesc(res, &curr, dc, dr);
        if(!exists) {
            out_field[IDX(r, ncols, c)] = 1;
            continue;
        }

        const struct nav_chunk *chunk
            = &priv->chunks[layer][IDX(curr.chunk_r, priv->width, curr.chunk_c)];
        out_field[IDX(r, ncols, c)] =
            (chunk->cost_base[curr.tile_r][curr.tile_c] == COST_IMPASSABLE)
         || (chunk->blockers[curr.tile_r][curr.tile_c] > 0
             && !n_tile_enemies_only(chunk, curr.tile_r, curr.tile_c, enemies))
         || (with_reserved && chunk->reserved[curr.tile_r][curr.tile_c] > 0);
    }}
}

size_t N_DeepCopySize(void *nav_private)
{
    struct nav_private *priv = (struct nav_private*)nav_private;
    size_t ret = sizeof(struct nav_private);

    for(int i = 0; i < NAV_LAYER_MAX; i++) {
        ret += (priv->width * priv->height * sizeof(struct nav_chunk));
    }
    return ret;
}

/* A clone is only ever read for tile passability, occupancy and island
 * membership, so the two bulk fields are skipped: portal_travel_costs (512KB)
 * serves the portal graph search and factions (60KB) the enemy-aware floods,
 * and neither runs against a clone. The blocker refcount update still writes
 * factions, but nothing reads it back out of a clone.
 */
static void n_clone_chunk(struct nav_chunk *dst, const struct nav_chunk *src)
{
    const struct{ size_t off, len; } ranges[] = {
        {0, offsetof(struct nav_chunk, portal_travel_costs)},
        {offsetof(struct nav_chunk, blockers),
         offsetof(struct nav_chunk, factions) - offsetof(struct nav_chunk, blockers)},
        {offsetof(struct nav_chunk, islands),
         sizeof(struct nav_chunk) - offsetof(struct nav_chunk, islands)},
    };

    for(int i = 0; i < ARR_SIZE(ranges); i++)
        memcpy((char*)dst + ranges[i].off, (const char*)src + ranges[i].off, ranges[i].len);
}

void N_CloneCtx(void *nav_private, void *out, const enum nav_layer *layers,
                size_t nlayers, struct nav_window window)
{
    PERF_ENTER();

    struct nav_private *from = (struct nav_private*)nav_private;
    struct nav_private *to = (struct nav_private*)out;

    *to = *from;
    to->cow = NULL;
    to->layer_mask = 0;
    for(int i = 0; i < nlayers; i++)
        to->layer_mask |= (1u << layers[i]);

    window.min_r = MAX(window.min_r, 0);
    window.min_c = MAX(window.min_c, 0);
    window.max_r = MIN(window.max_r, (int)from->height - 1);
    window.max_c = MIN(window.max_c, (int)from->width - 1);
    to->window = window;

    /* The chunk arrays are one contiguous block laid out right after the
     * descriptor. Every layer is given its window into it so that writes to an
     * uncopied layer still land inside the clone, but only the requested
     * layers are populated. */
    struct nav_chunk *chunkmem = (struct nav_chunk*)(to + 1);
    size_t chunks_per_layer = from->width * from->height;

    for(int i = 0; i < NAV_LAYER_MAX; i++) {
        to->chunks[i] = chunkmem + i * chunks_per_layer;
        to->island_groups[i] = NULL;
    }

    for(int i = 0; i < nlayers; i++) {
        enum nav_layer layer = layers[i];
        for(int r = window.min_r; r <= window.max_r; r++) {
        for(int c = window.min_c; c <= window.max_c; c++) {
            size_t idx = IDX(r, from->width, c);
            n_clone_chunk(&to->chunks[layer][idx], &from->chunks[layer][idx]);
        }}
    }

    /* The field cache is a shared singleton; the shallow copy above carried its
     * pointer over. */
    for(int i = 0; i < NAV_LAYER_MAX; i++)
        to->dirty_chunks[i] = kh_copy(coord, from->dirty_chunks[i]);
    to->road_dirty = kh_copy(coord, from->road_dirty);
    to->soft_refs = kh_copy(softref, from->soft_refs);

    PERF_RETURN_VOID();
}

void N_FC_ClearStatsAt(void *nav_private)
{
    assert(nav_private);
    struct nav_private *priv = (struct nav_private*)nav_private;
    N_FC_ClearStats(priv->fieldcache);
}

void N_FC_GetStatsAt(void *nav_private, struct fc_stats *out_stats)
{
    assert(nav_private);
    struct nav_private *priv = (struct nav_private*)nav_private;
    N_FC_GetStats(priv->fieldcache, out_stats);
}

void N_FC_AddFlowSamplesAt(void *nav_private, unsigned query, unsigned hit)
{
    assert(nav_private);
    struct nav_private *priv = (struct nav_private*)nav_private;
    N_FC_AddFlowSamples(priv->fieldcache, query, hit);
}

void N_FC_AddLosSamplesAt(void *nav_private, unsigned query, unsigned hit)
{
    assert(nav_private);
    struct nav_private *priv = (struct nav_private*)nav_private;
    N_FC_AddLosSamples(priv->fieldcache, query, hit);
}

void N_FC_ClearAllAt(void *nav_private)
{
    assert(nav_private);
    struct nav_private *priv = (struct nav_private*)nav_private;
    N_FC_ClearAll(priv->fieldcache);
}

