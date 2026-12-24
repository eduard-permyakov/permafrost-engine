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


#ifndef INPUT_H
#define INPUT_H

#include <SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* Everything the frames take from outside the engine: the window's events and
 * polled state, the real clock as the frame side sees it, the schedule of the
 * simulation's ticks, and what scripts read from the machine. Passed through
 * while idle; written to a journal while recording, and taken from one while
 * replaying, so that a replay runs every frame of the recording again.
 */

enum input_ext{
    INPUT_EXT_CLIPBOARD,
    INPUT_EXT_TIME_STR,
    INPUT_EXT_DIR_LIST,
    INPUT_EXT_FB_LIST,
    INPUT_EXT_FB_PLACES,
    INPUT_EXT_REPLAY_SAVE,
    INPUT_EXT_OUTPUT_PATH,
};

bool        Input_Init(SDL_Window *window, const char *script);
void        Input_Shutdown(void);
/* A journal covers the frames from the engine's entry into the running state
 * to its next session change or the end of the run
 */
void        Input_SegmentBegin(void);
void        Input_SegmentEnd(bool quit);
/* From the session's task: how the session the next segment covers came to
 * be. A script run fresh, a save loaded, the same session going on (after a
 * save, or a change that failed), or anything else. With 'new_game' it is no
 * part of the game being recorded, and a recording of its own begins with it.
 */
enum input_start{
    INPUT_START_SCRIPT = 1,
    INPUT_START_SAVE,
    INPUT_START_SAME,
    INPUT_START_OTHER,
};
void        Input_NoteSessionStart(enum input_start kind, const char *path, int argc, char **argv, bool new_game);
/* Where a session is saved to: a viewed replay's saves are thrown away */
void        Input_SessionSavePath(const char *path, char *out, size_t maxout);

void        Input_FrameBegin(void);
void        Input_FrameEnd(void);
bool        Input_PollEvent(SDL_Event *out);
/* The frame's ticks and the fraction of the next one: noted, or replaced by
 * the recorded ones
 */
int         Input_FrameSchedule(int nticks, float *inout_fraction);

bool        Input_Journalling(void);
/* The frame index a replayed segment runs from, for the frame counter */
bool        Input_ReplayFrameIdx(unsigned long *out);

uint32_t    Input_GetMouseState(int *x, int *y);
const Uint8 *Input_GetKeyboardState(int *numkeys);
void        Input_DrawableSize(int *out_w, int *out_h);
void        Input_DesktopDisplayMode(SDL_DisplayMode *out);
/* The frame side's clocks: constant within a frame while journalling. The
 * ticks go on from the last value given when the journal begins or ends
 */
uint32_t    Input_Ticks(void);
uint32_t    Input_LastFrameMS(void);
/* A draw from the frame side's own stream, seeded per segment while journalling */
uint32_t    Input_UIRand(void);
uint32_t    Input_UIRandMax(void);
/* A value read from the machine: the live one, noted, or the recorded one.
 * The returned string lives until the next call.
 */
const char *Input_External(enum input_ext kind, const char *live);

/* A replay is kept of every session started from a script or a save, when
 * pf.game.replay_recording is set: one file that a viewer can play on its own.
 * It goes on through the sessions of a game, which is the one pushed from the
 * stack's root and those that replace it or are pushed and popped above it. A
 * saved session carries the replay up to it, and the replay of the loaded one
 * goes on from there.
 */
bool        Input_Recording(void);
/* Puts the replay kept so far at the end of the session being saved */
bool        Input_AppendReplay(SDL_RWops *stream);
/* Copies the replay kept so far, up to the last frame, to 'path' */
bool        Input_SaveReplay(const char *path, char *err, size_t errlen);

struct input_replay_info{
    char     engine[64];
    char     script[512];
    bool     from_save;
    uint64_t frames;
    uint64_t ticks;
    uint32_t duration_ms;
    int      width, height;
};
/* Reads a replay through without playing it. False with 'err' when it cannot
 * be played here; what may make it play differently is listed in 'warn', a
 * line each.
 */
bool        Input_ReplayCheck(const char *path, struct input_replay_info *out, char *err, size_t errlen,
                              char *warn, size_t warnlen);
/* Asks for the session the replay starts with and plays it there for viewing:
 * the window's input reaches the viewer's controls alone. The session it was
 * asked from comes back when the viewing is left, or when it cannot start.
 * 'speed' is 1, 2 or 4, or 0 for as fast as it can.
 */
enum input_view_end{
    /* The world stands still until the viewer leaves */
    INPUT_VIEW_END_STAY,
    /* The session the viewing was asked from comes back by itself */
    INPUT_VIEW_END_RETURN,
    /* The session viewed goes on with live input, in place of the one that asked */
    INPUT_VIEW_END_CONTINUE,
};
bool        Input_ReplayStart(const char *path, float speed, enum input_view_end at_end,
                              char *err, size_t errlen);
/* How the last viewing went. False when there was none, and in a session that
 * is itself recorded or replayed.
 */
struct input_replay_result{
    char     path[512];
    char     why[128];
    bool     finished;
    uint64_t frames, total_frames;
    uint64_t ticks, total_ticks;
    uint64_t checkpoints, checkpoints_diverged;
    uint64_t diverged_tick;
    uint64_t frame_hashes, frame_hashes_diverged;
};
bool        Input_ReplayResult(struct input_replay_result *out);
void        Input_ViewStartFailed(void);
bool        Input_Viewing(void);
/* False for a change of session the viewed scripts ask for that leaves the
 * game recorded, 'depth' being that of the session stack after it: the
 * viewing ends there with the world left standing
 */
bool        Input_ViewAllowsRequest(int depth, bool new_game);
/* The frame takes nothing from the journal: only the picture is made again */
bool        Input_ViewStill(void);
/* The frame is run and not drawn, to catch up with the pace asked */
bool        Input_ViewSkipsRender(void);
/* The viewed session's own windows are left out of the picture, but for its HUD */
bool        Input_ViewHidesUI(void);
/* The window was asked to close while viewing */
bool        Input_ViewQuit(void);
void        Input_ViewEnd(const char *why);

#endif
