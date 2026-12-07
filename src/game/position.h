/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2019-2026 Eduard Permyakov 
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

#ifndef POSITION_H
#define POSITION_H

#include "game_private.h"
#include "../lib/public/pf_math.h"
#include "../lib/public/khash.h"
#include "../lib/public/bitmap_grid.h"

struct map;

bool      G_Pos_Init(const struct map *map);
void      G_Pos_Shutdown(void);
void      G_Pos_Delete(uint32_t uid);
/* The movement step's write of a unit's position or rotation, returning where
 * it stood before. The movement knows of the step already.
 */
bool      G_Pos_SetStep(uint32_t uid, const vec3_t *pos, const quat_t *rot,
                        vec3_t *out_from_pos, quat_t *out_from_rot);
/* Packs the grids written since they were last packed */
void      G_Pos_Cleanup(void);
/* Records how far from its position the entity's box can reach. */
void      G_Pos_SetReach(uint32_t uid, float reach);
uint64_t  G_Pos_DetHash(const char *dump);

bg_ent_t *G_Pos_CopyBitmapGrid(void);
bg_ent_t *G_Pos_CopyBitmapGridInto(bg_ent_t *dst);
/* The grid packed on the main thread may be copied on any thread until it
 * next changes.
 */
void      G_Pos_PackBitmapGrid(void);
bg_ent_t *G_Pos_CopyPackedBitmapGridInto(bg_ent_t *dst);
void      G_Pos_DestroyBitmapGrid(bg_ent_t *tree);
int       G_Pos_EntsInCircleWithPredFrom(bg_ent_t *tree, khash_t(id) *flags, 
                                         vec2_t xz_point, float range, 
                                         uint32_t *out, size_t maxout,
                                         bool (*predicate)(uint32_t ent, void *arg), void *arg);
uint32_t  G_Pos_NearestWithPredFrom(bg_ent_t *tree, khash_t(pos) *positions,
                                    khash_t(id) *flags, vec2_t xz_point,
                                    bool (*predicate)(uint32_t ent, void *arg), void *arg,
                                    float max_range);
/* As G_Pos_NearestWithPredFrom, for a caller with its own copy of the entities:
 * 'xz_of' gives a candidate's position, or turns it down
 */
uint32_t  G_Pos_NearestWithPredVia(bg_ent_t *tree, vec2_t xz_point,
                                   bool (*xz_of)(uint32_t ent, void *arg, vec2_t *out),
                                   bool (*predicate)(uint32_t ent, void *arg), void *arg,
                                   float max_range);

khash_t(pos) *G_Pos_CopyTable(void);
khash_t(pos) *G_Pos_CopyTableInto(khash_t(pos) *dst);
/* Brings dst, a copy that holds what its mark says, up to the table */
khash_t(pos) *G_Pos_CopyTableSince(khash_t(pos) *dst, struct kh_dirty_mark *mark);
/* Change counter of the position table and grid, moved by every write to them */
uint64_t      G_Pos_Gen(void);

void      G_Pos_Garrison(uint32_t uid);
void      G_Pos_Ungarrison(uint32_t uid, vec3_t pos);

#endif

