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

#define MEM_FILE_SYS MEM_SYS_MAIN
#define MEM_FILE_SUB 0

#include "main.h"
#include "asset/public/asset_load.h"
#include "asset/public/asset_cache.h"
#include "config.h"
#include "ui/public/cursor.h"
#include "render/public/render.h"
#include "render/public/render_ctrl.h"
#include "lib/public/pf_outfile.h"
#include "lib/public/stb_image.h"
#include "lib/public/vec.h"
#include "lib/public/pf_string.h"
#include "lib/public/lockfree.h"
#include "lib/public/noise.h"
#include "perf/public/mem.h"
#include "script/public/script.h"
#include "game/public/game.h"
#include "nav/public/nav.h"
#include "audio/public/audio.h"
#include "phys/public/phys.h"
#include "anim/public/anim.h"
#include "event/public/event.h"
#include "ui/public/ui.h"
#include "lib/public/pf_math.h"
#include "settings.h"
#include "session.h"
#include "input.h"
#include "perf/public/perf.h"
#include "perf/public/watchdog.h"
#include "sched/public/sched.h"
#include "sprite.h"
#include "ui/public/loading_screen.h"

#include <stdbool.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>

#if defined(_WIN32)
#include "lib/public/windows.h"
#endif

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_MAIN, 0)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_MAIN, 0)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_MAIN, 0)

#define EVENT_VEC_SIZE (32768)


/* In the WAITING state the engine only pumps events and re-draws the window,
 * giving all the remaining cycles to the scheduler. The purpose of this state 
 * is to allow the engine to remain responsive (i.e. the latency of handling 
 * window events or redrawing the window is bounded) while performing some 
 * long-running work within a task context.
 */
enum engine_state{
    ENGINE_STATE_RUNNING,
    /* Running a session from a replay: the frames are the recorded ones, and the
     * player's input reaches the viewer's controls alone. */
    ENGINE_STATE_VIEWING,
    ENGINE_STATE_WAITING,
    /* A transient state for making sure there is no more work to be done 
     * by the rendering thread. */
    ENGINE_STATE_RESUMING,
};

enum flush_state{
    FLUSH_NONE,
    FLUSH_ASKED,
    FLUSH_RUNNING,
};

VEC_TYPE(event, SDL_Event)
VEC_IMPL(static inline, event, SDL_Event)

/* The points through a running frame at which its profiling report is timed. */
enum frame_stamp{
    FT_BEGIN,
    FT_EVENTS,
    FT_EVENTS_DONE,
    FT_UPDATE_DONE,
    FT_RENDER_DONE,
    FT_SCHED_DONE,
    FT_RENDER_WAIT_DONE,
    FT_SWAP_DONE,
    NFRAME_STAMPS
};

/*****************************************************************************/
/* GLOBAL VARIABLES                                                          */
/*****************************************************************************/

const char                      *g_basepath; /* write-once - path of the base directory */
unsigned long                    g_frame_idx = 0;

SDL_threadID                     g_main_thread_id;   /* write-once */
SDL_threadID                     g_render_thread_id; /* write-once */
SDL_threadID                     g_world_owner_id;

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static SDL_Window               *s_window;

static enum engine_state         s_state = ENGINE_STATE_RUNNING;
static struct future             s_request_done;
static unsigned long             s_resume_tick;

/* Flag to perform a single step of the simulation while the game is paused. 
 * Cleared at after performing the step. 
 */
static bool                      s_step_frame = false;
static bool                      s_prev_drawn = true;
static bool                      s_image_drawn = true;
static bool                      s_quit = false; 
static bool                      s_shutting_down = false;
static int                       s_exit_status = EXIT_SUCCESS;
/* A loading task's queued render commands: to be handed to the render thread, then being run by it */
static int                       s_flush = FLUSH_NONE;     /* atomic */
static vec_event_t               s_prev_tick_events;

static SDL_Thread               *s_render_thread;
/* The render thread was handed work that is not yet waited for */
static bool                      s_render_started = false;
static struct render_sync_state  s_rstate;

static Uint64                    s_frame_stamps[NFRAME_STAMPS];

static int                       s_argc;
static char                    **s_argv;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

/* The ticks the frame runs: the clock's, or a replay's of the input */
static int frame_ticks(void)
{
    int due = G_ClockTicksDue();
    float fraction = G_SimTickFraction();
    int ret = Input_FrameSchedule(due, &fraction);
    G_SetSimTickFraction(fraction);
    return ret;
}

/* A viewed replay's own quit ends the viewing, not the engine */
static void session_quit(void)
{
    if(Input_Viewing()) {
        Input_ViewEnd("The recording quit here.");
    }else{
        s_quit = true;
    }
}

static void process_sdl_events(void)
{
    PERF_ENTER();
    UI_InputBegin();
    vec_event_reset(&s_prev_tick_events);

    SDL_Event event;
    while(Input_PollEvent(&event)) {

        if(vec_size(&s_prev_tick_events) == EVENT_VEC_SIZE)
            break;

        UI_HandleEvent(&event);
        vec_event_push(&s_prev_tick_events, event);

        switch(event.type) {

        case SDL_KEYDOWN:
            if(event.key.keysym.sym == SDLK_q && (event.key.keysym.mod & KMOD_LALT)) {
                session_quit();
            }
            break;

        default: 
            break;
        }
    }

    if(s_state != ENGINE_STATE_WAITING) {
        for(int i = 0; i < vec_size(&s_prev_tick_events); i++) {
            const SDL_Event *event = &vec_AT(&s_prev_tick_events, i);
            E_Global_Notify(event->type, (void*)event, ES_ENGINE);
        }
    }

    UI_InputEnd();
    PERF_RETURN_VOID();
}

static void clear_sdl_events(void)
{
    SDL_PumpEvents();
    /* Always check for 'quit' events */
    int nevents;
    SDL_Event event;
    do{
        nevents = SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_KEYDOWN, SDL_KEYDOWN);
        if(nevents) {
            if(event.key.keysym.sym == SDLK_q && (event.key.keysym.mod & KMOD_LALT)) {
                s_quit = true; 
            }
        }
    }while(nevents > 0);
    /* The window closed, or the process told to end */
    if(SDL_HasEvent(SDL_QUIT)) {
        s_quit = true;
    }
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
}

static void on_user_quit(void *user, void *event)
{
    session_quit();
}

static bool rstate_init(struct render_sync_state *rstate)
{
    rstate->start = false;

    rstate->sq_lock = SDL_CreateMutex();
    if(!rstate->sq_lock)
        goto fail_sq_lock;
        
    rstate->sq_cond = SDL_CreateCond();
    if(!rstate->sq_cond)
        goto fail_sq_cond;

    rstate->status = RSTAT_NONE;

    rstate->done_lock = SDL_CreateMutex();
    if(!rstate->done_lock)
        goto fail_done_lock;

    rstate->done_cond = SDL_CreateCond();
    if(!rstate->done_cond)
        goto fail_done_cond;

    rstate->swap_buffers = false;
    rstate->no_yield = false;
    return true;

fail_done_cond:
    SDL_DestroyMutex(rstate->done_lock);
fail_done_lock:
    SDL_DestroyCond(rstate->sq_cond);
fail_sq_cond:
    SDL_DestroyMutex(rstate->sq_lock);
fail_sq_lock:
    return false;
}

static void rstate_destroy(struct render_sync_state *rstate)
{
    SDL_DestroyCond(rstate->done_cond);
    SDL_DestroyMutex(rstate->done_lock);
    SDL_DestroyCond(rstate->sq_cond);
    SDL_DestroyMutex(rstate->sq_lock);
}

static int render_thread_quit(void)
{
    SDL_LockMutex(s_rstate.sq_lock);
    s_rstate.quit = true;
    SDL_CondSignal(s_rstate.sq_cond);
    SDL_UnlockMutex(s_rstate.sq_lock);

    int ret;
    SDL_WaitThread(s_render_thread, &ret);
    return ret;
}

static void render_thread_start_work(void)
{
    s_render_started = true;

    SDL_LockMutex(s_rstate.done_lock);
    s_rstate.status = RSTAT_NONE;
    SDL_UnlockMutex(s_rstate.done_lock);

    SDL_LockMutex(s_rstate.sq_lock);
    s_rstate.start = true;
    SDL_CondSignal(s_rstate.sq_cond);
    SDL_UnlockMutex(s_rstate.sq_lock);
}

enum render_status render_thread_wait_done(void)
{
    PERF_ENTER();
    enum render_status ret;

    SDL_LockMutex(s_rstate.done_lock);
    while(s_rstate.status == RSTAT_NONE) {
        SDL_CondWait(s_rstate.done_cond, s_rstate.done_lock);
    }
    ret = s_rstate.status;
    s_rstate.status = RSTAT_NONE;
    SDL_UnlockMutex(s_rstate.done_lock);
    s_render_started = false;

    PERF_RETURN(ret);
}

static void render_maybe_enable(void)
{
    /* Simulate a single frame after a session change without rendering 
     * it - this gives us a chance to handle this event without anyone 
     * noticing. */
    if(((uint64_t)g_frame_idx) - s_resume_tick <= 1)
        return;
    s_rstate.swap_buffers = true;
}

static void fs_on_key_press(void *user, void *event)
{
    SDL_KeyboardEvent *key = &((SDL_Event*)event)->key;
    if(key->keysym.scancode != CONFIG_FRAME_STEP_HOTKEY)
        return;
    s_step_frame = true;
}

static bool frame_step_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_BOOL);
}

static void frame_step_commit(const struct sval *new_val)
{
    if(new_val->as_bool) {
        E_Global_Register(SDL_KEYDOWN, fs_on_key_press, NULL, 
            G_PAUSED_FULL | G_PAUSED_UI_RUNNING);
    }else{
        E_Global_Unregister(SDL_KEYDOWN, fs_on_key_press); 
    }
}

static void engine_create_settings(void)
{
    ss_e status = Settings_Create((struct setting){
        .name = "pf.debug.paused_frame_step_enabled",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = false 
        },
        .prio = 0,
        .validate = frame_step_validate,
        .commit = frame_step_commit,
    });
    assert(status == SS_OKAY);
}

static void engine_set_icon(void)
{
    char iconpath[512];
    if(!Engine_GetArg("appicon", sizeof(iconpath), iconpath))
        return;

    char fullpath[512];
    pf_snprintf(fullpath, sizeof(fullpath), "%s/%s", g_basepath, iconpath);

    int width, height, orig_format;
    unsigned char *image = stbi_load(fullpath, &width, &height, 
        &orig_format, STBI_rgb_alpha);

    if(!image) {
        fprintf(stderr, "Failed to load client icon image: %s\n", fullpath);
        return;
    }

    SDL_Surface *surface = SDL_CreateRGBSurfaceWithFormat(0, width, height, 32, SDL_PIXELFORMAT_RGBA32);
    if(!surface) {
        fprintf(stderr, "Failed to create surface from client icon image: %s\n", fullpath);
        goto fail_surface;
    }

    memcpy(surface->pixels, image, width * height * 4);
    SDL_SetWindowIcon(s_window, surface);
    SDL_FreeSurface(surface);
fail_surface:
    PF_FREE(image);
}

static bool frame_prof_enabled(void)
{
    struct sval setting;
    return (Settings_Get("pf.debug.log_perf_csv", &setting) == SS_OKAY)
        && setting.as_bool;
}

static void frame_stamp(enum frame_stamp stamp)
{
    /* The Python profiler's stage numbers follow the frame stamps */
    static const int stages[] = {0, 1, 2, 3, 4, 5, 5, 0};
    s_frame_stamps[stamp] = SDL_GetPerformanceCounter();
    S_ProfSetStage(stages[stamp]);
}

static double span_us(enum frame_stamp from, enum frame_stamp to)
{
    return (s_frame_stamps[to] - s_frame_stamps[from]) * 1e6 / SDL_GetPerformanceFrequency();
}

/* The timing counters behind the report are reset as they are read, so they are
 * read every frame whether or not the report is printed.
 */
static void frame_prof_report(bool enabled)
{
    uint64_t task_us, quiesce_us, rt_us;
    Sched_LastTickTimes(&task_us, &quiesce_us, &rt_us);
    uint64_t ev_us[E_TIME_NBUCKETS];
    E_LastServiceTimes(ev_us);
    if(!enabled)
        return;

    fprintf(stdout, "[event-prof] %lu", g_frame_idx);
    for(int i = 0; i < E_TIME_NBUCKETS; i++)
        fprintf(stdout, ",%lu", (unsigned long)ev_us[i]);
    fputc('\n', stdout);

    double frame_us = span_us(FT_BEGIN, FT_SWAP_DONE);
    int ncands, nvis;
    G_CullStats(&ncands, &nvis);
    uint32_t ninterp, interp_us, nmoved;
    float disp;
    G_Move_InterpStats(&ninterp, &interp_us);
    G_Pos_FlowStats(&nmoved, &disp);
    fprintf(stdout, "[flow-csv] %lu,%.0f,%u,%.3f\n", g_frame_idx, frame_us,
        nmoved, disp);

    uint32_t stage[7];
    G_StageTimes(stage);
    fprintf(stdout, "[gstage-csv] %lu,%u,%u,%u,%u,%u,%u,%u\n", g_frame_idx, stage[0],
        stage[1], stage[2], stage[3], stage[4], stage[5], stage[6]);

    fprintf(stdout, "[frame-prof] %lu,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%lu,%lu,%.0f,%.0f,"
        "%lu,%lu,%lu,%lu,%d,%d,%u,%u,%lu\n",
        g_frame_idx, frame_us,
        span_us(FT_BEGIN, FT_EVENTS),
        span_us(FT_EVENTS, FT_EVENTS_DONE),
        span_us(FT_EVENTS_DONE, FT_UPDATE_DONE),
        span_us(FT_UPDATE_DONE, FT_RENDER_DONE),
        span_us(FT_RENDER_DONE, FT_SCHED_DONE),
        (unsigned long)task_us, (unsigned long)quiesce_us,
        span_us(FT_SCHED_DONE, FT_RENDER_WAIT_DONE),
        span_us(FT_RENDER_WAIT_DONE, FT_SWAP_DONE),
        (unsigned long)s_rstate.t_cmds_us, (unsigned long)s_rstate.t_present_us,
        (unsigned long)s_rstate.t_swap_us, (unsigned long)s_rstate.t_gpu_us,
        ncands, nvis, ninterp, interp_us, (unsigned long)rt_us);
}

/* One frame of the session, its input taken and its picture handed to the render thread */
static void frame_run(bool prof)
{
    process_sdl_events();
    E_ServiceQueue(frame_ticks());
    /* The script thread's turn at the frame's events and at its view
     * tasks, against the world as the events left it
     */
    if(Sched_ViewBacklog() || UI_ScriptFrameAsked() || E_ScriptEventsWaiting()) {
        G_ScriptView_Publish();
    }else{
        G_ScriptView_Skip();
    }
    E_PostScriptEvents();
    frame_stamp(FT_EVENTS_DONE);
    S_Thread_ServeParked();

    G_Update();
    frame_stamp(FT_UPDATE_DONE);
    S_Thread_ServeParked();
    G_Render();
    frame_stamp(FT_RENDER_DONE);
    S_Thread_ServeParked();
    Sched_Tick();
    frame_stamp(FT_SCHED_DONE);

    render_thread_wait_done();
    frame_stamp(FT_RENDER_WAIT_DONE);
    Sched_QuiesceWorkers();
    G_SwapBuffers();
    frame_stamp(FT_SWAP_DONE);
    Input_FrameEnd();

    frame_prof_report(prof);
}

/* The world is drawn again as it stands, and nothing of it runs */
static void frame_redraw(void)
{
    E_SetEngineOnly(true);
    G_RenderStill();
    E_SetEngineOnly(false);
    render_thread_wait_done();
    Sched_QuiesceWorkers();
    G_SwapBuffers();
}

static bool engine_init(void)
{
    if(!Mem_Init()) {
        fprintf(stderr, "Failed to initialize memory module.\n");
        return false;
    }

    g_main_thread_id = SDL_ThreadID();
    g_world_owner_id = g_main_thread_id;
    Noise_Init();

    if(!Perf_Init()) {
        fprintf(stderr, "Failed to initialize performance module.\n");
        return false;;
    }

    vec_event_init(&s_prev_tick_events);
    if(!vec_event_resize(&s_prev_tick_events, EVENT_VEC_SIZE))
        goto fail_resize;

    /* Initialize 'Settings' before any subsystem to allow all of them 
     * to register settings. */
    if(Settings_Init() != SS_OKAY) {
        fprintf(stderr, "Failed to initialize settings module.\n");
        goto fail_settings;
    }

    ss_e status;
    if((status = Settings_LoadFromFile()) != SS_OKAY) {
        fprintf(stderr, "Could not load settings from file: %s [status: %d]\n", 
            Settings_GetFile(), status);
    }

    if(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER) < 0) {
        fprintf(stderr, "Failed to initialize SDL: %s\n", SDL_GetError());
        goto fail_sdl;
    }

    SDL_DisplayMode dm;
    SDL_GetDesktopDisplayMode(0, &dm);

    struct sval setting;
    int res[2] = {dm.w, dm.h};

    if(Settings_Get("pf.video.resolution", &setting) == SS_OKAY) {
        res[0] = (int)setting.as_vec2.x;
        res[1] = (int)setting.as_vec2.y;
    }

    enum pf_window_flags wf = PF_WF_BORDERLESS_WIN, extra_flags = 0;
    if(Settings_Get("pf.video.display_mode", &setting) == SS_OKAY) {
        wf = setting.as_int;
    }
    if(Settings_Get("pf.video.window_always_on_top", &setting) == SS_OKAY) {
        extra_flags = setting.as_bool ? SDL_WINDOW_ALWAYS_ON_TOP : 0;
    }

    R_InitAttributes();

    char appname[64] = "Permafrost Engine";
    Engine_GetArg("appname", sizeof(appname), appname);
    s_window = SDL_CreateWindow(
        appname,
        SDL_WINDOWPOS_UNDEFINED, 
        SDL_WINDOWPOS_UNDEFINED,
        res[0], 
        res[1], 
        SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN | wf | extra_flags);

    UI_LoadingScreen_Init();
    engine_set_icon();
    stbi_set_flip_vertically_on_load(true);

    if(!UI_Cursor_InitDefault(g_basepath)) {
        fprintf(stderr, "Failed to initialize cursor module\n");
        goto fail_cursor;
    }
    UI_Cursor_SetActive(CURSOR_POINTER);

    if(!rstate_init(&s_rstate)) {
        fprintf(stderr, "Failed to initialize the render sync state.\n");
        goto fail_rstate;
    }

    struct render_init_arg rarg = (struct render_init_arg) {
        .in_window = s_window,
        .in_width = res[0],
        .in_height = res[1],
        .in_picture = UI_LoadingScreen_EarlyPicture(),
    };

    s_rstate.arg = &rarg;
    s_render_thread = R_Run(&s_rstate);

    if(!s_render_thread) {
        fprintf(stderr, "Failed to start the render thread.\n");
        goto fail_rthread;
    }

    render_thread_start_work();
    render_thread_wait_done();
    render_maybe_enable();

    if(!rarg.out_success)
        goto fail_render_init;

    Perf_RegisterThread(g_main_thread_id, "main");
    Perf_RegisterThread(g_render_thread_id, "render");

    if(!Sched_Init()) {
        fprintf(stderr, "Failed to initialize scheduling module.\n");
        goto fail_sched;
    }

    if(!Session_Init()) {
        fprintf(stderr, "Failed to initialize session module.\n");
        goto fail_sesh;
    }
    Input_Init(s_window, s_argv[2]);

    if(!AL_Init()) {
        fprintf(stderr, "Failed to initialize asset-loading module.\n");
        goto fail_al;
    }

    if(!AssetCache_Init()) {
        fprintf(stderr, "Failed to initialize asset-cache module; asset caching disabled.\n");
    }

    if(!R_Billboard_Init()) {
        fprintf(stderr, "Failed to initialize billboard module.\n");
        goto fail_billboard;
    }

    if(!E_Init()) {
        fprintf(stderr, "Failed to initialize event subsystem\n");
        goto fail_event;
    }

    if(!Entity_Init()) {
        fprintf(stderr, "Failed to initialize event subsystem\n");
        goto fail_entity;
    }

    if(!A_Init()) {
        fprintf(stderr, "Failed to initialize animation subsystem\n");
        goto fail_anim;
    }

    if(!G_Init()) {
        fprintf(stderr, "Failed to initialize game subsystem\n");
        goto fail_game;
    }

    if(!R_Init(g_basepath)) {
        fprintf(stderr, "Failed to intiaialize rendering subsystem\n");
        goto fail_render;
    }

    E_Global_Register(SDL_QUIT, on_user_quit, NULL, 
        G_RUNNING | G_PAUSED_UI_RUNNING | G_PAUSED_FULL);

    if(!UI_Init(g_basepath, s_window)) {
        fprintf(stderr, "Failed to initialize nuklear\n");
        goto fail_nuklear;
    }

    if(!S_Thread_Start()) {
        fprintf(stderr, "Failed to start the script thread\n");
        goto fail_script_thread;
    }

    if(!S_Init(s_argv[0], g_basepath, UI_GetScriptContext())) {
        fprintf(stderr, "Failed to initialize scripting subsystem\n");
        goto fail_script;
    }

    if(!N_Init()) {
        fprintf(stderr, "Failed to intialize navigation subsystem\n");
        goto fail_nav;
    }

    if(!Audio_Init()) {
        fprintf(stderr, "Failed to intialize audio subsystem\n");
        goto fail_audio;
    }

    if(!P_Projectile_Init()) {
        fprintf(stderr, "Failed to intialize physics subsystem\n");
        goto fail_phys;
    }

    if(!Sprite_Init()) {
        fprintf(stderr, "Failed to initialize sprite susbystem\n");
        goto fail_sprite;
    }

    engine_create_settings();
    return true;

fail_sprite:
    P_Projectile_Shutdown();
fail_phys:
    Audio_Shutdown();
fail_audio:
    N_Shutdown();
fail_nav:
    S_Shutdown();
fail_script:
    S_Thread_Stop();
fail_script_thread:
    UI_Shutdown();
fail_nuklear:
    G_Shutdown();
fail_game:
    A_Shutdown();
fail_anim:
    Entity_Shutdown();
fail_entity:
    E_Shutdown();
fail_event:
fail_render:
    R_Billboard_Shutdown();
fail_billboard:
    AssetCache_Shutdown();
    AL_Shutdown();
fail_al:
    Session_Shutdown();
fail_sesh:
    Sched_Shutdown();
fail_sched:
fail_render_init:
    render_thread_quit();
fail_rthread:
    rstate_destroy(&s_rstate);
fail_rstate:
    UI_Cursor_FreeAll();
fail_cursor:
    UI_LoadingScreen_Shutdown();
    SDL_DestroyWindow(s_window);
    SDL_Quit();
fail_sdl:
    Settings_Shutdown();
fail_settings:
    Perf_Shutdown();
fail_resize:
    vec_event_destroy(&s_prev_tick_events);
    return false; 
}

static void engine_shutdown(void)
{
    s_shutting_down = true;
    Input_Shutdown();
    /* Unwind the scripting tasks instead of letting Sched_Flush run their
     * queued message backlog to exhaustion.
     */
    S_Task_KillAll();
    Sched_Flush();
    Sprite_Shutdown();
    P_Projectile_Shutdown();
    Audio_Shutdown();
    S_Shutdown();
    S_Thread_Stop();
    UI_Shutdown();

    /* Execute the last batch of commands that may have been queued by the 
     * shutdown routines. 
     */
    render_thread_start_work();
    render_thread_wait_done();
    render_thread_quit();

    /* 'Game' must shut down after 'Scripting'. There are still 
     * references to game entities in the Python interpreter that should get
     * their destructors called during 'S_Shutdown(), which will invoke the 
     * 'G_' API to remove them from the world.
     */
    G_Shutdown(); 
    A_Shutdown();
    Entity_Shutdown();
    N_Shutdown();

    UI_Cursor_FreeAll();
    R_Billboard_Shutdown();
    AssetCache_Shutdown();
    AL_Shutdown();
    E_Shutdown();
    Session_Shutdown();
    Sched_Shutdown();
    Perf_Shutdown();

    vec_event_destroy(&s_prev_tick_events);
    rstate_destroy(&s_rstate);

    UI_LoadingScreen_Shutdown();
    SDL_DestroyWindow(s_window); 
    SDL_Quit();

    Settings_Shutdown();
    Mem_Shutdown();
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

struct set_res_call{
    int w, h;
    int ret;
};

static void set_res_main(void *arg)
{
    struct set_res_call *call = arg;
    call->ret = Engine_SetRes(call->w, call->h);
}

static void set_disp_mode_main(void *arg)
{
    Engine_SetDispMode(*(enum pf_window_flags*)arg);
}

int Engine_SetRes(int w, int h)
{
    /* The window is the main thread's */
    if(SDL_ThreadID() != g_main_thread_id) {
        struct set_res_call call = {w, h, 0};
        S_Thread_CallMain(set_res_main, &call);
        return call.ret;
    }

    SDL_DisplayMode dm = (SDL_DisplayMode) {
        .format = SDL_PIXELFORMAT_UNKNOWN,
        .w = w,
        .h = h,
        .refresh_rate = 0, /* Unspecified */
        .driverdata = NULL,
    };

    SDL_SetWindowSize(s_window, w, h);
    SDL_SetWindowPosition(s_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    return SDL_SetWindowDisplayMode(s_window, &dm);
}

void Engine_SetDispMode(enum pf_window_flags wf)
{
    if(SDL_ThreadID() != g_main_thread_id) {
        S_Thread_CallMain(set_disp_mode_main, &wf);
        return;
    }
    SDL_SetWindowFullscreen(s_window, wf & SDL_WINDOW_FULLSCREEN);
    SDL_SetWindowBordered(s_window, !(wf & (SDL_WINDOW_BORDERLESS | SDL_WINDOW_FULLSCREEN)));
    SDL_SetWindowPosition(s_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
}

void Engine_WinDrawableSize(int *out_w, int *out_h)
{
    /* Only the main thread asks the window: another is told what the main
     * thread last heard
     */
    static int s_w, s_h;
    if(SDL_ThreadID() == g_main_thread_id) {
        int w, h;
        Input_DrawableSize(&w, &h);
        LF_STORE(&s_w, w, LF_RLX);
        LF_STORE(&s_h, h, LF_RLX);
    }
    *out_w = LF_LOAD(&s_w, LF_RLX);
    *out_h = LF_LOAD(&s_h, LF_RLX);
    /* Before the main thread's first look */
    if(*out_w == 0 || *out_h == 0)
        SDL_GL_GetDrawableSize(s_window, out_w, out_h);
}

void Engine_FlushRenderWorkQueue(void)
{
    ASSERT_IN_MAIN_THREAD();

    if(Sched_ActiveTID() == NULL_TID) {

        G_SwapBuffers();
        render_thread_start_work();
        enum render_status status = render_thread_wait_done();
        (void)status;
        assert(status == RSTAT_DONE);

    }else{
        /* The main loop drives the render thread while the task waits: it
         * hands it the commands between two of its loading screen's frames
         */
        assert(s_state == ENGINE_STATE_WAITING);
        LF_STORE(&s_flush, FLUSH_ASKED, LF_REL);
        do{
            Sched_Request((struct request) { .type = SCHED_REQ_YIELD });
        }while(LF_LOAD(&s_flush, LF_ACQ) != FLUSH_NONE);
    }
}

void Engine_SetRenderThreadID(SDL_threadID id)
{
    g_render_thread_id = id;
}

void Engine_WaitRenderWorkDone(void)
{
    PERF_ENTER();
    if(s_quit) {
        PERF_RETURN_VOID();
    }

    /* Wait for the render thread to finish, but don't yet clear/ack the 'status' flag */
    SDL_LockMutex(s_rstate.done_lock);
    while(s_rstate.status == RSTAT_NONE) {
        SDL_CondWait(s_rstate.done_cond, s_rstate.done_lock);
    }
    SDL_UnlockMutex(s_rstate.done_lock);

    PERF_RETURN_VOID();
}

void Engine_FinishRenderWork(void)
{
    PERF_ENTER();
    ASSERT_IN_MAIN_THREAD();

    const bool in_frame = s_render_started;
    const bool swap_buffers = s_rstate.swap_buffers;

    /* One that yielded to show the loading screen has commands left */
    if(in_frame && render_thread_wait_done() == RSTAT_YIELD) {
        s_rstate.no_yield = true;
        render_thread_start_work();
        render_thread_wait_done();
    }

    G_SwapRenderWork();
    s_rstate.no_yield = true;
    s_rstate.swap_buffers = false;
    render_thread_start_work();
    render_thread_wait_done();
    s_rstate.swap_buffers = swap_buffers;
    s_rstate.no_yield = false;

    /* The frame it is called in still waits for its own */
    if(in_frame) {
        SDL_LockMutex(s_rstate.done_lock);
        s_rstate.status = RSTAT_DONE;
        SDL_UnlockMutex(s_rstate.done_lock);
        s_render_started = true;
    }
    PERF_RETURN_VOID();
}

void Engine_SwapWindow(void)
{
    ASSERT_IN_RENDER_THREAD();
    SDL_GL_SwapWindow(s_window);
}

void Engine_ClearPendingEvents(void)
{
    clear_sdl_events();
    E_ClearPendingEvents();
}

bool Engine_InRunningState(void)
{
    /* Read once, as other threads ask while the main thread changes it */
    const enum engine_state state = s_state;
    return (state == ENGINE_STATE_RUNNING || state == ENGINE_STATE_VIEWING);
}

bool Engine_ShuttingDown(void)
{
    return s_shutting_down;
}

void Engine_SetExitStatus(int status)
{
    LF_STORE(&s_exit_status, status, LF_RLX);
}

bool Engine_GetArg(const char *name, size_t maxout, char out[])
{
    size_t namelen = strlen(name);
    for(int i = 2; i < s_argc; i++) {
        const char *curr = s_argv[i];
        if(strstr(curr, "--") != curr)
            continue;
        curr += 2;
        if(0 != strncmp(curr, name, namelen))
            continue;
        curr += namelen;
        if(*curr != '=')
            continue;
        pf_strlcpy(out, curr + 1, maxout);
        return true;
    }
    return false;
}

#if defined(_WIN32)
int CALLBACK WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, 
                     LPSTR lpCmdLine, int nCmdShow)
{
    int argc = __argc;
    char **argv = __argv;

#else
int main(int argc, char **argv)
{
#endif

    int ret = EXIT_SUCCESS;

    if(argc < 3) {
        printf("Usage: %s [base directory path (containing 'assets', 'shaders' and 'scripts' folders)] [script path] [options]\n", argv[0]);
        printf("Options:\n"
            "  --appname=NAME     the name of the window\n"
            "  --appicon=PATH     the icon of the window, relative to the base directory\n"
            "  --files-dir=PATH   one more folder whose files scripts may read and write\n");
        ret = EXIT_FAILURE;
        goto fail_args;
    }

    g_basepath = argv[1];
    PF_OutFile_MakeFolders();
    s_argc = argc;
    s_argv = argv;

    Watchdog_Init();

    if(!engine_init()) {
        ret = EXIT_FAILURE; 
        goto fail_init;
    }

    Audio_PlayMusicFirst();
    UI_LoadingScreen_SetStatusText("Interpreting script: %s", argv[2]);
    S_RunFileAsync(argv[2], 0, NULL, &s_request_done);
    s_state = ENGINE_STATE_WAITING;
    enum render_status render_status = RSTAT_NONE;

    /* Run the first frame of the simulation, and prepare the buffers for rendering. */
    G_Update();
    G_Render();
    G_SwapBuffers();

    while(!s_quit) {

        Watchdog_Beat();
        Perf_BeginTick();
        enum simstate curr_ss = G_GetSimState();
        bool prev_step_frame = s_step_frame;

        if(prev_step_frame) {
            assert(curr_ss != G_RUNNING); 
            G_SetSimState(G_RUNNING);
        }

        if(!Engine_InRunningState()) {
            UI_LoadingScreen_Tick();
        }

        bool frame_prof = frame_prof_enabled();
        bool still = false;
        frame_stamp(FT_BEGIN);

        render_maybe_enable();
        /* The image presented is the one finished before that of the last frame's
         * commands: it is shown unless the frame that queued it was skipped
         */
        if(!s_image_drawn) {
            s_rstate.swap_buffers = false;
        }
        s_image_drawn = s_prev_drawn;
        s_prev_drawn = true;
        s_rstate.timing = frame_prof;
        render_thread_start_work();
        Sched_StartBackgroundTasks();

        /* One asked for while a session is being saved or loaded, as by a script
         * run on its way, waits for it to finish: a second session task would
         * share the first's request and tear down what it builds
         */
        bool request = (s_state == ENGINE_STATE_RUNNING || s_state == ENGINE_STATE_VIEWING)
                    && Session_ServiceRequests(&s_request_done);
        if(request) {
            Input_SegmentEnd(false);
            s_state = ENGINE_STATE_WAITING;
        }

        switch(s_state) {
        case ENGINE_STATE_RUNNING:

            frame_stamp(FT_EVENTS);
            Input_FrameBegin();
            frame_run(frame_prof);
            break;

        case ENGINE_STATE_VIEWING:

            frame_stamp(FT_EVENTS);
            Input_FrameBegin();
            if(Input_ViewQuit()) {
                s_quit = true;
            }
            still = Input_ViewStill();
            if(still) {
                frame_redraw();
            }else{
                /* Behind its pace, it runs the frame and does not wait to show it */
                s_prev_drawn = !Input_ViewSkipsRender();
                frame_run(frame_prof);
            }
            /* The session may go on with live input where the replay ended */
            if(!Input_Viewing()) {
                s_state = ENGINE_STATE_RUNNING;
            }
            break;

        case ENGINE_STATE_WAITING:

            clear_sdl_events();
            Sched_Tick();
            render_status = render_thread_wait_done();
            Sched_QuiesceWorkers();
            /* The loading screen's frame is drawn, and its memory goes back */
            if(render_status == RSTAT_DONE) {
                R_ClearWS(G_GetRenderWS());
            }
            if(Sched_FutureIsReady(&s_request_done)) {
                /* Kick off the rendering work */
                G_SwapBuffers();
                s_state = ENGINE_STATE_RESUMING;
            }else if(render_status == RSTAT_DONE) {
                /* One that yielded to show the loading screen has commands left */
                int flush = LF_LOAD(&s_flush, LF_ACQ);
                if(flush == FLUSH_ASKED) {
                    G_SwapRenderWork();
                    LF_STORE(&s_flush, FLUSH_RUNNING, LF_REL);
                }else if(flush == FLUSH_RUNNING) {
                    LF_STORE(&s_flush, FLUSH_NONE, LF_REL);
                }
            }
            break;

        case ENGINE_STATE_RESUMING:

            clear_sdl_events();
            Sched_Tick();
            render_status = render_thread_wait_done();
            Sched_QuiesceWorkers();
            if(render_status == RSTAT_DONE) {
                Input_SegmentBegin();
                Input_ReplayFrameIdx(&g_frame_idx);
                s_resume_tick = g_frame_idx;
                s_state = Input_Viewing() ? ENGINE_STATE_VIEWING : ENGINE_STATE_RUNNING;
                SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
            }
            break;

        default: assert(0); break;
        }

        Perf_FinishTick();

        if(prev_step_frame) {
            G_SetSimState(curr_ss);
            s_step_frame = false;
        }
        if(!still)
            ++g_frame_idx;
    }

    ss_e status;
    if((status = Settings_SaveToFile()) != SS_OKAY) {
        fprintf(stderr, "Could not save settings to file: %s [status: %d]\n", 
            Settings_GetFile(), status);
    }

    engine_shutdown();
    ret = LF_LOAD(&s_exit_status, LF_RLX);
fail_init:
    Watchdog_Shutdown();
fail_args:
    exit(ret);
}

