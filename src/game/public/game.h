/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2017-2023 Eduard Permyakov 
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

#ifndef GAME_H
#define GAME_H

#include "../../entity.h"
#include "../../map/public/map.h"
#include "../../lib/public/vec.h"
#include "../../lib/public/khash.h"
#include "../../lib/public/bitmap_grid.h"

#include <stdbool.h>
#include <SDL.h>


#define MAX_FACTIONS     15
#define MAX_FAC_NAME_LEN 32
#define AIR_UNIT_HEIGHT  20.0f
#define BASE_CAM_HEIGHT  175.0f

struct map;
struct tile_desc;
struct tile;
struct faction;
struct render_workspace;
struct scene_haze;
struct nk_context;
struct nk_style_item;
struct nk_color;
struct proj_desc;

struct entity_block_desc{
    uint32_t uid;
    float    radius;
    vec2_t   pos;
};

VEC_TYPE(entity, uint32_t)
VEC_IMPL(static inline, entity, uint32_t)

KHASH_DECLARE(entity, khint32_t, uint32_t)
KHASH_DECLARE(id, khint32_t, int)
KHASH_DECLARE(range, khint32_t, float)
KHASH_DECLARE(pos, khint32_t, vec3_t)

BITMAP_GRID_TYPE(ent, uint32_t)
BITMAP_GRID_PROTOTYPES(extern, ent, uint32_t)


enum cam_mode{
    CAM_MODE_FPS,
    CAM_MODE_RTS,
    CAM_MODE_FREE,
};

enum diplomacy_state{
    DIPLOMACY_STATE_PEACE,
    DIPLOMACY_STATE_WAR,
    DIPLOMACY_STATE_MAX
};

enum simstate{
    G_RUNNING           = (1 << 0),
    G_PAUSED_FULL       = (1 << 1),
    G_PAUSED_UI_RUNNING = (1 << 2),
    G_ALL               = G_RUNNING | G_PAUSED_FULL | G_PAUSED_UI_RUNNING
};

struct render_input{
    const struct camera *cam;
    const struct map    *map;
    bool                 shadows;
    vec3_t               light_pos;
    /* The visible entities to render */
    vec_rstat_t         cam_vis_stat;
    vec_ranim_t         cam_vis_anim;
    /* The visible entities rendered as billboards in place of their meshes */
    vec_rbill_t         cam_vis_bill;
    /* The entities 'visible' from the light source PoV. They are
     * used for rendering the shadow map. 
     */
    vec_rstat_t         light_vis_stat;
    vec_ranim_t         light_vis_anim;
    vec_rbill_t         light_vis_bill;
};

enum hb_mode{
    HB_MODE_ALWAYS,
    HB_MODE_DAMAGED,
    HB_MODE_NEVER
};

enum formation_type{
    FORMATION_NONE,
    FORMATION_RANK,
    FORMATION_COLUMN,
    FORMATION_BOX,
    FORMATION_MAX
};

/*###########################################################################*/
/* GAME GENERAL                                                              */
/*###########################################################################*/

struct nav_tile_report;

bool            G_Init(void);
bool            G_LoadMap(SDL_RWops *stream, bool update_navgrid);
void            G_Shutdown(void);

bool            G_HasWork(void);
void            G_FlushWork(void);
/* Takes out of the simulation what was let go of, as the next tick's start would */
void            G_ApplyPendingRemovals(void);
bool            G_HasPendingRemovals(void);
/* Where a session is saved: completes or drops what a loaded session would start without */
void            G_SaveBarrier(void);
void            G_ClearState(void);
void            G_ClearRenderWork(void);

void            G_Update(void);
void            G_Render(void);
/* The picture of the world as it stands, for a frame in which nothing of it runs */
void            G_RenderStill(void);
/* How a viewed replay is drawn, which nothing the simulation or the scripts
 * read follows: through a camera of its own that G_View_MoveCamera pans (by
 * seconds of travel) and zooms (by notches), and with the fog of war lifted
 */
void            G_View_SetFreeCamera(bool on);
void            G_View_SetReveal(bool on);
void            G_View_MoveCamera(float right, float front, int zoom);
/* Centres that camera on what the minimap shows at a point of the picture, given as fractions of its size.
 * False for a point off the minimap, unless a drag begun on it is being 'dragged' on.
 */
bool            G_View_LookAtMinimap(float x, float y, bool dragged);
void            G_View_Reset(void);
void            G_SwapBuffers(void);
/* Hands the render commands queued so far to the render thread, and nothing more
 * of what the end of a frame does
 */
void            G_SwapRenderWork(void);

bool            G_GetMinimapPos(float *out_x, float *out_y);
bool            G_SetMinimapPos(float x, float y);
bool            G_GetMinimapSize(int *out_size);
bool            G_SetMinimapSize(int size);
bool            G_SetMinimapResizeMask(int mask);
void            G_SetMinimapRenderAllEntities(bool on);
bool            G_MouseOverMinimap(void);
bool            G_MouseInTargetMode(void);
bool            G_MapHeightAtPoint(vec2_t xz, float *out_height);
bool            G_MapClosestPathable(vec2_t xz, vec2_t *out, enum nav_layer layer);
bool            G_MapLocationsReachable(vec2_t a, vec2_t b, enum nav_layer layer);
bool            G_MapPositionPathable(vec2_t xz, enum nav_layer layer);

/* Whether a unit at 'src' can get beside the object past what blocks the way now 
 */
bool            G_MapObjReachableNow(vec2_t src, uint32_t obj, enum nav_layer layer);
bool            G_ObjAdjacent(uint32_t uid, uint32_t other);
bool            G_MapTileInfo(vec2_t xz, enum nav_layer layer, struct nav_tile_report *out);
bool            G_ClosestAdjacentPos(uint32_t uid, uint32_t target, vec2_t *out);

/* Whether the ground within 'radius' is free to stand on: pathable, unblocked and, with
 * 'off_road', clear of roads 
 */
bool            G_MapGroundOpen(vec2_t xz, float radius, enum nav_layer layer, bool off_road);
bool            G_PointInsideMap(vec2_t xz);
bool            G_PointOverWater(vec2_t xz);
bool            G_PointOverLand(vec2_t xz);
bool            G_MapAddSplat(int base_mat_idx, int accent_mat_idx);
bool            G_MapRemoveSplat(int base_mat_idx, int accent_mat_idx);

void            G_BakeNavDataForScene(void);

bool            G_AddEntity(uint32_t uid, uint32_t flags, vec3_t pos);
bool            G_RemoveEntity(uint32_t uid);
void            G_StopEntity(uint32_t uid, bool stop_move, bool stop_garrison);
void            G_NotifyOrderIssued(uint32_t uid, bool clear_harvester, bool player);
void            G_UpdateBounds(uint32_t uid);
void            G_UpdateReach(uint32_t uid);
void            G_Zombiefy(uint32_t uid, bool invis);
bool            G_EntityExists(uint32_t uid);

/* Marks over the world show only between these screen columns, in 1920 wide
 * virtual coordinates; side panels stand beyond them. 0, 0 shows them everywhere. 
 */
void            G_SetOverlaySpan(float left, float right);
bool            G_OverlayShownAt(float x);
bool            G_EntityIsZombie(uint32_t uid);
bool            G_EntityIsGarrisoned(uint32_t uid);

void            G_FreeEntity(uint32_t uid);
void            G_DeferredRemove(uint32_t uid);

bool            G_AddFaction(const char *name, vec3_t color, int *out_id);
bool            G_RemoveFaction(int faction_id);
bool            G_UpdateFaction(int faction_id, const char *name, vec3_t color, bool control);
uint16_t        G_GetFactions(char out_names[][MAX_FAC_NAME_LEN], vec3_t *out_colors, bool *out_ctrl);
uint16_t        G_GetPlayerControlledFactions(void);
uint16_t        G_GetEnemyFactions(int faction_id);
void            G_SetFactionID(uint32_t uid, int faction_id);
int             G_GetFactionID(uint32_t uid);
int             G_GetFactionIDFrom(struct kh_id_s *table, uint32_t uid);
void            G_GetFieldCacheStats(struct fc_stats *out);

void            G_SetVisionRange(uint32_t uid, float range);
float           G_GetVisionRange(uint32_t uid);

/* Rebuild every entity's fog vision from scratch when re-enabling the fog of
 * war, since no vision bookkeeping is done while it is disabled.
 */
void            G_ReseedFogVision(void);

/* A ring drawn around an entity at the given radius, for showing how far an
 * ability reaches. Only one is shown at a time.
 */
void            G_SetRangeIndicator(uint32_t uid, float radius, vec3_t color, float width);
void            G_ClearRangeIndicator(void);

void            G_SetSelectionRadius(uint32_t uid, float range);
float           G_GetSelectionRadius(uint32_t uid);
float           G_GetSelectionRadiusFrom(struct kh_range_s *table, uint32_t uid);

bool            G_SetDiplomacyState(int fac_id_a, int fac_id_b, enum diplomacy_state ds);
bool            G_GetDiplomacyState(int fac_id_a, int fac_id_b, enum diplomacy_state *out);
bool            G_GetDiplomacyStateFrom(enum diplomacy_state (*table)[MAX_FACTIONS],
                                        int fac_id_a, int fac_id_b, 
                                        enum diplomacy_state *out);

void            G_SetActiveCamera(struct camera *cam, enum cam_mode mode);
struct camera  *G_GetActiveCamera(void);
enum cam_mode   G_GetCameraMode(void);
void            G_MoveActiveCamera(vec2_t xz_ground_pos);
/* Keeps the point that an RTS camera looks at on the map, after the camera's
 * height or angles changed */
void            G_RestrictActiveCamera(void);

bool            G_UpdateTile(const struct tile_desc *desc, const struct tile *tile);
bool            G_GetTile(const struct tile_desc *desc, struct tile *out);

/* The simulation's ticks, run while the game runs and saved with it */
#define SIM_TICK_HZ (60)
uint64_t        G_SimTick(void);
void            G_SimTickAdvance(void);
/* Whether the tick runs the script tasks, asked once its handlers ran: the
 * movement step's 20 Hz tick and the automation's pass over the requests do
 * not, and the others take their share
 */
bool            G_SimTickScripted(uint64_t tick);
/* Whether the caller runs what the ticks decide, and not what the frames do:
 * only such a caller may fill or drop a cache the simulation reads
 */
bool            G_SimBound(void);
/* The simulation's own work at the start of each tick, before its handlers,
 * and at its end, after them
 */
void            G_SimTickBegin(void);
void            G_SimTickEnd(void);
/* The simulation's clock, in milliseconds: its ticks' time, the same all through
 * a tick
 */
uint32_t        G_ClockTicks(void);
void            G_ClockSetSpeed(float speed);
/* How many ticks this frame runs: the real time since the last frame at the
 * game's speed, as far as the frames keep up with it
 */
int             G_ClockTicksDue(void);
/* How far the real time at the game's speed has gone towards the next tick, in
 * [0, 1]: frozen while the game does not run
 */
float           G_SimTickFraction(void);
/* For a replay of the input, which gives the recorded frame's */
void            G_SetSimTickFraction(float fraction);
/* The simulation's random stream, seeded anew with every session and saved */
uint32_t        G_SimRand(void);
void            G_SetSimState(enum simstate ss);
enum simstate   G_GetSimState(void);
/* The same, for a thread that runs alongside the one that changes it: what it
 * reads may be a frame old
 */
enum simstate   G_PeekSimState(void);
void            G_UpdateSimStateChangeTick(void);
void            G_SetLightPos(vec3_t pos);
vec3_t          G_GetLightPos(void);
void            G_SetHideHealthbars(bool on);

void            G_SetAmbientLightColor(vec3_t color);
vec3_t          G_GetAmbientLightColor(void);
void            G_SetEmitLightColor(vec3_t color);
vec3_t          G_GetEmitLightColor(void);
void            G_SetSkybox(const char *dir, const char *extension);
void            G_GetSkybox(const char **dir, const char **extension);
/* Each map starts with the default haze */
void            G_SetHaze(struct scene_haze haze);
struct scene_haze G_GetHaze(void);

bool            G_SaveGlobalState(SDL_RWops *stream);
bool            G_LoadGlobalState(SDL_RWops *stream);
bool            G_SaveEntityState(SDL_RWops *stream);
bool            G_LoadEntityState(SDL_RWops *stream);

struct render_workspace *G_GetSimWS(void);
struct render_workspace *G_GetRenderWS(void);
/* While on, what is drawn goes to the render thread's workspace. That of the
 * simulation is not swapped while a session loads, and would keep every frame
 * of the loading screen until the load is over.
 */
void                     G_LoadingFrame(bool on);
bool                     G_MapLoaded(void);
const struct map        *G_GetPrevTickMap(void);

uint32_t        G_GPUIDForEnt(uint32_t uid);
uint32_t        G_EntForGPUID(uint32_t gpuid);

void            G_FlagsSet(uint32_t uid, uint32_t flags);
uint32_t        G_FlagsGet(uint32_t uid);
uint32_t        G_FlagsGetFrom(struct kh_id_s *table, uint32_t uid);

void            G_SetShowUnitIcons(bool show);
bool            G_GetShowUnitIcons(void);
void            G_SetAttackOnRightClick(bool on);
bool            G_GetAttackOnRightClick(void);

/*###########################################################################*/
/* GAME SELECTION                                                            */
/*###########################################################################*/

enum selection_type{
    SELECTION_TYPE_PLAYER = 0,
    SELECTION_TYPE_ALLIED,
    SELECTION_TYPE_ENEMY
};

void                  G_Sel_Enable(void);
void                  G_Sel_Disable(void);

void                  G_Sel_Clear(void);
void                  G_Sel_Add(uint32_t uid);
void                  G_Sel_Remove(uint32_t uid);
void                  G_Sel_RemoveMany(const uint32_t *uids, size_t nuids);
const vec_entity_t   *G_Sel_Get(enum selection_type *out_type);
uint32_t              G_Sel_GetHovered(void);
bool                  G_GatherBlockedNow(void);
void                  G_Sel_Set(uint32_t *ents, size_t nents);

/*###########################################################################*/
/* GAME CLUSTERS                                                             */
/*###########################################################################*/

/* The buildings a unit of the owner's side makes for as one when sent to one
 * of them: those of its cluster, or itself alone 
 */
#define CLUSTER_FOOTPRINT_MAX (8)

struct cluster_footprint{
    uint8_t  nmembers;
    uint32_t members[CLUSTER_FOOTPRINT_MAX];
};

struct kh_footprint_s;

/* Buildings of one type within 'radius' of a cluster's anchor join it when
 * they are completed, and act as one: their storage is pooled. 
 */
void                  G_Cluster_SetType(uint32_t uid, const char *type, float radius);
int                   G_Cluster_Of(uint32_t uid);
int                   G_Cluster_PendingOf(uint32_t uid);
uint32_t              G_Cluster_Anchor(int cluster_id);
size_t                G_Cluster_Members(int cluster_id, size_t maxout, uint32_t out[]);
size_t                G_Cluster_Footprint(uint32_t uid, size_t maxout, uint32_t out[]);
uint32_t              G_Cluster_FootprintAnchor(uint32_t uid);
struct kh_footprint_s *G_Cluster_CopyFootprintsInto(struct kh_footprint_s *dst);
/* Change counter of the footprints, moved by every change to a cluster's members */
uint64_t              G_Cluster_FootprintsGen(void);
uint32_t              G_Cluster_NearestMember(int cluster_id, vec2_t pos);
void                  G_Cluster_SetIcon(const char *path);
size_t                G_Cluster_GetAll(size_t maxout, int out[]);
/* Every cluster, those of sites alone among them 
 */
size_t                G_Cluster_GetAllWithPending(size_t maxout, int out[]);
size_t                G_Cluster_Pending(int cluster_id, size_t maxout, uint32_t out[]);
/* How far by path the district of a hub reaches; a cluster's is its members' farthest, or with
 * none standing its sites' 
 */
void                  G_Cluster_SetReach(uint32_t uid, float reach);
float                 G_Cluster_ReachOf(uint32_t uid);
float                 G_Cluster_Reach(int cluster_id);
const char           *G_Cluster_Type(int cluster_id);
int                   G_Cluster_Faction(int cluster_id);

/* The colour the cluster is told apart by, false for no such cluster 
 */
bool                  G_Cluster_Colour(int cluster_id, struct nk_color *out);

/* The cluster a building of 'type' placed at 'pos' would join, or 0 for a new one 
 */
int                   G_Cluster_PreviewJoin(const char *type, int faction, vec2_t pos, float radius);
void                  G_Cluster_SetPreview(uint32_t uid, int cluster_id);
bool                  G_Cluster_TypeOf(uint32_t uid, char *out_type, size_t len, float *out_radius);

/*###########################################################################*/
/* GAME DISTRICTS                                                            */
/*###########################################################################*/

/* A cell of the map belongs, for each faction, to the hub cluster that reaches it by path with the
 * least share of its own reach spent, and to none past a whole reach; a building, to the district
 * of the land it stands on. 
 */

int                   G_District_At(int faction, bool water, vec2_t pos, float *out_cost);
/* A copy of the districts for the script thread, refreshed on the main thread
 * when they changed */
struct district_snapshot;
struct district_snapshot *G_District_SnapshotNew(void);
void G_District_SnapshotFree(struct district_snapshot *snap);
void G_District_SnapshotUpdate(struct district_snapshot *snap);
int  G_District_AtFrom(const struct district_snapshot *snap, int faction, bool water, 
                       vec2_t pos, float *out_cost);
int                   G_District_Of(uint32_t uid);

/* The district whose hub the building is one of the buildings of, or 0 
 */
int                   G_District_HubOf(uint32_t building);
/* Whether the position lies in one of the faction's districts 
 */
bool                  G_District_InTerritory(int faction, bool water, vec2_t pos);

/* A node on the water counts for the land at its edge 
 */
int                   G_District_OfNode(int faction, uint32_t node, float *out_cost);

/* The district of the cell of the faction's land nearest the position for which 'pred' holds
 * and which can be walked to from there, and that cell's centre; 0 for none 
 */
int                   G_District_NearestCell(int faction, vec2_t pos, bool (*pred)(int district, void *arg),
                                             void *arg, vec2_t *out_pos);
void                  G_District_Update(void);
void                  G_District_SetShow(bool on);
void                  G_District_SetShowBorders(bool on);
bool                  G_District_GetShow(void);

/* A shade of each of the map's cells the scripts set, drawn over the ground
 * while shown; rows * cols RGBA bytes, a cell with no alpha left as it is 
 */
bool                  G_District_LensGrid(int *out_rows, int *out_cols);
vec2_t                G_District_CellCenter(int r, int c);
bool                  G_District_SetLens(const uint8_t *rgba, size_t ncells);
bool                  G_District_LensReady(void);
void                  G_District_ShowLens(bool on);
bool                  G_District_LensShown(void);

/* Shows one district alone, or none for 0 
 */
void                  G_District_SetFocus(int district);
int                   G_District_GetFocus(void);

/* Shows the cells a hub of the given reach placed at 'pos' would take over; returns how many 
 */
int                   G_District_SetPreview(bool on, int faction, vec2_t pos, float reach);

/* With the rules on, a hub may only be placed outside every faction's land, its hubs' and those
 * being built's, and any other building only in its own faction's 
 */
void                  G_District_SetRules(bool on);
bool                  G_District_GetRules(void);
bool                  G_District_AllowsBuilding(uint32_t uid);
/* The district, standing or being built, that holds the position for the faction 
 */
int                   G_District_ClaimAt(int faction, vec2_t pos);

/*###########################################################################*/
/* GAME PROVISIONS                                                           */
/*###########################################################################*/

enum provision_tier{
    PROVISION_FED = 0,
    PROVISION_HUNGRY,
    PROVISION_STARVING,
    PROVISION_NUM_TIERS
};

/* How long a unit is hungry before it starves, unless told otherwise 
 */
#define PROVISION_STARVE_AFTER_S (180.0f)

/* Makes the unit live on 'good': it holds 'max_meals' and eats one every 
 * 'interval_s', starving after 'starve_after_s' without; with 'automatic', 
 * it goes for food by itself when hungry 
 */
bool G_Provision_Set(uint32_t uid, const char *good, int max_meals, float interval_s, 
                     float starve_after_s, bool automatic);
int  G_Provision_Tier(uint32_t uid);

/* The ms until the unit's next meal when fed, until it starves when hungry,
 * and for which it has starved when starving 
 */
uint32_t G_Provision_TimerMs(uint32_t uid);
void G_Provision_SetAutomatic(uint32_t uid, bool on);
bool G_Provision_GetAutomatic(uint32_t uid);

/* Sends the unit to eat at the nearest store of its food; false if there is none 
 */
bool G_Provision_Fetch(uint32_t uid);

/* Whether the unit is on its way to a meal 
 */
bool G_Provision_Fetching(uint32_t uid);

/* Has the unit eat from the store it is in or at, if it has room for a meal and the store holds
 * its food. False if it took none. 
 */
bool G_Provision_EatAt(uint32_t uid, uint32_t site);

/* A store with a reach hands what it holds to the units of its faction within it, where they
 * stand, as they need it; one in a group, to that group's units alone. 0 for none 
 */
void  G_Provision_SetServeRadius(uint32_t site, float radius);
float G_Provision_GetServeRadius(uint32_t site);
/* Whether the unit lives on the good or shoots it */
bool  G_Provision_Uses(uint32_t uid, const char *good);

/* Billeted, a unit standing in or near its realm's territory is fed from its
 * district's stores where it stands, before it goes hungry, and never walks to one 
 */
void G_Provision_SetBillet(uint32_t uid, bool on);
bool G_Provision_GetBillet(uint32_t uid);

/* Sent on an order it would be hungry before the end of, a unit eats first and
 * its duty takes it on afterwards; whether it went to eat 
 */
bool G_Provision_EatFirst(uint32_t uid, uint32_t target);

/* Makes a ranged unit shoot 'good': each unit of it holds 'shots_per_unit' 
 * shots and it carries 'max_units'; with 'automatic', it goes for more by 
 * itself when running low. The unit starts with a full quiver. 
 */
bool G_Provision_SetQuiver(uint32_t uid, const char *good, int shots_per_unit, int max_units, 
                           bool automatic);
void G_Provision_SetAutoResupply(uint32_t uid, bool on);
bool G_Provision_GetAutoResupply(uint32_t uid);
bool G_Provision_Resupply(uint32_t uid);

/* The shots the unit's quiver holds when full; 0 without one 
 */
int  G_Provision_QuiverCapacity(uint32_t uid);
void G_Provision_Counts(int faction, int out[PROVISION_NUM_TIERS]);

/* The meals per minute the faction's units eat, per district they are in 
 */
size_t G_Provision_Demand(int faction, size_t maxout, int out_districts[], float out_rates[]);

/*###########################################################################*/
/* GAME GROUPS                                                               */
/*###########################################################################*/

int                   G_Group_Lock(const uint32_t *uids, size_t nuids);
void                  G_Group_Unlock(int group_id);
int                   G_Group_ForEnt(uint32_t uid);
int                   G_Group_ForSet(const uint32_t *uids, size_t nuids);
const vec_entity_t   *G_Group_Members(int group_id);
void                  G_Group_SetBackgroundStyle(const struct nk_style_item *style);
void                  G_Group_SetFontColor(const struct nk_color *clr);
void                  G_Group_SetBonusColor(const struct nk_color *clr);
/* Under its bonuses a group's banner shows, for each good, the stock of it the group's stores
 * hold, while one of them has room for it and one of its members lives on or shoots it 
 */
bool                  G_Group_SetBannerGoods(size_t ngoods, const char *goods[], const char *icons[]);
bool                  G_Group_MouseOverUI(int mouse_x, int mouse_y);


/*###########################################################################*/
/* GAME MOVEMENT                                                             */
/*###########################################################################*/

void G_Move_SetMoveOnLeftClick(void);
void G_Move_SetAttackOnLeftClick(void);
void G_Move_SetClickEnabled(bool on);
bool G_Move_GetClickEnabled(void);

void G_Move_AttackInFormation(vec_entity_t *ents, vec2_t target,
                              vec2_t orientation, enum formation_type type);

/*###########################################################################*/
/* GAME COMBAT                                                               */
/*###########################################################################*/

enum combat_stance{
    /* The entity will move to attack anyone within 
     * its' target acquisition radius. 
     */
    COMBAT_STANCE_AGGRESSIVE,
    /* The entity will attack entities within its' attack
     * range but it will not move from its' current position. 
     */
    COMBAT_STANCE_HOLD_POSITION,
    /* The entity will not take part in combat. */
    COMBAT_STANCE_NO_ENGAGEMENT,
};

/* Opaque IDs in [0, *_TYPE_MAX); the scripting layer defines what they mean.
 * Type 0 is the default, so scripts should keep [0][0] at 1.0.
 */
#define DAMAGE_TYPE_MAX  8
#define ARMOUR_TYPE_MAX  8

/* Incoming damage is scaled by ARMOUR_K / (ARMOUR_K + armour), so ARMOUR_K
 * points halve it. Every point adds the same amount of effective HP, while the
 * blocked fraction it buys shrinks: the typical band is [0, 100], scaling well
 * to 200, with the returns falling away past that. The cap is the 99% mark;
 * total immunity is not reachable through armour and is a separate flag.
 */
#define ARMOUR_K           100
#define ARMOUR_MIN_POINTS  0
#define ARMOUR_MAX_POINTS  9900

/* Timed stat modifiers. A flat amount is in the same units as the stat it
 * moves; COMBAT_MOD_INVULNERABLE is a latch, where any positive amount grants
 * immunity. The kind is serialized as a raw integer, so new kinds go before
 * COMBAT_MOD_MAX and never in the middle.
 */
enum combat_mod_kind{
    COMBAT_MOD_ARMOUR = 0,
    COMBAT_MOD_DAMAGE,
    COMBAT_MOD_SPEED,
    COMBAT_MOD_RANGE,
    COMBAT_MOD_INVULNERABLE,
    COMBAT_MOD_MAX
};

/* A tag is the identity of a named bonus: same tag means the same bonus, so
 * re-applying refreshes rather than stacks. Like the damage and armour types,
 * the scripting layer defines what the tags mean, including the icon the group
 * banner draws beside the amount.
 */
#define COMBAT_MOD_TAG_LEN    64
#define COMBAT_BONUS_ICON_LEN 128

/* A highlight outlines the set of units a bonus is reaching, for as long as the
 * player is asking. Drawn from the live membership, so nothing has to be handed
 * back to the engine as units come and go.
 */
/* The ring under each affected unit. The extent of the reach is marked by the
 * range indicator instead, so that every ability draws it the same way.
 */
struct bonus_highlight{
    bool   active;
    vec3_t color;
    float  width;
};

/* One tag moves one stat. 
 */
struct group_bonus_desc{
    char                 tag[COMBAT_MOD_TAG_LEN];
    char                 icon[COMBAT_BONUS_ICON_LEN];
    enum combat_mod_kind kind;
    float                amount;
    bool                 percent;
};

struct proj_fire_desc{
    /* How many frames into the "fire" animation
     * do we launch it? 
     */
    size_t frame_offset;
    int    fire_mode;
    /* The name of the bone of the firing entity 
     * from which the projectile will be spawned. 
     * A first byte of NUL (0) means the value is 
     * not used. 
     */
    char   bone_name[64];
    /* When present, this is the offset from the 
     * position of bone_name bone. When bone_name
     * is not used, this is the offset from the local
     * origin. 
     */
    vec3_t offset;
};

/* Shots a ranged unit has left; AMMO_UNLIMITED for one that needs no ammunition 
 */
#define AMMO_UNLIMITED (-1)

void  G_Combat_AttackUnit(uint32_t uid, uint32_t target);
bool  G_Combat_GroundAttackOnly(uint32_t uid);

void  G_Combat_SetStance(uint32_t uid, enum combat_stance stance);
void  G_Combat_SetCurrentHP(uint32_t uid, int hp);
int   G_Combat_GetCurrentHP(uint32_t uid);
void  G_Combat_UpdateRef(int oldfac, int newfac, vec2_t pos);
bool  G_Combat_IsDying(uint32_t uid);

void  G_Combat_SetBaseArmour(uint32_t uid, int armour);
int   G_Combat_GetBaseArmour(uint32_t uid);

/* Bridges between the flat points the simulation uses and the blocked fraction
 * the scripts author. A fraction at or above 1.0 saturates at the cap.
 */
int   G_Combat_ArmourPointsForFrac(float frac);
float G_Combat_FracForArmourPoints(int armour);
void  G_Combat_SetInvulnerable(uint32_t uid, bool on);
bool  G_Combat_GetInvulnerable(uint32_t uid);

/* A 'secs' of 0 keeps the modifier until it is removed by tag or cleared. A tag
 * may be NULL; adding one that matches a live tag replaces it, which is what
 * makes re-applying an aura idempotent. A 'percent' modifier scales the base
 * stat it moves, so 0.2 is +20%; it is resolved against the base every time the
 * sums are rebuilt.
 */
void  G_Combat_AddModifier(uint32_t uid, enum combat_mod_kind kind, float amount,
                           bool percent, uint32_t secs, const char *tag);
void  G_Combat_RemoveModifier(uint32_t uid, const char *tag);
void  G_Combat_ClearModifiers(uint32_t uid);
float G_Combat_GetBonus(uint32_t uid, enum combat_mod_kind kind);
int   G_Combat_GetEffectiveArmour(uint32_t uid);
int   G_Combat_GetEffectiveDamage(uint32_t uid);
float G_Combat_GetEffectiveRange(uint32_t uid);
bool  G_Combat_GetEffectiveInvulnerable(uint32_t uid);

/* A group bonus is a standing contribution an entity makes to every member of
 * whatever group it is in. It is not a modifier record: the bonus is derived
 * from live membership, so it lapses the moment the entity leaves.
 */
void  G_Combat_SetGroupBonus(uint32_t uid, const struct group_bonus_desc *desc);
void  G_Combat_ClearGroupBonus(uint32_t uid, const char *tag);
int   G_Combat_GetGroupBonuses(uint32_t uid, struct group_bonus_desc *out, size_t maxout);
void  G_Combat_RefreshBonuses(uint32_t uid);

/* The aggregate of the group members' contributions, declared here rather than
 * beside the other group calls because it is only meaningful with the modifier
 * kinds in scope. Contributions are folded by tag, so eight bannermen carry one
 * bannerman's bonus while two differently-named bonuses both apply.
 * G_Group_RefreshBonus rebuilds the aggregate and re-derives the stats of every
 * member; a group_id of 0 is a no-op, so an ungrouped entity needs no guard.
 */
void  G_Group_GetBonus(int group_id, enum combat_mod_kind kind, float *out_flat,
                       float *out_percent);
void  G_Group_RefreshBonus(int group_id);
int   G_Group_GetBonuses(int group_id, struct group_bonus_desc *out, size_t maxout);
void  G_Group_SetHighlight(int group_id, const struct bonus_highlight *hl);
void  G_Combat_SetBaseDamage(uint32_t uid, int dmg);
int   G_Combat_GetBaseDamage(uint32_t uid);
/* Every entity's base damage, as of the last tick, and a counter that moves
 * when any of them changed
 */
uint64_t G_Combat_BaseDamageGen(void);
void  G_Combat_CopyBaseDamage(struct kh_id_s *dst);
void  G_Combat_CopyRanges(struct kh_range_s *dst);
void  G_Combat_SetMaxHP(uint32_t uid, int hp);
void  G_Combat_Kill(uint32_t uid);
void  G_Combat_SetAmmo(uint32_t uid, int shots);
int   G_Combat_GetAmmo(uint32_t uid);
int   G_Combat_GetMaxHP(uint32_t uid);
void  G_Combat_SetRange(uint32_t uid, float range);
float G_Combat_GetRange(uint32_t uid);
void  G_Combat_SetProjDesc(uint32_t uid, const struct proj_desc *pd);
void  G_Combat_SetProjFireDesc(uint32_t uid, const struct proj_fire_desc *fd);
void  G_Combat_SetCorpseModel(uint32_t uid, const char *dir, const char *pfobj, vec3_t scale);
bool  G_Combat_GetHPDisplay(uint32_t uid, int *out_curr, int *out_max);
enum combat_stance G_Combat_GetStance(uint32_t uid);

void  G_Combat_SetDamageType(uint32_t uid, int type);
int   G_Combat_GetDamageType(uint32_t uid);
void  G_Combat_SetArmourType(uint32_t uid, int type);
int   G_Combat_GetArmourType(uint32_t uid);

/* 'mult' is an 'nrows' x 'ncols' row-major array of multipliers indexed
 * [damage_type][armour_type]; it may be smaller than the capacity, in which
 * case the remaining cells are 1.0. All 1.0 by default, which leaves the damage
 * arithmetic exactly as it is without a table. The getter always writes the
 * full DAMAGE_TYPE_MAX * ARMOUR_TYPE_MAX array.
 */
void  G_Combat_SetDamageTable(const float *mult, int nrows, int ncols);
void  G_Combat_GetDamageTable(float *out_mult);

/*###########################################################################*/
/* GAME ENTITY PATH                                                          */
/*###########################################################################*/

/* Takes an entity the movement does not move along a smooth path, facing the way
 * it goes and leaning into its turns by up to 'bank' degrees. The path is from
 * where it stands through 'points'. 'leg_ms' is how long it takes to reach each
 * from the one before, or NULL for the legs to share 'duration_ms' by their
 * lengths. An eased path starts and ends at rest.
 */
bool           G_EntityPath_Start(uint32_t uid, const vec3_t *points, size_t npoints,
                                  const float *leg_ms, float duration_ms, float bank, bool ease);
void           G_EntityPath_Stop(uint32_t uid);
bool           G_EntityPath_Active(uint32_t uid);

/*###########################################################################*/
/* GAME POSITION                                                             */
/*###########################################################################*/

bool           G_Pos_Set(uint32_t uid, vec3_t pos);
vec3_t         G_Pos_Get(uint32_t uid);
vec2_t         G_Pos_GetXZ(uint32_t uid);
/* Where a unit is drawn this frame: part way along its last movement step,
 * which the simulated position leads by up to a step. False for an entity
 * drawn where it is simulated.
 */
bool           G_RenderTransform(uint32_t uid, vec3_t *out_pos, quat_t *out_rot);
vec3_t         G_Pos_GetRender(uint32_t uid);

vec3_t         G_Pos_GetFrom(struct kh_pos_s *table, uint32_t uid);
vec2_t         G_Pos_GetXZFrom(struct kh_pos_s *table, uint32_t uid);
bool           G_Pos_HasFrom(struct kh_pos_s *table, uint32_t uid);

int            G_Pos_EntsInRect(vec2_t xz_min, vec2_t xz_max, uint32_t *out, size_t maxout);
void           G_Pos_FlowStats(uint32_t *out_nmoved, float *out_disp);
void           G_CullStats(int *out_ncands, int *out_nvis);
void           G_StageTimes(uint32_t out[7]);
void           G_Move_InterpStats(uint32_t *out_nunits, uint32_t *out_us);
int            G_Pos_EntsInRectFrom(struct bg_ent_s *tree, struct kh_id_s *flags,
                                    vec2_t xz_min, vec2_t xz_max, uint32_t *out, size_t maxout);
int            G_Pos_EntsInRectWithPred(vec2_t xz_min, vec2_t xz_max, uint32_t *out, size_t maxout,
                                        bool (*predicate)(uint32_t ent, void *arg), void *arg);
int            G_Pos_EntsInCircle(vec2_t xz_point, float range, uint32_t *out, size_t maxout);
int            G_Pos_EntsInCircleFrom(struct bg_ent_s *tree, struct kh_id_s *flags,
                                      vec2_t xz_point, float range, uint32_t *out, size_t maxout);
int            G_Pos_EntsInCircleWithPred(vec2_t xz_point, float range, uint32_t *out, size_t maxout,
                                  bool (*predicate)(uint32_t ent, void *arg), void *arg);
int            G_Pos_EntsNearSegment(vec2_t a, vec2_t b, vec_entity_t *out);
/* Whether the point lies within the circle as the queries of the grid reckon it */
bool           G_Pos_InCircle(vec2_t xz_point, vec2_t centre, float range);

uint32_t       G_Pos_Nearest(vec2_t xz_point);
uint32_t       G_Pos_NearestWithPred(vec2_t xz_point, 
                                     bool (*predicate)(uint32_t ent, void *arg), 
                                     void *arg, float max_range);

/*###########################################################################*/
/* GAME FOG-OF-WAR                                                           */
/*###########################################################################*/

/* Whether the fog is drawn: not when it is off, or left out of the picture */
bool  G_Fog_InPicture(void);
bool  G_Fog_ObjExplored(uint16_t fac_mask, uint32_t uid, const struct obb *obb);
/* G_Fog_ObjExplored without memoizing a newly explored object: '*out_mark'
 * says that G_Fog_MarkExplored should, on the main thread */
bool  G_Fog_ObjExploredPeek(uint16_t fac_mask, uint32_t uid, const struct obb *obb, bool *out_mark);
void  G_Fog_MarkExplored(uint32_t uid);
bool  G_Fog_ObjVisible(uint16_t fac_mask, const struct obb *obb);
bool  G_Fog_Visible(int faction_id, vec2_t xz_pos);
bool  G_Fog_ObjVisibleFrom(uint32_t *state, bool enabled, 
                           uint16_t fac_mask, const struct obb *obb);
bool  G_Fog_PlayerVisible(vec2_t xz_pos);
bool  G_Fog_Explored(int faction_id, vec2_t xz_pos);
bool  G_Fog_PlayerExplored(vec2_t xz_pos);
void  G_Fog_RenderChunkVisibility(int faction_id, int chunk_r, int chunk_c, mat4x4_t *model);
void  G_Fog_ExploreMap(int faction_id);
void  G_Fog_Enable(void);
void  G_Fog_Disable(void);

/*###########################################################################*/
/* GAME BUILDING                                                             */
/*###########################################################################*/

bool   G_Building_Mark(uint32_t uid);
bool   G_Building_Found(uint32_t uid, bool blocking);
bool   G_Building_Supply(uint32_t uid);
bool   G_Building_Complete(uint32_t uid);
bool   G_Building_Unobstructed(uint32_t uid);
bool   G_Building_Placeable(uint32_t uid);

/* Whether a marked site can be founded: placeable but for its own set aside ground,
 * with nobody standing on it 
 */
bool   G_Building_Foundable(uint32_t uid);
int    G_Building_ClearFootprint(uint32_t uid);
bool   G_Building_IsMarked(uint32_t uid);
bool   G_Building_IsFounded(uint32_t uid);
bool   G_Building_IsSupplied(uint32_t uid);
bool   G_Building_IsCompleted(uint32_t uid);
void   G_Building_SetVisionRange(uint32_t uid, float vision_range);
float  G_Building_GetVisionRange(uint32_t uid);
int    G_Building_GetRequired(uint32_t uid, const char *rname);
bool   G_Building_SetRequired(uint32_t uid, const char *rname, int req);
size_t G_Building_GetAllRequired(uint32_t uid, size_t maxout, 
                                 const char *names[], int amounts[]);
void   G_Building_SetPathable(uint32_t uid, bool pathable);
bool   G_Building_GetPathable(uint32_t uid);
void   G_Building_SetRallyPoint(uint32_t uid, vec2_t pos);
vec2_t G_Building_GetRallyPoint(uint32_t uid);
void   G_Building_SetPositionRallyPointOnLeftClick(void);
void   G_Building_SetGroundTexture(uint32_t uid, const char *texture);
const char *G_BuildingGetGroundTexture(uint32_t uid);

/*###########################################################################*/
/* GAME BUILDER                                                              */
/*###########################################################################*/

bool G_Builder_Build(uint32_t uid, uint32_t building);

/* As the player's order: the builder sees the site through its supply until it stands 
 */
bool G_Builder_Order(uint32_t uid, uint32_t building);

/* Sends the builder to the site as the player's right click does: false when it is no site to build or mend 
 */
bool G_Builder_PlayerOrder(uint32_t uid, uint32_t building);
void G_Builder_SetBuildSpeed(uint32_t uid, int speed);
int  G_Builder_GetBuildSpeed(uint32_t uid);

/* The building it is on its way to or at work on, or NULL_UID 
 */
uint32_t G_Builder_Target(uint32_t uid);
size_t G_Builder_DebugDesc(uint32_t uid, char *out, size_t len);
size_t   G_Builder_Targets(size_t maxout, uint32_t out[]);
void G_Builder_SetBuildOnLeftClick(void);

/*###########################################################################*/
/* GAME RESOURCE                                                             */
/*###########################################################################*/

int         G_Resource_GetAmount(uint32_t uid);
void        G_Resource_SetAmount(uint32_t uid, int amount);
bool        G_Resource_SetName(uint32_t uid, const char *name);
const char *G_Resource_GetName(uint32_t uid);
const char *G_Resource_GetCursor(uint32_t uid);
bool        G_Resource_SetCursor(uint32_t uid, const char *cursor);
void        G_Resource_SetIcon(const char *name, const char *path);
const char *G_Resource_GetIcon(const char *name);
int         G_Resource_GetAllNames(size_t maxout, const char* out[]);
void        G_Resource_UpdateSelectionRadius(uint32_t uid, float radius);
bool        G_Resource_GetReplenishable(uint32_t uid);
void        G_Resource_SetReplenishable(uint32_t uid, bool set);
bool        G_Resource_GetInstant(uint32_t uid);
void        G_Resource_SetInstant(uint32_t uid, bool set);
bool        G_Resource_GetDormant(uint32_t uid);

/* How far a load gathered at the node goes to the faction's nearest store that
 * takes it: a heuristic, as the crow flies with a detour, reckoned now and then 
 */
float       G_Resource_DropDistance(uint32_t uid, int faction);
void        G_Resource_SetDormant(uint32_t uid, bool set);
int         G_Resource_GetHuntHits(uint32_t uid);
void        G_Resource_SetHuntHits(uint32_t uid, int hits);

/* How many gatherers may work the resource at once, 0 for no limit of its
 * own. One who works a resource with a limit holds a place at it for as long
 * as gathering its good is his duty: through his loads to the store and his
 * meals, until he is given other work or takes a place elsewhere. 
 */
int         G_Resource_GetMaxGatherers(uint32_t uid);
void        G_Resource_SetMaxGatherers(uint32_t uid, int max);
/* The places left for gatherers at the faction's and nobody's resources of
 * the good, or -1 if one of them takes any number */
int         G_Resource_FreePlaces(const char *rname, int faction);
/* Whether any node of the good with something left to gather lies in one of the faction's districts */
bool        G_Resource_AnyInTerritory(const char *rname, int faction);
/* Appends the resources that take only so many gatherers at once */
void        G_Resource_GetAllLimited(vec_entity_t *out);
/* Every resource of the good, in no order but the same for the same history */
void        G_Resource_GetAllNamed(const char *rname, vec_entity_t *out);
bool        G_Resource_SetReplenishAmount(uint32_t uid, const char *rname, int amount);
int         G_Resource_GetReplenishAmount(uint32_t uid, const char *rname);
int         G_Resource_GetRestoredAmount(uint32_t uid);
void        G_Resource_SetRestoredAmount(uint32_t uid, int amount);

/*###########################################################################*/
/* GAME HARVESTER                                                            */
/*###########################################################################*/

enum tstrategy{
    /* The harvester will take resources from the closest eligible
     * storage site, ragardless of whether or not that will cause 
     * the stored amount to dip under the desired stockpile amount. 
     */
    TRANSPORT_STRATEGY_NEAREST,
    /* The harvester will respect the desired stockpile settings of 
     * all storage sites and take resources only from those sites 
     * that have 'excess' resources. 
     */
    TRANSPORT_STRATEGY_EXCESS,
    /* The harvester will attempt to gather resources to keep the 
     * target storage site saturated. The harvester will fall back 
     * to the 'NEAREST' strategy. 
     */
    TRANSPORT_STRATEGY_GATHERING,
};

void  G_Harvester_SetGatherOnLeftClick(void);
void  G_Harvester_SetPickUpOnLeftClick(void);
void  G_Harvester_SetDropOffOnLeftClick(void);
void  G_Harvester_SetTransportOnLeftClick(void);

bool  G_Harvester_Gather(uint32_t uid, uint32_t storage);
bool  G_Harvester_PickUp(uint32_t uid, uint32_t storage);
bool  G_Harvester_DropOff(uint32_t uid, uint32_t storage);
bool  G_Harvester_Transport(uint32_t uid, uint32_t storage);

bool  G_Harvester_SetGatherSpeed(uint32_t uid, const char *rname, float speed);
float G_Harvester_GetGatherSpeed(uint32_t uid, const char *rname);
bool  G_Harvester_SetMaxCarry(uint32_t uid, const char *rname, int max);
int   G_Harvester_GetMaxCarry(uint32_t uid, const char *rname);
bool  G_Harvester_SetCurrCarry(uint32_t uid, const char *rname, int curr);
int   G_Harvester_GetCurrCarry(uint32_t uid, const char *rname);
void  G_Harvester_ClearCurrCarry(uint32_t uid);
void  G_Harvester_SetStrategy(uint32_t uid, enum tstrategy strat);
int   G_Harvester_GetStrategy(uint32_t uid);
bool  G_Harvester_IncreaseTransportPrio(uint32_t uid, const char *rname);
bool  G_Harvester_DecreaseTransportPrio(uint32_t uid, const char *rname);
int   G_Harvester_GetTransportPrio(uint32_t uid, size_t maxout, const char* out[]);

/* Whether the harvester could fetch the resource from somewhere for the site 
 */
bool  G_Harvester_HasTransportSource(uint32_t uid, uint32_t storage, const char *rname);

/* Fetches 'amount' of 'rname' from 'src' to 'dest' and goes idle: the jobs the automation hands out 
 */
bool  G_Harvester_TransportJob(uint32_t uid, uint32_t src, uint32_t dest, const char *rname, int amount);
int   G_Harvester_EnRoute(uint32_t dest, const char *rname);
/* The loads of the resource carriers of the target's faction bring it or are out to fetch for it:
 * what each holds of it, or a full load of it if nothing yet */
int   G_Harvester_LoadsBound(uint32_t dest, const char *rname);

/* The resource the harvester is out gathering for the stores, or NULL 
 */
const char *G_Harvester_Gathering(uint32_t uid);

/* The resource the harvester is to gather once it is done with what is in hand, or NULL 
 */
const char *G_Harvester_QueuedGather(uint32_t uid);

/* How many units are fetching, gathering or bringing 'rname' for 'dest' 
 */
int   G_Harvester_BoundFor(uint32_t dest, const char *rname);

/* The gatherers holding a place at a resource with a limit to them, 'exclude' not counted 
 */
int   G_Harvester_PlacesHeld(uint32_t resource, uint32_t exclude);

/* The resource with a limit to its gatherers that the harvester holds a place at, or NULL_UID 
 */
uint32_t G_Harvester_Place(uint32_t harvester);

/* How much of 'rname' carriers on their way to 'src' are to take from it 
 */
int   G_Harvester_PickupsPending(uint32_t src, const char *rname);
size_t G_Harvester_GetGatherable(uint32_t uid, size_t maxout, const char *out[]);

/* The nearest node of 'rname' within 'radius' of 'origin' that the harvester can gather 
 * and that has a place left for it
 */
uint32_t G_Harvester_NearestResource(uint32_t uid, vec2_t origin, const char *rname, float radius);

/* The nodes of the good within the radius of the origin, the way there untested 
 */
size_t G_Harvester_ResourcesNear(uint32_t uid, vec2_t origin, const char *rname, float radius,
                                 size_t maxout, uint32_t out[]);
bool  G_Harvester_ResourceReachable(uint32_t uid, uint32_t resource);

/* Calls 'fn' with each node gatherers on their way to one or at one are bound
 * for, and how many are */
void   G_Harvester_ForEachAimed(void (*fn)(uint32_t node, int count, void *arg), void *arg);
int    G_Harvester_CountBound(uint32_t dest, const char *rname);
size_t G_Harvester_DebugDesc(uint32_t uid, char *out, size_t len);
int   G_Harvester_CountGathering(int faction, const char *rname);
bool  G_Harvester_CanReachSite(uint32_t uid, uint32_t site);
bool  G_Harvester_JobInfo(uint32_t uid, uint32_t *out_src, uint32_t *out_dest, const char **out_rname, int *out_state);
int   G_Harvester_GetCurrTotalCarry(uint32_t uid);
int   G_Harvester_JobAmount(uint32_t uid);
bool  G_Harvester_SetDoNotTransport(uint32_t uid, const char *rname, bool set);
bool  G_Harvester_GetDoNotTransport(uint32_t uid, const char *rname);

/*###########################################################################*/
/* GAME STORAGE SITE                                                         */
/*###########################################################################*/

struct ss_delta_event{
    const char *name;
    int delta;
};

/* Why a site's request for a resource has gone unserved 
 */
enum request_status{
    REQUEST_OK = 0,
    /* No site of the faction can spare any */
    REQUEST_NO_SOURCE,
    /* No carrier is free to bring it */
    REQUEST_NO_CARRIER,
    /* No free carrier can reach both the source and the site */
    REQUEST_UNREACHABLE,
    /* The goods are only in other districts, and no carrier serves both */
    REQUEST_NOT_CONNECTED,
    /* The faction has some, but all of it is set aside where it lies */
    REQUEST_KEPT,
    /* The faction's spare goods are all promised to carriers already */
    REQUEST_PROMISED,
};

/* What a storage site does with a resource 
 */
enum ss_chip{
    /* Takes it in, and gives away what is above its Keep */
    SS_CHIP_STORE = 0,
    /* Also asks for it, up to its Keep */
    SS_CHIP_COLLECT,
    /* Takes it in, and never gives it away */
    SS_CHIP_HOLD,
    /* Has no room for it: takes none in, and gives all of it away */
    SS_CHIP_OFF,
    /* Asks for it up to its Keep, and lets all of it go on: a staging point,
     * such as a dock between boats and carts 
     */
    SS_CHIP_RELAY,
    /* A relay that sends it away: asks for it up to its Keep from any but a
     * relay or another such, and lets all of it go on, to relays too. The
     * dock that ships a good off to a relay across the water 
     */
    SS_CHIP_EXPORT,
};

enum ss_priority{
    SS_PRIORITY_LOW = 0,
    SS_PRIORITY_NORMAL,
    SS_PRIORITY_URGENT,
    /* Above everything the player can set: the rations workers live on */
    SS_PRIORITY_UPKEEP,
};

/* Goods that a falling storage site, or one leaving its cluster, could not 
 * keep, thrown on the ground by it 
 */
struct ss_spill_event{
    float       x, z;
    int         faction_id;
    const char *name;
    int         amount;
};

/* Whether the strip over each of the player's storage sites shows always, only
 * over the one picked out, or never 
 */
enum ss_ui_mode{
    SS_UI_SHOW_ALWAYS = 0,
    SS_UI_SHOW_SELECTED,
    SS_UI_SHOW_NEVER,
};

bool G_StorageSite_SetCapacity(uint32_t uid, const char *rname, int max);
int  G_StorageSite_GetCapacity(uint32_t uid, const char *rname);
int  G_StorageSite_GetOwnCapacity(uint32_t uid, const char *rname);
void G_StorageSite_SetPriority(uint32_t uid, int priority);
int  G_StorageSite_GetPriority(uint32_t uid);
void G_StorageSite_SetKeep(uint32_t uid, const char *rname, int keep);
int  G_StorageSite_GetKeep(uint32_t uid, const char *rname);

/* What is held for a tribute on top of the keep: brought in and not given to other
 * stores, but open to the player's building sites 
 */
void G_StorageSite_SetHeld(uint32_t uid, const char *rname, int held);
int  G_StorageSite_GetHeld(uint32_t uid, const char *rname);

/* What is laid up for the site's own district on top of the keep and what is held:
 * brought in, left by other stores unless one is running dry, and open to the
 * district's building sites alone
 */
void G_StorageSite_SetLaidUp(uint32_t uid, const char *rname, int amount);
int  G_StorageSite_GetLaidUp(uint32_t uid, const char *rname);

/* The rate the site eats a class of goods at, in one another's stead, set from
 * what it makes; the stock it works from, and asks for, follows from the rate
 * and how long a load takes to reach it 
 */
void   G_StorageSite_SetDraw(uint32_t uid, size_t nmembers, const char **members, float per_min,
                             int batch, int cap);
void   G_StorageSite_ClearDraw(uint32_t uid, const char *rname);
float  G_StorageSite_GetDraw(uint32_t uid, const char *rname);
int    G_StorageSite_WorkingStock(uint32_t uid, const char *rname);
int    G_StorageSite_LowMark(uint32_t uid, const char *rname);
float  G_StorageSite_MinutesOfStock(uint32_t uid, const char *rname);
size_t G_StorageSite_DrawMembers(uint32_t uid, const char *rname, size_t maxout, const char **out);
void   G_StorageSite_NoteRoute(uint32_t uid, float trip_s);

/* Seconds of play, as the routes are timed by 
 */
uint32_t G_StorageSite_NowS(void);
int  G_StorageSite_BoundFor(uint32_t uid);
int  G_StorageSite_BoundForGood(uint32_t uid, const char *rname);

/* The gatherers whose next load goes to the site, or its pool; NULL for all goods 
 */
int  G_StorageSite_Gatherers(uint32_t uid, const char *rname);

/* The builders of the site, or its pool, at any stage of raising it 
 */
int  G_StorageSite_Builders(uint32_t uid);
float G_StorageSite_Rate(uint32_t uid, const char *rname);
void G_StorageSite_SetChip(uint32_t uid, const char *rname, enum ss_chip chip);
enum ss_chip G_StorageSite_GetChip(uint32_t uid, const char *rname);

/* How much of a resource the site asks to be brought 
 */
int  G_StorageSite_Request(uint32_t uid, const char *rname);

/* How much of a resource the site can give away 
 */
int  G_StorageSite_Surplus(uint32_t uid, const char *rname);
enum ss_need{
    SS_NEED_NONE,
    /* It draws on the resource and holds less than its low mark */
    SS_NEED_DRY,
    /* It has next to nothing left to work from */
    SS_NEED_OUT,
    /* The same of a site the player or an order made urgent */
    SS_NEED_URGENT_DRY,
    SS_NEED_URGENT_OUT,
    SS_NUM_NEEDS
};
enum ss_need G_StorageSite_Need(uint32_t uid, const char *rname);
/* What it can give a store in such need: to one running dry what it laid up
 * too, to one that is out what it would not work through for a while, and to
 * an urgent one all but its next cycles' worth, unless it is urgent itself */
int  G_StorageSite_SurplusInNeed(uint32_t uid, const char *rname, enum ss_need need);
int  G_StorageSite_SurplusForSite(uint32_t uid, const char *rname, uint32_t site);
int  G_StorageSite_SurplusForSowing(uint32_t uid, const char *rname);

/* The reserve the site holds back: its keep, or more for what its recipes need 
 */
int  G_StorageSite_GetReserve(uint32_t uid, const char *rname);
bool G_StorageSite_Accepts(uint32_t uid, const char *rname);
bool G_StorageSite_SetCurr(uint32_t uid, const char *rname, int curr);
int  G_StorageSite_GetCurr(uint32_t uid, const char *rname);
int  G_StorageSite_GetDesired(uint32_t uid, const char *rname);
bool G_StorageSite_SetDesired(uint32_t uid, const char *rname, int des);
int  G_StorageSite_GetStorableResources(uint32_t uid, size_t maxout, const char* out[]);
int  G_StorageSite_GetPlayerStored(const char *rname);
int  G_StorageSite_GetFactionStored(int faction, const char *rname);
int  G_StorageSite_GetFactionCapacity(int faction, const char *rname);
int  G_StorageSite_GetPlayerCapacity(const char *rname);
void G_StorageSite_RecordProduced(int faction_id, const char *rname, int amount);

/* Gathered by the harvester, counted for the district it gathers in 
 */
void G_StorageSite_RecordGathered(uint32_t uid, const char *rname, int amount);

/* The goods gathered in the district since the session began and how many of each 
 */
size_t G_StorageSite_DistrictGathered(int district, const char **out_names, int *out_totals, size_t maxout);

/* A load carried from one store to another: counted out of and into their districts if they differ 
 */
void G_StorageSite_RecordCarried(uint32_t src, uint32_t dest, const char *rname, int amount);

/* The goods carried into, and out of, the district from and to the others since the session began 
 */
size_t G_StorageSite_DistrictImported(int district, const char **out_names, int *out_totals, size_t maxout);
size_t G_StorageSite_DistrictExported(int district, const char **out_names, int *out_totals, size_t maxout);
void G_StorageSite_RecordConsumed(int faction_id, const char *rname, int amount);

/* Something the site made: its products or the units it trained. 'icon' NULL
 * shows the resource's icon 
 */
void G_StorageSite_RecordMade(uint32_t uid, const char *name, const char *icon, int amount);

/* A line shown under the site's strip, with a second icon and text after it
 * if given; a NULL text clears it 
 */
void G_StorageSite_SetNote(uint32_t uid, const char *icon, const char *text, bool warn,
                           const char *after_icon, const char *after_text);

/* How many of 'name' the site, or the pool it is in, made in the last minute 
 */
int  G_StorageSite_MadePerMinute(uint32_t uid, const char *name);
int  G_StorageSite_GetPlayerProduced(const char *rname);
int  G_StorageSite_GetPlayerConsumed(const char *rname);

/* Every resource stored, made or used up in the session 
 */
int  G_StorageSite_GetAllNames(size_t maxout, const char *out[]);
const char *G_StorageSite_StripLine(uint32_t uid, const char *rname);
void G_StorageSite_SetShowUI(bool show);
bool G_StorageSite_GetDoNotTakeLand(uint32_t uid);
void G_StorageSite_SetDoNotTakeLand(uint32_t uid, bool on);
bool G_StorageSite_GetDoNotTakeWater(uint32_t uid);
void G_StorageSite_SetDoNotTakeWater(uint32_t uid, bool on);

/* The nearest store the predicate takes, of the stores alone; a max_range of 0 is no limit 
 */
uint32_t G_StorageSite_NearestWithPred(vec2_t xz_point, bool (*predicate)(uint32_t ent, void *arg),
                                       void *arg, float max_range);

/*###########################################################################*/
/* GAME REGION                                                               */
/*###########################################################################*/

enum region_type{
    REGION_RECTANGLE,
    REGION_CIRCLE,
};

/* A region may carry an aura: a modifier applied to every entity inside it and
 * dropped as soon as one leaves. Only entities not at war with the owner are
 * affected, and the tag is a slot as everywhere else, so two overlapping auras
 * of the same tag do not stack.
 */
struct region_aura{
    bool                 active;
    uint32_t             owner;
    enum combat_mod_kind kind;
    float                amount;
    bool                 percent;
    char                 tag[COMBAT_MOD_TAG_LEN];
};

bool   G_Region_AddCircle(const char *name, vec2_t pos, float radius);
bool   G_Region_AddRectangle(const char *name, vec2_t pos, float xlen, float zlen);
void   G_Region_Remove(const char *name);
bool   G_Region_SetShown(const char *name, bool on);
bool   G_Region_GetShown(const char *name, bool *out);

bool   G_Region_SetPos(const char *name, vec2_t pos);
bool   G_Region_GetPos(const char *name, vec2_t *out);
void   G_Region_SetRender(bool on);
bool   G_Region_GetRender(void);

bool   G_Region_SetHighlight(const char *name, const struct bonus_highlight *hl);
bool   G_Region_SetAura(const char *name, const struct region_aura *aura);
bool   G_Region_ClearAura(const char *name);

/* Have the region track an entity's position. A uid of NULL_UID unpins it. 
 */
bool   G_Region_SetFollow(const char *name, uint32_t uid);

bool   G_Region_GetRadius(const char *name, float *out);
bool   G_Region_GetXLen(const char *name, float *out);
bool   G_Region_GetZLen(const char *name, float *out);

int    G_Region_GetNumEnts(const char *name);
int    G_Region_GetEnts(const char *name, size_t maxout, uint32_t ents[]);
bool   G_Region_ContainsEnt(const char *name, uint32_t uid);
bool   G_Region_ExploreFog(const char *name, int faction_id);
bool   G_Region_Explored(const char *name, uint16_t player_mask, bool *out);

/*###########################################################################*/
/* GAME ROADS                                                                */
/*###########################################################################*/

/* A road tile covers ROAD_TILE_SPAN x ROAD_TILE_SPAN map tiles, aligned to the
 * tiles of a chunk.
 */
#define ROAD_TILE_SPAN (4)

/* A unit going its way along the roads is this much faster on them 
 */
#define ROAD_SPEED_BONUS (1.5f)
#define ROAD_PLANK_SPEED_BONUS (2.0f)

enum road_kind{
    ROAD_KIND_DIRT,
    ROAD_KIND_PLANK,
    ROAD_NUM_KINDS,
};

/* The neighbours a road tile leads to, named by the direction on the road grid 
 */
enum road_link{
    ROAD_LINK_UP    = (1 << 0), /* row - 1 */
    ROAD_LINK_RIGHT = (1 << 1), /* column + 1 */
    ROAD_LINK_DOWN  = (1 << 2), /* row + 1 */
    ROAD_LINK_LEFT  = (1 << 3), /* column - 1 */
    ROAD_LINK_ALL   = 0xf,
};

struct road_desc{
    int r, c;
};

#define MAX_ROAD_VARIANTS (4)

/* The decal images drawn for a road tile, by its mask of road_link flags. A 
 * tile picks one of the variants for its mask.
 */
struct road_tileset{
    int  nvariants[ROAD_LINK_ALL + 1];
    char paths[ROAD_LINK_ALL + 1][MAX_ROAD_VARIANTS][MAX_DECAL_PATH_LEN];
};

void   G_Roads_Clear(void);
bool   G_Roads_DescForPoint(vec2_t xz, struct road_desc *out);
bool   G_Roads_DescForTile(const struct tile_desc *td, struct road_desc *out);
bool   G_Roads_Bounds(struct road_desc rd, vec2_t *out_min, vec2_t *out_max);
bool   G_Roads_Add(struct road_desc rd);
bool   G_Roads_Remove(struct road_desc rd);
bool   G_Roads_Link(struct road_desc a, struct road_desc b);
bool   G_Roads_Unlink(struct road_desc a, struct road_desc b);
bool   G_Roads_Get(struct road_desc rd, uint8_t *out_links);
bool   G_Roads_SetKind(struct road_desc rd, enum road_kind kind);
bool   G_Roads_GetKind(struct road_desc rd, enum road_kind *out);

/* The speed bonus of the road under the point, or 1 off the roads 
 */
float  G_Roads_SpeedFactor(vec2_t xz);
float  G_Roads_SpeedBonus(bool plank);
void   G_Roads_SetSpeedBonus(float dirt, float plank);
size_t G_Roads_Count(void);
size_t G_Roads_GetAll(size_t maxout, struct road_desc out[], uint8_t out_links[]);
void   G_Roads_SetHover(const struct road_desc *rd);

/* Whether a road site may stand on the tile, which only ground that is not 
 * passable or explored and buildings prevent: units on it do not
 */
bool   G_Roads_Buildable(struct road_desc rd, int faction_id);
void   G_Roads_SetRefused(size_t ntiles, const struct road_desc tiles[]);
void   G_Roads_SetRender(bool on);

/* The images of one kind of road. NULL removes them: plank roads are then drawn as 
 * dirt ones, and those not at all.
 */
bool   G_Roads_SetTileset(enum road_kind kind, const struct road_tileset *tileset);
bool   G_Roads_GetTileset(enum road_kind kind, struct road_tileset *out);
bool   G_Roads_GetRender(void);

/* Draws the lines between road tiles about the cursor, or about the point
 * given, so that things can be lined up with roads not yet laid
 */
void   G_Roads_SetPlacementGrid(bool on, const vec2_t *centre);

/* The road tiles, built on or not, that the building's footprint overlaps, which a 
 * building units walk over leaves alone
 */
size_t G_Roads_TilesUnder(uint32_t uid, size_t maxout, struct road_desc out[]);

/*###########################################################################*/
/* GAME GARRISON                                                             */
/*###########################################################################*/

void G_Garrison_SetCapacityConsumed(uint32_t uid, int capacity);
int  G_Garrison_GetCapacityConsumed(uint32_t uid);
void G_Garrison_SetGarrisonableCapacity(uint32_t uid, int capacity);
int  G_Garrison_GetGarrisonableCapacity(uint32_t uid);
int  G_Garrison_GetCurrentGarrisoned(uint32_t uid);
bool G_Garrison_Enter(uint32_t garrisonable, uint32_t unit);
bool G_Garrison_EnterAsIngredient(uint32_t garrisonable, uint32_t unit);
void G_Garrison_GetIngredients(uint32_t uid, vec_entity_t *out);
bool G_Garrison_IsIngredient(uint32_t uid);
size_t G_Garrison_DebugDesc(uint32_t uid, char *out, size_t len);

/* Whether a unit sent to the building goes in as its ingredient: it has a unit queued 
 */
void G_Garrison_SetWantsIngredient(uint32_t garrisonable, bool wants);
bool G_Garrison_WantsIngredient(uint32_t garrisonable);
bool G_Garrison_Evict(uint32_t garrisonable, uint32_t unit, vec2_t target);
bool G_Garrison_EvictAll(uint32_t garrisonable, vec2_t target);
void G_Garrison_SetFontColor(const struct nk_color *clr);
void G_Garrison_SetBackgroundStyle(const struct nk_style_item *item);
void G_Garrison_SetIcon(const char *path);
void G_Garrison_SetShowUI(bool show);

/* How far below the building's top its garrison count reaches on screen, 0 when
 * it shows none 
 */
float G_Garrison_UIBottom(uint32_t uid);
void G_Garrison_SetEvictOnLeftClick(void);

/*###########################################################################*/
/* GAME DUTIES                                                               */
/*###########################################################################*/

#define DUTY_GOOD_LEN (32)

/* What a worker is at, kept through every interruption of it: a meal, a
 * flight, a trip to drop a load off, a wait for materials 
 */
enum duty_kind{
    DUTY_NONE,
    /* Gathering a good; the target is the store its loads go to */
    DUTY_GATHER,
    /* Raising a site, supplying it and fetching for it included */
    DUTY_BUILD,
    /* Keeping a store or site supplied with what it asks for */
    DUTY_SUPPLY,
    /* Holding a post of a workshop */
    DUTY_POST,
    /* Going into a building to be made into something else */
    DUTY_INGREDIENT
};

enum duty_by{
    DUTY_BY_PLAYER,
    DUTY_BY_CITY,
    DUTY_BY_AUTO
};

struct duty{
    enum duty_kind kind;
    enum duty_by   by;
    uint32_t       target;
    char           good[DUTY_GOOD_LEN];
    uint32_t       since_tick;
    /* A supplier with nothing to carry, standing by its target for the next request */
    bool           waiting;
    int            fails;
};

/* Who gives the unit's next duty; a unit with a duty has that one's giver changed 
 */
void G_Duty_SetBy(uint32_t uid, enum duty_by by);

/* Who gives the unit's next duty, whatever it holds now 
 */
void G_Duty_TagNext(uint32_t uid, enum duty_by by);
void G_Duty_End(uint32_t uid, const char *why);
bool G_Duty_Get(uint32_t uid, struct duty *out);

/* Ticks since the duty was taken on; 0 without one 
 */
uint32_t G_Duty_AgeTicks(uint32_t uid);
const char *G_Duty_KindName(enum duty_kind kind);
const char *G_Duty_ByName(enum duty_by by);
bool G_Duty_ParseBy(const char *name, enum duty_by *out);

/*###########################################################################*/
/* GAME COMMANDS                                                             */
/*###########################################################################*/

/* The orders a unit is given to carry out one after another, once the work
 * it is at comes to an end. 
 */
enum command_kind{
    COMMAND_BUILD,
};

struct command{
    enum command_kind kind;
    uint32_t          target;
};

/* Queue an order behind the unit's others. One with no work to do takes it up
 * at once. 
 */
bool G_Command_Push(uint32_t uid, struct command cmd);
void G_Command_Clear(uint32_t uid);

/* The unit's orders, in turn, until the queue next changes 
 */
const struct command *G_Command_Get(uint32_t uid, size_t *out_count);

/*###########################################################################*/
/* GAME AUTOMATION                                                           */
/*###########################################################################*/

/* The pinned work of a worker that only builds, at its district's sites or about itself 
 */
#define BUILD_PIN "Build"

/* The pin that keeps a worker left to itself to the posts of workshops 
 */
#define POSTS_PIN "Posts"

/* Whether a district's workers carry its goods to other districts: left to
 * the automation, the carts serve those flows first and workers fill the
 * gaps; or always; or never 
 */
enum carry_out_mode{
    CARRY_OUT_AUTO,
    CARRY_OUT_ON,
    CARRY_OUT_OFF,
};

/* What is wanted carried from one district to another, and how it is being met 
 */
#define MAX_CARRY_LANES (64)

struct carry_lane{
    int   faction;
    int   src_district;
    int   dest_district;
    char  rname[32];
    /* What the carts are planned to bring, and when the last of it arrives */
    int   by_carts;
    float last_eta_s;
    /* What workers were sent with instead, for delivering it sooner */
    int   by_workers;
    /* Wanted and to be had, with no cart able to bring it */
    int   uncovered;
};

/* One step of a worker's last decision about its work: what was weighed, and what came of it 
 */
struct work_step{
    const char *kind;
    const char *verdict;
    const char *why;
    char        rname[32];
    uint32_t    target;
    int         need;
    int         workers;
    int         wanted;
    /* What the realm can spare of the good, and what it means to have spare */
    int         stock;
    int         stock_target;
    float       score;
};

void G_Automation_GetIdle(vec_entity_t *out);
/* Whether the unit is one of those G_Automation_GetIdle gives */
bool G_Automation_IdleListed(uint32_t uid);

/* The worker the automation would send to an open post of the workshop, or NULL_UID 
 */
uint32_t G_Automation_PostWorker(uint32_t workshop);

/* The node of the good an automated worker is best sent to from where it
 * works: the nearest with room about it; NULL_UID for one not automated 
 */
uint32_t G_Automation_BestResource(uint32_t uid, const char *rname);
/* How far the worker carries a load of the good to a store by itself, 0 for as
 * far as it takes: what the realm has enough of waits for room nearby */
float G_Automation_HaulRange(uint32_t uid, const char *rname);
bool G_Automation_IsIdle(uint32_t uid);

/* Whether the worker is the player's to manage: of no city, and not left to the automation 
 */
bool G_Automation_PlayerManaged(uint32_t uid);

/* Takes the worker out of its city and the automation's hands into the player's 
 */
void G_Automation_MakePlayerManaged(uint32_t uid);

/* Makes the worker one of the district's own, managed by its city 
 */
void G_Automation_JoinCity(uint32_t uid, int district);

/* Who a script order given not as the player's is on behalf of 
 */
enum duty_by G_Automation_ManagedBy(uint32_t uid);

/* The realm's settings for how its automation goes about the work, by name:
 * carry_share, build_share, reach, breadth, man_workshops, pull_to_build, roam_far,
 * rebalance_s, tenure_s, stock_band, cart_grace_s, cart_local_leash, site_far_after_s, spare_stock
 */
bool G_Automation_SetOption(int faction, const char *name, float value);
bool G_Automation_GetOption(int faction, const char *name, float *out);

/* Sends an idle unit somewhere to wait for work without it counting as busy on the way 
 */
bool G_Automation_WalkIdle(uint32_t uid, vec2_t xz);
void G_Automation_SetAutomaticTransport(uint32_t uid, bool on);
bool G_Automation_GetAutomaticTransport(uint32_t uid);
void G_Automation_SetAutomaticWork(uint32_t uid, bool on);

/* Puts a carrier on District duty in the district of the hub cluster, or on Free duty with 0 
 */
void G_Automation_SetHomeDistrict(uint32_t uid, int district);
int  G_Automation_GetHomeDistrict(uint32_t uid);
bool G_Automation_GetAutomaticWork(uint32_t uid);

/* Whether the worker finding its own work takes posts in workshops 
 */
void G_Automation_SetAutomaticPosts(uint32_t uid, bool on);
bool G_Automation_GetAutomaticPosts(uint32_t uid);

/* A worker called up finds no work of its own and waits to be made into another unit
 */
void G_Automation_SetMobilized(uint32_t uid, bool on);
bool G_Automation_GetMobilized(uint32_t uid);

/* Keeps a worker left to itself to gathering one resource, or to building with BUILD_PIN; "" lets it choose 
 */
void G_Automation_SetPinnedWork(uint32_t uid, const char *rname);
const char *G_Automation_GetPinnedWork(uint32_t uid);

/* Whether the worker's gathering is of its own choosing, not an order 
 */
bool G_Automation_ChoseWork(uint32_t uid);

/* Records work a unit took up on its own, with 'kind' and 'why' strings that live for good 
 */
void G_Automation_TraceFollowOn(uint32_t uid, const char *kind, const char *why, 
                                const char *rname, uint32_t target);

/* How much a faction's workers favour gathering the good, 1 by default and 0 for 
 * not at all; a weight above 1 also lets that many times more gather it 
 */
void  G_Automation_SetGoodWeight(int faction, const char *rname, float weight);
float G_Automation_GetGoodWeight(int faction, const char *rname);

/* Goods the scheduler treats as one, such as every food; at most 8 members 
 */
bool  G_Automation_SetGoodClass(const char *name, const char *members[], size_t n);

/* The spare stock of the good a faction's gatherers keep up beyond what is asked for 
 */
void  G_Automation_SetStockTarget(int faction, const char *rname, int target);
int   G_Automation_GetStockTarget(int faction, const char *rname);

/* What a faction's gatherers are to bring in of the good a minute, beyond 
 * filling its stock; 0 for nothing 
 */
void  G_Automation_SetGatherRate(int faction, const char *rname, float per_min);
float G_Automation_GetGatherRate(int faction, const char *rname);

/* What one of a faction's gatherers brings in of the good a minute 
 */
float G_Automation_GathererRate(int faction, const char *rname);
void  G_Automation_NoteGathered(uint32_t uid, const char *rname, int amount);

/* A district's own weight for the good in place of its faction's; a negative 
 * weight is none, and what the getter returns when the district has none 
 */
void  G_Automation_SetDistrictWeight(int district, const char *rname, float weight);
float G_Automation_GetDistrictWeight(int district, const char *rname);

/* Whether workers carry goods from the district's stores to other districts; carts always do 
 */
void  G_Automation_SetWorkersCarryOut(int district, bool on);
bool  G_Automation_GetWorkersCarryOut(int district);
void  G_Automation_SetCarryOutMode(int district, enum carry_out_mode mode);
size_t G_Automation_CarryLanes(int faction, size_t maxout, struct carry_lane out[]);
enum carry_out_mode G_Automation_GetCarryOutMode(int district);

/* The supply chain as the scripts describe it, and what a walk of it from
 * the goods that leave it back to those gathered finds: what is asked of each
 * good and each process a minute, what each could give, and the hands for it.
 * Read by nothing yet but those who ask
 */
#define CHAIN_NAME_LEN   (32)
#define CHAIN_MAX_PARTS  (6)
#define CHAIN_MAX_GOODS  (64)
#define CHAIN_MAX_STEPS  (96)

struct chain_amount{
    char  good[CHAIN_NAME_LEN];
    float amount;
};

struct chain_good{
    char  name[CHAIN_NAME_LEN];
    /* Asked of it a minute in all, and of that by what leaves the chain */
    float demand;
    float final;
    /* The most links between it and a good that leaves the chain */
    int   depth;
    /* How many processes with a standing workshop make it; gathered with none */
    int   makers;
    bool  gathered;
    /* What could be had of it a minute; under 0 for a gathered good with no bound */
    float capacity;
    /* For a gathered good: what a gatherer brings a minute, the places at its
     * nodes (under 0 with no bound) and those taken, and the gatherers for the demand */
    float pace;
    int   places;
    int   places_held;
    int   hands;
    int   stock_target;
};

struct chain_step{
    char  process[CHAIN_NAME_LEN];
    float cycle_s;
    /* The cycles asked of it a minute and the most its posts could run */
    float cycles;
    float capacity;
    int   workshops;
    int   posts;
    int   manned;
    /* The posts that would run the cycles asked */
    int   hands;
    /* The posts asked of its busiest workshop by all the processes that one
     * runs, over the posts it has: over 1 it cannot run them all */
    float crowding;
};

bool G_Chain_SetProcess(const char *name, size_t nin, const struct chain_amount *in,
                        size_t nout, const struct chain_amount *out, float cycle_s);
bool G_Chain_Offer(uint32_t workshop, const char *process, int posts);
void G_Chain_Withdraw(uint32_t workshop);
/* A rate at which a good leaves the chain, under a name of the caller's; none at 0 */
bool G_Chain_SetSink(int faction, const char *name, const char *good, float per_min);
void G_Chain_Walk(int faction, size_t *inout_ngoods, struct chain_good *out_goods,
                  size_t *inout_nsteps, struct chain_step *out_steps);

/* How many of a faction's workers of no district build at once. A size 
 * under 0, which a faction starts with, leaves it to the automation: the 
 * crew then follows the sites that can be worked on 
 */
void G_Automation_SetCrewSize(int faction, int size);
int  G_Automation_GetCrewSize(int faction);
bool G_Automation_CrewFollowsSites(int faction);

/* How many of the faction's workers of no district are building or bound for a site 
 */
int  G_Automation_CrewBusy(int faction);

/* Whether a site that could be worked on has no builder because its faction's crew is
 * all busy, with how many of the crew are and its size
 */
bool G_Automation_AwaitsBuilders(uint32_t site, int *out_busy, int *out_size);

/* Why the site's request for the resource is unserved, and for how long it has waited 
 */
enum request_status G_Automation_RequestStatus(uint32_t site, const char *rname, int *out_waited_ms);

/* The tier of the site's open request for the good, as a name, or NULL with none open 
 */
const char *G_Automation_RequestTier(uint32_t site, const char *rname);

/* The steps of the worker's last decision, in the order they were weighed, and how long ago it was made 
 */
size_t G_Automation_GetTrace(uint32_t uid, size_t maxout, struct work_step out[], int *out_age_ms);

/* What befell the worker at its work since, the latest first, and how long ago each 
 */
size_t G_Automation_GetEvents(uint32_t uid, size_t maxout, struct work_step out[], int out_age_ms[]);

/* How many automated carriers are bound for the site's pool 
 */
int  G_Automation_AssignedTransporters(uint32_t site);

/* Whether a worker that gathered 'rname' at 'node' by its own choice should
 * stop at a drop-off: the realm holds enough of it, the node lies where the
 * good is no longer wanted, or a site near it wants builders 
 */
bool G_Automation_LeavesGathering(uint32_t uid, const char *rname, uint32_t node);
/* The same for one that gathers for a store as long as it asks: only the good's
 * gathering being off where it works takes it away
 */
bool G_Automation_LeavesFeeding(uint32_t uid, const char *rname, uint32_t node);

/* What the faction's sites can give away of a resource, and what they ask 
 * for and are not yet getting 
 */
void G_Automation_Balance(int faction, const char *rname, int *out_surplus, int *out_shortfall);

/* What the site's pool still asks for, net of what carriers bring it other than 'own_load' 
 */
int  G_Automation_Shortfall(uint32_t site, const char *rname, int own_load);

/* What the buildings a faction is raising still lack, loads on their way counted in, by
 * the district they stand in and the good
 */
struct site_need{
    int         district;
    const char *rname;
    int         amount;
};
size_t G_Automation_SiteNeeds(int faction, size_t maxout, struct site_need *out);

/* Whether a building site may draw on other districts for the good: at once where its own
 * district lays none up for it, else only once it has waited on its own for a while
 */
bool G_Automation_SiteDrawsFar(uint32_t site, const char *rname);

/* Whether the store is a hub short of what it lays up for a building of its district:
 * it is given what that building would be
 */
bool G_Automation_HubStockAwaited(uint32_t site, const char *rname);

/* What the faction's Upkeep requests being served are still short of: not for building with 
 */
int  G_Automation_UpkeepShort(int faction, const char *rname);

/* Whether a workshop has made enough of a good for now: its district can spare 'limit' of it,
 * and no request that its goods could reach is going short
 */
bool G_Automation_OutputStocked(uint32_t site, const char *rname, int limit);

/* How many requests of the faction's stores wait for a load, and how many carriers it has 
 */
void G_Automation_OpenRequests(int faction, int *out_open, int *out_carriers);

/*###########################################################################*/
/* GAME POSTS                                                                */
/*###########################################################################*/

/* What a workshop's posts are wanted for 
 */
enum post_demand{
    /* Nothing to make: its holders leave */
    POSTS_IDLE = 0,
    /* Made enough for now: its holders stay, but no more are sent */
    POSTS_KEEP,
    /* Work to do: its open posts are filled */
    POSTS_FILL
};

/* Gives a workshop posts for workers to fill, or takes them away with 0 
 */
bool     G_Posts_SetPosts(uint32_t uid, int nposts);
int      G_Posts_MaxPosts(void);
void     G_Posts_SetDemand(uint32_t uid, enum post_demand demand);

/* How many of the workshop's posts the player keeps empty 
 */
void     G_Posts_SetLocked(uint32_t uid, int locked);

/* The workshop's posts, those kept empty, its holders inside and those on their
 * way; false for a building with no posts 
 */
bool     G_Posts_Get(uint32_t uid, int *out_posts, int *out_locked, int *out_inside, int *out_coming);

/* How many of its holders are away at a meal, their post kept for them 
 */
int      G_Posts_Eating(uint32_t uid);

/* The workshop whose post the unit holds or is on its way to, or NULL_UID 
 */
uint32_t G_Posts_WorkshopOf(uint32_t unit);
size_t   G_Posts_GetAll(size_t maxout, uint32_t out[]);

/* Sends the unit to a post of the workshop as the player's order, opening one
 * kept empty if need be; one holding a post elsewhere leaves it 
 */
bool     G_Posts_Man(uint32_t workshop, uint32_t unit);

/* Lets one holder go, the post it leaves kept empty; returns it or NULL_UID 
 */
uint32_t G_Posts_Evict(uint32_t workshop);

/* Lets the unit go from its post, the post left open; false when it holds none 
 */
bool     G_Posts_Leave(uint32_t unit);

/*###########################################################################*/
/* GAME POPULATION                                                           */
/*###########################################################################*/

/* Per-entity limit amount setter/getter. The amount only contributes to the
 * faction-wide limit once the building has been completed (the activation is
 * tracked internally via EVENT_BUILDING_CONSTRUCTED). 
 */
void G_Population_SetEntityLimit(uint32_t uid, int amount);
int  G_Population_GetEntityLimit(uint32_t uid);

/* Faction-level queries. 
 */
int  G_Population_Get(int faction_id);
int  G_Population_GetLimit(int faction_id);
int  G_Population_GetAllied(int faction_id);
int  G_Population_GetEnemy(int faction_id);
int  G_Population_GetPlayer(void);
int  G_Population_GetPlayerLimit(void);

/*###########################################################################*/
/* SCRIPT VIEW                                                               */
/*###########################################################################*/

/* What the script thread reads while it runs alongside the main thread: a copy
 * of the world made once a frame, where the world is still. The script thread
 * pins the newest for a view slice; the main thread never fills a pinned one. */
struct script_view;

void        G_ScriptView_Publish(void);
/* In place of publishing, on a frame with nobody to read a view: the last one
 * is not read from here on
 */
void        G_ScriptView_Skip(void);
bool        G_ScriptView_Fresh(void);
/* Script code is about to run with the world: what it writes is not in the
 * published view, so no view slice reads it again until the next is published
 */
void        G_ScriptView_MarkStale(void);
/* Whether views are being published, the last one in this frame or the one
 * before: if not, as while a session loads, view tasks run with the world
 */
bool        G_ScriptView_Current(void);
void        G_ScriptView_Invalidate(void);
bool        G_ScriptView_Published(void);
void        G_ScriptView_Shutdown(void);
const struct script_view *G_ScriptView_Pin(void);
void        G_ScriptView_Unpin(void);
/* The simulation tick a view is a copy of the world at the end of; UINT64_MAX with none published */
uint64_t    G_ScriptView_Tick(const struct script_view *view);
uint64_t    G_ScriptView_PublishedTick(void);

uint32_t    G_ScriptView_Flags(const struct script_view *view, uint32_t uid);
int         G_ScriptView_FactionID(const struct script_view *view, uint32_t uid);
vec3_t      G_ScriptView_Pos(const struct script_view *view, uint32_t uid);
int         G_ScriptView_HomeDistrict(const struct script_view *view, uint32_t uid);
bool        G_ScriptView_AutomaticWork(const struct script_view *view, uint32_t uid);
bool        G_ScriptView_AutomaticTransport(const struct script_view *view, uint32_t uid);
bool        G_ScriptView_PlayerManaged(const struct script_view *view, uint32_t uid);
bool        G_ScriptView_Mobilized(const struct script_view *view, uint32_t uid);
const char *G_ScriptView_PinnedWork(const struct script_view *view, uint32_t uid);
uint32_t    G_ScriptView_PostWorkshop(const struct script_view *view, uint32_t uid);
bool        G_ScriptView_IsIngredient(const struct script_view *view, uint32_t uid);
bool        G_ScriptView_Completed(const struct script_view *view, uint32_t uid);
bool        G_ScriptView_Duty(const struct script_view *view, uint32_t uid, struct duty *out);
bool        G_ScriptView_Idle(const struct script_view *view, uint32_t uid);
const char *G_ScriptView_QueuedGather(const struct script_view *view, uint32_t uid);
bool        G_ScriptView_JobInfo(const struct script_view *view, uint32_t uid, uint32_t *out_src, 
                                 uint32_t *out_dest, const char **out_rname, int *out_state);
bool        G_ScriptView_BaseDamage(const struct script_view *view, uint32_t uid, int *out);
bool        G_ScriptView_AttackRange(const struct script_view *view, uint32_t uid, float *out);
bool        G_ScriptView_Posts(const struct script_view *view, uint32_t uid, int *out_posts, 
                               int *out_locked, int *out_inside, int *out_coming);
uint16_t    G_ScriptView_Factions(const struct script_view *view, 
                                  char out_names[][MAX_FAC_NAME_LEN], vec3_t *out_colors, bool *out_ctrl);
size_t      G_ScriptView_Clusters(const struct script_view *view, size_t maxout, int out[]);
const char *G_ScriptView_ClusterType(const struct script_view *view, int id);
int         G_ScriptView_ClusterFaction(const struct script_view *view, int id);
uint32_t    G_ScriptView_ClusterAnchor(const struct script_view *view, int id);
int         G_ScriptView_DistrictAt(const struct script_view *view, int faction, bool water,
                                    vec2_t pos, float *out_cost);

/*###########################################################################*/
/* WORLD SNAPSHOT                                                            */
/*###########################################################################*/

/* A read-only copy of the world's tables as of one moment of a tick, made of
 * sections that are shared between snapshots for as long as their source is
 * unchanged. It is refcounted and may be read and released on any thread.
 */
struct world_snapshot;

enum snapshot_section{
    SNAP_FLAGS = 0,
    SNAP_FACTION_IDS,
    SNAP_POSITIONS,
    SNAP_POS_GRID,
    SNAP_SEL_RADIUSES,
    SNAP_TRANSFORMS,
    /* The diplomacy table, the factions in play and the player's */
    SNAP_DIPLOMACY,
    SNAP_FOG,
    SNAP_BUILDINGS,
    SNAP_FOOTPRINTS,
    /* The units whose death animation is playing */
    SNAP_DYING,
    SNAP_NSECTIONS
};

#define SNAP_SECTION(_s) (1u << (_s))

/* The newest snapshot published, or NULL */
const struct world_snapshot *G_Snapshot_Acquire(void);
void        G_Snapshot_Release(const struct world_snapshot *snap);
/* How many snapshots have been published */
uint64_t    G_Snapshot_Generation(void);
bool        G_Snapshot_Has(const struct world_snapshot *snap, enum snapshot_section section);
/* Moves only when the section was copied anew: equal counters mean equal contents */
uint64_t    G_Snapshot_SectionGen(const struct world_snapshot *snap, enum snapshot_section section);

uint32_t    G_Snapshot_Flags(const struct world_snapshot *snap, uint32_t uid);
int         G_Snapshot_FactionID(const struct world_snapshot *snap, uint32_t uid);
bool        G_Snapshot_HasPos(const struct world_snapshot *snap, uint32_t uid);
vec3_t      G_Snapshot_Pos(const struct world_snapshot *snap, uint32_t uid);
vec2_t      G_Snapshot_PosXZ(const struct world_snapshot *snap, uint32_t uid);
float       G_Snapshot_SelectionRadius(const struct world_snapshot *snap, uint32_t uid);
quat_t      G_Snapshot_Rot(const struct world_snapshot *snap, uint32_t uid);
vec3_t      G_Snapshot_Scale(const struct world_snapshot *snap, uint32_t uid);
bool        G_Snapshot_Diplomacy(const struct world_snapshot *snap, int fac_a, int fac_b,
                                 enum diplomacy_state *out);
uint16_t    G_Snapshot_Factions(const struct world_snapshot *snap);
uint16_t    G_Snapshot_PlayerFactions(const struct world_snapshot *snap);
bool        G_Snapshot_FogEnabled(const struct world_snapshot *snap);

/*###########################################################################*/
/* DETERMINISM CHECKS                                                        */
/*###########################################################################*/

/* Hashes one part of the simulation state as a sum of per-entity hashes, so
 * that table order does not matter. With a non-NULL 'dump', it also prints a
 * line per entity led by 'dump'.
 */
typedef uint64_t (*det_module_t)(const char *dump);

/* 'name' is kept, not copied */
bool        G_Det_RegisterModule(const char *name, det_module_t hash);
/* Chains an event being dispatched into the order-sensitive hash of the event stream */
void        G_Det_NoteEvent(int type, uint32_t receiver);
/* Takes the checkpoint due at the end of the tick being run */
void        G_Det_TickEnd(void);
/* Whether pf.debug.det_hash is on */
bool        G_Det_On(void);
/* Whether the tick windows' slices are named: in pf.debug.det_dump's range, or
 * every tick with pf.debug.det_window_log
 */
bool        G_Det_LogWindows(void);
/* Whether the event is one of the simulation's, which come at the same ticks in every run */
bool        G_Det_EventChained(int type);
/* Given every checkpoint's module hashes and event chain, as a journal of the input notes them */
typedef void (*det_checkpoint_hook_t)(uint64_t tick, size_t nmodules, const char **names,
                                      const uint64_t *hashes, uint64_t event_chain);
void        G_Det_SetCheckpointHook(det_checkpoint_hook_t hook);

#endif

