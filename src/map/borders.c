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

#define MEM_FILE_SYS MEM_SYS_MAP
#define MEM_FILE_SUB MEM_SUB_MAP_BORDERS

#include "public/map.h"
#include "public/tile.h"
#include "map_private.h"
#include "pfchunk.h"
#include "../asset/public/asset_load.h"
#include "../camera/public/camera.h"
#include "../game/public/game.h"
#include "../lib/public/pf_math.h"
#include "../lib/public/stalloc.h"
#include "../phys/public/collision.h"
#include "../render/public/render.h"
#include "../render/public/render_ctrl.h"
#include "../main.h"
#include "../settings.h"
#include "../perf/public/mem.h"
#include "../perf/public/perf.h"

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_MAP, MEM_SUB_MAP_BORDERS)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_MAP, MEM_SUB_MAP_BORDERS)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_MAP, MEM_SUB_MAP_BORDERS)

#define ARR_SIZE(a)         (sizeof(a)/sizeof(a[0]))
#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define MAX(a, b)           ((a) > (b) ? (a) : (b))
#define CLAMP(a, lo, hi)    (MIN(MAX((a), (lo)), (hi)))

#define CHUNK_TILES         (TILES_PER_CHUNK_WIDTH * TILES_PER_CHUNK_HEIGHT)
#define CHUNK_UNITS         (TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE)
#define CELLS_PER_CHUNK     (CHUNK_UNITS / BORDER_CELL)
#define MARGIN_CELLS        (BORDER_CHUNKS * CELLS_PER_CHUNK)
#define STRIP_CELLS         (BORDER_STRIP_TILES * X_COORDS_PER_TILE / BORDER_CELL)
/* The tiles of a section of the strip lie in a band of this many by the strip's depth */
#define SECTION_LEN         (CHUNK_TILES / BORDER_STRIP_TILES)
#define SKIRT_DEPTH         (4.0f)
/* Frames without an edit at the map's edge before the borders follow it */
#define SETTLE_FRAMES       (15)

/* How far the borders are drawn: across the largest maps, and to their far rim */
#define BORDER_FAR          (6000.0f)

/* The foothills: where they start, where they are the highest, and how high */
#define HILLS_START         (136.0f)
#define HILLS_PEAK          (800.0f)
#define HILLS_HEIGHT        (190.0f)
#define RIM_DROP            (60.0f)

/* The bank that rises from the edge where it is dry, which shows where the map ends */
#define BANK_TOP            (90.0f)
#define BANK_END            (330.0f)
#define BANK_HEIGHT         (36.0f)

#define MOUNTAIN_DIR        "assets/models/border_mountains"
#define MOUNTAIN_TRIES      (6000)
#define MOUNTAIN_NEAR       (360.0f)
#define MOUNTAIN_FAR        (1120.0f)
#define MOUNTAIN_CLEARANCE  (150.0f)
#define MOUNTAIN_MIN_HEIGHT (110.0f)
#define MOUNTAIN_MAX_HEIGHT (400.0f)

/* The small peaks between the map and the mountains */
#define PEAK_TRIES          (20000)
#define PEAK_NEAR           (64.0f)
#define PEAK_CLEARANCE      (16.0f)
#define PEAK_MIN_HEIGHT     (34.0f)
/* The tops stay under this part of their distance to the map, or they would hide it */
#define MAX_RISE            (0.85f)
/* The part of its height that is buried, as its foot is a flat plate */
#define MOUNTAIN_SINK       (0.07f)
/* The points across a mountain's foot that the ground under it is looked at in */
#define ROOT_SAMPLES        (17)
/* How much taller one may be made for the part of it that uneven ground buries */
#define MAX_STRETCH         (1.7f)

#define ROCK_DIR            "assets/models/varied_rocks"
/* No closer to the map than this, where one could pass for an obstacle on it,
 * and no farther, where the mist has them
 */
#define ROCK_NEAR           (36.0f)
#define ROCK_FAR            (800.0f)
/* They are drawn or left out by squares of this side, up to a distance */
#define ROCK_CELL           (128.0f)
#define ROCK_DRAW_DISTANCE  (1000.0f)
#define ROCK_SINK           (0.12f)
/* The models are so many shapes, then the same with less detail for what is below a size */
#define ROCK_SHAPES         (BORDER_ROCK_MODELS / 2)
#define ROCK_DETAIL_SIZE    (3.5f)
/* One heap at a mountain's foot per this much of the way around it */
#define HEAP_SPACING        (42.0f)
/* One try for a loose stone, and for a lone boulder, per this much ground */
#define STONE_AREA          (450.0f)
#define BOULDER_AREA        (45000.0f)

struct doodad_model{
    const char *dir;
    const char *pfobj;
    /* Half its length and width, for a height of one */
    float       half_x, half_z;
    void       *rprivate;
};

struct mountain{
    struct border_doodad inst;
    float                  radius;
    int                    model;
};

struct rock{
    struct border_doodad inst;
    int                  cell;
    int                  model;
};

/* The rocks over one square, model after model */
struct rock_cell{
    struct aabb bounds;
    size_t      first;
    size_t      count[BORDER_ROCK_MODELS];
    bool        visible;
};

/* A part that is drawn or left out as a whole */
struct border_part{
    struct aabb bounds;
    size_t      first;
    size_t      count;
    bool        has_water;
};

struct borders{
    const struct map   *map;
    /* The size of the map, and the corner of the borders with the highest X and the lowest Z */
    float               width, height;
    vec2_t              origin;
    /* The rows and columns of the points of the ground mesh */
    int                 nrows, ncols;
    float              *heights;
    size_t              nblocks;
    struct border_part *blocks;
    size_t              nsections;
    struct border_part *sections;
    size_t              nmountains;
    struct mountain    *mountains;
    size_t              nrocks, max_rocks;
    struct rock        *rocks;
    size_t              ncells;
    struct rock_cell   *cells;
    int                 mats[3];
    bool                edge_water;
    int                 settle;
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static struct borders s_borders;

/* What the ground outside the map is made of, and the patches on it: the first
 * of each that the map has. Bare rock, which the map's own edge seldom is.
 */
static const char *const s_ground_textures[] = {"rock-grey.png", "dirt-stony.png", "pebbles-2.png", "rock.png"};
static const char *const s_patch_textures[] = {"scree.png", "gravel.png", "cracked-mud.png"};

static struct doodad_model s_models[BORDER_MODELS] = {
    {MOUNTAIN_DIR, "massif.pfobj",      1.35f, 1.14f, NULL},
    {MOUNTAIN_DIR, "ridge.pfobj",       1.54f, 0.65f, NULL},
    {ROCK_DIR,     "rock_1.lod1.pfobj", 0.82f, 0.85f, NULL},
    {ROCK_DIR,     "rock_2.lod1.pfobj", 0.65f, 0.41f, NULL},
    {ROCK_DIR,     "rock_3.lod1.pfobj", 0.92f, 0.93f, NULL},
    {ROCK_DIR,     "rock_4.lod1.pfobj", 0.86f, 1.25f, NULL},
    {ROCK_DIR,     "rock_5.lod1.pfobj", 0.85f, 0.82f, NULL},
    {ROCK_DIR,     "rock_1.lod2.pfobj", 0.82f, 0.85f, NULL},
    {ROCK_DIR,     "rock_2.lod2.pfobj", 0.65f, 0.41f, NULL},
    {ROCK_DIR,     "rock_3.lod2.pfobj", 0.92f, 0.93f, NULL},
    {ROCK_DIR,     "rock_4.lod2.pfobj", 0.86f, 1.25f, NULL},
    {ROCK_DIR,     "rock_5.lod2.pfobj", 0.85f, 0.82f, NULL},
};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

/* An own generator: the simulation draws from rand() */
static uint32_t next_rand(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

static float next_frand(uint32_t *state)
{
    return next_rand(state) / (float)0x1000000;
}

static float smoothstep(float lo, float hi, float x)
{
    float s = CLAMP((x - lo) / (hi - lo), 0.0f, 1.0f);
    return s * s * (3.0f - 2.0f * s);
}

static float noise_point(int x, int z)
{
    return (Border_Hash(x, z) & 0xffff) / 65535.0f;
}

static float noise_at(float x, float z)
{
    float fx = floorf(x), fz = floorf(z);
    int ix = fx, iz = fz;
    float sx = smoothstep(0.0f, 1.0f, x - fx), sz = smoothstep(0.0f, 1.0f, z - fz);
    float a = noise_point(ix, iz)     * (1.0f - sx) + noise_point(ix + 1, iz)     * sx;
    float b = noise_point(ix, iz + 1) * (1.0f - sx) + noise_point(ix + 1, iz + 1) * sx;
    return a * (1.0f - sz) + b * sz;
}

static float noise_octaves(float x, float z)
{
    float ret = 0.0f, scale = 0.5f;
    for(int i = 0; i < 4; i++) {
        ret += noise_at(x, z) * scale;
        x = x * 2.03f + 17.3f;
        z = z * 2.03f - 9.1f;
        scale *= 0.5f;
    }
    return ret / 0.9375f;
}

static const struct tile *map_tile(const struct map *map, int r, int c)
{
    const struct pfchunk *chunk = &map->chunks[(r / TILES_PER_CHUNK_HEIGHT) * map->width
                                             + (c / TILES_PER_CHUNK_WIDTH)];
    return &chunk->tiles[(r % TILES_PER_CHUNK_HEIGHT) * TILES_PER_CHUNK_WIDTH
                       + (c % TILES_PER_CHUNK_WIDTH)];
}

static int tiles_high(const struct map *map)
{
    return map->height * TILES_PER_CHUNK_HEIGHT;
}

static int tiles_wide(const struct map *map)
{
    return map->width * TILES_PER_CHUNK_WIDTH;
}

/* A point relative to the map's corner: 'right' goes with the columns and 
 * 'down' with the rows. Returns the distance from the map, zero over it.
 */
static float edge_distance(float right, float down)
{
    float dx = MAX(MAX(-right, right - s_borders.width), 0.0f);
    float dz = MAX(MAX(-down, down - s_borders.height), 0.0f);
    return sqrtf(dx * dx + dz * dz);
}

/* The tile along the edge, going around the map from its corner, and the 
 * heights of its outer side in that direction
 */
static const struct tile *edge_tile(const struct map *map, int idx, int *out_from, int *out_to)
{
    int h = tiles_high(map), w = tiles_wide(map);
    const struct tile *ret;
    if(idx < w) {
        ret = map_tile(map, 0, idx);
        *out_from = M_Tile_NWHeight(ret);
        *out_to = M_Tile_NEHeight(ret);
    }else if((idx -= w) < h) {
        ret = map_tile(map, idx, w - 1);
        *out_from = M_Tile_NEHeight(ret);
        *out_to = M_Tile_SEHeight(ret);
    }else if((idx -= h) < w) {
        ret = map_tile(map, h - 1, w - 1 - idx);
        *out_from = M_Tile_SEHeight(ret);
        *out_to = M_Tile_SWHeight(ret);
    }else{
        idx -= w;
        ret = map_tile(map, h - 1 - idx, 0);
        *out_from = M_Tile_SWHeight(ret);
        *out_to = M_Tile_NWHeight(ret);
    }
    return ret;
}

/* Where on the way around the map its edge is the closest, in tiles */
static float edge_position(float right, float down)
{
    float w = s_borders.width, h = s_borders.height;
    float x = CLAMP(right, 0.0f, w), z = CLAMP(down, 0.0f, h);
    float ret;
    if(down <= 0.0f)
        ret = x;
    else if(right >= w)
        ret = w + z;
    else if(down >= h)
        ret = w + h + (w - x);
    else
        ret = 2.0f * w + h + (h - z);
    return ret / X_COORDS_PER_TILE;
}

/* The sum of the heights along the edge up to a position, which may be out of
 * the one round that 'sums' is for
 */
static float edge_sum(const float *sums, int n, float pos)
{
    float round = floorf(pos / n);
    pos -= round * n;
    int idx = MIN((int)pos, n - 1);
    return round * sums[n] + sums[idx] + (sums[idx + 1] - sums[idx]) * (pos - idx);
}

/* At the map the ground is as high as the edge it continues. The profile of 
 * the edge evens out on the way, a bank rises right away, and the foothills
 * behind it. Water has no bank: it carries on.
 */
static float ground_height(const float *sums, int nedge, float right, float down)
{
    float dist = edge_distance(right, down);
    float pos = edge_position(right, down);
    float half = MIN(2.0f + dist / 14.0f, nedge / 2.0f);
    float ret = (edge_sum(sums, nedge, pos + half) - edge_sum(sums, nedge, pos - half)) / (2.0f * half);

    float dry = smoothstep(-Y_COORDS_PER_TILE / 2.0f, 0.0f, ret);

    float rolling = smoothstep(32.0f, 200.0f, dist);
    ret += rolling * 7.0f * (noise_octaves(right / 90.0f, down / 90.0f) - 0.4f);

    float bank = dry * smoothstep(0.0f, BANK_TOP, dist) * (1.0f - smoothstep(BANK_TOP + 40.0f, BANK_END, dist));
    ret += bank * BANK_HEIGHT * (0.6f + 0.6f * noise_octaves(right / 60.0f + 11.0f, down / 60.0f + 23.0f));

    float hills = smoothstep(HILLS_START, HILLS_PEAK, dist)
                * (1.0f - smoothstep(HILLS_PEAK + 100.0f, BORDER_DEPTH, dist));
    float shape = noise_octaves(right / 420.0f + 31.0f, down / 420.0f + 57.0f);
    ret += hills * HILLS_HEIGHT * smoothstep(0.15f, 0.8f, shape);
    ret -= RIM_DROP * smoothstep(HILLS_PEAK + 250.0f, BORDER_DEPTH, dist);
    return ret;
}

static bool make_heights(void)
{
    const struct map *map = s_borders.map;
    int nedge = 2 * (tiles_high(map) + tiles_wide(map));
    float *sums = PF_MALLOC((nedge + 1) * sizeof(float));
    if(!sums)
        return false;

    sums[0] = 0.0f;
    s_borders.edge_water = false;
    for(int i = 0; i < nedge; i++) {
        int from, to;
        edge_tile(map, i, &from, &to);
        sums[i + 1] = sums[i] + (from + to) / 2.0f * Y_COORDS_PER_TILE;
        s_borders.edge_water |= (MIN(from, to) < 0);
    }

    for(int r = 0; r < s_borders.nrows; r++) {
    for(int c = 0; c < s_borders.ncols; c++) {

        float right = (c - MARGIN_CELLS) * BORDER_CELL, down = (r - MARGIN_CELLS) * BORDER_CELL;
        bool inside = right > 0.0f && right < s_borders.width
                   && down > 0.0f && down < s_borders.height;
        s_borders.heights[r * s_borders.ncols + c] = 
            inside ? 0.0f : ground_height(sums, nedge, right, down);
    }}
    PF_FREE(sums);
    return true;
}

static float ground_height_at(float right, float down)
{
    float fc = CLAMP(right / BORDER_CELL + MARGIN_CELLS, 0.0f, s_borders.ncols - 1.001f);
    float fr = CLAMP(down  / BORDER_CELL + MARGIN_CELLS, 0.0f, s_borders.nrows - 1.001f);
    int c = fc, r = fr;
    fc -= c;
    fr -= r;
    const float *row = &s_borders.heights[r * s_borders.ncols + c], *next = row + s_borders.ncols;
    return (row[0]  * (1.0f - fc) + row[1]  * fc) * (1.0f - fr)
         + (next[0] * (1.0f - fc) + next[1] * fc) * fr;
}

static bool over_map(int r, int c)
{
    return r > MARGIN_CELLS && r < s_borders.nrows - 1 - MARGIN_CELLS
        && c > MARGIN_CELLS && c < s_borders.ncols - 1 - MARGIN_CELLS;
}

static vec3_t node_normal(int r, int c)
{
    if(over_map(r, c))
        return (vec3_t){0.0f, 1.0f, 0.0f};

    const int ncols = s_borders.ncols;
    int west  = (c > 0 && !over_map(r, c - 1)) ? c - 1 : c;
    int east  = (c < ncols - 1 && !over_map(r, c + 1)) ? c + 1 : c;
    int north = (r > 0 && !over_map(r - 1, c)) ? r - 1 : r;
    int south = (r < s_borders.nrows - 1 && !over_map(r + 1, c)) ? r + 1 : r;
    const float *heights = s_borders.heights;

    /* X goes down as the columns go up */
    float dx = -(heights[r * ncols + east] - heights[r * ncols + west]) / ((east - west) * BORDER_CELL);
    float dz = (heights[south * ncols + c] - heights[north * ncols + c]) / ((south - north) * BORDER_CELL);
    vec3_t ret = (vec3_t){-dx, 1.0f, -dz};
    PFM_Vec3_Normal(&ret, &ret);
    return ret;
}

/* Whether the cell of the ground mesh is taken by the map or by the strip around it */
static bool cell_left_out(int r, int c)
{
    const int first = MARGIN_CELLS - STRIP_CELLS;
    return r >= first && r < s_borders.nrows - 1 - first
        && c >= first && c < s_borders.ncols - 1 - first;
}

/* A wall down from an edge of the ground mesh: the strip it meets has points 
 * in between its own, and lines of pixels would show between the two
 */
static void push_skirt(struct border_build *out, int ra, int ca, int rb, int cb)
{
    uint32_t tops[2] = {ra * s_borders.ncols + ca, rb * s_borders.ncols + cb};
    uint32_t lows[2];
    for(int i = 0; i < 2; i++) {
        lows[i] = out->nverts;
        out->verts[out->nverts] = out->verts[tops[i]];
        out->verts[out->nverts++].pos.y -= SKIRT_DEPTH;
    }
    const uint32_t both[12] = {
        tops[0], tops[1], lows[0], lows[0], tops[1], lows[1],
        tops[0], lows[0], tops[1], lows[0], lows[1], tops[1],
    };
    memcpy(out->indices + out->nindices, both, sizeof(both));
    out->nindices += ARR_SIZE(both);
}

static void make_ground(struct border_build *out)
{
    const int ncols = s_borders.ncols;
    for(int r = 0; r < s_borders.nrows; r++) {
    for(int c = 0; c < ncols; c++) {
        out->verts[out->nverts++] = (struct border_vert){
            .pos = (vec3_t){
                s_borders.origin.x - c * BORDER_CELL,
                s_borders.heights[r * ncols + c],
                s_borders.origin.z + r * BORDER_CELL
            },
            .normal = node_normal(r, c)
        };
    }}

    s_borders.nblocks = 0;
    for(int br = 0; br < (s_borders.nrows - 1) / CELLS_PER_CHUNK; br++) {
    for(int bc = 0; bc < (ncols - 1) / CELLS_PER_CHUNK; bc++) {

        struct border_part block = {.first = out->nindices};
        float low = INFINITY, high = -INFINITY;

        for(int r = br * CELLS_PER_CHUNK; r < (br + 1) * CELLS_PER_CHUNK; r++) {
        for(int c = bc * CELLS_PER_CHUNK; c < (bc + 1) * CELLS_PER_CHUNK; c++) {

            if(cell_left_out(r, c))
                continue;
            uint32_t a = r * ncols + c;
            const uint32_t cell[6] = {a, a + 1, a + ncols, a + ncols, a + 1, a + ncols + 1};
            memcpy(out->indices + out->nindices, cell, sizeof(cell));
            out->nindices += ARR_SIZE(cell);
            for(int i = 0; i < ARR_SIZE(cell); i++) {
                low = MIN(low, s_borders.heights[cell[i]]);
                high = MAX(high, s_borders.heights[cell[i]]);
            }
            if(cell_left_out(r - 1, c))
                push_skirt(out, r, c, r, c + 1);
            if(cell_left_out(r + 1, c))
                push_skirt(out, r + 1, c, r + 1, c + 1);
            if(cell_left_out(r, c - 1))
                push_skirt(out, r, c, r + 1, c);
            if(cell_left_out(r, c + 1))
                push_skirt(out, r, c + 1, r + 1, c + 1);
        }}

        block.count = out->nindices - block.first;
        if(block.count == 0)
            continue;
        float x = s_borders.origin.x - bc * CHUNK_UNITS, z = s_borders.origin.z + br * CHUNK_UNITS;
        block.bounds = (struct aabb){
            .x_min = x - CHUNK_UNITS, .x_max = x,
            .y_min = low,             .y_max = high,
            .z_min = z,               .z_max = z + CHUNK_UNITS
        };
        block.has_water = low < -Y_COORDS_PER_TILE / 2.0f;
        s_borders.blocks[s_borders.nblocks++] = block;
    }}
}

/* A wang tile's edges have one of two colours each, and opposing pairs differ 
 * together: so every tile follows from one bit at each of its corners, with
 * an edge's colour telling if the bits at its ends differ.
 */
static int wang_idx_for_corners(int nw, int ne, int sw, int se)
{
    /* By the left edge being yellow and the top, right and bottom ones red, yellow, red */
    static const int indices[2][2][2] = {
        {{1, 7}, {6, 0}},
        {{3, 5}, {4, 2}},
    };
    int left = nw ^ sw, top = nw ^ ne, right = ne ^ se;
    return indices[left][top][right];
}

static int wang_edge(int wang_idx, enum tile_side side)
{
    static const unsigned char yellow_left = 0x3c, red_top = 0x55, yellow_right = 0xa5, red_bot = 0xcc;
    switch(side) {
    case TILE_SIDE_LEFT:  return (yellow_left  >> wang_idx) & 0x1;
    case TILE_SIDE_TOP:   return (red_top      >> wang_idx) & 0x1;
    case TILE_SIDE_RIGHT: return (yellow_right >> wang_idx) & 0x1;
    default:              return (red_bot      >> wang_idx) & 0x1;
    }
}

/* The bits at the corners of the tiles of the widened map. Those along the 
 * edge of the map are dictated by its tiles.
 */
static unsigned char *make_wang_corners(const struct map *map)
{
    const int h = tiles_high(map), w = tiles_wide(map);
    const int stride = w + 2 * TILES_PER_CHUNK_WIDTH + 1;
    const int nrows = h + 2 * TILES_PER_CHUNK_HEIGHT + 1;
    unsigned char *ret = PF_MALLOC(stride * nrows);
    if(!ret)
        return NULL;

    for(int r = 0; r < nrows; r++) {
    for(int c = 0; c < stride; c++) {
        ret[r * stride + c] = Border_Hash(r - TILES_PER_CHUNK_HEIGHT, c - TILES_PER_CHUNK_WIDTH) & 0x1;
    }}

    unsigned char *base = ret + TILES_PER_CHUNK_HEIGHT * stride + TILES_PER_CHUNK_WIDTH;
    for(int c = 0; c < w; c++) {
        base[c + 1] = base[c] ^ wang_edge(map_tile(map, 0, c)->wang_idx, TILE_SIDE_TOP);
    }
    for(int r = 0; r < h; r++) {
        base[(r + 1) * stride] = base[r * stride] 
            ^ wang_edge(map_tile(map, r, 0)->wang_idx, TILE_SIDE_LEFT);
        base[(r + 1) * stride + w] = base[r * stride + w] 
            ^ wang_edge(map_tile(map, r, w - 1)->wang_idx, TILE_SIDE_RIGHT);
    }
    for(int c = 0; c < w - 1; c++) {
        base[h * stride + c + 1] = base[h * stride + c] 
            ^ wang_edge(map_tile(map, h - 1, c)->wang_idx, TILE_SIDE_BOT);
    }
    return ret;
}

/* An index past either end of the map, reflected back into it */
static int mirrored(int idx, int size)
{
    if(idx < 0)
        idx = -1 - idx;
    if(idx >= size)
        idx = 2 * size - 1 - idx;
    return CLAMP(idx, 0, size - 1);
}

/* The tile that carries the edge of the map on outwards. Its height does not 
 * change in that direction, and it looks as the tile as far from the edge on 
 * the inside, as long as that is not the bed of a lake beside dry land.
 */
static struct tile outer_tile(const struct map *map, int r, int c)
{
    const int h = tiles_high(map), w = tiles_wide(map);
    int edge_r = CLAMP(r, 0, h - 1), edge_c = CLAMP(c, 0, w - 1);
    const struct tile *edge = map_tile(map, edge_r, edge_c);

    int nw = M_Tile_NWHeight(edge), ne = M_Tile_NEHeight(edge);
    int sw = M_Tile_SWHeight(edge), se = M_Tile_SEHeight(edge);
    int first, second;
    bool along_columns = (c == edge_c);

    if(along_columns) {
        first = (r < 0) ? nw : sw;
        second = (r < 0) ? ne : se;
    }else if(r == edge_r) {
        first = (c < 0) ? nw : ne;
        second = (c < 0) ? sw : se;
    }else{
        first = (r < 0) ? ((c < 0) ? nw : ne) : ((c < 0) ? sw : se);
        second = first;
    }

    const struct tile *inner = map_tile(map, mirrored(r, h), mirrored(c, w));
    bool alike = (inner->base_height < 0) == (edge->base_height < 0);

    struct tile ret = alike ? *inner : *edge;
    ret.cover = TILE_COVER_NONE;
    ret.pathable = false;
    ret.base_height = MIN(first, second);
    ret.ramp_height = abs(first - second);
    if(first == second)
        ret.type = TILETYPE_FLAT;
    else if(along_columns)
        ret.type = (first > second) ? TILETYPE_RAMP_EW : TILETYPE_RAMP_WE;
    else
        ret.type = (first > second) ? TILETYPE_RAMP_SN : TILETYPE_RAMP_NS;
    return ret;
}

/* A copy of the map with a chunk more on each side. Only the chunks along the 
 * edge are filled in.
 */
static struct map *make_widened_map(const struct map *map)
{
    unsigned char *corners = make_wang_corners(map);
    if(!corners)
        return NULL;

    const int rows = map->height + 2, cols = map->width + 2;
    struct map *ret = PF_CALLOC(1, sizeof(struct map) + (size_t)rows * cols * sizeof(struct pfchunk));
    if(!ret)
        goto out;

    ret->width = cols;
    ret->height = rows;
    const int stride = tiles_wide(map) + 2 * TILES_PER_CHUNK_WIDTH + 1;

    for(int cr = 0; cr < rows; cr++) {
    for(int cc = 0; cc < cols; cc++) {

        struct pfchunk *chunk = &ret->chunks[cr * cols + cc];
        bool outer = (cr == 0 || cr == rows - 1 || cc == 0 || cc == cols - 1);
        if(!outer) {
            bool edge = (cr == 1 || cr == rows - 2 || cc == 1 || cc == cols - 2);
            if(edge)
                *chunk = map->chunks[(cr - 1) * map->width + (cc - 1)];
            continue;
        }

        for(int i = 0; i < CHUNK_TILES; i++) {
            int r = cr * TILES_PER_CHUNK_HEIGHT + i / TILES_PER_CHUNK_WIDTH;
            int c = cc * TILES_PER_CHUNK_WIDTH  + i % TILES_PER_CHUNK_WIDTH;
            const unsigned char *corner = &corners[r * stride + c];
            chunk->tiles[i] = outer_tile(map, r - TILES_PER_CHUNK_HEIGHT, c - TILES_PER_CHUNK_WIDTH);
            chunk->tiles[i].wang_idx = wang_idx_for_corners(
                corner[0], corner[1], corner[stride], corner[stride + 1]);
        }
    }}
out:
    PF_FREE(corners);
    return ret;
}

static size_t strip_band_sections(int length)
{
    return (length + SECTION_LEN - 1) / SECTION_LEN;
}

static size_t strip_num_sections(const struct map *map)
{
    return 2 * strip_band_sections(tiles_wide(map) + 2 * BORDER_STRIP_TILES)
         + 2 * strip_band_sections(tiles_high(map));
}

/* One side of the strip, as sections of as many tiles as a chunk has. The 
 * rows and columns are relative to the map.
 */
static void push_strip_band(struct border_build *out, int r0, int c0, int nrows, int ncols)
{
    const struct map *map = s_borders.map;
    const bool along_columns = (ncols > nrows || nrows == BORDER_STRIP_TILES);
    const int length = along_columns ? ncols : nrows;

    for(int start = 0; start < length; start += SECTION_LEN) {

        int len = MIN(SECTION_LEN, length - start);
        int r = along_columns ? r0 : r0 + start, c = along_columns ? c0 + start : c0;
        int nr = along_columns ? nrows : len, nc = along_columns ? len : ncols;

        struct border_part *part = &s_borders.sections[s_borders.nsections++];
        part->first = out->ntiles;
        part->count = nr * nc;

        for(int i = 0; i < part->count; i++) {
            int tr = r + i / nc + TILES_PER_CHUNK_HEIGHT, tc = c + i % nc + TILES_PER_CHUNK_WIDTH;
            out->tiles[out->ntiles++] = (struct tile_desc){
                tr / TILES_PER_CHUNK_HEIGHT, tc / TILES_PER_CHUNK_WIDTH,
                tr % TILES_PER_CHUNK_HEIGHT, tc % TILES_PER_CHUNK_WIDTH
            };
        }
        out->section_ntiles[out->nsections++] = part->count;

        part->bounds = (struct aabb){
            .x_min = map->pos.x - (c + nc) * X_COORDS_PER_TILE,
            .x_max = map->pos.x - c * X_COORDS_PER_TILE,
            /* The range of heights a map can have */
            .y_min = -10.0f * Y_COORDS_PER_TILE,
            .y_max = 25.0f * Y_COORDS_PER_TILE,
            .z_min = map->pos.z + r * Z_COORDS_PER_TILE,
            .z_max = map->pos.z + (r + nr) * Z_COORDS_PER_TILE
        };
        part->has_water = s_borders.edge_water;
    }
}

/* The tiles at the edge of the map blend with those outside it */
static void push_edge_tiles(struct border_build *out)
{
    const struct map *map = s_borders.map;
    for(int cr = 0; cr < map->height; cr++) {
    for(int cc = 0; cc < map->width; cc++) {

        size_t first = out->nedge_tiles;
        for(int i = 0; i < CHUNK_TILES; i++) {
            int r = i / TILES_PER_CHUNK_WIDTH, c = i % TILES_PER_CHUNK_WIDTH;
            int gr = cr * TILES_PER_CHUNK_HEIGHT + r, gc = cc * TILES_PER_CHUNK_WIDTH + c;
            if(gr != 0 && gr != tiles_high(map) - 1 && gc != 0 && gc != tiles_wide(map) - 1)
                continue;
            out->edge_tiles[out->nedge_tiles++] = (struct tile_desc){cr + 1, cc + 1, r, c};
        }
        if(out->nedge_tiles > first) {
            struct border_edge_chunk *chunk = &out->edge_chunks[out->nedge_chunks++];
            chunk->rprivate = map->chunks[cr * map->width + cc].render_private;
            chunk->count = out->nedge_tiles - first;
        }
    }}
}

static int most_common(const int counts[MAX_NUM_MATS], int fallback)
{
    int ret = -1;
    for(int i = 0; i < MAX_NUM_MATS; i++) {
        if(counts[i] > 0 && (ret < 0 || counts[i] > counts[ret]))
            ret = i;
    }
    return (ret < 0) ? fallback : ret;
}

static int first_material(const char *const textures[], size_t count, int fallback)
{
    for(int i = 0; i < count; i++) {
        int ret = M_MaterialIndexForTexture(s_borders.map, textures[i]);
        if(ret >= 0)
            return ret;
    }
    return fallback;
}

/* On maps without any of the textures it is made of what most cliffs are. Under
 * water it is made of what most of the beds at the edge are.
 */
static void pick_materials(void)
{
    const struct map *map = s_borders.map;
    int steep[MAX_NUM_MATS] = {0}, bed[MAX_NUM_MATS] = {0};

    int nedge = 2 * (tiles_high(map) + tiles_wide(map));
    for(int i = 0; i < nedge; i++) {
        int from, to;
        const struct tile *tile = edge_tile(map, i, &from, &to);
        if(tile->top_mat_idx < 0 || tile->top_mat_idx >= MAX_NUM_MATS)
            continue;
        if(MIN(from, to) < 0)
            bed[tile->top_mat_idx]++;
    }
    for(int i = 0; i < map->width * map->height; i++) {
    for(int j = 0; j < CHUNK_TILES; j++) {
        const struct tile *tile = &map->chunks[i].tiles[j];
        if(tile->ramp_height < 2 || tile->type == TILETYPE_FLAT)
            continue;
        if(tile->sides_mat_idx >= 0 && tile->sides_mat_idx < MAX_NUM_MATS)
            steep[tile->sides_mat_idx]++;
    }}
    s_borders.mats[0] = first_material(s_ground_textures, ARR_SIZE(s_ground_textures),
        most_common(steep, map_tile(map, 0, 0)->sides_mat_idx));
    s_borders.mats[2] = most_common(bed, s_borders.mats[0]);
    s_borders.mats[1] = first_material(s_patch_textures, ARR_SIZE(s_patch_textures), s_borders.mats[0]);
}

static struct border_build *build_alloc(void)
{
    const struct map *map = s_borders.map;
    const int h = tiles_high(map), w = tiles_wide(map);
    size_t ncells = (size_t)(s_borders.nrows - 1) * (s_borders.ncols - 1);
    size_t nskirts = 2 * (h + w + 4 * BORDER_STRIP_TILES) * X_COORDS_PER_TILE / BORDER_CELL;
    size_t nedge = 2 * (h + w);

    struct border_build *ret = PF_CALLOC(1, sizeof(struct border_build));
    if(!ret)
        return NULL;

    ret->map_pos = (vec2_t){map->pos.x, map->pos.z};
    ret->width = s_borders.width;
    ret->height = s_borders.height;
    ret->nrows = s_borders.nrows;
    ret->ncols = s_borders.ncols;
    ret->verts = PF_MALLOC((s_borders.nrows * s_borders.ncols + nskirts * 2) * sizeof(struct border_vert));
    ret->indices = PF_MALLOC((ncells * 6 + nskirts * 12) * sizeof(uint32_t));
    ret->tiles = PF_MALLOC(strip_num_sections(map) * CHUNK_TILES * sizeof(struct tile_desc));
    ret->section_ntiles = PF_MALLOC(strip_num_sections(map) * sizeof(size_t));
    ret->edge_tiles = PF_MALLOC(nedge * sizeof(struct tile_desc));
    ret->edge_chunks = PF_MALLOC(map->width * map->height * sizeof(struct border_edge_chunk));
    ret->widened = make_widened_map(map);

    if(!ret->verts || !ret->indices || !ret->tiles || !ret->section_ntiles 
    || !ret->edge_tiles || !ret->edge_chunks || !ret->widened) {
        M_Borders_FreeBuild(ret);
        return NULL;
    }
    return ret;
}

static void rebuild(void)
{
    const struct map *map = s_borders.map;
    if(!make_heights())
        return;
    struct border_build *build = build_alloc();
    if(!build)
        return;

    pick_materials();
    make_ground(build);

    const int h = tiles_high(map), w = tiles_wide(map), depth = BORDER_STRIP_TILES;
    s_borders.nsections = 0;
    push_strip_band(build, -depth, -depth, depth, w + 2 * depth);
    push_strip_band(build, h, -depth, depth, w + 2 * depth);
    push_strip_band(build, 0, -depth, h, depth);
    push_strip_band(build, 0, w, h, depth);
    assert(s_borders.nsections == strip_num_sections(map));
    push_edge_tiles(build);

    R_PushCmd((struct rcmd){
        .func = R_GL_Borders_Build,
        .nargs = 1,
        .args = { build }
    });

    for(int cr = 0; cr < map->height; cr++) {
    for(int cc = 0; cc < map->width; cc++) {
        if(cr == 0 || cr == map->height - 1 || cc == 0 || cc == map->width - 1)
            M_TerrainBake_MarkChunkStale(cr, cc);
    }}
}

static bool mountain_fits(const struct mountain *next)
{
    for(int i = 0; i < s_borders.nmountains; i++) {
        const struct mountain *curr = &s_borders.mountains[i];
        float dx = curr->inst.pos.x - next->inst.pos.x, dz = curr->inst.pos.z - next->inst.pos.z;
        float apart = 0.62f * (curr->radius + next->radius);
        if(dx * dx + dz * dz < apart * apart)
            return false;
    }
    return true;
}

static bool dry_around(float right, float down, float radius)
{
    return ground_height_at(right, down) >= 0.0f
        && ground_height_at(right - radius, down) >= 0.0f
        && ground_height_at(right + radius, down) >= 0.0f
        && ground_height_at(right, down - radius) >= 0.0f
        && ground_height_at(right, down + radius) >= 0.0f;
}

/* Slants a mountain like the ground under it, then lowers it until no part of 
 * the outline of its foot is over the ground. It is made taller by as much, so
 * that its top stays where it would be over the ground at its middle.
 */
static void mountain_root(struct mountain *curr)
{
    const struct doodad_model *model = &s_models[curr->model];
    const vec3_t map_pos = s_borders.map->pos;
    struct border_doodad *inst = &curr->inst;
    const float half_x = model->half_x * inst->scale_xz, half_z = model->half_z * inst->scale_xz;
    const float cosine = cosf(inst->turn), sine = sinf(inst->turn);

    float grounds[ROOT_SAMPLES][ROOT_SAMPLES];
    float sum = 0.0f, sum_x = 0.0f, sum_z = 0.0f, squares = 0.0f;
    int count = 0;

    /* The points go from -1 to 1 over the foot, which is about an ellipse */
    #define ROOT_POINT(_i) (2.0f * (_i) / (ROOT_SAMPLES - 1) - 1.0f)

    for(int i = 0; i < ROOT_SAMPLES; i++) {
    for(int j = 0; j < ROOT_SAMPLES; j++) {
        float x = ROOT_POINT(i), z = ROOT_POINT(j);
        float dx = cosine * x * half_x - sine   * z * half_z;
        float dz = sine   * x * half_x + cosine * z * half_z;
        grounds[i][j] = ground_height_at(map_pos.x - (inst->pos.x + dx), inst->pos.z + dz - map_pos.z);
        if(x * x + z * z > 1.0f)
            continue;
        sum += grounds[i][j];
        sum_x += grounds[i][j] * x;
        sum_z += grounds[i][j] * z;
        squares += x * x;
        count++;
    }}

    const float mean = sum / count, rise_x = sum_x / squares, rise_z = sum_z / squares;
    float gap = 0.0f;
    for(int i = 0; i < ROOT_SAMPLES; i++) {
    for(int j = 0; j < ROOT_SAMPLES; j++) {
        float x = ROOT_POINT(i), z = ROOT_POINT(j), out = x * x + z * z;
        if(out < 0.3f || out > 1.35f)
            continue;
        gap = MAX(gap, mean + rise_x * x + rise_z * z - grounds[i][j]);
    }}
    #undef ROOT_POINT

    const float along_x = rise_x / half_x, along_z = rise_z / half_z;
    inst->slope = (vec2_t){cosine * along_x - sine * along_z, sine * along_x + cosine * along_z};
    inst->pos.y = mean - gap - MOUNTAIN_SINK * inst->scale_y;

    const float middle = grounds[ROOT_SAMPLES / 2][ROOT_SAMPLES / 2];
    inst->scale_y = CLAMP(inst->scale_y + middle - mean + gap, inst->scale_y, MAX_STRETCH * inst->scale_y);
}

struct mountain_row{
    int   tries;
    bool  only_dry;
    float near_dist, far_dist;
    /* No closer to the map than this with any part */
    float clearance;
    float min_height, max_height;
};

static void place_mountain_row(const struct mountain_row *row, uint32_t state)
{
    const struct map *map = s_borders.map;

    for(int i = 0; i < row->tries; i++) {

        float right = next_frand(&state) * (s_borders.width  + 2 * BORDER_DEPTH) - BORDER_DEPTH;
        float down  = next_frand(&state) * (s_borders.height + 2 * BORDER_DEPTH) - BORDER_DEPTH;
        float turn = next_frand(&state) * 2.0f * M_PI;
        float size = 0.7f + 0.6f * next_frand(&state);
        float slim = 0.8f + 0.35f * next_frand(&state);
        int model = next_rand(&state) % BORDER_MOUNTAIN_MODELS;

        float dist = edge_distance(right, down);
        if(dist < row->near_dist || dist > row->far_dist || !s_models[model].rprivate)
            continue;

        float ground = ground_height_at(right, down);
        float outward = (dist - row->near_dist) / (row->far_dist - row->near_dist);
        float height = size * (row->min_height + (row->max_height - row->min_height) * outward);
        height = MIN(height, MAX_RISE * dist - MAX(ground, 0.0f));
        if(height < PEAK_MIN_HEIGHT / 2.0f)
            continue;
        float radius = MAX(s_models[model].half_x, s_models[model].half_z) * height * slim;
        if(dist - radius < row->clearance)
            continue;
        if(row->only_dry && !dry_around(right, down, radius))
            continue;

        struct mountain next = {
            .inst = {
                .pos = {map->pos.x - right, 0.0f, map->pos.z + down},
                .turn = turn,
                .scale_xz = height * slim,
                .scale_y = height
            },
            .radius = radius,
            .model = model
        };
        if(!mountain_fits(&next))
            continue;
        mountain_root(&next);

        struct mountain *grown = PF_REALLOC(s_borders.mountains, 
            (s_borders.nmountains + 1) * sizeof(struct mountain));
        if(!grown)
            return;
        s_borders.mountains = grown;
        s_borders.mountains[s_borders.nmountains++] = next;
    }
}

static void place_mountains(void)
{
    const struct map *map = s_borders.map;
    uint32_t state = 7919u + map->width * 131u + map->height;
    s_borders.nmountains = 0;

    place_mountain_row(&(struct mountain_row){
        .tries = MOUNTAIN_TRIES,
        .near_dist = MOUNTAIN_NEAR, .far_dist = MOUNTAIN_FAR,
        .clearance = MOUNTAIN_CLEARANCE,
        .min_height = MOUNTAIN_MIN_HEIGHT, .max_height = MOUNTAIN_MAX_HEIGHT
    }, state);
    place_mountain_row(&(struct mountain_row){
        .tries = PEAK_TRIES,
        .only_dry = true,
        .near_dist = PEAK_NEAR, .far_dist = MOUNTAIN_NEAR,
        .clearance = PEAK_CLEARANCE,
        .min_height = PEAK_MIN_HEIGHT, .max_height = MOUNTAIN_MIN_HEIGHT
    }, state + 1);
}

static struct aabb mountain_bounds(const struct mountain *curr)
{
    const vec3_t pos = curr->inst.pos;
    const float slant = PFM_Vec2_Len((vec2_t*)&curr->inst.slope) * curr->radius;
    return (struct aabb){
        .x_min = pos.x - curr->radius, .x_max = pos.x + curr->radius,
        .y_min = pos.y - slant,        .y_max = pos.y + curr->inst.scale_y + slant,
        .z_min = pos.z - curr->radius, .z_max = pos.z + curr->radius
    };
}

/* As 'border_patches' in terrain-shadowed.glsl: where it is high, the ground 
 * has a patch of another material
 */
static float ground_patches(float x, float z)
{
    x += 500.0f;
    z += 500.0f;
    return noise_at(z / 70.0f, x / 70.0f) * 0.6f + noise_at(z / 27.0f + 40.0f, x / 27.0f + 40.0f) * 0.25f
         + noise_at(z / 9.0f + 80.0f, x / 9.0f + 80.0f) * 0.15f;
}

static int rock_cells_wide(void)
{
    return ceilf((s_borders.width + 2 * BORDER_DEPTH) / ROCK_CELL);
}

static int rock_cells_high(void)
{
    return ceilf((s_borders.height + 2 * BORDER_DEPTH) / ROCK_CELL);
}

/* Slanted like the ground it is on, with a lean of its own */
static void place_rock(float right, float down, float size, uint32_t *state)
{
    const struct map *map = s_borders.map;
    int model = next_rand(state) % ROCK_SHAPES + (size < ROCK_DETAIL_SIZE ? ROCK_SHAPES : 0);
    float turn = next_frand(state) * 2.0f * M_PI;
    float flat = 0.7f + 0.45f * next_frand(state);
    float lean_x = 0.3f * (next_frand(state) - 0.5f), lean_z = 0.3f * (next_frand(state) - 0.5f);

    float dist = edge_distance(right, down);
    float ground = ground_height_at(right, down);
    if(dist - size < ROCK_NEAR || dist > ROCK_FAR || ground < 0.5f)
        return;
    if(!s_models[BORDER_MOUNTAIN_MODELS + model].rprivate)
        return;

    if(s_borders.nrocks == s_borders.max_rocks) {
        size_t max = MAX(2 * s_borders.max_rocks, 256);
        struct rock *grown = PF_REALLOC(s_borders.rocks, max * sizeof(struct rock));
        if(!grown)
            return;
        s_borders.rocks = grown;
        s_borders.max_rocks = max;
    }
    float rise_right = (ground_height_at(right + size, down) - ground_height_at(right - size, down)) / (2.0f * size);
    float rise_down  = (ground_height_at(right, down + size) - ground_height_at(right, down - size)) / (2.0f * size);
    s_borders.rocks[s_borders.nrocks++] = (struct rock){
        .inst = {
            .pos = {map->pos.x - right, ground - ROCK_SINK * size * flat, map->pos.z + down},
            .turn = turn,
            .scale_xz = size,
            .scale_y = size * flat,
            .slope = {-rise_right + lean_x, rise_down + lean_z}
        },
        .cell = (int)((down + BORDER_DEPTH) / ROCK_CELL) * rock_cells_wide() 
              + (int)((right + BORDER_DEPTH) / ROCK_CELL),
        .model = model
    };
}

/* A large rock and what broke off it, the smaller the farther away */
static void place_heap(float right, float down, float size, uint32_t *state)
{
    place_rock(right, down, size, state);
    int count = 4 + next_rand(state) % 8;
    for(int i = 0; i < count; i++) {
        float angle = next_frand(state) * 2.0f * M_PI, out = next_frand(state);
        float piece = size * (0.14f + 0.45f * (1.0f - out) * next_frand(state));
        float apart = size * (0.9f + 2.4f * out);
        place_rock(right + cosf(angle) * apart, down + sinf(angle) * apart, MAX(piece, 1.1f), state);
    }
}

static int compare_rocks(const void *a, const void *b)
{
    const struct rock *first = a, *second = b;
    if(first->cell != second->cell)
        return first->cell - second->cell;
    return first->model - second->model;
}

static void sort_rocks(void)
{
    if(!s_borders.cells) {
        size_t ncells = rock_cells_wide() * rock_cells_high();
        s_borders.cells = PF_MALLOC(ncells * sizeof(struct rock_cell));
        s_borders.ncells = s_borders.cells ? ncells : 0;
    }
    if(s_borders.ncells == 0)
        return;
    memset(s_borders.cells, 0, s_borders.ncells * sizeof(struct rock_cell));
    if(s_borders.nrocks == 0)
        return;
    qsort(s_borders.rocks, s_borders.nrocks, sizeof(struct rock), compare_rocks);

    for(int i = 0; i < s_borders.nrocks; i++) {
        const struct rock *rock = &s_borders.rocks[i];
        const vec3_t pos = rock->inst.pos;
        /* None of the models is longer than this from its middle */
        const float reach = 2.0f * rock->inst.scale_xz;
        struct rock_cell *cell = &s_borders.cells[rock->cell];
        if(i == 0 || rock->cell != rock[-1].cell) {
            cell->first = i;
            cell->bounds = (struct aabb){pos.x, pos.x, pos.y, pos.y, pos.z, pos.z};
        }
        cell->count[rock->model]++;
        cell->bounds.x_min = MIN(cell->bounds.x_min, pos.x - reach);
        cell->bounds.x_max = MAX(cell->bounds.x_max, pos.x + reach);
        cell->bounds.y_min = MIN(cell->bounds.y_min, pos.y - reach);
        cell->bounds.y_max = MAX(cell->bounds.y_max, pos.y + reach);
        cell->bounds.z_min = MIN(cell->bounds.z_min, pos.z - reach);
        cell->bounds.z_max = MAX(cell->bounds.z_max, pos.z + reach);
    }
}

/* Where rocks would come to lie: in heaps at the feet of the mountains, and as
 * loose stones on the patches of scree. Boulders on their own are rare.
 */
static void place_rocks(void)
{
    const struct map *map = s_borders.map;
    uint32_t state = 104729u + map->width * 131u + map->height;
    s_borders.nrocks = 0;

    for(int i = 0; i < s_borders.nmountains; i++) {
        const struct mountain *curr = &s_borders.mountains[i];
        const struct border_doodad *inst = &curr->inst;
        const float half_x = s_models[curr->model].half_x * inst->scale_xz;
        const float half_z = s_models[curr->model].half_z * inst->scale_xz;
        const float cosine = cosf(inst->turn), sine = sinf(inst->turn);
        int nheaps = M_PI * (half_x + half_z) / HEAP_SPACING;

        for(int j = 0; j < nheaps; j++) {
            float angle = next_frand(&state) * 2.0f * M_PI;
            float out = 0.88f + 0.34f * next_frand(&state);
            float x = cosf(angle) * half_x * out, z = sinf(angle) * half_z * out;
            float right = map->pos.x - (inst->pos.x + cosine * x - sine * z);
            float down = inst->pos.z + sine * x + cosine * z - map->pos.z;
            float size = (3.0f + 5.0f * next_frand(&state)) * CLAMP(inst->scale_xz / 90.0f, 0.6f, 1.8f);
            place_heap(right, down, size, &state);
        }
    }

    const float wide = s_borders.width + 2 * ROCK_FAR, high = s_borders.height + 2 * ROCK_FAR;
    int nstones = wide * high / STONE_AREA, nboulders = wide * high / BOULDER_AREA;
    for(int i = 0; i < nstones; i++) {
        float right = next_frand(&state) * wide - ROCK_FAR, down = next_frand(&state) * high - ROCK_FAR;
        float size = next_frand(&state);
        if(ground_patches(map->pos.x - right, map->pos.z + down) < 0.60f)
            continue;
        place_rock(right, down, 1.2f + 3.0f * size * size * size, &state);
    }
    for(int i = 0; i < nboulders; i++) {
        float right = next_frand(&state) * wide - ROCK_FAR, down = next_frand(&state) * high - ROCK_FAR;
        place_heap(right, down, 3.0f + 4.0f * next_frand(&state), &state);
    }
    sort_rocks();
}

static size_t add_visible_mountains(const struct frustum *frustum, struct scene_borders *out)
{
    size_t ret = 0;
    for(int model = 0; model < BORDER_MOUNTAIN_MODELS; model++) {
        for(int i = 0; i < s_borders.nmountains; i++) {
            const struct mountain *curr = &s_borders.mountains[i];
            if(curr->model != model)
                continue;
            struct aabb bounds = mountain_bounds(curr);
            if(!C_FrustumAABBIntersectionExact(frustum, &bounds))
                continue;
            out->doodads[ret++] = curr->inst;
            out->ndoodads[model]++;
        }
    }
    return ret;
}

/* Returns how many rocks the cells in view have */
static size_t find_visible_rocks(const struct frustum *frustum, vec3_t cam_pos)
{
    size_t ret = 0;
    for(int i = 0; i < s_borders.ncells; i++) {
        struct rock_cell *cell = &s_borders.cells[i];
        const struct aabb *bounds = &cell->bounds;
        size_t count = 0;
        for(int j = 0; j < BORDER_ROCK_MODELS; j++) {
            count += cell->count[j];
        }
        float dx = MAX(MAX(bounds->x_min - cam_pos.x, cam_pos.x - bounds->x_max), 0.0f);
        float dz = MAX(MAX(bounds->z_min - cam_pos.z, cam_pos.z - bounds->z_max), 0.0f);
        cell->visible = count > 0 && dx * dx + dz * dz < ROCK_DRAW_DISTANCE * ROCK_DRAW_DISTANCE
                     && C_FrustumAABBIntersectionExact(frustum, bounds);
        ret += cell->visible ? count : 0;
    }
    return ret;
}

static void add_visible_rocks(size_t first, struct scene_borders *out)
{
    for(int model = 0; model < BORDER_ROCK_MODELS; model++) {
        for(int i = 0; i < s_borders.ncells; i++) {
            const struct rock_cell *cell = &s_borders.cells[i];
            if(!cell->visible)
                continue;
            size_t from = cell->first;
            for(int j = 0; j < model; j++) {
                from += cell->count[j];
            }
            for(int j = 0; j < cell->count[model]; j++) {
                out->doodads[first++] = s_borders.rocks[from + j].inst;
            }
            out->ndoodads[BORDER_MOUNTAIN_MODELS + model] += cell->count[model];
        }
    }
}

static bool shown(void)
{
    struct sval setting;
    ss_e status = Settings_Get("pf.video.map_borders", &setting);
    assert(status == SS_OKAY);
    return s_borders.map && setting.as_bool;
}

/* As the camera's own, but as far as the borders are drawn */
static void far_frustum(const struct camera *cam, struct frustum *out)
{
    STALLOC(char, copy, g_sizeof_camera);
    memcpy(copy, cam, g_sizeof_camera);
    struct camera *far_cam = (struct camera*)copy;
    Camera_SetDrawDistance(far_cam, Camera_GetFarDistance(cam));
    Camera_MakeFrustum(far_cam, out);
    STFREE(copy);
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void M_Borders_FreeBuild(struct border_build *build)
{
    PF_FREE(build->verts);
    PF_FREE(build->indices);
    PF_FREE(build->tiles);
    PF_FREE(build->section_ntiles);
    PF_FREE(build->edge_tiles);
    PF_FREE(build->edge_chunks);
    PF_FREE(build->widened);
    PF_FREE(build);
}

bool M_Borders_Init(const struct map *map)
{
    ASSERT_IN_MAIN_THREAD();
    assert(!s_borders.map);

    s_borders.width = map->width * CHUNK_UNITS;
    s_borders.height = map->height * CHUNK_UNITS;
    s_borders.origin = (vec2_t){map->pos.x + BORDER_DEPTH, map->pos.z - BORDER_DEPTH};
    s_borders.nrows = map->height * CELLS_PER_CHUNK + 2 * MARGIN_CELLS + 1;
    s_borders.ncols = map->width  * CELLS_PER_CHUNK + 2 * MARGIN_CELLS + 1;

    size_t nblocks = (map->width + 2 * BORDER_CHUNKS) * (map->height + 2 * BORDER_CHUNKS);
    s_borders.heights = PF_MALLOC(s_borders.nrows * s_borders.ncols * sizeof(float));
    s_borders.blocks = PF_MALLOC(nblocks * sizeof(struct border_part));
    s_borders.sections = PF_MALLOC(strip_num_sections(map) * sizeof(struct border_part));
    if(!s_borders.heights || !s_borders.blocks || !s_borders.sections) {
        M_Borders_Shutdown();
        return false;
    }
    s_borders.map = map;

    void *rprivates[BORDER_MODELS];
    for(int i = 0; i < BORDER_MODELS; i++) {
        bool loaded = AL_PreloadPFObj(s_models[i].dir, s_models[i].pfobj);
        s_models[i].rprivate = loaded ? AL_RenderPrivateForName(s_models[i].dir, s_models[i].pfobj) : NULL;
        rprivates[i] = s_models[i].rprivate;
    }
    R_PushCmd((struct rcmd){
        .func = R_GL_Borders_SetModels,
        .nargs = 1,
        .args = { R_PushArg(rprivates, sizeof(rprivates)) }
    });

    rebuild();
    place_mountains();
    place_rocks();
    return true;
}

void M_Borders_Shutdown(void)
{
    ASSERT_IN_MAIN_THREAD();

    if(s_borders.map) {
        R_PushCmd((struct rcmd){ .func = R_GL_Borders_Shutdown });
    }
    PF_FREE(s_borders.heights);
    PF_FREE(s_borders.blocks);
    PF_FREE(s_borders.sections);
    PF_FREE(s_borders.mountains);
    PF_FREE(s_borders.rocks);
    PF_FREE(s_borders.cells);
    memset(&s_borders, 0, sizeof(s_borders));
    Camera_SetMinFarDistance(0.0f);
}

void M_Borders_UpdateTile(struct tile_desc td)
{
    const struct map *map = s_borders.map;
    if(!map)
        return;
    int r = td.chunk_r * TILES_PER_CHUNK_HEIGHT + td.tile_r;
    int c = td.chunk_c * TILES_PER_CHUNK_WIDTH + td.tile_c;
    if(r > 1 && r < tiles_high(map) - 2 && c > 1 && c < tiles_wide(map) - 2)
        return;
    s_borders.settle = SETTLE_FRAMES;
}

bool M_Borders_WaterMaybeVisible(const struct camera *cam)
{
    if(!s_borders.edge_water || !shown())
        return false;

    struct frustum frustum;
    far_frustum(cam, &frustum);
    for(int i = 0; i < s_borders.nblocks; i++) {
        const struct border_part *block = &s_borders.blocks[i];
        if(block->has_water && C_FrustumAABBIntersectionExact(&frustum, &block->bounds))
            return true;
    }
    return false;
}

size_t M_Borders_StripNear(const struct aabb *area, size_t maxout, int out[])
{
    size_t ret = 0;
    for(int i = 0; i < s_borders.nsections && ret < maxout; i++) {
        const struct aabb *bounds = &s_borders.sections[i].bounds;
        if(bounds->x_max <= area->x_min || bounds->x_min >= area->x_max
        || bounds->z_max <= area->z_min || bounds->z_min >= area->z_max)
            continue;
        out[ret++] = i;
    }
    return ret;
}

void M_Borders_Scene(const struct camera *cam, struct scene_borders *out)
{
    PERF_ENTER();
    ASSERT_IN_MAIN_THREAD();
    memset(out, 0, sizeof(*out));

    if(s_borders.settle > 0 && --s_borders.settle == 0) {
        rebuild();
        place_mountains();
        place_rocks();
    }

    out->shown = shown();
    Camera_SetMinFarDistance(out->shown ? BORDER_FAR : 0.0f);
    if(!out->shown)
        PERF_RETURN_VOID();

    const struct map *map = s_borders.map;
    out->hidden = G_Fog_InPicture();
    out->edge_water = s_borders.edge_water;
    out->map_min = (vec2_t){map->pos.x - s_borders.width, map->pos.z};
    out->map_max = (vec2_t){map->pos.x, map->pos.z + s_borders.height};
    memcpy(out->mats, s_borders.mats, sizeof(out->mats));

    out->block_first = R_AllocArg(s_borders.nblocks * sizeof(uint32_t));
    out->block_count = R_AllocArg(s_borders.nblocks * sizeof(uint32_t));
    out->sections = R_AllocArg(s_borders.nsections * sizeof(int));
    if(!out->block_first || !out->block_count || !out->sections) {
        out->shown = false;
        PERF_RETURN_VOID();
    }

    struct frustum frustum;
    far_frustum(cam, &frustum);
    for(int i = 0; i < s_borders.nblocks; i++) {
        const struct border_part *block = &s_borders.blocks[i];
        if(!C_FrustumAABBIntersectionExact(&frustum, &block->bounds))
            continue;
        out->block_first[out->nblocks] = block->first;
        out->block_count[out->nblocks++] = block->count;
    }
    for(int i = 0; i < s_borders.nsections; i++) {
        if(C_FrustumAABBIntersectionExact(&frustum, &s_borders.sections[i].bounds))
            out->sections[out->nsections++] = i;
    }

    /* Nothing of them shows as black as the ground is */
    if(out->hidden)
        PERF_RETURN_VOID();

    size_t nrocks = find_visible_rocks(&frustum, Camera_GetPos(cam));
    out->doodads = R_AllocArg(MAX(s_borders.nmountains + nrocks, 1) * sizeof(struct border_doodad));
    if(!out->doodads)
        PERF_RETURN_VOID();
    size_t nmountains = add_visible_mountains(&frustum, out);
    add_visible_rocks(nmountains, out);
    PERF_RETURN_VOID();
}
