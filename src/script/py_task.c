/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2020-2026 Eduard Permyakov 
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

#define MEM_FILE_SYS MEM_SYS_SCRIPT
#define MEM_FILE_SUB MEM_SUB_SCRIPT_TASK

#define PY_SSIZE_T_CLEAN
#include <Python.h> /* Must be first */

#include "py_task.h"
#include "py_frame.h"
#include "py_compat.h"
#include "script_thread.h"
#include "py_prof.h"
#include "py_pickle.h"
#include "public/script.h"
#include "../sched/public/task.h"
#include "../sched/public/sched.h"
#include "../main.h"
#include "../event/public/event.h"
#include "../perf/public/perf.h"
#include "../game/public/game.h"
#include "../lib/public/compiler.h"
#include "../lib/public/khash.h"
#include "../lib/public/SDL_vec_rwops.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/hash64.h"
#include "../perf/public/mem.h"

#include <stdint.h>
#include <stdlib.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_TASK)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_TASK)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_TASK)


/* What of a task's C stack Python may use: a little less than the scheduler's
 * BIG_STACK_SZ, for what is on it before the task begins
 */
#define PYTASK_STACK_SZ (7 * 1024 * 1024 + 512 * 1024)
/* The kinds of task named when they become the frame's */
#define MAX_NAMED_CLASS_SWITCHES (128)
#define MAX(a, b)       ((a) > (b) ? (a) : (b))


#define CHK_TRUE(_pred, _label)         \
    do{                                 \
        if(!(_pred))                    \
            goto _label;                \
    }while(0)

struct pyrequest{
    PyObject *args;
    PyObject *kwargs;
    enum{
        PYREQ_WAIT,
        PYREQ_YIELD,
        PYREQ_SEND,
        PYREQ_RECEIVE,
        PYREQ_REPLY,
        PYREQ_AWAIT_EVENT,
        PYREQ_SLEEP,
        PYREQ_REGISTER,
        PYREQ_WHOIS,
        PYREQ_GIVE_WAY,
        PYREQ_COUNT
    }type;
};

typedef struct {
    PyObject_HEAD
    PyObject *runfunc;
    /* When restoring a saved task, it can get a new TID. So, from 
     * the client code point-of-view, the TID can change suddenly
     * at any point. Thus, don't expose it. It's an implementation 
     * detail. */
    uint32_t tid;
    enum{
        PYTASK_STATE_NOT_STARTED,
        PYTASK_STATE_RUNNING,
        PYTASK_STATE_FINISHED,
    }state;
    struct pyrequest req;
    /* Its part of the script thread's state: the frames, exceptions, stacks */
    struct py_stack *stack;
    /* The frames a load gave it, until it first runs */
    PyObject *loaded;
    /* The task's frames refer to it, so it is pickled again from within its
     * own pickle: the outermost makes the list of them, which all then name
     */
    PyObject *captured;
    int pickle_nesting;
    const char *regname;
    uint32_t sleep_elapsed;
    /* The game's clock when the sleep under way began, less what was slept of
     * it before the task was saved
     */
    uint32_t sleep_start;
    /* The tick the sleep under way ends in, or 0, and its place among the sleeps due then */
    uint64_t wake_tick;
    uint64_t sleep_order;
    /* When it made the request it is blocked on, and when it was first
     * scheduled, among every task's: a load runs the tasks in the first's
     * order, so they block again in the order they did, and the passes
     * over every task go in the second's
     */
    uint64_t block_seq;
    uint64_t create_seq;
    /* Kept for the scripts that ask for it: the interpreter needs a big one */
    bool small_stack;
    bool realtime;
    /* The engine's own task: it runs while the game is paused and is not saved */
    bool internal;
    /* A view task whose reads may be answered from what was polled: one that
     * only shows what it reads, as the windows do
     */
    bool poll;
    bool view;
    /* A task that only shows things: it runs with the frame's script work */
    bool ui;
    /* Whether 'ui' was given, rather than taken from the task that made it */
    bool ui_stated;
    /* It waits in send() for the reply only: its message was received */
    bool taken;
    /* A load made it send that message again, which the other's reply takes back */
    bool resent;
    /* Messages it had to take from the scheduler to get at one sent again */
    struct message{
        uint32_t  from;
        PyObject *message;
    }*early;
    size_t nearly;
    /* Its place among the tasks started or restored, which those that walk all of them keep to */
    uint64_t started;
}PyTaskObject;

struct started_task{
    uint64_t started;
    uint32_t tid;
};

KHASH_MAP_INIT_INT(task, PyTaskObject*)

typedef PyObject *(*ternaryfunc_t)(PyTaskObject*, PyObject*, PyObject*);
typedef PyObject *(*binaryfunc_t)(PyTaskObject*, PyObject*);
typedef PyObject *(*unaryfunc_t)(PyTaskObject*);

static void pytask_make_frame_class(PyTaskObject *self, int event);
static int compare_started(const void *a, const void *b);
static size_t pytask_started_order(struct started_task **out);
static PyTaskObject *pytask_lookup_started(struct started_task st);
static PyObject *PyTask_call(PyTaskObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyTask_getattro(PyTaskObject *self, PyObject *name);
static void      pytask_req_clear(PyTaskObject *task);

static PyObject *PyTask_new(PyTypeObject *type, PyObject *args, PyObject *kwds);
static int       PyTask_init(PyObject *self, PyObject *args, PyObject *kwds);
static void      PyTask_dealloc(PyTaskObject *self);

static PyObject *PyTask_pickle(PyTaskObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyTask_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyObject *PyTask_run(PyTaskObject *self);
static PyObject *PyTask_wait(PyTaskObject *self, PyObject *args);
static PyObject *PyTask_yield(PyTaskObject *self);
static PyObject *PyTask_send(PyTaskObject *self, PyObject *args);
static PyObject *PyTask_receive(PyTaskObject *self);
static PyObject *PyTask_reply(PyTaskObject *self, PyObject *args);
static PyObject *PyTask_await_event(PyTaskObject *self, PyObject *args);
static PyObject *PyTask_sleep(PyTaskObject *self, PyObject *args);
static PyObject *PyTask_register(PyTaskObject *self, PyObject *args);
static PyObject *PyTask_who_is(PyTaskObject *self, PyObject *args, PyObject *kwargs);

static PyObject *PyTask_get_completed(PyTaskObject *self, void *closure);
static PyObject *PyTask_get_ui(PyTaskObject *self, void *closure);
static int PyTask_set_ui(PyTaskObject *self, PyObject *value, void *closure);
static int       compare_block_seq(const void *a, const void *b);
static int       compare_create_seq(const void *a, const void *b);
static size_t    pytask_sorted(PyTaskObject ***out, int (*compare)(const void*, const void*));
static int       pytask_awaited_event(const PyTaskObject *task);
static bool      pytask_frame_bound(const PyTaskObject *task);
static bool      pytask_blocks(PyObject *func);
static bool      pytask_take_back(PyTaskObject *self, PyTaskObject *from);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static PyGetSetDef PyTask_getset[] = {
    {"completed",
    (getter)PyTask_get_completed, NULL,
    "Returns True if the task has ran to completion",
    NULL},
    {"ui",
    (getter)PyTask_get_ui, (setter)PyTask_set_ui,
    "Whether the task is the frame's, one that only shows things: it runs with the frame's script work. "
    "It may be set to True, from a point the simulation decides, and never cleared.",
    NULL},
    {NULL}  /* Sentinel */
};

static PyMethodDef PyTask_methods[] = {
    {"__pickle__", 
    (PyCFunction)(void*)PyTask_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine task object to bytes."},

    {"__unpickle__", 
    (PyCFunction)(void*)PyTask_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.Task instance from the bytes earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {"run", 
    (PyCFunction)(void*)PyTask_run, METH_NOARGS,
    "Start the task, invoking its' __run__ method in a fiber context."},

    {"wait", 
    (PyCFunction)(void*)PyTask_wait, METH_VARARGS,
    "Block until the completion of another pf.Task instance."},

    {"yield_", 
    (PyCFunction)(void*)PyTask_yield, METH_NOARGS,
    "Yield to the scheduler, allowing other tasks to run. The task may be suspended until "
    "the next frame. Yielding periodically is a means to make sure that long-running tasks "
    "don't exceed the frame's time budget."},

    {"send", 
    (PyCFunction)(void*)PyTask_send, METH_VARARGS,
    "Send a message to another pf.Task instance, becoming blocked until it replies."},

    {"receive", 
    (PyCFunction)(void*)PyTask_receive, METH_NOARGS,
    "Become blocked, waiting until a message is received from the specified task."},

    {"reply", 
    (PyCFunction)(void*)PyTask_reply, METH_VARARGS,
    "Respond to a sent message from another task, unblocking it."},

    {"await_event", 
    (PyCFunction)(void*)PyTask_await_event, METH_VARARGS,
    "Become blocked unitl a particular event takes place."},

    {"sleep", 
    (PyCFunction)(void*)PyTask_sleep, METH_VARARGS,
    "Become blocked for a period of time specified in milliseconds."},

    {"register", 
    (PyCFunction)(void*)PyTask_register, METH_VARARGS,
    "Register this task for a specific name."},

    {"who_is", 
    (PyCFunction)(void*)PyTask_who_is, METH_VARARGS | METH_KEYWORDS,
    "Look up a task for a specific name"},

    {NULL}  /* Sentinel */
};

PyTypeObject PyTask_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "pf.Task",
    .tp_basicsize = sizeof(PyTaskObject),
    .tp_dealloc = (destructor)PyTask_dealloc,
    .tp_call = (ternaryfunc)PyTask_call,
    .tp_getattro = (getattrofunc)PyTask_getattro,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
    .tp_doc = "Permafrost Engine runnable task.",
    .tp_methods = PyTask_methods,
    .tp_getset = PyTask_getset,
    .tp_init = PyTask_init,
    .tp_new = PyTask_new,
};

static khash_t(task) *s_tid_task_map;
static uint32_t       s_pause_tick;
static uint64_t       s_nstarted;
/* The work of the tasks' slices from the start, in calls and turns of loops,
 * and the interpreter's count of it when the running slice began
 */
static uint64_t       s_work;
static uint64_t       s_slice_start;
static PyTaskObject  *s_slice_task;
static uint64_t       s_block_seq;
static uint64_t       s_create_seq;
/* The running tasks a load made, run once the whole session is in */
static PyTaskObject **s_loaded;
static size_t         s_nloaded;
static size_t         s_loaded_cap;


/* An error left set by an earlier call would surface in the next Python code
 * run, wherever it happens to test for one (e.g. a %d of -1): report where it
 * was found and clear it. */
static void clear_stale_error(const char *where, PyObject *what)
{
    if(!PyErr_Occurred())
        return;
    PyObject *exc = PyErr_GetRaisedException();
    PyObject *vr = PyObject_Repr(exc);
    PyErr_Clear();
    PyObject *wr = what ? PyObject_Repr(what) : NULL;
    PyErr_Clear();
    const char *vstr = vr ? PyUnicode_AsUTF8(vr) : NULL;
    const char *wstr = wr ? PyUnicode_AsUTF8(wr) : NULL;
    fprintf(stderr, "[stale-exc] %s: %s left set before %s\n", where, vstr ? vstr : "?", wstr ? wstr : "?");
    Py_XDECREF(vr);
    Py_XDECREF(wr);
    Py_DECREF(exc);
    PyErr_Clear();
}

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static PyObject *pytask_call_method(void *func, PyTaskObject *self, PyObject *args, PyObject *kwargs)
{
    if(kwargs) {
        return ((ternaryfunc_t)func)(self, args, kwargs);
    }else if(args) {
        return ((binaryfunc_t)func)(self, args);
    }else{
        return ((unaryfunc_t)func)(self);
    }
}

/* The class and its module. Not the repr(), which a script may have written */
static PyObject *pytask_name(PyTaskObject *task)
{
    PyObject *module = PyType_GetModuleName(Py_TYPE(task));
    PyErr_Clear();
    PyObject *ret = (module && PyUnicode_Check(module))
        ? PyUnicode_FromFormat("%U.%s", module, Py_TYPE(task)->tp_name)
        : PyUnicode_FromString(Py_TYPE(task)->tp_name);
    Py_XDECREF(module);
    return ret;
}

static uint32_t pytask_schedule(PyTaskObject *task, const char *name, int prio, task_func_t code,
                                void *arg, struct future *result, int flags)
{
    char buff[256];
    pf_snprintf(buff, sizeof(buff), "%s", name);
    if(task->create_seq == 0) {
        task->create_seq = ++s_create_seq;
    }
    return Sched_Create(prio, code, arg, buff, result, flags);
}

static PyObject *pytask_resume_request(PyTaskObject *self)
{
    PyObject *args = self->req.args;
    PyObject *kwargs = self->req.kwargs;
    int reqtype = self->req.type;

    PyObject *ret = NULL;
    self->req = (struct pyrequest){0};

    switch(reqtype) {
    case PYREQ_WAIT:
        ret = pytask_call_method(PyTask_wait, self, args, kwargs);
        break;
    case PYREQ_YIELD:
        ret = pytask_call_method(PyTask_yield, self, args, kwargs);
        break;
    case PYREQ_SEND:
        ret = pytask_call_method(PyTask_send, self, args, kwargs);
        break;
    case PYREQ_RECEIVE:
        ret = pytask_call_method(PyTask_receive, self, args, kwargs);
        break;
    case PYREQ_REPLY:
        ret = pytask_call_method(PyTask_reply, self, args, kwargs);
        break;
    case PYREQ_AWAIT_EVENT:
        ret = pytask_call_method(PyTask_await_event, self, args, kwargs);
        break;
    case PYREQ_SLEEP:
        ret = pytask_call_method(PyTask_sleep, self, args, kwargs);
        break;
    case PYREQ_REGISTER:
        ret = pytask_call_method(PyTask_register, self, args, kwargs);
        break;
    case PYREQ_WHOIS:
        ret = pytask_call_method(PyTask_who_is, self, args, kwargs);
        break;
    case PYREQ_GIVE_WAY:
        ret = PyTask_yield(self);
        if(ret)
            Py_SETREF(ret, Py_NewRef(Py_True));
        break;
    }

    Py_XDECREF(args);
    Py_XDECREF(kwargs);
    return ret;
}

/* Counted at calls and backward jumps, so that it does not depend on how the
 * interpreter has specialised the code
 */
static uint64_t pytask_slice_work(void)
{
    return PyEval_GetWorkCount() - s_slice_start;
}

static void pytask_push_ctx(PyTaskObject *self)
{
    assert(!ST_OFF_SCRIPT());
    S_Stack_Enter(self->stack);
    s_slice_start = PyEval_GetWorkCount();
    s_slice_task = self;
    S_View_EnterTask(self->view, self->poll);
    if(PYPROF_ON()) {
        PyProf_WatchThreadState(PyThreadState_Get());
        PyProf_SliceBegin(self->view && Sched_InViewSlice() ? PYPROF_VIEW_TASK : PYPROF_TASK, 
            (PyObject*)self, NULL);
    }
}

static void pytask_pop_ctx(PyTaskObject *self)
{
    if(PYPROF_ON())
        PyProf_SliceEnd();
    s_work += pytask_slice_work();
    s_slice_task = NULL;
    S_Stack_Leave(self->stack);
    S_View_LeaveTask();
}

static PyObject *pytask_resume(PyTaskObject *self)
{
    if(self->regname) {
        Task_Register(self->regname);
    }

    /* One that is being ended was given the exception for it before it ran */
    PyObject *ending = PyErr_GetRaisedException();
    PyObject *loaded = self->loaded;
    self->loaded = NULL;
    int status = loaded ? S_Stack_Rebuild(self->stack, loaded) : -1;
    Py_XDECREF(loaded);
    if(status < 0) {
        Py_XDECREF(ending);
        if(!PyErr_Occurred())
            PyErr_SetString(PyExc_RuntimeError, "The task was saved without its frames");
        return NULL;
    }

    /* Or it was saved with it */
    if(ending || PyErr_Occurred()) {
        pytask_req_clear(self);
        if(ending)
            PyErr_SetRaisedException(ending);
        return S_Stack_Resume(self->stack, NULL);
    }

    PyObject *result = pytask_resume_request(self);
    if(!result && !PyErr_ExceptionMatches(PyExc_SystemExit)) {
        /* We've failed to resume the request. There are a couple of legitimate
         * cases when this can occur: when the task was send-blocked or reply-blocked
         * on another task that has subsequently finished running. Effectively this puts
         * the resumed task into a state where it can never be unblocked. Such a "hung"
         * task is definitely an example of sloppy scripting but, nonetheless, shouldn't
         * prevent us from resuming our session.
         */
        PyErr_Clear();
        S_Stack_Drop(self->stack);
        return NULL;
    }
    if(result)
        clear_stale_error("task-resume", (PyObject*)self);
    return S_Stack_Resume(self->stack, result);
}

static PyObject *pytask_launch(PyTaskObject *self)
{
    assert(self->state == PYTASK_STATE_NOT_STARTED);

    self->state = PYTASK_STATE_RUNNING;

    return PyObject_CallOneArg(self->runfunc, (PyObject*)self);
}

/* A task of the frame's, as one that shows something is, ends at a time the
 * frames decide: only the script code waiting on it hears of it, and the
 * simulation's queue does not
 */
static void pytask_notify_finished(PyObject *rval)
{
    if(S_Thread_Running() && (Sched_InFrameWork() || Sched_InViewSlice() || E_InFrameRecords())) {
        E_Global_NotifyScriptOnly(EVENT_SCRIPT_TASK_FINISHED, rval);
    }else{
        E_Global_Notify(EVENT_SCRIPT_TASK_FINISHED, rval, ES_SCRIPT);
    }
}

static struct result py_task(void *arg)
{
    PyTaskObject *self = (PyTaskObject*)arg;

    assert(!ST_OFF_SCRIPT());
    ASSERT_IN_CTX(self->tid);

    char *top = PF_FRAME_ADDRESS();
    S_Stack_SetBounds(self->stack, top - PYTASK_STACK_SZ, PYTASK_STACK_SZ);
    pytask_push_ctx(self);
    PyObject *ret = NULL;

    if(self->state == PYTASK_STATE_RUNNING) {
        ret = pytask_resume(self);
    }else{
        ret = pytask_launch(self);
    }

    if(ret) {
        pytask_notify_finished(Py_BuildValue("(OO)", (PyObject*)self, ret));
        Py_DECREF(ret);
    }else{
        PyObject *exc = PyErr_GetRaisedException();
        pytask_notify_finished(Py_BuildValue("(OO)", (PyObject*)self, exc ? (PyObject*)Py_TYPE(exc) : Py_None));
        PyErr_SetRaisedException(exc);
    }

    /* Allow catching of the task exceptions for easier debugging. SystemExit
     * is exempt: it is the engine's own kill signal for session teardown, and
     * routing it through the error path would pause the freshly loaded
     * session behind an error modal.
     */
    if(PyErr_Occurred()) {
        if(PyErr_ExceptionMatches(PyExc_SystemExit)) {
            PyErr_Clear();
        }else{
            PyObject *exc = PyErr_GetRaisedException();
            PyObject *tb = PyException_GetTraceback(exc);
            PyObject *exc_info = Py_BuildValue("OOOO", self, (PyObject*)Py_TYPE(exc), exc, tb ? tb : Py_None);
            Py_XDECREF(tb);
            E_Global_Notify(EVENT_SCRIPT_TASK_EXCEPTION, exc_info, ES_SCRIPT);
            PyErr_SetRaisedException(exc);
            S_ShowLastError();
        }
    }

    /* While on the task's stack, as freeing what it holds may run Python */
    Py_CLEAR(self->runfunc);
    pytask_pop_ctx(self);

    khiter_t k = kh_get(task, s_tid_task_map, self->tid);
    assert(k != kh_end(s_tid_task_map));
    kh_del(task, s_tid_task_map, k);

    self->state = PYTASK_STATE_FINISHED;
    /* A task that never took a name ends without waiting on the name
     * server, which runs at times the frames decide
     */
    bool registered = (self->regname != NULL);
    Py_DECREF(self);

    if(registered)
        Task_Unregister();
    return NULL_RESULT;
}

static void pytask_req_set(PyTaskObject *task, PyObject *args, PyObject *kwargs, int type)
{
    Py_XINCREF(args);
    Py_XINCREF(kwargs);
    task->req = (struct pyrequest){args, kwargs, type};
    task->block_seq = ++s_block_seq;
}

static void pytask_req_clear(PyTaskObject *task)
{
    struct pyrequest old = task->req;
    task->req = (struct pyrequest){0};
    Py_XDECREF(old.args);
    Py_XDECREF(old.kwargs);
}

static PyObject *PyTask_getattro(PyTaskObject *self, PyObject *name)
{
    if(PyUnicode_Check(name) && PyUnicode_CompareWithASCIIString(name, "__run__") == 0) {
        PyErr_SetString(PyExc_AttributeError, "The __run__ method of the task cannot be accessed directly. "
            "Invoke in in a fiber context with 'run'.");
        return NULL;
    }
    return PyObject_GenericGetAttr((PyObject*)self, name);
}

static PyObject *PyTask_call(PyTaskObject *self, PyObject *args, PyObject *kwargs)
{
    return PyObject_Call((PyObject*)self, args, kwargs);
}

static PyObject *PyTask_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    PyTaskObject *self = (PyTaskObject*)type->tp_alloc(type, 0);
    if(!self)
        goto fail_alloc;

    PyObject *runname = PyUnicode_InternFromString("__run__");
    if(!runname)
        goto fail_run;

    PyObject *func = _PyType_Lookup(type, runname); /* borrowed */
    Py_DECREF(runname);

    if(!func) {
        PyErr_SetString(PyExc_RuntimeError, "Task class must implement a __run__ method.");
        goto fail_run;
    }

    if(!PyFunction_Check(func)) {
        PyErr_SetString(PyExc_RuntimeError, "The task class's __run__ attribute must be a function.");
        goto fail_run;
    }

    self->stack = S_Stack_New();
    if(!self->stack)
        goto fail_run;

    if(kwds) {
        PyObject *smallstack = PyDict_GetItemString(kwds, "small_stack");
        self->small_stack = (smallstack && PyObject_IsTrue(smallstack));
        PyObject *realtime = PyDict_GetItemString(kwds, "realtime");
        self->realtime = (realtime && PyObject_IsTrue(realtime));
        PyObject *view = PyDict_GetItemString(kwds, "view");
        self->view = (view && PyObject_IsTrue(view));
        PyObject *internal = PyDict_GetItemString(kwds, "_internal");
        self->internal = (internal && PyObject_IsTrue(internal));
        PyObject *poll = PyDict_GetItemString(kwds, "_poll");
        self->poll = (poll && PyObject_IsTrue(poll));
        PyObject *ui = PyDict_GetItemString(kwds, "ui");
        self->ui = (ui && PyObject_IsTrue(ui));
        self->ui_stated = (ui != NULL);
    }else{
        self->small_stack = false;
        self->realtime = false;
        self->view = false;
        self->internal = false;
        self->poll = false;
        self->ui = false;
        self->ui_stated = false;
    }

    Py_INCREF(func);
    self->runfunc = func;
    self->state = PYTASK_STATE_NOT_STARTED;
    self->req = (struct pyrequest){0};
    self->regname = NULL;
    self->sleep_elapsed = 0;
    self->sleep_start = 0;
    return (PyObject*)self;

fail_run:
    Py_DECREF(self);
fail_alloc:
    assert(PyErr_Occurred());
    return NULL;
}

static int PyTask_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    return S_InitNext(&PyTask_type, self, args, kwds);
}

static void PyTask_dealloc(PyTaskObject *self)
{
    assert(self->state != PYTASK_STATE_RUNNING);

    Py_CLEAR(self->runfunc);
    Py_CLEAR(self->loaded);
    pytask_req_clear(self);

    for(size_t i = 0; i < self->nearly; i++)
        Py_DECREF(self->early[i].message);
    PF_FREE(self->early);
    PF_FREE(self->regname);
    S_Stack_Free(self->stack);
    self->stack = NULL;
    Py_TYPE(self)->tp_free((PyObject*)self);
}

static bool request_takes_args(int type)
{
    return type != PYREQ_YIELD && type != PYREQ_RECEIVE && type != PYREQ_GIVE_WAY;
}

static void *pytask_context(PyObject *capsule)
{
    if(!capsule || !PyCapsule_CheckExact(capsule)) {
        PyErr_SetString(PyExc_TypeError, "Expecting __ctx__ keyword argument with the capsule of a pickling context.");
        return NULL;
    }
    return PyCapsule_GetPointer(capsule, PyCapsule_GetName(capsule));
}

static PyObject *PyTask_pickle(PyTaskObject *self, PyObject *args, PyObject *kwargs)
{
    bool status;
    PyObject *ret = NULL;

    assert(self->state >= PYTASK_STATE_NOT_STARTED && self->state <= PYTASK_STATE_FINISHED);

    static char *kwlist[] = {"__ctx__", NULL};
    PyObject *capsule = NULL;

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "|O", kwlist, &capsule)) {
        assert(PyErr_Occurred());
        return NULL;
    }
    struct py_pickle_ctx *ctx = pytask_context(capsule);
    if(!ctx)
        return NULL;

    PyObject *state = PyLong_FromLong(self->state);
    CHK_TRUE(state, fail_pickle);
    status = ctx->pickle_obj(ctx->private_ctx, state, ctx->stream);
    ctx->deferred_free(ctx->private_ctx, state);
    CHK_TRUE(status, fail_pickle);

    if(self->state != PYTASK_STATE_RUNNING) {
        status = ctx->pickle_obj(ctx->private_ctx, Py_None, ctx->stream);
    }else{
        if(!self->req.args && request_takes_args(self->req.type)) {
            PyErr_Format(PyExc_RuntimeError, "%R cannot be saved while it is stopped in the middle of its slice", self);
            goto fail_pickle;
        }
        if(self->pickle_nesting++ == 0) {
            self->captured = self->loaded ? Py_NewRef(self->loaded) : PyList_New(0);
            if(self->captured && !self->loaded && S_Stack_Capture(self->stack, self->captured) < 0)
                Py_CLEAR(self->captured);
        }
        status = self->captured && ctx->pickle_obj(ctx->private_ctx, self->captured, ctx->stream);
        if(--self->pickle_nesting == 0 && self->captured) {
            ctx->deferred_free(ctx->private_ctx, self->captured);
            self->captured = NULL;
        }
    }
    CHK_TRUE(status, fail_pickle);

    PyObject *request = Py_BuildValue("OOi",
        self->req.args      ? self->req.args    : Py_None,
        self->req.kwargs    ? self->req.kwargs  : Py_None,
        self->req.type
    );
    CHK_TRUE(request, fail_pickle);
    status = ctx->pickle_obj(ctx->private_ctx, request, ctx->stream);
    ctx->deferred_free(ctx->private_ctx, request);
    CHK_TRUE(status, fail_pickle);

    PyObject *func = self->runfunc ? self->runfunc : Py_None;
    status = ctx->pickle_obj(ctx->private_ctx, func, ctx->stream);
    CHK_TRUE(status, fail_pickle);

    if(!self->regname) {
        status = ctx->pickle_obj(ctx->private_ctx, Py_None, ctx->stream);
    }else{
        PyObject *str = PyUnicode_FromString(self->regname);
        CHK_TRUE(str, fail_pickle);
        status = ctx->pickle_obj(ctx->private_ctx, str, ctx->stream);
        ctx->deferred_free(ctx->private_ctx, str);
    }
    CHK_TRUE(status, fail_pickle);

    uint32_t slept = (self->req.type == PYREQ_SLEEP) ? G_ClockTicks() - self->sleep_start
                                                     : self->sleep_elapsed;
    PyObject *sleep_elapsed = PyLong_FromLong(slept);
    status = ctx->pickle_obj(ctx->private_ctx, sleep_elapsed, ctx->stream);
    ctx->deferred_free(ctx->private_ctx, sleep_elapsed);
    CHK_TRUE(status, fail_pickle);

    /* The realtime, view and ui flags ride in the stack word's second to fourth
     * bits; beside it, the tick a sleep under way ends in and its place
     */
    uint64_t wake = (self->req.type == PYREQ_SLEEP) ? self->wake_tick : 0;
    uint32_t birth = (self->state == PYTASK_STATE_RUNNING) ? Sched_Birth(self->tid) : 0;
    /* Last its name, as the class it is made from is still empty while a load makes it */
    PyObject *name = pytask_name(self);
    CHK_TRUE(name, fail_pickle);
    PyObject *small_stack = Py_BuildValue("(iKKKKIN)", self->small_stack | (self->realtime << 1)
        | (self->view << 2) | (self->ui << 3) | (self->taken << 4), (unsigned long long)wake,
        (unsigned long long)self->sleep_order, (unsigned long long)self->block_seq,
        (unsigned long long)self->create_seq, (unsigned)birth, name);
    CHK_TRUE(small_stack, fail_pickle);
    CHK_TRUE(small_stack, fail_pickle);
    status = ctx->pickle_obj(ctx->private_ctx, small_stack, ctx->stream);
    ctx->deferred_free(ctx->private_ctx, small_stack);
    CHK_TRUE(status, fail_pickle);

    ret = PyBytes_FromString("");
fail_pickle:
    return ret;
}

static PyObject *PyTask_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    PyTaskObject *ret = NULL;
    static char *kwlist[] = {"str", "__ctx__", NULL};
    PyObject *str, *capsule = NULL;

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "S|O", kwlist, &str, &capsule)) {
        assert(PyErr_Occurred());
        return NULL;
    }
    struct py_unpickle_ctx *ctx = pytask_context(capsule);
    if(!ctx)
        return NULL;

    if(vec_size(ctx->stack) < 7) {
        PyErr_SetString(PyExc_RuntimeError, "Stack underflow");
        return NULL;
    }

    PyObject *small_stack = vec_pobj_pop(ctx->stack);
    PyObject *sleep_elapsed = vec_pobj_pop(ctx->stack);
    PyObject *regname = vec_pobj_pop(ctx->stack);
    PyObject *func = vec_pobj_pop(ctx->stack);
    PyObject *request = vec_pobj_pop(ctx->stack);
    PyObject *frames = vec_pobj_pop(ctx->stack);
    PyObject *state = vec_pobj_pop(ctx->stack);

    CHK_TRUE(small_stack && sleep_elapsed && regname && func && request && frames && state, fail_unpickle);
    CHK_TRUE(PyTuple_Check(small_stack), fail_unpickle);
    CHK_TRUE(PyLong_Check(sleep_elapsed), fail_unpickle);
    CHK_TRUE(regname == Py_None || PyUnicode_Check(regname), fail_unpickle);
    CHK_TRUE(PyFunction_Check(func) || func == Py_None, fail_unpickle);
    CHK_TRUE(PyLong_Check(state), fail_unpickle);

    const long lstate = PyLong_AsLong(state);
    const uint32_t slept = (uint32_t)PyLong_AsLong(sleep_elapsed);
    CHK_TRUE(!PyErr_Occurred(), fail_unpickle);
    CHK_TRUE(lstate >= PYTASK_STATE_NOT_STARTED && lstate <= PYTASK_STATE_FINISHED, fail_unpickle);
    CHK_TRUE(lstate != PYTASK_STATE_NOT_STARTED || func != Py_None, fail_unpickle);
    /* What is in the list is checked when the task goes on: it may still be filling */
    CHK_TRUE(lstate == PYTASK_STATE_RUNNING ? PyList_CheckExact(frames) : frames == Py_None, fail_unpickle);

    PyObject *reqargs;
    PyObject *reqkwargs;
    int reqtype;

    if(!PyTuple_Check(request) || !PyArg_ParseTuple(request, "OOi", &reqargs, &reqkwargs, &reqtype))
        goto fail_unpickle;

    if(reqargs == Py_None && reqkwargs != Py_None)
        goto fail_unpickle;

    if(reqtype < 0 || reqtype >= PYREQ_COUNT
    || (lstate == PYTASK_STATE_RUNNING && reqargs == Py_None && request_takes_args(reqtype)))
        goto fail_unpickle;

    if(!(reqargs == Py_None || PyTuple_Check(reqargs))
    || !(reqkwargs == Py_None || PyDict_Check(reqkwargs)))
        goto fail_unpickle;

    ret = (PyTaskObject*)((PyTypeObject*)cls)->tp_alloc((struct _typeobject*)cls, 0);
    CHK_TRUE(ret, fail_unpickle);

    if(regname == Py_None) {
        ret->regname = NULL;
    }else{
        const char *name = PyUnicode_AsUTF8(regname);
        ret->regname = name ? pf_strdup(name) : NULL;
    }

    ret->stack = S_Stack_New();
    if(!ret->stack || PyErr_Occurred()) {
        Py_CLEAR(ret);
        goto fail_unpickle;
    }
    ret->loaded = (frames == Py_None) ? NULL : Py_NewRef(frames);

    ret->req.args = (reqargs == Py_None) ? NULL : (Py_INCREF(reqargs), reqargs);
    ret->req.kwargs = (reqkwargs == Py_None) ? NULL : (Py_INCREF(reqkwargs), reqkwargs);
    ret->req.type = reqtype;

    ret->state = lstate;
    ret->runfunc = func == Py_None ? NULL : (Py_INCREF(func), func);
    ret->sleep_elapsed = slept;
    ret->sleep_start = G_ClockTicks() - ret->sleep_elapsed;
    int word = 0;
    unsigned long long wake = 0, order = 0, block = 0, created = 0;
    unsigned birth = 0;
    const char *name;
    if(!PyArg_ParseTuple(small_stack, "iKKKKIs", &word, &wake, &order, &block, &created, &birth, &name)) {
        ret->state = PYTASK_STATE_NOT_STARTED;
        Py_CLEAR(ret);
        goto fail_unpickle;
    }
    ret->small_stack = word & 0x1;
    ret->realtime = (word >> 1) & 0x1;
    ret->view = (word >> 2) & 0x1;
    ret->ui = (word >> 3) & 0x1;
    ret->taken = (word >> 4) & 0x1;
    ret->resent = ret->taken;
    ret->wake_tick = wake;
    ret->sleep_order = order;
    ret->block_seq = block;
    ret->create_seq = created;
    s_block_seq = MAX(s_block_seq, block);
    s_create_seq = MAX(s_create_seq, created);

    if(ret->state == PYTASK_STATE_RUNNING) {

        int flags = TASK_MAIN_THREAD_PINNED | TASK_SCRIPT | TASK_BIG_STACK;
        if(ret->realtime)
            flags |= TASK_REALTIME;
        if(ret->view)
            flags |= TASK_VIEW;
        if(ret->ui)
            flags |= TASK_FRAME;

        /* Room in the list of loaded tasks first, so that a task is never registered and then dropped */
        if(s_nloaded == s_loaded_cap) {
            size_t cap = s_loaded_cap ? s_loaded_cap * 2 : 64;
            PyTaskObject **loaded = PF_REALLOC(s_loaded, cap * sizeof(PyTaskObject*));
            if(!loaded) {
                PyErr_NoMemory();
                ret->state = PYTASK_STATE_NOT_STARTED;
                Py_CLEAR(ret);
                goto fail_unpickle;
            }
            s_loaded = loaded;
            s_loaded_cap = cap;
        }

        ret->tid = pytask_schedule(ret, name, 16, py_task, ret, NULL, flags);

        if(ret->tid == NULL_TID) {
            PyErr_SetString(PyExc_RuntimeError, "Unable to start fiber for task.");
            ret->state = PYTASK_STATE_NOT_STARTED;
            Py_CLEAR(ret);
            goto fail_unpickle;
        }
        Sched_SetBirth(ret->tid, birth);

        /* Retain a running task object until it finishes */
        Py_INCREF(ret);

        int status;
        khiter_t k = kh_put(task, s_tid_task_map, ret->tid, &status);
        assert(status != -1 && status != 0);
        kh_value(s_tid_task_map, k) = ret;
        ret->started = ++s_nstarted;
        s_loaded[s_nloaded++] = ret;
    }

fail_unpickle:
    if(!ret && !PyErr_Occurred()) {
        PyErr_SetString(PyExc_RuntimeError, "Could not unpickle pf.Task instance");
    }
    Py_XDECREF(small_stack);
    Py_XDECREF(sleep_elapsed);
    Py_XDECREF(regname);
    Py_XDECREF(func);
    Py_XDECREF(request);
    Py_XDECREF(frames);
    Py_XDECREF(state);

    if(!ret)
        return NULL;
    return Py_BuildValue("(Ni)", ret, 0);
}

static PyObject *PyTask_run(PyTaskObject *self)
{
    assert(!ST_OFF_SCRIPT());
    /* A task's first slice runs here and now. One that is not a view task
     * works on the world, so a view slice that starts it waits for the world.
     */
    if(!self->view && S_View_RequireWorld() < 0)
        return NULL;

    /* One the frame's task makes is the frame's too, unless it says otherwise */
    if(!self->ui_stated && !self->view && Sched_InFrameTask())
        self->ui = true;

    int flags = TASK_MAIN_THREAD_PINNED | TASK_SCRIPT | TASK_BIG_STACK;
    if(self->realtime)
        flags |= TASK_REALTIME;
    if(self->view)
        flags |= TASK_VIEW;
    if(self->ui)
        flags |= TASK_FRAME;
    if(self->internal)
        flags |= TASK_RUN_DURING_PAUSE;
    if(self->view && self->poll)
        flags |= TASK_VIEW_STALE_OK;

    PyObject *name = pytask_name(self);
    const char *str = name ? PyUnicode_AsUTF8(name) : NULL;
    if(!str)
        PyErr_Clear();
    self->tid = pytask_schedule(self, str ? str : Py_TYPE(self)->tp_name, 16, py_task, self, NULL, flags);
    Py_XDECREF(name);

    if(self->tid == NULL_TID) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to start fiber for task.");
        return NULL;
    }

    /* Retain a running task object until it finishes */
    Py_INCREF(self);

    int status;
    khiter_t k = kh_put(task, s_tid_task_map, self->tid, &status);
    assert(status != -1 && status != 0);
    kh_value(s_tid_task_map, k) = self;
    self->started = ++s_nstarted;

    Py_RETURN_NONE;
}

static PyObject *PyTask_wait(PyTaskObject *self, PyObject *args)
{
    assert(!ST_OFF_SCRIPT());

    if(self->state != PYTASK_STATE_RUNNING || Sched_ActiveTID() != self->tid) {
        PyErr_SetString(PyExc_RuntimeError, 
            "The 'wait' method can only be called from the context of the __run__ method.");
        return NULL;
    }

    PyObject *task;
    if(!PyArg_ParseTuple(args, "O", &task)
    || !PyObject_IsInstance(task, (PyObject*)&PyTask_type)) {
        PyErr_SetString(PyExc_TypeError, 
            "Expecting one argument: a pf.Task instance (task to wait on).");
        return NULL;
    }

    if(((PyTaskObject*)task)->state == PYTASK_STATE_FINISHED) {
        PyErr_SetString(PyExc_RuntimeError, 
            "Cannot wait on a task that's already finished.");
        return NULL;
    }

    pytask_req_set(self, args, NULL, PYREQ_WAIT);
    pytask_pop_ctx(self);

    PyObject *arg = NULL;
    int source;
    while((arg = Task_AwaitEvent(EVENT_SCRIPT_TASK_FINISHED, &source))) {
        if(PyTuple_Check(arg) && PyTuple_GET_SIZE(arg) == 2 && PyTuple_GET_ITEM(arg, 0) == task)
            break;
        /* Freeing it may run Python, which goes by the stack it is on */
        S_Stack_Enter(self->stack);
        Py_DECREF(arg);
        S_Stack_Leave(self->stack);
    }

    pytask_push_ctx(self);
    pytask_req_clear(self);

    if(PyErr_Occurred()) {
        Py_XDECREF(arg);
        return NULL;
    }
    if(!arg)
        Py_RETURN_NONE;

    PyObject *ret = PyTuple_GET_ITEM(arg, 1);
    Py_INCREF(ret);
    Py_DECREF(arg);
    return ret;
}

static PyObject *PyTask_yield(PyTaskObject *self)
{
    assert(!ST_OFF_SCRIPT());

    if(self->state != PYTASK_STATE_RUNNING || Sched_ActiveTID() != self->tid) {
        PyErr_SetString(PyExc_RuntimeError, 
            "The 'yield_' method can only be called from the context of the __run__ method.");
        return NULL;
    }

    pytask_req_set(self, NULL, NULL, PYREQ_YIELD);
    pytask_pop_ctx(self);

    Task_Yield();

    pytask_push_ctx(self);
    pytask_req_clear(self);

    if(PyErr_Occurred())
        return NULL;
    Py_RETURN_NONE;
}

static PyObject *PyTask_send(PyTaskObject *self, PyObject *args)
{
    assert(!ST_OFF_SCRIPT());

    if(self->state != PYTASK_STATE_RUNNING || Sched_ActiveTID() != self->tid) {
        PyErr_SetString(PyExc_RuntimeError, 
            "The 'send' method can only be called from the context of the __run__ method.");
        return NULL;
    }

    PyObject *recepient = NULL, *message = NULL;
    if(!PyArg_ParseTuple(args, "OO", &recepient, &message)
    || !PyObject_IsInstance(recepient, (PyObject*)&PyTask_type)) {
        PyErr_SetString(PyExc_TypeError, 
            "Expecting two arguments: a pf.Task instance (repecient) and a message object.");
        return NULL;
    }

    if(((PyTaskObject*)recepient)->state != PYTASK_STATE_RUNNING) {
        PyErr_SetString(PyExc_RuntimeError, "Can only send messages to a running task.");
        return NULL;
    }

    uint32_t recepient_tid = ((PyTaskObject*)recepient)->tid;
    PyObject *reply = NULL;
    Py_INCREF(message); /* retain the message object */

    pytask_req_set(self, args, NULL, PYREQ_SEND);
    pytask_pop_ctx(self);

    Task_Send(recepient_tid, &message, sizeof(message), &reply, sizeof(reply));

    pytask_push_ctx(self);
    pytask_req_clear(self);
    self->taken = self->resent = false;

    if(PyErr_Occurred())
        return NULL;

    return reply; /* steal the reply object reference */
}

static PyObject *PyTask_receive(PyTaskObject *self)
{
    assert(!ST_OFF_SCRIPT());

    if(self->state != PYTASK_STATE_RUNNING || Sched_ActiveTID() != self->tid) {
        PyErr_SetString(PyExc_RuntimeError, 
            "The 'receive' method can only be called from the context of the __run__ method.");
        return NULL;
    }

    uint32_t from_tid;
    PyObject *message;

    if(self->nearly > 0) {
        from_tid = self->early[0].from;
        message = self->early[0].message;
        memmove(&self->early[0], &self->early[1], --self->nearly * sizeof(self->early[0]));
    }else{
        pytask_req_set(self, NULL, NULL, PYREQ_RECEIVE);
        pytask_pop_ctx(self);

        Task_Receive(&from_tid, &message, sizeof(message));

        pytask_push_ctx(self);
        pytask_req_clear(self);

        if(PyErr_Occurred())
            return NULL;
    }

    khiter_t k = kh_get(task, s_tid_task_map, from_tid);
    assert(k != kh_end(s_tid_task_map));
    PyTaskObject *from = kh_value(s_tid_task_map, k);
    from->taken = true;

    PyObject *ret = PyTuple_New(2);
    if(!ret) {
        Py_DECREF(message);
        return NULL;
    }

    Py_INCREF(from);
    PyTuple_SetItem(ret, 0, (PyObject*)from);
    PyTuple_SetItem(ret, 1, message); /* steal message ref */
    return ret;
}

/* A task that waited for its reply at a save sends its message once more on the
 * load, as the scheduler gives replies to none but those whose message was taken
 */
static bool pytask_take_back(PyTaskObject *self, PyTaskObject *from)
{
    if(from->req.type != PYREQ_SEND || !from->req.args || PyTuple_GET_ITEM(from->req.args, 0) != (PyObject*)self)
        return true;

    while(from->resent) {
        uint32_t tid;
        PyObject *message;
        pytask_pop_ctx(self);
        Task_Receive(&tid, &message, sizeof(message));
        pytask_push_ctx(self);

        if(PyErr_Occurred())
            return false;
        if(tid == from->tid) {
            from->resent = false;
            Py_DECREF(message);
            break;
        }
        struct message *early = PF_REALLOC(self->early, (self->nearly + 1) * sizeof(*early));
        if(!early) {
            PyErr_NoMemory();
            return false;
        }
        self->early = early;
        self->early[self->nearly++] = (struct message){tid, message};
    }
    return true;
}

static PyObject *PyTask_reply(PyTaskObject *self, PyObject *args)
{
    assert(!ST_OFF_SCRIPT());

    if(self->state != PYTASK_STATE_RUNNING || Sched_ActiveTID() != self->tid) {
        PyErr_SetString(PyExc_RuntimeError, 
            "The 'reply' method can only be called from the context of the __run__ method.");
        return NULL;
    }

    PyObject *recepient, *response;
    if(!PyArg_ParseTuple(args, "OO", &recepient, &response)
    || !PyObject_IsInstance(recepient, (PyObject*)&PyTask_type)) {
        PyErr_SetString(PyExc_TypeError, 
            "Expecting two arguments: a pf.Task instance (repecient) and a message object.");
        return NULL;
    }

    if(((PyTaskObject*)recepient)->state != PYTASK_STATE_RUNNING) {
        PyErr_SetString(PyExc_RuntimeError, "Can only reply to a running task.");
        return NULL;
    }

    uint32_t recepient_tid = ((PyTaskObject*)recepient)->tid;
    if(((PyTaskObject*)recepient)->resent && !pytask_take_back(self, (PyTaskObject*)recepient))
        return NULL;
    Py_INCREF(response); /* retain response */

    pytask_req_set(self, args, NULL, PYREQ_REPLY);
    pytask_pop_ctx(self);

    Task_Reply(recepient_tid, &response, sizeof(response));

    pytask_push_ctx(self);
    pytask_req_clear(self);

    if(PyErr_Occurred())
        return NULL;

    Py_RETURN_NONE;
}

static int compare_started(const void *a, const void *b)
{
    const struct started_task *sa = a, *sb = b;
    return (sa->started > sb->started) - (sa->started < sb->started);
}

/* The running tasks in the order they were started; the caller frees the array */
static size_t pytask_started_order(struct started_task **out)
{
    size_t ntasks = 0;
    *out = PF_MALLOC((kh_size(s_tid_task_map) + 1) * sizeof(struct started_task));
    if(!*out)
        return 0;

    uint32_t tid;
    PyTaskObject *curr;
    kh_foreach(s_tid_task_map, tid, curr, {
        (*out)[ntasks++] = (struct started_task){curr->started, tid};
    });
    qsort(*out, ntasks, sizeof(struct started_task), compare_started);
    return ntasks;
}

/* The task still running under the entry's slot, or NULL if it has ended since */
static PyTaskObject *pytask_lookup_started(struct started_task st)
{
    khiter_t k = kh_get(task, s_tid_task_map, st.tid);
    if(k == kh_end(s_tid_task_map))
        return NULL;
    PyTaskObject *ret = kh_value(s_tid_task_map, k);
    return (ret->started == st.started) ? ret : NULL;
}

/* A task of the simulation awaiting an event of the frames becomes the
 * frame's for good, at a point its own code decides; each kind is named once
 */
static void pytask_make_frame_class(PyTaskObject *self, int event)
{
    static const char *s_named[MAX_NAMED_CLASS_SWITCHES];
    static int s_nnamed;

    self->ui = true;
    Sched_MakeFrameClass(self->tid);

    const char *name = Py_TYPE(self)->tp_name;
    for(int i = 0; i < s_nnamed; i++) {
        if(!strcmp(s_named[i], name))
            return;
    }
    if(s_nnamed < MAX_NAMED_CLASS_SWITCHES)
        s_named[s_nnamed++] = name;
    const char *evname = E_EngineEventString(event);
    printf("[det-class] %llu %s awaits %s (%d): the frame's task from now; declare ui=True or await the ticks\n",
        (unsigned long long)G_SimTick(), name, evname ? evname : "?", event);
}

static PyObject *PyTask_await_event(PyTaskObject *self, PyObject *args)
{
    assert(!ST_OFF_SCRIPT());

    if(self->state != PYTASK_STATE_RUNNING || Sched_ActiveTID() != self->tid) {
        PyErr_SetString(PyExc_RuntimeError, 
            "The 'await_event' method can only be called from the context of the __run__ method.");
        return NULL;
    }

    int event;
    if(!PyArg_ParseTuple(args, "i", &event)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one integer argument (event to wait on)");
        return NULL;
    }
    if(!self->ui && !self->view && E_IsFrameEvent(event))
        pytask_make_frame_class(self, event);

    pytask_req_set(self, args, NULL, PYREQ_AWAIT_EVENT);
    pytask_pop_ctx(self);

    int source;
    void *arg = Task_AwaitEvent(event, &source);

    pytask_push_ctx(self);
    pytask_req_clear(self);

    /* A pending exception in the thread state signals an abort injected by
     * S_Task_KillAll; propagate it instead of consuming the (NULL) event arg. */
    if(PyErr_Occurred())
        return NULL;

    if(source == ES_ENGINE) {
        return S_WrapEngineEventArg(event, (const struct script_event_arg*)arg);
    }else{
        return (PyObject*)arg; /* steal ref */
    }
}

static PyObject *PyTask_sleep(PyTaskObject *self, PyObject *args)
{
    assert(!ST_OFF_SCRIPT());

    if(self->state != PYTASK_STATE_RUNNING || Sched_ActiveTID() != self->tid) {
        PyErr_SetString(PyExc_RuntimeError, 
            "The 'sleep' method can only be called from the context of the __run__ method.");
        return NULL;
    }

    int ms;
    if(!PyArg_ParseTuple(args, "i", &ms)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one integer argument (number of milliseconds)");
        return NULL;
    }

    pytask_req_set(self, args, NULL, PYREQ_SLEEP);
    pytask_pop_ctx(self);

    /* A task saved asleep wakes on the tick it would have; one saved before
     * that was kept comes back owing what was left of its sleep
     */
    int left = ms - (int)self->sleep_elapsed;
    self->sleep_start = G_ClockTicks() - self->sleep_elapsed;
    if(!self->wake_tick) {
        self->wake_tick = Sched_ScriptWakeTick(left);
        self->sleep_order = Sched_ScriptSleepOrder();
    }
    Sched_ScriptSleepUntil(self->wake_tick, self->sleep_order);

    self->wake_tick = 0;
    self->sleep_elapsed = 0;
    pytask_push_ctx(self);
    pytask_req_clear(self);

    if(PyErr_Occurred())
        return NULL;

    Py_RETURN_NONE;
}

static PyObject *PyTask_register(PyTaskObject *self, PyObject *args)
{
    assert(!ST_OFF_SCRIPT());

    if(self->state != PYTASK_STATE_RUNNING || Sched_ActiveTID() != self->tid) {
        PyErr_SetString(PyExc_RuntimeError, 
            "The 'register' method can only be called from the context of the __run__ method.");
        return NULL;
    }

    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one string argument (the name to register under)");
        return NULL;
    }

    self->regname = pf_strdup(name);

    pytask_req_set(self, args, NULL, PYREQ_REGISTER);
    pytask_pop_ctx(self);

    Task_Register(name);

    pytask_push_ctx(self);
    pytask_req_clear(self);

    if(PyErr_Occurred())
        return NULL;

    Py_RETURN_NONE;
}

static PyObject *PyTask_who_is(PyTaskObject *self, PyObject *args, PyObject *kwargs)
{
    assert(!ST_OFF_SCRIPT());

    if(self->state != PYTASK_STATE_RUNNING || Sched_ActiveTID() != self->tid) {
        PyErr_SetString(PyExc_RuntimeError, 
            "The 'who_is' method can only be called from the context of the __run__ method.");
        return NULL;
    }

    static char *kwlist[] = {"name", "blocking", NULL};
    int blocking = true;
    const char *name;

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "s|i", kwlist, &name, &blocking)) {
        assert(PyErr_Occurred());
        return NULL;
    }

    pytask_req_set(self, args, kwargs, PYREQ_WHOIS);
    pytask_pop_ctx(self);

    uint32_t tid = Task_WhoIs(name, blocking);

    pytask_push_ctx(self);
    pytask_req_clear(self);

    if(PyErr_Occurred())
        return NULL;

    if(tid == NULL_TID) {
        Py_RETURN_NONE;
    }

    khiter_t k = kh_get(task, s_tid_task_map, tid);
    if(k == kh_end(s_tid_task_map)) {
        Py_RETURN_NONE;    
    }

    PyTaskObject *ret = kh_value(s_tid_task_map, k);
    Py_INCREF(ret);
    return (PyObject*)ret;
}

static PyObject *PyTask_get_ui(PyTaskObject *self, void *closure)
{
    if(self->ui) {
        Py_RETURN_TRUE;
    }else{
        Py_RETURN_FALSE;
    }
}

static int PyTask_set_ui(PyTaskObject *self, PyObject *value, void *closure)
{
    /* A save sets each attribute to the value it has, to see which can be written */
    if(value && !self->ui && !PyObject_IsTrue(value))
        return 0;
    if(!value || !PyObject_IsTrue(value)) {
        PyErr_SetString(PyExc_ValueError, "A task only ever becomes the frame's: 'ui' may be set to True, never cleared.");
        return -1;
    }
    if(self->ui)
        return 0;
    self->ui = true;
    self->ui_stated = true;
    if(self->tid != NULL_TID && self->state != PYTASK_STATE_FINISHED)
        Sched_MakeFrameClass(self->tid);
    return 0;
}

static PyObject *PyTask_get_completed(PyTaskObject *self, void *closure)
{
    if(self->state == PYTASK_STATE_FINISHED) {
        Py_RETURN_TRUE;
    }else{
        Py_RETURN_FALSE;
    }
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void S_Task_PyRegister(PyObject *module)
{
    if(S_ReadyType(&PyTask_type) < 0)
        return;
    Py_INCREF(&PyTask_type);
    PyModule_AddObject(module, "Task", (PyObject*)&PyTask_type);
}

bool S_Task_Init(void)
{
    s_tid_task_map = kh_init(task);
    if(!s_tid_task_map)
        return false;
    return S_Frame_Init(pytask_blocks);
}

void S_Task_Shutdown(void)
{
    S_Frame_Shutdown();
    kh_destroy(task, s_tid_task_map);
    s_tid_task_map = NULL;
    PF_FREE(s_loaded);
    s_loaded = NULL;
    s_nloaded = s_loaded_cap = 0;
}

static int compare_block_seq(const void *a, const void *b)
{
    const PyTaskObject *ta = *(PyTaskObject* const*)a, *tb = *(PyTaskObject* const*)b;
    uint64_t sa = ta->block_seq, sb = tb->block_seq;
    if(sa != sb)
        return (sa > sb) - (sa < sb);
    /* Tasks from saves made before the sequences were kept all have 0 */
    return (ta->started > tb->started) - (ta->started < tb->started);
}

static int compare_create_seq(const void *a, const void *b)
{
    const PyTaskObject *ta = *(PyTaskObject* const*)a, *tb = *(PyTaskObject* const*)b;
    uint64_t sa = ta->create_seq, sb = tb->create_seq;
    if(sa != sb)
        return (sa > sb) - (sa < sb);
    /* Tasks from saves made before the sequences were kept all have 0 */
    return (ta->started > tb->started) - (ta->started < tb->started);
}

/* Every task in the table, in the order 'compare' gives; the caller frees the list */
static size_t pytask_sorted(PyTaskObject ***out, int (*compare)(const void*, const void*))
{
    *out = PF_MALLOC(kh_size(s_tid_task_map) * sizeof(PyTaskObject*) + 1);
    if(!*out)
        return 0;
    size_t ret = 0;
    PyTaskObject *curr;
    kh_foreach(s_tid_task_map, (uint32_t){0}, curr, {
        (*out)[ret++] = curr;
    });
    qsort(*out, ret, sizeof(PyTaskObject*), compare);
    return ret;
}

void S_Task_RunLoaded(void)
{
    assert(!ST_OFF_SCRIPT());
    qsort(s_loaded, s_nloaded, sizeof(PyTaskObject*), compare_block_seq);
    size_t nloaded = s_nloaded;
    s_nloaded = 0;
    for(size_t i = 0; i < nloaded; i++) {
        bool success = Sched_RunSync(s_loaded[i]->tid);
        assert(success);
        (void)success;
    }
}

void S_Task_DropLoaded(void)
{
    s_nloaded = 0;
}

void S_Task_GetSeqs(uint64_t *out_block, uint64_t *out_create)
{
    *out_block = s_block_seq;
    *out_create = s_create_seq;
}

void S_Task_SetSeqs(uint64_t block, uint64_t create)
{
    s_block_seq = MAX(s_block_seq, block);
    s_create_seq = MAX(s_create_seq, create);
}

static int pytask_awaited_event(const PyTaskObject *task)
{
    PyObject *args = task->req.args;
    if(task->req.type != PYREQ_AWAIT_EVENT || !args || !PyTuple_Check(args)
    || PyTuple_GET_SIZE(args) == 0 || !PyLong_Check(PyTuple_GET_ITEM(args, 0)))
        return -1;
    int overflow;
    long ret = PyLong_AsLongAndOverflow(PyTuple_GET_ITEM(args, 0), &overflow);
    return (overflow || ret < 0 || ret > INT_MAX) ? -1 : (int)ret;
}

static bool pytask_frame_bound(const PyTaskObject *task)
{
    int event = pytask_awaited_event(task);
    return event >= 0 && !G_Det_EventChained(event);
}

/* A save can go on with a task that waits in one of these: the request it made is made again */
static bool pytask_blocks(PyObject *func)
{
    if(Py_IS_TYPE(func, &PyMethodDescr_Type))
        return PyDescr_TYPE(func) == &PyTask_type;
    if(!PyCFunction_Check(func))
        return false;
    PyObject *self = PyCFunction_GET_SELF(func);
    if(!self)
        return false;
    if(PyObject_TypeCheck(self, &PyTask_type))
        return true;
    if(!PyModule_Check(self))
        return false;
    const char *module = PyModule_GetName(self);
    const char *name = ((PyCFunctionObject*)func)->m_ml->ml_name;
    PyErr_Clear();
    return module && !strcmp(module, "pf") && !strcmp(name, "give_way");
}

uint64_t S_Task_DetHash(const char *dump)
{
    assert(!ST_OFF_SCRIPT());

    /* The frame's tasks, and those waiting on an event of the frames', run with
     * the frames, which differ from run to run, so only the others are hashed,
     * and the sequences by their order alone
     */
    PyTaskObject **tasks;
    size_t nall = pytask_sorted(&tasks, compare_block_seq);
    if(!tasks)
        return 0;
    size_t ntasks = 0;
    for(size_t i = 0; i < nall; i++) {
        if(!tasks[i]->internal && !tasks[i]->ui && !pytask_frame_bound(tasks[i])) {
            tasks[ntasks++] = tasks[i];
        }
    }
    uint64_t h = H64_SEED;
    for(size_t i = 0; i < ntasks; i++) {
        h = h64_mix_str(h, Py_TYPE(tasks[i])->tp_name);
        h = h64_mix(h, (uint32_t)tasks[i]->req.type);
        if(dump) {
            printf("%s blocked %zu %s req %d event %d\n", dump, i, Py_TYPE(tasks[i])->tp_name,
                tasks[i]->req.type, pytask_awaited_event(tasks[i]));
        }
    }
    qsort(tasks, ntasks, sizeof(PyTaskObject*), compare_create_seq);
    for(size_t i = 0; i < ntasks; i++) {
        PyTaskObject *curr = tasks[i];
        h = h64_mix_str(h, Py_TYPE(curr)->tp_name);
        h = h64_mix(h64_mix(h, (uint32_t)curr->state), (uint32_t)curr->req.type);
        h = h64_mix(h, curr->wake_tick);
        if(dump) {
            printf("%s task %zu %s state %d req %d wake %llu\n", dump, i, Py_TYPE(curr)->tp_name,
                (int)curr->state, curr->req.type, (unsigned long long)curr->wake_tick);
        }
    }
    PF_FREE(tasks);
    if(dump) {
        printf("%s tasks %zu\n", dump, ntasks);
    }
    return h64_final(h64_mix(h, ntasks));
}

/* Unwind every blocked task by injecting SystemExit into its thread state and
 * reactivating it via the scheduler. The Python frame propagates the exception,
 * __run__ exits, and the task removes itself from s_tid_task_map. */
struct fwd_S_Task_KillAll{
    int unused;
};

static void fwd_S_Task_KillAll_thunk(void *arg)
{
    struct fwd_S_Task_KillAll *a = arg;
    S_Task_KillAll();
}

void S_Task_KillAll(void)
{
    if(ST_OFF_SCRIPT()) {
        struct fwd_S_Task_KillAll call = {0};
        S_Thread_Call(fwd_S_Task_KillAll_thunk, &call);
        return;
    }
    assert(!ST_OFF_SCRIPT());
    if(!s_tid_task_map)
        return;

    int safety = 16;
    while(kh_size(s_tid_task_map) > 0 && safety-- > 0) {

        PyTaskObject **tasks;
        size_t ntasks = pytask_sorted(&tasks, compare_create_seq);
        if(!tasks)
            return;
        uint32_t *tids = PF_MALLOC(ntasks * sizeof(uint32_t) + 1);
        if(!tids) {
            PF_FREE(tasks);
            return;
        }

        size_t ntids = 0;
        for(size_t i = 0; i < ntasks; i++) {
            PyTaskObject *curr = tasks[i];
            if(curr->state == PYTASK_STATE_RUNNING) {
                S_Stack_SetRaised(curr->stack, PyObject_CallNoArgs(PyExc_SystemExit));
                tids[ntids++] = curr->tid;
            }
        }
        PF_FREE(tasks);

        if(ntids == 0) {
            PF_FREE(tids);
            break;
        }

        size_t naborted = 0;
        for(size_t i = 0; i < ntids; i++) {
            if(Sched_AbortScriptBlocked(tids[i]))
                naborted++;
        }
        PF_FREE(tids);

        if(naborted == 0)
            break;
        S_Task_Flush();
    }
}

void S_Task_Clear(void)
{
    PyTaskObject *curr;
    kh_foreach(s_tid_task_map, (uint32_t){0}, curr, {
        Py_DECREF(curr);
    });
    kh_clear(task, s_tid_task_map);
}

PyObject *S_Task_GetAll(void)
{
    struct started_task *order;
    size_t nstarted = pytask_started_order(&order);

    size_t ntasks = 0;
    for(size_t i = 0; i < nstarted; i++) {
        if(!pytask_lookup_started(order[i])->internal)
            ntasks++;
    }

    PyObject *ret = PyTuple_New(ntasks);
    if(!ret) {
        PF_FREE(order);
        return NULL;
    }

    size_t nset = 0;
    for(size_t i = 0; i < nstarted; i++) {
        PyTaskObject *curr = pytask_lookup_started(order[i]);
        if(curr->internal)
            continue;
        Py_INCREF(curr);
        PyTuple_SetItem(ret, nset++, (PyObject*)curr);
    }
    PF_FREE(order);

    assert(nset == PyTuple_GET_SIZE(ret));
    return ret;
}

bool S_Task_Ending(void)
{
    assert(!ST_OFF_SCRIPT());
    return PyErr_Occurred() != NULL;
}

uint64_t S_Task_Work(void)
{
    return s_work;
}

uint64_t S_Task_SliceWork(void)
{
    if(!s_slice_task || Sched_ActiveTID() != s_slice_task->tid)
        return 0;
    return pytask_slice_work();
}

bool S_Task_GiveWay(uint64_t bound)
{
    PyTaskObject *self = s_slice_task;
    if(ST_OFF_SCRIPT() || !self || Sched_ActiveTID() != self->tid || self->state != PYTASK_STATE_RUNNING)
        return false;
    if(pytask_slice_work() < bound)
        return false;

    pytask_req_set(self, NULL, NULL, PYREQ_GIVE_WAY);
    pytask_pop_ctx(self);
    Task_Yield();
    pytask_push_ctx(self);
    pytask_req_clear(self);
    return true;
}

void S_Task_YieldSlice(void)
{
    khiter_t k = kh_get(task, s_tid_task_map, Sched_ActiveTID());
    if(k == kh_end(s_tid_task_map))
        return;
    PyTaskObject *self = kh_value(s_tid_task_map, k);

    pytask_pop_ctx(self);
    Task_Yield();
    pytask_push_ctx(self);
}

void S_Task_ViewPark(void)
{
    khiter_t k = kh_get(task, s_tid_task_map, Sched_ActiveTID());
    assert(k != kh_end(s_tid_task_map));
    PyTaskObject *self = kh_value(s_tid_task_map, k);

    pytask_pop_ctx(self);
    Sched_ViewPark();
    pytask_push_ctx(self);
}

void S_Task_MaybeExit(void)
{
    if(!s_tid_task_map)
        return;
    uint32_t tid = Sched_ActiveTID();
    khiter_t k = kh_get(task, s_tid_task_map, tid);
    if(k == kh_end(s_tid_task_map))
        return;
    PyTaskObject *self = kh_value(s_tid_task_map, k);
    pytask_req_set(self, NULL, NULL, PYREQ_YIELD);
    pytask_pop_ctx(self);
}

void S_Task_MaybeEnter(void)
{
    if(!s_tid_task_map)
        return;
    uint32_t tid = Sched_ActiveTID();
    khiter_t k= kh_get(task, s_tid_task_map, tid);
    if(k == kh_end(s_tid_task_map))
        return;
    PyTaskObject *self = kh_value(s_tid_task_map, k);
    pytask_push_ctx(self);
    pytask_req_clear(self);
}

void S_Task_Flush(void)
{
    int nran = 0;

    /* In the order they were started, as the slots they hold are not */
    do{
        nran = 0;
        struct started_task *order;
        size_t ntasks = pytask_started_order(&order);
        for(size_t i = 0; i < ntasks; i++) {
            PyTaskObject *curr = pytask_lookup_started(order[i]);
            if(curr && curr->state != PYTASK_STATE_FINISHED && Sched_IsReady(curr->tid)) {
                Sched_RunSync(curr->tid);
                nran++;
            }
        }
        PF_FREE(order);
    }while(nran > 0);
}

