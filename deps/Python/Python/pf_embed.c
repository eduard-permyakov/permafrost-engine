/* Permafrost Engine: see Include/pf_embed.h */

#include "Python.h"
#include "pf_embed.h"
#include "marshal.h"
#include "pycore_initconfig.h"    // _PyStatus_OK()
#include "pycore_interp.h"
#include "pycore_object.h"
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "pycore_pf_embed.h"
#include "pycore_pyhash.h"        // _Py_HashBytes()

static PyPF_Embed embed;

/* The code of the files compiled so far, marshalled */
struct cached_code {
    char *path;
    Py_hash_t hash;
    Py_ssize_t source_size;
    char *data;
    Py_ssize_t size;
};

static struct cached_code *code_cache = NULL;
static size_t code_cache_size = 0;
static size_t code_cache_cap = 0;
static PyMutex code_cache_lock;

/*** source files ***/

static PyObject *
read_source(const char *path)
{
    if (embed.read_source == NULL) {
        return NULL;
    }
    PyObject *source = embed.read_source(path, embed.arg);
    if (source != NULL && !PyBytes_CheckExact(source)) {
        Py_DECREF(source);
        PyErr_SetString(PyExc_SystemError, "the embedder's source is not bytes");
        return NULL;
    }
    return source;
}

/* The path as the embedder is given it, or NULL with an exception */
static const char *
path_as_utf8(PyObject *path)
{
    if (!PyUnicode_Check(path)) {
        PyErr_Format(PyExc_TypeError, "path must be str, not %T", path);
        return NULL;
    }
    Py_ssize_t size;
    const char *ret = PyUnicode_AsUTF8AndSize(path, &size);
    if (ret != NULL && strlen(ret) != (size_t)size) {
        PyErr_SetString(PyExc_ValueError, "embedded null character");
        return NULL;
    }
    return ret;
}

static PyObject *
source_text(PyObject *filename)
{
    const char *path = path_as_utf8(filename);
    PyObject *source = path != NULL ? read_source(path) : NULL;
    if (source == NULL) {
        return NULL;
    }
    const char *text = PyBytes_AS_STRING(source);
    Py_ssize_t size = PyBytes_GET_SIZE(source);
    if (size >= 3 && memcmp(text, "\xef\xbb\xbf", 3) == 0) {
        text += 3;
        size -= 3;
    }
    PyObject *ret = PyUnicode_DecodeUTF8(text, size, "replace");
    Py_DECREF(source);
    return ret;
}

PyObject *
_PyPF_SourceLine(PyObject *filename, int lineno)
{
    PyObject *ret = NULL;
    PyObject *text = lineno > 0 ? source_text(filename) : NULL;
    PyObject *lines = text != NULL ? PyUnicode_Splitlines(text, 1) : NULL;
    if (lines != NULL && lineno <= PyList_GET_SIZE(lines)) {
        ret = Py_NewRef(PyList_GET_ITEM(lines, lineno - 1));
    }
    Py_XDECREF(lines);
    Py_XDECREF(text);
    if (ret == NULL) {
        PyErr_Clear();
    }
    return ret;
}

PyObject *
_PyPF_TupleIter(PyObject *iter)
{
    PyObject *items = iter != NULL ? PySequence_Tuple(iter) : NULL;
    PyObject *ret = items != NULL ? PyObject_GetIter(items) : NULL;
    Py_XDECREF(items);
    Py_XDECREF(iter);
    return ret;
}

int
_PyPF_IsPrivateModule(PyObject *name)
{
    return PyUnicode_EqualToUTF8(name, "_imp")
        || PyUnicode_EqualToUTF8(name, "_frozen_importlib");
}

/*** code ***/

static struct cached_code *
find_cached(const char *path)
{
    for (size_t i = 0; i < code_cache_size; i++) {
        if (strcmp(code_cache[i].path, path) == 0) {
            return &code_cache[i];
        }
    }
    return NULL;
}

static void
keep_code(const char *path, Py_hash_t hash, Py_ssize_t source_size, PyObject *marshalled)
{
    Py_ssize_t size = PyBytes_GET_SIZE(marshalled);
    char *data = malloc(size);
    if (data == NULL) {
        return;
    }
    memcpy(data, PyBytes_AS_STRING(marshalled), size);

    PyMutex_Lock(&code_cache_lock);
    struct cached_code *entry = find_cached(path);
    if (entry != NULL) {
        free(entry->data);
    }
    else {
        if (code_cache_size == code_cache_cap) {
            size_t cap = code_cache_cap ? code_cache_cap * 2 : 256;
            struct cached_code *grown = realloc(code_cache, cap * sizeof(*grown));
            if (grown != NULL) {
                code_cache = grown;
                code_cache_cap = cap;
            }
        }
        size_t path_size = strlen(path) + 1;
        char *own = code_cache_size < code_cache_cap ? malloc(path_size) : NULL;
        if (own == NULL) {
            PyMutex_Unlock(&code_cache_lock);
            free(data);
            return;
        }
        memcpy(own, path, path_size);
        entry = &code_cache[code_cache_size++];
        entry->path = own;
    }
    entry->hash = hash;
    entry->source_size = source_size;
    entry->data = data;
    entry->size = size;
    PyMutex_Unlock(&code_cache_lock);
}

/* Fresh code goes through the marshalled form as well, so that the constants it
 * shares are the same ones whether the cache had it or not
 */
static PyObject *
compile_source(PyObject *source, const char *path)
{
    const char *text = PyBytes_AS_STRING(source);
    Py_ssize_t size = PyBytes_GET_SIZE(source);
    if (strlen(text) != (size_t)size) {
        PyErr_Format(PyExc_SyntaxError, "source file %s contains null bytes", path);
        return NULL;
    }
    Py_hash_t hash = Py_HashBuffer(text, size);
    PyObject *marshalled = NULL;

    PyMutex_Lock(&code_cache_lock);
    struct cached_code *entry = find_cached(path);
    if (entry != NULL && entry->hash == hash && entry->source_size == size) {
        marshalled = PyBytes_FromStringAndSize(entry->data, entry->size);
        if (marshalled == NULL) {
            PyMutex_Unlock(&code_cache_lock);
            return NULL;
        }
    }
    PyMutex_Unlock(&code_cache_lock);

    if (marshalled == NULL) {
        PyObject *code = Py_CompileStringExFlags(text, path, Py_file_input, NULL, -1);
        if (code == NULL) {
            return NULL;
        }
        marshalled = PyMarshal_WriteObjectToString(code, Py_MARSHAL_VERSION);
        Py_DECREF(code);
        if (marshalled == NULL) {
            return NULL;
        }
        keep_code(path, hash, size, marshalled);
    }
    PyObject *ret = PyMarshal_ReadObjectFromString(PyBytes_AS_STRING(marshalled),
                                                   PyBytes_GET_SIZE(marshalled));
    Py_DECREF(marshalled);
    return ret;
}

PyObject *
PyPF_CompileFile(const char *path)
{
    PyObject *source = read_source(path);
    if (source == NULL) {
        if (!PyErr_Occurred()) {
            PyErr_Format(PyExc_FileNotFoundError, "no script at %s", path);
        }
        return NULL;
    }
    PyObject *code = compile_source(source, path);
    Py_DECREF(source);
    return code;
}

void
PyPF_ClearCodeCache(void)
{
    PyMutex_Lock(&code_cache_lock);
    for (size_t i = 0; i < code_cache_size; i++) {
        free(code_cache[i].path);
        free(code_cache[i].data);
    }
    free(code_cache);
    code_cache = NULL;
    code_cache_size = code_cache_cap = 0;
    PyMutex_Unlock(&code_cache_lock);
}

/*** ScriptImporter: finder and loader in one class, as BuiltinImporter is ***/

/* The spec of the module if dir has it, None if not */
static PyObject *
spec_in_dir(PyObject *name, PyObject *tail, PyObject *dir, int package)
{
    PyObject *ret = NULL, *source = NULL, *spec_type = NULL, *spec = NULL;
    PyObject *package_dir = PyUnicode_FromFormat("%U/%U", dir, tail);
    PyObject *path = package_dir == NULL ? NULL
        : PyUnicode_FromFormat(package ? "%U/__init__.py" : "%U.py", package_dir);
    const char *utf8 = path == NULL ? NULL : path_as_utf8(path);
    if (utf8 == NULL) {
        goto done;
    }
    source = read_source(utf8);
    if (source == NULL) {
        ret = PyErr_Occurred() ? NULL : Py_NewRef(Py_None);
        goto done;
    }
    PyObject *importlib = _PyInterpreterState_GET()->imports.importlib;
    spec_type = PyObject_GetAttrString(importlib, "ModuleSpec");
    PyObject *importer = PyImport_ImportModuleAttrString("_pf_embed", "ScriptImporter");
    if (spec_type != NULL && importer != NULL) {
        spec = PyObject_CallFunctionObjArgs(spec_type, name, importer, NULL);
    }
    Py_XDECREF(importer);
    if (spec == NULL
        || PyObject_SetAttrString(spec, "origin", path) < 0
        || PyObject_SetAttrString(spec, "loader_state", source) < 0) {
        goto done;
    }
    if (package) {
        PyObject *locations = Py_BuildValue("[O]", package_dir);
        int err = locations == NULL ? -1
            : PyObject_SetAttrString(spec, "submodule_search_locations", locations);
        Py_XDECREF(locations);
        if (err < 0) {
            goto done;
        }
    }
    ret = Py_NewRef(spec);
done:
    Py_XDECREF(spec);
    Py_XDECREF(spec_type);
    Py_XDECREF(source);
    Py_XDECREF(path);
    Py_XDECREF(package_dir);
    return ret;
}

static int
is_plain_name(PyObject *tail)
{
    for (Py_ssize_t i = 0; i < PyUnicode_GET_LENGTH(tail); i++) {
        Py_UCS4 ch = PyUnicode_READ_CHAR(tail, i);
        if (ch == '/' || ch == '\\' || ch == ':' || ch == 0) {
            return 0;
        }
    }
    return PyUnicode_GET_LENGTH(tail) > 0;
}

static PyObject *
importer_find_spec(PyObject *Py_UNUSED(self), PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"fullname", "path", "target", NULL};
    PyObject *name, *path = Py_None, *target = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "U|OO:find_spec", kwlist,
                                     &name, &path, &target)) {
        return NULL;
    }
    Py_ssize_t len = PyUnicode_GET_LENGTH(name);
    Py_ssize_t dot = PyUnicode_FindChar(name, '.', 0, len, -1);
    PyObject *tail = PyUnicode_Substring(name, dot + 1, len);
    PyObject *dirs = path != Py_None ? Py_NewRef(path) : PySys_GetAttrString("path");
    PyObject *list = NULL, *ret = NULL;
    if (tail == NULL || dirs == NULL) {
        goto done;
    }
    /* A copy, as the embedder's function may run other code */
    list = PySequence_Tuple(dirs);
    if (list == NULL) {
        goto done;
    }
    ret = Py_NewRef(Py_None);
    if (!is_plain_name(tail)) {
        goto done;
    }
    for (Py_ssize_t i = 0; i < 2 * PyTuple_GET_SIZE(list) && ret == Py_None; i++) {
        PyObject *dir = PyTuple_GET_ITEM(list, i / 2);
        if (PyUnicode_Check(dir)) {
            Py_SETREF(ret, spec_in_dir(name, tail, dir, i % 2 == 0));
        }
    }
done:
    Py_XDECREF(list);
    Py_XDECREF(dirs);
    Py_XDECREF(tail);
    return ret;
}

static PyObject *
importer_create_module(PyObject *Py_UNUSED(self), PyObject *Py_UNUSED(spec))
{
    Py_RETURN_NONE;
}

static PyObject *
importer_exec_module(PyObject *Py_UNUSED(self), PyObject *module)
{
    if (!PyModule_Check(module)) {
        return PyErr_Format(PyExc_TypeError, "expected a module, not %T", module);
    }
    PyObject *globals = PyModule_GetDict(module);
    PyObject *origin = NULL, *source = NULL, *code = NULL, *ret = NULL;
    PyObject *spec = PyObject_GetAttrString(module, "__spec__");
    if (spec == NULL
        || (origin = PyObject_GetAttrString(spec, "origin")) == NULL
        || (source = PyObject_GetAttrString(spec, "loader_state")) == NULL) {
        goto done;
    }
    const char *path = path_as_utf8(origin);
    if (path == NULL) {
        goto done;
    }
    /* The finder has read it already, but not for a reload by an old spec */
    if (PyBytes_CheckExact(source)) {
        code = compile_source(source, path);
    }
    else {
        code = PyPF_CompileFile(path);
    }
    if (code == NULL
        || PyObject_SetAttrString(spec, "loader_state", Py_None) < 0
        || PyDict_SetItemString(globals, "__file__", origin) < 0
        || PyDict_SetItemString(globals, "__builtins__", PyEval_GetBuiltins()) < 0) {
        goto done;
    }
    ret = PyEval_EvalCode(code, globals, globals);
    if (ret != NULL) {
        Py_SETREF(ret, Py_NewRef(Py_None));
    }
done:
    Py_XDECREF(code);
    Py_XDECREF(source);
    Py_XDECREF(origin);
    Py_XDECREF(spec);
    return ret;
}

static PyMethodDef importer_methods[] = {
    {"find_spec", _PyCFunction_CAST(importer_find_spec),
     METH_VARARGS | METH_KEYWORDS | METH_STATIC, NULL},
    {"create_module", importer_create_module, METH_O | METH_STATIC, NULL},
    {"exec_module", importer_exec_module, METH_O | METH_STATIC, NULL},
    {NULL, NULL}
};

static PyType_Slot importer_slots[] = {
    {Py_tp_doc, "Imports scripts through the embedder's reader of source files."},
    {Py_tp_methods, importer_methods},
    {0, NULL}
};

static PyType_Spec importer_spec = {
    .name = "_pf_embed.ScriptImporter",
    .basicsize = sizeof(PyObject),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_IMMUTABLETYPE
        | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    .slots = importer_slots,
};

/*** OutputStream: what sys.stdout and sys.stderr are ***/

typedef struct {
    PyObject_HEAD
    int is_err;
} OutputStream;

static PyObject *
stream_write(PyObject *self, PyObject *text)
{
    int is_err = ((OutputStream *)self)->is_err;
    if (!PyUnicode_Check(text)) {
        return PyErr_Format(PyExc_TypeError, "write() argument must be str, not %T", text);
    }
    PyObject *bytes = PyUnicode_AsEncodedString(text, "utf-8", "backslashreplace");
    if (bytes == NULL) {
        return NULL;
    }
    if (embed.write != NULL) {
        embed.write(is_err, PyBytes_AS_STRING(bytes), PyBytes_GET_SIZE(bytes), embed.arg);
    }
    else {
        fwrite(PyBytes_AS_STRING(bytes), 1, PyBytes_GET_SIZE(bytes),
               is_err ? stderr : stdout);
    }
    Py_DECREF(bytes);
    return PyLong_FromSsize_t(PyUnicode_GET_LENGTH(text));
}

static PyObject *
stream_flush(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    if (embed.write == NULL) {
        fflush(((OutputStream *)self)->is_err ? stderr : stdout);
    }
    Py_RETURN_NONE;
}

static PyObject *
stream_isatty(PyObject *Py_UNUSED(self), PyObject *Py_UNUSED(ignored))
{
    Py_RETURN_FALSE;
}

static PyObject *
stream_get_name(PyObject *self, void *Py_UNUSED(closure))
{
    return PyUnicode_FromString(((OutputStream *)self)->is_err ? "<stderr>" : "<stdout>");
}

static PyObject *
stream_get_encoding(PyObject *Py_UNUSED(self), void *Py_UNUSED(closure))
{
    return PyUnicode_FromString("utf-8");
}

static PyObject *
stream_get_closed(PyObject *Py_UNUSED(self), void *Py_UNUSED(closure))
{
    Py_RETURN_FALSE;
}

static PyMethodDef stream_methods[] = {
    {"write", stream_write, METH_O, NULL},
    {"flush", stream_flush, METH_NOARGS, NULL},
    {"isatty", stream_isatty, METH_NOARGS, NULL},
    {NULL, NULL}
};

static PyGetSetDef stream_getset[] = {
    {"name", stream_get_name, NULL, NULL, NULL},
    {"encoding", stream_get_encoding, NULL, NULL, NULL},
    {"closed", stream_get_closed, NULL, NULL, NULL},
    {NULL}
};

static void
stream_dealloc(PyObject *self)
{
    PyTypeObject *type = Py_TYPE(self);
    type->tp_free(self);
    Py_DECREF(type);
}

static PyType_Slot stream_slots[] = {
    {Py_tp_doc, "Text written to the embedder."},
    {Py_tp_dealloc, stream_dealloc},
    {Py_tp_methods, stream_methods},
    {Py_tp_getset, stream_getset},
    {0, NULL}
};

static PyType_Spec stream_spec = {
    .name = "_pf_embed.OutputStream",
    .basicsize = sizeof(OutputStream),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_IMMUTABLETYPE
        | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    .slots = stream_slots,
};

/*** the module ***/

static PyObject *
module_read_source(PyObject *Py_UNUSED(module), PyObject *filename)
{
    PyObject *text = source_text(filename);
    if (text == NULL && !PyErr_Occurred()) {
        Py_RETURN_NONE;
    }
    return text;
}

static PyObject *
module_get_ident(PyObject *Py_UNUSED(module), PyObject *Py_UNUSED(ignored))
{
    return PyLong_FromUnsignedLongLong(PyThreadState_GetID(PyThreadState_Get()));
}

static PyMethodDef module_methods[] = {
    {"get_ident", module_get_ident, METH_NOARGS,
     PyDoc_STR("The number of the running thread state.")},
    {"read_source", module_read_source, METH_O,
     PyDoc_STR("The text of a file in the script folders, or None.")},
    {NULL, NULL}
};

static int
add_stream(PyObject *module, PyObject *type, const char *name, int is_err)
{
    OutputStream *stream = (OutputStream *)PyType_GenericAlloc((PyTypeObject *)type, 0);
    if (stream == NULL) {
        return -1;
    }
    stream->is_err = is_err;
    return PyModule_Add(module, name, (PyObject *)stream);
}

static int
module_exec(PyObject *module)
{
    PyObject *importer = PyType_FromModuleAndSpec(module, &importer_spec, NULL);
    if (PyModule_Add(module, "ScriptImporter", importer) < 0) {
        return -1;
    }
    PyObject *type = PyType_FromModuleAndSpec(module, &stream_spec, NULL);
    if (type == NULL) {
        return -1;
    }
    int err = add_stream(module, type, "stdout", 0) < 0
        || add_stream(module, type, "stderr", 1) < 0;
    return PyModule_Add(module, "OutputStream", type) < 0 || err ? -1 : 0;
}

static PyModuleDef_Slot module_slots[] = {
    {Py_mod_exec, module_exec},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL}
};

static struct PyModuleDef module_def = {
    PyModuleDef_HEAD_INIT,
    .m_name = "_pf_embed",
    .m_methods = module_methods,
    .m_slots = module_slots,
};

PyMODINIT_FUNC
PyInit__pf_embed(void)
{
    return PyModuleDef_Init(&module_def);
}

/*** start-up ***/

PyStatus
_PyPF_InitImporter(PyThreadState *Py_UNUSED(tstate))
{
    PyObject *importer = PyImport_ImportModuleAttrString("_pf_embed", "ScriptImporter");
    PyObject *meta_path = PySys_GetAttrString("meta_path");
    int err = importer == NULL || meta_path == NULL
        || PyList_Append(meta_path, importer) < 0;
    Py_XDECREF(meta_path);
    Py_XDECREF(importer);
    return err ? PyStatus_Error("can't install the importer of scripts") : PyStatus_Ok();
}

PyStatus
_PyPF_InitStreams(PyThreadState *Py_UNUSED(tstate))
{
    static const char *const names[][3] = {
        {"stdin", "__stdin__", NULL},
        {"stdout", "__stdout__", "stdout"},
        {"stderr", "__stderr__", "stderr"},
    };
    for (size_t i = 0; i < Py_ARRAY_LENGTH(names); i++) {
        PyObject *stream = names[i][2] == NULL ? Py_NewRef(Py_None)
            : PyImport_ImportModuleAttrString("_pf_embed", names[i][2]);
        int err = stream == NULL
            || PySys_SetObject(names[i][0], stream) < 0
            || PySys_SetObject(names[i][1], stream) < 0;
        Py_XDECREF(stream);
        if (err) {
            return PyStatus_Error("can't initialize the streams of sys");
        }
    }
    return PyStatus_Ok();
}

PyStatus
PyPF_Initialize(const PyPF_Embed *given)
{
    embed = *given;

    PyPreConfig preconfig;
    PyPreConfig_InitIsolatedConfig(&preconfig);
    preconfig.utf8_mode = 1;
    PyStatus status = Py_PreInitialize(&preconfig);
    if (PyStatus_Exception(status)) {
        return status;
    }

    PyConfig config;
    PyConfig_InitIsolatedConfig(&config);
    config.site_import = 0;
    config.install_signal_handlers = 0;
    config.use_hash_seed = 1;
    config.hash_seed = 0;
    config.write_bytecode = 0;
    config.pathconfig_warnings = 0;
    config.module_search_paths_set = 1;

    wchar_t **empty[] = {
        &config.program_name, &config.executable, &config.base_executable,
        &config.home, &config.prefix, &config.base_prefix, &config.exec_prefix,
        &config.base_exec_prefix, &config.stdlib_dir, &config.platlibdir,
    };
    for (size_t i = 0; i < Py_ARRAY_LENGTH(empty) && !PyStatus_Exception(status); i++) {
        status = PyConfig_SetString(&config, empty[i], L"");
    }
    for (size_t i = 0; i < given->npaths && !PyStatus_Exception(status); i++) {
        wchar_t *path = Py_DecodeLocale(given->paths[i], NULL);
        if (path == NULL) {
            status = PyStatus_NoMemory();
            break;
        }
        status = PyWideStringList_Append(&config.module_search_paths, path);
        PyMem_RawFree(path);
    }
    if (!PyStatus_Exception(status)) {
        status = Py_InitializeFromConfig(&config);
    }
    PyConfig_Clear(&config);
    return status;
}
