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

#include "district_ground.h"
#include "../map/public/tile.h"
#include "../lib/public/vec.h"

#include <assert.h>
#include <string.h>
#include <math.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_GAME, MEM_SUB_GAME_DISTRICT)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_GAME, MEM_SUB_GAME_DISTRICT)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_GAME, MEM_SUB_GAME_DISTRICT)

/* As fine as the navigation's own tiles */
#define POINTS              (8)
#define POINT_SIZE          (DISTRICT_CELL_SIZE / POINTS)
#define CELL_POINTS         (POINTS * POINTS)
/* Walkable ground of fewer points than this with no way out, such as between
 * a few rocks, is as good as shut
 */
#define MIN_OPEN_POINTS     (CELL_POINTS)
#define DIAGONAL            (1.41421356f)

enum{
    POINT_NONE = 0,
    POINT_OPEN,
    POINT_SHUT,
};

struct build{
    const struct map      *map;
    enum nav_layer         layer;
    struct map_resolution  res;
    struct district_ground *out;
    uint8_t               *kind;    /* per point */
};

VEC_TYPE(link, struct region_link)
VEC_IMPL(static inline, link, struct region_link)

VEC_TYPE(num, int)
VEC_IMPL(static inline, num, int)

static const int s_dr[8] = {-1, 1, 0, 0, -1, -1, 1, 1};
static const int s_dc[8] = {0, 0, -1, 1, -1, 1, -1, 1};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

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

static uint8_t point_kind(const struct build *b, vec2_t pos)
{
    if(M_NavPositionPathable(b->map, b->layer, pos))
        return POINT_OPEN;
    struct tile_desc desc;
    struct tile *tile;
    if(b->layer != NAV_LAYER_GROUND_1X1
    || !M_Tile_DescForPoint2D(b->res, b->out->map_pos, pos, &desc)
    || !M_TileForDesc(b->map, desc, &tile)
    || tile->base_height < 0
    || DistrictGround_Steep(tile))
        return POINT_NONE;
    return POINT_SHUT;
}

/* Whether the ground is at one height where two points side by side meet */
static bool points_level(const struct build *b, int ar, int ac, int br, int bc)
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
static int cell_spread(const struct build *b, int r, int c, uint8_t kind, int queue[], int tail)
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
static bool cell_regions(const struct build *b, int r, int c, vec_num_t *sizes)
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

static bool linked(const struct build *b, int from, int to)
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
static bool region_sides(const struct build *b, int region, bool shut, vec_link_t *links)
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
static bool passes_through(const struct build *b, int cell, int from, int to)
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
static bool region_corners(const struct build *b, int region, vec_link_t *links)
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
static bool links_build(struct build *b, bool shut, bool corners)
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
static bool shut_pockets(struct build *b, const vec_num_t *sizes)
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

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool DistrictGround_Build(struct district_ground *out, const struct map *map, enum nav_layer layer)
{
    struct build b = (struct build){.map = map, .layer = layer, .out = out};
    M_GetResolution(map, &b.res);

    memset(out, 0, sizeof(*out));
    out->map_pos = M_GetPos(map);
    out->cols = (int)ceilf(b.res.chunk_w * b.res.field_w / DISTRICT_CELL_SIZE);
    out->rows = (int)ceilf(b.res.chunk_h * b.res.field_h / DISTRICT_CELL_SIZE);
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
        DistrictGround_Free(out);
    }
    return ok;
}

bool DistrictGround_CopyPlaces(struct district_ground *dst, const struct district_ground *src)
{
    DistrictGround_Free(dst);
    if(!src->region)
        return false;
    const size_t ncells = (size_t)src->rows * src->cols;
    dst->region = PF_MALLOC(ncells * CELL_POINTS * sizeof(int));
    dst->main = PF_MALLOC(ncells * sizeof(int));
    if(!dst->region || !dst->main) {
        DistrictGround_Free(dst);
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

void DistrictGround_Free(struct district_ground *ground)
{
    PF_FREE(ground->region);
    PF_FREE(ground->main);
    PF_FREE(ground->cell);
    PF_FREE(ground->open);
    PF_FREE(ground->first_link);
    PF_FREE(ground->links);
    memset(ground, 0, sizeof(*ground));
}

bool DistrictGround_Steep(const struct tile *tile)
{
    return (tile->type != TILETYPE_FLAT && tile->ramp_height > 1);
}

int DistrictGround_Exact(const struct district_ground *ground, vec2_t pos)
{
    int pc = (int)floorf((ground->map_pos.x - pos.x) / POINT_SIZE);
    int pr = (int)floorf((pos.z - ground->map_pos.z) / POINT_SIZE);
    if(pr < 0 || pr >= ground->rows * POINTS || pc < 0 || pc >= ground->cols * POINTS)
        return -1;
    return ground->region[point_idx(ground, pr, pc)];
}

int DistrictGround_At(const struct district_ground *ground, vec2_t pos)
{
    int ret = DistrictGround_Exact(ground, pos);
    int c = (int)floorf((ground->map_pos.x - pos.x) / DISTRICT_CELL_SIZE);
    int r = (int)floorf((pos.z - ground->map_pos.z) / DISTRICT_CELL_SIZE);
    if(ret >= 0 || r < 0 || r >= ground->rows || c < 0 || c >= ground->cols)
        return ret;
    return ground->main[r * ground->cols + c];
}

