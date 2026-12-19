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

#define MEM_FILE_SYS MEM_SYS_LIB
#define MEM_FILE_SUB MEM_SUB_LIB_POSE_CURVE

#include "public/pose_curve.h"
#include "public/attr.h"
#include "../perf/public/mem.h"

#include <SDL.h>
#include <assert.h>
#include <math.h>
#include <string.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_LIB, MEM_SUB_LIB_POSE_CURVE)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_LIB, MEM_SUB_LIB_POSE_CURVE)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_LIB, MEM_SUB_LIB_POSE_CURVE)

#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define MAX(a, b)           ((a) > (b) ? (a) : (b))
#define ARR_SIZE(a)         (sizeof(a)/sizeof((a)[0]))
#define MAX_POINTS          (65536)
/* How much of a leg's length a degree of turning counts for */
#define TURN_LENGTH         (1.0f)

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static float leg_length(const struct pose *a, const struct pose *b)
{
    vec3_t from = a->pos, to = b->pos, delta;
    PFM_Vec3_Sub(&to, &from, &delta);
    return PFM_Vec3_Len(&delta)
         + TURN_LENGTH * MAX(fabsf(b->pitch - a->pitch), fabsf(b->yaw - a->yaw));
}

static struct pose leg_rate(const struct pose_point *a, const struct pose_point *b)
{
    float dt = b->time - a->time;
    return (struct pose){
        .pos = {
            (b->pose.pos.x - a->pose.pos.x) / dt,
            (b->pose.pos.y - a->pose.pos.y) / dt,
            (b->pose.pos.z - a->pose.pos.z) / dt
        },
        .pitch = (b->pose.pitch - a->pose.pitch) / dt,
        .yaw = (b->pose.yaw - a->pose.yaw) / dt
    };
}

/* An angle's rate through a point, such that it does not swing past the points */
static float angle_rate(float rate, float before, float after)
{
    if(before * after <= 0.0f)
        return 0.0f;
    float most = 3.0f * MIN(fabsf(before), fabsf(after));
    return MIN(MAX(rate, -most), most);
}

/* The speed through a point is held to what the slower of its legs can take up
 * without the path looping back on itself
 */
static vec3_t velocity_limited(vec3_t vel, vec3_t before, vec3_t after)
{
    float len = PFM_Vec3_Len(&vel);
    float most = 2.0f * MIN(PFM_Vec3_Len(&before), PFM_Vec3_Len(&after));
    if(len > most) {
        PFM_Vec3_Scale(&vel, most / len, &vel);
    }
    return vel;
}

static struct pose end_rate(struct pose leg, struct pose inner)
{
    struct pose ret = {
        .pos = {
            1.5f * leg.pos.x - 0.5f * inner.pos.x,
            1.5f * leg.pos.y - 0.5f * inner.pos.y,
            1.5f * leg.pos.z - 0.5f * inner.pos.z
        },
        .pitch = angle_rate(1.5f * leg.pitch - 0.5f * inner.pitch, leg.pitch, leg.pitch),
        .yaw = angle_rate(1.5f * leg.yaw - 0.5f * inner.yaw, leg.yaw, leg.yaw)
    };
    ret.pos = velocity_limited(ret.pos, leg.pos, leg.pos);
    return ret;
}

static void set_rates(struct pose_curve *curve, bool ease)
{
    struct pose_point *pts = curve->points;
    size_t n = curve->npoints;

    for(size_t i = 1; i + 1 < n; i++) {

        struct pose a = leg_rate(&pts[i - 1], &pts[i]);
        struct pose b = leg_rate(&pts[i], &pts[i + 1]);
        float ta = pts[i].time - pts[i - 1].time;
        float tb = pts[i + 1].time - pts[i].time;
        float wa = tb / (ta + tb), wb = ta / (ta + tb);

        vec3_t vel = {
            wa * a.pos.x + wb * b.pos.x,
            wa * a.pos.y + wb * b.pos.y,
            wa * a.pos.z + wb * b.pos.z
        };
        pts[i].rate.pos = velocity_limited(vel, a.pos, b.pos);
        pts[i].rate.pitch = angle_rate(wa * a.pitch + wb * b.pitch, a.pitch, b.pitch);
        pts[i].rate.yaw = angle_rate(wa * a.yaw + wb * b.yaw, a.yaw, b.yaw);
    }

    if(ease || n < 2)
        return;

    struct pose first = leg_rate(&pts[0], &pts[1]);
    struct pose last = leg_rate(&pts[n - 2], &pts[n - 1]);
    pts[0].rate = (n == 2) ? first : end_rate(first, pts[1].rate);
    pts[n - 1].rate = (n == 2) ? last : end_rate(last, pts[n - 2].rate);
}

static void share_duration(struct pose_curve *curve, float duration)
{
    struct pose_point *pts = curve->points;
    size_t nlegs = curve->npoints - 1;

    double total = 0.0;
    for(size_t i = 0; i < nlegs; i++) {
        total += leg_length(&pts[i].pose, &pts[i + 1].pose);
    }
    /* A leg that goes nowhere still needs some time, as the rates divide by it */
    double least = (total > 0.0) ? total / nlegs * 0.001 : 1.0;
    total += least * nlegs;

    double passed = 0.0;
    for(size_t i = 0; i < nlegs; i++) {
        passed += leg_length(&pts[i].pose, &pts[i + 1].pose) + least;
        pts[i + 1].time = duration * (passed / total);
    }
    pts[nlegs].time = duration;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool Pose_CurveInit(struct pose_curve *out, const struct pose *poses, size_t nposes,
                    const float *times, float duration, bool ease)
{
    assert(nposes >= 2 && nposes <= MAX_POINTS);

    out->npoints = nposes;
    out->points = PF_CALLOC(nposes, sizeof(struct pose_point));
    if(!out->points) {
        out->npoints = 0;
        return false;
    }

    for(size_t i = 0; i < nposes; i++) {
        struct pose_point *pt = &out->points[i];
        pt->pose = poses[i];
        if(i > 0) {
            pt->pose.yaw = Pose_Unwrap(pt->pose.yaw, out->points[i - 1].pose.yaw);
        }
        if(times) {
            pt->time = times[i];
        }
    }
    if(!times) {
        share_duration(out, duration);
    }
    set_rates(out, ease);
    return true;
}

void Pose_CurveFree(struct pose_curve *curve)
{
    PF_FREE(curve->points);
    memset(curve, 0, sizeof(*curve));
}

float Pose_CurveDuration(const struct pose_curve *curve)
{
    return curve->npoints ? curve->points[curve->npoints - 1].time : 0.0f;
}

struct pose Pose_CurveAt(const struct pose_curve *curve, float time)
{
    assert(curve->npoints >= 2);
    const struct pose_point *pts = curve->points;
    size_t n = curve->npoints;

    if(time <= 0.0f)
        return pts[0].pose;
    if(time >= pts[n - 1].time)
        return pts[n - 1].pose;

    size_t lo = 0, hi = n - 1;
    while(hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if(pts[mid].time <= time) {
            lo = mid;
        }else{
            hi = mid;
        }
    }

    const struct pose_point *a = &pts[lo], *b = &pts[hi];
    float dt = b->time - a->time;
    float s = (time - a->time) / dt;
    float s2 = s * s, s3 = s2 * s;
    float h00 = 2.0f * s3 - 3.0f * s2 + 1.0f;
    float h10 = (s3 - 2.0f * s2 + s) * dt;
    float h01 = -2.0f * s3 + 3.0f * s2;
    float h11 = (s3 - s2) * dt;

#define HERMITE(_field) (h00 * a->pose._field + h10 * a->rate._field \
                       + h01 * b->pose._field + h11 * b->rate._field)
    return (struct pose){
        .pos = {HERMITE(pos.x), HERMITE(pos.y), HERMITE(pos.z)},
        .pitch = HERMITE(pitch),
        .yaw = HERMITE(yaw)
    };
#undef HERMITE
}

float Pose_Unwrap(float angle, float near)
{
    return near + remainderf(angle - near, 360.0f);
}

bool Pose_CurveSave(const struct pose_curve *curve, struct SDL_RWops *stream)
{
    struct attr npoints = (struct attr){
        .type = TYPE_INT,
        .val.as_int = curve->npoints
    };
    CHK_TRUE_RET(Attr_Write(stream, &npoints, "curve_npoints"));

    for(size_t i = 0; i < curve->npoints; i++) {
        const struct pose_point *pt = &curve->points[i];
        struct attr attrs[] = {
            {.type = TYPE_FLOAT, .val.as_float = pt->time},
            {.type = TYPE_VEC3,  .val.as_vec3 = pt->pose.pos},
            {.type = TYPE_FLOAT, .val.as_float = pt->pose.pitch},
            {.type = TYPE_FLOAT, .val.as_float = pt->pose.yaw},
            {.type = TYPE_VEC3,  .val.as_vec3 = pt->rate.pos},
            {.type = TYPE_FLOAT, .val.as_float = pt->rate.pitch},
            {.type = TYPE_FLOAT, .val.as_float = pt->rate.yaw},
        };
        for(int j = 0; j < ARR_SIZE(attrs); j++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[j], "curve_point"));
        }
    }
    return true;
}

bool Pose_CurveLoad(struct pose_curve *out, struct SDL_RWops *stream)
{
    struct attr attr;
    memset(out, 0, sizeof(*out));

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    CHK_TRUE_RET(attr.val.as_int >= 2 && attr.val.as_int <= MAX_POINTS);

    size_t npoints = attr.val.as_int;
    out->points = PF_CALLOC(npoints, sizeof(struct pose_point));
    CHK_TRUE_RET(out->points);
    out->npoints = npoints;

    const int types[] = {TYPE_FLOAT, TYPE_VEC3, TYPE_FLOAT, TYPE_FLOAT,
                         TYPE_VEC3, TYPE_FLOAT, TYPE_FLOAT};
    for(size_t i = 0; i < npoints; i++) {

        struct attr attrs[ARR_SIZE(types)];
        for(int j = 0; j < ARR_SIZE(types); j++) {
            if(!Attr_Parse(stream, &attrs[j], true) || attrs[j].type != types[j])
                goto fail;
        }
        out->points[i] = (struct pose_point){
            .time = attrs[0].val.as_float,
            .pose = {attrs[1].val.as_vec3, attrs[2].val.as_float, attrs[3].val.as_float},
            .rate = {attrs[4].val.as_vec3, attrs[5].val.as_float, attrs[6].val.as_float}
        };
        if(i > 0 && !(out->points[i].time > out->points[i - 1].time))
            goto fail;
    }
    return true;

fail:
    Pose_CurveFree(out);
    return false;
}
