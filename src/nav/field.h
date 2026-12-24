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

#ifndef FIELD_H
#define FIELD_H

#include "public/nav.h"
#include "nav_data.h"
#include "crowd.h"
#include "../lib/public/pf_math.h"
#include "../map/public/tile.h"
#include <stdbool.h>

typedef uint64_t ff_id_t;
struct nav_chunk;
struct nav_private;

struct LOS_field{
    struct coord chunk;
    struct{
        uint8_t visible : 1;
        uint8_t wavefront_blocked : 1;
    }field[FIELD_RES_R][FIELD_RES_C];
};

struct enemies_desc{
    int          faction_id;
    vec3_t       map_pos;
    struct coord chunk;
    /* Guide to the nearest tile from which an enemy is within this reach,
     * rather than to the tiles the enemies stand on. Zero seeks the enemies
     * themselves, which is what a melee unit wants.
     */
    uint16_t     range;
};

struct entity_desc{
    uint32_t     target;
    vec3_t       map_pos;
    /* Position the target occupied when the field was built, letting the
     * per-tick invalidation keep fields whose target has not moved a tile;
     * 'age' bounds how long crowd-induced staleness can persist.
     */
    vec2_t       built_pos;
    uint8_t      age;
    /* Guide to the nearest tile from which the entity is within this reach,
     * rather than to the tiles adjacent to it. Zero keeps the adjacency
     * seeding, which is what a melee surround wants.
     */
    float        range;
    /* Seed the tiles of the target's whole cluster, for a unit of its own side */
    bool         footprint;
};

struct portal_desc{
    const struct portal *port;
    uint16_t             port_iid;
    const struct portal *next;
    uint16_t             next_iid;
    /* Where the way leads on from the next chunk, so that the crossing is
     * made where it is the shortest: PORTAL_AHEAD_NONE, the index of the
     * portal it leaves by, or the part of the chunk the destination is in */
    uint8_t              ahead;
};

/* The destination's part of its chunk, of the PORTAL_AHEAD_PARTS a side it is split in */
#define PORTAL_AHEAD_PARTS      (8)
#define PORTAL_AHEAD_NONE       (0)
#define PORTAL_AHEAD_PORTAL(_i) (1 + (_i))
#define PORTAL_AHEAD_DEST(_r, _c) \
    (1 + MAX_PORTALS_PER_CHUNK + (_r) * PORTAL_AHEAD_PARTS / FIELD_RES_R * PORTAL_AHEAD_PARTS \
                               + (_c) * PORTAL_AHEAD_PARTS / FIELD_RES_C)

struct zone_desc{
    struct tile_desc centre;
    uint16_t         radius;
};

struct field_target{
    enum{
        TARGET_PORTAL,
        TARGET_TILE,
        TARGET_ENEMIES,
        /* Guide to the closest eligible portal. Each set bit represents
         * that the portal at that index is 'eligible'. */
        TARGET_PORTALMASK,
        TARGET_ENTITY,
        /* Guide to the nearest open (passable, unoccupied) tile within a
         * radius of a centre tile. The open tiles are re-derived on every
         * rebuild, so the field self-heals as units settle and block tiles. */
        TARGET_ZONE,
    }type;
    union{
        struct portal_desc   pd;
        struct coord         tile;
        struct enemies_desc  enemies;
        uint64_t             portalmask;
        struct entity_desc   ent;
        struct zone_desc     zone;
    };
    /* Road cells are cheaper (portal and tile targets only) */
    bool roads;
};

struct flow_field{
    struct coord chunk;
    struct field_target target;
    uint8_t patched;   /* blocked tiles filled toward the nearest flowing tile */
    struct{
        uint8_t dir_idx : 4;
        /* A tile the field was seeded from: the destination itself, where
         * the flow reads none. Set by the enemies and entity builds.
         */
        uint8_t goal    : 1;
    }field[FIELD_RES_R][FIELD_RES_C];
};

/* ------------------------------------------------------------------------
 * Get the unique flow field ID for the specified parameters.
 * ------------------------------------------------------------------------
 */
ff_id_t        N_FlowFieldID(struct coord        chunk, 
                             struct field_target target, 
                             enum nav_layer      layer);

/* ------------------------------------------------------------------------
 * Extract the navigation layer from the previously generated flow field ID.
 * ------------------------------------------------------------------------
 */
enum nav_layer N_FlowFieldLayer(ff_id_t id);

/* ------------------------------------------------------------------------
 * Extract the field target type from the previously generated flow field ID.
 * ------------------------------------------------------------------------
 */
int            N_FlowFieldTargetType(ff_id_t id);

/* ------------------------------------------------------------------------
 * Initialize the field to have a 'FD_NONE' direction at every tile. Regions
 * of the field can then be made to guide towards specifid targets with 
 * subsequent calls to the 'Update' family of functions.
 * ------------------------------------------------------------------------
 */
void    N_FlowFieldInit(struct coord       chunk_coord, 
                        struct flow_field *out);

/* ------------------------------------------------------------------------
 * Populate the flow field with directions leading units in the field towards
 * the target. If faction_id is not FACTION_ID_NONE, then tiles blocked by
 * enemy factions will not be considered obstacles.
 * A field to a portal or a tile keeps off the crowded ground of 'crowd', which
 * may be NULL, where there is a way round it.
 * ------------------------------------------------------------------------
 */
void    N_FlowFieldUpdate(struct coord               chunk_coord, 
                          const struct nav_private  *priv, 
                          int                        faction_id,
                          enum nav_layer             layer, 
                          struct field_target        target, 
                          const struct crowd_chunk  *crowd,
                          struct nav_unit_query_ctx *ctx,
                          struct flow_field         *inout_flow);

/* ------------------------------------------------------------------------
 * Rebuild the field to guide the 'local_iid' island toward the nearest tiles
 * reachable from it, used when the target is sealed off by blockers and the
 * normal field comes out wholly empty (which the cheap patch cannot repair).
 * ------------------------------------------------------------------------
 */
void    N_FlowFieldUpdateIslandToNearest(uint16_t                   local_iid,
                                         const struct nav_private  *priv,
                                         enum nav_layer             layer,
                                         int                        faction_id,
                                         struct nav_unit_query_ctx *ctx,
                                         struct flow_field         *inout_flow);

/* ------------------------------------------------------------------------
 * Returns the escape direction for a blocked tile (start) toward the nearest
 * tile carrying a valid flow direction in the field. Read-only: computes one
 * tile hint without copying or flooding the field, so it runs in the parallel
 * desired-velocity phase. Returns FD_NONE if no flow tile is reachable.
 * ------------------------------------------------------------------------
 */
enum flow_dir N_FlowFieldEscapeDir(struct coord start, const struct flow_field *ff);

/* ------------------------------------------------------------------------
 * Fill every blocked (FD_NONE) tile in the field with a direction toward the
 * nearest flowing tile, round the buildings where there is a way, and set the
 * 'patched' flag. Repairs the whole field once rather than per blocked unit.
 * ------------------------------------------------------------------------
 */
void N_FlowFieldPatchBlocked(struct flow_field *ff, const struct nav_chunk *chunk);

/* ------------------------------------------------------------------------
 * Create a line of sight field, indicating which tiles in this chunk are 
 * directly visible from the 'target' tile. If the 'target' tile is not in
 * the current chunk, the previous LOS field along the path must be 
 * supplied in the 'prev_los' argument, so that the visibility information
 * can be carried accross the chunk border. This means that the LOS fields 
 * must be generated starting at the destination chunk (where 'prev_los' is 
 * NULL) and and moving backwards along the path back to the 'source' chunk.
 * ------------------------------------------------------------------------
 */
void    N_LOSFieldCreate(dest_id_t                  id, 
                         struct coord               chunk_coord, 
                         struct tile_desc           target,
                         const struct nav_private  *priv, 
                         vec3_t                     map_pos, 
                         struct nav_unit_query_ctx *ctx,
                         struct LOS_field          *out_los, 
                         const struct LOS_field    *prev_los);

#endif

