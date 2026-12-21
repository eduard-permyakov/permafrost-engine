/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2023 Eduard Permyakov 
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

#ifndef FORMATION_H
#define FORMATION_H

#include "public/movement.h"
#include "../lib/public/pf_math.h"
#include "../nav/public/nav.h"

/* The layout of a box formation: a set of concentric square shells, one per
 * unit group, with the highest-priority group forming the outer wall and the
 * lowest-priority one the solid core.
 *
 * A shell is described by the side of its bounding square and the side of the
 * unused square at its centre, which is the bounding square of the next shell
 * inwards. Both share a parity, so shells are concentric with an integer inset
 * of (outer_side - side) / 2 cells.
 *
 * Cell grids are row-major and follow the formation convention that row
 * (side - 1) is the front row and row 0 the back row.
 */

/* The box is abandoned in favour of a rank layout past this side, bounding a
 * selection made up of pathologically many distinct unit types.
 */
#define MAX_BOX_SIDE (47)

struct box_shell{
    int side;
    int hole;
};

/* A formation's share of an order for more units than one holds */
struct formation_part{
    vec_entity_t ents;
    vec2_t       target;
};

/* Shares the units out in blocks of a kind, standing abreast in lines by the
 * kinds' priorities, the foremost line's middle at the target. Units that fit
 * one formation make a single part with the order's own target. Returns the
 * number of parts, to be freed with Move_Formation_FreeParts.
 */
size_t         Move_Formation_Split(const vec_entity_t *ents, vec2_t target, vec2_t orientation,
                                    enum formation_type type, struct formation_part **out);
void           Move_Formation_FreeParts(struct formation_part *parts, size_t nparts);
/* The pace of the slowest of the units */
float          Move_Formation_SlowestSpeed(const vec_entity_t *ents);
/* The formation goes no faster than 'max_speed' */
void           Move_Formation_Create(vec2_t target, vec2_t orientation,
                                     const vec_entity_t *ents, enum formation_type type, 
                                     float max_speed);
void           Move_Formation_RemoveUnit(uint32_t uid);

bool           Move_Formation_InRangeOfCell(uint32_t uid);
bool           Move_Formation_CanUseArrivalField(uint32_t uid);
vec2_t         Move_Formation_DesiredArrivalVelocity(uint32_t uid);
vec2_t         Move_Formation_ApproximateDesiredArrivalVelocity(uint32_t uid);
bool           Move_Formation_AssignmentReady(uint32_t uid);
void           Move_Formation_ConcedeCell(uint32_t uid);
bool           Move_Formation_AssignedToCell(uint32_t uid);
vec2_t         Move_Formation_CellPosition(uint32_t uid);
void           Move_Formation_UpdateFieldIfNeeded(uint32_t uid);
float          Move_Formation_Speed(uint32_t uid);
enum formation_type Move_Formation_Type(formation_id_t fid);

vec2_t         Move_Formation_DragForce(uint32_t uid);

/* All the per-entity formation state read by the movement submit loop,
 * resolved with a single set of lookups. Returns false (and sets fid to
 * NULL_FID) when the entity is not part of a formation.
 */
struct formation_submit_state{
    formation_id_t fid;
    bool           assignment_ready;
    bool           assigned_to_cell;
    bool           in_range_of_cell;
    bool           arrived_at_cell;
    /* Whether the cells in front of this unit's are taken, so it may take its
     * own, and whether its own side has walled it out of its cell.
     */
    bool           may_park;
    bool           straggler;
    vec2_t         cohesion_force;
    vec2_t         alignment_force;
    vec2_t         drag_force;
    quat_t         target_orientation;
    float          speed;
};

bool           Move_Formation_SubmitStateGather(uint32_t uid, struct formation_submit_state *out);
void           Move_Formation_SetGatherActive(bool active);
/* Finishes the cell field work under way: it reads the navigation snapshot it
 * was given, whose shared view a publish of the map's changes would rewrite
 */
void           Move_Formation_FinishSnapshotReaders(void);
/* Finishes the assignment and cell field work under way and takes up its
 * results and the queued refreshes, then lays the tables out as a load does
 */
void           Move_Formation_SaveBarrier(void);

/* Size one shell per group, from the innermost group outwards. 'counts' is
 * ordered from the outermost group to the innermost and must hold no zeroes.
 * Returns false if the box would grow past MAX_BOX_SIDE.
 */
bool           Move_FormationBox_Shells(const size_t *counts, size_t ngroups, struct box_shell *out);

/* Mark the 'nunits' cells of 'shell' which the group occupies in the
 * (side * side) row-major grid 'out'. Cells are taken ring by ring from the
 * outside in, and front-first within a ring, so a group too small to fill its
 * shell screens the front and leaves its gap at the back centre.
 */
void           Move_FormationBox_Mask(struct box_shell shell, size_t nunits, uint8_t *out);

#endif

