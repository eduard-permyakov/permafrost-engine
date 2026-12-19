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

#ifndef CAM_PAN_H
#define CAM_PAN_H

#include "../../lib/public/pose_curve.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct camera;
struct SDL_RWops;

/* Smooth moves of the active camera, while it is a free one. There is one at a
 * time, and it goes by the simulation's clock: it is posed for every frame, but
 * starts and ends on ticks, so that a replay sees it end where the recording did.
 */

enum cam_pan_look{
    CAM_PAN_LOOK_NONE,
    CAM_PAN_LOOK_POINT,
    CAM_PAN_LOOK_ENTITY,
};

struct cam_pan_desc{
    /* The points after the camera's own pose, which is the first. There may be
     * none, for a camera that stays in place to look at something.
     */
    const struct pose *points;
    size_t             npoints;
    /* How long it takes to reach each point from the one before, or NULL for the
     * legs to share 'duration_ms' by their lengths
     */
    const float       *leg_ms;
    float              duration_ms;
    enum cam_pan_look  look;
    vec3_t             look_point;
    uint32_t           look_uid;
    /* The points are offsets to the (right, up, front) of this entity as it goes,
     * with their yaw from where it is headed; NULL_UID for points of the map
     */
    uint32_t           follow_uid;
    /* Starts and ends at rest, and turns to what is looked at rather than cut to it */
    bool               ease;
};

/* Returns the pan's ID, or 0 if there is no memory for it. A pan under way is stopped. */
uint32_t CamPan_Start(struct camera *cam, const struct cam_pan_desc *desc);
/* Leaves the camera where it is, or puts it at the pan's end */
void     CamPan_Stop(struct camera *cam, bool finish);
/* The pan under way, or 0 */
uint32_t CamPan_Active(void);
/* Forgets the pan under way with no event raised */
void     CamPan_Clear(void);

/* The named paths of the loaded scene. A point is a pose of one of the scene's
 * cameras and how long it takes to reach it.
 */
#define CAM_PATH_NAME_LEN   (128)
#define CAM_PATH_MAX_POINTS (4096)

struct cam_path_point{
    struct pose pose;
    int         camera;
    float       leg_ms;
};

struct cam_path{
    char                   name[CAM_PATH_NAME_LEN];
    size_t                 npoints;
    struct cam_path_point *points;
};

/* Copies the path, which takes the place of one with the same name */
bool                   CamPan_AddPath(const struct cam_path *path);
size_t                 CamPan_NumPaths(void);
const struct cam_path *CamPan_GetPath(size_t idx);
void                   CamPan_ClearPaths(void);

/* Called on every simulation tick, and for every frame */
void     CamPan_Tick(struct camera *cam);
void     CamPan_Update(struct camera *cam);

bool     CamPan_SaveState(struct SDL_RWops *stream);
bool     CamPan_LoadState(struct SDL_RWops *stream);

#endif
