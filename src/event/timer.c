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

#define MEM_FILE_SYS MEM_SYS_EVENT
#define MEM_FILE_SUB MEM_SUB_EVENT_TIMER

#include "../game/public/game.h"
#include "public/timer.h"
#include "public/event.h"

/* The ticks slower than 20 Hz come this many sixtieths after one of the 20 Hz
 * ticks, so that their work shares a tick with neither the 20 Hz tick's nor
 * the automation's, which comes on the sixtieth before the next 20 Hz tick
 */
#define SLOW_TICK_PHASE  (1)

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void E_Timer_RunTick(void)
{
    G_SimTickAdvance();
    uint64_t tick = G_SimTick();
    G_SimTickBegin();

    E_Global_NotifyTick(EVENT_60HZ_TICK);

    if(tick % 120 == SLOW_TICK_PHASE)
        E_Global_NotifyTick(EVENT_HALFHZ_TICK);

    if(tick % 60 == SLOW_TICK_PHASE)
        E_Global_NotifyTick(EVENT_1HZ_TICK);

    if(tick % 12 == SLOW_TICK_PHASE)
        E_Global_NotifyTick(EVENT_5HZ_TICK);

    if(tick % 6 == SLOW_TICK_PHASE)
        E_Global_NotifyTick(EVENT_10HZ_TICK);

    if(tick % 4 == 0)
        E_Global_NotifyTick(EVENT_15HZ_TICK);

    if(tick % 3 == 0)
        E_Global_NotifyTick(EVENT_20HZ_TICK);

    if(tick % 2 == 0)
        E_Global_NotifyTick(EVENT_30HZ_TICK);

    G_SimTickEnd();
}
