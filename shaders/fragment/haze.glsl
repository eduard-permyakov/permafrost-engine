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

out vec4 o_frag_color;

uniform sampler2D haze_depth;
uniform mat4      haze_unproject;

/* The haze at the horizon by direction, with the average of it in the second row */
uniform samplerCube skybox;
uniform sampler2D   haze_horizon;
/* Nothing where it starts, and everything where it ends */
uniform vec2        haze_range;
uniform float       haze_strength;

/* How far up from the horizon the sky takes over from the haze */
#define HAZE_SKY_HEIGHT 0.12

vec3 sky_colour(vec3 dir)
{
    /* Account for OpenGL's weird cubemap coordinate system */
    if(abs(dir.y) > abs(dir.x) && abs(dir.y) > abs(dir.z)) {
        dir = vec3(-dir.z, dir.y, -dir.x); 
    }
    return texture(skybox, dir).rgb;
}

vec3 horizon_colour(vec3 dir)
{
    /* Seen steeply, the directions come together: there it is the average */
    vec3 average = textureLod(haze_horizon, vec2(0.5, 0.75), 0.0).rgb;
    float level = smoothstep(0.6, 1.0, length(dir.xz));
    if(level <= 0.0)
        return average;
    vec3 color = textureLod(haze_horizon, vec2(atan(dir.z, dir.x) / 6.2831853, 0.25), 0.0).rgb;
    return mix(average, color, level);
}

void main()
{
    ivec2 texel = ivec2(gl_FragCoord.xy);
    float depth = texelFetch(haze_depth, texel, 0).r;
    if(depth >= 1.0)
        discard;

    vec2 uv = (vec2(texel) + 0.5) / vec2(textureSize(haze_depth, 0));
    vec4 pos = haze_unproject * vec4(vec3(uv, depth) * 2.0 - 1.0, 1.0);
    vec3 delta = pos.xyz / pos.w;
    float dist = length(delta);

    float haze = haze_strength * smoothstep(haze_range.x, haze_range.y, dist);
    if(haze <= 0.0)
        discard;

    /* To the colour the sky has behind it, so that what is cut off at the end
     * of the view leaves no edge
     */
    vec3 dir = delta / dist;
    vec3 color = horizon_colour(dir);
    if(dir.y > 0.0) {
        color = mix(color, sky_colour(dir), smoothstep(0.0, HAZE_SKY_HEIGHT, dir.y));
    }
    o_frag_color = vec4(color, haze);
}

