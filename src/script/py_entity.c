/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2018-2023 Eduard Permyakov 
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
#define MEM_FILE_SUB MEM_SUB_SCRIPT_ENTITY

#include <Python.h> /* must be first */
#include "py_entity.h"
#include "py_compat.h"
#include "script_thread.h"
#include "py_prof.h"
#include "py_pickle.h"
#include "public/script.h"
#include "../main.h"
#include "../entity.h"
#include "../event/public/event.h"
#include "../asset/public/asset_load.h"
#include "../anim/public/anim.h"
#include "../game/public/game.h"
#include "../move/public/movement.h"
#include "../phys/public/phys.h"
#include "../lib/public/khash.h"
#include "../lib/public/hash64.h"
#include "../lib/public/SDL_vec_rwops.h"
#include "../lib/public/pf_string.h"
#include "../perf/public/mem.h"

#include <assert.h>
#include <math.h>

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_ENTITY)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_ENTITY)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_ENTITY)


#define CHK_TRUE(_pred, _label) do{ if(!(_pred)) goto _label; }while(0)
#define ARR_SIZE(a) (sizeof(a)/sizeof(a[0]))
#define MAX_PATH_POINTS     (4096)
#define MAX_PATH_MS         (24.0f * 60.0f * 60.0f * 1000.0f)

KHASH_MAP_INIT_INT(PyObject, PyObject*)

/* What the engine asks about an entity's script class. It holds no Python
 * objects, so the main thread reads it without calling into Python. */
struct script_info{
    uint64_t type_id;
    int      formation_priority;
};

KHASH_MAP_INIT_INT(sinfo, struct script_info)

/*****************************************************************************/
/* pf.Entity                                                                 */
/*****************************************************************************/

typedef struct {
    PyObject_HEAD
    uint32_t ent;
}PyEntityObject;

static PyObject *PyEntity_new(PyTypeObject *type, PyObject *args, PyObject *kwds);
static long      PyEntity_hash(PyEntityObject *self);
static PyObject *PyEntity_richcompare(PyObject *a, PyObject *b, int op);
static void      PyEntity_dealloc(PyEntityObject *self);
static PyObject *PyEntity_del(PyEntityObject *self);
static PyObject *PyEntity_get_on_path(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_uid(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_name(PyEntityObject *self, void *closure);
static int       PyEntity_set_name(PyEntityObject *self, PyObject *value, void *closure);
static PyObject *PyEntity_get_zombie(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_duty(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_duty_age(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_height(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_pos(PyEntityObject *self, void *closure);
static int       PyEntity_set_pos(PyEntityObject *self, PyObject *value, void *closure);
static PyObject *PyEntity_get_scale(PyEntityObject *self, void *closure);
static int       PyEntity_set_scale(PyEntityObject *self, PyObject *value, void *closure);
static PyObject *PyEntity_get_rotation(PyEntityObject *self, void *closure);
static int       PyEntity_set_rotation(PyEntityObject *self, PyObject *value, void *closure);
static PyObject *PyEntity_get_selectable(PyEntityObject *self, void *closure);
static int       PyEntity_set_selectable(PyEntityObject *self, PyObject *value, void *closure);
static PyObject *PyEntity_get_idle(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_selection_radius(PyEntityObject *self, void *closure);
static int       PyEntity_set_selection_radius(PyEntityObject *self, PyObject *value, 
                                               void *closure);
static PyObject *PyEntity_get_pfobj_path(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_top_screen_pos(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_faction_id(PyEntityObject *self, void *closure);
static int       PyEntity_set_faction_id(PyEntityObject *self, PyObject *value, void *closure);
static PyObject *PyEntity_get_vision_range(PyEntityObject *self, void *closure);
static int       PyEntity_set_vision_range(PyEntityObject *self, PyObject *value, void *closure);
static PyObject *PyEntity_get_tags(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_bounds(PyEntityObject *self, void *closure);
static PyObject *PyEntity_register(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_unregister(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_notify(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_select(PyEntityObject *self);
static PyObject *PyEntity_deselect(PyEntityObject *self);
static PyObject *PyEntity_stop(PyEntityObject *self);
static PyObject *PyEntity_face_towards(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_follow_path(PyEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyEntity_stop_path(PyEntityObject *self);
static PyObject *PyEntity_set_model(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_ping(PyEntityObject *self);
static PyObject *PyEntity_zombiefy(PyEntityObject *self);
static PyObject *PyEntity_add_tag(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_remove_tag(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_is_garrisoned(PyEntityObject *self);
static PyObject *PyEntity_set_icons(PyEntityObject *self, PyObject *value);
static PyObject *PyEntity_set_cluster_type(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_set_district_reach(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_get_district_reach(PyEntityObject *self, void *closure);
static PyObject *PyEntity_set_provision(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_replenish(PyEntityObject *self);
static PyObject *PyEntity_set_serve_radius(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_get_serve_radius(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_provision_tier(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_provision_timer_ms(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_provision_fetching(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_auto_replenish(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_billeted(PyEntityObject *self, void *closure);
static int       PyEntity_set_billeted(PyEntityObject *self, PyObject *value, void *closure);
static int       PyEntity_set_auto_replenish(PyEntityObject *self, PyObject *value, void *closure);
static PyObject *PyEntity_set_quiver(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_resupply(PyEntityObject *self);
static PyObject *PyEntity_set_ammo(PyEntityObject *self, PyObject *args);
static PyObject *PyEntity_get_ammo(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_max_ammo(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_auto_resupply(PyEntityObject *self, void *closure);
static int       PyEntity_set_auto_resupply(PyEntityObject *self, PyObject *value, void *closure);
static PyObject *PyEntity_get_cluster_id(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_pending_cluster_id(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_cluster_type(PyEntityObject *self, void *closure);
static PyObject *PyEntity_get_icons(PyEntityObject *self);
static PyObject *PyEntity_clear_icons(PyEntityObject *self);
static PyObject *PyEntity_pickle(PyEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyMethodDef PyEntity_methods[] = {
    {"__del__", 
    (PyCFunction)PyEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"register", 
    (PyCFunction)PyEntity_register, METH_VARARGS,
    "Registers the specified callable to be invoked when an event of the specified type "
    "is sent to this entity." },

    {"unregister", 
    (PyCFunction)PyEntity_unregister, METH_VARARGS,
    "Unregisters a callable previously registered to be invoked on the specified event."},

    {"notify", 
    (PyCFunction)PyEntity_notify, METH_VARARGS,
    "Send a specific event to an entity in order to invoke the entity's event handlers. Weakref "
    "arguments are automatically unpacked before being passed to the handler."},

    {"select", 
    (PyCFunction)PyEntity_select, METH_NOARGS,
    "Adds the entity to the current unit selection, if it is not present there already."},

    {"deselect", 
    (PyCFunction)PyEntity_deselect, METH_NOARGS,
    "Removes the entity from the current unit selection, if it is selected."},

    {"stop", 
    (PyCFunction)PyEntity_stop, METH_NOARGS,
    "Issues a 'stop' command to the entity, stopping its' movement and attack. Cancels 'hold position' order."},

    {"face_towards", 
    (PyCFunction)PyEntity_face_towards, METH_VARARGS,
    "Make the entity face towards the specified point."},

    {"follow_path", 
    (PyCFunction)PyEntity_follow_path, METH_VARARGS | METH_KEYWORDS,
    "Take the entity smoothly from where it is through 'points', facing the way it goes. A point is "
    "a tuple of 3 floats. Either give the 'duration' of the whole path in milliseconds, which the "
    "legs share by their lengths, or make 'points' a list of (point, milliseconds) tuples. It leans "
    "into its turns by up to 'bank' degrees. With 'ease' it starts and ends at rest. An "
    "EVENT_ENTITY_PATH_FINISHED event is sent to the entity at the end with whether it reached the "
    "last point. A path under way is replaced. Not for units, which have orders, nor buildings."},

    {"stop_path", 
    (PyCFunction)PyEntity_stop_path, METH_NOARGS,
    "End the entity's path where it is. Does nothing if it is not on one."},

    {"set_model", 
    (PyCFunction)PyEntity_set_model, METH_VARARGS,
    "Replace the current entity's current model and animation data with the specified PFOBJ data."},

    {"ping", 
    (PyCFunction)PyEntity_ping, METH_NOARGS,
    "Temporarily blink the enitity's selection circle."},

    {"zombiefy", 
    (PyCFunction)PyEntity_zombiefy, METH_NOARGS,
    "Make the entity a 'zombie', effectively removing it from the game simulation but allowing "
    "the scripting object to persist."},

    {"add_tag", 
    (PyCFunction)PyEntity_add_tag, METH_VARARGS,
    "Add a string tag to this entity's list of tags."},

    {"remove_tag", 
    (PyCFunction)PyEntity_remove_tag, METH_VARARGS,
    "Remove a string tag from this entity's list of tags."},

    {"is_garrisoned", 
    (PyCFunction)PyEntity_is_garrisoned, METH_VARARGS,
    "Returns True if the entity is currently garrisoned."},

    {"set_icons", 
    (PyCFunction)PyEntity_set_icons, METH_VARARGS,
    "Assign a set of icons to be displayed over the entity."},

    {"set_provision", 
    (PyCFunction)PyEntity_set_provision, METH_VARARGS,
    "Takes a resource name, a number of meals, an interval in seconds and whether to fetch food by "
    "itself, and optionally how many seconds of hunger it takes to starve. The unit then eats a meal "
    "every interval, and when it has none left goes hungry, and after a while starves, until it eats "
    "at a store of the resource."},

    {"set_serve_radius",
    (PyCFunction)PyEntity_set_serve_radius, METH_VARARGS,
    "Takes a distance: the storage site hands what it holds to the units of its faction within it, "
    "where they stand, as they need food or shots; in a group, to that group's units alone. 0 for "
    "none."},

    {"replenish", 
    (PyCFunction)PyEntity_replenish, METH_NOARGS,
    "Sends the unit to eat at the nearest store of its food. Returns False if there is none."},

    {"set_quiver", 
    (PyCFunction)PyEntity_set_quiver, METH_VARARGS,
    "Takes a resource name, the shots in one unit of it, the units carried when full and whether "
    "to go for more by itself. The ranged unit then fires only while it has shots, starting full."},

    {"resupply", 
    (PyCFunction)PyEntity_resupply, METH_NOARGS,
    "Sends the unit to fill its quiver at the nearest store of its shots. Returns False if there is "
    "none."},

    {"set_ammo", 
    (PyCFunction)PyEntity_set_ammo, METH_VARARGS,
    "Sets the shots the unit has left; a negative number makes them unlimited."},

    {"set_district_reach",
    (PyCFunction)PyEntity_set_district_reach, METH_VARARGS,
    "Takes a path cost: how far the district of this hub reaches. Set after its cluster type."},

    {"set_cluster_type", 
    (PyCFunction)PyEntity_set_cluster_type, METH_VARARGS,
    "Takes a type name and a link radius. Once completed, the building joins the oldest cluster of "
    "that type and faction whose anchor is within the radius, or starts one, and pools its storage "
    "with the rest of the cluster."},

    {"clear_icons", 
    (PyCFunction)PyEntity_clear_icons, METH_NOARGS,
    "Clear the set of icons displayed over the entity."},

    {"get_icons", 
    (PyCFunction)PyEntity_get_icons, METH_NOARGS,
    "Get the set of icons displayed over the entity."},

    {"__pickle__", 
    (PyCFunction)PyEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.Entity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyGetSetDef PyEntity_getset[] = {
    {"on_path",
    (getter)PyEntity_get_on_path, NULL,
    "Whether the entity is being taken along a path by 'follow_path'.",
    NULL},
    {"uid",
    (getter)PyEntity_get_uid, NULL,
    "The unique integer ID of this entity",
    NULL},
    {"provision_tier",
    (getter)PyEntity_get_provision_tier, NULL,
    "How hungry the unit is: pf.PROVISION_FED, pf.PROVISION_HUNGRY or pf.PROVISION_STARVING.",
    NULL},
    {"provision_timer_ms",
    (getter)PyEntity_get_provision_timer_ms, NULL,
    "The milliseconds until the unit's next meal when fed, until it starves when hungry, and for "
    "which it has starved when starving.",
    NULL},
    {"provision_fetching",
    (getter)PyEntity_get_provision_fetching, NULL,
    "Whether the unit is on its way to a store to eat.",
    NULL},
    {"serve_radius",
    (getter)PyEntity_get_serve_radius, NULL,
    "How far the storage site hands out what it holds, or 0.",
    NULL},
    {"auto_replenish",
    (getter)PyEntity_get_auto_replenish, (setter)PyEntity_set_auto_replenish,
    "Whether the unit goes for food by itself as soon as it is hungry.",
    NULL},
    {"billeted",
    (getter)PyEntity_get_billeted, (setter)PyEntity_set_billeted,
    "Whether the unit, standing in its realm's territory, is fed from its district's stores where "
    "it stands rather than walk to one.",
    NULL},
    {"ammo",
    (getter)PyEntity_get_ammo, NULL,
    "The shots the unit has left, or -1 if it needs none.",
    NULL},
    {"max_ammo",
    (getter)PyEntity_get_max_ammo, NULL,
    "The shots the unit's quiver holds when full, or 0 if it has none.",
    NULL},
    {"auto_resupply",
    (getter)PyEntity_get_auto_resupply, (setter)PyEntity_set_auto_resupply,
    "Whether the unit goes to fill its quiver by itself when it runs low.",
    NULL},
    {"district_reach",
    (getter)PyEntity_get_district_reach, NULL,
    "How far by path the district of this hub reaches, or 0.",
    NULL},
    {"cluster_id",
    (getter)PyEntity_get_cluster_id, NULL,
    "The ID of the cluster of buildings this one belongs to, or 0.",
    NULL},
    {"pending_cluster_id",
    (getter)PyEntity_get_pending_cluster_id, NULL,
    "The ID of the cluster this marked site is promised a place in once it stands, or 0.",
    NULL},
    {"cluster_type",
    (getter)PyEntity_get_cluster_type, NULL,
    "The (type name, link radius) tuple the building clusters by, or None.",
    NULL},
    {"name",
    (getter)PyEntity_get_name, (setter)PyEntity_set_name,
    "Custom name given to this enity.",
    NULL},
    {"zombie",
    (getter)PyEntity_get_zombie, NULL,
    "Returns True if the entity is a zombie (destroyed in the game simulation, but retained via a scripting reference).",
    NULL},
    {"duty",
    (getter)PyEntity_get_duty, NULL,
    "What the unit is at, kept through its meals and other interruptions: (kind, target, good, by, "
    "waiting), the kind one of 'gather', 'build', 'supply', 'post' or 'ingredient', the target the "
    "store its loads go to, the site, the store it supplies, the workshop or the building, the good "
    "for gathering and supplying, 'by' one of 'player', 'city' or 'automation', and 'waiting' whether "
    "a supplier stands by for its next request. None without a duty.",
    NULL},
    {"duty_age",
    (getter)PyEntity_get_duty_age, NULL,
    "How many seconds the unit has been at its duty, or 0 without one.",
    NULL},
    {"height",
    (getter)PyEntity_get_height, NULL,
    "Returns the scaled height of the entity, in OpenGL coordinates.",
    NULL},
    {"pos",
    (getter)PyEntity_get_pos, (setter)PyEntity_set_pos,
    "The XYZ position in worldspace coordinates.",
    NULL},
    {"scale",
    (getter)PyEntity_get_scale, (setter)PyEntity_set_scale,
    "The XYZ scaling factors.",
    NULL},
    {"rotation",
    (getter)PyEntity_get_rotation, (setter)PyEntity_set_rotation,
    "XYZW quaternion for rotaion about local origin.",
    NULL},
    {"selectable",
    (getter)PyEntity_get_selectable, (setter)PyEntity_set_selectable,
    "Flag indicating whether this entity can be selected with the mouse.",
    NULL},
    {"idle",
    (getter)PyEntity_get_idle, NULL,
    "Boolean indicating whether the entity is currently in an idle state.",
    NULL},
    {"selection_radius",
    (getter)PyEntity_get_selection_radius, (setter)PyEntity_set_selection_radius,
    "Radius (in OpenGL coordinates) of the unit selection circle for this entity.",
    NULL},
    {"pfobj_path",
    (getter)PyEntity_get_pfobj_path, NULL,
    "The relative path of the PFOBJ file used to instantiate the entity. Readonly.",
    NULL},
    {"top_screen_pos",
    (getter)PyEntity_get_top_screen_pos, NULL,
    "Get the location of the top center point of the entity, in screenspace coordinates.",
    NULL},
    {"faction_id",
    (getter)PyEntity_get_faction_id, (setter)PyEntity_set_faction_id,
    "Index of the faction that the entity belongs to.",
    NULL},
    {"vision_range",
    (getter)PyEntity_get_vision_range, (setter)PyEntity_set_vision_range,
    "The radius (in OpenGL coordinates) that the entity sees around itself.",
    NULL},
    {"tags",
    (getter)PyEntity_get_tags, NULL,
    "Return a tuple with all the entity's tags.",
    NULL},
    {"bounds",
    (getter)PyEntity_get_bounds, NULL,
    "Return an (X, Y, Z) tuple of the dimensions of the entity's bounding box (in OpenGL coordinates).",
    NULL},
    {NULL}  /* Sentinel */
};

static PyTypeObject PyEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "pf.Entity",               /* tp_name */
    sizeof(PyEntityObject),    /* tp_basicsize */
    0,                         /* tp_itemsize */
    (destructor)PyEntity_dealloc,/* tp_dealloc */
    0,                         /* tp_print */
    0,                         /* tp_getattr */
    0,                         /* tp_setattr */
    0,                         /* tp_reserved */
    0,                         /* tp_repr */
    0,                         /* tp_as_number */
    0,                         /* tp_as_sequence */
    0,                         /* tp_as_mapping */
    (hashfunc)PyEntity_hash,   /* tp_hash  */
    0,                         /* tp_call */
    0,                         /* tp_str */
    0,                         /* tp_getattro */
    0,                         /* tp_setattro */
    0,                         /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE, /* tp_flags */
    "Permafrost Engine generic game entity.", /* tp_doc */
    0,                         /* tp_traverse */
    0,                         /* tp_clear */
    PyEntity_richcompare,      /* tp_richcompare */
    0,                         /* tp_weaklistoffset */
    0,                         /* tp_iter */
    0,                         /* tp_iternext */
    PyEntity_methods,          /* tp_methods */
    0,                         /* tp_members */
    PyEntity_getset,           /* tp_getset */
    0,                         /* tp_base */
    0,                         /* tp_dict */
    0,                         /* tp_descr_get */
    0,                         /* tp_descr_set */
    0,                         /* tp_dictoffset */
    0,                         /* tp_init */
    0,                         /* tp_alloc */
    PyEntity_new,              /* tp_new */
};

/*****************************************************************************/
/* pf.AnimEntity                                                             */
/*****************************************************************************/

typedef struct {
    PyEntityObject super; 
}PyAnimEntityObject;

static int       PyAnimEntity_init(PyAnimEntityObject *self, PyObject *args, PyObject *kwds);
static PyObject *PyAnimEntity_del(PyAnimEntityObject *self);
static PyObject *PyAnimEntity_play_anim(PyAnimEntityObject *self, PyObject *args, PyObject *kwds);
static PyObject *PyAnimEntity_get_anim(PyAnimEntityObject *self);
static PyObject *PyAnimEntity_pickle(PyAnimEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyAnimEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyMethodDef PyAnimEntity_methods[] = {
    {"play_anim", 
    (PyCFunction)PyAnimEntity_play_anim, METH_VARARGS | METH_KEYWORDS,
    "Play the animation clip with the specified name. "
    "Set kwarg 'mode=%d' to set the animation mode. The default is ANIM_MODE_LOOP."},

    {"get_anim", 
    (PyCFunction)PyAnimEntity_get_anim, METH_NOARGS,
    "Get the name of the currently playing animation clip."},

    {"__del__", 
    (PyCFunction)PyAnimEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__", 
    (PyCFunction)PyAnimEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine animated entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyAnimEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.AnimEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyTypeObject PyAnimEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.AnimEntity",
    .tp_basicsize = sizeof(PyAnimEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine animated entity. This type requires the "
                    "'idle_clip' keyword argument to be passed to __init__. "
                    "This is a subclass of pf.Entity.",
    .tp_methods   = PyAnimEntity_methods,
    .tp_base      = &PyEntity_type,
    .tp_init      = (initproc)PyAnimEntity_init,
};
 
/*****************************************************************************/
/* pf.CombatableEntity                                                       */
/*****************************************************************************/

typedef struct {
    PyEntityObject super; 
}PyCombatableEntityObject;

static int       PyCombatableEntity_init(PyCombatableEntityObject *self, PyObject *args, PyObject *kwds);
static PyObject *PyCombatableEntity_del(PyCombatableEntityObject *self);
static PyObject *PyCombatableEntity_get_hp(PyCombatableEntityObject *self, void *closure);
static int       PyCombatableEntity_set_hp(PyCombatableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyCombatableEntity_get_max_hp(PyCombatableEntityObject *self, void *closure);
static int       PyCombatableEntity_set_max_hp(PyCombatableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyCombatableEntity_get_base_dmg(PyCombatableEntityObject *self, void *closure);
static int       PyCombatableEntity_set_base_dmg(PyCombatableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyCombatableEntity_get_base_armour(PyCombatableEntityObject *self, void *closure);
static int       PyCombatableEntity_set_base_armour(PyCombatableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyCombatableEntity_get_armour_points(PyCombatableEntityObject *self, void *closure);
static int       PyCombatableEntity_set_armour_points(PyCombatableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyCombatableEntity_get_effective_armour_points(PyCombatableEntityObject *self, void *closure);
static PyObject *PyCombatableEntity_get_effective_dmg(PyCombatableEntityObject *self, void *closure);
static PyObject *PyCombatableEntity_get_invulnerable(PyCombatableEntityObject *self, void *closure);
static int       PyCombatableEntity_set_invulnerable(PyCombatableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyCombatableEntity_add_modifier(PyCombatableEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyCombatableEntity_remove_modifier(PyCombatableEntityObject *self, PyObject *args);
static PyObject *PyCombatableEntity_clear_modifiers(PyCombatableEntityObject *self);
static PyObject *PyCombatableEntity_get_bonus(PyCombatableEntityObject *self, PyObject *args);
static PyObject *PyCombatableEntity_set_group_bonus(PyCombatableEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyCombatableEntity_clear_group_bonus(PyCombatableEntityObject *self, PyObject *args);
static PyObject *PyCombatableEntity_get_effective_range(PyCombatableEntityObject *self, void *closure);
static PyObject *PyCombatableEntity_get_effective_invulnerable(PyCombatableEntityObject *self, void *closure);
static PyObject *PyCombatableEntity_get_attack_range(PyCombatableEntityObject *self, void *closure);
static int       PyCombatableEntity_set_attack_range(PyCombatableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyCombatableEntity_get_damage_type(PyCombatableEntityObject *self, void *closure);
static int       PyCombatableEntity_set_damage_type(PyCombatableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyCombatableEntity_get_armour_type(PyCombatableEntityObject *self, void *closure);
static int       PyCombatableEntity_set_armour_type(PyCombatableEntityObject *self, PyObject *value, void *closure);
static int       PyCombatableEntity_set_corpse_model(PyCombatableEntityObject *self, PyObject *value, void *closure);
static int       PyCombatableEntity_set_projectile_fire_desc(PyCombatableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyCombatableEntity_hold_position(PyCombatableEntityObject *self);
static PyObject *PyCombatableEntity_die(PyCombatableEntityObject *self);
static PyObject *PyCombatableEntity_attack(PyCombatableEntityObject *self, PyObject *args);
static PyObject *PyCombatableEntity_pickle(PyCombatableEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyCombatableEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyMethodDef PyCombatableEntity_methods[] = {
    {"die", 
    (PyCFunction)PyCombatableEntity_die, METH_NOARGS,
    "Kills the entity through the ordinary death path, as if its health had run out."},

    {"hold_position", 
    (PyCFunction)PyCombatableEntity_hold_position, METH_NOARGS,
    "Issues a 'hold position' order to the entity, stopping it and preventing it from moving to attack."},

    {"attack",
    (PyCFunction)PyCombatableEntity_attack, METH_VARARGS,
    "Issues an 'attack move' order to the entity at the XZ position specified by the argument."},

    {"add_modifier",
    (PyCFunction)PyCombatableEntity_add_modifier, METH_VARARGS | METH_KEYWORDS,
    "Add a timed modifier to one of the entity's stats. Takes the kind (one of pf.COMBAT_MOD_ARMOUR, "
    "pf.COMBAT_MOD_DAMAGE, pf.COMBAT_MOD_SPEED, pf.COMBAT_MOD_RANGE, pf.COMBAT_MOD_INVULNERABLE) and "
    "the amount to add, in armour points, damage per hit, OpenGL coords per second, or OpenGL coords "
    "respectively; any positive amount of pf.COMBAT_MOD_INVULNERABLE grants immunity. With 'percent' "
    "set, the amount is a fraction of the base stat instead, so 0.2 is +20%. The optional 'duration' "
    "is in seconds; 0 (the default) lasts until removed. The optional 'tag' names the modifier for "
    "'remove_modifier', and adding a tag that is already live replaces it rather than stacking."},

    {"remove_modifier",
    (PyCFunction)PyCombatableEntity_remove_modifier, METH_VARARGS,
    "Remove every modifier of this entity carrying the specified tag."},

    {"clear_modifiers",
    (PyCFunction)PyCombatableEntity_clear_modifiers, METH_NOARGS,
    "Remove all of the entity's modifiers, tagged or not."},

    {"get_bonus",
    (PyCFunction)PyCombatableEntity_get_bonus, METH_VARARGS,
    "Returns the summed amount of every live modifier of the specified kind."},

    {"set_group_bonus",
    (PyCFunction)PyCombatableEntity_set_group_bonus, METH_VARARGS | METH_KEYWORDS,
    "Declare a bonus this entity grants to every member of whatever group it is in, taking a tag, "
    "the path of the icon the group banner draws for it, a kind and an amount, with the same 'percent' "
    "meaning as 'add_modifier'. The bonus lapses as soon as the entity leaves the group, and two members "
    "granting the same tag count once rather than stacking."},

    {"clear_group_bonus",
    (PyCFunction)PyCombatableEntity_clear_group_bonus, METH_VARARGS,
    "Withdraw the group bonus this entity grants under the specified tag."},

    {"__del__", 
    (PyCFunction)PyCombatableEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__", 
    (PyCFunction)PyCombatableEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine combatable entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyCombatableEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.CombatableEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyGetSetDef PyCombatableEntity_getset[] = {
    {"hp",
    (getter)PyCombatableEntity_get_hp, (setter)PyCombatableEntity_set_hp,
    "The current number of hitpoints that the entity has.",
    NULL},
    {"max_hp",
    (getter)PyCombatableEntity_get_max_hp, (setter)PyCombatableEntity_set_max_hp,
    "The maximum number of hitpoints that the entity starts out with.",
    NULL},
    {"base_dmg",
    (getter)PyCombatableEntity_get_base_dmg, (setter)PyCombatableEntity_set_base_dmg,
    "The base damage for which this entity's attacks hit.",
    NULL},
    {"base_armour",
    (getter)PyCombatableEntity_get_base_armour, (setter)PyCombatableEntity_set_base_armour,
    "The base armour as the fraction of incoming damage blocked, in [0.0, 1.0]. This is a view "
    "of 'armour_points': setting it stores the equivalent flat armour, and a fraction above the "
    "99% cap saturates there. Total immunity is not reachable this way - use 'invulnerable'.",
    NULL},
    {"armour_points",
    (getter)PyCombatableEntity_get_armour_points, (setter)PyCombatableEntity_set_armour_points,
    "The base armour in flat points, in [0, pf.ARMOUR_MAX_POINTS]. Incoming damage is scaled by "
    "pf.ARMOUR_K / (pf.ARMOUR_K + armour), so pf.ARMOUR_K points halve it.",
    NULL},
    {"effective_armour_points",
    (getter)PyCombatableEntity_get_effective_armour_points, NULL,
    "The armour actually used against incoming damage: the base plus every live armour modifier.",
    NULL},
    {"effective_base_dmg",
    (getter)PyCombatableEntity_get_effective_dmg, NULL,
    "The damage this entity's attacks actually land: the base plus every live damage modifier.",
    NULL},
    {"effective_attack_range",
    (getter)PyCombatableEntity_get_effective_range, NULL,
    "The range this entity actually attacks from: the base plus every live range modifier. Stays 0 "
    "for melee units, which a range modifier never lifts off the ground.",
    NULL},
    {"effective_invulnerable",
    (getter)PyCombatableEntity_get_effective_invulnerable, NULL,
    "Whether the entity is invulnerable, from either the flag or a live modifier.",
    NULL},
    {"invulnerable",
    (getter)PyCombatableEntity_get_invulnerable, (setter)PyCombatableEntity_set_invulnerable,
    "Whether the entity takes no damage at all and cannot be killed by an attack.",
    NULL},
    {"attack_range",
    (getter)PyCombatableEntity_get_attack_range, (setter)PyCombatableEntity_set_attack_range,
    "The distance from which an entity can attack. 0 for melee units.",
    NULL},
    {"damage_type",
    (getter)PyCombatableEntity_get_damage_type, (setter)PyCombatableEntity_set_damage_type,
    "The damage type ID of this entity's attacks, an integer in [0, pf.DAMAGE_TYPE_MAX). Selects "
    "the row of the damage table applied against the target's armour type. The meaning of each "
    "ID is defined by the scripts.",
    NULL},
    {"armour_type",
    (getter)PyCombatableEntity_get_armour_type, (setter)PyCombatableEntity_set_armour_type,
    "The armour type ID of this entity, an integer in [0, pf.ARMOUR_TYPE_MAX). Selects the column "
    "of the damage table applied to incoming attacks. The meaning of each ID is defined by the "
    "scripts.",
    NULL},
    {"corpse_model",
    NULL, (setter)PyCombatableEntity_set_corpse_model,
    "Descriptor of the corpse model to display upon entity death. Only shown for entities with a "
    "death animation. Must be a tuple with 3 values: directory (string), filename (string), "
    "model scale (tuple of 3 floats).",
    NULL},
    {"projectile_fire_descriptor",
    NULL, (setter)PyCombatableEntity_set_projectile_fire_desc,
    "Descriptor of when the ranged entity fires its' projectile. Must be a tuple with 4 values: "
    "the frame offset index (int), the fire mode (0 or 1 for high or low), the bone name (string "
    "or None), and the offset (tuple of 3 floats).",
    NULL},
    {NULL}  /* Sentinel */
};

static PyTypeObject PyCombatableEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.CombatableEntity",
    .tp_basicsize = sizeof(PyCombatableEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine entity which is able to take part in combat. This type "
                    "requires the 'max_hp' and 'base_dmg' keyword arguments, along with exactly "
                    "one of 'armour_points' (flat armour) or 'base_armour' (the fraction of damage "
                    "it blocks), to be passed to __init__. The optional 'attack_range', "
                    "'damage_type', 'armour_type' and 'invulnerable' keyword arguments may also be "
                    "passed. This is a subclass of pf.Entity.",
    .tp_methods   = PyCombatableEntity_methods,
    .tp_base      = &PyEntity_type,
    .tp_getset    = PyCombatableEntity_getset,
    .tp_init      = (initproc)PyCombatableEntity_init,
};

/*****************************************************************************/
/* pf.BuildableEntity                                                        */
/*****************************************************************************/

typedef struct {
    PyEntityObject super; 
}PyBuildableEntityObject;

static int       PyBuildableEntity_init(PyBuildableEntityObject *self, PyObject *args, PyObject *kwds);
static PyObject *PyBuildableEntity_del(PyBuildableEntityObject *self);
static PyObject *PyBuildableEntity_mark(PyBuildableEntityObject *self);
static PyObject *PyBuildableEntity_found(PyBuildableEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyBuildableEntity_supply(PyBuildableEntityObject *self);
static PyObject *PyBuildableEntity_complete(PyBuildableEntityObject *self);
static PyObject *PyBuildableEntity_unobstructed(PyBuildableEntityObject *self);
static PyObject *PyBuildableEntity_placeable(PyBuildableEntityObject *self);
static PyObject *PyBuildableEntity_get_pos(PyBuildableEntityObject *self, void *closure);
static int       PyBuildableEntity_set_pos(PyBuildableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyBuildableEntity_get_founded(PyBuildableEntityObject *self, void *closure);
static PyObject *PyBuildableEntity_get_supplied(PyBuildableEntityObject *self, void *closure);
static PyObject *PyBuildableEntity_get_completed(PyBuildableEntityObject *self, void *closure);
static PyObject *PyBuildableEntity_get_vision_range(PyBuildableEntityObject *self, void *closure);
static int       PyBuildableEntity_set_vision_range(PyBuildableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyBuildableEntity_get_rally_point(PyBuildableEntityObject *self, void *closure);
static int       PyBuildableEntity_set_rally_point(PyBuildableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyBuildableEntity_get_required_resources(PyBuildableEntityObject *self, void *closure);
static PyObject *PyBuildableEntity_pickle(PyBuildableEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyBuildableEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyMethodDef PyBuildableEntity_methods[] = {
    {"mark", 
    (PyCFunction)PyBuildableEntity_mark, METH_NOARGS,
    "Advance a building to the 'MARKED' state from the initial 'PLACEMENT' state, "
    "where it will wait for a worker to found it. Its footprint is set aside for its faction "
    "until then, and the units of the faction and its allies standing on it are sent off it."},

    {"found", 
    (PyCFunction)PyBuildableEntity_found, METH_VARARGS | METH_KEYWORDS,
    "Advance a building to the 'FOUNDED' state from the 'MARKED' state, "
    "where it becomes a build site and wait for workers to supply it."},

    {"supply", 
    (PyCFunction)PyBuildableEntity_supply, METH_NOARGS,
    "Advance a building to the 'SUPPLIED' state from the 'FOUNDED' state, "
    "where it meets the construction resource requirements and wait for workers to finish constructing it."},

    {"complete", 
    (PyCFunction)PyBuildableEntity_complete, METH_NOARGS,
    "Advance a building to the 'COMPLETED' state from the 'SUPPLIED' state."},

    {"unobstructed", 
    (PyCFunction)PyBuildableEntity_unobstructed, METH_NOARGS,
    "Returns True if there is no obstruction under any of the building's tiles."},

    {"placeable", 
    (PyCFunction)PyBuildableEntity_placeable, METH_NOARGS,
    "Returns True if the building's faction may mark it where it stands: units of the faction "
    "and its allies are not in the way, as marking sends them off, but the footprint of another "
    "marked building is."},

    {"__del__", 
    (PyCFunction)PyBuildableEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__", 
    (PyCFunction)PyBuildableEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine buildable entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyBuildableEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.BuildableEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyGetSetDef PyBuildableEntity_getset[] = {
    {"pos",
    (getter)PyBuildableEntity_get_pos, (setter)PyBuildableEntity_set_pos,
    "The XYZ position in worldspace coordinates.",
    NULL},
    {"vision_range",
    (getter)PyBuildableEntity_get_vision_range, (setter)PyBuildableEntity_set_vision_range,
    "The radius (in OpenGL coordinates) that the entity sees around itself.",
    NULL},
    {"rally_point",
    (getter)PyBuildableEntity_get_rally_point, (setter)PyBuildableEntity_set_rally_point,
    "The location to which newly created or upgraded units will rally to.",
    NULL},
    {"founded",
    (getter)PyBuildableEntity_get_founded, NULL,
    "Boolean indicating if the building is at or past the 'FOUNDED' state.",
    NULL},
    {"supplied",
    (getter)PyBuildableEntity_get_supplied, NULL,
    "Boolean indicating if the building is at or past the 'SUPPLIED' state.",
    NULL},
    {"completed",
    (getter)PyBuildableEntity_get_completed, NULL,
    "Boolean indicating if the building is at or past the 'COMPLETED' state.",
    NULL},
    {"selectable",
    (getter)PyEntity_get_selectable, NULL,
    "Flag indicating whether this entity can be selected with the mouse.",
    NULL},
    {"required_resources",
    (getter)PyBuildableEntity_get_required_resources, NULL,
    "Get a dictionary of the resources required to supply this building.",
    NULL},
    {NULL}  /* Sentinel */
};

static PyTypeObject PyBuildableEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.BuildableEntity",
    .tp_basicsize = sizeof(PyBuildableEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine entity buildable entity. This is a subclass of pf.Entity. "
                    "The building starts out in the 'PLACEMENT' state. It must then go through the 'MARKED', "
                    "'FOUNDED', 'SUPPLIED', and 'COMPLETED' states. This type requires the 'required_resources' "
                    "keyword argument to be passed to __init__.",
    .tp_methods   = PyBuildableEntity_methods,
    .tp_base      = &PyEntity_type,
    .tp_getset    = PyBuildableEntity_getset,
    .tp_init      = (initproc)PyBuildableEntity_init,
};

/*****************************************************************************/
/* pf.BuilderEntity                                                          */
/*****************************************************************************/

typedef struct {
    PyEntityObject super; 
}PyBuilderEntityObject;

static PyObject *PyBuilderEntity_del(PyBuilderEntityObject *self);
static int       PyBuilderEntity_init(PyBuilderEntityObject *self, PyObject *args, PyObject *kwds);
static PyObject *PyBuilderEntity_build(PyBuilderEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyBuilderEntity_build_target(PyBuilderEntityObject *self);
static PyObject *PyBuilderEntity_queue_build(PyBuilderEntityObject *self, PyObject *args);
static PyObject *PyBuilderEntity_command_queue(PyBuilderEntityObject *self);
static PyObject *PyBuilderEntity_clear_command_queue(PyBuilderEntityObject *self);
static PyObject *PyBuilderEntity_order_build(PyBuilderEntityObject *self, PyObject *args);
static PyObject *PyBuilderEntity_pickle(PyBuilderEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyBuilderEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyMethodDef PyBuilderEntity_methods[] = {
    {"build",
    (PyCFunction)PyBuilderEntity_build, METH_VARARGS | METH_KEYWORDS,
    "Issue an order to build a specific buildable entity. The order counts as the player's own "
    "unless the 'player' keyword is False, as for one a script gives of its own accord."},

    {"build_target", 
    (PyCFunction)PyBuilderEntity_build_target, METH_NOARGS,
    "The building this entity is on its way to or at work on, or None."},

    {"queue_build", 
    (PyCFunction)PyBuilderEntity_queue_build, METH_VARARGS,
    "Queue an order to build a specific buildable entity behind the entity's other queued "
    "orders. An entity with no work to do takes it up at once. The sites in the queue are "
    "all founded before any is supplied and built. An order given without queueing clears "
    "the queue."},

    {"command_queue", 
    (PyCFunction)PyBuilderEntity_command_queue, METH_NOARGS,
    "The targets of the entity's queued orders, in the order they are to be carried out."},

    {"clear_command_queue", 
    (PyCFunction)PyBuilderEntity_clear_command_queue, METH_NOARGS,
    "Drop all of the entity's queued orders."},

    {"order_build", 
    (PyCFunction)PyBuilderEntity_order_build, METH_VARARGS,
    "Send the entity to build or mend a building as the player's right click on it does, a site "
    "not yet founded included. Returns False when the building has no need of a builder."},

    {"__del__", 
    (PyCFunction)PyBuilderEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__", 
    (PyCFunction)PyBuilderEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine builder entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyBuilderEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.BuilderEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyTypeObject PyBuilderEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.BuilderEntity",
    .tp_basicsize = sizeof(PyBuilderEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine builder entity. This is a subclass of pf.Entity. This kind of "
                    "entity is able to construct and repair pf.BuildableEntity instances. This type "
                    "requires the 'build_speed' keyword argument to be passed to '__init__'.",
    .tp_methods   = PyBuilderEntity_methods,
    .tp_base      = &PyEntity_type,
    .tp_init      = (initproc)PyBuilderEntity_init,
};

/*****************************************************************************/
/* pf.ResourceEntity                                                         */
/*****************************************************************************/

typedef struct {
    PyEntityObject super;
}PyResourceEntityObject;

static PyObject *PyResourceEntity_del(PyResourceEntityObject *self);
static int       PyResourceEntity_init(PyResourceEntityObject *self, PyObject *args, PyObject *kwds);
static PyObject *PyResourceEntity_pickle(PyResourceEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyResourceEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);
static PyObject *PyResourceEntity_get_cursor(PyResourceEntityObject *self, void *closure);
static int       PyResourceEntity_set_cursor(PyResourceEntityObject *self, PyObject *value, void *closure);
static PyObject *PyResourceEntity_get_name(PyResourceEntityObject *self, void *closure);
static PyObject *PyResourceEntity_get_amount(PyResourceEntityObject *self, void *closure);
static int       PyResourceEntity_set_amount(PyResourceEntityObject *self, PyObject *value, void *closure);
static PyObject *PyResourceEntity_get_replenishable(PyResourceEntityObject *self, void *closure);
static int       PyResourceEntity_set_replenishable(PyResourceEntityObject *self, PyObject *value, void *closure);
static PyObject *PyResourceEntity_get_instant(PyResourceEntityObject *self, void *closure);
static int       PyResourceEntity_set_instant(PyResourceEntityObject *self, PyObject *value, void *closure);
static PyObject *PyResourceEntity_get_dormant(PyResourceEntityObject *self, void *closure);
static int       PyResourceEntity_set_dormant(PyResourceEntityObject *self, PyObject *value, void *closure);
static PyObject *PyResourceEntity_get_hunt_hits(PyResourceEntityObject *self, void *closure);
static int       PyResourceEntity_set_hunt_hits(PyResourceEntityObject *self, PyObject *value, void *closure);
static PyObject *PyResourceEntity_get_max_gatherers(PyResourceEntityObject *self, void *closure);
static int       PyResourceEntity_set_max_gatherers(PyResourceEntityObject *self, PyObject *value, void *closure);
static PyObject *PyResourceEntity_get_gatherers(PyResourceEntityObject *self, void *closure);
static PyObject *PyResourceEntity_get_restored_amount(PyResourceEntityObject *self, void *closure);
static int       PyResourceEntity_set_restored_amount(PyResourceEntityObject *self, PyObject *value, void *closure);
static PyObject *PyResourceEntity_get_replenish_amount(PyResourceEntityObject *self, PyObject *args);
static PyObject *PyResourceEntity_set_replenish_amount(PyResourceEntityObject *self, PyObject *args);

static PyMethodDef PyResourceEntity_methods[] = {

    {"get_replenish_amount", 
    (PyCFunction)PyResourceEntity_get_replenish_amount, METH_VARARGS,
    "Gets the amount of a resource required to replenish the resource after it is exhausted."},

    {"set_replenish_amount", 
    (PyCFunction)PyResourceEntity_set_replenish_amount, METH_VARARGS,
    "Sets the amount of a resource required to replenish the resource after it is exhausted."},

    {"__del__", 
    (PyCFunction)PyResourceEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__", 
    (PyCFunction)PyResourceEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine combatable entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyResourceEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.ResourceEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyGetSetDef PyResourceEntity_getset[] = {
    {"cursor",
    (getter)PyResourceEntity_get_cursor, (setter)PyResourceEntity_set_cursor,
    "The name of the cursor to display as a contextual gather command indicator when hovering over the resource.",
    NULL},
    {"replenishable",
    (getter)PyResourceEntity_get_replenishable, (setter)PyResourceEntity_set_replenishable,
    "Boolean indicating whether this resource can be replenished after it is exhausted.",
    NULL},
    {"instant",
    (getter)PyResourceEntity_get_instant, (setter)PyResourceEntity_set_instant,
    "Boolean indicating whether a harvester takes as much of the resource as it can carry at once, "
    "on arriving, rather than working it a swing at a time.",
    NULL},
    {"dormant",
    (getter)PyResourceEntity_get_dormant, (setter)PyResourceEntity_set_dormant,
    "Boolean indicating whether the resource yields nothing for now: no harvester takes it as work, and "
    "those working it leave it as if it were exhausted, though it keeps its amount.",
    NULL},
    {"hunt_hits",
    (getter)PyResourceEntity_get_hunt_hits, (setter)PyResourceEntity_set_hunt_hits,
    "The number of arrows a harvester must still land, shooting from range, before it can work the "
    "resource (game to be hunted). Each fires EVENT_HUNT_HIT on the resource, with the hunter as the arg.",
    NULL},
    {"max_gatherers",
    (getter)PyResourceEntity_get_max_gatherers, (setter)PyResourceEntity_set_max_gatherers,
    "How many gatherers may work the resource at once, 0 for no limit of its own. One who works a resource "
    "with a limit holds a place at it through his loads to the store and his meals, until he is given other work.",
    NULL},
    {"gatherers",
    (getter)PyResourceEntity_get_gatherers, NULL,
    "The number of gatherers holding a place at the resource, which has 'max_gatherers' of them (readonly).",
    NULL},
    {"restored_amount",
    (getter)PyResourceEntity_get_restored_amount, (setter)PyResourceEntity_set_restored_amount,
    "The amount of the resource that will be restored to the entity when it is replenished.",
    NULL},
    {"resource_name",
    (getter)PyResourceEntity_get_name, NULL,
    "The name of resource that can be harvested from this entity",
    NULL},
    {"resource_amount",
    (getter)PyResourceEntity_get_amount, (setter)PyResourceEntity_set_amount,
    "The amount of resources that this entity currently holds",
    NULL},
    {NULL}  /* Sentinel */
};

static PyTypeObject PyResourceEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.ResourceEntity",
    .tp_basicsize = sizeof(PyResourceEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine resource entity. This is a subclass of pf.Entity. This type "
                    "requires the 'resource_name' and 'resource_amount' keyword arguments to be passed to '__init__'.",
    .tp_methods   = PyResourceEntity_methods,
    .tp_base      = &PyEntity_type,
    .tp_getset    = PyResourceEntity_getset,
    .tp_init      = (initproc)PyResourceEntity_init,
};

/*****************************************************************************/
/* pf.HarvesterEntity                                                        */
/*****************************************************************************/

typedef struct {
    PyEntityObject super;
}PyHarvesterEntityObject;

static PyObject *PyHarvesterEntity_del(PyHarvesterEntityObject *self);
static PyObject *PyHarvesterEntity_gather(PyHarvesterEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyHarvesterEntity_drop_off(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_transport(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_get_curr_carry(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_clear_curr_carry(PyHarvesterEntityObject *self);
static PyObject *PyHarvesterEntity_set_curr_carry(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_get_max_carry(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_set_max_carry(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_get_gather_speed(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_set_gather_speed(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_get_do_not_transport(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_set_do_not_transport(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_increase_transport_priority(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_decrease_transport_priority(PyHarvesterEntityObject *self, PyObject *args);
static PyObject *PyHarvesterEntity_pickle(PyHarvesterEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyHarvesterEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);
static PyObject *PyHarvesterEntity_get_strategy(PyHarvesterEntityObject *self, void *closure);
static int       PyHarvesterEntity_set_strategy(PyHarvesterEntityObject *self, PyObject *value, void *closure);
static PyObject *PyHarvesterEntity_get_automatic_transport(PyHarvesterEntityObject *self, void *closure);
static PyObject *PyHarvesterEntity_get_automatic_work(PyHarvesterEntityObject *self, void *closure);
static int       PyHarvesterEntity_set_automatic_work(PyHarvesterEntityObject *self, PyObject *value, void *closure);
static PyObject *PyHarvesterEntity_get_automatic_posts(PyHarvesterEntityObject *self, void *closure);
static int       PyHarvesterEntity_set_automatic_posts(PyHarvesterEntityObject *self, PyObject *value, void *closure);
static PyObject *PyHarvesterEntity_get_mobilized(PyHarvesterEntityObject *self, void *closure);
static int       PyHarvesterEntity_set_mobilized(PyHarvesterEntityObject *self, PyObject *value, void *closure);
static PyObject *PyHarvesterEntity_get_pinned_work(PyHarvesterEntityObject *self, void *closure);
static PyObject *PyHarvesterEntity_get_player_managed(PyHarvesterEntityObject *self, void *closure);
static PyObject *PyHarvesterEntity_get_order_hold(PyHarvesterEntityObject *self, void *closure);
static PyObject *PyHarvesterEntity_get_work_trace(PyHarvesterEntityObject *self, void *closure);
static PyObject *PyHarvesterEntity_get_work_events(PyHarvesterEntityObject *self, void *closure);
static PyObject *PyHarvesterEntity_get_queued_gather(PyHarvesterEntityObject *self, void *closure);
static PyObject *PyHarvesterEntity_get_home_district(PyHarvesterEntityObject *self, void *closure);
static int       PyHarvesterEntity_set_home_district(PyHarvesterEntityObject *self, PyObject *value, void *closure);
static int       PyHarvesterEntity_set_pinned_work(PyHarvesterEntityObject *self, PyObject *value, void *closure);
static int       PyHarvesterEntity_set_automatic_transport(PyHarvesterEntityObject *self, PyObject *value, void *closure);
static PyObject *PyHarvesterEntity_get_total_carry(PyHarvesterEntityObject *self, void *closure);
static PyObject *PyHarvesterEntity_get_transport_priority(PyHarvesterEntityObject *self, void *closure);

static PyObject *PyHarvesterEntity_current_job(PyHarvesterEntityObject *self);

static PyMethodDef PyHarvesterEntity_methods[] = {

    {"current_job", 
    (PyCFunction)PyHarvesterEntity_current_job, METH_NOARGS,
    "Returns a tuple of the carrier's state, the site it fetches from, the site it brings to and the "
    "resource, with None for whatever it does not have."},

    {"__del__", 
    (PyCFunction)PyHarvesterEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"gather", 
    (PyCFunction)PyHarvesterEntity_gather, METH_VARARGS | METH_KEYWORDS,
    "Instruct an entity to harvest a particular resource; with 'player' set, as the player's order."},

    {"drop_off", 
    (PyCFunction)PyHarvesterEntity_drop_off, METH_VARARGS,
    "Instruct an entity to bring the resources it is currently holding to the specified storage site."},

    {"transport", 
    (PyCFunction)PyHarvesterEntity_transport, METH_VARARGS,
    "Instruct an entity to bring resources to the target storage site, using its' strategy and priority list "
    "to select the appropriate source storage sites."},

    {"get_curr_carry", 
    (PyCFunction)PyHarvesterEntity_get_curr_carry, METH_VARARGS,
    "Get the amount of a particular resources that this entity is currently carrying."},

    {"clear_curr_carry", 
    (PyCFunction)PyHarvesterEntity_clear_curr_carry, METH_NOARGS,
    "Clear any resources that the unit is currently carrying."},

    {"set_curr_carry",
    (PyCFunction)PyHarvesterEntity_set_curr_carry, METH_VARARGS,
    "Set the amount of a particular resource that this entity is currently carrying, within what it "
    "is able to carry."},

    {"get_max_carry", 
    (PyCFunction)PyHarvesterEntity_get_max_carry, METH_VARARGS,
    "Get the maximum amount of a particular resources that this entity is able to carry."},

    {"set_max_carry", 
    (PyCFunction)PyHarvesterEntity_set_max_carry, METH_VARARGS,
    "Set how much of the specified resource the entity is able to carry at a time."},

    {"get_gather_speed", 
    (PyCFunction)PyHarvesterEntity_get_gather_speed, METH_VARARGS,
    "Get how much of the specified resource the entity gathers in a single animation."},

    {"set_gather_speed", 
    (PyCFunction)PyHarvesterEntity_set_gather_speed, METH_VARARGS,
    "Set how much of the specified resource the entity gathers in a single animation."},

    {"get_do_not_transport", 
    (PyCFunction)PyHarvesterEntity_get_do_not_transport, METH_VARARGS,
    "Get flag indicating whether the enitty is forbidden from transporting the particular resource."},

    {"set_do_not_transport", 
    (PyCFunction)PyHarvesterEntity_set_do_not_transport, METH_VARARGS,
    "Get flag indicating whether the enitty is forbidden from transporting the particular resource."},

    {"increase_transport_priority", 
    (PyCFunction)PyHarvesterEntity_increase_transport_priority, METH_VARARGS,
    "Move the specified resource up in the priority list the peasant uses for selecting which resource "
    "to bring next to the target storage site."},

    {"decrease_transport_priority", 
    (PyCFunction)PyHarvesterEntity_decrease_transport_priority, METH_VARARGS,
    "Move the specified resource down in the priority list the peasant uses for selecting which resource "
    "to bring next to the target storage site."},

    {"__pickle__", 
    (PyCFunction)PyHarvesterEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine combatable entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyHarvesterEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.HarvesterEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyGetSetDef PyHarvesterEntity_getset[] = {
    {"total_carry",
    (getter)PyHarvesterEntity_get_total_carry, NULL,
    "Get the total amount of resources currently carried by the entity.",
    NULL},
    {"transport_priority",
    (getter)PyHarvesterEntity_get_transport_priority, NULL,
    "Get the ordered list of the resource names that the harvester will prioritize transporting.",
    NULL},
    {"strategy",
    (getter)PyHarvesterEntity_get_strategy, (setter)PyHarvesterEntity_set_strategy,
    "The approach used by the harvester to pick the next storage site to get resources from. "
    "Must be a pf.TRANSPORT_ enum value.",
    NULL},
    {"automatic_work",
    (getter)PyHarvesterEntity_get_automatic_work, (setter)PyHarvesterEntity_set_automatic_work,
    "Whether the worker, when it has no order, finds its own work: building nearby, then gathering "
    "what is most wanted.",
    NULL},
    {"automatic_posts",
    (getter)PyHarvesterEntity_get_automatic_posts, (setter)PyHarvesterEntity_set_automatic_posts,
    "Whether the worker finding its own work takes posts in workshops. The player's orders send it to "
    "one either way.",
    NULL},
    {"mobilized",
    (getter)PyHarvesterEntity_get_mobilized, (setter)PyHarvesterEntity_set_mobilized,
    "Whether the worker is called up: it finds no work of its own and waits to be made into another unit.",
    NULL},
    {"home_district",
    (getter)PyHarvesterEntity_get_home_district, (setter)PyHarvesterEntity_set_home_district,
    "The hub cluster whose district a carrier on District duty serves, or 0 for Free duty.",
    NULL},
    {"pinned_work",
    (getter)PyHarvesterEntity_get_pinned_work, (setter)PyHarvesterEntity_set_pinned_work,
    "The one resource a worker finding its own work gathers, or an empty string to let it choose.",
    NULL},
    {"order_hold",
    (getter)PyHarvesterEntity_get_order_hold, NULL,
    "Always 0.0: the player's orders no longer hold a worker for a while after. Kept for the scripts "
    "of older saves.",
    NULL},
    {"player_ordered",
    (getter)PyHarvesterEntity_get_player_managed, NULL,
    "The same as 'player_managed', for the scripts of older saves.",
    NULL},
    {"player_managed",
    (getter)PyHarvesterEntity_get_player_managed, NULL,
    "Whether the worker is the player's to manage: of no city, and not left to the automation. Any "
    "order of the player's makes it so.",
    NULL},
    {"queued_gather",
    (getter)PyHarvesterEntity_get_queued_gather, NULL,
    "The resource the harvester is to gather once it has dropped off what it carries, or None.",
    NULL},
    {"work_trace",
    (getter)PyHarvesterEntity_get_work_trace, NULL,
    "The worker's last decision about its work: (seconds ago, [(kind, verdict, why, resource, "
    "target, need, workers, wanted, stock, stock target, score), ...]), the steps in the order "
    "they were weighed.",
    NULL},
    {"work_events",
    (getter)PyHarvesterEntity_get_work_events, NULL,
    "What befell the worker at its work since its decision, the latest first: [(seconds ago, kind, "
    "why, resource, target), ...], such as a meal, a hold-up or a post left.",
    NULL},
    {"automatic_transport",
    (getter)PyHarvesterEntity_get_automatic_transport, (setter)PyHarvesterEntity_set_automatic_transport,
    "Boolean indicating whether the unit is currently in 'automatic transport' mode. When in "
    "this mode, the unit will perform transporting jobs each time it becomes idle.",
    NULL},
    {NULL}  /* Sentinel */
};

static PyTypeObject PyHarvesterEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.HarvesterEntity",
    .tp_basicsize = sizeof(PyHarvesterEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine resource entity. This is a subclass of pf.Entity. This kind of "
                    "entity is able to gather and transport resources (from pf.ResourceEntity types).",
    .tp_methods   = PyHarvesterEntity_methods,
    .tp_base      = &PyEntity_type,
    .tp_getset    = PyHarvesterEntity_getset,
};

/*****************************************************************************/
/* pf.StorageSiteEntity                                                      */
/*****************************************************************************/

typedef struct {
    PyEntityObject super;
}PyStorageSiteEntityObject;

static PyObject *PyStorageSiteEntity_del(PyStorageSiteEntityObject *self);
static PyObject *PyStorageSiteEntity_get_curr_amount(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_set_curr_amount(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_capacity(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_own_capacity(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_keep(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_loads_bound(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_suppliers(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_gatherers(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_builders(PyStorageSiteEntityObject *self);
static PyObject *PyStorageSiteEntity_set_gatherers(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_set_keep(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_set_held(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_held(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_set_laid_up(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_laid_up(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_reserve(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_record_made(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_set_note(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_made_per_minute(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_chip(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_set_chip(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_surplus(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_set_draw(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_clear_draw(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_draw(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_working_stock(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_request(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_minutes_of_stock(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_request_status(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_request_tier(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_strip_line(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_output_stocked(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_priority(PyStorageSiteEntityObject *self, void *closure);
static int       PyStorageSiteEntity_set_priority(PyStorageSiteEntityObject *self, PyObject *value, void *closure);
static PyObject *PyStorageSiteEntity_set_capacity(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_storable(PyStorageSiteEntityObject *self, void *closure);
static PyObject *PyStorageSiteEntity_get_desired(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_set_desired(PyStorageSiteEntityObject *self, PyObject *args);
static PyObject *PyStorageSiteEntity_get_do_not_take_land(PyStorageSiteEntityObject *self, void *closure);
static int       PyStorageSiteEntity_set_do_not_take_land(PyStorageSiteEntityObject *self, PyObject *value, void *closure);
static PyObject *PyStorageSiteEntity_get_do_not_take_water(PyStorageSiteEntityObject *self, void *closure);
static int       PyStorageSiteEntity_set_do_not_take_water(PyStorageSiteEntityObject *self, PyObject *value, void *closure);
static PyObject *PyStorageSiteEntity_pickle(PyStorageSiteEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyStorageSiteEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyMethodDef PyStorageSiteEntity_methods[] = {

    {"__del__", 
    (PyCFunction)PyStorageSiteEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"get_curr_amount", 
    (PyCFunction)PyStorageSiteEntity_get_curr_amount, METH_VARARGS,
    "Gets the amount of the specified resource currently stored in the storage site."},

    {"set_curr_amount", 
    (PyCFunction)PyStorageSiteEntity_set_curr_amount, METH_VARARGS,
    "Sets the amount of the specified resource currently stored in the storage site."},

    {"get_capacity", 
    (PyCFunction)PyStorageSiteEntity_get_capacity, METH_VARARGS,
    "Gets the maximum amount of the specified resource that can be stored in the storage site."},

    {"get_keep", 
    (PyCFunction)PyStorageSiteEntity_get_keep, METH_VARARGS,
    "Gets the reserve of the resource the site never gives away."},

    {"loads_bound",
    (PyCFunction)PyStorageSiteEntity_loads_bound, METH_VARARGS,
    "The loads of the resource the site's carriers bring it or are out to fetch for it: what each holds of it, "
    "or a full load of it if nothing yet."},

    {"get_suppliers",
    (PyCFunction)PyStorageSiteEntity_get_suppliers, METH_VARARGS,
    "The number of units bringing goods to the site, or ordered to build it before its materials are in. "
    "Given a resource name, the number of carriers bringing that good."},

    {"get_gatherers", 
    (PyCFunction)PyStorageSiteEntity_get_gatherers, METH_VARARGS,
    "The number of gatherers whose next load goes to the site or its pool. Given a resource name, "
    "the number gathering that good."},

    {"get_builders",
    (PyCFunction)PyStorageSiteEntity_get_builders, METH_NOARGS,
    "The number of builders of the site or its pool, at any stage of raising it."},

    {"set_gatherers", 
    (PyCFunction)PyStorageSiteEntity_set_gatherers, METH_VARARGS,
    "Does nothing: the engine counts a site's gatherers itself. Kept for the scripts of older saves."},

    {"set_held",
    (PyCFunction)PyStorageSiteEntity_set_held, METH_VARARGS,
    "Sets what the site holds of a resource for a tribute, on top of its keep: carriers bring it "
    "in and other stores leave it, but the player's building sites may take it."},

    {"get_held",
    (PyCFunction)PyStorageSiteEntity_get_held, METH_VARARGS,
    "Gets what the site holds of a resource for a tribute."},

    {"set_laid_up",
    (PyCFunction)PyStorageSiteEntity_set_laid_up, METH_VARARGS,
    "Sets what the site lays up of a resource for its own district, on top of its keep and what it "
    "holds: carriers bring it in, other stores leave it unless one is running dry, and only the "
    "district's building sites may take it."},

    {"get_laid_up",
    (PyCFunction)PyStorageSiteEntity_get_laid_up, METH_VARARGS,
    "Gets what the site lays up of a resource for its own district."},

    {"set_keep", 
    (PyCFunction)PyStorageSiteEntity_set_keep, METH_VARARGS,
    "Sets the reserve of the resource the site never gives away. With the Collect chip, the site asks "
    "to be brought the resource up to it."},

    {"get_reserve", 
    (PyCFunction)PyStorageSiteEntity_get_reserve, METH_VARARGS,
    "Gets the reserve the site holds back and shows over itself: its keep, or more for what its "
    "recipes need."},

    {"record_made", 
    (PyCFunction)PyStorageSiteEntity_record_made, METH_VARARGS,
    "Records that the site made an amount of something (a good, or a unit by any name), shown "
    "over the site as a rate per minute. An optional icon path stands for it; goods default "
    "to their own."},

    {"set_note", 
    (PyCFunction)PyStorageSiteEntity_set_note, METH_VARARGS,
    "Shows a line of text, after an optional icon path, under the site's strip, in the warning "
    "colour when the third argument is true, then a second icon path and text if given. A text "
    "of None clears it."},

    {"made_per_minute", 
    (PyCFunction)PyStorageSiteEntity_made_per_minute, METH_VARARGS,
    "How many of the named thing the site, or the cluster it is in, made in the last minute."},

    {"get_chip", 
    (PyCFunction)PyStorageSiteEntity_get_chip, METH_VARARGS,
    "Gets what the site does with the resource: one of pf.CHIP_STORE, pf.CHIP_COLLECT, pf.CHIP_HOLD "
    "or pf.CHIP_OFF."},

    {"set_chip", 
    (PyCFunction)PyStorageSiteEntity_set_chip, METH_VARARGS,
    "Sets what the site does with the resource: one of pf.CHIP_STORE, pf.CHIP_COLLECT, pf.CHIP_HOLD "
    "or pf.CHIP_OFF."},

    {"get_surplus",
    (PyCFunction)PyStorageSiteEntity_get_surplus, METH_VARARGS,
    "Gets how much of the resource the site can give away."},

    {"set_draw",
    (PyCFunction)PyStorageSiteEntity_set_draw, METH_VARARGS,
    "Sets the rate per minute the site eats a resource at, or a sequence of resources eaten in one "
    "another's stead, and optionally the batch it works in and a cap on the stock, for a run with an "
    "end. The site asks for, and keeps, the stock it works from at that rate; a rate of 0 clears it."},

    {"clear_draw",
    (PyCFunction)PyStorageSiteEntity_clear_draw, METH_VARARGS,
    "Clears the draw the resource is a member of."},

    {"get_draw",
    (PyCFunction)PyStorageSiteEntity_get_draw, METH_VARARGS,
    "Gets the rate per minute the site eats the resource, or the resources in its stead, at."},

    {"get_working_stock",
    (PyCFunction)PyStorageSiteEntity_get_working_stock, METH_VARARGS,
    "Gets the stock of the resource, with those in its stead, the site works from."},

    {"get_request",
    (PyCFunction)PyStorageSiteEntity_get_request, METH_VARARGS,
    "Gets how much of the resource the site asks to be brought up to: the most of the desired amount, "
    "the keep and the held amount, and the stock it works from."},

    {"minutes_of_stock",
    (PyCFunction)PyStorageSiteEntity_minutes_of_stock, METH_VARARGS,
    "How many minutes the site's stock of the resource, with those in its stead, lasts at its draw; "
    "infinite for a resource it does not draw."},

    {"request_status", 
    (PyCFunction)PyStorageSiteEntity_request_status, METH_VARARGS,
    "Returns a tuple of why the site's request for the resource is unserved (one of pf.REQUEST_OK, "
    "pf.REQUEST_NO_SOURCE, pf.REQUEST_NO_CARRIER, pf.REQUEST_UNREACHABLE) and how many seconds it "
    "has waited."},

    {"request_tier",
    (PyCFunction)PyStorageSiteEntity_request_tier, METH_VARARGS,
    "Returns the tier the carriers rank the site's open request for the resource at ('upkeep', 'starving', "
    "'buffering' or 'topping'), or None while it asks for none."},

    {"strip_line",
    (PyCFunction)PyStorageSiteEntity_strip_line, METH_VARARGS,
    "Returns the line the strip over the site shows for the resource, saying why its request is "
    "stuck, or None when it shows none."},

    {"output_stocked",
    (PyCFunction)PyStorageSiteEntity_output_stocked, METH_VARARGS,
    "Takes a resource name and a limit. Returns whether the site has made enough of the resource for "
    "now: its district can spare the limit of it, and no request its goods could reach is going short."},

    {"get_own_capacity", 
    (PyCFunction)PyStorageSiteEntity_get_own_capacity, METH_VARARGS,
    "Gets the site's own capacity for the specified resource, as set with 'set_capacity': not that of "
    "its cluster's pool, nor its capacity while under construction."},

    {"set_capacity", 
    (PyCFunction)PyStorageSiteEntity_set_capacity, METH_VARARGS,
    "Sets the maximum amount of the specified resource that can be stored in the storage site."},

    {"get_desired", 
    (PyCFunction)PyStorageSiteEntity_get_desired, METH_VARARGS,
    "Gets the target amount of the specified resource that harvesters will aim to store there."},

    {"set_desired", 
    (PyCFunction)PyStorageSiteEntity_set_desired, METH_VARARGS,
    "Sets the target amount of the specified resource that harvesters will aim to store there."},

    {"__pickle__", 
    (PyCFunction)PyStorageSiteEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine combatable entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyStorageSiteEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.StorageSiteEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyGetSetDef PyStorageSiteEntity_getset[] = {
    {"storable",
    (getter)PyStorageSiteEntity_get_storable, NULL,
    "The list of resources that are currently able to be held at this storage site.",
    NULL},
    {"priority",
    (getter)PyStorageSiteEntity_get_priority, (setter)PyStorageSiteEntity_set_priority,
    "How much the site's requests count against others': one of pf.PRIORITY_LOW, pf.PRIORITY_NORMAL, "
    "pf.PRIORITY_URGENT or pf.PRIORITY_UPKEEP.",
    NULL},
    {"do_not_take_land",
    (getter)PyStorageSiteEntity_get_do_not_take_land, (setter)PyStorageSiteEntity_set_do_not_take_land,
    "Boolean specifying whether land-based units are forbidden from taking resources from this site.",
    NULL},
    {"do_not_take_water",
    (getter)PyStorageSiteEntity_get_do_not_take_water, (setter)PyStorageSiteEntity_set_do_not_take_water,
    "Boolean specifying whether water-based units are forbidden from taking resources from this site.",
    NULL},
    {NULL}  /* Sentinel */
};

static PyTypeObject PyStorageSiteEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.StorageSiteEntity",
    .tp_basicsize = sizeof(PyStorageSiteEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine storage site entity. This is a subclass of pf.Entity. This kind of "
                    "entity is able to hold resources that can be dropped off by pf.HarvesterEntity types.",
    .tp_methods   = PyStorageSiteEntity_methods,
    .tp_base      = &PyEntity_type,
    .tp_getset    = PyStorageSiteEntity_getset,
};

/*****************************************************************************/
/* pf.MovableEntity                                                          */
/*****************************************************************************/

typedef struct {
    PyEntityObject super; 
}PyMovableEntityObject;

static PyObject *PyMovableEntity_move(PyMovableEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyMovableEntity_walk_idle(PyMovableEntityObject *self, PyObject *args);
static PyObject *PyMovableEntity_wander(PyMovableEntityObject *self, PyObject *args);
static PyObject *PyMovableEntity_stop_wander(PyMovableEntityObject *self);
static PyObject *PyMovableEntity_wander_flee(PyMovableEntityObject *self, PyObject *args);
static PyObject *PyMovableEntity_get_wandering(PyMovableEntityObject *self, void *closure);
static PyObject *PyMovableEntity_del(PyMovableEntityObject *self);
static PyObject *PyMovableEntity_pickle(PyMovableEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyMovableEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyObject *PyMovableEntity_get_speed(PyMovableEntityObject *self, void *closure);
static int       PyMovableEntity_set_speed(PyMovableEntityObject *self, PyObject *value, void *closure);
static PyObject *PyMovableEntity_get_preferred_formation(PyMovableEntityObject *self, 
                                                         void *closure);
static int       PyMovableEntity_set_preferred_formation(PyMovableEntityObject *self, 
                                                         PyObject *value, void *closure);
static PyObject *PyMovableEntity_get_effective_speed(PyMovableEntityObject *self, void *closure);

static PyGetSetDef PyMovableEntity_getset[] = {
    {"wandering",
    (getter)PyMovableEntity_get_wandering, NULL,
    "Whether the entity roams about an anchor point by itself.",
    NULL},
    {"speed",
    (getter)PyMovableEntity_get_speed, (setter)PyMovableEntity_set_speed,
    "Entity's base movement speed (in OpenGL coordinates per second).",
    NULL},
    {"effective_speed",
    (getter)PyMovableEntity_get_effective_speed, NULL,
    "The speed the entity actually moves at: the base speed plus every live speed modifier.",
    NULL},
    {"preferred_formation",
    (getter)PyMovableEntity_get_preferred_formation, 
    (setter)PyMovableEntity_set_preferred_formation,
    "The preferred formation type for the entity (the formation to move in for the next move order).",
    NULL},
    {NULL}  /* Sentinel */
};

static PyMethodDef PyMovableEntity_methods[] = {
    {"wander",
    (PyCFunction)PyMovableEntity_wander, METH_VARARGS,
    "Roams the entity about an (x, z) anchor within a radius: a few short walks with pauses, then a long "
    "rest, and so on. It goes by its current speed. Returns whether it started."},

    {"stop_wander",
    (PyCFunction)PyMovableEntity_stop_wander, METH_NOARGS,
    "Ends the entity's wandering; if it was walking, it stops where it is."},

    {"wander_flee",
    (PyCFunction)PyMovableEntity_wander_flee, METH_VARARGS,
    "Sends a wandering entity away from an (x, z) threat for a number of seconds at a speed. It then "
    "settles and makes its way back. Returns whether it could flee."},


    {"move", 
    (PyCFunction)PyMovableEntity_move, METH_VARARGS | METH_KEYWORDS,
    "Issues a 'move' order to the entity at the XZ position specified by the argument; with "
    "'player' set, as the player's order. 'within' is how near the position it is to come, "
    "where the usual distance, by the unit's size, is too far."},

    {"walk_idle", 
    (PyCFunction)PyMovableEntity_walk_idle, METH_VARARGS,
    "Sends an idle unit to the XZ position to wait for work there, still counted idle on the "
    "way and free to be given work. Returns False for a unit that is not idle."},

    {"__del__", 
    (PyCFunction)PyMovableEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__", 
    (PyCFunction)PyMovableEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine combatable entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyMovableEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.MovableEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyTypeObject PyMovableEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.MovableEntity",
    .tp_basicsize = sizeof(PyMovableEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine movable entity. This is a subclass of pf.Entity. This kind of "
                    "entity is able to receive move orders and travel around the map.",
    .tp_methods   = PyMovableEntity_methods,
    .tp_getset    = PyMovableEntity_getset,
    .tp_base      = &PyEntity_type,
};

/*****************************************************************************/
/* pf.WaterEntity                                                            */
/*****************************************************************************/

typedef struct {
    PyEntityObject super; 
}PyWaterEntityObject;

static PyObject *PyWaterEntity_del(PyWaterEntityObject *self);
static PyObject *PyWaterEntity_pickle(PyWaterEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyWaterEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyMethodDef PyWaterEntity_methods[] = {

    {"__del__", 
    (PyCFunction)PyWaterEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__", 
    (PyCFunction)PyWaterEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine combatable entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyWaterEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.WaterEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyTypeObject PyWaterEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.WaterEntity",
    .tp_basicsize = sizeof(PyWaterEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine water-based entity. This is a subclass of pf.Entity. "
                    "This kind of entity ignores ground and water obstacles.",
    .tp_methods   = PyWaterEntity_methods,
    .tp_getset    = NULL,
    .tp_base      = &PyEntity_type,
};

/*****************************************************************************/
/* pf.AirEntity                                                              */
/*****************************************************************************/

typedef struct {
    PyEntityObject super; 
}PyAirEntityObject;

static PyObject *PyAirEntity_del(PyAirEntityObject *self);
static PyObject *PyAirEntity_pickle(PyAirEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyAirEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyMethodDef PyAirEntity_methods[] = {

    {"__del__", 
    (PyCFunction)PyAirEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__", 
    (PyCFunction)PyAirEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine combatable entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyAirEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.AirEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyTypeObject PyAirEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.AirEntity",
    .tp_basicsize = sizeof(PyAirEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine air-based (flying) entity. This is a subclass of pf.Entity. "
                    "This kind of entity .",
    .tp_methods   = PyAirEntity_methods,
    .tp_getset    = NULL,
    .tp_base      = &PyEntity_type,
};

/*****************************************************************************/
/* pf.GarrisonEntity                                                         */
/*****************************************************************************/

typedef struct {
    PyEntityObject super; 
}PyGarrisonEntityObject;

static PyObject *PyGarrisonEntity_garrison(PyGarrisonEntityObject *self, PyObject *args);
static PyObject *PyGarrisonEntity_enter_as_ingredient(PyGarrisonEntityObject *self, PyObject *args);
static PyObject *PyGarrisonEntity_get_is_ingredient(PyGarrisonEntityObject *self, void *closure);
static PyObject *PyGarrisonEntity_del(PyGarrisonEntityObject *self);
static PyObject *PyGarrisonEntity_pickle(PyGarrisonEntityObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyGarrisonEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyObject *PyGarrisonEntity_get_garrison_capacity(PyGarrisonEntityObject *self, 
                                                        void *closure);
static int       PyGarrisonEntity_set_garrison_capacity(PyGarrisonEntityObject *self, 
                                                        PyObject *value, void *closure);

static PyGetSetDef PyGarrisonEntity_getset[] = {
    {"is_ingredient",
    (getter)PyGarrisonEntity_get_is_ingredient, NULL,
    "Whether the entity is held, or on its way to be held, by a building as an ingredient.",
    NULL},
    {"garrison_capacity",
    (getter)PyGarrisonEntity_get_garrison_capacity, (setter)PyGarrisonEntity_set_garrison_capacity,
    "The capacity of the garrisonable entity that is used up when this entity is garrisoned.",
    NULL},
    {NULL}  /* Sentinel */
};

static PyMethodDef PyGarrisonEntity_methods[] = {

    {"garrison", 
    (PyCFunction)PyGarrisonEntity_garrison, METH_VARARGS,
    "Issues a 'garrison' order to the entity to try and enter the garrisonable entity specified "
    "by the argument."},

    {"enter_as_ingredient", 
    (PyCFunction)PyGarrisonEntity_enter_as_ingredient, METH_VARARGS,
    "Orders the entity into the garrisonable building given by the argument, to be held there as "
    "an ingredient of what it makes rather than as a defender. Returns False if it cannot."},

    {"__del__", 
    (PyCFunction)PyGarrisonEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__", 
    (PyCFunction)PyGarrisonEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine combatable entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyGarrisonEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.GarrisonEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyTypeObject PyGarrisonEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.GarrisonEntity",
    .tp_basicsize = sizeof(PyGarrisonEntityObject), 
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine entity that is able to be garrisoned inside buildings or "
                    "transport units. This is a subclass of pf.Entity.",
    .tp_methods   = PyGarrisonEntity_methods,
    .tp_getset    = PyGarrisonEntity_getset,
    .tp_base      = &PyEntity_type,
};

/*****************************************************************************/
/* pf.GarrisonableEntity                                                     */
/*****************************************************************************/

typedef struct {
    PyEntityObject super; 
}PyGarrisonableEntityObject;

static PyObject *PyGarrisonableEntity_del(PyGarrisonableEntityObject *self);
static PyObject *PyGarrisonableEntity_ingredients(PyGarrisonableEntityObject *self);
static PyObject *PyGarrisonableEntity_eject_ingredient(PyGarrisonableEntityObject *self, PyObject *args);
static PyObject *PyGarrisonableEntity_set_wants_ingredient(PyGarrisonableEntityObject *self, PyObject *args);
static PyObject *PyGarrisonableEntity_pickle(PyGarrisonableEntityObject *self, PyObject *args, 
                                             PyObject *kwargs);
static PyObject *PyGarrisonableEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyObject *PyGarrisonableEntity_get_capacity(PyGarrisonableEntityObject *self, 
                                                   void *closure);
static int       PyGarrisonableEntity_set_capacity(PyGarrisonableEntityObject *self, 
                                               PyObject *value, void *closure);
static PyObject *PyGarrisonableEntity_get_current(PyGarrisonableEntityObject *self, 
                                                  void *closure);

static PyGetSetDef PyGarrisonableEntity_getset[] = {
    {"garrisonable_capacity",
    (getter)PyGarrisonableEntity_get_capacity, 
    (setter)PyGarrisonableEntity_set_capacity,
    "The capacity of for the total garrisoned population.",
    NULL},
    {"garrisonable_current",
    (getter)PyGarrisonableEntity_get_current, 
    NULL,
    "The total of the currently garrisoned population.",
    NULL},
    {NULL}  /* Sentinel */
};

static PyMethodDef PyGarrisonableEntity_methods[] = {

    {"ingredients", 
    (PyCFunction)PyGarrisonableEntity_ingredients, METH_NOARGS,
    "Returns a list of the entities held inside as ingredients."},

    {"set_wants_ingredient",
    (PyCFunction)PyGarrisonableEntity_set_wants_ingredient, METH_VARARGS,
    "Sets whether a unit the player sends to the building goes in as its ingredient."},

    {"eject_ingredient", 
    (PyCFunction)PyGarrisonableEntity_eject_ingredient, METH_VARARGS,
    "Lets the given ingredient entity out of the building. Returns False if it is not held here "
    "or cannot be placed outside."},

    {"__del__", 
    (PyCFunction)PyGarrisonableEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__", 
    (PyCFunction)PyGarrisonableEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine combatable entity to a string."},

    {"__unpickle__", 
    (PyCFunction)PyGarrisonableEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.GarrisonableEntity instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyTypeObject PyGarrisonableEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.GarrisonableEntity",
    .tp_basicsize = sizeof(PyGarrisonableEntityObject),
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine entity that is able to hold a garrison of units. "
                    "This is a subclass of pf.Entity.",
    .tp_methods   = PyGarrisonableEntity_methods,
    .tp_getset    = PyGarrisonableEntity_getset,
    .tp_base      = &PyEntity_type,
};

/*****************************************************************************/
/* pf.PopulationContributorEntity                                            */
/*****************************************************************************/

typedef struct {
    PyEntityObject super;
}PyPopulationContributorEntityObject;

static PyObject *PyPopulationContributorEntity_del(PyPopulationContributorEntityObject *self);
static PyObject *PyPopulationContributorEntity_pickle(PyPopulationContributorEntityObject *self,
                                                      PyObject *args, PyObject *kwargs);
static PyObject *PyPopulationContributorEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyMethodDef PyPopulationContributorEntity_methods[] = {

    {"__del__",
    (PyCFunction)PyPopulationContributorEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__",
    (PyCFunction)PyPopulationContributorEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine population contributor entity to a string."},

    {"__unpickle__",
    (PyCFunction)PyPopulationContributorEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.PopulationContributorEntity instance from a string earlier returned from a __pickle__ method. "
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyTypeObject PyPopulationContributorEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.PopulationContributorEntity",
    .tp_basicsize = sizeof(PyPopulationContributorEntityObject),
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine entity that counts towards its faction's population total. "
                    "This is a subclass of pf.Entity.",
    .tp_methods   = PyPopulationContributorEntity_methods,
    .tp_base      = &PyEntity_type,
};

/*****************************************************************************/
/* pf.PopulationLimitContributorEntity                                       */
/*****************************************************************************/

typedef struct {
    PyEntityObject super;
}PyPopulationLimitContributorEntityObject;

static int       PyPopulationLimitContributorEntity_init(PyPopulationLimitContributorEntityObject *self,
                                                         PyObject *args, PyObject *kwds);
static PyObject *PyPopulationLimitContributorEntity_del(PyPopulationLimitContributorEntityObject *self);
static PyObject *PyPopulationLimitContributorEntity_pickle(PyPopulationLimitContributorEntityObject *self,
                                                           PyObject *args, PyObject *kwargs);
static PyObject *PyPopulationLimitContributorEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyObject *PyPopulationLimitContributorEntity_get_limit(
    PyPopulationLimitContributorEntityObject *self, void *closure);
static int       PyPopulationLimitContributorEntity_set_limit(
    PyPopulationLimitContributorEntityObject *self, PyObject *value, void *closure);

static PyGetSetDef PyPopulationLimitContributorEntity_getset[] = {
    {"population_limit",
    (getter)PyPopulationLimitContributorEntity_get_limit,
    (setter)PyPopulationLimitContributorEntity_set_limit,
    "The amount this entity contributes to its faction's population limit once it is completed.",
    NULL},
    {NULL}  /* Sentinel */
};

static PyMethodDef PyPopulationLimitContributorEntity_methods[] = {

    {"__del__",
    (PyCFunction)PyPopulationLimitContributorEntity_del, METH_NOARGS,
    "Calls the next __del__ in the MRO if there is one, otherwise do nothing."},

    {"__pickle__",
    (PyCFunction)PyPopulationLimitContributorEntity_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine population limit contributor entity to a string."},

    {"__unpickle__",
    (PyCFunction)PyPopulationLimitContributorEntity_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.PopulationLimitContributorEntity instance from a string earlier returned from a __pickle__ method. "
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyTypeObject PyPopulationLimitContributorEntity_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "pf.PopulationLimitContributorEntity",
    .tp_basicsize = sizeof(PyPopulationLimitContributorEntityObject),
    .tp_flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VERSION_TAG | Py_TPFLAGS_BASETYPE,
    .tp_doc       = "Permafrost Engine entity that raises its faction's population limit by a fixed "
                    "amount once it has been completed. Requires a 'population_limit' keyword argument "
                    "to __init__. This is a subclass of pf.Entity.",
    .tp_methods   = PyPopulationLimitContributorEntity_methods,
    .tp_getset    = PyPopulationLimitContributorEntity_getset,
    .tp_base      = &PyEntity_type,
    .tp_init      = (initproc)PyPopulationLimitContributorEntity_init,
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static khash_t(PyObject) *s_uid_pyobj_table;
static khash_t(sinfo)    *s_script_info;
static PyObject          *s_loaded;
/* The names of duty kinds and givers, interned the first time they are read */
static PyObject          *s_duty_kind_names[DUTY_INGREDIENT + 1];
static PyObject          *s_duty_by_names[DUTY_BY_AUTO + 1];

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static PyObject *vec3_tuple(vec3_t v)
{
    PyObject *ret = PyTuple_New(3);
    if(!ret)
        return NULL;

    for(int i = 0; i < 3; i++) {
        PyObject *coord = PyFloat_FromDouble(v.raw[i]);
        if(!coord) {
            Py_DECREF(ret);
            return NULL;
        }
        PyTuple_SET_ITEM(ret, i, coord);
    }
    return ret;
}

/* A new reference to the name of value 'idx', kept interned in 'slots' once asked for */
static PyObject *interned_name(PyObject **slots, size_t nslots, int idx, const char *name)
{
    if(idx < 0 || idx >= nslots)
        return PyUnicode_FromString(name);
    if(!slots[idx])
        slots[idx] = PyUnicode_InternFromString(name);
    Py_XINCREF(slots[idx]);
    return slots[idx];
}

static bool s_has_super_method(const char *method_name, PyObject *type, PyObject *self)
{
    bool ret = false;

    PyObject *super_obj = PyObject_CallFunction((PyObject*)&PySuper_Type, "(OO)", type, self);
    if(!super_obj) {
        assert(PyErr_Occurred());
        goto fail_call_super;
    }

    ret = PyObject_HasAttrString(super_obj, method_name);
    Py_DECREF(super_obj);

fail_call_super:
    return ret;
}

static PyObject *s_call_super_method(const char *method_name, PyObject *type, 
                                     PyObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *ret = NULL;

    PyObject *super_obj = PyObject_CallFunction((PyObject*)&PySuper_Type, "(OO)", type, self);
    if(!super_obj) {
        assert(PyErr_Occurred());
        goto fail_call_super;
    }

    PyObject *method = PyObject_GetAttrString(super_obj, method_name);
    if(!method) {
        PyErr_SetString(PyExc_RuntimeError, "Failed to get super method."); 
        goto fail_get_method;
    }

    ret = PyObject_Call(method, args, kwds); 
    Py_DECREF(method);

fail_get_method:
    Py_DECREF(super_obj);
fail_call_super:
    return ret;
}

/* A script's class can stand between two engine types in the order of methods,
 * so what the next one hands back is checked before it is read.
 */
static PyObject *s_call_super_pickle(PyObject *type, PyObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *ret = s_call_super_method("__pickle__", type, self, args, kwds);
    if(ret && !PyBytes_Check(ret)) {
        PyErr_SetString(PyExc_TypeError, "__pickle__ must return bytes.");
        Py_CLEAR(ret);
    }
    return ret;
}

static PyObject *s_call_super_unpickle(PyObject *type, PyObject *cls, PyObject *args, PyObject *kwds)
{
    if(PyTuple_GET_SIZE(args) < 1 || !PyBytes_Check(PyTuple_GET_ITEM(args, 0))) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a single string.");
        return NULL;
    }
    PyObject *ret = s_call_super_method("__unpickle__", type, cls, args, kwds);
    if(ret && !(PyTuple_Check(ret) && PyTuple_GET_SIZE(ret) == 2 
    && PyObject_TypeCheck(PyTuple_GET_ITEM(ret, 0), (PyTypeObject*)type))) {
        PyErr_SetString(PyExc_TypeError, "__unpickle__ must return an instance and a length.");
        Py_CLEAR(ret);
    }
    return ret;
}

static PyObject *s_super_del(PyObject *self, PyTypeObject *type)
{
    if(!s_has_super_method("__del__", (PyObject*)type, self))
        Py_RETURN_NONE;

    PyObject *args = PyTuple_New(0);
    PyObject *ret = s_call_super_method("__del__", (PyObject*)type, self, args, NULL);
    Py_DECREF(args);
    return ret;
}

static PyObject *PyEntity_del(PyEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyEntity_type);
}

static int class_formation_priority(PyTypeObject *type)
{
    PyObject *attr = PyObject_GetAttrString((PyObject*)type, "formation_priority");
    if(!attr) {
        PyErr_Clear();
        return 0;
    }
    int ret = S_IsInt(attr) ? PyLong_AsLong(attr) : 0;
    Py_DECREF(attr);
    return ret;
}

/* A hash of the class's module and name, the same in every run where its address is not */
static uint64_t class_type_id(PyTypeObject *type)
{
    const char *name = strrchr(type->tp_name, '.');
    name = name ? name + 1 : type->tp_name;

    uint64_t ret = H64_SEED;
    PyObject *module = PyObject_GetAttrString((PyObject*)type, "__module__");
    if(!module) {
        PyErr_Clear();
    }else if(S_IsStr(module)) {
        ret = h64_mix_str(ret, PyUnicode_AsUTF8(module));
    }
    Py_XDECREF(module);

    ret = h64_mix(ret, '.');
    ret = h64_final(h64_mix_str(ret, name));
    /* Zero stands for an entity with no script class */
    return ret ? ret : 1;
}

static PyObject *pyentity_new(PyTypeObject *type, PyObject *args, PyObject *kwds);

static PyObject *PyEntity_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    if(!PYPROF_ON())
        return pyentity_new(type, args, kwds);
    PyProf_PseudoEnter("pf.Entity.__new__");
    PyObject *ret = pyentity_new(type, args, kwds);
    PyProf_PseudoExit();
    return ret;
}

static PyObject *pyentity_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    PyEntityObject *self;
    const char *dirpath, *filename, *name;

    if(S_View_RequireWorld() < 0)
        return NULL;

    /* First, extract the first 3 args to handle the cases where subclasses get 
     * intialized with more arguments */
    PyObject *first_args = PyTuple_GetSlice(args, 0, 3);
    if(!first_args) {
        return NULL;
    }

    if(!PyArg_ParseTuple(first_args, "sss", &dirpath, &filename, &name)) {
        PyErr_SetString(PyExc_TypeError, "First 3 arguments must be strings.");
        return NULL;
    }
    Py_DECREF(first_args);

    PyObject *uidobj = NULL;
    uint32_t uid;

    if(kwds) {
        uidobj = PyDict_GetItemString(kwds, "__uid__");
    }
    if(uidobj && S_IsInt(uidobj)) {
        uid = PyLong_AsLong(uidobj);
    }else {
        uid = Entity_NewUID();
    }

    uint32_t flags;
    bool success = AL_EntityFromPFObj(dirpath, filename, name, uid, &flags);
    if(!success) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to load specified pf.Entity PFOBJ model.");
        return NULL;
    }

    self = (PyEntityObject*)type->tp_alloc(type, 0);
    if(!self) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to allocate new pf.Entity.");
        AL_EntityFree(uid); 
        return NULL;
    }else{
        self->ent = uid; 
    }

    uint32_t extra_flags = 0;
    bool collision = true;
    if(kwds) {
        PyObject *flags = PyDict_GetItemString(kwds, "__extra_flags__");
        if(flags && S_IsInt(flags)) {
            extra_flags = PyLong_AsLong(flags);
            collision = !!(extra_flags & ENTITY_FLAG_COLLISION);
        }
    }

    if(kwds) {
        PyObject *nc = PyDict_GetItemString(kwds, "__no_collision__");
        if(nc && PyBool_Check(nc) && PyObject_IsTrue(nc))
            collision = false;
    }

    bool zombie = (extra_flags & ENTITY_FLAG_ZOMBIE);

    if(!zombie && PyType_IsSubtype(type, &PyCombatableEntity_type))
        extra_flags |= ENTITY_FLAG_COMBATABLE;

    if(!zombie && PyType_IsSubtype(type, &PyBuildableEntity_type))
        extra_flags |= ENTITY_FLAG_BUILDING;

    if(!zombie && PyType_IsSubtype(type, &PyBuilderEntity_type))
        extra_flags |= ENTITY_FLAG_BUILDER;

    if(!zombie && PyType_IsSubtype(type, &PyResourceEntity_type))
        extra_flags |= ENTITY_FLAG_RESOURCE;

    if(!zombie && PyType_IsSubtype(type, &PyHarvesterEntity_type))
        extra_flags |= ENTITY_FLAG_HARVESTER;

    if(!zombie && PyType_IsSubtype(type, &PyStorageSiteEntity_type))
        extra_flags |= ENTITY_FLAG_STORAGE_SITE;

    if(!zombie && PyType_IsSubtype(type, &PyMovableEntity_type))
        extra_flags |= ENTITY_FLAG_MOVABLE;

    if(!zombie && PyType_IsSubtype(type, &PyWaterEntity_type))
        extra_flags |= ENTITY_FLAG_WATER;

    if(!zombie && PyType_IsSubtype(type, &PyAirEntity_type))
        extra_flags |= ENTITY_FLAG_AIR;

    if(!zombie && PyType_IsSubtype(type, &PyGarrisonEntity_type))
        extra_flags |= ENTITY_FLAG_GARRISON;

    if(!zombie && PyType_IsSubtype(type, &PyGarrisonableEntity_type))
        extra_flags |= ENTITY_FLAG_GARRISONABLE;

    if(!zombie && PyType_IsSubtype(type, &PyPopulationContributorEntity_type))
        extra_flags |= ENTITY_FLAG_POPULATION;

    if(!zombie && PyType_IsSubtype(type, &PyPopulationLimitContributorEntity_type))
        extra_flags |= ENTITY_FLAG_POPULATION_LIMIT;

    if(collision)
        extra_flags |= ENTITY_FLAG_COLLISION;

    vec3_t pos = (vec3_t){0.0f, 0.0f, 0.0f};
    if(kwds) {
        PyObject *posobj = PyDict_GetItemString(kwds, "pos");
        if(posobj) {
            if(!PyTuple_Check(posobj) || !PyArg_ParseTuple(posobj, "fff", &pos.x, &pos.y, &pos.z)) {
                PyErr_SetString(PyExc_TypeError, "'pos' keyword argument must be a tuple of 3 floats.");
                return NULL; 
            }
        }
    }

    flags |= extra_flags;
    G_AddEntity(self->ent, flags, pos);

    int ret;
    khiter_t k = kh_put(PyObject, s_uid_pyobj_table, uid, &ret);
    assert(ret != -1 && ret != 0);
    kh_value(s_uid_pyobj_table, k) = (PyObject*)self;

    k = kh_put(sinfo, s_script_info, uid, &ret);
    if(ret != -1) {
        kh_value(s_script_info, k) = (struct script_info){
            .type_id = class_type_id(type),
            .formation_priority = class_formation_priority(type)
        };
    }

    return (PyObject*)self;
}

static void PyEntity_dealloc(PyEntityObject *self)
{
    khiter_t k = kh_get(PyObject, s_uid_pyobj_table, self->ent);
    assert(k != kh_end(s_uid_pyobj_table));
    kh_del(PyObject, s_uid_pyobj_table, k);

    /* The main thread reads the script info and the world: a view task's
     * release waits for the next world window */
    if(S_View_Active()) {
        S_View_DeferRemove(self->ent);
    }else{
        S_Entity_ReleaseUID(self->ent);
    }
    Py_TYPE(self)->tp_free((PyObject*)self);
}

static PyObject *PyEntity_get_uid(PyEntityObject *self, void *closure)
{
    return PyLong_FromLong(self->ent);
}

/* By its UID, so that a set or a dict of entities is gone through in the same
 * order in every run
 */
static long PyEntity_hash(PyEntityObject *self)
{
    /* -1 tells of an error */
    long ret = (long)self->ent;
    return (ret == -1) ? -2 : ret;
}

/* Entities are ordered by their UIDs, and equal only to themselves */
static PyObject *PyEntity_richcompare(PyObject *a, PyObject *b, int op)
{
    if(op == Py_EQ || op == Py_NE
    || !PyObject_TypeCheck(a, &PyEntity_type) || !PyObject_TypeCheck(b, &PyEntity_type)) {
        Py_INCREF(Py_NotImplemented);
        return Py_NotImplemented;
    }
    uint32_t ua = ((PyEntityObject*)a)->ent;
    uint32_t ub = ((PyEntityObject*)b)->ent;
    bool ret;
    switch(op) {
    case Py_LT: ret = (ua < ub);  break;
    case Py_LE: ret = (ua <= ub); break;
    case Py_GT: ret = (ua > ub);  break;
    default:    ret = (ua >= ub); break;
    }
    return PyBool_FromLong(ret);
}

static PyObject *PyEntity_get_name(PyEntityObject *self, void *closure)
{
    const struct entity *ent = AL_EntityGet(self->ent);
    assert(ent);
    return Py_BuildValue("s", ent->name);
}

static PyObject *PyEntity_get_zombie(PyEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    uint32_t flags = view ? G_ScriptView_Flags(view, self->ent) : G_FlagsGet(self->ent);
    if(flags & ENTITY_FLAG_ZOMBIE) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static PyObject *PyEntity_get_duty(PyEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    if(view && !(G_ScriptView_Flags(view, self->ent) & ENTITY_FLAG_HARVESTER)) {
        if(S_View_RequireWorld() < 0)
            return NULL;
        view = NULL;
    }
    struct duty d;
    if(!(view ? G_ScriptView_Duty(view, self->ent, &d) : G_Duty_Get(self->ent, &d)))
        Py_RETURN_NONE;
    PyObject *target = (d.target != NULL_UID) ? S_Entity_ObjForUID(d.target) : NULL;
    if(!target)
        target = Py_None;

    PyObject *ret = PyTuple_New(5);
    if(!ret)
        return NULL;
    Py_INCREF(target);
    PyTuple_SET_ITEM(ret, 0, interned_name(s_duty_kind_names, ARR_SIZE(s_duty_kind_names),
        d.kind, G_Duty_KindName(d.kind)));
    PyTuple_SET_ITEM(ret, 1, target);
    PyTuple_SET_ITEM(ret, 2, S_FromCStr(d.good));
    PyTuple_SET_ITEM(ret, 3, interned_name(s_duty_by_names, ARR_SIZE(s_duty_by_names),
        d.by, G_Duty_ByName(d.by)));
    PyTuple_SET_ITEM(ret, 4, PyBool_FromLong(d.waiting));
    if(!PyTuple_GET_ITEM(ret, 0) || !PyTuple_GET_ITEM(ret, 2) || !PyTuple_GET_ITEM(ret, 3)) {
        Py_DECREF(ret);
        return NULL;
    }
    return ret;
}

static PyObject *PyEntity_get_duty_age(PyEntityObject *self, void *closure)
{
    return PyFloat_FromDouble(G_Duty_AgeTicks(self->ent) / 20.0f);
}

static PyObject *PyEntity_get_height(PyEntityObject *self, void *closure)
{
    struct obb obb;
    Entity_CurrentOBB(self->ent, &obb, true);
    float height = obb.half_lengths[1] * 2.0f;
    return PyFloat_FromDouble(height);
}

static int PyEntity_set_name(PyEntityObject *self, PyObject *value, void *closure)
{
    if(!PyObject_IsInstance(value, (PyObject*)&PyUnicode_Type)){
        PyErr_SetString(PyExc_TypeError, "Argument must be a string.");
        return -1;
    }

    const char *s = pf_strdup(PyUnicode_AsUTF8(value));
    if(!s) {
        PyErr_NoMemory();
        return -1;
    }

    struct entity *ent = AL_EntityGet(self->ent);
    assert(ent);

    PF_FREE(ent->name);
    ent->name = s;

    return 0;
}

static PyObject *PyEntity_get_pos(PyEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    vec3_t pos = view ? G_ScriptView_Pos(view, self->ent) : G_Pos_Get(self->ent);
    return vec3_tuple(pos);
}

static int PyEntity_set_pos(PyEntityObject *self, PyObject *value, void *closure)
{
    if(!PyTuple_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple.");
        return -1;
    }
    
    vec3_t newpos;
    if(!PyArg_ParseTuple(value, "fff", 
        &newpos.raw[0], &newpos.raw[1], &newpos.raw[2])) {
        return -1;
    }

    G_Pos_Set(self->ent, newpos);
    return 0;
}

static PyObject *PyEntity_get_scale(PyEntityObject *self, void *closure)
{
    vec3_t scale = Entity_GetScale(self->ent);
    return Py_BuildValue("(f,f,f)", scale.x, scale.y, scale.z);
}

static int PyEntity_set_scale(PyEntityObject *self, PyObject *value, void *closure)
{
    if(!PyTuple_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple.");
        return -1;
    }

    vec3_t scale;
    if(!PyArg_ParseTuple(value, "fff", &scale.x, &scale.y, &scale.z))
        return -1;

    Entity_SetScale(self->ent, scale);
    return 0;
}

static PyObject *PyEntity_get_rotation(PyEntityObject *self, void *closure)
{
    quat_t rot = Entity_GetRot(self->ent);
    return Py_BuildValue("(f,f,f,f)", rot.x, rot.y, rot.z, rot.w);
}

static int PyEntity_set_rotation(PyEntityObject *self, PyObject *value, void *closure)
{
    if(!PyTuple_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple.");
        return -1;
    }
   
    quat_t rot;
    if(!PyArg_ParseTuple(value, "ffff", &rot.x, &rot.y, &rot.z, &rot.w))
        return -1;

    Entity_SetRot(self->ent, rot);
    return 0;
}

static PyObject *PyEntity_get_selectable(PyEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->ent) & ENTITY_FLAG_SELECTABLE)
        Py_RETURN_TRUE;
    else
        Py_RETURN_FALSE;
}

static PyObject *PyEntity_get_idle(PyEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    if(view && !(G_ScriptView_Flags(view, self->ent) & ENTITY_FLAG_HARVESTER)) {
        if(S_View_RequireWorld() < 0)
            return NULL;
        view = NULL;
    }
    if(view ? G_ScriptView_Idle(view, self->ent) : G_Automation_IsIdle(self->ent))
        Py_RETURN_TRUE;
    else
        Py_RETURN_FALSE;
}

static int PyEntity_set_selectable(PyEntityObject *self, PyObject *value, void *closure)
{
    int result = PyObject_IsTrue(value);

    if(-1 == result) {
        PyErr_SetString(PyExc_TypeError, "Argument must evaluate to True or False.");
        return -1;
    }else if(1 == result) {
        G_FlagsSet(self->ent, G_FlagsGet(self->ent) | ENTITY_FLAG_SELECTABLE);
    }else {
        G_FlagsSet(self->ent, G_FlagsGet(self->ent) & ~ENTITY_FLAG_SELECTABLE);
    }

    return 0;
}

static PyObject *PyEntity_get_selection_radius(PyEntityObject *self, void *closure)
{
    return Py_BuildValue("f", G_GetSelectionRadius(self->ent));
}

static int PyEntity_set_selection_radius(PyEntityObject *self, PyObject *value, void *closure)
{
    if(!PyFloat_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a float.");
        return -1;
    }

    G_SetSelectionRadius(self->ent, PyFloat_AsDouble(value));
    return 0;
}

static PyObject *PyEntity_get_pfobj_path(PyEntityObject *self, void *closure)
{
    struct entity *ent = AL_EntityGet(self->ent);
    assert(ent);

    STALLOC(char, buff, strlen(ent->basedir) + strlen(ent->filename) + 2);
    strcpy(buff, ent->basedir);
    strcat(buff, "/");
    strcat(buff, ent->filename);
    PyObject *ret = PyUnicode_FromString(buff);
    STFREE(buff);

    return ret;
}

/* Points near or behind the camera plane project to huge or non-finite
 * coordinates; keep them far off-screen but within script arithmetic range.
 */
static int screen_coord(float v)
{
    const float limit = 1 << 20;
    if(!isfinite(v))
        return -limit;
    return (int)fmaxf(-limit, fminf(limit, v));
}

static PyObject *PyEntity_get_top_screen_pos(PyEntityObject *self, void *closure)
{
    int width, height;
    Engine_WinDrawableSize(&width, &height);
    vec2_t coord = Entity_TopScreenPos(self->ent, width, height);
    return Py_BuildValue("ii", screen_coord(coord.x), screen_coord(coord.y));
}

static PyObject *PyEntity_get_faction_id(PyEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    return Py_BuildValue("i", view ? G_ScriptView_FactionID(view, self->ent) : G_GetFactionID(self->ent));
}

static int PyEntity_set_faction_id(PyEntityObject *self, PyObject *value, void *closure)
{
    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "faction_id attribute must be an integer.");
        return -1;
    }

    int faction_id = PyLong_AsLong(value);
    uint16_t factions = G_GetFactions(NULL, NULL, NULL);
    if(faction_id < 0 || faction_id >= MAX_FACTIONS || !(factions & (0x1 << faction_id))) {
        PyErr_SetString(PyExc_TypeError, "Invalid faction ID.");
        return -1;
    }

    G_SetFactionID(self->ent, faction_id);
    return 0;
}

static PyObject *PyEntity_get_vision_range(PyEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    return Py_BuildValue("f", G_GetVisionRange(self->ent));
}

static int PyEntity_set_vision_range(PyEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return -1;
    }

    if(!PyFloat_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "vision_range attribute must be an float.");
        return -1;
    }

    G_SetVisionRange(self->ent, PyFloat_AS_DOUBLE(value));
    return 0;
}

static PyObject *PyEntity_get_tags(PyEntityObject *self, void *closure)
{
    const char *tags[MAX_TAGS];
    size_t ntags = Entity_TagsForEnt(self->ent, ARR_SIZE(tags), tags);

    PyObject *ret = PyTuple_New(ntags);
    if(!ret)
        return NULL;

    for(int i = 0; i < ntags; i++) {
        PyObject *str = PyUnicode_FromString(tags[i]);
        if(!str) {
            Py_DECREF(ret);
            return NULL;
        }
        PyTuple_SET_ITEM(ret, i, str);
    }

    return ret;
}

static PyObject *PyEntity_get_bounds(PyEntityObject *self, void *closure)
{
    struct obb obb;
    Entity_CurrentOBB(self->ent, &obb, true);
    return Py_BuildValue("(fff)", 
        obb.half_lengths[0] * 2, 
        obb.half_lengths[1] * 2,
        obb.half_lengths[2] * 2);
}

static PyObject *PyEntity_register(PyEntityObject *self, PyObject *args)
{
    enum eventtype event;
    PyObject *callable, *user_arg;

    if(!PyArg_ParseTuple(args, "iOO", &event, &callable, &user_arg)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be an integer and two objects.");
        return NULL;
    }

    if(!PyCallable_Check(callable)) {
        PyErr_SetString(PyExc_TypeError, "Second argument must be callable.");
        return NULL;
    }

    Py_INCREF(callable);
    Py_INCREF(user_arg);

    bool ret = E_Entity_ScriptRegister(event, self->ent, callable, user_arg, G_RUNNING);
    if(!ret) {
        Py_DECREF(callable);
        Py_DECREF(user_arg);
        PyErr_SetString(PyExc_TypeError, "Unable to register the specified handler.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyEntity_unregister(PyEntityObject *self, PyObject *args)
{
    enum eventtype event;
    PyObject *callable;

    if(!PyArg_ParseTuple(args, "iO", &event, &callable)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must an integer and one object.");
        return NULL;
    }

    if(!PyCallable_Check(callable)) {
        PyErr_SetString(PyExc_TypeError, "Second argument must be callable.");
        return NULL;
    }

    E_Entity_ScriptUnregister(event, self->ent, callable);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_notify(PyEntityObject *self, PyObject *args)
{
    enum eventtype event;
    PyObject *arg;

    if(!PyArg_ParseTuple(args, "iO", &event, &arg)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be an integer and one object.");
        return NULL;
    }

    Py_INCREF(arg);

    E_Entity_Notify(event, self->ent, arg, ES_SCRIPT);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_select(PyEntityObject *self)
{
    assert(self->ent != NULL_UID);
    G_Sel_Add(self->ent);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_deselect(PyEntityObject *self)
{
    assert(self->ent != NULL_UID);
    G_Sel_Remove(self->ent);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_stop(PyEntityObject *self)
{
    assert(self->ent != NULL_UID);
    G_StopEntity(self->ent, true, true);
    Py_RETURN_NONE;
}

/* Icons a view slice set over a unit: the paths one after another, each ended
 * by a zero
 */
static void apply_set_icons(const struct view_cmd *cmd)
{
    if(!G_EntityExists(cmd->uid) || G_EntityIsZombie(cmd->uid))
        return;
    const char *strings[16] = {0};
    const char *curr = cmd->heap;
    for(int i = 0; i < cmd->i[0]; i++) {
        strings[i] = curr;
        curr += strlen(curr) + 1;
    }
    Entity_SetIcons(cmd->uid, cmd->i[0], strings);
}

static void apply_clear_icons(const struct view_cmd *cmd)
{
    if(!G_EntityExists(cmd->uid) || G_EntityIsZombie(cmd->uid))
        return;
    Entity_ClearIcons(cmd->uid);
}

static void apply_face_towards(const struct view_cmd *cmd)
{
    if(!G_EntityExists(cmd->uid) || G_EntityIsZombie(cmd->uid))
        return;
    Entity_FaceTowards(cmd->uid, (vec2_t){cmd->f[0], cmd->f[1]});
}

static PyObject *PyEntity_face_towards(PyEntityObject *self, PyObject *args)
{
    vec3_t pos;
    if(!PyArg_ParseTuple(args, "(fff)", &pos.raw[0], &pos.raw[1], &pos.raw[2])) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple of 3 floats (position to face).");
        return NULL;
    }

    struct view_cmd cmd = {.apply = apply_face_towards, .uid = self->ent, .f = {pos.x, pos.z}};
    if(S_View_Defer(&cmd))
        Py_RETURN_NONE;
    Entity_FaceTowards(self->ent, (vec2_t){pos.x, pos.z});
    Py_RETURN_NONE;
}

static bool parse_path_ms(PyObject *obj, float *out)
{
    double ms = PyFloat_AsDouble(obj);
    if(PyErr_Occurred())
        return false;
    if(!(ms >= 1.0 && ms <= MAX_PATH_MS)) {
        PyErr_SetString(PyExc_ValueError, "A path's times must be from 1 millisecond to 24 hours.");
        return false;
    }
    *out = ms;
    return true;
}

static PyObject *PyEntity_follow_path(PyEntityObject *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"points", "duration", "bank", "ease", NULL};
    PyObject *points, *duration = Py_None, *ease = Py_False;
    float bank = 0.0f;

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "O|OfO", kwlist, &points, &duration, &bank, &ease))
        return NULL;

    if(!G_EntityExists(self->ent) || G_EntityIsZombie(self->ent)) {
        PyErr_SetString(PyExc_RuntimeError, "The entity is no longer in the game.");
        return NULL;
    }
    if(G_FlagsGet(self->ent) & (ENTITY_FLAG_MOVABLE | ENTITY_FLAG_BUILDING)) {
        PyErr_SetString(PyExc_RuntimeError, "Units and buildings cannot follow a path.");
        return NULL;
    }
    if(!(bank >= 0.0f && bank <= 90.0f)) {
        PyErr_SetString(PyExc_ValueError, "The bank must be from 0 to 90 degrees.");
        return NULL;
    }
    int eased = PyObject_IsTrue(ease);
    if(eased < 0)
        return NULL;

    PyObject *seq = PySequence_Fast(points, "The points must be a sequence.");
    if(!seq)
        return NULL;

    PyObject *ret = NULL;
    vec3_t *path = NULL;
    float *leg_ms = NULL;
    Py_ssize_t npoints = PySequence_Fast_GET_SIZE(seq);
    if(npoints < 1 || npoints > MAX_PATH_POINTS) {
        PyErr_SetString(PyExc_ValueError, "A path takes from 1 to 4096 points.");
        goto out;
    }

    bool timed = (duration == Py_None);
    float total_ms = 0.0f;
    if(!timed && !parse_path_ms(duration, &total_ms))
        goto out;

    path = PF_CALLOC(npoints, sizeof(vec3_t));
    leg_ms = PF_CALLOC(npoints, sizeof(float));
    if(!path || !leg_ms) {
        PyErr_NoMemory();
        goto out;
    }

    for(Py_ssize_t i = 0; i < npoints; i++) {
        PyObject *point = PySequence_Fast_GET_ITEM(seq, i);
        if(timed) {
            if(!PyTuple_Check(point) || PyTuple_GET_SIZE(point) != 2) {
                PyErr_SetString(PyExc_TypeError,
                    "Without a duration, the points must be (point, milliseconds) tuples.");
                goto out;
            }
            if(!parse_path_ms(PyTuple_GET_ITEM(point, 1), &leg_ms[i]))
                goto out;
            total_ms += leg_ms[i];
            point = PyTuple_GET_ITEM(point, 0);
        }
        if(!PyTuple_Check(point)
        || !PyArg_ParseTuple(point, "fff", &path[i].x, &path[i].y, &path[i].z)
        || !isfinite(path[i].x) || !isfinite(path[i].y) || !isfinite(path[i].z)) {
            PyErr_SetString(PyExc_TypeError, "A point must be a tuple of 3 finite floats.");
            goto out;
        }
    }
    if(total_ms > MAX_PATH_MS) {
        PyErr_SetString(PyExc_ValueError, "A path may take no more than 24 hours.");
        goto out;
    }

    if(!G_EntityPath_Start(self->ent, path, npoints, timed ? leg_ms : NULL, total_ms, bank, eased)) {
        PyErr_NoMemory();
        goto out;
    }
    ret = Py_None;
    Py_INCREF(ret);

out:
    PF_FREE(path);
    PF_FREE(leg_ms);
    Py_DECREF(seq);
    return ret;
}

static PyObject *PyEntity_stop_path(PyEntityObject *self)
{
    G_EntityPath_Stop(self->ent);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_get_on_path(PyEntityObject *self, void *closure)
{
    return PyBool_FromLong(G_EntityPath_Active(self->ent));
}

static PyObject *PyEntity_set_model(PyEntityObject *self, PyObject *args)
{
    const char *dirpath, *filename;
    if(!PyArg_ParseTuple(args, "ss", &dirpath, &filename)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two string arguments: directory path and PFOBJ file name.");
        return NULL;
    }

    struct entity *ent = AL_EntityGet(self->ent);
    assert(ent);

    if(!strcmp(ent->basedir, dirpath)
    && !strcmp(ent->filename, filename)) {
        Py_RETURN_NONE;
    }

    if(!AL_EntitySetPFObj(self->ent, dirpath, filename)) {
        PyErr_SetString(PyExc_RuntimeError, "Could not set the model to the specified PFOBJ file.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyEntity_ping(PyEntityObject *self)
{
    Entity_Ping(self->ent);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_zombiefy(PyEntityObject *self)
{
    G_Zombiefy(self->ent, true);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_add_tag(PyEntityObject *self, PyObject *args)
{
    const char *tag;
    if(!PyArg_ParseTuple(args, "s", &tag)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a string (tag) argument.");
        return NULL;
    }

    if(!Entity_AddTag(self->ent, tag)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to set tag for entity.");
        return NULL;
    }

    Py_RETURN_NONE;
}

static PyObject *PyEntity_remove_tag(PyEntityObject *self, PyObject *args)
{
    const char *tag;
    if(!PyArg_ParseTuple(args, "s", &tag)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a string (tag) argument.");
        return NULL;
    }

    Entity_RemoveTag(self->ent, tag);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_is_garrisoned(PyEntityObject *self)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    uint32_t flags = view ? G_ScriptView_Flags(view, self->ent) : G_FlagsGet(self->ent);
    if(flags & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }
    if(flags & ENTITY_FLAG_GARRISONED) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static PyObject *PyEntity_set_provision(PyEntityObject *self, PyObject *args)
{
    const char *good;
    int meals;
    float interval;
    PyObject *automatic;
    float starve_after = PROVISION_STARVE_AFTER_S;
    if(!PyArg_ParseTuple(args, "sifO|f", &good, &meals, &interval, &automatic, &starve_after)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be a resource name, a number of meals, "
            "an interval in seconds, a boolean and an optional number of seconds.");
        return NULL;
    }
    if(G_FlagsGet(self->ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_NONE;
    G_Provision_Set(self->ent, good, meals, interval, starve_after, PyObject_IsTrue(automatic));
    Py_RETURN_NONE;
}

static PyObject *PyEntity_set_serve_radius(PyEntityObject *self, PyObject *args)
{
    float radius;
    if(!PyArg_ParseTuple(args, "f", &radius)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a distance.");
        return NULL;
    }
    if(G_FlagsGet(self->ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_NONE;
    G_Provision_SetServeRadius(self->ent, radius);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_get_serve_radius(PyEntityObject *self, void *closure)
{
    return PyFloat_FromDouble(G_Provision_GetServeRadius(self->ent));
}

static PyObject *PyEntity_replenish(PyEntityObject *self)
{
    if(G_FlagsGet(self->ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_FALSE;
    if(G_Provision_Fetch(self->ent))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static PyObject *PyEntity_get_provision_tier(PyEntityObject *self, void *closure)
{
    return PyLong_FromLong(G_Provision_Tier(self->ent));
}

static PyObject *PyEntity_get_provision_timer_ms(PyEntityObject *self, void *closure)
{
    return PyLong_FromLong(G_Provision_TimerMs(self->ent));
}

static PyObject *PyEntity_get_provision_fetching(PyEntityObject *self, void *closure)
{
    if(G_Provision_Fetching(self->ent))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static PyObject *PyEntity_get_auto_replenish(PyEntityObject *self, void *closure)
{
    if(G_Provision_GetAutomatic(self->ent))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static int PyEntity_set_auto_replenish(PyEntityObject *self, PyObject *value, void *closure)
{
    G_Provision_SetAutomatic(self->ent, PyObject_IsTrue(value));
    return 0;
}

static PyObject *PyEntity_get_billeted(PyEntityObject *self, void *closure)
{
    if(G_Provision_GetBillet(self->ent))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static int PyEntity_set_billeted(PyEntityObject *self, PyObject *value, void *closure)
{
    G_Provision_SetBillet(self->ent, PyObject_IsTrue(value));
    return 0;
}

static PyObject *PyEntity_set_quiver(PyEntityObject *self, PyObject *args)
{
    const char *good;
    int per_unit, max_units;
    PyObject *automatic;
    if(!PyArg_ParseTuple(args, "siiO", &good, &per_unit, &max_units, &automatic)
    || per_unit <= 0 || max_units <= 0) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be a resource name, two positive integers "
            "and a boolean.");
        return NULL;
    }
    if(G_FlagsGet(self->ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_NONE;
    G_Provision_SetQuiver(self->ent, good, per_unit, max_units, PyObject_IsTrue(automatic));
    Py_RETURN_NONE;
}

static PyObject *PyEntity_resupply(PyEntityObject *self)
{
    if(G_FlagsGet(self->ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_FALSE;
    if(G_Provision_Resupply(self->ent))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static PyObject *PyEntity_set_ammo(PyEntityObject *self, PyObject *args)
{
    int shots;
    if(!PyArg_ParseTuple(args, "i", &shots)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be an integer.");
        return NULL;
    }
    G_Combat_SetAmmo(self->ent, shots);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_get_ammo(PyEntityObject *self, void *closure)
{
    return PyLong_FromLong(G_Combat_GetAmmo(self->ent));
}

static PyObject *PyEntity_get_max_ammo(PyEntityObject *self, void *closure)
{
    return PyLong_FromLong(G_Provision_QuiverCapacity(self->ent));
}

static PyObject *PyEntity_get_auto_resupply(PyEntityObject *self, void *closure)
{
    if(G_Provision_GetAutoResupply(self->ent))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static int PyEntity_set_auto_resupply(PyEntityObject *self, PyObject *value, void *closure)
{
    G_Provision_SetAutoResupply(self->ent, PyObject_IsTrue(value));
    return 0;
}

static PyObject *PyEntity_set_cluster_type(PyEntityObject *self, PyObject *args)
{
    const char *type;
    float radius;
    if(!PyArg_ParseTuple(args, "sf", &type, &radius)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be a string type name and a float radius.");
        return NULL;
    }
    if(G_FlagsGet(self->ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_NONE;
    G_Cluster_SetType(self->ent, type, radius);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_set_district_reach(PyEntityObject *self, PyObject *args)
{
    float reach;
    if(!PyArg_ParseTuple(args, "f", &reach)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a path cost.");
        return NULL;
    }
    if(G_FlagsGet(self->ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_NONE;
    G_Cluster_SetReach(self->ent, reach);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_get_district_reach(PyEntityObject *self, void *closure)
{
    return PyFloat_FromDouble(G_Cluster_ReachOf(self->ent));
}

static PyObject *PyEntity_get_cluster_id(PyEntityObject *self, void *closure)
{
    return PyLong_FromLong(G_Cluster_Of(self->ent));
}

static PyObject *PyEntity_get_pending_cluster_id(PyEntityObject *self, void *closure)
{
    return PyLong_FromLong(G_Cluster_PendingOf(self->ent));
}

static PyObject *PyEntity_get_cluster_type(PyEntityObject *self, void *closure)
{
    char type[64];
    float radius;
    if(!G_Cluster_TypeOf(self->ent, type, sizeof(type), &radius))
        Py_RETURN_NONE;
    return Py_BuildValue("(sf)", type, radius);
}

static PyObject *PyEntity_set_icons(PyEntityObject *self, PyObject *value)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    uint32_t flags = view ? G_ScriptView_Flags(view, self->ent) : G_FlagsGet(self->ent);
    if(flags & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    char buff[512];
    PyObject *obj = NULL;
    if(!PyArg_ParseTuple(value, "O", &obj) || !PyTuple_Check(obj) 
    || PyTuple_GET_SIZE(obj) > MAX_ICONS)
        goto fail;

    const char *strings[16] = {0};
    size_t nicons = PyTuple_GET_SIZE(obj);
    for(int i = 0; i < nicons; i++) {
        PyObject *strobj = PyTuple_GET_ITEM(obj, i);
        if(!S_IsStr(strobj))
            goto fail;
        strings[i] = PyUnicode_AsUTF8(strobj);
    }

    if(view) {
        size_t len = 0;
        for(int i = 0; i < nicons; i++)
            len += strlen(strings[i]) + 1;
        struct view_cmd cmd = {.apply = apply_set_icons, .uid = self->ent, .i = {(int)nicons},
            .heap = PF_MALLOC(len + 1)};
        if(cmd.heap) {
            char *curr = cmd.heap;
            for(int i = 0; i < nicons; i++) {
                size_t n = strlen(strings[i]) + 1;
                memcpy(curr, strings[i], n);
                curr += n;
            }
            if(S_View_Defer(&cmd))
                Py_RETURN_NONE;
            PF_FREE(cmd.heap);
        }
        if(S_View_RequireWorld() < 0)
            return NULL;
    }

    Entity_SetIcons(self->ent, nicons, strings);
    Py_RETURN_NONE;

fail:
    pf_snprintf(buff, sizeof(buff), "Argument must be a tuple of strings (No more than %d).",
        MAX_ICONS);
    PyErr_SetString(PyExc_TypeError, buff);
    return NULL;
}

static PyObject *PyEntity_clear_icons(PyEntityObject *self)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    uint32_t flags = view ? G_ScriptView_Flags(view, self->ent) : G_FlagsGet(self->ent);
    if(flags & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    struct view_cmd cmd = {.apply = apply_clear_icons, .uid = self->ent};
    if(S_View_Defer(&cmd))
        Py_RETURN_NONE;
    Entity_ClearIcons(self->ent);
    Py_RETURN_NONE;
}

static PyObject *PyEntity_get_icons(PyEntityObject *self)
{
    const char *icons[MAX_TAGS];
    size_t nicons = Entity_GetIcons(self->ent, ARR_SIZE(icons), icons);

    PyObject *ret = PyTuple_New(nicons);
    if(!ret)
        return NULL;

    for(int i = 0; i < nicons; i++) {
        PyObject *str = PyUnicode_FromString(icons[i]);
        if(!str) {
            Py_DECREF(ret);
            return NULL;
        }
        PyTuple_SET_ITEM(ret, i, str);
    }

    return ret;
}

static PyObject *PyEntity_pickle(PyEntityObject *self, PyObject *args, PyObject *kwargs)
{
    bool status;
    PyObject *ret = NULL;
    const struct entity *ent = AL_EntityGet(self->ent);
    if(!ent)
        return NULL;

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_alloc);

    PyObject *basedir = PyUnicode_FromString(ent->basedir);
    CHK_TRUE(basedir, fail_pickle);
    status = S_PickleObjgraph(basedir, stream);
    Py_DECREF(basedir);
    CHK_TRUE(status, fail_pickle);

    PyObject *filename = PyUnicode_FromString(ent->filename);
    CHK_TRUE(filename, fail_pickle);
    status = S_PickleObjgraph(filename, stream);
    Py_DECREF(filename);
    CHK_TRUE(status, fail_pickle);

    PyObject *name = PyUnicode_FromString(ent->name);
    CHK_TRUE(name, fail_pickle);
    status = S_PickleObjgraph(name, stream);
    Py_DECREF(name);
    CHK_TRUE(status, fail_pickle);

    PyObject *uid = PyLong_FromLong(self->ent);
    CHK_TRUE(uid, fail_pickle);
    status = S_PickleObjgraph(uid, stream);
    Py_DECREF(uid);
    CHK_TRUE(status, fail_pickle);

    vec3_t rawpos = G_Pos_Get(self->ent);
    PyObject *pos = Py_BuildValue("(fff)", rawpos.x, rawpos.y, rawpos.z);
    CHK_TRUE(pos, fail_pickle);
    status = S_PickleObjgraph(pos, stream);
    Py_DECREF(pos);
    CHK_TRUE(status, fail_pickle);

    vec3_t vscale = Entity_GetScale(self->ent);
    PyObject *scale = Py_BuildValue("(fff)", vscale.x, vscale.y, vscale.z);
    CHK_TRUE(scale, fail_pickle);
    status = S_PickleObjgraph(scale, stream);
    Py_DECREF(scale);
    CHK_TRUE(status, fail_pickle);

    quat_t qrot = Entity_GetRot(self->ent);
    PyObject *rotation = Py_BuildValue("(ffff)", qrot.x, qrot.y, qrot.z, qrot.w);
    CHK_TRUE(rotation, fail_pickle);
    status = S_PickleObjgraph(rotation, stream);
    Py_DECREF(rotation);
    CHK_TRUE(status, fail_pickle);

    PyObject *flags = Py_BuildValue("i", G_FlagsGet(self->ent));
    CHK_TRUE(flags, fail_pickle);
    status = S_PickleObjgraph(flags, stream);
    Py_DECREF(flags);
    CHK_TRUE(status, fail_pickle);

    PyObject *sel_radius = Py_BuildValue("f", G_GetSelectionRadius(self->ent));
    CHK_TRUE(sel_radius, fail_pickle);
    status = S_PickleObjgraph(sel_radius, stream);
    Py_DECREF(sel_radius);
    CHK_TRUE(status, fail_pickle);

    PyObject *faction_id = Py_BuildValue("i", G_GetFactionID(self->ent));
    CHK_TRUE(faction_id, fail_pickle);
    status = S_PickleObjgraph(faction_id, stream);
    Py_DECREF(faction_id);
    CHK_TRUE(status, fail_pickle);

    PyObject *vision_range = Py_BuildValue("f", G_GetVisionRange(self->ent));
    CHK_TRUE(vision_range, fail_pickle);
    status = S_PickleObjgraph(vision_range, stream);
    Py_DECREF(vision_range);
    CHK_TRUE(status, fail_pickle);

    PyObject *tags = PyEntity_get_tags(self, NULL);
    CHK_TRUE(tags, fail_pickle);
    status = S_PickleObjgraph(tags, stream);
    Py_DECREF(tags);
    CHK_TRUE(status, fail_pickle);

    PyObject *icons = PyEntity_get_icons(self);
    CHK_TRUE(icons, fail_pickle);
    status = S_PickleObjgraph(icons, stream);
    Py_DECREF(icons);
    CHK_TRUE(status, fail_pickle);

    ret = PyBytes_FromStringAndSize(PFSDL_VectorRWOpsRaw(stream), SDL_RWsize(stream));

fail_pickle:
    SDL_RWclose(stream);
fail_alloc:
    return ret;
}

static PyObject *PyEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    PyObject *ret = NULL;
    const char *str;
    Py_ssize_t len;
    int status;
    char tmp;

    if(!PyArg_ParseTuple(args, "y#", &str, &len)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a single string.");
        goto fail_args;
    }

    SDL_RWops *stream = SDL_RWFromConstMem(str, len);
    CHK_TRUE(stream, fail_args);

    PyObject *basedir = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *filename = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *name = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *uid = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    if(!basedir || !filename || !name || !uid) {
        PyErr_SetString(PyExc_RuntimeError, "Could not unpickle internal state of pf.Entity instance");
        goto fail_unpickle;
    }

    PyObject *pos = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *scale = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *rotation = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *flags = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *sel_radius = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *faction_id = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *vision_range = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *tags = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *icons = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    if(!pos || !scale
    || !rotation || !flags 
    || !sel_radius || !faction_id
    || !vision_range || !tags || !icons) {

        PyErr_SetString(PyExc_RuntimeError, "Could not unpickle attributes of pf.Entity instance");
        goto fail_unpickle_atts;
    }

    /* One that was inside a building is made as any other, and marked as inside at the end: its
     * references must follow its faction and its sight until it is hidden again */
    CHK_TRUE(S_IsInt(flags), fail_unpickle_atts);
    const uint32_t saved_flags = PyLong_AsLong(flags);

    PyObject *ent_args = Py_BuildValue("(OOO)", basedir, filename, name);
    PyObject *ent_kwargs = Py_BuildValue("{s:O, s:l}", "__uid__", uid,
        "__extra_flags__", (long)(saved_flags & ~ENTITY_FLAG_GARRISONED));

    /* Use the 'plain' (i.e. direct successor with no extra overrides) as the arugment
     * to avoid calling any magic that might be risiding in the user-implemented __new__ 
     */
    PyTypeObject *heap_subtype = (PyTypeObject*)S_Pickle_PlainHeapSubtype((PyTypeObject*)cls);
    assert(heap_subtype->tp_new);

    PyObject *entobj = heap_subtype->tp_new((struct _typeobject*)cls, ent_args, ent_kwargs);
    assert(entobj || PyErr_Occurred());

    Py_DECREF(ent_args);
    Py_DECREF(ent_kwargs);
    CHK_TRUE(entobj, fail_unpickle);

    uint32_t ent = ((PyEntityObject*)entobj)->ent;
    vec3_t rawpos;
    CHK_TRUE(PyArg_ParseTuple(pos, "fff", &rawpos.x, &rawpos.y, &rawpos.z), fail_unpickle_atts);
    G_Pos_Set(ent, rawpos);

    vec3_t vscale;
    CHK_TRUE(PyArg_ParseTuple(scale, "fff", &vscale.x, &vscale.y, &vscale.z), fail_unpickle_atts);
    Entity_SetScale(ent, vscale);

    quat_t qrot;
    CHK_TRUE(PyArg_ParseTuple(rotation, "ffff", &qrot.x, &qrot.y, &qrot.z, &qrot.w), fail_unpickle_atts);
    Entity_SetRot(ent, qrot);

    status = PyObject_SetAttrString(entobj, "faction_id", faction_id);
    CHK_TRUE(0 == status, fail_unpickle_atts);

    status = PyObject_SetAttrString(entobj, "selection_radius", sel_radius);
    CHK_TRUE(0 == status, fail_unpickle_atts);

    if(!(G_FlagsGet(ent) & ENTITY_FLAG_ZOMBIE)) {
        status = PyObject_SetAttrString(entobj, "vision_range", vision_range);
        CHK_TRUE(0 == status, fail_unpickle_atts);

        CHK_TRUE(PyTuple_Check(tags), fail_unpickle_atts);
        for(int i = 0; i < PyTuple_GET_SIZE(tags); i++) {
            PyObject *tag = PyTuple_GET_ITEM(tags, i);
            CHK_TRUE(S_IsStr(tag), fail_unpickle_atts);
            Entity_AddTag(ent, PyUnicode_AsUTF8(tag));
        }

        CHK_TRUE(PyTuple_Check(icons), fail_unpickle_atts);

        const char *iconstrings[MAX_ICONS];
        size_t nicons = PyTuple_GET_SIZE(icons);

        for(int i = 0; i < PyTuple_GET_SIZE(icons); i++) {
            CHK_TRUE(i < MAX_ICONS, fail_unpickle_atts);
            PyObject *icon = PyTuple_GET_ITEM(icons, i);
            CHK_TRUE(S_IsStr(icon), fail_unpickle_atts);
            iconstrings[i] = PyUnicode_AsUTF8(icon);
        }
        Entity_SetIcons(ent, nicons, iconstrings);
    }

    if(saved_flags & ENTITY_FLAG_GARRISONED) {
        G_FlagsSet(ent, G_FlagsGet(ent) | ENTITY_FLAG_GARRISONED);
    }

    Py_ssize_t nread = SDL_RWseek(stream, 0, RW_SEEK_CUR);
    ret = Py_BuildValue("(Oi)", entobj, (int)nread);
    Py_DECREF(entobj);

fail_unpickle_atts:
    Py_XDECREF(pos);
    Py_XDECREF(scale);
    Py_XDECREF(rotation);
    Py_XDECREF(flags);
    Py_XDECREF(sel_radius);
    Py_XDECREF(faction_id);
    Py_XDECREF(vision_range);
    Py_XDECREF(tags);
    Py_XDECREF(icons);
fail_unpickle:
    Py_XDECREF(basedir);
    Py_XDECREF(filename);
    Py_XDECREF(name);
    Py_XDECREF(uid);
    SDL_RWclose(stream);
fail_args:
    return ret;
}

static PyObject *PyCombatableEntity_die(PyCombatableEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_NONE;
    G_Combat_Kill(self->super.ent);
    Py_RETURN_NONE;
}

static PyObject *PyCombatableEntity_hold_position(PyCombatableEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    G_StopEntity(self->super.ent, true, true);

    assert(G_FlagsGet(self->super.ent) & ENTITY_FLAG_COMBATABLE);
    G_Combat_SetStance(self->super.ent, COMBAT_STANCE_HOLD_POSITION);
    Py_RETURN_NONE;
}

static PyObject *PyCombatableEntity_attack(PyCombatableEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    vec2_t xz_pos;
    if(!PyArg_ParseTuple(args, "(ff)", &xz_pos.x, &xz_pos.z)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple of 2 floats.");
        return NULL;
    }

    if(!G_PointInsideMap(xz_pos)) {
        PyErr_SetString(PyExc_RuntimeError, "The movement point must be within the map bounds.");
        return NULL;
    }

    assert(G_FlagsGet(self->super.ent) & ENTITY_FLAG_COMBATABLE);
    G_Combat_SetStance(self->super.ent, COMBAT_STANCE_AGGRESSIVE);

    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_MOVABLE) {
        Move_SetDest(self->super.ent, xz_pos, true);
    }

    Py_RETURN_NONE;
}

static PyObject *PyCombatableEntity_pickle(PyCombatableEntityObject *self, PyObject *args, PyObject *kwargs)
{
    PyObject *ret = s_call_super_pickle((PyObject*)&PyCombatableEntity_type, 
        (PyObject*)self, args, kwargs);
    if(!ret)
        return NULL;

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_stream);
    CHK_TRUE(SDL_RWwrite(stream, PyBytes_AS_STRING(ret), PyBytes_GET_SIZE(ret), 1), fail_stream);

    PyObject *max_hp = NULL;
    PyObject *base_dmg = NULL;
    PyObject *base_armour = NULL;
    PyObject *curr_hp = NULL;
    PyObject *attack_range = NULL;
    PyObject *damage_type = NULL;
    PyObject *armour_type = NULL;

    if(!(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE)) {

        max_hp = PyLong_FromLong(G_Combat_GetMaxHP(self->super.ent));
        base_dmg = PyLong_FromLong(G_Combat_GetBaseDamage(self->super.ent));
        base_armour = PyLong_FromLong(G_Combat_GetBaseArmour(self->super.ent));
        curr_hp = PyLong_FromLong(G_Combat_GetCurrentHP(self->super.ent));
        attack_range = PyFloat_FromDouble(G_Combat_GetRange(self->super.ent));
        damage_type = PyLong_FromLong(G_Combat_GetDamageType(self->super.ent));
        armour_type = PyLong_FromLong(G_Combat_GetArmourType(self->super.ent));
        CHK_TRUE(max_hp && base_dmg && base_armour && curr_hp && attack_range
              && damage_type && armour_type, fail_pickle);

        bool status;
        status = S_PickleObjgraph(max_hp, stream);
        CHK_TRUE(status, fail_pickle);
        status = S_PickleObjgraph(base_dmg, stream);
        CHK_TRUE(status, fail_pickle);
        status = S_PickleObjgraph(base_armour, stream);
        CHK_TRUE(status, fail_pickle);
        status = S_PickleObjgraph(curr_hp, stream);
        CHK_TRUE(status, fail_pickle);
        status = S_PickleObjgraph(attack_range, stream);
        CHK_TRUE(status, fail_pickle);
        status = S_PickleObjgraph(damage_type, stream);
        CHK_TRUE(status, fail_pickle);
        status = S_PickleObjgraph(armour_type, stream);
        CHK_TRUE(status, fail_pickle);

        Py_DECREF(max_hp);
        Py_DECREF(base_dmg);
        Py_DECREF(base_armour);
        Py_DECREF(curr_hp);
        Py_DECREF(attack_range);
        Py_DECREF(damage_type);
        Py_DECREF(armour_type);
    }

    Py_DECREF(ret);
    ret = PyBytes_FromStringAndSize(PFSDL_VectorRWOpsRaw(stream), SDL_RWsize(stream));
    SDL_RWclose(stream);
    return ret;

fail_pickle:
    Py_XDECREF(max_hp);
    Py_XDECREF(base_dmg);
    Py_XDECREF(base_armour);
    Py_XDECREF(curr_hp);
    Py_XDECREF(attack_range);
    Py_XDECREF(damage_type);
    Py_XDECREF(armour_type);
    SDL_RWclose(stream);
fail_stream:
    Py_XDECREF(ret);
    return NULL;
}

static PyObject *PyCombatableEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    char tmp;
    PyObject *max_hp = NULL, *base_dmg = NULL, *base_armour = NULL, *curr_hp = NULL, *attack_range = NULL;
    PyObject *damage_type = NULL, *armour_type = NULL;
    PyObject *ret = NULL;
    int status;

    PyObject *tuple = s_call_super_unpickle((PyObject*)&PyCombatableEntity_type, cls, args, kwargs);
    if(!tuple)
        return NULL;

    PyObject *ent;
    int nread; 
    if(!PyArg_ParseTuple(tuple, "Oi", &ent, &nread)) {
        Py_DECREF(tuple);
        return NULL;
    }
    Py_INCREF(ent);
    Py_DECREF(tuple);

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_stream);

    PyObject *str = PyTuple_GET_ITEM(args, 0); /* borrowed */
    CHK_TRUE(SDL_RWwrite(stream, PyBytes_AS_STRING(str), PyBytes_GET_SIZE(str), 1), fail_unpickle);
    SDL_RWseek(stream, nread, RW_SEEK_SET);

    if(!(G_FlagsGet(((PyCombatableEntityObject*)ent)->super.ent) & ENTITY_FLAG_ZOMBIE)) {

        max_hp = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

        status = PyObject_SetAttrString(ent, "max_hp", max_hp);
        CHK_TRUE(0 == status, fail_unpickle);

        base_dmg = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

        status = PyObject_SetAttrString(ent, "base_dmg", base_dmg);
        CHK_TRUE(0 == status, fail_unpickle);

        base_armour = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

        /* Saves written before armour became a flat point value stored the
         * blocked fraction, which the percentage view converts.
         */
        status = PyObject_SetAttrString(ent,
            S_IsInt(base_armour) ? "armour_points" : "base_armour", base_armour);
        CHK_TRUE(0 == status, fail_unpickle);

        curr_hp = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

        CHK_TRUE(S_IsInt(curr_hp), fail_unpickle);
        G_Combat_SetCurrentHP(((PyEntityObject*)ent)->ent, PyLong_AsLong(curr_hp));

        attack_range = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

        status = PyObject_SetAttrString(ent, "attack_range", attack_range);
        CHK_TRUE(0 == status, fail_unpickle);

        damage_type = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

        status = PyObject_SetAttrString(ent, "damage_type", damage_type);
        CHK_TRUE(0 == status, fail_unpickle);

        armour_type = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

        status = PyObject_SetAttrString(ent, "armour_type", armour_type);
        CHK_TRUE(0 == status, fail_unpickle);
    }

    nread = SDL_RWseek(stream, 0, RW_SEEK_CUR);
    ret = Py_BuildValue("Oi", ent, nread);

fail_unpickle:
    Py_XDECREF(max_hp);
    Py_XDECREF(base_dmg);
    Py_XDECREF(base_armour);
    Py_XDECREF(curr_hp);
    Py_XDECREF(attack_range);
    Py_XDECREF(damage_type);
    Py_XDECREF(armour_type);
    SDL_RWclose(stream);
fail_stream:
    Py_DECREF(ent);
    return ret;
}

static int PyAnimEntity_init(PyAnimEntityObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *idle_clip;

    if(!kwds || ((idle_clip = PyDict_GetItemString(kwds, "idle_clip")) == NULL)) {
        PyErr_SetString(PyExc_TypeError, "'idle_clip' keyword argument required for initializing pf.AnimEntity types.");
        return -1;
    }

    if(!S_IsStr(idle_clip)) {
        PyErr_SetString(PyExc_TypeError, "'idle_clip' keyword argument must be a string.");
        return -1; 
    }

    if(!A_HasClip(self->super.ent, PyUnicode_AsUTF8(idle_clip))) {

        const struct entity *ent = AL_EntityGet(self->super.ent);
        assert(ent);

        char errbuff[256];
        pf_snprintf(errbuff, sizeof(errbuff), "%s instance has no animation clip named '%s'.", 
            ent->filename, PyUnicode_AsUTF8(idle_clip));
        PyErr_SetString(PyExc_RuntimeError, errbuff);
        return -1;
    }

    A_SetIdleClip(self->super.ent, PyUnicode_AsUTF8(idle_clip), 24);

    /* Call the next __init__ method in the MRO. This is required for all __init__ calls in the 
     * MRO to complete in cases when this class is one of multiple base classes of another type. 
     * This allows this type to be used as one of many mix-in bases. */
    PyObject *ret = s_call_super_method("__init__", (PyObject*)&PyAnimEntity_type, (PyObject*)self, args, kwds);
    if(!ret)
        return -1; /* Exception already set */
    Py_DECREF(ret);
    return 0;
}

static PyObject *PyAnimEntity_del(PyAnimEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyAnimEntity_type);
}

/* An animation a view slice set playing. Nothing is raised this late: a
 * clip the model does not have is said, and left unplayed.
 */
static void apply_play_anim(const struct view_cmd *cmd)
{
    if(!G_EntityExists(cmd->uid))
        return;
    if(!A_HasClip(cmd->uid, cmd->str)) {
        fprintf(stderr, "[view] no animation clip named '%s' on entity %u\n", cmd->str, cmd->uid);
        return;
    }
    A_SetActiveClip(cmd->uid, cmd->str, cmd->i[0], cmd->i[1]);
}

static PyObject *PyAnimEntity_play_anim(PyAnimEntityObject *self, PyObject *args, PyObject *kwds)
{
    const char *clipname;
    if(!PyArg_ParseTuple(args, "s", &clipname)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a string.");
        return NULL;
    }

    enum anim_mode mode = ANIM_MODE_LOOP; /* default */
	int fps = 24;
    PyObject *mode_obj, *fps_obj;

    if(kwds && (mode_obj = PyDict_GetItemString(kwds, "mode"))) {
    
        if(!S_IsInt(mode_obj)
        || (mode = PyLong_AsLong(mode_obj)) > ANIM_MODE_ONCE_HOLD) {
        
            PyErr_SetString(PyExc_TypeError, "'mode' kwarg must be a valid animation mode (int).");
            return NULL;
        }
    }

    if(kwds && (fps_obj = PyDict_GetItemString(kwds, "fps"))) {
    
        if(!S_IsInt(fps_obj)) {
            PyErr_SetString(PyExc_TypeError, "'fps' kwarg must be an integer.");
            return NULL;
        }
		fps = S_AsLong(fps_obj);
    }

    struct view_cmd cmd = {.apply = apply_play_anim, .uid = self->super.ent, .i = {mode, fps}};
    if(strlen(clipname) < sizeof(cmd.str)) {
        pf_strlcpy(cmd.str, clipname, sizeof(cmd.str));
        if(S_View_Defer(&cmd))
            Py_RETURN_NONE;
    }else if(S_View_RequireWorld() < 0) {
        return NULL;
    }

    if(!A_HasClip(self->super.ent, clipname)) {

        const struct entity *ent = AL_EntityGet(self->super.ent);
        assert(ent);

        char errbuff[256];
        pf_snprintf(errbuff, sizeof(errbuff), "%s instance has no animation clip named '%s'.", 
            ent->filename, clipname);
        PyErr_SetString(PyExc_RuntimeError, errbuff);
        return NULL;
    }

    A_SetActiveClip(self->super.ent, clipname, mode, fps);
    Py_RETURN_NONE;
}

static PyObject *PyAnimEntity_get_anim(PyAnimEntityObject *self)
{
    return PyUnicode_FromString(A_GetCurrClip(self->super.ent));
}

static PyObject *PyAnimEntity_pickle(PyAnimEntityObject *self, PyObject *args, PyObject *kwargs)
{
    PyObject *ret = s_call_super_pickle((PyObject*)&PyAnimEntity_type, 
        (PyObject*)self, args, kwargs);
    if(!ret)
        return NULL;

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_stream);
    CHK_TRUE(SDL_RWwrite(stream, PyBytes_AS_STRING(ret), PyBytes_GET_SIZE(ret), 1), fail_stream);

    PyObject *idle_clip = PyUnicode_FromString(A_GetIdleClip(self->super.ent));
    CHK_TRUE(idle_clip, fail_pickle);
    bool status = S_PickleObjgraph(idle_clip, stream);
    Py_DECREF(idle_clip);
    CHK_TRUE(status, fail_pickle);

    Py_DECREF(ret);
    ret = PyBytes_FromStringAndSize(PFSDL_VectorRWOpsRaw(stream), SDL_RWsize(stream));
    SDL_RWclose(stream);
    return ret;

fail_pickle:
    SDL_RWclose(stream);
fail_stream:
    Py_XDECREF(ret);
    return NULL;
}

static PyObject *PyAnimEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    char tmp;
    PyObject *ret = NULL;

    PyObject *tuple = s_call_super_unpickle((PyObject*)&PyAnimEntity_type, cls, args, kwargs);
    if(!tuple)
        return NULL;

    PyObject *ent;
    int nread; 
    if(!PyArg_ParseTuple(tuple, "Oi", &ent, &nread)) {
        Py_DECREF(tuple);
        return NULL;
    }
    Py_INCREF(ent);
    Py_DECREF(tuple);

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_stream);

    PyObject *str = PyTuple_GET_ITEM(args, 0); /* borrowed */
    CHK_TRUE(SDL_RWwrite(stream, PyBytes_AS_STRING(str), PyBytes_GET_SIZE(str), 1), fail_unpickle);

    SDL_RWseek(stream, nread, RW_SEEK_SET);
    PyObject *idle_clip = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */
    CHK_TRUE(idle_clip, fail_unpickle);
    CHK_TRUE(S_IsStr(idle_clip), fail_parse);

    nread = SDL_RWseek(stream, 0, RW_SEEK_CUR);
    A_SetIdleClip(((PyAnimEntityObject*)ent)->super.ent, PyUnicode_AsUTF8(idle_clip), 24);

    ret = Py_BuildValue("Oi", ent, nread);

fail_parse:
    Py_DECREF(idle_clip);
fail_unpickle:
    SDL_RWclose(stream);
fail_stream:
    Py_DECREF(ent);
    return ret;
}

static int PyCombatableEntity_init(PyCombatableEntityObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *max_hp, *base_dmg, *base_armour, *armour_points;
    assert(G_FlagsGet(self->super.ent) & ENTITY_FLAG_COMBATABLE);

    /* The armour may be given either as flat points or as the fraction of
     * damage they block, but giving both leaves it ambiguous which one wins.
     */
    base_armour = kwds ? PyDict_GetItemString(kwds, "base_armour") : NULL;
    armour_points = kwds ? PyDict_GetItemString(kwds, "armour_points") : NULL;

    if(!kwds
    || ((max_hp = PyDict_GetItemString(kwds, "max_hp")) == NULL)
    || ((base_dmg = PyDict_GetItemString(kwds, "base_dmg")) == NULL)
    || (!base_armour == !armour_points)) {
        PyErr_SetString(PyExc_TypeError, "'max_hp', 'base_dmg', and exactly one of 'armour_points' "
            "or 'base_armour' keyword arguments required for initializing pf.CombatableEntity types.");
        return -1;
    }

    PyObject *attack_range = PyDict_GetItemString(kwds, "attack_range");
    if(attack_range && (PyCombatableEntity_set_attack_range(self, attack_range, NULL) != 0))
        return -1; /* Exception already set */

    PyObject *damage_type = PyDict_GetItemString(kwds, "damage_type");
    if(damage_type && (PyCombatableEntity_set_damage_type(self, damage_type, NULL) != 0))
        return -1; /* Exception already set */

    PyObject *armour_type = PyDict_GetItemString(kwds, "armour_type");
    if(armour_type && (PyCombatableEntity_set_armour_type(self, armour_type, NULL) != 0))
        return -1; /* Exception already set */

    PyObject *proj_desc = PyDict_GetItemString(kwds, "projectile_descriptor");
    if(proj_desc) {

        const char *dir, *pfobj;
        vec3_t scale;
        float speed;
        PyObject *impact_sprite_obj = NULL;
        PyObject *trail_sprite_obj = NULL;
        int proj_flags = 0;

        if(!PyTuple_Check(proj_desc) || !PyArg_ParseTuple(proj_desc, "ss(fff)f|OO", 
            &dir, &pfobj, &scale.x, &scale.y, &scale.z, &speed, &impact_sprite_obj,
            &trail_sprite_obj)) {
            PyErr_SetString(PyExc_TypeError, "Optional 'projectile_descriptor' keyword argument "
                "must be a tuple of 4 items: pfobj directory (string), pfobj name (string), scale "
                "(tuple of 3 floats), speed (float).");
            return -1;
        }

        struct sprite_sheet_desc impact_sprite = {0};
        vec2_t impact_size = (vec2_t){0};
        if(impact_sprite_obj == NULL) {
            /* No-op */
        }else if(PyTuple_Check(impact_sprite_obj) 
        && PyArg_ParseTuple(impact_sprite_obj, "(snnn)(ff)",
            &impact_sprite.filename, &impact_sprite.nrows, &impact_sprite.ncols, 
            &impact_sprite.nframes, &impact_size.x, &impact_size.y)) {

            proj_flags |= PROJ_HAS_IMPACT_SPRITE;

        }else if(impact_sprite_obj != Py_None) {
            PyErr_SetString(PyExc_TypeError, "The impact sprite descriptor must be a tuple of "
                "2 tuples. The first tuple is (filename, nrows, ncols, nframes) and the second "
                "tuple is (size_x, size_y)");
            return -1;
        }

        struct sprite_sheet_desc trail_sprite = {0};
        vec2_t trail_size = (vec2_t){0};
        float trail_freq = 0.0f;
        int trail_fps = 24;
        if(trail_sprite_obj == NULL) {
            /* No-op */
        }else if(PyTuple_Check(trail_sprite_obj) 
        && PyArg_ParseTuple(trail_sprite_obj, "(snnn)(ff)f|i",
            &trail_sprite.filename, &trail_sprite.nrows, &trail_sprite.ncols, 
            &trail_sprite.nframes, &trail_size.x, &trail_size.y, &trail_freq, &trail_fps)) {

            proj_flags |= PROJ_HAS_TRAIL_SPRITE;

        }else if(trail_sprite_obj != Py_None) {
            PyErr_SetString(PyExc_TypeError, "The trail sprite descriptor must be a tuple of "
                "3 objects (with an optional 4th). The first tuple is (filename, nrows, ncols, "
                "nframes), the second tuple is (size_x, size_y), the third is the trail spawn "
                "frequency in OpenGL distance units, and the optional fourth is the playback FPS.");
            return -1;
        }

        struct proj_desc pd = (struct proj_desc){
            .basedir = dir,
            .pfobj = pfobj,
            .scale = scale,
            .speed = speed,
            .flags = proj_flags,
            .impact_sprite = impact_sprite,
            .impact_size = impact_size,
            .trail_sprite = trail_sprite,
            .trail_size = trail_size,
            .trail_freq = trail_freq,
            .trail_fps = trail_fps
        };
        G_Combat_SetProjDesc(self->super.ent, &pd);
    }

    if((PyCombatableEntity_set_max_hp(self, max_hp, NULL) != 0)
    || (PyCombatableEntity_set_base_dmg(self, base_dmg, NULL) != 0))
        return -1; /* Exception already set */

    if(base_armour) {
        if(PyCombatableEntity_set_base_armour(self, base_armour, NULL) != 0)
            return -1; /* Exception already set */
    }else{
        if(PyCombatableEntity_set_armour_points(self, armour_points, NULL) != 0)
            return -1; /* Exception already set */
    }

    PyObject *invulnerable = PyDict_GetItemString(kwds, "invulnerable");
    if(invulnerable && (PyCombatableEntity_set_invulnerable(self, invulnerable, NULL) != 0))
        return -1; /* Exception already set */

    G_Combat_SetCurrentHP(self->super.ent, PyLong_AsLong(max_hp));

    /* Call the next __init__ method in the MRO. This is required for all __init__ calls in the 
     * MRO to complete in cases when this class is one of multiple base classes of another type. 
     * This allows this type to be used as one of many mix-in bases. */
    PyObject *ret = s_call_super_method("__init__", (PyObject*)&PyCombatableEntity_type, (PyObject*)self, args, kwds);
    if(!ret)
        return -1; /* Exception already set */
    Py_DECREF(ret);
    return 0;
}

static PyObject *PyCombatableEntity_del(PyCombatableEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyCombatableEntity_type);
}

static PyObject *PyCombatableEntity_get_hp(PyCombatableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    return PyLong_FromLong(G_Combat_GetCurrentHP(self->super.ent));
}

static int PyCombatableEntity_set_hp(PyCombatableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "hp attribute must be an integer.");
        return -1;
    }
    
    int hp = PyLong_AsLong(value);
    if(hp <= 0) {
        PyErr_SetString(PyExc_RuntimeError, "hp must be greater than 0.");
        return -1;
    }

    G_Combat_SetCurrentHP(self->super.ent, hp);
    return 0;
}

static PyObject *PyCombatableEntity_get_max_hp(PyCombatableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    int max_hp = G_Combat_GetMaxHP(self->super.ent);
    return Py_BuildValue("i", max_hp);
}

static int PyCombatableEntity_set_max_hp(PyCombatableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "max_hp attribute must be an integer.");
        return -1;
    }
    
    int max_hp = PyLong_AsLong(value);
    if(max_hp < 0) {
        PyErr_SetString(PyExc_RuntimeError, "max_hp must be greater or equal to 0 (0 = invulnerable).");
        return -1;
    }

    G_Combat_SetMaxHP(self->super.ent, max_hp);
    return 0;
}

static PyObject *PyCombatableEntity_get_base_dmg(PyCombatableEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    int dmg;
    if(view && !G_ScriptView_BaseDamage(view, self->super.ent, &dmg)) {
        if(S_View_RequireWorld() < 0)
            return NULL;
        view = NULL;
    }
    uint32_t flags = view ? G_ScriptView_Flags(view, self->super.ent) : G_FlagsGet(self->super.ent);
    if(flags & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    return PyLong_FromLong(view ? dmg : G_Combat_GetBaseDamage(self->super.ent));
}

static int PyCombatableEntity_set_base_dmg(PyCombatableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "base_dmg attribute must be an integer.");
        return -1;
    }
    
    int base_dmg = PyLong_AsLong(value);
    if(base_dmg < 0) {
        PyErr_SetString(PyExc_RuntimeError, "base_dmg must be greater than or equal to 0.");
        return -1;
    }

    G_Combat_SetBaseDamage(self->super.ent, base_dmg);
    return 0;
}

static PyObject *PyCombatableEntity_get_base_armour(PyCombatableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    return PyFloat_FromDouble(G_Combat_FracForArmourPoints(G_Combat_GetBaseArmour(self->super.ent)));
}

static int PyCombatableEntity_set_base_armour(PyCombatableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!PyFloat_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "base_armour attribute must be a float.");
        return -1;
    }

    float base_armour = PyFloat_AS_DOUBLE(value);
    if(base_armour < 0.0f || base_armour > 1.0f) {
        PyErr_SetString(PyExc_RuntimeError, "base_armour must be in the range of [0.0, 1.0].");
        return -1;
    }

    G_Combat_SetBaseArmour(self->super.ent, G_Combat_ArmourPointsForFrac(base_armour));
    return 0;
}

static PyObject *PyCombatableEntity_get_armour_points(PyCombatableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    return Py_BuildValue("i", G_Combat_GetBaseArmour(self->super.ent));
}

static int PyCombatableEntity_set_armour_points(PyCombatableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "armour_points attribute must be an integer.");
        return -1;
    }

    int points = PyLong_AsLong(value);
    if(points < ARMOUR_MIN_POINTS || points > ARMOUR_MAX_POINTS) {
        PyErr_SetString(PyExc_RuntimeError, "armour_points must be in the range of "
            "[0, pf.ARMOUR_MAX_POINTS].");
        return -1;
    }

    G_Combat_SetBaseArmour(self->super.ent, points);
    return 0;
}

static PyObject *PyCombatableEntity_get_effective_armour_points(PyCombatableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    return Py_BuildValue("i", G_Combat_GetEffectiveArmour(self->super.ent));
}

static PyObject *PyCombatableEntity_get_effective_dmg(PyCombatableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    return Py_BuildValue("i", G_Combat_GetEffectiveDamage(self->super.ent));
}

static PyObject *PyCombatableEntity_get_invulnerable(PyCombatableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    if(G_Combat_GetInvulnerable(self->super.ent))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static int PyCombatableEntity_set_invulnerable(PyCombatableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!PyBool_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "invulnerable attribute must be a bool.");
        return -1;
    }

    G_Combat_SetInvulnerable(self->super.ent, (value == Py_True));
    return 0;
}

static PyObject *PyCombatableEntity_add_modifier(PyCombatableEntityObject *self, PyObject *args,
                                                 PyObject *kwargs)
{
    static char *kwlist[] = {"kind", "amount", "duration", "tag", "percent", NULL};
    int kind;
    float amount;
    float duration = 0.0f;
    const char *tag = NULL;
    PyObject *percent = Py_False;

    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot add a modifier to a zombie entity.");
        return NULL;
    }

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "if|fsO", kwlist, &kind, &amount, &duration,
        &tag, &percent)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be an integer kind and a float amount. "
            "An optional (float) 'duration' in seconds, an optional (string) 'tag' and an "
            "optional (bool) 'percent' are allowed.");
        return NULL;
    }

    if(kind < 0 || kind >= COMBAT_MOD_MAX) {
        PyErr_SetString(PyExc_ValueError, "The modifier kind must be one of pf.COMBAT_MOD_ARMOUR, "
            "pf.COMBAT_MOD_DAMAGE, pf.COMBAT_MOD_SPEED, pf.COMBAT_MOD_RANGE or "
            "pf.COMBAT_MOD_INVULNERABLE.");
        return NULL;
    }

    if(!PyBool_Check(percent)) {
        PyErr_SetString(PyExc_TypeError, "The 'percent' argument must be a bool.");
        return NULL;
    }

    if(duration < 0.0f) {
        PyErr_SetString(PyExc_ValueError, "The duration must not be negative.");
        return NULL;
    }

    if(tag && strlen(tag) >= COMBAT_MOD_TAG_LEN) {
        PyErr_SetString(PyExc_ValueError, "The tag is too long.");
        return NULL;
    }

    /* A duration that rounds down to zero would mean 'permanent', which is the
     * opposite of what a caller asking for a brief buff wants.
     */
    uint32_t secs = 0;
    if(duration > 0.0f) {
        secs = (uint32_t)roundf(duration);
        if(secs == 0) {
            secs = 1;
        }
    }
    G_Combat_AddModifier(self->super.ent, kind, amount, percent == Py_True, secs, tag);
    Py_RETURN_NONE;
}

static PyObject *PyCombatableEntity_remove_modifier(PyCombatableEntityObject *self, PyObject *args)
{
    const char *tag;

    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot remove a modifier of a zombie entity.");
        return NULL;
    }

    if(!PyArg_ParseTuple(args, "s", &tag)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a string.");
        return NULL;
    }

    G_Combat_RemoveModifier(self->super.ent, tag);
    Py_RETURN_NONE;
}

static PyObject *PyCombatableEntity_clear_modifiers(PyCombatableEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot clear the modifiers of a zombie entity.");
        return NULL;
    }

    G_Combat_ClearModifiers(self->super.ent);
    Py_RETURN_NONE;
}

static PyObject *PyCombatableEntity_get_bonus(PyCombatableEntityObject *self, PyObject *args)
{
    S_VIEW_POLLED(PyCombatableEntity_get_bonus, self, args);
    int kind;

    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    if(!PyArg_ParseTuple(args, "i", &kind)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be an integer.");
        return NULL;
    }

    if(kind < 0 || kind >= COMBAT_MOD_MAX) {
        PyErr_SetString(PyExc_ValueError, "The modifier kind must be one of pf.COMBAT_MOD_ARMOUR, "
            "pf.COMBAT_MOD_DAMAGE, pf.COMBAT_MOD_SPEED, pf.COMBAT_MOD_RANGE or "
            "pf.COMBAT_MOD_INVULNERABLE.");
        return NULL;
    }

    return PyFloat_FromDouble(G_Combat_GetBonus(self->super.ent, kind));
}

static PyObject *PyCombatableEntity_set_group_bonus(PyCombatableEntityObject *self, PyObject *args,
                                                    PyObject *kwargs)
{
    static char *kwlist[] = {"tag", "icon", "kind", "amount", "percent", NULL};
    const char *tag, *icon;
    int kind;
    float amount;
    PyObject *percent = Py_False;

    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set a group bonus of a zombie entity.");
        return NULL;
    }

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "ssif|O", kwlist, &tag, &icon, &kind,
        &amount, &percent)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be a string tag, a string icon path, "
            "an integer kind and a float amount. An optional (bool) 'percent' is allowed.");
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

    if(strlen(icon) >= COMBAT_BONUS_ICON_LEN) {
        PyErr_SetString(PyExc_ValueError, "The icon path is too long.");
        return NULL;
    }

    if(!PyBool_Check(percent)) {
        PyErr_SetString(PyExc_TypeError, "The 'percent' argument must be a bool.");
        return NULL;
    }

    struct group_bonus_desc desc = (struct group_bonus_desc){
        .kind = kind,
        .amount = amount,
        .percent = (percent == Py_True)
    };
    pf_strlcpy(desc.tag, tag, sizeof(desc.tag));
    pf_strlcpy(desc.icon, icon, sizeof(desc.icon));

    G_Combat_SetGroupBonus(self->super.ent, &desc);
    Py_RETURN_NONE;
}

static PyObject *PyCombatableEntity_clear_group_bonus(PyCombatableEntityObject *self, PyObject *args)
{
    const char *tag;

    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot clear a group bonus of a zombie entity.");
        return NULL;
    }

    if(!PyArg_ParseTuple(args, "s", &tag)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a string.");
        return NULL;
    }

    G_Combat_ClearGroupBonus(self->super.ent, tag);
    Py_RETURN_NONE;
}

static PyObject *PyCombatableEntity_get_effective_range(PyCombatableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    return PyFloat_FromDouble(G_Combat_GetEffectiveRange(self->super.ent));
}

static PyObject *PyCombatableEntity_get_effective_invulnerable(PyCombatableEntityObject *self,
                                                               void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    if(G_Combat_GetEffectiveInvulnerable(self->super.ent))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static PyObject *PyCombatableEntity_get_attack_range(PyCombatableEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    float range;
    if(view && !G_ScriptView_AttackRange(view, self->super.ent, &range)) {
        if(S_View_RequireWorld() < 0)
            return NULL;
        view = NULL;
    }
    uint32_t flags = view ? G_ScriptView_Flags(view, self->super.ent) : G_FlagsGet(self->super.ent);
    if(flags & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    return PyFloat_FromDouble(view ? range : G_Combat_GetRange(self->super.ent));
}

static int PyCombatableEntity_set_attack_range(PyCombatableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!PyFloat_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "attack_range attribute must be a float.");
        return -1;
    }

    float range = PyFloat_AS_DOUBLE(value);
    if(range < 0.0f) {
        PyErr_SetString(PyExc_TypeError, "attack_range attribute must be a positive value.");
        return -1;
    }

    G_Combat_SetRange(self->super.ent, range);
    return 0;
}

static PyObject *PyCombatableEntity_get_damage_type(PyCombatableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    return PyLong_FromLong(G_Combat_GetDamageType(self->super.ent));
}

static int PyCombatableEntity_set_damage_type(PyCombatableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)
    || PyLong_AsLong(value) < 0
    || PyLong_AsLong(value) >= DAMAGE_TYPE_MAX) {
        PyErr_SetString(PyExc_TypeError, "damage_type attribute must be an integer in the range "
            "[0, pf.DAMAGE_TYPE_MAX).");
        return -1;
    }

    G_Combat_SetDamageType(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static PyObject *PyCombatableEntity_get_armour_type(PyCombatableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    return PyLong_FromLong(G_Combat_GetArmourType(self->super.ent));
}

static int PyCombatableEntity_set_armour_type(PyCombatableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)
    || PyLong_AsLong(value) < 0
    || PyLong_AsLong(value) >= ARMOUR_TYPE_MAX) {
        PyErr_SetString(PyExc_TypeError, "armour_type attribute must be an integer in the range "
            "[0, pf.ARMOUR_TYPE_MAX).");
        return -1;
    }

    G_Combat_SetArmourType(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static int PyCombatableEntity_set_corpse_model(PyCombatableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    const char *dir, *pfobj;
    vec3_t scale;
    if(!PyTuple_Check(value) || !PyArg_ParseTuple(value, "ss(fff)", &dir, &pfobj, &scale.x, &scale.y, &scale.z)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be a string (directory), a string (filename), "
            "and a tuple of 3 floats (model scale).");
        return -1;
    }

    G_Combat_SetCorpseModel(self->super.ent, dir, pfobj, scale);
    return 0;
}

static int PyCombatableEntity_set_projectile_fire_desc(PyCombatableEntityObject *self, 
                                                       PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    struct proj_fire_desc fd;
    const char *bone_name = NULL;
    PyObject *opt_bone_name;

    if(!PyTuple_Check(value) || !PyArg_ParseTuple(value, "niO(fff)", &fd.frame_offset, 
        &fd.fire_mode, &opt_bone_name, &fd.offset.x, &fd.offset.y, &fd.offset.z)) {

        PyErr_SetString(PyExc_TypeError, "Arguments must be an integer (frame offset), an integer "
            "(fire mode), a string or None (bone name), and a tuple of 3 floats (offset).");
        return -1;
    }

    if(opt_bone_name == Py_None) {
        fd.bone_name[0] = '\0';
    }else if(!S_IsStr(opt_bone_name)) {
        PyErr_SetString(PyExc_TypeError, "Third argument must be a string or None.");
        return -1;
    }else{
        pf_strlcpy(fd.bone_name, PyUnicode_AsUTF8(opt_bone_name), sizeof(fd.bone_name));
    }

    G_Combat_SetProjFireDesc(self->super.ent, &fd);
    return 0;
}

static int PyBuildableEntity_init(PyBuildableEntityObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *required_resources;

    if(kwds && ((required_resources = PyDict_GetItemString(kwds, "required_resources")) != NULL)) {

        if(!PyDict_Check(required_resources))
            goto fail_type;

        PyObject *key, *value;
        Py_ssize_t pos = 0;

        while (PyDict_Next(required_resources, &pos, &key, &value)) {

            if(!S_IsStr(key))
                goto fail_type;
            if(!S_IsInt(value))
                goto fail_type;

            const char *rname = PyUnicode_AsUTF8(key);
            int ramount = PyLong_AsLong(value);
            G_Building_SetRequired(self->super.ent, rname, ramount);
        }
    }

    PyObject *pathable;
    if(kwds && ((pathable = PyDict_GetItemString(kwds, "pathable")) != NULL)) {
        bool pathable_flag = PyObject_IsTrue(pathable);
        G_Building_SetPathable(self->super.ent, pathable_flag);
    }

    PyObject *ground_texture;
    if(kwds && ((ground_texture = PyDict_GetItemString(kwds, "ground_texture")) != NULL)) {
        if(S_IsStr(ground_texture)) {
            const char *texture = PyUnicode_AsUTF8(ground_texture);
            G_Building_SetGroundTexture(self->super.ent, texture);
        }
    }

    /* Call the next __init__ method in the MRO. This is required for all __init__ calls in the 
     * MRO to complete in cases when this class is one of multiple base classes of another type. 
     * This allows this type to be used as one of many mix-in bases. */
    PyObject *ret = s_call_super_method("__init__", (PyObject*)&PyBuildableEntity_type, 
        (PyObject*)self, args, kwds);
    if(!ret)
        return -1; /* Exception already set */
    Py_DECREF(ret);
    return 0;

fail_type:
    PyErr_SetString(PyExc_TypeError, 
        "'required_resources' must be a dictionary mapping strings to integers.");
    return -1;
}

static PyObject *PyBuildableEntity_del(PyBuildableEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyBuildableEntity_type);
}

static PyObject *PyBuildableEntity_mark(PyBuildableEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    if(!G_District_AllowsBuilding(self->super.ent)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to mark building. A hub must stand outside every district, "
            "and any other building in one of its faction's.");
        return NULL;
    }
    if(!G_Building_Mark(self->super.ent)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to mark building. It must be in the PLACEMENT state.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyBuildableEntity_found(PyBuildableEntityObject *self, PyObject *args, PyObject *kwargs)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    static char *kwlist[] = {"blocking", "force", NULL};
    int blocking = 1;
    int force = 0;

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "|ii", kwlist, &blocking, &force)) {
        PyErr_SetString(PyExc_TypeError, "Two (optional) arguments: blocking (int) and force (int)");
        return NULL;
    }

    if(!force && !G_Building_Unobstructed(self->super.ent)) {
        PyErr_SetString(PyExc_RuntimeError, "The tiles under the building must not be obstructed by any objects.");
        return NULL;
    }

    if(!G_Building_Found(self->super.ent, blocking)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to found building. It must be in the MARKED state.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyBuildableEntity_supply(PyBuildableEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    if(!G_Building_Supply(self->super.ent)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to supply building. It must be in the FOUNDED state.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyBuildableEntity_complete(PyBuildableEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    if(!G_Building_Complete(self->super.ent)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to complete building. It must be in the SUPPLIED state.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyBuildableEntity_unobstructed(PyBuildableEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    if(G_Building_Unobstructed(self->super.ent)) {
        Py_RETURN_TRUE;
    }else{
        Py_RETURN_FALSE;
    }
}

static PyObject *PyBuildableEntity_placeable(PyBuildableEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    if(G_Building_Placeable(self->super.ent)) {
        Py_RETURN_TRUE;
    }else{
        Py_RETURN_FALSE;
    }
}

static PyObject *PyBuildableEntity_get_pos(PyBuildableEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    vec3_t pos = view ? G_ScriptView_Pos(view, self->super.ent) : G_Pos_Get(self->super.ent);
    return vec3_tuple(pos);
}

static int PyBuildableEntity_set_pos(PyBuildableEntityObject *self, PyObject *value, void *closure)
{
    if(!PyTuple_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple.");
        return -1;
    }
    
    vec3_t newpos;
    if(!PyArg_ParseTuple(value, "fff", 
        &newpos.raw[0], &newpos.raw[1], &newpos.raw[2])) {
        return -1;
    }

    newpos.x -= fmod(newpos.x, X_COORDS_PER_TILE / 2.0);
    newpos.z -= fmod(newpos.z, Z_COORDS_PER_TILE / 2.0);

    G_Pos_Set(self->super.ent, newpos);
    return 0;
}

static PyObject *PyBuildableEntity_get_founded(PyBuildableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot access attribute of zombie entity.");
        return NULL;
    }
    if(G_Building_IsFounded(self->super.ent)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static PyObject *PyBuildableEntity_get_supplied(PyBuildableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot access attribute of zombie entity.");
        return NULL;
    }
    if(G_Building_IsSupplied(self->super.ent)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static PyObject *PyBuildableEntity_get_completed(PyBuildableEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    uint32_t flags = view ? G_ScriptView_Flags(view, self->super.ent) : G_FlagsGet(self->super.ent);
    if(flags & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot access attribute of zombie entity.");
        return NULL;
    }
    if(view ? G_ScriptView_Completed(view, self->super.ent) : G_Building_IsCompleted(self->super.ent)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static PyObject *PyBuildableEntity_get_vision_range(PyBuildableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot access attribute of zombie entity.");
        return NULL;
    }
    return Py_BuildValue("f", G_Building_GetVisionRange(self->super.ent));
}

static int PyBuildableEntity_set_vision_range(PyBuildableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot access attribute of zombie entity.");
        return -1;
    }

    if(!PyFloat_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "vision_range attribute must be an float.");
        return -1;
    }

    G_Building_SetVisionRange(self->super.ent, PyFloat_AS_DOUBLE(value));
    return 0;
}

static PyObject *PyBuildableEntity_get_rally_point(PyBuildableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot access attribute of zombie entity.");
        return NULL;
    }
    vec2_t rally = G_Building_GetRallyPoint(self->super.ent);
    return Py_BuildValue("ff", rally.x, rally.z);
}

static int PyBuildableEntity_set_rally_point(PyBuildableEntityObject *self, 
                                             PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot access attribute of zombie entity.");
        return -1;
    }

    if(!PyTuple_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple.");
        return -1;
    }

    vec2_t rally;
    if(!PyArg_ParseTuple(value, "ff", &rally.x, &rally.z)) {
        PyErr_SetString(PyExc_TypeError, "Value must be a tuple of 2 floats.");
        return -1;
    }

    G_Building_SetRallyPoint(self->super.ent, rally);
    return 0;
}

static PyObject *PyBuildableEntity_get_required_resources(PyBuildableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot access attribute of zombie entity.");
        return NULL;
    }

    const size_t max = 64;
    STALLOC(char*, names, max);
    STALLOC(int, amounts, max);

    size_t nreq = G_Building_GetAllRequired(self->super.ent, max, (const char**)names, amounts);
    PyObject *ret = PyDict_New();
    if(!ret)
        return NULL; 

    for(int i = 0; i < nreq; i++) {
        PyObject *amount = PyLong_FromLong(amounts[i]);
        if(!amount) {
            Py_CLEAR(ret);
            goto out;
        }
        if(!PyDict_SetItemString(ret, names[i], amount)) {
            Py_CLEAR(ret);
            goto out;
        }
    }
out:
    STFREE(names);
    STFREE(amounts);
    return ret;
}

static PyObject *PyBuildableEntity_pickle(PyBuildableEntityObject *self, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__pickle__", (PyObject*)&PyBuildableEntity_type, 
        (PyObject*)self, args, kwargs);
}

static PyObject *PyBuildableEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__unpickle__", (PyObject*)&PyBuildableEntity_type, 
        cls, args, kwargs);
}

static PyObject *PyBuilderEntity_del(PyBuilderEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyBuilderEntity_type);
}

static int PyBuilderEntity_init(PyBuilderEntityObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *build_speed;

    if(!kwds || ((build_speed = PyDict_GetItemString(kwds, "build_speed")) == NULL)) {
        PyErr_SetString(PyExc_TypeError, 
            "'build_speed' keyword argument required for initializing pf.BuilderEntity types.");
        return -1;
    }

    if(!S_IsInt(build_speed)) {
        PyErr_SetString(PyExc_TypeError, "'build_speed' keyword argument must be an integer.");
        return -1; 
    }

    G_Builder_SetBuildSpeed(self->super.ent, PyLong_AsLong(build_speed));

    /* Call the next __init__ method in the MRO. This is required for all __init__ calls in the 
     * MRO to complete in cases when this class is one of multiple base classes of another type. 
     * This allows this type to be used as one of many mix-in bases. */
    PyObject *ret = s_call_super_method("__init__", (PyObject*)&PyBuilderEntity_type, (PyObject*)self, args, kwds);
    if(!ret)
        return -1; /* Exception already set */
    Py_DECREF(ret);
    return 0;
}

static PyObject *PyBuilderEntity_build(PyBuilderEntityObject *self, PyObject *args, PyObject *kwargs)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    static char *kwlist[] = {"building", "player", NULL};
    PyObject *building;
    int player = 1;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "O|i", kwlist, &building, &player)
    || !PyObject_IsInstance(building, (PyObject*)&PyBuildableEntity_type)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a pf.BuildableEntity instance and an optional 'player' flag");
        return NULL;
    }

    /* A script's order is announced, so that a meal or a job under way gives
     * way to it and the unit's record shows it; as the player's unless said otherwise */
    uint32_t target = ((PyBuildableEntityObject*)building)->super.ent;
    if(G_FlagsGet(target) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot build a zombie entity.");
        return NULL;
    }
    G_NotifyOrderIssued(self->super.ent, true, player);
    if(!player) {
        G_Duty_TagNext(self->super.ent, G_Automation_ManagedBy(self->super.ent));
    }
    G_Builder_Order(self->super.ent, target);
    Py_RETURN_NONE;
}

static PyObject *PyBuilderEntity_build_target(PyBuilderEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_NONE;

    uint32_t target = G_Builder_Target(self->super.ent);
    PyObject *ret = (target != NULL_UID) ? S_Entity_ObjForUID(target) : NULL;
    if(!ret)
        Py_RETURN_NONE;
    Py_INCREF(ret);
    return ret;
}

static PyObject *PyBuilderEntity_queue_build(PyBuilderEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    PyObject *building;
    if(!PyArg_ParseTuple(args, "O", &building)
    || !PyObject_IsInstance(building, (PyObject*)&PyBuildableEntity_type)) {
        PyErr_SetString(PyExc_TypeError, "Expecting 1 argument: a pf.BuildableEntity instance");
        return NULL;
    }

    uint32_t target = ((PyBuildableEntityObject*)building)->super.ent;
    if(G_FlagsGet(target) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot build a zombie entity.");
        return NULL;
    }

    if(G_Command_Push(self->super.ent, (struct command){COMMAND_BUILD, target})) {
        Py_RETURN_TRUE;
    }else{
        Py_RETURN_FALSE;
    }
}

static PyObject *PyBuilderEntity_command_queue(PyBuilderEntityObject *self)
{
    PyObject *ret = PyList_New(0);
    if(!ret)
        return NULL;

    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE)
        return ret;

    size_t ncmds;
    const struct command *cmds = G_Command_Get(self->super.ent, &ncmds);
    for(int i = 0; i < ncmds; i++) {
        PyObject *target = S_Entity_ObjForUID(cmds[i].target);
        if(!target)
            continue;
        if(0 != PyList_Append(ret, target)) {
            Py_DECREF(ret);
            return NULL;
        }
    }
    return ret;
}

static PyObject *PyBuilderEntity_clear_command_queue(PyBuilderEntityObject *self)
{
    G_Command_Clear(self->super.ent);
    Py_RETURN_NONE;
}

static PyObject *PyBuilderEntity_order_build(PyBuilderEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    PyObject *building;
    if(!PyArg_ParseTuple(args, "O", &building)
    || !PyObject_IsInstance(building, (PyObject*)&PyBuildableEntity_type)) {
        PyErr_SetString(PyExc_TypeError, "Expecting 1 argument: a pf.BuildableEntity instance");
        return NULL;
    }

    uint32_t target = ((PyBuildableEntityObject*)building)->super.ent;
    if(G_FlagsGet(target) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot build a zombie entity.");
        return NULL;
    }

    if(G_Builder_PlayerOrder(self->super.ent, target))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static PyObject *PyBuilderEntity_pickle(PyBuilderEntityObject *self, PyObject *args, PyObject *kwargs)
{
    PyObject *ret = s_call_super_pickle((PyObject*)&PyBuilderEntity_type, 
        (PyObject*)self, args, kwargs);
    if(!ret)
        return NULL;

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_stream);
    CHK_TRUE(SDL_RWwrite(stream, PyBytes_AS_STRING(ret), PyBytes_GET_SIZE(ret), 1), fail_stream);

    if(!(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE)) {
    
        PyObject *build_speed = PyLong_FromLong(G_Builder_GetBuildSpeed(self->super.ent));
        CHK_TRUE(build_speed, fail_pickle);
        bool status = S_PickleObjgraph(build_speed, stream);
        Py_DECREF(build_speed);
        CHK_TRUE(status, fail_pickle);
    }

    Py_DECREF(ret);
    ret = PyBytes_FromStringAndSize(PFSDL_VectorRWOpsRaw(stream), SDL_RWsize(stream));
    SDL_RWclose(stream);
    return ret;

fail_pickle:
    SDL_RWclose(stream);
fail_stream:
    Py_XDECREF(ret);
    PyErr_SetString(PyExc_RuntimeError, "Unable to pickle pf.BuilderEntity state");
    return NULL;
}

static PyObject *PyBuilderEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    char tmp;
    PyObject *ret = NULL;

    PyObject *tuple = s_call_super_unpickle((PyObject*)&PyBuilderEntity_type, cls, args, kwargs);
    if(!tuple)
        return NULL;

    PyObject *ent;
    int nread; 
    if(!PyArg_ParseTuple(tuple, "Oi", &ent, &nread)) {
        Py_DECREF(tuple);
        return NULL;
    }
    Py_INCREF(ent);
    Py_DECREF(tuple);

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_stream);

    PyObject *str = PyTuple_GET_ITEM(args, 0); /* borrowed */
    CHK_TRUE(SDL_RWwrite(stream, PyBytes_AS_STRING(str), PyBytes_GET_SIZE(str), 1), fail_unpickle);
    PyObject *build_speed = NULL;

    if(!(G_FlagsGet(((PyBuilderEntityObject*)ent)->super.ent) & ENTITY_FLAG_ZOMBIE)) {

        SDL_RWseek(stream, nread, RW_SEEK_SET);
        build_speed = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */
        CHK_TRUE(build_speed, fail_unpickle);
        CHK_TRUE(S_IsInt(build_speed), fail_parse);

        nread = SDL_RWseek(stream, 0, RW_SEEK_CUR);
        G_Builder_SetBuildSpeed(((PyBuilderEntityObject*)ent)->super.ent, PyLong_AsLong(build_speed));
    }

    ret = Py_BuildValue("Oi", ent, nread);

fail_parse:
    Py_XDECREF(build_speed);
fail_unpickle:
    SDL_RWclose(stream);
fail_stream:
    Py_DECREF(ent);
    if(!ret && !PyErr_Occurred()) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to unpickle pf.BuilderEntity state");
    }
    return ret;
}

static PyObject *PyResourceEntity_del(PyResourceEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyResourceEntity_type);
}

static int PyResourceEntity_init(PyResourceEntityObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *name, *amount;

    if(!kwds 
    || ((name = PyDict_GetItemString(kwds, "resource_name")) == NULL)
    || ((amount = PyDict_GetItemString(kwds, "resource_amount")) == NULL)) {
        PyErr_SetString(PyExc_TypeError, 
            "'resource_name' and 'resource_amount' keyword arguments required for initializing pf.ResourceEntity types.");
        return -1;
    }

    if(!S_IsStr(name)) {
        PyErr_SetString(PyExc_TypeError, "'resource_name' keyword argument must be a string.");
        return -1;
    }

    if(!S_IsInt(amount)) {
        PyErr_SetString(PyExc_TypeError, "'resource_amount' keyword argument must be a string.");
        return -1;
    }

    G_Resource_SetName(self->super.ent, PyUnicode_AsUTF8(name));
    G_Resource_SetAmount(self->super.ent, PyLong_AsLong(amount));

    /* Call the next __init__ method in the MRO. This is required for all __init__ calls in the 
     * MRO to complete in cases when this class is one of multiple base classes of another type. 
     * This allows this type to be used as one of many mix-in bases. */
    PyObject *ret = s_call_super_method("__init__", (PyObject*)&PyResourceEntity_type, (PyObject*)self, args, kwds);
    if(!ret)
        return -1; /* Exception already set */
    Py_DECREF(ret);
    return 0;
}

static PyObject *PyResourceEntity_pickle(PyResourceEntityObject *self, PyObject *args, PyObject *kwargs)
{
    PyObject *ret = s_call_super_pickle((PyObject*)&PyResourceEntity_type, 
        (PyObject*)self, args, kwargs);
    if(!ret)
        return NULL;

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_stream);
    CHK_TRUE(SDL_RWwrite(stream, PyBytes_AS_STRING(ret), PyBytes_GET_SIZE(ret), 1), fail_stream);

    if(!(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE)) {
    
        PyObject *name = PyUnicode_FromString(G_Resource_GetName(self->super.ent));
        CHK_TRUE(name, fail_pickle);
        bool status = S_PickleObjgraph(name, stream);
        Py_DECREF(name);
        CHK_TRUE(status, fail_pickle);

        PyObject *amount = PyLong_FromLong(G_Resource_GetAmount(self->super.ent));
        CHK_TRUE(amount, fail_pickle);
        status = S_PickleObjgraph(amount, stream);
        Py_DECREF(amount);
        CHK_TRUE(status, fail_pickle);
    }

    Py_DECREF(ret);
    ret = PyBytes_FromStringAndSize(PFSDL_VectorRWOpsRaw(stream), SDL_RWsize(stream));
    SDL_RWclose(stream);
    return ret;

fail_pickle:
    SDL_RWclose(stream);
fail_stream:
    Py_XDECREF(ret);
    return NULL;
}

static PyObject *PyResourceEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    char tmp;
    PyObject *ret = NULL;

    PyObject *tuple = s_call_super_unpickle((PyObject*)&PyResourceEntity_type, cls, args, kwargs);
    if(!tuple)
        return NULL;

    PyObject *ent;
    int nread; 
    if(!PyArg_ParseTuple(tuple, "Oi", &ent, &nread)) {
        Py_DECREF(tuple);
        return NULL;
    }
    Py_INCREF(ent);
    Py_DECREF(tuple);

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_stream);

    PyObject *str = PyTuple_GET_ITEM(args, 0); /* borrowed */
    CHK_TRUE(SDL_RWwrite(stream, PyBytes_AS_STRING(str), PyBytes_GET_SIZE(str), 1), fail_unpickle);
    SDL_RWseek(stream, nread, RW_SEEK_SET);

    PyObject *name = NULL;
    PyObject *amount = NULL;

    if(!(G_FlagsGet(((PyResourceEntityObject*)ent)->super.ent) & ENTITY_FLAG_ZOMBIE)) {

        name = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */
        CHK_TRUE(name, fail_unpickle);
        CHK_TRUE(S_IsStr(name), fail_name);
        G_Resource_SetName(((PyResourceEntityObject*)ent)->super.ent, PyUnicode_AsUTF8(name));

        amount = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */
        CHK_TRUE(amount, fail_name);
        CHK_TRUE(S_IsInt(amount), fail_amount);
        G_Resource_SetAmount(((PyResourceEntityObject*)ent)->super.ent, PyLong_AsLong(amount));
    }

    nread = SDL_RWseek(stream, 0, RW_SEEK_CUR);
    ret = Py_BuildValue("Oi", ent, nread);

fail_amount:
    Py_XDECREF(amount);
fail_name:
    Py_XDECREF(name);
fail_unpickle:
    SDL_RWclose(stream);
fail_stream:
    Py_DECREF(ent);
    return ret;
}

static PyObject *PyResourceEntity_get_cursor(PyResourceEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    return Py_BuildValue("s", G_Resource_GetCursor(self->super.ent));
}

static int PyResourceEntity_set_cursor(PyResourceEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(value == NULL) {
        PyErr_SetString(PyExc_AttributeError, "Cannot delete 'cursor' attribute.");
        return -1;
    }

    if(!PyObject_IsInstance(value, (PyObject*)&PyUnicode_Type)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a string.");
        return -1;
    }

    const char *s = PyUnicode_AsUTF8(value);
    G_Resource_SetCursor(self->super.ent, s);
    return 0;
}

static PyObject *PyResourceEntity_get_name(PyResourceEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    return PyUnicode_FromString(G_Resource_GetName(self->super.ent));
}

static PyObject *PyResourceEntity_get_amount(PyResourceEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    return PyLong_FromLong(G_Resource_GetAmount(self->super.ent));
}

static int PyResourceEntity_set_amount(PyResourceEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be an integer.");
        return -1;
    }

    G_Resource_SetAmount(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static PyObject *PyResourceEntity_get_replenishable(PyResourceEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    bool replenishable = G_Resource_GetReplenishable(self->super.ent);
    if(replenishable) {
        Py_RETURN_TRUE;
    }else{
        Py_RETURN_FALSE;
    }
}

static int PyResourceEntity_set_replenishable(PyResourceEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    bool set = PyObject_IsTrue(value);
    G_Resource_SetReplenishable(self->super.ent, set);
    return 0;
}

static PyObject *PyResourceEntity_get_instant(PyResourceEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    if(G_Resource_GetInstant(self->super.ent)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static int PyResourceEntity_set_instant(PyResourceEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }
    G_Resource_SetInstant(self->super.ent, PyObject_IsTrue(value));
    return 0;
}

static PyObject *PyResourceEntity_get_dormant(PyResourceEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    if(G_Resource_GetDormant(self->super.ent)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static int PyResourceEntity_set_dormant(PyResourceEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }
    G_Resource_SetDormant(self->super.ent, PyObject_IsTrue(value));
    return 0;
}

static PyObject *PyResourceEntity_get_hunt_hits(PyResourceEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    return PyLong_FromLong(G_Resource_GetHuntHits(self->super.ent));
}

static PyObject *PyResourceEntity_get_max_gatherers(PyResourceEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    return PyLong_FromLong(G_Resource_GetMaxGatherers(self->super.ent));
}

static int PyResourceEntity_set_max_gatherers(PyResourceEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }
    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be an integer.");
        return -1;
    }
    G_Resource_SetMaxGatherers(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static PyObject *PyResourceEntity_get_gatherers(PyResourceEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    return PyLong_FromLong(G_Harvester_PlacesHeld(self->super.ent, NULL_UID));
}

static int PyResourceEntity_set_hunt_hits(PyResourceEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }
    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be an integer.");
        return -1;
    }
    G_Resource_SetHuntHits(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static PyObject *PyResourceEntity_get_restored_amount(PyResourceEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    int amount = G_Resource_GetRestoredAmount(self->super.ent);
    return PyLong_FromLong(amount);
}

static int PyResourceEntity_set_restored_amount(PyResourceEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }
    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be an integer.");
        return -1;
    }
    int amount = PyLong_AsLong(value);
    G_Resource_SetRestoredAmount(self->super.ent, amount);
    return 0;
}

static PyObject *PyResourceEntity_get_replenish_amount(PyResourceEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }

    int amount = G_Resource_GetReplenishAmount(self->super.ent, name);
    return PyLong_FromLong(amount);
}

static PyObject *PyResourceEntity_set_replenish_amount(PyResourceEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    int amount;

    if(!PyArg_ParseTuple(args, "si", &name, &amount)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and amount (integer).");
        return NULL;
    }

    if(!G_Resource_SetReplenishAmount(self->super.ent, name, amount)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to set the resource replenish amount.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyHarvesterEntity_del(PyHarvesterEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyHarvesterEntity_type);
}

static PyObject *PyHarvesterEntity_gather(PyHarvesterEntityObject *self, PyObject *args, PyObject *kwargs)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    static char *kwlist[] = {"resource", "player", NULL};
    PyResourceEntityObject *resource;
    int player = 0;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "O|i", kwlist, &resource, &player)
    || !PyObject_IsInstance((PyObject*)resource, (PyObject*)&PyResourceEntity_type)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a pf.ResourceEntity instance and an optional 'player' flag.");
        return NULL;
    }

    G_StopEntity(self->super.ent, true, true);
    if(!player) {
        G_Duty_TagNext(self->super.ent, G_Automation_ManagedBy(self->super.ent));
    }
    if(!G_Harvester_Gather(self->super.ent, resource->super.ent)) {
        G_Duty_End(self->super.ent, NULL);
        PyErr_SetString(PyExc_RuntimeError, "Unable to gather the specified resource.");
        return NULL;
    }
    if(player) {
        G_NotifyOrderIssued(self->super.ent, false, true);
    }
    Py_RETURN_NONE;
}

static PyObject *PyHarvesterEntity_drop_off(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    PyStorageSiteEntityObject *storage;
    if(!PyArg_ParseTuple(args, "O", &storage)
    || !PyObject_IsInstance((PyObject*)storage, (PyObject*)&PyStorageSiteEntity_type)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a pf.StorageSiteEntity instance.");
        return NULL;
    }

    G_StopEntity(self->super.ent, true, true);
    if(!G_Harvester_DropOff(self->super.ent, storage->super.ent)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to drop off resource at the specified storage site.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyHarvesterEntity_transport(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    PyStorageSiteEntityObject *storage;
    if(!PyArg_ParseTuple(args, "O", &storage)
    || !PyObject_IsInstance((PyObject*)storage, (PyObject*)&PyStorageSiteEntity_type)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a pf.StorageSiteEntity instance.");
        return NULL;
    }

    G_StopEntity(self->super.ent, true, true);
    if(!G_Harvester_Transport(self->super.ent, storage->super.ent)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to transport resources to the specified storage site.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyHarvesterEntity_set_curr_carry(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *rname;
    int amount;
    if(!PyArg_ParseTuple(args, "si", &rname, &amount)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: resource name (string) and amount (int).");
        return NULL;
    }
    int max = G_Harvester_GetMaxCarry(self->super.ent, rname);
    if(amount < 0 || amount > max) {
        PyErr_SetString(PyExc_ValueError, "The amount must be between 0 and what the entity is able to carry.");
        return NULL;
    }

    G_Harvester_SetCurrCarry(self->super.ent, rname, amount);
    Py_RETURN_NONE;
}

static PyObject *PyHarvesterEntity_get_curr_carry(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *rname;
    if(!PyArg_ParseTuple(args, "s", &rname)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one arguments: resource name (string).");
        return NULL;
    }

    int ret = G_Harvester_GetCurrCarry(self->super.ent, rname);
    return PyLong_FromLong(ret);
}

static PyObject *PyHarvesterEntity_clear_curr_carry(PyHarvesterEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot invoke method of zombie entity.");
        return NULL;
    }

    G_Harvester_ClearCurrCarry(self->super.ent);
    Py_RETURN_NONE;
}

static PyObject *PyHarvesterEntity_get_max_carry(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *rname;
    if(!PyArg_ParseTuple(args, "s", &rname)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one arguments: resource name (string).");
        return NULL;
    }

    int ret = G_Harvester_GetMaxCarry(self->super.ent, rname);
    return PyLong_FromLong(ret);
}

static PyObject *PyHarvesterEntity_set_max_carry(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    int amount;

    if(!PyArg_ParseTuple(args, "si", &name, &amount)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and amount (integer).");
        return NULL;
    }

    if(!G_Harvester_SetMaxCarry(self->super.ent, name, amount)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to set the max carry amount.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyHarvesterEntity_get_gather_speed(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *rname;
    if(!PyArg_ParseTuple(args, "s", &rname)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one arguments: resource name (string).");
        return NULL;
    }

    float ret = G_Harvester_GetGatherSpeed(self->super.ent, rname);
    return PyFloat_FromDouble(ret);
}

static PyObject *PyHarvesterEntity_set_gather_speed(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    float amount;

    if(!PyArg_ParseTuple(args, "sf", &name, &amount)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and amount (float).");
        return NULL;
    }

    if(!G_Harvester_SetGatherSpeed(self->super.ent, name, amount)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to set the gathering speed.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyHarvesterEntity_get_do_not_transport(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *rname;
    if(!PyArg_ParseTuple(args, "s", &rname)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one arguments: resource name (string).");
        return NULL;
    }
    bool ret = G_Harvester_GetDoNotTransport(self->super.ent, rname);
    if(ret) {
        Py_RETURN_TRUE;
    }else{
        Py_RETURN_FALSE;
    }
}

static PyObject *PyHarvesterEntity_set_do_not_transport(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    PyObject *obj = NULL;

    if(!PyArg_ParseTuple(args, "sO", &name, &obj)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and setting (boolean).");
        return NULL;
    }

    bool value = PyObject_IsTrue(obj);
    G_Harvester_SetDoNotTransport(self->super.ent, name, value);
    Py_RETURN_NONE;
}

static PyObject *PyHarvesterEntity_increase_transport_priority(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a string arument (resource name).");
        return NULL;
    }

    if(G_Harvester_IncreaseTransportPrio(self->super.ent, name)) {
        Py_RETURN_TRUE;
    }else {
        Py_RETURN_FALSE;
    }
}

static PyObject *PyHarvesterEntity_decrease_transport_priority(PyHarvesterEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a string arument (resource name).");
        return NULL;
    }

    if(G_Harvester_DecreaseTransportPrio(self->super.ent, name)) {
        Py_RETURN_TRUE;
    }else {
        Py_RETURN_FALSE;
    }
}

static PyObject *PyHarvesterEntity_pickle(PyHarvesterEntityObject *self, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__pickle__", (PyObject*)&PyHarvesterEntity_type, 
        (PyObject*)self, args, kwargs);
}

static PyObject *PyHarvesterEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__unpickle__", (PyObject*)&PyHarvesterEntity_type, cls, args, kwargs);
}

static PyObject *PyHarvesterEntity_get_total_carry(PyHarvesterEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    int total = G_Harvester_GetCurrTotalCarry(self->super.ent);
    return PyLong_FromLong(total);
}

static PyObject *PyHarvesterEntity_get_transport_priority(PyHarvesterEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    const char *names[64];
    int nres = G_Harvester_GetTransportPrio(self->super.ent, ARR_SIZE(names), names);

    PyObject *ret = PyList_New(nres);
    if(!ret)
        return NULL;

    for(int i = 0; i < nres; i++) {
        PyObject *str = PyUnicode_FromString(names[i]);
        if(!str) {
            Py_DECREF(ret);
            return NULL;
        }
        PyList_SetItem(ret, i, str);
    }
    return ret;
}

static PyObject *PyHarvesterEntity_get_strategy(PyHarvesterEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    enum tstrategy strat = G_Harvester_GetStrategy(self->super.ent);
    return PyLong_FromLong(strat);
}

static int PyHarvesterEntity_set_strategy(PyHarvesterEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)
    || (PyLong_AsLong(value) > TRANSPORT_STRATEGY_GATHERING)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a pf.TRANSPORT_ enum value.");
        return -1;
    }

    G_Harvester_SetStrategy(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static PyObject *PyHarvesterEntity_get_automatic_work(PyHarvesterEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    if(view ? G_ScriptView_AutomaticWork(view, self->super.ent) 
            : G_Automation_GetAutomaticWork(self->super.ent)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static PyObject *PyHarvesterEntity_get_order_hold(PyHarvesterEntityObject *self, void *closure)
{
    return PyFloat_FromDouble(0.0);
}

static PyObject *PyHarvesterEntity_get_player_managed(PyHarvesterEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    if(view ? G_ScriptView_PlayerManaged(view, self->super.ent) 
            : G_Automation_PlayerManaged(self->super.ent)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static int PyHarvesterEntity_set_automatic_work(PyHarvesterEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }
    G_Automation_SetAutomaticWork(self->super.ent, PyObject_IsTrue(value));
    return 0;
}

static PyObject *PyHarvesterEntity_get_automatic_posts(PyHarvesterEntityObject *self, void *closure)
{
    if(G_Automation_GetAutomaticPosts(self->super.ent)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static int PyHarvesterEntity_set_automatic_posts(PyHarvesterEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }
    G_Automation_SetAutomaticPosts(self->super.ent, PyObject_IsTrue(value));
    return 0;
}

static PyObject *PyHarvesterEntity_get_mobilized(PyHarvesterEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    if(view ? G_ScriptView_Mobilized(view, self->super.ent)
            : G_Automation_GetMobilized(self->super.ent)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static int PyHarvesterEntity_set_mobilized(PyHarvesterEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }
    G_Automation_SetMobilized(self->super.ent, PyObject_IsTrue(value));
    return 0;
}

static PyObject *PyHarvesterEntity_get_home_district(PyHarvesterEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    return PyLong_FromLong(view ? G_ScriptView_HomeDistrict(view, self->super.ent)
                               : G_Automation_GetHomeDistrict(self->super.ent));
}

static int PyHarvesterEntity_set_home_district(PyHarvesterEntityObject *self, PyObject *value, void *closure)
{
    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "The home district must be a cluster ID.");
        return -1;
    }
    G_Automation_SetHomeDistrict(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static PyObject *PyHarvesterEntity_get_work_trace(PyHarvesterEntityObject *self, void *closure)
{
    struct work_step steps[32];
    int age_ms;
    size_t nsteps = G_Automation_GetTrace(self->super.ent, ARR_SIZE(steps), steps, &age_ms);

    PyObject *list = PyList_New(nsteps);
    if(!list)
        return NULL;
    for(int i = 0; i < nsteps; i++) {
        const struct work_step *step = &steps[i];
        PyObject *target = (step->target != NULL_UID) ? S_Entity_ObjForUID(step->target) : NULL;
        PyObject *tuple = Py_BuildValue("(ssssOiiiiif)", step->kind, step->verdict, step->why, 
            step->rname, target ? target : Py_None, step->need, step->workers, step->wanted, 
            step->stock, step->stock_target, step->score);
        if(!tuple) {
            Py_DECREF(list);
            return NULL;
        }
        PyList_SET_ITEM(list, i, tuple);
    }
    return Py_BuildValue("(fN)", age_ms / 1000.0f, list);
}

static PyObject *PyHarvesterEntity_get_work_events(PyHarvesterEntityObject *self, void *closure)
{
    struct work_step steps[16];
    int ages_ms[16];
    size_t nsteps = G_Automation_GetEvents(self->super.ent, ARR_SIZE(steps), steps, ages_ms);

    PyObject *list = PyList_New(nsteps);
    if(!list)
        return NULL;
    for(int i = 0; i < nsteps; i++) {
        const struct work_step *step = &steps[i];
        PyObject *target = (step->target != NULL_UID) ? S_Entity_ObjForUID(step->target) : NULL;
        PyObject *tuple = Py_BuildValue("(fsssO)", ages_ms[i] / 1000.0f, step->kind, step->why,
            step->rname, target ? target : Py_None);
        if(!tuple) {
            Py_DECREF(list);
            return NULL;
        }
        PyList_SET_ITEM(list, i, tuple);
    }
    return list;
}

static PyObject *PyHarvesterEntity_get_pinned_work(PyHarvesterEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    return PyUnicode_FromString(view ? G_ScriptView_PinnedWork(view, self->super.ent) 
                                    : G_Automation_GetPinnedWork(self->super.ent));
}

static PyObject *PyHarvesterEntity_get_queued_gather(PyHarvesterEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    const char *rname = view ? G_ScriptView_QueuedGather(view, self->super.ent)
                             : G_Harvester_QueuedGather(self->super.ent);
    if(!rname)
        Py_RETURN_NONE;
    return PyUnicode_FromString(rname);
}

static int PyHarvesterEntity_set_pinned_work(PyHarvesterEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }
    if(!value || (value != Py_None && !S_IsStr(value))) {
        PyErr_SetString(PyExc_TypeError, "Pinned work must be a resource name or None.");
        return -1;
    }
    G_Automation_SetPinnedWork(self->super.ent, value == Py_None ? "" : PyUnicode_AsUTF8(value));
    return 0;
}

static PyObject *PyHarvesterEntity_get_automatic_transport(PyHarvesterEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    uint32_t flags = view ? G_ScriptView_Flags(view, self->super.ent) : G_FlagsGet(self->super.ent);
    if(flags & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    bool on = view ? G_ScriptView_AutomaticTransport(view, self->super.ent)
                   : G_Automation_GetAutomaticTransport(self->super.ent);
    if(on) {
        Py_RETURN_TRUE;
    }else{
        Py_RETURN_FALSE;
    }
}

static int PyHarvesterEntity_set_automatic_transport(PyHarvesterEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    bool on = PyObject_IsTrue(value);
    G_Automation_SetAutomaticTransport(self->super.ent, on);
    return 0;
}

static PyObject *PyStorageSiteEntity_del(PyStorageSiteEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyStorageSiteEntity_type);
}

static PyObject *PyStorageSiteEntity_get_curr_amount(PyStorageSiteEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }

    int curr = G_StorageSite_GetCurr(self->super.ent, name);
    return PyLong_FromLong(curr);
}

static PyObject *PyStorageSiteEntity_set_curr_amount(PyStorageSiteEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    int amount;
    if(!PyArg_ParseTuple(args, "si", &name, &amount)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two argument: name (string) and amount (int).");
        return NULL;
    }

    int prev = G_StorageSite_GetCurr(self->super.ent, name);
    if(!G_StorageSite_SetCurr(self->super.ent, name, amount)) {
        char buff[256];
        pf_snprintf(buff, sizeof(buff), "Unable to set amount (%d) for resource (%s).", amount, name);
        PyErr_SetString(PyExc_RuntimeError, buff);
        return NULL;
    }

    /* Scripts make and spend resources: production, training, research */
    int faction_id = G_GetFactionID(self->super.ent);
    if(amount > prev) {
        G_StorageSite_RecordProduced(faction_id, name, amount - prev);
    }else if(amount < prev) {
        G_StorageSite_RecordConsumed(faction_id, name, prev - amount);
    }
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_get_capacity(PyStorageSiteEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }

    int cap = G_StorageSite_GetCapacity(self->super.ent, name);
    return PyLong_FromLong(cap);
}

static PyObject *PyStorageSiteEntity_get_own_capacity(PyStorageSiteEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_GetOwnCapacity(self->super.ent, name));
}

#define SS_CHECK_ALIVE(_ret)                                                    \
    do{                                                                         \
        if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {                  \
            PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity."); \
            return _ret;                                                        \
        }                                                                       \
    }while(0)

static PyObject *PyHarvesterEntity_current_job(PyHarvesterEntityObject *self)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    uint32_t flags = view ? G_ScriptView_Flags(view, self->super.ent) : G_FlagsGet(self->super.ent);
    if(flags & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }
    uint32_t src, dest;
    const char *rname;
    int state;
    if(!(view ? G_ScriptView_JobInfo(view, self->super.ent, &src, &dest, &rname, &state)
              : G_Harvester_JobInfo(self->super.ent, &src, &dest, &rname, &state)))
        Py_RETURN_NONE;

    PyObject *srcobj = (src != NULL_UID) ? S_Entity_ObjForUID(src) : NULL;
    PyObject *destobj = (dest != NULL_UID) ? S_Entity_ObjForUID(dest) : NULL;
    return Py_BuildValue("(iOOs)", state, srcobj ? srcobj : Py_None, destobj ? destobj : Py_None, 
        rname ? rname : "");
}

static PyObject *PyStorageSiteEntity_get_keep(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_GetKeep(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_loads_bound(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *rname;
    if(!PyArg_ParseTuple(args, "s", &rname)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_Harvester_LoadsBound(self->super.ent, rname));
}

static PyObject *PyStorageSiteEntity_get_suppliers(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *rname = NULL;
    if(!PyArg_ParseTuple(args, "|s", &rname)) {
        PyErr_SetString(PyExc_TypeError, "Expecting an optional resource name (string).");
        return NULL;
    }
    if(rname) {
        return PyLong_FromLong(G_StorageSite_BoundForGood(self->super.ent, rname));
    }
    return PyLong_FromLong(G_StorageSite_BoundFor(self->super.ent));
}

static PyObject *PyStorageSiteEntity_get_gatherers(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *rname = NULL;
    if(!PyArg_ParseTuple(args, "|s", &rname)) {
        PyErr_SetString(PyExc_TypeError, "Expecting an optional resource name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_Gatherers(self->super.ent, rname));
}

static PyObject *PyStorageSiteEntity_get_builders(PyStorageSiteEntityObject *self)
{
    SS_CHECK_ALIVE(NULL);
    return PyLong_FromLong(G_StorageSite_Builders(self->super.ent));
}

static PyObject *PyStorageSiteEntity_set_gatherers(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    int count;
    if(!PyArg_ParseTuple(args, "i", &count)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: count (integer).");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_set_held(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    int held;
    if(!PyArg_ParseTuple(args, "si", &name, &held)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and amount (int).");
        return NULL;
    }
    G_StorageSite_SetHeld(self->super.ent, name, held);
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_get_held(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_GetHeld(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_set_laid_up(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    int amount;
    if(!PyArg_ParseTuple(args, "si", &name, &amount)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and amount (int).");
        return NULL;
    }
    G_StorageSite_SetLaidUp(self->super.ent, name, amount);
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_get_laid_up(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_GetLaidUp(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_set_keep(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    int keep;
    if(!PyArg_ParseTuple(args, "si", &name, &keep)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and amount (int).");
        return NULL;
    }
    G_StorageSite_SetKeep(self->super.ent, name, keep);
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_record_made(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name, *icon = NULL;
    int amount;
    if(!PyArg_ParseTuple(args, "si|z", &name, &amount, &icon)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a name (string), an amount (int) and "
            "optionally an icon path (string or None).");
        return NULL;
    }
    G_StorageSite_RecordMade(self->super.ent, name, icon, amount);
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_set_note(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *icon, *text;
    const char *after_icon = NULL, *after_text = NULL;
    int warn = 0;
    if(!PyArg_ParseTuple(args, "zz|izz", &icon, &text, &warn, &after_icon, &after_text)) {
        PyErr_SetString(PyExc_TypeError, "Expecting an icon path (string or None), a text (string "
            "or None), optionally whether it warns (bool), and a second icon path and text after it.");
        return NULL;
    }
    G_StorageSite_SetNote(self->super.ent, icon, text, warn, after_icon, after_text);
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_made_per_minute(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_MadePerMinute(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_get_reserve(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_GetReserve(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_set_draw(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    PyObject *members;
    float per_min;
    int batch = 0, cap = 0;
    if(!PyArg_ParseTuple(args, "Of|ii", &members, &per_min, &batch, &cap)) {
        PyErr_SetString(PyExc_TypeError, "Expecting a resource name or a sequence of them, a rate per minute "
            "(float), an optional batch (int) and an optional cap (int).");
        return NULL;
    }

    const char *names[8];
    size_t nnames = 0;
    if(S_IsStr(members)) {
        names[nnames++] = PyUnicode_AsUTF8(members);
        G_StorageSite_SetDraw(self->super.ent, nnames, names, per_min, batch, cap);
        Py_RETURN_NONE;
    }

    PyObject *seq = PySequence_Fast(members, "Expecting a resource name or a sequence of them.");
    if(!seq)
        return NULL;
    Py_ssize_t n = PySequence_Fast_GET_SIZE(seq);
    for(Py_ssize_t i = 0; i < n && nnames < sizeof(names) / sizeof(names[0]); i++) {
        PyObject *item = PySequence_Fast_GET_ITEM(seq, i);
        if(!S_IsStr(item)) {
            Py_DECREF(seq);
            PyErr_SetString(PyExc_TypeError, "Expecting resource names (strings).");
            return NULL;
        }
        names[nnames++] = PyUnicode_AsUTF8(item);
    }
    G_StorageSite_SetDraw(self->super.ent, nnames, names, per_min, batch, cap);
    Py_DECREF(seq);
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_clear_draw(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    G_StorageSite_ClearDraw(self->super.ent, name);
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_get_draw(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyFloat_FromDouble(G_StorageSite_GetDraw(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_get_working_stock(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_WorkingStock(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_get_request(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_Request(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_minutes_of_stock(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyFloat_FromDouble(G_StorageSite_MinutesOfStock(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_get_chip(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_GetChip(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_set_chip(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    int chip;
    if(!PyArg_ParseTuple(args, "si", &name, &chip) || chip < SS_CHIP_STORE || chip > SS_CHIP_EXPORT) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and one of the pf.CHIP_ values.");
        return NULL;
    }
    G_StorageSite_SetChip(self->super.ent, name, chip);
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_get_surplus(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    return PyLong_FromLong(G_StorageSite_Surplus(self->super.ent, name));
}

static PyObject *PyStorageSiteEntity_strip_line(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    const char *line = G_StorageSite_StripLine(self->super.ent, name);
    if(!line)
        Py_RETURN_NONE;
    return PyUnicode_FromString(line);
}

static PyObject *PyStorageSiteEntity_request_status(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    int waited_ms;
    enum request_status status = G_Automation_RequestStatus(self->super.ent, name, &waited_ms);
    return Py_BuildValue("(if)", (int)status, waited_ms / 1000.0f);
}

static PyObject *PyStorageSiteEntity_request_tier(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }
    const char *tier = G_Automation_RequestTier(self->super.ent, name);
    if(!tier)
        Py_RETURN_NONE;
    return PyUnicode_FromString(tier);
}

static PyObject *PyStorageSiteEntity_output_stocked(PyStorageSiteEntityObject *self, PyObject *args)
{
    SS_CHECK_ALIVE(NULL);
    const char *name;
    int limit;
    if(!PyArg_ParseTuple(args, "si", &name, &limit)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and limit (integer).");
        return NULL;
    }
    if(G_Automation_OutputStocked(self->super.ent, name, limit))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static PyObject *PyStorageSiteEntity_get_priority(PyStorageSiteEntityObject *self, void *closure)
{
    SS_CHECK_ALIVE(NULL);
    return PyLong_FromLong(G_StorageSite_GetPriority(self->super.ent));
}

static int PyStorageSiteEntity_set_priority(PyStorageSiteEntityObject *self, PyObject *value, void *closure)
{
    SS_CHECK_ALIVE(-1);
    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "Priority must be an integer.");
        return -1;
    }
    G_StorageSite_SetPriority(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static PyObject *PyStorageSiteEntity_set_capacity(PyStorageSiteEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    int amount;

    if(!PyArg_ParseTuple(args, "si", &name, &amount)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and amount (integer).");
        return NULL;
    }

    if(!G_StorageSite_SetCapacity(self->super.ent, name, amount)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to set the resource capacity.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_get_desired(PyStorageSiteEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    if(!PyArg_ParseTuple(args, "s", &name)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: name (string).");
        return NULL;
    }

    int cap = G_StorageSite_GetDesired(self->super.ent, name);
    return PyLong_FromLong(cap);
}

static PyObject *PyStorageSiteEntity_set_desired(PyStorageSiteEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *name;
    int amount;

    if(!PyArg_ParseTuple(args, "si", &name, &amount)) {
        PyErr_SetString(PyExc_TypeError, "Expecting two arguments: name (string) and amount (integer).");
        return NULL;
    }

    if(!G_StorageSite_SetDesired(self->super.ent, name, amount)) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to set the resource capacity.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyStorageSiteEntity_get_do_not_take_land(PyStorageSiteEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    bool do_not_take = G_StorageSite_GetDoNotTakeLand(self->super.ent);
    if(do_not_take) {
        Py_RETURN_TRUE;
    }else{
        Py_RETURN_FALSE;
    }
}

static int PyStorageSiteEntity_set_do_not_take_land(PyStorageSiteEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    bool do_not_take = PyObject_IsTrue(value);
    G_StorageSite_SetDoNotTakeLand(self->super.ent, do_not_take);
    return 0;
}

static PyObject *PyStorageSiteEntity_get_do_not_take_water(PyStorageSiteEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    bool do_not_take = G_StorageSite_GetDoNotTakeWater(self->super.ent);
    if(do_not_take) {
        Py_RETURN_TRUE;
    }else{
        Py_RETURN_FALSE;
    }
}

static int PyStorageSiteEntity_set_do_not_take_water(PyStorageSiteEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    bool do_not_take = PyObject_IsTrue(value);
    G_StorageSite_SetDoNotTakeWater(self->super.ent, do_not_take);
    return 0;
}

static PyObject *PyStorageSiteEntity_get_storable(PyStorageSiteEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return NULL;
    }

    const char *names[64];
    int nres = G_StorageSite_GetStorableResources(self->super.ent, ARR_SIZE(names), names);

    PyObject *ret = PyList_New(nres);
    if(!ret)
        return NULL;

    for(int i = 0; i < nres; i++) {
        PyObject *str = PyUnicode_FromString(names[i]);
        if(!str) {
            Py_DECREF(ret);
            return NULL;
        }
        PyList_SetItem(ret, i, str);
    }
    return ret;
}

static PyObject *PyStorageSiteEntity_pickle(PyStorageSiteEntityObject *self, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__pickle__", (PyObject*)&PyStorageSiteEntity_type, 
        (PyObject*)self, args, kwargs);
}

static PyObject *PyStorageSiteEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__unpickle__", (PyObject*)&PyStorageSiteEntity_type, cls, args, kwargs);
}

static PyObject *PyMovableEntity_get_speed(PyMovableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    float speed = 0.0f;
    Move_GetMaxSpeed(self->super.ent, &speed);
    return PyFloat_FromDouble(speed);
}

static PyObject *PyMovableEntity_get_effective_speed(PyMovableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    float speed = 0.0f;
    Move_GetEffectiveSpeed(self->super.ent, &speed);
    return PyFloat_FromDouble(speed);
}

static int PyMovableEntity_set_speed(PyMovableEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!PyFloat_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Speed attribute must be a float.");
        return -1;
    }

    Move_SetMaxSpeed(self->super.ent, PyFloat_AS_DOUBLE(value));
    return 0;
}

static PyObject *PyMovableEntity_get_preferred_formation(PyMovableEntityObject *self, 
                                                         void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    enum formation_type type = Move_Formation_GetPreferred(self->super.ent);
    return PyLong_FromLong(type);
}

static int PyMovableEntity_set_preferred_formation(PyMovableEntityObject *self, 
                                                   PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)
    || PyLong_AsLong(value) < 0
    || PyLong_AsLong(value) >= FORMATION_MAX) {
        PyErr_SetString(PyExc_TypeError, "The formation type must be a valid formation "
            "type enumeration value");
        return -1;
    }

    enum formation_type type = PyLong_AsLong(value);
    uint32_t uid = self->super.ent;
    Move_Formation_SetPreferred(uid, type);
    return 0;
}

static PyObject *PyMovableEntity_move(PyMovableEntityObject *self, PyObject *args, PyObject *kwargs)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    static char *kwlist[] = {"pos", "player", "within", NULL};
    vec2_t xz_pos;
    int player = 0;
    float within = 0.0f;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "(ff)|if", kwlist, &xz_pos.x, &xz_pos.z,
        &player, &within)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple of 2 floats, an optional 'player' flag and "
            "an optional 'within' distance.");
        return NULL;
    }

    if(!G_PointInsideMap(xz_pos)) {
        PyErr_SetString(PyExc_RuntimeError, "The movement point must be within the map bounds.");
        return NULL;
    }

    /* As the player's right click: the unit drops what it was doing first */
    if(player) {
        G_Duty_End(self->super.ent, NULL);
        G_StopEntity(self->super.ent, false, true);
        G_NotifyOrderIssued(self->super.ent, true, true);
    }
    Move_SetDestWithin(self->super.ent, xz_pos, false, fmaxf(within, 0.0f));
    Py_RETURN_NONE;
}

static PyObject *PyMovableEntity_walk_idle(PyMovableEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    vec2_t xz_pos;
    if(!PyArg_ParseTuple(args, "(ff)", &xz_pos.x, &xz_pos.z)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple of 2 floats.");
        return NULL;
    }
    return PyBool_FromLong(G_Automation_WalkIdle(self->super.ent, xz_pos));
}

static PyObject *PyMovableEntity_wander(PyMovableEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    vec2_t anchor;
    float radius;
    if(!PyArg_ParseTuple(args, "(ff)f", &anchor.x, &anchor.z, &radius)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be an (x, z) tuple and a radius.");
        return NULL;
    }
    return PyBool_FromLong(Move_Wander_Start(self->super.ent, anchor, radius));
}

static PyObject *PyMovableEntity_stop_wander(PyMovableEntityObject *self)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }
    Move_Wander_Stop(self->super.ent);
    Py_RETURN_NONE;
}

static PyObject *PyMovableEntity_wander_flee(PyMovableEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    vec2_t threat;
    float seconds, speed;
    if(!PyArg_ParseTuple(args, "(ff)ff", &threat.x, &threat.z, &seconds, &speed)) {
        PyErr_SetString(PyExc_TypeError, "Arguments must be an (x, z) tuple, seconds and a speed.");
        return NULL;
    }
    return PyBool_FromLong(Move_Wander_Flee(self->super.ent, threat, seconds, speed));
}

static PyObject *PyMovableEntity_get_wandering(PyMovableEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }
    return PyBool_FromLong(Move_Wander_Active(self->super.ent));
}

static PyObject *PyMovableEntity_del(PyMovableEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyMovableEntity_type);
}

static PyObject *PyMovableEntity_pickle(PyMovableEntityObject *self, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__pickle__", (PyObject*)&PyMovableEntity_type, 
        (PyObject*)self, args, kwargs);
}

static PyObject *PyMovableEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__unpickle__", (PyObject*)&PyMovableEntity_type, cls, args, kwargs);
}

static PyObject *PyWaterEntity_del(PyWaterEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyWaterEntity_type);
}

static PyObject *PyWaterEntity_pickle(PyWaterEntityObject *self, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__pickle__", (PyObject*)&PyWaterEntity_type, 
        (PyObject*)self, args, kwargs);
}

static PyObject *PyWaterEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__unpickle__", (PyObject*)&PyWaterEntity_type, cls, args, kwargs);
}

static PyObject *PyAirEntity_del(PyAirEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyAirEntity_type);
}

static PyObject *PyAirEntity_pickle(PyAirEntityObject *self, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__pickle__", (PyObject*)&PyAirEntity_type, 
        (PyObject*)self, args, kwargs);
}

static PyObject *PyAirEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__unpickle__", (PyObject*)&PyAirEntity_type, cls, args, kwargs);
}

static PyObject *PyGarrisonEntity_garrison(PyGarrisonEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    PyGarrisonableEntityObject *garrisonable;
    if(!PyArg_ParseTuple(args, "O", &garrisonable)
    || !PyObject_IsInstance((PyObject*)garrisonable, (PyObject*)&PyGarrisonableEntity_type)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a pf.GarrisonableEntity instance.");
        return NULL;
    }

    if(!G_Garrison_Enter(garrisonable->super.ent, self->super.ent)) {
        PyErr_SetString(PyExc_TypeError, "Unable to garrison inside specified "
            "pf.GarrisonableEntity instance.");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *PyGarrisonEntity_enter_as_ingredient(PyGarrisonEntityObject *self, PyObject *args)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    PyGarrisonableEntityObject *garrisonable;
    if(!PyArg_ParseTuple(args, "O", &garrisonable)
    || !PyObject_IsInstance((PyObject*)garrisonable, (PyObject*)&PyGarrisonableEntity_type)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a pf.GarrisonableEntity instance.");
        return NULL;
    }
    if(G_FlagsGet(garrisonable->super.ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_FALSE;

    if(!G_Garrison_EnterAsIngredient(garrisonable->super.ent, self->super.ent))
        Py_RETURN_FALSE;
    Py_RETURN_TRUE;
}

static PyObject *PyGarrisonEntity_get_is_ingredient(PyGarrisonEntityObject *self, void *closure)
{
    const struct script_view *view;
    if(S_View_Read(&view) < 0)
        return NULL;
    if(view) {
        return PyBool_FromLong(G_ScriptView_IsIngredient(view, self->super.ent));
    }
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE)
        Py_RETURN_FALSE;
    if(G_Garrison_IsIngredient(self->super.ent))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static PyObject *PyGarrisonableEntity_ingredients(PyGarrisonableEntityObject *self)
{
    S_VIEW_POLLED(PyGarrisonableEntity_ingredients, self, NULL);
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot call method on zombie entity.");
        return NULL;
    }

    vec_entity_t ingredients;
    vec_entity_init(&ingredients);
    G_Garrison_GetIngredients(self->super.ent, &ingredients);

    PyObject *ret = PyList_New(0);
    if(!ret)
        goto out;

    for(int i = 0; i < vec_size(&ingredients); i++) {
        PyObject *obj = S_Entity_ObjForUID(vec_AT(&ingredients, i));
        if(!obj)
            continue;
        if(0 != PyList_Append(ret, obj)) {
            Py_CLEAR(ret);
            goto out;
        }
    }
out:
    vec_entity_destroy(&ingredients);
    return ret;
}

static PyObject *PyGarrisonableEntity_set_wants_ingredient(PyGarrisonableEntityObject *self, PyObject *args)
{
    int wants;
    if(!PyArg_ParseTuple(args, "i", &wants)) {
        PyErr_SetString(PyExc_TypeError, "Expecting one argument: whether it wants an ingredient (bool).");
        return NULL;
    }
    if(!(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE)) {
        G_Garrison_SetWantsIngredient(self->super.ent, wants);
    }
    Py_RETURN_NONE;
}

static PyObject *PyGarrisonableEntity_eject_ingredient(PyGarrisonableEntityObject *self, PyObject *args)
{
    PyEntityObject *unit;
    if(!PyArg_ParseTuple(args, "O!", &PyEntity_type, &unit)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a pf.Entity instance.");
        return NULL;
    }
    if((G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE)
    || (G_FlagsGet(unit->ent) & ENTITY_FLAG_ZOMBIE)
    || !G_Garrison_IsIngredient(unit->ent))
        Py_RETURN_FALSE;

    vec2_t pos = G_Pos_GetXZ(self->super.ent);
    if(!G_Garrison_Evict(self->super.ent, unit->ent, pos))
        Py_RETURN_FALSE;
    Py_RETURN_TRUE;
}

static PyObject *PyGarrisonEntity_del(PyGarrisonEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyGarrisonEntity_type);
}

static PyObject *PyGarrisonEntity_pickle(PyGarrisonEntityObject *self, PyObject *args, 
                                         PyObject *kwargs)
{
    return s_call_super_method("__pickle__", (PyObject*)&PyGarrisonEntity_type, 
        (PyObject*)self, args, kwargs);
}

static PyObject *PyGarrisonEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__unpickle__", (PyObject*)&PyGarrisonEntity_type, 
        cls, args, kwargs);
}

static PyObject *PyGarrisonEntity_get_garrison_capacity(PyGarrisonEntityObject *self, 
                                                        void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    int capacity = G_Garrison_GetCapacityConsumed(self->super.ent);
    return PyLong_FromLong(capacity);
}

static int PyGarrisonEntity_set_garrison_capacity(PyGarrisonEntityObject *self, 
                                                  PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "Attribute must be an integer.");
        return -1;
    }

    G_Garrison_SetCapacityConsumed(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static PyObject *PyGarrisonableEntity_del(PyGarrisonableEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyGarrisonableEntity_type);
}

static PyObject *PyGarrisonableEntity_pickle(PyGarrisonableEntityObject *self, PyObject *args, 
                                             PyObject *kwargs)
{
    return s_call_super_method("__pickle__", (PyObject*)&PyGarrisonableEntity_type, 
        (PyObject*)self, args, kwargs);
}

static PyObject *PyGarrisonableEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__unpickle__", (PyObject*)&PyGarrisonableEntity_type, 
        cls, args, kwargs);
}

static PyObject *PyGarrisonableEntity_get_capacity(PyGarrisonableEntityObject *self, 
                                                   void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    int capacity = G_Garrison_GetGarrisonableCapacity(self->super.ent);
    return PyLong_FromLong(capacity);
}

static int PyGarrisonableEntity_set_capacity(PyGarrisonableEntityObject *self, 
                                             PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "Attribute must be an integer.");
        return -1;
    }

    G_Garrison_SetGarrisonableCapacity(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static PyObject *PyGarrisonableEntity_get_current(PyGarrisonableEntityObject *self,
                                                  void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    int current = G_Garrison_GetCurrentGarrisoned(self->super.ent);
    return PyLong_FromLong(current);
}

static PyObject *PyPopulationContributorEntity_del(PyPopulationContributorEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyPopulationContributorEntity_type);
}

static PyObject *PyPopulationContributorEntity_pickle(PyPopulationContributorEntityObject *self,
                                                      PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__pickle__", (PyObject*)&PyPopulationContributorEntity_type,
        (PyObject*)self, args, kwargs);
}

static PyObject *PyPopulationContributorEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    return s_call_super_method("__unpickle__", (PyObject*)&PyPopulationContributorEntity_type,
        cls, args, kwargs);
}

static PyObject *PyPopulationLimitContributorEntity_del(PyPopulationLimitContributorEntityObject *self)
{
    return s_super_del((PyObject*)self, &PyPopulationLimitContributorEntity_type);
}

static int PyPopulationLimitContributorEntity_init(PyPopulationLimitContributorEntityObject *self,
                                                   PyObject *args, PyObject *kwds)
{
    PyObject *limit;

    if(!kwds || ((limit = PyDict_GetItemString(kwds, "population_limit")) == NULL)) {
        PyErr_SetString(PyExc_TypeError,
            "'population_limit' keyword argument required for initializing pf.PopulationLimitContributorEntity types.");
        return -1;
    }

    if(!S_IsInt(limit)) {
        PyErr_SetString(PyExc_TypeError, "'population_limit' keyword argument must be an integer.");
        return -1;
    }

    G_Population_SetEntityLimit(self->super.ent, PyLong_AsLong(limit));

    PyObject *ret = s_call_super_method("__init__",
        (PyObject*)&PyPopulationLimitContributorEntity_type, (PyObject*)self, args, kwds);
    if(!ret)
        return -1;
    Py_DECREF(ret);
    return 0;
}

static PyObject *PyPopulationLimitContributorEntity_pickle(PyPopulationLimitContributorEntityObject *self,
                                                           PyObject *args, PyObject *kwargs)
{
    PyObject *ret = s_call_super_pickle((PyObject*)&PyPopulationLimitContributorEntity_type, 
        (PyObject*)self, args, kwargs);
    if(!ret)
        return NULL;

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_stream);
    CHK_TRUE(SDL_RWwrite(stream, PyBytes_AS_STRING(ret), PyBytes_GET_SIZE(ret), 1), fail_stream);

    if(!(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE)) {

        PyObject *limit = PyLong_FromLong(G_Population_GetEntityLimit(self->super.ent));
        CHK_TRUE(limit, fail_pickle);
        bool status = S_PickleObjgraph(limit, stream);
        Py_DECREF(limit);
        CHK_TRUE(status, fail_pickle);
    }

    Py_DECREF(ret);
    ret = PyBytes_FromStringAndSize(PFSDL_VectorRWOpsRaw(stream), SDL_RWsize(stream));
    SDL_RWclose(stream);
    return ret;

fail_pickle:
    SDL_RWclose(stream);
fail_stream:
    Py_XDECREF(ret);
    PyErr_SetString(PyExc_RuntimeError, "Unable to pickle pf.PopulationLimitContributorEntity state");
    return NULL;
}

static PyObject *PyPopulationLimitContributorEntity_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    char tmp;
    PyObject *ret = NULL;

    PyObject *tuple = s_call_super_unpickle((PyObject*)&PyPopulationLimitContributorEntity_type, cls, args, kwargs);
    if(!tuple)
        return NULL;

    PyObject *ent;
    int nread;
    if(!PyArg_ParseTuple(tuple, "Oi", &ent, &nread)) {
        Py_DECREF(tuple);
        return NULL;
    }
    Py_INCREF(ent);
    Py_DECREF(tuple);

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_stream);

    PyObject *str = PyTuple_GET_ITEM(args, 0); /* borrowed */
    CHK_TRUE(SDL_RWwrite(stream, PyBytes_AS_STRING(str), PyBytes_GET_SIZE(str), 1), fail_unpickle);
    PyObject *limit = NULL;

    if(!(G_FlagsGet(((PyPopulationLimitContributorEntityObject*)ent)->super.ent) & ENTITY_FLAG_ZOMBIE)) {

        SDL_RWseek(stream, nread, RW_SEEK_SET);
        limit = S_UnpickleObjgraph(stream);
        SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */
        CHK_TRUE(limit, fail_unpickle);
        CHK_TRUE(S_IsInt(limit), fail_parse);

        nread = SDL_RWseek(stream, 0, RW_SEEK_CUR);
        G_Population_SetEntityLimit(((PyPopulationLimitContributorEntityObject*)ent)->super.ent,
            PyLong_AsLong(limit));
    }

    ret = Py_BuildValue("Oi", ent, nread);

fail_parse:
    Py_XDECREF(limit);
fail_unpickle:
    SDL_RWclose(stream);
fail_stream:
    Py_DECREF(ent);
    if(!ret && !PyErr_Occurred()) {
        PyErr_SetString(PyExc_RuntimeError, "Unable to unpickle pf.PopulationLimitContributorEntity state");
    }
    return ret;
}

static PyObject *PyPopulationLimitContributorEntity_get_limit(
    PyPopulationLimitContributorEntityObject *self, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot get attribute of zombie entity.");
        return NULL;
    }

    int limit = G_Population_GetEntityLimit(self->super.ent);
    return PyLong_FromLong(limit);
}

static int PyPopulationLimitContributorEntity_set_limit(
    PyPopulationLimitContributorEntityObject *self, PyObject *value, void *closure)
{
    if(G_FlagsGet(self->super.ent) & ENTITY_FLAG_ZOMBIE) {
        PyErr_SetString(PyExc_RuntimeError, "Cannot set attribute of zombie entity.");
        return -1;
    }

    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "Attribute must be an integer.");
        return -1;
    }

    G_Population_SetEntityLimit(self->super.ent, PyLong_AsLong(value));
    return 0;
}

static PyObject *s_obj_from_attr(const struct attr *attr)
{
    switch(attr->type){
    case TYPE_STRING:   return Py_BuildValue("s", attr->val.as_string);
    case TYPE_FLOAT:    return Py_BuildValue("f", attr->val.as_float);
    case TYPE_INT:      return Py_BuildValue("i", attr->val.as_int);
    case TYPE_VEC3:     return Py_BuildValue("(f,f,f)", attr->val.as_vec3.x, attr->val.as_vec3.y, attr->val.as_vec3.z);
    case TYPE_QUAT:     return Py_BuildValue("(f,f,f,f)", 
                               attr->val.as_quat.x, attr->val.as_quat.y, attr->val.as_quat.z, attr->val.as_quat.w);
    case TYPE_BOOL:     return Py_BuildValue("i", attr->val.as_bool);
    default: assert(0); return NULL;
    }
}

static PyObject *s_tuple_from_attr_vec(const vec_attr_t *attr_vec)
{
    PyObject *ret = PyTuple_New(vec_size(attr_vec));
    if(!ret)
        return NULL;

    for(int i = 0; i < vec_size(attr_vec); i++) {
        PyTuple_SetItem(ret, i, s_obj_from_attr(&vec_AT(attr_vec, i)));
    }

    return ret;
}

static PyObject *s_entity_from_atts(const char *path, const char *name, 
                                    const khash_t(attr) *attr_table, uint32_t extra_flags)
{
    PyObject *ret;

    char copy[256];
    if(strlen(path) >= sizeof(copy)) 
        return NULL;
    strcpy(copy, path);
    char *end = copy + strlen(path);
    assert(*end == '\0');
    while(end > copy && *end != '/')
        end--;
    if(end == copy)
        return NULL;
    *end = '\0';
    const char *filename = end + 1;

    khiter_t k = kh_get(attr, attr_table, "animated");
    if(k == kh_end(attr_table))
        return NULL;
    bool anim = kh_value(attr_table, k).val.as_bool;

    PyObject *args = PyTuple_New(anim ? 4 : 3);
    if(!args)
        return NULL;

    PyTuple_SetItem(args, 0, PyUnicode_FromString(copy));
    PyTuple_SetItem(args, 1, PyUnicode_FromString(filename));
    PyTuple_SetItem(args, 2, PyUnicode_FromString(name));

    PyObject *kwargs = Py_BuildValue("{s:I}", "__extra_flags__", extra_flags);
    if(!kwargs || !PyTuple_GET_ITEM(args, 0) || !PyTuple_GET_ITEM(args, 1) 
    || !PyTuple_GET_ITEM(args, 2)) {
        Py_XDECREF(kwargs);
        Py_DECREF(args);
        return NULL;
    }

    if((k = kh_get(attr, attr_table, "position")) != kh_end(attr_table)) {
        vec3_t pos = kh_value(attr_table, k).val.as_vec3;
        PyObject *posobj = Py_BuildValue("fff", pos.x, pos.y, pos.z);
        if(!posobj) {
            Py_DECREF(args);
            Py_DECREF(kwargs);
            return NULL;
        }
        PyDict_SetItemString(kwargs, "pos", posobj);
        Py_DECREF(posobj);
    }

    if(anim) {
        PyObject *idle_clip;
        k = kh_get(attr, attr_table, "idle_clip");

        if(k == kh_end(attr_table) || !(idle_clip = s_obj_from_attr(&kh_value(attr_table, k)))) {
            Py_DECREF(args);
            Py_DECREF(kwargs);
            return NULL;
        }

        PyDict_SetItemString(kwargs, "idle_clip", idle_clip);
        Py_DECREF(idle_clip);
        ret = PyObject_Call((PyObject*)&PyAnimEntity_type, args, kwargs);
    }else{
        ret = PyObject_Call((PyObject*)&PyEntity_type, args, kwargs);
    }

    Py_DECREF(kwargs);
    Py_DECREF(args);
    return ret;
}

static PyObject *s_new_custom_class(const char *name, const vec_attr_t *construct_args, 
                                    const khash_t(attr) *attr_table, uint32_t extra_flags)
{
    PyObject *ret = NULL;
    PyObject *sys_mod_dict = PyImport_GetModuleDict();
    PyObject *modules = PyMapping_Values(sys_mod_dict);
    PyObject *class = NULL;
    for(int i = 0; i < PyList_Size(modules); i++) {
        if(PyObject_HasAttrString(PyList_GetItem(modules, i), name)) {
            class = PyObject_GetAttrString(PyList_GetItem(modules, i), name);
            break;
        }
    }
    Py_DECREF(modules);
    if(!class) {
        /* A soft error: a script may load a scene without importing every class
         * it names, and the plain entity below stands in for it.
         */
        printf("[IMPORT] Unable to find class %s\n", name);
        return NULL;
    }
    if(!PyType_Check(class)) {
        char buff[256];
        pf_snprintf(buff, sizeof(buff), "%s is not a 'type' instance", name);
        Py_DECREF(class);
        return NULL;
    }

    PyObject *args = s_tuple_from_attr_vec(construct_args);
    if(!args)
        goto fail_args;

    PyObject *kwargs = Py_BuildValue("{s:I}", "__extra_flags__", extra_flags);
    if(!kwargs)
        goto fail_kwargs;

    khiter_t k;
    if((k = kh_get(attr, attr_table, "position")) != kh_end(attr_table)) {
        vec3_t pos = kh_value(attr_table, k).val.as_vec3;
        PyObject *posobj = Py_BuildValue("fff", pos.x, pos.y, pos.z);
        if(!posobj)
            goto fail_pos;
        PyDict_SetItemString(kwargs, "pos", posobj);
        Py_DECREF(posobj);
    }

    PyTypeObject *tp_class = (PyTypeObject*)class;
    ret = tp_class->tp_new(tp_class, args, kwargs);
    if(ret) {
        int status = tp_class->tp_init(ret, args, NULL);
        if(status) {
            Py_CLEAR(ret);
        }
    }

fail_pos:
    Py_DECREF(kwargs);
fail_kwargs:
    Py_DECREF(args);
fail_args:
    Py_DECREF(class);

    return ret;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void S_Entity_PyRegister(PyObject *module)
{
    if(PyType_Ready(&PyEntity_type) < 0)
        Py_FatalError("Can't initialize pf.Entity type");
    Py_INCREF(&PyEntity_type);
    PyModule_AddObject(module, "Entity", (PyObject*)&PyEntity_type);

    if(PyType_Ready(&PyAnimEntity_type) < 0)
        Py_FatalError("Can't initialize pf.AnimEntity type");
    Py_INCREF(&PyAnimEntity_type);
    PyModule_AddObject(module, "AnimEntity", (PyObject*)&PyAnimEntity_type);

    if(PyType_Ready(&PyCombatableEntity_type) < 0)
        Py_FatalError("Can't initialize pf.CombatableEntity type");
    Py_INCREF(&PyCombatableEntity_type);
    PyModule_AddObject(module, "CombatableEntity", (PyObject*)&PyCombatableEntity_type);

    if(PyType_Ready(&PyBuildableEntity_type) < 0)
        Py_FatalError("Can't initialize pf.BuildableEntity type");
    Py_INCREF(&PyBuildableEntity_type);
    PyModule_AddObject(module, "BuildableEntity", (PyObject*)&PyBuildableEntity_type);

    if(PyType_Ready(&PyBuilderEntity_type) < 0)
        Py_FatalError("Can't initialize pf.BuilderEntity type");
    Py_INCREF(&PyBuilderEntity_type);
    PyModule_AddObject(module, "BuilderEntity", (PyObject*)&PyBuilderEntity_type);

    if(PyType_Ready(&PyResourceEntity_type) < 0)
        Py_FatalError("Can't initialize pf.ResourceEntity type");
    Py_INCREF(&PyResourceEntity_type);
    PyModule_AddObject(module, "ResourceEntity", (PyObject*)&PyResourceEntity_type);

    if(PyType_Ready(&PyHarvesterEntity_type) < 0)
        Py_FatalError("Can't initialize pf.HarvesterEntity type");
    Py_INCREF(&PyHarvesterEntity_type);
    PyModule_AddObject(module, "HarvesterEntity", (PyObject*)&PyHarvesterEntity_type);

    if(PyType_Ready(&PyStorageSiteEntity_type) < 0)
        Py_FatalError("Can't initialize pf.StorageSiteEntity type");
    Py_INCREF(&PyStorageSiteEntity_type);
    PyModule_AddObject(module, "StorageSiteEntity", (PyObject*)&PyStorageSiteEntity_type);

    if(PyType_Ready(&PyMovableEntity_type) < 0)
        Py_FatalError("Can't initialize pf.MovableEntity type");
    Py_INCREF(&PyMovableEntity_type);
    PyModule_AddObject(module, "MovableEntity", (PyObject*)&PyMovableEntity_type);

    if(PyType_Ready(&PyWaterEntity_type) < 0)
        Py_FatalError("Can't initialize pf.WaterEntity type");
    Py_INCREF(&PyWaterEntity_type);
    PyModule_AddObject(module, "WaterEntity", (PyObject*)&PyWaterEntity_type);

    if(PyType_Ready(&PyAirEntity_type) < 0)
        Py_FatalError("Can't initialize pf.AirEntity type");
    Py_INCREF(&PyAirEntity_type);
    PyModule_AddObject(module, "AirEntity", (PyObject*)&PyAirEntity_type);

    if(PyType_Ready(&PyGarrisonEntity_type) < 0)
        Py_FatalError("Can't initialize pf.GarrisonEntity type");
    Py_INCREF(&PyGarrisonEntity_type);
    PyModule_AddObject(module, "GarrisonEntity", (PyObject*)&PyGarrisonEntity_type);

    if(PyType_Ready(&PyGarrisonableEntity_type) < 0)
        Py_FatalError("Can't initialize pf.GarrisonableEntity type");
    Py_INCREF(&PyGarrisonableEntity_type);
    PyModule_AddObject(module, "GarrisonableEntity", (PyObject*)&PyGarrisonableEntity_type);

    if(PyType_Ready(&PyPopulationContributorEntity_type) < 0)
        Py_FatalError("Can't initialize pf.PopulationContributorEntity type");
    Py_INCREF(&PyPopulationContributorEntity_type);
    PyModule_AddObject(module, "PopulationContributorEntity",
        (PyObject*)&PyPopulationContributorEntity_type);

    if(PyType_Ready(&PyPopulationLimitContributorEntity_type) < 0)
        Py_FatalError("Can't initialize pf.PopulationLimitContributorEntity type");
    Py_INCREF(&PyPopulationLimitContributorEntity_type);
    PyModule_AddObject(module, "PopulationLimitContributorEntity",
        (PyObject*)&PyPopulationLimitContributorEntity_type);
}

bool S_Entity_Init(void)
{
    s_loaded = PyList_New(0);
    if(!s_loaded)
        return false;

    s_uid_pyobj_table = kh_init(PyObject);
    if(!s_uid_pyobj_table) {
        Py_DECREF(s_loaded);
        return false;
    }

    if(!s_script_info && !(s_script_info = kh_init(sinfo))) {
        kh_destroy(PyObject, s_uid_pyobj_table);
        Py_DECREF(s_loaded);
        return false;
    }
    return true;
}

void S_Entity_Clear(void)
{
    Py_CLEAR(s_loaded);
    for(int i = 0; i < ARR_SIZE(s_duty_kind_names); i++)
        Py_CLEAR(s_duty_kind_names[i]);
    for(int i = 0; i < ARR_SIZE(s_duty_by_names); i++)
        Py_CLEAR(s_duty_by_names[i]);
}

void S_Entity_Shutdown(void)
{
    kh_destroy(PyObject, s_uid_pyobj_table);
    kh_destroy(sinfo, s_script_info);
    s_script_info = NULL;
}

void S_Entity_ReleaseUID(uint32_t uid)
{
    khiter_t k = kh_get(sinfo, s_script_info, uid);
    if(k != kh_end(s_script_info))
        kh_del(sinfo, s_script_info, k);

    /* Fully remove the entity from the simulation at the end of the frame 
     * instead of immediately. This approach guarantees that an entity will 
     * never disappear from the simulation until the whole session loading 
     * process is completed, This is a nice property which allows us to 
     * skip handling this edge case elsewhere. 
     */
    G_DeferredRemove(uid);
}

bool S_Entity_ScriptInfo(uint32_t uid, uint64_t *out_type_id, int *out_formation_priority)
{
    if(!s_script_info)
        return false;
    khiter_t k = kh_get(sinfo, s_script_info, uid);
    if(k == kh_end(s_script_info))
        return false;
    *out_type_id = kh_value(s_script_info, k).type_id;
    *out_formation_priority = kh_value(s_script_info, k).formation_priority;
    return true;
}

bool S_Entity_Check(PyObject *obj)
{
    return PyObject_IsInstance(obj, (PyObject*)&PyEntity_type);
}

struct fwd_S_Entity_UIDForObj{
    script_opaque_t obj;
    uint32_t *out;
    bool ret;
};

static void fwd_S_Entity_UIDForObj_thunk(void *arg)
{
    struct fwd_S_Entity_UIDForObj *a = arg;
    a->ret = S_Entity_UIDForObj(a->obj, a->out);
}

bool S_Entity_UIDForObj(script_opaque_t obj, uint32_t *out)
{
    if(ST_OFF_SCRIPT()) {
        struct fwd_S_Entity_UIDForObj call = {obj, out};
        S_Thread_Query(fwd_S_Entity_UIDForObj_thunk, &call);
        return call.ret;
    }
    if(!PyObject_IsInstance(obj, (PyObject*)&PyEntity_type))
        return false;

    *out = ((PyEntityObject*)obj)->ent;
    return true;
}

struct fwd_S_Entity_TypeID{
    script_opaque_t obj;
    uint64_t ret;
};

static void fwd_S_Entity_TypeID_thunk(void *arg)
{
    struct fwd_S_Entity_TypeID *a = arg;
    a->ret = S_Entity_TypeID(a->obj);
}

uint64_t S_Entity_TypeID(script_opaque_t obj)
{
    if(ST_OFF_SCRIPT()) {
        struct fwd_S_Entity_TypeID call = {obj};
        S_Thread_Query(fwd_S_Entity_TypeID_thunk, &call);
        return call.ret;
    }
    return class_type_id(((PyObject*)obj)->ob_type);
}

struct fwd_S_Entity_ObjForUID{
    uint32_t uid;
    script_opaque_t ret;
};

static void fwd_S_Entity_ObjForUID_thunk(void *arg)
{
    struct fwd_S_Entity_ObjForUID *a = arg;
    a->ret = S_Entity_ObjForUID(a->uid);
}

script_opaque_t S_Entity_ObjForUID(uint32_t uid)
{
    if(ST_OFF_SCRIPT()) {
        struct fwd_S_Entity_ObjForUID call = {uid};
        S_Thread_Query(fwd_S_Entity_ObjForUID_thunk, &call);
        return call.ret;
    }
    khiter_t k = kh_get(PyObject, s_uid_pyobj_table, uid);
    if(k == kh_end(s_uid_pyobj_table))
        return NULL;

    return kh_value(s_uid_pyobj_table, k);
}

struct fwd_S_Entity_ObjFromAtts{
    const char *path;
    const char *name;
    const khash_t(attr) *attr_table;
    const vec_attr_t *construct_args;
    script_opaque_t ret;
};

static void fwd_S_Entity_ObjFromAtts_thunk(void *arg)
{
    struct fwd_S_Entity_ObjFromAtts *a = arg;
    a->ret = S_Entity_ObjFromAtts(a->path, a->name, a->attr_table, a->construct_args);
}

script_opaque_t S_Entity_ObjFromAtts(const char *path, const char *name,
                                     const khash_t(attr) *attr_table, 
                                     const vec_attr_t *construct_args)
{
    if(ST_OFF_SCRIPT()) {
        struct fwd_S_Entity_ObjFromAtts call = {path, name, attr_table, construct_args};
        S_Thread_Call(fwd_S_Entity_ObjFromAtts_thunk, &call);
        return call.ret;
    }
    khiter_t k;
    PyObject *ret = NULL;
    uint32_t extra_flags = 0;

    if(((k = kh_get(attr, attr_table, "static")) != kh_end(attr_table))
    && !kh_value(attr_table, k).val.as_bool) {
        extra_flags |= ENTITY_FLAG_MOVABLE;
    }

    /* First, attempt to make an instance of the custom class specified in the 
     * attributes dictionary, if the key is present. */
    if((k = kh_get(attr, attr_table, "class")) != kh_end(attr_table)) {

        const char *cls = kh_value(attr_table, k).val.as_string;
        ret = s_new_custom_class(cls, construct_args, attr_table, extra_flags);

        if(PyErr_Occurred()) {
            PyObject *exc = PyErr_GetRaisedException();
            PyObject *repr = PyObject_Repr(exc);
            printf("[IMPORT] Unable to make %s instance: %s\n", cls, S_StrOr(repr, "?"));
            Py_XDECREF(repr);
            PyErr_SetRaisedException(exc);
            /* The substitute below is a bare entity, missing everything the scripts
             * expect of the class, so the first symptom would otherwise show up much
             * later and somewhere unrelated. Report it where it happened.
             */
            S_ShowLastError();
        }
    }

    /* If we could not make a custom class, fall back to instantiating a basic entity */
    if(!ret) {
        ret = s_entity_from_atts(path, name, attr_table, extra_flags); 
    }

    if(!ret){
        return NULL;
    }
    uint32_t ent = ((PyEntityObject*)ret)->ent;

    if((k = kh_get(attr, attr_table, "collision")) != kh_end(attr_table)) {
        if(kh_value(attr_table, k).val.as_bool) {
            G_FlagsSet(ent, G_FlagsGet(ent) | ENTITY_FLAG_COLLISION);
        }else{
            G_FlagsSet(ent, G_FlagsGet(ent) & ~ENTITY_FLAG_COLLISION);
        }
    }

    if(PyObject_IsInstance(ret, (PyObject*)&PyBuildableEntity_type)) {
        G_Building_Mark(ent);
        G_Building_Found(ent, true);
        G_Building_Supply(ent);
    }

    const char *attrs[][2] = {
        {"selection_radius",    "selection_radius"  },
        {"pos",                 "position"          },
        {"scale",               "scale"             },
        {"rotation",            "rotation"          },
        {"selectable",          "selectable"        },
        {"faction_id",          "faction_id"        },
        {"vision_range",        "vision_range"      },
        {"hp",                  "hp"                },
    };

    for(int i = 0; i < ARR_SIZE(attrs); i++) {

        const char *ent_attr = attrs[i][0];
        const char *scene_attr = attrs[i][1];

        if(PyObject_HasAttrString(ret, ent_attr) 
        && ((k = kh_get(attr, attr_table, scene_attr)) != kh_end(attr_table))) {

            PyObject *val = s_obj_from_attr(&kh_value(attr_table, k));
            if(val) {
                PyObject_SetAttrString(ret, ent_attr, val);
                PyErr_Clear();
            }
            Py_XDECREF(val);
        }
    }

    /* Must do this step after setting the scale, as that will impact which
     * tiles 'under' the building model get updated.
     */
    if(PyObject_IsInstance(ret, (PyObject*)&PyBuildableEntity_type)) {
        G_Building_Complete(ent);
    }

    PyList_Append(s_loaded, ret);
    Py_DECREF(ret);
    return ret;
}

PyObject *S_Entity_GetLoaded(void)
{
    PyObject *ret = s_loaded;
    if(!ret)
        return NULL;

    s_loaded = PyList_New(0);
    assert(s_loaded);
    
    return ret;
}

