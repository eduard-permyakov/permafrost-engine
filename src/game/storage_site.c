/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2020-2023 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_GAME_STORAGE_SITE

#include "storage_site.h"
#include "duty.h"
#include "position.h"
#include "game_private.h"
#include "selection.h"
#include "../sched/public/sched.h"
#include "../ui/public/ui.h"
#include "../event/public/event.h"
#include "../settings.h"
#include "../main.h"
#include "../lib/public/pf_nuklear.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/khash.h"
#include "../lib/public/mpool_allocator.h"
#include "../lib/public/string_intern.h"
#include "../lib/public/attr.h"
#include "../lib/public/stalloc.h"
#include "../lib/public/stb_image.h"
#include "../lib/public/hash64.h"
#include "../lib/public/compiler.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_GAME, MEM_SUB_GAME_STORAGE_SITE)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_GAME, MEM_SUB_GAME_STORAGE_SITE)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_GAME, MEM_SUB_GAME_STORAGE_SITE)

static void *pmalloc(size_t size);
static void *pcalloc(size_t n, size_t size);
static void *prealloc(void *ptr, size_t size);
static void  pfree(void *ptr);

#undef kmalloc
#undef kcalloc
#undef krealloc
#undef kfree

#define kmalloc  pmalloc
#define kcalloc  pcalloc
#define krealloc prealloc
#define kfree    pfree

#define ARR_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#define MAX(a, b)   ((a) > (b) ? (a) : (b))
#define MIN(a, b)   ((a) < (b) ? (a) : (b))

#define CHK_TRUE_RET(_pred)             \
    do{                                 \
        if(!(_pred))                    \
            return false;               \
    }while(0)

KHASH_MAP_INIT_STR(int, int)

/* A site's tables, by the column each has in its goods' rows */
enum ss_col{
    SS_COL_CAPACITY,
    SS_COL_CURR,
    SS_COL_DESIRED,
    SS_COL_ALT_CAPACITY,
    SS_COL_ALT_DESIRED,
    SS_COL_KEEP,
    SS_COL_CHIP,
    SS_COL_HELD,
    SS_COL_LAID_UP,
    SS_NCOLS
};

struct ss_state;

static bool ss_state_get_key(const struct ss_state *ss, enum ss_col col, const char *name, int *out);

/* The goods a site eats in one another's stead, as one draw */
#define MAX_DRAW_MEMBERS    (8)
#define MAX_DRAWS           (8)
/* A draw set lower than it was comes down over this long, one set higher takes at once */
#define DRAW_SMOOTH_S       (60.0f)
/* The stock worked from covers a load's trip and this much more */
#define DRAW_LEAD_S         (60.0f)
#define ROUTE_DEFAULT_S     (120.0f)
#define ROUTE_SMOOTH        (0.3f)
#define LOW_MARK_S          (60.0f)

/* The rate a site eats a class of goods at, set by the game from what it makes */
struct ss_draw{
    uint32_t               site;
    int                    nmembers;
    const char            *members[MAX_DRAW_MEMBERS];
    float                  rate;
    /* What the draw stood at when the rate was last set */
    float                  eff;
    /* One cycle's inputs: the least stock worth working from */
    int                    batch;
    /* The most worth working from, for a run with an end; 0 for no end */
    int                    cap;
    uint32_t               set_s;
};

/* A good's entries in all of a site's tables */
struct ss_good{
    uint32_t               has;
    int                    vals[SS_NCOLS];
};

/* The site's tables again, by good, kept in step with them so that a good's
 * entries are found in one short walk over the names, which are in order; the
 * tables are what is saved
 */
struct ss_goods{
    size_t                 n;
    size_t                 cap;
    const char           **names;
    struct ss_good        *rows;
};

struct ss_state{
    kh_int_t              *capacity;
    kh_int_t              *curr;
    kh_int_t              *desired;
    /* Alternative capacity/desired parameters that 
     *can be turned on/off */
    bool                   use_alt;
    kh_int_t              *alt_capacity;
    kh_int_t              *alt_desired;
    /* Flags to inform harvesters not to take anything 
     * from this site */
    bool                   do_not_take_land;
    bool                   do_not_take_water;
    /* The cluster whose pool holds this site's stock, or 0. A site in a 
     * pool keeps only its share of the capacity in its own state. */
    int                    pool;
    /* For a pool's own state: how many sites share it, and the one that 
     * shows it */
    int                    nmembers;
    uint32_t               anchor;
    /* How much the requests of this site count against others' */
    int                    priority;
    /* Per resource: the reserve never given away, and what the site does 
     * with the resource (enum ss_chip) */
    kh_int_t              *keep;
    kh_int_t              *chip;
    /* Per resource: what is held for a tribute on top of the keep, which
     * carriers bring in and other stores leave, but a building site may take */
    kh_int_t              *held;
    /* Per resource: what is laid up for the site's own district on top of
     * the keep and what is held, which carriers bring in, other stores leave
     * unless one is running dry, and the district's building sites take */
    kh_int_t              *laid_up;
    /* What the site eats, and how long a load takes to reach it, which
     * together size the stock it works from */
    struct ss_draw         draws[MAX_DRAWS];
    int                    ndraws;
    float                  route_s;
    struct ss_goods       *goods;
};

typedef char buff_t[512];

MPOOL_ALLOCATOR_TYPE(buff, buff_t)
MPOOL_ALLOCATOR_PROTOTYPES(static, buff, buff_t)
MPOOL_ALLOCATOR_IMPL(static, buff, buff_t)

#undef kmalloc
#undef kcalloc
#undef krealloc
#undef kfree

#define kmalloc  PF_MALLOC
#define kcalloc  PF_CALLOC
#define krealloc PF_REALLOC
#define kfree    PF_FREE

KHASH_MAP_INIT_UID(state, struct ss_state)
KHASH_MAP_INIT_STR(res, int)

/* Running totals of a resource brought into and used up from each faction's
 * economy; moving it between storage sites counts as neither */
struct flow{
    int produced[MAX_FACTIONS];
    int consumed[MAX_FACTIONS];
};

KHASH_MAP_INIT_STR(flow, struct flow)

/* How the stock of one good in a pool has been moving */
struct trend{
    const char *rname;
    int         last;
    /* Moving average of the change per second */
    float       rate;
    int         arrow;
    uint32_t    unchanged_s;
    /* Why its request is stuck, as the strip says it, and the stamp it last held at; the line is
     * kept HINT_HOLD_S after, so that it does not come and go */
    const char *hint;
    uint32_t    hint_stamp;
};

/* The goods trends of one pool, or of a site in none */
struct strip{
    uint32_t     stamp;
    size_t       ntrends;
    struct trend trends[16];
};

KHASH_MAP_INIT_INT64(strip, struct strip)

/* What a pool, or a site in none, made in each of the last seconds: its
 * products and the units it trained, never what was only brought to it. The
 * strip shows it and the scripts' policies take their rates from it.
 */
#define MADE_WINDOW_S       (60)

struct made{
    const char *name;
    const char *icon;
    uint16_t    per_s[MADE_WINDOW_S];
    /* The sum of per_s: how many were made in the last minute */
    int         total;
};

struct made_record{
    size_t      nmade;
    struct made made[8];
};

KHASH_MAP_INIT_INT64(made, struct made_record)

/* How much of each good was gathered in a district since the session began */
struct gathered{
    const char *name;
    int         total;
};

struct gathered_record{
    size_t          ngoods;
    struct gathered goods[16];
};

KHASH_MAP_INIT_INT(gathered, struct gathered_record)

/* A line a script shows under a site's strip, such as an izba's growth; not
 * saved, as the scripts set it again every second
 */
struct strip_note{
    const char *icon;
    char        text[48];
    bool        warn;
    /* A second icon and text after the first, such as the rations an izba holds */
    const char *after_icon;
    char        after_text[16];
};

KHASH_MAP_INIT_INT(note, struct strip_note)

/* A good as the overlay strip shows it */
struct strip_good{
    const char *name;
    const char *icon;
    char        count[8];
    float       count_w;
    int         arrow;
};

/* A good whose request is stuck, held or not, and why */
struct strip_hint{
    const char *name;
    const char *icon;
    const char *text;
    float       text_w;
};

/* A store whose strip is drawn this frame, and where on the screen */
struct strip_at{
    uint32_t key;
    vec2_t   anchor;
};


#define STRIP_TEXT_CLR      (struct nk_color){235, 228, 210, 255}
#define STRIP_OUTLINE_CLR   (struct nk_color){20, 16, 12, 230}
#define STRIP_WARN_CLR      (struct nk_color){255, 150, 40, 255}
#define TREND_UP_CLR        (struct nk_color){110, 205, 80, 255}
#define TREND_DOWN_CLR      (struct nk_color){225, 70, 55, 255}
#define TREND_FLAT_CLR      (struct nk_color){185, 180, 170, 255}
#define WARN_CLR            (struct nk_color){250, 200, 40, 255}

#define STRIP_MAX_GOODS     (32)
#define STRIP_ROW_GOODS     (3)
#define STRIP_SHOWN_GOODS   (9)
#define STRIP_MAX_HINTS     (4)
#define HINT_INDENT         (10.0f)
/* How long a request is stuck before its line shows, and how long the line stays after */
#define HINT_DELAY_MS       (5000)
#define HINT_HOLD_S         (5)
#define WARN_W              (12.0f)
#define STRIP_MAX_MADE      (4)
#define STRIP_ICON_SZ       (22.0f)
/* How far below the anchor the first row sits, and the gap kept under a
 * garrison count */
#define STRIP_DROP          (20.0f)
#define STRIP_GAP_Y         (2.0f)
#define STRIP_GAP           (8.0f)
/* No strip reaches farther than this from its anchor */
#define STRIP_MAX_EXTENT    (640.0f)
#define TREND_W             (7.0f)
#define PENNANT_W           (11.0f)
/* Weight of each one-second sample in the moving average of a stock's change */
#define TREND_ALPHA         (0.1f)
/* Goods per second that turn the arrow on, and that it must fall back under to turn off */
#define TREND_ON            (0.05f)
#define TREND_OFF           (0.02f)
#define RECENT_CHANGE_S     (30)
/* How long a row stays on the strip after it stops qualifying, so that one
 * flickering in and out does not reshape it */
#define CARRIERS_ICON       "assets/icons/transport-icon.png"
#define GATHERERS_ICON      "assets/icons/harvesting-icon.png"
#define TREND_UP_ICON       "assets/icons/trend-up-icon.png"
#define TREND_DOWN_ICON     "assets/icons/trend-down-icon.png"
#define POSTS_ICON          "assets/icons/population-icon.png"
/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static mpa_buff_t       s_mpool;
static khash_t(stridx) *s_stridx;
static mp_strbuff_t     s_stringpool;
/* The name last interned for a lookup on the thread, which the lookups of one good's settings
 * ask for in turn, the name it was asked for by, which another module may have interned as its
 * own, and the string pool it is from
 */
static PF_THREAD_LOCAL const char *t_last_key;
static PF_THREAD_LOCAL const char *t_last_name;
static PF_THREAD_LOCAL uint32_t    t_last_pool;
static uint32_t             s_stringpool_id;
/* Whether a call that found no site state was told of */
static bool             s_stateless_told;
static struct event_args s_eventargs;
struct store_cand{
    float    dist2;
    uint32_t uid;
};

static khash_t(state)  *s_entity_state_table;
/* The pooled state of every cluster of storage sites */
static khash_t(state)  *s_pools;
static khash_t(res)    *s_global_resource_tables[MAX_FACTIONS];
/* Seconds of play, for the draws' smoothing: the simulation's 1 Hz ticks so far */
static uint32_t         s_now_s;
static khash_t(res)    *s_global_capacity_tables[MAX_FACTIONS];
static khash_t(flow)   *s_flows;
static khash_t(made)   *s_made;
static khash_t(note)   *s_notes;
static khash_t(gathered) *s_gathered;
/* The goods carried into and out of each district from and to the others, totalled the same way */
static khash_t(gathered) *s_imported;
static khash_t(gathered) *s_exported;
/* The second of the window that the records are filling now */
static int              s_made_slot;
/* Keyed by strip_key */
static khash_t(strip)  *s_strips;
static uint32_t         s_strip_stamp;
/* The strips of the frame's UI pass */
static struct strip_at *s_strips_at;
static size_t           s_strips_at_cap;
/* Per site: who is bringing it goods, tallied once per UI pass, and the
 * gatherers bringing it their next load, tallied once a second */

static bool                 s_show_ui = true;
/* Where the outline passes of the strip's text and icons are drawn */
static const float          s_outline_offsets[][2] = {
    {-1.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, -1.0f}, {0.0f, 1.0f},
    {-1.0f, -1.0f}, {1.0f, -1.0f}, {-1.0f, 1.0f}, {1.0f, 1.0f},
};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static void *pmalloc(size_t size)
{
    if(size > sizeof(buff_t))
        return NULL;
    return mpa_buff_alloc(&s_mpool);
}

static void *pcalloc(size_t n, size_t size)
{
    void *ret = pmalloc(n * size);
    if(!ret)
        return NULL;
    memset(ret, 0, n * size);
    return ret;
}

static void *prealloc(void *ptr, size_t size)
{
    if(!ptr)
        return pmalloc(size);
    if(size <= sizeof(buff_t))
        return ptr;
    return NULL;
}

static void pfree(void *ptr)
{
    mpa_buff_free(&s_mpool, ptr);
}

static struct ss_state *ss_state_get(uint32_t uid)
{
    khiter_t k = kh_get(state, s_entity_state_table, uid);
    if(k == kh_end(s_entity_state_table))
        return NULL;

    return &kh_value(s_entity_state_table, k);
}

static bool ss_state_set(uint32_t uid, struct ss_state hs)
{
    int status;
    khiter_t k = kh_put(state, s_entity_state_table, uid, &status);
    if(status == -1 || status == 0)
        return false;
    kh_value(s_entity_state_table, k) = hs;
    return true;
}

static void ss_state_remove(uint32_t uid)
{
    khiter_t k = kh_get(state, s_entity_state_table, uid);
    if(k != kh_end(s_entity_state_table))
        kh_del(state, s_entity_state_table, k);
}

/* The tables are freed with the pool they come from, the goods' rows one by one */
static void ss_goods_free(struct ss_state *hs)
{
    if(!hs->goods)
        return;
    PF_FREE(hs->goods->names);
    PF_FREE(hs->goods->rows);
    PF_FREE(hs->goods);
    hs->goods = NULL;
}

static void ss_state_destroy(struct ss_state *hs)
{
    kh_destroy(int, hs->keep);
    kh_destroy(int, hs->chip);
    kh_destroy(int, hs->held);
    kh_destroy(int, hs->laid_up);
    kh_destroy(int, hs->capacity);
    kh_destroy(int, hs->curr);
    kh_destroy(int, hs->desired);

    kh_destroy(int, hs->alt_capacity);
    kh_destroy(int, hs->alt_desired);
    ss_goods_free(hs);
}

static bool ss_state_init(struct ss_state *hs)
{
    hs->capacity = kh_init(int);
    hs->curr = kh_init(int);
    hs->desired = kh_init(int);
    hs->alt_capacity = kh_init(int);
    hs->alt_desired = kh_init(int);
    hs->keep = kh_init(int);
    hs->chip = kh_init(int);
    hs->held = kh_init(int);
    hs->laid_up = kh_init(int);
    hs->goods = PF_CALLOC(1, sizeof(struct ss_goods));

    if(!hs->capacity || !hs->curr || !hs->desired
    || !hs->alt_capacity || !hs->alt_desired
    || !hs->keep || !hs->chip || !hs->held || !hs->laid_up || !hs->goods) {

        ss_state_destroy(hs);
        return false;
    }

    hs->use_alt = false;
    hs->do_not_take_land = false;
    hs->do_not_take_water = false;
    hs->pool = 0;
    hs->nmembers = 0;
    hs->anchor = NULL_UID;
    hs->priority = SS_PRIORITY_NORMAL;
    hs->ndraws = 0;
    hs->route_s = ROUTE_DEFAULT_S;
    return true;
}

static struct ss_state *pool_get(int pool)
{
    khiter_t k = kh_get(state, s_pools, pool);
    if(k == kh_end(s_pools))
        return NULL;
    return &kh_value(s_pools, k);
}

/* The state that a site's stock and settings live in: its cluster's pool,
 * or its own. */
static struct ss_state *ss_view(uint32_t uid)
{
    struct ss_state *ss = ss_state_get(uid);
    if(!ss || !ss->pool)
        return ss;
    struct ss_state *pool = pool_get(ss->pool);
    return pool ? pool : ss;
}

static bool draw_has(const struct ss_draw *d, const char *rname)
{
    for(int j = 0; j < d->nmembers; j++) {
        if(!strcmp(d->members[j], rname))
            return true;
    }
    return false;
}

/* The draw the site set that the good is a member of */
static struct ss_draw *draw_of(struct ss_state *ss, uint32_t site, const char *rname)
{
    for(int i = 0; i < ss->ndraws; i++) {
        struct ss_draw *d = &ss->draws[i];
        if(d->site == site && draw_has(d, rname))
            return d;
    }
    return NULL;
}

static void draw_remove(struct ss_state *ss, int idx)
{
    ss->draws[idx] = ss->draws[--ss->ndraws];
}

/* The draw as it stands: one set lower than it was comes down to the rate
 * over a while, so that a lull does not let the stock worked from go */
static float draw_eff(const struct ss_draw *d)
{
    if(d->eff <= d->rate)
        return d->rate;
    float dt = (s_now_s > d->set_s) ? (float)(s_now_s - d->set_s) : 0.0f;
    return d->rate + (d->eff - d->rate) * expf(-dt / DRAW_SMOOTH_S);
}

static float draw_rate(struct ss_state *ss, const char *rname)
{
    float ret = 0.0f;
    for(int i = 0; i < ss->ndraws; i++) {
        if(draw_has(&ss->draws[i], rname)) {
            ret += draw_eff(&ss->draws[i]);
        }
    }
    return ret;
}

/* The draws the good is in, taken as one, so that a pool's sites ask for
 * theirs between them: the stock they are worked from, what they eat over a
 * load's trip and a minute more, and what all their goods come to now */
static int draw_working_of(struct ss_state *ss, const char *rname, int *out_stock)
{
    const char *members[MAX_DRAWS * MAX_DRAW_MEMBERS];
    int nmembers = 0;
    float eff = 0.0f;
    int batch = 0;
    int cap = 0;
    bool capped = true;

    for(int i = 0; i < ss->ndraws; i++) {
        const struct ss_draw *d = &ss->draws[i];
        if(!draw_has(d, rname))
            continue;
        eff += draw_eff(d);
        batch += d->batch;
        cap += d->cap;
        capped = capped && (d->cap > 0);
        for(int j = 0; j < d->nmembers; j++) {
            bool seen = false;
            for(int k = 0; k < nmembers; k++) {
                if(!strcmp(members[k], d->members[j])) {
                    seen = true;
                    break;
                }
            }
            if(!seen) {
                members[nmembers++] = d->members[j];
            }
        }
    }

    int stock = 0, room = 0;
    for(int k = 0; k < nmembers; k++) {
        int curr = 0, max = 0;
        ss_state_get_key(ss, SS_COL_CURR, members[k], &curr);
        ss_state_get_key(ss, SS_COL_CAPACITY, members[k], &max);
        stock += curr;
        room += max;
    }
    *out_stock = stock;
    if(nmembers == 0)
        return 0;
    int ret = (int)ceilf(eff * (ss->route_s + DRAW_LEAD_S) / 60.0f);
    ret = MAX(ret, batch);
    if(capped) {
        ret = MIN(ret, cap);
    }
    return MIN(ret, room);
}

/* How much of the good would fill the stock worked from, given the rest of it */
static int draw_reserve(struct ss_state *ss, const char *rname)
{
    int stock;
    int working = draw_working_of(ss, rname, &stock);
    if(working == 0)
        return 0;
    int curr = 0;
    ss_state_get_key(ss, SS_COL_CURR, rname, &curr);
    return MAX(working - (stock - curr), 0);
}

/* The stock of the good itself that the site is let keep: of goods eaten in
 * one another's stead, enough of each to work from it alone */
static int draw_hold(struct ss_state *ss, const char *rname)
{
    int stock;
    int working = draw_working_of(ss, rname, &stock);
    int cap = 0;
    ss_state_get_key(ss, SS_COL_CAPACITY, rname, &cap);
    return MIN(working, cap);
}

/* The goods the site has room for, in the order of their names */
static size_t ss_get_keys(struct ss_state *hs, const char **out, size_t maxout)
{
    size_t ret = 0;
    const enum ss_col col = hs->use_alt ? SS_COL_ALT_CAPACITY : SS_COL_CAPACITY;
    const struct ss_goods *goods = hs->goods;

    for(size_t i = 0; i < goods->n && ret < maxout; i++) {
        const struct ss_good *row = &goods->rows[i];
        if((row->has & (1u << col)) && row->vals[col] != 0) {
            out[ret++] = goods->names[i];
        }
    }
    return ret;
}

static khash_t(int) *ss_table(const struct ss_state *ss, enum ss_col col)
{
    switch(col) {
    case SS_COL_CAPACITY:     return ss->capacity;
    case SS_COL_CURR:         return ss->curr;
    case SS_COL_DESIRED:      return ss->desired;
    case SS_COL_ALT_CAPACITY: return ss->alt_capacity;
    case SS_COL_ALT_DESIRED:  return ss->alt_desired;
    case SS_COL_KEEP:         return ss->keep;
    case SS_COL_CHIP:         return ss->chip;
    case SS_COL_HELD:         return ss->held;
    case SS_COL_LAID_UP:      return ss->laid_up;
    default: assert(0);       return NULL;
    }
}

static struct ss_good *good_row(const struct ss_goods *goods, const char *key)
{
    for(size_t i = 0; i < goods->n; i++) {
        if(goods->names[i] == key)
            return &goods->rows[i];
    }
    return NULL;
}

/* The good's row, a new one with nothing set if it has none */
static struct ss_good *good_row_add(struct ss_goods *goods, const char *key)
{
    struct ss_good *ret = good_row(goods, key);
    if(ret)
        return ret;
    if(goods->n == goods->cap) {
        size_t cap = MAX(goods->cap * 2, 8);
        const char **names = PF_REALLOC(goods->names, cap * sizeof(const char*));
        if(!names)
            return NULL;
        goods->names = names;
        struct ss_good *rows = PF_REALLOC(goods->rows, cap * sizeof(struct ss_good));
        if(!rows)
            return NULL;
        goods->rows = rows;
        goods->cap = cap;
    }
    size_t at = goods->n;
    while(at > 0 && strcmp(goods->names[at - 1], key) > 0) {
        at--;
    }
    memmove(goods->names + at + 1, goods->names + at, (goods->n - at) * sizeof(const char*));
    memmove(goods->rows + at + 1, goods->rows + at, (goods->n - at) * sizeof(struct ss_good));
    goods->n++;
    goods->names[at] = key;
    ret = &goods->rows[at];
    *ret = (struct ss_good){0};
    return ret;
}

/* A call that reached a site with no state left, such as one removed in the
 * same tick: it is refused, and the first is told of
 */
static bool stateless_site(const struct ss_state *ss, const char *name)
{
    if(ss)
        return false;
    if(!s_stateless_told) {
        fprintf(stderr, "[storage] a storage site call for '%s' found no site state\n", name ? name : "?");
        s_stateless_told = true;
    }
    return true;
}

static bool ss_state_set_key(struct ss_state *ss, enum ss_col col, const char *name, int val)
{
    if(stateless_site(ss, name))
        return false;
    const char *key = si_intern(name, &s_stringpool, s_stridx);
    if(!key)
        return false;
    struct ss_good *row = good_row_add(ss->goods, key);
    if(!row)
        return false;

    khash_t(int) *table = ss_table(ss, col);
    khiter_t k = kh_get(int, table, key);
    if(k == kh_end(table)) {
        int status;
        k = kh_put(int, table, key, &status);
        if(status == -1)
            return false;
        assert(status == 1);
    }

    kh_value(table, k) = val;
    row->vals[col] = val;
    row->has |= (1u << col);
    return true;
}

static void ss_state_clear_col(struct ss_state *ss, enum ss_col col)
{
    kh_clear(int, ss_table(ss, col));
    for(size_t i = 0; i < ss->goods->n; i++) {
        ss->goods->rows[i].has &= ~(1u << col);
    }
}

/* An interned name is its own key */
static const char *lookup_key(const char *name)
{
    if(t_last_pool != s_stringpool_id) {
        t_last_key = NULL;
        t_last_name = NULL;
        t_last_pool = s_stringpool_id;
    }
    if(name == t_last_key)
        return name;
    /* The same pointer may since hold another name */
    if(name == t_last_name && t_last_key && !strcmp(name, t_last_key))
        return t_last_key;
    const char *ret = si_intern(name, &s_stringpool, s_stridx);
    if(ret) {
        t_last_key = ret;
        t_last_name = name;
    }
    return ret;
}

/* The good's row: the name looked up is most often the interned one itself */
static const struct ss_good *good_find(const struct ss_state *ss, const char *name)
{
    if(!name)
        return NULL;
    const struct ss_good *ret = good_row(ss->goods, name);
    if(ret)
        return ret;
    const char *key = lookup_key(name);
    if(!key || key == name)
        return NULL;
    return good_row(ss->goods, key);
}

static bool ss_state_get_key(const struct ss_state *ss, enum ss_col col, const char *name, int *out)
{
    if(stateless_site(ss, name))
        return false;
    const struct ss_good *row = good_find(ss, name);
    if(!row || !(row->has & (1u << col)))
        return false;
    *out = row->vals[col];
    return true;
}

static bool update_res_delta(const char *rname, int delta, int faction_id)
{
    const char *key = si_intern(rname, &s_stringpool, s_stridx);
    if(!key)
        return false;

    khiter_t k = kh_get(res, s_global_resource_tables[faction_id], key);
    if(k != kh_end(s_global_resource_tables[faction_id])) {
        int val = kh_value(s_global_resource_tables[faction_id], k);
        val += delta;
        kh_value(s_global_resource_tables[faction_id], k) = val;
        return true;
    }

    int status;
    k = kh_put(res, s_global_resource_tables[faction_id], key, &status);
    if(status == -1)
        return false;

    assert(status == 1);
    kh_value(s_global_resource_tables[faction_id], k) = delta;
    return true;
}

static void record_flow(int faction_id, const char *rname, int produced, int consumed)
{
    if(faction_id < 0 || faction_id >= MAX_FACTIONS)
        return;

    const char *key = si_intern(rname, &s_stringpool, s_stridx);
    if(!key)
        return;

    khiter_t k = kh_get(flow, s_flows, key);
    if(k == kh_end(s_flows)) {
        int status;
        k = kh_put(flow, s_flows, key, &status);
        if(status == -1)
            return;
        kh_value(s_flows, k) = (struct flow){0};
    }
    kh_value(s_flows, k).produced[faction_id] += produced;
    kh_value(s_flows, k).consumed[faction_id] += consumed;
}

static int player_flow_total(const char *rname, bool produced)
{
    khiter_t k = kh_get(flow, s_flows, rname);
    if(k == kh_end(s_flows))
        return 0;

    int ret = 0;
    uint16_t pfacs = G_GetPlayerControlledFactions();
    for(int i = 0; i < MAX_FACTIONS; i++) {
        if(!(pfacs & (0x1 << i)))
            continue;
        ret += produced ? kh_value(s_flows, k).produced[i] : kh_value(s_flows, k).consumed[i];
    }
    return ret;
}

/* Names are interned, so the same name is the same pointer */
static size_t add_unique_name(const char *name, size_t nout, size_t maxout, const char *out[])
{
    if(nout == maxout)
        return nout;
    for(size_t i = 0; i < nout; i++) {
        if(out[i] == name)
            return nout;
    }
    out[nout] = name;
    return nout + 1;
}

static bool update_cap_delta(const char *rname, int delta, int faction_id)
{
    const char *key = si_intern(rname, &s_stringpool, s_stridx);
    if(!key)
        return false;

    khiter_t k = kh_get(res, s_global_capacity_tables[faction_id], key);
    if(k != kh_end(s_global_capacity_tables[faction_id])) {
        int val = kh_value(s_global_capacity_tables[faction_id], k);
        val += delta;
        kh_value(s_global_capacity_tables[faction_id], k) = val;
        return true;
    }

    int status;
    k = kh_put(res, s_global_capacity_tables[faction_id], key, &status);
    if(status == -1)
        return false;

    assert(status == 1);
    kh_value(s_global_capacity_tables[faction_id], k) = delta;
    return true;
}

static void constrain_desired(struct ss_state *ss, const char *rname)
{
    int cap = 0, desired = 0;
    ss_state_get_key(ss, SS_COL_CAPACITY, rname, &cap);
    ss_state_get_key(ss, SS_COL_DESIRED, rname, &desired);

    desired = MIN(desired, cap);
    desired = MAX(desired, 0);
    ss_state_set_key(ss, SS_COL_DESIRED, rname, desired);
}

static int keep_of(const struct ss_state *ss, const char *rname)
{
    int ret = 0;
    ss_state_get_key(ss, SS_COL_KEEP, rname, &ret);
    return ret;
}

static int held_of(const struct ss_state *ss, const char *rname)
{
    int ret = 0;
    ss_state_get_key(ss, SS_COL_HELD, rname, &ret);
    return ret;
}

static int laid_up_of(const struct ss_state *ss, const char *rname)
{
    int ret = 0;
    ss_state_get_key(ss, SS_COL_LAID_UP, rname, &ret);
    return ret;
}

static enum ss_chip chip_of(const struct ss_state *ss, const char *rname)
{
    int ret = SS_CHIP_STORE;
    ss_state_get_key(ss, SS_COL_CHIP, rname, &ret);
    return ret;
}

static int low_mark(struct ss_state *ss, const char *rname)
{
    return (int)ceilf(draw_rate(ss, rname) * LOW_MARK_S / 60.0f);
}

/* A pool is selected when any of its members is */
static bool pool_selected(uint32_t key, int pool)
{
    if(G_Sel_IsSelected(key))
        return true;
    if(!pool)
        return false;
    uint32_t members[64];
    size_t nmembers = G_Cluster_Members(pool, ARR_SIZE(members), members);
    for(int i = 0; i < nmembers; i++) {
        if(G_Sel_IsSelected(members[i]))
            return true;
    }
    return false;
}

/* The state shown over a site: its pool's over the pool's anchor, none over
 * the pool's other members */
static struct ss_state *shown_state(uint32_t uid)
{
    struct ss_state *own = ss_state_get(uid);
    if(!own || !own->pool)
        return own;
    struct ss_state *pool = pool_get(own->pool);
    if(pool && pool->anchor != uid)
        return NULL;
    return pool ? pool : own;
}

static uint64_t strip_key(uint32_t uid)
{
    struct ss_state *own = ss_state_get(uid);
    if(own && own->pool)
        return ((uint64_t)1 << 32) | (uint32_t)own->pool;
    return uid;
}

static const struct trend *trend_find(const struct strip *strip, const char *rname)
{
    for(int i = 0; i < strip->ntrends; i++) {
        if(strip->trends[i].rname == rname)
            return &strip->trends[i];
    }
    return NULL;
}

/* How many hold a duty of the kind on the site, or on any site of its pool */
static int count_pool(uint32_t uid, enum duty_kind kind, const char *rname)
{
    int cid = G_Cluster_Of(uid);
    if(cid == 0)
        return G_Duty_CountAt(uid, kind, rname);

    uint32_t members[64];
    size_t nmembers = G_Cluster_Members(cid, ARR_SIZE(members), members);
    int ret = 0;
    for(int i = 0; i < nmembers; i++) {
        ret += G_Duty_CountAt(members[i], kind, rname);
    }
    return ret;
}

/* The suppliers of the site, or its pool, and the builders of one whose
 * materials have not reached it */
static int bound_for(uint32_t uid)
{
    int ret = count_pool(uid, DUTY_SUPPLY, NULL);
    if((G_FlagsGet(uid) & ENTITY_FLAG_BUILDING) && !G_Building_IsSupplied(uid)) {
        ret += count_pool(uid, DUTY_BUILD, NULL);
    }
    return ret;
}

/* Carriers on a trip to the site, or its pool, with the good in hand or on their way to fetch it */
static int bound_for_good(uint32_t uid, const char *rname)
{
    int cid = G_Cluster_Of(uid);
    if(cid == 0)
        return G_Harvester_CountBound(uid, rname);

    uint32_t members[64];
    size_t nmembers = G_Cluster_Members(cid, ARR_SIZE(members), members);
    int ret = 0;
    for(int i = 0; i < nmembers; i++) {
        ret += G_Harvester_CountBound(members[i], rname);
    }
    return ret;
}

/* Gatherers whose loads go to the site, or its pool; of every good for a NULL name */
static int gatherers_for(uint32_t uid, const char *rname)
{
    return count_pool(uid, DUTY_GATHER, rname);
}

static float good_rate(uint32_t uid, const char *rname)
{
    khiter_t k = kh_get(strip, s_strips, strip_key(uid));
    if(k == kh_end(s_strips))
        return 0.0f;
    const struct strip *strip = &kh_value(s_strips, k);
    for(int i = 0; i < strip->ntrends; i++) {
        if(!strcmp(strip->trends[i].rname, rname))
            return strip->trends[i].rate;
    }
    return 0.0f;
}

static int trend_arrow(int arrow, float rate)
{
    if(rate > TREND_ON)
        return 1;
    if(rate < -TREND_ON)
        return -1;
    if(arrow > 0 && rate < TREND_OFF)
        return 0;
    if(arrow < 0 && rate > -TREND_OFF)
        return 0;
    return arrow;
}

/* A couple of words on why a request is stuck; none for one only waiting its turn */
static const char *reason_code(enum request_status status)
{
    switch(status) {
    case REQUEST_NO_SOURCE:     return "None in stock";
    case REQUEST_NO_CARRIER:    return "No carrier";
    case REQUEST_UNREACHABLE:   return "Can't reach";
    case REQUEST_NOT_CONNECTED: return "Needs a cart";
    case REQUEST_KEPT:          return "Held back";
    default:                    return NULL;
    }
}

/* Whether another good the site eats in this one's stead can be had: in stock there, on its way,
 * or held anywhere else in the realm. A good asked for only as one of several is not stuck while
 * another can be had. The other goods' request statuses do not tell: the automation follows the
 * group's request through one of its goods alone */
static bool group_covered(uint32_t uid, const struct ss_state *ss, const char *rname)
{
    const int faction = G_GetFactionID(uid);
    for(int i = 0; i < ss->ndraws; i++) {
        const struct ss_draw *d = &ss->draws[i];
        if(d->nmembers < 2 || !draw_has(d, rname))
            continue;
        for(int j = 0; j < d->nmembers; j++) {
            const char *other = d->members[j];
            if(!strcmp(other, rname))
                continue;
            int curr = 0;
            ss_state_get_key(ss, SS_COL_CURR, other, &curr);
            if(curr > 0 || bound_for_good(uid, other) > 0 || gatherers_for(uid, other) > 0)
                return true;
            if(G_StorageSite_GetFactionStored(faction, other) > curr)
                return true;
        }
    }
    return false;
}

/* Why the good's request is stuck, once it has been for HINT_DELAY_MS, or NULL; a request the
 * pool's own gatherers are meeting is not stuck */
static const char *stuck_reason(uint32_t uid, const struct ss_state *ss, const char *rname)
{
    int waited_ms;
    enum request_status status = G_Automation_RequestStatus(uid, rname, &waited_ms);
    if(status == REQUEST_OK || gatherers_for(uid, rname) > 0)
        return NULL;
    if(waited_ms < HINT_DELAY_MS || group_covered(uid, ss, rname))
        return NULL;
    return reason_code(status);
}

static void update_trends(uint32_t uid, struct ss_state *ss)
{
    int status;
    khiter_t k = kh_put(strip, s_strips, strip_key(uid), &status);
    if(status == -1)
        return;
    struct strip *strip = &kh_value(s_strips, k);
    if(status != 0) {
        strip->ntrends = 0;
    }
    strip->stamp = s_strip_stamp;

    const char *names[16];
    size_t nnames = ss_get_keys(ss, names, ARR_SIZE(names));

    struct trend trends[16];
    for(int i = 0; i < nnames; i++) {

        int amount = 0;
        ss_state_get_key(ss, SS_COL_CURR, names[i], &amount);

        const struct trend *old = trend_find(strip, names[i]);
        if(!old) {
            trends[i] = (struct trend){
                .rname = names[i],
                .last = amount,
                .rate = 0.0f,
                .arrow = 0,
                .unchanged_s = RECENT_CHANGE_S,
                .hint = NULL,
                .hint_stamp = 0
            };
        }else{
            int delta = amount - old->last;
            float rate = old->rate + (delta - old->rate) * TREND_ALPHA;
            trends[i] = (struct trend){
                .rname = names[i],
                .last = amount,
                .rate = rate,
                .arrow = trend_arrow(old->arrow, rate),
                .unchanged_s = delta ? 0 : MIN(old->unchanged_s + 1, RECENT_CHANGE_S),
                .hint = old->hint,
                .hint_stamp = old->hint_stamp
            };
        }

        const char *hint = stuck_reason(uid, ss, names[i]);
        if(hint) {
            trends[i].hint = hint;
            trends[i].hint_stamp = s_strip_stamp;
        }else if(trends[i].hint && (s_strip_stamp - trends[i].hint_stamp) > HINT_HOLD_S) {
            trends[i].hint = NULL;
        }
    }
    memcpy(strip->trends, trends, nnames * sizeof(struct trend));
    strip->ntrends = nnames;
}

/* The posts of the pool's workshops: those filled, those not kept empty, and
 * those whose holders are out at a meal */
static bool pool_posts(uint32_t key, int *out_inside, int *out_open, int *out_eating)
{
    int cid = G_Cluster_Of(key);
    uint32_t members[64];
    size_t nmembers = cid ? G_Cluster_Members(cid, ARR_SIZE(members), members) : 0;
    if(nmembers == 0) {
        members[nmembers++] = key;
    }
    bool ret = false;
    *out_inside = 0;
    *out_open = 0;
    *out_eating = 0;
    for(int i = 0; i < nmembers; i++) {
        int posts, locked, inside, coming;
        if(!G_Posts_Get(members[i], &posts, &locked, &inside, &coming))
            continue;
        *out_inside += inside;
        *out_open += posts - locked;
        *out_eating += G_Posts_Eating(members[i]);
        ret = true;
    }
    return ret;
}

/* What shows a holder out at a meal; a world without rations has none of its own */
static const char *meal_icon(void)
{
    const char *icon = G_Resource_GetIcon("Rations");
    return icon ? icon : POSTS_ICON;
}

static float text_width(const struct nk_user_font *font, const char *text)
{
    return font->width(font->userdata, font->height, text, strlen(text));
}

/* The font's outline is a pixel wide; the text is first drawn all in the
 * outline's colour a pixel off each way, which thickens it to two */
static void draw_strip_text(struct nk_command_buffer *canvas, const struct nk_user_font *font,
                            float x, float y, float w, const char *text, struct nk_color clr)
{
    for(int i = 0; i < ARR_SIZE(s_outline_offsets); i++) {
        const float *off = s_outline_offsets[i];
        nk_draw_text_outlined(canvas, nk_rect(x + off[0], y + off[1], w + 1, font->height), text,
            strlen(text), font, nk_rgba(0, 0, 0, 0), STRIP_OUTLINE_CLR, STRIP_OUTLINE_CLR);
    }
    nk_draw_text_outlined(canvas, nk_rect(x, y, w + 1, font->height), text, strlen(text),
        font, nk_rgba(0, 0, 0, 0), clr, STRIP_OUTLINE_CLR);
}

/* The icon over its own silhouette in the outline's colour, a pixel off each
 * way, so that it stands out from the ground */
static void draw_strip_icon(struct nk_command_buffer *canvas, float x, float y, const char *icon)
{
    for(int i = 0; i < ARR_SIZE(s_outline_offsets); i++) {
        const float *off = s_outline_offsets[i];
        nk_draw_texpath(canvas, nk_rect(x + off[0], y + off[1], STRIP_ICON_SZ, STRIP_ICON_SZ), icon,
            STRIP_OUTLINE_CLR);
    }
    nk_draw_texpath(canvas, nk_rect(x, y, STRIP_ICON_SZ, STRIP_ICON_SZ), icon, nk_rgba(255, 255, 255, 255));
}

static void draw_trend(struct nk_command_buffer *canvas, float x, float cy, int arrow)
{
    if(arrow == 0) {
        nk_fill_rect(canvas, nk_rect(x - 1, cy - 2.5f, TREND_W + 2, 5), 0, STRIP_OUTLINE_CLR);
        nk_fill_rect(canvas, nk_rect(x, cy - 1.5f, TREND_W, 3), 0, TREND_FLAT_CLR);
        return;
    }
    const float dir = (arrow > 0) ? 1.0f : -1.0f;
    const float tip = cy - dir * 5.0f;
    const float base = cy + dir * 4.0f;
    nk_fill_triangle(canvas, x - 1.5f, base + dir, x + TREND_W / 2, tip - dir * 2.0f,
        x + TREND_W + 1.5f, base + dir, STRIP_OUTLINE_CLR);
    nk_fill_triangle(canvas, x, base, x + TREND_W / 2, tip, x + TREND_W, base,
        (arrow > 0) ? TREND_UP_CLR : TREND_DOWN_CLR);
}

static void draw_pennant(struct nk_command_buffer *canvas, float x, float y, int priority)
{
    struct nk_color clr;
    switch(priority) {
    case SS_PRIORITY_LOW:    clr = nk_rgba(110, 140, 190, 255); break;
    case SS_PRIORITY_URGENT: clr = nk_rgba(215, 45, 35, 255);   break;
    default:                 clr = nk_rgba(230, 175, 45, 255);  break;
    }
    nk_fill_rect(canvas, nk_rect(x - 1, y, 3, STRIP_ICON_SZ), 0, STRIP_OUTLINE_CLR);
    nk_fill_triangle(canvas, x + 1, y - 1, x + PENNANT_W + 1, y + 4, x + 1, y + 9, STRIP_OUTLINE_CLR);
    nk_fill_rect(canvas, nk_rect(x, y + 1, 1, STRIP_ICON_SZ - 2), 0, STRIP_TEXT_CLR);
    nk_fill_triangle(canvas, x + 1, y + 1, x + PENNANT_W - 1, y + 4, x + 1, y + 7, clr);
}

static int compare_made(const void *a, const void *b)
{
    const struct made *ma = *(const struct made**)a;
    const struct made *mb = *(const struct made**)b;
    if(ma->total != mb->total)
        return mb->total - ma->total;
    return strcmp(ma->name, mb->name);
}

/* What the pool made in the last minute, the most made first */
static size_t made_sorted(uint32_t key, const struct made *out[], size_t maxout)
{
    khiter_t km = kh_get(made, s_made, strip_key(key));
    if(km == kh_end(s_made))
        return 0;

    const struct made *made[ARR_SIZE(((struct made_record*)NULL)->made)];
    size_t nmade = 0;
    const struct made_record *rec = &kh_value(s_made, km);
    for(int i = 0; i < rec->nmade; i++) {
        made[nmade++] = &rec->made[i];
    }
    qsort(made, nmade, sizeof(made[0]), compare_made);
    nmade = MIN(nmade, maxout);
    for(int i = 0; i < nmade; i++) {
        out[i] = made[i];
    }
    return nmade;
}

/* A small yellow warning triangle with its mark, its top left at (x, y) */
static void draw_warn(struct nk_command_buffer *canvas, float x, float y, float size)
{
    const float h = size - 2.0f;
    nk_fill_triangle(canvas, x - 1.0f, y + h + 1.0f, x + size / 2.0f, y - 1.5f, x + size + 1.0f, y + h + 1.0f,
        STRIP_OUTLINE_CLR);
    nk_fill_triangle(canvas, x, y + h, x + size / 2.0f, y, x + size, y + h, WARN_CLR);
    const float cx = x + size / 2.0f;
    nk_fill_rect(canvas, nk_rect(cx - 0.5f, y + h * 0.35f, 1.5f, h * 0.35f), 0, STRIP_OUTLINE_CLR);
    nk_fill_rect(canvas, nk_rect(cx - 0.5f, y + h * 0.8f, 1.5f, 1.5f), 0, STRIP_OUTLINE_CLR);
}

/* The goods the strip lists, in order: those the pool holds or wants, and
 * why each stuck one is stuck. Returns how many there are in all, which may
 * be more than are kept */
static size_t strip_goods(uint32_t key, const struct ss_state *ss, const struct nk_user_font *font,
                          struct strip_good out[], size_t maxout,
                          struct strip_hint hints[], size_t *out_nhints)
{
    khiter_t k = kh_get(strip, s_strips, strip_key(key));
    const struct strip *strip = (k != kh_end(s_strips)) ? &kh_value(s_strips, k) : NULL;

    const char *names[STRIP_MAX_GOODS];
    size_t nnames = ss_get_keys((struct ss_state*)ss, names, ARR_SIZE(names));

    /* A line for each stuck good, held or not */
    size_t nhints = 0;
    for(int i = 0; i < nnames && nhints < STRIP_MAX_HINTS; i++) {
        const struct trend *trend = strip ? trend_find(strip, names[i]) : NULL;
        if(!trend || !trend->hint)
            continue;
        hints[nhints++] = (struct strip_hint){
            .name = names[i],
            .icon = G_Resource_GetIcon(names[i]),
            .text = trend->hint,
            .text_w = text_width(font, trend->hint)
        };
    }
    *out_nhints = nhints;

    /* A cell for each good held, the stuck ones first, so that each is in sight beside its line */
    size_t ret = 0;
    for(int pass = 0; pass < 2; pass++) {
        for(int i = 0; i < nnames; i++) {
            const int curr = G_StorageSite_GetCurr(key, names[i]);
            if(curr <= 0)
                continue;
            const struct trend *trend = strip ? trend_find(strip, names[i]) : NULL;
            bool stuck = false;
            for(int j = 0; j < nhints; j++) {
                stuck = stuck || (hints[j].name == names[i]);
            }
            if((pass == 0) != stuck)
                continue;
            if(ret++ >= maxout)
                continue;
            struct strip_good *good = &out[ret - 1];
            good->name = names[i];
            good->icon = G_Resource_GetIcon(names[i]);
            pf_snprintf(good->count, sizeof(good->count), "%d", curr);
            good->count_w = text_width(font, good->count);
            good->arrow = trend ? trend->arrow : 0;
        }
    }
    return ret;
}

/* Over a pool's anchor, every row starting at one left edge: the goods it
 * holds, three a row and nine at most; a line for each stuck good saying why;
 * then the carriers and gatherers bound for it, its posts, its note, and what
 * it made in the last minute */
static void draw_strip(struct nk_command_buffer *canvas, const struct nk_user_font *font,
                       uint32_t key, vec2_t anchor)
{
    struct ss_state *ss = shown_state(key);
    if(!ss)
        return;

    struct strip_good goods[STRIP_SHOWN_GOODS];
    struct strip_hint hints[STRIP_MAX_HINTS];
    size_t nhints;
    size_t nlisted = strip_goods(key, ss, font, goods, ARR_SIZE(goods), hints, &nhints);
    size_t ngoods = MIN(nlisted, STRIP_SHOWN_GOODS);
    const bool more = (nlisted > ngoods);

    /* Every good takes a cell as wide as the widest count, and at least three
     * digits wide, so the counts line up and the cells keep their width */
    float count_w = text_width(font, "888");
    for(int i = 0; i < ngoods; i++) {
        count_w = MAX(count_w, goods[i].count_w);
    }
    const float cell_w = STRIP_ICON_SZ + 2 + count_w + 2 + TREND_W;
    const float more_w = more ? text_width(font, "...") : 0.0f;
    const size_t ncols = MIN(ngoods, STRIP_ROW_GOODS);
    const size_t nrows = (ngoods + STRIP_ROW_GOODS - 1) / STRIP_ROW_GOODS;
    const size_t last_n = ngoods - (nrows ? (nrows - 1) * STRIP_ROW_GOODS : 0);
    float rows_w = ncols ? ncols * cell_w + (ncols - 1) * STRIP_GAP : 0.0f;
    if(more) {
        rows_w = MAX(rows_w, last_n * (cell_w + STRIP_GAP) + more_w);
    }
    const float row_h = STRIP_ICON_SZ + 2;

    float width = rows_w;
    for(int i = 0; i < nhints; i++) {
        width = MAX(width, STRIP_ICON_SZ + 2 + WARN_W + 2 + hints[i].text_w);
    }

    /* The carriers and the gatherers share a row */
    char carriers[8] = {0};
    float carriers_w = 0.0f, carriers_row_w = 0.0f;
    int ncarriers = bound_for(key);
    if(ncarriers > 0) {
        pf_snprintf(carriers, sizeof(carriers), "%d", ncarriers);
        carriers_w = text_width(font, carriers);
        carriers_row_w = STRIP_ICON_SZ + 2 + carriers_w;
    }

    char gatherers[8] = {0};
    float gatherers_w = 0.0f;
    int ngatherers = gatherers_for(key, NULL);
    if(ngatherers > 0) {
        pf_snprintf(gatherers, sizeof(gatherers), "%d", ngatherers);
        gatherers_w = text_width(font, gatherers);
        carriers_row_w += (ncarriers > 0 ? STRIP_GAP : 0.0f) + STRIP_ICON_SZ + 2 + gatherers_w;
    }
    width = MAX(width, carriers_row_w);

    char posts[16] = {0};
    float posts_w = 0.0f;
    char eating[16] = {0};
    float eating_w = 0.0f;
    int posts_inside, posts_open, posts_eating;
    if(pool_posts(key, &posts_inside, &posts_open, &posts_eating)) {
        pf_snprintf(posts, sizeof(posts), posts_eating ? "%d/%d (" : "%d/%d", posts_inside, posts_open);
        posts_w = text_width(font, posts);
        if(posts_eating) {
            pf_snprintf(eating, sizeof(eating), "%d)", posts_eating);
            eating_w = STRIP_ICON_SZ + 2 + text_width(font, eating);
        }
        width = MAX(width, STRIP_ICON_SZ + 2 + posts_w + eating_w);
    }

    khiter_t kn = kh_get(note, s_notes, key);
    const struct strip_note *note = (kn != kh_end(s_notes)) ? &kh_value(s_notes, kn) : NULL;
    float note_w = 0.0f;
    float note_after_w = 0.0f;
    if(note) {
        note_w = text_width(font, note->text);
        if(note->after_icon) {
            note_after_w = text_width(font, note->after_text);
        }
        width = MAX(width, (note->icon ? STRIP_ICON_SZ + 2 : 0.0f) + note_w
            + (note->after_icon ? STRIP_GAP + STRIP_ICON_SZ + 2 + note_after_w : 0.0f));
    }

    /* What the pool made in the last minute, most first */
    const struct made *made[STRIP_MAX_MADE];
    size_t nmade = made_sorted(key, made, ARR_SIZE(made));

    char rates[STRIP_MAX_MADE][16];
    float rates_w[STRIP_MAX_MADE];
    for(int i = 0; i < nmade; i++) {
        pf_snprintf(rates[i], sizeof(rates[i]), "%d/min", made[i]->total);
        rates_w[i] = text_width(font, rates[i]);
    }

    if(width == 0.0f && nmade == 0)
        return;

    /* The rows start together at an edge that centres the columns of goods
     * shown over the anchor, the other rows running on to the right, so that
     * the strip moves only when a column comes or goes */
    const size_t centred = MAX(ncols, 1);
    const float left = anchor.x - (centred * cell_w + (centred - 1) * STRIP_GAP) / 2.0f;
    const float y = anchor.y + STRIP_DROP;
    const float text_dy = (STRIP_ICON_SZ - font->height) / 2.0f;
    float row_y = y;

    for(int i = 0; i < ngoods; i++) {
        const float cx = left + (i % STRIP_ROW_GOODS) * (cell_w + STRIP_GAP);
        const float cy = y + (i / STRIP_ROW_GOODS) * row_h;
        const struct strip_good *good = &goods[i];
        if(good->icon) {
            draw_strip_icon(canvas, cx, cy, good->icon);
        }
        /* Counts sit right in their cells, so their last digits line up */
        const float tx = cx + STRIP_ICON_SZ + 2 + (count_w - good->count_w);
        draw_strip_text(canvas, font, tx, cy + text_dy, good->count_w, good->count, STRIP_TEXT_CLR);
        draw_trend(canvas, cx + STRIP_ICON_SZ + 2 + count_w + 2, cy + STRIP_ICON_SZ / 2.0f, good->arrow);
    }
    if(more) {
        const float cx = left + last_n * (cell_w + STRIP_GAP);
        draw_strip_text(canvas, font, cx, y + (nrows - 1) * row_h + text_dy, more_w, "...", STRIP_TEXT_CLR);
    }
    row_y += nrows * row_h;

    /* The warning first, then the good's icon and the reason */
    for(int i = 0; i < nhints; i++) {
        draw_warn(canvas, left, row_y + (STRIP_ICON_SZ - WARN_W) / 2.0f, WARN_W);
        float x = left + WARN_W + 2;
        if(hints[i].icon) {
            draw_strip_icon(canvas, x, row_y, hints[i].icon);
        }
        x += STRIP_ICON_SZ + 2;
        draw_strip_text(canvas, font, x, row_y + text_dy, hints[i].text_w, hints[i].text, STRIP_WARN_CLR);
        row_y += row_h;
    }

    float x = left;
    if(ncarriers > 0) {
        draw_strip_icon(canvas, x, row_y, CARRIERS_ICON);
        draw_strip_text(canvas, font, x + STRIP_ICON_SZ + 2, row_y + text_dy, carriers_w, carriers, STRIP_TEXT_CLR);
        x += STRIP_ICON_SZ + 2 + carriers_w + STRIP_GAP;
    }
    if(ngatherers > 0) {
        draw_strip_icon(canvas, x, row_y, GATHERERS_ICON);
        draw_strip_text(canvas, font, x + STRIP_ICON_SZ + 2, row_y + text_dy, gatherers_w, gatherers, STRIP_TEXT_CLR);
    }
    if(ncarriers > 0 || ngatherers > 0) {
        row_y += row_h;
    }
    if(posts[0]) {
        draw_strip_icon(canvas, left, row_y, POSTS_ICON);
        draw_strip_text(canvas, font, left + STRIP_ICON_SZ + 2, row_y + text_dy, posts_w, posts, STRIP_TEXT_CLR);
        if(eating[0]) {
            x = left + STRIP_ICON_SZ + 2 + posts_w;
            draw_strip_icon(canvas, x, row_y, meal_icon());
            draw_strip_text(canvas, font, x + STRIP_ICON_SZ + 2, row_y + text_dy,
                eating_w - STRIP_ICON_SZ - 2, eating, STRIP_TEXT_CLR);
        }
        row_y += row_h;
    }

    if(note) {
        x = left;
        if(note->icon) {
            draw_strip_icon(canvas, x, row_y, note->icon);
            x += STRIP_ICON_SZ + 2;
        }
        draw_strip_text(canvas, font, x, row_y + text_dy, note_w, note->text,
            note->warn ? STRIP_WARN_CLR : STRIP_TEXT_CLR);
        if(note->after_icon) {
            x += note_w + STRIP_GAP;
            draw_strip_icon(canvas, x, row_y, note->after_icon);
            draw_strip_text(canvas, font, x + STRIP_ICON_SZ + 2, row_y + text_dy,
                note_after_w, note->after_text, note->warn ? STRIP_WARN_CLR : STRIP_TEXT_CLR);
        }
        row_y += row_h;
    }

    x = left;
    for(int i = 0; i < nmade; i++) {
        if(made[i]->icon) {
            draw_strip_icon(canvas, x, row_y, made[i]->icon);
        }
        x += STRIP_ICON_SZ + 2;
        draw_strip_text(canvas, font, x, row_y + text_dy, rates_w[i], rates[i], STRIP_TEXT_CLR);
        x += rates_w[i] + STRIP_GAP;
    }
}

static bool strip_maybe_shown(vec2_t anchor, vec2_t vres)
{
    return anchor.x > -STRIP_MAX_EXTENT && anchor.x < vres.x + STRIP_MAX_EXTENT
        && anchor.y > -STRIP_MAX_EXTENT && anchor.y + STRIP_DROP < vres.y;
}

static void draw_strips(struct nk_context *ctx, const struct strip_at *strips, size_t nstrips)
{
    const vec2_t vres = (vec2_t){1920, 1080};
    const vec2_t adj_vres = UI_ArAdjustedVRes(vres);
    struct rect adj_bounds = UI_BoundsForAspectRatio(
        (struct rect){0, 0, vres.x, vres.y},
        vres, adj_vres, ANCHOR_DEFAULT
    );

    nk_style_push_color(ctx, &ctx->style.window.background, nk_rgba(0, 0, 0, 0));
    nk_style_push_style_item(ctx, &ctx->style.window.fixed_background,
        nk_style_item_color(nk_rgba(0, 0, 0, 0)));

    if(nk_begin_with_vres(ctx, "__storage_site_strips__",
        nk_rect(adj_bounds.x, adj_bounds.y, adj_bounds.w, adj_bounds.h),
        NK_WINDOW_NO_INPUT | NK_WINDOW_BACKGROUND | NK_WINDOW_NO_SCROLLBAR,
        (struct nk_vec2i){adj_vres.x, adj_vres.y})) {

        /* In the normal size of whichever face the scripts left active */
        char prev[64], face[64];
        pf_strlcpy(prev, UI_GetActiveFont(), sizeof(prev));
        pf_strlcpy(face, prev, sizeof(face));
        char *suffix = strrchr(face, '.');
        if(suffix && (!strcmp(suffix, ".11") || !strcmp(suffix, ".13") || !strcmp(suffix, ".32"))) {
            *suffix = '\0';
        }
        UI_SetActiveFont(face);

        struct nk_command_buffer *canvas = nk_window_get_canvas(ctx);
        for(int i = 0; i < nstrips; i++) {
            draw_strip(canvas, ctx->style.font, strips[i].key, strips[i].anchor);
        }
        UI_SetActiveFont(prev);
    }
    nk_end(ctx);

    nk_style_pop_color(ctx);
    nk_style_pop_style_item(ctx);
}

static bool strips_at_reserve(size_t n)
{
    if(n <= s_strips_at_cap)
        return true;
    size_t cap = (n > s_strips_at_cap * 2) ? n : s_strips_at_cap * 2;
    struct strip_at *strips = PF_REALLOC(s_strips_at, cap * sizeof(struct strip_at));
    if(!strips)
        return false;
    s_strips_at = strips;
    s_strips_at_cap = cap;
    return true;
}

/* Where the store's strip is anchored on the screen: under its garrison
 * count, if it shows one
 */
static vec2_t strip_anchor(uint32_t key, mat4x4_t *view, mat4x4_t *proj, vec2_t vres)
{
    vec2_t anchor = Entity_TopScreenPosWith(key, view, proj, vres.x, vres.y);
    float garrison = G_Garrison_UIBottom(key);
    if(garrison > 0.0f) {
        anchor.y += garrison - STRIP_DROP + STRIP_GAP_Y;
    }
    return anchor;
}

static void on_update_ui(void *user, void *event)
{
    if(!s_show_ui)
        return;

    struct sval ui_setting;
    ss_e status = Settings_Get("pf.game.storage_site_ui", &ui_setting);
    assert(status == SS_OKAY);
    (void)status;

    if(ui_setting.as_int == SS_UI_SHOW_NEVER)
        return;
    if(!strips_at_reserve(kh_size(s_entity_state_table)))
        return;

    size_t nstrips = 0;
    const uint16_t player_factions = G_GetPlayerControlledFactions();
    const vec2_t adj_vres = UI_ArAdjustedVRes((vec2_t){1920, 1080});
    mat4x4_t view, proj;
    Entity_ScreenMats(&view, &proj);

    uint32_t key;
    struct ss_state *curr;

    kh_foreach_val_ptr(s_entity_state_table, key, curr, {

        if(!(player_factions & (1 << G_GetFactionID(key))))
            continue;

        /* A pool is shown once, over its anchor */
        if(curr->pool) {
            struct ss_state *pool = pool_get(curr->pool);
            if(pool && pool->anchor != key)
                continue;
        }
        if(ui_setting.as_int == SS_UI_SHOW_SELECTED && !pool_selected(key, curr->pool))
            continue;

        vec2_t anchor = strip_anchor(key, &view, &proj, adj_vres);
        if(!G_OverlayShownAt(anchor.x) || !strip_maybe_shown(anchor, adj_vres))
            continue;

        struct obb obb;
        Entity_CurrentOBB(key, &obb, true);
        if(!G_Fog_ObjExplored(player_factions, key, &obb))
            continue;

        s_strips_at[nstrips++] = (struct strip_at){key, anchor};
    });

    if(nstrips > 0) {
        draw_strips(UI_GetContext(), s_strips_at, nstrips);
    }
}

/* Moves every record on by a second, forgetting the second a minute ago */
static void advance_made(void)
{
    s_made_slot = (s_made_slot + 1) % MADE_WINDOW_S;

    for(khiter_t k = kh_begin(s_made); k != kh_end(s_made); k++) {
        if(!kh_exist(s_made, k))
            continue;
        struct made_record *rec = &kh_value(s_made, k);
        size_t left = 0;
        for(int i = 0; i < rec->nmade; i++) {
            struct made *m = &rec->made[i];
            m->total -= m->per_s[s_made_slot];
            m->per_s[s_made_slot] = 0;
            if(m->total > 0) {
                rec->made[left++] = *m;
            }
        }
        rec->nmade = left;
        if(left == 0) {
            kh_del(made, s_made, k);
        }
    }
}

/* The 1 Hz ticks the simulation has run, which a loaded session takes up from the saved one */
static uint32_t seconds_run(void)
{
    return (uint32_t)((G_SimTick() + 59) / 60);
}

static void on_1hz_tick(void *user, void *event)
{
    uint32_t key;
    struct ss_state curr;
    (void)curr;

    s_now_s = seconds_run();
    advance_made();
    s_strip_stamp++;
    kh_foreach(s_entity_state_table, key, curr, {
        struct ss_state *ss = shown_state(key);
        if(ss) {
            update_trends(key, ss);
        }
    });

    for(khiter_t k = kh_begin(s_strips); k != kh_end(s_strips); k++) {
        if(kh_exist(s_strips, k) && kh_value(s_strips, k).stamp != s_strip_stamp) {
            kh_del(strip, s_strips, k);
        }
    }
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

static bool load_nine_patch(struct nk_nine_slice_texpath *out, SDL_RWops *stream)
{
    struct attr attr;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_STRING);
    pf_strlcpy(out->texpath, attr.val.as_string, sizeof(out->texpath));

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->l = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->r = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->t = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    out->b = attr.val.as_int;

    char path[512];
    pf_snprintf(path, sizeof(path), "%s/%s", g_basepath, out->texpath);

    int x, y, components;
    int status = stbi_info(path, &x, &y, &components);
    if(status != 1)
        return false;

    out->w = x;
    out->h = y;
    out->region[0] = 0;
    out->region[1] = 0;
    out->region[2] = x;
    out->region[3] = y;

    return true;
}

static bool skip_window_style(SDL_RWops *stream)
{
    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);

    struct nk_color clr;
    struct nk_nine_slice_texpath slice;
    switch(attr.val.as_int) {
    case NK_STYLE_ITEM_COLOR:
        CHK_TRUE_RET(load_color(&clr, stream));
        break;
    case NK_STYLE_ITEM_TEXPATH:
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        break;
    case NK_STYLE_ITEM_NINE_SLICE_TEXPATH:
        CHK_TRUE_RET(load_nine_patch(&slice, stream));
        break;
    default:
        return false;
    }
    /* The border and font colours */
    CHK_TRUE_RET(load_color(&clr, stream));
    CHK_TRUE_RET(load_color(&clr, stream));
    return true;
}

static bool save_global_resources(int i, SDL_RWops *stream)
{
    struct attr num_global_resources = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_global_resource_tables[i])
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_global_resources, "num_global_resources"));

    const char *resource_key;
    int resource_amount;

    kh_foreach(s_global_resource_tables[i], resource_key, resource_amount, {
    
        struct attr resource_key_attr = (struct attr){ .type = TYPE_STRING, };
        pf_strlcpy(resource_key_attr.val.as_string, resource_key, sizeof(resource_key_attr.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &resource_key_attr, "resource_key"));

        struct attr resource_amount_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = resource_amount
        };
        CHK_TRUE_RET(Attr_Write(stream, &resource_amount_attr, "resource_amount"));
    });
    return true;
}

static bool load_global_resources(int i, SDL_RWops *stream)
{
    struct attr attr;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_resources  = attr.val.as_int;

    for(int j = 0; j < num_resources; j++) {

        struct attr keyattr;
        CHK_TRUE_RET(Attr_Parse(stream, &keyattr, true));
        CHK_TRUE_RET(keyattr.type == TYPE_STRING);
        const char *key = si_intern(keyattr.val.as_string, &s_stringpool, s_stridx);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        int val = attr.val.as_int;

        khiter_t k = kh_get(res, s_global_resource_tables[i], key);
        if(k == kh_end(s_global_resource_tables[i])) {
            k = kh_put(res, s_global_resource_tables[i], key, &(int){0});
        }
        kh_value(s_global_resource_tables[i], k) = val;
    }
    return true;
}

static bool save_global_capacities(int i, SDL_RWops *stream)
{
    struct attr num_global_capacities = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_global_capacity_tables[i])
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_global_capacities, "num_global_capacities"));

    const char *capacity_key;
    int capacity_amount;

    kh_foreach(s_global_capacity_tables[i], capacity_key, capacity_amount, {
    
        struct attr capacity_key_attr = (struct attr){ .type = TYPE_STRING, };
        pf_strlcpy(capacity_key_attr.val.as_string, capacity_key, sizeof(capacity_key_attr.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &capacity_key_attr, "capacity_key"));

        struct attr capacity_amount_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = capacity_amount
        };
        CHK_TRUE_RET(Attr_Write(stream, &capacity_amount_attr, "capacity_amount"));
    });
    return true;
}

static bool load_global_capacities(int i, SDL_RWops *stream)
{
    struct attr attr;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_capacities  = attr.val.as_int;

    for(int j = 0; j < num_capacities; j++) {

        struct attr keyattr;
        CHK_TRUE_RET(Attr_Parse(stream, &keyattr, true));
        CHK_TRUE_RET(keyattr.type == TYPE_STRING);
        const char *key = si_intern(keyattr.val.as_string, &s_stringpool, s_stridx);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        int val = attr.val.as_int;

        khiter_t k = kh_get(res, s_global_capacity_tables[i], key);
        if(k == kh_end(s_global_capacity_tables[i])) {
            k = kh_put(res, s_global_capacity_tables[i], key, &(int){0});
        }
        kh_value(s_global_capacity_tables[i], k) = val;
    }
    return true;
}

static bool save_flows(SDL_RWops *stream)
{
    struct attr num_flows = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_flows)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_flows, "num_flows"));

    const char *key;
    struct flow curr;

    kh_foreach(s_flows, key, curr, {

        struct attr key_attr = (struct attr){ .type = TYPE_STRING, };
        pf_strlcpy(key_attr.val.as_string, key, sizeof(key_attr.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &key_attr, "flow_key"));

        for(int i = 0; i < MAX_FACTIONS; i++) {

            struct attr produced = (struct attr){
                .type = TYPE_INT,
                .val.as_int = curr.produced[i]
            };
            CHK_TRUE_RET(Attr_Write(stream, &produced, "produced"));

            struct attr consumed = (struct attr){
                .type = TYPE_INT,
                .val.as_int = curr.consumed[i]
            };
            CHK_TRUE_RET(Attr_Write(stream, &consumed, "consumed"));
        }
    });
    return true;
}

static bool load_flows(SDL_RWops *stream)
{
    struct attr attr;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_flows = attr.val.as_int;

    for(int j = 0; j < num_flows; j++) {

        struct attr keyattr;
        CHK_TRUE_RET(Attr_Parse(stream, &keyattr, true));
        CHK_TRUE_RET(keyattr.type == TYPE_STRING);
        const char *key = si_intern(keyattr.val.as_string, &s_stringpool, s_stridx);
        CHK_TRUE_RET(key);

        struct flow val;
        for(int i = 0; i < MAX_FACTIONS; i++) {

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            val.produced[i] = attr.val.as_int;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            val.consumed[i] = attr.val.as_int;
        }

        int status;
        khiter_t k = kh_put(flow, s_flows, key, &status);
        CHK_TRUE_RET(status != -1);
        kh_value(s_flows, k) = val;
    }
    return true;
}

static bool storage_site_ui_mode_validate(const struct sval *val)
{
    if(val->type != ST_TYPE_INT)
        return false;
    if(val->as_int < SS_UI_SHOW_ALWAYS || val->as_int > SS_UI_SHOW_NEVER)
        return false;
    return true;
}

/* Throws 'amount' of a resource out of storage onto the ground by the 
 * site, for the scripts to leave lying there to be picked up. Picking it up 
 * again is not production, so the spill is not consumption either. */
static void spill(uint32_t uid, const char *rname, int amount)
{
    if(amount <= 0)
        return;

    int faction = G_GetFactionID(uid);
    if(!G_StorageSite_GetUseAlt(uid)) {
        update_res_delta(rname, -amount, faction);
    }

    vec2_t pos = G_Pos_GetXZ(uid);
    struct ss_spill_event *event = E_Args_Alloc(&s_eventargs, sizeof(struct ss_spill_event));
    *event = (struct ss_spill_event){
        .x = pos.x,
        .z = pos.z,
        .faction_id = faction,
        .name = si_intern(rname, &s_stringpool, s_stridx),
        .amount = amount
    };
    E_Global_Notify(EVENT_RESOURCES_SPILLED, event, ES_ENGINE);
}

static bool save_table(khash_t(int) *table, const char *name, SDL_RWops *stream)
{
    struct attr num = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(table)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num, name));

    const char *key;
    int amount;
    kh_foreach(table, key, amount, {

        struct attr key_attr = (struct attr){ .type = TYPE_STRING, };
        pf_strlcpy(key_attr.val.as_string, key, sizeof(key_attr.val.as_string));
        CHK_TRUE_RET(Attr_Write(stream, &key_attr, "key"));

        struct attr amount_attr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = amount
        };
        CHK_TRUE_RET(Attr_Write(stream, &amount_attr, "amount"));
    });
    return true;
}

static bool load_table(struct ss_state *ss, enum ss_col col, SDL_RWops *stream)
{
    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num = attr.val.as_int;

    for(int i = 0; i < num; i++) {

        struct attr keyattr;
        CHK_TRUE_RET(Attr_Parse(stream, &keyattr, true));
        CHK_TRUE_RET(keyattr.type == TYPE_STRING);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        CHK_TRUE_RET(ss_state_set_key(ss, col, keyattr.val.as_string, attr.val.as_int));
    }
    return true;
}

static bool save_draws(const struct ss_state *ss, SDL_RWops *stream)
{
    struct attr num = (struct attr){
        .type = TYPE_INT,
        .val.as_int = ss->ndraws
    };
    CHK_TRUE_RET(Attr_Write(stream, &num, "num_draws"));

    for(int i = 0; i < ss->ndraws; i++) {

        const struct ss_draw *d = &ss->draws[i];
        struct attr site = (struct attr){
            .type = TYPE_INT,
            .val.as_int = d->site
        };
        CHK_TRUE_RET(Attr_Write(stream, &site, "draw_site"));

        struct attr nmembers = (struct attr){
            .type = TYPE_INT,
            .val.as_int = d->nmembers
        };
        CHK_TRUE_RET(Attr_Write(stream, &nmembers, "draw_members"));

        for(int j = 0; j < d->nmembers; j++) {
            struct attr member = (struct attr){ .type = TYPE_STRING, };
            pf_strlcpy(member.val.as_string, d->members[j], sizeof(member.val.as_string));
            CHK_TRUE_RET(Attr_Write(stream, &member, "draw_member"));
        }

        struct attr rate = (struct attr){
            .type = TYPE_FLOAT,
            .val.as_float = d->rate
        };
        CHK_TRUE_RET(Attr_Write(stream, &rate, "draw_rate"));

        struct attr eff = (struct attr){
            .type = TYPE_FLOAT,
            .val.as_float = d->eff
        };
        CHK_TRUE_RET(Attr_Write(stream, &eff, "draw_eff"));

        struct attr batch = (struct attr){
            .type = TYPE_INT,
            .val.as_int = d->batch
        };
        CHK_TRUE_RET(Attr_Write(stream, &batch, "draw_batch"));

        struct attr cap = (struct attr){
            .type = TYPE_INT,
            .val.as_int = d->cap
        };
        CHK_TRUE_RET(Attr_Write(stream, &cap, "draw_cap"));
    }

    struct attr route = (struct attr){
        .type = TYPE_FLOAT,
        .val.as_float = ss->route_s
    };
    CHK_TRUE_RET(Attr_Write(stream, &route, "route_s"));

    for(int i = 0; i < ss->ndraws; i++) {
        struct attr set_s = (struct attr){
            .type = TYPE_INT,
            .val.as_int = ss->draws[i].set_s
        };
        CHK_TRUE_RET(Attr_Write(stream, &set_s, "draw_set_s"));
    }
    return true;
}

static bool load_draws(struct ss_state *ss, SDL_RWops *stream)
{
    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const int num = attr.val.as_int;
    ss->ndraws = 0;

    for(int i = 0; i < num; i++) {

        struct ss_draw d = {0};
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        d.site = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const int nmembers = attr.val.as_int;

        for(int j = 0; j < nmembers; j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_STRING);
            const char *key = si_intern(attr.val.as_string, &s_stringpool, s_stridx);
            CHK_TRUE_RET(key);
            if(d.nmembers < MAX_DRAW_MEMBERS) {
                d.members[d.nmembers++] = key;
            }
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_FLOAT);
        d.rate = attr.val.as_float;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_FLOAT);
        d.eff = attr.val.as_float;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        d.batch = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        d.cap = attr.val.as_int;

        if(ss->ndraws < MAX_DRAWS) {
            ss->draws[ss->ndraws++] = d;
        }
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_FLOAT);
    ss->route_s = attr.val.as_float;

    /* Saves made before the draws kept when they were set start their smoothing over */
    for(int i = 0; i < num && Attr_NextKeyIs(stream, "draw_set_s"); i++) {
        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        if(i < ss->ndraws) {
            ss->draws[i].set_s = attr.val.as_int;
        }
    }
    return true;
}

/* The sum of a hash per resource amount, for the determinism checks */
static uint64_t hash_amounts(uint32_t uid, const char *what, kh_int_t *amounts, const char *dump)
{
    uint64_t sum = 0;
    const char *rname;
    int amount;

    kh_foreach(amounts, rname, amount, {
        uint64_t h = h64_mix(H64_SEED, uid);
        h = h64_mix(h, kh_str_hash_func(what));
        h = h64_mix(h, kh_str_hash_func(rname));
        h = h64_mix(h, (uint32_t)amount);
        sum += h64_final(h);

        if(dump) {
            printf("%s %u %s %s %d\n", dump, uid, what, rname, amount);
        }
    });
    return sum;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool G_StorageSite_Init(void)
{
    mpa_buff_init(&s_mpool, 1024, 0);

    if(!mpa_buff_reserve(&s_mpool, 1024))
        goto fail_mpool; 
    if(!(s_entity_state_table = kh_init(state)))
        goto fail_table;
    if(!(s_pools = kh_init(state)))
        goto fail_pools;

    for(int i = 0; i < MAX_FACTIONS; i++) {
        if(!(s_global_resource_tables[i] = kh_init(res))) {
            for(--i; i; i--)
                kh_destroy(res, s_global_resource_tables[i]);
            goto fail_res;
        }
    }

    for(int i = 0; i < MAX_FACTIONS; i++) {
        if(!(s_global_capacity_tables[i] = kh_init(res))) {
            for(--i; i; i--)
                kh_destroy(res, s_global_capacity_tables[i]);
            goto fail_cap;
        }
    }

    if(!si_init(&s_stringpool, &s_stridx, 512))
        goto fail_strintern;
    s_stringpool_id++;

    if(!E_Args_Init(&s_eventargs))
        goto fail_eventargs;

    if(!(s_flows = kh_init(flow)))
        goto fail_flows;

    if(!(s_strips = kh_init(strip)))
        goto fail_strips;

    if(!(s_made = kh_init(made)))
        goto fail_made;
    s_made_slot = 0;
    s_now_s = seconds_run();

    if(!(s_gathered = kh_init(gathered)))
        goto fail_gathered;
    if(!(s_imported = kh_init(gathered)))
        goto fail_imported;
    if(!(s_exported = kh_init(gathered)))
        goto fail_exported;

    if(!(s_notes = kh_init(note)))
        goto fail_notes;

    ss_e status;
    (void)status;
    status = Settings_Create((struct setting){
        .name = "pf.game.storage_site_ui",
        .val = (struct sval) {
            .type = ST_TYPE_INT,
            .as_int = SS_UI_SHOW_ALWAYS
        },
        .prio = 0,
        .validate = storage_site_ui_mode_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    E_Global_Register(EVENT_UPDATE_UI, on_update_ui, NULL, G_RUNNING | G_PAUSED_UI_RUNNING | G_PAUSED_FULL);
    E_Global_Register(EVENT_1HZ_TICK, on_1hz_tick, NULL, G_RUNNING);
    s_show_ui = true;
    return true;

fail_notes:
    kh_destroy(gathered, s_exported);
fail_exported:
    kh_destroy(gathered, s_imported);
fail_imported:
    kh_destroy(gathered, s_gathered);
fail_gathered:
    kh_destroy(made, s_made);
fail_made:
    kh_destroy(strip, s_strips);
fail_strips:
    kh_destroy(flow, s_flows);
fail_flows:
    E_Args_Destroy(&s_eventargs);
fail_eventargs:
    si_shutdown(&s_stringpool, s_stridx);
fail_strintern:
    for(int i = 0; i < MAX_FACTIONS; i++)
        kh_destroy(res, s_global_capacity_tables[i]);
fail_cap:
    for(int i = 0; i < MAX_FACTIONS; i++)
        kh_destroy(res, s_global_resource_tables[i]);
fail_res:
    kh_destroy(state, s_pools);
fail_pools:
    kh_destroy(state, s_entity_state_table);
fail_table:
    mpa_buff_destroy(&s_mpool);
fail_mpool:
    return false;
}

void G_StorageSite_Shutdown(void)
{
    E_Global_Unregister(EVENT_1HZ_TICK, on_1hz_tick);
    E_Global_Unregister(EVENT_UPDATE_UI, on_update_ui);

    for(int i = 0; i < MAX_FACTIONS; i++)
        kh_destroy(res, s_global_capacity_tables[i]);
    for(int i = 0; i < MAX_FACTIONS; i++)
        kh_destroy(res, s_global_resource_tables[i]);

    kh_destroy(note, s_notes);
    kh_destroy(gathered, s_exported);
    kh_destroy(gathered, s_imported);
    kh_destroy(gathered, s_gathered);
    kh_destroy(made, s_made);
    kh_destroy(strip, s_strips);
    PF_FREE(s_strips_at);
    s_strips_at = NULL;
    s_strips_at_cap = 0;
    kh_destroy(flow, s_flows);
    E_Args_Destroy(&s_eventargs);
    si_shutdown(&s_stringpool, s_stridx);
    s_stringpool_id++;

    struct ss_state *curr;
    if(s_pools) {
        kh_foreach_ptr(s_pools, curr, {
            ss_goods_free(curr);
        });
    }
    if(s_entity_state_table) {
        kh_foreach_ptr(s_entity_state_table, curr, {
            ss_goods_free(curr);
        });
    }
    kh_destroy(state, s_pools);
    kh_destroy(state, s_entity_state_table);
    s_pools = NULL;
    s_entity_state_table = NULL;
    mpa_buff_destroy(&s_mpool);
}

void G_StorageSite_ClearState(void)
{
    G_StorageSite_Shutdown();
    G_StorageSite_Init();
}

bool G_StorageSite_AddEntity(uint32_t uid)
{
    struct ss_state ss;
    if(!ss_state_init(&ss))
        return false;
    if(!ss_state_set(uid, ss))
        return false;
    return true;
}

void G_StorageSite_RemoveEntity(uint32_t uid)
{
    G_StorageSite_SetNote(uid, NULL, NULL, false, NULL, NULL);

    struct ss_state *ss = ss_state_get(uid);
    if(!ss)
        return;

    if(ss->pool) {
        G_StorageSite_PoolLeave(uid, ss->pool, false);
    }

    const char *key;
    int amount;

    kh_foreach(ss->curr, key, amount, {
        if(!ss->use_alt) {
            update_res_delta(key, -amount, G_GetFactionID(uid));
        }
        record_flow(G_GetFactionID(uid), key, 0, amount);
    });

    khash_t(int) *cap = ss->use_alt ? ss->alt_capacity : ss->capacity;
    kh_foreach(cap, key, amount, {
        update_cap_delta(key, -amount, G_GetFactionID(uid));
    });

    ss_state_destroy(ss);
    ss_state_remove(uid);
}

void G_StorageSite_PoolJoin(uint32_t uid, int pool_id)
{
    struct ss_state *ss = ss_state_get(uid);
    if(!ss || ss->pool == pool_id)
        return;
    assert(!ss->use_alt);

    struct ss_state *pool = pool_get(pool_id);
    if(!pool) {
        struct ss_state newpool;
        if(!ss_state_init(&newpool))
            return;
        int status;
        khiter_t k = kh_put(state, s_pools, pool_id, &status);
        if(status == -1) {
            ss_state_destroy(&newpool);
            return;
        }
        newpool.do_not_take_land = ss->do_not_take_land;
        newpool.do_not_take_water = ss->do_not_take_water;
        newpool.anchor = uid;
        newpool.priority = ss->priority;
        kh_value(s_pools, k) = newpool;
        pool = &kh_value(s_pools, k);
    }

    /* Its draws go with it, to be asked for between the pool's sites */
    for(int i = 0; i < ss->ndraws && pool->ndraws < MAX_DRAWS; i++) {
        pool->draws[pool->ndraws++] = ss->draws[i];
    }
    ss->ndraws = 0;

    const char *key;
    int amount;

    kh_foreach(ss->capacity, key, amount, {
        int prev = 0;
        ss_state_get_key(pool, SS_COL_CAPACITY, key, &prev);
        ss_state_set_key(pool, SS_COL_CAPACITY, key, prev + amount);
    });
    /* The stock moves into the pool: the faction's totals stay the same */
    kh_foreach(ss->curr, key, amount, {
        int prev = 0;
        ss_state_get_key(pool, SS_COL_CURR, key, &prev);
        ss_state_set_key(pool, SS_COL_CURR, key, prev + amount);
    });
    ss_state_clear_col(ss, SS_COL_CURR);
    kh_foreach(ss->desired, key, amount, {
        int prev = 0;
        ss_state_get_key(pool, SS_COL_DESIRED, key, &prev);
        ss_state_set_key(pool, SS_COL_DESIRED, key, MAX(prev, amount));
    });
    kh_foreach(ss->keep, key, amount, {
        int prev = 0;
        ss_state_get_key(pool, SS_COL_KEEP, key, &prev);
        ss_state_set_key(pool, SS_COL_KEEP, key, MAX(prev, amount));
    });
    kh_foreach(ss->held, key, amount, {
        int prev = 0;
        ss_state_get_key(pool, SS_COL_HELD, key, &prev);
        ss_state_set_key(pool, SS_COL_HELD, key, MAX(prev, amount));
    });
    kh_foreach(ss->laid_up, key, amount, {
        int prev = 0;
        ss_state_get_key(pool, SS_COL_LAID_UP, key, &prev);
        ss_state_set_key(pool, SS_COL_LAID_UP, key, MAX(prev, amount));
    });
    kh_foreach(ss->chip, key, amount, {
        if(!ss_state_get_key(pool, SS_COL_CHIP, key, &(int){0})) {
            ss_state_set_key(pool, SS_COL_CHIP, key, amount);
        }
    });

    pool->nmembers++;
    ss->pool = pool_id;
}

void G_StorageSite_PoolLeave(uint32_t uid, int pool_id, bool died)
{
    struct ss_state *ss = ss_state_get(uid);
    if(!ss || ss->pool != pool_id)
        return;
    struct ss_state *pool = pool_get(pool_id);
    ss->pool = 0;
    if(!pool)
        return;

    for(int i = 0; i < pool->ndraws;) {
        if(pool->draws[i].site == uid) {
            draw_remove(pool, i);
        }else{
            i++;
        }
    }

    const char *key;
    int amount;

    kh_foreach(ss->capacity, key, amount, {
        int prev = 0;
        ss_state_get_key(pool, SS_COL_CAPACITY, key, &prev);
        ss_state_set_key(pool, SS_COL_CAPACITY, key, MAX(prev - amount, 0));
    });
    pool->nmembers--;

    if(pool->nmembers <= 0) {
        /* The last site takes back what is left */
        kh_foreach(pool->curr, key, amount, {
            ss_state_set_key(ss, SS_COL_CURR, key, amount);
        });
        ss_state_destroy(pool);
        kh_del(state, s_pools, kh_get(state, s_pools, pool_id));
        return;
    }

    /* What the remaining sites cannot hold goes with the one leaving, which 
     * spills it if it is falling */
    kh_foreach(pool->curr, key, amount, {
        int cap = 0;
        ss_state_get_key(pool, SS_COL_CAPACITY, key, &cap);
        int over = amount - cap;
        if(over <= 0)
            continue;
        ss_state_set_key(pool, SS_COL_CURR, key, cap);
        if(died) {
            spill(uid, key, over);
        }else{
            int own_cap = 0;
            ss_state_get_key(ss, SS_COL_CAPACITY, key, &own_cap);
            int keep = MIN(over, own_cap);
            ss_state_set_key(ss, SS_COL_CURR, key, keep);
            spill(uid, key, over - keep);
        }
    });
    kh_foreach(pool->desired, key, amount, {
        constrain_desired(pool, key);
    });
}

void G_StorageSite_PoolSetAnchor(int pool_id, uint32_t anchor)
{
    struct ss_state *pool = pool_get(pool_id);
    if(!pool)
        return;
    pool->anchor = anchor;
}

void G_StorageSite_OnDeath(uint32_t uid)
{
    struct ss_state *ss = ss_state_get(uid);
    if(!ss)
        return;

    const char *key;
    int amount;
    kh_foreach(ss->curr, key, amount, {
        spill(uid, key, amount);
    });
    ss_state_clear_col(ss, SS_COL_CURR);
}

void G_StorageSite_SetPriority(uint32_t uid, int priority)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, NULL))
        return;
    ss->priority = MAX(SS_PRIORITY_LOW, MIN(priority, SS_PRIORITY_UPKEEP));
}

int G_StorageSite_GetPriority(uint32_t uid)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, NULL))
        return 0;
    return ss->priority;
}

void G_StorageSite_SetKeep(uint32_t uid, const char *rname, int keep)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return;
    ss_state_set_key(ss, SS_COL_KEEP, rname, MAX(keep, 0));
}

int G_StorageSite_GetKeep(uint32_t uid, const char *rname)
{
    int ret = 0;
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    ss_state_get_key(ss, SS_COL_KEEP, rname, &ret);
    return ret;
}

void G_StorageSite_SetHeld(uint32_t uid, const char *rname, int held)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return;
    ss_state_set_key(ss, SS_COL_HELD, rname, MAX(held, 0));
}

int G_StorageSite_GetHeld(uint32_t uid, const char *rname)
{
    int ret = 0;
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    ss_state_get_key(ss, SS_COL_HELD, rname, &ret);
    return ret;
}

void G_StorageSite_SetLaidUp(uint32_t uid, const char *rname, int amount)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return;
    ss_state_set_key(ss, SS_COL_LAID_UP, rname, MAX(amount, 0));
}

int G_StorageSite_GetLaidUp(uint32_t uid, const char *rname)
{
    int ret = 0;
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    ss_state_get_key(ss, SS_COL_LAID_UP, rname, &ret);
    return ret;
}

void G_StorageSite_SetDraw(uint32_t uid, size_t nmembers, const char **members, float per_min,
                           int batch, int cap)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, nmembers > 0 ? members[0] : NULL))
        return;
    nmembers = MIN(nmembers, MAX_DRAW_MEMBERS);

    struct ss_draw *d = NULL;
    for(size_t j = 0; j < nmembers && !d; j++) {
        d = draw_of(ss, uid, members[j]);
    }
    if(per_min <= 0.0f || nmembers == 0) {
        if(d) {
            draw_remove(ss, d - ss->draws);
        }
        return;
    }
    if(!d) {
        if(ss->ndraws == MAX_DRAWS)
            return;
        d = &ss->draws[ss->ndraws++];
        *d = (struct ss_draw){ .site = uid, .eff = per_min };
    }else{
        /* One set higher takes at once; the rest of the way down goes on from here */
        d->eff = MAX(draw_eff(d), per_min);
    }
    d->rate = per_min;
    d->batch = MAX(batch, 0);
    d->cap = MAX(cap, 0);
    d->set_s = s_now_s;
    d->nmembers = 0;
    for(size_t j = 0; j < nmembers; j++) {
        const char *key = si_intern(members[j], &s_stringpool, s_stridx);
        if(key) {
            d->members[d->nmembers++] = key;
        }
    }
}

void G_StorageSite_ClearDraw(uint32_t uid, const char *rname)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return;
    struct ss_draw *d = draw_of(ss, uid, rname);
    if(d) {
        draw_remove(ss, d - ss->draws);
    }
}

float G_StorageSite_GetDraw(uint32_t uid, const char *rname)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    return draw_rate(ss, rname);
}

int G_StorageSite_WorkingStock(uint32_t uid, const char *rname)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    int stock;
    return draw_working_of(ss, rname, &stock);
}

int G_StorageSite_LowMark(uint32_t uid, const char *rname)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    return low_mark(ss, rname);
}

float G_StorageSite_MinutesOfStock(uint32_t uid, const char *rname)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    float rate = draw_rate(ss, rname);
    if(rate <= 0.0f)
        return INFINITY;
    int stock;
    draw_working_of(ss, rname, &stock);
    return stock / rate;
}

size_t G_StorageSite_DrawMembers(uint32_t uid, const char *rname, size_t maxout, const char **out)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    size_t ret = 0;
    for(int i = 0; i < ss->ndraws; i++) {
        const struct ss_draw *d = &ss->draws[i];
        if(!draw_has(d, rname))
            continue;
        for(int j = 0; j < d->nmembers; j++) {
            bool seen = false;
            for(size_t k = 0; k < ret; k++) {
                if(!strcmp(out[k], d->members[j])) {
                    seen = true;
                    break;
                }
            }
            if(!seen && ret < maxout) {
                out[ret++] = d->members[j];
            }
        }
    }
    return ret;
}

uint32_t G_StorageSite_NowS(void)
{
    return s_now_s;
}

const char *G_StorageSite_InternName(const char *name)
{
    return si_intern(name, &s_stringpool, s_stridx);
}

void G_StorageSite_NoteRoute(uint32_t uid, float trip_s)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, NULL))
        return;
    ss->route_s += (trip_s - ss->route_s) * ROUTE_SMOOTH;
}

void G_StorageSite_SetChip(uint32_t uid, const char *rname, enum ss_chip chip)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return;
    ss_state_set_key(ss, SS_COL_CHIP, rname, chip);
}

enum ss_chip G_StorageSite_GetChip(uint32_t uid, const char *rname)
{
    int ret = SS_CHIP_STORE;
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return ret;
    ss_state_get_key(ss, SS_COL_CHIP, rname, &ret);
    return ret;
}

int G_StorageSite_Request(uint32_t uid, const char *rname)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;

    int desired = 0;
    if(ss->use_alt) {
        ss_state_get_key(ss, SS_COL_ALT_DESIRED, rname, &desired);
        return desired;
    }
    ss_state_get_key(ss, SS_COL_DESIRED, rname, &desired);
    desired = MAX(desired, draw_reserve(ss, rname));

    switch(chip_of(ss, rname)) {
    case SS_CHIP_COLLECT:
    case SS_CHIP_RELAY:
    case SS_CHIP_EXPORT:
        return MAX(desired, keep_of(ss, rname) + held_of(ss, rname) + laid_up_of(ss, rname));
    case SS_CHIP_OFF:
        return 0;
    default:
        return desired;
    }
}

static int surplus_beyond(uint32_t uid, const char *rname, enum ss_need need)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    if(ss->use_alt)
        return 0;

    int curr = 0, desired = 0;
    ss_state_get_key(ss, SS_COL_CURR, rname, &curr);
    ss_state_get_key(ss, SS_COL_DESIRED, rname, &desired);
    /* What the site works from stays, like what it was told to keep. One in need
     * may have what another holds of a good beyond what all its goods make up */
    int working = (need == SS_NEED_NONE) ? draw_hold(ss, rname) : draw_reserve(ss, rname);
    if(ss->priority == SS_PRIORITY_URGENT) {
        need = (need == SS_NEED_URGENT_OUT) ? SS_NEED_OUT
             : (need == SS_NEED_NONE) ? SS_NEED_NONE : SS_NEED_DRY;
    }
    if(need == SS_NEED_OUT) {
        /* More than one that is out may hold itself, or they would take it from each other by turns */
        working = MIN(working, (low_mark(ss, rname) + 1) / 2);
    }else if(need == SS_NEED_URGENT_DRY || need == SS_NEED_URGENT_OUT) {
        working = MIN(working, (low_mark(ss, rname) + 7) / 8);
    }

    int held = held_of(ss, rname) + (need == SS_NEED_NONE ? laid_up_of(ss, rname) : 0);
    switch(chip_of(ss, rname)) {
    case SS_CHIP_HOLD:
        return 0;
    case SS_CHIP_OFF:
        return curr;
    case SS_CHIP_RELAY:
    case SS_CHIP_EXPORT:
        /* A relay passes on even what it would work from */
        return MAX(curr - (desired + held), 0);
    default:
        return MAX(curr - MAX(MAX(desired, working), keep_of(ss, rname) + held), 0);
    }
}

enum ss_need G_StorageSite_Need(uint32_t uid, const char *rname)
{
    if(G_StorageSite_GetUseAlt(uid))
        return SS_NEED_NONE;
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return SS_NEED_NONE;
    if(draw_rate(ss, rname) <= 0.0f)
        return SS_NEED_NONE;
    int stock;
    draw_working_of(ss, rname, &stock);
    int low = low_mark(ss, rname);
    if(stock >= low)
        return SS_NEED_NONE;
    bool out = (stock * 4 < low);
    if(ss->priority == SS_PRIORITY_URGENT)
        return out ? SS_NEED_URGENT_OUT : SS_NEED_URGENT_DRY;
    return out ? SS_NEED_OUT : SS_NEED_DRY;
}

int G_StorageSite_Surplus(uint32_t uid, const char *rname)
{
    return surplus_beyond(uid, rname, SS_NEED_NONE);
}

int G_StorageSite_SurplusInNeed(uint32_t uid, const char *rname, enum ss_need need)
{
    return surplus_beyond(uid, rname, need);
}

int G_StorageSite_GetReserve(uint32_t uid, const char *rname)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;

    int desired = 0;
    if(ss->use_alt) {
        ss_state_get_key(ss, SS_COL_ALT_DESIRED, rname, &desired);
        return desired;
    }
    if(chip_of(ss, rname) == SS_CHIP_OFF)
        return 0;
    ss_state_get_key(ss, SS_COL_DESIRED, rname, &desired);
    desired = MAX(desired, draw_reserve(ss, rname));
    return MAX(desired, keep_of(ss, rname) + held_of(ss, rname) + laid_up_of(ss, rname));
}

/* What a building being built may take: all but the player's reserve, as it
 * comes before the stock any building asks for to work from */
int G_StorageSite_SurplusForSite(uint32_t uid, const char *rname, uint32_t site)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    if(ss->use_alt)
        return 0;

    int curr = 0;
    ss_state_get_key(ss, SS_COL_CURR, rname, &curr);
    /* What a district laid up is for its own sites */
    int laid_up = laid_up_of(ss, rname);
    if(laid_up > 0 && G_District_Of(uid) == G_District_Of(site)) {
        laid_up = 0;
    }

    switch(chip_of(ss, rname)) {
    case SS_CHIP_HOLD:
        return 0;
    case SS_CHIP_OFF:
    case SS_CHIP_RELAY:
    case SS_CHIP_EXPORT:
        return MAX(curr - laid_up, 0);
    default:
        return MAX(curr - MAX(keep_of(ss, rname) + laid_up, draw_reserve(ss, rname)), 0);
    }
}

/* What a field being sown again may take: the stock a workshop works from
 * too, as a bare field idles its farmers and food comes first
 */
int G_StorageSite_SurplusForSowing(uint32_t uid, const char *rname)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;
    if(ss->use_alt)
        return 0;

    int curr = 0;
    ss_state_get_key(ss, SS_COL_CURR, rname, &curr);

    switch(chip_of(ss, rname)) {
    case SS_CHIP_HOLD:
        return 0;
    case SS_CHIP_OFF:
    case SS_CHIP_RELAY:
    case SS_CHIP_EXPORT:
        return curr;
    default:
        return MAX(curr - keep_of(ss, rname), 0);
    }
}

bool G_StorageSite_Accepts(uint32_t uid, const char *rname)
{
    return G_StorageSite_GetChip(uid, rname) != SS_CHIP_OFF;
}

static int compare_cands(const void *a, const void *b)
{
    const struct store_cand *ca = a, *cb = b;
    if(ca->dist2 != cb->dist2)
        return (ca->dist2 > cb->dist2) - (ca->dist2 < cb->dist2);
    return (ca->uid > cb->uid) - (ca->uid < cb->uid);
}

uint32_t G_StorageSite_NearestWithPred(vec2_t xz_point, bool (*predicate)(uint32_t ent, void *arg),
                                       void *arg, float max_range)
{
    ASSERT_IN_MAIN_THREAD();
    assert(Sched_UsingBigStack());

    if(kh_size(s_entity_state_table) == 0)
        return NULL_UID;

    /* Every site, so that which are looked at does not hang on the table's order */
    STALLOC(struct store_cand, cands, kh_size(s_entity_state_table));
    size_t ncands = 0;
    const float limit2 = (max_range == 0.0f) ? INFINITY : max_range * max_range;

    uint32_t uid;
    struct ss_state curr;
    (void)curr;
    kh_foreach(s_entity_state_table, uid, curr, {
        vec2_t pos = G_Pos_GetXZ(uid);
        float dx = pos.x - xz_point.x, dz = pos.z - xz_point.z;
        float dist2 = dx * dx + dz * dz;
        if(dist2 <= limit2) {
            cands[ncands++] = (struct store_cand){dist2, uid};
        }
    });

    /* Nearest first, so that the costly predicates run on as few as may be */
    qsort(cands, ncands, sizeof(cands[0]), compare_cands);
    uint32_t ret = NULL_UID;
    for(size_t i = 0; i < ncands; i++) {
        if(predicate(cands[i].uid, arg)) {
            ret = cands[i].uid;
            break;
        }
    }
    STFREE(cands);
    return ret;
}

bool G_StorageSite_IsSaturated(uint32_t uid)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, NULL))
        return false;

    const char *key;
    int amount;
    khash_t(int) *table = ss->use_alt ? ss->alt_capacity : ss->capacity;

    kh_foreach(table, key, amount, {
        int curr = G_StorageSite_GetCurr(uid, key);
        if(curr < amount)
            return false;
    });
    return true;
}

bool G_StorageSite_SetCapacity(uint32_t uid, const char *rname, int max)
{
    struct ss_state *ss = ss_state_get(uid);
    if(stateless_site(ss, rname))
        return false;

    int prev = 0;
    ss_state_get_key(ss, SS_COL_CAPACITY, rname, &prev);
    int delta = max - prev;

    if(!ss->use_alt) {
        update_cap_delta(rname, delta, G_GetFactionID(uid));
    }

    bool ret = ss_state_set_key(ss, SS_COL_CAPACITY, rname, max);
    constrain_desired(ss, rname);

    struct ss_state *pool = ss->pool ? pool_get(ss->pool) : NULL;
    if(pool) {
        int pool_prev = 0;
        ss_state_get_key(pool, SS_COL_CAPACITY, rname, &pool_prev);
        ss_state_set_key(pool, SS_COL_CAPACITY, rname, pool_prev + delta);
        constrain_desired(pool, rname);
    }
    return ret;
}

int G_StorageSite_GetCapacity(uint32_t uid, const char *rname)
{
    int ret = DEFAULT_CAPACITY;
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return ret;

    ss_state_get_key(ss, ss->use_alt ? SS_COL_ALT_CAPACITY : SS_COL_CAPACITY, rname, &ret);
    return ret;
}

int G_StorageSite_GetOwnCapacity(uint32_t uid, const char *rname)
{
    int ret = DEFAULT_CAPACITY;
    struct ss_state *ss = ss_state_get(uid);
    if(stateless_site(ss, rname))
        return ret;
    ss_state_get_key(ss, SS_COL_CAPACITY, rname, &ret);
    return ret;
}

bool G_StorageSite_SetCurr(uint32_t uid, const char *rname, int curr)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return false;

    int cap = 0;
    ss_state_get_key(ss, ss->use_alt ? SS_COL_ALT_CAPACITY : SS_COL_CAPACITY, rname, &cap);

    if(curr > cap)
        return false;
    if(curr < 0)
        return false;

    int prev = 0;
    ss_state_get_key(ss, SS_COL_CURR, rname, &prev);
    int delta = curr - prev;
    /* What is brought to a building being raised is spent: the realm's count leaves it out */
    if(!ss->use_alt) {
        update_res_delta(rname, delta, G_GetFactionID(uid));
    }

    if(delta) {
        struct ss_delta_event *event = E_Args_Alloc(&s_eventargs, sizeof(struct ss_delta_event));
        *event = (struct ss_delta_event){
            .name = si_intern(rname, &s_stringpool, s_stridx),
            .delta = delta
        };
        E_Entity_Notify(EVENT_STORAGE_SITE_AMOUNT_CHANGED, uid, event, ES_ENGINE);
    }

    return ss_state_set_key(ss, SS_COL_CURR, rname, curr);
}

int G_StorageSite_GetCurr(uint32_t uid, const char *rname)
{
    int ret = 0;
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return 0;

    ss_state_get_key(ss, SS_COL_CURR, rname, &ret);
    return ret;
}

bool G_StorageSite_SetDesired(uint32_t uid, const char *rname, int des)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return false;
    bool ret = ss_state_set_key(ss, SS_COL_DESIRED, rname, des);
    constrain_desired(ss, rname);
    return ret;
}

int G_StorageSite_GetDesired(uint32_t uid, const char *rname)
{
    int ret = DEFAULT_CAPACITY;
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return ret;

    ss_state_get_key(ss, SS_COL_DESIRED, rname, &ret);
    return ret;
}

int G_StorageSite_GetPlayerStored(const char *rname)
{
    int ret = 0;
    uint16_t pfacs = G_GetPlayerControlledFactions();

    for(int i = 0; i < MAX_FACTIONS; i++) {
        if(!(pfacs & (0x1 << i)))
            continue;
        khiter_t k = kh_get(res, s_global_resource_tables[i], rname);
        if(k == kh_end(s_global_resource_tables[i]))
            continue;
        ret += kh_value(s_global_resource_tables[i], k);
    }
    return ret;
}

int G_StorageSite_GetFactionStored(int faction, const char *rname)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return 0;
    khiter_t k = kh_get(res, s_global_resource_tables[faction], rname);
    if(k == kh_end(s_global_resource_tables[faction]))
        return 0;
    return kh_value(s_global_resource_tables[faction], k);
}

int G_StorageSite_GetFactionCapacity(int faction, const char *rname)
{
    if(faction < 0 || faction >= MAX_FACTIONS)
        return 0;
    khiter_t k = kh_get(res, s_global_capacity_tables[faction], rname);
    if(k == kh_end(s_global_capacity_tables[faction]))
        return 0;
    return kh_value(s_global_capacity_tables[faction], k);
}

int G_StorageSite_GetPlayerCapacity(const char *rname)
{
    int ret = 0;
    uint16_t pfacs = G_GetPlayerControlledFactions();

    for(int i = 0; i < MAX_FACTIONS; i++) {
        if(!(pfacs & (0x1 << i)))
            continue;
        khiter_t k = kh_get(res, s_global_capacity_tables[i], rname);
        if(k == kh_end(s_global_capacity_tables[i]))
            continue;
        ret += kh_value(s_global_capacity_tables[i], k);
    }
    return ret;
}

void G_StorageSite_RecordProduced(int faction_id, const char *rname, int amount)
{
    record_flow(faction_id, rname, amount, 0);
}

static void add_total(khash_t(gathered) *table, int district, const char *rname, int amount)
{
    if(amount <= 0 || !district)
        return;

    int status;
    khiter_t k = kh_put(gathered, table, district, &status);
    if(status == -1)
        return;
    struct gathered_record *rec = &kh_value(table, k);
    if(status != 0) {
        rec->ngoods = 0;
    }

    const char *key = si_intern(rname, &s_stringpool, s_stridx);
    if(!key)
        return;
    for(int i = 0; i < rec->ngoods; i++) {
        if(rec->goods[i].name == key) {
            rec->goods[i].total += amount;
            return;
        }
    }
    if(rec->ngoods == ARR_SIZE(rec->goods))
        return;
    rec->goods[rec->ngoods++] = (struct gathered){key, amount};
}

static size_t totals_of(khash_t(gathered) *table, int district, const char **out_names, int *out_totals,
                        size_t maxout)
{
    khiter_t k = kh_get(gathered, table, district);
    if(k == kh_end(table))
        return 0;
    const struct gathered_record *rec = &kh_value(table, k);
    size_t ret = MIN(rec->ngoods, maxout);
    for(int i = 0; i < ret; i++) {
        out_names[i] = rec->goods[i].name;
        out_totals[i] = rec->goods[i].total;
    }
    return ret;
}

void G_StorageSite_RecordGathered(uint32_t uid, const char *rname, int amount)
{
    add_total(s_gathered, G_District_Of(uid), rname, amount);
}

void G_StorageSite_RecordCarried(uint32_t src, uint32_t dest, const char *rname, int amount)
{
    if(!G_EntityExists(src) || !G_EntityExists(dest))
        return;
    int from = G_District_Of(src);
    int to = G_District_Of(dest);
    if(from == to)
        return;
    add_total(s_exported, from, rname, amount);
    add_total(s_imported, to, rname, amount);
}

size_t G_StorageSite_DistrictGathered(int district, const char **out_names, int *out_totals, size_t maxout)
{
    return totals_of(s_gathered, district, out_names, out_totals, maxout);
}

size_t G_StorageSite_DistrictImported(int district, const char **out_names, int *out_totals, size_t maxout)
{
    return totals_of(s_imported, district, out_names, out_totals, maxout);
}

size_t G_StorageSite_DistrictExported(int district, const char **out_names, int *out_totals, size_t maxout)
{
    return totals_of(s_exported, district, out_names, out_totals, maxout);
}

void G_StorageSite_SetNote(uint32_t uid, const char *icon, const char *text, bool warn,
                           const char *after_icon, const char *after_text)
{
    if(!text) {
        khiter_t k = kh_get(note, s_notes, uid);
        if(k != kh_end(s_notes)) {
            kh_del(note, s_notes, k);
        }
        return;
    }

    int status;
    khiter_t k = kh_put(note, s_notes, uid, &status);
    if(status == -1)
        return;
    struct strip_note *note = &kh_value(s_notes, k);
    note->icon = icon ? si_intern(icon, &s_stringpool, s_stridx) : NULL;
    pf_strlcpy(note->text, text, sizeof(note->text));
    note->warn = warn;
    note->after_icon = (after_icon && after_text) ? si_intern(after_icon, &s_stringpool, s_stridx) : NULL;
    pf_strlcpy(note->after_text, after_text ? after_text : "", sizeof(note->after_text));
}

void G_StorageSite_RecordMade(uint32_t uid, const char *name, const char *icon, int amount)
{
    if(amount <= 0)
        return;

    int status;
    khiter_t k = kh_put(made, s_made, strip_key(uid), &status);
    if(status == -1)
        return;
    struct made_record *rec = &kh_value(s_made, k);
    if(status != 0) {
        rec->nmade = 0;
    }

    const char *key = si_intern(name, &s_stringpool, s_stridx);
    if(!key)
        return;
    struct made *m = NULL;
    for(int i = 0; i < rec->nmade; i++) {
        if(rec->made[i].name == key) {
            m = &rec->made[i];
            break;
        }
    }
    if(!m) {
        if(rec->nmade == ARR_SIZE(rec->made))
            return;
        m = &rec->made[rec->nmade++];
        *m = (struct made){ .name = key };
    }
    if(icon) {
        m->icon = si_intern(icon, &s_stringpool, s_stridx);
    }else if(!m->icon) {
        const char *ricon = G_Resource_GetIcon(name);
        m->icon = ricon ? si_intern(ricon, &s_stringpool, s_stridx) : NULL;
    }

    int prev = m->per_s[s_made_slot];
    m->per_s[s_made_slot] = MIN(UINT16_MAX, prev + amount);
    m->total += m->per_s[s_made_slot] - prev;
}

int G_StorageSite_MadePerMinute(uint32_t uid, const char *name)
{
    khiter_t k = kh_get(made, s_made, strip_key(uid));
    if(k == kh_end(s_made))
        return 0;
    const char *key = si_intern(name, &s_stringpool, s_stridx);
    const struct made_record *rec = &kh_value(s_made, k);
    for(int i = 0; i < rec->nmade; i++) {
        if(rec->made[i].name == key)
            return rec->made[i].total;
    }
    return 0;
}

void G_StorageSite_RecordConsumed(int faction_id, const char *rname, int amount)
{
    record_flow(faction_id, rname, 0, amount);
}

int G_StorageSite_GetPlayerProduced(const char *rname)
{
    return player_flow_total(rname, true);
}

int G_StorageSite_GetPlayerConsumed(const char *rname)
{
    return player_flow_total(rname, false);
}

int G_StorageSite_GetAllNames(size_t maxout, const char *out[])
{
    size_t ret = 0;
    const char *key;

    kh_foreach_key(s_flows, key, {
        ret = add_unique_name(key, ret, maxout, out);
    });
    for(int i = 0; i < MAX_FACTIONS; i++) {
        kh_foreach_key(s_global_resource_tables[i], key, {
            ret = add_unique_name(key, ret, maxout, out);
        });
    }
    return ret;
}

int G_StorageSite_GetStorableResources(uint32_t uid, size_t maxout, const char *out[])
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, NULL))
        return 0;
    return ss_get_keys(ss, out, maxout);
}

const char *G_StorageSite_StripLine(uint32_t uid, const char *rname)
{
    khiter_t k = kh_get(strip, s_strips, strip_key(uid));
    if(k == kh_end(s_strips))
        return NULL;
    /* The trends are keyed by the interned name */
    const char *key = si_intern(rname, &s_stringpool, s_stridx);
    const struct trend *trend = key ? trend_find(&kh_value(s_strips, k), key) : NULL;
    return trend ? trend->hint : NULL;
}

void G_StorageSite_SetShowUI(bool show)
{
    s_show_ui = show;
}

bool G_StorageSite_GetShowUI(void)
{
    return s_show_ui;
}

void G_StorageSite_GetAll(vec_entity_t *out)
{
    uint32_t uid;
    kh_foreach_key(s_entity_state_table, uid, {
        vec_entity_push(out, uid);
    });
}

bool G_StorageSite_GetDoNotTakeLand(uint32_t uid)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, NULL))
        return false;
    return ss->do_not_take_land;
}

void G_StorageSite_SetDoNotTakeLand(uint32_t uid, bool on)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, NULL))
        return;
    ss->do_not_take_land = on;
}

bool G_StorageSite_GetDoNotTakeWater(uint32_t uid)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, NULL))
        return false;
    return ss->do_not_take_water;
}

void G_StorageSite_SetDoNotTakeWater(uint32_t uid, bool on)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, NULL))
        return;
    ss->do_not_take_water = on;
}

bool G_StorageSite_GetDoNotTake(uint32_t flags, uint32_t uid)
{
    if(flags & ENTITY_FLAG_WATER) {
        return G_StorageSite_GetDoNotTakeWater(uid);
    }else{
        return G_StorageSite_GetDoNotTakeLand(uid);
    }
}

void G_StorageSite_SetUseAlt(uint32_t uid, bool use)
{
    struct ss_state *ss = ss_state_get(uid);
    if(stateless_site(ss, NULL))
        return;

    if(use == ss->use_alt)
        return;

    const char *key;
    int amount;

    if(use) {
        kh_foreach(ss->capacity, key, amount, {
            update_cap_delta(key, -amount, G_GetFactionID(uid));
        });
        kh_foreach(ss->alt_capacity, key, amount, {
            update_cap_delta(key, amount, G_GetFactionID(uid));
        });
    }else{
        kh_foreach(ss->alt_capacity, key, amount, {
            update_cap_delta(key, -amount, G_GetFactionID(uid));
        });
        kh_foreach(ss->capacity, key, amount, {
            update_cap_delta(key, amount, G_GetFactionID(uid));
        });
    }
    ss->use_alt = use;
}

bool G_StorageSite_GetUseAlt(uint32_t uid)
{
    struct ss_state *ss = ss_state_get(uid);
    if(stateless_site(ss, NULL))
        return false;
    return ss->use_alt;
}

void G_StorageSite_ClearAlt(uint32_t uid)
{
    struct ss_state *ss = ss_state_get(uid);
    if(stateless_site(ss, NULL))
        return;

    if(ss->use_alt) {
        const char *key;
        int amount;

        kh_foreach(ss->alt_capacity, key, amount, {
            update_cap_delta(key, -amount, G_GetFactionID(uid));
        });
    }

    ss_state_clear_col(ss, SS_COL_ALT_CAPACITY);
    ss_state_clear_col(ss, SS_COL_ALT_DESIRED);
}

void G_StorageSite_ClearCurr(uint32_t uid)
{
    struct ss_state *ss = ss_state_get(uid);
    if(stateless_site(ss, NULL))
        return;

    const char *key;
    int amount;

    kh_foreach(ss->alt_capacity, key, amount, {
        update_cap_delta(key, -amount, G_GetFactionID(uid));
    });

    kh_foreach(ss->curr, key, amount, {
        if(!ss->use_alt) {
            update_res_delta(key, -amount, G_GetFactionID(uid));
        }
        record_flow(G_GetFactionID(uid), key, 0, amount);
    });
    ss_state_clear_col(ss, SS_COL_CURR);
}

bool G_StorageSite_SetAltCapacity(uint32_t uid, const char *rname, int max)
{
    struct ss_state *ss = ss_state_get(uid);
    if(stateless_site(ss, rname))
        return false;

    int prev = 0;
    ss_state_get_key(ss, SS_COL_ALT_CAPACITY, rname, &prev);
    int delta = max - prev;

    if(ss->use_alt) {
        update_cap_delta(rname, delta, G_GetFactionID(uid));
    }

    bool ret = ss_state_set_key(ss, SS_COL_ALT_CAPACITY, rname, max);
    constrain_desired(ss, rname);
    return ret;
}

int G_StorageSite_GetAltCapacity(uint32_t uid, const char *rname)
{
    int ret = DEFAULT_CAPACITY;
    struct ss_state *ss = ss_state_get(uid);
    if(stateless_site(ss, rname))
        return ret;

    ss_state_get_key(ss, SS_COL_ALT_CAPACITY, rname, &ret);
    return ret;
}

bool G_StorageSite_SetAltDesired(uint32_t uid, const char *rname, int des)
{
    struct ss_state *ss = ss_state_get(uid);
    if(stateless_site(ss, rname))
        return false;
    bool ret = ss_state_set_key(ss, SS_COL_ALT_DESIRED, rname, des);
    constrain_desired(ss, rname);
    return ret;
}

int G_StorageSite_GetAltDesired(uint32_t uid, const char *rname)
{
    int ret = DEFAULT_CAPACITY;
    struct ss_state *ss = ss_state_get(uid);
    if(stateless_site(ss, rname))
        return ret;

    ss_state_get_key(ss, SS_COL_ALT_DESIRED, rname, &ret);
    return ret;
}

void G_StorageSite_UpdateFaction(uint32_t uid, int oldfac, int newfac)
{
    struct ss_state *ss = ss_state_get(uid);
    if(!ss)
        return;

    const char *key;
    int amount;

    khash_t(int) *cap = ss->use_alt ? ss->alt_capacity : ss->capacity;
    kh_foreach(cap, key, amount, {
        update_cap_delta(key, -amount, oldfac);
        update_cap_delta(key,  amount, newfac);
    });

    if(ss->use_alt)
        return;
    kh_foreach(ss->curr, key, amount, {
        update_res_delta(key, -amount, oldfac);
        update_res_delta(key,  amount, newfac);
    });
}

bool G_StorageSite_Desires(uint32_t uid, const char *rname)
{
    struct ss_state *ss = ss_view(uid);
    if(stateless_site(ss, rname))
        return false;
    int rcurr = 0;
    ss_state_get_key(ss, SS_COL_CURR, rname, &rcurr);
    return G_StorageSite_Request(uid, rname) > rcurr;
}

int G_StorageSite_BoundFor(uint32_t uid)
{
    return bound_for(uid);
}

int G_StorageSite_BoundForGood(uint32_t uid, const char *rname)
{
    return bound_for_good(uid, rname);
}

int G_StorageSite_Gatherers(uint32_t uid, const char *rname)
{
    return gatherers_for(uid, rname);
}

int G_StorageSite_Builders(uint32_t uid)
{
    return count_pool(uid, DUTY_BUILD, NULL);
}

float G_StorageSite_Rate(uint32_t uid, const char *rname)
{
    return good_rate(uid, rname);
}

static bool save_made(SDL_RWops *stream)
{
    struct attr slot = (struct attr){
        .type = TYPE_INT,
        .val.as_int = s_made_slot
    };
    CHK_TRUE_RET(Attr_Write(stream, &slot, "made_slot"));

    struct attr num = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_made)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num, "num_made"));

    uint64_t key;
    struct made_record *rec;
    kh_foreach_val_ptr(s_made, key, rec, {
        struct attr attrs[] = {
            {.type = TYPE_INT, .val.as_int = (int)(key >> 32)},
            {.type = TYPE_INT, .val.as_int = (int)(uint32_t)key},
            {.type = TYPE_INT, .val.as_int = rec->nmade},
        };
        for(int i = 0; i < ARR_SIZE(attrs); i++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[i], "made_record"));
        }
        for(int i = 0; i < rec->nmade; i++) {
            const struct made *m = &rec->made[i];
            struct attr name = (struct attr){ .type = TYPE_STRING };
            pf_strlcpy(name.val.as_string, m->name, sizeof(name.val.as_string));
            CHK_TRUE_RET(Attr_Write(stream, &name, "made_name"));

            struct attr icon = (struct attr){ .type = TYPE_STRING, .val.as_string = {"null"} };
            if(m->icon) {
                pf_strlcpy(icon.val.as_string, m->icon, sizeof(icon.val.as_string));
            }
            CHK_TRUE_RET(Attr_Write(stream, &icon, "made_icon"));

            for(int j = 0; j < MADE_WINDOW_S; j++) {
                struct attr per_s = (struct attr){
                    .type = TYPE_INT,
                    .val.as_int = m->per_s[j]
                };
                CHK_TRUE_RET(Attr_Write(stream, &per_s, "made_per_s"));
            }
        }
        Sched_TryYield();
    });
    return true;
}

static bool load_made(SDL_RWops *stream)
{
    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    CHK_TRUE_RET(attr.val.as_int >= 0 && attr.val.as_int < MADE_WINDOW_S);
    s_made_slot = attr.val.as_int;

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const int num = attr.val.as_int;

    kh_clear(made, s_made);
    for(int i = 0; i < num; i++) {

        struct attr a[3];
        for(int j = 0; j < ARR_SIZE(a); j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &a[j], true));
            CHK_TRUE_RET(a[j].type == TYPE_INT);
        }
        uint64_t key = ((uint64_t)(uint32_t)a[0].val.as_int << 32) | (uint32_t)a[1].val.as_int;
        CHK_TRUE_RET(a[2].val.as_int >= 0 && a[2].val.as_int <= ARR_SIZE(((struct made_record*)0)->made));

        int status;
        khiter_t k = kh_put(made, s_made, key, &status);
        CHK_TRUE_RET(status != -1);
        struct made_record *rec = &kh_value(s_made, k);
        rec->nmade = a[2].val.as_int;

        for(int j = 0; j < rec->nmade; j++) {
            struct made *m = &rec->made[j];
            *m = (struct made){0};

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_STRING);
            m->name = si_intern(attr.val.as_string, &s_stringpool, s_stridx);
            CHK_TRUE_RET(m->name);

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_STRING);
            if(strcmp(attr.val.as_string, "null")) {
                m->icon = si_intern(attr.val.as_string, &s_stringpool, s_stridx);
            }

            for(int n = 0; n < MADE_WINDOW_S; n++) {
                CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
                CHK_TRUE_RET(attr.type == TYPE_INT);
                m->per_s[n] = attr.val.as_int;
                m->total += m->per_s[n];
            }
        }
        Sched_TryYield();
    }
    return true;
}

static bool save_totals(khash_t(gathered) *table, const char *name, SDL_RWops *stream)
{
    struct attr num = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(table)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num, name));

    int district;
    struct gathered_record *rec;
    kh_foreach_val_ptr(table, district, rec, {
        struct attr attrs[] = {
            {.type = TYPE_INT, .val.as_int = district},
            {.type = TYPE_INT, .val.as_int = rec->ngoods},
        };
        for(int i = 0; i < ARR_SIZE(attrs); i++) {
            CHK_TRUE_RET(Attr_Write(stream, &attrs[i], "totals_district"));
        }
        for(int i = 0; i < rec->ngoods; i++) {
            struct attr good = (struct attr){ .type = TYPE_STRING };
            pf_strlcpy(good.val.as_string, rec->goods[i].name, sizeof(good.val.as_string));
            CHK_TRUE_RET(Attr_Write(stream, &good, "totals_good"));

            struct attr total = (struct attr){
                .type = TYPE_INT,
                .val.as_int = rec->goods[i].total
            };
            CHK_TRUE_RET(Attr_Write(stream, &total, "totals_total"));
        }
    });
    return true;
}

static bool load_totals(khash_t(gathered) *table, SDL_RWops *stream)
{
    struct attr attr;
    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const int num = attr.val.as_int;

    kh_clear(gathered, table);
    for(int i = 0; i < num; i++) {

        struct attr district, ngoods;
        CHK_TRUE_RET(Attr_Parse(stream, &district, true));
        CHK_TRUE_RET(district.type == TYPE_INT);
        CHK_TRUE_RET(Attr_Parse(stream, &ngoods, true));
        CHK_TRUE_RET(ngoods.type == TYPE_INT);

        int status;
        khiter_t k = kh_put(gathered, table, district.val.as_int, &status);
        CHK_TRUE_RET(status != -1);
        struct gathered_record *rec = &kh_value(table, k);
        rec->ngoods = 0;

        for(int j = 0; j < ngoods.val.as_int; j++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_STRING);
            const char *name = si_intern(attr.val.as_string, &s_stringpool, s_stridx);
            CHK_TRUE_RET(name);

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            if(rec->ngoods < ARR_SIZE(rec->goods)) {
                rec->goods[rec->ngoods++] = (struct gathered){name, attr.val.as_int};
            }
        }
    }
    return true;
}

bool G_StorageSite_SaveState(struct SDL_RWops *stream)
{
    struct attr num_ents = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_entity_state_table)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_ents, "num_ents"));
    Sched_TryYield();

    uint32_t key;
    struct ss_state curr;

    kh_foreach(s_entity_state_table, key, curr, {

        struct attr uid = (struct attr){
            .type = TYPE_INT,
            .val.as_int = key
        };
        CHK_TRUE_RET(Attr_Write(stream, &uid, "uid"));

        struct attr use_alt = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr.use_alt
        };
        CHK_TRUE_RET(Attr_Write(stream, &use_alt, "use_alt"));

        struct attr num_capacity = (struct attr){
            .type = TYPE_INT,
            .val.as_int = kh_size(curr.capacity)
        };
        CHK_TRUE_RET(Attr_Write(stream, &num_capacity, "num_capacity"));

        const char *cap_key;
        int cap_amount;
        kh_foreach(curr.capacity, cap_key, cap_amount, {
        
            struct attr cap_key_attr = (struct attr){ .type = TYPE_STRING, };
            pf_strlcpy(cap_key_attr.val.as_string, cap_key, sizeof(cap_key_attr.val.as_string));
            CHK_TRUE_RET(Attr_Write(stream, &cap_key_attr, "cap_key"));

            struct attr cap_amount_attr = (struct attr){
                .type = TYPE_INT,
                .val.as_int = cap_amount
            };
            CHK_TRUE_RET(Attr_Write(stream, &cap_amount_attr, "cap_amount"));
        });

        struct attr num_curr = (struct attr){
            .type = TYPE_INT,
            .val.as_int = kh_size(curr.curr)
        };
        CHK_TRUE_RET(Attr_Write(stream, &num_curr, "num_curr"));

        const char *curr_key;
        int curr_amount;
        kh_foreach(curr.curr, curr_key, curr_amount, {
        
            struct attr curr_key_attr = (struct attr){ .type = TYPE_STRING, };
            pf_strlcpy(curr_key_attr.val.as_string, curr_key, sizeof(curr_key_attr.val.as_string));
            CHK_TRUE_RET(Attr_Write(stream, &curr_key_attr, "curr_key"));

            struct attr curr_amount_attr = (struct attr){
                .type = TYPE_INT,
                .val.as_int = curr_amount
            };
            CHK_TRUE_RET(Attr_Write(stream, &curr_amount_attr, "curr_amount"));
        });

        struct attr num_desired = (struct attr){
            .type = TYPE_INT,
            .val.as_int = kh_size(curr.desired)
        };
        CHK_TRUE_RET(Attr_Write(stream, &num_desired, "num_desired"));

        const char *desired_key;
        int desired_amount;
        kh_foreach(curr.desired, desired_key, desired_amount, {
        
            struct attr desired_key_attr = (struct attr){ .type = TYPE_STRING, };
            pf_strlcpy(desired_key_attr.val.as_string, desired_key, sizeof(desired_key_attr.val.as_string));
            CHK_TRUE_RET(Attr_Write(stream, &desired_key_attr, "desired_key"));

            struct attr desired_amount_attr = (struct attr){
                .type = TYPE_INT,
                .val.as_int = desired_amount
            };
            CHK_TRUE_RET(Attr_Write(stream, &desired_amount_attr, "desired_amount"));
        });

        struct attr num_alt_cap = (struct attr){
            .type = TYPE_INT,
            .val.as_int = kh_size(curr.alt_capacity)
        };
        CHK_TRUE_RET(Attr_Write(stream, &num_alt_cap, "num_alt_cap"));

        const char *alt_cap_key;
        int alt_cap_amount;
        kh_foreach(curr.alt_capacity, alt_cap_key, alt_cap_amount, {
        
            struct attr alt_cap_key_attr = (struct attr){ .type = TYPE_STRING, };
            pf_strlcpy(alt_cap_key_attr.val.as_string, alt_cap_key, sizeof(alt_cap_key_attr.val.as_string));
            CHK_TRUE_RET(Attr_Write(stream, &alt_cap_key_attr, "alt_cap_key"));

            struct attr alt_cap_amount_attr = (struct attr){
                .type = TYPE_INT,
                .val.as_int = alt_cap_amount
            };
            CHK_TRUE_RET(Attr_Write(stream, &alt_cap_amount_attr, "alt_cap_amount"));
        });

        struct attr num_alt_desired = (struct attr){
            .type = TYPE_INT,
            .val.as_int = kh_size(curr.alt_desired)
        };
        CHK_TRUE_RET(Attr_Write(stream, &num_alt_desired, "num_alt_desired"));

        const char *alt_desired_key;
        int alt_desired_amount;
        kh_foreach(curr.alt_desired, alt_desired_key, alt_desired_amount, {
        
            struct attr alt_desired_key_attr = (struct attr){ .type = TYPE_STRING, };
            pf_strlcpy(alt_desired_key_attr.val.as_string, alt_desired_key, sizeof(alt_desired_key_attr.val.as_string));
            CHK_TRUE_RET(Attr_Write(stream, &alt_desired_key_attr, "alt_desired_key"));

            struct attr alt_desired_amount_attr = (struct attr){
                .type = TYPE_INT,
                .val.as_int = alt_desired_amount
            };
            CHK_TRUE_RET(Attr_Write(stream, &alt_desired_amount_attr, "alt_desired_amount"));
        });

        struct attr do_not_take_land = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr.do_not_take_land
        };
        CHK_TRUE_RET(Attr_Write(stream, &do_not_take_land, "do_not_take_land"));

        struct attr do_not_take_water = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr.do_not_take_water
        };
        CHK_TRUE_RET(Attr_Write(stream, &do_not_take_water, "do_not_take_water"));

        struct attr pool = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.pool
        };
        CHK_TRUE_RET(Attr_Write(stream, &pool, "pool"));

        struct attr priority = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.priority
        };
        CHK_TRUE_RET(Attr_Write(stream, &priority, "priority"));
        CHK_TRUE_RET(save_table(curr.keep, "num_keep", stream));
        CHK_TRUE_RET(save_table(curr.chip, "num_chip", stream));
        CHK_TRUE_RET(save_table(curr.held, "num_held", stream));
        CHK_TRUE_RET(save_table(curr.laid_up, "num_laid_up", stream));
        CHK_TRUE_RET(save_draws(&curr, stream));
        Sched_TryYield();
    });

    struct attr num_pools = (struct attr){
        .type = TYPE_INT,
        .val.as_int = kh_size(s_pools)
    };
    CHK_TRUE_RET(Attr_Write(stream, &num_pools, "num_pools"));

    int pool_id;
    kh_foreach(s_pools, pool_id, curr, {

        struct attr id = (struct attr){
            .type = TYPE_INT,
            .val.as_int = pool_id
        };
        CHK_TRUE_RET(Attr_Write(stream, &id, "pool_id"));

        struct attr nmembers = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.nmembers
        };
        CHK_TRUE_RET(Attr_Write(stream, &nmembers, "nmembers"));

        struct attr anchor = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.anchor
        };
        CHK_TRUE_RET(Attr_Write(stream, &anchor, "anchor"));

        struct attr do_not_take_land = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr.do_not_take_land
        };
        CHK_TRUE_RET(Attr_Write(stream, &do_not_take_land, "do_not_take_land"));

        struct attr do_not_take_water = (struct attr){
            .type = TYPE_BOOL,
            .val.as_bool = curr.do_not_take_water
        };
        CHK_TRUE_RET(Attr_Write(stream, &do_not_take_water, "do_not_take_water"));

        CHK_TRUE_RET(save_table(curr.capacity, "num_capacity", stream));
        CHK_TRUE_RET(save_table(curr.curr, "num_curr", stream));
        CHK_TRUE_RET(save_table(curr.desired, "num_desired", stream));

        struct attr priority = (struct attr){
            .type = TYPE_INT,
            .val.as_int = curr.priority
        };
        CHK_TRUE_RET(Attr_Write(stream, &priority, "priority"));
        CHK_TRUE_RET(save_table(curr.keep, "num_keep", stream));
        CHK_TRUE_RET(save_table(curr.chip, "num_chip", stream));
        CHK_TRUE_RET(save_table(curr.held, "num_held", stream));
        CHK_TRUE_RET(save_table(curr.laid_up, "num_laid_up", stream));
        CHK_TRUE_RET(save_draws(&curr, stream));
        Sched_TryYield();
    });

    /* save global resource/capacity tables 
     */
    for(int i = 0; i < MAX_FACTIONS; i++) {
    
        CHK_TRUE_RET(save_global_resources(i, stream));
        CHK_TRUE_RET(save_global_capacities(i, stream));
        Sched_TryYield();
    }

    struct attr ui_shown = (struct attr){
        .type = TYPE_BOOL,
        .val.as_bool = s_show_ui
    };
    CHK_TRUE_RET(Attr_Write(stream, &ui_shown, "ui_shown"));
    Sched_TryYield();

    CHK_TRUE_RET(save_flows(stream));
    Sched_TryYield();

    CHK_TRUE_RET(save_made(stream));
    CHK_TRUE_RET(save_totals(s_gathered, "num_gathered", stream));
    CHK_TRUE_RET(save_totals(s_imported, "num_imported", stream));
    CHK_TRUE_RET(save_totals(s_exported, "num_exported", stream));
    return true;
}

uint64_t G_StorageSite_DetHash(const char *dump)
{
    uint64_t sum = 0;
    uint32_t uid;
    struct ss_state *hs;

    kh_foreach_val_ptr(s_entity_state_table, uid, hs, {
        sum += hash_amounts(uid, "curr", hs->curr, dump);
        sum += hash_amounts(uid, "held", hs->held, dump);
        sum += hash_amounts(uid, "laid_up", hs->laid_up, dump);
    });
    /* A pooled site's stock is its pool's, keyed apart from the uids */
    int pool;
    kh_foreach_val_ptr(s_pools, pool, hs, {
        uint32_t key = (uint32_t)pool | (1u << 31);
        sum += hash_amounts(key, "pool_curr", hs->curr, dump);
        sum += hash_amounts(key, "pool_held", hs->held, dump);
        sum += hash_amounts(key, "pool_laid_up", hs->laid_up, dump);
    });
    sum = h64_mix(sum, kh_size(s_pools));
    return h64_final(h64_mix(sum, kh_size(s_entity_state_table)));
}

uint64_t G_StorageSite_DetHashSettings(const char *dump)
{
    uint64_t sum = 0;
    uint32_t uid;
    struct ss_state *hs;

    kh_foreach_val_ptr(s_entity_state_table, uid, hs, {
        sum += hash_amounts(uid, "capacity", hs->capacity, dump);
        sum += hash_amounts(uid, "desired", hs->desired, dump);
        sum += hash_amounts(uid, "alt_capacity", hs->alt_capacity, dump);
        sum += hash_amounts(uid, "alt_desired", hs->alt_desired, dump);
        sum += hash_amounts(uid, "keep", hs->keep, dump);
        sum += hash_amounts(uid, "chip", hs->chip, dump);

        uint64_t h = h64_mix(H64_SEED, uid);
        h = h64_mix(h, hs->use_alt);
        h = h64_mix(h, hs->do_not_take_land);
        h = h64_mix(h, hs->do_not_take_water);
        h = h64_mix(h, (uint32_t)hs->pool);
        h = h64_mix(h, (uint32_t)hs->nmembers);
        h = h64_mix(h, hs->anchor);
        h = h64_mix(h, (uint32_t)hs->priority);
        h = h64_mix_f(h, hs->route_s);
        h = h64_mix(h, (uint32_t)hs->ndraws);
        for(int i = 0; i < hs->ndraws; i++) {
            const struct ss_draw *d = &hs->draws[i];
            h = h64_mix(h, d->site);
            h = h64_mix(h, (uint32_t)d->nmembers);
            for(int j = 0; j < d->nmembers; j++) {
                h = h64_mix(h, kh_str_hash_func(d->members[j]));
            }
            h = h64_mix_f(h, d->rate);
            h = h64_mix_f(h, d->eff);
            h = h64_mix(h, (uint32_t)d->batch);
            h = h64_mix(h, (uint32_t)d->cap);
            h = h64_mix(h, d->set_s);
        }
        sum += h64_final(h);
        if(dump) {
            printf("%s %u use_alt %d dnt %d %d pool %d nmembers %d anchor %u priority %d route %a ndraws %d\n",
                dump, uid, hs->use_alt, hs->do_not_take_land, hs->do_not_take_water, hs->pool,
                hs->nmembers, hs->anchor, hs->priority, hs->route_s, hs->ndraws);
            for(int i = 0; i < hs->ndraws; i++) {
                const struct ss_draw *d = &hs->draws[i];
                printf("%s %u draw %d site %u n %d rate %a eff %a batch %d cap %d set %u\n", dump, uid, i,
                    d->site, d->nmembers, d->rate, d->eff, d->batch, d->cap, d->set_s);
            }
        }
    });
    return h64_final(h64_mix(sum, kh_size(s_entity_state_table)));
}

bool G_StorageSite_LoadState(struct SDL_RWops *stream)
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

        struct ss_state *ss = ss_state_get(uid);
        if(!ss) {
            /* Certain Storage Site state can be created 
             * from outside the scripting layer, such as 
             * when building builings or replenishing reources 
             */
            struct ss_state newstate;
            CHK_TRUE_RET(ss_state_init(&newstate));
            CHK_TRUE_RET(ss_state_set(uid, newstate));
            ss = ss_state_get(uid);
            CHK_TRUE_RET(ss);

            uint32_t flags = G_FlagsGet(uid);
            flags |= ENTITY_FLAG_STORAGE_SITE;
            G_FlagsSet(uid, flags);
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        ss->use_alt = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_capacity = attr.val.as_int;

        for(int i = 0; i < num_capacity; i++) {
        
            struct attr keyattr;
            CHK_TRUE_RET(Attr_Parse(stream, &keyattr, true));
            CHK_TRUE_RET(keyattr.type == TYPE_STRING);
            const char *key = keyattr.val.as_string;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            int val = attr.val.as_int;

            G_StorageSite_SetCapacity(uid, key, val);
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_curr = attr.val.as_int;

        for(int i = 0; i < num_curr; i++) {
        
            struct attr keyattr;
            CHK_TRUE_RET(Attr_Parse(stream, &keyattr, true));
            CHK_TRUE_RET(keyattr.type == TYPE_STRING);
            const char *key = keyattr.val.as_string;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            int val = attr.val.as_int;

            G_StorageSite_SetCurr(uid, key, val);
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_desired = attr.val.as_int;

        for(int i = 0; i < num_desired; i++) {
        
            struct attr keyattr;
            CHK_TRUE_RET(Attr_Parse(stream, &keyattr, true));
            CHK_TRUE_RET(keyattr.type == TYPE_STRING);
            const char *key = keyattr.val.as_string;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            int val = attr.val.as_int;

            G_StorageSite_SetDesired(uid, key, val);
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_alt_capacity = attr.val.as_int;

        for(int i = 0; i < num_alt_capacity; i++) {
        
            struct attr keyattr;
            CHK_TRUE_RET(Attr_Parse(stream, &keyattr, true));
            CHK_TRUE_RET(keyattr.type == TYPE_STRING);
            const char *key = keyattr.val.as_string;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            int val = attr.val.as_int;

            G_StorageSite_SetAltCapacity(uid, key, val);
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        const size_t num_alt_desired = attr.val.as_int;

        for(int i = 0; i < num_alt_desired; i++) {
        
            struct attr keyattr;
            CHK_TRUE_RET(Attr_Parse(stream, &keyattr, true));
            CHK_TRUE_RET(keyattr.type == TYPE_STRING);
            const char *key = keyattr.val.as_string;

            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
            CHK_TRUE_RET(attr.type == TYPE_INT);
            int val = attr.val.as_int;

            G_StorageSite_SetAltDesired(uid, key, val);
        }

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        ss->do_not_take_land = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        ss->do_not_take_water = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        ss->pool = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        ss->priority = attr.val.as_int;
        CHK_TRUE_RET(load_table(ss, SS_COL_KEEP, stream));
        CHK_TRUE_RET(load_table(ss, SS_COL_CHIP, stream));
        if(Attr_NextKeyIs(stream, "num_held")) {
            CHK_TRUE_RET(load_table(ss, SS_COL_HELD, stream));
        }
        if(Attr_NextKeyIs(stream, "num_laid_up")) {
            CHK_TRUE_RET(load_table(ss, SS_COL_LAID_UP, stream));
        }
        if(Attr_NextKeyIs(stream, "num_draws")) {
            CHK_TRUE_RET(load_draws(ss, stream));
        }
        Sched_TryYield();
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_INT);
    const size_t num_pools = attr.val.as_int;

    for(int i = 0; i < num_pools; i++) {

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        int pool_id = attr.val.as_int;

        struct ss_state pool;
        CHK_TRUE_RET(ss_state_init(&pool));
        int status;
        khiter_t k = kh_put(state, s_pools, pool_id, &status);
        CHK_TRUE_RET(status != -1);
        kh_value(s_pools, k) = pool;
        struct ss_state *ps = &kh_value(s_pools, k);

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        ps->nmembers = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        ps->anchor = attr.val.as_int;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        ps->do_not_take_land = attr.val.as_bool;

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_BOOL);
        ps->do_not_take_water = attr.val.as_bool;

        CHK_TRUE_RET(load_table(ps, SS_COL_CAPACITY, stream));
        CHK_TRUE_RET(load_table(ps, SS_COL_CURR, stream));
        CHK_TRUE_RET(load_table(ps, SS_COL_DESIRED, stream));

        CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        CHK_TRUE_RET(attr.type == TYPE_INT);
        ps->priority = attr.val.as_int;
        CHK_TRUE_RET(load_table(ps, SS_COL_KEEP, stream));
        CHK_TRUE_RET(load_table(ps, SS_COL_CHIP, stream));
        if(Attr_NextKeyIs(stream, "num_held")) {
            CHK_TRUE_RET(load_table(ps, SS_COL_HELD, stream));
        }
        if(Attr_NextKeyIs(stream, "num_laid_up")) {
            CHK_TRUE_RET(load_table(ps, SS_COL_LAID_UP, stream));
        }
        if(Attr_NextKeyIs(stream, "num_draws")) {
            CHK_TRUE_RET(load_draws(ps, stream));
        }
        Sched_TryYield();
    }

    /* load global resource/capacity tables 
     */
    for(int i = 0; i < MAX_FACTIONS; i++) {

        CHK_TRUE_RET(load_global_resources(i, stream));
        CHK_TRUE_RET(load_global_capacities(i, stream));
        Sched_TryYield();
    }

    /* Saved with the window over a picked out site: its style is not used */
    if(Attr_NextKeyIs(stream, "bg_style_type")) {
        CHK_TRUE_RET(skip_window_style(stream));
    }

    CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
    CHK_TRUE_RET(attr.type == TYPE_BOOL);
    s_show_ui = attr.val.as_bool;
    Sched_TryYield();

    if(Attr_NextKeyIs(stream, "num_flows")) {
        CHK_TRUE_RET(load_flows(stream));
        Sched_TryYield();
    }

    /* Saved with the plain band that came before the frame: the band is not shown */
    if(Attr_NextKeyIs(stream, "strip_band_top")) {
        for(int i = 0; i < 3; i++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        }
    }

    /* Saved with the frame the strips once had: five pieces and a width */
    if(Attr_NextKeyIs(stream, "strip_frame_corner")) {
        for(int i = 0; i < 6; i++) {
            CHK_TRUE_RET(Attr_Parse(stream, &attr, true));
        }
    }

    /* Saves made before what was made and gathered was kept count it afresh */
    if(Attr_NextKeyIs(stream, "made_slot")) {
        CHK_TRUE_RET(load_made(stream));
        CHK_TRUE_RET(load_totals(s_gathered, stream));
        CHK_TRUE_RET(load_totals(s_imported, stream));
        CHK_TRUE_RET(load_totals(s_exported, stream));
    }
    s_now_s = seconds_run();
    return true;
}

