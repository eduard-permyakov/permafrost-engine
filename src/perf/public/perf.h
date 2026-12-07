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

#ifndef PERF_H
#define PERF_H

#include "mem.h"

#include <stdbool.h>
#include <stddef.h>
#include <SDL_thread.h>

/* PF_PERF_MARKERS keeps the markers in an NDEBUG build, for profiling it. */
#if !defined(NDEBUG) || defined(PF_PERF_MARKERS)

#define PERF_ENTER()            \
    do{                         \
        Perf_Push(__func__);    \
    }while(0)

#define PERF_RETURN(...)        \
    do{                         \
        Perf_Pop(NULL);         \
        return (__VA_ARGS__);   \
    }while(0)

#define PERF_RETURN_VOID()      \
    do{                         \
        Perf_Pop(NULL);         \
        return;                 \
    }while(0)

#define PERF_PUSH(name)         \
    Perf_Push(name)

#define PERF_POP()              \
    Perf_Pop(NULL)

#define PERF_POP_NAME(_ptr)     \
    Perf_Pop(_ptr)

#else

#define PERF_ENTER()
#define PERF_RETURN(...) do {return (__VA_ARGS__); } while(0)
#define PERF_RETURN_VOID(...) do { return; } while(0)
#define PERF_PUSH(name)
#define PERF_POP()
#define PERF_POP_NAME(_ptr)

#endif

/* The profiler keeps its own records in khash tables and vectors, so their
 * resize markers are dropped in perf.c, which defines PERF_INTERNAL: a push
 * that grows one would otherwise push again, without end.
 */
#ifdef PERF_INTERNAL
#define PERF_CONT_ENTER()
#define PERF_CONT_RETURN(...) do{ return (__VA_ARGS__); }while(0)
#else
#define PERF_CONT_ENTER()     PERF_ENTER()
#define PERF_CONT_RETURN(...) PERF_RETURN(__VA_ARGS__)
#endif

#define NFRAMES_LOGGED        (5)
#define PERF_GPU_STAT_COUNT   (6)
#define PERF_NAV_TICK_HISTORY (1024)
#define PERF_FRAME_HISTORY    (4096)

struct gpu_mem_accounting;

/* Curated memory snapshot mixing mimalloc internal counters with OS-level
 * accounting. The Vm* fields are populated only on Linux debug builds and
 * read as zero otherwise. 
 */
struct perf_mem_stats{
    int64_t  mi_malloc_normal_current;
    int64_t  mi_malloc_normal_total;
    int64_t  mi_pages_current;
    int64_t  mi_threads_current;
    uint64_t vm_rss_kb;
    uint64_t vm_size_kb;
};

/* GPU video memory counters (NVX_gpu_memory_info), in KB; zeroes if the
 * extension is unavailable. 
 */
struct vram_stats{
    int dedicated_kb;
    int total_available_kb;
    int current_available_kb;
    int eviction_count;
    int evicted_kb;
};

/* OpenGL pipeline-statistics counters (GL_ARB_pipeline_statistics_query) for a
 * single frame. All zero when the extension is unavailable or GPU tracing is
 * off.
 */
struct gpu_frame_stats{
    uint64_t verts_submitted;
    uint64_t prims_submitted;
    uint64_t vs_invocations;
    uint64_t clip_in_prims;
    uint64_t clip_out_prims;
    uint64_t frag_invocations;
};

/* Draw-list composition for one frame: how many of the camera-visible
 * entities were rendered as billboards, out of the total drawn, and how many
 * drew as meshes while their atlas re-baked for the camera's elevation.
 */
struct billboard_frame_stats{
    uint32_t nbillboard;
    uint32_t ntotal;
    uint32_t nstale;
    uint32_t noff_angle;
    uint32_t nunits;     /* camera-visible animated entities */
};


/* Per-tick navigation stats for the perf window. Times are in microseconds;
 * total_us is serial_us plus the summed CPU of the parallel phases. The phase
 * wall times include any scheduler quiesce gaps at frame boundaries.
 */
struct nav_tick_sample{
    uint32_t dur_us;        /* wall-time */
    uint32_t serial_us;     /* wall-time of the serial (non-parallelised) phases */
    uint32_t total_us;      /* serial_us + summed parallel-task CPU */
    uint32_t nwork;         /* entities processed this tick */
    uint32_t budget_us;     /* per-tick budget (1000/hz) */
    uint32_t tick;          /* monotonic tick sequence number */
    /* Nav fiber phases */
    uint32_t inval_us;      /* applying deferred field invalidations */
    uint32_t los_peek_us;   /* parallel LOS cache peek */
    uint32_t los_build_us;  /* serial LOS record loop + parallel chain flood/publish */
    uint32_t cpr_async_us;  /* parallel async field build + join */
    uint32_t cpr_serial_us; /* serial path-request loop */
    uint32_t dv_us;         /* parallel desired-velocity phase */
    uint32_t vel_us;        /* velocity (ClearPath) phase */
    uint32_t upd_us;        /* parallel state-update phase */
    /* Main-thread half of the tick */
    uint32_t main_us;       /* whole of move_do_tick */
    uint32_t consume_us;    /* applying the previous tick's results */
    uint32_t copy_gs_us;    /* releasing + copying the gamestate snapshot */
    uint32_t submit_us;     /* per-entity work submission loop */
    uint32_t map_update_us; /* synchronous navigation map update */
    uint32_t drain_us;      /* main-thread inline drain of an unfinished fiber */
    uint32_t pivot_us;      /* turning of combat-held still units */
    uint32_t cmds_us;       /* command-queue drain */
    uint32_t flock_us;      /* flock disband + arrival-field refresh */
    uint32_t snaps_us;      /* flock snapshot rebuild */
    /* Field-cache miss counters */
    uint32_t nlos_builds;   /* units whose LOS field was built this tick */
    uint32_t nreq_rebuilds; /* units whose path was serviced this tick */
    /* Field churn diagnostics (see struct nav_tick_diag) */
    uint32_t nenemy_built;
    uint32_t nzone_built;
    uint32_t nsurround_built;
    uint32_t ninval_enemy;
    uint32_t ninval_surround;
    uint32_t nsvc_sync;
    uint32_t nsvc_patch;
    uint32_t nastar;
    uint32_t nastar_memo;
    uint32_t npseek_built;
    /* Crowd-mechanism diagnostics (see struct move_work_out cp_flags) */
    uint32_t ncp_zero;       /* ClearPath solves that gave up -> (0,0) */
    uint32_t ncp_retry_ok;   /* solves that succeeded only after >= 1 retry */
    uint32_t ncp_stalled;    /* solves whose only answer was to stand still */
    uint32_t nseek_vdes0;    /* SEEK_ENEMIES units with a zero desired velocity */
    uint32_t nheading_gated; /* units whose translation was zeroed by the heading gate */
    /* Per-state entity populations at submit time */
    uint32_t nstate_moving;
    uint32_t nstate_arrived;
    uint32_t nstate_seek;
    uint32_t nstate_waiting;
    uint32_t nstate_turning;
    uint32_t period_us;      /* time between this task's submit and the previous one's */
    uint32_t fiber_frames;   /* frames from submit to completion */
    uint32_t nlate;          /* frames a due tick waited for the unfinished fiber */
    uint32_t nfield_tasks;
    uint32_t field_us_sum;
    uint32_t field_us_max;
    uint32_t field_wall_us;
    uint32_t nchain_tasks;
    uint32_t chain_us_sum;
    uint32_t chain_us_max;
    uint32_t chain_wall_us;
    uint32_t ncarried;
    uint32_t carry_join_us;  /* main-thread wait for carried floods before the copy */
    uint32_t astar_us;
    uint32_t los_record_us;  /* the LOS phase's serial record loop */
    uint32_t los_ensure_us;  /* of which inside M_NavEnsureDestLOS */
    uint32_t nlos_flagged;   /* units the peek flagged for a build */
    uint32_t req_prep_us;
    uint32_t inline_flood_us;
    uint32_t ninline_flood;
    uint32_t req_total_us;
    uint32_t nreq;
    uint32_t req_walk_us;
    uint64_t done_pc;        /* the counter reading at which the tick task finished */
};

struct perf_info{
    char threadname[64];
    size_t nentries;
    struct{
        const char *funcname; /* borrowed */
        uint64_t    pc_delta;
        double      ms_delta;
        int         parent_idx;
        /* Extra hardware performance counters for 
         * more in-depth insight. Available on Linux
         * builds. */
        float       hw_ipc;         /* Instructions per cycle */ 
        float       hw_br_miss;     /* Branch miss rate */
        float       hw_l1d_miss;    /* L1D miss rate */
        float       hw_llc_miss;    /* LLC miss rate */
    }entries[];
};

void     Perf_Push(const char *name);
void     Perf_Pop(const char **out);

void     Perf_PushGPU(const char *name, uint32_t cookie);
void     Perf_PopGPU(uint32_t cookie);

bool     Perf_IsRoot(void);
/* From a thread set to move on itself, at a point where the main thread waits
 * on it: its next frame's tree begins
 */
void     Perf_OwnTick(void);

/* Attribute hardware counter deltas (IPC, miss rates) to every probe scope.
 * Costs two read() syscalls per push/pop on every instrumented thread.
 */
void     Perf_SetHWCountersEnabled(bool enabled);

/* Per-nav-tick parallel-CPU accumulator. Thread-safe: the worker tasks add their
 * CPU time, the nav fiber resets it at tick start and reads it at the end.
 */
void     Perf_NavParallelReset(void);
void     Perf_NavParallelAddSince(uint64_t start_ticks);
uint32_t Perf_NavParallelGet(void);

/* Note that due to buffering of the frame timing data, the statistics
 * reported will be from NFRAMES_LOGGED ago. The reason for this is that
 * the GPU may be lagging a couple of frames behind the CPU. We want to get
 * far enough ahead so that the GPU is finished with the frame we're 
 * getting the statistics for. This way querying the GPU timestamps doesn't 
 * cause a CPU<->GPU synch, which would negatively impact performance.
 */

/* This returns an array of perf_info structs (one for each thread). They
 * must be 'free'd by the caller. 
 */
size_t   Perf_Report(size_t maxout, struct perf_info **out);
void     Perf_GetMemoryStats(struct perf_mem_stats *out);
void     Perf_GetVramStats(struct vram_stats *out);
void     Perf_GetGpuFrameStats(struct gpu_frame_stats *out);
void     Perf_RecordBillboardStats(const struct billboard_frame_stats *stats);
void     Perf_GetBillboardStats(struct billboard_frame_stats *out);
void     Perf_GetMemoryAccounting(struct mem_accounting *out);
void     Perf_GetGpuMemoryAccounting(struct gpu_mem_accounting *out);
uint32_t Perf_LastFrameMS(void);
uint32_t Perf_CurrFrameMS(void);
uint64_t Perf_FrameStartTicks(void);
uint64_t Perf_LastFrameAllocdBytes(void);

/* Navigation-task wall-time history (one sample per completed nav tick), feeding
 * the perf window's live graph. Recorded from the main thread at the nav-tick join.
 */
void     Perf_RecordNavTick(const struct nav_tick_sample *sample);
size_t   Perf_GetNavTickTimes(size_t maxout, struct nav_tick_sample *out);

/* The join slack log (pf.debug.log_perf_csv): each simulation tick's start, and
 * each async result's submit tick, consuming tick, the counter reading at which
 * its work was done and how long the consumer waited for it.
 */
void     Perf_RecordSimTick(uint64_t tick);
bool     Perf_JoinLogOn(void);
void     Perf_RecordJoin(const char *producer, uint64_t submit_tick, uint64_t join_tick,
                         uint64_t done_pc, uint64_t wait_ticks);

/* Frame duration history (one entry per frame). Deep enough that a script task
 * draining it at 1Hz cannot miss frames even when the scheduler is saturated.
 */
struct frame_time_sample{
    uint32_t seq;
    uint32_t ms;
};

size_t   Perf_GetFrameTimes(size_t maxout, struct frame_time_sample *out);

/* The following can only be called from the main thread, making sure that 
 * none of the other threads are touching the Perf_ API concurrently 
 */
bool     Perf_Init(void);
void     Perf_Shutdown(void);
bool     Perf_RegisterThread(SDL_threadID tid, const char *name);
/* For a thread that runs alongside the main thread's frame end: it moves on to
 * the next frame's tree itself, in Perf_OwnTick
 */
void     Perf_SetOwnTicks(SDL_threadID tid);
void     Perf_BeginTick(void);
void     Perf_FinishTick(void);

#endif

