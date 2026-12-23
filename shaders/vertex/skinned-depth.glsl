/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2018-2023 Eduard Permyakov 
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
layout (location = 4) in ivec3 in_joint_indices0;
layout (location = 5) in ivec3 in_joint_indices1;
layout (location = 6) in vec3  in_joint_weights0;
layout (location = 7) in vec3  in_joint_weights1;

/*****************************************************************************/
/* UNIFORMS                                                                  */
/*****************************************************************************/

uniform mat4 model;
uniform mat4 light_space_transform;
uniform vec4 clip_plane0;

uniform samplerBuffer posebuff;
uniform int inv_bind_mats_offset;
uniform int curr_pose_mats_offset;

/*****************************************************************************/
/* PROGRAM                                                                   */
/*****************************************************************************/

/* A texel holds a column of a matrix */
mat4 pose_read_mat4(int texel)
{
    return mat4(
        texelFetch(posebuff, texel + 0),
        texelFetch(posebuff, texel + 1),
        texelFetch(posebuff, texel + 2),
        texelFetch(posebuff, texel + 3)
    );
}

void main()
{
    float tot_weight = in_joint_weights0[0] + in_joint_weights0[1] + in_joint_weights0[2]
                     + in_joint_weights1[0] + in_joint_weights1[1] + in_joint_weights1[2];

    /* If all weights are 0, treat this vertex as a static one.
     * Non-animated vertices will have their weights explicitly zeroed out. 
     */
    if(tot_weight == 0.0) {

        gl_Position = light_space_transform * model * vec4(in_pos, 1.0);
        gl_ClipDistance[0] = dot(model * gl_Position, clip_plane0);

    }else {

        vec3 new_pos =  vec3(0.0, 0.0, 0.0);
        int inv_bind_base = inv_bind_mats_offset / 16;
        int pose_base = curr_pose_mats_offset / 16;

        for(int w_idx = 0; w_idx < 6; w_idx++) {

            float weight = w_idx < 3 ? in_joint_weights0[w_idx % 3]
                                     : in_joint_weights1[w_idx % 3];
            if(weight == 0.0)
                continue;

            int joint_idx = int(w_idx < 3 ? in_joint_indices0[w_idx % 3]
                                          : in_joint_indices1[w_idx % 3]);

            mat4 inv_bind_mat = pose_read_mat4(inv_bind_base + 4 * joint_idx);
            mat4 pose_mat     = pose_read_mat4(pose_base + 4 * joint_idx);

            float fraction = weight / tot_weight;

            mat4 bone_mat = fraction * pose_mat * inv_bind_mat;

            new_pos += (bone_mat * vec4(in_pos, 1.0)).xyz;
        }

        gl_Position = light_space_transform * model * vec4(new_pos, 1.0f);
        gl_ClipDistance[0] = dot(model * gl_Position, clip_plane0);
    }
}

