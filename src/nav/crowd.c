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

#include "crowd.h"
#include "../main.h"
#include "../perf/public/mem.h"
#include "../lib/public/hash64.h"

#include <string.h>

#define SAMPLE_PERIOD_TICKS     (10)
/* An average goes this part of the way to the last sample: 4 seconds or so */
#define AVERAGE_SHIFT           (3)
/* The averages are in 1/256 of a man */
#define ONE_MAN                 (256)
/* A chunk is looked at every so many ticks, those of one tick a part of the map */
#define LOOK_PERIOD_TICKS       (20)
/* And keeps what the fields read for so many looks at least */
#define KEEP_LOOKS              (3)
/* The patches that have to be of another level for the fields to be built anew */
#define MIN_CHANGED             (4)
#define NLEVELS                 (4)
#define IDX(r, width, c)        ((r) * (width) + (c))
#define MIN(a, b)               ((a) < (b) ? (a) : (b))
#define MAX(a, b)               ((a) > (b) ? (a) : (b))

struct chunk_crowd{
    uint16_t           avg[CROWD_RES][CROWD_RES];
    uint16_t           seen[CROWD_RES][CROWD_RES];
    /* What the fields read */
    struct crowd_chunk shown;
    /* Whether any patch has an average, and any shown level is not 0 */
    bool               live;
    bool               crowded;
    uint8_t            kept;
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

/* The men on a patch and those about it, 48 units a side, from which each level begins */
static const int           s_begins[NLEVELS] = {0, 12, 22, 36};
static struct chunk_crowd *s_chunks;
static int                 s_width, s_height;
static uint32_t            s_tick;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static bool resize(int width, int height)
{
    if(s_chunks && s_width == width && s_height == height)
        return true;
    N_Crowd_Shutdown();
    s_chunks = PF_CALLOC(width * height, sizeof(struct chunk_crowd));
    if(!s_chunks)
        return false;
    s_width = width;
    s_height = height;
    return true;
}

/* The average of the patch and those about it, over the chunk's edge as well */
static uint32_t about(int r, int c)
{
    uint32_t ret = 0;
    for(int pr = MAX(r - 1, 0); pr <= MIN(r + 1, s_height * CROWD_RES - 1); pr++) {
    for(int pc = MAX(c - 1, 0); pc <= MIN(c + 1, s_width * CROWD_RES - 1); pc++) {
        const struct chunk_crowd *cc = &s_chunks[IDX(pr / CROWD_RES, s_width, pc / CROWD_RES)];
        ret += cc->avg[pr % CROWD_RES][pc % CROWD_RES];
    }}
    return ret;
}

/* The level for so many men, which it leaves only once they are clearly fewer */
static uint8_t level_of(uint32_t men, uint8_t was)
{
    uint8_t ret = 0;
    for(int i = 1; i < NLEVELS; i++) {
        uint32_t begins = s_begins[i] * ONE_MAN;
        if(men >= begins || (i <= was && men * 4 >= begins * 3))
            ret = i;
    }
    return ret;
}

static void average(struct chunk_crowd *cc)
{
    bool live = false;
    for(int r = 0; r < CROWD_RES; r++) {
    for(int c = 0; c < CROWD_RES; c++) {
        int target = MIN(cc->seen[r][c], 200) * ONE_MAN;
        int step = target - cc->avg[r][c];
        /* Rounded away from nothing, so that it gets all the way */
        step = (step >= 0) ? (step + (1 << AVERAGE_SHIFT) - 1) >> AVERAGE_SHIFT
                           : -((-step + (1 << AVERAGE_SHIFT) - 1) >> AVERAGE_SHIFT);
        cc->avg[r][c] += step;
        live |= (cc->avg[r][c] != 0);
    }}
    cc->live = live;
    memset(cc->seen, 0, sizeof(cc->seen));
}

/* Whether what the fields read of the chunk is another crowd now */
static bool look(int row, int col)
{
    struct chunk_crowd *cc = &s_chunks[IDX(row, s_width, col)];
    if(cc->kept < KEEP_LOOKS) {
        cc->kept++;
        return false;
    }
    if(!cc->live && !cc->crowded)
        return false;

    struct crowd_chunk now;
    int nchanged = 0;
    bool crowded = false;
    for(int r = 0; r < CROWD_RES; r++) {
    for(int c = 0; c < CROWD_RES; c++) {
        uint8_t was = cc->shown.level[r][c];
        now.level[r][c] = level_of(about(row * CROWD_RES + r, col * CROWD_RES + c), was);
        nchanged += (now.level[r][c] != was);
        crowded |= (now.level[r][c] != 0);
    }}
    /* The last of a crowd that has left goes, however few its patches are */
    if(nchanged == 0 || (nchanged < MIN_CHANGED && crowded))
        return false;
    cc->shown = now;
    cc->crowded = crowded;
    cc->kept = 0;
    return true;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void N_Crowd_Clear(void)
{
    if(s_chunks) {
        memset(s_chunks, 0, s_width * s_height * sizeof(struct chunk_crowd));
    }
    s_tick = 0;
}

void N_Crowd_Shutdown(void)
{
    PF_FREE(s_chunks);
    s_chunks = NULL;
    s_width = s_height = 0;
    s_tick = 0;
}

bool N_Crowd_SampleDue(void)
{
    return (s_tick % SAMPLE_PERIOD_TICKS) == 0;
}

void N_Crowd_Add(int width, int height, struct tile_desc at)
{
    if(!resize(width, height))
        return;
    struct chunk_crowd *cc = &s_chunks[IDX(at.chunk_r, s_width, at.chunk_c)];
    cc->seen[at.tile_r / CROWD_PATCH_TILES][at.tile_c / CROWD_PATCH_TILES]++;
    cc->live = true;
}

void N_Crowd_Tick(int width, int height, void (*changed)(struct coord chunk, void *arg), void *arg)
{
    ASSERT_IN_MAIN_THREAD();
    if(!resize(width, height))
        return;

    if(N_Crowd_SampleDue()) {
        for(int i = 0; i < s_width * s_height; i++) {
            if(s_chunks[i].live) {
                average(&s_chunks[i]);
            }
        }
    }
    for(int i = s_tick % LOOK_PERIOD_TICKS; i < s_width * s_height; i += LOOK_PERIOD_TICKS) {
        if(look(i / s_width, i % s_width)) {
            changed((struct coord){i / s_width, i % s_width}, arg);
        }
    }
    s_tick++;
}

const struct crowd_chunk *N_Crowd_At(int width, struct coord chunk)
{
    if(!s_chunks || width != s_width || chunk.r >= s_height)
        return NULL;
    const struct chunk_crowd *cc = &s_chunks[IDX(chunk.r, s_width, chunk.c)];
    return cc->crowded ? &cc->shown : NULL;
}

uint64_t N_Crowd_DetHash(void)
{
    uint64_t sum = 0;
    for(int i = 0; i < s_width * s_height; i++) {
        const struct chunk_crowd *cc = &s_chunks[i];
        if(!cc->live && !cc->crowded)
            continue;
        uint64_t h = h64_mix(H64_SEED, i);
        h = h64_mix(h, cc->kept);
        for(int r = 0; r < CROWD_RES; r++) {
        for(int c = 0; c < CROWD_RES; c++) {
            h = h64_mix(h, cc->avg[r][c] | ((uint32_t)cc->shown.level[r][c] << 16));
        }}
        sum += h64_final(h);
    }
    return sum + s_tick;
}
