/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2025-2026 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_UI_LOADING_SCREEN

#include "public/loading_screen.h"
#include "ui_private.h"
#include "../main.h"
#include "../config.h"
#include "public/ui.h"
#include "../main.h"
#include "../render/public/render.h"
#include "../render/public/render_ctrl.h"
#include "../game/public/game.h"
#include "../lib/public/vec.h"
#include "../perf/public/mem.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/stb_image.h"
#include "../lib/public/nk_file_browser.h"

#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <stdlib.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_UI, MEM_SUB_UI_LOADING_SCREEN)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_UI, MEM_SUB_UI_LOADING_SCREEN)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_UI, MEM_SUB_UI_LOADING_SCREEN)


VEC_TYPE(str, const char*)
VEC_IMPL(static inline, str, const char*)

#define LOADING_SCREEN_CHANGE_PERIOD_MS (5000)
#define STATUS_MIN_SHOWN_MS              (1000)
#define STATUS_BOX_WIDTH                (1400)
#define STATUS_TEXT_PAD                 (80)
#define STATUS_TEXT_MARGIN              (18)
#define STATUS_CHAR_WIDTH               (17)
#define SPRITE_FPS                      (1)

#define MIN(a, b)                       ((a) < (b) ? (a) : (b))

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

/* Only used before the renderer is up */
static SDL_Surface *s_early_loading_screen;

static uint32_t     s_last_change_tick = 0;
static vec_str_t    s_loading_screens;
static int          s_curr_index = 0;
static char         s_status_text[512];
/* The status on screen, and when it was put there */
static char         s_shown_text[256];
static uint32_t     s_shown_tick = 0;

static vec_str_t    s_anim_sprites;
static uint32_t     s_anim_update_tick = 0;
static int          s_anim_index = 0;

static vec_str_t    s_render_stack;
static vec_str_t    s_main_stack;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static void index_loading_screens(void)
{
    char absdir[NK_MAX_PATH_LEN];
    pf_snprintf(absdir, sizeof(absdir), "%s/%s", g_basepath, "assets/loading_screens");

    size_t nfiles = 0;
    struct file *files = nk_file_list(absdir, &nfiles);

    for(int i = 0; i < nfiles; i++) {
        if(files[i].is_dir)
            continue;

        char path[NK_MAX_PATH_LEN];
        pf_snprintf(path, sizeof(path), "%s/%s", "assets/loading_screens", files[i].name);

        if(pf_endswith(path, CONFIG_LOADING_SCREEN)
        || pf_endswith(path, CONFIG_LOADING_WINDOW))
            continue;

        if(!pf_endswith(path, ".png")
        && !pf_endswith(path, ".jpg")
        && !pf_endswith(path, ".jpeg"))
            continue;

        const char *loading_screen = pf_strdup(path);
        if(!loading_screen)
            continue;
        vec_str_push(&s_loading_screens, loading_screen);
    }
}

static int compare_strings(const void *a, const void *b)
{
    const char *stra = *(const char**)a;
    const char *strb = *(const char**)b;
    return strcmp(stra, strb);
}

static void index_anim_sprites(void)
{
    char absdir[NK_MAX_PATH_LEN];
    pf_snprintf(absdir, sizeof(absdir), "%s/%s", g_basepath, CONFIG_LOADING_SPRITE);

    size_t nfiles = 0;
    struct file *files = nk_file_list(absdir, &nfiles);

    for(int i = 0; i < nfiles; i++) {
        if(files[i].is_dir)
            continue;

        char path[NK_MAX_PATH_LEN];
        pf_snprintf(path, sizeof(path), "%s/%s", CONFIG_LOADING_SPRITE, files[i].name);

        if(!pf_endswith(path, ".png"))
            continue;
        
        const char *sprite = pf_strdup(path);
        if(!sprite)
            continue;
        vec_str_push(&s_anim_sprites, sprite);
    }
    qsort(s_anim_sprites.array, vec_size(&s_anim_sprites), sizeof(char*), compare_strings);
}

static const char *next_loading_screen(void)
{
    const char *ret = CONFIG_LOADING_SCREEN;
    if(vec_size(&s_loading_screens) > 0) {
        ret = vec_AT(&s_loading_screens, s_curr_index);
    }
    uint32_t now = SDL_GetTicks();
    if(s_last_change_tick == 0) {
        s_last_change_tick = now;
    }
    if(SDL_TICKS_PASSED(now, s_last_change_tick + LOADING_SCREEN_CHANGE_PERIOD_MS)
    && (vec_size(&s_loading_screens) > 0)) {
        /* Make sure we don't show the same screen twice in a row */
        int next;
        do{
            next = rand() % (vec_size(&s_loading_screens));
        }while(next == s_curr_index);
        assert(next < vec_size(&s_loading_screens));

        s_curr_index = next;
        s_last_change_tick = now;
    }
    return ret;
}

/* The text is drawn in the box's own window: a label has another, which the box
 * covers when the frame before the loading drew no labels
 */
static void draw_status_text(const char *text, struct rect bounds)
{
    const vec2_t vres = (vec2_t){1920, 1080};
    const vec2_t adj_vres = UI_ArAdjustedVRes(vres);
    struct nk_context *ctx = UI_GetContext();

    struct rect padded = (struct rect){
        (vres.x - STATUS_BOX_WIDTH)/2, bounds.y - 8, STATUS_BOX_WIDTH, bounds.h + 12 
    };
    struct rect adj_bounds = UI_BoundsForAspectRatio(padded, vres, adj_vres, ANCHOR_DEFAULT); 
    const int flags = NK_WINDOW_NOT_INTERACTIVE | NK_WINDOW_BACKGROUND | NK_WINDOW_NO_SCROLLBAR;

    struct nk_style_item style = (struct nk_style_item){
        .type = NK_STYLE_ITEM_TEXPATH,
    };
    pf_strlcpy(style.data.texpath, CONFIG_LOADING_WINDOW, sizeof(style.data.texpath));
    nk_style_push_style_item(ctx, &ctx->style.window.fixed_background, style);

    if(nk_begin_with_vres(ctx, "__loading_screen__", 
        (struct nk_rect){adj_bounds.x, adj_bounds.y, adj_bounds.w, adj_bounds.h}, 
        flags, (struct nk_vec2i){adj_vres.x, adj_vres.y})) {

        struct nk_command_buffer *canvas = nk_window_get_canvas(ctx);
        nk_push_scissor(canvas, nk_rect(adj_bounds.x, adj_bounds.y, adj_bounds.w, adj_bounds.h));
        nk_draw_text(canvas, nk_rect(bounds.x, bounds.y, bounds.w, bounds.h), text, strlen(text),
            ctx->style.font, nk_rgba(0, 0, 0, 255), nk_rgba(255, 0, 0, 255));
    }
    nk_end(ctx);
    nk_style_pop_style_item(ctx);
}

static void draw_loading_animation(void)
{
    if(vec_size(&s_anim_sprites) == 0)
        return;

    uint32_t now = SDL_GetTicks();
    if(s_anim_update_tick == 0) {
        s_anim_update_tick = now;
    }
    int frame_period_ms = 1000.0f / SPRITE_FPS;
    const char *curr_sprite = vec_AT(&s_anim_sprites, s_anim_index);
    if(SDL_TICKS_PASSED(now, s_anim_update_tick + frame_period_ms)) {
        s_anim_update_tick = now;
        s_anim_index = (s_anim_index + 1) % vec_size(&s_anim_sprites);
    }

    const vec2_t vres = (vec2_t){1920, 1080};
    const vec2_t adj_vres = UI_ArAdjustedVRes(vres);
    struct nk_context *ctx = UI_GetContext();

    const float dim = 80.0f;
    struct rect bounds = (struct rect){
        .x = (adj_vres.x - dim) / 2,
        .y = adj_vres.y - 220,
        .w = dim,
        .h = dim
    };
    struct rect adj_bounds = UI_BoundsForAspectRatio(bounds, vres, adj_vres, ANCHOR_DEFAULT); 
    const int flags = NK_WINDOW_NOT_INTERACTIVE | NK_WINDOW_BACKGROUND | NK_WINDOW_NO_SCROLLBAR;

    struct nk_style_item style = (struct nk_style_item){
        .type = NK_STYLE_ITEM_TEXPATH,
    };
    pf_strlcpy(style.data.texpath, curr_sprite, sizeof(style.data.texpath));
    nk_style_push_style_item(ctx, &ctx->style.window.fixed_background, style);

    if(nk_begin_with_vres(ctx, "__loading_screen_sprite__", 
        (struct nk_rect){adj_bounds.x, adj_bounds.y, adj_bounds.w, adj_bounds.h}, 
        flags, (struct nk_vec2i){adj_vres.x, adj_vres.y})) {
    }
    nk_end(ctx);
    nk_style_pop_style_item(ctx);
}

static void get_status_text(char *out, size_t maxout)
{
    /* render statuses have priority over simulation statuses */
    const char *status = s_status_text;
    if(vec_size(&s_render_stack) > 0) {

        size_t last = vec_size(&s_render_stack) -1;
        status = vec_AT(&s_render_stack, last);

    }else if(vec_size(&s_main_stack) > 0) {

        size_t last = vec_size(&s_main_stack) -1;
        status = vec_AT(&s_main_stack, last);
    }

    pf_snprintf(out, maxout, "%s", status);
}

/* A status stays on screen for STATUS_MIN_SHOWN_MS before the next replaces it */
static const char *shown_status_text(void)
{
    char curr[sizeof(s_shown_text)];
    get_status_text(curr, sizeof(curr));

    uint32_t now = SDL_GetTicks();
    bool first = (s_shown_text[0] == '\0');
    if(strcmp(curr, s_shown_text)
    && (first || SDL_TICKS_PASSED(now, s_shown_tick + STATUS_MIN_SHOWN_MS))) {
        pf_strlcpy(s_shown_text, curr, sizeof(s_shown_text));
        s_shown_tick = now;
    }
    return s_shown_text;
}

static float text_width(const char *text, size_t len)
{
    const struct nk_user_font *font = UI_GetContext()->style.font;
    if(!font || !font->width)
        return len * STATUS_CHAR_WIDTH;
    return font->width(font->userdata, font->height, text, (int)len);
}

/* Ends a text that does not fit the width in an ellipsis */
static void ellipsize(char *text, size_t maxlen, float width)
{
    const char dots[] = "...";
    size_t len = strlen(text);
    if(text_width(text, len) <= width)
        return;

    float room = width - text_width(dots, strlen(dots));
    while(len > 0 && (text_width(text, len) > room || len + sizeof(dots) > maxlen)) {
        /* Step back a whole UTF-8 character */
        do{
            len--;
        }while(len > 0 && ((unsigned char)text[len] & 0xc0) == 0x80);
    }
    while(len > 0 && text[len - 1] == ' ')
        len--;
    memcpy(text + len, dots, sizeof(dots));
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool UI_LoadingScreen_Init(void)
{
    ASSERT_IN_MAIN_THREAD();
    SDL_Surface *surface = NULL;
    bool ret = false;

    vec_str_init(&s_loading_screens);
    vec_str_init(&s_anim_sprites);
    vec_str_init(&s_render_stack);
    vec_str_init(&s_main_stack);

    index_loading_screens();
    index_anim_sprites();
    s_curr_index = rand() % (vec_size(&s_loading_screens)+1);

    char fullpath[512];
    pf_snprintf(fullpath, sizeof(fullpath), "%s/%s", g_basepath, CONFIG_LOADING_SCREEN);

    int width, height, orig_format;
    unsigned char *image = stbi_load(fullpath, &width, &height, 
        &orig_format, STBI_rgb);

    if(!image) {
        fprintf(stderr, "Loading Screen: Failed to load image: %s\n", fullpath);
        goto fail_load_image;
    }

    surface = SDL_CreateRGBSurfaceWithFormat(0, width, height, 24, SDL_PIXELFORMAT_RGB24);

    if(!surface) {
        fprintf(stderr, "Loading Screen: Failed to create SDL surface: %s\n", SDL_GetError());    
        goto fail_surface;
    }

    memcpy(surface->pixels, image, width * height * 3);
    s_early_loading_screen = surface;
    ret = true;

fail_surface:
    stbi_image_free(image);
fail_load_image:
    return ret;
}

void UI_LoadingScreen_DrawEarly(SDL_Window *window)
{
    ASSERT_IN_MAIN_THREAD();
    assert(window);

    if(!s_early_loading_screen)
        return;

    SDL_Surface *win_surface = SDL_GetWindowSurface(window);
    SDL_Renderer *sw_renderer = SDL_CreateSoftwareRenderer(win_surface);
    assert(sw_renderer);

    SDL_SetRenderDrawColor(sw_renderer, 0x00, 0x00, 0x00, 0xff);
    SDL_RenderClear(sw_renderer);

    SDL_Texture *tex;
    if(s_early_loading_screen && (tex = SDL_CreateTextureFromSurface(sw_renderer, s_early_loading_screen))) {
        SDL_RenderCopy(sw_renderer, tex, NULL, NULL);
        SDL_DestroyTexture(tex);
    }

    SDL_UpdateWindowSurface(window);
    SDL_DestroyRenderer(sw_renderer);
}

void UI_LoadingScreen_Shutdown(void)
{
    for(int i = 0; i < vec_size(&s_loading_screens); i++) {
        const char *curr = vec_AT(&s_loading_screens, i);
        PF_FREE(curr);
    }
    vec_str_destroy(&s_loading_screens);

    for(int i = 0; i < vec_size(&s_anim_sprites); i++) {
        const char *curr = vec_AT(&s_anim_sprites, i);
        PF_FREE(curr);
    }
    vec_str_destroy(&s_anim_sprites);

    for(int i = 0; i < vec_size(&s_render_stack); i++) {
        const char *curr = vec_AT(&s_render_stack, i);
        PF_FREE(curr);
    }
    vec_str_destroy(&s_render_stack);

    for(int i = 0; i < vec_size(&s_main_stack); i++) {
        const char *curr = vec_AT(&s_main_stack, i);
        PF_FREE(curr);
    }
    vec_str_destroy(&s_main_stack);

    if(s_early_loading_screen) {
        SDL_FreeSurface(s_early_loading_screen);
    }
}

/* As we are pusing to the _front_ of the render queue, push the rendering 
 * commands in reverse order. */
void UI_LoadingScreen_Tick(void)
{
    G_LoadingFrame(true);
    R_PushCmdImmediateFront((struct rcmd){ R_GL_SwapchainPresentLast, 0 });
    R_PushCmdImmediateFront((struct rcmd){ R_GL_EndFrame, 0 });

    char old_font[256];
    pf_strlcpy(old_font, UI_GetActiveFont(), sizeof(old_font));
    UI_SetActiveFont("__default__.32");

    const float max_width = STATUS_BOX_WIDTH - 2 * STATUS_TEXT_PAD;
    char buff[256];
    pf_strlcpy(buff, shown_status_text(), sizeof(buff));
    ellipsize(buff, sizeof(buff), max_width - STATUS_TEXT_MARGIN);

    const vec2_t vres = (vec2_t){1920, 1080};
    const vec2_t adj_vres = UI_ArAdjustedVRes(vres);
    const float width = MIN(text_width(buff, strlen(buff)) + STATUS_TEXT_MARGIN, max_width);
    const struct rect bounds = (struct rect){
        .x = (adj_vres.x / 2) - (width / 2),
        .y = adj_vres.y - 45,
        .w = width,
        .h = 36
    };

    draw_status_text(buff, bounds);
    draw_loading_animation();
    UI_RenderLoadingScreen();
    UI_SetActiveFont(old_font);

    const char *screen = next_loading_screen();
    R_PushCmdImmediateFront((struct rcmd){
        .func = R_GL_DrawLoadingScreen,
        .nargs = 1,
        .args = {
            R_PushArg(screen, strlen(screen) + 1)
        }
    });
    R_PushCmdImmediateFront((struct rcmd){ R_GL_BeginFrame, 0 });
    G_LoadingFrame(false);
}

void UI_LoadingScreen_SetStatusText(char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(s_status_text, sizeof(s_status_text), fmt, args);
    s_status_text[sizeof(s_status_text)-1] = '\0';
    va_end(args);
}

void UI_LoadingScreen_PushRenderStatus(char *fmt, ...)
{
    ASSERT_IN_RENDER_THREAD();

    if(Engine_InRunningState())
        return;

    char buff[256];
    va_list args;

    va_start(args, fmt);
    vsnprintf(buff, sizeof(buff), fmt, args);
    buff[sizeof(buff)-1] = '\0';
    va_end(args);

    char *copy = pf_strdup(buff);
    if(copy) {
        vec_str_push(&s_render_stack, copy);
    }
}

void UI_LoadingScreen_PopRenderStatus(void)
{
    ASSERT_IN_RENDER_THREAD();

    if(Engine_InRunningState())
        return;

    if(vec_size(&s_render_stack) == 0)
        return;

    const char *popped = vec_str_pop(&s_render_stack);
    PF_FREE(popped);
}

void UI_LoadingScreen_PushSimStatus(char *fmt, ...)
{
    ASSERT_IN_MAIN_THREAD();

    if(Engine_InRunningState())
        return;

    char buff[256];
    va_list args;

    va_start(args, fmt);
    vsnprintf(buff, sizeof(buff), fmt, args);
    buff[sizeof(buff)-1] = '\0';
    va_end(args);

    char *copy = pf_strdup(buff);
    if(copy) {
        vec_str_push(&s_main_stack, copy);
    }
}


void UI_LoadingScreen_PopSimStatus(void)
{
    ASSERT_IN_MAIN_THREAD();

    if(Engine_InRunningState())
        return;

    if(vec_size(&s_main_stack) == 0)
        return;

    const char *popped = vec_str_pop(&s_main_stack);
    PF_FREE(popped);
}

void UI_LoadingScreen_ClearState(void)
{
    for(int i = 0; i < vec_size(&s_render_stack); i++) {
        const char *curr = vec_AT(&s_render_stack, i);
        PF_FREE(curr);
    }
    vec_str_reset(&s_render_stack);

    for(int i = 0; i < vec_size(&s_main_stack); i++) {
        const char *curr = vec_AT(&s_main_stack, i);
        PF_FREE(curr);
    }
    vec_str_reset(&s_main_stack);
    s_shown_text[0] = '\0';
}

