/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2021-2026 Eduard Permyakov 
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

#define MEM_FILE_SYS MEM_SYS_PHYS
#define MEM_FILE_SUB MEM_SUB_PHYS_PROJECTILE

#include "public/phys.h"
#include "public/collision.h"
#include "../main.h"
#include "../event/public/event.h"
#include "../sched/public/task.h"
#include "../perf/public/perf.h"
#include "../sched/public/sched.h"
#include "../entity.h"
#include "../asset/public/asset_load.h"
#include "../sprite.h"
#include "../map/public/tile.h"
#include "../game/public/game.h"
#include "../render/public/render.h"
#include "../render/public/render_ctrl.h"
#include "../lib/public/vec.h"
#include "../lib/public/stalloc.h"
#include "../lib/public/attr.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/string_intern.h"
#include "../lib/public/hash64.h"

#include <math.h>
#include <assert.h>
#include <SDL.h>

#include "../perf/public/mem.h"
#include "../lib/public/lockfree.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_PHYS, MEM_SUB_PHYS_PROJECTILE)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_PHYS, MEM_SUB_PHYS_PROJECTILE)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_PHYS, MEM_SUB_PHYS_PROJECTILE)


#define PHYS_HZ         (30)
#define UNITS_PER_METER (7.5f)
#define GRAVITY         (9.81f * UNITS_PER_METER / (PHYS_HZ * PHYS_HZ))
#define EPSILON         (1.0f/1024)
#define MIN(a, b)       ((a) < (b) ? (a) : (b))
#define MAX(a, b)       ((a) > (b) ? (a) : (b))
#define ARR_SIZE(a)     (sizeof(a)/sizeof(a[0]))
#define MAX_PROJ_TASKS  (64)

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

struct projectile{
    uint32_t                 uid;
    uint32_t                 ent_parent;
    uint32_t                 cookie;
    uint32_t                 dmg_type;
    uint32_t                 flags;
    int                      faction_id;
    void                    *render_private;
    vec3_t                   pos;
    vec3_t                   vel;
    vec3_t                   scale;
    mat4x4_t                 model;
    enum proj_desc_flags     sprite_flags;
    struct sprite_sheet_desc impact_sprite;
    vec2_t                   impact_size;
    struct sprite_sheet_desc trail_sprite;
    vec2_t                   trail_size;
    float                    trail_freq;
    int                      trail_fps;
    vec3_t                   prev_trail_pos;
};

struct proj_task_arg{
    size_t begin_idx;
    size_t end_idx;
};

struct proj_work{
    struct memstack mem;
    size_t          ntasks;
    struct future   futures[MAX_PROJ_TASKS];
    uint32_t        tids[MAX_PROJ_TASKS];
};

VEC_TYPE(proj, struct projectile)
VEC_IMPL(static inline, proj, struct projectile)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static uint32_t         s_next_uid = 0;
static vec_proj_t       s_front; /* the processed projectiles currently being rendered */
static vec_proj_t       s_back;  /* the last tick projectiles currently being processed */
static vec_proj_t       s_added;
static vec_proj_t       s_deleted;
struct proj_work        s_work;
static struct event_args s_eventargs;
/* The entities whose boxes can touch the segment being swept, complete however
 * crowded the ground is: a sweep that drops its own target lets a unit shoot
 * at it forever.
 */
static vec_entity_t     s_sweep_cands;

static khash_t(stridx) *s_stridx;
static mp_strbuff_t     s_stringpool;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static quat_t phys_velocity_dir(vec3_t vel)
{
    float yrot = atan2(vel.x, vel.z);
    float xrot = -atan2(vel.y, sqrt(pow(vel.x, 2) + pow(vel.z, 2)));

    mat4x4_t yrotmat;
    PFM_Mat4x4_MakeRotY(yrot, &yrotmat);

    mat4x4_t xrotmat;
    PFM_Mat4x4_MakeRotX(xrot, &xrotmat);

    mat4x4_t rotmat;
    PFM_Mat4x4_Mult4x4(&yrotmat, &xrotmat, &rotmat);

    quat_t rot;
    PFM_Quat_FromRotMat(&rotmat, &rot);
    return rot;
}

static bool phys_proj_equal(const struct projectile *a, const struct projectile *b)
{
    return (a->uid == b->uid);
}

static void assert_no_zero(vec_proj_t *vec)
{
    struct projectile proj = (struct projectile){ .uid = 0 };
    int idx = vec_proj_indexof(vec, proj, phys_proj_equal);
    assert(idx == -1);
}

static void phys_proj_update(struct projectile *proj)
{
    vec3_t accel = (vec3_t){0.0f, -GRAVITY, 0.0f};
    PFM_Vec3_Add(&proj->vel, &accel, &proj->vel);
    PFM_Vec3_Add(&proj->pos, &proj->vel, &proj->pos);

    mat4x4_t trans, scale, rot, tmp;
    quat_t qrot = phys_velocity_dir(proj->vel);

    PFM_Mat4x4_MakeTrans(proj->pos.x, proj->pos.y, proj->pos.z, &trans);
    PFM_Mat4x4_MakeScale(proj->scale.x, proj->scale.y, proj->scale.z, &scale);
    PFM_Mat4x4_RotFromQuat(&qrot, &rot);

    PFM_Mat4x4_Mult4x4(&scale, &rot, &tmp);
    PFM_Mat4x4_Mult4x4(&trans, &tmp, &proj->model);
}

static struct result phys_proj_task(void *arg)
{
    struct proj_task_arg *proj_arg = arg;
    size_t ncomputed = 0;

    for(int i = proj_arg->begin_idx; i <= proj_arg->end_idx; i++) {

        phys_proj_update(&vec_AT(&s_back, i));

        ncomputed++;
        if(ncomputed % 64 == 0)
            Task_Yield();
    }
    return NULL_RESULT;
}

static void phys_show_impact_sprite(const struct projectile *curr)
{
}

static void phys_filter_out_of_bounds(void)
{
    for(int i = vec_size(&s_front)-1; i >= 0; i--) {

        const struct projectile *curr = &vec_AT(&s_front, i);
        if(curr->pos.y < -Z_COORDS_PER_TILE) {
            if(curr->flags & PROJ_TRACE) {
                fprintf(stdout, "[proj-oob] %lu,%u,%.1f,%.1f,%.1f\n", g_frame_idx, curr->uid,
                    curr->pos.x, curr->pos.y, curr->pos.z);
            }
            E_Global_Notify(EVENT_PROJECTILE_DISAPPEAR, (void*)((uintptr_t)curr->uid), ES_ENGINE);
            if(curr->sprite_flags & PROJ_HAS_IMPACT_SPRITE) {
                Sprite_PlayAnim(1, 24, curr->impact_size, curr->impact_sprite, curr->pos);
            }
            vec_proj_push(&s_deleted, *curr);
            vec_proj_del(&s_front, i);
        }
    }
}

static void phys_proj_join_work(void)
{
    Sched_AwaitAll(s_work.tids, s_work.futures, s_work.ntasks);
}

static void phys_proj_finish_work(void)
{
    phys_proj_join_work();
    stalloc_clear(&s_work.mem);
    s_work.ntasks = 0;

    vec_proj_subtract(&s_back, &s_deleted, phys_proj_equal);
    vec_proj_reset(&s_deleted);

    /* swap front & back buffers */
    vec_proj_t tmp = s_back;
    s_back = s_front;
    s_front = tmp;
}

static void phys_proj_spawn_trails(void)
{
    for(int i = 0; i < vec_size(&s_front); i++) {
        struct projectile *curr = &vec_AT(&s_front, i);
        if(!(curr->sprite_flags & PROJ_HAS_TRAIL_SPRITE))
            continue;
        vec3_t delta;
        PFM_Vec3_Sub(&curr->pos, &curr->prev_trail_pos, &delta);
        if(PFM_Vec3_Len(&delta) < curr->trail_freq)
            continue;
        Sprite_PlayAnim(1, curr->trail_fps, curr->trail_size, curr->trail_sprite, curr->pos);
        curr->prev_trail_pos = curr->pos;
    }
}

static bool phys_enemies(int faction_id, uint32_t ent)
{
    if(faction_id == G_GetFactionID(ent))
        return false;

    enum diplomacy_state ds;
    bool result = G_GetDiplomacyState(faction_id, G_GetFactionID(ent), &ds);

    assert(result);
    return (ds == DIPLOMACY_STATE_WAR);
}

static void phys_sweep_test(int front_idx)
{
    const struct projectile *proj = &vec_AT(&s_front, front_idx);

    /* The collision test is performed at each physics tick, over the motion
     * of that one tick. Though the projectile travels in the shape of a
     * parabola, we approximate its' motion with a straight line that is
     * tangential to the motion parabola at the present moment. We perform the
     * sweep test with a line segment from the present location of the
     * projectile to the location it would have been in a tick ago had its'
     * velocity been constant.
     */
    vec3_t begin = proj->pos;
    vec3_t end, delta = proj->vel;
    PFM_Vec3_Scale(&delta, -1.0f, &delta);
    PFM_Vec3_Add(&begin, &delta, &end);

    size_t nents = G_Pos_EntsNearSegment((vec2_t){begin.x, begin.z}, (vec2_t){end.x, end.z},
        &s_sweep_cands);

    float min_dist = INFINITY;
    uint32_t hit_ent = NULL_UID;

    for(int i = 0; i < nents; i++) {

        uint32_t ent = vec_AT(&s_sweep_cands, i);
        /* A projectile does not collide with its' 'parent' */
        if(proj->ent_parent == ent)
            continue;
        uint32_t flags = G_FlagsGet(ent);
        if(flags & ENTITY_FLAG_ZOMBIE)
            continue;
        if((proj->flags & PROJ_ONLY_HIT_COMBATABLE) && !(flags & ENTITY_FLAG_COMBATABLE))
            continue;
        if((proj->flags & PROJ_ONLY_HIT_ENEMIES) && !phys_enemies(proj->faction_id, ent))
            continue;

        struct obb obb;
        Entity_CurrentOBB(ent, &obb, false);

        if(C_LineSegIntersectsOBB(begin, end, obb)) {

            vec3_t diff;
            vec3_t ent_pos = G_Pos_Get(ent);
            PFM_Vec3_Sub((vec3_t*)&proj->pos, &ent_pos, &diff);

            float dist = PFM_Vec3_Len(&diff);
            if(dist < min_dist || (dist == min_dist && ent < hit_ent)) {
                min_dist = dist;
                hit_ent = ent;
            }
        }
    }

    if(proj->flags & PROJ_TRACE) {
        fprintf(stdout, "[proj-trace] %lu,%u,%u,%.1f,%.1f,%.1f,%.3f,%.3f,%.3f,%u,%zu,%u\n",
            g_frame_idx, proj->uid, proj->ent_parent, proj->pos.x, proj->pos.y, proj->pos.z,
            proj->vel.x, proj->vel.y, proj->vel.z, 1u, nents, hit_ent);
    }

    if(hit_ent != NULL_UID) {

        struct proj_hit *hit = E_Args_Alloc(&s_eventargs, sizeof(struct proj_hit));
        hit->ent_uid = hit_ent;
        hit->proj_uid = proj->uid;
        hit->parent_uid = proj->ent_parent;
        hit->cookie = proj->cookie;
        hit->dmg_type = proj->dmg_type;
        E_Global_Notify(EVENT_PROJECTILE_HIT, hit, ES_ENGINE);

        if(proj->sprite_flags & PROJ_HAS_IMPACT_SPRITE) {
            Sprite_PlayAnim(1, 24, proj->impact_size, proj->impact_sprite, proj->pos);
        }

        vec_proj_push(&s_deleted, *proj);
        vec_proj_del(&s_front, front_idx);
    }
}

static void on_30hz_tick(void *user, void *event)
{
    PERF_PUSH("projectile::on_30hz_tick");

    phys_proj_finish_work();

    PERF_PUSH("projectile::sweep");
    for(int i = vec_size(&s_front)-1; i >= 0; i--) {
        phys_sweep_test(i);
    }
    phys_filter_out_of_bounds();
    PERF_POP();

    phys_proj_spawn_trails();

    vec_proj_copy(&s_back, &s_front);
    vec_proj_concat(&s_back, &s_added);
    vec_proj_reset(&s_added);

    size_t nwork = vec_size(&s_back);
    if(nwork == 0)
        goto done;

    size_t ntasks = SDL_GetCPUCount();
    if(nwork < 64)
        ntasks = 1;
    ntasks = MIN(ntasks, MAX_PROJ_TASKS);

    for(int i = 0; i < ntasks; i++) {

        struct proj_task_arg *arg = stalloc(&s_work.mem, sizeof(struct proj_task_arg));
        size_t nitems = ceil((float)nwork / ntasks);

        arg->begin_idx = nitems * i;
        arg->end_idx = MIN(nitems * (i + 1) - 1, nwork-1);

        LF_STORE(&s_work.futures[s_work.ntasks].status, FUTURE_INCOMPLETE, LF_SC);
        s_work.tids[s_work.ntasks] = Sched_Create(4, phys_proj_task, arg, 
            "phys_proj_task", &s_work.futures[s_work.ntasks], 0);

        if(s_work.tids[s_work.ntasks] == NULL_TID) {
            for(int j = arg->begin_idx; j <= arg->end_idx; j++) {
                phys_proj_update(&vec_AT(&s_back, j));
            }
        }else{
            s_work.ntasks++;
        }
    }

done:
    PERF_POP();
}

static void phys_create_render_input(struct render_input *out)
{
    out->cam = G_GetActiveCamera();
    out->map = G_GetPrevTickMap();
    out->shadows = false;
    out->light_pos = G_GetLightPos();

    vec_rstat_init(&out->cam_vis_stat);
    vec_ranim_init(&out->cam_vis_anim);

    vec_rstat_init(&out->light_vis_stat);
    vec_ranim_init(&out->light_vis_anim);

    for(int i = 0; i < vec_size(&s_front); i++) {

        const struct projectile *curr = &vec_AT(&s_front, i);
        if(!curr->render_private)
            continue;
        struct ent_stat_rstate rstate = (struct ent_stat_rstate){
            .render_private = curr->render_private,
            .model = curr->model,
            .translucent = false,
            .td = {0},
        };
        vec_rstat_push(&out->cam_vis_stat, rstate);
    }
}

static void phys_destroy_render_input(struct render_input *in)
{
    vec_rstat_destroy(&in->cam_vis_stat);
    vec_ranim_destroy(&in->cam_vis_anim);

    vec_rstat_destroy(&in->light_vis_stat);
    vec_ranim_destroy(&in->light_vis_anim);
}

static void *phys_push_render_input(struct render_input *in)
{
    struct render_input *ret = R_PushArg(in, sizeof(*in));

    if(in->cam_vis_stat.size) {
        ret->cam_vis_stat.array = R_PushArg(
            in->cam_vis_stat.array, 
            in->cam_vis_stat.size * sizeof(struct ent_stat_rstate)
        );
    }
    if(in->cam_vis_anim.size) {
        ret->cam_vis_anim.array = R_PushArg(
            in->cam_vis_anim.array, 
            in->cam_vis_anim.size * sizeof(struct ent_anim_rstate)
        );
    }
    if(in->light_vis_stat.size) {
        ret->light_vis_stat.array = R_PushArg(
            in->light_vis_stat.array, 
            in->light_vis_stat.size * sizeof(struct ent_stat_rstate)
        );
    }
    if(in->light_vis_anim.size) {
        ret->light_vis_anim.array = R_PushArg(
            in->light_vis_anim.array, 
            in->light_vis_anim.size * sizeof(struct ent_anim_rstate)
        );
    }
    return ret;
}

static void on_render_3d(void *user, void *arg)
{
    struct render_input rinput;
    phys_create_render_input(&rinput);

    struct render_input *pushed = phys_push_render_input(&rinput);

    R_PushCmd((struct rcmd){
        .func = R_GL_Batch_Draw,
        .nargs = 1,
        .args = {
            pushed,
        },
    });

    phys_destroy_render_input(&rinput);
}

static bool phys_proj_save(struct SDL_RWops *stream, const struct projectile *curr)
{
    struct attr uid = (struct attr){
        .type = TYPE_INT,
        .val.as_int = curr->uid,
    };
    CHK_TRUE_RET(Attr_Write(stream, &uid, "uid"));

    struct attr ent_parent = (struct attr){
        .type = TYPE_INT,
        .val.as_int = curr->ent_parent,
    };
    CHK_TRUE_RET(Attr_Write(stream, &ent_parent, "ent_parent"));

    struct attr cookie = (struct attr){
        .type = TYPE_INT,
        .val.as_int = curr->cookie,
    };
    CHK_TRUE_RET(Attr_Write(stream, &cookie, "cookie"));

    struct attr dmg_type = (struct attr){
        .type = TYPE_INT,
        .val.as_int = curr->dmg_type,
    };
    CHK_TRUE_RET(Attr_Write(stream, &dmg_type, "dmg_type"));

    struct attr flags = (struct attr){
        .type = TYPE_INT,
        .val.as_int = curr->flags,
    };
    CHK_TRUE_RET(Attr_Write(stream, &flags, "flags"));

    struct attr faction_id = (struct attr){
        .type = TYPE_INT,
        .val.as_int = curr->faction_id,
    };
    CHK_TRUE_RET(Attr_Write(stream, &faction_id, "faction_id"));

    char dir[512] = "", name[512] = "";
    AL_NameForRenderPrivate(curr->render_private, dir, name);

    struct attr basedir = (struct attr){
        .type = TYPE_STRING,
    };
    pf_strlcpy(basedir.val.as_string, dir, sizeof(basedir.val.as_string));
    CHK_TRUE_RET(Attr_Write(stream, &basedir, "basedir"));

    struct attr filename = (struct attr){
        .type = TYPE_STRING,
    };
    pf_strlcpy(filename.val.as_string, name, sizeof(filename.val.as_string));
    CHK_TRUE_RET(Attr_Write(stream, &filename, "filename"));

    struct attr pos = (struct attr){
        .type = TYPE_VEC3,
        .val.as_vec3 = curr->pos,
    };
    CHK_TRUE_RET(Attr_Write(stream, &pos, "pos"));

    struct attr vel = (struct attr){
        .type = TYPE_VEC3,
        .val.as_vec3 = curr->vel,
    };
    CHK_TRUE_RET(Attr_Write(stream, &vel, "vel"));

    struct attr scale = (struct attr){
        .type = TYPE_VEC3,
        .val.as_vec3 = curr->scale,
    };
    CHK_TRUE_RET(Attr_Write(stream, &scale, "scale"));
    Sched_TryYield();

    /* No need to save the matrix - it is fully derived */

    struct attr sprite_flags = (struct attr){
        .type = TYPE_INT,
        .val.as_int = curr->sprite_flags,
    };
    CHK_TRUE_RET(Attr_Write(stream, &sprite_flags, "sprite_flags"));

    CHK_TRUE_RET(Sprite_SaveDesc(&curr->impact_sprite, stream));

    struct attr impact_size = (struct attr){
        .type = TYPE_VEC2,
        .val.as_vec2 = curr->impact_size,
    };
    CHK_TRUE_RET(Attr_Write(stream, &impact_size, "impact_size"));

    CHK_TRUE_RET(Sprite_SaveDesc(&curr->trail_sprite, stream));

    struct attr trail_size = (struct attr){
        .type = TYPE_VEC2,
        .val.as_vec2 = curr->trail_size,
    };
    CHK_TRUE_RET(Attr_Write(stream, &trail_size, "trail_size"));

    struct attr trail_freq = (struct attr){
        .type = TYPE_FLOAT,
        .val.as_float = curr->trail_freq,
    };
    CHK_TRUE_RET(Attr_Write(stream, &trail_freq, "trail_freq"));

    struct attr trail_fps = (struct attr){
        .type = TYPE_INT,
        .val.as_int = curr->trail_fps,
    };
    CHK_TRUE_RET(Attr_Write(stream, &trail_fps, "trail_fps"));

    struct attr prev_trail_pos = (struct attr){
        .type = TYPE_VEC3,
        .val.as_vec3 = curr->prev_trail_pos,
    };
    CHK_TRUE_RET(Attr_Write(stream, &prev_trail_pos, "prev_trail_pos"));
    return true;
}

static bool phys_proj_save_list(struct SDL_RWops *stream, const vec_proj_t *list, const char *name)
{
    struct attr num_proj = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(list)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_proj, name));
    Sched_TryYield();

    for(int i = 0; i < vec_size(list); i++) {
        CHK_TRUE_RET(phys_proj_save(stream, &vec_AT(list, i)));
        Sched_TryYield();
    }
    return true;
}

static bool phys_proj_load(struct SDL_RWops *stream, struct projectile *out)
{
    struct attr attr;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->uid = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->ent_parent = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->cookie = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->dmg_type = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->flags = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->faction_id = attr.val.as_int;

    char dir[512], name[512];
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_STRING);
    pf_strlcpy(dir, attr.val.as_string, ARR_SIZE(dir));

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_STRING);
    pf_strlcpy(name, attr.val.as_string, ARR_SIZE(name));

    AL_PreloadPFObj(dir, name);
    out->render_private = AL_RenderPrivateForName(dir, name);

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_VEC3);
    out->pos = attr.val.as_vec3;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_VEC3);
    out->vel = attr.val.as_vec3;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_VEC3);
    out->scale = attr.val.as_vec3;

    /* Derive the most up-to-date model matrix */
    mat4x4_t trans, scale, rot, tmp;
    quat_t qrot = phys_velocity_dir(out->vel);

    PFM_Mat4x4_MakeTrans(out->pos.x, out->pos.y, out->pos.z, &trans);
    PFM_Mat4x4_MakeScale(out->scale.x, out->scale.y, out->scale.z, &scale);
    PFM_Mat4x4_RotFromQuat(&qrot, &rot);

    PFM_Mat4x4_Mult4x4(&scale, &rot, &tmp);
    PFM_Mat4x4_Mult4x4(&trans, &tmp, &out->model);

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->sprite_flags = attr.val.as_int;

    CHK_TRUE_RET(Sprite_LoadDesc(&out->impact_sprite, stream));

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_VEC2);
    out->impact_size = attr.val.as_vec2;

    CHK_TRUE_RET(Sprite_LoadDesc(&out->trail_sprite, stream));

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_VEC2);
    out->trail_size = attr.val.as_vec2;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_FLOAT);
    out->trail_freq = attr.val.as_float;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->trail_fps = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_VEC3);
    out->prev_trail_pos = attr.val.as_vec3;
    return true;
}

static bool phys_proj_load_list(struct SDL_RWops *stream, vec_proj_t *out)
{
    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const int num_proj = attr.val.as_int;
    Sched_TryYield();

    vec_proj_reset(out);
    for(int i = 0; i < num_proj; i++) {
        struct projectile proj;
        CHK_TRUE_RET(phys_proj_load(stream, &proj));
        vec_proj_push(out, proj);
        Sched_TryYield();
    }
    return true;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

uint32_t P_Projectile_Add(vec3_t origin, vec3_t velocity, uint32_t ent_parent, int faction_id,
                          uint32_t cookie, uint32_t dmg_type, int flags, struct proj_desc pd)
{
    uint32_t ret = s_next_uid++;
    struct projectile proj = (struct projectile){
        .uid = ret,
        .ent_parent = ent_parent,
        .cookie = cookie,
        .dmg_type = dmg_type,
        .flags = flags,
        .faction_id = faction_id,
        .render_private = AL_RenderPrivateForName(pd.basedir, pd.pfobj),
        .pos = origin,
        .vel = velocity,
        .scale = pd.scale,
        .sprite_flags = pd.flags,
        .impact_sprite = pd.impact_sprite,
        .impact_size = pd.impact_size,
        .trail_sprite = pd.trail_sprite,
        .trail_size = pd.trail_size,
        .trail_freq = pd.trail_freq,
        .trail_fps = pd.trail_fps,
        .prev_trail_pos = origin
    };
    if(pd.flags & PROJ_HAS_IMPACT_SPRITE) {
        proj.impact_sprite.filename = si_intern(pd.impact_sprite.filename, &s_stringpool, s_stridx);
    }
    if(pd.flags & PROJ_HAS_TRAIL_SPRITE) {
        proj.trail_sprite.filename = si_intern(pd.trail_sprite.filename, &s_stringpool, s_stridx);
    }
    vec_proj_push(&s_added, proj);
    return ret;
}

bool P_Projectile_Init(void)
{
    if(!si_init(&s_stringpool, &s_stridx, 2048))
        goto fail_strintern;
    vec_proj_init(&s_front);
    if(!vec_proj_resize(&s_front, 1024))
        goto fail_front;
    vec_proj_init(&s_back);
    if(!vec_proj_resize(&s_back, 1024))
        goto fail_back;
    vec_proj_init(&s_added);
    if(!vec_proj_resize(&s_added, 256))
        goto fail_added;
    vec_proj_init(&s_deleted);
    if(!vec_proj_resize(&s_deleted, 256))
        goto fail_deleted;
    if(!stalloc_init(&s_work.mem))
        goto fail_mem;
    if(!E_Args_Init(&s_eventargs))
        goto fail_eventargs;
    vec_entity_init(&s_sweep_cands);

    E_Global_Register(EVENT_30HZ_TICK, on_30hz_tick, NULL, G_RUNNING);
    E_Global_Register(EVENT_RENDER_3D_POST, on_render_3d, NULL, G_ALL);
    return true;

fail_eventargs:
    stalloc_destroy(&s_work.mem);
fail_mem:
    vec_proj_destroy(&s_deleted);
fail_deleted:
    vec_proj_destroy(&s_added);
fail_added:
    vec_proj_destroy(&s_back);
fail_back:
    vec_proj_destroy(&s_front);
fail_front:
    si_shutdown(&s_stringpool, s_stridx);
fail_strintern:
    return false;
}

void P_Projectile_Shutdown(void)
{
    phys_proj_join_work();
    E_Global_Unregister(EVENT_30HZ_TICK, on_30hz_tick);
    E_Global_Unregister(EVENT_RENDER_3D_POST, on_render_3d);
    vec_entity_destroy(&s_sweep_cands);
    E_Args_Destroy(&s_eventargs);
    stalloc_destroy(&s_work.mem);
    vec_proj_destroy(&s_front);
    vec_proj_destroy(&s_back);
    vec_proj_destroy(&s_added);
    vec_proj_destroy(&s_deleted);
    si_shutdown(&s_stringpool, s_stridx);
}

bool P_Projectile_VelocityForTarget(vec3_t src, vec3_t dst, float init_speed, 
                                    enum proj_fire_mode mode, vec3_t *out)
{
    vec3_t delta;
    PFM_Vec3_Sub(&dst, &src, &delta);

    if(PFM_Vec3_Len(&delta) < EPSILON)
        return false;

    /* Use a coordinate system such that the y-axis is up and 
     * the x-axis is along the direction of motion (src -> dst). 
     */
    const float x = sqrt(pow(delta.x, 2) + pow(delta.z, 2));
    const float y = delta.y;
    const float v = init_speed / PHYS_HZ;
    const float g = GRAVITY;

    /* To hit a target at range x and altitude y when fired from (0,0) 
     * and with initial speed v the required angle of launch THETA is: 
     *
     *              (v^2 +/- sqrt(v^4 - g(gx^2 + 2yv^2))
     * tan(THETA) = (----------------------------------)
     *              (              gx                  )
     *
     * The two roots of the equation correspond to the two possible 
     * launch angles, so long as they aren't imaginary, in which case 
     * the initial speed is not great enough to reach the point (x,y) 
     * selected.
     */

    float descriminant = pow(v, 4) - g * (g * pow(x, 2) + 2 * y * pow(v, 2));

    float t1, t2, tan_theta;
    if(descriminant < -EPSILON) {

        /* The target is out of reach at this speed - there is no launch angle that lands
         * on it. Fall back to the angle of maximum range (45 degrees) so we still loose a
         * best-effort shot in its direction rather than nothing at all. */
        tan_theta = 1.0f;

    }else{

        size_t nsolutions = 1;
        if(fabs(descriminant) > EPSILON) {
            nsolutions = 2;
        }

        t1 = pow(v, 2) + sqrt(descriminant);
        if(nsolutions > 1) {
            t2 = pow(v, 2) - sqrt(descriminant);
            if(mode == FIRE_MODE_LOW) {
                tan_theta = MIN(t1, t2) / (g * x);
            }else{
                tan_theta = MAX(t1, t2) / (g * x);
            }
        }else{
            tan_theta = t1 / (g * x);
        }
    }

    /* Theta is the angle of motion up from the ground along the angle of motion.
     * Convert this to a velocity vector. 
     */
    float xlen = sqrt(pow(delta.x, 2) + pow(delta.z, 2));
    float ylen = xlen * tan_theta;

    vec3_t velocity = (vec3_t){ delta.x, ylen, delta.z };
    if(PFM_Vec3_Len(&velocity) <= EPSILON) {
        return false;
    }
    assert(PFM_Vec3_Len(&velocity) > EPSILON);
    PFM_Vec3_Normal(&velocity, &velocity);
    PFM_Vec3_Scale(&velocity, v, &velocity);

    *out = velocity;
    return true;
}

bool P_Projectile_SaveState(struct SDL_RWops *stream)
{
    /* The pipeline is saved as it stands, so that the next tick takes it up
     * in the saving session as in the loaded one
     */
    phys_proj_join_work();
    CHK_TRUE_RET(phys_proj_save_list(stream, &s_front, "num_proj"));

    struct attr next_uid = (struct attr){
        .type = TYPE_INT,
        .val.as_int = s_next_uid,
    };
    CHK_TRUE_RET(Attr_Write(stream, &next_uid, "next_uid"));

    CHK_TRUE_RET(phys_proj_save_list(stream, &s_back, "num_back"));
    CHK_TRUE_RET(phys_proj_save_list(stream, &s_added, "num_added"));
    return true;
}

bool P_Projectile_LoadState(struct SDL_RWops *stream)
{
    struct attr attr;
    CHK_TRUE_RET(phys_proj_load_list(stream, &s_front));

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    s_next_uid = attr.val.as_int;

    /* Older saves hold the front alone */
    if(!Attr_NextKeyIs(stream, "num_back")) {
        vec_proj_copy(&s_back, &s_front);
        return true;
    }
    CHK_TRUE_RET(phys_proj_load_list(stream, &s_back));
    CHK_TRUE_RET(phys_proj_load_list(stream, &s_added));
    return true;
}

uint64_t P_Projectile_DetHash(const char *dump)
{
    /* The back buffer may be in the workers' hands; it is the front moved on */
    const vec_proj_t *lists[] = {&s_front, &s_added};
    uint64_t h = h64_mix(H64_SEED, s_next_uid);

    for(int l = 0; l < ARR_SIZE(lists); l++) {
        h = h64_mix(h, vec_size(lists[l]));
        for(int i = 0; i < vec_size(lists[l]); i++) {
            const struct projectile *curr = &vec_AT(lists[l], i);
            h = h64_mix(h, curr->uid);
            h = h64_mix(h, curr->ent_parent);
            h = h64_mix(h, curr->flags);
            h = h64_mix_vec3(h, curr->pos);
            h = h64_mix_vec3(h, curr->vel);
            if(dump) {
                printf("%s %d %u pos %a %a %a vel %a %a %a\n", dump, l, curr->uid,
                    curr->pos.x, curr->pos.y, curr->pos.z, curr->vel.x, curr->vel.y, curr->vel.z);
            }
        }
    }
    return h64_final(h);
}

void P_Projectile_ClearState(void)
{
    s_work.ntasks = 0;
    E_Args_Clear(&s_eventargs);
    stalloc_clear(&s_work.mem);
    vec_proj_reset(&s_front);
    vec_proj_reset(&s_back);
    vec_proj_reset(&s_added);
    vec_proj_reset(&s_deleted);
    s_next_uid = 0;
}

