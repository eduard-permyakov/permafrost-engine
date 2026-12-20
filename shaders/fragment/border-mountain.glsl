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

/* The terrain's, so that the mountains are lit as the ground they stand on */
#define AMBIENT     0.7
#define DIFFUSE     0.9

in VertexToFrag {
    vec2 uv;
    vec3 normal;
    float lit;
}from_vertex;

out vec4 o_frag_color;

uniform sampler2D texture0;
uniform vec3      ambient_color;
uniform vec3      light_color;
uniform vec3      light_pos;

void main()
{
    /* As for the rest of the world, the light comes from one direction everywhere */
    float diff = max(dot(normalize(from_vertex.normal), normalize(light_pos)), 0.0);
    vec3 light = AMBIENT * ambient_color + DIFFUSE * diff * light_color;
    o_frag_color = vec4(texture(texture0, from_vertex.uv).rgb * light * from_vertex.lit, 1.0);
}
