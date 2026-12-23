/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2018-2026 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_GAME_COMBAT

#include "combat.h"
#include "game_private.h"
#include "move_harness.h"
#include "../move/public/movement.h"
#include "building.h"
#include "fog_of_war.h"
#include "position.h"
#include "garrison.h"
#include "cluster.h"
#include "storage_site.h"
#include "snapshot.h"
#include "public/game.h"
#include "../ui/public/ui.h"
#include "../event/public/event.h"
#include "../entity.h"
#include "../main.h"
#include "../input.h"
#include "../perf/public/perf.h"
#include "../settings.h"
#include "../sched/public/sched.h"
#include "../sched/public/task.h"
#include "../asset/public/asset_load.h"
#include "../sprite.h"
#include "../phys/public/collision.h"
#include "../render/public/render.h"
#include "../render/public/render_ctrl.h"
#include "../phys/public/phys.h"
#include "../lib/public/khash.h"
#include "../lib/public/attr.h"
#include "../lib/public/pf_string.h"
#include "../perf/public/mem.h"
#include "../lib/public/queue.h"
#include "../lib/public/string_intern.h"
#include "../lib/public/lockfree.h"
#include "../lib/public/compiler.h"
#include "../lib/public/hash64.h"

#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <SDL.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_GAME, MEM_SUB_GAME_COMBAT)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_GAME, MEM_SUB_GAME_COMBAT)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_GAME, MEM_SUB_GAME_COMBAT)


#define TARGET_ACQUISITION_RANGE     (100.0f)
/* Non-combatant hang-back threat radii; the trigger/safe pairs form two
 * hysteresis bands. */
#define NONCOMBATANT_FLEE_TRIGGER_RANGE (30.0f)  /* enemy closer -> run away */
#define NONCOMBATANT_FLEE_SAFE_RANGE    (45.0f)  /* no enemy within -> stop running, stand */
#define NONCOMBATANT_HOLD_TRIGGER_RANGE (60.0f)  /* enemy closer -> freeze the advance */
#define NONCOMBATANT_HOLD_SAFE_RANGE    (80.0f)  /* no enemy within -> resume the advance */
/* Re-targeting eagerness scales with distance: a unit right behind the fight
 * waits in line on its live target, a far backline unit re-picks freely, with
 * a linear cadence ramp between. A dead target is always replaced.
 */
#define RETARGET_QUEUE_RANGE         (40.0f)
#define RETARGET_EAGER_RANGE         (80.0f)
/* Diagnostics behind pf.debug.log_combat_diag: an enemy drawing fire from
 * this many units is logged every period, with its hits and any hit that
 * changed nothing about it.
 */
#define HOT_TARGET_MIN_ATTACKERS     (8)
#define HOT_TARGET_PERIOD_TICKS      (20)
#define HOT_TARGET_NODMG_LOG_MAX     (4)
#define HOT_TARGET_ATTACKERS_LISTED  (16)
#define HOT_TARGET_SHOTS_LOGGED      (4)
#define RETARGET_HOLD_MAX            (5)
/* A melee chaser closer than its personal pin range waits in line behind the
 * front instead of following the shared enemy-seek field around it; farther
 * units flank. The per-unit roll makes the pinned depth ragged: at infantry
 * spacing the second and third ranks always pin, the sixth never.
 */
#define SEEK_PIN_RANGE_MIN           (25.0f)
#define SEEK_PIN_RANGE_MAX           (50.0f)
#define PROJECTILE_DEFAULT_SPEED     (100.0f)
#define EPSILON                      (1.0f/1024)
#define DEFAULT_ATTACK_PERIOD        (4.0f/3.0f)
#define COMBAT_FIRE_FACING_TOLERANCE (15.0f)
#define MAX(a, b)                    ((a) > (b) ? (a) : (b))
#define MIN(a, b)                    ((a) < (b) ? (a) : (b))
#define ARR_SIZE(a)                  (sizeof(a)/sizeof(a[0]))
#define X_BINS_PER_CHUNK             (8)
#define Z_BINS_PER_CHUNK             (8)
#define MAX_COMBAT_TASKS             (64)
#define VIEW_FILL_CHUNK              (128)
#define DEFAULT_CORPSE_DURATION_SECS (30)
#define COMBAT_SNAP_SECTIONS         (SNAP_SECTION(SNAP_FACTION_IDS) | SNAP_SECTION(SNAP_POSITIONS)    \
                                    | SNAP_SECTION(SNAP_POS_GRID) | SNAP_SECTION(SNAP_SEL_RADIUSES)   \
                                    | SNAP_SECTION(SNAP_TRANSFORMS) | SNAP_SECTION(SNAP_DIPLOMACY)    \
                                    | SNAP_SECTION(SNAP_FOG) | SNAP_SECTION(SNAP_BUILDINGS))

#define CHK_TRUE_RET(_pred)         \
    do{                             \
        if(!(_pred))                \
            return false;           \
    }while(0)

/*
 *                    Start
 *                      |
 *                      V
 *(enter atk range)+--[STATE_NOT_IN_COMBAT]<---------------------------+
 **attack begins*  |    |(enter acquire but not attack range)          |
 *                 |    V                                              |
 *                 |  [STATE_MOVING_TO_TARGET]<-+                      |
 *                 |    |(enter attack range)   |(leave attack range)  |(target dies)
 *                 |    |*attack begins*        |*attack ends*         |*attack ends*
 *                 |    |              +--------+----------------------+
 *                 |    V              |
 *                 +->[STATE_TURNING_TO_TARGET]<--+<---------------------+
 *                      |(target alive)           |                      |
 *                      |                         |                      |
 *                      V                         |                      |
 *                    [STATE_CAN_ATTACK]          |                      |
 *                      |                         |                      |
 *                      |(facing target)          |                      |
 *                      |                         |                      |
 *                 +----+                         |                      |
 *                 |    |                         |                      |
 *                 |    |(animated)               |                      |
 *                 |    V                         |(anim cycle finishes) |(attack time elapsed)
 *   (not animated)|  [STATE_ATTACK_ANIM_PLAYING]-+                      |
 *                 |                                                     |
 *                 +->[STATE_ATTACKING]----------------------------------+
 * 
 * From any of the states, an entity can move to the [STATE_DEATH_ANIM_PLAYING] 
 * state upon receiving a fatal hit. At the next EVENT_ANIM_CYCLE_FINISHED
 * event, the entity is reaped.
 */

struct combatstats{
    int   max_hp;
    int   base_dmg;         /* The base damage per hit */
    int   base_armour;      /* Flat armour points. Valid range: [ARMOUR_MIN_POINTS - ARMOUR_MAX_POINTS] */
    float attack_range;
    int   dmg_type;
    int   armour_type;
};

/* The running total of every live modifier of each kind, kept as a sum so the
 * damage path never walks the modifier list.
 */
struct combatmods{
    float bonus[COMBAT_MOD_MAX];
};

struct combatstate{
    struct combatstats stats;
    struct combatmods  mods;
    int                current_hp;
    /* Takes no damage and cannot be killed by an attack. */
    bool               invulnerable;
    enum combat_stance stance;
    enum{
        STATE_NOT_IN_COMBAT,
        STATE_MOVING_TO_TARGET,
        STATE_MOVING_TO_TARGET_LOCKED,
        STATE_CAN_ATTACK,
        STATE_ATTACK_ANIM_PLAYING,
        STATE_DEATH_ANIM_PLAYING,
        STATE_ATTACKING,
        STATE_TURNING_TO_TARGET,
        /* Non-combatant hang-back: holding the advance / giving ground. */
        STATE_STANDING_GROUND,
        STATE_NON_COMBATANT_FLEEING,
    }state;
    /* Set between a sent EVENT_ATTACK_START and its matching EVENT_ATTACK_END so
     * that the two are always emitted as a pair; clients may assert the pairing.
     */
    bool               attack_notified;
    bool               sticky;
    uint32_t           target_uid;
    /* Ticks before a live target may be swapped for a closer one */
    uint16_t           retarget_hold;
    /* The seek pin last handed to movement; NULL_UID when unpinned */
    uint32_t           seek_pin_uid;
    /* If the target gained a target while moving, save and restore
     * its' intial move command once it finishes combat. */
    bool               move_cmd_interrupted;
    bool               move_cmd_attacking;
    vec2_t             move_cmd_xz;
    uint32_t           attack_start_tick;
    /* only used by ranged entities */
    struct proj_desc      pd;
    struct proj_fire_desc fd;
    /* Optional model to be displayed after an entity's death */
    const char        *corpse_dir;
    const char        *corpse_pfobj;
    vec3_t             corpse_scale;
    /* Shots left, or AMMO_UNLIMITED; a unit out of them is harmless until resupplied */
    int                ammo;
};

struct combat_work_in{
    uint32_t ent_uid;
};

enum combat_action{
    COMBAT_ACTION_NONE,
    COMBAT_ACTION_TARGET_ENEMY,
    COMBAT_ACTION_STOP_COMBAT,
    COMBAT_ACTION_TURN_TO_TARGET,
    COMBAT_ACTION_STOP_MOVEMENT,
    COMBAT_ACTION_MOVE_IN_RANGE,
    COMBAT_ACTION_MOVE_IN_RANGE_IF_STILL,
    COMBAT_ACTION_ANIMATED_ATTACK,
    COMBAT_ACTION_ATTACK_IF_STILL,
    COMBAT_ACTION_TRYHIT,
    COMBAT_ACTION_HOLD_GROUND,
    COMBAT_ACTION_FLEE,
    COMBAT_ACTION_RESUME_MOVE
};

struct combat_work_out{
    uint32_t           ent_uid;
    struct combatstate next_state;
    bool               notify_attack_end;
    enum combat_action action;
    struct attr        action_args[2];
};

struct combat_task_arg{
    size_t    begin_idx;
    size_t    end_idx;
    uint64_t *done_pc;
};

/* The substet of the gamestate necessary
 * for deriving the next combat state for 
 * each entity.
 */
struct combat_gamestate{
    /* What the tables below are read from */
    struct world_snapshot *snap;
    uint16_t               factions;
    uint16_t               player_factions;
    bool                   fog_enabled;
    khash_t(pos)          *positions;
    bg_ent_t              *postree;
    void                  *transforms;
    khash_t(range)        *sel_radiuses;
    khash_t(id)           *faction_ids;
    enum diplomacy_state (*diptable)[MAX_FACTIONS];
    void                  *buildstate;
    uint32_t              *fog_state;
};

enum{
    VIEW_FOUNDED   = 1 << 0,
    VIEW_COMPLETED = 1 << 1,
};

/* What the work reads of an entity with a combat state, as it was at the tick
 * the work was submitted
 */
struct view_ent{
    vec2_t              xz;
    uint32_t            flags;
    uint8_t             faction_id;
    uint8_t             bstate;
    float               y;
    float               sel_radius;
    quat_t              rot;
    vec3_t              scale;
    struct aabb         aabb;
    /* A copy of the combat state, in the view's own array */
    struct combatstate *cs;
    uint32_t            uid;
};

/* The entities of the combat state table in the order the work is pushed, and
 * the slot of each by uid
 */
struct combat_view{
    struct view_ent    *ents;
    struct combatstate *states;
    size_t              nents, cap;
    /* One past the uid's slot, 0 for none */
    uint32_t           *slot_by_uid;
    size_t              uid_cap;
    /* Copies of the factions' bin counts, for the factions in the game */
    uint16_t           *fac_refcnts[MAX_FACTIONS];
    size_t              nbins;
};

struct combat_work{
    struct memstack         mem;
    struct combat_gamestate gamestate;
    struct combat_work_in  *in;
    struct combat_work_out *out;
    size_t                  nwork;
    size_t                  ntasks;
    /* The game's clock at the tick that submitted the work, its 'now' */
    uint32_t                ticks;
    uint64_t                submit_tick;
    uint32_t                tids[MAX_COMBAT_TASKS];
    struct future           futures[MAX_COMBAT_TASKS];
    /* When each task finished, for the join slack log */
    uint64_t                done_pcs[MAX_COMBAT_TASKS];
};

enum combat_cmd_type{
    COMBAT_CMD_ADD,
    COMBAT_CMD_REMOVE,
    COMBAT_CMD_ADD_REF,
    COMBAT_CMD_REMOVE_REF,
    COMBAT_CMD_UPDATE_REF,
    COMBAT_CMD_TRYHIT,
    COMBAT_CMD_ATTACK_UNIT,
    COMBAT_CMD_STOP_ATTACK,
    COMBAT_CMD_SET_STANCE,
    COMBAT_CMD_SET_CURRENT_HP,
    COMBAT_CMD_SET_BASE_ARMOUR,
    COMBAT_CMD_SET_BASE_DAMAGE,
    COMBAT_CMD_SET_MAX_HP,
    COMBAT_CMD_KILL,
    COMBAT_CMD_SET_RANGE,
    COMBAT_CMD_CLEAR_SAVED_MOVE_CMD,
    COMBAT_CMD_SET_PROJ_DESC,
    COMBAT_CMD_SET_PROJ_FIRE_DESC,
    COMBAT_CMD_SET_CORPSE_MODEL,
    COMBAT_CMD_PROJ_HIT,
    COMBAT_CMD_SET_DAMAGE_TYPE,
    COMBAT_CMD_SET_ARMOUR_TYPE,
    COMBAT_CMD_SET_DAMAGE_TABLE,
    COMBAT_CMD_SET_INVULNERABLE,
    COMBAT_CMD_ADD_MODIFIER,
    COMBAT_CMD_REMOVE_MODIFIER,
    COMBAT_CMD_CLEAR_MODIFIERS,
    COMBAT_CMD_SET_GROUP_BONUS,
    COMBAT_CMD_CLEAR_GROUP_BONUS,
    COMBAT_CMD_REFRESH_BONUSES,
    COMBAT_CMD_SET_AMMO,
    COMBAT_CMD_NTYPES
};

/* Commands carry small typed payloads; the uid is hoisted out of the union so
 * the queue-snooping helpers can read it uniformly (0 for commands that don't
 * target an entity).
 */
struct combat_cmd{
    enum combat_cmd_type type;
    uint32_t             uid;
    union{
        struct{
            enum combat_stance initial;
        }add;
        struct{
            int    faction_id;
            vec2_t pos;
        }add_ref;
        struct{
            int    faction_id;
            vec2_t pos;
        }remove_ref;
        struct{
            int    oldfac;
            int    newfac;
            vec2_t pos;
        }update_ref;
        struct{
            vec3_t proj_pos;
        }tryhit;
        struct{
            uint32_t target;
        }attack_unit;
        struct{
            enum combat_stance stance;
        }set_stance;
        struct{
            int hp;
        }current_hp;
        struct{
            int armour;
        }base_armour;
        struct{
            bool on;
        }invulnerable;
        struct{
            enum combat_mod_kind kind;
            float                amount;
            bool                 percent;
            uint32_t             secs;
            char                 tag[COMBAT_MOD_TAG_LEN];
        }add_mod;
        struct{
            char tag[COMBAT_MOD_TAG_LEN];
        }remove_mod;
        struct{
            struct group_bonus_desc desc;
        }group_bonus;
        struct{
            char tag[COMBAT_MOD_TAG_LEN];
        }clear_group_bonus;
        struct{
            int dmg;
        }base_damage;
        struct{
            int shots;
        }ammo;
        struct{
            int hp;
        }max_hp;
        struct{
            float range;
        }set_range;
        struct{
            struct proj_desc *pd;
        }proj_desc;
        struct{
            struct proj_fire_desc *fd;
        }proj_fire_desc;
        struct{
            char   dir[256];
            char   pfobj[256];
            vec3_t scale;
        }corpse_model;
        struct{
            struct proj_hit *hit;
        }proj_hit;
        struct{
            int type;
        }damage_type;
        struct{
            int type;
        }armour_type;
        struct{
            float mult[DAMAGE_TYPE_MAX * ARMOUR_TYPE_MAX];
        }damage_table;
    }u;
};

struct corpse{
    uint32_t    uid;
    uint32_t    secs_left;
    const char *dir;
    const char *pfobj;
    /* Once 'secs_left' runs out, the corpse sinks from 'sink_pos' into the
     * ground from the clock tick 'sink_start'
     */
    uint32_t    sink_start;
    vec3_t      sink_pos;
    float       sink_height;
};

/* One live stat modifier. 'secs_left' of 0 means it never expires on its own.
 * A percent modifier holds a fraction of the base stat, resolved on every resum.
 */
struct combat_mod{
    uint32_t             uid;
    uint32_t             secs_left;
    enum combat_mod_kind kind;
    float                amount;
    bool                 percent;
    char                 tag[COMBAT_MOD_TAG_LEN];
};

KHASH_MAP_INIT_UID(state, struct combatstate)
KHASH_SET_INIT_INT(animpend)

QUEUE_TYPE(cmd, struct combat_cmd)
QUEUE_IMPL(static, cmd, struct combat_cmd)

VEC_TYPE(corpse, struct corpse);
VEC_IMPL(static, corpse, struct corpse);

VEC_TYPE(mod, struct combat_mod);
VEC_IMPL(static, mod, struct combat_mod);

/* Indexed by entity: every add, removal and resum touches one entity's records,
 * so a flat list would make each of them cost the whole battle's worth.
 */
KHASH_MAP_INIT_INT(modlist, vec_mod_t)

struct hot_stat{
    int attackers;
    int hits;
    int nodmg_logged;
    int listed;
    int shots_logged;
};

KHASH_MAP_INIT_INT(hot, struct hot_stat)

/* Kept out of the combatstate, which is copied into the worker snapshot every
 * tick; only the resolved sums are read on the damage path.
 */
struct group_bonus_rec{
    uint32_t                uid;
    struct group_bonus_desc desc;
};

VEC_TYPE(gbonus, struct group_bonus_rec);
VEC_IMPL(static, gbonus, struct group_bonus_rec);

static void combat_push_cmd(struct combat_cmd cmd);
static void attack_anim_pending_remove(uint32_t uid);
static void on_death_anim_finish(void *user, void *event);
static void do_stop_attack(uint32_t uid);
static bool entity_dead(uint32_t uid);
static bool garrisoned(uint32_t uid);
static void log_hit(uint32_t target, float dmg, const char *nodmg_why);
static void combat_notify_attack_start(uint32_t uid, struct combatstate *cs);
static void combat_notify_attack_end(uint32_t uid, struct combatstate *cs);
static struct combat_cmd *snoop_most_recent_command(enum combat_cmd_type type, void *arg,
                                                    bool (*pred)(void*, struct combat_cmd*));
static bool uids_match(void *arg, struct combat_cmd *cmd);
static bool any_command(void *arg, struct combat_cmd *cmd);
static float combat_dmg_mult(int dmg_type, int armour_type);
static void combat_tick(void *user, void *event);
static void on_60hz_tick(void *user, void *event);
static void group_bonuses_remove_ent(uint32_t uid);
static float target_distance(uint32_t uid, uint32_t target);
static uint16_t retarget_hold_for_dist(float dist);
static uint32_t seek_pin_for(const struct combatstate *cs, uint32_t uid, uint32_t enemy);
static const struct view_ent *view_get(uint32_t uid);
static int compare_uids(const void *a, const void *b);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static const char *s_name_for_state[] = {
    [STATE_NOT_IN_COMBAT]           = "NOT_IN_COMBAT",
    [STATE_MOVING_TO_TARGET]        = "MOVING_TO_TARGET",
    [STATE_MOVING_TO_TARGET_LOCKED] = "MOVING_TO_TARGET_LOCKED",
    [STATE_CAN_ATTACK]              = "STATE_CAN_ATTACK",
    [STATE_ATTACK_ANIM_PLAYING]     = "ATTACK_ANIM_PLAYING",
    [STATE_DEATH_ANIM_PLAYING]      = "DEATH_ANIM_PLAYING",
    [STATE_ATTACKING]               = "ATTACKING",
    [STATE_TURNING_TO_TARGET]       = "TURNING_TO_TARGET",
    [STATE_STANDING_GROUND]         = "STANDING_GROUND",
    [STATE_NON_COMBATANT_FLEEING]   = "NON_COMBATANT_FLEEING",
};

static khash_t(state)    *s_entity_state_table;
/* The keys of the state table in the order of their UIDs, which is the order
 * the units are worked in; a load adds them out of order and leaves the sort
 * to the first tick.
 */
static vec_entity_t       s_combatants;
static bool               s_combatants_sorted;
/* Bumped when an entity's base damage or range is set, so that a copy knows to refresh */
static uint64_t           s_base_dmg_gen;
/* Units whose attack animation is playing, polled once per frame for the
 * frame at which the hit lands. Batched into a single global handler. 
 */
static khash_t(animpend) *s_attack_anim_pending;
/* For saving/restoring state */
static vec_entity_t       s_dying_ents;
static const struct map  *s_map;
/* How many units of a faction currently currently occupy that bin.
 * For quickly finding that there are no enemy units nearby 
 */
static uint16_t          *s_fac_refcnts[MAX_FACTIONS];

static struct combat_work s_combat_work;
static struct combat_view s_view;
/* Set while this thread computes a work item: the entity reads go to the view */
static PF_THREAD_LOCAL bool      t_view_reads;
/* The 1 Hz modifier ticks due, run once the work in flight is joined */
static int                s_mods_ticks_due;
static queue_cmd_t        s_combat_commands;
/* How many of each type are queued: a battle queues thousands a tick, and a look
 * for one of a type that is not among them need not go through them */
static size_t             s_npending_cmds[COMBAT_CMD_NTYPES];
static enum combat_hz     s_combat_hz = COMBAT_HZ_1;
static bool               s_combat_hz_dirty = false;

static khash_t(stridx)   *s_stridx;
static mp_strbuff_t       s_stringpool;
/* [damage_type][armour_type] multipliers, owned by the scripting layer. All
 * 1.0 until a table is uploaded, so the system is a no-op by default.
 */
static float              s_dmg_mult[DAMAGE_TYPE_MAX][ARMOUR_TYPE_MAX];
static vec_corpse_t       s_corpses;
static khash_t(modlist)  *s_mods;
static khash_t(hot)      *s_hot_targets;
static bool               s_log_combat_diag;
static uint32_t           s_combat_ticks;
static vec_gbonus_t       s_gbonuses;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

/* The returned pointer is guaranteed to be valid to write to for
 * so long as we don't add anything to the table. At that point, there
 * is a case that a 'realloc' might take place. */
static struct combatstate *combatstate_get(uint32_t uid)
{
    if(t_view_reads)
        return view_get(uid)->cs;

    khiter_t k = kh_get(state, s_entity_state_table, uid);
    if(k == kh_end(s_entity_state_table))
        return NULL;

    return &kh_value(s_entity_state_table, k);
}

static void combatstate_set(uint32_t uid, const struct combatstate *cs)
{
    int ret;
    khiter_t k = kh_put(state, s_entity_state_table, uid, &ret);
    assert(ret != -1 && ret != 0);
    kh_value(s_entity_state_table, k) = *cs;
    s_base_dmg_gen++;

    size_t n = vec_size(&s_combatants);
    if(n > 0 && vec_AT(&s_combatants, n - 1) > uid)
        s_combatants_sorted = false;
    vec_entity_push(&s_combatants, uid);
}

static void combatstate_remove(uint32_t uid)
{
    khiter_t k = kh_get(state, s_entity_state_table, uid);
    assert(k != kh_end(s_entity_state_table));
    kh_del(state, s_entity_state_table, k);

    uint32_t *found = NULL;
    size_t n = vec_size(&s_combatants);
    if(s_combatants_sorted) {
        found = bsearch(&uid, s_combatants.array, n, sizeof(uint32_t), compare_uids);
    }else{
        for(size_t i = 0; i < n && !found; i++) {
            if(vec_AT(&s_combatants, i) == uid)
                found = &vec_AT(&s_combatants, i);
        }
    }
    assert(found);
    if(!found)
        return;
    memmove(found, found + 1, (s_combatants.array + n - (found + 1)) * sizeof(uint32_t));
    s_combatants.size--;
}

static const vec_entity_t *combatants(void)
{
    if(!s_combatants_sorted) {
        qsort(s_combatants.array, vec_size(&s_combatants), sizeof(uint32_t), compare_uids);
        s_combatants_sorted = true;
    }
    return &s_combatants;
}

static float combat_dmg_mult(int dmg_type, int armour_type)
{
    if(dmg_type < 0 || dmg_type >= DAMAGE_TYPE_MAX)
        return 1.0f;
    if(armour_type < 0 || armour_type >= ARMOUR_TYPE_MAX)
        return 1.0f;
    return s_dmg_mult[dmg_type][armour_type];
}

/* The single point where armour turns into a damage scale. Every damage site
 * funnels its effective armour through here, so the formula and its clamp
 * exist in exactly one place.
 */
static float combat_armour_mult(int armour)
{
    armour = MIN(MAX(armour, ARMOUR_MIN_POINTS), ARMOUR_MAX_POINTS);
    return ((float)ARMOUR_K) / (ARMOUR_K + armour);
}

static int combat_effective_armour(const struct combatstate *cs)
{
    return cs->stats.base_armour + (int)roundf(cs->mods.bonus[COMBAT_MOD_ARMOUR]);
}

static int combat_effective_damage(const struct combatstate *cs)
{
    return MAX(0, cs->stats.base_dmg + (int)roundf(cs->mods.bonus[COMBAT_MOD_DAMAGE]));
}

/* A range of 0 is the melee sentinel that decides which attack path an entity
 * takes, so a bonus must never lift a melee unit off it.
 */
static float combat_effective_range(const struct combatstate *cs)
{
    if(cs->stats.attack_range == 0.0f)
        return 0.0f;
    return MAX(0.0f, cs->stats.attack_range + cs->mods.bonus[COMBAT_MOD_RANGE]);
}

static bool combat_effective_invulnerable(const struct combatstate *cs)
{
    return cs->invulnerable || (cs->mods.bonus[COMBAT_MOD_INVULNERABLE] > 0.0f);
}

static bool entities_equal(uint32_t *a, uint32_t *b)
{
    return ((*a) == (*b));
}

static void combat_dying_remove(uint32_t uid)
{
    int idx = vec_entity_indexof(&s_dying_ents, uid, entities_equal);
    if(idx == -1)
        return;
    vec_entity_del(&s_dying_ents, idx);
}

static float combat_base_stat(uint32_t uid, const struct combatstate *cs,
                              enum combat_mod_kind kind)
{
    switch(kind) {
    case COMBAT_MOD_ARMOUR:
        return cs->stats.base_armour;
    case COMBAT_MOD_DAMAGE:
        return cs->stats.base_dmg;
    case COMBAT_MOD_RANGE:
        return cs->stats.attack_range;
    case COMBAT_MOD_SPEED: {
        float speed = 0.0f;
        Move_GetMaxSpeed(uid, &speed);
        return speed;
    }
    default:
        return 0.0f;
    }
}

static vec_mod_t *combat_mods_for(uint32_t uid, bool create)
{
    khiter_t k = kh_get(modlist, s_mods, uid);
    if(k != kh_end(s_mods))
        return &kh_value(s_mods, k);
    if(!create)
        return NULL;

    int status;
    k = kh_put(modlist, s_mods, uid, &status);
    if(status == -1)
        return NULL;

    vec_mod_init(&kh_value(s_mods, k));
    return &kh_value(s_mods, k);
}

/* The bonus sums are derived state: they are always rebuilt from the surviving
 * records rather than patched, so a record that leaks can never leave a stat
 * permanently shifted. The group bonus folds in here too, so leaving a group
 * drops it with nothing to unwind.
 */
static void combat_mods_resum(uint32_t uid)
{
    struct combatstate *cs = combatstate_get(uid);
    if(!cs)
        return;

    struct combatmods mods = {0};
    vec_mod_t *list = combat_mods_for(uid, false);
    for(int i = 0; list && i < vec_size(list); i++) {
        const struct combat_mod *curr = &vec_AT(list, i);
        if(curr->kind < 0 || curr->kind >= COMBAT_MOD_MAX)
            continue;
        mods.bonus[curr->kind] += curr->percent
                                ? curr->amount * combat_base_stat(uid, cs, curr->kind)
                                : curr->amount;
    }

    int gid = G_Group_ForEnt(uid);
    if(gid) {
        for(int kind = 0; kind < COMBAT_MOD_MAX; kind++) {
            float flat = 0.0f, percent = 0.0f;
            G_Group_GetBonus(gid, kind, &flat, &percent);
            mods.bonus[kind] += flat + percent * combat_base_stat(uid, cs, kind);
        }
    }

    float old_speed = cs->mods.bonus[COMBAT_MOD_SPEED];
    cs->mods = mods;

    if(mods.bonus[COMBAT_MOD_SPEED] != old_speed) {
        Move_SetSpeedBonus(uid, mods.bonus[COMBAT_MOD_SPEED]);
    }
}

static void combat_mods_remove_ent(uint32_t uid)
{
    khiter_t k = kh_get(modlist, s_mods, uid);
    if(k == kh_end(s_mods))
        return;

    vec_mod_destroy(&kh_value(s_mods, k));
    kh_del(modlist, s_mods, k);
}

static void combat_mods_tick(void)
{
    uint32_t uid;
    vec_mod_t *list;

    kh_foreach_val_ptr(s_mods, uid, list, {

        bool expired = false;
        for(int i = 0; i < vec_size(list); i++) {

            struct combat_mod *curr = &vec_AT(list, i);
            if(curr->secs_left == 0)
                continue;

            if(--curr->secs_left == 0) {
                vec_mod_del(list, i);
                i--;
                expired = true;
            }
        }
        if(expired) {
            combat_mods_resum(uid);
        }
    });
}

/* The modifiers' 1 Hz ticks are kept from the work in flight, which reads them */
static void run_due_mods_ticks(void)
{
    for(; s_mods_ticks_due > 0; s_mods_ticks_due--) {
        combat_mods_tick();
    }
}

static struct proj_desc combat_default_proj(void)
{
    return (struct proj_desc){
        .basedir = pf_strdup("assets/models/bow_arrow"),
        .pfobj = pf_strdup("arrow.pfobj"),
        .scale = (vec3_t){12.0, 12.0, 12.0},
        .speed = PROJECTILE_DEFAULT_SPEED,
    };
}

static struct proj_fire_desc combat_default_fire(void)
{
    return (struct proj_fire_desc){
        .frame_offset = 0,
        .fire_mode = FIRE_MODE_LOW,
        .bone_name = {0},
        .offset = (vec3_t){0},
    };
}

static bool enemies(uint32_t a, uint32_t b)
{
    struct combat_gamestate *gs = &s_combat_work.gamestate;
    int faction_a = G_GetFactionIDFrom(gs->faction_ids, a);
    int faction_b = G_GetFactionIDFrom(gs->faction_ids, b);
    if(faction_a == faction_b)
        return false;

    enum diplomacy_state ds;
    bool result = G_GetDiplomacyStateFrom(gs->diptable, faction_a, faction_b, &ds);

    assert(result);
    return (ds == DIPLOMACY_STATE_WAR);
}

static bool enemies_in_bin(int faction_id, struct map_resolution binres, struct tile_desc td)
{
    struct combat_gamestate *gs = &s_combat_work.gamestate;
    uint16_t facs = gs->factions;

    size_t x = td.chunk_c * X_BINS_PER_CHUNK + td.tile_c;
    size_t z = td.chunk_r * Z_BINS_PER_CHUNK + td.tile_r;
    size_t idx = x * (binres.chunk_w * binres.tile_w) + z;

    for(int i = 0; facs; facs >>= 1, i++) {

        if(!(facs & 0x1))
            continue;
        if(i == faction_id)
            continue;

        enum diplomacy_state ds;
        G_GetDiplomacyStateFrom(gs->diptable, faction_id, i, &ds);
        if(ds != DIPLOMACY_STATE_WAR)
            continue;

        if(s_view.fac_refcnts[i][idx] > 0)
            return true;
    }
    return false;
}

static bool maybe_enemy_near(uint32_t uid)
{
    PERF_ENTER();
    const struct view_ent *ent = view_get(uid);
    const struct combatstate *cs = ent->cs;
    vec2_t pos = ent->xz;
    float range = MAX(TARGET_ACQUISITION_RANGE, combat_effective_range(cs));
    int binlen = MAX(
        (float)(X_COORDS_PER_TILE * TILES_PER_CHUNK_WIDTH)  / X_BINS_PER_CHUNK,
        (float)(Z_COORDS_PER_TILE * TILES_PER_CHUNK_HEIGHT) / Z_BINS_PER_CHUNK
    );
    int binrange = ceil(range / binlen);

    struct map_resolution mapres;
    M_GetResolution(s_map, &mapres);

    struct map_resolution binres = (struct map_resolution){
        mapres.chunk_w, mapres.chunk_h,
        X_BINS_PER_CHUNK, Z_BINS_PER_CHUNK,
		mapres.field_w, mapres.field_h
    };

    struct tile_desc td;
    bool found = M_Tile_DescForPoint2D(binres, M_GetPos(s_map), pos, &td);
    assert(found);

    size_t binx = td.chunk_c * X_COORDS_PER_TILE + td.tile_c;
    size_t binz = td.chunk_r * Z_COORDS_PER_TILE + td.tile_r;

    for(int dr = -binrange; dr <= binrange; dr++) {
    for(int dc = -binrange; dc <= binrange; dc++) {

        struct tile_desc bin = td;
        if(!M_Tile_RelativeDesc(binres, &bin, dc, dr))
            continue;
        if(enemies_in_bin(ent->faction_id, binres, bin))
            PERF_RETURN(true);
    }}
    PERF_RETURN(false);
}

static void entity_move_in_range(uint32_t uid, uint32_t target)
{
    ASSERT_IN_MAIN_THREAD();

    const struct combatstate *cs = combatstate_get(uid);
    assert(cs->stance != COMBAT_STANCE_HOLD_POSITION);

    if(cs->stats.attack_range == 0.0f) {
        Move_SetSurroundEntity(uid, target);
    }else{
        if(M_NavLocationsReachable(s_map, Entity_NavLayer(uid),
            G_Pos_GetXZ(uid), G_Pos_GetXZ(target))) {

            Move_SetSurroundEntity(uid, target);
        }else{
            Move_SetEnterRange(uid, target, combat_effective_range(cs));
        }
    }
}

static const struct view_ent *view_get(uint32_t uid)
{
    static const struct view_ent s_none = {0};
    if(uid >= s_view.uid_cap || !s_view.slot_by_uid[uid])
        return &s_none;
    return &s_view.ents[s_view.slot_by_uid[uid] - 1];
}

static bool view_grow(size_t nents, uint32_t max_uid)
{
    if(nents > s_view.cap) {
        size_t cap = MAX(nents, s_view.cap * 2);
        struct view_ent *ents = PF_REALLOC(s_view.ents, cap * sizeof(struct view_ent));
        if(!ents)
            return false;
        s_view.ents = ents;
        struct combatstate *states = PF_REALLOC(s_view.states, cap * sizeof(struct combatstate));
        if(!states)
            return false;
        s_view.states = states;
        s_view.cap = cap;
    }
    if(max_uid >= s_view.uid_cap) {
        size_t cap = MAX((size_t)max_uid + 1, s_view.uid_cap * 2);
        uint32_t *slots = PF_REALLOC(s_view.slot_by_uid, cap * sizeof(uint32_t));
        if(!slots)
            return false;
        memset(slots + s_view.uid_cap, 0, (cap - s_view.uid_cap) * sizeof(uint32_t));
        s_view.slot_by_uid = slots;
        s_view.uid_cap = cap;
    }
    return true;
}

/* Each entity's own, read while the main thread waits */
static void view_fill_range(int begin, int end, void *arg)
{
    for(int i = begin; i <= end; i++) {
        uint32_t uid = s_view.ents[i].uid;
        vec3_t pos = G_Pos_Get(uid);
        uint32_t flags = G_FlagsGet(uid);
        uint8_t bstate = 0;
        if(flags & ENTITY_FLAG_BUILDING) {
            bstate |= G_Building_IsFounded(uid) ? VIEW_FOUNDED : 0;
            bstate |= G_Building_IsCompleted(uid) ? VIEW_COMPLETED : 0;
        }
        s_view.states[i] = kh_value(s_entity_state_table, kh_get(state, s_entity_state_table, uid));
        s_view.ents[i] = (struct view_ent){
            .xz = (vec2_t){pos.x, pos.z},
            .flags = flags,
            .faction_id = G_GetFactionID(uid),
            .bstate = bstate,
            .y = pos.y,
            .sel_radius = G_GetSelectionRadius(uid),
            .rot = Entity_GetRot(uid),
            .scale = Entity_GetScale(uid),
            .aabb = AL_EntityGet(uid)->identity_aabb,
            .cs = &s_view.states[i],
            .uid = uid,
        };
    }
}

/* The view of the work about to be submitted, from the live state that the
 * snapshot was just published from
 */
static void view_build(void)
{
    PERF_ENTER();
    for(size_t i = 0; i < s_view.nents; i++) {
        s_view.slot_by_uid[s_view.ents[i].uid] = 0;
    }
    s_view.nents = 0;

    for(khiter_t k = kh_begin(s_entity_state_table); k != kh_end(s_entity_state_table); k++) {
        if(!kh_exist(s_entity_state_table, k))
            continue;
        uint32_t uid = kh_key(s_entity_state_table, k);
        if(!view_grow(s_view.nents + 1, uid))
            break;
        s_view.ents[s_view.nents++].uid = uid;
        s_view.slot_by_uid[uid] = s_view.nents;
    }
    Sched_ParallelFor(view_fill_range, NULL, s_view.nents, VIEW_FILL_CHUNK);

    uint16_t facs = s_combat_work.gamestate.factions;
    for(int i = 0; facs; facs >>= 1, i++) {
        if(facs & 0x1)
            memcpy(s_view.fac_refcnts[i], s_fac_refcnts[i], s_view.nbins * sizeof(uint16_t));
    }
    PERF_RETURN_VOID();
}

static void view_destroy(void)
{
    PF_FREE(s_view.ents);
    PF_FREE(s_view.states);
    PF_FREE(s_view.slot_by_uid);
    s_view.ents = NULL;
    s_view.states = NULL;
    s_view.slot_by_uid = NULL;
    s_view.nents = s_view.cap = s_view.uid_cap = 0;
}

static void entity_obb_from_view(uint32_t uid, struct obb *out)
{
    const struct view_ent *ent = view_get(uid);
    vec3_t pos = (vec3_t){ent->xz.x, ent->y, ent->xz.z};

    mat4x4_t model;
    Entity_ModelMatrixFrom(pos, ent->rot, ent->scale, &model);
    Entity_CurrentOBBFrom(&ent->aabb, model, ent->scale, out);
}

static vec2_t entity_xz(uint32_t uid)
{
    if(!t_view_reads)
        return G_Pos_GetXZ(uid);
    return view_get(uid)->xz;
}

static uint32_t entity_flags(uint32_t uid)
{
    if(!t_view_reads)
        return G_FlagsGet(uid);
    return view_get(uid)->flags;
}

static float entity_sel_radius(uint32_t uid)
{
    if(!t_view_reads)
        return G_GetSelectionRadius(uid);
    return view_get(uid)->sel_radius;
}

static quat_t entity_rot(uint32_t uid)
{
    if(!t_view_reads)
        return Entity_GetRot(uid);
    return view_get(uid)->rot;
}

static void entity_obb(uint32_t uid, struct obb *out)
{
    if(!t_view_reads) {
        Entity_CurrentOBB(uid, out, false);
        return;
    }
    entity_obb_from_view(uid, out);
}

static bool entities_adjacent(uint32_t ent, uint32_t target)
{
    uint32_t flags = entity_flags(target);

    if(flags & ENTITY_FLAG_MOVABLE) {

        vec2_t ent_pos = entity_xz(ent);
        vec2_t target_pos = entity_xz(target);

        float ent_radius = entity_sel_radius(ent);
        float target_radius = entity_sel_radius(target);

        return M_NavObjAdjacentToDynamicWith(s_map, ent_pos, ent_radius, 
            target_pos, target_radius);
    }else{

        struct obb obb;
        entity_obb(target, &obb);

        vec2_t ent_pos = entity_xz(ent);
        float ent_radius = entity_sel_radius(ent);

        return M_NavObjAdjacentToStaticWith(s_map, ent_pos, ent_radius, &obb);
    }
}

static bool entity_can_attack_melee(uint32_t uid, uint32_t target)
{
    return entities_adjacent(uid, target);
}

static bool harmless(const struct combatstate *cs)
{
    return cs->stats.base_dmg == 0 || cs->ammo == 0;
}

static bool entity_can_attack(uint32_t uid, uint32_t target)
{
    const struct combatstate *cs = combatstate_get(uid);
    if(cs->ammo == 0)
        return false;
    if(cs->stats.attack_range == 0.0f) {
        return entity_can_attack_melee(uid, target);
    }

    vec2_t xz_src = entity_xz(uid);
    vec2_t xz_dst = entity_xz(target);

    vec2_t delta;
    PFM_Vec2_Sub(&xz_src, &xz_dst, &delta);
    return (PFM_Vec2_Len(&delta) <= combat_effective_range(cs));
}

static bool view_enemies(const struct view_ent *a, const struct view_ent *b)
{
    struct combat_gamestate *gs = &s_combat_work.gamestate;
    if(a->faction_id == b->faction_id)
        return false;

    enum diplomacy_state ds;
    bool result = G_GetDiplomacyStateFrom(gs->diptable, a->faction_id, b->faction_id, &ds);

    assert(result);
    return (ds == DIPLOMACY_STATE_WAR);
}

/* A candidate's position, if it has a combat state and is not garrisoned */
static bool view_candidate_xz(uint32_t uid, void *arg, vec2_t *out)
{
    const struct view_ent *ent = view_get(uid);
    if(!ent->cs || (ent->flags & ENTITY_FLAG_GARRISONED))
        return false;
    *out = ent->xz;
    return true;
}

static bool valid_enemy(uint32_t curr, void *arg)
{
    struct combat_gamestate *gs = &s_combat_work.gamestate;
    uint32_t ent = (uintptr_t)arg;
    const struct view_ent *ent_view = view_get(ent);
    const struct view_ent *curr_view = view_get(curr);
    uint32_t ent_flags = ent_view->flags;
    uint32_t curr_flags = curr_view->flags;

    struct combatstate *ent_cs = ent_view->cs;
    assert(ent_cs);

    if(curr == ent)
        return false;
    if(!(curr_flags & ENTITY_FLAG_COMBATABLE))
        return false;
    if((curr_flags & ENTITY_FLAG_BUILDING) 
    && !(curr_view->bstate & VIEW_FOUNDED))
        return false;
    if(!view_enemies(ent_view, curr_view))
        return false;
    if(!(ent_flags & ENTITY_FLAG_AIR)
    && (curr_flags & ENTITY_FLAG_AIR)
    && (ent_cs->stats.attack_range == 0.0f))
        return false;

    struct combatstate *cs = curr_view->cs;
    if(!cs)
        return false;
    if(cs->state == STATE_DEATH_ANIM_PLAYING)
        return false;

    struct obb obb;
    entity_obb_from_view(curr, &obb);

    uint16_t pmask = gs->player_factions;
    if(!G_Fog_ObjVisibleFrom(gs->fog_state, gs->fog_enabled, pmask, &obb))
        return false;

    return true;
}

static quat_t quat_from_vec(vec2_t dir)
{
    assert(PFM_Vec2_Len(&dir) > EPSILON);

    float angle_rad = atan2(dir.z, dir.x) - M_PI/2.0f;
    return (quat_t) {
        0.0f, 
        1.0f * sin(angle_rad / 2.0f),
        0.0f,
        cos(angle_rad / 2.0f)
    };
}

static quat_t entity_turn_dir(uint32_t uid, uint32_t target)
{
    vec2_t ent_pos_xz = entity_xz(uid);
    vec2_t tar_pos_xz = entity_xz(target);

    vec2_t ent_to_target;
    PFM_Vec2_Sub(&tar_pos_xz, &ent_pos_xz, &ent_to_target);

    if(PFM_Vec2_Len(&ent_to_target) < EPSILON) {
        return entity_rot(uid);
    }

    PFM_Vec2_Normal(&ent_to_target, &ent_to_target);
    return quat_from_vec(ent_to_target);
}

static vec3_t entity_facing_dir(uint32_t uid)
{
    /* Recover the horizontal heading from the entity's Y-axis rotation - the inverse of
     * quat_from_vec, which is how units are turned to face their targets.
     */
    quat_t rot = Entity_GetRot(uid);
    float angle = 2.0f * atan2(rot.y, rot.w);
    return (vec3_t){ -sin(angle), 0.0f, cos(angle) };
}

static bool fires_from_formation(uint32_t uid)
{
    return (G_FlagsGet(uid) & ENTITY_FLAG_MOVABLE)
        && (Move_Formation_GetForEnt(uid) != NULL_FID);
}

static bool faces_target(uint32_t uid, uint32_t target)
{
    quat_t cur = Entity_GetRot(uid);
    quat_t want = entity_turn_dir(uid, target);
    return RAD_TO_DEG(fabs(PFM_Quat_PitchDiff(&cur, &want))) <= COMBAT_FIRE_FACING_TOLERANCE;
}

static void combat_notify_attack_start(uint32_t uid, struct combatstate *cs)
{
    assert(!cs->attack_notified);
    cs->attack_notified = true;
    E_Entity_Notify(EVENT_ATTACK_START, uid, NULL, ES_ENGINE);
}

static void combat_notify_attack_end(uint32_t uid, struct combatstate *cs)
{
    assert(cs->attack_notified);
    cs->attack_notified = false;
    E_Entity_Notify(EVENT_ATTACK_END, uid, NULL, ES_ENGINE);
}

static void entity_turn_to_target(uint32_t uid, uint32_t target)
{
    struct combat_gamestate *gs = &s_combat_work.gamestate;
    struct combatstate *cs = combatstate_get(uid);
    assert(cs);

    uint32_t flags = G_FlagsGet(uid);

    /* Formation members hold their ground and fire without leaving the formation. */
    if(fires_from_formation(uid)) {
        Move_SetCombatFacing(uid, entity_turn_dir(uid, target));
        cs->state = STATE_TURNING_TO_TARGET;
        return;
    }

    if(!cs->move_cmd_interrupted
    && Move_GetDest(uid, &cs->move_cmd_xz, &cs->move_cmd_attacking)) {
        cs->move_cmd_interrupted = true;
    }
    Move_StopForCombat(uid);

    if(!(flags & ENTITY_FLAG_MOVABLE)) {
        cs->state = STATE_CAN_ATTACK;
        combat_notify_attack_start(uid, cs);
    }else{
        quat_t rot = entity_turn_dir(uid, target);
        Move_SetChangeDirection(uid, rot);
        cs->state = STATE_TURNING_TO_TARGET;
    }
}

static void on_disappear_finish(void *arg)
{
    uint32_t self = (uintptr_t)arg;
    uint32_t flags = G_FlagsGet(self);
    flags |= ENTITY_FLAG_INVISIBLE;
    G_FlagsSet(self, flags);
    E_Entity_Notify(EVENT_ENTITY_DISAPPEARED, self, NULL, ES_ENGINE);
}

static void entity_die(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    if(s_log_combat_diag) {
        fprintf(stdout, "[cb-die] %lu,%u,%x,%d\n", g_frame_idx, uid, G_FlagsGet(uid),
            cs ? cs->stats.max_hp : -1);
    }
    if(cs) {
        cs->attack_notified = false;
        cs->state = STATE_NOT_IN_COMBAT;
    }

    Move_Stop(uid);

    uint32_t flags = G_FlagsGet(uid);
    if(flags & ENTITY_FLAG_SELECTABLE) {
        G_Sel_Remove(uid);
        flags &= ~ENTITY_FLAG_SELECTABLE;
        G_FlagsSet(uid, flags);
    }

    attack_anim_pending_remove(uid);
    E_Global_Notify(EVENT_ENTITY_DIED, (void*)((uintptr_t)uid), ES_ENGINE);
    E_Entity_Notify(EVENT_ENTITY_DEATH, uid, NULL, ES_ENGINE);
    vec_entity_push(&s_dying_ents, uid);

    /* What a falling storage site holds is spilled on the ground */
    G_Cluster_OnDeath(uid);
    if(flags & ENTITY_FLAG_STORAGE_SITE) {
        G_StorageSite_OnDeath(uid);
    }

    /* The units defending a fallen building come out about it while there is
     * room, and those it held as ingredients walk out of it; the ones aboard a
     * transport go down with it.
     */
    if(flags & ENTITY_FLAG_GARRISONABLE) {
        G_Garrison_EjectIngredients(uid);
        vec_entity_t garrisoned;
        vec_entity_init(&garrisoned);
        if(flags & ENTITY_FLAG_MOVABLE) {
            G_Garrison_GetDefenders(uid, &garrisoned);
        }else{
            G_Garrison_SpillDefenders(uid, &garrisoned);
        }
        for(int i = 0; i < vec_size(&garrisoned); i++) {
            uint32_t unit = vec_AT(&garrisoned, i);
            E_Global_Notify(EVENT_ENTITY_DIED, (void*)((uintptr_t)unit), ES_ENGINE);
            E_Entity_Notify(EVENT_ENTITY_DEATH_IMMEDIATE, unit, NULL, ES_ENGINE);
        }
        vec_entity_destroy(&garrisoned);
        G_Garrison_ClearGarrison(uid);
    }

    if(flags & ENTITY_FLAG_ANIMATED 
    && !(flags & ENTITY_FLAG_BUILDING)
    && !(flags & ENTITY_FLAG_WATER)
    && !(flags & ENTITY_FLAG_AIR)) {

        cs->state = STATE_DEATH_ANIM_PLAYING;
        E_Entity_Register(EVENT_ANIM_CYCLE_FINISHED, uid, on_death_anim_finish, 
            (void*)((uintptr_t)uid), G_RUNNING);

    }else{

        G_Zombiefy(uid, false);
        Entity_DisappearAnimated(uid, s_map, on_disappear_finish, (void*)((uintptr_t)uid));
    }
}

static void entity_melee_attack(uint32_t uid, uint32_t target)
{
    ASSERT_IN_MAIN_THREAD();

    if(entity_dead(target) || garrisoned(target)) {
        log_hit(target, 0.0f, entity_dead(target) ? "dead" : "garrisoned");
        return;
    }

    struct combatstate *cs = combatstate_get(uid);
    struct combatstate *target_cs = combatstate_get(cs->target_uid);
    if(!target_cs)
        return;

    if(combat_effective_invulnerable(target_cs)) {
        log_hit(target, 0.0f, "invulnerable");
        return;
    }

    /* The float damage is truncated by the assignment back into the integer HP,
     * which makes any nonzero damage take at least a whole point.
     */
    float dmg = combat_effective_damage(cs)
              * combat_dmg_mult(cs->stats.dmg_type, target_cs->stats.armour_type)
              * combat_armour_mult(combat_effective_armour(target_cs));
    int hp_before = target_cs->current_hp;
    target_cs->current_hp = MAX(0, target_cs->current_hp - dmg);
    log_hit(target, dmg, (target_cs->current_hp == hp_before) ? "unchanged" : NULL);

    if(target_cs->current_hp == 0 && target_cs->stats.max_hp > 0) {
        entity_die(target);
    }
}

static void entity_ranged_attack(uint32_t uid, uint32_t target, vec3_t proj_pos)
{
    ASSERT_IN_MAIN_THREAD();

    struct combat_gamestate *gs = &s_combat_work.gamestate;
    struct combatstate *cs = combatstate_get(uid);
    assert(cs);

    /* Once the fire frame plays we always loose a projectile. Aim at the target while it
     * still exists (even while it is dying); if it is already gone, lob a shot in the
     * direction we are facing - which is where the target was.
     */
    vec3_t target_pos;
    if(G_EntityExists(target)) {
        target_pos = Entity_CenterPos(target);
    }else{
        vec3_t fwd = entity_facing_dir(uid);
        PFM_Vec3_Scale(&fwd, combat_effective_range(cs), &fwd);
        PFM_Vec3_Add(&proj_pos, &fwd, &target_pos);
    }

    float ent_dmg = combat_effective_damage(cs);
    vec3_t vel = (vec3_t){0};
    bool ok = P_Projectile_VelocityForTarget(proj_pos, target_pos, cs->pd.speed,
        cs->fd.fire_mode, &vel);

    int flags = PROJ_ONLY_HIT_COMBATABLE | PROJ_ONLY_HIT_ENEMIES;
    khiter_t h = s_log_combat_diag ? kh_get(hot, s_hot_targets, target) : kh_end(s_hot_targets);
    if(h != kh_end(s_hot_targets)
    && kh_value(s_hot_targets, h).shots_logged < HOT_TARGET_SHOTS_LOGGED) {
        kh_value(s_hot_targets, h).shots_logged++;
        flags |= PROJ_TRACE;
        fprintf(stdout, "[cb-shot] %lu,%u,%u,%d,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%d,%.3f,%.3f,%.3f,%.1f,%d\n",
            g_frame_idx, uid, target, (int)G_EntityExists(target), proj_pos.x, proj_pos.y,
            proj_pos.z, target_pos.x, target_pos.y, target_pos.z, (int)ok, vel.x, vel.y, vel.z,
            cs->pd.speed, (int)cs->fd.fire_mode);
    }
    if(!ok)
        return; /* Degenerate: the target is right on top of the muzzle. */
    if(cs->ammo == 0)
        return;

    P_Projectile_Add(proj_pos, vel, uid, G_GetFactionID(uid),
        ent_dmg, cs->stats.dmg_type, flags, cs->pd);
    if(cs->ammo > 0) {
        cs->ammo--;
    }
}

static bool garrisoned(uint32_t uid)
{
    return (entity_flags(uid) & ENTITY_FLAG_GARRISONED);
}

/* Time the corpse takes to sink out of sight, in milliseconds */
#define CORPSE_SINK_MS (1000.0f)

static void corpse_sink_start(struct corpse *corpse)
{
    uint32_t uid = corpse->uid;
    struct obb obb;
    Entity_CurrentOBB(uid, &obb, true);

    corpse->sink_start = G_ClockTicks();
    corpse->sink_pos = G_Pos_Get(uid);
    corpse->sink_height = (int)(obb.half_lengths[1] * 2.0f);
    G_FlagsSet(uid, G_FlagsGet(uid) | ENTITY_FLAG_TRANSLUCENT);
}

/* Lowers the corpse for the tick: false once it is gone */
static bool corpse_sink(const struct corpse *corpse)
{
    /* The entity can be removed by force while it sinks */
    if(!G_EntityExists(corpse->uid))
        return false;

    uint32_t elapsed = G_ClockTicks() - corpse->sink_start;
    if(elapsed >= CORPSE_SINK_MS) {
        G_DeferredRemove(corpse->uid);
        return false;
    }
    vec3_t curr_pos = (vec3_t){
        corpse->sink_pos.x,
        corpse->sink_pos.y - (elapsed / CORPSE_SINK_MS) * corpse->sink_height,
        corpse->sink_pos.z,
    };
    G_Pos_Set(corpse->uid, curr_pos);
    return true;
}

static void add_corpse(uint32_t uid, const char *dir, const char *pfobj, uint32_t duration,
                       vec3_t pos, vec3_t scale, quat_t rot)
{
    uint32_t flags;
    bool loaded = AL_EntityFromPFObj(dir, pfobj, "__corpse__", uid, &flags);
    if(!loaded)
        return;

    G_AddEntity(uid, flags, pos);
    Entity_SetRot(uid, rot);
    Entity_SetScale(uid, scale);
    G_Pos_Set(uid, pos);

    vec_corpse_push(&s_corpses, (struct corpse){uid, duration, dir, pfobj});
}

static void on_death_anim_finish(void *user, void *event)
{
    uint32_t self = (uintptr_t)user;
    struct combatstate *cs = combatstate_get(self);
    assert(cs);

    E_Entity_Unregister(EVENT_ANIM_CYCLE_FINISHED, self, on_death_anim_finish);
    G_Zombiefy(self, true);
    if(s_log_combat_diag) {
        fprintf(stdout, "[cb-zombie] %lu,%u\n", g_frame_idx, self);
    }

    struct combat_gamestate *gs = &s_combat_work.gamestate;
    vec3_t pos = G_Pos_GetFrom(gs->positions, self);
    quat_t rot = Entity_GetRotFrom(gs->transforms, self);

    if(cs->corpse_dir && cs->corpse_pfobj) {
        add_corpse(Entity_NewUID(), cs->corpse_dir, cs->corpse_pfobj,
            DEFAULT_CORPSE_DURATION_SECS, pos, cs->corpse_scale, rot);
    }
}

static void do_add_entity(uint32_t uid, enum combat_stance initial)
{
    ASSERT_IN_MAIN_THREAD();

    assert(combatstate_get(uid) == NULL);
    struct combatstate new_cs = (struct combatstate) {
        /* Both type IDs default to 0, the type an entity gets when it declares none. */
        .stats = {0},
        .current_hp = 0,
        .stance = initial,
        .state = STATE_NOT_IN_COMBAT,
        .sticky = false,
        .seek_pin_uid = NULL_UID,
        .move_cmd_interrupted = false,
        .pd = combat_default_proj(),
        .fd = combat_default_fire(),
        .corpse_dir = NULL,
        .corpse_pfobj = NULL,
        .ammo = AMMO_UNLIMITED,
    };
    combatstate_set(uid, &new_cs);
}

static void do_remove_entity(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    if(!cs)
        return;

    attack_anim_pending_remove(uid);
    E_Entity_Unregister(EVENT_ANIM_CYCLE_FINISHED, uid, on_death_anim_finish);

    if(cs->state == STATE_ATTACK_ANIM_PLAYING
    || cs->state == STATE_CAN_ATTACK) {
        combat_notify_attack_end(uid, cs);
    }

    PF_FREE(cs->pd.basedir);
    PF_FREE(cs->pd.pfobj);
    if(cs->pd.flags & PROJ_HAS_IMPACT_SPRITE) {
        PF_FREE(cs->pd.impact_sprite.filename);
    }
    if(cs->pd.flags & PROJ_HAS_TRAIL_SPRITE) {
        PF_FREE(cs->pd.trail_sprite.filename);
    }

    combat_dying_remove(uid);
    combat_mods_remove_ent(uid);
    group_bonuses_remove_ent(uid);
    combatstate_remove(uid);
}

static void log_hit(uint32_t target, float dmg, const char *nodmg_why)
{
    if(!s_log_combat_diag)
        return;
    khiter_t k = kh_get(hot, s_hot_targets, target);
    if(k == kh_end(s_hot_targets))
        return;
    struct hot_stat *stat = &kh_value(s_hot_targets, k);
    stat->hits++;
    if(!nodmg_why || stat->nodmg_logged >= HOT_TARGET_NODMG_LOG_MAX)
        return;
    stat->nodmg_logged++;

    struct combatstate *cs = combatstate_get(target);
    uint32_t flags = G_EntityExists(target) ? G_FlagsGet(target) : 0;
    fprintf(stdout, "[cb-nodmg] %lu,%u,%s,%.2f,%d,%d,%x,%d\n", g_frame_idx, target,
        nodmg_why, dmg, cs ? cs->current_hp : -1, cs ? cs->stats.max_hp : -1, flags,
        cs ? (int)cs->state : -1);
}

static void do_tryhit(uint32_t uid, vec3_t proj_pos)
{
    ASSERT_IN_MAIN_THREAD();

    if(entity_dead(uid))
        return; /* Our unit already got 'killed' */

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    if(cs->state == STATE_DEATH_ANIM_PLAYING
    || cs->state == STATE_NOT_IN_COMBAT)
        return;

    /* A stale hit can arrive after the unit left its attack (re-targeted, moved off
     * to garrison, etc.); don't resurrect the attack state without a paired start.
     */
    if(!cs->attack_notified)
        return;

    cs->state = STATE_CAN_ATTACK;

    /* Ranged units always loose their projectile once the fire frame is reached - even if
     * the target has since died or slipped out of range; entity_ranged_attack lobs a
     * best-effort shot in those cases.
     */
    if(cs->stats.attack_range > 0.0f) {
        entity_ranged_attack(uid, cs->target_uid, proj_pos);
        return;
    }

    if(entity_dead(cs->target_uid) || garrisoned(cs->target_uid)) {
        return; /* Our (melee) target already got 'killed' */
    }

    quat_t target_dir = entity_turn_dir(uid, cs->target_uid);
    quat_t ent_rot = Entity_GetRot(uid);
    float angle_diff = PFM_Quat_PitchDiff(&ent_rot, &target_dir);

    if(RAD_TO_DEG(fabs(angle_diff)) > 5.0f) {

        combat_notify_attack_end(uid, cs);
        entity_turn_to_target(uid, cs->target_uid);
        return;
    }

    if(!entity_can_attack(uid, cs->target_uid)) {
        return; /* Target slipped out of range */
    }

    entity_melee_attack(uid, cs->target_uid);
}

static void do_proj_tryhit(struct proj_hit *hit)
{
    if(entity_dead(hit->ent_uid) || garrisoned(hit->ent_uid)) {
        log_hit(hit->ent_uid, 0.0f, entity_dead(hit->ent_uid) ? "dead" : "garrisoned");
        return;
    }

    struct combatstate *cs = combatstate_get(hit->ent_uid);
    if(combat_effective_invulnerable(cs)) {
        log_hit(hit->ent_uid, 0.0f, "invulnerable");
        return;
    }

    /* Truncated into the integer HP, as in the melee path. */
    float dmg = hit->cookie
              * combat_dmg_mult(hit->dmg_type, cs->stats.armour_type)
              * combat_armour_mult(combat_effective_armour(cs));
    int hp_before = cs->current_hp;
    cs->current_hp = MAX(0, cs->current_hp - dmg);
    log_hit(hit->ent_uid, dmg, (cs->current_hp == hp_before) ? "unchanged" : NULL);

    if(cs->current_hp == 0 && cs->stats.max_hp > 0) {
        entity_die(hit->ent_uid);
    }
}

static void do_set_stance(uint32_t uid, enum combat_stance stance)
{
    ASSERT_IN_MAIN_THREAD();

    /* The stance command is deferred, so the entity may have been removed
     * (e.g. despawned by a script) or have died before this is processed.
     * In the latter case, resetting its state would resurrect it.
     */
    struct combatstate *cs = combatstate_get(uid);
    if(!cs || cs->state == STATE_DEATH_ANIM_PLAYING)
        return;

    if(stance == cs->stance)
        return;

    if(stance == COMBAT_STANCE_NO_ENGAGEMENT) {
        do_stop_attack(uid);
    }

    if(stance == COMBAT_STANCE_HOLD_POSITION 
    && (cs->state == STATE_MOVING_TO_TARGET || cs->state == STATE_MOVING_TO_TARGET_LOCKED)) {

        Move_Stop(uid);
        cs->state = STATE_NOT_IN_COMBAT;
        cs->move_cmd_interrupted = false;
    }

    cs->stance = stance;
}

static void do_clear_saved_move_cmd(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    if(cs) {
        cs->move_cmd_interrupted = false;
    }
}

static void do_attack_unit(uint32_t uid, uint32_t target)
{
    ASSERT_IN_MAIN_THREAD();

    struct combat_gamestate *gs = &s_combat_work.gamestate;
    struct combatstate *cs = combatstate_get(uid);
    assert(cs);

    /* This deferred command may be processed after the entity died (and is now
     * playing its death animation); acting on it would reset the combat state and
     * resurrect the entity, leading to a second death.
     */
    if(cs->state == STATE_DEATH_ANIM_PLAYING)
        return;

    /* A grounded melee unit has no way to strike a flyer; automatic acquisition
     * already skips them, and an explicit order would lock the unit into a chase
     * it can never resolve.
     */
    if(!(G_FlagsGet(uid) & ENTITY_FLAG_AIR)
    && (G_FlagsGet(target) & ENTITY_FLAG_AIR)
    && (cs->stats.attack_range == 0.0f))
        return;

    do_stop_attack(uid);
    cs->stance = COMBAT_STANCE_AGGRESSIVE;

    uint32_t flags = G_FlagsGet(uid);
    if(flags & ENTITY_FLAG_MOVABLE) {
    
        cs->sticky = true;
        cs->target_uid = target;
        cs->state = STATE_MOVING_TO_TARGET_LOCKED;
        cs->move_cmd_interrupted = false;

        entity_move_in_range(uid, target);

    }else if(entity_can_attack(uid, target)) {
    
        cs->sticky = true;
        cs->target_uid = target;
        cs->state = STATE_CAN_ATTACK;
        combat_notify_attack_start(uid, cs);
    }
}

static void do_stop_attack(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    if(!cs || cs->state == STATE_DEATH_ANIM_PLAYING)
        return;

    attack_anim_pending_remove(uid);

    if(cs->state == STATE_ATTACK_ANIM_PLAYING
    || cs->state == STATE_CAN_ATTACK) {
        combat_notify_attack_end(uid, cs);
    }

    cs->state = STATE_NOT_IN_COMBAT;

    struct combat_cmd *cmd = snoop_most_recent_command(COMBAT_CMD_CLEAR_SAVED_MOVE_CMD,
        (void*)(uintptr_t)uid, uids_match);

    if(!cmd && cs->move_cmd_interrupted) {
        assert(cs->stance != COMBAT_STANCE_HOLD_POSITION);
        if(!Move_ResumeOrder(uid))
            Move_SetDest(uid, cs->move_cmd_xz, cs->move_cmd_attacking);
        cs->move_cmd_interrupted = false;
    }
}

static void do_add_ref(int faction_id, vec2_t pos)
{
    ASSERT_IN_MAIN_THREAD();

    struct map_resolution mapres;
    M_GetResolution(s_map, &mapres);

    struct map_resolution binres = (struct map_resolution){
        mapres.chunk_w, mapres.chunk_h,
        X_BINS_PER_CHUNK, Z_BINS_PER_CHUNK,
		mapres.field_w, mapres.field_h
    };

    struct tile_desc td;
    if(!M_Tile_DescForPoint2D(binres, M_GetPos(s_map), pos, &td))
        return;

    size_t x = td.chunk_c * X_BINS_PER_CHUNK + td.tile_c;
    size_t z = td.chunk_r * Z_BINS_PER_CHUNK + td.tile_r;
    size_t idx = x * (binres.chunk_w * binres.tile_w) + z;

    assert(s_fac_refcnts[faction_id][idx] < UINT16_MAX);
    s_fac_refcnts[faction_id][idx]++;
}

static void do_remove_ref(int faction_id, vec2_t pos)
{
    ASSERT_IN_MAIN_THREAD();

    struct map_resolution mapres;
    M_GetResolution(s_map, &mapres);

    struct map_resolution binres = (struct map_resolution){
        mapres.chunk_w, mapres.chunk_h,
        X_BINS_PER_CHUNK, Z_BINS_PER_CHUNK,
		mapres.field_w, mapres.field_h
    };

    struct tile_desc td;
    if(!M_Tile_DescForPoint2D(binres, M_GetPos(s_map), pos, &td))
        return;

    size_t x = td.chunk_c * X_BINS_PER_CHUNK + td.tile_c;
    size_t z = td.chunk_r * Z_BINS_PER_CHUNK + td.tile_r;
    size_t idx = x * (binres.chunk_w * binres.tile_w) + z;

    assert(s_fac_refcnts[faction_id][idx] > 0);
    s_fac_refcnts[faction_id][idx]--;
}

static void do_update_ref(int oldfac, int newfac, vec2_t pos)
{
    ASSERT_IN_MAIN_THREAD();

    do_remove_ref(oldfac, pos);
    do_add_ref(newfac, pos);
}

static void do_set_base_armour(uint32_t uid, int armour)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->stats.base_armour = armour;
}

static void do_set_invulnerable(uint32_t uid, bool on)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->invulnerable = on;
}

static void do_add_modifier(uint32_t uid, enum combat_mod_kind kind, float amount,
                            bool percent, uint32_t secs, const char *tag)
{
    ASSERT_IN_MAIN_THREAD();

    if(!combatstate_get(uid))
        return;

    /* A tagged modifier is a slot, not an accumulator: re-applying an aura
     * refreshes it instead of stacking it up.
     */
    vec_mod_t *list = combat_mods_for(uid, true);
    if(!list)
        return;

    if(tag[0] != '\0') {
        for(int i = 0; i < vec_size(list); i++) {
            if(strcmp(vec_AT(list, i).tag, tag))
                continue;
            vec_mod_del(list, i);
            break;
        }
    }

    struct combat_mod mod = (struct combat_mod){
        .uid = uid,
        .secs_left = secs,
        .kind = kind,
        .amount = amount,
        .percent = percent
    };
    pf_strlcpy(mod.tag, tag, sizeof(mod.tag));
    vec_mod_push(list, mod);

    combat_mods_resum(uid);
}

static void do_remove_modifier(uint32_t uid, const char *tag)
{
    ASSERT_IN_MAIN_THREAD();

    vec_mod_t *list = combat_mods_for(uid, false);
    for(int i = 0; list && i < vec_size(list); i++) {
        if(strcmp(vec_AT(list, i).tag, tag))
            continue;
        vec_mod_del(list, i);
        i--;
    }
    combat_mods_resum(uid);
}

static void do_clear_modifiers(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    combat_mods_remove_ent(uid);
    combat_mods_resum(uid);
}

static void do_set_group_bonus(uint32_t uid, const struct group_bonus_desc *desc)
{
    ASSERT_IN_MAIN_THREAD();

    if(!combatstate_get(uid))
        return;

    for(int i = 0; i < vec_size(&s_gbonuses); i++) {
        const struct group_bonus_rec *curr = &vec_AT(&s_gbonuses, i);
        if(curr->uid != uid || strcmp(curr->desc.tag, desc->tag))
            continue;
        vec_gbonus_del(&s_gbonuses, i);
        break;
    }

    vec_gbonus_push(&s_gbonuses, (struct group_bonus_rec){
        .uid = uid,
        .desc = *desc
    });
    G_Group_RefreshBonus(G_Group_ForEnt(uid));
}

static void do_clear_group_bonus(uint32_t uid, const char *tag)
{
    ASSERT_IN_MAIN_THREAD();

    for(int i = 0; i < vec_size(&s_gbonuses); i++) {
        const struct group_bonus_rec *curr = &vec_AT(&s_gbonuses, i);
        if(curr->uid != uid || strcmp(curr->desc.tag, tag))
            continue;
        vec_gbonus_del(&s_gbonuses, i);
        i--;
    }
    G_Group_RefreshBonus(G_Group_ForEnt(uid));
}

static void group_bonuses_remove_ent(uint32_t uid)
{
    for(int i = 0; i < vec_size(&s_gbonuses); i++) {
        if(vec_AT(&s_gbonuses, i).uid != uid)
            continue;
        vec_gbonus_del(&s_gbonuses, i);
        i--;
    }
}

static void do_refresh_bonuses(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    combat_mods_resum(uid);
}

static void do_set_damage_type(uint32_t uid, int type)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->stats.dmg_type = type;
}

static void do_set_armour_type(uint32_t uid, int type)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->stats.armour_type = type;
}

static void do_set_damage_table(const float *mult)
{
    ASSERT_IN_MAIN_THREAD();

    memcpy(s_dmg_mult, mult, sizeof(s_dmg_mult));
}

static void do_set_base_damage(uint32_t uid, int dmg)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->stats.base_dmg = dmg;
    s_base_dmg_gen++;
}

static void do_set_current_hp(uint32_t uid, int hp)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->current_hp = MIN(hp, cs->stats.max_hp);
}

static void do_kill(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    if(!cs || cs->current_hp == 0)
        return;
    if(G_FlagsGet(uid) & ENTITY_FLAG_ZOMBIE)
        return;
    cs->current_hp = 0;
    entity_die(uid);
}

static void do_set_max_hp(uint32_t uid, int hp)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->stats.max_hp = hp;
}

static void do_set_range(uint32_t uid, float range)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->stats.attack_range = range;
    s_base_dmg_gen++;
}

static void do_set_proj_desc(uint32_t uid, const struct proj_desc *pd)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);

    PF_FREE(cs->pd.basedir);
    PF_FREE(cs->pd.pfobj);
    if(cs->pd.flags & PROJ_HAS_IMPACT_SPRITE) {
        PF_FREE(cs->pd.impact_sprite.filename);
    }
    if(cs->pd.flags & PROJ_HAS_TRAIL_SPRITE) {
        PF_FREE(cs->pd.trail_sprite.filename);
    }
    cs->pd = *pd;
}

static void do_set_proj_fire_desc(uint32_t uid, const struct proj_fire_desc *fd)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->fd = *fd;
}

static void do_set_corpse_model(uint32_t uid, const char *dir, const char *pfobj, vec3_t scale)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->corpse_dir = dir;
    cs->corpse_pfobj = pfobj;
    cs->corpse_scale = scale;
}

static vec3_t projectile_spawn_pos(uint32_t uid)
{
    struct combatstate *cs = combatstate_get(uid);
    assert(cs);

    vec4_t proj_pos = (vec4_t){0};
    if(cs->stats.attack_range > 0.0) {

        mat4x4_t pose_mat;
        mat4x4_t model;
        Entity_ModelMatrix(uid, &model);
        struct proj_fire_desc *fd = &cs->fd;

        if(strlen(cs->fd.bone_name) > 0 
        && A_GetBoneCurrPoseMat(uid, cs->fd.bone_name, &pose_mat)) {

            vec4_t bone_pos_homo;
            vec4_t offset_homo = (vec4_t){fd->offset.x, fd->offset.y, fd->offset.z, 1.0};

            PFM_Mat4x4_Mult4x1(&pose_mat, &offset_homo, &bone_pos_homo);
            PFM_Mat4x4_Mult4x1(&model, &bone_pos_homo, &proj_pos);
        }else{
            /* Entity_CenterPos is already in world space, so the offset is
             * applied directly without re-transforming by the model matrix. */
            vec3_t center = Entity_CenterPos(uid);
            PFM_Vec3_Add(&center, &fd->offset, &center);
            proj_pos = (vec4_t){center.x, center.y, center.z, 1.0f};
        }
    }
    return (vec3_t){proj_pos.x, proj_pos.y, proj_pos.z};
}

static void attack_anim_pending_add(uint32_t uid)
{
    int status;
    kh_put(animpend, s_attack_anim_pending, uid, &status);
    assert(status != -1);
}

static void attack_anim_pending_remove(uint32_t uid)
{
    khiter_t k = kh_get(animpend, s_attack_anim_pending, uid);
    if(k != kh_end(s_attack_anim_pending)) {
        kh_del(animpend, s_attack_anim_pending, k);
    }
}

static void attack_anim_tick(uint32_t self)
{
    struct combatstate *cs = combatstate_get(self);
    /* The attacker can have left since: its animation goes at once, and its 
     * combat state with the commands */
    if(!cs || !G_EntityExists(self)) {
        attack_anim_pending_remove(self);
        return;
    }
    int curr_frame = A_GetCurrFrameIndex(self);

    if(curr_frame != cs->fd.frame_offset && !A_FramePassed(self, cs->fd.frame_offset))
        return;

    attack_anim_pending_remove(self);
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_TRYHIT,
        .uid = self,
        .u.tryhit = {
            .proj_pos = projectile_spawn_pos(self)
        }
    });
}

static int compare_uids(const void *a, const void *b)
{
    uint32_t ua = *(const uint32_t*)a, ub = *(const uint32_t*)b;
    return (ua > ub) - (ua < ub);
}

static bool entity_dead(uint32_t uid)
{
    struct combatstate *cs = combatstate_get(uid);
    if(!cs || (cs->state == STATE_DEATH_ANIM_PLAYING)
    || (entity_flags(uid) & ENTITY_FLAG_ZOMBIE))
        return true;

    return false;
}

static void entity_target_enemy(uint32_t uid, uint32_t enemy)
{
    struct combat_gamestate *gs = &s_combat_work.gamestate;
    struct combatstate *cs = combatstate_get(uid);
    assert(cs);

    /* Either party may have been removed since the work snapshot chose this
     * pairing, and the positions read below are live.
     */
    if(!G_EntityExists(uid) || !G_EntityExists(enemy))
        return;

    if(entity_can_attack(uid, enemy)) {

        assert(cs->stance == COMBAT_STANCE_AGGRESSIVE 
            || cs->stance == COMBAT_STANCE_HOLD_POSITION);

        cs->target_uid = enemy;
        cs->retarget_hold = retarget_hold_for_dist(target_distance(uid, enemy));
        entity_turn_to_target(uid, enemy);
        return;
    }

    /* A ranged unit acquires only what it can already shoot; one whose target
     * slipped out of range between the snapshot and now waits for the next
     * acquisition rather than leaving its order and formation to chase.
     */
    uint32_t flags = G_FlagsGet(uid);
    if(cs->stance == COMBAT_STANCE_AGGRESSIVE && (flags & ENTITY_FLAG_MOVABLE)
    && cs->stats.attack_range == 0.0f) {

        cs->target_uid = enemy;
        cs->retarget_hold = retarget_hold_for_dist(target_distance(uid, enemy));
        cs->seek_pin_uid = seek_pin_for(cs, uid, enemy);
        cs->state = STATE_MOVING_TO_TARGET;

        if(!cs->move_cmd_interrupted 
        && Move_GetDest(uid, &cs->move_cmd_xz, &cs->move_cmd_attacking)) {
            cs->move_cmd_interrupted = true; 
        }
        Move_SetSeekEnemies(uid);
    }else{
        /* Can neither attack nor chase the target (e.g. a stationary unit whose enemy
         * is out of range); leave combat so the state matches the cleared notification. */
        cs->state = STATE_NOT_IN_COMBAT;
    }
}

static void entity_stop_combat(uint32_t uid)
{
    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    cs->state = STATE_NOT_IN_COMBAT; 

    uint32_t flags = G_FlagsGet(uid);
    if(!(flags & ENTITY_FLAG_MOVABLE))
        return;

    /* A unit the fight took off its order goes back to it: to its formation
     * cell or its place at the destination, if it still has them.
     */
    struct combat_cmd *cmd = snoop_most_recent_command(COMBAT_CMD_SET_RANGE,
        (void*)(uintptr_t)uid, uids_match);
    if(!cmd && cs->move_cmd_interrupted) {
        if(!Move_ResumeOrder(uid))
            Move_SetDest(uid, cs->move_cmd_xz, cs->move_cmd_attacking);
        cs->move_cmd_interrupted = false;
        return;
    }

    /* Formation members keep their move state so they rejoin the advance once the hold lifts. */
    if(Move_Formation_GetForEnt(uid) != NULL_FID)
        return;

    Move_Stop(uid);
}

static bool under_attack_order(uint32_t uid)
{
    vec2_t dest;
    bool attacking;
    if(!Move_GetDest(uid, &dest, &attacking))
        return false;
    return attacking;
}

static void entity_hold_ground(uint32_t uid, uint32_t threat)
{
    struct combatstate *cs = combatstate_get(uid);
    assert(cs);

    Move_StopFlee(uid);

    /* Only commit to holding while advancing under an attack-move order. */
    if(!under_attack_order(uid) || Move_Still(uid)) {
        cs->state = STATE_NOT_IN_COMBAT;
        return;
    }

    cs->state = STATE_STANDING_GROUND;
    cs->target_uid = threat;
    if(!entity_dead(threat)) {
        Move_SetCombatFacing(uid, entity_turn_dir(uid, threat));
    }
}

/* The nearest eligible enemy within the range. The tree query answers by
 * grid cell, so the nearest candidate can still lie past the range.
 */
static uint32_t closest_eligible_entity_range(uint32_t uid, float range)
{
    struct combat_gamestate *gs = &s_combat_work.gamestate;
    vec2_t pos = view_get(uid)->xz;

    uint32_t ret = G_Pos_NearestWithPredVia(gs->postree, pos, view_candidate_xz,
        valid_enemy, (void*)((uintptr_t)uid), range);
    if(ret == NULL_UID)
        return NULL_UID;

    vec2_t delta, target_pos = view_get(ret)->xz;
    PFM_Vec2_Sub(&target_pos, &pos, &delta);
    return (PFM_Vec2_Len(&delta) <= range) ? ret : NULL_UID;
}

uint32_t closest_eligible_entity(uint32_t uid)
{
    struct combatstate *cs = combatstate_get(uid);
    float range = MAX(TARGET_ACQUISITION_RANGE, combat_effective_range(cs));
    return closest_eligible_entity_range(uid, range);
}

static float target_distance(uint32_t uid, uint32_t target)
{
    vec2_t pos = view_get(uid)->xz;
    vec2_t tpos = view_get(target)->xz;
    vec2_t delta;
    PFM_Vec2_Sub(&tpos, &pos, &delta);
    return PFM_Vec2_Len(&delta);
}

static uint16_t retarget_hold_for_dist(float dist)
{
    if(dist >= RETARGET_EAGER_RANGE)
        return 0;
    if(dist <= RETARGET_QUEUE_RANGE)
        return RETARGET_HOLD_MAX;
    float t = (dist - RETARGET_QUEUE_RANGE)
            / (RETARGET_EAGER_RANGE - RETARGET_QUEUE_RANGE);
    return (uint16_t)((1.0f - t) * RETARGET_HOLD_MAX + 0.5f);
}

static float pin_range(uint32_t uid)
{
    float roll = ((uid * 2654435761u) >> 8) / (float)(1u << 24);
    return SEEK_PIN_RANGE_MIN + roll * (SEEK_PIN_RANGE_MAX - SEEK_PIN_RANGE_MIN);
}

static uint32_t seek_pin_for(const struct combatstate *cs, uint32_t uid, uint32_t enemy)
{
    if(cs->stats.attack_range > 0.0f)
        return NULL_UID;
    return (target_distance(uid, enemy) <= pin_range(uid)) ? enemy : NULL_UID;
}

static void entity_compute_update(uint32_t uid, struct combat_work_out *out)
{
    struct combat_gamestate *gs = &s_combat_work.gamestate;
    const struct view_ent *view = view_get(uid);
    uint32_t flags = view->flags;

    const struct combatstate *old = view->cs;
    struct combatstate *curr = &out->next_state;
    *curr = *old;

    out->action = COMBAT_ACTION_NONE;
    out->notify_attack_end = false;
    out->ent_uid = uid;

    /* Garrisoned units are off the battlefield: freeze their combat state so they
     * can't re-engage and desync the attack-notified pairing while inside a carrier.
     * do_garrison cleanly disengages combat when they enter. */
    if(flags & ENTITY_FLAG_GARRISONED)
        return;

    switch(curr->state) {
    case STATE_NOT_IN_COMBAT: 
    {
        if(curr->stance == COMBAT_STANCE_NO_ENGAGEMENT)
            break;

        if(flags & ENTITY_FLAG_BUILDING 
        && !(view->bstate & VIEW_COMPLETED))
            break;

        if(harmless(curr)) {

            /* Non-combatants don't acquire targets; movable ones instead
             * hold back from nearby threats during an attack-move. */
            if(!(flags & ENTITY_FLAG_MOVABLE))
                break;
            if(!maybe_enemy_near(uid))
                break;
            uint32_t threat = closest_eligible_entity_range(uid,
                NONCOMBATANT_HOLD_TRIGGER_RANGE);
            if(threat == NULL_UID)
                break;

            out->action = COMBAT_ACTION_HOLD_GROUND;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            out->action_args[1] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = threat
            };
            break;
        }

        if(!maybe_enemy_near(uid))
            break;

        uint32_t enemy = closest_eligible_entity(uid);
        if(enemy == NULL_UID)
            break;

        out->action = COMBAT_ACTION_TARGET_ENEMY;
        out->action_args[0] = (struct attr){
            .type = TYPE_INT,
            .val.as_int = uid
        };
        out->action_args[1] = (struct attr){
            .type = TYPE_INT,
            .val.as_int = enemy
        };
        break;
    }
    case STATE_MOVING_TO_TARGET:
    {
        assert(flags & ENTITY_FLAG_MOVABLE);

        if(curr->retarget_hold > 0)
            curr->retarget_hold--;

        /* Wait in line close behind the fight; re-pick freely further back. */
        uint32_t enemy = curr->target_uid;
        bool invalid = entity_dead(enemy) || garrisoned(enemy);
        float dist = invalid ? 0.0f : target_distance(uid, enemy);

        if(invalid || (dist > RETARGET_QUEUE_RANGE && curr->retarget_hold == 0)) {

            enemy = closest_eligible_entity(uid);
            if(enemy == NULL_UID) {

                out->action = COMBAT_ACTION_STOP_COMBAT;
                out->action_args[0] = (struct attr){
                    .type = TYPE_INT,
                    .val.as_int = uid
                };
                break;
            }
            if(enemy != curr->target_uid) {
                curr->target_uid = enemy;
                curr->retarget_hold = retarget_hold_for_dist(target_distance(uid, enemy));
            }
        }

        /* Check if we're within attacking range of our target */
        if(entity_can_attack(uid, enemy)) {

            out->action = COMBAT_ACTION_TURN_TO_TARGET;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            out->action_args[1] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = enemy
            };
        }else{
            curr->seek_pin_uid = seek_pin_for(curr, uid, enemy);
        }
        break;
    }
    case STATE_MOVING_TO_TARGET_LOCKED:
    {
        assert(flags & ENTITY_FLAG_MOVABLE);

        if(entity_dead(curr->target_uid) || garrisoned(curr->target_uid)) {

            curr->state = STATE_NOT_IN_COMBAT;
            curr->sticky = false;

            out->action = COMBAT_ACTION_STOP_MOVEMENT;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            break;
        }

        struct obb obb;
        entity_obb_from_view(curr->target_uid, &obb);

        uint16_t pmask = gs->player_factions;
        if(!G_Fog_ObjVisibleFrom(gs->fog_state, gs->fog_enabled, pmask, &obb)) {
        
            curr->state = STATE_NOT_IN_COMBAT;
            curr->sticky = false;

            out->action = COMBAT_ACTION_STOP_MOVEMENT;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            break;
        }

        /* Check if we're within attacking range of our target */
        if(entity_can_attack(uid, curr->target_uid)) {

            out->action = COMBAT_ACTION_TURN_TO_TARGET;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            out->action_args[1] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = curr->target_uid
            };
            break;
        }

        /* We approached the target, but it slipped away from us. Re-engage. */
        out->action = COMBAT_ACTION_MOVE_IN_RANGE_IF_STILL;
        out->action_args[0] = (struct attr){
            .type = TYPE_INT,
            .val.as_int = uid
        };
        out->action_args[1] = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr->target_uid
        };
        break;
    }
    case STATE_CAN_ATTACK:
    {
        /* Our target could have 'died' or gotten out of combat range - check this first. */
        if(entity_dead(curr->target_uid) 
        || garrisoned(curr->target_uid)
        || !entity_can_attack(uid, curr->target_uid)) {

            if(curr->sticky) {

                if(!entity_dead(curr->target_uid)
                || garrisoned(curr->target_uid)) {

                    curr->state = STATE_MOVING_TO_TARGET_LOCKED;
                    out->notify_attack_end = true;
                    out->action = COMBAT_ACTION_MOVE_IN_RANGE;
                    out->action_args[0] = (struct attr){
                        .type = TYPE_INT,
                        .val.as_int = uid
                    };
                    out->action_args[1] = (struct attr){
                        .type = TYPE_INT,
                        .val.as_int = curr->target_uid
                    };
                    break;
                }else{
                    curr->sticky = false;
                }
            }

            /* Check if there's another suitable target */
            uint32_t enemy = closest_eligible_entity(uid);
            if(enemy == NULL_UID) {
                out->notify_attack_end = true;
                out->action = COMBAT_ACTION_STOP_COMBAT;
                out->action_args[0] = (struct attr){
                    .type = TYPE_INT,
                    .val.as_int = uid
                };
                break;
            }

            if(curr->stance == COMBAT_STANCE_HOLD_POSITION && !entity_can_attack(uid, enemy)) {

                out->notify_attack_end = true;
                out->action = COMBAT_ACTION_STOP_COMBAT;
                out->action_args[0] = (struct attr){
                    .type = TYPE_INT,
                    .val.as_int = uid
                };
                break;
            }

            out->notify_attack_end = true;
            out->action = COMBAT_ACTION_TARGET_ENEMY;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            out->action_args[1] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = enemy
            };
            break;
        }

        /* Perform combat simulation between entities with targets within range. A
         * building's animation is no attack of its own: it shoots on the clock */
        if((flags & ENTITY_FLAG_ANIMATED) && !(flags & ENTITY_FLAG_BUILDING)) {
            curr->state = STATE_ATTACK_ANIM_PLAYING;
            out->action = COMBAT_ACTION_ANIMATED_ATTACK;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
        }else{
            curr->state = STATE_ATTACKING;
            curr->attack_start_tick = s_combat_work.ticks;
        }

        break;
    }
    case STATE_TURNING_TO_TARGET: {

        if(entity_dead(curr->target_uid) 
        || garrisoned(curr->target_uid)
        || !entity_can_attack(uid, curr->target_uid)) {

            out->action = COMBAT_ACTION_STOP_COMBAT;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            break;
        }

        out->action = COMBAT_ACTION_ATTACK_IF_STILL;
        out->action_args[0] = (struct attr){
            .type = TYPE_INT,
            .val.as_int = uid
        };
        out->action_args[1] = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr->target_uid
        };
        break;
    }
    case STATE_ATTACKING: {

        uint32_t ticks = s_combat_work.ticks;
        uint32_t period = DEFAULT_ATTACK_PERIOD * 1000.0f;
        if(!SDL_TICKS_PASSED(ticks, curr->attack_start_tick + period))
            break;

        out->action = COMBAT_ACTION_TRYHIT;
        out->action_args[0] = (struct attr){
            .type = TYPE_INT,
            .val.as_int = uid
        };
        break;
    }
    case STATE_STANDING_GROUND: {

        if(curr->stance == COMBAT_STANCE_NO_ENGAGEMENT || !harmless(curr)) {
            curr->state = STATE_NOT_IN_COMBAT;
            out->action = COMBAT_ACTION_RESUME_MOVE;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            break;
        }

        uint32_t threat = closest_eligible_entity_range(uid,
            NONCOMBATANT_HOLD_SAFE_RANGE);
        if(threat == NULL_UID) {
            curr->state = STATE_NOT_IN_COMBAT;
            out->action = COMBAT_ACTION_RESUME_MOVE;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            break;
        }
        curr->target_uid = threat;

        vec2_t pos = view->xz;
        vec2_t threat_pos = view_get(threat)->xz;
        vec2_t delta;
        PFM_Vec2_Sub(&threat_pos, &pos, &delta);

        if(PFM_Vec2_Len(&delta) <= NONCOMBATANT_FLEE_TRIGGER_RANGE) {
            curr->state = STATE_NON_COMBATANT_FLEEING;
            out->action = COMBAT_ACTION_FLEE;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            out->action_args[1] = (struct attr){
                .type = TYPE_VEC2,
                .val.as_vec2 = threat_pos
            };
        }
        break;
    }
    case STATE_NON_COMBATANT_FLEEING: {

        if(curr->stance == COMBAT_STANCE_NO_ENGAGEMENT || !harmless(curr)) {
            curr->state = STATE_NOT_IN_COMBAT;
            out->action = COMBAT_ACTION_RESUME_MOVE;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            break;
        }

        uint32_t threat = closest_eligible_entity_range(uid,
            NONCOMBATANT_FLEE_SAFE_RANGE);
        if(threat == NULL_UID) {
            /* Safety reached: stand and face the last known threat. */
            curr->state = STATE_STANDING_GROUND;
            out->action = COMBAT_ACTION_HOLD_GROUND;
            out->action_args[0] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = uid
            };
            out->action_args[1] = (struct attr){
                .type = TYPE_INT,
                .val.as_int = curr->target_uid
            };
            break;
        }
        curr->target_uid = threat;

        out->action = COMBAT_ACTION_FLEE;
        out->action_args[0] = (struct attr){
            .type = TYPE_INT,
            .val.as_int = uid
        };
        out->action_args[1] = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = view_get(threat)->xz
        };
        break;
    }
    case STATE_ATTACK_ANIM_PLAYING:
    case STATE_DEATH_ANIM_PLAYING:
        /* No-op */
        break;
    default: 
        assert(0);
    };
}

/* Actions whose second argument names another entity rather than a value. */
static bool action_has_target(enum combat_action action)
{
    switch(action) {
    case COMBAT_ACTION_TARGET_ENEMY:
    case COMBAT_ACTION_TURN_TO_TARGET:
    case COMBAT_ACTION_MOVE_IN_RANGE:
    case COMBAT_ACTION_MOVE_IN_RANGE_IF_STILL:
    case COMBAT_ACTION_ATTACK_IF_STILL:
    case COMBAT_ACTION_HOLD_GROUND:
        return true;
    default:
        return false;
    }
}

static void entity_apply_update(struct combat_work_out *out)
{
    uint32_t uid = out->ent_uid;
    struct combatstate *cs = combatstate_get(uid);
    assert(cs);

    if(entity_dead(uid))
        return;

    /* The worker computed its next state from a snapshot, so anything the main
     * thread owns outright has to survive the copy-back.
     */
    int live_hp = cs->current_hp;
    struct combatmods live_mods = cs->mods;
    bool live_invulnerable = cs->invulnerable;
    uint32_t old_pin = cs->seek_pin_uid;
    *cs = out->next_state;
    cs->current_hp = live_hp;
    cs->mods = live_mods;
    cs->invulnerable = live_invulnerable;

    if(out->notify_attack_end) {
        combat_notify_attack_end(uid, cs);
    }

    /* The handlers below read live positions, so an action whose target has
     * been removed since the worker chose it has nothing to do.
     */
    enum combat_action action = out->action;
    if(action_has_target(action)
    && !G_EntityExists(out->action_args[1].val.as_int)) {
        action = COMBAT_ACTION_NONE;
    }

    switch(action) {
    case COMBAT_ACTION_NONE:
        break;
    case COMBAT_ACTION_TARGET_ENEMY: {
        uint32_t uid = out->action_args[0].val.as_int;
        uint32_t target = out->action_args[1].val.as_int;
        entity_target_enemy(uid, target);
        break;
    }
    case COMBAT_ACTION_STOP_COMBAT: {
        uint32_t uid = out->action_args[0].val.as_int;
        entity_stop_combat(uid);
        break;
    }
    case COMBAT_ACTION_TURN_TO_TARGET: {
        uint32_t uid = out->action_args[0].val.as_int;
        uint32_t target = out->action_args[1].val.as_int;
        entity_turn_to_target(uid, target);
        break;
    }
    case COMBAT_ACTION_STOP_MOVEMENT: {
        uint32_t uid = out->action_args[0].val.as_int;
        Move_Stop(uid);
        break;
    }
    case COMBAT_ACTION_MOVE_IN_RANGE: {
        uint32_t uid = out->action_args[0].val.as_int;
        uint32_t target = out->action_args[1].val.as_int;
        entity_move_in_range(uid, target);
        break;
    }
    case COMBAT_ACTION_MOVE_IN_RANGE_IF_STILL: {
        uint32_t uid = out->action_args[0].val.as_int;
        uint32_t target = out->action_args[1].val.as_int;
        if(Move_Still(uid)) {
            entity_move_in_range(uid, target);
        }
        break;
    }
    case COMBAT_ACTION_ANIMATED_ATTACK: {
        uint32_t uid = out->action_args[0].val.as_int;
        attack_anim_pending_add(uid);
        break;
    }
    case COMBAT_ACTION_ATTACK_IF_STILL: {
        uint32_t old_uid = uid;
        uint32_t uid = out->action_args[0].val.as_int;
        assert(old_uid == uid);

        uint32_t target = out->action_args[1].val.as_int;
        bool ready = fires_from_formation(uid) ? faces_target(uid, target) : Move_Still(uid);
        if(ready) {
            cs->state = STATE_CAN_ATTACK;
            combat_notify_attack_start(uid, cs);
        }
        break;
    }
    case COMBAT_ACTION_TRYHIT: {
        uint32_t uid = out->action_args[0].val.as_int;
        vec3_t proj_pos = projectile_spawn_pos(uid);
        do_tryhit(uid, proj_pos);
        break;
    }
    case COMBAT_ACTION_HOLD_GROUND: {
        uint32_t uid = out->action_args[0].val.as_int;
        uint32_t threat = out->action_args[1].val.as_int;
        entity_hold_ground(uid, threat);
        break;
    }
    case COMBAT_ACTION_FLEE: {
        uint32_t uid = out->action_args[0].val.as_int;
        vec2_t threat_xz = out->action_args[1].val.as_vec2;
        Move_SetFlee(uid, threat_xz);
        break;
    }
    case COMBAT_ACTION_RESUME_MOVE: {
        uint32_t uid = out->action_args[0].val.as_int;
        Move_StopFlee(uid);
        break;
    }
    default:
        assert(0);
    }

    /* Keep engaged formation members held in place so they fire without leaving the formation. */
    bool engaged = (cs->state == STATE_TURNING_TO_TARGET || cs->state == STATE_CAN_ATTACK
                 || cs->state == STATE_ATTACK_ANIM_PLAYING || cs->state == STATE_ATTACKING);
    uint32_t eflags = G_FlagsGet(uid);

    bool hold = (engaged && fires_from_formation(uid))
             || (cs->state == STATE_STANDING_GROUND);
    if(hold && !(eflags & ENTITY_FLAG_COMBAT_HELD)) {
        Move_SetCombatHeld(uid, true);
    }else if(!hold && (eflags & ENTITY_FLAG_COMBAT_HELD)) {
        Move_SetCombatHeld(uid, false);
    }

    /* A player order can race the snapshot; reconcile in combat's favour. */
    if(harmless(cs) && cs->state != STATE_NON_COMBATANT_FLEEING
    && Move_IsFleeing(uid)) {
        Move_StopFlee(uid);
    }

    /* The pin only means something while chasing. */
    if(cs->state != STATE_MOVING_TO_TARGET)
        cs->seek_pin_uid = NULL_UID;
    if(cs->seek_pin_uid != old_pin)
        Move_SetSeekPin(uid, cs->seek_pin_uid);
}

static void combat_push_cmd(struct combat_cmd cmd)
{
    if(queue_cmd_push(&s_combat_commands, &cmd)) {
        s_npending_cmds[cmd.type]++;
    }
}

static bool uids_match(void *arg, struct combat_cmd *cmd)
{
    uint32_t desired_uid = (uintptr_t)arg;
    return (desired_uid == cmd->uid);
}

static bool any_command(void *arg, struct combat_cmd *cmd)
{
    return true;
}

static struct combat_cmd *snoop_most_recent_command(enum combat_cmd_type type, void *arg,
                                                    bool (*pred)(void*, struct combat_cmd*))
{
    ASSERT_IN_MAIN_THREAD();

    if(s_npending_cmds[type] == 0)
        return NULL;

    size_t left = queue_size(s_combat_commands);
    for(int i = s_combat_commands.itail; left > 0;) {
        struct combat_cmd *curr = &s_combat_commands.mem[i];
        if(curr->type == type)
            if(pred(arg, curr))
                return curr;
        i--;
        left--;
        if(i < 0) {
            i = s_combat_commands.capacity - 1; /* Wrap around */
        }
    }
    return NULL;
}

static enum combat_hz event_to_hz(enum eventtype event)
{
    static const enum combat_hz mapping[] = {
        [EVENT_10HZ_TICK] = COMBAT_HZ_10,
        [EVENT_5HZ_TICK] = COMBAT_HZ_5,
        [EVENT_1HZ_TICK] = COMBAT_HZ_1,
        [EVENT_HALFHZ_TICK] = COMBAT_HZ_HALF,
    };
    return mapping[event];
}

static void register_callback_for_hz(enum combat_hz hz)
{
    assert(hz >= 0 && hz <= COMBAT_HZ_HALF);
    const enum eventtype mapping[] = {
        [COMBAT_HZ_10] = EVENT_10HZ_TICK,
        [COMBAT_HZ_5 ] = EVENT_5HZ_TICK,
        [COMBAT_HZ_1 ] = EVENT_1HZ_TICK,
        [COMBAT_HZ_HALF] = EVENT_HALFHZ_TICK,
    };
    E_Global_Register(mapping[hz], combat_tick, (void*)(uintptr_t)mapping[hz], G_RUNNING);
}

static void unregister_callback_for_hz(enum combat_hz hz)
{
    assert(hz >= 0 && hz <= COMBAT_HZ_HALF);
    const enum eventtype mapping[] = {
        [COMBAT_HZ_10] = EVENT_10HZ_TICK,
        [COMBAT_HZ_5 ] = EVENT_5HZ_TICK,
        [COMBAT_HZ_1 ] = EVENT_1HZ_TICK,
        [COMBAT_HZ_HALF] = EVENT_HALFHZ_TICK,
    };
    E_Global_Unregister(mapping[hz], combat_tick);
}

static void combat_handle_hz_update(enum eventtype curr)
{
    if(!s_combat_hz_dirty)
        return;

    s_combat_hz_dirty = false;

    static const enum eventtype mapping[] = {
        [COMBAT_HZ_10] = EVENT_10HZ_TICK,
        [COMBAT_HZ_5 ] = EVENT_5HZ_TICK,
        [COMBAT_HZ_1 ] = EVENT_1HZ_TICK,
        [COMBAT_HZ_HALF] = EVENT_HALFHZ_TICK,
    };
    enum eventtype next = mapping[s_combat_hz];

    if(curr == next)
        return;

    enum combat_hz curr_hz = event_to_hz(curr);
    enum combat_hz next_hz = s_combat_hz;

    unregister_callback_for_hz(curr_hz);
    register_callback_for_hz(next_hz);
}

static void combat_process_cmds(void)
{
    struct combat_cmd cmd;
    while(queue_cmd_pop(&s_combat_commands, &cmd)) {
        s_npending_cmds[cmd.type]--;
        switch(cmd.type) {
        case COMBAT_CMD_ADD: {
            do_add_entity(cmd.uid, cmd.u.add.initial);
            break;
        }
        case COMBAT_CMD_REMOVE: {
            do_remove_entity(cmd.uid);
            break;
        }
        case COMBAT_CMD_TRYHIT: {
            do_tryhit(cmd.uid, cmd.u.tryhit.proj_pos);
            break;
        }
        case COMBAT_CMD_SET_STANCE: {
            do_set_stance(cmd.uid, cmd.u.set_stance.stance);
            break;
        }
        case COMBAT_CMD_CLEAR_SAVED_MOVE_CMD: {
            do_clear_saved_move_cmd(cmd.uid);
            break;
        }
        case COMBAT_CMD_ATTACK_UNIT: {
            do_attack_unit(cmd.uid, cmd.u.attack_unit.target);
            break;
        }
        case COMBAT_CMD_STOP_ATTACK: {
            do_stop_attack(cmd.uid);
            break;
        }
        case COMBAT_CMD_ADD_REF: {
            do_add_ref(cmd.u.add_ref.faction_id, cmd.u.add_ref.pos);
            break;
        }
        case COMBAT_CMD_REMOVE_REF: {
            do_remove_ref(cmd.u.remove_ref.faction_id, cmd.u.remove_ref.pos);
            break;
        }
        case COMBAT_CMD_UPDATE_REF: {
            do_update_ref(cmd.u.update_ref.oldfac, cmd.u.update_ref.newfac,
                cmd.u.update_ref.pos);
            break;
        }
        case COMBAT_CMD_SET_BASE_ARMOUR: {
            do_set_base_armour(cmd.uid, cmd.u.base_armour.armour);
            break;
        }
        case COMBAT_CMD_SET_BASE_DAMAGE: {
            do_set_base_damage(cmd.uid, cmd.u.base_damage.dmg);
            break;
        }
        case COMBAT_CMD_SET_AMMO: {
            struct combatstate *cs = combatstate_get(cmd.uid);
            if(cs) {
                cs->ammo = cmd.u.ammo.shots;
            }
            break;
        }
        case COMBAT_CMD_SET_CURRENT_HP: {
            do_set_current_hp(cmd.uid, cmd.u.current_hp.hp);
            break;
        }
        case COMBAT_CMD_SET_MAX_HP: {
            do_set_max_hp(cmd.uid, cmd.u.max_hp.hp);
            break;
        }
        case COMBAT_CMD_KILL: {
            do_kill(cmd.uid);
            break;
        }
        case COMBAT_CMD_SET_RANGE: {
            do_set_range(cmd.uid, cmd.u.set_range.range);
            break;
        }
        case COMBAT_CMD_SET_PROJ_DESC: {
            struct proj_desc *pd = cmd.u.proj_desc.pd;
            do_set_proj_desc(cmd.uid, pd);
            PF_FREE(pd);
            break;
        }
        case COMBAT_CMD_SET_PROJ_FIRE_DESC: {
            struct proj_fire_desc *fd = cmd.u.proj_fire_desc.fd;
            do_set_proj_fire_desc(cmd.uid, fd);
            PF_FREE(fd);
            break;
        }
        case COMBAT_CMD_SET_CORPSE_MODEL: {

            const char *dirkey = si_intern(cmd.u.corpse_model.dir, &s_stringpool, s_stridx);
            const char *objkey = si_intern(cmd.u.corpse_model.pfobj, &s_stringpool, s_stridx);
            if(dirkey && objkey) {
                do_set_corpse_model(cmd.uid, dirkey, objkey, cmd.u.corpse_model.scale);
            }
            break;
        }
        case COMBAT_CMD_PROJ_HIT: {
            struct proj_hit *hit = cmd.u.proj_hit.hit;
            do_proj_tryhit(hit);
            PF_FREE(hit);
            break;
        }
        case COMBAT_CMD_SET_DAMAGE_TYPE: {
            do_set_damage_type(cmd.uid, cmd.u.damage_type.type);
            break;
        }
        case COMBAT_CMD_SET_ARMOUR_TYPE: {
            do_set_armour_type(cmd.uid, cmd.u.armour_type.type);
            break;
        }
        case COMBAT_CMD_SET_DAMAGE_TABLE: {
            do_set_damage_table(cmd.u.damage_table.mult);
            break;
        }
        case COMBAT_CMD_SET_INVULNERABLE: {
            do_set_invulnerable(cmd.uid, cmd.u.invulnerable.on);
            break;
        }
        case COMBAT_CMD_ADD_MODIFIER: {
            do_add_modifier(cmd.uid, cmd.u.add_mod.kind, cmd.u.add_mod.amount,
                cmd.u.add_mod.percent, cmd.u.add_mod.secs, cmd.u.add_mod.tag);
            break;
        }
        case COMBAT_CMD_REMOVE_MODIFIER: {
            do_remove_modifier(cmd.uid, cmd.u.remove_mod.tag);
            break;
        }
        case COMBAT_CMD_CLEAR_MODIFIERS: {
            do_clear_modifiers(cmd.uid);
            break;
        }
        case COMBAT_CMD_SET_GROUP_BONUS: {
            do_set_group_bonus(cmd.uid, &cmd.u.group_bonus.desc);
            break;
        }
        case COMBAT_CMD_CLEAR_GROUP_BONUS: {
            do_clear_group_bonus(cmd.uid, cmd.u.clear_group_bonus.tag);
            break;
        }
        case COMBAT_CMD_REFRESH_BONUSES: {
            do_refresh_bonuses(cmd.uid);
            break;
        }
        default:
            assert(0);
        }
    }
}

static void combat_work(int begin_idx, int end_idx)
{
    for(int i = begin_idx; i <= end_idx; i++) {
    
        struct combat_work_in *in = &s_combat_work.in[i];
        struct combat_work_out *out = &s_combat_work.out[i];
        t_view_reads = true;
        entity_compute_update(in->ent_uid, out);
        t_view_reads = false;
    }
}

static struct result combat_task(void *arg)
{
    struct combat_task_arg *combat_arg = arg;
    size_t ncomputed = 0;

    for(int i = combat_arg->begin_idx; i <= combat_arg->end_idx; i++) {

        combat_work(i, i);
        ncomputed++;

        if(ncomputed % 16 == 0)
            Task_Yield();
    }
    *combat_arg->done_pc = SDL_GetPerformanceCounter();
    return NULL_RESULT;
}

static void combat_complete_work(void)
{
    uint64_t wait_start = SDL_GetPerformanceCounter();
    Sched_AwaitAll(s_combat_work.tids, s_combat_work.futures, s_combat_work.ntasks);
    if(!Perf_JoinLogOn())
        return;
    uint64_t done_pc = 0;
    for(size_t i = 0; i < s_combat_work.ntasks; i++) {
        done_pc = MAX(done_pc, s_combat_work.done_pcs[i]);
    }
    Perf_RecordJoin("combat", s_combat_work.submit_tick, G_SimTick(), done_pc,
        SDL_GetPerformanceCounter() - wait_start);
}

static void combat_copy_gamestate(void)
{
    PERF_ENTER();
    struct combat_gamestate *gs = &s_combat_work.gamestate;
    struct world_snapshot *snap = G_Snapshot_Publish(COMBAT_SNAP_SECTIONS);
    size_t fog_ntiles;

    gs->snap = snap;
    gs->factions = G_Snapshot_Factions(snap);
    gs->player_factions = G_Snapshot_PlayerFactions(snap);
    gs->fog_enabled = G_Snapshot_FogEnabled(snap);
    gs->positions = G_Snapshot_PosTable(snap);
    gs->postree = G_Snapshot_PosGrid(snap);
    gs->transforms = G_Snapshot_TransformTable(snap);
    gs->sel_radiuses = G_Snapshot_SelectionRadiusTable(snap);
    gs->faction_ids = G_Snapshot_FactionIDTable(snap);
    gs->diptable = G_Snapshot_DiplomacyTable(snap);
    gs->buildstate = G_Snapshot_BuildingTable(snap);
    gs->fog_state = G_Snapshot_FogState(snap, &fog_ntiles);
    view_build();
    PERF_RETURN_VOID();
}

static void combat_release_gamestate(void)
{
    PERF_ENTER();
    G_Snapshot_Release(s_combat_work.gamestate.snap);
    s_combat_work.gamestate = (struct combat_gamestate){0};
    PERF_RETURN_VOID();
}

static void combat_destroy_gamestate(void)
{
    combat_release_gamestate();
    view_destroy();
}

static void combat_update_gamestate(void)
{
    combat_release_gamestate();
    combat_copy_gamestate();
}

static void combat_prepare_work(void)
{
    size_t nents = kh_size(s_entity_state_table);
    s_combat_work.in = stalloc(&s_combat_work.mem, nents * sizeof(struct combat_work_in));
    s_combat_work.out = stalloc(&s_combat_work.mem, nents * sizeof(struct combat_work_out));
    s_combat_work.ticks = G_ClockTicks();
    s_combat_work.submit_tick = G_SimTick();
}

static void combat_finish_work(void)
{
    PERF_ENTER();

    if(s_combat_work.nwork == 0)
        PERF_RETURN_VOID();

    combat_complete_work();    

    PERF_PUSH("apply updates");
    for(int i = 0; i < s_combat_work.nwork; i++) {
        struct combat_work_out *out = &s_combat_work.out[i];
        entity_apply_update(out);
    }
    PERF_POP();

    stalloc_clear(&s_combat_work.mem);
    s_combat_work.in = NULL;
    s_combat_work.out = NULL;
    s_combat_work.nwork = 0;
    s_combat_work.ntasks = 0;

    PERF_RETURN_VOID();
}

static void combat_push_work(struct combat_work_in in)
{
    s_combat_work.in[s_combat_work.nwork++] = in;
}

static void combat_submit_work(void)
{
    if(s_combat_work.nwork == 0)
        return;

    size_t ntasks = SDL_GetCPUCount();
    if(s_combat_work.nwork < 64)
        ntasks = 1;
    ntasks = MIN(ntasks, MAX_COMBAT_TASKS);

    for(int i = 0; i < ntasks; i++) {

        struct combat_task_arg *arg = stalloc(&s_combat_work.mem, sizeof(struct combat_task_arg));
        size_t nitems = ceil((float)s_combat_work.nwork / ntasks);

        arg->begin_idx = nitems * i;
        arg->end_idx = MIN(nitems * (i + 1) - 1, s_combat_work.nwork-1);
        arg->done_pc = &s_combat_work.done_pcs[s_combat_work.ntasks];
        *arg->done_pc = 0;

        LF_STORE(&s_combat_work.futures[s_combat_work.ntasks].status, FUTURE_INCOMPLETE, LF_SC);
        s_combat_work.tids[s_combat_work.ntasks] = Sched_Create(4, combat_task, arg, 
            "combat_task", &s_combat_work.futures[s_combat_work.ntasks], TASK_BIG_STACK);

        if(s_combat_work.tids[s_combat_work.ntasks] == NULL_TID) {
            combat_work(arg->begin_idx, arg->end_idx);
        }else{
            s_combat_work.ntasks++;
        }
    }
}

static bool combat_engaged(const struct combatstate *cs)
{
    return (cs->state == STATE_MOVING_TO_TARGET
         || cs->state == STATE_MOVING_TO_TARGET_LOCKED
         || cs->state == STATE_CAN_ATTACK
         || cs->state == STATE_ATTACK_ANIM_PLAYING
         || cs->state == STATE_ATTACKING
         || cs->state == STATE_TURNING_TO_TARGET);
}

static void log_hot_targets(void)
{
    khiter_t k;
    for(k = kh_begin(s_hot_targets); k != kh_end(s_hot_targets); k++) {
        if(kh_exist(s_hot_targets, k))
            kh_value(s_hot_targets, k).attackers = 0;
    }
    for(k = kh_begin(s_entity_state_table); k != kh_end(s_entity_state_table); k++) {
        if(!kh_exist(s_entity_state_table, k))
            continue;
        const struct combatstate *cs = &kh_value(s_entity_state_table, k);
        if(!combat_engaged(cs))
            continue;
        int status;
        khiter_t h = kh_put(hot, s_hot_targets, cs->target_uid, &status);
        if(status == -1)
            continue;
        if(status > 0)
            kh_value(s_hot_targets, h) = (struct hot_stat){0};
        kh_value(s_hot_targets, h).attackers++;
    }
    for(k = kh_begin(s_hot_targets); k != kh_end(s_hot_targets); k++) {
        if(!kh_exist(s_hot_targets, k))
            continue;
        uint32_t target = kh_key(s_hot_targets, k);
        struct hot_stat *stat = &kh_value(s_hot_targets, k);
        if(stat->attackers < HOT_TARGET_MIN_ATTACKERS) {
            kh_del(hot, s_hot_targets, k);
            continue;
        }
        bool exists = G_EntityExists(target);
        vec3_t pos = exists ? G_Pos_Get(target) : (vec3_t){0};
        uint32_t flags = exists ? G_FlagsGet(target) : 0;
        const struct entity *ent = exists ? AL_EntityGet(target) : NULL;
        const struct combatstate *tcs = combatstate_get(target);
        fprintf(stdout, "[cb-hot] %lu,%u,%d,%d,%d,%.1f,%.1f,%.1f,%x,%d,%d,%d,%d,%s\n",
            g_frame_idx, target, stat->attackers, stat->hits, (int)exists,
            pos.x, pos.y, pos.z, flags, tcs ? tcs->current_hp : -1,
            tcs ? tcs->stats.max_hp : -1, tcs ? (int)combat_effective_invulnerable(tcs) : -1,
            tcs ? (int)tcs->state : -1, (ent && ent->name) ? ent->name : "");
        stat->hits = 0;
        stat->nodmg_logged = 0;
        stat->listed = 0;
        stat->shots_logged = 0;
    }
    for(k = kh_begin(s_entity_state_table); k != kh_end(s_entity_state_table); k++) {
        if(!kh_exist(s_entity_state_table, k))
            continue;
        uint32_t uid = kh_key(s_entity_state_table, k);
        const struct combatstate *cs = &kh_value(s_entity_state_table, k);
        if(!combat_engaged(cs))
            continue;
        khiter_t h = kh_get(hot, s_hot_targets, cs->target_uid);
        if(h == kh_end(s_hot_targets))
            continue;
        struct hot_stat *stat = &kh_value(s_hot_targets, h);
        if(stat->listed >= HOT_TARGET_ATTACKERS_LISTED)
            continue;
        stat->listed++;
        float dist = -1.0f;
        if(G_EntityExists(uid) && G_EntityExists(cs->target_uid)) {
            vec2_t a = entity_xz(uid), b = entity_xz(cs->target_uid), d;
            PFM_Vec2_Sub(&a, &b, &d);
            dist = PFM_Vec2_Len(&d);
        }
        const struct entity *ent = G_EntityExists(uid) ? AL_EntityGet(uid) : NULL;
        fprintf(stdout, "[cb-att] %lu,%u,%u,%d,%.1f,%.1f,%d,%d,%d,%s\n", g_frame_idx,
            cs->target_uid, uid, (int)cs->state, dist, combat_effective_range(cs),
            G_EntityExists(uid) ? (int)Move_Still(uid) : -1,
            (int)(Move_Formation_GetForEnt(uid) != NULL_FID), (int)cs->attack_notified,
            (ent && ent->name) ? ent->name : "");
    }
}

static void combat_tick(void *user, void *event)
{
    PERF_PUSH("combat::combat_tick");
    enum eventtype curr_event = (uintptr_t)user;

    combat_finish_work();
    run_due_mods_ticks();

    struct sval diag_setting;
    s_log_combat_diag = (Settings_Get("pf.debug.log_combat_diag", &diag_setting) == SS_OKAY)
                     && diag_setting.as_bool;
    if(s_log_combat_diag && (++s_combat_ticks % HOT_TARGET_PERIOD_TICKS) == 0)
        log_hot_targets();
    combat_handle_hz_update(curr_event);
    combat_process_cmds();
    combat_release_gamestate();

    /* Snapshot after the drain, so it agrees with the combat state table. */
    combat_prepare_work();
    combat_copy_gamestate();

    const vec_entity_t *order = combatants();
    for(int i = 0; i < vec_size(order); i++) {
        combat_push_work((struct combat_work_in){vec_AT(order, i)});
    }
    combat_submit_work();

    PERF_POP();
}

static void on_1hz_tick(void *user, void *event)
{
    s_mods_ticks_due++;

    for(int i = 0; i < vec_size(&s_corpses); i++) {
        struct corpse *curr = &vec_AT(&s_corpses, i);
        if(curr->secs_left == 0)
            continue;
        if(--curr->secs_left == 0) {
            corpse_sink_start(curr);
        }
    }
}

static void on_60hz_tick(void *user, void *event)
{
    for(int i = 0; i < vec_size(&s_corpses);) {
        struct corpse *curr = &vec_AT(&s_corpses, i);
        if(curr->secs_left > 0 || corpse_sink(curr)) {
            i++;
            continue;
        }
        *curr = vec_AT(&s_corpses, vec_size(&s_corpses) - 1);
        s_corpses.size--;
    }
}

static void on_mousedown(void *user, void *event)
{
    SDL_MouseButtonEvent *mouse_event = &(((SDL_Event*)event)->button);

    bool targeting = G_Move_InTargetMode();
    bool right = (mouse_event->button == SDL_BUTTON_RIGHT);
    bool left = (mouse_event->button == SDL_BUTTON_LEFT);

    if(G_MouseOverMinimap())
        return;

    if(S_UI_MouseOverWindow(mouse_event->x, mouse_event->y))
        return;

    if(right && targeting)
        return;

    /* While a tool such as placement holds the mouse, a right click gives no order */
    if(right && !G_Move_GetClickEnabled())
        return;

    if(left && !targeting)
        return;

    if(right && (G_CurrContextualAction() != CTX_ACTION_ATTACK))
        return;

    enum selection_type sel_type;
    const vec_entity_t *sel = G_Sel_Get(&sel_type);
    size_t nattacking = 0;

    if(vec_size(sel) == 0 || sel_type != SELECTION_TYPE_PLAYER)
        return;

    uint32_t first = vec_AT(sel, 0);
    uint32_t target = G_Sel_GetHovered();

    if((target == NULL_UID) 
    || !(G_FlagsGet(target) & ENTITY_FLAG_COMBATABLE) || !enemies(first, target))
        return;

    for(int i = 0; i < vec_size(sel); i++) {

        uint32_t curr = vec_AT(sel, i);
        uint32_t flags = G_FlagsGet(curr);

        if(!(flags & ENTITY_FLAG_COMBATABLE))
            continue;
        if(G_Combat_GroundAttackOnly(curr))
            continue;
        if(!(flags & ENTITY_FLAG_AIR)
        && (G_FlagsGet(target) & ENTITY_FLAG_AIR)
        && (G_Combat_GetRange(curr) == 0.0f))
            continue;

        G_Combat_AttackUnit(curr, target);
        nattacking++;
    }

    if(nattacking) {
        Entity_Ping(target);
    }
}

static void combat_render_targets(void)
{
    int winw, winh;
    Engine_WinDrawableSize(&winw, &winh);
    const struct camera *cam = G_GetActiveCamera();
    struct combat_gamestate *gs = &s_combat_work.gamestate;

    uint32_t key;
    struct combatstate curr;

    kh_foreach(s_entity_state_table, key, curr, {

        if(!G_EntityExists(key))
            continue;

        vec2_t ent_pos = G_Pos_GetXZFrom(gs->positions, key);
        mat4x4_t ident;
        PFM_Mat4x4_Identity(&ident);

        const float radius = TARGET_ACQUISITION_RANGE;
        const float width = 0.25f;
        vec3_t red = (vec3_t){1.0f, 0.0f, 0.0f};
        vec3_t blue = (vec3_t){0.0f, 0.0f, 1.0f};

        switch(curr.state) {
        case STATE_MOVING_TO_TARGET:
        case STATE_MOVING_TO_TARGET_LOCKED:
        case STATE_CAN_ATTACK: {

            if(entity_dead(curr.target_uid) || garrisoned(curr.target_uid))
                continue;
        
            vec2_t delta;
            vec2_t target_pos = G_Pos_GetXZFrom(gs->positions, curr.target_uid);
            PFM_Vec2_Sub(&target_pos, &ent_pos, &delta);

            float t = PFM_Vec2_Len(&delta);
            PFM_Vec2_Normal(&delta, &delta);
            vec3_t dir = (vec3_t){delta.x, 0.0f, delta.z};

            vec3_t raised_pos = (vec3_t){
                ent_pos.x,
                M_HeightAtPoint(G_GetPrevTickMap(), (vec2_t){ent_pos.x, ent_pos.z}) + 5.0f, 
                ent_pos.z 
            };

            R_PushCmd((struct rcmd){
                .func = R_GL_DrawRay,
                .nargs = 5,
                .args = {
                    R_PushArg(&raised_pos, sizeof(raised_pos)),
                    R_PushArg(&dir, sizeof(dir)),
                    R_PushArg(&ident, sizeof(ident)),
                    R_PushArg(&red, sizeof(red)),
                    R_PushArg(&t, sizeof(t)),
                },
            });
            break;
        }
        default:
            break;
        }

        R_PushCmd((struct rcmd){
            .func = R_GL_DrawSelectionCircle,
            .nargs = 5,
            .args = {
                R_PushArg(&ent_pos, sizeof(ent_pos)),
                R_PushArg(&radius, sizeof(radius)),
                R_PushArg(&width, sizeof(width)),
                R_PushArg(&blue, sizeof(blue)),
                (void*)G_GetPrevTickMap(),
            },
        });

        vec2_t ss_pos = Entity_TopScreenPos(key, winw, winh);
        struct rect bounds = (struct rect){ss_pos.x - 75, ss_pos.y + 5, 600, 16};
        struct rgba color = (struct rgba){255, 0, 0, 255};
        UI_DrawText(s_name_for_state[curr.state], bounds, color);
    });
}

static void combat_render_ranges(void)
{
    uint32_t key;
    struct combatstate curr;
    struct combat_gamestate *gs = &s_combat_work.gamestate;

    kh_foreach(s_entity_state_table, key, curr, {

        if(!G_EntityExists(key))
            continue;

        if(curr.stats.attack_range == 0.0f)
            continue;

        vec2_t ent_pos = G_Pos_GetXZFrom(gs->positions, key);
        mat4x4_t ident;
        PFM_Mat4x4_Identity(&ident);

        const float radius = combat_effective_range(&curr);
        const float width = 0.25f;
        vec3_t red = (vec3_t){1.0f, 0.0f, 0.0f};

        R_PushCmd((struct rcmd){
            .func = R_GL_DrawSelectionCircle,
            .nargs = 5,
            .args = {
                R_PushArg(&ent_pos, sizeof(ent_pos)),
                R_PushArg(&radius, sizeof(radius)),
                R_PushArg(&width, sizeof(width)),
                R_PushArg(&red, sizeof(red)),
                (void*)G_GetPrevTickMap(),
            },
        });
    });
}

static void on_render_3d(void *user, void *event)
{
    struct sval setting;
    ss_e status;
    (void)status;

    status = Settings_Get("pf.debug.show_combat_targets", &setting);
    assert(status == SS_OKAY);

    if(setting.as_bool) {
        combat_render_targets();
    }

    status = Settings_Get("pf.debug.show_combat_ranges", &setting);
    assert(status == SS_OKAY);

    if(setting.as_bool) {
        combat_render_ranges();
    }
}

static void on_proj_hit(void *user, void *event)
{
    struct proj_hit *hit = event;
    struct proj_hit *copy = PF_MALLOC(sizeof(struct proj_hit));
    if(!copy)
        return;
    *copy = *hit;

    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_PROJ_HIT,
        .u.proj_hit = {
            .hit = copy
        }
    });
}

static float hz_count(enum combat_hz hz)
{
    switch(hz) {
    case COMBAT_HZ_10:    return 10.0f;
    case COMBAT_HZ_5:     return 5.0f;
    case COMBAT_HZ_1:     return 1.0f;
    case COMBAT_HZ_HALF:  return 0.5f;
    default: assert(0);
    }
    return 0;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void G_Combat_AttackAnimTick(void)
{
    /* Snapshot: attack_anim_tick removes entries as hits land. The hits are
     * tried in uid order.
     */
    size_t npend = kh_size(s_attack_anim_pending);
    if(npend == 0)
        return;

    STALLOC(uint32_t, pend, npend);
    size_t n = 0;
    uint32_t uid;
    kh_foreach_key(s_attack_anim_pending, uid, {
        pend[n++] = uid;
    });
    qsort(pend, n, sizeof(uint32_t), compare_uids);

    for(size_t i = 0; i < n; i++) {
        attack_anim_tick(pend[i]);
    }
    STFREE(pend);
}

bool G_Combat_Init(const struct map *map)
{
    for(int d = 0; d < DAMAGE_TYPE_MAX; d++) {
        for(int a = 0; a < ARMOUR_TYPE_MAX; a++) {
            s_dmg_mult[d][a] = 1.0f;
        }
    }

    if(NULL == (s_entity_state_table = kh_init(state)))
        return false;

    if(NULL == (s_attack_anim_pending = kh_init(animpend))) {
        kh_destroy(state, s_entity_state_table);
        return false;
    }

    memset(&s_combat_work, 0, sizeof(s_combat_work));
    s_mods_ticks_due = 0;
    if(!stalloc_init(&s_combat_work.mem))
        goto fail_stack;

    if(!queue_cmd_init(&s_combat_commands, 256))
        goto fail_queue;
    memset(s_npending_cmds, 0, sizeof(s_npending_cmds));

    if(!si_init(&s_stringpool, &s_stridx, 512))
        goto fail_strintern;

    struct map_resolution res;
    M_GetResolution(map, &res);

    s_view.nbins = (res.chunk_w * X_BINS_PER_CHUNK) * (res.chunk_h * Z_BINS_PER_CHUNK);
    for(int i = 0; i < MAX_FACTIONS; i++) {
        s_fac_refcnts[i] = PF_CALLOC((res.chunk_w * X_BINS_PER_CHUNK) 
                                * (res.chunk_h * Z_BINS_PER_CHUNK) 
                                * sizeof(uint16_t), 1);
        s_view.fac_refcnts[i] = PF_CALLOC(s_view.nbins * sizeof(uint16_t), 1);
        if(!s_fac_refcnts[i] || !s_view.fac_refcnts[i])
            goto fail_refcnts;
    }

    vec_entity_init(&s_dying_ents);
    vec_entity_init(&s_combatants);
    s_combatants_sorted = true;
    E_Global_Register(EVENT_1HZ_TICK, on_1hz_tick, NULL, G_RUNNING);
    E_Global_Register(EVENT_60HZ_TICK, on_60hz_tick, NULL, G_RUNNING);
    register_callback_for_hz(s_combat_hz);
    E_Global_Register(SDL_MOUSEBUTTONDOWN, on_mousedown, NULL, G_RUNNING);
    E_Global_Register(EVENT_RENDER_3D_POST, on_render_3d, NULL, G_ALL);
    E_Global_Register(EVENT_PROJECTILE_HIT, on_proj_hit, NULL, G_RUNNING);
    s_map = map;
    combat_copy_gamestate();
    vec_corpse_init(&s_corpses);
    s_mods = kh_init(modlist);
    s_hot_targets = kh_init(hot);
    vec_gbonus_init(&s_gbonuses);
    return true;

fail_refcnts:
    for(int i = 0; i < MAX_FACTIONS; i++) {
        PF_FREE(s_fac_refcnts[i]);
        PF_FREE(s_view.fac_refcnts[i]);
    }
    si_shutdown(&s_stringpool, s_stridx);
fail_strintern:
    queue_cmd_destroy(&s_combat_commands);
fail_queue:
    stalloc_destroy(&s_combat_work.mem);
fail_stack:
    kh_destroy(animpend, s_attack_anim_pending);
    kh_destroy(state, s_entity_state_table);
    return false;
}

void G_Combat_Shutdown(void)
{
    combat_complete_work();
    s_map = NULL;

    E_Global_Unregister(EVENT_1HZ_TICK, on_1hz_tick);
    E_Global_Unregister(EVENT_60HZ_TICK, on_60hz_tick);
    unregister_callback_for_hz(s_combat_hz);
    E_Global_Unregister(SDL_MOUSEBUTTONDOWN, on_mousedown);
    E_Global_Unregister(EVENT_RENDER_3D_POST, on_render_3d);
    E_Global_Unregister(EVENT_PROJECTILE_HIT, on_proj_hit);

    uint32_t uid;
    kh_foreach_key(s_entity_state_table, uid, {
        attack_anim_pending_remove(uid);
        E_Entity_Unregister(EVENT_ANIM_CYCLE_FINISHED, uid, on_death_anim_finish);
    });

    combat_destroy_gamestate();
    vec_entity_destroy(&s_dying_ents);
    vec_entity_destroy(&s_combatants);
    for(int i = 0; i < MAX_FACTIONS; i++) {
        PF_FREE(s_fac_refcnts[i]);
        PF_FREE(s_view.fac_refcnts[i]);
    }
    queue_cmd_destroy(&s_combat_commands);
    stalloc_destroy(&s_combat_work.mem);
    kh_destroy(animpend, s_attack_anim_pending);
    kh_destroy(state, s_entity_state_table);

    vec_corpse_destroy(&s_corpses);
    if(s_mods) {
        vec_mod_t curr;
        kh_foreach_value(s_mods, curr, {
            vec_mod_destroy(&curr);
        });
        kh_destroy(modlist, s_mods);
        kh_destroy(hot, s_hot_targets);
        s_mods = NULL;
    }
    vec_gbonus_destroy(&s_gbonuses);
    si_shutdown(&s_stringpool, s_stridx);
}

bool G_Combat_HasWork(void)
{
    return (queue_size(s_combat_commands) > 0);
}

bool G_Combat_GetHPDisplay(uint32_t uid, int *out_curr, int *out_max)
{
    ASSERT_IN_MAIN_THREAD();

    struct combatstate *cs = combatstate_get(uid);
    if(!cs)
        return false;
    *out_curr = cs->current_hp;
    *out_max  = cs->stats.max_hp;
    return true;
}

void G_Combat_FlushWork(void)
{
    if(!s_map)
        return;
    combat_finish_work();
    run_due_mods_ticks();
    combat_process_cmds();
}

void G_Combat_AddEntity(uint32_t uid, enum combat_stance initial)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_ADD,
        .uid = uid,
        .u.add = {
            .initial = initial
        }
    });
}

void G_Combat_RemoveEntity(uint32_t uid)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_REMOVE,
        .uid = uid
    });
}

void G_Combat_SetStance(uint32_t uid, enum combat_stance stance)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_STANCE,
        .uid = uid,
        .u.set_stance = {
            .stance = stance
        }
    });
}

enum combat_stance G_Combat_GetStance(uint32_t uid)
{
    struct combat_cmd *cmd = snoop_most_recent_command(COMBAT_CMD_SET_STANCE,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return cmd->u.set_stance.stance;
    }
    cmd = snoop_most_recent_command(COMBAT_CMD_ADD,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return cmd->u.add.initial;
    }

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    return cs->stance;
}

void G_Combat_ClearSavedMoveCmd(uint32_t uid)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_CLEAR_SAVED_MOVE_CMD,
        .uid = uid
    });
}

int G_Combat_CurrContextualAction(void)
{
    uint32_t hovered = G_Sel_GetHovered();
    if(!G_EntityExists(hovered))
        return CTX_ACTION_NONE;

    if(M_MouseOverMinimap(s_map))
        return CTX_ACTION_NONE;

    int mouse_x, mouse_y;
    Input_GetMouseState(&mouse_x, &mouse_y);
    if(S_UI_MouseOverWindow(mouse_x, mouse_y))
        return CTX_ACTION_NONE;

    enum selection_type sel_type;
    const vec_entity_t *sel = G_Sel_Get(&sel_type);

    if(vec_size(sel) == 0 || sel_type != SELECTION_TYPE_PLAYER)
        return CTX_ACTION_NONE;

    uint32_t first = vec_AT(sel, 0);
    uint32_t flags = G_FlagsGet(first);

    if(!(flags & ENTITY_FLAG_COMBATABLE))
        return CTX_ACTION_NONE;

    if(G_Combat_GetBaseDamage(first) == 0)
        return CTX_ACTION_NONE;

    if(G_GetFactionID(first) == G_GetFactionID(hovered))
        return CTX_ACTION_NONE;

    if((G_FlagsGet(hovered) & ENTITY_FLAG_MARKER) || (G_FlagsGet(hovered) & ENTITY_FLAG_ZOMBIE))
        return CTX_ACTION_NONE;

    bool can_target = (G_FlagsGet(hovered) & ENTITY_FLAG_MOVABLE) 
                  && !(G_FlagsGet(hovered) & ENTITY_FLAG_RESOURCE);
    if(!(G_FlagsGet(hovered) & ENTITY_FLAG_COMBATABLE) && !can_target)
        return CTX_ACTION_NONE;

    if(!(G_FlagsGet(hovered) & ENTITY_FLAG_COMBATABLE) && can_target)
        return CTX_ACTION_NO_ATTACK;

    if(enemies(hovered, first)) {
        return CTX_ACTION_ATTACK;
    }else{
        return CTX_ACTION_NO_ATTACK;
    }
}

void G_Combat_SetAmmo(uint32_t uid, int shots)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_AMMO,
        .uid = uid,
        .u.ammo.shots = (shots < 0) ? AMMO_UNLIMITED : shots
    });
}

int G_Combat_GetAmmo(uint32_t uid)
{
    struct combat_cmd *cmd = snoop_most_recent_command(COMBAT_CMD_SET_AMMO,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd)
        return cmd->u.ammo.shots;
    struct combatstate *cs = combatstate_get(uid);
    return cs ? cs->ammo : AMMO_UNLIMITED;
}

bool G_Combat_Idle(uint32_t uid)
{
    struct combatstate *cs = combatstate_get(uid);
    if(!cs)
        return true;
    /* Hang-back states count as idle so automatic abilities keep firing. */
    return (cs->state == STATE_NOT_IN_COMBAT)
        || (cs->state == STATE_STANDING_GROUND)
        || (cs->state == STATE_NON_COMBATANT_FLEEING);
}

bool G_Combat_GroundAttackOnly(uint32_t uid)
{
    struct sval setting;
    ss_e status = Settings_Get("pf.game.disable_single_unit_targeting", &setting);
    assert(status == SS_OKAY);

    if(setting.as_bool)
        return true;
    return (G_Group_ForEnt(uid) != 0);
}

void G_Combat_AttackUnit(uint32_t uid, uint32_t target)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_ATTACK_UNIT,
        .uid = uid,
        .u.attack_unit.target = target
    });
}

void G_Combat_StopAttack(uint32_t uid)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_STOP_ATTACK,
        .uid = uid
    });
}

void G_Combat_AddRef(int faction_id, vec2_t pos)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_ADD_REF,
        .u.add_ref = {
            .faction_id = faction_id,
            .pos = pos
        }
    });
}

void G_Combat_RemoveRef(int faction_id, vec2_t pos)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_REMOVE_REF,
        .u.remove_ref = {
            .faction_id = faction_id,
            .pos = pos
        }
    });
}

/* A remove+add pair whose endpoints fall in the same position bin cancels
 * exactly at drain time; skip enqueueing both.
 */
void G_Combat_MoveRef(int faction_id, vec2_t from, vec2_t to)
{
    if(s_map) {
        struct map_resolution mapres;
        M_GetResolution(s_map, &mapres);

        struct map_resolution binres = (struct map_resolution){
            mapres.chunk_w, mapres.chunk_h,
            X_BINS_PER_CHUNK, Z_BINS_PER_CHUNK,
            mapres.field_w, mapres.field_h
        };

        struct tile_desc from_td, to_td;
        if(M_Tile_DescForPoint2D(binres, M_GetPos(s_map), from, &from_td)
        && M_Tile_DescForPoint2D(binres, M_GetPos(s_map), to, &to_td)
        && from_td.chunk_r == to_td.chunk_r && from_td.chunk_c == to_td.chunk_c
        && from_td.tile_r == to_td.tile_r && from_td.tile_c == to_td.tile_c)
            return;
    }
    G_Combat_RemoveRef(faction_id, from);
    G_Combat_AddRef(faction_id, to);
}

void G_Combat_UpdateRef(int oldfac, int newfac, vec2_t pos)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_UPDATE_REF,
        .u.update_ref = {
            .oldfac = oldfac,
            .newfac = newfac,
            .pos = pos
        }
    });
}

bool G_Combat_IsDying(uint32_t uid)
{
    struct combatstate *cs = combatstate_get(uid);
    if(!cs)
        return false;
    return (cs->state == STATE_DEATH_ANIM_PLAYING);
}

int G_Combat_GetCurrentHP(uint32_t uid)
{
    struct combat_cmd *cmd;
    cmd = snoop_most_recent_command(COMBAT_CMD_SET_CURRENT_HP,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return cmd->u.current_hp.hp;
    }
    cmd = snoop_most_recent_command(COMBAT_CMD_ADD,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return 0;
    }

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    return cs->current_hp;
}

void G_Combat_SetBaseArmour(uint32_t uid, int armour)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_BASE_ARMOUR,
        .uid = uid,
        .u.base_armour.armour = armour
    });
}

int G_Combat_GetBaseArmour(uint32_t uid)
{
    struct combat_cmd *cmd;
    cmd = snoop_most_recent_command(COMBAT_CMD_SET_BASE_ARMOUR,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return cmd->u.base_armour.armour;
    }
    cmd = snoop_most_recent_command(COMBAT_CMD_ADD,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return 0;
    }

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    return cs->stats.base_armour;
}

int G_Combat_ArmourPointsForFrac(float frac)
{
    if(frac <= 0.0f)
        return ARMOUR_MIN_POINTS;
    if(frac >= 1.0f)
        return ARMOUR_MAX_POINTS;

    int points = (int)roundf(ARMOUR_K * frac / (1.0f - frac));
    return MIN(MAX(points, ARMOUR_MIN_POINTS), ARMOUR_MAX_POINTS);
}

float G_Combat_FracForArmourPoints(int armour)
{
    return 1.0f - combat_armour_mult(armour);
}

void G_Combat_SetInvulnerable(uint32_t uid, bool on)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_INVULNERABLE,
        .uid = uid,
        .u.invulnerable.on = on
    });
}

bool G_Combat_GetInvulnerable(uint32_t uid)
{
    struct combat_cmd *cmd;
    cmd = snoop_most_recent_command(COMBAT_CMD_SET_INVULNERABLE,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return cmd->u.invulnerable.on;
    }
    cmd = snoop_most_recent_command(COMBAT_CMD_ADD,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return false;
    }

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    return cs->invulnerable;
}

void G_Combat_AddModifier(uint32_t uid, enum combat_mod_kind kind, float amount,
                          bool percent, uint32_t secs, const char *tag)
{
    struct combat_cmd cmd = (struct combat_cmd){
        .type = COMBAT_CMD_ADD_MODIFIER,
        .uid = uid,
        .u.add_mod.kind = kind,
        .u.add_mod.amount = amount,
        .u.add_mod.percent = percent,
        .u.add_mod.secs = secs
    };
    pf_strlcpy(cmd.u.add_mod.tag, tag ? tag : "", sizeof(cmd.u.add_mod.tag));
    combat_push_cmd(cmd);
}

void G_Combat_SetGroupBonus(uint32_t uid, const struct group_bonus_desc *desc)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_GROUP_BONUS,
        .uid = uid,
        .u.group_bonus.desc = *desc
    });
}

void G_Combat_ClearGroupBonus(uint32_t uid, const char *tag)
{
    struct combat_cmd cmd = (struct combat_cmd){
        .type = COMBAT_CMD_CLEAR_GROUP_BONUS,
        .uid = uid
    };
    pf_strlcpy(cmd.u.clear_group_bonus.tag, tag ? tag : "",
        sizeof(cmd.u.clear_group_bonus.tag));
    combat_push_cmd(cmd);
}

int G_Combat_GetGroupBonuses(uint32_t uid, struct group_bonus_desc *out, size_t maxout)
{
    ASSERT_IN_MAIN_THREAD();

    size_t ret = 0;
    for(int i = 0; i < vec_size(&s_gbonuses) && ret < maxout; i++) {
        const struct group_bonus_rec *curr = &vec_AT(&s_gbonuses, i);
        if(curr->uid != uid)
            continue;
        out[ret++] = curr->desc;
    }
    return ret;
}

void G_Combat_RefreshBonuses(uint32_t uid)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_REFRESH_BONUSES,
        .uid = uid
    });
}

void G_Combat_RemoveModifier(uint32_t uid, const char *tag)
{
    struct combat_cmd cmd = (struct combat_cmd){
        .type = COMBAT_CMD_REMOVE_MODIFIER,
        .uid = uid
    };
    pf_strlcpy(cmd.u.remove_mod.tag, tag ? tag : "", sizeof(cmd.u.remove_mod.tag));
    combat_push_cmd(cmd);
}

void G_Combat_ClearModifiers(uint32_t uid)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_CLEAR_MODIFIERS,
        .uid = uid
    });
}

/* True if a command queued after 'start' drops a modifier of this entity
 * carrying 'tag': a clear, a matching removal, or a matching tagged add, which
 * replaces rather than stacks. An untagged modifier only ever loses to a clear.
 */
static bool mod_superseded(uint32_t uid, const char *tag, int start, size_t nleft)
{
    for(int i = start; nleft > 0; nleft--, i = (i + 1) % s_combat_commands.capacity) {

        const struct combat_cmd *curr = &s_combat_commands.mem[i];
        if(curr->uid != uid)
            continue;

        if(curr->type == COMBAT_CMD_CLEAR_MODIFIERS)
            return true;
        if(tag[0] == '\0')
            continue;
        if(curr->type == COMBAT_CMD_REMOVE_MODIFIER && !strcmp(curr->u.remove_mod.tag, tag))
            return true;
        if(curr->type == COMBAT_CMD_ADD_MODIFIER && !strcmp(curr->u.add_mod.tag, tag))
            return true;
    }
    return false;
}

/* The base a percent modifier resolves against, as the queue will leave it. The
 * simulation's combat_base_stat reads the committed state instead, which is not
 * yet there for an entity created this frame.
 */
static float combat_base_stat_queued(uint32_t uid, enum combat_mod_kind kind)
{
    switch(kind) {
    case COMBAT_MOD_ARMOUR:
        return G_Combat_GetBaseArmour(uid);
    case COMBAT_MOD_DAMAGE:
        return G_Combat_GetBaseDamage(uid);
    case COMBAT_MOD_RANGE:
        return G_Combat_GetRange(uid);
    case COMBAT_MOD_SPEED: {
        float speed = 0.0f;
        Move_GetMaxSpeed(uid, &speed);
        return speed;
    }
    default:
        return 0.0f;
    }
}

/* Modifiers accumulate rather than overwrite, so a single most-recent snoop
 * cannot answer this. The queued commands are replayed over the committed
 * records instead, which is what makes a read right after an add report what
 * that add will actually commit. The group's contribution is not queued, so it
 * is read straight from the aggregate.
 */
float G_Combat_GetBonus(uint32_t uid, enum combat_mod_kind kind)
{
    ASSERT_IN_MAIN_THREAD();

    if(kind < 0 || kind >= COMBAT_MOD_MAX)
        return 0.0f;

    const float base = combat_base_stat_queued(uid, kind);
    const bool mods_pending = s_npending_cmds[COMBAT_CMD_ADD_MODIFIER]
                           || s_npending_cmds[COMBAT_CMD_REMOVE_MODIFIER]
                           || s_npending_cmds[COMBAT_CMD_CLEAR_MODIFIERS];
    const size_t npending = mods_pending ? queue_size(s_combat_commands) : 0;
    const int head = s_combat_commands.ihead;
    float bonus = 0.0f;

    const vec_mod_t *list = combat_mods_for(uid, false);
    for(int i = 0; list && i < vec_size(list); i++) {
        const struct combat_mod *curr = &vec_AT(list, i);
        if(curr->kind != kind)
            continue;
        if(mod_superseded(uid, curr->tag, head, npending))
            continue;
        bonus += curr->percent ? curr->amount * base : curr->amount;
    }

    size_t left = npending;
    for(int i = head; left > 0; left--, i = (i + 1) % s_combat_commands.capacity) {

        const struct combat_cmd *curr = &s_combat_commands.mem[i];
        if(curr->uid != uid || curr->type != COMBAT_CMD_ADD_MODIFIER)
            continue;
        if(curr->u.add_mod.kind != kind)
            continue;

        int next = (i + 1) % s_combat_commands.capacity;
        if(mod_superseded(uid, curr->u.add_mod.tag, next, left - 1))
            continue;
        bonus += curr->u.add_mod.percent
               ? curr->u.add_mod.amount * base
               : curr->u.add_mod.amount;
    }

    int gid = G_Group_ForEnt(uid);
    if(gid) {
        float flat = 0.0f, percent = 0.0f;
        G_Group_GetBonus(gid, kind, &flat, &percent);
        bonus += flat + percent * base;
    }
    return bonus;
}

int G_Combat_GetEffectiveArmour(uint32_t uid)
{
    return G_Combat_GetBaseArmour(uid)
         + (int)roundf(G_Combat_GetBonus(uid, COMBAT_MOD_ARMOUR));
}

int G_Combat_GetEffectiveDamage(uint32_t uid)
{
    return MAX(0, G_Combat_GetBaseDamage(uid)
                + (int)roundf(G_Combat_GetBonus(uid, COMBAT_MOD_DAMAGE)));
}

float G_Combat_GetEffectiveRange(uint32_t uid)
{
    float base = G_Combat_GetRange(uid);
    if(base == 0.0f)
        return 0.0f;
    return MAX(0.0f, base + G_Combat_GetBonus(uid, COMBAT_MOD_RANGE));
}

bool G_Combat_GetEffectiveInvulnerable(uint32_t uid)
{
    return G_Combat_GetInvulnerable(uid)
        || (G_Combat_GetBonus(uid, COMBAT_MOD_INVULNERABLE) > 0.0f);
}

void G_Combat_SetBaseDamage(uint32_t uid, int dmg)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_BASE_DAMAGE,
        .uid = uid,
        .u.base_damage.dmg = dmg
    });
}

uint64_t G_Combat_BaseDamageGen(void)
{
    return s_base_dmg_gen;
}

void G_Combat_CopyBaseDamage(khash_t(id) *dst)
{
    ASSERT_IN_MAIN_THREAD();
    kh_clear(id, dst);
    uint32_t uid;
    struct combatstate cs;
    kh_foreach(s_entity_state_table, uid, cs, {
        int ret;
        khiter_t k = kh_put(id, dst, uid, &ret);
        if(ret != -1)
            kh_value(dst, k) = cs.stats.base_dmg;
    });
}

void G_Combat_CopyRanges(khash_t(range) *dst)
{
    ASSERT_IN_MAIN_THREAD();
    kh_clear(range, dst);
    uint32_t uid;
    struct combatstate cs;
    kh_foreach(s_entity_state_table, uid, cs, {
        int ret;
        khiter_t k = kh_put(range, dst, uid, &ret);
        if(ret != -1)
            kh_value(dst, k) = cs.stats.attack_range;
    });
}

int G_Combat_GetBaseDamage(uint32_t uid)
{
    struct combat_cmd *cmd;
    cmd = snoop_most_recent_command(COMBAT_CMD_SET_BASE_DAMAGE,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return cmd->u.base_damage.dmg;
    }
    cmd = snoop_most_recent_command(COMBAT_CMD_ADD,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return 0;
    }

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    return cs->stats.base_dmg;
}

void G_Combat_SetDamageType(uint32_t uid, int type)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_DAMAGE_TYPE,
        .uid = uid,
        .u.damage_type.type = type
    });
}

int G_Combat_GetDamageType(uint32_t uid)
{
    struct combat_cmd *cmd;
    cmd = snoop_most_recent_command(COMBAT_CMD_SET_DAMAGE_TYPE,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return cmd->u.damage_type.type;
    }
    cmd = snoop_most_recent_command(COMBAT_CMD_ADD,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return 0;
    }

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    return cs->stats.dmg_type;
}

void G_Combat_SetArmourType(uint32_t uid, int type)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_ARMOUR_TYPE,
        .uid = uid,
        .u.armour_type.type = type
    });
}

int G_Combat_GetArmourType(uint32_t uid)
{
    struct combat_cmd *cmd;
    cmd = snoop_most_recent_command(COMBAT_CMD_SET_ARMOUR_TYPE,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return cmd->u.armour_type.type;
    }
    cmd = snoop_most_recent_command(COMBAT_CMD_ADD,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return 0;
    }

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    return cs->stats.armour_type;
}

void G_Combat_SetDamageTable(const float *mult, int nrows, int ncols)
{
    assert(nrows >= 0 && nrows <= DAMAGE_TYPE_MAX);
    assert(ncols >= 0 && ncols <= ARMOUR_TYPE_MAX);

    struct combat_cmd cmd = (struct combat_cmd){
        .type = COMBAT_CMD_SET_DAMAGE_TABLE,
        .uid = 0
    };
    float (*dst)[ARMOUR_TYPE_MAX] = (float (*)[ARMOUR_TYPE_MAX])cmd.u.damage_table.mult;
    for(int d = 0; d < DAMAGE_TYPE_MAX; d++) {
        for(int a = 0; a < ARMOUR_TYPE_MAX; a++) {
            dst[d][a] = (d < nrows && a < ncols) ? mult[d * ncols + a] : 1.0f;
        }
    }
    combat_push_cmd(cmd);
}

void G_Combat_GetDamageTable(float *out_mult)
{
    struct combat_cmd *cmd;
    cmd = snoop_most_recent_command(COMBAT_CMD_SET_DAMAGE_TABLE, NULL, any_command);
    if(cmd) {
        memcpy(out_mult, cmd->u.damage_table.mult, sizeof(cmd->u.damage_table.mult));
        return;
    }
    memcpy(out_mult, s_dmg_mult, sizeof(s_dmg_mult));
}

void G_Combat_SetCurrentHP(uint32_t uid, int hp)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_CURRENT_HP,
        .uid = uid,
        .u.current_hp.hp = hp
    });
}

void G_Combat_Kill(uint32_t uid)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_KILL,
        .uid = uid,
    });
}

void G_Combat_SetMaxHP(uint32_t uid, int hp)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_MAX_HP,
        .uid = uid,
        .u.max_hp.hp = hp
    });
}

int G_Combat_GetMaxHP(uint32_t uid)
{
    struct combat_cmd *cmd;
    cmd = snoop_most_recent_command(COMBAT_CMD_SET_MAX_HP,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return cmd->u.max_hp.hp;
    }
    cmd = snoop_most_recent_command(COMBAT_CMD_ADD,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return 0;
    }

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    return cs->stats.max_hp;
}

void G_Combat_SetRange(uint32_t uid, float range)
{
    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_RANGE,
        .uid = uid,
        .u.set_range.range = range
    });
}

void G_Combat_SetProjDesc(uint32_t uid, const struct proj_desc *pd)
{
    struct proj_desc *copy = PF_MALLOC(sizeof(struct proj_desc));
    if(!copy)
        return;
    *copy = *pd;
    copy->basedir = pf_strdup(pd->basedir);
    copy->pfobj = pf_strdup(pd->pfobj);
    if(pd->flags & PROJ_HAS_IMPACT_SPRITE) {
        copy->impact_sprite.filename = pf_strdup(pd->impact_sprite.filename);
    }
    if(pd->flags & PROJ_HAS_TRAIL_SPRITE) {
        copy->trail_sprite.filename = pf_strdup(pd->trail_sprite.filename);
    }

    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_PROJ_DESC,
        .uid = uid,
        .u.proj_desc.pd = copy
    });
}

void G_Combat_SetProjFireDesc(uint32_t uid, const struct proj_fire_desc *fd)
{
    struct proj_fire_desc *copy = PF_MALLOC(sizeof(struct proj_fire_desc));
    if(!copy)
        return;
    *copy = *fd;

    combat_push_cmd((struct combat_cmd){
        .type = COMBAT_CMD_SET_PROJ_FIRE_DESC,
        .uid = uid,
        .u.proj_fire_desc.fd = copy
    });
}

float G_Combat_GetRange(uint32_t uid)
{
    struct combat_cmd *cmd;
    cmd = snoop_most_recent_command(COMBAT_CMD_SET_RANGE,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return cmd->u.set_range.range;
    }
    cmd = snoop_most_recent_command(COMBAT_CMD_ADD,
        (void*)(uintptr_t)uid, uids_match);
    if(cmd) {
        return 0.0f;
    }

    struct combatstate *cs = combatstate_get(uid);
    assert(cs);
    return cs->stats.attack_range;
}

void G_Combat_SetCorpseModel(uint32_t uid, const char *dir, const char *pfobj, vec3_t scale)
{
    struct combat_cmd cmd = (struct combat_cmd){
        .type = COMBAT_CMD_SET_CORPSE_MODEL,
        .uid = uid,
        .u.corpse_model.scale = scale
    };
    pf_strlcpy(cmd.u.corpse_model.dir, dir, sizeof(cmd.u.corpse_model.dir));
    pf_strlcpy(cmd.u.corpse_model.pfobj, pfobj, sizeof(cmd.u.corpse_model.pfobj));
    combat_push_cmd(cmd);
}

struct kh_id_s *G_Combat_GetDyingSetCopy(void)
{
    khash_t(id) *ret = kh_init(id);
    if(!ret)
        return NULL;

    uint32_t key;
    struct combatstate curr;

    kh_foreach(s_entity_state_table, key, curr, {
        if(curr.state == STATE_DEATH_ANIM_PLAYING) {

            int result;
            khiter_t k = kh_put(id, ret, key, &result);
            if(result == -1) {
                kh_destroy(id, ret);
                return NULL;
            }
        }
    });
    return ret;
}

void G_Combat_SetTickHz(enum combat_hz hz)
{
    s_combat_hz_dirty = (s_combat_hz != hz);
    s_combat_hz = hz;
}

float G_Combat_GetTickHz(void)
{
    return hz_count(s_combat_hz);
}

bool G_Combat_SaveState(struct SDL_RWops *stream)
{
    struct attr ndmg = (struct attr){
        .type = TYPE_INT,
        .val.as_int = DAMAGE_TYPE_MAX
    };
    CHK_TRUE_RET(Attr_Write(stream, &ndmg, "num_damage_types"));

    struct attr narmour = (struct attr){
        .type = TYPE_INT,
        .val.as_int = ARMOUR_TYPE_MAX
    };
    CHK_TRUE_RET(Attr_Write(stream, &narmour, "num_armour_types"));

    for(int d = 0; d < DAMAGE_TYPE_MAX; d++) {
        for(int a = 0; a < ARMOUR_TYPE_MAX; a++) {
            struct attr mult = (struct attr){
                .type = TYPE_FLOAT,
                .val.as_float = s_dmg_mult[d][a]
            };
            CHK_TRUE_RET(Attr_Write(stream, &mult, "dmg_mult"));
        }
    }

    struct attr num_ents = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_entity_state_table)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_ents, "num_ents"));

    uint32_t curr_ticks = G_ClockTicks();
    uint32_t key;
    struct combatstate curr;

    kh_foreach(s_entity_state_table, key, curr, {

        assert(G_EntityExists(key));
        struct attr uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = key
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid, "uid"));
    
        /* The HP is already loaded and set along with the entity */

        struct attr stance = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.stance
        };
        CHK_TRUE_RET(Attr_Write(stream, &stance, "stance"));

        struct attr state = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.state
        };
        CHK_TRUE_RET(Attr_Write(stream, &state, "state"));

        struct attr invulnerable = (struct attr){
            .type = TYPE_BOOL,
            .val.as_int = curr.invulnerable
        };
        CHK_TRUE_RET(Attr_Write(stream, &invulnerable, "invulnerable"));

        struct attr sticky = (struct attr){
            .type = TYPE_BOOL,
            .val.as_int = curr.sticky
        };
        CHK_TRUE_RET(Attr_Write(stream, &sticky, "sticky"));

        struct attr target_uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.target_uid 
        };
        CHK_TRUE_RET(Attr_Write(stream, &target_uid, "target_uid"));

        struct attr move_cmd_interrupted = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr.move_cmd_interrupted
        };
        CHK_TRUE_RET(Attr_Write(stream, &move_cmd_interrupted, "move_cmd_interrupted"));

        struct attr move_cmd_attacking = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr.move_cmd_attacking
        };
        CHK_TRUE_RET(Attr_Write(stream, &move_cmd_attacking, "move_cmd_attacking"));

        struct attr move_cmd_xz = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = curr.move_cmd_xz
        };
        CHK_TRUE_RET(Attr_Write(stream, &move_cmd_xz, "move_cmd_xz"));

        struct attr attack_elapsed_ticks = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_ticks - curr.attack_start_tick
        };
        CHK_TRUE_RET(Attr_Write(stream, &attack_elapsed_ticks, "attack_elapsed_ticks"));

        struct attr pd_basedir = (struct attr){
            .type = TYPE_STRING,
        };
        pf_strlcpy(pd_basedir.val.as_string, curr.pd.basedir, sizeof(pd_basedir.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &pd_basedir, "pd_basedir"));

        struct attr pd_pfobj = (struct attr){
            .type = TYPE_STRING,
        };
        pf_strlcpy(pd_pfobj.val.as_string, curr.pd.pfobj, sizeof(pd_pfobj.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &pd_pfobj, "pd_pfobj"));

        struct attr pd_scale  = (struct attr){
            .type = TYPE_VEC3,
            .val.as_vec3 = curr.pd.scale,
        };
        CHK_TRUE_RET(Attr_Write(stream, &pd_scale, "pd_scale"));

        struct attr pd_speed  = (struct attr){
            .type = TYPE_FLOAT,
            .val.as_float = curr.pd.speed,
        };
        CHK_TRUE_RET(Attr_Write(stream, &pd_speed, "pd_speed"));

        struct attr pd_flags = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.pd.flags,
        };
        CHK_TRUE_RET(Attr_Write(stream, &pd_flags, "pd_flags"));
        Sched_TryYield();

        CHK_TRUE_RET(Sprite_SaveDesc(&curr.pd.impact_sprite, stream));

        struct attr pd_impact_size = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = curr.pd.impact_size,
        };
        CHK_TRUE_RET(Attr_Write(stream, &pd_impact_size, "pd_impact_size"));

        CHK_TRUE_RET(Sprite_SaveDesc(&curr.pd.trail_sprite, stream));

        struct attr pd_trail_size = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = curr.pd.trail_size,
        };
        CHK_TRUE_RET(Attr_Write(stream, &pd_trail_size, "pd_trail_size"));

        struct attr pd_trail_freq = (struct attr){
            .type = TYPE_FLOAT,
            .val.as_float = curr.pd.trail_freq,
        };
        CHK_TRUE_RET(Attr_Write(stream, &pd_trail_freq, "pd_trail_freq"));
        Sched_TryYield();

        struct attr fd_frame_offset  = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.fd.frame_offset,
        };
        CHK_TRUE_RET(Attr_Write(stream, &fd_frame_offset, "fd_frame_offset"));

        struct attr fd_fire_mode  = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.fd.fire_mode,
        };
        CHK_TRUE_RET(Attr_Write(stream, &fd_fire_mode, "fd_fire_mode"));

        struct attr fd_bone_name  = (struct attr){
            .type = TYPE_STRING,
        };
        pf_strlcpy(fd_bone_name.val.as_string, curr.fd.bone_name,
            sizeof(fd_bone_name.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &fd_bone_name, "fd_bone_name"));

        struct attr fd_offset  = (struct attr){
            .type = TYPE_VEC3,
            .val.as_vec3 = curr.fd.offset,
        };
        CHK_TRUE_RET(Attr_Write(stream, &fd_offset, "fd_offset"));
        Sched_TryYield();

        struct attr corpse_basedir = (struct attr){
            .type = TYPE_STRING,
            .val.as_string = "NULL"
        };
        if(curr.corpse_dir) {
            pf_strlcpy(corpse_basedir.val.as_string, curr.corpse_dir, 
                sizeof(corpse_basedir.val.as_string));
        }
        CHK_TRUE_RET(Attr_Write(stream, &corpse_basedir, "corpse_basedir"));

        struct attr corpse_pfobj = (struct attr){
            .type = TYPE_STRING,
            .val.as_string = "NULL"
        };
        if(curr.corpse_pfobj) {
            pf_strlcpy(corpse_pfobj.val.as_string, curr.corpse_pfobj, 
                sizeof(corpse_pfobj.val.as_string));
        }
        CHK_TRUE_RET(Attr_Write(stream, &corpse_pfobj, "corpse_pfobj"));

        struct attr corpse_scale  = (struct attr){
            .type = TYPE_VEC3,
            .val.as_vec3 = curr.corpse_scale,
        };
        CHK_TRUE_RET(Attr_Write(stream, &corpse_scale, "corpse_scale"));

        struct attr ammo = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.ammo
        };
        CHK_TRUE_RET(Attr_Write(stream, &ammo, "ammo"));

        struct attr attack_notified = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr.attack_notified
        };
        CHK_TRUE_RET(Attr_Write(stream, &attack_notified, "attack_notified"));

        struct attr retarget_hold = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.retarget_hold
        };
        CHK_TRUE_RET(Attr_Write(stream, &retarget_hold, "retarget_hold"));

        struct attr seek_pin_uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.seek_pin_uid
        };
        CHK_TRUE_RET(Attr_Write(stream, &seek_pin_uid, "seek_pin_uid"));
        Sched_TryYield();
    });

    struct attr num_dying = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(&s_dying_ents)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_dying, "num_dying"));
    Sched_TryYield();

    for(int i = 0; i < vec_size(&s_dying_ents); i++) {
    
        uint32_t curr_ent = vec_AT(&s_dying_ents, i);
        struct attr uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_ent
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid, "dying_ent_uid"));
        Sched_TryYield();
    }

    struct attr num_corpses = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(&s_corpses)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_corpses, "num_corpses"));
    Sched_TryYield();

    for(int i = 0; i < vec_size(&s_corpses); i++) {

        uint32_t corpse_ent = vec_AT(&s_corpses, i).uid;
        struct attr corpse_ent_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = corpse_ent
        };
        CHK_TRUE_RET(Attr_Write(stream, &corpse_ent_attr, "corpse_ent"));

        uint32_t secs_left = vec_AT(&s_corpses, i).secs_left;
        struct attr secs_left_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = secs_left
        };
        CHK_TRUE_RET(Attr_Write(stream, &secs_left_attr, "secs_left"));

        struct attr corpse_loc_attr = (struct attr){
            .type = TYPE_VEC3,
            .val.as_vec3 = G_Pos_Get(corpse_ent)
        };
        CHK_TRUE_RET(Attr_Write(stream, &corpse_loc_attr, "corpse_loc"));

        struct attr corpse_rot_attr = (struct attr){
            .type = TYPE_QUAT,
            .val.as_quat = Entity_GetRot(corpse_ent)
        };
        CHK_TRUE_RET(Attr_Write(stream, &corpse_rot_attr, "corpse_rot"));

        struct attr corpse_scale_attr = (struct attr){
            .type = TYPE_VEC3,
            .val.as_vec3 = Entity_GetScale(corpse_ent)
        };
        CHK_TRUE_RET(Attr_Write(stream, &corpse_scale_attr, "corpse_scale"));

        struct attr corpse_dir = (struct attr){
            .type = TYPE_STRING,
        };
        const char *dir = vec_AT(&s_corpses, i).dir;
        pf_strlcpy(corpse_dir.val.as_string, dir, sizeof(corpse_dir.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &corpse_dir, "corpse_dir"));

        struct attr corpse_pfobj = (struct attr){
            .type = TYPE_STRING,
        };
        const char *pfobj = vec_AT(&s_corpses, i).pfobj;
        pf_strlcpy(corpse_pfobj.val.as_string, pfobj, sizeof(corpse_pfobj.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &corpse_pfobj, "corpse_pfobj"));

        if(secs_left == 0) {
            const struct corpse *corpse = &vec_AT(&s_corpses, i);
            struct attr sink_start = (struct attr){
                .type = TYPE_INT,
                .val.as_int = corpse->sink_start
            };
            CHK_TRUE_RET(Attr_Write(stream, &sink_start, "corpse_sink_start"));

            struct attr sink_pos = (struct attr){
                .type = TYPE_VEC3,
                .val.as_vec3 = corpse->sink_pos
            };
            CHK_TRUE_RET(Attr_Write(stream, &sink_pos, "corpse_sink_pos"));

            struct attr sink_height = (struct attr){
                .type = TYPE_FLOAT,
                .val.as_float = corpse->sink_height
            };
            CHK_TRUE_RET(Attr_Write(stream, &sink_height, "corpse_sink_height"));
        }

        Sched_TryYield();
    }

    size_t total_mods = 0;
    vec_mod_t mods_curr;
    kh_foreach_value(s_mods, mods_curr, {
        total_mods += vec_size(&mods_curr);
    });

    struct attr num_mods = (struct attr){
        .type = TYPE_INT,
        .val.as_int = total_mods
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_mods, "num_mods"));

    vec_mod_t *mods_list;
    kh_foreach_ptr(s_mods, mods_list, {
    for(int i = 0; i < vec_size(mods_list); i++) {

        const struct combat_mod *mod = &vec_AT(mods_list, i);
        struct attr mod_ent = (struct attr){
            .type = TYPE_INT,
            .val.as_int = mod->uid
        };
        CHK_TRUE_RET(Attr_Write(stream, &mod_ent, "mod_ent"));

        struct attr mod_secs = (struct attr){
            .type = TYPE_INT,
            .val.as_int = mod->secs_left
        };
        CHK_TRUE_RET(Attr_Write(stream, &mod_secs, "mod_secs_left"));

        struct attr mod_kind = (struct attr){
            .type = TYPE_INT,
            .val.as_int = mod->kind
        };
        CHK_TRUE_RET(Attr_Write(stream, &mod_kind, "mod_kind"));

        struct attr mod_amount = (struct attr){
            .type = TYPE_FLOAT,
            .val.as_float = mod->amount
        };
        CHK_TRUE_RET(Attr_Write(stream, &mod_amount, "mod_amount"));

        struct attr mod_percent = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = mod->percent
        };
        CHK_TRUE_RET(Attr_Write(stream, &mod_percent, "mod_percent"));

        struct attr mod_tag = (struct attr){
            .type = TYPE_STRING,
        };
        pf_strlcpy(mod_tag.val.as_string, mod->tag, sizeof(mod_tag.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &mod_tag, "mod_tag"));

        Sched_TryYield();
    }});

    struct attr num_gbonuses = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(&s_gbonuses)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_gbonuses, "num_gbonuses"));

    for(int i = 0; i < vec_size(&s_gbonuses); i++) {

        const struct group_bonus_rec *rec = &vec_AT(&s_gbonuses, i);
        struct attr gb_ent = (struct attr){
            .type = TYPE_INT,
            .val.as_int = rec->uid
        };
        CHK_TRUE_RET(Attr_Write(stream, &gb_ent, "gbonus_ent"));

        struct attr gb_kind = (struct attr){
            .type = TYPE_INT,
            .val.as_int = rec->desc.kind
        };
        CHK_TRUE_RET(Attr_Write(stream, &gb_kind, "gbonus_kind"));

        struct attr gb_amount = (struct attr){
            .type = TYPE_FLOAT,
            .val.as_float = rec->desc.amount
        };
        CHK_TRUE_RET(Attr_Write(stream, &gb_amount, "gbonus_amount"));

        struct attr gb_percent = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = rec->desc.percent
        };
        CHK_TRUE_RET(Attr_Write(stream, &gb_percent, "gbonus_percent"));

        struct attr gb_tag = (struct attr){
            .type = TYPE_STRING,
        };
        pf_strlcpy(gb_tag.val.as_string, rec->desc.tag, sizeof(gb_tag.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &gb_tag, "gbonus_tag"));

        struct attr gb_icon = (struct attr){
            .type = TYPE_STRING,
        };
        pf_strlcpy(gb_icon.val.as_string, rec->desc.icon, sizeof(gb_icon.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &gb_icon, "gbonus_icon"));

        Sched_TryYield();
    }
    return true;
}

uint64_t G_Combat_DetHash(const char *dump)
{
    uint64_t sum = 0;
    uint32_t uid;
    const struct combatstate *cs;

    kh_foreach_val_ptr(s_entity_state_table, uid, cs, {
        uint64_t h = h64_mix(H64_SEED, uid);
        h = h64_mix(h, (uint32_t)cs->current_hp);
        h = h64_mix(h, cs->state);
        h = h64_mix(h, cs->stance);
        h = h64_mix(h, cs->target_uid);
        h = h64_mix(h, cs->attack_start_tick);
        h = h64_mix(h, (uint32_t)cs->ammo);
        h = h64_mix(h, cs->retarget_hold);
        h = h64_mix(h, cs->seek_pin_uid);
        h = h64_mix(h, cs->attack_notified | (cs->sticky << 1)
            | (cs->move_cmd_interrupted << 2) | (cs->move_cmd_attacking << 3));
        h = h64_mix_vec2(h, cs->move_cmd_xz);
        sum += h64_final(h);

        if(dump) {
            printf("%s %u hp %d state %d stance %d target %u attack_start %u ammo %d "
                "retarget_hold %u pin %u bits %d%d%d%d move_cmd %a %a\n", dump, uid,
                cs->current_hp, (int)cs->state, (int)cs->stance, cs->target_uid,
                cs->attack_start_tick, cs->ammo, cs->retarget_hold, cs->seek_pin_uid,
                cs->attack_notified, cs->sticky, cs->move_cmd_interrupted,
                cs->move_cmd_attacking, cs->move_cmd_xz.x, cs->move_cmd_xz.z);
        }
    });
    return h64_final(h64_mix(sum, kh_size(s_entity_state_table)));
}

bool G_Combat_LoadState(struct SDL_RWops *stream)
{
    /* Flush the commands submitted during loading */
    combat_update_gamestate();
    combat_process_cmds();

    struct attr attr;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const int ndmg = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const int narmour = attr.val.as_int;

    for(int d = 0; d < DAMAGE_TYPE_MAX; d++) {
        for(int a = 0; a < ARMOUR_TYPE_MAX; a++) {
            s_dmg_mult[d][a] = 1.0f;
        }
    }

    for(int d = 0; d < ndmg; d++) {
        for(int a = 0; a < narmour; a++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_FLOAT);
            if(d < DAMAGE_TYPE_MAX && a < ARMOUR_TYPE_MAX) {
                s_dmg_mult[d][a] = attr.val.as_float;
            }
        }
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    Sched_TryYield();

    const size_t num_ents = attr.val.as_int;
    uint32_t curr_ticks = G_ClockTicks();

    for(int i = 0; i < num_ents; i++) {
    
        uint32_t uid;
        struct combatstate *cs;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uid = attr.val.as_int;

        /* The entity should have already been loaded from the scripting state */
        khiter_t k = kh_get(state, s_entity_state_table, uid);
        CHK_TRUE_RET(k != kh_end(s_entity_state_table));
        cs = &kh_value(s_entity_state_table, k);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        cs->stance = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        cs->state = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        cs->invulnerable = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        cs->sticky = attr.val.as_bool;

        if(cs->state == STATE_ATTACK_ANIM_PLAYING) {
            CHK_TRUE_RET(G_EntityExists(uid));
            attack_anim_pending_add(uid);
        }

        /* Re-establish the attack-notified invariant for an entity reloaded mid-attack
         * and re-emit the start so the client scripts resume the attack animation. The
         * event only reaches the G_RUNNING-masked handlers when running, but the flag
         * must track the state regardless so the pairing asserts hold. */
        if(cs->state == STATE_CAN_ATTACK || cs->state == STATE_ATTACK_ANIM_PLAYING) {
            combat_notify_attack_start(uid, cs);
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        cs->target_uid = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        cs->move_cmd_interrupted = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        cs->move_cmd_attacking = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        cs->move_cmd_xz = attr.val.as_vec2;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        cs->attack_start_tick = curr_ticks - attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        cs->pd.basedir = pf_strdup(attr.val.as_string);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        cs->pd.pfobj = pf_strdup(attr.val.as_string);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC3);
        cs->pd.scale = attr.val.as_vec3;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_FLOAT);
        cs->pd.speed = attr.val.as_float;
        Sched_TryYield();

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        cs->pd.flags = attr.val.as_int;

        CHK_TRUE_RET(Sprite_LoadDesc(&cs->pd.impact_sprite, stream));

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        cs->pd.impact_size = attr.val.as_vec2;

        CHK_TRUE_RET(Sprite_LoadDesc(&cs->pd.trail_sprite, stream));

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        cs->pd.trail_size = attr.val.as_vec2;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_FLOAT);
        cs->pd.trail_freq = attr.val.as_float;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        cs->fd.frame_offset = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        cs->fd.fire_mode = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        cs->fd.bone_name[0] = 0;
        if(strcmp(attr.val.as_string, "NULL") != 0) {
            pf_strlcpy(cs->fd.bone_name, attr.val.as_string, sizeof(cs->fd.bone_name));
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC3);
        cs->fd.offset = attr.val.as_vec3;
        Sched_TryYield();

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        cs->corpse_dir = NULL;
        if(strcmp(attr.val.as_string, "NULL") != 0) {
            const char *dirkey = si_intern(attr.val.as_string, &s_stringpool, s_stridx);
            if(dirkey) {
                cs->corpse_dir = dirkey;
            }
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        cs->corpse_pfobj = NULL;
        if(strcmp(attr.val.as_string, "NULL") != 0) {
            const char *objkey = si_intern(attr.val.as_string, &s_stringpool, s_stridx);
            if(objkey) {
                cs->corpse_pfobj = objkey;
            }
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC3);
        cs->corpse_scale = attr.val.as_vec3;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        cs->ammo = attr.val.as_int;

        /* Saves made before these were kept have the flag taken from the state
         * above, and no hold or pin
         */
        if(Attr_NextKeyIs(stream, "attack_notified")) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_BOOL);
            cs->attack_notified = attr.val.as_bool;
        }
        if(Attr_NextKeyIs(stream, "retarget_hold")) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            cs->retarget_hold = attr.val.as_int;
        }
        if(Attr_NextKeyIs(stream, "seek_pin_uid")) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            cs->seek_pin_uid = attr.val.as_int;
        }
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_dying = attr.val.as_int;
    Sched_TryYield();

    for(int i = 0; i < num_dying; i++) {
    
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uint32_t uid = attr.val.as_int;
        CHK_TRUE_RET(G_EntityExists(uid));
        vec_entity_push(&s_dying_ents, uid);

        uint32_t flags = G_FlagsGet(uid);
        if(flags & ENTITY_FLAG_ANIMATED) {
            E_Entity_Register(EVENT_ANIM_CYCLE_FINISHED, uid, on_death_anim_finish, 
                (void*)((uintptr_t)uid), G_RUNNING);
        }else{
            Entity_DisappearAnimated(uid, s_map, on_disappear_finish, 
                (void*)((uintptr_t)uid));
        }
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_corpses = attr.val.as_int;
    Sched_TryYield();

    for(int i = 0; i < num_corpses; i++) {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uint32_t uid = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uint32_t secs_left = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC3);
        vec3_t corpse_pos = attr.val.as_vec3;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_QUAT);
        quat_t corpse_rot = attr.val.as_quat;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC3);
        vec3_t corpse_scale = attr.val.as_vec3;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        const char *dirkey = si_intern(attr.val.as_string, &s_stringpool, s_stridx);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        const char *objkey = si_intern(attr.val.as_string, &s_stringpool, s_stridx);

        /* The corpse keeps its UID, which the restored count has passed */
        if(uid >= Entity_PeekNextUID() || G_EntityExists(uid))
            uid = Entity_NewUID();
        struct corpse sink = {0};
        bool sinking = Attr_NextKeyIs(stream, "corpse_sink_start");
        if(sinking) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            sink.sink_start = attr.val.as_int;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_VEC3);
            sink.sink_pos = attr.val.as_vec3;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_FLOAT);
            sink.sink_height = attr.val.as_float;
        }
        if(dirkey && objkey) {
            add_corpse(uid, dirkey, objkey, secs_left, corpse_pos, corpse_scale, corpse_rot);
        }
        size_t ncorpses = vec_size(&s_corpses);
        if(secs_left == 0 && ncorpses > 0 && vec_AT(&s_corpses, ncorpses - 1).uid == uid) {
            struct corpse *corpse = &vec_AT(&s_corpses, ncorpses - 1);
            if(sinking) {
                corpse->sink_start = sink.sink_start;
                corpse->sink_pos = sink.sink_pos;
                corpse->sink_height = sink.sink_height;
                G_FlagsSet(uid, G_FlagsGet(uid) | ENTITY_FLAG_TRANSLUCENT);
            }else{
                corpse_sink_start(corpse);
            }
        }
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_mods = attr.val.as_int;

    vec_mod_t mods_clear;
    kh_foreach_value(s_mods, mods_clear, {
        vec_mod_destroy(&mods_clear);
    });
    kh_clear(modlist, s_mods);
    kh_clear(hot, s_hot_targets);

    for(int i = 0; i < num_mods; i++) {

        struct combat_mod mod = {0};

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        mod.uid = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        mod.secs_left = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        mod.kind = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_FLOAT);
        mod.amount = attr.val.as_float;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        mod.percent = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        pf_strlcpy(mod.tag, attr.val.as_string, sizeof(mod.tag));

        vec_mod_t *list = combat_mods_for(mod.uid, true);
        CHK_TRUE_RET(list);
        vec_mod_push(list, mod);
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_gbonuses = attr.val.as_int;

    vec_gbonus_reset(&s_gbonuses);
    for(int i = 0; i < num_gbonuses; i++) {

        struct group_bonus_rec rec = {0};

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        rec.uid = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        rec.desc.kind = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_FLOAT);
        rec.desc.amount = attr.val.as_float;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        rec.desc.percent = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        pf_strlcpy(rec.desc.tag, attr.val.as_string, sizeof(rec.desc.tag));

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        pf_strlcpy(rec.desc.icon, attr.val.as_string, sizeof(rec.desc.icon));

        vec_gbonus_push(&s_gbonuses, rec);
        Sched_TryYield();
    }

    /* The sums are derived, so they are rebuilt from the restored records
     * rather than saved alongside them.
     */
    uint32_t resum_uid;
    kh_foreach_key(s_mods, resum_uid, {
        combat_mods_resum(resum_uid);
    });

    return true;
}

