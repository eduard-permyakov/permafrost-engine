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

#ifndef SCHED_H
#define SCHED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <assert.h>


#define NULL_TID (0)
#define NULL_RESULT (struct result){0}

#define ASSERT_IN_CTX(tid) \
    assert(Sched_ActiveTID() == (tid))

enum{
    RESULT_FLOAT,
    RESULT_INT,
    RESULT_BOOL,
    RESULT_PTR,
};

/* Careful changing the size of this. It is assumed to be (64-128] bits 
 * s.t. it's returned via registers.
 */
struct result{
    uint64_t type;
    union{
        float    as_float;
        uint64_t as_int;
        bool     as_bool;
        void    *as_ptr;
    }val;
};

enum comp_status{
    FUTURE_INCOMPLETE = 0,
    FUTURE_COMPLETE   = 1
};

struct future{
    struct result res;
    int           status;
    uintptr_t     waiter;   /* the joins blocked on it */
};

enum{
    TASK_MAIN_THREAD_PINNED = (1 << 0),
    TASK_DETACHED           = (1 << 1),
    TASK_BIG_STACK          = (1 << 2),
    TASK_RUN_DURING_PAUSE   = (1 << 3),
    TASK_SCRIPT             = (1 << 4),
    /* Runs on the main thread at least once in every scheduler tick, even
     * past the frame's deadline: for light, latency-sensitive work only */
    TASK_REALTIME           = (1 << 5),
    /* A script task the script thread runs alongside the main thread, on the
     * state the main thread published. A slice runs to its yield; one that
     * needs the live world finishes in the main thread's next window, before
     * any other script code
     */
    TASK_VIEW               = (1 << 6),
    /* A view task that only shows what it reads: it may read a view that
     * script code has written past since it was published
     */
    TASK_VIEW_STALE_OK      = (1 << 7),
    /* A script task that only shows things: it always runs with the frame's
     * script work, never in the simulation's tick windows
     */
    TASK_FRAME              = (1 << 8),
    /* The script task that loads or saves a session, or runs its script: while
     * the engine loads, the simulation's other script tasks wait for its first
     * tick
     */
    TASK_LOADER             = (1 << 9)
};

typedef struct result (*task_func_t)(void *);

/* The following may only be called from any context */

bool     Sched_FutureIsReady(const struct future *future);
void     Sched_TryYield(void);

/* The following may only be called from main thread context */

bool     Sched_Init(void);
void     Sched_Shutdown(void);
/* Called on the script thread: it runs the TASK_SCRIPT tasks, and serves the
 * main thread's tasks while the main thread waits on it */
void     Sched_RegisterScriptThread(void);
void     Sched_HandleEvent(int event, void *arg, int event_source, bool immediate);
/* The script thread's part: the script tasks waiting on the event. 'arg' is
 * the event's argument as a script sees it: encoded, or the script object */
void     Sched_HandleScriptEvent(int event, void *arg, int event_source, bool immediate);
/* The same for an event raised at a time the frames decided: the tasks it
 * wakes run with the frame's script work
 */
void     Sched_HandleFrameScriptEvent(int event, void *arg, int event_source);
/* On the script thread, in a tick of the simulation: its script tasks' turn */
void     Sched_ScriptTickWindow(uint64_t tick);
/* The tick of the simulation a sleep of 'ms' begun now ends in, the place a
 * sleep begun now takes among those due on one tick, and a script task's
 * sleep until a tick in its place
 */
uint64_t Sched_ScriptWakeTick(int ms);
uint64_t Sched_ScriptSleepOrder(void);
void     Sched_ScriptSleepUntil(uint64_t wake_tick, uint64_t order);
/* Whether the simulation's script work runs in its ticks: while the game
 * runs, and not while it is paused or a session loads
 */
bool     Sched_ScriptTasksTick(void);
/* Whether the running task is a script task of the frame's, as one that
 * shows something is: its class is set when it is made and never changes
 * but to the frame's, by Sched_MakeFrameClass
 */
bool     Sched_InFrameTask(void);
/* The same, or one of the engine's own view tasks that hand on the frame's work */
bool     Sched_InFrameWork(void);
/* Makes a script task the frame's for good, from its next wake */
void     Sched_MakeFrameClass(uint32_t tid);
/* The order-sensitive hash of every tick window's slices, a det module */
uint64_t Sched_DetHashWindows(const char *dump);
/* The script tasks the frame woke, by name and state, for comparing two runs */
uint64_t Sched_FrameTaskHash(void);
/* How the frame's task loop is cut: by the clock, or by counts while a journal
 * of the input is kept; an unpaced one does not wait out the frame's budget
 */
enum sched_frame_mode{
    SCHED_FRAME_TIMED,
    SCHED_FRAME_COUNTED,
    SCHED_FRAME_COUNTED_UNPACED,
};
void     Sched_SetFrameMode(enum sched_frame_mode mode);
/* Called on the script thread between its calls: runs one slice of a view
 * task, alongside the main thread or, with 'join', in the join before a tick.
 * Returns false when none is ready. */
bool     Sched_RunViewSlice(bool fresh, bool join);
bool     Sched_InViewSlice(void);
/* Whether a view task is ready or runs, and so a view of the world is wanted */
bool     Sched_ViewBacklog(void);
/* Whether a view slice waits for the world */
bool     Sched_HasParked(void);
/* From a view task that reached the world: the rest of its slice runs in the
 * next world window, before any other script code
 */
void     Sched_ViewPark(void);
/* Called on the script thread: runs the frame of the scripts' windows, where
 * it is ready, until it is drawn or parks
 */
void     Sched_RunFrameSlices(void);
/* Called on the script thread as a world window opens: runs the parked view
 * task's slice to its end
 */
void     Sched_RunParked(void);
/* Called on the script thread before a tick of the simulation: runs with the
 * world the view tasks' slices still due on the last tick's view
 */
void     Sched_JoinViews(void);
/* Whether the script thread runs what the simulation's ticks decide: a tick
 * window, a view slice or the join of the views
 */
bool     Sched_InTickBoundScript(void);
/* While the simulation ticks, the tick whose view the view tasks' slices read */
uint64_t Sched_ViewTick(void);
/* Whether the script tasks are being ended, as at a session's end */
bool     Sched_ScriptTasksEnding(void);
void     Sched_StartBackgroundTasks(void);
void     Sched_Tick(void);
/* Park the workers at their next yield point; the frame's buffers may be
 * swapped once this returns. */
void     Sched_QuiesceWorkers(void);
/* Where the last Sched_Tick spent its time: running main-thread tasks, waiting
 * for the workers to finish their slices at the end of the frame, and running
 * the realtime tasks.
 */
void     Sched_LastTickTimes(uint64_t *out_task_us, uint64_t *out_quiesce_us,
                             uint64_t *out_rt_us);
uint32_t Sched_Create(int prio, task_func_t code, void *arg, const char *name,
                     struct future *result, int flags);
uint32_t Sched_CreateBlocking(int prio, task_func_t code, void *arg, const char *name,
                              struct future *result, int flags);
bool     Sched_RunSync(uint32_t tid);
void     Sched_AwaitAll(const uint32_t *tids, const struct future *futures, size_t n);
/* From outside any task: waits for a task's future, running meanwhile the task
 * if no thread holds it, the open ParallelFor ranges and the tasks queued for
 * any thread, so that a wait costs no more than the work left. Script tasks
 * are left to their thread. False when the task waits on an event instead.
 */
bool     Sched_AwaitHelping(uint32_t tid, const struct future *future);

/* Run fn over every index in [0, nitems) on the worker pool, the calling
 * thread claiming chunk-sized ranges alongside the workers. Returns once every
 * range has completed. A single batch may be in flight engine-wide, and the
 * range function must not call back into any Task_* or Sched_* API.
 */
void     Sched_ParallelFor(void (*fn)(int begin, int end, void *arg), void *arg,
                           size_t nitems, size_t chunk);
void     Sched_ClearState(void);
/* What the tick windows carry from one to the next and a session saves */
struct sched_window_state{
    uint64_t backlog_ticks;
    uint32_t births;
    uint64_t window_chain;
};
struct sched_window_state Sched_GetWindowState(void);
/* For a loaded session, after Sched_ClearState */
void     Sched_SetWindowState(struct sched_window_state state);
/* A script task's place among those the simulation made, which a session saves */
uint32_t Sched_Birth(uint32_t tid);
void     Sched_SetBirth(uint32_t tid, uint32_t birth);
void     Sched_Flush(void);
bool     Sched_HasBlocked(void);
bool     Sched_IsReady(uint32_t tid);
bool     Sched_IsEventBlocked(uint32_t tid);
bool     Sched_TryCancel(uint32_t tid);
bool     Sched_AbortScriptBlocked(uint32_t tid);

/* The following may only be called from task context 
 * (i.e. from the body of a task function) */

enum reqtype{
    SCHED_REQ_CREATE,
    SCHED_REQ_MY_TID,
    SCHED_REQ_MY_PARENT_TID,
    SCHED_REQ_YIELD,
    SCHED_REQ_SEND,
    SCHED_REQ_RECEIVE,
    SCHED_REQ_REPLY,
    SCHED_REQ_AWAIT_EVENT,
    SCHED_REQ_SET_DESTRUCTOR,
    SCHED_REQ_WAIT,
    SCHED_REQ_RESCHED_ON_MAIN,
    SCHED_REQ_SLEEP,
    _SCHED_REQ_COUNT,
};

struct request{
    enum reqtype type;
    uint64_t     argv[6];
};

uint64_t Sched_Request(struct request req);
uint32_t Sched_ActiveTID(void);
bool     Sched_UsingBigStack(void);
/* The lowest address of the running task's stack, or NULL outside of the tasks */
void    *Sched_ActiveStack(size_t *out_size);

#endif

