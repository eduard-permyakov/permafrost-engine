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
#define MEM_FILE_SUB MEM_SUB_GAME_SNAPSHOT

#include "snapshot.h"
#include "game_private.h"
#include "position.h"
#include "fog_of_war.h"
#include "building.h"
#include "combat.h"
#include "../entity.h"
#include "../main.h"
#include "../perf/public/perf.h"
#include "../lib/public/khash.h"
#include "../lib/public/lockfree.h"
#include "../lib/public/shared_ptr.h"

#include <assert.h>
#include <string.h>

#include "../perf/public/mem.h"

/* How many let-go copies of a section are kept to be filled again */
#define MAX_FREE_SECTIONS (4)
/* The change counter of a source that has none: never shared */
#define UNVERSIONED       (~(uint64_t)0)

KHASH_MAP_INIT_INT(footprint, struct cluster_footprint)

struct snap_diplomacy{
    enum diplomacy_state table[MAX_FACTIONS][MAX_FACTIONS];
    uint16_t             factions;
    uint16_t             player_factions;
};

/* A copy of one source, shared by every snapshot taken while the source stood unchanged */
struct section{
    SHARED_PTR_HEADER;
    enum snapshot_section kind;
    /* The kind's count of copies when this one was made */
    uint64_t              seq;
    /* The source's change counter as of the copy */
    uint64_t              src_gen;
    void                 *table;
    /* What the table holds of its source, for the tables copied as they change */
    struct kh_dirty_mark  mark;
    size_t                fog_ntiles;
    bool                  fog_enabled;
    struct section       *next_free;
};

SHARED_PTR_ASSERT_LAYOUT(struct section, sp);

struct world_snapshot{
    SHARED_PTR_HEADER;
    uint64_t               gen;
    struct section        *sect[SNAP_NSECTIONS];
    struct world_snapshot *next_returned;
};

SHARED_PTR_ASSERT_LAYOUT(struct world_snapshot, sp);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static struct world_snapshot *s_current;
static struct lf_spinlock     s_current_lock;
/* Snapshots let go of on any thread, for the main thread to take apart */
static struct world_snapshot *s_returned;   /* atomic */
static uint64_t               s_generation; /* atomic */
/* The newest copy of each versioned section, kept for sharing */
static struct section        *s_latest[SNAP_NSECTIONS];
static uint64_t               s_seq[SNAP_NSECTIONS];
static struct section        *s_free[SNAP_NSECTIONS];
static size_t                 s_nfree[SNAP_NSECTIONS];

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static uint64_t source_gen(enum snapshot_section kind)
{
    switch(kind) {
    case SNAP_FLAGS:        return G_FlagsGen();
    case SNAP_FACTION_IDS:  return G_FactionIDGen();
    case SNAP_POSITIONS:
    case SNAP_POS_GRID:     return G_Pos_Gen();
    case SNAP_SEL_RADIUSES: return G_SelectionRadiusGen();
    case SNAP_TRANSFORMS:   return Entity_TransformsGen();
    case SNAP_FOG:          return G_Fog_StateGen();
    case SNAP_FOOTPRINTS:   return G_Cluster_FootprintsGen();
    default:                return UNVERSIONED;
    }
}

static void section_copy(struct section *sect)
{
    switch(sect->kind) {
    case SNAP_FLAGS:
        sect->table = G_FlagsCopyTableSince(sect->table, &sect->mark);
        break;
    case SNAP_FACTION_IDS:
        sect->table = G_FactionIDCopyTableSince(sect->table, &sect->mark);
        break;
    case SNAP_POSITIONS:
        sect->table = G_Pos_CopyTableSince(sect->table, &sect->mark);
        break;
    case SNAP_POS_GRID:
        sect->table = G_Pos_CopyBitmapGridInto(sect->table);
        break;
    case SNAP_SEL_RADIUSES:
        sect->table = G_SelectionRadiusCopyTableSince(sect->table, &sect->mark);
        break;
    case SNAP_TRANSFORMS:
        sect->table = Entity_CopyTransformsSince(sect->table, &sect->mark);
        break;
    case SNAP_DIPLOMACY: {
        if(!sect->table) {
            sect->table = PF_MALLOC(sizeof(struct snap_diplomacy));
        }
        struct snap_diplomacy *dip = sect->table;
        if(!dip)
            break;
        G_CopyDiplomacyTableInto(dip->table);
        dip->factions = G_GetFactions(NULL, NULL, NULL);
        dip->player_factions = G_GetPlayerControlledFactions();
        break;
    }
    case SNAP_FOG:
        sect->table = G_Fog_CopyStateInto(sect->table, &sect->fog_ntiles);
        sect->fog_enabled = G_Fog_Enabled();
        break;
    case SNAP_BUILDINGS:
        sect->table = G_Building_CopyStateInto(sect->table);
        break;
    case SNAP_FOOTPRINTS:
        sect->table = G_Cluster_CopyFootprintsInto(sect->table);
        break;
    case SNAP_DYING:
        if(sect->table) {
            kh_destroy(id, sect->table);
        }
        sect->table = G_Combat_GetDyingSetCopy();
        break;
    default: assert(0);
    }
}

static void section_free_table(struct section *sect)
{
    if(!sect->table)
        return;

    switch(sect->kind) {
    case SNAP_FLAGS:
    case SNAP_FACTION_IDS:
    case SNAP_DYING:        kh_destroy(id, sect->table);            break;
    case SNAP_POSITIONS:    kh_destroy(pos, sect->table);           break;
    case SNAP_POS_GRID:     G_Pos_DestroyBitmapGrid(sect->table);   break;
    case SNAP_SEL_RADIUSES: kh_destroy(range, sect->table);         break;
    case SNAP_TRANSFORMS:   kh_destroy(trans, sect->table);         break;
    case SNAP_DIPLOMACY:
    case SNAP_FOG:          PF_FREE(sect->table);                   break;
    case SNAP_BUILDINGS:    G_Building_FreeStateCopy(sect->table);  break;
    case SNAP_FOOTPRINTS:   kh_destroy(footprint, sect->table);     break;
    default: assert(0);
    }
    sect->table = NULL;
    sect->mark = (struct kh_dirty_mark){0};
    sect->fog_ntiles = 0;
}

/* Sections are let go of only on the main thread, as their snapshots are taken apart */
static void section_destroy(void *owner)
{
    ASSERT_IN_MAIN_THREAD();
    struct section *sect = owner;
    enum snapshot_section kind = sect->kind;

    if(s_nfree[kind] == MAX_FREE_SECTIONS) {
        section_free_table(sect);
        PF_FREE(sect);
        return;
    }
    sect->next_free = s_free[kind];
    s_free[kind] = sect;
    s_nfree[kind]++;
}

static struct section *section_take(enum snapshot_section kind)
{
    struct section *sect = s_free[kind];
    if(sect) {
        s_free[kind] = sect->next_free;
        s_nfree[kind]--;
    }else{
        sect = PF_CALLOC(1, sizeof(struct section));
        if(!sect)
            return NULL;
        sect->kind = kind;
    }
    sect->next_free = NULL;
    sp_init(sect, section_destroy);
    return sect;
}

static struct section *section_get(enum snapshot_section kind)
{
    uint64_t gen = source_gen(kind);
    struct section *latest = s_latest[kind];
    if(latest && latest->src_gen == gen && gen != UNVERSIONED)
        return sp_retain(latest);

    struct section *sect = section_take(kind);
    if(!sect)
        return NULL;
    section_copy(sect);
    sect->src_gen = gen;
    sect->seq = ++s_seq[kind];

    if(gen == UNVERSIONED)
        return sect;

    if(latest) {
        sp_release(latest);
    }
    s_latest[kind] = sect;
    return sp_retain(sect);
}

/* May run on any thread: the snapshot waits for the main thread to let go of its sections */
static void snapshot_return(void *owner)
{
    struct world_snapshot *snap = owner;
    struct world_snapshot *head = LF_LOAD(&s_returned, LF_RLX);
    do{
        snap->next_returned = head;
    }while(!LF_CASW(&s_returned, &head, snap, LF_REL, LF_RLX));
}

static void reclaim_returned(void)
{
    ASSERT_IN_MAIN_THREAD();

    struct world_snapshot *curr = LF_XCHG(&s_returned, NULL, LF_ACQ);
    while(curr) {
        struct world_snapshot *next = curr->next_returned;
        for(int i = 0; i < SNAP_NSECTIONS; i++) {
            if(curr->sect[i]) {
                sp_release(curr->sect[i]);
            }
        }
        PF_FREE(curr);
        curr = next;
    }
}

static void set_current(struct world_snapshot *snap)
{
    lf_spin_lock(&s_current_lock);
    struct world_snapshot *old = s_current;
    s_current = snap;
    lf_spin_unlock(&s_current_lock);

    if(old) {
        sp_release(old);
    }
}

static const struct section *section_of(const struct world_snapshot *snap,
                                        enum snapshot_section kind)
{
    assert(snap && snap->sect[kind]);
    return snap->sect[kind];
}

static const struct snap_diplomacy *diplomacy_of(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_DIPLOMACY)->table;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

struct world_snapshot *G_Snapshot_Publish(uint32_t sections)
{
    ASSERT_IN_MAIN_THREAD();
    PERF_ENTER();

    reclaim_returned();
    struct world_snapshot *snap = PF_CALLOC(1, sizeof(struct world_snapshot));
    if(!snap)
        PERF_RETURN(NULL);
    sp_init(snap, snapshot_return);

    for(int i = 0; i < SNAP_NSECTIONS; i++) {
        if(sections & SNAP_SECTION(i)) {
            snap->sect[i] = section_get(i);
        }
    }
    snap->gen = LF_LOAD(&s_generation, LF_RLX) + 1;
    LF_STORE(&s_generation, snap->gen, LF_REL);

    set_current(sp_retain(snap));
    PERF_RETURN(snap);
}

void G_Snapshot_Reset(void)
{
    ASSERT_IN_MAIN_THREAD();

    set_current(NULL);
    for(int i = 0; i < SNAP_NSECTIONS; i++) {
        if(s_latest[i]) {
            sp_release(s_latest[i]);
            s_latest[i] = NULL;
        }
    }
    reclaim_returned();
}

void G_Snapshot_Shutdown(void)
{
    ASSERT_IN_MAIN_THREAD();

    G_Snapshot_Reset();
    for(int i = 0; i < SNAP_NSECTIONS; i++) {
        while(s_free[i]) {
            struct section *sect = s_free[i];
            s_free[i] = sect->next_free;
            section_free_table(sect);
            PF_FREE(sect);
        }
        s_nfree[i] = 0;
    }
}

const struct world_snapshot *G_Snapshot_Acquire(void)
{
    lf_spin_lock(&s_current_lock);
    struct world_snapshot *ret = sp_retain(s_current);
    lf_spin_unlock(&s_current_lock);
    return ret;
}

void G_Snapshot_Release(const struct world_snapshot *snap)
{
    sp_release((void*)snap);
}

uint64_t G_Snapshot_Generation(void)
{
    return LF_LOAD(&s_generation, LF_ACQ);
}

bool G_Snapshot_Has(const struct world_snapshot *snap, enum snapshot_section section)
{
    return (snap->sect[section] != NULL);
}

uint64_t G_Snapshot_SectionGen(const struct world_snapshot *snap, enum snapshot_section section)
{
    return snap->sect[section] ? snap->sect[section]->seq : 0;
}

khash_t(id) *G_Snapshot_FlagsTable(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_FLAGS)->table;
}

khash_t(id) *G_Snapshot_FactionIDTable(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_FACTION_IDS)->table;
}

khash_t(pos) *G_Snapshot_PosTable(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_POSITIONS)->table;
}

bg_ent_t *G_Snapshot_PosGrid(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_POS_GRID)->table;
}

khash_t(range) *G_Snapshot_SelectionRadiusTable(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_SEL_RADIUSES)->table;
}

khash_t(trans) *G_Snapshot_TransformTable(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_TRANSFORMS)->table;
}

enum diplomacy_state (*G_Snapshot_DiplomacyTable(const struct world_snapshot *snap))[MAX_FACTIONS]
{
    struct snap_diplomacy *dip = section_of(snap, SNAP_DIPLOMACY)->table;
    return dip ? dip->table : NULL;
}

uint32_t *G_Snapshot_FogState(const struct world_snapshot *snap, size_t *out_ntiles)
{
    const struct section *sect = section_of(snap, SNAP_FOG);
    *out_ntiles = sect->fog_ntiles;
    return sect->table;
}

void *G_Snapshot_BuildingTable(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_BUILDINGS)->table;
}

struct kh_footprint_s *G_Snapshot_FootprintTable(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_FOOTPRINTS)->table;
}

khash_t(id) *G_Snapshot_DyingSet(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_DYING)->table;
}

uint32_t G_Snapshot_Flags(const struct world_snapshot *snap, uint32_t uid)
{
    return G_FlagsGetFrom(G_Snapshot_FlagsTable(snap), uid);
}

int G_Snapshot_FactionID(const struct world_snapshot *snap, uint32_t uid)
{
    return G_GetFactionIDFrom(G_Snapshot_FactionIDTable(snap), uid);
}

bool G_Snapshot_HasPos(const struct world_snapshot *snap, uint32_t uid)
{
    return G_Pos_HasFrom(G_Snapshot_PosTable(snap), uid);
}

vec3_t G_Snapshot_Pos(const struct world_snapshot *snap, uint32_t uid)
{
    return G_Pos_GetFrom(G_Snapshot_PosTable(snap), uid);
}

vec2_t G_Snapshot_PosXZ(const struct world_snapshot *snap, uint32_t uid)
{
    return G_Pos_GetXZFrom(G_Snapshot_PosTable(snap), uid);
}

float G_Snapshot_SelectionRadius(const struct world_snapshot *snap, uint32_t uid)
{
    return G_GetSelectionRadiusFrom(G_Snapshot_SelectionRadiusTable(snap), uid);
}

quat_t G_Snapshot_Rot(const struct world_snapshot *snap, uint32_t uid)
{
    return Entity_GetRotFrom(G_Snapshot_TransformTable(snap), uid);
}

vec3_t G_Snapshot_Scale(const struct world_snapshot *snap, uint32_t uid)
{
    return Entity_GetScaleFrom(G_Snapshot_TransformTable(snap), uid);
}

bool G_Snapshot_Diplomacy(const struct world_snapshot *snap, int fac_a, int fac_b,
                          enum diplomacy_state *out)
{
    return G_GetDiplomacyStateFrom(G_Snapshot_DiplomacyTable(snap), fac_a, fac_b, out);
}

uint16_t G_Snapshot_Factions(const struct world_snapshot *snap)
{
    return diplomacy_of(snap)->factions;
}

uint16_t G_Snapshot_PlayerFactions(const struct world_snapshot *snap)
{
    return diplomacy_of(snap)->player_factions;
}

bool G_Snapshot_FogEnabled(const struct world_snapshot *snap)
{
    return section_of(snap, SNAP_FOG)->fog_enabled;
}
