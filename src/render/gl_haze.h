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

#ifndef GL_HAZE_H
#define GL_HAZE_H

#include <stdbool.h>

struct camera;
struct scene_haze;
struct scene_borders;

void R_GL_Haze_Shutdown(void);

/* Takes the frame's haze, ahead of anything that is drawn in it */
void R_GL_Haze_Begin(const struct camera *cam, const struct scene_haze *haze,
                     const struct scene_borders *borders);

/* Sets the haze uniforms of the programs that draw it themselves. Off, they
 * draw without any.
 */
void R_GL_Haze_SetUniforms(bool on);

/* Fades what has been drawn so far to the horizon by its distance, and what 
 * is around the map by how far out it is. An orthographic view has no 
 * horizon, and only has the latter.
 */
void R_GL_Haze_Draw(void);

#endif
