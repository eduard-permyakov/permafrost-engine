/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2017-2023 Eduard Permyakov 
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

#define MEM_FILE_SYS MEM_SYS_ENTITY
#define MEM_FILE_SUB 0

#include "entity.h" 
#include "sched/public/sched.h"
#include "sched/public/task.h"
#include "event/public/event.h"
#include "main.h"
#include "input.h"
#include "camera/public/camera.h"
#include "asset/public/asset_load.h"
#include "render/public/render.h"
#include "render/public/render_ctrl.h"
#include "nav/public/nav.h"
#include "game/public/game.h"
#include "anim/public/anim.h"
#include "lib/public/mpool.h"
#include "lib/public/pf_string.h"
#include "lib/public/string_intern.h"
#include "lib/public/hash64.h"

#include <assert.h>
#include <stdio.h>

#include "perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_ENTITY, 0)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_ENTITY, 0)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_ENTITY, 0)


#define EPSILON     (1.0/1024)
/* A screen position that nothing drawn about it shows at */
#define OFFSCREEN   (-1048576.0f)
/* Uids up to this many have their transforms kept by uid as well */
#define MAX_TRANS_BY_UID (1u << 24)
#define MIN(a, b)   ((a) < (b) ? (a) : (b))
#define MAX(a, b)   ((a) > (b) ? (a) : (b))

KHASH_SET_INIT_INT(uid)
KHASH_MAP_INIT_STR(ents, kh_uid_t)

struct taglist{
    uint64_t ntags;
    const char *tags[MAX_TAGS];
};

struct dis_arg{
    uint32_t uid;
    const struct map *map;
    void (*on_finish)(void*);
    void *arg;
    /* The entity as it was when it began to disappear */
    uint32_t start;
    vec3_t start_pos;
    int faction_id;
    uint32_t flags;
    struct obb obb;
};

struct iconlist{
    size_t      nicons;
    const char *icons[MAX_ICONS]; 
};

MPOOL_TYPE(taglist, struct taglist)
MPOOL_PROTOTYPES(static, taglist, struct taglist)
MPOOL_IMPL(static, taglist, struct taglist)

KHASH_MAP_INIT_INT(tags, struct taglist)
KHASH_MAP_INIT_INT(icons, struct iconlist)
/* A stale memo keeps its slot: movers dirty theirs every frame, and a
 * delete then put churns the table. */
struct matrix_memo{
    mat4x4_t m;
    bool     valid;
};

KHASH_MAP_INIT_UID(matrix, struct matrix_memo)
KHASH_MAP_INIT_UID(obb, struct obb)
KHASH_MAP_INIT_UID(radius, float)
__KHASH_IMPL(trans, extern, khint32_t, struct transform, 1, kh_int_hash_func, kh_int_hash_equal)
KHASH_COPY_DIRTY(trans, static, khint32_t, struct transform)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static uint32_t          s_next_uid = 0;
static khash_t(stridx)  *s_stridx;
static mp_strbuff_t      s_stringpool;

static kh_ents_t        *s_tag_ent_map;
static kh_tags_t        *s_ent_tag_map;
static kh_trans_t       *s_ent_trans_map;
/* Change counter of the transforms, moved by every write to them */
static uint64_t          s_trans_gen;
/* The transform table's buckets written, for its copies kept up to date */
static struct kh_dirty   s_trans_dirty;
/* The transforms again, by uid, for the many that read them: one look in
 * place of a probe. Set when there was no room for them, from when the table
 * is read for every uid */
static struct transform *s_trans_by_uid;
static size_t            s_trans_by_uid_cap;
static bool              s_trans_by_uid_off;
static kh_icons_t       *s_ent_icons_map;
/* Lazily-built model matrices, invalidated by removing the entry whenever the
 * position, rotation or scale changes; culling and both draw lists rebuilt
 * the same matrix several times per visible entity per frame.
 */
static khash_t(matrix)  *s_ent_matrix_cache;
/* Memo of the current-pose OBBs where the entities are simulated, cleared
 * as the animation poses step each tick; projectile sweeps and the UI rebuild
 * the same OBB several times per entity per tick.
 */
static khash_t(obb)     *s_ent_obb_cache;
/* The unscaled radius of each entity's box over all of its poses, taken once:
 * a walk over every frame of every clip.
 */
static khash_t(radius)  *s_ent_pose_radius;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

/* The per-tag sets of uids are held by value in the tag table, which does not free them */
static void tag_sets_free(void)
{
    kh_uid_t *set;
    kh_foreach_ptr(s_tag_ent_map, set, {
        PF_FREE(set->keys);
        PF_FREE(set->flags);
    });
}

static int compare_uids(const void *a, const void *b)
{
    uint32_t ua = *(const uint32_t*)a;
    uint32_t ub = *(const uint32_t*)b;
    return (ua > ub) - (ua < ub);
}

static void trans_by_uid_free(void)
{
    PF_FREE(s_trans_by_uid);
    s_trans_by_uid = NULL;
    s_trans_by_uid_cap = 0;
}

/* Keeps by uid the transform of the table's bucket k */
static void trans_by_uid_set(uint32_t uid, khiter_t k)
{
    if(uid >= s_trans_by_uid_cap) {
        if(uid >= MAX_TRANS_BY_UID || s_trans_by_uid_off)
            return;
        size_t cap = MAX(MAX((size_t)uid + 1, s_trans_by_uid_cap * 2), (size_t)4096);
        cap = MIN(cap, (size_t)MAX_TRANS_BY_UID);
        struct transform *arr = PF_REALLOC(s_trans_by_uid, cap * sizeof(struct transform));
        /* An entry left out could not be told from one never set */
        if(!arr) {
            trans_by_uid_free();
            s_trans_by_uid_off = true;
            return;
        }
        memset(arr + s_trans_by_uid_cap, 0, (cap - s_trans_by_uid_cap) * sizeof(struct transform));
        s_trans_by_uid = arr;
        s_trans_by_uid_cap = cap;
    }
    s_trans_by_uid[uid] = kh_value(s_ent_trans_map, k);
}

static struct taglist *entity_taglist(uint32_t uid)
{
    khiter_t k = kh_get(tags, s_ent_tag_map, uid);
    if(k == kh_end(s_ent_tag_map)) {
        int status;
        k = kh_put(tags, s_ent_tag_map, uid, &status);
        if(status == -1)
            return NULL;
        kh_value(s_ent_tag_map, k).ntags = 0;
    }
    return &kh_value(s_ent_tag_map, k);
}

static bool tag_add_entity(const char *tag, uint32_t uid)
{
    const char *str = si_intern(tag, &s_stringpool, s_stridx);
    if(!str)
        return false;

    khiter_t k = kh_get(ents, s_tag_ent_map, str);
    if(k == kh_end(s_tag_ent_map)) {
        int status;
        k = kh_put(ents, s_tag_ent_map, str, &status);
        if(status == -1)
            return false;
        memset(&kh_value(s_tag_ent_map, k), 0, sizeof(kh_uid_t));
    }

    int status;
    kh_uid_t *set = &kh_value(s_tag_ent_map, k);
    kh_put(uid, set, uid, &status);
    return (status != -1);
}

static void tag_remove_entity(const char *tag, uint32_t uid)
{
    const char *str = si_intern(tag, &s_stringpool, s_stridx);
    if(!str)
        return;

    khiter_t k = kh_get(ents, s_tag_ent_map, str);
    if(k == kh_end(s_tag_ent_map))
        return;

    kh_uid_t *set = &kh_value(s_tag_ent_map, k);

    khiter_t iter = kh_get(uid, set, uid);
    if(iter != kh_end(set)) {
        kh_del(uid, set, iter);
    }
}

static struct iconlist *entity_iconlist(uint32_t uid)
{
    khiter_t k = kh_get(icons, s_ent_icons_map, uid);
    if(k == kh_end(s_ent_icons_map)) {
        int status;
        k = kh_put(icons, s_ent_icons_map, uid, &status);
        if(status == -1)
            return NULL;
        kh_value(s_ent_icons_map, k).nicons = 0;
    }
    return &kh_value(s_ent_icons_map, k);
}

static struct result ping_task(void *arg)
{
    uint32_t uid = (uintptr_t)arg;
    if(!G_EntityExists(uid))
        return NULL_RESULT;

    /* Cache all the params - the entity can die on us */
    vec2_t pos = G_Pos_GetXZ(uid);
    float radius = G_GetSelectionRadius(uid);
    const float width = 0.4f;
    vec3_t color = (vec3_t){1.0f, 1.0f, 0.0f};
    uint32_t flags = G_FlagsGet(uid);

    struct obb obb;
    Entity_CurrentOBB(uid, &obb, false);

    uint32_t elapsed = 0;
    uint32_t start = Input_Ticks();
    int source;

    while(elapsed < 1200) {
        Task_AwaitEvent(EVENT_RENDER_3D_POST, &source);

        uint32_t curr = Input_Ticks();
        elapsed = curr - start;

        if((elapsed / 400) == 1)
            continue;

        if(!G_EntityExists(uid))
            break;

        pos = G_Pos_GetXZ(uid);
        if(flags & ENTITY_FLAG_BUILDING) {

            R_PushCmd((struct rcmd){
                .func = R_GL_DrawSelectionRectangle,
                .nargs = 4,
                .args = {
                    R_PushArg(&obb, sizeof(obb)),
                    R_PushArg(&width, sizeof(width)),
                    R_PushArg(&color, sizeof(color)),
                    (void*)G_GetPrevTickMap(),
                },
            });
        }else{

            R_PushCmd((struct rcmd){
                .func = R_GL_DrawSelectionCircle,
                .nargs = 5,
                .args = {
                    R_PushArg(&pos, sizeof(pos)),
                    R_PushArg(&radius, sizeof(radius)),
                    R_PushArg(&width, sizeof(width)),
                    R_PushArg(&color, sizeof(color)),
                    (void*)G_GetPrevTickMap(),
                },
            });
        }
    }

    /* Ensure render thread is no longer touching our stack */
    Task_AwaitEvent(EVENT_UPDATE_START, &source);
    return NULL_RESULT;
}

/* The shake of a disappearing entity in its 'period'th quarter second, drawn
 * from no random stream so that the position it sets is the same every run
 */
static vec2_t disappear_shake(uint32_t uid, uint32_t period)
{
    uint64_t h = h64_final(h64_mix(h64_mix(H64_SEED, uid), period));
    return (vec2_t){
        (h & 0xffff) / 65535.0f * 2.5f,
        ((h >> 16) & 0xffff) / 65535.0f * 2.5f,
    };
}

static struct result disappear_task(void *arg)
{
    struct dis_arg darg = *(struct dis_arg*)arg;
    PF_FREE(arg);

    vec3_t start_pos = darg.start_pos;
    int height = darg.obb.half_lengths[1] * 2.0f;

    vec2_t curr_shift = (vec2_t){0, 0};
    vec2_t prev_shift = (vec2_t){0, 0};

    const float duration = 2500.0f;
    uint32_t elapsed = 0;
    uint32_t start = darg.start;

    while(elapsed < duration) {
    
        Task_AwaitEvent(EVENT_60HZ_TICK, &(int){0});
        uint32_t curr = G_ClockTicks();

        /* The entity can theoretically be forecefully removed during the 
         * disappearing animation. Make sure we don't crap out if this happens
         */
        if(!G_EntityExists(darg.uid)) {
            if(darg.map) {
                M_NavBlockersDecrefOBB(darg.map, darg.faction_id, darg.flags, &darg.obb);
            }
            return NULL_RESULT;
        }

        uint32_t prev_long = elapsed / 250;
        uint32_t curr_long =  (curr - start) / 250;
        elapsed = curr - start;

        /* Add a slight shake */
        if(curr_long != prev_long) {
            prev_shift = curr_shift;
            curr_shift = disappear_shake(darg.uid, curr_long);
        }

        float pc = (elapsed - (prev_long * 250)) / 250;
        vec3_t curr_pos = (vec3_t){
            start_pos.x + (curr_shift.x * pc + prev_shift.x * (1.0f - pc)) / 2.0f, 
            start_pos.y - (elapsed / duration) * height,
            start_pos.z + (curr_shift.y * pc + prev_shift.y * (1.0f - pc)) / 2.0f,
        };
        G_Pos_Set(darg.uid, curr_pos);
    }

    if(darg.map) {
        M_NavBlockersDecrefOBB(darg.map, darg.faction_id, darg.flags, &darg.obb);
    }

    if(darg.on_finish) {
        darg.on_finish(darg.arg);
    }
    return NULL_RESULT;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void Entity_ModelMatrix(uint32_t uid, mat4x4_t *out)
{
    ASSERT_IN_MAIN_THREAD();

    khiter_t k = kh_get(matrix, s_ent_matrix_cache, uid);
    if(k != kh_end(s_ent_matrix_cache) && kh_value(s_ent_matrix_cache, k).valid) {
        *out = kh_value(s_ent_matrix_cache, k).m;
        return;
    }

    vec3_t pos = G_Pos_Get(uid);
    vec3_t scale = Entity_GetScale(uid);
    quat_t rot = Entity_GetRot(uid);

    Entity_ModelMatrixFrom(pos, rot, scale, out);

    if(k == kh_end(s_ent_matrix_cache)) {
        int status;
        k = kh_put(matrix, s_ent_matrix_cache, uid, &status);
        assert(status != -1);
    }
    kh_value(s_ent_matrix_cache, k) = (struct matrix_memo){*out, true};
}

void Entity_DirtyModelMatrix(uint32_t uid)
{
    khiter_t k = kh_get(matrix, s_ent_matrix_cache, uid);
    if(k != kh_end(s_ent_matrix_cache)) {
        kh_value(s_ent_matrix_cache, k).valid = false;
    }
    k = kh_get(obb, s_ent_obb_cache, uid);
    if(k != kh_end(s_ent_obb_cache)) {
        kh_del(obb, s_ent_obb_cache, k);
    }
}

void Entity_DirtyOBB(uint32_t uid)
{
    khiter_t k = kh_get(obb, s_ent_obb_cache, uid);
    if(k != kh_end(s_ent_obb_cache)) {
        kh_del(obb, s_ent_obb_cache, k);
    }
}

void Entity_ClearOBBCache(void)
{
    kh_clear(obb, s_ent_obb_cache);
}

uint32_t Entity_NewUID(void)
{
    return s_next_uid++;
}

uint32_t Entity_PeekNextUID(void)
{
    return s_next_uid;
}

void Entity_SetNextUID(uint32_t uid)
{
    s_next_uid = uid;
}

void Entity_CurrentOBB(uint32_t uid, struct obb *out, bool identity)
{
    if(!identity) {
        khiter_t k = kh_get(obb, s_ent_obb_cache, uid);
        if(k != kh_end(s_ent_obb_cache)) {
            *out = kh_value(s_ent_obb_cache, k);
            return;
        }
    }

    const struct aabb *aabb;
    uint32_t flags = G_FlagsGet(uid);

    if((flags & ENTITY_FLAG_ANIMATED) && !identity) {
        aabb = A_GetCurrPoseAABB(uid);
    }else {
        struct entity *ent = AL_EntityGet(uid);
        aabb = &ent->identity_aabb;
    }

    mat4x4_t model;
    Entity_ModelMatrix(uid, &model);
    vec3_t scale = Entity_GetScale(uid);
    Entity_CurrentOBBFrom(aabb, model, scale, out);

    if(!identity) {
        int status;
        khiter_t k = kh_put(obb, s_ent_obb_cache, uid, &status);
        assert(status != -1);
        kh_value(s_ent_obb_cache, k) = *out;
    }
}

bool Entity_PeekOBB(uint32_t uid, struct obb *out, mat4x4_t *out_model)
{
    khiter_t k = kh_get(obb, s_ent_obb_cache, uid);
    if(k != kh_end(s_ent_obb_cache)) {
        *out = kh_value(s_ent_obb_cache, k);
        return false;
    }

    const struct aabb *aabb;
    if(G_FlagsGet(uid) & ENTITY_FLAG_ANIMATED) {
        aabb = A_GetCurrPoseAABB(uid);
    }else {
        aabb = &AL_EntityGet(uid)->identity_aabb;
    }

    k = kh_get(matrix, s_ent_matrix_cache, uid);
    if(k != kh_end(s_ent_matrix_cache) && kh_value(s_ent_matrix_cache, k).valid) {
        *out_model = kh_value(s_ent_matrix_cache, k).m;
    }else{
        Entity_ModelMatrixFrom(G_Pos_Get(uid), Entity_GetRot(uid), Entity_GetScale(uid), out_model);
    }
    Entity_CurrentOBBFrom(aabb, *out_model, Entity_GetScale(uid), out);
    return true;
}

void Entity_StoreOBB(uint32_t uid, const struct obb *obb, const mat4x4_t *model)
{
    ASSERT_IN_MAIN_THREAD();
    int status;
    khiter_t k = kh_get(matrix, s_ent_matrix_cache, uid);
    if(k == kh_end(s_ent_matrix_cache)) {
        k = kh_put(matrix, s_ent_matrix_cache, uid, &status);
        assert(status != -1);
    }
    kh_value(s_ent_matrix_cache, k) = (struct matrix_memo){*model, true};

    k = kh_put(obb, s_ent_obb_cache, uid, &status);
    assert(status != -1);
    kh_value(s_ent_obb_cache, k) = *obb;
}

void Entity_InsetOBB(uint32_t uid, float inset, struct obb *out)
{
    struct entity *ent = AL_EntityGet(uid);
    struct aabb aabb = ent->identity_aabb;
    vec3_t scale = Entity_GetScale(uid);

    /* The inset is in world units, taken before the box is scaled */
    float dx = MIN(inset / fabsf(scale.x), (aabb.x_max - aabb.x_min) / 2.0f);
    float dz = MIN(inset / fabsf(scale.z), (aabb.z_max - aabb.z_min) / 2.0f);
    aabb.x_min += dx;
    aabb.x_max -= dx;
    aabb.z_min += dz;
    aabb.z_max -= dz;

    mat4x4_t model;
    Entity_ModelMatrix(uid, &model);
    Entity_CurrentOBBFrom(&aabb, model, scale, out);
}

vec3_t Entity_CenterPos(uint32_t uid)
{
    struct obb obb;
    Entity_CurrentOBB(uid, &obb, false);
    return obb.center;
}

void Entity_RenderModelMatrix(uint32_t uid, mat4x4_t *out)
{
    vec3_t pos;
    quat_t rot;
    if(!G_RenderTransform(uid, &pos, &rot)) {
        Entity_ModelMatrix(uid, out);
        return;
    }
    Entity_ModelMatrixFrom(pos, rot, Entity_GetScale(uid), out);
}

vec3_t Entity_TopCenterPointWS(uint32_t uid)
{
    const struct entity *ent = AL_EntityGet(uid);
    const struct aabb *aabb = &ent->identity_aabb;

    vec4_t top_center_homo = (vec4_t) {
        (aabb->x_min + aabb->x_max) / 2.0f,
        aabb->y_max,
        (aabb->z_min + aabb->z_max) / 2.0f,
        1.0f
    };

    mat4x4_t model; 
    vec4_t out_ws_homo;

    Entity_RenderModelMatrix(uid, &model);
    PFM_Mat4x4_Mult4x1(&model, &top_center_homo, &out_ws_homo);

    return (vec3_t) {
        out_ws_homo.x / out_ws_homo.w,
        out_ws_homo.y / out_ws_homo.w,
        out_ws_homo.z / out_ws_homo.w,
    };
}

void Entity_FaceTowards(uint32_t uid, vec2_t point)
{
    vec2_t delta;
    vec2_t pos = G_Pos_GetXZ(uid);
    PFM_Vec2_Sub(&point, &pos, &delta);

    float radians = atan2(delta.x, delta.z);

    mat4x4_t rotmat;
    PFM_Mat4x4_MakeRotY(radians, &rotmat);

    quat_t rot;
    PFM_Quat_FromRotMat(&rotmat, &rot);
    Entity_SetRot(uid, rot);
}

void Entity_Ping(uint32_t uid)
{
    uint32_t tid = Sched_Create(1, ping_task, (void*)(uintptr_t)uid, 
        "ping_task", NULL, TASK_MAIN_THREAD_PINNED);
    Sched_RunSync(tid);
}

void Entity_ScreenMats(mat4x4_t *out_view, mat4x4_t *out_proj)
{
    const struct camera *cam = G_GetActiveCamera();
    Camera_MakeViewMat(cam, out_view);
    Camera_MakeProjMat(cam, out_proj);
}

vec2_t Entity_TopScreenPosWith(uint32_t uid, mat4x4_t *view, mat4x4_t *proj,
                               int screenw, int screenh)
{
    vec3_t pos = Entity_TopCenterPointWS(uid);
    vec4_t pos_homo = (vec4_t) { pos.x, pos.y, pos.z, 1.0f };

    vec4_t clip, tmp;
    PFM_Mat4x4_Mult4x1(view, &pos_homo, &tmp);
    PFM_Mat4x4_Mult4x1(proj, &tmp, &clip);

    /* What is behind the camera would come out mirrored, over the sky */
    if(clip.w < EPSILON)
        return (vec2_t){OFFSCREEN, OFFSCREEN};
    vec3_t ndc = (vec3_t){ clip.x / clip.w, clip.y / clip.w, clip.z / clip.w };

    float screen_x = (ndc.x + 1.0f) * screenw/2.0f;
    float screen_y = screenh - ((ndc.y + 1.0f) * screenh/2.0f);
    return (vec2_t){screen_x, screen_y};
}

vec2_t Entity_TopScreenPos(uint32_t uid, int screenw, int screenh)
{
    mat4x4_t view, proj;
    Entity_ScreenMats(&view, &proj);
    return Entity_TopScreenPosWith(uid, &view, &proj, screenw, screenh);
}

bool Entity_MaybeAdjacentFast(uint32_t a, uint32_t b, float buffer)
{
    struct obb obb_a, obb_b;
    Entity_CurrentOBB(a, &obb_a, false);
    Entity_CurrentOBB(b, &obb_b, false);

    vec2_t apos = G_Pos_GetXZ(a);
    vec2_t bpos = G_Pos_GetXZ(b);

    float alen = MAX(obb_a.half_lengths[0], obb_a.half_lengths[2]);
    float blen = MAX(obb_b.half_lengths[0], obb_b.half_lengths[2]);
    /* Take the longest possible (diagonal) distance to the edge */
    float len = (alen + blen) * sqrt(2);

    vec2_t diff;
    PFM_Vec2_Sub(&apos, &bpos, &diff);
    return (PFM_Vec2_Len(&diff) < len + buffer);
}

bool Entity_AddTag(uint32_t uid, const char *tag)
{
    struct taglist *tl = entity_taglist(uid);
    if(!tl || tl->ntags == MAX_TAGS)
        return false;
    if(Entity_HasTag(uid, tag))
        return true;
    const char *str = si_intern(tag, &s_stringpool, s_stridx);
    if(!str)
        return false;
    if(!tag_add_entity(str, uid))
        return false;
    tl->tags[tl->ntags++] = str;
    return true;
}

void Entity_RemoveTag(uint32_t uid, const char *tag)
{
    struct taglist *tl = entity_taglist(uid);
    if(!tl)
        return;
    if(!Entity_HasTag(uid, tag))
        return;
    for(int i = 0; i < tl->ntags; i++) {
        if(0 == strcmp(tl->tags[i], tag)) {
            tl->tags[i] = tl->tags[--tl->ntags];
            break;
        }
    }
    tag_remove_entity(tag, uid);
}

bool Entity_HasTag(uint32_t uid, const char *tag)
{
    khiter_t k = kh_get(ents, s_tag_ent_map, tag);
    if(k == kh_end(s_tag_ent_map))
        return false;

    kh_uid_t *set = &kh_value(s_tag_ent_map, k);
    khiter_t l = kh_get(uid, set, uid);
    return (l != kh_end(set));
}

void Entity_ClearTags(uint32_t uid)
{
    struct taglist *tl = entity_taglist(uid);
    if(!tl)
        return;
    for(int i = 0; i < tl->ntags; i++) {
        tag_remove_entity(tl->tags[i], uid);
    }
    tl->ntags = 0;
}

size_t Entity_EntsForTag(const char *tag, size_t maxout, uint32_t out[])
{
    khiter_t k = kh_get(ents, s_tag_ent_map, tag);
    if(k == kh_end(s_tag_ent_map))
        return 0;

    size_t ret = 0;
    kh_uid_t *set = &kh_value(s_tag_ent_map, k);
    for(khiter_t l = kh_begin(set); l != kh_end(set); l++) {
        if(!kh_exist(set, l))
            continue;
        if(ret == maxout)
            break;
        out[ret++] = kh_key(set, l);
    }
    qsort(out, ret, sizeof(uint32_t), compare_uids);
    return ret;
}

size_t Entity_TagsForEnt(uint32_t uid, size_t maxout, const char *out[])
{
    struct taglist *tl = entity_taglist(uid);
    if(!tl)
        return 0;
    size_t ret = MIN(tl->ntags, maxout);
    memcpy(out, tl->tags, ret * sizeof(char*));
    return ret;
}

void Entity_DisappearAnimated(uint32_t uid, const struct map *map, void (*on_finish)(void*), void *arg)
{
    /* The task may start only after we have returned, as when the session is 
     * being saved: it has a copy of its own of all it needs.
     */
    struct dis_arg *darg = PF_MALLOC(sizeof(struct dis_arg));
    if(!darg)
        goto fail_alloc;

    *darg = (struct dis_arg){
        .uid = uid,
        .map = map,
        .on_finish = on_finish,
        .arg = arg,
        .start = G_ClockTicks(),
        .start_pos = G_Pos_Get(uid),
        .faction_id = G_GetFactionID(uid),
        .flags = G_FlagsGet(uid),
    };
    Entity_CurrentOBB(uid, &darg->obb, false);
    struct dis_arg copy = *darg;

    uint32_t tid = Sched_Create(1, disappear_task, darg, "disappear_task", NULL, 
        TASK_MAIN_THREAD_PINNED | TASK_BIG_STACK);
    if(tid == NULL_TID)
        goto fail_task;

    if(map) {
        M_NavBlockersIncrefOBB(map, copy.faction_id, copy.flags, &copy.obb);
    }
    G_FlagsSet(uid, copy.flags | ENTITY_FLAG_TRANSLUCENT);
    Sched_RunSync(tid);
    return;

fail_task:
    PF_FREE(darg);
fail_alloc:
    /* It is gone at once */
    if(on_finish) {
        on_finish(arg);
    }
}

int Entity_NavLayer(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();
    float radius = G_GetSelectionRadius(uid);
    uint32_t flags = G_FlagsGet(uid);
    return Entity_NavLayerWithRadius(flags, radius);
}

int Entity_NavLayerWithRadius(uint32_t flags, float radius)
{
    bool water = !!(flags & ENTITY_FLAG_WATER);
    bool air = !!(flags & ENTITY_FLAG_AIR);
    if(radius >= 15.0f) {
        return water ? NAV_LAYER_WATER_7X7 : 
               air   ? NAV_LAYER_AIR_7X7   :
                       NAV_LAYER_GROUND_7X7;
    }else if(radius >= 10.0f) {
        return water ? NAV_LAYER_WATER_5X5 : 
               air   ? NAV_LAYER_AIR_5X5   :
                       NAV_LAYER_GROUND_5X5;
    }else if(radius >= 5.0f) {
        return water ? NAV_LAYER_WATER_3X3 : 
               air   ? NAV_LAYER_AIR_3X3   :
                       NAV_LAYER_GROUND_3X3;
    }else{
        return water ? NAV_LAYER_WATER_1X1 :
               air   ? NAV_LAYER_AIR_1X1   : 
                       NAV_LAYER_GROUND_1X1;
    }
}

bool Entity_Init(void)
{
    if(!si_init(&s_stringpool, &s_stridx, 2048))
        goto fail_strintern;

    s_tag_ent_map = kh_init(ents);
    if(!s_tag_ent_map)
        goto fail_tag_ent_map;

    s_ent_tag_map = kh_init(tags);
    if(!s_ent_tag_map)
        goto fail_ent_tag_map;

    s_ent_trans_map = kh_init(trans);
    if(!s_ent_trans_map)
        goto fail_ent_trans_map;
    kh_dirty_moved(&s_trans_dirty);

    s_ent_icons_map = kh_init(icons);
    if(!s_ent_icons_map)
        goto fail_ent_icons_map;

    s_ent_matrix_cache = kh_init(matrix);
    if(!s_ent_matrix_cache)
        goto fail_matrix_cache;

    s_ent_obb_cache = kh_init(obb);
    if(!s_ent_obb_cache)
        goto fail_obb_cache;

    s_ent_pose_radius = kh_init(radius);
    if(!s_ent_pose_radius)
        goto fail_pose_radius;

    return true;

fail_pose_radius:
    kh_destroy(obb, s_ent_obb_cache);
fail_obb_cache:
    kh_destroy(matrix, s_ent_matrix_cache);
fail_matrix_cache:
    kh_destroy(icons, s_ent_icons_map);

fail_ent_icons_map:
    kh_destroy(trans, s_ent_trans_map);
fail_ent_trans_map:
    kh_destroy(tags, s_ent_tag_map);
fail_ent_tag_map:
    kh_destroy(ents, s_tag_ent_map);
fail_tag_ent_map:
    si_shutdown(&s_stringpool, s_stridx);
fail_strintern:
    return false;
}

void Entity_Shutdown(void)
{
    kh_destroy(radius, s_ent_pose_radius);
    kh_destroy(obb, s_ent_obb_cache);
    kh_destroy(matrix, s_ent_matrix_cache);
    kh_destroy(icons, s_ent_icons_map);
    kh_destroy(trans, s_ent_trans_map);
    kh_dirty_free(&s_trans_dirty);
    trans_by_uid_free();
    s_trans_by_uid_off = false;
    kh_destroy(tags, s_ent_tag_map);
    tag_sets_free();
    kh_destroy(ents, s_tag_ent_map);
    si_shutdown(&s_stringpool, s_stridx);
}

void Entity_ClearState(void)
{
    kh_clear(radius, s_ent_pose_radius);
    kh_clear(obb, s_ent_obb_cache);
    kh_clear(matrix, s_ent_matrix_cache);
    kh_clear(icons, s_ent_icons_map);
    kh_clear(trans, s_ent_trans_map);
    kh_dirty_moved(&s_trans_dirty);
    if(s_trans_by_uid) {
        memset(s_trans_by_uid, 0, s_trans_by_uid_cap * sizeof(struct transform));
    }
    s_trans_gen++;
    kh_clear(tags, s_ent_tag_map);
    tag_sets_free();
    kh_clear(ents, s_tag_ent_map);
    si_clear(&s_stringpool, s_stridx);
    s_next_uid = 0;
}

quat_t Entity_GetRot(uint32_t uid)
{
    /* Every uid below the room kept has had its transform set, or is not asked after */
    if(uid < s_trans_by_uid_cap) {
        assert(kh_get(trans, s_ent_trans_map, uid) != kh_end(s_ent_trans_map));
        return s_trans_by_uid[uid].rotation;
    }
    khiter_t k = kh_get(trans, s_ent_trans_map, uid);
    assert(k != kh_end(s_ent_trans_map));
    return kh_value(s_ent_trans_map, k).rotation;
}

/* The movement step's rotation write: a mover has no building or resource
 * bounds, so only the transform is touched; the caller dirties the memos.
 */
void Entity_SetRotStep(uint32_t uid, quat_t rot)
{
    khiter_t k = kh_get(trans, s_ent_trans_map, uid);
    if(k == kh_end(s_ent_trans_map))
        return;
    kh_value(s_ent_trans_map, k).rotation = rot;
    kh_dirty_note(&s_trans_dirty, s_ent_trans_map->n_buckets, k);
    trans_by_uid_set(uid, k);
    s_trans_gen++;
}

void Entity_SetRot(uint32_t uid, quat_t rot)
{
    khiter_t k = kh_get(trans, s_ent_trans_map, uid);
    int rehash = 0;
    if(k == kh_end(s_ent_trans_map)) {
        int status;
        rehash = kh_dirty_rehashes(s_ent_trans_map);
        k = kh_put(trans, s_ent_trans_map, uid, &status);
        assert(status != -1);
    }
    kh_value(s_ent_trans_map, k).rotation = rot;
    kh_dirty_put(&s_trans_dirty, s_ent_trans_map->n_buckets, k, rehash);
    trans_by_uid_set(uid, k);
    s_trans_gen++;
    Entity_DirtyModelMatrix(uid);
    G_UpdateBounds(uid);
}

vec3_t Entity_GetScale(uint32_t uid)
{
    if(uid < s_trans_by_uid_cap) {
        assert(kh_get(trans, s_ent_trans_map, uid) != kh_end(s_ent_trans_map));
        return s_trans_by_uid[uid].scale;
    }
    khiter_t k = kh_get(trans, s_ent_trans_map, uid);
    assert(k != kh_end(s_ent_trans_map));
    return kh_value(s_ent_trans_map, k).scale;
}

void Entity_SetScale(uint32_t uid, vec3_t scale)
{
    khiter_t k = kh_get(trans, s_ent_trans_map, uid);
    int rehash = 0;
    if(k == kh_end(s_ent_trans_map)) {
        int status;
        rehash = kh_dirty_rehashes(s_ent_trans_map);
        k = kh_put(trans, s_ent_trans_map, uid, &status);
        assert(status != -1);
    }
    kh_value(s_ent_trans_map, k).scale = scale;
    kh_dirty_put(&s_trans_dirty, s_ent_trans_map->n_buckets, k, rehash);
    trans_by_uid_set(uid, k);
    s_trans_gen++;
    Entity_DirtyModelMatrix(uid);
    G_UpdateBounds(uid);
    G_UpdateReach(uid);
}

static float aabb_radius(const struct aabb *aabb)
{
    float x = MAX(fabsf(aabb->x_min), fabsf(aabb->x_max));
    float y = MAX(fabsf(aabb->y_min), fabsf(aabb->y_max));
    float z = MAX(fabsf(aabb->z_min), fabsf(aabb->z_max));
    return sqrtf(x * x + y * y + z * z);
}

static float entity_pose_radius(uint32_t uid)
{
    khiter_t k = kh_get(radius, s_ent_pose_radius, uid);
    if(k != kh_end(s_ent_pose_radius))
        return kh_value(s_ent_pose_radius, k);

    const struct entity *ent = AL_EntityGet(uid);
    float ret = aabb_radius(&ent->identity_aabb);
    const struct anim_data *data = ent->anim_private;
    if(data && (G_FlagsGet(uid) & ENTITY_FLAG_ANIMATED)) {
        for(int c = 0; c < A_GetNumClips(data); c++) {
        for(int f = 0; f < A_GetClipFrameCount(data, c); f++) {
            ret = MAX(ret, aabb_radius(A_GetClipFrameAABB(data, c, f)));
        }}
    }

    int status;
    k = kh_put(radius, s_ent_pose_radius, uid, &status);
    if(status != -1)
        kh_value(s_ent_pose_radius, k) = ret;
    return ret;
}

float Entity_MaxReach(uint32_t uid)
{
    vec3_t scale = {1.0f, 1.0f, 1.0f};
    khiter_t k = kh_get(trans, s_ent_trans_map, uid);
    if(k != kh_end(s_ent_trans_map))
        scale = kh_value(s_ent_trans_map, k).scale;
    float smax = MAX(fabsf(scale.x), MAX(fabsf(scale.y), fabsf(scale.z)));
    return entity_pose_radius(uid) * smax;
}

uint64_t Entity_DetHash(const char *dump)
{
    uint64_t sum = 0;
    uint32_t uid;
    struct transform trans;

    kh_foreach(s_ent_trans_map, uid, trans, {
        uint64_t h = h64_mix(H64_SEED, uid);
        h = h64_mix_quat(h, trans.rotation);
        h = h64_mix_vec3(h, trans.scale);
        sum += h64_final(h);

        if(dump) {
            printf("%s %u rot %a %a %a %a scale %a %a %a\n", dump, uid,
                trans.rotation.x, trans.rotation.y, trans.rotation.z, trans.rotation.w,
                trans.scale.x, trans.scale.y, trans.scale.z);
        }
    });
    return h64_final(h64_mix(sum, kh_size(s_ent_trans_map)));
}

void Entity_Remove(uint32_t uid)
{
    Entity_DirtyModelMatrix(uid);
    khiter_t mk = kh_get(matrix, s_ent_matrix_cache, uid);
    if(mk != kh_end(s_ent_matrix_cache)) {
        kh_del(matrix, s_ent_matrix_cache, mk);
    }

    khiter_t r = kh_get(radius, s_ent_pose_radius, uid);
    if(r != kh_end(s_ent_pose_radius)) {
        kh_del(radius, s_ent_pose_radius, r);
    }

    khiter_t k = kh_get(trans, s_ent_trans_map, uid);
    if(k != kh_end(s_ent_trans_map)) {
        kh_del(trans, s_ent_trans_map, k);
        kh_dirty_note(&s_trans_dirty, s_ent_trans_map->n_buckets, k);
        s_trans_gen++;
    }

    Entity_ClearTags(uid);
    k = kh_get(tags, s_ent_tag_map, uid);
    if(k != kh_end(s_ent_tag_map)) {
        kh_del(tags, s_ent_tag_map, k);
    }
}

khash_t(trans) *Entity_CopyTransforms(void)
{
    return kh_copy_trans(s_ent_trans_map);
}

khash_t(trans) *Entity_CopyTransformsInto(khash_t(trans) *dst)
{
    return kh_copy_into_trans(s_ent_trans_map, dst);
}

khash_t(trans) *Entity_CopyTransformsSince(khash_t(trans) *dst, struct kh_dirty_mark *mark)
{
    return kh_copy_dirty_trans(s_ent_trans_map, &s_trans_dirty, dst, mark);
}

uint64_t Entity_TransformsGen(void)
{
    return s_trans_gen;
}

quat_t Entity_GetRotFrom(khash_t(trans) *table, uint32_t uid)
{
    khiter_t k = kh_get(trans, table, uid);
    assert(k != kh_end(table));
    return kh_value(table, k).rotation;
}

vec3_t Entity_GetScaleFrom(khash_t(trans) *table, uint32_t uid)
{
    khiter_t k = kh_get(trans, table, uid);
    assert(k != kh_end(table));
    return kh_value(table, k).scale;
}

void Entity_ModelMatrixFrom(vec3_t pos, quat_t rot, vec3_t scale, mat4x4_t *out)
{
    mat4x4_t mtrans, mscale, mrot, mtmp;

    PFM_Mat4x4_MakeTrans(pos.x, pos.y, pos.z, &mtrans);
    PFM_Mat4x4_MakeScale(scale.x, scale.y, scale.z, &mscale);
    PFM_Mat4x4_RotFromQuat(&rot, &mrot);

    PFM_Mat4x4_Mult4x4(&mscale, &mrot, &mtmp);
    PFM_Mat4x4_Mult4x4(&mtrans, &mtmp, out);
}

void Entity_CurrentOBBFrom(const struct aabb *aabb, mat4x4_t model, vec3_t scale, struct obb *out)
{
    vec4_t identity_verts_homo[8] = {
        {aabb->x_min, aabb->y_min, aabb->z_min, 1.0f},
        {aabb->x_min, aabb->y_min, aabb->z_max, 1.0f},
        {aabb->x_min, aabb->y_max, aabb->z_min, 1.0f},
        {aabb->x_min, aabb->y_max, aabb->z_max, 1.0f},
        {aabb->x_max, aabb->y_min, aabb->z_min, 1.0f},
        {aabb->x_max, aabb->y_min, aabb->z_max, 1.0f},
        {aabb->x_max, aabb->y_max, aabb->z_min, 1.0f},
        {aabb->x_max, aabb->y_max, aabb->z_max, 1.0f},
    };

    vec4_t identity_center_homo = (vec4_t){
        (aabb->x_min + aabb->x_max) / 2.0f,
        (aabb->y_min + aabb->y_max) / 2.0f,
        (aabb->z_min + aabb->z_max) / 2.0f,
        1.0f
    };

    vec4_t obb_verts_homo[8];
    for(int i = 0; i < 8; i++) {
        PFM_Mat4x4_Mult4x1(&model, identity_verts_homo + i, obb_verts_homo + i);
        out->corners[i] = (vec3_t){
            obb_verts_homo[i].x / obb_verts_homo[i].w,
            obb_verts_homo[i].y / obb_verts_homo[i].w,
            obb_verts_homo[i].z / obb_verts_homo[i].w,
        };
    }

    vec4_t obb_center_homo;
    PFM_Mat4x4_Mult4x1(&model, &identity_center_homo, &obb_center_homo);
    out->center = (vec3_t){
        obb_center_homo.x / obb_center_homo.w,
        obb_center_homo.y / obb_center_homo.w,
        obb_center_homo.z / obb_center_homo.w,
    };

    out->half_lengths[0] = (aabb->x_max - aabb->x_min) / 2.0f * scale.x;
    out->half_lengths[1] = (aabb->y_max - aabb->y_min) / 2.0f * scale.y;
    out->half_lengths[2] = (aabb->z_max - aabb->z_min) / 2.0f * scale.z;

    vec3_t axis0, axis1, axis2;   
    PFM_Vec3_Sub(&out->corners[4], &out->corners[0], &axis0);
    PFM_Vec3_Sub(&out->corners[2], &out->corners[0], &axis1);
    PFM_Vec3_Sub(&out->corners[1], &out->corners[0], &axis2);

    PFM_Vec3_Normal(&axis0, &out->axes[0]);
    PFM_Vec3_Normal(&axis1, &out->axes[1]);
    PFM_Vec3_Normal(&axis2, &out->axes[2]);
}

uint64_t Entity_TypeID(uint32_t uid)
{
    return S_ScriptTypeID(uid);
}

bool Entity_SetIcons(uint32_t uid, size_t nicons, const char **icons)
{
    struct iconlist *list = entity_iconlist(uid);
    if(!list)
        return false;

    nicons = MIN(nicons, MAX_ICONS);
    list->nicons = 0;
    for(int i = 0; i < nicons; i++) {
        const char *str = si_intern(icons[i], &s_stringpool, s_stridx);
        if(!str)
            return false;
        list->icons[list->nicons++] = str;
    }
    return true;
}

size_t Entity_GetIcons(uint32_t uid, size_t maxout, const char *out[])
{
    khiter_t k = kh_get(icons, s_ent_icons_map, uid);
    if(k == kh_end(s_ent_icons_map))
        return 0;

    const struct iconlist *il = &kh_value(s_ent_icons_map, k);
    size_t ret = MIN(il->nicons, maxout);
    memcpy(out, il->icons, ret * sizeof(char*));
    return ret;
}

void Entity_ClearIcons(uint32_t uid)
{
    khiter_t k = kh_get(icons, s_ent_icons_map, uid);
    if(k != kh_end(s_ent_icons_map)) {
        kh_del(icons, s_ent_icons_map, k);
    }
}

