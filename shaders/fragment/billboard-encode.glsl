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

/* Encodes one mip level of a freshly baked cell into 4x4 blocks, a block a
 * fragment: BC3 from the colour, or BC5 from a pair of the surface's channels.
 * The endpoints span each block's values; the colour's start inset along the
 * block's main diagonal and are then fitted to the texels by least squares
 */

#define MODE_BC3     0
#define MODE_BC5_RG  1
#define MODE_BC5_BA  2

/*****************************************************************************/
/* OUTPUTS                                                                   */
/*****************************************************************************/

out uvec4 o_block;

/*****************************************************************************/
/* UNIFORMS                                                                  */
/*****************************************************************************/

uniform sampler2DArray encode_src;
uniform int            encode_level;
uniform int            encode_mode;

/*****************************************************************************/
/* PROGRAM                                                                   */
/*****************************************************************************/

/* Places a 'nbits'-wide field at 'bit' of a 64-bit word held as two halves */
uvec2 put_bits(uvec2 word, uint val, int bit)
{
    if(bit < 32) {
        word.x |= val << uint(bit);
        if(bit > 29)
            word.y |= val >> uint(32 - bit);
    }else{
        word.y |= val << uint(bit - 32);
    }
    return word;
}

/* A BC4 block of 16 values in [0, 255], in its eight-value mode */
uvec2 bc4_block(float vals[16])
{
    float lo = 255.0, hi = 0.0;
    for(int i = 0; i < 16; i++) {
        lo = min(lo, vals[i]);
        hi = max(hi, vals[i]);
    }
    uint a0 = uint(hi), a1 = uint(lo);
    uvec2 ret = uvec2(a0 | (a1 << 8u), 0u);
    if(a0 == a1)
        return ret;

    float range = float(a0) - float(a1);
    for(int i = 0; i < 16; i++) {
        /* Sevenths of the way from the first endpoint to the second, as the
         * palette orders them: the endpoints, then the six between
         */
        uint k = uint(clamp(floor((float(a0) - vals[i]) / range * 7.0 + 0.5), 0.0, 7.0));
        uint idx = (k == 0u) ? 0u : ((k == 7u) ? 1u : k + 1u);
        ret = put_bits(ret, idx, 16 + 3 * i);
    }
    return ret;
}

uint pack_565(vec3 c)
{
    uvec3 q = uvec3(floor(c * vec3(31.0, 63.0, 31.0) / 255.0 + 0.5));
    return (q.r << 11u) | (q.g << 5u) | q.b;
}

vec3 unpack_565(uint c)
{
    uvec3 q = uvec3((c >> 11u) & 31u, (c >> 5u) & 63u, c & 31u);
    return vec3((q.r << 3u) | (q.r >> 2u), (q.g << 2u) | (q.g >> 4u), (q.b << 3u) | (q.b >> 2u));
}

/* The weight of the first endpoint in each of the four palette colours */
float palette_weight(uint idx)
{
    return (idx == 0u) ? 1.0 : ((idx == 1u) ? 0.0 : ((idx == 2u) ? 2.0 / 3.0 : 1.0 / 3.0));
}

/* The endpoints packed, and each colour's nearest of the palette they make */
uvec2 bc1_fit(vec3 cols[16], vec3 hi, vec3 lo)
{
    uint c0 = pack_565(hi);
    uint c1 = pack_565(lo);
    vec3 pal[4];
    pal[0] = unpack_565(c0);
    pal[1] = unpack_565(c1);
    pal[2] = (2.0 * pal[0] + pal[1]) / 3.0;
    pal[3] = (pal[0] + 2.0 * pal[1]) / 3.0;

    uint indices = 0u;
    for(int i = 0; i < 16; i++) {
        uint best = 0u;
        float best_dist = 1e20;
        for(int p = 0; p < 4; p++) {
            vec3 d = cols[i] - pal[p];
            float dist = dot(d, d);
            if(dist < best_dist) {
                best_dist = dist;
                best = uint(p);
            }
        }
        indices |= best << uint(2 * i);
    }
    return uvec2(c0 | (c1 << 16u), indices);
}

/* The endpoints that best fit the colours by least squares, each colour kept
 * at the palette entry 'indices' gives it; false where they are undetermined
 */
bool bc1_refit(vec3 cols[16], uint indices, out vec3 hi, out vec3 lo)
{
    float aa = 0.0, ab = 0.0, bb = 0.0;
    vec3 ax = vec3(0.0), bx = vec3(0.0);
    for(int i = 0; i < 16; i++) {
        float w = palette_weight((indices >> uint(2 * i)) & 3u);
        aa += w * w;
        ab += w * (1.0 - w);
        bb += (1.0 - w) * (1.0 - w);
        ax += w * cols[i];
        bx += (1.0 - w) * cols[i];
    }
    float det = aa * bb - ab * ab;
    if(abs(det) < 1e-6) {
        hi = lo = vec3(0.0);
        return false;
    }
    hi = clamp((bb * ax - ab * bx) / det, 0.0, 255.0);
    lo = clamp((aa * bx - ab * ax) / det, 0.0, 255.0);
    return true;
}

/* The colour half of a BC3 block, which always decodes with four colours */
uvec2 bc1_colour(vec3 cols[16])
{
    vec3 lo = vec3(255.0), hi = vec3(0.0);
    for(int i = 0; i < 16; i++) {
        lo = min(lo, cols[i]);
        hi = max(hi, cols[i]);
    }

    /* The box's diagonal that follows the colours: green and blue flipped
     * where they fall as red rises
     */
    vec3 mid = (lo + hi) * 0.5;
    float cov_g = 0.0, cov_b = 0.0;
    for(int i = 0; i < 16; i++) {
        vec3 d = cols[i] - mid;
        cov_g += d.r * d.g;
        cov_b += d.r * d.b;
    }
    if(cov_g < 0.0) {
        float t = lo.g; lo.g = hi.g; hi.g = t;
    }
    if(cov_b < 0.0) {
        float t = lo.b; lo.b = hi.b; hi.b = t;
    }
    vec3 inset = (hi - lo) / 16.0;
    hi -= inset;
    lo += inset;

    uvec2 ret = bc1_fit(cols, hi, lo);
    vec3 refit_hi, refit_lo;
    if(bc1_refit(cols, ret.y, refit_hi, refit_lo)) {
        ret = bc1_fit(cols, refit_hi, refit_lo);
    }
    return ret;
}

void main()
{
    ivec2 base = ivec2(gl_FragCoord.xy) * 4;
    vec4 texels[16];
    for(int i = 0; i < 16; i++) {
        texels[i] = floor(texelFetch(encode_src, ivec3(base + ivec2(i % 4, i / 4), 0), encode_level)
                  * 255.0 + 0.5);
    }

    if(encode_mode == MODE_BC3) {
        vec3 cols[16];
        float alphas[16];
        for(int i = 0; i < 16; i++) {
            cols[i] = texels[i].rgb;
            alphas[i] = texels[i].a;
        }
        o_block = uvec4(bc4_block(alphas), bc1_colour(cols));
        return;
    }

    float xs[16], ys[16];
    for(int i = 0; i < 16; i++) {
        vec2 pair = (encode_mode == MODE_BC5_RG) ? texels[i].rg : texels[i].ba;
        xs[i] = pair.x;
        ys[i] = pair.y;
    }
    o_block = uvec4(bc4_block(xs), bc4_block(ys));
}
