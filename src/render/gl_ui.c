/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2020-2023 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_RENDER_GL_UI

#include "public/render.h"
#include "gl_texture.h"
#include "gl_assert.h"

#define GPU_MEM_FILE_SYS GPU_MEM_SYS_GL_UI
#include "gl_mem.h"
#include "gl_state.h"
#include "gl_shader.h"
#include "gl_render.h"
#include "gl_perf.h"
#include "../main.h"
#include "../lib/public/pf_nuklear.h"
#include "../lib/public/stb_image.h"
#include "../lib/public/khash.h"
#include "../lib/public/pf_string.h"
#include "../perf/public/mem.h"

#include <assert.h>

#include <GL/glew.h>
#include <SDL.h>
#include <string.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_UI)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_UI)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_RENDER, MEM_SUB_RENDER_GL_UI)

#define PICTURE_UPLOAD_MS (2.0)
#define MIN(a, b)         ((a) < (b) ? (a) : (b))
#define MAX(a, b)         ((a) > (b) ? (a) : (b))

struct picture{
    enum{
        PICTURE_ASKED,
        PICTURE_READ,
        /* It has its texture, or could not be read and is left to R_GL_Texture_GetOrLoad */
        PICTURE_DONE
    }               status;
    char           *path;
    int             width, height;
    /* RGBA, each mip level after the one before it */
    unsigned char  *levels;
    /* The next of those asked for, then of those read */
    struct picture *next;
};

struct picture_list{
    struct picture *first, *last;
};

KHASH_MAP_INIT_STR(picture, struct picture*)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static struct render_ui_ctx{
    GLuint font_tex;
    GLuint VBO;
    GLuint EBO;
    GLuint VAO;
}s_ctx;

/* The pictures of the interface are read ahead of their first showing. The lock
 * guards all of it, but the pixels of a picture read, which are the render thread's
 */
static struct{
    SDL_mutex           *lock;
    SDL_cond            *asked_cond;
    SDL_cond            *read_cond;
    SDL_Thread          *thread;
    khash_t(picture)    *by_path;
    struct picture_list  asked;
    struct picture_list  read;
    bool                 quit;
}s_pics;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static void picture_push(struct picture_list *list, struct picture *pic)
{
    pic->next = NULL;
    if(list->last) {
        list->last->next = pic;
    }else{
        list->first = pic;
    }
    list->last = pic;
}

static struct picture *picture_pop(struct picture_list *list)
{
    struct picture *ret = list->first;
    if(ret) {
        list->first = ret->next;
        if(!list->first)
            list->last = NULL;
    }
    return ret;
}

static void picture_unlink(struct picture_list *list, struct picture *pic)
{
    struct picture *prev = NULL;
    for(struct picture *curr = list->first; curr; prev = curr, curr = curr->next) {
        if(curr != pic)
            continue;
        *(prev ? &prev->next : &list->first) = pic->next;
        if(list->last == pic)
            list->last = prev;
        return;
    }
}

/* Each texel is the mean of those under it, by how much of each it covers */
static void picture_halve(const unsigned char *src, int w, int h, unsigned char *dst, int dw, int dh)
{
    for(int r = 0; r < dh; r++) {
    for(int c = 0; c < dw; c++) {

        const int top = r * h, left = c * w;
        uint64_t sums[4] = {0};
        for(int sr = top / dh; sr * dh < top + h; sr++) {
        for(int sc = left / dw; sc * dw < left + w; sc++) {
            const int down = MIN((sr + 1) * dh, top + h) - MAX(sr * dh, top);
            const int across = MIN((sc + 1) * dw, left + w) - MAX(sc * dw, left);
            const unsigned char *texel = &src[((size_t)sr * w + sc) * 4];
            for(int i = 0; i < 4; i++) {
                sums[i] += (uint64_t)texel[i] * down * across;
            }
        }}
        const uint64_t area = (uint64_t)w * h;
        for(int i = 0; i < 4; i++) {
            *dst++ = (sums[i] + area / 2) / area;
        }
    }}
}

static unsigned char *picture_read(const char *texpath, int *out_w, int *out_h)
{
    char path[512];
    pf_snprintf(path, sizeof(path), "%s/%s", g_basepath, texpath);
    int width, height, nchannels;
    unsigned char *data = stbi_load(path, &width, &height, &nchannels, 4);
    if(!data)
        return NULL;

    size_t size = 0;
    for(int w = width, h = height;; w = MAX(w / 2, 1), h = MAX(h / 2, 1)) {
        size += (size_t)w * h * 4;
        if(w == 1 && h == 1)
            break;
    }
    unsigned char *ret = PF_MALLOC(size);
    if(ret) {
        memcpy(ret, data, (size_t)width * height * 4);
        unsigned char *level = ret;
        for(int w = width, h = height; w > 1 || h > 1;) {
            const int dw = MAX(w / 2, 1), dh = MAX(h / 2, 1);
            unsigned char *next = level + (size_t)w * h * 4;
            picture_halve(level, w, h, next, dw, dh);
            level = next;
            w = dw;
            h = dh;
        }
        *out_w = width;
        *out_h = height;
    }
    stbi_image_free(data);
    return ret;
}

static int picture_threadfn(void *unused)
{
    stbi_set_flip_vertically_on_load_thread(false);
    SDL_LockMutex(s_pics.lock);
    while(true) {
        while(!s_pics.quit && !s_pics.asked.first)
            SDL_CondWait(s_pics.asked_cond, s_pics.lock);
        if(s_pics.quit)
            break;
        struct picture *pic = picture_pop(&s_pics.asked);
        SDL_UnlockMutex(s_pics.lock);

        pic->levels = picture_read(pic->path, &pic->width, &pic->height);

        SDL_LockMutex(s_pics.lock);
        pic->status = pic->levels ? PICTURE_READ : PICTURE_DONE;
        if(pic->levels) {
            picture_push(&s_pics.read, pic);
        }
        SDL_CondBroadcast(s_pics.read_cond);
    }
    SDL_UnlockMutex(s_pics.lock);
    return 0;
}

static void picture_free(struct picture *pic)
{
    PF_FREE(pic->levels);
    PF_FREE(pic->path);
    PF_FREE(pic);
}

static void pictures_shutdown(void)
{
    SDL_LockMutex(s_pics.lock);
    s_pics.quit = true;
    SDL_CondBroadcast(s_pics.asked_cond);
    SDL_UnlockMutex(s_pics.lock);
    if(s_pics.thread) {
        SDL_WaitThread(s_pics.thread, NULL);
    }

    const char *key;
    struct picture *curr;
    (void)key;
    kh_foreach(s_pics.by_path, key, curr, { picture_free(curr); });
    kh_destroy(picture, s_pics.by_path);
    SDL_DestroyCond(s_pics.read_cond);
    SDL_DestroyCond(s_pics.asked_cond);
    SDL_DestroyMutex(s_pics.lock);
    memset(&s_pics, 0, sizeof(s_pics));
}

/* The picture is on neither list. The lock is let go for the time it takes */
static void picture_upload(struct picture *pic)
{
    SDL_UnlockMutex(s_pics.lock);
    R_GL_Texture_LoadLevels(g_basepath, pic->path, pic->width, pic->height, pic->levels);
    PF_FREE(pic->levels);
    pic->levels = NULL;
    SDL_LockMutex(s_pics.lock);
    pic->status = PICTURE_DONE;
}

/* Sees to it that a picture being read has its texture, and waits for it if need be */
static void picture_finish(const char *texpath)
{
    SDL_LockMutex(s_pics.lock);
    khiter_t k = kh_get(picture, s_pics.by_path, texpath);
    if(k != kh_end(s_pics.by_path)) {
        struct picture *pic = kh_value(s_pics.by_path, k);
        while(pic->status == PICTURE_ASKED)
            SDL_CondWait(s_pics.read_cond, s_pics.lock);
        if(pic->status == PICTURE_READ) {
            picture_unlink(&s_pics.read, pic);
            picture_upload(pic);
        }
    }
    SDL_UnlockMutex(s_pics.lock);
}

static void exec_draw_commands(const struct nk_draw_list *dl, GLuint shader_prog)
{
    GL_PERF_ENTER();

    int w, h;
    Engine_WinDrawableSize(&w, &h);

    struct nk_vec2i curr_vres = (struct nk_vec2i){w, h};
    const struct nk_draw_command *cmd;
    const nk_draw_index *offset = NULL;

    mat4x4_t ortho;
    PFM_Mat4x4_MakeOrthographic(0.0f, curr_vres.x, curr_vres.y, 0.0f, -1.0f, 1.0f, &ortho);

    R_GL_StateSet(GL_U_PROJECTION, (struct uval){
        .type = UTYPE_MAT4,
        .val.as_mat4 = ortho
    });
    R_GL_StateInstall(GL_U_PROJECTION, R_GL_Shader_GetCurrActive());

    for(cmd = nk__draw_list_begin(dl, dl->buffer); cmd; 
        cmd = nk__draw_list_next(cmd, dl->buffer, dl)) {

        if(cmd->userdata.ptr) {
        
            struct nk_command_userdata *ud = cmd->userdata.ptr;
            switch(ud->type) {

            case NK_COMMAND_SET_VRES: {

                curr_vres = ud->vec2i;

                PFM_Mat4x4_MakeOrthographic(0.0f, ud->vec2i.x, ud->vec2i.y, 0.0f, -1.0f, 1.0f, &ortho);
                R_GL_StateSet(GL_U_PROJECTION, (struct uval){
                    .type = UTYPE_MAT4,
                    .val.as_mat4 = ortho
                });
                R_GL_StateInstall(GL_U_PROJECTION, R_GL_Shader_GetCurrActive());

                free(ud);
                continue;
            }
            case NK_COMMAND_IMAGE_TEXPATH: {

                GLuint id;
                if(!R_GL_Texture_GetForName(g_basepath, ud->image.texpath, &id)) {
                    picture_finish(ud->image.texpath);
                }
                stbi_set_flip_vertically_on_load(false);
                R_GL_Texture_GetOrLoad(g_basepath, ud->image.texpath, (GLuint*)&cmd->texture.id);
                stbi_set_flip_vertically_on_load(true);
                break;
            }
            default: assert(0);
            }

            free(ud);
        }

        if(!cmd->elem_count) 
            continue;

        struct texture tex = (struct texture){cmd->texture.id, GL_TEXTURE0};
        R_GL_Texture_Bind(&tex, shader_prog);

        glScissor((GLint)(cmd->clip_rect.x / (float)curr_vres.x * w),
            h - (GLint)((cmd->clip_rect.y + cmd->clip_rect.h) / (float)curr_vres.y * h),
            (GLint)(cmd->clip_rect.w / (float)curr_vres.x * w),
            (GLint)(cmd->clip_rect.h / (float)curr_vres.y * h));
        glDrawElements(GL_TRIANGLES, (GLsizei)cmd->elem_count, GL_UNSIGNED_INT, offset);
        glBindTexture(GL_TEXTURE_2D, 0);

        offset += cmd->elem_count;
    }

    GL_PERF_RETURN_VOID();
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

int R_UI_GetFontTexID(void)
{
    assert(s_ctx.font_tex > 0);
    return s_ctx.font_tex;
}

bool R_UI_InitPictures(void)
{
    s_pics.lock = SDL_CreateMutex();
    s_pics.asked_cond = SDL_CreateCond();
    s_pics.read_cond = SDL_CreateCond();
    s_pics.by_path = kh_init(picture);
    return s_pics.lock && s_pics.asked_cond && s_pics.read_cond && s_pics.by_path;
}

bool R_UI_PictureReady(const char *texpath)
{
    bool ret = false;
    SDL_LockMutex(s_pics.lock);
    khiter_t k = kh_get(picture, s_pics.by_path, texpath);
    if(k != kh_end(s_pics.by_path)) {
        ret = (kh_value(s_pics.by_path, k)->status == PICTURE_DONE);
        goto out;
    }

    /* One that cannot be read ahead is read as it is drawn */
    ret = true;
    if(!s_pics.thread) {
        s_pics.thread = SDL_CreateThread(picture_threadfn, "pictures", NULL);
        if(!s_pics.thread)
            goto out;
    }
    struct picture *pic = PF_CALLOC(1, sizeof(struct picture));
    if(!pic)
        goto out;
    pic->path = pf_strdup(texpath);
    int status = -1;
    if(pic->path) {
        k = kh_put(picture, s_pics.by_path, pic->path, &status);
    }
    if(status == -1) {
        picture_free(pic);
        goto out;
    }
    kh_value(s_pics.by_path, k) = pic;
    picture_push(&s_pics.asked, pic);
    SDL_CondSignal(s_pics.asked_cond);
    ret = false;
out:
    SDL_UnlockMutex(s_pics.lock);
    return ret;
}

void R_GL_UI_LoadPictures(void)
{
    ASSERT_IN_RENDER_THREAD();
    const uint64_t begin = SDL_GetPerformanceCounter();
    const uint64_t budget = SDL_GetPerformanceFrequency() * (PICTURE_UPLOAD_MS / 1000.0);

    SDL_LockMutex(s_pics.lock);
    struct picture *pic;
    while((pic = picture_pop(&s_pics.read))) {
        picture_upload(pic);
        if(SDL_GetPerformanceCounter() - begin >= budget)
            break;
    }
    SDL_UnlockMutex(s_pics.lock);
}

void R_GL_UI_Init(void)
{
    ASSERT_IN_RENDER_THREAD();

    /* buffer setup */
    GLsizei vs = sizeof(struct ui_vert);
    size_t vp = offsetof(struct ui_vert, screen_pos);
    size_t vt = offsetof(struct ui_vert, uv);
    size_t vc = offsetof(struct ui_vert, color);

    glGenBuffers(1, &s_ctx.VBO);
    glGenBuffers(1, &s_ctx.EBO);
    glGenVertexArrays(1, &s_ctx.VAO);

    glBindVertexArray(s_ctx.VAO);
    glBindBuffer(GL_ARRAY_BUFFER, s_ctx.VBO);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ctx.EBO);

    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);

    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, vs, (void*)vp);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, vs, (void*)vt);
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, vs, (void*)vc);

    /* unbind context */
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glBindVertexArray(0);

    GL_ASSERT_OK();
}

void R_GL_UI_Shutdown(void)
{
    ASSERT_IN_RENDER_THREAD();
    pictures_shutdown();

    if(s_ctx.font_tex) {
        glDeleteTextures(1, &s_ctx.font_tex);
    }
    glDeleteBuffers(1, &s_ctx.VBO);
    glDeleteBuffers(1, &s_ctx.EBO);
    glDeleteVertexArrays(1, &s_ctx.VAO);

    GL_ASSERT_OK();
}

void R_GL_UI_Render(const struct nk_draw_list *dl)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();
    GL_PERF_PUSH_GROUP(0, "UI");

    /* setup global state */
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_SCISSOR_TEST);

    int w, h, x = 0, y = 0;
    Engine_WinDrawableSize(&w, &h);
    R_GL_SetViewport(&x, &y, &w, &h);

    /* setup program */
    GLuint shader_prog = R_GL_Shader_GetProgForName("ui");
    assert(shader_prog);
    R_GL_Shader_InstallProg(shader_prog);

    /* setup buffers */
    glBindVertexArray(s_ctx.VAO);
    glBindBuffer(GL_ARRAY_BUFFER, s_ctx.VBO);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ctx.EBO);

    glBufferData(GL_ARRAY_BUFFER, dl->vertices->memory.size, dl->vertices->memory.ptr, GL_STREAM_DRAW);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, dl->elements->memory.size, dl->elements->memory.ptr, GL_STREAM_DRAW);

    /* iterate over and execute each draw command */
    exec_draw_commands(dl, shader_prog);

    /* cleanup state */
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);

    GL_PERF_POP_GROUP();
    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

void R_GL_UI_UploadFontAtlas(void *image, const int *w, const int *h)
{
    GL_PERF_ENTER();
    ASSERT_IN_RENDER_THREAD();

    glGenTextures(1, &s_ctx.font_tex);
    glBindTexture(GL_TEXTURE_2D, s_ctx.font_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)*w, (GLsizei)*h, 0,
                GL_RGBA, GL_UNSIGNED_BYTE, image);

    GL_ASSERT_OK();
    GL_PERF_RETURN_VOID();
}

