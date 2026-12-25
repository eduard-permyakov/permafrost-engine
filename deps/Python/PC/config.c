/* Permafrost Engine: the built-in modules of a Windows build, those that
 * Modules/Setup.bootstrap.in and Modules/config.c.in give any other one. Modules
 * with files, processes, clocks, native code or the environment stay out */

#include "Python.h"

extern PyObject* PyInit__pf_embed(void);
extern PyObject* PyInit__collections(void);
extern PyObject* PyInit__functools(void);
extern PyObject* PyInit__heapq(void);
extern PyObject* PyInit__io(void);
extern PyObject* PyInit__math_integer(void);
extern PyObject* PyInit__operator(void);
extern PyObject* PyInit__types(void);
extern PyObject* PyInit__typing(void);
extern PyObject* PyInit__weakref(void);
extern PyObject* PyInit_array(void);
extern PyObject* PyInit_itertools(void);
extern PyObject* PyInit_math(void);

extern PyObject* PyInit__imp(void);
extern PyObject* PyInit_gc(void);
extern PyObject* PyInit__ast(void);
extern PyObject* _PyWarnings_Init(void);
extern PyObject* PyInit__string(void);

struct _inittab _PyImport_Inittab[] = {

    {"_pf_embed", PyInit__pf_embed},
    {"_collections", PyInit__collections},
    {"_functools", PyInit__functools},
    {"_heapq", PyInit__heapq},
    {"_io", PyInit__io},
    {"_math_integer", PyInit__math_integer},
    {"_operator", PyInit__operator},
    {"_types", PyInit__types},
    {"_typing", PyInit__typing},
    {"_weakref", PyInit__weakref},
    {"array", PyInit_array},
    {"itertools", PyInit_itertools},
    {"math", PyInit_math},

    /* This lives in import.c */
    {"_imp", PyInit__imp},

    /* This lives in Python/Python-ast.c */
    {"_ast", PyInit__ast},

    /* These entries are here for sys.builtin_module_names */
    {"builtins", NULL},
    {"sys", NULL},

    /* This lives in gcmodule.c */
    {"gc", PyInit_gc},

    /* This lives in _warnings.c */
    {"_warnings", _PyWarnings_Init},

    /* This lives in Objects/unicodeobject.c */
    {"_string", PyInit__string},

    /* Sentinel */
    {0, 0}
};
