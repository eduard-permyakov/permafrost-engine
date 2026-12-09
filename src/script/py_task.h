/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2020-2023 Eduard Permyakov 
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

#ifndef PY_TASK_H
#define PY_TASK_H

#include <Python.h> /* Must be first */
#include <stdbool.h>

bool      S_Task_Init(void);
void      S_Task_Shutdown(void);
void      S_Task_Clear(void);
void      S_Task_KillAll(void);
void      S_Task_PyRegister(PyObject *module);
PyObject *S_Task_GetAll(void);
void      S_Task_Flush(void);
/* The bytecode instructions the running script task's slice has run, or 0 outside one */
uint64_t  S_Task_SliceWork(void);
/* Ends the running script task's slice where it stands, as its yield_ would, once it has run 'bound' of them */
bool      S_Task_GiveWay(uint64_t bound);
/* Runs the tasks a load made, in the order they blocked in before the save */
void      S_Task_RunLoaded(void);
/* Forgets the tasks a failed load made */
void      S_Task_DropLoaded(void);
/* The counters the tasks' block and creation sequences are drawn from */
void      S_Task_GetSeqs(uint64_t *out_block, uint64_t *out_create);
void      S_Task_SetSeqs(uint64_t block, uint64_t create);
/* Hashes the tasks for the determinism checks */
uint64_t  S_Task_DetHash(const char *dump);

/* From inside a view task's slice: gives the script thread up, to take a call
 * or to run on in the next world window */
void S_Task_ViewPark(void);
#endif

