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
#define MEM_FILE_SUB MEM_SUB_GAME_CHAIN

#include "chain.h"
#include "public/game.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/vec.h"

#include <assert.h>
#include <math.h>
#include <string.h>

#define ARR_SIZE(a)         (sizeof(a)/sizeof((a)[0]))
#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define MAX(a, b)           ((a) > (b) ? (a) : (b))

#define MAX_PROCESSES       (96)
#define MAX_OFFERS          (1024)
#define MAX_SINKS           (128)
#define MAX_DEPTH           (8)
/* The minutes of a good's demand kept in stock */
#define STOCK_MINUTES       (4.0f)

struct process{
    char                   name[CHAIN_NAME_LEN];
    int                    nin, nout;
    struct chain_amount    in[CHAIN_MAX_PARTS];
    struct chain_amount    out[CHAIN_MAX_PARTS];
    float                  cycle_s;
};

/* A workshop that runs a process, a cycle at a time at each of so many posts */
struct offer{
    uint32_t uid;
    int      process;
    int      posts;
};

struct sink{
    int   faction;
    char  name[CHAIN_NAME_LEN];
    char  good[CHAIN_NAME_LEN];
    float per_min;
};

/* A walk in the making: the goods and processes it has reached so far */
struct walk{
    int                 faction;
    size_t              ngoods;
    struct chain_good   goods[CHAIN_MAX_GOODS];
    size_t              nsteps;
    struct chain_step   steps[MAX_PROCESSES];
    int                 step_of[MAX_PROCESSES];
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static size_t         s_nprocesses;
static struct process s_processes[MAX_PROCESSES];
static size_t         s_noffers;
static struct offer   s_offers[MAX_OFFERS];
static size_t         s_nsinks;
static struct sink    s_sinks[MAX_SINKS];

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static int process_named(const char *name)
{
    for(int i = 0; i < s_nprocesses; i++) {
        if(!strcmp(s_processes[i].name, name))
            return i;
    }
    return -1;
}

static float amount_of(const struct chain_amount *parts, int nparts, const char *good)
{
    for(int i = 0; i < nparts; i++) {
        if(!strcmp(parts[i].good, good))
            return parts[i].amount;
    }
    return 0.0f;
}

static bool stands(uint32_t uid, int faction)
{
    if(!G_EntityExists(uid) || G_EntityIsZombie(uid) || G_GetFactionID(uid) != faction)
        return false;
    return !(G_FlagsGet(uid) & ENTITY_FLAG_BUILDING) || G_Building_IsCompleted(uid);
}

/* The posts the faction's standing workshops give the process, and those held */
static void posts_for(int process, int faction, int *out_posts, int *out_manned, int *out_shops)
{
    *out_posts = *out_manned = *out_shops = 0;
    for(int i = 0; i < s_noffers; i++) {
        const struct offer *curr = &s_offers[i];
        if(curr->process != process || !stands(curr->uid, faction))
            continue;
        int posts = 0, locked = 0, inside = 0, coming = 0;
        G_Posts_Get(curr->uid, &posts, &locked, &inside, &coming);
        *out_posts += curr->posts;
        *out_manned += MIN(inside, curr->posts);
        *out_shops += 1;
    }
}

/* What a process turns out of a good a minute with every post it has manned */
static float process_capacity(int process, int faction, const char *good)
{
    const struct process *proc = &s_processes[process];
    int posts, manned, shops;
    posts_for(process, faction, &posts, &manned, &shops);
    if(proc->cycle_s <= 0.0f)
        return 0.0f;
    return posts * amount_of(proc->out, proc->nout, good) * 60.0f / proc->cycle_s;
}

static struct chain_good *walk_good(struct walk *walk, const char *name)
{
    for(int i = 0; i < walk->ngoods; i++) {
        if(!strcmp(walk->goods[i].name, name))
            return &walk->goods[i];
    }
    if(walk->ngoods == ARR_SIZE(walk->goods))
        return NULL;
    struct chain_good *ret = &walk->goods[walk->ngoods++];
    memset(ret, 0, sizeof(*ret));
    pf_strlcpy(ret->name, name, sizeof(ret->name));
    ret->depth = -1;
    return ret;
}

static struct chain_step *walk_step(struct walk *walk, int process)
{
    if(walk->step_of[process] >= 0)
        return &walk->steps[walk->step_of[process]];
    struct chain_step *ret = &walk->steps[walk->nsteps];
    memset(ret, 0, sizeof(*ret));
    pf_strlcpy(ret->process, s_processes[process].name, sizeof(ret->process));
    ret->cycle_s = s_processes[process].cycle_s;
    posts_for(process, walk->faction, &ret->posts, &ret->manned, &ret->workshops);
    walk->step_of[process] = walk->nsteps++;
    return ret;
}

/* The places of the faction's limited nodes of the good, or -1 where any node of it takes all comers */
static int places_of(const char *good, int faction, int *out_held)
{
    vec_entity_t limited;
    vec_entity_init(&limited);
    G_Resource_GetAllLimited(&limited);
    int ret = 0;
    *out_held = 0;
    for(int i = 0; i < vec_size(&limited); i++) {
        uint32_t uid = vec_AT(&limited, i);
        if(strcmp(G_Resource_GetName(uid), good) || G_Resource_GetDormant(uid))
            continue;
        int owner = G_GetFactionID(uid);
        if((owner != 0 && owner != faction) || !stands(uid, owner))
            continue;
        ret += G_Resource_GetMaxGatherers(uid);
        *out_held += G_Harvester_PlacesHeld(uid, NULL_UID);
    }
    vec_entity_destroy(&limited);
    if(ret == 0 && G_Resource_AnyInTerritory(good, faction))
        return -1;
    return ret;
}

/* Whether any of the good can be had now: gathered at a node of it, or made
 * by a standing workshop whose inputs can all be had */
static bool obtainable(int faction, const char *name, int depth)
{
    bool made = false;
    for(int i = 0; i < s_nprocesses && depth < MAX_DEPTH; i++) {
        if(process_capacity(i, faction, name) <= 0.0f)
            continue;
        made = true;
        const struct process *proc = &s_processes[i];
        bool all = true;
        for(int j = 0; j < proc->nin && all; j++) {
            all = obtainable(faction, proc->in[j].good, depth + 1);
        }
        if(all)
            return true;
    }
    if(made)
        return false;
    int held;
    return places_of(name, faction, &held) != 0;
}

static bool process_fed(int process, int faction, int depth)
{
    const struct process *proc = &s_processes[process];
    for(int j = 0; j < proc->nin; j++) {
        if(!obtainable(faction, proc->in[j].good, depth + 1))
            return false;
    }
    return true;
}

/* Asks the chain for so much of the good a minute: of the processes that
 * make it and whose inputs can be had, each is asked for the share it could
 * turn out, and its inputs are asked for in turn; with none that can be fed
 * all are asked, so that what is missing shows. A good nothing standing makes
 * is gathered */
static void ask(struct walk *walk, const char *name, float per_min, int depth)
{
    struct chain_good *good = walk_good(walk, name);
    if(!good || per_min <= 0.0f)
        return;
    good->demand += per_min;
    good->depth = MAX(good->depth, depth);
    if(depth >= MAX_DEPTH)
        return;

    float capacities[MAX_PROCESSES];
    float total = 0.0f;
    int nmakers = 0;
    for(int i = 0; i < s_nprocesses; i++) {
        capacities[i] = process_capacity(i, walk->faction, name);
        total += capacities[i];
        nmakers += (capacities[i] > 0.0f);
    }
    good->makers = nmakers;
    if(nmakers == 0)
        return;

    float fed = 0.0f;
    for(int i = 0; i < s_nprocesses; i++) {
        if(capacities[i] > 0.0f && process_fed(i, walk->faction, depth)) {
            fed += capacities[i];
        }
    }
    if(fed > 0.0f) {
        for(int i = 0; i < s_nprocesses; i++) {
            if(capacities[i] > 0.0f && !process_fed(i, walk->faction, depth)) {
                capacities[i] = 0.0f;
            }
        }
        total = fed;
    }

    for(int i = 0; i < s_nprocesses; i++) {
        if(capacities[i] <= 0.0f)
            continue;
        const struct process *proc = &s_processes[i];
        float cycles = per_min * (capacities[i] / total) / amount_of(proc->out, proc->nout, name);
        walk_step(walk, i)->cycles += cycles;
        for(int j = 0; j < proc->nin; j++) {
            ask(walk, proc->in[j].good, cycles * proc->in[j].amount, depth + 1);
        }
    }
}

static void finish_good(struct chain_good *good, int faction)
{
    good->stock_target = (int)ceilf(good->demand * STOCK_MINUTES);
    if(good->makers > 0) {
        float capacity = 0.0f;
        for(int i = 0; i < s_nprocesses; i++) {
            capacity += process_capacity(i, faction, good->name);
        }
        good->capacity = capacity;
        return;
    }
    good->gathered = true;
    good->pace = G_Automation_GathererRate(faction, good->name);
    good->places = places_of(good->name, faction, &good->places_held);
    good->hands = (good->pace > 0.0f) ? (int)ceilf(good->demand / good->pace) : 0;
    good->capacity = (good->places < 0) ? -1.0f : good->places * good->pace;
}

/* The posts all the processes a workshop runs ask of it: of each process's
 * posts asked, the share its own posts are of all that run the process */
static float posts_asked_of(const struct walk *walk, uint32_t workshop)
{
    float ret = 0.0f;
    for(int i = 0; i < s_noffers; i++) {
        const struct offer *curr = &s_offers[i];
        if(curr->uid != workshop || walk->step_of[curr->process] < 0)
            continue;
        const struct chain_step *step = &walk->steps[walk->step_of[curr->process]];
        if(step->posts > 0) {
            ret += step->cycles * step->cycle_s / 60.0f * curr->posts / step->posts;
        }
    }
    return ret;
}

static void finish_step(const struct walk *walk, int process, struct chain_step *step)
{
    step->capacity = (step->cycle_s > 0.0f) ? step->posts * 60.0f / step->cycle_s : 0.0f;
    step->hands = (int)ceilf(step->cycles * step->cycle_s / 60.0f);
    step->crowding = 0.0f;
    for(int i = 0; i < s_noffers; i++) {
        const struct offer *curr = &s_offers[i];
        if(curr->process != process || curr->posts <= 0 || !stands(curr->uid, walk->faction))
            continue;
        step->crowding = MAX(step->crowding, posts_asked_of(walk, curr->uid) / curr->posts);
    }
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void G_Chain_Reset(void)
{
    s_nprocesses = 0;
    s_noffers = 0;
    s_nsinks = 0;
}

bool G_Chain_SetProcess(const char *name, size_t nin, const struct chain_amount *in,
                        size_t nout, const struct chain_amount *out, float cycle_s)
{
    if(nin > CHAIN_MAX_PARTS || nout > CHAIN_MAX_PARTS || nout == 0 || cycle_s <= 0.0f)
        return false;
    for(int i = 0; i < nout; i++) {
        if(out[i].amount <= 0.0f || amount_of(in, nin, out[i].good) > 0.0f)
            return false;
    }
    int idx = process_named(name);
    if(idx == -1) {
        if(s_nprocesses == ARR_SIZE(s_processes))
            return false;
        idx = s_nprocesses++;
    }
    struct process *proc = &s_processes[idx];
    pf_strlcpy(proc->name, name, sizeof(proc->name));
    proc->nin = nin;
    proc->nout = nout;
    memcpy(proc->in, in, nin * sizeof(struct chain_amount));
    memcpy(proc->out, out, nout * sizeof(struct chain_amount));
    proc->cycle_s = cycle_s;
    return true;
}

bool G_Chain_Offer(uint32_t workshop, const char *process, int posts)
{
    int idx = process_named(process);
    if(idx == -1)
        return false;
    for(int i = 0; i < s_noffers; i++) {
        if(s_offers[i].uid == workshop && s_offers[i].process == idx) {
            s_offers[i].posts = MAX(posts, 0);
            return true;
        }
    }
    if(s_noffers == ARR_SIZE(s_offers))
        return false;
    s_offers[s_noffers++] = (struct offer){workshop, idx, MAX(posts, 0)};
    return true;
}

void G_Chain_Withdraw(uint32_t workshop)
{
    size_t kept = 0;
    for(int i = 0; i < s_noffers; i++) {
        if(s_offers[i].uid != workshop) {
            s_offers[kept++] = s_offers[i];
        }
    }
    s_noffers = kept;
}

bool G_Chain_SetSink(int faction, const char *name, const char *good, float per_min)
{
    size_t kept = 0;
    for(int i = 0; i < s_nsinks; i++) {
        if(s_sinks[i].faction != faction || strcmp(s_sinks[i].name, name)) {
            s_sinks[kept++] = s_sinks[i];
        }
    }
    s_nsinks = kept;
    if(per_min <= 0.0f)
        return true;
    if(s_nsinks == ARR_SIZE(s_sinks))
        return false;
    struct sink *sink = &s_sinks[s_nsinks++];
    sink->faction = faction;
    sink->per_min = per_min;
    pf_strlcpy(sink->name, name, sizeof(sink->name));
    pf_strlcpy(sink->good, good, sizeof(sink->good));
    return true;
}

void G_Chain_Walk(int faction, size_t *inout_ngoods, struct chain_good *out_goods,
                  size_t *inout_nsteps, struct chain_step *out_steps)
{
    static struct walk walk;
    walk.faction = faction;
    walk.ngoods = 0;
    walk.nsteps = 0;
    for(int i = 0; i < ARR_SIZE(walk.step_of); i++) {
        walk.step_of[i] = -1;
    }
    for(int i = 0; i < s_nsinks; i++) {
        if(s_sinks[i].faction != faction)
            continue;
        struct chain_good *good = walk_good(&walk, s_sinks[i].good);
        if(good) {
            good->final += s_sinks[i].per_min;
        }
        ask(&walk, s_sinks[i].good, s_sinks[i].per_min, 0);
    }
    for(int i = 0; i < walk.ngoods; i++) {
        finish_good(&walk.goods[i], faction);
    }
    for(int i = 0; i < s_nprocesses; i++) {
        if(walk.step_of[i] >= 0) {
            finish_step(&walk, i, &walk.steps[walk.step_of[i]]);
        }
    }
    *inout_ngoods = MIN(*inout_ngoods, walk.ngoods);
    memcpy(out_goods, walk.goods, *inout_ngoods * sizeof(struct chain_good));
    *inout_nsteps = MIN(*inout_nsteps, walk.nsteps);
    memcpy(out_steps, walk.steps, *inout_nsteps * sizeof(struct chain_step));
}
