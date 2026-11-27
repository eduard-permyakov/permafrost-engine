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

/*****************************************************************************/
/* INPUTS                                                                    */
/*****************************************************************************/

in VertexToFrag{
         vec2  uv;
         float card_depth;
    flat float depth_slope;
    flat int   layer;
    flat int   layer_next;
    flat float blend;
}from_vertex;

/*****************************************************************************/
/* UNIFORMS                                                                  */
/*****************************************************************************/

/* The model's depths as the bake's light saw it; 1 where it saw nothing */
uniform sampler2DArray tex_array0;

/*****************************************************************************/
/* PROGRAM                                                                   */
/*****************************************************************************/

void main()
{
    float depth = texture(tex_array0, vec3(from_vertex.uv, float(from_vertex.layer))).r;
    float blend = from_vertex.blend;

    /* Between keyframes the silhouette is the one the colour pass shows: where
     * the cells' mixed coverage reaches half, at their coverage-weighted depth
     */
    if(blend > 0.0) {
        float depth_next = texture(tex_array0, vec3(from_vertex.uv, float(from_vertex.layer_next))).r;
        float cover = (1.0 - blend) * float(depth < 1.0);
        float cover_next = blend * float(depth_next < 1.0);
        if(cover + cover_next < 0.5)
            discard;
        depth = (cover * depth + cover_next * depth_next) / (cover + cover_next);
    }else if(depth >= 1.0) {
        discard;
    }

    float ndc = from_vertex.card_depth + from_vertex.depth_slope * (2.0 * depth - 1.0);
    gl_FragDepth = 0.5 * ndc + 0.5;
}
