/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2019-2026 Eduard Permyakov 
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

#version 330 core

layout (location = 0) in vec3  in_pos;

/*****************************************************************************/
/* TILE ATTRIBUTES                                                           */
/*****************************************************************************/

/* All but the positions of a tile's vertices are rebuilt from its record in
 * 'tile_attrs' (struct terrain_tile_attrs in src/render/gl_vertex.h), found by
 * gl_VertexID: the walls (front, back, left, right) come first, then the top.
 */
#define VERTS_PER_TILE      48
#define WALL_VERTS          24
#define TILE_ATTR_TEXELS    26
#define TRIS_TEXEL          3
#define WALL_V_TEXEL        7
#define TOP_NORMALS_TEXEL   8

#define CORNER_NW 0
#define CORNER_NE 1
#define CORNER_SE 2
#define CORNER_SW 3

const int WALL_VERT_CORNER[6] = int[6](
    CORNER_NW, CORNER_NE, CORNER_SW, CORNER_SE, CORNER_SW, CORNER_NE
);
const int WALL_TOP_CORNER[8] = int[8](
    CORNER_SW, CORNER_SE,  CORNER_NE, CORNER_NW,  CORNER_NW, CORNER_SW,  CORNER_SE, CORNER_NE
);
const vec3 WALL_NORMALS[4] = vec3[4](
    vec3(0.0, 0.0, 1.0), vec3(0.0, 0.0, -1.0), vec3(1.0, 0.0, 0.0), vec3(-1.0, 0.0, 0.0)
);
const vec2 TOP_UVS[24] = vec2[24](
    vec2(1.0, 0.0), vec2(0.5, 0.0), vec2(0.5, 0.5),
    vec2(0.5, 0.5), vec2(0.5, 0.0), vec2(0.0, 0.0),
    vec2(0.0, 0.0), vec2(0.0, 0.5), vec2(0.5, 0.5),
    vec2(0.5, 0.5), vec2(0.0, 0.5), vec2(0.0, 1.0),
    vec2(0.0, 1.0), vec2(0.5, 1.0), vec2(0.5, 0.5),
    vec2(0.5, 0.5), vec2(0.5, 1.0), vec2(1.0, 1.0),
    vec2(1.0, 1.0), vec2(1.0, 0.5), vec2(0.5, 0.5),
    vec2(0.5, 0.5), vec2(1.0, 0.5), vec2(1.0, 0.0)
);

/*****************************************************************************/
/* OUTPUTS                                                                   */
/*****************************************************************************/

out VertexToFrag {
         vec2  uv;
    flat int   mat_idx;
         vec3  world_pos;
         vec3  normal;
    flat int   blend_mode;
    flat int   no_bump_map;
    flat int   mid_indices;
    flat ivec2 c1_indices;
    flat ivec2 c2_indices; 
    flat int   tb_indices;
    flat int   lr_indices;
    flat int   wang_index;
         vec4  light_space_pos;
}to_fragment;

out VertexToGeo {
    vec3 normal;
}to_geometry;

/*****************************************************************************/
/* UNIFORMS                                                                  */
/*****************************************************************************/

uniform mat4 model;
uniform mat4 view;
uniform mat4 projection;
uniform mat4 light_space_transform;
uniform vec4 clip_plane0;
uniform isamplerBuffer tile_attrs;

/*****************************************************************************/
/* PROGRAM
/*****************************************************************************/

vec3 top_normal(int base, int top_vert)
{
    int word = 3 * top_vert;
    ivec4 a = texelFetch(tile_attrs, base + TOP_NORMALS_TEXEL + word / 4);
    ivec4 b = texelFetch(tile_attrs, base + TOP_NORMALS_TEXEL + word / 4 + 1);

    switch(word % 4) {
    case 0:  return intBitsToFloat(a.xyz);
    case 1:  return intBitsToFloat(a.yzw);
    case 2:  return intBitsToFloat(ivec3(a.zw, b.x));
    default: return intBitsToFloat(ivec3(a.w, b.xy));
    }
}

void main()
{
    int vert = gl_VertexID % VERTS_PER_TILE;
    int tri = vert / 3;
    int base = (gl_VertexID / VERTS_PER_TILE) * TILE_ATTR_TEXELS;

    ivec4 head = texelFetch(tile_attrs, base);
    int tri_attrs = texelFetch(tile_attrs, base + TRIS_TEXEL + tri / 4)[tri % 4];

    vec2  uv;
    vec3  normal;
    int   mid_indices = 0;
    ivec2 c1_indices = ivec2(0);
    ivec2 c2_indices = ivec2(0);
    int   tb_indices = 0;
    int   lr_indices = 0;

    if(vert < WALL_VERTS) {

        int face = vert / 6;
        int corner = WALL_VERT_CORNER[vert % 6];
        ivec4 wall_v = texelFetch(tile_attrs, base + WALL_V_TEXEL);

        normal = WALL_NORMALS[face];
        uv.x = (corner == CORNER_NE || corner == CORNER_SE) ? 1.0 : 0.0;
        uv.y = (corner == CORNER_NW) ? intBitsToFloat(wall_v[WALL_TOP_CORNER[face * 2 + 0]])
             : (corner == CORNER_NE) ? intBitsToFloat(wall_v[WALL_TOP_CORNER[face * 2 + 1]])
             : 0.0;
    }else{

        int top_vert = vert - WALL_VERTS;
        int quadrant = top_vert / 6;
        ivec4 south = texelFetch(tile_attrs, base + 1); /* SW, SE */
        ivec4 north = texelFetch(tile_attrs, base + 2); /* NW, NE */

        normal = top_normal(base, top_vert);
        uv = TOP_UVS[top_vert];
        mid_indices = (head.y << 16) >> 16;
        tb_indices = head.z;
        lr_indices = head.w;

        /* The quadrants are south, west, north, east */
        c1_indices = (quadrant == 2) ? north.xy : (quadrant == 3) ? south.zw : south.xy;
        c2_indices = (quadrant == 0) ? south.zw : (quadrant == 1) ? north.xy : north.zw;
    }

    to_fragment.uv = uv;
    to_fragment.mat_idx = tri_attrs & 0xffff;
    to_fragment.world_pos = (model * vec4(in_pos, 1.0)).xyz;
    to_fragment.normal = normalize(mat3(model) * normal);
    to_fragment.blend_mode = (tri_attrs << 8) >> 24;
    to_fragment.no_bump_map = (head.y << 8) >> 24;
    to_fragment.mid_indices = mid_indices;
    to_fragment.c1_indices = c1_indices;
    to_fragment.c2_indices = c2_indices;
    to_fragment.tb_indices = tb_indices;
    to_fragment.lr_indices = lr_indices;
    to_fragment.wang_index = head.x;
    to_fragment.light_space_pos = light_space_transform * vec4(to_fragment.world_pos, 1.0);

    to_geometry.normal = normalize(mat3(projection * view * model) * normal);

    gl_Position = projection * view * model * vec4(in_pos, 1.0);
    gl_ClipDistance[0] = dot(model * vec4(in_pos, 1.0), clip_plane0);
}

