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

#define MEM_FILE_SYS MEM_SYS_RENDER
#define MEM_FILE_SUB MEM_SUB_RENDER_GL_HAZE

#include "gl_haze.h"
#include "gl_assert.h"

#define GPU_MEM_FILE_SYS GPU_MEM_SYS_GL_HAZE
#include "gl_mem.h"
#include "gl_perf.h"
#include "gl_render.h"
#include "gl_shader.h"
#include "gl_state.h"
#include "render_private.h"
#include "public/render.h"
#include "public/render_ctrl.h"
#include "../config.h"
#include "../main.h"
#include "../camera/public/camera.h"

#include <GL/glew.h>
#include <assert.h>

#define DEPTH_TUNIT     (GL_TEXTURE0)
/* Farther than anything is drawn */
#define NO_DISTANCE     (1.0e9f)

struct haze_ctx{
    GLuint            empty_vao;
    /* A copy of the depth, as what is being drawn to cannot be read */
    GLuint            fbo;
    GLuint            depth_tex;
    int               width, height;

    struct scene_haze haze;
    bool              orthographic;
    /* From the window to the directions from the camera */
    mat4x4_t          unproject;
    vec3_t            view_pos;
    /* The map's lowest X and Z, then the highest. Mist lies around it. */
    vec4_t            border_box;
    float             border_mist;
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static struct haze_ctx s_ctx;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static void target_free(void)
{
    if(s_ctx.fbo)
        glDeleteFramebuffers(1, &s_ctx.fbo);
    if(s_ctx.depth_tex)
        glDeleteTextures(1, &s_ctx.depth_tex);
    s_ctx.fbo = 0;
    s_ctx.depth_tex = 0;
}

static void target_ensure(int width, int height)
{
    if(s_ctx.fbo && width == s_ctx.width && height == s_ctx.height)
        return;
    target_free();

    glGenTextures(1, &s_ctx.depth_tex);
    glBindTexture(GL_TEXTURE_2D, s_ctx.depth_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, width, height, 0,
        GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);

    glGenFramebuffers(1, &s_ctx.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s_ctx.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D,
        s_ctx.depth_tex, 0);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    s_ctx.width = width;
    s_ctx.height = height;
    GL_ASSERT_OK();
}

static void copy_depth(void)
{
    GLint src, vp[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &src);
    glGetIntegerv(GL_VIEWPORT, vp);
    target_ensure(vp[2], vp[3]);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_ctx.fbo);
    glBlitFramebuffer(vp[0], vp[1], vp[0] + vp[2], vp[1] + vp[3],
        0, 0, vp[2], vp[3], GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, src);
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void R_GL_Haze_Shutdown(void)
{
    ASSERT_IN_RENDER_THREAD();
    target_free();
    if(s_ctx.empty_vao)
        glDeleteVertexArrays(1, &s_ctx.empty_vao);
    s_ctx = (struct haze_ctx){0};
}

void R_GL_Haze_Begin(const struct camera *cam, const struct scene_haze *haze, 
                     const struct scene_borders *borders)
{
    ASSERT_IN_RENDER_THREAD();

    const float scale = Camera_GetDrawDistance(cam) / CONFIG_DRAWDIST;
    s_ctx.haze = *haze;
    s_ctx.haze.start *= scale;
    s_ctx.haze.end *= scale;
    s_ctx.orthographic = (Camera_GetProjection(cam) == CAM_PROJ_ORTHOGRAPHIC);
    if(!R_GL_SkyboxHasHorizon()) {
        s_ctx.haze.strength = 0.0f;
    }

    bool mist = borders->shown && !borders->hidden && R_GL_SkyboxHasHorizon();
    s_ctx.border_mist = mist ? 1.0f : 0.0f;
    s_ctx.border_box = (vec4_t){borders->map_min.x, borders->map_min.z, borders->map_max.x, borders->map_max.z};
    s_ctx.view_pos = Camera_GetPos(cam);

    /* Without the camera's position, the depth's last bits are not spent on it */
    int w, h;
    Engine_WinDrawableSize(&w, &h);
    mat4x4_t view, proj, both;
    Camera_MakeViewMat(cam, &view);
    /* What the world is drawn with, where Camera_MakeProjMat has a nearer plane */
    if(s_ctx.orthographic) {
        vec2_t bot_left, top_right;
        Camera_GetOrthoExtents(cam, &bot_left, &top_right);
        PFM_Mat4x4_MakeOrthographic(bot_left.x, top_right.x, bot_left.y, top_right.y, 
            CAM_Z_NEAR_DIST, Camera_GetDrawDistance(cam), &proj);
    }else{
        PFM_Mat4x4_MakePerspective(CAM_FOV_RAD, ((GLfloat)w)/h, CAM_Z_NEAR_DIST, 
            Camera_GetFarDistance(cam), &proj);
    }
    view.cols[3][0] = 0.0f;
    view.cols[3][1] = 0.0f;
    view.cols[3][2] = 0.0f;
    PFM_Mat4x4_Mult4x4(&proj, &view, &both);
    PFM_Mat4x4_Inverse(&both, &s_ctx.unproject);
}

void R_GL_Haze_SetUniforms(bool on)
{
    ASSERT_IN_RENDER_THREAD();
    const struct scene_haze *haze = &s_ctx.haze;

    R_GL_SkyboxBind();
    R_GL_SkyboxBindHorizon();

    R_GL_StateSet(GL_U_SKYBOX, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = SKYBOX_TUNIT - GL_TEXTURE0
    });
    R_GL_StateSet(GL_U_HAZE_HORIZON, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = HORIZON_TUNIT - GL_TEXTURE0
    });
    R_GL_StateSet(GL_U_HAZE_STRENGTH, (struct uval){
        .type = UTYPE_FLOAT,
        .val.as_float = on ? haze->strength : 0.0f
    });
    R_GL_StateSet(GL_U_HAZE_FLOOR, (struct uval){
        .type = UTYPE_FLOAT,
        .val.as_float = haze->floor
    });
    R_GL_StateSet(GL_U_HAZE_RANGE, (struct uval){
        .type = UTYPE_VEC2,
        .val.as_vec2 = s_ctx.orthographic ? (vec2_t){NO_DISTANCE, 2.0f * NO_DISTANCE}
                                          : (vec2_t){haze->start, haze->end}
    });
    glActiveTexture(GL_TEXTURE0);
}

void R_GL_Haze_Draw(void)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    bool distant = (s_ctx.haze.strength > 0.0f && !s_ctx.orthographic);
    if(!distant && s_ctx.border_mist <= 0.0f)
        GL_PERF_RETURN_VOID();

    GL_PERF_PUSH_GROUP(0, "haze");
    copy_depth();

    R_GL_Haze_SetUniforms(true);
    glActiveTexture(DEPTH_TUNIT);
    glBindTexture(GL_TEXTURE_2D, s_ctx.depth_tex);

    R_GL_StateSet(GL_U_HAZE_DEPTH, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = DEPTH_TUNIT - GL_TEXTURE0
    });
    R_GL_StateSet(GL_U_HAZE_UNPROJECT, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = s_ctx.unproject
    });
    R_GL_StateSet(GL_U_HAZE_VIEW_POS, (struct uval){
        .type = UTYPE_VEC3,
        .val.as_vec3 = s_ctx.view_pos
    });
    R_GL_StateSet(GL_U_BORDER_BOX, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = s_ctx.border_box
    });
    R_GL_StateSet(GL_U_BORDER_MIST, (struct uval){
        .type = UTYPE_FLOAT,
        .val.as_float = s_ctx.border_mist
    });

    GLboolean blend = glIsEnabled(GL_BLEND);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);

    R_GL_Shader_Install("haze");
    if(!s_ctx.empty_vao)
        glGenVertexArrays(1, &s_ctx.empty_vao);
    glBindVertexArray(s_ctx.empty_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);

    glEnable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    if(!blend)
        glDisable(GL_BLEND);
    glBindTexture(GL_TEXTURE_2D, 0);

    GL_PERF_POP_GROUP();
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}
