/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2023-2026 Eduard Permyakov 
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

#define MEM_FILE_SYS MEM_SYS_MOVE
#define MEM_FILE_SUB MEM_SUB_MOVE_FORMATION

#include "formation.h"
#include "../game/public/game.h"
#include "move_private.h"
#include "../main.h"
#include "../event/public/event.h"
#include "../settings.h"
#include "../perf/public/perf.h"
#include "../camera/public/camera.h"
#include "../sched/public/sched.h"
#include "../sched/public/task.h"
#include "../map/public/map.h"
#include "../map/public/tile.h"
#include "../lib/public/vec.h"
#include "../lib/public/khash.h"
#include "../lib/public/queue.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/stalloc.h"
#include "../lib/public/attr.h"
#include "../lib/public/shared_ptr.h"
#include "../lib/public/hash64.h"
#include "../nav/public/nav.h"
#include "../render/public/render.h"
#include "../render/public/render_ctrl.h"
#include "../phys/public/collision.h"

#include <SDL.h>
#include <assert.h>

#include "../perf/public/mem.h"
#include "../lib/public/lockfree.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_MOVE, MEM_SUB_MOVE_FORMATION)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_MOVE, MEM_SUB_MOVE_FORMATION)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_MOVE, MEM_SUB_MOVE_FORMATION)

#define COLUMN_WIDTH_RATIO       (4.0f)
#define RANK_WIDTH_RATIO         (0.25f)
/* The formation field resolution is stepped up for formations with many
 * units, so that the cells and approach paths still fit in the field. The
 * cell arrival field resolution is always one more than the occupied field
 * resolution (odd + 1 = even, as required by the navigation flood fill).
 */
#define FIELD_RES_SMALL          (95)  /* Must be odd */
#define FIELD_RES_LARGE          (143) /* Must be odd */
#define FIELD_STEP_UP_UNITS      (160)
/* The field tasks' scratch kept for the next ones to use */
#define MAX_KEPT_SCRATCH         (32)
#define MAX_CHILDREN             (16)
/* The most units to a block of an order shared out among several formations, of a
 * wide shape and of a deep one, and the gap between blocks and their lines in cells */
#define WIDE_BLOCK_UNITS         (256)
#define DEEP_BLOCK_UNITS         (128)
#define BLOCK_GAP_CELLS          (2)
#define CELL_IDX(_r, _c, _ncols) ((_r) * (_ncols) + (_c))
#define ARR_SIZE(a)              (sizeof(a)/sizeof(a[0]))
#define MIN(a, b)                ((a) < (b) ? (a) : (b))
#define MAX(a, b)                ((a) > (b) ? (a) : (b))
#define CLAMP(a, min, max)       (MIN(MAX((a), (min)), (max)))
/* How far inside the placement field a shape must sit before the fit will
 * choose it, in tiles. Every cell is snapped to a tile, so a lattice which only
 * just fits has nowhere to put the rounding and comes out pinned to the edge.
 */
#define FIT_EDGE_MARGIN          (2)
#define UNIT_BUFFER_DIST         (1.0f)
#define MOVE_BUFFER_DIST         (5.0f)
#define SUBFORMATION_BUFFER_DIST (8.0f)
#define SIGNUM(x)                (((x) > 0) - ((x) < 0))
#define EPSILON                  (1.0f/1024)
#define FIELD_RECOMPUTE_INTERVAL (3.0f) /* seconds */
#define MAX_CELL_ASSIGNMENT_WORK (256)
/* A cell assignment is taken up from two ticks after its dispatch on. A cell
 * field is taken up a fixed number of ticks after its dispatch, or later when
 * more are due by then than the workers get through in a tick. Either is
 * waited for if it is not done by then.
 */
#define ASSIGNMENT_JOIN_TICKS    (2)
#define CELL_FIELD_JOIN_TICKS    (12)
#define CELL_FIELDS_PER_TICK     (300)
/* A formation blocks its units' tiles only once this fraction of them stands
 * on its cell, so that the ones still crossing the formation are not walled
 * out. The timeout releases a formation whose stragglers never make it.
 */
#define IDX(r, width, c)         (r * width + c)
#define FIELD_IDX3(_res, _l, _r, _c) \
    (((size_t)(_l) * (_res) * (_res)) + ((size_t)(_r) * (_res)) + (_c))
/* Cost of assigning an entity to an unplaced cell. Exceeds any real distance
 * cost by orders of magnitude, but is far enough from INT64_MAX that solver
 * arithmetic on sentinel entries cannot overflow.
 */
#define BIG_ASSIGNMENT_COST      (INT64_C(1) << 42)

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

#define CHK_TRUE_JMP(_pred, _label)     \
    do{                                 \
        if(!(_pred))                    \
            goto _label;                \
    }while(0)

enum cell_state{
    CELL_NOT_PLACED,
    CELL_OCCUPIED,
    CELL_NOT_OCCUPIED,
    CELL_NOT_USED
};

/* How much ground a cell claims when it is committed. A cell holds only its own
 * tile while its subformation is being laid out, and the full footprint once
 * that is done.
 */
enum cell_commit{
    COMMIT_NONE,
    COMMIT_TILE,
    COMMIT_FOOTPRINT
};

enum tile_state{
    TILE_FREE,
    TILE_VISITED,
    TILE_BLOCKED,
    TILE_ALLOCATED
};

enum direction{
    DIR_FRONT = (1 << 0),
    DIR_BACK = (1 << 1),
    DIR_LEFT = (1 << 2),
    DIR_RIGHT = (1 << 3)
};

struct coord{
    int r, c;
};

/* How the cell's member stands to it: on its way, walled out by its own side
 * and walking through it on the bounded pass, or given up on for good.
 */
enum cell_member_state{
    MEMBER_PENDING,
    MEMBER_STRAGGLER,
    MEMBER_CONCEDED
};

struct cell{
    enum cell_state state;
    enum cell_member_state member;
    /* The desired positoin of the cell based 
     * on the positions of the neighbouring 
     * cells and anchor.
     */
    vec2_t          ideal_raw;
    /* The ideal position binned to a tile.
     */
    vec2_t          ideal_binned;
    /* The final position of the cell, taking
     * into account map geometry and blockers.
     */
    vec2_t          pos;
};

struct range2d{
    int min_r, max_r;
    int min_c, max_c;
};

VEC_TYPE(cell, struct cell)
VEC_IMPL(static inline, cell, struct cell)

VEC_TYPE(tile, struct tile_desc)
VEC_IMPL(static inline, tile, struct tile_desc)

struct cell_field_work_input{
    enum nav_layer   layer;
    uint16_t         enemy_faction_mask;
    int              field_res;
    struct tile_desc cell_tile;
    struct tile_desc center_tile;
    struct tile_desc curr_tile;
};

struct cell_field_work{
    bool                         consumed;
    bool                         recompute_pending;
    /* The field missed an event-driven refresh while its unit was not
     * arriving to its cell; refreshed on demand once it is again.
     */
    bool                         stale;
    uint32_t                     last_update_ticks;
    struct refcounted_map       *map;
    uint32_t                     tid;
    uint32_t                     uid;
    struct future                future;
    /* The tick it was dispatched at, the tick it is due at, and when it was
     * done (join slack log)
     */
    uint64_t                     dispatch_tick;
    uint64_t                     due_tick;
    uint64_t                     done_pc;
    struct cell_field_work_input input;
    struct nav_cell_overlay      overlay;
    /* The ground's costs, of the subformation's cell_costs; NULL for a field that reads
     * the map's snapshot, which is not to be published over until it is done
     */
    const uint8_t               *costs;
    /* 4-bit-packed cell arrival flow fields, the latest written and the two
     * it alternates between, pointing into the owning subformation's
     * cell_rasters block. The one published is never written.
     */
    uint8_t                     *result;
    uint8_t                     *rasters[2];
};

VEC_TYPE(work, struct cell_field_work)
VEC_IMPL(static inline, work, struct cell_field_work)

KHASH_MAP_INIT_INT(assignment, struct coord)
KHASH_MAP_INIT_INT(reverse, uint32_t);
KHASH_MAP_INIT_INT(result, uint8_t*)

QUEUE_TYPE(coord, struct coord)
QUEUE_IMPL(static, coord, struct coord)

struct block_event{
    enum eventtype           type;
    struct entity_block_desc desc;
    uint32_t                 tick_recorded;
};

QUEUE_TYPE(event, struct block_event)
QUEUE_IMPL(static, event, struct block_event)

enum recompute_type{
    CELL_FIELD,
    CELL_FIXUP
};

struct cell_recompute_desc{
    enum recompute_type type;
    formation_id_t      fid;
    uint32_t            uid;
};

QUEUE_TYPE(cell_recompute, struct cell_recompute_desc)
QUEUE_IMPL(static, cell_recompute, struct cell_recompute_desc)

enum subformation_state{
    SUBFORMATION_COMPUTING_ASSIGNMENT,
    SUBFORMATION_READY
};

struct subformation{
    enum subformation_state state;
    /* Subformations are stored in an acyclic tree structure
     * and are placed relative to their parent with some constaints.
     */
    struct subformation *parent;
    size_t               nchildren;
    struct subformation *children[MAX_CHILDREN];
    float                unit_radius;
    enum nav_layer       layer;
    int                  faction_id;
    vec2_t               reachable_target;
    vec2_t               pos;
    vec2_t               orientation;
    size_t               nrows;
    size_t               ncols;
    /* Each bit correspongs to an index in the subformation array.
     * Indicates which lower-priority subformation cells should act
     * as blockers that the entities go around.
     */
    uint64_t             blocked;
    khash_t(entity)     *ents;
    /* Each cell holds a single unit from the subformation
     */
    vec_cell_t           cells;
    /* A mapping between entities and a cell within the formation 
     */
    khash_t(assignment) *assignment;
    /* Reverse mapping between cells and entities
     */
    khash_t(reverse)    *reverse;
    /* A future for the task responsible for computing the 
     * cell arrival field. Each task is responsible for computing
     * a single field, so there is one task per entity/cell.
     */
    khash_t(result)     *results;
    vec_work_t           futures;
    /* Backing storage for the per-entity cell arrival rasters, sized
     * to the parent formation's field resolution.
     */
    uint8_t             *cell_rasters;
    /* What its fields handed out together share, pinned as they are: the costs of the ground
     * to its members, then to its stragglers
     */
    uint8_t             *cell_costs;
    vec_tile_t           blocked_tiles;
};

VEC_TYPE(subformation, struct subformation)
VEC_IMPL(static inline, subformation, struct subformation)

struct cell_assignment_work{
    bool                 destroyed;
    /* Input */
    khash_t(entity)     *ents;
    khash_t(pos)        *positions;
    size_t               nrows, ncols;
    formation_id_t       fid;
    size_t               subformation_idx;
    /* Input/output */
    vec_cell_t           cells;
    /* Output */
    khash_t(assignment) *assignment;
    khash_t(reverse)    *reverse;
    /* Job data */
    uint32_t             tid;
    struct future        future;
    /* The tick it was dispatched at, and when it was done (join slack log) */
    uint64_t             dispatch_tick;
    uint64_t             done_pc;
};

VEC_TYPE(assignment_work, struct cell_assignment_work)
VEC_IMPL(static inline, assignment_work, struct cell_assignment_work)

struct formation{
    /* The refcount is the number of movement system
     * entities associated with this formation.
     */
    int                  refcount;
    enum formation_type  type;
    vec2_t               target;
    vec2_t               orientation;
    vec2_t               center;
    khash_t(entity)     *ents;
    /* The minimum speed of all units in the formation,
     * used by all units moving in this formation.
     */
    float                speed;
    /* The tick during which this formation was created.
     */
    uint32_t             created_tick;
    /* A mapping between entities and subformations 
     */
    khash_t(assignment) *sub_assignment;
    /* The subformation tree
     */
    struct subformation *root;
    vec_subformation_t   subformations;
    /* Resolution of the occupied/islands fields, stepped up for large
     * formations. The cell arrival field resolution is field_res + 1.
     */
    int                  field_res;
    /* The map tiles which have already been allocated to cells.
     * Centered at the target position. NAV_LAYER_MAX layer-major
     * field_res x field_res grids, heap-allocated at creation.
     */
    uint8_t             *occupied;
    /* A copy of the navigation 'island' field for the area specified
     * by the 'occupied' field.
     */
    uint16_t            *islands;
    /* State associated with outstanding cell assignment computations 
     */
    vec_assignment_work_t work;
    /* The nav snapshot generation the formation was created under. Its cell
     * fields wait for a newer one: the order unblocked the members on the
     * live map, and a field built from the older snapshot would still see
     * their stamps and read void under them. Transient.
     */
    uint32_t             snapshot_gen;
    /* Whether the placed cells hold a reservation on the live map. */
    bool                 reserved;
    /* The cells are laid out at the order and once more, against the ground
     * as it stands, when the formation reaches it; this marks the second.
     * Transient.
     */
    bool                 laid_out_on_arrival;
};

KHASH_MAP_INIT_INT(formation, struct formation)
KHASH_MAP_INIT_INT(mapping, formation_id_t);
KHASH_MAP_INIT_INT(type, enum formation_type);

static void complete_cell_assignment_work(struct cell_assignment_work *work, bool yield);
static void cell_assignment_work_destroy(struct cell_assignment_work *work);
static void collect_cell_assignment_result(const struct cell_assignment_work *work, 
                                           struct formation *formation, struct subformation *out);

static void complete_cell_field_work(struct subformation *formation, bool yield);
static uint64_t cell_field_due_tick(void);
static void layout_arriving_formations(void);
static bool inside_arrival_field_bounds(struct formation *formation, vec2_t pos);
static size_t formation_layers(vec_subformation_t *subformations, enum nav_layer *out_layers);
static void dispatch_cell_assignment_work(struct formation *parent);
static void cell_assignment_work_init(struct cell_assignment_work *work,
                                      const struct subformation *sub,
                                      formation_id_t fid, int idx);
static uint8_t *cell_get_field(uint32_t uid);
static enum flow_dir cell_get_dir(const uint8_t *field, int arrival_res, int r, int c);
static void invalidate_cell_arrival_fields(struct subformation *formation);
static void reserve_cells(struct formation *formation, int delta);
static void release_cell(struct formation *formation, struct subformation *sub,
                         struct cell *cell);

static uint32_t subformation_leader(struct subformation *formation);
static void subformation_anchor_and_heading(uint32_t leader, vec2_t orientation,
                                            vec2_t *out_anchor, vec2_t *out_heading);
static bool in_front_row(uint32_t uid, uint32_t leader, struct subformation *formation, 
                         int *out_col_offset);
static vec2_t entity_target_position(vec2_t anchor, vec2_t heading, float distance);
static uint32_t unit_in_front(uint32_t uid, struct subformation *formation);

static struct cell_field_work *cell_get_work(uint32_t uid);
static void dispatch_cell_task(struct formation *parent, vec2_t center, uint32_t uid,
                               struct subformation *formation, struct cell_field_work *work, 
                               struct cell *cell, struct result (*func)(void*), bool *shared);

static struct result cell_field_task(void *arg);
static struct result cell_field_fixup_task(void *arg);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static const struct map      *s_map;
static khash_t(mapping)      *s_ent_formation_map;
static khash_t(formation)    *s_formations;
static khash_t(type)         *s_preferred;
static formation_id_t         s_next_id;
static queue_event_t          s_events;
static queue_cell_recompute_t s_requests;
/* The tick the latest cell field dispatched is due at, and how many are due then */
static uint64_t               s_field_due_tick;
static int                    s_field_due_count;
/* An order lays a field for every member: with scratch of its own each would have
 * the system clear new pages for it, which takes longer than the field
 */
static uint64_t               s_scratch[MAX_KEPT_SCRATCH];

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static size_t workspace_size(int arrival_res)
{
    size_t padding = 64;
    size_t count = (size_t)arrival_res * arrival_res;
    return count * (sizeof(float) + sizeof(bool) + sizeof(struct tile_desc) * 2) + padding;
}

/* Room for a field of either resolution, private to the task until it is given back */
static void *scratch_take(void)
{
    for(int i = 0; i < MAX_KEPT_SCRATCH; i++) {
        if(!LF_LOAD(&s_scratch[i], LF_RLX))
            continue;
        uint64_t kept = LF_XCHG(&s_scratch[i], 0, LF_ACQ);
        if(kept)
            return (void*)(uintptr_t)kept;
    }
    return PF_MALLOC(workspace_size(FIELD_RES_LARGE + 1));
}

static void scratch_give(void *scratch)
{
    for(int i = 0; i < MAX_KEPT_SCRATCH; i++) {
        uint64_t none = 0;
        if(LF_LOAD(&s_scratch[i], LF_RLX) == 0
        && LF_CAS(&s_scratch[i], &none, (uint64_t)(uintptr_t)scratch, LF_REL, LF_RLX))
            return;
    }
    PF_FREE(scratch);
}

static uint8_t *occupied_layer(struct formation *formation, enum nav_layer layer)
{
    return formation->occupied + (size_t)layer * formation->field_res * formation->field_res;
}

static uint16_t *islands_layer(struct formation *formation, enum nav_layer layer)
{
    return formation->islands + (size_t)layer * formation->field_res * formation->field_res;
}

static int field_res_for_unit_count(size_t nunits)
{
    return (nunits > FIELD_STEP_UP_UNITS) ? FIELD_RES_LARGE : FIELD_RES_SMALL;
}

static bool alloc_formation_fields(struct formation *formation)
{
    size_t count = (size_t)NAV_LAYER_MAX * formation->field_res * formation->field_res;
    bool ret = true;
    ret &= ((formation->occupied = PF_MALLOC(count * sizeof(uint8_t))) != NULL);
    ret &= ((formation->islands = PF_MALLOC(count * sizeof(uint16_t))) != NULL);
    if(!ret) {
        PF_FREE(formation->occupied);
        PF_FREE(formation->islands);
        return false;
    }
    /* Layers which are not in use by any subformation are never initialised,
     * but are still serialised.
     */
    memset(formation->occupied, 0, count * sizeof(uint8_t));
    memset(formation->islands, 0, count * sizeof(uint16_t));
    return true;
}

/* The depth the shape wants per unit of width. It is the best case only: ground
 * which will not take the resulting rectangle squares it off towards 1.0.
 */
static float shape_ratio(enum formation_type type)
{
    switch(type) {
    case FORMATION_RANK:
        return RANK_WIDTH_RATIO;
    case FORMATION_COLUMN:
        return COLUMN_WIDTH_RATIO;
    default: assert(0);
    }
    return 1.0f;
}

static size_t shape_ncols(float ratio, size_t nunits)
{
    size_t cols = ceilf(sqrtf(nunits / ratio));
    return CLAMP(cols, 1, nunits);
}

static size_t shape_nrows(size_t nunits, size_t ncols)
{
    return (nunits / ncols) + !!(nunits % ncols);
}

/* Whether the rectangle still leans the way its shape is named. The two lean
 * the opposite way, so this is also where they meet: the squarest a shape may
 * be squared off to.
 */
static bool shape_holds(enum formation_type type, size_t nunits, size_t ncols)
{
    size_t rows = shape_nrows(nunits, ncols);
    return (type == FORMATION_RANK) ? (ncols >= rows) : (rows >= ncols);
}

static float formation_speed(const vec_entity_t *ents)
{
    float min = INFINITY;
    for(int i = 0; i < vec_size(ents); i++) {
        uint32_t uid = vec_AT(ents, i);
        float speed = 0.0f;
        Move_GetMaxSpeed(uid, &speed);
        min = MIN(min, speed);
    }
    return min;
}

/* Shift the field center in the opposite direction of the 
 * formations' orientation. Since units are placed 'behind' the 
 * target, this allows to get better utilization of the 
 * field.
 */
static vec2_t field_center(vec2_t target, vec2_t orientation, int field_res)
{
    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float tile_x_dim = chunk_x_dim / nav_res.tile_w;

    int delta_mag = field_res / 3.0f * tile_x_dim;
    vec2_t delta = orientation;
    PFM_Vec2_Normal(&delta, &delta);
    PFM_Vec2_Scale(&delta, delta_mag, &delta);

    vec2_t center = target;
    PFM_Vec2_Sub(&center, &delta, &center);
    center = M_ClampedMapCoordinate(s_map, center);
    return center;
}

static void stamp_tile(struct coord coord, int field_res, uint8_t *occupied)
{
    for(int j = 0; j < NAV_LAYER_MAX; j++) {
        occupied[FIELD_IDX3(field_res, j, coord.r, coord.c)] = TILE_ALLOCATED;
    }
}

enum footprint_verdict{
    FOOTPRINT_FREE,
    FOOTPRINT_TAKEN,
    /* A taken tile is as far off as the radius reaches: rounding decides */
    FOOTPRINT_UNSURE
};

static bool tile_open(int r, int c, uint16_t iid, enum nav_layer layer, int field_res,
                      const uint8_t *occupied, const uint16_t *islands)
{
    const uint8_t state = occupied[FIELD_IDX3(field_res, layer, r, c)];
    return islands[IDX(r, field_res, c)] == iid && (state == TILE_FREE || state == TILE_VISITED);
}

/* Whether the tiles under a circle about a tile's center are free, by their offsets alone */
static enum footprint_verdict footprint_verdict(struct coord tile, uint16_t iid, float radius,
                                                enum nav_layer layer, float tile_x_dim, float tile_z_dim,
                                                int field_res, const uint8_t *occupied,
                                                const uint16_t *islands)
{
    const int reach_r = ceilf(radius / tile_z_dim), reach_c = ceilf(radius / tile_x_dim);
    const float band = 0.01f * (radius * radius + 1.0f);
    bool unsure = false;

    for(int r = MAX(tile.r - reach_r, 0); r <= MIN(tile.r + reach_r, field_res - 1); r++) {
    for(int c = MAX(tile.c - reach_c, 0); c <= MIN(tile.c + reach_c, field_res - 1); c++) {

        if(tile_open(r, c, iid, layer, field_res, occupied, islands))
            continue;
        float dz = MAX(abs(r - tile.r) - 0.5f, 0.0f) * tile_z_dim;
        float dx = MAX(abs(c - tile.c) - 0.5f, 0.0f) * tile_x_dim;
        float past = dx * dx + dz * dz - radius * radius;
        if(past < -band)
            return FOOTPRINT_TAKEN;
        unsure |= (past <= band);
    }}
    return unsure ? FOOTPRINT_UNSURE : FOOTPRINT_FREE;
}

static bool try_occupy_cell(struct coord *curr, vec2_t orientation, uint16_t iid,
                            float radius, enum nav_layer layer, int anchor,
                            enum cell_commit commit,
                            int field_res, uint8_t *occupied, uint16_t *islands)
{
    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);

    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const float tile_x_dim = chunk_x_dim / nav_res.tile_w;
    const float tile_z_dim = chunk_z_dim / nav_res.tile_h;

    const float field_x_dim = tile_x_dim * field_res;
    const float field_z_dim = tile_z_dim * field_res;

    struct map_resolution res = (struct map_resolution){
        1, 1, field_res, field_res,
        field_x_dim, field_z_dim
    };
    /* The footprint takes in the tile itself: one taken is told by it alone */
    if(curr->r < 0 || curr->r >= field_res || curr->c < 0 || curr->c >= field_res)
        return false;
    if(!tile_open(curr->r, curr->c, iid, layer, field_res, occupied, islands))
        return false;
    enum footprint_verdict verdict = footprint_verdict(*curr, iid, radius, layer, tile_x_dim, tile_z_dim,
        field_res, occupied, islands);
    if(verdict == FOOTPRINT_TAKEN)
        return false;
    if(verdict == FOOTPRINT_FREE && commit != COMMIT_FOOTPRINT) {
        if(commit == COMMIT_TILE) {
            stamp_tile(*curr, field_res, occupied);
        }
        return true;
    }

    /* Find the center point of the tile, in field-local coordinates */
    vec2_t center = (vec2_t){
        (curr->c + 0.5f) * -tile_x_dim,
        (curr->r + 0.5f) *  tile_z_dim
    };
    vec3_t origin = (vec3_t){0.0f, 0.0f, 0.0f};

    struct tile_desc descs[256];
    size_t ndescs = M_Tile_AllUnderCircle(res, center, radius, origin, descs, ARR_SIZE(descs));
    if(ndescs == 0)
        return false;

    for(int i = 0; i < ndescs; i++) {
        struct coord coord = (struct coord){descs[i].tile_r, descs[i].tile_c};
        if(islands[IDX(coord.r, field_res, coord.c)] != iid)
            return false;
        if(occupied[FIELD_IDX3(field_res, layer, coord.r, coord.c)] != TILE_FREE
        && occupied[FIELD_IDX3(field_res, layer, coord.r, coord.c)] != TILE_VISITED)
            return false;
    }
    /* Claiming the whole footprint has two cells veto each other over tiles
     * neither body comes near: a radius 3 unit covers nine tiles, while off the
     * grid axes the lattice pitch is barely two of them. The pitch is measured
     * to guarantee the separation, so a cell need only hold its own tile until
     * its subformation is complete.
     */
    if(commit == COMMIT_FOOTPRINT) {
        for(int i = 0; i < ndescs; i++) {
            stamp_tile((struct coord){descs[i].tile_r, descs[i].tile_c},
                field_res, occupied);
        }
    }else if(commit == COMMIT_TILE) {
        stamp_tile(*curr, field_res, occupied);
    }
    return true;
}

/* Lay down every tile a unit standing on this one covers, with no free check:
 * the cell is already committed, this only widens what it holds.
 */
static void stamp_footprint(struct coord tile, float radius, int field_res, uint8_t *occupied)
{
    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);

    const float tile_x_dim = (TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE) / (float)nav_res.tile_w;
    const float tile_z_dim = (TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE) / (float)nav_res.tile_h;

    struct map_resolution res = (struct map_resolution){
        1, 1, field_res, field_res,
        tile_x_dim * field_res, tile_z_dim * field_res
    };
    vec2_t center = (vec2_t){
        (tile.c + 0.5f) * -tile_x_dim,
        (tile.r + 0.5f) *  tile_z_dim
    };
    vec3_t origin = (vec3_t){0.0f, 0.0f, 0.0f};

    struct tile_desc descs[256];
    size_t ndescs = M_Tile_AllUnderCircle(res, center, radius, origin, descs, ARR_SIZE(descs));
    for(int i = 0; i < ndescs; i++) {
        stamp_tile((struct coord){descs[i].tile_r, descs[i].tile_c}, field_res, occupied);
    }
}

static vec2_t tile_to_pos(struct coord tile, vec2_t center, int field_res)
{
    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);

    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const float tile_x_dim = chunk_x_dim / nav_res.tile_w;
    const float tile_z_dim = chunk_z_dim / nav_res.tile_h;

    vec2_t tile_center = (vec2_t){
        ((int)(center.x / tile_x_dim)) * tile_x_dim,
        ((int)(center.z / tile_z_dim)) * tile_z_dim,
    };

    vec2_t offset = (vec2_t) {
         tile_x_dim * (tile.c - field_res/2 + 0.5f * SIGNUM(center.x)),
        -tile_z_dim * (tile.r - field_res/2 - 0.5f * SIGNUM(center.z))
    };

    vec2_t ret = tile_center;
    PFM_Vec2_Add(&ret, &offset, &ret);
    return ret;
}

static struct coord pos_to_tile(vec2_t center, vec2_t pos, int field_res)
{
    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);

    vec2_t tile_center = tile_to_pos((struct coord){
        field_res/2,
        field_res/2
    }, center, field_res);

    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const float tile_x_dim = chunk_x_dim / nav_res.tile_w;
    const float tile_z_dim = chunk_z_dim / nav_res.tile_h;

    vec2_t binned_pos = (vec2_t){
        ((int)(pos.x) / tile_x_dim) * tile_x_dim,
        ((int)(pos.z) / tile_z_dim) * tile_z_dim,
    };
    vec2_t delta;
    PFM_Vec2_Sub(&binned_pos, &tile_center, &delta);

    float dc =  delta.x / tile_x_dim + 0.5f;
    float dr = -delta.z / tile_z_dim + 0.5f;

    return (struct coord){
        field_res/2 + dr,
        field_res/2 + dc
    };
}

static vec2_t bin_to_tile(vec2_t pos, vec2_t center, int field_res)
{
    struct coord tile = pos_to_tile(center, pos, field_res);
    return tile_to_pos(tile, center, field_res);
}

static vec2_t bin_to_tile_clamped(vec2_t pos, vec2_t center, int field_res)
{
    struct coord tile = pos_to_tile(center, pos, field_res);
    tile.r = CLAMP(tile.r, 0, field_res-1);
    tile.c = CLAMP(tile.c, 0, field_res-1);
    return tile_to_pos(tile, center, field_res);
}

/* The distance we need to march in order to 
 * be guaranteed to arrive at a new tile of the
 * grid when going along a particular vector.
 */
static float step_distance(vec2_t orientation, float base)
{
    vec2_t positive = (vec2_t){
        fabsf(orientation.x),
        fabsf(orientation.z)
    };
    vec2_t diagonal = (vec2_t){1.0f, 1.0f};
    float dot = PFM_Vec2_Dot(&positive, &diagonal);
    float max = PFM_Vec2_Dot(&diagonal, &diagonal);
    float fraction = (dot / max) - 0.5f;
    return (1.0f + fraction * sqrtf(2.0f)) * base;
}

static bool nearest_free_tile(struct coord *curr, struct coord *out, uint16_t iid,
    int direction_mask, vec2_t center, vec2_t orientation, float radius, enum nav_layer layer,
    int field_res, uint8_t *occupied, uint16_t *islands)
{
    if(try_occupy_cell(curr, orientation, iid, radius, layer,
                       direction_mask, COMMIT_NONE, field_res, occupied, islands)) {
        *out = *curr;
        return true;
    }

    /* First, attempt to take a step based on the direction mask.
     * This will more often yield tiles positions that are organized
     * into a perfect grid. 
     */

    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float tile_x_dim = chunk_x_dim / nav_res.tile_w;

    vec2_t unit_orientation = orientation;
    PFM_Vec2_Normal(&unit_orientation, &unit_orientation);
    float ulen = step_distance(orientation, tile_x_dim);
    PFM_Vec2_Scale(&unit_orientation, ulen, &unit_orientation);
    vec2_t unit_perpendicular = (vec2_t){-unit_orientation.z, unit_orientation.x};

    vec2_t delta = (vec2_t){0.0f, 0.0f};
    if(direction_mask & DIR_FRONT) {
        PFM_Vec2_Add(&delta, &unit_orientation, &delta);
    }
    if(direction_mask & DIR_BACK) {
        PFM_Vec2_Sub(&delta, &unit_orientation, &delta);
    }
    if(direction_mask & DIR_LEFT) {
        PFM_Vec2_Sub(&delta, &unit_perpendicular, &delta);
    }
    if(direction_mask & DIR_RIGHT) {
        PFM_Vec2_Add(&delta, &unit_perpendicular, &delta);
    }

    vec2_t candidate_pos = tile_to_pos(*curr, center, field_res);
    vec2_t shifted_pos;
    PFM_Vec2_Add(&candidate_pos, &delta, &shifted_pos);
    struct coord test_tile = pos_to_tile(center, shifted_pos, field_res);

    if(test_tile.r != curr->r || test_tile.c != curr->c) {
        if((test_tile.r >= 0 && test_tile.r < field_res)
        && (test_tile.c >= 0 && test_tile.c < field_res)
        && (try_occupy_cell(&test_tile, orientation, iid, radius, layer,
                            (int)direction_mask, COMMIT_NONE, field_res, occupied, islands))) {
            *out = test_tile;
            return true;
        }
    }

    /* If we could not place the tile at a specific offset, fall back
     * to a brute-force breadth-first search.
     */
    for(int delta = 1; delta < field_res; delta++) {
        for(int dr = -delta; dr <= +delta; dr++) {
        for(int dc = -delta; dc <= +delta; dc++) {
            if(abs(dr) != delta && abs(dc) != delta)
                continue;

            int abs_r = curr->r + dr;
            int abs_c = curr->c + dc;
            if(abs_r < 0 || abs_r >= field_res)
                continue;
            if(abs_c < 0 || abs_c >= field_res)
                continue;

            struct coord curr = (struct coord){abs_r, abs_c};
            if(try_occupy_cell(&curr, orientation, iid, radius, layer,
                               direction_mask, COMMIT_NONE, field_res, occupied, islands)) {
                *out = (struct coord){abs_r, abs_c};
                return true;
            }
        }}
    }
    return false;
}

static bool any_match(struct tile_desc *a, size_t numa, 
                      struct tile_desc *b, size_t numb)
{
    for(int i = 0; i < numa; i++) {
    for(int j = 0; j < numb; j++) {
        if((a[i].tile_r == b[j].tile_r) && (a[i].tile_c == b[j].tile_c))
            return true;
    }}
    return false;
}

/* Find the X and Y offsets between adjacent cells in a formation, given
 * that there are no obstacles. These cannot be computed from the 
 * unit radiuses because of the grid-based nature of the 'occupied'
 * field. 
 */
static vec2_t target_direction_offsets(vec2_t center, vec2_t orientation, 
                                       float unit_radius, int field_res)
{
    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);

    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const float tile_x_dim = chunk_x_dim / nav_res.tile_w;
    const float tile_z_dim = chunk_z_dim / nav_res.tile_h;

    const float field_x_dim = tile_x_dim * field_res;
    const float field_z_dim = tile_z_dim * field_res;

    struct map_resolution res = (struct map_resolution){
        1, 1, field_res, field_res,
        field_x_dim, field_z_dim
    };

    /* First find the set of tiles occupied by the root cell */
    vec3_t origin = (vec3_t){0.0f, 0.0f, 0.0f};
    struct coord root_tile = (struct coord){
        field_res/2,
        field_res/2
    };
    vec2_t root_center = (vec2_t){
        (root_tile.c + 0.5f) * -tile_x_dim,
        (root_tile.r + 0.5f) *  tile_z_dim
    };
    struct tile_desc descs[256];
    size_t ndescs = M_Tile_AllUnderCircle(res, root_center, unit_radius, 
        origin, descs, ARR_SIZE(descs));

    /* Place a tile immediately to the front of this tile. Start with the
     * minimum possible distance and go forward in unit-sized increments 
     * along the direction vector.
     */
    float minimal_distance = unit_radius * 2 + UNIT_BUFFER_DIST;
    float unit_distance = step_distance(orientation, tile_x_dim);
    float front_distance = INFINITY;

    vec2_t unit_delta = orientation;
    PFM_Vec2_Normal(&unit_delta, &unit_delta);
    PFM_Vec2_Scale(&unit_delta, unit_distance, &unit_delta);

    vec2_t min_delta = orientation;
    PFM_Vec2_Normal(&min_delta, &min_delta);
    PFM_Vec2_Scale(&min_delta, minimal_distance, &min_delta);

    vec2_t candidate = root_center;
    PFM_Vec2_Add(&candidate, &min_delta, &candidate);
    candidate = bin_to_tile(candidate, center, field_res);

    do{
        struct tile_desc front_descs[256];
        size_t front_ndescs = M_Tile_AllUnderCircle(res, candidate, unit_radius, 
            origin, front_descs, ARR_SIZE(front_descs));

        if(!any_match(descs, ndescs, front_descs, front_ndescs)) {
            vec2_t diff;
            PFM_Vec2_Sub(&candidate, &root_center, &diff);
            front_distance = PFM_Vec2_Len(&diff);
        }else{
            PFM_Vec2_Add(&candidate, &unit_delta, &candidate);
        }
    }while(front_distance == INFINITY);

    /* Now place a tile immediately to the right */
    float right_distance = INFINITY;

    unit_delta = (vec2_t){-orientation.z, orientation.x};
    PFM_Vec2_Normal(&unit_delta, &unit_delta);
    PFM_Vec2_Scale(&unit_delta, unit_distance, &unit_delta);

    min_delta = (vec2_t){-orientation.z, orientation.x};
    PFM_Vec2_Normal(&min_delta, &min_delta);
    PFM_Vec2_Scale(&min_delta, minimal_distance, &min_delta);

    candidate = root_center;
    PFM_Vec2_Add(&candidate, &min_delta, &candidate);

    do{
        struct tile_desc right_descs[256];
        size_t right_ndescs = M_Tile_AllUnderCircle(res, candidate, unit_radius, 
            origin, right_descs, ARR_SIZE(right_descs));

        if(!any_match(descs, ndescs, right_descs, right_ndescs)) {
            vec2_t diff;
            PFM_Vec2_Sub(&candidate, &root_center, &diff);
            right_distance = PFM_Vec2_Len(&diff);
        }else{
            PFM_Vec2_Add(&candidate, &unit_delta, &candidate);
        }
    }while(right_distance == INFINITY);

    return (vec2_t){front_distance, right_distance};
}

static bool place_cell(struct cell *curr, vec2_t center, vec2_t root, 
                       vec2_t target, vec2_t orientation, float radius, 
                       enum nav_layer layer, vec2_t target_offsets,
                       const struct cell *left, const struct cell *right,
                       const struct cell *front,  const struct cell *back,
                       const vec2_t *ideal, enum cell_commit commit,
                       int field_res, uint8_t *occupied, uint16_t *islands,
                       struct coord *visited)
{
    int anchor = 0;
    if(left && (left->state != CELL_NOT_PLACED))
        anchor |= DIR_LEFT;
    if(right && (right->state != CELL_NOT_PLACED))
        anchor |= DIR_RIGHT;
    if(front && (front->state != CELL_NOT_PLACED))
        anchor |= DIR_FRONT;
    if(back && (back->state != CELL_NOT_PLACED))
        anchor |= DIR_BACK;

    /* First find a "target" position based on direction and the positions of existing cells 
     */
    vec2_t pos = (vec2_t){0.0f, 0.0f};
    int count = 0;

    if(anchor == 0) {
        pos = bin_to_tile(root, center, field_res);
    }

    if(anchor & DIR_LEFT) {

        vec2_t pdir = (vec2_t){-orientation.z, orientation.x};
        PFM_Vec2_Normal(&pdir, &pdir);

        float delta = -target_offsets.y;
        PFM_Vec2_Scale(&pdir, delta, &pdir);

        vec2_t target = left->pos;
        PFM_Vec2_Add(&target, &pdir, &target);

        PFM_Vec2_Add(&target, &pos, &pos);
        count++;
    }

    if(anchor & DIR_RIGHT) {

        vec2_t pdir = (vec2_t){-orientation.z, orientation.x};
        PFM_Vec2_Normal(&pdir, &pdir);

        float delta = target_offsets.y;
        PFM_Vec2_Scale(&pdir, delta, &pdir);

        vec2_t target = right->pos;
        PFM_Vec2_Add(&target, &pdir, &target);

        PFM_Vec2_Add(&target, &pos, &pos);
        count++;
    }

    if(anchor & DIR_FRONT) {

        vec2_t front_dir = orientation;
        PFM_Vec2_Normal(&front_dir, &front_dir);

        float delta = target_offsets.x;
        PFM_Vec2_Scale(&front_dir, delta, &front_dir);

        vec2_t target = front->pos;
        PFM_Vec2_Add(&target, &front_dir, &target);

        PFM_Vec2_Add(&target, &pos, &pos);
        count++;
    }

    if(anchor & DIR_BACK) {

        vec2_t front = orientation;
        PFM_Vec2_Normal(&front, &front);

        float delta = -target_offsets.x;
        PFM_Vec2_Scale(&front, delta, &front);

        vec2_t target = back->pos;
        PFM_Vec2_Add(&target, &front, &target);

        PFM_Vec2_Add(&target, &pos, &pos);
        count++;
    }

    if(count > 0) {
        PFM_Vec2_Scale(&pos, 1.0f / count, &pos);
    }

    if(ideal) {
        pos = *ideal;
    }

    /* Find the target tile for the position */
    struct coord target_tile = pos_to_tile(center, pos, field_res);
    struct coord curr_tile;

    uint16_t *islands_base = islands + (size_t)layer * field_res * field_res;

    struct coord dest_coord = pos_to_tile(center, target, field_res);
    dest_coord.r = CLAMP(dest_coord.r, 0, field_res - 1);
    dest_coord.c = CLAMP(dest_coord.c, 0, field_res - 1);
    uint16_t iid = islands_base[IDX(dest_coord.r, field_res, dest_coord.c)];
    /* This case should not be hit under normal conditions, as 
     * the 'target' position should be on the same island as the 
     * formation units. 
     */
    if(iid == UINT16_MAX)
        return false;

    bool exists = nearest_free_tile(&target_tile, &curr_tile, iid, anchor, 
        center, orientation, radius, layer, field_res, occupied, islands_base);
    if(!exists)
        return false;

    size_t nvisited = 0;
    /* Do a breath-first traversal of the 'occupied' field and greedily place 
     * each cell. If we are not able to place a cell, mark that candidate tile
     * as 'visited'
     */
    bool success = false;
    do{
        success = try_occupy_cell(&curr_tile, orientation, iid, radius, layer, 
            anchor, commit, field_res, occupied, islands_base);
        if(!success) {
            occupied[FIELD_IDX3(field_res, layer, curr_tile.r, curr_tile.c)] = TILE_VISITED;
            visited[nvisited++] = curr_tile;
            bool exists = nearest_free_tile(&curr_tile, &curr_tile, iid, anchor, 
                center, orientation, radius, layer, field_res, occupied, islands_base);
            if(!exists)
                break;
        }
    }while(!success);

    /* Reset the 'visited' tiles */
    for(int i = 0; i < nvisited; i++) {
        if(occupied[FIELD_IDX3(field_res, layer, visited[i].r, visited[i].c)] == TILE_VISITED)
            occupied[FIELD_IDX3(field_res, layer, visited[i].r, visited[i].c)] = TILE_FREE;
    }
    if(success) {
        curr->ideal_raw = pos;
        curr->ideal_binned = tile_to_pos(target_tile, center, field_res);
        curr->state = CELL_NOT_OCCUPIED;
        curr->member = MEMBER_PENDING;
        curr->pos = tile_to_pos(curr_tile, center, field_res);
    }
    return success;
}

/* Cells go only on ground the members can reach from the target across free
 * tiles: a pocket behind a wall, a parked crowd or another group's reserved
 * ground would otherwise take cells its members can never fill.
 */
static void block_unreachable(uint8_t *occupied, int field_res, struct coord from)
{
    size_t n = (size_t)field_res * field_res;
    uint8_t *seen = PF_MALLOC(n);
    struct coord *queue = PF_MALLOC(n * sizeof(struct coord));
    if(!seen || !queue) {
        PF_FREE(seen);
        PF_FREE(queue);
        return;
    }
    memset(seen, 0, n);

    from.r = CLAMP(from.r, 0, field_res - 1);
    from.c = CLAMP(from.c, 0, field_res - 1);
    /* A target under a body or a wall floods from the nearest free tile. */
    for(int ring = 1; occupied[IDX(from.r, field_res, from.c)] != TILE_FREE
                   && ring < field_res / 2; ring++) {
        bool found = false;
        for(int r = from.r - ring; r <= from.r + ring && !found; r++) {
        for(int c = from.c - ring; c <= from.c + ring && !found; c++) {
            if(r < 0 || r >= field_res || c < 0 || c >= field_res)
                continue;
            if(occupied[IDX(r, field_res, c)] == TILE_FREE) {
                from = (struct coord){r, c};
                found = true;
            }
        }}
    }
    if(occupied[IDX(from.r, field_res, from.c)] != TILE_FREE) {
        PF_FREE(seen);
        PF_FREE(queue);
        return;
    }

    size_t head = 0, tail = 0;
    queue[tail++] = from;
    seen[IDX(from.r, field_res, from.c)] = 1;
    while(head < tail) {
        struct coord curr = queue[head++];
        const struct coord deltas[] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        for(int i = 0; i < ARR_SIZE(deltas); i++) {
            int r = curr.r + deltas[i].r, c = curr.c + deltas[i].c;
            if(r < 0 || r >= field_res || c < 0 || c >= field_res)
                continue;
            if(seen[IDX(r, field_res, c)] || occupied[IDX(r, field_res, c)] != TILE_FREE)
                continue;
            seen[IDX(r, field_res, c)] = 1;
            queue[tail++] = (struct coord){r, c};
        }
    }
    for(size_t i = 0; i < n; i++) {
        if(occupied[i] == TILE_FREE && !seen[i])
            occupied[i] = TILE_BLOCKED;
    }
    PF_FREE(seen);
    PF_FREE(queue);
}

/* The enemy's bodies are no obstacle to the placement: the formation is meant
 * to displace them, and a fit that steps around them lands it short of its
 * fight.
 */
static uint16_t formation_enemies(const struct formation *formation)
{
    return G_GetEnemyFactions(vec_AT(&formation->subformations, 0).faction_id);
}

static void init_occupied_field(const struct map *map, enum nav_layer layer, vec2_t center,
                                vec2_t target, int field_res, bool with_reserved,
                                uint16_t enemies, uint8_t *occupied)
{
    PERF_ENTER();

    M_NavCopyBlockedFieldView(map, center, field_res, field_res, layer, with_reserved, enemies,
        occupied);
    for(int i = 0; i < field_res * field_res; i++) {
        occupied[i] = occupied[i] ? TILE_BLOCKED : TILE_FREE;
    }

    /* Whether ground can be reached from the target is a question for the
     * terrain alone: bodies move and reservations are walked through, so a
     * pocket between them is no wall. A cell still needs a free tile.
     */
    size_t n = (size_t)field_res * field_res;
    uint8_t *walls = PF_MALLOC(n);
    if(walls) {
        M_NavCopyBlockedFieldView(map, center, field_res, field_res, layer, false, UINT16_MAX,
            walls);
        for(size_t i = 0; i < n; i++) {
            walls[i] = walls[i] ? TILE_BLOCKED : TILE_FREE;
        }
        block_unreachable(walls, field_res, pos_to_tile(center, target, field_res));
        for(size_t i = 0; i < n; i++) {
            if(walls[i] == TILE_BLOCKED)
                occupied[i] = TILE_BLOCKED;
        }
        PF_FREE(walls);
    }

    PERF_RETURN_VOID();
}

/* The chunks the placement fields read, padded by one chunk so that a unit
 * standing just outside the field box - whose blocker footprint can still
 * reach into it - is itself inside the window and gets decref'd.
 */
static struct nav_window placement_window(const struct map *map, vec2_t center,
                                          int field_res)
{
    struct map_resolution res;
    M_NavGetResolution(map, &res);

    struct tile_desc center_tile;
    M_Tile_DescForPoint2D(res, M_GetPos(map), center, &center_tile);

    int abs_r = center_tile.chunk_r * res.tile_h + center_tile.tile_r;
    int abs_c = center_tile.chunk_c * res.tile_w + center_tile.tile_c;
    int half = field_res / 2;

    return (struct nav_window){
        (abs_r - half - res.tile_h) / res.tile_h,
        (abs_c - half - res.tile_w) / res.tile_w,
        (abs_r + half + res.tile_h) / res.tile_h,
        (abs_c + half + res.tile_w) / res.tile_w
    };
}

static void init_islands_field(const struct map *map, enum nav_layer layer, vec2_t center,
                               int field_res, uint16_t *islands)
{
    M_NavCopyIslandsFieldView(map, center, field_res, field_res, layer, islands);
}

static vec2_t back_row_average_pos(struct subformation *formation)
{
    size_t row = 0;
    vec2_t total = (vec2_t){0.0f, 0.0f};
    size_t nadded = 0;
    for(int i = 0; i < formation->ncols; i++) {
        struct cell *curr = &vec_AT(&formation->cells, CELL_IDX(row, i, formation->ncols));
        if(curr->state == CELL_NOT_PLACED || curr->state == CELL_NOT_USED)
            continue;
        PFM_Vec2_Add(&total, &curr->pos, &total);
        nadded++;
    }
    if(nadded > 0) {
        PFM_Vec2_Scale(&total, 1.0f / nadded, &total);
    }
    return total;
}

static float subformation_offset(struct subformation *formation)
{
    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float tile_x_dim = chunk_x_dim / nav_res.tile_w;

    float buffer = step_distance(formation->orientation, 
        formation->unit_radius);
    buffer = ((int)(buffer / tile_x_dim) + 1) * tile_x_dim;
    buffer *= 2;
    buffer += step_distance(formation->orientation, SUBFORMATION_BUFFER_DIST);
    return buffer;
}

/* The shells of a box are sub-rectangles of one grid, so they only nest if
 * every one of them is laid out on the same cell pitch. The pitch does not
 * quantise laterally, so the largest unit in the formation has to set it, or a
 * shell of big units comes out wider than the slot the box geometry gave it and
 * runs into the shell around it.
 */
static float box_cell_radius(vec_subformation_t *subformations)
{
    float ret = 0.0f;
    for(int i = 0; i < vec_size(subformations); i++) {
        ret = MAX(ret, vec_AT(subformations, i).unit_radius);
    }
    return ret;
}

static struct subformation *subformation_root(struct subformation *formation)
{
    while(formation->parent)
        formation = formation->parent;
    return formation;
}

/* The front-centre cell of a box shell sits directly behind that of the shell
 * enclosing it, by as many rows as the shell is inset.
 */
static vec2_t box_target_pos(struct subformation *formation, vec2_t target,
                             vec2_t orientation, vec2_t offsets)
{
    size_t inset = (subformation_root(formation)->ncols - formation->ncols) / 2;

    vec2_t delta;
    PFM_Vec2_Normal(&orientation, &delta);
    PFM_Vec2_Scale(&delta, -1.0f * inset * offsets.x, &delta);

    vec2_t ret = target;
    PFM_Vec2_Add(&ret, &delta, &ret);
    return ret;
}

static vec2_t subformation_target_pos(enum formation_type type,
                                      struct subformation *formation, vec2_t target, 
                                      vec2_t orientation, vec2_t offsets)
{
    if(!formation->parent)
        return target;

    if(type == FORMATION_BOX)
        return box_target_pos(formation, target, orientation, offsets);

    vec2_t back_pos = back_row_average_pos(formation->parent);
    float offset = subformation_offset(formation->parent);

    vec2_t delta = orientation;
    PFM_Vec2_Normal(&orientation, &orientation);
    PFM_Vec2_Scale(&delta, -offset, &delta);

    vec2_t ret = back_pos;
    PFM_Vec2_Add(&ret, &delta, &ret);
    return ret;
}

static struct subformation *subformation_for_ent(struct formation *formation, uint32_t uid)
{
    khiter_t k = kh_get(assignment, formation->sub_assignment, uid);
    assert(k != kh_end(formation->sub_assignment));
    size_t sub_idx = kh_val(formation->sub_assignment, k).r;
    return &vec_AT(&formation->subformations, sub_idx);
}

static vec2_t subformation_center(struct subformation *formation)
{
    vec2_t ret = (vec2_t){0.0f, 0.0f};
    size_t nents = kh_size(formation->ents);

    for(int r = 0; r < formation->nrows; r++) {
    for(int c = 0; c < formation->ncols; c++) {
        size_t cell_idx = CELL_IDX(r, c, formation->ncols);
        struct cell *cell = &vec_AT(&formation->cells, cell_idx);
        if(cell->state != CELL_NOT_OCCUPIED)
            continue;
        PFM_Vec2_Add(&ret, &cell->pos, &ret);
    }}
    PFM_Vec2_Scale(&ret, 1.0f / nents, &ret);
    return ret;
}

static vec2_t formation_center_of_mass(const vec_entity_t *ents)
{
    vec2_t ret = (vec2_t){0.0f, 0.0f};
    size_t nents = vec_size(ents);

    uint32_t uid;
    for(int i = 0; i < nents; i++) {
        uint32_t uid = vec_AT(ents, i);
        vec2_t pos = G_Pos_GetXZ(uid);
        PFM_Vec2_Add(&ret, &pos, &ret);
    }
    PFM_Vec2_Scale(&ret, 1.0f / nents, &ret);
    return ret;
}

static vec2_t formation_average_orientation(const vec_entity_t *ents)
{
    vec4_t front = (vec4_t){0.0f, 0.0f, 1.0f, 1.0f};
    vec2_t ret = (vec2_t){0.0f, 0.0f};
    size_t nents = vec_size(ents);

    uint32_t uid;
    for(int i = 0; i < nents; i++) {

        uint32_t uid = vec_AT(ents, i);
        quat_t rot = Entity_GetRot(uid); 

        mat4x4_t rot_mat;
        PFM_Mat4x4_RotFromQuat(&rot, &rot_mat);

        vec4_t dir;
        PFM_Mat4x4_Mult4x1(&rot_mat, &front, &dir);
        vec2_t dir_xz = (vec2_t){dir.x, dir.z};
        PFM_Vec2_Add(&ret, &dir_xz, &ret);
    }
    PFM_Vec2_Normal(&ret, &ret);
    return ret;
}

static vec2_t target_position(vec_entity_t *ents)
{
    if(vec_size(ents) == 1) {
        uint32_t uid = vec_AT(ents, 0);
        return G_Pos_GetXZ(uid);
    }

    vec2_t com = formation_center_of_mass(ents);
    vec2_t dir = formation_average_orientation(ents);
    float theta = atan2(dir.z, dir.x) - M_PI/2.0f;

    float minx = INT_MAX, minz = INT_MAX, maxx = INT_MIN, maxz = INT_MIN;
    for(int i = 0; i < vec_size(ents); i++) {
        uint32_t uid = vec_AT(ents, i);
        vec2_t pos = G_Pos_GetXZ(uid);
        vec2_t delta;
        PFM_Vec2_Sub(&pos, &com, &delta);

        vec2_t rotated = (vec2_t){
            -delta.x * cos(theta) - delta.z * sin(theta),
            -delta.x * sin(theta) + delta.z * cos(theta)
        };

        minx = MIN(minx, rotated.x);
        minz = MIN(minz, rotated.z);
        maxx = MAX(maxx, rotated.x);
        maxz = MAX(maxz, rotated.z);
    }

    struct box box = (struct box){
        maxx, minz,
        maxx - minx, 
        maxz - minz
    };
    struct line_seg_2d seg = (struct line_seg_2d){
        0, 0,
        0, 500
    };
    vec2_t isec[2] = {0};
    C_LineBoxIntersection(seg, box, isec);

    vec2_t delta = dir;
    PFM_Vec2_Normal(&delta, &delta);
    PFM_Vec2_Scale(&dir, PFM_Vec2_Len(&isec[0]), &delta);

    vec2_t ret = com;
    PFM_Vec2_Add(&ret, &delta, &ret);
    return ret;
}

/* The world position of the cell sitting 'depth' rows behind the origin cell
 * and 'lateral' columns to its right, on the pitch given by 'offsets'.
 */
static vec2_t cell_lattice_pos(vec2_t origin, vec2_t orientation, vec2_t offsets,
                               float depth, float lateral)
{
    vec2_t row_delta;
    PFM_Vec2_Normal(&orientation, &row_delta);
    PFM_Vec2_Scale(&row_delta, -depth * offsets.x, &row_delta);

    vec2_t col_delta = (vec2_t){orientation.z, -orientation.x};
    PFM_Vec2_Normal(&col_delta, &col_delta);
    PFM_Vec2_Scale(&col_delta, lateral * offsets.y, &col_delta);

    vec2_t ret = origin;
    PFM_Vec2_Add(&ret, &row_delta, &ret);
    PFM_Vec2_Add(&ret, &col_delta, &ret);
    return ret;
}

/* The world position of cell (r, c) of a grid anchored at its front-centre
 * cell, in the row and column convention the cell vector is stored in.
 */
static vec2_t grid_cell_ideal(vec2_t origin, vec2_t orientation, vec2_t offsets,
                              int root_nrows, int root_ncols, int r, int c)
{
    return cell_lattice_pos(origin, orientation, offsets,
        (root_nrows - 1) - r, c - root_ncols / 2);
}

/* A cell masked out of the subformation's grid is not a placement anchor. */
static struct cell *neighbour_cell(struct subformation *formation, int r, int c)
{
    if(r < 0 || r >= (int)formation->nrows || c < 0 || c >= (int)formation->ncols)
        return NULL;
    struct cell *ret = &vec_AT(&formation->cells, CELL_IDX(r, c, formation->ncols));
    return (ret->state == CELL_NOT_USED) ? NULL : ret;
}

/* Whether a unit of this subformation could stand on the lattice cell 'depth'
 * rows behind the anchor and 'lateral' columns to its right.
 */
static bool lattice_cell_free(struct subformation *formation, vec2_t center,
                              vec2_t anchor, vec2_t orientation, vec2_t offsets,
                              int depth, int lateral, uint16_t iid,
                              int field_res, uint8_t *occupied, uint16_t *islands_base)
{
    vec2_t pos = cell_lattice_pos(anchor, orientation, offsets, depth, lateral);
    struct coord tile = pos_to_tile(center, pos, field_res);
    if(tile.r < FIT_EDGE_MARGIN || tile.r >= field_res - FIT_EDGE_MARGIN
    || tile.c < FIT_EDGE_MARGIN || tile.c >= field_res - FIT_EDGE_MARGIN)
        return false;
    return try_occupy_cell(&tile, orientation, iid, formation->unit_radius,
        formation->layer, 0, COMMIT_NONE, field_res, occupied, islands_base);
}

struct rect_candidate{
    int   depth, lateral;
    float dist;
};

static int rect_candidate_cmp(const void *a, const void *b)
{
    const struct rect_candidate *ra = a, *rb = b;
    return (ra->dist > rb->dist) - (ra->dist < rb->dist);
}

/* The shape the ratio constant asks for is the best case only. Ground which
 * will not take that rectangle does not refuse it, it bends it, since every
 * cell is laid down relative to its already displaced neighbour. So square the
 * rectangle off a column at a time until it does fit: a rank which cannot
 * spread wide enough grows deeper, a column which cannot reach back far enough
 * grows wider. Neither is taken past square, which is where the two meet.
 *
 * Ground that takes no rectangle at the anchor at all (another group's
 * reserved ground on the target, say) is not bent around: the whole rectangle
 * moves to the nearest clear ground instead, and the lattice it is laid on
 * comes back in 'out_anchor'.
 */
static bool fit_dims_to_area(struct subformation *formation, enum formation_type type,
                             vec2_t center, vec2_t target_pos, vec2_t orientation,
                             vec2_t offsets, int field_res,
                             uint8_t *occupied, uint16_t *islands, vec2_t *out_anchor)
{
    PERF_ENTER();

    size_t nunits = kh_size(formation->ents);
    if(nunits == 0)
        PERF_RETURN(false);

    uint16_t *islands_base = islands + (size_t)formation->layer * field_res * field_res;
    struct coord dest = pos_to_tile(center, formation->reachable_target, field_res);
    dest.r = CLAMP(dest.r, 0, field_res - 1);
    dest.c = CLAMP(dest.c, 0, field_res - 1);
    uint16_t iid = islands_base[IDX(dest.r, field_res, dest.c)];
    if(iid == UINT16_MAX)
        PERF_RETURN(false);

    /* Every other cell is laid out from the front centre one, and that one
     * settles on the nearest free tile to the target rather than on the target
     * itself, so the lattice measured here has to start from the same place.
     */
    struct coord seed = pos_to_tile(center, bin_to_tile(target_pos, center, field_res),
        field_res);
    struct coord anchor_tile;
    if(!nearest_free_tile(&seed, &anchor_tile, iid, 0, center, orientation,
                          formation->unit_radius, formation->layer, field_res,
                          occupied, islands_base))
        PERF_RETURN(false);
    vec2_t anchor = tile_to_pos(anchor_tile, center, field_res);

    const int nents = (int)nunits;
    const int cols_ideal = (int)shape_ncols(shape_ratio(type), nunits);
    const int rows_ideal = (int)shape_nrows(nunits, cols_ideal);
    const int step = (type == FORMATION_RANK) ? -1 : +1;

    int cols_max = 0, rows_max = 0;
    for(int cols = cols_ideal; (cols >= 1) && (cols <= nents)
                            && shape_holds(type, nunits, cols); cols += step) {
        cols_max = MAX(cols_max, cols);
        rows_max = MAX(rows_max, (int)shape_nrows(nunits, cols));
    }
    if(cols_max == 0)
        PERF_RETURN(false);

    /* Every candidate rectangle is centred on the same front cell, so all of
     * them are sub-rectangles of the widest and deepest one, and the ideal
     * rectangle moved by up to a formation's depth behind the one on its spot
     * along the advance, and its own width across it, is a sub-rectangle of
     * that one grown by those reaches. Probe that window once and answer
     * every candidate from a summed-area table of the result. Further off
     * than that the rectangle bends at the anchor instead: a squad ordered up
     * to a crowded line stands in it, not a few formations behind it.
     */
    const int reach_d = 2 * rows_ideal + 1;
    const int reach_l = cols_ideal + 1;
    const int win_rows = rows_max + 2 * reach_d;
    const int win_cols = cols_max + 2 * reach_l;
    const size_t stride = (size_t)win_cols + 1;
    int *sat = PF_CALLOC((size_t)(win_rows + 1) * stride, sizeof(int));
    if(!sat)
        PERF_RETURN(false);

    const int lat_lo = -(cols_max / 2);
    const int win_d0 = -reach_d;
    const int win_l0 = lat_lo - reach_l;
    for(int d = 0; d < win_rows; d++) {
    for(int l = 0; l < win_cols; l++) {
        bool open = lattice_cell_free(formation, center, anchor, orientation, offsets,
            win_d0 + d, win_l0 + l, iid, field_res, occupied, islands_base);
        sat[(d + 1) * stride + (l + 1)] = (open ? 1 : 0)
                                        + sat[d * stride + (l + 1)]
                                        + sat[(d + 1) * stride + l]
                                        - sat[d * stride + l];
    }}
    /* Open cells of the rectangle 'rows' deep and 'cols' wide whose front
     * left cell is at lattice (depth, lateral).
     */
    #define RECT_OPEN(_depth, _lateral, _rows, _cols)                           \
        (sat[((_depth) - win_d0 + (_rows)) * stride + ((_lateral) - win_l0 + (_cols))]  \
       - sat[((_depth) - win_d0) * stride + ((_lateral) - win_l0 + (_cols))]            \
       - sat[((_depth) - win_d0 + (_rows)) * stride + ((_lateral) - win_l0)]            \
       + sat[((_depth) - win_d0) * stride + ((_lateral) - win_l0)])

    /* Walking out from the ideal shape means the first candidate to pass is
     * always the one closest to the constant. A rectangle with room for
     * everybody still bends around whatever it has to step over, so an
     * unobstructed one is preferred to a merely roomy one.
     */
    int clear_cols = 0, fit_cols = 0, best_cols = 0, best_open = -1;
    for(int cols = cols_ideal; (cols >= 1) && (cols <= nents)
                            && shape_holds(type, nunits, cols); cols += step) {

        int rows = (int)shape_nrows(nunits, cols);
        int nopen = RECT_OPEN(0, -(cols / 2), rows, cols);
        if((nopen == rows * cols) && !clear_cols)
            clear_cols = cols;
        if((nopen >= nents) && !fit_cols)
            fit_cols = cols;
        if(MIN(nopen, nents) > best_open) {
            best_open = MIN(nopen, nents);
            best_cols = cols;
        }
    }

    /* No rectangle at the anchor is clear: move the ideal one to the nearest
     * clear ground within reach, measured from where the order pointed.
     */
    bool shifted = false;
    if(!clear_cols) {
        const int span_d = 2 * reach_d + 1;
        const int span_l = 2 * reach_l + 1;
        struct rect_candidate *cands = PF_MALLOC((size_t)span_d * span_l * sizeof(*cands));
        if(cands) {
            size_t ncands = 0;
            for(int dd = -reach_d; dd <= reach_d; dd++) {
            for(int dl = -reach_l; dl <= reach_l; dl++) {
                vec2_t mid = cell_lattice_pos(anchor, orientation, offsets,
                    dd + (rows_ideal - 1) / 2.0f, dl + (cols_ideal - 1) / 2.0f - (cols_ideal / 2));
                vec2_t delta;
                PFM_Vec2_Sub(&mid, &target_pos, &delta);
                cands[ncands++] = (struct rect_candidate){dd, dl, PFM_Vec2_Len(&delta)};
            }}
            qsort(cands, ncands, sizeof(*cands), rect_candidate_cmp);
            for(size_t i = 0; i < ncands; i++) {
                int nopen = RECT_OPEN(cands[i].depth, cands[i].lateral - (cols_ideal / 2),
                    rows_ideal, cols_ideal);
                if(nopen != rows_ideal * cols_ideal)
                    continue;
                *out_anchor = cell_lattice_pos(anchor, orientation, offsets,
                    cands[i].depth, cands[i].lateral);
                shifted = true;
                clear_cols = cols_ideal;
                break;
            }
            PF_FREE(cands);
        }
    }
    #undef RECT_OPEN
    PF_FREE(sat);

    struct sval log_setting;
    if((Settings_Get("pf.debug.log_perf_csv", &log_setting) == SS_OKAY) && log_setting.as_bool) {
        fprintf(stdout, "[fit] layer=%d n=%zu anchor=(%.1f,%.1f) clear=%d fit=%d best=%d shifted=%d"
            " to=(%.1f,%.1f)\n", (int)formation->layer, nunits, anchor.x, anchor.z,
            clear_cols, fit_cols, best_cols, (int)shifted,
            shifted ? out_anchor->x : 0.0f, shifted ? out_anchor->z : 0.0f);
    }

    int ncols = clear_cols ? clear_cols : (fit_cols ? fit_cols : best_cols);
    int nrows = (int)shape_nrows(nunits, ncols);
    if(((size_t)ncols == formation->ncols) && ((size_t)nrows == formation->nrows))
        PERF_RETURN(shifted);

    size_t total = (size_t)nrows * ncols;
    if(!vec_cell_resize(&formation->cells, total))
        PERF_RETURN(false);
    formation->cells.size = total;
    for(size_t i = 0; i < total; i++) {
        vec_AT(&formation->cells, i) = (struct cell){CELL_NOT_PLACED};
    }
    formation->nrows = nrows;
    formation->ncols = ncols;
    PERF_RETURN(shifted);
}

static void place_subformation(enum formation_type type, float cell_radius,
    struct subformation *formation, vec2_t center, 
    vec2_t target, vec2_t orientation,
    int field_res, uint8_t *occupied, uint16_t *islands)
{
    PERF_ENTER();

    vec2_t target_orientation = orientation;
    vec2_t target_offsets = target_direction_offsets(center, orientation,
        cell_radius, field_res);
    vec2_t target_pos = subformation_target_pos(type, formation, target, orientation, 
        target_offsets);

    vec2_t shifted_anchor = (vec2_t){0.0f, 0.0f};
    bool shifted = false;
    if(type != FORMATION_BOX) {
        shifted = fit_dims_to_area(formation, type, center, target_pos, orientation,
            target_offsets, field_res, occupied, islands, &shifted_anchor);
    }

    struct coord *visited = PF_MALLOC((size_t)field_res * field_res * sizeof(struct coord));
    if(!visited)
        PERF_RETURN_VOID();

    int nrows = formation->nrows;
    int ncols = formation->ncols;

    /* Every shape is laid out on one absolute lattice rather than by chaining
     * each cell off its neighbour. Chaining re-bins an already binned position
     * once per row, so whatever the pitch leaves over after rounding to a whole
     * number of tiles is re-added every row and the block shears. A box nests
     * its shells on the outermost one's lattice; every other shape is its own
     * root and anchors on the cell it seeds from.
     */
    bool box = (type == FORMATION_BOX);
    struct subformation *lattice_root = box ? subformation_root(formation) : formation;
    int inset = (lattice_root->ncols - ncols) / 2;
    vec2_t lattice_origin = (vec2_t){0.0f, 0.0f};
    bool have_origin = false;

    if(box && (formation != lattice_root)) {
        struct cell *seed = &vec_AT(&lattice_root->cells,
            CELL_IDX(lattice_root->nrows - 1, lattice_root->ncols / 2, lattice_root->ncols));
        have_origin = (seed->state == CELL_NOT_OCCUPIED) || (seed->state == CELL_OCCUPIED);
        lattice_origin = seed->pos;
    }else if(shifted) {
        have_origin = true;
        lattice_origin = shifted_anchor;
    }

    /* Start by placing the center-most front row cell, Position the cells on
     * pathable and unbostructed terrain.
     */
    struct coord init_cell = (struct coord){
        .r = nrows - 1,
        .c = ncols / 2
    };

     /* Then traverse the cell grid outwards in a breadth-first 
      * manner.
      */
    queue_coord_t frontier;
    queue_coord_init(&frontier, nrows * ncols);
    queue_coord_push(&frontier, &init_cell);

    struct coord deltas[] = {
        { 0, -1},
        { 0, +1},
        {-1,  0},
        {+1,  0},
    };

    size_t nents = kh_size(formation->ents);
    size_t placed = 0;
    while(queue_size(frontier) > 0 && (placed < (nrows * ncols))) {

        struct coord curr;
        queue_coord_pop(&frontier, &curr);
        struct cell *curr_cell = &vec_AT(&formation->cells, CELL_IDX(curr.r, curr.c, ncols));

        if(curr_cell->state == CELL_NOT_OCCUPIED)
            continue;

        struct coord front = (struct coord){curr.r - 1, curr.c};
        struct coord back = (struct coord){curr.r + 1, curr.c};
        struct coord left = (struct coord){curr.r, curr.c - 1};
        struct coord right = (struct coord){curr.r, curr.c + 1};

        struct cell *front_cell = neighbour_cell(formation, front.r, front.c);
        struct cell *back_cell = neighbour_cell(formation, back.r, back.c);
        struct cell *left_cell = neighbour_cell(formation, left.r, left.c);
        struct cell *right_cell = neighbour_cell(formation, right.r, right.c);

        vec2_t ideal;
        if(have_origin) {
            ideal = grid_cell_ideal(lattice_origin, orientation, target_offsets,
                lattice_root->nrows, lattice_root->ncols, curr.r + inset, curr.c + inset);
        }

        /* A cell with no free ground near its place is left unplaced; the
         * rest are laid out around it from their other neighbours.
         */
        bool success = place_cell(curr_cell, center, target_pos, 
            formation->reachable_target, orientation, formation->unit_radius, 
            formation->layer, target_offsets, left_cell, right_cell, front_cell, back_cell, 
            have_origin ? &ideal : NULL, box ? COMMIT_FOOTPRINT : COMMIT_TILE,
            field_res, occupied, islands, visited);
        if(!success)
            continue;

        /* The first cell down anchors the lattice the rest are laid out on: the
         * outermost shell's front-centre cell for a box, this subformation's
         * own for anything else.
         */
        if(!have_origin) {
            lattice_origin = curr_cell->pos;
            have_origin = true;
        }

        if(left_cell && left_cell->state == CELL_NOT_PLACED)
            queue_coord_push(&frontier, &left);
        if(right_cell && right_cell->state == CELL_NOT_PLACED)
            queue_coord_push(&frontier, &right);
        if(front_cell && front_cell->state == CELL_NOT_PLACED)
            queue_coord_push(&frontier, &front);
        if(back_cell && back_cell->state == CELL_NOT_PLACED)
            queue_coord_push(&frontier, &back);
        placed++;
    }

    queue_coord_destroy(&frontier);
    PF_FREE(visited);

    /* The cells held only their own tiles while the grid was being laid out.
     * Widen them to the full footprints now that no cell of this subformation
     * has to be fitted around another.
     */
    if(!box) {
        for(int i = 0; i < vec_size(&formation->cells); i++) {
            struct cell *cell = &vec_AT(&formation->cells, i);
            if(cell->state == CELL_NOT_PLACED || cell->state == CELL_NOT_USED)
                continue;
            struct coord tile = pos_to_tile(center, cell->pos, field_res);
            if(tile.r < 0 || tile.r >= field_res || tile.c < 0 || tile.c >= field_res)
                continue;
            stamp_footprint(tile, formation->unit_radius, field_res, occupied);
        }
    }

    formation->pos = subformation_center(formation);
    formation->orientation = orientation;
    PERF_RETURN_VOID();
}

static float average_distance_to_target(struct subformation *formation)
{
    /* Find the entity center of mass for the subformation */
    vec2_t ent_com = (vec2_t){0.0f, 0.0f};
    size_t nents = kh_size(formation->ents);

    uint32_t uid;
    kh_foreach_key(formation->ents, uid, {
        vec2_t pos = G_Pos_GetXZ(uid);
        PFM_Vec2_Add(&ent_com, &pos, &ent_com);
    });
    if(nents == 0)
        return 0.0f;
    PFM_Vec2_Scale(&ent_com, 1.0f / nents, &ent_com);

    /* Find the cell center of mass for the target cells */
    vec2_t cell_com = (vec2_t){0.0f, 0.0f};
    size_t ncells = 0;
    for(int i = 0; i < vec_size(&formation->cells); i++) {
        struct cell *cell = &vec_AT(&formation->cells, i);
        if(cell->state != CELL_OCCUPIED)
            continue;
        PFM_Vec2_Add(&cell_com, &cell->pos, &cell_com);
        ncells++;
    }
    if(ncells > 0) {
        PFM_Vec2_Scale(&cell_com, 1.0f / ncells, &cell_com);
    }

    vec2_t delta;
    PFM_Vec2_Sub(&cell_com, &ent_com, &delta);
    return PFM_Vec2_Len(&delta);
}

/* Lower-priority subformations closer to their target are blocked out so
 * entities route around them rather than colliding through. */
static void build_blocked_overlay(struct formation *parent, struct subformation *sub)
{
    vec_tile_reset(&sub->blocked_tiles);

    struct map_resolution res;
    M_NavGetResolution(s_map, &res);
    vec3_t map_pos = M_GetPos(s_map);

    for(int i = 0; i < vec_size(&parent->subformations); i++) {
        if(!(sub->blocked & (((uint64_t)0x1) << i)))
            continue;
        struct subformation *curr = &vec_AT(&parent->subformations, i);
        for(int j = 0; j < vec_size(&curr->cells); j++) {
            struct cell *cell = &vec_AT(&curr->cells, j);
            if(cell->state != CELL_OCCUPIED)
                continue;
            struct tile_desc tiles[256];
            size_t n = M_Tile_AllUnderCircle(res, cell->pos, curr->unit_radius,
                map_pos, tiles, ARR_SIZE(tiles));
            for(size_t k = 0; k < n; k++)
                vec_tile_push(&sub->blocked_tiles, tiles[k]);
        }
    }
}

static uint64_t compute_blocked(struct formation *formation, struct subformation *sub)
{
    uint64_t ret = 0;
    int idx = 0;
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *curr = &vec_AT(&formation->subformations, i);
        if(curr == sub) {
            idx = i;
            break;
        }
    }

    float sub_distance = average_distance_to_target(sub);
    const float BUFFER = 25.0f;
    for(int i = idx + 1; i < vec_size(&formation->subformations); i++) {
        if(i >= 64)
            break;
        struct subformation *curr = &vec_AT(&formation->subformations, i);
        float curr_distance = average_distance_to_target(curr);
        if(curr_distance + BUFFER < sub_distance) {
            ret |= ((uint64_t)0x1) << i;
        }
    }
    return ret;
}

static void compute_all_blocked(struct formation *formation)
{
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *curr = &vec_AT(&formation->subformations, i);
        curr->blocked = compute_blocked(formation, curr);
    }
}

static void mark_unused_cells(struct subformation *formation)
{
    size_t ncells = formation->nrows * formation->ncols;
    size_t nents = kh_size(formation->ents);
    if(nents == ncells)
        return;

    size_t nplaced = ncells;
    for(int i = 0; i < ncells; i++) {
        if(vec_AT(&formation->cells, i).state != CELL_NOT_OCCUPIED)
            nplaced--;
    }

    if(nplaced <= nents)
        return;

    /* Make all not placed cells as not used */
    for(int i = 0; i < ncells; i++) {
        struct cell *cell = &vec_AT(&formation->cells, i);
        if(cell->state == CELL_NOT_PLACED)
            cell->state = CELL_NOT_USED;
    }

    size_t nexcess = nplaced - nents;
    size_t left = 0, right = 0;
    while(nexcess > 0) {
        if(left <= right) {
            /* Mark left-most back row cell */
            size_t idx = CELL_IDX(0, left, formation->ncols);
            vec_AT(&formation->cells, idx).state = CELL_NOT_USED;
            left++;
        }else{
            /* Mark right-most back row cell */
            size_t idx = CELL_IDX(0, formation->ncols - 1 - right, formation->ncols);
            vec_AT(&formation->cells, idx).state = CELL_NOT_USED;
            right++;
        }
        nexcess--;
    }
}

static void render_cells(struct subformation *formation)
{
    for(int i = 0; i < vec_size(&formation->cells); i++) {
        struct cell *curr = &vec_AT(&formation->cells, i);
        if(curr->state == CELL_NOT_PLACED
        || curr->state == CELL_NOT_USED)
            continue;

        const vec2_t pos = curr->pos;
        const vec3_t white = (vec3_t){1.0f, 1.0f, 1.0f};
        const float radius = formation->unit_radius;
        const float width = 0.5f;

        R_PushCmd((struct rcmd){
            .func = R_GL_DrawSelectionCircle,
            .nargs = 5,
            .args = {
                R_PushArg(&pos, sizeof(pos)),
                R_PushArg(&radius, sizeof(radius)),
                R_PushArg(&width, sizeof(width)),
                R_PushArg(&white, sizeof(white)),
                (void*)G_GetPrevTickMap(),
            },
        });
    }
}

struct type_key{
    int      priority;
    uint64_t type;
    size_t   idx;
    uint32_t uid;
};

static int compare_type_keys(const void *a, const void *b)
{
    const struct type_key *ka = a, *kb = b;
    if(ka->priority != kb->priority)
        return (ka->priority > kb->priority) - (ka->priority < kb->priority);
    if(ka->type != kb->type)
        return (ka->type > kb->type) - (ka->type < kb->type);
    return (ka->idx > kb->idx) - (ka->idx < kb->idx);
}

/* By formation priority, then type; those alike keep their order */
static size_t sort_by_type(size_t size, uint32_t *ents, uint64_t *types)
{
    if(size == 0)
        return 0;

    struct type_key *keys = PF_MALLOC(size * sizeof(struct type_key));
    if(keys) {
        for(size_t i = 0; i < size; i++) {
            keys[i] = (struct type_key){S_FormationPriority(ents[i]), types[i], i, ents[i]};
        }
        qsort(keys, size, sizeof(struct type_key), compare_type_keys);
        for(size_t i = 0; i < size; i++) {
            ents[i] = keys[i].uid;
            types[i] = keys[i].type;
        }
        PF_FREE(keys);
    }

    size_t ret = 1;
    for(int i = 1; i < size; i++) {
        uint64_t *a = types + i;
        uint64_t *b = types + i - 1;
        if(*a != *b)
            ret++;
    }
    return ret;
}

static size_t next_type_range(size_t begin, size_t size, 
                              uint64_t *types, size_t *out_count)
{
    if(size == 1) {
        *out_count = 1;
        return 1;
    }
    size_t count = 0;
    int i = begin;
    for(; i < size-1; i++) {
        uint64_t *a = types + i;
        uint64_t *b = types + i + 1;
        if(*a != *b)
            break;
        count++;
    }
    *out_count = count + 1;
    return i + 1;
}

static void init_subformation(vec2_t target, struct subformation *formation,
                              struct subformation *parent,
                              size_t nchildren, struct subformation **children,
                              size_t nrows, size_t ncols, const uint8_t *used,
                              uint32_t *ents, size_t nents)
{
    size_t total = nrows * ncols;

    enum nav_layer layer = Entity_NavLayer(ents[0]);
    vec2_t first_ent_pos = G_Pos_GetXZ(ents[0]);
    vec2_t reachable_target = M_NavClosestReachableDest(s_map, layer, 
        first_ent_pos, target);

    size_t curr_child = 0;
    while((curr_child < nchildren) && (curr_child < MAX_CHILDREN)) {
        formation->children[curr_child] = children[curr_child];
        curr_child++;
    }
    formation->nchildren = nchildren;
    formation->parent = parent;
    formation->nrows = nrows;
    formation->ncols = ncols;
    formation->unit_radius = G_GetSelectionRadius(ents[0]);
    formation->layer = layer;
    formation->faction_id = G_GetFactionID(ents[0]);
    formation->reachable_target = reachable_target;
    formation->blocked = 0;
    formation->assignment = kh_init(assignment);
    formation->reverse = kh_init(reverse);
    kh_resize(assignment, formation->assignment, nents);

    formation->ents = kh_init(entity);
    kh_resize(entity, formation->ents, nents);
    for(int i = 0; i < nents; i++) {
        int ret;
        khiter_t k = kh_put(entity, formation->ents, ents[i], &ret);
        assert(ret != -1);
    }

    vec_cell_init(&formation->cells);
    vec_cell_resize(&formation->cells, total);
    formation->cells.size = total;
    for(int r = 0; r < nrows; r++) {
    for(int c = 0; c < ncols; c++) {
        size_t idx = r * ncols + c;
        enum cell_state state = (used && !used[idx]) ? CELL_NOT_USED : CELL_NOT_PLACED;
        vec_AT(&formation->cells, idx) = (struct cell){state};
    }}
    formation->results = kh_init(result);
    vec_work_init(&formation->futures);
    formation->cell_rasters = NULL;
    formation->cell_costs = NULL;
    vec_tile_init(&formation->blocked_tiles);
}

static void group_ranges(size_t nunits, uint64_t *types, size_t ntypes,
                         size_t *out_offsets, size_t *out_counts)
{
    size_t offset = 0;
    for(int i = 0; i < ntypes; i++) {
        out_offsets[i] = offset;
        offset = next_type_range(offset, nunits, types, out_counts + i);
    }
}

static int box_side(size_t nunits)
{
    int side = 1;
    while((size_t)side * side < nunits)
        side++;
    return side;
}

/* The i-th column of a width-'w' row, walking outwards from the centre. Mirrors
 * the order in which the leader scan sweeps a row.
 */
static int centre_out(int w, int i)
{
    int centre = w / 2;
    if(i % 2)
        return centre - (i + 1) / 2;
    return centre + i / 2;
}

/* The i-th of 'm' cells, walking inwards from both ends. */
static int edge_in(int m, int i)
{
    if(i % 2)
        return m - 1 - (i - 1) / 2;
    return i / 2;
}

static void mark_cell(uint8_t *out, int side, int r, int c, size_t *inout_placed)
{
    out[r * side + c] = 1;
    (*inout_placed)++;
}

static uint8_t *box_cell_mask(struct box_shell shell, size_t nunits)
{
    uint8_t *ret = PF_MALLOC((size_t)shell.side * shell.side);
    if(!ret)
        return NULL;
    Move_FormationBox_Mask(shell, nunits, ret);
    return ret;
}

static void init_subformations(struct formation *formation)
{
    size_t nunits = kh_size(formation->ents);

    uint32_t uid;
    size_t curr = 0;
    STALLOC(uint32_t, ents, nunits);
    STALLOC(uint64_t, types, nunits);

    kh_foreach_key(formation->ents, uid, {
        ents[curr++] = uid;
    });
    for(int i = 0; i < nunits; i++) {
        uint64_t type = Entity_TypeID(ents[i]);
        types[i] = type;
    }
    size_t ntypes = sort_by_type(nunits, ents, types);
    vec_subformation_init(&formation->subformations);
    vec_subformation_resize(&formation->subformations, ntypes);
    formation->subformations.size = ntypes;
    formation->root = &vec_AT(&formation->subformations, 0);

    STALLOC(size_t, offsets, ntypes);
    STALLOC(size_t, counts, ntypes);
    STALLOC(struct box_shell, shells, ntypes);
    group_ranges(nunits, types, ntypes, offsets, counts);

    /* The box shells are sized from the innermost group outwards, so every
     * group's size is needed before the first one can be shaped.
     */
    bool box = (formation->type == FORMATION_BOX)
            && Move_FormationBox_Shells(counts, ntypes, shells);

    for(int i = 0; i < ntypes; i++) {

        struct subformation *sub = &vec_AT(&formation->subformations, i);
        struct subformation *parent = (i == 0) ? NULL 
                                    : &vec_AT(&formation->subformations, i-1);
        struct subformation *child = (i == ntypes-1) ? NULL 
                                   : &vec_AT(&formation->subformations, i+1);

        size_t nrows, ncolumns;
        uint8_t *used = NULL;

        if(box) {
            nrows = ncolumns = shells[i].side;
            used = box_cell_mask(shells[i], counts[i]);
        }else{
            /* A box which was refused falls back to a rank. Its own type
             * carries no ratio to be shaped by.
             */
            enum formation_type shape = (formation->type == FORMATION_BOX)
                                      ? FORMATION_RANK : formation->type;
            ncolumns = shape_ncols(shape_ratio(shape), counts[i]);
            nrows = shape_nrows(counts[i], ncolumns);
        }

        init_subformation(formation->target, sub, parent, 1, &child, 
            nrows, ncolumns, used, ents + offsets[i], counts[i]);
        PF_FREE(used);

        for(int j = offsets[i]; j < offsets[i] + counts[i]; j++) {
            int ret;
            khiter_t k = kh_put(assignment, formation->sub_assignment, ents[j], &ret);
            assert(ret != -1);
            kh_val(formation->sub_assignment, k) = (struct coord){i, 0};
        }
    }

    STFREE(shells);
    STFREE(counts);
    STFREE(offsets);
    STFREE(ents);
    STFREE(types);
}

/* The cost matrix holds the distance between every entity
 * and every cell.
 */
static void create_cost_matrix(struct cell_assignment_work *work, int64_t *out_costs,
                               struct coord *out_idx_to_cell)
{
    size_t nents = kh_size(work->ents);
    int64_t *out_rows = out_costs;

    size_t cell_idx = 0;
    for(int i = 0; i < nents; i++) {
        struct cell *cell;
        do{
            cell = &vec_AT(&work->cells, cell_idx);
            cell_idx++;
        }while(cell->state == CELL_NOT_USED);
        out_idx_to_cell[i] = (struct coord){
            (cell_idx-1) / work->ncols,
            (cell_idx-1) % work->ncols
        };
    }
    assert(cell_idx <= work->nrows * work->ncols);

    int i = 0;
    uint32_t uid;
    kh_foreach_key(work->ents, uid, {

        vec2_t pos = G_Pos_GetXZFrom(work->positions, uid);
        for(int j = 0; j < nents; j++) {
            struct coord cell_coord = out_idx_to_cell[j];
            size_t cell_idx = CELL_IDX(cell_coord.r, cell_coord.c, work->ncols);
            struct cell *cell = &vec_AT(&work->cells, cell_idx);
            if(cell->state == CELL_NOT_PLACED) {
                out_rows[IDX(i, nents, j)] = BIG_ASSIGNMENT_COST;
            }else{
                vec2_t delta;
                PFM_Vec2_Sub(&cell->pos, &pos, &delta);
                /* Scale the squared distance by 100^2 to keep 2 points of
                 * precision after the decimal in the integer cost. Squaring
                 * the distance adds an additional penalty for a unit
                 * 'overtaking' another one in the formation.
                 */
                double squared_distance = (double)PFM_Vec2_Dot(&delta, &delta) * 10000.0;
                out_rows[IDX(i, nents, j)] = llround(squared_distance);
            }
        }
        i++;
    });
}

#ifndef NDEBUG
static bool assignment_is_optimal(const int64_t *costs, size_t nents,
                                  const int32_t *col_to_row,
                                  const int64_t *u, const int64_t *v)
{
    STALLOC(bool, seen, nents);
    memset(seen, 0, nents * sizeof(bool));
    bool ret = false;

    for(int j = 0; j < nents; j++) {
        int i = col_to_row[j];
        if(i < 0 || i >= (int)nents || seen[i])
            goto out;
        seen[i] = true;
        if(costs[IDX(i, nents, j)] - u[i] - v[j] != 0)
            goto out;
    }
    for(int i = 0; i < nents; i++) {
        for(int j = 0; j < nents; j++) {
            if(costs[IDX(i, nents, j)] - u[i] - v[j] < 0)
                goto out;
        }
    }
    ret = true;
out:
    STFREE(seen);
    return ret;
}
#endif

/* Solve the linear assignment problem on the dense cost matrix in O(n^3) with
 * the shortest-augmenting-path formulation of the Hungarian algorithm: exact
 * integer dual potentials and one Dijkstra-style augmentation per row over the
 * reduced-cost graph. The invariant costs[i][j] - u[i] - v[j] >= 0, with
 * equality on matched pairs, holds throughout and certifies optimality of the
 * final matching.
 */
static bool solve_optimal_assignment(const int64_t *costs, size_t nents,
                                     int32_t *out_row_to_col)
{
    unsigned char *scratch = PF_MALLOC(nents * (3 * sizeof(int64_t) + 4 * sizeof(int32_t)));
    if(!scratch)
        return false;

    int64_t *u = (int64_t*)scratch;
    int64_t *v = u + nents;
    int64_t *minv = v + nents;
    int32_t *col_to_row = (int32_t*)(minv + nents);
    int32_t *way = col_to_row + nents;
    int32_t *cols = way + nents;
    int32_t *slist = cols + nents;

    memset(u, 0, nents * sizeof(int64_t));
    memset(v, 0, nents * sizeof(int64_t));
    for(int j = 0; j < nents; j++) {
        col_to_row[j] = -1;
    }
    for(int i = 0; i < nents; i++) {
        out_row_to_col[i] = -1;
    }

    /* Column and row reduction followed by a greedy matching of tight pairs
     * (the Jonker-Volgenant initialisation). Rows matched here satisfy the
     * dual invariant already and skip the augmentation loop entirely.
     */
    for(int j = 0; j < nents; j++) {
        int64_t min = costs[IDX(0, nents, j)];
        for(int i = 1; i < nents; i++) {
            int64_t cur = costs[IDX(i, nents, j)];
            if(cur < min)
                min = cur;
        }
        v[j] = min;
    }
    for(int i = 0; i < nents; i++) {
        int64_t min = costs[IDX(i, nents, 0)] - v[0];
        for(int j = 1; j < nents; j++) {
            int64_t cur = costs[IDX(i, nents, j)] - v[j];
            if(cur < min)
                min = cur;
        }
        u[i] = min;
    }
    for(int i = 0; i < nents; i++) {
        for(int j = 0; j < nents; j++) {
            if(col_to_row[j] >= 0)
                continue;
            if(costs[IDX(i, nents, j)] - u[i] - v[j] == 0) {
                col_to_row[j] = i;
                out_row_to_col[i] = j;
                break;
            }
        }
    }

    for(int i0 = 0; i0 < nents; i0++) {

        if(out_row_to_col[i0] >= 0)
            continue;

        int nunused = 0;
        int nsettled = 0;
        for(int j = 0; j < nents; j++) {
            minv[j] = INT64_MAX;
            way[j] = -1;
            cols[nunused++] = j;
        }

        int cur_row = i0;
        int prev_col = -1;
        int next_col;

        for(;;) {
            /* Fused relax-and-scan over the compacted unused columns */
            int64_t delta = INT64_MAX;
            int next_k = -1;
            for(int k = 0; k < nunused; k++) {
                int j = cols[k];
                int64_t reduced = costs[IDX(cur_row, nents, j)] - u[cur_row] - v[j];
                if(reduced < minv[j]) {
                    minv[j] = reduced;
                    way[j] = prev_col;
                }
                if(minv[j] < delta) {
                    delta = minv[j];
                    next_k = k;
                }
            }
            next_col = cols[next_k];

            /* Shift the potentials so the settled tree stays tight */
            u[i0] += delta;
            for(int s = 0; s < nsettled; s++) {
                int j = slist[s];
                u[col_to_row[j]] += delta;
                v[j] -= delta;
            }
            for(int k = 0; k < nunused; k++) {
                minv[cols[k]] -= delta;
            }

            cols[next_k] = cols[--nunused];
            slist[nsettled++] = next_col;
            prev_col = next_col;
            if(col_to_row[next_col] < 0)
                break;
            cur_row = col_to_row[next_col];
        }

        /* Trace back along the tree, flipping the matching */
        for(int j = next_col; j != -1; ) {
            int prev = way[j];
            col_to_row[j] = (prev == -1) ? i0 : col_to_row[prev];
            j = prev;
        }
        Sched_TryYield();
    }

    for(int j = 0; j < nents; j++) {
        out_row_to_col[col_to_row[j]] = j;
    }
    assert(assignment_is_optimal(costs, nents, col_to_row, u, v));

    PF_FREE(scratch);
    return true;
}

/* Fallback for allocation failure: hand out cells in entity iteration order,
 * without optimising travel distance.
 */
static void assign_in_iteration_order(struct cell_assignment_work *work)
{
    size_t walk = 0;
    uint32_t uid;
    kh_foreach_key(work->ents, uid, {

        struct cell *cell;
        do{
            cell = &vec_AT(&work->cells, walk);
            walk++;
        }while(cell->state == CELL_NOT_USED);
        struct coord cell_coord = (struct coord){
            (walk-1) / work->ncols,
            (walk-1) % work->ncols
        };

        int status;
        khiter_t k = kh_put(assignment, work->assignment, uid, &status);
        assert(status != -1);
        kh_val(work->assignment, k) = cell_coord;

        size_t cell_idx = CELL_IDX(cell_coord.r, cell_coord.c, work->ncols);
        if(cell->state != CELL_NOT_PLACED) {
            cell->state = CELL_OCCUPIED;
        }
        khiter_t l = kh_put(reverse, work->reverse, cell_idx, &status);
        assert(status != -1);
        kh_val(work->reverse, l) = uid;
    });
}

/* Use the Hungarian algorithm to find an optimal assignment of entities to cells
 * (minimizing the combined distance that needs to be traveled by the entities).
 */
static void compute_cell_assignment(struct cell_assignment_work *work)
{
    size_t nents = kh_size(work->ents);
    size_t bufsize = nents * nents * sizeof(int64_t)
                   + nents * sizeof(struct coord)
                   + nents * sizeof(int32_t);
    unsigned char *buffer = PF_MALLOC(bufsize);
    if(!buffer) {
        assign_in_iteration_order(work);
        return;
    }

    int64_t *costs = (int64_t*)buffer;
    struct coord *idx_to_cell = (struct coord*)(costs + nents * nents);
    int32_t *row_to_col = (int32_t*)(idx_to_cell + nents);

    PERF_PUSH("cost matrix");
    create_cost_matrix(work, costs, idx_to_cell);
    PERF_POP();

    PERF_PUSH("solve");
    bool solved = solve_optimal_assignment(costs, nents, row_to_col);
    PERF_POP();
    if(!solved) {
        for(int i = 0; i < nents; i++) {
            row_to_col[i] = i;
        }
    }

    int i = 0;
    uint32_t uid;
    kh_foreach_key(work->ents, uid, {
        /* Add an entity:cell mapping */
        int status;
        khiter_t k = kh_put(assignment, work->assignment, uid, &status);
        assert(status != -1);
        struct coord cell_coord = idx_to_cell[row_to_col[i]];
        kh_val(work->assignment, k) = cell_coord;
        size_t cell_idx = CELL_IDX(cell_coord.r, cell_coord.c, work->ncols);
        struct cell *cell = &vec_AT(&work->cells, cell_idx);
        if(cell->state != CELL_NOT_PLACED) {
            cell->state = CELL_OCCUPIED;
        }
        /* Add a cell:entity mapping */
        khiter_t l = kh_put(reverse, work->reverse, cell_idx, &status);
        assert(status != -1);
        kh_val(work->reverse, l) = uid;

        i++;
    });

    PF_FREE(buffer);
}

static mat4x4_t cell_field_model_matrix(vec2_t center, int field_res)
{
    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);

    const int arrival_res = field_res + 1;
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const float tile_x_dim = chunk_x_dim / nav_res.tile_w;
    const float tile_z_dim = chunk_z_dim / nav_res.tile_h;

    const float field_x_dim = tile_x_dim * arrival_res;
    const float field_z_dim = tile_z_dim * arrival_res;

    vec2_t binned_center = bin_to_tile(center, center, field_res);
    binned_center.x += tile_x_dim / 2.0f;
    binned_center.z -= tile_z_dim / 2.0f;

    vec2_t base;
    vec2_t delta = (vec2_t){field_x_dim/2.0f, -field_z_dim/2.0f};
    PFM_Vec2_Add(&binned_center, &delta, &base);

    mat4x4_t ret;
    PFM_Mat4x4_MakeTrans(base.x, 0.0f, base.z, &ret);
    return ret;
}

static void render_formations(void)
{
    struct map_resolution res;
    M_GetResolution(s_map, &res);
    vec3_t map_pos = M_GetPos(s_map);
    struct camera *cam = G_GetActiveCamera();

    mat4x4_t view, proj;
    Camera_MakeViewMat(cam, &view); 
    Camera_MakeProjMat(cam, &proj);

    struct formation *formation;
    kh_foreach_ptr(s_formations, formation, {
        const float length = 15.0f;
        const float width = 1.5f;
        const vec3_t green = (vec3_t){0.0, 1.0, 0.0};
        vec2_t origin = formation->target;
        vec2_t delta, end;
        PFM_Vec2_Scale(&formation->orientation, length, &delta);
        PFM_Vec2_Add(&origin, &delta, &end);

        vec2_t endpoints[] = {origin, end};
        R_PushCmd((struct rcmd){
            .func = R_GL_DrawLine,
            .nargs = 4,
            .args = {
                R_PushArg(endpoints, sizeof(endpoints)),
                R_PushArg(&width, sizeof(width)),
                R_PushArg(&green, sizeof(green)),
                (void*)G_GetPrevTickMap()
            }
        });

        for(int i = 0; i < vec_size(&formation->subformations); i++) {

            struct subformation *sub = &vec_AT(&formation->subformations, i);
            const vec3_t magenta = (vec3_t){1.0, 0.0, 1.0};
            const float radius = 0.5f;
            const float width = 1.5f;
            R_PushCmd((struct rcmd){
                .func = R_GL_DrawSelectionCircle,
                .nargs = 5,
                .args = {
                    R_PushArg(&sub->pos, sizeof(sub->pos)),
                    R_PushArg(&radius, sizeof(radius)),
                    R_PushArg(&width, sizeof(width)),
                    R_PushArg(&magenta, sizeof(magenta)),
                    (void*)G_GetPrevTickMap(),
                },
            });

            for(int r = 0; r < sub->nrows; r++) {
            for(int c = 0; c < sub->ncols; c++) {

                struct cell *cell = &vec_AT(&sub->cells, CELL_IDX(r, c, sub->ncols));
                float radius = sub->unit_radius;
                const float width = 0.5f;
                vec3_t blue = (vec3_t){0.0f, 0.0f, 1.0f};
                vec3_t green = (vec3_t){0.0f, 1.0f, 0.0f};
                vec3_t cyan = (vec3_t){0.0f, 1.0f, 1.0f};

                R_PushCmd((struct rcmd){
                    .func = R_GL_DrawSelectionCircle,
                    .nargs = 5,
                    .args = {
                        R_PushArg(&cell->ideal_raw, sizeof(cell->ideal_raw)),
                        R_PushArg(&radius, sizeof(radius)),
                        R_PushArg(&width, sizeof(width)),
                        R_PushArg(&blue, sizeof(blue)),
                        (void*)G_GetPrevTickMap(),
                    },
                });

                R_PushCmd((struct rcmd){
                    .func = R_GL_DrawSelectionCircle,
                    .nargs = 5,
                    .args = {
                        R_PushArg(&cell->ideal_binned, sizeof(cell->ideal_binned)),
                        R_PushArg(&radius, sizeof(radius)),
                        R_PushArg(&width, sizeof(width)),
                        R_PushArg(&cyan, sizeof(cyan)),
                        (void*)G_GetPrevTickMap(),
                    },
                });

                R_PushCmd((struct rcmd){
                    .func = R_GL_DrawSelectionCircle,
                    .nargs = 5,
                    .args = {
                        R_PushArg(&cell->pos, sizeof(cell->pos)),
                        R_PushArg(&radius, sizeof(radius)),
                        R_PushArg(&width, sizeof(width)),
                        R_PushArg(&green, sizeof(green)),
                        (void*)G_GetPrevTickMap(),
                    },
                });

                /* Draw the cell coordinate */
                struct tile_desc td;
                bool exists = M_Tile_DescForPoint2D(res, map_pos, cell->pos, &td);
                assert(exists);

                mat4x4_t model;
                PFM_Mat4x4_Identity(&model);

                struct box bounds = M_Tile_Bounds(res, map_pos, td);
                vec4_t center_homo = (vec4_t) {
                    bounds.x - bounds.width / 2.0,
                    0.0,
                    bounds.z + bounds.height / 2.0,
                    1.0
                };

                char text[16];
                pf_snprintf(text, sizeof(text), "(%d, %d)", r, c);
                N_RenderOverlayText(text, center_homo, &model, &view, &proj);
            }}
        }

        /* Draw the entity's UID over each entity */
        uint32_t uid;
        kh_foreach_key(formation->ents, uid, {

            vec4_t center = (vec4_t){0.0f, 0.0f, 0.0f, 1.0f};
            mat4x4_t model;
            Entity_ModelMatrix(uid, &model);

            char text[16];
            pf_snprintf(text, sizeof(text), "UID: %u", uid);
            N_RenderOverlayText(text, center, &model, &view, &proj);
        });
    });
}

static bool chunks_compare(struct coord *a, struct coord *b)
{
    if(a->r > b->r)
        return true;
    if(a->c > b->c)
        return true;
    return false;
}

static void swap_corners(vec2_t *corners_buff, size_t a, size_t b)
{
    vec2_t tmp[4];
    memcpy(tmp, corners_buff + (a * 4), sizeof(tmp));
    memcpy(corners_buff + (a * 4), corners_buff + (b * 4), sizeof(tmp));
    memcpy(corners_buff + (b * 4), tmp, sizeof(tmp));
}

static void swap_colors(vec3_t *colors_buff, size_t a, size_t b)
{
    vec3_t tmp = colors_buff[a];
    colors_buff[a] = colors_buff[b];
    colors_buff[b] = tmp;
}

static void swap_chunks(struct coord *chunk_buff, size_t a, size_t b)
{
    struct coord tmp = chunk_buff[a];
    chunk_buff[a] = chunk_buff[b];
    chunk_buff[b] = tmp;
}

static size_t sort_by_chunk(size_t size, vec2_t *corners_buff, 
                            vec3_t *colors_buff, struct coord *chunk_buff)
{
    if(size == 0)
        return 0;

    int i = 1;
    while(i < size) {
        int j = i;
        while(j > 0 && chunks_compare(chunk_buff + j - 1, chunk_buff + j)) {

            swap_corners(corners_buff, j, j-1);
            swap_colors(colors_buff, j, j-1);
            swap_chunks(chunk_buff, j, j-1);

            j--;
        }
        i++;
    }

    size_t ret = 1;
    for(int i = 1; i < size; i++) {
        struct coord *a = chunk_buff + i;
        struct coord *b = chunk_buff + i - 1;
        if(a->r != b->r || a->c != b->c)
            ret++;
    }
    return ret;
}

static size_t next_chunk_range(size_t begin, size_t size, 
                               struct coord *chunk_buff, size_t *out_count)
{
    size_t count = 0;
    int i = begin;
    for(; i < size; i++) {
        struct coord *a = chunk_buff + i;
        struct coord *b = chunk_buff + i + 1;
        if(a->r != b->r || a->c != b->c)
            break;
        count++;
    }
    *out_count = count + 1;
    return i + 1;
}

static size_t chunks_for_field(vec2_t center, int field_res, size_t maxout,
                               struct coord *out_chunks, struct range2d *out_ranges)
{
    struct map_resolution res;
    M_NavGetResolution(s_map, &res);
    vec3_t map_pos = M_GetPos(s_map);

    struct tile_desc center_tile;
    M_Tile_DescForPoint2D(res, map_pos, center, &center_tile);

    int min_dr = -field_res / 2;
    int min_dc = -field_res / 2;
    struct tile_desc min_tile = center_tile;
    bool exists = M_Tile_RelativeDesc(res, &min_tile, min_dc, min_dr);
    if(!exists) {
        bool unclipped_r = M_Tile_RelativeDesc(res, &min_tile, 0, min_dr);
        if(unclipped_r) {
            min_tile = (struct tile_desc){
                min_tile.chunk_r, 0, 
                min_tile.tile_r,  0
            };
            goto done_min;
        }
        bool unclipped_c = M_Tile_RelativeDesc(res, &min_tile, min_dc, 0);
        if(unclipped_c) {
            min_tile = (struct tile_desc){
                0, min_tile.chunk_c,
                0, min_tile.tile_c
            };
            goto done_min;
        }
        min_tile = (struct tile_desc){
            0, 0,
            0, 0
        };
    }
done_min:;

    int max_dr = field_res / 2;
    int max_dc = field_res / 2;
    struct tile_desc max_tile = center_tile;
    exists = M_Tile_RelativeDesc(res, &max_tile, max_dr, max_dc);
    if(!exists) {
        bool unclipped_r = M_Tile_RelativeDesc(res, &max_tile, 0, max_dr);
        if(unclipped_r) {
            max_tile = (struct tile_desc){
                max_tile.chunk_r, res.chunk_w-1, 
                max_tile.tile_r,  res.tile_w-1 
            };
            goto done_max;
        }
        bool unclipped_c = M_Tile_RelativeDesc(res, &max_tile, max_dc, 0);
        if(unclipped_c) {
            max_tile = (struct tile_desc){
                res.chunk_h-1, max_tile.chunk_c,
                res.tile_h-1,  max_tile.tile_c
            };
            goto done_max;
        }
        max_tile = (struct tile_desc){
            res.chunk_h-1, res.chunk_w-1,
            res.tile_h-1,  res.tile_h-1
        };
    }
done_max:;

    size_t ret = 0;
    for(int r = min_tile.chunk_r; r <= max_tile.chunk_r; r++) {
    for(int c = min_tile.chunk_c; c <= max_tile.chunk_c; c++) {

        if(ret == maxout)
            break;

        struct coord curr = (struct coord){r, c};
        out_chunks[ret] = curr;

        struct range2d curr_range = (struct range2d){
            0, res.tile_w-1,
            0, res.tile_h-1
        };

        if(r == min_tile.chunk_r) {
            curr_range.min_r = min_tile.tile_r;
        }
        if(r == max_tile.chunk_r) {
            curr_range.max_r = max_tile.tile_r;
        }
        if(c == min_tile.chunk_c) {
            curr_range.min_c = min_tile.tile_c;
        }
        if(c == max_tile.chunk_c) {
            curr_range.max_c = max_tile.tile_c;
        }
        out_ranges[ret] = curr_range;
        ret++;
    }}
    return ret;
}

static void render_islands_field(enum nav_layer layer)
{
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    struct map_resolution res;
    M_NavGetResolution(s_map, &res);
    struct camera *cam = G_GetActiveCamera();
    vec3_t map_pos = M_GetPos(s_map);

    mat4x4_t view, proj;
    Camera_MakeViewMat(cam, &view); 
    Camera_MakeProjMat(cam, &proj);

    struct formation *formation;
    kh_foreach_ptr(s_formations, formation, {

        struct coord chunks[32];
        struct range2d ranges[32];
        size_t nchunks = chunks_for_field(formation->center, formation->field_res,
            32, chunks, ranges);

        struct tile_desc center_tile;
        M_Tile_DescForPoint2D(res, map_pos, formation->center, &center_tile);

        for(int i = 0; i < nchunks; i++) {
            struct coord *chunk = &chunks[i];
            struct range2d *range = &ranges[i];

            mat4x4_t chunk_model;
            M_ModelMatrixForChunk(s_map, (struct chunkpos){chunk->r, chunk->c}, &chunk_model);

            for(int r = range->min_r; r <= range->max_r; r++) {
            for(int c = range->min_c; c <= range->max_c; c++) {

                float square_x_len = (1.0f / res.tile_w) * chunk_x_dim;
                float square_z_len = (1.0f / res.tile_h) * chunk_z_dim;
                float square_x = CLAMP(-(((float)c) / res.tile_w) * chunk_x_dim, 
                                       -chunk_x_dim, chunk_x_dim);
                float square_z = CLAMP((((float)r) / res.tile_h) * chunk_z_dim, 
                                       -chunk_z_dim, chunk_z_dim);

                vec4_t center_homo = (vec4_t) {
                    square_x - square_x_len / 2.0,
                    0.0,
                    square_z + square_z_len / 2.0,
                    1.0
                };

                struct tile_desc curr = (struct tile_desc){
                    chunk->r, chunk->c,
                    r, c 
                };
                int dr, dc;
                M_Tile_Distance(res, &curr, &center_tile, &dr, &dc);

                int offset_r = (formation->field_res / 2) + dr;
                int offset_c = (formation->field_res / 2) + dc;
                assert(offset_r >= 0 && offset_r < formation->field_res);
                assert(offset_c >= 0 && offset_c < formation->field_res);
                uint16_t island_id = islands_layer(formation, layer)
                                                  [IDX(offset_r, formation->field_res, offset_c)];

                char text[8];
                pf_snprintf(text, sizeof(text), "%u", island_id);
                N_RenderOverlayText(text, center_homo, &chunk_model, &view, &proj);
            }}
        }
    });
}

static void render_formations_occupied_field(enum nav_layer layer)
{
    struct map_resolution res;
    M_NavGetResolution(s_map, &res);
    vec3_t map_pos = M_GetPos(s_map);

    struct formation *formation;
    kh_foreach_ptr(s_formations, formation, {

        const int field_res = formation->field_res;

        struct tile_desc center_tile;
        M_Tile_DescForPoint2D(res, map_pos, formation->center, &center_tile);

        struct box center_bounds = M_Tile_Bounds(res, map_pos, center_tile);
        vec2_t center = (vec2_t){
            center_bounds.x - center_bounds.width / 2.0f,
            center_bounds.z + center_bounds.height / 2.0f
        };

        const float field_width = center_bounds.width * field_res;
        const float line_width = 1.0f;
        const vec3_t blue = (vec3_t){0.0f, 0.0f, 1.0f};

        vec2_t field_corners[4] = {
            (vec2_t){center.x + field_width/2.0f, center.z - field_width/2.0f},
            (vec2_t){center.x - field_width/2.0f, center.z - field_width/2.0f},
            (vec2_t){center.x - field_width/2.0f, center.z + field_width/2.0f},
            (vec2_t){center.x + field_width/2.0f, center.z + field_width/2.0f},
        };
        R_PushCmd((struct rcmd){
            .func = R_GL_DrawQuad,
            .nargs = 4,
            .args = {
                R_PushArg(field_corners, sizeof(field_corners)),
                R_PushArg(&line_width, sizeof(line_width)),
                R_PushArg(&blue, sizeof(blue)),
                (void*)G_GetPrevTickMap(),
            },
        });

        struct coord center_coord = (struct coord){
            field_res / 2,
            field_res / 2
        };

        const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
        const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

        size_t ntiles = (size_t)field_res * field_res;
        vec2_t *corners_buff = PF_MALLOC(ntiles * 4 * sizeof(vec2_t));
        vec3_t *colors_buff = PF_MALLOC(ntiles * sizeof(vec3_t));
        struct coord *chunk_buff = PF_MALLOC(ntiles * sizeof(struct coord));
        if(!corners_buff || !colors_buff || !chunk_buff) {
            PF_FREE(corners_buff);
            PF_FREE(colors_buff);
            PF_FREE(chunk_buff);
            continue;
        }
        memset(corners_buff, 0, ntiles * 4 * sizeof(vec2_t));

        vec2_t *corners_base = corners_buff;
        vec3_t *colors_base = colors_buff; 
        struct coord *chunk_base = chunk_buff;
        size_t count = 0;

        for(int r = 0; r < field_res; r++) {
        for(int c = 0; c < field_res; c++) {

            int dr = center_coord.r - r;
            int dc = center_coord.c - c;
            struct tile_desc curr = center_tile;
            bool exists = M_Tile_RelativeDesc(res, &curr, dc, dr);
            if(!exists)
                continue;

            float square_x_len = center_bounds.width;
            float square_z_len = center_bounds.height;

            float square_x = CLAMP(-(((float)curr.tile_c) / res.tile_w) * chunk_x_dim, 
                                   -chunk_x_dim, chunk_x_dim);
            float square_z = CLAMP((((float)curr.tile_r) / res.tile_h) * chunk_z_dim, 
                                   -chunk_z_dim, chunk_z_dim);

            *corners_base++ = (vec2_t){square_x, square_z};
            *corners_base++ = (vec2_t){square_x, square_z + square_z_len};
            *corners_base++ = (vec2_t){square_x - square_x_len, square_z + square_z_len};
            *corners_base++ = (vec2_t){square_x - square_x_len, square_z};

            uint8_t state = occupied_layer(formation, layer)[IDX(r, field_res, c)];
            if(state == TILE_BLOCKED) {
                *colors_base++ = (vec3_t){1.0f, 0.0f, 0.0f};
            }else if(state == TILE_ALLOCATED) {
                *colors_base++ = (vec3_t){0.0f, 0.0f, 1.0f};
            }else{
                *colors_base++ = (vec3_t){0.0f, 1.0f, 0.0f};
            }
            *chunk_base++ = (struct coord){curr.chunk_r, curr.chunk_c};
            count++;
        }}

        size_t nchunks = sort_by_chunk(count, corners_buff, colors_buff, chunk_buff);
        size_t offset = 0;
        for(int i = 0; i < nchunks; i++) {

            mat4x4_t chunk_model;
            M_ModelMatrixForChunk(s_map, 
                (struct chunkpos){chunk_buff[offset].r, chunk_buff[offset].c}, &chunk_model);

            size_t num_tiles;
            size_t next_offset = next_chunk_range(offset, count, chunk_buff, &num_tiles);
            bool on_water_surface = false;
            R_PushCmd((struct rcmd){
                .func = R_GL_DrawMapOverlayQuads,
                .nargs = 6,
                .args = {
                    R_PushArg(corners_buff + 4 * offset, sizeof(vec2_t) * 4 * num_tiles),
                    R_PushArg(colors_buff + offset, sizeof(vec3_t) * num_tiles),
                    R_PushArg(&num_tiles, sizeof(num_tiles)),
                    R_PushArg(&chunk_model, sizeof(chunk_model)),
                    R_PushArg(&on_water_surface, sizeof(bool)),
                    (void*)G_GetPrevTickMap(),
                },
            });
            offset = next_offset;
        }
        PF_FREE(corners_buff);
        PF_FREE(colors_buff);
        PF_FREE(chunk_buff);
    });
}

static void render_formation_assignment(void)
{
    struct formation *formation;
    kh_foreach_ptr(s_formations, formation, {

        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *subformation = &vec_AT(&formation->subformations, i);

            uint32_t uid;
            struct coord coord;
            kh_foreach(subformation->assignment, uid, coord, {
                struct cell *target = &vec_AT(&subformation->cells,
                    CELL_IDX(coord.r, coord.c, subformation->ncols));
                vec2_t from = G_Pos_GetXZ(uid);
                vec2_t to = target->pos;
                vec2_t endpoints[] = {from, to};
                vec3_t yellow = (vec3_t){1.0f, 0.0f, 1.0f};
                const float width = 0.5f;

                R_PushCmd((struct rcmd){
                    .func = R_GL_DrawLine,
                    .nargs = 4,
                    .args = {
                        R_PushArg(endpoints, sizeof(endpoints)),
                        R_PushArg(&width, sizeof(width)),
                        R_PushArg(&yellow, sizeof(yellow)),
                        (void*)G_GetPrevTickMap()
                    }
                });
            });
        }
    });
}

static void render_cell_arrival_field(struct formation *formation, int index)
{
    if(index >= kh_size(formation->ents))
        return;

    int i = 0;
    uint32_t uid = 0;
    kh_foreach_key(formation->ents, uid, {
        if(i++ == index)
            break;
    });

    const uint8_t *field = cell_get_field(uid);
    if(!field)
        return;

    struct map_resolution res;
    M_NavGetResolution(s_map, &res);

    const int arrival_res = formation->field_res + 1;
    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const float tile_x_dim = chunk_x_dim / res.tile_w;
    const float tile_z_dim = chunk_z_dim / res.tile_h;

    const float field_x_dim = tile_x_dim * arrival_res;
    const float field_z_dim = tile_z_dim * arrival_res;

    size_t ntiles = (size_t)arrival_res * arrival_res;
    vec2_t *positions_buff = PF_MALLOC(ntiles * sizeof(vec2_t));
    vec2_t *dirs_buff = PF_MALLOC(ntiles * sizeof(vec2_t));
    if(!positions_buff || !dirs_buff) {
        PF_FREE(positions_buff);
        PF_FREE(dirs_buff);
        return;
    }

    size_t count = 0;
    mat4x4_t model = cell_field_model_matrix(formation->center, formation->field_res);

    for(int r = 0; r < arrival_res; r++) {
    for(int c = 0; c < arrival_res; c++) {

        float square_x_len = (1.0f / res.tile_w) * chunk_x_dim;
        float square_z_len = (1.0f / res.tile_h) * chunk_z_dim;
        float square_x = CLAMP(-(((float)c) / arrival_res) * field_x_dim,
                               -field_x_dim, field_x_dim);
        float square_z = CLAMP((((float)r) / arrival_res) * field_z_dim,
                               -field_z_dim, field_z_dim);

        vec2_t pos = (vec2_t){
            square_x - square_x_len / 2.0f,
            square_z + square_z_len / 2.0f
        };
        vec4_t point = (vec4_t){pos.x, 0.0f, pos.z, 1.0f}, raw;
        PFM_Mat4x4_Mult4x1(&model, &point, &raw);
        vec2_t transformed = (vec2_t){raw.x, raw.z};
        if(!M_PointInsideMap(s_map, transformed))
            continue;

        positions_buff[count] = pos;
        enum flow_dir dir = cell_get_dir(field, arrival_res, r, c);
        dirs_buff[count] = N_FlowDir(dir);
        count++;
    }}

    if(count == 0) {
        PF_FREE(positions_buff);
        PF_FREE(dirs_buff);
        return;
    }

    R_PushCmd((struct rcmd){
        .func = R_GL_DrawFlowField,
        .nargs = 5,
        .args = {
            R_PushArg(positions_buff, count * sizeof(vec2_t)),
            R_PushArg(dirs_buff, count * sizeof(vec2_t)),
            R_PushArg(&count, sizeof(count)),
            R_PushArg(&model, sizeof(model)),
            (void*)G_GetPrevTickMap(),
        },
    });
    PF_FREE(positions_buff);
    PF_FREE(dirs_buff);
}

static void render_formation_forces(void)
{
    struct formation *formation;
    kh_foreach_ptr(s_formations, formation, {

        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *curr = &vec_AT(&formation->subformations, i);
            uint32_t leader = subformation_leader(curr);
            if(leader == NULL_UID)
                continue;

            vec2_t leader_pos = G_Pos_GetXZ(leader);
            float radius = G_GetSelectionRadius(leader);
            const float width = 1.5f;
            const vec3_t green = (vec3_t){0.0, 1.0, 0.0};

            R_PushCmd((struct rcmd){
                .func = R_GL_DrawSelectionCircle,
                .nargs = 5,
                .args = {
                    R_PushArg(&leader_pos, sizeof(leader_pos)),
                    R_PushArg(&radius, sizeof(radius)),
                    R_PushArg(&width, sizeof(width)),
                    R_PushArg(&green, sizeof(green)),
                    (void*)G_GetPrevTickMap(),
                },
            });

            vec2_t anchor, heading;
            subformation_anchor_and_heading(leader, formation->orientation, &anchor, &heading);
            vec2_t perpendicular = (vec2_t){-heading.z, heading.x};
            float len = curr->ncols * (2 * radius + MOVE_BUFFER_DIST) + 8.0f;
            PFM_Vec2_Normal(&perpendicular, &perpendicular);
            PFM_Vec2_Scale(&perpendicular, len / 2.0f, &perpendicular);

            vec2_t a, b;
            PFM_Vec2_Add(&anchor, &perpendicular, &a);
            PFM_Vec2_Sub(&anchor, &perpendicular, &b);
            vec2_t endpoints[] = {a, b};
            vec3_t blue = (vec3_t){0.0f, 0.0f, 1.0f};

            R_PushCmd((struct rcmd){
                .func = R_GL_DrawLine,
                .nargs = 4,
                .args = {
                    R_PushArg(endpoints, sizeof(endpoints)),
                    R_PushArg(&width, sizeof(width)),
                    R_PushArg(&blue, sizeof(blue)),
                    (void*)G_GetPrevTickMap()
                }
            });

            uint32_t uid;
            kh_foreach_key(curr->ents, uid, {

                int col_offset;
                vec2_t ent_pos = G_Pos_GetXZ(uid);

                if((uid != leader) && in_front_row(uid, leader, curr, &col_offset)) {
                    float distance = -col_offset * (2 * radius + MOVE_BUFFER_DIST);
                    vec2_t target = entity_target_position(anchor, heading, distance);
                    const vec3_t magenta = (vec3_t){1.0, 0.0, 1.0};
                    const float radius = 0.5f;

                    R_PushCmd((struct rcmd){
                        .func = R_GL_DrawSelectionCircle,
                        .nargs = 5,
                        .args = {
                            R_PushArg(&target, sizeof(target)),
                            R_PushArg(&radius, sizeof(radius)),
                            R_PushArg(&width, sizeof(width)),
                            R_PushArg(&magenta, sizeof(magenta)),
                            (void*)G_GetPrevTickMap(),
                        },
                    });

                    vec2_t endpoints[] = {ent_pos, target};
                    float width = 0.5f;

                    R_PushCmd((struct rcmd){
                        .func = R_GL_DrawLine,
                        .nargs = 4,
                        .args = {
                            R_PushArg(endpoints, sizeof(endpoints)),
                            R_PushArg(&width, sizeof(width)),
                            R_PushArg(&magenta, sizeof(magenta)),
                            (void*)G_GetPrevTickMap()
                        }
                    });
                }else if(uid != leader) {
                    uint32_t unit = unit_in_front(uid, curr);
                    if(unit != NULL_UID) {

                        vec2_t from = ent_pos;
                        vec2_t to = G_Pos_GetXZ(unit);
                        vec2_t endpoints[] = {from, to};
                        vec3_t green = (vec3_t){0.0f, 1.0f, 0.0f};
                        float width = 0.5f;

                        R_PushCmd((struct rcmd){
                            .func = R_GL_DrawLine,
                            .nargs = 4,
                            .args = {
                                R_PushArg(endpoints, sizeof(endpoints)),
                                R_PushArg(&width, sizeof(width)),
                                R_PushArg(&green, sizeof(green)),
                                (void*)G_GetPrevTickMap()
                            }
                        });
                    }
                }

                /* Entities currently experiencing a drag force 
                 * will have a red circle around them */
                vec2_t drag_force = Move_Formation_DragForce(uid);
                if(PFM_Vec2_Len(&drag_force) > EPSILON) {
                    
                    vec3_t red = (vec3_t){1.0f, 0.0f, 0.0f};
                    float marker_radius = radius;
                    if(uid == leader) {
                        marker_radius += 1.0f;
                    }

                    R_PushCmd((struct rcmd){
                        .func = R_GL_DrawSelectionCircle,
                        .nargs = 5,
                        .args = {
                            R_PushArg(&ent_pos, sizeof(ent_pos)),
                            R_PushArg(&marker_radius, sizeof(marker_radius)),
                            R_PushArg(&width, sizeof(width)),
                            R_PushArg(&red, sizeof(red)),
                            (void*)G_GetPrevTickMap(),
                        },
                    });
                }
            });
        }
    });
}

static void on_render_3d(void *user, void *event)
{
    enum nav_layer layer;
    struct sval setting;
    int cell_index;
    ss_e status;
    (void)status;

    status = Settings_Get("pf.debug.navigation_layer", &setting);
    assert(status == SS_OKAY);
    layer = setting.as_int;

    status = Settings_Get("pf.debug.formation_cell_index", &setting);
    assert(status == SS_OKAY);
    cell_index = setting.as_int;

    status = Settings_Get("pf.debug.show_formations", &setting);
    assert(status == SS_OKAY);
    bool enabled = setting.as_bool;

    if(enabled) {
        render_formations();
    }

    status = Settings_Get("pf.debug.show_formations_occupied_field", &setting);
    assert(status == SS_OKAY);
    enabled = setting.as_bool;

    if(enabled) {
        render_formations_occupied_field(layer);
        render_islands_field(layer);
    }

    status = Settings_Get("pf.debug.show_formations_assignment", &setting);
    assert(status == SS_OKAY);
    enabled = setting.as_bool;

    if(enabled) {
        render_formation_assignment();
    }

    status = Settings_Get("pf.debug.show_formations_cell_arrival_field", &setting);
    assert(status == SS_OKAY);
    enabled = setting.as_bool;

    if(enabled) {
        formation_id_t fid;
        enum selection_type type;
        const vec_entity_t *sel = G_Sel_Get(&type);
        if(vec_size(sel) > 0 && ((fid = Move_Formation_GetForEnt(vec_AT(sel, 0))) != NULL_FID)) {
            khiter_t k = kh_get(formation, s_formations, fid);
            if(k != kh_end(s_formations)) {
                struct formation *formation = &kh_val(s_formations, k);
                render_cell_arrival_field(formation, cell_index);
            }
        }
    }

    status = Settings_Get("pf.debug.show_formations_forces", &setting);
    assert(status == SS_OKAY);
    enabled = setting.as_bool;

    if(enabled) {
        render_formation_forces();
    }
}

static bool event_triggered_recalculate(struct formation *formation, struct block_event *event)
{
    struct entity_block_desc *desc = &event->desc;
    if(!G_EntityExists(desc->uid))
        return false;

    khiter_t k;
    if((k = kh_get(entity, formation->ents, desc->uid)) != kh_end(formation->ents))
        return false;

    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);

    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;

    const float tile_x_dim = chunk_x_dim / nav_res.tile_w;
    const float tile_z_dim = chunk_z_dim / nav_res.tile_h;

    const int arrival_res = formation->field_res + 1;
    const float field_x_dim = tile_x_dim * arrival_res;
    const float field_z_dim = tile_z_dim * arrival_res;

    vec2_t base = formation->center;
    vec2_t delta = (vec2_t){field_x_dim/2.0f, -field_z_dim/2.0f};
    PFM_Vec2_Add(&base, &delta, &base);

    struct box field_bounds = (struct box){
        base.x,
        base.z,
        field_x_dim,
        field_z_dim
    };
    return C_CircleRectIntersection(desc->pos, desc->radius, field_bounds);
}

static void on_entity_unblock(void *user, void *event)
{
    uint32_t tick = G_ClockTicks();
    struct block_event block_event = (struct block_event){
        .type = EVENT_MOVABLE_ENTITY_UNBLOCK,
        .desc = *(struct entity_block_desc*)event,
        .tick_recorded = tick
    };
    queue_event_push(&s_events, &block_event);
}

static void on_entity_block(void *user, void *event)
{
    uint32_t tick = G_ClockTicks();
    struct block_event block_event = (struct block_event){
        .type = EVENT_MOVABLE_ENTITY_BLOCK,
        .desc = *(struct entity_block_desc*)event,
        .tick_recorded = tick
    };
    queue_event_push(&s_events, &block_event);
}

static void on_building_found(void *user, void *event)
{
    uint32_t tick = G_ClockTicks();
    struct block_event block_event = (struct block_event){
        .type = EVENT_MOVABLE_ENTITY_BLOCK,
        .desc = *(struct entity_block_desc*)event,
        .tick_recorded = tick
    };
    queue_event_push(&s_events, &block_event);
}

static void on_building_remove(void *user, void *event)
{
    uint32_t tick = G_ClockTicks();
    struct block_event block_event = (struct block_event){
        .type = EVENT_MOVABLE_ENTITY_UNBLOCK,
        .desc = *(struct entity_block_desc*)event,
        .tick_recorded = tick
    };
    queue_event_push(&s_events, &block_event);
}

static void on_1hz_tick(void *user, void *event)
{
    struct cell_recompute_desc desc;
    while(queue_cell_recompute_pop(&s_requests, &desc)) {

        khiter_t k = kh_get(formation, s_formations, desc.fid);
        if(k == kh_end(s_formations))
            continue;
        /* The entity may have died or been re-ordered into a different
         * formation since the request was queued.
         */
        if(Move_Formation_GetForEnt(desc.uid) != desc.fid)
            continue;
        struct formation *formation = &kh_val(s_formations, k);
        struct cell_field_work *work = cell_get_work(desc.uid);
        if(!work)
            continue;

        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *sub = &vec_AT(&formation->subformations, i);
            khiter_t k = kh_get(assignment, sub->assignment, desc.uid);
            if(k == kh_end(sub->assignment))
                continue;

            struct coord coord = kh_val(sub->assignment, k);
            struct cell *cell = &vec_AT(&sub->cells,
                CELL_IDX(coord.r, coord.c, sub->ncols));

            switch(desc.type) {
            case CELL_FIELD:
                if(!work->consumed) {
                    work->recompute_pending = true;
                }else{
                    dispatch_cell_task(formation, formation->center, desc.uid, sub, work, cell,
                        cell_field_task, NULL);
                }
                break;
            case CELL_FIXUP:
                if(work->consumed) {
                    dispatch_cell_task(formation, formation->center, desc.uid, sub, work, cell,
                        cell_field_fixup_task, NULL);
                }
                break;
            default: assert(0);
            }
        }
    }

    khash_t(entity) *need_recompute = kh_init(entity);
    uint32_t ticks = G_ClockTicks();
    struct block_event block_event;
    while(queue_event_pop(&s_events, &block_event)) {

        formation_id_t fid;
        struct formation *formation;
        kh_foreach_val_ptr(s_formations, fid, formation, {
            khiter_t k;
            if((k = kh_get(entity, need_recompute, fid)) != kh_end(need_recompute))
                continue;
            if(!SDL_TICKS_PASSED(block_event.tick_recorded, formation->created_tick))
                continue;
            if(!event_triggered_recalculate(formation, &block_event))
                continue;
            int status;
            k = kh_put(entity, need_recompute, fid, &status);
            assert(status != -1);
        });
    }
    formation_id_t fid;
    kh_foreach_key(need_recompute, fid, {
        khiter_t k = kh_get(formation, s_formations, fid);
        assert(k != kh_end(s_formations));
        struct formation *formation = &kh_val(s_formations, k);
        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *curr = &vec_AT(&formation->subformations, i);
            if(curr->state != SUBFORMATION_READY)
                continue;
            invalidate_cell_arrival_fields(curr);
        }
    });
    kh_destroy(entity, need_recompute);
}

static void destroy_subformation(struct subformation *formation)
{
    complete_cell_field_work(formation, false);
    vec_work_destroy(&formation->futures);
    PF_FREE(formation->cell_rasters);
    PF_FREE(formation->cell_costs);
    vec_tile_destroy(&formation->blocked_tiles);
    vec_cell_destroy(&formation->cells);
    kh_destroy(result, formation->results);
    kh_destroy(assignment, formation->assignment);
    kh_destroy(reverse, formation->reverse);
    kh_destroy(entity, formation->ents);
}

static void destroy_formation(struct formation *formation)
{
    if(formation->reserved) {
        reserve_cells(formation, -1);
        formation->reserved = false;
    }
    for(int i = 0; i < vec_size(&formation->work); i++) {
        struct cell_assignment_work *work = &vec_AT(&formation->work, i);
        complete_cell_assignment_work(work, false);
        cell_assignment_work_destroy(work);
    }
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *sub = &vec_AT(&formation->subformations, i);
        destroy_subformation(sub);
    }
    vec_assignment_work_destroy(&formation->work);
    kh_destroy(entity, formation->ents);
    vec_subformation_destroy(&formation->subformations);
    kh_destroy(assignment, formation->sub_assignment);
    PF_FREE(formation->occupied);
    PF_FREE(formation->islands);
}

static khash_t(entity) *copy_vector(const vec_entity_t *ents)
{
    khash_t(entity) *ret = kh_init(entity);
    if(!ret)
        return NULL;
    if(kh_resize(entity, ret, vec_size(ents)) != 0)
        return NULL;
    for(int i = 0; i < vec_size(ents); i++) {
        uint32_t uid = vec_AT(ents, i);
        int status;
        khiter_t k = kh_put(entity, ret, uid, &status);
        assert(status != -1);
    }
    return ret;
}

static size_t contains_layer(enum nav_layer layer, enum nav_layer *layers, size_t count)
{
    for(int i = 0; i < count; i++) {
        if(layers[i] == layer)
            return true;
    }
    return false;
}

static int compare_layers(const void *a, const void *b)
{
    enum nav_layer layer_a = *(enum nav_layer*)a;
    enum nav_layer layer_b = *(enum nav_layer*)b;
    return (layer_a - layer_b);
}

static size_t formation_layers(vec_subformation_t *subformations, enum nav_layer *out_layers)
{
    size_t ret = 0;
    for(int i = 0; i < vec_size(subformations); i++) {
        struct subformation *curr = &vec_AT(subformations, i);
        if(!contains_layer(curr->layer, out_layers, ret))
            out_layers[ret++] = curr->layer;
    }
    qsort(out_layers, ret, sizeof(enum nav_layer), compare_layers);
    return ret;
}

static struct result cell_field_task(void *arg)
{
    PERF_ENTER();

    struct cell_field_work *work = arg;
    struct cell_field_work_input *input = &work->input;
    uint8_t *result = work->result;
    struct refcounted_map *map = work->map;
    int arrival_res = input->field_res + 1;
    size_t size = workspace_size(arrival_res);

    void *workspace = scratch_take();
    if(!workspace) {
        memset(result, 0, (size_t)arrival_res * arrival_res / 2);
        sp_release(map);
        PERF_RETURN(NULL_RESULT);
    }

    M_NavCellArrivalFieldCreate(map->snapshot, arrival_res, arrival_res,
        input->layer, input->enemy_faction_mask, input->cell_tile, input->center_tile,
        result, workspace, size, &work->overlay, work->costs);

    scratch_give(workspace);
    sp_release(map);
    work->done_pc = SDL_GetPerformanceCounter();
    PERF_RETURN(NULL_RESULT);
}

static struct result cell_field_fixup_task(void *arg)
{
    PERF_ENTER();

    struct cell_field_work *work = arg;
    struct cell_field_work_input *input = &work->input;
    uint8_t *result = work->result;
    struct refcounted_map *map = work->map;
    int arrival_res = input->field_res + 1;
    size_t size = workspace_size(arrival_res);

    void *workspace = scratch_take();
    if(!workspace) {
        memset(result, 0, (size_t)arrival_res * arrival_res / 2);
        sp_release(map);
        PERF_RETURN(NULL_RESULT);
    }

    M_NavCellArrivalFieldCreate(map->snapshot, arrival_res, arrival_res,
        input->layer, input->enemy_faction_mask, input->cell_tile, input->center_tile,
        result, workspace, size, &work->overlay, NULL);
    Sched_TryYield();
    M_NavCellArrivalFieldUpdateToNearestPathable(map->snapshot,
        arrival_res, arrival_res, input->layer, input->enemy_faction_mask,
        input->curr_tile, input->center_tile, result, workspace, size, &work->overlay);

    scratch_give(workspace);
    sp_release(map);
    work->done_pc = SDL_GetPerformanceCounter();
    PERF_RETURN(NULL_RESULT);
}

/* The costs of the ground for one of the fields handed out together, NULL if it is not to
 * have them. 'made' tells which of the two grids have been.
 */
static const uint8_t *shared_costs(const struct map *map, const struct subformation *sub,
                                   const struct cell_field_work *work, bool straggler,
                                   bool made[2])
{
    const size_t res = work->input.field_res + 1;
    if(!sub->cell_costs || !M_NavCellCostGridServes(map, res, res,
        work->input.cell_tile, work->input.center_tile))
        return NULL;

    uint8_t *ret = sub->cell_costs + (straggler ? M_NavCellCostGridSize(res, res) : 0);
    if(!made[straggler]) {
        made[straggler] = M_NavCellCostGridCreate(map, res, res, work->input.layer,
            work->input.enemy_faction_mask, work->input.center_tile, &work->overlay, ret);
    }
    return made[straggler] ? ret : NULL;
}

/* 'shared' tells which costs of the ground the fields handed out with this one have; NULL
 * for a field on its own
 */
static void dispatch_cell_task(struct formation *parent, vec2_t center, uint32_t uid,
                               struct subformation *formation, struct cell_field_work *work, 
                               struct cell *cell, struct result (*func)(void*), bool *shared)
{
    ASSERT_IN_MAIN_THREAD();

    struct refcounted_map *rmap = Move_NavSnapshotAcquire();
    if(!rmap) {
        work->tid = NULL_TID;
        return;
    }
    struct map_resolution res;
    M_NavGetResolution(rmap->snapshot, &res);
    vec3_t map_pos = M_GetPos(rmap->snapshot);

    vec2_t bpos = bin_to_tile_clamped(cell->pos, center, parent->field_res);
    bpos = M_ClampedMapCoordinate(rmap->snapshot, bpos);

    struct tile_desc cell_td;
    bool exists = M_Tile_DescForPoint2D(res, map_pos, bpos, &cell_td);
	(void)exists;
    assert(exists);

    struct tile_desc center_td;
    exists = M_Tile_DescForPoint2D(res, map_pos,
        bin_to_tile(center, center, parent->field_res), &center_td);
    assert(exists);

    if(func == cell_field_fixup_task) {

        struct box bounds = M_Tile_Bounds(res, map_pos, work->input.curr_tile);
        vec2_t center = (vec2_t){bounds.x - bounds.width / 2.0, bounds.z + bounds.height / 2.0};

        if(!M_NavPositionBlocked(rmap->snapshot, formation->layer, center)) {
            work->tid = NULL_TID;
            sp_release(rmap);
            return;
        }
    }

    work->consumed = false;
    work->recompute_pending = false;
    work->stale = false;
    work->map = rmap;
    work->overlay = (struct nav_cell_overlay){formation->blocked_tiles.array,
        vec_size(&formation->blocked_tiles)};
    work->costs = NULL;
    work->uid = uid;
    work->last_update_ticks = G_ClockTicks();

    work->input.layer = formation->layer;
    work->input.enemy_faction_mask = G_GetEnemyFactions(formation->faction_id);
    /* The mask is the set of factions whose blocker stamps this field may walk
     * through. A straggler is walled out by its own side, so let it phase back
     * in rather than give up outside.
     */
    if(cell->member == MEMBER_STRAGGLER)
        work->input.enemy_faction_mask |= (0x1 << formation->faction_id);
    work->input.field_res = parent->field_res;
    work->input.cell_tile = cell_td;
    work->input.center_tile = center_td;
    if(shared) {
        work->costs = shared_costs(rmap->snapshot, formation, work,
            cell->member == MEMBER_STRAGGLER, shared);
    }

    khiter_t k = kh_get(result, formation->results, uid);
    const uint8_t *published = (k != kh_end(formation->results)) ? kh_val(formation->results, k) : NULL;
    work->result = (published == work->rasters[0]) ? work->rasters[1] : work->rasters[0];

    work->dispatch_tick = G_SimTick();
    work->due_tick = cell_field_due_tick();
    work->done_pc = 0;
    LF_STORE(&work->future.status, FUTURE_INCOMPLETE, LF_SC);
    work->tid = Sched_Create(31, func, work, "formation::work", &work->future, 0);
    if(work->tid == NULL_TID) {
        func(work);
        LF_STORE(&work->future.status, FUTURE_COMPLETE, LF_SC);
    }
}

static void request_cell_recompute(formation_id_t fid, uint32_t uid)
{
    struct cell_recompute_desc desc = (struct cell_recompute_desc){
        .type = CELL_FIELD,
        .fid = fid,
        .uid = uid
    };
    queue_cell_recompute_push(&s_requests, &desc);
}

static void request_cell_fixup(formation_id_t fid, uint32_t uid)
{
    struct cell_recompute_desc desc = (struct cell_recompute_desc){
        .type = CELL_FIXUP,
        .fid = fid,
        .uid = uid
    };
    queue_cell_recompute_push(&s_requests, &desc);
}

static void dispatch_cell_field_work(struct formation *parent, vec2_t center, 
                                     struct subformation *formation)
{
    /* Reserve the appropriate amount of space in the vector. 
     * Futures cannot be moved in memory once the corresponding 
     * task is dispatched. 
     */
    size_t nents = kh_size(formation->ents);
    vec_work_resize(&formation->futures, nents);
    formation->futures.size = nents;

    /* The rasters block must likewise stay pinned while tasks are in
     * flight; it is only ever replaced here, before any dispatch.
     */
    size_t arrival_res = parent->field_res + 1;
    size_t raster_size = arrival_res * arrival_res / 2;
    PF_FREE(formation->cell_rasters);
    formation->cell_rasters = PF_MALLOC(2 * nents * raster_size);
    kh_clear(result, formation->results);
    if(!formation->cell_rasters)
        return;

    build_blocked_overlay(parent, formation);
    PF_FREE(formation->cell_costs);
    formation->cell_costs = PF_MALLOC(2 * M_NavCellCostGridSize(arrival_res, arrival_res));
    bool shared[2] = {false, false};

    int i = 0;
    uint32_t uid;
    kh_foreach_key(formation->ents, uid, {
        struct cell_field_work *curr = &vec_AT(&formation->futures, i);
        curr->rasters[0] = formation->cell_rasters + i * raster_size;
        curr->rasters[1] = formation->cell_rasters + (nents + i) * raster_size;

        khiter_t k = kh_get(assignment, formation->assignment, uid);
        assert(k != kh_end(formation->assignment));
        struct coord coord = kh_val(formation->assignment, k);
        struct cell *cell = &vec_AT(&formation->cells,
            CELL_IDX(coord.r, coord.c, formation->ncols));
        dispatch_cell_task(parent, center, uid, formation, curr, cell, cell_field_task, shared);
        i++;
    });
}

static void complete_cell_field_work(struct subformation *formation, bool yield)
{
    for(int j = 0; j < vec_size(&formation->futures); j++) {
        struct cell_field_work *curr = &vec_AT(&formation->futures, j);
        if(curr->tid == NULL_TID)
            continue;
        if(yield) {
            Sched_AwaitAll(&curr->tid, &curr->future, 1);
            continue;
        }
        while(!Sched_FutureIsReady(&curr->future)) {
            Sched_RunSync(curr->tid);
            if(yield) {
                Sched_TryYield();
            }
        }
    }
}

static uint64_t cell_field_due_tick(void)
{
    uint64_t due = MAX(G_SimTick() + CELL_FIELD_JOIN_TICKS, s_field_due_tick);
    if(due == s_field_due_tick && s_field_due_count >= CELL_FIELDS_PER_TICK)
        due++;
    if(due != s_field_due_tick) {
        s_field_due_tick = due;
        s_field_due_count = 0;
    }
    s_field_due_count++;
    return due;
}

/* Waits for a task's work, helping it along; the wait is logged as the producer's */
static void join_work(const char *producer, uint32_t tid, const struct future *future,
                      uint64_t dispatch_tick, const uint64_t *done_pc)
{
    uint64_t wait_start = SDL_GetPerformanceCounter();
    if(!Sched_FutureIsReady(future))
        Sched_AwaitHelping(tid, future);
    Perf_RecordJoin(producer, dispatch_tick, G_SimTick(), *done_pc,
        SDL_GetPerformanceCounter() - wait_start);
}

/* Whether the field's work is taken up this tick: from its due tick on */
static bool cell_field_joined(struct cell_field_work *work)
{
    if(G_SimTick() < work->due_tick)
        return false;
    /* One whose dispatch was turned down has no task to wait for */
    if(work->tid == NULL_TID && !Sched_FutureIsReady(&work->future))
        return false;
    join_work("fcell", work->tid, &work->future, work->dispatch_tick, &work->done_pc);
    return true;
}

static void on_60hz_tick(void *user, void *event)
{
    layout_arriving_formations();

    /* Consume cell assignment work results 
    */
    struct formation *formation;
    kh_foreach_ptr(s_formations, formation, {

        if(Move_NavSnapshotGeneration() <= formation->snapshot_gen)
            continue;
        for(int i = 0; i < vec_size(&formation->work); i++) {
            struct cell_assignment_work *work = &vec_AT(&formation->work, i);
            if(work->destroyed)
                continue;
            struct subformation *sub = &vec_AT(&formation->subformations, i);
            if(G_SimTick() >= work->dispatch_tick + ASSIGNMENT_JOIN_TICKS) {
                join_work("fasg", work->tid, &work->future, work->dispatch_tick, &work->done_pc);
                collect_cell_assignment_result(work, formation, sub);
                cell_assignment_work_destroy(work);

                compute_all_blocked(formation);
                dispatch_cell_field_work(formation, formation->center, sub);
            }
        }
    });

    /* Consume cell field work results 
     */
    kh_foreach_ptr(s_formations, formation, {

        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *sub = &vec_AT(&formation->subformations, i);
            for(int j = 0; j < vec_size(&sub->futures); j++) {
                struct cell_field_work *curr = &vec_AT(&sub->futures, j);
                uint32_t uid = curr->uid;
                if(curr->recompute_pending && cell_field_joined(curr)) {
                    /* The unit may have been removed from the subformation
                     * while its recompute was pending.
                     */
                    khiter_t k = kh_get(assignment, sub->assignment, uid);
                    if(k == kh_end(sub->assignment)) {
                        curr->recompute_pending = false;
                    }else{
                        struct coord coord = kh_val(sub->assignment, k);
                        struct cell *cell = &vec_AT(&sub->cells,
                            CELL_IDX(coord.r, coord.c, sub->ncols));
                        dispatch_cell_task(formation, formation->center, uid, sub, curr, cell,
                            cell_field_task, NULL);
                    }
                }
                if(!curr->consumed && cell_field_joined(curr)) {
                    /* Publish the result */
                    int ret;
                    khiter_t k = kh_put(result, sub->results, curr->uid, &ret);
                    assert(ret != -1);
                    kh_val(sub->results, k) = curr->result;
                    curr->consumed = true;
                }
            }
        }
    });
}

/* Whether a member of the formation has no placed cell to go to. */
static bool formation_has_unplaced_member(struct formation *formation)
{
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *sub = &vec_AT(&formation->subformations, i);
        struct coord coord;
        kh_foreach_value(sub->assignment, coord, {
            struct cell *cell = &vec_AT(&sub->cells, CELL_IDX(coord.r, coord.c, sub->ncols));
            if(cell->state == CELL_NOT_PLACED)
                return true;
        });
    }
    return false;
}

/* The cells were laid out against the ground as it stood at the order, which
 * a battle may have filled; once the formation reaches its ground, and only
 * if some members were left without a cell, it is laid out again as the
 * ground stands now. This happens at most once per order.
 */
static bool formation_wants_layout(struct formation *formation)
{
    if(formation->laid_out_on_arrival)
        return false;
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *sub = &vec_AT(&formation->subformations, i);
        if(sub->state != SUBFORMATION_READY || !vec_AT(&formation->work, i).destroyed)
            return false;
    }
    bool arrived = false;
    uint32_t uid;
    kh_foreach_key(formation->ents, uid, {
        if(inside_arrival_field_bounds(formation, G_Pos_GetXZ(uid))) {
            arrived = true;
            break;
        }
    });
    if(!arrived)
        return false;
    /* Judged once on arrival, whatever the answer. */
    formation->laid_out_on_arrival = true;
    return formation_has_unplaced_member(formation);
}

static void layout_formation_on_arrival(formation_id_t fid, struct formation *formation)
{
    ASSERT_IN_MAIN_THREAD();

    /* The cell fields in flight write into buffers the new layout replaces. */
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        complete_cell_field_work(&vec_AT(&formation->subformations, i), false);
    }
    if(formation->reserved) {
        reserve_cells(formation, -1);
        formation->reserved = false;
    }

    enum nav_layer layers[NAV_LAYER_MAX];
    size_t nlayers = formation_layers(&formation->subformations, layers);
    for(int i = 0; i < nlayers; i++) {
        init_occupied_field(s_map, layers[i], formation->center, formation->target,
            formation->field_res, true, formation_enemies(formation),
            occupied_layer(formation, layers[i]));
        init_islands_field(s_map, layers[i], formation->center, formation->field_res,
            islands_layer(formation, layers[i]));
    }

    size_t before = 0, after = 0;
    float box_radius = box_cell_radius(&formation->subformations);
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *sub = &vec_AT(&formation->subformations, i);
        for(int j = 0; j < vec_size(&sub->cells); j++) {
            struct cell *cell = &vec_AT(&sub->cells, j);
            if(cell->state == CELL_NOT_OCCUPIED || cell->state == CELL_OCCUPIED)
                before++;
            if(cell->state != CELL_NOT_USED || formation->type != FORMATION_BOX)
                *cell = (struct cell){CELL_NOT_PLACED};
        }
        kh_clear(assignment, sub->assignment);
        kh_clear(reverse, sub->reverse);
        kh_clear(result, sub->results);
        sub->state = SUBFORMATION_COMPUTING_ASSIGNMENT;

        float cell_radius = (formation->type == FORMATION_BOX) ? box_radius : sub->unit_radius;
        place_subformation(formation->type, cell_radius, sub, formation->center,
            formation->target, formation->orientation, formation->field_res,
            formation->occupied, formation->islands);
        mark_unused_cells(sub);
        for(int j = 0; j < vec_size(&sub->cells); j++) {
            if(vec_AT(&sub->cells, j).state == CELL_NOT_OCCUPIED)
                after++;
        }

        struct cell_assignment_work *work = &vec_AT(&formation->work, i);
        cell_assignment_work_init(work, sub, fid, i);
    }
    reserve_cells(formation, +1);
    formation->reserved = true;
    formation->snapshot_gen = Move_NavSnapshotGeneration();
    dispatch_cell_assignment_work(formation);

    struct sval log_setting;
    if((Settings_Get("pf.debug.log_perf_csv", &log_setting) == SS_OKAY) && log_setting.as_bool) {
        fprintf(stdout, "[form-layout] %u,%d,%zu,%zu\n", fid,
            (int)kh_size(formation->ents), before, after);
    }
}

static void layout_arriving_formations(void)
{
    formation_id_t fid;
    struct formation *formation;
    kh_foreach_val_ptr(s_formations, fid, formation, {
        if(formation_wants_layout(formation))
            layout_formation_on_arrival(fid, formation);
    });
}

static uint8_t *cell_get_field(uint32_t uid)
{
    formation_id_t fid = Move_Formation_GetForEnt(uid);
    if(fid == NULL_FID)
        return NULL;

    khiter_t k = kh_get(formation, s_formations, fid);
    assert(k != kh_end(s_formations));
    struct formation *formation = &kh_val(s_formations, k);

    khiter_t l = kh_get(assignment, formation->sub_assignment, uid);
    assert(l != kh_end(formation->sub_assignment));
    int idx = kh_val(formation->sub_assignment, l).r;
    struct subformation *sub = &vec_AT(&formation->subformations, idx);

    khiter_t m = kh_get(result, sub->results, uid);
    if(m == kh_end(sub->results))
        return NULL;
    return kh_val(sub->results, m);
}

static struct cell_field_work *cell_get_work(uint32_t uid)
{
    formation_id_t fid = Move_Formation_GetForEnt(uid);
    if(fid == NULL_FID)
        return NULL;

    khiter_t k = kh_get(formation, s_formations, fid);
    assert(k != kh_end(s_formations));
    struct formation *formation = &kh_val(s_formations, k);

    khiter_t l = kh_get(assignment, formation->sub_assignment, uid);
    assert(l != kh_end(formation->sub_assignment));
    int idx = kh_val(formation->sub_assignment, l).r;
    struct subformation *sub = &vec_AT(&formation->subformations, idx);

    for(int i = 0; i < vec_size(&sub->futures); i++) {
        struct cell_field_work *curr = &vec_AT(&sub->futures, i);
        if(curr->uid == uid)
            return curr;
    }
    /* The subformation has not dispatched its field work yet, which is
     * possible when the entity was recently moved to a new formation
     * that is still computing its cell assignment.
     */
    return NULL;
}

static enum flow_dir cell_get_dir(const uint8_t *field, int arrival_res, int r, int c)
{
    assert(r >= 0 && r < arrival_res);
    assert(c >= 0 && c < arrival_res);

    size_t row_size = arrival_res / 2;
    size_t aligned_c = (c - (c % 2)) / 2;
    size_t byte_index = r * row_size + aligned_c;
    enum flow_dir dir;
    if(c % 2 == 1) {
        dir = (field[byte_index] & 0x0f) >> 0;
    }else{
        dir = (field[byte_index] & 0xf0) >> 4;
    }
    return dir;
}

static bool inside_arrival_field_bounds(struct formation *formation, vec2_t pos)
{
    struct map_resolution nav_res;
    M_NavGetResolution(s_map, &nav_res);

    const float chunk_x_dim = TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE;
    const float chunk_z_dim = TILES_PER_CHUNK_HEIGHT * Z_COORDS_PER_TILE;
    const float buffer = 10.0f;

    const float tile_x_dim = chunk_x_dim / nav_res.tile_w;
    const float tile_z_dim = chunk_z_dim / nav_res.tile_h;

    const float field_x_dim = tile_x_dim * formation->field_res - buffer;
    const float field_z_dim = tile_z_dim * formation->field_res - buffer;

    vec2_t center = formation->center;
    vec2_t corners[] = {
        (vec2_t){center.x + field_x_dim / 2.0f, center.z - field_z_dim / 2.0f},
        (vec2_t){center.x - field_x_dim / 2.0f, center.z - field_z_dim / 2.0f},
        (vec2_t){center.x - field_x_dim / 2.0f, center.z + field_z_dim / 2.0f},
        (vec2_t){center.x + field_x_dim / 2.0f, center.z + field_z_dim / 2.0f}
    };
    return C_PointInsideRect2D(pos, corners[0], corners[1], corners[2], corners[3]);
}

static struct formation *formation_for_ent(uint32_t uid)
{
    formation_id_t fid = Move_Formation_GetForEnt(uid);
    if(fid == NULL_FID)
        return NULL;

    khiter_t k = kh_get(formation, s_formations, fid);
    assert(k != kh_end(s_formations));
    return &kh_val(s_formations, k);
}

static struct cell *cell_for_ent(struct formation *formation, uint32_t uid)
{
    khiter_t k = kh_get(assignment, formation->sub_assignment, uid);
    assert(k != kh_end(formation->sub_assignment));
    size_t sub_idx = kh_val(formation->sub_assignment, k).r;
    struct subformation *sub = &vec_AT(&formation->subformations, sub_idx);

    khiter_t l = kh_get(assignment, sub->assignment, uid);
    if(l == kh_end(sub->assignment))
        return NULL;

    struct coord cell_coord = kh_val(sub->assignment, l);
    size_t cell_idx = cell_coord.r * sub->ncols + cell_coord.c;
    return &vec_AT(&sub->cells, cell_idx);
}

/* Blocker churn invalidates the fields, but does not rebuild them: an
 * arriving unit refreshes its own field through the rate-limited
 * Move_Formation_UpdateFieldIfNeeded, and nothing else reads them. The
 * eager per-event rebuild kept every intersecting formation's fields
 * flooding continuously through a melee (~60% of all engine CPU) with
 * almost no readers.
 */
static void invalidate_cell_arrival_fields(struct subformation *formation)
{
    /* Walk the futures rather than the entity set: the two can no longer
     * be paired up positionally once units have been removed, and stale
     * entries for removed units must be skipped.
     */
    for(int i = 0; i < vec_size(&formation->futures); i++) {
        struct cell_field_work *curr = &vec_AT(&formation->futures, i);
        if(!curr->consumed)
            continue;
        curr->stale = true;
    }
}

static quat_t quat_from_vec(vec2_t dir)
{
    assert(PFM_Vec2_Len(&dir) > EPSILON);

    float angle_rad = atan2(dir.z, dir.x) - M_PI/2.0f;
    return (quat_t) {
        0.0f, 
        1.0f * sin(angle_rad / 2.0f),
        0.0f,
        cos(angle_rad / 2.0f)
    };
}

static void filter_selection_movable(const vec_entity_t *in_sel, vec_entity_t *out_sel)
{
    vec_entity_init(out_sel);
    for(int i = 0; i < vec_size(in_sel); i++) {

        uint32_t uid = vec_AT(in_sel, i);
        uint32_t flags = G_FlagsGet(uid);
        if(!(flags & ENTITY_FLAG_MOVABLE))
            continue;
        vec_entity_push(out_sel, uid);
    }
}

static bool all_same_preferred(const vec_entity_t *ents)
{
    assert(vec_size(ents) > 0);
    uint32_t first_uid = vec_AT(ents, 0);
    enum formation_type first = Move_Formation_GetPreferred(first_uid);
    for(int i = 1; i < vec_size(ents); i++) {
        uint32_t uid = vec_AT(ents, i);
        uint32_t flags = G_FlagsGet(uid);
        enum formation_type curr = Move_Formation_GetPreferred(uid);
        if(curr != first)
            return false;
    }
    return true;
}

static void clear_for_ent(uint32_t uid)
{
    khiter_t k = kh_get(mapping, s_ent_formation_map, uid);
    assert(k != kh_end(s_ent_formation_map));
    kh_del(mapping, s_ent_formation_map, k);
}

/* Returns true if the current cell arrival field for the entity
 * will guide it towards a blocked tile.
 */
static bool will_collide(const uint8_t *field, int arrival_res, enum nav_layer layer,
                         struct coord coord, vec2_t pos)
{
    struct map_resolution res;
    M_NavGetResolution(s_map, &res);
    vec3_t map_pos = M_GetPos(s_map);

    enum flow_dir dir = cell_get_dir(field, arrival_res, coord.r, coord.c);
    vec2_t vec_dir = N_FlowDir(dir);

    float magnitude = 4.0f;
    if(vec_dir.x != 0.0f && vec_dir.z != 0.0f)
        magnitude *= sqrt(2.0f);
    PFM_Vec2_Scale(&vec_dir, magnitude, &vec_dir);

    vec2_t next_pos;
    PFM_Vec2_Add(&pos, &vec_dir, &next_pos);

    if(!M_PointInsideMap(s_map, next_pos))
        return true;

    return M_NavPositionBlocked(s_map, layer, next_pos);
}

/* A member off to fire, or standing to fire, is not on the lattice: the
 * scaffold neither anchors on it nor follows it.
 */
static bool member_away(uint32_t uid)
{
    return Move_SeekingFiringPosition(uid)
        || Move_Seeking(uid)
        || (G_FlagsGet(uid) & ENTITY_FLAG_COMBAT_HELD);
}

static uint32_t subformation_leader_pass(struct subformation *formation, bool skip_away)
{
    /* Find the closest entity to the front row center. This is the tentative
     * formation 'leader'.
     */
    size_t nrows = formation->nrows;
    size_t ncols = formation->ncols;

    /* Iterate rows from front to back */
    for(int row = nrows-1; row >= 0; row--) {
        /* Iterate the columns from the center outwards */
        int left = 0, right = 1;
        int remaining = ncols;
        int center = ncols / 2; /* start at the center */

        while(remaining > 0) {
            int col;
            if(left <= right && (center - left) >= 0) {
                col = center - left;
                left++;
            }else{
                col = center + right;
                right++;
            }
            remaining--;

            /* Try to get the entity for the current cell */
            int cell_idx = CELL_IDX(row, col, formation->ncols);
            khiter_t k = kh_get(reverse, formation->reverse, cell_idx);
            if(k == kh_end(formation->reverse))
                continue;
            if(skip_away && member_away(kh_val(formation->reverse, k)))
                continue;
            return kh_val(formation->reverse, k);
        }
    }
    return NULL_UID;
}

static uint32_t subformation_leader(struct subformation *formation)
{
    uint32_t leader = subformation_leader_pass(formation, true);
    return (leader != NULL_UID) ? leader : subformation_leader_pass(formation, false);
}

static vec2_t entity_heading(uint32_t uid)
{
    vec4_t front = (vec4_t){0.0f, 0.0f, 1.0f, 1.0f};
    quat_t rot = Entity_GetRot(uid);

    mat4x4_t rot_mat;
    PFM_Mat4x4_RotFromQuat(&rot, &rot_mat);

    vec4_t dir;
    PFM_Mat4x4_Mult4x1(&rot_mat, &front, &dir);
    return (vec2_t){dir.x, dir.z};
}

/* The heading is the order's, not the leader's: the leader only turns as it
 * walks, so its facing lags a re-orient by the whole first leg.
 */
static void subformation_anchor_and_heading(uint32_t leader, vec2_t orientation,
                                            vec2_t *out_anchor, vec2_t *out_heading)
{
    *out_anchor = G_Pos_GetXZ(leader);
    *out_heading = orientation;
    if(PFM_Vec2_Len(out_heading) > EPSILON) {
        PFM_Vec2_Normal(out_heading, out_heading);
    }
}

static uint32_t unit_in_front(uint32_t uid, struct subformation *formation)
{
    khiter_t k = kh_get(assignment, formation->assignment, uid);
    assert(k != kh_end(formation->assignment));
    struct coord cell_coord = kh_val(formation->assignment, k);

    int c = cell_coord.c;
    for(int r = cell_coord.r + 1; r < formation->nrows; r++) {
        int idx = CELL_IDX(r, c, formation->ncols);
        struct cell *cell = &vec_AT(&formation->cells, idx);
        if(cell->state != CELL_OCCUPIED)
            continue;
        khiter_t l = kh_get(reverse, formation->reverse, idx);
        if(l != kh_end(formation->reverse) && !member_away(kh_val(formation->reverse, l)))
            return kh_val(formation->reverse, l);
    }
    return NULL_UID;
}

static int front_row_idx(struct subformation *formation)
{
    size_t front = formation->nrows - 1;
    for(int r = front; r >= 0; r--) {
    for(int c = 0; c < formation->ncols; c++) {
        size_t cell_idx = CELL_IDX(r, c, formation->ncols);
        khiter_t k = kh_get(reverse, formation->reverse, cell_idx);
        if(k != kh_end(formation->reverse))
            return r;
    }}
    return 0;
}

static bool in_front_row(uint32_t uid, uint32_t leader, struct subformation *formation, 
                         int *out_col_offset)
{
    khiter_t k = kh_get(assignment, formation->assignment, uid);
    assert(k != kh_end(formation->assignment));
    struct coord cell_coord = kh_val(formation->assignment, k);

    int front_idx = front_row_idx(formation);
    if(cell_coord.r != front_idx)
        return false;

    k = kh_get(assignment, formation->assignment, leader);
    assert(k != kh_end(formation->assignment));
    struct coord leader_coord = kh_val(formation->assignment, k);
    *out_col_offset = cell_coord.c - leader_coord.c;
    return true;
}

static bool ahead_of_target(uint32_t uid, vec2_t target, vec2_t anchor, vec2_t heading,
                            float *out_dist)
{
    /* project pos on heading starting from anchor */
    vec2_t pos = G_Pos_GetXZ(uid);
    vec2_t anchor_to_pos;
    PFM_Vec2_Sub(&pos, &anchor, &anchor_to_pos);
    float ent_proj = PFM_Vec2_Dot(&anchor_to_pos, &heading);

    /* project target on heading starting from anchor */
    vec2_t anchor_to_target;
    PFM_Vec2_Sub(&target, &anchor, &anchor_to_target);
    float target_proj = PFM_Vec2_Dot(&anchor_to_target, &heading);

    const float TOLERANCE = 2.5f;
    *out_dist = ent_proj - target_proj;
    return ((ent_proj - TOLERANCE) > target_proj);
}

static vec2_t entity_target_position(vec2_t anchor, vec2_t heading, float distance)
{
    vec2_t perpendicular = (vec2_t){-heading.z, heading.x};
    PFM_Vec2_Normal(&perpendicular, &perpendicular);
    PFM_Vec2_Scale(&perpendicular, distance, &perpendicular);

    vec2_t ret;
    PFM_Vec2_Add(&anchor, &perpendicular, &ret);
    return ret;
}

static bool leader_should_slow_dowm(uint32_t leader, struct subformation *formation,
                                    vec2_t orientation)
{
    vec2_t anchor, heading;
    subformation_anchor_and_heading(leader, orientation, &anchor, &heading);
    float radius = G_GetSelectionRadius(leader);

    khiter_t k = kh_get(assignment, formation->assignment, leader);
    assert(k != kh_end(formation->assignment));
    struct coord leader_coord = kh_val(formation->assignment, k);

    int front_row = front_row_idx(formation);
    for(int c = 0; c < formation->ncols; c++) {
        int idx = CELL_IDX(front_row, c, formation->ncols);
        khiter_t k = kh_get(reverse, formation->reverse, idx);
        if(k == kh_end(formation->reverse))
            continue;

        uint32_t uid = kh_val(formation->reverse, k);
        if(member_away(uid))
            continue;
        int col_offset = c - leader_coord.c;
        float distance = -col_offset * (2 * radius + MOVE_BUFFER_DIST);
        vec2_t target = entity_target_position(anchor, heading, distance);

        float amount;
        if(!ahead_of_target(uid, target, anchor, heading, &amount) 
        && (fabsf(amount) > 5.0f)) {
            return true;
        }
    }
    return false;
}

static vec2_t follow_force(uint32_t uid, struct subformation *formation)
{
    uint32_t unit = unit_in_front(uid, formation);
    if(unit == NULL_UID)
        return (vec2_t){0.0f, 0.0f};

    vec2_t ent_pos = G_Pos_GetXZ(uid);
    vec2_t front_pos = G_Pos_GetXZ(unit);

    vec2_t delta;
    PFM_Vec2_Sub(&front_pos, &ent_pos, &delta);
    if(PFM_Vec2_Len(&delta) > EPSILON) {
        PFM_Vec2_Normal(&delta, &delta);
    }
    return delta;
}

static size_t subformation_index(struct formation *formation, struct subformation *sub)
{
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *curr = &vec_AT(&formation->subformations, i);
        if(curr == sub)
            return i;
    }
    return 0;
}

static bool subformation_save_state(struct formation *parent, struct subformation *sub, 
                                    struct SDL_RWops *stream)
{
    /* The root has no parent; the index helper would name subformation 0. */
    int parent_idx = sub->parent ? (int)subformation_index(parent, sub->parent) : -1;
    struct attr parent_attr = (struct attr){
        .type = TYPE_INT,
        .val.as_int = parent_idx
    };
    CHK_TRUE_RET(Attr_Write(stream, &parent_attr, "parent_idx"));

    struct attr nchildren = (struct attr){
        .type = TYPE_INT,
        .val.as_int = sub->nchildren
    };
    CHK_TRUE_RET(Attr_Write(stream, &nchildren, "nchildren"));

    for(int i = 0; i < sub->nchildren; i++) {

        struct attr child_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = subformation_index(parent, sub->children[i])
        };
        CHK_TRUE_RET(Attr_Write(stream, &child_attr, "child_idx"));
    }

    struct attr unit_radius = (struct attr){
        .type = TYPE_FLOAT,
        .val.as_float = sub->unit_radius
    };
    CHK_TRUE_RET(Attr_Write(stream, &unit_radius, "unit_radius"));

    struct attr layer = (struct attr){
        .type = TYPE_INT,
        .val.as_int = sub->layer
    };
    CHK_TRUE_RET(Attr_Write(stream, &layer, "layer"));

    struct attr faction_id = (struct attr){
        .type = TYPE_INT,
        .val.as_int = sub->faction_id
    };
    CHK_TRUE_RET(Attr_Write(stream, &faction_id, "faction_id"));

    struct attr reachable_target = (struct attr){
        .type = TYPE_VEC2,
        .val.as_vec2 = sub->reachable_target
    };
    CHK_TRUE_RET(Attr_Write(stream, &reachable_target, "reachable_target"));

    struct attr pos = (struct attr){
        .type = TYPE_VEC2,
        .val.as_vec2 = sub->pos
    };
    CHK_TRUE_RET(Attr_Write(stream, &pos, "pos"));

    struct attr orientation = (struct attr){
        .type = TYPE_VEC2,
        .val.as_vec2 = sub->orientation
    };
    CHK_TRUE_RET(Attr_Write(stream, &orientation, "orientation"));

    struct attr nrows = (struct attr){
        .type = TYPE_INT,
        .val.as_int = sub->nrows
    };
    CHK_TRUE_RET(Attr_Write(stream, &nrows, "nrows"));

    struct attr ncols = (struct attr){
        .type = TYPE_INT,
        .val.as_int = sub->ncols
    };
    CHK_TRUE_RET(Attr_Write(stream, &ncols, "ncols"));

    struct attr blocked_low = (struct attr){
        .type = TYPE_INT,
        .val.as_int = (uint32_t)sub->blocked
    };
    CHK_TRUE_RET(Attr_Write(stream, &blocked_low, "blocked_low"));

    struct attr blocked_high = (struct attr){
        .type = TYPE_INT,
        .val.as_int = (uint32_t)(sub->blocked >> 32)
    };
    CHK_TRUE_RET(Attr_Write(stream, &blocked_high, "blocked_high"));

    struct attr nents = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(sub->ents)
    };
    CHK_TRUE_RET(Attr_Write(stream, &nents, "num_entities"));

    uint32_t uid;
    kh_foreach_key(sub->ents, uid, {

        struct attr uid_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = uid
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid_attr, "uid"));
    });

    struct attr ncells = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(&sub->cells)
    };
    CHK_TRUE_RET(Attr_Write(stream, &ncells, "ncells"));

    for(int i = 0; i < vec_size(&sub->cells); i++) {
        struct cell *cell = &vec_AT(&sub->cells, i);

        struct attr cell_state = (struct attr){
            .type = TYPE_INT,
            .val.as_int = cell->state
        };
        CHK_TRUE_RET(Attr_Write(stream, &cell_state, "cell_state"));
        
        struct attr cell_ideal_raw = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = cell->ideal_raw
        };
        CHK_TRUE_RET(Attr_Write(stream, &cell_ideal_raw, "cell_ideal_raw"));

        struct attr cell_ideal_binned = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = cell->ideal_binned
        };
        CHK_TRUE_RET(Attr_Write(stream, &cell_ideal_binned, "cell_ideal_binned"));

        struct attr cell_pos = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = cell->pos
        };
        CHK_TRUE_RET(Attr_Write(stream, &cell_pos, "cell_pos"));
    }

    struct attr nassigned = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(sub->assignment)
    };
    CHK_TRUE_RET(Attr_Write(stream, &nassigned, "nassigned"));

    struct coord coord;
    kh_foreach(sub->assignment, uid, coord, {

        struct attr uid_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = uid
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid_attr, "uid"));

        struct attr coord_r = (struct attr){
            .type = TYPE_INT,
            .val.as_int = coord.r
        };
        CHK_TRUE_RET(Attr_Write(stream, &coord_r, "coord_r"));

        struct attr coord_c = (struct attr){
            .type = TYPE_INT,
            .val.as_int = coord.c
        };
        CHK_TRUE_RET(Attr_Write(stream, &coord_c, "coord_c"));
    });

    struct attr nreverse = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(sub->reverse)
    };
    CHK_TRUE_RET(Attr_Write(stream, &nreverse, "nreverse"));

    int idx;
    kh_foreach(sub->reverse, idx, uid, {

        struct attr idx_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = idx
        };
        CHK_TRUE_RET(Attr_Write(stream, &idx_attr, "idx"));

        struct attr uid_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = uid
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid_attr, "uid"));
    });

    /* results and futures are re-created at loading time */
    return true;
}

static bool subformation_load_state(struct formation *parent, struct subformation *sub, 
                                    struct SDL_RWops *stream)
{
    sub->results = kh_init(result);
    sub->assignment = kh_init(assignment);
    sub->reverse = kh_init(reverse);
    sub->ents = kh_init(entity);
    vec_cell_init(&sub->cells);
    vec_work_init(&sub->futures);
    sub->cell_rasters = NULL;
    sub->cell_costs = NULL;
    vec_tile_init(&sub->blocked_tiles);

    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    int parent_idx = attr.val.as_int;
    sub->parent = (parent_idx < 0) ? NULL : &vec_AT(&parent->subformations, parent_idx);

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    size_t nchildren = attr.val.as_int;
    sub->nchildren = nchildren;

    for(int i = 0; i < nchildren; i++) {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        size_t child_idx = attr.val.as_int;
        sub->children[i] = &vec_AT(&parent->subformations, child_idx);
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_FLOAT);
    sub->unit_radius = attr.val.as_float;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    sub->layer = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    sub->faction_id = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_VEC2);
    sub->reachable_target = attr.val.as_vec2;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_VEC2);
    sub->pos = attr.val.as_vec2;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_VEC2);
    sub->orientation = attr.val.as_vec2;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    sub->nrows = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    sub->ncols = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    uint32_t blocked_low = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    uint32_t blocked_high = attr.val.as_int;
    sub->blocked = ((uint64_t)blocked_high << 32) | blocked_low;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    size_t nents = attr.val.as_int;

    for(int i = 0; i < nents; i++) {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uint32_t uid = attr.val.as_int;

        int ret;
        khiter_t k = kh_put(entity, sub->ents, uid, &ret);
        CHK_TRUE_RET(ret != -1);
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    size_t ncells = attr.val.as_int;

    vec_cell_resize(&sub->cells, ncells);
    sub->cells.size = ncells;
    if(ncells > 0)
        memset(sub->cells.array, 0, ncells * sizeof(struct cell));

    for(int i = 0; i < ncells; i++) {
        struct cell *cell = &vec_AT(&sub->cells, i);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        cell->state = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        cell->ideal_raw = attr.val.as_vec2;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        cell->ideal_binned = attr.val.as_vec2;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        cell->pos = attr.val.as_vec2;
    }
    Sched_TryYield();

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    size_t nassigned = attr.val.as_int;

    for(int i = 0; i < nassigned; i++) {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uint32_t uid = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        int r = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        int c = attr.val.as_int;

        int ret;
        khiter_t k = kh_put(assignment, sub->assignment, uid, &ret);
        CHK_TRUE_RET(ret != -1);
        kh_val(sub->assignment, k) = (struct coord){r, c};
    }
    Sched_TryYield();

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    size_t nreverse = attr.val.as_int;

    for(int i = 0; i < nreverse; i++) {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        size_t idx = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uint32_t uid = attr.val.as_int;

        int ret;
        khiter_t k = kh_put(reverse, sub->reverse, idx, &ret);
        CHK_TRUE_RET(ret != -1);
        kh_val(sub->reverse, k) = uid;
    }
    return true;
}

static khash_t(pos) *copy_entity_positions(const struct subformation *sub)
{
    khash_t(pos) *ret = kh_init(pos);
    if(!ret)
        return NULL;

    uint32_t uid;
    kh_foreach_key(sub->ents, uid, {
        int status;
        khiter_t k = kh_put(pos, ret, uid, &status);
        assert(status!= -1);
        kh_val(ret, k) = G_Pos_Get(uid);
    });
    return ret;
}

static void cell_assignment_work_init(struct cell_assignment_work *work, 
                                      const struct subformation *sub,
                                      formation_id_t fid, int idx)
{
    work->destroyed = false;
    work->ents = kh_copy(entity, sub->ents);
    work->positions = copy_entity_positions(sub);
    work->assignment = kh_init(assignment);
    work->reverse = kh_init(reverse);
    vec_cell_init(&work->cells);
    vec_cell_copy(&work->cells, &(((struct subformation*)sub)->cells));
    work->ncols = sub->ncols;
    work->nrows = sub->nrows;
    work->fid = fid;
    work->subformation_idx = idx;
}

static void cell_assignment_work_destroy(struct cell_assignment_work *work)
{
    if(work->destroyed)
        return;
    kh_destroy(entity, work->ents);
    kh_destroy(pos, work->positions);
    kh_destroy(assignment, work->assignment);
    kh_destroy(reverse, work->reverse);
    vec_cell_destroy(&work->cells);
    work->destroyed = true;
}

static void collect_cell_assignment_result(const struct cell_assignment_work *work, 
                                           struct formation *formation, struct subformation *out)
{
    assert(kh_size(work->ents) == kh_size(work->reverse));
    assert(kh_size(work->ents) == kh_size(work->assignment));
    assert(kh_size(out->ents) <= kh_size(work->ents));

    /* Account for any entities that have been removed from the 
     * subformation since the cell assignement work has been kicked off
     */
    if(kh_size(out->ents) < kh_size(work->ents)) {

        vec_entity_t removed;
        vec_entity_init(&removed);

        uint32_t uid;
        kh_foreach_key(work->ents, uid, {
            if(kh_get(entity, out->ents, uid) == kh_end(out->ents)) {
                vec_entity_push(&removed, uid);
            }
        });
        assert(kh_size(out->ents) + vec_size(&removed) == kh_size(work->ents));

        for(int i = 0; i < vec_size(&removed); i++) {
            uint32_t uid = vec_AT(&removed, i);

            /* First get the cell index from the assignment */
            khiter_t l = kh_get(assignment, work->assignment, uid);
            assert(l != kh_end(work->assignment));
            struct coord coord = kh_val(work->assignment, l);
            int idx = CELL_IDX(coord.r, coord.c, work->ncols);

            /* Clear assignment */
            khiter_t k = kh_get(assignment, work->assignment, uid);
            assert(k != kh_end(work->assignment));
            kh_del(assignment, work->assignment, k);

            /* Remove reverse assignment */
            khiter_t m = kh_get(reverse, work->reverse, idx);
            assert(m != kh_end(work->reverse));
            kh_del(reverse, work->reverse, m);

            struct cell *cell = &vec_AT(&((struct cell_assignment_work*)work)->cells, idx);
            release_cell(formation, out, cell);
        }
        vec_entity_destroy(&removed);
    }

    kh_destroy(reverse, out->reverse);
    out->reverse = kh_copy(reverse, work->reverse);

    kh_destroy(assignment, out->assignment);
    out->assignment = kh_copy(assignment, work->assignment);

    vec_cell_reset(&out->cells);
    vec_cell_copy(&out->cells, &(((struct cell_assignment_work*)work)->cells));
    out->state = SUBFORMATION_READY;
}

static struct result cell_assignment_task(void *arg)
{
    PERF_ENTER();

    struct cell_assignment_work *work = arg;
    compute_cell_assignment(work);
    work->done_pc = SDL_GetPerformanceCounter();

    PERF_RETURN(NULL_RESULT);
}

static void complete_cell_assignment_work(struct cell_assignment_work *work, bool yield)
{
    if(work->tid == NULL_TID)
        return;
    if(yield) {
        Sched_AwaitAll(&work->tid, &work->future, 1);
        return;
    }

    while(!Sched_FutureIsReady(&work->future)) {
        Sched_RunSync(work->tid);
        if(yield) {
            Sched_TryYield();
        }
    }
}

static void dispatch_cell_assignment_task(struct cell_assignment_work *work)
{
    ASSERT_IN_MAIN_THREAD();

    work->dispatch_tick = G_SimTick();
    work->done_pc = 0;
    LF_STORE(&work->future.status, FUTURE_INCOMPLETE, LF_SC);
    work->tid = Sched_Create(16, cell_assignment_task, work, "cell_assignment_task",
        &work->future, 0);
    if(work->tid == NULL_TID) {
        cell_assignment_task(work);
        LF_STORE(&work->future.status, FUTURE_COMPLETE, LF_SC);
    }
}

static void dispatch_cell_assignment_work(struct formation *parent)
{
    ASSERT_IN_MAIN_THREAD();
    for(int i = 0; i < vec_size(&parent->work); i++) {
        struct cell_assignment_work *work = &vec_AT(&parent->work, i);
        dispatch_cell_assignment_task(work);
    }
}

static int compare_keys(const void *a, const void *b)
{
    khint32_t ka = *(const khint32_t*)a;
    khint32_t kb = *(const khint32_t*)b;
    return (ka > kb) - (ka < kb);
}

/* A copy of 'from' laid out as a load lays it out: its keys put in a new table
 * in ascending order, so that its walks go the same way in both sessions
 */
#define SORTED_COPY_IMPL(name)                                                      \
    static khash_t(name) *name##_sorted_copy(khash_t(name) *from)                   \
    {                                                                               \
        size_t n = kh_size(from), i = 0;                                            \
        khint32_t *keys = PF_MALLOC((n ? n : 1) * sizeof(khint32_t));               \
        if(!keys)                                                                   \
            return NULL;                                                            \
        for(khiter_t k = kh_begin(from); k != kh_end(from); k++) {                  \
            if(kh_exist(from, k))                                                   \
                keys[i++] = kh_key(from, k);                                        \
        }                                                                           \
        qsort(keys, n, sizeof(khint32_t), compare_keys);                            \
        khash_t(name) *ret = kh_init(name);                                         \
        for(i = 0; ret && i < n; i++) {                                             \
            int status;                                                             \
            khiter_t k = kh_put(name, ret, keys[i], &status);                       \
            if(status == -1) {                                                      \
                kh_destroy(name, ret);                                              \
                ret = NULL;                                                         \
                break;                                                              \
            }                                                                       \
            if(from->vals)                                                          \
                kh_val(ret, k) = kh_val(from, kh_get(name, from, keys[i]));         \
        }                                                                           \
        PF_FREE(keys);                                                              \
        return ret;                                                                 \
    }

SORTED_COPY_IMPL(entity)
SORTED_COPY_IMPL(assignment)
SORTED_COPY_IMPL(reverse)
SORTED_COPY_IMPL(result)
SORTED_COPY_IMPL(formation)
SORTED_COPY_IMPL(mapping)
SORTED_COPY_IMPL(type)

#define RESORT(name, table)                                                         \
    do{                                                                             \
        khash_t(name) *sorted = name##_sorted_copy(table);                          \
        if(sorted) {                                                                \
            kh_destroy(name, table);                                                \
            (table) = sorted;                                                       \
        }                                                                           \
    }while(0)

static void sort_tables(void)
{
    RESORT(mapping, s_ent_formation_map);
    RESORT(type, s_preferred);

    struct formation *formation;
    kh_foreach_ptr(s_formations, formation, {
        RESORT(entity, formation->ents);
        RESORT(assignment, formation->sub_assignment);
        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *sub = &vec_AT(&formation->subformations, i);
            RESORT(entity, sub->ents);
            RESORT(assignment, sub->assignment);
            RESORT(reverse, sub->reverse);
            RESORT(result, sub->results);
        }
    });
    RESORT(formation, s_formations);
}

static void publish_cell_field(struct subformation *sub, struct cell_field_work *work)
{
    int ret;
    khiter_t k = kh_put(result, sub->results, work->uid, &ret);
    assert(ret != -1);
    kh_val(sub->results, k) = work->result;
    work->consumed = true;
}

/* Joins the field's work and takes up its result as the 60 Hz tick would once
 * it came due; a recompute waiting on it is run and taken up too
 */
static void finish_cell_field(struct formation *formation, struct subformation *sub,
                              struct cell_field_work *work)
{
    for(int pass = 0; pass < 2; pass++) {

        if(work->tid == NULL_TID && !Sched_FutureIsReady(&work->future))
            return;
        join_work("fcell", work->tid, &work->future, work->dispatch_tick, &work->done_pc);
        work->tid = NULL_TID;

        if(!work->recompute_pending || pass > 0)
            break;
        khiter_t k = kh_get(assignment, sub->assignment, work->uid);
        if(k == kh_end(sub->assignment)) {
            work->recompute_pending = false;
            break;
        }
        struct coord coord = kh_val(sub->assignment, k);
        struct cell *cell = &vec_AT(&sub->cells, CELL_IDX(coord.r, coord.c, sub->ncols));
        dispatch_cell_task(formation, formation->center, work->uid, sub, work, cell,
            cell_field_task, NULL);
    }
    if(!work->consumed && Sched_FutureIsReady(&work->future))
        publish_cell_field(sub, work);
}

static void finish_formation_work(struct formation *formation)
{
    for(int i = 0; i < vec_size(&formation->work); i++) {
        struct cell_assignment_work *work = &vec_AT(&formation->work, i);
        if(work->destroyed)
            continue;
        struct subformation *sub = &vec_AT(&formation->subformations, i);
        join_work("fasg", work->tid, &work->future, work->dispatch_tick, &work->done_pc);
        collect_cell_assignment_result(work, formation, sub);
        cell_assignment_work_destroy(work);

        compute_all_blocked(formation);
        dispatch_cell_field_work(formation, formation->center, sub);
    }
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *sub = &vec_AT(&formation->subformations, i);
        for(int j = 0; j < vec_size(&sub->futures); j++) {
            finish_cell_field(formation, sub, &vec_AT(&sub->futures, j));
        }
    }
}

/* Writes 'size' bytes as hexadecimal strings, a line at a time: with its key,
 * a line must fit in the MAX_LINE_LEN the attributes are read back with
 */
#define BLOB_LINE_BYTES (100)

static bool save_blob(struct SDL_RWops *stream, const void *data, size_t size, const char *name)
{
    static const char digits[] = "0123456789abcdef";
    const uint8_t *bytes = data;
    for(size_t off = 0; off < size; off += BLOB_LINE_BYTES) {
        struct attr attr = (struct attr){ .type = TYPE_STRING };
        size_t n = MIN(size - off, BLOB_LINE_BYTES);
        for(size_t i = 0; i < n; i++) {
            attr.val.as_string[2 * i + 0] = digits[bytes[off + i] >> 4];
            attr.val.as_string[2 * i + 1] = digits[bytes[off + i] & 0xf];
        }
        attr.val.as_string[2 * n] = '\0';
        CHK_TRUE_RET(Attr_Write(stream, &attr, name));
    }
    return true;
}

static int hex_digit(char c)
{
    if(c >= '0' && c <= '9')
        return c - '0';
    if(c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

static bool load_blob(struct SDL_RWops *stream, void *out, size_t size)
{
    uint8_t *bytes = out;
    for(size_t off = 0; off < size; off += BLOB_LINE_BYTES) {
        struct attr attr;
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        size_t n = MIN(size - off, BLOB_LINE_BYTES);
        CHK_TRUE_RET(strlen(attr.val.as_string) == 2 * n);
        for(size_t i = 0; i < n; i++) {
            int hi = hex_digit(attr.val.as_string[2 * i + 0]);
            int lo = hex_digit(attr.val.as_string[2 * i + 1]);
            CHK_TRUE_RET(hi >= 0 && lo >= 0);
            bytes[off + i] = (uint8_t)((hi << 4) | lo);
        }
    }
    return true;
}

static bool save_int(struct SDL_RWops *stream, int val, const char *name)
{
    struct attr attr = (struct attr){ .type = TYPE_INT, .val.as_int = val };
    return Attr_Write(stream, &attr, name);
}

static bool save_bool(struct SDL_RWops *stream, bool val, const char *name)
{
    struct attr attr = (struct attr){ .type = TYPE_BOOL, .val.as_bool = val };
    return Attr_Write(stream, &attr, name);
}

static bool load_int(struct SDL_RWops *stream, int *out)
{
    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    *out = attr.val.as_int;
    return true;
}

static bool load_bool(struct SDL_RWops *stream, bool *out)
{
    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_BOOL);
    *out = attr.val.as_bool;
    return true;
}

/* The slot of 'raster' in the subformation's block of rasters, or -1 */
static int raster_slot(const struct formation *formation, const struct subformation *sub,
                       const uint8_t *raster)
{
    size_t arrival_res = formation->field_res + 1;
    size_t raster_size = arrival_res * arrival_res / 2;
    size_t nslots = 2 * vec_size(&sub->futures);
    if(!raster || !sub->cell_rasters || raster < sub->cell_rasters
    || raster >= sub->cell_rasters + nslots * raster_size)
        return -1;
    return (int)((raster - sub->cell_rasters) / raster_size);
}

/* What the cell fields of a subformation stand at: which unit each slot of
 * work is for, where it is in its refreshes, and the field each published
 */
static bool save_cell_fields(struct formation *formation, struct subformation *sub,
                             struct SDL_RWops *stream)
{
    size_t arrival_res = formation->field_res + 1;
    size_t raster_size = arrival_res * arrival_res / 2;

    CHK_TRUE_RET(save_int(stream, vec_size(&sub->futures), "num_fields"));
    CHK_TRUE_RET(save_bool(stream, sub->cell_rasters != NULL, "fields_allocated"));
    for(int i = 0; i < vec_size(&sub->futures); i++) {
        struct cell_field_work *work = &vec_AT(&sub->futures, i);
        CHK_TRUE_RET(save_int(stream, work->uid, "field_uid"));
        CHK_TRUE_RET(save_bool(stream, work->consumed, "field_consumed"));
        CHK_TRUE_RET(save_bool(stream, work->recompute_pending, "field_recompute_pending"));
        CHK_TRUE_RET(save_bool(stream, work->stale, "field_stale"));
        CHK_TRUE_RET(save_int(stream, work->last_update_ticks, "field_last_update_ticks"));
        CHK_TRUE_RET(save_int(stream, (int)work->due_tick, "field_due_tick"));
        CHK_TRUE_RET(save_bool(stream, Sched_FutureIsReady(&work->future), "field_ready"));
        CHK_TRUE_RET(save_int(stream, raster_slot(formation, sub, work->result), "field_result"));

        khiter_t k = kh_get(result, sub->results, work->uid);
        const uint8_t *published = (k != kh_end(sub->results)) ? kh_val(sub->results, k) : NULL;
        int slot = raster_slot(formation, sub, published);
        /* Only a field of this slot of work is its own */
        if(slot != i && slot != vec_size(&sub->futures) + i)
            slot = -1;
        CHK_TRUE_RET(save_int(stream, slot, "field_published"));
        if(slot >= 0) {
            CHK_TRUE_RET(save_blob(stream, published, raster_size, "field_raster"));
        }
    }
    return true;
}

static bool load_cell_fields(struct formation *formation, struct subformation *sub,
                             struct SDL_RWops *stream)
{
    size_t arrival_res = formation->field_res + 1;
    size_t raster_size = arrival_res * arrival_res / 2;
    int nfields;
    bool allocated;

    CHK_TRUE_RET(load_int(stream, &nfields));
    CHK_TRUE_RET(nfields >= 0);
    CHK_TRUE_RET(load_bool(stream, &allocated));

    vec_work_resize(&sub->futures, nfields);
    sub->futures.size = nfields;
    if(nfields > 0)
        memset(sub->futures.array, 0, nfields * sizeof(struct cell_field_work));
    PF_FREE(sub->cell_rasters);
    sub->cell_rasters = NULL;
    if(allocated && nfields > 0) {
        CHK_TRUE_RET(sub->cell_rasters = PF_CALLOC(2 * nfields, raster_size));
    }
    kh_clear(result, sub->results);

    for(int i = 0; i < nfields; i++) {
        struct cell_field_work *work = &vec_AT(&sub->futures, i);
        int tmp;
        bool ready;
        work->tid = NULL_TID;
        if(sub->cell_rasters) {
            work->rasters[0] = sub->cell_rasters + i * raster_size;
            work->rasters[1] = sub->cell_rasters + (nfields + i) * raster_size;
        }
        CHK_TRUE_RET(load_int(stream, &tmp));   work->uid = tmp;
        CHK_TRUE_RET(load_bool(stream, &work->consumed));
        CHK_TRUE_RET(load_bool(stream, &work->recompute_pending));
        CHK_TRUE_RET(load_bool(stream, &work->stale));
        CHK_TRUE_RET(load_int(stream, &tmp));   work->last_update_ticks = tmp;
        CHK_TRUE_RET(load_int(stream, &tmp));   work->due_tick = (uint32_t)tmp;
        CHK_TRUE_RET(load_bool(stream, &ready));
        LF_STORE(&work->future.status, ready ? FUTURE_COMPLETE : FUTURE_INCOMPLETE, LF_SC);
        CHK_TRUE_RET(load_int(stream, &tmp));
        CHK_TRUE_RET(tmp < 2 * nfields);
        work->result = (tmp >= 0 && sub->cell_rasters) ? sub->cell_rasters + tmp * raster_size : NULL;

        CHK_TRUE_RET(load_int(stream, &tmp));
        CHK_TRUE_RET(tmp < 2 * nfields);
        if(tmp >= 0) {
            CHK_TRUE_RET(sub->cell_rasters);
            uint8_t *published = sub->cell_rasters + tmp * raster_size;
            CHK_TRUE_RET(load_blob(stream, published, raster_size));
            int ret;
            khiter_t k = kh_put(result, sub->results, work->uid, &ret);
            CHK_TRUE_RET(ret != -1);
            kh_val(sub->results, k) = published;
        }
        work->overlay = (struct nav_cell_overlay){sub->blocked_tiles.array,
            vec_size(&sub->blocked_tiles)};
    }
    return true;
}

/* The state of a formation that a load does not work out again from the rest */
static bool save_formation_extra(struct formation *formation, struct SDL_RWops *stream)
{
    CHK_TRUE_RET(save_int(stream, formation->created_tick, "created_tick"));
    CHK_TRUE_RET(save_bool(stream, formation->laid_out_on_arrival, "laid_out_on_arrival"));

    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *sub = &vec_AT(&formation->subformations, i);
        CHK_TRUE_RET(save_int(stream, sub->state, "sub_state"));
        CHK_TRUE_RET(save_int(stream, vec_size(&sub->blocked_tiles), "num_blocked_tiles"));
        CHK_TRUE_RET(save_blob(stream, sub->blocked_tiles.array,
            vec_size(&sub->blocked_tiles) * sizeof(struct tile_desc), "blocked_tiles"));
        for(int j = 0; j < vec_size(&sub->cells); j++) {
            CHK_TRUE_RET(save_int(stream, vec_AT(&sub->cells, j).member, "cell_member"));
        }
        CHK_TRUE_RET(save_cell_fields(formation, sub, stream));
        Sched_TryYield();
    }
    return true;
}

static bool load_formation_extra(struct formation *formation, struct SDL_RWops *stream)
{
    int tmp;
    CHK_TRUE_RET(load_int(stream, &tmp));
    formation->created_tick = tmp;
    CHK_TRUE_RET(load_bool(stream, &formation->laid_out_on_arrival));

    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *sub = &vec_AT(&formation->subformations, i);
        CHK_TRUE_RET(load_int(stream, &tmp));
        sub->state = tmp;

        int ntiles;
        CHK_TRUE_RET(load_int(stream, &ntiles));
        CHK_TRUE_RET(ntiles >= 0);
        vec_tile_resize(&sub->blocked_tiles, ntiles);
        sub->blocked_tiles.size = ntiles;
        CHK_TRUE_RET(load_blob(stream, sub->blocked_tiles.array, ntiles * sizeof(struct tile_desc)));

        for(int j = 0; j < vec_size(&sub->cells); j++) {
            CHK_TRUE_RET(load_int(stream, &tmp));
            vec_AT(&sub->cells, j).member = tmp;
        }
        CHK_TRUE_RET(load_cell_fields(formation, sub, stream));
        Sched_TryYield();
    }

    /* No assignment work is under way after a save */
    size_t nsub = vec_size(&formation->subformations);
    vec_assignment_work_init(&formation->work);
    vec_assignment_work_resize(&formation->work, nsub);
    formation->work.size = nsub;
    for(int i = 0; i < nsub; i++) {
        vec_AT(&formation->work, i) = (struct cell_assignment_work){
            .destroyed = true,
            .tid = NULL_TID
        };
    }
    return true;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool Move_Formation_Init(const struct map *map)
{
    ASSERT_IN_MAIN_THREAD();

    if(NULL == (s_ent_formation_map = kh_init(mapping)))
        return false;
    if(NULL == (s_formations = kh_init(formation)))
        goto fail_formations;
    if(NULL == (s_preferred = kh_init(type)))
        goto fail_preferred;

    if(!queue_event_init(&s_events, 512))
        goto fail_events;

    if(!queue_cell_recompute_init(&s_requests, 512))
        goto fail_requests;

    s_map = map;
    s_next_id = 0;
    s_field_due_tick = 0;
    s_field_due_count = 0;

    E_Global_Register(EVENT_RENDER_3D_POST, on_render_3d, NULL, 
        G_RUNNING | G_PAUSED_FULL | G_PAUSED_UI_RUNNING);
    E_Global_Register(EVENT_60HZ_TICK, on_60hz_tick, NULL, G_RUNNING);
    E_Global_Register(EVENT_MOVABLE_ENTITY_BLOCK, on_entity_block, NULL, G_RUNNING);
    E_Global_Register(EVENT_MOVABLE_ENTITY_UNBLOCK, on_entity_unblock, NULL, G_RUNNING);
    E_Global_Register(EVENT_BUILDING_FOUNDED, on_building_found, NULL, G_RUNNING);
    E_Global_Register(EVENT_BUILDING_REMOVED, on_building_remove, NULL, G_RUNNING);
    E_Global_Register(EVENT_1HZ_TICK, on_1hz_tick, NULL, G_RUNNING);
    return true;

fail_requests:
    queue_event_destroy(&s_events);
fail_events:
    kh_destroy(type, s_preferred);
fail_preferred:
    kh_destroy(formation, s_formations);
fail_formations:
    kh_destroy(mapping, s_ent_formation_map);
    return false;
}

void Move_Formation_Shutdown(void)
{
    ASSERT_IN_MAIN_THREAD();
    s_map = NULL;

    struct formation *formation;
    kh_foreach_ptr(s_formations, formation, {
        destroy_formation(formation);
    });
    for(int i = 0; i < MAX_KEPT_SCRATCH; i++) {
        void *kept = (void*)(uintptr_t)s_scratch[i];
        PF_FREE(kept);
        s_scratch[i] = 0;
    }

    E_Global_Unregister(EVENT_1HZ_TICK, on_1hz_tick);
    E_Global_Unregister(EVENT_BUILDING_FOUNDED, on_building_found);
    E_Global_Unregister(EVENT_BUILDING_REMOVED, on_building_remove);
    E_Global_Unregister(EVENT_MOVABLE_ENTITY_UNBLOCK, on_entity_unblock);
    E_Global_Unregister(EVENT_MOVABLE_ENTITY_BLOCK, on_entity_block);
    E_Global_Unregister(EVENT_60HZ_TICK, on_60hz_tick);
    E_Global_Unregister(EVENT_RENDER_3D_POST, on_render_3d);

    queue_cell_recompute_destroy(&s_requests);
    queue_event_destroy(&s_events);
    kh_destroy(type, s_preferred);
    kh_destroy(formation, s_formations);
    kh_destroy(mapping, s_ent_formation_map);
}

static float group_radius(const vec_entity_t *ents, vec2_t com)
{
    float ret = 0.0f;
    for(int i = 0; i < vec_size(ents); i++) {
        uint32_t uid = vec_AT(ents, i);
        vec2_t pos = G_Pos_GetXZ(uid);
        vec2_t delta;
        PFM_Vec2_Sub(&pos, &com, &delta);
        ret = MAX(ret, PFM_Vec2_Len(&delta) + G_GetSelectionRadius(uid));
    }
    return ret;
}

/* Rotate unit vector 'from' toward unit vector 'to' along the shortest arc */
static vec2_t rotate_toward(vec2_t from, vec2_t to, float fraction)
{
    float cross = from.x * to.z - from.z * to.x;
    float dot = from.x * to.x + from.z * to.z;
    float angle = atan2(cross, dot) * fraction;
    return (vec2_t){
        from.x * cos(angle) - from.z * sin(angle),
        from.x * sin(angle) + from.z * cos(angle)
    };
}

/* A target inside the group's own footprint is a short shuffle, not a reason
 * to spin the block; the facing only fully commits to the target direction
 * once it lies beyond the group's radius.
 */
vec2_t Move_Formation_AutoOrientation(vec2_t target, const vec_entity_t *ents)
{
    ASSERT_IN_MAIN_THREAD();

    vec2_t com = formation_center_of_mass(ents);
    vec2_t facing = formation_average_orientation(ents);

    vec2_t delta;
    PFM_Vec2_Sub(&target, &com, &delta);
    float dist = PFM_Vec2_Len(&delta);
    if(dist < EPSILON)
        return facing;

    vec2_t dir;
    PFM_Vec2_Normal(&delta, &dir);
    float radius = group_radius(ents, com);
    if(radius < EPSILON)
        return dir;

    return rotate_toward(facing, dir, MIN(dist / radius, 1.0f));
}

static bool formation_log_enabled(void)
{
    struct sval setting;
    return (Settings_Get("pf.debug.log_perf_csv", &setting) == SS_OKAY) && setting.as_bool;
}

/* The placed cells are reserved on the map in the shape of the stamps their
 * members will make, so a later order fits around this one's ground instead
 * of laying cells on top of it.
 */
static void reserve_cell(struct formation *formation, struct subformation *sub,
                         struct cell *cell, int delta)
{
    float radius = (formation->type == FORMATION_BOX) ? box_cell_radius(&formation->subformations)
                                                      : sub->unit_radius;
    if(delta > 0) {
        M_NavReserveIncref(cell->pos, radius, sub->layer, s_map);
    }else{
        M_NavReserveDecref(cell->pos, radius, sub->layer, s_map);
    }
    if(formation_log_enabled()) {
        fprintf(stdout, "[cell-reserve] %c,%d,%.1f,%.1f,%.2f\n", (delta > 0) ? '+' : '-',
            (int)sub->layer, cell->pos.x, cell->pos.z, radius);
    }
}

static void reserve_cells(struct formation *formation, int delta)
{
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *sub = &vec_AT(&formation->subformations, i);
        for(int j = 0; j < vec_size(&sub->cells); j++) {
            struct cell *cell = &vec_AT(&sub->cells, j);
            if(cell->state == CELL_NOT_PLACED || cell->state == CELL_NOT_USED)
                continue;
            reserve_cell(formation, sub, cell, delta);
        }
    }
}

/* A cell that loses its member for good gives its ground back at once and
 * reads as unused from then on, which every later pass already skips.
 */
static void release_cell(struct formation *formation, struct subformation *sub, struct cell *cell)
{
    if(cell->state == CELL_NOT_PLACED || cell->state == CELL_NOT_USED)
        return;
    if(formation->reserved) {
        reserve_cell(formation, sub, cell, -1);
    }
    cell->state = CELL_NOT_USED;
}

static void push_part(struct formation_part *part, const uint32_t *ents, size_t nents, vec2_t target)
{
    vec_entity_init(&part->ents);
    vec_entity_resize(&part->ents, nents);
    for(size_t i = 0; i < nents; i++) {
        vec_entity_push(&part->ents, ents[i]);
    }
    part->target = target;
}

static size_t block_ncols(enum formation_type type, size_t nunits)
{
    return (type == FORMATION_BOX) ? box_side(nunits) : shape_ncols(shape_ratio(type), nunits);
}

size_t Move_Formation_Split(const vec_entity_t *ents, vec2_t target, vec2_t orientation,
                            enum formation_type type, struct formation_part **out)
{
    ASSERT_IN_MAIN_THREAD();

    size_t nunits = vec_size(ents);
    struct formation_part *parts = PF_MALLOC((nunits + 1) * sizeof(struct formation_part));
    *out = parts;
    if(!parts)
        return 0;
    if(type == FORMATION_NONE || nunits <= MAX_FORMATION_UNITS) {
        push_part(&parts[0], ents->array, nunits, target);
        return 1;
    }

    if(PFM_Vec2_Len(&orientation) < EPSILON) {
        orientation = Move_Formation_AutoOrientation(target, ents);
    }
    PFM_Vec2_Normal(&orientation, &orientation);
    vec2_t right = (vec2_t){-orientation.z, orientation.x};

    uint32_t *sorted = PF_MALLOC(nunits * sizeof(uint32_t));
    uint64_t *types = PF_MALLOC(nunits * sizeof(uint64_t));
    size_t *offsets = PF_MALLOC(nunits * sizeof(size_t));
    size_t *counts = PF_MALLOC(nunits * sizeof(size_t));
    size_t ret = 0;
    if(!sorted || !types || !offsets || !counts)
        goto out;

    for(size_t i = 0; i < nunits; i++) {
        sorted[i] = vec_AT((vec_entity_t*)ents, i);
        types[i] = Entity_TypeID(sorted[i]);
    }
    size_t ntypes = sort_by_type(nunits, sorted, types);
    group_ranges(nunits, types, ntypes, offsets, counts);

    size_t most = (type == FORMATION_RANK) ? WIDE_BLOCK_UNITS : DEEP_BLOCK_UNITS;
    float depth = 0.0f;
    for(size_t i = 0; i < ntypes; i++) {

        size_t nblocks = (counts[i] + most - 1) / most;
        size_t largest = (counts[i] + nblocks - 1) / nblocks;
        size_t ncols = block_ncols(type, largest);
        size_t nrows = shape_nrows(largest, ncols);

        float radius = 0.0f;
        for(size_t j = 0; j < counts[i]; j++) {
            radius = MAX(radius, G_GetSelectionRadius(sorted[offsets[i] + j]));
        }
        vec2_t cell = target_direction_offsets(target, orientation, radius, FIELD_RES_LARGE);
        float pitch = (ncols + BLOCK_GAP_CELLS) * cell.z;

        size_t begin = 0;
        for(size_t b = 0; b < nblocks; b++) {
            size_t end = counts[i] * (b + 1) / nblocks;
            float side = (b - (nblocks - 1) / 2.0f) * pitch;
            vec2_t at = (vec2_t){
                target.x + right.x * side - orientation.x * depth,
                target.z + right.z * side - orientation.z * depth
            };
            push_part(&parts[ret++], sorted + offsets[i] + begin, end - begin,
                M_ClampedMapCoordinate(s_map, at));
            begin = end;
        }
        depth += (nrows + BLOCK_GAP_CELLS) * cell.x;
    }

out:
    PF_FREE(sorted);
    PF_FREE(types);
    PF_FREE(offsets);
    PF_FREE(counts);
    return ret;
}

void Move_Formation_FreeParts(struct formation_part *parts, size_t nparts)
{
    for(size_t i = 0; i < nparts; i++) {
        vec_entity_destroy(&parts[i].ents);
    }
    PF_FREE(parts);
}

void Move_Formation_Create(vec2_t target, vec2_t orientation, 
                           const vec_entity_t *ents, enum formation_type type)
{
    ASSERT_IN_MAIN_THREAD();
    if(type == FORMATION_NONE)
        return;

    formation_id_t fid = s_next_id++;
    /* Add a mapping from entities to the formation */
    for(int i = 0; i < vec_size(ents); i++) {
        uint32_t uid = vec_AT(ents, i);
        if(Move_Formation_GetForEnt(uid) != NULL_FID)
            Move_Formation_RemoveUnit(uid);
        int ret;
        khiter_t k = kh_put(mapping, s_ent_formation_map, uid, &ret);
        assert(ret != -1);
        kh_val(s_ent_formation_map, k) = fid;
    }

    int ret;
    khiter_t k = kh_put(formation, s_formations, fid, &ret);
    assert(ret != -1);
    struct formation *new = &kh_val(s_formations, k);

    int field_res = field_res_for_unit_count(vec_size(ents));
    *new = (struct formation){
        .refcount = vec_size(ents),
        .type = type,
        .target = target,
        .orientation = orientation,
        .center = field_center(target, orientation, field_res),
        .ents = copy_vector(ents),
        .speed = formation_speed(ents),
        .created_tick = G_ClockTicks(),
        .sub_assignment = kh_init(assignment),
        .field_res = field_res,
        .snapshot_gen = Move_NavSnapshotGeneration()
    };
    init_subformations(new);
    bool fields = alloc_formation_fields(new);
    (void)fields;
    assert(fields);

    enum nav_layer layers[NAV_LAYER_MAX];
    size_t nlayers = formation_layers(&new->subformations, layers);
    for(int i = 0; i < nlayers; i++) {
        init_occupied_field(s_map, layers[i], new->center, target, field_res, true,
            formation_enemies(new), occupied_layer(new, layers[i]));
        init_islands_field(s_map, layers[i], new->center, field_res,
            islands_layer(new, layers[i]));
    }

    vec_assignment_work_init(&new->work);
    vec_assignment_work_resize(&new->work, vec_size(&new->subformations));
    new->work.size = vec_size(&new->subformations);

    float box_radius = box_cell_radius(&new->subformations);
    for(int i = 0; i < vec_size(&new->subformations); i++) {
        struct subformation *sub = &vec_AT(&new->subformations, i);
        sub->state = SUBFORMATION_COMPUTING_ASSIGNMENT;
        float cell_radius = (type == FORMATION_BOX) ? box_radius : sub->unit_radius;
        place_subformation(type, cell_radius, sub, new->center, target, new->orientation, 
            field_res, new->occupied, new->islands);
        mark_unused_cells(sub);

        struct cell_assignment_work *work = &vec_AT(&new->work, i);
        cell_assignment_work_init(work, sub, fid, i);
    }
    reserve_cells(new, +1);
    new->reserved = true;
    dispatch_cell_assignment_work(new);
}

/* The movement submit's parallel gather reads formation state from worker
 * threads while the main thread is blocked in that parallel-for. */
static bool s_gather_active;

#define ASSERT_MAIN_OR_GATHER() \
    assert(Engine_OwnsWorld() || s_gather_active)

void Move_Formation_SetGatherActive(bool active)
{
    s_gather_active = active;
}

void Move_Formation_FinishSnapshotReaders(void)
{
    ASSERT_IN_MAIN_THREAD();

    struct formation *formation;
    kh_foreach_ptr(s_formations, formation, {
        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *sub = &vec_AT(&formation->subformations, i);
            for(int j = 0; j < vec_size(&sub->futures); j++) {
                struct cell_field_work *curr = &vec_AT(&sub->futures, j);
                if(curr->tid == NULL_TID || curr->costs || Sched_FutureIsReady(&curr->future))
                    continue;
                /* Its join is counted where its result is taken up */
                Sched_AwaitHelping(curr->tid, &curr->future);
            }
        }
    });
}

static formation_id_t formation_id_for_ent(uint32_t uid)
{
    khiter_t k = kh_get(mapping, s_ent_formation_map, uid);
    if(k == kh_end(s_ent_formation_map))
        return NULL_FID;
    return kh_val(s_ent_formation_map, k);
}

formation_id_t Move_Formation_GetForEnt(uint32_t uid)
{
    ASSERT_MAIN_OR_GATHER();
    return formation_id_for_ent(uid);
}

void Move_Formation_RemoveUnit(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    formation_id_t fid = Move_Formation_GetForEnt(uid);
    if(fid == NULL_FID)
        return;

    khiter_t k = kh_get(formation, s_formations, fid);
    /* A load that failed part way leaves units mapped to formations it did not keep */
    if(k == kh_end(s_formations)) {
        kh_del(mapping, s_ent_formation_map, kh_get(mapping, s_ent_formation_map, uid));
        return;
    }
    struct formation *formation = &kh_val(s_formations, k);
    struct subformation *sub = subformation_for_ent(formation, uid);

    /* Remove from the formation and subformation entity set */
    khiter_t e = kh_get(entity, formation->ents, uid);
    assert(e != kh_end(formation->ents));
    kh_del(entity, formation->ents, e);

    e = kh_get(entity, sub->ents, uid);
    assert(e != kh_end(sub->ents));
    kh_del(entity, sub->ents, e);

    if(sub->state == SUBFORMATION_READY) {
        /* Clear assignment */
        khiter_t l = kh_get(assignment, sub->assignment, uid);
        assert(l != kh_end(sub->assignment));
        struct coord coord = kh_val(sub->assignment, l);
        int idx = CELL_IDX(coord.r, coord.c, sub->ncols);
        kh_del(assignment, sub->assignment, l);

        /* Clear reverse assignment */
        khiter_t m = kh_get(reverse, sub->reverse, idx);
        assert(m != kh_end(sub->reverse));
        kh_del(reverse, sub->reverse, m);

        release_cell(formation, sub, &vec_AT(&sub->cells, idx));
    }

    clear_for_ent(uid);
    if(--formation->refcount == 0) {
        destroy_formation(formation);
        kh_del(formation, s_formations, k);
    }
}

void Move_Formation_RemoveEntity(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    Move_Formation_RemoveUnit(uid);

    khiter_t m = kh_get(type, s_preferred, uid);
    if(m != kh_end(s_preferred)) {
        kh_del(type, s_preferred, m);
    }
}

bool Move_Formation_CanUseArrivalField(uint32_t uid)
{
    ASSERT_MAIN_OR_GATHER();

    const uint8_t *field = cell_get_field(uid);
    if(!field)
        return false;

    struct formation *formation = formation_for_ent(uid);
    vec2_t pos = G_Pos_GetXZ(uid);
    return inside_arrival_field_bounds(formation, pos);
}

bool Move_Formation_InRangeOfCell(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    struct formation *formation = formation_for_ent(uid);
    vec2_t pos = G_Pos_GetXZ(uid);
    return inside_arrival_field_bounds(formation, pos);
}

/* The cell field's direction at a point. The field is laid out on the nav
 * grid, whose axes run opposite to the formation's own, so the point is
 * binned with the centre and the point swapped.
 */
static vec2_t cell_field_dir(const struct formation *formation, const uint8_t *field, vec2_t pos)
{
    int arrival_res = formation->field_res + 1;
    struct coord coord = pos_to_tile(pos, formation->center, formation->field_res);
    /* Account for the difference between the occupied and cell arrival
     * field resolutions. Clamp in case the position lies outside the
     * field footprint.
     */
    coord.r = CLAMP(coord.r + 1, 0, arrival_res - 1);
    coord.c = CLAMP(coord.c + 1, 0, arrival_res - 1);
    return N_FlowDir(cell_get_dir(field, arrival_res, coord.r, coord.c));
}

vec2_t Move_Formation_DesiredArrivalVelocity(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();
    
    struct formation *formation = formation_for_ent(uid);
    assert(formation);

    const uint8_t *field = cell_get_field(uid);
    vec2_t pos = G_Pos_GetXZ(uid);

    /* The field holds one of eight directions per tile; followed raw, a unit
     * zig-zags in 45 degree steps along the tile edges and its facing with
     * it. Averaged over the tile's width around the unit it turns smoothly.
     */
    vec2_t tile = N_TileDims();
    const vec2_t offsets[] = {
        {-0.5f, -0.5f}, {0.5f, -0.5f}, {-0.5f, 0.5f}, {0.5f, 0.5f}
    };
    vec2_t sum = (vec2_t){0.0f, 0.0f};
    for(int i = 0; i < ARR_SIZE(offsets); i++) {
        vec2_t sample = (vec2_t){pos.x + offsets[i].x * tile.x, pos.z + offsets[i].z * tile.z};
        vec2_t dir = cell_field_dir(formation, field, sample);
        PFM_Vec2_Add(&sum, &dir, &sum);
    }
    if(PFM_Vec2_Len(&sum) < EPSILON)
        return cell_field_dir(formation, field, pos);
    PFM_Vec2_Normal(&sum, &sum);
    return sum;
}

vec2_t Move_Formation_ApproximateDesiredArrivalVelocity(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    struct formation *formation = formation_for_ent(uid);
    if(!formation)
        return (vec2_t){0};

    struct cell *cell = cell_for_ent(formation, uid);
    if(!cell)
        return (vec2_t){0};

    vec2_t cell_pos = cell->pos;
    vec2_t ent_pos = G_Pos_GetXZ(uid);
    vec2_t delta;
    PFM_Vec2_Sub(&cell_pos, &ent_pos, &delta);
    PFM_Vec2_Normal(&delta, &delta);
    return delta;
}

/* A parked body must stay inside its own cell: cells sit MOVE_BUFFER_DIST
 * apart edge to edge, so that is the most a centre may be off before it
 * overlaps a neighbouring body. Separation from a parked neighbour balances
 * the arrive force a few units short of the cell, so a tighter bound is
 * never reached.
 */
static float cell_tolerance(float radius)
{
    return MAX(MOVE_BUFFER_DIST, radius * 0.25f);
}

static bool arrived_at_cell(uint32_t uid, struct cell *cell)
{
    if(!cell)
        return true;

    vec2_t ent_pos = G_Pos_GetXZ(uid);
    vec2_t delta;
    PFM_Vec2_Sub(&ent_pos, &cell->pos, &delta);
    return (PFM_Vec2_Len(&delta) <= cell_tolerance(G_GetSelectionRadius(uid)));
}

/* The bounded pass is spent: the member takes the ground it stands on and its
 * cell no longer holds anyone up.
 */
void Move_Formation_ConcedeCell(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    struct formation *formation = formation_for_ent(uid);
    if(!formation)
        return;

    struct cell *cell = cell_for_ent(formation, uid);
    if(!cell)
        return;
    cell->member = MEMBER_CONCEDED;
}

/* A cell is done holding others up once its member stands on it for good or
 * has given it up.
 */
static bool cell_done(struct subformation *sub, int idx)
{
    struct cell *cell = &vec_AT(&sub->cells, idx);
    if(cell->state != CELL_OCCUPIED)
        return true;
    if(cell->member == MEMBER_CONCEDED)
        return true;
    khiter_t k = kh_get(reverse, sub->reverse, idx);
    if(k == kh_end(sub->reverse))
        return true;
    uint32_t uid = kh_val(sub->reverse, k);
    /* A member off fighting holds its cell for its return but nobody up, and
     * one that has stopped for good elsewhere is not coming back to it.
     */
    if(Move_Seeking(uid) || Move_Arrived(uid))
        return true;
    return Move_Still(uid) && arrived_at_cell(uid, cell);
}

static bool subformation_done(struct subformation *sub)
{
    if(sub->state != SUBFORMATION_READY)
        return false;
    for(int i = 0; i < vec_size(&sub->cells); i++) {
        if(!cell_done(sub, i))
            return false;
    }
    return true;
}

/* A parked body walls the wide layers for its own class, so ground is taken
 * in an order that leaves every cell still to be filled reachable across open
 * ground. A box shell closes around the shells it encloses, so those park
 * first. A rank or column parks its rows front to back: the cells in front of
 * a member's, in its column and the two beside it, must be taken before it
 * takes its own, and a child subformation is laid behind its parent, so it
 * waits for the parent as a whole.
 */
static bool may_park(struct formation *formation, struct subformation *sub, uint32_t uid)
{
    if(sub->state != SUBFORMATION_READY)
        return false;
    if(formation->type == FORMATION_BOX) {
        bool enclosed = false;
        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *curr = &vec_AT(&formation->subformations, i);
            if(enclosed && !subformation_done(curr))
                return false;
            if(curr == sub)
                enclosed = true;
        }
        return true;
    }
    for(struct subformation *front = sub->parent; front; front = front->parent) {
        if(!subformation_done(front))
            return false;
    }
    khiter_t k = kh_get(assignment, sub->assignment, uid);
    if(k == kh_end(sub->assignment))
        return false;
    struct coord coord = kh_val(sub->assignment, k);
    for(int r = coord.r + 1; r < sub->nrows; r++) {
    for(int c = MAX(coord.c - 1, 0); c <= MIN(coord.c + 1, (int)sub->ncols - 1); c++) {
        if(!cell_done(sub, CELL_IDX(r, c, sub->ncols)))
            return false;
    }}
    return true;
}

static bool assignment_ready(struct formation *formation, struct subformation *sub)
{
    /* We consider the assignment ready when all units in front of the
     * subformation have an assignment and thus can start moving.
     */
    for(int i = 0; i < vec_size(&formation->subformations); i++) {
        struct subformation *curr = &vec_AT(&formation->subformations, i);
        if(curr == sub)
            return (curr->state == SUBFORMATION_READY);
        if(curr->state != SUBFORMATION_READY)
            return false;
    }
    assert(0);
    return false;
}

bool Move_Formation_AssignmentReady(uint32_t uid)
{
    ASSERT_MAIN_OR_GATHER();

    struct formation *formation = formation_for_ent(uid);
    assert(formation);
    return assignment_ready(formation, subformation_for_ent(formation, uid));
}

bool Move_Formation_AssignedToCell(uint32_t uid)
{
    ASSERT_MAIN_OR_GATHER();

    struct formation *formation = formation_for_ent(uid);
    assert(formation);
    struct cell *cell = cell_for_ent(formation, uid);
    if(!cell)
        return false;
    return (cell->state == CELL_OCCUPIED);
}

vec2_t Move_Formation_CellPosition(uint32_t uid)
{
    ASSERT_MAIN_OR_GATHER();

    struct formation *formation = formation_for_ent(uid);
    if(!formation)
        return (vec2_t){0};
    struct cell *cell = cell_for_ent(formation, uid);
    if(!cell)
        return (vec2_t){0};
    return cell->pos;
}

void Move_Formation_Arrange(enum formation_type type, vec_entity_t *ents)
{
    ASSERT_IN_MAIN_THREAD();

    vec_entity_t filtered;
    filter_selection_movable(ents, &filtered);

    for(int i = 0; i < vec_size(&filtered); i++) {
        uint32_t curr = vec_AT(&filtered, i);
        Move_Formation_SetPreferred(curr, type);
    }

    if(type == FORMATION_NONE) {
        vec_entity_destroy(&filtered);
        return;
    }

    vec2_t target = target_position(&filtered);
    vec2_t orientation = Move_Formation_AutoOrientation(target, &filtered);
    Move_ArrangeInFormation(&filtered, target, orientation, type);
    vec_entity_destroy(&filtered);
}

void Move_Formation_SetPreferred(uint32_t uid, enum formation_type type)
{
    ASSERT_IN_MAIN_THREAD();

    khiter_t k = kh_get(type, s_preferred, uid);
    if(k == kh_end(s_preferred)) {
        int ret;
        k = kh_put(type, s_preferred, uid, &ret);
        assert(ret != -1);
    }
    kh_val(s_preferred, k) = type;

    if(type == FORMATION_NONE) {
        Move_Formation_RemoveUnit(uid);
    }
}

enum formation_type Move_Formation_GetPreferred(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    khiter_t k = kh_get(type, s_preferred, uid);
    assert(k != kh_end(s_preferred));
    return kh_val(s_preferred, k);
}

enum formation_type Move_Formation_PreferredForSet(const vec_entity_t *ents)
{
    ASSERT_IN_MAIN_THREAD();

    vec_entity_t filtered;
    filter_selection_movable(ents, &filtered);
    if(vec_size(&filtered) > 0 && all_same_preferred(&filtered)) {
        uint32_t first = Move_Formation_GetPreferred(vec_AT(&filtered, 0));
        vec_entity_destroy(&filtered);
        return first;
    }
    vec_entity_destroy(&filtered);
    return FORMATION_NONE;
}

void Move_Formation_UpdateFieldIfNeeded(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();
    PERF_ENTER();

    /* Out of performance considerations, don't re-compute the 
     * field too often. Wait for a number of changes to pile up
     * and do it perfodically, as necessary. This is checked before
     * anything else: every arriving unit calls in every tick, and all
     * but one in FIELD_RECOMPUTE_INTERVAL of those calls stop here.
     */
    struct cell_field_work *work = cell_get_work(uid);
    if(!work)
        PERF_RETURN_VOID();

    uint32_t curr = G_ClockTicks();
    float elapsed = (curr - work->last_update_ticks) / 1000.0f;
    if(elapsed < FIELD_RECOMPUTE_INTERVAL) {
        PERF_RETURN_VOID();
    }

    const uint8_t *field = cell_get_field(uid);
    if(!field)
        PERF_RETURN_VOID();

    formation_id_t fid = Move_Formation_GetForEnt(uid);
    struct formation *formation = formation_for_ent(uid);
    struct subformation *sub = subformation_for_ent(formation, uid);

    const struct map *map = s_map;
    struct map_resolution res;
    M_NavGetResolution(map, &res);
    vec3_t map_pos = M_GetPos(map);

    int arrival_res = formation->field_res + 1;
    vec2_t pos = G_Pos_GetXZ(uid);
    struct coord coord = pos_to_tile(pos, formation->center, formation->field_res);
    /* Account for the difference between the occupied and cell arrival
     * field resolutions. Clamp in case the position lies outside the
     * field footprint.
     */
    coord.r = CLAMP(coord.r + 1, 0, arrival_res - 1);
    coord.c = CLAMP(coord.c + 1, 0, arrival_res - 1);

    enum nav_layer layer = Entity_NavLayer(uid);
    struct cell_field_work_input *input = &work->input;

    /* The field missed an event-driven refresh while this unit was not
     * arriving to its cell; refresh it now that it consumes it again.
     */
    if(work->stale) {
        work->stale = false;
        request_cell_recompute(fid, uid);
        work->last_update_ticks = curr;
        PERF_RETURN_VOID();
    }

    /* The field cannot lead the unit to its cell from where it stands on open
     * ground: its own side has walled it out. It becomes a straggler and its
     * field is rebuilt with the pass mask.
     */
    struct cell *cell = cell_for_ent(formation, uid);
    if(cell->member == MEMBER_PENDING
    && !M_NavPositionBlocked(map, layer, pos)
    && cell_get_dir(field, arrival_res, coord.r, coord.c) == FD_NONE) {
        cell->member = MEMBER_STRAGGLER;
        request_cell_recompute(fid, uid);
        work->last_update_ticks = curr;
        PERF_RETURN_VOID();
    }

    struct tile_desc td;
    bool exists = M_Tile_DescForPoint2D(res, map_pos, pos, &td);
    assert(exists);

    /* The entity may end up on a blocked tile (which is possible if a unit 
     * right next to it has 'stopped' and occupied a set of tiles under it). 
     */
    if(M_NavPositionBlocked(map, layer, pos)) {

        work->input.curr_tile = td;
        request_cell_fixup(fid, uid);
        work->last_update_ticks = curr;
    }
    /* If the current field is leading the entity towards
     * a blocked tile, it must be outdated. Recompute it.
     */
    else if(will_collide(field, arrival_res, layer, coord, pos)) {

        request_cell_recompute(fid, uid);
        work->last_update_ticks = curr;
    }
    PERF_RETURN_VOID();
}

float Move_Formation_Speed(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    struct formation *formation = formation_for_ent(uid);
    assert(formation);
    return formation->speed;
}

enum formation_type Move_Formation_Type(formation_id_t fid)
{
    ASSERT_IN_MAIN_THREAD();

    khiter_t k = kh_get(formation, s_formations, fid);
    assert(k != kh_end(s_formations));
    struct formation *formation = &kh_val(s_formations, k);
    return formation->type;
}

/* The front row aligns to the ordered heading; the rows behind follow the
 * unit in front of them instead.
 */
static vec2_t alignment_force(uint32_t uid, struct subformation *sub, vec2_t orientation)
{
    if(sub->state == SUBFORMATION_COMPUTING_ASSIGNMENT)
        return (vec2_t){0.0f, 0.0f};

    uint32_t leader = subformation_leader(sub);
    assert(leader != NULL_FID);

    int col_offset;
    if(!in_front_row(uid, leader, sub, &col_offset))
        return (vec2_t){0.0f, 0.0f};

    vec2_t ret = orientation;
    if(PFM_Vec2_Len(&ret) > EPSILON) {
        PFM_Vec2_Normal(&ret, &ret);
    }
    return ret;
}

static vec2_t cohesion_force(uint32_t uid, struct subformation *sub, vec2_t orientation)
{
    if(sub->state == SUBFORMATION_COMPUTING_ASSIGNMENT)
        return (vec2_t){0.0f, 0.0f};

    float radius = G_GetSelectionRadius(uid);
    vec2_t pos = G_Pos_GetXZ(uid);
    uint32_t leader = subformation_leader(sub);
    assert(leader != NULL_FID);

    vec2_t anchor, heading;
    subformation_anchor_and_heading(leader, orientation, &anchor, &heading);

    int col_offset;
    if(in_front_row(uid, leader, sub, &col_offset)) {
        float distance = -col_offset * (2 * radius + MOVE_BUFFER_DIST);
        vec2_t target = entity_target_position(anchor, heading, distance);

        vec2_t ret = (vec2_t){0.0f, 0.0f};
        PFM_Vec2_Sub(&target, &pos, &ret);
        if(PFM_Vec2_Len(&ret) > EPSILON) {
            PFM_Vec2_Normal(&ret, &ret);
        }
        return ret;
    }

    return follow_force(uid, sub);
}

static vec2_t drag_force(uint32_t uid, struct subformation *sub, vec2_t orientation)
{
    if(sub->state == SUBFORMATION_COMPUTING_ASSIGNMENT)
        return (vec2_t){0.0f, 0.0f};

    float radius = G_GetSelectionRadius(uid);
    vec2_t pos = G_Pos_GetXZ(uid);
    uint32_t leader = subformation_leader(sub);
    assert(leader != NULL_FID);

    vec2_t anchor, heading;
    subformation_anchor_and_heading(leader, orientation, &anchor, &heading);

    /* A unit behind the front row is judged against the leader's own line */
    int col_offset = 0;
    bool front_row = in_front_row(uid, leader, sub, &col_offset);

    if((uid == leader) && !leader_should_slow_dowm(leader, sub, orientation)) {
        return (vec2_t){0.0f, 0.0f};
    }

    float distance = -col_offset * (2 * radius + MOVE_BUFFER_DIST);
    vec2_t target = entity_target_position(anchor, heading, distance);

    float amount;
    if((uid == leader) || ahead_of_target(uid, target, anchor, heading, &amount)) {
        /* The drag force will act in the direction
         * opposite of the entity's current orientation.
         */
        vec2_t ent_heading = entity_heading(uid);
        PFM_Vec2_Scale(&ent_heading, -1.0f, &ent_heading);
        if(PFM_Vec2_Len(&ent_heading) > EPSILON) {
            PFM_Vec2_Normal(&ent_heading, &ent_heading);
        }
        return ent_heading;
    }

    /* Back-row units will experience drag if the unit directly 
     * in front of them is affected by drag */
    uint32_t front;
    if((front = unit_in_front(uid, sub)) != NULL_UID) {
        vec2_t delta;
        vec2_t front_pos = G_Pos_GetXZ(front);
        PFM_Vec2_Sub(&pos, &front_pos, &delta);
        if(PFM_Vec2_Len(&delta) < (2 * radius + 5.0f)) {
            return Move_Formation_DragForce(front);
        }
    }
    return (vec2_t){0.0f, 0.0f};
}

vec2_t Move_Formation_DragForce(uint32_t uid)
{
    ASSERT_MAIN_OR_GATHER();

    struct formation *formation = formation_for_ent(uid);
    return drag_force(uid, subformation_for_ent(formation, uid), formation->orientation);
}

static bool submit_state(uint32_t uid, struct formation_submit_state *out)
{
    formation_id_t fid = formation_id_for_ent(uid);
    if(fid == NULL_FID) {
        out->fid = NULL_FID;
        return false;
    }

    khiter_t k = kh_get(formation, s_formations, fid);
    assert(k != kh_end(s_formations));
    struct formation *formation = &kh_val(s_formations, k);
    struct subformation *sub = subformation_for_ent(formation, uid);
    struct cell *cell = cell_for_ent(formation, uid);

    out->fid = fid;
    out->assignment_ready = assignment_ready(formation, sub);
    out->assigned_to_cell = (cell && cell->state == CELL_OCCUPIED);
    out->in_range_of_cell = inside_arrival_field_bounds(formation, G_Pos_GetXZ(uid));
    out->arrived_at_cell = arrived_at_cell(uid, cell);
    out->may_park = may_park(formation, sub, uid);
    out->straggler = (cell && cell->member == MEMBER_STRAGGLER);
    out->cohesion_force = cohesion_force(uid, sub, formation->orientation);
    out->alignment_force = alignment_force(uid, sub, formation->orientation);
    out->drag_force = drag_force(uid, sub, formation->orientation);
    out->target_orientation = quat_from_vec(formation->orientation);
    out->speed = formation->speed;
    return true;
}

/* The same reads from the movement submit's parallel gather: the main thread
 * is blocked in that parallel-for, so nothing writes formation state meanwhile. */
bool Move_Formation_SubmitStateGather(uint32_t uid, struct formation_submit_state *out)
{
    return submit_state(uid, out);
}

static void render_part_placement(const vec_entity_t *ents, vec2_t target, vec2_t orientation,
                                  enum formation_type type)
{
    int field_res = field_res_for_unit_count(vec_size(ents));
    struct formation formation = (struct formation){
        .refcount = vec_size(ents),
        .type = type,
        .target = target,
        .orientation = orientation,
        .center = field_center(target, orientation, field_res),
        .ents = copy_vector(ents),
        .speed = formation_speed(ents),
        .created_tick = G_ClockTicks(),
        .sub_assignment = kh_init(assignment),
        .field_res = field_res,
        .snapshot_gen = Move_NavSnapshotGeneration()
    };
    init_subformations(&formation);
    vec_assignment_work_init(&formation.work);
    bool fields = alloc_formation_fields(&formation);
    (void)fields;
    assert(fields);

    enum nav_layer layers[NAV_LAYER_MAX];
    size_t nlayers = formation_layers(&formation.subformations, layers);

    /* The clone only carries the layers placement reads, so it cannot be made
     * until the subformations have settled which those are. */
    struct map *map = M_AL_CopyWithFields(s_map, layers, nlayers,
        placement_window(s_map, formation.center, field_res));
    for(int i = 0; i < vec_size(ents); i++) {
        uint32_t uid = vec_AT(ents, i);
        float radius = G_GetSelectionRadius(uid);
        vec2_t pos = G_Pos_GetXZ(uid);
        int faction_id = G_GetFactionID(uid);
        uint32_t flags = G_FlagsGet(uid);
        if(Move_Still(uid)) {
            M_NavBlockersDecref(pos, radius, faction_id, flags, map);
        }
    }

    /* Reservations steer the real placement only. */
    for(int i = 0; i < nlayers; i++) {
        init_occupied_field(map, layers[i], formation.center, target, field_res, false,
            formation_enemies(&formation), occupied_layer(&formation, layers[i]));
        init_islands_field(map, layers[i], formation.center, field_res,
            islands_layer(&formation, layers[i]));
    }

    float box_radius = box_cell_radius(&formation.subformations);
    for(int i = 0; i < vec_size(&formation.subformations); i++) {
        struct subformation *sub = &vec_AT(&formation.subformations, i);
        float cell_radius = (type == FORMATION_BOX) ? box_radius : sub->unit_radius;
        place_subformation(type, cell_radius, sub, formation.center, target, 
            formation.orientation, field_res, formation.occupied, formation.islands);
        mark_unused_cells(sub);
        render_cells(sub);
    }
    destroy_formation(&formation);
    M_AL_FreeCopyWithFields(map);
}

void Move_Formation_RenderPlacement(const vec_entity_t *ents, vec2_t target, vec2_t orientation)
{
    ASSERT_IN_MAIN_THREAD();

    if(PFM_Vec2_Len(&orientation) < EPSILON) {
        orientation = Move_Formation_AutoOrientation(target, ents);
    }

    enum formation_type type = Move_Formation_PreferredForSet(ents);
    struct formation_part *parts;
    size_t nparts = Move_Formation_Split(ents, target, orientation, type, &parts);
    for(size_t i = 0; i < nparts; i++) {
        render_part_placement(&parts[i].ents, parts[i].target, orientation, type);
    }
    Move_Formation_FreeParts(parts, nparts);
}

void Move_Formation_SaveBarrier(void)
{
    ASSERT_IN_MAIN_THREAD();
    if(!s_map)
        return;

    struct formation *formation;
    kh_foreach_ptr(s_formations, formation, {
        finish_formation_work(formation);
    });
    /* The refreshes queued for the next 1 Hz tick are taken up now */
    on_1hz_tick(NULL, NULL);
    kh_foreach_ptr(s_formations, formation, {
        finish_formation_work(formation);
    });
    sort_tables();
}

uint64_t Move_Formation_DetHash(const char *dump)
{
    uint64_t sum = 0;
    formation_id_t fid;
    struct formation *formation;

    kh_foreach_val_ptr(s_formations, fid, formation, {
        uint64_t h = h64_mix(H64_SEED, fid);
        h = h64_mix(h, formation->type);
        h = h64_mix(h, (uint32_t)formation->refcount);
        h = h64_mix(h, formation->created_tick);
        h = h64_mix(h, formation->laid_out_on_arrival);
        h = h64_mix(h, kh_size(formation->ents));
        h = h64_mix_f(h, formation->speed);
        h = h64_mix_vec2(h, formation->center);

        size_t arrival_res = formation->field_res + 1;
        size_t raster_words = arrival_res * arrival_res / 2 / sizeof(uint64_t);
        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *sub = &vec_AT(&formation->subformations, i);
            h = h64_mix(h, sub->blocked);
            h = h64_mix(h, sub->state | (vec_size(&sub->blocked_tiles) << 8));
            for(int j = 0; j < vec_size(&sub->cells); j++) {
                const struct cell *cell = &vec_AT(&sub->cells, j);
                h = h64_mix(h, cell->state | (cell->member << 8));
                h = h64_mix_vec2(h, cell->pos);
            }
            uint64_t assigned = 0;
            uint32_t uid;
            struct coord coord;
            kh_foreach(sub->assignment, uid, coord, {
                assigned += h64_final(h64_mix(h64_mix(H64_SEED, uid), (coord.r << 16) | coord.c));
            });
            h = h64_mix(h, assigned);
            for(int j = 0; j < vec_size(&sub->futures); j++) {
                const struct cell_field_work *work = &vec_AT(&sub->futures, j);
                h = h64_mix(h, work->uid);
                h = h64_mix(h, work->consumed | (work->recompute_pending << 1) | (work->stale << 2));
                h = h64_mix(h, work->last_update_ticks);
                khiter_t k = kh_get(result, sub->results, work->uid);
                if(k == kh_end(sub->results))
                    continue;
                const uint8_t *raster = kh_val(sub->results, k);
                for(size_t w = 0; w < raster_words; w++) {
                    uint64_t word;
                    memcpy(&word, raster + w * sizeof(uint64_t), sizeof(word));
                    h = h64_mix(h, word);
                }
            }
        }
        sum += h64_final(h);
        if(dump) {
            printf("%s %u type %d ents %u subs %u center %a %a\n", dump, fid, (int)formation->type,
                (unsigned)kh_size(formation->ents), (unsigned)vec_size(&formation->subformations),
                formation->center.x, formation->center.z);
        }
    });
    sum = h64_mix(sum, s_field_due_tick);
    return h64_final(h64_mix(h64_mix(sum, kh_size(s_formations)), s_field_due_count));
}

bool Move_Formation_SaveState(struct SDL_RWops *stream)
{
    /* Save next formation ID */
    struct attr next_fid = (struct attr){
        .type = TYPE_INT,
        .val.as_int = s_next_id
    };
    CHK_TRUE_RET(Attr_Write(stream, &next_fid, "next_fid"));
    
    /* Save entity:formation map */
    struct attr nents = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_ent_formation_map)
    };
    CHK_TRUE_RET(Attr_Write(stream, &nents, "num_entities"));

    uint32_t uid;
    formation_id_t ent_fid;
    kh_foreach(s_ent_formation_map, uid, ent_fid, {
        struct attr uid_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = uid
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid_attr, "uid"));

        struct attr fid_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = ent_fid
        };
        CHK_TRUE_RET(Attr_Write(stream, &fid_attr, "fid"));
    });
    Sched_TryYield();

    /* Save formation structures */
    struct attr nformations = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_formations)
    };
    CHK_TRUE_RET(Attr_Write(stream, &nformations, "num_formations"));

    formation_id_t fid;
    struct formation *formation;
    kh_foreach_val_ptr(s_formations, fid, formation, {

        struct attr fid_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = fid
        };
        CHK_TRUE_RET(Attr_Write(stream, &fid_attr, "fid"));

        struct attr refcount = (struct attr){
            .type = TYPE_INT,
            .val.as_int = formation->refcount
        };
        CHK_TRUE_RET(Attr_Write(stream, &refcount, "refcount"));

        struct attr type = (struct attr){
            .type = TYPE_INT,
            .val.as_int = formation->type
        };
        CHK_TRUE_RET(Attr_Write(stream, &type, "type"));

        struct attr target = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = formation->target
        };
        CHK_TRUE_RET(Attr_Write(stream, &target, "target"));

        struct attr orientation = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = formation->orientation
        };
        CHK_TRUE_RET(Attr_Write(stream, &orientation, "orientation"));

        struct attr center = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = formation->center
        };
        CHK_TRUE_RET(Attr_Write(stream, &center, "center"));

        struct attr field_res = (struct attr){
            .type = TYPE_INT,
            .val.as_int = formation->field_res
        };
        CHK_TRUE_RET(Attr_Write(stream, &field_res, "field_res"));

        struct attr nents = (struct attr){
            .type = TYPE_INT,
            .val.as_int = kh_size(formation->ents)
        };
        CHK_TRUE_RET(Attr_Write(stream, &nents, "num_entities"));

        uint32_t uid;
        kh_foreach_key(formation->ents, uid, {
            struct attr uid_attr = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            CHK_TRUE_RET(Attr_Write(stream, &uid_attr, "entity"));
        });
        Sched_TryYield();

        struct attr speed = (struct attr){
            .type = TYPE_FLOAT,
            .val.as_float = formation->speed
        };
        CHK_TRUE_RET(Attr_Write(stream, &speed, "speed"));

        /* created_tick is not saved */

        /* Save sub assignment */
        struct attr nassigned = (struct attr){
            .type = TYPE_INT,
            .val.as_int = kh_size(formation->sub_assignment)
        };
        CHK_TRUE_RET(Attr_Write(stream, &nassigned, "num_assigned"));

        struct coord coord;
        kh_foreach(formation->sub_assignment, uid, coord, {

            struct attr uid_attr = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            CHK_TRUE_RET(Attr_Write(stream, &uid_attr, "uid"));

            struct attr coord_r = (struct attr){
                .type = TYPE_INT,
                .val.as_int = coord.r
            };
            CHK_TRUE_RET(Attr_Write(stream, &coord_r, "coord_r"));

            struct attr coord_c = (struct attr){
                .type = TYPE_INT,
                .val.as_int = coord.c
            };
            CHK_TRUE_RET(Attr_Write(stream, &coord_c, "coord_c"));
        });
        Sched_TryYield();

        /* Save subformations */
        struct attr nsubformations = (struct attr){
            .type = TYPE_INT,
            .val.as_int = vec_size(&formation->subformations)
        };
        CHK_TRUE_RET(Attr_Write(stream, &nsubformations, "nsubformations"));

        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *curr = &vec_AT(&formation->subformations, i);
            CHK_TRUE_RET(subformation_save_state(formation, curr, stream));
            Sched_TryYield();
        }

        /* Save subformation pointers by index/reference */
        size_t root_idx = subformation_index(formation, formation->root);
        struct attr root = (struct attr){
            .type = TYPE_INT,
            .val.as_int = root_idx
        };
        CHK_TRUE_RET(Attr_Write(stream, &root, "root"));

        /* map_snapshots is not saved */

        for(int l = 0; l < NAV_LAYER_MAX; l++) {
        for(int r = 0; r < formation->field_res; r++) {
        for(int c = 0; c < formation->field_res; c++) {

            struct attr occupied_state = (struct attr){
                .type = TYPE_INT,
                .val.as_int = formation->occupied[FIELD_IDX3(formation->field_res, l, r, c)]
            };
            CHK_TRUE_RET(Attr_Write(stream, &occupied_state, "occupied_state"));
        }}}
        Sched_TryYield();

        for(int l = 0; l < NAV_LAYER_MAX; l++) {
        for(int r = 0; r < formation->field_res; r++) {
        for(int c = 0; c < formation->field_res; c++) {

            struct attr island_state = (struct attr){
                .type = TYPE_INT,
                .val.as_int = formation->islands[FIELD_IDX3(formation->field_res, l, r, c)]
            };
            CHK_TRUE_RET(Attr_Write(stream, &island_state, "island_state"));
        }}}
        Sched_TryYield();

        CHK_TRUE_RET(save_formation_extra(formation, stream));
    });

    CHK_TRUE_RET(save_int(stream, (int)s_field_due_tick, "field_due_tick"));
    CHK_TRUE_RET(save_int(stream, s_field_due_count, "field_due_count"));
    CHK_TRUE_RET(save_int(stream, kh_size(s_preferred), "num_preferred"));
    uint32_t pref_uid;
    enum formation_type type;
    kh_foreach(s_preferred, pref_uid, type, {
        CHK_TRUE_RET(save_int(stream, pref_uid, "preferred_uid"));
        CHK_TRUE_RET(save_int(stream, type, "preferred_type"));
    });
    return true;
}

bool Move_Formation_LoadState(struct SDL_RWops *stream)
{
    uint32_t curr_tick = G_ClockTicks();
    struct attr attr;

    /* Load next formation ID */
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    s_next_id = attr.val.as_int;
    s_field_due_tick = 0;
    s_field_due_count = 0;

    /* Load entity:formation map */
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    size_t nents = attr.val.as_int;

    for(int i = 0; i < nents; i++) {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uint32_t uid = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        formation_id_t fid = attr.val.as_int;

        int ret;
        khiter_t k = kh_put(mapping, s_ent_formation_map, uid, &ret);
        assert(ret != -1);
        kh_val(s_ent_formation_map, k) = fid;
    }
    Sched_TryYield();

    /* Load formation structures */
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    size_t nformations = attr.val.as_int;
    bool restored = false;

    for(int i = 0; i < nformations; i++) {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        formation_id_t fid = attr.val.as_int;

        int ret;
        khiter_t k = kh_put(formation, s_formations, fid, &ret);
        assert(ret != -1);
        struct formation *new = &kh_val(s_formations, k);

        *new = (struct formation){
            .ents = kh_init(entity),
            .sub_assignment = kh_init(assignment)
        };
        vec_subformation_init(&new->subformations);

        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
        CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_formation);
        new->refcount = attr.val.as_int;

        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
        CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_formation);
        new->type = attr.val.as_int;

        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
        CHK_TRUE_JMP(attr.type == TYPE_VEC2, fail_load_formation);
        new->target = attr.val.as_vec2;

        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
        CHK_TRUE_JMP(attr.type == TYPE_VEC2, fail_load_formation);
        new->orientation = attr.val.as_vec2;

        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
        CHK_TRUE_JMP(attr.type == TYPE_VEC2, fail_load_formation);
        new->center = attr.val.as_vec2;

        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
        CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_formation);
        CHK_TRUE_JMP(attr.val.as_int == FIELD_RES_SMALL
                  || attr.val.as_int == FIELD_RES_LARGE, fail_load_formation);
        new->field_res = attr.val.as_int;
        CHK_TRUE_JMP(alloc_formation_fields(new), fail_load_formation);

        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
        CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_formation);
        size_t nents = attr.val.as_int;

        for(int i = 0; i < nents; i++) {

            CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
            CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_formation);
            uint32_t uid = attr.val.as_int;

            int ret;
            khiter_t k = kh_put(entity, new->ents, uid, &ret);
            CHK_TRUE_JMP(ret != -1, fail_load_formation);
        }
        Sched_TryYield();

        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
        CHK_TRUE_JMP(attr.type == TYPE_FLOAT, fail_load_formation);
        new->speed = attr.val.as_float;
        new->created_tick = curr_tick;

        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
        CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_formation);
        size_t nassigned = attr.val.as_int;

        for(int i = 0; i < nassigned; i++) {

            CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
            CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_formation);
            uint32_t uid = attr.val.as_int;

            CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
            CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_formation);
            int r = attr.val.as_int;

            CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
            CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_formation);
            int c = attr.val.as_int;

            int ret;
            khiter_t k = kh_put(assignment, new->sub_assignment, uid, &ret);
            CHK_TRUE_JMP(ret != -1, fail_load_formation);
            kh_val(new->sub_assignment, k) = (struct coord){r, c};
        }
        Sched_TryYield();

        /* Load subformations */
        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_formation);
        CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_formation);
        size_t nsub = attr.val.as_int;
        vec_subformation_resize(&new->subformations, nsub);
        new->subformations.size = nsub;

        size_t nloaded = 0;
        for(int i = 0; i < nsub; i++) {
            nloaded++;
            struct subformation *next = &vec_AT(&new->subformations, i);
            CHK_TRUE_JMP(subformation_load_state(new, next, stream), fail_load_subformations);
            Sched_TryYield();
        }

        CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_subformations);
        CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_subformations);
        new->root = &vec_AT(&new->subformations, attr.val.as_int);
        reserve_cells(new, +1);
        new->reserved = true;

        /* Load occupied fields */
        for(int l = 0; l < NAV_LAYER_MAX; l++) {
        for(int r = 0; r < new->field_res; r++) {
        for(int c = 0; c < new->field_res; c++) {

            CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_subformations);
            CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_subformations);
            new->occupied[FIELD_IDX3(new->field_res, l, r, c)] = attr.val.as_int;
        }}}
        Sched_TryYield();

        /* Load islands fields */
        for(int l = 0; l < NAV_LAYER_MAX; l++) {
        for(int r = 0; r < new->field_res; r++) {
        for(int c = 0; c < new->field_res; c++) {

            CHK_TRUE_JMP(Attr_Parse(stream, &attr, true), fail_load_subformations);
            CHK_TRUE_JMP(attr.type == TYPE_INT, fail_load_subformations);
            new->islands[FIELD_IDX3(new->field_res, l, r, c)] = attr.val.as_int;
        }}}

        /* Saves made before the work was finished and kept: it is done afresh */
        if(Attr_NextKeyIs(stream, "created_tick")) {
            CHK_TRUE_JMP(load_formation_extra(new, stream), fail_load_subformations);
            restored = true;
        }

        Sched_TryYield();
        continue;

    fail_load_subformations:
        for(int i = 0; i < nloaded; i++) {
            struct subformation *curr = &vec_AT(&new->subformations, i);
            destroy_subformation(curr);
        }
    fail_load_formation:
        kh_destroy(entity, new->ents);
        vec_subformation_destroy(&new->subformations);
        kh_destroy(assignment, new->sub_assignment);
        PF_FREE(new->occupied);
        PF_FREE(new->islands);
        kh_del(formation, s_formations, k);
        return false;
    }

    /* Saves made before the trailer was kept end here; it follows even when no formation was saved */
    if(Attr_NextKeyIs(stream, "field_due_tick")) {
        int tmp;
        CHK_TRUE_RET(load_int(stream, &tmp));
        s_field_due_tick = (uint32_t)tmp;
        CHK_TRUE_RET(load_int(stream, &s_field_due_count));
        CHK_TRUE_RET(load_int(stream, &tmp));
        size_t npreferred = tmp;
        for(int i = 0; i < npreferred; i++) {
            int uid, type;
            CHK_TRUE_RET(load_int(stream, &uid));
            CHK_TRUE_RET(load_int(stream, &type));
            int ret;
            khiter_t k = kh_put(type, s_preferred, uid, &ret);
            CHK_TRUE_RET(ret != -1);
            kh_val(s_preferred, k) = type;
        }
    }

    if(restored) {
        sort_tables();
        return true;
    }

    /* Re-compute all necessary cell fields */
    formation_id_t fid;
    struct formation *formation;
    kh_foreach_val_ptr(s_formations, fid, formation, {

        size_t nsubformations = vec_size(&formation->subformations);
        vec_assignment_work_init(&formation->work);
        vec_assignment_work_resize(&formation->work, nsubformations);
        formation->work.size = nsubformations;

        for(int i = 0; i < vec_size(&formation->subformations); i++) {

            struct subformation *sub = &vec_AT(&formation->subformations, i);
            struct cell_assignment_work *work = &vec_AT(&formation->work, i);

            cell_assignment_work_init(work, sub, fid, i);
            dispatch_cell_assignment_task(work);
            complete_cell_assignment_work(work, true);
            collect_cell_assignment_result(work, formation, sub);
            cell_assignment_work_destroy(work);
        }
    });
    kh_foreach_ptr(s_formations, formation, {
        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *sub = &vec_AT(&formation->subformations, i);
            dispatch_cell_field_work(formation, formation->center, sub);
        }
    });
    kh_foreach_ptr(s_formations, formation, {
        for(int i = 0; i < vec_size(&formation->subformations); i++) {
            struct subformation *sub = &vec_AT(&formation->subformations, i);
            complete_cell_field_work(sub, true);
        }
    });
    return true;
}

bool Move_FormationBox_Shells(const size_t *counts, size_t ngroups, struct box_shell *out)
{
    if(ngroups == 0)
        return false;

    int inner = box_side(counts[ngroups - 1]);
    if(inner > MAX_BOX_SIDE)
        return false;
    out[ngroups - 1] = (struct box_shell){inner, 0};

    /* Grow each shell outwards in steps of 2 until it holds its group. Keeping
     * the parity of the core makes every shell concentric with it.
     */
    for(int i = (int)ngroups - 2; i >= 0; i--) {

        int side = inner + 2;
        while((side <= MAX_BOX_SIDE)
           && ((size_t)side * side - (size_t)inner * inner < counts[i])) {
            side += 2;
        }
        if(side > MAX_BOX_SIDE)
            return false;

        out[i] = (struct box_shell){side, inner};
        inner = side;
    }
    return true;
}

void Move_FormationBox_Mask(struct box_shell shell, size_t nunits, uint8_t *out)
{
    memset(out, 0, (size_t)shell.side * shell.side);

    size_t placed = 0;
    int nrings = (shell.side - shell.hole + 1) / 2;

    for(int ring = 0; (ring < nrings) && (placed < nunits); ring++) {

        int lo = ring;
        int hi = shell.side - 1 - ring;
        int w = hi - lo + 1;

        for(int i = 0; (i < w) && (placed < nunits); i++)
            mark_cell(out, shell.side, hi, lo + centre_out(w, i), &placed);

        for(int r = hi - 1; (r >= lo) && (placed < nunits); r--) {
            mark_cell(out, shell.side, r, hi, &placed);
            if((w > 1) && (placed < nunits))
                mark_cell(out, shell.side, r, lo, &placed);
        }

        for(int i = 0; (i < w - 2) && (placed < nunits); i++)
            mark_cell(out, shell.side, lo, lo + 1 + edge_in(w - 2, i), &placed);
    }
}
