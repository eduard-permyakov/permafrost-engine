/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2024-2026 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_GAME_AUTOMATION

#include "automation.h"
#include "duty.h"
#include "../move/public/movement.h"
#include "harvester.h"
#include "builder.h"
#include "combat.h"
#include "position.h"
#include "storage_site.h"
#include "provision.h"
#include "posts.h"
#include "harvester.h"
#include "resource.h"
#include "command.h"
#include "../event/public/event.h"
#include "../entity.h"
#include "../settings.h"
#include "../camera/public/camera.h"
#include "../sched/public/sched.h"
#include "../perf/public/perf.h"
#include "../lib/public/khash.h"
#include "../lib/public/stalloc.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/attr.h"
#include "../lib/public/hash64.h"

#include <assert.h>
#include <stdlib.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_GAME, MEM_SUB_GAME_AUTOMATION)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_GAME, MEM_SUB_GAME_AUTOMATION)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_GAME, MEM_SUB_GAME_AUTOMATION)

#define TRANSIENT_STATE_TICKS        (2) 
#define ARR_SIZE(a)                  (sizeof(a)/sizeof((a)[0]))
#define MIN(a, b)                    ((a) < (b) ? (a) : (b))
#define MAX(a, b)                    ((a) > (b) ? (a) : (b))

#define TICK_MS                      (50)
/* How often the waiting carriers are matched to the requests */
#define JOB_PASS_TICKS               (10)
#define MAX_JOBS_PER_PASS            (32)
/* Past this many waiting carriers, a request weighs only those about its
 * sources: the nearest first, in the cells of a grid, and at most so many of
 * each faction and district about each source */
#define CARRIERS_WEIGHED_ALL         (64)
#define CARRIER_CELL                 (64.0f)
#define CARRIERS_NEAR_SOURCE         (32)
#define MAX_CARRIER_GROUPS           (64)
#define MAX_GRID_GOODS               (32)
/* The most units at the end of their work looked for a job for in one tick,
 * and the ticks within which a crowd of them waiting is worked off
 */
#define MAX_SEARCHES_PER_TICK        (2)
#define STOPPING_CLEAR_TICKS         (8)
/* A request goes unserved this long before it says why */
#define BLOCKED_AFTER_MS             (20000)
/* A Low request waits behind the others at most this long */
#define URGENT_WEIGHT                (3.0f)
#define LOW_PATIENCE_S               (60.0f)
/* Each this long without a load, a request ranks a tier higher, short of the upkeep's */
#define REQUEST_PATIENCE_S           (120.0f)
/* A carrier is not sent for less than this while more could be had, until
 * the request has waited MIN_LOAD_WAIT_S */
#define MIN_LOAD                     (5)
/* A top-up's walk, for a carrier of the least load; a bigger one walks as much farther */
#define TOP_UP_WALK                  (300.0f)
/* The minutes a request ranks behind for each minute the nearest carrier is from it */
#define NEAR_REQUEST_WEIGHT          (3.0f)
/* What a keep stands for, in minutes, against the drawers' minutes of stock */
#define KEEP_MINUTES                 (5.0f)
#define MIN_LOAD_WAIT_S              (30.0f)
/* The most carts one faction's carrying between districts is planned over,
 * the loads of one request and the lanes kept for the scripts to read */
#define MAX_FLEET_CARTS              (256)
#define MAX_PLAN_LOADS               (32)
#define MAX_PLAN_SOURCES             (32)
#define MAX_FEEDER_MISSES            (32)
#define MAX_SHARED_SOURCES           (32)
/* The stores a good may be fetched from that are looked over for one near a waiting carrier */
#define MAX_PICKUPS                  (128)
/* Districts whose larders are told apart, and the goods they are read of at once */
#define MAX_LARDERS                  (256)
#define MAX_UPKEEP_LARDERS           (8)
/* Under this share of what a larder is to hold, its people's meals come before
 * all else, and other districts' hubs give of what they keep */
#define LARDER_LOW                   (0.5f)
/* A haul this long waits for a full load */
#define FULL_LOAD_TRAVEL             (400.0f)
/* How long after its carts were last wanted between districts a faction's
 * hauls within one are still weighed against them, and how long a cart so
 * wanted is kept from a haul within a district */
/* A worker's hand load stands in for a cart's late one only when it comes this many times sooner */
#define WORKER_LEAD                  (1.5f)
#define MAX_SITE_WAITS               (64)
/* A request met and asked again within this long has been asked all along: 60 s */
#define POSTED_LINGER_TICKS          (1200)
#define FAR_WORK_TICKS               (1200)
#define FAR_HOLD_TICKS               (20)
#define MAX_RESOURCES                (64)
#define MAX_DEMANDS                  (256)
#define MAX_WORK_SITES               (512)
#define MAX_BUILDERS_COUNTED         (8192)
/* How far a worker will go for work it finds by itself */
#define WORK_RADIUS                  (600.0f)
/* Each gatherer already bound for a node makes it read this many world
 * units further from the hub, so that the workers fill the nodes nearest
 * the hub before any goes further afield, without all crowding the nearest
 * one, and a node takes no more than fit about its rim */
#define CROWD_SLACK                  (40.0f)
/* The first ring a gathering node is looked for in, doubled until the reach */
#define NODE_RING_FIRST              (160.0f)
/* Searches for a good's nodes about a point remembered, and the ticks one
 * that found none is held to: nodes of a good there was none of come back
 * by the season, not by the tick. One that found some holds while no node
 * of the good comes to be gathered from, those gone since passed over, for
 * at most a second, as a hunted beast walks */
#define NODE_MEMO_SLOTS              (512)
#define NODE_MEMO_WAYS               (4)
#define NODE_MEMO_NODES              (512)
#define NODE_NONE_TICKS              (40)
#define NODE_HOLD_TICKS              (20)
#define MAX_LISTINGS                 (32)
#define DRAW_MEMO_SLOTS              (128)
#define NEAR_MEMO_SLOTS              (1024)
#define NEAR_MEMO_TICKS              (40)
/* How much further a worker goes for a food the less of it is in store, and how
 * much behind another his own must be for him to leave it */
#define STOCK_MINUTE_SLACK           (60.0f)
#define MEMBER_BAND                  (120.0f)
#define NO_DRAW_MINUTES              (30.0f)
#define NODE_GAP                     (1.0f)
#define PINNED_LEN                   (32)
/* What every good counts for before anything asks for it, so that idle
 * workers still gather into stock */
#define BASE_NEED                    (10)
/* How long a good stays above its target before its gatherers are let go */
#define STOCKED_HOLD_TICKS           (600)
/* Nodes this close together fill up as one patch */
#define PATCH_RADIUS                 (60.0f)
/* Twice the patch, so that no node in a cell beyond the next is within a patch of a point */
#define PATCH_CELL                   (2.0f * PATCH_RADIUS)
#define MAX_CLASSES                  (4)
#define MAX_CLASS_MEMBERS            (8)
/* Stock of a good beyond what is asked for, past which gathering more of it waits */
#define STOCK_TARGET                 (150)
/* A good short by this much more takes one more gatherer */
#define GOOD_PER_GATHERER            (15)
/* A gatherer's output is measured over about this long */
#define RATE_WINDOW_S                (120.0f)
/* What one gatherer is taken to bring in a minute until enough is measured */
#define GATHERER_RATE                (8.0f)
/* A worker's load, pace and swings per unit, for what a node yields a minute */
#define GATHER_LOAD                  (5)
#define WORKER_SPEED                 (20.0f)
#define GATHER_S_PER_UNIT            (4.0f)
/* How far a load of a good the realm has enough of is carried from its node
 * to a store, the way round what stands between included */
#define HAUL_MAX                     (720.0f)
#define WORKER_RADIUS                (3.0f)
/* How far the measured pace may bend the reckoned one */
#define RATE_FIX_MIN                 (0.5f)
#define RATE_FIX_MAX                 (2.0f)
#define MIN_RATE_SAMPLE_S            (30.0f)
/* How far the movement may move an idle walk's destination to where it can be reached */
#define IDLE_DEST_SLACK              (16.0f)
/* Once a second */
#define RATE_SAMPLE_TICKS            (20)
/* Stock past the spare target by at least this much takes no gatherers for
 * a rate either, so that a good used slower than asked for does not pile up */
#define RATE_STOCK_MARGIN            (50)
/* A good's gatherer count follows what it wants a step at a time, so that a
 * shortfall does not draw a crowd that is let go all at once when it is met */
#define ALLOWED_STEP_TICKS           (400)
#define ALLOWED_STEP_UP              (2)
/* The idle workers are looked over a tenth at a tick, each once a pass. A
 * search that found nothing for a worker of one kind in one place stands for
 * every worker of the kind about it for the rest of the pass, and a tick
 * makes so many searches at most, those past it looking first the next time */
#define WORK_AREA                    (64.0f)
#define MAX_WORK_SEARCHES            (64)
/* Gatherers leave off to build a site that has fewer builders than this */
#define SITE_BUILDERS                (3)
/* A road tile takes one builder beyond its founder */
#define ROAD_SITE_BUILDERS           (2)
/* How many workers of no district build at once, unless the realm sets it */
#define CREW_SIZE                    (4)
/* A crew size that follows the sites, and the builders it allows each site that can be worked on */
#define CREW_AUTO                    (-1)
#define CREW_PER_SITE                (2)
/* How far off a node lies, in these units, that halves a good's draw */
#define BREADTH_SCALE                (100.0f)
#define MAX_TRACE_STEPS              (24)
#define MAX_WORK_EVENTS              (6)
/* How soon a work event told again is taken as the same one, 10 s */
#define EVENT_REPEAT_TICKS           (200)
#define MAX_VACANCIES                (256)
/* The goods on their way to a store a pass over the requests notes at once */
#define EN_ROUTE_GOODS               (16)
/* How long a workshop's own district has to fill its posts before a worker of
 * no district at the end of its work takes one */
#define HOMED_FIRST_TICKS            (100)
/* The table slots one worker thread looks the workers over at a time */
#define IDLE_LOOK_CHUNK              (256)
/* The sites one worker thread rules goods out for at a time */
#define ASKS_CHUNK                   (8)

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

/* 'IDLE' and 'ACTIVE' are the two core states. 'WAKING' and 
 * 'STOPPING' are transient states used to ensure that there is
 * no spurrious toggles between ACTIVE and IDLE states.
 */
enum worker_state{
    STATE_IDLE,
    STATE_WAKING,
    STATE_ACTIVE,
    STATE_STOPPING
};

struct automation_state{
    enum worker_state state;
    int               transient_ticks;
    bool              automatic_transport;
    uint32_t          transport_target;
    /* A worker left to itself finds its own work: building, then gathering 
     * what the realm is shortest of, or only the good it is pinned to */
    bool              automatic_work;
    char              pinned[PINNED_LEN];
    /* A carrier on District duty serves only the requests of its hub's 
     * district, from sources in it; 0 is Free duty */
    int               home_district;
    /* The good its own search last set it gathering; an order makes it something else */
    char              working[PINNED_LEN];
    /* An idle worker sent to wait somewhere stays idle on the way; not saved, as one
     * loaded walking only shows as busy until it gets there */
    bool              idle_walk;
    vec2_t            idle_dest;
    /* Finding its own work, it takes posts in workshops */
    bool              automatic_posts;
    /* Called up, it takes no work of its own finding and waits to be made
     * into another unit */
    bool              mobilized;
    /* When a cart was last wanted for a haul between districts; not saved */
    uint32_t          far_tick;
    /* The pool it is counted in and as what, while it is counted in one; not
     * saved, the census is counted afresh on load */
    bool              pooled;
    uint32_t          pool;
    enum duty_kind    pool_duty;
    /* Whether a change to it waits to be counted, and whether it is listed among
     * those that may be building or bound for a site, or among the carts; not saved */
    bool              changed;
    bool              crew_listed;
    bool              cart_listed;
    /* At work it cannot go idle from without the automation hearing of it, so
     * that it is not looked at until then; not saved */
    bool              held;
};

/* A site's want of one resource */
struct job_request{
    uint32_t    site;
    const char *rname;
    int         shortfall;
    int         tier;
    /* Minutes of stock left, less the wait: the least first within a tier */
    float       key;
    /* What the site has to work from, with what is on its way */
    int         held;
    /* What gathering is to make good: goods eaten in one another's stead are
     * each asked for, but want gatherers as one */
    int         gather;
    /* Asked for beside enough of the goods eaten in its stead */
    bool        fed;
};

/* Where a request stands on the carriers' ladder: a store set to Upkeep short
 * of what keeps people alive, a drawer about to stop or a site with a builder
 * waiting, a drawer or keep under what it works from, a drawer being topped
 * up toward its capacity
 */
enum request_tier{
    TIER_UPKEEP = 0,
    TIER_STARVING,
    TIER_BUFFERING,
    TIER_TOPPING,
};

/* A site that can give some of a resource away */
struct job_source{
    uint32_t site;
    int      surplus;
};

/* How long a request has been waiting, and why, if it has waited too long */
struct pending{
    uint32_t            since_tick;
    /* When it was first asked, which a load on its way does not move on */
    uint32_t            posted_tick;
    /* When it was last met, or 0 while it waits: asked again soon after, it is the same request still */
    uint32_t            met_tick;
    enum request_status reason;
    bool                touched;
    int                 tier;
    /* What it is keyed by, as the key holds the name's address */
    uint32_t            site;
    const char         *rname;
};

VEC_TYPE(request, struct job_request)
VEC_IMPL(static inline, request, struct job_request)

/* How short a faction is of a good, how many gather it and how many it wants */
struct good_demand{
    int         faction;
    char        rname[PINNED_LEN];
    /* The spare stock it keeps up beyond what is asked for */
    int         target;
    int         need;
    int         workers;
    int         wanted;
    int         surplus;
    int         shortfall;
    bool        stocked;
    /* How long its stock lasts the realm's draw of it */
    float       stock_minutes;
};

/* A site to be built, and how many builders are on it or on their way */
struct work_site{
    uint32_t uid;
    int      faction;
    int      builders;
    /* Waiting on materials that nothing can bring it now */
    bool     starved;
    /* Road work, staffed only once no building in reach wants builders */
    bool     road;
};

/* The realm's say over how its automation goes about the work */
enum sched_option{
    /* The most of a district's own workers, or of a faction's workers of no
     * district, set to carrying, and to building, while there is other work */
    OPT_CARRY_SHARE,
    OPT_BUILD_SHARE,
    /* How far from its hub a worker goes to gather */
    OPT_REACH,
    /* How strongly a nearer node draws a worker over a more wanted good */
    OPT_BREADTH,
    /* Whether workers left to themselves take posts in workshops */
    OPT_MAN_WORKSHOPS,
    /* Whether gatherers leave off at a drop-off to build */
    OPT_PULL_TO_BUILD,
    /* Whether a worker with nothing nearer goes to the nearest node however far */
    OPT_ROAM_FAR,
    /* The least seconds between two workers of a pool taken off their work for
     * something more urgent, and the least a worker keeps at a task before it is */
    OPT_REBALANCE_S,
    OPT_TENURE_S,
    /* The share of a good's target its stock must stand above to count as stocked */
    OPT_STOCK_BAND,
    /* How long a load from another district is left to the carts before a
     * worker may take it, half as long for a store running dry */
    OPT_CART_GRACE_S,
    /* How far a cart of no district goes for a haul within one while there
     * are hauls between districts */
    OPT_CART_LOCAL_LEASH,
    /* How long a building site whose district lays up its goods waits on
     * its own district before it draws on the others */
    OPT_SITE_FAR_AFTER_S,
    /* How many times a good's kept stock the realm lays up at most by the
     * work of those with nothing else to do; without end when 0 */
    OPT_SPARE_STOCK,
    /* Whether the scripts are offered the faction's workers about to go idle
     * (EVENT_UNIT_IDLE_PENDING) before they are let go idle */
    OPT_IDLE_PENDING,
    NUM_SCHED_OPTIONS
};

/* Goods the scheduler treats as one, such as every food: a class is scored
 * once and its gatherers go to the nearest node of any of its members */
struct good_class{
    char name[PINNED_LEN];
    int  n;
    char members[MAX_CLASS_MEMBERS][PINNED_LEN];
};

struct sched_option_desc{
    const char *name;
    float       def;
    float       min;
    float       max;
};

/* One pool of workers: a district's own, or a faction's of no district */
struct pool_census{
    int workers;
    int carriers;
    int builders;
};

enum work_share{
    SHARE_CARRY,
    SHARE_BUILD
};

KHASH_MAP_INIT_INT(pool, struct pool_census)

/* A node gatherers are bound for, and where it stands, by its cell of the patch grid */
struct aimed_node{
    int      cx, cz;
    vec2_t   pos;
    uint32_t node;
    int      count;
};

VEC_TYPE(aimed, struct aimed_node)
VEC_IMPL(static inline, aimed, struct aimed_node)

/* What every worker looking for a job this tick weighs, gathered once for all of
 * them: its sites and its requests the first time each is asked for
 */
struct work_snapshot{
    bool               valid;
    uint32_t           tick;
    bool               sites_valid;
    bool               requests_valid;
    /* Gatherers bound for each node, counting those handed one this pass */
    struct kh_count_s *aimed;
    /* The same by cell, those of the snapshot sorted and those handed one since after them */
    vec_aimed_t        aimed_cells;
    size_t             naimed_sorted;
    /* Builders at work on each building */
    struct kh_count_s *builders;
    vec_request_t      requests;
    size_t             ndemands;
    struct good_demand demands[MAX_DEMANDS];
    size_t             nsites;
    struct work_site   sites[MAX_WORK_SITES];
    /* Each faction's workers of no district building or bound for a site */
    int                crew[MAX_FACTIONS];
    /* The most of them that may, which follows the sites where the faction leaves it to the automation */
    int                crew_size[MAX_FACTIONS];
    struct kh_pool_s  *pools;
};
VEC_TYPE(source, struct job_source)
VEC_IMPL(static inline, source, struct job_source)

/* A worker's last decision about its work */
struct work_trace{
    uint32_t         tick;
    size_t           nsteps;
    struct work_step steps[MAX_TRACE_STEPS];
};

/* What befell a worker at its work since: a meal, a hold-up, a post left;
 * kept apart from the decision, which they do not change */
struct work_events{
    size_t           head;
    size_t           count;
    uint32_t         ticks[MAX_WORK_EVENTS];
    struct work_step steps[MAX_WORK_EVENTS];
};

/* A faction's cart as the plan sees it: when it is next free, and where */
struct fleet_cart{
    uint32_t uid;
    float    speed;
    float    free_s;
    vec2_t   pos;
    bool     waiting;
};

enum site_wait{
    SITE_WAIT_NONE,
    SITE_WAIT_GOODS,
    SITE_WAIT_BUILDERS,
};

struct cart_fleet{
    int               ncarts;
    struct fleet_cart carts[MAX_FLEET_CARTS];
};

/* What a judging pass has left to judge, spread over the ticks to the next */
struct judging{
    bool              active;
    vec_request_t     requests;
    size_t            next;
    int               slices_left;
    struct cart_fleet fleets[MAX_FACTIONS];
};

/* A load of a request laid on a cart, and what the cart was before it */
struct plan_load{
    int    cart;
    int    src_district;
    int    amount;
    float  eta;
    float  prev_free_s;
    vec2_t prev_pos;
    bool   now;
    /* Whether the cart would bring it after the request needs it */
    bool   late;
};

/* How the carts would bring what a request wants from other districts */
struct carry_plan{
    bool             valid;
    int              nloads;
    /* Wanted and to be had, with no cart able to bring it */
    int              unplanned;
    int              unplanned_district;
    struct plan_load loads[MAX_PLAN_LOADS];
};

/* A worker that could be sent to a post */
struct post_worker{
    uint32_t uid;
    int      faction;
    int      home_district;
    vec2_t   pos;
    /* Standing idle rather than gathering */
    bool     idle;
    bool     taken;
};

/* What a store could give of a good to a drawer, by its need, and the
 * pickups of it pending there, as a pass over the requests reads them once */
struct source_memo{
    int  surplus[SS_NUM_NEEDS];
    int  pickups;
    bool known[SS_NUM_NEEDS];
};

/* What a store takes of a good from the others */
enum want_kind{
    WANT_DRAWER,
    /* A building site, or a hub laying the good up for one, takes all but
     * what is laid up for the source's own district, unless it is its own */
    WANT_SITE,
    WANT_SOWING,
    /* A hub laying in what the people of its district eat */
    WANT_LARDER,
};

/* A store's want of a good, as the sources are weighed for it: the same for
 * every source, and so is its chip */
struct source_want{
    enum want_kind kind;
    enum ss_need   need;
    /* Wanted only to fill a drawer up that has enough to work from */
    bool           topping;
    int            district;
    enum ss_chip   chip;
};

/* The sources of a good for a faction's stores that want it alike, each with
 * its pool, read once for all of them until a load is given out: a store's
 * own are those not of its pool
 */
struct shared_sources{
    const char        *rname;
    int                faction;
    struct source_want want;
    int                chip_class;
    /* A store of the want, which the sources are weighed for */
    uint32_t           dest;
    vec_source_t       sources;
    vec_entity_t       pools;
};

/* A waiting carrier as a pass over the requests reads it */
struct carrier_rec{
    uint32_t uid;
    vec2_t   pos;
    float    speed;
    uint32_t flags;
    bool     taken;
};

/* How much of a good each carrier takes, 0 for none, as read the first time
 * it is weighed for the good, and -1 until then */
struct grid_good{
    const char *rname;
    int        *max_carry;
};

/* The waiting carriers of one faction and home district, by the grid cells
 * they stand in: those of a cell are 'order[starts[cell]]' up to the next
 * cell's start */
struct carrier_group{
    int  faction;
    int  home;
    int  cx0, cz0;
    int  w, h;
    int  count;
    int *starts;
};

struct carrier_grid{
    size_t               nrecs;
    struct carrier_rec  *recs;
    int                 *order;
    size_t               ngroups;
    struct carrier_group groups[MAX_CARRIER_GROUPS];
    float                max_speed;
    size_t               ngoods;
    struct grid_good     goods[MAX_GRID_GOODS];
};

/* The realm's, or one district's, own say over the gathering of one good */
struct good_priority{
    int   faction;
    /* A district's override of its faction's setting, or 0 for the faction's own */
    int   district;
    char  rname[PINNED_LEN];
    /* Negative where not set */
    float weight;
    int   stock_target;
    /* What its gatherers are to bring in a minute; 0 where not set */
    float gather_rate;
    /* Gathered, and seconds of gatherers' time spent at it, fading over RATE_WINDOW_S */
    float gathered;
    float gatherer_s;
    /* The gatherer count let gather it now, and the tick it last stepped; not saved */
    int      allowed;
    uint32_t allowed_tick;
    /* Since when its stock has stood above its target, or 0; not saved */
    uint32_t stocked_since;
};

VEC_TYPE(priority, struct good_priority)
VEC_IMPL(static inline, priority, struct good_priority)

VEC_TYPE(district, int)
VEC_IMPL(static inline, district, int)

KHASH_MAP_INIT_UID(state, struct automation_state)
KHASH_MAP_INIT_INT(count, uint32_t);
KHASH_MAP_INIT_INT64(pending, struct pending)
KHASH_MAP_INIT_INT(trace, struct work_trace)
KHASH_MAP_INIT_INT64(source, struct source_memo)
KHASH_MAP_INIT_INT64(reach, bool)
KHASH_SET_INIT_INT64(kind)
KHASH_MAP_INIT_INT(events, struct work_events)

/* What is on its way to a store of each good, read once for every good in a
 * pass over the requests; 'n' is EN_ROUTE_GOODS + 1 where there are more */
struct en_route_memo{
    size_t      n;
    const char *names[EN_ROUTE_GOODS];
    int         amounts[EN_ROUTE_GOODS];
};
KHASH_MAP_INIT_INT(en_route, struct en_route_memo)

/* What the tick's walk over the workers finds of one, looked at on the worker
 * threads before the walk acts on each in the table's order */
struct idle_look{
    bool idle;
    bool held;
};

/* A worker as a search for a feeder weighs it, looked at on the worker threads
 * before the search picks in the table's order */
struct feeder_look{
    /* Could be sent, if it is idle or its pool may spare it */
    bool        able;
    bool        idle;
    /* Gathering by itself, which its pool may take it off */
    bool        spared;
    const char *good;
    float       dist;
    /* Its walk while idle was cut short, as found on the worker threads */
    bool        walk_ended;
};

/* What of a worker a search for a feeder weighs is the same for every
 * search: looked at on the worker threads once for the searches of a pass,
 * until somebody is sent anywhere */
struct feeder_base{
    bool        known;
    /* Of the automation's own choosing, free of a post, a meal and a site to gather for */
    bool        free;
    bool        idle;
    /* Gathering by itself on a duty of the automation's */
    bool        gathering;
    const char *good;
};

/* What a search for a feeder looks for */
struct feeder_ask{
    int                 faction;
    int                 district;
    const char         *rname;
    vec2_t              dest;
};

/* The worker a search for a feeder found best so far */
struct feeder_pick{
    uint32_t              uid;
    khint_t               slot;
    bool                  idle;
    float                 need;
    float                 dist;
    struct work_snapshot *snap;
};

static void on_order_issued(void *user, void *event);
static int  compare_uids(const void *a, const void *b);
static bool waiting_carrier(uint32_t uid, struct automation_state *astate);
static float option(int faction, enum sched_option opt);
static bool node_of_good(uint32_t uid, void *arg);
static void on_player_order_issued(void *user, void *event);
static void assign_transport_batch(vec_entity_t *uids, bool spare, vec_entity_t *found_none);
static int carrier_index(const vec_entity_t *carriers, uint32_t carrier);
static bool try_take_post(uint32_t uid, struct automation_state *astate);
static enum duty_by by_of(const struct automation_state *astate);
static bool leaves_gathering(uint32_t uid, const char *rname, uint32_t node);
static bool wanted_elsewhere(uint32_t uid, struct automation_state *astate, struct work_snapshot *snap);
static bool try_assign_work(uint32_t uid, struct automation_state *astate, bool spare);
static bool stocked(int surplus, int shortfall, int target);
static const char *gathered_member(int faction, uint32_t site, size_t nmembers, const char **members,
                                   const vec_entity_t *sites);
static bool eaten_first(const char *rname);
static bool backing_up(int faction, const char *rname, const vec_entity_t *sites);
static const char *asked_member(int faction, size_t nmembers, const char **members, const vec_entity_t *sites);
static int gatherers_wanted(int surplus, int shortfall, int target, int for_rate);
static int spare_places(int faction, const struct good_demand *demand);
static bool place_left(int faction, const char *rname);

static int gatherers_for_rate(int faction, const char *rname);
static struct good_priority *priority_get(int faction, int district, const char *rname, bool create);
static float good_weight(int faction, int district, const char *rname);
static float node_weight(int faction, uint32_t node, const char *rname);
static float top_weight(int faction, const char *rname);
static uint32_t gather_node(uint32_t uid, const struct automation_state *astate, const char *rname,
                            struct work_snapshot *snap);
static bool could_serve(uint32_t site, const struct job_request *req);
static int long_haul_room(const struct job_request *req, float travel);
static int asked_after(const vec_request_t *requests, int idx);
static int stock_target(int faction, const char *rname);
static vec2_t work_origin(uint32_t uid, const struct automation_state *astate);
static bool in_home_territory(int faction, int home, uint32_t node);
static void reconsider_work(uint32_t uid, struct automation_state *astate);
static struct work_snapshot *snapshot_get(void);
static void snapshot_sites(struct work_snapshot *snap);
static const vec_request_t *snapshot_requests(struct work_snapshot *snap);
static struct good_demand *demand_get(struct work_snapshot *snap, int faction, const char *rname);
static struct good_demand *good_demand_get(struct work_snapshot *snap, int faction, const char *rname);
static const struct good_class *class_named(const char *name);
static const struct good_class *class_of(const char *rname);
static bool pinned_to(const struct automation_state *astate, const char *rname);
static uint32_t node_for(uint32_t uid, const struct automation_state *astate, const char *name,
                         struct work_snapshot *snap, const char **out_good);
static void trace_note(uint32_t uid, const char *kind, const char *verdict, const char *why, 
                       const char *rname, uint32_t target);
static float distance(vec2_t a, vec2_t b);
static bool districts_equal(const int *a, const int *b);
static bool pool_may_reassign(uint32_t uid, const struct automation_state *astate);
static void note_reassigned(uint32_t uid, const struct automation_state *astate);
static void counts_update(void);
static uint64_t det_str(uint64_t h, const char *str);
static const char *det_name(const char *str);
static uint64_t det_entities(uint64_t h, const vec_entity_t *ents, const char *what, const char *dump);
static uint64_t det_lane(uint64_t h, const struct carry_lane *lane, const char *what, int i, const char *dump);
static uint64_t det_fleet(uint64_t h, const struct cart_fleet *fleet, const char *what, int i, const char *dump);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static khash_t(state) *s_entity_state_table;
/* Maps storage sites to the number of automated transporters servicing it */
static khash_t(count) *s_transport_count;
/* Units whose work ended this tick, to be given a job or let go idle */
static vec_entity_t    s_stopping;
/* The kinds of idle worker, about a place, that found no work this pass */
static khash_t(kind)   *s_no_work;
/* The worker each tick's share's next searches begin from */
static uint32_t        s_work_cursor[JOB_PASS_TICKS];
/* Whether a pass over the requests this tick gave out all the loads it may */
static bool            s_jobs_capped;
/* Keyed by site and resource */
static khash_t(pending)*s_pending;
/* Of the pass over the requests under way. Kept between passes for its room */
static khash_t(en_route)*s_en_route;
static uint32_t        s_tick;
static bool            s_tick_due;
static bool            s_judging_due;
/* The simulation tick that ran the last pass over the requests */
static uint64_t        s_job_pass_sim_tick;

/* What a search for a good's nodes about a point found: the points are the
 * hubs, so that hundreds of workers' searches are a dozen */
struct node_memo{
    char        rname[64];
    vec2_t      origin;
    float       radius;
    uint32_t    tick;
    /* The good's resources' changes as they stood, and the tick its nodes were last looked over */
    uint32_t    changes;
    uint32_t    checked;
    /* The tick it was last asked for, so that the one asked for longest ago gives way */
    uint32_t    asked;
    bool        used;
    uint32_t    nnodes;
    uint32_t    nodes[NODE_MEMO_NODES];
};

static struct node_memo  s_node_memo[NODE_MEMO_SLOTS];

/* The resources of a good, where there are no more than NODE_MEMO_NODES of
 * them, and where each stood, as they were when one of the good last came to
 * be gathered from: a search for them about a point looks them over rather
 * than everything about the point */
struct good_listing{
    char        rname[PINNED_LEN];
    uint32_t    changes;
    bool        listed;
    size_t      nnodes;
    uint32_t    nodes[NODE_MEMO_NODES];
    vec2_t      pos[NODE_MEMO_NODES];
    /* A hunted beast walks: where it stands is read at each search */
    bool        moves[NODE_MEMO_NODES];
};

static struct good_listing s_listings[MAX_LISTINGS];
static size_t            s_nlistings;

struct draw_memo{
    char        rname[64];
    int         faction;
    uint32_t    tick;
    bool        used;
    int         gatherers;
};

static struct draw_memo  s_draw_memo[DRAW_MEMO_SLOTS];

struct near_memo{
    uint32_t    site;
    char        rname[64];
    uint32_t    tick;
    bool        used;
    bool        near;
};

static struct near_memo  s_near_memo[NEAR_MEMO_SLOTS];
static struct work_snapshot s_snapshot;
/* By the state table's slots */
static struct idle_look *s_idle_looks;
static size_t            s_idle_looks_cap;
/* Whether each carrier can get to each building, as read in the tick, and
 * what the reads stand on */
static khash_t(reach)  *s_reach_reads;
static uint32_t         s_reach_tick;
static uint64_t         s_reach_pos_gen;
static uint64_t         s_reach_clears;
static struct feeder_base *s_feeder_bases;
static size_t            s_feeder_bases_cap;
/* Whether the bases stand for the workers as they are, and the slots they
 * were looked at in */
static bool              s_feeder_bases_valid;
static size_t            s_feeder_bases_slots;
/* The slots a search looks at, those that could be sent and those walking
 * idle, and each one's look */
static khint_t          *s_feeder_slots;
static struct feeder_look *s_feeder_fits;
static size_t            s_nfeeder_slots;
static khash_t(trace)  *s_traces;
static khash_t(events) *s_events;
/* Settings of the realms and their districts, few enough to look up in turn */
static vec_priority_t  s_priorities;
/* Districts whose stores only carts carry out of; not saved, the scripts set them again */
static vec_district_t  s_kept_home;
/* Districts whose workers carry their goods out whether or not there are carts */
static vec_district_t  s_carried_out;
static int             s_crew_size[MAX_FACTIONS];
static const struct sched_option_desc s_option_descs[NUM_SCHED_OPTIONS] = {
    [OPT_CARRY_SHARE]   = {"carry_share",   0.25f,   0.0f,    1.0f},
    [OPT_BUILD_SHARE]   = {"build_share",   0.25f,   0.0f,    1.0f},
    [OPT_REACH]         = {"reach",         600.0f,  100.0f,  3000.0f},
    [OPT_BREADTH]       = {"breadth",       1.0f,    0.0f,    4.0f},
    [OPT_MAN_WORKSHOPS] = {"man_workshops", 1.0f,    0.0f,    1.0f},
    [OPT_PULL_TO_BUILD] = {"pull_to_build", 1.0f,    0.0f,    1.0f},
    [OPT_ROAM_FAR]      = {"roam_far",      0.0f,    0.0f,    1.0f},
    [OPT_REBALANCE_S]   = {"rebalance_s",   5.0f,    1.0f,    30.0f},
    [OPT_TENURE_S]      = {"tenure_s",      60.0f,   0.0f,    300.0f},
    [OPT_STOCK_BAND]    = {"stock_band",    0.2f,    0.0f,    1.0f},
    [OPT_CART_GRACE_S]  = {"cart_grace_s",  20.0f,   0.0f,    120.0f},
    [OPT_CART_LOCAL_LEASH] = {"cart_local_leash", 400.0f, 0.0f, 3000.0f},
    [OPT_SITE_FAR_AFTER_S] = {"site_far_after_s", 60.0f, 0.0f, 600.0f},
    [OPT_SPARE_STOCK]   = {"spare_stock",   0.0f,    0.0f,    100.0f},
    [OPT_IDLE_PENDING]  = {"idle_pending",  1.0f,    0.0f,    1.0f},
};
static float           s_options[MAX_FACTIONS][NUM_SCHED_OPTIONS];
static struct cart_fleet s_fleets[MAX_FACTIONS];
static struct judging  s_judging;
/* The goods that buildings going up lack, by district, each with the builders
 * waiting for it, as of the last time the requests were collected */
static struct site_need s_site_waits[MAX_SITE_WAITS];
static size_t          s_nsite_waits;
/* When each faction's carts were last wanted for a haul between districts, or 0 */
static uint32_t        s_far_tick[MAX_FACTIONS];
/* The lanes of the last judging pass and of the one being made */
static struct carry_lane s_lanes[MAX_CARRY_LANES];
static size_t            s_nlanes;
static struct carry_lane s_lanes_next[MAX_CARRY_LANES];
static size_t            s_nlanes_next;
static struct good_class s_classes[MAX_CLASSES];
static int             s_nclasses;
/* When each pool last took a worker off its work for something more urgent */
static khash_t(count)  *s_reassigned;
/* Each pool's census, kept as its workers change, and the workers changed since
 * it was last brought up to date */
static khash_t(pool)   *s_pools;
static vec_entity_t    s_changed;
/* The workers that may be building or bound for a site: every one that is,
 * and some no longer, which are dropped as the crews are counted */
static vec_entity_t    s_crew_listed;
/* The automation's carts, and some that no longer are, which are dropped as
 * the fleets are built */
static vec_entity_t    s_cart_listed;
static bool            s_counts_stale;
/* Why the last search for a node to gather at came back empty */
static const char      *s_node_why = "no_node";
/* What each faction's Upkeep requests being served are still short of, by
 * good, as of the last time the requests were collected
 */
static int             s_upkeep_short[MAX_FACTIONS][MAX_RESOURCES];
static const char     *s_upkeep_names[MAX_FACTIONS][MAX_RESOURCES];
static size_t          s_nupkeep[MAX_FACTIONS];

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static struct automation_state *astate_get(uint32_t uid)
{
    khiter_t k = kh_get(state, s_entity_state_table, uid);
    if(k == kh_end(s_entity_state_table))
        return NULL;
    return &kh_value(s_entity_state_table, k);
}

static bool astate_set(uint32_t uid, struct automation_state as)
{
    int status;
    khiter_t k = kh_put(state, s_entity_state_table, uid, &status);
    if(status == -1 || status == 0)
        return false;
    kh_value(s_entity_state_table, k) = as;
    return true;
}

static void astate_remove(uint32_t uid)
{
    khiter_t k = kh_get(state, s_entity_state_table, uid);
    if(k != kh_end(s_entity_state_table))
        kh_del(state, s_entity_state_table, k);
}

/* The record of the decision being made about the worker this tick, begun 
 * afresh by its first step, or by a 'fresh' one */
static struct work_trace *trace_get(uint32_t uid, bool fresh)
{
    if(!(G_FlagsGet(uid) & (ENTITY_FLAG_HARVESTER | ENTITY_FLAG_BUILDER)))
        return NULL;
    int status;
    khiter_t k = kh_put(trace, s_traces, uid, &status);
    if(status == -1)
        return NULL;
    struct work_trace *ret = &kh_value(s_traces, k);
    if(status != 0 || fresh || ret->tick != s_tick) {
        ret->tick = s_tick;
        ret->nsteps = 0;
    }
    return ret;
}

static void trace_push(uint32_t uid, struct work_step step)
{
    struct work_trace *trace = trace_get(uid, false);
    if(!trace || trace->nsteps == MAX_TRACE_STEPS)
        return;
    trace->steps[trace->nsteps++] = step;
}

/* What happens to a worker at its work, rather than the choice of it */
static bool trace_is_event(const char *kind, const char *why)
{
    static const char *events[] = {"meal", "duty", "walled", "crowded", "stalled"};
    for(int i = 0; i < ARR_SIZE(events); i++) {
        if(!strcmp(kind, events[i]))
            return true;
    }
    return !strcmp(kind, "post") && strcmp(why, "workshop") && strcmp(why, "manned");
}

/* Notes of nothing happening, which would only crowd out what did */
static bool trace_is_noise(const char *kind, const char *verdict, const char *why)
{
    return (!strcmp(kind, "meal") && !strcmp(verdict, "skipped"))
        || (!strcmp(kind, "duty") && !strcmp(why, "resumed"));
}

static bool same_str(const char *a, const char *b)
{
    if(!a || !b)
        return a == b;
    return !strcmp(a, b);
}

static void event_push(uint32_t uid, struct work_step step)
{
    if(!(G_FlagsGet(uid) & (ENTITY_FLAG_HARVESTER | ENTITY_FLAG_BUILDER)))
        return;
    int status;
    khiter_t k = kh_put(events, s_events, uid, &status);
    if(status == -1)
        return;
    struct work_events *ev = &kh_value(s_events, k);
    if(status != 0) {
        ev->head = 0;
        ev->count = 0;
    }
    /* The same thing told again soon after is the one event */
    if(ev->count > 0) {
        int last = (ev->head + MAX_WORK_EVENTS - 1) % MAX_WORK_EVENTS;
        const struct work_step *prev = &ev->steps[last];
        if(s_tick - ev->ticks[last] < EVENT_REPEAT_TICKS
        && same_str(prev->kind, step.kind) && same_str(prev->why, step.why) && prev->target == step.target
        && !strcmp(prev->rname, step.rname)) {
            ev->ticks[last] = s_tick;
            return;
        }
    }
    ev->ticks[ev->head] = s_tick;
    ev->steps[ev->head] = step;
    ev->head = (ev->head + 1) % MAX_WORK_EVENTS;
    ev->count = MIN(ev->count + 1, MAX_WORK_EVENTS);
}

static void trace_note(uint32_t uid, const char *kind, const char *verdict, const char *why, 
                       const char *rname, uint32_t target)
{
    if(trace_is_noise(kind, verdict, why))
        return;
    struct work_step step = (struct work_step){
        .kind = kind,
        .verdict = verdict,
        .why = why,
        .target = target
    };
    pf_strlcpy(step.rname, rname ? rname : "", sizeof(step.rname));
    if(trace_is_event(kind, why)) {
        event_push(uid, step);
        return;
    }
    trace_push(uid, step);
}

static void trace_good(uint32_t uid, const char *verdict, const char *why, const char *rname,
                       const struct good_demand *demand, float score)
{
    struct work_step step = (struct work_step){
        .kind = "good",
        .verdict = verdict,
        .why = why,
        .target = NULL_UID,
        .need = demand ? demand->need : 0,
        .workers = demand ? demand->workers : 0,
        .wanted = demand ? demand->wanted : 0,
        .stock = demand ? demand->surplus : 0,
        .stock_target = demand ? demand->shortfall + demand->target : 0,
        .score = score
    };
    pf_strlcpy(step.rname, rname, sizeof(step.rname));
    trace_push(uid, step);
}

/* The carrying job the worker was just given */
static void trace_carry_taken(uint32_t uid)
{
    uint32_t src = NULL_UID, dest = NULL_UID;
    const char *rname = NULL;
    int state;
    G_Harvester_JobInfo(uid, &src, &dest, &rname, &state);
    trace_note(uid, "carry", "taken", "request", rname, dest);
}

/* The goods the worker weighed, the most wanted first */
static void trace_goods(uint32_t uid, size_t ncandidates, const char *candidates[], 
                        struct good_demand *demands[], const float ranks[], const char *why[])
{
    bool done[MAX_RESOURCES] = {0};
    for(int n = 0; n < ncandidates; n++) {
        int next = -1;
        for(int i = 0; i < ncandidates; i++) {
            if(!done[i] && (next == -1 || ranks[i] > ranks[next]))
                next = i;
        }
        done[next] = true;
        const char *verdict = !strcmp(why[next], "chosen") ? "taken"
                            : (!strcmp(why[next], "no_node") || !strcmp(why[next], "unreachable")
                            || !strcmp(why[next], "crowded") || !strcmp(why[next], "cut_off")
                            || !strcmp(why[next], "none_left")) ? "failed"
                            : "skipped";
        trace_good(uid, verdict, why[next], candidates[next], demands[next], MAX(ranks[next], 0.0f));
    }
}

/* Whether the worker's walk while idle was cut short by another order */
static bool idle_walk_ended(uint32_t uid, const struct automation_state *astate)
{
    vec2_t dest;
    bool attack;
    if(!Move_GetDest(uid, &dest, &attack) || attack)
        return true;
    vec2_t idle_dest = astate->idle_dest;
    vec2_t delta;
    PFM_Vec2_Sub(&dest, &idle_dest, &delta);
    return PFM_Vec2_Len(&delta) > IDLE_DEST_SLACK;
}

/* Whether the unit is still on the walk it was sent on while idle, not on another order */
static bool idle_walking(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate || !astate->idle_walk)
        return false;
    if(idle_walk_ended(uid, astate)) {
        astate->idle_walk = false;
        return false;
    }
    return true;
}

/* Who the automation gives a worker's duty for: its city, or the automation itself */
static enum duty_by by_of(const struct automation_state *astate)
{
    return astate->home_district ? DUTY_BY_CITY : DUTY_BY_AUTO;
}

/* Whether the worker still walks idle; where 'out_ended' is given the walk is
 * not ended there, but said to end */
static bool walking_idle(uint32_t uid, bool *out_ended)
{
    if(!out_ended)
        return idle_walking(uid);
    struct automation_state *astate = astate_get(uid);
    if(!astate || !astate->idle_walk)
        return false;
    *out_ended = idle_walk_ended(uid, astate);
    return !*out_ended;
}

/* Whether the unit is idle; one moving counts as idle only on its walk while
 * idle, which is looked at when 'walk' is set, else taken as over */
static bool idle_look_as(uint32_t uid, bool walk, bool *out_ended)
{
    /* At a workshop's post, or on its way to one */
    if(G_Posts_Holds(uid))
        return false;
    /* A supplier standing by for its charge's next request */
    if(G_Duty_Waiting(uid))
        return false;
    uint32_t flags = G_FlagsGet(uid);
    if(flags & ENTITY_FLAG_GARRISONED)
        return true;
    /* On its way into a building, to be made into something else */
    if((flags & ENTITY_FLAG_GARRISON) && G_Garrison_IsIngredient(uid))
        return false;
    /* A combat-held unit is stationary even though its move state is not a still one. */
    if((flags & ENTITY_FLAG_MOVABLE) && !(flags & ENTITY_FLAG_COMBAT_HELD) && !Move_Still(uid)
    && !(walk && walking_idle(uid, out_ended)))
        return false;
    if((flags & ENTITY_FLAG_HARVESTER) && !G_Harvester_Idle(uid))
        return false;
    if((flags & ENTITY_FLAG_BUILDER) && !G_Builder_Idle(uid))
        return false;
    if((flags & ENTITY_FLAG_COMBATABLE) && !G_Combat_Idle(uid))
        return false;
    return true;
}

static bool idle_look(uint32_t uid, bool walk)
{
    return idle_look_as(uid, walk, NULL);
}

static bool idle(uint32_t uid)
{
    return idle_look(uid, true);
}

/* Not idle for as long as nothing tells the automation of a change to it: at a
 * post, standing by, or gathering or building out of doors */
static bool held_busy(uint32_t uid)
{
    if(G_Posts_Holds(uid) || G_Duty_Waiting(uid))
        return true;
    uint32_t flags = G_FlagsGet(uid);
    if(flags & ENTITY_FLAG_GARRISONED)
        return false;
    return ((flags & ENTITY_FLAG_HARVESTER) && !G_Harvester_Idle(uid))
        || ((flags & ENTITY_FLAG_BUILDER) && !G_Builder_Idle(uid));
}

static void increment_assigned_transporters(uint32_t site)
{
    khiter_t k = kh_get(count, s_transport_count, site);
    if(k == kh_end(s_transport_count)) {
        int status;
        k = kh_put(count, s_transport_count, site, &status);
        assert(status != -1);
        kh_val(s_transport_count, k) = 0;
    }
    kh_val(s_transport_count, k)++;
}

static void try_decrement_assigned_transporters(uint32_t site)
{
    khiter_t k = kh_get(count, s_transport_count, site);
    if(k != kh_end(s_transport_count) && kh_val(s_transport_count, k) > 0) {
        kh_val(s_transport_count, k)--;
    }
}

static int get_assigned_transporters(uint32_t site)
{
    khiter_t k = kh_get(count, s_transport_count, site);
    if(k == kh_end(s_transport_count))
        return 0;
    return kh_val(s_transport_count, k);
}

/* Job finders may add entities and so move the state table: it is looked up again after each */
static void settled_as(uint32_t uid, enum worker_state state)
{
    struct automation_state *astate = astate_get(uid);
    if(astate) {
        astate->state = state;
    }
}

/* An idle unit given work wakes at once: left idle with its new duty, it
 * would be taken for one that could not take its duty up, and lose it */
static void wake_for_work(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(astate && astate->state == STATE_IDLE) {
        astate->state = STATE_WAKING;
        astate->transient_ticks = 0;
        astate->idle_walk = false;
    }
}

/* Gives each of the units a post, or else work of its own finding, keeping
 * in 'uids' those given none */
static void find_work(vec_entity_t *uids, bool posts, bool spare)
{
    size_t kept = 0;
    for(int i = 0; i < vec_size(uids); i++) {
        uint32_t uid = vec_AT(uids, i);
        struct automation_state *astate = astate_get(uid);
        bool given = astate && (posts ? try_take_post(uid, astate) : try_assign_work(uid, astate, spare));
        if(given) {
            settled_as(uid, STATE_ACTIVE);
        }else{
            uids->array[kept++] = uid;
        }
    }
    uids->size = kept;
}

/* A post first; then carrying and building take their share of the workers,
 * and any with nothing else to do after. Each step is taken for all the units
 * before the next, so that the carrying is weighed once for all of them, and
 * those given nothing are kept in 'uids'.
 */
static void find_jobs(vec_entity_t *uids)
{
    vec_entity_t found_none;
    vec_entity_init(&found_none);
    find_work(uids, true, false);
    assign_transport_batch(uids, false, &found_none);
    find_work(uids, false, false);
    assign_transport_batch(uids, true, &found_none);
    find_work(uids, false, true);
    vec_entity_destroy(&found_none);
}

/* A unit at the end of its work is given its next job before it is let go
 * idle, so that one with more work to do never shows as idle in between.
 * The job finders may add entities, so this runs outside the table walk.
 * Those past the tick's searches wait, still stopping, ahead of the next
 * tick's.
 */
static void settle_stopping(void)
{
    int searches = 0;
    int most = MAX(MAX_SEARCHES_PER_TICK, (int)vec_size(&s_stopping) / STOPPING_CLEAR_TICKS);
    vec_entity_t searching;
    vec_entity_init(&searching);
    int i = 0;
    for(; i < vec_size(&s_stopping) && searches < most; i++) {

        uint32_t uid = vec_AT(&s_stopping, i);
        struct automation_state *astate = astate_get(uid);
        if(!astate || astate->state != STATE_STOPPING)
            continue;

        /* Orders queued by the player come before any job, its meal too */
        if(G_Command_Next(uid)) {
            trace_note(uid, "order", "taken", "queued", NULL, NULL_UID);
            settled_as(uid, STATE_ACTIVE);
            continue;
        }

        /* A hungry worker's next job is its meal, and so is one about to be */
        bool due = G_Provision_DueSoon(uid);
        if(due && G_Provision_Fetch(uid)) {
            settled_as(uid, STATE_ACTIVE);
            continue;
        }
        trace_note(uid, "meal", due ? "failed" : "skipped", due ? "no_food" : "not_due", NULL, NULL_UID);

        /* The duty it was at comes before any new work, and holds it while it cannot */
        if(G_Duty_Resume(uid)) {
            trace_note(uid, "duty", "taken", "resumed", NULL, NULL_UID);
            settled_as(uid, STATE_ACTIVE);
            continue;
        }
        if(G_Duty_Kind(uid) != DUTY_NONE) {
            settled_as(uid, STATE_IDLE);
            continue;
        }

        searches++;
        vec_entity_push(&searching, uid);
    }

    find_jobs(&searching);
    for(int j = 0; j < vec_size(&searching); j++) {

        uint32_t uid = vec_AT(&searching, j);
        if(option(G_GetFactionID(uid), OPT_IDLE_PENDING) > 0.0f) {
            E_Global_NotifyImmediate(EVENT_UNIT_IDLE_PENDING, (void*)((uintptr_t)uid), ES_ENGINE);
        }
        struct automation_state *astate = astate_get(uid);
        if(!astate || astate->state != STATE_STOPPING)
            continue;

        if(!idle(uid)) {
            trace_note(uid, "script", "taken", "script", NULL, NULL_UID);
            astate->state = STATE_ACTIVE;
            continue;
        }
        astate->state = STATE_IDLE;
        trace_note(uid, "idle", "taken", "no_work", NULL, NULL_UID);
        E_Global_Notify(EVENT_UNIT_BECAME_IDLE, (void*)((uintptr_t)uid), ES_ENGINE);
    }
    vec_entity_destroy(&searching);
    size_t left = vec_size(&s_stopping) - i;
    memmove(s_stopping.array, s_stopping.array + i, left * sizeof(uint32_t));
    s_stopping.size = left;
}

/* What the walk over the workers reads of one in its state: one at work that
 * nothing has told of a change to is not looked at further. Its walk while
 * idle is looked at, which may end it, only when 'walk' is set */
static struct idle_look look_at(uint32_t uid, const struct automation_state *astate, bool walk)
{
    struct idle_look ret = {0};
    if(astate->state == STATE_ACTIVE && !astate->idle_walk && !astate->held) {
        ret.held = held_busy(uid);
    }
    if(astate->state != STATE_ACTIVE || astate->idle_walk || !(astate->held || ret.held)) {
        ret.idle = idle_look(uid, walk);
    }
    return ret;
}

/* A worker walking idle is looked at in the walk itself */
static void idle_look_range(int begin, int end, void *arg)
{
    struct idle_look *looks = arg;
    for(int k = begin; k <= end; k++) {
        if(!kh_exist(s_entity_state_table, k))
            continue;
        const struct automation_state *astate = &kh_value(s_entity_state_table, k);
        if(!astate->idle_walk) {
            looks[k] = look_at(kh_key(s_entity_state_table, k), astate, false);
        }
    }
}

static bool idle_looks_reserve(size_t n)
{
    if(n <= s_idle_looks_cap)
        return true;
    struct idle_look *looks = PF_REALLOC(s_idle_looks, n * sizeof(struct idle_look));
    if(!looks)
        return false;
    s_idle_looks = looks;
    s_idle_looks_cap = n;
    return true;
}

static void recompute_idle(void)
{
    size_t nslots = kh_end(s_entity_state_table);
    bool looked = idle_looks_reserve(nslots);
    if(looked) {
        Sched_ParallelFor(idle_look_range, s_idle_looks, nslots, IDLE_LOOK_CHUNK);
    }

    for(khint_t k = kh_begin(s_entity_state_table); k != kh_end(s_entity_state_table); k++) {

        if(!kh_exist(s_entity_state_table, k))
            continue;
        uint32_t uid = kh_key(s_entity_state_table, k);
        struct automation_state *astate = &kh_value(s_entity_state_table, k);
        bool walking = astate->idle_walk;
        struct idle_look look = (looked && !walking) ? s_idle_looks[k] : look_at(uid, astate, true);

        switch(astate->state) {
        case STATE_IDLE: {
            if(!look.idle) {
                astate->state = STATE_WAKING;
                astate->idle_walk = false;
            }else if(astate->idle_walk && Move_Still(uid)) {
                astate->idle_walk = false;
            }
            break;
        }
        case STATE_WAKING: {
            if(look.idle) {
                astate->transient_ticks = 0;
                astate->state = STATE_IDLE;
                break;
            }
            astate->transient_ticks++;
            if(astate->transient_ticks == TRANSIENT_STATE_TICKS) {
                astate->transient_ticks = 0;
                astate->state = STATE_ACTIVE;
                E_Global_Notify(EVENT_UNIT_BECAME_ACTIVE, (void*)((uintptr_t)uid), ES_ENGINE);
            }
            break;
        }
        case STATE_ACTIVE: {
            /* One walking idle is looked at, as the look may end the walk */
            if(walking) {
                astate->held = false;
            }else if(astate->held || (astate->held = look.held)) {
                break;
            }
            if(look.idle) {
                astate->state = STATE_STOPPING;
            }
            break;
        }
        case STATE_STOPPING: {
            if(!look.idle) {
                astate->transient_ticks = 0;
                astate->state = STATE_ACTIVE;
                break;
            }
            astate->transient_ticks++;
            if(astate->transient_ticks == TRANSIENT_STATE_TICKS) {
                astate->transient_ticks = 0;
                if(astate->transport_target != NULL_UID) {
                    try_decrement_assigned_transporters(astate->transport_target);
                    astate->transport_target = NULL_UID;
                }
                vec_entity_push(&s_stopping, uid);
            }
            break;
        }
        default: assert(0);
        }
    }
}

static uint64_t pending_key(uint32_t site, const char *rname)
{
    return ((uint64_t)site << 32) ^ (uint64_t)(uintptr_t)rname;
}

static struct pending *pending_get(uint32_t site, const char *rname, bool create)
{
    uint64_t key = pending_key(site, rname);
    khiter_t k = kh_get(pending, s_pending, key);
    if(k != kh_end(s_pending) && (create || !kh_value(s_pending, k).met_tick))
        return &kh_value(s_pending, k);
    if(!create)
        return NULL;
    int status;
    k = kh_put(pending, s_pending, key, &status);
    if(status == -1)
        return NULL;
    kh_value(s_pending, k) = (struct pending){
        .since_tick = s_tick,
        .posted_tick = s_tick,
        .reason = REQUEST_OK,
        .touched = true,
        .site = site,
        .rname = rname
    };
    return &kh_value(s_pending, k);
}

/* The site that stands for its cluster's pool, or itself */
static bool is_representative(uint32_t site)
{
    int cid = G_Cluster_Of(site);
    return (cid == 0 || G_Cluster_Anchor(cid) == site);
}

static uint32_t pool_representative(uint32_t site)
{
    int cid = G_Cluster_Of(site);
    uint32_t anchor = (cid == 0) ? NULL_UID : G_Cluster_Anchor(cid);
    return (anchor == NULL_UID) ? site : anchor;
}

static int en_route(khash_t(en_route) *memo, uint32_t site, const char *rname)
{
    if(!memo)
        return G_Harvester_EnRoute(site, rname);
    int status;
    khiter_t k = kh_put(en_route, memo, site, &status);
    if(status == -1)
        return G_Harvester_EnRoute(site, rname);
    struct en_route_memo *curr = &kh_value(memo, k);
    if(status != 0) {
        bool stale;
        curr->n = G_Harvester_EnRouteGoods(site, EN_ROUTE_GOODS, curr->names, curr->amounts, &stale);
        if(stale) {
            G_Harvester_DropStaleEnRoute(site);
        }
    }
    if(curr->n > EN_ROUTE_GOODS)
        return G_Harvester_EnRoute(site, rname);
    for(size_t i = 0; i < curr->n; i++) {
        if(!strcmp(curr->names[i], rname))
            return curr->amounts[i];
    }
    return 0;
}

static int pool_en_route_in(khash_t(en_route) *memo, uint32_t site, const char *rname)
{
    int cid = G_Cluster_Of(site);
    if(cid == 0)
        return en_route(memo, site, rname);

    uint32_t members[64];
    size_t nmembers = G_Cluster_Members(cid, ARR_SIZE(members), members);
    int ret = 0;
    for(int i = 0; i < nmembers; i++) {
        ret += en_route(memo, members[i], rname);
    }
    return ret;
}

static int pool_en_route(uint32_t site, const char *rname)
{
    return pool_en_route_in(NULL, site, rname);
}

static int pool_bound_for(uint32_t site, const char *rname)
{
    int cid = G_Cluster_Of(site);
    if(cid == 0)
        return G_Harvester_BoundFor(site, rname);

    uint32_t members[64];
    size_t nmembers = G_Cluster_Members(cid, ARR_SIZE(members), members);
    int ret = 0;
    for(int i = 0; i < nmembers; i++) {
        ret += G_Harvester_BoundFor(members[i], rname);
    }
    return ret;
}

static int pool_pickups_pending(uint32_t site, const char *rname)
{
    int cid = G_Cluster_Of(site);
    if(cid == 0)
        return G_Harvester_PickupsPending(site, rname);

    uint32_t members[64];
    size_t nmembers = G_Cluster_Members(cid, ARR_SIZE(members), members);
    int ret = 0;
    for(int i = 0; i < nmembers; i++) {
        ret += G_Harvester_PickupsPending(members[i], rname);
    }
    return ret;
}

static uint32_t nearest_member(uint32_t site, vec2_t pos)
{
    int cid = G_Cluster_Of(site);
    if(cid == 0)
        return site;
    uint32_t ret = G_Cluster_NearestMember(cid, pos);
    return (ret == NULL_UID) ? site : ret;
}

static bool districts_equal(const int *a, const int *b)
{
    return *a == *b;
}

static float distance(vec2_t a, vec2_t b)
{
    vec2_t delta;
    PFM_Vec2_Sub(&a, &b, &delta);
    return PFM_Vec2_Len(&delta);
}

/* A larder, or a drawer still above its low mark, asks for a load, not a unit */
static bool worth_asking(uint32_t site, const char *rname, int want, int shortfall)
{
    enum ss_chip chip = G_StorageSite_GetChip(site, rname);
    int curr = G_StorageSite_GetCurr(site, rname);
    bool larder = (chip == SS_CHIP_COLLECT || chip == SS_CHIP_RELAY || chip == SS_CHIP_EXPORT)
               && G_StorageSite_GetKeep(site, rname) > 0;
    bool buffering = G_StorageSite_GetDraw(site, rname) > 0.0f && curr >= G_StorageSite_LowMark(site, rname);
    if(!larder && !buffering)
        return true;
    if(shortfall >= MIN(MIN_LOAD, MAX(1, want / 2)))
        return true;
    return curr == 0;
}

/* What a faction's stores could give of a good, as reckoned since the stores were last drawn on */
struct spare_memo{
    int         faction;
    const char *rname;
    int         spare;
};

static struct spare_memo s_spare_memo[MAX_RESOURCES];
static size_t            s_nspare;
static int               s_spare_holds;

/* Between a hold and its release nothing but a load given out changes what the stores can spare */
static void spare_hold(void)
{
    s_spare_holds++;
}

static void spare_forget(void)
{
    s_nspare = 0;
}

static void spare_release(void)
{
    assert(s_spare_holds > 0);
    if(--s_spare_holds == 0) {
        spare_forget();
    }
}

static int faction_spare_now(const vec_entity_t *sites, int faction, const char *rname);

/* What the faction's stores could give of the good between them */
static int faction_spare(const vec_entity_t *sites, int faction, const char *rname)
{
    if(s_spare_holds == 0)
        return faction_spare_now(sites, faction, rname);
    for(size_t i = 0; i < s_nspare; i++) {
        if(s_spare_memo[i].faction == faction && !strcmp(s_spare_memo[i].rname, rname))
            return s_spare_memo[i].spare;
    }
    int ret = faction_spare_now(sites, faction, rname);
    if(s_nspare < ARR_SIZE(s_spare_memo)) {
        s_spare_memo[s_nspare++] = (struct spare_memo){faction, rname, ret};
    }
    return ret;
}

static int faction_spare_now(const vec_entity_t *sites, int faction, const char *rname)
{
    int ret = 0;
    for(int i = 0; i < vec_size(sites); i++) {
        uint32_t site = vec_AT(sites, i);
        if(G_EntityIsZombie(site) || !is_representative(site) || G_GetFactionID(site) != faction)
            continue;
        if(G_StorageSite_GetUseAlt(site))
            continue;
        ret += G_StorageSite_Surplus(site, rname);
    }
    return ret;
}

static void note_upkeep_short(int faction, const char *rname, int shortfall)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return;
    for(size_t i = 0; i < s_nupkeep[faction]; i++) {
        if(!strcmp(s_upkeep_names[faction][i], rname)) {
            s_upkeep_short[faction][i] += shortfall;
            return;
        }
    }
    if(s_nupkeep[faction] == MAX_RESOURCES)
        return;
    s_upkeep_names[faction][s_nupkeep[faction]] = rname;
    s_upkeep_short[faction][s_nupkeep[faction]] = shortfall;
    s_nupkeep[faction]++;
}

/* Of goods eaten in one another's stead, whether the good is eaten first:
 * what is gathered from the land, wild food that runs out or spoils, goes
 * before what a workshop made of it, which keeps
 */
static bool eaten_first(const char *rname)
{
    return class_of(rname) != NULL;
}

/* Whether a workshop of the faction has filled half its room for the good with
 * a load or more of what it made: kept there, it would stop the workshop
 */
static bool backing_up(int faction, const char *rname, const vec_entity_t *sites)
{
    for(int i = 0; i < vec_size(sites); i++) {
        uint32_t site = vec_AT(sites, i);
        if(G_EntityIsZombie(site) || G_GetFactionID(site) != faction)
            continue;
        int posts, locked, inside, coming;
        if(!G_Posts_Get(site, &posts, &locked, &inside, &coming) || posts == 0)
            continue;
        if(G_StorageSite_GetDraw(site, rname) > 0.0f)
            continue;
        int cap = G_StorageSite_GetCapacity(site, rname);
        if(cap > 0 && G_StorageSite_GetCurr(site, rname) * 2 >= cap
        && G_StorageSite_Surplus(site, rname) >= MIN_LOAD)
            return true;
    }
    return false;
}

/* Of goods eaten in one another's stead, the one asked for: the first member,
 * the richest, of which the realm can spare a load, those eaten first or
 * backing up at a workshop before the rest; else the one it has most to spare of
 */
static const char *asked_member(int faction, size_t nmembers, const char **members, const vec_entity_t *sites)
{
    const char *ret = members[0];
    int best = -1;
    bool first[MAX_RESOURCES];
    for(size_t m = 0; m < nmembers; m++) {
        first[m] = eaten_first(members[m]) || backing_up(faction, members[m], sites);
    }
    for(int pass = 0; pass < 2; pass++) {
        for(size_t m = 0; m < nmembers; m++) {
            if(first[m] != (pass == 0))
                continue;
            int spare = faction_spare(sites, faction, members[m]);
            if(spare >= MIN_LOAD)
                return members[m];
            if(spare > best) {
                best = spare;
                ret = members[m];
            }
        }
    }
    return ret;
}

/* The member asked for of each set of goods met while the requests are
 * collected: it is the same for every store of a faction that eats the set */
struct asked_memo{
    int         faction;
    size_t      nmembers;
    const char *members[MAX_RESOURCES];
    const char *asked;
};

static bool same_members(const struct asked_memo *memo, int faction, size_t nmembers, const char **members)
{
    if(memo->faction != faction || memo->nmembers != nmembers)
        return false;
    for(size_t i = 0; i < nmembers; i++) {
        if(strcmp(memo->members[i], members[i]))
            return false;
    }
    return true;
}

static const char *asked_member_once(struct asked_memo *memo, size_t *inout_n, size_t cap, int faction,
                                     size_t nmembers, const char **members, const vec_entity_t *sites)
{
    for(size_t i = 0; i < *inout_n; i++) {
        if(same_members(&memo[i], faction, nmembers, members))
            return memo[i].asked;
    }
    const char *ret = asked_member(faction, nmembers, members, sites);
    if(*inout_n < cap) {
        struct asked_memo *slot = &memo[(*inout_n)++];
        slot->faction = faction;
        slot->nmembers = nmembers;
        memcpy(slot->members, members, nmembers * sizeof(const char*));
        slot->asked = ret;
    }
    return ret;
}

static void note_site_waits(const vec_entity_t *sites)
{
    s_nsite_waits = 0;
    for(int i = 0; i < vec_size(sites); i++) {
        uint32_t site = vec_AT(sites, i);
        if(G_EntityIsZombie(site) || !G_StorageSite_GetUseAlt(site))
            continue;
        int district = G_District_Of(site);
        int builders = G_StorageSite_Builders(site);
        const char *names[MAX_RESOURCES];
        size_t nnames = G_StorageSite_GetStorableResources(site, ARR_SIZE(names), names);
        for(size_t j = 0; j < nnames && s_nsite_waits < MAX_SITE_WAITS; j++) {
            if(G_StorageSite_Request(site, names[j]) - G_StorageSite_GetCurr(site, names[j])
            - pool_en_route(site, names[j]) <= 0)
                continue;
            size_t k = 0;
            while(k < s_nsite_waits && (s_site_waits[k].district != district || s_site_waits[k].rname != names[j])) {
                k++;
            }
            if(k == s_nsite_waits) {
                s_site_waits[s_nsite_waits++] = (struct site_need){district, names[j], 0};
            }
            s_site_waits[k].amount += builders;
        }
    }
}

/* What the store, if a hub that lays the good up, has a building of its
 * district lacking: none, the good, or the good with builders waiting for it */
static enum site_wait hub_stock_wait(uint32_t site, const char *rname)
{
    if(s_nsite_waits == 0 || !G_EntityExists(site) || G_EntityIsZombie(site) || !(G_FlagsGet(site) & ENTITY_FLAG_STORAGE_SITE)
    || G_StorageSite_GetLaidUp(site, rname) <= 0)
        return SITE_WAIT_NONE;
    int district = G_District_Of(site);
    if(!district || G_Cluster_Of(site) != district)
        return SITE_WAIT_NONE;
    for(size_t i = 0; i < s_nsite_waits; i++) {
        if(s_site_waits[i].district == district && s_site_waits[i].rname == rname)
            return s_site_waits[i].amount > 0 ? SITE_WAIT_BUILDERS : SITE_WAIT_GOODS;
    }
    return SITE_WAIT_NONE;
}

/* Whether the store is a hub short of what it lays up for a building of its
 * district that builders wait at: it asks as the building would */
static bool hub_stock_awaited(uint32_t site, const char *rname)
{
    return hub_stock_wait(site, rname) == SITE_WAIT_BUILDERS;
}

/* The request's record, kept as one still asked for, its wait begun anew if it had been met */
static struct pending *pending_touch(uint32_t site, const char *rname)
{
    struct pending *pend = pending_get(site, rname, true);
    if(!pend)
        return NULL;
    pend->touched = true;
    if(pend->met_tick) {
        pend->met_tick = 0;
        pend->since_tick = s_tick;
        pend->reason = REQUEST_OK;
    }
    return pend;
}

/* What keeps people alive comes before all else, a Low request lets the
 * others go first, but not for ever */
static int request_tier_for(uint32_t site, const char *rname, int priority, int tier, float waited_s,
                            const struct pending *pend, int upkeep_short)
{
    if(priority == SS_PRIORITY_UPKEEP && tier < TIER_TOPPING) {
        tier = TIER_UPKEEP;
        if(pend->reason == REQUEST_OK && upkeep_short > 0) {
            note_upkeep_short(G_GetFactionID(site), rname, upkeep_short);
        }
    }else if(priority >= SS_PRIORITY_URGENT) {
        tier = MAX(tier - 1, TIER_STARVING);
    }else if(priority == SS_PRIORITY_LOW && waited_s < LOW_PATIENCE_S) {
        tier++;
    }
    if(tier < TIER_TOPPING) {
        tier = MAX(tier - (int)(waited_s / REQUEST_PATIENCE_S), MIN(tier, TIER_STARVING));
    }
    return tier;
}

/* Where the request stands within its tier, the least first: by the minutes
 * its site can go on for, and by how long it has waited. One of an urgent
 * site weighs URGENT_WEIGHT times another's */
static float request_key(int priority, float minutes, float waited_s)
{
    float weight = (priority == SS_PRIORITY_URGENT) ? URGENT_WEIGHT : 1.0f;
    return minutes / weight - weight * waited_s / 60.0f;
}

/* What the stores of a district hold between them of a good its people eat,
 * less what carriers are to fetch there, and what they are to hold: the meals
 * its hub keeps, and with them what it lays up besides */
struct larder{
    int district;
    int held;
    int meals;
    int need;
};

/* Every district's larder of a good, as read since a load was last given out */
struct larders{
    const char   *rname;
    int           faction;
    size_t        n;
    struct larder of[MAX_LARDERS];
};

static struct larders s_larders[MAX_UPKEEP_LARDERS];
static size_t         s_nlarders;

static void larders_forget(void)
{
    s_nlarders = 0;
}

static struct larder *larder_get(struct larders *ls, int district, bool add)
{
    for(size_t i = 0; i < ls->n; i++) {
        if(ls->of[i].district == district)
            return &ls->of[i];
    }
    if(!add || ls->n == ARR_SIZE(ls->of))
        return NULL;
    ls->of[ls->n] = (struct larder){ .district = district };
    return &ls->of[ls->n++];
}

/* The hub's store of the district, which lays in what its people eat */
static bool lays_in(uint32_t site, const char *rname, int district)
{
    if(!district || G_StorageSite_GetUseAlt(site) || G_Cluster_Of(site) != district)
        return false;
    return G_Provision_IsUpkeepGood(rname) && G_StorageSite_GetChip(site, rname) == SS_CHIP_COLLECT
        && G_StorageSite_GetKeep(site, rname) > 0;
}

static struct larders *larders_of(int faction, const char *rname)
{
    for(size_t i = 0; i < s_nlarders; i++) {
        if(s_larders[i].faction == faction && !strcmp(s_larders[i].rname, rname))
            return &s_larders[i];
    }
    if(s_nlarders == ARR_SIZE(s_larders)) {
        larders_forget();
    }
    struct larders *ret = &s_larders[s_nlarders++];
    ret->rname = rname;
    ret->faction = faction;
    ret->n = 0;

    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);
    for(int i = 0; i < vec_size(&sites); i++) {
        uint32_t site = vec_AT(&sites, i);
        if(G_EntityIsZombie(site) || !is_representative(site) || G_GetFactionID(site) != faction
        || G_StorageSite_GetUseAlt(site) || G_StorageSite_GetChip(site, rname) == SS_CHIP_HOLD)
            continue;
        int district = G_District_Of(site);
        if(!district)
            continue;
        bool hub = lays_in(site, rname, district);
        int curr = G_StorageSite_GetCurr(site, rname);
        /* What a workshop works from is not for the table */
        if((curr == 0 && !hub) || (!hub && G_StorageSite_GetDraw(site, rname) > 0.0f))
            continue;
        struct larder *l = larder_get(ret, district, true);
        if(!l)
            continue;
        l->held += MAX(curr - pool_pickups_pending(site, rname), 0);
        if(hub) {
            l->held += pool_en_route(site, rname);
            l->meals += G_StorageSite_GetKeep(site, rname);
            l->need += G_StorageSite_GetKeep(site, rname) + G_StorageSite_GetLaidUp(site, rname);
        }
    }
    vec_entity_destroy(&sites);
    return ret;
}

/* How full the larder is of its people's meals. What is laid up besides them is
 * no one's hunger: ranked as such, carrying it about takes the hands that bring
 * the makers of the good what they make it of */
static float larder_fill(int faction, const char *rname, int district)
{
    const struct larder *l = larder_get(larders_of(faction, rname), district, false);
    if(!l || l->meals <= 0)
        return 1.0f;
    return l->held / (float)l->meals;
}

/* What one district's larder can spare another's: as much as leaves both
 * equally full, and nothing once the other holds what it is to */
static int larder_spare(int faction, const char *rname, int from, int to)
{
    struct larders *ls = larders_of(faction, rname);
    const struct larder *a = larder_get(ls, from, false), *b = larder_get(ls, to, false);
    if(!a || !b || b->held >= b->need)
        return 0;
    if(a->need <= 0)
        return MIN(a->held, b->need - b->held);
    int64_t ret = ((int64_t)a->held * b->need - (int64_t)b->held * a->need) / (a->need + b->need);
    return MIN(MAX((int)ret, 0), b->need - b->held);
}

/* Asks for every one of the goods the site eats in one another's stead that
 * the realm can spare any of, each up to what would keep the site at work by
 * itself: no store of one is left standing while the site waits on another.
 * False where none can be spared.
 */
static bool collect_group(vec_request_t *out, const vec_entity_t *sites, khash_t(en_route) *memo, uint32_t site,
                          size_t nmembers, const char **members, const char *gathered)
{
    int faction = G_GetFactionID(site);
    int priority = G_StorageSite_GetPriority(site);
    int have[MAX_RESOURCES];
    int stock = 0, held = 0;
    for(size_t m = 0; m < nmembers; m++) {
        int curr = G_StorageSite_GetCurr(site, members[m]);
        have[m] = curr + pool_en_route_in(memo, site, members[m]);
        stock += curr;
        held += have[m];
    }
    int working = G_StorageSite_WorkingStock(site, gathered);
    bool fed = (held >= working);
    bool ret = false;

    for(size_t m = 0; m < nmembers; m++) {
        const char *rname = members[m];
        if(G_StorageSite_GetChip(site, rname) == SS_CHIP_OFF || faction_spare(sites, faction, rname) <= 0)
            continue;
        ret = true;

        int cap = G_StorageSite_GetCapacity(site, rname);
        int want = MAX(G_StorageSite_Request(site, rname), MIN(working, cap));
        int shortfall = want - have[m];
        int tier = (stock < G_StorageSite_LowMark(site, rname)) ? TIER_STARVING : TIER_BUFFERING;
        if(shortfall <= 0) {
            shortfall = cap - have[m];
            tier = TIER_TOPPING;
            if(shortfall < MIN_LOAD)
                continue;
        }else if(!worth_asking(site, rname, want, shortfall)) {
            continue;
        }
        struct pending *pend = pending_touch(site, rname);
        if(!pend)
            continue;
        float waited_s = (s_tick - pend->since_tick) * TICK_MS / 1000.0f;
        int gather = !strcmp(rname, gathered) ? (fed ? shortfall : MIN(shortfall, working - held)) : 0;
        if(!fed || tier == TIER_TOPPING) {
            tier = request_tier_for(site, rname, priority, tier, waited_s, pend, gather);
        }
        pend->tier = tier;
        vec_request_push(out, (struct job_request){
            .site = site,
            .rname = rname,
            .shortfall = shortfall,
            .tier = tier,
            .key = request_key(priority, G_StorageSite_MinutesOfStock(site, rname), waited_s),
            .held = held,
            .gather = gather,
            .fed = fed
        });
    }
    return ret;
}

/* What is on its way to the site's pool, by good; false for more goods than
 * there is room for. 'out_stale' tells of carriers listed that are no longer
 * on their way.
 */
static bool pool_goods_en_route(uint32_t site, struct en_route_memo *out, bool *out_stale)
{
    uint32_t members[64];
    size_t nmembers = 1;
    members[0] = site;
    int cid = G_Cluster_Of(site);
    if(cid != 0) {
        nmembers = G_Cluster_Members(cid, ARR_SIZE(members), members);
    }
    out->n = 0;
    *out_stale = false;
    for(int i = 0; i < nmembers; i++) {
        struct en_route_memo curr;
        bool stale;
        curr.n = G_Harvester_EnRouteGoods(members[i], EN_ROUTE_GOODS, curr.names, curr.amounts, &stale);
        *out_stale = *out_stale || stale;
        if(curr.n > EN_ROUTE_GOODS) {
            *out_stale = true;
            return false;
        }
        for(size_t j = 0; j < curr.n; j++) {
            size_t k = 0;
            while(k < out->n && strcmp(out->names[k], curr.names[j])) {
                k++;
            }
            if(k == EN_ROUTE_GOODS) {
                *out_stale = true;
                return false;
            }
            if(k == out->n) {
                out->names[out->n] = curr.names[j];
                out->amounts[out->n++] = 0;
            }
            out->amounts[k] += curr.amounts[j];
        }
    }
    return true;
}

static void pool_drop_stale(uint32_t site)
{
    int cid = G_Cluster_Of(site);
    if(cid == 0) {
        G_Harvester_DropStaleEnRoute(site);
        return;
    }
    uint32_t members[64];
    size_t nmembers = G_Cluster_Members(cid, ARR_SIZE(members), members);
    for(int i = 0; i < nmembers; i++) {
        G_Harvester_DropStaleEnRoute(members[i]);
    }
}

struct asks_arg{
    const vec_entity_t *sites;
    /* By site, a bit for each of its goods it may ask for; none going in for one passed over */
    uint64_t           *may;
    /* By site, whether carriers no longer on their way to it are listed */
    bool               *stale;
};

/* Rules out the goods the sites want none of, on the worker threads: what is
 * left is asked for or not in the order of the sites. Only reads.
 */
static void rule_out_range(int begin, int end, void *arg)
{
    const struct asks_arg *asks = arg;
    for(int i = begin; i <= end; i++) {

        uint32_t site = asks->sites->array[i];
        if(asks->may[i] == 0)
            continue;
        asks->may[i] = 0;
        struct en_route_memo on_way;
        const char *names[MAX_RESOURCES];
        size_t nnames = G_StorageSite_GetStorableResources(site, ARR_SIZE(names), names);
        if(nnames == 0)
            continue;
        if(!pool_goods_en_route(site, &on_way, &asks->stale[i])) {
            asks->may[i] = UINT64_MAX;
            continue;
        }
        for(int j = 0; j < nnames; j++) {

            const char *members[MAX_RESOURCES];
            if(G_StorageSite_DrawMembers(site, names[j], ARR_SIZE(members), members) > 1) {
                asks->may[i] |= (UINT64_C(1) << j);
                continue;
            }
            int have = G_StorageSite_GetCurr(site, names[j]);
            for(size_t k = 0; k < on_way.n; k++) {
                if(!strcmp(on_way.names[k], names[j])) {
                    have += on_way.amounts[k];
                }
            }
            int want = G_StorageSite_Request(site, names[j]);
            bool may = (want > have) ? worth_asking(site, names[j], want, want - have)
                     : G_StorageSite_GetDraw(site, names[j]) > 0.0f
                        && G_StorageSite_GetCapacity(site, names[j]) - have >= MIN_LOAD;
            asks->may[i] |= ((uint64_t)may << j);
        }
    }
}

static void collect_requests(vec_request_t *out, const vec_entity_t *sites)
{
    STALLOC(uint64_t, may, MAX(vec_size(sites), 1));
    STALLOC(bool, stale, MAX(vec_size(sites), 1));
    for(int i = 0; i < vec_size(sites); i++) {
        uint32_t site = vec_AT(sites, i);
        may[i] = !G_EntityIsZombie(site) && is_representative(site);
        stale[i] = false;
    }
    struct asks_arg asks = (struct asks_arg){ sites, may, stale };
    Sched_ParallelFor(rule_out_range, &asks, vec_size(sites), ASKS_CHUNK);

    for(khint_t k = kh_begin(s_pending); k != kh_end(s_pending); k++) {
        if(kh_exist(s_pending, k)) {
            kh_value(s_pending, k).touched = false;
        }
    }
    memset(s_nupkeep, 0, sizeof(s_nupkeep));
    note_site_waits(sites);
    struct asked_memo asked[16];
    size_t nasked = 0;
    spare_hold();
    khash_t(en_route) *memo = s_en_route;
    if(memo) {
        kh_clear(en_route, memo);
    }

    for(int i = 0; i < vec_size(sites); i++) {

        uint32_t site = vec_AT(sites, i);
        if(stale[i]) {
            pool_drop_stale(site);
        }
        if(may[i] == 0)
            continue;

        const char *names[MAX_RESOURCES];
        size_t nnames = G_StorageSite_GetStorableResources(site, ARR_SIZE(names), names);
        int priority = G_StorageSite_GetPriority(site);

        bool done[MAX_RESOURCES] = {0};
        for(int j = 0; j < nnames; j++) {

            if(done[j] || !(may[i] & (UINT64_C(1) << j)))
                continue;
            /* Goods eaten in one another's stead are asked for as one */
            const char *rname = names[j];
            const char *members[MAX_RESOURCES];
            size_t nmembers = G_StorageSite_DrawMembers(site, rname, ARR_SIZE(members), members);
            int on_way = pool_en_route_in(memo, site, rname);
            if(nmembers > 1) {
                on_way = 0;
                for(size_t m = 0; m < nmembers; m++) {
                    for(int n = j + 1; n < nnames; n++) {
                        if(!strcmp(names[n], members[m])) {
                            done[n] = true;
                        }
                    }
                    on_way += pool_en_route_in(memo, site, members[m]);
                }
                rname = asked_member_once(asked, &nasked, ARR_SIZE(asked), G_GetFactionID(site), nmembers, members, sites);
                if(!G_StorageSite_GetUseAlt(site)
                && collect_group(out, sites, memo, site, nmembers, members, rname))
                    continue;
            }

            int want = G_StorageSite_Request(site, rname);
            int curr = G_StorageSite_GetCurr(site, rname);
            int have = curr + on_way;
            int shortfall = want - have;
            bool drawing = G_StorageSite_GetDraw(site, rname) > 0.0f;
            int tier;
            float key;
            if(shortfall > 0) {
                if(!worth_asking(site, rname, want, shortfall))
                    continue;
                if(G_StorageSite_GetUseAlt(site)) {
                    tier = (G_StorageSite_Builders(site) > 0) ? TIER_STARVING : TIER_BUFFERING;
                    key = 0.0f;
                }else if(lays_in(site, rname, G_District_Of(site))) {
                    /* What its district holds in all says how soon its people go without */
                    float fill = larder_fill(G_GetFactionID(site), rname, G_District_Of(site));
                    tier = (fill < LARDER_LOW) ? TIER_UPKEEP : (fill < 1.0f) ? TIER_STARVING : TIER_BUFFERING;
                    key = KEEP_MINUTES * fill;
                }else if(drawing) {
                    tier = (curr < G_StorageSite_LowMark(site, rname)) ? TIER_STARVING : TIER_BUFFERING;
                    key = G_StorageSite_MinutesOfStock(site, rname);
                }else if(hub_stock_awaited(site, rname)) {
                    tier = TIER_STARVING;
                    key = 0.0f;
                }else{
                    tier = TIER_BUFFERING;
                    key = KEEP_MINUTES * curr / (float)want;
                }
            }else if(drawing && G_StorageSite_GetCapacity(site, rname) - have >= MIN_LOAD) {
                /* Fed, a drawer is topped up toward its capacity, the emptiest
                 * first, by the load: a unit or two is not worth a trip */
                tier = TIER_TOPPING;
                shortfall = G_StorageSite_GetCapacity(site, rname) - have;
                key = G_StorageSite_MinutesOfStock(site, rname);
            }else{
                continue;
            }
            struct pending *pend = pending_touch(site, rname);
            if(!pend)
                continue;
            float waited_s = (s_tick - pend->since_tick) * TICK_MS / 1000.0f;

            tier = request_tier_for(site, rname, priority, tier, waited_s, pend, shortfall);
            pend->tier = tier;

            vec_request_push(out, (struct job_request){
                .site = site,
                .rname = rname,
                .shortfall = shortfall,
                .tier = tier,
                .key = request_key(priority, key, waited_s),
                .held = have,
                .gather = shortfall
            });
        }
    }

    spare_release();
    STFREE(stale);
    STFREE(may);

    /* Requests that are met are no longer waiting */
    for(khint_t k = kh_begin(s_pending); k != kh_end(s_pending); k++) {
        if(!kh_exist(s_pending, k) || kh_value(s_pending, k).touched)
            continue;
        struct pending *pend = &kh_value(s_pending, k);
        if(!pend->met_tick) {
            pend->met_tick = s_tick ? s_tick : 1;
        }else if(s_tick - pend->met_tick >= POSTED_LINGER_TICKS) {
            kh_del(pending, s_pending, k);
        }
    }
}

static int carrier_cell(float coord)
{
    return (int)floorf(coord / CARRIER_CELL);
}

static struct carrier_group *carrier_group_get(struct carrier_grid *grid, int faction, int home)
{
    for(int i = 0; i < grid->ngroups; i++) {
        if(grid->groups[i].faction == faction && grid->groups[i].home == home)
            return &grid->groups[i];
    }
    if(grid->ngroups == MAX_CARRIER_GROUPS)
        return NULL;
    struct carrier_group *ret = &grid->groups[grid->ngroups++];
    *ret = (struct carrier_group){
        .faction = faction,
        .home = home,
        .cx0 = INT_MAX,
        .cz0 = INT_MAX,
        .w = INT_MIN,
        .h = INT_MIN
    };
    return ret;
}

static void carrier_grid_destroy(struct carrier_grid *grid)
{
    for(int i = 0; i < grid->ngroups; i++) {
        PF_FREE(grid->groups[i].starts);
    }
    for(int i = 0; i < grid->ngoods; i++) {
        PF_FREE(grid->goods[i].max_carry);
    }
    PF_FREE(grid->order);
    PF_FREE(grid->recs);
}

/* Lays the carriers out by faction, home district and cell; false where
 * there are too many districts to, when every carrier is weighed instead */
static bool carrier_grid_build(struct carrier_grid *grid, const vec_entity_t *carriers)
{
    size_t n = vec_size(carriers);
    *grid = (struct carrier_grid){
        .nrecs = n,
        .recs = PF_MALLOC(n * sizeof(struct carrier_rec)),
        .order = PF_MALLOC(n * sizeof(int))
    };
    int *group_of = PF_MALLOC(n * sizeof(int));
    if(!grid->recs || !grid->order || !group_of)
        goto fail;

    /* The cells each group spans, kept as its corners until all are seen */
    for(int i = 0; i < n; i++) {
        uint32_t uid = vec_AT((vec_entity_t*)carriers, i);
        struct automation_state *astate = astate_get(uid);
        struct carrier_group *group = carrier_group_get(grid, G_GetFactionID(uid),
            astate ? astate->home_district : 0);
        if(!group)
            goto fail;
        float speed = 0.0f;
        Move_GetEffectiveSpeed(uid, &speed);
        grid->recs[i] = (struct carrier_rec){
            .uid = uid,
            .pos = G_Pos_GetXZ(uid),
            .speed = speed,
            .flags = G_FlagsGet(uid)
        };
        grid->max_speed = MAX(grid->max_speed, speed);
        group_of[i] = group - grid->groups;
        int cx = carrier_cell(grid->recs[i].pos.x), cz = carrier_cell(grid->recs[i].pos.z);
        group->cx0 = MIN(group->cx0, cx);
        group->cz0 = MIN(group->cz0, cz);
        group->w = MAX(group->w, cx);
        group->h = MAX(group->h, cz);
        group->count++;
    }

    int base = 0;
    for(int i = 0; i < grid->ngroups; i++) {
        struct carrier_group *group = &grid->groups[i];
        group->w = group->w - group->cx0 + 1;
        group->h = group->h - group->cz0 + 1;
        if(!(group->starts = PF_CALLOC(group->w * group->h + 1, sizeof(int))))
            goto fail;
        /* Each cell's start is its end, less one for each of its carriers laid in */
        for(int j = 0; j < n; j++) {
            if(group_of[j] != i)
                continue;
            group->starts[(carrier_cell(grid->recs[j].pos.z) - group->cz0) * group->w
                        + carrier_cell(grid->recs[j].pos.x) - group->cx0]++;
        }
        for(int c = 0; c < group->w * group->h; c++) {
            base += group->starts[c];
            group->starts[c] = base;
        }
        group->starts[group->w * group->h] = base;
        for(int j = 0; j < n; j++) {
            if(group_of[j] != i)
                continue;
            int cell = (carrier_cell(grid->recs[j].pos.z) - group->cz0) * group->w
                     + carrier_cell(grid->recs[j].pos.x) - group->cx0;
            grid->order[--group->starts[cell]] = j;
        }
    }
    PF_FREE(group_of);
    return true;

fail:
    PF_FREE(group_of);
    carrier_grid_destroy(grid);
    return false;
}

/* Calls 'visit' with the group's carriers not yet taken a ring of cells at a
 * time out from the point, until it returns false at the end of a ring; it is
 * given, with each ring, the least distance from the point of any carrier on
 * it */
static void carriers_about(struct carrier_grid *grid, const struct carrier_group *group, vec2_t at,
                           bool (*visit)(struct carrier_grid *grid, int rec, float nearest, void *arg), void *arg)
{
    int px = carrier_cell(at.x) - group->cx0, pz = carrier_cell(at.z) - group->cz0;
    int rmax = MAX(MAX(abs(px), abs(group->w - 1 - px)), MAX(abs(pz), abs(group->h - 1 - pz)));
    for(int r = 0; r <= rmax; r++) {
        float nearest = MAX(r - 1, 0) * CARRIER_CELL;
        if(!visit(grid, -1, nearest, arg))
            return;
        for(int z = MAX(pz - r, 0); z <= MIN(pz + r, group->h - 1); z++) {
            int step = (z == pz - r || z == pz + r) ? 1 : MAX(2 * r, 1);
            for(int x = px - r; x <= px + r; x += step) {
                if(x < 0 || x >= group->w)
                    continue;
                int cell = z * group->w + x;
                for(int i = group->starts[cell]; i < group->starts[cell + 1]; i++) {
                    int rec = grid->order[i];
                    if(!grid->recs[rec].taken) {
                        visit(grid, rec, nearest, arg);
                    }
                }
            }
        }
    }
}

struct nearest_arg{
    vec2_t at;
    float  best_s;
};

static bool visit_nearest(struct carrier_grid *grid, int rec, float nearest, void *arg)
{
    struct nearest_arg *na = arg;
    if(rec == -1)
        return (nearest / grid->max_speed < na->best_s);
    const struct carrier_rec *curr = &grid->recs[rec];
    if(curr->speed > 0.0f) {
        na->best_s = MIN(na->best_s, distance(curr->pos, na->at) / curr->speed);
    }
    return true;
}

static int compare_requests(const void *a, const void *b)
{
    const struct job_request *ra = a, *rb = b;
    if(ra->tier != rb->tier) return ra->tier - rb->tier;
    if(ra->key < rb->key) return -1;
    if(ra->key > rb->key) return 1;
    if(ra->site != rb->site) return (ra->site > rb->site) - (ra->site < rb->site);
    return strcmp(ra->rname, rb->rname);
}

/* A building being built takes all but the player's reserve, and so does a
 * field being sown again, the stock a workshop works from as well
 */
static bool takes_as_site(uint32_t site)
{
    if(G_StorageSite_GetUseAlt(site))
        return true;
    return (G_FlagsGet(site) & ENTITY_FLAG_RESOURCE) && G_Resource_IsReplenishing(site);
}

static struct source_memo *source_memo_get(khash_t(source) *memo, uint32_t site, const char *rname)
{
    if(!memo)
        return NULL;
    int status;
    khiter_t k = kh_put(source, memo, pending_key(site, rname), &status);
    if(status == -1)
        return NULL;
    if(status != 0) {
        kh_value(memo, k) = (struct source_memo){ .pickups = -1 };
    }
    return &kh_value(memo, k);
}

/* What the store could give a drawer of the good, which is the same for every
 * drawer other than a building site's or a hub's laying it up for one */
static int drawer_surplus(khash_t(source) *memo, uint32_t site, const char *rname, enum ss_need need)
{
    struct source_memo *m = source_memo_get(memo, site, rname);
    if(m && m->known[need])
        return m->surplus[need];
    int ret = G_StorageSite_SurplusInNeed(site, rname, need);
    if(m) {
        m->surplus[need] = ret;
        m->known[need] = true;
    }
    return ret;
}

static int pickups_pending(khash_t(source) *memo, uint32_t site, const char *rname)
{
    struct source_memo *m = source_memo_get(memo, site, rname);
    if(m && m->pickups >= 0)
        return m->pickups;
    int ret = pool_pickups_pending(site, rname);
    if(m) {
        m->pickups = ret;
    }
    return ret;
}

static int source_surplus(uint32_t site, const char *rname, uint32_t dest)
{
    if(hub_stock_wait(dest, rname) != SITE_WAIT_NONE)
        return G_StorageSite_SurplusForSite(site, rname, dest) - G_Automation_UpkeepShort(G_GetFactionID(site), rname);
    if(!takes_as_site(dest)) {
        enum ss_need need = G_StorageSite_Need(dest, rname);
        if(need != SS_NEED_NONE)
            return G_StorageSite_SurplusInNeed(site, rname, need);
        return G_StorageSite_Surplus(site, rname);
    }
    int short_of = G_Automation_UpkeepShort(G_GetFactionID(site), rname);
    if(G_StorageSite_GetUseAlt(dest))
        return G_StorageSite_SurplusForSite(site, rname, dest) - short_of;
    return G_StorageSite_SurplusForSowing(site, rname) - short_of;
}

static struct source_want source_want(uint32_t dest, const char *rname, bool topping)
{
    struct source_want ret = (struct source_want){ .chip = G_StorageSite_GetChip(dest, rname) };
    if(hub_stock_wait(dest, rname) != SITE_WAIT_NONE || G_StorageSite_GetUseAlt(dest)) {
        ret.kind = WANT_SITE;
        ret.district = G_District_Of(dest);
    }else if(takes_as_site(dest)) {
        ret.kind = WANT_SOWING;
    }else if(lays_in(dest, rname, G_District_Of(dest))) {
        ret.kind = WANT_LARDER;
        ret.district = G_District_Of(dest);
    }else{
        ret.kind = WANT_DRAWER;
        ret.need = G_StorageSite_Need(dest, rname);
        ret.topping = topping && ret.need == SS_NEED_NONE;
    }
    return ret;
}

static bool same_want(const struct source_want *a, const struct source_want *b)
{
    return a->kind == b->kind && a->need == b->need && a->topping == b->topping && a->district == b->district;
}

/* What the site could give toward the want of the store 'dest', less the
 * pickups pending there, or 0; the store's own pool is left to the caller */
static int source_spare(const struct source_want *want, uint32_t site, const char *rname, int faction,
                        uint32_t dest, khash_t(source) *memo)
{
    if(G_EntityIsZombie(site) || !is_representative(site))
        return 0;
    if(G_GetFactionID(site) != faction)
        return 0;
    /* Relays pass goods on to the sites that want them, never to each other;
     * an exporter passes them on to relays too, but takes from none */
    enum ss_chip chip = G_StorageSite_GetChip(site, rname);
    bool relaying = (want->chip == SS_CHIP_RELAY || want->chip == SS_CHIP_EXPORT);
    if(relaying && chip == SS_CHIP_RELAY)
        return 0;
    if(want->chip == SS_CHIP_EXPORT && chip == SS_CHIP_EXPORT)
        return 0;
    /* Filling one workshop up out of what another works from only moves it about */
    if(want->topping && G_StorageSite_GetDraw(site, rname) > 0.0f)
        return 0;
    /* Counting the pickups pending walks every carrier, so it is left for
     * the sites with something to spare */
    int from = (want->kind == WANT_LARDER) ? G_District_Of(site) : 0;
    bool drawer = (want->kind == WANT_DRAWER || want->kind == WANT_LARDER);
    bool hub = from && from != want->district && lays_in(site, rname, from)
            && larder_fill(faction, rname, want->district) < LARDER_LOW;
    int surplus = hub ? G_StorageSite_GetCurr(site, rname) - G_StorageSite_GetDesired(site, rname)
                : drawer ? drawer_surplus(memo, site, rname, want->need)
                : source_surplus(site, rname, dest);
    if(surplus <= 0)
        return 0;
    surplus -= pickups_pending(memo, site, rname);
    if(want->kind == WANT_LARDER && surplus > 0) {
        /* The people eat from any store of their district: carrying between
         * them adds nothing, but makes room where the good is made */
        if(from == want->district)
            return (G_StorageSite_GetCurr(site, rname) * 2 >= G_StorageSite_GetCapacity(site, rname)) ? surplus : 0;
        if(from) {
            surplus = MIN(surplus, larder_spare(faction, rname, from, want->district));
        }
    }
    return MAX(surplus, 0);
}

static void collect_sources(vec_source_t *out, const vec_entity_t *sites, const char *rname, 
                            int faction, uint32_t exclude, bool topping, khash_t(source) *memo)
{
    struct source_want want = source_want(exclude, rname, topping);
    for(int i = 0; i < vec_size(sites); i++) {
        uint32_t site = vec_AT(sites, i);
        /* A pool holds its goods in common: nothing is carried within it */
        if(site == exclude || pool_representative(site) == pool_representative(exclude))
            continue;
        int surplus = source_spare(&want, site, rname, faction, exclude, memo);
        if(surplus > 0) {
            vec_source_push(out, (struct job_source){ .site = site, .surplus = surplus });
        }
    }
}

/* The sites that hold any of a good, in the order of 'sites', looked over
 * once for each good of a pass: only they can spare any */
struct good_holders{
    const char  *rname;
    vec_entity_t sites;
};

static const vec_entity_t *holders_of(struct good_holders *holders, size_t *inout_n, size_t cap,
                                      const vec_entity_t *sites, const char *rname)
{
    for(size_t i = 0; i < *inout_n; i++) {
        if(!strcmp(holders[i].rname, rname))
            return &holders[i].sites;
    }
    if(*inout_n == cap)
        return sites;
    struct good_holders *ret = &holders[(*inout_n)++];
    ret->rname = rname;
    vec_entity_init(&ret->sites);
    for(int i = 0; i < vec_size(sites); i++) {
        uint32_t site = vec_AT(sites, i);
        if(!G_EntityIsZombie(site) && G_StorageSite_GetCurr(site, rname) > 0) {
            vec_entity_push(&ret->sites, site);
        }
    }
    return &ret->sites;
}

/* Why no site can give a request any of its good: there is none outside the
 * buildings being built, all there is is set aside, or all that is spare is
 * already promised to carriers */
static enum request_status no_source_reason(const vec_entity_t *sites, const struct job_request *req)
{
    int faction = G_GetFactionID(req->site);
    int held = 0, spare = 0;
    for(int i = 0; i < vec_size(sites); i++) {
        uint32_t site = vec_AT(sites, i);
        if(G_EntityIsZombie(site) || !is_representative(site) || site == req->site)
            continue;
        if(G_GetFactionID(site) != faction || G_StorageSite_GetUseAlt(site))
            continue;
        held += G_StorageSite_GetCurr(site, req->rname);
        spare += source_surplus(site, req->rname, req->site);
    }
    if(held == 0)
        return REQUEST_NO_SOURCE;
    return (spare > 0) ? REQUEST_PROMISED : REQUEST_KEPT;
}

/* Whether goods made at the site could be brought to the request: not to one
 * no carrier can get to, nor to one cut off from all but its own district */
static bool could_serve(uint32_t site, const struct job_request *req)
{
    struct pending *pend = pending_get(req->site, req->rname, false);
    switch(pend ? pend->reason : REQUEST_OK) {
    case REQUEST_UNREACHABLE:   return false;
    case REQUEST_NOT_CONNECTED: return G_District_Of(site) == G_District_Of(req->site);
    default:                    return true;
    }
}

static bool carrier_can_take(uint32_t carrier, const char *rname)
{
    if(G_Harvester_GetMaxCarry(carrier, rname) == 0)
        return false;
    if(G_Harvester_GetDoNotTransport(carrier, rname))
        return false;
    return true;
}

static void note_blocked(const struct job_request *req, enum request_status reason)
{
    struct pending *pend = pending_get(req->site, req->rname, false);
    if(!pend)
        return;
    if((s_tick - pend->since_tick) * TICK_MS < BLOCKED_AFTER_MS)
        return;
    bool changed = (pend->reason != reason);
    pend->reason = reason;
    if(changed) {
        E_Global_Notify(EVENT_REQUEST_BLOCKED, (void*)(uintptr_t)req->site, ES_ENGINE);
    }
}

/* The load a haul this long is worth, any at all once the request has waited long enough */
static int min_load_for(float travel, int max_carry, int shortfall, float waited_s)
{
    float fullness = MIN(travel / FULL_LOAD_TRAVEL, 1.0f);
    int want = MAX(MIN_LOAD, (int)(max_carry * fullness));
    float patience = MIN_LOAD_WAIT_S * (1.0f + fullness);
    if(waited_s >= patience)
        want = 1;
    return MIN(want, shortfall);
}

/* On a haul this long, the room a drawer has for the good once the loads on
 * their way to it are in, which a carrier fills rather than bringing the few
 * units it is short of; 0 for a near haul or a site that does not draw it */
static int long_haul_room(const struct job_request *req, float travel)
{
    if(req->tier >= TIER_TOPPING || travel < FULL_LOAD_TRAVEL)
        return 0;
    if(G_StorageSite_GetUseAlt(req->site) || G_StorageSite_GetDraw(req->site, req->rname) <= 0.0f)
        return 0;
    int have = G_StorageSite_GetCurr(req->site, req->rname) + pool_en_route(req->site, req->rname);
    return MAX(G_StorageSite_GetCapacity(req->site, req->rname) - have, 0);
}

/* What the faction's requests for the good after this one are still short
 * of, which a load beyond this one's shortfall leaves to them */
static int asked_after(const vec_request_t *requests, int idx)
{
    const struct job_request *req = &vec_AT(requests, idx);
    int faction = G_GetFactionID(req->site);
    int ret = 0;
    for(int i = idx + 1; i < vec_size(requests); i++) {
        const struct job_request *other = &vec_AT(requests, i);
        if(other->tier >= TIER_TOPPING || other->shortfall <= 0)
            continue;
        if(strcmp(other->rname, req->rname) || G_GetFactionID(other->site) != faction)
            continue;
        ret += other->shortfall;
    }
    return ret;
}

/* A node of a good, and where it stands */
struct node_at{
    uint32_t uid;
    vec2_t   pos;
};

/* The nodes of the good a search of the grid would find, wherever they stand,
 * where there are no more than 'maxout' of them: a search for them about a
 * point then looks them over alone, not every unit about it
 */
static bool nodes_listed(const char *rname, size_t maxout, struct node_at out[], size_t *out_n)
{
    vec_entity_t all;
    vec_entity_init(&all);
    G_Resource_GetAllNamed(rname, &all);
    bool ret = true;
    size_t n = 0;
    for(int i = 0; i < vec_size(&all); i++) {
        uint32_t uid = vec_AT(&all, i);
        if(!node_of_good(uid, (void*)rname) || (G_FlagsGet(uid) & ENTITY_FLAG_GARRISONED))
            continue;
        if(n == maxout) {
            ret = false;
            break;
        }
        out[n++] = (struct node_at){ .uid = uid, .pos = G_Pos_GetXZ(uid) };
    }
    vec_entity_destroy(&all);
    *out_n = n;
    return ret;
}

static size_t nodes_in_circle(const struct node_at nodes[], size_t nnodes, vec2_t centre, float range,
                              size_t maxout, uint32_t out[])
{
    size_t ret = 0;
    for(size_t i = 0; i < nnodes && ret < maxout; i++) {
        if(G_Pos_InCircle(nodes[i].pos, centre, range)) {
            out[ret++] = nodes[i].uid;
        }
    }
    return ret;
}

/* Whether a node of the good lies within the gatherers' reach of the site, on its island */
static bool gatherable_near_now(uint32_t site, const char *rname)
{
    uint32_t nodes[256];
    struct node_at listed[ARR_SIZE(nodes)];
    size_t nlisted;
    vec2_t pos = G_Pos_GetXZ(site);
    float reach = option(G_GetFactionID(site), OPT_REACH);
    size_t nnodes = nodes_listed(rname, ARR_SIZE(listed), listed, &nlisted)
        ? nodes_in_circle(listed, nlisted, pos, reach, ARR_SIZE(nodes), nodes)
        : G_Pos_EntsInCircleWithPred(pos, reach, nodes, ARR_SIZE(nodes), node_of_good, (void*)rname);
    const struct map *map = G_GetPrevTickMap();
    for(int i = 0; i < nnodes; i++) {
        if(M_NavLocationsReachable(map, NAV_LAYER_GROUND_1X1, pos, G_Pos_GetXZ(nodes[i])))
            return true;
    }
    return false;
}

/* The same as last looked for, held two seconds or so: nodes come and go by
 * the minute, and every request left waiting asks at every judging pass */
static bool gatherable_near(uint32_t site, const char *rname)
{
    uint32_t h = site * 2654435761u;
    for(const char *c = rname; *c; c++) {
        h = (h ^ (uint8_t)*c) * 16777619u;
    }
    struct near_memo *m = &s_near_memo[h % ARR_SIZE(s_near_memo)];
    uint32_t held = NEAR_MEMO_TICKS + site % NEAR_MEMO_TICKS;
    if(m->used && m->site == site && s_tick - m->tick < held && !strcmp(m->rname, rname))
        return m->near;
    m->site = site;
    pf_strlcpy(m->rname, rname, sizeof(m->rname));
    m->tick = s_tick;
    m->used = true;
    m->near = gatherable_near_now(site, rname);
    return m->near;
}

/* Each faction's carts, with when and where each comes free of what it is doing */
static bool is_cart(uint32_t uid, const struct automation_state *astate)
{
    if(!astate->automatic_transport)
        return false;
    uint32_t flags = G_FlagsGet(uid);
    return (flags & ENTITY_FLAG_HARVESTER) && !(flags & (ENTITY_FLAG_BUILDER | ENTITY_FLAG_ZOMBIE));
}

static void cart_list(uint32_t uid, struct automation_state *astate)
{
    if(astate->cart_listed || !is_cart(uid, astate))
        return;
    astate->cart_listed = true;
    vec_entity_push(&s_cart_listed, uid);
}

static int compare_slots(const void *a, const void *b)
{
    khiter_t ka = *(const khiter_t*)a, kb = *(const khiter_t*)b;
    return (ka > kb) - (ka < kb);
}

/* The carts' slots in the state table, in the order a walk over it meets them */
static size_t cart_slots(khiter_t *out)
{
    size_t ret = 0;
    for(int i = 0; i < vec_size(&s_cart_listed); i++) {
        uint32_t uid = vec_AT(&s_cart_listed, i);
        khiter_t k = kh_get(state, s_entity_state_table, uid);
        if(k == kh_end(s_entity_state_table))
            continue;
        struct automation_state *astate = &kh_value(s_entity_state_table, k);
        if(!is_cart(uid, astate)) {
            astate->cart_listed = false;
            continue;
        }
        s_cart_listed.array[ret] = uid;
        out[ret++] = k;
    }
    s_cart_listed.size = ret;
    qsort(out, ret, sizeof(khiter_t), compare_slots);
    return ret;
}

static void fleets_build(void)
{
    memset(s_fleets, 0, sizeof(s_fleets));
    counts_update();
    khiter_t *slots = PF_MALLOC(MAX(vec_size(&s_cart_listed), 1) * sizeof(khiter_t));
    if(!slots)
        return;
    size_t nslots = cart_slots(slots);
    for(size_t i = 0; i < nslots; i++) {
        uint32_t uid = kh_key(s_entity_state_table, slots[i]);
        struct automation_state *astate = &kh_value(s_entity_state_table, slots[i]);
        int faction = G_GetFactionID(uid);
        if(faction < 0 || faction >= MAX_FACTIONS || s_fleets[faction].ncarts == MAX_FLEET_CARTS)
            continue;
        float speed = 0.0f;
        if(!Move_GetEffectiveSpeed(uid, &speed) || speed <= 0.0f)
            continue;

        vec2_t pos = G_Pos_GetXZ(uid);
        float walk = 0.0f;
        uint32_t src = NULL_UID, dest = NULL_UID;
        const char *rname = NULL;
        int state = 0;
        bool job = G_Harvester_JobInfo(uid, &src, &dest, &rname, &state) && G_EntityExists(dest)
                && (G_FlagsGet(dest) & ENTITY_FLAG_STORAGE_SITE);
        if(job) {
            vec2_t end = G_Pos_GetXZ(dest);
            if(!G_Harvester_GetCurrTotalCarry(uid) && G_EntityExists(src)) {
                vec2_t via = G_Pos_GetXZ(src);
                walk = distance(pos, via) + distance(via, end);
            }else{
                walk = distance(pos, end);
            }
            pos = end;
        }
        s_fleets[faction].carts[s_fleets[faction].ncarts++] = (struct fleet_cart){
            .uid = uid,
            .speed = speed,
            .free_s = walk / speed,
            .pos = pos,
            .waiting = !job && waiting_carrier(uid, astate),
        };
    }
    PF_FREE(slots);
}

/* Whether the carrier can get to the store's building, as read before in
 * the tick while nothing has moved and the harvesters' reads stand */
static bool can_reach(uint32_t carrier, uint32_t site)
{
    if(!s_reach_reads)
        return G_Harvester_CanReachSite(carrier, site);
    uint64_t pos_gen = G_Pos_Gen(), clears = G_Harvester_ReachMemoClears();
    if(s_reach_tick != s_tick || s_reach_pos_gen != pos_gen || s_reach_clears != clears) {
        kh_clear(reach, s_reach_reads);
        s_reach_tick = s_tick;
        s_reach_pos_gen = pos_gen;
        s_reach_clears = clears;
    }
    int status;
    khiter_t k = kh_put(reach, s_reach_reads, ((uint64_t)carrier << 32) | site, &status);
    if(status == -1)
        return G_Harvester_CanReachSite(carrier, site);
    if(status != 0) {
        kh_value(s_reach_reads, k) = G_Harvester_CanReachSite(carrier, site);
    }
    return kh_value(s_reach_reads, k);
}

static bool cart_can_serve(const struct fleet_cart *cart, const struct job_request *req, uint32_t src,
                           int src_district, int dest_district)
{
    if(!carrier_can_take(cart->uid, req->rname))
        return false;
    struct automation_state *astate = astate_get(cart->uid);
    int home = astate ? astate->home_district : 0;
    if(home && (home != dest_district || home != src_district))
        return false;
    if(G_StorageSite_GetDoNotTake(G_FlagsGet(cart->uid), src))
        return false;
    return can_reach(cart->uid, nearest_member(src, cart->pos))
        && can_reach(cart->uid, nearest_member(req->site, G_Pos_GetXZ(src)));
}

/* How many seconds from now the request needs the goods beyond 'held': at
 * once for a building going up, when what it holds runs out for a store
 * being drawn from, and never for one only laying up stock */
static float need_by_s(const struct job_request *req, int held)
{
    if(G_StorageSite_GetUseAlt(req->site) || hub_stock_awaited(req->site, req->rname))
        return 0.0f;
    float per_min = G_StorageSite_GetDraw(req->site, req->rname);
    if(per_min <= 0.0f)
        return INFINITY;
    return held * 60.0f / per_min;
}

/* The cart has a load between districts it would be given: it is kept from the
 * hauls within one for a while */
static void note_far_haul(uint32_t cart)
{
    struct automation_state *astate = astate_get(cart);
    if(astate) {
        astate->far_tick = s_tick;
    }
    int faction = G_GetFactionID(cart);
    if(faction >= 0 && faction < MAX_FACTIONS) {
        s_far_tick[faction] = s_tick;
    }
}

/* Whether a cart of no district may take a haul within one: any, while its
 * faction has none between districts; else one near it and worth a cart, and
 * only with no haul between districts for it to take */
static bool cart_spared_for_local(const struct automation_state *cstate, int faction, float travel,
                                  int load, int max_carry)
{
    if(!s_far_tick[faction] || s_tick - s_far_tick[faction] >= FAR_WORK_TICKS)
        return true;
    if(cstate && cstate->far_tick && s_tick - cstate->far_tick < FAR_HOLD_TICKS)
        return false;
    if(travel > option(faction, OPT_CART_LOCAL_LEASH))
        return false;
    return load >= (max_carry + 1) / 2;
}

/* Whether a building site may draw on other districts: at once where its own
 * lays nothing up for it, else only after waiting on its own for a while */
static bool site_draws_far(uint32_t site, const char *rname)
{
    int district = G_District_Of(site);
    if(!district)
        return true;
    /* With no carts to bring it to the hub by the load, staging it there only adds a carry */
    int faction = G_GetFactionID(site);
    if(faction >= 0 && faction < MAX_FACTIONS && s_fleets[faction].ncarts == 0)
        return true;
    uint32_t hub = G_Cluster_Anchor(district);
    if(hub == NULL_UID || !G_EntityExists(hub) || !(G_FlagsGet(hub) & ENTITY_FLAG_STORAGE_SITE))
        return true;
    if(G_StorageSite_GetLaidUp(hub, rname) <= 0)
        return true;
    struct pending *pend = pending_get(pool_representative(site), rname, false);
    if(!pend)
        return false;
    float waited_s = (s_tick - pend->since_tick) * TICK_MS / 1000.0f;
    return waited_s >= option(G_GetFactionID(site), OPT_SITE_FAR_AFTER_S);
}

size_t G_Automation_SiteNeeds(int faction, size_t maxout, struct site_need *out)
{
    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);

    size_t ret = 0;
    for(int i = 0; i < vec_size(&sites); i++) {
        uint32_t site = vec_AT(&sites, i);
        if(G_EntityIsZombie(site) || G_GetFactionID(site) != faction || !G_StorageSite_GetUseAlt(site))
            continue;
        int district = G_District_Of(site);
        const char *names[MAX_RESOURCES];
        size_t nnames = G_StorageSite_GetStorableResources(site, ARR_SIZE(names), names);
        for(size_t j = 0; j < nnames; j++) {
            int lacks = G_StorageSite_Request(site, names[j]) - G_StorageSite_GetCurr(site, names[j])
                      - G_Harvester_EnRoute(site, names[j]);
            if(lacks <= 0)
                continue;
            size_t k = 0;
            while(k < ret && (out[k].district != district || out[k].rname != names[j])) {
                k++;
            }
            if(k == ret) {
                if(ret == maxout)
                    continue;
                out[ret++] = (struct site_need){district, names[j], 0};
            }
            out[k].amount += lacks;
        }
    }
    vec_entity_destroy(&sites);
    return ret;
}

bool G_Automation_HubStockAwaited(uint32_t site, const char *rname)
{
    return hub_stock_wait(site, rname) != SITE_WAIT_NONE;
}

bool G_Automation_SiteDrawsFar(uint32_t site, const char *rname)
{
    return site_draws_far(site, rname);
}

static void drop_far_sources(vec_source_t *sources, int district)
{
    for(int i = vec_size(sources) - 1; i >= 0; i--) {
        if(G_District_Of(vec_AT(sources, i).site) != district) {
            vec_source_del(sources, i);
        }
    }
}

/* Lays what the request wants from other districts, as far as they can spare
 * it, on the carts: each load, nearest source first, goes to the cart that
 * can deliver it soonest, and that cart is then taken up until it has */
static void plan_carts(struct cart_fleet *fleet, const struct job_request *req, const vec_source_t *sources,
                       int dest_district, float waited_s, struct carry_plan *out)
{
    out->valid = true;
    out->nloads = 0;
    out->unplanned = 0;
    out->unplanned_district = 0;

    vec2_t dest_pos = G_Pos_GetXZ(req->site);
    int left = req->shortfall;
    uint32_t sites[MAX_PLAN_SOURCES];
    int spare[MAX_PLAN_SOURCES];
    int nsites = 0;
    for(int i = 0; i < vec_size(sources); i++) {
        const struct job_source *src = &vec_AT((vec_source_t*)sources, i);
        if(G_District_Of(src->site) == dest_district) {
            left -= src->surplus;
        }else if(nsites < MAX_PLAN_SOURCES) {
            sites[nsites] = src->site;
            spare[nsites++] = src->surplus;
        }
    }

    int held = req->held + (req->shortfall - MAX(left, 0));
    /* Each cart's load of the good, -1 until read, and whether it was found to
     * serve the source from where it stands, until it is laid a load */
    int max_carry[MAX_FLEET_CARTS];
    bool refused[MAX_FLEET_CARTS], serves[MAX_FLEET_CARTS];
    for(int c = 0; c < fleet->ncarts; c++) {
        max_carry[c] = -1;
    }
    int last_source = -1;
    while(left > 0 && out->nloads < MAX_PLAN_LOADS) {

        int source = -1;
        float nearest = INFINITY;
        for(int i = 0; i < nsites; i++) {
            float d = distance(G_Pos_GetXZ(sites[i]), dest_pos);
            if(spare[i] > 0 && d < nearest) {
                nearest = d;
                source = i;
            }
        }
        if(source == -1)
            break;
        vec2_t spos = G_Pos_GetXZ(sites[source]);
        int src_district = G_District_Of(sites[source]);
        if(source != last_source) {
            memset(refused, 0, sizeof(refused));
            memset(serves, 0, sizeof(serves));
            last_source = source;
        }

        int best = -1;
        float best_eta = INFINITY;
        for(int c = 0; c < fleet->ncarts; c++) {
            const struct fleet_cart *cart = &fleet->carts[c];
            if(refused[c])
                continue;
            if(max_carry[c] == -1) {
                max_carry[c] = G_Harvester_GetMaxCarry(cart->uid, req->rname);
            }
            if(max_carry[c] <= 0)
                continue;
            float eta = cart->free_s + (distance(cart->pos, spos) + distance(spos, dest_pos)) / cart->speed;
            if(eta >= best_eta)
                continue;
            if(!serves[c] && !cart_can_serve(cart, req, sites[source], src_district, dest_district)) {
                refused[c] = true;
                continue;
            }
            serves[c] = true;
            best = c;
            best_eta = eta;
        }
        if(best == -1) {
            out->unplanned_district = src_district;
            break;
        }

        struct fleet_cart *cart = &fleet->carts[best];
        int amount = MIN(left, MIN(spare[source], max_carry[best]));
        float travel = distance(cart->pos, spos) + distance(spos, dest_pos);
        if(spare[source] >= min_load_for(travel, max_carry[best], left, waited_s)) {
            note_far_haul(cart->uid);
        }
        out->loads[out->nloads++] = (struct plan_load){
            .cart = best,
            .src_district = src_district,
            .amount = amount,
            .eta = best_eta,
            .prev_free_s = cart->free_s,
            .prev_pos = cart->pos,
            .now = cart->waiting && cart->free_s == 0.0f,
            .late = best_eta > need_by_s(req, held),
        };
        cart->free_s = best_eta;
        cart->pos = dest_pos;
        serves[best] = false;
        held += amount;
        left -= amount;
        spare[source] -= amount;
    }

    int to_be_had = 0;
    for(int i = 0; i < nsites; i++) {
        to_be_had += spare[i];
        if(spare[i] > 0 && !out->unplanned_district) {
            out->unplanned_district = G_District_Of(sites[i]);
        }
    }
    out->unplanned = MAX(0, MIN(left, to_be_had));
}

/* The latest load the carts would bring too late that a worker delivering at 'eta' beats, or -1 */
static int plan_late_load(const struct carry_plan *plan, float eta)
{
    for(int i = plan->nloads - 1; i >= 0; i--) {
        const struct plan_load *load = &plan->loads[i];
        if(load->late && !load->now && eta * WORKER_LEAD < load->eta)
            return i;
    }
    return -1;
}

/* Whether a worker delivering at 'eta' brings what the carts cannot, or cannot in time */
static bool plan_leaves_load(const struct cart_fleet *fleet, const struct carry_plan *plan, float eta)
{
    if(fleet->ncarts == 0)
        return true;
    if(!plan->valid)
        return false;
    return plan->unplanned > 0 || plan_late_load(plan, eta) != -1;
}

/* A worker delivering at 'eta' has taken 'amount' on: the carts are let off those loads */
static void plan_take(struct cart_fleet *fleet, struct carry_plan *plan, float eta, int amount)
{
    int from_open = MIN(plan->unplanned, amount);
    plan->unplanned -= from_open;
    amount -= from_open;
    int idx;
    while(amount > 0 && (idx = plan_late_load(plan, eta)) != -1) {
        struct plan_load *load = &plan->loads[idx];
        int taken = MIN(load->amount, amount);
        load->amount -= taken;
        amount -= taken;
        if(load->amount > 0)
            break;
        if(idx == plan->nloads - 1) {
            fleet->carts[load->cart].free_s = load->prev_free_s;
            fleet->carts[load->cart].pos = load->prev_pos;
        }
        memmove(load, load + 1, (plan->nloads - idx - 1) * sizeof(struct plan_load));
        plan->nloads--;
    }
}

static struct carry_lane *lane_get(int faction, int src, int dest, const char *rname)
{
    for(size_t i = 0; i < s_nlanes_next; i++) {
        struct carry_lane *lane = &s_lanes_next[i];
        if(lane->faction == faction && lane->src_district == src && lane->dest_district == dest
        && !strcmp(lane->rname, rname))
            return lane;
    }
    if(s_nlanes_next == MAX_CARRY_LANES)
        return NULL;
    struct carry_lane *lane = &s_lanes_next[s_nlanes_next++];
    *lane = (struct carry_lane){ .faction = faction, .src_district = src, .dest_district = dest };
    pf_strlcpy(lane->rname, rname, sizeof(lane->rname));
    return lane;
}

/* Adds what the plan left of a request to its lanes */
static void lanes_note(int faction, int dest, const char *rname, const struct carry_plan *plan)
{
    for(int i = 0; i < plan->nloads; i++) {
        const struct plan_load *load = &plan->loads[i];
        struct carry_lane *lane = lane_get(faction, load->src_district, dest, rname);
        if(lane) {
            lane->by_carts += load->amount;
            lane->last_eta_s = MAX(lane->last_eta_s, load->eta);
        }
    }
    if(plan->unplanned > 0) {
        struct carry_lane *lane = lane_get(faction, plan->unplanned_district, dest, rname);
        if(lane) {
            lane->uncovered += plan->unplanned;
        }
    }
}

/* Adds the loads workers are on their way with, between districts, to their lanes */
static void lanes_note_workers(void)
{
    uint32_t uid;
    kh_foreach_key(s_entity_state_table, uid, {
        uint32_t flags = G_FlagsGet(uid);
        if(!(flags & ENTITY_FLAG_BUILDER) || !(flags & ENTITY_FLAG_HARVESTER) || (flags & ENTITY_FLAG_ZOMBIE))
            continue;
        int amount = G_Harvester_JobAmount(uid);
        if(amount <= 0)
            continue;
        uint32_t src = NULL_UID, dest = NULL_UID;
        const char *rname = NULL;
        int state = 0;
        if(!G_Harvester_JobInfo(uid, &src, &dest, &rname, &state) || !G_EntityExists(src) || !G_EntityExists(dest))
            continue;
        int from = G_District_Of(src), to = G_District_Of(dest);
        if(from == to)
            continue;
        struct carry_lane *lane = lane_get(G_GetFactionID(uid), from, to, rname);
        if(lane) {
            lane->by_workers += amount;
        }
    });
}

/* Sends a worker to gather the good at the node nearest the site, and bring
 * it there, for a request no store can serve: one idle first, else, as often
 * as its pool may lose one, the automation's gatherer of the least wanted
 * good with nothing else in hand; never one on the player's order or pinned.
 * Says why when nobody can be sent.
 */
/* The good a request is gathered as: of goods eaten in one another's stead,
 * not the one asked for but the one the draw is gathered as
 */
static const char *fed_as(const struct job_request *req, const vec_entity_t *sites)
{
    const char *members[MAX_RESOURCES];
    size_t nmembers = G_StorageSite_DrawMembers(req->site, req->rname, ARR_SIZE(members), members);
    if(nmembers <= 1)
        return req->rname;
    return gathered_member(G_GetFactionID(req->site), req->site, nmembers, members, sites);
}

/* The searches for a feeder in a pass that found nobody: within the pass only
 * those sent off are taken from the workers that could be, and so a search for
 * the same good in the same district finds nobody again
 */
struct feeder_misses{
    size_t n;
    struct{
        int         faction;
        int         district;
        const char *rname;
    }keys[MAX_FEEDER_MISSES];
};

static bool feeder_missed(const struct feeder_misses *misses, int faction, int district, const char *rname)
{
    for(size_t i = 0; i < misses->n; i++) {
        if(misses->keys[i].faction == faction && misses->keys[i].district == district
        && !strcmp(misses->keys[i].rname, rname))
            return true;
    }
    return false;
}

static void feeder_miss_note(struct feeder_misses *misses, int faction, int district, const char *rname)
{
    if(misses->n == MAX_FEEDER_MISSES)
        return;
    misses->keys[misses->n].faction = faction;
    misses->keys[misses->n].district = district;
    misses->keys[misses->n].rname = rname;
    misses->n++;
}

/* Whether the worker could be sent to gather for the search; its walk while
 * idle, which the look may end, is looked at only when 'walk' is set */
static struct feeder_look feeder_look_as(uint32_t uid, const struct automation_state *astate,
                                         const struct feeder_ask *ask, bool walk, bool *out_ended)
{
    struct feeder_look ret = {0};
    if(G_GetFactionID(uid) != ask->faction || !astate->automatic_work)
        return ret;
    if(astate->pinned[0] && !pinned_to(astate, ask->rname))
        return ret;
    if(astate->home_district && astate->home_district != ask->district)
        return ret;
    uint32_t flags = G_FlagsGet(uid);
    if(!(flags & ENTITY_FLAG_HARVESTER) || (flags & (ENTITY_FLAG_GARRISONED | ENTITY_FLAG_ZOMBIE)))
        return ret;
    if(G_Posts_Holds(uid) || G_Provision_WantsFood(uid)
    || G_Harvester_GetCurrTotalCarry(uid) > G_Harvester_GetCurrCarry(uid, ask->rname))
        return ret;
    if(G_Harvester_GetGatherSpeed(uid, ask->rname) <= 0.0f || G_Harvester_GatheringFor(uid) != NULL_UID)
        return ret;
    ret.idle = (astate->state == STATE_IDLE && G_Duty_Kind(uid) == DUTY_NONE && idle_look_as(uid, walk, out_ended));
    ret.good = G_Harvester_Gathering(uid);
    ret.spared = !ret.idle && ret.good && G_Duty_Kind(uid) == DUTY_GATHER && !G_Duty_ByPlayer(uid)
              && pool_may_reassign(uid, astate);
    ret.able = ret.idle || ret.spared;
    ret.dist = distance(G_Pos_GetXZ(uid), ask->dest);
    return ret;
}

static struct feeder_look feeder_look(uint32_t uid, const struct automation_state *astate,
                                      const struct feeder_ask *ask, bool walk)
{
    return feeder_look_as(uid, astate, ask, walk, NULL);
}

static struct feeder_base feeder_base(uint32_t uid, const struct automation_state *astate)
{
    struct feeder_base ret = (struct feeder_base){ .known = true };
    uint32_t flags = G_FlagsGet(uid);
    ret.free = astate->automatic_work && (flags & ENTITY_FLAG_HARVESTER)
            && !(flags & (ENTITY_FLAG_GARRISONED | ENTITY_FLAG_ZOMBIE))
            && !G_Posts_Holds(uid) && !G_Provision_WantsFood(uid) && G_Harvester_GatheringFor(uid) == NULL_UID;
    if(!ret.free)
        return ret;
    ret.idle = (astate->state == STATE_IDLE && G_Duty_Kind(uid) == DUTY_NONE && idle_look(uid, false));
    ret.good = G_Harvester_Gathering(uid);
    ret.gathering = ret.good && G_Duty_Kind(uid) == DUTY_GATHER && !G_Duty_ByPlayer(uid);
    return ret;
}

/* What 'feeder_look' finds of a worker not walking idle, from its base */
static struct feeder_look feeder_fit(uint32_t uid, const struct automation_state *astate,
                                     const struct feeder_base *base, const struct feeder_ask *ask)
{
    struct feeder_look ret = {0};
    if(!base->free || !(base->idle || base->gathering))
        return ret;
    if(G_GetFactionID(uid) != ask->faction)
        return ret;
    if(astate->pinned[0] && !pinned_to(astate, ask->rname))
        return ret;
    if(astate->home_district && astate->home_district != ask->district)
        return ret;
    if(G_Harvester_GetCurrTotalCarry(uid) > G_Harvester_GetCurrCarry(uid, ask->rname))
        return ret;
    if(G_Harvester_GetGatherSpeed(uid, ask->rname) <= 0.0f)
        return ret;
    ret.idle = base->idle;
    ret.good = base->good;
    ret.spared = !ret.idle && base->gathering && pool_may_reassign(uid, astate);
    ret.able = ret.idle || ret.spared;
    ret.dist = distance(G_Pos_GetXZ(uid), ask->dest);
    return ret;
}

/* A worker walking idle is looked at in the search itself */
static void feeder_base_range(int begin, int end, void *arg)
{
    for(int k = begin; k <= end; k++) {
        if(!kh_exist(s_entity_state_table, k))
            continue;
        const struct automation_state *astate = &kh_value(s_entity_state_table, k);
        s_feeder_bases[k] = astate->idle_walk ? (struct feeder_base){0}
                          : feeder_base(kh_key(s_entity_state_table, k), astate);
    }
}

static void feeder_fit_range(int begin, int end, void *arg)
{
    const struct feeder_ask *ask = arg;
    for(int i = begin; i <= end; i++) {
        khint_t k = s_feeder_slots[i];
        uint32_t uid = kh_key(s_entity_state_table, k);
        const struct automation_state *astate = &kh_value(s_entity_state_table, k);
        if(s_feeder_bases[k].known) {
            s_feeder_fits[i] = feeder_fit(uid, astate, &s_feeder_bases[k], ask);
        }else if(astate->idle_walk) {
            bool ended = false;
            s_feeder_fits[i] = feeder_look_as(uid, astate, ask, true, &ended);
            s_feeder_fits[i].walk_ended = ended;
        }
    }
}

static bool feeder_bases_reserve(size_t n)
{
    if(n <= s_feeder_bases_cap)
        return true;
    struct feeder_base *bases = PF_REALLOC(s_feeder_bases, n * sizeof(struct feeder_base));
    if(!bases)
        return false;
    s_feeder_bases = bases;
    khint_t *slots = PF_REALLOC(s_feeder_slots, n * sizeof(khint_t));
    if(!slots)
        return false;
    s_feeder_slots = slots;
    struct feeder_look *fits = PF_REALLOC(s_feeder_fits, n * sizeof(struct feeder_look));
    if(!fits)
        return false;
    s_feeder_fits = fits;
    s_feeder_bases_cap = n;
    return true;
}

/* The bases of the workers in the state table's slots, looked at afresh
 * after anybody was sent anywhere, and the slots a search looks at; false
 * where there is no room for them */
static bool feeder_bases_get(size_t nslots)
{
    if(!feeder_bases_reserve(nslots))
        return false;
    if(s_feeder_bases_valid && s_feeder_bases_slots == nslots)
        return true;
    Sched_ParallelFor(feeder_base_range, NULL, nslots, IDLE_LOOK_CHUNK);
    s_nfeeder_slots = 0;
    for(khint_t k = kh_begin(s_entity_state_table); k != nslots; k++) {
        if(!kh_exist(s_entity_state_table, k))
            continue;
        const struct feeder_base *base = &s_feeder_bases[k];
        if(!base->known || (base->free && (base->idle || base->gathering))) {
            s_feeder_slots[s_nfeeder_slots++] = k;
        }
    }
    s_feeder_bases_valid = true;
    s_feeder_bases_slots = nslots;
    return true;
}

static void feeder_bases_forget(void)
{
    s_feeder_bases_valid = false;
}

/* The idle first, then the one whose good is least wanted, then the nearest */
static void feeder_consider(struct feeder_pick *pick, int faction, khint_t slot, const struct feeder_look *look)
{
    if(!look->able)
        return;
    if(!look->idle && !pick->snap) {
        pick->snap = snapshot_get();
    }
    struct good_demand *demand = look->idle ? NULL : demand_get(pick->snap, faction, look->good);
    float need = demand ? demand->need / (1.0f + demand->workers) : 0.0f;
    bool better = (pick->uid == NULL_UID) || (look->idle != pick->idle ? look->idle
                : (need != pick->need) ? need < pick->need
                : (look->dist != pick->dist) ? look->dist < pick->dist
                : kh_key(s_entity_state_table, slot) < pick->uid);
    if(better) {
        pick->uid = kh_key(s_entity_state_table, slot);
        pick->slot = slot;
        pick->idle = look->idle;
        pick->need = need;
        pick->dist = look->dist;
    }
}

static enum request_status send_feeder(const struct job_request *req, const char *rname,
                                       struct feeder_misses *misses)
{
    int faction = G_GetFactionID(req->site);
    int district = G_District_Of(req->site);
    if(good_weight(faction, district, rname) <= 0.0f)
        return REQUEST_NO_CARRIER;
    if(feeder_missed(misses, faction, district, rname))
        return REQUEST_NO_CARRIER;
    struct feeder_ask ask = (struct feeder_ask){
        .faction = faction,
        .district = district,
        .rname = rname,
        .dest = G_Pos_GetXZ(req->site)
    };
    struct feeder_pick pick = (struct feeder_pick){ .uid = NULL_UID };
    size_t nslots = kh_end(s_entity_state_table);
    bool based = feeder_bases_get(nslots);
    if(based) {
        Sched_ParallelFor(feeder_fit_range, &ask, s_nfeeder_slots, IDLE_LOOK_CHUNK);
        for(size_t i = 0; i < s_nfeeder_slots; i++) {
            khint_t k = s_feeder_slots[i];
            uint32_t uid = kh_key(s_entity_state_table, k);
            struct automation_state *curr = &kh_value(s_entity_state_table, k);
            struct feeder_look look;
            if(s_feeder_bases[k].known) {
                look = s_feeder_fits[i];
            }else if(curr->idle_walk) {
                look = s_feeder_fits[i];
                if(look.walk_ended) {
                    curr->idle_walk = false;
                }
            }else{
                /* One whose walk ended, or that was tried, in an earlier search of the pass */
                s_feeder_bases[k] = feeder_base(uid, curr);
                look = feeder_fit(uid, curr, &s_feeder_bases[k], &ask);
            }
            feeder_consider(&pick, faction, k, &look);
        }
    }else{
        for(khint_t k = kh_begin(s_entity_state_table); k != kh_end(s_entity_state_table); k++) {
            if(!kh_exist(s_entity_state_table, k))
                continue;
            struct feeder_look look = feeder_look(kh_key(s_entity_state_table, k), &kh_value(s_entity_state_table, k),
                &ask, true);
            feeder_consider(&pick, faction, k, &look);
        }
    }
    uint32_t best = pick.uid;
    struct automation_state *astate;

    if(best == NULL_UID) {
        feeder_miss_note(misses, faction, district, rname);
        return REQUEST_NO_CARRIER;
    }
    astate = astate_get(best);
    G_Duty_TagNext(best, by_of(astate));
    if(!G_Harvester_GatherGoodFor(best, req->site, rname)) {
        /* Of the workers, only the one tried may have changed */
        if(based) {
            s_feeder_bases[pick.slot].known = false;
        }
        return REQUEST_UNREACHABLE;
    }
    feeder_bases_forget();
    wake_for_work(best);
    if(!pick.idle) {
        note_reassigned(best, astate);
    }
    pf_strlcpy(astate->working, rname, sizeof(astate->working));
    trace_note(best, "carry", "taken", "request", rname, req->site);
    return REQUEST_OK;
}

/* What a pass over the requests works from: the requests in the order they
 * are served, the realm's stores, and the carts' plan as it stands
 */
struct carry_pass{
    vec_request_t      *requests;
    /* The waiting carriers by where they stand, where there are many */
    struct carrier_grid *grid;
    vec_entity_t        sites;
    vec_source_t        sources;
    struct good_holders holders[MAX_RESOURCES];
    size_t              nholders;
    struct cart_fleet  *fleets;
    /* What the stores could give and the pickups pending, until a load is given out */
    khash_t(source)    *memo;
    struct shared_sources shared[MAX_SHARED_SOURCES];
    size_t              nshared;
    int                 njobs;
    struct feeder_misses misses;
};

static void pass_init(struct carry_pass *pass, vec_request_t *requests, struct cart_fleet *fleets)
{
    pass->requests = requests;
    pass->grid = NULL;
    pass->memo = kh_init(source);
    vec_entity_init(&pass->sites);
    G_StorageSite_GetAll(&pass->sites);
    vec_source_init(&pass->sources);
    pass->nholders = 0;
    pass->nshared = 0;
    feeder_bases_forget();
    pass->fleets = fleets;
    pass->njobs = 0;
    pass->misses.n = 0;
    larders_forget();
}

static void pass_forget_shared(struct carry_pass *pass)
{
    for(size_t i = 0; i < pass->nshared; i++) {
        vec_source_destroy(&pass->shared[i].sources);
        vec_entity_destroy(&pass->shared[i].pools);
    }
    pass->nshared = 0;
}


/* What was read of the stores and the workers is read afresh once a load is given out */
static void pass_forget_sources(struct carry_pass *pass)
{
    if(pass->memo) {
        kh_clear(source, pass->memo);
    }
    pass_forget_shared(pass);
    feeder_bases_forget();
    larders_forget();
}

static void pass_destroy(struct carry_pass *pass)
{
    if(pass->memo) {
        kh_destroy(source, pass->memo);
    }
    pass_forget_shared(pass);
    for(size_t i = 0; i < pass->nholders; i++) {
        vec_entity_destroy(&pass->holders[i].sites);
    }
    vec_source_destroy(&pass->sources);
    vec_entity_destroy(&pass->sites);
}

/* Relays and exporters each leave out some of the sources: the stores of a
 * chip class weigh the same ones */
static int chip_class(enum ss_chip chip)
{
    switch(chip) {
    case SS_CHIP_RELAY:  return 1;
    case SS_CHIP_EXPORT: return 2;
    default:             return 0;
    }
}

static struct shared_sources *shared_sources_get(struct carry_pass *pass, const vec_entity_t *holders,
                                                 const struct job_request *req, int faction,
                                                 const struct source_want *want)
{
    int cls = chip_class(want->chip);
    for(size_t i = 0; i < pass->nshared; i++) {
        struct shared_sources *curr = &pass->shared[i];
        if((curr->rname == req->rname || !strcmp(curr->rname, req->rname)) && curr->faction == faction
        && same_want(&curr->want, want) && curr->chip_class == cls)
            return curr;
    }
    if(!pass->memo || pass->nshared == MAX_SHARED_SOURCES)
        return NULL;
    struct shared_sources *ret = &pass->shared[pass->nshared++];
    *ret = (struct shared_sources){
        .rname = req->rname,
        .faction = faction,
        .want = *want,
        .chip_class = cls,
        .dest = req->site
    };
    vec_source_init(&ret->sources);
    vec_entity_init(&ret->pools);
    for(int i = 0; i < vec_size(holders); i++) {
        uint32_t site = vec_AT((vec_entity_t*)holders, i);
        int surplus = source_spare(want, site, req->rname, faction, req->site, pass->memo);
        if(surplus <= 0)
            continue;
        vec_source_push(&ret->sources, (struct job_source){ .site = site, .surplus = surplus });
        vec_entity_push(&ret->pools, pool_representative(site));
    }
    return ret;
}

/* The request's sources into the pass's, from those shared with the stores
 * that want its good alike */
static void pass_sources(struct carry_pass *pass, const struct job_request *req, int faction)
{
    vec_source_reset(&pass->sources);
    const vec_entity_t *holders = holders_of(pass->holders, &pass->nholders, ARR_SIZE(pass->holders),
        &pass->sites, req->rname);
    bool topping = (req->tier >= TIER_TOPPING);
    struct source_want want = source_want(req->site, req->rname, topping);
    struct shared_sources *shared = shared_sources_get(pass, holders, req, faction, &want);
    if(!shared) {
        collect_sources(&pass->sources, holders, req->rname, faction, req->site, topping, pass->memo);
        return;
    }
    uint32_t pool = pool_representative(req->site);
    for(int i = 0; i < vec_size(&shared->sources); i++) {
        const struct job_source *src = &vec_AT(&shared->sources, i);
        if(src->site == req->site || vec_AT(&shared->pools, i) == pool)
            continue;
        vec_source_push(&pass->sources, *src);
    }
}

/* The time the first of the faction's waiting carriers takes to a point */
static float nearest_carrier_s(const vec_entity_t *carriers, const struct carrier_grid *grid, int faction, vec2_t at)
{
    float ret = INFINITY;
    for(int g = 0; grid && g < grid->ngroups && grid->max_speed > 0.0f; g++) {
        if(grid->groups[g].faction != faction)
            continue;
        struct nearest_arg arg = (struct nearest_arg){ .at = at, .best_s = ret };
        carriers_about((struct carrier_grid*)grid, &grid->groups[g], at, visit_nearest, &arg);
        ret = arg.best_s;
    }
    for(int c = 0; !grid && c < vec_size(carriers); c++) {
        uint32_t carrier = vec_AT(carriers, c);
        if(G_GetFactionID(carrier) != faction)
            continue;
        float speed = 0.0f;
        Move_GetEffectiveSpeed(carrier, &speed);
        if(speed <= 0.0f)
            continue;
        ret = MIN(ret, distance(G_Pos_GetXZ(carrier), at) / speed);
    }
    return ret;
}

/* Where a faction could fetch a good, and how soon a waiting carrier gets there */
struct pickup{
    vec2_t pos;
    float  carrier_s;
};

struct pickups{
    const char   *rname;
    int           faction;
    size_t        n;
    struct pickup at[MAX_PICKUPS];
};

static const struct pickups *pickups_of(struct pickups *all, size_t *inout_n, size_t cap, struct carry_pass *pass,
                                        const vec_entity_t *carriers, int faction, const char *rname)
{
    for(size_t i = 0; i < *inout_n; i++) {
        if(all[i].faction == faction && !strcmp(all[i].rname, rname))
            return &all[i];
    }
    if(*inout_n == cap)
        return NULL;
    struct pickups *ret = &all[(*inout_n)++];
    ret->rname = rname;
    ret->faction = faction;
    ret->n = 0;
    const vec_entity_t *holders = holders_of(pass->holders, &pass->nholders, ARR_SIZE(pass->holders), &pass->sites, rname);
    for(int i = 0; i < vec_size(holders) && ret->n < ARR_SIZE(ret->at); i++) {
        uint32_t site = vec_AT((vec_entity_t*)holders, i);
        if(!is_representative(site) || G_GetFactionID(site) != faction || G_StorageSite_GetUseAlt(site)
        || drawer_surplus(pass->memo, site, rname, false) <= 0)
            continue;
        vec2_t pos = G_Pos_GetXZ(site);
        float carrier_s = nearest_carrier_s(carriers, pass->grid, faction, pos);
        if(carrier_s < INFINITY) {
            ret->at[ret->n++] = (struct pickup){ .pos = pos, .carrier_s = carrier_s };
        }
    }
    return ret;
}

/* A request that takes every waiting carrier long to serve, the walk to its
 * good counted, ranks as one that has waited less: a carrier freed beside a
 * load is given that one before it crosses the realm for another that has
 * waited only a little longer.
 */
static void favour_near_requests(struct carry_pass *pass, const vec_entity_t *carriers)
{
    if(vec_size(carriers) == 0)
        return;
    struct pickups *all = PF_MALLOC(MAX_RESOURCES * sizeof(struct pickups));
    if(!all)
        return;
    size_t nall = 0;
    for(int i = 0; i < vec_size(pass->requests); i++) {
        struct job_request *req = &vec_AT(pass->requests, i);
        vec2_t dest = G_Pos_GetXZ(req->site);
        const struct pickups *from = pickups_of(all, &nall, MAX_RESOURCES, pass, carriers,
            G_GetFactionID(req->site), req->rname);
        float nearest_s = INFINITY;
        for(size_t j = 0; from && j < from->n; j++) {
            float s = from->at[j].carrier_s + distance(from->at[j].pos, dest) / WORKER_SPEED;
            nearest_s = MIN(nearest_s, s);
        }
        if(nearest_s < INFINITY) {
            req->key += NEAR_REQUEST_WEIGHT * nearest_s / 60.0f;
        }
    }
    PF_FREE(all);
}

/* A request's next load as each carrier is weighed for it: the request
 * and what holds for every carrier */
struct carry_ask{
    struct job_request *req;
    int                 faction;
    vec2_t              dest_pos;
    int                 dest_district;
    float               waited_s;
    float               posted_s;
    float               grace_s;
    bool                urgent;
    struct cart_fleet  *fleet;
    struct carry_plan  *plan;
};

/* The carrier and source that get the next load to the request soonest of
 * those weighed so far */
struct carry_pick{
    uint32_t carrier;
    int      index;
    int      rec;
    int      source;
    float    travel;
    bool     planned;
    float    eta;
};

/* What the weighing of the carriers for a request came on */
struct carry_seen{
    bool idle;
    bool carrier;
    bool district_bar;
    bool small;
};

/* Weighs the carrier, of the home district and with the load given, with
 * each of the sources from 'first' up to 'end' */
static void weigh_sources(const struct carry_pass *pass, const struct carry_ask *ask, uint32_t carrier,
                          int home, vec2_t cpos, uint32_t flags, int max_carry,
                          int first, int end, struct carry_pick *pick, struct carry_seen *seen)
{
    const struct job_request *req = ask->req;
    for(int s = first; s < end; s++) {
        const struct job_source *src = &vec_AT(&pass->sources, s);
        vec2_t spos = G_Pos_GetXZ(src->site);
        float travel = distance(cpos, spos) + distance(spos, ask->dest_pos);
        /* A top-up is a full load's walk, and no long one for a small carrier */
        bool topping = (req->tier >= TIER_TOPPING);
        if(topping && travel > TOP_UP_WALK * max_carry / MIN_LOAD) {
            seen->small = true;
            continue;
        }
        if(src->surplus < min_load_for(travel, max_carry, req->shortfall, topping ? 0.0f : ask->waited_s)) {
            seen->small = seen->small || src->surplus > 0;
            continue;
        }
        int src_district = G_District_Of(src->site);
        /* A cart on District duty keeps to its district; a worker of one
         * brings in from the others what the carts do not */
        if(home && src_district != home && !(flags & ENTITY_FLAG_BUILDER)) {
            seen->district_bar = true;
            continue;
        }
        if(!home && !(flags & ENTITY_FLAG_BUILDER) && src_district == ask->dest_district
        && !cart_spared_for_local(astate_get(carrier), ask->faction, travel, MIN(req->shortfall, src->surplus),
                                  max_carry)) {
            seen->small = true;
            continue;
        }
        bool planned = false;
        float worker_eta = INFINITY;
        if((flags & ENTITY_FLAG_BUILDER) && src_district != ask->dest_district) {
            enum carry_out_mode mode = G_Automation_GetCarryOutMode(src_district);
            if(mode == CARRY_OUT_OFF) {
                seen->district_bar = true;
                continue;
            }
            /* What is urgent goes with the first at hand, cart or no cart */
            if(mode == CARRY_OUT_AUTO && !ask->urgent && ask->fleet->ncarts > 0 && ask->posted_s < ask->grace_s) {
                seen->small = true;
                continue;
            }
            float speed = 0.0f;
            Move_GetEffectiveSpeed(carrier, &speed);
            worker_eta = (speed > 0.0f) ? travel / speed : INFINITY;
            if(mode == CARRY_OUT_AUTO && !ask->urgent && !plan_leaves_load(ask->fleet, ask->plan, worker_eta)) {
                seen->small = true;
                continue;
            }
            planned = (mode == CARRY_OUT_AUTO);
        }
        if(G_StorageSite_GetDoNotTake(flags, src->site))
            continue;
        if(pick->carrier == NULL_UID || travel < pick->travel) {
            uint32_t srcm = nearest_member(src->site, cpos);
            uint32_t dstm = nearest_member(req->site, spos);
            if(!can_reach(carrier, srcm)
            || !can_reach(carrier, dstm))
                continue;
            pick->carrier = carrier;
            pick->source = s;
            pick->travel = travel;
            pick->planned = planned;
            pick->eta = worker_eta;
        }
    }
}

/* Weighs the carrier with each of the sources from 'first' up to 'end' */
static void weigh_carrier(const struct carry_pass *pass, const struct carry_ask *ask, uint32_t carrier,
                          int first, int end, struct carry_pick *pick, struct carry_seen *seen)
{
    if(G_GetFactionID(carrier) != ask->faction)
        return;
    seen->idle = true;
    if(!carrier_can_take(carrier, ask->req->rname))
        return;
    struct automation_state *cstate = astate_get(carrier);
    int home = cstate ? cstate->home_district : 0;
    if(home && ask->dest_district != home) {
        seen->district_bar = true;
        return;
    }
    seen->carrier = true;
    weigh_sources(pass, ask, carrier, home, G_Pos_GetXZ(carrier), G_FlagsGet(carrier),
        G_Harvester_GetMaxCarry(carrier, ask->req->rname), first, end, pick, seen);
}

/* How much of the good the grid's carrier takes, 0 where it carries none of it */
static int grid_max_carry(struct carrier_grid *grid, int rec, const char *rname)
{
    struct grid_good *good = NULL;
    for(int i = 0; i < grid->ngoods; i++) {
        if(grid->goods[i].rname == rname || !strcmp(grid->goods[i].rname, rname)) {
            good = &grid->goods[i];
            break;
        }
    }
    if(!good && grid->ngoods < MAX_GRID_GOODS) {
        int *max_carry = PF_MALLOC(grid->nrecs * sizeof(int));
        if(max_carry) {
            good = &grid->goods[grid->ngoods++];
            good->rname = rname;
            good->max_carry = max_carry;
            for(int i = 0; i < grid->nrecs; i++) {
                good->max_carry[i] = -1;
            }
        }
    }
    uint32_t uid = grid->recs[rec].uid;
    if(!good)
        return carrier_can_take(uid, rname) ? G_Harvester_GetMaxCarry(uid, rname) : 0;
    if(good->max_carry[rec] == -1) {
        good->max_carry[rec] = carrier_can_take(uid, rname) ? G_Harvester_GetMaxCarry(uid, rname) : 0;
    }
    return good->max_carry[rec];
}

/* Whether the group's first carrier not yet taken can carry the good */
static bool group_takes(struct carrier_grid *grid, const struct carrier_group *group, const char *rname)
{
    for(int i = group->starts[0]; i < group->starts[group->w * group->h]; i++) {
        int rec = grid->order[i];
        if(!grid->recs[rec].taken)
            return grid_max_carry(grid, rec, rname) > 0;
    }
    return false;
}

struct about_source_arg{
    const struct carry_pass *pass;
    const struct carry_ask  *ask;
    int                      home;
    int                      source;
    float                    to_dest;
    int                      weighed;
    struct carry_pick       *pick;
    struct carry_seen       *seen;
};

static bool visit_about_source(struct carrier_grid *grid, int rec, float nearest, void *arg)
{
    struct about_source_arg *asa = arg;
    if(rec == -1) {
        if(asa->weighed >= CARRIERS_NEAR_SOURCE)
            return false;
        return (asa->pick->carrier == NULL_UID || nearest + asa->to_dest < asa->pick->travel);
    }
    asa->weighed++;
    const struct carrier_rec *curr = &grid->recs[rec];
    int max_carry = grid_max_carry(grid, rec, asa->ask->req->rname);
    if(max_carry == 0)
        return true;
    asa->seen->carrier = true;
    uint32_t prev = asa->pick->carrier;
    weigh_sources(asa->pass, asa->ask, curr->uid, asa->home, curr->pos, curr->flags, max_carry,
        asa->source, asa->source + 1, asa->pick, asa->seen);
    if(asa->pick->carrier != prev) {
        asa->pick->rec = rec;
    }
    return true;
}

/* Weighs, for each source, the carriers about it that could serve the
 * request, the nearest first, until none further could get the load to it
 * sooner or CARRIERS_NEAR_SOURCE of a group have been weighed */
static void weigh_near_sources(const struct carry_pass *pass, const struct carry_ask *ask,
                               struct carry_pick *pick, struct carry_seen *seen)
{
    struct carrier_grid *grid = pass->grid;
    for(int g = 0; g < grid->ngroups; g++) {
        const struct carrier_group *group = &grid->groups[g];
        if(group->faction != ask->faction || group->count == 0)
            continue;
        seen->idle = true;
        if(group->home && group->home != ask->dest_district) {
            seen->district_bar = seen->district_bar || group_takes(grid, group, ask->req->rname);
            continue;
        }
        for(int s = 0; s < vec_size(&pass->sources); s++) {
            const struct job_source *src = &vec_AT(&pass->sources, s);
            vec2_t spos = G_Pos_GetXZ(src->site);
            float to_dest = distance(spos, ask->dest_pos);
            /* A load no carrier would go for from here: no way there is shorter than the source's own */
            bool topping = (ask->req->tier >= TIER_TOPPING);
            if(src->surplus < min_load_for(to_dest, 0, ask->req->shortfall, topping ? 0.0f : ask->waited_s)) {
                seen->small = seen->small || src->surplus > 0;
                continue;
            }
            struct about_source_arg arg = (struct about_source_arg){
                .pass = pass,
                .ask = ask,
                .home = group->home,
                .source = s,
                .to_dest = to_dest,
                .pick = pick,
                .seen = seen
            };
            carriers_about(grid, group, spos, visit_about_source, &arg);
        }
    }
}

/* Where the carrier stands among the waiting ones, or -1 */
static int carrier_index(const vec_entity_t *carriers, uint32_t carrier)
{
    for(int i = 0; i < vec_size(carriers); i++) {
        if(vec_AT((vec_entity_t*)carriers, i) == carrier)
            return i;
    }
    return -1;
}

/* Gives the request the carriers and sources that get its goods to it
 * soonest; a judging pass also says why it goes unserved
 */
static void serve_request(struct carry_pass *pass, int i, vec_entity_t *carriers, bool judge)
{
    struct job_request *req = &vec_AT(pass->requests, i);
    int faction = G_GetFactionID(req->site);
    vec2_t dest_pos = G_Pos_GetXZ(req->site);

    pass_sources(pass, req, faction);

    int dest_district = G_District_Of(req->site);
    struct pending *req_pend = pending_get(req->site, req->rname, false);
    bool urgent = (G_StorageSite_GetPriority(req->site) == SS_PRIORITY_URGENT);
    float waited_s = req_pend ? (s_tick - req_pend->since_tick) * TICK_MS / 1000.0f : 0.0f;
    if(urgent) {
        waited_s *= URGENT_WEIGHT;
    }
    float posted_s = req_pend ? (s_tick - req_pend->posted_tick) * TICK_MS / 1000.0f : 0.0f;
    float grace_s = option(faction, OPT_CART_GRACE_S) * ((req->tier <= TIER_STARVING) ? 0.5f : 1.0f);
    if(G_StorageSite_GetUseAlt(req->site) && !site_draws_far(req->site, req->rname)) {
        drop_far_sources(&pass->sources, dest_district);
    }

    struct cart_fleet *fleet = &pass->fleets[faction];
    struct carry_plan plan = {0};
    if(req->tier < TIER_TOPPING) {
        plan_carts(fleet, req, &pass->sources, dest_district, waited_s, &plan);
    }

    struct carry_ask ask = (struct carry_ask){
        .req = req,
        .faction = faction,
        .dest_pos = dest_pos,
        .dest_district = dest_district,
        .waited_s = waited_s,
        .posted_s = posted_s,
        .grace_s = grace_s,
        .urgent = urgent,
        .fleet = fleet,
        .plan = &plan
    };
    struct carry_seen seen = {0};
    bool any_reachable = false;

    while(req->shortfall > 0 && vec_size(carriers) > 0 && pass->njobs < MAX_JOBS_PER_PASS) {

        struct carry_pick pick = (struct carry_pick){ .carrier = NULL_UID, .index = -1, .rec = -1 };
        if(pass->grid) {
            weigh_near_sources(pass, &ask, &pick, &seen);
            pick.index = carrier_index(carriers, pick.carrier);
        }else{
            for(int c = 0; c < vec_size(carriers); c++) {
                uint32_t prev = pick.carrier;
                weigh_carrier(pass, &ask, vec_AT(carriers, c), 0, vec_size(&pass->sources), &pick, &seen);
                if(pick.carrier != prev) {
                    pick.index = c;
                }
            }
        }

        if(pick.carrier == NULL_UID || pick.index == -1)
            break;
        any_reachable = true;

        int best_carrier = pick.index;
        float best_travel = pick.travel;
        bool best_planned = pick.planned;
        float best_eta = pick.eta;
        if(pick.rec != -1) {
            pass->grid->recs[pick.rec].taken = true;
        }
        uint32_t carrier = vec_AT(carriers, best_carrier);
        struct job_source *src = &vec_AT(&pass->sources, pick.source);
        vec2_t cpos = G_Pos_GetXZ(carrier);
        uint32_t srcm = nearest_member(src->site, cpos);
        uint32_t dstm = nearest_member(req->site, G_Pos_GetXZ(srcm));
        int max_carry = G_Harvester_GetMaxCarry(carrier, req->rname);
        int amount = MIN(req->shortfall, MIN(src->surplus, max_carry));
        int room = long_haul_room(req, best_travel);
        if(room > amount) {
            int spare = src->surplus - asked_after(pass->requests, i);
            amount = MAX(amount, MIN(room, MIN(spare, max_carry)));
        }

        vec_entity_del(carriers, best_carrier);
        struct automation_state *cstate = astate_get(carrier);
        if(cstate) {
            G_Duty_TagNext(carrier, by_of(cstate));
        }
        bool sent = G_Harvester_TransportJob(carrier, srcm, dstm, req->rname, amount);
        spare_forget();
        pass_forget_sources(pass);
        if(!sent)
            continue;
        wake_for_work(carrier);

        struct automation_state *astate = astate_get(carrier);
        if(astate) {
            if(astate->transport_target != NULL_UID) {
                try_decrement_assigned_transporters(astate->transport_target);
            }
            increment_assigned_transporters(dstm);
            astate->transport_target = dstm;
        }
        req->shortfall -= amount;
        src->surplus -= amount;
        pass->njobs++;
        if(best_planned) {
            plan_take(fleet, &plan, best_eta, amount);
        }

        /* A request waits from its last load, so that one left unserved 
         * comes to outweigh the ones being served */
        struct pending *pend = pending_get(req->site, req->rname, false);
        if(pend) {
            pend->since_tick = s_tick;
        }
    }

    if(judge && plan.valid) {
        lanes_note(faction, dest_district, req->rname, &plan);
    }
    if(!judge || req->tier >= TIER_TOPPING)
        return;
    if(req->fed) {
        if(req_pend) {
            req_pend->reason = REQUEST_OK;
        }
        return;
    }

    /* Waiting for a load worth the trip, or for one on its way, is not being blocked */
    const char *feed = fed_as(req, &pass->sites);
    if(req->shortfall > 0 && !any_reachable && !seen.small 
    && !pool_bound_for(req->site, req->rname) && !pool_bound_for(req->site, feed)) {
        bool none = (vec_size(&pass->sources) == 0);
        /* A good gathered on the site's own island comes from its nodes,
         * by a worker sent to gather for it once it has waited
         */
        if((none || seen.district_bar) && req->gather > 0 && gatherable_near(req->site, feed)) {
            struct pending *pend = pending_get(req->site, req->rname, false);
            enum request_status why = REQUEST_OK;
            if(waited_s * 1000.0f >= BLOCKED_AFTER_MS) {
                why = send_feeder(req, feed, &pass->misses);
                pass_forget_shared(pass);
            }
            if(why != REQUEST_OK) {
                /* With goods to spare in other districts, those districts' rule is what bars them */
                note_blocked(req, none ? why : REQUEST_NOT_CONNECTED);
            }else if(pend) {
                pend->reason = REQUEST_OK;
            }
        }else if(none) {
            note_blocked(req, no_source_reason(&pass->sites, req));
        }else if(seen.district_bar) {
            note_blocked(req, REQUEST_NOT_CONNECTED);
        }else if(seen.idle) {
            /* With every carrier busy it only waits its turn */
            note_blocked(req, seen.carrier ? REQUEST_UNREACHABLE : REQUEST_NO_CARRIER);
        }
    }else{
        struct pending *pend = pending_get(req->site, req->rname, false);
        if(pend) {
            pend->reason = REQUEST_OK;
        }
    }
}

static void lanes_publish(void)
{
    lanes_note_workers();
    memcpy(s_lanes, s_lanes_next, s_nlanes_next * sizeof(struct carry_lane));
    s_nlanes = s_nlanes_next;
    s_nlanes_next = 0;
}

/* Judges the next 'n' requests of the judging pass, those met since it began passed over */
static void judging_run(size_t n)
{
    /* A cart may have been lost since the pass began */
    for(int f = 0; f < MAX_FACTIONS; f++) {
        struct cart_fleet *fleet = &s_judging.fleets[f];
        int kept = 0;
        for(int c = 0; c < fleet->ncarts; c++) {
            uint32_t uid = fleet->carts[c].uid;
            if(G_EntityExists(uid) && !G_EntityIsZombie(uid)) {
                fleet->carts[kept++] = fleet->carts[c];
            }
        }
        fleet->ncarts = kept;
    }

    spare_hold();
    vec_entity_t none;
    vec_entity_init(&none);
    struct carry_pass pass;
    pass_init(&pass, &s_judging.requests, s_judging.fleets);

    size_t end = MIN(s_judging.next + n, vec_size(&s_judging.requests));
    for(; s_judging.next < end; s_judging.next++) {
        const struct job_request *req = &vec_AT(&s_judging.requests, s_judging.next);
        if(!G_EntityExists(req->site) || G_EntityIsZombie(req->site) || !pending_get(req->site, req->rname, false))
            continue;
        serve_request(&pass, s_judging.next, &none, true);
    }

    pass_destroy(&pass);
    vec_entity_destroy(&none);
    spare_release();
    if(s_judging.next == vec_size(&s_judging.requests)) {
        s_judging.active = false;
        lanes_publish();
    }
}

/* Leaves the requests from 'from' on to be judged over the ticks to the next
 * judging pass, with the carts' plan as the requests before them left it
 */
static void judging_begin(const vec_request_t *requests, size_t from)
{
    if(s_judging.active) {
        judging_run(SIZE_MAX);
    }
    vec_request_reset(&s_judging.requests);
    for(size_t i = from; i < vec_size(requests); i++) {
        vec_request_push(&s_judging.requests, vec_AT((vec_request_t*)requests, i));
    }
    memcpy(s_judging.fleets, s_fleets, sizeof(s_fleets));
    s_judging.next = 0;
    s_judging.slices_left = JOB_PASS_TICKS;
    s_judging.active = true;
    if(vec_size(&s_judging.requests) == 0) {
        judging_run(0);
    }
}

/* Judges an even share of what is left of the judging pass over its ticks still to come */
static void judging_step(void)
{
    if(!s_judging.active)
        return;
    PERF_ENTER();
    size_t left = vec_size(&s_judging.requests) - s_judging.next;
    size_t slices = MAX(s_judging.slices_left, 1);
    s_judging.slices_left--;
    judging_run((left + slices - 1) / slices);
    PERF_RETURN_VOID();
}

/* Gives the waiting carriers the most pressing requests: each request takes 
 * the carrier and source that get its goods to it soonest. Only a pass over 
 * all the waiting carriers can 'judge' why a request goes unserved, which
 * it does for those left once the carriers are given out over the ticks to
 * the next.
 */
static void assign_jobs(vec_entity_t *carriers, bool judge)
{
    /* A judging pass says why requests wait even with every carrier at work */
    if(vec_size(carriers) == 0 && !judge)
        return;
    PERF_ENTER();

    spare_hold();
    fleets_build();

    vec_request_t requests;
    vec_request_init(&requests);
    struct carry_pass pass;
    pass_init(&pass, &requests, s_fleets);
    struct carrier_grid grid;
    if(vec_size(carriers) > CARRIERS_WEIGHED_ALL && carrier_grid_build(&grid, carriers)) {
        pass.grid = &grid;
    }
    PERF_PUSH("automation::collect_requests");
    collect_requests(&requests, &pass.sites);
    PERF_POP();
    favour_near_requests(&pass, carriers);
    qsort(requests.array, vec_size(&requests), sizeof(struct job_request), compare_requests);

    int i = 0;
    for(; i < vec_size(&requests) && pass.njobs < MAX_JOBS_PER_PASS; i++) {
        /* With no carrier left there is nothing more to give out */
        if(vec_size(carriers) == 0)
            break;
        serve_request(&pass, i, carriers, judge);
    }
    if(judge) {
        judging_begin(&requests, (pass.njobs < MAX_JOBS_PER_PASS) ? i : vec_size(&requests));
    }
    s_jobs_capped = s_jobs_capped || (pass.njobs == MAX_JOBS_PER_PASS);

    if(pass.grid) {
        carrier_grid_destroy(&grid);
    }
    pass_destroy(&pass);
    vec_request_destroy(&requests);
    spare_release();
    PERF_RETURN_VOID();
}

static bool build_pinned(const struct automation_state *astate)
{
    return !strcmp(astate->pinned, BUILD_PIN);
}

static bool posts_pinned(const struct automation_state *astate)
{
    return !strcmp(astate->pinned, POSTS_PIN);
}

/* A worker of no district that builds as the realm's construction crew: not on the
 * player's order, nor set to building by the player
 */
static bool in_crew(const struct automation_state *astate)
{
    return astate->home_district == 0 && !build_pinned(astate);
}

/* The site a builder works on, or fetches the materials for */
static uint32_t crew_site(uint32_t uid)
{
    uint32_t ret = G_Builder_Target(uid);
    if(ret == NULL_UID && (G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER)) {
        ret = G_Harvester_SupplyingSite(uid);
    }
    return ret;
}

/* Whether the unit has work that may have it building or bound for a site, which
 * it is only given with a change the automation hears of */
static bool may_crew(uint32_t uid)
{
    if(G_Builder_Target(uid) != NULL_UID)
        return true;
    return (G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER) && G_Harvester_SiteQueued(uid);
}

static void crew_list(uint32_t uid, struct automation_state *astate)
{
    if(astate->crew_listed)
        return;
    astate->crew_listed = true;
    vec_entity_push(&s_crew_listed, uid);
}

static void count_crews(int out[MAX_FACTIONS])
{
    counts_update();
    memset(out, 0, sizeof(int) * MAX_FACTIONS);
    size_t kept = 0;
    for(int i = 0; i < vec_size(&s_crew_listed); i++) {
        uint32_t uid = vec_AT(&s_crew_listed, i);
        struct automation_state *astate = astate_get(uid);
        if(!astate)
            continue;
        if(!may_crew(uid)) {
            astate->crew_listed = false;
            continue;
        }
        s_crew_listed.array[kept++] = uid;
        if(!in_crew(astate) || !(G_FlagsGet(uid) & ENTITY_FLAG_BUILDER))
            continue;
        int faction = G_GetFactionID(uid);
        if(crew_site(uid) != NULL_UID && faction >= 0 && faction < MAX_FACTIONS) {
            out[faction]++;
        }
    }
    s_crew_listed.size = kept;
}

static bool crew_full(struct work_snapshot *snap, int faction)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return true;
    snapshot_sites(snap);
    return snap->crew[faction] >= snap->crew_size[faction];
}

/* The crew a faction's sites call for: the least a realm keeps, and builders
 * for each building site that has, or can be brought, what it is built of */
static void size_crews(const struct work_snapshot *snap, int out[MAX_FACTIONS])
{
    for(int i = 0; i < MAX_FACTIONS; i++) {
        out[i] = (s_crew_size[i] == CREW_AUTO) ? 0 : s_crew_size[i];
    }
    for(int i = 0; i < snap->nsites; i++) {
        const struct work_site *curr = &snap->sites[i];
        if(curr->faction < 0 || curr->faction >= MAX_FACTIONS)
            continue;
        if(s_crew_size[curr->faction] != CREW_AUTO || curr->starved || curr->road)
            continue;
        /* One to fetch for a site still waiting on what it is built of */
        bool waiting = G_Building_IsFounded(curr->uid) && !G_Building_IsSupplied(curr->uid);
        out[curr->faction] += waiting ? 1 : CREW_PER_SITE;
    }
    for(int i = 0; i < MAX_FACTIONS; i++) {
        if(s_crew_size[i] == CREW_AUTO) {
            out[i] = MAX(out[i], CREW_SIZE);
        }
    }
}

static float option(int faction, enum sched_option opt)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return s_option_descs[opt].def;
    return s_options[faction][opt];
}

static int option_index(const char *name)
{
    for(int i = 0; i < NUM_SCHED_OPTIONS; i++) {
        if(!strcmp(s_option_descs[i].name, name))
            return i;
    }
    return -1;
}

static void reset_options(void)
{
    for(int i = 0; i < MAX_FACTIONS; i++) {
        for(int j = 0; j < NUM_SCHED_OPTIONS; j++) {
            s_options[i][j] = s_option_descs[j].def;
        }
    }
}

static uint32_t pool_key(int faction, int district)
{
    return ((uint32_t)faction << 24) | ((uint32_t)district & 0xffffff);
}

static bool pool_member(uint32_t uid)
{
    uint32_t flags = G_FlagsGet(uid);
    return (flags & ENTITY_FLAG_BUILDER) && (flags & ENTITY_FLAG_HARVESTER) && !(flags & ENTITY_FLAG_ZOMBIE);
}

static bool pool_count(const struct automation_state *astate, int delta)
{
    int status;
    khiter_t k = kh_put(pool, s_pools, astate->pool, &status);
    if(status == -1)
        return false;
    if(status != 0) {
        kh_value(s_pools, k) = (struct pool_census){0};
    }
    struct pool_census *pool = &kh_value(s_pools, k);
    pool->workers += delta;
    if(astate->pool_duty == DUTY_BUILD) {
        pool->builders += delta;
    }else if(astate->pool_duty == DUTY_SUPPLY) {
        pool->carriers += delta;
    }
    return true;
}

static void pool_uncount(struct automation_state *astate)
{
    if(astate->pooled) {
        pool_count(astate, -1);
        astate->pooled = false;
    }
}

/* Brings the census of the worker's pool up to date with it */
static void pool_sync(uint32_t uid, struct automation_state *astate)
{
    bool member = pool_member(uid);
    uint32_t key = member ? pool_key(G_GetFactionID(uid), astate->home_district) : 0;
    enum duty_kind duty = member ? G_Duty_Kind(uid) : DUTY_NONE;
    if(astate->pooled == member && (!member || (astate->pool == key && astate->pool_duty == duty)))
        return;
    pool_uncount(astate);
    if(member) {
        astate->pool = key;
        astate->pool_duty = duty;
        astate->pooled = pool_count(astate, 1);
    }
}

static void counts_rebuild(void)
{
    kh_clear(pool, s_pools);
    vec_entity_reset(&s_changed);
    vec_entity_reset(&s_crew_listed);
    vec_entity_reset(&s_cart_listed);
    uint32_t uid;
    struct automation_state *astate;

    /* Listed in the order of the uids, not of the table's slots, which a load lays out afresh */
    vec_entity_t uids;
    vec_entity_init(&uids);
    kh_foreach_val_ptr(s_entity_state_table, uid, astate, {
        vec_entity_push(&uids, uid);
    });
    if(vec_size(&uids) > 1) {
        qsort(&vec_AT(&uids, 0), vec_size(&uids), sizeof(uint32_t), compare_uids);
    }
    for(int i = 0; i < vec_size(&uids); i++) {
        uid = vec_AT(&uids, i);
        astate = astate_get(uid);
        astate->pooled = false;
        astate->changed = false;
        astate->crew_listed = false;
        astate->cart_listed = false;
        astate->held = false;
        pool_sync(uid, astate);
        crew_list(uid, astate);
        cart_list(uid, astate);
    }
    vec_entity_destroy(&uids);
    s_counts_stale = false;
}

/* Brings the counts kept as the workers change up to date with those changed */
static void counts_update(void)
{
    if(s_counts_stale) {
        counts_rebuild();
        return;
    }
    for(int i = 0; i < vec_size(&s_changed); i++) {
        uint32_t uid = vec_AT(&s_changed, i);
        struct automation_state *astate = astate_get(uid);
        if(!astate || !astate->changed)
            continue;
        astate->changed = false;
        pool_sync(uid, astate);
        crew_list(uid, astate);
        cart_list(uid, astate);
    }
    vec_entity_reset(&s_changed);
}

static void copy_pools(khash_t(pool) *out)
{
    counts_update();
    kh_clear(pool, out);
    uint32_t key;
    struct pool_census census;
    kh_foreach(s_pools, key, census, {
        if(census.workers <= 0)
            continue;
        int status;
        khiter_t k = kh_put(pool, out, key, &status);
        if(status != -1) {
            kh_value(out, k) = census;
        }
    });
}

static struct pool_census *pool_get(struct work_snapshot *snap, uint32_t uid, const struct automation_state *astate)
{
    if(!snap->pools)
        return NULL;
    khiter_t k = kh_get(pool, snap->pools, pool_key(G_GetFactionID(uid), astate->home_district));
    if(k == kh_end(snap->pools))
        return NULL;
    return &kh_value(snap->pools, k);
}

/* Whether the worker's pool has its share of carriers, or of builders; one
 * set to the work by the player is not held to it */
static bool share_full(struct work_snapshot *snap, uint32_t uid, const struct automation_state *astate,
                       enum work_share share)
{
    if(!astate->automatic_work || build_pinned(astate))
        return false;
    const struct pool_census *pool = pool_get(snap, uid, astate);
    if(!pool)
        return false;
    float frac = option(G_GetFactionID(uid), (share == SHARE_CARRY) ? OPT_CARRY_SHARE : OPT_BUILD_SHARE);
    int cap = MAX(1, (int)ceilf(pool->workers * frac));
    return ((share == SHARE_CARRY) ? pool->carriers : pool->builders) >= cap;
}

static void share_taken(struct work_snapshot *snap, uint32_t uid, const struct automation_state *astate,
                        enum work_share share)
{
    struct pool_census *pool = pool_get(snap, uid, astate);
    if(!pool)
        return;
    if(share == SHARE_CARRY) {
        pool->carriers++;
    }else{
        pool->builders++;
    }
}

static void share_given_back(struct work_snapshot *snap, uint32_t uid, const struct automation_state *astate,
                             enum work_share share)
{
    struct pool_census *pool = pool_get(snap, uid, astate);
    if(!pool)
        return;
    if(share == SHARE_CARRY) {
        pool->carriers--;
    }else{
        pool->builders--;
    }
}

static bool waiting_carrier(uint32_t uid, struct automation_state *astate)
{
    if(!(G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER))
        return false;
    if(G_FlagsGet(uid) & ENTITY_FLAG_GARRISONED)
        return false;
    if(G_Posts_Holds(uid))
        return false;
    if(!astate->automatic_transport || build_pinned(astate) || astate->mobilized)
        return false;
    if(G_Harvester_GetCurrTotalCarry(uid))
        return false;
    if(G_Provision_WantsFood(uid))
        return false;
    return true;
}

struct site_search{
    int faction;
    /* Only sites in this district, or in any with 0 */
    int district;
    /* Only sites with fewer builders than this, or any with 0 */
    int max_builders;
    /* Only sites that have their materials and can be worked on */
    bool supplied;
    /* Only sites not yet founded */
    bool unfounded;
    /* Only road work, or only the rest */
    bool road;
    /* At any distance */
    bool far;
};

/* Whether a site being built still lacks a good that no site of its faction can spare */
static bool site_starved(uint32_t uid, const vec_entity_t *sites)
{
    if(!G_Building_IsFounded(uid) || G_Building_IsSupplied(uid))
        return false;
    int faction = G_GetFactionID(uid);
    const char *names[MAX_RESOURCES];
    size_t nnames = G_StorageSite_GetStorableResources(uid, ARR_SIZE(names), names);
    for(int i = 0; i < nnames; i++) {
        int want = G_StorageSite_Request(uid, names[i]);
        if(want - G_StorageSite_GetCurr(uid, names[i]) - pool_en_route(uid, names[i]) <= 0)
            continue;
        int spare = 0;
        for(int j = 0; j < vec_size(sites) && spare <= 0; j++) {
            uint32_t src = vec_AT(sites, j);
            if(src == uid || G_EntityIsZombie(src) || !is_representative(src) || G_GetFactionID(src) != faction)
                continue;
            spare += G_StorageSite_SurplusForSite(src, names[i], uid) - pool_pickups_pending(src, names[i]);
        }
        if(spare <= 0)
            return true;
    }
    return false;
}

static bool unfinished_site(uint32_t uid)
{
    if(!G_EntityExists(uid) || !(G_FlagsGet(uid) & ENTITY_FLAG_BUILDING) || G_EntityIsZombie(uid))
        return false;
    return G_Building_IsMarked(uid) && !G_Building_IsCompleted(uid);
}

/* Work on a road tile, the only site units walk through, unless the player marked it urgent */
static bool road_work(uint32_t uid)
{
    if((G_FlagsGet(uid) & ENTITY_FLAG_COLLISION) || !G_Building_GetPathable(uid))
        return false;
    return !(G_FlagsGet(uid) & ENTITY_FLAG_STORAGE_SITE) || G_StorageSite_GetPriority(uid) != SS_PRIORITY_URGENT;
}

/* The nearest of this tick's unfinished sites within reach that the search admits */
static struct work_site *nearest_site(struct work_snapshot *snap, vec2_t pos, 
                                      const struct site_search *ss)
{
    snapshot_sites(snap);
    struct work_site *ret = NULL;
    float best = ss->far ? INFINITY : WORK_RADIUS;
    for(int i = 0; i < snap->nsites; i++) {
        struct work_site *curr = &snap->sites[i];
        if(curr->faction != ss->faction)
            continue;
        if(curr->road != ss->road)
            continue;
        int max_builders = ss->max_builders;
        if(curr->road && (max_builders == 0 || max_builders > ROAD_SITE_BUILDERS)) {
            max_builders = ROAD_SITE_BUILDERS;
        }
        if(max_builders && curr->builders >= max_builders)
            continue;
        vec2_t delta, site_pos = G_Pos_GetXZ(curr->uid);
        PFM_Vec2_Sub(&site_pos, &pos, &delta);
        float dist = PFM_Vec2_Len(&delta);
        if(dist > best)
            continue;
        if(!unfinished_site(curr->uid))
            continue;
        if(ss->supplied && !G_Building_IsSupplied(curr->uid))
            continue;
        if(!ss->supplied && curr->starved)
            continue;
        if(ss->unfounded && G_Building_IsFounded(curr->uid))
            continue;
        if(ss->district && G_District_Of(curr->uid) != ss->district)
            continue;
        best = dist;
        ret = curr;
    }
    return ret;
}

/* A building out of everybody's reach, whether waiting to be worked on or for
 * its founder, with no builder at all: one has to walk out to it */
static struct work_site *far_site(struct work_snapshot *snap, vec2_t pos, int faction, int district)
{
    struct site_search arg = (struct site_search){
        .faction = faction,
        .district = district,
        .max_builders = 1,
        .supplied = true,
        .far = true
    };
    struct work_site *ret = nearest_site(snap, pos, &arg);
    if(ret)
        return ret;
    arg = (struct site_search){
        .faction = faction,
        .district = district,
        .max_builders = 1,
        .unfounded = true,
        .far = true
    };
    return nearest_site(snap, pos, &arg);
}

/* The site a builder takes: a building before road work, and one of either
 * that can be worked on before one that waits for its founder
 */
static struct work_site *pick_site(struct work_snapshot *snap, vec2_t pos, int faction, int district)
{
    for(int road = 0; road < 2; road++) {
        struct site_search arg = (struct site_search){
            .faction = faction,
            .district = district,
            .max_builders = SITE_BUILDERS,
            .supplied = true,
            .road = road
        };
        struct work_site *ret = nearest_site(snap, pos, &arg);
        if(ret)
            return ret;
        arg = (struct site_search){ .faction = faction, .district = district, .max_builders = 1, .road = road };
        if((ret = nearest_site(snap, pos, &arg)))
            return ret;
    }
    return far_site(snap, pos, faction, district);
}

/* The total of the faction's requests for a resource, met by gathering */
static int resource_need(int faction, const char *rname, const vec_request_t *requests)
{
    int ret = BASE_NEED;
    for(int i = 0; i < vec_size(requests); i++) {
        const struct job_request *req = &vec_AT(requests, i);
        if(G_GetFactionID(req->site) != faction)
            continue;
        if(strcmp(req->rname, rname))
            continue;
        ret += req->gather;
    }
    return ret;
}

/* How many may gather the good: as many as bring in its rate, and one more 
 * for each GOOD_PER_GATHERER still short of what is asked for and the stock 
 * beyond it, so that a lone wanted good does not draw everyone */
static int gatherers_wanted(int surplus, int shortfall, int target, int for_rate)
{
    int short_by = shortfall + target - surplus;
    if(short_by <= -MAX(target, RATE_STOCK_MARGIN))
        return 0;
    if(short_by <= 0)
        return for_rate;
    return for_rate + 1 + short_by / GOOD_PER_GATHERER;
}

static bool holds_place_of(uint32_t uid, const char *rname)
{
    uint32_t own = G_Harvester_Place(uid);
    return own != NULL_UID && !strcmp(G_Resource_GetName(own), rname);
}

/* Whether a gatherer more could find a place at any resource of the good:
 * with every field's places taken, nobody looks the land over for one. Read
 * once a tick for each good. */
static bool place_left(int faction, const char *rname)
{
    static struct{
        char     rname[PINNED_LEN];
        int      faction;
        uint32_t tick;
        bool     left;
    }s_memo[16];
    static int s_next;

    for(int i = 0; i < ARR_SIZE(s_memo); i++) {
        if(s_memo[i].tick == s_tick && s_memo[i].faction == faction && !strcmp(s_memo[i].rname, rname))
            return s_memo[i].left;
    }
    int idx = s_next++ % ARR_SIZE(s_memo);
    pf_strlcpy(s_memo[idx].rname, rname, sizeof(s_memo[idx].rname));
    s_memo[idx].faction = faction;
    s_memo[idx].tick = s_tick;
    s_memo[idx].left = (G_Resource_FreePlaces(rname, faction) != 0);
    return s_memo[idx].left;
}

/* How many may gather the good with nothing else to do, past those it wants:
 * one for each GOOD_PER_GATHERER its spare stock is short of the most the
 * realm lays up of it, so that they thin out as the stock nears that and do
 * not all leave, or come back, at once */
static int spare_places(int faction, const struct good_demand *demand)
{
    float times = option(faction, OPT_SPARE_STOCK);
    if(times <= 0.0f)
        return INT_MAX / 2;
    int most = demand->shortfall + (int)(demand->target * times);
    if(demand->surplus >= most)
        return 0;
    return 1 + (most - demand->surplus) / GOOD_PER_GATHERER;
}

/* What one of the faction's gatherers brings in of the good a minute, walks
 * to and from the store included */
static float gatherer_rate(const struct good_priority *realm)
{
    if(!realm || realm->gatherer_s < MIN_RATE_SAMPLE_S || realm->gathered <= 0.0f)
        return GATHERER_RATE;
    return realm->gathered * 60.0f / realm->gatherer_s;
}

/* The gatherer count stepped toward what the good wants: up two at a time
 * when it is well short, else one, and down one */
static int gatherers_allowed(int faction, const char *rname, int want)
{
    struct good_priority *realm = priority_get(faction, 0, rname, true);
    if(!realm)
        return want;
    if(realm->allowed_tick == 0 || s_tick < realm->allowed_tick) {
        realm->allowed = want;
        realm->allowed_tick = s_tick;
    }else if(s_tick - realm->allowed_tick >= ALLOWED_STEP_TICKS) {
        realm->allowed_tick = s_tick;
        if(want > realm->allowed) {
            realm->allowed += MIN(want - realm->allowed, ALLOWED_STEP_UP);
        }else if(want < realm->allowed) {
            realm->allowed--;
        }
    }
    return realm->allowed;
}

static int gatherers_for_rate(int faction, const char *rname)
{
    const struct good_priority *realm = priority_get(faction, 0, rname, false);
    if(!realm || realm->gather_rate <= 0.0f)
        return 0;
    return (int)ceilf(realm->gather_rate / gatherer_rate(realm));
}

static void sample_gather_rates(float dt_s)
{
    float fade = expf(-dt_s / RATE_WINDOW_S);
    for(int i = 0; i < vec_size(&s_priorities); i++) {
        struct good_priority *curr = &vec_AT(&s_priorities, i);
        if(curr->district != 0)
            continue;
        curr->gathered *= fade;
        curr->gatherer_s = curr->gatherer_s * fade 
                         + G_Harvester_CountGathering(curr->faction, curr->rname) * dt_s;
    }
}

/* Whether the faction can spare enough of the good, beyond what is asked for */
static bool stocked(int surplus, int shortfall, int target)
{
    return surplus >= shortfall + target;
}

static struct good_priority *priority_get(int faction, int district, const char *rname, bool create)
{
    for(int i = 0; i < vec_size(&s_priorities); i++) {
        struct good_priority *curr = &vec_AT(&s_priorities, i);
        if(curr->faction == faction && curr->district == district && !strcmp(curr->rname, rname))
            return curr;
    }
    if(!create)
        return NULL;
    struct good_priority prio = (struct good_priority){
        .faction = faction,
        .district = district,
        .weight = -1.0f,
        .stock_target = -1
    };
    pf_strlcpy(prio.rname, rname, sizeof(prio.rname));
    if(!vec_priority_push(&s_priorities, prio))
        return NULL;
    return &vec_AT(&s_priorities, vec_size(&s_priorities) - 1);
}

/* How much the good's gathering is favoured where the worker works: by its 
 * district's own weight if it has one, else by its faction's */
static float good_weight(int faction, int district, const char *rname)
{
    const struct good_priority *own = district ? priority_get(-1, district, rname, false) : NULL;
    if(own && own->weight >= 0.0f)
        return own->weight;
    const struct good_priority *realm = priority_get(faction, 0, rname, false);
    return (realm && realm->weight >= 0.0f) ? realm->weight : 1.0f;
}

static float node_weight(int faction, uint32_t node, const char *rname)
{
    return good_weight(faction, G_District_OfNode(faction, node, NULL), rname);
}

/* The most the good is favoured anywhere in the realm */
static float top_weight(int faction, const char *rname)
{
    float ret = good_weight(faction, 0, rname);
    for(int i = 0; i < vec_size(&s_priorities); i++) {
        const struct good_priority *curr = &vec_AT(&s_priorities, i);
        if(curr->district != 0 && curr->weight > ret && !strcmp(curr->rname, rname)) {
            ret = curr->weight;
        }
    }
    return ret;
}

static int stock_target(int faction, const char *rname)
{
    const struct good_priority *realm = priority_get(faction, 0, rname, false);
    return (realm && realm->stock_target >= 0) ? realm->stock_target : STOCK_TARGET;
}

/* The district a worker's work counts for: its home, else where it stands */
static int work_district(uint32_t uid, const struct automation_state *astate)
{
    return astate->home_district ? astate->home_district : G_District_Of(uid);
}

/* Where a worker looks for work: about its home hub when it is away from its
 * district, else about itself */
static vec2_t work_origin(uint32_t uid, const struct automation_state *astate)
{
    vec2_t pos = G_Pos_GetXZ(uid);
    if(astate->home_district == 0 || G_District_Of(uid) == astate->home_district)
        return pos;
    uint32_t anchor = G_Cluster_Anchor(astate->home_district);
    if(anchor == NULL_UID || !G_EntityExists(anchor))
        return pos;
    return G_Pos_GetXZ(anchor);
}

/* Drops the gathering a worker's new standing orders no longer cover */
static void reconsider_work(uint32_t uid, struct automation_state *astate)
{
    if(!astate->automatic_work || !(G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER))
        return;
    uint32_t src, dest;
    const char *rname;
    int state;
    if(!G_Harvester_JobInfo(uid, &src, &dest, &rname, &state))
        return;
    if(src != NULL_UID || dest != NULL_UID || !rname)
        return;
    bool off_good = astate->pinned[0] && strcmp(astate->pinned, rname);
    uint32_t node = G_Harvester_GatherNode(uid);
    bool node_out = astate->home_district && G_EntityExists(node) && !G_EntityIsZombie(node)
                 && !in_home_territory(G_GetFactionID(uid), astate->home_district, node);
    bool off_home = node_out || (astate->home_district && G_District_Of(uid) != astate->home_district);
    if(!off_good && !off_home)
        return;
    G_Duty_End(uid, "reconsidered");
    G_Harvester_Stop(uid);
    try_assign_work(uid, astate, false);
}

static int patch_cell(float coord)
{
    return (int)floorf(coord / PATCH_CELL);
}

static int compare_aimed_cells(const void *a, const void *b)
{
    const struct aimed_node *na = a, *nb = b;
    if(na->cz != nb->cz) return (na->cz < nb->cz) ? -1 : 1;
    if(na->cx != nb->cx) return (na->cx < nb->cx) ? -1 : 1;
    return 0;
}

static void note_aimed(struct work_snapshot *snap, uint32_t node)
{
    int status;
    khiter_t k = kh_put(count, snap->aimed, node, &status);
    if(status == -1)
        return;
    kh_value(snap->aimed, k) = (status == 0) ? kh_value(snap->aimed, k) + 1 : 1;
    if(!G_EntityExists(node))
        return;
    vec2_t pos = G_Pos_GetXZ(node);
    vec_aimed_push(&snap->aimed_cells, (struct aimed_node){
        .cx = patch_cell(pos.x),
        .cz = patch_cell(pos.z),
        .pos = pos,
        .node = node,
        .count = 1
    });
}

static void snapshot_aimed(uint32_t node, int count, void *arg)
{
    struct work_snapshot *snap = arg;
    int status;
    khiter_t k = kh_put(count, snap->aimed, node, &status);
    if(status == -1)
        return;
    kh_value(snap->aimed, k) = count;
    if(!G_EntityExists(node))
        return;
    vec2_t pos = G_Pos_GetXZ(node);
    vec_aimed_push(&snap->aimed_cells, (struct aimed_node){
        .cx = patch_cell(pos.x),
        .cz = patch_cell(pos.z),
        .pos = pos,
        .node = node,
        .count = count
    });
}

/* The builders at work on each building, counted in one look over them all */
static bool count_builders(khash_t(count) *out)
{
    kh_clear(count, out);
    uint32_t *targets = PF_MALLOC(MAX_BUILDERS_COUNTED * sizeof(uint32_t));
    if(!targets)
        return false;
    size_t ntargets = G_Builder_Targets(MAX_BUILDERS_COUNTED, targets);
    bool ret = (ntargets < MAX_BUILDERS_COUNTED);
    for(size_t i = 0; ret && i < ntargets; i++) {
        int status;
        khiter_t k = kh_put(count, out, targets[i], &status);
        if(status == -1) {
            ret = false;
            break;
        }
        kh_value(out, k) = (status == 0) ? kh_value(out, k) + 1 : 1;
    }
    PF_FREE(targets);
    return ret;
}

static int count_of(khash_t(count) *counts, uint32_t uid)
{
    khiter_t k = kh_get(count, counts, uid);
    return (k == kh_end(counts)) ? 0 : kh_value(counts, k);
}

static struct work_snapshot *snapshot_get(void)
{
    if(s_snapshot.valid && s_snapshot.tick == s_tick)
        return &s_snapshot;
    PERF_ENTER();

    if(!s_snapshot.pools) {
        s_snapshot.pools = kh_init(pool);
    }
    copy_pools(s_snapshot.pools);

    if(!s_snapshot.aimed) {
        s_snapshot.aimed = kh_init(count);
    }
    kh_clear(count, s_snapshot.aimed);
    vec_aimed_reset(&s_snapshot.aimed_cells);
    G_Harvester_ForEachAimed(snapshot_aimed, &s_snapshot);
    qsort(s_snapshot.aimed_cells.array, vec_size(&s_snapshot.aimed_cells), sizeof(struct aimed_node),
        compare_aimed_cells);
    s_snapshot.naimed_sorted = vec_size(&s_snapshot.aimed_cells);

    s_snapshot.sites_valid = false;
    s_snapshot.requests_valid = false;
    s_snapshot.ndemands = 0;
    s_snapshot.tick = s_tick;
    s_snapshot.valid = true;
    PERF_RETURN(&s_snapshot);
}

/* The snapshot's sites to be built and the crews for them, gathered the first time they are asked for in its tick */
static void snapshot_sites(struct work_snapshot *snap)
{
    if(snap->sites_valid)
        return;
    PERF_ENTER();

    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);
    if(!snap->builders) {
        snap->builders = kh_init(count);
    }
    bool counted = count_builders(snap->builders);
    snap->nsites = 0;
    for(int i = 0; i < vec_size(&sites) && snap->nsites < MAX_WORK_SITES; i++) {
        uint32_t uid = vec_AT(&sites, i);
        if(!unfinished_site(uid))
            continue;
        snap->sites[snap->nsites++] = (struct work_site){
            .uid = uid,
            .faction = G_GetFactionID(uid),
            .builders = counted ? count_of(snap->builders, uid) : G_Builder_CountOn(uid),
            .starved = site_starved(uid, &sites),
            .road = road_work(uid)
        };
    }
    vec_entity_destroy(&sites);

    count_crews(snap->crew);
    size_crews(snap, snap->crew_size);
    snap->sites_valid = true;
    PERF_RETURN_VOID();
}

/* The snapshot's requests, collected the first time they are asked for in its tick */
static const vec_request_t *snapshot_requests(struct work_snapshot *snap)
{
    if(snap->requests_valid)
        return &snap->requests;
    PERF_ENTER();
    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);
    vec_request_reset(&snap->requests);
    collect_requests(&snap->requests, &sites);
    vec_entity_destroy(&sites);
    snap->requests_valid = true;
    PERF_RETURN(&snap->requests);
}

static int aimed_at(const struct work_snapshot *snap, uint32_t node)
{
    khiter_t k = kh_get(count, snap->aimed, node);
    return (k == kh_end(snap->aimed)) ? 0 : kh_value(snap->aimed, k);
}

/* The gatherers bound for the patch of nodes about a point, so that a patch
 * fills before the next is worked */
static int aimed_in(const struct aimed_node *an, vec2_t at)
{
    if(distance(an->pos, at) > PATCH_RADIUS || !G_EntityExists(an->node))
        return 0;
    return an->count;
}

/* The first of the snapshot's sorted nodes not before the cell */
static size_t aimed_cell_first(const struct work_snapshot *snap, int cx, int cz)
{
    struct aimed_node key = (struct aimed_node){ .cx = cx, .cz = cz };
    size_t lo = 0, hi = snap->naimed_sorted;
    while(lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if(compare_aimed_cells(&vec_AT((vec_aimed_t*)&snap->aimed_cells, mid), &key) < 0) {
            lo = mid + 1;
        }else{
            hi = mid;
        }
    }
    return lo;
}

static int aimed_near(const struct work_snapshot *snap, vec2_t at)
{
    int ret = 0;
    int cx = patch_cell(at.x), cz = patch_cell(at.z);
    for(int dz = -1; dz <= 1; dz++) {
        for(size_t i = aimed_cell_first(snap, cx - 1, cz + dz); i < snap->naimed_sorted; i++) {
            const struct aimed_node *an = &vec_AT((vec_aimed_t*)&snap->aimed_cells, i);
            if(an->cz != cz + dz || an->cx > cx + 1)
                break;
            ret += aimed_in(an, at);
        }
    }
    for(size_t i = snap->naimed_sorted; i < vec_size(&snap->aimed_cells); i++) {
        ret += aimed_in(&vec_AT((vec_aimed_t*)&snap->aimed_cells, i), at);
    }
    return ret;
}

/* How many gatherers stand about a node at once: its rim in worker widths */
static int node_capacity(uint32_t node, float worker_radius)
{
    int limit = G_Resource_GetMaxGatherers(node);
    if(limit)
        return limit;
    float rim;
    if(G_FlagsGet(node) & ENTITY_FLAG_BUILDING) {
        struct obb obb;
        Entity_CurrentOBB(node, &obb, true);
        rim = 4.0f * (obb.half_lengths[0] + obb.half_lengths[2]);
    }else{
        rim = 2.0f * M_PI * (G_GetSelectionRadius(node) + worker_radius);
    }
    return MAX(1, (int)(rim / (2.0f * worker_radius + NODE_GAP)));
}

/* Whether the point lies within the home district's own territory */
static bool in_home_territory(int faction, int home, uint32_t node)
{
    float cost;
    return G_District_OfNode(faction, node, &cost) == home;
}

/* The node of the good to gather at: the nearest to the origin with room
 * about it, the gatherers already bound for one weighing against it, for
 * one that roams, only in a district that wants the good, and for one with
 * a home, only within its home's territory */
static struct node_memo *node_memo_slot(const char *rname, vec2_t origin, float radius)
{
    uint32_t h = 2166136261u;
    for(const char *c = rname; *c; c++) {
        h = (h ^ (uint8_t)*c) * 16777619u;
    }
    float key[3] = {origin.x, origin.z, radius};
    /* A byte at a time: the low bits of a product follow only the low bits of
     * its factors, which a round coordinate's are all clear */
    const uint8_t *bytes = (const uint8_t*)key;
    for(int i = 0; i < sizeof(key); i++) {
        h = (h ^ bytes[i]) * 16777619u;
    }
    /* Any of a set of slots holds it, so that one asked for at every tick
     * keeps its slot through a crowd of others asked for once */
    struct node_memo *set = &s_node_memo[(h % (NODE_MEMO_SLOTS / NODE_MEMO_WAYS)) * NODE_MEMO_WAYS];
    struct node_memo *ret = &set[0];
    for(int i = 0; i < NODE_MEMO_WAYS; i++) {
        struct node_memo *curr = &set[i];
        if(curr->used && curr->radius == radius && curr->origin.x == origin.x && curr->origin.z == origin.z
        && !strcmp(curr->rname, rname)) {
            ret = curr;
            break;
        }
        if(!curr->used || (ret->used && curr->asked < ret->asked)) {
            ret = curr;
        }
    }
    ret->asked = s_tick;
    return ret;
}

static bool node_memo_holds(const struct node_memo *m, const char *rname, vec2_t origin, float radius)
{
    if(!m->used || m->radius != radius || m->origin.x != origin.x || m->origin.z != origin.z)
        return false;
    if(strcmp(m->rname, rname))
        return false;
    return (m->tick == s_tick) || (m->nnodes == 0 && s_tick - m->tick < NODE_NONE_TICKS)
        || (s_tick - m->tick < NODE_HOLD_TICKS && m->changes == G_Resource_Changes(rname));
}

/* Keeps of the nodes those that can still be gathered from, as G_Harvester_ResourcesNear would find them */
static size_t still_nodes_of(const char *rname, size_t nnodes, uint32_t nodes[])
{
    size_t ret = 0;
    for(int i = 0; i < nnodes; i++) {
        uint32_t node = nodes[i];
        if(!G_EntityExists(node))
            continue;
        uint32_t flags = G_FlagsGet(node);
        if(!(flags & ENTITY_FLAG_RESOURCE) || (flags & (ENTITY_FLAG_ZOMBIE | ENTITY_FLAG_GARRISONED)))
            continue;
        if((flags & ENTITY_FLAG_BUILDING) && !G_Building_IsCompleted(node))
            continue;
        if(G_Resource_IsReplenishing(node) || G_Resource_GetDormant(node) || strcmp(G_Resource_GetName(node), rname))
            continue;
        nodes[ret++] = node;
    }
    return ret;
}

static const struct good_listing *good_listing(const char *rname)
{
    struct good_listing *ret = NULL;
    for(int i = 0; i < s_nlistings; i++) {
        if(!strcmp(s_listings[i].rname, rname)) {
            ret = &s_listings[i];
            break;
        }
    }
    uint32_t changes = G_Resource_Changes(rname);
    if(ret && ret->changes == changes)
        return ret;
    if(!ret && s_nlistings == MAX_LISTINGS)
        return NULL;
    if(!ret) {
        ret = &s_listings[s_nlistings++];
        pf_strlcpy(ret->rname, rname, sizeof(ret->rname));
    }
    ret->changes = changes;
    ret->listed = true;
    ret->nnodes = 0;

    vec_entity_t all;
    vec_entity_init(&all);
    G_Resource_GetAllNamed(rname, &all);
    for(int i = 0; i < vec_size(&all); i++) {
        uint32_t uid = vec_AT(&all, i);
        uint32_t flags = G_FlagsGet(uid);
        if(!(flags & ENTITY_FLAG_RESOURCE) || (flags & ENTITY_FLAG_ZOMBIE))
            continue;
        if(ret->nnodes == NODE_MEMO_NODES) {
            ret->listed = false;
            break;
        }
        ret->nodes[ret->nnodes] = uid;
        ret->pos[ret->nnodes] = G_Pos_GetXZ(uid);
        ret->moves[ret->nnodes] = !!(flags & ENTITY_FLAG_MOVABLE);
        ret->nnodes++;
    }
    vec_entity_destroy(&all);
    return ret;
}

/* The nodes of the good about the point, as G_Harvester_ResourcesNear finds
 * them, which reads no more of the worker than its place, left out of it */
static size_t nodes_near(uint32_t uid, vec2_t origin, const char *rname, float radius,
                         size_t maxout, uint32_t out[])
{
    const struct good_listing *listing = good_listing(rname);
    if(listing && listing->listed) {
        size_t ret = 0;
        for(int i = 0; i < listing->nnodes && ret < maxout; i++) {
            uint32_t node = listing->nodes[i];
            if(listing->moves[i] && !G_EntityExists(node))
                continue;
            vec2_t pos = listing->moves[i] ? G_Pos_GetXZ(node) : listing->pos[i];
            if(G_Pos_InCircle(pos, origin, radius)) {
                out[ret++] = node;
            }
        }
        return still_nodes_of(rname, ret, out);
    }

    struct node_memo *m = node_memo_slot(rname, origin, radius);
    if(!node_memo_holds(m, rname, origin, radius)) {
        pf_strlcpy(m->rname, rname, sizeof(m->rname));
        m->origin = origin;
        m->radius = radius;
        m->tick = s_tick;
        m->changes = G_Resource_Changes(rname);
        m->checked = s_tick;
        m->used = true;
        m->nnodes = G_Harvester_ResourcesNear(uid, origin, rname, radius, NODE_MEMO_NODES, m->nodes);
    }
    if(m->checked != s_tick) {
        m->checked = s_tick;
        m->nnodes = still_nodes_of(rname, m->nnodes, m->nodes);
    }
    size_t ret = MIN(m->nnodes, maxout);
    memcpy(out, m->nodes, ret * sizeof(uint32_t));
    return ret;
}

/* A radius about any point of the map that takes in the whole of it */
static float map_span(void)
{
    struct map_resolution res;
    M_NavGetResolution(G_GetMap(), &res);
    return res.field_w * res.chunk_w + res.field_h * res.chunk_h;
}

/* Whether loads from the node are worth the walk to the nearest store with
 * room: always for a good the realm is short of */
static bool haul_worth(int faction, uint32_t node, const char *rname, struct work_snapshot *snap)
{
    const struct good_demand *demand = good_demand_get(snap, faction, rname);
    return !demand || !demand->stocked || G_Resource_DropDistance(node, faction) <= HAUL_MAX;
}

static uint32_t best_resource_within(uint32_t uid, vec2_t origin, const char *rname, float radius,
                                     bool roams, int home, struct work_snapshot *snap, float *out_score)
{
    uint32_t nodes[512];
    float scores[512];
    size_t nnodes = nodes_near(uid, origin, rname, radius, ARR_SIZE(nodes), nodes);
    float worker_radius = G_GetSelectionRadius(uid);
    int faction = G_GetFactionID(uid);
    const struct automation_state *astate = astate_get(uid);
    bool pinned = astate && !strcmp(astate->pinned, rname);
    bool crowded = false, cut_off = false, far = false;

    for(int i = 0; i < nnodes; i++) {
        if(roams && node_weight(faction, nodes[i], rname) <= 0.0f) {
            scores[i] = INFINITY;
            continue;
        }
        if(home && !in_home_territory(faction, home, nodes[i])) {
            scores[i] = INFINITY;
            continue;
        }
        /* A resource with only so many places counts those holding one, away with a load or at a meal too */
        int aimed = G_Resource_GetMaxGatherers(nodes[i]) ? G_Harvester_PlacesHeld(nodes[i], uid)
                                                         : aimed_at(snap, nodes[i]);
        if(aimed >= node_capacity(nodes[i], worker_radius)) {
            scores[i] = INFINITY;
            crowded = true;
            continue;
        }
        if(!pinned && !haul_worth(faction, nodes[i], rname, snap)) {
            scores[i] = INFINITY;
            far = true;
            continue;
        }
        vec2_t at = G_Pos_GetXZ(nodes[i]);
        scores[i] = distance(at, origin) + CROWD_SLACK * aimed_near(snap, at);
    }
    for(int tries = 0; tries < nnodes; tries++) {
        int best = -1;
        for(int i = 0; i < nnodes; i++) {
            if(scores[i] < INFINITY && (best == -1 || scores[i] < scores[best]))
                best = i;
        }
        if(best == -1)
            break;
        if(G_Harvester_ResourceReachable(uid, nodes[best])) {
            struct sval setting;
            if(Settings_Get("pf.debug.log_perf_csv", &setting) == SS_OKAY && setting.as_bool) {
                fprintf(stdout, "[auto-node] %u,%u,%.1f,%d,%d,%d\n", uid, nodes[best], scores[best],
                    aimed_at(snap, nodes[best]), node_capacity(nodes[best], worker_radius), (int)nnodes);
            }
            *out_score = scores[best];
            return nodes[best];
        }
        scores[best] = INFINITY;
        cut_off = true;
    }
    s_node_why = cut_off ? "cut_off" : crowded ? "crowded" : far ? "far_store" : "no_node";
    return NULL_UID;
}

/* The best node within 'radius' of the origin, looked for in rings that grow
 * out from it: a node's score is never under its distance, so one scoring
 * within a ring is the best of the whole circle, and the farther rings,
 * which hold most of the town about them, are searched only when the nearer
 * have nothing for the worker
 */
static uint32_t best_resource(uint32_t uid, vec2_t origin, const char *rname, float radius,
                              bool roams, int home, struct work_snapshot *snap)
{
    /* The place the worker holds, while there is something to gather there */
    uint32_t own = G_Harvester_Place(uid);
    if(own != NULL_UID && !strcmp(G_Resource_GetName(own), rname) && G_Resource_GetAmount(own) > 0
    && !G_Resource_GetDormant(own) && (!home || in_home_territory(G_GetFactionID(uid), home, own)))
        return own;

    float ring = MIN(radius, NODE_RING_FIRST);
    while(true) {
        float score = INFINITY;
        uint32_t ret = best_resource_within(uid, origin, rname, ring, roams, home, snap, &score);
        if(ret != NULL_UID && (score <= ring || ring >= radius))
            return ret;
        if(ring >= radius)
            return NULL_UID;
        ring = MIN(radius, ring * 2.0f);
    }
}

/* Whether one of the hub cluster's buildings takes the good into its stores */
static bool hub_takes(int hub, const char *rname)
{
    uint32_t members[64];
    size_t nmembers = G_Cluster_Members(hub, ARR_SIZE(members), members);
    for(int i = 0; i < nmembers; i++) {
        if(G_StorageSite_Accepts(members[i], rname) && G_StorageSite_GetCapacity(members[i], rname) > 0)
            return true;
    }
    return false;
}

/* Where a worker's gathering is reckoned from, so that the nodes nearest the
 * hub are worked first wherever the worker stands: its home's hub, else the
 * hub of the district it is in where that takes the good, else itself */
static vec2_t gather_origin(uint32_t uid, const struct automation_state *astate, const char *rname)
{
    vec2_t pos = G_Pos_GetXZ(uid);
    int hub = astate->home_district ? astate->home_district : G_District_Of(uid);
    if(hub == 0)
        return pos;
    uint32_t anchor = G_Cluster_Anchor(hub);
    if(anchor == NULL_UID || !G_EntityExists(anchor))
        return pos;
    if(astate->home_district == 0 && !hub_takes(hub, rname))
        return pos;
    return G_Pos_GetXZ(anchor);
}

/* The node a worker would gather the good at: the best within the realm's
 * reach of its hub, in a district that wants it for one that roams, else for
 * one of no district pinned to the good or where the realm lets it roam far,
 * the nearest however far */
static uint32_t gather_node(uint32_t uid, const struct automation_state *astate, const char *rname,
                            struct work_snapshot *snap)
{
    int faction = G_GetFactionID(uid);
    vec2_t origin = gather_origin(uid, astate, rname);
    bool pinned = !strcmp(astate->pinned, rname);
    bool roams = (astate->home_district == 0 && !pinned);
    uint32_t ret = best_resource(uid, origin, rname, option(faction, OPT_REACH), roams,
        astate->home_district, snap);
    if(ret == NULL_UID && astate->home_district == 0
    && (pinned || option(faction, OPT_ROAM_FAR) != 0.0f)) {
        ret = best_resource(uid, origin, rname, map_span(), roams, 0, snap);
        if(ret == NULL_UID && !strcmp(s_node_why, "no_node"))
            s_node_why = "none_left";
    }
    return ret;
}

static struct good_demand *demand_find(struct work_snapshot *snap, int faction, const char *rname)
{
    for(int i = 0; i < snap->ndemands; i++) {
        struct good_demand *curr = &snap->demands[i];
        if(curr->faction == faction && !strcmp(curr->rname, rname))
            return curr;
    }
    return NULL;
}

/* What the faction's stores could still take of the good */
static int stores_room(int faction, const char *rname)
{
    /* A class has room while any of its goods has */
    const struct good_class *cls = class_named(rname);
    if(cls) {
        int ret = 0;
        for(int i = 0; i < cls->n; i++) {
            ret = MAX(ret, stores_room(faction, cls->members[i]));
        }
        return ret;
    }
    return G_StorageSite_GetFactionCapacity(faction, rname) - G_StorageSite_GetFactionStored(faction, rname);
}

static bool node_of_good(uint32_t uid, void *arg)
{
    const char *rname = arg;
    uint32_t flags = G_FlagsGet(uid);
    if(!(flags & ENTITY_FLAG_RESOURCE) || (flags & ENTITY_FLAG_ZOMBIE))
        return false;
    if(G_Resource_GetDormant(uid) || G_Resource_GetAmount(uid) <= 0)
        return false;
    return !strcmp(G_Resource_GetName(uid), rname);
}

/* What one gatherer brings in of the good a minute from the node: the walk
 * to the store and back with a load, and the swings for it */
static float node_rate(uint32_t node, int faction)
{
    float dist = G_Resource_DropDistance(node, faction);
    if(dist >= INFINITY)
        return 0.0f;
    float trip_s = 2.0f * dist / WORKER_SPEED + GATHER_LOAD * GATHER_S_PER_UNIT;
    return GATHER_LOAD * 60.0f / trip_s;
}

/* Of goods a site eats in one another's stead, the one its draw is gathered
 * as: the one the realm's stores have most to spare of, those eaten first
 * before the rest, else the one with a node nearest the site
 */
static const char *gathered_member(int faction, uint32_t site, size_t nmembers, const char **members,
                                   const vec_entity_t *sites)
{
    const char *ret = members[0];
    int best = -1;
    bool best_first = false;
    for(size_t m = 0; m < nmembers; m++) {
        int spare = faction_spare(sites, faction, members[m]);
        bool first = eaten_first(members[m]) && spare > 0;
        if(best_first && !first)
            continue;
        if(spare > best || (first && !best_first)) {
            best_first = first;
            best = spare;
            ret = members[m];
        }
    }
    if(best > 0)
        return ret;
    float nearest = INFINITY;
    vec2_t at = G_Pos_GetXZ(site);
    for(size_t m = 0; m < nmembers; m++) {
        uint32_t node = G_Pos_NearestWithPred(at, node_of_good, (void*)members[m], option(faction, OPT_REACH));
        if(node == NULL_UID)
            continue;
        float dist = distance(G_Pos_GetXZ(node), at);
        if(dist < nearest) {
            nearest = dist;
            ret = members[m];
        }
    }
    return ret;
}

/* What the faction's buildings eat of the good between them, a minute */
static float realm_draw(int faction, const char *rname, const vec_entity_t *sites)
{
    float ret = 0.0f;
    for(int i = 0; i < vec_size(sites); i++) {
        uint32_t site = vec_AT(sites, i);
        if(G_EntityIsZombie(site) || !is_representative(site) || G_GetFactionID(site) != faction)
            continue;
        float rate = G_StorageSite_GetDraw(site, rname);
        if(rate <= 0.0f)
            continue;
        const char *members[MAX_RESOURCES];
        size_t nmembers = G_StorageSite_DrawMembers(site, rname, ARR_SIZE(members), members);
        if(nmembers > 1 && strcmp(gathered_member(faction, site, nmembers, members, sites), rname))
            continue;
        ret += rate;
    }
    return ret;
}

/* What the gatherers bring in against what their nodes were reckoned to
 * yield, so that the reckoning learns from the realm's own pace */
static float rate_fix(int faction, const char *rname, const struct work_snapshot *snap)
{
    const struct good_priority *realm = priority_get(faction, 0, rname, false);
    if(!realm || realm->gatherer_s < MIN_RATE_SAMPLE_S || realm->gathered <= 0.0f)
        return 1.0f;
    float predicted = 0.0f;
    int aimed = 0;
    uint32_t node;
    uint32_t count;
    kh_foreach(snap->aimed, node, count, {
        if(!G_EntityExists(node) || G_EntityIsZombie(node) || strcmp(G_Resource_GetName(node), rname))
            continue;
        predicted += count * node_rate(node, faction);
        aimed += count;
    });
    if(aimed == 0 || predicted <= 0.0f)
        return 1.0f;
    float fix = gatherer_rate(realm) / (predicted / aimed);
    return MAX(RATE_FIX_MIN, MIN(fix, RATE_FIX_MAX));
}

/* How many gatherers the realm's draw of the good takes: the nodes nearest
 * its stores first, each up to its rim, a far patch asking more of them */
static int gatherers_for_draw_now(int faction, const char *rname, const struct work_snapshot *snap)
{
    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);
    spare_hold();
    float draw = realm_draw(faction, rname, &sites);
    spare_release();
    if(draw <= 0.0f) {
        vec_entity_destroy(&sites);
        return 0;
    }
    float fix = rate_fix(faction, rname, snap);

    uint32_t nodes[512];
    float rates[512];
    size_t nnodes = 0;
    float reach = option(faction, OPT_REACH);
    struct node_at listed[ARR_SIZE(nodes)];
    size_t nlisted;
    bool all_listed = nodes_listed(rname, ARR_SIZE(listed), listed, &nlisted);
    for(int i = 0; i < vec_size(&sites) && nnodes < ARR_SIZE(nodes); i++) {
        uint32_t site = vec_AT(&sites, i);
        if(G_EntityIsZombie(site) || G_GetFactionID(site) != faction || G_StorageSite_GetUseAlt(site))
            continue;
        if(!G_StorageSite_Accepts(site, rname) || G_StorageSite_GetCapacity(site, rname) <= 0)
            continue;
        uint32_t found[512];
        size_t nfound = all_listed
            ? nodes_in_circle(listed, nlisted, G_Pos_GetXZ(site), reach, ARR_SIZE(found), found)
            : G_Pos_EntsInCircleWithPred(G_Pos_GetXZ(site), reach, found, ARR_SIZE(found),
                node_of_good, (void*)rname);
        for(size_t j = 0; j < nfound && nnodes < ARR_SIZE(nodes); j++) {
            bool seen = false;
            for(size_t k = 0; k < nnodes; k++) {
                if(nodes[k] == found[j]) {
                    seen = true;
                    break;
                }
            }
            if(seen)
                continue;
            nodes[nnodes] = found[j];
            rates[nnodes] = node_rate(found[j], faction) * fix;
            nnodes++;
        }
    }
    vec_entity_destroy(&sites);

    int workers = 0;
    float left = draw;
    for(size_t tries = 0; tries < nnodes && left > 0.0f; tries++) {
        int best = -1;
        for(size_t i = 0; i < nnodes; i++) {
            if(rates[i] > 0.0f && (best == -1 || rates[i] > rates[best]))
                best = i;
        }
        if(best == -1)
            break;
        int rim = node_capacity(nodes[best], WORKER_RADIUS);
        int n = MIN(rim, (int)ceilf(left / rates[best]));
        workers += n;
        left -= n * rates[best];
        rates[best] = 0.0f;
    }
    if(left > 0.0f) {
        workers += (int)ceilf(left / GATHERER_RATE);
    }
    return workers;
}

/* The draw's gatherers as last reckoned, held a second or two: the stores,
 * the nodes about them and the pace it is reckoned from change by the
 * second, and it is asked for by the tick */
static int gatherers_for_draw(int faction, const char *rname, const struct work_snapshot *snap)
{
    struct draw_memo *free_slot = NULL, *oldest = &s_draw_memo[0];
    for(int i = 0; i < ARR_SIZE(s_draw_memo); i++) {
        struct draw_memo *curr = &s_draw_memo[i];
        /* The slots outlast one another by a tick or more, so that the goods are not all reckoned in one */
        bool fresh = curr->used && s_tick - curr->tick < RATE_SAMPLE_TICKS + (i * 7) % RATE_SAMPLE_TICKS;
        if(fresh && curr->faction == faction && !strcmp(curr->rname, rname))
            return curr->gatherers;
        if(!fresh && !free_slot) {
            free_slot = curr;
        }
        if(curr->tick < oldest->tick) {
            oldest = curr;
        }
    }
    struct draw_memo *slot = free_slot ? free_slot : oldest;
    pf_strlcpy(slot->rname, rname, sizeof(slot->rname));
    slot->faction = faction;
    slot->tick = s_tick;
    slot->used = true;
    slot->gatherers = gatherers_for_draw_now(faction, rname, snap);
    return slot->gatherers;
}

/* A good counts as stocked only once its stock has stood a while above its
 * target and the band over it, so that a stock at the line does not send
 * its gatherers back and forth */
static bool stocked_held(int faction, const char *rname, int surplus, int shortfall, int target)
{
    int band = (int)(target * option(faction, OPT_STOCK_BAND));
    bool raw = stocked(surplus, shortfall, target + band);
    struct good_priority *realm = priority_get(faction, 0, rname, true);
    if(!realm)
        return raw;
    if(!raw) {
        realm->stocked_since = 0;
        return false;
    }
    if(realm->stocked_since == 0) {
        realm->stocked_since = s_tick;
    }
    return s_tick - realm->stocked_since >= STOCKED_HOLD_TICKS;
}

/* How long the good in store, with those eaten in its stead, lasts the realm's
 * draw of them: bushes and game feed the one tavern, and only wheat the mill */
static float stock_minutes(int faction, const char *rname)
{
    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);
    const char *seen[MAX_RESOURCES] = {rname};
    size_t nseen = 1;
    float draw = 0.0f;
    for(int i = 0; i < vec_size(&sites); i++) {
        uint32_t site = vec_AT(&sites, i);
        if(G_EntityIsZombie(site) || !is_representative(site) || G_GetFactionID(site) != faction)
            continue;
        float rate = G_StorageSite_GetDraw(site, rname);
        if(rate <= 0.0f)
            continue;
        draw += rate;
        const char *members[MAX_RESOURCES];
        size_t nmembers = G_StorageSite_DrawMembers(site, rname, ARR_SIZE(members), members);
        for(size_t m = 0; m < nmembers; m++) {
            bool known = false;
            for(size_t k = 0; k < nseen; k++) {
                known = known || !strcmp(seen[k], members[m]);
            }
            if(!known && nseen < ARR_SIZE(seen)) {
                seen[nseen++] = members[m];
            }
        }
    }
    vec_entity_destroy(&sites);
    if(draw <= 0.0f)
        return NO_DRAW_MINUTES;
    int stored = 0;
    for(size_t k = 0; k < nseen; k++) {
        stored += MAX(G_StorageSite_GetFactionStored(faction, seen[k]), 0);
    }
    return stored / MAX(draw, 1.0f);
}

static struct good_demand *good_demand_get(struct work_snapshot *snap, int faction, const char *rname)
{
    struct good_demand *found = demand_find(snap, faction, rname);
    if(found)
        return found;
    if(snap->ndemands == MAX_DEMANDS)
        return NULL;

    int surplus, shortfall;
    G_Automation_Balance(faction, rname, &surplus, &shortfall);
    int target = stock_target(faction, rname);

    struct good_demand *ret = &snap->demands[snap->ndemands++];
    *ret = (struct good_demand){
        .faction = faction,
        .target = target,
        .need = resource_need(faction, rname, snapshot_requests(snap)),
        .workers = G_Harvester_CountGathering(faction, rname),
        .wanted = gatherers_allowed(faction, rname,
            gatherers_wanted(surplus, shortfall, target,
                MAX(gatherers_for_rate(faction, rname), gatherers_for_draw(faction, rname, snap)))),
        .surplus = surplus,
        .shortfall = shortfall,
        .stocked = stocked_held(faction, rname, surplus, shortfall, target),
        .stock_minutes = stock_minutes(faction, rname)
    };
    pf_strlcpy(ret->rname, rname, sizeof(ret->rname));
    return ret;
}

/* The demand of a class is its members' together: one base need, and
 * stocked only when every member is */
static struct good_demand *class_demand_get(struct work_snapshot *snap, int faction, const struct good_class *cls)
{
    struct good_demand *found = demand_find(snap, faction, cls->name);
    if(found)
        return found;
    struct good_demand sum = (struct good_demand){ .faction = faction, .stocked = true };
    int nmembers = 0;
    for(int i = 0; i < cls->n; i++) {
        struct good_demand *curr = good_demand_get(snap, faction, cls->members[i]);
        if(!curr)
            continue;
        sum.target += curr->target;
        sum.need += curr->need;
        sum.workers += curr->workers;
        sum.wanted += curr->wanted;
        sum.surplus += curr->surplus;
        sum.shortfall += curr->shortfall;
        sum.stocked = sum.stocked && curr->stocked;
        nmembers++;
    }
    if(nmembers == 0 || snap->ndemands == MAX_DEMANDS)
        return NULL;
    sum.need -= (nmembers - 1) * BASE_NEED;
    struct good_demand *ret = &snap->demands[snap->ndemands++];
    *ret = sum;
    pf_strlcpy(ret->rname, cls->name, sizeof(ret->rname));
    return ret;
}

/* The demand of a good, or of the class it belongs to */
static struct good_demand *demand_get(struct work_snapshot *snap, int faction, const char *rname)
{
    const struct good_class *cls = class_named(rname);
    if(!cls) {
        cls = class_of(rname);
    }
    if(cls)
        return class_demand_get(snap, faction, cls);
    return good_demand_get(snap, faction, rname);
}

static const struct good_class *class_named(const char *name)
{
    for(int i = 0; i < s_nclasses; i++) {
        if(!strcmp(s_classes[i].name, name))
            return &s_classes[i];
    }
    return NULL;
}

/* Whether the worker is pinned to the good or to the class it belongs to */
static bool pinned_to(const struct automation_state *astate, const char *rname)
{
    if(!strcmp(astate->pinned, rname))
        return true;
    const struct good_class *cls = class_named(astate->pinned);
    return cls && cls == class_of(rname);
}

static const struct good_class *class_of(const char *rname)
{
    for(int i = 0; i < s_nclasses; i++) {
        for(int j = 0; j < s_classes[i].n; j++) {
            if(!strcmp(s_classes[i].members[j], rname))
                return &s_classes[i];
        }
    }
    return NULL;
}

/* The goods a worker could gather with the members of each class folded into
 * the class, in the place of the first of them; a pinned good stays its own */
static size_t fold_classes(const char *candidates[], size_t n)
{
    size_t ret = 0;
    for(int i = 0; i < n; i++) {
        const struct good_class *cls = class_of(candidates[i]);
        const char *name = cls ? cls->name : candidates[i];
        bool seen = false;
        for(int j = 0; j < ret; j++) {
            if(!strcmp(candidates[j], name)) {
                seen = true;
                break;
            }
        }
        if(!seen) {
            candidates[ret++] = name;
        }
    }
    return ret;
}

static float gather_speed_for(uint32_t uid, const char *name)
{
    const struct good_class *cls = class_named(name);
    if(!cls)
        return G_Harvester_GetGatherSpeed(uid, name);
    float ret = 0.0f;
    for(int i = 0; i < cls->n; i++) {
        ret = MAX(ret, G_Harvester_GetGatherSpeed(uid, cls->members[i]));
    }
    return ret;
}

/* The weight of a good, or the highest of a class's members' */
static float weight_for(int faction, int district, bool roams, const char *name)
{
    const struct good_class *cls = class_named(name);
    if(!cls)
        return roams ? top_weight(faction, name) : good_weight(faction, district, name);
    float ret = -1.0f;
    for(int i = 0; i < cls->n; i++) {
        float curr = roams ? top_weight(faction, cls->members[i]) : good_weight(faction, district, cls->members[i]);
        ret = MAX(ret, curr);
    }
    return ret;
}

/* How far the worker would go for a member of a class, the crowd about its node
 * and the minutes of it in store weighing against it; INFINITY for none to gather */
static float member_cost(uint32_t uid, const struct automation_state *astate, const char *rname,
                         struct work_snapshot *snap, uint32_t *out_node)
{
    int faction = G_GetFactionID(uid);
    if(G_Harvester_GetGatherSpeed(uid, rname) <= 0.0f)
        return INFINITY;
    struct good_demand *raw = good_demand_get(snap, faction, rname);
    if(!raw || raw->stocked)
        return INFINITY;
    if(!place_left(faction, rname) && !holds_place_of(uid, rname))
        return INFINITY;
    uint32_t node = gather_node(uid, astate, rname, snap);
    if(node == NULL_UID)
        return INFINITY;
    *out_node = node;
    vec2_t origin = gather_origin(uid, astate, rname);
    return distance(G_Pos_GetXZ(node), origin) + CROWD_SLACK * aimed_at(snap, node)
         + STOCK_MINUTE_SLACK * raw->stock_minutes;
}

/* The nearest node of any member of the class the worker can gather and that
 * is not stocked, the crowds about the nodes and the stock of the good weighing
 * against them */
static uint32_t class_node(uint32_t uid, const struct automation_state *astate, const struct good_class *cls,
                           struct work_snapshot *snap, const char **out_good)
{
    uint32_t ret = NULL_UID;
    float best = INFINITY;
    for(int i = 0; i < cls->n; i++) {
        uint32_t node = NULL_UID;
        float cost = member_cost(uid, astate, cls->members[i], snap, &node);
        if(cost < best) {
            best = cost;
            ret = node;
            *out_good = cls->members[i];
        }
    }
    return ret;
}

/* Whether another member of the worker's class is well behind his own: fruit
 * piling up at the nearest bushes does nothing for a mill out of wheat */
static bool member_wanted_more(uint32_t uid, const struct automation_state *astate, struct work_snapshot *snap,
                               const char *rname)
{
    const struct good_class *cls = class_of(rname);
    if(!cls)
        return false;
    uint32_t node = NULL_UID;
    float own = member_cost(uid, astate, rname, snap, &node);
    for(int i = 0; i < cls->n; i++) {
        if(!strcmp(cls->members[i], rname))
            continue;
        float cost = member_cost(uid, astate, cls->members[i], snap, &node);
        if(cost < INFINITY && cost + MEMBER_BAND < own)
            return true;
    }
    return false;
}

static uint32_t node_for(uint32_t uid, const struct automation_state *astate, const char *name,
                         struct work_snapshot *snap, const char **out_good)
{
    const struct good_class *cls = class_named(name);
    s_node_why = "no_node";
    if(cls)
        return class_node(uid, astate, cls, snap, out_good);
    *out_good = name;
    return gather_node(uid, astate, name, snap);
}

/* Why the nearest unfinished site, if any, took no builder */
static void note_passed_site(uint32_t uid, struct work_snapshot *snap, vec2_t pos, int faction, int district)
{
    snapshot_sites(snap);
    struct work_site *nearest = NULL;
    float best = 0.0f;
    for(int i = 0; i < snap->nsites; i++) {
        struct work_site *curr = &snap->sites[i];
        if(curr->faction != faction || !unfinished_site(curr->uid))
            continue;
        if(district && G_District_Of(curr->uid) != district)
            continue;
        float dist = distance(G_Pos_GetXZ(curr->uid), pos);
        if(nearest == NULL || dist < best) {
            nearest = curr;
            best = dist;
        }
    }
    if(nearest == NULL) {
        trace_note(uid, "build", "skipped", "no_site", NULL, NULL_UID);
        return;
    }
    const char *why = (best > WORK_RADIUS) ? "far"
                    : nearest->starved ? "no_material"
                    : "crewed";
    trace_note(uid, "build", "skipped", why, NULL, nearest->uid);
}

/* Gives the worker building, else gathering; a spare one, with no other work,
 * builds past its pool's share and does not gather */
static bool try_assign_work(uint32_t uid, struct automation_state *astate, bool spare)
{
    /* Held in a building, as a defender or to be made into something else */
    if(G_FlagsGet(uid) & ENTITY_FLAG_GARRISONED) {
        trace_note(uid, "work", "skipped", "inside", NULL, NULL_UID);
        return false;
    }
    if(!astate->automatic_work) {
        trace_note(uid, "work", "skipped", "manual", NULL, NULL_UID);
        return false;
    }
    if(astate->mobilized) {
        trace_note(uid, "work", "skipped", "mobilized", NULL, NULL_UID);
        return false;
    }
    if(G_Provision_WantsFood(uid)) {
        trace_note(uid, "work", "skipped", "hungry", NULL, NULL_UID);
        return false;
    }

    uint32_t flags = G_FlagsGet(uid);
    int faction = G_GetFactionID(uid);
    vec2_t pos = work_origin(uid, astate);
    struct work_snapshot *snap = snapshot_get();

    bool crew = in_crew(astate);
    if((flags & ENTITY_FLAG_BUILDER) && astate->pinned[0] && !build_pinned(astate)) {
        trace_note(uid, "build", "skipped", "pinned", astate->pinned, NULL_UID);
    }else if((flags & ENTITY_FLAG_BUILDER) && crew && crew_full(snap, faction)) {
        trace_note(uid, "build", "skipped", "crew_full", NULL, NULL_UID);
    }else if((flags & ENTITY_FLAG_BUILDER) && !spare && share_full(snap, uid, astate, SHARE_BUILD)) {
        trace_note(uid, "build", "skipped", "share", NULL, NULL_UID);
    }else if(flags & ENTITY_FLAG_BUILDER) {
        /* Builders spread over the sites that can be worked on; one waiting on its 
         * materials gets one to found it, and the rest gather and carry them */
        struct work_site *site = pick_site(snap, pos, faction, astate->home_district);
        if(site) {
            G_Duty_TagNext(uid, by_of(astate));
        }
        if(site && G_Builder_Build(uid, site->uid)) {
            trace_note(uid, "build", "taken", "site", NULL, site->uid);
            site->builders++;
            if(crew) {
                snap->crew[faction]++;
            }
            share_taken(snap, uid, astate, SHARE_BUILD);
            return true;
        }
        if(site) {
            trace_note(uid, "build", "failed", "unreachable", NULL, site->uid);
        }else{
            note_passed_site(uid, snap, pos, faction, astate->home_district);
        }
    }

    if(!(flags & ENTITY_FLAG_HARVESTER))
        return false;
    /* A load left in hand is brought in before anything else */
    if(G_Harvester_GetCurrTotalCarry(uid)) {
        bool ret = G_Harvester_BringInLoad(uid, NULL_UID, false);
        trace_note(uid, "load", ret ? "taken" : "failed", "in_hand", NULL, NULL_UID);
        return ret;
    }
    if(build_pinned(astate)) {
        trace_note(uid, "gather", "skipped", "build_pin", NULL, NULL_UID);
        return false;
    }
    if(posts_pinned(astate)) {
        trace_note(uid, "gather", "skipped", "posts_pin", NULL, NULL_UID);
        return false;
    }

    const char *candidates[MAX_RESOURCES];
    size_t ncandidates;
    if(astate->pinned[0]) {
        candidates[0] = astate->pinned;
        ncandidates = 1;
    }else{
        ncandidates = G_Harvester_GetGatherable(uid, ARR_SIZE(candidates), candidates);
        ncandidates = fold_classes(candidates, ncandidates);
    }
    if(ncandidates == 0)
        return false;

    /* Most wanted per worker already at it, weighted by how fast this one
     * gathers it, so that a specialist keeps to his trade, and by how much 
     * the realm or the worker's district favours it. One of no district goes
     * by the district of the node it would gather at */
    int district = work_district(uid, astate);
    float scores[MAX_RESOURCES];
    struct good_demand *demands[MAX_RESOURCES];
    const char *why[MAX_RESOURCES];
    uint32_t nodes[MAX_RESOURCES];
    bool searched[MAX_RESOURCES];
    /* The good of the node found, which for a class is one of its members' */
    const char *goods[MAX_RESOURCES];
    for(int i = 0; i < ncandidates; i++) {
        demands[i] = demand_get(snap, faction, candidates[i]);
        bool pinned = !strcmp(astate->pinned, candidates[i]);
        bool roams = (astate->home_district == 0 && !pinned);
        float weight = weight_for(faction, district, roams, candidates[i]);
        nodes[i] = NULL_UID;
        searched[i] = false;
        goods[i] = candidates[i];
        if(!pinned && !class_named(candidates[i]) && !place_left(faction, candidates[i])
        && !holds_place_of(uid, candidates[i])) {
            scores[i] = -1.0f;
            why[i] = "crowded";
            continue;
        }
        if(roams && demands[i] && demands[i]->workers < (int)ceilf(demands[i]->wanted * MAX(weight, 1.0f))) {
            nodes[i] = node_for(uid, astate, candidates[i], snap, &goods[i]);
            searched[i] = true;
            weight = (nodes[i] != NULL_UID) ? node_weight(faction, nodes[i], goods[i])
                                            : good_weight(faction, district, goods[i]);
        }
        if(!pinned && weight <= 0.0f) {
            scores[i] = -1.0f;
            why[i] = "not_wanted";
            continue;
        }
        int wanted = demands[i] ? (int)ceilf(demands[i]->wanted * MAX(weight, 1.0f)) : 0;
        /* With no room left in the stores but for the loads of those at it
         * already, nobody goes for one more; a spare worker, with nothing else
         * to do, goes on past the count wanted while the stores have room */
        bool room = demands[i] && stores_room(faction, candidates[i]) >= GATHER_LOAD * (1 + demands[i]->workers);
        if(!demands[i] || !room) {
            scores[i] = -1.0f;
            why[i] = demands[i] ? "full" : "enough";
            continue;
        }
        if(!pinned && !spare && demands[i]->workers >= wanted) {
            scores[i] = -1.0f;
            why[i] = demands[i]->stocked ? "stocked" : "enough";
            continue;
        }
        if(!pinned && spare && demands[i]->workers >= wanted + spare_places(faction, demands[i])) {
            scores[i] = -1.0f;
            why[i] = "plenty";
            continue;
        }
        scores[i] = weight * demands[i]->need * gather_speed_for(uid, candidates[i]) 
                  / (1.0f + demands[i]->workers);
        why[i] = "lower";

        /* The nearer work comes first, a good further out once that is taken */
        if(!searched[i]) {
            nodes[i] = node_for(uid, astate, candidates[i], snap, &goods[i]);
            searched[i] = true;
        }
        if(nodes[i] == NULL_UID) {
            scores[i] = -1.0f;
            why[i] = s_node_why;
            continue;
        }
        float dist = distance(G_Pos_GetXZ(nodes[i]), gather_origin(uid, astate, goods[i]));
        scores[i] /= 1.0f + option(faction, OPT_BREADTH) * dist / BREADTH_SCALE;
    }
    float ranks[MAX_RESOURCES];
    memcpy(ranks, scores, sizeof(float) * ncandidates);
    int chosen = -1;

    for(int tries = 0; tries < ncandidates; tries++) {
        int best = -1;
        for(int i = 0; i < ncandidates; i++) {
            if(scores[i] < 0.0f)
                continue;
            if(best == -1 || scores[i] > scores[best])
                best = i;
        }
        if(best == -1)
            break;
        bool pinned = !strcmp(astate->pinned, candidates[best]);
        bool roams = (astate->home_district == 0 && !pinned);
        uint32_t node = searched[best] ? nodes[best] : node_for(uid, astate, candidates[best], snap, &goods[best]);
        if(node != NULL_UID && roams && node_weight(faction, node, goods[best]) <= 0.0f) {
            why[best] = "not_wanted";
            scores[best] = -1.0f;
            continue;
        }
        if(node != NULL_UID) {
            G_Duty_TagNext(uid, by_of(astate));
        }
        if(node != NULL_UID && G_Harvester_Gather(uid, node)) {
            note_aimed(snap, node);
            pf_strlcpy(astate->working, goods[best], sizeof(astate->working));
            why[best] = "chosen";
            chosen = best;
            break;
        }
        why[best] = (node == NULL_UID) ? "no_node" : "unreachable";
        scores[best] = -1.0f;
    }

    trace_goods(uid, ncandidates, candidates, demands, ranks, why);
    if(chosen == -1)
        return false;
    demands[chosen]->workers++;
    return true;
}

/* Why the worker is not a carrier waiting for a job */
static const char *not_waiting_why(uint32_t uid, struct automation_state *astate)
{
    if(G_FlagsGet(uid) & ENTITY_FLAG_GARRISONED)
        return "inside";
    if(!astate->automatic_transport)
        return "off";
    if(G_Harvester_GetCurrTotalCarry(uid))
        return "laden";
    if(build_pinned(astate))
        return "build_pin";
    return "hungry";
}

/* Whether every one of the carriers is among those weighed before */
static bool all_weighed(const vec_entity_t *carriers, const vec_entity_t *weighed)
{
    for(int i = 0; i < vec_size(carriers); i++) {
        if(carrier_index(weighed, vec_AT((vec_entity_t*)carriers, i)) == -1)
            return false;
    }
    return true;
}

/* Gives the units that wait to carry a carrying job each, weighed against
 * each other for the requests; a spare one, with no other work, carries past
 * its pool's share. Keeps in 'uids' those given none. A search within the
 * shares that gives out nothing leaves its carriers in 'found_none', and the
 * search past the shares, with nothing given out since, weighs only those
 * not among them again */
static void assign_transport_batch(vec_entity_t *uids, bool spare, vec_entity_t *found_none)
{
    struct work_snapshot *snap = snapshot_get();
    vec_entity_t carriers, asked;
    vec_entity_init(&carriers);
    vec_entity_init(&asked);
    for(int i = 0; i < vec_size(uids); i++) {
        uint32_t uid = vec_AT(uids, i);
        struct automation_state *astate = astate_get(uid);
        if(!astate)
            continue;
        if(!waiting_carrier(uid, astate)) {
            trace_note(uid, "carry", "skipped", not_waiting_why(uid, astate), NULL, NULL_UID);
            continue;
        }
        if(!spare && share_full(snap, uid, astate, SHARE_CARRY)) {
            trace_note(uid, "carry", "skipped", "share", NULL, NULL_UID);
            continue;
        }
        /* Its place in the share is held while it is weighed, and given back if it is not taken */
        share_taken(snap, uid, astate, SHARE_CARRY);
        vec_entity_push(&carriers, uid);
        vec_entity_push(&asked, uid);
    }

    if(!spare || !all_weighed(&carriers, found_none)) {
        assign_jobs(&carriers, false);
    }
    vec_entity_reset(found_none);
    if(!spare && vec_size(&carriers) == vec_size(&asked)) {
        vec_entity_copy(found_none, &asked);
    }

    size_t kept = 0;
    for(int i = 0; i < vec_size(uids); i++) {
        uint32_t uid = vec_AT(uids, i);
        bool weighed = (carrier_index(&asked, uid) != -1);
        if(weighed && carrier_index(&carriers, uid) == -1) {
            trace_carry_taken(uid);
            settled_as(uid, STATE_ACTIVE);
            continue;
        }
        struct automation_state *astate = astate_get(uid);
        if(weighed && astate) {
            share_given_back(snap, uid, astate, SHARE_CARRY);
        }
        if(weighed) {
            trace_note(uid, "carry", "skipped", "nothing", NULL, NULL_UID);
        }
        uids->array[kept++] = uid;
    }
    uids->size = kept;
    vec_entity_destroy(&asked);
    vec_entity_destroy(&carriers);
}

static void assign_transport_jobs(void)
{
    vec_entity_t carriers, laden, over;
    vec_entity_init(&carriers);
    vec_entity_init(&laden);
    vec_entity_init(&over);

    uint32_t uid;
    struct automation_state *astate;
    kh_foreach_val_ptr(s_entity_state_table, uid, astate, {
        if(astate->state != STATE_IDLE || G_Duty_Kind(uid) != DUTY_NONE)
            continue;
        /* A carrier whose drop-off fell through brings the load in itself */
        if(astate->automatic_transport && (G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER)
        && G_Harvester_GetCurrTotalCarry(uid)) {
            vec_entity_push(&laden, uid);
            continue;
        }
        if(!waiting_carrier(uid, astate))
            continue;
        if(pool_member(uid)) {
            struct work_snapshot *snap = snapshot_get();
            /* The share is a floor: those over it carry what is left waiting */
            if(share_full(snap, uid, astate, SHARE_CARRY)) {
                vec_entity_push(&over, uid);
                continue;
            }
            share_taken(snap, uid, astate, SHARE_CARRY);
        }
        vec_entity_push(&carriers, uid);
    });

    for(int i = 0; i < vec_size(&laden); i++) {
        uint32_t uid = vec_AT(&laden, i);
        bool ret = G_Harvester_BringInLoad(uid, NULL_UID, false);
        trace_note(uid, "load", ret ? "taken" : "failed", "in_hand", NULL, NULL_UID);
    }

    vec_entity_t waiting;
    vec_entity_init(&waiting);
    vec_entity_copy(&waiting, &carriers);
    for(int i = 0; i < vec_size(&over); i++) {
        vec_entity_push(&waiting, vec_AT(&over, i));
    }
    assign_jobs(&carriers, true);
    assign_jobs(&over, false);

    for(int i = 0; i < vec_size(&waiting); i++) {
        uint32_t uid = vec_AT(&waiting, i);
        struct automation_state *astate = astate_get(uid);
        if(astate && astate->transport_target != NULL_UID) {
            trace_carry_taken(uid);
        }else{
            trace_note(uid, "carry", "skipped", "nothing", NULL, NULL_UID);
        }
    }
    vec_entity_destroy(&waiting);
    vec_entity_destroy(&laden);
    vec_entity_destroy(&over);
    vec_entity_destroy(&carriers);
}

/* A worker of its own choosing, empty-handed and fed: one idle, or one gathering
 * by itself rather than carrying or building */
static bool post_worker(uint32_t uid, const struct automation_state *astate, struct post_worker *out)
{
    uint32_t flags = G_FlagsGet(uid);
    if(astate->mobilized)
        return false;
    if(!astate->automatic_work || !astate->automatic_posts || (astate->pinned[0] && !posts_pinned(astate))
    || !(flags & ENTITY_FLAG_HARVESTER) || option(G_GetFactionID(uid), OPT_MAN_WORKSHOPS) == 0.0f)
        return false;
    if(flags & (ENTITY_FLAG_GARRISONED | ENTITY_FLAG_ZOMBIE))
        return false;
    if((flags & ENTITY_FLAG_GARRISON) && G_Garrison_IsIngredient(uid))
        return false;
    if(G_Posts_Holds(uid) || G_Provision_WantsFood(uid) || G_Provision_Fetching(uid)
    || G_Harvester_GetCurrTotalCarry(uid) || G_Harvester_Sowing(uid) != NULL_UID)
        return false;
    enum duty_kind kind = G_Duty_Kind(uid);
    if(kind != DUTY_NONE && (kind != DUTY_GATHER || G_Duty_ByPlayer(uid)))
        return false;
    bool gathering = (astate->state == STATE_ACTIVE && astate->working[0]
        && astate->transport_target == NULL_UID
        && (!(flags & ENTITY_FLAG_BUILDER) || G_Builder_Idle(uid)));
    /* One at the end of its work is as free as one idle: its post comes before any job */
    bool free = (astate->state == STATE_IDLE || astate->state == STATE_STOPPING);
    if(!free && !gathering)
        return false;
    *out = (struct post_worker){
        .uid = uid,
        .faction = G_GetFactionID(uid),
        .home_district = astate->home_district,
        .pos = G_Pos_GetXZ(uid),
        .idle = free
    };
    return true;
}

/* The worker the post goes to: the one it waits for, else one homed in the
 * workshop's district before one of no district within reach, one idle before
 * one gathering, and the nearest of those */
static int pick_post_worker(const struct post_vacancy *vac, const struct post_worker *workers, size_t nworkers)
{
    vec2_t at = G_Pos_GetXZ(vac->workshop);
    int ret = -1, best_tier = 0;
    float best_dist = 0.0f;
    for(int i = 0; i < nworkers; i++) {
        const struct post_worker *curr = &workers[i];
        if(curr->taken || curr->faction != vac->faction || curr->uid == vac->shunned)
            continue;
        if(vac->awaited != NULL_UID) {
            if(curr->uid == vac->awaited)
                return i;
            continue;
        }
        bool homed = (vac->district != 0 && curr->home_district == vac->district);
        if(!homed && curr->home_district != 0)
            continue;
        float dist = distance(curr->pos, at);
        if(!homed && dist > WORK_RADIUS)
            continue;
        int tier = (homed ? 0 : 2) + (curr->idle ? 0 : 1);
        if(ret == -1 || tier < best_tier || (tier == best_tier && dist < best_dist)
        || (tier == best_tier && dist == best_dist && curr->uid < workers[ret].uid)) {
            ret = i;
            best_tier = tier;
            best_dist = dist;
        }
    }
    return ret;
}

static bool take_post(uint32_t uid, struct automation_state *astate, uint32_t workshop)
{
    G_Duty_End(uid, "post");
    G_Duty_TagNext(uid, by_of(astate));
    if(!G_Posts_Take(workshop, uid))
        return false;
    astate->working[0] = '\0';
    if(trace_get(uid, astate->state != STATE_STOPPING)) {
        trace_note(uid, "post", "taken", "workshop", NULL, workshop);
    }
    return true;
}

/* A worker at the end of its work takes an open post of its own district's
 * workshops, or the one kept for it while it ate; one of no district takes
 * one that the district's own workers have left open a while */
static bool try_take_post(uint32_t uid, struct automation_state *astate)
{
    struct post_worker worker;
    if(!post_worker(uid, astate, &worker))
        return false;
    struct post_vacancy vacs[MAX_VACANCIES];
    size_t nvacs = G_Posts_Vacancies(ARR_SIZE(vacs), vacs);
    for(int i = 0; i < nvacs; i++) {
        if(vacs[i].awaited == NULL_UID && worker.home_district == 0
        && vacs[i].waited_ticks < HOMED_FIRST_TICKS)
            continue;
        if(pick_post_worker(&vacs[i], &worker, 1) == -1)
            continue;
        if(take_post(uid, astate, vacs[i].workshop))
            return true;
    }
    return false;
}

/* Fills the open posts, the most urgent workshops first, looking over the
 * workers only when there is one */
static void assign_posts(void)
{
    struct post_vacancy vacs[MAX_VACANCIES];
    size_t nvacs = G_Posts_Vacancies(ARR_SIZE(vacs), vacs);
    if(nvacs == 0)
        return;

    struct post_worker *workers = PF_MALLOC(kh_size(s_entity_state_table) * sizeof(struct post_worker));
    if(!workers)
        return;
    size_t nworkers = 0;
    uint32_t uid;
    struct automation_state *astate;
    kh_foreach_val_ptr(s_entity_state_table, uid, astate, {
        if(post_worker(uid, astate, &workers[nworkers])) {
            nworkers++;
        }
    });

    for(int i = 0; i < nvacs && nworkers > 0; i++) {
        int idx = pick_post_worker(&vacs[i], workers, nworkers);
        if(idx == -1)
            continue;
        struct automation_state *astate = astate_get(workers[idx].uid);
        if(astate && take_post(workers[idx].uid, astate, vacs[i].workshop)) {
            workers[idx].taken = true;
        }
    }
    PF_FREE(workers);
}

static uint64_t mix_kind(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

/* What a worker's own search for work turns on, but for where it stands to
 * within WORK_AREA: its realm, district, pin, the goods it gathers and what
 * it is; 0 for one whose search is its own, as one holding a place */
static uint64_t work_kind(uint32_t uid, const struct automation_state *astate, bool spare)
{
    if(G_Harvester_Place(uid) != NULL_UID)
        return 0;
    vec2_t pos = G_Pos_GetXZ(uid);
    uint32_t flags = G_FlagsGet(uid);
    uint64_t h = 1469598103934665603ull;
    h = mix_kind(h, (uint64_t)(uint32_t)G_GetFactionID(uid));
    h = mix_kind(h, (uint64_t)(uint32_t)astate->home_district);
    h = mix_kind(h, (uint64_t)(uint32_t)G_District_Of(uid));
    h = mix_kind(h, flags & (ENTITY_FLAG_BUILDER | ENTITY_FLAG_HARVESTER | ENTITY_FLAG_WATER));
    h = mix_kind(h, spare);
    h = mix_kind(h, (uint64_t)(uint32_t)(int)floorf(pos.x / WORK_AREA));
    h = mix_kind(h, (uint64_t)(uint32_t)(int)floorf(pos.z / WORK_AREA));
    for(const char *c = astate->pinned; *c; c++) {
        h = mix_kind(h, (uint8_t)*c);
    }
    const char *goods[MAX_RESOURCES];
    size_t ngoods = G_Harvester_GetGatherable(uid, ARR_SIZE(goods), goods);
    uint64_t set = 0;
    for(int i = 0; i < ngoods; i++) {
        set += mix_kind(0, kh_str_hash_func(goods[i]));
    }
    h = mix_kind(h, set);
    return h ? h : 1;
}

/* Gives the idle worker building or gathering, unless one of its kind about
 * it found none this pass, or the pass has made the searches it may */
static bool search_work(uint32_t uid, struct automation_state *astate, bool spare, int *searches, int most,
                        bool *out_capped)
{
    uint64_t kind = work_kind(uid, astate, spare);
    if(kind && kh_get(kind, s_no_work, kind) != kh_end(s_no_work))
        return false;
    if(*searches >= most) {
        *out_capped = true;
        return false;
    }
    (*searches)++;
    bool ret = try_assign_work(uid, astate, spare);
    if(!ret && kind) {
        int status;
        kh_put(kind, s_no_work, kind, &status);
    }
    if(!ret && spare) {
        trace_note(uid, "idle", "taken", "no_work", NULL, NULL_UID);
    }
    return ret;
}

static int compare_uids(const void *a, const void *b)
{
    uint32_t ua = *(const uint32_t*)a, ub = *(const uint32_t*)b;
    return (ua > ub) - (ua < ub);
}

/* The idle workers in the order of their ids, from the first at the cursor on, wrapping round */
static void order_from_cursor(vec_entity_t *workers, uint32_t cursor)
{
    size_t n = vec_size(workers);
    qsort(workers->array, n, sizeof(uint32_t), compare_uids);
    size_t first = 0;
    while(first < n && vec_AT(workers, first) < cursor) {
        first++;
    }
    if(first == 0 || first == n)
        return;
    uint32_t *rotated = PF_MALLOC(n * sizeof(uint32_t));
    if(!rotated)
        return;
    memcpy(rotated, workers->array + first, (n - first) * sizeof(uint32_t));
    memcpy(rotated + (n - first), workers->array, first * sizeof(uint32_t));
    memcpy(workers->array, rotated, n * sizeof(uint32_t));
    PF_FREE(rotated);
}

static void assign_work(void)
{
    vec_entity_t workers;
    vec_entity_init(&workers);

    uint32_t uid;
    struct automation_state *astate;
    vec_entity_t held;
    vec_entity_init(&held);
    int share = s_tick % JOB_PASS_TICKS;
    kh_foreach_val_ptr(s_entity_state_table, uid, astate, {
        if(astate->state != STATE_IDLE || uid % JOB_PASS_TICKS != share)
            continue;
        if(G_Duty_Kind(uid) != DUTY_NONE) {
            vec_entity_push(&held, uid);
            continue;
        }
        if(!astate->automatic_work)
            continue;
        vec_entity_push(&workers, uid);
    });
    /* One left idle with a duty it could not take up tries again, until it is given up */
    for(int i = 0; i < vec_size(&held); i++) {
        uint32_t curr = vec_AT(&held, i);
        if(G_Duty_Resume(curr) || G_Duty_Kind(curr) != DUTY_NONE)
            continue;
        /* Given up, it settles like any other: the idle events tell of it */
        struct automation_state *cstate = astate_get(curr);
        if(cstate && cstate->state == STATE_IDLE) {
            cstate->transient_ticks = 0;
            cstate->state = STATE_STOPPING;
        }
    }
    vec_entity_destroy(&held);

    order_from_cursor(&workers, s_work_cursor[share]);
    if(share == 0) {
        kh_clear(kind, s_no_work);
    }
    int searches = 0;
    bool capped = false;
    /* Where in the turn the tick's searches ran out */
    size_t capped_from = SIZE_MAX;
    uint32_t cursor = NULL_UID;

    vec_entity_t spare, unassigned;
    vec_entity_init(&spare);
    vec_entity_init(&unassigned);
    for(int i = 0; i < vec_size(&workers); i++) {
        uint32_t uid = vec_AT(&workers, i);
        struct automation_state *astate = astate_get(uid);
        /* A carrier handed a job in this pass is still counted idle until the next tick */
        if(!astate || astate->state != STATE_IDLE || !idle(uid))
            continue;
        /* Half the tick's searches are left for those who find nothing to look again past their shares */
        bool given = search_work(uid, astate, false, &searches, MAX_WORK_SEARCHES / 2, &capped);
        if(given)
            continue;
        if(capped && capped_from == SIZE_MAX) {
            capped_from = vec_size(&unassigned);
            cursor = uid;
        }
        vec_entity_push(&unassigned, uid);
        if(waiting_carrier(uid, astate)) {
            vec_entity_push(&spare, uid);
        }
    }

    /* Those with nothing else to do carry and build past their pools' shares;
     * the carrying pass has weighed every waiting carrier for every request
     * already, and one idle since was weighed at the end of its work, unless
     * a pass gave out all the loads it may */
    if(s_jobs_capped) {
        assign_jobs(&spare, false);
    }
    for(int i = 0; i < MIN(vec_size(&unassigned), capped_from); i++) {
        uint32_t uid = vec_AT(&unassigned, i);
        struct automation_state *astate = astate_get(uid);
        if(!astate)
            continue;
        if(G_Harvester_TransportTarget(uid) != NULL_UID) {
            trace_carry_taken(uid);
            continue;
        }
        capped = false;
        search_work(uid, astate, true, &searches, MAX_WORK_SEARCHES, &capped);
        /* Past the tick's searches, it and those after it look first the next time */
        if(capped) {
            cursor = uid;
            break;
        }
    }
    if(cursor != NULL_UID) {
        s_work_cursor[share] = cursor;
    }
    vec_entity_destroy(&unassigned);
    vec_entity_destroy(&spare);
    vec_entity_destroy(&workers);
}

static uint64_t tick_us(uint64_t since)
{
    return (SDL_GetPerformanceCounter() - since) * 1000000 / SDL_GetPerformanceFrequency();
}

static void log_tick_prof(uint64_t t0, uint64_t t0b, uint64_t t1, uint64_t t2, uint64_t t2b, uint64_t t3)
{
    struct sval setting;
    if(Settings_Get("pf.debug.log_perf_csv", &setting) == SS_OKAY && setting.as_bool
    && tick_us(t0) > 5000) {
        uint64_t freq = SDL_GetPerformanceFrequency();
        fprintf(stdout, "[auto-prof] %u,%lu,%lu,%lu,%lu,%lu,%lu\n", s_tick,
            (unsigned long)((t0b - t0) * 1000000 / freq),
            (unsigned long)((t1 - t0b) * 1000000 / freq),
            (unsigned long)((t2 - t1) * 1000000 / freq),
            (unsigned long)((t2b - t2) * 1000000 / freq),
            (unsigned long)((t3 - t2b) * 1000000 / freq),
            (unsigned long)tick_us(t3));
    }
}

/* The automation's ticks the simulation has run, one on the second sixtieth after each 20 Hz tick */
static uint32_t ticks_run(void)
{
    uint64_t tick = G_SimTick();
    return (tick >= 2) ? (uint32_t)((tick - 2) / 3) : 0;
}

/* Sets the clock and the due tick from the simulation's, which a loaded session restores */
static void sync_tick(void)
{
    uint64_t tick = G_SimTick();
    s_tick = ticks_run();
    s_tick_due = (tick >= 3 && tick % 3 != 2);
}

/* The 20 Hz tick runs the movement's tick at its own sixtieth. The automation's
 * tick is due two sixtieths later, the last before the next movement tick, when
 * the movement's work has run its course, so that where a frame runs one tick
 * their work falls to different frames; the judging pass's share is due on the
 * sixtieth after
 */
static void on_20hz_tick(void *user, void *event)
{
    s_tick_due = true;
}

static void on_60hz_tick(void *user, void *event)
{
    if(s_judging_due) {
        s_judging_due = false;
        uint64_t t0 = SDL_GetPerformanceCounter();
        PERF_PUSH("automation::judging_step");
        judging_step();
        PERF_POP();
        uint64_t t1 = SDL_GetPerformanceCounter();
        log_tick_prof(t0, t0, t0, t0, t0, t1);
    }
    if(!s_tick_due || G_SimTick() % 3 != 2)
        return;
    s_tick_due = false;
    s_judging_due = s_judging.active;
    s_tick = ticks_run();
    uint64_t t0 = SDL_GetPerformanceCounter();
    PERF_PUSH("automation::recompute_idle");
    recompute_idle();
    PERF_POP();
    uint64_t t0b = SDL_GetPerformanceCounter();
    PERF_PUSH("automation::settle_stopping");
    settle_stopping();
    PERF_POP();
    uint64_t t1 = SDL_GetPerformanceCounter();
    if(s_tick % RATE_SAMPLE_TICKS == 0) {
        sample_gather_rates(RATE_SAMPLE_TICKS / 20.0f);
    }
    uint64_t t2 = SDL_GetPerformanceCounter(), t2b = t2, t3 = t2;
    if(s_tick % JOB_PASS_TICKS == 0) {
        s_job_pass_sim_tick = G_SimTick();
        s_jobs_capped = false;
        PERF_PUSH("automation::assign_posts");
        assign_posts();
        PERF_POP();
        t2b = SDL_GetPerformanceCounter();
        PERF_PUSH("automation::assign_transport_jobs");
        assign_transport_jobs();
        PERF_POP();
        t3 = SDL_GetPerformanceCounter();
        s_judging_due = s_judging.active;
    }
    PERF_PUSH("automation::assign_work");
    assign_work();
    PERF_POP();
    log_tick_prof(t0, t0b, t1, t2, t2b, t3);
}

bool G_Automation_JobPassTick(uint64_t tick)
{
    return (s_job_pass_sim_tick == tick);
}

static void on_update_ui(void *user, void *event)
{
    struct sval setting;
    ss_e status;
    (void)status;

    status = Settings_Get("pf.debug.show_automation_state", &setting);
    assert(status == SS_OKAY);
    if(!setting.as_bool)
        return;

    struct camera *cam = G_GetActiveCamera();
    mat4x4_t view, proj;
    Camera_MakeViewMat(cam, &view); 
    Camera_MakeProjMat(cam, &proj);

    /* Show relevant storage site state */
    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);

    for(int i = 0; i < vec_size(&sites); i++) {

        uint32_t uid = vec_AT(&sites, i);
        vec4_t center = (vec4_t){0.0f, 0.0f, 0.0f, 1.0f};
        mat4x4_t model;
        Entity_ModelMatrix(uid, &model);

        char text[16];
        pf_snprintf(text, sizeof(text), "SITE: [%u] [%u]", uid,
            get_assigned_transporters(uid));
        N_RenderOverlayText(text, center, &model, &view, &proj);
    }
    vec_entity_destroy(&sites);

    /* Show relevant transporter state */
    uint32_t uid;
    struct automation_state *astate;

    kh_foreach_val_ptr(s_entity_state_table, uid, astate, {

        if(!(G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER))
            continue;

        char text[16] = {0};
        switch(astate->state) {
        case STATE_IDLE:
        case STATE_WAKING:
            pf_snprintf(text, sizeof(text), "[%u] IDLE", uid);
            break;
        case STATE_ACTIVE:
        case STATE_STOPPING:
            pf_snprintf(text, sizeof(text), "[%u] ACTIVE", uid);
            break;
        }

        vec4_t center = (vec4_t){0.0f, 0.0f, 0.0f, 1.0f};
        mat4x4_t model;
        Entity_ModelMatrix(uid, &model);
        N_RenderOverlayText(text, center, &model, &view, &proj);

        if(astate->automatic_transport) {
            char text[32];
            pf_snprintf(text, sizeof(text), "AUTO [%u]", astate->transport_target);
            vec4_t off = (vec4_t){0.0f, -10.0f, 0.0f, 1.0f};
            N_RenderOverlayText(text, off, &model, &view, &proj);
        }
    });
}

static void on_order_issued(void *user, void *event)
{
    uint32_t uid = (uintptr_t)event;

    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return;
    astate->working[0] = '\0';
    if(trace_get(uid, true)) {
        trace_note(uid, "order", "taken", "player", NULL, NULL_UID);
    }

    if(!astate->automatic_transport)
        return;

    uint32_t target = G_Harvester_TransportTarget(uid);
    if(astate->transport_target != target) {
        try_decrement_assigned_transporters(astate->transport_target);
        if(target != NULL_UID) {
            increment_assigned_transporters(target);
        }
        astate->transport_target = target;
    }
}

/* A worker the player gives an order to is his to manage from then on: the
 * automation and its city leave it be */
static void on_player_order_issued(void *user, void *event)
{
    G_Automation_MakePlayerManaged((uintptr_t)event);
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool G_Automation_AddEntity(uint32_t uid)
{
    struct automation_state state = (struct automation_state){
        .state = STATE_IDLE,
        .transient_ticks = 0,
        .automatic_transport = false,
        .transport_target = NULL_UID,
        .automatic_work = false,
        .pinned = {0},
        .home_district = 0,
        .automatic_posts = true,
    };
    if(!astate_set(uid, state))
        return false;
    G_Automation_NoteChange(uid);
    return true;
}

void G_Automation_NoteChange(uint32_t uid)
{
    /* Flags are set with no map loaded too */
    if(!s_entity_state_table)
        return;
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return;
    astate->held = false;
    if(!astate->changed) {
        astate->changed = true;
        vec_entity_push(&s_changed, uid);
    }
}

void G_Automation_RemoveEntity(uint32_t uid)
{
    khiter_t k = kh_get(count, s_transport_count, uid);
    if(k != kh_end(s_transport_count)) {
        kh_del(count, s_transport_count, k);
    }

    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return;
    if(astate->transport_target != NULL_UID) {
        try_decrement_assigned_transporters(astate->transport_target);
    }
    pool_uncount(astate);
    if(astate->crew_listed) {
        int idx = carrier_index(&s_crew_listed, uid);
        if(idx != -1) {
            vec_entity_del(&s_crew_listed, idx);
        }
    }
    if(astate->cart_listed) {
        int idx = carrier_index(&s_cart_listed, uid);
        if(idx != -1) {
            vec_entity_del(&s_cart_listed, idx);
        }
    }
    E_Entity_Unregister(EVENT_ORDER_ISSUED, uid, on_order_issued);
    astate_remove(uid);

    k = kh_get(trace, s_traces, uid);
    if(k != kh_end(s_traces)) {
        kh_del(trace, s_traces, k);
    }
    k = kh_get(events, s_events, uid);
    if(k != kh_end(s_events)) {
        kh_del(events, s_events, k);
    }
}

bool G_Automation_Init(void)
{
    memset(s_node_memo, 0, sizeof(s_node_memo));
    memset(s_draw_memo, 0, sizeof(s_draw_memo));
    memset(s_near_memo, 0, sizeof(s_near_memo));
    s_nlistings = 0;
    if((s_entity_state_table = kh_init(state)) == NULL)
        goto fail_entity_state_table;
    if((s_transport_count = kh_init(count)) == NULL)
        goto fail_transport_count_table;
    vec_entity_init(&s_stopping);
    if((s_pending = kh_init(pending)) == NULL)
        goto fail_pending;
    if((s_no_work = kh_init(kind)) == NULL)
        goto fail_no_work;
    memset(s_work_cursor, 0, sizeof(s_work_cursor));
    if((s_traces = kh_init(trace)) == NULL)
        goto fail_traces;
    if((s_events = kh_init(events)) == NULL)
        goto fail_events;
    if((s_reassigned = kh_init(count)) == NULL)
        goto fail_reassigned;
    if((s_pools = kh_init(pool)) == NULL)
        goto fail_pools;
    vec_entity_init(&s_changed);
    vec_entity_init(&s_crew_listed);
    vec_entity_init(&s_cart_listed);
    s_reach_reads = kh_init(reach);
    s_en_route = kh_init(en_route);
    s_counts_stale = false;
    sync_tick();
    s_nclasses = 0;
    vec_request_init(&s_snapshot.requests);
    vec_aimed_init(&s_snapshot.aimed_cells);
    vec_priority_init(&s_priorities);
    vec_district_init(&s_kept_home);
    vec_district_init(&s_carried_out);
    for(int i = 0; i < MAX_FACTIONS; i++) {
        s_crew_size[i] = CREW_AUTO;
        s_snapshot.crew_size[i] = CREW_SIZE;
    }
    reset_options();
    s_snapshot.valid = false;
    vec_request_init(&s_judging.requests);
    s_judging.active = false;
    s_judging_due = false;
    s_job_pass_sim_tick = UINT64_MAX;
    s_nlanes = 0;
    s_nlanes_next = 0;
    s_reach_tick = 0;
    s_nsite_waits = 0;
    memset(s_nupkeep, 0, sizeof(s_nupkeep));
    memset(s_far_tick, 0, sizeof(s_far_tick));

    E_Global_Register(EVENT_20HZ_TICK, on_20hz_tick, NULL, G_RUNNING);
    E_Global_Register(EVENT_60HZ_TICK, on_60hz_tick, NULL, G_RUNNING);
    E_Global_Register(EVENT_UPDATE_UI, on_update_ui, NULL, G_RUNNING);
    E_Global_Register(EVENT_ORDER_ISSUED, on_order_issued, NULL, G_RUNNING);
    E_Global_Register(EVENT_PLAYER_ORDER_ISSUED, on_player_order_issued, NULL, G_RUNNING);
    return true;

fail_pools:
    kh_destroy(count, s_reassigned);
fail_reassigned:
    kh_destroy(events, s_events);
fail_events:
    kh_destroy(trace, s_traces);
fail_traces:
    kh_destroy(kind, s_no_work);
fail_no_work:
    kh_destroy(pending, s_pending);
fail_pending:
    vec_entity_destroy(&s_stopping);
    kh_destroy(count, s_transport_count);
fail_transport_count_table:
    kh_destroy(state, s_entity_state_table);
fail_entity_state_table:
    return false;
}

/* The site's open request for the good, kept over its pool's anchor */
static struct pending *open_request(uint32_t site, const char *rname)
{
    int cid = G_Cluster_Of(site);
    if(cid) {
        site = G_Cluster_Anchor(cid);
    }

    /* Waiting entries are keyed by the interned name the sites report */
    const char *names[MAX_RESOURCES];
    size_t nnames = G_StorageSite_GetStorableResources(site, ARR_SIZE(names), names);
    for(int i = 0; i < nnames; i++) {
        if(!strcmp(names[i], rname))
            return pending_get(site, names[i], false);
    }
    return NULL;
}

enum request_status G_Automation_RequestStatus(uint32_t site, const char *rname, int *out_waited_ms)
{
    *out_waited_ms = 0;
    struct pending *pend = open_request(site, rname);
    if(!pend)
        return REQUEST_OK;
    *out_waited_ms = (s_tick - pend->since_tick) * TICK_MS;
    return pend->reason;
}

const char *G_Automation_RequestTier(uint32_t site, const char *rname)
{
    struct pending *pend = open_request(site, rname);
    if(!pend)
        return NULL;
    switch(pend->tier) {
    case TIER_UPKEEP:    return "upkeep";
    case TIER_STARVING:  return "starving";
    case TIER_BUFFERING: return "buffering";
    default:             return "topping";
    }
}

size_t G_Automation_GetTrace(uint32_t uid, size_t maxout, struct work_step out[], int *out_age_ms)
{
    *out_age_ms = 0;
    khiter_t k = kh_get(trace, s_traces, uid);
    if(k == kh_end(s_traces))
        return 0;
    const struct work_trace *trace = &kh_value(s_traces, k);
    size_t ret = MIN(trace->nsteps, maxout);
    memcpy(out, trace->steps, ret * sizeof(struct work_step));
    *out_age_ms = (s_tick - trace->tick) * TICK_MS;
    return ret;
}

size_t G_Automation_GetEvents(uint32_t uid, size_t maxout, struct work_step out[], int out_age_ms[])
{
    khiter_t k = kh_get(events, s_events, uid);
    if(k == kh_end(s_events))
        return 0;
    const struct work_events *ev = &kh_value(s_events, k);
    size_t ret = MIN(ev->count, maxout);
    for(int i = 0; i < ret; i++) {
        size_t idx = (ev->head + MAX_WORK_EVENTS - 1 - i) % MAX_WORK_EVENTS;
        out[i] = ev->steps[idx];
        out_age_ms[i] = (s_tick - ev->ticks[idx]) * TICK_MS;
    }
    return ret;
}

size_t G_Automation_CarryLanes(int faction, size_t maxout, struct carry_lane out[])
{
    size_t ret = 0;
    for(size_t i = 0; i < s_nlanes && ret < maxout; i++) {
        if(s_lanes[i].faction == faction) {
            out[ret++] = s_lanes[i];
        }
    }
    return ret;
}

int G_Automation_AssignedTransporters(uint32_t site)
{
    int cid = G_Cluster_Of(site);
    if(cid == 0)
        return get_assigned_transporters(site);

    uint32_t members[64];
    size_t nmembers = G_Cluster_Members(cid, ARR_SIZE(members), members);
    int ret = 0;
    for(int i = 0; i < nmembers; i++) {
        ret += get_assigned_transporters(members[i]);
    }
    return ret;
}

void G_Automation_Shutdown(void)
{
    E_Global_Unregister(EVENT_ORDER_ISSUED, on_order_issued);
    E_Global_Unregister(EVENT_PLAYER_ORDER_ISSUED, on_player_order_issued);
    E_Global_Unregister(EVENT_UPDATE_UI, on_update_ui);
    E_Global_Unregister(EVENT_20HZ_TICK, on_20hz_tick);
    E_Global_Unregister(EVENT_60HZ_TICK, on_60hz_tick);
    memset(s_nupkeep, 0, sizeof(s_nupkeep));
    vec_request_destroy(&s_snapshot.requests);
    vec_aimed_destroy(&s_snapshot.aimed_cells);
    vec_request_destroy(&s_judging.requests);
    vec_priority_destroy(&s_priorities);
    vec_district_destroy(&s_kept_home);
    vec_district_destroy(&s_carried_out);
    vec_entity_destroy(&s_stopping);
    vec_entity_destroy(&s_crew_listed);
    vec_entity_destroy(&s_cart_listed);
    vec_entity_destroy(&s_changed);
    kh_destroy(pool, s_pools);
    kh_destroy(count, s_reassigned);
    if(s_reach_reads) {
        kh_destroy(reach, s_reach_reads);
        s_reach_reads = NULL;
    }
    if(s_en_route) {
        kh_destroy(en_route, s_en_route);
        s_en_route = NULL;
    }
    kh_destroy(events, s_events);
    kh_destroy(trace, s_traces);
    kh_destroy(kind, s_no_work);
    kh_destroy(pending, s_pending);
    kh_destroy(count, s_transport_count);
    kh_destroy(state, s_entity_state_table);
    s_entity_state_table = NULL;
    PF_FREE(s_idle_looks);
    s_idle_looks = NULL;
    s_idle_looks_cap = 0;
    PF_FREE(s_feeder_bases);
    PF_FREE(s_feeder_slots);
    PF_FREE(s_feeder_fits);
    s_feeder_bases = NULL;
    s_feeder_slots = NULL;
    s_feeder_fits = NULL;
    s_feeder_bases_cap = 0;
    s_feeder_bases_valid = false;
}

uint32_t G_Automation_PostWorker(uint32_t workshop)
{
    struct post_vacancy vac = (struct post_vacancy){
        .workshop = workshop,
        .faction = G_GetFactionID(workshop),
        .district = G_District_Of(workshop),
        .awaited = NULL_UID,
        .shunned = NULL_UID
    };
    struct post_worker *workers = PF_MALLOC(kh_size(s_entity_state_table) * sizeof(struct post_worker));
    if(!workers)
        return NULL_UID;
    size_t nworkers = 0;
    uint32_t uid;
    struct automation_state *astate;
    kh_foreach_val_ptr(s_entity_state_table, uid, astate, {
        if(post_worker(uid, astate, &workers[nworkers])) {
            nworkers++;
        }
    });
    int idx = pick_post_worker(&vac, workers, nworkers);
    uint32_t ret = (idx == -1) ? NULL_UID : workers[idx].uid;
    PF_FREE(workers);
    return ret;
}

void G_Automation_GetIdle(vec_entity_t *out)
{
    size_t ret = 0;

    uint32_t uid;
    struct automation_state *astate;

    kh_foreach_val_ptr(s_entity_state_table, uid, astate, {
        if(astate->state != STATE_IDLE)
            continue;
        vec_entity_push(out, uid);
    });
}

bool G_Automation_IdleListed(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    return astate && (astate->state == STATE_IDLE);
}

bool G_Automation_WalkIdle(uint32_t uid, vec2_t xz)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate || astate->state != STATE_IDLE || !(G_FlagsGet(uid) & ENTITY_FLAG_MOVABLE))
        return false;
    /* One going to eat is not idle for long, and the walk would call off its meal */
    if(!G_PointInsideMap(xz) || G_Provision_WantsFood(uid) || G_Provision_Fetching(uid))
        return false;
    /* Sent to a post in the same pass that saw it idle */
    if(G_Posts_Holds(uid))
        return false;
    Move_SetDest(uid, xz, false);
    astate->idle_walk = true;
    astate->idle_dest = xz;
    return true;
}

bool G_Automation_IsIdle(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return true;
    return (astate->state == STATE_IDLE);
}

enum duty_by G_Automation_ManagedBy(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate || G_Automation_PlayerManaged(uid))
        return DUTY_BY_PLAYER;
    return by_of(astate);
}

void G_Automation_MakePlayerManaged(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate || !(G_FlagsGet(uid) & ENTITY_FLAG_BUILDER))
        return;
    astate->automatic_work = false;
    astate->home_district = 0;
    G_Automation_NoteChange(uid);
    if(astate->automatic_transport) {
        G_Automation_SetAutomaticTransport(uid, false);
    }
    G_Duty_SetBy(uid, DUTY_BY_PLAYER);
}

void G_Automation_JoinCity(uint32_t uid, int district)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return;
    astate->automatic_work = true;
    if(!astate->automatic_transport) {
        G_Automation_SetAutomaticTransport(uid, true);
    }
    G_Automation_SetHomeDistrict(uid, district);
    G_Duty_SetBy(uid, DUTY_BY_CITY);
}

bool G_Automation_SetOption(int faction, const char *name, float value)
{
    int opt = option_index(name);
    if(opt < 0 || faction < 0 || faction >= MAX_FACTIONS)
        return false;
    const struct sched_option_desc *desc = &s_option_descs[opt];
    const float prev = s_options[faction][opt];
    s_options[faction][opt] = MIN(MAX(value, desc->min), desc->max);
    /* Whether the scripts see workers going idle is no part of the work snapshot */
    if(opt != OPT_IDLE_PENDING && s_options[faction][opt] != prev) {
        s_snapshot.valid = false;
    }
    return true;
}

bool G_Automation_GetOption(int faction, const char *name, float *out)
{
    int opt = option_index(name);
    if(opt < 0 || faction < 0 || faction >= MAX_FACTIONS)
        return false;
    *out = s_options[faction][opt];
    return true;
}

bool G_Automation_PlayerManaged(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate || !(G_FlagsGet(uid) & ENTITY_FLAG_BUILDER))
        return false;
    return !astate->automatic_work && !astate->automatic_transport && astate->home_district == 0;
}

void G_Automation_SetAutomaticTransport(uint32_t uid, bool on)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return;

    assert(G_FlagsGet(uid) & ENTITY_FLAG_HARVESTER);
    bool prev = astate->automatic_transport;
    if(on == prev)
        return;

    if(on && !prev) {
        assert(astate->transport_target == NULL_UID);
        uint32_t target = G_Harvester_TransportTarget(uid);
        if(target != NULL_UID) {
            increment_assigned_transporters(target);
            astate->transport_target = target;
        }
    }else if(!on && prev){
        if(astate->transport_target != NULL_UID) {
            try_decrement_assigned_transporters(astate->transport_target);
            astate->transport_target = NULL_UID;
        }
    }
    astate->automatic_transport = on;
    G_Automation_NoteChange(uid);
}

void G_Automation_SetHomeDistrict(uint32_t uid, int district)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return;
    if(astate->home_district == district)
        return;
    astate->home_district = district;
    G_Automation_NoteChange(uid);
    reconsider_work(uid, astate);
}

int G_Automation_GetHomeDistrict(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return 0;
    return astate->home_district;
}

void G_Automation_SetAutomaticWork(uint32_t uid, bool on)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return;
    astate->automatic_work = on;
}

bool G_Automation_GetAutomaticWork(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return false;
    return astate->automatic_work;
}

void G_Automation_SetAutomaticPosts(uint32_t uid, bool on)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return;
    astate->automatic_posts = on;
}

bool G_Automation_GetAutomaticPosts(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return false;
    return astate->automatic_posts;
}

void G_Automation_SetMobilized(uint32_t uid, bool on)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return;
    astate->mobilized = on;
}

bool G_Automation_GetMobilized(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return false;
    return astate->mobilized;
}

void G_Automation_SetPinnedWork(uint32_t uid, const char *rname)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return;
    if(!strcmp(astate->pinned, rname ? rname : ""))
        return;
    pf_strlcpy(astate->pinned, rname ? rname : "", sizeof(astate->pinned));
    reconsider_work(uid, astate);
}

float G_Automation_HaulRange(uint32_t uid, const char *rname)
{
    if(!G_Automation_GetAutomaticWork(uid))
        return 0.0f;
    const struct good_demand *demand = good_demand_get(snapshot_get(), G_GetFactionID(uid), rname);
    return (demand && demand->stocked) ? HAUL_MAX : 0.0f;
}

uint32_t G_Automation_BestResource(uint32_t uid, const char *rname)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate || !astate->automatic_work)
        return NULL_UID;
    struct work_snapshot *snap = snapshot_get();
    bool roams = (astate->home_district == 0 && strcmp(astate->pinned, rname));
    /* One on the player's order keeps to the patch it was sent to */
    vec2_t origin = gather_origin(uid, astate, rname);
    uint32_t node = best_resource(uid, origin, rname, option(G_GetFactionID(uid), OPT_REACH), roams,
        astate->home_district, snap);
    if(node != NULL_UID) {
        note_aimed(snap, node);
    }
    return node;
}

/* Whether the pool may take another worker off its work yet, and when it has */
static bool pool_may_reassign(uint32_t uid, const struct automation_state *astate)
{
    /* A gatherer stays with the resource it gathered out until it is replenished */
    if(G_Harvester_Sowing(uid) != NULL_UID)
        return false;
    int faction = G_GetFactionID(uid);
    uint32_t every = (uint32_t)(option(faction, OPT_REBALANCE_S) * 20.0f);
    khiter_t k = kh_get(count, s_reassigned, pool_key(faction, astate->home_district));
    if(k == kh_end(s_reassigned))
        return true;
    return s_tick - kh_value(s_reassigned, k) >= every;
}

static void note_reassigned(uint32_t uid, const struct automation_state *astate)
{
    int status;
    khiter_t k = kh_put(count, s_reassigned, pool_key(G_GetFactionID(uid), astate->home_district), &status);
    if(status != -1) {
        kh_value(s_reassigned, k) = s_tick;
    }
}

/* Whether the worker has kept at its duty long enough to be moved */
static bool tenure_up(uint32_t uid)
{
    int faction = G_GetFactionID(uid);
    return G_Duty_AgeTicks(uid) >= (uint32_t)(option(faction, OPT_TENURE_S) * 20.0f);
}

/* Whether anything wants the worker more than the good it is at: a request
 * short of carriers it could serve, or a good short of gatherers it could
 * gather; a gatherer of a stocked good with nothing else to do keeps at it */
static bool more_urgent_work(uint32_t uid, struct automation_state *astate, struct work_snapshot *snap,
                             const char *rname)
{
    int faction = G_GetFactionID(uid);
    if(astate->automatic_transport && !share_full(snap, uid, astate, SHARE_CARRY)) {
        const vec_request_t *requests = snapshot_requests(snap);
        for(int i = 0; i < vec_size(requests); i++) {
            const struct job_request *req = &vec_AT((vec_request_t*)requests, i);
            if(req->shortfall <= 0 || G_GetFactionID(req->site) != faction)
                continue;
            if(astate->home_district && G_District_Of(req->site) != astate->home_district)
                continue;
            return true;
        }
    }
    const char *candidates[MAX_RESOURCES];
    size_t ncandidates = G_Harvester_GetGatherable(uid, ARR_SIZE(candidates), candidates);
    ncandidates = fold_classes(candidates, ncandidates);
    const struct good_class *own = class_of(rname);
    for(int i = 0; i < ncandidates; i++) {
        if(!strcmp(candidates[i], rname) || (own && !strcmp(candidates[i], own->name)))
            continue;
        struct good_demand *demand = demand_get(snap, faction, candidates[i]);
        if(!demand || demand->stocked || demand->workers >= demand->wanted)
            continue;
        const char *good;
        if(node_for(uid, astate, candidates[i], snap, &good) != NULL_UID)
            return true;
    }
    return false;
}

/* Whether a good the worker could gather is shorter of hands for its count
 * than its own would be without him, or has none while his has others. No
 * good stands unserved while another keeps every gatherer; equal shares leave
 * him where he is */
static bool hands_wanted_more(uint32_t uid, struct automation_state *astate, struct work_snapshot *snap,
                              const char *rname, const struct good_demand *own)
{
    int faction = G_GetFactionID(uid);
    int district = work_district(uid, astate);
    bool roams = (astate->home_district == 0);
    const char *candidates[MAX_RESOURCES];
    size_t ncandidates = G_Harvester_GetGatherable(uid, ARR_SIZE(candidates), candidates);
    ncandidates = fold_classes(candidates, ncandidates);
    const struct good_class *own_class = class_of(rname);
    int own_wanted = MAX(own->wanted, 1);
    for(int i = 0; i < ncandidates; i++) {
        if(!strcmp(candidates[i], rname) || (own_class && !strcmp(candidates[i], own_class->name)))
            continue;
        struct good_demand *demand = demand_get(snap, faction, candidates[i]);
        if(!demand || demand->stocked || demand->wanted <= demand->workers)
            continue;
        bool unserved = (demand->workers == 0 && own->workers >= 2);
        if(!unserved && (demand->workers + 1) * own_wanted >= own->workers * demand->wanted)
            continue;
        if(weight_for(faction, district, roams, candidates[i]) <= 0.0f)
            continue;
        if(stores_room(faction, candidates[i]) < GATHER_LOAD)
            continue;
        const char *good;
        if(node_for(uid, astate, candidates[i], snap, &good) != NULL_UID)
            return true;
    }
    return false;
}

static bool gathering_off(uint32_t uid, const struct automation_state *astate, const char *rname, uint32_t node)
{
    int faction = G_GetFactionID(uid);
    if(good_weight(faction, work_district(uid, astate), rname) <= 0.0f)
        return true;
    /* One that roams drops off far from where it gathers */
    return astate->home_district == 0 && G_EntityExists(node) && !G_EntityIsZombie(node)
        && node_weight(faction, node, rname) <= 0.0f;
}

static bool leaves_gathering(uint32_t uid, const char *rname, uint32_t node)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate || !astate->automatic_work)
        return false;
    /* A field worker or one resumed on its duty did not choose the good here,
     * but it is the automation's to move all the same */
    struct duty duty;
    bool kept = G_Duty_Get(uid, &duty) && duty.kind == DUTY_GATHER
             && duty.by != DUTY_BY_PLAYER && !strcmp(duty.good, rname);
    if((strcmp(astate->working, rname) && !kept) || !strcmp(astate->pinned, rname))
        return false;
    if(build_pinned(astate))
        return true;
    int faction = G_GetFactionID(uid);
    /* A good whose gathering is off is left whatever its stock */
    if(gathering_off(uid, astate, rname, node))
        return true;
    struct work_snapshot *snap = snapshot_get();
    struct good_demand *demand = demand_get(snap, faction, rname);
    /* The few that keep up its rate stay on, and so do the rest while nothing
     * more urgent wants them; one goes at a time, after a while at it */
    if(demand && demand->workers > demand->wanted + spare_places(faction, demand)) {
        demand->workers--;
        return true;
    }
    if(demand && stores_room(faction, rname) < GATHER_LOAD * demand->workers) {
        demand->workers--;
        return true;
    }
    /* A place whose stores filled up since, or that he was sent to from afar */
    if(G_EntityExists(node) && !G_EntityIsZombie(node) && !haul_worth(faction, node, rname, snap)) {
        if(demand) {
            demand->workers--;
        }
        return true;
    }
    if(demand && demand->stocked && demand->workers > demand->wanted) {
        if(!tenure_up(uid) || !pool_may_reassign(uid, astate) || !more_urgent_work(uid, astate, snap, rname))
            return false;
        note_reassigned(uid, astate);
        demand->workers--;
        return true;
    }
    if(astate->pinned[0] || !(G_FlagsGet(uid) & ENTITY_FLAG_BUILDER))
        return false;
    if(wanted_elsewhere(uid, astate, snap)) {
        note_reassigned(uid, astate);
        if(demand) {
            demand->workers--;
        }
        return true;
    }
    if(demand && tenure_up(uid) && pool_may_reassign(uid, astate)
    && (hands_wanted_more(uid, astate, snap, rname, demand) || member_wanted_more(uid, astate, snap, rname))) {
        note_reassigned(uid, astate);
        demand->workers--;
        return true;
    }
    if(in_crew(astate) && crew_full(snap, faction))
        return false;
    if(share_full(snap, uid, astate, SHARE_BUILD))
        return false;
    if(option(faction, OPT_PULL_TO_BUILD) == 0.0f)
        return false;
    /* As with carrying, the first builder of a pool that has none does not wait */
    const struct pool_census *pool = pool_get(snap, uid, astate);
    if((!tenure_up(uid) && !(pool && pool->builders == 0)) || !pool_may_reassign(uid, astate))
        return false;
    /* Only for a site that can be worked, or founded: one waiting on its materials needs gatherers more */
    vec2_t pos = work_origin(uid, astate);
    for(int road = 0; road < 2; road++) {
        struct site_search arg = (struct site_search){
            .faction = faction,
            .district = astate->home_district,
            .max_builders = SITE_BUILDERS,
            .supplied = true,
            .road = road
        };
        if(nearest_site(snap, pos, &arg)) {
            note_reassigned(uid, astate);
            return true;
        }
        arg = (struct site_search){
            .faction = faction,
            .district = astate->home_district,
            .max_builders = 1,
            .unfounded = true,
            .road = road
        };
        if(nearest_site(snap, pos, &arg)) {
            note_reassigned(uid, astate);
            return true;
        }
    }
    if(far_site(snap, pos, faction, astate->home_district)) {
        note_reassigned(uid, astate);
        return true;
    }
    return false;
}

/* Whether a request can be served and has room for another carrier */
static bool carry_wanted(uint32_t uid, struct automation_state *astate, struct work_snapshot *snap)
{
    if(!astate->automatic_transport || share_full(snap, uid, astate, SHARE_CARRY))
        return false;
    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);
    vec_source_t sources;
    vec_source_init(&sources);
    bool ret = false;
    int faction = G_GetFactionID(uid);
    const vec_request_t *requests = snapshot_requests(snap);
    larders_forget();
    for(int i = 0; !ret && i < vec_size(requests); i++) {
        const struct job_request *req = &vec_AT((vec_request_t*)requests, i);
        if(req->shortfall <= 0 || G_GetFactionID(req->site) != faction)
            continue;
        if(astate->home_district && G_District_Of(req->site) != astate->home_district)
            continue;
        vec_source_reset(&sources);
        collect_sources(&sources, &sites, req->rname, faction, req->site, req->tier >= TIER_TOPPING, NULL);
        ret = (vec_size(&sources) > 0);
    }
    vec_source_destroy(&sources);
    vec_entity_destroy(&sites);
    return ret;
}

static bool post_open_for(uint32_t uid, const struct automation_state *astate)
{
    struct post_worker worker;
    if(!post_worker(uid, astate, &worker))
        return false;
    struct post_vacancy vacs[MAX_VACANCIES];
    size_t nvacs = G_Posts_Vacancies(ARR_SIZE(vacs), vacs);
    for(int i = 0; i < nvacs; i++) {
        if(vacs[i].awaited == NULL_UID && worker.home_district == 0
        && vacs[i].waited_ticks < HOMED_FIRST_TICKS)
            continue;
        if(pick_post_worker(&vacs[i], &worker, 1) != -1)
            return true;
    }
    return false;
}

/* Whether a free gatherer goes from a good still short to carry or man a post.
 * The first carrier of a pool that has none does not wait out its tenure */
static bool wanted_elsewhere(uint32_t uid, struct automation_state *astate, struct work_snapshot *snap)
{
    if(!pool_may_reassign(uid, astate))
        return false;
    const struct pool_census *pool = pool_get(snap, uid, astate);
    bool up = tenure_up(uid);
    if((up || (pool && pool->carriers == 0)) && carry_wanted(uid, astate, snap))
        return true;
    return up && post_open_for(uid, astate);
}

/* Whether a gatherer of its own choosing leaves the good at its drop-off; its
 * duty ends with it, so that it is not taken up again */
bool G_Automation_SetGoodClass(const char *name, const char *members[], size_t n)
{
    if(n == 0 || n > MAX_CLASS_MEMBERS)
        return false;
    struct good_class *cls = NULL;
    for(int i = 0; i < s_nclasses; i++) {
        if(!strcmp(s_classes[i].name, name)) {
            cls = &s_classes[i];
        }
    }
    if(!cls) {
        if(s_nclasses == MAX_CLASSES)
            return false;
        cls = &s_classes[s_nclasses++];
    }
    pf_strlcpy(cls->name, name, sizeof(cls->name));
    cls->n = n;
    for(int i = 0; i < n; i++) {
        pf_strlcpy(cls->members[i], members[i], sizeof(cls->members[i]));
    }
    s_snapshot.valid = false;
    return true;
}

uint32_t G_Automation_GatherNode(uint32_t uid, const char *rname)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return NULL_UID;
    return gather_node(uid, astate, rname, snapshot_get());
}

bool G_Automation_LeavesFeeding(uint32_t uid, const char *rname, uint32_t node)
{
    const struct automation_state *astate = astate_get(uid);
    if(!astate || !astate->automatic_work || G_Duty_ByPlayer(uid) || pinned_to(astate, rname))
        return false;
    if(!gathering_off(uid, astate, rname, node))
        return false;
    if(G_Duty_Kind(uid) == DUTY_GATHER) {
        G_Duty_End(uid, "leaves");
    }
    return true;
}

bool G_Automation_LeavesGathering(uint32_t uid, const char *rname, uint32_t node)
{
    if(!leaves_gathering(uid, rname, node))
        return false;
    if(G_Duty_Kind(uid) == DUTY_GATHER && !G_Duty_ByPlayer(uid)) {
        G_Duty_End(uid, "leaves");
    }
    return true;
}

void G_Automation_Balance(int faction, const char *rname, int *out_surplus, int *out_shortfall)
{
    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);
    *out_surplus = 0;
    *out_shortfall = 0;
    for(int i = 0; i < vec_size(&sites); i++) {
        uint32_t site = vec_AT(&sites, i);
        if(G_EntityIsZombie(site) || !is_representative(site) || G_GetFactionID(site) != faction)
            continue;
        *out_surplus += G_StorageSite_Surplus(site, rname);
        int want = G_StorageSite_Request(site, rname);
        if(want <= 0)
            continue;
        int have = G_StorageSite_GetCurr(site, rname) + pool_en_route(site, rname);
        *out_shortfall += MAX(want - have, 0);
    }
    vec_entity_destroy(&sites);
}

int G_Automation_UpkeepShort(int faction, const char *rname)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return 0;
    for(size_t i = 0; i < s_nupkeep[faction]; i++) {
        if(!strcmp(s_upkeep_names[faction][i], rname))
            return s_upkeep_short[faction][i];
    }
    return 0;
}

int G_Automation_Shortfall(uint32_t site, const char *rname, int own_load)
{
    /* A site finished, cancelled or razed while the carrier was on its way */
    if(!G_EntityExists(site) || G_EntityIsZombie(site)
    || !(G_FlagsGet(site) & ENTITY_FLAG_STORAGE_SITE))
        return 0;
    uint32_t rep = pool_representative(site);
    int want = G_StorageSite_Request(rep, rname);
    int have = G_StorageSite_GetCurr(rep, rname) + pool_en_route(rep, rname) - own_load;
    return MAX(want - have, 0);
}

void G_Automation_OpenRequests(int faction, int *out_open, int *out_carriers)
{
    int open = 0, carriers = 0;
    for(khint_t k = kh_begin(s_pending); k != kh_end(s_pending); k++) {
        /* A fed drawer being topped up is not waiting on anyone */
        if(!kh_exist(s_pending, k) || !kh_value(s_pending, k).touched
        || kh_value(s_pending, k).tier > TIER_BUFFERING)
            continue;
        uint32_t site = (uint32_t)(kh_key(s_pending, k) >> 32);
        if(G_EntityExists(site) && !G_EntityIsZombie(site) && G_GetFactionID(site) == faction) {
            open++;
        }
    }
    uint32_t uid;
    struct automation_state *astate;
    kh_foreach_val_ptr(s_entity_state_table, uid, astate, {
        if(!astate->automatic_transport || G_GetFactionID(uid) != faction)
            continue;
        uint32_t flags = G_FlagsGet(uid);
        if(!(flags & ENTITY_FLAG_HARVESTER) || (flags & (ENTITY_FLAG_GARRISONED | ENTITY_FLAG_ZOMBIE)))
            continue;
        carriers++;
    });
    *out_open = open;
    *out_carriers = carriers;
}

bool G_Automation_OutputStocked(uint32_t site, const char *rname, int limit)
{
    int faction = G_GetFactionID(site);
    uint32_t pool = pool_representative(site);
    const vec_request_t *requests = snapshot_requests(snapshot_get());
    for(int i = 0; i < vec_size(requests); i++) {
        const struct job_request *req = &vec_AT((vec_request_t*)requests, i);
        if(req->site == pool || G_GetFactionID(req->site) != faction || strcmp(req->rname, rname))
            continue;
        if(could_serve(site, req))
            return false;
    }

    vec_entity_t sites;
    vec_entity_init(&sites);
    G_StorageSite_GetAll(&sites);
    int district = G_District_Of(site);
    int spare = 0;
    for(int i = 0; i < vec_size(&sites); i++) {
        uint32_t curr = vec_AT(&sites, i);
        if(G_EntityIsZombie(curr) || !is_representative(curr) || G_GetFactionID(curr) != faction)
            continue;
        if(curr != pool && (district == 0 || G_District_Of(curr) != district))
            continue;
        spare += G_StorageSite_Surplus(curr, rname);
    }
    vec_entity_destroy(&sites);
    return spare >= limit;
}

void G_Automation_TraceFollowOn(uint32_t uid, const char *kind, const char *why, 
                                const char *rname, uint32_t target)
{
    if(!trace_is_event(kind, why) && !trace_get(uid, true))
        return;
    trace_note(uid, kind, "taken", why, rname, target);
}

bool G_Automation_ChoseWork(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    return astate && astate->working[0];
}

const char *G_Automation_GetPinnedWork(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return "";
    return astate->pinned;
}

bool G_Automation_GetAutomaticTransport(uint32_t uid)
{
    struct automation_state *astate = astate_get(uid);
    if(!astate)
        return false;
    return astate->automatic_transport;
}

void G_Automation_SetGoodWeight(int faction, const char *rname, float weight)
{
    struct good_priority *prio = priority_get(faction, 0, rname, true);
    if(prio) {
        prio->weight = MAX(weight, 0.0f);
    }
    s_snapshot.valid = false;
}

float G_Automation_GetGoodWeight(int faction, const char *rname)
{
    return good_weight(faction, 0, rname);
}

void G_Automation_SetStockTarget(int faction, const char *rname, int target)
{
    struct good_priority *prio = priority_get(faction, 0, rname, true);
    if(prio) {
        prio->stock_target = MAX(target, 0);
    }
    s_snapshot.valid = false;
}

int G_Automation_GetStockTarget(int faction, const char *rname)
{
    return stock_target(faction, rname);
}

void G_Automation_SetGatherRate(int faction, const char *rname, float per_min)
{
    struct good_priority *prio = priority_get(faction, 0, rname, true);
    if(prio && prio->gather_rate != MAX(per_min, 0.0f)) {
        prio->gather_rate = MAX(per_min, 0.0f);
        s_snapshot.valid = false;
    }
}

float G_Automation_GetGatherRate(int faction, const char *rname)
{
    const struct good_priority *prio = priority_get(faction, 0, rname, false);
    return prio ? prio->gather_rate : 0.0f;
}

float G_Automation_GathererRate(int faction, const char *rname)
{
    return gatherer_rate(priority_get(faction, 0, rname, false));
}

void G_Automation_NoteGathered(uint32_t uid, const char *rname, int amount)
{
    struct good_priority *prio = priority_get(G_GetFactionID(uid), 0, rname, false);
    if(prio && amount > 0) {
        prio->gathered += amount;
    }
}

void G_Automation_SetDistrictWeight(int district, const char *rname, float weight)
{
    struct good_priority *prio = priority_get(-1, district, rname, weight >= 0.0f);
    if(prio) {
        prio->weight = weight;
    }
    s_snapshot.valid = false;
}

float G_Automation_GetDistrictWeight(int district, const char *rname)
{
    const struct good_priority *prio = priority_get(-1, district, rname, false);
    return prio ? prio->weight : -1.0f;
}

static void district_set_member(vec_district_t *set, int district, bool member)
{
    int idx = vec_district_indexof(set, district, districts_equal);
    if(!member && idx != -1) {
        vec_district_del(set, idx);
    }
    if(member && idx == -1) {
        vec_district_push(set, district);
    }
}

void G_Automation_SetCarryOutMode(int district, enum carry_out_mode mode)
{
    district_set_member(&s_kept_home, district, mode == CARRY_OUT_OFF);
    district_set_member(&s_carried_out, district, mode == CARRY_OUT_ON);
    s_snapshot.valid = false;
}

enum carry_out_mode G_Automation_GetCarryOutMode(int district)
{
    if(vec_district_indexof(&s_kept_home, district, districts_equal) != -1)
        return CARRY_OUT_OFF;
    if(vec_district_indexof(&s_carried_out, district, districts_equal) != -1)
        return CARRY_OUT_ON;
    return CARRY_OUT_AUTO;
}

void G_Automation_SetWorkersCarryOut(int district, bool on)
{
    G_Automation_SetCarryOutMode(district, on ? CARRY_OUT_AUTO : CARRY_OUT_OFF);
}

bool G_Automation_GetWorkersCarryOut(int district)
{
    return G_Automation_GetCarryOutMode(district) != CARRY_OUT_OFF;
}

void G_Automation_SetCrewSize(int faction, int size)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return;
    s_crew_size[faction] = MAX(size, CREW_AUTO);
    s_snapshot.valid = false;
}

int G_Automation_GetCrewSize(int faction)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return 0;
    if(s_crew_size[faction] != CREW_AUTO)
        return s_crew_size[faction];
    if(!s_snapshot.valid)
        return CREW_SIZE;
    return s_snapshot.crew_size[faction];
}

bool G_Automation_CrewFollowsSites(int faction)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return false;
    return s_crew_size[faction] == CREW_AUTO;
}

int G_Automation_CrewBusy(int faction)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return 0;
    int crews[MAX_FACTIONS];
    count_crews(crews);
    return crews[faction];
}

bool G_Automation_AwaitsBuilders(uint32_t site, int *out_busy, int *out_size)
{
    int faction = G_GetFactionID(site);
    *out_busy = G_Automation_CrewBusy(faction);
    *out_size = G_Automation_GetCrewSize(faction);
    if(!unfinished_site(site) || G_Builder_CountOn(site) > 0)
        return false;
    if(G_Building_IsFounded(site) && !G_Building_IsSupplied(site))
        return false;
    return (*out_busy >= *out_size);
}

bool G_Automation_SavePriorities(struct SDL_RWops *stream)
{
    struct attr num_priorities = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(&s_priorities)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_priorities, "num_good_priorities"));

    for(int i = 0; i < vec_size(&s_priorities); i++) {
        const struct good_priority *prio = &vec_AT(&s_priorities, i);

        struct attr faction = (struct attr){
            .type = TYPE_INT,
            .val.as_int = prio->faction
        };
        CHK_TRUE_RET(Attr_Write(stream, &faction, "faction"));

        struct attr district = (struct attr){
            .type = TYPE_INT,
            .val.as_int = prio->district
        };
        CHK_TRUE_RET(Attr_Write(stream, &district, "district"));

        struct attr rname = (struct attr){ .type = TYPE_STRING };
        pf_strlcpy(rname.val.as_string, prio->rname, sizeof(rname.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &rname, "rname"));

        struct attr weight = (struct attr){
            .type = TYPE_FLOAT,
            .val.as_float = prio->weight
        };
        CHK_TRUE_RET(Attr_Write(stream, &weight, "weight"));

        struct attr target = (struct attr){
            .type = TYPE_INT,
            .val.as_int = prio->stock_target
        };
        CHK_TRUE_RET(Attr_Write(stream, &target, "stock_target"));
    }

    struct attr num_crews = (struct attr){
        .type = TYPE_INT,
        .val.as_int = MAX_FACTIONS
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_crews, "num_crew_sizes"));

    for(int i = 0; i < MAX_FACTIONS; i++) {
        struct attr size = (struct attr){
            .type = TYPE_INT,
            .val.as_int = s_crew_size[i]
        };
        CHK_TRUE_RET(Attr_Write(stream, &size, "crew_size"));
    }

    struct attr num_options = (struct attr){
        .type = TYPE_INT,
        .val.as_int = NUM_SCHED_OPTIONS
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_options, "num_sched_options"));

    for(int i = 0; i < NUM_SCHED_OPTIONS; i++) {
        struct attr name = (struct attr){ .type = TYPE_STRING };
        pf_strlcpy(name.val.as_string, s_option_descs[i].name, sizeof(name.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &name, "sched_option"));

        for(int j = 0; j < MAX_FACTIONS; j++) {
            struct attr value = (struct attr){
                .type = TYPE_FLOAT,
                .val.as_float = s_options[j][i]
            };
            CHK_TRUE_RET(Attr_Write(stream, &value, "value"));
        }
    }

    struct attr num_rates = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(&s_priorities)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_rates, "num_priority_rates"));

    for(int i = 0; i < vec_size(&s_priorities); i++) {
        const struct good_priority *prio = &vec_AT(&s_priorities, i);

        struct attr attrs[] = {
            {.type = TYPE_FLOAT, .val.as_float = prio->gather_rate},
            {.type = TYPE_FLOAT, .val.as_float = prio->gathered},
            {.type = TYPE_FLOAT, .val.as_float = prio->gatherer_s},
            {.type = TYPE_INT,   .val.as_int = prio->allowed},
            {.type = TYPE_INT,   .val.as_int = prio->allowed_tick},
            {.type = TYPE_INT,   .val.as_int = prio->stocked_since},
        };
        for(int j = 0; j < ARR_SIZE(attrs); j++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[j], "priority_rate"));
        }
    }

    struct attr num_classes = (struct attr){
        .type = TYPE_INT,
        .val.as_int = s_nclasses
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_classes, "num_good_classes"));

    for(int i = 0; i < s_nclasses; i++) {
        struct attr name = (struct attr){ .type = TYPE_STRING };
        pf_strlcpy(name.val.as_string, s_classes[i].name, sizeof(name.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &name, "good_class"));

        struct attr nmembers = (struct attr){
            .type = TYPE_INT,
            .val.as_int = s_classes[i].n
        };
        CHK_TRUE_RET(Attr_Write(stream, &nmembers, "good_class_members"));

        for(int j = 0; j < s_classes[i].n; j++) {
            struct attr member = (struct attr){ .type = TYPE_STRING };
            pf_strlcpy(member.val.as_string, s_classes[i].members[j], sizeof(member.val.as_string));
            CHK_TRUE_RET(Attr_Write(stream, &member, "good_class_member"));
        }
    }

    const vec_district_t *lists[] = {&s_kept_home, &s_carried_out};
    for(int i = 0; i < ARR_SIZE(lists); i++) {
        struct attr num = (struct attr){
            .type = TYPE_INT,
            .val.as_int = vec_size(lists[i])
        };
        CHK_TRUE_RET(Attr_Write(stream, &num, "num_carry_out_districts"));
        for(int j = 0; j < vec_size(lists[i]); j++) {
            struct attr district = (struct attr){
                .type = TYPE_INT,
                .val.as_int = vec_AT(lists[i], j)
            };
            CHK_TRUE_RET(Attr_Write(stream, &district, "carry_out_district"));
        }
    }
    return true;
}

bool G_Automation_LoadPriorities(struct SDL_RWops *stream)
{
    struct attr attr;
    vec_priority_reset(&s_priorities);
    vec_district_reset(&s_kept_home);
    vec_district_reset(&s_carried_out);
    s_snapshot.valid = false;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_priorities = attr.val.as_int;

    for(int i = 0; i < num_priorities; i++) {

        struct good_priority prio = (struct good_priority){0};

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        prio.faction = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        prio.district = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        pf_strlcpy(prio.rname, attr.val.as_string, sizeof(prio.rname));

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_FLOAT);
        prio.weight = attr.val.as_float;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        prio.stock_target = attr.val.as_int;

        CHK_TRUE_RET(vec_priority_push(&s_priorities, prio));
    }

    for(int i = 0; i < MAX_FACTIONS; i++) {
        s_crew_size[i] = CREW_AUTO;
    }
    if(Attr_NextKeyIs(stream, "num_crew_sizes")) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_crews = attr.val.as_int;

        for(int i = 0; i < num_crews; i++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            if(i < MAX_FACTIONS) {
                s_crew_size[i] = MAX(attr.val.as_int, CREW_AUTO);
            }
        }
    }

    reset_options();
    if(Attr_NextKeyIs(stream, "num_sched_options")) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_options = attr.val.as_int;

        for(int i = 0; i < num_options; i++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_STRING);
            int opt = option_index(attr.val.as_string);

            for(int j = 0; j < MAX_FACTIONS; j++) {
                CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
                CHK_TRUE_RET(attr.type == TYPE_FLOAT);
                if(opt >= 0) {
                    s_options[j][opt] = attr.val.as_float;
                }
            }
        }
    }

    /* Saves made before the priorities' rates and holds were kept start them over */
    if(Attr_NextKeyIs(stream, "num_priority_rates")) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_rates = attr.val.as_int;

        for(int i = 0; i < num_rates; i++) {

            struct attr a[6];
            static const int types[ARR_SIZE(a)] = {TYPE_FLOAT, TYPE_FLOAT, TYPE_FLOAT, TYPE_INT, TYPE_INT, TYPE_INT};
            for(int j = 0; j < ARR_SIZE(a); j++) {
                CHK_TRUE_RET(Attr_Parse(stream, &a[j], true));
                CHK_TRUE_RET(a[j].type == types[j]);
            }
            if(i >= vec_size(&s_priorities))
                continue;
            struct good_priority *prio = &vec_AT(&s_priorities, i);
            prio->gather_rate = a[0].val.as_float;
            prio->gathered = a[1].val.as_float;
            prio->gatherer_s = a[2].val.as_float;
            prio->allowed = a[3].val.as_int;
            prio->allowed_tick = a[4].val.as_int;
            prio->stocked_since = a[5].val.as_int;
        }
    }

    /* Saves made before the good classes were kept have the ones the scripts set */
    if(Attr_NextKeyIs(stream, "num_good_classes")) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_classes = attr.val.as_int;
        CHK_TRUE_RET(num_classes <= MAX_CLASSES);
        s_nclasses = 0;

        for(int i = 0; i < num_classes; i++) {
            struct good_class *cls = &s_classes[s_nclasses++];

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_STRING);
            pf_strlcpy(cls->name, attr.val.as_string, sizeof(cls->name));

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            CHK_TRUE_RET(attr.val.as_int > 0 && attr.val.as_int <= MAX_CLASS_MEMBERS);
            cls->n = attr.val.as_int;

            for(int j = 0; j < cls->n; j++) {
                CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
                CHK_TRUE_RET(attr.type == TYPE_STRING);
                pf_strlcpy(cls->members[j], attr.val.as_string, sizeof(cls->members[j]));
            }
        }
    }

    /* Saves made before they were kept have them from the policy's next pass */
    vec_district_t *lists[] = {&s_kept_home, &s_carried_out};
    for(int i = 0; i < ARR_SIZE(lists) && Attr_NextKeyIs(stream, "num_carry_out_districts"); i++) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num = attr.val.as_int;
        for(int j = 0; j < num; j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            CHK_TRUE_RET(vec_district_push(lists[i], attr.val.as_int));
        }
    }
    return true;
}

static uint64_t det_str(uint64_t h, const char *str)
{
    return h64_mix(h, str ? kh_str_hash_func(str) : 0);
}

static const char *det_name(const char *str)
{
    return str ? str : "-";
}

static uint64_t det_entities(uint64_t h, const vec_entity_t *ents, const char *what, const char *dump)
{
    h = h64_mix(h, vec_size(ents));
    for(int i = 0; i < vec_size(ents); i++) {
        h = h64_mix(h, vec_AT(ents, i));
        if(dump) {
            printf("%s %s %d %u\n", dump, what, i, vec_AT(ents, i));
        }
    }
    return h;
}

static uint64_t det_lane(uint64_t h, const struct carry_lane *lane, const char *what, int i, const char *dump)
{
    h = h64_mix(h, (uint32_t)lane->faction);
    h = h64_mix(h, (uint32_t)lane->src_district);
    h = h64_mix(h, (uint32_t)lane->dest_district);
    h = det_str(h, lane->rname);
    h = h64_mix(h, (uint32_t)lane->by_carts);
    h = h64_mix_f(h, lane->last_eta_s);
    h = h64_mix(h, (uint32_t)lane->by_workers);
    h = h64_mix(h, (uint32_t)lane->uncovered);
    if(dump) {
        printf("%s %s %d f %d %d>%d %s carts %d eta %a workers %d uncovered %d\n", dump, what, i,
            lane->faction, lane->src_district, lane->dest_district, det_name(lane->rname), lane->by_carts,
            lane->last_eta_s, lane->by_workers, lane->uncovered);
    }
    return h;
}

static uint64_t det_fleet(uint64_t h, const struct cart_fleet *fleet, const char *what, int i, const char *dump)
{
    h = h64_mix(h, (uint32_t)fleet->ncarts);
    for(int j = 0; j < fleet->ncarts; j++) {
        const struct fleet_cart *cart = &fleet->carts[j];
        h = h64_mix(h, cart->uid);
        h = h64_mix_f(h, cart->speed);
        h = h64_mix_f(h, cart->free_s);
        h = h64_mix_vec2(h, cart->pos);
        h = h64_mix(h, cart->waiting);
        if(dump) {
            printf("%s %s %d cart %d %u speed %a free %a pos %a %a waiting %d\n", dump, what, i, j,
                cart->uid, cart->speed, cart->free_s, cart->pos.x, cart->pos.z, cart->waiting);
        }
    }
    return h;
}

uint64_t G_Automation_DetHash(const char *dump)
{
    uint64_t sum = 0;
    uint32_t uid;
    struct automation_state *astate;

    kh_foreach_val_ptr(s_entity_state_table, uid, astate, {
        uint64_t h = h64_mix(H64_SEED, uid);
        h = h64_mix(h, astate->state);
        h = h64_mix(h, (uint32_t)astate->transient_ticks);
        h = h64_mix(h, astate->automatic_transport);
        h = h64_mix(h, astate->transport_target);
        h = h64_mix(h, astate->automatic_work);
        h = det_str(h, astate->pinned);
        h = h64_mix(h, (uint32_t)astate->home_district);
        h = det_str(h, astate->working);
        h = h64_mix(h, astate->idle_walk);
        h = h64_mix_vec2(h, astate->idle_dest);
        h = h64_mix(h, astate->automatic_posts);
        h = h64_mix(h, astate->mobilized);
        h = h64_mix(h, astate->far_tick);
        h = h64_mix(h, astate->pooled);
        h = h64_mix(h, astate->pool);
        h = h64_mix(h, astate->pool_duty);
        h = h64_mix(h, astate->changed);
        h = h64_mix(h, astate->crew_listed);
        h = h64_mix(h, astate->cart_listed);
        h = h64_mix(h, astate->held);
        sum += h64_final(h);
        if(dump) {
            printf("%s %u state %d trans %d at %d target %u aw %d pinned '%s' home %d working '%s' iw %d "
                "dest %a %a ap %d mob %d far %u pooled %d pool %u pd %d ch %d crew %d cart %d held %d\n",
                dump, uid, astate->state, astate->transient_ticks, astate->automatic_transport,
                astate->transport_target, astate->automatic_work, det_name(astate->pinned), astate->home_district,
                det_name(astate->working), astate->idle_walk, astate->idle_dest.x, astate->idle_dest.z,
                astate->automatic_posts, astate->mobilized, astate->far_tick, astate->pooled, astate->pool,
                astate->pool_duty, astate->changed, astate->crew_listed, astate->cart_listed, astate->held);
        }
    });

    uint32_t key;
    uint32_t count;
    kh_foreach(s_transport_count, key, count, {
        sum += h64_final(h64_mix(h64_mix(h64_mix(H64_SEED, 1), key), count));
        if(dump) {
            printf("%s transport_count %u %u\n", dump, key, count);
        }
    });
    kh_foreach(s_reassigned, key, count, {
        sum += h64_final(h64_mix(h64_mix(h64_mix(H64_SEED, 2), key), count));
        if(dump) {
            printf("%s reassigned %u %u\n", dump, key, count);
        }
    });
    struct pool_census census;
    kh_foreach(s_pools, key, census, {
        uint64_t h = h64_mix(h64_mix(H64_SEED, 3), key);
        h = h64_mix(h, (uint32_t)census.workers);
        h = h64_mix(h, (uint32_t)census.carriers);
        h = h64_mix(h, (uint32_t)census.builders);
        sum += h64_final(h);
        if(dump) {
            printf("%s pool %u workers %d carriers %d builders %d\n", dump, key, census.workers,
                census.carriers, census.builders);
        }
    });
    uint64_t key64;
    struct pending pend;
    kh_foreach(s_pending, key64, pend, {
        uint64_t h = det_str(h64_mix(h64_mix(H64_SEED, 4), pend.site), pend.rname);
        h = h64_mix(h, pend.since_tick);
        h = h64_mix(h, pend.posted_tick);
        h = h64_mix(h, pend.met_tick);
        h = h64_mix(h, pend.reason);
        h = h64_mix(h, pend.touched);
        h = h64_mix(h, (uint32_t)pend.tier);
        sum += h64_final(h);
        if(dump) {
            printf("%s pending %u %s since %u posted %u met %u reason %d touched %d tier %d\n", dump,
                pend.site, det_name(pend.rname), pend.since_tick, pend.posted_tick, pend.met_tick, pend.reason,
                pend.touched, pend.tier);
        }
    });
    kh_foreach_key(s_no_work, key64, {
        sum += h64_final(h64_mix(h64_mix(H64_SEED, 5), key64));
        if(dump) {
            printf("%s no_work %llx\n", dump, (unsigned long long)key64);
        }
    });

    /* Ordered state: the lists in their order, the rest by index */
    uint64_t h = h64_mix(H64_SEED, 6);
    h = det_entities(h, &s_stopping, "stopping", dump);
    h = det_entities(h, &s_changed, "changed", dump);
    h = det_entities(h, &s_crew_listed, "crew_listed", dump);
    h = det_entities(h, &s_cart_listed, "cart_listed", dump);
    for(int i = 0; i < JOB_PASS_TICKS; i++) {
        h = h64_mix(h, s_work_cursor[i]);
    }
    h = h64_mix(h, s_jobs_capped);
    h = h64_mix(h, s_tick);
    h = h64_mix(h, s_tick_due);
    h = h64_mix(h, s_judging_due);
    h = h64_mix(h, s_counts_stale);
    for(int i = 0; i < MAX_FACTIONS; i++) {
        h = h64_mix(h, (uint32_t)s_crew_size[i]);
        h = h64_mix(h, s_far_tick[i]);
        for(int j = 0; j < NUM_SCHED_OPTIONS; j++) {
            h = h64_mix_f(h, s_options[i][j]);
        }
        h = det_fleet(h, &s_fleets[i], "fleet", i, dump);
    }
    for(int i = 0; i < vec_size(&s_priorities); i++) {
        const struct good_priority *p = &vec_AT(&s_priorities, i);
        h = h64_mix(h, (uint32_t)p->faction);
        h = h64_mix(h, (uint32_t)p->district);
        h = det_str(h, p->rname);
        h = h64_mix_f(h, p->weight);
        h = h64_mix(h, (uint32_t)p->stock_target);
        h = h64_mix_f(h, p->gather_rate);
        h = h64_mix_f(h, p->gathered);
        h = h64_mix_f(h, p->gatherer_s);
        h = h64_mix(h, (uint32_t)p->allowed);
        h = h64_mix(h, p->allowed_tick);
        h = h64_mix(h, p->stocked_since);
        if(dump) {
            printf("%s priority %d f %d d %d %s w %a target %d rate %a gathered %a gs %a allowed %d at %u "
                "stocked %u\n", dump, i, p->faction, p->district, det_name(p->rname), p->weight, p->stock_target,
                p->gather_rate, p->gathered, p->gatherer_s, p->allowed, p->allowed_tick, p->stocked_since);
        }
    }
    for(int i = 0; i < vec_size(&s_kept_home); i++) {
        h = h64_mix(h, (uint32_t)vec_AT(&s_kept_home, i));
    }
    for(int i = 0; i < vec_size(&s_carried_out); i++) {
        h = h64_mix(h, (uint32_t)vec_AT(&s_carried_out, i) + 0x10000u);
    }
    for(size_t i = 0; i < s_nlanes; i++) {
        h = det_lane(h, &s_lanes[i], "lane", (int)i, dump);
    }
    for(size_t i = 0; i < s_nlanes_next; i++) {
        h = det_lane(h, &s_lanes_next[i], "lane_next", (int)i, dump);
    }
    h = h64_mix(h, s_judging.active);
    h = h64_mix(h, s_judging.next);
    h = h64_mix(h, (uint32_t)s_judging.slices_left);
    h = h64_mix(h, vec_size(&s_judging.requests));
    for(int i = 0; i < vec_size(&s_judging.requests); i++) {
        const struct job_request *req = &vec_AT(&s_judging.requests, i);
        h = h64_mix(h, req->site);
        h = det_str(h, req->rname);
        h = h64_mix(h, (uint32_t)req->shortfall);
        h = h64_mix(h, (uint32_t)req->tier);
        h = h64_mix_f(h, req->key);
        h = h64_mix(h, (uint32_t)req->held);
        h = h64_mix(h, (uint32_t)req->gather);
        h = h64_mix(h, req->fed);
    }
    for(int i = 0; i < MAX_FACTIONS; i++) {
        h = det_fleet(h, &s_judging.fleets[i], "judging_fleet", i, dump);
    }
    for(size_t i = 0; i < s_nsite_waits; i++) {
        h = h64_mix(h, (uint32_t)s_site_waits[i].district);
        h = det_str(h, s_site_waits[i].rname);
        h = h64_mix(h, (uint32_t)s_site_waits[i].amount);
    }
    if(dump) {
        printf("%s globals tick %u due %d jdue %d capped %d stale %d cursors", dump, s_tick, s_tick_due,
            s_judging_due, s_jobs_capped, s_counts_stale);
        for(int i = 0; i < JOB_PASS_TICKS; i++) {
            printf(" %u", s_work_cursor[i]);
        }
        printf(" judging %d next %zu left %d nreq %d nlanes %zu %zu waits %zu\n", s_judging.active,
            s_judging.next, s_judging.slices_left, (int)vec_size(&s_judging.requests), s_nlanes,
            s_nlanes_next, s_nsite_waits);
        for(int i = 0; i < MAX_FACTIONS; i++) {
            printf("%s options %d", dump, i);
            for(int j = 0; j < NUM_SCHED_OPTIONS; j++) {
                printf(" %a", s_options[i][j]);
            }
            printf(" crew %d far %u\n", s_crew_size[i], s_far_tick[i]);
        }
    }
    sum += h64_final(h);
    return h64_final(h64_mix(sum, kh_size(s_entity_state_table)));
}

uint64_t G_Automation_DetHashMemos(const char *dump)
{
    uint64_t h = H64_SEED;
    for(int i = 0; i < NODE_MEMO_SLOTS; i++) {
        const struct node_memo *m = &s_node_memo[i];
        h = h64_mix(h, m->used);
        if(!m->used)
            continue;
        h = det_str(h, m->rname);
        h = h64_mix_vec2(h, m->origin);
        h = h64_mix_f(h, m->radius);
        h = h64_mix(h, m->tick);
        h = h64_mix(h, m->changes);
        h = h64_mix(h, m->checked);
        h = h64_mix(h, m->asked);
        h = h64_mix(h, m->nnodes);
        for(uint32_t j = 0; j < m->nnodes; j++) {
            h = h64_mix(h, m->nodes[j]);
        }
        if(dump) {
            printf("%s node %d %s at %a %a r %a tick %u changes %u checked %u asked %u n %u\n", dump, i,
                det_name(m->rname), m->origin.x, m->origin.z, m->radius, m->tick, m->changes, m->checked, m->asked,
                m->nnodes);
        }
    }
    for(size_t i = 0; i < s_nlistings; i++) {
        const struct good_listing *l = &s_listings[i];
        h = det_str(h, l->rname);
        h = h64_mix(h, l->changes);
        h = h64_mix(h, l->listed);
        h = h64_mix(h, l->nnodes);
        for(size_t j = 0; j < l->nnodes; j++) {
            h = h64_mix(h, l->nodes[j]);
            h = h64_mix_vec2(h, l->pos[j]);
            h = h64_mix(h, l->moves[j]);
        }
        if(dump) {
            printf("%s listing %zu %s changes %u listed %d n %zu\n", dump, i, det_name(l->rname), l->changes,
                l->listed, l->nnodes);
        }
    }
    for(int i = 0; i < DRAW_MEMO_SLOTS; i++) {
        const struct draw_memo *m = &s_draw_memo[i];
        h = h64_mix(h, m->used);
        if(!m->used)
            continue;
        h = det_str(h, m->rname);
        h = h64_mix(h, (uint32_t)m->faction);
        h = h64_mix(h, m->tick);
        h = h64_mix(h, (uint32_t)m->gatherers);
        if(dump) {
            printf("%s draw %d %s f %d tick %u gatherers %d\n", dump, i, det_name(m->rname), m->faction, m->tick,
                m->gatherers);
        }
    }
    for(int i = 0; i < NEAR_MEMO_SLOTS; i++) {
        const struct near_memo *m = &s_near_memo[i];
        h = h64_mix(h, m->used);
        if(!m->used)
            continue;
        h = h64_mix(h, m->site);
        h = det_str(h, m->rname);
        h = h64_mix(h, m->tick);
        h = h64_mix(h, m->near);
        if(dump) {
            printf("%s near %d %u %s tick %u near %d\n", dump, i, m->site, det_name(m->rname), m->tick, m->near);
        }
    }
    /* The generations it stands on are the process's counters, which a load does not restore */
    h = h64_mix(h, s_reach_tick);
    uint64_t sum = 0;
    if(s_reach_reads) {
        uint64_t key;
        bool open;
        kh_foreach(s_reach_reads, key, open, {
            sum += h64_final(h64_mix(h64_mix(H64_SEED, key), open));
            if(dump) {
                printf("%s reach %llx %d\n", dump, (unsigned long long)key, open);
            }
        });
    }
    if(dump) {
        printf("%s reach_tick %u pos_gen %llu clears %llu nreads %u\n", dump, s_reach_tick,
            (unsigned long long)s_reach_pos_gen, (unsigned long long)s_reach_clears,
            s_reach_reads ? (unsigned)kh_size(s_reach_reads) : 0);
    }
    return h64_final(h64_mix(h, sum));
}

/* The requests' waits, the units whose work ended, where each tick's searches
 * go on from and when the pools and the carts were last turned to other work
 */
static bool save_requests(struct SDL_RWops *stream)
{
    struct attr num_pending = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_pending)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_pending, "num_pending"));

    struct pending pend;
    uint64_t pkey;
    (void)pkey;
    kh_foreach(s_pending, pkey, pend, {
        struct attr rname = (struct attr){ .type = TYPE_STRING };
        pf_strlcpy(rname.val.as_string, pend.rname, sizeof(rname.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &rname, "pending_rname"));

        struct attr attrs[] = {
            {.type = TYPE_INT,  .val.as_int = pend.site},
            {.type = TYPE_INT,  .val.as_int = pend.since_tick},
            {.type = TYPE_INT,  .val.as_int = pend.posted_tick},
            {.type = TYPE_INT,  .val.as_int = pend.met_tick},
            {.type = TYPE_INT,  .val.as_int = pend.reason},
            {.type = TYPE_BOOL, .val.as_bool = pend.touched},
            {.type = TYPE_INT,  .val.as_int = pend.tier},
        };
        for(int i = 0; i < ARR_SIZE(attrs); i++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[i], "pending"));
        }
    });

    struct attr num_stopping = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(&s_stopping)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_stopping, "num_stopping"));
    for(int i = 0; i < vec_size(&s_stopping); i++) {
        struct attr uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = vec_AT(&s_stopping, i)
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid, "stopping"));
    }

    for(int i = 0; i < JOB_PASS_TICKS; i++) {
        struct attr cursor = (struct attr){
            .type = TYPE_INT,
            .val.as_int = s_work_cursor[i]
        };
        CHK_TRUE_RET(Attr_Write(stream, &cursor, "work_cursor"));
    }

    struct attr num_reassigned = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_reassigned)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_reassigned, "num_reassigned"));

    uint32_t key, tick;
    kh_foreach(s_reassigned, key, tick, {
        struct attr pool = (struct attr){
            .type = TYPE_INT,
            .val.as_int = key
        };
        CHK_TRUE_RET(Attr_Write(stream, &pool, "reassigned_pool"));
        struct attr when = (struct attr){
            .type = TYPE_INT,
            .val.as_int = tick
        };
        CHK_TRUE_RET(Attr_Write(stream, &when, "reassigned_tick"));
    });

    for(int i = 0; i < MAX_FACTIONS; i++) {
        struct attr far = (struct attr){
            .type = TYPE_INT,
            .val.as_int = s_far_tick[i]
        };
        CHK_TRUE_RET(Attr_Write(stream, &far, "far_tick"));
    }
    return true;
}

static bool load_requests(struct SDL_RWops *stream)
{
    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_pending = attr.val.as_int;

    kh_clear(pending, s_pending);
    for(int i = 0; i < num_pending; i++) {

        struct attr rname;
        CHK_TRUE_RET(Attr_Parse(stream, &rname, true));
        CHK_TRUE_RET(rname.type == TYPE_STRING);

        struct attr a[7];
        static const int types[ARR_SIZE(a)] = {TYPE_INT, TYPE_INT, TYPE_INT, TYPE_INT, TYPE_INT, TYPE_BOOL, TYPE_INT};
        for(int j = 0; j < ARR_SIZE(a); j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &a[j], true));
            CHK_TRUE_RET(a[j].type == types[j]);
        }

        /* Keyed by the name the sites hold, as the live entries are */
        uint32_t site = a[0].val.as_int;
        const char *name = G_StorageSite_InternName(rname.val.as_string);
        if(!name || !G_EntityExists(site))
            continue;

        int status;
        khiter_t k = kh_put(pending, s_pending, pending_key(site, name), &status);
        CHK_TRUE_RET(status != -1);
        kh_value(s_pending, k) = (struct pending){
            .site = site,
            .rname = name,
            .since_tick = a[1].val.as_int,
            .posted_tick = a[2].val.as_int,
            .met_tick = a[3].val.as_int,
            .reason = a[4].val.as_int,
            .touched = a[5].val.as_bool,
            .tier = a[6].val.as_int,
        };
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_stopping = attr.val.as_int;

    vec_entity_reset(&s_stopping);
    for(int i = 0; i < num_stopping; i++) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        if(astate_get(attr.val.as_int)) {
            CHK_TRUE_RET(vec_entity_push(&s_stopping, attr.val.as_int));
        }
    }

    for(int i = 0; i < JOB_PASS_TICKS; i++) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        s_work_cursor[i] = attr.val.as_int;
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_reassigned = attr.val.as_int;

    kh_clear(count, s_reassigned);
    for(int i = 0; i < num_reassigned; i++) {
        struct attr pool, when;
        CHK_TRUE_RET(Attr_Parse(stream, &pool, true));
        CHK_TRUE_RET(pool.type == TYPE_INT);
        CHK_TRUE_RET(Attr_Parse(stream, &when, true));
        CHK_TRUE_RET(when.type == TYPE_INT);

        int status;
        khiter_t k = kh_put(count, s_reassigned, (uint32_t)pool.val.as_int, &status);
        CHK_TRUE_RET(status != -1);
        kh_value(s_reassigned, k) = when.val.as_int;
    }

    for(int i = 0; i < MAX_FACTIONS; i++) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        s_far_tick[i] = attr.val.as_int;
    }
    return true;
}

void G_Automation_SaveBarrier(void)
{
    if(s_judging.active) {
        judging_run(SIZE_MAX);
    }
    /* What a finished pass leaves is read again only after the next one begins */
    vec_request_reset(&s_judging.requests);
    s_judging.next = 0;
    s_judging.slices_left = 0;
    s_judging_due = false;
    s_nlanes = 0;
    s_nlanes_next = 0;

    memset(s_node_memo, 0, sizeof(s_node_memo));
    memset(s_draw_memo, 0, sizeof(s_draw_memo));
    memset(s_near_memo, 0, sizeof(s_near_memo));
    s_nlistings = 0;
    s_snapshot.valid = false;
    if(s_reach_reads) {
        kh_clear(reach, s_reach_reads);
    }
    s_reach_tick = 0;

    kh_clear(kind, s_no_work);
    s_jobs_capped = false;
    s_nsite_waits = 0;
    memset(s_nupkeep, 0, sizeof(s_nupkeep));
}

void G_Automation_Settle(void)
{
    counts_rebuild();
}

bool G_Automation_SaveState(struct SDL_RWops *stream)
{
    struct attr num_ents = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_entity_state_table)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_ents, "num_ents"));

    uint32_t key;
    struct automation_state astate;

    kh_foreach(s_entity_state_table, key, astate, {

        struct attr uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = key
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid, "uid"));

        struct attr state = (struct attr){
            .type = TYPE_INT,
            .val.as_int = astate.state
        };
        CHK_TRUE_RET(Attr_Write(stream, &state, "state"));

        struct attr transient_ticks = (struct attr){
            .type = TYPE_INT,
            .val.as_int = astate.transient_ticks
        };
        CHK_TRUE_RET(Attr_Write(stream, &transient_ticks, "transient_ticks"));

        struct attr automatic_transport = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = astate.automatic_transport
        };
        CHK_TRUE_RET(Attr_Write(stream, &automatic_transport, "automatic_transport"));

        struct attr transport_target = (struct attr){
            .type = TYPE_INT,
            .val.as_int = astate.transport_target
        };
        CHK_TRUE_RET(Attr_Write(stream, &transport_target, "transport_target"));

        struct attr automatic_work = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = astate.automatic_work
        };
        CHK_TRUE_RET(Attr_Write(stream, &automatic_work, "automatic_work"));

        struct attr pinned = (struct attr){ .type = TYPE_STRING };
        pf_strlcpy(pinned.val.as_string, astate.pinned, sizeof(pinned.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &pinned, "pinned"));

        struct attr home_district = (struct attr){
            .type = TYPE_INT,
            .val.as_int = astate.home_district
        };
        CHK_TRUE_RET(Attr_Write(stream, &home_district, "home_district"));

        struct attr working = (struct attr){ .type = TYPE_STRING };
        pf_strlcpy(working.val.as_string, astate.working, sizeof(working.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &working, "working"));

        struct attr automatic_posts = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = astate.automatic_posts
        };
        CHK_TRUE_RET(Attr_Write(stream, &automatic_posts, "automatic_posts"));

        struct attr mobilized = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = astate.mobilized
        };
        CHK_TRUE_RET(Attr_Write(stream, &mobilized, "mobilized"));

        struct attr idle_walk = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = astate.idle_walk
        };
        CHK_TRUE_RET(Attr_Write(stream, &idle_walk, "idle_walk"));

        struct attr idle_dest = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = astate.idle_dest
        };
        CHK_TRUE_RET(Attr_Write(stream, &idle_dest, "idle_dest"));

        struct attr far_tick = (struct attr){
            .type = TYPE_INT,
            .val.as_int = astate.far_tick
        };
        CHK_TRUE_RET(Attr_Write(stream, &far_tick, "far_tick"));
        Sched_TryYield();
    });

    struct attr num_sites = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_transport_count)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_sites, "num_sites"));

    uint32_t count;
    kh_foreach(s_transport_count, key, count, {

        struct attr uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = key
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid, "uid"));

        struct attr count_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = count
        };
        CHK_TRUE_RET(Attr_Write(stream, &count_attr, "count"));
        Sched_TryYield();
    });
    return save_requests(stream);
}

bool G_Automation_LoadState(struct SDL_RWops *stream)
{
    s_snapshot.valid = false;
    s_counts_stale = true;
    sync_tick();
    if(s_reach_reads) {
        kh_clear(reach, s_reach_reads);
    }
    s_reach_tick = 0;
    struct attr attr;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_ents = attr.val.as_int;
    Sched_TryYield();

    for(int i = 0; i < num_ents; i++) {

        uint32_t uid;
        struct automation_state *astate;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uid = attr.val.as_int;

        /* The entity should have already been loaded from the scripting state */
        khiter_t k = kh_get(state, s_entity_state_table, uid);
        CHK_TRUE_RET(k != kh_end(s_entity_state_table));
        astate = &kh_value(s_entity_state_table, k);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        astate->state = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        astate->transient_ticks = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        astate->automatic_transport = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        astate->transport_target = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        astate->automatic_work = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        pf_strlcpy(astate->pinned, attr.val.as_string, sizeof(astate->pinned));

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        astate->home_district = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        pf_strlcpy(astate->working, attr.val.as_string, sizeof(astate->working));

        /* Saves from before the player's orders made a worker his own kept it
         * on the order for a while after; it is now his */
        if(Attr_NextKeyIs(stream, "ordered")) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_BOOL);
            if(attr.val.as_bool) {
                astate->automatic_work = false;
                astate->automatic_transport = false;
                astate->home_district = 0;
            }
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
        }
        if(Attr_NextKeyIs(stream, "automatic_posts")) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_BOOL);
            astate->automatic_posts = attr.val.as_bool;
        }
        if(Attr_NextKeyIs(stream, "mobilized")) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_BOOL);
            astate->mobilized = attr.val.as_bool;
        }
        if(Attr_NextKeyIs(stream, "idle_walk")) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_BOOL);
            astate->idle_walk = attr.val.as_bool;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_VEC2);
            astate->idle_dest = attr.val.as_vec2;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            astate->far_tick = attr.val.as_int;
        }
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_sites = attr.val.as_int;

    for(int i = 0; i < num_sites; i++) {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uint32_t uid = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uint32_t count = attr.val.as_int;

        khiter_t k = kh_get(count, s_transport_count, uid);
        if(k == kh_end(s_transport_count)) {
            int status;
            k = kh_put(count, s_transport_count, uid, &status);
            CHK_TRUE_RET(status != -1);
        }
        kh_val(s_transport_count, k) = count;
        Sched_TryYield();
    }

    /* Saves made before the requests' waits were kept start them over */
    if(!Attr_NextKeyIs(stream, "num_pending"))
        return true;
    return load_requests(stream);
}

