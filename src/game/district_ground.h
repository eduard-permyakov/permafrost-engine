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

#ifndef DISTRICT_GROUND_H
#define DISTRICT_GROUND_H

#include "../map/public/map.h"
#include "../lib/public/pf_math.h"

#include <stdbool.h>

#define DISTRICT_CELL_SIZE  (32.0f)

struct region_link{
    int   to;
    /* In cells, from middle to middle */
    float len;
};

/* A layer of the map as the districts spread over it. A cell of it falls into
 * regions, each a piece of ground one can walk about in without leaving the
 * cell, so that the two sides of a cliff that runs through it are two. Level
 * ground that is shut, as under a rock, is of the region it lies against, or
 * one of its own which a district takes up but does not get across.
 */
struct district_ground{
    vec3_t              map_pos;
    int                 rows, cols;     /* in cells */
    int                 nregions;
    int                *region;         /* per point, a few to a cell's side: or -1 */
    int                *main;           /* per cell: the one of the most ground, or -1 */
    int                *cell;           /* per region */
    bool               *open;           /* per region: whether one can walk on it and across */
    int                *first_link;     /* per region, and one past the last */
    struct region_link *links;
};

bool DistrictGround_Build(struct district_ground *out, const struct map *map, enum nav_layer layer);
/* Copies what DistrictGround_At needs, and no more */
bool DistrictGround_CopyPlaces(struct district_ground *dst, const struct district_ground *src);
void DistrictGround_Free(struct district_ground *ground);

/* Whether the tile is a cliff's face: no ground of the layer's, but for what
 * can be walked at the foot or the top of it
 */
bool DistrictGround_Steep(const struct tile *tile);
/* The region right at the position, or -1 where there is none: out on the
 * water, for the layer of the ground
 */
int  DistrictGround_Exact(const struct district_ground *ground, vec2_t pos);
/* The same, with the cell's main one where there is none */
int  DistrictGround_At(const struct district_ground *ground, vec2_t pos);

#endif

