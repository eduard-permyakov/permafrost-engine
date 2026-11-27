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
#define MEM_FILE_SUB MEM_SUB_RENDER_ASSET_LOAD

#include "public/render.h"
#include "public/render_ctrl.h"
#include "render_private.h"
#include "gl_vertex.h"
#include "gl_material.h"
#include "gl_render.h"
#include "gl_batch.h"
#include "gl_assert.h"
#include "gl_shader.h"

#include "../main.h"
#include "../perf/public/perf.h"
#include "../asset/public/asset_load.h"
#include "../asset/public/asset_cache.h"
#include "../map/public/tile.h"
#include "../settings.h"
#include "../lib/public/pf_string.h"

#include <assert.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_RENDER, MEM_SUB_RENDER_ASSET_LOAD)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_ASSET_LOAD)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_ASSET_LOAD)

#define STREVAL(a) STR(a)
#define STR(a) #a

#define ARR_SIZE(a) (sizeof(a)/sizeof(a[0]))


/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static bool al_read_vertex(SDL_RWops *stream, struct vertex *out, 
                           char out_weights_line[])
{
    char line[MAX_LINE_LEN];

    READ_LINE(stream, line, fail); 
    if(!sscanf(line, "v %f %f %f", &out->pos.x, &out->pos.y, &out->pos.z))
        goto fail;

    READ_LINE(stream, line, fail); 
    if(!sscanf(line, "vt %f %f", &out->uv.x, &out->uv.y))
        goto fail;

    READ_LINE(stream, line, fail); 
    if(!sscanf(line, "vn %f %f %f", &out->normal.x, &out->normal.y, &out->normal.z))
        goto fail;

    /* This really should have been after the material in the PFOBJ format, so 
     * it could be treated as an optional footer. Oh well... */
    READ_LINE(stream, out_weights_line, fail);

    READ_LINE(stream, line, fail); 
    if(!sscanf(line, "vm %d", &out->material_idx))
        goto fail;

    return true;
fail:
    return false;
}

static bool al_read_anim_vertex(SDL_RWops *stream, struct anim_vert *out)
{
    char line[MAX_LINE_LEN];
    char *string = line;
    char *saveptr;
    int i;

    if(!al_read_vertex(stream, (struct vertex*)out, line))
        goto fail;

    if(!strstr(line, "vw"))
        goto fail;

    /* Write 0.0 weights by default */
    memset(out->weights, 0, sizeof(out->weights));
    memset(out->joint_indices, 0, sizeof(out->joint_indices));

    /* Consume the first token, the attribute name 'vw' */
    string = pf_strtok_r(line, " \t", &saveptr);
    for(i = 0; i < 6; i++) {

        string = pf_strtok_r(NULL, " \t", &saveptr);
        if(!string)
            break;

        int idx;
        if(!sscanf(string, "%d/%f", &idx, &out->weights[i]))
            goto fail;
        out->joint_indices[i] = idx;
    }

    if(i == 0)
        goto fail;

    return true;
fail:
    return false;
}

static bool al_read_material(SDL_RWops *stream, const char *basedir, struct material *out, bool *out_null)
{
    char line[MAX_LINE_LEN];

    /* Consume the first line with the name - we don't use it currently */
    READ_LINE(stream, line, fail);

    char *saveptr;
    char *mat_name = pf_strtok_r(line, " \t\n", &saveptr);
    mat_name = pf_strtok_r(NULL, " \t\n", &saveptr);
    if(0 == strcmp(mat_name, "__none__")) {
        *out_null = true;
        return true;
    }

    READ_LINE(stream, line, fail);
    if(!sscanf(line, " ambient %f", &out->ambient_intensity))
        goto fail;

    READ_LINE(stream, line, fail);
    if(!sscanf(line, " diffuse %f %f %f", &out->diffuse_clr.x, &out->diffuse_clr.y, &out->diffuse_clr.z))
        goto fail;

    READ_LINE(stream, line, fail);
    if(!sscanf(line, " specular %f %f %f", &out->specular_clr.x, &out->specular_clr.y, &out->specular_clr.z))
        goto fail;

    READ_LINE(stream, line, fail);
    if(!sscanf(line, " texture %" STREVAL(sizeof(out->texname)) "s",  out->texname))
        goto fail;
    out->texname[sizeof(out->texname)-1] = '\0';

    R_PushCmd((struct rcmd){
        .func = R_GL_Texture_GetOrLoadBaked,
        .nargs = 3,
        .args = {
            R_PushArg(basedir, strlen(basedir) + 1),
            R_PushArg(out->texname, strlen(out->texname) + 1),
            &out->texture.id,
        },
    });

    *out_null = false;
    return true;

fail:
    return false;
}

size_t R_AL_PrivBuffSize(const struct pfobj_hdr *header)
{
    size_t ret = 0;

    ret += sizeof(struct render_private);
    ret += header->num_materials * sizeof(struct material);

    return ret;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

/*
 * Render private buff layout:
 *
 *  +---------------------------------+ <-- base
 *  | struct render_private[1]        |
 *  +---------------------------------+
 *  | struct material[num_materials]  |
 *  +---------------------------------+
 *
 */

void *R_AL_PrivFromStream(const char *base_path, const struct pfobj_hdr *header, SDL_RWops *stream,
                          void **out_vbuff, size_t *out_vbuff_size)
{
    PERF_ENTER();
    /* Draws bind a texture unit per material, and batches hold this many */
    if(header->num_materials > MAX_MATERIALS) {
        fprintf(stderr, "Model has %d materials, more than the %d supported\n",
            (int)header->num_materials, MAX_MATERIALS);
        PERF_RETURN(NULL);
    }

    struct render_private *priv = PF_MALLOC(R_AL_PrivBuffSize(header));
    if(!priv)
        goto fail_alloc_priv;

    bool anim = (header->num_as > 0);
    priv->vertex_stride = anim ? sizeof(struct anim_vert) : sizeof(struct vertex);

    size_t vbuff_sz = header->num_verts * priv->vertex_stride;
    void *vbuff = PF_MALLOC(vbuff_sz);
    if(!vbuff)
        goto fail_alloc_vbuff;

    priv->mesh.num_verts = header->num_verts;
    priv->num_materials = header->num_materials;
    priv->materials = (void*)(priv + 1);

    for(int i = 0; i < header->num_verts; i++) {

        bool status;
        char ignoreline[MAX_LINE_LEN];

        if(anim) {
            status = al_read_anim_vertex(stream, ((struct anim_vert*)vbuff) + i);
        }else{
            status = al_read_vertex(stream, ((struct vertex*)vbuff) + i, ignoreline);
        }
        if(!status)
            goto fail_parse;
    }

    for(int i = 0; i < header->num_materials; i++) {

        bool null;
        priv->materials[i].texture.tunit = GL_TEXTURE0 + i;
        priv->materials[i].texture.id = -1;
        if(!al_read_material(stream, base_path, &priv->materials[i], &null)) 
            goto fail_parse;
        assert(!null);
    }

    const char *shader = anim ? "mesh.animated.textured-phong-shadowed" 
                              : "mesh.static.textured-phong-shadowed";

    R_PushCmd((struct rcmd){
        .func = R_GL_InitObject,
        .nargs = 3,
        .args = {
            priv,
            (void*)shader,
            R_PushArg(vbuff, vbuff_sz),
        },
    });

    /* The push above copied the verts into the command stream; hand our copy
     * back for caching if the caller wants it, otherwise drop it. */
    if(out_vbuff) {
        *out_vbuff = vbuff;
        *out_vbuff_size = vbuff_sz;
    }else{
        PF_FREE(vbuff);
    }
    PERF_RETURN(priv);

fail_parse:
    PF_FREE(vbuff);
fail_alloc_vbuff:
    PF_FREE(priv);
fail_alloc_priv:
    PERF_RETURN(NULL);
}

void *R_AL_PrivFromCache(const char *base_path, const struct pfobj_cache *cache)
{
    PERF_ENTER();

    /* A consistent blob is exactly the buffer the header describes; reject a
     * mismatch rather than read materials past the end of a corrupt entry. */
    if(cache->render_priv_size != R_AL_PrivBuffSize(&cache->hdr))
        PERF_RETURN(NULL);

    struct render_private *priv = PF_MALLOC(cache->render_priv_size);
    if(!priv)
        PERF_RETURN(NULL);

    memcpy(priv, cache->render_priv, cache->render_priv_size);

    /* The cached 'materials' pointer is run-local; re-base it. The mesh, shader
     * and batch fields are re-derived by R_GL_InitObject, exactly as on a parse. */
    priv->materials = (void*)(priv + 1);

    for(int i = 0; i < cache->hdr.num_materials; i++) {

        priv->materials[i].texture.tunit = GL_TEXTURE0 + i;
        priv->materials[i].texture.id = -1;
        R_PushCmd((struct rcmd){
            .func = R_GL_Texture_GetOrLoadBaked,
            .nargs = 3,
            .args = {
                R_PushArg(base_path, strlen(base_path) + 1),
                R_PushArg(priv->materials[i].texname, strlen(priv->materials[i].texname) + 1),
                &priv->materials[i].texture.id,
            },
        });
    }

    bool anim = (cache->hdr.num_as > 0);
    const char *shader = anim ? "mesh.animated.textured-phong-shadowed"
                              : "mesh.static.textured-phong-shadowed";

    R_PushCmd((struct rcmd){
        .func = R_GL_InitObject,
        .nargs = 3,
        .args = {
            priv,
            (void*)shader,
            R_PushArg(cache->verts, cache->verts_size),
        },
    });

    PERF_RETURN(priv);
}

void R_AL_DumpPrivate(FILE *stream, void *priv_data)
{
    struct render_private *priv = priv_data;

    /* Entity meshes keep their vertex data in the shared batch; terrain meshes
     * own a VBO directly. */
    const struct vertex *vbuff;
    if(priv->mesh.type == MESH_TYPE_BATCHED_INDIRECT) {
        vbuff = R_GL_Batch_MeshVertsMap(priv);
    }else{
        glBindBuffer(GL_ARRAY_BUFFER, priv->mesh.VBO);
        vbuff = glMapBuffer(GL_ARRAY_BUFFER, GL_READ_ONLY);
    }
    assert(vbuff);

    /* Write verticies */
    for(int i = 0; i < priv->mesh.num_verts; i++) {

        struct vertex *v = (struct vertex*)(((char*)vbuff) + priv->vertex_stride * i);

        fprintf(stream, "v %.6f %.6f %.6f\n", v->pos.x, v->pos.y, v->pos.z); 
        fprintf(stream, "vt %.6f %.6f \n", v->uv.x, v->uv.y); 
        fprintf(stream, "vn %.6f %.6f %.6f\n", v->normal.x, v->normal.y, v->normal.z);

        fprintf(stream, "vw ");
        if(strstr("animated", R_GL_Shader_GetName(priv->shader_prog))) {
            for(int j = 0; j < 6; j++) {

                struct anim_vert *av = (struct anim_vert*)v;
                if(av->weights[j]) {
                    fprintf(stream, "%d/%.6f ", av->joint_indices[j], av->weights[j]);
                }
            }
        }

        fprintf(stream, "\n");
        fprintf(stream, "vm %d\n", v->material_idx); 
    }

    if(priv->mesh.type == MESH_TYPE_BATCHED_INDIRECT) {
        R_GL_Batch_MeshVertsUnmap(priv);
    }else{
        glUnmapBuffer(GL_ARRAY_BUFFER);
    }

    /* Write materials */
    for(int i = 0; i < priv->num_materials; i++) {
    
        struct material *m = &priv->materials[i];

        /* We don't keep track of the material names; this isn't strictly necessary */
        char name[32];
        pf_snprintf(name, sizeof(name), "Material.%d", i + 1);

        fprintf(stream, "material %s\n", name);
        fprintf(stream, "\tambient %.6f\n", m->ambient_intensity);
        fprintf(stream, "\tdiffuse %.6f %.6f %.6f\n", 
            m->diffuse_clr.x, m->diffuse_clr.y, m->diffuse_clr.z);
        fprintf(stream, "\tspecular %.6f %.6f %.6f\n", 
            m->specular_clr.x, m->specular_clr.y, m->specular_clr.z);
        fprintf(stream, "\ttexture %s\n", m->texname);
    }
}

size_t R_AL_PrivBuffSizeForChunk(size_t tiles_width, size_t tiles_height, size_t num_mats)
{
    size_t ret = 0;

    ret += sizeof(struct render_private);
    ret += sizeof(struct material) * num_mats;

    return ret;
}

void R_AL_FreeChunkPriv(void *priv_buff)
{
    struct render_private *priv = priv_buff;
    R_PushCmd((struct rcmd){
        .func = R_GL_FreeChunk,
        .nargs = 1,
        .args = { R_PushArg(&priv->mesh, sizeof(priv->mesh)) },
    });
}

bool R_AL_InitPrivFromTiles(const struct map *map, int chunk_r, int chunk_c,
                            const struct tile *tiles, size_t width, size_t height,
                            void *priv_buff, const char *basedir)
{
    PERF_ENTER();
    ASSERT_IN_MAIN_THREAD();

    size_t num_verts = VERTS_PER_TILE * (width * height);

    struct render_private *priv = priv_buff;
    char *unused_base = (char*)priv_buff + sizeof(struct render_private);
    size_t vbuff_sz = num_verts * sizeof(struct terrain_vert);

    struct terrain_vert *vbuff = PF_MALLOC(vbuff_sz);
    if(!vbuff)
        goto fail_alloc;

    priv->vertex_stride = sizeof(vec3_t);
    priv->mesh.num_verts = num_verts;
    priv->materials = (void*)unused_base;
    priv->num_materials = 0;

    for(int r = 0; r < height; r++) {
    for(int c = 0; c < width;  c++) {

        struct terrain_vert *vert_base = &vbuff[ (r * width + c) * VERTS_PER_TILE ];
        struct tile_desc td = (struct tile_desc){chunk_r, chunk_c, r, c};
        R_TileGetVertices(map, td, vert_base);
    }}

    const char *shader = "terrain-shadowed";
    R_PushCmd((struct rcmd){
        .func = R_GL_InitChunk,
        .nargs = 3,
        .args = {
            priv,
            (void*)shader,
            R_PushArg(vbuff, vbuff_sz),
        },
    });

    PF_FREE(vbuff);
    PERF_RETURN(true);

fail_alloc:
    PERF_RETURN(false);
}

