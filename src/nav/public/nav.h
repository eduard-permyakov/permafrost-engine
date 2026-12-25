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

#ifndef NAV_H
#define NAV_H

#include "../../lib/public/pf_math.h"
#include "../../lib/public/khash.h"
#include "../../lib/public/bitmap_grid.h"
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

struct tile;
struct map;
struct obb;
struct map_resolution;
struct camera;
struct tile_desc;

typedef uint32_t dest_id_t;

struct fc_stats{
    unsigned los_used;
    unsigned los_max;
    float    los_hit_rate;
    unsigned los_invalidated;
    unsigned flow_used;
    unsigned flow_max;
    float    flow_hit_rate;
    unsigned flow_invalidated;
    unsigned ffid_used;
    unsigned ffid_max;
    float    ffid_hit_rate;
    unsigned grid_path_used;
    unsigned grid_path_max;
    float    grid_path_hit_rate;
};

/* Pathfinding happens on a per-layer basis. Each layer has 
 * its' own view of the navigation state. For example, passages
 * that are blocked for 3x3 units may not be blocked for 1x1 
 * units, and so forth. Thus, different 'categories' of units
 * may take different paths to the same destination.
 */
enum nav_layer{
    NAV_LAYER_GROUND_1X1,
    NAV_LAYER_GROUND_3X3,
    NAV_LAYER_GROUND_5X5,
    NAV_LAYER_GROUND_7X7,
    NAV_LAYER_WATER_1X1,
    NAV_LAYER_WATER_3X3,
    NAV_LAYER_WATER_5X5,
    NAV_LAYER_WATER_7X7,
    NAV_LAYER_AIR_1X1,
    NAV_LAYER_AIR_3X3,
    NAV_LAYER_AIR_5X5,
    NAV_LAYER_AIR_7X7,
    NAV_LAYER_MAX,
};

/* What a reach field (enemies or entity, with a range) says at a tile */
enum range_field_state{
    RANGE_FIELD_ABSENT,  /* not built, or evicted */
    RANGE_FIELD_VOID,    /* built, nothing to shoot from here */
    RANGE_FIELD_FLOW,    /* leads toward a firing position */
    RANGE_FIELD_AT_GOAL  /* this tile is a firing position */
};

enum flow_dir{
    FD_NONE = 0,
    FD_NW,
    FD_N,
    FD_NE,
    FD_W,
    FD_E,
    FD_SW,
    FD_S,
    FD_SE
};

/* The state needed to derive unit positions and attributes which 
 * are used for construction of some fields such as enemy surround
 * fields. Having a copy/snapshot of this state allows us to perform
 * the queries asynchronously.
 */

struct kh_id_s;
struct kh_pos_s;
struct kh_aabb_s;
struct kh_range_s;
struct kh_footprint_s;
struct bg_ent_s;

struct nav_unit_query_ctx{
    /* Per-entity state */
    struct kh_id_s        *flags;
    struct kh_pos_s       *positions;
    struct bg_ent_s       *postree;
    struct kh_id_s        *faction_ids;
    struct kh_aabb_s      *aabbs;
    void                  *transforms;
    struct kh_range_s     *sel_radiuses;
    /* The buildings each clustered building stands for, as one footprint */
    struct kh_footprint_s *footprints;
    /* Fog of war state for querying visibility */
    bool                   fog_enabled;
    uint32_t              *fog_state;
    /* Auxiliary state for checking entity attributes */
    struct kh_id_s        *dying_set;
    int                  (*diptable)[15];
    uint16_t               player_controllable;
};

#define DEST_ID_INVALID (~((uint32_t)0))

/* A high-level description of what a unit is navigating towards. Used to key
 * the path-request and cached desired-velocity queries.
 */
enum target_kind{
    TARGET_KIND_POINT_SEEK,   /* 'dest_id' encodes the layer and faction */
    TARGET_KIND_ENEMY_SEEK,
    TARGET_KIND_SURROUND,
};

struct target{
    enum target_kind kind;
    union{
        struct{ dest_id_t dest_id; vec2_t dest_xz; }                  point_seek;
        struct{ enum nav_layer layer; int faction_id; float range; } enemy_seek;
        struct{ enum nav_layer layer; int faction_id; uint32_t uid;
                float range; bool footprint; }                        surround;
    };
};

/*###########################################################################*/
/* NAV GENERAL                                                               */
/*###########################################################################*/

/* ------------------------------------------------------------------------
 * Intialize the navigation subsystem.
 * ------------------------------------------------------------------------
 */
bool      N_Init(void);

/* ------------------------------------------------------------------------
 * Clean up resources acquired by 'N_Init'
 * ------------------------------------------------------------------------
 */
void      N_Shutdown(void);

/* ------------------------------------------------------------------------
 * Reset all internal navigation subsystem state.
 * ------------------------------------------------------------------------
 */
void      N_ClearState(void);

/* ------------------------------------------------------------------------
 * Whether paths cross from chunk to chunk where the way beyond the border is 
 * the shortest, rather than at the nearest point of it. Those who prefer the
 * roads do not. On by default.
 * ------------------------------------------------------------------------
 */
void      N_SetLookAhead(bool on);

/* ------------------------------------------------------------------------
 * Whether paths keep off the ground crowded with others on the move, where
 * there is free ground beside it. On by default. Each movement tick, those on
 * the move on the ground are added when a sample is due, and the tick called.
 * From the main thread.
 * ------------------------------------------------------------------------
 */
void      N_SetCrowdSpread(bool on);
bool      N_CrowdSampleDue(void);
void      N_CrowdAdd(void *nav_private, vec3_t map_pos, vec2_t xz_pos);
void      N_CrowdTick(void *nav_private);
uint64_t  N_CrowdDetHash(const char *dump);

/* ------------------------------------------------------------------------
 * Drops what the navigation keeps that changes paths and is not saved: the
 * field cache with its stale marks and detours, the rebuilds running past a
 * tick's join and the invalidations not yet applied. Run from the save flush,
 * so that the saving session goes on from the state a load starts from.
 * ------------------------------------------------------------------------
 */
void      N_SaveBarrier(void);

/* ------------------------------------------------------------------------
 * Numbers the local islands by the blockers of the moment alone. They else
 * keep the numbers they had, which are not saved and which the fields' IDs and
 * the choice of portals go by: run both at a save and at the end of a load.
 * ------------------------------------------------------------------------
 */
void      N_RenumberLocalIslands(void *nav_private);

/* ------------------------------------------------------------------------
 * Once per frame updates of the private navigation data.
 * ------------------------------------------------------------------------
 */
void      N_Update(void *nav_private);
/* Whether the next update has changes to publish to the snapshot's readers */
bool      N_UpdatePending(void *nav_private);

/* ------------------------------------------------------------------------
 * Clear the state of the context.
 * ------------------------------------------------------------------------
 */
void      N_ClearCtx(void *nav_private);

/* ------------------------------------------------------------------------
 * Return a new navigation context for a map, containing pathability
 * information. 'w' and 'h' are the number of chunk columns/rows per map.
 * 'chunk_tiles' holds pointers to tile arrays for every chunk, in 
 * row-major order.
 * ------------------------------------------------------------------------
 */
void     *N_NewCtxForMapData(size_t w, size_t h, size_t chunk_w, size_t chunk_h,
                             const struct tile **chunk_tiles, bool update);

/* ------------------------------------------------------------------------
 * Clean up resources allocated by 'N_NewCtxForMapData'.
 * ------------------------------------------------------------------------
 */
void      N_FreeCtx(void *nav_private);

/* ------------------------------------------------------------------------
 * Render text above a particular map position.
 * ------------------------------------------------------------------------
 */
void      N_RenderOverlayText(const char *text, vec4_t map_pos, 
                              mat4x4_t *model, mat4x4_t *view, mat4x4_t *proj);

/* ------------------------------------------------------------------------
 * Draw a translucent overlay over the map chunk, showing the pathable and 
 * non-pathable regions. 'chunk_x_dim' and 'chunk_z_dim' are the chunk
 * dimensions in OpenGL coordinates.
 * ------------------------------------------------------------------------
 */
void      N_RenderPathableChunk(void *nav_private, mat4x4_t *chunk_model,
                                const struct map *map, int chunk_r, int chunk_c,
                                enum nav_layer layer);

/* ------------------------------------------------------------------------
 * Renders a flow field that will steer entities to the destination id for
 * the specified chunk. If the desired flow field is not in the cache, no 
 * action will take place.
 * ------------------------------------------------------------------------
 */
void      N_RenderPathFlowField(void *nav_private, const struct map *map, 
                                mat4x4_t *chunk_model, int chunk_r, int chunk_c, 
                                dest_id_t id);

/* ------------------------------------------------------------------------
 * Debug rendering of the 'Line of Sight' field from a particular
 * destination tile. Tiles that are directly visible from this tile without
 * an obstruction blocking the way are highlighted in a different color.
 * ------------------------------------------------------------------------
 */
void      N_RenderLOSField(void *nav_private, const struct map *map, mat4x4_t *chunk_model, 
                           int chunk_r, int chunk_c, dest_id_t id);

/* ------------------------------------------------------------------------
 * Debug rendering of the fields that guide enemies in combat to their 
 * targets. 
 * ------------------------------------------------------------------------
 */
void      N_RenderEnemySeekField(void *nav_private, const struct map *map, 
                                 mat4x4_t *chunk_model, int chunk_r, int chunk_c, 
                                 enum nav_layer layer, int faction_id);

/* ------------------------------------------------------------------------
 * Debug rendering of a flock's shared arrival field (a goal-centred zone of
 * open tiles) for a single chunk.
 * ------------------------------------------------------------------------
 */
void      N_RenderGroupArrivalField(void *nav_private, vec3_t map_pos, mat4x4_t *chunk_model,
                                    int chunk_r, int chunk_c, enum nav_layer layer,
                                    vec2_t centre_pos, uint16_t radius, dest_id_t dest_id);

/* ------------------------------------------------------------------------
 * Debug rendering of the fields that guide enemies towards an entity.
 * ------------------------------------------------------------------------
 */
void      N_RenderSurroundField(void *nav_private, const struct map *map, 
                                mat4x4_t *chunk_model, int chunk_r, int chunk_c, 
                                enum nav_layer layer, uint32_t ent, float range);

/* ------------------------------------------------------------------------
 * Debug rendering to show which navigation tiles are currently occupied
 * by 'stationary' entities. Occupied tiles will be red, others will be green.
 * ------------------------------------------------------------------------
 */
void      N_RenderNavigationBlockers(void *nav_private, const struct map *map, 
                                     mat4x4_t *chunk_model, int chunk_r, int chunk_c,
                                     enum nav_layer layer);

/* ------------------------------------------------------------------------
 * Render the tiles under the OBB on which buildings can be placed. Buildable
 * tiles are those that are pathable, explored by the player, and not currently
 * blocked. See N_ObjectBuildable for 'faction_id'.
 * ------------------------------------------------------------------------
 */
void      N_RenderBuildableTiles(void *nav_private, const struct map *map, 
                                 mat4x4_t *chunk_model, int chunk_r, int chunk_c, 
                                 const struct obb *obb, enum nav_layer layer,
                                 bool blocked, bool allows_shore, int faction_id, bool blocked_on_top);

/* ------------------------------------------------------------------------
 * Debug rendering to show the 'cover' attribute of every map tile.
 * TILE_COVER_GRASS_FULL tiles are green, TILE_COVER_GRASS_SPARSE tiles are
 * yellow, and TILE_COVER_NONE tiles are red.
 * ------------------------------------------------------------------------
 */
void      N_RenderMapCover(void *nav_private, const struct map *map,
                           mat4x4_t *chunk_model, int chunk_r, int chunk_c);

/* ------------------------------------------------------------------------
 * Debug rendering to show the portals between chunks. 'Active' portals
 * are green and 'blocked' portals are red.
 * ------------------------------------------------------------------------
 */
void      N_RenderNavigationPortals(void *nav_private, const struct map *map,
                                    mat4x4_t *chunk_model, int chunk_r, int chunk_c,
                                    enum nav_layer layer);

/* ------------------------------------------------------------------------
 * Debug rendering to show the global island ID over every navigation tile.
 * ------------------------------------------------------------------------
 */
void      N_RenderIslandIDs(void *nav_private, const struct map *map, 
                            const struct camera *cam, mat4x4_t *chunk_model, 
                            int chunk_r, int chunk_c, enum nav_layer layer);

/* ------------------------------------------------------------------------
 * Debug rendering to show the local island ID over every navigation tile.
 * ------------------------------------------------------------------------
 */
void      N_RenderLocalIslandIDs(void *nav_private, const struct map *map, 
                                 const struct camera *cam, mat4x4_t *chunk_model, 
                                 int chunk_r, int chunk_c, enum nav_layer layer);

/* ------------------------------------------------------------------------
 * Make an impassable region in the cost field, completely covering the 
 * specified OBB.
 * ------------------------------------------------------------------------
 */
void      N_CutoutStaticObject(void *nav_private, vec3_t map_pos, 
                               const struct obb *obb);

/* ------------------------------------------------------------------------
 * Update portals and the links between them after there have been 
 * changes to the cost field, as new obstructions could have closed off 
 * paths or removed obstructions could have opened up new ones.
 * ------------------------------------------------------------------------
 */
void      N_UpdatePortals(void *nav_private);

/* ------------------------------------------------------------------------
 * Marks the cells whose centres lie inside the rectangle as being under 
 * a road (or no longer), which makes them cheaper to cross on the ground 
 * layers. The portals follow on the next N_Update.
 * ------------------------------------------------------------------------
 */
void      N_SetRoadCells(void *nav_private, vec3_t map_pos, vec2_t xz_min, 
                         vec2_t xz_max, bool on);

/* ------------------------------------------------------------------------
 * Whether the point is on a road and if so, how far the road reaches from 
 * it along 'across' (right) and against it (left), up to 'max_dist'.
 * ------------------------------------------------------------------------
 */
bool      N_RoadSpan(void *nav_private, vec3_t map_pos, vec2_t xz, vec2_t across,
                     float max_dist, float *out_left, float *out_right);

/* ------------------------------------------------------------------------
 * Whether the point is on a road.
 * ------------------------------------------------------------------------
 */
bool      N_OnRoad(void *nav_private, vec3_t map_pos, vec2_t xz);

/* ------------------------------------------------------------------------
 * Update the islands (sets of tiles which are reachable from one another)
 * information after there have been changes to the cost field.
 * ------------------------------------------------------------------------
 */
void      N_UpdateIslandsField(void *nav_private);

/* ------------------------------------------------------------------------
 * Returns a unique ID that is used to associated all flow fields guiding 
 * to this (at tile granularity) position.
 * ------------------------------------------------------------------------
 */
dest_id_t N_DestIDForPos(void *nav_private, vec3_t map_pos, vec2_t xz_pos, 
                         enum nav_layer layer);

/* ------------------------------------------------------------------------
 * Like N_DestIDForPos, but the path for this ID will not consider combatable
 * entities that are enemies of specified faction as blockers. (It is expected 
 * that entities following these paths will attack any nearby entities.
 * ------------------------------------------------------------------------
 */
dest_id_t N_DestIDForPosAttacking(void *nav_private, vec3_t map_pos, vec2_t xz_pos, 
                                  enum nav_layer layer, int faction_id);

/* ------------------------------------------------------------------------
 * Returns true if the specified path ID corresponds to an 'attacking' path.
 * ------------------------------------------------------------------------
 */
bool     N_DestIDIsAttacking(dest_id_t id);

/* ------------------------------------------------------------------------
 * The same destination, for a path that prefers the roads. Paths of other
 * IDs ignore them. IDs on layers without roads are returned unchanged.
 * ------------------------------------------------------------------------
 */
dest_id_t N_DestIDWithRoads(dest_id_t id);

/* ------------------------------------------------------------------------
 * Whether the path for this ID prefers the roads.
 * ------------------------------------------------------------------------
 */
bool      N_DestUsesRoads(dest_id_t id);

/* ------------------------------------------------------------------------
 * Generate the required flowfield and LOS sectors for moving towards the 
 * specified destination.
 * Returns true, if pathing is possible. In that case, 'out_dest_id' will
 * be set to a handle that can be used to query relevant fields.
 * ------------------------------------------------------------------------
 */
bool      N_RequestPath(void *nav_private, vec2_t xz_src, 
                        vec2_t xz_dest, vec3_t map_pos, 
                        enum nav_layer layer, dest_id_t *out_dest_id);

/* ------------------------------------------------------------------------
 * Like N_RequestPath, but the path for this ID will not consider combatable
 * entities that are enemies of specified faction as blockers. (It is expected 
 * that entities following these paths will attack any nearby entities.
 * ------------------------------------------------------------------------
 */
bool      N_RequestPathAttacking(void *nav_private, vec2_t xz_src, 
                                 vec2_t xz_dest, int faction_id,
                                 vec3_t map_pos, enum nav_layer layer, 
                                 dest_id_t *out_dest_id);

/* ------------------------------------------------------------------------
 * Read a flock's shared arrival (TARGET_ZONE) field at 'curr_pos'. Returns
 * false if the field isn't cached for the position's chunk (caller should
 * fall back to the goal dest-field). On success, '*out_vel' is the flow
 * direction toward the nearest open slot, and '*out_at_slot' is true when
 * 'curr_pos' is on an open slot (a cost-zero sink within the disc).
 * ------------------------------------------------------------------------
 */
bool   N_DesiredGroupArrivalVelocity(vec2_t curr_pos, void *nav_private, enum nav_layer layer,
                                     vec3_t map_pos, vec2_t centre_pos, uint16_t radius,
                                     vec2_t *out_vel, bool *out_at_slot);

/* ------------------------------------------------------------------------
 * Read-only test of what the field 'target' needs (for the chunk holding
 * 'xz') lacks: nothing, a build that is under way and lands at this tick's
 * join, a refresh of one still served, or the field itself. Performs no
 * cache mutation and no building.
 * ------------------------------------------------------------------------
 */
enum nav_path_need{
    PATH_NEED_NONE,
    PATH_NEED_PENDING,
    PATH_NEED_REFRESH,
    PATH_NEED_FIELD
};
enum nav_path_need N_PathNeed(void *nav_private, vec3_t map_pos, struct target target, vec2_t xz);

/* ------------------------------------------------------------------------
 * Returns the desired velocity for 'target' at 'xz', reading only the cached
 * field (guaranteed read-only). The field is expected to be present (warmed by
 * a prior path request); returns a zero vector if it is not.
 * ------------------------------------------------------------------------
 */
vec2_t N_DesiredVelocityForTargetCached(void *nav_private, vec3_t map_pos, struct target target, vec2_t xz);

/* ------------------------------------------------------------------------
 * Walks the cached enemy-seek field from 'xz', summing the octile step lengths
 * until the flow ends, leaves the chunk or hits 'max_steps' (read-only). Returns
 * false when there is no field or no flow at the start tile; 'out_end_xz' is
 * the centre of the last tile reached.
 * ------------------------------------------------------------------------
 */
bool   N_FlowFieldPathLength(void *nav_private, vec3_t map_pos, struct target target, vec2_t xz,
                             int max_steps, float *out_len, vec2_t *out_end_xz, bool *out_capped);
/* Raw flow direction of the tile under xz in the cached field, -1 if none */
int    N_FlowFieldDirAt(void *nav_private, vec3_t map_pos, struct target target, vec2_t xz);
/* Centres of impassable or blocker-occupied tiles within reach of xz;
 * out_nterrain (optional) reports how many are terrain-impassable.
 */
int    N_BlockedTilesAround(void *nav_private, vec3_t map_pos, int layer, vec2_t xz,
                            float reach, vec2_t *out_centres, int max, int *out_nterrain);
/* Whether each of the dim x dim tiles of the layer from the global tile
 * (row0, col0) is pathable and blocked, as N_PositionPathable and
 * N_PositionBlocked answer for points on them: two bits per tile, row-major,
 * pathable the low one. Tiles off the map are neither.
 */
void   N_TilePatch(void *nav_private, int layer, int row0, int col0, int dim,
                   uint32_t *out_words);
int       N_PositionLocalIsland(vec2_t xz_pos, enum nav_layer layer, void *nav_private, vec3_t map_pos);

/* Everything the navigation holds on the tile under a point, for probes */
struct nav_tile_report{
    bool pathable;
    int  blockers;
    int  static_blockers;
    bool slit;
    int  local_island;
    int  global_island;
};
void      N_PositionTileReport(vec2_t xz_pos, enum nav_layer layer, void *nav_private, vec3_t map_pos,
                               struct nav_tile_report *out);
bool      N_PositionIsPortal(vec2_t xz_pos, enum nav_layer layer, void *nav_private, vec3_t map_pos);

/* ------------------------------------------------------------------------
 * Build (and cache) the field that 'target' needs for the chunk holding 'xz',
 * including blocked-tile repair. Mutates the cache; must run on the nav task.
 * ------------------------------------------------------------------------
 */
void   N_ServicePathRequest(void *nav_private, vec3_t map_pos, struct target target, vec2_t xz);

/* ------------------------------------------------------------------------
 * Returns true if the particular entity is in direct line of sight of the 
 * specified position.
 * ------------------------------------------------------------------------
 */
bool      N_HasEntityLOS(vec2_t curr_pos, const uint32_t ent, 
                         void *nav_private, enum nav_layer layer, 
                         vec3_t map_pos);

/* ------------------------------------------------------------------------
 * Returns true if the particular destination is in direct line of sight 
 * of the specified position.
 * ------------------------------------------------------------------------
 */
bool      N_HasDestLOS(dest_id_t id, vec2_t curr_pos, void *nav_private, 
                       vec3_t map_pos, vec2_t xz_dest);

/* ------------------------------------------------------------------------
 * Like N_HasDestLOS but read-only: peeks the cached LOS field instead of
 * building it on a miss. Sets '*out_present' to whether the field was cached;
 * returns false when it is not.
 * ------------------------------------------------------------------------
 */
bool      N_HasDestLOSCached(dest_id_t id, vec2_t curr_pos, void *nav_private,
                             vec3_t map_pos, bool *out_present);

/* ------------------------------------------------------------------------
 * True when the cached LOS field for the position's chunk was invalidated by
 * blocker churn and its rate-capped rebuild has come due. The stale answer
 * keeps being served in the meantime. Read-only, safe off the nav task.
 * ------------------------------------------------------------------------
 */
bool      N_DestLOSRebuildDue(dest_id_t id, vec2_t curr_pos, void *nav_private,
                              vec3_t map_pos);

/* ------------------------------------------------------------------------
 * Like N_HasDestLOS on the navigation task: LOS floods are deferred to the
 * worker pool, so a miss records the required chain of builds and reports
 * LOS_ENSURE_DEFERRED. The answer becomes readable via N_HasDestLOSCached
 * once N_FinishLOSChains publishes the fields.
 * ------------------------------------------------------------------------
 */
enum los_ensure_result{
    LOS_ENSURE_ANSWER,
    LOS_ENSURE_DEFERRED,
    LOS_ENSURE_FAIL,
};

enum los_ensure_result N_EnsureDestLOS(dest_id_t id, vec2_t curr_pos, void *nav_private,
                                       vec3_t map_pos, vec2_t xz_dest, bool *out_vis);

/* ------------------------------------------------------------------------
 * Returns true if a deferred LOS build for the destination's field at the
 * position's chunk is already recorded this tick.
 * ------------------------------------------------------------------------
 */
bool      N_DestLOSPending(dest_id_t id, vec2_t curr_pos, void *nav_private,
                           vec3_t map_pos);

/* ------------------------------------------------------------------------
 * Submit the LOS chains recorded by the navigation task's serial loops to
 * the worker pool, then join them and publish the fields to the cache. The
 * dispatch and the join are split so unrelated work can be awaited between
 * them.
 * ------------------------------------------------------------------------
 */
void      N_DispatchLOSChains(void);
void      N_FinishLOSChains(void);

/* ------------------------------------------------------------------------
 * Returns true if the specified XZ position is pathable.
 * ------------------------------------------------------------------------
 */
bool      N_PositionPathable(vec2_t xz_pos, enum nav_layer layer, 
                             void *nav_private, vec3_t map_pos);

/* ------------------------------------------------------------------------
 * Returns true if the specified XZ position is currently blocked.
 * ------------------------------------------------------------------------
 */
bool      N_PositionBlocked(vec2_t xz_pos, enum nav_layer layer, 
                            void *nav_private, vec3_t map_pos);

/* ------------------------------------------------------------------------
 * Returns the count of times a tile of the cell (a few tiles on a side)
 * holding the XZ position has been freed of its last blocker on the layer.
 * ------------------------------------------------------------------------
 */
uint32_t  N_CellFreedGeneration(void *nav_private, vec3_t map_pos, enum nav_layer layer,
                                vec2_t xz_pos);

/* ------------------------------------------------------------------------
 * Returns the X and Z dimentions (in OpenGL coordinates) of a single 
 * navigation tile.
 * ------------------------------------------------------------------------
 */
vec2_t    N_TileDims(void);

/* ------------------------------------------------------------------------
 * Returns the worldspace XZ position of the closest reachable point on the
 * map to the specified destination. If the destination is reachable, it is
 * returned.
 * ------------------------------------------------------------------------
 */
vec2_t    N_ClosestReachableDest(void *nav_private, enum nav_layer layer, 
                                 vec3_t map_pos, vec2_t xz_src, vec2_t xz_dst);

/* ------------------------------------------------------------------------
 * For each of the sources, up to ADJACENT_POS_MAX_SRCS, 'out_found' tells whether 
 * it has a closest reachable point on the map that is adjacent to the specified 
 * entity, and 'out' is set to its worldspace XZ position. Asked for together, the
 * sources of an island cost little more than one of them.
 * With 'yields', the calling task may give up its thread between the searches
 * from the target's tiles, so the nav data must not change meanwhile.
 * ------------------------------------------------------------------------
 */
#define ADJACENT_POS_MAX_SRCS (64)

void N_ClosestReachableAdjacentPosStatic(void *nav_private, enum nav_layer layer, 
                                         vec3_t map_pos, size_t nsrcs, const vec2_t xz_srcs[], 
                                         const struct obb *target, bool yields, 
                                         bool out_found[], vec2_t out[]);

void N_ClosestReachableAdjacentPosDynamic(void *nav_private, enum nav_layer layer, 
                                          vec3_t map_pos, size_t nsrcs, const vec2_t xz_srcs[], 
                                          vec2_t xz_pos, float radius, bool yields, 
                                          bool out_found[], vec2_t out[]);

/* ------------------------------------------------------------------------
 * If true is returned, 'out' is set to the worldspace XZ position of the 
 * closest pathable point on the map to the specified position.
 * ------------------------------------------------------------------------
 */
bool N_ClosestPathable(void *nav_private, enum nav_layer layer, 
                       vec3_t map_pos, vec2_t xz_src, vec2_t *out);

/* ------------------------------------------------------------------------
 * Writes up to 'maxout' worldspace XZ tile centres to 'out' - the nearest
 * pathable (reachable, currently unblocked) tiles around 'xz_center', sorted
 * by distance. The centre tile itself is not included. Returns the count.
 * ------------------------------------------------------------------------
 */
int N_ClosestConnectedPathableTiles(void *nav_private, enum nav_layer layer,
                            vec3_t map_pos, vec2_t xz_center, vec2_t *out, int maxout,
                            float max_radius);

/* ------------------------------------------------------------------------
 * Convert world positions to a sorted set of tile keys for membership queries
 * by N_SegmentWithinRegion. Returns the number of keys written.
 * ------------------------------------------------------------------------
 */
size_t N_TileKeysForPositions(void *nav_private, vec3_t map_pos, const vec2_t *positions,
                              size_t n, uint64_t *out);

/* ------------------------------------------------------------------------
 * Returns true if every tile the segment from 'a' to 'b' crosses is in the
 * sorted tile key set 'keys'.
 * ------------------------------------------------------------------------
 */
bool N_SegmentWithinRegion(void *nav_private, vec3_t map_pos, vec2_t a, vec2_t b,
                           const uint64_t *keys, size_t num);

/* ------------------------------------------------------------------------
 * Geodesic (path) distance in tiles, for each query position, from the region
 * tile nearest 'entry', flooded only through the sorted key set 'keys'. Follows
 * the walkable footprint around corners; off-region/unreachable queries get -1.
 * Returns the largest distance written. Ranks slots farthest-from-entry-first.
 * ------------------------------------------------------------------------
 */
int N_RegionGeodesicDist(void *nav_private, vec3_t map_pos,
                         const uint64_t *keys, size_t num_keys, vec2_t entry,
                         const vec2_t *queries, size_t num_queries, int *out_dist);

/* ------------------------------------------------------------------------
 * Returns the closest position to 'pos' that is adjacent to a land tile.
 * ------------------------------------------------------------------------
 */
vec2_t N_ClosestPointAdjacentToLand(const struct map *map, void *nav_private, 
                                    vec3_t map_pos, vec2_t pos);

/* ------------------------------------------------------------------------
 * Returns the closest position to a particular navigation island. (area
 * of land disconnected from other "islands" by impassable terrain).
 * ------------------------------------------------------------------------
 */
vec2_t N_ClosestPointAdjacentToIsland(void *nav_private, vec3_t map_pos, 
                                      vec2_t pos, vec2_t island_pos, enum nav_layer layer);

/* ------------------------------------------------------------------------
 * Returns true if any tiles within the 'radius' of 'xa_pos' are on or adjacent
 * to the island specified by 'island_pos'.
 * ------------------------------------------------------------------------
 */
bool N_IsAdjacentToIsland(void *nav_private, enum nav_layer layer, vec3_t map_pos, vec2_t xz_pos,
                          float radius, vec2_t island_pos);
bool N_IsAdjacentToIslandOBB(void *nav_private, enum nav_layer layer, vec3_t map_pos,
                             const struct obb *obb, vec2_t island_pos);

/* ------------------------------------------------------------------------
 * Returns 'true' if a unit at the source can get beside the object as the ground
 * is now: with the buildings and standing units that block it, not only the terrain.
 * ------------------------------------------------------------------------
 */
bool N_ObjReachableNowOBB(void *nav_private, enum nav_layer layer, vec3_t map_pos,
                          vec2_t xz_src, const struct obb *obb);

/* ------------------------------------------------------------------------
 * Returns the free ground N_ObjReachableNowOBB judges a unit at the source
 * from, as a key equal for every source on the same ground, or 0 with none
 * near, when the unit is taken at its word.
 * ------------------------------------------------------------------------
 */
uint64_t N_ReachNowSourceKey(void *nav_private, enum nav_layer layer, vec3_t map_pos, vec2_t xz_src);

/* ------------------------------------------------------------------------
 * Returns 'true' if the two locations are currenntly reachable from one another.
 * ------------------------------------------------------------------------
 */
bool N_LocationsReachable(void *nav_private, enum nav_layer layer, 
                          vec3_t map_pos, vec2_t a, vec2_t b);

/* ------------------------------------------------------------------------
 * Changes the blocker reference count for the navigation tile under the
 * cursor position. This may cause flow field eviction from caches.
 * The faction_id is for keeping track of which factions are currently
 * 'occupying' which tiles.
 * ------------------------------------------------------------------------
 */
void      N_BlockersIncref(vec2_t xz_pos, float range, int faction_id, uint32_t flags,
                           vec3_t map_pos, void *nav_private);
void      N_BlockersDecref(vec2_t xz_pos, float range, int faction_id, uint32_t flags,
                           vec3_t map_pos, void *nav_private);

/* ------------------------------------------------------------------------
 * Reserve or release the ground a parked body of the given radius would
 * stamp, on the layers of the given layer's class. Placement treats
 * reserved tiles as taken; flow fields ignore them.
 * ------------------------------------------------------------------------
 */
void      N_ReserveIncref(vec2_t xz_pos, float range, enum nav_layer layer, vec3_t map_pos,
                          void *nav_private);
void      N_ReserveDecref(vec2_t xz_pos, float range, enum nav_layer layer, vec3_t map_pos,
                          void *nav_private);

/* ------------------------------------------------------------------------
 * Set the tiles under the OBB aside for a faction, or give them back. Flow
 * fields made for a faction keep off the ground set aside by any faction it
 * is not at war with; those made for no faction keep off all of it.
 * Buildings may not be placed on it.
 * ------------------------------------------------------------------------
 */
void      N_SoftBlockIncrefOBB(void *nav_private, int faction_id, uint32_t flags,
                               vec3_t map_pos, const struct obb *obb);
void      N_SoftBlockDecrefOBB(void *nav_private, int faction_id, uint32_t flags,
                               vec3_t map_pos, const struct obb *obb);

/* Marks the tiles of a circle that already has its blockers as standing for good, as far as
 * building on the ground goes: the blockers are what units go by, and these ground tiles are all
 * they add to.
 */
void      N_StaticMarkIncref(vec2_t xz_pos, float range, vec3_t map_pos, void *nav_private);
void      N_StaticMarkDecref(vec2_t xz_pos, float range, vec3_t map_pos, void *nav_private);

void      N_BlockersIncrefOBB(void *nav_private, int faction_id, uint32_t flags,
                              vec3_t map_pos, const struct obb *obb);
void      N_BlockersDecrefOBB(void *nav_private, int faction_id, uint32_t flags,
                              vec3_t map_pos, const struct obb *obb);

/* ------------------------------------------------------------------------
 * Returns true if the entity position (xz_pos) is within a 'tolerance' 
 * range of the closest non-blocked tile that is reachable from the
 * destination position (xz_dest).
 * ------------------------------------------------------------------------
 */
bool      N_IsMaximallyClose(void *nav_private, enum nav_layer layer, 
                             vec3_t map_pos, vec2_t xz_pos, 
                             vec2_t xz_dest, float tolerance);

/* ------------------------------------------------------------------------
 * Returns true if the tile under the position or any tile having a Manhattan
 * distance of 1 is not currently pathable.
 * ------------------------------------------------------------------------
 */
bool      N_IsAdjacentToImpassable(void *nav_private, enum nav_layer layer, 
                                   vec3_t map_pos, vec2_t xz_pos);

/* ------------------------------------------------------------------------
 * Returns true if the tiles under the entity selection cirlce overlap or 
 * share an edge with any of the tiles under the OBB.
 * ------------------------------------------------------------------------
 */
bool      N_ObjAdjacentToStatic(void *nav_private, vec3_t map_pos, 
                                uint32_t ent, const struct obb *stat);

bool      N_ObjAdjacentToStaticWith(void *nav_private, vec3_t map_pos, vec2_t xz_pos, float radius,
                                    const struct obb *stat);

/* ------------------------------------------------------------------------
 * Returns true if the tiles under the entity selection cirlce overlap or 
 * share an edge with any of the tiles under the other entity's selection circle.
 * ------------------------------------------------------------------------
 */
bool      N_ObjAdjacentToDynamic(void *nav_private, vec3_t map_pos, 
                                 const uint32_t ent, vec2_t xz_pos, 
                                 float radius);

bool      N_ObjAdjacentToDynamicWith(void *nav_private, vec3_t map_pos, 
                                     vec2_t xz_pos_a, float radius_a,
                                     vec2_t xz_pos_b, float radius_b);

/* ------------------------------------------------------------------------
 * Get the resolution (chunks, tiles) of the navigation data.
 * ------------------------------------------------------------------------
 */
void      N_GetResolution(const void *nav_private, struct map_resolution *out);

/* ------------------------------------------------------------------------
 * Returns true if the building with the specified OBB can be successfully
 * placed, meaning all tiles under it are pathable, explored by the player, 
 * and not currently blocked. A negative 'faction_id' asks whether it can be
 * founded, which any unit on it prevents. Otherwise, it asks whether the
 * faction may place it: units of factions not at war with it are not in the
 * way, but ground another building has set aside is.
 * ------------------------------------------------------------------------
 */
bool      N_ObjectBuildable(void *nav_private, const struct map *map, 
                            enum nav_layer layer, bool allow_shore, int faction_id,
                            bool reserved, vec3_t map_pos, const struct obb *obb);

/* ------------------------------------------------------------------------
 * Like N_ObjectBuildable, but only false for what does not clear by itself:
 * units never stand in the way, whereas impassable or unexplored ground and
 * buildings (including ones set aside for and ones not colliding) do.
 * ------------------------------------------------------------------------
 */
bool      N_ObjectPermanentlyBuildable(void *nav_private, const struct map *map,
                                       enum nav_layer layer, vec3_t map_pos,
                                       const struct obb *obb);

/* ------------------------------------------------------------------------
 * Will return the XZ map position that the entity at the source location
 * should travel to in order to get in range of the target position using
 * the shortest path.
 * ------------------------------------------------------------------------
 */
vec2_t N_ClosestReachableInRange(void *nav_private, vec3_t map_pos, 
                                 vec2_t xz_src, vec2_t xz_target, 
                                 float range, enum nav_layer layer);

/* ------------------------------------------------------------------------
 * Copy a subset of the global 'islands' field.
 * ------------------------------------------------------------------------
 */
/* ------------------------------------------------------------------------
 * Like N_CopyIslandsFieldView, but writes 1 for tiles that are impassable,
 * blocked, reserved (only with 'with_reserved') or outside the map, and 0
 * otherwise. A tile blocked by bodies of the 'enemies' factions alone counts
 * as free.
 * ------------------------------------------------------------------------
 */
void N_CopyBlockedFieldView(void *nav_private, vec2_t center, vec3_t map_pos, int nrows, int ncols,
                            enum nav_layer layer, bool with_reserved, uint16_t enemies,
                            uint8_t *out_field);

void N_CopyIslandsFieldView(void *nav_private, vec2_t center, vec3_t map_pos, int nrows, int ncols,
                            enum nav_layer layer, uint16_t *out_field);

/* ------------------------------------------------------------------------
 * Returns the number of bytes necessary to store a copy of the navigation
 * data.
 * ------------------------------------------------------------------------
 */
size_t N_DeepCopySize(void *nav_private);

/* An inclusive rectangle of chunks. */
struct nav_window{
    int min_r, min_c;
    int max_r, max_c;
};

/* ------------------------------------------------------------------------
 * Makes a copy of the traversal cost, blocked tile data, and per-tile
 * faction refcounts for the specified layers and window of chunks only. The chunks of the other
 * layers are left blank; they may be written to, but hold no source data.
 * ------------------------------------------------------------------------
 */
void N_CloneCtx(void *nav_private, void *out, const enum nav_layer *layers,
                size_t nlayers, struct nav_window window);

/* ------------------------------------------------------------------------
 * Cleans up additional per-context allocations.
 * ------------------------------------------------------------------------
 */
void N_DestroyCtx(void *nav_private);

/* ------------------------------------------------------------------------
 * Copy-on-write snapshot support. N_NewReaderCtx makes a lightweight nav
 * context whose chunks alias the live context's canonical (reader) view;
 * N_PublishLive commits the live writer view's changes to the canonical so
 * the readers observe them.
 * ------------------------------------------------------------------------
 */
void *N_NewReaderCtx(const void *live_nav);
void  N_FreeReaderCtx(void *reader_nav);
void  N_PublishLive(void *nav_private);

/* ------------------------------------------------------------------------
 * Applies the field-cache invalidation commands that N_Update accumulated
 * since the previous tick. Must run from the navigation tick task (it mutates
 * the task-owned field cache), as the first step of a tick's work.
 * ------------------------------------------------------------------------
 */
void N_ApplyDeferredInvalidations(void);

/* ------------------------------------------------------------------------
 * Per-tick field churn diagnostics: async fields built by kind, enemy-seek/
 * dynamic-surround fields invalidated, and synchronous service builds and
 * blocked-tile patches. Reset at the top of every navigation tick.
 * ------------------------------------------------------------------------
 */
struct nav_tick_diag{
    uint32_t enemy_built;
    uint32_t zone_built;
    uint32_t surround_built;
    uint32_t inval_enemy;
    uint32_t inval_surround;
    uint32_t svc_sync;
    uint32_t svc_patch;
    uint32_t nastar;      /* portal-graph A* invocations */
    uint32_t nastar_memo; /* solves served from the per-tick memo */
    uint32_t pseek_built; /* point-seek flow floods offloaded to the pool */
    uint32_t nfield_tasks;  /* async field floods run on the pool this tick */
    uint32_t field_us_sum;  /* summed task time of those floods */
    uint32_t field_us_max;  /* longest single flood */
    uint32_t field_wall_us; /* first dispatch to the end of the join */
    uint32_t nchain_tasks;  /* LOS chain tasks run on the pool this tick */
    uint32_t chain_us_sum;
    uint32_t chain_us_max;
    uint32_t chain_wall_us; /* first chain dispatch to the end of the join */
    uint32_t ncarried;      /* field rebuilds left running past the join */
    uint32_t astar_us;      /* wall time in portal-graph A* on the tick task */
    uint32_t req_prep_us;   /* path requests' island and edge-state refresh */
    uint32_t inline_flood_us; /* flow floods run inline by path requests */
    uint32_t ninline_flood;
    uint32_t req_total_us;  /* whole path requests on the tick task */
    uint32_t nreq;
    uint32_t req_walk_us;
};

void N_GetTickDiag(struct nav_tick_diag *out);
/* Rebuilds of fields the cache still holds may run past the tick's join;
 * the carried ones are waited for before the tables they read are reused. */
void N_JoinCarriedAsyncFields(void);
void N_JoinStaleCarriedAsyncFields(void);

/* ------------------------------------------------------------------------
 * Registers a callback returning the tid of the navigation tick task. The
 * field cache uses it to assert it is only accessed from that context.
 * ------------------------------------------------------------------------
 */
void N_FC_SetNavTaskTIDProvider(uint32_t (*provider)(void));

/* The registered navigation tick task tid, or NULL_TID outside a tick. */
uint32_t N_FC_NavTaskTID(void);

/* ------------------------------------------------------------------------
 * Creates an arbitrary-resolution flow field guiding to a set of tiles.
 * The 'out' array holds a (rdim * cdim) 2-dimensional row-major 
 * array with each element being a 4-bit direction index.
 *
 * 'overlay' (may be NULL) is an auxiliary read-only set of additionally
 * blocked tiles, applied during the walk without mutating the nav grid.
 * ------------------------------------------------------------------------
 */
struct nav_cell_overlay{
    const struct tile_desc *blocked;
    size_t                  nblocked;
};

void N_CellArrivalFieldCreate(void *nav_private, size_t rdim, size_t cdim,
                              enum nav_layer layer, uint16_t enemies,
                              struct tile_desc target, struct tile_desc center,
                              uint8_t *out, void *workspace, size_t workspace_size,
                              const struct nav_cell_overlay *overlay, const uint8_t *costs);

/* ------------------------------------------------------------------------
 * The costs of the ground a formation's fields share, the overlay's tiles
 * among them, for 'costs' above (otherwise NULL): a field given them reads
 * nothing of the map that changes. They serve the fields of the same centre,
 * dimensions, layer and enemies for which N_CellCostGridServes.
 * ------------------------------------------------------------------------
 */
size_t N_CellCostGridSize(size_t rdim, size_t cdim);
bool   N_CellCostGridServes(void *nav_private, size_t rdim, size_t cdim,
                            struct tile_desc target, struct tile_desc center);
bool   N_CellCostGridCreate(void *nav_private, size_t rdim, size_t cdim,
                            enum nav_layer layer, uint16_t enemies, struct tile_desc center,
                            const struct nav_cell_overlay *overlay, uint8_t *out);

/* ------------------------------------------------------------------------
 * Updates a field previously created by N_CellArrivalFieldCreate to 
 * add guidance off of all blocked regions to the nearest pathable tile.
 * ------------------------------------------------------------------------
 */

void N_CellArrivalFieldUpdateToNearestPathable(void *nav_private, size_t rdim, size_t cdim,
                              enum nav_layer layer, uint16_t enemies,
                              struct tile_desc start, struct tile_desc center,
                              uint8_t *inout, void *workspace, size_t workspace_size,
                              const struct nav_cell_overlay *overlay);

/* ------------------------------------------------------------------------
 * Like N_CellArrivalFieldCreate, but seeds the integration field from a SET
 * of target points ('targets', worldspace XZ) instead of one - producing a
 * single shared field that flows to the nearest target. Used to arrive a
 * whole flock into the open slots around a goal with one field, not one per
 * unit.
 * ------------------------------------------------------------------------
 */
void N_GroupArrivalFieldCreate(void *nav_private, size_t rdim, size_t cdim,
                               enum nav_layer layer, uint16_t enemies, vec3_t map_pos,
                               const vec2_t *targets, size_t ntargets, vec2_t center,
                               uint8_t *out, void *workspace, size_t workspace_size,
                               const struct nav_cell_overlay *overlay);

/* ------------------------------------------------------------------------
 * Convert a 'flow_dir' enum value to an XZ vector.
 * ------------------------------------------------------------------------
 */
vec2_t N_FlowDir(enum flow_dir dir);

/* ------------------------------------------------------------------------
 * Set the pointer to the state which is used for making unit queries
 * during field generation.
 * ------------------------------------------------------------------------
 */
void N_SetNavUnitQueryCtx(void *nav_private, struct nav_unit_query_ctx *ctx);

/* ------------------------------------------------------------------------
 * Make packed copies of certain fields, to upload to compute shaders.
 * ------------------------------------------------------------------------
 */

size_t N_CostBaseBufferSize(void *nav_private);
size_t N_BlockersBufferSize(void *nav_private);

size_t N_CopyCostBasePacked(void *nav_private, void *out, size_t maxout);
size_t N_CopyBlockersPacked(void *nav_private, void *out, size_t maxout);

/*###########################################################################*/
/* NAV ASYNC FIELD COMPUTATION                                               */
/*###########################################################################*/

/* ------------------------------------------------------------------------
 * Await all the outstanding flow field computation jobs and place the
 * result in the fieldcache.
 * ------------------------------------------------------------------------
 */
void N_AwaitAsyncFields(void);

/* ------------------------------------------------------------------------
 * Start an async job computing the required TARGET_ENEMIES field, if it
 * is not in the cache and has not been started already.
 * ------------------------------------------------------------------------
 */
void N_RequestAsyncEnemySeekField(vec2_t curr_pos, void *nav_private, enum nav_layer layer,
                                  vec3_t map_pos, int faction_id, float range);

/* ------------------------------------------------------------------------
 * True if the enemy field for the specified reach is cached and has a flow
 * direction at the specified position, so a unit can be steered by it.
 * ------------------------------------------------------------------------
 */
enum range_field_state N_EnemyRangeFieldState(void *nav_private, vec3_t map_pos, enum nav_layer layer,
                           int faction_id, float range, vec2_t xz_pos);

/* ------------------------------------------------------------------------
 * Likewise for the entity field seeded at the specified reach.
 * ------------------------------------------------------------------------
 */
enum range_field_state N_EntityRangeFieldState(void *nav_private, vec3_t map_pos, enum nav_layer layer,
                            uint32_t ent, float range, vec2_t xz_pos);

/* ------------------------------------------------------------------------
 * Start an async job computing the required TARGET_ENTITY field, if it
 * is not in the cache and has not been started already.
 * ------------------------------------------------------------------------
 */
void N_RequestAsyncSurroundField(vec2_t curr_pos, void *nav_private, enum nav_layer layer,
                                 vec3_t map_pos, uint32_t ent, int faction_id, float range,
                                 bool footprint);

/* ------------------------------------------------------------------------
 * Start an async job computing the TARGET_ZONE arrival field of the chunk that
 * 'curr_pos' is in, if the footprint may reach it, and the field is not in the
 * cache and has not been started already.
 * ------------------------------------------------------------------------
 */
void N_RequestAsyncGroupArrivalField(vec2_t curr_pos, void *nav_private, enum nav_layer layer,
                                     vec3_t map_pos, vec2_t centre_pos, uint16_t radius);

/* ------------------------------------------------------------------------
 * Drop the cached TARGET_ZONE arrival fields overlapping 'xz_pos' so they are
 * rebuilt against current blockers, e.g. after a unit settles into the goal
 * region, so approaching units route around the filled rim rather than into it.
 * ------------------------------------------------------------------------
 */
void N_InvalidateZoneFieldsAt(void *nav_private, vec3_t map_pos, vec2_t xz_pos,
                              enum nav_layer layer);

/*###########################################################################*/
/* NAV FIELD CACHE                                                           */
/*###########################################################################*/

/* ------------------------------------------------------------------------
 * Reset the field cache performance counters.
 * ------------------------------------------------------------------------
 */
void      N_FC_ClearStatsAt(void *nav_private);

/* ------------------------------------------------------------------------
 * Get up-to-date performance counters for the field/path caches.
 * ------------------------------------------------------------------------
 */
void      N_FC_GetStatsAt(void *nav_private, struct fc_stats *out_stats);

/* ------------------------------------------------------------------------
 * Add a batch of flow-field cache hit-rate samples (query and hit counts).
 * ------------------------------------------------------------------------
 */
void      N_FC_AddFlowSamplesAt(void *nav_private, unsigned query, unsigned hit);

/* ------------------------------------------------------------------------
 * Add a batch of LOS-field cache hit-rate samples (query and hit counts).
 * ------------------------------------------------------------------------
 */
void      N_FC_AddLosSamplesAt(void *nav_private, unsigned query, unsigned hit);

/* ------------------------------------------------------------------------
 * Reset the contents of all the caches.
 * ------------------------------------------------------------------------
 */
void      N_FC_ClearAllAt(void *nav_private);

#endif

