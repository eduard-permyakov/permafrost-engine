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

#ifndef NAV_PRIVATE_H
#define NAV_PRIVATE_H

#include "public/nav.h"
#include "nav_data.h"
#include "../map/public/tile.h"
#include "../lib/public/khash.h"

#include <stddef.h>

__KHASH_TYPE(coord, khint32_t, struct coord)
__KHASH_TYPE(softref, khint64_t, uint16_t)

struct portal;
struct fieldcache_ctx;
struct pf_cow_region;

struct nav_private{
    size_t                 width, height;
    struct nav_chunk      *chunks[NAV_LAYER_MAX];
    /* Copy-on-write backing for the chunk buffer (live context only; NULL in
     * reader-view snapshot contexts). The live nav mutates the private writer
     * view; snapshots read the canonical view, refreshed by N_PublishLive. */
    struct pf_cow_region  *cow;
    /* Shared field-cache singleton (owned by fieldcache.c); identical in every context. */
    struct fieldcache_ctx *fieldcache;
    /* Data used for fieldcache invalidation */
    khash_t(coord)        *dirty_chunks[NAV_LAYER_MAX];
    /* Chunks whose road cells changed since the last update, on every ground 
     * layer alike. Their portals are rebuilt by the next N_Update. */
    khash_t(coord)        *road_dirty;
    /* The reference count of every faction's reservation of every tile
     * that has one, behind the chunks' 'soft_blocks' bits. */
    khash_t(softref)      *soft_refs;
    /* For every island, the lowest of those it touches at a corner, itself
     * among them, straight or by way of others: none outside them can be come
     * upon by a search over open ground. Of the live context only. */
    uint16_t              *island_groups[NAV_LAYER_MAX];
    bool                   local_islands_dirty[NAV_LAYER_MAX];
    /* Full-layer edge-state sweep flag: set only by static geometry changes
     * (portal rebuilds, static cutouts, context init/clear). Blocker flips
     * instead set edge_chunks_dirty and are swept incrementally over the
     * dirty_chunks set, which is exact because edge states are chunk-local. */
    bool                   edge_states_dirty[NAV_LAYER_MAX];
    bool                   edge_chunks_dirty[NAV_LAYER_MAX];
    /* State for unit queries, used to store a snapshot of the unit gamestate so 
     * that it can be queried asynchronously. */
    struct nav_unit_query_ctx *unit_query_ctx;
    /* Bit per nav_layer marking which layers hold real chunk data. Every bit is
     * set for the live context; a clone restricted to a subset of layers clears
     * the rest so that blocker updates cannot touch chunks it never populated. */
    uint16_t               layer_mask;
    /* Inclusive chunk rectangle holding real data, for the same reason as
     * 'layer_mask'. Spans the whole map in the live context. */
    struct nav_window      window;
};

#define NAV_LAYER_MASK_ALL ((uint16_t)((1u << NAV_LAYER_MAX) - 1))

/* Resolve a position-independent portal reference within a layer. */
static inline struct portal *n_portal(const struct nav_private *priv,
                                      enum nav_layer layer, portal_ref ref)
{
    if(ref == PORTAL_REF_NONE)
        return NULL;
    return &priv->chunks[layer][ref >> PORTAL_REF_PORTAL_BITS]
                .portals[ref & PORTAL_REF_PORTAL_MASK];
}

enum nav_layer N_DestLayer(dest_id_t id);
int            N_DestFactionID(dest_id_t id);

bool           N_PortalReachableFromIsland(const struct portal *port, uint16_t liid,
                                           const struct nav_chunk *chunk);
bool           N_PortalReachableFromTile(const struct portal *port, struct coord tile, 
                                         const struct nav_chunk *chunk);

int            N_GridNeighbours(const uint8_t cost_field[FIELD_RES_R][FIELD_RES_C], 
                                const uint8_t road[FIELD_RES_R][FIELD_RES_C], struct coord coord, 
                                struct coord out_neighbours[], float out_costs[]);
/* The cost of the cheapest cell on the map: ROAD_COST_FACTOR once it has a road, 
 * else 1. Scales the distance estimates so that they stay admissible. */
float          N_MinCellCost(void);

uint16_t       N_ClosestPathableLocalIsland(const struct nav_private *priv, const struct nav_chunk *chunk, 
                                            struct tile_desc target);

#endif
