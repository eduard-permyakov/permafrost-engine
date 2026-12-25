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


#define MEM_FILE_SYS MEM_SYS_SCRIPT
#define MEM_FILE_SUB MEM_SUB_SCRIPT_TASK

#define Py_BUILD_CORE
#include <Python.h> /* Must be first */

/* The interpreter's tables of its instructions: some are hidden in its library,
 * and the others must not clash with it
 */
#define _PyOpcode_num_popped        pyframe_num_popped
#define _PyOpcode_num_pushed        pyframe_num_pushed
#define _PyOpcode_opcode_metadata   pyframe_opcode_metadata
#define _PyOpcode_macro_expansion   pyframe_macro_expansion
#define _PyOpcode_OpName            pyframe_OpName
#define _PyOpcode_Caches            pyframe_Caches
#define _PyOpcode_Deopt             pyframe_Deopt
#define _PyOpcode_PseudoTargets     pyframe_PseudoTargets
#define NEED_OPCODE_METADATA
#include <internal/pycore_opcode_metadata.h>
#undef NEED_OPCODE_METADATA

#include <opcode.h>
#include <internal/pycore_ceval.h>
#include <internal/pycore_code.h>
#include <internal/pycore_critical_section.h>
#include <internal/pycore_frame.h>
#include <internal/pycore_function.h>
#include <internal/pycore_genobject.h>
#include <internal/pycore_interpframe.h>
#include <internal/pycore_object.h>
#include <internal/pycore_opcode_utils.h>
#include <internal/pycore_pystate.h>
#include <internal/pycore_stackref.h>
#include <internal/pycore_tstate.h>
#include <internal/pycore_typeobject.h>

#include "py_frame.h"
#include "../perf/public/mem.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_TASK)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_TASK)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_TASK)

#define CHK_TRUE(_pred, _label)         \
    do{                                 \
        if(!(_pred))                    \
            goto _label;                \
    }while(0)

#define SWAP_FIELD(_a, _b)              \
    do{                                 \
        char _tmp[sizeof(_a)];          \
        _Static_assert(sizeof(_a) == sizeof(_b), "fields of one type"); \
        memcpy(_tmp, &(_a), sizeof(_a)); \
        memcpy(&(_a), &(_b), sizeof(_a)); \
        memcpy(&(_b), _tmp, sizeof(_a)); \
    }while(0)

/* How a saved slot is marked */
#define SLOT_OBJ            'O'
#define SLOT_NULL           'N'
#define SLOT_INT            'I'
/* What a slot of the evaluation stack may hold at an instruction */
#define MAY_OBJ             (1 << 0)
#define MAY_NULL            (1 << 1)
#define MAY_INT             (1 << 2)
/* An object that is an iterator, by the slot after it; an exception, or None */
#define IS_ITER             (1 << 3)
#define IS_EXC              (1 << 4)
/* A container that instructions fill without a look at its type */
#define IS_LIST             (1 << 5)
#define IS_SET              (1 << 6)
#define IS_DICT             (1 << 7)
#define IS_TUPLE            (1 << 8)
#define IS_SURE             (~(MAY_OBJ | MAY_NULL | MAY_INT))

#define MAX_UNWRAP          (16)

/* How a waiting frame takes the result of the one it called */
enum wait{
    WAIT_VALUE,         /* as it is */
    WAIT_NONE,          /* the call gives None, whatever was returned */
    WAIT_DISCARD,       /* a statement, which takes nothing */
    WAIT_SELF,          /* a constructor: the new object, held in 'aux' */
    WAIT_LOOP,          /* a for loop: the next item, or its end */
    WAIT_SEND,          /* yield from and await */
    WAIT_NEXT,          /* next(), send(): 'aux' may hold (default,) */
    WAIT_ATTR,          /* an attribute: 'aux' may hold (object, name), for __getattr__ */
    WAIT_ATTR_DEFAULT,  /* getattr() with a default: 'aux' holds (default,) */
    WAIT_STR,           /* str(), repr() and iter(): 'aux' holds (object,), for the message */
    WAIT_REPR,
    WAIT_ITER,
    WAIT_LEN,
    WAIT_COUNT
};

enum entry_field{
    ENTRY_CODE,
    ENTRY_GEN,
    ENTRY_FUNC,
    ENTRY_LOCALS,
    ENTRY_LASTI,
    ENTRY_VALUES,
    ENTRY_KINDS,
    ENTRY_FRAME_OBJ,
    ENTRY_EXC,
    ENTRY_WAIT,
    ENTRY_AUX,
    ENTRY_COUNT
};

enum frame_field{
    FRAME_FUNC,
    FRAME_LOCALS,
    FRAME_LASTI,
    FRAME_VALUES,
    FRAME_KINDS,
    FRAME_BACK,
    FRAME_TRACE,
    FRAME_LINENO,
    FRAME_FLAGS,
    FRAME_EXTRA,
    FRAME_CACHE,
    FRAME_OVERWRITTEN,
    FRAME_COUNT
};

enum gen_field{
    GEN_STATE,
    GEN_NAME,
    GEN_QUALNAME,
    GEN_FUNC,
    GEN_LOCALS,
    GEN_LASTI,
    GEN_VALUES,
    GEN_KINDS,
    GEN_EXC,
    GEN_ORIGIN,
    GEN_FLAGS,
    GEN_FRAME_OBJ,
    GEN_COUNT
};

/* The items of a captured stack before its frames */
enum stack_item{
    STACK_EXC,
    STACK_RAISED,
    STACK_CONTEXT,
    STACK_DICT,
    STACK_FIRST_FRAME
};

/* A code object's instructions, unspecialised, with the evaluation stack each finds */
struct walk{
    PyCodeObject *code;
    PyObject     *bytes;
    int           ncodes;
    int           width;
    uint8_t      *ops;      /* CACHE for what is no instruction */
    int          *args;
    int          *depths;   /* -1 where it is never reached */
    uint16_t     *slots;    /* 'width' for each instruction */
    int          *work;
    int           nwork;
    bool         *queued;
};

/* A rebuilt frame that waits for the one inside it to end */
struct waiting{
    enum wait  wait;
    PyObject  *aux;
    PyObject  *gen;
    int        op, arg;
    int        lasti, next;
};

struct py_stack{
    /* Fields of PyThreadState */
    int                          depth;     /* Python calls under way: the limit less what remains */
    int                          recursion_headroom;
    int                          tracing;
    int                          what_event;
    struct _PyInterpreterFrame  *current_frame;
    PyObject                    *current_exception;
    _PyErr_StackItem            *exc_info;
    _PyErr_StackItem             exc_state;
    PyObject                    *dict;
    PyObject                    *delete_later;
    uintptr_t                    critical_section;
    PyObject                    *context;
    _PyStackChunk               *datastack_chunk;
    PyObject                   **datastack_top;
    PyObject                   **datastack_limit;
    _PyStackChunk               *datastack_cached_chunk;
    /* Fields of _PyThreadStateImpl */
    uintptr_t                    c_stack_top;
    uintptr_t                    c_stack_soft_limit;
    uintptr_t                    c_stack_hard_limit;
    PyObject                    *asyncio_running_loop;
    PyObject                    *asyncio_running_task;
    PyObject                    *lazy_imports;
#ifdef Py_GIL_DISABLED
    struct _PyCStackRef         *c_stack_refs;
#endif

    void                        *base;
    size_t                       size;
    bool                         bounded;
    bool                         running;
    struct waiting              *waits;
    size_t                       nwaits;
    struct py_stack             *prev, *next;
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

/* In the order they were made. One that runs holds what it displaced, so each
 * stack but the running one is always found here
 */
static struct py_stack *s_first;
static struct py_stack *s_last;
static bool           (*s_blocks)(PyObject *func);

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static PyObject *or_none(PyObject *obj)
{
    return obj ? obj : Py_None;
}

static PyObject *new_or_null(PyObject *obj)
{
    return (obj == Py_None) ? NULL : Py_NewRef(obj);
}

static bool corrupt(const char *what)
{
    PyErr_Format(PyExc_ValueError, "corrupt frame: %s", what);
    return false;
}

static void walk_free(struct walk *w)
{
    Py_CLEAR(w->bytes);
    PF_FREE(w->ops);
    PF_FREE(w->args);
    PF_FREE(w->depths);
    PF_FREE(w->slots);
    PF_FREE(w->work);
    PF_FREE(w->queued);
    memset(w, 0, sizeof(*w));
}

static int walk_next(const struct walk *w, int idx)
{
    return idx + 1 + _PyOpcode_Caches[w->ops[idx]];
}

/* Where the instruction may jump to, or -1 */
static int walk_target(const struct walk *w, int idx)
{
    switch(w->ops[idx]) {
    case FOR_ITER:
    case SEND:
    case JUMP_FORWARD:
    case POP_JUMP_IF_FALSE:
    case POP_JUMP_IF_TRUE:
    case POP_JUMP_IF_NONE:
    case POP_JUMP_IF_NOT_NONE:
        return walk_next(w, idx) + w->args[idx];
    case JUMP_BACKWARD:
    case JUMP_BACKWARD_NO_INTERRUPT:
        return walk_next(w, idx) - w->args[idx];
    default:
        return -1;
    }
}

static bool walk_ends(int op)
{
    return op == RETURN_VALUE || op == RAISE_VARARGS || op == RERAISE || op == JUMP_FORWARD
        || op == JUMP_BACKWARD || op == JUMP_BACKWARD_NO_INTERRUPT || op == INTERPRETER_EXIT;
}

/* Adds what a way of reaching 'idx' brings to what is known of it */
static bool walk_reach(struct walk *w, int idx, const uint16_t *slots, int depth)
{
    if(idx < 0 || idx >= w->ncodes || depth < 0 || depth > w->width)
        return corrupt("the code leaves its bounds");
    bool changed = false;
    uint16_t *mine = w->slots + (size_t)idx * w->width;
    if(w->depths[idx] < 0) {
        w->depths[idx] = depth;
        memcpy(mine, slots, depth * sizeof(*mine));
        changed = true;
    }else if(w->depths[idx] != depth) {
        return corrupt("the code's stack is not of one depth");
    }else{
        for(int i = 0; i < depth; i++) {
            /* What may hold holds on either way, what is sure on both */
            uint16_t both = ((mine[i] | slots[i]) & ~IS_SURE) | (mine[i] & slots[i] & IS_SURE);
            changed |= (both != mine[i]);
            mine[i] = both;
        }
    }
    if(changed && !w->queued[idx]) {
        w->queued[idx] = true;
        w->work[w->nwork++] = idx;
    }
    return true;
}

static int table_varint(const uint8_t **p, const uint8_t *end)
{
    int val = 0;
    while(*p < end) {
        uint8_t b = *(*p)++;
        val = (val << 6) | (b & 63);
        if(!(b & 64))
            break;
    }
    return val;
}

/* The handler of an exception raised at 'idx', if there is one */
static bool code_handler(PyCodeObject *code, int idx, int *target, int *depth, int *lasti)
{
    const uint8_t *p = (const uint8_t*)PyBytes_AS_STRING(code->co_exceptiontable);
    const uint8_t *end = p + PyBytes_GET_SIZE(code->co_exceptiontable);
    while(p < end) {
        int start = table_varint(&p, end);
        int size = table_varint(&p, end);
        int handler = table_varint(&p, end);
        int packed = table_varint(&p, end);
        if(start > idx)
            return false;
        if(idx < start + size) {
            *target = handler;
            *depth = packed >> 1;
            *lasti = packed & 1;
            return true;
        }
    }
    return false;
}

/* The stack an instruction leaves behind it, in place */
static int walk_effect(PyCodeObject *code, int op, int arg, uint16_t *s, int depth)
{
    const int npop = _PyOpcode_num_popped(op, arg);
    const int npush = _PyOpcode_num_pushed(op, arg);
    if(npop < 0 || npush < 0 || depth < npop)
        return -1;
    const int base = depth - npop;
    const int after = base + npush;

    switch(op) {
    case SWAP: {
        uint16_t tmp = s[depth - 1];
        s[depth - 1] = s[base];
        s[base] = tmp;
        return after;
    }
    case COPY:
        s[depth] = s[base];
        return after;
    /* Those that leave alone what they reach past */
    case LIST_APPEND:
    case LIST_EXTEND:
    case SET_ADD:
    case SET_UPDATE:
    case MAP_ADD:
    case DICT_UPDATE:
    case DICT_MERGE:
    case RERAISE:
        return after;
    case CHECK_EXC_MATCH:
        s[after - 1] = MAY_OBJ;
        return after;
    case WITH_EXCEPT_START:
    case GET_LEN:
    case IMPORT_FROM:
    case MATCH_KEYS:
    case MATCH_MAPPING:
    case MATCH_SEQUENCE:
    case FOR_ITER:
    case SEND:
        s[after - 1] = MAY_OBJ;
        return after;
    case PUSH_EXC_INFO:
        s[base] = MAY_OBJ | IS_EXC;
        s[base + 1] = MAY_OBJ | IS_EXC;
        return after;
    case CLEANUP_THROW:
        s[base] = MAY_OBJ;
        s[base + 2] = MAY_OBJ;
        return after;
    }

    for(int i = base; i < after; i++)
        s[i] = MAY_OBJ;

    switch(op) {
    case PUSH_NULL:
        s[after - 1] = MAY_NULL;
        break;
    case BUILD_LIST:
        s[after - 1] |= IS_LIST;
        break;
    case BUILD_SET:
        s[after - 1] |= IS_SET;
        break;
    case BUILD_MAP:
        s[after - 1] |= IS_DICT;
        break;
    case BUILD_TUPLE:
        s[after - 1] |= IS_TUPLE;
        break;
    case LOAD_CONST:
        if(arg < PyTuple_GET_SIZE(code->co_consts) && PyTuple_CheckExact(PyTuple_GET_ITEM(code->co_consts, arg)))
            s[after - 1] |= IS_TUPLE;
        break;
    case LOAD_GLOBAL:
        if(arg & 1)
            s[after - 1] = MAY_NULL;
        break;
    case LOAD_ATTR:
    case LOAD_SUPER_ATTR:
        if(arg & 1)
            s[after - 1] = MAY_OBJ | MAY_NULL;
        break;
    case LOAD_SPECIAL:
        s[after - 1] = MAY_OBJ | MAY_NULL;
        break;
    case LOAD_FAST_AND_CLEAR:
        s[after - 1] = MAY_OBJ | MAY_NULL;
        break;
    case GET_AWAITABLE:
    case GET_ANEXT:
        s[after - 1] = MAY_OBJ | IS_ITER;
        break;
    case GET_ITER:
        s[after - 2] = MAY_OBJ | IS_ITER;
        s[after - 1] = MAY_NULL | MAY_INT;
        break;
    }
    return after;
}

/* Follows every way through the code. It is that of a script or of a save, so
 * nothing about it is assumed
 */
static bool walk_code(struct walk *w, PyCodeObject *code)
{
    memset(w, 0, sizeof(*w));
    w->code = code;
    w->bytes = PyCode_GetCode(code);
    CHK_TRUE(w->bytes, fail);

    const _Py_CODEUNIT *units = (const _Py_CODEUNIT*)PyBytes_AS_STRING(w->bytes);
    w->ncodes = PyBytes_GET_SIZE(w->bytes) / sizeof(_Py_CODEUNIT);
    w->width = code->co_stacksize + 1;
    w->ops = PF_CALLOC(w->ncodes + 1, sizeof(uint8_t));
    w->args = PF_CALLOC(w->ncodes + 1, sizeof(int));
    w->depths = PF_MALLOC((w->ncodes + 1) * sizeof(int));
    w->slots = PF_CALLOC(w->ncodes + 1, w->width * sizeof(uint16_t));
    w->work = PF_MALLOC((w->ncodes + 1) * sizeof(int));
    w->queued = PF_CALLOC(w->ncodes + 1, sizeof(bool));
    uint16_t *slots = PF_CALLOC(w->width + UINT8_MAX + 2, sizeof(uint16_t));
    if(!w->ops || !w->args || !w->depths || !w->slots || !w->work || !w->queued || !slots) {
        PyErr_NoMemory();
        goto fail_walk;
    }

    int prefix = 0;
    for(int i = 0; i < w->ncodes; i++) {
        w->depths[i] = -1;
        w->ops[i] = units[i].op.code;
        w->args[i] = prefix | units[i].op.arg;
        prefix = (w->ops[i] == EXTENDED_ARG) ? (int)((unsigned)w->args[i] << 8) : 0;
        int skip = _PyOpcode_Caches[w->ops[i]];
        while(skip-- > 0 && i + 1 < w->ncodes)
            w->depths[++i] = -1;
    }

    CHK_TRUE(walk_reach(w, 0, slots, 0), fail_walk);
    while(w->nwork > 0) {
        const int idx = w->work[--w->nwork];
        w->queued[idx] = false;
        const int op = w->ops[idx], arg = w->args[idx];
        const uint16_t *before = w->slots + (size_t)idx * w->width;

        int handler, level, lasti;
        if(code_handler(code, idx, &handler, &level, &lasti)) {
            if(level + lasti + 1 > w->width) {
                corrupt("an exception handler is above the stack");
                goto fail_walk;
            }
            /* The compiler leaves some that cannot raise under a handler that
             * wants more of the stack than they have
             */
            if(level <= w->depths[idx]) {
                memcpy(slots, before, level * sizeof(*slots));
                if(lasti)
                    slots[level] = MAY_INT;
                slots[level + lasti] = MAY_OBJ | IS_EXC;
                CHK_TRUE(walk_reach(w, handler, slots, level + lasti + 1), fail_walk);
                before = w->slots + (size_t)idx * w->width;
            }
        }

        const int depth = w->depths[idx];
        if(depth < _PyOpcode_num_popped(op, arg)
        || depth - _PyOpcode_num_popped(op, arg) + _PyOpcode_num_pushed(op, arg) > w->width) {
            corrupt("an instruction leaves the stack");
            goto fail_walk;
        }
        memcpy(slots, before, depth * sizeof(*slots));
        const int after = walk_effect(code, op, arg, slots, depth);
        if(after < 0) {
            corrupt("an instruction is not known");
            goto fail_walk;
        }
        const int target = walk_target(w, idx);
        if(target != -1)
            CHK_TRUE(walk_reach(w, target, slots, after), fail_walk);
        if(!walk_ends(op))
            CHK_TRUE(walk_reach(w, walk_next(w, idx), slots, after), fail_walk);
    }
    PF_FREE(slots);
    return true;

fail_walk:
    PF_FREE(slots);
fail:
    walk_free(w);
    return false;
}

/* How much of the stack an instruction that waits on a call leaves to be found
 * by the next, or -1 for one that cannot be gone on with
 */
static int kept_depth(const struct walk *w, int idx)
{
    const int depth = w->depths[idx];
    switch(w->ops[idx]) {
    case CALL:
    case CALL_KW:
    case CALL_FUNCTION_EX:
    case LOAD_ATTR:
    case STORE_ATTR:
    case DELETE_ATTR:
    case STORE_SUBSCR:
    case DELETE_SUBSCR:
        return depth - _PyOpcode_num_popped(w->ops[idx], w->args[idx]);
    case BINARY_OP:
        return (w->args[idx] == NB_SUBSCR) ? depth - 2 : -1;
    case SEND:
        return depth - 1;
    case FOR_ITER:
    case WITH_EXCEPT_START:
        return depth;
    default:
        return -1;
    }
}

/* Whether the instructions that follow only read locals that are set. The
 * compiler proved it of its own frames, and the interpreter does not look
 */
static bool locals_suffice(const struct walk *w, int start, const char *kinds)
{
    const int nlocals = w->code->co_nlocalsplus;
    const size_t nbytes = (nlocals + 7) / 8;
    bool ret = false;
    uint8_t *unset = PF_CALLOC(w->ncodes + 1, nbytes + 1);
    bool *seen = PF_CALLOC(w->ncodes + 1, sizeof(bool));
    uint8_t *now = PF_CALLOC(1, nbytes + 1);
    int *work = PF_MALLOC((w->ncodes + 1) * sizeof(int));
    bool *queued = PF_CALLOC(w->ncodes + 1, sizeof(bool));
    if(!unset || !seen || !now || !work || !queued) {
        PyErr_NoMemory();
        goto out;
    }

#define UNSET(_set, _i) ((_set)[(_i) / 8] & (1 << ((_i) % 8)))
#define REACH(_idx)                                                             \
    do{                                                                         \
        const int _to = (_idx);                                                 \
        uint8_t *_there = unset + (size_t)_to * nbytes;                         \
        bool _new = !seen[_to];                                                 \
        for(size_t _b = 0; _b < nbytes; _b++) {                                 \
            _new |= ((now[_b] & ~_there[_b]) != 0);                             \
            _there[_b] |= now[_b];                                              \
        }                                                                       \
        seen[_to] = true;                                                       \
        if(_new && !queued[_to]) {                                              \
            queued[_to] = true;                                                 \
            work[nwork++] = _to;                                                \
        }                                                                       \
    }while(0)

    int nwork = 0;
    for(int i = 0; i < nlocals; i++) {
        if(kinds[i] == SLOT_NULL)
            now[i / 8] |= (1 << (i % 8));
    }
    REACH(start);

    while(nwork > 0) {
        const int idx = work[--nwork];
        queued[idx] = false;
        memcpy(now, unset + (size_t)idx * nbytes, nbytes);

        const int op = w->ops[idx], arg = w->args[idx];
        int handler, level, lasti;
        const bool caught = code_handler(w->code, idx, &handler, &level, &lasti) && level <= w->depths[idx];
        if(caught)
            REACH(handler);

        int reads[2] = {-1, -1}, sets[2] = {-1, -1}, clears = -1;
        switch(op) {
        case LOAD_FAST:
        case LOAD_FAST_BORROW:
        case LOAD_DEREF:
        case STORE_DEREF:
        case DELETE_DEREF:
        case LOAD_FROM_DICT_OR_DEREF:
            reads[0] = arg;
            break;
        case LOAD_FAST_LOAD_FAST:
        case LOAD_FAST_BORROW_LOAD_FAST_BORROW:
            reads[0] = arg >> 4;
            reads[1] = arg & 15;
            break;
        case LOAD_FAST_CHECK:
        case MAKE_CELL:
            sets[0] = arg;
            break;
        case LOAD_FAST_AND_CLEAR:
        case DELETE_FAST:
            clears = arg;
            break;
        case STORE_FAST:
            /* The end of an inlined comprehension puts back what may be nothing */
            if(w->slots[(size_t)idx * w->width + w->depths[idx] - 1] & MAY_NULL) {
                clears = arg;
            }else{
                sets[0] = arg;
            }
            break;
        case STORE_FAST_LOAD_FAST:
            sets[0] = arg >> 4;
            reads[0] = arg & 15;
            break;
        case STORE_FAST_STORE_FAST:
            sets[0] = arg >> 4;
            sets[1] = arg & 15;
            break;
        }
        for(int i = 0; i < 2; i++) {
            if(reads[i] >= nlocals || sets[i] >= nlocals || clears >= nlocals) {
                corrupt("an instruction names no local");
                goto out;
            }
            if(sets[i] >= 0)
                now[sets[i] / 8] &= ~(1 << (sets[i] % 8));
        }
        for(int i = 0; i < 2; i++) {
            if(reads[i] >= 0 && UNSET(now, reads[i])) {
                corrupt("a local it goes on to read is not set");
                goto out;
            }
        }
        if(clears >= 0)
            now[clears / 8] |= (1 << (clears % 8));

        if(caught)
            REACH(handler);
        const int target = walk_target(w, idx);
        if(target != -1)
            REACH(target);
        if(!walk_ends(op))
            REACH(walk_next(w, idx));
    }
    ret = true;
#undef REACH
#undef UNSET
out:
    PF_FREE(unset);
    PF_FREE(seen);
    PF_FREE(now);
    PF_FREE(work);
    PF_FREE(queued);
    return ret;
}

/*****************************************************************************/

/* The function's code may have been replaced since, so the frame names its own */
static PyCodeObject *iframe_code(_PyInterpreterFrame *f)
{
    return _PyFrame_GetCode(f);
}

static PyObject *iframe_func(_PyInterpreterFrame *f)
{
    if(PyStackRef_IsNull(f->f_funcobj))
        return NULL;
    PyObject *ret = PyStackRef_AsPyObjectBorrow(f->f_funcobj);
    return PyFunction_Check(ret) ? ret : NULL;
}

/* The locals and the lowest 'nstack' slots of the stack, as a tuple and the kind of each */
static bool capture_slots(_PyInterpreterFrame *f, int nstack, PyObject **out_values, PyObject **out_kinds)
{
    const int nlocals = iframe_code(f)->co_nlocalsplus;
    const int nslots = nlocals + nstack;
    PyObject *values = PyTuple_New(nslots);
    PyObject *kinds = PyBytes_FromStringAndSize(NULL, nslots);
    CHK_TRUE(values && kinds, fail);

    /* A frame that was cleared has fewer slots left than its code has */
    const int nheld = f->stackpointer ? (int)(f->stackpointer - f->localsplus) : nlocals;
    char *kind = PyBytes_AS_STRING(kinds);
    for(int i = 0; i < nslots; i++) {
        const _PyStackRef ref = (i < nheld) ? f->localsplus[i] : PyStackRef_NULL;
        PyObject *val;
        if(PyStackRef_IsNull(ref)) {
            kind[i] = SLOT_NULL;
            val = Py_NewRef(Py_None);
        }else if(PyStackRef_IsTaggedInt(ref)) {
            kind[i] = SLOT_INT;
            val = PyLong_FromSsize_t(PyStackRef_UntagInt(ref));
            CHK_TRUE(val, fail);
        }else{
            kind[i] = SLOT_OBJ;
            val = PyStackRef_AsPyObjectNew(ref);
        }
        PyTuple_SET_ITEM(values, i, val);
    }
    *out_values = values;
    *out_kinds = kinds;
    return true;

fail:
    Py_XDECREF(values);
    Py_XDECREF(kinds);
    return false;
}

static bool check_slots(PyCodeObject *code, PyObject *values, PyObject *kinds, int nstack)
{
    const int nlocals = code->co_nlocalsplus;
    if(!PyTuple_CheckExact(values) || !PyBytes_CheckExact(kinds))
        return corrupt("its slots are not a tuple and their kinds");
    if(PyTuple_GET_SIZE(values) != nlocals + nstack || PyBytes_GET_SIZE(kinds) != nlocals + nstack)
        return corrupt("it does not have the slots of its code");

    const char *kind = PyBytes_AS_STRING(kinds);
    const char *localkinds = PyBytes_AS_STRING(code->co_localspluskinds);
    for(int i = 0; i < nlocals + nstack; i++) {
        PyObject *val = PyTuple_GET_ITEM(values, i);
        if(!val)
            return corrupt("a slot is missing");
        if(kind[i] == SLOT_INT) {
            if(i < nlocals || !PyLong_CheckExact(val))
                return corrupt("a slot is no position");
            Py_ssize_t pos = PyLong_AsSsize_t(val);
            if(pos == -1 && PyErr_Occurred())
                return false;
            if(pos < 0 || pos > (PY_SSIZE_T_MAX >> Py_TAGGED_SHIFT) / 2)
                return corrupt("a position is out of range");
        }else if(kind[i] != SLOT_OBJ && kind[i] != SLOT_NULL) {
            return corrupt("a slot is of no known kind");
        }
        if(i < nlocals && kind[i] == SLOT_OBJ
        && (localkinds[i] & (CO_FAST_CELL | CO_FAST_FREE)) && !PyCell_Check(val))
            return corrupt("a variable of a closure has no cell");
    }
    return true;
}

/* Whether the interpreter can go on from 'lasti' with these on the stack */
static bool check_stack(const struct walk *w, int lasti, PyObject *values, PyObject *kinds, int nstack)
{
    const uint16_t *slots = w->slots + (size_t)lasti * w->width;
    const char *kind = PyBytes_AS_STRING(kinds) + w->code->co_nlocalsplus;
    /* any() and all() written out loop over what a call gave, not over an iter() */
    const int op = w->ops[lasti];
    const int iter = (op == FOR_ITER) ? w->depths[lasti] - 2 : (op == SEND) ? w->depths[lasti] - 3 : -1;
    for(int i = 0; i < nstack; i++) {
        PyObject *val = PyTuple_GET_ITEM(values, w->code->co_nlocalsplus + i);
        const uint8_t may = (kind[i] == SLOT_OBJ) ? MAY_OBJ : (kind[i] == SLOT_NULL) ? MAY_NULL : MAY_INT;
        if(!(slots[i] & may))
            return corrupt("a slot of the stack is of the wrong kind");
        if((slots[i] & IS_EXC) && val != Py_None && !PyExceptionInstance_Check(val))
            return corrupt("what it handles is no exception");
        if(((slots[i] & IS_LIST) && !PyList_CheckExact(val)) || ((slots[i] & IS_SET) && !PySet_CheckExact(val))
        || ((slots[i] & IS_DICT) && !PyDict_CheckExact(val)) || ((slots[i] & IS_TUPLE) && !PyTuple_CheckExact(val)))
            return corrupt("what it fills is of another type");
        if((slots[i] & IS_ITER) || i == iter) {
            const bool counted = (i + 1 < nstack && kind[i + 1] == SLOT_INT);
            if(counted ? !Py_TYPE(val)->_tp_iteritem : !PyIter_Check(val) && !PyCoro_CheckExact(val))
                return corrupt("what it loops over is no iterator");
        }
    }
    return true;
}

static bool check_func(PyObject *func)
{
    if(!PyFunction_Check(func))
        return corrupt("it has no function");
    PyFunctionObject *f = (PyFunctionObject*)func;
    if(!f->func_globals || !f->func_builtins || !f->func_code)
        return corrupt("its function is not whole");
    return true;
}

static bool check_locals(PyCodeObject *code, PyObject *locals)
{
    if(locals != Py_None && !PyMapping_Check(locals))
        return corrupt("its locals are no mapping");
    if(!(code->co_flags & CO_OPTIMIZED) && locals == Py_None)
        return corrupt("it has no locals");
    return true;
}

/* Fills raw memory of the size the code asks for. What it is given was checked */
static void setup_iframe(_PyInterpreterFrame *f, PyCodeObject *code, PyObject *func, PyObject *locals,
                         int lasti, PyObject *values, PyObject *kinds, char owner)
{
    f->f_executable = PyStackRef_FromPyObjectNew(code);
    f->previous = NULL;
    f->f_funcobj = func ? PyStackRef_FromPyObjectNew(func) : PyStackRef_NULL;
    f->f_globals = func ? ((PyFunctionObject*)func)->func_globals : NULL;
    f->f_builtins = func ? ((PyFunctionObject*)func)->func_builtins : NULL;
    f->f_locals = new_or_null(locals);
    f->frame_obj = NULL;
    /* The first copy of the bytecode, as for a frame about to begin; the next
     * RESUME moves it to that of the thread
     */
    f->instr_ptr = _PyCode_CODE(code) + lasti;
#ifdef Py_GIL_DISABLED
    f->tlbc_index = 0;
#endif
    f->return_offset = 0;
    f->owner = owner;
    f->visited = 0;
#ifdef Py_DEBUG
    f->lltrace = 0;
#endif
    const Py_ssize_t nslots = PyTuple_GET_SIZE(values);
    const char *kind = PyBytes_AS_STRING(kinds);
    for(Py_ssize_t i = 0; i < nslots; i++) {
        PyObject *val = PyTuple_GET_ITEM(values, i);
        if(kind[i] == SLOT_OBJ) {
            f->localsplus[i] = PyStackRef_FromPyObjectNew(val);
        }else if(kind[i] == SLOT_INT) {
            f->localsplus[i] = PyStackRef_TagInt(PyLong_AsSsize_t(val));
        }else{
            f->localsplus[i] = PyStackRef_NULL;
        }
    }
    f->stackpointer = f->localsplus + nslots;
}

static int state_int(PyObject *state, int field, int min, int max, const char *what)
{
    PyObject *val = PyTuple_GET_ITEM(state, field);
    if(!val || !PyLong_CheckExact(val)) {
        corrupt(what);
        return -1;
    }
    int overflow;
    long ret = PyLong_AsLongAndOverflow(val, &overflow);
    if(overflow || ret < min || ret > max) {
        corrupt(what);
        return -1;
    }
    return (int)ret;
}

static bool check_state(PyObject *state, Py_ssize_t nfields)
{
    if(!PyTuple_CheckExact(state) || PyTuple_GET_SIZE(state) != nfields) {
        PyErr_SetString(PyExc_TypeError, "Expecting the state of a frame");
        return false;
    }
    for(Py_ssize_t i = 0; i < nfields; i++) {
        if(!PyTuple_GET_ITEM(state, i))
            return corrupt("a field is missing");
    }
    return true;
}

static bool owns_data(PyFrameObject *f)
{
    return f->f_frame == (_PyInterpreterFrame*)f->_f_frame_data;
}

static void drop_data(PyFrameObject *f)
{
    _PyInterpreterFrame *data = (_PyInterpreterFrame*)f->_f_frame_data;
    _PyFrame_ClearLocals(data);
    PyStackRef_CLEAR(data->f_funcobj);
    PyStackRef_CLEAR(data->f_executable);
}

static bool check_frame_object(PyObject *obj, PyCodeObject *code)
{
    if(obj == Py_None)
        return true;
    if(!PyFrame_Check(obj))
        return corrupt("its frame object is none");
    PyFrameObject *f = (PyFrameObject*)obj;
    if(!owns_data(f) || iframe_code(f->f_frame) != code)
        return corrupt("its frame object is another's");
    return true;
}

/* From here the object shows the frame that runs, in place of its snapshot */
static void adopt_frame_object(PyObject *obj, _PyInterpreterFrame *frame)
{
    if(obj == Py_None)
        return;
    PyFrameObject *f = (PyFrameObject*)Py_NewRef(obj);
    PyFrameObject *back = f->f_back;
    f->f_back = NULL;
    frame->frame_obj = f;
    f->f_frame = frame;
    drop_data(f);
    Py_XDECREF(back);
}

/*****************************************************************************/
/* What a waiting frame waits for                                            */
/*****************************************************************************/

/* A frame and the one it called. The operands of its call are on its stack if
 * there is C code between the two, or it waits in C code itself
 */
struct link{
    _PyInterpreterFrame *caller;
    const struct walk   *walk;
    int                  idx;
    int                  kept;
    _PyInterpreterFrame *callee;    /* NULL for the innermost */
    PyObject            *callee_func;
    bool                 through_c;
    PyObject            *self;      /* What a specialised constructor made */
    /* What was found */
    enum wait            wait;
    PyObject            *aux;
    const char          *why;
    PyObject            *what;
};

static bool refuse(struct link *l, const char *why, PyObject *what)
{
    l->why = why;
    Py_XSETREF(l->what, Py_XNewRef(what));
    return false;
}

static bool accept_wait(struct link *l, enum wait wait, PyObject *aux)
{
    l->wait = wait;
    l->aux = aux;
    return !PyErr_Occurred();
}

static PyObject *operand(const struct link *l, int i)
{
    const _PyStackRef ref = l->caller->localsplus[l->walk->code->co_nlocalsplus + l->kept + i];
    if(PyStackRef_IsNull(ref) || PyStackRef_IsTaggedInt(ref))
        return NULL;
    return PyStackRef_AsPyObjectBorrow(ref);
}

static bool is_callee(const struct link *l, PyObject *func)
{
    return func && l->callee_func && func == l->callee_func;
}

/* Whether the callee is the method that the interpreter finds by this name */
static bool is_method(const struct link *l, PyTypeObject *type, const char *name)
{
    PyObject *str = PyUnicode_InternFromString(name);
    if(!str)
        return false;
    PyObject *func = _PyType_Lookup(type, str);
    Py_DECREF(str);
    return is_callee(l, func);
}

static bool has_method(PyTypeObject *type, const char *name)
{
    PyObject *str = PyUnicode_InternFromString(name);
    if(!str)
        return false;
    PyObject *func = _PyType_Lookup(type, str);
    Py_DECREF(str);
    return func != NULL;
}

static bool calls_member(const struct link *l, PyObject *descr, const char *name)
{
    PyObject *func = PyObject_GetAttrString(descr, name);
    if(!func) {
        PyErr_Clear();
        return false;
    }
    bool ret = is_callee(l, func);
    Py_DECREF(func);
    return ret;
}

/* Whether the callee is what gets, sets or deletes the attribute: 'kind' is 0, 1 or 2 */
static bool is_accessor(const struct link *l, PyObject *owner, PyObject *name, int kind)
{
    static const char *s_hooks[] = {"__getattribute__", "__setattr__", "__delattr__"};
    static const char *s_members[] = {"fget", "fset", "fdel"};
    static const char *s_slots[] = {"__get__", "__set__", "__delete__"};

    if(!owner || !name || !PyUnicode_CheckExact(name))
        return false;
    if(is_method(l, Py_TYPE(owner), s_hooks[kind]))
        return true;
    PyObject *descr = _PyType_Lookup(Py_TYPE(owner), name);
    if(!descr)
        return false;
    if(Py_IS_TYPE(descr, &PyProperty_Type))
        return calls_member(l, descr, s_members[kind]);
    return is_method(l, Py_TYPE(descr), s_slots[kind]);
}

static bool find_getattr(struct link *l, PyObject *owner, PyObject *name)
{
    if(owner && is_method(l, Py_TYPE(owner), "__getattr__"))
        return accept_wait(l, WAIT_VALUE, NULL);
    if(!is_accessor(l, owner, name, 0))
        return refuse(l, "reads an attribute through", (PyObject*)(owner ? Py_TYPE(owner) : NULL));
    if(has_method(Py_TYPE(owner), "__getattr__"))
        return accept_wait(l, WAIT_ATTR, PyTuple_Pack(2, owner, name));
    return accept_wait(l, WAIT_VALUE, NULL);
}

/* A constructor gives the object that __init__ was called on: the first of the
 * arguments, found by the same rule whether or not the call was specialised
 */
static bool find_self(struct link *l, PyObject *type)
{
    PyCodeObject *code = iframe_code(l->callee);
    int slot = 0;
    const bool packed = (code->co_argcount == 0);
    if(packed) {
        if(!(code->co_flags & CO_VARARGS))
            return refuse(l, "constructs through", type);
        slot = code->co_kwonlyargcount;
    }

    struct walk w;
    if(!walk_code(&w, code))
        return false;
    bool rebound = false;
    for(int i = 0; i < w.ncodes && !rebound; i = walk_next(&w, i)) {
        switch(w.ops[i]) {
        case STORE_FAST:
        case DELETE_FAST:
        case STORE_DEREF:
        case DELETE_DEREF:
        case LOAD_FAST_AND_CLEAR:
            rebound = (w.args[i] == slot);
            break;
        case STORE_FAST_LOAD_FAST:
            rebound = ((w.args[i] >> 4) == slot);
            break;
        case STORE_FAST_STORE_FAST:
            rebound = ((w.args[i] >> 4) == slot || (w.args[i] & 15) == slot);
            break;
        }
    }
    walk_free(&w);

    PyObject *self = NULL;
    if(!rebound && !PyStackRef_IsNull(l->callee->localsplus[slot])) {
        self = PyStackRef_AsPyObjectBorrow(l->callee->localsplus[slot]);
        if(PyCell_Check(self) && (_PyLocals_GetKind(code->co_localspluskinds, slot) & CO_FAST_CELL))
            self = PyCell_GET(self);
        if(self && packed)
            self = (PyTuple_CheckExact(self) && PyTuple_GET_SIZE(self) > 0) ? PyTuple_GET_ITEM(self, 0) : NULL;
    }
    if(!self || (l->self && self != l->self)
    || (type && !PyType_IsSubtype(Py_TYPE(self), (PyTypeObject*)type)))
        return refuse(l, "loses its first argument, so that the new object is not known, constructing", type);
    return accept_wait(l, WAIT_SELF, Py_NewRef(self));
}

/* A call's positional arguments, less those already taken off as 'self' */
struct call_args{
    PyObject *self;
    PyObject *tuple;    /* or NULL, for those on the stack from 'first' on */
    int       first;
    int       count;
};

static PyObject *call_arg(const struct link *l, const struct call_args *args, int i)
{
    if(args->self && i-- == 0)
        return args->self;
    if(i >= args->count)
        return NULL;
    return args->tuple ? PyTuple_GET_ITEM(args->tuple, i) : operand(l, args->first + i);
}

static int call_nargs(const struct call_args *args)
{
    return args->count + (args->self ? 1 : 0);
}

static bool is_callee_gen(const struct link *l, PyObject *obj)
{
    return obj && l->callee && l->callee->owner == FRAME_OWNED_BY_GENERATOR
        && (PyObject*)_PyGen_GetGeneratorFromFrame(l->callee) == obj && !PyAsyncGen_CheckExact(obj);
}

/* The built-in functions that call one method of their argument and hand on what it gives */
static bool find_builtin(struct link *l, PyObject *func, const char *name, const struct call_args *args)
{
    PyObject *arg = call_arg(l, args, 0);
    const int nargs = call_nargs(args);

    if(!strcmp(name, "next") && arg) {
        if(!is_callee_gen(l, arg) && !is_method(l, Py_TYPE(arg), "__next__"))
            return refuse(l, "is called through", func);
        PyObject *dflt = (nargs > 1) ? call_arg(l, args, 1) : NULL;
        return accept_wait(l, WAIT_NEXT, dflt ? PyTuple_Pack(1, dflt) : NULL);
    }
    if(!strcmp(name, "getattr") && nargs >= 2) {
        if(nargs == 2)
            return find_getattr(l, arg, call_arg(l, args, 1));
        if(is_accessor(l, arg, call_arg(l, args, 1), 0) && !has_method(Py_TYPE(arg), "__getattr__"))
            return accept_wait(l, WAIT_ATTR_DEFAULT, PyTuple_Pack(1, call_arg(l, args, 2)));
    }
    if(!strcmp(name, "setattr") && nargs == 3 && is_accessor(l, arg, call_arg(l, args, 1), 1))
        return accept_wait(l, WAIT_NONE, NULL);
    if(!strcmp(name, "delattr") && nargs == 2 && is_accessor(l, arg, call_arg(l, args, 1), 2))
        return accept_wait(l, WAIT_NONE, NULL);
    /* Both run one frame, that of a module or of an expression */
    if((!strcmp(name, "exec") || !strcmp(name, "eval")) && l->callee->f_locals)
        return accept_wait(l, name[1] == 'x' ? WAIT_NONE : WAIT_VALUE, NULL);
    if(arg && nargs == 1) {
        if(!strcmp(name, "repr") && is_method(l, Py_TYPE(arg), "__repr__"))
            return accept_wait(l, WAIT_REPR, PyTuple_Pack(1, arg));
        if(!strcmp(name, "len") && is_method(l, Py_TYPE(arg), "__len__"))
            return accept_wait(l, WAIT_LEN, NULL);
        if(!strcmp(name, "iter") && is_method(l, Py_TYPE(arg), "__iter__"))
            return accept_wait(l, WAIT_ITER, PyTuple_Pack(1, arg));
        if(!strcmp(name, "abs") && is_method(l, Py_TYPE(arg), "__abs__"))
            return accept_wait(l, WAIT_VALUE, NULL);
    }
    return refuse(l, "is called through", func);
}

/* The slots of built-in types when named: f.__call__(), super().__setattr__() */
static bool find_slot_method(struct link *l, PyObject *func, const char *name, const struct call_args *args)
{
    PyObject *arg = call_arg(l, args, 0);
    if((!strcmp(name, "send") || !strcmp(name, "__next__")) && is_callee_gen(l, arg))
        return accept_wait(l, WAIT_NEXT, NULL);
    if(!strcmp(name, "__getattribute__") && is_accessor(l, arg, call_arg(l, args, 1), 0))
        return accept_wait(l, WAIT_VALUE, NULL);
    if(!strcmp(name, "__setattr__") && is_accessor(l, arg, call_arg(l, args, 1), 1))
        return accept_wait(l, WAIT_NONE, NULL);
    if(!strcmp(name, "__delattr__") && is_accessor(l, arg, call_arg(l, args, 1), 2))
        return accept_wait(l, WAIT_NONE, NULL);
    return refuse(l, "is called through", func);
}

static bool find_type_call(struct link *l, PyObject *type, const struct call_args *args)
{
    if(is_method(l, (PyTypeObject*)type, "__init__"))
        return find_self(l, type);
    PyObject *arg = call_arg(l, args, 0);
    if(type == (PyObject*)&PyUnicode_Type && arg && call_nargs(args) == 1
    && (is_method(l, Py_TYPE(arg), "__str__")
    || (Py_TYPE(arg)->tp_str == PyBaseObject_Type.tp_str && is_method(l, Py_TYPE(arg), "__repr__"))))
        return accept_wait(l, WAIT_STR, PyTuple_Pack(1, arg));
    if(is_method(l, (PyTypeObject*)type, "__new__"))
        return refuse(l, "is the __new__ of", type);
    return refuse(l, "is called through", type);
}

/* Follows the object that was called to the callee */
static bool find_call(struct link *l, PyObject *func, struct call_args args)
{
    PyObject *held = NULL;
    bool ret = false;
    for(int i = 0; i < MAX_UNWRAP; i++) {
        if(!func)
            break;
        if(!l->callee) {
            if(s_blocks && s_blocks(func)) {
                ret = accept_wait(l, WAIT_VALUE, NULL);
                goto out;
            }
        }else if(is_callee(l, func)) {
            ret = accept_wait(l, WAIT_VALUE, NULL);
            goto out;
        }

        PyObject *inner = NULL;
        PyTypeObject *type = Py_TYPE(func);
        if(type == &PyMethod_Type) {
            args.self = PyMethod_GET_SELF(func);
            func = PyMethod_GET_FUNCTION(func);
            continue;
        }else if(!strcmp(type->tp_name, "functools.partial")) {
            /* The arguments shift by those it holds, so they are not looked into behind it */
            inner = PyObject_GetAttrString(func, "func");
            args = (struct call_args){0};
        }else if(type == &PyStaticMethod_Type) {
            inner = PyObject_GetAttrString(func, "__func__");
        }else if(!strcmp(type->tp_name, "method-wrapper")) {
            PyObject *name = PyObject_GetAttrString(func, "__name__");
            PyObject *self = PyObject_GetAttrString(func, "__self__");
            if(name && self && PyUnicode_CompareWithASCIIString(name, "__call__") == 0) {
                inner = self;
            }else if(name && self && l->callee) {
                args.self = self;
                ret = find_slot_method(l, func, PyUnicode_AsUTF8(name), &args);
                Py_DECREF(self);
                Py_DECREF(name);
                goto out;
            }else{
                Py_XDECREF(self);
            }
            Py_XDECREF(name);
        }else if((type == &PyWrapperDescr_Type || type == &PyMethodDescr_Type) && l->callee) {
            const char *name = PyUnicode_AsUTF8(((PyDescrObject*)func)->d_name);
            if(name && !strcmp(name, "__call__") && args.self) {
                func = args.self;
                args.self = NULL;
                continue;
            }
            ret = name && find_slot_method(l, func, name, &args);
            goto out;
        }else if(PyCFunction_Check(func) && l->callee) {
            PyObject *self = PyCFunction_GET_SELF(func);
            const char *name = ((PyCFunctionObject*)func)->m_ml->ml_name;
            if(self && !PyModule_Check(self)) {
                args.self = self;
                ret = find_slot_method(l, func, name, &args);
            }else if(self && !strcmp(PyModule_GetName(self), "builtins")) {
                ret = find_builtin(l, func, name, &args);
            }else{
                ret = refuse(l, "is called through", func);
            }
            goto out;
        }else if(l->callee && is_method(l, type, "__call__")) {
            ret = accept_wait(l, WAIT_VALUE, NULL);
            goto out;
        }else if(PyType_Check(func) && l->callee) {
            ret = find_type_call(l, func, &args);
            goto out;
        }else{
            break;
        }

        if(!inner) {
            PyErr_Clear();
            break;
        }
        Py_XSETREF(held, inner);
        func = inner;
    }
    ret = refuse(l, l->callee ? "is called through" : "waits in", func);
out:
    Py_XDECREF(held);
    return ret;
}

static bool find_call_op(struct link *l, int op, int arg)
{
    struct call_args args = {0};
    PyObject *func = operand(l, 0);
    args.self = operand(l, 1);
    if(op == CALL_FUNCTION_EX) {
        args.self = NULL;
        args.tuple = operand(l, 2);
        if(!args.tuple || !PyTuple_CheckExact(args.tuple))
            return refuse(l, "is called through", func);
        args.count = PyTuple_GET_SIZE(args.tuple);
    }else{
        args.first = 2;
        args.count = arg;
        PyObject *names = (op == CALL_KW) ? operand(l, 2 + arg) : NULL;
        if(names && PyTuple_CheckExact(names))
            args.count -= PyTuple_GET_SIZE(names);
    }
    return find_call(l, func, args);
}

/* How the caller takes what the callee gives, or false with what stands in the way.
 * It must come out the same whether the interpreter called the callee itself, as it
 * does once an instruction is specialised, or through C.
 */
static bool find_wait(struct link *l)
{
    const int op = l->walk->ops[l->idx], arg = l->walk->args[l->idx];
    PyObject *names = l->walk->code->co_names;

    if(l->kept < 0)
        return refuse(l, op == IMPORT_NAME ? "is run by an import in" : "is run by an operation, not a call, in", NULL);
    if(l->callee && l->callee->owner == FRAME_OWNED_BY_GENERATOR
    && PyAsyncGen_CheckExact(_PyGen_GetGeneratorFromFrame(l->callee)))
        return refuse(l, "is an asynchronous generator, run by", NULL);

    const int held = (int)(l->caller->stackpointer - _PyFrame_Stackbase(l->caller));
    if(l->through_c && held != l->walk->depths[l->idx])
        return refuse(l, "is run while an object is freed, in", NULL);

    switch(op) {
    case CALL:
    case CALL_KW:
    case CALL_FUNCTION_EX:
        if(l->self)
            return find_self(l, NULL);
        if(!l->through_c)
            return accept_wait(l, WAIT_VALUE, NULL);
        return find_call_op(l, op, arg);
    case WITH_EXCEPT_START:
        l->kept -= 5;
        PyObject *func = operand(l, 0);
        struct call_args args = {.self = operand(l, 1)};
        l->kept += 5;
        return find_call(l, func, args);
    }

    if(!l->callee)
        return refuse(l, "waits in an operation, not a call, in", NULL);

    switch(op) {
    case FOR_ITER:
    case SEND: {
        const enum wait wait = (op == SEND) ? WAIT_SEND : WAIT_LOOP;
        const _PyStackRef ref = l->caller->localsplus[l->walk->code->co_nlocalsplus + l->walk->depths[l->idx] - (op == SEND ? 3 : 2)];
        PyObject *iter = PyStackRef_AsPyObjectBorrow(ref);
        if(!is_callee_gen(l, iter) && !is_method(l, Py_TYPE(iter), "__next__"))
            return refuse(l, "is run by a loop over", (PyObject*)Py_TYPE(iter));
        return accept_wait(l, wait, NULL);
    }
    case LOAD_ATTR:
        if(!l->through_c)
            return accept_wait(l, WAIT_VALUE, NULL);
        return find_getattr(l, operand(l, 0), PyTuple_GET_ITEM(names, arg >> 1));
    case STORE_ATTR:
        if(l->through_c && !is_accessor(l, operand(l, 1), PyTuple_GET_ITEM(names, arg), 1))
            return refuse(l, "is run by an assignment to an attribute of", (PyObject*)Py_TYPE(operand(l, 1)));
        return accept_wait(l, WAIT_DISCARD, NULL);
    case DELETE_ATTR:
        if(l->through_c && !is_accessor(l, operand(l, 0), PyTuple_GET_ITEM(names, arg), 2))
            return refuse(l, "is run by a deletion from", (PyObject*)Py_TYPE(operand(l, 0)));
        return accept_wait(l, WAIT_DISCARD, NULL);
    case BINARY_OP:
        if(l->through_c && !is_method(l, Py_TYPE(operand(l, 0)), "__getitem__"))
            return refuse(l, "is run by an index into", (PyObject*)Py_TYPE(operand(l, 0)));
        return accept_wait(l, WAIT_VALUE, NULL);
    case STORE_SUBSCR:
        if(l->through_c && !is_method(l, Py_TYPE(operand(l, 1)), "__setitem__"))
            return refuse(l, "is run by an assignment into", (PyObject*)Py_TYPE(operand(l, 1)));
        return accept_wait(l, WAIT_DISCARD, NULL);
    case DELETE_SUBSCR:
        if(l->through_c && !is_method(l, Py_TYPE(operand(l, 0)), "__delitem__"))
            return refuse(l, "is run by a deletion from", (PyObject*)Py_TYPE(operand(l, 0)));
        return accept_wait(l, WAIT_DISCARD, NULL);
    }
    return refuse(l, "is run by an operation, not a call, in", NULL);
}

static PyObject *callable_name(PyObject *obj)
{
    PyObject *ret = PyObject_GetAttrString(obj, "__qualname__");
    if(!ret) {
        PyErr_Clear();
        ret = PyUnicode_FromString(Py_TYPE(obj)->tp_name);
    }
    return ret;
}

/* The one message for whatever cannot be saved: who waits, called by what, from where */
static void raise_refusal(const struct link *l)
{
    if(PyErr_Occurred())
        return;
    PyCodeObject *caller = iframe_code(l->caller);
    PyObject *what = l->what ? callable_name(l->what) : NULL;
    if(l->what && !what)
        return;
    const int line = PyUnstable_InterpreterFrame_GetLine(l->caller);
    PyErr_Format(PyExc_RuntimeError, "The task cannot be saved while it waits here: '%U' %s%s%V%s ('%U', %U:%d)",
        l->callee ? iframe_code(l->callee)->co_qualname : caller->co_qualname, l->why, what ? " '" : "",
        what, "", what ? "'" : "", caller->co_qualname, caller->co_filename, line);
    Py_XDECREF(what);
}

/*****************************************************************************/
/* Stacks                                                                    */
/*****************************************************************************/

/* Exchanges the fields of the thread state that belong to a C stack. The rest
 * is the thread's, and stays: the table is in bench/py315/notes/tasks.md
 */
static void stack_exchange(struct py_stack *s)
{
    PyThreadState *ts = PyThreadState_Get();
    _PyThreadStateImpl *impl = (_PyThreadStateImpl*)ts;

    /* A lock is held by the thread, not by the fiber, so another fiber that
     * wants it would wait for itself: they are given up as for a thread that waits
     */
    if(ts->critical_section)
        _PyCriticalSection_SuspendAll(ts);

    const int depth = ts->py_recursion_limit - ts->py_recursion_remaining;
    ts->py_recursion_remaining = ts->py_recursion_limit - s->depth;
    s->depth = depth;

    SWAP_FIELD(ts->recursion_headroom, s->recursion_headroom);
    SWAP_FIELD(ts->tracing, s->tracing);
    SWAP_FIELD(ts->what_event, s->what_event);
    SWAP_FIELD(ts->current_frame, s->current_frame);
    SWAP_FIELD(ts->current_exception, s->current_exception);
    SWAP_FIELD(ts->exc_info, s->exc_info);
    SWAP_FIELD(ts->exc_state, s->exc_state);
    SWAP_FIELD(ts->dict, s->dict);
    SWAP_FIELD(ts->delete_later, s->delete_later);
    SWAP_FIELD(ts->critical_section, s->critical_section);
    SWAP_FIELD(ts->context, s->context);
    SWAP_FIELD(ts->datastack_chunk, s->datastack_chunk);
    SWAP_FIELD(ts->datastack_top, s->datastack_top);
    SWAP_FIELD(ts->datastack_limit, s->datastack_limit);
    SWAP_FIELD(ts->datastack_cached_chunk, s->datastack_cached_chunk);
    SWAP_FIELD(impl->c_stack_top, s->c_stack_top);
    SWAP_FIELD(impl->c_stack_soft_limit, s->c_stack_soft_limit);
    SWAP_FIELD(impl->c_stack_hard_limit, s->c_stack_hard_limit);
    SWAP_FIELD(impl->asyncio_running_loop, s->asyncio_running_loop);
    SWAP_FIELD(impl->asyncio_running_task, s->asyncio_running_task);
    SWAP_FIELD(impl->lazy_imports, s->lazy_imports);
#ifdef Py_GIL_DISABLED
    SWAP_FIELD(impl->c_stack_refs, s->c_stack_refs);
#endif
    /* Context variables cache by it, so it may never come back to a value it had */
    ts->context_ver++;

    if(ts->critical_section)
        _PyCriticalSection_Resume(ts);
}

static void free_chunks(_PyStackChunk *chunk)
{
    PyObjectArenaAllocator arena;
    PyObject_GetArenaAllocator(&arena);
    while(chunk) {
        _PyStackChunk *prev = chunk->previous;
        arena.free(arena.ctx, chunk, chunk->size);
        chunk = prev;
    }
}

static void stack_pop_wait(struct py_stack *s)
{
    struct waiting *w = &s->waits[--s->nwaits];
    PyObject *aux = w->aux, *gen = w->gen;
    w->aux = w->gen = NULL;
    Py_XDECREF(aux);
    Py_XDECREF(gen);
}

#ifdef Py_GIL_DISABLED
static void present_roots(PyGC_FrameVisitor visit, void *arg)
{
    for(struct py_stack *s = s_first; s; s = s->next)
        visit(s->current_frame, s->c_stack_refs, arg);
}
#endif

static bool is_shim(const _PyInterpreterFrame *f)
{
    return f->owner == FRAME_OWNED_BY_THREAD
        && PyStackRef_AsPyObjectBorrow(f->f_executable) == (PyObject*)&_Py_InitCleanup;
}

/* The frame that called 'f', and what lies between the two */
static _PyInterpreterFrame *calling_frame(_PyInterpreterFrame *f, bool *through_c, PyObject **self)
{
    *through_c = false;
    *self = NULL;
    for(f = f->previous; f; f = f->previous) {
        if(f->owner == FRAME_OWNED_BY_INTERPRETER) {
            *through_c = true;
        }else if(is_shim(f)) {
            *self = PyStackRef_AsPyObjectBorrow(f->localsplus[0]);
        }else{
            return f;
        }
    }
    return NULL;
}

/* The frame as an entry of the list, or NULL. 'done' is the wait it was rebuilt with */
static PyObject *capture_entry(_PyInterpreterFrame *f, _PyInterpreterFrame *callee, bool through_c,
                               PyObject *self, const struct waiting *done)
{
    PyObject *ret = NULL, *values = NULL, *kinds = NULL;
    PyCodeObject *code = iframe_code(f);
    struct walk w;
    if(!walk_code(&w, code))
        return NULL;

    struct link l = {
        .caller = f, .walk = &w, .callee = callee, .through_c = through_c || !callee, .self = self,
        .callee_func = callee ? iframe_func(callee) : NULL,
        .idx = _PyInterpreterFrame_LASTI(f),
    };
    if(w.depths[l.idx] < 0) {
        corrupt("it stands where its code never comes");
        goto out;
    }
    l.kept = kept_depth(&w, l.idx);
    if(done) {
        l.wait = done->wait;
        l.aux = Py_XNewRef(done->aux);
    }else if(!find_wait(&l)) {
        raise_refusal(&l);
        goto out;
    }
    CHK_TRUE(capture_slots(f, l.kept, &values, &kinds), out);

    PyObject *gen = NULL, *exc = NULL;
    if(f->owner == FRAME_OWNED_BY_GENERATOR) {
        gen = (PyObject*)_PyGen_GetGeneratorFromFrame(f);
        exc = ((PyGenObject*)gen)->gi_exc_state.exc_value;
    }
    ret = Py_BuildValue("(OOOOiOOOOiO)", (PyObject*)code, or_none(gen), or_none(iframe_func(f)),
        or_none(f->f_locals), l.idx, values, kinds, or_none((PyObject*)f->frame_obj), or_none(exc),
        (int)l.wait, or_none(l.aux));
out:
    Py_XDECREF(values);
    Py_XDECREF(kinds);
    Py_XDECREF(l.aux);
    Py_XDECREF(l.what);
    walk_free(&w);
    return ret;
}

/* Everything the interpreter takes for granted of a frame it goes on with */
static bool check_entry(PyObject *entry, bool innermost)
{
    if(!check_state(entry, ENTRY_COUNT))
        return false;
    PyObject *code = PyTuple_GET_ITEM(entry, ENTRY_CODE);
    PyObject *gen = PyTuple_GET_ITEM(entry, ENTRY_GEN);
    PyObject *exc = PyTuple_GET_ITEM(entry, ENTRY_EXC);
    PyObject *aux = PyTuple_GET_ITEM(entry, ENTRY_AUX);
    PyObject *values = PyTuple_GET_ITEM(entry, ENTRY_VALUES);
    PyObject *kinds = PyTuple_GET_ITEM(entry, ENTRY_KINDS);
    if(!PyCode_Check(code))
        return corrupt("it has no code");
    if(!check_func(PyTuple_GET_ITEM(entry, ENTRY_FUNC))
    || !check_locals((PyCodeObject*)code, PyTuple_GET_ITEM(entry, ENTRY_LOCALS)))
        return false;
    if(!check_frame_object(PyTuple_GET_ITEM(entry, ENTRY_FRAME_OBJ), (PyCodeObject*)code))
        return false;
    if(exc != Py_None && !PyExceptionInstance_Check(exc))
        return corrupt("what it handles is no exception");

    const int flags = ((PyCodeObject*)code)->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR);
    if((gen != Py_None) != (flags != 0))
        return corrupt("it is no generator's");
    if(gen != Py_None) {
        if(!PyGen_CheckExact(gen) && !PyCoro_CheckExact(gen))
            return corrupt("its generator is none");
        PyGenObject *g = (PyGenObject*)gen;
        if(g->gi_frame_state != FRAME_CLEARED || g->gi_exc_state.exc_value
        || PyStackRef_AsPyObjectBorrow(g->gi_iframe.f_executable) != code)
            return corrupt("its generator runs another frame");
    }

    const int wait = state_int(entry, ENTRY_WAIT, 0, WAIT_COUNT - 1, "it waits for nothing known");
    const int lasti = state_int(entry, ENTRY_LASTI, 0, INT_MAX - 1, "its position is no number");
    if(wait < 0 || lasti < 0)
        return false;
    const Py_ssize_t naux = PyTuple_CheckExact(aux) ? PyTuple_GET_SIZE(aux) : 0;
    if((wait == WAIT_ATTR && (naux != 2 || !PyUnicode_Check(PyTuple_GET_ITEM(aux, 1))))
    || ((wait == WAIT_ATTR_DEFAULT || wait == WAIT_STR || wait == WAIT_REPR || wait == WAIT_ITER) && naux != 1) || (wait == WAIT_NEXT && aux != Py_None && naux != 1)
    || (wait == WAIT_SELF && innermost))
        return corrupt("what it waits with is not whole");

    struct walk w;
    if(!walk_code(&w, (PyCodeObject*)code))
        return false;
    bool ret = false;
    if(lasti >= w.ncodes || w.depths[lasti] < 0) {
        corrupt("its position is outside its code");
        goto out;
    }
    const int kept = kept_depth(&w, lasti);
    const int op = w.ops[lasti];
    const bool statement = (op == STORE_ATTR || op == DELETE_ATTR || op == STORE_SUBSCR || op == DELETE_SUBSCR);
    if(kept < 0 || statement != (wait == WAIT_DISCARD) || (op == FOR_ITER) != (wait == WAIT_LOOP)
    || (op == SEND) != (wait == WAIT_SEND)) {
        corrupt("it does not wait on a call");
        goto out;
    }
    ret = check_slots((PyCodeObject*)code, values, kinds, kept)
       && check_stack(&w, lasti, values, kinds, kept)
       && locals_suffice(&w, lasti, PyBytes_AS_STRING(kinds));
out:
    walk_free(&w);
    return ret;
}

static bool rebuild_entry(struct py_stack *s, PyObject *entry)
{
    PyThreadState *ts = PyThreadState_Get();
    PyCodeObject *code = (PyCodeObject*)PyTuple_GET_ITEM(entry, ENTRY_CODE);
    PyObject *gen = PyTuple_GET_ITEM(entry, ENTRY_GEN);
    struct waiting *w = &s->waits[s->nwaits];

    struct walk walk;
    if(!walk_code(&walk, code))
        return false;
    const int lasti = (int)PyLong_AsLong(PyTuple_GET_ITEM(entry, ENTRY_LASTI));
    *w = (struct waiting){
        .wait = (enum wait)PyLong_AsLong(PyTuple_GET_ITEM(entry, ENTRY_WAIT)),
        .op = walk.ops[lasti], .arg = walk.args[lasti], .lasti = lasti, .next = walk_next(&walk, lasti),
    };
    walk_free(&walk);

    _PyInterpreterFrame *f;
    if(gen != Py_None) {
        f = &((PyGenObject*)gen)->gi_iframe;
        PyStackRef_CLEAR(f->f_executable);
    }else{
        f = _PyThreadState_PushFrame(ts, code->co_framesize);
        if(!f) {
            PyErr_NoMemory();
            return false;
        }
    }
    setup_iframe(f, code, PyTuple_GET_ITEM(entry, ENTRY_FUNC), PyTuple_GET_ITEM(entry, ENTRY_LOCALS), lasti,
        PyTuple_GET_ITEM(entry, ENTRY_VALUES), PyTuple_GET_ITEM(entry, ENTRY_KINDS),
        gen != Py_None ? FRAME_OWNED_BY_GENERATOR : FRAME_OWNED_BY_THREAD);
    f->previous = ts->current_frame;
    if(gen != Py_None) {
        PyGenObject *g = (PyGenObject*)gen;
        g->gi_exc_state.exc_value = new_or_null(PyTuple_GET_ITEM(entry, ENTRY_EXC));
        g->gi_exc_state.previous_item = ts->exc_info;
        ts->exc_info = &g->gi_exc_state;
        g->gi_frame_state = FRAME_EXECUTING;
        w->gen = Py_NewRef(gen);
    }
    w->aux = new_or_null(PyTuple_GET_ITEM(entry, ENTRY_AUX));
    ts->current_frame = f;
    ts->py_recursion_remaining--;
    s->nwaits++;
    adopt_frame_object(PyTuple_GET_ITEM(entry, ENTRY_FRAME_OBJ), f);
    return true;
}

/* Raised as a generator that ends does for who called it by next() */
static void raise_stop(PyObject *value)
{
    if(!value) {
        PyErr_SetNone(PyExc_StopIteration);
    }else{
        _PyGen_SetStopIterationValue(value);
    }
}

static PyObject *wrong_type(const struct waiting *w, PyObject *result, const char *method, const char *expected)
{
    PyErr_Format(PyExc_TypeError, "%T.%s() must return %s, not %T", PyTuple_GET_ITEM(w->aux, 0), method, expected, result);
    Py_DECREF(result);
    return NULL;
}

/* What the call 'w' waits on gives, of what the frame it called gave: 'result'
 * is NULL for an exception. 'ended' is set where a generator returned rather than
 * yielded, and on return where a loop is over.
 */
static PyObject *convert_result(const struct waiting *w, PyObject *result, bool *ended)
{
    const bool over = *ended;
    *ended = false;

    switch(w->wait) {
    case WAIT_VALUE:
        return result;
    case WAIT_NONE:
    case WAIT_DISCARD:
        if(!result)
            return NULL;
        Py_DECREF(result);
        return Py_NewRef(Py_None);
    case WAIT_SELF:
        if(!result)
            return NULL;
        if(result != Py_None) {
            PyErr_Format(PyExc_TypeError, "__init__() should return None, not '%.200s'", Py_TYPE(result)->tp_name);
            Py_DECREF(result);
            return NULL;
        }
        Py_DECREF(result);
        return Py_NewRef(w->aux);
    case WAIT_LOOP:
    case WAIT_SEND:
        if(result) {
            *ended = over;
            return result;
        }
        if(!PyErr_ExceptionMatches(PyExc_StopIteration))
            return NULL;
        /* From a __next__ in Python: a generator's own never comes out as this */
        if(_PyGen_FetchStopIterationValue(&result) < 0)
            return NULL;
        *ended = true;
        return result;
    case WAIT_NEXT:
        if(result && over) {
            raise_stop(result == Py_None ? NULL : result);
            Py_CLEAR(result);
        }
        if(!result && w->aux && PyErr_ExceptionMatches(PyExc_StopIteration)) {
            PyErr_Clear();
            result = Py_NewRef(PyTuple_GET_ITEM(w->aux, 0));
        }
        return result;
    case WAIT_ATTR:
        if(!result && PyErr_ExceptionMatches(PyExc_AttributeError)) {
            PyObject *owner = PyTuple_GET_ITEM(w->aux, 0);
            PyErr_Clear();
            PyObject *hook = PyObject_GetAttrString((PyObject*)Py_TYPE(owner), "__getattr__");
            if(!hook)
                return NULL;
            result = PyObject_CallFunctionObjArgs(hook, owner, PyTuple_GET_ITEM(w->aux, 1), NULL);
            Py_DECREF(hook);
        }
        return result;
    case WAIT_ATTR_DEFAULT:
        if(!result && PyErr_ExceptionMatches(PyExc_AttributeError)) {
            PyErr_Clear();
            result = Py_NewRef(PyTuple_GET_ITEM(w->aux, 0));
        }
        return result;
    case WAIT_STR:
        return (!result || PyUnicode_Check(result)) ? result : wrong_type(w, result, "__str__", "a str");
    case WAIT_REPR:
        return (!result || PyUnicode_Check(result)) ? result : wrong_type(w, result, "__repr__", "a str");
    case WAIT_LEN: {
        if(!result)
            return NULL;
        PyObject *index = PyNumber_Index(result);
        Py_DECREF(result);
        if(!index)
            return NULL;
        Py_ssize_t len = PyLong_AsSsize_t(index);
        Py_DECREF(index);
        if(len < 0) {
            if(!PyErr_Occurred())
                PyErr_SetString(PyExc_ValueError, "__len__() should return >= 0");
            return NULL;
        }
        return PyLong_FromSsize_t(len);
    }
    case WAIT_ITER:
        return (!result || PyIter_Check(result)) ? result : wrong_type(w, result, "__iter__", "an iterator");
    default:
        assert(0);
        return result;
    }
}

/* Runs the innermost rebuilt frame on from its call. 'ended' is as in convert_result(),
 * for the call before and for the frame after
 */
static PyObject *run_frame(struct py_stack *s, PyObject *result, bool *ended)
{
    PyThreadState *ts = PyThreadState_Get();
    _PyInterpreterFrame *f = ts->current_frame;
    const struct waiting *w = &s->waits[s->nwaits - 1];

    result = convert_result(w, result, ended);
    _Py_CODEUNIT *code = _PyCode_CODE(iframe_code(f));
#ifdef Py_GIL_DISABLED
    f->tlbc_index = 0;
#endif
    if(result) {
        int next = w->next;
        if(*ended) {
            /* The end of a loop skips the END_FOR, which would drop the item there is not */
            next += w->arg + (w->op == FOR_ITER ? 1 : 0);
        }
        if(w->wait == WAIT_DISCARD || (*ended && w->op == FOR_ITER)) {
            Py_DECREF(result);
        }else{
            _PyFrame_StackPush(f, PyStackRef_FromPyObjectSteal(result));
        }
        if(w->op == LOAD_ATTR && (w->arg & 1))
            _PyFrame_StackPush(f, PyStackRef_NULL);
        f->instr_ptr = code + next;
    }else{
        /* Raised at the call: the handler and the traceback's line go by it */
        f->instr_ptr = code + w->lasti;
    }

    PyObject *gen = Py_XNewRef(w->gen);
    stack_pop_wait(s);
    ts->current_frame = f->previous;
    ts->py_recursion_remaining++;
    const bool raised = !result;
    if(raised && !PyErr_Occurred())
        PyErr_SetString(PyExc_SystemError, "a call returned nothing and raised no exception");
    PyObject *ret = _PyEval_EvalFrame(ts, f, raised);
    *ended = gen && ret && ((_PyThreadStateImpl*)ts)->generator_return_kind == GENERATOR_RETURN;
    Py_XDECREF(gen);
    return ret;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool S_Frame_Init(bool (*blocks)(PyObject *func))
{
    s_blocks = blocks;
#ifdef Py_GIL_DISABLED
    PyGC_SetFrameRoots(present_roots);
#endif
    return true;
}

void S_Frame_Shutdown(void)
{
#ifdef Py_GIL_DISABLED
    PyGC_SetFrameRoots(NULL);
#endif
    s_blocks = NULL;
}

PyObject *S_Frame_Code(PyObject *frame)
{
    return Py_NewRef(iframe_code(((PyFrameObject*)frame)->f_frame));
}

PyObject *S_Frame_Capture(PyObject *frame)
{
    PyFrameObject *f = (PyFrameObject*)frame;
    _PyInterpreterFrame *data = f->f_frame;
    PyCodeObject *code = iframe_code(data);

    PyObject *back = (PyObject*)f->f_back;
    if(data->owner != FRAME_OWNED_BY_FRAME_OBJECT) {
        _PyInterpreterFrame *prev = _PyFrame_GetFirstComplete(data->previous);
        back = prev ? (PyObject*)_PyFrame_GetFrameObject(prev) : NULL;
        if(prev && !back)
            return NULL;
    }
    const int lasti = Py_MAX(_PyInterpreterFrame_LASTI(data), code->_co_firsttraceable);
    PyObject *values, *kinds;
    if(!capture_slots(data, 0, &values, &kinds))
        return NULL;
    return Py_BuildValue("(OOiNNOOiiOOO)", or_none(iframe_func(data)), or_none(data->f_locals), lasti,
        values, kinds, or_none(back), or_none(f->f_trace), f->f_lineno,
        (f->f_trace_lines ? 1 : 0) | (f->f_trace_opcodes ? 2 : 0), or_none(f->f_extra_locals),
        or_none(f->f_locals_cache), or_none(f->f_overwritten_fast_locals));
}

PyObject *S_Frame_NewShell(PyObject *code)
{
    if(!PyCode_Check(code)) {
        PyErr_SetString(PyExc_TypeError, "Expecting the code of a frame");
        return NULL;
    }
    PyCodeObject *co = (PyCodeObject*)code;
    PyObject *values = PyTuple_New(0);
    PyObject *kinds = PyBytes_FromStringAndSize(NULL, 0);
    PyFrameObject *f = (values && kinds) ? _PyFrame_New_NoTrack(co) : NULL;
    if(f) {
        f->f_frame = (_PyInterpreterFrame*)f->_f_frame_data;
        setup_iframe(f->f_frame, co, NULL, Py_None, co->_co_firsttraceable, values, kinds, FRAME_OWNED_BY_FRAME_OBJECT);
        for(int i = 0; i < co->co_nlocalsplus; i++)
            f->f_frame->localsplus[i] = PyStackRef_NULL;
        PyObject_GC_Track(f);
    }
    Py_XDECREF(values);
    Py_XDECREF(kinds);
    return (PyObject*)f;
}

int S_Frame_Fill(PyObject *frame, PyObject *state)
{
    if(!PyFrame_Check(frame)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a frame");
        return -1;
    }
    if(!check_state(state, FRAME_COUNT))
        return -1;
    PyFrameObject *f = (PyFrameObject*)frame;
    PyCodeObject *code = iframe_code(f->f_frame);
    PyObject *func = PyTuple_GET_ITEM(state, FRAME_FUNC);
    PyObject *locals = PyTuple_GET_ITEM(state, FRAME_LOCALS);
    PyObject *values = PyTuple_GET_ITEM(state, FRAME_VALUES);
    PyObject *kinds = PyTuple_GET_ITEM(state, FRAME_KINDS);
    PyObject *back = PyTuple_GET_ITEM(state, FRAME_BACK);
    PyObject *extra = PyTuple_GET_ITEM(state, FRAME_EXTRA);
    PyObject *cache = PyTuple_GET_ITEM(state, FRAME_CACHE);
    PyObject *overwritten = PyTuple_GET_ITEM(state, FRAME_OVERWRITTEN);

    const int ncodes = (int)Py_SIZE(code);
    const int lasti = state_int(state, FRAME_LASTI, code->_co_firsttraceable, ncodes - 1, "its position is outside its code");
    const int flags = state_int(state, FRAME_FLAGS, 0, 3, "its flags are not known");
    const int lineno = state_int(state, FRAME_LINENO, INT_MIN, INT_MAX, "its line is no number");
    if(PyErr_Occurred() || !check_slots(code, values, kinds, 0))
        return -1;
    /* One cleared by its clear() has no locals left, whatever its code */
    if((func != Py_None && !check_func(func)) || (locals != Py_None && !check_locals(code, locals)))
        return -1;
    if((back != Py_None && !PyFrame_Check(back)) || (extra != Py_None && !PyDict_Check(extra))
    || (overwritten != Py_None && !PyTuple_Check(overwritten))) {
        corrupt("its frame object is not whole");
        return -1;
    }

    Py_XSETREF(f->f_trace, new_or_null(PyTuple_GET_ITEM(state, FRAME_TRACE)));
    Py_XSETREF(f->f_extra_locals, new_or_null(extra));
    Py_XSETREF(f->f_locals_cache, new_or_null(cache));
    Py_XSETREF(f->f_overwritten_fast_locals, new_or_null(overwritten));
    f->f_lineno = lineno;
    f->f_trace_lines = (flags & 1) != 0;
    f->f_trace_opcodes = (flags & 2) != 0;
    /* What runs the frame may have come first, and shows more than the snapshot */
    if(!owns_data(f))
        return 0;

    Py_INCREF(code);
    drop_data(f);
    setup_iframe(f->f_frame, code, func == Py_None ? NULL : func, locals, lasti, values, kinds, FRAME_OWNED_BY_FRAME_OBJECT);
    Py_DECREF(code);
    Py_XSETREF(f->f_back, (PyFrameObject*)new_or_null(back));
    return 0;
}

PyObject *S_Gen_Code(PyObject *gen)
{
    return PyStackRef_AsPyObjectNew(((PyGenObject*)gen)->gi_iframe.f_executable);
}

PyObject *S_Gen_Capture(PyObject *gen)
{
    PyGenObject *g = (PyGenObject*)gen;
    _PyInterpreterFrame *f = &g->gi_iframe;
    int state = g->gi_frame_state;
    if(state == FRAME_EXECUTING || state == FRAME_CLEARED) {
        return Py_BuildValue("(iOOOOiOOOOiO)", (int)FRAME_CLEARED, g->gi_name, g->gi_qualname, Py_None, Py_None, 0,
            Py_None, Py_None, Py_None, Py_None, 0, Py_None);
    }
    if(state == FRAME_SUSPENDED_YIELD_FROM_LOCKED)
        state = FRAME_SUSPENDED_YIELD_FROM;

    PyObject *values, *kinds;
    const int nstack = (int)(f->stackpointer - _PyFrame_Stackbase(f));
    if(!capture_slots(f, nstack, &values, &kinds))
        return NULL;
    const int flags = (g->gi_hooks_inited ? 1 : 0) | (g->gi_closed ? 2 : 0) | (g->gi_running_async ? 4 : 0);
    return Py_BuildValue("(iOOOOiNNOOiO)", state, g->gi_name, g->gi_qualname, or_none(iframe_func(f)),
        or_none(f->f_locals), _PyInterpreterFrame_LASTI(f), values, kinds, or_none(g->gi_exc_state.exc_value),
        or_none(PyGen_CheckExact(gen) ? NULL : g->gi_origin_or_finalizer), PyAsyncGen_CheckExact(gen) ? flags : 0,
        or_none((PyObject*)f->frame_obj));
}

PyObject *S_Gen_NewShell(PyTypeObject *type, PyObject *code)
{
    if((type != &PyGen_Type && type != &PyCoro_Type && type != &PyAsyncGen_Type) || !PyCode_Check(code)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a type of generator and its code");
        return NULL;
    }
    PyCodeObject *co = (PyCodeObject*)code;
    const int want = (type == &PyGen_Type) ? CO_GENERATOR : (type == &PyCoro_Type) ? CO_COROUTINE : CO_ASYNC_GENERATOR;
    if(!(co->co_flags & want)) {
        PyErr_SetString(PyExc_ValueError, "The code is not that of such a generator");
        return NULL;
    }
    PyGenObject *g = PyObject_GC_NewVar(PyGenObject, type, _PyFrame_NumSlotsForCodeObject(co));
    if(!g)
        return NULL;
    memset((char*)g + offsetof(PyGenObject, gi_weakreflist), 0, sizeof(PyGenObject) - offsetof(PyGenObject, gi_weakreflist));
#ifdef Py_GIL_DISABLED
    g->gi_birth = _PyGC_NextBirth();
#endif
    g->gi_name = Py_NewRef(co->co_name);
    g->gi_qualname = Py_NewRef(co->co_qualname);
    g->gi_frame_state = FRAME_CLEARED;
    g->gi_iframe.f_executable = PyStackRef_FromPyObjectNew(co);
    g->gi_iframe.f_funcobj = PyStackRef_NULL;
    g->gi_iframe.stackpointer = g->gi_iframe.localsplus;
    g->gi_iframe.owner = FRAME_OWNED_BY_GENERATOR;
    PyObject_GC_Track(g);
    return (PyObject*)g;
}

int S_Gen_Fill(PyObject *gen, PyObject *state)
{
    if(!PyGen_CheckExact(gen) && !PyCoro_CheckExact(gen) && !PyAsyncGen_CheckExact(gen)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a generator");
        return -1;
    }
    if(!check_state(state, GEN_COUNT))
        return -1;
    PyGenObject *g = (PyGenObject*)gen;
    PyCodeObject *code = (PyCodeObject*)PyStackRef_AsPyObjectBorrow(g->gi_iframe.f_executable);
    PyObject *name = PyTuple_GET_ITEM(state, GEN_NAME);
    PyObject *qualname = PyTuple_GET_ITEM(state, GEN_QUALNAME);
    PyObject *func = PyTuple_GET_ITEM(state, GEN_FUNC);
    PyObject *locals = PyTuple_GET_ITEM(state, GEN_LOCALS);
    PyObject *values = PyTuple_GET_ITEM(state, GEN_VALUES);
    PyObject *kinds = PyTuple_GET_ITEM(state, GEN_KINDS);
    PyObject *exc = PyTuple_GET_ITEM(state, GEN_EXC);
    PyObject *origin = PyTuple_GET_ITEM(state, GEN_ORIGIN);
    PyObject *frame_obj = PyTuple_GET_ITEM(state, GEN_FRAME_OBJ);

    const int fstate = state_int(state, GEN_STATE, FRAME_CREATED, FRAME_CLEARED, "it is in no known state");
    const int lasti = state_int(state, GEN_LASTI, 0, INT_MAX - 1, "its position is no number");
    const int flags = state_int(state, GEN_FLAGS, 0, 7, "its flags are not known");
    if(fstate < 0 || lasti < 0 || flags < 0)
        return -1;
    if(!PyUnicode_Check(name) || !PyUnicode_Check(qualname) || g->gi_frame_state != FRAME_CLEARED) {
        corrupt("its generator is not whole");
        return -1;
    }
    if(fstate != FRAME_CLEARED) {
        if(fstate > FRAME_SUSPENDED_YIELD_FROM) {
            corrupt("it is in no state to be saved in");
            return -1;
        }
        if(exc != Py_None && !PyExceptionInstance_Check(exc)) {
            corrupt("what it handles is no exception");
            return -1;
        }
        if(!check_func(func) || !check_locals(code, locals) || !check_frame_object(frame_obj, code))
            return -1;

        struct walk w;
        if(!walk_code(&w, code))
            return -1;
        /* It goes on after the yield, or the start, with the sent value on top */
        bool valid = lasti > 0 && lasti < w.ncodes && w.depths[lasti] > 0
            && (fstate == FRAME_CREATED ? w.ops[lasti - 1] == RETURN_GENERATOR
                                        : w.ops[lasti - 1] == YIELD_VALUE && w.args[lasti - 1] == fstate - FRAME_SUSPENDED);
        if(!valid) {
            corrupt("it does not stand at a yield");
        }else{
            const int nstack = w.depths[lasti] - 1;
            valid = check_slots(code, values, kinds, nstack) && check_stack(&w, lasti, values, kinds, nstack)
                 && locals_suffice(&w, lasti, PyBytes_AS_STRING(kinds));
        }
        walk_free(&w);
        if(!valid)
            return -1;
    }

    Py_SETREF(g->gi_name, Py_NewRef(name));
    Py_SETREF(g->gi_qualname, Py_NewRef(qualname));
    if(!PyGen_CheckExact(gen))
        Py_XSETREF(g->gi_origin_or_finalizer, new_or_null(origin));
    g->gi_hooks_inited = (flags & 1) != 0;
    g->gi_closed = (flags & 2) != 0;
    g->gi_running_async = (flags & 4) != 0;
    if(fstate == FRAME_CLEARED)
        return 0;

    Py_INCREF(code);
    PyStackRef_CLEAR(g->gi_iframe.f_executable);
    setup_iframe(&g->gi_iframe, code, func, locals, lasti, values, kinds, FRAME_OWNED_BY_GENERATOR);
    Py_DECREF(code);
    g->gi_exc_state.exc_value = new_or_null(exc);
    g->gi_frame_state = fstate;
    adopt_frame_object(frame_obj, &g->gi_iframe);
    return 0;
}

struct py_stack *S_Stack_New(void)
{
    struct py_stack *s = PF_CALLOC(1, sizeof(struct py_stack));
    if(!s) {
        PyErr_NoMemory();
        return NULL;
    }
    PyThreadState *ts = PyThreadState_Get();
    s->current_frame = ts->base_frame;
    s->exc_info = &ts->exc_state;
    s->what_event = -1;
    /* Until it is told its own: it runs on the stack of its maker */
    s->c_stack_top = ((_PyThreadStateImpl*)ts)->c_stack_top;
    s->c_stack_soft_limit = ((_PyThreadStateImpl*)ts)->c_stack_soft_limit;
    s->c_stack_hard_limit = ((_PyThreadStateImpl*)ts)->c_stack_hard_limit;
    s->prev = s_last;
    *(s_last ? &s_last->next : &s_first) = s;
    s_last = s;
    return s;
}

void S_Stack_SetBounds(struct py_stack *stack, void *stack_base, size_t stack_size)
{
    stack->base = stack_base;
    stack->size = stack_size;
    stack->bounded = true;
}

void S_Stack_Free(struct py_stack *stack)
{
    if(!stack)
        return;
    assert(!stack->running);
    /* Objects whose freeing was put off for want of C stack */
    if(stack->delete_later) {
        PyThreadState *ts = PyThreadState_Get();
        SWAP_FIELD(ts->delete_later, stack->delete_later);
        _PyTrash_thread_destroy_chain(ts);
        SWAP_FIELD(ts->delete_later, stack->delete_later);
    }
    /* Frames are left on it only if the fiber was given up while it ran, at the
     * exit: C code on its stack still counts on them, and frame objects may
     * show them, so both they and their memory stay
     */
    const bool dead = S_Stack_HasFrames(stack);
    if(!dead) {
        while(stack->nwaits)
            stack_pop_wait(stack);
        free_chunks(stack->datastack_chunk);
        free_chunks(stack->datastack_cached_chunk);
    }
    PyObject *exc = stack->current_exception, *handled = stack->exc_state.exc_value;
    PyObject *dict = stack->dict, *context = stack->context, *lazy = stack->lazy_imports;
    PyObject *loop = stack->asyncio_running_loop, *task = stack->asyncio_running_task;

    *(stack->prev ? &stack->prev->next : &s_first) = stack->next;
    *(stack->next ? &stack->next->prev : &s_last) = stack->prev;
    PF_FREE(stack->waits);
    PF_FREE(stack);

    Py_XDECREF(exc);
    Py_XDECREF(handled);
    Py_XDECREF(dict);
    Py_XDECREF(context);
    Py_XDECREF(lazy);
    Py_XDECREF(loop);
    Py_XDECREF(task);
}

void S_Stack_Enter(struct py_stack *stack)
{
    assert(!stack->running);
    stack_exchange(stack);
    stack->running = true;
    if(stack->bounded) {
        int status = PyUnstable_ThreadState_SetStackProtection(PyThreadState_Get(), stack->base, stack->size);
        assert(status == 0);
        (void)status;
        stack->bounded = false;
    }
}

void S_Stack_Leave(struct py_stack *stack)
{
    assert(stack->running);
    stack->running = false;
    stack_exchange(stack);
}

bool S_Stack_HasFrames(const struct py_stack *stack)
{
    return stack->current_frame->owner != FRAME_OWNED_BY_INTERPRETER || stack->current_frame->previous;
}

void S_Stack_SetRaised(struct py_stack *stack, PyObject *exc)
{
    Py_XSETREF(stack->current_exception, exc);
}

int S_Stack_Capture(struct py_stack *stack, PyObject *out)
{
    assert(!stack->running && PyList_CheckExact(out));
    /* The innermost first, then turned round, as only its calls tell what a frame waits for */
    PyObject *entries = PyList_New(0);
    if(!entries)
        return -1;

    size_t nframes = 0;
    bool through_c;
    PyObject *self;
    _PyInterpreterFrame *innermost = NULL;
    for(_PyInterpreterFrame *f = stack->current_frame; f; f = f->previous) {
        if(f->owner == FRAME_OWNED_BY_INTERPRETER || is_shim(f))
            continue;
        innermost = innermost ? innermost : f;
        nframes++;
    }

    _PyInterpreterFrame *callee = NULL;
    through_c = false;
    self = NULL;
    size_t depth = nframes;
    for(_PyInterpreterFrame *f = innermost; f; ) {
        depth--;
        const struct waiting *done = (depth < stack->nwaits) ? &stack->waits[depth] : NULL;
        PyObject *entry = capture_entry(f, callee, through_c, self, done);
        int status = entry ? PyList_Append(entries, entry) : -1;
        Py_XDECREF(entry);
        CHK_TRUE(status == 0, fail);
        callee = f;
        f = calling_frame(f, &through_c, &self);
    }
    CHK_TRUE(PyList_Reverse(entries) == 0, fail);

    PyObject *head[] = {stack->exc_state.exc_value, stack->current_exception, stack->context, stack->dict};
    for(size_t i = 0; i < sizeof(head) / sizeof(head[0]); i++)
        CHK_TRUE(PyList_Append(out, or_none(head[i])) == 0, fail);
    CHK_TRUE(PyList_Extend(out, entries) == 0, fail);
    Py_DECREF(entries);
    return 0;

fail:
    Py_DECREF(entries);
    return -1;
}

int S_Stack_Rebuild(struct py_stack *stack, PyObject *captured)
{
    assert(stack->running && !stack->nwaits);
    PyThreadState *ts = PyThreadState_Get();
    if(!PyList_CheckExact(captured) || PyList_GET_SIZE(captured) <= STACK_FIRST_FRAME) {
        corrupt("the task has none");
        return -1;
    }
    PyObject *exc = PyList_GET_ITEM(captured, STACK_EXC);
    PyObject *raised = PyList_GET_ITEM(captured, STACK_RAISED);
    PyObject *context = PyList_GET_ITEM(captured, STACK_CONTEXT);
    PyObject *dict = PyList_GET_ITEM(captured, STACK_DICT);
    if((exc != Py_None && !PyExceptionInstance_Check(exc)) || (raised != Py_None && !PyExceptionInstance_Check(raised))
    || (context != Py_None && !PyContext_CheckExact(context)) || (dict != Py_None && !PyDict_CheckExact(dict))) {
        corrupt("the task's exceptions, context or dict are none");
        return -1;
    }

    const Py_ssize_t nframes = PyList_GET_SIZE(captured) - STACK_FIRST_FRAME;
    if(nframes >= ts->py_recursion_remaining) {
        PyErr_SetString(PyExc_RecursionError, "The task's calls are deeper than the recursion limit");
        return -1;
    }
    for(Py_ssize_t i = 0; i < nframes; i++) {
        PyObject *entry = PyList_GET_ITEM(captured, STACK_FIRST_FRAME + i);
        if(!check_entry(entry, i == nframes - 1))
            return -1;
        PyObject *gen = PyTuple_GET_ITEM(entry, ENTRY_GEN);
        for(Py_ssize_t j = 0; j < i && gen != Py_None; j++) {
            if(PyTuple_GET_ITEM(PyList_GET_ITEM(captured, STACK_FIRST_FRAME + j), ENTRY_GEN) == gen) {
                corrupt("its generator runs twice");
                return -1;
            }
        }
    }
    PF_FREE(stack->waits);
    stack->waits = PF_CALLOC(nframes, sizeof(struct waiting));
    if(!stack->waits) {
        PyErr_NoMemory();
        return -1;
    }

    Py_XSETREF(ts->exc_state.exc_value, new_or_null(exc));
    Py_XSETREF(ts->context, new_or_null(context));
    ts->context_ver++;
    Py_XSETREF(ts->dict, new_or_null(dict));
    for(Py_ssize_t i = 0; i < nframes; i++) {
        if(rebuild_entry(stack, PyList_GET_ITEM(captured, STACK_FIRST_FRAME + i)))
            continue;
        S_Stack_Drop(stack);
        return -1;
    }
    if(raised != Py_None)
        PyErr_SetRaisedException(Py_NewRef(raised));
    return 0;
}

PyObject *S_Stack_Resume(struct py_stack *stack, PyObject *result)
{
    bool ended = false;
    assert(stack->running && stack->nwaits);
    /* One that was on its way when it was saved comes before any result */
    if(PyErr_Occurred())
        Py_CLEAR(result);
    while(stack->nwaits)
        result = run_frame(stack, result, &ended);
    return result;
}

void S_Stack_Drop(struct py_stack *stack)
{
    assert(stack->running);
    PyThreadState *ts = PyThreadState_Get();
    /* Freeing what they hold may run Python code, which must not find it */
    PyObject *exc = PyErr_GetRaisedException();
    while(stack->nwaits) {
        _PyInterpreterFrame *f = ts->current_frame;
        PyObject *gen = Py_XNewRef(stack->waits[stack->nwaits - 1].gen);
        ts->current_frame = f->previous;
        ts->py_recursion_remaining++;
        _PyEval_FrameClearAndPop(ts, f);
        stack_pop_wait(stack);
        Py_XDECREF(gen);
    }
    PyErr_SetRaisedException(exc);
}
