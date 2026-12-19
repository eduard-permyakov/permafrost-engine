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

#define MEM_FILE_SYS MEM_SYS_CAMERA
#define MEM_FILE_SUB MEM_SUB_CAMERA_CAM_PAN

#include "public/cam_pan.h"
#include "public/camera.h"
#include "../entity.h"
#include "../main.h"
#include "../event/public/event.h"
#include "../game/public/game.h"
#include "../lib/public/attr.h"
#include "../lib/public/vec.h"
#include "../lib/public/pf_string.h"
#include "../asset/public/asset_load.h"
#include "../perf/public/mem.h"

#include <assert.h>
#include <math.h>
#include <string.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_CAMERA, MEM_SUB_CAMERA_CAM_PAN)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_CAMERA, MEM_SUB_CAMERA_CAM_PAN)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_CAMERA, MEM_SUB_CAMERA_CAM_PAN)

#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define MAX(a, b)           ((a) > (b) ? (a) : (b))
#define ARR_SIZE(a)         (sizeof(a)/sizeof((a)[0]))
#define EPSILON             (1.0f/1024)

/* A camera has no roll, so it cannot face straight up or down */
#define MAX_PITCH           (89.0f)
/* How long the camera takes to turn to what it is to look at */
#define LOOK_EASE_TICKS     (2.0f * SIM_TICK_HZ)
/* How much of the way to a followed entity's heading is made up in a tick */
#define HEADING_STEP        (0.08f)

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

struct cam_pan{
    uint32_t          id;
    struct pose_curve curve;
    uint64_t          start_tick;
    int               duration;
    bool              ease;

    enum cam_pan_look look;
    vec3_t            look_point;
    uint32_t          look_uid;
    /* The pose last set, which the next is kept within half a turn of */
    float             last_pitch;
    float             last_yaw;

    uint32_t          follow_uid;
    vec3_t            follow_pos;
    float             heading_prev;
    float             heading;
};

VEC_TYPE(path, struct cam_path)
VEC_IMPL(static inline, path, struct cam_path)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

/* An ID of 0 stands for no pan */
static struct cam_pan s_pan;
static uint32_t       s_last_id;
static vec_path_t     s_paths;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static float ticks(float ms)
{
    return ms * SIM_TICK_HZ / 1000.0f;
}

/* Where an entity is headed, as the yaw of a camera that looks the same way */
static float entity_yaw(uint32_t uid)
{
    quat_t rot = Entity_GetRot(uid);
    mat4x4_t mat;
    PFM_Mat4x4_RotFromQuat(&rot, &mat);
    return RAD_TO_DEG(atan2(-mat.cols[2][2], mat.cols[2][0]));
}

static vec3_t entity_middle(uint32_t uid)
{
    const struct aabb *aabb = &AL_EntityGet(uid)->identity_aabb;
    vec3_t ret = G_Pos_GetRender(uid);
    ret.y += (aabb->y_min + aabb->y_max) / 2.0f * Entity_GetScale(uid).y;
    return ret;
}

/* The (right, front) axes on the ground of a camera with this yaw */
static void yaw_axes(float yaw, vec2_t *out_right, vec2_t *out_front)
{
    float rad = DEG_TO_RAD(yaw);
    *out_front = (vec2_t){cos(rad), -sin(rad)};
    *out_right = (vec2_t){sin(rad), cos(rad)};
}

static struct pose pose_to_world(struct pose rel, vec3_t origin, float heading)
{
    vec2_t right, front;
    yaw_axes(heading, &right, &front);
    return (struct pose){
        .pos = {
            origin.x + right.x * rel.pos.x + front.x * rel.pos.z,
            origin.y + rel.pos.y,
            origin.z + right.z * rel.pos.x + front.z * rel.pos.z
        },
        .pitch = rel.pitch,
        .yaw = rel.yaw + heading
    };
}

static struct pose pose_from_world(struct pose pose, vec3_t origin, float heading)
{
    vec2_t right, front;
    yaw_axes(heading, &right, &front);
    float dx = pose.pos.x - origin.x, dz = pose.pos.z - origin.z;
    return (struct pose){
        .pos = {
            right.x * dx + right.z * dz,
            pose.pos.y - origin.y,
            front.x * dx + front.z * dz
        },
        .pitch = pose.pitch,
        .yaw = pose.yaw - heading
    };
}

static struct pose camera_pose(const struct camera *cam)
{
    return (struct pose){Camera_GetPos(cam), Camera_GetPitch(cam), Camera_GetYaw(cam)};
}

static void pan_look(struct cam_pan *pan, float time, float heading, struct pose *inout)
{
    if(pan->look == CAM_PAN_LOOK_ENTITY && G_EntityExists(pan->look_uid)) {
        pan->look_point = entity_middle(pan->look_uid);
    }

    vec3_t dir;
    PFM_Vec3_Sub(&pan->look_point, &inout->pos, &dir);
    float flat = sqrt(dir.x * dir.x + dir.z * dir.z);

    float pitch = pan->last_pitch, yaw = pan->last_yaw;
    if(flat > EPSILON || fabsf(dir.y) > EPSILON) {
        pitch = RAD_TO_DEG(atan2(dir.y, flat));
    }
    if(flat > EPSILON) {
        yaw = Pose_Unwrap(RAD_TO_DEG(atan2(-dir.z, dir.x)), pan->last_yaw);
    }

    float turn = MIN(LOOK_EASE_TICKS, pan->duration);
    if(pan->ease && time < turn) {
        float s = time / turn;
        s = s * s * (3.0f - 2.0f * s);
        const struct pose *first = &pan->curve.points[0].pose;
        float from = Pose_Unwrap(first->yaw + heading, yaw);
        pitch = first->pitch + (pitch - first->pitch) * s;
        yaw = from + (yaw - from) * s;
    }
    inout->pitch = pitch;
    inout->yaw = yaw;
}

static void pan_pose(struct cam_pan *pan, struct camera *cam, float time, float fraction)
{
    struct pose pose = Pose_CurveAt(&pan->curve, time);
    /* Zero without an entity to follow */
    float heading = pan->heading_prev + (pan->heading - pan->heading_prev) * fraction;

    if(pan->follow_uid != NULL_UID) {
        if(G_EntityExists(pan->follow_uid)) {
            pan->follow_pos = G_Pos_GetRender(pan->follow_uid);
        }
        pose = pose_to_world(pose, pan->follow_pos, heading);
    }
    if(pan->look != CAM_PAN_LOOK_NONE) {
        pan_look(pan, time, heading, &pose);
    }

    pose.pitch = MIN(MAX(pose.pitch, -MAX_PITCH), MAX_PITCH);
    pan->last_pitch = pose.pitch;
    pan->last_yaw = pose.yaw;
    Camera_SetPos(cam, pose.pos);
    Camera_SetPitchAndYaw(cam, pose.pitch, pose.yaw);
}

static void pan_end(bool finished)
{
    uint32_t id = s_pan.id;
    CamPan_Clear();
    E_Global_Notify(EVENT_CAMERA_PAN_FINISHED,
        (void*)(((uintptr_t)id << 1) | finished), ES_ENGINE);
}

static bool save_paths(struct SDL_RWops *stream)
{
    struct attr num_paths = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(&s_paths)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_paths, "cam_num_paths"));

    for(int i = 0; i < vec_size(&s_paths); i++) {
        const struct cam_path *path = &vec_AT(&s_paths, i);

        struct attr name = (struct attr){.type = TYPE_STRING};
        pf_strlcpy(name.val.as_string, path->name, sizeof(name.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &name, "cam_path_name"));

        struct attr npoints = (struct attr){
            .type = TYPE_INT,
            .val.as_int = path->npoints
        };
        CHK_TRUE_RET(Attr_Write(stream, &npoints, "cam_path_npoints"));

        for(int j = 0; j < path->npoints; j++) {
            const struct cam_path_point *pt = &path->points[j];
            struct attr attrs[] = {
                {.type = TYPE_VEC3,  .val.as_vec3 = pt->pose.pos},
                {.type = TYPE_FLOAT, .val.as_float = pt->pose.pitch},
                {.type = TYPE_FLOAT, .val.as_float = pt->pose.yaw},
                {.type = TYPE_INT,   .val.as_int = pt->camera},
                {.type = TYPE_FLOAT, .val.as_float = pt->leg_ms},
            };
            for(int k = 0; k < ARR_SIZE(attrs); k++) {
                CHK_TRUE_RET(Attr_Write(stream, &attrs[k], "cam_path_point"));
            }
        }
    }
    return true;
}

static bool load_path_points(struct SDL_RWops *stream, struct cam_path *path)
{
    const int types[] = {TYPE_VEC3, TYPE_FLOAT, TYPE_FLOAT, TYPE_INT, TYPE_FLOAT};
    for(int i = 0; i < path->npoints; i++) {

        struct attr attrs[ARR_SIZE(types)];
        for(int j = 0; j < ARR_SIZE(types); j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attrs[j], true));
            CHK_TRUE_RET(attrs[j].type == types[j]);
        }
        path->points[i] = (struct cam_path_point){
            .pose = {attrs[0].val.as_vec3, attrs[1].val.as_float, attrs[2].val.as_float},
            .camera = attrs[3].val.as_int,
            .leg_ms = attrs[4].val.as_float
        };
    }
    return true;
}

static bool load_paths(struct SDL_RWops *stream)
{
    struct attr attr;
    CamPan_ClearPaths();

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const int num_paths = attr.val.as_int;

    for(int i = 0; i < num_paths; i++) {
        struct cam_path path = {0};
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        pf_strlcpy(path.name, attr.val.as_string, sizeof(path.name));

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        CHK_TRUE_RET(attr.val.as_int >= 0 && attr.val.as_int <= CAM_PATH_MAX_POINTS);
        path.npoints = attr.val.as_int;
        path.points = PF_CALLOC(path.npoints + 1, sizeof(struct cam_path_point));
        CHK_TRUE_RET(path.points);

        bool okay = load_path_points(stream, &path) && CamPan_AddPath(&path);
        PF_FREE(path.points);
        CHK_TRUE_RET(okay);
    }
    return true;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

uint32_t CamPan_Start(struct camera *cam, const struct cam_pan_desc *desc)
{
    ASSERT_IN_MAIN_THREAD();

    struct cam_pan pan = {
        .start_tick = G_SimTick(),
        .ease = desc->ease,
        .look = desc->look,
        .look_point = desc->look_point,
        .look_uid = desc->look_uid,
        .follow_uid = desc->follow_uid,
    };

    /* A camera that stays in place has its own pose for the only point */
    size_t nposes = MAX(desc->npoints, 1) + 1;
    struct pose *poses = PF_MALLOC(nposes * sizeof(struct pose));
    float *times = PF_CALLOC(nposes, sizeof(float));
    if(!poses || !times)
        goto fail;

    struct pose first = camera_pose(cam);
    pan.last_pitch = first.pitch;
    pan.last_yaw = first.yaw;
    if(pan.follow_uid != NULL_UID) {
        pan.follow_pos = G_Pos_GetRender(pan.follow_uid);
        pan.heading = pan.heading_prev = entity_yaw(pan.follow_uid);
        first = pose_from_world(first, pan.follow_pos, pan.heading);
    }

    poses[0] = poses[1] = first;
    for(size_t i = 0; i < desc->npoints; i++) {
        poses[i + 1] = desc->points[i];
        poses[i + 1].pitch = MIN(MAX(poses[i + 1].pitch, -MAX_PITCH), MAX_PITCH);
        if(pan.look != CAM_PAN_LOOK_NONE) {
            /* Turns that are not made are to take no time */
            poses[i + 1].pitch = first.pitch;
            poses[i + 1].yaw = first.yaw;
        }
        if(desc->leg_ms) {
            times[i + 1] = times[i] + ticks(desc->leg_ms[i]);
        }
    }

    bool timed = desc->leg_ms && desc->npoints > 0;
    if(!Pose_CurveInit(&pan.curve, poses, nposes, timed ? times : NULL,
        ticks(desc->duration_ms), pan.ease))
        goto fail;
    pan.duration = MAX((int)ceilf(Pose_CurveDuration(&pan.curve)), 1);

    PF_FREE(poses);
    PF_FREE(times);

    CamPan_Stop(cam, false);
    pan.id = ++s_last_id;
    s_pan = pan;
    return pan.id;

fail:
    PF_FREE(poses);
    PF_FREE(times);
    return 0;
}

void CamPan_Stop(struct camera *cam, bool finish)
{
    ASSERT_IN_MAIN_THREAD();
    if(!s_pan.id)
        return;
    if(finish) {
        pan_pose(&s_pan, cam, s_pan.duration, 1.0f);
    }
    pan_end(false);
}

uint32_t CamPan_Active(void)
{
    return s_pan.id;
}

void CamPan_Clear(void)
{
    Pose_CurveFree(&s_pan.curve);
    memset(&s_pan, 0, sizeof(s_pan));
}

bool CamPan_AddPath(const struct cam_path *path)
{
    struct cam_path copy = {.npoints = path->npoints};
    pf_strlcpy(copy.name, path->name, sizeof(copy.name));
    copy.points = PF_MALLOC(MAX(path->npoints, 1) * sizeof(struct cam_path_point));
    if(!copy.points)
        return false;
    memcpy(copy.points, path->points, path->npoints * sizeof(struct cam_path_point));

    for(int i = 0; i < vec_size(&s_paths); i++) {
        struct cam_path *curr = &vec_AT(&s_paths, i);
        if(0 == strcmp(curr->name, path->name)) {
            PF_FREE(curr->points);
            *curr = copy;
            return true;
        }
    }
    if(!vec_path_push(&s_paths, copy)) {
        PF_FREE(copy.points);
        return false;
    }
    return true;
}

size_t CamPan_NumPaths(void)
{
    return vec_size(&s_paths);
}

const struct cam_path *CamPan_GetPath(size_t idx)
{
    assert(idx < vec_size(&s_paths));
    return &vec_AT(&s_paths, idx);
}

void CamPan_ClearPaths(void)
{
    for(int i = 0; i < vec_size(&s_paths); i++) {
        PF_FREE(vec_AT(&s_paths, i).points);
    }
    vec_path_destroy(&s_paths);
    vec_path_init(&s_paths);
}

void CamPan_Tick(struct camera *cam)
{
    ASSERT_IN_MAIN_THREAD();
    if(!s_pan.id)
        return;

    s_pan.heading_prev = s_pan.heading;
    if(s_pan.follow_uid != NULL_UID && G_EntityExists(s_pan.follow_uid)) {
        float to = Pose_Unwrap(entity_yaw(s_pan.follow_uid), s_pan.heading);
        s_pan.heading += (to - s_pan.heading) * HEADING_STEP;
    }

    if(G_SimTick() - s_pan.start_tick < s_pan.duration)
        return;
    pan_pose(&s_pan, cam, s_pan.duration, G_SimTickFraction());
    pan_end(true);
}

void CamPan_Update(struct camera *cam)
{
    ASSERT_IN_MAIN_THREAD();
    if(!s_pan.id)
        return;
    float fraction = G_SimTickFraction();
    float time = (G_SimTick() - s_pan.start_tick) + fraction;
    pan_pose(&s_pan, cam, MIN(time, s_pan.duration), fraction);
}

bool CamPan_SaveState(struct SDL_RWops *stream)
{
    CHK_TRUE_RET(save_paths(stream));

    struct attr last_id = (struct attr){
        .type = TYPE_INT,
        .val.as_int = s_last_id
    };
    CHK_TRUE_RET(Attr_Write(stream, &last_id, "cam_pan_last_id"));

    struct attr active = (struct attr){
        .type = TYPE_BOOL,
        .val.as_bool = (s_pan.id != 0)
    };
    CHK_TRUE_RET(Attr_Write(stream, &active, "cam_pan_active"));
    if(!s_pan.id)
        return true;

    struct attr attrs[] = {
        {.type = TYPE_INT,   .val.as_int = s_pan.id},
        {.type = TYPE_INT,   .val.as_int = G_SimTick() - s_pan.start_tick},
        {.type = TYPE_INT,   .val.as_int = s_pan.duration},
        {.type = TYPE_BOOL,  .val.as_bool = s_pan.ease},
        {.type = TYPE_INT,   .val.as_int = s_pan.look},
        {.type = TYPE_VEC3,  .val.as_vec3 = s_pan.look_point},
        {.type = TYPE_INT,   .val.as_int = s_pan.look_uid},
        {.type = TYPE_FLOAT, .val.as_float = s_pan.last_pitch},
        {.type = TYPE_FLOAT, .val.as_float = s_pan.last_yaw},
        {.type = TYPE_INT,   .val.as_int = s_pan.follow_uid},
        {.type = TYPE_VEC3,  .val.as_vec3 = s_pan.follow_pos},
        {.type = TYPE_FLOAT, .val.as_float = s_pan.heading_prev},
        {.type = TYPE_FLOAT, .val.as_float = s_pan.heading},
    };
    for(int i = 0; i < ARR_SIZE(attrs); i++) {
        CHK_TRUE_RET(Attr_Write(stream, &attrs[i], "cam_pan"));
    }
    return Pose_CurveSave(&s_pan.curve, stream);
}

bool CamPan_LoadState(struct SDL_RWops *stream)
{
    struct attr attr;
    CamPan_Clear();
    CHK_TRUE_RET(load_paths(stream));

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    s_last_id = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_BOOL);
    if(!attr.val.as_bool)
        return true;

    const int types[] = {TYPE_INT, TYPE_INT, TYPE_INT, TYPE_BOOL, TYPE_INT, TYPE_VEC3, TYPE_INT,
                         TYPE_FLOAT, TYPE_FLOAT, TYPE_INT, TYPE_VEC3, TYPE_FLOAT, TYPE_FLOAT};
    struct attr attrs[ARR_SIZE(types)];
    for(int i = 0; i < ARR_SIZE(types); i++) {
        CHK_TRUE_RET(Attr_Parse(stream, &attrs[i], true));
        CHK_TRUE_RET(attrs[i].type == types[i]);
    }

    struct cam_pan pan = {
        .id = attrs[0].val.as_int,
        .start_tick = G_SimTick() - attrs[1].val.as_int,
        .duration = attrs[2].val.as_int,
        .ease = attrs[3].val.as_bool,
        .look = attrs[4].val.as_int,
        .look_point = attrs[5].val.as_vec3,
        .look_uid = attrs[6].val.as_int,
        .last_pitch = attrs[7].val.as_float,
        .last_yaw = attrs[8].val.as_float,
        .follow_uid = attrs[9].val.as_int,
        .follow_pos = attrs[10].val.as_vec3,
        .heading_prev = attrs[11].val.as_float,
        .heading = attrs[12].val.as_float,
    };
    CHK_TRUE_RET(Pose_CurveLoad(&pan.curve, stream));
    s_pan = pan;
    return true;
}
