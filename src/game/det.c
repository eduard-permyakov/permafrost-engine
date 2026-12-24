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

#include "det.h"
#include "game_private.h"
#include "position.h"
#include "combat.h"
#include "storage_site.h"
#include "automation.h"
#include "duty.h"
#include "harvester.h"
#include "garrison.h"
#include "posts.h"
#include "region.h"
#include "provision.h"
#include "../main.h"
#include "../entity.h"
#include "../settings.h"
#include "../event/public/event.h"
#include "../move/public/movement.h"
#include "../nav/public/nav.h"
#include "../phys/public/phys.h"
#include "../anim/public/anim.h"
#include "../sched/public/sched.h"
#include "../script/public/script.h"
#include "../lib/public/hash64.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/attr.h"

#include <SDL.h>
#include <stdio.h>
#include <assert.h>

#define MAX_DET_MODULES     (32)
#define DEFAULT_PERIOD      (60)
#define MAX_LINE_LEN        (2048)
#define MAX_PREFIX_LEN      (96)

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

struct det_module{
    const char  *name;
    det_module_t hash;
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static struct det_module s_modules[MAX_DET_MODULES];
static size_t            s_nmodules;
/* pf.debug.det_hash, kept for the check made per event dispatched */
static bool              s_on;
/* pf.debug.det_dump: the ticks dumped, none when 'from' is past 'to' */
static uint64_t          s_dump_from = 1;
static uint64_t          s_dump_to = 0;
static uint64_t          s_event_chain = H64_SEED;
static uint64_t          s_nevents;
static det_checkpoint_hook_t s_checkpoint_hook;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static bool det_hash_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_BOOL);
}

static void det_hash_commit(const struct sval *new_val)
{
    s_on = new_val->as_bool;
}

static bool det_period_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_INT) && (new_val->as_int > 0);
}

static bool parse_dump_range(const char *str, uint64_t *out_from, uint64_t *out_to)
{
    unsigned long long from, to;
    if(sscanf(str, "%llu:%llu", &from, &to) != 2)
        return false;
    *out_from = from;
    *out_to = to;
    return true;
}

static bool det_dump_validate(const struct sval *new_val)
{
    uint64_t from, to;
    if(new_val->type != ST_TYPE_STRING)
        return false;
    return (new_val->as_string[0] == '\0')
        || parse_dump_range(new_val->as_string, &from, &to);
}

static void det_dump_commit(const struct sval *new_val)
{
    if(!parse_dump_range(new_val->as_string, &s_dump_from, &s_dump_to)) {
        s_dump_from = 1;
        s_dump_to = 0;
    }
}

static bool dumping(void)
{
    uint64_t tick = G_SimTick();
    return (tick >= s_dump_from) && (tick <= s_dump_to);
}

/* Per-frame and presentation events, which the frames' grouping of ticks and
 * the input decide rather than the simulation, and the session's, which a
 * saving run and the run that loads its save see differently
 */
static bool chained_event(int type)
{
    if(type <= (int)SDL_LASTEVENT)
        return false;
    switch(type) {
    case EVENT_SESSION_SAVED:
    case EVENT_SESSION_LOADED:
    case EVENT_SESSION_POPPED:
    case EVENT_SESSION_FAIL_SAVE:
    case EVENT_SESSION_FAIL_LOAD:
    case EVENT_GAME_SIMSTATE_CHANGED:
    case EVENT_UPDATE_START:
    case EVENT_UPDATE_END:
    case EVENT_UPDATE_UI:
    case EVENT_RENDER_3D_PRE:
    case EVENT_RENDER_3D_POST:
    case EVENT_RENDER_UI:
    case EVENT_RENDER_FINISH:
    case EVENT_SELECTED_TILE_CHANGED:
    case EVENT_UI_FRAME:
    case EVENT_SCRIPT_DISPATCH:
    case EVENT_INPUT_REPLAY_ENDED:
        return false;
    default:
        return true;
    }
}

static uint64_t hash_core(const char *dump)
{
    const khash_t(entity) *ents = G_GetAllEntsSet();
    uint64_t sum = 0;
    uint32_t uid;

    size_t nents = 0;
    kh_foreach_key(ents, uid, {
        uint32_t flags = G_FlagsGet(uid);
        int faction_id = G_GetFactionID(uid);
        /* The move markers only show the player's orders, and no load makes them */
        if(flags & ENTITY_FLAG_MARKER)
            continue;
        nents++;

        uint64_t h = h64_mix(H64_SEED, uid);
        h = h64_mix(h, flags);
        h = h64_mix(h, (uint32_t)faction_id);
        sum += h64_final(h);

        if(dump) {
            printf("%s %u flags %x faction %d\n", dump, uid, flags, faction_id);
        }
    });

    uint32_t next_uid = Entity_PeekNextUID();
    if(dump) {
        printf("%s next_uid %u nents %zu\n", dump, next_uid, nents);
    }
    sum = h64_mix(sum, next_uid);
    return h64_final(h64_mix(sum, nents));
}

static void checkpoint(bool dump)
{
    /* Nothing the workers run writes to what is hashed while it is */
    Sched_QuiesceWorkers();

    uint64_t t0 = SDL_GetPerformanceCounter();
    uint64_t tick = G_SimTick();
    char line[MAX_LINE_LEN];
    size_t len = pf_snprintf(line, sizeof(line), "[det] %llu f=%lu",
        (unsigned long long)tick, g_frame_idx);
    const char *names[MAX_DET_MODULES];
    uint64_t hashes[MAX_DET_MODULES];

    for(size_t i = 0; i < s_nmodules; i++) {

        char prefix[MAX_PREFIX_LEN];
        pf_snprintf(prefix, sizeof(prefix), "[det-dump] %llu %s",
            (unsigned long long)tick, s_modules[i].name);

        uint64_t hash = s_modules[i].hash(dump ? prefix : NULL);
        names[i] = s_modules[i].name;
        hashes[i] = hash;
        if(len < sizeof(line)) {
            len += pf_snprintf(line + len, sizeof(line) - len, " %s=%016llx",
                s_modules[i].name, (unsigned long long)hash);
        }
    }

    double us = (SDL_GetPerformanceCounter() - t0) * 1e6 / SDL_GetPerformanceFrequency();
    printf("%s ev=%016llx nev=%llu us=%.0f\n", line, (unsigned long long)h64_final(s_event_chain),
        (unsigned long long)s_nevents, us);
    fflush(stdout);
    if(s_checkpoint_hook)
        s_checkpoint_hook(tick, s_nmodules, names, hashes, h64_final(s_event_chain));
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool G_Det_Init(void)
{
    ss_e status;
    (void)status;

    status = Settings_Create((struct setting){
        .name = "pf.debug.det_hash",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = false
        },
        .prio = 0,
        .validate = det_hash_validate,
        .commit = det_hash_commit,
    });
    assert(status == SS_OKAY);

    /* In ticks */
    status = Settings_Create((struct setting){
        .name = "pf.debug.det_hash_period",
        .val = (struct sval) {
            .type = ST_TYPE_INT,
            .as_int = DEFAULT_PERIOD
        },
        .prio = 0,
        .validate = det_period_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    /* "from:to", the ticks hashed every tick with a line per entity */
    status = Settings_Create((struct setting){
        .name = "pf.debug.det_dump",
        .val = (struct sval) {
            .type = ST_TYPE_STRING,
            .as_string = ""
        },
        .prio = 0,
        .validate = det_dump_validate,
        .commit = det_dump_commit,
    });
    assert(status == SS_OKAY);

    /* Every tick window's slices named, as in the dumped ticks, without the dump */
    status = Settings_Create((struct setting){
        .name = "pf.debug.det_window_log",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = false
        },
        .prio = 0,
        .validate = det_hash_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    bool ret = true;
    ret &= G_Det_RegisterModule("core", hash_core);
    ret &= G_Det_RegisterModule("pos", G_Pos_DetHash);
    ret &= G_Det_RegisterModule("rot", Entity_DetHash);
    ret &= G_Det_RegisterModule("move", Move_DetHash);
    ret &= G_Det_RegisterModule("form", Move_Formation_DetHash);
    ret &= G_Det_RegisterModule("crowd", N_CrowdDetHash);
    ret &= G_Det_RegisterModule("proj", P_Projectile_DetHash);
    ret &= G_Det_RegisterModule("anim", A_DetHash);
    ret &= G_Det_RegisterModule("combat", G_Combat_DetHash);
    ret &= G_Det_RegisterModule("store", G_StorageSite_DetHash);
    ret &= G_Det_RegisterModule("rng", G_SimRandDetHash);
    ret &= G_Det_RegisterModule("storecfg", G_StorageSite_DetHashSettings);
    ret &= G_Det_RegisterModule("auto", G_Automation_DetHash);
    ret &= G_Det_RegisterModule("automemo", G_Automation_DetHashMemos);
    ret &= G_Det_RegisterModule("duty", G_Duty_DetHash);
    ret &= G_Det_RegisterModule("harv", G_Harvester_DetHash);
    ret &= G_Det_RegisterModule("harvmemo", G_Harvester_DetHashMemos);
    ret &= G_Det_RegisterModule("garrison", G_Garrison_DetHash);
    ret &= G_Det_RegisterModule("win", Sched_DetHashWindows);
    ret &= G_Det_RegisterModule("posts", G_Posts_DetHash);
    ret &= G_Det_RegisterModule("region", G_Region_DetHash);
    ret &= G_Det_RegisterModule("prov", G_Provision_DetHash);
    ret &= G_Det_RegisterModule("script", S_DetHash);
    return ret;
}

void G_Det_ClearState(void)
{
    s_event_chain = H64_SEED;
    s_nevents = 0;
}

bool G_Det_SaveState(struct SDL_RWops *stream)
{
    struct attr attrs[] = {
        {.type = TYPE_INT, .val.as_int = (int)(uint32_t)(s_event_chain >> 32)},
        {.type = TYPE_INT, .val.as_int = (int)(uint32_t)s_event_chain},
        {.type = TYPE_INT, .val.as_int = (int)(uint32_t)(s_nevents >> 32)},
        {.type = TYPE_INT, .val.as_int = (int)(uint32_t)s_nevents},
    };
    for(int i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
        CHK_TRUE_RET(Attr_Write(stream, &attrs[i], "det_event_chain"));
    }
    return true;
}

bool G_Det_LoadState(struct SDL_RWops *stream)
{
    uint32_t words[4];
    for(int i = 0; i < 4; i++) {
        struct attr attr;
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        words[i] = (uint32_t)attr.val.as_int;
    }
    s_event_chain = ((uint64_t)words[0] << 32) | words[1];
    s_nevents = ((uint64_t)words[2] << 32) | words[3];
    return true;
}

bool G_Det_EventChained(int type)
{
    return chained_event(type);
}

void G_Det_TickEnd(void)
{
    ASSERT_IN_MAIN_THREAD();

    /* With no map the modules hashed are torn down */
    if(!s_on || !G_MapLoaded())
        return;

    struct sval setting;
    int period = DEFAULT_PERIOD;
    if(Settings_Get("pf.debug.det_hash_period", &setting) == SS_OKAY) {
        period = setting.as_int;
    }

    if(G_SimTick() % period == 0 || dumping()) {
        checkpoint(dumping());
    }
}

bool G_Det_RegisterModule(const char *name, det_module_t hash)
{
    ASSERT_IN_MAIN_THREAD();

    if(s_nmodules == MAX_DET_MODULES)
        return false;
    s_modules[s_nmodules++] = (struct det_module){name, hash};
    return true;
}

bool G_Det_On(void)
{
    return s_on;
}

void G_Det_SetCheckpointHook(det_checkpoint_hook_t hook)
{
    s_checkpoint_hook = hook;
}

bool G_Det_LogWindows(void)
{
    if(!s_on)
        return false;
    if(dumping())
        return true;
    struct sval setting;
    return (Settings_Get("pf.debug.det_window_log", &setting) == SS_OKAY) && setting.as_bool;
}

void G_Det_NoteEvent(int type, uint32_t receiver)
{
    if(!s_on || !chained_event(type))
        return;

    s_event_chain = h64_mix(s_event_chain, ((uint64_t)(uint32_t)type << 32) | receiver);
    s_nevents++;

    if(dumping()) {
        const char *name = E_EngineEventString(type);
        printf("[det-ev] %llu %llu %s %u 0x%x\n", (unsigned long long)G_SimTick(),
            (unsigned long long)s_nevents, name ? name : "SCRIPT", receiver, (unsigned)type);
    }
}
