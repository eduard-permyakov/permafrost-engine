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

#define MEM_FILE_SYS MEM_SYS_SCRIPT
#define MEM_FILE_SUB MEM_SUB_SCRIPT_TRAVERSE

#include "py_traverse.h"
#include "../lib/public/khash.h"
#include "../lib/public/vec.h"
#include "../perf/public/mem.h"

#include <stdio.h>

KHASH_SET_INIT_INT64(seen)

struct entry{
    PyObject *obj;
    int       depth;
};

VEC_TYPE(entry, struct entry)
VEC_IMPL(static inline, entry, struct entry)

struct walk{
    khash_t(seen) *seen;
    vec_entry_t    todo;
    int            depth;
    bool           failed;
};

struct contains_ctx{
    const PyObject *test;
    bool            contains;
};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static int add_child(PyObject *obj, void *arg)
{
    struct walk *walk = arg;
    if(kh_get(seen, walk->seen, (uintptr_t)obj) != kh_end(walk->seen))
        return 0;
    walk->failed = !vec_entry_push(&walk->todo, (struct entry){obj, walk->depth});
    return walk->failed;
}

static bool traverse(PyObject *root, int (*visit)(PyObject*, int, void*), void *user, bool depth_first)
{
    struct walk walk = {.seen = kh_init(seen)};
    if(!walk.seen)
        return false;
    vec_entry_init(&walk.todo);
    /* A collection would free objects that are only noted here */
    int gc = PyGC_Disable();
    add_child(root, &walk);

    size_t next = 0;
    while(!walk.failed && (depth_first ? vec_size(&walk.todo) > 0 : next < vec_size(&walk.todo))) {

        struct entry curr = depth_first ? vec_entry_pop(&walk.todo) : vec_AT(&walk.todo, next++);
        int ret;
        kh_put(seen, walk.seen, (uintptr_t)curr.obj, &ret);
        if(ret == 0)
            continue;
        if(ret == -1) {
            walk.failed = true;
            break;
        }
        if(visit(curr.obj, curr.depth, user))
            break;

        size_t first = vec_size(&walk.todo);
        walk.depth = curr.depth + 1;
        if(PyObject_IS_GC(curr.obj) && Py_TYPE(curr.obj)->tp_traverse)
            Py_TYPE(curr.obj)->tp_traverse(curr.obj, add_child, &walk);

        /* The last to be pushed is the first to be popped */
        for(size_t i = first, j = vec_size(&walk.todo); depth_first && i + 1 < j; i++) {
            j--;
            struct entry tmp = vec_AT(&walk.todo, i);
            vec_AT(&walk.todo, i) = vec_AT(&walk.todo, j);
            vec_AT(&walk.todo, j) = tmp;
        }
    }

    if(gc)
        PyGC_Enable();
    vec_entry_destroy(&walk.todo);
    kh_destroy(seen, walk.seen);
    return !walk.failed;
}

struct plain_visit{
    visitproc visit;
    void     *user;
};

static int visit_plain(PyObject *obj, int depth, void *arg)
{
    struct plain_visit *plain = arg;
    return plain->visit(obj, plain->user);
}

static int visit_print(PyObject *obj, int depth, void *user)
{
    printf("%*s<%s at %p>\n", depth * 2, "", Py_TYPE(obj)->tp_name, (void*)obj);
    return 0;
}

static int visit_contains(PyObject *obj, int depth, void *user)
{
    struct contains_ctx *ctx = user;
    ctx->contains = (obj == ctx->test);
    return ctx->contains;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool S_Traverse_DF(PyObject *root, visitproc visit, void *user)
{
    return traverse(root, visit_plain, &(struct plain_visit){visit, user}, true);
}

bool S_Traverse_BF(PyObject *root, visitproc visit, void *user)
{
    return traverse(root, visit_plain, &(struct plain_visit){visit, user}, false);
}

bool S_Traverse_PrintDF(PyObject *root)
{
    return traverse(root, visit_print, NULL, true);
}

bool S_Traverse_PrintBF(PyObject *root)
{
    return traverse(root, visit_print, NULL, false);
}

bool S_Traverse_ReferencesObj(PyObject *root, PyObject *obj, bool *out)
{
    struct contains_ctx ctx = {obj, false};
    if(!traverse(root, visit_contains, &ctx, true))
        return false;
    *out = ctx.contains;
    return true;
}
