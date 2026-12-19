/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2018-2026 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_RENDER_GL_SHADOWS

#include "public/render.h"
#include "render_private.h"
#include "gl_render.h"
#include "gl_batch.h"
#include "gl_state.h"
#include "gl_assert.h"

#define GPU_MEM_FILE_SYS GPU_MEM_SYS_GL_SHADOWS
#include "gl_mem.h"
#include "gl_shader.h"
#include "gl_perf.h"
#include "gl_anim.h"
#include "../main.h"
#include "../lib/public/pf_math.h"
#include "../config.h"
#include "../settings.h"
#include "../camera/public/camera.h"
#include "../phys/public/collision.h"
#include "../game/public/game.h"

#include <GL/glew.h>
#include <SDL.h>
#include <assert.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_SHADOWS)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_SHADOWS)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_SHADOWS)


#define LIGHT_EXTRA_HEIGHT    (300.0f)

/* Extra world-space padding added to each side of the fitted light frustum so
 * that objects just outside the visible area can still cast shadows into it.
 */
#define SHADOW_XY_BUFFER      (64.0f)
#define SHADOW_EXTENT_STEP    (32.0f)

/* Padding along the light direction so the near plane clears tall casters above
 * the visible area and the far plane clears terrain dipping below it.
 */
#define SHADOW_DEPTH_BUFFER   (150.0f)

/* Towards the light from what the camera sees, what casts shadows into it */
#define SHADOW_CASTER_DEPTH   (300.0f)
/* The share of the map's depth that the shaders look shadows up in */
#define SHADOW_USED_DEPTH     (0.95f)
/* How far behind what the light sees a surface must lie to be in shadow. The
 * same wherever the camera looks, or shadows would slide as it turns.
 */
#define SHADOW_BIAS           (1.5f)
/* Where shadows begin to fade, as a share of the distance they are drawn to */
#define SHADOW_FADE_START     (0.8f)

struct shadow_gl_state{
    GLint viewport[4];
    GLint fb;
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static GLuint         s_depth_map_FBO;
static GLuint         s_depth_map_tex;
/* A bake's own target, so that it leaves the frame's shadows alone, made on the first bake */
static GLuint         s_bake_map_FBO;
static GLuint         s_bake_map_tex;
/* The map that lit passes sample */
static GLuint         s_sampled_tex;
static bool           s_depth_pass_active = false;
static struct shadow_gl_state s_saved;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

/* The light's view-space basis and the orthographic half-extents fitted to what
 * the current camera sees. The depth-pass projection and the shadow-caster
 * cull frustum are both derived from this, so they always agree. */
struct light_frustum_fit{
    vec3_t   origin;
    vec3_t   up;
    vec3_t   dir;
    mat4x4_t view;
    float    half_x;
    float    half_y;
    float    near_d;
    float    far_d;
};

/* The four points where the corners of the camera's view meet the ground plane,
 * which the shadow frustum must cover. Returns the distance from the camera to
 * the farthest, or INFINITY if one is of the sky.
 */
static float cam_ground_footprint(const struct camera *cam, const struct frustum *frust, vec3_t out[4])
{
    const struct plane ground = (struct plane){
        .point  = (vec3_t){0.0f, 0.0f, 0.0f},
        .normal = (vec3_t){0.0f, 1.0f, 0.0f},
    };

    const vec3_t cam_pos = Camera_GetPos(cam);
    const vec3_t near_c[4] = {frust->ntl, frust->ntr, frust->nbl, frust->nbr};
    const vec3_t far_c[4]  = {frust->ftl, frust->ftr, frust->fbl, frust->fbr};
    float ret = 0.0f;

    for(int i = 0; i < 4; i++) {
        vec3_t from = near_c[i], to = far_c[i], dir;
        PFM_Vec3_Sub(&to, &from, &dir);
        PFM_Vec3_Normal(&dir, &dir);

        float t;
        if(!C_RayIntersectsPlane(from, dir, ground, &t)) {
            t = CONFIG_SHADOW_DRAWDIST;
            ret = INFINITY;
        }

        vec3_t delta;
        PFM_Vec3_Scale(&dir, t, &delta);
        PFM_Vec3_Add(&from, &delta, &out[i]);

        PFM_Vec3_Sub(&out[i], (vec3_t*)&cam_pos, &delta);
        ret = fmax(ret, PFM_Vec3_Len(&delta));
    }
    return ret;
}

/* How far from the camera shadows are drawn */
static float shadow_dist(const struct camera *cam)
{
    return fmax(CONFIG_SHADOW_DIST, 2.0f * Camera_GetPos(cam).y);
}

/* The smallest sphere around all that a perspective camera sees up to the
 * distance that shadows are drawn to. It is as large whichever way the camera
 * looks.
 */
static float cam_view_sphere(const struct camera *cam, const struct frustum *frust, vec3_t *out_centre)
{
    vec3_t cam_pos = Camera_GetPos(cam);
    vec3_t cam_dir = Camera_GetDir(cam);
    vec3_t from = frust->ntl, to = frust->ftl, corner;
    PFM_Vec3_Sub(&to, &from, &corner);
    PFM_Vec3_Normal(&corner, &corner);

    const float dist = shadow_dist(cam);
    const float cosine = PFM_Vec3_Dot(&corner, &cam_dir);
    float ahead, radius;

    if(cosine * cosine > 0.5f) {
        /* Through the camera and the far corners */
        ahead = radius = dist / (2.0f * cosine);
    }else{
        ahead = dist * cosine;
        radius = dist * sqrt(1.0f - cosine * cosine);
    }

    PFM_Vec3_Scale(&cam_dir, ahead, &cam_dir);
    PFM_Vec3_Add(&cam_pos, &cam_dir, out_centre);
    return radius;
}

static void light_view(const vec3_t *origin, const vec3_t *dir, const vec3_t *up, mat4x4_t *out)
{
    vec3_t from = *origin, along = *dir, upward = *up, target;
    PFM_Vec3_Add(&from, &along, &target);
    PFM_Mat4x4_MakeLookAt(&from, &target, &upward, out);
}

/* Hold the map's texels to the same spots of the world as the camera moves, or
 * shadow edges shimmer. The extents are stepped so that the size of a texel
 * does not drift with them, and the light then moves sideways by under a texel
 * to put the world's origin on a texel corner.
 */
static void fit_hold_texels(struct light_frustum_fit *fit)
{
    fit->half_x = ceil(fit->half_x / SHADOW_EXTENT_STEP) * SHADOW_EXTENT_STEP;
    fit->half_y = ceil(fit->half_y / SHADOW_EXTENT_STEP) * SHADOW_EXTENT_STEP;

    vec3_t side, upward, delta;
    PFM_Vec3_Cross(&fit->dir, &fit->up, &side);
    PFM_Vec3_Normal(&side, &side);
    PFM_Vec3_Cross(&side, &fit->dir, &upward);

    float texel_x = 2.0f * fit->half_x / CONFIG_SHADOW_MAP_RES;
    float texel_y = 2.0f * fit->half_y / CONFIG_SHADOW_MAP_RES;
    float along_x = PFM_Vec3_Dot(&fit->origin, &side);
    float along_y = PFM_Vec3_Dot(&fit->origin, &upward);

    PFM_Vec3_Scale(&side, roundf(along_x / texel_x) * texel_x - along_x, &delta);
    PFM_Vec3_Add(&fit->origin, &delta, &fit->origin);
    PFM_Vec3_Scale(&upward, roundf(along_y / texel_y) * texel_y - along_y, &delta);
    PFM_Vec3_Add(&fit->origin, &delta, &fit->origin);

    light_view(&fit->origin, &fit->dir, &fit->up, &fit->view);
}

/* Fitted to the ground in view, as a camera that looks down on it sees little
 * of it and gets the sharpest shadows so.
 */
static void fit_to_ground(const struct camera *cam, const vec3_t footprint[4], struct light_frustum_fit *fit)
{
    vec3_t cam_pos = Camera_GetPos(cam);
    vec3_t cam_dir = Camera_GetDir(cam);

    float t = cam_pos.y / cam_dir.y;
    vec3_t cam_ray_ground_isec = (vec3_t){cam_pos.x - t * cam_dir.x, 0.0f, cam_pos.z - t * cam_dir.z};

    /* Since, for shadow mapping, we treat our light source as a directional light,
     * we only care about direction of the light rays, not the absolute position of
     * the light source. Thus, we render the shadow map from a fixed height, looking
     * at the position where the camera ray intersects the ground plane.
     */
    t = fabs((cam_pos.y + LIGHT_EXTRA_HEIGHT) / fit->dir.y);
    vec3_t delta;
    PFM_Vec3_Scale(&fit->dir, -t, &delta);
    PFM_Vec3_Add(&cam_ray_ground_isec, &delta, &fit->origin);
    light_view(&fit->origin, &fit->dir, &fit->up, &fit->view);

    float min_d = 1e30f, max_d = 0.0f;
    fit->half_x = fit->half_y = 0.0f;
    for(int i = 0; i < 4; i++) {
        vec4_t world = (vec4_t){footprint[i].x, footprint[i].y, footprint[i].z, 1.0f};
        vec4_t ls;
        PFM_Mat4x4_Mult4x1(&fit->view, &world, &ls);
        fit->half_x = fmax(fit->half_x, fabs(ls.x));
        fit->half_y = fmax(fit->half_y, fabs(ls.y));
        /* The light looks down -Z in view space, so distance along the light
         * direction is -ls.z. */
        min_d = fmin(min_d, -ls.z);
        max_d = fmax(max_d, -ls.z);
    }
    fit->half_x = fmin(fit->half_x + SHADOW_XY_BUFFER, CONFIG_SHADOW_MAX_EXTENT);
    fit->half_y = fmin(fit->half_y + SHADOW_XY_BUFFER, CONFIG_SHADOW_MAX_EXTENT);
    fit->near_d = fmax(1.0f, min_d - SHADOW_DEPTH_BUFFER);
    fit->far_d  = fmin(max_d + SHADOW_DEPTH_BUFFER, CONFIG_SHADOW_DRAWDIST);
}

static void fit_to_sphere(vec3_t centre, float radius, struct light_frustum_fit *fit)
{
    vec3_t delta;
    PFM_Vec3_Scale(&fit->dir, -(radius + SHADOW_CASTER_DEPTH), &delta);
    PFM_Vec3_Add(&centre, &delta, &fit->origin);

    fit->half_x = fit->half_y = radius;
    fit->near_d = 1.0f;
    fit->far_d = (2.0f * radius + SHADOW_CASTER_DEPTH) / SHADOW_USED_DEPTH;
}

static struct light_frustum_fit make_light_fit(vec3_t light_pos, const struct camera *cam)
{
    struct light_frustum_fit ret = {0};
    PFM_Vec3_Normal(&light_pos, &ret.dir);
    PFM_Vec3_Scale(&ret.dir, -1.0f, &ret.dir);

    vec3_t right = (vec3_t){-1.0f, 0.0f, 0.0f};
    PFM_Vec3_Cross(&ret.dir, &right, &ret.up);
    PFM_Vec3_Normal(&ret.up, &ret.up);

    struct frustum frust;
    Camera_MakeFrustum(cam, &frust);

    vec3_t footprint[4];
    const float farthest = cam_ground_footprint(cam, &frust, footprint);

    if(Camera_GetProjection(cam) == CAM_PROJ_ORTHOGRAPHIC) {
        fit_to_ground(cam, footprint, &ret);
    }else{
        vec3_t centre;
        const float radius = cam_view_sphere(cam, &frust, &centre);
        const bool looks_down = (farthest <= shadow_dist(cam));
        if(looks_down) {
            fit_to_ground(cam, footprint, &ret);
        }
        /* Towards the horizon the ground in view has no end, and what it is
         * fitted to runs off with the smallest turn of the camera
         */
        if(!looks_down || fmax(ret.half_x, ret.half_y) > radius) {
            fit_to_sphere(centre, radius, &ret);
        }
    }
    fit_hold_texels(&ret);
    return ret;
}

static void make_depth_target(GLuint *out_fbo, GLuint *out_tex)
{
    glGenTextures(1, out_tex);
    glBindTexture(GL_TEXTURE_2D, *out_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32, 
                 CONFIG_SHADOW_MAP_RES, CONFIG_SHADOW_MAP_RES, 
                 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
    /* Don't enable deptph comparisons as we will use a sampler2D and 
     * manually perform comparison and filtering in the shader.
     */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    GLint old;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old);

    glGenFramebuffers(1, out_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, *out_fbo);

    glFramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, *out_tex, 0);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    glBindFramebuffer(GL_FRAMEBUFFER, old);
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void R_GL_InitShadows(void)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    make_depth_target(&s_depth_map_FBO, &s_depth_map_tex);
    s_sampled_tex = s_depth_map_tex;

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DepthPassBegin(const vec3_t *light_pos, const struct camera *cam)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    GL_PERF_PUSH_GROUP(0, "depth pass");

    assert(!s_depth_pass_active);
    s_depth_pass_active = true;

    glGetIntegerv(GL_VIEWPORT, s_saved.viewport);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &s_saved.fb);

    struct light_frustum_fit fit = make_light_fit(*light_pos, cam);

    mat4x4_t light_proj;
    PFM_Mat4x4_MakeOrthographic(-fit.half_x, fit.half_x,
        fit.half_y, -fit.half_y, fit.near_d, fit.far_d, &light_proj);

    mat4x4_t light_space_trans;
    PFM_Mat4x4_Mult4x4(&light_proj, &fit.view, &light_space_trans);
    R_GL_SetLightSpaceTrans(&light_space_trans);

    R_GL_StateSet(GL_U_SHADOW_BIAS, (struct uval){
        .type = UTYPE_FLOAT,
        .val.as_float = SHADOW_BIAS / (fit.far_d - fit.near_d)
    });
    /* An orthographic camera's distance from the ground says nothing of how
     * large it shows */
    const float fade_end = (Camera_GetProjection(cam) == CAM_PROJ_ORTHOGRAPHIC) ? 1e8f : shadow_dist(cam);
    R_GL_StateSet(GL_U_SHADOW_FADE, (struct uval){
        .type = UTYPE_VEC2,
        .val.as_vec2 = (vec2_t){fade_end * SHADOW_FADE_START, fade_end}
    });

    glViewport(0, 0, CONFIG_SHADOW_MAP_RES, CONFIG_SHADOW_MAP_RES);
    glBindFramebuffer(GL_FRAMEBUFFER, s_depth_map_FBO);
    glClear(GL_DEPTH_BUFFER_BIT);
    glCullFace(GL_FRONT);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

/* A depth pass with a caller-supplied light-space transform, for offscreen
 * bakes that fit the light frustum to a single model rather than to the
 * camera's visible area.
 */
void R_GL_DepthPassBeginCustom(const mat4x4_t *light_space_trans)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    GL_PERF_PUSH_GROUP(0, "depth pass");

    assert(!s_depth_pass_active);
    s_depth_pass_active = true;

    glGetIntegerv(GL_VIEWPORT, s_saved.viewport);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &s_saved.fb);

    R_GL_SetLightSpaceTrans(light_space_trans);

    if(!s_bake_map_FBO) {
        make_depth_target(&s_bake_map_FBO, &s_bake_map_tex);
    }
    s_sampled_tex = s_bake_map_tex;

    glViewport(0, 0, CONFIG_SHADOW_MAP_RES, CONFIG_SHADOW_MAP_RES);
    glBindFramebuffer(GL_FRAMEBUFFER, s_bake_map_FBO);
    glClear(GL_DEPTH_BUFFER_BIT);
    glCullFace(GL_FRONT);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

/* A depth pass into a caller-owned framebuffer of the given square size,
 * which leaves the shadow map the shaders sample untouched.
 */
void R_GL_DepthPassBeginTarget(const mat4x4_t *light_space_trans, unsigned int fb, int res)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    GL_PERF_PUSH_GROUP(0, "depth pass");

    assert(!s_depth_pass_active);
    s_depth_pass_active = true;

    glGetIntegerv(GL_VIEWPORT, s_saved.viewport);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &s_saved.fb);

    R_GL_SetLightSpaceTrans(light_space_trans);

    glViewport(0, 0, res, res);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glClear(GL_DEPTH_BUFFER_BIT);
    glCullFace(GL_FRONT);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DepthPassEnd(void)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    assert(s_depth_pass_active);
    s_depth_pass_active = false;

    glViewport(s_saved.viewport[0], s_saved.viewport[1], s_saved.viewport[2], s_saved.viewport[3]);
    glBindFramebuffer(GL_FRAMEBUFFER, s_saved.fb);
    glCullFace(GL_BACK);

    GL_PERF_POP_GROUP();
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_RenderDepthMap(const void *render_private, mat4x4_t *model)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    assert(s_depth_pass_active);

    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });

    const struct render_private *priv = render_private;
    R_GL_CALL(R_GL_Shader_InstallProg(priv->shader_prog_dp));
    R_GL_CALL(R_GL_AnimBindPoseBuff());

    GLint first = 0;
    if(priv->mesh.type == MESH_TYPE_BATCHED_INDIRECT) {
        first = R_GL_Batch_MeshBindVAO(priv);
    }else{
        R_GL_CALL(glBindVertexArray(priv->mesh.VAO));
    }
    R_GL_CALL(glDrawArrays(GL_TRIANGLES, first, priv->mesh.num_verts));

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_ShadowMapBind(void)
{
    R_GL_StateSet(GL_U_SHADOW_MAP, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = SHADOW_MAP_TUNIT - GL_TEXTURE0
    });
    R_GL_StateInstall(GL_U_SHADOW_MAP, R_GL_Shader_GetCurrActive());
    glActiveTexture(SHADOW_MAP_TUNIT);
    glBindTexture(GL_TEXTURE_2D, s_sampled_tex);
    GL_ASSERT_OK();
}

void R_GL_ShadowMapUseScene(void)
{
    s_sampled_tex = s_depth_map_tex;
}

void R_GL_SetShadowsEnabled(const bool *on)
{
    R_GL_StateSet(GL_U_SHADOWS_ON, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = *on
    });
}

void R_LightVisibilityFrustum(const struct camera *cam, vec3_t light_pos, struct frustum *out)
{
    /* The set of shadow casters is exactly the geometry inside the light's
     * orthographic frustum, so cull against the same box the depth pass uses. */
    struct light_frustum_fit fit = make_light_fit(light_pos, cam);
    C_MakeFrustumOrthographic(fit.origin, fit.up, fit.dir,
        fit.half_x, fit.half_y, fit.near_d, fit.far_d, out);
}

