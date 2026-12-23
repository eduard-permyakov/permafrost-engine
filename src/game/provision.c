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

#define MEM_FILE_SYS MEM_SYS_GAME
#define MEM_FILE_SUB MEM_SUB_GAME_PROVISION

#include "provision.h"
#include "duty.h"
#include "public/game.h"
#include "game_private.h"
#include "../move/public/movement.h"
#include "combat.h"
#include "position.h"
#include "storage_site.h"
#include "harvester.h"
#include "builder.h"
#include "../event/public/event.h"
#include "../entity.h"
#include "../sched/public/sched.h"
#include "../lib/public/khash.h"
#include "../lib/public/hash64.h"
#include "../lib/public/attr.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/string_intern.h"
#include "../map/public/map.h"

#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_GAME, MEM_SUB_GAME_PROVISION)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_GAME, MEM_SUB_GAME_PROVISION)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_GAME, MEM_SUB_GAME_PROVISION)

#define TICK_MS             (50)
/* Each unit is looked at once a second, a twentieth of them each tick */
#define BUCKETS             (20)
/* A unit visiting a store eats there once this share of its ration is left */
#define EAT_AHEAD_SHARE     (0.2f)
/* A worker with this share of its ration left eats before it takes on more work */
#define WORK_AHEAD_SHARE    (0.3f)
/* Fed ahead by one about to leave it for a while, a unit takes a meal with this share of its ration left */
#define EARLY_AHEAD_SHARE   (0.7f)
#define GOOD_LEN            (32)
#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define MAX(a, b)           ((a) > (b) ? (a) : (b))
/* The rations a store keeps back from being carried away as meals for later */
#define CARRY_AWAY_RESERVE  (30)
#define FETCH_RETRY_MS      (5 * 1000)
/* Standing still this long on the way to a store, or jostled in a crowd at it
 * for this long without getting any nearer, counts as having got there */
#define FETCH_STALL_MS      (10 * 1000)
#define FETCH_MIN_PROGRESS  (16.0f)
/* A unit kept off a crowded store by others takes what it came for this close */
#define STORE_REACH         (30.0f)
#define MAX_UPKEEP_GOODS    (4)
/* A unit on its way to food or shots checks this often that they are still there */
#define TRIP_CHECK_MS       (2 * 1000)
/* A unit going to a store with a reach makes for this far into it, just past its edge */
#define SERVE_INSIDE        (0.85f)
#define REACH_SLACK         (8.0f)
#define MAX_SPARE_DISTRICTS (64)
#define UNREACHED           (1e30f)

/* Where a unit goes for what it lives on or shoots: a store's door, the reach
 * of a store that hands it out, or the edge of a district that can spare it */
enum trip_kind{
    TRIP_STORE,
    TRIP_SERVER,
    TRIP_DISTRICT,
};

struct trip_target{
    int      kind;
    uint32_t site;
    int      district;
    vec2_t   pos;
};

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

/* What a unit lives on: the meals it has in it, how often it eats, and how
 * hungry it is when it has none */
struct provision{
    char     good[GOOD_LEN];
    int      meals;
    int      max_meals;
    uint32_t interval_ms;
    uint32_t starve_after_ms;
    uint32_t next_due_ms;
    int      tier;
    uint32_t tier_since_ms;
    /* Goes for food by itself as soon as it is hungry */
    bool     automatic;
    /* On its way to eat at this site, or in its reach, or in its district */
    uint32_t fetching;
    int      trip;
    vec2_t   trip_pos;
    uint32_t fetch_ms;
    uint32_t check_ms;
    /* How far from the store it was when the stall was last looked at */
    float    fetch_dist;
    /* Left where it was to eat, and not yet fed: the post is kept through
     * every turn the trip takes */
    bool     away;
    /* No store had food the last time it looked: look again then, and work meanwhile */
    uint32_t retry_ms;
    bool     no_food;
    /* A unit with no work to go back to returns here once it has eaten */
    bool     go_back;
    vec2_t   post;
    /* Got there this many times without reaching the store, each time from further out */
    int      tries;
    /* Within its realm's territory it is fed from its district's stores where
     * it stands, as a garrison is, rather than walk to one */
    bool     billet;
};

KHASH_MAP_INIT_INT(prov, struct provision)

/* What a ranged unit shoots: the good its shots come in, the shots in one of 
 * it, and how many it carries when full */
struct quiver{
    char     good[GOOD_LEN];
    int      shots_per_unit;
    int      max_units;
    /* Goes for more by itself when running low */
    bool     automatic;
    uint32_t fetching;
    int      trip;
    uint32_t fetch_ms;
    uint32_t check_ms;
    uint32_t retry_ms;
    /* Empty when last told, to tell again only on a change */
    bool     empty;
    /* Where it stood when it went for more, to go back to once it has some */
    vec2_t   post;
    bool     away;
    int      tries;
};

KHASH_MAP_INIT_INT(quiver, struct quiver)
/* The stores that hand out what they hold to units in their reach, and how far it is */
KHASH_MAP_INIT_INT(server, float)

static void on_20hz_tick(void *user, void *event);
static void on_arrive(void *user, void *event);
static void arrive(uint32_t uid);
static float dist_to(uint32_t uid, uint32_t site);
static void note_upkeep_good(const char *good);
static uint32_t first_meal_delay_ms(uint32_t uid, uint32_t interval_ms);
static float rations_per_minute(const struct provision *p);
static uint32_t ahead_ms(const struct provision *p, float share);
static bool carrying(uint32_t uid);
static bool at_store(uint32_t uid, uint32_t site, int tries);
static bool free_to_fetch(uint32_t uid);
static uint32_t nearest_food(uint32_t uid, const char *good);
static void on_arrive_quiver(void *user, void *event);
static void on_ordered_quiver(void *user, void *event);
static struct quiver *quiver_get(uint32_t uid);
static int quiver_max_shots(const struct quiver *q);
static int compare_uids(const void *a, const void *b);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static const struct map *s_map;
static khash_t(prov) *s_table;
static khash_t(quiver) *s_quivers;
static khash_t(server) *s_servers;
static uint32_t       s_now_ms;
static uint32_t       s_tick;
/* Every good some unit lives on */
static char           s_upkeep_goods[MAX_UPKEEP_GOODS][GOOD_LEN];
static int            s_num_upkeep_goods;
/* The units a tick updates */
static vec_entity_t   s_due;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static struct provision *prov_get(uint32_t uid)
{
    khiter_t k = kh_get(prov, s_table, uid);
    if(k == kh_end(s_table))
        return NULL;
    return &kh_value(s_table, k);
}

static struct provision *prov_add_empty(uint32_t uid)
{
    int status;
    khiter_t k = kh_put(prov, s_table, uid, &status);
    if(status == -1)
        return NULL;
    struct provision *p = &kh_value(s_table, k);
    *p = (struct provision){0};
    p->tier = PROVISION_FED;
    p->fetching = NULL_UID;
    return p;
}

/* Units made together do not all go hungry together */
static uint32_t first_meal_delay_ms(uint32_t uid, uint32_t interval_ms)
{
    uint32_t spread = interval_ms / 2;
    if(spread == 0)
        return interval_ms;
    return interval_ms - spread + (uint32_t)((uid * 2654435761u) % spread);
}

/* A ration is a meal and lasts an interval, whether eaten at the store or
 * carried away from it
 */
static float rations_per_minute(const struct provision *p)
{
    return 60000.0f / (float)p->interval_ms;
}

/* The given share of how long a ration lasts */
static uint32_t ahead_ms(const struct provision *p, float share)
{
    return (uint32_t)((float)p->interval_ms * share);
}

static void note_upkeep_good(const char *good)
{
    for(int i = 0; i < s_num_upkeep_goods; i++) {
        if(!strcmp(s_upkeep_goods[i], good))
            return;
    }
    if(s_num_upkeep_goods == MAX_UPKEEP_GOODS)
        return;
    pf_strlcpy(s_upkeep_goods[s_num_upkeep_goods++], good, GOOD_LEN);
}

static void set_tier(uint32_t uid, struct provision *p, int tier)
{
    if(p->tier == tier)
        return;
    p->tier = tier;
    p->tier_since_ms = s_now_ms;
    E_Global_Notify(EVENT_PROVISION_CHANGED, (void*)(uintptr_t)uid, ES_ENGINE);
}

static bool serving(uint32_t site)
{
    return kh_get(server, s_servers, site) != kh_end(s_servers);
}

/* What a store can give of a good: one that shoots it keeps two quivers' worth back for itself */
static int spare_of(uint32_t site, const char *good)
{
    int curr = G_StorageSite_GetCurr(site, good);
    struct quiver *q = quiver_get(site);
    if(q && q->shots_per_unit && !strcmp(q->good, good)) {
        curr -= 2 * q->max_units;
    }
    return curr;
}

static float dist_from(vec2_t pos, uint32_t site)
{
    vec2_t b = G_Pos_GetXZ(site);
    vec2_t delta;
    PFM_Vec2_Sub(&pos, &b, &delta);
    return PFM_Vec2_Len(&delta);
}

static void eat(uint32_t uid, struct provision *p, uint32_t site)
{
    int spare = spare_of(site, p->good);
    if(spare <= 0)
        return;
    /* The meal eaten there, and one for each it carries away out of what the store holds
     * over its reserve: a store running low feeds everyone a meal before anyone a second
     */
    int taken = 1 + MAX(0, MIN(p->max_meals, spare - 1 - CARRY_AWAY_RESERVE));
    G_StorageSite_SetCurr(site, p->good, G_StorageSite_GetCurr(site, p->good) - taken);
    G_StorageSite_RecordConsumed(G_GetFactionID(site), p->good, taken);
    p->meals = taken - 1;
    p->next_due_ms = s_now_ms + p->interval_ms;
    set_tier(uid, p, PROVISION_FED);
}

static void refill(uint32_t uid, struct quiver *q, uint32_t site, int avail)
{
    int shots = MAX(G_Combat_GetAmmo(uid), 0);
    int want = (quiver_max_shots(q) - shots + q->shots_per_unit - 1) / q->shots_per_unit;
    int take = MIN(want, avail);
    if(take <= 0)
        return;
    G_StorageSite_SetCurr(site, q->good, G_StorageSite_GetCurr(site, q->good) - take);
    G_StorageSite_RecordConsumed(G_GetFactionID(site), q->good, take);
    G_Combat_SetAmmo(uid, MIN(shots + take * q->shots_per_unit, quiver_max_shots(q)));
}

/* Whether the store hands out the good to units of the faction and group in
 * its reach: one in a group serves that group alone */
static bool serves(uint32_t site, int faction, int group, const char *good)
{
    if(!G_EntityExists(site) || G_EntityIsZombie(site))
        return false;
    if(!(G_FlagsGet(site) & ENTITY_FLAG_STORAGE_SITE) || G_GetFactionID(site) != faction)
        return false;
    if(spare_of(site, good) <= 0)
        return false;
    int site_group = G_Group_ForEnt(site);
    return site_group == 0 || site_group == group;
}

/* What a unit can walk to is told from the terrain at its narrowest: a wide
 * unit is not kept from ground it can only come close to */
static enum nav_layer walk_layer(uint32_t uid)
{
    enum nav_layer layer = Entity_NavLayer(uid);
    return (layer <= NAV_LAYER_GROUND_7X7) ? NAV_LAYER_GROUND_1X1 : layer;
}

/* Whether the unit can walk into the reach of the store */
static bool can_walk_into_reach(uint32_t uid, uint32_t site, float radius)
{
    enum nav_layer layer = walk_layer(uid);
    vec2_t pos = G_Pos_GetXZ(uid);
    vec2_t site_pos = G_Pos_GetXZ(site);
    return M_NavLocationsReachable(s_map, layer, pos, site_pos)
        || M_NavIsAdjacentToIsland(s_map, layer, site_pos, radius, pos);
}

static bool can_walk_to_store(uint32_t uid, uint32_t site)
{
    if(G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER)
        return G_Harvester_CanReachSite(uid, site);
    struct obb obb;
    Entity_CurrentOBB(site, &obb, false);
    return M_NavIsAdjacentToIslandOBB(s_map, walk_layer(uid), &obb, G_Pos_GetXZ(uid));
}

/* A worker does not go after a server on the move, as a wagon on the march: it would
 * follow it out of the town */
static bool leaves_behind(uint32_t uid, uint32_t site)
{
    return (G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER) && !Move_Still(site);
}

/* The nearest store with a reach that serves the unit the good, and how far
 * the unit stands outside that reach (0 inside it) */
static uint32_t nearest_server(uint32_t uid, const char *good, float *out_gap)
{
    int faction = G_GetFactionID(uid);
    int group = G_Group_ForEnt(uid);
    vec2_t pos = G_Pos_GetXZ(uid);
    uint32_t ret = NULL_UID;
    float best = UNREACHED;
    uint32_t site;
    float radius;
    kh_foreach(s_servers, site, radius, {
        if(!serves(site, faction, group, good))
            continue;
        /* One nudged just past the edge by those about it is in reach all the same.
         * Of those in reach, the one it stands deepest within is taken
         */
        float gap = dist_from(pos, site) - radius - REACH_SLACK;
        if(gap < best || (gap == best && site < ret)) {
            if(gap > 0.0f && (leaves_behind(uid, site) || !can_walk_into_reach(uid, site, radius)))
                continue;
            best = gap;
            ret = site;
        }
    });
    *out_gap = MAX(0.0f, best);
    return ret;
}

struct food_search{
    int         faction;
    const char *good;
    uint32_t    eater;
};

static bool has_food(uint32_t site, void *arg)
{
    struct food_search *fs = arg;
    if(!(G_FlagsGet(site) & ENTITY_FLAG_STORAGE_SITE))
        return false;
    if(G_EntityIsZombie(site) || G_GetFactionID(site) != fs->faction)
        return false;
    if(G_StorageSite_GetUseAlt(site))
        return false;
    /* A store with a reach is gone to only as far as its reach */
    if(serving(site))
        return false;
    if(spare_of(site, fs->good) <= 0)
        return false;
    return can_walk_to_store(fs->eater, site);
}

static uint32_t nearest_food(uint32_t uid, const char *good)
{
    struct food_search arg = (struct food_search){
        .faction = G_GetFactionID(uid),
        .good = good,
        .eater = uid
    };
    return G_StorageSite_NearestWithPred(G_Pos_GetXZ(uid), has_food, &arg, 0.0f);
}

struct billet_search{
    int         faction;
    const char *good;
    int         district;
};

static bool has_billet_food(uint32_t site, void *arg)
{
    struct billet_search *bs = arg;
    if(!(G_FlagsGet(site) & ENTITY_FLAG_STORAGE_SITE))
        return false;
    if(G_EntityIsZombie(site) || G_GetFactionID(site) != bs->faction)
        return false;
    if(G_StorageSite_GetUseAlt(site) || serving(site))
        return false;
    if(spare_of(site, bs->good) <= 0)
        return false;
    if(bs->district && G_District_Of(site) != bs->district)
        return false;
    return G_District_InTerritory(bs->faction, false, G_Pos_GetXZ(site));
}

static bool in_billet_land(int faction, vec2_t pos)
{
    return G_District_InTerritory(faction, false, pos);
}

/* The store a billeted unit standing in its realm's land takes the good from
 * without going there: the nearest of its district's, else of any district's */
static uint32_t billet_site(uint32_t uid, const char *good)
{
    if(G_FlagsGet(uid) & ENTITY_FLAG_WATER)
        return NULL_UID;
    int faction = G_GetFactionID(uid);
    vec2_t pos = G_Pos_GetXZ(uid);
    if(!in_billet_land(faction, pos))
        return NULL_UID;
    struct billet_search arg = (struct billet_search){
        .faction = faction,
        .good = good,
        .district = G_District_At(faction, false, pos, NULL)
    };
    uint32_t site = G_StorageSite_NearestWithPred(pos, has_billet_food, &arg, 0.0f);
    if(site == NULL_UID) {
        arg.district = 0;
        site = G_StorageSite_NearestWithPred(pos, has_billet_food, &arg, 0.0f);
    }
    return site;
}

static bool billeted(uint32_t uid)
{
    struct provision *p = prov_get(uid);
    return p && p->billet && p->automatic;
}

struct spare_search{
    int         faction;
    const char *good;
    /* Only districts holding more than their stores keep, or any with some */
    bool        over_keep;
    size_t      ndistricts;
    int         districts[MAX_SPARE_DISTRICTS];
    uint32_t    sites[MAX_SPARE_DISTRICTS];
};

static void note_spare(struct spare_search *ss, uint32_t site)
{
    if(!(G_FlagsGet(site) & ENTITY_FLAG_STORAGE_SITE) || G_EntityIsZombie(site))
        return;
    if(G_GetFactionID(site) != ss->faction || G_StorageSite_GetUseAlt(site) || serving(site))
        return;
    int floor = ss->over_keep ? G_StorageSite_GetKeep(site, ss->good) : 0;
    if(spare_of(site, ss->good) <= floor)
        return;
    vec2_t pos = G_Pos_GetXZ(site);
    if(!G_District_InTerritory(ss->faction, false, pos))
        return;
    int district = G_District_At(ss->faction, false, pos, NULL);
    for(size_t i = 0; i < ss->ndistricts; i++) {
        if(ss->districts[i] == district)
            return;
    }
    if(ss->ndistricts == MAX_SPARE_DISTRICTS)
        return;
    ss->districts[ss->ndistricts] = district;
    ss->sites[ss->ndistricts] = site;
    ss->ndistricts++;
}

static bool spare_district(int district, void *arg)
{
    const struct spare_search *ss = arg;
    for(size_t i = 0; i < ss->ndistricts; i++) {
        if(ss->districts[i] == district)
            return true;
    }
    return false;
}

static uint32_t spare_district_site(const struct spare_search *ss, int district)
{
    for(size_t i = 0; i < ss->ndistricts; i++) {
        if(ss->districts[i] == district)
            return ss->sites[i];
    }
    return NULL_UID;
}

/* The nearest point of a district whose stores can spare the good, to step
 * into: those holding more than they keep first, else any holding some */
static bool nearest_spare_district(uint32_t uid, const char *good, struct trip_target *out)
{
    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);

    struct spare_search ss = (struct spare_search){
        .faction = G_GetFactionID(uid),
        .good = good,
        .over_keep = true
    };
    for(int pass = 0; pass < 2 && ss.ndistricts == 0; pass++) {
        ss.over_keep = (pass == 0);
        for(int i = 0; i < vec_size(&sites); i++) {
            note_spare(&ss, vec_AT(&sites, i));
        }
    }
    vec_entity_destroy(&sites);
    if(ss.ndistricts == 0)
        return false;

    vec2_t cell;
    int district = G_District_NearestCell(ss.faction, G_Pos_GetXZ(uid), spare_district, &ss, &cell);
    if(!district)
        return false;
    *out = (struct trip_target){
        .kind = TRIP_DISTRICT,
        .site = spare_district_site(&ss, district),
        .district = district,
        .pos = cell
    };
    return true;
}

/* Where a unit goes for the good: the nearest of a store with a reach (as far
 * as its reach), for one billeted a district that can spare it (as far as its
 * edge), and a store (to its door) */
static bool find_trip(uint32_t uid, const char *good, struct trip_target *out)
{
    vec2_t pos = G_Pos_GetXZ(uid);
    float best = UNREACHED;

    float gap;
    uint32_t server = nearest_server(uid, good, &gap);
    if(server != NULL_UID) {
        best = gap;
        *out = (struct trip_target){TRIP_SERVER, server, 0, G_Pos_GetXZ(server)};
    }

    struct trip_target district;
    if(billeted(uid) && !(G_FlagsGet(uid) & ENTITY_FLAG_WATER)
    && nearest_spare_district(uid, good, &district)) {
        vec2_t delta;
        PFM_Vec2_Sub(&district.pos, &pos, &delta);
        float dist = PFM_Vec2_Len(&delta);
        if(dist < best) {
            best = dist;
            *out = district;
        }
    }

    uint32_t store = nearest_food(uid, good);
    if(store != NULL_UID && dist_from(pos, store) < best) {
        best = dist_from(pos, store);
        *out = (struct trip_target){TRIP_STORE, store, 0, G_Pos_GetXZ(store)};
    }
    return best < UNREACHED;
}

/* Whether what a unit is on its way to still has the good for it */
static bool trip_holds(uint32_t uid, int kind, uint32_t site, const char *good)
{
    if(!G_EntityExists(site) || G_EntityIsZombie(site))
        return false;
    switch(kind) {
    case TRIP_SERVER:
        if(dist_to(uid, site) > G_Provision_GetServeRadius(site) + REACH_SLACK && leaves_behind(uid, site))
            return false;
        return serves(site, G_GetFactionID(uid), G_Group_ForEnt(uid), good);
    default:
        return spare_of(site, good) > 0;
    }
}

/* How far a unit is from what it is on its way to: a district's edge it heads
 * for, or a store */
static float trip_dist(uint32_t uid, int kind, uint32_t site, vec2_t pos)
{
    if(kind != TRIP_DISTRICT)
        return dist_to(uid, site);
    vec2_t here = G_Pos_GetXZ(uid);
    vec2_t delta;
    PFM_Vec2_Sub(&pos, &here, &delta);
    return PFM_Vec2_Len(&delta);
}

static void head_for(uint32_t uid, const struct trip_target *t)
{
    switch(t->kind) {
    case TRIP_DISTRICT:
        Move_SetDest(uid, t->pos, false);
        break;
    case TRIP_SERVER:
        /* Each to the nearest point of the reach it can get to, not one spot all crowd to */
        Move_SetEnterRange(uid, t->site, G_Provision_GetServeRadius(t->site) * SERVE_INSIDE);
        break;
    default:
        Move_SetSurroundEntity(uid, t->site);
    }
}

/* A unit with no food anywhere waits where it is rather than walk on to food that is gone */
static void halt(uint32_t uid)
{
    if(!Move_Still(uid)) {
        Move_Stop(uid);
    }
}

/* Fed, a unit sent off to eat ends its trip and, with no duty to take it on,
 * goes back to where it was */
static void end_meal_trip(uint32_t uid, struct provision *p)
{
    p->no_food = false;
    if(p->fetching != NULL_UID) {
        E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive);
        p->fetching = NULL_UID;
    }
    p->tries = 0;
    if(!p->away)
        return;
    p->away = false;
    if(p->go_back && G_Duty_Kind(uid) == DUTY_NONE) {
        Move_SetDest(uid, p->post, true);
    }
}

/* A meal where the unit stands: billeted, from its district's stores, or from
 * a store whose reach it is in, whose load is for where there are no others;
 * whether it ate */
static bool meal_here(uint32_t uid, struct provision *p)
{
    uint32_t site = billeted(uid) ? billet_site(uid, p->good) : NULL_UID;
    if(site == NULL_UID) {
        float gap;
        site = nearest_server(uid, p->good, &gap);
        if(gap > 0.0f)
            return false;
    }
    if(site == NULL_UID)
        return false;
    eat(uid, p, site);
    end_meal_trip(uid, p);
    return true;
}

static bool fetch(uint32_t uid, struct provision *p)
{
    struct trip_target t;
    bool found = find_trip(uid, p->good, &t);
    p->no_food = !found;
    if(!found) {
        p->retry_ms = s_now_ms + FETCH_RETRY_MS;
        if(p->fetching != NULL_UID) {
            E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive);
            p->fetching = NULL_UID;
            halt(uid);
        }
        return false;
    }

    /* A load the store with food does not take goes to one that does first,
     * if that one is no farther than the food. One gathering by the player's
     * order eats as it drops the load off, and goes back to its gathering. A
     * load no store has room for stays in hand, and so does one whose store is
     * past the food: neither is a reason to go hungry beside a full larder.
     * One starving eats first whatever it holds, as nothing watches over a
     * drop-off that never ends.
     */
    if(t.kind == TRIP_STORE && carrying(uid) && p->tier != PROVISION_STARVING) {
        bool back = (G_Duty_Kind(uid) == DUTY_GATHER);
        if(G_Harvester_BringInLoad(uid, t.site, back) || G_Harvester_BringInLoad(uid, NULL_UID, back)) {
            uint32_t drop = G_Harvester_DropOffSite(uid);
            if(drop == NULL_UID || drop == t.site || dist_to(uid, drop) <= dist_to(uid, t.site)) {
                G_Automation_TraceFollowOn(uid, "meal", "due", NULL, t.site);
                return true;
            }
        }
    }

    if(!p->away) {
        G_Automation_TraceFollowOn(uid, "meal", "due", NULL, t.site);
        p->go_back = !(G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER);
        p->post = G_Pos_GetXZ(uid);
        p->tries = 0;
        p->away = true;
        /* A builder waiting at its site would not leave it for the meal; its duty brings it back */
        if((G_FlagsGet(uid) & ENTITY_FLAG_BUILDER) && G_Builder_WaitingSupply(uid)) {
            G_Builder_Stop(uid);
        }
    }
    p->fetching = t.site;
    p->trip = t.kind;
    p->fetch_ms = s_now_ms;
    p->check_ms = s_now_ms;
    p->trip_pos = t.pos;
    p->fetch_dist = trip_dist(uid, p->trip, t.site, t.pos);
    if(G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER) {
        G_Harvester_Stop(uid);
    }
    E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive);
    E_Entity_Register(EVENT_MOTION_END, uid, on_arrive, (void*)(uintptr_t)uid, G_RUNNING);
    head_for(uid, &t);
    return true;
}

static float dist_to(uint32_t uid, uint32_t site)
{
    return dist_from(G_Pos_GetXZ(uid), site);
}

static void on_arrive(void *user, void *event)
{
    uint32_t uid = (uintptr_t)user;
    if(!Move_Still(uid))
        return;
    arrive(uid);
}

static void arrive(uint32_t uid)
{
    E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive);

    struct provision *p = prov_get(uid);
    if(!p || p->fetching == NULL_UID)
        return;
    uint32_t site = p->fetching;
    /* Sent to build on the way, it eats once the building is done */
    if(!free_to_fetch(uid)) {
        p->fetching = NULL_UID;
        p->away = false;
        return;
    }
    if(meal_here(uid, p))
        return;
    if(p->trip == TRIP_STORE && trip_holds(uid, TRIP_STORE, site, p->good) && at_store(uid, site, p->tries)) {
        eat(uid, p, site);
        end_meal_trip(uid, p);
        return;
    }
    /* Kept off by a crowd, short of a reach that moved on, or come to food
     * that is gone: it looks again from where it stands */
    p->tries++;
    fetch(uid, p);
}

static bool at_store(uint32_t uid, uint32_t site, int tries)
{
    if(M_NavObjAdjacent(s_map, uid, site))
        return true;
    vec2_t a = G_Pos_GetXZ(uid), b = G_Pos_GetXZ(site);
    vec2_t delta;
    PFM_Vec2_Sub(&a, &b, &delta);
    float reach = G_GetSelectionRadius(uid) + G_GetSelectionRadius(site) + STORE_REACH * (1 + tries);
    return PFM_Vec2_Len(&delta) <= reach;
}

static bool carrying(uint32_t uid)
{
    return (G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER) && G_Harvester_GetCurrTotalCarry(uid) > 0;
}

/* Whether the unit can leave what it is doing to go and eat */
static bool free_to_fetch(uint32_t uid)
{
    uint32_t flags = G_FlagsGet(uid);
    if(flags & (ENTITY_FLAG_GARRISONED | ENTITY_FLAG_ZOMBIE))
        return false;
    if((flags & ENTITY_FLAG_COMBATABLE) && !G_Combat_Idle(uid))
        return false;
    /* The player's order comes first while it is under way: one walking where
     * it was sent eats once there, and one gathering by it at its drop-off */
    const struct provision *p = prov_get(uid);
    const struct quiver *q = quiver_get(uid);
    bool trip = (p && p->fetching != NULL_UID) || (q && q->fetching != NULL_UID);
    if(G_Automation_PlayerManaged(uid) && !Move_Still(uid) && !trip
    && !(G_Duty_Kind(uid) == DUTY_GATHER && G_Duty_ByPlayer(uid)))
        return false;
    /* A load on its way to the store that asked for it is delivered first */
    if((flags & ENTITY_FLAG_HARVESTER) && G_Harvester_GetCurrTotalCarry(uid)
    && G_Harvester_TransportTarget(uid) != NULL_UID && !(p && p->tier == PROVISION_STARVING))
        return false;
    /* On its way into a building, to be made into something else */
    if((flags & ENTITY_FLAG_GARRISON) && G_Garrison_IsIngredient(uid))
        return false;
    /* A site it was sent to found or build would be left as a ghost, but not
     * one it would starve at: the site is someone else's to take up */
    if((flags & ENTITY_FLAG_BUILDER) && !G_Builder_Idle(uid) && !G_Builder_WaitingSupply(uid))
        return p && p->tier == PROVISION_STARVING;
    return true;
}

static void update(uint32_t uid, struct provision *p)
{
    if(p->interval_ms == 0)
        return;
    /* Held in a building to be made into something else, it is kept there */
    uint32_t flags = G_FlagsGet(uid);
    if((flags & ENTITY_FLAG_GARRISONED) && (flags & ENTITY_FLAG_GARRISON) && G_Garrison_IsIngredient(uid)) {
        p->next_due_ms += TICK_MS * BUCKETS;
        p->tier_since_ms += TICK_MS * BUCKETS;
        return;
    }
    if(s_now_ms >= p->next_due_ms) {
        if(p->meals > 0) {
            p->meals--;
            p->next_due_ms = s_now_ms + p->interval_ms;
        }else if(p->tier == PROVISION_FED) {
            set_tier(uid, p, PROVISION_HUNGRY);
        }
    }
    if(p->tier == PROVISION_HUNGRY && s_now_ms - p->tier_since_ms >= p->starve_after_ms) {
        set_tier(uid, p, PROVISION_STARVING);
    }
    /* Fed where it stands ahead of going hungry, in a store's reach or billeted
     * in its realm's land, so that it never goes hungry beside food */
    bool due = (p->tier != PROVISION_FED || s_now_ms + ahead_ms(p, EAT_AHEAD_SHARE) >= p->next_due_ms);
    if(p->meals == 0 && due && (s_now_ms >= p->retry_ms || p->fetching != NULL_UID)) {
        if(meal_here(uid, p))
            return;

        /* A hungry one goes to eat as any other */
        if(p->tier == PROVISION_FED && p->fetching == NULL_UID)
            p->retry_ms = s_now_ms + FETCH_RETRY_MS;
    }
    if(p->fetching != NULL_UID && s_now_ms - p->check_ms >= TRIP_CHECK_MS) {
        p->check_ms = s_now_ms;
        /* The food it went for is gone: on to the next from where it stands. A
         * store with a reach it follows as it moves, so it is ordered there once */
        if(!trip_holds(uid, p->trip, p->fetching, p->good)) {
            fetch(uid, p);
            return;
        }
    }
    /* One jostled at the store gets no second arrival, and one kept moving in
     * the crowd about it none at all */
    if(p->fetching != NULL_UID && s_now_ms - p->fetch_ms >= FETCH_STALL_MS) {
        float dist = trip_dist(uid, p->trip, p->fetching, p->trip_pos);
        if(Move_Still(uid) || dist > p->fetch_dist - FETCH_MIN_PROGRESS) {
            arrive(uid);
        }else{
            p->fetch_ms = s_now_ms;
            p->fetch_dist = dist;
        }
    }
    if(p->tier != PROVISION_FED && p->automatic && p->fetching == NULL_UID && s_now_ms >= p->retry_ms) {
        if(free_to_fetch(uid)) {
            fetch(uid, p);
        }else if(p->no_food) {
            /* One kept where it is looks again all the same: whoever holds it
             * lets it go once there is food to go for
             */
            struct trip_target t;
            p->no_food = !find_trip(uid, p->good, &t);
            p->retry_ms = s_now_ms + FETCH_RETRY_MS;
        }
    }
}

static struct quiver *quiver_get(uint32_t uid)
{
    khiter_t k = kh_get(quiver, s_quivers, uid);
    if(k == kh_end(s_quivers))
        return NULL;
    return &kh_value(s_quivers, k);
}

static int quiver_max_shots(const struct quiver *q)
{
    return q->shots_per_unit * q->max_units;
}

static void end_arms_trip(uint32_t uid, struct quiver *q)
{
    if(q->fetching != NULL_UID) {
        E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive_quiver);
        E_Entity_Unregister(EVENT_ORDER_ISSUED, uid, on_ordered_quiver);
        q->fetching = NULL_UID;
    }
    q->tries = 0;
    if(!q->away)
        return;
    q->away = false;
    Move_SetDest(uid, q->post, true);
}

/* Shots where the unit stands: billeted, from its district's stores, or from a
 * store whose reach it is in; whether it got any */
static bool arms_here(uint32_t uid, struct quiver *q)
{
    uint32_t site = billeted(uid) ? billet_site(uid, q->good) : NULL_UID;
    if(site == NULL_UID) {
        float gap;
        site = nearest_server(uid, q->good, &gap);
        if(gap > 0.0f)
            return false;
    }
    if(site == NULL_UID)
        return false;
    refill(uid, q, site, spare_of(site, q->good));
    end_arms_trip(uid, q);
    return true;
}

static bool fetch_quiver(uint32_t uid, struct quiver *q)
{
    struct trip_target t;
    if(!find_trip(uid, q->good, &t)) {
        q->retry_ms = s_now_ms + FETCH_RETRY_MS;
        if(q->fetching != NULL_UID) {
            E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive_quiver);
            q->fetching = NULL_UID;
            halt(uid);
        }
        return false;
    }
    if(!q->away) {
        q->post = G_Pos_GetXZ(uid);
        q->tries = 0;
        q->away = true;
    }
    q->fetching = t.site;
    q->trip = t.kind;
    q->fetch_ms = s_now_ms;
    q->check_ms = s_now_ms;
    E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive_quiver);
    E_Entity_Unregister(EVENT_ORDER_ISSUED, uid, on_ordered_quiver);
    E_Entity_Register(EVENT_MOTION_END, uid, on_arrive_quiver, (void*)(uintptr_t)uid, G_RUNNING);
    E_Entity_Register(EVENT_ORDER_ISSUED, uid, on_ordered_quiver, (void*)(uintptr_t)uid, G_RUNNING);
    head_for(uid, &t);
    return true;
}

static void on_arrive_quiver(void *user, void *event)
{
    uint32_t uid = (uintptr_t)user;
    if(!Move_Still(uid))
        return;
    E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive_quiver);

    struct quiver *q = quiver_get(uid);
    if(!q || q->fetching == NULL_UID)
        return;
    uint32_t site = q->fetching;
    if(arms_here(uid, q))
        return;
    if(q->trip == TRIP_STORE && trip_holds(uid, TRIP_STORE, site, q->good) && at_store(uid, site, q->tries)) {
        refill(uid, q, site, spare_of(site, q->good));
        end_arms_trip(uid, q);
        return;
    }
    q->tries++;
    fetch_quiver(uid, q);
}

static void on_ordered_quiver(void *user, void *event)
{
    uint32_t uid = (uintptr_t)user;
    E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive_quiver);
    E_Entity_Unregister(EVENT_ORDER_ISSUED, uid, on_ordered_quiver);

    struct quiver *q = quiver_get(uid);
    if(q) {
        q->fetching = NULL_UID;
        q->away = false;
    }
}

static bool eating(uint32_t uid)
{
    struct provision *p = prov_get(uid);
    return p && p->fetching != NULL_UID;
}

static void update_quiver(uint32_t uid, struct quiver *q)
{
    if(q->shots_per_unit == 0)
        return;
    int shots = G_Combat_GetAmmo(uid);
    bool empty = (shots == 0);
    if(empty != q->empty) {
        q->empty = empty;
        E_Global_Notify(EVENT_PROVISION_CHANGED, (void*)(uintptr_t)uid, ES_ENGINE);
    }
    if(shots < 0)
        return;
    /* Short of at least one unit of its shots */
    bool short_one = (shots <= quiver_max_shots(q) - q->shots_per_unit);
    /* A store that shoots fills its quiver out of its own stock */
    if(G_FlagsGet(uid) & ENTITY_FLAG_STORAGE_SITE) {
        if(short_one) {
            refill(uid, q, uid, G_StorageSite_GetCurr(uid, q->good));
        }
        return;
    }
    if(short_one && arms_here(uid, q))
        return;
    if(q->fetching != NULL_UID && s_now_ms - q->check_ms >= TRIP_CHECK_MS) {
        q->check_ms = s_now_ms;
        if(!trip_holds(uid, q->trip, q->fetching, q->good)) {
            fetch_quiver(uid, q);
            return;
        }
    }
    if(q->fetching != NULL_UID && s_now_ms - q->fetch_ms >= FETCH_STALL_MS && Move_Still(uid)) {
        on_arrive_quiver((void*)(uintptr_t)uid, NULL);
    }
    bool low = (shots * 4 <= quiver_max_shots(q));
    if(low && q->automatic && q->fetching == NULL_UID && s_now_ms >= q->retry_ms
    && !eating(uid) && free_to_fetch(uid)) {
        fetch_quiver(uid, q);
    }
}

static int compare_uids(const void *a, const void *b)
{
    uint32_t ua = *(const uint32_t*)a, ub = *(const uint32_t*)b;
    return (ua > ub) - (ua < ub);
}

static void on_20hz_tick(void *user, void *event)
{
    s_tick++;
    s_now_ms += TICK_MS;
    int bucket = s_tick % BUCKETS;

    /* Updated in the order of the uids, not of the tables' slots, which a load lays out afresh */
    uint32_t uid;
    struct provision *p;
    vec_entity_reset(&s_due);
    kh_foreach_val_ptr(s_table, uid, p, {
        if(uid % BUCKETS == bucket) {
            vec_entity_push(&s_due, uid);
        }
    });
    if(vec_size(&s_due) > 1) {
        qsort(&vec_AT(&s_due, 0), vec_size(&s_due), sizeof(uint32_t), compare_uids);
    }
    for(int i = 0; i < vec_size(&s_due); i++) {
        uid = vec_AT(&s_due, i);
        if((p = prov_get(uid))) {
            update(uid, p);
        }
    }

    struct quiver *q;
    vec_entity_reset(&s_due);
    kh_foreach_val_ptr(s_quivers, uid, q, {
        if(uid % BUCKETS == bucket) {
            vec_entity_push(&s_due, uid);
        }
    });
    if(vec_size(&s_due) > 1) {
        qsort(&vec_AT(&s_due, 0), vec_size(&s_due), sizeof(uint32_t), compare_uids);
    }
    for(int i = 0; i < vec_size(&s_due); i++) {
        uid = vec_AT(&s_due, i);
        if((q = quiver_get(uid))) {
            update_quiver(uid, q);
        }
    }
}

/* Whether a unit is on its way to food or waits to look for it again, which a
 * save keeps: a time to look again that has passed is as good as none
 */
static bool meal_trip_kept(const struct provision *p)
{
    return p->fetching != NULL_UID || p->away || p->no_food || p->tries || p->retry_ms > s_now_ms;
}

static bool arms_trip_kept(const struct quiver *q)
{
    return q->fetching != NULL_UID || q->away || q->tries || q->retry_ms > s_now_ms;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool G_Provision_Init(const struct map *map)
{
    if(!(s_table = kh_init(prov)))
        return false;
    if(!(s_quivers = kh_init(quiver))) {
        kh_destroy(prov, s_table);
        return false;
    }
    if(!(s_servers = kh_init(server))) {
        kh_destroy(quiver, s_quivers);
        kh_destroy(prov, s_table);
        return false;
    }
    s_now_ms = 0;
    s_tick = 0;
    s_num_upkeep_goods = 0;
    s_map = map;
    vec_entity_init(&s_due);
    E_Global_Register(EVENT_20HZ_TICK, on_20hz_tick, NULL, G_RUNNING);
    return true;
}

void G_Provision_Shutdown(void)
{
    E_Global_Unregister(EVENT_20HZ_TICK, on_20hz_tick);
    kh_destroy(prov, s_table);
    kh_destroy(quiver, s_quivers);
    kh_destroy(server, s_servers);
    vec_entity_destroy(&s_due);
}

void G_Provision_RemoveEntity(uint32_t uid)
{
    khiter_t k = kh_get(prov, s_table, uid);
    if(k != kh_end(s_table)) {
        E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive);
            kh_del(prov, s_table, k);
    }
    k = kh_get(quiver, s_quivers, uid);
    if(k != kh_end(s_quivers)) {
        E_Entity_Unregister(EVENT_MOTION_END, uid, on_arrive_quiver);
        E_Entity_Unregister(EVENT_ORDER_ISSUED, uid, on_ordered_quiver);
        kh_del(quiver, s_quivers, k);
    }
    k = kh_get(server, s_servers, uid);
    if(k != kh_end(s_servers)) {
        kh_del(server, s_servers, k);
    }
}

bool G_Provision_SetQuiver(uint32_t uid, const char *good, int shots_per_unit, int max_units, 
                           bool automatic)
{
    if(shots_per_unit <= 0 || max_units <= 0)
        return false;
    int status;
    khiter_t k = kh_put(quiver, s_quivers, uid, &status);
    if(status == -1)
        return false;
    struct quiver *q = &kh_value(s_quivers, k);
    if(status != 0) {
        *q = (struct quiver){0};
        q->fetching = NULL_UID;
    }
    pf_strlcpy(q->good, good, sizeof(q->good));
    q->shots_per_unit = shots_per_unit;
    q->max_units = max_units;
    q->automatic = automatic;
    if(status != 0) {
        G_Combat_SetAmmo(uid, quiver_max_shots(q));
    }
    return true;
}

void G_Provision_SetAutoResupply(uint32_t uid, bool on)
{
    struct quiver *q = quiver_get(uid);
    /* A unit being loaded gets its flag before the rest of its quiver */
    if(!q && on) {
        int status;
        khiter_t k = kh_put(quiver, s_quivers, uid, &status);
        if(status == -1)
            return;
        q = &kh_value(s_quivers, k);
        *q = (struct quiver){0};
        q->fetching = NULL_UID;
    }
    if(q) {
        q->automatic = on;
    }
}

bool G_Provision_GetAutoResupply(uint32_t uid)
{
    struct quiver *q = quiver_get(uid);
    return q && q->automatic;
}

bool G_Provision_Resupply(uint32_t uid)
{
    struct quiver *q = quiver_get(uid);
    if(!q || q->shots_per_unit == 0)
        return false;
    return fetch_quiver(uid, q);
}

int G_Provision_QuiverCapacity(uint32_t uid)
{
    struct quiver *q = quiver_get(uid);
    return q ? quiver_max_shots(q) : 0;
}

void G_Provision_OnVisit(uint32_t uid, uint32_t site)
{
    struct provision *p = prov_get(uid);
    if(!p)
        return;
    if(p->tier == PROVISION_FED && p->meals > 0)
        return;
    if(p->tier == PROVISION_FED && p->next_due_ms > s_now_ms + ahead_ms(p, EAT_AHEAD_SHARE))
        return;
    eat(uid, p, site);
}

bool G_Provision_Set(uint32_t uid, const char *good, int max_meals, float interval_s, 
                     float starve_after_s, bool automatic)
{
    int status;
    khiter_t k = kh_put(prov, s_table, uid, &status);
    if(status == -1)
        return false;
    struct provision *p = &kh_value(s_table, k);
    if(status != 0) {
        *p = (struct provision){0};
        p->tier = PROVISION_FED;
        p->fetching = NULL_UID;
        p->meals = max_meals;
    }
    pf_strlcpy(p->good, good, sizeof(p->good));
    note_upkeep_good(good);
    p->max_meals = max_meals;
    p->meals = MIN(p->meals, max_meals);
    p->interval_ms = (uint32_t)(interval_s * 1000.0f);
    p->starve_after_ms = (uint32_t)(starve_after_s * 1000.0f);
    p->next_due_ms = s_now_ms + first_meal_delay_ms(uid, p->interval_ms);
    p->automatic = automatic;
    return true;
}

bool G_Provision_WantsFood(uint32_t uid)
{
    struct provision *p = prov_get(uid);
    return p && p->automatic && p->interval_ms && p->tier != PROVISION_FED && !p->no_food;
}

bool G_Provision_Fetching(uint32_t uid)
{
    return eating(uid);
}

bool G_Provision_DueSoon(uint32_t uid)
{
    struct provision *p = prov_get(uid);
    if(!p || !p->automatic || !p->interval_ms || p->no_food)
        return false;
    if(p->tier != PROVISION_FED)
        return true;
    return p->meals == 0 && p->next_due_ms <= s_now_ms + ahead_ms(p, WORK_AHEAD_SHARE);
}

bool G_Provision_IsUpkeepGood(const char *good)
{
    for(int i = 0; i < s_num_upkeep_goods; i++) {
        if(!strcmp(s_upkeep_goods[i], good))
            return true;
    }
    return false;
}

int G_Provision_Tier(uint32_t uid)
{
    struct provision *p = prov_get(uid);
    return p ? p->tier : PROVISION_FED;
}

uint32_t G_Provision_TimerMs(uint32_t uid)
{
    struct provision *p = prov_get(uid);
    if(!p)
        return 0;
    switch(p->tier) {
    case PROVISION_FED:
        return (p->next_due_ms > s_now_ms) ? p->next_due_ms - s_now_ms : 0;
    case PROVISION_HUNGRY: {
        uint32_t hungry_ms = s_now_ms - p->tier_since_ms;
        return (p->starve_after_ms > hungry_ms) ? p->starve_after_ms - hungry_ms : 0;
    }
    default:
        return s_now_ms - p->tier_since_ms;
    }
}

void G_Provision_SetAutomatic(uint32_t uid, bool on)
{
    struct provision *p = prov_get(uid);
    /* A unit being loaded gets its flag before the rest of its provision */
    if(!p && on) {
        p = prov_add_empty(uid);
    }
    if(p) {
        p->automatic = on;
    }
}

bool G_Provision_GetAutomatic(uint32_t uid)
{
    struct provision *p = prov_get(uid);
    return p && p->automatic;
}

bool G_Provision_Fetch(uint32_t uid)
{
    struct provision *p = prov_get(uid);
    if(!p)
        return false;
    return fetch(uid, p);
}

bool G_Provision_EatAt(uint32_t uid, uint32_t site)
{
    struct provision *p = prov_get(uid);
    if(!p || !p->interval_ms)
        return false;
    if(p->tier == PROVISION_FED && p->meals > 0)
        return false;
    if(p->tier == PROVISION_FED && p->next_due_ms > s_now_ms + ahead_ms(p, WORK_AHEAD_SHARE))
        return false;
    if(!(G_FlagsGet(site) & ENTITY_FLAG_STORAGE_SITE) || G_StorageSite_GetUseAlt(site))
        return false;
    if(G_StorageSite_GetCurr(site, p->good) <= 0)
        return false;
    eat(uid, p, site);
    return true;
}

void G_Provision_SetServeRadius(uint32_t site, float radius)
{
    khiter_t k = kh_get(server, s_servers, site);
    if(radius <= 0.0f) {
        if(k != kh_end(s_servers)) {
            kh_del(server, s_servers, k);
        }
        return;
    }
    int status;
    k = kh_put(server, s_servers, site, &status);
    if(status == -1)
        return;
    kh_value(s_servers, k) = radius;
}

float G_Provision_GetServeRadius(uint32_t site)
{
    khiter_t k = kh_get(server, s_servers, site);
    return (k == kh_end(s_servers)) ? 0.0f : kh_value(s_servers, k);
}

bool G_Provision_Uses(uint32_t uid, const char *good)
{
    struct provision *p = prov_get(uid);
    if(p && p->interval_ms && !strcmp(p->good, good))
        return true;
    struct quiver *q = quiver_get(uid);
    return q && q->shots_per_unit && !strcmp(q->good, good);
}

void G_Provision_SetBillet(uint32_t uid, bool on)
{
    struct provision *p = prov_get(uid);
    /* A unit being loaded gets its flag before the rest of its provision */
    if(!p && on) {
        p = prov_add_empty(uid);
    }
    if(p) {
        p->billet = on;
    }
}

bool G_Provision_GetBillet(uint32_t uid)
{
    struct provision *p = prov_get(uid);
    return p && p->billet;
}

bool G_Provision_EatFirst(uint32_t uid, uint32_t target)
{
    struct provision *p = prov_get(uid);
    if(!p || !p->automatic || !p->interval_ms || p->no_food || eating(uid))
        return false;
    if(p->tier == PROVISION_FED) {
        if(p->meals > 0)
            return false;
        float speed = 1.0f;
        Move_GetMaxSpeed(uid, &speed);
        uint32_t walk_ms = 0;
        if(G_EntityExists(target) && !G_EntityIsZombie(target)) {
            walk_ms = dist_to(uid, target) / MAX(speed, 1.0f) * 1000.0f;
        }
        if(p->next_due_ms > s_now_ms + walk_ms + ahead_ms(p, WORK_AHEAD_SHARE))
            return false;
    }
    if(G_FlagsGet(uid) & ENTITY_FLAG_BUILDER) {
        G_Builder_Stop(uid);
    }
    return fetch(uid, p);
}

void G_Provision_Counts(int faction, int out[PROVISION_NUM_TIERS])
{
    for(int i = 0; i < PROVISION_NUM_TIERS; i++) {
        out[i] = 0;
    }
    uint32_t uid;
    struct provision *p;
    kh_foreach_val_ptr(s_table, uid, p, {
        if(G_GetFactionID(uid) != faction || p->interval_ms == 0)
            continue;
        out[p->tier]++;
    });
}

size_t G_Provision_Demand(int faction, size_t maxout, int out_districts[], float out_rates[])
{
    size_t ret = 0;
    uint32_t uid;
    struct provision *p;
    kh_foreach_val_ptr(s_table, uid, p, {
        if(G_GetFactionID(uid) != faction || p->interval_ms == 0)
            continue;
        /* Those out of every district eat all the same, counted under none */
        int district = G_District_Of(uid);
        int i = 0;
        while(i < ret && out_districts[i] != district)
            i++;
        if(i == ret) {
            if(ret == maxout)
                continue;
            out_districts[ret] = district;
            out_rates[ret] = 0.0f;
            ret++;
        }
        out_rates[i] += rations_per_minute(p);
    });
    return ret;
}

bool G_Provision_SaveState(struct SDL_RWops *stream)
{
    struct attr now = (struct attr){
        .type = TYPE_INT,
        .val.as_int = s_now_ms
    };
    CHK_TRUE_RET(Attr_Write(stream, &now, "now_ms"));

    struct attr num = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_table)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num, "num_ents"));

    uint32_t uid;
    struct provision p;
    kh_foreach(s_table, uid, p, {

        struct attr attrs[] = {
            {.type = TYPE_INT,  .val.as_int = uid},
            {.type = TYPE_STRING},
            {.type = TYPE_INT,  .val.as_int = p.meals},
            {.type = TYPE_INT,  .val.as_int = p.max_meals},
            {.type = TYPE_INT,  .val.as_int = p.interval_ms},
            {.type = TYPE_INT,  .val.as_int = p.starve_after_ms},
            {.type = TYPE_INT,  .val.as_int = p.next_due_ms},
            {.type = TYPE_INT,  .val.as_int = p.tier},
            {.type = TYPE_INT,  .val.as_int = p.tier_since_ms},
            {.type = TYPE_BOOL, .val.as_bool = p.automatic},
        };
        pf_strlcpy(attrs[1].val.as_string, p.good, sizeof(attrs[1].val.as_string));
        for(int i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[i], "provision"));
        }
        Sched_TryYield();
    });

    struct attr num_quivers = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_quivers)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_quivers, "num_quivers"));

    struct quiver q;
    kh_foreach(s_quivers, uid, q, {

        struct attr attrs[] = {
            {.type = TYPE_INT,  .val.as_int = uid},
            {.type = TYPE_STRING},
            {.type = TYPE_INT,  .val.as_int = q.shots_per_unit},
            {.type = TYPE_INT,  .val.as_int = q.max_units},
            {.type = TYPE_BOOL, .val.as_bool = q.automatic},
        };
        pf_strlcpy(attrs[1].val.as_string, q.good, sizeof(attrs[1].val.as_string));
        for(int i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[i], "quiver"));
        }
        Sched_TryYield();
    });

    int nbillets = 0;
    kh_foreach(s_table, uid, p, {
        nbillets += p.billet;
    });
    struct attr num_billets = (struct attr){
        .type = TYPE_INT,
        .val.as_int = nbillets
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_billets, "num_billets"));

    kh_foreach(s_table, uid, p, {

        if(!p.billet)
            continue;
        struct attr billet = (struct attr){
            .type = TYPE_INT,
            .val.as_int = uid
        };
        CHK_TRUE_RET(Attr_Write(stream, &billet, "billet"));
    });

    struct attr num_servers = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_servers)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_servers, "num_servers"));

    float radius;
    kh_foreach(s_servers, uid, radius, {

        struct attr attrs[] = {
            {.type = TYPE_INT,   .val.as_int = uid},
            {.type = TYPE_FLOAT, .val.as_float = radius},
        };
        for(int i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[i], "server"));
        }
    });

    int ntrips = 0;
    kh_foreach(s_table, uid, p, {
        ntrips += meal_trip_kept(&p);
    });
    struct attr num_trips = (struct attr){
        .type = TYPE_INT,
        .val.as_int = ntrips
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_trips, "num_prov_trips"));

    kh_foreach(s_table, uid, p, {

        if(!meal_trip_kept(&p))
            continue;
        struct attr attrs[] = {
            {.type = TYPE_INT,   .val.as_int = uid},
            {.type = TYPE_INT,   .val.as_int = p.fetching},
            {.type = TYPE_INT,   .val.as_int = p.trip},
            {.type = TYPE_VEC2,  .val.as_vec2 = p.trip_pos},
            {.type = TYPE_INT,   .val.as_int = p.fetch_ms},
            {.type = TYPE_INT,   .val.as_int = p.check_ms},
            {.type = TYPE_FLOAT, .val.as_float = p.fetch_dist},
            {.type = TYPE_BOOL,  .val.as_bool = p.away},
            {.type = TYPE_BOOL,  .val.as_bool = p.go_back},
            {.type = TYPE_VEC2,  .val.as_vec2 = p.post},
            {.type = TYPE_INT,   .val.as_int = p.tries},
            {.type = TYPE_INT,   .val.as_int = p.retry_ms},
            {.type = TYPE_BOOL,  .val.as_bool = p.no_food},
        };
        for(int i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[i], "prov_trip"));
        }
        Sched_TryYield();
    });

    int nquiver_trips = 0;
    kh_foreach(s_quivers, uid, q, {
        nquiver_trips += arms_trip_kept(&q);
    });
    struct attr num_quiver_trips = (struct attr){
        .type = TYPE_INT,
        .val.as_int = nquiver_trips
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_quiver_trips, "num_quiver_trips"));

    kh_foreach(s_quivers, uid, q, {

        if(!arms_trip_kept(&q))
            continue;
        struct attr attrs[] = {
            {.type = TYPE_INT,   .val.as_int = uid},
            {.type = TYPE_INT,   .val.as_int = q.fetching},
            {.type = TYPE_INT,   .val.as_int = q.trip},
            {.type = TYPE_INT,   .val.as_int = q.fetch_ms},
            {.type = TYPE_INT,   .val.as_int = q.check_ms},
            {.type = TYPE_INT,   .val.as_int = q.retry_ms},
            {.type = TYPE_VEC2,  .val.as_vec2 = q.post},
            {.type = TYPE_BOOL,  .val.as_bool = q.away},
            {.type = TYPE_INT,   .val.as_int = q.tries},
        };
        for(int i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[i], "quiver_trip"));
        }
        Sched_TryYield();
    });
    return true;
}

bool G_Provision_LoadState(struct SDL_RWops *stream)
{
    struct attr attr;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    s_now_ms = attr.val.as_int;
    s_tick = s_now_ms / TICK_MS;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num = attr.val.as_int;

    for(int i = 0; i < num; i++) {

        struct attr a[10];
        static const int types[10] = {TYPE_INT, TYPE_STRING, TYPE_INT, TYPE_INT, TYPE_INT, 
                                      TYPE_INT, TYPE_INT, TYPE_INT, TYPE_INT, TYPE_BOOL};
        for(int j = 0; j < 10; j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &a[j], true));
            CHK_TRUE_RET(a[j].type == types[j]);
        }

        int status;
        khiter_t k = kh_put(prov, s_table, a[0].val.as_int, &status);
        CHK_TRUE_RET(status != -1);
        struct provision *p = &kh_value(s_table, k);
        *p = (struct provision){0};
        pf_strlcpy(p->good, a[1].val.as_string, sizeof(p->good));
        note_upkeep_good(p->good);
        p->meals = a[2].val.as_int;
        p->max_meals = a[3].val.as_int;
        p->interval_ms = a[4].val.as_int;
        p->starve_after_ms = a[5].val.as_int;
        p->next_due_ms = a[6].val.as_int;
        p->tier = a[7].val.as_int;
        p->tier_since_ms = a[8].val.as_int;
        p->automatic = a[9].val.as_bool;
        p->fetching = NULL_UID;
        p->away = false;
        p->retry_ms = 0;
        p->no_food = false;
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_quivers = attr.val.as_int;

    for(int i = 0; i < num_quivers; i++) {

        struct attr a[5];
        static const int types[5] = {TYPE_INT, TYPE_STRING, TYPE_INT, TYPE_INT, TYPE_BOOL};
        for(int j = 0; j < 5; j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &a[j], true));
            CHK_TRUE_RET(a[j].type == types[j]);
        }

        int status;
        khiter_t k = kh_put(quiver, s_quivers, a[0].val.as_int, &status);
        CHK_TRUE_RET(status != -1);
        struct quiver *q = &kh_value(s_quivers, k);
        *q = (struct quiver){0};
        pf_strlcpy(q->good, a[1].val.as_string, sizeof(q->good));
        q->shots_per_unit = a[2].val.as_int;
        q->max_units = a[3].val.as_int;
        q->automatic = a[4].val.as_bool;
        q->fetching = NULL_UID;
        q->empty = (G_Combat_GetAmmo(a[0].val.as_int) == 0);
        Sched_TryYield();
    }

    /* Saves from before units were billeted have none */
    if(!Attr_NextKeyIs(stream, "num_billets"))
        return true;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_billets = attr.val.as_int;

    for(int i = 0; i < num_billets; i++) {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        struct provision *p = prov_get(attr.val.as_int);
        if(p) {
            p->billet = true;
        }
    }

    /* Saves from before stores handed out what they hold have none */
    if(!Attr_NextKeyIs(stream, "num_servers"))
        return true;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_servers = attr.val.as_int;

    for(int i = 0; i < num_servers; i++) {

        struct attr a[2];
        CHK_TRUE_RET(Attr_Parse(stream, &a[0], true));
        CHK_TRUE_RET(a[0].type == TYPE_INT);
        CHK_TRUE_RET(Attr_Parse(stream, &a[1], true));
        CHK_TRUE_RET(a[1].type == TYPE_FLOAT);
        G_Provision_SetServeRadius(a[0].val.as_int, a[1].val.as_float);
    }

    /* Saves from before trips under way were kept have none: those units look again */
    if(!Attr_NextKeyIs(stream, "num_prov_trips"))
        return true;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_trips = attr.val.as_int;

    for(int i = 0; i < num_trips; i++) {

        struct attr a[13];
        static const int types[13] = {TYPE_INT, TYPE_INT, TYPE_INT, TYPE_VEC2, TYPE_INT, TYPE_INT, TYPE_FLOAT,
                                      TYPE_BOOL, TYPE_BOOL, TYPE_VEC2, TYPE_INT, TYPE_INT, TYPE_BOOL};
        for(int j = 0; j < 13; j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &a[j], true));
            CHK_TRUE_RET(a[j].type == types[j]);
        }

        uint32_t uid = a[0].val.as_int;
        struct provision *p = prov_get(uid);
        if(!p)
            continue;
        p->fetching = a[1].val.as_int;
        p->trip = a[2].val.as_int;
        p->trip_pos = a[3].val.as_vec2;
        p->fetch_ms = a[4].val.as_int;
        p->check_ms = a[5].val.as_int;
        p->fetch_dist = a[6].val.as_float;
        p->away = a[7].val.as_bool;
        p->go_back = a[8].val.as_bool;
        p->post = a[9].val.as_vec2;
        p->tries = a[10].val.as_int;
        p->retry_ms = a[11].val.as_int;
        p->no_food = a[12].val.as_bool;
        if(p->fetching != NULL_UID) {
            E_Entity_Register(EVENT_MOTION_END, uid, on_arrive, (void*)(uintptr_t)uid, G_RUNNING);
        }
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_quiver_trips = attr.val.as_int;

    for(int i = 0; i < num_quiver_trips; i++) {

        struct attr a[9];
        static const int types[9] = {TYPE_INT, TYPE_INT, TYPE_INT, TYPE_INT, TYPE_INT, TYPE_INT,
                                     TYPE_VEC2, TYPE_BOOL, TYPE_INT};
        for(int j = 0; j < 9; j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &a[j], true));
            CHK_TRUE_RET(a[j].type == types[j]);
        }

        uint32_t uid = a[0].val.as_int;
        struct quiver *q = quiver_get(uid);
        if(!q)
            continue;
        q->fetching = a[1].val.as_int;
        q->trip = a[2].val.as_int;
        q->fetch_ms = a[3].val.as_int;
        q->check_ms = a[4].val.as_int;
        q->retry_ms = a[5].val.as_int;
        q->post = a[6].val.as_vec2;
        q->away = a[7].val.as_bool;
        q->tries = a[8].val.as_int;
        if(q->fetching != NULL_UID) {
            E_Entity_Register(EVENT_MOTION_END, uid, on_arrive_quiver, (void*)(uintptr_t)uid, G_RUNNING);
            E_Entity_Register(EVENT_ORDER_ISSUED, uid, on_ordered_quiver, (void*)(uintptr_t)uid, G_RUNNING);
        }
        Sched_TryYield();
    }
    return true;
}

uint64_t G_Provision_DetHash(const char *dump)
{
    uint64_t sum = 0;
    uint32_t uid;
    struct provision p;
    kh_foreach(s_table, uid, p, {
        uint64_t h = h64_mix(h64_mix(H64_SEED, uid), (uint32_t)p.meals);
        h = h64_mix(h64_mix(h, p.next_due_ms), (uint32_t)p.tier);
        h = h64_mix(h64_mix(h, p.tier_since_ms), p.fetching);
        h = h64_mix(h64_mix(h, (uint32_t)p.trip), p.retry_ms);
        h = h64_mix(h64_mix(h, (uint32_t)p.tries), (uint32_t)p.away | ((uint32_t)p.no_food << 1)
            | ((uint32_t)p.go_back << 2) | ((uint32_t)p.billet << 3));
        sum += h64_final(h);
        if(dump) {
            printf("%s prov %u meals %d due %u tier %d fetching %u trip %d\n", dump, uid, p.meals,
                p.next_due_ms, p.tier, p.fetching, p.trip);
        }
    });
    struct quiver *q;
    kh_foreach_val_ptr(s_quivers, uid, q, {
        uint64_t h = h64_mix(h64_mix(H64_SEED + 1, uid), q->fetching);
        h = h64_mix(h64_mix(h, (uint32_t)q->trip), q->retry_ms);
        h = h64_mix(h, (uint32_t)q->away | ((uint32_t)q->empty << 1));
        sum += h64_final(h64_mix(h, (uint32_t)q->tries));
    });
    return h64_final(h64_mix(h64_mix(sum, s_tick), s_now_ms));
}
