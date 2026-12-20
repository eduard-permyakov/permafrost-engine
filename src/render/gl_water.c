/* 
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2019-2023 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_RENDER_GL_WATER

#include "gl_render.h"
#include "gl_mesh.h"
#include "gl_texture.h"
#include "gl_vertex.h"
#include "gl_shader.h"
#include "gl_assert.h"

#define GPU_MEM_FILE_SYS GPU_MEM_SYS_GL_WATER
#include "gl_mem.h"
#include "gl_state.h"
#include "gl_perf.h"
#include "render_private.h"
#include "public/render.h"
#include "../game/public/game.h"
#include "../settings.h"
#include "../camera/public/camera.h"
#include "../config.h"
#include "../main.h"
#include "../map/public/map.h"
#include "../game/public/game.h"

#include <SDL.h>
#include <assert.h>
#include <string.h>
#include <math.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_WATER)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_WATER)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_WATER)


struct render_water_ctx{
    struct mesh    surface;
    struct texture dudv;
    struct texture normal;
    GLfloat        move_factor;
    uint32_t       prev_frame_tick;
    /* Persistent render targets for the reflection/refraction passes. They
     * are created lazily and rebuilt only when the viewport-derived size
     * changes, so that no GL objects are created or destroyed on the
     * per-frame path. */
    int            rt_width;
    int            rt_height;
    GLuint         refract_fbo;
    GLuint         refract_tex;        /* colour                              */
    GLuint         refract_depth_tex;  /* depth - sampled by the water shader */
    GLuint         reflect_fbo;
    GLuint         reflect_tex;        /* colour                              */
    GLuint         reflect_depth_rbo;  /* depth - not sampled                 */
};

struct water_gl_state{
    GLint    viewport[4];
    GLint    fb;
    GLint    rbo;
    GLfloat  clear_clr[4];
    vec3_t   u_cam_pos;
    mat4x4_t u_view;
    mat4x4_t u_proj;
    bool     shadows;
};


#define ARR_SIZE(a)     (sizeof(a)/sizeof(a[0])) 
#define MAX(a, b)       ((a) > (b) ? (a) : (b))
#define CLAMP(a, lo, hi) ((a) < (lo) ? (lo) : (a) > (hi) ? (hi) : (a))
/* How far from the middle of the sky box its camera may get, of the way to a wall */
#define SKY_CAM_REACH   (0.6f)

#define WATER_LVL       (-1.0f * Y_COORDS_PER_TILE + 2.0f)
#define DUDV_PATH       "assets/water_textures/dudvmap.png"
#define NORM_PATH       "assets/water_textures/normalmap.png"
#define WAVE_SPEED      (0.015f)
#define SKY_CLR         ((GLfloat[4]){0.2f, 0.3f, 0.3f, 1.0f})

#define REFLECT_TUNIT       GL_TEXTURE2
#define REFRACT_TUNIT       GL_TEXTURE3
#define REFRACT_DEPTH_TUNIT GL_TEXTURE4
#define VISBUFF_TUNIT       GL_TEXTURE5

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static struct render_water_ctx s_ctx;

/* Render-thread mirror of pf.video.water_rt_scale. */
float g_water_rt_scale = 0.25f;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static void save_gl_state(struct water_gl_state *out)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    glGetIntegerv(GL_VIEWPORT, out->viewport);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &out->fb);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &out->rbo);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, out->clear_clr);

    struct uval pval, tval, jval, sval;
    R_GL_StateGet(GL_U_VIEW_POS, &pval);
    R_GL_StateGet(GL_U_VIEW, &tval);
    R_GL_StateGet(GL_U_PROJECTION, &jval);
    R_GL_StateGet(GL_U_SHADOWS_ON, &sval);

    out->u_cam_pos = pval.val.as_vec3;
    out->u_view = tval.val.as_mat4;
    out->u_proj = jval.val.as_mat4;
    out->shadows = (bool)sval.val.as_int;

    GL_PERF_RETURN_VOID();
}

static void restore_gl_state(const struct water_gl_state *in)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    glBindFramebuffer(GL_FRAMEBUFFER, in->fb);
    glBindRenderbuffer(GL_RENDERBUFFER, in->rbo);
    glViewport(in->viewport[0], in->viewport[1], in->viewport[2], in->viewport[3]);
    glClearColor(in->clear_clr[0], in->clear_clr[1], in->clear_clr[2], in->clear_clr[3]);
    R_GL_SetViewMatAndPos(&in->u_view, &in->u_cam_pos);
    R_GL_SetProj(&in->u_proj);
    R_GL_SetShadowsEnabled(&in->shadows);

    GL_PERF_RETURN_VOID();
}

static int wbuff_width(void)
{
    ASSERT_IN_RENDER_THREAD();

    int viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    return (int)(viewport[2] * g_world_scale * g_water_rt_scale);
}

static int wbuff_height(int width)
{
    ASSERT_IN_RENDER_THREAD();

    int viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    float ar = (float)viewport[2] / viewport[3];
    return width / ar;
}

static GLuint make_new_tex(int width, int height)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    GLuint ret;
    glGenTextures(1, &ret);
    glBindTexture(GL_TEXTURE_2D, ret);
    R_GL_CALL(glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0, GL_RGB, GL_UNSIGNED_BYTE, 0));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);

    GL_ASSERT_OK();
    GL_PERF_RETURN(ret);
}

static GLuint make_new_depth_tex(int width, int height)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    GLuint ret;
    glGenTextures(1, &ret);
    glBindTexture(GL_TEXTURE_2D, ret);
    /* The format of the frame's own depth, which is copied into it */
    R_GL_CALL(glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, width, height, 0,
        GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, NULL));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    GL_ASSERT_OK();
    GL_PERF_RETURN(ret);
}

static void water_alloc_targets(int width, int height)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    s_ctx.rt_width = width;
    s_ctx.rt_height = height;

    GLenum draw_buffs[1] = {GL_COLOR_ATTACHMENT0};

    /* Refraction target: a colour texture plus a depth texture. The depth is
     * a sampleable texture because the water shader reads it for the
     * soft-edge (shoreline) effect. */
    s_ctx.refract_tex = make_new_tex(width, height);
    s_ctx.refract_depth_tex = make_new_depth_tex(width, height);

    glGenFramebuffers(1, &s_ctx.refract_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s_ctx.refract_fbo);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, s_ctx.refract_depth_tex, 0);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, s_ctx.refract_tex, 0);
    glDrawBuffers(ARR_SIZE(draw_buffs), draw_buffs);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    /* Reflection target: a colour texture plus a depth renderbuffer (the
     * depth is not sampled, so a renderbuffer is sufficient). */
    s_ctx.reflect_tex = make_new_tex(width, height);

    glGenRenderbuffers(1, &s_ctx.reflect_depth_rbo);
    glBindRenderbuffer(GL_RENDERBUFFER, s_ctx.reflect_depth_rbo);
    R_GL_CALL(glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT, width, height));

    glGenFramebuffers(1, &s_ctx.reflect_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s_ctx.reflect_fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
        s_ctx.reflect_depth_rbo);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, s_ctx.reflect_tex, 0);
    glDrawBuffers(ARR_SIZE(draw_buffs), draw_buffs);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

static void water_free_targets(void)
{
    ASSERT_IN_RENDER_THREAD();

    if(s_ctx.refract_fbo)
        glDeleteFramebuffers(1, &s_ctx.refract_fbo);
    if(s_ctx.reflect_fbo)
        glDeleteFramebuffers(1, &s_ctx.reflect_fbo);
    if(s_ctx.reflect_depth_rbo)
        glDeleteRenderbuffers(1, &s_ctx.reflect_depth_rbo);
    if(s_ctx.refract_tex)
        glDeleteTextures(1, &s_ctx.refract_tex);
    if(s_ctx.refract_depth_tex)
        glDeleteTextures(1, &s_ctx.refract_depth_tex);
    if(s_ctx.reflect_tex)
        glDeleteTextures(1, &s_ctx.reflect_tex);

    s_ctx.refract_fbo = 0;
    s_ctx.reflect_fbo = 0;
    s_ctx.reflect_depth_rbo = 0;
    s_ctx.refract_tex = 0;
    s_ctx.refract_depth_tex = 0;
    s_ctx.reflect_tex = 0;
    s_ctx.rt_width = 0;
    s_ctx.rt_height = 0;

    GL_ASSERT_OK();
}

/* Make sure the persistent reflection/refraction render targets exist and
 * match the current viewport-derived size. The targets are (re)created only
 * on the first call and on a resolution change - never on the steady-state
 * per-frame path. */
static void water_ensure_targets(void)
{
    ASSERT_IN_RENDER_THREAD();

    int width = wbuff_width();
    int height = wbuff_height(width);

    if(width == s_ctx.rt_width && height == s_ctx.rt_height)
        return;

    water_free_targets();
    water_alloc_targets(width, height);
}

/* What lies under the water has already been drawn into the frame by the 
 * time the water is, so the refraction is a copy of the frame and its depth.
 */
static void render_refraction_tex(bool on, const struct water_gl_state *frame)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    GL_PERF_PUSH_GROUP(0, "water::render_refraction_tex");

    glBindFramebuffer(GL_FRAMEBUFFER, s_ctx.refract_fbo);
    glViewport(0, 0, s_ctx.rt_width, s_ctx.rt_height);

    if(on) {
        const GLint *vp = frame->viewport;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, frame->fb);
        glBlitFramebuffer(vp[0], vp[1], vp[0] + vp[2], vp[1] + vp[3],
            0, 0, s_ctx.rt_width, s_ctx.rt_height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glBlitFramebuffer(vp[0], vp[1], vp[0] + vp[2], vp[1] + vp[3],
            0, 0, s_ctx.rt_width, s_ctx.rt_height, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    }else{
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }

    GL_PERF_POP_GROUP();
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

/* The sky is a box the size of the map, centred on it, seen from where the 
 * camera is over the map, which is what makes the reflected clouds slide as 
 * the view pans. The camera is held well inside the box: pulled back at the 
 * highest zoom it can pass through a wall near the map's edges, and the sky 
 * breaks up as it does.
 */
static void render_non_parallax_skybox(struct camera *cam, const struct render_input *in)
{
    ASSERT_IN_RENDER_THREAD();

    struct map_resolution res;
    M_GetResolution(in->map, &res);

    vec3_t map_center = M_GetCenterPos(in->map);
    vec2_t map_size = (vec2_t) {
        res.chunk_w * res.tile_w * X_COORDS_PER_TILE, 
        res.chunk_h * res.tile_h * Z_COORDS_PER_TILE
    };
    float reach = MAX(map_size.x, map_size.z) / 2.0f * SKY_CAM_REACH;

    vec3_t pos = Camera_GetPos(cam);
    pos.x = CLAMP(pos.x - map_center.x, -reach, reach);
    pos.y = CLAMP(pos.y, -reach, reach);
    pos.z = CLAMP(pos.z - map_center.z, -reach, reach);
    Camera_SetPos(cam, pos);

    R_GL_DrawSkyboxScaled(cam, &map_size.x, &map_size.z);
}

static void render_reflection_tex(bool on, struct render_input in,
                                  void (*draw_world)(void *user), void *user)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    GL_PERF_PUSH_GROUP(0, "water::render_reflection_tex");

    glBindFramebuffer(GL_FRAMEBUFFER, s_ctx.reflect_fbo);

    /* Clear buffers */
    glViewport(0, 0, s_ctx.rt_width, s_ctx.rt_height);
    glClearColor(SKY_CLR[0], SKY_CLR[1], SKY_CLR[2], SKY_CLR[3]);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    if(!on) {
        GL_PERF_POP_GROUP();
        GL_ASSERT_OK();
        GL_PERF_RETURN_VOID();
    }

    /* Flip camera over the water's surface */
    struct camera *cam = Camera_New();
    vec3_t cam_pos = Camera_GetPos(in.cam);
    vec3_t cam_dir = Camera_GetDir(in.cam);
    cam_pos.y -= (cam_pos.y - WATER_LVL) * 2.0f;
    cam_dir.y *= -1.0f;
    Camera_SetPos(cam, cam_pos);
    Camera_SetDir(cam, cam_dir);
    Camera_SetDrawDistance(cam, Camera_GetDrawDistance(in.cam));

    /* The reflection must use the same projection as the main camera so that it
     * lines up when sampled via projective texturing. */
    if(Camera_GetProjection(in.cam) == CAM_PROJ_ORTHOGRAPHIC) {
        vec2_t bot_left, top_right;
        Camera_GetOrthoExtents(in.cam, &bot_left, &top_right);
        Camera_TickFinishOrthographic(cam, bot_left, top_right);
    }else{
        Camera_TickFinishPerspective(cam);
    }

    /* Face culling is problematic when we're looking from below - changing 
     * the winding order does not work in all cases. */
    glDisable(GL_CULL_FACE);

    /* Clip everything below the water surface */
    glEnable(GL_CLIP_DISTANCE0);
    vec4_t plane_eq = (vec4_t){0.0f, 1.0f, 0.0f, WATER_LVL};
    R_GL_SetClipPlane(plane_eq);

    /* Render to the texture */
    GL_PERF_PUSH_GROUP(0, "water::draw_world");
    draw_world(user);
    GL_PERF_POP_GROUP();

    /* An orthographic view looks at the sky along a single direction, which 
     * reflects as one flat colour. The sky is at no distance to line up with, 
     * so it is reflected in perspective whatever the main projection is.
     */
    if(Camera_GetProjection(in.cam) == CAM_PROJ_ORTHOGRAPHIC) {
        Camera_TickFinishPerspective(cam);
    }
    render_non_parallax_skybox(cam, &in);

    glDisable(GL_CLIP_DISTANCE0);
    glEnable(GL_CULL_FACE);

    Camera_Free(cam);
    GL_PERF_POP_GROUP();
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

static void setup_texture_uniforms(GLuint shader_prog, GLuint refract_tex, 
                                   GLuint refract_depth, GLuint reflect_tex)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

	/* refraction texture */
    glActiveTexture(REFRACT_TUNIT);
    glBindTexture(GL_TEXTURE_2D, refract_tex);

    R_GL_StateSet(GL_U_REFRACT_TEX, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = REFRACT_TUNIT - GL_TEXTURE0
    });
    R_GL_StateInstall(GL_U_REFRACT_TEX, shader_prog);

	/* refraction depth texture */
    glActiveTexture(REFRACT_DEPTH_TUNIT);
    glBindTexture(GL_TEXTURE_2D, refract_depth);

    R_GL_StateSet(GL_U_REFRACT_DEPTH, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = REFRACT_DEPTH_TUNIT - GL_TEXTURE0
    });
    R_GL_StateInstall(GL_U_REFRACT_DEPTH, shader_prog);

	/* reflection texture */
    glActiveTexture(REFLECT_TUNIT);
    glBindTexture(GL_TEXTURE_2D, reflect_tex);

    R_GL_StateSet(GL_U_REFLECT_TEX, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = REFLECT_TUNIT - GL_TEXTURE0
    });
    R_GL_StateInstall(GL_U_REFLECT_TEX, shader_prog);

    GL_PERF_RETURN_VOID();
}

static void setup_fog_uniforms(GLuint shader_prog, const struct map *map)
{
    struct map_resolution res;
    M_GetResolution(map, &res);
    vec3_t pos = M_GetPos(map);
    vec2_t pos_xz = (vec2_t){pos.x, pos.z};

    R_GL_StateSet(GL_U_MAP_RES, (struct uval){
        .type = UTYPE_IVEC4,
        .val.as_ivec4[0] = res.chunk_w, 
        .val.as_ivec4[1] = res.chunk_h,
        .val.as_ivec4[2] = res.tile_w,
        .val.as_ivec4[3] = res.tile_h
    });
    R_GL_StateInstall(GL_U_MAP_RES, shader_prog);

    R_GL_StateSet(GL_U_MAP_POS, (struct uval){
        .type = UTYPE_VEC2,
        .val.as_vec2 = pos_xz
    });
    R_GL_StateInstall(GL_U_MAP_POS, shader_prog);

    R_GL_MapFogBindLast(VISBUFF_TUNIT, shader_prog, "visbuff");
}

static void setup_map_uniforms(GLuint shader_prog)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

	/* DUDV map */
    glActiveTexture(s_ctx.dudv.tunit);
    glBindTexture(GL_TEXTURE_2D, s_ctx.dudv.id);

    R_GL_StateSet(GL_U_DUDV_MAP, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = s_ctx.dudv.tunit - GL_TEXTURE0
    });
    R_GL_StateInstall(GL_U_DUDV_MAP, shader_prog);

	/* normal map */
    glActiveTexture(s_ctx.normal.tunit);
    glBindTexture(GL_TEXTURE_2D, s_ctx.normal.id);

    R_GL_StateSet(GL_U_NORMAL_MAP, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = s_ctx.normal.tunit - GL_TEXTURE0
    });
    R_GL_StateInstall(GL_U_NORMAL_MAP, shader_prog);

    GL_PERF_RETURN_VOID();
}

static void setup_cam_uniforms(GLuint shader_prog, const struct camera *cam)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    R_GL_StateSet(GL_U_CAM_NEAR, (struct uval){
        .type = UTYPE_FLOAT,
        .val.as_float = CAM_Z_NEAR_DIST
    });
    R_GL_StateInstall(GL_U_CAM_NEAR, shader_prog);

    R_GL_StateSet(GL_U_CAM_FAR, (struct uval){
        .type = UTYPE_FLOAT,
        .val.as_float = Camera_GetFarDistance(cam)
    });
    R_GL_StateInstall(GL_U_CAM_FAR, shader_prog);

    /* The depth-buffer linearization in the shader differs between projections */
    R_GL_StateSet(GL_U_CAM_ORTHOGRAPHIC, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = (Camera_GetProjection(cam) == CAM_PROJ_ORTHOGRAPHIC)
    });
    R_GL_StateInstall(GL_U_CAM_ORTHOGRAPHIC, shader_prog);

    GL_PERF_RETURN_VOID();
}

static void setup_tiling_uniforms(GLuint shader_prog, const struct map *map)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    struct map_resolution res;
    M_GetResolution(map, &res);
    vec2_t val = (vec2_t){ res.chunk_w * 1.5f, res.chunk_h * 1.5f };

    R_GL_StateSet(GL_U_WATER_TILING, (struct uval){
        .type = UTYPE_VEC2,
        .val.as_vec2 = val
    });
    R_GL_StateInstall(GL_U_WATER_TILING, shader_prog);

    GL_PERF_RETURN_VOID();
}

static void setup_model_mat(GLuint shader_prog, const struct map *map)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    vec3_t pos = M_GetCenterPos(map);
    mat4x4_t trans;
    PFM_Mat4x4_MakeTrans(pos.x, pos.y, pos.z, &trans);

    struct map_resolution res;
    M_GetResolution(map, &res);
    float half_x = (res.chunk_w * res.tile_w * X_COORDS_PER_TILE) / 2.0f + R_GL_Borders_WaterMargin();
    float half_z = (res.chunk_h * res.tile_h * Z_COORDS_PER_TILE) / 2.0f + R_GL_Borders_WaterMargin();

    mat4x4_t scale;
    PFM_Mat4x4_MakeScale(half_x, 1.0f, half_z, &scale);

    mat4x4_t model;
    PFM_Mat4x4_Mult4x4(&trans, &scale, &model);

    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = model
    });
    R_GL_StateInstall(GL_U_MODEL, shader_prog);

    GL_PERF_RETURN_VOID();
}

static void setup_move_factor(GLuint shader_prog)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    double intpart;
    uint32_t curr = SDL_GetTicks();
    uint32_t delta = curr - s_ctx.prev_frame_tick;
    s_ctx.prev_frame_tick = curr;

    s_ctx.move_factor += WAVE_SPEED * (delta/1000.0f);
    s_ctx.move_factor = modf(s_ctx.move_factor, &intpart);

    R_GL_StateSet(GL_U_MOVE_FACTOR, (struct uval){
        .type = UTYPE_FLOAT,
        .val.as_float = s_ctx.move_factor
    });
    R_GL_StateInstall(GL_U_MOVE_FACTOR, shader_prog);

    GL_PERF_RETURN_VOID();
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void R_GL_WaterInit(void)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    bool ret = true;

    ret = R_GL_Texture_Load(g_basepath, DUDV_PATH, &s_ctx.dudv.id);
    if(!ret)
        goto fail_dudv;
    s_ctx.dudv.tunit = GL_TEXTURE0;
    
    ret = R_GL_Texture_Load(g_basepath, NORM_PATH, &s_ctx.normal.id);
    if(!ret)
        goto fail_normal;
    s_ctx.normal.tunit = GL_TEXTURE1;

    const vec3_t tl = (vec3_t){+1.0f, WATER_LVL, +1.0f};
    const vec3_t tr = (vec3_t){-1.0f, WATER_LVL, +1.0f};
    const vec3_t bl = (vec3_t){+1.0f, WATER_LVL, -1.0f};
    const vec3_t br = (vec3_t){-1.0f, WATER_LVL, -1.0f};

    vec3_t vbuff[] = {
        tl, bl, tr,
        bl, br, tr
    };

    glGenVertexArrays(1, &s_ctx.surface.VAO);
    glBindVertexArray(s_ctx.surface.VAO);

    glGenBuffers(1, &s_ctx.surface.VBO);
    glBindBuffer(GL_ARRAY_BUFFER, s_ctx.surface.VBO);
    glBufferData(GL_ARRAY_BUFFER, ARR_SIZE(vbuff) * sizeof(vec3_t), vbuff, GL_STATIC_DRAW);
    s_ctx.surface.num_verts = ARR_SIZE(vbuff);

    /* Attribute 0 - position */
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();

fail_normal:
    R_GL_Texture_Free(g_basepath, DUDV_PATH);
fail_dudv:
    GL_PERF_RETURN_VOID();
}

void R_GL_WaterShutdown(void)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    assert(s_ctx.dudv.id > 0);
    assert(s_ctx.normal.id > 0);
    assert(s_ctx.surface.VBO > 0);
    assert(s_ctx.surface.VAO > 0);

    R_GL_Texture_Free(g_basepath, DUDV_PATH);
    R_GL_Texture_Free(g_basepath, NORM_PATH);

    glDeleteVertexArrays(1, &s_ctx.surface.VAO);
    glDeleteBuffers(1, &s_ctx.surface.VBO);
    water_free_targets();
    memset(&s_ctx, 0, sizeof(s_ctx));

    GL_PERF_RETURN_VOID();
}

void R_GL_DrawWater(const struct render_input *in, const bool *refraction, const bool *reflection,
                    void (*draw_world)(void *user), void *user)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    GL_PERF_PUSH_GROUP(0, "water");

    struct water_gl_state state;
    save_gl_state(&state);

    water_ensure_targets();

    render_refraction_tex(*refraction, &state);
    render_reflection_tex(*reflection, *in, draw_world, user);

    restore_gl_state(&state);

    GLuint shader_prog = R_GL_Shader_GetProgForName("water");
    R_GL_Shader_InstallProg(shader_prog);

    setup_map_uniforms(shader_prog);
    setup_cam_uniforms(shader_prog, in->cam);
    setup_texture_uniforms(shader_prog, s_ctx.refract_tex, s_ctx.refract_depth_tex,
        s_ctx.reflect_tex);
    setup_fog_uniforms(shader_prog, in->map);
    setup_model_mat(shader_prog, in->map);
    setup_move_factor(shader_prog);
    setup_tiling_uniforms(shader_prog, in->map);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);

    glBindVertexArray(s_ctx.surface.VAO);
    glDrawArrays(GL_TRIANGLES, 0, s_ctx.surface.num_verts);

    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);

    GL_PERF_POP_GROUP();
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

