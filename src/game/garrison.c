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
#define MEM_FILE_SUB MEM_SUB_GAME_GARRISON

#include "garrison.h"
#include "duty.h"
#include "game_private.h"
#include "combat.h"
#include "fog_of_war.h"
#include "selection.h"
#include "../move/public/movement.h"
#include "harvester.h"
#include "builder.h"
#include "position.h"
#include "../main.h"
#include "../input.h"
#include "../ui/public/ui.h"
#include "../entity.h"
#include "../event/public/event.h"
#include "../sched/public/sched.h"
#include "../sched/public/task.h"
#include "../lib/public/khash.h"
#include "../lib/public/vec.h"
#include "../lib/public/attr.h"
#include "../lib/public/pf_nuklear.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/hash64.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_GAME, MEM_SUB_GAME_GARRISON)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_GAME, MEM_SUB_GAME_GARRISON)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_GAME, MEM_SUB_GAME_GARRISON)

#define EVICT_DELAY_MS          (1000)
#define GARRISON_THRESHOLD_DIST (25.0f)
#define GARRISON_BUFFER_DIST    (15.0f)
#define GARRISON_WAIT_TICKS     (5)
/* Approaches to a door it cannot get next to before a unit gives up */
#define MAX_APPROACHES          (4)
#define GARRISONABLE_WAIT_TICKS (10)
/* The count over a garrisonable building: its size, and how far it sits below
 * the building's top */
#define COUNT_UI_W              (100)
#define COUNT_UI_H              (32)
#define COUNT_UI_DROP           (20)
#define ARR_SIZE(a)             (sizeof(a)/sizeof((a)[0]))
#define PLAIN_ICON_SZ           (22.0f)
#define PLAIN_TEXT_CLR          (struct nk_color){235, 228, 210, 255}
#define PLAIN_OUTLINE_CLR       (struct nk_color){20, 16, 12, 230}
#define EPSILON                 (1.0f/1024)
/* The defenders of a fallen building come out this far beyond its edge at most */
#define SPILL_REACH             (80.0f)
#define MAX_SPILL_TILES         (256)

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

enum unit_state{
    STATE_NOT_GARRISONED,
    STATE_MOVING_TO_GARRISONABLE,
    STATE_AWAITING_PICKUP,
    STATE_GARRISONED
};

enum holder_state{
    STATE_IDLE,
    STATE_MOVING_TO_PICKUP_POINT,
    STATE_MOVING_TO_DROPOFF_POINT
};

struct garrison_state{
    int             capacity_consumed;
    uint32_t        target;
    bool            target_rendevouz_issued;
    enum unit_state state;
    int             wait_ticks;
    int             approaches;
    /* Held by the building as an input to what it makes, rather than as
     * one of its defenders: it takes no garrison capacity and leaves
     * alive when the building falls.
     */
    bool            ingredient;
    /* Where it stood when it went in: a spot it is let out next to, rather
     * than one cut off between buildings */
    vec2_t          entered_from;
    bool            has_entered_from;
};

struct garrisonable_state{
    enum holder_state state;
    vec2_t            evict_target;
    /* The point the unit will go to in order to go in order to get into the transport */
    vec2_t            rendevouz_point_unit;
    /* The point the transport will go to in order to pickup the unit(s) */
    vec2_t            rendevouz_point_transport;
    int               wait_ticks;
    int               capacity;
    int               current;
    int               ingredients;
    /* Has a unit queued: one sent to it goes in as its ingredient; not saved, as
     * the scripts set it again every second */
    bool              wants_ingredient;
    vec_entity_t      garrisoned;
};

struct evict_work{
    uint32_t      uid;
    vec2_t        target;
    uint32_t      tid;
};

KHASH_MAP_INIT_UID(garrison, struct garrison_state)
KHASH_MAP_INIT_UID(garrisonable, struct garrisonable_state)

VEC_TYPE(evict, struct evict_work)
VEC_IMPL(static inline, evict, struct evict_work)

static bool garrison_enter(uint32_t garrisonable, uint32_t unit);
static void get_units(uint32_t garrisonable, bool ingredients, vec_entity_t *out);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static const struct map      *s_map;
static khash_t(garrison)     *s_garrison_state_table;
static khash_t(garrisonable) *s_garrisonable_state_table;
static bool                   s_evict_on_lclick = false;
static vec_evict_t            s_evicting;
/* The units or garrisonables a tick looks at */
static vec_entity_t           s_due;

static char                   s_garrison_icon_path[512] = {0};
static struct nk_style_item   s_bg_style = {0};
static struct nk_color        s_font_clr = {0};
static bool                   s_show_ui = true;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

/* gu - garrison unit 
 * gb - garrisonable building
 */

static struct garrison_state *gu_state_get(uint32_t uid)
{
    khiter_t k = kh_get(garrison, s_garrison_state_table, uid);
    if(k == kh_end(s_garrison_state_table))
        return NULL;

    return &kh_value(s_garrison_state_table, k);
}

static bool gu_state_set(uint32_t uid, struct garrison_state gus)
{
    int status;
    khiter_t k = kh_put(garrison, s_garrison_state_table, uid, &status);
    if(status == -1 || status == 0)
        return false;
    kh_value(s_garrison_state_table, k) = gus;
    return true;
}

static void gu_state_remove(uint32_t uid)
{
    khiter_t k = kh_get(garrison, s_garrison_state_table, uid);
    if(k != kh_end(s_garrison_state_table))
        kh_del(garrison, s_garrison_state_table, k);
}

static struct garrisonable_state *gb_state_get(uint32_t uid)
{
    khiter_t k = kh_get(garrisonable, s_garrisonable_state_table, uid);
    if(k == kh_end(s_garrisonable_state_table))
        return NULL;

    return &kh_value(s_garrisonable_state_table, k);
}

static bool gb_state_set(uint32_t uid, struct garrisonable_state gus)
{
    int status;
    khiter_t k = kh_put(garrisonable, s_garrisonable_state_table, uid, &status);
    if(status == -1 || status == 0)
        return false;
    kh_value(s_garrisonable_state_table, k) = gus;
    return true;
}

static void gb_state_remove(uint32_t uid)
{
    khiter_t k = kh_get(garrisonable, s_garrisonable_state_table, uid);
    if(k != kh_end(s_garrisonable_state_table)) {
        struct garrisonable_state *gbs = &kh_value(s_garrisonable_state_table, k);
        vec_entity_destroy(&gbs->garrisoned);
        kh_del(garrisonable, s_garrisonable_state_table, k);
    }
}

/* The icon and the count with a dark outline each, to stand out from the ground with no plaque behind */
static void draw_plain_count(struct nk_context *ctx, const char *text)
{
    static const float offsets[][2] = {
        {-1.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, -1.0f}, {0.0f, 1.0f},
        {-1.0f, -1.0f}, {1.0f, -1.0f}, {-1.0f, 1.0f}, {1.0f, 1.0f},
    };
    struct nk_command_buffer *canvas = nk_window_get_canvas(ctx);
    const struct nk_user_font *font = ctx->style.font;
    struct nk_rect bounds = nk_window_get_bounds(ctx);
    const float icon = PLAIN_ICON_SZ;
    float x = bounds.x + 2.0f;
    float y = bounds.y + (bounds.h - icon) / 2.0f;
    float ty = bounds.y + (bounds.h - font->height) / 2.0f;
    float tw = font->width(font->userdata, font->height, text, strlen(text)) + 1.0f;

    for(int i = 0; i < ARR_SIZE(offsets); i++) {
        nk_draw_texpath(canvas, nk_rect(x + offsets[i][0], y + offsets[i][1], icon, icon),
            s_garrison_icon_path, PLAIN_OUTLINE_CLR);
        nk_draw_text_outlined(canvas, nk_rect(x + icon + 2.0f + offsets[i][0], ty + offsets[i][1], tw,
            font->height), text, strlen(text), font, nk_rgba(0, 0, 0, 0), PLAIN_OUTLINE_CLR, PLAIN_OUTLINE_CLR);
    }
    nk_draw_texpath(canvas, nk_rect(x, y, icon, icon), s_garrison_icon_path, nk_rgba(255, 255, 255, 255));
    nk_draw_text_outlined(canvas, nk_rect(x + icon + 2.0f, ty, tw, font->height), text, strlen(text),
        font, nk_rgba(0, 0, 0, 0), PLAIN_TEXT_CLR, PLAIN_OUTLINE_CLR);
}

/* The count of those in an object against its room under its top: on a
 * plaque, or plain as a store shows its goods */
static void count_plaque(struct nk_context *ctx, uint32_t uid, int current, int capacity, bool plain)
{
    struct obb obb;
    Entity_CurrentOBB(uid, &obb, true);
    if(!G_Fog_ObjExplored(G_GetPlayerControlledFactions(), uid, &obb))
        return;

    char name[256];
    pf_snprintf(name, sizeof(name), "__garrisonable__.%x", uid);

    const vec2_t vres = (vec2_t){1920, 1080};
    const vec2_t adj_vres = UI_ArAdjustedVRes(vres);

    vec2_t ss_pos = Entity_TopScreenPos(uid, adj_vres.x, adj_vres.y);
    const int width = COUNT_UI_W;
    const int height = COUNT_UI_H;
    const vec2_t pos = (vec2_t){ss_pos.x - width/2, ss_pos.y + COUNT_UI_DROP};
    const int flags = NK_WINDOW_NOT_INTERACTIVE | NK_WINDOW_BACKGROUND | NK_WINDOW_NO_SCROLLBAR;

    struct rect adj_bounds = UI_BoundsForAspectRatio(
        (struct rect){pos.x, pos.y, width, height}, 
        vres, adj_vres, ANCHOR_DEFAULT
    );
    if(!UI_RectInVres(adj_bounds, adj_vres))
        return;

    if(nk_begin_with_vres(ctx, name, 
        (struct nk_rect){adj_bounds.x, adj_bounds.y, adj_bounds.w, adj_bounds.h}, 
        flags, (struct nk_vec2i){adj_vres.x, adj_vres.y})) {

        char text[32];
        pf_snprintf(text, sizeof(text), "%d / %d", current, capacity);

        if(plain) {
            draw_plain_count(ctx, text);
        }else{
            nk_layout_row_begin(ctx, NK_STATIC, 24, 3);
            nk_layout_row_push(ctx, 24);
            nk_image_texpath(ctx, s_garrison_icon_path);

            nk_layout_row_push(ctx, 2);
            nk_spacing(ctx, 1);

            nk_layout_row_push(ctx, 72);
            nk_label_colored(ctx, text, NK_TEXT_ALIGN_LEFT | NK_TEXT_ALIGN_MIDDLE, s_font_clr);
        }
    }
    nk_end(ctx);
}

/* Whether the resource shows how many of its places are taken: one that
 * stands whole, and is the player's where it is anybody's */
static bool shows_places(uint32_t uid)
{
    uint32_t flags = G_FlagsGet(uid);
    if(!G_EntityExists(uid) || (flags & ENTITY_FLAG_ZOMBIE))
        return false;
    if((flags & ENTITY_FLAG_BUILDING) && !G_Building_IsCompleted(uid))
        return false;
    int faction = G_GetFactionID(uid);
    return faction == 0 || (G_GetPlayerControlledFactions() & (1 << faction));
}

static void on_update_ui(void *user, void *event)
{
    if(!s_show_ui)
        return;

    uint32_t uid;
    struct garrisonable_state gbs;
    struct nk_context *ctx = UI_GetContext();

    nk_style_push_style_item(ctx, &ctx->style.window.fixed_background, s_bg_style);

    kh_foreach(s_garrisonable_state_table, uid, gbs, {

        if(gbs.capacity == 0)
            continue;
        count_plaque(ctx, uid, gbs.current, gbs.capacity, false);
    });

    nk_style_pop_style_item(ctx);

    /* A resource with only so many places shows them with no plaque behind, as a store does its goods */
    nk_style_push_color(ctx, &ctx->style.window.background, nk_rgba(0, 0, 0, 0));
    nk_style_push_style_item(ctx, &ctx->style.window.fixed_background, nk_style_item_color(nk_rgba(0, 0, 0, 0)));
    vec_entity_t limited;
    vec_entity_init(&limited);
    G_Resource_GetAllLimited(&limited);
    for(int i = 0; i < vec_size(&limited); i++) {
        uid = vec_AT(&limited, i);
        if(shows_places(uid)) {
            count_plaque(ctx, uid, G_Harvester_PlacesHeld(uid, NULL_UID), G_Resource_GetMaxGatherers(uid), true);
        }
    }
    vec_entity_destroy(&limited);
    nk_style_pop_style_item(ctx);
    nk_style_pop_color(ctx);
}

static void filter_selection_garrison(const vec_entity_t *in_sel, vec_entity_t *out_sel)
{
    vec_entity_init(out_sel);
    for(int i = 0; i < vec_size(in_sel); i++) {

        uint32_t uid = vec_AT(in_sel, i);
        uint32_t flags = G_FlagsGet(uid);
        if(!(flags & ENTITY_FLAG_GARRISON))
            continue;
        vec_entity_push(out_sel, uid);
    }
}

static void garrison_selection(void)
{
    enum selection_type sel_type;
    const vec_entity_t *sel = G_Sel_Get(&sel_type);
    uint32_t target = G_Sel_GetHovered();

    if(sel_type != SELECTION_TYPE_PLAYER)
        return;

    vec_entity_t filtered;
    filter_selection_garrison(sel, &filtered);

    for(int i = 0; i < vec_size(&filtered); i++) {

        uint32_t curr = vec_AT(&filtered, i);
        if(G_Garrison_WantsIngredient(target)) {
            G_StopEntity(curr, true, true);
            G_Garrison_EnterAsIngredient(target, curr);
            G_NotifyOrderIssued(curr, true, true);
            continue;
        }
        G_Garrison_Enter(target, curr);
    }

    if(vec_size(&filtered) > 0) {
        Entity_Ping(target);
    }
    vec_entity_destroy(&filtered);
}

static void try_evict(vec2_t target)
{
    enum selection_type sel_type;
    const vec_entity_t *sel = G_Sel_Get(&sel_type);

    if(sel_type != SELECTION_TYPE_PLAYER)
        return;

    for(int i = 0; i < vec_size(sel); i++) {

        uint32_t curr = vec_AT(sel, i);
        uint32_t flags = G_FlagsGet(curr);
        if(!(flags & ENTITY_FLAG_GARRISONABLE))
            continue;
        G_Garrison_EvictAll(curr, target);
    }
}

static void on_mousedown(void *user, void *event)
{
    SDL_MouseButtonEvent *mouse_event = &(((SDL_Event*)event)->button);

    bool targeting = G_Garrison_InTargetMode();
    bool right = (mouse_event->button == SDL_BUTTON_RIGHT);
    bool left = (mouse_event->button == SDL_BUTTON_LEFT);
    bool evict = s_evict_on_lclick && left;
    s_evict_on_lclick = false;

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

    int action = G_CurrContextualAction();
    if(right && (action != CTX_ACTION_GARRISON))
        return;

    if(right) {
        garrison_selection(); 
        return;
    }

    vec3_t mouse_coord;
    if(!M_MinimapMouseMapCoords(s_map, &mouse_coord)
    && !M_Raycast_MouseIntersecCoord(&mouse_coord))
        return;
    try_evict((vec2_t){mouse_coord.x, mouse_coord.z});
}

static bool can_garrison(uint32_t uid, uint32_t target)
{
    struct garrison_state *gus = gu_state_get(uid);
    struct garrisonable_state *gbs = gb_state_get(target);
    assert(gus && gbs);
    if(gus->ingredient)
        return true;
    int capacity_left = gbs->capacity - gbs->current;
    return (capacity_left >= gus->capacity_consumed);
}

static void do_garrison(uint32_t uid, uint32_t target)
{
    struct garrison_state *gus = gu_state_get(uid);
    struct garrisonable_state *gbs = gb_state_get(target);
    assert(gus && gbs);

    /* Add the unit to the garrisonable's units */
    if(gus->ingredient) {
        gbs->ingredients++;
    }else{
        gbs->current += gus->capacity_consumed;
    }
    vec_entity_push(&gbs->garrisoned, uid);

    /* Remove the garrisoned unit from the game simulation */
    G_Sel_Remove(uid);
    gus->entered_from = G_Pos_GetXZ(uid);
    gus->has_entered_from = true;
    gus->state = STATE_GARRISONED;
    uint32_t flags = G_FlagsGet(uid);
    flags |= ENTITY_FLAG_GARRISONED;
    G_FlagsSet(uid, flags);
    G_Combat_StopAttack(uid);
    Move_Unblock(uid);
    G_Pos_Garrison(uid);
}

static bool adjacent(uint32_t unit, uint32_t garrisonable)
{
    uint32_t flags = G_FlagsGet(garrisonable);
    float unit_radius = G_GetSelectionRadius(unit);
    float garrisonable_radius = G_GetSelectionRadius(garrisonable);
    vec2_t unit_pos = G_Pos_GetXZ(unit);
    vec2_t garrisonable_pos = G_Pos_GetXZ(garrisonable);

    if(flags & ENTITY_FLAG_MOVABLE) {
        return M_NavObjAdjacentToDynamicWith(s_map, unit_pos, 
            unit_radius, garrisonable_pos, 
            garrisonable_radius + GARRISON_THRESHOLD_DIST);
    }else{
        struct obb obb;
        Entity_CurrentOBB(garrisonable, &obb, true);
        return M_NavObjAdjacentToStaticWith(s_map, unit_pos, 
            unit_radius + GARRISON_THRESHOLD_DIST, &obb);
    }
}

static int compare_due(const void *a, const void *b)
{
    uint32_t ua = *(const uint32_t*)a, ub = *(const uint32_t*)b;
    return (ua > ub) - (ua < ub);
}

/* A tick visits the units and the garrisonables in the order of their uids,
 * not of the tables' slots, which a load lays out afresh; only those in a
 * state the tick has work for, which are few
 */
static void due_sorted_garrisons(void)
{
    uint32_t uid;
    struct garrison_state *gu;
    vec_entity_reset(&s_due);
    kh_foreach_val_ptr(s_garrison_state_table, uid, gu, {
        if(gu->state == STATE_MOVING_TO_GARRISONABLE || gu->state == STATE_AWAITING_PICKUP) {
            vec_entity_push(&s_due, uid);
        }
    });
    if(vec_size(&s_due) > 1) {
        qsort(&vec_AT(&s_due, 0), vec_size(&s_due), sizeof(uint32_t), compare_due);
    }
}

static void due_sorted_garrisonables(void)
{
    uint32_t uid;
    struct garrisonable_state *gb;
    vec_entity_reset(&s_due);
    kh_foreach_val_ptr(s_garrisonable_state_table, uid, gb, {
        if(gb->state != STATE_IDLE) {
            vec_entity_push(&s_due, uid);
        }
    });
    if(vec_size(&s_due) > 1) {
        qsort(&vec_AT(&s_due, 0), vec_size(&s_due), sizeof(uint32_t), compare_due);
    }
}

static void on_20hz_tick(void *user, void *event)
{
    uint32_t uid;

    /* Process GARRISON entities */
    struct garrison_state *gu_state;
    due_sorted_garrisons();
    for(int i = 0; i < vec_size(&s_due); i++) {
        uid = vec_AT(&s_due, i);
        if(!(gu_state = gu_state_get(uid)))
            continue;
        switch(gu_state->state) {
        case STATE_GARRISONED:
        case STATE_NOT_GARRISONED:
            assert(!gu_state->target_rendevouz_issued);
            break;
        case STATE_MOVING_TO_GARRISONABLE: {
            if(Move_Still(uid)) {
                /* One gone into a workshop at its post is not at the door */
                if(!G_EntityExists(gu_state->target) || G_EntityIsZombie(gu_state->target)
                || (G_FlagsGet(uid) & ENTITY_FLAG_GARRISONED)) {
                    gu_state->target_rendevouz_issued = false;
                    gu_state->state = STATE_NOT_GARRISONED;
                    break;
                }
                float target_radius = G_GetSelectionRadius(uid);
                float garrison_thresh = target_radius * 1.5f;

                vec2_t ent_pos = G_Pos_GetXZ(uid);
                float ent_radius = G_GetSelectionRadius(uid);
                vec2_t target_pos = G_Pos_GetXZ(gu_state->target);
                enum nav_layer unit_layer = Entity_NavLayer(uid);
                enum nav_layer target_layer = Entity_NavLayer(gu_state->target);

                if(adjacent(uid, gu_state->target) && gu_state->wait_ticks > 0) {

                    if(!can_garrison(uid, gu_state->target)) {
                        gu_state->target_rendevouz_issued = false;
                        gu_state->state = STATE_NOT_GARRISONED;
                        break;
                    }
                    do_garrison(uid, gu_state->target); 
                    gu_state->wait_ticks = 0;
                    gu_state->target_rendevouz_issued = false;
                    gu_state->state = STATE_GARRISONED;
                    break;
                }

                struct garrisonable_state *target_state = gb_state_get(gu_state->target);
                /* We were not able to reach the garrisonable target 
                 */
                if(!target_state) {
                    gu_state->wait_ticks = 0;
                    gu_state->target_rendevouz_issued = false;
                    gu_state->state = STATE_NOT_GARRISONED;
                    break;
                }
                if(target_state->state == STATE_MOVING_TO_PICKUP_POINT) {
                    gu_state->wait_ticks = 0;
                    gu_state->state = STATE_AWAITING_PICKUP;
                    break;
                }
                /* Wait a few ticks to allow any transient conditions 
                 * to settle and avoid any ping-pong behaviour.
                 */
                gu_state->wait_ticks++;
                if(gu_state->wait_ticks < GARRISON_WAIT_TICKS)
                    break;

                /* The transport is stopped, possibly due to a new command
                 * from the player.
                 */
                if(target_state->state == STATE_IDLE && gu_state->approaches < MAX_APPROACHES) {
                    /* If it is reachable, retry going to its' location 
                     */
                    if(M_NavIsAdjacentToIsland(s_map, unit_layer, target_pos, 
                        garrison_thresh + GARRISON_THRESHOLD_DIST, ent_pos)) {
                        gu_state->wait_ticks = 0;
                        gu_state->approaches++;
                        garrison_enter(gu_state->target, uid);
                        break;
                    }
                }
                /* Otherwise, call it quits.
                 */
                gu_state->wait_ticks = 0;
                gu_state->target_rendevouz_issued = false;
                gu_state->state = STATE_NOT_GARRISONED;
            }
            break;
        }
        case STATE_AWAITING_PICKUP: {
            struct garrisonable_state *target_state = gb_state_get(gu_state->target);
            if(!target_state) {
                gu_state->target_rendevouz_issued = false;
                gu_state->state = STATE_NOT_GARRISONED;
                break;
            }
            if(target_state->state == STATE_IDLE) {
                gu_state->state = STATE_MOVING_TO_GARRISONABLE;
                break;
            }
            break;
        }
        default: assert(0);
        }
    }

    /* Process GARRISONABLE entities */
    struct garrisonable_state *gb_state;
    due_sorted_garrisonables();
    for(int i = 0; i < vec_size(&s_due); i++) {
        uid = vec_AT(&s_due, i);
        if(!(gb_state = gb_state_get(uid)))
            continue;

        enum nav_layer garrisonable_layer = Entity_NavLayer(uid);
        float garrisonable_radius = G_GetSelectionRadius(uid);
        vec2_t garrisonable_pos = G_Pos_GetXZ(uid);

        switch(gb_state->state) {
        case STATE_IDLE:
            break;
        case STATE_MOVING_TO_PICKUP_POINT: {

            vec2_t delta;
            PFM_Vec2_Sub(&gb_state->rendevouz_point_transport, &garrisonable_pos, &delta);
            const float tolerance = garrisonable_radius * 1.5f;

            if(Move_Still(uid)) {

                if(M_NavIsMaximallyClose(s_map, garrisonable_layer, garrisonable_pos, 
                    gb_state->rendevouz_point_transport, tolerance)
                    || PFM_Vec2_Len(&delta) <= tolerance){
                    gb_state->state = STATE_IDLE;
                    gb_state->wait_ticks = 0;
                    break;
                }
                gb_state->wait_ticks++;
                if(gb_state->wait_ticks == GARRISONABLE_WAIT_TICKS) {
                    Move_SetDest(uid, gb_state->rendevouz_point_transport, false);
                }
            }
            break;
        }
        case STATE_MOVING_TO_DROPOFF_POINT: {

            uint32_t garrisonable_flags = G_FlagsGet(uid);
            enum nav_layer garrisonable_layer = Entity_NavLayer(uid);
            float garrisonable_radius = G_GetSelectionRadius(uid);
            vec2_t garrisonable_pos = G_Pos_GetXZ(uid);

            uint32_t first = vec_AT(&gb_state->garrisoned, 0);
            enum nav_layer target_layer = Entity_NavLayer(first);

            vec2_t delta;
            PFM_Vec2_Sub(&gb_state->rendevouz_point_transport, &garrisonable_pos, &delta);
            const float tolerance = garrisonable_radius * 1.5f;

            if(Move_Still(uid)) {

                if((garrisonable_flags & ENTITY_FLAG_AIR)
                && (M_NavIsMaximallyClose(s_map, garrisonable_layer, garrisonable_pos,
                    gb_state->evict_target, tolerance + GARRISON_BUFFER_DIST)
                    || PFM_Vec2_Len(&delta) < tolerance + GARRISON_BUFFER_DIST)) {

                    gb_state->state = STATE_IDLE;
                    gb_state->wait_ticks = 0;
                    G_Garrison_EvictAll(uid, gb_state->evict_target);
                    break;
                }

                if((garrisonable_flags & ENTITY_FLAG_WATER)
                && M_NavIsAdjacentToIsland(s_map, target_layer, garrisonable_pos,
                    tolerance + GARRISON_BUFFER_DIST, gb_state->evict_target)){

                    gb_state->state = STATE_IDLE;
                    gb_state->wait_ticks = 0;
                    G_Garrison_EvictAll(uid, gb_state->evict_target);
                    break;
                }
                gb_state->wait_ticks++;
                if(gb_state->wait_ticks == GARRISONABLE_WAIT_TICKS) {
                    /* Retry */
                    gb_state->wait_ticks = 0;
                    Move_SetDest(uid, gb_state->evict_target, false);
                }
            }
            break;
        }
        default: assert(0);
        }
    }
}

static bool compare_uids(uint32_t *a, uint32_t *b)
{
    return *a == *b;
}

static bool compare_evict_work(struct evict_work *a, struct evict_work *b)
{
    return a->uid == b->uid;
}

static struct result evict_task(void *arg)
{
    ASSERT_IN_MAIN_THREAD();

    struct evict_work *work = arg;
    struct garrisonable_state *gbs = gb_state_get(work->uid);
    if(!gbs)
        goto out;

    vec_evict_push(&s_evicting, *work);

    struct garrisonable_state copy = *gbs;
    for(int i = 0; i < vec_size(&copy.garrisoned); i++) {
        uint32_t curr = vec_AT(&copy.garrisoned, i);
        G_Garrison_Evict(work->uid, curr, work->target);
        Task_Sleep(EVICT_DELAY_MS);
    }

    int idx = vec_evict_indexof(&s_evicting, *work, compare_evict_work);
    if(idx != -1) {
        vec_evict_del(&s_evicting, idx);
    }

out:
    PF_FREE(arg);
    return NULL_RESULT;
}

static bool transport_move(uint32_t garrisonable, vec2_t target)
{
    struct garrisonable_state *gbs = gb_state_get(garrisonable);
    if(!gbs)
        return false;

    if(vec_size(&gbs->garrisoned) == 0)
        return false;

    uint32_t first = vec_AT(&gbs->garrisoned, 0);
    enum nav_layer target_layer = Entity_NavLayer(first);
    enum nav_layer transport_layer = Entity_NavLayer(garrisonable);

    vec2_t garrisonable_pos = G_Pos_GetXZ(garrisonable);
    float garrisonable_radius = G_GetSelectionRadius(garrisonable);
    uint32_t garrisonable_flags = G_FlagsGet(garrisonable);
    uint32_t unit_flags = G_FlagsGet(first);

    /* For water/air transports, the transport should first 
     * come adjacent to the targeted "island" and only subsequently
     * evict the units.
     */
    bool water_transport_should_rendevouz = 
         ((garrisonable_flags & (ENTITY_FLAG_WATER | ENTITY_FLAG_MOVABLE)) == (ENTITY_FLAG_WATER | ENTITY_FLAG_MOVABLE))
     &&  !(unit_flags & ENTITY_FLAG_WATER);

    bool air_transport_should_rendevouz = 
         ((garrisonable_flags & (ENTITY_FLAG_AIR | ENTITY_FLAG_MOVABLE)) == (ENTITY_FLAG_AIR | ENTITY_FLAG_MOVABLE))
     &&  !(unit_flags & ENTITY_FLAG_AIR);

    vec2_t delta;
    PFM_Vec2_Sub(&target, &garrisonable_pos, &delta);
    float distance = PFM_Vec2_Len(&delta);
    float tolerance = garrisonable_radius * 1.5f;

    if((water_transport_should_rendevouz
        && !M_NavIsAdjacentToIsland(s_map, target_layer, garrisonable_pos, tolerance, target)) 
    || (air_transport_should_rendevouz
        && (!M_NavIsMaximallyClose(s_map, transport_layer, garrisonable_pos, target, tolerance)
            && distance > tolerance))) {

        if(gbs->state == STATE_MOVING_TO_DROPOFF_POINT) {

            vec2_t delta;
            PFM_Vec2_Sub(&gbs->evict_target, &target, &delta);
            if(PFM_Vec2_Len(&delta) < EPSILON)
                return false;
        }

        gbs->state = STATE_MOVING_TO_DROPOFF_POINT;
        gbs->evict_target = target;

        G_StopEntity(garrisonable, true, false);
        Move_SetDest(garrisonable, target, false);
        return true;
    }
    return false;
}

static bool save_color(struct nk_color clr, SDL_RWops *stream)
{
    struct attr clr_r = (struct attr){
        .type = TYPE_INT,
        .val.as_int = clr.r
    };
    CHK_TRUE_RET(Attr_Write(stream, &clr_r, "clr_r"));

    struct attr clr_g = (struct attr){
        .type = TYPE_INT,
        .val.as_int = clr.g
    };
    CHK_TRUE_RET(Attr_Write(stream, &clr_g, "clr_g"));

    struct attr clr_b = (struct attr){
        .type = TYPE_INT,
        .val.as_int = clr.b
    };
    CHK_TRUE_RET(Attr_Write(stream, &clr_b, "clr_b"));

    struct attr clr_a = (struct attr){
        .type = TYPE_INT,
        .val.as_int = clr.a
    };
    CHK_TRUE_RET(Attr_Write(stream, &clr_a, "clr_a"));

    return true;
}

static bool load_color(struct nk_color *out, SDL_RWops *stream)
{
    struct attr attr;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->r = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->g = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->b = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->a = attr.val.as_int;

    return true;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

static void get_units(uint32_t garrisonable, bool ingredients, vec_entity_t *out)
{
    struct garrisonable_state *gbs = gb_state_get(garrisonable);
    if(!gbs)
        return;
    for(int i = 0; i < vec_size(&gbs->garrisoned); i++) {
        uint32_t unit = vec_AT(&gbs->garrisoned, i);
        struct garrison_state *gus = gu_state_get(unit);
        if(!gus || gus->ingredient != ingredients)
            continue;
        vec_entity_push(out, unit);
    }
}

bool G_Garrison_Init(const struct map *map)
{
    if((s_garrison_state_table = kh_init(garrison)) == NULL)
        goto fail_garrison;
    if((s_garrisonable_state_table = kh_init(garrisonable)) == NULL)
        goto fail_garrisonable;
    vec_evict_init(&s_evicting);
    vec_entity_init(&s_due);

    struct nk_context ctx;
    nk_style_default(&ctx);
    s_bg_style = ctx.style.window.fixed_background;
    s_font_clr = ctx.style.text.color;

    E_Global_Register(EVENT_UPDATE_UI, on_update_ui, NULL, 
        G_RUNNING | G_PAUSED_UI_RUNNING | G_PAUSED_FULL);
    E_Global_Register(SDL_MOUSEBUTTONDOWN, on_mousedown, NULL, G_RUNNING);
    E_Global_Register(EVENT_20HZ_TICK, on_20hz_tick, NULL, G_RUNNING);

    s_map = map;
    return true;

fail_garrisonable:
    kh_destroy(garrison, s_garrison_state_table);
fail_garrison:
    return false;
}

void G_Garrison_Shutdown(void)
{
    E_Global_Unregister(EVENT_20HZ_TICK, on_20hz_tick);
    E_Global_Unregister(SDL_MOUSEBUTTONDOWN, on_mousedown);
    E_Global_Unregister(EVENT_UPDATE_UI, on_update_ui);
    vec_evict_destroy(&s_evicting);
    vec_entity_destroy(&s_due);
    kh_destroy(garrisonable, s_garrisonable_state_table);
    kh_destroy(garrison, s_garrison_state_table);
}

bool G_Garrison_AddGarrison(uint32_t uid)
{
    struct garrison_state gus;
    gus.capacity_consumed = 1;
    gus.target = NULL_UID;
    gus.target_rendevouz_issued = false;
    gus.state = STATE_NOT_GARRISONED;
    gus.wait_ticks = 0;
    gus.approaches = 0;
    gus.ingredient = false;
    gus.entered_from = (vec2_t){0};
    gus.has_entered_from = false;
    return gu_state_set(uid, gus);
}

void G_Garrison_RemoveGarrison(uint32_t uid)
{
    struct garrison_state *gus = gu_state_get(uid);
    if(!gus)
        return;

    struct garrisonable_state *gbs = gb_state_get(gus->target);
    if(gus->state == STATE_GARRISONED && gbs) {
        int idx = vec_entity_indexof(&gbs->garrisoned, uid, compare_uids);
        if(idx != -1) {
            vec_entity_del(&gbs->garrisoned, idx);
            if(gus->ingredient) {
                gbs->ingredients--;
            }else{
                gbs->current -= gus->capacity_consumed;
            }
        }
    }
    gu_state_remove(uid);
}

bool G_Garrison_AddGarrisonable(uint32_t uid)
{
    struct garrisonable_state gbs;
    gbs.state = STATE_IDLE;
    gbs.wait_ticks = 0;
    gbs.capacity = 0;
    gbs.current = 0;
    gbs.ingredients = 0;
    gbs.wants_ingredient = false;
    vec_entity_init(&gbs.garrisoned);
    return gb_state_set(uid, gbs);
}

void G_Garrison_RemoveGarrisonable(uint32_t uid)
{
    struct garrisonable_state *gbs = gb_state_get(uid);
    if(!gbs)
        return;
    vec_entity_destroy(&gbs->garrisoned);
    gb_state_remove(uid);
}

void G_Garrison_SetCapacityConsumed(uint32_t uid, int capacity)
{
    struct garrison_state *gus = gu_state_get(uid);
    assert(gus);
    gus->capacity_consumed = capacity;
}

int G_Garrison_GetCapacityConsumed(uint32_t uid)
{
    struct garrison_state *gus = gu_state_get(uid);
    assert(gus);
    return gus->capacity_consumed;
}

void G_Garrison_SetGarrisonableCapacity(uint32_t uid, int capacity)
{
    struct garrisonable_state *gbs = gb_state_get(uid);
    assert(gbs);
    gbs->capacity = capacity;
}

int G_Garrison_GetGarrisonableCapacity(uint32_t uid)
{
    struct garrisonable_state *gbs = gb_state_get(uid);
    assert(gbs);
    return gbs->capacity;
}

int G_Garrison_GetCurrentGarrisoned(uint32_t uid)
{
    struct garrisonable_state *gbs = gb_state_get(uid);
    assert(gbs);
    return gbs->current;
}

bool G_Garrison_EnterAsIngredient(uint32_t garrisonable, uint32_t unit)
{
    struct garrisonable_state *gbs = gb_state_get(garrisonable);
    struct garrison_state *gus = gu_state_get(unit);
    if(!gbs || !gus)
        return false;
    if(gus->state == STATE_GARRISONED)
        return false;
    /* The work it was about must not steer it away from the door */
    uint32_t flags = G_FlagsGet(unit);
    if(flags & ENTITY_FLAG_HARVESTER) {
        G_Harvester_Stop(unit);
    }
    if(flags & ENTITY_FLAG_BUILDER) {
        G_Builder_Stop(unit);
    }
    if(G_Duty_Kind(unit) != DUTY_INGREDIENT) {
        G_Duty_End(unit, NULL);
    }
    gus->approaches = 0;
    if(!garrison_enter(garrisonable, unit))
        return false;
    gus->ingredient = true;
    G_Duty_Set(unit, DUTY_INGREDIENT, garrisonable, NULL, DUTY_BY_PLAYER);
    return true;
}

void G_Garrison_SetWantsIngredient(uint32_t garrisonable, bool wants)
{
    struct garrisonable_state *gbs = gb_state_get(garrisonable);
    if(gbs) {
        gbs->wants_ingredient = wants;
    }
}

bool G_Garrison_WantsIngredient(uint32_t garrisonable)
{
    struct garrisonable_state *gbs = gb_state_get(garrisonable);
    return gbs && gbs->wants_ingredient;
}

bool G_Garrison_Enter(uint32_t garrisonable, uint32_t unit)
{
    struct garrison_state *gus = gu_state_get(unit);
    if(gus && gus->state != STATE_GARRISONED) {
        gus->ingredient = false;
        gus->approaches = 0;
    }
    return garrison_enter(garrisonable, unit);
}

static bool garrison_enter(uint32_t garrisonable, uint32_t unit)
{
    /* In cases where land units are ordered inside a water-based transport, the 
     * transport should "automatically" go to the shore to pick up the units
     */
    struct garrisonable_state *gbs = gb_state_get(garrisonable);
    struct garrison_state *gus = gu_state_get(unit);
    assert(gbs && gus);

    vec2_t unit_pos = G_Pos_GetXZ(unit);
    enum nav_layer unit_layer = Entity_NavLayer(unit);
    uint32_t unit_flags = G_FlagsGet(unit);

    uint32_t garrisonable_flags = G_FlagsGet(garrisonable);
    vec2_t garrisonable_pos = G_Pos_GetXZ(garrisonable);
    enum nav_layer garrisonable_layer = Entity_NavLayer(garrisonable);
    float garrisonable_radius = G_GetSelectionRadius(garrisonable);

    bool has_rendevouz_point = false;
    vec2_t rendevouz_point;
    vec2_t rendevouz_point_transport;

    bool water_transport_should_rendevouz = 
         ((garrisonable_flags & (ENTITY_FLAG_WATER | ENTITY_FLAG_MOVABLE)) == (ENTITY_FLAG_WATER | ENTITY_FLAG_MOVABLE))
     &&  !(unit_flags & ENTITY_FLAG_WATER);

    bool air_transport_should_rendevouz = 
         ((garrisonable_flags & (ENTITY_FLAG_AIR | ENTITY_FLAG_MOVABLE)) == (ENTITY_FLAG_AIR | ENTITY_FLAG_MOVABLE))
     &&  !(unit_flags & ENTITY_FLAG_AIR);

    if(water_transport_should_rendevouz || air_transport_should_rendevouz) {

        if(M_NavIsAdjacentToIsland(s_map, unit_layer, garrisonable_pos,
            garrisonable_radius * 1.5f, unit_pos)) {

            G_StopEntity(garrisonable, true, false);

        }else if(gbs->state == STATE_MOVING_TO_PICKUP_POINT) {

            rendevouz_point = gbs->rendevouz_point_unit;
            rendevouz_point_transport = gbs->rendevouz_point_transport;
            has_rendevouz_point = true;
        }else{

            rendevouz_point = M_NavClosestPointAdjacentToIsland(s_map, 
                garrisonable_pos, unit_pos, unit_layer);
            rendevouz_point_transport = M_NavClosestReachableDest(s_map, garrisonable_layer, 
                garrisonable_pos, rendevouz_point);

            vec2_t delta;
            PFM_Vec2_Sub(&rendevouz_point_transport, &garrisonable_pos, &delta);
            const float tolerance = garrisonable_radius * 1.5f;

            if(!M_NavIsMaximallyClose(s_map, garrisonable_layer, garrisonable_pos, 
                rendevouz_point_transport, tolerance)
                && (PFM_Vec2_Len(&delta) > tolerance)){
                has_rendevouz_point = true;
            }
        }
    }

    if(has_rendevouz_point && !gus->target_rendevouz_issued) {
        G_StopEntity(garrisonable, true, false);
        Move_SetDest(garrisonable, rendevouz_point, false);

        gbs->state = STATE_MOVING_TO_PICKUP_POINT;
        gbs->rendevouz_point_unit = rendevouz_point;
        gbs->rendevouz_point_transport = rendevouz_point_transport;
    }

    gus->target = garrisonable;
    gus->target_rendevouz_issued = true;
    gus->state = STATE_MOVING_TO_GARRISONABLE;

    vec2_t unit_target_pos = garrisonable_pos;
    if(has_rendevouz_point) {
        unit_target_pos = rendevouz_point;
    }

    G_StopEntity(unit, false, false);
    if(M_NavLocationsReachable(s_map, unit_layer, unit_pos, garrisonable_pos)) {
        Move_SetSurroundEntity(unit, garrisonable);
    }else{
        Move_SetDest(unit, unit_target_pos, false);
    }
    return true;
}

bool G_Garrison_Evict(uint32_t garrisonable, uint32_t unit, vec2_t target)
{
    struct garrison_state *gus = gu_state_get(unit);
    if(!gus)
        return false;

    struct garrisonable_state *gbs = gb_state_get(garrisonable);
    if(!gbs)
        return false;

    int idx = vec_entity_indexof(&gbs->garrisoned, unit, compare_uids);
    if(idx == -1)
        return false;

    enum nav_layer target_layer = Entity_NavLayer(unit);
    vec2_t garrisonable_pos = G_Pos_GetXZ(garrisonable);
    float garrisonable_radius = G_GetSelectionRadius(garrisonable);
    uint32_t garrisonable_flags = G_FlagsGet(garrisonable);
    uint32_t unit_flags = G_FlagsGet(unit);

    vec2_t closest;
    if(!(gus->has_entered_from && M_NavClosestReachableAdjacentPos(s_map, target_layer, 
        gus->entered_from, garrisonable, true, &closest))
    && !M_NavClosestPathable(s_map, target_layer, garrisonable_pos, &closest))
        return false;

    /* Check if we are able to evict the unit */
    if(garrisonable_flags & ENTITY_FLAG_BUILDING) {

        struct obb obb;
        Entity_CurrentOBB(garrisonable, &obb, true);
        if(!M_NavObjAdjacentToStaticWith(s_map, closest, GARRISON_THRESHOLD_DIST, &obb))
            return false;
    }else{

        vec2_t delta;
        PFM_Vec2_Sub(&closest, &garrisonable_pos, &delta);
        float distance = PFM_Vec2_Len(&delta);

        float garrisonable_radius = G_GetSelectionRadius(garrisonable);
        float unit_radius = G_GetSelectionRadius(unit);
        float threshold = garrisonable_radius + unit_radius + GARRISON_THRESHOLD_DIST;
        if(distance > threshold)
            return false;
    }

    /* Now it is certain that eviction can take place */
    vec_entity_del(&gbs->garrisoned, idx);
    if(gus->ingredient) {
        gbs->ingredients--;
        G_Duty_End(unit, "evicted");
    }else{
        gbs->current -= gus->capacity_consumed;
    }
    gus->state = STATE_NOT_GARRISONED;
    gus->ingredient = false;

    /* Place the evicted unit at the closest location and issue it a move order */
    uint32_t flags = G_FlagsGet(unit);
    flags &= ~ENTITY_FLAG_GARRISONED;
    G_FlagsSet(unit, flags);

    vec3_t pos = (vec3_t){
        closest.x,
        M_HeightAtPoint(s_map, closest),
        closest.z
    };

    G_Pos_Ungarrison(unit, pos);
    Move_BlockAt(unit, pos);
    Move_SetDest(unit, target, false);

    return true;
}

void G_Garrison_SpillDefenders(uint32_t garrisonable, vec_entity_t *out_left)
{
    struct garrisonable_state *gbs = gb_state_get(garrisonable);
    if(!gbs)
        return;
    vec_entity_t defenders;
    vec_entity_init(&defenders);
    get_units(garrisonable, false, &defenders);

    vec2_t centre = G_Pos_GetXZ(garrisonable);
    float reach = G_GetSelectionRadius(garrisonable) + SPILL_REACH;
    vec2_t taken[MAX_SPILL_TILES];
    int ntaken = 0;

    for(int i = 0; i < vec_size(&defenders); i++) {

        uint32_t unit = vec_AT(&defenders, i);
        struct garrison_state *gus = gu_state_get(unit);
        /* From where it went in, so that it comes out on the land it came from */
        vec2_t from = (gus && gus->has_entered_from) ? gus->entered_from : centre;
        vec2_t tiles[MAX_SPILL_TILES];
        int ntiles = M_NavClosestConnectedPathableTiles(s_map, Entity_NavLayer(unit), from, tiles,
            MAX_SPILL_TILES, reach + (gus && gus->has_entered_from ? reach : 0.0f));

        int pick = -1;
        float best = INFINITY;
        for(int j = 0; j < ntiles; j++) {
            bool used = false;
            for(int t = 0; t < ntaken && !used; t++) {
                used = (fabsf(taken[t].x - tiles[j].x) < EPSILON && fabsf(taken[t].z - tiles[j].z) < EPSILON);
            }
            if(used)
                continue;
            vec2_t delta;
            PFM_Vec2_Sub(&tiles[j], &centre, &delta);
            float dist = PFM_Vec2_Len(&delta);
            if(dist > reach || dist >= best)
                continue;
            best = dist;
            pick = j;
        }
        if(pick < 0 || ntaken == MAX_SPILL_TILES) {
            vec_entity_push(out_left, unit);
            continue;
        }
        taken[ntaken++] = tiles[pick];

        int idx = vec_entity_indexof(&gbs->garrisoned, unit, compare_uids);
        if(idx >= 0) {
            vec_entity_del(&gbs->garrisoned, idx);
        }
        if(gus) {
            gbs->current -= gus->capacity_consumed;
            gus->state = STATE_NOT_GARRISONED;
        }
        G_FlagsSet(unit, G_FlagsGet(unit) & ~ENTITY_FLAG_GARRISONED);
        vec3_t pos = (vec3_t){tiles[pick].x, M_HeightAtPoint(s_map, tiles[pick]), tiles[pick].z};
        G_Pos_Ungarrison(unit, pos);
        Move_BlockAt(unit, pos);
    }
    vec_entity_destroy(&defenders);
}

bool G_Garrison_EvictAll(uint32_t garrisonable, vec2_t target)
{
    if(transport_move(garrisonable, target))
        return true;
    struct evict_work *work = PF_MALLOC(sizeof(struct evict_work));
    if(!work)
        return false;
    work->uid = garrisonable;
    work->target = target;
    work->tid = Sched_Create(16, evict_task, work, 
        "garrison::evict_task", NULL, TASK_MAIN_THREAD_PINNED | TASK_BIG_STACK);
    if(work->tid == NULL_TID) {
        PF_FREE(work);
        return false;
    }
    Sched_RunSync(work->tid);
    return true;
}

void G_Garrison_SetFontColor(const struct nk_color *clr)
{
    s_font_clr = *clr;
}

void G_Garrison_SetIcon(const char *path)
{
    size_t len = strlen(path) + 1;
    size_t buffsize = sizeof(s_garrison_icon_path);
    size_t copysize = len < buffsize ? len : buffsize;
    pf_strlcpy(s_garrison_icon_path, path, copysize);
}

void G_Garrison_SetBackgroundStyle(const struct nk_style_item *item)
{
    s_bg_style = *item;
}

void G_Garrison_SetShowUI(bool show)
{
    s_show_ui = show;
}

float G_Garrison_UIBottom(uint32_t uid)
{
    if(!s_show_ui)
        return 0.0f;
    struct garrisonable_state *gbs = gb_state_get(uid);
    if(!gbs || gbs->capacity == 0)
        return 0.0f;
    return COUNT_UI_DROP + COUNT_UI_H;
}

int G_Garrison_CurrContextualAction(void)
{
    uint32_t hovered = G_Sel_GetHovered();
    if(!G_EntityExists(hovered))
        return CTX_ACTION_NONE;

    if(M_MouseOverMinimap(s_map))
        return CTX_ACTION_NONE;

    if(!(G_FlagsGet(hovered) & ENTITY_FLAG_GARRISONABLE))
        return CTX_ACTION_NONE;

    int mouse_x, mouse_y;
    Input_GetMouseState(&mouse_x, &mouse_y);
    if(S_UI_MouseOverWindow(mouse_x, mouse_y))
        return CTX_ACTION_NONE;

    enum selection_type sel_type;
    const vec_entity_t *sel = G_Sel_Get(&sel_type);

    vec_entity_t filtered;
    filter_selection_garrison(sel, &filtered);

    if(vec_size(&filtered) == 0 || sel_type != SELECTION_TYPE_PLAYER) {
        vec_entity_destroy(&filtered);
        return CTX_ACTION_NONE;
    }

    uint32_t first = vec_AT(&filtered, 0);
    if(G_GetFactionID(hovered) != G_GetFactionID(first)) {
        vec_entity_destroy(&filtered);
        return CTX_ACTION_NONE;
    }

    vec_entity_destroy(&filtered);
    return CTX_ACTION_GARRISON;
}

bool G_Garrison_InTargetMode(void)
{
    return s_evict_on_lclick;
}

void G_Garrison_SetEvictOnLeftClick(void)
{
    s_evict_on_lclick = true;
}

void G_Garrison_Stop(uint32_t uid)
{
    ASSERT_IN_MAIN_THREAD();

    uint32_t flags = G_FlagsGet(uid);
    if(flags & ENTITY_FLAG_GARRISON) {
        struct garrison_state *gus = gu_state_get(uid);
        assert(gus);
        if(gus->state != STATE_GARRISONED) {
            gus->target_rendevouz_issued = false;
            gus->state = STATE_NOT_GARRISONED;
            gus->wait_ticks = 0;
        }
    }
    if(flags & ENTITY_FLAG_GARRISONABLE) {
        struct garrisonable_state *gbs = gb_state_get(uid);
        assert(gbs);
        gbs->state = STATE_IDLE;
        gbs->wait_ticks = 0;
    }
}

void G_Garrison_GetUnits(uint32_t uid, vec_entity_t *out)
{
    struct garrisonable_state *gbs = gb_state_get(uid);
    assert(gbs);
    vec_entity_copy(out, &gbs->garrisoned);
}

void G_Garrison_GetDefenders(uint32_t uid, vec_entity_t *out)
{
    get_units(uid, false, out);
}

void G_Garrison_GetIngredients(uint32_t uid, vec_entity_t *out)
{
    get_units(uid, true, out);
}

size_t G_Garrison_DebugDesc(uint32_t uid, char *out, size_t len)
{
    struct garrison_state *gus = gu_state_get(uid);
    if(!gus)
        return pf_snprintf(out, len, "none");
    bool near = G_EntityExists(gus->target) && gb_state_get(gus->target) && adjacent(uid, gus->target);
    struct garrisonable_state *gbs = gb_state_get(gus->target);
    return pf_snprintf(out, len, "state=%d target=%u wait=%d approaches=%d ingredient=%d adjacent=%d holder=%d",
        (int)gus->state, gus->target, gus->wait_ticks, gus->approaches, (int)gus->ingredient, (int)near,
        gbs ? (int)gbs->state : -1);
}

bool G_Garrison_IsIngredient(uint32_t uid)
{
    struct garrison_state *gus = gu_state_get(uid);
    return gus && gus->ingredient && gus->state != STATE_NOT_GARRISONED;
}

bool G_Garrison_EjectIngredients(uint32_t garrisonable)
{
    struct garrisonable_state *gbs = gb_state_get(garrisonable);
    if(!gbs)
        return false;

    vec_entity_t ingredients;
    vec_entity_init(&ingredients);
    get_units(garrisonable, true, &ingredients);

    vec2_t pos = G_Pos_GetXZ(garrisonable);
    bool ret = true;
    for(int i = 0; i < vec_size(&ingredients); i++) {
        uint32_t unit = vec_AT(&ingredients, i);
        ret &= G_Garrison_Evict(garrisonable, unit, pos);
    }
    vec_entity_destroy(&ingredients);
    return ret;
}

void G_Garrison_ClearGarrison(uint32_t uid)
{
    struct garrisonable_state *gbs = gb_state_get(uid);
    assert(gbs);
    vec_entity_reset(&gbs->garrisoned);
    gbs->current = 0;
    gbs->ingredients = 0;
}

uint64_t G_Garrison_DetHash(const char *dump)
{
    uint64_t sum = 0;
    uint32_t uid;
    struct garrison_state *gus;
    kh_foreach_val_ptr(s_garrison_state_table, uid, gus, {
        uint64_t h = h64_mix(H64_SEED, uid);
        h = h64_mix(h, (uint32_t)gus->capacity_consumed);
        h = h64_mix(h, gus->target);
        h = h64_mix(h, gus->target_rendevouz_issued);
        h = h64_mix(h, gus->state);
        h = h64_mix(h, (uint32_t)gus->wait_ticks);
        h = h64_mix(h, (uint32_t)gus->approaches);
        h = h64_mix(h, gus->ingredient);
        h = h64_mix(h, gus->has_entered_from);
        if(gus->has_entered_from) {
            h = h64_mix_vec2(h, gus->entered_from);
        }
        sum += h64_final(h);
        if(dump) {
            printf("%s %u consumed %d target %u issued %d state %d wait %d approaches %d ingredient %d\n", dump,
                uid, gus->capacity_consumed, gus->target, gus->target_rendevouz_issued, gus->state,
                gus->wait_ticks, gus->approaches, gus->ingredient);
        }
    });
    struct garrisonable_state *gbs;
    kh_foreach_val_ptr(s_garrisonable_state_table, uid, gbs, {
        uint64_t h = h64_mix(h64_mix(H64_SEED, 1), uid);
        h = h64_mix(h, gbs->state);
        h = h64_mix(h, (uint32_t)gbs->wait_ticks);
        h = h64_mix(h, (uint32_t)gbs->capacity);
        h = h64_mix(h, (uint32_t)gbs->current);
        h = h64_mix(h, (uint32_t)gbs->ingredients);
        h = h64_mix(h, gbs->wants_ingredient);
        for(int i = 0; i < vec_size(&gbs->garrisoned); i++) {
            h = h64_mix(h, vec_AT(&gbs->garrisoned, i));
        }
        sum += h64_final(h);
        if(dump) {
            printf("%s holder %u state %d wait %d capacity %d current %d ingredients %d wants %d n %d\n", dump,
                uid, gbs->state, gbs->wait_ticks, gbs->capacity, gbs->current, gbs->ingredients,
                gbs->wants_ingredient, (int)vec_size(&gbs->garrisoned));
        }
    });
    return h64_final(h64_mix(sum, kh_size(s_garrison_state_table)));
}

bool G_Garrison_SaveState(struct SDL_RWops *stream)
{
    struct attr num_ents = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_garrison_state_table)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_ents, "num_ents"));
    Sched_TryYield();

    uint32_t key;
    struct garrison_state curr_gus;
    struct garrisonable_state curr_gbs;

    kh_foreach(s_garrison_state_table, key, curr_gus, {

        struct attr uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = key
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid, "uid"));

        struct attr cap_consumed = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_gus.capacity_consumed
        };
        CHK_TRUE_RET(Attr_Write(stream, &cap_consumed, "capacity_consumed"));

        struct attr target = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_gus.target
        };
        CHK_TRUE_RET(Attr_Write(stream, &target, "target"));

        struct attr target_issued = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr_gus.target_rendevouz_issued
        };
        CHK_TRUE_RET(Attr_Write(stream, &target_issued, "target_rendevouz_issued"));

        struct attr state = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_gus.state
        };
        CHK_TRUE_RET(Attr_Write(stream, &state, "state"));

        struct attr wait_ticks = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_gus.wait_ticks
        };
        CHK_TRUE_RET(Attr_Write(stream, &wait_ticks, "wait_ticks"));

        struct attr approaches = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_gus.approaches
        };
        CHK_TRUE_RET(Attr_Write(stream, &approaches, "approaches"));

        struct attr ingredient = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr_gus.ingredient
        };
        CHK_TRUE_RET(Attr_Write(stream, &ingredient, "ingredient"));

        struct attr has_entered_from = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr_gus.has_entered_from
        };
        CHK_TRUE_RET(Attr_Write(stream, &has_entered_from, "has_entered_from"));

        struct attr entered_from = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = curr_gus.entered_from
        };
        CHK_TRUE_RET(Attr_Write(stream, &entered_from, "entered_from"));
        Sched_TryYield();
    });

    struct attr num_garrisonable_ents = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_garrisonable_state_table)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_garrisonable_ents, "num_ents"));
    Sched_TryYield();

    kh_foreach(s_garrisonable_state_table, key, curr_gbs, {

        struct attr uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = key
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid, "uid"));

        struct attr state = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_gbs.state
        };
        CHK_TRUE_RET(Attr_Write(stream, &state, "state"));

        struct attr evict_target = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = curr_gbs.evict_target
        };
        CHK_TRUE_RET(Attr_Write(stream, &evict_target, "evict_target"));

        struct attr rendevouz_point_unit = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = curr_gbs.rendevouz_point_unit
        };
        CHK_TRUE_RET(Attr_Write(stream, &rendevouz_point_unit, "rendevouz_point_unit"));

        struct attr rendevouz_point_transport = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = curr_gbs.rendevouz_point_transport
        };
        CHK_TRUE_RET(Attr_Write(stream, &rendevouz_point_transport, "rendevouz_point_transport"));

        struct attr wait_ticks = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_gbs.wait_ticks
        };
        CHK_TRUE_RET(Attr_Write(stream, &wait_ticks, "wait_ticks"));

        struct attr capacity = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_gbs.capacity
        };
        CHK_TRUE_RET(Attr_Write(stream, &capacity, "capacity"));

        struct attr current = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_gbs.current
        };
        CHK_TRUE_RET(Attr_Write(stream, &current, "current"));

        struct attr ingredients = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr_gbs.ingredients
        };
        CHK_TRUE_RET(Attr_Write(stream, &ingredients, "ingredients"));

        struct attr garrisoned_size = (struct attr){
            .type = TYPE_INT,
            .val.as_int = vec_size(&curr_gbs.garrisoned)
        };
        CHK_TRUE_RET(Attr_Write(stream, &garrisoned_size, "garrisoned_size"));
        Sched_TryYield();

        for(int i = 0; i < vec_size(&curr_gbs.garrisoned); i++) {
            uint32_t curr = vec_AT(&curr_gbs.garrisoned, i);
            struct attr uid = (struct attr){
                .type = TYPE_INT,
                .val.as_int = curr
            };
            CHK_TRUE_RET(Attr_Write(stream, &uid, "garrisoned_uid"));
        }

        struct attr wants_ingredient = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr_gbs.wants_ingredient
        };
        CHK_TRUE_RET(Attr_Write(stream, &wants_ingredient, "wants_ingredient"));
        Sched_TryYield();
    });

    struct attr garrison_icon_path = (struct attr){
        .type = TYPE_STRING
    };
    pf_strlcpy(garrison_icon_path.val.as_string, s_garrison_icon_path,
        sizeof(garrison_icon_path.val.as_string));
    CHK_TRUE_RET(Attr_Write(stream, &garrison_icon_path, "garrison_icon_path"));

    struct attr bg_style_type = (struct attr){
        .type = TYPE_INT,
        .val.as_int = s_bg_style.type
    };
    CHK_TRUE_RET(Attr_Write(stream, &bg_style_type, "bg_style_type"));
    Sched_TryYield();

    switch(s_bg_style.type) {
    case NK_STYLE_ITEM_COLOR: {

        CHK_TRUE_RET(save_color(s_bg_style.data.color, stream));
        break;
    }
    case NK_STYLE_ITEM_TEXPATH: {

        struct attr bg_texpath = (struct attr){ .type = TYPE_STRING };
        pf_strlcpy(bg_texpath.val.as_string, s_bg_style.data.texpath, 
            sizeof(bg_texpath.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &bg_texpath, "bg_texpath"));
        break;
    }
    default: assert(0);
    }

    CHK_TRUE_RET(save_color(s_font_clr, stream));
    Sched_TryYield();

    struct attr ui_shown = (struct attr){
        .type = TYPE_BOOL,
        .val.as_bool = s_show_ui
    };
    CHK_TRUE_RET(Attr_Write(stream, &ui_shown, "ui_shown"));
    Sched_TryYield();

    struct attr num_evicting = (struct attr){
        .type = TYPE_INT,
        .val.as_int = vec_size(&s_evicting)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_evicting, "num_evicting"));

    for(int i = 0; i < vec_size(&s_evicting); i++) {

        struct evict_work curr = vec_AT(&s_evicting, i);

        struct attr uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.uid
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid, "evicting_uid"));

        struct attr target = (struct attr){
            .type = TYPE_VEC2,
            .val.as_vec2 = curr.target
        };
        CHK_TRUE_RET(Attr_Write(stream, &target, "evicting_target"));
    }
    Sched_TryYield();

    return true;
}

bool G_Garrison_LoadState(struct SDL_RWops *stream)
{
    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_ents = attr.val.as_int;
    Sched_TryYield();

    for(int i = 0; i < num_ents; i++) {

        uint32_t uid;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uid = attr.val.as_int;
        CHK_TRUE_RET(G_EntityExists(attr.val.as_int));

        struct garrison_state *gus = gu_state_get(uid);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        gus->capacity_consumed = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        gus->target = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        gus->target_rendevouz_issued = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        gus->state = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        gus->wait_ticks = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        gus->approaches = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        gus->ingredient = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        gus->has_entered_from = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        gus->entered_from = attr.val.as_vec2;
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_garrisonable = attr.val.as_int;
    Sched_TryYield();

    for(int i = 0; i < num_garrisonable; i++) {

        uint32_t uid;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uid = attr.val.as_int;
        CHK_TRUE_RET(G_EntityExists(attr.val.as_int));

        struct garrisonable_state *gbs = gb_state_get(uid);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        gbs->state = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        gbs->evict_target = attr.val.as_vec2;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        gbs->rendevouz_point_unit = attr.val.as_vec2;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        gbs->rendevouz_point_transport = attr.val.as_vec2;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        gbs->wait_ticks = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        gbs->capacity = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        gbs->current = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        gbs->ingredients = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t garrisoned_size = attr.val.as_int;
        Sched_TryYield();

        for(int i = 0; i < garrisoned_size; i++) {

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            uint32_t uid = attr.val.as_int;
            vec_entity_push(&gbs->garrisoned, uid);
        }

        if(Attr_NextKeyIs(stream, "wants_ingredient")) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_BOOL);
            gbs->wants_ingredient = attr.val.as_bool;
        }
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_STRING);
    pf_strlcpy(s_garrison_icon_path, attr.val.as_string, sizeof(s_garrison_icon_path));

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    s_bg_style.type = attr.val.as_int;

    switch(s_bg_style.type) {
    case NK_STYLE_ITEM_COLOR: {

        CHK_TRUE_RET(load_color(&s_bg_style.data.color, stream));
        break;
    }
    case NK_STYLE_ITEM_TEXPATH: {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_STRING);
        pf_strlcpy(s_bg_style.data.texpath, attr.val.as_string, sizeof(s_bg_style.data.texpath));
        break;
    }
    default: 
        return false;
    }

    CHK_TRUE_RET(load_color(&s_font_clr, stream));

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_BOOL);
    s_show_ui = attr.val.as_bool;
    Sched_TryYield();

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_evicting = attr.val.as_int;

    for(int i = 0; i < num_evicting; i++) {
    
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        uint32_t uid = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_VEC2);
        vec2_t target = attr.val.as_vec2;

        G_Garrison_EvictAll(uid, target);
    }
    return true;
}

