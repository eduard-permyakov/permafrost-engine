/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2020-2023 Eduard Permyakov 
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

#ifndef HARVESTER_H
#define HARVESTER_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define DEFAULT_GATHER_SPEED (0)
#define DEFAULT_MAX_CARRY    (0)

struct map;
struct SDL_RWops;

bool G_Harvester_Init(const struct map *map);
void G_Harvester_Shutdown(void);
/* Hash the harvesters' state, and their memos and counts, for the determinism checks */
uint64_t G_Harvester_DetHash(const char *dump);
uint64_t G_Harvester_DetHashMemos(const char *dump);
bool G_Harvester_AddEntity(uint32_t uid);
void G_Harvester_RemoveEntity(uint32_t uid);
void G_Harvester_Stop(uint32_t uid);
/* Sends a builder to fetch what its site lacks; one 'impatient' does not wait on carriers */
bool G_Harvester_SupplyBuilding(uint32_t uid, uint32_t building_uid, bool impatient);
/* Sends a builder to gather what its site lacks and nothing in store can give, and back to build */
bool G_Harvester_GatherForSite(uint32_t uid, uint32_t building_uid);
/* Sends a worker to gather the good at the node nearest the site and bring its loads there while it asks */
bool G_Harvester_GatherGoodFor(uint32_t uid, uint32_t site, const char *rname);
/* The site the worker gathers for, or NULL_UID */
uint32_t G_Harvester_GatheringFor(uint32_t uid);
bool G_Harvester_InTargetMode(void);
int  G_Harvester_CurrContextualAction(void);
bool G_Harvester_GetContextualCursor(char *out, size_t maxout);
void G_Harvester_ClearQueuedCmd(uint32_t uid);
bool G_Harvester_Idle(uint32_t uid);
bool G_Harvester_ReplenishResource(uint32_t harvester, uint32_t resource);
/* The replenishable resource a gatherer gathered out and stays with until it
 * is replenished, or NULL_UID */
uint32_t G_Harvester_Sowing(uint32_t harvester);
/* Fetches for the resource the gatherer stays with, waits by it, or gathers
 * it again once replenished; false when it stays with none */
bool G_Harvester_ResumeSowing(uint32_t harvester);
uint32_t G_Harvester_TransportTarget(uint32_t harvester);
/* The site a builder fetching its materials goes back to build, or NULL_UID */
uint32_t G_Harvester_SupplyingSite(uint32_t harvester);
/* Whether a command for a site is left queued, without which it supplies none */
bool G_Harvester_SiteQueued(uint32_t harvester);
void G_Harvester_UpdateFaction(uint32_t uid);
/* Changes each time what was read of the buildings' reach is let go */
uint64_t G_Harvester_ReachMemoClears(void);
/* What G_Harvester_EnRoute gives for each good on its way to the target, in
 * one look over those bound there: the number of goods, or 'maxout' + 1 where
 * there are more. 'out_stale' tells whether any listed is no longer on its way.
 * Only reads, so that worker threads may ask */
size_t G_Harvester_EnRouteGoods(uint32_t dest, size_t maxout, const char *out_names[], int out_amounts[],
                                bool *out_stale);
/* Forgets the carriers listed for the site that are no longer on their way to it */
void   G_Harvester_DropStaleEnRoute(uint32_t dest);
/* A gatherer brings the load in its hands to 'site', or the nearest site that
 * takes it with NULL_UID, and stops there unless 'and_back' sends it back to
 * gathering. Fails for a carrier on a transport job or a site that does not
 * take the load. */
bool G_Harvester_BringInLoad(uint32_t harvester, uint32_t site, bool and_back);
/* The store a gatherer is taking its load to, or NULL_UID */
uint32_t G_Harvester_DropOffSite(uint32_t harvester);
/* The node of the good a gatherer on the player's order goes on to after an
 * interruption: about the one it was sent to, else about itself */
uint32_t G_Harvester_ResumeNode(uint32_t uid, const char *rname);
uint32_t G_Harvester_GatherNode(uint32_t harvester);
/* Whether the store asks for a good the carrier could fetch it from somewhere */
bool G_Harvester_CanSupply(uint32_t uid, uint32_t storage);

bool G_Harvester_SaveState(struct SDL_RWops *stream);
bool G_Harvester_LoadState(struct SDL_RWops *stream);
/* Forgets the reach memo and lists those bound for each target as a load lists them */
void G_Harvester_SaveBarrier(void);
/* Counts the gatherers afresh, as a load leaves them */
void G_Harvester_Settle(void);

#endif

