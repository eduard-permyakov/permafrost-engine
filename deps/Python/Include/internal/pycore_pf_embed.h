#ifndef Py_INTERNAL_PF_EMBED_H
#define Py_INTERNAL_PF_EMBED_H

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

/* The importer of scripts on sys.meta_path, then the streams of sys. Both take
 * the place of what upstream does with files */
extern PyStatus _PyPF_InitImporter(PyThreadState *tstate);
extern PyStatus _PyPF_InitStreams(PyThreadState *tstate);

/* In place of an iterator of a type of its own, which could not be saved: one
 * over a tuple of what it gives. Steals the iterator, which may be NULL */
extern PyObject *_PyPF_TupleIter(PyObject *iter);

/* Whether the module is the interpreter's own, which scripts can't import */
extern int _PyPF_IsPrivateModule(PyObject *name);

/* A line of a source file with its newline, a new reference; NULL without an
 * exception when the embedder has no such file or line */
extern PyObject *_PyPF_SourceLine(PyObject *filename, int lineno);

#endif
