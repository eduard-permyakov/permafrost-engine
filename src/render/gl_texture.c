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
#define MEM_FILE_SUB MEM_SUB_RENDER_GL_TEXTURE

#include "public/render.h"
#include "render_private.h"
#include "gl_texture.h"
#include "gl_state.h"
#include "gl_assert.h"

#define GPU_MEM_FILE_SYS GPU_MEM_SYS_GL_TEXTURE
#include "gl_mem.h"
#include "gl_material.h"
#include "gl_image_quilt.h"
#include "gl_swapchain.h"
#include "gl_render.h"
#include "../lib/public/stb_image.h"
#include "../lib/public/stb_image_resize.h"
#include "../lib/public/khash.h"
#include "../lib/public/pf_string.h"
#include "../perf/public/mem.h"
#include "../ui/public/loading_screen.h"
#include "../config.h"
#include "../main.h"
#include "../asset/public/asset_cache.h"

#include <string.h>
#include <assert.h>
#include <math.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_TEXTURE)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_TEXTURE)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_TEXTURE)


#define MIN(a, b)       ((a) < (b) ? (a) : (b))
#define MAX(a, b)       ((a) > (b) ? (a) : (b))
#define MAX3(a, b, c)   (MAX((a), MAX((b), (c))))
#define ARR_SIZE(a)     (sizeof(a)/sizeof((a)[0]))

/* Tilesets are baked as RGBA layers (TILESET_NUM_TILES per material, from
 * gl_image_quilt.h), matching the final on-GPU format. */
#define TILESET_CACHE_CHANNELS  (4)
/* The RTS camera foreshortens upright walls and cloth as much as the ground */
#define ARR_ANISOTROPY          (4.0f)
#define DXT5_BLOCK_BYTES        (16)
#define NO_SLICE                (-1)

KHASH_MAP_INIT_STR(tex, GLuint)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static khash_t(tex) *s_name_tex_table;
static GLuint        s_null_tex;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static bool texture_gl_init(const char *path, GLuint *out)
{
    ASSERT_IN_RENDER_THREAD();

    GLuint ret;
    int width, height, nr_channels;
    unsigned char *data;
    
    data = stbi_load(path, &width, &height, &nr_channels, 0);
    if(!data)
        goto fail_load;

    glActiveTexture(GL_TEXTURE0);
    glGenTextures(1, &ret);
    glBindTexture(GL_TEXTURE_2D, ret);

    if(nr_channels != 3 && nr_channels != 4)
        goto fail_format;

    GLint format = (nr_channels == 3) ? GL_RGB : GL_RGBA;
    glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, format, GL_UNSIGNED_BYTE, data);
    glGenerateMipmap(GL_TEXTURE_2D);

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, LOD_BIAS);

    stbi_image_free(data);
    *out = ret;
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;

fail_format:
    stbi_image_free(data);
fail_load:
    glBindTexture(GL_TEXTURE_2D, 0);
    return false;
}

static void texture_make_null(GLuint *out)
{
    ASSERT_IN_RENDER_THREAD();

    glActiveTexture(GL_TEXTURE0);
    glGenTextures(1, out);
    glBindTexture(GL_TEXTURE_2D, *out);

    unsigned char data[] = {0, 0, 0};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 1, 1, 0, GL_RGB, GL_UNSIGNED_BYTE, data);
    glGenerateMipmap(GL_TEXTURE_2D);

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, LOD_BIAS);

    glBindTexture(GL_TEXTURE_2D, 0);
    GL_ASSERT_OK();
}

static size_t texture_arr_num_mip_levels(GLuint tex)
{
    int max_lvl;
    glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
    glGetTexParameteriv(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, &max_lvl);

    int w, h;
    glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, 0, GL_TEXTURE_WIDTH, &w);
    glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, 0, GL_TEXTURE_HEIGHT, &h);

    size_t nmips = 1 + floor(log2(MAX(w, h)));

    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    return MIN(max_lvl + 1, nmips);
}

/* Model slices are kept DXT5-compressed where the driver allows, which holds
 * them at four times the resolution for the memory of plain RGBA. Copying
 * slices between arrays then needs ARB_copy_image, as a blit cannot write a
 * compressed texture.
 */
static GLenum arr_internal_format(void)
{
    if(GLEW_EXT_texture_compression_s3tc && GLEW_ARB_copy_image)
        return GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    return GL_RGBA8;
}

static int arr_num_levels(void)
{
    return 1 + (int)floor(log2(CONFIG_ARR_TEX_RES));
}

static void arr_alloc_levels(size_t num_elems)
{
    GLenum ifmt = arr_internal_format();
    for(int lvl = 0; lvl < arr_num_levels(); lvl++) {
        int res = MAX(1, CONFIG_ARR_TEX_RES >> lvl);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, lvl, ifmt, res, res, num_elems, 0,
            GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
}

static void arr_set_anisotropy(void)
{
    if(!GLEW_EXT_texture_filter_anisotropic)
        return;
    GLfloat max_aniso = 1.0f;
    glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &max_aniso);
    glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY_EXT, MIN(ARR_ANISOTROPY, max_aniso));
}

/* Uploads an image and its mip chain, halved on the CPU, to a slice of the bound
 * array or, with none, to the bound 2D texture; the driver compresses each level
 * as it goes in
 */
static bool arr_upload_levels(int slice, const GLubyte *rgba)
{
    const size_t half_sz = (size_t)(CONFIG_ARR_TEX_RES / 2) * (CONFIG_ARR_TEX_RES / 2) * 4;
    GLubyte *bufs[2] = {PF_MALLOC(half_sz), PF_MALLOC(half_sz)};

    const GLubyte *level = rgba;
    int res = CONFIG_ARR_TEX_RES;
    bool ret = false;
    for(int lvl = 0; lvl < arr_num_levels(); lvl++) {

        if(slice == NO_SLICE) {
            glTexImage2D(GL_TEXTURE_2D, lvl, arr_internal_format(), res, res, 0,
                GL_RGBA, GL_UNSIGNED_BYTE, level);
        }else{
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY, lvl, 0, 0, slice, res, res, 1,
                GL_RGBA, GL_UNSIGNED_BYTE, level);
        }
        if(res == 1) {
            ret = true;
            break;
        }
        if(!bufs[0] || !bufs[1])
            break;

        GLubyte *dst = bufs[lvl % 2];
        if(!stbir_resize_uint8(level, res, res, 0, dst, res / 2, res / 2, 0, 4))
            break;
        level = dst;
        res /= 2;
    }

    PF_FREE(bufs[0]);
    PF_FREE(bufs[1]);
    return ret;
}

static size_t dxt5_level_bytes(int res)
{
    size_t nblocks = (res + 3) / 4;
    return nblocks * nblocks * DXT5_BLOCK_BYTES;
}

static size_t dxt5_chain_bytes(void)
{
    size_t ret = 0;
    for(int lvl = 0; lvl < arr_num_levels(); lvl++) {
        ret += dxt5_level_bytes(MAX(1, CONFIG_ARR_TEX_RES >> lvl));
    }
    return ret;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool R_GL_Texture_Init(void)
{
    ASSERT_IN_RENDER_THREAD();

    s_name_tex_table = kh_init(tex);
    texture_make_null(&s_null_tex);

    return (s_name_tex_table != NULL);
}

void R_GL_Texture_Shutdown(void)
{
    ASSERT_IN_RENDER_THREAD();

    const char *key;
    GLuint curr;

    kh_foreach(s_name_tex_table, key, curr, {
        glDeleteTextures(1, &curr); 
        PF_FREE(key);
    });
    kh_destroy(tex, s_name_tex_table);
    glDeleteTextures(1, &s_null_tex); 
}

bool R_GL_Texture_GetForName(const char *basedir, const char *name, GLuint *out)
{
    ASSERT_IN_RENDER_THREAD();

    char qualname[512];
    pf_snprintf(qualname, sizeof(qualname), "%s/%s", basedir, name);

    khiter_t k;
    if((k = kh_get(tex, s_name_tex_table, qualname)) == kh_end(s_name_tex_table)) {
        *out = s_null_tex;
        return false;
    }

    *out = kh_val(s_name_tex_table, k);
    return true;
}

bool R_GL_Texture_GetForNameUnqualified(const char *name, GLuint *out)
{
    ASSERT_IN_RENDER_THREAD();

    khiter_t k;
    if((k = kh_get(tex, s_name_tex_table, name)) == kh_end(s_name_tex_table)) {
        *out = s_null_tex;
        return false;
    }

    *out = kh_val(s_name_tex_table, k);
    return true;
}

bool R_GL_Texture_Load(const char *basedir, const char *name, GLuint *out)
{
    ASSERT_IN_RENDER_THREAD();

    GLuint ret;
    khiter_t k;
    char texture_path[512], texture_path_maps[512];

    if((k = kh_get(tex, s_name_tex_table, name)) != kh_end(s_name_tex_table))
        goto fail;

    if(basedir) {
        pf_snprintf(texture_path, sizeof(texture_path), "%s/%s", basedir, name);
    }else{
        texture_path[0] = '\0';
    }
    pf_snprintf(texture_path_maps, sizeof(texture_path_maps), "%s/assets/map_textures/%s", g_basepath, name);

    if(!texture_gl_init(texture_path, &ret)
    && !texture_gl_init(texture_path_maps, &ret))
        goto fail;

    int put_ret;
    k = kh_put(tex, s_name_tex_table, pf_strdup(texture_path), &put_ret);
    assert(put_ret != -1 && put_ret != 0);
    kh_value(s_name_tex_table, k) = ret;

    *out = ret;
    GL_ASSERT_OK();
    return true;

fail:
    return false;
}

bool R_GL_Texture_AddExisting(const char *name, GLuint id)
{
    ASSERT_IN_RENDER_THREAD();

    khiter_t k;
    if((k = kh_get(tex, s_name_tex_table, name)) != kh_end(s_name_tex_table))
        return false;

    int put_ret;
    k = kh_put(tex, s_name_tex_table, pf_strdup(name), &put_ret);
    assert(put_ret != -1 && put_ret != 0);
    kh_value(s_name_tex_table, k) = id;
    return true;
}

void R_GL_Texture_Free(const char *basedir, const char *name)
{
    ASSERT_IN_RENDER_THREAD();

    char qualname[512];
    if(basedir) {
        pf_snprintf(qualname, sizeof(qualname), "%s/%s", basedir, name);
    }else{
        pf_strlcpy(qualname, name, sizeof(qualname));
    }

    khiter_t k;
    if((k = kh_get(tex, s_name_tex_table, qualname)) != kh_end(s_name_tex_table)) {

        GLuint id = kh_val(s_name_tex_table, k);
        glDeleteTextures(1, &id);
        PF_FREE(kh_key(s_name_tex_table, k));
        kh_del(tex, s_name_tex_table, k);
    }

    GL_ASSERT_OK();
}

void R_GL_Texture_Bind(const struct texture *text, GLuint shader_prog)
{
    ASSERT_IN_RENDER_THREAD();

    glActiveTexture(text->tunit);
    glBindTexture(GL_TEXTURE_2D, text->id);
    GLint sampler = text->tunit - GL_TEXTURE0;

    const char *uname_table[] = {
        GL_U_TEXTURE0,
        GL_U_TEXTURE1,
        GL_U_TEXTURE2,
        GL_U_TEXTURE3,
        GL_U_TEXTURE4,
        GL_U_TEXTURE5,
        GL_U_TEXTURE6,
        GL_U_TEXTURE7,
        GL_U_TEXTURE8,
        GL_U_TEXTURE9,
        GL_U_TEXTURE10,
        GL_U_TEXTURE11,
        GL_U_TEXTURE12,
        GL_U_TEXTURE13,
        GL_U_TEXTURE14,
        GL_U_TEXTURE15,
    };

    assert(sampler >= 0 && sampler < sizeof(uname_table)/sizeof(uname_table[0]));
    const char *uname = uname_table[sampler];

    R_GL_StateSet(uname, (struct uval){
        .type = UTYPE_INT,
        .val.as_int = sampler
    });
    R_GL_StateInstall(uname, shader_prog);

    GL_ASSERT_OK();
}

void R_GL_Texture_Dump(const struct texture *text, const char *filename)
{
    glBindTexture(GL_TEXTURE_2D, text->id);

    GLint width, height, iformat, level = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_HEIGHT, &height);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_INTERNAL_FORMAT, &iformat);

    unsigned char* data = PF_MALLOC(width * height * 3);
    if(!data)
        return;

    bool integer = false;
    switch(iformat) {
    case GL_RGB8I:
    case GL_RGB8UI:
    case GL_RGB16I:
    case GL_RGB16UI:
    case GL_RGB32I:
    case GL_RGB32UI:
    case GL_RGBA8I:
    case GL_RGBA8UI:
    case GL_RGBA16I:
    case GL_RGBA16UI:
    case GL_RGBA32I:
    case GL_RGBA32UI:
        integer = true;
    }

    GLuint format = integer ? GL_RGB_INTEGER : GL_RGB;
    glGetTexImage(GL_TEXTURE_2D, level, format, GL_UNSIGNED_BYTE, data);
    R_GL_Texture_WritePPM(filename, data, width, height);

    glBindTexture(GL_TEXTURE_2D, 0);
    PF_FREE(data);
}

void R_GL_Texture_DumpArray(const struct texture_arr *arr, const char *base)
{
    glBindTexture(GL_TEXTURE_2D_ARRAY, arr->id);

    GLint width, height, depth, iformat;
    glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, 0, GL_TEXTURE_DEPTH, &depth);
    glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, 0, GL_TEXTURE_INTERNAL_FORMAT, &iformat);

    unsigned char *data = PF_MALLOC(width * height * 3);
    if (!data)
        return;

    bool integer = false;
    switch(iformat) {
    case GL_RGB8I:
    case GL_RGB8UI:
    case GL_RGB16I:
    case GL_RGB16UI:
    case GL_RGB32I:
    case GL_RGB32UI:
    case GL_RGBA8I:
    case GL_RGBA8UI:
    case GL_RGBA16I:
    case GL_RGBA16UI:
    case GL_RGBA32I:
    case GL_RGBA32UI:
        integer = true;
    }
    GLuint format = integer ? GL_RGB_INTEGER : GL_RGB;

    for(int i = 0; i < depth; i++) {
    
        glGetTextureSubImage(arr->id, 0, 0, 0, i, width, height, 1, 
            format, GL_UNSIGNED_BYTE, width * height * 3, data);

        char filename[512];
        pf_snprintf(filename, sizeof(filename), "%s-%d.ppm", base, i);
        R_GL_Texture_WritePPM(filename, data, width, height);
    }

    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    PF_FREE(data);
}

void R_GL_Texture_ArrayAlloc(size_t num_elems, struct texture_arr *out, GLuint tunit)
{
    ASSERT_IN_RENDER_THREAD();

    glActiveTexture(tunit);
    out->tunit = tunit;
    glGenTextures(1, &out->id);
    glBindTexture(GL_TEXTURE_2D_ARRAY, out->id);

    arr_alloc_levels(num_elems);

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);

    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_LOD_BIAS, LOD_BIAS);
    arr_set_anisotropy();

    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
}

void R_GL_Texture_ArrayCopyElem(struct texture_arr *dst, int dst_idx, 
                                struct texture_arr *src, int src_idx,
                                int maxres)
{
    GLuint fbo;
    if(!GLEW_ARB_copy_image) {
        glGenFramebuffers(1, &fbo);    
    }
    GL_ASSERT_OK();

    for(int i = 0; i < texture_arr_num_mip_levels(dst->id); i++) {

        size_t mip_res = pow(0.5f, i) * maxres;
    
        if(GLEW_ARB_copy_image) {
            glCopyImageSubData(src->id, GL_TEXTURE_2D_ARRAY, i, 0, 0, src_idx,
                               dst->id, GL_TEXTURE_2D_ARRAY, i, 0, 0, dst_idx,
                               mip_res, mip_res, 1);
            GL_ASSERT_OK();
        }else{

            R_GL_StatePushRenderTarget(fbo);
            glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, src->id, i, src_idx);
            glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, dst->id, i, dst_idx);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glDrawBuffer(GL_COLOR_ATTACHMENT1);

            assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
            glBlitFramebuffer(0, 0, mip_res, mip_res, 0, 0, mip_res, mip_res, 
                              GL_COLOR_BUFFER_BIT, GL_NEAREST);
            R_GL_StatePopRenderTarget();
            GL_ASSERT_OK();
        }
    }

    if(!GLEW_ARB_copy_image) {
        glDeleteFramebuffers(1, &fbo);    
    }
}

/* Resolve a material texture to its base-path-relative cache key and source tag,
 * mirroring the search order of R_GL_Texture_Load (model directory, then the
 * shared map_textures directory). Returns false if the source can't be found. */
static bool texture_cache_key(const char *basedir, const char *name,
                              char *out_key, size_t size, uint64_t *out_tag)
{
    char abspath[512];

    pf_snprintf(abspath, sizeof(abspath), "%s/%s", basedir, name);
    uint64_t tag = AssetCache_SourceTag(abspath);
    if(tag != 0) {
        const char *rel = basedir;
        size_t blen = strlen(g_basepath);
        if(strncmp(basedir, g_basepath, blen) == 0 && basedir[blen] == '/')
            rel = basedir + blen + 1;
        pf_snprintf(out_key, size, "%s/%s", rel, name);
        *out_tag = tag;
        return true;
    }

    pf_snprintf(abspath, sizeof(abspath), "%s/assets/map_textures/%s", g_basepath, name);
    tag = AssetCache_SourceTag(abspath);
    if(tag != 0) {
        pf_snprintf(out_key, size, "assets/map_textures/%s", name);
        *out_tag = tag;
        return true;
    }
    return false;
}

void R_GL_Texture_ArrayMake(const struct material *mats, size_t num_mats,
                            struct texture_arr *out, GLuint tunit)
{
    ASSERT_IN_RENDER_THREAD();

    glActiveTexture(tunit);
    out->tunit = tunit;
    glGenTextures(1, &out->id);
    glBindTexture(GL_TEXTURE_2D_ARRAY, out->id);

    arr_alloc_levels(num_mats);

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);

    /* glCopyImageSubData requires a complete destination, but the mip chain of
     * an uncompressed array is only built once every slice is in place. A
     * non-mipmap min filter keeps the array complete with just level 0 until then. */
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    const bool compressed = (arr_internal_format() != GL_RGBA8);

    for(int i = 0; i < num_mats; i++) {

        if(mats[i].texture.id == 0)
            continue;

        glBindTexture(GL_TEXTURE_2D, mats[i].texture.id);

        int w, h;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);

        GLint ifmt;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &ifmt);

        /* A baked source is already array-shaped; copy it straight into the slice
         * on the GPU, with its mip chain where it has one. Anything else is read
         * back and downscaled on the way in. */
        if(GLEW_ARB_copy_image && ifmt == arr_internal_format()
        && w == CONFIG_ARR_TEX_RES && h == CONFIG_ARR_TEX_RES) {
            for(int lvl = 0; lvl < (compressed ? arr_num_levels() : 1); lvl++) {
                int res = MAX(1, CONFIG_ARR_TEX_RES >> lvl);
                glCopyImageSubData(mats[i].texture.id, GL_TEXTURE_2D, lvl, 0, 0, 0,
                                   out->id, GL_TEXTURE_2D_ARRAY, lvl, 0, 0, i, res, res, 1);
            }
            continue;
        }

        GLubyte *orig_data = PF_MALLOC(w * h * 4);
        if(!orig_data) {
            continue;
        }
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, orig_data);

        GLubyte *resized_data = PF_MALLOC(CONFIG_ARR_TEX_RES * CONFIG_ARR_TEX_RES * 4);
        if(!resized_data) {
            PF_FREE(orig_data);
            continue;
        }
        int res = stbir_resize_uint8(orig_data, w, h, 0, resized_data, CONFIG_ARR_TEX_RES, CONFIG_ARR_TEX_RES, 0, 4);
        if(res != 1) {
            PF_FREE(orig_data);
            PF_FREE(resized_data);
            continue;
        }

        if(compressed) {
            arr_upload_levels(i, resized_data);
        }else{
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, i, CONFIG_ARR_TEX_RES,
                CONFIG_ARR_TEX_RES, 1, GL_RGBA, GL_UNSIGNED_BYTE, resized_data);
        }
        PF_FREE(orig_data);
        PF_FREE(resized_data);
    }

    if(!compressed) {
        glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    }
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_LOD_BIAS, LOD_BIAS);
    arr_set_anisotropy();

    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    GL_ASSERT_OK();
}

void R_GL_Texture_ArrayMakeMap(const char texnames[][256], size_t num_textures, 
                               struct texture_arr *out, GLuint tunit)
{
    ASSERT_IN_RENDER_THREAD();

    glActiveTexture(tunit);
    out->tunit = tunit;
    glGenTextures(1, &out->id);
    glBindTexture(GL_TEXTURE_2D_ARRAY, out->id);

    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 
        CONFIG_TILE_TEX_RES, CONFIG_TILE_TEX_RES, num_textures, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);

    for(int i = 0; i < num_textures; i++) {

        char path[512];
        pf_snprintf(path, sizeof(path), "%s/assets/map_textures/%s", g_basepath, texnames[i]);

        int width, height, nr_channels;
        unsigned char *orig_data = stbi_load(path, &width, &height, &nr_channels, 0);
        if(orig_data) {
        
            GLubyte *resized_data = PF_MALLOC(CONFIG_TILE_TEX_RES * CONFIG_TILE_TEX_RES * 3);
            if(!resized_data)
                continue;

            int res = stbir_resize_uint8(orig_data, width, height, 0, resized_data, CONFIG_TILE_TEX_RES, CONFIG_TILE_TEX_RES, 0, 3);
            assert(1 == res);

            glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, i, CONFIG_TILE_TEX_RES, 
                CONFIG_TILE_TEX_RES, 1, GL_RGB, GL_UNSIGNED_BYTE, resized_data);
            stbi_image_free(orig_data);
            PF_FREE(resized_data);
        }else{

            GLubyte *data = PF_MALLOC(CONFIG_TILE_TEX_RES * CONFIG_TILE_TEX_RES * 3);
            if(!data)
                continue;

            memset(data, 0, CONFIG_TILE_TEX_RES * CONFIG_TILE_TEX_RES * 3);
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, i, CONFIG_TILE_TEX_RES, 
                CONFIG_TILE_TEX_RES, 1, GL_RGB, GL_UNSIGNED_BYTE, data);
            PF_FREE(data);
        }
    }

    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_LOD_BIAS, LOD_BIAS);

    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    GL_ASSERT_OK();
}

static bool wang_tileset_load_cached(const char *name, uint64_t tag, size_t tileset_dim,
                                     struct texture_arr *out, GLuint tunit)
{
    ASSERT_IN_RENDER_THREAD();

    struct tileset_cache cached;
    if(!AssetCache_TilesetLoad(name, tag, &cached))
        return false;

    /* Reject entries baked with a different tile geometry or pixel format */
    if(cached.width != (int)tileset_dim || cached.height != (int)tileset_dim
    || cached.num_tiles != TILESET_NUM_TILES || cached.nr_channels != TILESET_CACHE_CHANNELS) {
        PF_FREE(cached.pixels);
        return false;
    }

    glActiveTexture(tunit);
    out->tunit = tunit;
    glGenTextures(1, &out->id);
    glBindTexture(GL_TEXTURE_2D_ARRAY, out->id);

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, tileset_dim, tileset_dim,
        TILESET_NUM_TILES, 0, GL_RGBA, GL_UNSIGNED_BYTE, cached.pixels);

    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_LOD_BIAS, LOD_BIAS);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);

    PF_FREE(cached.pixels);
    GL_ASSERT_OK();
    return true;
}

static void wang_tileset_store_cached(const char *name, uint64_t tag, size_t tileset_dim,
                                      const struct texture_arr *arr)
{
    ASSERT_IN_RENDER_THREAD();

    size_t nbytes = tileset_dim * tileset_dim * TILESET_NUM_TILES * TILESET_CACHE_CHANNELS;
    void *pixels = PF_MALLOC(nbytes);
    if(!pixels)
        return;

    glActiveTexture(arr->tunit);
    glBindTexture(GL_TEXTURE_2D_ARRAY, arr->id);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glGetTexImage(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);

    struct tileset_cache cached = {
        .width = tileset_dim,
        .height = tileset_dim,
        .num_tiles = TILESET_NUM_TILES,
        .nr_channels = TILESET_CACHE_CHANNELS,
        .pixels = pixels
    };
    AssetCache_TilesetStore(name, tag, &cached);

    PF_FREE(pixels);
    GL_ASSERT_OK();
}

static void array_set_params(void)
{
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_LOD_BIAS, LOD_BIAS);
}

static void blit_tile_layer(GLuint fbo, GLuint src, int src_layer, GLuint dst, int dst_layer, size_t dim)
{
    R_GL_StatePushRenderTarget(fbo);
    glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, src, 0, src_layer);
    glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, dst, 0, dst_layer);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glDrawBuffer(GL_COLOR_ATTACHMENT1);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glBlitFramebuffer(0, 0, dim, dim, 0, 0, dim, dim, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    R_GL_StatePopRenderTarget();
    GL_ASSERT_OK();
}

size_t R_GL_Texture_ArrayMakeMapWangTileset(const char texnames[][256], size_t num_textures,
                                            struct texture_arr *out, struct texture_arr *out_norm,
                                            GLuint tunit)
{
    ASSERT_IN_RENDER_THREAD();

    size_t ret = 0;
    size_t tileset_dim = R_GL_ImageQuilt_TilesetDim();
    size_t num_slots = num_textures * TILESET_NUM_TILES;

    GLint max_layers;
    glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &max_layers);
    size_t num_arrays = ceil((float)num_slots / max_layers);
    size_t slots_per_array = (max_layers / TILESET_NUM_TILES) * TILESET_NUM_TILES;

    GLuint fbo;
    glGenFramebuffers(1, &fbo);
    GLuint norm_tunit = NORM_ARRAY0_TUNIT;

    int i = 0;
    size_t slots_consumed = 0;
    for(int n = 0; n < num_arrays; n++) {

        size_t slots_left = num_slots - (n * slots_per_array);
        size_t curr_slots = MIN(slots_left, slots_per_array);

        glActiveTexture(tunit);
        out->tunit = tunit;
        glGenTextures(1, &out->id);
        glBindTexture(GL_TEXTURE_2D_ARRAY, out->id);

        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8,
            tileset_dim, tileset_dim, curr_slots, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);

        /* Parallel normal-map array, pre-filled with a flat normal (128,128,255) so
         * that materials without a normal map are a no-op in the shader. */
        if(out_norm) {
            glActiveTexture(norm_tunit);
            out_norm->tunit = norm_tunit;
            glGenTextures(1, &out_norm->id);
            glBindTexture(GL_TEXTURE_2D_ARRAY, out_norm->id);
            glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8,
                tileset_dim, tileset_dim, curr_slots, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);

            size_t fbytes = tileset_dim * tileset_dim * 4;
            GLubyte *flat = PF_MALLOC(fbytes);
            if(flat) {
                for(size_t p = 0; p < fbytes; p += 4) {
                    flat[p+0] = 128; flat[p+1] = 128; flat[p+2] = 255; flat[p+3] = 255;
                }
                for(int s = 0; s < (int)curr_slots; s++) {
                    glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, s, tileset_dim, tileset_dim, 1,
                        GL_RGBA, GL_UNSIGNED_BYTE, flat);
                }
                PF_FREE(flat);
            }
        }

        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);

        for(; i < num_textures; i++) {

            /* Since generating the tilesets may take a while, invoke
             * an event pump on the main thread and re-present the loading
             * screen to avoid losing responsiveness.
             */
            UI_LoadingScreen_PushRenderStatus("Generating tileset: %s", texnames[i]);
            R_Yield();

            char path[512], npath[512];
            pf_snprintf(path, sizeof(path), "%s/assets/map_textures/%s", g_basepath, texnames[i]);
            pf_snprintf(npath, sizeof(npath), "%s/assets/map_textures/normals/%s",
                g_basepath, texnames[i]);

            /* Move on to the next texture array, this one's full */
            if((i * TILESET_NUM_TILES) >= curr_slots + slots_consumed) {
                UI_LoadingScreen_PopRenderStatus();
                break;
            }

            uint64_t tag = AssetCache_SourceTag(path);
            uint64_t ntag = out_norm ? AssetCache_SourceTag(npath) : 0;
            bool has_norm = (ntag != 0);
            char nname[300];
            pf_snprintf(nname, sizeof(nname), "%s-nrm", texnames[i]);

            struct texture_arr tiles = {0}, ntiles = {0};
            bool dhit = wang_tileset_load_cached(texnames[i], tag, tileset_dim, &tiles, tunit);
            bool nhit = !has_norm || wang_tileset_load_cached(nname, ntag, tileset_dim, &ntiles, tunit);
            bool success = dhit && nhit;
            if(!success) {
                if(dhit) R_GL_Texture_ArrayFree(tiles);
                if(nhit && has_norm && ntiles.id) R_GL_Texture_ArrayFree(ntiles);
                tiles = (struct texture_arr){0};
                ntiles = (struct texture_arr){0};
                success = R_GL_ImageQuilt_MakeTilesetN(path, has_norm ? npath : NULL,
                    &tiles, &ntiles, tunit, tunit);
                if(success) {
                    wang_tileset_store_cached(texnames[i], tag, tileset_dim, &tiles);
                    if(ntiles.id)
                        wang_tileset_store_cached(nname, ntag, tileset_dim, &ntiles);
                }
            }
            if(success) {

                for(int j = 0; j < TILESET_NUM_TILES; j++) {
                    int dst_idx = (i * TILESET_NUM_TILES) + j - slots_consumed;
                    blit_tile_layer(fbo, tiles.id, j, out->id, dst_idx, tileset_dim);
                    if(out_norm && ntiles.id)
                        blit_tile_layer(fbo, ntiles.id, j, out_norm->id, dst_idx, tileset_dim);
                }
                R_GL_Texture_ArrayFree(tiles);
                if(ntiles.id)
                    R_GL_Texture_ArrayFree(ntiles);

            }else{

                GLubyte *data = PF_CALLOC(1, tileset_dim * tileset_dim * 3);
                if(!data) {
                    UI_LoadingScreen_PopRenderStatus();
                    continue;
                }
                glActiveTexture(tunit);
                glBindTexture(GL_TEXTURE_2D_ARRAY, out->id);
                for(int j = 0; j < TILESET_NUM_TILES; j++) {
                    glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, (i * TILESET_NUM_TILES) + j - slots_consumed,
                        tileset_dim, tileset_dim, 1, GL_RGB, GL_UNSIGNED_BYTE, data);
                }
                PF_FREE(data);
            }

            glActiveTexture(tunit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, out->id);
            UI_LoadingScreen_PopRenderStatus();
        }

        glActiveTexture(tunit);
        glBindTexture(GL_TEXTURE_2D_ARRAY, out->id);
        array_set_params();
        if(out_norm) {
            glActiveTexture(norm_tunit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, out_norm->id);
            array_set_params();
        }

        ret++;
        out++;
        tunit++;
        if(out_norm) {
            out_norm++;
            norm_tunit++;
        }
        slots_consumed += curr_slots;
    }

    glDeleteFramebuffers(1, &fbo);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    GL_ASSERT_OK();
    return ret;
}

void R_GL_Texture_ArrayFree(struct texture_arr array)
{
    glDeleteTextures(1, &array.id);
}

void R_GL_Texture_BindArray(const struct texture_arr *arr, GLuint shader_prog)
{
    ASSERT_IN_RENDER_THREAD();

    int idx = (arr->tunit - GL_TEXTURE0);
    const char *unit_name[] = {
        GL_U_TEX_ARRAY0,
        GL_U_TEX_ARRAY1,
        GL_U_TEX_ARRAY2,
        GL_U_TEX_ARRAY3,
    };
    assert(idx >= 0 && idx < ARR_SIZE(unit_name));

    glActiveTexture(arr->tunit);
    glBindTexture(GL_TEXTURE_2D_ARRAY, arr->id);

    R_GL_StateSet(unit_name[idx], (struct uval){
        .type = UTYPE_INT,
        .val.as_int = idx
    });
    R_GL_StateInstall(unit_name[idx], shader_prog);

    GL_ASSERT_OK();
}

void R_GL_Texture_BindArrayNormal(const struct texture_arr *arr, GLuint shader_prog)
{
    ASSERT_IN_RENDER_THREAD();

    int idx = (arr->tunit - NORM_ARRAY0_TUNIT);
    const char *unit_name[] = {
        GL_U_NORM_ARRAY0,
        GL_U_NORM_ARRAY1,
        GL_U_NORM_ARRAY2,
        GL_U_NORM_ARRAY3,
    };
    assert(idx >= 0 && idx < ARR_SIZE(unit_name));

    glActiveTexture(arr->tunit);
    glBindTexture(GL_TEXTURE_2D_ARRAY, arr->id);

    R_GL_StateSet(unit_name[idx], (struct uval){
        .type = UTYPE_INT,
        .val.as_int = arr->tunit - GL_TEXTURE0
    });
    R_GL_StateInstall(unit_name[idx], shader_prog);

    GL_ASSERT_OK();
}

void R_GL_Texture_GetSize(GLuint texid, int *out_w, int *out_h, int *out_d)
{
    ASSERT_IN_RENDER_THREAD();

    glBindTexture(GL_TEXTURE_2D, texid);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, out_w);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, out_h);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_DEPTH, out_d);

    glBindTexture(GL_TEXTURE_2D, 0);
    GL_ASSERT_OK();
}

bool R_GL_Texture_LoadLevels(const char *basedir, const char *name, int width, int height,
                             const GLubyte *levels)
{
    ASSERT_IN_RENDER_THREAD();

    char qualname[512];
    pf_snprintf(qualname, sizeof(qualname), "%s/%s", basedir, name);

    GLuint id;
    glActiveTexture(GL_TEXTURE0);
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);

    int nlevels = 0;
    for(int w = width, h = height;; w = MAX(w / 2, 1), h = MAX(h / 2, 1)) {
        glTexImage2D(GL_TEXTURE_2D, nlevels++, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, levels);
        levels += (size_t)w * h * 4;
        if(w == 1 && h == 1)
            break;
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, nlevels - 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, LOD_BIAS);
    glBindTexture(GL_TEXTURE_2D, 0);
    GL_ASSERT_OK();

    if(!R_GL_Texture_AddExisting(qualname, id)) {
        glDeleteTextures(1, &id);
        return false;
    }
    return true;
}

void R_GL_Texture_GetOrLoad(const char *basedir, const char *name, GLuint *out)
{
    ASSERT_IN_RENDER_THREAD();

    if(R_GL_Texture_GetForName(basedir, name, out))
        return;

    if(R_GL_Texture_GetForNameUnqualified(name, out))
        return;

    R_GL_Texture_Load(basedir, name, out);
}

static void texture_baked_params(void)
{
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
}

/* The cache keeps the blocks of every level, the largest first, as an image of
 * one block a row */
static bool texture_gl_init_blocks(const char *blockskey, uint64_t tag, GLuint *out)
{
    struct texture_cache tc;
    if(!AssetCache_TextureLoad(blockskey, tag, &tc))
        return false;
    if((size_t)tc.width * tc.height * tc.channels != dxt5_chain_bytes()) {
        AssetCache_TextureRelease(&tc);
        return false;
    }

    glActiveTexture(GL_TEXTURE0);
    glGenTextures(1, out);
    glBindTexture(GL_TEXTURE_2D, *out);

    const GLubyte *level = tc.pixels;
    for(int lvl = 0; lvl < arr_num_levels(); lvl++) {
        int res = MAX(1, CONFIG_ARR_TEX_RES >> lvl);
        glCompressedTexImage2D(GL_TEXTURE_2D, lvl, arr_internal_format(), res, res, 0,
            dxt5_level_bytes(res), level);
        level += dxt5_level_bytes(res);
    }
    texture_baked_params();
    glBindTexture(GL_TEXTURE_2D, 0);
    AssetCache_TextureRelease(&tc);
    return true;
}

/* Keeps the bound texture's levels, as the driver compressed them */
static void texture_store_blocks(const char *blockskey, uint64_t tag)
{
    for(int lvl = 0; lvl < arr_num_levels(); lvl++) {
        GLint size = 0;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, lvl, GL_TEXTURE_COMPRESSED_IMAGE_SIZE, &size);
        if(size != dxt5_level_bytes(MAX(1, CONFIG_ARR_TEX_RES >> lvl)))
            return;
    }

    GLubyte *blocks = PF_MALLOC(dxt5_chain_bytes());
    if(!blocks)
        return;
    GLubyte *level = blocks;
    for(int lvl = 0; lvl < arr_num_levels(); lvl++) {
        glGetCompressedTexImage(GL_TEXTURE_2D, lvl, level);
        level += dxt5_level_bytes(MAX(1, CONFIG_ARR_TEX_RES >> lvl));
    }
    struct texture_cache baked = {
        .width = DXT5_BLOCK_BYTES,
        .height = dxt5_chain_bytes() / DXT5_BLOCK_BYTES,
        .channels = 1,
        .pixels = blocks
    };
    AssetCache_TextureStore(blockskey, tag, &baked);
    PF_FREE(blocks);
}

/* Produce a CONFIG_ARR_TEX_RES-square texture from the cache when possible,
 * decoding and downscaling the source only on a miss. This is the baked size the
 * batch consumes, so the costly full-resolution decode + mipmap of the original
 * image is avoided entirely on a warm cache. Where the arrays are compressed it
 * is made with its mip chain in their format, which is cached too. */
static bool texture_gl_init_baked(const char *relkey, uint64_t tag, GLuint *out)
{
    const int res = CONFIG_ARR_TEX_RES;
    const bool compressed = (arr_internal_format() != GL_RGBA8);
    struct texture_cache tc;

    char blockskey[520];
    pf_snprintf(blockskey, sizeof(blockskey), "%s.dxt5", relkey);
    if(compressed && texture_gl_init_blocks(blockskey, tag, out))
        return true;

    bool have = AssetCache_TextureLoad(relkey, tag, &tc);
    if(have && (tc.width != res || tc.height != res || tc.channels != 4)) {
        AssetCache_TextureRelease(&tc);
        have = false;
    }

    GLubyte *pixels;
    if(have) {
        pixels = tc.pixels;
    }else{
        char abspath[512];
        pf_snprintf(abspath, sizeof(abspath), "%s/%s", g_basepath, relkey);

        int w, h, n;
        GLubyte *data = stbi_load(abspath, &w, &h, &n, 4);
        if(!data)
            return false;

        pixels = PF_MALLOC((size_t)res * res * 4);
        if(!pixels) {
            stbi_image_free(data);
            return false;
        }
        int ok = stbir_resize_uint8(data, w, h, 0, pixels, res, res, 0, 4);
        stbi_image_free(data);
        if(!ok) {
            PF_FREE(pixels);
            return false;
        }

        struct texture_cache baked = {res, res, 4, pixels};
        AssetCache_TextureStore(relkey, tag, &baked);
    }

    glActiveTexture(GL_TEXTURE0);
    glGenTextures(1, out);
    glBindTexture(GL_TEXTURE_2D, *out);
    if(!compressed || !arr_upload_levels(NO_SLICE, pixels)) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, res, res, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    }else{
        texture_store_blocks(blockskey, tag);
    }
    texture_baked_params();
    glBindTexture(GL_TEXTURE_2D, 0);

    if(have)
        AssetCache_TextureRelease(&tc);
    else
        PF_FREE(pixels);
    return true;
}

void R_GL_Texture_GetOrLoadBaked(const char *basedir, const char *name, GLuint *out)
{
    ASSERT_IN_RENDER_THREAD();

    char relkey[512];
    uint64_t tag;
    if(!texture_cache_key(basedir, name, relkey, sizeof(relkey), &tag)) {
        R_GL_Texture_GetOrLoad(basedir, name, out);
        return;
    }

    /* The 'baked:' namespace keeps these downscaled entries distinct from the
     * full-resolution textures the rest of the engine loads by path. */
    char bakedkey[520];
    pf_snprintf(bakedkey, sizeof(bakedkey), "baked:%s", relkey);

    khiter_t k = kh_get(tex, s_name_tex_table, bakedkey);
    if(k != kh_end(s_name_tex_table)) {
        *out = kh_value(s_name_tex_table, k);
        return;
    }

    GLuint id;
    if(!texture_gl_init_baked(relkey, tag, &id)) {
        R_GL_Texture_GetOrLoad(basedir, name, out);
        return;
    }

    int put_ret;
    k = kh_put(tex, s_name_tex_table, pf_strdup(bakedkey), &put_ret);
    assert(put_ret != -1 && put_ret != 0);
    kh_value(s_name_tex_table, k) = id;
    *out = id;
}

bool R_GL_Texture_WritePPM(const char* filename, const unsigned char *data, int width, int height)
{
    FILE* file = fopen(filename, "wb");
    if (!file)
        return false;

    fprintf(file, "P6\n%d %d\n%d\n", width, height, 255);
    for (int i = 0; i < height; i++) {
        for (int j = 0; j < width; j++) {

            unsigned char color[3];
            color[0] = data[3 * i * width + 3 * j + 0];
            color[1] = data[3 * i * width + 3 * j + 1];
            color[2] = data[3 * i * width + 3 * j + 2];
            fwrite(color, 1, 3, file);
        }
    }

    fclose(file);
    return true;
}

