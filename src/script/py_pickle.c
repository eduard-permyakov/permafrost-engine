/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2019-2026 Eduard Permyakov 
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

/* Some of the code is derived from the cPickle module implementation */

#define MEM_FILE_SYS MEM_SYS_SCRIPT
#define MEM_FILE_SUB MEM_SUB_SCRIPT_PICKLE

/* Before anything that reaches Python.h */
#ifndef Py_BUILD_CORE
#define Py_BUILD_CORE
#endif

#include <Python.h> /* Must be first */

/* The interpreter's tables of its instructions are hidden in its library: a copy of our own */
#define _PyOpcode_num_popped        pypickle_num_popped
#define _PyOpcode_num_pushed        pypickle_num_pushed
#define _PyOpcode_opcode_metadata   pypickle_opcode_metadata
#define _PyOpcode_macro_expansion   pypickle_macro_expansion
#define _PyOpcode_OpName            pypickle_OpName
#define _PyOpcode_Caches            pypickle_Caches
#define _PyOpcode_Deopt             pypickle_Deopt
#define _PyOpcode_PseudoTargets     pypickle_PseudoTargets
#define NEED_OPCODE_METADATA
#include <internal/pycore_opcode_metadata.h>
#undef NEED_OPCODE_METADATA

#include "py_pickle.h"
#include "private_types.h"
#include "py_frame.h"
#include "../lib/public/pf_string.h"
#include "../perf/public/mem.h"

#include <SDL.h>
#include <assert.h>
#include <string.h>

/* How a graph is written.
 *
 * A reference to an object met before is its index in the memo. A reference to one
 * met for the first time is its 'shell': as much as is needed to allocate it, such as
 * the type of an instance or the bases of a class. It gets the next index. When the
 * root's shell is written, the 'contents' of every object in the memo follow, in the
 * order of their indices, and more shells with them, until there are none left. The
 * loader goes the same way, so that cycles need no care, and nesting costs no C stack:
 * what recurses is only what a shell needs.
 *
 * What may run a script's code (a hash, a comparison), or changes objects that the
 * interpreter had before the load, is put off until all is read: see 'struct pend'.
 *
 * Objects that every new interpreter has are written by name.
 */

#define FORMAT_VERSION      2
#define BLOCK_SIZE          (64 * 1024)
#define SMALL_MIN           (-_PY_NSMALLNEGINTS)
#define SMALL_MAX           (_PY_NSMALLPOSINTS - 1)

#define ARR_SIZE(a)         (sizeof(a)/sizeof(a[0]))
#define CHK(_pred)          do{ if(!(_pred)) return false; }while(0)
#define CHK_NULL(_pred)     do{ if(!(_pred)) return NULL; }while(0)

VEC_IMPL(extern, pobj, PyObject*)

/* Pointers are aligned to 16 bytes, which khash's integer hash would make collisions of */
#define PTR_KEY(_p)         (((uintptr_t)(_p)) >> 4)
KHASH_MAP_INIT_INT64(ptr, uint32_t)

enum op{
    OP_NULL,
    OP_NONE,
    OP_TRUE,
    OP_FALSE,
    OP_GET,         /* index */
    OP_SMALL,       /* an int that the interpreter has one object of */
    OP_INT,
    OP_BIGINT,
    OP_FLOAT,
    OP_COMPLEX,
    OP_STR,
    OP_STR_INTERNED,
    OP_BYTES,
    OP_NAME,        /* an object every interpreter has */
    OP_TYPE,        /* a class made by a script. Takes two indices, the second for its dict */
    OP_NEW,         /* kind, what the shell of the kind needs */
    OP_NEW_SUB,     /* kind, class, what the shell of the kind needs */
    OP_CUSTOM,      /* class, objects, bytes: what the type's __pickle__ gave */
};

enum{ QUEUED, DONE };

struct kind;

enum sav_mode{
    SAV_STREAM,
    SAV_NAME,       /* gives every object it meets a name, and writes nothing */
    SAV_DIGEST,     /* sums up what an object holds, and in it the objects as addresses */
};

struct sav{
    enum sav_mode         mode;
    uint64_t              digest;
    size_t                holder;         /* index of the named object whose contents are gone through */
    int                   nth;            /* number of references in it so far */
    SDL_RWops            *stream;
    unsigned char        *buf;
    size_t                len;
    bool                  session;
    khash_t(ptr)         *memo;
    vec_pobj_t            objs;
    unsigned char        *state;
    size_t                state_cap;
    /* Which object's contents or shell led to each, to tell of those that cannot be saved */
    uint32_t             *parents;
    size_t                parents_cap;
    uint32_t              current;
    vec_pobj_t            owned;
    khash_t(ptr)         *dict_owners;    /* tp_dict -> index in 'owners' */
    vec_pobj_t            owners;
    PyObject             *kwargs;
    struct py_pickle_ctx  ctx;
    int                   customs;        /* depth of __pickle__ calls */
};

#define IN_PROGRESS UINT32_MAX

enum pend_what{
    PEND_FRAME,
    PEND_TYPE,
    PEND_DICT,
    PEND_SET,
    PEND_ODICT,
    PEND_FROZENDICT,
    PEND_DICTITER,
    PEND_SETITER,
    PEND_DEQUEITER,
    PEND_ODICTITER,
    PEND_LRU,
    PEND_CONTEXT,
    PEND_NAMED_DICT,
    PEND_NAMED_LIST,
    PEND_NAMED_SET,
    PEND_NAMED_TYPE,
};

/* Work put off until everything is read. The references are borrowed from the memo */
struct pend{
    enum pend_what  what;
    bool            done;
    bool            user_code;      /* a script's __hash__ will run */
    PyObject       *obj;
    PyObject       *aux;
    PyObject      **items;
    Py_ssize_t      nitems;
    Py_ssize_t     *nums;
    Py_ssize_t      nnums;
    Py_ssize_t      a, b;
};

struct lod{
    SDL_RWops            *stream;
    unsigned char        *buf;
    size_t                cap;
    size_t                len;
    size_t                pos;
    bool                  ended;
    bool                  failed;
    bool                  session;
    bool                  same_hash;
    vec_pobj_t            objs;
    const struct kind   **kinds;
    unsigned char        *state;
    size_t                state_cap;
    struct pend          *pend;
    size_t                npend;
    size_t                pend_cap;
    khash_t(ptr)         *pend_of;        /* container -> index of its pending contents */
    PyObject             *kwargs;
    struct py_unpickle_ctx ctx;
    vec_pobj_t            stack;
};

/* The members of a C type that its instances' state is in */
enum fcode{
    F_OBJ,          /* a reference that is always there */
    F_OPT,          /* one that may be NULL */
    F_SSIZE,
    F_LONG,
    F_INT,
    F_CHAR,
    F_BOOL,
    F_FUNC,         /* a function pointer: NULL, or the one that every instance has */
    F_MODSTATE,     /* the state of the type's module */
    F_RAW,          /* bytes */
};

struct field{
    enum fcode    code;
    uint16_t      offset;
    uint16_t      size;
    /* What the type's functions take the object for without looking */
    PyTypeObject *needs;
};

struct kind{
    /* Of the type. Where a script has no name for it, it begins with ~ */
    const char         *name;
    /* An expression that gives an instance, for the types of which nothing else is known */
    const char         *sample;
    size_t              basicsize;
    const struct field *fields;
    bool              (*save_shell)(struct sav *s, PyObject *obj);
    PyObject         *(*load_shell)(struct lod *l, PyTypeObject *type);
    bool              (*save_fill)(struct sav *s, PyObject *obj);
    bool              (*load_fill)(struct lod *l, PyObject *obj);
    /* Complete with its shell */
    bool                leaf;
};

enum name_fill{
    FILL_NONE,
    FILL_DICT,
    FILL_LIST,
    FILL_SET,
    FILL_MODULE,
    FILL_TYPE,
    FILL_FIELDS,
};

struct named{
    PyObject      *obj;
    PyObject      *name;
    enum name_fill fill;
    /* Of __main__: only a session has it by name */
    bool           session;
    /* Of the state that a load does not put back: a save is refused when it has changed */
    bool           fixed;
    uint64_t       digest;
};

/*****************************************************************************/
/* FORWARD DECLARATIONS                                                      */
/*****************************************************************************/

static bool      s_ref(struct sav *s, PyObject *obj);
static bool      s_full(struct sav *s, PyObject *obj);
static bool      s_fill(struct sav *s, uint32_t idx);
static bool      s_digest_ref(struct sav *s, PyObject *obj);
static bool      name_child(struct sav *s, PyObject *obj);
static bool      l_ref(struct lod *l, PyObject **out);
static PyObject *l_obj(struct lod *l);
static PyObject *l_full(struct lod *l);
static bool      l_fill(struct lod *l, uint32_t idx);

static const struct kind *kind_of(PyTypeObject *type);
static enum name_fill     fill_of(PyObject *obj);
static bool               index_type(PyTypeObject *type, const char *path);
static const struct kind s_kinds[];
static const struct kind s_custom_kind;
static const struct kind s_type_kind;

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static struct named       *s_named;
static size_t              s_nnamed;
static size_t              s_named_cap;
static khash_t(ptr)       *s_named_of;      /* object -> index */
static PyObject           *s_by_name;       /* dict: name -> object */
static khash_t(ptr)       *s_methods;       /* PyMethodDef -> index of a named object with it */

static PyTypeObject       *s_kind_types[256];
static PyObject           *s_kind_samples[256];
static khash_t(ptr)       *s_kind_of_type;

/* What the set type marks a deleted entry with */
static PyObject           *s_set_dummy;
static PyTypeObject       *s_mbuf_type;
static PyTypeObject       *s_wrapper_type;
static PyTypeObject       *s_bytesio_type;
static const struct kind  *s_structseq_kind;
static PyObject           *s_nothing;       /* a function that does nothing, to stand for callbacks */
static PyObject           *s_no_init_subclass;
static PyObject           *s_helpers;       /* namespace of 's_prelude' */

/* Makes the samples that the kinds ask for */
static const char *s_prelude =
    "import sys, builtins\n"
    "def types_of_c(t=object, seen=None):\n"
    "    seen = {} if seen is None else seen\n"
    "    for s in type.__subclasses__(t):\n"
    "        if s not in seen:\n"
    "            seen[s] = None\n"
    "            types_of_c(s, seen)\n"
    "    return list(seen)\n"
    "class _Rest(object): pass\n"
    /* A build without the module may have its types, and a script can come by those */
    "def _module(n):\n"
    "    try: return __import__(n)\n"
    "    except ImportError:\n"
    "        ret = _Rest()\n"
    "        for t in types_of_c():\n"
    "            if t.__module__ == n: setattr(ret, t.__name__, t)\n"
    "        return ret\n"
    "for _n in ('itertools', '_collections', '_functools', '_operator', '_abc', '_weakref', '_typing', '_types',\n"
    "           'array', '_datetime', '_struct', '_random', '_contextvars', '_io', '_sre', '_string', '_ast', 'time'):\n"
    "    globals()[_n] = _module(_n)\n"
    "class Seq(object):\n"
    "    def __getitem__(self, i): raise IndexError\n"
    "    def __len__(self): return 0\n"
    "class Weak(object): pass\n"
    "class Buf(object):\n"
    "    def __buffer__(self, flags): return memoryview(b'')\n"
    "class Slot(object): __slots__ = ('a',)\n"
    "def nothing(*args): pass\n"
    "def gen(): yield\n"
    "async def coro(): pass\n"
    "async def agen(): yield\n"
    "def closed(c):\n"
    "    c.close()\n"
    "    return c\n"
    "def raised(e):\n"
    "    try: raise e\n"
    "    except BaseException as x: return x\n"
    "def tdefs():\n"
    "    type A[T] = int\n"
    "    def f[T, *Ts, **P](): pass\n"
    "    return (A,) + f.__type_params__\n"
    "def const_evaluator():\n"
    "    return type(tdefs()[1])('T', default=int).evaluate_default\n"
    "def abc_data():\n"
    "    class C(object): pass\n"
    "    _abc._abc_init(C)\n"
    "    class D(object): pass\n"
    "    _abc._abc_register(C, D)\n"
    "    return C._abc_impl\n"
    "def lazy():\n"
    "    ns = {'__name__': 'x', '__builtins__': builtins}\n"
    "    exec('lazy import _pf_none_such', ns)\n"
    "    return dict.__getitem__(ns, '_pf_none_such')\n"
    "def lru(n, *a):\n"
    "    f = _functools._lru_cache_wrapper(abs, n, False, tuple)\n"
    "    for x in a: f(x)\n"
    "    return f\n";

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static bool lookup(khash_t(ptr) *map, const void *ptr, uint32_t *out)
{
    khiter_t k = kh_get(ptr, map, PTR_KEY(ptr));
    if(k == kh_end(map))
        return false;
    *out = kh_value(map, k);
    return true;
}

static bool insert(khash_t(ptr) *map, const void *ptr, uint32_t val)
{
    int ret;
    khiter_t k = kh_put(ptr, map, PTR_KEY(ptr), &ret);
    if(ret == -1) {
        PyErr_NoMemory();
        return false;
    }
    kh_value(map, k) = val;
    return true;
}

static bool push(vec_pobj_t *vec, PyObject *obj)
{
    if(!vec_pobj_push(vec, obj)) {
        PyErr_NoMemory();
        return false;
    }
    return true;
}

static bool grow_state(unsigned char **state, size_t *cap, size_t need)
{
    if(need <= *cap)
        return true;
    size_t ncap = *cap ? *cap * 2 : 256;
    unsigned char *next = PF_REALLOC(*state, ncap);
    if(!next) {
        PyErr_NoMemory();
        return false;
    }
    *state = next;
    *cap = ncap;
    return true;
}

/* Of a damaged file, not of an attack */
static uint32_t checksum(const unsigned char *data, size_t len)
{
    uint64_t h = 0x9e3779b97f4a7c15ull ^ len;
    while(len >= 8) {
        uint64_t w;
        memcpy(&w, data, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
        data += 8;
        len -= 8;
    }
    while(len--) {
        h = (h ^ *data++) * 0x100000001b3ull;
    }
    return (uint32_t)(h ^ (h >> 29));
}

/* Classes that a 'class' statement or type() made: those of a C module have a copy of their name */
static bool is_pyclass(PyTypeObject *type)
{
    return (type->tp_flags & Py_TPFLAGS_HEAPTYPE) && !((PyHeapTypeObject*)type)->_ht_tpname;
}

static PyObject *type_dict(PyTypeObject *type)
{
    return Py_XNewRef(_PyType_GetDict(type));
}

/* The types of the likes of time.struct_time */
static bool is_structseq(PyTypeObject *type)
{
    /* The dict of a static type is the interpreter's, not the type's */
    PyObject *dict = type->tp_base == &PyTuple_Type ? _PyType_GetDict(type) : NULL;
    return dict && PyDict_ContainsString(dict, "n_sequence_fields") == 1;
}

static const struct kind *kind_of(PyTypeObject *type)
{
    for(PyTypeObject *base = type; base; base = base->tp_base) {
        if(is_pyclass(base))
            continue;
        uint32_t idx;
        if(lookup(s_kind_of_type, base, &idx))
            return &s_kinds[idx];
        PyObject *name = PyUnicode_InternFromString("__pickle__");
        if(!name)
            return NULL;
        PyObject *method = _PyType_Lookup(base, name);
        Py_DECREF(name);
        if(method)
            return &s_custom_kind;
        /* KeyError and its like add nothing to the struct of their base */
        if(PyExceptionClass_Check(base) && base->tp_basicsize == base->tp_base->tp_basicsize)
            continue;
        if(is_structseq(base))
            return s_structseq_kind;
        /* The nodes of a syntax tree */
        if(!strncmp(base->tp_name, "ast.", 4) && base->tp_base != &PyBaseObject_Type
        && base->tp_basicsize == base->tp_base->tp_basicsize)
            continue;
        PyErr_Format(PyExc_TypeError, "cannot pickle '%s' objects", base->tp_name);
        return NULL;
    }
    PyErr_Format(PyExc_TypeError, "cannot pickle '%s' objects", type->tp_name);
    return NULL;
}

static PyTypeObject *c_base(PyTypeObject *type)
{
    while(is_pyclass(type)) {
        type = type->tp_base;
    }
    return type;
}

static PyTypeObject *type_of_kind(const struct kind *kind)
{
    return s_kind_types[kind - s_kinds];
}

static void *member_addr(PyObject *obj, const PyMemberDef *mp)
{
    char *addr = (char*)obj + mp->offset;
    if(mp->flags & _Py_AFTER_ITEMS)
        addr += _Py_SIZE_ROUND_UP(Py_SIZE(obj) * Py_TYPE(obj)->tp_itemsize, SIZEOF_VOID_P);
    return addr;
}

static bool hashes_by_address(PyTypeObject *type)
{
    return type->tp_hash == PyObject_GenericHash && type->tp_richcompare == PyBaseObject_Type.tp_richcompare;
}

/* 0 if the key can be hashed before the rest is read, 1 if only after, 2 if a script's
 * code does it
 */
static int key_class(PyObject *key)
{
    PyTypeObject *type = Py_TYPE(key);
    if(type == &PyUnicode_Type || type == &PyLong_Type || type == &PyBytes_Type || type == &PyFloat_Type
    || type == &PyBool_Type || type == &PyComplex_Type || key == Py_None)
        return 0;
    if(hashes_by_address(type))
        return 0;
    if(is_pyclass(type) && type->tp_hash != c_base(type)->tp_hash)
        return 2;
    return 1;
}

static bool corrupt(struct lod *l, const char *what)
{
    if(!l->failed && !PyErr_Occurred())
        PyErr_Format(PyExc_RuntimeError, "Corrupted pickle stream: %s", what);
    l->failed = true;
    return false;
}

/* WRITING ------------------------------------------------------------------*/

static bool w_block(struct sav *s)
{
    if(s->mode != SAV_STREAM) {
        s->digest = (s->digest ^ checksum(s->buf, s->len)) * 0xff51afd7ed558ccdull;
        s->digest ^= s->digest >> 29;
        s->len = 0;
        return true;
    }
    uint32_t head[2] = {(uint32_t)s->len, checksum(s->buf, s->len)};
    if(!SDL_RWwrite(s->stream, head, sizeof(head), 1)
    || (s->len && !SDL_RWwrite(s->stream, s->buf, s->len, 1))) {
        PyErr_SetString(PyExc_RuntimeError, "Could not write to the stream");
        return false;
    }
    s->len = 0;
    return true;
}

static bool w_raw(struct sav *s, const void *data, size_t len)
{
    const unsigned char *from = data;
    while(len > 0) {
        size_t part = BLOCK_SIZE - s->len;
        part = part < len ? part : len;
        memcpy(s->buf + s->len, from, part);
        s->len += part;
        from += part;
        len -= part;
        if(s->len == BLOCK_SIZE)
            CHK(w_block(s));
    }
    return true;
}

static bool w_byte(struct sav *s, int byte)
{
    s->buf[s->len++] = (unsigned char)byte;
    return s->len < BLOCK_SIZE || w_block(s);
}

static bool w_uint(struct sav *s, uint64_t val)
{
    while(val >= 0x80) {
        CHK(w_byte(s, (val & 0x7f) | 0x80));
        val >>= 7;
    }
    return w_byte(s, val);
}

static bool w_int(struct sav *s, int64_t val)
{
    return w_uint(s, ((uint64_t)val << 1) ^ (uint64_t)(val >> 63));
}

static bool w_data(struct sav *s, const void *data, size_t len)
{
    return w_uint(s, len) && w_raw(s, data, len);
}

/* READING ------------------------------------------------------------------*/

static bool r_block(struct lod *l)
{
    uint32_t head[2];
    if(l->ended)
        return corrupt(l, "it goes on past its end");
    if(!SDL_RWread(l->stream, head, sizeof(head), 1))
        return corrupt(l, "it is cut short");
    if(head[0] > BLOCK_SIZE)
        return corrupt(l, "the length of a block is wrong");
    if(head[0] && !SDL_RWread(l->stream, l->buf, head[0], 1))
        return corrupt(l, "it is cut short");
    if(checksum(l->buf, head[0]) != head[1])
        return corrupt(l, "the checksum of a block is wrong");
    l->len = head[0];
    l->pos = 0;
    l->ended = (head[0] == 0);
    return true;
}

static bool r_raw(struct lod *l, void *out, size_t len)
{
    unsigned char *to = out;
    CHK(!l->failed);
    while(len > 0) {
        if(l->pos == l->len) {
            CHK(r_block(l));
            continue;
        }
        size_t part = l->len - l->pos;
        part = part < len ? part : len;
        memcpy(to, l->buf + l->pos, part);
        l->pos += part;
        to += part;
        len -= part;
    }
    return true;
}

/* The readers of numbers give 0 once the stream has failed: 'l->failed' tells */
static int r_byte(struct lod *l)
{
    if(l->pos < l->len && !l->failed)
        return l->buf[l->pos++];
    unsigned char ret = 0;
    return r_raw(l, &ret, 1) ? ret : 0;
}

static uint64_t r_uint(struct lod *l)
{
    uint64_t ret = 0;
    for(int shift = 0; shift < 64; shift += 7) {
        int byte = r_byte(l);
        ret |= (uint64_t)(byte & 0x7f) << shift;
        if(!(byte & 0x80))
            return ret;
    }
    corrupt(l, "a number is too long");
    return 0;
}

static int64_t r_int(struct lod *l)
{
    uint64_t val = r_uint(l);
    return (int64_t)(val >> 1) ^ -(int64_t)(val & 1);
}

/* A count of things that take 'size' bytes each once they are loaded */
static Py_ssize_t r_count(struct lod *l, size_t size)
{
    uint64_t ret = r_uint(l);
    if(ret > (uint64_t)PY_SSIZE_T_MAX / 4 / size) {
        corrupt(l, "a count is out of range");
        return 0;
    }
    return ret;
}

static PyObject *r_bytes(struct lod *l)
{
    Py_ssize_t len = r_count(l, 1);
    CHK_NULL(!l->failed);
    PyObject *ret = PyBytes_FromStringAndSize(NULL, len);
    if(ret && !r_raw(l, PyBytes_AS_STRING(ret), len))
        Py_CLEAR(ret);
    return ret;
}

/* THE MEMO -----------------------------------------------------------------*/

static bool s_memoise(struct sav *s, PyObject *obj, int state)
{
    size_t idx = vec_size(&s->objs);
    CHK(grow_state(&s->state, &s->state_cap, idx + 1));
    CHK(push(&s->objs, obj));
    Py_INCREF(obj);
    s->state[idx] = state;
    if(idx >= s->parents_cap) {
        uint32_t *next = PF_REALLOC(s->parents, s->state_cap * sizeof(uint32_t));
        if(!next) {
            PyErr_NoMemory();
            return false;
        }
        s->parents = next;
        s->parents_cap = s->state_cap;
    }
    s->parents[idx] = s->current;
    return insert(s->memo, obj, idx);
}

/* Takes over a reference */
static bool l_memoise(struct lod *l, PyObject *obj, const struct kind *kind, int state)
{
    size_t idx = vec_size(&l->objs);
    size_t cap = l->state_cap;
    if(!grow_state(&l->state, &l->state_cap, idx + 1)) {
        Py_DECREF(obj);
        return false;
    }
    if(cap != l->state_cap) {
        const struct kind **next = PF_REALLOC(l->kinds, l->state_cap * sizeof(l->kinds[0]));
        if(!next) {
            l->state_cap = cap;
            Py_DECREF(obj);
            PyErr_NoMemory();
            return false;
        }
        l->kinds = next;
    }
    if(!push(&l->objs, obj)) {
        Py_DECREF(obj);
        return false;
    }
    l->state[idx] = state;
    l->kinds[idx] = kind;
    return true;
}

static struct pend *l_pend(struct lod *l, enum pend_what what, PyObject *obj)
{
    if(l->npend == l->pend_cap) {
        size_t ncap = l->pend_cap ? l->pend_cap * 2 : 64;
        struct pend *next = PF_REALLOC(l->pend, ncap * sizeof(struct pend));
        if(!next) {
            PyErr_NoMemory();
            return NULL;
        }
        l->pend = next;
        l->pend_cap = ncap;
    }
    struct pend *ret = &l->pend[l->npend++];
    *ret = (struct pend){.what = what, .obj = obj};
    return ret;
}

/* Reads 'n' references into an array which the pending work owns */
static bool l_items(struct lod *l, PyObject ***out, Py_ssize_t n)
{
    PyObject **items = NULL;
    Py_ssize_t cap = 0;
    for(Py_ssize_t i = 0; i < n; i++) {
        /* Grown as it is read, for the count may be wrong */
        if(i == cap) {
            cap = cap ? cap * 2 : (n < 64 ? n : 64);
            PyObject **next = PF_REALLOC(items, cap * sizeof(PyObject*));
            if(!next) {
                PF_FREE(items);
                PyErr_NoMemory();
                return false;
            }
            items = next;
        }
        if(!l_ref(l, &items[i])) {
            PF_FREE(items);
            return false;
        }
    }
    *out = items;
    return true;
}

/* SAVING -------------------------------------------------------------------*/

static struct named *named_of(PyObject *obj, bool session)
{
    uint32_t idx;
    if(!lookup(s_named_of, obj, &idx) || (s_named[idx].session && !session))
        return NULL;
    return &s_named[idx];
}

static bool s_str(struct sav *s, PyObject *str)
{
    int kind = PyUnicode_KIND(str);
    CHK(w_byte(s, PyUnicode_CHECK_INTERNED(str) ? OP_STR_INTERNED : OP_STR));
    CHK(w_uint(s, ((uint64_t)PyUnicode_GET_LENGTH(str) << 2) | (kind >> 1)));
    return w_raw(s, PyUnicode_DATA(str), PyUnicode_GET_LENGTH(str) * kind);
}

static bool s_int(struct sav *s, PyObject *obj)
{
    int overflow;
    long long val = PyLong_AsLongLongAndOverflow(obj, &overflow);
    if(!overflow) {
        bool small = val >= SMALL_MIN && val <= SMALL_MAX;
        CHK(w_byte(s, small ? OP_SMALL : OP_INT));
        CHK(w_int(s, val));
        return small || s_memoise(s, obj, DONE);
    }
    Py_ssize_t len = PyLong_AsNativeBytes(obj, NULL, 0, Py_ASNATIVEBYTES_LITTLE_ENDIAN);
    CHK(len > 0);
    unsigned char *data = PF_MALLOC(len);
    if(!data) {
        PyErr_NoMemory();
        return false;
    }
    PyLong_AsNativeBytes(obj, data, len, Py_ASNATIVEBYTES_LITTLE_ENDIAN);
    bool ret = w_byte(s, OP_BIGINT) && w_data(s, data, len) && s_memoise(s, obj, DONE);
    PF_FREE(data);
    return ret;
}

static int visit_owner(PyObject *obj, void *arg)
{
    struct sav *s = arg;
    if(!PyType_Check(obj) || !is_pyclass((PyTypeObject*)obj) || !((PyTypeObject*)obj)->tp_dict)
        return 1;
    if(!insert(s->dict_owners, ((PyTypeObject*)obj)->tp_dict, vec_size(&s->owners))
    || !push(&s->owners, obj))
        return 0;
    return 1;
}

static bool has_key(PyObject *dict, const char *name)
{
    PyObject *key = PyUnicode_InternFromString(name);
    bool ret = key && PyDict_Contains(dict, key) == 1;
    Py_XDECREF(key);
    return ret;
}

/* A class's own dict can be met before the class, as in the cell __classdict__ of a
 * function that evaluates annotations. It is part of the class
 */
static bool s_owner_of_dict(struct sav *s, PyObject *dict, PyObject **out)
{
    *out = NULL;
    /* type.__new__ sees to these two, and a module has __name__ as well */
    if(!has_key(dict, "__module__") || !has_key(dict, "__doc__") || has_key(dict, "__name__"))
        return !PyErr_Occurred();

    if(!s->dict_owners) {
        s->dict_owners = kh_init(ptr);
        if(!s->dict_owners) {
            PyErr_NoMemory();
            return false;
        }
        PyUnstable_GC_VisitObjects(visit_owner, s);
        CHK(!PyErr_Occurred());
    }
    uint32_t idx;
    if(lookup(s->dict_owners, dict, &idx))
        *out = vec_AT(&s->owners, idx);
    return true;
}

static bool s_type_shell(struct sav *s, PyTypeObject *type)
{
    PyHeapTypeObject *ht = (PyHeapTypeObject*)type;
    if(!is_pyclass(type)) {
        PyErr_Format(PyExc_TypeError, "cannot pickle the type '%s'", type->tp_name);
        return false;
    }
    CHK(w_byte(s, OP_TYPE));
    CHK(s_ref(s, (PyObject*)Py_TYPE(type)));
    CHK(s_ref(s, ht->ht_name));

    Py_ssize_t nbases = PyTuple_GET_SIZE(type->tp_bases);
    CHK(w_uint(s, nbases));
    for(Py_ssize_t i = 0; i < nbases; i++) {
        CHK(s_ref(s, PyTuple_GET_ITEM(type->tp_bases, i)));
    }
    Py_ssize_t nslots = ht->ht_slots ? PyTuple_GET_SIZE(ht->ht_slots) : 0;
    PyTypeObject *base = type->tp_base;
    bool dict = type->tp_dictoffset && !base->tp_dictoffset, weak = type->tp_weaklistoffset && !base->tp_weaklistoffset;
    /* A class that states slots takes what it has not from its other bases, one that does not may lack it */
    bool plain = nslots == 0 && dict == !base->tp_dictoffset && weak == (!base->tp_weaklistoffset && !base->tp_itemsize);
    CHK(w_byte(s, dict | weak << 1 | plain << 2));

    CHK(w_uint(s, nslots));
    for(Py_ssize_t i = 0; i < nslots; i++) {
        CHK(s_ref(s, PyTuple_GET_ITEM(ht->ht_slots, i)));
    }
    /* The places of the instances' attributes. Of a class with many instances, which all
     * exist before the first gets its attributes, there would be no room left for them */
    PyDictKeysObject *keys = type->tp_flags & Py_TPFLAGS_INLINE_VALUES ? ht->ht_cached_keys : NULL;
    Py_ssize_t nkeys = keys ? keys->dk_nentries : 0;
    CHK(w_uint(s, nkeys));
    for(Py_ssize_t i = 0; i < nkeys; i++) {
        CHK(s_ref(s, DK_UNICODE_ENTRIES(keys)[i].me_key));
    }

    return s_memoise(s, (PyObject*)type, QUEUED) && s_memoise(s, type->tp_dict, DONE);
}

static bool s_type_fill(struct sav *s, PyObject *obj)
{
    PyTypeObject *type = (PyTypeObject*)obj;
    PyHeapTypeObject *ht = (PyHeapTypeObject*)type;

    CHK(w_uint(s, PyDict_GET_SIZE(type->tp_dict)));
    Py_ssize_t pos = 0;
    PyObject *key, *value;
    while(PyDict_Next(type->tp_dict, &pos, &key, &value)) {
        CHK(s_ref(s, key));
        CHK(s_ref(s, value));
    }
    CHK(s_ref(s, type->tp_bases));
    CHK(s_ref(s, type->tp_mro));
    CHK(s_ref(s, ht->ht_qualname));
    CHK(w_uint(s, type->tp_flags & (Py_TPFLAGS_IS_ABSTRACT | Py_TPFLAGS_SEQUENCE | Py_TPFLAGS_MAPPING)));
    CHK(w_byte(s, type->tp_doc != NULL));
    return !type->tp_doc || w_data(s, type->tp_doc, strlen(type->tp_doc));
}

static bool ctx_pickle_obj(void *ctx, PyObject *obj, struct SDL_RWops *stream)
{
    struct sav *s = ctx;
    if(s->customs == 0 || stream != s->stream) {
        PyErr_SetString(PyExc_RuntimeError, "Objects are pickled only from within __pickle__ and into its stream");
        return false;
    }
    CHK(w_byte(s, 1));
    return s_full(s, obj);
}

static void ctx_deferred_free(void *ctx, PyObject *obj)
{
    struct sav *s = ctx;
    if(!vec_pobj_push(&s->owned, obj))
        assert(0);
}

static bool s_custom_shell(struct sav *s, PyObject *obj)
{
    /* The C type's own method, not one that a script has put over it */
    PyTypeObject *base = c_base(Py_TYPE(obj));
    PyObject *name = PyUnicode_InternFromString("__pickle__");
    CHK(name);
    PyObject *method = Py_XNewRef(_PyType_Lookup(base, name));
    Py_DECREF(name);
    if(!method) {
        PyErr_Format(PyExc_TypeError, "cannot pickle '%s' objects", base->tp_name);
        return false;
    }
    PyObject *args = PyTuple_Pack(1, obj);
    s->customs++;
    PyObject *ret = args ? PyObject_Call(method, args, s->kwargs) : NULL;
    s->customs--;
    Py_XDECREF(args);
    Py_DECREF(method);
    CHK(ret);
    if(!PyBytes_Check(ret)) {
        PyErr_Format(PyExc_TypeError, "'%s.__pickle__' did not give bytes", base->tp_name);
        Py_DECREF(ret);
        return false;
    }
    bool status = w_byte(s, 0) && w_data(s, PyBytes_AS_STRING(ret), PyBytes_GET_SIZE(ret));
    Py_DECREF(ret);
    return status;
}

static bool s_shell(struct sav *s, PyObject *obj)
{
    PyTypeObject *type = Py_TYPE(obj);

    struct named *named = named_of(obj, s->session);
    if(named) {
        Py_ssize_t len;
        const char *name = PyUnicode_AsUTF8AndSize(named->name, &len);
        CHK(name && w_byte(s, OP_NAME) && w_data(s, name, len));
        return s_memoise(s, obj, s->session && named->fill != FILL_NONE ? QUEUED : DONE);
    }
    if(PyDict_CheckExact(obj)) {
        PyObject *owner;
        CHK(s_owner_of_dict(s, obj, &owner));
        if(owner) {
            /* Writes the class before the dict, whose index it brings along */
            CHK(w_byte(s, OP_NEW) && w_uint(s, UINT8_MAX));
            CHK(s_ref(s, owner));
            uint32_t idx;
            if(!lookup(s->memo, obj, &idx) || idx == IN_PROGRESS) {
                PyErr_SetString(PyExc_RuntimeError, "A class's dictionary changed during the save");
                return false;
            }
            return w_uint(s, idx);
        }
    }

    /* What the shell needs must not lead back to it */
    CHK(insert(s->memo, obj, IN_PROGRESS));

    if(PyType_Check(obj))
        return s_type_shell(s, (PyTypeObject*)obj);

    const struct kind *kind = kind_of(type);
    CHK(kind);
    if(kind == &s_custom_kind) {
        CHK(w_byte(s, OP_CUSTOM) && s_ref(s, (PyObject*)type));
        CHK(s_custom_shell(s, obj));
        return s_memoise(s, obj, type->tp_flags & Py_TPFLAGS_HEAPTYPE ? QUEUED : DONE);
    }
    if(type == type_of_kind(kind)) {
        CHK(w_byte(s, OP_NEW) && w_uint(s, kind - s_kinds));
    }else{
        CHK(w_byte(s, OP_NEW_SUB) && w_uint(s, kind - s_kinds) && s_ref(s, (PyObject*)type));
    }
    CHK(!kind->save_shell || kind->save_shell(s, obj));
    return s_memoise(s, obj, kind->leaf && type == type_of_kind(kind) ? DONE : QUEUED);
}

static bool s_ref(struct sav *s, PyObject *obj)
{
    if(s->mode == SAV_NAME)
        return name_child(s, obj);
    if(s->mode == SAV_DIGEST)
        return s_digest_ref(s, obj);
    if(!obj)
        return w_byte(s, OP_NULL);
    if(obj == Py_None)
        return w_byte(s, OP_NONE);
    if(PyBool_Check(obj))
        return w_byte(s, obj == Py_True ? OP_TRUE : OP_FALSE);

    uint32_t idx;
    if(lookup(s->memo, obj, &idx)) {
        if(idx != IN_PROGRESS)
            return w_byte(s, OP_GET) && w_uint(s, idx);
        PyErr_Format(PyExc_RuntimeError, "cannot pickle a '%s' object that is needed to make itself",
            Py_TYPE(obj)->tp_name);
        return false;
    }

    PyTypeObject *type = Py_TYPE(obj);
    if(type == &PyUnicode_Type)
        return s_str(s, obj) && s_memoise(s, obj, DONE);
    if(type == &PyLong_Type)
        return s_int(s, obj);
    if(type == &PyFloat_Type) {
        double val = PyFloat_AS_DOUBLE(obj);
        return w_byte(s, OP_FLOAT) && w_raw(s, &val, sizeof(val)) && s_memoise(s, obj, DONE);
    }
    if(type == &PyBytes_Type)
        return w_byte(s, OP_BYTES) && w_data(s, PyBytes_AS_STRING(obj), PyBytes_GET_SIZE(obj))
            && s_memoise(s, obj, DONE);
    if(type == &PyComplex_Type) {
        Py_complex val = ((PyComplexObject*)obj)->cval;
        return w_byte(s, OP_COMPLEX) && w_raw(s, &val, sizeof(val)) && s_memoise(s, obj, DONE);
    }

    CHK(!Py_EnterRecursiveCall(" while pickling an object"));
    bool ret = s_shell(s, obj);
    Py_LeaveRecursiveCall();
    return ret;
}

/* As 's_ref', with the contents of an exact tuple or dict along with it. What is in it
 * is not completed in turn
 */
static bool s_full(struct sav *s, PyObject *obj)
{
    CHK(s_ref(s, obj));
    if(s->mode != SAV_STREAM || !obj || !(PyTuple_CheckExact(obj) || PyDict_CheckExact(obj)))
        return true;
    uint32_t idx;
    if(!lookup(s->memo, obj, &idx) || s->state[idx] == DONE)
        return w_byte(s, 0);
    return w_byte(s, 1) && s_fill(s, idx);
}

static bool s_fields(struct sav *s, PyObject *obj, const struct field *fields)
{
    for(const struct field *f = fields; f && f->size; f++) {
        char *at = (char*)obj + f->offset;
        switch(f->code) {
        case F_OBJ:
        case F_OPT:
            CHK(s_ref(s, *(PyObject**)at));
            break;
        case F_SSIZE:   CHK(w_int(s, *(Py_ssize_t*)at)); break;
        case F_LONG:    CHK(w_int(s, *(long*)at)); break;
        case F_INT:     CHK(w_int(s, *(int*)at)); break;
        case F_CHAR:    CHK(w_int(s, *(char*)at)); break;
        case F_BOOL:    CHK(w_byte(s, *(bool*)at)); break;
        case F_FUNC:    CHK(w_byte(s, *(void**)at != NULL)); break;
        case F_MODSTATE:break;
        case F_RAW:     CHK(w_raw(s, at, f->size)); break;
        }
    }
    return true;
}

static bool s_slots(struct sav *s, PyObject *obj)
{
    for(PyTypeObject *type = Py_TYPE(obj); type; type = type->tp_base) {
        if(!is_pyclass(type))
            continue;
        PyMemberDef *mp = _PyHeapType_GET_MEMBERS((PyHeapTypeObject*)type);
        for(Py_ssize_t i = 0; i < Py_SIZE(type); i++, mp++) {
            CHK(s_ref(s, *(PyObject**)member_addr(obj, mp)));
        }
    }
    return true;
}

enum{ ATTRS_NONE, ATTRS_DICT, ATTRS_INLINE };

static bool s_attrs(struct sav *s, PyObject *obj)
{
    if(!(Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_DICT))
        return true;
    PyObject *dict = (PyObject*)_PyObject_GetManagedDict(obj);
    if(dict)
        return w_byte(s, ATTRS_DICT) && s_ref(s, dict);
    if(!(Py_TYPE(obj)->tp_flags & Py_TPFLAGS_INLINE_VALUES) || !_PyObject_InlineValues(obj)->valid)
        return w_byte(s, ATTRS_NONE);

    PyDictValues *values = _PyObject_InlineValues(obj);
    PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(((PyHeapTypeObject*)Py_TYPE(obj))->ht_cached_keys);
    const uint8_t *order = get_insertion_order_array(values);
    CHK(w_byte(s, ATTRS_INLINE) && w_uint(s, values->size));
    for(int i = 0; i < values->size; i++) {
        CHK(s_ref(s, entries[order[i]].me_key));
        CHK(s_ref(s, values->values[order[i]]));
    }
    return true;
}

static bool is_last_error(PyObject *key)
{
    return PyUnicode_Check(key)
        && (PyUnicode_EqualToUTF8(key, "last_exc") || PyUnicode_EqualToUTF8(key, "last_type")
         || PyUnicode_EqualToUTF8(key, "last_value") || PyUnicode_EqualToUTF8(key, "last_traceback"));
}

/* The contents of an object that is written by name, in a session */
static bool s_named_fill(struct sav *s, struct named *named)
{
    PyObject *obj = named->obj;
    CHK(w_byte(s, named->fill));
    if(named->fill == FILL_MODULE)
        return s_ref(s, ((PyModuleObject*)obj)->md_dict);
    if(named->fill == FILL_FIELDS)
        return s_fields(s, obj, kind_of(Py_TYPE(obj))->fields) && s_slots(s, obj) && s_attrs(s, obj);

    /* The finders kept here hold the times of folders on this machine's disk */
    if(PyUnicode_EqualToUTF8(named->name, "sys.path_importer_cache"))
        return w_byte(s, 0);
    CHK(w_byte(s, 1));

    Py_ssize_t pos = 0;
    PyObject *key, *value;
    if(named->fill == FILL_LIST) {
        CHK(w_uint(s, PyList_GET_SIZE(obj)));
        for(Py_ssize_t i = 0; i < PyList_GET_SIZE(obj); i++) {
            CHK(s_ref(s, PyList_GET_ITEM(obj, i)));
        }
        return true;
    }
    if(named->fill == FILL_SET) {
        Py_hash_t hash;
        CHK(w_uint(s, PySet_GET_SIZE(obj)));
        while(_PySet_NextEntry(obj, &pos, &key, &hash)) {
            CHK(s_ref(s, key));
        }
        return true;
    }
    if(named->fill == FILL_TYPE)
        obj = ((PyTypeObject*)obj)->tp_dict;

    /* What the interpreter kept of the last error it printed is no state of the scripts, and
     * would hold the frames of that time
     */
    bool sys = PyUnicode_EqualToUTF8(named->name, "sys.__dict__");
    Py_ssize_t n = PyDict_GET_SIZE(obj);
    while(sys && PyDict_Next(obj, &pos, &key, &value)) {
        n -= is_last_error(key);
    }
    CHK(w_uint(s, n));
    pos = 0;
    while(PyDict_Next(obj, &pos, &key, &value)) {
        if(sys && is_last_error(key))
            continue;
        CHK(s_ref(s, key));
        CHK(s_ref(s, value));
    }
    return true;
}

static bool s_contents(struct sav *s, PyObject *obj)
{
    struct named *named = named_of(obj, s->session);
    if(named)
        return s_named_fill(s, named);
    if(PyType_Check(obj))
        return s_type_fill(s, obj);

    const struct kind *kind = kind_of(Py_TYPE(obj));
    CHK(kind);
    CHK(s_fields(s, obj, kind->fields));
    CHK(!kind->save_fill || kind->save_fill(s, obj));
    return s_slots(s, obj) && s_attrs(s, obj);
}

static bool s_fill(struct sav *s, uint32_t idx)
{
    uint32_t outer = s->current;
    s->state[idx] = DONE;
    s->current = idx;
    CHK(s_contents(s, vec_AT(&s->objs, idx)));
    s->current = outer;
    return true;
}

/* LOADING ------------------------------------------------------------------*/

static PyObject *str_of(struct lod *l, int kind, const void *data, size_t len)
{
    for(size_t i = 0; kind == 4 && i < len; i++) {
        if(((const uint32_t*)data)[i] > 0x10ffff) {
            corrupt(l, "a string has a character that is none");
            return NULL;
        }
    }
    return PyUnicode_FromKindAndData(kind, data, len);
}

static PyObject *l_str(struct lod *l, bool interned)
{
    uint64_t head = r_uint(l);
    int kind = (head & 3) == 2 ? 4 : (head & 3) + 1;
    size_t len = head >> 2;
    if((head & 3) == 3 || len > (size_t)PY_SSIZE_T_MAX / 4)
        corrupt(l, "a string's length is wrong");
    CHK_NULL(!l->failed);

    PyObject *ret;
    _Alignas(uint32_t) unsigned char local[256];
    if(len * kind <= sizeof(local)) {
        CHK_NULL(r_raw(l, local, len * kind));
        ret = str_of(l, kind, local, len);
    }else{
        unsigned char *data = PF_MALLOC(len * kind);
        if(!data)
            return PyErr_NoMemory();
        ret = r_raw(l, data, len * kind) ? str_of(l, kind, data, len) : NULL;
        PF_FREE(data);
    }
    if(ret && interned)
        _PyUnicode_InternMortal(PyInterpreterState_Get(), &ret);
    return ret;
}

static PyObject *l_name(struct lod *l)
{
    PyObject *bytes = r_bytes(l);
    CHK_NULL(bytes);
    PyObject *name = PyUnicode_DecodeUTF8(PyBytes_AS_STRING(bytes), PyBytes_GET_SIZE(bytes), NULL);
    Py_DECREF(bytes);
    CHK_NULL(name);
    PyObject *ret = PyDict_GetItemWithError(s_by_name, name);
    if(!ret && !PyErr_Occurred())
        PyErr_Format(PyExc_RuntimeError, "The saved '%U' is not in this interpreter", name);
    Py_DECREF(name);
    return Py_XNewRef(ret);
}

/* type.__new__ calls the __init_subclass__ of the bases. Those that scripts made have
 * none yet, for their contents come at the end; this keeps it from those of the
 * standard library
 */
static bool hide_init_subclass(PyObject *bases, PyObject *hidden, bool restore)
{
    PyObject *name = PyUnicode_InternFromString("__init_subclass__");
    CHK(name);
    bool ret = true;
    if(restore) {
        for(Py_ssize_t i = 0; i < PyList_GET_SIZE(hidden); i += 2) {
            PyTypeObject *type = (PyTypeObject*)PyList_GET_ITEM(hidden, i);
            ret = ret && !PyDict_SetItem(type->tp_dict, name, PyList_GET_ITEM(hidden, i + 1));
            PyType_Modified(type);
        }
        Py_DECREF(name);
        return ret;
    }
    for(Py_ssize_t i = 0; ret && i < PyTuple_GET_SIZE(bases); i++) {
        PyObject *mro = ((PyTypeObject*)PyTuple_GET_ITEM(bases, i))->tp_mro;
        for(Py_ssize_t j = 0; ret && j < PyTuple_GET_SIZE(mro); j++) {
            PyTypeObject *type = (PyTypeObject*)PyTuple_GET_ITEM(mro, j);
            if(!(type->tp_flags & Py_TPFLAGS_HEAPTYPE))
                continue;
            PyObject *was = PyDict_GetItemWithError(type->tp_dict, name);
            if(!was || was == s_no_init_subclass)
                continue;
            ret = !PyList_Append(hidden, (PyObject*)type) && !PyList_Append(hidden, was)
               && !PyDict_SetItem(type->tp_dict, name, s_no_init_subclass);
            PyType_Modified(type);
        }
    }
    Py_DECREF(name);
    return ret;
}

static bool append_str(PyObject *list, const char *str)
{
    PyObject *obj = PyUnicode_FromString(str);
    bool ret = obj && !PyList_Append(list, obj);
    Py_XDECREF(obj);
    return ret;
}

static bool l_type_shell(struct lod *l)
{
    PyObject *meta = l_obj(l);
    PyObject *name = meta ? l_obj(l) : NULL;
    CHK(name);
    if(!PyType_Check(meta) || !PyType_IsSubtype((PyTypeObject*)meta, &PyType_Type) || !PyUnicode_Check(name))
        return corrupt(l, "a class is not one");

    Py_ssize_t n = r_count(l, 8);
    PyObject *type = NULL, *slots = NULL, *attrs = NULL, *ns = NULL, *hidden = NULL, *args = NULL;
    PyObject *bases = l->failed || n > INT16_MAX ? NULL : PyTuple_New(n);
    if(!bases)
        return corrupt(l, "a class has too many bases");
    for(Py_ssize_t i = 0; i < n; i++) {
        PyObject *base = l_obj(l);
        if(!base || !PyType_Check(base)) {
            corrupt(l, "a base is not a class");
            goto out;
        }
        PyTuple_SET_ITEM(bases, i, Py_NewRef(base));
    }
    int extra = r_byte(l);
    n = r_count(l, 8);
    slots = PyList_New(0);
    if(!slots)
        goto out;
    for(Py_ssize_t i = 0; i < n; i++) {
        PyObject *slot = l_obj(l);
        if(!slot || PyList_Append(slots, slot))
            goto out;
    }
    if(((extra & 1) && !append_str(slots, "__dict__")) || ((extra & 2) && !append_str(slots, "__weakref__")))
        goto out;
    n = r_count(l, 8);
    attrs = l->failed ? NULL : PyTuple_New(n);
    if(!attrs)
        goto out;
    for(Py_ssize_t i = 0; i < n; i++) {
        PyObject *attr = l_obj(l);
        if(!attr || !PyUnicode_CheckExact(attr)) {
            corrupt(l, "the attributes of a class are not names");
            goto out;
        }
        /* A name whose hash is not known yet gets no place */
        if(PyObject_Hash(attr) == -1)
            goto out;
        PyTuple_SET_ITEM(attrs, i, Py_NewRef(attr));
    }

    /* The interpreter gives these names their places; the class's own tuple comes with its contents */
    ns = Py_BuildValue("{sO}", "__module__", name);
    if(!ns || (!(extra & 4) && PyDict_SetItemString(ns, "__slots__", slots)) 
    || (n > 0 && PyDict_SetItemString(ns, "__static_attributes__", attrs)))
        goto out;
    hidden = PyList_New(0);
    args = PyTuple_Pack(3, name, bases, ns);
    if(!hidden || !args)
        goto out;
    if(hide_init_subclass(bases, hidden, false))
        type = PyType_Type.tp_new((PyTypeObject*)meta, args, NULL);
    PyObject *exc = PyErr_GetRaisedException();
    if(!hide_init_subclass(NULL, hidden, true))
        Py_CLEAR(type);
    if(exc)
        PyErr_SetRaisedException(exc);
out:
    Py_XDECREF(args);
    Py_XDECREF(hidden);
    Py_XDECREF(ns);
    Py_XDECREF(attrs);
    Py_XDECREF(slots);
    Py_DECREF(bases);
    CHK(type);
    PyObject *dict = Py_NewRef(((PyTypeObject*)type)->tp_dict);
    if(!l_memoise(l, type, &s_type_kind, QUEUED)) {
        Py_DECREF(dict);
        return false;
    }
    return l_memoise(l, dict, NULL, DONE);
}

static bool l_type_fill(struct lod *l, PyObject *type)
{
    Py_ssize_t n = r_count(l, 16);
    CHK(!l->failed);
    size_t at = l->npend;
    CHK(l_pend(l, PEND_TYPE, type));
    PyObject **items;
    CHK(l_items(l, &items, n * 2 + 3));
    struct pend *p = &l->pend[at];
    p->items = items;
    p->nitems = n * 2 + 3;
    p->a = r_uint(l);
    if(r_byte(l)) {
        PyObject *doc = r_bytes(l);
        CHK(doc);
        /* The type frees it with the interpreter's allocator */
        char *copy = PyMem_Malloc(PyBytes_GET_SIZE(doc) + 1);
        if(copy)
            memcpy(copy, PyBytes_AS_STRING(doc), PyBytes_GET_SIZE(doc) + 1);
        Py_DECREF(doc);
        PyMem_Free((void*)((PyTypeObject*)type)->tp_doc);
        ((PyTypeObject*)type)->tp_doc = copy;
    }
    return !l->failed;
}

static bool l_custom_shell(struct lod *l)
{
    PyObject *type = l_obj(l);
    CHK(type);
    if(!PyType_Check(type))
        return corrupt(l, "a type is not one");

    /* The objects given are on a stack of this call's own, for it may nest */
    vec_pobj_t stack;
    vec_pobj_init(&stack);
    PyObject *bytes = NULL, *method = NULL, *descr = NULL, *args = NULL, *ret = NULL;
    while(r_byte(l) == 1) {
        PyObject *obj = l_full(l);
        if(l->failed || !push(&stack, Py_XNewRef(obj)))
            goto out;
    }
    if(l->failed || !(bytes = r_bytes(l)))
        goto out;
    PyObject *name = PyUnicode_InternFromString("__unpickle__");
    if(!name)
        goto out;
    descr = Py_XNewRef(_PyType_Lookup(c_base((PyTypeObject*)type), name));
    Py_DECREF(name);
    if(!descr || !Py_TYPE(descr)->tp_descr_get) {
        PyErr_Format(PyExc_TypeError, "'%s' cannot be unpickled", ((PyTypeObject*)type)->tp_name);
        goto out;
    }
    method = Py_TYPE(descr)->tp_descr_get(descr, NULL, type);
    args = PyTuple_Pack(1, bytes);
    if(!method || !args)
        goto out;
    vec_pobj_t *outer = l->ctx.stack;
    l->ctx.stack = &stack;
    PyObject *tuple = PyObject_Call(method, args, l->kwargs);
    l->ctx.stack = outer;
    if(tuple && PyTuple_Check(tuple) && PyTuple_GET_SIZE(tuple) >= 1
    && PyObject_TypeCheck(PyTuple_GET_ITEM(tuple, 0), (PyTypeObject*)type)) {
        ret = Py_NewRef(PyTuple_GET_ITEM(tuple, 0));
    }else if(tuple) {
        PyErr_Format(PyExc_TypeError, "'%s.__unpickle__' did not give an instance", ((PyTypeObject*)type)->tp_name);
    }else if(!PyErr_Occurred()) {
        PyErr_Format(PyExc_RuntimeError, "'%s' could not be unpickled", ((PyTypeObject*)type)->tp_name);
    }
    Py_XDECREF(tuple);
out:
    for(size_t i = 0; i < vec_size(&stack); i++) {
        Py_XDECREF(vec_AT(&stack, i));
    }
    vec_pobj_destroy(&stack);
    Py_XDECREF(args);
    Py_XDECREF(method);
    Py_XDECREF(descr);
    Py_XDECREF(bytes);
    CHK(ret);
    return l_memoise(l, ret, &s_custom_kind, ((PyTypeObject*)type)->tp_flags & Py_TPFLAGS_HEAPTYPE ? QUEUED : DONE);
}

static bool l_new(struct lod *l, bool sub, PyObject **out)
{
    uint64_t idx = r_uint(l);
    if(!sub && idx == UINT8_MAX) {
        /* A class's own dictionary: after the class it is in the memo */
        CHK(l_obj(l));
        idx = r_uint(l);
        if(l->failed || idx >= vec_size(&l->objs))
            return corrupt(l, "an index is out of range");
        *out = vec_AT(&l->objs, idx);
        return true;
    }
    size_t nkinds = 0;
    while(s_kinds[nkinds].name) {
        nkinds++;
    }
    if(l->failed || idx >= nkinds || !s_kind_types[idx])
        return corrupt(l, "there is no such kind of object");
    const struct kind *kind = &s_kinds[idx];
    PyTypeObject *type = s_kind_types[idx];
    if(sub) {
        PyObject *obj = l_obj(l);
        CHK(obj);
        if(!PyType_Check(obj) || !PyType_IsSubtype((PyTypeObject*)obj, type))
            return corrupt(l, "an object is of a wrong type");
        type = (PyTypeObject*)obj;
    }
    PyObject *obj = kind->load_shell ? kind->load_shell(l, type) : PyType_GenericAlloc(type, 0);
    if(!obj)
        return corrupt(l, "an object could not be made");
    *out = obj;
    return l_memoise(l, obj, kind, kind->leaf && !sub ? DONE : QUEUED);
}

/* The reference is borrowed from the memo, or is to one of the interpreter's
 * immortal objects
 */
static bool l_ref(struct lod *l, PyObject **out)
{
    PyObject *obj = NULL;
    int op = r_byte(l);
    CHK(!l->failed);
    *out = NULL;

    switch(op) {
    case OP_NULL:   return true;
    case OP_NONE:   *out = Py_None; return true;
    case OP_TRUE:   *out = Py_True; return true;
    case OP_FALSE:  *out = Py_False; return true;
    case OP_GET: {
        uint64_t idx = r_uint(l);
        if(l->failed || idx >= vec_size(&l->objs))
            return corrupt(l, "an index is out of range");
        *out = vec_AT(&l->objs, idx);
        return true;
    }
    case OP_SMALL: {
        int64_t val = r_int(l);
        if(l->failed || val < SMALL_MIN || val > SMALL_MAX)
            return corrupt(l, "a small number is not one");
        *out = PyLong_FromLong(val);
        return true;
    }
    case OP_INT:
        obj = PyLong_FromLongLong(r_int(l));
        break;
    case OP_BIGINT: {
        PyObject *bytes = r_bytes(l);
        if(bytes)
            obj = PyLong_FromNativeBytes(PyBytes_AS_STRING(bytes), PyBytes_GET_SIZE(bytes),
                Py_ASNATIVEBYTES_LITTLE_ENDIAN);
        Py_XDECREF(bytes);
        break;
    }
    case OP_FLOAT: {
        double val = 0;
        if(r_raw(l, &val, sizeof(val)))
            obj = PyFloat_FromDouble(val);
        break;
    }
    case OP_COMPLEX: {
        Py_complex val = {0};
        if(r_raw(l, &val, sizeof(val)))
            obj = PyComplex_FromCComplex(val);
        break;
    }
    case OP_STR:            obj = l_str(l, false); break;
    case OP_STR_INTERNED:   obj = l_str(l, true); break;
    case OP_BYTES:          obj = r_bytes(l); break;
    case OP_NAME: {
        obj = l_name(l);
        if(!obj)
            break;
        *out = obj;
        struct named *named = named_of(obj, true);
        return l_memoise(l, obj, NULL, l->session && named && named->fill != FILL_NONE ? QUEUED : DONE);
    }
    case OP_TYPE:
    case OP_CUSTOM:
    case OP_NEW:
    case OP_NEW_SUB: {
        if(Py_EnterRecursiveCall(" while unpickling an object"))
            break;
        bool ret = (op == OP_TYPE)   ? l_type_shell(l)
                 : (op == OP_CUSTOM) ? l_custom_shell(l)
                                     : l_new(l, op == OP_NEW_SUB, out);
        Py_LeaveRecursiveCall();
        if(!ret)
            break;
        if(op == OP_TYPE)
            *out = vec_AT(&l->objs, vec_size(&l->objs) - 2);
        else if(op == OP_CUSTOM)
            *out = vec_AT(&l->objs, vec_size(&l->objs) - 1);
        return true;
    }
    default:
        return corrupt(l, "there is no such operation");
    }
    if(!obj) {
        return corrupt(l, "an object could not be made");
    }
    *out = obj;
    return l_memoise(l, obj, NULL, DONE) || corrupt(l, "no memory");
}

/* A reference that must not be NULL */
static PyObject *l_obj(struct lod *l)
{
    PyObject *ret;
    if(!l_ref(l, &ret)) {
        corrupt(l, "an object could not be made");
        return NULL;
    }
    if(!ret)
        corrupt(l, "an object is missing");
    return ret;
}

static PyObject *l_full(struct lod *l)
{
    PyObject *ret;
    if(!l_ref(l, &ret)) {
        corrupt(l, "an object could not be made");
        return NULL;
    }
    if(!ret || !(PyTuple_CheckExact(ret) || PyDict_CheckExact(ret)) || !r_byte(l))
        return ret;
    /* Nearly always the last one */
    size_t idx = vec_size(&l->objs);
    while(idx > 0 && vec_AT(&l->objs, idx - 1) != ret) {
        idx--;
    }
    if(idx == 0 || l->state[idx - 1] != QUEUED || !l_fill(l, idx - 1)) {
        corrupt(l, "an object could not be filled");
        return NULL;
    }
    return ret;
}

static bool l_fields(struct lod *l, PyObject *obj, const struct kind *kind)
{
    for(const struct field *f = kind->fields; f && f->size; f++) {
        char *at = (char*)obj + f->offset;
        PyObject *sample = s_kind_samples[kind - s_kinds];
        switch(f->code) {
        case F_OBJ:
        case F_OPT: {
            PyObject *val;
            CHK(l_ref(l, &val));
            if(!val && f->code == F_OBJ)
                return corrupt(l, "an object is missing");
            if(val && f->needs && !PyObject_TypeCheck(val, f->needs))
                return corrupt(l, "an object is of the wrong type");
            Py_XSETREF(*(PyObject**)at, Py_XNewRef(val));
            break;
        }
        case F_SSIZE:   *(Py_ssize_t*)at = r_int(l); break;
        case F_LONG:    *(long*)at = r_int(l); break;
        case F_INT:     *(int*)at = r_int(l); break;
        case F_CHAR:    *(char*)at = r_int(l); break;
        case F_BOOL:    *(bool*)at = r_byte(l); break;
        case F_FUNC:    *(void**)at = r_byte(l) ? *(void**)((char*)sample + f->offset) : NULL; break;
        case F_MODSTATE:*(void**)at = PyType_GetModuleState(type_of_kind(kind)); break;
        case F_RAW:     CHK(r_raw(l, at, f->size)); break;
        }
    }
    return !l->failed;
}

static bool l_slots(struct lod *l, PyObject *obj)
{
    for(PyTypeObject *type = Py_TYPE(obj); type; type = type->tp_base) {
        if(!is_pyclass(type))
            continue;
        PyMemberDef *mp = _PyHeapType_GET_MEMBERS((PyHeapTypeObject*)type);
        for(Py_ssize_t i = 0; i < Py_SIZE(type); i++, mp++) {
            PyObject *val;
            CHK(l_ref(l, &val));
            Py_XSETREF(*(PyObject**)member_addr(obj, mp), Py_XNewRef(val));
        }
    }
    return true;
}

static bool l_set_attr(PyObject *obj, PyObject *name, PyObject *value)
{
    /* The generic setter keeps the value within the instance, but heeds a property of the name */
    PyObject *descr = PyUnicode_CheckExact(name) ? _PyType_Lookup(Py_TYPE(obj), name) : NULL;
    if(PyUnicode_CheckExact(name) && !(descr && Py_TYPE(descr)->tp_descr_set))
        return !PyObject_GenericSetAttr(obj, name, value);
    PyObject **dict = _PyObject_GetDictPtr(obj);
    return dict && *dict && !PyDict_SetItem(*dict, name, value);
}

static bool l_attrs(struct lod *l, PyObject *obj)
{
    if(!(Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_DICT))
        return true;
    PyObject *name, *value;
    switch(r_byte(l)) {
    case ATTRS_NONE:
        return !l->failed;
    case ATTRS_DICT:
        value = l_obj(l);
        return value && !PyObject_GenericSetDict(obj, value, NULL);
    case ATTRS_INLINE:
        for(Py_ssize_t n = r_count(l, 16); n > 0; n--) {
            CHK((name = l_obj(l)) && (value = l_obj(l)));
            if(!PyUnicode_CheckExact(name))
                return corrupt(l, "an attribute's name is not a string");
            CHK(l_set_attr(obj, name, value));
        }
        return !l->failed;
    default:
        return corrupt(l, "there is no such way to keep attributes");
    }
}

static bool l_named_fields(struct lod *l, PyObject *obj)
{
    if(PyFunction_Check(obj)) {
        PyFunctionObject *func = (PyFunctionObject*)obj;
        PyObject *defaults = Py_XNewRef(func->func_defaults), *kwdefaults = Py_XNewRef(func->func_kwdefaults);
        bool ret = l_fields(l, obj, kind_of(Py_TYPE(obj)));
        /* Calls that are specialised to the function go by its version */
        if(func->func_defaults != defaults || func->func_kwdefaults != kwdefaults)
            func->func_version = FUNC_VERSION_CLEARED;
        Py_XDECREF(defaults);
        Py_XDECREF(kwdefaults);
        return ret;
    }
    CHK(l_fields(l, obj, kind_of(Py_TYPE(obj))) && l_slots(l, obj));
    if((Py_TYPE(obj)->tp_flags & Py_TPFLAGS_INLINE_VALUES) && _PyObject_InlineValues(obj)->valid
    && !_PyObject_GetManagedDict(obj)) {
        PyDictValues *values = _PyObject_InlineValues(obj);
        PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(((PyHeapTypeObject*)Py_TYPE(obj))->ht_cached_keys);
        while(values->size > 0) {
            CHK(!PyObject_GenericSetAttr(obj, entries[get_insertion_order_array(values)[values->size - 1]].me_key, NULL));
        }
    }
    return l_attrs(l, obj);
}

static bool l_named_fill(struct lod *l, PyObject *obj)
{
    struct named *named = named_of(obj, true);
    PyObject *dict;
    if(r_byte(l) != (int)named->fill)
        return corrupt(l, "an object of the interpreter is another there");
    if(named->fill == FILL_MODULE)
        return l_ref(l, &dict);
    if(named->fill == FILL_FIELDS)
        return l_named_fields(l, obj);
    if(!r_byte(l))
        return !l->failed;
    size_t at = l->npend;
    bool pairs = named->fill == FILL_DICT || named->fill == FILL_TYPE;
    CHK(l_pend(l, named->fill == FILL_DICT ? PEND_NAMED_DICT
                : named->fill == FILL_LIST ? PEND_NAMED_LIST
                : named->fill == FILL_SET  ? PEND_NAMED_SET : PEND_NAMED_TYPE, obj));
    Py_ssize_t n = r_count(l, 16) * (pairs ? 2 : 1);
    PyObject **items;
    CHK(!l->failed && l_items(l, &items, n));
    l->pend[at].items = items;
    l->pend[at].nitems = n;
    return true;
}

static bool l_fill(struct lod *l, uint32_t idx)
{
    PyObject *obj = vec_AT(&l->objs, idx);
    const struct kind *kind = l->kinds[idx];
    l->state[idx] = DONE;

    if(!kind)
        return l_named_fill(l, obj);
    if(kind == &s_type_kind)
        return l_type_fill(l, obj);
    CHK(kind == &s_custom_kind || l_fields(l, obj, kind));
    CHK(!kind->load_fill || kind->load_fill(l, obj));
    return l_slots(l, obj) && l_attrs(l, obj);
}

/* KINDS: SEQUENCES ---------------------------------------------------------*/

static PyObject *alloc_plain(PyTypeObject *type)
{
    /* Runs the C type's own constructor, which sets up what a zeroed struct lacks */
    PyObject *args = PyTuple_New(0);
    CHK_NULL(args);
    PyObject *ret = c_base(type)->tp_new(type, args, NULL);
    Py_DECREF(args);
    return ret;
}

static bool s_value_shell(struct sav *s, PyObject *obj)
{
    PyObject *val = NULL;
    if(PyLong_Check(obj)) {
        val = _PyLong_Copy((PyLongObject*)obj);
    }else if(PyFloat_Check(obj)) {
        val = PyFloat_FromDouble(PyFloat_AS_DOUBLE(obj));
    }else if(PyComplex_Check(obj)) {
        val = PyComplex_FromCComplex(((PyComplexObject*)obj)->cval);
    }else if(PyUnicode_Check(obj)) {
        val = PyUnicode_FromKindAndData(PyUnicode_KIND(obj), PyUnicode_DATA(obj), PyUnicode_GET_LENGTH(obj));
    }else if(PyBytes_Check(obj)) {
        val = PyBytes_FromStringAndSize(PyBytes_AS_STRING(obj), PyBytes_GET_SIZE(obj));
    }
    CHK(val);
    bool ret = s_ref(s, val);
    Py_DECREF(val);
    return ret;
}

static PyObject *l_value_shell(struct lod *l, PyTypeObject *type)
{
    PyObject *val = l_obj(l);
    CHK_NULL(val);
    PyTypeObject *base = c_base(type);
    if(Py_TYPE(val) != base) {
        corrupt(l, "a value is of a wrong type");
        return NULL;
    }
    PyObject *args = PyTuple_Pack(1, val);
    CHK_NULL(args);
    PyObject *ret = base->tp_new(type, args, NULL);
    Py_DECREF(args);
    return ret;
}

static bool s_tuple_shell(struct sav *s, PyObject *obj)
{
    return w_uint(s, PyTuple_GET_SIZE(obj));
}

static PyObject *l_tuple_shell(struct lod *l, PyTypeObject *type)
{
    Py_ssize_t n = r_count(l, sizeof(PyObject*));
    CHK_NULL(!l->failed);
    if(type == &PyTuple_Type)
        return PyTuple_New(n);
    PyObject *ret = type->tp_alloc(type, n);
    if(ret)
        _PyTuple_RESET_HASH_CACHE(ret);
    return ret;
}

static bool s_tuple_fill(struct sav *s, PyObject *obj)
{
    for(Py_ssize_t i = 0; i < PyTuple_GET_SIZE(obj); i++) {
        CHK(s_ref(s, PyTuple_GET_ITEM(obj, i)));
    }
    return true;
}

static bool l_tuple_fill(struct lod *l, PyObject *obj)
{
    for(Py_ssize_t i = 0; i < PyTuple_GET_SIZE(obj); i++) {
        PyObject *val;
        CHK(l_ref(l, &val));
        if(!val)
            return corrupt(l, "a tuple misses an item");
        PyTuple_SET_ITEM(obj, i, Py_NewRef(val));
    }
    return true;
}

static PyObject *l_list_shell(struct lod *l, PyTypeObject *type)
{
    (void)l;
    return type == &PyList_Type ? PyList_New(0) : alloc_plain(type);
}

static bool s_list_fill(struct sav *s, PyObject *obj)
{
    Py_ssize_t n = PyList_GET_SIZE(obj);
    CHK(w_uint(s, n));
    for(Py_ssize_t i = 0; i < n; i++) {
        CHK(s_ref(s, PyList_GET_ITEM(obj, i)));
    }
    return true;
}

static bool l_list_fill(struct lod *l, PyObject *obj)
{
    Py_ssize_t n = r_count(l, sizeof(PyObject*));
    for(Py_ssize_t i = 0; i < n; i++) {
        PyObject *val = l_obj(l);
        CHK(val && !PyList_Append(obj, val));
    }
    return !l->failed;
}

static bool s_bytearray_fill(struct sav *s, PyObject *obj)
{
    return w_data(s, PyByteArray_AS_STRING(obj), PyByteArray_GET_SIZE(obj));
}

static PyObject *l_plain_shell(struct lod *l, PyTypeObject *type)
{
    (void)l;
    return alloc_plain(type);
}

/* The bytes come with the shell: a memoryview needs them at their place from the start */
static PyObject *l_bytearray_shell(struct lod *l, PyTypeObject *type)
{
    Py_ssize_t n = r_count(l, 1);
    CHK_NULL(!l->failed);
    PyObject *ret = alloc_plain(type);
    if(ret && (PyByteArray_Resize(ret, n) || !r_raw(l, PyByteArray_AS_STRING(ret), n)))
        Py_CLEAR(ret);
    return ret;
}

static PyObject *l_structseq_shell(struct lod *l, PyTypeObject *type)
{
    if(!is_structseq(type)) {
        corrupt(l, "a named tuple is not one");
        return NULL;
    }
    return PyStructSequence_New(type);
}

/* Beside the items there are those that only have a name */
static Py_ssize_t structseq_size(PyObject *obj)
{
    PyObject *num = PyDict_GetItemString(_PyType_GetDict(Py_TYPE(obj)), "n_fields");
    return num ? PyLong_AsSsize_t(num) : 0;
}

static bool s_structseq_fill(struct sav *s, PyObject *obj)
{
    for(Py_ssize_t i = 0; i < structseq_size(obj); i++) {
        CHK(s_ref(s, ((PyTupleObject*)obj)->ob_item[i]));
    }
    return w_byte(s, _PyObject_GC_IS_TRACKED(obj));
}

static bool l_structseq_fill(struct lod *l, PyObject *obj)
{
    for(Py_ssize_t i = 0; i < structseq_size(obj); i++) {
        PyObject *val;
        CHK(l_ref(l, &val));
        ((PyTupleObject*)obj)->ob_item[i] = Py_XNewRef(val);
    }
    if(r_byte(l) && !_PyObject_GC_IS_TRACKED(obj))
        PyObject_GC_Track(obj);
    return !l->failed;
}

/* KINDS: DICTS AND SETS ----------------------------------------------------*/

static bool s_pairs(struct sav *s, PyObject *obj)
{
    Py_ssize_t pos = 0;
    PyObject *key, *value;
    int class = 0;
    while(PyDict_Next(obj, &pos, &key, NULL)) {
        int curr = key_class(key);
        class = curr > class ? curr : class;
    }
    CHK(w_uint(s, PyDict_GET_SIZE(obj)) && w_byte(s, class));
    pos = 0;
    while(PyDict_Next(obj, &pos, &key, &value)) {
        CHK(s_ref(s, key));
        CHK(s_ref(s, value));
    }
    return true;
}

static bool l_pairs(struct lod *l, PyObject *obj, enum pend_what what)
{
    Py_ssize_t n = r_count(l, 2 * sizeof(PyObject*));
    int class = r_byte(l);
    CHK(!l->failed);
    if(what == PEND_DICT && class == 0) {
        for(; n > 0; n--) {
            PyObject *key = l_obj(l);
            PyObject *value = key ? l_obj(l) : NULL;
            CHK(value);
            if(key_class(key) != 0)
                return corrupt(l, "a dict has keys of another sort than it says");
            CHK(!PyDict_SetItem(obj, key, value));
        }
        return true;
    }
    size_t at = l->npend;
    CHK(insert(l->pend_of, obj, at) && l_pend(l, what, obj));
    PyObject **items;
    CHK(l_items(l, &items, n * 2));
    l->pend[at].items = items;
    l->pend[at].nitems = n * 2;
    l->pend[at].user_code = class == 2;
    return true;
}

static PyObject *l_dict_shell(struct lod *l, PyTypeObject *type)
{
    (void)l;
    return type == &PyDict_Type ? PyDict_New() : alloc_plain(type);
}

static bool l_dict_fill(struct lod *l, PyObject *obj)
{
    return l_pairs(l, obj, PEND_DICT);
}

static bool s_defaultdict_fill(struct sav *s, PyObject *obj)
{
    return s_ref(s, ((defdictobject*)obj)->default_factory) && s_pairs(s, obj);
}

static bool l_defaultdict_fill(struct lod *l, PyObject *obj)
{
    PyObject *factory;
    CHK(l_ref(l, &factory));
    Py_XSETREF(((defdictobject*)obj)->default_factory, Py_XNewRef(factory));
    return l_pairs(l, obj, PEND_DICT);
}

static PyObject *l_frozendict_shell(struct lod *l, PyTypeObject *type)
{
    (void)l;
    PyFrozenDictObject *ret = (PyFrozenDictObject*)PyType_GenericAlloc(type, 0);
    PyDictObject *from = ret ? (PyDictObject*)PyDict_New() : NULL;
    if(!from)
        return NULL;
    /* An empty dict's table is shared by all */
    ret->ob_base.ma_keys = from->ma_keys;
    ret->ob_base.ma_values = NULL;
    ret->ma_hash = -1;
    Py_DECREF(from);
    return (PyObject*)ret;
}

static bool l_frozendict_fill(struct lod *l, PyObject *obj)
{
    return l_pairs(l, obj, PEND_FROZENDICT);
}

static bool s_odict_fill(struct sav *s, PyObject *obj)
{
    struct _odictobject *od = (struct _odictobject*)obj;
    int class = 0;
    Py_ssize_t n = 0;
    for(_ODictNode *node = od->od_first; node; node = node->next, n++) {
        int curr = key_class(node->key);
        class = curr > class ? curr : class;
    }
    CHK(s_ref(s, od->od_inst_dict) && w_uint(s, n) && w_byte(s, class));
    for(_ODictNode *node = od->od_first; node; node = node->next) {
        PyObject *value = _PyDict_GetItem_KnownHash(obj, node->key, node->hash);
        if(!value) {
            if(!PyErr_Occurred())
                PyErr_SetString(PyExc_RuntimeError, "An OrderedDict is not consistent");
            return false;
        }
        CHK(s_ref(s, node->key) && s_ref(s, value));
    }
    return true;
}

static bool l_odict_fill(struct lod *l, PyObject *obj)
{
    PyObject *dict;
    CHK(l_ref(l, &dict));
    Py_XSETREF(((struct _odictobject*)obj)->od_inst_dict, Py_XNewRef(dict));
    return l_pairs(l, obj, PEND_ODICT);
}

static PyObject *l_set_shell(struct lod *l, PyTypeObject *type)
{
    (void)l;
    /* Not by the constructor, for an empty frozenset may be a shared one */
    PySetObject *ret = (PySetObject*)PyType_GenericAlloc(type, 0);
    CHK_NULL(ret);
    ret->mask = PySet_MINSIZE - 1;
    ret->table = ret->smalltable;
    ret->hash = -1;
    return (PyObject*)ret;
}

/* The order in which a set is walked is that of its table, which comes of its history
 * and not of its contents alone. So the places are saved
 */
static bool s_set_fill(struct sav *s, PyObject *obj)
{
    PySetObject *so = (PySetObject*)obj;
    int class = 0;
    for(Py_ssize_t i = 0; i <= so->mask; i++) {
        PyObject *key = so->table[i].key;
        if(key && key != s_set_dummy) {
            int curr = key_class(key);
            class = curr > class ? curr : class;
        }
    }
    CHK(w_uint(s, so->used) && w_uint(s, so->fill - so->used) && w_uint(s, so->mask + 1));
    /* The collector does not look into a frozenset of numbers and strings */
    bool plain = PyFrozenSet_CheckExact(obj) && !_PyObject_GC_IS_TRACKED(obj);
    CHK(w_uint(s, so->finger) && w_byte(s, class | plain << 2));
    Py_ssize_t last = 0;
    for(Py_ssize_t i = 0; i <= so->mask; i++) {
        PyObject *key = so->table[i].key;
        if(!key)
            continue;
        CHK(w_uint(s, ((uint64_t)(i - last) << 1) | (key == s_set_dummy)));
        last = i;
        CHK(key == s_set_dummy || s_ref(s, key));
    }
    return true;
}

/* Whether a key of that hash would be found at the place it had */
static bool set_reaches(const setentry *table, size_t mask, Py_hash_t hash, size_t place)
{
    size_t perturb = hash;
    size_t i = (size_t)hash & mask;
    while(true) {
        int probes = (i + 9 <= mask) ? 9 : 0;
        for(size_t j = i; j <= i + probes; j++) {
            if(j == place)
                return true;
            if(!table[j].key)
                return false;
        }
        perturb >>= 5;
        i = (i * 5 + 1 + perturb) & mask;
    }
}

static bool set_place(PySetObject *so, struct pend *p)
{
    Py_ssize_t size = p->a;
    bool exact = true;
    setentry *table = so->smalltable;
    if(size != PySet_MINSIZE) {
        table = PyMem_Calloc(size, sizeof(setentry));
        if(!table) {
            PyErr_NoMemory();
            return false;
        }
    }
    Py_ssize_t used = 0;
    for(Py_ssize_t i = 0; i < p->nnums; i++) {
        Py_ssize_t place = p->nums[i] >> 1;
        if(p->nums[i] & 1) {
            table[place] = (setentry){s_set_dummy, -1};
            continue;
        }
        Py_hash_t hash = PyObject_Hash(p->items[used]);
        if(hash == -1) {
            if(table != so->smalltable)
                PyMem_Free(table);
            else
                memset(so->smalltable, 0, sizeof(so->smalltable));
            return false;
        }
        table[place] = (setentry){p->items[used++], hash};
    }
    for(Py_ssize_t i = 0; exact && i < size; i++) {
        if(table[i].key && table[i].key != s_set_dummy)
            exact = set_reaches(table, size - 1, table[i].hash, i);
    }
    if(exact) {
        for(Py_ssize_t i = 0; i < p->nitems; i++) {
            Py_INCREF(p->items[i]);
        }
        so->table = table;
        so->mask = size - 1;
        so->used = p->nitems;
        so->fill = p->nnums;
        so->finger = p->b;
        return true;
    }

    /* Some hashes are others now, as those made of addresses. The order is that of new insertions */
    if(table != so->smalltable)
        PyMem_Free(table);
    else
        memset(so->smalltable, 0, sizeof(so->smalltable));
    PyObject *temp = PySet_New(NULL);
    CHK(temp);
    for(Py_ssize_t i = 0; i < p->nitems; i++) {
        if(PySet_Add(temp, p->items[i])) {
            Py_DECREF(temp);
            return false;
        }
    }
    PySetObject *from = (PySetObject*)temp;
    if(from->table == from->smalltable)
        memcpy(so->smalltable, from->smalltable, sizeof(so->smalltable));
    else
        so->table = from->table;
    so->mask = from->mask;
    so->used = from->used;
    so->fill = from->fill;
    from->table = from->smalltable;
    from->mask = PySet_MINSIZE - 1;
    from->used = from->fill = 0;
    memset(from->smalltable, 0, sizeof(from->smalltable));
    Py_DECREF(temp);
    return true;
}

static bool l_set_fill(struct lod *l, PyObject *obj)
{
    Py_ssize_t used = r_count(l, 16), dummies = r_count(l, 16), size = r_count(l, 16);
    Py_ssize_t finger = r_count(l, 1);
    int class = r_byte(l);
    CHK(!l->failed);
    if((class & 4) && _PyObject_GC_IS_TRACKED(obj))
        PyObject_GC_UnTrack(obj);
    class &= 3;
    if(size < PySet_MINSIZE || (size & (size - 1)) || used + dummies >= size)
        return corrupt(l, "a set's table is not one");

    size_t at = l->npend;
    CHK(insert(l->pend_of, obj, at) && l_pend(l, PEND_SET, obj));
    PyObject **items = PF_MALLOC((used + 1) * sizeof(PyObject*));
    Py_ssize_t *nums = PF_MALLOC((used + dummies + 1) * sizeof(Py_ssize_t));
    l->pend[at].items = items;
    l->pend[at].nums = nums;
    if(!items || !nums) {
        PyErr_NoMemory();
        return false;
    }
    Py_ssize_t place = 0, n = 0;
    for(Py_ssize_t i = 0; i < used + dummies; i++) {
        uint64_t num = r_uint(l);
        if(l->failed || (num >> 1) >= (uint64_t)(size - place) || (i > 0 && !(num >> 1)))
            return corrupt(l, "a place in a set is out of range");
        place += num >> 1;
        nums[i] = (place << 1) | (num & 1);
        if(num & 1)
            continue;
        PyObject *key = l_obj(l);
        CHK(key);
        if(n == used)
            return corrupt(l, "a set has too many entries");
        if(class == 0 && key_class(key) != 0)
            return corrupt(l, "a set has entries of another sort than it says");
        items[n++] = key;
    }
    struct pend *p = &l->pend[at];
    p->nitems = n;
    p->nnums = used + dummies;
    p->a = size;
    p->b = finger;
    p->user_code = class == 2;
    if(class == 0) {
        p->done = true;
        return set_place((PySetObject*)obj, p);
    }
    return true;
}

/* Number of entries before the position 'pos' of an iterator over a dict, and back */
static Py_ssize_t dict_nbefore(PyDictObject *dict, Py_ssize_t pos)
{
    if(dict->ma_values)
        return pos;
    Py_ssize_t ret = 0;
    for(Py_ssize_t i = 0; i < pos && i < dict->ma_keys->dk_nentries; i++) {
        ret += (DK_IS_UNICODE(dict->ma_keys) ? DK_UNICODE_ENTRIES(dict->ma_keys)[i].me_value
                                             : DK_ENTRIES(dict->ma_keys)[i].me_value) != NULL;
    }
    return ret;
}

static Py_ssize_t dict_pos(PyDictObject *dict, Py_ssize_t nbefore)
{
    if(dict->ma_values)
        return nbefore;
    Py_ssize_t i = 0;
    for(; nbefore > 0 && i < dict->ma_keys->dk_nentries; i++) {
        nbefore -= (DK_IS_UNICODE(dict->ma_keys) ? DK_UNICODE_ENTRIES(dict->ma_keys)[i].me_value
                                                 : DK_ENTRIES(dict->ma_keys)[i].me_value) != NULL;
    }
    return i;
}

static bool dictiter_reversed(PyObject *obj)
{
    return Py_TYPE(obj) == &PyDictRevIterKey_Type || Py_TYPE(obj) == &PyDictRevIterValue_Type
        || Py_TYPE(obj) == &PyDictRevIterItem_Type;
}

static bool s_dictiter_fill(struct sav *s, PyObject *obj)
{
    dictiterobject *di = (dictiterobject*)obj;
    Py_ssize_t n = 0;
    if(di->di_dict)
        n = dict_nbefore(di->di_dict, di->di_pos + dictiter_reversed(obj));
    return w_uint(s, n < 0 ? 0 : n);
}

static bool l_dictiter_fill(struct lod *l, PyObject *obj)
{
    struct pend *p = l_pend(l, PEND_DICTITER, obj);
    CHK(p);
    p->a = r_count(l, 1);
    return !l->failed;
}

static bool s_setiter_fill(struct sav *s, PyObject *obj)
{
    setiterobject *si = (setiterobject*)obj;
    Py_ssize_t n = 0;
    for(Py_ssize_t i = 0; si->si_set && i < si->si_pos && i <= si->si_set->mask; i++) {
        PyObject *key = si->si_set->table[i].key;
        n += key && key != s_set_dummy;
    }
    return w_uint(s, n);
}

static bool l_setiter_fill(struct lod *l, PyObject *obj)
{
    struct pend *p = l_pend(l, PEND_SETITER, obj);
    CHK(p);
    p->a = r_count(l, 1);
    return !l->failed;
}

static bool s_odictiter_fill(struct sav *s, PyObject *obj)
{
    odictiterobject *di = (odictiterobject*)obj;
    return w_byte(s, di->di_odict && di->di_odict->od_state == di->di_state);
}

static bool l_odictiter_fill(struct lod *l, PyObject *obj)
{
    struct pend *p = l_pend(l, PEND_ODICTITER, obj);
    CHK(p);
    p->a = r_byte(l);
    return !l->failed;
}

/* KINDS: CODE, FUNCTIONS, MODULES ------------------------------------------*/

static bool s_code_shell(struct sav *s, PyObject *obj)
{
    PyCodeObject *co = (PyCodeObject*)obj;
    /* As the compiler made it, without what the interpreter has specialised since */
    PyObject *code = PyCode_GetCode(co);
    CHK(code);
    bool ret = w_data(s, PyBytes_AS_STRING(code), PyBytes_GET_SIZE(code));
    Py_DECREF(code);
    CHK(ret);
    int nums[] = {co->co_flags, co->co_firstlineno, co->co_argcount, co->co_posonlyargcount,
        co->co_kwonlyargcount, co->co_stacksize};
    for(size_t i = 0; i < ARR_SIZE(nums); i++) {
        CHK(w_int(s, nums[i]));
    }
    return s_ref(s, co->co_filename) && s_ref(s, co->co_name) && s_ref(s, co->co_qualname)
        && s_ref(s, co->co_linetable) && s_ref(s, co->co_exceptiontable) && s_ref(s, co->co_localspluskinds)
        && s_full(s, co->co_localsplusnames) && s_full(s, co->co_names) && s_ref(s, co->co_consts);
}

static bool all_str(PyObject *tuple)
{
    if(!PyTuple_CheckExact(tuple))
        return false;
    for(Py_ssize_t i = 0; i < PyTuple_GET_SIZE(tuple); i++) {
        PyObject *item = PyTuple_GET_ITEM(tuple, i);
        if(!item || !PyUnicode_CheckExact(item))
            return false;
    }
    return true;
}

/* The interpreter walks the instructions by the lengths that its table gives them */
static bool code_whole(PyObject *code)
{
    const unsigned char *bytes = (const unsigned char*)PyBytes_AS_STRING(code);
    Py_ssize_t n = PyBytes_GET_SIZE(code) / sizeof(_Py_CODEUNIT), i = 0;
    while(i < n) {
        int op = bytes[i * sizeof(_Py_CODEUNIT)], arg = bytes[i * sizeof(_Py_CODEUNIT) + 1];
        if(!_PyOpcode_opcode_metadata[op].valid_entry || _PyOpcode_Deopt[op] != op)
            return false;
        /* No swap with nothing: this reaches below the stack */
        if(op == SWAP && arg == 0 && !(i > 0 && bytes[(i - 1) * sizeof(_Py_CODEUNIT)] == EXTENDED_ARG))
            return false;
        i += 1 + _PyOpcode_Caches[op];
    }
    return n > 0 && i == n && PyBytes_GET_SIZE(code) % sizeof(_Py_CODEUNIT) == 0;
}

static PyObject *l_code_shell(struct lod *l, PyTypeObject *type)
{
    (void)type;
    int nums[6];
    PyObject *refs[9] = {NULL};
    PyCodeObject *ret = NULL;
    PyObject *code = r_bytes(l), *none = PyTuple_New(0);
    if(!code || !none)
        goto out;
    if(!code_whole(code)) {
        corrupt(l, "a code object's instructions are wrong");
        goto out;
    }
    for(size_t i = 0; i < ARR_SIZE(nums); i++) {
        nums[i] = r_int(l);
    }
    for(size_t i = 0; i < ARR_SIZE(refs); i++) {
        refs[i] = (i == 6 || i == 7) ? l_full(l) : l_obj(l);
        if(!refs[i])
            goto out;
    }
    if(!all_str(refs[6]) || !all_str(refs[7]) || !PyTuple_CheckExact(refs[8])) {
        corrupt(l, "a code object's names are wrong");
        goto out;
    }
    /* The constants are put in afterwards. The constructor of the free-threaded build looks
     * into them, which they are not ready for, and would put equal ones in their place
     */
    struct _PyCodeConstructor con = {
        .filename = refs[0], .name = refs[1], .qualname = refs[2], .flags = nums[0],
        .code = code, .firstlineno = nums[1], .linetable = refs[3],
        .consts = none, .names = refs[7],
        .localsplusnames = refs[6], .localspluskinds = refs[5],
        .argcount = nums[2], .posonlyargcount = nums[3], .kwonlyargcount = nums[4],
        .stacksize = nums[5], .exceptiontable = refs[4],
    };
    if(_PyCode_Validate(&con) < 0)
        goto out;
    ret = _PyCode_New(&con);
    if(ret)
        Py_SETREF(ret->co_consts, Py_NewRef(refs[8]));
out:
    Py_XDECREF(none);
    Py_XDECREF(code);
    return (PyObject*)ret;
}

static bool s_func_shell(struct sav *s, PyObject *obj)
{
    PyFunctionObject *func = (PyFunctionObject*)obj;
    return s_ref(s, func->func_code) && s_ref(s, func->func_globals) && s_ref(s, func->func_builtins);
}

static PyObject *l_func_shell(struct lod *l, PyTypeObject *type)
{
    (void)type;
    PyObject *code = l_obj(l);
    PyObject *globals = code ? l_obj(l) : NULL;
    PyObject *builtins = globals ? l_obj(l) : NULL;
    CHK_NULL(builtins);
    if(!PyCode_Check(code) || !PyAnyDict_Check(globals)) {
        corrupt(l, "a function has no code");
        return NULL;
    }
    /* The constructor would read the docstring out of constants that may be empty yet */
    PyObject *consts = ((PyCodeObject*)code)->co_consts;
    int flags = ((PyCodeObject*)code)->co_flags;
    if(PyTuple_GET_SIZE(consts) == 0 || !PyTuple_GET_ITEM(consts, 0))
        ((PyCodeObject*)code)->co_flags &= ~CO_HAS_DOCSTRING;
    PyObject *ret = PyFunction_New(code, globals);
    ((PyCodeObject*)code)->co_flags = flags;
    CHK_NULL(ret);
    Py_SETREF(((PyFunctionObject*)ret)->func_builtins, Py_NewRef(builtins));
    return ret;
}

static bool s_member_shell(struct sav *s, PyObject *obj)
{
    PyMemberDescrObject *descr = (PyMemberDescrObject*)obj;
    PyTypeObject *type = PyDescr_TYPE(descr);
    if(!is_pyclass(type)) {
        PyErr_Format(PyExc_TypeError, "cannot pickle the member '%S' of '%s'", PyDescr_NAME(descr), type->tp_name);
        return false;
    }
    return s_ref(s, (PyObject*)type)
        && w_uint(s, descr->d_member - _PyHeapType_GET_MEMBERS((PyHeapTypeObject*)type));
}

static PyObject *l_member_shell(struct lod *l, PyTypeObject *self)
{
    (void)self;
    PyObject *type = l_obj(l);
    CHK_NULL(type);
    uint64_t nth = r_uint(l);
    if(!PyType_Check(type) || !is_pyclass((PyTypeObject*)type) || nth >= (uint64_t)Py_SIZE(type)) {
        corrupt(l, "a slot is not in its class");
        return NULL;
    }
    return PyDescr_NewMember((PyTypeObject*)type, _PyHeapType_GET_MEMBERS((PyHeapTypeObject*)type) + nth);
}

static bool s_cfunc_shell(struct sav *s, PyObject *obj)
{
    PyCFunctionObject *func = (PyCFunctionObject*)obj;
    uint32_t idx;
    if(!lookup(s_methods, func->m_ml, &idx)) {
        PyErr_Format(PyExc_TypeError, "cannot pickle the built-in function '%s'", func->m_ml->ml_name);
        return false;
    }
    PyObject *class = func->m_ml->ml_flags & METH_METHOD ? (PyObject*)((PyCMethodObject*)obj)->mm_class : NULL;
    Py_ssize_t len;
    const char *name = PyUnicode_AsUTF8AndSize(s_named[idx].name, &len);
    return name && w_data(s, name, len) && s_ref(s, func->m_self) && s_ref(s, func->m_module) && s_ref(s, class);
}

static PyMethodDef *methoddef_of(PyObject *obj)
{
    if(PyCFunction_Check(obj))
        return ((PyCFunctionObject*)obj)->m_ml;
    if(Py_TYPE(obj) == &PyMethodDescr_Type || Py_TYPE(obj) == &PyClassMethodDescr_Type)
        return ((PyMethodDescrObject*)obj)->d_method;
    return NULL;
}

static PyObject *l_cfunc_shell(struct lod *l, PyTypeObject *type)
{
    (void)type;
    PyObject *named = l_name(l), *self, *module, *class, *ret = NULL;
    CHK_NULL(named);
    PyMethodDef *def = methoddef_of(named);
    if(!def)
        corrupt(l, "a built-in function is not one");
    else if(l_ref(l, &self) && l_ref(l, &module) && l_ref(l, &class))
        ret = PyCMethod_New(def, self, module, (PyTypeObject*)class);
    Py_DECREF(named);
    return ret;
}

static bool s_module_shell(struct sav *s, PyObject *obj)
{
    PyModuleObject *mod = (PyModuleObject*)obj;
    if(mod->md_token || mod->md_state) {
        PyErr_Format(PyExc_TypeError, "cannot pickle the module '%S': it is one of C, imported too late",
            mod->md_name ? mod->md_name : Py_None);
        return false;
    }
    return true;
}

static PyObject *l_module_shell(struct lod *l, PyTypeObject *type)
{
    (void)l;
    return PyModule_Type.tp_new(type, NULL, NULL);
}

static bool s_gen_shell(struct sav *s, PyObject *obj)
{
    PyObject *code = S_Gen_Code(obj);
    CHK(code);
    bool ret = s_ref(s, code);
    Py_DECREF(code);
    return ret;
}

static PyObject *l_gen_shell(struct lod *l, PyTypeObject *type)
{
    PyObject *code = l_obj(l);
    return code ? S_Gen_NewShell(type, code) : NULL;
}

static bool s_gen_fill(struct sav *s, PyObject *obj)
{
    PyObject *state = S_Gen_Capture(obj);
    CHK(state && push(&s->owned, state));
    return s_ref(s, state);
}

static bool l_frame_fill(struct lod *l, PyObject *obj)
{
    PyObject *state = l_obj(l);
    struct pend *p = state ? l_pend(l, PEND_FRAME, obj) : NULL;
    CHK(p);
    p->aux = state;
    return true;
}

static bool s_frame_shell(struct sav *s, PyObject *obj)
{
    PyObject *code = S_Frame_Code(obj);
    CHK(code);
    bool ret = s_ref(s, code);
    Py_DECREF(code);
    return ret;
}

static PyObject *l_frame_shell(struct lod *l, PyTypeObject *type)
{
    (void)type;
    PyObject *code = l_obj(l);
    return code ? S_Frame_NewShell(code) : NULL;
}

static bool s_frame_fill(struct sav *s, PyObject *obj)
{
    PyObject *state = S_Frame_Capture(obj);
    CHK(state && push(&s->owned, state));
    return s_ref(s, state);
}

/* KINDS: WEAK REFERENCES ---------------------------------------------------*/

static bool s_weakref_shell(struct sav *s, PyObject *obj)
{
    PyWeakReference *ref = (PyWeakReference*)obj;
    return s_ref(s, ref->wr_object) && w_byte(s, ref->wr_callback != NULL);
}

static PyObject *l_weakref_shell(struct lod *l, PyTypeObject *type)
{
    PyObject *referent = l_obj(l), *dead = NULL, *ret = NULL;
    CHK_NULL(referent);
    PyObject *callback = r_byte(l) ? s_nothing : NULL;
    CHK_NULL(!l->failed);
    if(referent == Py_None) {
        /* Made for something that dies at once */
        referent = dead = PyObject_CallNoArgs(PyDict_GetItemString(s_helpers, "Weak"));
        CHK_NULL(referent);
    }
    PyTypeObject *base = c_base(type);
    if(base == &_PyWeakref_RefType) {
        PyObject *args = callback ? PyTuple_Pack(2, referent, callback) : PyTuple_Pack(1, referent);
        ret = args ? base->tp_new(type, args, NULL) : NULL;
        Py_XDECREF(args);
    }else{
        ret = PyWeakref_NewProxy(referent, callback);
        /* Which of the two it is was found from a class that has no methods yet */
        if(ret)
            Py_SET_TYPE(ret, type);
    }
    if(ret && dead && callback)
        Py_CLEAR(((PyWeakReference*)ret)->wr_callback);
    Py_XDECREF(dead);
    return ret;
}

static bool s_weakref_fill(struct sav *s, PyObject *obj)
{
    PyWeakReference *ref = (PyWeakReference*)obj;
    CHK(s_ref(s, ref->wr_callback));
    /* What a dead one's hash was cannot be found again */
    bool keep = ref->wr_object == Py_None && ref->hash != -1;
    return w_byte(s, keep) && (!keep || w_int(s, ref->hash));
}

static bool l_weakref_fill(struct lod *l, PyObject *obj)
{
    PyWeakReference *ref = (PyWeakReference*)obj;
    PyObject *callback;
    CHK(l_ref(l, &callback));
    if(callback || ref->wr_callback)
        Py_XSETREF(ref->wr_callback, Py_XNewRef(callback));
    if(r_byte(l))
        ref->hash = r_int(l);
    return !l->failed;
}

/* KINDS: ITERTOOLS, COLLECTIONS, FUNCTOOLS ---------------------------------*/

static bool s_indices(struct sav *s, const Py_ssize_t *nums, Py_ssize_t n)
{
    CHK(w_uint(s, nums ? n : 0));
    for(Py_ssize_t i = 0; nums && i < n; i++) {
        CHK(w_int(s, nums[i]));
    }
    return true;
}

static bool l_indices(struct lod *l, Py_ssize_t **out)
{
    Py_ssize_t n = r_count(l, sizeof(Py_ssize_t));
    if(l->failed || n > (1 << 24))
        return corrupt(l, "there are too many indices");
    Py_ssize_t *ret = PyMem_New(Py_ssize_t, n ? n : 1);
    if(!ret) {
        PyErr_NoMemory();
        return false;
    }
    for(Py_ssize_t i = 0; i < n; i++) {
        ret[i] = r_int(l);
    }
    *out = ret;
    return !l->failed;
}

static bool s_product_fill(struct sav *s, PyObject *obj)
{
    productobject *lz = (productobject*)obj;
    return s_full(s, lz->pools) && s_indices(s, lz->indices, PyTuple_GET_SIZE(lz->pools));
}

static bool l_product_fill(struct lod *l, PyObject *obj)
{
    productobject *lz = (productobject*)obj;
    return l_full(l) && l_indices(l, &lz->indices);
}

static bool s_combinations_fill(struct sav *s, PyObject *obj)
{
    combinationsobject *co = (combinationsobject*)obj;
    return s_indices(s, co->indices, co->r);
}

static bool l_combinations_fill(struct lod *l, PyObject *obj)
{
    return l_indices(l, &((combinationsobject*)obj)->indices);
}

static bool s_permutations_fill(struct sav *s, PyObject *obj)
{
    permutationsobject *po = (permutationsobject*)obj;
    return s_indices(s, po->indices, PyTuple_GET_SIZE(po->pool)) && s_indices(s, po->cycles, po->r);
}

static bool l_permutations_fill(struct lod *l, PyObject *obj)
{
    permutationsobject *po = (permutationsobject*)obj;
    return l_indices(l, &po->indices) && l_indices(l, &po->cycles);
}

static bool s_teedata_fill(struct sav *s, PyObject *obj)
{
    teedataobject *tdo = (teedataobject*)obj;
    for(int i = 0; i < tdo->numread; i++) {
        CHK(s_ref(s, tdo->values[i]));
    }
    return true;
}

static bool l_teedata_fill(struct lod *l, PyObject *obj)
{
    teedataobject *tdo = (teedataobject*)obj;
    int n = tdo->numread;
    tdo->numread = 0;
    if(n < 0 || n > LINKCELLS)
        return corrupt(l, "a tee has too many values");
    for(int i = 0; i < n; i++) {
        PyObject *val = l_obj(l);
        CHK(val);
        tdo->values[i] = Py_NewRef(val);
        tdo->numread++;
    }
    return true;
}

/* The groupby knows its latest group by an address it holds no reference to */
static bool s_grouper_fill(struct sav *s, PyObject *obj)
{
    _grouperobject *igo = (_grouperobject*)obj;
    return w_byte(s, igo->parent && ((groupbyobject*)igo->parent)->currgrouper == igo);
}

static bool l_grouper_fill(struct lod *l, PyObject *obj)
{
    _grouperobject *igo = (_grouperobject*)obj;
    if(r_byte(l) && igo->parent)
        ((groupbyobject*)igo->parent)->currgrouper = igo;
    return !l->failed;
}

static bool s_deque_fill(struct sav *s, PyObject *obj)
{
    dequeobject *deque = (dequeobject*)obj;
    Py_ssize_t n = Py_SIZE(deque), idx = deque->leftindex;
    block *b = deque->leftblock;
    CHK(w_int(s, deque->maxlen) && w_uint(s, deque->state) && w_byte(s, idx) && w_uint(s, n));
    for(Py_ssize_t i = 0; i < n; i++) {
        CHK(s_ref(s, b->data[idx]));
        if(++idx == BLOCKLEN) {
            b = b->rightlink;
            idx = 0;
        }
    }
    return true;
}

static bool l_deque_fill(struct lod *l, PyObject *obj)
{
    dequeobject *deque = (dequeobject*)obj;
    Py_ssize_t maxlen = r_int(l);
    deque->state = r_uint(l);
    int first = r_byte(l);
    Py_ssize_t n = r_count(l, sizeof(PyObject*));
    CHK(!l->failed);
    if(first >= BLOCKLEN)
        return corrupt(l, "a deque begins outside its block");
    if(n > 0) {
        deque->leftindex = first;
        deque->rightindex = first - 1;
    }
    for(; n > 0; n--) {
        PyObject *val = l_obj(l);
        CHK(val);
        if(deque->rightindex == BLOCKLEN - 1) {
            block *b = PyMem_Malloc(sizeof(block));
            if(!b) {
                PyErr_NoMemory();
                return false;
            }
            b->leftlink = deque->rightblock;
            b->rightlink = NULL;
            deque->rightblock->rightlink = b;
            deque->rightblock = b;
            deque->rightindex = -1;
        }
        deque->rightblock->data[++deque->rightindex] = Py_NewRef(val);
        Py_SET_SIZE(deque, Py_SIZE(deque) + 1);
    }
    deque->maxlen = maxlen;
    return !l->failed;
}

static bool s_dequeiter_fill(struct sav *s, PyObject *obj)
{
    dequeiterobject *it = (dequeiterobject*)obj;
    return w_byte(s, it->deque->state == it->state);
}

static bool l_dequeiter_fill(struct lod *l, PyObject *obj)
{
    struct pend *p = l_pend(l, PEND_DEQUEITER, obj);
    CHK(p);
    p->a = r_byte(l);
    /* Not to be NULL in the meantime */
    ((dequeiterobject*)obj)->b = ((dequeiterobject*)obj)->deque->leftblock;
    return !l->failed;
}

static bool s_lru_fill(struct sav *s, PyObject *obj)
{
    lru_cache_object *lru = (lru_cache_object*)obj;
    if(lru->maxsize == -1)
        return s_ref(s, lru->cache);
    Py_ssize_t n = 0;
    for(lru_list_elem *link = lru->root.next; link != &lru->root; link = link->next) {
        n++;
    }
    if(n != PyDict_GET_SIZE(lru->cache)) {
        PyErr_SetString(PyExc_RuntimeError, "An lru_cache is not consistent");
        return false;
    }
    CHK(w_uint(s, n));
    /* The entries in the order of the dict, then the list from the oldest to the newest */
    khash_t(ptr) *places = kh_init(ptr);
    if(!places) {
        PyErr_NoMemory();
        return false;
    }
    bool ret = true;
    uint32_t place = 0;
    Py_ssize_t pos = 0;
    PyObject *key, *link;
    while(ret && PyDict_Next(lru->cache, &pos, &key, &link)) {
        ret = insert(places, link, place++) && s_ref(s, key) && s_ref(s, ((lru_list_elem*)link)->result);
    }
    for(lru_list_elem *link = lru->root.next; ret && link != &lru->root; link = link->next) {
        ret = lookup(places, link, &place) && w_uint(s, place);
    }
    kh_destroy(ptr, places);
    return ret;
}

static PyObject *l_lru_shell(struct lod *l, PyTypeObject *type)
{
    (void)l;
    lru_cache_object *ret = (lru_cache_object*)PyType_GenericAlloc(type, 0);
    CHK_NULL(ret);
    const lru_cache_object *sample = NULL;
    for(size_t i = 0; s_kinds[i].name; i++) {
        if(s_kinds[i].load_shell == l_lru_shell)
            sample = (lru_cache_object*)s_kind_samples[i];
    }
    ret->root.prev = ret->root.next = &ret->root;
    ret->kwd_mark = Py_NewRef(sample->kwd_mark);
    ret->lru_list_elem_type = (PyTypeObject*)Py_NewRef(sample->lru_list_elem_type);
    ret->cache = PyDict_New();
    return (PyObject*)ret;
}

static bool l_lru_fill(struct lod *l, PyObject *obj)
{
    lru_cache_object *lru = (lru_cache_object*)obj;
    /* Which function it goes through depends on the size */
    PyObject *sample = PyDict_GetItemString(s_helpers,
        lru->maxsize == -1 ? "lru_all" : lru->maxsize == 0 ? "lru_none" : "lru_some");
    if(!sample)
        return corrupt(l, "there is no lru_cache here");
    lru->wrapper = ((lru_cache_object*)sample)->wrapper;
    if(lru->maxsize == -1) {
        PyObject *cache = l_obj(l);
        CHK(cache && PyDict_CheckExact(cache));
        Py_SETREF(lru->cache, Py_NewRef(cache));
        return true;
    }
    size_t at = l->npend;
    Py_ssize_t n = r_count(l, 16);
    CHK(!l->failed && l_pend(l, PEND_LRU, obj));
    PyObject **items;
    CHK(l_items(l, &items, n * 2));
    l->pend[at].items = items;
    l->pend[at].nitems = n * 2;
    Py_ssize_t *nums = l->pend[at].nums = PF_MALLOC((n + 1) * sizeof(Py_ssize_t));
    bool *seen = PF_CALLOC(n + 1, sizeof(bool));
    if(!nums || !seen) {
        PF_FREE(seen);
        PyErr_NoMemory();
        return false;
    }
    l->pend[at].nnums = n;
    for(Py_ssize_t i = 0; i < n; i++) {
        uint64_t place = r_uint(l);
        if(l->failed || place >= (uint64_t)n || seen[place]) {
            PF_FREE(seen);
            return corrupt(l, "the order of an lru_cache is wrong");
        }
        seen[place] = true;
        nums[i] = place;
    }
    PF_FREE(seen);
    return true;
}

/* KINDS: BUFFERS -----------------------------------------------------------*/

static bool s_array_shell(struct sav *s, PyObject *obj)
{
    arrayobject *ao = (arrayobject*)obj;
    return w_raw(s, ao->ob_descr->typecode, 3)
        && w_data(s, ao->ob_item, Py_SIZE(ao) * ao->ob_descr->itemsize) && w_uint(s, ao->allocated);
}

static PyObject *l_array_shell(struct lod *l, PyTypeObject *type)
{
    char code[4] = {0};
    CHK_NULL(r_raw(l, code, 3));
    PyObject *bytes = r_bytes(l);
    PyObject *args = bytes ? Py_BuildValue("(sO)", code, bytes) : NULL;
    PyObject *ret = args ? c_base(type)->tp_new(type, args, NULL) : NULL;
    Py_XDECREF(args);
    Py_XDECREF(bytes);
    /* The room it keeps to grow into shows in its size */
    Py_ssize_t room = r_uint(l), n = ret ? Py_SIZE(ret) : 0;
    if(ret && room >= n && room > 0 && room <= n + n / 4 + 64) {
        arrayobject *ao = (arrayobject*)ret;
        char *next = PyMem_Realloc(ao->ob_item, room * ao->ob_descr->itemsize);
        if(next) {
            ao->ob_item = next;
            ao->allocated = room;
        }
    }
    return ret;
}

static bool l_arrayiter_fill(struct lod *l, PyObject *obj)
{
    arrayiterobject *it = (arrayiterobject*)obj;
    (void)l;
    if(it->ao)
        it->getitem = it->ao->ob_descr->getitem;
    return true;
}

static bool s_mbuf_shell(struct sav *s, PyObject *obj)
{
    _PyManagedBufferObject *mbuf = (_PyManagedBufferObject*)obj;
    bool released = mbuf->flags & _Py_MANAGED_BUFFER_RELEASED;
    CHK(w_byte(s, released));
    return released || s_ref(s, mbuf->master.obj);
}

static PyObject *l_mbuf_shell(struct lod *l, PyTypeObject *type)
{
    bool released = r_byte(l);
    PyObject *base = released ? NULL : l_obj(l);
    CHK_NULL(!l->failed);
    _PyManagedBufferObject *ret = (_PyManagedBufferObject*)PyType_GenericAlloc(type, 0);
    CHK_NULL(ret);
    if(released) {
        ret->flags = _Py_MANAGED_BUFFER_RELEASED;
        PyObject_GC_UnTrack(ret);
    }else{
        /* One that a '__buffer__' method gave is held through a wrapper */
        PyObject *given = Py_TYPE(base) == s_wrapper_type ? ((PyBufferWrapper*)base)->mv : base;
        if(!given) {
            corrupt(l, "a buffer is not one");
            Py_CLEAR(ret);
        }else if(PyObject_GetBuffer(given, &ret->master, PyBUF_FULL_RO) < 0) {
            ret->master.obj = NULL;
            Py_CLEAR(ret);
        }else if(given != base) {
            Py_SETREF(ret->master.obj, Py_NewRef(base));
        }
    }
    return (PyObject*)ret;
}

static bool s_wrapper_shell(struct sav *s, PyObject *obj)
{
    PyBufferWrapper *wrapper = (PyBufferWrapper*)obj;
    return s_ref(s, wrapper->mv) && s_ref(s, wrapper->obj);
}

static PyObject *l_wrapper_shell(struct lod *l, PyTypeObject *type)
{
    PyObject *mv, *obj;
    CHK_NULL(l_ref(l, &mv) && l_ref(l, &obj));
    if(!mv != !obj || (mv && !PyMemoryView_Check(mv))) {
        corrupt(l, "a buffer is not one");
        return NULL;
    }
    PyBufferWrapper *ret = (PyBufferWrapper*)PyType_GenericAlloc(type, 0);
    CHK_NULL(ret);
    ret->mv = Py_XNewRef(mv);
    ret->obj = Py_XNewRef(obj);
    return (PyObject*)ret;
}

static bool s_memory_shell(struct sav *s, PyObject *obj)
{
    PyMemoryViewObject *mv = (PyMemoryViewObject*)obj;
    Py_buffer *view = &mv->view;
    bool released = (mv->flags & _Py_MEMORYVIEW_RELEASED) || (mv->mbuf->flags & _Py_MANAGED_BUFFER_RELEASED);
    CHK(w_uint(s, view->ndim) && s_ref(s, (PyObject*)mv->mbuf) && w_byte(s, released) && w_uint(s, mv->flags));
    if(released)
        return true;
    CHK(w_int(s, (char*)view->buf - (char*)mv->mbuf->master.buf));
    CHK(w_int(s, view->len) && w_int(s, view->itemsize) && w_byte(s, view->readonly));
    CHK(w_data(s, view->format ? view->format : "", view->format ? strlen(view->format) : 0));
    for(int i = 0; i < view->ndim; i++) {
        CHK(w_int(s, view->shape[i]) && w_int(s, view->strides[i]));
        CHK(w_int(s, view->suboffsets ? view->suboffsets[i] : -1));
    }
    return true;
}

static PyObject *l_memory_shell(struct lod *l, PyTypeObject *type)
{
    Py_ssize_t ndim = r_count(l, 1);
    PyObject *obj = l_obj(l);
    bool released = r_byte(l);
    int flags = r_uint(l);
    if(!obj || l->failed || ndim > PyBUF_MAX_NDIM || Py_TYPE(obj) != s_mbuf_type) {
        corrupt(l, "a memoryview is not one");
        return NULL;
    }
    _PyManagedBufferObject *mbuf = (_PyManagedBufferObject*)obj;
    PyMemoryViewObject *ret = PyObject_GC_NewVar(PyMemoryViewObject, type, 3 * ndim);
    CHK_NULL(ret);
    memset(&ret->mbuf, 0, offsetof(PyMemoryViewObject, ob_array) - offsetof(PyMemoryViewObject, mbuf));
    Py_buffer *view = &ret->view;
    ret->hash = -1;
    ret->flags = flags;
    view->ndim = ndim;
    view->shape = ret->ob_array;
    view->strides = ret->ob_array + ndim;
    view->suboffsets = NULL;
    ret->mbuf = (_PyManagedBufferObject*)Py_NewRef(mbuf);
    if(released) {
        ret->flags |= _Py_MEMORYVIEW_RELEASED;
        PyObject_GC_Track(ret);
        return (PyObject*)ret;
    }
    mbuf->exports++;

    Py_ssize_t offset = r_int(l), low = 0, high = 0;
    view->len = r_int(l);
    view->itemsize = r_int(l);
    view->readonly = r_byte(l);
    /* Borrowed: the managed buffer holds it */
    view->obj = mbuf->master.obj;
    PyObject *format = r_bytes(l);
    /* The view does not own its format: interned, the string stays */
    PyObject *str = format ? PyUnicode_InternFromString(PyBytes_AS_STRING(format)) : NULL;
    Py_XDECREF(format);
    if(str) {
        view->format = (char*)PyUnicode_AsUTF8(Py_NewRef(str));
        Py_DECREF(str);
    }
    for(Py_ssize_t i = 0; i < ndim; i++) {
        view->shape[i] = r_int(l);
        view->strides[i] = r_int(l);
        ret->ob_array[2 * ndim + i] = r_int(l);
        if(ret->ob_array[2 * ndim + i] >= 0)
            view->suboffsets = ret->ob_array + 2 * ndim;
        Py_ssize_t last = (view->shape[i] > 0 ? view->shape[i] - 1 : 0) * view->strides[i];
        low += last < 0 ? last : 0;
        high += last > 0 ? last : 0;
    }
    view->buf = (char*)mbuf->master.buf + offset;
    PyObject_GC_Track(ret);
    if(!l->failed && (mbuf->master.buf == NULL || view->suboffsets
    || (view->len > 0 && (offset + low < 0 || offset + high + view->itemsize > mbuf->master.len))))
        corrupt(l, "a memoryview goes past its buffer");
    if(l->failed || !str)
        Py_CLEAR(ret);
    return (PyObject*)ret;
}

static bool l_memoryiter_fill(struct lod *l, PyObject *obj)
{
    memoryiterobject *it = (memoryiterobject*)obj;
    (void)l;
    if(it->it_seq)
        it->it_fmt = it->it_seq->view.format ? it->it_seq->view.format : "B";
    return true;
}

static bool set_substring(struct lod *l, SubString *sub, PyObject *str)
{
    if(sub->start < 0 || sub->end > PyUnicode_GET_LENGTH(str))
        return corrupt(l, "an iterator goes past its string");
    sub->str = str;
    return true;
}

static bool l_formatteriter_fill(struct lod *l, PyObject *obj)
{
    formatteriterobject *it = (formatteriterobject*)obj;
    return set_substring(l, &it->it_markup, it->str);
}

static bool l_fieldnameiter_fill(struct lod *l, PyObject *obj)
{
    fieldnameiterobject *it = (fieldnameiterobject*)obj;
    if(it->it_field.index < 0)
        return corrupt(l, "an iterator goes past its string");
    return set_substring(l, &it->it_field.str, it->str);
}

/* KINDS THAT A CONSTRUCTOR MAKES -------------------------------------------*/

/* What the C type's __reduce__ gives: arguments that are complete with their shells */
static bool s_reduce_shell(struct sav *s, PyObject *obj)
{
    PyObject *name = PyUnicode_InternFromString("__reduce__");
    CHK(name);
    PyObject *method = Py_XNewRef(_PyType_Lookup(c_base(Py_TYPE(obj)), name));
    Py_DECREF(name);
    PyObject *tuple = method ? PyObject_CallOneArg(method, obj) : NULL;
    Py_XDECREF(method);
    CHK(tuple && push(&s->owned, tuple));
    if(!PyTuple_Check(tuple) || PyTuple_GET_SIZE(tuple) < 2) {
        PyErr_Format(PyExc_TypeError, "cannot pickle '%s' objects", Py_TYPE(obj)->tp_name);
        return false;
    }
    return s_full(s, PyTuple_GET_ITEM(tuple, 1));
}

static bool s_pattern_shell(struct sav *s, PyObject *obj)
{
    PatternObject *pattern = (PatternObject*)obj;
    CHK(s_ref(s, pattern->pattern) && w_int(s, pattern->flags) && w_uint(s, pattern->groups));
    CHK(w_uint(s, pattern->codesize));
    return w_raw(s, pattern->code, pattern->codesize * sizeof(SRE_CODE));
}

static PyObject *l_pattern_shell(struct lod *l, PyTypeObject *type)
{
    (void)type;
    PyObject *source = l_obj(l);
    CHK_NULL(source);
    int flags = r_int(l);
    Py_ssize_t groups = r_uint(l), n = r_count(l, sizeof(SRE_CODE));
    PyObject *code = l->failed ? NULL : PyList_New(n);
    CHK_NULL(code);
    for(Py_ssize_t i = 0; i < n; i++) {
        SRE_CODE word = 0;
        PyObject *val = r_raw(l, &word, sizeof(word)) ? PyLong_FromUnsignedLong(word) : NULL;
        if(!val) {
            Py_DECREF(code);
            return NULL;
        }
        PyList_SET_ITEM(code, i, val);
    }
    PyObject *ret = PyObject_CallMethod(PyDict_GetItemString(s_helpers, "_sre"), "compile", "OiNn{}()",
        source, flags, code, groups);
    return ret;
}

static bool s_match_shell(struct sav *s, PyObject *obj)
{
    MatchObject *match = (MatchObject*)obj;
    CHK(s_ref(s, match->string) && s_ref(s, (PyObject*)match->pattern) && w_uint(s, match->groups));
    CHK(w_int(s, match->pos) && w_int(s, match->endpos) && w_int(s, match->lastindex));
    for(Py_ssize_t i = 0; i < match->groups * 2; i++) {
        CHK(w_int(s, match->mark[i]));
    }
    return true;
}

static PyObject *l_match_shell(struct lod *l, PyTypeObject *type)
{
    PyObject *string = l_obj(l), *pattern = string ? l_obj(l) : NULL;
    CHK_NULL(pattern);
    Py_ssize_t groups = r_count(l, 2 * sizeof(Py_ssize_t));
    CHK_NULL(!l->failed);
    if(groups < 1 || strcmp(Py_TYPE(pattern)->tp_name, "re.Pattern")
    || groups != ((PatternObject*)pattern)->groups + 1) {
        corrupt(l, "a match has other groups than its pattern");
        return NULL;
    }
    MatchObject *ret = PyObject_GC_NewVar(MatchObject, type, groups * 2);
    CHK_NULL(ret);
    ret->string = Py_NewRef(string);
    ret->regs = NULL;
    ret->pattern = (PatternObject*)Py_NewRef(pattern);
    ret->pos = r_int(l);
    ret->endpos = r_int(l);
    ret->lastindex = r_int(l);
    ret->groups = groups;
    Py_ssize_t len = PyUnicode_Check(string) ? PyUnicode_GET_LENGTH(string) : PY_SSIZE_T_MAX;
    bool good = ret->lastindex >= -1 && ret->lastindex < groups;
    for(Py_ssize_t i = 0; i < groups * 2; i++) {
        ret->mark[i] = r_int(l);
        good = good && ret->mark[i] >= -1 && ret->mark[i] <= len;
    }
    PyObject_GC_Track(ret);
    if(good && !l->failed)
        return (PyObject*)ret;
    Py_DECREF(ret);
    corrupt(l, "a match is outside its string");
    return NULL;
}

/* Between two calls it is only where the next search begins, which finditer goes by too */
static bool s_scanner_shell(struct sav *s, PyObject *obj)
{
    ScannerObject *scanner = (ScannerObject*)obj;
    const SRE_STATE *state = &scanner->state;
    Py_ssize_t start = -1;
    if(scanner->executing) {
        PyErr_SetString(PyExc_TypeError, "cannot pickle a scanner that is at work");
        return false;
    }
    if(state->start)
        start = ((const char*)state->start - (const char*)state->beginning) / state->charsize;
    return s_ref(s, (PyObject*)scanner->pattern) && s_ref(s, state->string) && w_int(s, state->pos)
        && w_int(s, state->endpos) && w_int(s, start) && w_byte(s, state->must_advance != 0);
}

static PyObject *l_scanner_shell(struct lod *l, PyTypeObject *type)
{
    PyObject *pattern = l_obj(l), *string = pattern ? l_obj(l) : NULL;
    CHK_NULL(string);
    Py_ssize_t pos = r_int(l), endpos = r_int(l), start = r_int(l);
    int must_advance = r_byte(l);
    CHK_NULL(!l->failed);
    PyObject *ret = PyObject_CallMethod(pattern, "scanner", "Onn", string, pos, endpos);
    CHK_NULL(ret);
    SRE_STATE *state = &((ScannerObject*)ret)->state;
    if(Py_TYPE(ret) != type || start < -1 || start > state->endpos) {
        Py_DECREF(ret);
        corrupt(l, "a scanner is outside its string");
        return NULL;
    }
    state->start = start == -1 ? NULL : (const char*)state->beginning + start * state->charsize;
    state->must_advance = must_advance;
    return ret;
}

static bool s_struct_shell(struct sav *s, PyObject *obj)
{
    PyObject *format = PyObject_GetAttrString(obj, "format");
    PyObject *args = format ? PyTuple_Pack(1, format) : NULL;
    Py_XDECREF(format);
    return args && push(&s->owned, args) && s_full(s, args);
}

static PyObject *l_new_shell(struct lod *l, PyTypeObject *type)
{
    PyObject *args = l_full(l);
    CHK_NULL(args);
    if(!PyTuple_CheckExact(args)) {
        corrupt(l, "there are no arguments");
        return NULL;
    }
    PyTypeObject *base = c_base(type);
    PyObject *ret = base->tp_new(type, args, NULL);
    /* Some take their arguments in __init__ */
    if(ret && base->tp_init != PyBaseObject_Type.tp_init && base->tp_init(ret, args, NULL) < 0)
        Py_CLEAR(ret);
    return ret;
}

static bool call_state(PyObject *obj, const char *method, PyObject *arg, PyObject **out)
{
    PyObject *name = PyUnicode_InternFromString(method);
    CHK(name);
    PyObject *descr = Py_XNewRef(_PyType_Lookup(c_base(Py_TYPE(obj)), name));
    Py_DECREF(name);
    PyObject *ret = descr ? PyObject_CallFunctionObjArgs(descr, obj, arg, NULL) : NULL;
    Py_XDECREF(descr);
    CHK(ret);
    if(out)
        *out = ret;
    else
        Py_DECREF(ret);
    return true;
}

static bool s_state_fill(struct sav *s, PyObject *obj)
{
    PyObject *closed = PyObject_GetAttrString(obj, "closed");
    CHK(closed);
    bool is_closed = closed == Py_True;
    Py_DECREF(closed);
    CHK(w_byte(s, is_closed));
    if(is_closed)
        return s_ref(s, *_PyObject_GetDictPtr(obj));
    PyObject *state;
    CHK(call_state(obj, "__getstate__", NULL, &state));
    CHK(push(&s->owned, state));
    return s_full(s, state);
}

static bool l_state_fill(struct lod *l, PyObject *obj)
{
    if(r_byte(l)) {
        PyObject *dict, **at = _PyObject_GetDictPtr(obj);
        CHK(call_state(obj, "close", NULL, NULL) && l_ref(l, &dict));
        if(dict && !PyDict_Check(dict))
            return corrupt(l, "an object is of the wrong type");
        Py_XSETREF(*at, Py_XNewRef(dict));
        return true;
    }
    PyObject *state = l_full(l);
    return state && call_state(obj, "__setstate__", state, NULL);
}

static PyObject *l_init_shell(struct lod *l, PyTypeObject *type)
{
    (void)l;
    PyObject *ret = alloc_plain(type);
    PyObject *args = PyTuple_New(0);
    if(ret && (!args || c_base(type)->tp_init(ret, args, NULL) < 0))
        Py_CLEAR(ret);
    Py_XDECREF(args);
    return ret;
}

/* The contents come with the shell: a view of them needs them at their place from the start */
static bool s_bytesio_shell(struct sav *s, PyObject *obj)
{
    bytesio *io = (bytesio*)obj;
    CHK(w_byte(s, io->buf == NULL));
    CHK(w_int(s, io->pos));
    if(!io->buf)
        return w_int(s, io->string_size);
    PyObject *bytes;
    CHK(call_state(obj, "getvalue", NULL, &bytes));
    CHK(push(&s->owned, bytes));
    return s_ref(s, bytes);
}

static PyObject *l_bytesio_shell(struct lod *l, PyTypeObject *type)
{
    bool closed = r_byte(l);
    Py_ssize_t pos = r_int(l), size = closed ? r_int(l) : 0;
    PyObject *bytes = closed ? NULL : l_obj(l);
    CHK_NULL(!l->failed);
    if(pos < 0 || size < 0 || (!closed && !PyBytes_CheckExact(bytes))) {
        corrupt(l, "a BytesIO is not one");
        return NULL;
    }
    PyObject *ret = alloc_plain(type);
    PyObject *args = closed ? PyTuple_New(0) : PyTuple_Pack(1, bytes);
    if(ret && (!args || c_base(type)->tp_init(ret, args, NULL) < 0))
        Py_CLEAR(ret);
    Py_XDECREF(args);
    if(ret && closed && !call_state(ret, "close", NULL, NULL))
        Py_CLEAR(ret);
    if(ret) {
        bytesio *io = (bytesio*)ret;
        io->pos = pos;
        io->string_size = closed ? size : io->string_size;
    }
    return ret;
}

static bool s_bytesiobuf_shell(struct sav *s, PyObject *obj)
{
    return s_ref(s, (PyObject*)((bytesiobuf*)obj)->source);
}

static PyObject *l_bytesiobuf_shell(struct lod *l, PyTypeObject *type)
{
    PyObject *source = l_obj(l);
    CHK_NULL(source);
    if(!s_bytesio_type || !PyObject_TypeCheck(source, s_bytesio_type) || !((bytesio*)source)->buf) {
        corrupt(l, "an object is of the wrong type");
        return NULL;
    }
    PyObject *ret = type->tp_alloc(type, 0);
    CHK_NULL(ret);
    ((bytesiobuf*)ret)->source = (bytesio*)Py_NewRef(source);
    return ret;
}

/* KINDS: CONTEXTS ----------------------------------------------------------*/

static bool l_contextvar_fill(struct lod *l, PyObject *obj)
{
    struct _pycontextvarobject *var = (struct _pycontextvarobject*)obj;
    if(!PyUnicode_Check(var->var_name))
        return corrupt(l, "a context variable has no name");
    var->var_hash = Py_HashPointer(obj) ^ PyObject_Hash(var->var_name);
    var->var_hash = var->var_hash == -1 ? -2 : var->var_hash;
    return true;
}

static bool s_context_fill(struct sav *s, PyObject *obj)
{
    PyObject *items = PyMapping_Items(obj);
    CHK(items && push(&s->owned, items));
    CHK(w_uint(s, PyList_GET_SIZE(items)));
    for(Py_ssize_t i = 0; i < PyList_GET_SIZE(items); i++) {
        PyObject *item = PyList_GET_ITEM(items, i);
        CHK(s_ref(s, PyTuple_GET_ITEM(item, 0)) && s_ref(s, PyTuple_GET_ITEM(item, 1)));
    }
    return true;
}

static PyObject *l_context_shell(struct lod *l, PyTypeObject *type)
{
    (void)l;
    (void)type;
    return PyContext_New();
}

static bool l_context_fill(struct lod *l, PyObject *obj)
{
    size_t at = l->npend;
    Py_ssize_t n = r_count(l, 16);
    CHK(!l->failed && l_pend(l, PEND_CONTEXT, obj));
    PyObject **items;
    CHK(l_items(l, &items, n * 2));
    l->pend[at].items = items;
    l->pend[at].nitems = n * 2;
    return true;
}

/* THE TABLE ----------------------------------------------------------------*/

#define M(_code, _type, _member)    {_code, offsetof(_type, _member), sizeof(((_type*)0)->_member), NULL}
#define N(_code, _type, _member, _needs) {_code, offsetof(_type, _member), sizeof(((_type*)0)->_member), &_needs}
#define FIELDS(...)                 (const struct field[]){__VA_ARGS__, {0}}

#define EXC_FIELDS                                                          \
    N(F_OPT, PyBaseExceptionObject, dict, PyDict_Type),                                  \
    M(F_OPT, PyBaseExceptionObject, args),                                  \
    M(F_OPT, PyBaseExceptionObject, notes),                                 \
    M(F_OPT, PyBaseExceptionObject, traceback),                             \
    M(F_OPT, PyBaseExceptionObject, context),                               \
    M(F_OPT, PyBaseExceptionObject, cause),                                 \
    M(F_CHAR, PyBaseExceptionObject, suppress_context)

#define PLAIN(_name, _sample, _type, ...)                                   \
    {_name, _sample, sizeof(_type), FIELDS(__VA_ARGS__), NULL, NULL, NULL, NULL, false}

/* An iterator with a position in a sequence */
#define SEQITER(_name, _needs, _sample, _type, _index, _seq)                \
    PLAIN(_name, _sample, _type, M(F_SSIZE, _type, _index), N(F_OPT, _type, _seq, _needs))

#define DICTITER(_name, _sample)                                            \
    {_name, _sample, sizeof(dictiterobject), FIELDS(                        \
        M(F_OPT, dictiterobject, di_dict), M(F_SSIZE, dictiterobject, di_used), \
        M(F_OPT, dictiterobject, di_result), M(F_SSIZE, dictiterobject, len)), \
        NULL, NULL, s_dictiter_fill, l_dictiter_fill, false}

#define DICTVIEW(_name, _sample)                                            \
    PLAIN(_name, _sample, _PyDictViewObject, M(F_OPT, _PyDictViewObject, dv_dict))

#define VALUE(_name, _sample)                                               \
    {_name, _sample, 0, NULL, s_value_shell, l_value_shell, NULL, NULL, true}

/* The rows' order is part of the format. The struct's size is not checked where it is 0,
 * which is where only the interpreter's own functions touch it
 */
static const struct kind s_kinds[] = {
    {"builtins.object", "object()", sizeof(PyObject), NULL, NULL, NULL, NULL, NULL, false},
    {"builtins.tuple", "()", 0, NULL, s_tuple_shell, l_tuple_shell, s_tuple_fill, l_tuple_fill, false},
    {"~structseq", "()", 0, NULL, NULL, l_structseq_shell, s_structseq_fill, l_structseq_fill, false},
    {"builtins.list", "[]", 0, NULL, NULL, l_list_shell, s_list_fill, l_list_fill, false},
    {"builtins.dict", "{}", sizeof(PyDictObject), NULL, NULL, l_dict_shell, s_pairs, l_dict_fill, false},
    {"builtins.set", "set()", sizeof(PySetObject), NULL, NULL, l_set_shell, s_set_fill, l_set_fill, false},
    {"builtins.frozenset", "frozenset()", sizeof(PySetObject), NULL, NULL, l_set_shell,
        s_set_fill, l_set_fill, false},
    {"builtins.frozendict", "frozendict()", sizeof(PyFrozenDictObject), NULL, NULL, l_frozendict_shell,
        s_pairs, l_frozendict_fill, false},
    VALUE("builtins.int", "0"),
    VALUE("builtins.float", "0.0"),
    VALUE("builtins.complex", "0j"),
    VALUE("builtins.str", "''"),
    VALUE("builtins.bytes", "b''"),
    {"builtins.bytearray", "bytearray()", 0, NULL, s_bytearray_fill, l_bytearray_shell, NULL, NULL, true},
    PLAIN("builtins.slice", "slice(0)", PySliceObject, M(F_OBJ, PySliceObject, start),
        M(F_OBJ, PySliceObject, stop), M(F_OBJ, PySliceObject, step)),
    PLAIN("builtins.range", "range(0)", rangeobject, N(F_OBJ, rangeobject, start, PyLong_Type),
        N(F_OBJ, rangeobject, stop, PyLong_Type),
        N(F_OBJ, rangeobject, step, PyLong_Type), N(F_OBJ, rangeobject, length, PyLong_Type)),

    /* Functions */
    {"~code", "gen.__code__", 0, NULL, s_code_shell, l_code_shell, NULL, NULL, true},
    {"~function", "gen", sizeof(PyFunctionObject), FIELDS(
        N(F_OBJ, PyFunctionObject, func_name, PyUnicode_Type),
        N(F_OBJ, PyFunctionObject, func_qualname, PyUnicode_Type),
        N(F_OPT, PyFunctionObject, func_defaults, PyTuple_Type),
        N(F_OPT, PyFunctionObject, func_kwdefaults, PyDict_Type),
        N(F_OPT, PyFunctionObject, func_closure, PyTuple_Type), M(F_OPT, PyFunctionObject, func_doc),
        N(F_OPT, PyFunctionObject, func_dict, PyDict_Type), M(F_OPT, PyFunctionObject, func_module),
        M(F_OPT, PyFunctionObject, func_annotations), M(F_OPT, PyFunctionObject, func_annotate),
        N(F_OPT, PyFunctionObject, func_typeparams, PyTuple_Type)),
        s_func_shell, l_func_shell, NULL, NULL, false},
    {"~builtin_function_or_method", "len", 0, NULL, s_cfunc_shell, l_cfunc_shell, NULL, NULL, true},
    {"~member_descriptor", "Slot.a", sizeof(PyMemberDescrObject), FIELDS(M(F_OPT, PyMemberDescrObject, d_common.d_qualname)),
        s_member_shell, l_member_shell, NULL, NULL, false},
    {"~builtin_method", "array.array('b').extend", 0, NULL, s_cfunc_shell, l_cfunc_shell, NULL, NULL,
        true},
    PLAIN("~method", "Seq().__len__", PyMethodObject, M(F_OBJ, PyMethodObject, im_func),
        M(F_OBJ, PyMethodObject, im_self), M(F_FUNC, PyMethodObject, vectorcall)),
    PLAIN("~instancemethod", NULL, PyInstanceMethodObject, M(F_OBJ, PyInstanceMethodObject, func)),
    PLAIN("~method-wrapper", "(1).__add__", wrapperobject, N(F_OBJ, wrapperobject, descr, PyWrapperDescr_Type),
        M(F_OBJ, wrapperobject, self)),
    PLAIN("~cell", "(lambda x: (lambda: x).__closure__[0])(0)", PyCellObject, M(F_OPT, PyCellObject, ob_ref)),
    PLAIN("builtins.classmethod", "classmethod(0)", classmethod, M(F_OPT, classmethod, cm_callable),
        M(F_OPT, classmethod, cm_dict)),
    PLAIN("builtins.staticmethod", "staticmethod(0)", staticmethod, M(F_OPT, staticmethod, sm_callable),
        M(F_OPT, staticmethod, sm_dict)),
    PLAIN("builtins.property", "property()", propertyobject, M(F_OPT, propertyobject, prop_get),
        M(F_OPT, propertyobject, prop_set), M(F_OPT, propertyobject, prop_del),
        M(F_OPT, propertyobject, prop_doc),
        M(F_OPT, propertyobject, prop_name), M(F_INT, propertyobject, getter_doc)),
    PLAIN("builtins.super", "super(Seq, Seq())", superobject, M(F_OPT, superobject, type),
        M(F_OPT, superobject, obj), M(F_OPT, superobject, obj_type)),
    PLAIN("~mappingproxy", "Seq.__dict__", mappingproxyobject, M(F_OBJ, mappingproxyobject, mapping)),
    {"~module", "sys", sizeof(PyModuleObject), FIELDS(N(F_OBJ, PyModuleObject, md_dict, PyDict_Type),
        M(F_OPT, PyModuleObject, md_name)), s_module_shell, l_module_shell, NULL, NULL, false},
    PLAIN("~SimpleNamespace", "type(sys.implementation)()", _PyNamespaceObject,
        N(F_OBJ, _PyNamespaceObject, ns_dict, PyDict_Type)),

    /* Frames */
    {"~generator", "closed(gen())", 0, NULL, s_gen_shell, l_gen_shell, s_gen_fill, l_frame_fill, false},
    {"~coroutine", "closed(coro())", 0, NULL, s_gen_shell, l_gen_shell, s_gen_fill, l_frame_fill, false},
    {"~async_generator", "agen()", 0, NULL, s_gen_shell, l_gen_shell, s_gen_fill, l_frame_fill, false},
    {"~frame", "raised(KeyError()).__traceback__.tb_frame", 0, NULL, s_frame_shell, l_frame_shell,
        s_frame_fill, l_frame_fill, false},
    PLAIN("~coroutine_wrapper", "closed(coro().__await__())", PyCoroWrapper,
        N(F_OBJ, PyCoroWrapper, cw_coroutine, PyCoro_Type)),
    PLAIN("~async_generator_asend", "closed(agen().asend(None))", PyAsyncGenASend,
        N(F_OBJ, PyAsyncGenASend, ags_gen, PyAsyncGen_Type), M(F_OPT, PyAsyncGenASend, ags_sendval),
        M(F_INT, PyAsyncGenASend, ags_state)),
    PLAIN("~async_generator_athrow", "closed(agen().aclose())", PyAsyncGenAThrow,
        N(F_OBJ, PyAsyncGenAThrow, agt_gen, PyAsyncGen_Type), M(F_OPT, PyAsyncGenAThrow, agt_typ),
        M(F_OPT, PyAsyncGenAThrow, agt_tb), M(F_OPT, PyAsyncGenAThrow, agt_val),
        M(F_INT, PyAsyncGenAThrow, agt_state)),
    PLAIN("~traceback", "raised(KeyError()).__traceback__", PyTracebackObject,
        N(F_OPT, PyTracebackObject, tb_next, PyTraceBack_Type),
        N(F_OBJ, PyTracebackObject, tb_frame, PyFrame_Type), M(F_INT, PyTracebackObject, tb_lasti),
        M(F_INT, PyTracebackObject, tb_lineno)),
    PLAIN("~FrameLocalsProxy", "raised(KeyError()).__traceback__.tb_frame.f_locals", PyFrameLocalsProxyObject,
        N(F_OBJ, PyFrameLocalsProxyObject, frame, PyFrame_Type)),

    /* Weak references */
    {"~ReferenceType", "_weakref.ref(Seq)", sizeof(PyWeakReference), NULL, s_weakref_shell, l_weakref_shell,
        s_weakref_fill, l_weakref_fill, false},
    {"~ProxyType", "_weakref.proxy(_weakref)", sizeof(PyWeakReference), NULL, s_weakref_shell, l_weakref_shell,
        s_weakref_fill, l_weakref_fill, false},
    {"~CallableProxyType", "_weakref.proxy(Seq)", sizeof(PyWeakReference), NULL, s_weakref_shell, l_weakref_shell,
        s_weakref_fill, l_weakref_fill, false},

    /* Iterators */
    SEQITER("~iterator", PyBaseObject_Type, "iter(Seq())", seqiterobject, it_index, it_seq),
    PLAIN("~callable_iterator", "iter(int, 1)", calliterobject, M(F_OPT, calliterobject, it_callable),
        M(F_OPT, calliterobject, it_sentinel)),
    PLAIN("~anext_awaitable", "closed(anext(agen(), None))", anextawaitableobject,
        M(F_OBJ, anextawaitableobject, wrapped), M(F_OBJ, anextawaitableobject, default_value)),
    SEQITER("~list_iterator", PyList_Type, "iter([])", _PyListIterObject, it_index, it_seq),
    SEQITER("~list_reverseiterator", PyList_Type, "reversed([])", listreviterobject, it_index, it_seq),
    SEQITER("~tuple_iterator", PyTuple_Type, "iter(())", _PyTupleIterObject, it_index, it_seq),
    SEQITER("~str_iterator", PyUnicode_Type, "iter('\\u0416')", unicodeiterobject, it_index, it_seq),
    SEQITER("~str_ascii_iterator", PyUnicode_Type, "iter('a')", unicodeiterobject, it_index, it_seq),
    SEQITER("~bytes_iterator", PyBytes_Type, "iter(b'')", striterobject, it_index, it_seq),
    SEQITER("~bytearray_iterator", PyByteArray_Type, "iter(bytearray())", bytesiterobject, it_index, it_seq),
    {"~formatteriterator", "_string.formatter_parser('')", sizeof(formatteriterobject), FIELDS(
        N(F_OBJ, formatteriterobject, str, PyUnicode_Type), M(F_SSIZE, formatteriterobject, it_markup.start),
        M(F_SSIZE, formatteriterobject, it_markup.end)), NULL, NULL, NULL, l_formatteriter_fill, false},
    {"~fieldnameiterator", "_string.formatter_field_name_split('a')[1]", sizeof(fieldnameiterobject), FIELDS(
        N(F_OBJ, fieldnameiterobject, str, PyUnicode_Type), M(F_SSIZE, fieldnameiterobject, it_field.str.start),
        M(F_SSIZE, fieldnameiterobject, it_field.str.end), M(F_SSIZE, fieldnameiterobject, it_field.index)),
        NULL, NULL, NULL, l_fieldnameiter_fill, false},
    PLAIN("~range_iterator", "iter(range(1))", _PyRangeIterObject, M(F_LONG, _PyRangeIterObject, start),
        M(F_LONG, _PyRangeIterObject, step), M(F_LONG, _PyRangeIterObject, len)),
    PLAIN("~longrange_iterator", "iter(range(1 << 70))", longrangeiterobject,
        N(F_OBJ, longrangeiterobject, start, PyLong_Type),
        N(F_OBJ, longrangeiterobject, step, PyLong_Type), N(F_OBJ, longrangeiterobject, len, PyLong_Type)),
    PLAIN("builtins.enumerate", "enumerate([])", enumobject, M(F_SSIZE, enumobject, en_index),
        M(F_OPT, enumobject, en_sit), N(F_OPT, enumobject, en_result, PyTuple_Type),
        M(F_OPT, enumobject, en_longindex),
        M(F_OPT, enumobject, one)),
    SEQITER("builtins.reversed", PyBaseObject_Type, "reversed(Seq())", reversedobject, index, seq),
    PLAIN("builtins.zip", "zip()", zipobject, M(F_SSIZE, zipobject, tuplesize),
        N(F_OPT, zipobject, ittuple, PyTuple_Type),
        N(F_OPT, zipobject, result, PyTuple_Type), M(F_INT, zipobject, strict)),
    PLAIN("builtins.map", "map(len, [])", mapobject, N(F_OPT, mapobject, iters, PyTuple_Type),
        M(F_OPT, mapobject, func),
        M(F_INT, mapobject, strict)),
    PLAIN("builtins.filter", "filter(len, [])", filterobject, M(F_OPT, filterobject, func),
        M(F_OPT, filterobject, it)),
    {"~set_iterator", "iter(set())", sizeof(setiterobject), FIELDS(M(F_OPT, setiterobject, si_set),
        M(F_SSIZE, setiterobject, si_used), M(F_SSIZE, setiterobject, len)),
        NULL, NULL, s_setiter_fill, l_setiter_fill, false},
    DICTITER("~dict_keyiterator", "iter({})"),
    DICTITER("~dict_valueiterator", "iter({}.values())"),
    DICTITER("~dict_itemiterator", "iter({}.items())"),
    DICTITER("~dict_reversekeyiterator", "reversed({})"),
    DICTITER("~dict_reversevalueiterator", "reversed({}.values())"),
    DICTITER("~dict_reverseitemiterator", "reversed({}.items())"),
    DICTVIEW("~dict_keys", "{}.keys()"),
    DICTVIEW("~dict_values", "{}.values()"),
    DICTVIEW("~dict_items", "{}.items()"),
    DICTVIEW("~odict_keys", "_collections.OrderedDict().keys()"),
    DICTVIEW("~odict_values", "_collections.OrderedDict().values()"),
    DICTVIEW("~odict_items", "_collections.OrderedDict().items()"),
    {"~odict_iterator", "iter(_collections.OrderedDict())", sizeof(odictiterobject), FIELDS(
        M(F_INT, odictiterobject, kind), N(F_OPT, odictiterobject, di_odict, PyODict_Type),
        M(F_SSIZE, odictiterobject, di_size),
        M(F_OPT, odictiterobject, di_current), M(F_OPT, odictiterobject, di_result)),
        NULL, NULL, s_odictiter_fill, l_odictiter_fill, false},

    /* Buffers */
    {"~managedbuffer", NULL, 0, NULL, s_mbuf_shell, l_mbuf_shell, NULL, NULL, true},
    {"~_buffer_wrapper", "memoryview(Buf()).obj", sizeof(PyBufferWrapper), NULL, s_wrapper_shell, l_wrapper_shell,
        NULL, NULL, true},
    {"_io._BytesIOBuffer", "_io.BytesIO().getbuffer().obj", sizeof(bytesiobuf), NULL, s_bytesiobuf_shell,
        l_bytesiobuf_shell, NULL, NULL, true},
    {"builtins.memoryview", "memoryview(b'')", 0, NULL, s_memory_shell, l_memory_shell, NULL, NULL, true},
    {"~memory_iterator", "iter(memoryview(b''))", sizeof(memoryiterobject), FIELDS(
        M(F_SSIZE, memoryiterobject, it_index), N(F_OPT, memoryiterobject, it_seq, PyMemoryView_Type),
        M(F_SSIZE, memoryiterobject, it_length)), NULL, NULL, NULL, l_memoryiter_fill, false},

    /* Exceptions: those with no struct of their own are found through their bases */
    PLAIN("builtins.BaseException", "BaseException()", PyBaseExceptionObject, EXC_FIELDS),
    PLAIN("builtins.BaseExceptionGroup", "BaseExceptionGroup('', [KeyboardInterrupt()])", PyBaseExceptionGroupObject, EXC_FIELDS,
        M(F_OPT, PyBaseExceptionGroupObject, msg), N(F_OPT, PyBaseExceptionGroupObject, excs, PyTuple_Type),
        M(F_OPT, PyBaseExceptionGroupObject, excs_str)),
    PLAIN("builtins.SyntaxError", "SyntaxError()", PySyntaxErrorObject, EXC_FIELDS,
        M(F_OPT, PySyntaxErrorObject, msg), M(F_OPT, PySyntaxErrorObject, filename),
        M(F_OPT, PySyntaxErrorObject, lineno), M(F_OPT, PySyntaxErrorObject, offset),
        M(F_OPT, PySyntaxErrorObject, end_lineno), M(F_OPT, PySyntaxErrorObject, end_offset),
        M(F_OPT, PySyntaxErrorObject, text), M(F_OPT, PySyntaxErrorObject, print_file_and_line),
        M(F_OPT, PySyntaxErrorObject, metadata)),
    PLAIN("builtins.ImportError", "ImportError()", PyImportErrorObject, EXC_FIELDS,
        M(F_OPT, PyImportErrorObject, msg), M(F_OPT, PyImportErrorObject, name),
        M(F_OPT, PyImportErrorObject, path), M(F_OPT, PyImportErrorObject, name_from)),
#define UNICODE_ERROR(_name, _sample)                                       \
    PLAIN(_name, _sample, PyUnicodeErrorObject, EXC_FIELDS,                 \
        M(F_OPT, PyUnicodeErrorObject, encoding), M(F_OPT, PyUnicodeErrorObject, object), \
        M(F_SSIZE, PyUnicodeErrorObject, start), M(F_SSIZE, PyUnicodeErrorObject, end), \
        M(F_OPT, PyUnicodeErrorObject, reason))
    UNICODE_ERROR("builtins.UnicodeEncodeError", "UnicodeEncodeError('', '', 0, 0, '')"),
    UNICODE_ERROR("builtins.UnicodeDecodeError", "UnicodeDecodeError('', b'', 0, 0, '')"),
    UNICODE_ERROR("builtins.UnicodeTranslateError", "UnicodeTranslateError('', 0, 0, '')"),
    PLAIN("builtins.SystemExit", "SystemExit()", PySystemExitObject, EXC_FIELDS,
        M(F_OPT, PySystemExitObject, code)),
    PLAIN("builtins.OSError", "OSError()", PyOSErrorObject, EXC_FIELDS,
        M(F_OPT, PyOSErrorObject, myerrno), M(F_OPT, PyOSErrorObject, strerror),
        M(F_OPT, PyOSErrorObject, filename), M(F_OPT, PyOSErrorObject, filename2),
        M(F_SSIZE, PyOSErrorObject, written)),
    PLAIN("builtins.StopIteration", "StopIteration()", PyStopIterationObject, EXC_FIELDS,
        M(F_OPT, PyStopIterationObject, value)),
    PLAIN("builtins.NameError", "NameError()", PyNameErrorObject, EXC_FIELDS,
        M(F_OPT, PyNameErrorObject, name)),
    PLAIN("builtins.AttributeError", "AttributeError()", PyAttributeErrorObject, EXC_FIELDS,
        M(F_OPT, PyAttributeErrorObject, obj), M(F_OPT, PyAttributeErrorObject, name)),

    /* Types of types */
    PLAIN("~GenericAlias", "list[int]", gaobject, M(F_OPT, gaobject, origin),
        N(F_OPT, gaobject, args, PyTuple_Type),
        N(F_OPT, gaobject, parameters, PyTuple_Type), M(F_BOOL, gaobject, starred),
        M(F_FUNC, gaobject, vectorcall)),
    PLAIN("~generic_alias_iterator", "iter(list[int])", gaiterobject, M(F_OPT, gaiterobject, obj)),
    PLAIN("~Union", "int | str", unionobject, N(F_OPT, unionobject, args, PyTuple_Type),
        M(F_OPT, unionobject, hashable_args),
        M(F_OPT, unionobject, unhashable_args), N(F_OPT, unionobject, parameters, PyTuple_Type)),
    PLAIN("~TypeAliasType", "tdefs()[0]", typealiasobject, N(F_OPT, typealiasobject, name, PyUnicode_Type),
        M(F_OPT, typealiasobject, qualname), M(F_OPT, typealiasobject, type_params),
        M(F_OPT, typealiasobject, compute_value), M(F_OPT, typealiasobject, value),
        M(F_OPT, typealiasobject, module)),
    PLAIN("~TypeVar", "tdefs()[1]", typevarobject, N(F_OPT, typevarobject, name, PyUnicode_Type),
        M(F_OPT, typevarobject, bound),
        M(F_OPT, typevarobject, evaluate_bound), M(F_OPT, typevarobject, constraints),
        M(F_OPT, typevarobject, evaluate_constraints), M(F_OPT, typevarobject, default_value),
        M(F_OPT, typevarobject, evaluate_default), M(F_BOOL, typevarobject, covariant),
        M(F_BOOL, typevarobject, contravariant), M(F_BOOL, typevarobject, infer_variance)),
    PLAIN("~TypeVarTuple", "tdefs()[2]", typevartupleobject, N(F_OPT, typevartupleobject, name, PyUnicode_Type),
        M(F_OPT, typevartupleobject, bound), M(F_OPT, typevartupleobject, default_value),
        M(F_OPT, typevartupleobject, evaluate_default), M(F_BOOL, typevartupleobject, covariant),
        M(F_BOOL, typevartupleobject, contravariant), M(F_BOOL, typevartupleobject, infer_variance)),
    PLAIN("~ParamSpec", "tdefs()[3]", paramspecobject, N(F_OPT, paramspecobject, name, PyUnicode_Type),
        M(F_OPT, paramspecobject, bound),
        M(F_OPT, paramspecobject, default_value), M(F_OPT, paramspecobject, evaluate_default),
        M(F_BOOL, paramspecobject, covariant), M(F_BOOL, paramspecobject, contravariant),
        M(F_BOOL, paramspecobject, infer_variance)),
    PLAIN("~ParamSpecArgs", "tdefs()[3].args", paramspecattrobject, M(F_OPT, paramspecattrobject, __origin__)),
    PLAIN("~ParamSpecKwargs", "tdefs()[3].kwargs", paramspecattrobject,
        M(F_OPT, paramspecattrobject, __origin__)),
    PLAIN("~_ConstEvaluator", "const_evaluator()", constevaluatorobject, M(F_OPT, constevaluatorobject, value)),
    PLAIN("builtins.sentinel", "sentinel('x')", sentinelobject, N(F_OPT, sentinelobject, name, PyUnicode_Type),
        M(F_OPT, sentinelobject, module), M(F_OPT, sentinelobject, repr)),
    PLAIN("~Template", "t''", templateobject, N(F_OPT, templateobject, strings, PyTuple_Type),
        N(F_OPT, templateobject, interpolations, PyTuple_Type)),
    PLAIN("~TemplateIter", "iter(t'')", templateiterobject, M(F_OPT, templateiterobject, stringsiter),
        M(F_OPT, templateiterobject, interpolationsiter), M(F_INT, templateiterobject, from_strings)),
    PLAIN("~Interpolation", "t'{0}'.interpolations[0]", interpolationobject,
        M(F_OPT, interpolationobject, value),
        M(F_OPT, interpolationobject, expression), M(F_OPT, interpolationobject, conversion),
        M(F_OPT, interpolationobject, format_spec)),
    PLAIN("~lazy_import", "lazy()", PyLazyImportObject, M(F_OPT, PyLazyImportObject, lz_builtins),
        M(F_OPT, PyLazyImportObject, lz_from), M(F_OPT, PyLazyImportObject, lz_attr),
        M(F_OPT, PyLazyImportObject, lz_code), M(F_INT, PyLazyImportObject, lz_instr_offset)),
    PLAIN("~_abc_data", "abc_data()", _abc_data, M(F_OPT, _abc_data, _abc_registry)),

    /* itertools */
    PLAIN("itertools.batched", "itertools.batched([], 1)", batchedobject, M(F_OPT, batchedobject, it),
        M(F_SSIZE, batchedobject, batch_size), M(F_BOOL, batchedobject, strict)),
    PLAIN("itertools.pairwise", "itertools.pairwise([])", pairwiseobject, M(F_OPT, pairwiseobject, it),
        M(F_OPT, pairwiseobject, old), N(F_OPT, pairwiseobject, result, PyTuple_Type)),
    PLAIN("itertools.groupby", "itertools.groupby([])", groupbyobject, M(F_OPT, groupbyobject, it),
        M(F_OPT, groupbyobject, keyfunc), M(F_OPT, groupbyobject, tgtkey), M(F_OPT, groupbyobject, currkey),
        M(F_OPT, groupbyobject, currvalue), M(F_MODSTATE, groupbyobject, state)),
    {"~_grouper", "next(itertools.groupby([1]))[1]", sizeof(_grouperobject), FIELDS(M(F_OPT, _grouperobject, parent),
        M(F_OPT, _grouperobject, tgtkey)), NULL, NULL, s_grouper_fill, l_grouper_fill, false},
    PLAIN("itertools._tee", "itertools.tee([])[0]", teeobject, M(F_OPT, teeobject, dataobj),
        M(F_INT, teeobject, index),
        M(F_MODSTATE, teeobject, state)),
    {"itertools._tee_dataobject", "itertools._tee_dataobject(iter([]), [], None)", sizeof(teedataobject), FIELDS(
        M(F_OPT, teedataobject, it), M(F_INT, teedataobject, numread), M(F_OPT, teedataobject, nextlink)),
        NULL, NULL, s_teedata_fill, l_teedata_fill, false},
    PLAIN("itertools.cycle", "itertools.cycle([])", cycleobject, M(F_OPT, cycleobject, it),
        M(F_OPT, cycleobject, saved),
        M(F_SSIZE, cycleobject, index)),
    PLAIN("itertools.dropwhile", "itertools.dropwhile(0, [])", dropwhileobject, M(F_OPT, dropwhileobject, func),
        M(F_OPT, dropwhileobject, it), M(F_LONG, dropwhileobject, start)),
    PLAIN("itertools.takewhile", "itertools.takewhile(0, [])", takewhileobject, M(F_OPT, takewhileobject, func),
        M(F_OPT, takewhileobject, it), M(F_LONG, takewhileobject, stop)),
    PLAIN("itertools.islice", "itertools.islice([], 1)", isliceobject, M(F_OPT, isliceobject, it),
        M(F_SSIZE, isliceobject, next), M(F_SSIZE, isliceobject, stop), M(F_SSIZE, isliceobject, step),
        M(F_SSIZE, isliceobject, cnt)),
    PLAIN("itertools.starmap", "itertools.starmap(0, [])", starmapobject, M(F_OPT, starmapobject, func),
        M(F_OPT, starmapobject, it)),
    PLAIN("itertools.chain", "itertools.chain()", chainobject, M(F_OPT, chainobject, source),
        M(F_OPT, chainobject, active)),
    {"itertools.product", "itertools.product()", sizeof(productobject), FIELDS(N(F_OPT, productobject, pools, PyTuple_Type),
        N(F_OPT, productobject, result, PyTuple_Type), M(F_INT, productobject, stopped)),
        NULL, NULL, s_product_fill, l_product_fill, false},
    {"itertools.combinations", "itertools.combinations([], 0)", sizeof(combinationsobject), FIELDS(
        N(F_OPT, combinationsobject, pool, PyTuple_Type),
        N(F_OPT, combinationsobject, result, PyTuple_Type), M(F_SSIZE, combinationsobject, r),
        M(F_INT, combinationsobject, stopped)), NULL, NULL, s_combinations_fill, l_combinations_fill, false},
    /* Of the same layout as combinations */
    {"itertools.combinations_with_replacement", "itertools.combinations_with_replacement([], 0)", sizeof(cwrobject),
        FIELDS(N(F_OPT, cwrobject, pool, PyTuple_Type), N(F_OPT, cwrobject, result, PyTuple_Type),
        M(F_SSIZE, cwrobject, r),
        M(F_INT, cwrobject, stopped)), NULL, NULL, s_combinations_fill, l_combinations_fill, false},
    {"itertools.permutations", "itertools.permutations([])", sizeof(permutationsobject), FIELDS(
        N(F_OPT, permutationsobject, pool, PyTuple_Type), N(F_OPT, permutationsobject, result, PyTuple_Type),
        M(F_SSIZE, permutationsobject, r), M(F_INT, permutationsobject, stopped)),
        NULL, NULL, s_permutations_fill, l_permutations_fill, false},
    PLAIN("itertools.accumulate", "itertools.accumulate([])", accumulateobject,
        M(F_OPT, accumulateobject, total),
        M(F_OPT, accumulateobject, it), M(F_OPT, accumulateobject, binop), M(F_OPT, accumulateobject, initial),
        M(F_MODSTATE, accumulateobject, state)),
    PLAIN("itertools.compress", "itertools.compress([], [])", compressobject, M(F_OPT, compressobject, data),
        M(F_OPT, compressobject, selectors)),
    PLAIN("itertools.filterfalse", "itertools.filterfalse(0, [])", filterfalseobject,
        M(F_OPT, filterfalseobject, func),
        M(F_OPT, filterfalseobject, it)),
    PLAIN("itertools.count", "itertools.count()", countobject, M(F_SSIZE, countobject, cnt),
        M(F_OPT, countobject, long_cnt), M(F_OPT, countobject, long_step)),
    PLAIN("itertools.repeat", "itertools.repeat(0)", repeatobject, M(F_OPT, repeatobject, element),
        M(F_SSIZE, repeatobject, cnt)),
    PLAIN("itertools.zip_longest", "itertools.zip_longest()", ziplongestobject,
        M(F_SSIZE, ziplongestobject, tuplesize),
        M(F_SSIZE, ziplongestobject, numactive), M(F_OPT, ziplongestobject, ittuple),
        M(F_OPT, ziplongestobject, result), M(F_OPT, ziplongestobject, fillvalue)),

    /* _collections */
    {"_collections.deque", "_collections.deque()", sizeof(dequeobject), NULL, NULL, l_plain_shell,
        s_deque_fill, l_deque_fill, false},
#define DEQUEITER(_name, _sample)                                           \
    {_name, _sample, sizeof(dequeiterobject), FIELDS(M(F_OBJ, dequeiterobject, deque), \
        M(F_SSIZE, dequeiterobject, counter)), NULL, NULL, s_dequeiter_fill, l_dequeiter_fill, false}
    DEQUEITER("_collections._deque_iterator", "iter(_collections.deque())"),
    DEQUEITER("_collections._deque_reverse_iterator", "reversed(_collections.deque())"),
    {"_collections.defaultdict", "_collections.defaultdict()", sizeof(defdictobject), NULL, NULL, l_dict_shell,
        s_defaultdict_fill, l_defaultdict_fill, false},
    {"_collections.OrderedDict", "_collections.OrderedDict()", sizeof(struct _odictobject), NULL, NULL, l_plain_shell,
        s_odict_fill, l_odict_fill, false},
    PLAIN("_collections._tuplegetter", "_collections._tuplegetter(0, '')", _tuplegetterobject,
        M(F_SSIZE, _tuplegetterobject, index), M(F_OPT, _tuplegetterobject, doc)),

    /* _functools, _operator */
    /* Regular expressions: the code words are what _sre.compile takes, and checks */
    {"~re.Pattern", "_sre.compile('', 0, [1], 0, {}, ())", sizeof(PatternObject), FIELDS(
        M(F_OPT, PatternObject, groupindex), M(F_OPT, PatternObject, indexgroup)),
        s_pattern_shell, l_pattern_shell, NULL, NULL, false},
    {"~re.Match", "_sre.compile('', 0, [1], 0, {}, ()).match('')", sizeof(MatchObject), FIELDS(
        M(F_OPT, MatchObject, regs)), s_match_shell, l_match_shell, NULL, NULL, false},
    {"~_sre.SRE_Scanner", "_sre.compile('', 0, [1], 0, {}, ()).scanner('')", sizeof(ScannerObject), NULL,
        s_scanner_shell, l_scanner_shell, NULL, NULL, false},
    PLAIN("_ast.AST", "_ast.AST()", AST_object, M(F_OPT, AST_object, dict)),
    PLAIN("_functools.partial", "_functools.partial(len)", partialobject, M(F_OPT, partialobject, fn),
        M(F_OPT, partialobject, args), M(F_OPT, partialobject, kw), M(F_OPT, partialobject, dict),
        M(F_OPT, partialobject, placeholder), M(F_SSIZE, partialobject, phcount),
        M(F_FUNC, partialobject, vectorcall)),
    PLAIN("~KeyWrapper", "_functools.cmp_to_key(len)", keyobject, M(F_OPT, keyobject, cmp),
        M(F_OPT, keyobject, object)),
    {"_functools._lru_cache_wrapper", "lru(1)", sizeof(lru_cache_object), FIELDS(M(F_INT, lru_cache_object, typed),
        M(F_SSIZE, lru_cache_object, hits), M(F_OPT, lru_cache_object, func),
        M(F_SSIZE, lru_cache_object, maxsize),
        M(F_SSIZE, lru_cache_object, misses), M(F_OPT, lru_cache_object, cache_info_type),
        M(F_OPT, lru_cache_object, dict)), NULL, l_lru_shell, s_lru_fill, l_lru_fill, false},
    PLAIN("_operator.itemgetter", "_operator.itemgetter(0)", itemgetterobject,
        M(F_SSIZE, itemgetterobject, nitems),
        M(F_OPT, itemgetterobject, item), M(F_SSIZE, itemgetterobject, index),
        M(F_FUNC, itemgetterobject, vectorcall)),
    PLAIN("_operator.attrgetter", "_operator.attrgetter('a')", attrgetterobject,
        M(F_SSIZE, attrgetterobject, nattrs),
        M(F_OPT, attrgetterobject, attr), M(F_FUNC, attrgetterobject, vectorcall)),
    PLAIN("_operator.methodcaller", "_operator.methodcaller('a')", methodcallerobject,
        M(F_OPT, methodcallerobject, name), M(F_OPT, methodcallerobject, args),
        M(F_OPT, methodcallerobject, kwds),
        M(F_OPT, methodcallerobject, vectorcall_args), M(F_OPT, methodcallerobject, vectorcall_kwnames),
        M(F_FUNC, methodcallerobject, vectorcall)),

    /* Others */
    {"array.array", "array.array('b')", sizeof(arrayobject), NULL, s_array_shell, l_array_shell, NULL, NULL, true},
    {"~arrayiterator", "iter(array.array('b'))", sizeof(arrayiterobject), FIELDS(M(F_SSIZE, arrayiterobject, index),
        M(F_OPT, arrayiterobject, ao)), NULL, NULL, NULL, l_arrayiter_fill, false},
    {"~ContextVar", "_contextvars.ContextVar('x')", sizeof(struct _pycontextvarobject), FIELDS(
        M(F_OBJ, struct _pycontextvarobject, var_name), M(F_OPT, struct _pycontextvarobject, var_default)),
        NULL, NULL, NULL, l_contextvar_fill, false},
    {"~Context", "_contextvars.Context()", 0, NULL, NULL, l_context_shell, s_context_fill, l_context_fill, false},
    PLAIN("~Token", "_contextvars.ContextVar('x').set(0)", struct _pycontexttokenobject,
        M(F_OPT, struct _pycontexttokenobject, tok_ctx), M(F_OPT, struct _pycontexttokenobject, tok_var),
        M(F_OPT, struct _pycontexttokenobject, tok_oldval), M(F_INT, struct _pycontexttokenobject, tok_used)),
    PLAIN("_random.Random", "_random.Random(0)", RandomObject, M(F_INT, RandomObject, index),
        M(F_RAW, RandomObject, state)),
    {"_struct.Struct", "_struct.Struct('b')", 0, NULL, s_struct_shell, l_new_shell, NULL, NULL, true},
    {"_io.StringIO", "_io.StringIO()", 0, NULL, NULL, l_init_shell, s_state_fill, l_state_fill, false},
    {"_io.BytesIO", "_io.BytesIO()", sizeof(bytesio), FIELDS(N(F_OPT, bytesio, dict, PyDict_Type)), s_bytesio_shell,
        l_bytesio_shell, NULL, NULL, false},
#define IOBASE(_name)                                                       \
    PLAIN("_io." _name, "_io." _name "()", iobase, N(F_OPT, iobase, dict, PyDict_Type))
    IOBASE("_IOBase"),
    IOBASE("_RawIOBase"),
    IOBASE("_BufferedIOBase"),
    IOBASE("_TextIOBase"),
    PLAIN("_io.IncrementalNewlineDecoder", "_io.IncrementalNewlineDecoder(None, False)", nldecoder_object,
        M(F_OPT, nldecoder_object, decoder), M(F_OPT, nldecoder_object, errors), M(F_INT, nldecoder_object, bits)),
    {"~typing.Generic", "[t for t in types_of_c() if t.__name__ == 'Generic'][0]()", sizeof(PyObject), NULL, NULL, NULL, NULL, NULL, false},
    {"_datetime.timedelta", "_datetime.timedelta()", 0, NULL, s_reduce_shell, l_new_shell, NULL, NULL, true},
    {"_datetime.date", "_datetime.date(1, 1, 1)", 0, NULL, s_reduce_shell, l_new_shell, NULL, NULL, true},
    {"_datetime.datetime", "_datetime.datetime(1, 1, 1)", 0, NULL, s_reduce_shell, l_new_shell, NULL, NULL, true},
    {"_datetime.time", "_datetime.time()", 0, NULL, s_reduce_shell, l_new_shell, NULL, NULL, true},
    PLAIN("_datetime.timezone", "_datetime.timezone.utc", PyDateTime_TimeZone,
        M(F_OPT, PyDateTime_TimeZone, offset),
        M(F_OPT, PyDateTime_TimeZone, name)),
    {"_datetime.tzinfo", "_datetime.tzinfo()", sizeof(PyObject), NULL, NULL, NULL, NULL, NULL, false},
    {0}
};

/* The two kinds that are not found by a type in the table */
static const struct kind s_custom_kind = {.name = "~custom"};
static const struct kind s_type_kind = {.name = "~type"};

/* COMMIT -------------------------------------------------------------------*/

/* The key that is under way of being hashed may hold containers whose contents wait too */
static bool commit_one(struct lod *l, size_t idx);

static bool settle(struct lod *l, PyObject *key)
{
    uint32_t idx;
    if(lookup(l->pend_of, key, &idx))
        return commit_one(l, idx);
    if(!PyTuple_Check(key))
        return true;
    CHK(!Py_EnterRecursiveCall(" while unpickling a key"));
    bool ret = true;
    for(Py_ssize_t i = 0; ret && i < PyTuple_GET_SIZE(key); i++) {
        PyObject *item = PyTuple_GET_ITEM(key, i);
        ret = !item || settle(l, item);
    }
    Py_LeaveRecursiveCall();
    return ret;
}

static bool fill_dict(PyObject *dict, PyObject **items, Py_ssize_t n)
{
    for(Py_ssize_t i = 0; i < n; i += 2) {
        CHK(!PyDict_SetItem(dict, items[i], items[i + 1]));
    }
    return true;
}

static bool commit_dict(struct lod *l, struct pend *p)
{
    if(p->what == PEND_DICT)
        return fill_dict(p->obj, p->items, p->nitems);
    if(p->what == PEND_ODICT) {
        for(Py_ssize_t i = 0; i < p->nitems; i += 2) {
            CHK(!PyODict_SetItem(p->obj, p->items[i], p->items[i + 1]));
        }
        return true;
    }
    /* A frozendict: filled as a dict, whose table it then takes over */
    (void)l;
    PyObject *temp = PyDict_New();
    CHK(temp);
    bool ret = fill_dict(temp, p->items, p->nitems);
    if(ret) {
        PyDictObject *from = (PyDictObject*)temp, *to = (PyDictObject*)p->obj;
        PyDictKeysObject *keys = to->ma_keys;
        to->ma_keys = from->ma_keys;
        to->ma_used = from->ma_used;
        from->ma_keys = keys;
        from->ma_used = 0;
    }
    Py_DECREF(temp);
    return ret;
}

static bool commit_one(struct lod *l, size_t idx)
{
    struct pend p = l->pend[idx];
    if(p.done)
        return true;
    /* Set first, as a set may be within its own key */
    l->pend[idx].done = true;
    for(Py_ssize_t i = 0; i < p.nitems; i += p.what == PEND_SET ? 1 : 2) {
        CHK(p.items[i] || corrupt(l, "a key is missing"));
        CHK(settle(l, p.items[i]));
    }
    if(p.what == PEND_SET)
        return set_place((PySetObject*)p.obj, &p);
    for(Py_ssize_t i = 1; i < p.nitems; i += 2) {
        CHK(p.items[i] || corrupt(l, "a value is missing"));
    }
    return commit_dict(l, &p);
}

static bool commit_type(struct lod *l, struct pend *p)
{
    PyTypeObject *type = (PyTypeObject*)p->obj;
    PyObject **tail = p->items + p->nitems - 3;
    for(Py_ssize_t i = 0; i < p->nitems; i++) {
        CHK(p->items[i] || corrupt(l, "a class misses something"));
    }
    if(!PyTuple_CheckExact(tail[0]) || !PyTuple_CheckExact(tail[1]) || !PyUnicode_Check(tail[2])
    || PyTuple_GET_SIZE(tail[0]) != PyTuple_GET_SIZE(type->tp_bases))
        return corrupt(l, "a class has no bases");
    for(Py_ssize_t i = 0; i < PyTuple_GET_SIZE(tail[0]); i++) {
        if(PyTuple_GET_ITEM(tail[0], i) != PyTuple_GET_ITEM(type->tp_bases, i))
            return corrupt(l, "a class has other bases");
    }
    for(Py_ssize_t i = 0; i < PyTuple_GET_SIZE(tail[1]); i++) {
        if(!PyTuple_GET_ITEM(tail[1], i) || !PyType_Check(PyTuple_GET_ITEM(tail[1], i)))
            return corrupt(l, "a class's order of bases is wrong");
    }
    PyDict_Clear(type->tp_dict);
    CHK(fill_dict(type->tp_dict, p->items, p->nitems - 3));
    Py_SETREF(type->tp_bases, Py_NewRef(tail[0]));
    Py_SETREF(type->tp_mro, Py_NewRef(tail[1]));
    Py_SETREF(((PyHeapTypeObject*)type)->ht_qualname, Py_NewRef(tail[2]));
    unsigned long mask = Py_TPFLAGS_IS_ABSTRACT | Py_TPFLAGS_SEQUENCE | Py_TPFLAGS_MAPPING;
    type->tp_flags = (type->tp_flags & ~mask) | (p->a & mask);
    PyType_Modified(type);
    return true;
}

/* Once more through the class's own setter, which finds the C functions for __len__ and
 * its like, for this class and those below it
 */
static bool commit_type_slots(struct pend *p)
{
    for(Py_ssize_t i = 0; i < p->nitems - 3; i += 2) {
        PyObject *key = p->items[i];
        if(!PyUnicode_CheckExact(key) || PyUnicode_GET_LENGTH(key) < 5 || PyUnicode_READ_CHAR(key, 0) != '_'
        || PyUnicode_READ_CHAR(key, 1) != '_' || PyUnicode_READ_CHAR(key, PyUnicode_GET_LENGTH(key) - 1) != '_')
            continue;
        PyObject *descr = _PyType_Lookup(&PyType_Type, key);
        if(descr && Py_TYPE(descr)->tp_descr_set)
            continue;
        CHK(!PyType_Type.tp_setattro(p->obj, key, p->items[i + 1]));
    }
    return true;
}

static bool is_deque(PyObject *obj)
{
    const struct kind *kind = kind_of(Py_TYPE(obj));
    PyErr_Clear();
    return kind && kind->load_fill == l_deque_fill;
}

static bool commit_iter(struct lod *l, struct pend *p)
{
    switch(p->what) {
    case PEND_DICTITER: {
        dictiterobject *di = (dictiterobject*)p->obj;
        if(!di->di_dict)
            return true;
        if(!PyAnyDict_Check(di->di_dict))
            return corrupt(l, "an iterator over a dict has none");
        bool rev = dictiter_reversed(p->obj);
        di->di_pos = (rev && p->a == 0) ? -1 : dict_pos(di->di_dict, p->a) - rev;
        return true;
    }
    case PEND_SETITER: {
        setiterobject *si = (setiterobject*)p->obj;
        if(!si->si_set)
            return true;
        if(!PyAnySet_Check(si->si_set))
            return corrupt(l, "an iterator over a set has none");
        Py_ssize_t n = p->a, i = 0;
        for(; n > 0 && i <= si->si_set->mask; i++) {
            PyObject *key = si->si_set->table[i].key;
            n -= key && key != s_set_dummy;
        }
        si->si_pos = i;
        return true;
    }
    case PEND_ODICTITER: {
        odictiterobject *di = (odictiterobject*)p->obj;
        if(di->di_odict)
            di->di_state = di->di_odict->od_state - !p->a;
        return true;
    }
    case PEND_DEQUEITER: {
        dequeiterobject *it = (dequeiterobject*)p->obj;
        dequeobject *deque = it->deque;
        if(!is_deque((PyObject*)deque))
            return corrupt(l, "an iterator over a deque has none");
        bool rev = strstr(Py_TYPE(it)->tp_name, "reverse") != NULL;
        it->state = deque->state - !p->a;
        if(!p->a)
            return true;
        Py_ssize_t n = Py_SIZE(deque);
        if(it->counter < 0 || it->counter > n)
            return corrupt(l, "an iterator over a deque is out of range");
        Py_ssize_t at = deque->leftindex + (rev ? it->counter - 1 : n - it->counter);
        it->b = deque->leftblock;
        for(; at >= BLOCKLEN && it->b->rightlink; at -= BLOCKLEN) {
            it->b = it->b->rightlink;
        }
        it->index = at;
        return true;
    }
    default:
        return true;
    }
}

static bool double_key(void)
{
    PyErr_SetString(PyExc_RuntimeError, "Corrupted pickle stream: an lru_cache has a key twice");
    return false;
}

static bool commit_lru(struct pend *p)
{
    lru_cache_object *lru = (lru_cache_object*)p->obj;
    lru_list_elem **links = PF_CALLOC(p->nnums + 1, sizeof(lru_list_elem*));
    if(!links) {
        PyErr_NoMemory();
        return false;
    }
    bool ret = true;
    for(Py_ssize_t i = 0; ret && i < p->nitems; i += 2) {
        Py_hash_t hash = p->items[i] && p->items[i + 1] ? PyObject_Hash(p->items[i]) : -1;
        lru_list_elem *link = hash != -1 ? PyObject_New(lru_list_elem, lru->lru_list_elem_type) : NULL;
        if(!link) {
            if(!PyErr_Occurred())
                PyErr_SetString(PyExc_RuntimeError, "Corrupted pickle stream: an lru_cache misses an entry");
            ret = false;
            break;
        }
        link->hash = hash;
        link->key = Py_NewRef(p->items[i]);
        link->result = Py_NewRef(p->items[i + 1]);
        ret = !_PyDict_SetItem_KnownHash(lru->cache, link->key, (PyObject*)link, hash);
        /* The list's reference is a borrowed one */
        links[i / 2] = link;
        Py_DECREF(link);
    }
    ret = ret && (PyDict_GET_SIZE(lru->cache) == p->nnums || double_key());
    for(Py_ssize_t i = 0; ret && i < p->nnums; i++) {
        lru_list_elem *link = links[p->nums[i]];
        link->prev = lru->root.prev;
        link->next = &lru->root;
        link->prev->next = lru->root.prev = link;
    }
    PF_FREE(links);
    return ret;
}

static bool commit_context(struct pend *p)
{
    CHK(!PyContext_Enter(p->obj));
    bool ret = true;
    for(Py_ssize_t i = 0; ret && i < p->nitems; i += 2) {
        PyObject *token = PyContextVar_CheckExact(p->items[i]) ? PyContextVar_Set(p->items[i], p->items[i + 1]) : NULL;
        ret = token != NULL;
        Py_XDECREF(token);
    }
    return !PyContext_Exit(p->obj) && ret;
}

/* Holds what was in the container until the load is over: to let go of it may run code */
static bool commit_named(struct pend *p, PyObject *old)
{
    PyObject *obj = p->obj;
    if(p->what == PEND_NAMED_LIST) {
        PyObject *was = PyList_GetSlice(obj, 0, PyList_GET_SIZE(obj));
        PyObject *next = PyList_New(p->nitems);
        for(Py_ssize_t i = 0; next && i < p->nitems; i++) {
            PyList_SET_ITEM(next, i, Py_NewRef(p->items[i]));
        }
        bool ret = was && next && !PyList_Append(old, was)
                && !PyList_SetSlice(obj, 0, PyList_GET_SIZE(obj), next);
        Py_XDECREF(was);
        Py_XDECREF(next);
        return ret;
    }
    if(p->what == PEND_NAMED_SET) {
        PyObject *was = PySet_New(obj);
        bool ret = was && !PyList_Append(old, was) && !PySet_Clear(obj);
        Py_XDECREF(was);
        for(Py_ssize_t i = 0; ret && i < p->nitems; i++) {
            ret = !PySet_Add(obj, p->items[i]);
        }
        return ret;
    }
    if(p->what == PEND_NAMED_DICT) {
        PyObject *was = PyDict_Copy(obj);
        bool ret = was && !PyList_Append(old, was);
        Py_XDECREF(was);
        CHK(ret);
        PyDict_Clear(obj);
        return fill_dict(obj, p->items, p->nitems);
    }

    /* A class of the standard library: only what differs, through its own setter */
    PyTypeObject *type = (PyTypeObject*)obj;
    PyObject *next = PyDict_New(), *was = PyDict_Copy(type->tp_dict);
    bool ret = next && was && fill_dict(next, p->items, p->nitems) && !PyList_Append(old, was);
    Py_ssize_t pos = 0;
    PyObject *key, *value;
    while(ret && PyDict_Next(next, &pos, &key, &value)) {
        if(PyDict_GetItemWithError(was, key) != value)
            ret = !PyDict_SetItem(type->tp_dict, key, value);
    }
    pos = 0;
    while(ret && PyDict_Next(was, &pos, &key, NULL)) {
        if(!PyDict_Contains(next, key))
            ret = !PyDict_DelItem(type->tp_dict, key);
    }
    PyType_Modified(type);
    pos = 0;
    while(ret && PyDict_Next(next, &pos, &key, &value)) {
        PyObject *before = PyDict_GetItemWithError(was, key);
        PyObject *descr = PyUnicode_CheckExact(key) ? _PyType_Lookup(&PyType_Type, key) : NULL;
        if(before != value && PyUnicode_CheckExact(key) && !(descr && Py_TYPE(descr)->tp_descr_set))
            ret = !PyType_Type.tp_setattro(obj, key, value);
    }
    Py_XDECREF(next);
    Py_XDECREF(was);
    return ret && !PyErr_Occurred();
}

static bool l_commit(struct lod *l, PyObject *old)
{
    for(size_t i = 0; i < l->npend; i++) {
        struct pend *p = &l->pend[i];
        if(p->what == PEND_TYPE)
            CHK(commit_type(l, p));
        if(p->what >= PEND_NAMED_DICT) {
            for(Py_ssize_t j = 0; j < p->nitems; j++) {
                CHK(p->items[j] || corrupt(l, "an entry is missing"));
            }
        }
    }
    for(size_t i = 0; i < l->npend; i++) {
        if(l->pend[i].what == PEND_TYPE)
            CHK(commit_type_slots(&l->pend[i]));
    }
    for(size_t i = 0; i < l->npend; i++) {
        if(l->pend[i].what == PEND_FRAME) {
            PyObject *obj = l->pend[i].obj;
            CHK(!(PyFrame_Check(obj) ? S_Frame_Fill(obj, l->pend[i].aux) : S_Gen_Fill(obj, l->pend[i].aux)));
        }
    }
    /* A script's __hash__ may look into containers that wait: those come first which need none */
    for(int user = 0; user < 2; user++) {
        for(size_t i = 0; i < l->npend; i++) {
            enum pend_what what = l->pend[i].what;
            if((what == PEND_DICT || what == PEND_SET || what == PEND_ODICT || what == PEND_FROZENDICT)
            && l->pend[i].user_code == user)
                CHK(commit_one(l, i));
        }
    }
    for(size_t i = 0; i < l->npend; i++) {
        struct pend *p = &l->pend[i];
        if(p->what == PEND_LRU)
            CHK(commit_lru(p));
        if(p->what == PEND_CONTEXT)
            CHK(commit_context(p));
    }
    for(size_t i = 0; i < l->npend; i++) {
        if(l->pend[i].what >= PEND_NAMED_DICT)
            CHK(commit_named(&l->pend[i], old));
    }
    for(size_t i = 0; i < l->npend; i++) {
        CHK(commit_iter(l, &l->pend[i]));
    }
    return true;
}

/* THE INDEX OF NAMES -------------------------------------------------------*/

static bool name_as(PyObject *obj, PyObject *name)
{
    return PyDict_SetDefault(s_by_name, name, obj) != NULL;
}

/* 'fresh' tells whether the object had no name before */
static bool add_named(PyObject *obj, PyObject *name, enum name_fill fill, bool session, bool *fresh)
{
    uint32_t idx;
    *fresh = !lookup(s_named_of, obj, &idx);
    if(!*fresh)
        return name_as(obj, name);
    /* The dictionary of a class has an entry named __dict__ too */
    PyObject *there = PyDict_GetItemWithError(s_by_name, name);
    if(there && there != obj) {
        PyObject *next = PyUnicode_FromFormat("%U'", name);
        bool ret = next && add_named(obj, next, fill, session, fresh);
        Py_XDECREF(next);
        return ret;
    }
    CHK(name_as(obj, name));
    if(s_nnamed == s_named_cap) {
        size_t ncap = s_named_cap ? s_named_cap * 2 : 4096;
        struct named *next = PF_REALLOC(s_named, ncap * sizeof(struct named));
        if(!next) {
            PyErr_NoMemory();
            return false;
        }
        s_named = next;
        s_named_cap = ncap;
    }
    CHK(insert(s_named_of, obj, s_nnamed));
    s_named[s_nnamed++] = (struct named){Py_NewRef(obj), Py_NewRef(name), fill, session, false, 0};
    PyMethodDef *def = methoddef_of(obj);
    if(def && !lookup(s_methods, def, &idx))
        CHK(insert(s_methods, def, s_nnamed - 1));
    return true;
}

static bool is_value(PyObject *obj)
{
    return obj == Py_None || PyUnicode_CheckExact(obj) || PyLong_CheckExact(obj) || PyBool_Check(obj)
        || PyFloat_CheckExact(obj) || PyBytes_CheckExact(obj) || PyComplex_CheckExact(obj)
        || (PyTuple_CheckExact(obj) && PyTuple_GET_SIZE(obj) == 0);
}

static bool index_code(PyObject *code, PyObject *name)
{
    bool fresh;
    CHK(add_named(code, name, FILL_NONE, false, &fresh));
    if(!fresh)
        return true;
    PyObject *consts = ((PyCodeObject*)code)->co_consts;
    for(Py_ssize_t i = 0; i < PyTuple_GET_SIZE(consts); i++) {
        if(!PyCode_Check(PyTuple_GET_ITEM(consts, i)))
            continue;
        PyObject *sub = PyUnicode_FromFormat("%U.%zd", name, i);
        bool ret = sub && index_code(PyTuple_GET_ITEM(consts, i), sub);
        Py_XDECREF(sub);
        CHK(ret);
    }
    return true;
}

/* Reads structs and dicts as they are: no attribute is asked for, no code of anybody runs.
 * 'depth' is 0 for the contents of a start-up container
 */
static bool index_value(PyObject *obj, PyObject *name, int depth)
{
    bool fresh, ret = true;
    if(is_value(obj))
        return true;
    if(PyType_Check(obj)) {
        const char *path = PyUnicode_AsUTF8(name);
        return path && index_type((PyTypeObject*)obj, path);
    }
    /* These get their names in index_rest */
    if(!depth && (PyDict_CheckExact(obj) || PyList_CheckExact(obj) || PySet_CheckExact(obj) || PyModule_Check(obj)))
        return true;
    CHK(add_named(obj, name, fill_of(obj), false, &fresh));
    if(!fresh)
        return true;

    struct{ const char *name; PyObject *obj; }inner[4] = {{0}};
    if(PyFunction_Check(obj)) {
        PyObject *sub = PyUnicode_FromFormat("%U.__code__", name);
        ret = sub && index_code(((PyFunctionObject*)obj)->func_code, sub);
        Py_XDECREF(sub);
    }else if(Py_TYPE(obj) == &PyStaticMethod_Type) {
        inner[0].name = "__func__";
        inner[0].obj = ((staticmethod*)obj)->sm_callable;
    }else if(Py_TYPE(obj) == &PyClassMethod_Type) {
        inner[0].name = "__func__";
        inner[0].obj = ((classmethod*)obj)->cm_callable;
    }else if(Py_TYPE(obj) == &PyProperty_Type) {
        propertyobject *prop = (propertyobject*)obj;
        inner[0].name = "fget"; inner[0].obj = prop->prop_get;
        inner[1].name = "fset"; inner[1].obj = prop->prop_set;
        inner[2].name = "fdel"; inner[2].obj = prop->prop_del;
    }else if(PyList_CheckExact(obj)) {
        for(Py_ssize_t i = 0; ret && i < PyList_GET_SIZE(obj); i++) {
            PyObject *sub = PyUnicode_FromFormat("%U[%zd]", name, i);
            ret = sub && index_value(PyList_GET_ITEM(obj, i), sub, 0);
            Py_XDECREF(sub);
        }
    }else if(PyDict_CheckExact(obj)) {
        Py_ssize_t pos = 0;
        PyObject *key, *value;
        while(ret && PyDict_Next(obj, &pos, &key, &value)) {
            if(!PyUnicode_CheckExact(key))
                continue;
            PyObject *sub = PyUnicode_FromFormat("%U[%U]", name, key);
            ret = sub && index_value(value, sub, 0);
            Py_XDECREF(sub);
        }
    }
    for(int i = 0; ret && i < 3; i++) {
        if(!inner[i].obj)
            continue;
        PyObject *sub = PyUnicode_FromFormat("%U.%s", name, inner[i].name);
        ret = sub && index_value(inner[i].obj, sub, 0);
        Py_XDECREF(sub);
    }
    return ret;
}

static bool index_dict(PyObject *dict, const char *path)
{
    Py_ssize_t pos = 0;
    PyObject *key, *value;
    bool ret = true;
    while(ret && PyDict_Next(dict, &pos, &key, &value)) {
        if(!PyUnicode_CheckExact(key) || (is_last_error(key) && !strcmp(path, "sys")))
            continue;
        PyObject *name = PyUnicode_FromFormat("%s.%U", path, key);
        ret = name && index_value(value, name, 1);
        Py_XDECREF(name);
    }
    return ret;
}

static bool index_as(PyObject *obj, enum name_fill fill, bool session, const char *format, const char *path)
{
    bool fresh;
    PyObject *name = PyUnicode_FromFormat(format, path);
    bool ret = name && add_named(obj, name, fill, session, &fresh);
    Py_XDECREF(name);
    return ret;
}

static bool index_type(PyTypeObject *type, const char *path)
{
    bool fresh;
    PyObject *name = PyUnicode_FromString(path);
    bool ret = name && add_named((PyObject*)type, name, fill_of((PyObject*)type), false, &fresh);
    Py_XDECREF(name);
    CHK(ret);
    if(!fresh)
        return true;
    PyObject *dict = type_dict(type);
    CHK(dict);
    ret = index_as(dict, FILL_NONE, false, "%s.__dict__", path)
       && index_as(type->tp_mro, FILL_NONE, false, "%s.__mro__", path)
       && index_as(type->tp_bases, FILL_NONE, false, "%s.__bases__", path)
       && index_dict(dict, path);
    Py_DECREF(dict);
    return ret;
}

static bool index_module(PyObject *module, const char *path, bool session)
{
    PyObject *dict = ((PyModuleObject*)module)->md_dict;
    CHK(index_as(module, FILL_MODULE, session, "%s", path));
    CHK(index_as(dict, FILL_DICT, session, "%s.__dict__", path));
    return session || index_dict(dict, path);
}

/* The modules that are compiled into the interpreter, whether or not it has started them */
static bool index_builtin_modules(void)
{
    PyObject *names = PySequence_List(PySys_GetObject("builtin_module_names"));
    CHK(names);
    /* These are first, to give the objects their usual names */
    static const char *first[] = {"builtins", "sys", "_collections", "_functools", "itertools", "_operator", "_random",
        "_struct", "array", "math", "_heapq", "_bisect", "_datetime", "_statistics"};
    bool ret = !PyList_Sort(names);
    for(int i = ARR_SIZE(first) - 1; ret && i >= 0; i--) {
        PyObject *name = PyUnicode_FromString(first[i]);
        ret = name && !PyList_Insert(names, 0, name);
        Py_XDECREF(name);
    }
    for(Py_ssize_t i = 0; ret && i < PyList_GET_SIZE(names); i++) {
        PyObject *name = PyList_GET_ITEM(names, i);
        /* The second imports half of the standard library */
        if(PyUnicode_EqualToUTF8(name, "__main__") || PyUnicode_EqualToUTF8(name, "_asyncio"))
            continue;
        PyObject *module = PyImport_Import(name);
        if(!module) {
            /* Those the build or the sandbox leaves out */
            PyErr_Clear();
            continue;
        }
        const char *path = PyUnicode_AsUTF8(name);
        ret = path && (!PyModule_Check(module) || index_module(module, path, false));
        Py_DECREF(module);
    }
    Py_DECREF(names);
    return ret;
}

static bool index_loaded_modules(PyInterpreterState *interp)
{
    PyObject *modules = PyDict_Copy(interp->imports.modules);
    CHK(modules);
    Py_ssize_t pos = 0;
    PyObject *key, *value;
    bool ret = true;
    while(ret && PyDict_Next(modules, &pos, &key, &value)) {
        if(!PyUnicode_CheckExact(key) || !PyModule_Check(value))
            continue;
        const char *path = PyUnicode_AsUTF8(key);
        ret = path && index_module(value, path, !strcmp(path, "__main__"));
    }
    Py_DECREF(modules);
    return ret;
}

static bool index_hidden_types(void)
{
    PyObject *types = _PyStaticType_GetBuiltins();
    CHK(types);
    bool ret = true;
    for(Py_ssize_t i = 0; ret && i < PyList_GET_SIZE(types); i++) {
        PyTypeObject *type = (PyTypeObject*)PyList_GET_ITEM(types, i);
        char path[256];
        pf_snprintf(path, sizeof(path), "~%s", type->tp_name);
        /* Several are named alike, always in the same order */
        for(int j = 1; ; j++) {
            PyObject *there = PyDict_GetItemString(s_by_name, path);
            if(!there || there == (PyObject*)type)
                break;
            pf_snprintf(path, sizeof(path), "~%s#%d", type->tp_name, j);
        }
        ret = index_type(type, path);
    }
    Py_DECREF(types);
    return ret;
}

static bool find_set_dummy(void)
{
    PyObject *set = PySet_New(NULL), *key = PyLong_FromLong(1);
    bool ret = set && key && !PySet_Add(set, key) && PySet_Discard(set, key) == 1;
    for(int i = 0; ret && i < PySet_MINSIZE; i++) {
        PyObject *left = ((PySetObject*)set)->smalltable[i].key;
        s_set_dummy = left ? left : s_set_dummy;
    }
    Py_XDECREF(set);
    Py_XDECREF(key);
    return ret && s_set_dummy;
}

static bool init_kinds(void)
{
    s_helpers = PyDict_New();
    CHK(s_helpers);
    PyObject *name = PyUnicode_FromString("_pf_pickle");
    CHK(name && !PyDict_SetItemString(s_helpers, "__name__", name)
        && !PyDict_SetItemString(s_helpers, "__builtins__", PyEval_GetBuiltins()));
    Py_DECREF(name);
    PyObject *ret = PyRun_String(s_prelude, Py_file_input, s_helpers, s_helpers);
    CHK(ret);
    Py_DECREF(ret);
    s_nothing = PyDict_GetItemString(s_helpers, "nothing");
    s_no_init_subclass = PyClassMethod_New(s_nothing);
    CHK(s_no_init_subclass);

    for(size_t i = 0; s_kinds[i].name; i++) {
        assert(i < ARR_SIZE(s_kind_types));
        const struct kind *kind = &s_kinds[i];
        PyTypeObject *type = NULL;
        if(kind->load_shell == l_mbuf_shell) {
            PyObject *bytes = PyBytes_FromString("");
            PyObject *view = bytes ? PyMemoryView_FromObject(bytes) : NULL;
            CHK(view);
            type = s_mbuf_type = Py_TYPE(((PyMemoryViewObject*)view)->mbuf);
            Py_DECREF(view);
            Py_DECREF(bytes);
        }else if(!kind->sample) {
            type = &PyInstanceMethod_Type;
        }else{
            s_kind_samples[i] = PyRun_String(kind->sample, Py_eval_input, s_helpers, s_helpers);
            if(!s_kind_samples[i]) {
                /* Its module is not in this build, and nor are its instances then */
                if(!PyErr_ExceptionMatches(PyExc_AttributeError))
                    return false;
                PyErr_Clear();
                continue;
            }
            type = Py_TYPE(s_kind_samples[i]);
        }
        if(kind->basicsize && kind->basicsize != (size_t)type->tp_basicsize) {
            PyErr_Format(PyExc_SystemError, "The pickler knows another layout of '%s': %zu bytes, not %zd",
                kind->name, kind->basicsize, type->tp_basicsize);
            return false;
        }
        s_kind_types[i] = (PyTypeObject*)Py_NewRef(type);
        if(kind->load_shell == l_wrapper_shell)
            s_wrapper_type = type;
        if(kind->load_shell == l_bytesio_shell)
            s_bytesio_type = type;
        if(kind->load_shell == l_structseq_shell) {
            s_structseq_kind = kind;
            continue;
        }
        CHK(insert(s_kind_of_type, type, i));
    }
    if(PyObject_HasAttrString(PyDict_GetItemString(s_helpers, "_functools"), "_lru_cache_wrapper")) {
        ret = PyRun_String("lru_all = lru(None); lru_none = lru(0); lru_some = lru(1)\n", Py_file_input,
            s_helpers, s_helpers);
        CHK(ret);
        Py_DECREF(ret);
    }
    PyErr_Clear();
    return true;
}

/* Objects that are neither in a module nor in a type */
static bool index_strays(PyInterpreterState *interp)
{
    for(size_t i = 0; s_kinds[i].name; i++) {
        uint32_t idx;
        if(s_kind_types[i] && !lookup(s_named_of, s_kind_types[i], &idx))
            CHK(index_type(s_kind_types[i], s_kinds[i].name));
        PyObject *sample = s_kind_samples[i];
        if(!sample)
            continue;
        if(!strcmp(s_kinds[i].name, "~_abc_data")) {
            /* The callback of the weak references that a registry holds */
            Py_ssize_t pos = 0;
            Py_hash_t hash;
            PyObject *ref;
            if(((_abc_data*)sample)->_abc_registry
            && _PySet_NextEntry(((_abc_data*)sample)->_abc_registry, &pos, &ref, &hash)
            && PyWeakref_Check(ref) && ((PyWeakReference*)ref)->wr_callback)
                CHK(index_as(((PyWeakReference*)ref)->wr_callback, FILL_NONE, false, "~_abc._destroy%s", ""));
        }
        if(s_kinds[i].load_shell == l_lru_shell)
            CHK(index_as(((lru_cache_object*)sample)->kwd_mark, FILL_NONE, false, "~lru_cache_mark%s", ""));
    }
    /* All classes share these two: they are in the dict of every one */
    PyObject *dict = ((PyTypeObject*)PyDict_GetItemString(s_helpers, "Weak"))->tp_dict;
    CHK(index_as(PyDict_GetItemString(dict, "__dict__"), FILL_NONE, false, "~class.__dict__%s", ""));
    CHK(index_as(PyDict_GetItemString(dict, "__weakref__"), FILL_NONE, false, "~class.__weakref__%s", ""));

    /* What has no name of its own and nothing of the start leads to */
    static const char *strays[][2] = {
        {"~NoDefault", "tdefs()[1].__default__"},
        {"~NoDefaultType", "type(tdefs()[1].__default__)"},
        {"~asyncgen_hooks", "type(sys.get_asyncgen_hooks())"},
    };
    for(size_t i = 0; i < ARR_SIZE(strays); i++) {
        PyObject *stray = PyRun_String(strays[i][1], Py_eval_input, s_helpers, s_helpers);
        CHK(stray);
        bool named = PyType_Check(stray) ? index_type((PyTypeObject*)stray, strays[i][0])
                                         : index_as(stray, FILL_NONE, false, "%s", strays[i][0]);
        Py_DECREF(stray);
        CHK(named);
    }

    PyObject *types = PyRun_String("types_of_c()", Py_eval_input, s_helpers, s_helpers);
    CHK(types);
    bool all = true;
    for(Py_ssize_t i = 0; all && i < PyList_GET_SIZE(types); i++) {
        PyTypeObject *type = (PyTypeObject*)PyList_GET_ITEM(types, i);
        uint32_t idx;
        if(is_pyclass(type) || lookup(s_named_of, type, &idx))
            continue;
        char path[256];
        pf_snprintf(path, sizeof(path), "~%s", type->tp_name);
        all = index_type(type, path);
    }
    Py_DECREF(types);
    CHK(all);

    PyObject *empty = PyFrozenSet_New(NULL);
    CHK(empty);
    PyObject *again = PyFrozenSet_New(NULL);
    bool ret = again && (empty != again || index_as(empty, FILL_NONE, false, "~empty_frozenset%s", ""));
    Py_XDECREF(again);
    Py_DECREF(empty);
    CHK(ret);

    CHK(index_as(interp->imports.modules, FILL_DICT, false, "~modules%s", ""));
    CHK(!interp->codecs.search_path || index_as(interp->codecs.search_path, FILL_LIST, false, "~codec_path%s", ""));
    CHK(!interp->codecs.search_cache || index_as(interp->codecs.search_cache, FILL_DICT, false, "~codec_cache%s", ""));
    PyObject *errors = interp->codecs.error_registry;
    return !errors || (index_as(errors, FILL_DICT, false, "~codec_errors%s", "") && index_dict(errors, "~codec_errors"));
}

/* What else the start left, down to the last object. Each has the name of the one that led to
 * it with the number of the reference in that. The state of those that a script can change is
 * saved and put back into the same object of the new interpreter. Where that is not possible,
 * a sum of it is kept, and a save is refused when the state has another by then.
 */
static bool is_constant(PyObject *obj)
{
    PyTypeObject *type = Py_TYPE(obj);
    if(PyType_Check(obj))
        return ((PyTypeObject*)obj)->tp_flags & Py_TPFLAGS_IMMUTABLETYPE;
    return PyCode_Check(obj) || PyCFunction_Check(obj) || PyTuple_CheckExact(obj) || type == &PyMethodDescr_Type
        || type == &PyClassMethodDescr_Type || type == &PyWrapperDescr_Type || type == &PyMemberDescr_Type
        || type == &PyGetSetDescr_Type;
}

static enum name_fill fill_of(PyObject *obj)
{
    if(PyDict_CheckExact(obj))
        return FILL_DICT;
    if(PyList_CheckExact(obj))
        return FILL_LIST;
    if(PySet_CheckExact(obj))
        return FILL_SET;
    if(PyModule_CheckExact(obj))
        return FILL_MODULE;
    if(PyType_Check(obj))
        return is_constant(obj) ? FILL_NONE : FILL_TYPE;
    const struct kind *kind = is_constant(obj) ? NULL : kind_of(Py_TYPE(obj));
    if(!kind) {
        PyErr_Clear();
        return FILL_NONE;
    }
    if(PyFunction_Check(obj) || !strcmp(kind->name, "~_abc_data"))
        return FILL_FIELDS;
    bool plain = kind != &s_custom_kind && !kind->save_shell && !kind->save_fill && !kind->load_fill;
    return plain && !kind->leaf ? FILL_FIELDS : FILL_NONE;
}

static bool name_child(struct sav *s, PyObject *obj)
{
    int nth = s->nth++;
    uint32_t idx;
    if(!obj || is_value(obj))
        return true;
    struct named *holder = &s_named[s->holder];
    PyObject *name;
    if(lookup(s_named_of, obj, &idx)) {
        /* The free-threaded build has one of equal constants where the other has several. What the
         * other calls them by has to lead to the one
         */
        if((!PyTuple_CheckExact(obj) && !PyFrozenSet_CheckExact(obj)) || PyAnySet_Check(holder->obj))
            return true;
        name = PyUnicode_FromFormat("%U/%d", holder->name, nth);
        bool ret = name && (PyDict_Contains(s_by_name, name) || name_as(obj, name));
        Py_XDECREF(name);
        return ret;
    }
    if(PyAnySet_Check(holder->obj)) {
        /* Their places in the table are by address. Without a name, a session has a copy of them */
        PyObject *to = PyWeakref_Check(obj) ? ((PyWeakReference*)obj)->wr_object : NULL;
        if(!to || !lookup(s_named_of, to, &idx))
            return true;
        name = PyUnicode_FromFormat("%U/&%U", holder->name, s_named[idx].name);
    }else{
        name = PyUnicode_FromFormat("%U/%d", holder->name, nth);
    }
    bool fresh, ret = name != NULL;
    if(ret && PyType_Check(obj)) {
        const char *path = PyUnicode_AsUTF8(name);
        ret = path && index_type((PyTypeObject*)obj, path);
    }else if(ret) {
        ret = add_named(obj, name, fill_of(obj), false, &fresh);
    }
    Py_XDECREF(name);
    return ret;
}

static bool s_digest_ref(struct sav *s, PyObject *obj)
{
    if(!obj || !is_value(obj))
        return w_raw(s, &obj, sizeof(obj));
    PyTypeObject *type = Py_TYPE(obj);
    CHK(w_raw(s, &type, sizeof(type)));
    if(PyUnicode_CheckExact(obj))
        return w_data(s, PyUnicode_DATA(obj), PyUnicode_GET_LENGTH(obj) * PyUnicode_KIND(obj));
    if(PyBytes_CheckExact(obj))
        return w_data(s, PyBytes_AS_STRING(obj), PyBytes_GET_SIZE(obj));
    if(PyFloat_CheckExact(obj))
        return w_raw(s, &((PyFloatObject*)obj)->ob_fval, sizeof(double));
    if(PyComplex_CheckExact(obj))
        return w_raw(s, &((PyComplexObject*)obj)->cval, sizeof(Py_complex));
    if(PyLong_Check(obj)) {
        int overflow;
        long long val = PyLong_AsLongLongAndOverflow(obj, &overflow);
        val = overflow ? PyObject_Hash(obj) : val;
        return w_raw(s, &val, sizeof(val));
    }
    return true;
}

/* All that is in an object, or only what its fill leaves out */
static bool s_whole(struct sav *s, struct named *named, bool all)
{
    PyObject *obj = named->obj;
    PyTypeObject *of = Py_TYPE(obj);
    if(s->mode == SAV_DIGEST)
        CHK(w_raw(s, &of, sizeof(of)));
    if(PyType_Check(obj)) {
        PyTypeObject *type = (PyTypeObject*)obj;
        if(!is_pyclass(type))
            return true;
        PyHeapTypeObject *ht = (PyHeapTypeObject*)type;
        for(Py_ssize_t i = 0; i < PyTuple_GET_SIZE(type->tp_bases); i++) {
            CHK(s_ref(s, PyTuple_GET_ITEM(type->tp_bases, i)));
        }
        return s_ref(s, ht->ht_name) && s_ref(s, ht->ht_qualname);
    }
    if(PyDict_CheckExact(obj) || PyList_CheckExact(obj) || PySet_CheckExact(obj) || PyModule_CheckExact(obj))
        return !all || named->fill == FILL_NONE || s_named_fill(s, named);
    const struct kind *kind = kind_of(Py_TYPE(obj));
    CHK(kind);
    /* What the state of these is asked of their own methods, which make new objects at each call */
    if(kind == &s_custom_kind || kind->save_fill == s_state_fill || kind->save_shell == s_reduce_shell)
        return true;
    CHK(!kind->save_shell || kind->save_shell(s, obj));
    return !all || (s_fields(s, obj, kind->fields) && (!kind->save_fill || kind->save_fill(s, obj))
        && s_slots(s, obj) && s_attrs(s, obj));
}

static bool digest_of(struct sav *s, struct named *named, uint64_t *out)
{
    s->digest = 0;
    s->len = 0;
    s->mode = SAV_DIGEST;
    CHK(s_whole(s, named, named->fill == FILL_NONE) && w_block(s));
    *out = s->digest;
    return true;
}

static bool index_rest(void)
{
    struct sav s = {.mode = SAV_NAME, .buf = PF_MALLOC(BLOCK_SIZE)};
    if(!s.buf) {
        PyErr_NoMemory();
        return false;
    }
    bool ret = true;
    for(size_t i = 0; ret && i < s_nnamed; i++) {
        if(s_named[i].session)
            continue;
        s.holder = i;
        s.nth = 0;
        /* 's_named' may move meanwhile. Those of a type that cannot be saved have a name, no more */
        struct named named = s_named[i];
        if(!s_whole(&s, &named, true)) {
            ret = PyErr_ExceptionMatches(PyExc_TypeError);
            PyErr_Clear();
        }
    }
    for(size_t i = 0; ret && i < s_nnamed; i++) {
        struct named *named = &s_named[i];
        named->fixed = !named->session && !is_constant(named->obj) && digest_of(&s, named, &named->digest);
        PyErr_Clear();
    }
    PF_FREE(s.buf);
    return ret;
}

static bool check_fixed(void)
{
    struct sav s = {.buf = PF_MALLOC(BLOCK_SIZE)};
    if(!s.buf) {
        PyErr_NoMemory();
        return false;
    }
    bool ret = true;
    for(size_t i = 0; ret && i < s_nnamed; i++) {
        uint64_t digest;
        if(!s_named[i].fixed)
            continue;
        ret = digest_of(&s, &s_named[i], &digest);
        if(!ret || digest == s_named[i].digest)
            continue;
        PyErr_Format(PyExc_TypeError, "cannot pickle what was changed in '%U', a '%s' of the interpreter's own",
            s_named[i].name, Py_TYPE(s_named[i].obj)->tp_name);
        ret = false;
    }
    PF_FREE(s.buf);
    return ret;
}

/* A STREAM -----------------------------------------------------------------*/

struct header{
    char     magic[4];
    uint32_t format;
    uint32_t bytecode;
    /* Of a string, to tell whether hashes are seeded alike */
    int64_t  hash;
};

static bool make_header(struct header *out)
{
    memset(out, 0, sizeof(*out));
    memcpy(out->magic, "PFPY", 4);
    out->format = FORMAT_VERSION;
    out->bytecode = PyImport_GetMagicNumber();
    PyObject *str = PyUnicode_FromString("permafrost");
    CHK(str);
    out->hash = PyObject_Hash(str);
    Py_DECREF(str);
    return true;
}

/* Tells how the object that could not be saved was reached */
static void note_path(struct sav *s)
{
    PyObject *exc = PyErr_GetRaisedException();
    if(!exc)
        return;
    PyObject *text = PyUnicode_FromString("reached through");
    uint32_t idx = s->current, child = UINT32_MAX;
    for(int i = 0; text && i < 12 && idx < vec_size(&s->objs); i++) {
        PyObject *obj = vec_AT(&s->objs, idx), *key = NULL, *value, *next;
        struct named *named = named_of(obj, true);
        Py_ssize_t pos = 0;
        bool found = false;
        while(child != UINT32_MAX && PyDict_Check(obj) && !found && PyDict_Next(obj, &pos, &key, &value)) {
            found = value == vec_AT(&s->objs, child) || key == vec_AT(&s->objs, child);
        }
        if(found && PyUnicode_Check(key))
            next = PyUnicode_FromFormat("%U < the entry '%U' of", text, key);
        else
            next = Py_NewRef(text);
        Py_DECREF(text);
        text = next;
        if(!text)
            break;
        if(named)
            next = PyUnicode_FromFormat("%U %U", text, named->name);
        else if(PyModule_Check(obj) && ((PyModuleObject*)obj)->md_name)
            next = PyUnicode_FromFormat("%U < the module '%S'", text, ((PyModuleObject*)obj)->md_name);
        else if(PyType_Check(obj))
            next = PyUnicode_FromFormat("%U < the class '%s'", text, ((PyTypeObject*)obj)->tp_name);
        else if(PyFunction_Check(obj))
            next = PyUnicode_FromFormat("%U < the function '%S'", text, ((PyFunctionObject*)obj)->func_qualname);
        else
            next = PyUnicode_FromFormat("%U < a '%s'", text, Py_TYPE(obj)->tp_name);
        Py_DECREF(text);
        text = next;
        child = idx;
        if(s->parents[idx] == idx)
            break;
        idx = s->parents[idx];
    }
    if(text && PyExceptionInstance_Check(exc)) {
        PyObject *args = ((PyBaseExceptionObject*)exc)->args;
        if(args && PyTuple_Check(args) && PyTuple_GET_SIZE(args) == 1 && vec_size(&s->objs) > 0) {
            PyObject *all = PyUnicode_FromFormat("%S (%U)", PyTuple_GET_ITEM(args, 0), text);
            PyObject *next = all ? PyTuple_Pack(1, all) : NULL;
            if(next)
                Py_SETREF(((PyBaseExceptionObject*)exc)->args, next);
            Py_XDECREF(all);
        }
    }
    Py_XDECREF(text);
    PyErr_Clear();
    PyErr_SetRaisedException(exc);
}

static bool save(PyObject *root, SDL_RWops *stream, bool session)
{
    struct sav s = {.stream = stream, .session = session, .current = UINT32_MAX};
    struct header head;
    bool ret = false;
    vec_pobj_init(&s.objs);
    vec_pobj_init(&s.owned);
    vec_pobj_init(&s.owners);
    if(!s_by_name) {
        PyErr_SetString(PyExc_RuntimeError, "The pickler has not been initialized");
        return false;
    }
    /* A collection may run a finaliser, and that change what is half written */
    int gc = PyGC_Disable();
    s.ctx = (struct py_pickle_ctx){&s, stream, ctx_pickle_obj, ctx_deferred_free};
    PyObject *capsule = PyCapsule_New(&s.ctx, PF_PICKLE_CTX_NAME, NULL);
    s.kwargs = capsule ? Py_BuildValue("{sO}", "__ctx__", capsule) : NULL;
    s.memo = kh_init(ptr);
    s.buf = PF_MALLOC(BLOCK_SIZE);
    if(!s.kwargs)
        goto out;
    if(!s.memo || !s.buf) {
        PyErr_NoMemory();
        goto out;
    }
    if(!make_header(&head))
        goto out;
    head.format |= (uint32_t)session << 31;
    if(!SDL_RWwrite(stream, &head, sizeof(head), 1)) {
        PyErr_SetString(PyExc_RuntimeError, "Could not write to the stream");
        goto out;
    }
    if(!s_ref(&s, root))
        goto out;
    for(size_t i = 0; i < vec_size(&s.objs); i++) {
        if(s.state[i] == QUEUED && !s_fill(&s, i))
            goto out;
    }
    if((s.len && !w_block(&s)) || !w_block(&s))
        goto out;
    /* The callers' own data follows a text and is parted from it by a NUL */
    if(!SDL_RWwrite(stream, "", 1, 1)) {
        PyErr_SetString(PyExc_RuntimeError, "Could not write to the stream");
        goto out;
    }
    ret = true;
out:
    if(!ret)
        note_path(&s);
    /* Its owner may have kept the capsule */
    if(capsule)
        PyCapsule_SetName(capsule, "pf.pickle_ctx (ended)");
    PyObject *exc = PyErr_GetRaisedException();
    for(size_t i = 0; i < vec_size(&s.objs); i++) {
        Py_DECREF(vec_AT(&s.objs, i));
    }
    for(size_t i = 0; i < vec_size(&s.owned); i++) {
        Py_XDECREF(vec_AT(&s.owned, i));
    }
    vec_pobj_destroy(&s.objs);
    vec_pobj_destroy(&s.owned);
    vec_pobj_destroy(&s.owners);
    if(s.memo)
        kh_destroy(ptr, s.memo);
    if(s.dict_owners)
        kh_destroy(ptr, s.dict_owners);
    PF_FREE(s.state);
    PF_FREE(s.parents);
    PF_FREE(s.buf);
    Py_XDECREF(s.kwargs);
    Py_XDECREF(capsule);
    if(exc)
        PyErr_SetRaisedException(exc);
    if(gc)
        PyGC_Enable();
    return ret;
}

static bool read_header(struct lod *l)
{
    struct header head, own;
    CHK(make_header(&own));
    if(!SDL_RWread(l->stream, &head, sizeof(head), 1))
        return corrupt(l, "it is cut short");
    if(memcmp(head.magic, own.magic, sizeof(own.magic))) {
        PyErr_SetString(PyExc_RuntimeError, "This is not a pickle stream of this engine");
        return false;
    }
    if((head.format & INT32_MAX) != own.format) {
        PyErr_Format(PyExc_RuntimeError, "The pickle stream is of format %u, and this engine reads %u",
            head.format & INT32_MAX, own.format);
        return false;
    }
    if(head.bytecode != own.bytecode) {
        PyErr_Format(PyExc_RuntimeError, "The pickle stream was saved with another version of Python: "
            "its bytecode is %u, and this engine's %u", head.bytecode & 0xffff, own.bytecode & 0xffff);
        return false;
    }
    if((bool)(head.format >> 31) != l->session) {
        PyErr_SetString(PyExc_RuntimeError, l->session ? "The pickle stream is not that of a session"
                                                       : "The pickle stream is that of a session");
        return false;
    }
    return true;
}

static PyObject *load(SDL_RWops *stream, bool session)
{
    /* Some callers load all their graphs before they look: the first error is the one to tell */
    if(PyErr_Occurred())
        return NULL;
    struct lod l = {.stream = stream, .session = session};
    PyObject *ret = NULL, *root = NULL, *old = NULL, *capsule = NULL;
    vec_pobj_init(&l.objs);
    vec_pobj_init(&l.stack);
    if(!s_by_name) {
        PyErr_SetString(PyExc_RuntimeError, "The pickler has not been initialized");
        return NULL;
    }
    int gc = PyGC_Disable();
    l.ctx.stack = &l.stack;
    capsule = PyCapsule_New(&l.ctx, PF_PICKLE_CTX_NAME, NULL);
    l.kwargs = capsule ? Py_BuildValue("{sO}", "__ctx__", capsule) : NULL;
    l.pend_of = kh_init(ptr);
    l.buf = PF_MALLOC(BLOCK_SIZE);
    old = PyList_New(0);
    if(!l.kwargs || !old)
        goto out;
    if(!l.pend_of || !l.buf) {
        PyErr_NoMemory();
        goto out;
    }
    if(!read_header(&l) || !l_ref(&l, &root))
        goto out;
    for(size_t i = 0; i < vec_size(&l.objs); i++) {
        if(l.state[i] == QUEUED && !l_fill(&l, i)) {
            corrupt(&l, "an object could not be filled");
            goto out;
        }
    }
    /* The NUL that parts a graph from the callers' own data is theirs to read */
    char end = 0;
    if(l.failed || l.pos != l.len || (!l.ended && !r_block(&l)) || !l.ended
    || (session && (!SDL_RWread(stream, &end, 1, 1) || end))) {
        corrupt(&l, "it has no proper end");
        goto out;
    }
    if(!l_commit(&l, old)) {
        corrupt(&l, "the objects could not be put together");
        goto out;
    }
    ret = Py_XNewRef(root);
    if(!ret)
        PyErr_SetString(PyExc_RuntimeError, "Corrupted pickle stream: it is empty");
out:
    if(!ret && !PyErr_Occurred())
        PyErr_SetString(PyExc_RuntimeError, "Corrupted pickle stream");
    if(capsule)
        PyCapsule_SetName(capsule, "pf.pickle_ctx (ended)");
    PyObject *exc = PyErr_GetRaisedException();
    for(size_t i = 0; i < vec_size(&l.objs); i++) {
        PyObject *obj = vec_AT(&l.objs, i);
        if(ret || l.state[i] == DONE) {
            if(ret)
                Py_DECREF(obj);
            continue;
        }
        /* Half made: its destructor and the collector would trip over it. It is left be */
        if(PyObject_IS_GC(obj) && PyObject_GC_IsTracked(obj) && !named_of(obj, true))
            PyObject_GC_UnTrack(obj);
    }
    vec_pobj_destroy(&l.objs);
    vec_pobj_destroy(&l.stack);
    for(size_t i = 0; i < l.npend; i++) {
        PF_FREE(l.pend[i].items);
        PF_FREE(l.pend[i].nums);
    }
    if(l.pend_of)
        kh_destroy(ptr, l.pend_of);
    PF_FREE(l.pend);
    PF_FREE(l.state);
    PF_FREE(l.kinds);
    PF_FREE(l.buf);
    Py_XDECREF(l.kwargs);
    Py_XDECREF(capsule);
    Py_XDECREF(old);
    if(exc)
        PyErr_SetRaisedException(exc);
    if(gc)
        PyGC_Enable();
    return ret;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool S_Pickle_Init(PyObject *module)
{
    PyInterpreterState *interp = PyInterpreterState_Get();
    s_by_name = PyDict_New();
    s_named_of = kh_init(ptr);
    s_methods = kh_init(ptr);
    s_kind_of_type = kh_init(ptr);
    if(!s_by_name || !s_named_of || !s_methods || !s_kind_of_type)
        goto fail;
    if(!find_set_dummy() || !init_kinds())
        goto fail;
    if(!index_builtin_modules())
        goto fail;
    const char *name = module ? PyModule_GetName(module) : NULL;
    if(module && (!name || !index_module(module, name, false)))
        goto fail;
    if(!index_loaded_modules(interp) || !index_hidden_types() || !index_strays(interp) || !index_rest())
        goto fail;
    return true;
fail:
    if(PyErr_Occurred())
        PyErr_Print();
    S_Pickle_Clear();
    return false;
}

void S_Pickle_Clear(void)
{
    for(size_t i = 0; i < s_nnamed; i++) {
        Py_DECREF(s_named[i].obj);
        Py_DECREF(s_named[i].name);
    }
    PF_FREE(s_named);
    s_named = NULL;
    s_nnamed = s_named_cap = 0;
    for(size_t i = 0; i < ARR_SIZE(s_kind_types); i++) {
        Py_CLEAR(s_kind_types[i]);
        Py_CLEAR(s_kind_samples[i]);
    }
    khash_t(ptr) **maps[] = {&s_named_of, &s_methods, &s_kind_of_type};
    for(size_t i = 0; i < ARR_SIZE(maps); i++) {
        if(*maps[i])
            kh_destroy(ptr, *maps[i]);
        *maps[i] = NULL;
    }
    Py_CLEAR(s_by_name);
    Py_CLEAR(s_no_init_subclass);
    Py_CLEAR(s_helpers);
    s_nothing = s_set_dummy = NULL;
    s_mbuf_type = s_wrapper_type = s_bytesio_type = NULL;
}

void S_Pickle_Shutdown(void)
{
}

bool S_PickleObjgraph(PyObject *obj, SDL_RWops *stream)
{
    return save(obj, stream, false);
}

PyObject *S_UnpickleObjgraph(SDL_RWops *stream)
{
    return load(stream, false);
}

/* What abc.get_cache_token gives, by which others know that their caches are out of date. The
 * module of C is not in every build: that of Python has the count in a class
 */
static uint64_t *abc_counter(void)
{
    static uint64_t none;
    PyObject *module = PyDict_GetItemString(s_helpers, "_abc");
    if(!module || !PyModule_Check(module))
        return &none;
    return &((_abcmodule_state*)PyModule_GetState(module))->abc_invalidation_counter;
}

bool S_PickleSession(PyObject *extra, SDL_RWops *stream)
{
    PyInterpreterState *interp = PyInterpreterState_Get();
    CHK(s_by_name && check_fixed());
    PyObject *root = Py_BuildValue("(OOOOOOKO)", interp->imports.modules, interp->sysdict, interp->builtins,
        interp->codecs.search_path ? interp->codecs.search_path : Py_None,
        interp->codecs.search_cache ? interp->codecs.search_cache : Py_None,
        interp->codecs.error_registry ? interp->codecs.error_registry : Py_None,
        (unsigned long long)*abc_counter(), extra);
    CHK(root);
    bool ret = save(root, stream, true);
    Py_DECREF(root);
    return ret;
}

PyObject *S_UnpickleSession(SDL_RWops *stream)
{
    PyObject *root = load(stream, true);
    CHK_NULL(root);
    PyObject *ret = PyTuple_CheckExact(root) && PyTuple_GET_SIZE(root) == 8
        && PyLong_CheckExact(PyTuple_GET_ITEM(root, 6)) ? Py_NewRef(PyTuple_GET_ITEM(root, 7)) : NULL;
    if(ret)
        *abc_counter() = PyLong_AsUnsignedLongLongMask(PyTuple_GET_ITEM(root, 6));
    else
        PyErr_SetString(PyExc_RuntimeError, "Corrupted pickle stream: it is not a session");
    Py_DECREF(root);
    return ret;
}

PyObject *S_Pickle_PlainHeapSubtype(PyTypeObject *type)
{
    /* A script's __new__ is in the type's slot, and the C base has that which it stands before */
    PyTypeObject *base = c_base(type);
    return (PyObject*)(type->tp_new == base->tp_new ? type : base);
}
