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
#define MEM_FILE_SUB MEM_SUB_SCRIPT_CAMERA

#include "py_camera.h"
#include "py_compat.h"
#include "script_thread.h"
#include "py_pickle.h"
#include "public/script.h"
#include "../camera/public/camera.h"
#include "../camera/public/cam_pan.h"
#include "../config.h"
#include "../entity.h"
#include "../lib/public/pf_math.h"
#include "../map/public/map.h"
#include "../lib/public/SDL_vec_rwops.h"
#include "../lib/public/pf_string.h"
#include "../game/public/game.h"

#include "../perf/public/mem.h"

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_CAMERA)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_CAMERA)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_SCRIPT, MEM_SUB_SCRIPT_CAMERA)

#define CAM_DEFAULT_SPEED   (0.20f)
#define CAM_DEFAULT_SENS    (0.05f)

#define CHK_TRUE(_pred, _label) do{ if(!(_pred)) goto _label; }while(0)

#define MAX_PAN_POINTS      (4096)
#define MIN_PAN_MS          (1.0f)
#define MAX_PAN_MS          (24.0f * 60.0f * 60.0f * 1000.0f)


typedef struct {
    PyObject_HEAD
    struct camera *cam;
    enum cam_mode  mode;
    const char    *name;
}PyCameraObject;

static PyObject *PyCamera_new(PyTypeObject *type, PyObject *args, PyObject *kwds);
static void      PyCamera_dealloc(PyCameraObject *self);
static int       PyCamera_init(PyCameraObject *self, PyObject *args, PyObject *kwds);

static PyObject *PyCamera_center_over_location(PyCameraObject *self, PyObject *args);
static PyObject *PyCamera_pan(PyCameraObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyCamera_stop_pan(PyCameraObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyCamera_pickle(PyCameraObject *self, PyObject *args, PyObject *kwargs);
static PyObject *PyCamera_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs);

static PyObject *PyCamera_get_panning(PyCameraObject *self, void *closure);
static PyObject *PyCamera_get_mode(PyCameraObject *self, void *closure);
static PyObject *PyCamera_get_name(PyCameraObject *self, void *closure);
static int       PyCamera_set_name(PyCameraObject *self, PyObject *value, void *closure);
static PyObject *PyCamera_get_pos(PyCameraObject *self, void *closure);
static int       PyCamera_set_pos(PyCameraObject *self, PyObject *value, void *closure);
static PyObject *PyCamera_get_dir(PyCameraObject *self, void *closure);
static PyObject *PyCamera_get_pitch(PyCameraObject *self, void *closure);
static int       PyCamera_set_pitch(PyCameraObject *self, PyObject *value, void *closure);
static PyObject *PyCamera_get_yaw(PyCameraObject *self, void *closure);
static int       PyCamera_set_yaw(PyCameraObject *self, PyObject *value, void *closure);
static PyObject *PyCamera_get_speed(PyCameraObject *self, void *closure);
static int       PyCamera_set_speed(PyCameraObject *self, PyObject *value, void *closure);
static PyObject *PyCamera_get_sensitivity(PyCameraObject *self, void *closure);
static int       PyCamera_set_sensitivity(PyCameraObject *self, PyObject *value, void *closure);
static PyObject *PyCamera_get_projection_mode(PyCameraObject *self, void *closure);
static int       PyCamera_set_projection_mode(PyCameraObject *self, PyObject *value, void *closure);
static PyObject *PyCamera_get_draw_distance(PyCameraObject *self, void *closure);
static int       PyCamera_set_draw_distance(PyCameraObject *self, PyObject *value, void *closure);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static PyObject *s_active_cam = NULL;
static PyObject *s_loaded;

static PyMethodDef PyCamera_methods[] = {
    {"center_over_location", 
    (PyCFunction)PyCamera_center_over_location, METH_VARARGS,
    "Position the camera over the specified (X, Z) map location, by only shifting it in the XZ plane."},

    {"pan", 
    (PyCFunction)PyCamera_pan, METH_VARARGS | METH_KEYWORDS,
    "Move the active camera smoothly from where it is through 'points'. It must be in the "
    "pf.CAM_MODE_FREE mode. A point is a pf.Camera or a (position, pitch, yaw) tuple. Either give "
    "the 'duration' of the whole pan in milliseconds, which the legs share by their lengths, or "
    "make 'points' a list of (point, milliseconds) tuples. With 'look_at', an entity or a position, "
    "the camera keeps facing it, and there may be no points at all. With 'follow', an entity, the "
    "positions are (right, up, front) offsets from it as it goes, and a yaw of 0 is the way it is "
    "headed. With 'ease' (the default) the camera starts and ends at rest and turns to what it looks "
    "at; without it, it is already moving and looking. Returns the pan's ID. An "
    "EVENT_CAMERA_PAN_FINISHED event is raised at the end with a tuple of the ID and whether the "
    "pan reached its last point. A pan under way is stopped."},

    {"stop_pan", 
    (PyCFunction)PyCamera_stop_pan, METH_VARARGS | METH_KEYWORDS,
    "Stop the camera's pan where it is, or at its last point if 'finish' is True. Does nothing "
    "if the camera is not panning."},

    {"__pickle__", 
    (PyCFunction)PyCamera_pickle, METH_VARARGS | METH_KEYWORDS,
    "Serialize a Permafrost Engine camera object to a string."},

    {"__unpickle__", 
    (PyCFunction)PyCamera_unpickle, METH_VARARGS | METH_KEYWORDS | METH_CLASS,
    "Create a new pf.Camera instance from a string earlier returned from a __pickle__ method."
    "Returns a tuple of the new instance and the number of bytes consumed from the stream."},

    {NULL}  /* Sentinel */
};

static PyGetSetDef PyCamera_getset[] = {
    {"mode",
    (getter)PyCamera_get_mode, NULL,
    "The mode determines which controller is installed when the camera is activated. "
    "Can be one of pf.CAM_MODE_RTS, pf.CAM_MODE_FPS, pf.CAM_MODE_FREE",
    NULL},
    {"panning",
    (getter)PyCamera_get_panning, NULL,
    "The ID of the pan the camera is making, or None.",
    NULL},
    {"name",
    (getter)PyCamera_get_name, (setter)PyCamera_set_name,
    "The user-provided name string for the camera.", 
    NULL},
    {"position",
    (getter)PyCamera_get_pos, (setter)PyCamera_set_pos,
    "The current worldspace position of the camera", 
    NULL},
    {"direction",
    (getter)PyCamera_get_dir, NULL,
    "The current worldspace direction of the camera", 
    NULL},
    {"pitch",
    (getter)PyCamera_get_pitch, (setter)PyCamera_set_pitch,
    "The camera's pitch (in degrees)", 
    NULL},
    {"yaw",
    (getter)PyCamera_get_yaw, (setter)PyCamera_set_yaw,
    "The camera's yaw (in degrees)",
    NULL},
    {"speed",
    (getter)PyCamera_get_speed, (setter)PyCamera_set_speed,
    "The camera's speed (in OpenGL units / ms)",
    NULL},
    {"sensitivity",
    (getter)PyCamera_get_sensitivity, (setter)PyCamera_set_sensitivity,
    "The camera's sensitivity (how fast direction can be changed)",
    NULL},
    {"projection_mode",
    (getter)PyCamera_get_projection_mode, (setter)PyCamera_set_projection_mode,
    "The camera's projection mode. Can be one of pf.CAM_PROJ_PERSPECTIVE or "
    "pf.CAM_PROJ_ORTHOGRAPHIC.",
    NULL},
    {"draw_distance",
    (getter)PyCamera_get_draw_distance, (setter)PyCamera_set_draw_distance,
    "How far from the camera the world is drawn, in OpenGL units: 1000 unless set, and 2000 at the most. "
    "The distances of the haze scale with it.",
    NULL},
    {NULL}  /* Sentinel */
};

static PyTypeObject PyCamera_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "pf.Camera",               /* tp_name */
    sizeof(PyCameraObject),    /* tp_basicsize */
    0,                         /* tp_itemsize */
    (destructor)PyCamera_dealloc, /* tp_dealloc */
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
    "Permafrost Engine camera object.                               \n" 
    "                                                               \n"
    "The camera takes the following (optional) keyword  arguments   \n"
    "in its' constructor:                                           \n"
    "                                                               \n"
    "  - mode {pf.CAM_MODE_RTS, pf.CAM_MODE_FPS, pf.CAM_MODE_FREE}  \n"
    "  - name (string)                                              \n"
    "  - position (tuple of 3 floats)                               \n"
    "  - pitch (float)                                              \n"
    "  - yaw (float)                                                \n"
    "  - speed (float)                                              \n"
    "  - sensitivity (float)                                        \n"
    ,                          /* tp_doc */
    0,                         /* tp_traverse */
    0,                         /* tp_clear */
    0,                         /* tp_richcompare */
    0,                         /* tp_weaklistoffset */
    0,                         /* tp_iter */
    0,                         /* tp_iternext */
    PyCamera_methods,          /* tp_methods */
    0,                         /* tp_members */
    PyCamera_getset,           /* tp_getset */
    0,                         /* tp_base */
    0,                         /* tp_dict */
    0,                         /* tp_descr_get */
    0,                         /* tp_descr_set */
    0,                         /* tp_dictoffset */
    (initproc)PyCamera_init,   /* tp_init */
    0,                         /* tp_alloc */
    PyCamera_new,              /* tp_new */
};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static PyObject *PyCamera_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    struct camera *cam = Camera_New();
    if(!cam) {
        PyErr_NoMemory();
        return NULL;
    }

    PyCameraObject *self = (PyCameraObject*)type->tp_alloc(type, 0);
    if(!self) {
        assert(PyErr_Occurred());
        return NULL;
    }

    static char *kwlist[] = {"name", "mode", "position", "pitch", "yaw",
        "speed", "sensitivity", "projection_mode", NULL};
    const char *name = NULL;
    enum cam_mode mode = CAM_MODE_FREE;
    int projection_mode = CAM_PROJ_PERSPECTIVE;
    PyObject *obj;
    float a, b, c, d;

    if(!PyArg_ParseTupleAndKeywords(args, kwds, "|siOffffi", kwlist, &name, &mode,
        &obj, &a, &b, &c, &d, &projection_mode)) {
        assert(PyErr_Occurred());
        return NULL;
    }

    if(name) {
        self->name = pf_strdup(name);
    }else{
        self->name = NULL;
    }

    self->mode = mode;
    self->cam = cam;
    Camera_SetProjection(cam, projection_mode);
    return (PyObject*)self;
}

static void PyCamera_dealloc(PyCameraObject *self)
{
    S_View_RequireWorld();
    /* The active camera is owned and freed by the core gamestate */
    if(self->cam != G_GetActiveCamera()) {
        Camera_Free(self->cam);
    }
    PF_FREE(self->name);
    Py_TYPE(self)->tp_free((PyObject*)self);
}

static int PyCamera_init(PyCameraObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"name", "mode", "position", "pitch", "yaw",
        "speed", "sensitivity", "projection_mode", NULL};

    PyObject *pos_tuple = NULL;
    vec3_t pos = Camera_GetPos(self->cam);

    int mode;
    float pitch = Camera_GetPitch(self->cam);
    float yaw = Camera_GetYaw(self->cam);
    float speed = CAM_DEFAULT_SPEED;
    float sens = CAM_DEFAULT_SENS;
    const char *name = NULL;
    int projection_mode = CAM_PROJ_PERSPECTIVE;

    if(!PyArg_ParseTupleAndKeywords(args, kwds, "|siOffffi", kwlist,
        &name, &mode, &pos_tuple, &pitch, &yaw, &speed, &sens, &projection_mode)) {
        assert(PyErr_Occurred());
        return -1;
    }

    if(pos_tuple 
    && !(PyTuple_Check(pos_tuple) 
        || PyTuple_GET_SIZE(pos_tuple) != 3 
        || !PyFloat_Check(PyTuple_GET_ITEM(pos_tuple, 0))
        || !PyFloat_Check(PyTuple_GET_ITEM(pos_tuple, 1))
        || !PyFloat_Check(PyTuple_GET_ITEM(pos_tuple, 2)))) {
        PyErr_SetString(PyExc_TypeError, "position keyword argument must be a tuple of 3 floats.");
        return -1;
    }

    if(pos_tuple) {
        pos = (vec3_t) {
            PyFloat_AS_DOUBLE(PyTuple_GET_ITEM(pos_tuple, 0)),
            PyFloat_AS_DOUBLE(PyTuple_GET_ITEM(pos_tuple, 1)),
            PyFloat_AS_DOUBLE(PyTuple_GET_ITEM(pos_tuple, 2)),
        };
    }

    Camera_SetPos(self->cam, pos);
    Camera_SetPitchAndYaw(self->cam, pitch, yaw);
    Camera_SetSpeed(self->cam, speed);
    Camera_SetSens(self->cam, sens);

    return 0;
}

static PyObject *PyCamera_center_over_location(PyCameraObject *self, PyObject *args)
{
    vec2_t target;
    if(!PyArg_ParseTuple(args, "(ff)", &target.x, &target.z)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple of two floats (XZ map position).");
        return NULL;
    }

    vec3_t dir = Camera_GetDir(self->cam);
    vec3_t pos = Camera_GetPos(self->cam);
    vec3_t map_intersect;

    bool hit = M_Raycast_CameraIntersecCoord(self->cam, &map_intersect);
    if(!hit) {
        /* in this case, find the intersection with the Y=0 plane */

        if(dir.y >= 0.0f) {
            PyErr_SetString(PyExc_RuntimeError, "The camera is facing upwards. Unable ot center over map position.");
            return NULL;
        }
        float t = fabs(pos.y / dir.y);
        map_intersect = (vec3_t) {
            pos.x + t * dir.x,
            0.0f,
            pos.z + t * dir.z
        };
    }

    vec2_t delta_xz;
    vec2_t map_intersect_xz = (vec2_t){map_intersect.x, map_intersect.z};
    PFM_Vec2_Sub(&target, &map_intersect_xz, &delta_xz);

    vec3_t newpos;
    vec3_t delta = (vec3_t){delta_xz.x, 0.0f, delta_xz.z};
    PFM_Vec3_Add(&pos, &delta, &newpos);

    Camera_SetPos(self->cam, newpos);
    Py_RETURN_NONE;
}

static enum cam_mode camera_mode(const PyCameraObject *self)
{
    /* A loaded session sets the active camera's mode before there is an object for it */
    if(self->cam == G_GetActiveCamera())
        return G_GetCameraMode();
    return self->mode;
}

static bool parse_pan_ms(PyObject *obj, float *out)
{
    double ms = PyFloat_AsDouble(obj);
    if(PyErr_Occurred())
        return false;
    if(!(ms >= MIN_PAN_MS && ms <= MAX_PAN_MS)) {
        PyErr_SetString(PyExc_ValueError, "A pan's times must be from 1 millisecond to 24 hours.");
        return false;
    }
    *out = ms;
    return true;
}

static bool vec3_finite(vec3_t vec)
{
    return isfinite(vec.x) && isfinite(vec.y) && isfinite(vec.z);
}

static bool parse_pan_point(PyObject *obj, struct pose *out)
{
    if(PyObject_TypeCheck(obj, &PyCamera_type)) {
        const struct camera *cam = ((PyCameraObject*)obj)->cam;
        *out = (struct pose){Camera_GetPos(cam), Camera_GetPitch(cam), Camera_GetYaw(cam)};
        return true;
    }
    if(!PyTuple_Check(obj)
    || !PyArg_ParseTuple(obj, "(fff)ff", &out->pos.x, &out->pos.y, &out->pos.z,
        &out->pitch, &out->yaw)) {
        PyErr_SetString(PyExc_TypeError,
            "A point must be a pf.Camera or a (position, pitch, yaw) tuple.");
        return false;
    }
    if(!vec3_finite(out->pos) || !isfinite(out->pitch) || !isfinite(out->yaw)) {
        PyErr_SetString(PyExc_ValueError, "A point must be made of finite numbers.");
        return false;
    }
    return true;
}

static bool parse_pan_entity(PyObject *obj, uint32_t *out)
{
    if(!S_Entity_UIDForObj(obj, out))
        return false;
    if(!G_EntityExists(*out)) {
        PyErr_SetString(PyExc_RuntimeError, "The entity is no longer in the game.");
        return false;
    }
    return true;
}

static PyObject *PyCamera_pan(PyCameraObject *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"points", "duration", "look_at", "follow", "ease", NULL};
    PyObject *points = NULL, *duration = Py_None, *look_at = Py_None;
    PyObject *follow = Py_None, *ease = Py_True;

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "|OOOOO", kwlist, &points, &duration,
        &look_at, &follow, &ease))
        return NULL;

    if(self->cam != G_GetActiveCamera() || camera_mode(self) != CAM_MODE_FREE) {
        PyErr_SetString(PyExc_RuntimeError,
            "Only the active camera can pan, and only in the pf.CAM_MODE_FREE mode.");
        return NULL;
    }

    PyObject *ret = NULL;
    struct pose *poses = NULL;
    float *leg_ms = NULL;
    struct cam_pan_desc desc = {.follow_uid = NULL_UID, .look_uid = NULL_UID};

    int eased = PyObject_IsTrue(ease);
    if(eased < 0)
        return NULL;
    desc.ease = eased;

    PyObject *seq = points ? PySequence_Fast(points, "The points must be a sequence.")
                           : PyTuple_New(0);
    if(!seq)
        return NULL;

    desc.npoints = PySequence_Fast_GET_SIZE(seq);
    if(desc.npoints > MAX_PAN_POINTS) {
        PyErr_SetString(PyExc_ValueError, "Too many points.");
        goto out;
    }
    if(desc.npoints == 0 && look_at == Py_None) {
        PyErr_SetString(PyExc_ValueError, "A pan with nothing to look at needs at least one point.");
        goto out;
    }

    bool timed = (duration == Py_None);
    if(timed && desc.npoints == 0) {
        PyErr_SetString(PyExc_ValueError, "A pan with no points needs a duration.");
        goto out;
    }
    if(!timed && !parse_pan_ms(duration, &desc.duration_ms))
        goto out;

    poses = PF_CALLOC(desc.npoints + 1, sizeof(struct pose));
    leg_ms = PF_CALLOC(desc.npoints + 1, sizeof(float));
    if(!poses || !leg_ms) {
        PyErr_NoMemory();
        goto out;
    }

    float total_ms = 0.0f;
    for(size_t i = 0; i < desc.npoints; i++) {
        PyObject *point = PySequence_Fast_GET_ITEM(seq, i);
        if(timed) {
            if(!PyTuple_Check(point) || PyTuple_GET_SIZE(point) != 2) {
                PyErr_SetString(PyExc_TypeError,
                    "Without a duration, the points must be (point, milliseconds) tuples.");
                goto out;
            }
            if(!parse_pan_ms(PyTuple_GET_ITEM(point, 1), &leg_ms[i]))
                goto out;
            total_ms += leg_ms[i];
            point = PyTuple_GET_ITEM(point, 0);
        }
        if(!parse_pan_point(point, &poses[i]))
            goto out;
    }
    if(total_ms > MAX_PAN_MS) {
        PyErr_SetString(PyExc_ValueError, "A pan may take no more than 24 hours.");
        goto out;
    }
    desc.points = poses;
    desc.leg_ms = timed ? leg_ms : NULL;

    if(look_at != Py_None) {
        if(parse_pan_entity(look_at, &desc.look_uid)) {
            desc.look = CAM_PAN_LOOK_ENTITY;
        }else if(PyErr_Occurred()) {
            goto out;
        }else if(PyTuple_Check(look_at)
        && PyArg_ParseTuple(look_at, "fff", &desc.look_point.x, &desc.look_point.y, &desc.look_point.z)
        && vec3_finite(desc.look_point)) {
            desc.look = CAM_PAN_LOOK_POINT;
        }else{
            PyErr_SetString(PyExc_TypeError, "'look_at' must be an entity or a tuple of 3 floats.");
            goto out;
        }
    }
    if(follow != Py_None && !parse_pan_entity(follow, &desc.follow_uid)) {
        if(!PyErr_Occurred()) {
            PyErr_SetString(PyExc_TypeError, "'follow' must be an entity.");
        }
        goto out;
    }

    uint32_t id = CamPan_Start(self->cam, &desc);
    if(!id) {
        PyErr_NoMemory();
        goto out;
    }
    ret = PyLong_FromLong(id);

out:
    PF_FREE(poses);
    PF_FREE(leg_ms);
    Py_DECREF(seq);
    return ret;
}

static PyObject *PyCamera_stop_pan(PyCameraObject *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"finish", NULL};
    PyObject *finish = Py_False;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "|O", kwlist, &finish))
        return NULL;

    int finished = PyObject_IsTrue(finish);
    if(finished < 0)
        return NULL;
    if(self->cam == G_GetActiveCamera()) {
        CamPan_Stop(self->cam, finished);
    }
    Py_RETURN_NONE;
}

static PyObject *PyCamera_pickle(PyCameraObject *self, PyObject *args, PyObject *kwargs)
{
    bool status;
    PyObject *ret = NULL;

    SDL_RWops *stream = PFSDL_VectorRWOps();
    CHK_TRUE(stream, fail_alloc);

    PyObject *active = PyLong_FromLong(!!((PyObject*)self == s_active_cam));
    CHK_TRUE(active, fail_pickle);
    status = S_PickleObjgraph(active, stream);
    Py_DECREF(active);
    CHK_TRUE(status, fail_pickle);

    PyObject *name = self->name ? PyUnicode_FromString(self->name) : (Py_INCREF(Py_None), Py_None);
    CHK_TRUE(name, fail_pickle);
    status = S_PickleObjgraph(name, stream);
    Py_DECREF(name);
    CHK_TRUE(status, fail_pickle);

    PyObject *mode = PyLong_FromLong(camera_mode(self));
    CHK_TRUE(mode, fail_pickle);
    status = S_PickleObjgraph(mode, stream);
    Py_DECREF(mode);
    CHK_TRUE(status, fail_pickle);

    vec3_t cam_pos = Camera_GetPos(self->cam);
    PyObject *position = Py_BuildValue("(fff)", cam_pos.x, cam_pos.y, cam_pos.z);
    CHK_TRUE(position, fail_pickle);
    status = S_PickleObjgraph(position, stream);
    Py_DECREF(position);
    CHK_TRUE(status, fail_pickle);

    PyObject *pitch = PyFloat_FromDouble(Camera_GetPitch(self->cam));
    CHK_TRUE(pitch, fail_pickle);
    status = S_PickleObjgraph(pitch, stream);
    Py_DECREF(pitch);
    CHK_TRUE(status, fail_pickle);

    PyObject *yaw = PyFloat_FromDouble(Camera_GetYaw(self->cam));
    CHK_TRUE(yaw, fail_pickle);
    status = S_PickleObjgraph(yaw, stream);
    Py_DECREF(yaw);
    CHK_TRUE(status, fail_pickle);

    PyObject *speed = PyFloat_FromDouble(Camera_GetSpeed(self->cam));
    CHK_TRUE(speed, fail_pickle);
    status = S_PickleObjgraph(speed, stream);
    Py_DECREF(speed);
    CHK_TRUE(status, fail_pickle);

    PyObject *sens = PyFloat_FromDouble(Camera_GetSens(self->cam));
    CHK_TRUE(sens, fail_pickle);
    status = S_PickleObjgraph(sens, stream);
    Py_DECREF(sens);
    CHK_TRUE(status, fail_pickle);

    PyObject *projection = Py_BuildValue("(if)", Camera_GetProjection(self->cam), Camera_GetDrawDistance(self->cam));
    CHK_TRUE(projection, fail_pickle);
    status = S_PickleObjgraph(projection, stream);
    Py_DECREF(projection);
    CHK_TRUE(status, fail_pickle);

    ret = PyBytes_FromStringAndSize(PFSDL_VectorRWOpsRaw(stream), SDL_RWsize(stream));
fail_pickle:
    SDL_RWclose(stream);
fail_alloc:
    return ret;
}

static PyObject *PyCamera_unpickle(PyObject *cls, PyObject *args, PyObject *kwargs)
{
    PyObject *ret = NULL;
    PyObject *cam_obj = NULL;
    const char *str;
    Py_ssize_t len;
    char tmp;

    if(!PyArg_ParseTuple(args, "y#", &str, &len)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a single string.");
        goto fail_args;
    }

    SDL_RWops *stream = SDL_RWFromConstMem(str, len);
    CHK_TRUE(stream, fail_args);

    PyObject *active = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *name = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *mode = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *position = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *pitch = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *yaw = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *speed = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *sensitivity = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    PyObject *projection = S_UnpickleObjgraph(stream);
    SDL_RWread(stream, &tmp, 1, 1); /* consume NULL byte */

    if(!active
    || !name
    || !mode
    || !position
    || !pitch
    || !yaw
    || !speed
    || !sensitivity
    || !projection) {
        if(!PyErr_Occurred())
            PyErr_SetString(PyExc_RuntimeError, "Could not unpickle internal state of pf.Camera instance");
        goto fail_unpickle;
    }

    if(!S_IsInt(active)) {
        PyErr_SetString(PyExc_RuntimeError, "Unpickled 'active' field must be an integer type");
        goto fail_unpickle;
    }

    /* A save from before cameras had a draw distance holds the projection alone */
    float draw_distance = CONFIG_DRAWDIST;
    int projection_mode;
    if(PyTuple_Check(projection)) {
        if(!PyArg_ParseTuple(projection, "if", &projection_mode, &draw_distance))
            goto fail_unpickle;
        Py_DECREF(projection);
        if(!(projection = PyLong_FromLong(projection_mode)))
            goto fail_unpickle;
    }

    if(PyLong_AsLong(active)) {
        cam_obj = s_active_cam;
        Py_INCREF(cam_obj);
        if(S_IsStr(name)) {
            PyCameraObject *cam = (PyCameraObject*)cam_obj;
            PF_FREE(cam->name);
            cam->name = pf_strdup(PyUnicode_AsUTF8(name));
        }
    }else{

        PyObject *cam_args = PyTuple_New(0);
        if(!cam_args)
            goto fail_unpickle;

        PyObject *cam_kwargs = Py_BuildValue("{s:O,s:O,s:O,s:O,s:O,s:O,s:O}",
            "mode",            mode,
            "position",        position,
            "pitch",           pitch,
            "yaw",             yaw,
            "speed",           speed,
            "sensitivity",     sensitivity,
            "projection_mode", projection
        );
        if(name != Py_None) {
            PyDict_SetItemString(cam_kwargs, "name", name);
        }
        if(!cam_kwargs) {
            Py_DECREF(cam_args);
            goto fail_unpickle;
        }

        cam_obj = PyObject_Call((PyObject*)&PyCamera_type, cam_args, cam_kwargs);
        Py_DECREF(cam_args);
        Py_DECREF(cam_kwargs);
    }

    if(!cam_obj)
        goto fail_unpickle;
    Camera_SetDrawDistance(((PyCameraObject*)cam_obj)->cam, draw_distance);

    Py_ssize_t nread = SDL_RWseek(stream, 0, RW_SEEK_CUR);
    ret = Py_BuildValue("(Oi)", cam_obj, (int)nread);

fail_unpickle:
    Py_XDECREF(active);
    Py_XDECREF(name);
    Py_XDECREF(mode);
    Py_XDECREF(position);
    Py_XDECREF(pitch);
    Py_XDECREF(yaw);
    Py_XDECREF(sensitivity);
    Py_XDECREF(projection);
    Py_XDECREF(cam_obj);
    SDL_RWclose(stream);
fail_args:
    return ret;
}

static bool camera_check_readonly(PyCameraObject *self)
{
    if(camera_mode(self) != CAM_MODE_FREE) {
        PyErr_SetString(PyExc_RuntimeError, "This attribute is readonly except for cameras in the pf.CAM_MODE_FREE mode");
        return true;
    }
    return false;
}

static PyObject *PyCamera_get_mode(PyCameraObject *self, void *closure)
{
    return PyLong_FromLong(camera_mode(self));
}

static PyObject *PyCamera_get_panning(PyCameraObject *self, void *closure)
{
    uint32_t id = CamPan_Active();
    if(!id || self->cam != G_GetActiveCamera())
        Py_RETURN_NONE;
    return PyLong_FromLong(id);
}

static PyObject *PyCamera_get_name(PyCameraObject *self, void *closure)
{
    if(!self->name) {
        Py_RETURN_NONE;
    }
    return PyUnicode_FromString(self->name);
}

static int PyCamera_set_name(PyCameraObject *self, PyObject *value, void *closure)
{
    if(value == Py_None || value == NULL) {
        PF_FREE(self->name);
        self->name = NULL;
        return 0;
    }

    if(!S_IsStr(value)) {
        PyErr_SetString(PyExc_TypeError, "Value must be a string or none.");
        return -1;
    }

    const char *str = PyUnicode_AsUTF8(value);
    PF_FREE(self->name);
    self->name = pf_strdup(str);
    return 0;
}

static PyObject *PyCamera_get_pos(PyCameraObject *self, void *closure)
{
    vec3_t pos = Camera_GetPos(self->cam);
    return Py_BuildValue("(fff)", pos.x, pos.y, pos.z);
}

static int PyCamera_set_pos(PyCameraObject *self, PyObject *value, void *closure)
{
    if(camera_check_readonly(self))
        return -1;

    if(!PyTuple_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a tuple.");
        return -1;
    }

    vec3_t newpos;
    if(!PyArg_ParseTuple(value, "fff", 
        &newpos.raw[0], &newpos.raw[1], &newpos.raw[2])) {
        return -1;
    }

    Camera_SetPos(self->cam, newpos);
    return 0;
}

static PyObject *PyCamera_get_dir(PyCameraObject *self, void *closure)
{
    vec3_t dir = Camera_GetDir(self->cam);
    return Py_BuildValue("(fff)", dir.x, dir.y, dir.z);
}

static PyObject *PyCamera_get_pitch(PyCameraObject *self, void *closure)
{
    return PyFloat_FromDouble(Camera_GetPitch(self->cam));
}

static int PyCamera_set_pitch(PyCameraObject *self, PyObject *value, void *closure)
{
    if(camera_check_readonly(self))
        return -1;

    if(!PyFloat_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a float.");
        return -1;
    }

    Camera_SetPitchAndYaw(self->cam, PyFloat_AS_DOUBLE(value), Camera_GetYaw(self->cam));
    return 0;
}

static PyObject *PyCamera_get_yaw(PyCameraObject *self, void *closure)
{
    return PyFloat_FromDouble(Camera_GetYaw(self->cam));
}

static int PyCamera_set_yaw(PyCameraObject *self, PyObject *value, void *closure)
{
    if(camera_check_readonly(self))
        return -1;

    if(!PyFloat_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a float.");
        return -1;
    }

    Camera_SetPitchAndYaw(self->cam, Camera_GetPitch(self->cam), PyFloat_AS_DOUBLE(value));
    return 0;
}

static PyObject *PyCamera_get_speed(PyCameraObject *self, void *closure)
{
    return PyFloat_FromDouble(Camera_GetSpeed(self->cam));
}

static int PyCamera_set_speed(PyCameraObject *self, PyObject *value, void *closure)
{
    if(!PyFloat_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a float.");
        return -1;
    }

    Camera_SetSpeed(self->cam, PyFloat_AS_DOUBLE(value));
    return 0;
}

static PyObject *PyCamera_get_sensitivity(PyCameraObject *self, void *closure)
{
    return PyFloat_FromDouble(Camera_GetSens(self->cam));
}

static int PyCamera_set_sensitivity(PyCameraObject *self, PyObject *value, void *closure)
{
    if(!PyFloat_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be a float.");
        return -1;
    }

    Camera_SetSens(self->cam, PyFloat_AS_DOUBLE(value));
    return 0;
}

static PyObject *PyCamera_get_projection_mode(PyCameraObject *self, void *closure)
{
    return PyLong_FromLong(Camera_GetProjection(self->cam));
}

static int PyCamera_set_projection_mode(PyCameraObject *self, PyObject *value, void *closure)
{
    /* Unlike the orientation attributes, the projection mode may be changed on
     * any camera so that the active view can be switched at runtime. */
    if(!S_IsInt(value)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be an integer.");
        return -1;
    }

    long mode = S_AsLong(value);
    if(mode != CAM_PROJ_PERSPECTIVE && mode != CAM_PROJ_ORTHOGRAPHIC) {
        PyErr_SetString(PyExc_ValueError,
            "Projection mode must be pf.CAM_PROJ_PERSPECTIVE or pf.CAM_PROJ_ORTHOGRAPHIC.");
        return -1;
    }

    Camera_SetProjection(self->cam, mode);
    return 0;
}

static PyObject *PyCamera_get_draw_distance(PyCameraObject *self, void *closure)
{
    return PyFloat_FromDouble(Camera_GetDrawDistance(self->cam));
}

static int PyCamera_set_draw_distance(PyCameraObject *self, PyObject *value, void *closure)
{
    double distance = value ? PyFloat_AsDouble(value) : -1.0;
    if(PyErr_Occurred())
        return -1;
    if(!(distance >= CAM_DRAWDIST_MIN && distance <= CAM_DRAWDIST_MAX)) {
        PyErr_Format(PyExc_ValueError, "The draw distance must be from %d to %d.",
            (int)CAM_DRAWDIST_MIN, (int)CAM_DRAWDIST_MAX);
        return -1;
    }
    Camera_SetDrawDistance(self->cam, distance);
    return 0;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void S_Camera_PyRegister(PyObject *module)
{
    if(S_ReadyType(&PyCamera_type) < 0)
        return;
    Py_INCREF(&PyCamera_type);
    PyModule_AddObject(module, "Camera", (PyObject*)&PyCamera_type);
}

bool S_Camera_Init(void)
{
    s_loaded = PyList_New(0);
    if(!s_loaded)
        return false;

    s_active_cam = PyCamera_type.tp_alloc(&PyCamera_type, 0);
    if(!s_active_cam) {
        assert(PyErr_Occurred());
        return false;
    }

    ((PyCameraObject*)s_active_cam)->cam = G_GetActiveCamera();
    ((PyCameraObject*)s_active_cam)->mode = CAM_MODE_RTS; /* default */

    return true;
}

void S_Camera_Shutdown(void)
{
	s_loaded = NULL;
}

void S_Camera_Clear(void)
{
    Py_CLEAR(s_active_cam);
    Py_CLEAR(s_loaded);
}

PyObject *S_Camera_GetActive(void)
{
    Py_INCREF(s_active_cam);
    return s_active_cam;
}

bool S_Camera_SetActive(PyObject *cam)
{
    if(cam == s_active_cam)
        return true;

    if(!PyType_IsSubtype(Py_TYPE(cam), &PyCamera_type)) {
        PyErr_SetString(PyExc_TypeError, "The active camera must be a subclass of the pf.Camera type");
        return false;
    }

    Py_DECREF(s_active_cam);
    s_active_cam = cam;
    Py_INCREF(s_active_cam);

    PyCameraObject *pycam = (PyCameraObject*)s_active_cam;
    G_SetActiveCamera(pycam->cam, pycam->mode);
    return true;
}

struct fwd_S_Camera_ObjFromAtts{
    const char *name;
    vec3_t pos;
    float pitch;
    float yaw;
    script_opaque_t ret;
};

static void fwd_S_Camera_ObjFromAtts_thunk(void *arg)
{
    struct fwd_S_Camera_ObjFromAtts *a = arg;
    a->ret = S_Camera_ObjFromAtts(a->name, a->pos, a->pitch, a->yaw);
}

script_opaque_t S_Camera_ObjFromAtts(const char *name, vec3_t pos, float pitch, float yaw)
{
    if(ST_OFF_SCRIPT()) {
        struct fwd_S_Camera_ObjFromAtts call = {name, pos, pitch, yaw};
        S_Thread_Call(fwd_S_Camera_ObjFromAtts_thunk, &call);
        return call.ret;
    }
    PyObject *kwargs = Py_BuildValue("{s:s, s:(fff), s:f, s:f}",
        "name", name,
        "position", pos.x, pos.y, pos.z,
        "pitch", pitch,
        "yaw", yaw);
    if(!kwargs)
        return NULL;

    PyObject *args = PyTuple_New(0);
    if(!args) {
        Py_DECREF(kwargs);
        return NULL;
    }
        
    PyObject *ret = PyObject_Call((PyObject*)&PyCamera_type, args, kwargs);
    Py_DECREF(kwargs);
    Py_DECREF(args);

    if(ret) {
        PyList_Append(s_loaded, ret);
    }
    return ret;
}

PyObject *S_Camera_GetLoaded(void)
{
    PyObject *ret = s_loaded;
    if(!ret)
        return NULL;

    s_loaded = PyList_New(0);
    assert(s_loaded);

    return ret;
}

