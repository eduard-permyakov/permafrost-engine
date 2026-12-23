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

#define MEM_FILE_SYS MEM_SYS_RENDER
#define MEM_FILE_SUB MEM_SUB_RENDER_DISPATCH

#include "public/render.h"
#include "public/render_ctrl.h"
#include "gl_shader.h"
#include "gl_texture.h"
#include "gl_render.h"
#include "gl_assert.h"
#include "gl_perf.h"
#include "gl_state.h"
#include "gl_batch.h"
#include "gl_billboard.h"
#include "gl_anim.h"
#include "gl_swapchain.h"
#include "gl_postprocess.h"
#include "gl_haze.h"
#include "render_private.h"
#include "../settings.h"
#include "../main.h"
#include "../ui/public/ui.h"
#include "../config.h"
#include "../game/public/game.h"
#include "../lib/public/windows.h"
#include "../lib/public/vec.h"
#include "../lib/public/pf_string.h"

#include <assert.h>
#include <math.h>
#include <setjmp.h>

#include <SDL.h>
#include <GL/glew.h>
#include <SDL_opengl.h>
#include <mimalloc-stats.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_RENDER, MEM_SUB_RENDER_DISPATCH)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_DISPATCH)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_DISPATCH)


#define EPSILON     (1.0f/1024)
#define MAX(a, b)   ((a) > (b) ? (a) : (b))
#define ARR_SIZE(a) (sizeof(a)/sizeof(a[0]))
/* Commands between checks for a finished movement solve */
#define MOVE_POLL_INTERVAL (8)

/*****************************************************************************/
/* GLOBAL VARIABLES                                                          */
/*****************************************************************************/

bool g_trace_gpu;

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

VEC_TYPE(rcmd, struct rcmd)
VEC_IMPL(static inline, rcmd, struct rcmd)

static bool                      s_capturing;
static vec_rcmd_t                s_captured;
static char                      s_dump_path[512];

static SDL_GLContext             s_context;
static SDL_Window               *s_window;
/* The size the viewport and the swapchain were last told, main thread only */
static int                       s_drawable_w, s_drawable_h;
static struct render_sync_state *s_rstate; 

static jmp_buf                   s_jmpbuf; 
/* Timestamp query pairs bracketing each frame's commands, read back a few
 * frames later so the read never waits on the GPU.
 */
#define FRAME_GPU_QUERY_LAG 4
static GLuint                    s_frame_queries[FRAME_GPU_QUERY_LAG][2];
static bool                      s_frame_query_issued[FRAME_GPU_QUERY_LAG];
static int                       s_frame_query_idx;
static uint64_t                  s_last_gpu_us;
static bool                      s_vsync;
static intptr_t                  s_jmpbuf2[5];

/* write-once strings. Set by render thread at initialization */
char                 s_info_vendor[128];
char                 s_info_renderer[128];
char                 s_info_version[128];
char                 s_info_sl_version[128];

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static bool ar_validate(const struct sval *new_val)
{
    if(new_val->type != ST_TYPE_VEC2)
        return false;

    float AR_MIN = 0.5f, AR_MAX = 4.0f;
    return (new_val->as_vec2.x / new_val->as_vec2.y >= AR_MIN)
        && (new_val->as_vec2.x / new_val->as_vec2.y <= AR_MAX);
}

static void ar_commit(const struct sval *new_val)
{
    struct sval res;
    ss_e status = Settings_Get("pf.video.resolution", &res);
    if(status == SS_NO_SETTING)
        return;

    assert(status == SS_OKAY);
    float curr_ratio = res.as_vec2.x/res.as_vec2.y;
    float new_ratio = new_val->as_vec2.x/new_val->as_vec2.y;
    if(fabs(new_ratio - curr_ratio) < EPSILON)
        return;

    /* Here, we choose to always decrease a dimension rather than 
     * increase one so the window continues to fit on the screen */
    struct sval new_res = {.type = ST_TYPE_VEC2};
    if(new_ratio > curr_ratio) {

        new_res.as_vec2 = (vec2_t){
            .x = res.as_vec2.x,
            .y = res.as_vec2.y / (new_ratio/curr_ratio)
        };
    }else{
    
        new_res.as_vec2 = (vec2_t){
            .x = res.as_vec2.x / (curr_ratio/new_ratio),
            .y = res.as_vec2.y
        };
    }

    status = Settings_SetNoValidate("pf.video.resolution", &new_res);
    assert(status == SS_OKAY);
}

static bool res_validate(const struct sval *new_val)
{
    if(new_val->type != ST_TYPE_VEC2)
        return false;

    struct sval ar;
    ss_e status = Settings_Get("pf.video.aspect_ratio", &ar);
    if(status != SS_NO_SETTING) {

        assert(status == SS_OKAY);
        float set_ar = ar.as_vec2.x / ar.as_vec2.y;
        /* Whole pixels meet a ratio to within one of them */
        if(fabs(new_val->as_vec2.x - new_val->as_vec2.y * set_ar) > MAX(set_ar, 1.0f))
            return false;
    }

    const int DIM_MIN = 360, DIM_MAX = 7680;

    return (new_val->as_vec2.x >= DIM_MIN && new_val->as_vec2.x <= DIM_MAX)
        && (new_val->as_vec2.y >= DIM_MIN && new_val->as_vec2.y <= DIM_MAX);
}

static void push_drawable_size(int width, int height)
{
    s_drawable_w = width;
    s_drawable_h = height;

    int viewport[4] = {0, 0, width, height};
    R_PushCmd((struct rcmd){
        .func = R_GL_SetViewport,
        .nargs = 4,
        .args = {
            R_PushArg(&viewport[0], sizeof(viewport[0])),
            R_PushArg(&viewport[1], sizeof(viewport[1])),
            R_PushArg(&viewport[2], sizeof(viewport[2])),
            R_PushArg(&viewport[3], sizeof(viewport[3])),
        },
    });
    R_PushCmd((struct rcmd){
        .func = R_GL_SwapchainSetRes,
        .nargs = 2,
        .args = {
            R_PushArg(&viewport[2], sizeof(viewport[2])),
            R_PushArg(&viewport[3], sizeof(viewport[3]))
        }
    });
}

/* A window resized may have got a new surface under it, as VirtualGL gives it, which the context draws to only 
 * once made current anew. SDL passes over a context that is current already.
 */
static void render_rebind_window(void)
{
    SDL_GL_MakeCurrent(s_window, NULL);
    SDL_GL_MakeCurrent(s_window, s_context);
}

static void res_commit(const struct sval *new_val)
{
    int rval = Engine_SetRes(new_val->as_vec2.x, new_val->as_vec2.y);
    assert(0 == rval || fprintf(stderr, "Failed to set window resolution:%s\n", SDL_GetError()));
    R_PushCmd((struct rcmd){ .func = render_rebind_window, .nargs = 0 });

    int width, height;
    Engine_WinDrawableSize(&width, &height);
    push_drawable_size(width, height);
}

static bool dm_validate(const struct sval *new_val)
{
    assert(new_val->type == ST_TYPE_INT);
    if(new_val->type != ST_TYPE_INT)
        return false;

    return new_val->as_int == PF_WF_FULLSCREEN
        || new_val->as_int == PF_WF_BORDERLESS_WIN
        || new_val->as_int == PF_WF_WINDOW;
}

static void dm_commit(const struct sval *new_val)
{
    Engine_SetDispMode(new_val->as_int);
}

static bool bool_val_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_BOOL);
}

static void render_set_swap(const bool *on)
{
    SDL_GL_SetSwapInterval(*on);
    s_vsync = *on;
}

static void vsync_commit(const struct sval *new_val)
{
    R_PushCmd((struct rcmd){
        .func = render_set_swap,
        .nargs = 1,
        .args = { R_PushArg(&new_val->as_bool, sizeof(bool)) }
    });
}

static bool int_val_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_INT);
}

static bool water_rt_scale_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_FLOAT)
        && (new_val->as_float >= 0.1f)
        && (new_val->as_float <= 1.0f);
}

static bool string_val_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_STRING);
}

static bool postprocess_dither_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_FLOAT)
        && (new_val->as_float >= 0.0f)
        && (new_val->as_float <= 0.25f);
}

static bool world_scale_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_FLOAT)
        && (new_val->as_float >= 1.0f)
        && (new_val->as_float <= 4.0f);
}

static void render_set_logmask(int *mask)
{
    if(!GLEW_KHR_debug)
        return;

    glDebugMessageControl(GL_DONT_CARE, GL_DONT_CARE, 
        GL_DEBUG_SEVERITY_HIGH, 0, NULL, (*mask & 0x1) ? GL_TRUE : GL_FALSE);
    glDebugMessageControl(GL_DONT_CARE, GL_DONT_CARE, 
        GL_DEBUG_SEVERITY_MEDIUM, 0, NULL, (*mask & 0x2) ? GL_TRUE : GL_FALSE);
    glDebugMessageControl(GL_DONT_CARE, GL_DONT_CARE, 
        GL_DEBUG_SEVERITY_LOW, 0, NULL, (*mask & 0x4) ? GL_TRUE : GL_FALSE);
    glDebugMessageControl(GL_DONT_CARE, GL_DONT_CARE, 
        GL_DEBUG_SEVERITY_NOTIFICATION, 0, NULL, (*mask & 0x8) ? GL_TRUE : GL_FALSE);
}

static void debug_logmask_commit(const struct sval *new_val)
{
    R_PushCmd((struct rcmd){
        .func = render_set_logmask,
        .nargs = 1,
        .args = { R_PushArg(&new_val->as_int, sizeof(int)) },
    });
}

static void render_set_trace_gpu(const bool *on)
{
    g_trace_gpu = *on;
}

static void render_set_water_rt_scale(const float *v)
{
    g_water_rt_scale = *v;
}

static void water_rt_scale_commit(const struct sval *new_val)
{
    R_PushCmd((struct rcmd){
        .func = render_set_water_rt_scale,
        .nargs = 1,
        .args = { R_PushArg(&new_val->as_float, sizeof(float)) }
    });
}

static void trace_gpu_commit(const struct sval *new_val)
{
    R_PushCmd((struct rcmd){
        .func = render_set_trace_gpu,
        .nargs = 1,
        .args = { R_PushArg(&new_val->as_bool, sizeof(bool)) }
    });
}

static void render_set_trace_stalls(const bool *on)
{
    g_trace_stalls = *on;
}

static void trace_stalls_commit(const struct sval *new_val)
{
    R_PushCmd((struct rcmd){
        .func = render_set_trace_stalls,
        .nargs = 1,
        .args = { R_PushArg(&new_val->as_bool, sizeof(bool)) }
    });
}

static bool render_wait_cmd(struct render_sync_state *rstate)
{
    SDL_LockMutex(rstate->sq_lock);
    while(!rstate->start && !rstate->quit)
        SDL_CondWait(rstate->sq_cond, rstate->sq_lock);

    if(rstate->quit) {

        rstate->quit = false;
        SDL_UnlockMutex(rstate->sq_lock);
        return true;
    }
    
    assert(rstate->start == true);
    rstate->start = false;
    SDL_UnlockMutex(rstate->sq_lock);
    return false;
}

static void render_signal_done(struct render_sync_state *rstate, enum render_status status)
{
    SDL_LockMutex(rstate->done_lock);
    rstate->status= status;
    SDL_CondSignal(rstate->done_cond);
    SDL_UnlockMutex(rstate->done_lock);
}

static const char *source_str(GLenum source)
{
    switch(source) {
    case GL_DEBUG_SOURCE_API:             return "API";
    case GL_DEBUG_SOURCE_WINDOW_SYSTEM:   return "Window System";
    case GL_DEBUG_SOURCE_SHADER_COMPILER: return "Shader Compiler";
    case GL_DEBUG_SOURCE_THIRD_PARTY:     return "Third Party";
    case GL_DEBUG_SOURCE_APPLICATION:     return "Application";
    case GL_DEBUG_SOURCE_OTHER:           return "Other";
    default: assert(0); return NULL;
    }
}

static const char *type_str(GLenum type)
{
    switch(type) {
    case GL_DEBUG_TYPE_ERROR:               return "Error";
    case GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR: return "Depricated Behavior";
    case GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR:  return "Undefined Behavior";
    case GL_DEBUG_TYPE_PORTABILITY:         return "Portability";
    case GL_DEBUG_TYPE_PERFORMANCE:         return "Performance";
    case GL_DEBUG_TYPE_MARKER:              return "Marker";
    case GL_DEBUG_TYPE_PUSH_GROUP:          return "Push Group";
    case GL_DEBUG_TYPE_POP_GROUP:           return "Pop Group";
    case GL_DEBUG_TYPE_OTHER:               return "Other";
    default: assert(0); return NULL;
    }
}

static const char *severity_str(GLenum severity)
{
    switch(severity) {
    case GL_DEBUG_SEVERITY_HIGH:         return "High";
    case GL_DEBUG_SEVERITY_MEDIUM:       return "Medium";
    case GL_DEBUG_SEVERITY_LOW:          return "Low";
    case GL_DEBUG_SEVERITY_NOTIFICATION: return "Notification";
    default: assert(0); return NULL;
    }
}

void debug_callback(GLenum source, GLenum type, GLuint id, GLenum severity,
                    GLsizei length, const GLchar *message, const void *user)
{
#ifdef _MSC_VER
    char buff[512];
    pf_snprintf(buff, sizeof(buff), " *** [%s][%s][%s] %s\n", source_str(source), type_str(type),
        severity_str(severity), message);
    OutputDebugStringA(buff);
#else
    fprintf(stderr, " *** [%s][%s][%s] %s\n", source_str(source), type_str(type), 
        severity_str(severity), message);
    fflush(stderr);
#endif
}

/* Fills the window with a picture, by nothing but the context itself */
static void render_present_picture(SDL_Window *window, SDL_Surface *picture)
{
    int width, height;
    SDL_GL_GetDrawableSize(window, &width, &height);

    GLuint tex, fbo;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, picture->pitch / picture->format->BytesPerPixel);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, picture->w, picture->h, 0, GL_RGB, GL_UNSIGNED_BYTE, picture->pixels);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    /* The picture's first row is its top one */
    glBlitFramebuffer(0, 0, picture->w, picture->h, 0, height, width, 0, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    SDL_GL_SwapWindow(window);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
}

static void render_init_ctx(struct render_init_arg *arg)
{
    SDL_GL_MakeCurrent(arg->in_window, s_context);

    glewExperimental = GL_TRUE;
    if(glewInit() != GLEW_OK) {
        fprintf(stderr, "Failed to initialize GLEW\n");
        arg->out_success = false;
        return;
    }

    if(!GLEW_VERSION_3_3) {
        fprintf(stderr, "Required OpenGL version not supported in GLEW\n");
        arg->out_success = false;
        return;
    }

    if(GLEW_KHR_debug) {
        glEnable(GL_DEBUG_OUTPUT);
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        glDebugMessageCallback(debug_callback, NULL);
    }

    if(arg->in_picture) {
        render_present_picture(arg->in_window, arg->in_picture);
    }

    int vp[4] = {0 ,0, arg->in_width, arg->in_height};
    R_GL_SetViewport(&vp[0], &vp[1], &vp[2], &vp[3]);
    R_GL_GlobalConfig();

    if(!R_GL_Shader_InitAll(g_basepath)
    || !R_GL_Texture_Init()
    || !R_GL_StateInit()
    || !R_GL_Batch_Init()
    || !R_GL_Billboard_InitCtx()
    || !R_GL_AnimInit()
    || !R_GL_SwapchainInit()
    || !R_GL_TerrainBakeInit()) {

        arg->out_success = false;
        return;
    }

    R_GL_InitShadows();

    strncpy(s_info_vendor,     (const char*)glGetString(GL_VENDOR),   ARR_SIZE(s_info_vendor)-1);
    strncpy(s_info_renderer,   (const char*)glGetString(GL_RENDERER), ARR_SIZE(s_info_renderer)-1);
    strncpy(s_info_version,    (const char*)glGetString(GL_VERSION),  ARR_SIZE(s_info_version)-1);
    strncpy(s_info_sl_version, (const char*)glGetString(GL_SHADING_LANGUAGE_VERSION), ARR_SIZE(s_info_sl_version)-1);

    arg->out_success = true;
}

static void render_destroy_ctx(void)
{
    R_GL_TerrainBakeShutdown();
    R_GL_PostProcess_Shutdown();
    R_GL_Haze_Shutdown();
    R_GL_SwapchainShutdown();
    R_GL_AnimShutdown();
    R_GL_Billboard_ShutdownCtx();
    R_GL_Batch_Shutdown();
    R_GL_StateShutdown();
    R_GL_Texture_Shutdown();
    SDL_GL_DeleteContext(s_context);
}

static void render_dispatch_cmd(struct rcmd cmd)
{
    switch(cmd.nargs) {
    case 0:
        ((void(*)(void)) cmd.func)();
        break;
    case 1:
        ((void(*)(void*)) cmd.func)(
            cmd.args[0]
        );
        break;
    case 2:
        ((void(*)(void*, void*)) cmd.func)(
            cmd.args[0],
            cmd.args[1]
        );
        break;
    case 3:
        ((void(*)(void*, void*, 
                  void*)) cmd.func)(
            cmd.args[0],
            cmd.args[1],
            cmd.args[2]
        );
        break;
    case 4:
        ((void(*)(void*, void*,
                  void*, void*)) cmd.func)(
            cmd.args[0],
            cmd.args[1],
            cmd.args[2],
            cmd.args[3]
        );
        break;
    case 5:
        ((void(*)(void*, void*, 
                  void*, void*, 
                  void*)) cmd.func)(
            cmd.args[0],
            cmd.args[1],
            cmd.args[2],
            cmd.args[3],
            cmd.args[4]
        );
        break;
    case 6:
        ((void(*)(void*, void*,
                  void*, void*,
                  void*, void*)) cmd.func)(
            cmd.args[0],
            cmd.args[1],
            cmd.args[2],
            cmd.args[3],
            cmd.args[4],
            cmd.args[5]
        );
        break;
    case 7:
        ((void(*)(void*, void*, 
                  void*, void*, 
                  void*, void*, 
                  void*)) cmd.func)(
            cmd.args[0],
            cmd.args[1],
            cmd.args[2],
            cmd.args[3],
            cmd.args[4],
            cmd.args[5],
            cmd.args[6]
        );
        break;
    case 8:
        ((void(*)(void*, void*,
                  void*, void*,
                  void*, void*,
                  void*, void*)) cmd.func)(
            cmd.args[0],
            cmd.args[1],
            cmd.args[2],
            cmd.args[3],
            cmd.args[4],
            cmd.args[5],
            cmd.args[6],
            cmd.args[7]
        );
        break;
    case 9:
        ((void(*)(void*, void*,
                  void*, void*,
                  void*, void*,
                  void*, void*,
                  void*)) cmd.func)(
            cmd.args[0],
            cmd.args[1],
            cmd.args[2],
            cmd.args[3],
            cmd.args[4],
            cmd.args[5],
            cmd.args[6],
            cmd.args[7],
            cmd.args[8]
        );
        break;
    case 10:
        ((void(*)(void*, void*,
                  void*, void*,
                  void*, void*,
                  void*, void*,
                  void*, void*)) cmd.func)(
            cmd.args[0],
            cmd.args[1],
            cmd.args[2],
            cmd.args[3],
            cmd.args[4],
            cmd.args[5],
            cmd.args[6],
            cmd.args[7],
            cmd.args[8],
            cmd.args[9]
        );
        break;
    default: assert(0);
    }
}

static void yield_maybe(uint32_t *timestamp)
{
    /* During loading, we can split the work 
     * over multiple frames for better responsiveness.
     */
    if(!Engine_InRunningState()) {
        uint32_t now = SDL_GetTicks();
        if(SDL_TICKS_PASSED(now, *timestamp + (uint32_t)(1000.f / CONFIG_SCHED_TARGET_FPS))) {
            R_Yield();
            *timestamp = SDL_GetTicks();
        }
    }
}

static void render_process_cmds(queue_rcmd_t *cmds)
{
    uint32_t start = SDL_GetTicks();
    size_t ncmds = 0;
    while(queue_size(*cmds) > 0) {

        struct rcmd curr;
        queue_rcmd_pop(cmds, &curr);
        render_dispatch_cmd(curr);
        GL_ASSERT_OK();
        yield_maybe(&start);
        if(++ncmds % MOVE_POLL_INTERVAL == 0)
            R_GL_MovePoll(false);
    }
}

static void render_frame_query_begin(void)
{
    if(!s_frame_queries[0][0])
        glGenQueries(FRAME_GPU_QUERY_LAG * 2, &s_frame_queries[0][0]);
    glQueryCounter(s_frame_queries[s_frame_query_idx][0], GL_TIMESTAMP);
}

static void render_frame_query_end(void)
{
    glQueryCounter(s_frame_queries[s_frame_query_idx][1], GL_TIMESTAMP);
    s_frame_query_issued[s_frame_query_idx] = true;
    s_frame_query_idx = (s_frame_query_idx + 1) % FRAME_GPU_QUERY_LAG;
}

/* The GPU time between the oldest issued pair, which is about to be reused,
 * or zero while it is not yet available.
 */
static uint64_t render_frame_query_read(void)
{
    int idx = s_frame_query_idx;
    if(!s_frame_query_issued[idx])
        return 0;
    GLint avail = 0;
    glGetQueryObjectiv(s_frame_queries[idx][1], GL_QUERY_RESULT_AVAILABLE, &avail);
    if(!avail)
        return 0;
    GLuint64 b = 0, e = 0;
    glGetQueryObjectui64v(s_frame_queries[idx][0], GL_QUERY_RESULT, &b);
    glGetQueryObjectui64v(s_frame_queries[idx][1], GL_QUERY_RESULT, &e);
    s_frame_query_issued[idx] = false;
    return (e > b) ? (e - b) / 1000 : 0;
}

/* With vsync on, a swap waits for the screen, which says nothing of the work */
static float render_frame_share(uint64_t cmds_us, uint64_t total_us)
{
    const uint64_t took_us = s_vsync ? cmds_us : total_us;
    const uint64_t longest_us = (took_us > s_last_gpu_us) ? took_us : s_last_gpu_us;
    return (float)longest_us * CONFIG_SCHED_TARGET_FPS / 1e6f;
}

static int render(void *data)
{
    s_rstate = data; 
    s_window = s_rstate->arg->in_window; /* cache window ptr */

    Engine_SetRenderThreadID(SDL_ThreadID());
    SDL_GL_MakeCurrent(s_window, s_context);

    bool quit = render_wait_cmd(s_rstate);
    assert(!quit);
    render_init_ctx(s_rstate->arg);
    bool initialized = s_rstate->arg->out_success;

    s_rstate->arg = NULL; /* arg is stale after signalling main thread */
    render_signal_done(s_rstate, RSTAT_DONE);

#ifdef __MINGW32__
    if(__builtin_setjmp(s_jmpbuf2))
        return 0;
#else
    if(setjmp(s_jmpbuf))
        return 0;
#endif

    while(true) {
    
        quit = render_wait_cmd(s_rstate);
        if(quit)
            break;

        Uint64 t0 = SDL_GetPerformanceCounter();
        render_frame_query_begin();

        R_GL_MovePoll(true);
        render_process_cmds(&G_GetRenderWS()->commands);
        render_frame_query_end();
        Uint64 t1 = SDL_GetPerformanceCounter();
        Uint64 t2 = t1, t3 = t1;
        if(s_rstate->swap_buffers) {
            R_GL_SwapchainPresentLast();
            t2 = SDL_GetPerformanceCounter();
            SDL_GL_SwapWindow(s_window);
            t3 = SDL_GetPerformanceCounter();
        }
        R_GL_MovePoll(true);

        const double us = 1e6 / SDL_GetPerformanceFrequency();
        const uint64_t gpu_us = render_frame_query_read();
        if(gpu_us > 0) {
            s_last_gpu_us = gpu_us;
        }
        if(s_rstate->timing) {
            s_rstate->t_cmds_us = (t1 - t0) * us;
            s_rstate->t_present_us = (t2 - t1) * us;
            s_rstate->t_swap_us = (t3 - t2) * us;
            s_rstate->t_gpu_us = gpu_us;
        }
        R_GL_Billboard_FrameTook(render_frame_share((t1 - t0) * us, (t3 - t0) * us));

        R_GL_PerfStallFrameReport();
        mi_stats_merge();
        render_signal_done(s_rstate, RSTAT_DONE);
    }

    if(initialized) {
        render_destroy_ctx();
    }
    return 0;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool R_Init(const char *base_path)
{
    ss_e status;
    (void)status;

    SDL_DisplayMode dm;
    SDL_GetDesktopDisplayMode(0, &dm);

    vec_rcmd_init(&s_captured);

    status = Settings_Create((struct setting){
        .name = "pf.video.aspect_ratio",
        .val = (struct sval) {
            .type = ST_TYPE_VEC2,
            .as_vec2 = (vec2_t){dm.w, dm.h}
        },
        .prio = 0,
        .validate = ar_validate,
        .commit = ar_commit,
    });
    assert(status == SS_OKAY);

    struct sval ar_pair;
    Settings_Get("pf.video.aspect_ratio", &ar_pair);
    float ar = ar_pair.as_vec2.x / ar_pair.as_vec2.y;
    float native_ar = (float)dm.w / dm.h;

    vec2_t res_default;
    if(ar < native_ar) {
        res_default = (vec2_t){dm.h * ar, dm.h};
    }else{
        res_default = (vec2_t){dm.w, dm.w / ar}; 
    }

    status = Settings_Create((struct setting){
        .name = "pf.video.resolution",
        .val = (struct sval) {
            .type = ST_TYPE_VEC2,
            .as_vec2 = res_default
        },
        .prio = 1, /* Depends on aspect_ratio */
        .validate = res_validate,
        .commit = res_commit,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.display_mode",
        .val = (struct sval) {
            .type = ST_TYPE_INT,
            .as_int = PF_WF_BORDERLESS_WIN
        },
        .prio = 0,
        .validate = dm_validate,
        .commit = dm_commit,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.window_always_on_top",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = false 
        },
        .prio = 0,
        .validate = bool_val_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.vsync",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = false 
        },
        .prio = 0,
        .validate = bool_val_validate,
        .commit = vsync_commit,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.antialiasing",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = true
        },
        .prio = 0,
        .validate = bool_val_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.postprocess",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = true
        },
        .prio = 0,
        .validate = bool_val_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.postprocess_look",
        .val = (struct sval) {
            .type = ST_TYPE_STRING,
            .as_string = "assets/looks/imperial"
        },
        .prio = 0,
        .validate = string_val_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.postprocess_dither",
        .val = (struct sval) {
            .type = ST_TYPE_FLOAT,
            .as_float = 0.04f
        },
        .prio = 0,
        .validate = postprocess_dither_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.world_scale",
        .val = (struct sval) {
            .type = ST_TYPE_FLOAT,
            .as_float = 1.0f
        },
        .prio = 0,
        .validate = world_scale_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.water_reflection",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = true 
        },
        .prio = 0,
        .validate = bool_val_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.water_refraction",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = true
        },
        .prio = 0,
        .validate = bool_val_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.video.water_rt_scale",
        .val = (struct sval) {
            .type = ST_TYPE_FLOAT,
            .as_float = 0.25f
        },
        .prio = 0,
        .validate = water_rt_scale_validate,
        .commit = water_rt_scale_commit,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.debug.render_log_mask",
        .val = (struct sval) {
            .type = ST_TYPE_INT,
            .as_int = 0x1,
        },
        .prio = 0,
        .validate = int_val_validate,
        .commit = debug_logmask_commit,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.debug.trace_gpu",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = false,
        },
        .prio = 0,
        .validate = bool_val_validate,
        .commit = trace_gpu_commit,
    });
    assert(status == SS_OKAY);

    status = Settings_Create((struct setting){
        .name = "pf.debug.trace_gpu_stalls",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = false,
        },
        .prio = 0,
        .validate = bool_val_validate,
        .commit = trace_stalls_commit,
    });
    assert(status == SS_OKAY);

    return true;
}

SDL_Thread *R_Run(struct render_sync_state *rstate)
{
    ASSERT_IN_MAIN_THREAD();

    /* Create the GL context in the main thread and then hand it off to the render thread. 
     * Certain drivers crap out when trying to make the context in the render thread directly. 
     */
    s_context = SDL_GL_CreateContext(rstate->arg->in_window);
    SDL_GL_MakeCurrent(rstate->arg->in_window, NULL);

    /* Shown only now, as it is black until something is presented */
    SDL_ShowWindow(rstate->arg->in_window);

    return SDL_CreateThread(render, "render", rstate);
}

void *R_PushArg(const void *src, size_t size)
{
    struct render_workspace *ws = (SDL_ThreadID() == g_render_thread_id) ? G_GetRenderWS() 
                                                                         : G_GetSimWS();
    void *ret = stalloc(&ws->args, size);
    if(!ret)
        return ret;

    memcpy(ret, src, size);
    return ret;
}

void *R_AllocArg(size_t size)
{
    struct render_workspace *ws = (SDL_ThreadID() == g_render_thread_id) ? G_GetRenderWS() 
                                                                         : G_GetSimWS();
    return stalloc(&ws->args, size);
}

void R_PushCmd(struct rcmd cmd)
{
    /* If invoking from the render thread, execute immediately
     * as if it were a function call */
    if(SDL_ThreadID() == g_render_thread_id) {

        render_dispatch_cmd(cmd);
        return;
    }

    if(s_capturing) {
        vec_rcmd_push(&s_captured, cmd);
        return;
    }

    struct render_workspace *ws = G_GetSimWS();
    queue_rcmd_push(&ws->commands, &cmd);
}

void R_BeginCapture(void)
{
    ASSERT_IN_MAIN_THREAD();
    assert(!s_capturing);
    s_capturing = true;
    vec_rcmd_reset(&s_captured);
}

struct rcmd_list R_EndCapture(void)
{
    ASSERT_IN_MAIN_THREAD();
    assert(s_capturing);
    s_capturing = false;

    struct rcmd_list ret = (struct rcmd_list){0};
    size_t ncmds = vec_size(&s_captured);
    if(ncmds == 0)
        return ret;

    ret.cmds = R_PushArg(s_captured.array, ncmds * sizeof(struct rcmd));
    if(ret.cmds)
        ret.ncmds = ncmds;
    return ret;
}

void R_RunCmds(struct rcmd_list list)
{
    ASSERT_IN_RENDER_THREAD();
    for(int i = 0; i < list.ncmds; i++) {
        render_dispatch_cmd(list.cmds[i]);
        GL_ASSERT_OK();
        if((i + 1) % MOVE_POLL_INTERVAL == 0)
            R_GL_MovePoll(false);
    }
}

void R_FollowDrawableSize(void)
{
    ASSERT_IN_MAIN_THREAD();

    int width, height;
    Engine_WinDrawableSize(&width, &height);
    /* Before the resolution setting's first commit there is nothing to follow */
    if(s_drawable_w == 0 || width == 0 || height == 0)
        return;
    if(width != s_drawable_w || height != s_drawable_h)
        push_drawable_size(width, height);
}

void R_RequestFramebufferDump(const char *path)
{
    ASSERT_IN_MAIN_THREAD();
    pf_snprintf(s_dump_path, sizeof(s_dump_path), "%s", path);
}

const char *R_TakeFramebufferDump(void)
{
    ASSERT_IN_MAIN_THREAD();
    if(s_dump_path[0] == '\0')
        return NULL;
    const char *ret = R_PushArg(s_dump_path, strlen(s_dump_path) + 1);
    s_dump_path[0] = '\0';
    return ret;
}

void R_PushCmdImmediate(struct rcmd cmd)
{
    if(SDL_ThreadID() == g_render_thread_id) {

        render_dispatch_cmd(cmd);
        return;
    }

    struct render_workspace *ws = G_GetRenderWS();
    queue_rcmd_push(&ws->commands, &cmd);
}

void R_PushCmdImmediateFront(struct rcmd cmd)
{
    if(SDL_ThreadID() == g_render_thread_id) {

        render_dispatch_cmd(cmd);
        return;
    }

    struct render_workspace *ws = G_GetRenderWS();
    queue_rcmd_push_front(&ws->commands, &cmd);
}

bool R_InitWS(struct render_workspace *ws)
{
    if(!stalloc_init(&ws->args)) 
        goto fail_args;

    if(!queue_rcmd_init(&ws->commands, 2048))
        goto fail_queue;

    return true;

fail_queue:
    stalloc_destroy(&ws->args);
fail_args:
    return false;
}

void R_DestroyWS(struct render_workspace *ws)
{
    queue_rcmd_destroy(&ws->commands);
    stalloc_destroy(&ws->args);
}

void R_ClearWS(struct render_workspace *ws)
{
    queue_rcmd_clear(&ws->commands);
    stalloc_clear(&ws->args);
}

const char *R_GetInfo(enum render_info attr)
{
    switch(attr) {
    case RENDER_INFO_VENDOR:        return s_info_vendor;
    case RENDER_INFO_RENDERER:      return s_info_renderer;
    case RENDER_INFO_VERSION:       return s_info_version;
    case RENDER_INFO_SL_VERSION:    return s_info_sl_version;
    default: assert(0);             return NULL;
    }
}

void R_InitAttributes(void)
{
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_ACCELERATED_VISUAL, 1);

    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

#ifndef NDEBUG
    int ctx_flags = 0;
    SDL_GL_GetAttribute(SDL_GL_CONTEXT_FLAGS, &ctx_flags);
    ctx_flags |= SDL_GL_CONTEXT_DEBUG_FLAG;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, ctx_flags);
#endif
}

bool R_ComputeShaderSupported(void)
{
    /* The movement solve's buffers are persistently mapped */
    return (GLEW_VERSION_4_4
        || (GLEW_ARB_compute_shader && GLEW_ARB_shader_storage_buffer_object
            && GLEW_ARB_buffer_storage));
}

void R_Yield(void)
{
    ASSERT_IN_RENDER_THREAD();

    if(Engine_InRunningState() || s_rstate->no_yield)
        return;

    struct render_workspace *ws = G_GetRenderWS();
    size_t left = queue_size(ws->commands);

    const char *stack[32] = {0};
    size_t nitems = 0;
    do{
        if(nitems >= 32)
            break;
        Perf_Pop(&stack[nitems]);
    }while(stack[nitems++] != NULL);

    SDL_GL_SwapWindow(s_window);

    /* Set the status */
    render_signal_done(s_rstate, RSTAT_YIELD);

    bool quit = render_wait_cmd(s_rstate);
    if(quit) {
#ifdef __MINGW32__
        __builtin_longjmp(&s_jmpbuf2, 1);
#else
        longjmp(s_jmpbuf, 1);
#endif
    }

    /* Execute the commands that were appended to the front of the queue */
    while(queue_size(ws->commands) > left) {

        struct rcmd curr = {0};
        queue_rcmd_pop(&ws->commands, &curr);
        render_dispatch_cmd(curr);
        GL_ASSERT_OK();
    }

    for(int i = nitems - 2; i >= 0; i--) {
        Perf_Push(stack[i]);
    }
}

