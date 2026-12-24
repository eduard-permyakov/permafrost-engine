/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2017-2026 Eduard Permyakov 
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

#define MEM_FILE_SYS MEM_SYS_UI
#define MEM_FILE_SUB MEM_SUB_UI_UI

#include "public/ui.h"
#include "ui_private.h"
#include "../script/public/script.h"
#include "../config.h"
#include "../event/public/event.h"
#include "../main.h"
#include "../input.h"
#include "../entity.h"

#include "../lib/public/pf_nuklear.h"
#include "../render/public/render.h"
#include "../render/public/render_ctrl.h"
#include "../lib/public/vec.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/lockfree.h"
#include "../lib/public/nk_file_browser.h"
#include "../lib/public/khash.h"
#include "../lib/public/stb_image.h"
#include "../perf/public/mem.h"
#include "../game/public/game.h"

#include <stdbool.h>
#include <string.h>
#include <assert.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_UI, MEM_SUB_UI_UI)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_UI, MEM_SUB_UI_UI)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_UI, MEM_SUB_UI_UI)

#define MAX_VERTEX_MEMORY   (2 * 1024* 1024)
#define MAX_ELEMENT_MEMORY      (512 * 1024)
#define ARR_SIZE(a)             (sizeof(a)/sizeof(a[0]))
#define VIEW_VRES_WIDTH         (1920)
#define VIEW_BAR_WIDTH          (800)
#define VIEW_BAR_HEIGHT         (76)
#define VIEW_ROW_HEIGHT         (36)
/* How far past the screen's edges labels are still drawn, for those moved on
 * to it with their anchors
 */
#define LABELS_MARGIN           (200)

struct text_desc{
    char        text[256];
    struct rect rect;
    struct rgba rgba;
    /* None if its alpha is 0 */
    struct rgba outline;
    /* Centred across its rect rather than set at its left */
    bool        centred;
    bool        anchored;
    struct ui_anchor anchor;
};

/* An anchored run of a frame of the scripts' windows: the vertices and draw
 * commands it took of the frame's draw list, and the clip it began in
 */
struct anchor_run{
    struct ui_anchor anchor;
    vec2_t           vres;
    int              id;
    unsigned         vbeg, vend;
    unsigned         cbeg, cend;
    struct nk_rect   clip;
    bool             closed;
};

enum ui_render_mode{
    UI_RENDER_MODE_NORMAL,
    UI_RENDER_MODE_LOADING_SCREEN
};

VEC_TYPE(td, struct text_desc)
VEC_IMPL(static inline, td, struct text_desc)

VEC_TYPE(sdlev, SDL_Event)
VEC_IMPL(static inline, sdlev, SDL_Event)

VEC_TYPE(run, struct anchor_run)
VEC_IMPL(static inline, run, struct anchor_run)

VEC_TYPE(win, struct nk_window*)
VEC_IMPL(static inline, win, struct nk_window*)

/* What the engine drew in the last frame of a viewed replay that ran */
struct engine_frame{
    struct nk_draw_list list;
    struct nk_buffer    cmds;
    struct nk_buffer    verts;
    struct nk_buffer    elems;
    unsigned long       frame;
    bool                filled;
};

/* A frame of the scripts' windows as the script thread drew it: the draw
 * list it was converted into, and the style it was drawn in. The script
 * thread fills the one that is not shown and then shows it; the main thread
 * copies the shown one to the render thread, for as many frames as it stays.
 */
struct script_frame{
    struct nk_draw_list list;
    struct nk_buffer    cmds;
    struct nk_buffer    verts;
    struct nk_buffer    elems;
    void               *vmem;
    void               *emem;
    struct nk_style     style;
    /* The scripts' font as the frame ended, which the engine's windows use */
    const char         *font;
    bool                filled;
    /* In the order they were converted */
    vec_run_t           runs;
    /* The HUD's windows alone, in what the whole frame left of its memory:
     * only of a viewed replay
     */
    bool                has_hud;
    struct nk_draw_list hud;
    struct nk_buffer    hud_cmds;
    struct nk_buffer    hud_verts;
    struct nk_buffer    hud_elems;
};

struct clipboard_read{
    char       *live;
    const char *text;
};

KHASH_MAP_INIT_STR(font, struct nk_font*)
KHASH_MAP_INIT_STR(imgsize, uint64_t)
KHASH_MAP_INIT_INT64(label, int)

static void *ui_nk_alloc(nk_handle h, void *old, nk_size n)
{
    (void)old;
    uint16_t sys = (uint16_t)((unsigned)h.id >> 16);
    uint16_t sub = (uint16_t)((unsigned)h.id & 0xFFFF);
    return Mem_MallocTagged(n, sys, sub);
}

static void ui_nk_free(nk_handle h, void *p)
{
    (void)h;
    Mem_Free(p);
}

static struct nk_allocator s_nk_alloc = {
    .userdata.id = ((int)MEM_FILE_SYS << 16) | (int)MEM_FILE_SUB,
    .alloc       = ui_nk_alloc,
    .free        = ui_nk_free,
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

/* The engine's own windows are drawn into one context and the scripts' into
 * another, so that the scripts' can be drawn off the main thread. The scripts'
 * windows are always above the engine's.
 */
static SDL_Window                  *s_window;
static struct nk_context            s_ctx;
static struct nk_context            s_script_ctx;
/* The controls of a viewed replay, fed by the window's own input */
static struct nk_context            s_view_ctx;
static struct nk_font_atlas         s_atlas;
static struct nk_draw_null_texture  s_null;
static vec_td_t                     s_curr_frame_labels;
static khash_t(font)               *s_fontmap;
/* Image dimensions by path, width in the high half */
static khash_t(imgsize)            *s_image_sizes;
static const char                  *s_active_font = NULL;
static SDL_mutex                   *s_lock;
/* The script thread's side of the UI. The lock guards the input it is yet to
 * take and which frame is shown; the rest is its own.
 */
static SDL_mutex                   *s_script_lock;
static vec_sdlev_t                  s_script_input;
static vec_sdlev_t                  s_script_events;
static struct engine_frame          s_engine_kept;
static struct script_frame          s_script_frames[2];
static int                          s_script_shown = -1;
/* The other one is whole, and is shown once its pictures are read */
static bool                         s_script_pending;
static vec_td_t                     s_script_labels;
static vec_td_t                     s_script_labels_prev;
/* The script labels by what they are kept to, where and how large */
static khash_t(label)              *s_script_label_index;
static const char                  *s_script_active_font = NULL;
/* A font the main thread set for the scripts, as at a session's start: the
 * script thread takes it up as it next draws, unless a script set one first
 */
static const char                  *s_script_font_pending = NULL;  /* atomic */
/* The frame the scripts' windows were last asked to be drawn for */
static uint64_t                     s_script_asked_frame;
/* The anchored runs begun in the frame being drawn, by id, the one still
 * open, and the frame they are converted into
 */
static vec_run_t                    s_script_anchors;
static int                          s_script_anchor_open = -1;
static struct script_frame         *s_script_converting;
static vec2_t                       s_vres = {1920, 1080};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static void ui_draw_text(struct nk_context *ctx, const struct text_desc desc)
{
    struct nk_command_buffer *canvas = nk_window_get_canvas(ctx);
    assert(canvas);

    struct nk_rect  rect = nk_rect(desc.rect.x, desc.rect.y, desc.rect.w, desc.rect.h);
    if(desc.centred) {
        const struct nk_user_font *font = ctx->style.font;
        float width = font->width(font->userdata, font->height, desc.text, strlen(desc.text));
        rect.x += (rect.w - width) / 2.0f;
        rect.w = width + 1.0f;
    }
    struct nk_color rgba = nk_rgba(desc.rgba.r, desc.rgba.g, desc.rgba.b, desc.rgba.a);

    if(desc.outline.a > 0) {
        struct nk_color outline = nk_rgba(desc.outline.r, desc.outline.g, desc.outline.b, desc.outline.a);
        const struct nk_color none = nk_rgba(0, 0, 0, 0);
        /* The font's outline is a pixel wide: a pass a pixel off each way thickens it */
        for(int dx = -1; dx <= 1; dx++) {
        for(int dy = -1; dy <= 1; dy++) {
            if(dx == 0 && dy == 0)
                continue;
            struct nk_rect off = nk_rect(rect.x + dx, rect.y + dy, rect.w, rect.h);
            nk_draw_text_outlined(canvas, off, desc.text, strlen(desc.text), ctx->style.font,
                none, outline, outline);
        }}
        nk_draw_text_outlined(canvas, rect, desc.text, strlen(desc.text), ctx->style.font,
            none, rgba, outline);
        return;
    }

    nk_draw_text(canvas, rect, desc.text, strlen(desc.text), ctx->style.font,
        (struct nk_color){0,0,0,255}, rgba);
}

static bool spans_overlap(float a, float alen, float b, float blen)
{
    return (a + alen > b) && (a < b + blen);
}

/* Whether a label's text reaches the screen, a line's height either way
 * allowed for
 */
static bool label_reaches_screen(struct nk_context *ctx, const struct text_desc *desc, struct rect screen)
{
    const struct nk_user_font *font = ctx->style.font;
    const float slack = font->height + 1.0f;
    if(!spans_overlap(desc->rect.y - slack, desc->rect.h + 2 * slack, screen.y, screen.h))
        return false;
    if(spans_overlap(desc->rect.x - slack, desc->rect.w + 2 * slack, screen.x, screen.w))
        return true;
    if(!desc->centred)
        return false;
    /* Centred text wider than its rect reaches past both its sides */
    float width = font->width(font->userdata, font->height, desc->text, strlen(desc->text));
    float x = desc->rect.x + (desc->rect.w - width) / 2.0f;
    return spans_overlap(x - slack, width + 2 * slack, screen.x, screen.w);
}

/* The labels asked for since the last frame, drawn behind every window */
static void ui_draw_labels(struct nk_context *ctx, const vec_td_t *labels)
{
    struct nk_style *s = &ctx->style;
    nk_style_push_color(ctx, &s->window.background, nk_rgba(0,0,0,0));
    nk_style_push_style_item(ctx, &s->window.fixed_background, nk_style_item_color(nk_rgba(0,0,0,0)));

    const vec2_t adj_vres = UI_ArAdjustedVRes(s_vres);
    struct rect adj_bounds = UI_BoundsForAspectRatio(
        (struct rect){0, 0, s_vres.x, s_vres.y}, 
        s_vres, 
        adj_vres, 
        ANCHOR_DEFAULT
    );

    if(nk_begin_with_vres(ctx,"__labels__", 
        nk_rect(adj_bounds.x - LABELS_MARGIN, adj_bounds.y - LABELS_MARGIN,
            adj_bounds.w + 2 * LABELS_MARGIN, adj_bounds.h + 2 * LABELS_MARGIN),
        NK_WINDOW_NO_INPUT | NK_WINDOW_BACKGROUND | NK_WINDOW_NO_SCROLLBAR, 
        (struct nk_vec2i){adj_vres.x, adj_vres.y})) {
    
        for(int i = 0; i < vec_size(labels); i++) {
            const struct text_desc *desc = &vec_AT(labels, i);
            /* The engine's own labels are drawn with the camera they are shown with */
            bool movable = desc->anchored && (ctx == &s_script_ctx);
            /* The margin is for labels moved on to the screen: one that is not is never seen */
            if(!movable && !label_reaches_screen(ctx, desc, adj_bounds))
                continue;
            bool anchored = movable && UI_AnchorBegin(&desc->anchor, adj_vres);
            ui_draw_text(ctx, *desc);
            if(anchored)
                UI_AnchorEnd();
        }
    }
    nk_end(ctx);

    nk_style_pop_color(ctx);
    nk_style_pop_style_item(ctx);
}

static void on_update_ui(void *user, void *event)
{
    ui_draw_labels(&s_ctx, &s_curr_frame_labels);
    vec_td_reset(&s_curr_frame_labels);
}

static int left_x_point(struct rect from_bounds, vec2_t from_res, vec2_t to_res, int resize_mask)
{
    int x_res_mask = resize_mask & ANCHOR_X_MASK;
    int from_left_margin = from_bounds.x;
    int from_right_margin = from_res.x - (from_bounds.x + from_bounds.w);
    int from_center_off = (from_bounds.x + from_bounds.w/2) - (from_res.x / 2);

    if(x_res_mask & ANCHOR_X_LEFT)
        return from_left_margin;

    switch(x_res_mask) {
    case ANCHOR_X_CENTER: {
        int to_center_x = to_res.x / 2 + from_center_off;
        return to_center_x - from_bounds.w / 2;
    }
    case ANCHOR_X_RIGHT:
        return to_res.x - from_right_margin - from_bounds.w;
    case ANCHOR_X_CENTER | ANCHOR_X_RIGHT: {
        int to_half_width = (from_bounds.x - from_right_margin) - (to_res.x / 2 + from_center_off);
        return (to_res.x / 2 + from_center_off - to_half_width);
    }
    default:
        return (assert(0),0);
    }
}

static int right_x_point(struct rect from_bounds, vec2_t from_res, vec2_t to_res, int resize_mask)
{
    int x_res_mask = resize_mask & ANCHOR_X_MASK;
    int from_left_margin = from_bounds.x;
    int from_right_margin = from_res.x - (from_bounds.x + from_bounds.w);
    int from_center_off = (from_bounds.x + from_bounds.w/2) - (from_res.x / 2);

    if(x_res_mask & ANCHOR_X_RIGHT)
        return to_res.x - from_right_margin;

    switch(x_res_mask) {
    case ANCHOR_X_LEFT:  
        return from_left_margin + from_bounds.w;
    case ANCHOR_X_CENTER: {
        int to_center_x = to_res.x / 2 + from_center_off;
        return to_center_x + from_bounds.w / 2;
    }
    case ANCHOR_X_LEFT | ANCHOR_X_CENTER: {
        int to_half_width = (to_res.x / 2 + from_center_off) - from_left_margin;
        return (to_res.x / 2 + from_center_off + to_half_width);
    }
    default:
        return (assert(0),0);
    }
}

static int top_y_point(struct rect from_bounds, vec2_t from_res, vec2_t to_res, int resize_mask)
{
    int y_res_mask = resize_mask & ANCHOR_Y_MASK;
    int from_top_margin = from_bounds.y;
    int from_bot_margin = from_res.y - (from_bounds.y + from_bounds.h);
    int from_center_off = (from_bounds.y + from_bounds.h / 2) - (from_res.y / 2);

    if(y_res_mask & ANCHOR_Y_TOP)
        return from_top_margin;

    switch(y_res_mask) {
    case ANCHOR_Y_BOT:  
        return to_res.y - from_bot_margin - from_bounds.h;
    case ANCHOR_Y_CENTER: {
        int to_center_y = to_res.y / 2 + from_center_off;
        return to_center_y - from_bounds.h / 2;
    }
    case ANCHOR_Y_CENTER | ANCHOR_Y_BOT: {
        int to_half_height = (to_res.y - from_bot_margin) - (to_res.y / 2 + from_center_off);
        return (to_res.y / 2 + from_center_off - to_half_height);
    }
    default:
        return (assert(0),0);
    }
}

static int bot_y_point(struct rect from_bounds, vec2_t from_res, vec2_t to_res, int resize_mask)
{
    int y_res_mask = resize_mask & ANCHOR_Y_MASK;
    int from_top_margin = from_bounds.y;
    int from_bot_margin = from_res.y - (from_bounds.y + from_bounds.h);
    int from_center_off = (from_bounds.y + from_bounds.h / 2) - (from_res.y / 2);

    if(y_res_mask & ANCHOR_Y_BOT)
        return to_res.y - from_bot_margin;

    switch(y_res_mask) {
    case ANCHOR_Y_TOP:  
        return from_top_margin + from_bounds.h;
    case ANCHOR_Y_CENTER: {
        int to_center_y = to_res.y / 2 + from_center_off;
        return to_center_y + from_bounds.h / 2;
    }
    case ANCHOR_Y_TOP | ANCHOR_Y_CENTER: {
        int to_half_height = (to_res.y / 2 + from_center_off) - from_top_margin;
        return (to_res.y / 2 + from_center_off + to_half_height);
    }
    default:
        return (assert(0),0);
    }
}

/* The render thread frees what each command carries once it is drawn: a list
 * shown more than once is given copies */
static void draw_list_copy_userdata(struct nk_draw_list *dl)
{
    const struct nk_draw_command *cmd;
    nk_draw_list_foreach(cmd, dl, dl->buffer) {
        if(!cmd->userdata.ptr)
            continue;
        void *copy = malloc(sizeof(struct nk_command_userdata));
        if(copy)
            memcpy(copy, cmd->userdata.ptr, sizeof(struct nk_command_userdata));
        ((struct nk_draw_command*)cmd)->userdata.ptr = copy;
    }
}

/* Asks for all of the pictures drawn, and tells whether every one is ready */
static bool draw_list_pictures_ready(const struct nk_draw_list *dl)
{
    bool ret = true;
    const struct nk_draw_command *cmd;
    nk_draw_list_foreach(cmd, dl, dl->buffer) {
        const struct nk_command_userdata *ud = cmd->userdata.ptr;
        if(ud && ud->type == NK_COMMAND_IMAGE_TEXPATH && !R_UI_PictureReady(ud->image.texpath)) {
            ret = false;
        }
    }
    return ret;
}

static void *push_draw_list(const struct nk_draw_list *dl)
{
    struct nk_draw_list *st_dl = R_PushArg(dl, sizeof(struct nk_draw_list));

    /* Only what was written of the vertices and elements goes to the render
     * thread. The commands are kept whole: they are laid out from the end.
     */
    void *st_cmdbuff = R_PushArg(dl->buffer->memory.ptr, dl->buffer->memory.size);
    void *st_vbuff = R_PushArg(dl->vertices->memory.ptr, dl->vertices->allocated);
    void *st_ebuff = R_PushArg(dl->elements->memory.ptr, dl->elements->allocated);

    st_dl->buffer = R_PushArg(dl->buffer, sizeof(struct nk_buffer));
    st_dl->buffer->memory.ptr = st_cmdbuff;
    st_dl->vertices = R_PushArg(dl->vertices, sizeof(struct nk_buffer));
    st_dl->vertices->memory.ptr = st_vbuff;
    st_dl->vertices->memory.size = dl->vertices->allocated;
    st_dl->elements = R_PushArg(dl->elements, sizeof(struct nk_buffer));
    st_dl->elements->memory.ptr = st_ebuff;
    st_dl->elements->memory.size = dl->elements->allocated;

    return st_dl;
}

static void ui_init_font_stash(struct nk_context *ctx)
{
    const void *image; 
    int w, h;

    char fontdir[NK_MAX_PATH_LEN];
    pf_snprintf(fontdir, sizeof(fontdir), "%s/%s", g_basepath, "assets/fonts");

    nk_font_atlas_init(&s_atlas, &s_nk_alloc);
    nk_font_atlas_begin(&s_atlas);

    s_atlas.default_font = nk_font_atlas_add_default(&s_atlas, 16, NULL);

    int result;
    khiter_t k = kh_put(font, s_fontmap, pf_strdup("__default__"), &result);
    assert(result != -1 && result != 0);
    kh_value(s_fontmap, k) = s_atlas.default_font;
    s_active_font = kh_key(s_fontmap, k);

    struct nk_font *default_large = nk_font_atlas_add_default(&s_atlas, 32, NULL);
    k = kh_put(font, s_fontmap, pf_strdup("__default__.32"), &result);
    assert(result != -1 && result != 0);
    kh_value(s_fontmap, k) = default_large;

    size_t nfiles = 0;
    struct file *files = nk_file_list(fontdir, &nfiles);

    for(int i = 0; i < nfiles; i++) {

        if(files[i].is_dir)
            continue;
        if(!pf_endswith(files[i].name, ".ttf"))
            continue;

        char path[NK_MAX_PATH_LEN];
        pf_snprintf(path, sizeof(path), "%s/%s", fontdir, files[i].name);

        static const nk_rune glyph_ranges[] = {
            /* English */
            0x0020, 0x00FF,
            /* Chinese */
            0x3000, 0x30FF,
            0x31F0, 0x31FF,
            0xFF00, 0xFFEF,
            0x4e00, 0x9FAF,
            /* Cyrillic */
            0x0400, 0x052F,
            0x2DE0, 0x2DFF,
            0xA640, 0xA69F,
            /* Terminator */
            0
        };

        static const nk_rune outline_ranges[] = {
            /* English */
            0x0020, 0x00FF,
            /* Cyrillic */
            0x0400, 0x052F,
            0x2DE0, 0x2DFF,
            0xA640, 0xA69F,
            /* Terminator */
            0
        };

        enum font_size{
            FONT_NORMAL,
            FONT_LARGE,
            FONT_SMALL,
            FONT_TINY,
            NUM_FONT_SIZES
        };
        size_t font_sizes[] = {
            [FONT_NORMAL] = 16,
            [FONT_LARGE]  = 32,
            [FONT_SMALL]  = 13,
            [FONT_TINY]   = 11,
        };
        for(enum font_size fs = 0; fs < NUM_FONT_SIZES; fs++) {

            size_t font_size = font_sizes[fs];
            struct nk_font_config config = nk_font_config(font_size);
            config.oversample_h = 1;
            config.oversample_v = 1;
            config.range = glyph_ranges;
            config.outline_width = (font_size >= 32) ? 2 : 1;
            config.outline_range = outline_ranges;

            struct nk_font *font = nk_font_atlas_add_from_file(&s_atlas, path, font_size, &config);
            if(!font)
                continue;

            char fontname[256];
            switch(fs) {
            case FONT_NORMAL:
                pf_snprintf(fontname, sizeof(fontname), "%s", files[i].name);
                break;
            case FONT_LARGE:
                pf_snprintf(fontname, sizeof(fontname), "%s.32", files[i].name);
                break;
            case FONT_SMALL:
                pf_snprintf(fontname, sizeof(fontname), "%s.13", files[i].name);
                break;
            case FONT_TINY:
                pf_snprintf(fontname, sizeof(fontname), "%s.11", files[i].name);
                break;
            default: assert(0);
            }
            int result;
            khiter_t k = kh_put(font, s_fontmap, pf_strdup(fontname), &result);
            assert(result != -1 && result != 0);
            kh_value(s_fontmap, k) = font;
        }
    }

    PF_FREE(files);
    image = nk_font_atlas_bake(&s_atlas, &w, &h, NK_FONT_ATLAS_RGBA32);

    R_PushCmd((struct rcmd){
        .func = R_GL_UI_UploadFontAtlas,
        .nargs = 3,
        .args = {
            R_PushArg(image, w * h * sizeof(uint32_t)),
            R_PushArg(&w, sizeof(w)),
            R_PushArg(&h, sizeof(h)),
        },
    });

    Engine_FlushRenderWorkQueue();

    nk_font_atlas_end(&s_atlas, nk_handle_id(R_UI_GetFontTexID()), &s_null);
    nk_style_set_font(ctx, &s_atlas.default_font->handle);
}

/* The clipboard goes through the window, which only the main thread may touch */
static void clipboard_get_main(void *arg)
{
    struct clipboard_read *read = arg;
    read->live = SDL_GetClipboardText();
    read->text = Input_External(INPUT_EXT_CLIPBOARD, read->live);
}

static const char *ui_fb_read(enum nk_fb_read what, const char *live)
{
    return Input_External(what == NK_FB_READ_LIST ? INPUT_EXT_FB_LIST : INPUT_EXT_FB_PLACES, live);
}

static void clipboard_set_main(void *arg)
{
    SDL_SetClipboardText(arg);
}

static void ui_clipboard_paste(nk_handle usr, struct nk_text_edit *edit)
{
    struct clipboard_read read = {0};
    S_View_RequireWorld();
    S_Thread_CallMain(clipboard_get_main, &read);
    if(read.text) 
        nk_textedit_paste(edit, read.text, nk_strlen(read.text));
    SDL_free(read.live);
}

static void ui_clipboard_copy(nk_handle usr, const char *text, int len)
{
    char *str = 0;
    if(!len) 
        return;
    str = (char*)PF_MALLOC((size_t)len+1);
    if(!str) 
        return;
    memcpy(str, text, (size_t)len);
    str[len] = '\0';
    S_View_RequireWorld();
    S_Thread_CallMain(clipboard_set_main, str);
    PF_FREE(str);
}

static struct nk_vec2i ui_get_drawable_size(void)
{
    int w, h;
    Engine_WinDrawableSize(&w, &h);
    return (struct nk_vec2i){w, h};
}

static struct nk_vec2i ui_view_drawable_size(void)
{
    int w = 0, h = 0;
    SDL_GL_GetDrawableSize(s_window, &w, &h);
    return (struct nk_vec2i){w, h};
}

static struct nk_vec2i ui_view_screen_size(void)
{
    SDL_DisplayMode dm = {0};
    SDL_GetDesktopDisplayMode(0, &dm);
    return (struct nk_vec2i){dm.w, dm.h};
}

static struct nk_vec2i ui_get_screen_size(void)
{
    SDL_DisplayMode dm;
    Input_DesktopDisplayMode(&dm);
    return (struct nk_vec2i){dm.w, dm.h};
}

/* A click or a scroll over a script window does not reach what is under it */
static void ui_handle_event(struct nk_context *ctx, SDL_Event *evt, bool covered)
{
    if(evt->type == SDL_KEYUP || evt->type == SDL_KEYDOWN) {

        /* key events */
        int down = evt->type == SDL_KEYDOWN;
        const Uint8* state = Input_GetKeyboardState(0);
        SDL_Keycode sym = evt->key.keysym.sym;

        if(sym == SDLK_RSHIFT || sym == SDLK_LSHIFT)
            nk_input_key(ctx, NK_KEY_SHIFT, down);
        else if(sym == SDLK_DELETE)
            nk_input_key(ctx, NK_KEY_DEL, down);
        else if(sym == SDLK_RETURN)
            nk_input_key(ctx, NK_KEY_ENTER, down);
        else if(sym == SDLK_TAB)
            nk_input_key(ctx, NK_KEY_TAB, down);
        else if(sym == SDLK_BACKSPACE)
            nk_input_key(ctx, NK_KEY_BACKSPACE, down);
        else if(sym == SDLK_HOME) {
            nk_input_key(ctx, NK_KEY_TEXT_START, down);
            nk_input_key(ctx, NK_KEY_SCROLL_START, down);
        } else if(sym == SDLK_END) {
            nk_input_key(ctx, NK_KEY_TEXT_END, down);
            nk_input_key(ctx, NK_KEY_SCROLL_END, down);
        } else if(sym == SDLK_PAGEDOWN) {
            nk_input_key(ctx, NK_KEY_SCROLL_DOWN, down);
        } else if(sym == SDLK_PAGEUP) {
            nk_input_key(ctx, NK_KEY_SCROLL_UP, down);
        } else if(sym == SDLK_z)
            nk_input_key(ctx, NK_KEY_TEXT_UNDO, down && state[SDL_SCANCODE_LCTRL]);
        else if(sym == SDLK_r)
            nk_input_key(ctx, NK_KEY_TEXT_REDO, down && state[SDL_SCANCODE_LCTRL]);
        else if(sym == SDLK_c)
            nk_input_key(ctx, NK_KEY_COPY, down && state[SDL_SCANCODE_LCTRL]);
        else if(sym == SDLK_v)
            nk_input_key(ctx, NK_KEY_PASTE, down && state[SDL_SCANCODE_LCTRL]);
        else if(sym == SDLK_x)
            nk_input_key(ctx, NK_KEY_CUT, down && state[SDL_SCANCODE_LCTRL]);
        else if(sym == SDLK_b)
            nk_input_key(ctx, NK_KEY_TEXT_LINE_START, down && state[SDL_SCANCODE_LCTRL]);
        else if(sym == SDLK_e)
            nk_input_key(ctx, NK_KEY_TEXT_LINE_END, down && state[SDL_SCANCODE_LCTRL]);
        else if(sym == SDLK_UP)
            nk_input_key(ctx, NK_KEY_UP, down);
        else if(sym == SDLK_DOWN)
            nk_input_key(ctx, NK_KEY_DOWN, down);
        else if(sym == SDLK_LEFT) {
            if(state[SDL_SCANCODE_LCTRL])
                nk_input_key(ctx, NK_KEY_TEXT_WORD_LEFT, down);
            else 
                nk_input_key(ctx, NK_KEY_LEFT, down);
        } else if (sym == SDLK_RIGHT) {
            if(state[SDL_SCANCODE_LCTRL])
                nk_input_key(ctx, NK_KEY_TEXT_WORD_RIGHT, down);
            else 
                nk_input_key(ctx, NK_KEY_RIGHT, down);
        }

    }else if(evt->type == SDL_MOUSEBUTTONDOWN || evt->type == SDL_MOUSEBUTTONUP) {

        /* mouse button */
        int down = evt->type == SDL_MOUSEBUTTONDOWN;
        if(covered && down)
            return;
        const int x = evt->button.x, y = evt->button.y;

        if(evt->button.button == SDL_BUTTON_LEFT) {
            if (evt->button.clicks > 1)
                nk_input_button(ctx, NK_BUTTON_DOUBLE, x, y, down);
            nk_input_button(ctx, NK_BUTTON_LEFT, x, y, down);
        }else if(evt->button.button == SDL_BUTTON_MIDDLE)
            nk_input_button(ctx, NK_BUTTON_MIDDLE, x, y, down);
        else if(evt->button.button == SDL_BUTTON_RIGHT)
            nk_input_button(ctx, NK_BUTTON_RIGHT, x, y, down);

    } else if(evt->type == SDL_MOUSEMOTION) {

        /* mouse motion */
        if(ctx->input.mouse.grabbed) {
            int x = (int)ctx->input.mouse.prev.x, y = (int)ctx->input.mouse.prev.y;
            nk_input_motion(ctx, x + evt->motion.xrel, y + evt->motion.yrel);
        }else 
            nk_input_motion(ctx, evt->motion.x, evt->motion.y);

    }else if(evt->type == SDL_TEXTINPUT) {

        /* text input */
        nk_glyph glyph;
        memcpy(glyph, evt->text.text, NK_UTF_SIZE);
        nk_input_glyph(ctx, glyph);

    }else if(evt->type == SDL_MOUSEWHEEL) {

        /* mouse wheel */
        if(covered)
            return;
        nk_input_scroll(ctx,nk_vec2((float)evt->wheel.x,(float)evt->wheel.y));
    }
}

static struct nk_convert_config ui_convert_config(void)
{
    const enum nk_anti_aliasing aa = NK_ANTI_ALIASING_ON;
    struct nk_convert_config config;
    static const struct nk_draw_vertex_layout_element vertex_layout[] = {
        {NK_VERTEX_POSITION, NK_FORMAT_FLOAT, NK_OFFSETOF(struct ui_vert, screen_pos)},
        {NK_VERTEX_TEXCOORD, NK_FORMAT_FLOAT, NK_OFFSETOF(struct ui_vert, uv)},
        {NK_VERTEX_COLOR, NK_FORMAT_R8G8B8A8, NK_OFFSETOF(struct ui_vert, color)},
        {NK_VERTEX_LAYOUT_END}
    };
    memset(&config, 0, sizeof(config));
    config.vertex_layout = vertex_layout;
    config.vertex_size = sizeof(struct ui_vert);
    config.vertex_alignment = NK_ALIGNOF(struct ui_vert);
    config.null = s_null;
    config.circle_segment_count = 22;
    config.curve_segment_count = 22;
    config.arc_segment_count = 22;
    config.global_alpha = 1.0f;
    config.shape_AA = aa;
    config.line_AA = aa;
    return config;
}

static void engine_frame_clear(void)
{
    struct engine_frame *ef = &s_engine_kept;
    if(ef->filled) {
        const struct nk_draw_command *cmd;
        nk_draw_list_foreach(cmd, &ef->list, &ef->cmds) {
            free(cmd->userdata.ptr);
        }
    }
    PF_FREE(ef->cmds.memory.ptr);
    PF_FREE(ef->verts.memory.ptr);
    PF_FREE(ef->elems.memory.ptr);
    memset(ef, 0, sizeof(*ef));
}

static bool buffer_copy(struct nk_buffer *dst, const struct nk_buffer *src, size_t size)
{
    *dst = *src;
    if(!(dst->memory.ptr = PF_MALLOC(size ? size : 1)))
        return false;
    memcpy(dst->memory.ptr, src->memory.ptr, size);
    return true;
}

/* Keeps a copy of what the engine drew this frame */
static void engine_frame_keep(const struct nk_draw_list *dl)
{
    struct engine_frame *ef = &s_engine_kept;
    engine_frame_clear();
    if(dl->element_count == 0)
        return;
    /* The commands are laid out from the end of their buffer, so it is copied whole */
    bool copied = buffer_copy(&ef->cmds, dl->buffer, dl->buffer->memory.size);
    copied = buffer_copy(&ef->verts, dl->vertices, dl->vertices->allocated) && copied;
    copied = buffer_copy(&ef->elems, dl->elements, dl->elements->allocated) && copied;
    if(!copied) {
        engine_frame_clear();
        return;
    }
    ef->list = *dl;
    ef->list.buffer = &ef->cmds;
    ef->list.vertices = &ef->verts;
    ef->list.elements = &ef->elems;
    draw_list_copy_userdata(&ef->list);
    ef->frame = g_frame_idx;
    ef->filled = true;
}

static void *engine_frame_push(void)
{
    const struct engine_frame *ef = &s_engine_kept;
    if(!ef->filled || g_frame_idx - ef->frame > 1)
        return NULL;
    struct nk_draw_list *dl = push_draw_list(&ef->list);
    draw_list_copy_userdata(dl);
    return dl;
}

/* Turns what was drawn into a context this frame into a draw list for the
 * render thread, or returns NULL if nothing was
 */
static void *ui_convert(struct nk_context *ctx)
{
    struct nk_buffer cmds, vbuf, ebuf;
    void *vbuff = stalloc(&G_GetSimWS()->args, MAX_VERTEX_MEMORY);
    void *ebuff = stalloc(&G_GetSimWS()->args, MAX_ELEMENT_MEMORY);
    assert(vbuff && ebuff);
    struct nk_convert_config config = ui_convert_config();

    /* setup buffers to load vertices and elements */
    nk_buffer_init_fixed(&vbuf, vbuff, MAX_VERTEX_MEMORY);
    nk_buffer_init_fixed(&ebuf, ebuff, MAX_ELEMENT_MEMORY);
    nk_buffer_init(&cmds, &s_nk_alloc, 4096);

    nk_convert(ctx, &cmds, &vbuf, &ebuf, &config);
    draw_list_pictures_ready(&ctx->draw_list);

    /* A replay's frame may be held, and is drawn again with nothing of it run */
    if(ctx == &s_ctx && Input_Viewing())
        engine_frame_keep(&ctx->draw_list);
    void *ret = (ctx->draw_list.element_count > 0) ? push_draw_list(&ctx->draw_list) : NULL;
    nk_buffer_free(&cmds);
    nk_clear(ctx);
    return ret;
}

static bool ui_image_size(const char *texpath, int *out_w, int *out_h)
{
    khiter_t k = kh_get(imgsize, s_image_sizes, texpath);
    if(k == kh_end(s_image_sizes)) {

        char path[512];
        pf_snprintf(path, sizeof(path), "%s/%s", g_basepath, texpath);

        int w, h, components;
        if(stbi_info(path, &w, &h, &components) != 1)
            return false;

        char *key = pf_strdup(texpath);
        if(!key)
            return false;
        int status;
        k = kh_put(imgsize, s_image_sizes, key, &status);
        if(status == -1) {
            PF_FREE(key);
            return false;
        }
        kh_value(s_image_sizes, k) = ((uint64_t)(uint32_t)w << 32) | (uint32_t)h;
    }
    uint64_t size = kh_value(s_image_sizes, k);
    *out_w = (int)(size >> 32);
    *out_h = (int)(uint32_t)size;
    return true;
}

/* What a script label is kept to, where and how large: a label asked for
 * again with the same is the one label asked for in a later frame, as when
 * the events of two frames reach the scripts before one frame of their
 * windows draws the labels
 */
static uint64_t label_key(const struct text_desc *desc)
{
    const struct ui_anchor *a = &desc->anchor;
    uint32_t point;
    if(a->entity) {
        point = a->uid;
    }else{
        uint32_t bits[3];
        memcpy(bits, &a->pos, sizeof(bits));
        point = bits[0] ^ (bits[1] * 0x9e3779b1u) ^ (bits[2] * 0x85ebca77u);
    }
    uint32_t place = (uint32_t)(desc->rect.x - (int)a->seen.x) * 0x9e3779b1u
                   ^ (uint32_t)(desc->rect.y - (int)a->seen.y) * 0x85ebca77u
                   ^ (uint32_t)desc->rect.w * 0xc2b2ae3du ^ (uint32_t)desc->rect.h;
    return ((uint64_t)point << 32) | place;
}

static bool label_repeats(const struct text_desc *later, const struct text_desc *earlier)
{
    if(!earlier->anchored || later->centred != earlier->centred)
        return false;
    const struct ui_anchor *a = &later->anchor, *b = &earlier->anchor;
    if(a->entity != b->entity)
        return false;
    if(a->entity ? (a->uid != b->uid) : memcmp(&a->pos, &b->pos, sizeof(a->pos)))
        return false;
    return (later->rect.w == earlier->rect.w) && (later->rect.h == earlier->rect.h)
        && (later->rect.x - (int)a->seen.x == earlier->rect.x - (int)b->seen.x)
        && (later->rect.y - (int)a->seen.y == earlier->rect.y - (int)b->seen.y);
}

static void script_label_push(const struct text_desc *desc)
{
    if(!desc->anchored || !s_script_label_index) {
        vec_td_push(&s_script_labels, *desc);
        return;
    }
    int ret;
    khiter_t k = kh_put(label, s_script_label_index, label_key(desc), &ret);
    if(ret < 0) {
        vec_td_push(&s_script_labels, *desc);
        return;
    }
    if(ret == 0) {
        int idx = kh_value(s_script_label_index, k);
        if(label_repeats(desc, &vec_AT(&s_script_labels, idx))) {
            vec_AT(&s_script_labels, idx) = *desc;
            return;
        }
    }
    if(vec_td_push(&s_script_labels, *desc)) {
        kh_value(s_script_label_index, k) = vec_size(&s_script_labels) - 1;
    }else if(ret > 0) {
        kh_del(label, s_script_label_index, k);
    }
}

/* A label a script asks for is drawn with the scripts' windows, the engine's
 * with the engine's
 */
static void ui_label_push(const struct text_desc *desc)
{
    if(S_Thread_OnScript()) {
        script_label_push(desc);
        return;
    }
    SDL_LockMutex(s_lock);
    vec_td_push(&s_curr_frame_labels, *desc);
    SDL_UnlockMutex(s_lock);
}

/* The image and resolution commands of a draw list carry a block each that the
 * render thread frees once it has drawn them
 */
static void script_frame_free_userdata(struct script_frame *sf)
{
    const struct nk_draw_command *cmd;
    nk_draw_list_foreach(cmd, &sf->list, &sf->cmds) {
        free(cmd->userdata.ptr);
    }
    if(!sf->has_hud)
        return;
    nk_draw_list_foreach(cmd, &sf->hud, &sf->hud_cmds) {
        free(cmd->userdata.ptr);
    }
}

static void script_frame_clear(struct script_frame *sf)
{
    if(!sf->filled)
        return;
    script_frame_free_userdata(sf);
    nk_buffer_free(&sf->cmds);
    if(sf->has_hud)
        nk_buffer_free(&sf->hud_cmds);
    sf->has_hud = false;
    sf->filled = false;
}

/* Converts the HUD's windows of the frame just converted a second time, with
 * the others hidden meanwhile
 */
static void script_frame_convert_hud(struct script_frame *sf)
{
    struct nk_context *ctx = &s_script_ctx;
    const nk_size vused = (sf->verts.allocated + 15) & ~(nk_size)15;
    const nk_size eused = (sf->elems.allocated + 15) & ~(nk_size)15;
    if(vused >= MAX_VERTEX_MEMORY || eused >= MAX_ELEMENT_MEMORY)
        return;

    vec_win_t hidden;
    vec_win_init(&hidden);
    for(struct nk_window *win = ctx->begin; win; win = win->next) {
        if(win->flags & (NK_WINDOW_HUD | NK_WINDOW_HIDDEN))
            continue;
        if(!vec_win_push(&hidden, win))
            goto out;
        win->flags |= NK_WINDOW_HIDDEN;
    }

    struct nk_convert_config config = ui_convert_config();
    nk_buffer_init_fixed(&sf->hud_verts, (char*)sf->vmem + vused, MAX_VERTEX_MEMORY - vused);
    nk_buffer_init_fixed(&sf->hud_elems, (char*)sf->emem + eused, MAX_ELEMENT_MEMORY - eused);
    nk_buffer_init(&sf->hud_cmds, &s_nk_alloc, 4096);

    /* The commands are linked again, past the hidden windows */
    ctx->build = nk_false;
    nk_convert(ctx, &sf->hud_cmds, &sf->hud_verts, &sf->hud_elems, &config);

    sf->hud = ctx->draw_list;
    sf->hud.buffer = &sf->hud_cmds;
    sf->hud.vertices = &sf->hud_verts;
    sf->hud.elements = &sf->hud_elems;
    sf->has_hud = true;

out:
    for(int i = 0; i < vec_size(&hidden); i++) {
        vec_AT(&hidden, i)->flags &= ~(nk_flags)NK_WINDOW_HIDDEN;
    }
    vec_win_destroy(&hidden);
}

/* Called as a frame of the scripts' windows is converted: notes where in its
 * draw list an anchored run begins or ends
 */
static void anchor_mark(void *canvas, short x, short y, unsigned short w, unsigned short h,
                        nk_handle data)
{
    struct nk_draw_list *dl = canvas;
    if(dl != &s_script_ctx.draw_list || !s_script_converting)
        return;

    vec_run_t *runs = &s_script_converting->runs;
    int id = data.id >> 1;
    bool end = data.id & 1;

    if(!end) {
        if(id >= vec_size(&s_script_anchors))
            return;
        struct anchor_run run = vec_AT(&s_script_anchors, id);
        run.vbeg = dl->vertex_count;
        run.cbeg = dl->cmd_count;
        run.clip = dl->clip_rect;
        vec_run_push(runs, run);
        return;
    }

    if(vec_size(runs) == 0)
        return;
    struct anchor_run *last = &vec_AT(runs, vec_size(runs) - 1);
    if(last->id != id || last->closed)
        return;
    last->vend = dl->vertex_count;
    last->cend = dl->cmd_count;
    last->closed = true;
}

static void anchor_mark_push(int id, bool end)
{
    struct nk_command_buffer *canvas = nk_window_get_canvas(&s_script_ctx);
    /* A command outside the clip would be dropped */
    nk_push_custom(canvas, canvas->clip, anchor_mark, nk_handle_id((id << 1) | end));
}

/* How far to move a run's widgets, in its window's coordinates, to put them
 * where the camera now shows its anchor: false if that is behind the camera
 */
static bool anchor_shift(const struct anchor_run *run, mat4x4_t *view, mat4x4_t *proj,
                         int width, int height, vec2_t *out)
{
    vec3_t pos = run->anchor.pos;
    if(run->anchor.entity) {
        /* Widgets of an entity that is gone stay where the script laid them out */
        if(!G_EntityExists(run->anchor.uid)) {
            *out = (vec2_t){0.0f, 0.0f};
            return true;
        }
        pos = Entity_TopCenterPointWS(run->anchor.uid);
    }

    vec4_t pos_homo = (vec4_t){pos.x, pos.y, pos.z, 1.0f};
    vec4_t tmp, clip;
    PFM_Mat4x4_Mult4x1(view, &pos_homo, &tmp);
    PFM_Mat4x4_Mult4x1(proj, &tmp, &clip);
    if(!(clip.w > 0.0f))
        return false;

    /* Cut to whole pixels as the scripts are given them, so that a still camera moves nothing */
    float x = truncf((clip.x / clip.w + 1.0f) * width / 2.0f);
    float y = truncf(height - (clip.y / clip.w + 1.0f) * height / 2.0f);
    if(!isfinite(x) || !isfinite(y))
        return false;

    *out = (vec2_t){
        roundf((x - run->anchor.seen.x) * run->vres.x / width),
        roundf((y - run->anchor.seen.y) * run->vres.y / height)
    };
    return true;
}

/* Moves each anchored run of a copy of the shown frame with the camera, and
 * hides those whose anchors are behind it
 */
static void anchor_runs_apply(struct nk_draw_list *dl, const vec_run_t *runs)
{
    if(vec_size(runs) == 0)
        return;

    int width, height;
    Engine_WinDrawableSize(&width, &height);
    mat4x4_t view, proj;
    Entity_ScreenMats(&view, &proj);

    struct ui_vert *verts = dl->vertices->memory.ptr;
    const unsigned nverts = dl->vertices->memory.size / sizeof(struct ui_vert);
    /* The list's commands are laid out from the end of its buffer backwards */
    struct nk_draw_command *cmds = (struct nk_draw_command*)nk__draw_list_begin(dl, dl->buffer);

    for(int i = 0; i < vec_size(runs); i++) {

        const struct anchor_run *run = &vec_AT(runs, i);
        if(!run->closed)
            continue;

        vec2_t shift;
        bool shown = anchor_shift(run, &view, &proj, width, height, &shift);
        unsigned vend = (run->vend < nverts) ? run->vend : nverts;

        for(unsigned v = run->vbeg; v < vend; v++) {
            if(!shown) {
                verts[v].color[3] = 0;
                continue;
            }
            verts[v].screen_pos.x += shift.x;
            verts[v].screen_pos.y += shift.y;
        }

        /* A clip set within the run, as by a group in it, moves with it */
        unsigned cend = (run->cend < dl->cmd_count) ? run->cend : dl->cmd_count;
        for(unsigned c = run->cbeg; shown && c < cend; c++) {
            struct nk_rect *clip = &(cmds - c)->clip_rect;
            if(!memcmp(clip, &run->clip, sizeof(*clip)))
                continue;
            clip->x += shift.x;
            clip->y += shift.y;
        }
    }
}

/* The shown frame of the scripts' windows, copied for the render thread: it
 * may be shown for many frames, so its blocks are copied each time
 */
static void *script_frame_push(bool hud_only)
{
    void *ret = NULL;
    SDL_LockMutex(s_script_lock);
    /* A frame nobody asked to renew, such as one from before a full pause, is
     * not shown again
     */
    bool stale = (g_frame_idx - s_script_asked_frame > 1);
    if(s_script_pending && draw_list_pictures_ready(&s_script_frames[1 - s_script_shown].list)) {
        s_script_shown = 1 - s_script_shown;
        s_script_pending = false;
    }
    struct script_frame *sf = (s_script_shown >= 0) ? &s_script_frames[s_script_shown] : NULL;
    const struct nk_draw_list *list = !sf ? NULL : !hud_only ? &sf->list : sf->has_hud ? &sf->hud : NULL;
    if(list && !stale && list->element_count > 0) {
        struct nk_draw_list *dl = push_draw_list(list);
        if(!hud_only)
            anchor_runs_apply(dl, &sf->runs);
        draw_list_copy_userdata(dl);
        ret = dl;
    }
    SDL_UnlockMutex(s_script_lock);
    return ret;
}

static void ui_render(void *user, void *event)
{
    enum ui_render_mode mode = (enum ui_render_mode)((uintptr_t)user);
    bool held = (mode == UI_RENDER_MODE_NORMAL) && Input_ViewStill();
    void *engine = held ? engine_frame_push() : ui_convert(&s_ctx);
    /* Nothing draws the scripts' windows while a session loads */
    bool hud_only = Input_ViewHidesUI();
    void *script = (mode == UI_RENDER_MODE_NORMAL) ? script_frame_push(hud_only) : NULL;
    void *view = Input_Viewing() ? ui_convert(&s_view_ctx) : NULL;
    if(hud_only)
        engine = NULL;

    switch(mode) {
    case UI_RENDER_MODE_NORMAL: {
        R_PushCmd((struct rcmd){ R_GL_UI_LoadPictures, 0 });
        void *lists[] = {engine, script, view};
        for(int i = 0; i < ARR_SIZE(lists); i++) {
            if(!lists[i])
                continue;
            R_PushCmd((struct rcmd){
                .func = R_GL_UI_Render,
                .nargs = 1,
                .args = { lists[i] },
            });
        }
        break;
    }
    case UI_RENDER_MODE_LOADING_SCREEN: {
        /* Each goes ahead of what is queued: the last one pushed is drawn first */
        void *lists[] = {script, engine};
        for(int i = 0; i < ARR_SIZE(lists); i++) {
            if(!lists[i])
                continue;
            R_PushCmdImmediateFront((struct rcmd){
                .func = R_GL_UI_Render,
                .nargs = 1,
                .args = { lists[i] },
            });
        }
        break;
    }
    default: assert(0);
    }
}

static void ui_view_time(uint32_t ms, char *out, size_t maxout)
{
    uint32_t secs = ms / 1000;
    pf_snprintf(out, maxout, "%u:%02u", secs / 60, secs % 60);
}

static bool ui_view_button(struct nk_context *ctx, const char *label, bool chosen)
{
    if(chosen)
        nk_style_push_style_item(ctx, &ctx->style.button.normal, nk_style_item_color(nk_rgb(120, 86, 40)));
    bool ret = nk_button_label(ctx, label);
    if(chosen)
        nk_style_pop_style_item(ctx);
    return ret;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool UI_Init(const char *basedir, SDL_Window *win)
{
    s_window = win;
    s_fontmap = kh_init(font);
    if(!s_fontmap)
        return false;
    nk_file_browser_set_read_hook(ui_fb_read);

    s_image_sizes = kh_init(imgsize);
    if(!s_image_sizes) {
        kh_destroy(font, s_fontmap);
        return false;
    }

    s_lock = SDL_CreateMutex();
    if(!s_lock) {
        kh_destroy(imgsize, s_image_sizes);
        kh_destroy(font, s_fontmap);
        return false;
    }
    s_script_lock = SDL_CreateMutex();
    vec_sdlev_init(&s_script_input);
    vec_sdlev_init(&s_script_events);
    vec_td_init(&s_script_labels);
    vec_td_init(&s_script_labels_prev);
    s_script_label_index = kh_init(label);
    vec_run_init(&s_script_anchors);
    s_script_anchor_open = -1;
    s_script_shown = -1;
    s_script_pending = false;
    for(int i = 0; i < ARR_SIZE(s_script_frames); i++) {
        memset(&s_script_frames[i], 0, sizeof(s_script_frames[i]));
        s_script_frames[i].vmem = PF_MALLOC(MAX_VERTEX_MEMORY);
        s_script_frames[i].emem = PF_MALLOC(MAX_ELEMENT_MEMORY);
        vec_run_init(&s_script_frames[i].runs);
    }

    struct nk_context *ctxs[] = {&s_ctx, &s_script_ctx};
    for(int i = 0; i < ARR_SIZE(ctxs); i++) {
        nk_init(ctxs[i], &s_nk_alloc, 0);
        ctxs[i]->clip.copy = ui_clipboard_copy;
        ctxs[i]->clip.paste = ui_clipboard_paste;
        ctxs[i]->clip.userdata = nk_handle_ptr(0);
        ctxs[i]->screen.get_drawable_size = ui_get_drawable_size;
        ctxs[i]->screen.get_screen_size = ui_get_screen_size;
    }

    nk_init(&s_view_ctx, &s_nk_alloc, 0);
    s_view_ctx.clip.userdata = nk_handle_ptr(0);
    s_view_ctx.screen.get_drawable_size = ui_view_drawable_size;
    s_view_ctx.screen.get_screen_size = ui_view_screen_size;

    if(!R_UI_InitPictures())
        return false;
    R_PushCmd((struct rcmd) { R_GL_UI_Init, 0 });

    ui_init_font_stash(&s_ctx);
    nk_style_set_font(&s_script_ctx, s_ctx.style.font);
    nk_style_set_font(&s_view_ctx, s_ctx.style.font);

    vec_td_init(&s_curr_frame_labels);
    E_Global_Register(EVENT_UPDATE_UI, on_update_ui, NULL, G_RUNNING | G_PAUSED_UI_RUNNING);
    E_Global_Register(EVENT_RENDER_UI, ui_render, (void*)(uintptr_t)UI_RENDER_MODE_NORMAL, 
        G_RUNNING | G_PAUSED_UI_RUNNING | G_PAUSED_FULL);

    return true;
}

void UI_Shutdown(void)
{
    E_Global_Unregister(EVENT_UPDATE_UI, on_update_ui);
    E_Global_Unregister(EVENT_RENDER_UI, ui_render);
    vec_td_destroy(&s_curr_frame_labels);

    nk_font_atlas_clear(&s_atlas);
    nk_free(&s_ctx);
    memset(&s_ctx, 0, sizeof(s_ctx));
    nk_free(&s_script_ctx);
    memset(&s_script_ctx, 0, sizeof(s_script_ctx));
    engine_frame_clear();
    nk_free(&s_view_ctx);
    memset(&s_view_ctx, 0, sizeof(s_view_ctx));
    for(int i = 0; i < ARR_SIZE(s_script_frames); i++) {
        struct script_frame *sf = &s_script_frames[i];
        script_frame_clear(sf);
        PF_FREE(sf->vmem);
        PF_FREE(sf->emem);
        vec_run_destroy(&sf->runs);
    }
    vec_sdlev_destroy(&s_script_input);
    vec_sdlev_destroy(&s_script_events);
    vec_td_destroy(&s_script_labels);
    vec_td_destroy(&s_script_labels_prev);
    if(s_script_label_index) {
        kh_destroy(label, s_script_label_index);
    }
    vec_run_destroy(&s_script_anchors);
    SDL_DestroyMutex(s_script_lock);
    SDL_DestroyMutex(s_lock);

    const char *key;
    struct nk_font *curr;
    (void)curr;

    kh_foreach(s_fontmap, key, curr, { PF_FREE(key); });
    kh_destroy(font, s_fontmap);

    uint64_t size;
    (void)size;
    kh_foreach(s_image_sizes, key, size, { PF_FREE(key); });
    kh_destroy(imgsize, s_image_sizes);

    R_PushCmd((struct rcmd){ R_GL_UI_Shutdown, 0});
}

void UI_InputBegin(void)
{
    nk_input_begin(&s_ctx);
}

void UI_InputEnd(void)
{
    nk_input_end(&s_ctx);
    /* The engine's windows are drawn in the style the scripts set, as it
     * stood when their last frame ended
     */
    SDL_LockMutex(s_script_lock);
    if(s_script_shown >= 0) {
        const struct script_frame *sf = &s_script_frames[s_script_shown];
        s_ctx.style = sf->style;
        if(sf->font)
            s_active_font = sf->font;
    }
    SDL_UnlockMutex(s_script_lock);
}

void UI_ViewInputBegin(void)
{
    nk_input_begin(&s_view_ctx);
}

void UI_ViewHandleEvent(SDL_Event *evt)
{
    ui_handle_event(&s_view_ctx, evt, false);
}

void UI_ViewInputEnd(void)
{
    nk_input_end(&s_view_ctx);
}

void UI_ViewControls(const struct ui_view_state *state, struct ui_view_actions *out)
{
    struct nk_context *ctx = &s_view_ctx;
    memset(out, 0, sizeof(*out));
    out->speed = -1;

    struct nk_vec2i drawable = ui_view_drawable_size();
    if(drawable.x <= 0 || drawable.y <= 0)
        return;
    const struct nk_vec2i vres = {VIEW_VRES_WIDTH, VIEW_VRES_WIDTH * drawable.y / drawable.x};
    /* The font is the last one the scripts chose */
    nk_style_set_font(ctx, s_ctx.style.font);

    struct nk_style *s = &ctx->style;
    if(state->cursor) {
        nk_style_push_color(ctx, &s->window.background, nk_rgba(0,0,0,0));
        nk_style_push_style_item(ctx, &s->window.fixed_background, nk_style_item_color(nk_rgba(0,0,0,0)));
        if(nk_begin_with_vres(ctx, "__view_cursor__", nk_rect(0, 0, vres.x, vres.y),
            NK_WINDOW_NO_INPUT | NK_WINDOW_BACKGROUND | NK_WINDOW_NO_SCROLLBAR, vres)) {

            struct nk_command_buffer *canvas = nk_window_get_canvas(ctx);
            float x = state->cursor_x * vres.x, y = state->cursor_y * vres.y;
            nk_fill_triangle(canvas, x, y, x, y + 17, x + 12, y + 12, nk_rgba(0, 0, 0, 200));
            nk_fill_triangle(canvas, x + 2, y + 4, x + 2, y + 13, x + 8, y + 10, nk_rgba(255, 210, 120, 255));
        }
        nk_end(ctx);
        nk_style_pop_style_item(ctx);
        nk_style_pop_color(ctx);
    }

    bool notice = state->ended || state->diverged;
    float height = VIEW_BAR_HEIGHT + (state->ended ? VIEW_ROW_HEIGHT : 0) + (state->diverged ? VIEW_ROW_HEIGHT : 0);
    struct nk_rect bounds = nk_rect((vres.x - VIEW_BAR_WIDTH) / 2.0f, vres.y - height - 12, VIEW_BAR_WIDTH, height);
    (void)notice;

    nk_style_push_style_item(ctx, &s->window.fixed_background, nk_style_item_color(nk_rgba(24, 20, 16, 215)));
    if(nk_begin_with_vres(ctx, "__view_controls__", bounds, NK_WINDOW_NO_SCROLLBAR | NK_WINDOW_BORDER, vres)) {

        char text[160];
        if(state->ended) {
            nk_layout_row_dynamic(ctx, VIEW_ROW_HEIGHT - 6, 1);
            nk_label_colored(ctx, state->why && state->why[0] ? state->why : "The replay ends here.",
                NK_TEXT_CENTERED, nk_rgb(255, 210, 120));
        }
        if(state->diverged) {
            pf_snprintf(text, sizeof(text), "The replay left the recording at tick %llu: what follows may differ.",
                (unsigned long long)state->diverged_tick);
            nk_layout_row_dynamic(ctx, VIEW_ROW_HEIGHT - 6, 1);
            nk_label_colored(ctx, text, NK_TEXT_CENTERED, nk_rgb(255, 120, 100));
        }

        static const char *speeds[] = {"1x", "2x", "4x", "Max"};
        nk_layout_row_begin(ctx, NK_STATIC, VIEW_ROW_HEIGHT - 6, 8);
        nk_layout_row_push(ctx, 84);
        if(nk_button_label(ctx, state->ended ? "Ended" : state->paused ? "Play" : "Pause"))
            out->toggle_pause = true;
        for(int i = 0; i < ARR_SIZE(speeds); i++) {
            nk_layout_row_push(ctx, 50);
            if(ui_view_button(ctx, speeds[i], state->speed == i))
                out->speed = i;
        }
        nk_layout_row_push(ctx, 168);
        if(nk_button_label(ctx, state->free_cam ? "Free camera" : "Player's view"))
            out->toggle_view = true;
        nk_layout_row_push(ctx, 140);
        if(nk_button_label(ctx, state->reveal ? "Fog of war: off" : "Fog of war: on"))
            out->toggle_fog = true;
        nk_layout_row_push(ctx, 84);
        if(nk_button_label(ctx, "Exit"))
            out->exit = true;
        nk_layout_row_end(ctx);

        char now[32], total[32];
        ui_view_time(state->ms, now, sizeof(now));
        ui_view_time(state->total_ms, total, sizeof(total));
        pf_snprintf(text, sizeof(text), "%s / %s   tick %llu of %llu", now, total,
            (unsigned long long)state->tick, (unsigned long long)state->total_ticks);
        nk_layout_row_begin(ctx, NK_STATIC, VIEW_ROW_HEIGHT - 12, 2);
        nk_layout_row_push(ctx, 470);
        nk_size cur = state->tick, max = state->total_ticks ? state->total_ticks : 1;
        nk_progress(ctx, &cur, max, NK_FIXED);
        nk_layout_row_push(ctx, 290);
        nk_label(ctx, text, NK_TEXT_RIGHT);
        nk_layout_row_end(ctx);
    }
    nk_end(ctx);
    nk_style_pop_style_item(ctx);

    out->hovered = nk_window_is_any_hovered(ctx);
}

void UI_ScriptFrameAsk(void)
{
    s_script_asked_frame = g_frame_idx;
}

bool UI_ScriptFrameAsked(void)
{
    return (g_frame_idx - s_script_asked_frame <= 1);
}

void UI_ScriptFrameBegin(void)
{
    const char *pending = LF_XCHG(&s_script_font_pending, NULL, LF_AR);
    if(pending)
        UI_SetActiveFont(pending);

    SDL_LockMutex(s_script_lock);
    vec_sdlev_t taken = s_script_input;
    s_script_input = s_script_events;
    s_script_events = taken;
    SDL_UnlockMutex(s_script_lock);

    nk_input_begin(&s_script_ctx);
    for(int i = 0; i < vec_size(&s_script_events); i++) {
        ui_handle_event(&s_script_ctx, &vec_AT(&s_script_events, i), false);
    }
    nk_input_end(&s_script_ctx);
    vec_sdlev_reset(&s_script_events);

    /* The scripts that draw labels and the frames of their windows keep their
     * own time: a frame that no label came in for draws the last one's again,
     * once, so that the labels do not blink when the two fall out of step
     */
    if(vec_size(&s_script_labels) > 0) {
        ui_draw_labels(&s_script_ctx, &s_script_labels);
        vec_td_t drawn = s_script_labels;
        s_script_labels = s_script_labels_prev;
        s_script_labels_prev = drawn;
        vec_td_reset(&s_script_labels);
        if(s_script_label_index) {
            kh_clear(label, s_script_label_index);
        }
    }else{
        ui_draw_labels(&s_script_ctx, &s_script_labels_prev);
        vec_td_reset(&s_script_labels_prev);
    }
}

void UI_ScriptFrameEnd(void)
{
    SDL_LockMutex(s_script_lock);
    int back = (s_script_shown < 0) ? 0 : 1 - s_script_shown;
    s_script_pending = false;
    SDL_UnlockMutex(s_script_lock);

    struct script_frame *sf = &s_script_frames[back];
    script_frame_clear(sf);

    struct nk_buffer cmds, vbuf, ebuf;
    struct nk_convert_config config = ui_convert_config();
    nk_buffer_init_fixed(&vbuf, sf->vmem, MAX_VERTEX_MEMORY);
    nk_buffer_init_fixed(&ebuf, sf->emem, MAX_ELEMENT_MEMORY);
    nk_buffer_init(&cmds, &s_nk_alloc, 4096);
    vec_run_reset(&sf->runs);
    s_script_converting = sf;
    nk_convert(&s_script_ctx, &cmds, &vbuf, &ebuf, &config);
    s_script_converting = NULL;
    vec_run_reset(&s_script_anchors);
    s_script_anchor_open = -1;

    /* The context forgets the list when it is cleared: the frame keeps its
     * own copy of it, and the memory it was laid out in
     */
    sf->list = s_script_ctx.draw_list;
    sf->cmds = cmds;
    sf->verts = vbuf;
    sf->elems = ebuf;
    sf->list.buffer = &sf->cmds;
    sf->list.vertices = &sf->verts;
    sf->list.elements = &sf->elems;
    sf->style = s_script_ctx.style;
    sf->font = s_script_active_font;
    sf->filled = true;
    if(Input_Viewing())
        script_frame_convert_hud(sf);
    nk_clear(&s_script_ctx);

    bool ready = draw_list_pictures_ready(&sf->list);
    SDL_LockMutex(s_script_lock);
    if(ready || s_script_shown < 0) {
        s_script_shown = back;
    }else{
        s_script_pending = true;
    }
    SDL_UnlockMutex(s_script_lock);
}

bool UI_AnchorBegin(const struct ui_anchor *anchor, vec2_t vres)
{
    if(!s_script_ctx.current || s_script_anchor_open >= 0)
        return false;

    struct anchor_run run = (struct anchor_run){
        .anchor = *anchor,
        .vres = vres,
        .id = vec_size(&s_script_anchors)
    };
    if(!vec_run_push(&s_script_anchors, run))
        return false;

    s_script_anchor_open = run.id;
    anchor_mark_push(run.id, false);
    return true;
}

void UI_AnchorEnd(void)
{
    if(s_script_anchor_open < 0)
        return;
    if(s_script_ctx.current) {
        anchor_mark_push(s_script_anchor_open, true);
    }
    s_script_anchor_open = -1;
}

bool UI_AnchorOpen(void)
{
    return (s_script_anchor_open >= 0);
}

void UI_HandleEvent(SDL_Event *evt)
{
    bool covered = false;
    if(evt->type == SDL_MOUSEBUTTONDOWN) {
        covered = S_UI_MouseOverObscuringWindow(evt->button.x, evt->button.y);
    }else if(evt->type == SDL_MOUSEWHEEL) {
        int x, y;
        Input_GetMouseState(&x, &y);
        covered = S_UI_MouseOverObscuringWindow(x, y);
    }
    ui_handle_event(&s_ctx, evt, covered);

    SDL_LockMutex(s_script_lock);
    vec_sdlev_push(&s_script_input, *evt);
    SDL_UnlockMutex(s_script_lock);
}

void UI_DrawText(const char *text, struct rect rect, struct rgba rgba)
{
    struct text_desc d = (struct text_desc){.rect = rect, .rgba = rgba};
    pf_strlcpy(d.text, text, sizeof(d.text));
    ui_label_push(&d);
}

void UI_DrawTextOutlined(const char *text, struct rect rect, struct rgba rgba, struct rgba outline,
                         bool centred)
{
    struct text_desc d = (struct text_desc){.rect = rect, .rgba = rgba, .outline = outline, .centred = centred};
    pf_strlcpy(d.text, text, sizeof(d.text));
    ui_label_push(&d);
}

void UI_DrawTextAnchored(const char *text, struct rect rect, struct rgba rgba, struct rgba outline,
                         bool centred, const struct ui_anchor *anchor)
{
    struct text_desc d = (struct text_desc){.rect = rect, .rgba = rgba, .outline = outline, .centred = centred,
        .anchored = (anchor != NULL)};
    if(anchor) {
        d.anchor = *anchor;
    }
    pf_strlcpy(d.text, text, sizeof(d.text));
    ui_label_push(&d);
}

vec2_t UI_ArAdjustedVRes(vec2_t vres)
{
    int winw, winh;
    Engine_WinDrawableSize(&winw, &winh);

    float curr_ar = ((float)winw) / winh;
    float old_ar = vres.x / vres.y;

    if(curr_ar < old_ar) { /* vertical compression */

        return (vec2_t) {
            round(vres.x * (curr_ar / old_ar)),
            round(vres.y)
        };
    
    }else { /* horizontal compression */

        return (vec2_t) {
            round(vres.x),
            round(vres.y * (old_ar / curr_ar))
        };
    }
}

vec2_t UI_GetTextVres(void)
{
    return s_vres;
}

struct rect UI_BoundsForAspectRatio(struct rect from_bounds, vec2_t from_res, 
                                    vec2_t to_res, int resize_mask)
{
    int left_x = left_x_point(from_bounds, from_res, to_res, resize_mask);
    int right_x = right_x_point(from_bounds, from_res, to_res, resize_mask);
    int top_y = top_y_point(from_bounds, from_res, to_res, resize_mask);
    int bot_y = bot_y_point(from_bounds, from_res, to_res, resize_mask);

    return (struct rect){
        left_x,        
        top_y,
        right_x - left_x, 
        bot_y - top_y
    };
}

bool UI_RectInVres(struct rect bounds, vec2_t vres)
{
    return bounds.x + bounds.w > 0 && bounds.x < vres.x
        && bounds.y + bounds.h > 0 && bounds.y < vres.y;
}

struct nk_context *UI_GetContext(void)
{
    return &s_ctx;
}

struct nk_context *UI_GetScriptContext(void)
{
    return &s_script_ctx;
}

const char *UI_GetActiveFont(void)
{
    if(S_Thread_OnScript() && s_script_active_font)
        return s_script_active_font;
    assert(s_active_font);
    return s_active_font;
}

bool UI_SetActiveFont(const char *name)
{
    khiter_t k = kh_get(font, s_fontmap, name);
    if(k == kh_end(s_fontmap))
        return false;

    struct nk_user_font *uf = &kh_value(s_fontmap, k)->handle;
    /* The scripts' font reaches the engine's windows with the style of their
     * next frame
     */
    if(S_Thread_OnScript()) {
        nk_style_set_font(&s_script_ctx, uf);
        s_script_active_font = kh_key(s_fontmap, k);
        LF_STORE(&s_script_font_pending, NULL, LF_REL);
        return true;
    }
    nk_style_set_font(&s_ctx, uf);
    s_active_font = kh_key(s_fontmap, k);
    return true;
}

void UI_SetScriptFont(const char *name)
{
    khiter_t k = kh_get(font, s_fontmap, name);
    if(k == kh_end(s_fontmap))
        return;
    if(!S_Thread_Running()) {
        nk_style_set_font(&s_script_ctx, &kh_value(s_fontmap, k)->handle);
        s_script_active_font = kh_key(s_fontmap, k);
        return;
    }
    LF_STORE(&s_script_font_pending, kh_key(s_fontmap, k), LF_REL);
}

void UI_ClearState(void)
{
    UI_SetActiveFont("__default__");
    UI_SetScriptFont("__default__");

    /* A session starts with none of the last one's windows in the scripts'
     * context, nor its pointer: what a window keeps between frames (which
     * one is active, what is hovered) is the same however the session
     * was come to. A second clear frees the windows the first one aged.
     */
    nk_clear(&s_script_ctx);
    nk_clear(&s_script_ctx);
    memset(&s_script_ctx.input, 0, sizeof(s_script_ctx.input));
    s_script_ctx.input.mouse.pos = nk_vec2(-10000.0f, -10000.0f);
    s_script_ctx.input.mouse.prev = s_script_ctx.input.mouse.pos;

    /* The last one's windows are not up any more: the session's first ones
     * come with its first frame, which waits for their pictures, rather than
     * being held back until those are ready
     */
    SDL_LockMutex(s_script_lock);
    s_script_shown = -1;
    s_script_pending = false;
    SDL_UnlockMutex(s_script_lock);
}

bool UI_ImageSize(const char *texpath, int *out_w, int *out_h)
{
    /* Both the main thread and the script thread ask */
    SDL_LockMutex(s_lock);
    bool ret = ui_image_size(texpath, out_w, out_h);
    SDL_UnlockMutex(s_lock);
    return ret;
}

void UI_RenderLoadingScreen(void)
{
    on_update_ui(NULL, NULL);
    ui_render((void*)(uintptr_t)UI_RENDER_MODE_LOADING_SCREEN, NULL);
}

