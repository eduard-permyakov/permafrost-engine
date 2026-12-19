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
#define MEM_FILE_SUB MEM_SUB_GAME_FLIGHT
#include "flight.h"
#include "public/game.h"
#include "../main.h"
#include "../entity.h"
#include "../event/public/event.h"
#include "../lib/public/attr.h"
#include "../lib/public/vec.h"
#include "../lib/public/pose_curve.h"
#include "../perf/public/mem.h"

#include <assert.h>
#include <math.h>
#include <string.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_GAME, MEM_SUB_GAME_FLIGHT)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_GAME, MEM_SUB_GAME_FLIGHT)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_GAME, MEM_SUB_GAME_FLIGHT)

#define ARR_SIZE(a)         (sizeof(a)/sizeof((a)[0]))
#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define MAX(a, b)           ((a) > (b) ? (a) : (b))
#define EPSILON             (1.0f/1024)

/* How far ahead and behind the path is looked at for the way it goes and turns */
#define FACE_TICKS          (3.0f)
#define TURN_TICKS          (20.0f)
/* How fast a turn, in degrees a second, the whole of the bank is for */
#define FULL_BANK_TURN      (45.0f)
#define MAX_CLIMB           (80.0f)

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

struct flight{
    uint32_t          uid;
    struct pose_curve curve;
    uint64_t          start_tick;
    int               duration;
    float             bank;
    /* Over, and kept for a tick more, for its last step to be drawn */
    bool              done;
    /* The last step, which the entity is drawn along until the next */
    vec3_t            from_pos, to_pos;
    quat_t            from_rot, to_rot;
};

VEC_TYPE(flight, struct flight)
VEC_IMPL(static inline, flight, struct flight)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

/* In the order they were started, which is the order they are stepped in */
static vec_flight_t s_flights;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static struct flight *flight_get(uint32_t uid)
{
    for(int i = 0; i < vec_size(&s_flights); i++) {
        if(vec_AT(&s_flights, i).uid == uid)
            return &vec_AT(&s_flights, i);
    }
    return NULL;
}

static void flight_remove(int idx)
{
    Pose_CurveFree(&vec_AT(&s_flights, idx).curve);
    for(int i = idx; i < vec_size(&s_flights) - 1; i++) {
        vec_AT(&s_flights, i) = vec_AT(&s_flights, i + 1);
    }
    s_flights.size--;
}

static vec3_t path_delta(const struct pose_curve *curve, float from, float to)
{
    vec3_t a = Pose_CurveAt(curve, MAX(from, 0.0f)).pos;
    vec3_t b = Pose_CurveAt(curve, MIN(to, Pose_CurveDuration(curve))).pos;
    vec3_t ret;
    PFM_Vec3_Sub(&b, &a, &ret);
    return ret;
}

static float heading_of(vec3_t delta)
{
    return RAD_TO_DEG(atan2(delta.x, delta.z));
}

static float flat_len(vec3_t delta)
{
    return sqrt(delta.x * delta.x + delta.z * delta.z);
}

/* The rotation of an entity that faces along its path and leans into its turns */
static quat_t path_rotation(const struct flight *flight, float time)
{
    const struct pose_curve *curve = &flight->curve;
    vec3_t ahead = path_delta(curve, time - FACE_TICKS, time + FACE_TICKS);
    float flat = flat_len(ahead);
    if(flat < EPSILON)
        return flight->to_rot;

    float climb = RAD_TO_DEG(atan2(ahead.y, flat));
    climb = MIN(MAX(climb, -MAX_CLIMB), MAX_CLIMB);

    float lean = 0.0f;
    vec3_t before = path_delta(curve, time - TURN_TICKS, time);
    vec3_t after = path_delta(curve, time, time + TURN_TICKS);
    if(flat_len(before) > EPSILON && flat_len(after) > EPSILON) {
        float turn = remainderf(heading_of(after) - heading_of(before), 360.0f);
        float rate = turn * SIM_TICK_HZ / TURN_TICKS;
        lean = MIN(MAX(rate / FULL_BANK_TURN, -1.0f), 1.0f) * flight->bank;
    }

    /* A growing heading is a turn to the left, and a positive roll lifts the left side */
    mat4x4_t yaw, pitch, roll, tmp, mat;
    PFM_Mat4x4_MakeRotY(DEG_TO_RAD(heading_of(ahead)), &yaw);
    PFM_Mat4x4_MakeRotX(DEG_TO_RAD(-climb), &pitch);
    PFM_Mat4x4_MakeRotZ(DEG_TO_RAD(-lean), &roll);
    PFM_Mat4x4_Mult4x4(&pitch, &roll, &tmp);
    PFM_Mat4x4_Mult4x4(&yaw, &tmp, &mat);

    quat_t ret;
    PFM_Quat_FromRotMat(&mat, &ret);
    PFM_Quat_Normal(&ret, &ret);
    return ret;
}

static void flight_step(struct flight *flight)
{
    float time = MIN(G_SimTick() - flight->start_tick, flight->duration);
    flight->from_pos = flight->to_pos;
    flight->from_rot = flight->to_rot;
    flight->to_rot = path_rotation(flight, time);
    flight->to_pos = Pose_CurveAt(&flight->curve, time).pos;
    Entity_SetRot(flight->uid, flight->to_rot);
    G_Pos_Set(flight->uid, flight->to_pos);
}

static void notify_finished(uint32_t uid, bool finished)
{
    E_Entity_Notify(EVENT_ENTITY_FLIGHT_FINISHED, uid, (void*)(uintptr_t)finished, ES_ENGINE);
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool G_Flight_Start(uint32_t uid, const vec3_t *points, size_t npoints, const float *leg_ms,
                    float duration_ms, float bank, bool ease)
{
    ASSERT_IN_MAIN_THREAD();
    assert(npoints > 0);

    struct flight flight = {
        .uid = uid,
        .start_tick = G_SimTick(),
        .bank = bank,
        .from_pos = G_Pos_Get(uid),
        .to_pos = G_Pos_Get(uid),
        .from_rot = Entity_GetRot(uid),
        .to_rot = Entity_GetRot(uid)
    };

    bool ret = false;
    struct pose *poses = PF_CALLOC(npoints + 1, sizeof(struct pose));
    float *times = PF_CALLOC(npoints + 1, sizeof(float));
    if(!poses || !times)
        goto out;

    poses[0].pos = flight.to_pos;
    for(size_t i = 0; i < npoints; i++) {
        poses[i + 1].pos = points[i];
        if(leg_ms) {
            times[i + 1] = times[i] + leg_ms[i] * SIM_TICK_HZ / 1000.0f;
        }
    }
    if(!Pose_CurveInit(&flight.curve, poses, npoints + 1, leg_ms ? times : NULL,
        duration_ms * SIM_TICK_HZ / 1000.0f, ease))
        goto out;
    flight.duration = MAX((int)ceilf(Pose_CurveDuration(&flight.curve)), 1);

    struct flight *old = flight_get(uid);
    if(old) {
        /* One flight after another is drawn on from the last one's step */
        flight.from_pos = old->from_pos;
        flight.from_rot = old->from_rot;
        bool done = old->done;
        Pose_CurveFree(&old->curve);
        *old = flight;
        if(!done) {
            notify_finished(uid, false);
        }
    }else if(!vec_flight_push(&s_flights, flight)) {
        Pose_CurveFree(&flight.curve);
        goto out;
    }
    ret = true;

out:
    PF_FREE(poses);
    PF_FREE(times);
    return ret;
}

void G_Flight_Stop(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();
    struct flight *flight = flight_get(uid);
    if(!flight || flight->done)
        return;
    flight->done = true;
    notify_finished(uid, false);
}

bool G_Flight_Active(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();
    const struct flight *flight = flight_get(uid);
    return flight && !flight->done;
}

void G_Flight_Clear(void)
{
    for(int i = 0; i < vec_size(&s_flights); i++) {
        Pose_CurveFree(&vec_AT(&s_flights, i).curve);
    }
    vec_flight_destroy(&s_flights);
    vec_flight_init(&s_flights);
}

void G_Flight_RemoveEntity(uint32_t uid)
{
    for(int i = 0; i < vec_size(&s_flights); i++) {
        if(vec_AT(&s_flights, i).uid == uid) {
            flight_remove(i);
            return;
        }
    }
}

void G_Flight_Tick(void)
{
    ASSERT_IN_MAIN_THREAD();
    for(int i = vec_size(&s_flights) - 1; i >= 0; i--) {
        const struct flight *flight = &vec_AT(&s_flights, i);
        if(flight->done || !G_EntityExists(flight->uid)) {
            flight_remove(i);
        }
    }
    for(int i = 0; i < vec_size(&s_flights); i++) {
        struct flight *flight = &vec_AT(&s_flights, i);
        flight_step(flight);
        if(G_SimTick() - flight->start_tick >= flight->duration) {
            flight->done = true;
            notify_finished(flight->uid, true);
        }
    }
}

bool G_Flight_RenderTransform(uint32_t uid, vec3_t *out_pos, quat_t *out_rot)
{
    if(vec_size(&s_flights) == 0)
        return false;
    const struct flight *flight = flight_get(uid);
    if(!flight)
        return false;

    /* A script may have put it elsewhere since the step */
    vec3_t pos = G_Pos_Get(uid);
    if(pos.x != flight->to_pos.x || pos.y != flight->to_pos.y || pos.z != flight->to_pos.z)
        return false;

    float fraction = G_SimTickFraction();
    vec3_t from = flight->from_pos, to = flight->to_pos, delta;
    PFM_Vec3_Sub(&to, &from, &delta);
    PFM_Vec3_Scale(&delta, fraction, &delta);
    PFM_Vec3_Add(&from, &delta, out_pos);

    quat_t from_rot = flight->from_rot, to_rot = flight->to_rot;
    *out_rot = PFM_Quat_Slerp(&from_rot, &to_rot, fraction);
    return true;
}

bool G_Flight_SaveState(struct SDL_RWops *stream)
{
    struct attr num_flights = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(&s_flights)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_flights, "num_flights"));

    for(int i = 0; i < vec_size(&s_flights); i++) {
        const struct flight *flight = &vec_AT(&s_flights, i);
        struct attr attrs[] = {
            {.type = TYPE_INT,   .val.as_int = flight->uid},
            {.type = TYPE_INT,   .val.as_int = G_SimTick() - flight->start_tick},
            {.type = TYPE_INT,   .val.as_int = flight->duration},
            {.type = TYPE_FLOAT, .val.as_float = flight->bank},
            {.type = TYPE_BOOL,  .val.as_bool = flight->done},
            {.type = TYPE_VEC3,  .val.as_vec3 = flight->from_pos},
            {.type = TYPE_VEC3,  .val.as_vec3 = flight->to_pos},
            {.type = TYPE_QUAT,  .val.as_quat = flight->from_rot},
            {.type = TYPE_QUAT,  .val.as_quat = flight->to_rot},
        };
        for(int j = 0; j < ARR_SIZE(attrs); j++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[j], "flight"));
        }
        CHK_TRUE_RET(Pose_CurveSave(&flight->curve, stream));
    }
    return true;
}

bool G_Flight_LoadState(struct SDL_RWops *stream)
{
    struct attr attr;
    G_Flight_Clear();

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const int num_flights = attr.val.as_int;

    const int types[] = {TYPE_INT, TYPE_INT, TYPE_INT, TYPE_FLOAT, TYPE_BOOL,
                         TYPE_VEC3, TYPE_VEC3, TYPE_QUAT, TYPE_QUAT};
    for(int i = 0; i < num_flights; i++) {

        struct attr attrs[ARR_SIZE(types)];
        for(int j = 0; j < ARR_SIZE(types); j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attrs[j], true));
            CHK_TRUE_RET(attrs[j].type == types[j]);
        }
        struct flight flight = {
            .uid = attrs[0].val.as_int,
            .start_tick = G_SimTick() - attrs[1].val.as_int,
            .duration = attrs[2].val.as_int,
            .bank = attrs[3].val.as_float,
            .done = attrs[4].val.as_bool,
            .from_pos = attrs[5].val.as_vec3,
            .to_pos = attrs[6].val.as_vec3,
            .from_rot = attrs[7].val.as_quat,
            .to_rot = attrs[8].val.as_quat,
        };
        CHK_TRUE_RET(Pose_CurveLoad(&flight.curve, stream));
        if(!vec_flight_push(&s_flights, flight)) {
            Pose_CurveFree(&flight.curve);
            return false;
        }
    }
    return true;
}
