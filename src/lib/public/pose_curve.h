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

#ifndef POSE_CURVE_H
#define POSE_CURVE_H

#include "pf_math.h"

#include <stdbool.h>
#include <stddef.h>

struct SDL_RWops;

/* A smooth path through poses: cubic in time from each point to the next, with
 * no jump in speed at the points. The angles are in degrees, each within half a
 * turn of the one before it.
 */
struct pose{
    vec3_t pos;
    float  pitch;
    float  yaw;
};

struct pose_point{
    struct pose pose;
    struct pose rate;
    float       time;
};

struct pose_curve{
    size_t             npoints;
    struct pose_point *points;
};

/* 'times' is when each point is passed, from zero and increasing. Without it the
 * legs share 'duration' by their lengths. An eased curve starts and ends at rest.
 */
bool        Pose_CurveInit(struct pose_curve *out, const struct pose *poses, size_t nposes,
                           const float *times, float duration, bool ease);
void        Pose_CurveFree(struct pose_curve *curve);
float       Pose_CurveDuration(const struct pose_curve *curve);
struct pose Pose_CurveAt(const struct pose_curve *curve, float time);

/* 'angle' by whole turns, to within half a turn of 'near' */
float       Pose_Unwrap(float angle, float near);

bool        Pose_CurveSave(const struct pose_curve *curve, struct SDL_RWops *stream);
bool        Pose_CurveLoad(struct pose_curve *out, struct SDL_RWops *stream);

#endif
