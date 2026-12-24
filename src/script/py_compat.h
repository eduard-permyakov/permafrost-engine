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

#endif
