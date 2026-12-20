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

#version 330 core

layout (location = 0) in vec3 in_pos;
layout (location = 1) in vec2 in_uv;
layout (location = 2) in vec3 in_normal;

/* Per instance: the position and the turn about the Y axis, then the scale 
 * of the ground plane and of the height, and how much it rises along X and Z
 */
layout (location = 3) in vec4 in_place;
layout (location = 4) in vec4 in_scale;

/*****************************************************************************/
/* OUTPUTS                                                                   */
/*****************************************************************************/

out VertexToFrag {
    vec2 uv;
    vec3 normal;
    float lit;
}to_fragment;

/*****************************************************************************/
/* UNIFORMS                                                                  */
/*****************************************************************************/

uniform mat4 view;
uniform mat4 projection;

/*****************************************************************************/
/* PROGRAM                                                                   */
/*****************************************************************************/

vec3 turned(vec3 vec, float angle)
{
    float c = cos(angle), s = sin(angle);
    return vec3(c * vec.x - s * vec.z, vec.y, s * vec.x + c * vec.z);
}

void main()
{
    vec3 scale = in_scale.xyx;
    vec3 offset = turned(in_pos * scale, in_place.w);
    offset.y += dot(in_scale.zw, offset.xz);
    vec3 world_pos = offset + in_place.xyz;

    to_fragment.uv = in_uv;
    vec3 normal = turned(in_normal / scale, in_place.w);
    normal.xz -= in_scale.zw * normal.y;
    to_fragment.normal = normalize(normal);
    /* Less light gets to where a rock meets the ground. A mountain has that part buried. */
    to_fragment.lit = mix(0.55, 1.0, smoothstep(0.0, min(0.45 * in_scale.y, 4.0), in_pos.y * in_scale.y));
    gl_Position = projection * view * vec4(world_pos, 1.0);
}
