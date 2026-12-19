/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2018-2026 Eduard Permyakov 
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

#define MAX_MATERIALS 16

#define SPECULAR_STRENGTH  0.5
#define SPECULAR_SHININESS 2

#define SHADOW_MULTIPLIER 0.55

/* The 'shadows_on' mode used by the impostor bake */
#define SHADOWS_MODE_BAKE 2

/*****************************************************************************/
/* INPUTS                                                                    */
/*****************************************************************************/

in VertexToFrag {
         vec2 uv;
    flat int  mat_idx;
         vec3 world_pos;
         vec3 normal;
         vec4 light_space_pos;
}from_vertex;

/*****************************************************************************/
/* OUTPUTS                                                                   */
/*****************************************************************************/

layout(location = 0) out vec4 o_frag_color;
/* The impostor bake's second target: the octahedral normal and the ambient and
 * specular strengths, relative to the diffuse colour the first target holds
 */
layout(location = 1) out vec4 o_baked_surface;

/*****************************************************************************/
/* UNIFORMS                                                                  */
/*****************************************************************************/

uniform vec3 ambient_color;
uniform vec3 light_color;
uniform vec3 light_pos;
uniform vec3 view_pos;

uniform int shadows_on;
uniform sampler2D shadow_map;
/* In the shadow map's depth */
uniform float shadow_bias;
/* The distances from the camera over which shadows fade out */
uniform vec2 shadow_fade;

/* The mesh's textures are resident in the shared batch storage and may be
 * spread across several arrays; each material carries the (array, slot) at
 * which its texture lives. */
uniform sampler2DArray tex_array0;
uniform sampler2DArray tex_array1;
uniform sampler2DArray tex_array2;
uniform sampler2DArray tex_array3;

struct material{
    float ambient_intensity;
    vec3  diffuse_clr;
    vec3  specular_clr;
    int   tex_array;
    int   tex_slot;
};

uniform material materials[MAX_MATERIALS];

/*****************************************************************************/
/* PROGRAM                                                                   */
/*****************************************************************************/

vec4 sample_material(int mat_idx, vec2 uv)
{
    int slice = materials[mat_idx].tex_slot;
    switch(materials[mat_idx].tex_array) {
    case 1:  return texture(tex_array1, vec3(uv, slice));
    case 2:  return texture(tex_array2, vec3(uv, slice));
    case 3:  return texture(tex_array3, vec3(uv, slice));
    default: return texture(tex_array0, vec3(uv, slice));
    }
}

float shadow_strength(vec3 ws_pos)
{
    return 1.0 - smoothstep(shadow_fade.x, shadow_fade.y, distance(view_pos, ws_pos));
}

float shadow_factor(vec4 light_space_pos)
{
    vec3 proj_coords = (light_space_pos.xyz / light_space_pos.w) * 0.5 + 0.5;
    if(proj_coords.x < 0.0 || proj_coords.x > 1.0)
        return 0.0;
    if(proj_coords.y < 0.0 || proj_coords.y > 1.0)
        return 0.0;
    if(proj_coords.z > 0.95)
        return 0.0;

    float closest_depth = texture(shadow_map, proj_coords.xy).r;
    float current_depth = proj_coords.z;
    if(current_depth - shadow_bias > closest_depth) {
        return 1.0;
    }else {
        return 0.0;
    }
}

vec2 sign_not_zero(vec2 v)
{
    return vec2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
}

vec2 octahedral_encode(vec3 n)
{
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    return (n.z >= 0.0) ? n.xy : (1.0 - abs(n.yx)) * sign_not_zero(n.xy);
}

/* The impostor bake keeps the surface rather than its lighting, which the
 * sprite applies when drawn, so a sprite seen from off its baked direction is
 * still lit as the mesh would be
 */
void bake_surface(vec3 tex_color)
{
    material mat = materials[from_vertex.mat_idx];
    float diffuse = max(max(mat.diffuse_clr.r, mat.diffuse_clr.g), max(mat.diffuse_clr.b, 1e-3));
    float specular = (mat.specular_clr.r + mat.specular_clr.g + mat.specular_clr.b) / 3.0;

    o_frag_color = vec4(tex_color * mat.diffuse_clr, 1.0);
    o_baked_surface = vec4(
        octahedral_encode(normalize(from_vertex.normal)) * 0.5 + 0.5,
        clamp(mat.ambient_intensity / diffuse * 0.25, 0.0, 1.0),
        clamp(SPECULAR_STRENGTH * specular / diffuse * 0.25, 0.0, 1.0));
}

void main()
{
    vec4 tex_color = sample_material(from_vertex.mat_idx, from_vertex.uv);

    o_baked_surface = vec4(0.5, 0.5, 0.0, 0.0);

    /* Simple alpha test to reject transparent pixels (with mipmapping) */
    tex_color.rgb *= tex_color.a;
    if(tex_color.a <= 0.5)
        discard;

    if(shadows_on == SHADOWS_MODE_BAKE) {
        bake_surface(tex_color.rgb);
        return;
    }

    /* Ambient calculations */
    vec3 ambient = materials[from_vertex.mat_idx].ambient_intensity * ambient_color;

    /* Diffuse calculations */
    vec3 light_dir = normalize(light_pos);  
    float diff = max(dot(from_vertex.normal, light_dir), 0.0);
    vec3 diffuse = light_color * (diff * materials[from_vertex.mat_idx].diffuse_clr);

    /* Specular calculations */
    vec3 view_dir = normalize(view_pos - from_vertex.world_pos);
    vec3 reflect_dir = reflect(-light_dir, from_vertex.normal);  
    float spec = pow(max(dot(view_dir, reflect_dir), 0.0), SPECULAR_SHININESS);
    vec3 specular = SPECULAR_STRENGTH * light_color * (spec * materials[from_vertex.mat_idx].specular_clr);

    vec4 final_color = vec4( (ambient * 0.55 + diffuse * 1.5 + specular * 1.5) * tex_color.xyz, 1.0);
    if(!bool(shadows_on)) {
        o_frag_color = final_color;
        return;
    }

    /* Shadow calculations */
    float shadow = shadow_factor(from_vertex.light_space_pos);
    shadow *= shadow_strength(from_vertex.world_pos);
    o_frag_color = vec4(final_color.xyz * mix(1.0, SHADOW_MULTIPLIER, shadow), 1.0);
}

