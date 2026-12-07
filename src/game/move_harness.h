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

#ifndef MOVE_HARNESS_H
#define MOVE_HARNESS_H

#include "../move/public/movement.h"

#include <stdbool.h>

struct map;
struct SDL_RWops;

bool G_Move_Init(const struct map *map);
void G_Move_Shutdown(void);
void G_Move_FlushWork(void);

void G_Move_SetTickHz(enum movement_hz hz);
int  G_Move_TickRate(void);

/* How far the frame is between the consume the units' display segments
 * start at and the next, and the longest of the segments
 */
float G_Move_RenderAlpha(void);
float G_Move_RenderLag(void);
/* Where a unit is drawn at 'alpha'; false for one drawn where it is
 * simulated. Read-only: safe beside other readers.
 */
bool G_Move_RenderTransformAt(uint32_t uid, float alpha, vec3_t *out_pos, quat_t *out_rot);

bool G_Move_InTargetMode(void);
bool G_Move_InOrderDrag(void);

bool G_Move_SaveState(struct SDL_RWops *stream);
bool G_Move_LoadState(struct SDL_RWops *stream);

#endif
