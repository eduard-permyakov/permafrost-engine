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

#define MEM_FILE_SYS MEM_SYS_ANIM
#define MEM_FILE_SUB MEM_SUB_ANIM_DISPATCH

#include "public/anim.h"
#include "../game/public/game.h"
#include "anim_private.h"
#include "anim_data.h"
#include "anim_ctx.h"
#include "anim_texture.h"
#include "../entity.h"
#include "../event/public/event.h"
#include "../perf/public/perf.h"
#include "../asset/public/asset_load.h"
#include "../lib/public/attr.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/vec.h"
#include "../lib/public/hash64.h"
#include "../render/public/render.h"
#include "../render/public/render_ctrl.h"

#include <SDL.h>

#include <string.h>
#include <assert.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_ANIM, MEM_SUB_ANIM_DISPATCH)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_ANIM, MEM_SUB_ANIM_DISPATCH)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_ANIM, MEM_SUB_ANIM_DISPATCH)

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CHK_TRUE_RET(_pred)   \
    do{                       \
        if(!(_pred))          \
            return false;     \
    }while(0)

KHASH_MAP_INIT_INT(ctx, struct anim_ctx)

/* An entity whose clip came to its end in the tick */
struct ended{
    uint32_t uid;
    bool     once;
};

VEC_TYPE(ended, struct ended)
VEC_IMPL(static inline, ended, struct ended)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static khash_t(ctx) *s_anim_ctx;
/* The tick's ended clips, told of in the order of their entities' UIDs and
 * not of the table's buckets
 */
static vec_ended_t   s_ended;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

/* How many frames of its clip a context has stepped through by 'tick': whole
 * frames of whole ticks, so that it is the same whatever the frame rate
 */
static uint64_t a_phase(const struct anim_ctx *ctx, uint64_t tick)
{
    if(tick <= ctx->start_tick)
        return 0;
    return (tick - ctx->start_tick) * ctx->key_fps / SIM_TICK_HZ;
}

static int compare_ended(const void *a, const void *b)
{
    uint32_t ua = ((const struct ended*)a)->uid;
    uint32_t ub = ((const struct ended*)b)->uid;
    return (ua > ub) - (ua < ub);
}

/* The first tick at which the context steps past 'phase' frames */
static uint64_t a_phase_end(const struct anim_ctx *ctx, uint64_t phase)
{
    if(ctx->key_fps == 0)
        return UINT64_MAX;
    return ctx->start_tick + ((phase + 1) * SIM_TICK_HZ + ctx->key_fps - 1) / ctx->key_fps;
}

static int a_frame_for_phase(const struct anim_ctx *ctx, uint64_t phase)
{
    uint64_t nframes = ctx->active->num_frames;
    if(ctx->mode == ANIM_MODE_LOOP)
        return (int)(phase % nframes);
    return (int)MIN(phase, nframes - 1);
}

static struct anim_ctx *a_ctx_for_uid(uint32_t uid)
{
    khiter_t k = kh_get(ctx, s_anim_ctx, uid);
    if(k == kh_end(s_anim_ctx))
        return NULL;
    return &kh_value(s_anim_ctx, k);
}

static const struct anim_clip *a_clip_for_name(const struct anim_data *data, const char *name,
                                               int *out_idx)
{
    for(int i = 0; i < data->num_anims; i++) {

        const struct anim_clip *curr = &data->anims[i];
        if(!strcmp(curr->name, name)) {
            if(out_idx) {
                *out_idx = i;
            }
            return curr;
        }
    }

    return NULL;
}

static void a_mat_from_sqt(const struct SQT *sqt, mat4x4_t *out)
{
    mat4x4_t rot, trans, scale;
    mat4x4_t tmp;

    PFM_Mat4x4_MakeScale(sqt->scale.x, sqt->scale.y, sqt->scale.z, &scale);
    PFM_Mat4x4_MakeTrans(sqt->trans.x, sqt->trans.y, sqt->trans.z, &trans);
    PFM_Mat4x4_RotFromQuat(&sqt->quat_rotation, &rot);

    /*  (T * R * S) 
     */
    PFM_Mat4x4_Mult4x4(&rot, &scale, &tmp);
    PFM_Mat4x4_Mult4x4(&trans, &tmp, out);
}

static void a_make_bind_mat(int joint_idx, const struct skeleton *skel, mat4x4_t *out)
{
    mat4x4_t bind_trans;
    PFM_Mat4x4_Identity(&bind_trans);

    /* Walk up the bone heirarchy, multiplying our bind transform matrix by the parent-relative
     * transform of each bone we visit. In the end, this the bind matrix will hold a transformation
     * from the object's space to the current joint's space. Since each joint is positioned at the
     * origin of its' local space, this gives us the object-space position of this joint in the bind
     * pose.
     */
    while(joint_idx >= 0) {

        struct joint *joint = &skel->joints[joint_idx];
        struct SQT   *bind_sqt = &skel->bind_sqts[joint_idx];
        mat4x4_t to_parent, to_curr = bind_trans;

        a_mat_from_sqt(bind_sqt, &to_parent);
        PFM_Mat4x4_Mult4x4(&to_parent, &to_curr, &bind_trans);

        joint_idx = joint->parent_idx;
    }

    *out = bind_trans;
}

static void a_make_pose_mat(uint32_t uid, int joint_idx, const struct skeleton *skel, mat4x4_t *out)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    struct anim_sample *sample = &ctx->active->samples[ctx->curr_frame];

    mat4x4_t pose_trans;
    PFM_Mat4x4_Identity(&pose_trans);

    /* Same as a_make_bind_mat, except for the current pose. */
    while(joint_idx >= 0) {

        struct joint *joint = &skel->joints[joint_idx];
        struct SQT   *pose_sqt = &sample->local_joint_poses[joint_idx];
        mat4x4_t to_parent, to_curr = pose_trans;

        a_mat_from_sqt(pose_sqt, &to_parent);
        PFM_Mat4x4_Mult4x4(&to_parent, &to_curr, &pose_trans);

        joint_idx = joint->parent_idx;
    }

    *out = pose_trans;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void A_SetIdleClip(uint32_t uid, const char *name, unsigned key_fps)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    const struct anim_clip *clip = a_clip_for_name(ctx->data, name, NULL);
    assert(clip);

    ctx->idle = clip;
    A_SetActiveClip(uid, name, ANIM_MODE_LOOP, key_fps);
}

void A_SetActiveClip(uint32_t uid, const char *name, 
                     enum anim_mode mode, unsigned key_fps)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    const struct anim_clip *clip = a_clip_for_name(ctx->data, name, &ctx->curr_clip_idx);
    assert(clip);

    ctx->active = clip;
    ctx->mode = mode;
    ctx->key_fps = key_fps;
    ctx->curr_frame = 0;
    ctx->start_tick = G_SimTick();
    ctx->next_tick = a_phase_end(ctx, 0);
    ctx->prev_frame = 0;
    ctx->nadvanced = 0;
    Entity_DirtyOBB(uid);
}

void A_Tick(void)
{
    PERF_ENTER();

    uint64_t tick = G_SimTick();
    vec_ended_reset(&s_ended);

    /* Direct bucket iteration: the kh_foreach value copy plus the second
     * lookup for a writable pointer doubled the per-entity cost.
     */
    for(khiter_t it = kh_begin(s_anim_ctx); it != kh_end(s_anim_ctx); it++) {

        if(!kh_exist(s_anim_ctx, it))
            continue;
        struct anim_ctx *ctx = &kh_value(s_anim_ctx, it);
        ctx->nadvanced = 0;
        if(tick < ctx->next_tick)
            continue;

        uint32_t uid = kh_key(s_anim_ctx, it);
        uint64_t nframes = ctx->active->num_frames;
        uint64_t prev = a_phase(ctx, tick - 1);
        uint64_t phase = a_phase(ctx, tick);
        ctx->next_tick = a_phase_end(ctx, phase);

        ctx->prev_frame = ctx->curr_frame;
        ctx->nadvanced = (int)MIN(phase - prev, nframes);
        ctx->curr_frame = a_frame_for_phase(ctx, phase);

        /* Every time the clip steps onto its last frame. Skip the enqueue and
         * dispatch overhead for the many entities with no subscription
         * (nothing awaits these by type).
         */
        bool ended = (phase + 1) / nframes > (prev + 1) / nframes;
        if(ended && ctx->mode == ANIM_MODE_ONCE_HOLD && prev >= nframes - 1)
            ended = false;
        if(ended) {
            vec_ended_push(&s_ended, (struct ended){
                .uid = uid,
                .once = (ctx->mode == ANIM_MODE_ONCE || ctx->mode == ANIM_MODE_ONCE_HOLD)
            });
        }

        /* A clip played once goes back to idle as it would wrap */
        if(ctx->mode == ANIM_MODE_ONCE && phase >= nframes) {
            A_SetActiveClip(uid, ctx->idle->name, ANIM_MODE_LOOP, ctx->key_fps);
        }
        if(ctx->mode == ANIM_MODE_ONCE_HOLD && phase >= nframes - 1) {
            ctx->next_tick = UINT64_MAX;
        }
    }

    qsort(s_ended.array, vec_size(&s_ended), sizeof(struct ended), compare_ended);
    for(int i = 0; i < vec_size(&s_ended); i++) {
        const struct ended *curr = &vec_AT(&s_ended, i);
        if(E_Entity_HasHandler(EVENT_ANIM_CYCLE_FINISHED, curr->uid)) {
            E_Entity_Notify(EVENT_ANIM_CYCLE_FINISHED, curr->uid, NULL, ES_ENGINE);
        }
        if(curr->once && E_Entity_HasHandler(EVENT_ANIM_FINISHED, curr->uid)) {
            E_Entity_Notify(EVENT_ANIM_FINISHED, curr->uid, NULL, ES_ENGINE);
        }
    }
    PERF_RETURN_VOID();
}

bool A_FramePassed(uint32_t uid, int frame)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    int nframes = ctx->active->num_frames;
    if(ctx->nadvanced >= nframes)
        return true;
    int ahead = ((frame - ctx->prev_frame - 1) % nframes + nframes) % nframes;
    return ahead < ctx->nadvanced;
}

void A_GetRenderState(uint32_t uid, struct anim_pose_data_desc *out_desc)
{
    PERF_ENTER();

    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    bool status = A_Texture_CurrPoseDesc(ctx, out_desc);
    assert(status);

    PERF_RETURN_VOID();
}

void A_GetPoseMats(const struct anim_data *data, size_t anim_idx, size_t frame_idx, 
                   size_t *out_njoints, mat4x4_t *out_curr_pose)
{
    PERF_ENTER();
    struct anim_sample *sample = &data->anims[anim_idx].samples[frame_idx];
    const struct skeleton *skel = &data->skel;

    size_t read_joints = MIN(skel->num_joints, MAX_JOINTS_EXTENDED);
    for(int j = 0; j < read_joints; j++) {

        mat4x4_t pose_trans;
        PFM_Mat4x4_Identity(&pose_trans);
        int joint_idx = j;

        while(joint_idx >= 0) {

            struct joint *joint = &skel->joints[joint_idx];
            struct SQT   *pose_sqt = &sample->local_joint_poses[joint_idx];
            mat4x4_t to_parent, to_curr = pose_trans;

            a_mat_from_sqt(pose_sqt, &to_parent);
            PFM_Mat4x4_Mult4x4(&to_parent, &to_curr, &pose_trans);

            joint_idx = joint->parent_idx;
        }
        out_curr_pose[j] = pose_trans;
    }

    *out_njoints = read_joints;
    PERF_RETURN_VOID();
}

void A_GetDefaultPoseRenderState(struct anim_data *data, struct anim_pose_data_desc *out_desc)
{
    A_Texture_PoseDesc(data->texture_desc_id, 0, 0, out_desc);
}

const struct skeleton *A_GetBindSkeleton(uint32_t uid)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    return &ctx->data->skel;
}

const struct skeleton *A_GetCurrPoseSkeleton(uint32_t uid)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    const struct anim_data *data = ctx->data;
    size_t num_joints = data->skel.num_joints;

    /* We make a copy of the skeleton structure, the joints, and the inverse bind poses.
     * Returned buffer layout:
     *  +---------------------------------+ <-- base
     *  | struct skeleton[1]              |
     *  +---------------------------------+
     *  | struct joint[num_joints]        |
     *  +---------------------------------+
     *  | struct SQT[num_joints]          |
     *  +---------------------------------+
     *  | mat4x4_t[num_joints]            |
     *  +---------------------------------+
     */
    size_t alloc_sz = sizeof(struct skeleton) + 
                      num_joints * (sizeof(struct joint) + sizeof(struct SQT) + sizeof(mat4x4_t));

    struct skeleton *ret = PF_MALLOC(alloc_sz);
    if(!ret)
        return NULL;

    ret->num_joints = data->skel.num_joints;
    ret->joints = (void*)(ret + 1);
    memcpy(ret->joints, data->skel.joints, num_joints * sizeof(struct joint));

    ret->bind_sqts = (void*)((char*)ret->joints + num_joints * sizeof(struct joint));
    memcpy(ret->bind_sqts, data->skel.bind_sqts, num_joints * sizeof(struct SQT));

    ret->inv_bind_poses = (void*)((char*)ret->bind_sqts + num_joints * sizeof(struct SQT));

    for(int i = 0; i < ret->num_joints; i++) {
    
        /* Update the inverse bind matrices for the current frame */
        mat4x4_t pose_mat;
        a_make_pose_mat(uid, i, ret, &pose_mat);
        PFM_Mat4x4_Inverse(&pose_mat, &ret->inv_bind_poses[i]);
    }

    return ret;
}

void A_PrepareInvBindMatrices(const struct skeleton *skel)
{
    assert(skel->inv_bind_poses);

    for(int i = 0; i < skel->num_joints; i++) {

        mat4x4_t bind_mat;
        a_make_bind_mat(i, skel, &bind_mat);
        PFM_Mat4x4_Inverse(&bind_mat, &skel->inv_bind_poses[i]);
    }
}

const struct aabb *A_GetCurrPoseAABB(uint32_t uid)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    return &ctx->active->samples[ctx->curr_frame].sample_aabb;
}

int A_GetCurrFrameIndex(uint32_t uid)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    return ctx->curr_frame;
}

int A_GetCurrClipIndex(uint32_t uid)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    return ctx->curr_clip_idx;
}

enum anim_mode A_GetCurrMode(uint32_t uid)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    return ctx->mode;
}

unsigned A_GetNumClips(const struct anim_data *data)
{
    return data->num_anims;
}

unsigned A_GetClipFrameCount(const struct anim_data *data, int clip_idx)
{
    assert(clip_idx >= 0 && clip_idx < data->num_anims);
    return data->anims[clip_idx].num_frames;
}

const struct aabb *A_GetClipFrameAABB(const struct anim_data *data, int clip_idx, int frame_idx)
{
    assert(clip_idx >= 0 && clip_idx < data->num_anims);
    assert(frame_idx >= 0 && frame_idx < data->anims[clip_idx].num_frames);
    return &data->anims[clip_idx].samples[frame_idx].sample_aabb;
}

bool A_GetPoseDesc(const struct anim_data *data, int clip_idx, int frame_idx,
                   struct anim_pose_data_desc *out)
{
    return A_Texture_PoseDesc(data->texture_desc_id, clip_idx, frame_idx, out);
}

bool A_GetBoneCurrPoseMat(uint32_t uid, const char *bone, mat4x4_t *out_pose)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    const struct anim_data *data = ctx->data;

    const struct skeleton *skel = &data->skel;
    int joint_idx = -1;

    for(int i = 0; i < skel->num_joints; i++) {
        struct joint *curr = &skel->joints[i];
        if(0 == strcmp(curr->name, bone)) {
            joint_idx = i;
            break;
        }
    }

    if(joint_idx < 0)
        return false;

    a_make_pose_mat(uid, joint_idx, skel, out_pose);
    return true;
}

const char *A_GetIdleClip(uint32_t uid)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    return ctx->idle->name;
}

const char *A_GetCurrClip(uint32_t uid)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    return ctx->active->name;
}

const char *A_GetClip(uint32_t uid, int idx)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    if(idx >= ctx->data->num_anims)
        return NULL;
    return ctx->data->anims[0].name;
}

bool A_HasClip(uint32_t uid, const char *name)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    const struct anim_clip *clip = a_clip_for_name(ctx->data, name, NULL);
    return (clip != NULL);
}

bool A_SaveState(struct SDL_RWops *stream, uint32_t uid)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);

    struct attr active = (struct attr){ .type = TYPE_STRING };
    pf_snprintf(active.val.as_string, sizeof(active.val.as_string), "%s", ctx->active->name);
    CHK_TRUE_RET(Attr_Write(stream, &active, "active_clip"));

    struct attr idle = (struct attr){ .type = TYPE_STRING };
    pf_snprintf(idle.val.as_string, sizeof(idle.val.as_string), "%s", ctx->idle->name);
    CHK_TRUE_RET(Attr_Write(stream, &idle, "idle_clip"));

    struct attr mode = (struct attr){
        .type = TYPE_INT,
        .val.as_int = ctx->mode
    };
    CHK_TRUE_RET(Attr_Write(stream, &mode, "mode"));

    struct attr key_fps = (struct attr){
        .type = TYPE_INT,
        .val.as_int = ctx->key_fps
    };
    CHK_TRUE_RET(Attr_Write(stream, &key_fps, "key_fps"));

    struct attr curr_frame = (struct attr){
        .type = TYPE_INT,
        .val.as_int = ctx->curr_frame
    };
    CHK_TRUE_RET(Attr_Write(stream, &curr_frame, "curr_frame"));

    uint64_t frame_start = a_phase_end(ctx, a_phase(ctx, G_SimTick()) - 1);
    if(a_phase(ctx, G_SimTick()) == 0)
        frame_start = ctx->start_tick;
    struct attr curr_frame_ticks_elapsed = (struct attr){
        .type = TYPE_INT,
        .val.as_int = (int)((G_SimTick() - frame_start) * 1000 / SIM_TICK_HZ)
    };
    CHK_TRUE_RET(Attr_Write(stream, &curr_frame_ticks_elapsed, "curr_frame_ticks_elapsed"));

    struct attr clip_ticks = (struct attr){
        .type = TYPE_INT,
        .val.as_int = (int)(G_SimTick() - ctx->start_tick)
    };
    CHK_TRUE_RET(Attr_Write(stream, &clip_ticks, "clip_ticks"));

    return true;
}

bool A_LoadState(struct SDL_RWops *stream, uint32_t uid)
{
    struct anim_ctx *ctx = a_ctx_for_uid(uid);
    struct attr attr;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_STRING);
    const struct anim_clip *active_clip = a_clip_for_name(ctx->data, attr.val.as_string, 
        &ctx->curr_clip_idx);
    CHK_TRUE_RET(active_clip);
    ctx->active = active_clip;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_STRING);
    const struct anim_clip *idle_clip = a_clip_for_name(ctx->data, attr.val.as_string, NULL);
    CHK_TRUE_RET(idle_clip);
    ctx->idle = idle_clip;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    ctx->mode = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    ctx->key_fps = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    ctx->curr_frame = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    /* Saves from before the clips ran on ticks give the time into the frame */
    uint64_t clip_ticks = (uint64_t)ctx->curr_frame * SIM_TICK_HZ / MAX(ctx->key_fps, 1)
                        + (uint64_t)MAX(attr.val.as_int, 0) * SIM_TICK_HZ / 1000;

    if(Attr_NextKeyIs(stream, "clip_ticks")) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        clip_ticks = (uint64_t)MAX(attr.val.as_int, 0);
    }

    uint64_t tick = G_SimTick();
    ctx->start_tick = tick - MIN(clip_ticks, tick);
    ctx->next_tick = a_phase_end(ctx, a_phase(ctx, tick));
    ctx->prev_frame = ctx->curr_frame;
    ctx->nadvanced = 0;
    if(ctx->mode == ANIM_MODE_ONCE_HOLD && ctx->curr_frame == ctx->active->num_frames - 1)
        ctx->next_tick = UINT64_MAX;
    return true;
}

bool A_SkipState(struct SDL_RWops *stream)
{
    struct attr attr;
    /* The active and idle clips, then mode, key_fps, frame and its start */
    for(int i = 0; i < 6; i++) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == (i < 2 ? TYPE_STRING : TYPE_INT));
    }
    if(Attr_NextKeyIs(stream, "clip_ticks")) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
    }
    return true;
}

uint64_t A_DetHash(const char *dump)
{
    uint64_t sum = 0;
    size_t n = 0;

    for(khiter_t k = kh_begin(s_anim_ctx); k != kh_end(s_anim_ctx); k++) {
        if(!kh_exist(s_anim_ctx, k))
            continue;
        uint32_t uid = kh_key(s_anim_ctx, k);
        if(G_FlagsGet(uid) & ENTITY_FLAG_MARKER)
            continue;
        const struct anim_ctx *ctx = &kh_val(s_anim_ctx, k);
        uint64_t h = h64_mix(H64_SEED, uid);
        h = h64_mix(h, (uint32_t)ctx->curr_clip_idx | ((uint64_t)ctx->mode << 32));
        h = h64_mix(h, (uint32_t)ctx->curr_frame | ((uint64_t)ctx->key_fps << 32));
        h = h64_mix(h, ctx->start_tick);
        h = h64_mix(h, ctx->next_tick);
        sum += h64_final(h);
        n++;

        if(dump) {
            printf("%s %u clip %d mode %d frame %d fps %d start %lu next %lu\n", dump, uid,
                ctx->curr_clip_idx, (int)ctx->mode, ctx->curr_frame, (int)ctx->key_fps,
                (unsigned long)ctx->start_tick, (unsigned long)ctx->next_tick);
        }
    }
    return h64_final(h64_mix(sum, n));
}

void A_ClearState(void)
{
    /* Made anew, so that its walk does not follow the buckets a bigger last session grew */
    kh_destroy(ctx, s_anim_ctx);
    s_anim_ctx = kh_init(ctx);
}

bool A_Init(void)
{
    s_anim_ctx = kh_init(ctx);
    if(!s_anim_ctx)
        goto fail_ctx;
    vec_ended_init(&s_ended);

    if(!A_Texture_Init())
        goto fail_texture;

    return true;

fail_texture:
    vec_ended_destroy(&s_ended);
    kh_destroy(ctx, s_anim_ctx);
fail_ctx:
    return false;
}

void A_Shutdown(void)
{
    A_Texture_Shutdown();
    vec_ended_destroy(&s_ended);
    kh_destroy(ctx, s_anim_ctx);
}

bool A_AddEntity(uint32_t uid)
{
    int status;
    khiter_t k = kh_put(ctx, s_anim_ctx, uid, &status);
    if(status == -1 || status == 0)
        return false;

    struct anim_ctx *ctx = &kh_value(s_anim_ctx, k);
    const struct entity *ent = AL_EntityGet(uid);
    ctx->data = ent->anim_private;

    A_SetIdleClip(uid, A_GetClip(uid, 0), 24);
    return true;
}

void A_RemoveEntity(uint32_t uid)
{
    khiter_t k = kh_get(ctx, s_anim_ctx, uid);
    if(k == kh_end(s_anim_ctx))
        return;
    kh_del(ctx, s_anim_ctx, k);
}

