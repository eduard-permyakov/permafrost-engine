/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2024 Eduard Permyakov 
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

#ifndef GARRISON_H
#define GARRISON_H

#include "public/game.h"

#include <stdbool.h>
#include <stdint.h>

struct map;
struct SDL_RWops;

bool G_Garrison_Init(const struct map *map);
void G_Garrison_Shutdown(void);
/* Hashes the garrisons and those bound for them for the determinism checks */
uint64_t G_Garrison_DetHash(const char *dump);
bool G_Garrison_AddGarrison(uint32_t uid);
void G_Garrison_RemoveGarrison(uint32_t uid);
bool G_Garrison_AddGarrisonable(uint32_t uid);
void G_Garrison_RemoveGarrisonable(uint32_t uid);
int  G_Garrison_CurrContextualAction(void);
bool G_Garrison_InTargetMode(void);
void G_Garrison_Stop(uint32_t uid);
void G_Garrison_GetUnits(uint32_t uid, vec_entity_t *out);
void G_Garrison_GetDefenders(uint32_t uid, vec_entity_t *out);
/* The defenders of a fallen building come out onto the nearest free tiles about it, on the land
 * they went in from; those there is no room for are written to 'out_left' 
 */
void G_Garrison_SpillDefenders(uint32_t garrisonable, vec_entity_t *out_left);
bool G_Garrison_EjectIngredients(uint32_t garrisonable);
void G_Garrison_ClearGarrison(uint32_t uid);
bool G_Garrison_SaveState(struct SDL_RWops *stream);
bool G_Garrison_LoadState(struct SDL_RWops *stream);

#endif

