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

#ifndef UI_H
#define UI_H

#include "lib/public/pf_math.h"
#include <stdbool.h>
#include <stdint.h>
#include <SDL.h>

struct nk_context;
struct nk_buffer;

struct rect{
    int x, y, w, h;
};

struct rgba{
    unsigned char r, g, b, a;
};

/* A point in the world the scripts lay widgets out by: an entity's top centre,
 * else a fixed point
 */
struct ui_anchor{
    bool     entity;
    uint32_t uid;
    /* The point, of an anchor that is not an entity */
    vec3_t   pos;
    /* Where the script saw the point on the screen, in pixels */
    vec2_t   seen;
};

/* When the window is anchored to more than one point in a single dimension, the aspect ratio of the window 
 * will change as the screen aspect ratio changes. For example, anchoring a full-screen window to the top,
 * bottom, left and right edges will ensure that it always takes up the entire screen regardless of resolution.
 * When a window is anchored to only one point in each dimension, the aspect ratio will stay constant. */
enum resize_opts{
    /* Distance between window's left edge and screen's left edge is constant */
    ANCHOR_X_LEFT       = (1 << 0), 
    /* Distance between window's right edge and screen's right edge is constant */
    ANCHOR_X_RIGHT      = (1 << 1),
    /* Distance between window's horizontal center and the screen's horizontal center is constant */
    ANCHOR_X_CENTER     = (1 << 2),
    ANCHOR_Y_TOP        = (1 << 3),
    ANCHOR_Y_BOT        = (1 << 4),
    ANCHOR_Y_CENTER     = (1 << 5),
    ANCHOR_DEFAULT      = ANCHOR_X_LEFT | ANCHOR_Y_TOP,
    ANCHOR_X_MASK       = ANCHOR_X_LEFT | ANCHOR_X_CENTER | ANCHOR_X_RIGHT,
    ANCHOR_Y_MASK       = ANCHOR_Y_TOP | ANCHOR_Y_CENTER | ANCHOR_Y_BOT
};

bool               UI_Init(const char *basedir, SDL_Window *win);
void               UI_Shutdown(void);
void               UI_InputBegin(void);
void               UI_InputEnd(void);
void               UI_HandleEvent(SDL_Event *evt);
void               UI_DrawText(const char *text, struct rect rect, struct rgba rgba);
void               UI_DrawTextOutlined(const char *text, struct rect rect, struct rgba rgba, struct rgba outline,
                                       bool centred);
/* A label that is moved with its anchor, if it is given one, as it is shown,
 * as are the widgets of an anchored run
 */
void               UI_DrawTextAnchored(const char *text, struct rect rect, struct rgba rgba, struct rgba outline,
                                       bool centred, const struct ui_anchor *anchor);
vec2_t             UI_GetTextVres(void);
void               UI_LoadingScreenTick(void);

/* Returns a trimmed version of the virtual resolution when the aspect ratio of the window is 
 * different than the virtual resolution aspect ratio. The adjusted resolution has the same
 * aspect ratio as the window and has the largest possible dimensions such that it still 'fits'
 * into the original virtual resolution. */
vec2_t             UI_ArAdjustedVRes(vec2_t vres);
struct rect        UI_BoundsForAspectRatio(struct rect from_bounds, vec2_t from_res, 
                                           vec2_t to_res, int resize_mask);
/* Whether any of the rectangle lies on the screen of the given virtual resolution */
bool               UI_RectInVres(struct rect bounds, vec2_t vres);
struct nk_context *UI_GetContext(void);
/* The context the scripts' windows are drawn into */
struct nk_context *UI_GetScriptContext(void);
/* A frame of the scripts' windows. The main thread asks for one each frame
 * it wants them shown; the script thread draws it between Begin, which takes
 * the input that came in since the last one, and End, which turns what was
 * drawn into the list the main thread shows from then on.
 */
void               UI_ScriptFrameAsk(void);
bool               UI_ScriptFrameAsked(void);
void               UI_ScriptFrameBegin(void);
void               UI_ScriptFrameEnd(void);
/* An anchored run: the widgets drawn into the scripts' current window between
 * Begin and End were laid out by where the script saw the anchor, and each
 * frame they are shown they are moved by as much as it has moved on the screen
 * since. 'vres' is the window's. Begin fails with no window being drawn or
 * with a run already open.
 */
bool               UI_AnchorBegin(const struct ui_anchor *anchor, vec2_t vres);
void               UI_AnchorEnd(void);
bool               UI_AnchorOpen(void);
void               UI_ClearState(void);

/* The controls of a viewed replay: drawn by the engine in a context of
 * their own, which the window's input reaches while the viewed session is
 * run by its recording
 */
struct ui_view_state{
    bool        paused;
    bool        ended;
    bool        free_cam;
    bool        reveal;
    bool        diverged;
    int         speed;
    uint64_t    tick, total_ticks;
    uint32_t    ms, total_ms;
    uint64_t    diverged_tick;
    const char *why;
    /* The recorded pointer, as fractions of the screen */
    bool        cursor;
    float       cursor_x, cursor_y;
};

struct ui_view_actions{
    bool toggle_pause;
    bool toggle_view;
    bool toggle_fog;
    bool exit;
    /* The pace picked, or -1 */
    int  speed;
    bool hovered;
};

void               UI_ViewInputBegin(void);
void               UI_ViewHandleEvent(SDL_Event *evt);
void               UI_ViewInputEnd(void);
void               UI_ViewControls(const struct ui_view_state *state, struct ui_view_actions *out);

const char        *UI_GetActiveFont(void);
bool               UI_SetActiveFont(const char *name);
/* From the main thread: the font the scripts' windows are drawn in, and with
 * their next frame the engine's too
 */
void               UI_SetScriptFont(const char *name);

/* The dimensions of the image at 'texpath', relative to the base directory: read
 * from the file once, as styles naming images are set many times a frame */
bool               UI_ImageSize(const char *texpath, int *out_w, int *out_h);

#endif

