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


#ifndef PY_FRAME_H
#define PY_FRAME_H

#include <Python.h> /* Must be first */
#include <stdbool.h>

/* Frames, generators and the stacks of fibers, in terms of plain objects.
 *
 * What a capture returns is a tuple of ordinary objects (code, functions, dicts,
 * tuples, bytes, ints, None, other frames and generators) which the pickler
 * writes like any other tuple. It is made for the save and refers to objects
 * made for it, so it has to outlive the save's memo: hand it to 'deferred_free'.
 * Its layout is private to py_frame.c. It is the same for the GIL and the
 * free-threaded build, and does not depend on what the interpreter specialised.
 *
 * Frames and generators take part in reference cycles, so each is rebuilt in two
 * steps. The code is written first (it never refers to a frame), then the shell
 * is made and memoised, then the state is read and the shell filled:
 *
 *     save: pickle(S_Frame_Code(f)), NEW_SHELL, put(f), pickle(S_Frame_Capture(f)), FILL
 *     load: shell = S_Frame_NewShell(code), S_Frame_Fill(shell, state)
 *
 * A shell is a valid object from the start: a frame that has ended, or an
 * exhausted generator. It can be collected, walked and freed at any point, also
 * when the load fails before it is filled.
 *
 * Nothing in a state is trusted: a 'Fill' checks it against the code and raises
 * ValueError or TypeError on what the interpreter could not run. Functions named
 * in it must have their code, globals and builtins by then; their closures,
 * defaults and attributes may still be filled in later.
 *
 * Functions returning an object give a new reference, or NULL with an exception
 * set. Those returning int give 0, or -1 with an exception set.
 */

/* Frame objects (sys._getframe(), tb_frame, gi_frame). A frame object is always
 * saved as one that has ended: its locals, position, trace settings and f_back.
 * If it is that of a frame which can go on, the generator or the pf.Task which
 * runs it refers to it, and takes it over again when that is filled or resumed.
 * Never an error for the kind of frame.
 */
PyObject *S_Frame_Code(PyObject *frame);
PyObject *S_Frame_Capture(PyObject *frame);
PyObject *S_Frame_NewShell(PyObject *code);
int       S_Frame_Fill(PyObject *frame, PyObject *state);

/* Generators, coroutines and asynchronous generators: 'type' is one of
 * PyGen_Type, PyCoro_Type and PyAsyncGen_Type. The state holds all but what is
 * derived from the object's address: names, position, locals and stack, the
 * exception it is handling, its frame object if one was made, the origin or
 * finaliser and the flags of asynchronous ones.
 * One that is running at the time belongs to the stack that runs it. If that is
 * a task's, the task saves its frame and revives it; else it comes back exhausted,
 * as it did in 2.7.
 */
PyObject *S_Gen_Code(PyObject *gen);
PyObject *S_Gen_Capture(PyObject *gen);
PyObject *S_Gen_NewShell(PyTypeObject *type, PyObject *code);
int       S_Gen_Fill(PyObject *gen, PyObject *state);

/* The rest is for py_task.c.
 *
 * The part of the script thread's one thread state that belongs to a C stack:
 * exchanged with the thread state's when a fiber is entered and left. The table in
 * bench/py315/notes/tasks.md gives the reason for every field of the struct.
 */
struct py_stack;

/* 'stack_base' and 'stack_size' are the C stack the fiber runs on */
struct py_stack *S_Stack_New(void);
void             S_Stack_SetBounds(struct py_stack *stack, void *stack_base, size_t stack_size);
/* The stack must not be the running one. Frames still on it are dropped */
void             S_Stack_Free(struct py_stack *stack);
/* Exchanges the thread state's fields with those kept in 'stack': called once to
 * enter it and once to leave it
 */
void             S_Stack_Enter(struct py_stack *stack);
void             S_Stack_Leave(struct py_stack *stack);
bool             S_Stack_HasFrames(const struct py_stack *stack);
/* Sets the exception that the stack finds raised when it is next entered: steals 'exc' */
void             S_Stack_SetRaised(struct py_stack *stack, PyObject *exc);

/* The frames of a stack that is not running, with the way each takes the result
 * of the one it called, and its exceptions, context and per-thread dict. They
 * are appended to 'out', an empty list, which can be memoised before: the frames may
 * lead back to it. Raises RuntimeError, naming the function, where a frame was called
 * through C code that a load could not go on with.
 */
int              S_Stack_Capture(struct py_stack *stack, PyObject *out);
/* Rebuilds the frames of a captured list on the running, empty stack, and leaves
 * it as it was while the innermost waited on its call. Checks all of it first.
 */
int              S_Stack_Rebuild(struct py_stack *stack, PyObject *captured);
/* Hands 'result' (stolen), or the exception set if it is NULL, to the innermost
 * rebuilt frame as what its call returned, and runs that frame and its callers to
 * their end. Returns what the outermost returned.
 */
PyObject        *S_Stack_Resume(struct py_stack *stack, PyObject *result);
/* Frees the rebuilt frames without running them. An exception that is set stays */
void             S_Stack_Drop(struct py_stack *stack);

/* 'blocks' tells of a built-in function whether a task can be saved while it waits in it */
bool             S_Frame_Init(bool (*blocks)(PyObject *func));
void             S_Frame_Shutdown(void);

#endif
