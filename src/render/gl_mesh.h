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

#ifndef GL_MESH_H
#define GL_MESH_H

#include "../lib/public/pf_math.h"

#include <stddef.h>

struct vertex;
struct gl_batch;

enum mesh_type{
    MESH_TYPE_NORMAL,           /* owns its VBO/VAO directly (e.g. terrain chunks) */
    MESH_TYPE_BATCHED_INDIRECT, /* vertices/textures reside in the shared batch */
};

struct mesh{
    enum mesh_type   type;
    unsigned         num_verts;
    /* Used by MESH_TYPE_NORMAL meshes. */
    GLuint           VBO;
    GLuint           VAO;
    /* The asset cache keeps whole render_private blobs, so the terrain fields
     * share the batch fields' space rather than change the struct's size.
     */
    union{
        /* Used by MESH_TYPE_BATCHED_INDIRECT meshes; locate the vertices within
         * the owning batch node. */
        struct{
            struct gl_batch *batch;
            int              vbo_idx;
            size_t           offset;
        };
        /* A terrain chunk's per-tile attributes and the buffer texture over them */
        struct{
            GLuint           tile_attrs_buff;
            GLuint           tile_attrs_tex;
        };
    };
};

#endif
