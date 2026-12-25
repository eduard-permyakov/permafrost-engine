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

#ifndef COMPILER_H
#define COMPILER_H

/* What GCC, Clang and Visual Studio each spell in a way of their own. All of these go ahead of
 * the type of a declaration, but for PF_ALIGNED(), which may also go after the 'struct' keyword.
 */
#if defined(_MSC_VER)

#include <intrin.h>

#define PF_THREAD_LOCAL     __declspec(thread)
#define PF_NOINLINE         __declspec(noinline)
#define PF_USED
#define PF_ALIGNED(_n)      __declspec(align(_n))
/* The compiler carries no value read from memory across this */
#define PF_COMPILER_BARRIER() _ReadWriteBarrier()
/* An address in the frame of the function that asks */
#define PF_FRAME_ADDRESS()  _AddressOfReturnAddress()

#else

#define PF_THREAD_LOCAL     __thread
#define PF_NOINLINE         __attribute__((noinline))
#define PF_USED             __attribute__((used))
#define PF_ALIGNED(_n)      __attribute__((aligned(_n)))
#define PF_COMPILER_BARRIER() __asm__ volatile("" ::: "memory")
#define PF_FRAME_ADDRESS()  __builtin_frame_address(0)

#endif

#endif
