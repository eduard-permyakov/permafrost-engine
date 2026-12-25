/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2017-2023 Eduard Permyakov 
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

#ifndef SCRIPT_H
#define SCRIPT_H

#include "../../scene.h"
#include "../../lib/public/pf_math.h"

#include <stdio.h>
#include <stdbool.h>
#include <SDL.h> /* for SDL_RWops */

/* 'Handle' type to let the rest of the engine hold on to scripting objects 
 * without needing to include Python.h */
typedef void *script_opaque_t;

enum eventtype;
struct nk_context;
struct future;

/*###########################################################################*/
/* SCRIPT GENERAL                                                            */
/*###########################################################################*/

bool            S_Init(const char *progname, const char *base_path, struct nk_context *ctx);
void            S_Shutdown(void);
bool            S_RunFile(const char *path, int argc, char **argv);
void            S_RunFileAsync(const char *path, int argc, char **argv, struct future *result);
bool            S_GetFilePath(char *out, size_t maxout);
void            S_ShowLastError(void);

void            S_RunEventHandler(script_opaque_t callable, script_opaque_t user_arg, 
                                  void *event_arg);

/* An event's argument as plain data, made where the event is dispatched, so
 * that it outlives the pointers it was made from and can reach the script
 * thread. A script event's argument is the script object itself. */
struct script_event_arg{
    int              source;
    script_opaque_t  obj;
    bool             present;
    int64_t          i[5];
    float            f[2];
    char            *str;
    int              argc;
    char           **argv;
};

void            S_EventArgEncode(int event, int source, void *arg, struct script_event_arg *out);
void            S_EventArgRelease(struct script_event_arg *arg);
/* A copy on the heap that owns its own strings, for a waiting task */
struct script_event_arg *S_EventArgCopy(const struct script_event_arg *arg);
/* Releases and frees one made on the heap, for a waiting task */
void            S_EventArgFree(void *arg);

void            S_Retain(script_opaque_t obj);
/* Decrement reference count for Python objects. 
 * No-op in the case of a NULL-pointer passed in */
void            S_Release(script_opaque_t obj);
script_opaque_t S_WrapEngineEventArg(int eventnum, const struct script_event_arg *arg);
/* Returns 'arg' if this is not a weakref object. Otherwise, return a borrowed
 * reference extracted from the weakref. */
script_opaque_t S_UnwrapIfWeakref(script_opaque_t arg);
bool            S_WeakrefDied(script_opaque_t arg);
bool            S_ObjectsEqual(script_opaque_t a, script_opaque_t b);
/* This value is not persistent accross sessions - careful */
uint64_t        S_ScriptTypeID(uint32_t uid);
int             S_FormationPriority(uint32_t uid);

void            S_ClearState(void);
bool            S_SaveState(SDL_RWops *stream);
bool            S_LoadState(SDL_RWops *stream);

void            S_Task_MaybeExit(void);
void            S_Task_MaybeEnter(void);

/*###########################################################################*/
/* SCRIPT UI                                                                 */
/*###########################################################################*/

bool            S_UI_MouseOverWindow(int mouse_x, int mouse_y);
bool            S_UI_MouseOverObscuringWindow(int mouse_x, int mouse_y);
/* Called once a frame by the main thread: the scripts' windows are drawn */
void            S_UI_Frame(void);
/* Set while a journal of the input is kept: the windows are drawn between two
 * fixed points of the main thread's frame, S_UI_Frame and S_Thread_JoinFrame
 */
void            S_UI_SetFrameSync(bool on);
void            S_UpdateErrorWindow(void);
bool            S_ErrorShown(void);
/* On the script thread, when the main thread has asked for a frame */
void            S_UI_FramePump(void);
void            S_UI_StartFrameTask(void);
/* From code a view task reached that needs the world: the rest of the task's
 * slice runs in the main thread's next world window. Does nothing elsewhere.
 */
int             S_View_RequireWorld(void);
/* Wakes the script thread for work it does alongside the main thread, without
 * waiting for it: a frame of the scripts' windows, or the frame's events
 */
enum{
    S_POKE_UI     = (1 << 0),
    S_POKE_EVENTS = (1 << 1),
};
void            S_Thread_Poke(int what);
void            S_EventsPump(void);
/* The frame of the scripts' windows is drawn alongside the main thread from
 * here, up to the join or the main thread's next call to the script thread
 */
void            S_Thread_BeginFrame(void);
void            S_Thread_JoinFrame(void);
/* Called by the main thread where a script may run: a view slice that waits
 * for the world is finished now, so that the slices behind it need not wait
 * for the main thread's next call
 */
void            S_Thread_ServeParked(void);
/* Set by the main thread around the simulation's ticks: no view slice runs
 * meanwhile, and one under way or parked finishes first
 */
void            S_Thread_HoldViews(bool on);
/* Called by the main thread before each tick of the simulation: the view
 * slices still due on the last tick's view run now, with the world, and none
 * starts until the views are let go
 */
void            S_Thread_JoinViews(void);
/* Once a frame, on the script thread with the world: the sleeping tasks'
 * clocks and the interpreter's memory figures
 */
void            S_FrameUpkeep(void);
/* Python's collector runs only here: at a tick's end, or once a frame while
 * the simulation does not tick, never inside a task's slice
 */
void            S_CollectGarbageDue(void);
/* While the simulation ticks: a collection every so many of its ticks */
void            S_CollectGarbageOnTick(uint64_t tick);
/* A full collection, where a session is saved and loaded, so both leave the collector as they found it */
void            S_CollectGarbage(void);
/* Hashes the script event handlers and the tasks for the determinism checks */
uint64_t        S_DetHash(const char *dump);
/* Tells Python which stack it runs on: by it Python stops a runaway recursion and, near
 * the end, puts off freeing objects. NULL for the script thread's own
 */
void            S_SetStackBounds(void *base, size_t size);
/* From C code a script task called: ends the task's slice where it stands */
void            S_Task_YieldSlice(void);
/* Functions entered and loops gone round in the script tasks' slices, from the start: a measure of their work that is the same in every run */
uint64_t        S_Task_Work(void);
/* Whether the running script task was told to end */
bool            S_Task_Ending(void);
bool            S_UI_TextEditHasFocus(void);

/*###########################################################################*/
/* SCRIPT ENTITY                                                             */
/*###########################################################################*/

script_opaque_t S_Entity_ObjFromAtts(const char *path, const char *name,
                                     const khash_t(attr) *attr_table, 
                                     const vec_attr_t *construct_args);
bool            S_Entity_UIDForObj(script_opaque_t, uint32_t *out);
script_opaque_t S_Entity_ObjForUID(uint32_t uid);
uint64_t        S_Entity_TypeID(script_opaque_t obj);

/*###########################################################################*/
/* SCRIPT REGION                                                             */
/*###########################################################################*/

void            S_Region_NotifyContentsChanged(const char *name);
void            S_Region_NotifyContentsChangedAll(const char **names, size_t nnames);
script_opaque_t S_Region_ObjFromAtts(const char *name, int type, vec2_t pos, 
                                     float radius, float xlen, float zlen);

/*###########################################################################*/
/* SCRIPT CAMERA                                                             */
/*###########################################################################*/

script_opaque_t S_Camera_ObjFromAtts(const char *name, vec3_t pos, 
                                     float pitch, float yaw);

/*###########################################################################*/
/* SCRIPT TASK                                                               */
/*###########################################################################*/

void            S_Task_KillAll(void);

/* Measurement only: tells the Python profiler which frame stage is running */
void S_ProfSetStage(int stage);

/*###########################################################################*/
/* SCRIPT THREAD                                                             */
/*###########################################################################*/

/* Python runs on its own thread only. The main thread hands it work as
 * synchronous calls; whichever of the two runs owns the game world.
 */
bool            S_Thread_Start(void);
void            S_Thread_Stop(void);
bool            S_Thread_Running(void);
bool            S_Thread_OnScript(void);
/* Whether the calling thread runs what the simulation's ticks decide on the
 * script thread's behalf: the script thread's tick-bound work, or a call it
 * made to the main thread from there
 */
bool            S_Thread_InTickBound(void);
/* Runs 'fn' on the script thread and waits for it. Called on the script
 * thread, it runs 'fn' directly. */
void            S_Thread_Call(void (*fn)(void *arg), void *arg);
/* The same, for a lookup made from inside engine code: no script task is
 * resumed around it
 */
void            S_Thread_Query(void (*fn)(void *arg), void *arg);
/* Once a frame, on the script thread with the world: what the view tasks
 * polled and still ask for is read again
 */
void            S_View_PollRefresh(void);
/* Runs 'fn' on the main thread and waits for it: for what only the main
 * thread may do, such as changes to the window or the cursor */
void            S_Thread_CallMain(void (*fn)(void *arg), void *arg);

#endif

