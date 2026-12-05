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

#ifndef SNAPSHOT_H
#define SNAPSHOT_H

#include "public/game.h"

#include <stdint.h>
#include <stddef.h>

struct kh_footprint_s;

/* Takes the given sections as the world stands now, each shared with the last
 * snapshot that holds it when its source has not changed since, and makes the
 * snapshot the newest. The caller owns the reference returned.
 */
struct world_snapshot *G_Snapshot_Publish(uint32_t sections);
/* Drops the newest snapshot and the sections kept for sharing */
void                   G_Snapshot_Reset(void);
void                   G_Snapshot_Shutdown(void);

/* The tables of a snapshot's sections, for the readers of the game module
 * that take them in the shape of the live ones: they are not to be written.
 */
khash_t(id)           *G_Snapshot_FlagsTable(const struct world_snapshot *snap);
khash_t(id)           *G_Snapshot_FactionIDTable(const struct world_snapshot *snap);
khash_t(pos)          *G_Snapshot_PosTable(const struct world_snapshot *snap);
bg_ent_t              *G_Snapshot_PosGrid(const struct world_snapshot *snap);
khash_t(range)        *G_Snapshot_SelectionRadiusTable(const struct world_snapshot *snap);
khash_t(trans)        *G_Snapshot_TransformTable(const struct world_snapshot *snap);
enum diplomacy_state (*G_Snapshot_DiplomacyTable(const struct world_snapshot *snap))[MAX_FACTIONS];
uint32_t              *G_Snapshot_FogState(const struct world_snapshot *snap, size_t *out_ntiles);
void                  *G_Snapshot_BuildingTable(const struct world_snapshot *snap);
struct kh_footprint_s *G_Snapshot_FootprintTable(const struct world_snapshot *snap);
khash_t(id)           *G_Snapshot_DyingSet(const struct world_snapshot *snap);

#endif
