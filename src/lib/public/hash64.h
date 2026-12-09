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

#ifndef HASH64_H
#define HASH64_H

#include "pf_math.h"

#include <stdint.h>
#include <string.h>

/* Word-wise 64-bit hashing of state, for comparing two runs bit for bit */

#define H64_SEED (0xcbf29ce484222325ull)

static inline uint64_t h64_mix(uint64_t h, uint64_t word)
{
    h ^= word;
    h *= 0x9e3779b97f4a7c15ull;
    return h ^ (h >> 32);
}

static inline uint64_t h64_mix_f(uint64_t h, float val)
{
    uint32_t bits;
    memcpy(&bits, &val, sizeof(bits));
    return h64_mix(h, bits);
}

static inline uint64_t h64_mix_vec2(uint64_t h, vec2_t val)
{
    h = h64_mix_f(h, val.x);
    return h64_mix_f(h, val.z);
}

static inline uint64_t h64_mix_vec3(uint64_t h, vec3_t val)
{
    h = h64_mix_f(h, val.x);
    h = h64_mix_f(h, val.y);
    return h64_mix_f(h, val.z);
}

static inline uint64_t h64_mix_quat(uint64_t h, quat_t val)
{
    h = h64_mix_vec3(h, (vec3_t){val.x, val.y, val.z});
    return h64_mix_f(h, val.w);
}

static inline uint64_t h64_mix_str(uint64_t h, const char *str)
{
    for(; *str; str++)
        h = h64_mix(h, (unsigned char)*str);
    return h;
}

/* Spreads every input bit over the result, so that sums of finished hashes
 * do not cancel out
 */
static inline uint64_t h64_final(uint64_t h)
{
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    return h ^ (h >> 33);
}

#endif
