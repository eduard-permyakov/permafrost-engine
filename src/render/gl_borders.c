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
#define MEM_FILE_SUB MEM_SUB_RENDER_GL_BORDERS

#include "gl_render.h"
#include "gl_assert.h"
#include "gl_batch.h"
#include "gl_material.h"

#define GPU_MEM_FILE_SYS GPU_MEM_SYS_GL_BORDERS
#include "gl_mem.h"
#include "gl_perf.h"
#include "gl_shader.h"
#include "gl_state.h"
#include "gl_vertex.h"
#include "render_private.h"
#include "public/render.h"
#include "public/render_ctrl.h"
#include "../main.h"
#include "../map/public/map.h"
#include "../map/public/tile.h"
#include "../perf/public/mem.h"

#include <GL/glew.h>
#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <string.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_BORDERS)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_BORDERS)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_BORDERS)

#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define MAX(a, b)           ((a) > (b) ? (a) : (b))
#define CLAMP(a, lo, hi)    (MIN(MAX((a), (lo)), (hi)))

#define SECTION_TILES       (TILES_PER_CHUNK_WIDTH * TILES_PER_CHUNK_HEIGHT)
#define CHUNK_UNITS         (TILES_PER_CHUNK_WIDTH * X_COORDS_PER_TILE)
/* How far from the map the strip has come to lie on the ground mesh */
#define BEND_UNITS          (4.0f * X_COORDS_PER_TILE)

struct doodad_mesh{
    GLuint  VAO;
    GLsizei nverts;
    GLuint  texture;
};

struct borders_ctx{
    GLuint                 ground_VAO;
    GLuint                 ground_VBO;
    GLuint                 ground_EBO;
    size_t                 nsections;
    struct render_private *sections;
    struct doodad_mesh     doodads[BORDER_MODELS];
    GLuint                 instance_VBO;
    /* This frame's. What it points to is only there while the frame is drawn. */
    struct scene_borders   scene;
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static struct borders_ctx s_ctx;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static void upload_ground(const struct border_build *build)
{
    if(!s_ctx.ground_VAO) {
        glGenVertexArrays(1, &s_ctx.ground_VAO);
        glGenBuffers(1, &s_ctx.ground_VBO);
        glGenBuffers(1, &s_ctx.ground_EBO);
    }
    glBindVertexArray(s_ctx.ground_VAO);
    glBindBuffer(GL_ARRAY_BUFFER, s_ctx.ground_VBO);
    glBufferData(GL_ARRAY_BUFFER, build->nverts * sizeof(struct border_vert), build->verts, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ctx.ground_EBO);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, build->nindices * sizeof(uint32_t), build->indices, GL_STATIC_DRAW);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(struct border_vert), (void*)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(struct border_vert), 
        (void*)offsetof(struct border_vert, normal));
    glEnableVertexAttribArray(1);
    glBindVertexArray(0);
}

/* The ground mesh at a point, which may be on an edge of one of its cells */
static void ground_at(const struct border_build *build, float x, float z, float *out_y, vec3_t *out_normal)
{
    float fc = (build->map_pos.x + BORDER_DEPTH - x) / BORDER_CELL;
    float fr = (z - (build->map_pos.z - BORDER_DEPTH)) / BORDER_CELL;
    fc = CLAMP(fc, 0.0f, build->ncols - 1.001f);
    fr = CLAMP(fr, 0.0f, build->nrows - 1.001f);
    int c = fc, r = fr;
    fc -= c;
    fr -= r;

    const struct border_vert *near_row = &build->verts[r * build->ncols + c];
    const struct border_vert *corners[4] = {
        near_row, near_row + 1, near_row + build->ncols, near_row + build->ncols + 1
    };
    const float weights[4] = {
        (1.0f - fc) * (1.0f - fr), fc * (1.0f - fr), (1.0f - fc) * fr, fc * fr
    };
    *out_y = 0.0f;
    *out_normal = (vec3_t){0.0f, 0.0f, 0.0f};
    for(int i = 0; i < 4; i++) {
        vec3_t normal = corners[i]->normal;
        PFM_Vec3_Scale(&normal, weights[i], &normal);
        PFM_Vec3_Add(out_normal, &normal, out_normal);
        *out_y += corners[i]->pos.y * weights[i];
    }
    PFM_Vec3_Normal(out_normal, out_normal);
}

/* How far past the low and the high bound a coordinate is, of the distance that
 * the strip bends over and eased, with how that changes along the coordinate
 */
static float eased_past(float val, float lo, float hi, float *out_slope)
{
    float past = MAX(MAX(lo - val, val - hi), 0.0f) / BEND_UNITS;
    float sign = (val < lo) ? -1.0f : 1.0f;
    past = MIN(past, 1.0f);
    *out_slope = sign * 6.0f * past * (1.0f - past) / BEND_UNITS;
    return past * past * (3.0f - 2.0f * past);
}

/* At the map the strip is as its tiles are, and from some way out as the ground mesh is */
static void bend_to_ground(const struct border_build *build, struct terrain_vert *vert, bool top)
{
    float slope_x, slope_z;
    float ease_x = eased_past(vert->pos.x, build->map_pos.x - build->width, build->map_pos.x, &slope_x);
    float ease_z = eased_past(vert->pos.z, build->map_pos.z, build->map_pos.z + build->height, &slope_z);
    float ground = 1.0f - (1.0f - ease_x) * (1.0f - ease_z);

    float y;
    vec3_t normal;
    ground_at(build, vert->pos.x, vert->pos.z, &y, &normal);
    float rise = y - vert->pos.y;
    vert->pos.y += rise * ground;
    if(!top || vert->normal.y < 0.01f)
        return;

    float dx = -vert->normal.x / vert->normal.y * (1.0f - ground) - normal.x / normal.y * ground
             + rise * slope_x * (1.0f - ease_z);
    float dz = -vert->normal.z / vert->normal.y * (1.0f - ground) - normal.z / normal.y * ground
             + rise * slope_z * (1.0f - ease_x);
    vert->normal = (vec3_t){-dx, 1.0f, -dz};
    PFM_Vec3_Normal(&vert->normal, &vert->normal);
}

static void build_strip_tile(const struct border_build *build, const struct tile_desc *td, 
                             struct terrain_vert *out)
{
    R_GL_TileBuildVerts(build->widened, td, out);
    for(int i = 0; i < VERTS_PER_TILE; i++) {
        out[i].pos.x += build->map_pos.x - (td->chunk_c - 1) * CHUNK_UNITS;
        out[i].pos.z += build->map_pos.z + (td->chunk_r - 1) * CHUNK_UNITS;
        bend_to_ground(build, &out[i], i >= 4 * VERTS_PER_SIDE_FACE);
    }
}

static void upload_strip(const struct border_build *build)
{
    bool first_time = !s_ctx.sections;
    if(first_time) {
        s_ctx.sections = PF_CALLOC(build->nsections, sizeof(struct render_private));
        s_ctx.nsections = s_ctx.sections ? build->nsections : 0;
    }
    struct terrain_vert *verts = PF_MALLOC(SECTION_TILES * VERTS_PER_TILE * sizeof(struct terrain_vert));
    if(!verts || !s_ctx.sections)
        goto out;
    assert(s_ctx.nsections == build->nsections);

    const struct tile_desc *tiles = build->tiles;
    for(int i = 0; i < s_ctx.nsections; i++) {

        size_t ntiles = build->section_ntiles[i];
        for(int j = 0; j < SECTION_TILES; j++) {
            struct terrain_vert *tile = &verts[j * VERTS_PER_TILE];
            if(j < ntiles) {
                build_strip_tile(build, &tiles[j], tile);
                continue;
            }
            /* What is left of the section is a tile with no size */
            memcpy(tile, tile - VERTS_PER_TILE, VERTS_PER_TILE * sizeof(struct terrain_vert));
            for(int k = 1; k < VERTS_PER_TILE; k++) {
                tile[k].pos = tile[0].pos;
            }
        }
        tiles += ntiles;

        struct render_private *priv = &s_ctx.sections[i];
        if(first_time) {
            priv->vertex_stride = sizeof(vec3_t);
            priv->mesh.num_verts = SECTION_TILES * VERTS_PER_TILE;
            R_GL_InitChunk(priv, "terrain-shadowed", verts);
        }else{
            R_GL_TileUpload(priv, verts, 0, SECTION_TILES);
        }
    }
out:
    PF_FREE(verts);
}

static void blend_map_edge(const struct border_build *build)
{
    const struct tile_desc *tiles = build->edge_tiles;
    for(int i = 0; i < build->nedge_chunks; i++) {
        const struct border_edge_chunk *chunk = &build->edge_chunks[i];
        R_GL_TileUpdate(chunk->rprivate, build->widened, tiles, &chunk->count);
        tiles += chunk->count;
    }
}

static void doodad_mesh_init(const struct render_private *priv, struct doodad_mesh *out)
{
    GLuint vbo;
    size_t offset;
    R_GL_Batch_MeshGetStorage(priv, &vbo, &offset);

    glGenVertexArrays(1, &out->VAO);
    glBindVertexArray(out->VAO);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, priv->vertex_stride, (void*)offset);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, priv->vertex_stride, 
        (void*)(offset + offsetof(struct vertex, uv)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, priv->vertex_stride, 
        (void*)(offset + offsetof(struct vertex, normal)));
    glEnableVertexAttribArray(2);

    glEnableVertexAttribArray(3);
    glVertexAttribDivisor(3, 1);
    glEnableVertexAttribArray(4);
    glVertexAttribDivisor(4, 1);
    glBindVertexArray(0);

    out->nverts = priv->mesh.num_verts;
    out->texture = priv->materials[0].texture.id;
}

static void set_uniforms(void)
{
    const struct scene_borders *scene = &s_ctx.scene;
    R_GL_StateSet(GL_U_BORDER_MATS, (struct uval){
        .type = UTYPE_IVEC4,
        .val.as_ivec4 = {scene->mats[0], scene->mats[1], scene->mats[2], 0}
    });
    R_GL_StateSet(GL_U_BORDER_HIDDEN, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = scene->hidden || !scene->shown
    });
}

static void draw_doodads(void)
{
    const struct scene_borders *scene = &s_ctx.scene;
    size_t total = 0;
    for(int i = 0; i < BORDER_MODELS; i++) {
        total += scene->ndoodads[i];
    }
    if(total == 0)
        return;

    if(!s_ctx.instance_VBO)
        glGenBuffers(1, &s_ctx.instance_VBO);
    glBindBuffer(GL_ARRAY_BUFFER, s_ctx.instance_VBO);
    glBufferData(GL_ARRAY_BUFFER, total * sizeof(struct border_doodad), scene->doodads, GL_STREAM_DRAW);

    R_GL_StateSet(GL_U_TEXTURE0, (struct uval){ .type = UTYPE_INT, .val.as_int = 0 });
    R_GL_Shader_Install("border-mountain");

    size_t first = 0;
    for(int i = 0; i < BORDER_MODELS; i++) {

        const struct doodad_mesh *mesh = &s_ctx.doodads[i];
        if(scene->ndoodads[i] == 0)
            continue;

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, mesh->texture);
        glBindVertexArray(mesh->VAO);
        size_t base = first * sizeof(struct border_doodad);
        glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(struct border_doodad), (void*)base);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(struct border_doodad), 
            (void*)(base + offsetof(struct border_doodad, scale_xz)));
        glDrawArraysInstanced(GL_TRIANGLES, 0, mesh->nverts, scene->ndoodads[i]);
        first += scene->ndoodads[i];
    }
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void R_GL_Borders_Build(struct border_build *build)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    upload_ground(build);
    upload_strip(build);
    blend_map_edge(build);
    M_Borders_FreeBuild(build);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_Borders_SetModels(void **rprivates)
{
    ASSERT_IN_RENDER_THREAD();
    for(int i = 0; i < BORDER_MODELS; i++) {
        if(rprivates[i])
            doodad_mesh_init(rprivates[i], &s_ctx.doodads[i]);
    }
    GL_ASSERT_OK();
}

void R_GL_Borders_Shutdown(void)
{
    ASSERT_IN_RENDER_THREAD();

    for(int i = 0; i < s_ctx.nsections; i++) {
        R_GL_FreeChunk(&s_ctx.sections[i].mesh);
    }
    PF_FREE(s_ctx.sections);
    for(int i = 0; i < BORDER_MODELS; i++) {
        if(s_ctx.doodads[i].VAO)
            glDeleteVertexArrays(1, &s_ctx.doodads[i].VAO);
    }
    if(s_ctx.ground_VAO) {
        glDeleteVertexArrays(1, &s_ctx.ground_VAO);
        glDeleteBuffers(1, &s_ctx.ground_VBO);
        glDeleteBuffers(1, &s_ctx.ground_EBO);
    }
    if(s_ctx.instance_VBO)
        glDeleteBuffers(1, &s_ctx.instance_VBO);
    memset(&s_ctx, 0, sizeof(s_ctx));
    GL_ASSERT_OK();
}

void R_GL_Borders_Begin(const struct scene_borders *borders)
{
    ASSERT_IN_RENDER_THREAD();
    s_ctx.scene = *borders;
    set_uniforms();
}

/* Must be called with the terrain's state set up, between R_GL_MapBegin and R_GL_MapEnd */
void R_GL_Borders_Draw(void)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    const struct scene_borders *scene = &s_ctx.scene;
    if(!scene->shown || !s_ctx.ground_VAO)
        GL_PERF_RETURN_VOID();

    GL_PERF_PUSH_GROUP(0, "borders");
    /* First, as they cover much of the ground, which takes longer to shade */
    draw_doodads();

    mat4x4_t identity;
    PFM_Mat4x4_Identity(&identity);
    GLuint strip_prog = R_GL_Shader_GetProgForName("terrain-border-strip");
    for(int i = 0; i < scene->nsections; i++) {
        if(scene->sections[i] < s_ctx.nsections)
            R_GL_DrawChunkWith(&s_ctx.sections[scene->sections[i]], &identity, strip_prog);
    }

    if(scene->nblocks > 0) {
        R_GL_Shader_Install("terrain-border");
        R_GL_ShadowMapBind();
        glBindVertexArray(s_ctx.ground_VAO);
        for(int i = 0; i < scene->nblocks; i++) {
            glDrawElements(GL_TRIANGLES, scene->block_count[i], GL_UNSIGNED_INT,
                (void*)(scene->block_first[i] * sizeof(uint32_t)));
        }
        glBindVertexArray(0);
    }

    GL_PERF_POP_GROUP();
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_Borders_DrawTops(int section, GLuint prog)
{
    ASSERT_IN_RENDER_THREAD();
    if(section >= s_ctx.nsections)
        return;
    mat4x4_t identity;
    PFM_Mat4x4_Identity(&identity);
    R_GL_DrawChunkTops(&s_ctx.sections[section], &identity, prog);
}

float R_GL_Borders_WaterMargin(void)
{
    return (s_ctx.scene.shown && s_ctx.scene.edge_water) ? BORDER_DEPTH : 0.0f;
}
