/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2020-2023 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_GAME_REGION

#include "region.h"
#include "game_private.h"
#include "position.h"
#include "fog_of_war.h"
#include "../ui/public/ui.h"
#include "../perf/public/perf.h"
#include "../main.h"
#include "../camera/public/camera.h"
#include "../event/public/event.h"
#include "../sched/public/sched.h"
#include "../phys/public/collision.h"
#include "../render/public/render.h"
#include "../render/public/render_ctrl.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/khash.h"
#include "../lib/public/vec.h"
#include "../lib/public/hash64.h"
#include "../perf/public/mem.h"

#include <SDL.h>
#include <assert.h>
#include <math.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_GAME, MEM_SUB_GAME_REGION)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_GAME, MEM_SUB_GAME_REGION)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_GAME, MEM_SUB_GAME_REGION)


#define MAX(a, b)    ((a) > (b) ? (a) : (b))
#define MIN(a, b)    ((a) < (b) ? (a) : (b))
#define FOLLOW_SLACK_FRAC (0.05f)
#define BOUNDS_SLACK      (1.0f)
#define QUERY_SCRATCH_MIN (1024)
#define ARR_SIZE(a)  (sizeof(a)/sizeof(a[0]))
#define EPSILON      (1.0f/1024)

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

VEC_TYPE(str, const char*)
VEC_IMPL(static inline, str, const char*)

KHASH_SET_INIT_INT(uid)

/* Membership is a set rather than a list: every entity that moves inside a
 * region looks itself up in it, so a linear scan makes a crowded region cost
 * more the more crowded it gets.
 */
struct region{
    enum region_type type;
    union{
        float radius;
        struct{
            float xlen;
            float zlen;
        };
    };
    bool shown;
    vec2_t pos;
    khash_t(uid) *curr_ents;
    khash_t(uid) *prev_ents;
    /* Set when the region follows an entity around; NULL_UID otherwise. */
    uint32_t follows;
    struct region_aura aura;
    /* Exactly who is carrying the aura right now. Derived from curr_ents, but
     * kept separately: membership can turn over between two notifications, and
     * an aura that is reconciled against a stale diff leaves buffs behind.
     */
    khash_t(uid) *aura_ents;
    struct bonus_highlight highlight;
};

enum op{
    ADD, REMOVE
};

KHASH_MAP_INIT_STR(region, struct region)
KHASH_SET_INIT_STR(name)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static const struct map *s_map;
static khash_t(region)  *s_regions;
static bool              s_render = false;
/* The saved members stand until the entities are loaded: the loading places
 * entities in an order that is not the one in which they met the regions
 */
static bool              s_loading = false;
/* Keep track of which regions intersect every chunk, 
 * making a poor man's 2-level tree */
static vec_str_t        *s_intersecting;
/* The same lists as region pointers, rebuilt when the layout generation moves
 * on: looking each region up by name for every point query made every unit's
 * move cost a string hash per region around it.
 */
struct chunk_regs{
    uint32_t        gen;
    size_t          n, cap;
    struct region **regs;
    const char    **names;
};
static struct chunk_regs *s_chunk_regs;
static uint32_t          s_layout_gen = 1;
static khash_t(name)    *s_dirty;
static uint32_t         *s_query_scratch;
static size_t            s_query_cap;
/* The region names given with the region events */
static struct event_args s_eventargs;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

/* The chunk tests look BOUNDS_SLACK past the region's edge: a point on the edge
 * is rounded one way by the chunk lookup and another by region_contains, which
 * has the last word.
 */
static bool region_intersects_chunk(const struct region *reg, struct map_resolution res, struct tile_desc td)
{
    struct box chunk = M_Tile_ChunkBounds(res, M_GetPos(s_map), td.chunk_r, td.chunk_c);

    switch(reg->type) {
    case REGION_CIRCLE: {
        return C_CircleRectIntersection(reg->pos, reg->radius + BOUNDS_SLACK, chunk);
    }
    case REGION_RECTANGLE: {
        struct box bounds = (struct box) {
            reg->pos.x + reg->xlen/2.0 + BOUNDS_SLACK,
            reg->pos.z - reg->zlen/2.0 - BOUNDS_SLACK,
            reg->xlen + 2 * BOUNDS_SLACK,
            reg->zlen + 2 * BOUNDS_SLACK
        };
        return C_RectRectIntersection(bounds, chunk);
    }
    default: return (assert(0), false);
    }
}

/* The rows and columns of the chunks under the region's bounds, clamped to the
 * map. Counted from the bounds, not out from the chunk under the centre, so a
 * region of any size, or one centred off the map, is found from every chunk it
 * reaches.
 */
static bool region_chunk_extent(const struct region *reg, struct map_resolution res,
                                int *out_rlo, int *out_rhi, int *out_clo, int *out_chi)
{
    float half_x = 0.0f, half_z = 0.0f;
    switch(reg->type) {
    case REGION_CIRCLE:
        half_x = half_z = reg->radius;
        break;
    case REGION_RECTANGLE:
        half_x = reg->xlen/2.0f;
        half_z = reg->zlen/2.0f;
        break;
    default: assert(0);
    }
    half_x += BOUNDS_SLACK;
    half_z += BOUNDS_SLACK;

    /* Recall X increases to the left: column 0 is at the map's highest X */
    vec3_t map_pos = M_GetPos(s_map);
    float clo = floorf((map_pos.x - (reg->pos.x + half_x)) / res.field_w);
    float chi = floorf((map_pos.x - (reg->pos.x - half_x)) / res.field_w);
    float rlo = floorf(((reg->pos.z - half_z) - map_pos.z) / res.field_h);
    float rhi = floorf(((reg->pos.z + half_z) - map_pos.z) / res.field_h);

    if(chi < 0.0f || clo >= res.chunk_w || rhi < 0.0f || rlo >= res.chunk_h)
        return false;

    *out_clo = MAX(clo, 0.0f);
    *out_chi = MIN(chi, res.chunk_w - 1);
    *out_rlo = MAX(rlo, 0.0f);
    *out_rhi = MIN(rhi, res.chunk_h - 1);
    return true;
}

static bool compare_keys(const char **a, const char **b)
{
    return *a == *b;
}

static int compare_uids(const void *a, const void *b)
{
    uint32_t ua = *(const uint32_t*)a, ub = *(const uint32_t*)b;
    return (ua > ub) - (ua < ub);
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(const char**)a, *(const char**)b);
}

static void region_update_intersecting(const char *name, const struct region *reg, int op)
{
    struct map_resolution res;
    M_GetResolution(s_map, &res);
    /* Called for every add, move and removal, after any rehash of s_regions */
    s_layout_gen++;

    int rlo, rhi, clo, chi;
    if(!region_chunk_extent(reg, res, &rlo, &rhi, &clo, &chi))
        return;

    for(int r = rlo; r <= rhi; r++) {
    for(int c = clo; c <= chi; c++) {

        struct tile_desc curr = (struct tile_desc){ .chunk_r = r, .chunk_c = c };
        if(!region_intersects_chunk(reg, res, curr))
            continue;

        vec_str_t *chunk = &s_intersecting[r * res.chunk_w + c];

        switch(op) {
        case REMOVE: {
            int idx = vec_str_indexof(chunk, name, compare_keys);
            if(idx != -1) {
                vec_str_del(chunk, idx);
            }
            break;
        }
        case ADD: {
            vec_str_push(chunk, name);
            break;
        }
        default: assert(0);
        }
    }}
}

static bool region_add(const char *name, struct region reg)
{
    if(kh_get(region, s_regions, name) != kh_end(s_regions))
        return false;

    const char *key = pf_strdup(name);
    if(!key)
        return false;

    int status;
    khiter_t k = kh_put(region, s_regions, key, &status);
    if(status == -1)
        return false;

    kh_value(s_regions, k) = reg;
    region_update_intersecting(key, &reg, ADD);
    return true;
}

static bool region_contains(const struct region *reg, vec2_t point)
{
    switch(reg->type) {
    case REGION_CIRCLE: {
        return C_PointInsideCircle2D(point, reg->pos, reg->radius);
    }
    case REGION_RECTANGLE: {
        vec2_t corners[4] = {
            (vec2_t){reg->pos.x + reg->xlen/2.0f, reg->pos.z - reg->zlen/2.0f},
            (vec2_t){reg->pos.x - reg->xlen/2.0f, reg->pos.z - reg->zlen/2.0f},
            (vec2_t){reg->pos.x - reg->xlen/2.0f, reg->pos.z + reg->zlen/2.0f},
            (vec2_t){reg->pos.x + reg->xlen/2.0f, reg->pos.z + reg->zlen/2.0f},
        };
        return C_PointInsideRect2D(point, corners[0], corners[1], corners[2], corners[3]);
    }
    default: 
        return (assert(0), false);
    }
}

static const struct chunk_regs *chunk_regs_for(int idx)
{
    struct chunk_regs *cr = &s_chunk_regs[idx];
    if(cr->gen == s_layout_gen)
        return cr;

    const vec_str_t *names = &s_intersecting[idx];
    size_t n = vec_size(names);
    if(n > cr->cap) {
        struct region **regs = PF_REALLOC(cr->regs, n * sizeof(*regs));
        if(!regs)
            return NULL;
        cr->regs = regs;
        const char **rnames = PF_REALLOC(cr->names, n * sizeof(*rnames));
        if(!rnames)
            return NULL;
        cr->names = rnames;
        cr->cap = n;
    }
    for(size_t i = 0; i < n; i++) {
        const char *name = vec_AT(names, i);
        khiter_t k = kh_get(region, s_regions, name);
        assert(k != kh_end(s_regions));
        cr->names[i] = name;
        cr->regs[i] = &kh_value(s_regions, k);
    }
    cr->n = n;
    cr->gen = s_layout_gen;
    return cr;
}

static size_t regions_at_point(vec2_t point, size_t maxout, struct region *out[], 
                               const char *out_names[])
{
    struct map_resolution res;
    M_GetResolution(s_map, &res);

    struct tile_desc td;
    if(!M_Tile_DescForPoint2D(res, M_GetPos(s_map), point, &td))
        return 0;

    size_t ret = 0;
    int idx = td.chunk_r * res.chunk_w + td.chunk_c;
    const struct chunk_regs *cr = chunk_regs_for(idx);
    if(cr) {
        for(size_t i = 0; i < cr->n && ret < maxout; i++) {
            if(!region_contains(cr->regs[i], point))
                continue;
            out[ret] = cr->regs[i];
            out_names[ret] = cr->names[i];
            ret++;
        }
        return ret;
    }

    vec_str_t *chunk = &s_intersecting[idx];
    for(int i = 0; i < vec_size(chunk); i++) {

        if(ret == maxout)
            break;

        const char *name = vec_AT(chunk, i);
        khiter_t k = kh_get(region, s_regions, name);
        assert(k != kh_end(s_regions));

        struct region *reg = &kh_value(s_regions, k);
        if(!region_contains(reg, point))
            continue;

        out[ret] = reg;
        out_names[ret] = name;
        ret++;
    }
    return ret;
}

/* Every region holding the entity lets it go, wherever it stands: one that
 * leaves the world, or a garrison, must leave no member that no later move of
 * its could clear.
 */
static void regions_forget_ent(uint32_t uid)
{
    if(!s_regions)
        return;

    const char *key;
    struct region *reg;

    kh_foreach_val_ptr(s_regions, key, reg, {

        khiter_t k = kh_get(uid, reg->curr_ents, uid);
        if(k == kh_end(reg->curr_ents))
            continue;
        kh_del(uid, reg->curr_ents, k);
        kh_put(name, s_dirty, key, &(int){0});
    });
}

/* The position queries leave out the garrisoned, so the regions do too */
static bool region_can_hold(uint32_t uid)
{
    return G_EntityExists(uid)
        && !(G_FlagsGet(uid) & (ENTITY_FLAG_ZOMBIE | ENTITY_FLAG_MARKER | ENTITY_FLAG_GARRISONED));
}

static bool region_in(struct region *reg, struct region *const regs[], size_t n)
{
    for(size_t i = 0; i < n; i++) {
        if(regs[i] == reg)
            return true;
    }
    return false;
}

/* The same net membership as a removal at the old position followed by an
 * addition at the new one, touching only the regions whose membership changes.
 * A region that keeps the unit is not marked, as it has nothing to report,
 * unless it carries an aura, whose holders are reconciled on every move of a
 * member.
 */
static void regions_move_ent(uint32_t uid, vec2_t oldpos, vec2_t newpos)
{
    assert(Sched_UsingBigStack());

    const char *old_names[512], *new_names[512];
    struct region *old_regs[512], *new_regs[512];
    size_t nold = regions_at_point(oldpos, ARR_SIZE(old_regs), old_regs, old_names);
    size_t nnew = regions_at_point(newpos, ARR_SIZE(new_regs), new_regs, new_names);
    if(nold == 0 && nnew == 0)
        return;

    bool member = region_can_hold(uid);

    for(size_t i = 0; i < nold; i++) {
        if(member && region_in(old_regs[i], new_regs, nnew))
            continue;
        khiter_t k = kh_get(uid, old_regs[i]->curr_ents, uid);
        if(k == kh_end(old_regs[i]->curr_ents))
            continue;
        kh_del(uid, old_regs[i]->curr_ents, k);
        kh_put(name, s_dirty, old_names[i], &(int){0});
    }

    if(!member)
        return;

    for(size_t i = 0; i < nnew; i++) {
        int status;
        kh_put(uid, new_regs[i]->curr_ents, uid, &status);
        if(status == 0 && !(new_regs[i]->aura.active && region_in(new_regs[i], old_regs, nold)))
            continue;
        kh_put(name, s_dirty, new_names[i], &(int){0});
    }
}

static void regions_add_ent(uint32_t uid, vec2_t pos)
{
    assert(Sched_UsingBigStack());

    if(!region_can_hold(uid))
        return;

    const char *names[512];
    struct region *regs[512];
    size_t nregs = regions_at_point(pos, ARR_SIZE(regs), regs, names);

    for(int i = 0; i < nregs; i++) {

        int status;
        kh_put(uid, regs[i]->curr_ents, uid, &status);
        if(status == 0)
            continue;

        kh_put(name, s_dirty, names[i], &(int){0});
    }
}

/* A large region over a crowded map can hold more entities than any fixed
 * buffer would take, and a truncated rebuild reads as a stream of entities
 * leaving and re-entering. The scratch grows until the query fits instead.
 */
static size_t region_query_ents(const struct region *reg, uint32_t **inout, size_t *incap)
{
    while(true) {

        if(*incap == 0) {
            *inout = PF_MALLOC(QUERY_SCRATCH_MIN * sizeof(uint32_t));
            if(!*inout)
                return 0;
            *incap = QUERY_SCRATCH_MIN;
        }

        size_t nents = 0;
        switch(reg->type) {
        case REGION_CIRCLE: {
            nents = G_Pos_EntsInCircle(reg->pos, reg->radius + BOUNDS_SLACK, *inout, *incap);
            break;
        }
        case REGION_RECTANGLE: {
            vec2_t xz_min = (vec2_t){
                reg->pos.x - reg->xlen/2.0f - BOUNDS_SLACK,
                reg->pos.z - reg->zlen/2.0f - BOUNDS_SLACK
            };
            vec2_t xz_max = (vec2_t){
                reg->pos.x + reg->xlen/2.0f + BOUNDS_SLACK,
                reg->pos.z + reg->zlen/2.0f + BOUNDS_SLACK
            };
            nents = G_Pos_EntsInRect(xz_min, xz_max, *inout, *incap);
            break;
        }
        default: assert(0);
        }

        if(nents < *incap)
            return nents;

        size_t newcap = (*incap) * 2;
        uint32_t *newmem = PF_REALLOC(*inout, newcap * sizeof(uint32_t));
        if(!newmem)
            return nents;

        *inout = newmem;
        *incap = newcap;
    }
}

static void region_update_ents(const char *name, struct region *reg)
{
    size_t nents = region_query_ents(reg, &s_query_scratch, &s_query_cap);

    kh_clear(uid, reg->curr_ents);
    for(int i = 0; i < nents; i++) {
        uint32_t uid = s_query_scratch[i];
        if(!region_can_hold(uid))
            continue;
        /* The query rounds the edge its own way: a member must pass the test its
         * moves are held to, or no move of its will ever let it out
         */
        if(!region_contains(reg, G_Pos_GetXZ(uid)))
            continue;
        kh_put(uid, reg->curr_ents, uid, &(int){0});
    }

    khiter_t k = kh_get(region, s_regions, name);
    assert(k != kh_end(s_regions));
    kh_put(name, s_dirty, kh_key(s_regions, k), &(int){0});
}

static vec2_t region_ss_pos(vec2_t pos)
{
    int width, height;
    Engine_WinDrawableSize(&width, &height);

    float y = M_HeightAtPoint(s_map, M_ClampedMapCoordinate(s_map, pos));
    vec4_t pos_homo = (vec4_t) { pos.x, y, pos.z, 1.0f };

    const struct camera *cam = G_GetActiveCamera();
    mat4x4_t view, proj;
    Camera_MakeViewMat(cam, &view);
    Camera_MakeProjMat(cam, &proj);

    vec4_t clip, tmp;
    PFM_Mat4x4_Mult4x1(&view, &pos_homo, &tmp);
    PFM_Mat4x4_Mult4x1(&proj, &tmp, &clip);
    vec3_t ndc = (vec3_t){ clip.x / clip.w, clip.y / clip.w, clip.z / clip.w };

    float screen_x = (ndc.x + 1.0f) * width/2.0f;
    float screen_y = height - ((ndc.y + 1.0f) * height/2.0f);
    return (vec2_t){screen_x, screen_y};
}

/* An aura is a gift to its owner's side, so anyone at war with it walks through
 * untouched.
 */
static bool region_aura_affects(const struct region *reg, uint32_t uid)
{
    if(!reg->aura.active)
        return false;
    if(!G_EntityExists(reg->aura.owner) || !G_EntityExists(uid))
        return false;

    enum diplomacy_state ds;
    int owner_fac = G_GetFactionID(reg->aura.owner);
    int other_fac = G_GetFactionID(uid);
    if(owner_fac == other_fac)
        return true;

    if(!G_GetDiplomacyState(owner_fac, other_fac, &ds))
        return false;
    return (ds != DIPLOMACY_STATE_WAR);
}

static void region_aura_drop(const struct region *reg, uint32_t uid)
{
    if(!G_EntityExists(uid))
        return;
    G_Combat_RemoveModifier(uid, reg->aura.tag);
}

/* Bring the set of entities carrying the aura back in line with the set of
 * entities standing in the region.
 */
static void region_aura_reconcile(struct region *reg)
{
    if(!reg->aura_ents)
        return;

    for(khiter_t k = kh_begin(reg->aura_ents); k != kh_end(reg->aura_ents); k++) {

        if(!kh_exist(reg->aura_ents, k))
            continue;

        uint32_t uid = kh_key(reg->aura_ents, k);
        if(reg->aura.active && kh_get(uid, reg->curr_ents, uid) != kh_end(reg->curr_ents))
            continue;

        region_aura_drop(reg, uid);
        kh_del(uid, reg->aura_ents, k);
    }

    if(!reg->aura.active)
        return;

    uint32_t member;
    kh_foreach_key(reg->curr_ents, member, {

        if(kh_get(uid, reg->aura_ents, member) != kh_end(reg->aura_ents))
            continue;
        if(!region_aura_affects(reg, member))
            continue;

        G_Combat_AddModifier(member, reg->aura.kind, reg->aura.amount, reg->aura.percent,
            0, reg->aura.tag);
        kh_put(uid, reg->aura_ents, member, &(int){0});
    });
}

/* How far a following region drifts from its entity before its membership is
 * rebuilt. A rebuild is a fresh spatial query and a fresh member set, so doing
 * it every tick for every aura is what makes a moving region expensive; the
 * slack is a fraction of the region's own size, where it costs only a brief
 * lag at the boundary.
 */
static float region_follow_slack(const struct region *reg)
{
    switch(reg->type) {
    case REGION_CIRCLE:
        return reg->radius * FOLLOW_SLACK_FRAC;
    case REGION_RECTANGLE:
        return MIN(reg->xlen, reg->zlen) / 2.0f * FOLLOW_SLACK_FRAC;
    default:
        return (assert(0), 0.0f);
    }
}

static void regions_update_followers(void)
{
    const char *name;
    struct region *reg;

    kh_foreach_val_ptr(s_regions, name, reg, {

        if(reg->follows == NULL_UID)
            continue;

        if(!G_EntityExists(reg->follows)) {
            reg->follows = NULL_UID;
            continue;
        }

        vec2_t pos = G_Pos_GetXZ(reg->follows);
        vec2_t delta;
        PFM_Vec2_Sub(&reg->pos, &pos, &delta);
        if(PFM_Vec2_Len(&delta) < region_follow_slack(reg))
            continue;

        G_Region_SetPos(name, pos);
    });
}

/* The region's name as given with its events, kept until they are served */
static const char *region_event_arg(const char *name)
{
    size_t len = strlen(name) + 1;
    char *ret = E_Args_Alloc(&s_eventargs, len);
    memcpy(ret, name, len);
    return ret;
}

static void region_notify_entered(const char *name, uint32_t uid)
{
    const char *arg = region_event_arg(name);

    E_Entity_Notify(EVENT_ENTERED_REGION, uid, (void*)arg, ES_ENGINE);
    E_Global_Notify(EVENT_ENTERED_REGION, (void*)arg, ES_ENGINE);
}

static void region_notify_exited(const char *name, uint32_t uid)
{
    const char *arg = region_event_arg(name);

    E_Entity_Notify(EVENT_EXITED_REGION, uid, (void*)arg, ES_ENGINE);
    E_Global_Notify(EVENT_EXITED_REGION, (void*)arg, ES_ENGINE);
}

/* Returns whether an entity entered or left the region */
static bool region_notify_changed(const char *name, struct region *reg)
{
    size_t nchanged = 0;

    region_aura_reconcile(reg);
    uint32_t uid;

    /* Told in uid order, not in the order of the tables' buckets */
    vec_entity_t entered, exited;
    vec_entity_init(&entered);
    vec_entity_init(&exited);

    kh_foreach_key(reg->curr_ents, uid, {
        if(kh_get(uid, reg->prev_ents, uid) != kh_end(reg->prev_ents))
            continue;
        vec_entity_push(&entered, uid);
    });

    kh_foreach_key(reg->prev_ents, uid, {
        if(kh_get(uid, reg->curr_ents, uid) != kh_end(reg->curr_ents))
            continue;
        vec_entity_push(&exited, uid);
    });

    qsort(entered.array, vec_size(&entered), sizeof(uint32_t), compare_uids);
    qsort(exited.array, vec_size(&exited), sizeof(uint32_t), compare_uids);
    for(int i = 0; i < vec_size(&entered); i++) {
        region_notify_entered(name, vec_AT(&entered, i));
    }
    for(int i = 0; i < vec_size(&exited); i++) {
        region_notify_exited(name, vec_AT(&exited, i));
    }
    nchanged = vec_size(&entered) + vec_size(&exited);
    vec_entity_destroy(&entered);
    vec_entity_destroy(&exited);


    kh_clear(uid, reg->prev_ents);
    kh_foreach_key(reg->curr_ents, uid, {
        kh_put(uid, reg->prev_ents, uid, &(int){0});
    });
    return (nchanged > 0);
}

/* One ring under every unit the region is reaching, so the extent of a bonus
 * reads off the battlefield rather than off a number in a panel.
 */
static void region_render_highlight(const struct region *reg)
{
    uint32_t member;
    kh_foreach_key(reg->curr_ents, member, {

        if(!G_EntityExists(member))
            continue;

        vec2_t pos = G_Pos_GetXZ(member);
        float radius = G_GetSelectionRadius(member);
        R_PushCmd((struct rcmd){
            .func = R_GL_DrawSelectionCircle,
            .nargs = 5,
            .args = {
                R_PushArg(&pos, sizeof(pos)),
                R_PushArg(&radius, sizeof(radius)),
                R_PushArg(&reg->highlight.width, sizeof(reg->highlight.width)),
                R_PushArg(&reg->highlight.color, sizeof(reg->highlight.color)),
                (void*)G_GetPrevTickMap(),
            },
        });
    });
}

static void on_render_3d(void *user, void *event)
{
    const float dflt_width = 0.5f;
    const vec3_t red = (vec3_t){1.0f, 0.0f, 0.0f};

    const char *key;
    struct region reg;

    kh_foreach(s_regions, key, reg, {

        if(reg.highlight.active) {
            region_render_highlight(&reg);
        }

        /* The ring marking the reach is drawn by the range indicator, so a
         * highlight only rings the members and never outlines the region.
         */
        if(!s_render && !reg.shown)
            continue;

        const float width = dflt_width;
        const vec3_t outline = red;

        bool explored = false;
        G_Region_Explored(key, G_GetPlayerControlledFactions(), &explored);
        if(!explored)
            continue;

        switch(reg.type) {
        case REGION_CIRCLE: {

            R_PushCmd((struct rcmd){
                .func = R_GL_DrawSelectionCircle,
                .nargs = 5,
                .args = {
                    R_PushArg(&reg.pos, sizeof(reg.pos)),
                    R_PushArg(&reg.radius, sizeof(reg.radius)),
                    R_PushArg(&width, sizeof(width)),
                    R_PushArg(&outline, sizeof(outline)),
                    (void*)G_GetPrevTickMap(),
                },
            });
            break;
        }
        case REGION_RECTANGLE: {

            vec2_t corners[4] = {
                (vec2_t){reg.pos.x + reg.xlen/2.0f, reg.pos.z - reg.zlen/2.0f},
                (vec2_t){reg.pos.x - reg.xlen/2.0f, reg.pos.z - reg.zlen/2.0f},
                (vec2_t){reg.pos.x - reg.xlen/2.0f, reg.pos.z + reg.zlen/2.0f},
                (vec2_t){reg.pos.x + reg.xlen/2.0f, reg.pos.z + reg.zlen/2.0f},
            };
            R_PushCmd((struct rcmd){
                .func = R_GL_DrawQuad,
                .nargs = 4,
                .args = {
                    R_PushArg(corners, sizeof(corners)),
                    R_PushArg(&width, sizeof(width)),
                    R_PushArg(&outline, sizeof(outline)),
                    (void*)G_GetPrevTickMap(),
                },
            });
            break;
        }
        default: assert(0);
        }

        if(!s_render)
            continue;

        float len = strlen(key) * 7.5f;
        vec2_t ss_pos = region_ss_pos(reg.pos);
        struct rect bounds = (struct rect){ss_pos.x - len/2.0, ss_pos.y, len, 16};
        struct rgba color = (struct rgba){255, 0, 0, 255};
        UI_DrawText(key, bounds, color);
    });
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool G_Region_Init(const struct map *map)
{
    s_loading = false;
    s_regions = kh_init(region);
    if(!s_regions)
        goto fail_regions;

    s_dirty = kh_init(name);
    if(!s_dirty)
        goto fail_dirty;

    struct map_resolution res;
    M_GetResolution(map, &res);

    s_intersecting = PF_CALLOC(res.chunk_w * res.chunk_h, sizeof(vec_str_t));
    if(!s_intersecting)
        goto fail_intersecting;
    s_chunk_regs = PF_CALLOC(res.chunk_w * res.chunk_h, sizeof(struct chunk_regs));
    if(!s_chunk_regs)
        goto fail_chunk_regs;

    for(int i = 0; i < res.chunk_w * res.chunk_h; i++) {
        vec_str_t *vec = ((vec_str_t*)s_intersecting) + i;
        vec_str_init(vec);
    }

    if(!E_Args_Init(&s_eventargs))
        goto fail_eventargs;
    E_Global_Register(EVENT_RENDER_3D_POST, on_render_3d, NULL, G_ALL);
    s_map = map;
    return true;

fail_eventargs:
    for(int i = 0; i < res.chunk_w * res.chunk_h; i++) {
        vec_str_t *vec = ((vec_str_t*)s_intersecting) + i;
        vec_str_destroy(vec);
    }
    PF_FREE(s_chunk_regs);
fail_chunk_regs:
    PF_FREE(s_intersecting);
fail_intersecting:
    kh_destroy(name, s_dirty);
fail_dirty:
    kh_destroy(region, s_regions);
fail_regions:
    return false;
}

void G_Region_Shutdown(void)
{
    struct map_resolution res;
    M_GetResolution(s_map, &res);

    for(int i = 0; i < res.chunk_w * res.chunk_h; i++) {
        vec_str_t *vec = ((vec_str_t*)s_intersecting) + i;
        vec_str_destroy(vec);
    }
    PF_FREE(s_intersecting);
    for(int i = 0; i < res.chunk_w * res.chunk_h; i++) {
        PF_FREE(s_chunk_regs[i].regs);
        PF_FREE(s_chunk_regs[i].names);
    }
    PF_FREE(s_chunk_regs);
    PF_FREE(s_query_scratch);
    s_query_scratch = NULL;
    s_query_cap = 0;

    const char *key;
    struct region reg;

    kh_foreach(s_regions, key, reg, {
        PF_FREE(key);
        kh_destroy(uid, reg.curr_ents);
        kh_destroy(uid, reg.prev_ents);
        kh_destroy(uid, reg.aura_ents);
    });

    E_Args_Destroy(&s_eventargs);

    kh_destroy(name, s_dirty);
    kh_destroy(region, s_regions);
    /* A session saved or loaded with no map finds no regions */
    s_dirty = NULL;
    s_regions = NULL;
    E_Global_Unregister(EVENT_RENDER_3D_POST, on_render_3d);
    s_map = NULL;
}

bool G_Region_AddCircle(const char *name, vec2_t pos, float radius)
{
    struct region newreg = (struct region) {
        .type = REGION_CIRCLE,
        .radius = radius,
        .shown = false,
        .pos = pos,
        .follows = NULL_UID
    };
    newreg.curr_ents = kh_init(uid);
    newreg.prev_ents = kh_init(uid);
    newreg.aura_ents = kh_init(uid);
    if(!newreg.curr_ents || !newreg.prev_ents || !newreg.aura_ents) {
        kh_destroy(uid, newreg.curr_ents);
        kh_destroy(uid, newreg.prev_ents);
        kh_destroy(uid, newreg.aura_ents);
        return false;
    }

    if(!region_add(name, newreg))
        return false;

    khiter_t k = kh_get(region, s_regions, name);
    assert(k != kh_end(s_regions));
    struct region *added = &kh_val(s_regions, k);
    region_update_ents(name, added);
    return true;
}

bool G_Region_AddRectangle(const char *name, vec2_t pos, float xlen, float zlen)
{
    struct region newreg = (struct region) {
        .type = REGION_RECTANGLE,
        .xlen = xlen,
        .zlen = zlen,
        .shown = false,
        .pos = pos,
        .follows = NULL_UID
    };
    newreg.curr_ents = kh_init(uid);
    newreg.prev_ents = kh_init(uid);
    newreg.aura_ents = kh_init(uid);
    if(!newreg.curr_ents || !newreg.prev_ents || !newreg.aura_ents) {
        kh_destroy(uid, newreg.curr_ents);
        kh_destroy(uid, newreg.prev_ents);
        kh_destroy(uid, newreg.aura_ents);
        return false;
    }

    if(!region_add(name, newreg))
        return false;

    khiter_t k = kh_get(region, s_regions, name);
    assert(k != kh_end(s_regions));
    struct region *added = &kh_val(s_regions, k);
    region_update_ents(name, added);
    return true;
}

void G_Region_Remove(const char *name)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return;

    const char *key = kh_key(s_regions, k);
    struct region *reg = &kh_value(s_regions, k);

    uint32_t member;
    kh_foreach_key(reg->aura_ents, member, {
        region_aura_drop(reg, member);
    });

    /* Told in uid order, not in the order of the table's buckets */
    vec_entity_t exited;
    vec_entity_init(&exited);
    kh_foreach_key(reg->curr_ents, member, {
        vec_entity_push(&exited, member);
    });
    qsort(exited.array, vec_size(&exited), sizeof(uint32_t), compare_uids);

    for(int i = 0; i < vec_size(&exited); i++) {
        const char *arg = region_event_arg(name);
        E_Entity_Notify(EVENT_EXITED_REGION, vec_AT(&exited, i), (void*)arg, ES_ENGINE);
    }
    vec_entity_destroy(&exited);

    region_update_intersecting(key, &kh_value(s_regions, k), REMOVE);
    kh_destroy(uid, kh_val(s_regions, k).curr_ents);
    kh_destroy(uid, kh_val(s_regions, k).prev_ents);
    kh_destroy(uid, kh_val(s_regions, k).aura_ents);
    kh_del(region, s_regions, k);

    k = kh_get(name, s_dirty, name);
    if(k != kh_end(s_dirty)) {
        kh_del(name, s_dirty, k);
    }

    PF_FREE(key);
}

bool G_Region_SetPos(const char *name, vec2_t pos)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    const char *key = kh_key(s_regions, k);
    struct region *reg = &kh_value(s_regions, k);

    vec2_t delta;
    PFM_Vec2_Sub(&reg->pos, &pos, &delta);
    if(PFM_Vec2_Len(&delta) <= EPSILON)
        return true;

    region_update_intersecting(key, reg, REMOVE);
    reg->pos = pos;
    region_update_intersecting(key, reg, ADD);

    region_update_ents(key, reg);
    return true;
}

bool G_Region_GetPos(const char *name, vec2_t *out)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    *out = kh_value(s_regions, k).pos;
    return true;
}

bool G_Region_SetHighlight(const char *name, const struct bonus_highlight *hl)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    kh_value(s_regions, k).highlight = *hl;
    return true;
}

bool G_Region_SetAura(const char *name, const struct region_aura *aura)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    struct region *reg = &kh_value(s_regions, k);
    uint32_t member;

    /* Swapping one aura for another must not leave the old one behind. */
    kh_foreach_key(reg->aura_ents, member, {
        region_aura_drop(reg, member);
    });
    kh_clear(uid, reg->aura_ents);

    reg->aura = *aura;
    reg->aura.active = true;
    region_aura_reconcile(reg);
    return true;
}

bool G_Region_ClearAura(const char *name)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    struct region *reg = &kh_value(s_regions, k);
    uint32_t member;

    kh_foreach_key(reg->aura_ents, member, {
        region_aura_drop(reg, member);
    });
    kh_clear(uid, reg->aura_ents);
    reg->aura = (struct region_aura){0};
    return true;
}

bool G_Region_SetFollow(const char *name, uint32_t uid)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    kh_value(s_regions, k).follows = uid;
    return true;
}

bool G_Region_SetShown(const char *name, bool on)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    kh_value(s_regions, k).shown = on;
    return true;
}

bool G_Region_GetShown(const char *name, bool *out)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    *out = kh_value(s_regions, k).shown;
    return true;
}

int G_Region_GetNumEnts(const char *name)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return 0;
    return kh_size(kh_value(s_regions, k).curr_ents);
}

int G_Region_GetEnts(const char *name, size_t maxout, uint32_t ents[])
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return 0;

    const struct region *reg = &kh_value(s_regions, k);
    size_t ret = 0;

    uint32_t ent;
    kh_foreach_key(reg->curr_ents, ent, {

        if(!G_EntityExists(ent))
            continue;
        if(ret == maxout)
            return ret;
        ents[ret++] = ent;
    });
    return ret;
}

bool G_Region_ContainsEnt(const char *name, uint32_t uid)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    const struct region *reg = &kh_value(s_regions, k);
    return (kh_get(uid, reg->curr_ents, uid) != kh_end(reg->curr_ents));
}

void G_Region_RemoveRef(uint32_t uid, vec2_t oldpos)
{
    if(s_loading)
        return;
    regions_forget_ent(uid);
}

void G_Region_LoadEnd(void)
{
    s_loading = false;
}

void G_Region_AddRef(uint32_t uid, vec2_t newpos)
{
    if(s_loading)
        return;
    regions_add_ent(uid, newpos);
}

void G_Region_MoveRef(uint32_t uid, vec2_t oldpos, vec2_t newpos)
{
    if(s_loading)
        return;
    regions_move_ent(uid, oldpos, newpos);
}

void G_Region_RemoveEnt(uint32_t uid)
{
    if(s_loading)
        return;
    regions_forget_ent(uid);
}

void G_Region_SetRender(bool on)
{
    s_render = on;
}

bool G_Region_GetRender(void)
{
    return s_render;
}

void G_Region_Update(void)
{
    PERF_ENTER();
    regions_update_followers();

    vec_str_t changed;
    vec_str_init(&changed);

    /* By name, as the table's buckets follow what earlier sessions grew it to */
    vec_str_t dirty;
    vec_str_init(&dirty);
    for(khiter_t k = kh_begin(s_dirty); k != kh_end(s_dirty); k++) {
        if(!kh_exist(s_dirty, k))
            continue;
        vec_str_push(&dirty, kh_key(s_dirty, k));
    }
    qsort(dirty.array, vec_size(&dirty), sizeof(const char*), compare_names);

    for(int i = 0; i < vec_size(&dirty); i++) {

        const char *key = vec_AT(&dirty, i);
        khiter_t l = kh_get(region, s_regions, key);
        assert(l != kh_end(s_regions));

        struct region *reg = &kh_value(s_regions, l);
        if(region_notify_changed(key, reg)) {
            /* A script may remove the region as it is told: the name is kept apart */
            vec_str_push(&changed, region_event_arg(key));
        }
    }
    kh_clear(name, s_dirty);
    vec_str_destroy(&dirty);

    /* The scripts are told of all the frame's changes in one go */
    if(vec_size(&changed) > 0) {
        S_Region_NotifyContentsChangedAll(changed.array, vec_size(&changed));
    }
    vec_str_destroy(&changed);
    PERF_RETURN_VOID();
}
   
bool G_Region_GetRadius(const char *name, float *out)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    if(kh_value(s_regions, k).type != REGION_CIRCLE)
        return false;

    *out = kh_value(s_regions, k).radius;
    return true;
}

bool G_Region_GetXLen(const char *name, float *out)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    if(kh_value(s_regions, k).type != REGION_RECTANGLE)
        return false;

    *out = kh_value(s_regions, k).xlen;
    return true;
}

bool G_Region_GetZLen(const char *name, float *out)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    if(kh_value(s_regions, k).type != REGION_RECTANGLE)
        return false;

    *out = kh_value(s_regions, k).zlen;
    return true;
}

bool G_Region_ExploreFog(const char *name, int faction_id)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    const struct region *reg = &kh_value(s_regions, k);
    switch(reg->type) {
    case REGION_RECTANGLE:
        G_Fog_ExploreRectangle(reg->pos, faction_id, reg->xlen/2.0f, reg->zlen/2.0f);
        break;
    case REGION_CIRCLE:
        G_Fog_ExploreCircle(reg->pos, faction_id, reg->radius);
        break;
    default:
        assert(0);
        break;
    }
    return true;
}

bool G_Region_Explored(const char *name, uint16_t player_mask, bool *out)
{
    khiter_t k = kh_get(region, s_regions, name);
    if(k == kh_end(s_regions))
        return false;

    const struct region *reg = &kh_value(s_regions, k);
    switch(reg->type) {
    case REGION_CIRCLE:
        *out = G_Fog_CircleExplored(player_mask, reg->pos, reg->radius);
        break;
    case REGION_RECTANGLE:
        *out = G_Fog_RectExplored(player_mask, reg->pos, reg->xlen/2.0f, reg->zlen/2.0f);
        break;
    default:
        assert(0);
        break;
    }
    return true;
}

bool G_Region_SaveState(struct SDL_RWops *stream)
{
    struct attr render = (struct attr){
        .type = TYPE_BOOL,
        .val.as_bool = s_render
    };
    CHK_TRUE_RET(Attr_Write(stream, &render, "render"));

    struct attr num_regions = (struct attr){
        .type = TYPE_INT,
        .val.as_int = s_regions ? kh_size(s_regions) : 0
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_regions, "num_regions"));

    Sched_TryYield();

    if(!s_regions)
        return true;

    const char *name;
    struct region curr;

    kh_foreach(s_regions, name, curr, {
    
        struct attr reg_name = (struct attr){ .type = TYPE_STRING, };
        pf_strlcpy(reg_name.val.as_string, name, sizeof(reg_name.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &reg_name, "reg_name"));

        struct attr shown = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr.shown
        };
        CHK_TRUE_RET(Attr_Write(stream, &shown, "shown"));

        struct attr pos = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = curr.pos
        };
        CHK_TRUE_RET(Attr_Write(stream, &pos, "pos"));

        struct attr type = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.type
        };
        CHK_TRUE_RET(Attr_Write(stream, &type, "type"));

        switch(curr.type) {
        case REGION_CIRCLE: {

            struct attr radius = (struct attr){
                .type = TYPE_FLOAT,
                .val.as_float = curr.radius
            };
            CHK_TRUE_RET(Attr_Write(stream, &radius, "radius"));
            break;
        }
        case REGION_RECTANGLE: {

            struct attr dims = (struct attr){
                .type = TYPE_VEC2,
                .val.as_vec2 = (vec2_t){curr.xlen, curr.zlen}
            };
            CHK_TRUE_RET(Attr_Write(stream, &dims, "dims"));
            break;
        }
        default: assert(0);
        }

        struct attr follows = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.follows
        };
        CHK_TRUE_RET(Attr_Write(stream, &follows, "follows"));

        struct attr aura_active = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr.aura.active
        };
        CHK_TRUE_RET(Attr_Write(stream, &aura_active, "aura_active"));

        if(curr.aura.active) {

            struct attr aura_owner = (struct attr){
                .type = TYPE_INT,
                .val.as_int = curr.aura.owner
            };
            CHK_TRUE_RET(Attr_Write(stream, &aura_owner, "aura_owner"));

            struct attr aura_kind = (struct attr){
                .type = TYPE_INT,
                .val.as_int = curr.aura.kind
            };
            CHK_TRUE_RET(Attr_Write(stream, &aura_kind, "aura_kind"));

            struct attr aura_amount = (struct attr){
                .type = TYPE_FLOAT,
                .val.as_float = curr.aura.amount
            };
            CHK_TRUE_RET(Attr_Write(stream, &aura_amount, "aura_amount"));

            struct attr aura_percent = (struct attr){
                .type = TYPE_BOOL,
                .val.as_bool = curr.aura.percent
            };
            CHK_TRUE_RET(Attr_Write(stream, &aura_percent, "aura_percent"));

            struct attr aura_tag = (struct attr){ .type = TYPE_STRING };
            pf_strlcpy(aura_tag.val.as_string, curr.aura.tag, sizeof(aura_tag.val.as_string));
            CHK_TRUE_RET(Attr_Write(stream, &aura_tag, "aura_tag"));
        }

        struct attr num_curr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = kh_size(curr.curr_ents)
        };
        CHK_TRUE_RET(Attr_Write(stream, &num_curr, "num_curr"));

        uint32_t member;
        kh_foreach_key(curr.curr_ents, member, {

            struct attr ent = (struct attr){
                .type = TYPE_INT,
                .val.as_int = member
            };
            CHK_TRUE_RET(Attr_Write(stream, &ent, "curr_ent"));
        });

        struct attr num_prev = (struct attr){
            .type = TYPE_INT,
            .val.as_int = kh_size(curr.prev_ents)
        };
        CHK_TRUE_RET(Attr_Write(stream, &num_prev, "num_prev"));

        kh_foreach_key(curr.prev_ents, member, {

            struct attr ent = (struct attr){
                .type = TYPE_INT,
                .val.as_int = member
            };
            CHK_TRUE_RET(Attr_Write(stream, &ent, "prev_ent"));
        });

        Sched_TryYield();
    });

    struct attr num_dirty = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_dirty)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_dirty, "num_dirty"));

    Sched_TryYield();

    for(khiter_t k = kh_begin(s_dirty); k != kh_end(s_dirty); k++) {

        if(!kh_exist(s_dirty, k))
            continue;

        struct attr reg_name = (struct attr){ .type = TYPE_STRING, };
        const char *name = kh_key(s_dirty, k);

        pf_strlcpy(reg_name.val.as_string, name, sizeof(reg_name.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &reg_name, "reg_name"));

        Sched_TryYield();
    }

    /* Who carries each region's aura: those a loaded session would give it to afresh have it already */
    struct attr num_aura_regions = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_regions)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_aura_regions, "num_aura_regions"));

    const char *key;
    struct region *reg;
    kh_foreach_val_ptr(s_regions, key, reg, {

        struct attr reg_name = (struct attr){ .type = TYPE_STRING, };
        pf_strlcpy(reg_name.val.as_string, key, sizeof(reg_name.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &reg_name, "reg_name"));

        struct attr num_aura = (struct attr){
            .type = TYPE_INT,
            .val.as_int = reg->aura_ents ? kh_size(reg->aura_ents) : 0
        };
        CHK_TRUE_RET(Attr_Write(stream, &num_aura, "num_aura"));
        if(!reg->aura_ents)
            continue;

        uint32_t member;
        kh_foreach_key(reg->aura_ents, member, {
            struct attr aura_ent = (struct attr){
                .type = TYPE_INT,
                .val.as_int = member
            };
            CHK_TRUE_RET(Attr_Write(stream, &aura_ent, "aura_ent"));
        });
        Sched_TryYield();
    });

    return true;
}

static uint64_t members_hash(khash_t(uid) *members, size_t *count)
{
    vec_entity_t sorted;
    vec_entity_init(&sorted);
    uint32_t uid;
    kh_foreach_key(members, uid, {
        vec_entity_push(&sorted, uid);
    });
    if(vec_size(&sorted) > 1) {
        qsort(sorted.array, vec_size(&sorted), sizeof(uint32_t), compare_uids);
    }
    uint64_t h = H64_SEED;
    for(int i = 0; i < vec_size(&sorted); i++) {
        h = h64_mix(h, vec_AT(&sorted, i));
    }
    *count = vec_size(&sorted);
    vec_entity_destroy(&sorted);
    return h64_final(h);
}

uint64_t G_Region_DetHash(const char *dump)
{
    if(!s_regions)
        return 0;

    vec_str_t names;
    vec_str_init(&names);
    const char *key;
    kh_foreach_key(s_regions, key, {
        vec_str_push(&names, key);
    });
    qsort(names.array, vec_size(&names), sizeof(const char*), compare_names);

    uint64_t h = H64_SEED;
    for(int i = 0; i < vec_size(&names); i++) {
        const char *name = vec_AT(&names, i);
        struct region *reg = &kh_value(s_regions, kh_get(region, s_regions, name));
        size_t ncurr, nprev, naura = 0;
        uint64_t curr = members_hash(reg->curr_ents, &ncurr);
        uint64_t prev = members_hash(reg->prev_ents, &nprev);
        uint64_t aura = reg->aura_ents ? members_hash(reg->aura_ents, &naura) : 0;
        bool dirty = kh_get(name, s_dirty, name) != kh_end(s_dirty);
        h = h64_mix_str(h, name);
        h = h64_mix(h64_mix(h64_mix(h, curr), prev), aura);
        h = h64_mix(h, dirty);
        if(dump) {
            printf("%s %s curr %zu %016llx prev %zu %016llx aura %zu dirty %d\n", dump, name,
                ncurr, (unsigned long long)curr, nprev, (unsigned long long)prev, naura, dirty);
        }
    }
    h = h64_mix(h, vec_size(&names));
    vec_str_destroy(&names);
    return h64_final(h);
}

bool G_Region_LoadState(struct SDL_RWops *stream)
{
    struct attr attr;
    s_loading = true;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_BOOL);
    s_render = attr.val.as_bool;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_regions = attr.val.as_int;
    Sched_TryYield();

    for(int i = 0; i < num_regions; i++) {

        struct attr name;
        CHK_TRUE_RET(Attr_Parse(stream, &name, true));
        CHK_TRUE_RET(name.type == TYPE_STRING);

        struct attr shown;
        CHK_TRUE_RET(Attr_Parse(stream, &shown, true));
        CHK_TRUE_RET(shown.type == TYPE_BOOL);

        struct attr pos;
        CHK_TRUE_RET(Attr_Parse(stream, &pos, true));
        CHK_TRUE_RET(pos.type == TYPE_VEC2);

        struct attr type;
        CHK_TRUE_RET(Attr_Parse(stream, &type, true));
        CHK_TRUE_RET(type.type == TYPE_INT);
        CHK_TRUE_RET(type.val.as_int == REGION_CIRCLE || type.val.as_int == REGION_RECTANGLE);

        switch(type.val.as_int) {
        case REGION_CIRCLE: {

            struct attr radius;
            CHK_TRUE_RET(Attr_Parse(stream, &radius, true));
            CHK_TRUE_RET(radius.type == TYPE_FLOAT);

            CHK_TRUE_RET(G_Region_AddCircle(name.val.as_string, pos.val.as_vec2, radius.val.as_float));
            break;
        }
        case REGION_RECTANGLE: {

            struct attr dims;
            CHK_TRUE_RET(Attr_Parse(stream, &dims, true));
            CHK_TRUE_RET(dims.type == TYPE_VEC2);

            CHK_TRUE_RET(G_Region_AddRectangle(name.val.as_string, pos.val.as_vec2, 
                dims.val.as_vec2.x, dims.val.as_vec2.z));
            break;
        }
        default: assert(0);
        }

        khiter_t k = kh_get(region, s_regions, name.val.as_string);
        assert(k != kh_end(s_regions));
        struct region *reg = &kh_value(s_regions, k);
        reg->shown = shown.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        reg->follows = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);

        if(attr.val.as_bool) {

            reg->aura.active = true;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            reg->aura.owner = attr.val.as_int;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            reg->aura.kind = attr.val.as_int;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_FLOAT);
            reg->aura.amount = attr.val.as_float;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_BOOL);
            reg->aura.percent = attr.val.as_bool;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_STRING);
            pf_strlcpy(reg->aura.tag, attr.val.as_string, sizeof(reg->aura.tag));
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_curr = attr.val.as_int;

        for(int j = 0; j < num_curr; j++) {

            struct attr curr;
            CHK_TRUE_RET(Attr_Parse(stream, &curr, true));
            CHK_TRUE_RET(curr.type == TYPE_INT);
            kh_put(uid, reg->curr_ents, curr.val.as_int, &(int){0});
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_prev = attr.val.as_int;

        for(int j = 0; j < num_prev; j++) {

            struct attr curr;
            CHK_TRUE_RET(Attr_Parse(stream, &curr, true));
            CHK_TRUE_RET(curr.type == TYPE_INT);
            kh_put(uid, reg->prev_ents, curr.val.as_int, &(int){0});
        }
        Sched_TryYield();
    }

    /* The regions the load itself dirtied were not, but for those the save lists */
    kh_clear(name, s_dirty);

    /* A session saved with no regions ends here */
    if(!Attr_NextKeyIs(stream, "num_dirty"))
        return true;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_dirty = attr.val.as_int;

    for(int i = 0; i < num_dirty; i++) {

        struct attr name;
        CHK_TRUE_RET(Attr_Parse(stream, &name, true));
        CHK_TRUE_RET(name.type == TYPE_STRING);

        khiter_t k = kh_get(region, s_regions, name.val.as_string);
        CHK_TRUE_RET(k != kh_end(s_regions));

        const char *key = kh_key(s_regions, k);
        kh_put(name, s_dirty, key, &(int){0});
        Sched_TryYield();
    }

    /* Saves made before the auras' carriers were kept end here */
    if(!Attr_NextKeyIs(stream, "num_aura_regions"))
        return true;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_aura_regions = attr.val.as_int;

    for(int i = 0; i < num_aura_regions; i++) {

        struct attr name;
        CHK_TRUE_RET(Attr_Parse(stream, &name, true));
        CHK_TRUE_RET(name.type == TYPE_STRING);
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_aura = attr.val.as_int;

        khiter_t k = kh_get(region, s_regions, name.val.as_string);
        CHK_TRUE_RET(k != kh_end(s_regions));
        struct region *reg = &kh_val(s_regions, k);

        for(int j = 0; j < num_aura; j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            if(reg->aura_ents) {
                kh_put(uid, reg->aura_ents, attr.val.as_int, &(int){0});
            }
        }
        Sched_TryYield();
    }
    return true;
}

