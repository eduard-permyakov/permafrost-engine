/* Permafrost Engine: what an embedder gives the interpreter in place of the
 * operating system. No module with access to files, processes, sockets, native
 * code, the environment or clocks is compiled in, so what scripts can reach of
 * the outside goes through here. Not included by Python.h.
 */
#ifndef PF_EMBED_H
#define PF_EMBED_H

#include <Python.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* The entries sys.path starts with, in UTF-8 */
    const char *const *paths;
    size_t npaths;
    /* The contents of a source file as a new bytes object. NULL without an
     * exception for a file that is not there, or that scripts may not read.
     * The path is in UTF-8, an entry of sys.path or __path__ and a module's
     * place under it, or whatever file name a script gave its code: func has to
     * see to it that the file lies in the script folders, with links and ".."
     * resolved */
    PyObject *(*read_source)(const char *path, void *arg);
    /* What is written to sys.stdout, or for is_err to sys.stderr. When NULL
     * those are the C streams */
    void (*write)(int is_err, const char *text, size_t len, void *arg);
    void *arg;
} PyPF_Embed;

/* In place of Py_Initialize: with no environment, no site, no signal handlers,
 * UTF-8 throughout and hash seed 0. The struct is copied, the strings of paths
 * are not needed after the call. On failure nothing is left initialised that
 * Py_FinalizeEx does not undo */
PyAPI_FUNC(PyStatus) PyPF_Initialize(const PyPF_Embed *embed);

/* The code object of a source file read through read_source, a new reference.
 * The code of a file is kept in the process, over restarts of the interpreter,
 * for as long as its contents stay the same */
PyAPI_FUNC(PyObject *) PyPF_CompileFile(const char *path);
PyAPI_FUNC(void) PyPF_ClearCodeCache(void);

#ifdef __cplusplus
}
#endif
#endif
