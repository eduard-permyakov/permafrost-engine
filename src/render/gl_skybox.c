/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2024 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_RENDER_GL_SKYBOX

#include "gl_render.h"
#include "gl_assert.h"

#define GPU_MEM_FILE_SYS GPU_MEM_SYS_GL_SKYBOX
#include "gl_mem.h"
#include "gl_shader.h"
#include "gl_perf.h"
#include "gl_state.h"
#include "gl_haze.h"
#include "../main.h"
#include "../camera/public/camera.h"
#include "../config.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/stb_image.h"

#include <GL/glew.h>
#include <assert.h>
#include <string.h>
#include <math.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_SKYBOX)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_SKYBOX)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_SKYBOX)


#define ARR_SIZE(a)     (sizeof(a)/sizeof(a[0]))
#define MAX(a, b)       ((a) > (b) ? (a) : (b))
#define MIN(a, b)       ((a) < (b) ? (a) : (b))

#define HORIZON_DIM     (256)
/* How far up from the horizon its colours are taken, in degrees */
#define HORIZON_HEIGHT  (10)
/* What the colours are blurred over, to either side: 45 degrees */
#define HORIZON_BLUR    (32)

struct skybox{
    GLuint cubemap;
    /* The colours of the horizon by direction, over a row of their average */
    GLuint horizon;
    bool   has_horizon;
    GLuint VAO;
    GLuint VBO;
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static struct skybox s_skybox;

static const vec3_t s_cube_verts[] = {
    { 10.0f,  10.0f, -10.0f},
    { 10.0f, -10.0f, -10.0f},
    {-10.0f, -10.0f, -10.0f},
    {-10.0f, -10.0f, -10.0f},
    {-10.0f,  10.0f, -10.0f},
    { 10.0f,  10.0f, -10.0f},

    { 10.0f, -10.0f,  10.0f},
    { 10.0f, -10.0f, -10.0f},
    { 10.0f,  10.0f, -10.0f},
    { 10.0f,  10.0f, -10.0f},
    { 10.0f,  10.0f,  10.0f},
    { 10.0f, -10.0f,  10.0f},

    {-10.0f, -10.0f, -10.0f},
    {-10.0f, -10.0f,  10.0f},
    {-10.0f,  10.0f,  10.0f},
    {-10.0f,  10.0f,  10.0f},
    {-10.0f,  10.0f, -10.0f},
    {-10.0f, -10.0f, -10.0f},

    { 10.0f, -10.0f,  10.0f},
    { 10.0f,  10.0f,  10.0f},
    {-10.0f,  10.0f,  10.0f},
    {-10.0f,  10.0f,  10.0f},
    {-10.0f, -10.0f,  10.0f},
    { 10.0f, -10.0f,  10.0f},

    { 10.0f,  10.0f, -10.0f},
    {-10.0f,  10.0f, -10.0f},
    {-10.0f,  10.0f,  10.0f},
    {-10.0f,  10.0f,  10.0f},
    { 10.0f,  10.0f,  10.0f},
    { 10.0f,  10.0f, -10.0f},

    { 10.0f, -10.0f, -10.0f},
    { 10.0f, -10.0f,  10.0f},
    {-10.0f, -10.0f, -10.0f},
    {-10.0f, -10.0f, -10.0f},
    { 10.0f, -10.0f,  10.0f},
    {-10.0f, -10.0f,  10.0f}
};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

/* Adds up the colours in the directions along the horizon that fall on a face */
static void horizon_read(const unsigned char *data, int dim, int nchannels, GLuint target,
                         vec3_t out[HORIZON_DIM])
{
    for(int i = 0; i < HORIZON_DIM; i++) {

        float angle = (i + 0.5f) / HORIZON_DIM * 2.0f * M_PI;
        float x = cos(angle), z = sin(angle);
        bool along_x = fabsf(x) > fabsf(z);

        GLuint face = along_x ? (x > 0.0f ? GL_TEXTURE_CUBE_MAP_POSITIVE_X : GL_TEXTURE_CUBE_MAP_NEGATIVE_X)
                              : (z > 0.0f ? GL_TEXTURE_CUBE_MAP_POSITIVE_Z : GL_TEXTURE_CUBE_MAP_NEGATIVE_Z);
        if(face != target)
            continue;

        float major = along_x ? fabsf(x) : fabsf(z);
        float across = along_x ? (x > 0.0f ? -z : z) : (z > 0.0f ? x : -x);
        int col = MIN((across / major + 1.0f) / 2.0f * dim, dim - 1);

        vec3_t sum = {0};
        for(int deg = 0; deg < HORIZON_HEIGHT; deg++) {
            float up = tan(DEG_TO_RAD(deg + 0.5f));
            int row = MIN((-up / major + 1.0f) / 2.0f * dim, dim - 1);
            const unsigned char *px = data + ((size_t)row * dim + col) * nchannels;
            vec3_t color = {px[0] / 255.0f, px[1] / 255.0f, px[2] / 255.0f};
            PFM_Vec3_Add(&sum, &color, &sum);
        }
        PFM_Vec3_Scale(&sum, 1.0f / HORIZON_HEIGHT, &out[i]);
    }
}

static void horizon_load(const vec3_t colors[HORIZON_DIM])
{
    vec3_t rows[2][HORIZON_DIM];
    vec3_t average = {0};

    for(int i = 0; i < HORIZON_DIM; i++) {
        vec3_t sum = {0};
        float total = 0.0f;
        for(int j = -HORIZON_BLUR; j <= HORIZON_BLUR; j++) {
            float weight = HORIZON_BLUR + 1 - abs(j);
            vec3_t color = colors[(i + j + HORIZON_DIM) % HORIZON_DIM];
            PFM_Vec3_Scale(&color, weight, &color);
            PFM_Vec3_Add(&sum, &color, &sum);
            total += weight;
        }
        PFM_Vec3_Scale(&sum, 1.0f / total, &rows[0][i]);
        PFM_Vec3_Add(&average, &rows[0][i], &average);
    }
    PFM_Vec3_Scale(&average, 1.0f / HORIZON_DIM, &average);
    for(int i = 0; i < HORIZON_DIM; i++) {
        rows[1][i] = average;
    }

    glGenTextures(1, &s_skybox.horizon);
    glBindTexture(GL_TEXTURE_2D, s_skybox.horizon);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB16F, HORIZON_DIM, 2, 0, GL_RGB, GL_FLOAT, rows);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void R_GL_SkyboxLoad(const char *dir, const char *extension)
{
    ASSERT_IN_RENDER_THREAD();

    glGenTextures(1, &s_skybox.cubemap);
    glBindTexture(GL_TEXTURE_CUBE_MAP, s_skybox.cubemap);

    const struct face{
        const char *name;
        GLuint target;
    }faces[6] = {
        {"right",   GL_TEXTURE_CUBE_MAP_POSITIVE_X},
        {"left",    GL_TEXTURE_CUBE_MAP_NEGATIVE_X},
        {"top",     GL_TEXTURE_CUBE_MAP_POSITIVE_Y},
        {"bottom",  GL_TEXTURE_CUBE_MAP_NEGATIVE_Y},
        {"back",    GL_TEXTURE_CUBE_MAP_POSITIVE_Z},
        {"front",   GL_TEXTURE_CUBE_MAP_NEGATIVE_Z}
    };

    vec3_t horizon[HORIZON_DIM] = {0};
    s_skybox.has_horizon = true;

    for(int i = 0; i < ARR_SIZE(faces); i++) {

        char filename[256];
        pf_snprintf(filename, sizeof(filename), "%s/%s/%s.%s",
            g_basepath, dir, faces[i].name, extension);

        int width, height, nr_channels;
        static const unsigned char black[3] = {0};
        bool loaded = true;
        const unsigned char *data = stbi_load(filename, &width, &height, &nr_channels, 0);
        if(!data) {
            data = black;
            width = 1;
            height = 1;
            nr_channels = 3;
            loaded = false;
        }
        GLuint format = (nr_channels == 4) ? GL_RGBA : GL_RGB;
        glTexImage2D(faces[i].target, 0, format, width, height, 0, 
            format, GL_UNSIGNED_BYTE, data);
        if(loaded && width == height && nr_channels >= 3) {
            horizon_read(data, width, nr_channels, faces[i].target, horizon);
        }else{
            s_skybox.has_horizon = false;
        }
        if(loaded) {
            stbi_image_free((void*)data);
        }
    }

    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);  

    glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);

    horizon_load(horizon);

    /* Generate cube mesh */
    glGenVertexArrays(1, &s_skybox.VAO);
    glBindVertexArray(s_skybox.VAO);

    glGenBuffers(1, &s_skybox.VBO);
    glBindBuffer(GL_ARRAY_BUFFER, s_skybox.VBO);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);

    size_t buffsize = sizeof(s_cube_verts);
    glBufferData(GL_ARRAY_BUFFER, buffsize, s_cube_verts, GL_STATIC_DRAW);

    GL_ASSERT_OK();
}

void R_GL_SkyboxBind(void)
{
    ASSERT_IN_RENDER_THREAD();

    glActiveTexture(SKYBOX_TUNIT);
    glBindTexture(GL_TEXTURE_CUBE_MAP, s_skybox.cubemap);

    GL_ASSERT_OK();
}

bool R_GL_SkyboxHasHorizon(void)
{
    return s_skybox.has_horizon;
}

void R_GL_SkyboxBindHorizon(void)
{
    ASSERT_IN_RENDER_THREAD();

    glActiveTexture(HORIZON_TUNIT);
    glBindTexture(GL_TEXTURE_2D, s_skybox.horizon);

    GL_ASSERT_OK();
}

void R_GL_DrawSkybox(const struct camera *cam)
{
    ASSERT_IN_RENDER_THREAD();
    GL_PERF_PUSH_GROUP(0, "skybox");

    mat4x4_t view_mat;
    Camera_MakeViewMat(cam, &view_mat);

    mat4x4_t identity;
    PFM_Mat4x4_Identity(&identity);

    /* Remove the translation component from the view matrix */
    mat4x4_t view_dir_mat;
    view_dir_mat = (mat4x4_t){
        .cols[0][0] = view_mat.cols[0][0],   
        .cols[1][0] = view_mat.cols[1][0],    
        .cols[2][0] = view_mat.cols[2][0],    
        .cols[3][0] = 0,

        .cols[0][1] = view_mat.cols[0][1],   
        .cols[1][1] = view_mat.cols[1][1],    
        .cols[2][1] = view_mat.cols[2][1],    
        .cols[3][1] = 0,

        .cols[0][2] = view_mat.cols[0][2],   
        .cols[1][2] = view_mat.cols[1][2],    
        .cols[2][2] = view_mat.cols[2][2],    
        .cols[3][2] = 0,

        .cols[0][3] = 0,                     
        .cols[1][3] = 0,                      
        .cols[2][3] = 0,                      
        .cols[3][3] = 1
    };

    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = identity
    });

    R_GL_StateSet(GL_U_VIEW_ROT_MAT, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = view_dir_mat
    });

    /* Always draw the skybox with a perspective projection: an orthographic
     * projection has no vanishing point. */
    struct uval saved_proj;
    R_GL_StateGet(GL_U_PROJECTION, &saved_proj);

    int w, h;
    Engine_WinDrawableSize(&w, &h);
    mat4x4_t proj;
    PFM_Mat4x4_MakePerspective(CAM_FOV_RAD, ((GLfloat)w)/h, CAM_Z_NEAR_DIST, CONFIG_DRAWDIST, &proj);
    R_GL_StateSet(GL_U_PROJECTION, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = proj
    });

    GLint old_cull_face_mode;
    glGetIntegerv(GL_CULL_FACE_MODE, &old_cull_face_mode);
    GLint old_depth_func_mode;
    glGetIntegerv(GL_DEPTH_FUNC, &old_depth_func_mode);

    glCullFace(GL_FRONT);
    glDepthFunc(GL_LEQUAL);

    /* Its depth comes out just short of the cleared one in places, which would
     * pass for something in front of the sky
     */
    glDepthMask(GL_FALSE);

    R_GL_Haze_SetUniforms(true);
    R_GL_Shader_Install("skybox");
    glBindVertexArray(s_skybox.VAO);
    glDrawArrays(GL_TRIANGLES, 0, 36);

    glDepthMask(GL_TRUE);

    glDepthFunc(old_depth_func_mode);
    glCullFace(old_cull_face_mode);

    R_GL_StateSet(GL_U_PROJECTION, saved_proj);

    GL_PERF_POP_GROUP();
    GL_ASSERT_OK();
}

void R_GL_DrawSkyboxScaled(const struct camera *cam, float *map_width, float *map_height)
{
    ASSERT_IN_RENDER_THREAD();
    GL_PERF_PUSH_GROUP(0, "skybox");

    float scale = MAX(*map_width, *map_height) / (10.0f * 2.0f);
    mat4x4_t model;
    PFM_Mat4x4_MakeScale(scale, scale, scale, &model);

    mat4x4_t view;
    Camera_MakeViewMat(cam, &view);

    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = model
    });

    R_GL_StateSet(GL_U_VIEW_ROT_MAT, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = view
    });

    GLint old_cull_face_mode;
    glGetIntegerv(GL_CULL_FACE_MODE, &old_cull_face_mode);
    GLint old_depth_func_mode;
    glGetIntegerv(GL_DEPTH_FUNC, &old_depth_func_mode);

    glCullFace(GL_FRONT);
    glDepthFunc(GL_LEQUAL);

    R_GL_Haze_SetUniforms(false);
    R_GL_Shader_Install("skybox");
    glBindVertexArray(s_skybox.VAO);
    glDrawArrays(GL_TRIANGLES, 0, 36);

    glDepthFunc(old_depth_func_mode);
    glCullFace(old_cull_face_mode);

    GL_PERF_POP_GROUP();
    GL_ASSERT_OK();
}

void R_GL_SkyboxFree(void)
{
    ASSERT_IN_RENDER_THREAD();

    glDeleteTextures(1, &s_skybox.cubemap);
    glDeleteTextures(1, &s_skybox.horizon);
    glDeleteVertexArrays(1, &s_skybox.VAO);
    glDeleteBuffers(1, &s_skybox.VBO);

    GL_ASSERT_OK();
}

