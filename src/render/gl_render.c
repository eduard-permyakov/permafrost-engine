/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2017-2026 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_RENDER_GL_RENDER

#include "render_private.h"
#include "gl_render.h"
#include "gl_mesh.h"
#include "gl_vertex.h"
#include "gl_shader.h"
#include "gl_material.h"
#include "../lib/public/pf_outfile.h"
#include "gl_assert.h"

#define GPU_MEM_FILE_SYS GPU_MEM_SYS_GL_RENDER
#include "gl_mem.h"
#include "gl_perf.h"
#include "gl_state.h"
#include "gl_texture.h"
#include "gl_anim.h"
#include "gl_batch.h"
#include "gl_swapchain.h"
#include "public/render.h"
#include "../entity.h"
#include "../camera/public/camera.h"
#include "../config.h"
#include "../anim/public/skeleton.h"
#include "../anim/public/anim.h"
#include "../map/public/map.h"
#include "../perf/public/mem.h"
#include "../lib/public/pf_string.h"
#include "../ui/public/ui.h"
#include "../main.h"
#include "../ui/public/loading_screen.h"

#include <GL/glew.h>

#include <stdlib.h>
#include <stddef.h>
#include <assert.h>
#include <string.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_RENDER)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_RENDER)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_RENDER)


#define EPSILON                     (1.0f/1024)
/* The points about a selection ring, and the vertices of its strip */
#define RING_SAMPLES                (24)
#define RING_VERTS                  (RING_SAMPLES * 2 + 2)
#define ARR_SIZE(a)                 (sizeof(a)/sizeof(a[0]))
#define MAX(a, b)                   ((a) > (b) ? (a) : (b))
#define MIN(a, b)                   ((a) < (b) ? (a) : (b))
#define BG_CLR                      ((GLfloat[4]){200/256.0f, 215/256.0f, 215/256.0f, 1.0f})
#define MODEL_TEX_DIM               (256)
#define CHUNK_TILES                 (TILES_PER_CHUNK_WIDTH * TILES_PER_CHUNK_HEIGHT)
#define CHUNK_WALL_INDICES          (CHUNK_TILES * 4 * VERTS_PER_SIDE_FACE)
#define CHUNK_TOP_INDICES           (CHUNK_TILES * VERTS_PER_TOP_FACE)

struct overlay_mesh{
    GLuint VAO, VBO;
    size_t ntri_verts, nline_verts;
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

/* Shared by every chunk VAO: all the tiles' wall vertices, then all the tiles'
 * top-face vertices, so the two sets can be drawn with different programs.
 */
static GLuint s_chunk_ebo;
static GLint  s_terrain_baked_prog = -1;
/* Meshes laid over the map that stay on the GPU until they are set again */
static struct overlay_mesh s_overlay_meshes[MAP_OVERLAY_MESHES];

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static float overlay_line_width(int slot)
{
    return (slot == MAP_OVERLAY_MESH_GRID) ? 1.0f : 3.0f;
}

static void init_shader_progs(struct render_private *priv, const char *shader)
{
    priv->shader_prog = R_GL_Shader_GetProgForName(shader);
    if(strstr(shader, "animated")) {
        priv->shader_prog_dp = R_GL_Shader_GetProgForName("mesh.animated.depth");
    }else {
        priv->shader_prog_dp = R_GL_Shader_GetProgForName("mesh.static.depth");
    }
    assert(priv->shader_prog != -1 && priv->shader_prog_dp != -1);
}

/* Must be called with the chunk's VAO bound: the element buffer binding is VAO
 * state, and the buffer itself is created the first time it is needed.
 */
static void chunk_ebo_bind(void)
{
    if(s_chunk_ebo) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_chunk_ebo);
        return;
    }

    GLushort *indices = PF_MALLOC((CHUNK_WALL_INDICES + CHUNK_TOP_INDICES) * sizeof(GLushort));
    if(!indices)
        return;

    for(int t = 0; t < CHUNK_TILES; t++) {
        for(int i = 0; i < 4 * VERTS_PER_SIDE_FACE; i++) {
            indices[t * 4 * VERTS_PER_SIDE_FACE + i] = t * VERTS_PER_TILE + i;
        }
        for(int i = 0; i < VERTS_PER_TOP_FACE; i++) {
            indices[CHUNK_WALL_INDICES + t * VERTS_PER_TOP_FACE + i]
                = t * VERTS_PER_TILE + 4 * VERTS_PER_SIDE_FACE + i;
        }
    }

    glGenBuffers(1, &s_chunk_ebo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_chunk_ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (CHUNK_WALL_INDICES + CHUNK_TOP_INDICES) * sizeof(GLushort),
        indices, GL_STATIC_DRAW);
    PF_FREE(indices);
}

static GLuint terrain_baked_prog(void)
{
    if(s_terrain_baked_prog == -1) {
        s_terrain_baked_prog = R_GL_Shader_GetProgForName("terrain-baked");
        assert(s_terrain_baked_prog != -1);
    }
    return s_terrain_baked_prog;
}

static void chunk_tile_attrs_bind(const struct render_private *priv)
{
    R_GL_StateSet(GL_U_TILE_ATTRS, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = TILE_ATTRS_TUNIT - GL_TEXTURE0
    });
    glActiveTexture(TILE_ATTRS_TUNIT);
    glBindTexture(GL_TEXTURE_BUFFER, priv->mesh.tile_attrs_tex);
}

static void chunk_draw_tops(const struct render_private *priv, const mat4x4_t *model, GLuint prog)
{
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });
    chunk_tile_attrs_bind(priv);
    R_GL_Shader_InstallProg(prog);
    R_GL_ShadowMapBind();

    glBindVertexArray(priv->mesh.VAO);
    glDrawElements(GL_TRIANGLES, CHUNK_TOP_INDICES, GL_UNSIGNED_SHORT,
        (void*)(CHUNK_WALL_INDICES * sizeof(GLushort)));
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void R_GL_InitObject(struct render_private *priv, const char *shader, const struct vertex *vbuff)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    init_shader_progs(priv, shader);

    /* Entity meshes keep their single copy of the vertex and texture data in
     * the shared batch storage; they are never given their own VBO/VAO. */
    priv->mesh.type = MESH_TYPE_BATCHED_INDIRECT;
    bool ok = R_GL_Batch_AppendMesh(priv, vbuff);
    assert(ok);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_LoadingScreenPushModel(const char *name)
{
    UI_LoadingScreen_PushRenderStatus("Loading model: %s", name);
    R_Yield();
}

void R_GL_LoadingScreenPopModel(void)
{
    UI_LoadingScreen_PopRenderStatus();
}

void R_GL_InitChunk(struct render_private *priv, const char *shader, const struct terrain_vert *vbuff)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    struct mesh *mesh = &priv->mesh;

    init_shader_progs(priv, shader);

    mesh->type = MESH_TYPE_NORMAL;
    glGenVertexArrays(1, &mesh->VAO);
    glBindVertexArray(mesh->VAO);

    glGenBuffers(1, &mesh->VBO);
    glBindBuffer(GL_ARRAY_BUFFER, mesh->VBO);
    glBufferData(GL_ARRAY_BUFFER, mesh->num_verts * priv->vertex_stride, NULL, GL_STATIC_DRAW);

    /* Attribute 0 - position */
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, priv->vertex_stride, (void*)0);
    glEnableVertexAttribArray(0);

    assert(sizeof(struct terrain_tile_attrs) == TILE_ATTR_TEXELS * 16);
    glGenBuffers(1, &mesh->tile_attrs_buff);
    glBindBuffer(GL_TEXTURE_BUFFER, mesh->tile_attrs_buff);
    glBufferData(GL_TEXTURE_BUFFER, CHUNK_TILES * sizeof(struct terrain_tile_attrs), NULL, GL_STATIC_DRAW);

    glGenTextures(1, &mesh->tile_attrs_tex);
    glActiveTexture(TILE_ATTRS_TUNIT);
    glBindTexture(GL_TEXTURE_BUFFER, mesh->tile_attrs_tex);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32I, mesh->tile_attrs_buff);

    assert(mesh->num_verts == CHUNK_TILES * VERTS_PER_TILE);
    chunk_ebo_bind();

    glBindVertexArray(0);
    R_GL_TileUpload(priv, vbuff, 0, CHUNK_TILES);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_FreeChunk(const struct mesh *mesh)
{
    ASSERT_IN_RENDER_THREAD();

    glDeleteVertexArrays(1, &mesh->VAO);
    glDeleteBuffers(1, &mesh->VBO);
    glDeleteTextures(1, &mesh->tile_attrs_tex);
    glDeleteBuffers(1, &mesh->tile_attrs_buff);
}

void R_GL_Draw(const void *render_private, mat4x4_t *model, const bool *translucent)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    const struct render_private *priv = render_private;

    if(*translucent) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR);
        glDepthMask(GL_FALSE);
    }

    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });

    R_GL_StateSetComposite(GL_U_MATERIALS, (struct mdesc[]){
        { "ambient_intensity",   UTYPE_FLOAT,    offsetof(struct material, ambient_intensity) },
        { "diffuse_clr",         UTYPE_VEC3,     offsetof(struct material, diffuse_clr)       },
        { "specular_clr",        UTYPE_VEC3,     offsetof(struct material, specular_clr)      },
        { "tex_array",           UTYPE_INT,      offsetof(struct material, tex_arr_idx)       },
        { "tex_slot",            UTYPE_INT,      offsetof(struct material, tex_slot)          },
        {0}
    }, sizeof(struct material), priv->num_materials, priv->materials);

    if(priv->mesh.type == MESH_TYPE_NORMAL) {
        chunk_tile_attrs_bind(priv);
    }
    R_GL_Shader_InstallProg(priv->shader_prog);

    R_GL_ShadowMapBind();
    R_GL_AnimBindPoseBuff();
    
    GLint first = 0;
    if(priv->mesh.type == MESH_TYPE_BATCHED_INDIRECT) {
        R_GL_Batch_MeshBindTextures(priv, priv->shader_prog);
        first = R_GL_Batch_MeshBindVAO(priv);
    }else{
        glBindVertexArray(priv->mesh.VAO);
    }
    glDrawArrays(GL_TRIANGLES, first, priv->mesh.num_verts);

    if(*translucent) {
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawChunkBaked(const void *render_private, mat4x4_t *model,
                         const int *layer, const vec4_t *xform)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    R_GL_StateSet(GL_U_BAKE_LAYER, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = *layer
    });
    R_GL_StateSet(GL_U_BAKE_XFORM, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = *xform
    });
    chunk_draw_tops(render_private, model, terrain_baked_prog());

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawChunkWalls(const void *render_private, mat4x4_t *model)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    const struct render_private *priv = render_private;

    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });
    chunk_tile_attrs_bind(priv);
    R_GL_Shader_InstallProg(priv->shader_prog);
    R_GL_ShadowMapBind();

    glBindVertexArray(priv->mesh.VAO);
    glDrawElements(GL_TRIANGLES, CHUNK_WALL_INDICES, GL_UNSIGNED_SHORT, (void*)0);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawChunkTops(const struct render_private *priv, const mat4x4_t *model, GLuint prog)
{
    ASSERT_IN_RENDER_THREAD();
    chunk_draw_tops(priv, model, prog);
    GL_ASSERT_OK();
}

void R_GL_DrawChunkWith(const struct render_private *priv, const mat4x4_t *model, GLuint prog)
{
    ASSERT_IN_RENDER_THREAD();
    chunk_draw_tops(priv, model, prog);
    glDrawElements(GL_TRIANGLES, CHUNK_WALL_INDICES, GL_UNSIGNED_SHORT, (void*)0);
    GL_ASSERT_OK();
}

void R_GL_BeginFrame(void)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    R_GL_SwapchainAcquireNext();

    glClearColor(0.2f, 0.3f, 0.3f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);

    GL_PERF_RETURN_VOID();
}

void R_GL_EndFrame(void)
{
    R_GL_SwapchainFinishCommands();
}

void R_GL_SetViewMatAndPos(const mat4x4_t *view, const vec3_t *pos)
{
    ASSERT_IN_RENDER_THREAD();

    R_GL_StateSet(GL_U_VIEW, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *view
    });
    R_GL_StateSet(GL_U_VIEW_POS, (struct uval){
        .type = UTYPE_VEC3,
        .val.as_vec3 = *pos
    });
}

void R_GL_SetProj(const mat4x4_t *proj)
{
    ASSERT_IN_RENDER_THREAD();

    R_GL_StateSet(GL_U_PROJECTION, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *proj
    });
}

void R_GL_SetLightSpaceTrans(const mat4x4_t *trans)
{
    ASSERT_IN_RENDER_THREAD();

    R_GL_StateSet(GL_U_LS_TRANS, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *trans
    });
}

void R_GL_SetClipPlane(const vec4_t plane_eq)
{
    ASSERT_IN_RENDER_THREAD();

    R_GL_StateSet(GL_U_CLIP_PLANE0, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = plane_eq
    });
}

void R_GL_SetAmbientLightColor(const vec3_t *color)
{
    ASSERT_IN_RENDER_THREAD();

    R_GL_StateSet(GL_U_AMBIENT_COLOR, (struct uval){
        .type = UTYPE_VEC3,
        .val.as_vec3 = *color
    });
}

void R_GL_SetLightEmitColor(const vec3_t *color)
{
    ASSERT_IN_RENDER_THREAD();

    R_GL_StateSet(GL_U_LIGHT_COLOR, (struct uval){
        .type = UTYPE_VEC3,
        .val.as_vec3 = *color
    });
}

void R_GL_SetLightPos(const vec3_t *pos)
{
    ASSERT_IN_RENDER_THREAD();

    R_GL_StateSet(GL_U_LIGHT_POS, (struct uval){
        .type = UTYPE_VEC3,
        .val.as_vec3 = *pos
    });
}

void R_GL_SetScreenspaceDrawMode(void)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    int width, height;
    Engine_WinDrawableSize(&width, &height);

    mat4x4_t ortho;
    PFM_Mat4x4_MakeOrthographic(0.0f, width, height, 0.0f, -1.0f, 1.0f, &ortho);
    R_GL_SetProj(&ortho);

    mat4x4_t identity;
    PFM_Mat4x4_Identity(&identity);
    vec3_t dummy_pos = (vec3_t){0.0f};
    R_GL_SetViewMatAndPos(&identity, &dummy_pos);

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawLoadingScreen(const char *path)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    R_GL_SetScreenspaceDrawMode();

    int width, height;
    Engine_WinDrawableSize(&width, &height);
    struct ui_vert vbuff[] = {
        { .screen_pos = { 0, 0 },           .uv = { 0.0f, 1.0f } },
        { .screen_pos = { width, 0 },       .uv = { 1.0f, 1.0f } },
        { .screen_pos = { width, height },  .uv = { 1.0f, 0.0f } },
        { .screen_pos = { 0, height },      .uv = { 0.0f, 0.0f } }
    };
    for(int i = 0; i < ARR_SIZE(vbuff); i++) {
        vbuff[i].color[0] = 0xff;
        vbuff[i].color[1] = 0xff;
        vbuff[i].color[2] = 0xff;
        vbuff[i].color[3] = 0xff;
    }

    /* OpenGL setup */
    GLuint VAO, VBO;
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);

    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct ui_vert), (void*)0);
    glEnableVertexAttribArray(0);  

    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct ui_vert), 
        (void*)offsetof(struct ui_vert, uv));
    glEnableVertexAttribArray(1);

    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(struct ui_vert), 
        (void*)offsetof(struct ui_vert, color));
    glEnableVertexAttribArray(2);

    /* set state */
    struct texture tex = { .tunit = GL_TEXTURE0, };
    GLuint prog = R_GL_Shader_GetProgForName("ui");
    R_GL_Shader_InstallProg(prog);

    R_GL_Texture_GetOrLoad(g_basepath, path, &tex.id);
    R_GL_Texture_Bind(&tex, prog);

    /* buffer & render */
    glBufferData(GL_ARRAY_BUFFER, sizeof(vbuff), vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLE_FAN, 0, ARR_SIZE(vbuff));

    /* cleanup */
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawSkeleton(mat4x4_t *model, const struct skeleton *skel, const struct camera *cam)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    vec3_t *vbuff;
    GLuint VAO, VBO;

    int width, height;
    Engine_WinDrawableSize(&width, &height);

    /* Our vbuff looks like this:
     * +----------------+-------------+--------------+-----
     * | joint root 0   | joint tip 0 | joint root 1 | ...
     * +----------------+-------------+--------------+-----
     */
    vbuff = PF_CALLOC(skel->num_joints * 2, sizeof(vec3_t));

    for(int i = 0, vbuff_idx = 0; i < skel->num_joints; i++, vbuff_idx +=2) {

        struct joint *curr = &skel->joints[i];

        vec4_t homo = (vec4_t){0.0f, 0.0f, 0.0f, 1.0f}; 
        vec4_t result;

        mat4x4_t bind_pose;
        PFM_Mat4x4_Inverse(&skel->inv_bind_poses[i], &bind_pose);

        /* The root of the bone in object space */
        PFM_Mat4x4_Mult4x1(&bind_pose, &homo, &result);
        vbuff[vbuff_idx] = (vec3_t){result.x, result.y ,result.z};
    
        /* The tip of the bone in object space */
        homo = (vec4_t){curr->tip.x, curr->tip.y, curr->tip.z, 1.0f}; 
        PFM_Mat4x4_Mult4x1(&bind_pose, &homo, &result);
        vbuff[vbuff_idx + 1] = (vec3_t){result.x, result.y ,result.z};

        /* Lastly, render a label with the joint's name at the root position */
        if(!cam)
            continue;

        mat4x4_t view, proj;
        Camera_MakeViewMat(cam, &view); 
        Camera_MakeProjMat(cam, &proj);

        vec4_t root_homo = {vbuff[vbuff_idx].x, vbuff[vbuff_idx].y, vbuff[vbuff_idx].z, 1.0f};
        vec4_t clip, tmpa, tmpb;
        PFM_Mat4x4_Mult4x1(model, &root_homo, &tmpa);
        PFM_Mat4x4_Mult4x1(&view, &tmpa, &tmpb);
        PFM_Mat4x4_Mult4x1(&proj, &tmpb, &clip);
        vec3_t ndc = (vec3_t){ clip.x / clip.w, clip.y / clip.w, clip.z / clip.w };

        float screen_x = (ndc.x + 1.0f) * width/2.0f;
        float screen_y = height - ((ndc.y + 1.0f) * height/2.0f);
        UI_DrawText(curr->name, (struct rect){screen_x, screen_y, 100, 25}, (struct rgba){0, 255, 0, 255});
    }
 
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);
    glBufferData(GL_ARRAY_BUFFER, skel->num_joints * sizeof(vec3_t) * 2, vbuff, GL_STREAM_DRAW);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);  

    /* Set uniforms */
    vec4_t green = (vec4_t){0.0f, 1.0f, 0.0f, 1.0f};
    R_GL_StateSet(GL_U_COLOR, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = green
    });

    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });

    R_GL_Shader_Install("mesh.static.colored");

    glPointSize(5.0f);

    glDrawArrays(GL_POINTS, 0, skel->num_joints * 2);
    glDrawArrays(GL_LINES, 0, skel->num_joints * 2);

    /* cleanup */
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);
    PF_FREE(vbuff);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawModelToTexture(const void *render_private, const struct obb *obb, 
                             struct ent_anim_rstate *anim_state, const char *key)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    const struct render_private *priv = render_private;

    /* Save GL state */
    GLint saved_viewport[4];
    GLint saved_fb, saved_rb;
    GLboolean saved_depth_test_enabled;

    glGetIntegerv(GL_VIEWPORT, saved_viewport);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &saved_fb);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &saved_rb);
    glGetBooleanv(GL_DEPTH_TEST, &saved_depth_test_enabled);

    /* Create camera and model matrix */
    mat4x4_t model;
    PFM_Mat4x4_Identity(&model);

    vec3_t cam_pos = (vec3_t){
        obb->half_lengths[0] * 2 + 2.5f,
        obb->half_lengths[1] * 2 + 2.5f,
        obb->half_lengths[2] * 2 + 2.5f
    };
    vec3_t center = (vec3_t){0.0f, obb->half_lengths[1], 0.0f};
    vec3_t delta, cam_dir;
    PFM_Vec3_Sub(&center, &cam_pos, &delta);
    PFM_Vec3_Normal(&delta, &cam_dir);

    struct camera *cam = Camera_New();
    Camera_SetPos(cam, cam_pos);
    Camera_SetDir(cam, cam_dir);

    /* Create texture object */
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, MODEL_TEX_DIM, MODEL_TEX_DIM, 
        0, GL_RGB, GL_UNSIGNED_BYTE, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);

    /* Create framebuffer object */
    GLuint fb;
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);

    GLuint depth_rb;
    glGenRenderbuffers(1, &depth_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, depth_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT, MODEL_TEX_DIM, MODEL_TEX_DIM);

    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth_rb);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex, 0);

    GLenum draw_buffs[1] = {GL_COLOR_ATTACHMENT0};
    glDrawBuffers(ARR_SIZE(draw_buffs), draw_buffs);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    /* Clear buffers */
    glEnable(GL_DEPTH_TEST);
    glViewport(0, 0, MODEL_TEX_DIM, MODEL_TEX_DIM);
    glClearColor(BG_CLR[0], BG_CLR[1], BG_CLR[2], BG_CLR[3]);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    /* Render to texture */
    bool translucent = false;
    if(anim_state) {
        mat4x4_t tmp, normal;
        PFM_Mat4x4_Inverse(&model, &tmp);
        PFM_Mat4x4_Transpose(&tmp, &normal);
        R_GL_AnimSetUniforms(&normal, &anim_state->desc);
    }
    Camera_TickFinishPerspectiveUpsideDown(cam);

    /* The shadow mode is whatever was drawn last: the scene's shadow map has
     * no bearing on a model at the origin, and an impostor bake's mode writes
     * the surface unlit
     */
    struct uval saved_shadows = (struct uval){.type = UTYPE_INT, .val.as_int = false};
    R_GL_StateGet(GL_U_SHADOWS_ON, &saved_shadows);
    R_GL_StateSet(GL_U_SHADOWS_ON, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = false
    });
    R_GL_Draw(priv, &model, &translucent);
    R_GL_StateSet(GL_U_SHADOWS_ON, saved_shadows);
    R_GL_Texture_AddExisting(key, tex);

    /* Cleanup */
    Camera_Free(cam);
    glDeleteFramebuffers(1, &fb);
    glDeleteRenderbuffers(1, &depth_rb);

    /* Restore GL state */
    glBindTexture(GL_TEXTURE_2D, 0);
    glViewport(saved_viewport[0], saved_viewport[1], saved_viewport[2], saved_viewport[3]);
    glBindFramebuffer(GL_FRAMEBUFFER, saved_fb);
    glBindRenderbuffer(GL_RENDERBUFFER, saved_rb);
    if(!saved_depth_test_enabled) {
        glDisable(GL_DEPTH_TEST);
    }

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawOrigin(const void *render_private, mat4x4_t *model)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    vec3_t vbuff[2];
    GLuint VAO, VBO;

    vec4_t red   = (vec4_t){1.0f, 0.0f, 0.0f, 1.0f};
    vec4_t green = (vec4_t){0.0f, 1.0f, 0.0f, 1.0f};
    vec4_t blue  = (vec4_t){0.0f, 0.0f, 1.0f, 1.0f};

    /* OpenGL setup */
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);  

    /* Set uniforms */
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });

    R_GL_Shader_Install("mesh.static.colored");

    /* Set line width */
    GLfloat old_width;
    glGetFloatv(GL_LINE_WIDTH, &old_width);
    glLineWidth(3.0f);

    /* Render the 3 axis lines at the origin */
    vbuff[0] = (vec3_t){0.0f, 0.0f, 0.0f};

    for(int i = 0; i < 3; i++) {

        switch(i) {
        case 0:
            vbuff[1] = (vec3_t){1.0f, 0.0f, 0.0f}; 
            R_GL_StateSet(GL_U_COLOR, (struct uval){
                .type = UTYPE_VEC4,
                .val.as_vec4 = red
            });
            break;
        case 1:
            vbuff[1] = (vec3_t){0.0f, 1.0f, 0.0f}; 
            R_GL_StateSet(GL_U_COLOR, (struct uval){
                .type = UTYPE_VEC4,
                .val.as_vec4 = green
            });
            break;
        case 2:
            vbuff[1] = (vec3_t){0.0f, 0.0f, 1.0f}; 
            R_GL_StateSet(GL_U_COLOR, (struct uval){
                .type = UTYPE_VEC4,
                .val.as_vec4 = blue
            });
            break;
        }
    
        R_GL_StateInstall(GL_U_COLOR, R_GL_Shader_GetCurrActive());
        glBufferData(GL_ARRAY_BUFFER, 2 * sizeof(vec3_t), vbuff, GL_STREAM_DRAW);
        glDrawArrays(GL_LINES, 0, 2);
    }
    glLineWidth(old_width);

    /* cleanup */
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawRay(const vec3_t *origin, const vec3_t *dir, mat4x4_t *model, 
                  const vec3_t *color, const float *t)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    vec3_t vbuff[2];
    GLuint VAO, VBO;

    vbuff[0] = *origin; 
    vec3_t dircopy = *dir;
    PFM_Vec3_Normal(&dircopy, &dircopy);
    PFM_Vec3_Scale(&dircopy, *t, &dircopy);
    PFM_Vec3_Add((vec3_t*)origin, &dircopy, &vbuff[1]);

    /* OpenGL setup */
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);  

    /* Set uniforms */
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });

    vec4_t color4 = (vec4_t){color->x, color->y, color->z, 1.0f};
    R_GL_StateSet(GL_U_COLOR, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = color4
    });

    R_GL_Shader_Install("mesh.static.colored");

    GLfloat old_width;
    glGetFloatv(GL_LINE_WIDTH, &old_width);
    glLineWidth(5.0f);

    /* buffer & render */
    glBufferData(GL_ARRAY_BUFFER, 2 * sizeof(vec3_t), vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_LINES, 0, 2);

    /* cleanup */
    glLineWidth(old_width);
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawOBB(const struct aabb *aabb, const mat4x4_t *model)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    GLuint VAO, VBO;
    vec4_t blue = (vec4_t){0.0f, 0.0f, 1.0f, 1.0f};

    vec3_t vbuff[24] = {
        [0] = {aabb->x_min, aabb->y_min, aabb->z_min},
        [1] = {aabb->x_min, aabb->y_min, aabb->z_max},
        [2] = {aabb->x_min, aabb->y_max, aabb->z_min},
        [3] = {aabb->x_min, aabb->y_max, aabb->z_max},
        [4] = {aabb->x_max, aabb->y_min, aabb->z_min},
        [5] = {aabb->x_max, aabb->y_min, aabb->z_max},
        [6] = {aabb->x_max, aabb->y_max, aabb->z_min},
        [7] = {aabb->x_max, aabb->y_max, aabb->z_max},
    };
    vbuff[8 ] = vbuff[0];
    vbuff[9 ] = vbuff[2];
    vbuff[10] = vbuff[1];
    vbuff[11] = vbuff[3];
    vbuff[12] = vbuff[4];
    vbuff[13] = vbuff[6];
    vbuff[14] = vbuff[5];
    vbuff[15] = vbuff[7];
    vbuff[16] = vbuff[0];
    vbuff[17] = vbuff[4];
    vbuff[18] = vbuff[1];
    vbuff[19] = vbuff[5];
    vbuff[20] = vbuff[2];
    vbuff[21] = vbuff[6];
    vbuff[22] = vbuff[3];
    vbuff[23] = vbuff[7];

    /* OpenGL setup */
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);  

    /* Set uniforms */
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });

    R_GL_StateSet(GL_U_COLOR, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = blue
    });

    R_GL_Shader_Install("mesh.static.colored");

    /* buffer & render */
    glBufferData(GL_ARRAY_BUFFER, ARR_SIZE(vbuff) * sizeof(vec3_t), vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_LINES, 0, ARR_SIZE(vbuff));

    /* cleanup */
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawBox2D(const vec2_t *screen_pos, const vec2_t *signed_size, 
                    const vec3_t *color, const float *width)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    GLuint VAO, VBO;

    vec3_t vbuff[4] = {
        (vec3_t){screen_pos->x,                  screen_pos->y,                  0.0f},
        (vec3_t){screen_pos->x + signed_size->x, screen_pos->y,                  0.0f},
        (vec3_t){screen_pos->x + signed_size->x, screen_pos->y + signed_size->y, 0.0f},
        (vec3_t){screen_pos->x,                  screen_pos->y + signed_size->y, 0.0f},
    };

    int win_width, win_height;
    Engine_WinDrawableSize(&win_width, &win_height);

    /* Set view and projection matrices for rendering in screen coordinates */
    mat4x4_t ortho;
    PFM_Mat4x4_MakeOrthographic(0.0f, win_width, win_height, 0.0f, -1.0f, 1.0f, &ortho);
    R_GL_SetProj(&ortho);

    mat4x4_t identity;
    PFM_Mat4x4_Identity(&identity);
    vec3_t dummy_pos = (vec3_t){0.0f};
    R_GL_SetViewMatAndPos(&identity, &dummy_pos);

    /* OpenGL setup */
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);  

    /* Set uniforms */
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = identity
    });

    vec4_t color4 = (vec4_t){color->x, color->y, color->z, 1.0f};
    R_GL_StateSet(GL_U_COLOR, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = color4
    });

    R_GL_Shader_Install("mesh.static.colored");

    float old_width;
    glGetFloatv(GL_LINE_WIDTH, &old_width);
    glLineWidth(*width);

    /* buffer & render */
    glBufferData(GL_ARRAY_BUFFER, ARR_SIZE(vbuff) * sizeof(vec3_t), vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_LINE_LOOP, 0, ARR_SIZE(vbuff));

    glLineWidth(old_width);

    /* cleanup */
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawNormals(const void *render_private, mat4x4_t *model, const bool *anim)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    vec4_t yellow = (vec4_t){1.0f, 1.0f, 0.0f, 1.0f};
    R_GL_StateSet(GL_U_COLOR, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = yellow
    });

    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });

    const struct render_private *priv = render_private;
    const char *normals_shader = *anim ? "mesh.animated.normals.colored"
                                       : "mesh.static.normals.colored";
    R_GL_Shader_Install(normals_shader);

    GLint first = 0;
    if(priv->mesh.type == MESH_TYPE_BATCHED_INDIRECT) {
        first = R_GL_Batch_MeshBindVAO(priv);
    }else{
        glBindVertexArray(priv->mesh.VAO);
    }
    glDrawArrays(GL_TRIANGLES, first, priv->mesh.num_verts);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DumpFBColor_PPM(const char *filename, const int *width, const int *height)
{
    ASSERT_IN_RENDER_THREAD();

    long img_size = (*width) * (*height) * 3;
    unsigned char *data = PF_MALLOC(img_size);
    if(!data) {
        return;
    }

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, *width, *height, GL_RGB, GL_UNSIGNED_BYTE, data);

    FILE *file = PF_OutFile_Open(filename, PF_FILE_FRAMEBUFFER);
    if(!file) {
        fprintf(stderr, "Could not write the framebuffer to %s\n", filename);
        PF_FREE(data); 
        return;
    }

    fprintf(file, "P6\n%d %d\n%d\n", *width, *height, 255);
    /* glReadPixels returns rows bottom-up; emit them top-down so the image isn't flipped. */
    for(int i = *height - 1; i >= 0; i--) {
        for(int j = 0; j < *width; j++) {

            static unsigned char color[3];
            color[0] = data[3*i * (*width) + 3*j    ];
            color[1] = data[3*i * (*width) + 3*j + 1];
            color[2] = data[3*i * (*width) + 3*j + 2];
            fwrite(color, 1, 3, file);
        }
    }

    GL_ASSERT_OK();
    fclose(file);
    PF_FREE(data);
}

void R_GL_DumpFBDepth_PPM(const char *filename, const int *width, const int *height, 
                          const bool *linearize, const GLfloat *nearp, const GLfloat *farp)
{
    ASSERT_IN_RENDER_THREAD();

    long img_size = (*width) * (*height) * sizeof(GLfloat);
    GLfloat *data = PF_MALLOC(img_size);
    if(!data) {
        return;
    }

    glReadPixels(0, 0, *width, *height, GL_DEPTH_COMPONENT, GL_FLOAT, data);

    FILE *file = fopen(filename, "wb");
    if(!file) {
        PF_FREE(data); 
        return;
    }

    fprintf(file, "P6\n%d %d\n%d\n", *width, *height, 255);
    for(int i = 0; i < *height; i++) {
        for(int j = 0; j < *width; j++) {

            GLfloat norm_depth = data[i * (*width) + j];
            assert(norm_depth >= 0.0f && norm_depth <= 1.0f);

            GLfloat z;
            if(*linearize) {
                z = (2 * (*nearp)) / ((*farp) + (*nearp) - norm_depth * ((*farp) - (*nearp)));
            }else{
                z = norm_depth; 
            }
            assert(z >= 0 && z <= 1.0f);

            static unsigned char color[3];
            color[0] = z * 255;
            color[1] = z * 255;
            color[2] = z * 255; 
            fwrite(color, 1, 3, file);
        }
    }

    GL_ASSERT_OK();
    fclose(file);
    PF_FREE(data);
}

/* The ring about 'xz' laid on the ground, as a triangle strip */
static void selection_ring(vec2_t xz, float radius, float width, const struct map *map, vec3_t out[RING_VERTS])
{
    for(int i = 0; i < RING_SAMPLES; i++) {

        float theta = (2.0f * M_PI) * ((float)i/RING_SAMPLES);
        float c = cos(theta), s = sin(theta);
        vec2_t inner = (vec2_t){xz.x + radius * c, xz.z - radius * s};
        vec2_t outer = (vec2_t){xz.x + (radius + width) * c, xz.z - (radius + width) * s};

        float y_inner = M_HeightAtPoint(map, M_ClampedMapCoordinate(map, inner));
        float y_outer = M_HeightAtPoint(map, M_ClampedMapCoordinate(map, outer));
        out[i * 2]     = (vec3_t){inner.x, y_inner + 0.1f, inner.z};
        out[i * 2 + 1] = (vec3_t){outer.x, y_outer + 0.1f, outer.z};
    }
    out[RING_SAMPLES * 2]     = out[0];
    out[RING_SAMPLES * 2 + 1] = out[1];
}

void R_GL_DrawSelectionCircles(const struct scene_marker *markers, size_t n, const struct map *map)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    if(n == 0)
        GL_PERF_RETURN_VOID();

    vec3_t *vbuff = PF_MALLOC(n * RING_VERTS * sizeof(vec3_t));
    GLint *firsts = PF_MALLOC(n * sizeof(GLint));
    GLsizei *counts = PF_MALLOC(n * sizeof(GLsizei));
    if(!vbuff || !firsts || !counts)
        goto out;

    for(size_t i = 0; i < n; i++) {
        selection_ring(markers[i].xz, markers[i].radius, markers[i].width, map, vbuff + i * RING_VERTS);
        firsts[i] = i * RING_VERTS;
        counts[i] = RING_VERTS;
    }

    GLuint VAO, VBO;
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);
    glBufferData(GL_ARRAY_BUFFER, n * RING_VERTS * sizeof(vec3_t), vbuff, GL_STREAM_DRAW);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);

    mat4x4_t identity;
    PFM_Mat4x4_Identity(&identity);
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = identity
    });

    /* One draw for each run of rings of one colour */
    for(size_t begin = 0, end; begin < n; begin = end) {

        const vec3_t color = markers[begin].color;
        for(end = begin + 1; end < n; end++) {
            if(0 != memcmp(&markers[end].color, &color, sizeof(color)))
                break;
        }
        R_GL_StateSet(GL_U_COLOR, (struct uval){
            .type = UTYPE_VEC4,
            .val.as_vec4 = (vec4_t){color.x, color.y, color.z, 1.0f}
        });
        R_GL_Shader_Install("mesh.static.colored");
        glMultiDrawArrays(GL_TRIANGLE_STRIP, firsts + begin, counts + begin, end - begin);
    }

    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

out:
    PF_FREE(vbuff);
    PF_FREE(firsts);
    PF_FREE(counts);
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawSelectionCircle(const vec2_t *xz, const float *radius, const float *width, 
                              const vec3_t *color, const struct map *map)
{
    struct scene_marker marker = (struct scene_marker){
        .xz = *xz, .radius = *radius, .width = *width, .color = *color
    };
    R_GL_DrawSelectionCircles(&marker, 1, map);
}

void R_GL_DrawSelectionRectangle(const struct obb *box, const float *width, 
                                 const vec3_t *color, const struct map *map)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    GLuint VAO, VBO;
    const float PAD = 1.0f;

    vec2_t corners[4] = {
        {box->corners[0].x, box->corners[0].z},
        {box->corners[1].x, box->corners[1].z},
        {box->corners[5].x, box->corners[5].z},
        {box->corners[4].x, box->corners[4].z},
    };

    float lens[4];
    vec2_t deltas[4];
    float tot_len = 0;

    PFM_Vec2_Sub(&corners[1], &corners[0], &deltas[0]);
    PFM_Vec2_Sub(&corners[2], &corners[1], &deltas[1]);
    PFM_Vec2_Sub(&corners[3], &corners[2], &deltas[2]);
    PFM_Vec2_Sub(&corners[0], &corners[3], &deltas[3]);

    for(int i = 0; i < 4; i++) {
        lens[i] = PFM_Vec2_Len(&deltas[i]);
        tot_len += lens[i];
        PFM_Vec2_Normal(&deltas[i], &deltas[i]);
    }

    float sample_dist = MIN(X_COORDS_PER_TILE, Z_COORDS_PER_TILE);
    size_t nsamples = 0;
    for(int i = 0; i < 4; i++) {
        nsamples += ceil(lens[i] / sample_dist) + 1;
    }

    const int nverts = nsamples * 2 + 2;
    STALLOC(vec3_t, vbuff, nverts);
    int vbuff_idx = 0;

    for(int i = 0; i < 4; i++) {

        vec3_t pdir = (vec3_t){-deltas[i].z, 0.0f, deltas[i].x};
        PFM_Vec3_Scale(&pdir, *width/2.0f, &pdir);

        for(int j = 0; j < ceil(lens[i] / sample_dist) + 1; j++) {

            vec2_t dir = deltas[i];
            PFM_Vec2_Scale(&dir, MIN(j * sample_dist, lens[i]), &dir);

            vec2_t xz;
            PFM_Vec2_Add(&corners[i], &dir, &xz);

            vec3_t point = (vec3_t){
                xz.x, 
                M_HeightAtPoint(map, M_ClampedMapCoordinate(map, xz)) + 0.1f, 
                xz.z
            };

            vec3_t nudge = (vec3_t){-deltas[i].z, 0.0f, deltas[i].x}, nudged;
            PFM_Vec3_Scale(&nudge, PAD, &nudge);
            PFM_Vec3_Add(&point, &nudge, &nudged);

            PFM_Vec3_Sub(&nudged, &pdir, &vbuff[vbuff_idx++]);
            PFM_Vec3_Add(&nudged, &pdir, &vbuff[vbuff_idx++]);
        }
    }
    assert(vbuff_idx == nsamples * 2);

    vbuff[nsamples * 2 + 0] = vbuff[0];
    vbuff[nsamples * 2 + 1] = vbuff[1];

    mat4x4_t identity;
    PFM_Mat4x4_Identity(&identity);

    /* OpenGL setup */
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);  

    /* Set uniforms */
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = identity
    });

    vec4_t color4 = (vec4_t){color->x, color->y, color->z, 1.0f};
    R_GL_StateSet(GL_U_COLOR, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = color4
    });

    R_GL_Shader_Install("mesh.static.colored");

    /* buffer & render */
    glBufferData(GL_ARRAY_BUFFER, nverts * sizeof(vec3_t), vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, nverts);

    /* cleanup */
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

    STFREE(vbuff);
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawLine(vec2_t endpoints[], const float *width, const vec3_t *color, const struct map *map)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    vec2_t delta;
    PFM_Vec2_Sub(&endpoints[1], &endpoints[0], &delta);
    const float len = PFM_Vec2_Len(&delta);
    if(len < EPSILON)
        GL_PERF_RETURN_VOID();

    vec2_t perp = (vec2_t){ delta.z, -delta.x };
    PFM_Vec2_Normal(&perp, &perp);
    assert(*width > 0.0f);
    PFM_Vec2_Scale(&perp, *width/2.0f, &perp);

    const int NUM_SAMPLES = ceil(len / 4.0f);
    const int nverts = NUM_SAMPLES * 2 + 2;
    STALLOC(vec3_t, vbuff, nverts);
    float t = 0.0f;

    for(int i = 0; i <= NUM_SAMPLES * 2; i += 2) {

        PFM_Vec2_Sub(&endpoints[1], &endpoints[0], &delta);
        PFM_Vec2_Normal(&delta, &delta);
        PFM_Vec2_Scale(&delta, t, &delta);

        vec2_t point;
        PFM_Vec2_Add(&endpoints[0], &delta, &point);

        vec2_t point_left, point_right;
        PFM_Vec2_Add(&point, &perp, &point_left);
        PFM_Vec2_Sub(&point, &perp, &point_right);

        float height_left = M_HeightAtPoint(map, M_ClampedMapCoordinate(map, point_left));
        float height_right = M_HeightAtPoint(map, M_ClampedMapCoordinate(map, point_right));
        float height = MAX(height_left, height_right);

        vbuff[i + 0] = (vec3_t){point_left.x, height + 0.2f, point_left.z};
        vbuff[i + 1] = (vec3_t){point_right.x, height + 0.2f, point_right.z};

        t += (1.0f / NUM_SAMPLES) * len;
    }

    mat4x4_t identity;
    PFM_Mat4x4_Identity(&identity);

    /* OpenGL setup */
    GLuint VAO, VBO;

    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);  

    /* Set uniforms */
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = identity
    });

    vec4_t color4 = (vec4_t){color->x, color->y, color->z, 1.0f};
    R_GL_StateSet(GL_U_COLOR, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = color4
    });

    R_GL_Shader_Install("mesh.static.colored");

    float old_width;
    glGetFloatv(GL_LINE_WIDTH, &old_width);
    glLineWidth(*width);

    /* buffer & render */
    glBufferData(GL_ARRAY_BUFFER, nverts * sizeof(vec3_t), vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, nverts);

    glLineWidth(old_width);

    /* cleanup */
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

    STFREE(vbuff);
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawQuad(vec2_t corners[], const float *width, const vec3_t *color, const struct map *map)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    vec2_t lines[][2] = {
        corners[0], corners[1],
        corners[1], corners[2],
        corners[2], corners[3],
        corners[3], corners[0],
    };

    for(int i = 0; i < ARR_SIZE(lines); i++)
        R_GL_DrawLine(lines[i], width, color, map);

    GL_PERF_RETURN_VOID();
}

void R_GL_DrawMapOverlayQuadsOnTop(vec2_t *xz_corners, vec3_t *colors, const size_t *count,
                                   mat4x4_t *model, bool *on_water_surface, const struct map *map)
{
    ASSERT_IN_RENDER_THREAD();

    GLboolean depth_test = glIsEnabled(GL_DEPTH_TEST);
    glDisable(GL_DEPTH_TEST);
    R_GL_DrawMapOverlayQuads(xz_corners, colors, count, model, on_water_surface, map);
    if(depth_test) {
        glEnable(GL_DEPTH_TEST);
    }
}

void R_GL_DrawMapOverlayQuads(vec2_t *xz_corners, vec3_t *colors, const size_t *count, 
                              mat4x4_t *model, bool *on_water_surface, const struct map *map)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    GLuint VAO, VBO;
    const size_t surf_verts = *count * 4 * 3;
    const size_t line_verts = *count * 4 * 2;
    STALLOC(struct colored_vert, surf_vbuff, surf_verts);
    STALLOC(struct colored_vert, line_vbuff, line_verts);

    struct colored_vert *surf_vbuff_base = surf_vbuff;
    struct colored_vert *line_vbuff_base = line_vbuff;

    for(int i = 0; i < *count; i++, xz_corners += 4, colors++) {

        vec2_t center = (vec2_t){
            (xz_corners[0].raw[0] + xz_corners[1].raw[0] + xz_corners[2].raw[0] + xz_corners[3].raw[0]) / 4.0f,
            (xz_corners[0].raw[1] + xz_corners[1].raw[1] + xz_corners[2].raw[1] + xz_corners[3].raw[1]) / 4.0f,
        };
        
        vec2_t verts[5] = {
            center,
            xz_corners[0], xz_corners[1],
            xz_corners[2], xz_corners[3], 
        };

        vec3_t verts_3d[5];

        for(int i = 0; i < ARR_SIZE(verts); i++) {
            vec4_t xz_homo = (vec4_t){verts[i].raw[0], 0.0f, verts[i].raw[1], 1.0f};
            vec4_t ws_xz_homo;
            PFM_Mat4x4_Mult4x1(model, &xz_homo, &ws_xz_homo);
            ws_xz_homo.x /= ws_xz_homo.w;
            ws_xz_homo.z /= ws_xz_homo.w;
            verts_3d[i] = (vec3_t){
                verts[i].raw[0], 
                M_HeightAtPoint(map, (vec2_t){ws_xz_homo.x, ws_xz_homo.z}) + 0.1, 
                verts[i].raw[1]
            };
            if(*on_water_surface) {
                verts_3d[i].y = MAX(verts_3d[i].y, 0.1f);
            }
        }

        vec4_t surf_color = (vec4_t){colors->x, colors->y, colors->z, 0.25};
        vec4_t line_color = (vec4_t){colors->x, colors->y, colors->z, 0.75};

        /* 4 triangles per tile */
        *surf_vbuff_base++ = (struct colored_vert){verts_3d[0], surf_color};
        *surf_vbuff_base++ = (struct colored_vert){verts_3d[1], surf_color};
        *surf_vbuff_base++ = (struct colored_vert){verts_3d[2], surf_color};

        *surf_vbuff_base++ = (struct colored_vert){verts_3d[0], surf_color};
        *surf_vbuff_base++ = (struct colored_vert){verts_3d[2], surf_color};
        *surf_vbuff_base++ = (struct colored_vert){verts_3d[3], surf_color};

        *surf_vbuff_base++ = (struct colored_vert){verts_3d[0], surf_color};
        *surf_vbuff_base++ = (struct colored_vert){verts_3d[3], surf_color};
        *surf_vbuff_base++ = (struct colored_vert){verts_3d[4], surf_color};

        *surf_vbuff_base++ = (struct colored_vert){verts_3d[0], surf_color};
        *surf_vbuff_base++ = (struct colored_vert){verts_3d[4], surf_color};
        *surf_vbuff_base++ = (struct colored_vert){verts_3d[1], surf_color};

        /* 4 lines per tile */
        *line_vbuff_base++ = (struct colored_vert){verts_3d[1], line_color};
        *line_vbuff_base++ = (struct colored_vert){verts_3d[2], line_color};

        *line_vbuff_base++ = (struct colored_vert){verts_3d[2], line_color};
        *line_vbuff_base++ = (struct colored_vert){verts_3d[3], line_color};

        *line_vbuff_base++ = (struct colored_vert){verts_3d[3], line_color};
        *line_vbuff_base++ = (struct colored_vert){verts_3d[4], line_color};

        *line_vbuff_base++ = (struct colored_vert){verts_3d[4], line_color};
        *line_vbuff_base++ = (struct colored_vert){verts_3d[1], line_color};
    }
    
    assert(surf_vbuff_base == surf_vbuff + *count * 4 * 3);
    assert(line_vbuff_base == line_vbuff + *count * 4 * 2);

    /* OpenGL setup */
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(struct colored_vert), 
        (void*)offsetof(struct colored_vert, pos));
    glEnableVertexAttribArray(0);  

    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(struct colored_vert), 
        (void*)offsetof(struct colored_vert, color));
    glEnableVertexAttribArray(1);  

    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    /* Set uniforms */
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });

    vec4_t color4 = (vec4_t){colors[0].x, colors[0].y, colors[0].z, 0.25f};
    R_GL_StateSet(GL_U_COLOR, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = color4
    });

    R_GL_Shader_Install("mesh.static.colored-per-vert");

    /* Render surface */
    glBufferData(GL_ARRAY_BUFFER, surf_verts * sizeof(struct colored_vert), surf_vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, surf_verts);

    /* Render outline */
    GLfloat old_width;
    glGetFloatv(GL_LINE_WIDTH, &old_width);
    glLineWidth(3.0f);

    glBufferData(GL_ARRAY_BUFFER, line_verts * sizeof(struct colored_vert), line_vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_LINES, 0, line_verts);
    glLineWidth(old_width);

    /* cleanup */
    glEnable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

    STFREE(surf_vbuff);
    STFREE(line_vbuff);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_MapOverlayMeshSet(const int *slot, const struct overlay_vert *verts, 
                            const size_t *ntri_verts, const size_t *nline_verts)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    assert(*slot >= 0 && *slot < MAP_OVERLAY_MESHES);

    struct overlay_mesh *mesh = &s_overlay_meshes[*slot];
    if(!mesh->VAO) {
        glGenVertexArrays(1, &mesh->VAO);
        glBindVertexArray(mesh->VAO);
        glGenBuffers(1, &mesh->VBO);
        glBindBuffer(GL_ARRAY_BUFFER, mesh->VBO);

        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(struct overlay_vert), 
            (void*)offsetof(struct overlay_vert, pos));
        glEnableVertexAttribArray(0);  
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(struct overlay_vert), 
            (void*)offsetof(struct overlay_vert, color));
        glEnableVertexAttribArray(1);  
    }

    size_t total = *ntri_verts + *nline_verts;
    glBindVertexArray(mesh->VAO);
    glBindBuffer(GL_ARRAY_BUFFER, mesh->VBO);
    glBufferData(GL_ARRAY_BUFFER, total * sizeof(struct overlay_vert), total ? verts : NULL, GL_STATIC_DRAW);
    mesh->ntri_verts = *ntri_verts;
    mesh->nline_verts = *nline_verts;
    glBindVertexArray(0);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_MapOverlayMeshDraw(const int *slot)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    assert(*slot >= 0 && *slot < MAP_OVERLAY_MESHES);

    struct overlay_mesh *mesh = &s_overlay_meshes[*slot];
    if(!mesh->VAO || mesh->ntri_verts + mesh->nline_verts == 0)
        GL_PERF_RETURN_VOID();

    glBindVertexArray(mesh->VAO);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    mat4x4_t identity;
    PFM_Mat4x4_Identity(&identity);
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = identity
    });
    R_GL_Shader_Install("mesh.static.colored-per-vert");

    glDrawArrays(GL_TRIANGLES, 0, mesh->ntri_verts);

    GLfloat old_width;
    glGetFloatv(GL_LINE_WIDTH, &old_width);
    glLineWidth(overlay_line_width(*slot));
    glDrawArrays(GL_LINES, mesh->ntri_verts, mesh->nline_verts);
    glLineWidth(old_width);

    glEnable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glBindVertexArray(0);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawFlowField(vec2_t *xz_positions, vec2_t *xz_directions, const size_t *count,
                        mat4x4_t *model, const struct map *map)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    GLuint VAO, VBO;
    const size_t line_vbuff_size = *count * 2;
    const size_t point_vbuff_size = *count;
    STALLOC(vec3_t, line_vbuff, *count * 2);
    STALLOC(vec3_t, point_vbuff, *count);

    /* Setup line_vbuff */
    for(size_t i = 0, line_vbuff_idx = 0; i < *count; i++, line_vbuff_idx += 2) {

        vec2_t tip = xz_positions[i];
        vec2_t to_add = xz_directions[i];
        PFM_Vec2_Scale(&to_add, 2.5f, &to_add);
        PFM_Vec2_Add(&tip, &to_add, &tip);

        vec4_t base_homo = (vec4_t){xz_positions[i].x, 0.0f, xz_positions[i].z, 1.0f};
        vec4_t tip_homo = (vec4_t){tip.x, 0.0f, tip.z, 1.0f};

        vec4_t base_ws_homo, tip_ws_homo;

        PFM_Mat4x4_Mult4x1(model, &base_homo, &base_ws_homo);
        base_ws_homo.x /= base_ws_homo.w;
        base_ws_homo.z /= base_ws_homo.w;

        PFM_Mat4x4_Mult4x1(model, &tip_homo, &tip_ws_homo);
        tip_ws_homo.x /= base_ws_homo.w;
        tip_ws_homo.z /= base_ws_homo.w;

        line_vbuff[line_vbuff_idx] = (vec3_t){
            xz_positions[i].x,
            M_HeightAtPoint(map, 
                M_ClampedMapCoordinate(map, (vec2_t){base_ws_homo.x, base_ws_homo.z})) + 0.3, 
            xz_positions[i].z
        };
        line_vbuff[line_vbuff_idx + 1] = (vec3_t){
            tip.x,
            M_HeightAtPoint(map, 
                M_ClampedMapCoordinate(map, (vec2_t){tip_ws_homo.x, tip_ws_homo.z})) + 0.3, 
            tip.z
        };
        point_vbuff[i] = line_vbuff[line_vbuff_idx];
    }

    /* OpenGL setup */
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);  

    /* Set uniforms */
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = *model
    });

    vec4_t red = (vec4_t){1.0f, 0.0f, 0.0f, 1.0f};
    R_GL_StateSet(GL_U_COLOR, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = red
    });

    R_GL_Shader_Install("mesh.static.colored");

    GLfloat old_width;
    glGetFloatv(GL_LINE_WIDTH, &old_width);
    glLineWidth(5.0f);
    glPointSize(10.0f);

    /* buffer & render */
    glBufferData(GL_ARRAY_BUFFER, line_vbuff_size * sizeof(vec3_t), line_vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_LINES, 0, line_vbuff_size);

    glBufferData(GL_ARRAY_BUFFER, point_vbuff_size * sizeof(vec3_t), point_vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_POINTS, 0, point_vbuff_size);

    /* cleanup */
    glLineWidth(old_width);
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

    STFREE(line_vbuff);
    STFREE(point_vbuff);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_DrawCombinedHRVO(vec2_t *apexes, vec2_t *left_rays, vec2_t *right_rays, 
                           const size_t *num_vos, const struct map *map)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    const float RAY_LEN = 150.0f;
    const int NUM_SAMPLES = 150;

    GLuint VAO, VBO;

    mat4x4_t model;
    PFM_Mat4x4_Identity(&model); /* points are already in world space */

    size_t vbuff_size = *num_vos * (NUM_SAMPLES - 1) * 4;
    STALLOC(vec3_t, ray_vbuff, vbuff_size);
    int vbuff_idx = 0;

    for(int i = 0; i < *num_vos; i++) {
        for(int s = 0; s < NUM_SAMPLES-1; s++) {
        
            /* Left ray segment */
            assert(fabs(PFM_Vec2_Len(&left_rays[i]) - 1.0) < EPSILON);
            vec2_t xz_off_a = left_rays[i], xz_off_b = left_rays[i];
            PFM_Vec2_Scale(&xz_off_a, ((float)s / NUM_SAMPLES) * RAY_LEN, &xz_off_a);
            PFM_Vec2_Scale(&xz_off_b, ((float)(s + 1) / NUM_SAMPLES) * RAY_LEN, &xz_off_b);

            vec2_t xz_pos_a, xz_pos_b;
            PFM_Vec2_Add(&apexes[i], &xz_off_a, &xz_pos_a);
            PFM_Vec2_Add(&apexes[i], &xz_off_b, &xz_pos_b);

            xz_pos_a = M_ClampedMapCoordinate(map, xz_pos_a);
            xz_pos_b = M_ClampedMapCoordinate(map, xz_pos_b);

            ray_vbuff[vbuff_idx + 0] = (vec3_t){xz_pos_a.raw[0], M_HeightAtPoint(map, xz_pos_a) + 0.1, xz_pos_a.raw[1]};
            ray_vbuff[vbuff_idx + 1] = (vec3_t){xz_pos_b.raw[0], M_HeightAtPoint(map, xz_pos_b) + 0.1, xz_pos_b.raw[1]};

            /* Right ray segment */
            assert(fabs(PFM_Vec2_Len(&right_rays[i]) - 1.0) < EPSILON);
            xz_off_a = right_rays[i], xz_off_b = right_rays[i];
            PFM_Vec2_Scale(&xz_off_a, ((float)s / NUM_SAMPLES) * RAY_LEN, &xz_off_a);
            PFM_Vec2_Scale(&xz_off_b, ((float)(s + 1) / NUM_SAMPLES) * RAY_LEN, &xz_off_b);

            PFM_Vec2_Add(&apexes[i], &xz_off_a, &xz_pos_a);
            PFM_Vec2_Add(&apexes[i], &xz_off_b, &xz_pos_b);
            xz_pos_a = M_ClampedMapCoordinate(map, xz_pos_a);
            xz_pos_b = M_ClampedMapCoordinate(map, xz_pos_b);

            ray_vbuff[vbuff_idx + 2] = (vec3_t){xz_pos_a.raw[0], M_HeightAtPoint(map, xz_pos_a) + 0.1, xz_pos_a.raw[1]};
            ray_vbuff[vbuff_idx + 3] = (vec3_t){xz_pos_b.raw[0], M_HeightAtPoint(map, xz_pos_b) + 0.1, xz_pos_b.raw[1]};

            vbuff_idx += 4;
        }
    }
    assert(vbuff_idx == vbuff_size);

    /* OpenGL setup */
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(vec3_t), (void*)0);
    glEnableVertexAttribArray(0);

    /* Set uniforms */
    R_GL_StateSet(GL_U_MODEL, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = model
    });

    vec4_t red = (vec4_t){1.0f, 0.0f, 0.0f, 1.0f};
    R_GL_StateSet(GL_U_COLOR, (struct uval){
        .type = UTYPE_VEC4,
        .val.as_vec4 = red
    });

    R_GL_Shader_Install("mesh.static.colored");

    GLfloat old_width;
    glGetFloatv(GL_LINE_WIDTH, &old_width);
    glLineWidth(2.0f);

    /* buffer & render */
    glBufferData(GL_ARRAY_BUFFER, vbuff_size * sizeof(vec3_t), ray_vbuff, GL_STREAM_DRAW);
    glDrawArrays(GL_LINES, 0, vbuff_size);

    /* cleanup */
    glLineWidth(old_width);
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);

    STFREE(ray_vbuff);
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_SetViewport(int *x, int *y, int *w, int *h)
{
    GL_PERF_ENTER();
    glViewport(*x, *y, *w, *h);
    GL_PERF_RETURN_VOID();
}

void R_GL_GlobalConfig(void)
{
    GL_PERF_ENTER();

    glProvokingVertex(GL_FIRST_VERTEX_CONVENTION); 
    glFrontFace(GL_CW);
    glCullFace(GL_BACK);

    GL_PERF_RETURN_VOID();
}

void R_GL_TimestampForCookie(uint32_t *cookie, uint64_t *out)
{
    GLuint timer_query = *cookie;

    GLint avail = GL_FALSE;
    glGetQueryObjectiv(timer_query, GL_QUERY_RESULT_AVAILABLE, &avail);

    if(!avail) {
        PRINT("WARNING: Timestamp query result not yet available. "
              "This may negatively impact performance.\n");
    }

    glGetQueryObjectui64v(timer_query, GL_QUERY_RESULT, out);
    glDeleteQueries(1, &timer_query);
}

