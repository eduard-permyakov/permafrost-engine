/*
 *  This file is part of Permafrost Engine.
 *  Copyright (C) 2026 Eduard Permyakov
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

#define MEM_FILE_SYS MEM_SYS_GAME
#define MEM_FILE_SUB MEM_SUB_GAME_DISTRICT

#include "district.h"
#include "../main.h"
#include "public/game.h"
#include "game_private.h"
#include "position.h"
#include "../event/public/event.h"
#include "../entity.h"
#include "../render/public/render.h"
#include "../render/public/render_ctrl.h"
#include "../phys/public/collision.h"
#include "../sched/public/sched.h"
#include "../map/public/map.h"
#include "../map/public/tile.h"
#include "../lib/public/pqueue.h"
#include "../lib/public/stalloc.h"
#include "../lib/public/vec.h"

#include <assert.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_GAME, MEM_SUB_GAME_DISTRICT)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_GAME, MEM_SUB_GAME_DISTRICT)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_GAME, MEM_SUB_GAME_DISTRICT)

/* A district cell is 4x4 map tiles */
#define CELL_SIZE           (32.0f)
/* As fine as the navigation's own tiles */
#define POINTS              (8)
#define POINT_SIZE          (CELL_SIZE / POINTS)
#define CELL_POINTS         (POINTS * POINTS)
/* Walkable ground of fewer points than this with no way out, such as between
 * a few rocks, is as good as shut
 */
#define MIN_OPEN_POINTS     (CELL_POINTS)
#define DIAGONAL            (1.41421356f)
#define UNREACHED           (1e30f)
/* Floods wait this long after a change, so that a burst of them is one */
#define DEBOUNCE_TICKS      (20)
#define MAX_SEED_CLUSTERS   (1024)
#define TILES_PER_CELL      (4)
/* Lifted this far over the ground, so as not to fight it */
#define OVERLAY_LIFT        (0.1f)
#define MESH_DISTRICTS      (0)
#define MESH_PREVIEW        (1)
/* A shade of each cell the scripts set, such as the land's fertility */
#define MESH_LENS           (2)
#define MESH_FOCUS          (3)
/* Every district's edge, drawn while the districts are not shown whole */
#define MESH_BORDERS        (4)
/* The solid line along a district's edge: how wide, how opaque, and how far
 * over the tint beneath it */
#define BORDER_LINE_WIDTH   (0.9f)
#define BORDER_LINE_ALPHA   (0.9f)
#define BORDER_LINE_LIFT    (0.05f)
/* How far from a corner of the edge the line leaves it to turn, and in how many pieces */
#define BORDER_ROUND        (2.0f)
#define BORDER_TURN_SEGS    (4)
/* The rows of tiles the workers lay out at a time */
#define BORDER_ROWS_CHUNK   (16)
/* The district shown alone: its tint, and how far it lies over every district's edge */
#define FOCUS_FILL_ALPHA    (0.15f)
#define FOCUS_LIFT          (0.1f)
/* The district's tint at its edge, and over how many tiles it fades out inwards */
#define LENS_FILL_ALPHA     (0.25f)
#define BORDER_FADE_ALPHA   (0.4f)
#define BORDER_FADE_TILES   (3.0f)
/* On open level ground, how many times the edge's corners are drawn towards
 * their neighbours along it, and how far from its own place one may end up */
/* The reach of a hub whose building set none */
#define DEFAULT_REACH       (480.0f)
#define FOCUS_BORDER_RGB    {0.78f, 0.15f, 0.18f}
#define HUB_TYPE            "hub"
#define ARR_SIZE(a)         (sizeof(a)/sizeof((a)[0]))
#define MAX(a, b)           ((a) > (b) ? (a) : (b))
#define MIN(a, b)           ((a) < (b) ? (a) : (b))

enum{
    LAYER_GROUND = 0,
    LAYER_WATER,
    NUM_LAYERS
};

struct region_link{
    int   to;
    /* In cells, from middle to middle */
    float len;
};

/* A layer of the map as the districts spread over it. A cell of it falls into
 * regions, each a piece of ground one can walk about in without leaving the
 * cell, so that the two sides of a cliff that runs through it are two. Level
 * ground that is shut, as under a rock, is of the region it lies against, or
 * one of its own which a district takes up but does not get across.
 */
struct district_ground{
    vec3_t              map_pos;
    int                 rows, cols;     /* in cells */
    int                 nregions;
    int                *region;         /* per point, a few to a cell's side: or -1 */
    int                *main;           /* per cell: the one of the most ground, or -1 */
    int                *cell;           /* per region */
    bool               *open;           /* per region: whether one can walk on it and across */
    int                *first_link;     /* per region, and one past the last */
    struct region_link *links;
};

enum{
    POINT_NONE = 0,
    POINT_OPEN,
    POINT_SHUT,
};

struct ground_build{
    const struct map      *map;
    enum nav_layer         layer;
    struct map_resolution  res;
    struct district_ground *out;
    uint8_t               *kind;    /* per point */
};

struct field{
    /* Per region of the layer's ground: the cluster whose hub reaches it first,
     * as a share of each hub's own reach, and how far it is from it by path */
    int   *owner;
    float *cost;
    /* That share: a region further than its hub's reach is no district's */
    float *norm;
};

struct cell_node{
    int   idx;
    float cost;
};

/* A tile of the map as the districts' borders see it */
struct border_tile{
    struct tile_desc desc;
    struct tile     *tile;
    /* Ground: not a cliff's face, and no water but what one can wade */
    bool             valid;
};

/* How a mesh of the districts' edges is drawn: each in its own colour, or all
 * in the 'line' and 'tint' ones where given, with the tint fading inwards, or
 * an even one where 'fill' is not below zero. With 'only', one alone.
 */
struct border_style{
    int           only;
    float         fill;
    float         lift;
    const vec3_t *line;
    const vec3_t *tint;
};

/* A part of the map's tiles, up to but not with the ends */
struct tile_rect{
    int r0, r1;
    int c0, c1;
};

struct district{
    int cluster;
    int slot;
};

PQUEUE_TYPE(cell, struct cell_node)
PQUEUE_IMPL(static, cell, struct cell_node)

VEC_TYPE(overlay, struct overlay_vert)
VEC_IMPL(static inline, overlay, struct overlay_vert)

VEC_TYPE(link, struct region_link)
VEC_IMPL(static inline, link, struct region_link)

VEC_TYPE(num, int)
VEC_IMPL(static inline, num, int)

static void on_cluster_changed(void *user, void *event);
static void on_20hz_tick(void *user, void *event);
static void on_render_3d(void *user, void *event);
static void preview_flood(void);
static int  compare_ids(const void *a, const void *b);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static const struct map *s_map;
static vec3_t            s_map_pos;
static struct map_resolution s_res;
static int               s_rows, s_cols;
/* Per layer, made over when the scene's navigation is baked */
static struct district_ground s_ground[NUM_LAYERS];
static bool              s_ground_dirty;
static uint64_t          s_ground_gen;
/* The map's tiles row by row, read when a mesh first needs them */
static struct border_tile *s_border_tiles;
static bool             *s_road;
static struct field      s_fields[MAX_FACTIONS][NUM_LAYERS];
/* Per faction, the land its hubs and the hubs it is building hold, which no
 * other hub may be raised on and its other buildings must stand on */
static struct field      s_claims[MAX_FACTIONS];
/* The claims of every faction together, which a hub being placed is weighed
 * against */
static struct field      s_all_claims;
/* Whether buildings may only be placed as the claims allow */
static bool              s_rules;
static float             s_preview_reach;
/* Bumped whenever the fields change, so that a copy knows to refresh */
static uint64_t          s_fields_gen;
static bool              s_dirty;
static int               s_dirty_ticks;
static size_t            s_nroads;
static bool              s_show;
static bool              s_show_borders = true;
/* The district shown alone, or 0 */
static int               s_focus;
/* RGBA per cell, as the scripts set it; a cell with no alpha is not shaded */
static uint8_t          *s_lens;
static bool              s_show_lens;
static bool              s_lens_ready;
/* The regions of the ground a hub placed at the preview position would take over */
static bool              s_preview_on;
static int               s_preview_faction;
static vec2_t            s_preview_pos;
static bool             *s_preview_taken;
static bool             *s_preview_prev;
/* The overlay meshes to build again before they are next drawn, and the
 * player factions they were built for */
static bool              s_mesh_dirty[MAP_OVERLAY_MESHES];
static uint16_t          s_mesh_factions[MAP_OVERLAY_MESHES];
/* The ground owners by faction and the districts' palette slots the meshes
 * were last marked to be built from */
static uint8_t          *s_mesh_inputs;
static size_t            s_mesh_inputs_size;
/* Hues far enough apart that no two read as shades of one colour, the most
 * distinct first */
static const float       s_palette[] = {0.0f, 130.0f, 230.0f, 60.0f, 305.0f,
                                        180.0f, 30.0f, 270.0f, 90.0f, 340.0f};
/* The eight ways to the points and cells about one, the straight ones first */
static const int s_dr[8] = {-1, 1, 0, 0, -1, -1, 1, 1};
static const int s_dc[8] = {0, 0, -1, 1, -1, 1, -1, 1};
/* The districts with cells in a field, by id, each with its palette slot */
static struct district   s_districts[MAX_SEED_CLUSTERS];
static size_t            s_ndistricts;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static vec2_t cell_center(int r, int c)
{
    return (vec2_t){
        s_map_pos.x - (c + 0.5f) * CELL_SIZE,
        s_map_pos.z + (r + 0.5f) * CELL_SIZE
    };
}

static bool cell_for_pos(vec2_t pos, int *out_r, int *out_c)
{
    int c = (int)floorf((s_map_pos.x - pos.x) / CELL_SIZE);
    int r = (int)floorf((pos.z - s_map_pos.z) / CELL_SIZE);
    if(r < 0 || r >= s_rows || c < 0 || c >= s_cols)
        return false;
    *out_r = r;
    *out_c = c;
    return true;
}

/* Whether the tile is a cliff's face: no ground of the layer's, but for what
 * can be walked at the foot or the top of it
 */
static bool ground_steep(const struct tile *tile)
{
    return (tile->type != TILETYPE_FLAT && tile->ramp_height > 1);
}

static void ground_free(struct district_ground *ground)
{
    PF_FREE(ground->region);
    PF_FREE(ground->main);
    PF_FREE(ground->cell);
    PF_FREE(ground->open);
    PF_FREE(ground->first_link);
    PF_FREE(ground->links);
    memset(ground, 0, sizeof(*ground));
}

static vec2_t point_center(const struct district_ground *g, int pr, int pc)
{
    return (vec2_t){
        g->map_pos.x - (pc + 0.5f) * POINT_SIZE,
        g->map_pos.z + (pr + 0.5f) * POINT_SIZE
    };
}

static int point_idx(const struct district_ground *g, int pr, int pc)
{
    return pr * g->cols * POINTS + pc;
}

static uint8_t point_kind(const struct ground_build *b, vec2_t pos)
{
    if(M_NavPositionPathable(b->map, b->layer, pos))
        return POINT_OPEN;
    struct tile_desc desc;
    struct tile *tile;
    if(b->layer != NAV_LAYER_GROUND_1X1
    || !M_Tile_DescForPoint2D(b->res, b->out->map_pos, pos, &desc)
    || !M_TileForDesc(b->map, desc, &tile)
    || tile->base_height < 0
    || ground_steep(tile))
        return POINT_NONE;
    return POINT_SHUT;
}

/* Whether the ground is at one height where two points side by side meet */
static bool points_level(const struct ground_build *b, int ar, int ac, int br, int bc)
{
    vec2_t p = point_center(b->out, ar, ac), q = point_center(b->out, br, bc);
    vec2_t mid = (vec2_t){(p.x + q.x) * 0.5f, (p.z + q.z) * 0.5f};
    vec2_t dir = (vec2_t){(q.x - p.x) / POINT_SIZE, (q.z - p.z) / POINT_SIZE};
    float hp = M_HeightAtPoint(b->map, (vec2_t){mid.x - dir.x * 0.5f, mid.z - dir.z * 0.5f});
    float hq = M_HeightAtPoint(b->map, (vec2_t){mid.x + dir.x * 0.5f, mid.z + dir.z * 0.5f});
    return (fabsf(hp - hq) < Y_COORDS_PER_TILE * 0.5f);
}

/* Spreads the regions of the queued points over the cell's points of a kind
 * that have none yet. Returns how many it took.
 */
static int cell_spread(const struct ground_build *b, int r, int c, uint8_t kind, int queue[], int tail)
{
    struct district_ground *g = b->out;
    const int pcols = g->cols * POINTS;
    int head = 0;
    const int start = tail;

    while(head < tail) {
        int pr = queue[head] / pcols, pc = queue[head] % pcols;
        head++;
        for(int k = 0; k < 4; k++) {
            int nr = pr + s_dr[k], nc = pc + s_dc[k];
            if(nr < r * POINTS || nr >= (r + 1) * POINTS || nc < c * POINTS || nc >= (c + 1) * POINTS)
                continue;
            int n = point_idx(g, nr, nc);
            if(g->region[n] >= 0 || b->kind[n] != kind)
                continue;
            if(kind == POINT_SHUT && !points_level(b, pr, pc, nr, nc))
                continue;
            g->region[n] = g->region[point_idx(g, pr, pc)];
            queue[tail++] = n;
        }
    }
    return tail - start;
}

/* Parts a cell into its regions: what can be walked first, then the shut
 * ground about each, then what shut ground is left
 */
static bool cell_regions(const struct ground_build *b, int r, int c, vec_num_t *sizes)
{
    struct district_ground *g = b->out;
    int queue[CELL_POINTS];
    const int first = vec_size(sizes);

    for(int kind = POINT_OPEN; kind <= POINT_SHUT; kind++) {
        for(int i = 0; i < CELL_POINTS; i++) {
            int p = point_idx(g, r * POINTS + i / POINTS, c * POINTS + i % POINTS);
            if(b->kind[p] != kind || g->region[p] >= 0)
                continue;
            g->region[p] = vec_size(sizes);
            queue[0] = p;
            int size = 1 + cell_spread(b, r, c, kind, queue, 1);
            /* Shut regions count for nothing beside open ones */
            if(!vec_num_push(sizes, (kind == POINT_OPEN) ? size : -1))
                return false;
        }
        if(kind == POINT_SHUT)
            break;
        int nqueued = 0;
        for(int i = 0; i < CELL_POINTS; i++) {
            int p = point_idx(g, r * POINTS + i / POINTS, c * POINTS + i % POINTS);
            if(g->region[p] >= 0) {
                queue[nqueued++] = p;
            }
        }
        cell_spread(b, r, c, POINT_SHUT, queue, nqueued);
    }

    int best = -1;
    for(int i = first; i < vec_size(sizes); i++) {
        if(best < 0 || vec_AT(sizes, i) > vec_AT(sizes, best)) {
            best = i;
        }
    }
    g->main[r * g->cols + c] = best;
    return true;
}

static bool link_add(vec_link_t *links, int first, int to, float len)
{
    for(int i = first; i < vec_size(links); i++) {
        if(vec_AT(links, i).to == to)
            return true;
    }
    return vec_link_push(links, (struct region_link){to, len});
}

static bool linked(const struct ground_build *b, int from, int to)
{
    const struct district_ground *g = b->out;
    for(int i = g->first_link[from]; i < g->first_link[from + 1]; i++) {
        if(g->links[i].to == to)
            return true;
    }
    return false;
}

/* The links of a region to those beside it in its cell and the four about it:
 * to open ones where one can walk over, and with 'shut' to shut ones it is
 * level with
 */
static bool region_sides(const struct ground_build *b, int region, bool shut, vec_link_t *links)
{
    const struct district_ground *g = b->out;
    const int prows = g->rows * POINTS, pcols = g->cols * POINTS;
    const int r = g->cell[region] / g->cols, c = g->cell[region] % g->cols;
    const int first = vec_size(links);

    for(int k = 0; k < 4; k++) {
        for(int i = 0; i < CELL_POINTS; i++) {
            int pr = r * POINTS + i / POINTS, pc = c * POINTS + i % POINTS;
            int nr = pr + s_dr[k], nc = pc + s_dc[k];
            int p = point_idx(g, pr, pc);
            if(g->region[p] != region || nr < 0 || nr >= prows || nc < 0 || nc >= pcols)
                continue;
            int n = point_idx(g, nr, nc);
            int to = g->region[n];
            if(to < 0 || to == region)
                continue;
            bool walks = (b->kind[p] == POINT_OPEN && b->kind[n] == POINT_OPEN);
            if(!walks && !(shut && !g->open[to] && points_level(b, pr, pc, nr, nc)))
                continue;
            if(!link_add(links, first, to, (g->cell[to] == g->cell[region]) ? 0.5f : 1.0f))
                return false;
        }
    }
    return true;
}

/* A region of the cell that can be walked to from 'from' and on to 'to' */
static bool passes_through(const struct ground_build *b, int cell, int from, int to)
{
    const struct district_ground *g = b->out;
    for(int i = g->first_link[from]; i < g->first_link[from + 1]; i++) {
        int mid = g->links[i].to;
        if(g->cell[mid] == cell && g->open[mid] && linked(b, mid, to))
            return true;
    }
    return false;
}

/* Links to the regions of the cells at the corners, where one can walk there
 * through both cells between
 */
static bool region_corners(const struct ground_build *b, int region, vec_link_t *links)
{
    const struct district_ground *g = b->out;
    const int r = g->cell[region] / g->cols, c = g->cell[region] % g->cols;
    const int first = vec_size(links);

    for(int k = 4; k < 8; k++) {
        int nr = r + s_dr[k], nc = c + s_dc[k];
        if(nr < 0 || nr >= g->rows || nc < 0 || nc >= g->cols)
            continue;
        const int side = r * g->cols + nc;
        for(int i = g->first_link[region]; i < g->first_link[region + 1]; i++) {
            int mid = g->links[i].to;
            if(g->cell[mid] != side || !g->open[mid])
                continue;
            for(int j = g->first_link[mid]; j < g->first_link[mid + 1]; j++) {
                int to = g->links[j].to;
                if(g->cell[to] != nr * g->cols + nc || !g->open[to])
                    continue;
                if(!passes_through(b, nr * g->cols + c, region, to))
                    continue;
                if(!link_add(links, first, to, DIAGONAL))
                    return false;
            }
        }
    }
    return true;
}

/* Makes each region's links over into 'out->links', with 'corners' those to
 * the corners after the ones that are there
 */
static bool links_build(struct ground_build *b, bool shut, bool corners)
{
    struct district_ground *g = b->out;
    int *first = PF_MALLOC((g->nregions + 1) * sizeof(int));
    vec_link_t links;
    vec_link_init(&links);
    bool ok = (first != NULL);

    for(int i = 0; ok && i < g->nregions; i++) {
        first[i] = vec_size(&links);
        if(!corners) {
            ok = region_sides(b, i, shut, &links);
            continue;
        }
        for(int j = g->first_link[i]; ok && j < g->first_link[i + 1]; j++) {
            ok = vec_link_push(&links, g->links[j]);
        }
        ok = ok && (!g->open[i] || region_corners(b, i, &links));
    }
    struct region_link *copy = ok ? PF_MALLOC((vec_size(&links) + 1) * sizeof(struct region_link)) : NULL;
    if(!copy) {
        PF_FREE(first);
        vec_link_destroy(&links);
        return false;
    }
    first[g->nregions] = vec_size(&links);
    if(vec_size(&links) > 0) {
        memcpy(copy, links.array, vec_size(&links) * sizeof(struct region_link));
    }
    vec_link_destroy(&links);
    PF_FREE(g->first_link);
    PF_FREE(g->links);
    g->first_link = first;
    g->links = copy;
    return true;
}

/* Shuts the regions that make up a piece of open ground too small to count */
static bool shut_pockets(struct ground_build *b, const vec_num_t *sizes)
{
    struct district_ground *g = b->out;
    bool *seen = PF_CALLOC(g->nregions + 1, sizeof(bool));
    int *queue = PF_MALLOC((g->nregions + 1) * sizeof(int));
    bool ok = (seen && queue);

    for(int i = 0; ok && i < g->nregions; i++) {
        if(seen[i] || !g->open[i])
            continue;
        int head = 0, tail = 0, size = 0;
        queue[tail++] = i;
        seen[i] = true;
        while(head < tail) {
            int curr = queue[head++];
            size += vec_AT(sizes, curr);
            for(int j = g->first_link[curr]; j < g->first_link[curr + 1]; j++) {
                int to = g->links[j].to;
                if(!seen[to]) {
                    seen[to] = true;
                    queue[tail++] = to;
                }
            }
        }
        for(int j = 0; size < MIN_OPEN_POINTS && j < tail; j++) {
            g->open[queue[j]] = false;
        }
    }
    PF_FREE(seen);
    PF_FREE(queue);
    return ok;
}

static bool ground_make(struct district_ground *out, const struct map *map, enum nav_layer layer)
{
    struct ground_build b = (struct ground_build){.map = map, .layer = layer, .out = out};
    M_GetResolution(map, &b.res);

    memset(out, 0, sizeof(*out));
    out->map_pos = M_GetPos(map);
    out->cols = (int)ceilf(b.res.chunk_w * b.res.field_w / CELL_SIZE);
    out->rows = (int)ceilf(b.res.chunk_h * b.res.field_h / CELL_SIZE);
    const size_t ncells = (size_t)out->rows * out->cols;
    const size_t npoints = ncells * CELL_POINTS;

    vec_num_t sizes;
    vec_num_init(&sizes);
    b.kind = PF_MALLOC(npoints);
    out->region = PF_MALLOC(npoints * sizeof(int));
    out->main = PF_MALLOC(ncells * sizeof(int));
    bool ok = (b.kind && out->region && out->main);

    for(int i = 0; ok && i < npoints; i++) {
        const int pcols = out->cols * POINTS;
        b.kind[i] = point_kind(&b, point_center(out, i / pcols, i % pcols));
        out->region[i] = -1;
    }
    for(int i = 0; ok && i < ncells; i++) {
        ok = cell_regions(&b, i / out->cols, i % out->cols, &sizes);
    }
    if(ok) {
        out->nregions = vec_size(&sizes);
        out->cell = PF_MALLOC((out->nregions + 1) * sizeof(int));
        out->open = PF_MALLOC((out->nregions + 1) * sizeof(bool));
        ok = (out->cell && out->open);
    }
    for(int i = 0; ok && i < npoints; i++) {
        const int pcols = out->cols * POINTS;
        int region = out->region[i];
        if(region >= 0) {
            out->cell[region] = (i / pcols / POINTS) * out->cols + (i % pcols) / POINTS;
            out->open[region] = (vec_AT(&sizes, region) > 0);
        }
    }
    ok = ok && links_build(&b, false, false)
            && shut_pockets(&b, &sizes)
            && links_build(&b, true, false)
            && links_build(&b, true, true);

    PF_FREE(b.kind);
    vec_num_destroy(&sizes);
    if(!ok) {
        ground_free(out);
    }
    return ok;
}

/* Copies what ground_at needs, and no more */
static bool ground_copy_places(struct district_ground *dst, const struct district_ground *src)
{
    ground_free(dst);
    if(!src->region)
        return false;
    const size_t ncells = (size_t)src->rows * src->cols;
    dst->region = PF_MALLOC(ncells * CELL_POINTS * sizeof(int));
    dst->main = PF_MALLOC(ncells * sizeof(int));
    if(!dst->region || !dst->main) {
        ground_free(dst);
        return false;
    }
    memcpy(dst->region, src->region, ncells * CELL_POINTS * sizeof(int));
    memcpy(dst->main, src->main, ncells * sizeof(int));
    dst->map_pos = src->map_pos;
    dst->rows = src->rows;
    dst->cols = src->cols;
    dst->nregions = src->nregions;
    return true;
}

/* The region right at the position, or -1 where there is none: out on the
 * water, for the layer of the ground
 */
static int ground_exact(const struct district_ground *ground, vec2_t pos)
{
    int pc = (int)floorf((ground->map_pos.x - pos.x) / POINT_SIZE);
    int pr = (int)floorf((pos.z - ground->map_pos.z) / POINT_SIZE);
    if(pr < 0 || pr >= ground->rows * POINTS || pc < 0 || pc >= ground->cols * POINTS)
        return -1;
    return ground->region[point_idx(ground, pr, pc)];
}

/* The same, with the cell's main one where there is none */
static int ground_at(const struct district_ground *ground, vec2_t pos)
{
    int ret = ground_exact(ground, pos);
    int c = (int)floorf((ground->map_pos.x - pos.x) / CELL_SIZE);
    int r = (int)floorf((pos.z - ground->map_pos.z) / CELL_SIZE);
    if(ret >= 0 || r < 0 || r >= ground->rows || c < 0 || c >= ground->cols)
        return ret;
    return ground->main[r * ground->cols + c];
}

static int layer_for_entity(uint32_t uid)
{
    return (G_FlagsGet(uid) & ENTITY_FLAG_WATER) && !(G_FlagsGet(uid) & ENTITY_FLAG_BUILDING)
        ? LAYER_WATER : LAYER_GROUND;
}

static void field_free(struct field *f)
{
    PF_FREE(f->owner);
    PF_FREE(f->cost);
    PF_FREE(f->norm);
    f->owner = NULL;
    f->cost = NULL;
    f->norm = NULL;
}

static void fields_free(void)
{
    for(int fac = 0; fac < MAX_FACTIONS; fac++) {
        for(int layer = 0; layer < NUM_LAYERS; layer++) {
            field_free(&s_fields[fac][layer]);
        }
        field_free(&s_claims[fac]);
    }
    field_free(&s_all_claims);
}

static bool field_alloc(struct field *f, size_t nregions)
{
    if(f->owner)
        return true;
    f->owner = PF_CALLOC(nregions, sizeof(int));
    f->cost = PF_MALLOC(nregions * sizeof(float));
    f->norm = PF_MALLOC(nregions * sizeof(float));
    return (f->owner && f->cost && f->norm);
}

/* The fields are laid out by the regions, so they go with the old ones */
static bool update_ground(void)
{
    if(!s_ground_dirty)
        return true;
    fields_free();
    PF_FREE(s_border_tiles);
    s_border_tiles = NULL;
    for(int layer = 0; layer < NUM_LAYERS; layer++) {
        ground_free(&s_ground[layer]);
    }
    PF_FREE(s_preview_taken);
    PF_FREE(s_preview_prev);
    s_preview_taken = NULL;
    s_preview_prev = NULL;

    if(!ground_make(&s_ground[LAYER_GROUND], s_map, NAV_LAYER_GROUND_1X1)
    || !ground_make(&s_ground[LAYER_WATER], s_map, NAV_LAYER_WATER_1X1))
        return false;
    s_preview_taken = PF_CALLOC(s_ground[LAYER_GROUND].nregions + 1, sizeof(bool));
    s_preview_prev = PF_CALLOC(s_ground[LAYER_GROUND].nregions + 1, sizeof(bool));
    if(!s_preview_taken || !s_preview_prev)
        return false;
    s_ground_dirty = false;
    s_ground_gen++;
    return true;
}

static void update_roads(void)
{
    for(int r = 0; r < s_rows; r++) {
    for(int c = 0; c < s_cols; c++) {
        struct road_desc rd;
        uint8_t links = 0;
        s_road[r * s_cols + c] = G_Roads_DescForPoint(cell_center(r, c), &rd) && G_Roads_Get(rd, &links);
    }}
}

/* A district is as far as its workers walk in a while, so a road takes it
 * only as much further as they go faster on it */
static float step_cost(int layer, int from, const struct region_link *link)
{
    const int *cell = s_ground[layer].cell;
    float base = link->len;
    if(layer == LAYER_GROUND && s_road[cell[from]] && s_road[cell[link->to]]) {
        base /= G_Roads_SpeedBonus(false);
    }
    return base * CELL_SIZE;
}

/* Expands a Dijkstra flood from the regions already queued, by each one's
 * share of its hub's reach, so that a region goes to the hub that reaches it
 * with the least of its own reach spent, and none past a whole one. With
 * 'better_than', a region is only taken where the flood beats that share, and
 * 'out_taken' marks it. */
static void flood(int layer, float *cost, float *norm, float *reach, int *owner, pq_cell_t *pq,
                  const float *better_than, bool *out_taken)
{
    const struct district_ground *ground = &s_ground[layer];

    while(pq_size(pq)) {

        struct cell_node node;
        pq_cell_pop(pq, &node);
        if(node.cost > norm[node.idx])
            continue;

        for(int i = ground->first_link[node.idx]; i < ground->first_link[node.idx + 1]; i++) {
            const struct region_link *link = &ground->links[i];
            const int nidx = link->to;
            float step = step_cost(layer, node.idx, link);
            float nnorm = node.cost + step / reach[node.idx];
            if(nnorm > 1.0f || nnorm >= norm[nidx])
                continue;
            if(better_than && nnorm >= better_than[nidx])
                continue;
            norm[nidx] = nnorm;
            cost[nidx] = cost[node.idx] + step;
            reach[nidx] = reach[node.idx];
            if(owner) {
                owner[nidx] = owner[node.idx];
            }
            if(out_taken) {
                out_taken[nidx] = true;
            }
            pq_cell_push(pq, nnorm, (struct cell_node){nidx, nnorm});
        }
    }
}

struct seeding{
    float     *cost;
    float     *norm;
    float     *reach;
    int       *owner;
    pq_cell_t *pq;
};

static void seed_region(int idx, float at, int cluster, float reach, const struct seeding *sd)
{
    float n = at / reach;
    if(n >= sd->norm[idx] || n > 1.0f)
        return;
    sd->cost[idx] = at;
    sd->norm[idx] = n;
    sd->reach[idx] = reach;
    if(sd->owner) {
        sd->owner[idx] = cluster;
    }
    pq_cell_push(sd->pq, n, (struct cell_node){idx, n});
}

/* A hub reaches as far from its walls as any other, so the ground under its
 * whole footprint starts the flood. False when none of it is open. */
static bool seed_footprint(int layer, uint32_t uid, int cluster, float reach, const struct seeding *sd)
{
    const struct district_ground *ground = &s_ground[layer];
    struct obb obb;
    Entity_CurrentOBB(uid, &obb, true);

    float extent_x = 0.0f, extent_z = 0.0f;
    for(int i = 0; i < 3; i++) {
        extent_x += fabsf(obb.axes[i].x) * obb.half_lengths[i];
        extent_z += fabsf(obb.axes[i].z) * obb.half_lengths[i];
    }
    int c_min = MAX((int)floorf((s_map_pos.x - (obb.center.x + extent_x)) / CELL_SIZE), 0);
    int c_max = MIN((int)floorf((s_map_pos.x - (obb.center.x - extent_x)) / CELL_SIZE), s_cols - 1);
    int r_min = MAX((int)floorf(((obb.center.z - extent_z) - s_map_pos.z) / CELL_SIZE), 0);
    int r_max = MIN((int)floorf(((obb.center.z + extent_z) - s_map_pos.z) / CELL_SIZE), s_rows - 1);

    bool seeded = false;
    for(int r = r_min; r <= r_max; r++) {
    for(int c = c_min; c <= c_max; c++) {
        vec2_t center = cell_center(r, c);
        int region = ground_exact(ground, center);
        if(region < 0 || !ground->open[region])
            continue;
        if(!C_PointInsideOBB((vec3_t){center.x, obb.center.y, center.z}, obb))
            continue;
        seed_region(region, 0.0f, cluster, reach, sd);
        seeded = true;
    }}
    return seeded;
}

static void seed(int layer, uint32_t uid, int cluster, float reach, const struct seeding *sd)
{
    const struct district_ground *ground = &s_ground[layer];
    int r, c;
    if(!cell_for_pos(G_Pos_GetXZ(uid), &r, &c))
        return;
    int region = ground_exact(ground, G_Pos_GetXZ(uid));
    const bool open = (region >= 0 && ground->open[region]);
    if(open) {
        seed_region(region, 0.0f, cluster, reach, sd);
    }
    if(seed_footprint(layer, uid, cluster, reach, sd) || open)
        return;
    /* One standing where the layer cannot go, such as a dock out on the
     * water, reaches it from the cells about its footprint */
    int around = (int)ceilf((G_GetSelectionRadius(uid) + CELL_SIZE) / CELL_SIZE);
    for(int dr = -around; dr <= around; dr++) {
    for(int dc = -around; dc <= around; dc++) {
        int nr = r + dr, nc = c + dc;
        if(nr < 0 || nr >= s_rows || nc < 0 || nc >= s_cols)
            continue;
        int near = ground_exact(ground, cell_center(nr, nc));
        if(near < 0 || !ground->open[near])
            continue;
        seed_region(near, sqrtf(dr * dr + dc * dc) * CELL_SIZE, cluster, reach, sd);
    }}
}

static float cluster_reach(int cluster)
{
    float reach = G_Cluster_Reach(cluster);
    return (reach > 0.0f) ? reach : DEFAULT_REACH;
}

/* The district of the land a building stands on: under its centre, or for one
 * standing out over the water, of the nearest land about it */
static int building_district(const struct field *f, uint32_t uid)
{
    const struct district_ground *ground = &s_ground[LAYER_GROUND];
    vec2_t pos = G_Pos_GetXZ(uid);
    if(!f->owner)
        return 0;
    int region = ground_at(ground, pos);
    int ret = (region >= 0) ? f->owner[region] : 0;
    if(ret)
        return ret;
    float reach = G_GetSelectionRadius(uid) + CELL_SIZE;
    float best = UNREACHED;
    for(int i = 0; i < 16; i++) {
        float angle = i * (2.0f * M_PI / 16);
        vec2_t probe = (vec2_t){pos.x + cosf(angle) * reach, pos.z + sinf(angle) * reach};
        region = ground_at(ground, probe);
        if(region >= 0 && f->owner[region] && f->norm[region] < best) {
            best = f->norm[region];
            ret = f->owner[region];
        }
    }
    return ret;
}

static int district_index(const struct district *list, size_t n, int cluster)
{
    for(int i = 0; i < n; i++) {
        if(list[i].cluster == cluster)
            return i;
    }
    return -1;
}

static void district_add(int cluster)
{
    if(district_index(s_districts, s_ndistricts, cluster) >= 0 || s_ndistricts == MAX_SEED_CLUSTERS)
        return;
    int i = s_ndistricts++;
    while(i > 0 && s_districts[i - 1].cluster > cluster) {
        s_districts[i] = s_districts[i - 1];
        i--;
    }
    s_districts[i] = (struct district){cluster, 0};
}

static void mark_adjacent(uint32_t *adj, size_t words, int a, int b)
{
    if(!a || !b || a == b)
        return;
    int i = district_index(s_districts, s_ndistricts, a);
    int j = district_index(s_districts, s_ndistricts, b);
    if(i < 0 || j < 0)
        return;
    adj[i * words + j / 32] |= (1u << (j % 32));
    adj[j * words + i / 32] |= (1u << (i % 32));
}

static bool adjacent(const uint32_t *adj, size_t words, int i, int j)
{
    return adj[i * words + j / 32] & (1u << (j % 32));
}

/* Gives bordering districts different palette slots, keeping a district's
 * old slot wherever it still fits so colours stay put as the map changes */
/* The owner of the cell's main region */
static int cell_owner(const int *owner, int r, int c)
{
    int region = s_ground[LAYER_GROUND].main[r * s_cols + c];
    return (region >= 0) ? owner[region] : 0;
}

static void recolour(void)
{
    STALLOC(struct district, prev, MAX_SEED_CLUSTERS);
    size_t nprev = s_ndistricts;
    memcpy(prev, s_districts, nprev * sizeof(struct district));
    s_ndistricts = 0;

    for(int fac = 0; fac < MAX_FACTIONS; fac++) {
        const int *owner = s_fields[fac][LAYER_GROUND].owner;
        if(!owner)
            continue;
        for(int i = 0; i < s_ground[LAYER_GROUND].nregions; i++) {
            if(owner[i]) {
                district_add(owner[i]);
            }
        }
    }

    const size_t words = (s_ndistricts + 31) / 32;
    uint32_t *adj = PF_CALLOC(s_ndistricts * words, sizeof(uint32_t));
    if(!adj) {
        STFREE(prev);
        return;
    }

    for(int fac = 0; fac < MAX_FACTIONS; fac++) {
        const int *owner = s_fields[fac][LAYER_GROUND].owner;
        if(!owner)
            continue;
        for(int r = 0; r < s_rows; r++) {
        for(int c = 0; c < s_cols; c++) {
            if(c + 1 < s_cols) {
                mark_adjacent(adj, words, cell_owner(owner, r, c), cell_owner(owner, r, c + 1));
            }
            if(r + 1 < s_rows) {
                mark_adjacent(adj, words, cell_owner(owner, r, c), cell_owner(owner, r + 1, c));
            }
        }}
    }

    for(int i = 0; i < s_ndistricts; i++) {
        int uses[ARR_SIZE(s_palette)] = {0};
        for(int j = 0; j < i; j++) {
            if(adjacent(adj, words, i, j)) {
                uses[s_districts[j].slot]++;
            }
        }
        int p = district_index(prev, nprev, s_districts[i].cluster);
        int slot = (p >= 0) ? prev[p].slot : 0;
        if(p < 0 || uses[slot] > 0) {
            for(int k = 0; k < ARR_SIZE(s_palette); k++) {
                if(uses[k] < uses[slot]) {
                    slot = k;
                }
            }
        }
        s_districts[i].slot = slot;
    }
    PF_FREE(adj);
    STFREE(prev);
}

static void field_reset(struct field *f, size_t nregions)
{
    for(int k = 0; k < nregions; k++) {
        f->cost[k] = UNREACHED;
        f->norm[k] = UNREACHED;
        f->owner[k] = 0;
    }
}

/* Floods the ground from the hubs of every faction at once, with 'pending'
 * those still being built too, so that realms press against one another as a
 * realm's own districts do; false when there is no hub */
static bool flood_ground(struct field *f, float *reach, const int *clusters, size_t nclusters,
                         bool pending)
{
    const size_t nregions = s_ground[LAYER_GROUND].nregions;
    pq_cell_t pq;
    pq_cell_init(&pq);
    bool any = false;
    struct seeding sd;

    for(int i = 0; i < nclusters; i++) {
        int fac = G_Cluster_Faction(clusters[i]);
        if(fac < 0 || fac >= MAX_FACTIONS)
            continue;
        if(strcmp(G_Cluster_Type(clusters[i]), HUB_TYPE))
            continue;
        uint32_t members[64];
        size_t nmembers = G_Cluster_Members(clusters[i], 64, members);
        if(nmembers == 0 && pending) {
            nmembers = G_Cluster_Pending(clusters[i], 64, members);
        }
        if(nmembers == 0)
            continue;
        if(!any) {
            if(!field_alloc(f, nregions))
                break;
            field_reset(f, nregions);
            sd = (struct seeding){f->cost, f->norm, reach, f->owner, &pq};
            any = true;
        }
        float r = cluster_reach(clusters[i]);
        for(int j = 0; j < nmembers; j++) {
            seed(LAYER_GROUND, members[j], clusters[i], r, &sd);
        }
    }
    if(any) {
        flood(LAYER_GROUND, f->cost, f->norm, reach, f->owner, &pq, NULL, NULL);
    }
    pq_cell_destroy(&pq);
    return any;
}

/* The part of a field of every faction's districts that is the faction's;
 * false when none of it is */
static bool field_take(struct field *f, const struct field *all, int layer, int fac)
{
    const size_t nregions = s_ground[layer].nregions;
    bool any = false;
    int last = 0, last_fac = -1;

    for(int k = 0; k < nregions; k++) {
        int cluster = all->owner[k];
        if(!cluster)
            continue;
        if(cluster != last) {
            last = cluster;
            last_fac = G_Cluster_Faction(cluster);
        }
        if(last_fac != fac)
            continue;
        if(!any) {
            if(!field_alloc(f, nregions))
                return false;
            field_reset(f, nregions);
            any = true;
        }
        f->owner[k] = cluster;
        f->cost[k] = all->cost[k];
        f->norm[k] = all->norm[k];
    }
    return any;
}

/* The water before the docks belongs to the districts they stand in, as far
 * out as those districts reach on land, the docks of every faction at once */
static bool flood_water(struct field *f, float *reach, const int *clusters, size_t nclusters)
{
    const size_t nregions = s_ground[LAYER_WATER].nregions;
    pq_cell_t pq;
    pq_cell_init(&pq);
    bool any = false;
    struct seeding sd;

    for(int i = 0; i < nclusters; i++) {
        int fac = G_Cluster_Faction(clusters[i]);
        if(fac < 0 || fac >= MAX_FACTIONS)
            continue;
        const struct field *ground = &s_fields[fac][LAYER_GROUND];
        if(!ground->owner)
            continue;
        uint32_t members[64];
        size_t nmembers = G_Cluster_Members(clusters[i], 64, members);
        for(int j = 0; j < nmembers; j++) {
            if(!(G_FlagsGet(members[j]) & ENTITY_FLAG_WATER))
                continue;
            int district = building_district(ground, members[j]);
            if(!district)
                continue;
            if(!any) {
                if(!field_alloc(f, nregions))
                    break;
                field_reset(f, nregions);
                sd = (struct seeding){f->cost, f->norm, reach, f->owner, &pq};
                any = true;
            }
            seed(LAYER_WATER, members[j], district, cluster_reach(district), &sd);
        }
    }
    if(any) {
        flood(LAYER_WATER, f->cost, f->norm, reach, f->owner, &pq, NULL, NULL);
    }
    pq_cell_destroy(&pq);
    return any;
}

/* The tiles and heights the meshes are also built from stay as the scene's
 * navigation was baked, so a recompute that leaves these alike leaves them
 * alike too */
static bool mesh_inputs_changed(void)
{
    const size_t nregions = s_ground[LAYER_GROUND].nregions;
    const size_t size = MAX_FACTIONS * (1 + nregions * sizeof(int)) + s_ndistricts * sizeof(struct district);
    uint8_t *inputs = PF_CALLOC(size, 1);
    if(!inputs)
        return true;

    uint8_t *cursor = inputs;
    for(int fac = 0; fac < MAX_FACTIONS; fac++) {
        const int *owner = s_fields[fac][LAYER_GROUND].owner;
        *cursor++ = (owner != NULL);
        if(owner) {
            memcpy(cursor, owner, nregions * sizeof(int));
        }
        cursor += nregions * sizeof(int);
    }
    memcpy(cursor, s_districts, s_ndistricts * sizeof(struct district));

    bool changed = (size != s_mesh_inputs_size) || memcmp(inputs, s_mesh_inputs, size);
    PF_FREE(s_mesh_inputs);
    s_mesh_inputs = inputs;
    s_mesh_inputs_size = size;
    return changed;
}

static int compare_ids(const void *a, const void *b)
{
    int ia = *(const int*)a, ib = *(const int*)b;
    return (ia > ib) - (ia < ib);
}

static void recompute(void)
{
    if(!update_ground())
        return;
    update_roads();
    const size_t nregions = MAX(s_ground[LAYER_GROUND].nregions, s_ground[LAYER_WATER].nregions);
    float *reach = PF_MALLOC((nregions + 1) * sizeof(float));
    if(!reach)
        return;

    int clusters[MAX_SEED_CLUSTERS];
    size_t nclusters = G_Cluster_GetAllWithPending(MAX_SEED_CLUSTERS, clusters);
    /* The floods' ties go by the order of the seeds, not of the clusters' table */
    qsort(clusters, nclusters, sizeof(clusters[0]), compare_ids);

    struct field all = {0};
    bool any = flood_ground(&all, reach, clusters, nclusters, false);
    for(int fac = 0; fac < MAX_FACTIONS; fac++) {
        if(!any || !field_take(&s_fields[fac][LAYER_GROUND], &all, LAYER_GROUND, fac)) {
            field_free(&s_fields[fac][LAYER_GROUND]);
        }
    }
    any = flood_ground(&s_all_claims, reach, clusters, nclusters, true);
    if(!any) {
        field_free(&s_all_claims);
    }
    for(int fac = 0; fac < MAX_FACTIONS; fac++) {
        if(!any || !field_take(&s_claims[fac], &s_all_claims, LAYER_GROUND, fac)) {
            field_free(&s_claims[fac]);
        }
    }
    field_free(&all);
    any = flood_water(&all, reach, clusters, nclusters);
    for(int fac = 0; fac < MAX_FACTIONS; fac++) {
        if(!any || !field_take(&s_fields[fac][LAYER_WATER], &all, LAYER_WATER, fac)) {
            field_free(&s_fields[fac][LAYER_WATER]);
        }
    }
    field_free(&all);
    PF_FREE(reach);
    recolour();
    s_dirty = false;
    if(mesh_inputs_changed()) {
        s_mesh_dirty[MESH_DISTRICTS] = true;
        s_mesh_dirty[MESH_FOCUS] = true;
        s_mesh_dirty[MESH_BORDERS] = true;
    }
    s_fields_gen++;
}

static void recompute_preview(void)
{
    if(!s_preview_taken || !s_preview_prev)
        return;
    const size_t size = s_ground[LAYER_GROUND].nregions * sizeof(bool);
    memcpy(s_preview_prev, s_preview_taken, size);
    preview_flood();
    if(memcmp(s_preview_prev, s_preview_taken, size)) {
        s_mesh_dirty[MESH_PREVIEW] = true;
    }
}

static void preview_flood(void)
{
    memset(s_preview_taken, 0, s_ground[LAYER_GROUND].nregions * sizeof(bool));
    if(!s_preview_on)
        return;
    int region = ground_at(&s_ground[LAYER_GROUND], s_preview_pos);
    if(region < 0)
        return;

    const size_t nregions = s_ground[LAYER_GROUND].nregions;
    float *cost = PF_MALLOC(nregions * sizeof(float));
    float *norm = PF_MALLOC(nregions * sizeof(float));
    float *reach = PF_MALLOC(nregions * sizeof(float));
    if(!cost || !norm || !reach) {
        PF_FREE(cost);
        PF_FREE(norm);
        PF_FREE(reach);
        return;
    }
    for(int i = 0; i < nregions; i++) {
        cost[i] = UNREACHED;
        norm[i] = UNREACHED;
    }

    /* The ground it would take: those it reaches before the land's hubs do */
    struct field *f = &s_all_claims;
    cost[region] = 0.0f;
    norm[region] = 0.0f;
    reach[region] = (s_preview_reach > 0.0f) ? s_preview_reach : DEFAULT_REACH;
    s_preview_taken[region] = true;

    pq_cell_t pq;
    pq_cell_init(&pq);
    pq_cell_push(&pq, 0.0f, (struct cell_node){region, 0.0f});
    flood(LAYER_GROUND, cost, norm, reach, NULL, &pq, f->owner ? f->norm : NULL, s_preview_taken);
    pq_cell_destroy(&pq);
    PF_FREE(cost);
    PF_FREE(norm);
    PF_FREE(reach);
}

static vec3_t cluster_color(int cluster, bool core)
{
    int i = district_index(s_districts, s_ndistricts, cluster);
    float h = s_palette[i >= 0 ? s_districts[i].slot : 0] / 60.0f;
    float x = 1.0f - fabsf(fmodf(h, 2.0f) - 1.0f);
    vec3_t rgb;
    switch((int)h) {
    case 0:  rgb = (vec3_t){1.0f, x, 0.0f}; break;
    case 1:  rgb = (vec3_t){x, 1.0f, 0.0f}; break;
    case 2:  rgb = (vec3_t){0.0f, 1.0f, x}; break;
    case 3:  rgb = (vec3_t){0.0f, x, 1.0f}; break;
    case 4:  rgb = (vec3_t){x, 0.0f, 1.0f}; break;
    default: rgb = (vec3_t){1.0f, 0.0f, x}; break;
    }
    float scale = core ? 1.0f : 0.35f;
    return (vec3_t){rgb.x * scale, rgb.y * scale, rgb.z * scale};
}

static vec4_t overlay_color(vec3_t rgb, float alpha)
{
    return (vec4_t){rgb.x, rgb.y, rgb.z, alpha};
}

/* Over water, the overlay lies on its surface */
static float lifted(float y)
{
    return MAX(y, 0.0f) + OVERLAY_LIFT;
}

static void push_vert(vec_overlay_t *out, float x, float y, float z, vec4_t color)
{
    vec_overlay_push(out, (struct overlay_vert){(vec3_t){x, y, z}, color});
}

static void push_flat_rect(vec_overlay_t *tris, vec2_t min, vec2_t max, float y, vec4_t color)
{
    push_vert(tris, max.x, y, min.z, color);
    push_vert(tris, max.x, y, max.z, color);
    push_vert(tris, min.x, y, max.z, color);
    push_vert(tris, max.x, y, min.z, color);
    push_vert(tris, min.x, y, max.z, color);
    push_vert(tris, min.x, y, min.z, color);
}

/* The tile under the centre of each of the cell's tiles, row by row; false
 * where it is off the map */
static void cell_tiles(int r, int c, struct tile_desc descs[], struct tile *tiles[], bool have[])
{
    vec2_t center = cell_center(r, c);
    const float half = CELL_SIZE * 0.5f;
    for(int i = 0; i < TILES_PER_CELL; i++) {
    for(int j = 0; j < TILES_PER_CELL; j++) {
        int k = i * TILES_PER_CELL + j;
        vec2_t point = (vec2_t){
            center.x + half - (j + 0.5f) * X_COORDS_PER_TILE,
            center.z - half + (i + 0.5f) * Z_COORDS_PER_TILE
        };
        have[k] = M_Tile_DescForPoint2D(s_res, s_map_pos, point, &descs[k])
               && M_TileForDesc(s_map, descs[k], &tiles[k]);
    }}
}

static bool cell_level(struct tile *tiles[], const bool have[], int *out_height)
{
    for(int k = 0; k < TILES_PER_CELL * TILES_PER_CELL; k++) {
        if(!have[k] || tiles[k]->type != TILETYPE_FLAT || tiles[k]->base_height != tiles[0]->base_height)
            return false;
    }
    *out_height = tiles[0]->base_height;
    return true;
}

/* The cell's tint over the top faces of its tiles, following the ground up
 * and down cliffs, as one rectangle where the cell is level */
static void emit_cell_surface(vec_overlay_t *tris, int r, int c, vec4_t color)
{
    struct tile_desc descs[TILES_PER_CELL * TILES_PER_CELL];
    struct tile *tiles[TILES_PER_CELL * TILES_PER_CELL];
    bool have[TILES_PER_CELL * TILES_PER_CELL];
    cell_tiles(r, c, descs, tiles, have);

    vec2_t center = cell_center(r, c);
    const float half = CELL_SIZE * 0.5f;
    int height;
    if(cell_level(tiles, have, &height)) {
        push_flat_rect(tris, (vec2_t){center.x - half, center.z - half},
            (vec2_t){center.x + half, center.z + half}, lifted(height * Y_COORDS_PER_TILE), color);
        return;
    }

    for(int k = 0; k < TILES_PER_CELL * TILES_PER_CELL; k++) {
        if(!have[k])
            continue;
        if(tiles[k]->type == TILETYPE_FLAT) {
            int i = k / TILES_PER_CELL, j = k % TILES_PER_CELL;
            vec2_t max = (vec2_t){
                center.x + half - j * X_COORDS_PER_TILE,
                center.z - half + (i + 1) * Z_COORDS_PER_TILE
            };
            vec2_t min = (vec2_t){max.x - X_COORDS_PER_TILE, max.z - Z_COORDS_PER_TILE};
            push_flat_rect(tris, min, max, lifted(tiles[k]->base_height * Y_COORDS_PER_TILE), color);
            continue;
        }
        mat4x4_t model;
        M_ModelMatrixForChunk(s_map, (struct chunkpos){descs[k].chunk_r, descs[k].chunk_c}, &model);
        vec3_t pos[VERTS_PER_TOP_FACE], normals[VERTS_PER_TOP_FACE];
        int nverts = R_TileGetTopFace(s_map, &descs[k], &model, pos, normals);
        for(int v = 0; v < nverts; v++) {
            push_vert(tris, pos[v].x, lifted(pos[v].y), pos[v].z, color);
        }
    }
}

static vec2_t tile_center(int tr, int tc)
{
    return (vec2_t){
        s_map_pos.x - (tc + 0.5f) * X_COORDS_PER_TILE,
        s_map_pos.z + (tr + 0.5f) * Z_COORDS_PER_TILE
    };
}

static bool border_tiles_read(void)
{
    if(s_border_tiles)
        return true;
    const int trows = s_rows * TILES_PER_CELL, tcols = s_cols * TILES_PER_CELL;
    s_border_tiles = PF_MALLOC((size_t)trows * tcols * sizeof(struct border_tile));
    if(!s_border_tiles)
        return false;
    for(int tr = 0; tr < trows; tr++) {
    for(int tc = 0; tc < tcols; tc++) {
        struct border_tile *bt = &s_border_tiles[tr * tcols + tc];
        bt->valid = M_Tile_DescForPoint2D(s_res, s_map_pos, tile_center(tr, tc), &bt->desc)
                 && M_TileForDesc(s_map, bt->desc, &bt->tile)
                 && !ground_steep(bt->tile)
                 && (bt->tile->base_height >= 0
                    || M_NavPositionPathable(s_map, NAV_LAYER_GROUND_1X1, tile_center(tr, tc)));
    }}
    return true;
}

/* The tiles of the cells that the regions with an owner are in */
static struct tile_rect owned_rect(const int *owners)
{
    const struct district_ground *ground = &s_ground[LAYER_GROUND];
    struct tile_rect ret = (struct tile_rect){s_rows, 0, s_cols, 0};
    for(int i = 0; i < ground->nregions; i++) {
        if(!owners[i])
            continue;
        int r = ground->cell[i] / s_cols, c = ground->cell[i] % s_cols;
        ret.r0 = MIN(ret.r0, r);
        ret.r1 = MAX(ret.r1, r + 1);
        ret.c0 = MIN(ret.c0, c);
        ret.c1 = MAX(ret.c1, c + 1);
    }
    return (struct tile_rect){
        ret.r0 * TILES_PER_CELL, ret.r1 * TILES_PER_CELL,
        ret.c0 * TILES_PER_CELL, ret.c1 * TILES_PER_CELL
    };
}

/* Which district each tile is drawn as part of: the one that has the region its
 * ground is of. A district's edge thus runs along its cells', and inside them
 * along the shore or the cliff where one cuts ground off.
 */
static void border_tiles_owner(const int *owners, const struct border_tile *tiles, int trows, int tcols,
                               struct tile_rect rect, int *owner)
{
    memset(owner, 0, (size_t)trows * tcols * sizeof(int));
    for(int tr = rect.r0; tr < rect.r1; tr++) {
    for(int tc = rect.c0; tc < rect.c1; tc++) {
        const int t = tr * tcols + tc;
        const vec2_t center = tile_center(tr, tc);
        /* The navigation parts a tile in four */
        for(int i = 0; i < 4 && tiles[t].valid && !owner[t]; i++) {
            int region = ground_exact(&s_ground[LAYER_GROUND], (vec2_t){
                center.x + ((i % 2) ? -0.25f : 0.25f) * X_COORDS_PER_TILE,
                center.z + ((i / 2) ? 0.25f : -0.25f) * Z_COORDS_PER_TILE
            });
            owner[t] = (region >= 0) ? owners[region] : 0;
        }
    }}

    /* A lone tile shut in by one district, a rock or a pond, is drawn as its */
    for(int tr = MAX(rect.r0, 1); tr < MIN(rect.r1, trows - 1); tr++) {
    for(int tc = MAX(rect.c0, 1); tc < MIN(rect.c1, tcols - 1); tc++) {
        int t = tr * tcols + tc;
        int around = owner[t - 1];
        if(!owner[t] && around && owner[t + 1] == around && owner[t - tcols] == around && owner[t + tcols] == around) {
            owner[t] = around;
        }
    }}
}

static int border_owner_at(const int *owner, int trows, int tcols, int tr, int tc)
{
    if(tr < 0 || tr >= trows || tc < 0 || tc >= tcols)
        return 0;
    return owner[tr * tcols + tc];
}

/* Per corner between tiles, how strong the districts' tint is there: full
 * where districts meet or end, fading out over a few tiles into them */
static void border_fade(const int *owner, int trows, int tcols, bool *edge, float *fade)
{
    const int crows = trows + 1, ccols = tcols + 1;
    for(int cr = 0; cr < crows; cr++) {
    for(int cc = 0; cc < ccols; cc++) {
        int o = border_owner_at(owner, trows, tcols, cr, cc);
        edge[cr * ccols + cc] = border_owner_at(owner, trows, tcols, cr - 1, cc - 1) != o
                             || border_owner_at(owner, trows, tcols, cr - 1, cc) != o
                             || border_owner_at(owner, trows, tcols, cr, cc - 1) != o;
    }}
    const int reach = (int)ceilf(BORDER_FADE_TILES);
    for(int cr = 0; cr < crows; cr++) {
    for(int cc = 0; cc < ccols; cc++) {
        float nearest = BORDER_FADE_TILES;
        for(int dr = -reach; dr <= reach; dr++) {
        for(int dc = -reach; dc <= reach; dc++) {
            int nr = cr + dr, nc = cc + dc;
            if(nr < 0 || nr >= crows || nc < 0 || nc >= ccols || !edge[nr * ccols + nc])
                continue;
            nearest = MIN(nearest, sqrtf(dr * dr + dc * dc));
        }}
        float share = 1.0f - nearest / BORDER_FADE_TILES;
        fade[cr * ccols + cc] = BORDER_FADE_ALPHA * share * share;
    }}
}

static void push_quad(vec_overlay_t *tris, const vec3_t p[4], const vec4_t colors[4])
{
    static const int order[6] = {0, 1, 2, 0, 2, 3};
    for(int i = 0; i < 6; i++) {
        push_vert(tris, p[order[i]].x, p[order[i]].y, p[order[i]].z, colors[order[i]]);
    }
}

/* A piece of the border's line between two points of the edge and the two
 * across the line from them, on the ground of the tile 'inward' leads into */
static void emit_border_piece(vec_overlay_t *tris, const vec2_t outer[2], const vec2_t inner[2], vec2_t inward,
                              float lift, vec4_t color)
{
    vec2_t along;
    PFM_Vec2_Sub((vec2_t*)&outer[1], (vec2_t*)&outer[0], &along);
    PFM_Vec2_Normal(&along, &along);
    /* The height is read just inside the tile, never on its edge */
    vec2_t sa = (vec2_t){outer[0].x + (along.x + inward.x) * 0.5f, outer[0].z + (along.z + inward.z) * 0.5f};
    vec2_t sb = (vec2_t){outer[1].x + (inward.x - along.x) * 0.5f, outer[1].z + (inward.z - along.z) * 0.5f};
    vec2_t sia = (vec2_t){inner[0].x + along.x * 0.5f, inner[0].z + along.z * 0.5f};
    vec2_t sib = (vec2_t){inner[1].x - along.x * 0.5f, inner[1].z - along.z * 0.5f};
    vec3_t quad[4] = {
        {outer[0].x, lifted(M_HeightAtPoint(s_map, sa)) + lift,  outer[0].z},
        {outer[1].x, lifted(M_HeightAtPoint(s_map, sb)) + lift,  outer[1].z},
        {inner[1].x, lifted(M_HeightAtPoint(s_map, sib)) + lift, inner[1].z},
        {inner[0].x, lifted(M_HeightAtPoint(s_map, sia)) + lift, inner[0].z},
    };
    push_quad(tris, quad, (vec4_t[4]){color, color, color, color});
}

/* A quarter turn of the border's line about 'centre', from along 'dx' to along
 * 'dz', between two radii and at one height */
static void emit_border_turn(vec_overlay_t *tris, vec2_t centre, vec2_t dx, vec2_t dz, float inner, float outer,
                             float y, vec4_t color)
{
    for(int i = 0; i < BORDER_TURN_SEGS; i++) {
        float t0 = (float)i / BORDER_TURN_SEGS * (float)M_PI * 0.5f;
        float t1 = (float)(i + 1) / BORDER_TURN_SEGS * (float)M_PI * 0.5f;
        vec2_t d0 = (vec2_t){dx.x * cosf(t0) + dz.x * sinf(t0), dx.z * cosf(t0) + dz.z * sinf(t0)};
        vec2_t d1 = (vec2_t){dx.x * cosf(t1) + dz.x * sinf(t1), dx.z * cosf(t1) + dz.z * sinf(t1)};
        vec3_t quad[4] = {
            {centre.x + d0.x * inner, y, centre.z + d0.z * inner},
            {centre.x + d0.x * outer, y, centre.z + d0.z * outer},
            {centre.x + d1.x * outer, y, centre.z + d1.z * outer},
            {centre.x + d1.x * inner, y, centre.z + d1.z * inner},
        };
        push_quad(tris, quad, (vec4_t[4]){color, color, color, color});
    }
}

/* A tile of a district near its edge: its tint, fading into the district, and
 * along the sides on the edge a thin solid line that lies on the district's
 * own side of them, so that the lines of two districts side by side never
 * overlap. Where the edge turns, the line is rounded off: about a point in
 * the tile where it turns around it, and about one in the tile that is not
 * the district's where it turns around that. */
static void emit_border_tile(vec_overlay_t *tris, const struct border_tile *tiles, const int *owner,
                             const float *fade, int trows, int tcols, int tr, int tc,
                             const struct border_style *style)
{
    int cluster = owner[tr * tcols + tc];
    vec3_t rgb = style->tint ? *style->tint : cluster_color(cluster, true);
    const struct border_tile *bt = &tiles[tr * tcols + tc];
    const int ccols = tcols + 1;

    float x_hi = s_map_pos.x - tc * X_COORDS_PER_TILE, x_lo = x_hi - X_COORDS_PER_TILE;
    float z_lo = s_map_pos.z + tr * Z_COORDS_PER_TILE, z_hi = z_lo + Z_COORDS_PER_TILE;
    float f00 = fade[tr * ccols + tc], f01 = fade[tr * ccols + tc + 1];
    float f10 = fade[(tr + 1) * ccols + tc], f11 = fade[(tr + 1) * ccols + tc + 1];
    /* An even tint over level ground is laid by the row */
    const bool laid = (style->fill >= 0.0f && bt->valid && bt->tile->type == TILETYPE_FLAT);
    if(style->fill >= 0.0f) {
        f00 = f01 = f10 = f11 = style->fill;
    }

    if(bt->valid && !laid && MAX(MAX(f00, f01), MAX(f10, f11)) > 0.004f) {
        if(bt->tile->type == TILETYPE_FLAT) {
            float y = lifted(bt->tile->base_height * Y_COORDS_PER_TILE) + style->lift;
            vec3_t quad[4] = {{x_hi, y, z_lo}, {x_lo, y, z_lo}, {x_lo, y, z_hi}, {x_hi, y, z_hi}};
            push_quad(tris, quad, (vec4_t[4]){overlay_color(rgb, f00), overlay_color(rgb, f01),
                overlay_color(rgb, f11), overlay_color(rgb, f10)});
        }else{
            mat4x4_t model;
            M_ModelMatrixForChunk(s_map, (struct chunkpos){bt->desc.chunk_r, bt->desc.chunk_c}, &model);
            vec3_t pos[VERTS_PER_TOP_FACE], normals[VERTS_PER_TOP_FACE];
            struct tile_desc desc = bt->desc;
            int nverts = R_TileGetTopFace(s_map, &desc, &model, pos, normals);
            for(int v = 0; v < nverts; v++) {
                float u = (x_hi - pos[v].x) / X_COORDS_PER_TILE, w = (pos[v].z - z_lo) / Z_COORDS_PER_TILE;
                float alpha = (f00 * (1.0f - u) + f01 * u) * (1.0f - w) + (f10 * (1.0f - u) + f11 * u) * w;
                push_vert(tris, pos[v].x, lifted(pos[v].y) + style->lift, pos[v].z, overlay_color(rgb, alpha));
            }
        }
    }

    /* The sides towards -Z, +Z, +X and -X, each from one corner to the next, and the way into the tile */
    static const int steps[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    const vec2_t sides[4][2] = {
        {{x_hi, z_lo}, {x_lo, z_lo}},
        {{x_hi, z_hi}, {x_lo, z_hi}},
        {{x_hi, z_lo}, {x_hi, z_hi}},
        {{x_lo, z_lo}, {x_lo, z_hi}},
    };
    static const vec2_t inward[4] = {{0.0f, 1.0f}, {0.0f, -1.0f}, {-1.0f, 0.0f}, {1.0f, 0.0f}};
    const float line_lift = style->lift + BORDER_LINE_LIFT;
    vec4_t color = overlay_color(style->line ? *style->line : rgb, BORDER_LINE_ALPHA);

    for(int k = 0; k < 4; k++) {
        if(border_owner_at(owner, trows, tcols, tr + steps[k][0], tc + steps[k][1]) == cluster)
            continue;
        vec2_t ends[2] = {sides[k][0], sides[k][1]};
        vec2_t across[2];
        for(int e = 0; e < 2; e++) {
            across[e] = (vec2_t){inward[k].x * BORDER_LINE_WIDTH, inward[k].z * BORDER_LINE_WIDTH};
            /* The tile past this end of the side, and the one beyond the side from it */
            int er = (k < 2) ? 0 : (e ? 1 : -1), ec = (k < 2) ? (e ? 1 : -1) : 0;
            bool turns = border_owner_at(owner, trows, tcols, tr + er, tc + ec) != cluster
                || border_owner_at(owner, trows, tcols, tr + er + steps[k][0], tc + ec + steps[k][1]) == cluster;
            if(!turns)
                continue;
            vec2_t other = ends[1 - e];
            vec2_t back;
            PFM_Vec2_Sub(&other, &ends[e], &back);
            PFM_Vec2_Normal(&back, &back);
            ends[e] = (vec2_t){ends[e].x + back.x * BORDER_ROUND, ends[e].z + back.z * BORDER_ROUND};
        }
        vec2_t inner[2] = {
            {ends[0].x + across[0].x, ends[0].z + across[0].z},
            {ends[1].x + across[1].x, ends[1].z + across[1].z},
        };
        emit_border_piece(tris, ends, inner, inward[k], line_lift, color);
    }

    for(int sr = -1; sr <= 1; sr += 2) {
    for(int sc = -1; sc <= 1; sc += 2) {
        bool row_ours = border_owner_at(owner, trows, tcols, tr + sr, tc) == cluster;
        bool col_ours = border_owner_at(owner, trows, tcols, tr, tc + sc) == cluster;
        bool diag_ours = border_owner_at(owner, trows, tcols, tr + sr, tc + sc) == cluster;
        if(row_ours != col_ours || (row_ours && diag_ours))
            continue;
        vec2_t corner = (vec2_t){sc < 0 ? x_hi : x_lo, sr < 0 ? z_lo : z_hi};
        vec2_t into_x = (vec2_t){sc < 0 ? -1.0f : 1.0f, 0.0f};
        vec2_t into_z = (vec2_t){0.0f, sr < 0 ? 1.0f : -1.0f};
        float y = lifted(M_HeightAtPoint(s_map, (vec2_t){corner.x + into_x.x * 0.5f, corner.z + into_z.z * 0.5f}))
                + line_lift;
        if(!row_ours) {
            vec2_t centre = (vec2_t){corner.x + into_x.x * BORDER_ROUND, corner.z + into_z.z * BORDER_ROUND};
            emit_border_turn(tris, centre, (vec2_t){-into_x.x, 0.0f}, (vec2_t){0.0f, -into_z.z},
                BORDER_ROUND - BORDER_LINE_WIDTH, BORDER_ROUND, y, color);
        }else{
            vec2_t centre = (vec2_t){corner.x - into_x.x * BORDER_ROUND, corner.z - into_z.z * BORDER_ROUND};
            emit_border_turn(tris, centre, into_x, into_z, BORDER_ROUND, BORDER_ROUND + BORDER_LINE_WIDTH, y, color);
        }
    }}
}

/* An even tint over the level ground of a row, a rectangle for each run of
 * tiles at one height and of one district
 */
static void emit_fill_row(vec_overlay_t *tris, const struct border_tile *tiles, const int *owner, int tcols,
                          int tr, struct tile_rect rect, const struct border_style *style)
{
    const float z_lo = s_map_pos.z + tr * Z_COORDS_PER_TILE;
    for(int tc = rect.c0; tc < rect.c1;) {
        const struct border_tile *bt = &tiles[tr * tcols + tc];
        const int cluster = owner[tr * tcols + tc];
        int end = tc + 1;
        if(!cluster || (style->only && cluster != style->only) || !bt->valid || bt->tile->type != TILETYPE_FLAT) {
            tc = end;
            continue;
        }
        while(end < rect.c1 && owner[tr * tcols + end] == cluster) {
            const struct border_tile *next = &tiles[tr * tcols + end];
            if(!next->valid || next->tile->type != TILETYPE_FLAT || next->tile->base_height != bt->tile->base_height)
                break;
            end++;
        }
        vec3_t rgb = style->tint ? *style->tint : cluster_color(cluster, true);
        push_flat_rect(tris, (vec2_t){s_map_pos.x - end * X_COORDS_PER_TILE, z_lo},
            (vec2_t){s_map_pos.x - tc * X_COORDS_PER_TILE, z_lo + Z_COORDS_PER_TILE},
            lifted(bt->tile->base_height * Y_COORDS_PER_TILE) + style->lift, overlay_color(rgb, style->fill));
        tc = end;
    }
}

struct borders_work{
    const struct border_tile  *tiles;
    const int                 *owner;
    const float               *fade;
    const struct border_style *style;
    struct tile_rect           rect;
    int                        trows, tcols;
    vec_overlay_t             *parts;   /* one per chunk of rows, joined in their order */
};

static void borders_range(int begin, int end, void *arg)
{
    const struct borders_work *w = arg;
    for(int part = begin; part <= end; part++) {
        const int first = w->rect.r0 + part * BORDER_ROWS_CHUNK;
        vec_overlay_t *tris = &w->parts[part];

        for(int tr = first; tr < MIN(first + BORDER_ROWS_CHUNK, w->rect.r1); tr++) {
            if(w->style->fill >= 0.0f) {
                emit_fill_row(tris, w->tiles, w->owner, w->tcols, tr, w->rect, w->style);
            }
            for(int tc = w->rect.c0; tc < w->rect.c1; tc++) {
                int cluster = w->owner[tr * w->tcols + tc];
                if(cluster && (!w->style->only || cluster == w->style->only)) {
                    emit_border_tile(tris, w->tiles, w->owner, w->fade, w->trows, w->tcols, tr, tc, w->style);
                }
            }
        }
    }
}

static void emit_borders(vec_overlay_t *tris, const int *owners, const struct border_style *style)
{
    if(!border_tiles_read())
        return;
    const struct border_tile *tiles = s_border_tiles;
    const int trows = s_rows * TILES_PER_CELL, tcols = s_cols * TILES_PER_CELL;
    const size_t ntiles = (size_t)trows * tcols, ncorners = (size_t)(trows + 1) * (tcols + 1);
    const struct tile_rect rect = owned_rect(owners);
    int *owner = PF_MALLOC(ntiles * sizeof(int));
    bool *edge = PF_MALLOC(ncorners * sizeof(bool));
    float *fade = PF_CALLOC(ncorners, sizeof(float));
    const int nparts = (MAX(rect.r1 - rect.r0, 0) + BORDER_ROWS_CHUNK - 1) / BORDER_ROWS_CHUNK;
    vec_overlay_t *parts = PF_CALLOC(MAX(nparts, 1), sizeof(vec_overlay_t));

    if(owner && edge && fade && parts) {
        border_tiles_owner(owners, tiles, trows, tcols, rect, owner);
        if(style->fill < 0.0f) {
            border_fade(owner, trows, tcols, edge, fade);
        }
        for(int i = 0; i < nparts; i++) {
            vec_overlay_init(&parts[i]);
        }
        struct borders_work work = {tiles, owner, fade, style, rect, trows, tcols, parts};
        Sched_ParallelFor(borders_range, &work, nparts, 1);

        size_t nverts = vec_size(tris);
        for(int i = 0; i < nparts; i++) {
            nverts += vec_size(&parts[i]);
        }
        const bool room = vec_overlay_resize(tris, nverts);
        for(int i = 0; i < nparts; i++) {
            if(room && vec_size(&parts[i]) > 0) {
                memcpy(tris->array + tris->size, parts[i].array, vec_size(&parts[i]) * sizeof(struct overlay_vert));
                tris->size += vec_size(&parts[i]);
            }
            vec_overlay_destroy(&parts[i]);
        }
    }
    PF_FREE(owner);
    PF_FREE(edge);
    PF_FREE(fade);
    PF_FREE(parts);
}

/* The land a hub being placed would take, all in white */
static void emit_preview(vec_overlay_t *tris)
{
    const size_t nregions = s_ground[LAYER_GROUND].nregions;
    static const vec3_t white = {1.0f, 1.0f, 1.0f};
    int *owners = PF_MALLOC((nregions + 1) * sizeof(int));
    if(!owners || !s_preview_taken) {
        PF_FREE(owners);
        return;
    }
    for(int i = 0; i < nregions; i++) {
        owners[i] = s_preview_taken[i];
    }
    emit_borders(tris, owners, &(struct border_style){.fill = LENS_FILL_ALPHA, .line = &white, .tint = &white});
    PF_FREE(owners);
}

/* Lays the districts, or the land a hub would take, over the ground once,
 * for the render thread to keep drawing until they change */
static void build_mesh(int slot, uint16_t factions)
{
    vec_overlay_t tris;
    vec_overlay_init(&tris);

    if(slot == MESH_LENS) {
        for(int r = 0; s_lens && r < s_rows; r++) {
        for(int c = 0; c < s_cols; c++) {
            const uint8_t *p = &s_lens[(r * s_cols + c) * 4];
            if(p[3] == 0)
                continue;
            emit_cell_surface(&tris, r, c,
                (vec4_t){p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f, p[3] / 255.0f});
        }}
    }

    static const vec3_t focus_rgb = FOCUS_BORDER_RGB;
    for(int fac = 0; slot != MESH_LENS && !s_ground_dirty && fac < MAX_FACTIONS; fac++) {

        if(!(factions & (0x1 << fac)))
            continue;
        if(slot == MESH_PREVIEW) {
            if(fac == s_preview_faction) {
                emit_preview(&tris);
            }
            continue;
        }
        const int *owners = s_fields[fac][LAYER_GROUND].owner;
        if(!owners)
            continue;
        if(slot == MESH_DISTRICTS) {
            emit_borders(&tris, owners, &(struct border_style){.fill = LENS_FILL_ALPHA});
        }else if(slot == MESH_BORDERS) {
            emit_borders(&tris, owners, &(struct border_style){.fill = -1.0f});
        }else if(slot == MESH_FOCUS) {
            emit_borders(&tris, owners, &(struct border_style){
                .only = s_focus, .fill = FOCUS_FILL_ALPHA, .lift = FOCUS_LIFT, .line = &focus_rgb});
        }
    }

    size_t ntri_verts = vec_size(&tris), nline_verts = 0;
    R_PushCmd((struct rcmd){
        .func = R_GL_MapOverlayMeshSet,
        .nargs = 4,
        .args = {
            R_PushArg(&slot, sizeof(slot)),
            ntri_verts ? R_PushArg(tris.array, ntri_verts * sizeof(struct overlay_vert)) : NULL,
            R_PushArg(&ntri_verts, sizeof(ntri_verts)),
            R_PushArg(&nline_verts, sizeof(nline_verts)),
        },
    });
    vec_overlay_destroy(&tris);

    s_mesh_dirty[slot] = false;
    s_mesh_factions[slot] = factions;
}

static void draw_mesh(int slot)
{
    uint16_t factions = G_GetPlayerControlledFactions();
    if(s_mesh_dirty[slot] || s_mesh_factions[slot] != factions) {
        build_mesh(slot, factions);
    }
    R_PushCmd((struct rcmd){
        .func = R_GL_MapOverlayMeshDraw,
        .nargs = 1,
        .args = { R_PushArg(&slot, sizeof(slot)) },
    });
}

static void on_render_3d(void *user, void *event)
{
    if(s_show) {
        draw_mesh(MESH_DISTRICTS);
    }
    if(s_show_lens && s_lens) {
        draw_mesh(MESH_LENS);
    }
    if(s_preview_on) {
        draw_mesh(MESH_PREVIEW);
    }
    if(s_focus && !s_show) {
        draw_mesh(MESH_FOCUS);
    }
    if(s_show_borders && !s_show) {
        draw_mesh(MESH_BORDERS);
    }
}

static void on_cluster_changed(void *user, void *event)
{
    s_dirty = true;
    s_dirty_ticks = 0;
}

static void on_20hz_tick(void *user, void *event)
{
    size_t nroads = G_Roads_Count();
    if(nroads != s_nroads) {
        s_nroads = nroads;
        s_dirty = true;
        s_dirty_ticks = 0;
    }
    if(!s_dirty)
        return;
    if(++s_dirty_ticks < DEBOUNCE_TICKS)
        return;
    recompute();
    if(s_preview_on) {
        recompute_preview();
    }
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool G_District_Init(const struct map *map)
{
    struct map_resolution res;
    M_GetResolution(map, &res);

    s_map = map;
    s_map_pos = M_GetPos(map);
    s_res = res;
    s_cols = (int)ceilf(res.chunk_w * res.field_w / CELL_SIZE);
    s_rows = (int)ceilf(res.chunk_h * res.field_h / CELL_SIZE);
    const size_t ncells = s_rows * s_cols;

    memset(s_fields, 0, sizeof(s_fields));
    memset(s_claims, 0, sizeof(s_claims));
    s_ground_dirty = true;
    s_road = PF_CALLOC(ncells, sizeof(bool));
    s_lens = PF_CALLOC(ncells, 4);
    s_show_lens = false;
    s_lens_ready = false;
    if(!s_road || !s_lens) {
        G_District_Shutdown();
        return false;
    }

    s_dirty = true;
    s_dirty_ticks = DEBOUNCE_TICKS;
    s_nroads = 0;
    s_show = false;
    s_show_borders = true;
    s_focus = 0;
    s_preview_on = false;
    s_ndistricts = 0;
    for(int i = 0; i < MAP_OVERLAY_MESHES; i++) {
        s_mesh_dirty[i] = true;
    }

    E_Global_Register(EVENT_CLUSTER_CHANGED, on_cluster_changed, NULL, G_ALL);
    E_Global_Register(EVENT_20HZ_TICK, on_20hz_tick, NULL, G_RUNNING);
    E_Global_Register(EVENT_RENDER_3D_POST, on_render_3d, NULL, G_ALL);
    return true;
}

void G_District_Shutdown(void)
{
    E_Global_Unregister(EVENT_CLUSTER_CHANGED, on_cluster_changed);
    E_Global_Unregister(EVENT_20HZ_TICK, on_20hz_tick);
    E_Global_Unregister(EVENT_RENDER_3D_POST, on_render_3d);

    fields_free();
    PF_FREE(s_border_tiles);
    s_border_tiles = NULL;
    for(int layer = 0; layer < NUM_LAYERS; layer++) {
        ground_free(&s_ground[layer]);
    }
    PF_FREE(s_road);
    PF_FREE(s_preview_taken);
    PF_FREE(s_preview_prev);
    PF_FREE(s_lens);
    PF_FREE(s_mesh_inputs);
    s_road = NULL;
    s_preview_taken = NULL;
    s_preview_prev = NULL;
    s_lens = NULL;
    s_mesh_inputs = NULL;
    s_mesh_inputs_size = 0;
}

void G_District_GroundChanged(void)
{
    s_ground_dirty = true;
    s_dirty = true;
    s_dirty_ticks = 0;
}

void G_District_Update(void)
{
    if(s_dirty) {
        recompute();
    }
}

void G_District_Settle(void)
{
    /* A road laid since the last 20 Hz look is counted here, as a load counts it */
    size_t nroads = G_Roads_Count();
    if(nroads != s_nroads) {
        s_nroads = nroads;
        s_dirty = true;
    }
    s_dirty_ticks = 0;
    if(s_dirty) {
        recompute();
    }
}

/* A copy of the fields for the script thread, which reads them while the
 * main thread may recompute them */
struct district_snapshot{
    uint64_t     gen;
    uint64_t     ground_gen;
    struct district_ground ground[NUM_LAYERS];
    struct field fields[MAX_FACTIONS][NUM_LAYERS];
};

struct district_snapshot *G_District_SnapshotNew(void)
{
    struct district_snapshot *ret = PF_CALLOC(1, sizeof(struct district_snapshot));
    if(ret)
        ret->gen = ~(uint64_t)0;
    return ret;
}

void G_District_SnapshotFree(struct district_snapshot *snap)
{
    if(!snap)
        return;
    for(int fac = 0; fac < MAX_FACTIONS; fac++) {
    for(int layer = 0; layer < NUM_LAYERS; layer++) {
        PF_FREE(snap->fields[fac][layer].owner);
        PF_FREE(snap->fields[fac][layer].cost);
    }}
    for(int layer = 0; layer < NUM_LAYERS; layer++) {
        ground_free(&snap->ground[layer]);
    }
    PF_FREE(snap);
}

void G_District_SnapshotUpdate(struct district_snapshot *snap)
{
    ASSERT_IN_MAIN_THREAD();
    G_District_Update();
    if(snap->gen == s_fields_gen && snap->ground_gen == s_ground_gen)
        return;

    bool resized = (snap->ground_gen != s_ground_gen);
    for(int layer = 0; resized && layer < NUM_LAYERS; layer++) {
        ground_copy_places(&snap->ground[layer], &s_ground[layer]);
    }
    snap->ground_gen = s_ground_gen;

    for(int fac = 0; fac < MAX_FACTIONS; fac++) {
    for(int layer = 0; layer < NUM_LAYERS; layer++) {
        const size_t nregions = s_ground[layer].nregions;
        const struct field *src = &s_fields[fac][layer];
        struct field *dst = &snap->fields[fac][layer];
        if(!src->owner || resized) {
            PF_FREE(dst->owner);
            PF_FREE(dst->cost);
            dst->owner = NULL;
            dst->cost = NULL;
        }
        if(!src->owner)
            continue;
        if(!dst->owner) {
            dst->owner = PF_MALLOC(nregions * sizeof(int));
            dst->cost = PF_MALLOC(nregions * sizeof(float));
            if(!dst->owner || !dst->cost)
                continue;
        }
        memcpy(dst->owner, src->owner, nregions * sizeof(int));
        memcpy(dst->cost, src->cost, nregions * sizeof(float));
    }}
    snap->gen = s_fields_gen;
}

int G_District_AtFrom(const struct district_snapshot *snap, int faction, bool water, 
                      vec2_t pos, float *out_cost)
{
    if(out_cost) {
        *out_cost = UNREACHED;
    }
    if(faction < 0 || faction >= MAX_FACTIONS)
        return 0;
    const struct field *f = &snap->fields[faction][water ? LAYER_WATER : LAYER_GROUND];
    if(!f->owner)
        return 0;
    int region = ground_at(&snap->ground[water ? LAYER_WATER : LAYER_GROUND], pos);
    if(region < 0)
        return 0;
    if(out_cost) {
        *out_cost = f->cost[region];
    }
    return f->owner[region];
}

int G_District_At(int faction, bool water, vec2_t pos, float *out_cost)
{
    if(out_cost) {
        *out_cost = UNREACHED;
    }
    if(faction < 0 || faction >= MAX_FACTIONS)
        return 0;
    const struct field *f = &s_fields[faction][water ? LAYER_WATER : LAYER_GROUND];
    if(!f->owner)
        return 0;
    int region = ground_at(&s_ground[water ? LAYER_WATER : LAYER_GROUND], pos);
    if(region < 0)
        return 0;
    if(out_cost) {
        *out_cost = f->cost[region];
    }
    return f->owner[region];
}

int G_District_HubOf(uint32_t building)
{
    int cluster = G_Cluster_Of(building);
    if(cluster == 0 || strcmp(G_Cluster_Type(cluster), HUB_TYPE))
        return 0;
    return cluster;
}

int G_District_Of(uint32_t uid)
{
    int faction = G_GetFactionID(uid);
    if((G_FlagsGet(uid) & ENTITY_FLAG_BUILDING) && faction >= 0 && faction < MAX_FACTIONS)
        return building_district(&s_fields[faction][LAYER_GROUND], uid);
    return G_District_At(faction, layer_for_entity(uid) == LAYER_WATER, G_Pos_GetXZ(uid), NULL);
}

int G_District_OfNode(int faction, uint32_t node, float *out_cost)
{
    vec2_t pos = G_Pos_GetXZ(node);
    if(!(G_FlagsGet(node) & ENTITY_FLAG_WATER))
        return G_District_At(faction, false, pos, out_cost);

    float reach = G_GetSelectionRadius(node) + X_COORDS_PER_TILE;
    float best_cost = UNREACHED;
    int ret = 0;
    for(int i = 0; i < 16; i++) {
        float angle = i * (2.0f * M_PI / 16);
        vec2_t probe = (vec2_t){pos.x + cosf(angle) * reach, pos.z + sinf(angle) * reach};
        float cost;
        int owner = G_District_At(faction, false, probe, &cost);
        if(owner && cost < best_cost) {
            best_cost = cost;
            ret = owner;
        }
    }
    if(out_cost) {
        *out_cost = best_cost;
    }
    return ret;
}

bool G_District_InTerritory(int faction, bool water, vec2_t pos)
{
    return G_District_At(faction, water, pos, NULL) != 0;
}

int G_District_NearestCell(int faction, vec2_t pos, bool (*pred)(int district, void *arg),
                           void *arg, vec2_t *out_pos)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return 0;
    const struct field *f = &s_fields[faction][LAYER_GROUND];
    if(!f->owner)
        return 0;
    int r0 = (int)floorf((pos.z - s_map_pos.z) / CELL_SIZE);
    int c0 = (int)floorf((s_map_pos.x - pos.x) / CELL_SIZE);
    r0 = MIN(MAX(r0, 0), s_rows - 1);
    c0 = MIN(MAX(c0, 0), s_cols - 1);

    /* From a spot nobody could walk off, every cell counts as within reach */
    bool on_ground = M_NavPositionPathable(s_map, NAV_LAYER_GROUND_1X1, pos);

    /* Rings of cells outwards, one ring past the first that holds any, as a
     * cell of the next can still lie nearer */
    int ret = 0;
    float best = UNREACHED;
    int found = -1;
    int maxk = MAX(s_rows, s_cols);
    for(int k = 0; k < maxk && (found < 0 || k <= found + 1); k++) {
        for(int dr = -k; dr <= k; dr++) {
        for(int dc = -k; dc <= k; dc += ((dr == -k || dr == k) ? 1 : 2 * k)) {
            int r = r0 + dr, c = c0 + dc;
            if(r < 0 || r >= s_rows || c < 0 || c >= s_cols)
                continue;
            vec2_t center = cell_center(r, c);
            int region = ground_exact(&s_ground[LAYER_GROUND], center);
            int owner = (region >= 0) ? f->owner[region] : 0;
            if(!owner || !M_NavPositionPathable(s_map, NAV_LAYER_GROUND_1X1, center))
                continue;
            if(on_ground && !M_NavLocationsReachable(s_map, NAV_LAYER_GROUND_1X1, pos, center))
                continue;
            if(!pred(owner, arg))
                continue;
            vec2_t delta;
            PFM_Vec2_Sub(&center, &pos, &delta);
            float dist = PFM_Vec2_Len(&delta);
            if(dist < best) {
                best = dist;
                ret = owner;
                *out_pos = center;
            }
            if(found < 0) {
                found = k;
            }
        }}
    }
    return ret;
}

void G_District_SetShow(bool on)
{
    s_show = on;
}

void G_District_SetShowBorders(bool on)
{
    s_show_borders = on;
}

bool G_District_GetShow(void)
{
    return s_show;
}

bool G_District_LensGrid(int *out_rows, int *out_cols)
{
    if(!s_lens)
        return false;
    *out_rows = s_rows;
    *out_cols = s_cols;
    return true;
}

vec2_t G_District_CellCenter(int r, int c)
{
    return cell_center(r, c);
}

bool G_District_SetLens(const uint8_t *rgba, size_t ncells)
{
    if(!s_lens || ncells != (size_t)(s_rows * s_cols))
        return false;
    memcpy(s_lens, rgba, ncells * 4);
    s_lens_ready = true;
    s_mesh_dirty[MESH_LENS] = true;
    return true;
}

bool G_District_LensReady(void)
{
    return s_lens_ready;
}

void G_District_ShowLens(bool on)
{
    s_show_lens = on;
}

bool G_District_LensShown(void)
{
    return s_show_lens;
}

void G_District_SetFocus(int district)
{
    if(district == s_focus)
        return;
    s_focus = district;
    s_mesh_dirty[MESH_FOCUS] = true;
}

int G_District_GetFocus(void)
{
    return s_focus;
}

int G_District_SetPreview(bool on, int faction, vec2_t pos, float reach)
{
    s_preview_on = on && faction >= 0 && faction < MAX_FACTIONS;
    s_preview_faction = faction;
    s_preview_pos = pos;
    s_preview_reach = reach;
    if(s_dirty) {
        recompute();
    }
    recompute_preview();

    int ret = 0;
    if(s_preview_on) {
        for(int i = 0; s_preview_taken && i < s_rows * s_cols; i++) {
            int region = s_ground[LAYER_GROUND].main[i];
            ret += (region >= 0 && s_preview_taken[region]);
        }
    }
    return ret;
}

void G_District_SetRules(bool on)
{
    s_rules = on;
}

bool G_District_GetRules(void)
{
    return s_rules;
}

int G_District_ClaimAt(int faction, vec2_t pos)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return 0;
    const struct field *f = &s_claims[faction];
    if(!f->owner)
        return 0;
    int region = ground_at(&s_ground[LAYER_GROUND], pos);
    return (region >= 0) ? f->owner[region] : 0;
}

/* Whether a cell under the building's footprint is held by any faction's hub,
 * standing or being built */
static bool footprint_claimed(uint32_t uid)
{
    struct obb obb;
    Entity_CurrentOBB(uid, &obb, true);
    float extent_x = 0.0f, extent_z = 0.0f;
    for(int i = 0; i < 3; i++) {
        extent_x += fabsf(obb.axes[i].x) * obb.half_lengths[i];
        extent_z += fabsf(obb.axes[i].z) * obb.half_lengths[i];
    }
    vec2_t corners[5] = {
        {obb.center.x, obb.center.z},
        {obb.center.x - extent_x, obb.center.z - extent_z},
        {obb.center.x + extent_x, obb.center.z - extent_z},
        {obb.center.x - extent_x, obb.center.z + extent_z},
        {obb.center.x + extent_x, obb.center.z + extent_z},
    };
    for(int fac = 0; fac < MAX_FACTIONS; fac++) {
        if(!s_claims[fac].owner)
            continue;
        for(int i = 0; i < ARR_SIZE(corners); i++) {
            if(G_District_ClaimAt(fac, corners[i]))
                return true;
        }
    }
    return false;
}

bool G_District_AllowsBuilding(uint32_t uid)
{
    if(!s_rules)
        return true;
    if(s_dirty) {
        recompute();
    }
    char type[64];
    float radius;
    bool hub = G_Cluster_TypeOf(uid, type, sizeof(type), &radius) && !strcmp(type, HUB_TYPE);
    if(hub)
        return !footprint_claimed(uid);
    int faction = G_GetFactionID(uid);
    if(faction < 0 || faction >= MAX_FACTIONS)
        return false;
    /* Only a hub standing holds land to build on: one being built holds it
     * only from other hubs */
    return building_district(&s_fields[faction][LAYER_GROUND], uid) != 0;
}
