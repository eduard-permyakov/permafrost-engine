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

#define MEM_FILE_SYS MEM_SYS_SCRIPT
#define MEM_FILE_SUB MEM_SUB_SCRIPT_REGION

#include "py_region.h"
#include "py_compat.h"
#include "script_thread.h"
#include "../event/public/event.h"
#include "py_entity.h"
#include "py_pickle.h"
#include "py_prof.h"
#include "public/script.h"
#include "../sched/public/sched.h"
#include "../lib/public/pf_string.h"
#include "../lib/public/khash.h"
#include "../perf/public/mem.h"
#include "../lib/public/SDL_vec_rwops.h"
#include "../game/public/game.h"

#include <assert.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_REGION)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_REGION)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_REGION)


#define ARR_SIZE(a) (sizeof(a)/sizeof(a[0]))
#define CHK_TRUE(_pred, _label) do{ if(!(_pred)) goto _label; }while(0)

KHASH_MAP_INIT_STR(PyObject, PyObject*)

typedef struct {
    PyObject_HEAD
    enum region_type type;
    const char *name;
}PyRegionObject;

static PyObject *PyRegion_new(PyTypeObject *type, PyObject *args, PyObject *kwds);
static int       PyRegion_init(PyObject *self, PyObject *args, PyObject *kwds);
static void      PyRegion_dealloc(PyRegionObject *self);

static PyObject *PyRegion_curr_ents(PyRegionObject *self);
static PyObject *PyRegion_contains(PyRegionObject *self, PyObject *args);
static PyObject *PyRegion_follow(PyRegionObject *self, PyObject *args);
static PyObject *PyRegion_set_aura(PyRegionObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyRegion_clear_aura(PyRegionObject *self);
static PyObject *PyRegion_set_highlight(PyRegionObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyRegion_clear_highlight(PyRegionObject *self);
static PyObject *PyRegion_explore(PyRegionObject *self, PyObject *args);
static PyObject *PyRegion_pickle(PyRegionObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyRegion_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyObject *PyRegion_get_pos(PyRegionObject *self, void *closure);
static int       PyRegion_set_pos(PyRegionObject *self, PyObject *value, void *closure);
static PyObject *PyRegion_get_shown(PyRegionObject *self, void *closure);
static int       PyRegion_set_shown(PyRegionObject *self, PyObject *value, void *closure);
static PyObject *PyRegion_get_name(PyRegionObject *self, void *closure);
static PyObject *PyRegion_get_type(PyRegionObject *self, void *closure);
static PyObject *PyRegion_get_parameters(PyRegionObject *self, void *closure);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static PyMethodDef PyRegion_methods[] = {
    {"curr_ents", 
    (PyCFunction)PyRegion_curr_ents, METH_NOARGS,
    "Get a list of all the entities currently within the region."},

    {"contains", 
    (PyCFunction)PyRegion_contains, METH_VARARGS,
    "Returns True if the specified entity is currently within the region."},

    {"explore", 
    (PyCFunction)PyRegion_explore, METH_VARARGS,
    "Explore the Fog of War in the region for the specified faction."},

    {"follow",
    (PyCFunction)PyRegion_follow, METH_VARARGS,
    "Have the region track the position of the specified entity, or None to stop following. "
    "The engine moves the region itself, and only once it has drifted far enough from the "
    "entity to be worth recomputing what is inside it."},

    {"set_aura",
    (PyCFunction)PyRegion_set_aura, METH_VARARGS | METH_KEYWORDS,
    "Have the region apply a modifier to every entity inside it, taking the owning pf.Entity, a "
    "kind, an amount and a tag, with the same 'percent' meaning as 'add_modifier'. The modifier is "
    "removed as soon as an entity leaves, and only entities not at war with the owner are affected."},

    {"clear_aura",
    (PyCFunction)PyRegion_clear_aura, METH_NOARGS,
    "Remove the region's aura, dropping the modifier from everything currently inside it."},

    {"set_highlight",
    (PyCFunction)PyRegion_set_highlight, METH_VARARGS | METH_KEYWORDS,
    "Outline the region and every entity inside it in an (R, G, B) color, with an optional "
    "'width'. The outlines follow the live membership, so nothing needs updating as units "
    "come and go."},

    {"clear_highlight",
    (PyCFunction)PyRegion_clear_highlight, METH_NOARGS,
    "Stop outlining the region and its members."},

    {"__pickle__", 
    (PyCFunction)PyRegion_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine region object to a string."},

    {"__unpickle__", 
    (PyCFunction)PyRegion_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.Region instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyGetSetDef PyRegion_getset[] = {
    {"position",
    (getter)PyRegion_get_pos, (setter)PyRegion_set_pos,
    "The current worldspace position of the region", 
    NULL},
    {"shown",
    (getter)PyRegion_get_shown, (setter)PyRegion_set_shown,
    "Boolean to control whether the region is rendered on the map surface", 
    NULL},
    {"name",
    (getter)PyRegion_get_name, NULL,
    "The name of the region.", 
    NULL},
    {"type",
    (getter)PyRegion_get_type, NULL,
    "The type (pf.REGION_CIRCLE or pf.REGION_RECTANGLE) of the region.", 
    NULL},
    {"parameters",
    (getter)PyRegion_get_parameters, NULL,
    "Get a dictionary with the size parameters of the region, which vary depending on the region type", 
    NULL},
    {NULL}  /* Sentinel */
};

static PyTypeObject PyRegion_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "pf.Region",               /* tp_name */
    sizeof(PyRegionObject),    /* tp_basicsize */
    0,                         /* tp_itemsize */
    (destructor)PyRegion_dealloc, /* tp_dealloc */
    0,                         /* tp_print */
    0,                         /* tp_getattr */
    0,                         /* tp_setattr */
    0,                         /* tp_reserved */
    0,                         /* tp_repr */
    0,                         /* tp_as_number */
    0,                         /* tp_as_sequence */
    0,                         /* tp_as_mapping */
    0,                         /* tp_hash  */
    0,                         /* tp_call */
    0,                         /* tp_str */
    0,                         /* tp_getattro */
    0,                         /* tp_setattro */
    0,                         /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE, /* tp_flags */
    "Permafrost Engine region object.                               \n" 
    "                                                               \n"
    "The regions takes the following (mandatory) keyword arguments  \n"
    "in its' constructor:                                           \n"
    "                                                               \n"
    "  - type {pf.REGION_CIRCLE, pf.REGION_RECTANGLE}               \n"
    "  - name (string)                                              \n"
    "  - position (tuple of 2 floats)                               \n"
    "                                                               \n"
    "In addition, it takes the following arguments depending on the \n"
    "type:                                                          \n"
    "                                                               \n"
    "  - radius (float) [circle regions only]                       \n"
    "  - dimensions (tuple of 2 floats) [rectangular regions only]  \n"
    ,                          /* tp_doc */
    0,                         /* tp_traverse */
    0,                         /* tp_clear */
    0,                         /* tp_richcompare */
    0,                         /* tp_weaklistoffset */
    0,                         /* tp_iter */
    0,                         /* tp_iternext */
    PyRegion_methods,          /* tp_methods */
    0,                         /* tp_members */
    PyRegion_getset,           /* tp_getset */
    0,                         /* tp_base */
    0,                         /* tp_dict */
    0,                         /* tp_descr_get */
    0,                         /* tp_descr_set */
    0,                         /* tp_dictoffset */
    PyRegion_init,                         /* tp_init */
    0,                         /* tp_alloc */
    PyRegion_new,              /* tp_new */
};

static khash_t(PyObject) *s_name_pyobj_table;
static PyObject          *s_loaded;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static int PyRegion_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    return S_InitNext(&PyRegion_type, self, args, kwds);
}

static PyObject *PyRegion_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"type", "name", "position", "radius", "dimensions", NULL};

    enum region_type regtype;
    const char *name;
    vec2_t position;

    float radius;
    vec2_t dims;

    if(!PyArg_ParseTupleAndKeywords(args, kwds, "is(ff)|f(ff)", kwlist, &regtype, &name, 
        &position.x, &position.z, &radius, &dims.x, &dims.z)) {
        assert(PyErr_Occurred());
        return NULL;
    }

    if(regtype != REGION_CIRCLE && regtype != REGION_RECTANGLE) {
        PyErr_SetString(PyExc_TypeError, 
            "regtype keyword argument must be one of {pf.REGION_CIRCLE, pf.REGION_RECTANGLE}.");
        return NULL;
    }

    if(regtype == REGION_CIRCLE 
    && (PyDict_GetItemString(kwds, "dimensions") || !PyDict_GetItemString(kwds, "radius"))) {
        PyErr_SetString(PyExc_TypeError, "CIRCLE regions must have a radius but no dimensions.");
        return NULL;
    }

    if(regtype == REGION_RECTANGLE
    && (!PyDict_GetItemString(kwds, "dimensions") || PyDict_GetItemString(kwds, "radius"))) {
        PyErr_SetString(PyExc_TypeError, "RECTANGLE regions must have dimensions but no radius.");
        return NULL;
    }

    PyRegionObject *self = (PyRegionObject*)type->tp_alloc(type, 0);
    if(!self) {
        assert(PyErr_Occurred());
        return NULL;
    }
    const char *copy = pf_strdup(name);
    if(!copy) {
        Py_DECREF(self);
        type->tp_free(self);
        return PyErr_NoMemory();
    }

    self->type = regtype;
    self->name = copy;

    bool status = false;
    switch(regtype) {
    case REGION_CIRCLE:
        status = G_Region_AddCircle(name, position, radius);
        break;
    case REGION_RECTANGLE:
        status = G_Region_AddRectangle(name, position, dims.x, dims.z);
        break;
    default: assert(0);
    }

    if(!status) {
        char errbuff[256];
        pf_snprintf(errbuff, sizeof(errbuff), "Unable to create region (%s) of type (%d)\n", 
            copy, regtype);
        PyErr_SetString(PyExc_RuntimeError, errbuff);

        PF_FREE(copy);
        type->tp_free(self);
        return NULL;
    }

    int ret;
    khiter_t k = kh_put(PyObject, s_name_pyobj_table, self->name, &ret);
    assert(ret != -1 && ret != 0);
    kh_value(s_name_pyobj_table, k) = (PyObject*)self;

    return (PyObject*)self;
}

static void PyRegion_dealloc(PyRegionObject *self)
{
    S_View_RequireWorld();
    khiter_t k = kh_get(PyObject, s_name_pyobj_table, self->name);
    assert(k != kh_end(s_name_pyobj_table));
    kh_del(PyObject, s_name_pyobj_table, k);

    G_Region_Remove(self->name);
    PF_FREE(self->name);
    Py_TYPE(self)->tp_free((PyObject*)self);
}

static PyObject *PyRegion_curr_ents(PyRegionObject *self)
{
    assert(Sched_UsingBigStack());

    /* A large region can hold more entities than any fixed buffer, and silently
     * dropping the tail reads as the region being emptier than it is.
     */
    size_t cap = G_Region_GetNumEnts(self->name);
    uint32_t *ents = PF_MALLOC((cap ? cap : 1) * sizeof(uint32_t));
    if(!ents)
        return PyErr_NoMemory();

    size_t nents = G_Region_GetEnts(self->name, cap, ents);

    PyObject *ret = PyList_New(0);
    if(!ret) {
        PF_FREE(ents);
        return NULL;
    }

    for(int i = 0; i < nents; i++) {
        PyObject *ent = S_Entity_ObjForUID(ents[i]);
        if(!ent)
            continue;

        if(0 != PyList_Append(ret, ent)) {
            PF_FREE(ents);
            Py_DECREF(ret);
            return NULL;
        }
    }
    PF_FREE(ents);
    return ret;
}

static PyObject *PyRegion_follow(PyRegionObject *self, PyObject *args)
{
    PyObject *obj;

    if(!PyArg_ParseTuple(args, "O", &obj)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a pf.Entity instance or None.");
        return NULL;
    }

    if(obj == Py_None) {
        G_Region_SetFollow(self->name, NULL_UID);
        Py_RETURN_NONE;
    }

    if(!S_Entity_Check(obj)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a pf.Entity instance or None.");
        return NULL;
    }

    uint32_t uid = 0;
    S_Entity_UIDForObj(obj, &uid);
    G_Region_SetFollow(self->name, uid);
    Py_RETURN_NONE;
}

static PyObject *PyRegion_set_aura(PyRegionObject *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"owner", "kind", "amount", "tag", "percent", NULL};
    PyObject *obj;
    int kind;
    float amount;
    const char *tag;
    PyObject *percent = Py_False;

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "Oifs|O", kwlist, &obj, &kind, &amount,
        &tag, &percent)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be an owner pf.Entity, an integer kind, "
            "a float amount and a string tag. An optional (bool) 'percent' is allowed.");
        return NULL;
    }

    if(!S_Entity_Check(obj)) {
        PyErr_SetString(PyExc_TypeError, "The owner must be a pf.Entity instance.");
        return NULL;
    }

    if(kind < 0 || kind >= COMBAT_MOD_MAX) {
        PyErr_SetString(PyExc_ValueError, "The modifier kind must be one of pf.COMBAT_MOD_ARMOUR, "
            "pf.COMBAT_MOD_DAMAGE, pf.COMBAT_MOD_SPEED, pf.COMBAT_MOD_RANGE or "
            "pf.COMBAT_MOD_INVULNERABLE.");
        return NULL;
    }

    if(strlen(tag) == 0 || strlen(tag) >= COMBAT_MOD_TAG_LEN) {
        PyErr_SetString(PyExc_ValueError, "The tag must be a non-empty string that is not too long.");
        return NULL;
    }

    if(!PyBool_Check(percent)) {
        PyErr_SetString(PyExc_TypeError, "The 'percent' argument must be a bool.");
        return NULL;
    }

    struct region_aura aura = (struct region_aura){
        .kind = kind,
        .amount = amount,
        .percent = (percent == Py_True)
    };
    S_Entity_UIDForObj(obj, &aura.owner);
    pf_strlcpy(aura.tag, tag, sizeof(aura.tag));

    G_Region_SetAura(self->name, &aura);
    Py_RETURN_NONE;
}

static PyObject *PyRegion_clear_aura(PyRegionObject *self)
{
    G_Region_ClearAura(self->name);
    Py_RETURN_NONE;
}

static PyObject *PyRegion_contains(PyRegionObject *self, PyObject *args)
{
    PyObject *obj;

    if(!PyArg_ParseTuple(args, "O", &obj)
    || !S_Entity_Check(obj)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a single pf.Entity instance.");
        return NULL;
    }

    uint32_t uid = 0;
    S_Entity_UIDForObj(obj, &uid);

    if(G_Region_ContainsEnt(self->name, uid)) {
        Py_RETURN_TRUE;
    }else {
        Py_RETURN_FALSE;
    }
}

static PyObject *PyRegion_set_highlight(PyRegionObject *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"color", "width", NULL};
    float r, g, b;
    float width = 1.0f;

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "(fff)|f", kwlist, &r, &g, &b, &width)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be an (R, G, B) tuple of floats and an "
            "optional (float) 'width'.");
        return NULL;
    }

    struct bonus_highlight hl = (struct bonus_highlight){
        .active = true,
        .color = (vec3_t){r, g, b},
        .width = width
    };
    G_Region_SetHighlight(self->name, &hl);
    Py_RETURN_NONE;
}

static PyObject *PyRegion_clear_highlight(PyRegionObject *self)
{
    struct bonus_highlight hl = (struct bonus_highlight){0};
    G_Region_SetHighlight(self->name, &hl);
    Py_RETURN_NONE;
}

static PyObject *PyRegion_explore(PyRegionObject *self, PyObject *args)
{
    int faction_id;
    if(!PyArg_ParseTuple(args, "i", &faction_id)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a single integer (faction ID).");
        return NULL;
    }

    uint16_t factions = G_GetFactions(NULL, NULL, NULL);
    if(faction_id < 0 || faction_id >= MAX_FACTIONS || !(factions & (0x1 << faction_id))) {
        PyErr_SetString(PyExc_TypeError, "Invalid faction ID.");
        return NULL;
    }

    G_Region_ExploreFog(self->name, faction_id);
    Py_RETURN_NONE;
}

static PyObject *PyRegion_pickle(PyRegionObject *self, PyObject *args, PyObject *kwargs)
{
    bool status;
    PyObject *ret = NULL;

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_alloc);

    PyObject *type = PyLong_FromLong(self->type);
    CHK_TRUE(type, fail_pickle);
    status = S_PickleObjgraph(type, stream);
    Py_DECREF(type);
    CHK_TRUE(status, fail_pickle);

    PyObject *name = PyUnicode_FromString(self->name);
    CHK_TRUE(name, fail_pickle);
    status = S_PickleObjgraph(name, stream);
    Py_DECREF(name);
    CHK_TRUE(status, fail_pickle);

    ret = PyBytes_FromStringAndSize(PFSDL_VectorRWOpsRaw(stream), SDL_RWsize(stream));
fail_pickle:
    SDL_RWclose(stream);
fail_alloc:
    return ret;
}

static PyObject *PyRegion_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    PyObject *ret = NULL;
    PyRegionObject *reg = NULL;
    const char *str;
    Py_ssize_t len;
    char tmp;

    if(!PyArg_ParseTuple(args, "y#", &str, &len)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a single string.");
        goto fail_args;
    }

    SDL_RWops *stream = SDL_RWFromConstMem(str, len);
    CHK_TRUE(stream, fail_args);

    PyObject *type = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *name = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    if(!type || !name) {
        if(!PyErr_Occurred())
            PyErr_SetString(PyExc_RuntimeError, "Could not unpickle internal state of pf.Region instance");
        goto fail_unpickle;
    }

    if(!S_IsInt(type)) {
        PyErr_SetString(PyExc_RuntimeError, "Unpickled 'type' field must be an integer type");
        goto fail_unpickle;
    }

    if(!S_IsStr(name)) {
        PyErr_SetString(PyExc_RuntimeError, "Unpickled 'name' field must be a string");
        goto fail_unpickle;
    }

    reg = (PyRegionObject*)((PyTypeObject*)cls)->tp_alloc((PyTypeObject*)cls, 0);
    if(!reg) {
        assert(PyErr_Occurred());
        goto fail_unpickle;
    }

    reg->type = PyLong_AsLong(type);
    reg->name = pf_strdup(PyUnicode_AsUTF8(name));

    if(!reg->name) {

        PyErr_SetString(PyExc_MemoryError, "Unable to allocate string buffer");
        ((PyTypeObject*)cls)->tp_free(reg);
        goto fail_unpickle;
    }

    int status;
    khiter_t k = kh_put(PyObject, s_name_pyobj_table, reg->name, &status);
    if(status == -1 || status == 0) {

        PyErr_SetString(PyExc_RuntimeError, "Unable to allocate table storage");
        ((PyTypeObject*)cls)->tp_free(reg);
        goto fail_unpickle;
    }
    kh_value(s_name_pyobj_table, k) = (PyObject*)reg;

    Py_ssize_t nread = SDL_RWseek(stream, 0, RW_SEEK_CUR);
    ret = Py_BuildValue("(Oi)", reg, (int)nread);
    Py_DECREF(reg);

fail_unpickle:
    Py_XDECREF(type);
    Py_XDECREF(name);
fail_args:
    return ret;
}

static PyObject *PyRegion_get_pos(PyRegionObject *self, void *closure)
{
    vec2_t pos = {0};
    G_Region_GetPos(self->name, &pos);
    return Py_BuildValue("ff", pos.x, pos.z);
}

static int PyRegion_set_pos(PyRegionObject *self, PyObject *value, void *closure)
{
    if(!PyTuple_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple.");
        return -1;
    }
    
    vec2_t newpos;
    if(!PyArg_ParseTuple(value, "ff", &newpos.x, &newpos.z)) {
        return -1;
    }

    G_Region_SetPos(self->name, newpos);
    return 0;
}

static PyObject *PyRegion_get_shown(PyRegionObject *self, void *closure)
{
    bool on = false;
    G_Region_GetShown(self->name, &on);
    if(on) {
        Py_RETURN_TRUE;
    }else {
        Py_RETURN_FALSE;
    }
}

static int PyRegion_set_shown(PyRegionObject *self, PyObject *value, void *closure)
{
    bool on = PyObject_IsTrue(value);
    bool status = G_Region_SetShown(self->name, on);
    assert(status);
    return 0;
}

static PyObject *PyRegion_get_name(PyRegionObject *self, void *closure)
{
    return PyUnicode_FromString(self->name);
}

static PyObject *PyRegion_get_type(PyRegionObject *self, void *closure)
{
    return PyLong_FromLong(self->type);
}

static PyObject *PyRegion_get_parameters(PyRegionObject *self, void *closure)
{
    PyObject *dict = PyDict_New();
    if(!dict)
        return NULL;

    switch(self->type) {
    case REGION_CIRCLE: {
        float raw = 0.0f;
        G_Region_GetRadius(self->name, &raw);
        PyObject *radius = PyFloat_FromDouble(raw);
        if(!radius)
            goto fail_params;
        int status = PyDict_SetItemString(dict, "radius", radius);
        Py_DECREF(radius);
        if(status != 0)
            goto fail_params;
        break;
    }
    case REGION_RECTANGLE: {
        float rawx = 0.0f, rawz = 0.0f;
        G_Region_GetXLen(self->name, &rawx);
        G_Region_GetZLen(self->name, &rawz);
        PyObject *dims = Py_BuildValue("ff", rawx, rawz);
        if(!dims)
            goto fail_params;
        int status = PyDict_SetItemString(dict, "dimensions", dims);
        Py_DECREF(dims);
        if(status != 0)
            goto fail_params;
        break;
    }
    default: assert(0);
    }

    return dict;

fail_params:
    Py_DECREF(dict);
    return NULL;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void S_Region_PyRegister(PyObject *module)
{
    if(S_ReadyType(&PyRegion_type) < 0)
        return;
    Py_INCREF(&PyRegion_type);
    PyModule_AddObject(module, "Region", (PyObject*)&PyRegion_type);
}

bool S_Region_Init(void)
{
    s_loaded = PyList_New(0);
    if(!s_loaded)
        return false;

    s_name_pyobj_table = kh_init(PyObject);
    if(!s_name_pyobj_table) {
        Py_DECREF(s_loaded);
        return false;
    }
    return true;
}

void S_Region_Shutdown(void)
{
    kh_destroy(PyObject, s_name_pyobj_table);
}

void S_Region_Clear(void)
{
    Py_CLEAR(s_loaded);
}

struct fwd_S_Region_NotifyContentsChanged{
    const char *name;
};

static void fwd_S_Region_NotifyContentsChanged_thunk(void *arg)
{
    struct fwd_S_Region_NotifyContentsChanged *a = arg;
    S_Region_NotifyContentsChanged(a->name);
}

void S_Region_NotifyContentsChanged(const char *name)
{
    if(ST_OFF_SCRIPT()) {
        struct fwd_S_Region_NotifyContentsChanged call = {name};
        S_Thread_Call(fwd_S_Region_NotifyContentsChanged_thunk, &call);
        return;
    }
    khiter_t k = kh_get(PyObject, s_name_pyobj_table, name);
    if(k == kh_end(s_name_pyobj_table))
        return;

    PyObject *reg = kh_value(s_name_pyobj_table, k);
    if(!PyObject_HasAttrString(reg, "on_contents_changed"))
        return;

    if(PYPROF_ON())
        PyProf_SliceBegin(PYPROF_REGION, reg, "on_contents_changed");
    PyObject *ret = PyObject_CallMethod(reg, "on_contents_changed", NULL);
    if(PYPROF_ON())
        PyProf_SliceEnd();
    if(!ret) {
        S_ShowLastError();
    }
    Py_XDECREF(ret);
}

/* The names, each ended by a zero, and an empty one after the last */
static void region_notify_packed(void *arg)
{
    for(const char *name = arg; *name; name += strlen(name) + 1) {
        S_Region_NotifyContentsChanged(name);
    }
}

void S_Region_NotifyContentsChangedAll(const char **names, size_t nnames)
{
    /* The scripts are told in their turn among the frame's events, without
     * the main thread waiting
     */
    size_t len = 1;
    for(size_t i = 0; i < nnames; i++)
        len += strlen(names[i]) + 1;
    char *packed = PF_MALLOC(len);
    if(!packed)
        return;
    char *curr = packed;
    for(size_t i = 0; i < nnames; i++) {
        size_t n = strlen(names[i]) + 1;
        memcpy(curr, names[i], n);
        curr += n;
    }
    *curr = '\0';
    E_ScriptCallLater(region_notify_packed, packed);
}

PyObject *S_Region_GetLoaded(void)
{
    PyObject *ret = s_loaded;
    if(!ret)
        NULL;

    s_loaded = PyList_New(0);
    assert(s_loaded);
    
    return ret;
}

struct fwd_S_Region_ObjFromAtts{
    const char *name;
    int type;
    vec2_t pos;
    float radius;
    float xlen;
    float zlen;
    script_opaque_t ret;
};

static void fwd_S_Region_ObjFromAtts_thunk(void *arg)
{
    struct fwd_S_Region_ObjFromAtts *a = arg;
    a->ret = S_Region_ObjFromAtts(a->name, a->type, a->pos, a->radius, a->xlen, a->zlen);
}

script_opaque_t S_Region_ObjFromAtts(const char *name, int type, vec2_t pos, 
                                     float radius, float xlen, float zlen)
{
    if(ST_OFF_SCRIPT()) {
        struct fwd_S_Region_ObjFromAtts call = {name, type, pos, radius, xlen, zlen};
        S_Thread_Call(fwd_S_Region_ObjFromAtts_thunk, &call);
        return call.ret;
    }
    if(type != REGION_CIRCLE && type != REGION_RECTANGLE)
        return NULL;

    PyObject *args = PyTuple_New(0), *kwargs = NULL;
    if(!args)
        return NULL;

    switch(type) {
    case REGION_CIRCLE:
        kwargs = Py_BuildValue("{s:i, s:s, s:(ff), s:f}",
            "type",         type,
            "name",         name,
            "position",     pos.x, pos.z,
            "radius",       radius);
        break;
    case REGION_RECTANGLE:
        kwargs = Py_BuildValue("{s:i, s:s, s:(ff), s:(ff)}",
            "type",         type,
            "name",         name,
            "position",     pos.x, pos.z,
            "dimensions",   xlen, zlen);
        break;
    default: assert(0);
    }

    if(!kwargs) {
        Py_DECREF(args);
        return NULL;
    }

    PyObject *ret = PyObject_Call((PyObject*)&PyRegion_type, args, kwargs);
    Py_DECREF(args);
    Py_DECREF(kwargs);

    if(ret) {
        PyList_Append(s_loaded, ret);
        Py_DECREF(ret);
    }
    return ret;
}

