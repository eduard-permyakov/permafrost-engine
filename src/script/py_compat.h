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

#ifndef PY_COMPAT_H
#define PY_COMPAT_H

#include <Python.h> /* must be first */
#include <stdbool.h>
#include <string.h>

/* An int that a C long holds, which bool is */
static inline bool S_IsInt(PyObject *obj)
{
    if(!obj || !PyLong_Check(obj))
        return false;
    int overflow;
    PyLong_AsLongAndOverflow(obj, &overflow);
    return (overflow == 0);
}

/* A str that C can read as UTF-8, which one holding a lone surrogate is not.
 * After a true result PyUnicode_AsUTF8 can't fail for the object. 
 */
static inline bool S_IsStr(PyObject *obj)
{
    if(!obj || !PyUnicode_Check(obj))
        return false;
    if(!PyUnicode_AsUTF8(obj)) {
        PyErr_Clear();
        return false;
    }
    return true;
}

/* For messages, which have to be made whatever the object is */
static inline const char *S_StrOr(PyObject *obj, const char *other)
{
    return S_IsStr(obj) ? PyUnicode_AsUTF8(obj) : other;
}

/* For strings that the engine holds in fixed buffers, which can have cut a
 * character in two.
 */
static inline PyObject *S_FromCStr(const char *str)
{
    return PyUnicode_DecodeUTF8(str, strlen(str), "replace");
}

/* Unlike PyLong_AsLong, takes floats too, cutting off the fraction */
static inline long S_AsLong(PyObject *obj)
{
    if(PyLong_Check(obj))
        return PyLong_AsLong(obj);
    if(!PyNumber_Check(obj)) {
        PyErr_SetString(PyExc_TypeError, "an integer is required");
        return -1;
    }
    PyObject *num = PyNumber_Long(obj);
    if(!num)
        return -1;
    long ret = PyLong_AsLong(num);
    Py_DECREF(num);
    return ret;
}

/* PyType_Ready for the engine's static types. The interpreter starts anew with
 * each session, and a type that stayed ready would hand the new one the old
 * one's dictionaries and version tag.
 */
int S_ReadyType(PyTypeObject *type);

/* The tp_init of a type that scripts subclass ends with this: the next __init__
 * after 'type' in the order of methods, as co-operative classes expect. Python 3
 * refuses the arguments that mixins pass all the way up to object, which this
 * keeps from it, as 2.7 ignored them.
 */
static inline int S_InitNext(PyTypeObject *type, PyObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *mro = Py_TYPE(self)->tp_mro;
    Py_ssize_t i = 0, len = PyTuple_GET_SIZE(mro);

    while(i < len && PyTuple_GET_ITEM(mro, i) != (PyObject*)type)
        i++;

    for(i++; i < len; i++) {
        PyTypeObject *next = (PyTypeObject*)PyTuple_GET_ITEM(mro, i);
        if(next == &PyBaseObject_Type)
            return 0;
        PyObject *dict = PyType_GetDict(next);
        int found = dict ? PyDict_ContainsString(dict, "__init__") : 0;
        Py_XDECREF(dict);
        if(found < 0)
            return -1;
        if(found)
            break;
    }
    if(i >= len)
        return 0;

    PyObject *super = PyObject_CallFunction((PyObject*)&PySuper_Type, "(OO)", type, self);
    if(!super)
        return -1;
    PyObject *method = PyObject_GetAttrString(super, "__init__");
    Py_DECREF(super);
    if(!method)
        return -1;

    PyObject *ret = PyObject_Call(method, args, kwds);
    Py_DECREF(method);
    if(!ret)
        return -1; /* Exception already set */
    Py_DECREF(ret);
    return 0;
}

#endif
