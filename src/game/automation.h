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

#ifndef AUTOMATION_H
#define AUTOMATION_H

#include "public/game.h"

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

struct SDL_RWops;

bool G_Automation_Init(void);
void G_Automation_Shutdown(void);

bool G_Automation_AddEntity(uint32_t uid);
void G_Automation_RemoveEntity(uint32_t uid);
/* Tells the automation that what it keeps count of about the unit, or what may
 * let it go idle, has changed: its flags, faction or duty, a post let go, its
 * gathering or building stopped, or a site's command queued */
void G_Automation_NoteChange(uint32_t uid);
/* Whether the tick, once its handlers ran, made the pass over the requests */
bool G_Automation_JobPassTick(uint64_t tick);

/* Hash the automation's state, and its memos of earlier passes, for the determinism checks */
uint64_t G_Automation_DetHash(const char *dump);
uint64_t G_Automation_DetHashMemos(const char *dump);

bool G_Automation_SaveState(struct SDL_RWops *stream);
bool G_Automation_LoadState(struct SDL_RWops *stream);
/* Completes the judging pass under way and forgets what a loaded session starts without */
void G_Automation_SaveBarrier(void);
/* Counts the workers' pools and lists the crews and carts afresh, as a load leaves them */
void G_Automation_Settle(void);
bool G_Automation_SavePriorities(struct SDL_RWops *stream);
bool G_Automation_LoadPriorities(struct SDL_RWops *stream);
/* The node the worker's own search would send it to for the good, or NULL_UID */
uint32_t G_Automation_GatherNode(uint32_t uid, const char *rname);

#endif

