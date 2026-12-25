/* Permafrost Engine: what the core calls of the modules posix, _signal, _thread,
 * faulthandler, atexit and _datetime and of the file type of _io, which are not
 * compiled in. There are no signal handlers and no threads started by scripts.
 */

#include "Python.h"
#include "pycore_abstract.h"
#include "pycore_call.h"          // _PyObject_CallNoArgs()
#include "pycore_ceval.h"         // _PyEval_RaiseAsyncExc()
#include "pycore_gc.h"            // _Py_RunGC()
#include "pycore_initconfig.h"    // _PyStatus_OK()
#include "pycore_object.h"
#include "pycore_pylifecycle.h"
#include "pycore_pyerrors.h"
#include "pycore_pystate.h"
#include "pycore_pythread.h"
#include "pycore_typeobject.h"    // _PyObject_LookupSpecial()

#ifdef MS_WINDOWS
#  include <windows.h>
#  include "pycore_fileutils.h"   // _PyOS_getfullpathname()
#  include "pycore_signal.h"      // _PyOS_SigintEvent()
#endif

PyObject *
PyOS_FSPath(PyObject *path)
{
    if (PyUnicode_Check(path) || PyBytes_Check(path)) {
        return Py_NewRef(path);
    }
    PyObject *func = _PyObject_LookupSpecial(path, &_Py_ID(__fspath__));
    if (func == NULL || func == Py_None) {
        Py_XDECREF(func);
        return PyErr_Occurred() ? NULL : PyErr_Format(PyExc_TypeError,
            "expected str, bytes or os.PathLike object, not %T", path);
    }
    PyObject *ret = _PyObject_CallNoArgs(func);
    Py_DECREF(func);
    if (ret != NULL && !PyUnicode_Check(ret) && !PyBytes_Check(ret)) {
        PyErr_Format(PyExc_TypeError, "expected %T.__fspath__() to return str or bytes, "
                     "not %T", path, ret);
        Py_CLEAR(ret);
    }
    return ret;
}

int
_PyErr_CheckSignalsTstate(PyThreadState *Py_UNUSED(tstate))
{
    return 0;
}

int
PyErr_CheckSignals(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    uintptr_t breaker = _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker);
    if (breaker & _PY_GC_SCHEDULED_BIT) {
        _Py_unset_eval_breaker_bit(tstate, _PY_GC_SCHEDULED_BIT);
        _Py_RunGC(tstate);
    }
    if (breaker & _PY_ASYNC_EXCEPTION_BIT) {
        return _PyEval_RaiseAsyncExc(tstate);
    }
    return 0;
}

int
_PyOS_InterruptOccurred(PyThreadState *Py_UNUSED(tstate))
{
    return 0;
}

int
_PySignal_Init(int Py_UNUSED(install_signal_handlers))
{
    return 0;
}

void
_PySignal_Fini(void)
{
}

void
_PyThread_AfterFork(struct _pythread_runtime_state *Py_UNUSED(state))
{
}

PyStatus
_PyFaulthandler_Init(int Py_UNUSED(enable))
{
    return _PyStatus_OK();
}

void
_PyFaulthandler_Fini(void)
{
}

/* Py_FinalizeEx looks at the list */
PyStatus
_PyAtExit_Init(PyInterpreterState *interp)
{
    interp->atexit.callbacks = PyList_New(0);
    return interp->atexit.callbacks ? _PyStatus_OK() : _PyStatus_NO_MEMORY();
}

void
_PyAtExit_Fini(PyInterpreterState *interp)
{
    Py_CLEAR(interp->atexit.callbacks);
}

void
_PyAtExit_Call(PyInterpreterState *Py_UNUSED(interp))
{
}

PyStatus
_PyDateTime_InitTypes(PyInterpreterState *Py_UNUSED(interp))
{
    return _PyStatus_OK();
}

int
_PyFileIO_closed(PyObject *Py_UNUSED(self))
{
    return 0;
}

#ifdef MS_WINDOWS

/* There is no handler that would set the event */
void *
_PyOS_SigintEvent(void)
{
    return NULL;
}

int
_PyOS_getfullpathname(const wchar_t *path, wchar_t **abspath_p)
{
    DWORD size = GetFullPathNameW(path, 0, NULL, NULL);
    if (size == 0) {
        return -1;
    }
    *abspath_p = PyMem_RawMalloc(size * sizeof(wchar_t));
    if (*abspath_p == NULL) {
        return 0;
    }
    DWORD len = GetFullPathNameW(path, size, *abspath_p, NULL);
    if (len == 0 || len >= size) {
        PyMem_RawFree(*abspath_p);
        *abspath_p = NULL;
        return -1;
    }
    return 0;
}

#endif /* MS_WINDOWS */
