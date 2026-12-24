/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2018-2026 Eduard Permyakov 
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

#ifndef CROWD_H
#define CROWD_H

#include "nav_data.h"

#include <stdbool.h>
#include <stdint.h>

/* The crowd is told by patches of this many tiles a side */
#define CROWD_PATCH_TILES   (4)
#define CROWD_RES           (FIELD_RES_R / CROWD_PATCH_TILES)

/* How crowded each patch of a chunk is, from 0 for free */
struct crowd_chunk{
    uint8_t level[CROWD_RES][CROWD_RES];
};

/* The men on the move on the ground, by patch, averaged over a few seconds.
 * Fields cost crowded ground more, so that those on their way spread over the
 * free ground beside it. What the fields read of a chunk changes only once its
 * crowd is a different one, and not more often than every few seconds. All is
 * the main thread's, between two movement ticks, but for N_Crowd_At. */
void N_Crowd_Clear(void);
void N_Crowd_Shutdown(void);
/* Whether a sample is due this tick: then N_Crowd_Add is to be called for each
 * man on the move before the N_Crowd_Tick that ends it */
bool N_Crowd_SampleDue(void);
void N_Crowd_Add(int width, int height, struct tile_desc at);
void N_Crowd_Tick(int width, int height, void (*changed)(struct coord chunk, void *arg), void *arg);

/* NULL for a chunk with no crowded patch */
const struct crowd_chunk *N_Crowd_At(int width, struct coord chunk);
uint64_t N_Crowd_DetHash(void);

/* What a step onto the tile costs times */
static inline float n_crowd_factor(const struct crowd_chunk *crowd, int r, int c)
{
    static const float factors[] = {1.0f, 1.5f, 2.25f, 3.0f};
    return crowd ? factors[crowd->level[r / CROWD_PATCH_TILES][c / CROWD_PATCH_TILES]] : 1.0f;
}

#endif
