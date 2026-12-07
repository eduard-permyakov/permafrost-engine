/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2018-2023 Eduard Permyakov 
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

#ifndef GAME_PRIVATE_H
#define GAME_PRIVATE_H

#include "gamestate.h"

struct camera;

enum ctx_action{
    CTX_ACTION_NONE,
    CTX_ACTION_ATTACK,
    CTX_ACTION_NO_ATTACK,
    CTX_ACTION_BUILD,
    CTX_ACTION_GATHER,
    CTX_ACTION_DROP_OFF,
    CTX_ACTION_TRANSPORT,
    CTX_ACTION_GARRISON,
    CTX_ACTION_MAN,
    CTX_ACTION_JOIN_CITY,
    /* What the worker could gather, were it not out of season */
    CTX_ACTION_GATHER_BLOCKED,
};

const khash_t(entity) *G_GetDynamicEntsSet(void);
const khash_t(entity) *G_GetAllEntsSet(void);
/* The entities added since 'cursor', which is moved past them; false when the
 * record no longer reaches back that far, and every active entity is to be
 * looked over instead
 */
bool                   G_EntsAddedSince(uint64_t *cursor, const uint32_t **out, size_t *out_n);

enum ctx_action        G_CurrContextualAction(void);

khash_t(id)           *G_FlagsCopyTable(void);
khash_t(id)           *G_FlagsCopyTableInto(khash_t(id) *dst);
khash_t(id)           *G_FlagsCopyTableSince(khash_t(id) *dst, struct kh_dirty_mark *mark);
khash_t(range)        *G_SelectionRadiusCopyTable(void);
khash_t(range)        *G_SelectionRadiusCopyTableInto(khash_t(range) *dst);
khash_t(range)        *G_SelectionRadiusCopyTableSince(khash_t(range) *dst, struct kh_dirty_mark *mark);
khash_t(id)           *G_FactionIDCopyTable(void);
khash_t(id)           *G_FactionIDCopyTableInto(khash_t(id) *dst);
khash_t(id)           *G_FactionIDCopyTableSince(khash_t(id) *dst, struct kh_dirty_mark *mark);
/* Change counters, moved by every write to the table */
uint64_t               G_FlagsGen(void);
uint64_t               G_SelectionRadiusGen(void);
uint64_t               G_FactionIDGen(void);
/* Hashes the random streams' states for the determinism checks */
uint64_t               G_SimRandDetHash(const char *dump);

khash_t(id)           *G_CopyEntGPUIDMap(void);
khash_t(id)           *G_CopyEntGPUIDMapInto(khash_t(id) *dst);
khash_t(id)           *G_CopyGPUIDEntMap(void);
khash_t(id)           *G_CopyGPUIDEntMapInto(khash_t(id) *dst);
uint32_t               G_GPUIDForEntFrom(khash_t(id) *table, uint32_t uid);
uint32_t               G_EntForGPUIDFrom(khash_t(id) *table, uint32_t gpuid);

void                   G_CopyDiplomacyTableInto(enum diplomacy_state (*dst)[MAX_FACTIONS]);

const struct map      *G_GetMap(void);

#endif

