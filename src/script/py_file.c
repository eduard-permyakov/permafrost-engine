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

#include "py_file.h"
#include "py_compat.h"
#include "../main.h"
#include "../lib/public/pf_string.h"

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#define LINE_CHUNK (256)

typedef struct {
    PyObject_HEAD
    FILE     *fp;       /* NULL once closed */
    PyObject *name;
    char      mode[5];
    bool      binary;
    bool      readable;
    bool      writable;
}PyFileObj;

static PyObject *PyFileObj_open(PyObject *self, PyObject *args, PyObject *kwargs);
static void      PyFileObj_dealloc(PyFileObj *self);
static PyObject *PyFileObj_repr(PyFileObj *self);
static PyObject *PyFileObj_iter(PyObject *self);
static PyObject *PyFileObj_iternext(PyFileObj *self);

static PyObject *PyFileObj_read(PyFileObj *self, PyObject *args);
static PyObject *PyFileObj_readline(PyFileObj *self, PyObject *args);
static PyObject *PyFileObj_readlines(PyFileObj *self);
static PyObject *PyFileObj_write(PyFileObj *self, PyObject *obj);
static PyObject *PyFileObj_writelines(PyFileObj *self, PyObject *lines);
static PyObject *PyFileObj_flush(PyFileObj *self);
static PyObject *PyFileObj_seek(PyFileObj *self, PyObject *args);
static PyObject *PyFileObj_tell(PyFileObj *self);
static PyObject *PyFileObj_close(PyFileObj *self);
static PyObject *PyFileObj_readable(PyFileObj *self);
static PyObject *PyFileObj_writable(PyFileObj *self);
static PyObject *PyFileObj_seekable(PyFileObj *self);
static PyObject *PyFileObj_enter(PyFileObj *self);
static PyObject *PyFileObj_exit(PyFileObj *self, PyObject *args);
static PyObject *PyFileObj_get_closed(PyFileObj *self, void *closure);
static PyObject *PyFileObj_get_name(PyFileObj *self, void *closure);
static PyObject *PyFileObj_get_mode(PyFileObj *self, void *closure);

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

/* The folders, relative to the base directory, under which files are opened.
 * The whole of it is only read: under it lie the libraries and programs that
 * run the scripts, and the scripts themselves.
 */
static const struct{
    const char *path;
    bool        writable;
}s_roots[] = {
    {"assets",  true },
    {"replays", true },
    {"scripts", false},
    {".",       false},
};

/* The further folder named on the command line, for reading and writing */
static char s_extra_root[PATH_MAX];

static PyMethodDef PyFileObj_methods[] = {
    {"read",       (PyCFunction)PyFileObj_read,       METH_VARARGS, "Read up to a number of bytes."},
    {"readline",   (PyCFunction)PyFileObj_readline,   METH_VARARGS, "Read one line."},
    {"readlines",  (PyCFunction)PyFileObj_readlines,  METH_NOARGS,  "Read the remaining lines."},
    {"write",      (PyCFunction)PyFileObj_write,      METH_O,       "Write a string."},
    {"writelines", (PyCFunction)PyFileObj_writelines, METH_O,       "Write every string of a sequence."},
    {"flush",      (PyCFunction)PyFileObj_flush,      METH_NOARGS,  "Flush what has been written."},
    {"seek",       (PyCFunction)PyFileObj_seek,       METH_VARARGS, "Move the file position."},
    {"tell",       (PyCFunction)PyFileObj_tell,       METH_NOARGS,  "Get the file position."},
    {"close",      (PyCFunction)PyFileObj_close,      METH_NOARGS,  "Close the file."},
    /* Asked by io.TextIOWrapper, through which the standard library reads source */
    {"readable",   (PyCFunction)PyFileObj_readable,   METH_NOARGS,  "Whether the file can be read."},
    {"writable",   (PyCFunction)PyFileObj_writable,   METH_NOARGS,  "Whether the file can be written."},
    {"seekable",   (PyCFunction)PyFileObj_seekable,   METH_NOARGS,  "Whether the file position can be moved."},
    {"__enter__",  (PyCFunction)PyFileObj_enter,      METH_NOARGS,  "Return the file."},
    {"__exit__",   (PyCFunction)PyFileObj_exit,       METH_VARARGS, "Close the file."},
    {NULL}
};

static PyGetSetDef PyFileObj_getset[] = {
    {"closed", (getter)PyFileObj_get_closed, NULL, "Whether the file has been closed.", NULL},
    {"name",   (getter)PyFileObj_get_name,   NULL, "The path the file was opened by.", NULL},
    {"mode",   (getter)PyFileObj_get_mode,   NULL, "The mode the file was opened in.", NULL},
    {NULL}
};

static PyTypeObject PyFileObj_type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name      = "file",
    .tp_basicsize = sizeof(PyFileObj),
    .tp_dealloc   = (destructor)PyFileObj_dealloc,
    .tp_repr      = (reprfunc)PyFileObj_repr,
    .tp_flags     = Py_TPFLAGS_DEFAULT,
    .tp_doc       = "A file of one of the folders that scripts are let into.",
    .tp_iter      = PyFileObj_iter,
    .tp_iternext  = (iternextfunc)PyFileObj_iternext,
    .tp_methods   = PyFileObj_methods,
    .tp_getset    = PyFileObj_getset,
};

static PyMethodDef s_open_def = {
    "open", (PyCFunction)PyFileObj_open, METH_VARARGS | METH_KEYWORDS,
    "Open a file of one of the folders that scripts are let into."
};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

/* The path with every link followed, of the file or, for one yet to be made,
 * of the folder it goes in.
 */
static bool resolve(const char *path, char out[PATH_MAX])
{
#if defined(_WIN32)
    return (_fullpath(out, path, PATH_MAX) != NULL);
#else
    if(realpath(path, out))
        return true;
    if(errno != ENOENT)
        return false;

    /* A link that leads nowhere would be followed by the open that makes it */
    struct stat st;
    if(0 == lstat(path, &st))
        return false;

    char dir[PATH_MAX];
    if(strlen(path) >= sizeof(dir))
        return false;
    pf_strlcpy(dir, path, sizeof(dir));

    char *slash = strrchr(dir, '/');
    const char *name = slash ? path + (slash - dir) + 1 : path;
    if(slash) {
        slash[slash == dir ? 1 : 0] = '\0';
    }else{
        pf_strlcpy(dir, ".", sizeof(dir));
    }
    if(!*name || !strcmp(name, ".") || !strcmp(name, ".."))
        return false;
    if(!realpath(dir, out))
        return false;
    if(strlen(out) + strlen(name) + 2 > PATH_MAX)
        return false;
    pf_strlcat(out, "/", PATH_MAX);
    pf_strlcat(out, name, PATH_MAX);
    return true;
#endif
}

/* The part of a resolved path that lies under the folder 'root', or NULL */
static const char *path_under(const char *resolved, const char *root)
{
    size_t len = strlen(root);
    while(len && (root[len-1] == '/' || root[len-1] == '\\'))
        len--;
    if(strncmp(resolved, root, len) || (resolved[len] != '/' && resolved[len] != '\\'))
        return NULL;
    return resolved + len + 1;
}

/* The part of a resolved path under one of the folders that may be opened for
 * reading or for writing, with that folder in 'root'
 */
static const char *find_root(const char *resolved, bool write, char root[PATH_MAX])
{
    for(int i = 0; i < sizeof(s_roots)/sizeof(s_roots[0]); i++) {
        if(write && !s_roots[i].writable)
            continue;
        char path[PATH_MAX];
        pf_snprintf(path, sizeof(path), "%s/%s", g_basepath, s_roots[i].path);
        if(!resolve(path, root))
            continue;
        const char *ret = path_under(resolved, root);
        if(ret)
            return ret;
    }
    if(!s_extra_root[0])
        return NULL;
    pf_strlcpy(root, s_extra_root, PATH_MAX);
    return path_under(resolved, root);
}

#if !defined(_WIN32)

/* Opens 'rest', in which there are no links, from the folder 'root' one name at
 * a time: a link put in its way after the path was resolved is not followed.
 */
static int open_beneath(const char *root, const char *rest, int flags)
{
    const int dirflags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int dir = open(root, dirflags);
    if(dir < 0)
        return -1;

    const char *slash;
    while((slash = strchr(rest, '/'))) {
        char name[PATH_MAX];
        pf_snprintf(name, sizeof(name), "%.*s", (int)(slash - rest), rest);
        int next = openat(dir, name, dirflags);
        int err = errno;
        close(dir);
        errno = err;
        if(next < 0)
            return -1;
        dir = next;
        rest = slash + 1;
    }

    /* A FIFO with nothing at its other end would hold the engine up */
    int ret = openat(dir, rest, flags | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0666);
    int err = errno;
    close(dir);
    errno = err;
    return ret;
}

#endif

/* Opens a regular file under one of the allowed folders, as fopen would. Returns
 * NULL with errno set.
 */
static FILE *open_allowed(const char *path, char kind, bool plus)
{
    char resolved[PATH_MAX], root[PATH_MAX];
    if(!resolve(path, resolved))
        return NULL;

    bool write = plus || (kind != 'r');
    const char *rest = find_root(resolved, write, root);
    if(!rest) {
        errno = EACCES;
        return NULL;
    }

#if defined(_WIN32)
    int flags = _O_BINARY | (plus ? _O_RDWR : write ? _O_WRONLY : _O_RDONLY);
#else
    int flags = plus ? O_RDWR : write ? O_WRONLY : O_RDONLY;
#endif
    switch(kind) {
    case 'w': flags |= O_CREAT;            break;
    case 'a': flags |= O_CREAT | O_APPEND; break;
    case 'x': flags |= O_CREAT | O_EXCL;   break;
    }

    /* Nothing is emptied before it is known to be a regular file */
#if defined(_WIN32)
    int fd;
    if(_sopen_s(&fd, resolved, flags, _SH_DENYNO, _S_IREAD | _S_IWRITE))
        return NULL;
    struct _stat64 st;
    int statres = _fstat64(fd, &st);
#else
    int fd = open_beneath(root, rest, flags);
    if(fd < 0)
        return NULL;
    struct stat st;
    int statres = fstat(fd, &st);
#endif

    int err = 0;
    if(statres != 0)
        err = errno;
    else if((st.st_mode & S_IFMT) != S_IFREG)
        err = (st.st_mode & S_IFMT) == S_IFDIR ? EISDIR : EACCES;
#if defined(_WIN32)
    else if(kind == 'w' && _chsize_s(fd, 0) != 0)
        err = errno;
#else
    else if(kind == 'w' && ftruncate(fd, 0) != 0)
        err = errno;
#endif

    /* Always binary underneath: no line end is rewritten */
    char fmode[4];
    pf_snprintf(fmode, sizeof(fmode), "%c%sb", kind == 'x' ? 'w' : kind, plus ? "+" : "");

    FILE *ret = NULL;
    if(!err) {
#if defined(_WIN32)
        ret = _fdopen(fd, fmode);
#else
        ret = fdopen(fd, fmode);
#endif
        if(!ret)
            err = errno;
    }
    if(!ret) {
#if defined(_WIN32)
        _close(fd);
#else
        close(fd);
#endif
        errno = err;
    }
    return ret;
}

static bool check_open(PyFileObj *self)
{
    if(!self->fp) {
        PyErr_SetString(PyExc_ValueError, "I/O operation on closed file");
        return false;
    }
    return true;
}

static bool check_readable(PyFileObj *self)
{
    if(!check_open(self))
        return false;
    if(!self->readable) {
        PyErr_SetString(PyExc_OSError, "File not open for reading");
        return false;
    }
    return true;
}

static bool check_writable(PyFileObj *self)
{
    if(!check_open(self))
        return false;
    if(!self->writable) {
        PyErr_SetString(PyExc_OSError, "File not open for writing");
        return false;
    }
    return true;
}

/* Bytes of a text file that are no UTF-8 go through unchanged */
static PyObject *make_result(PyFileObj *self, const char *buff, size_t size)
{
    if(self->binary)
        return PyBytes_FromStringAndSize(buff, size);
    return PyUnicode_DecodeUTF8(buff, size, "surrogateescape");
}

/* Reads until 'limit' bytes, the end of the file or, with 'line', a line end.
 * A text is not cut within a character.
 */
static PyObject *read_upto(PyFileObj *self, Py_ssize_t limit, bool line)
{
    char *buff = NULL;
    size_t size = 0, capacity = 0;
    int c;

    clearerr(self->fp);
    while(true) {
        if(limit >= 0 && size >= (size_t)limit) {
            if(self->binary || size == 0)
                break;
            c = getc(self->fp);
            if(c == EOF)
                break;
            if((c & 0xc0) != 0x80) {
                ungetc(c, self->fp);
                break;
            }
        }else{
            c = getc(self->fp);
            if(c == EOF)
                break;
        }
        if(size == capacity) {
            capacity = capacity ? capacity * 2 : LINE_CHUNK;
            char *grown = PyMem_Realloc(buff, capacity);
            if(!grown) {
                PyMem_Free(buff);
                return PyErr_NoMemory();
            }
            buff = grown;
        }
        buff[size++] = c;
        if(line && c == '\n')
            break;
    }

    if(ferror(self->fp)) {
        PyMem_Free(buff);
        return PyErr_SetFromErrno(PyExc_OSError);
    }
    PyObject *ret = make_result(self, buff ? buff : "", size);
    PyMem_Free(buff);
    return ret;
}

static bool parse_mode(const char *mode, char out[5], bool *binary,
                       bool *readable, bool *writable)
{
    char kind = '\0';
    bool plus = false, bin = false;

    for(const char *curr = mode; *curr; curr++) {
        switch(*curr) {
        case 'r': case 'w': case 'a': case 'x':
            if(kind)
                return false;
            kind = *curr;
            break;
        case '+':
            plus = true;
            break;
        case 'b':
            bin = true;
            break;
        case 't':
        case 'U':
            break;
        default:
            return false;
        }
    }
    if(!kind)
        return false;

    pf_snprintf(out, 5, "%c%s%s", kind, plus ? "+" : "", bin ? "b" : "");
    *binary = bin;
    *readable = plus || (kind == 'r');
    *writable = plus || (kind != 'r');
    return true;
}

static PyObject *PyFileObj_open(PyObject *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"file", "mode", NULL};
    const char *path, *mode = "r";
    PyObject *name;

    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "O|s", kwlist, &name, &mode))
        return NULL;
    if(!PyArg_Parse(name, "s", &path))
        return NULL;

    char cmode[5];
    bool binary, readable, writable;
    if(!parse_mode(mode, cmode, &binary, &readable, &writable)) {
        PyErr_Format(PyExc_ValueError, "invalid mode: '%s'", mode);
        return NULL;
    }

    PyFileObj *ret = PyObject_New(PyFileObj, &PyFileObj_type);
    if(!ret)
        return NULL;

    ret->fp = NULL;
    ret->name = Py_NewRef(name);
    pf_strlcpy(ret->mode, cmode, sizeof(ret->mode));
    ret->binary = binary;
    ret->readable = readable;
    ret->writable = writable;

    ret->fp = open_allowed(path, cmode[0], cmode[1] == '+');
    if(!ret->fp) {
        PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, name);
        Py_DECREF(ret);
        return NULL;
    }
    return (PyObject*)ret;
}

static void PyFileObj_dealloc(PyFileObj *self)
{
    if(self->fp)
        fclose(self->fp);
    Py_XDECREF(self->name);
    Py_TYPE(self)->tp_free((PyObject*)self);
}

static PyObject *PyFileObj_repr(PyFileObj *self)
{
    return PyUnicode_FromFormat("<%s file %R, mode '%s'>", 
        self->fp ? "open" : "closed", self->name, self->mode);
}

static PyObject *PyFileObj_iter(PyObject *self)
{
    if(!check_readable((PyFileObj*)self))
        return NULL;
    return Py_NewRef(self);
}

static PyObject *PyFileObj_iternext(PyFileObj *self)
{
    if(!check_readable(self))
        return NULL;
    PyObject *ret = read_upto(self, -1, true);
    if(ret && PyObject_Length(ret) == 0)
        Py_CLEAR(ret);
    return ret;
}

static PyObject *PyFileObj_read(PyFileObj *self, PyObject *args)
{
    Py_ssize_t limit = -1;
    if(!PyArg_ParseTuple(args, "|n", &limit) || !check_readable(self))
        return NULL;
    return read_upto(self, limit, false);
}

static PyObject *PyFileObj_readline(PyFileObj *self, PyObject *args)
{
    Py_ssize_t limit = -1;
    if(!PyArg_ParseTuple(args, "|n", &limit) || !check_readable(self))
        return NULL;
    return read_upto(self, limit, true);
}

static PyObject *PyFileObj_readlines(PyFileObj *self)
{
    if(!check_readable(self))
        return NULL;
    return PySequence_List((PyObject*)self);
}

static PyObject *PyFileObj_write(PyFileObj *self, PyObject *obj)
{
    if(!check_writable(self))
        return NULL;

    PyObject *ret = NULL;
    Py_ssize_t count;
    Py_buffer view;

    if(self->binary) {
        if(PyObject_GetBuffer(obj, &view, PyBUF_SIMPLE) < 0)
            return NULL;
        count = view.len;
        if(fwrite(view.buf, 1, view.len, self->fp) == (size_t)view.len)
            ret = PyLong_FromSsize_t(count);
        else
            PyErr_SetFromErrno(PyExc_OSError);
        PyBuffer_Release(&view);
        return ret;
    }

    if(!PyUnicode_Check(obj)) {
        PyErr_Format(PyExc_TypeError, "write() argument must be str, not %s", Py_TYPE(obj)->tp_name);
        return NULL;
    }
    PyObject *encoded = PyUnicode_AsEncodedString(obj, "utf-8", "surrogateescape");
    if(!encoded)
        return NULL;
    size_t size = PyBytes_GET_SIZE(encoded);
    if(fwrite(PyBytes_AS_STRING(encoded), 1, size, self->fp) == size)
        ret = PyLong_FromSsize_t(PyUnicode_GET_LENGTH(obj));
    else
        PyErr_SetFromErrno(PyExc_OSError);
    Py_DECREF(encoded);
    return ret;
}

static PyObject *PyFileObj_writelines(PyFileObj *self, PyObject *lines)
{
    if(!check_writable(self))
        return NULL;

    PyObject *iter = PyObject_GetIter(lines);
    if(!iter)
        return NULL;

    PyObject *line;
    while((line = PyIter_Next(iter))) {
        PyObject *written = PyFileObj_write(self, line);
        Py_DECREF(line);
        if(!written)
            break;
        Py_DECREF(written);
    }
    Py_DECREF(iter);

    if(PyErr_Occurred())
        return NULL;
    Py_RETURN_NONE;
}

static PyObject *PyFileObj_flush(PyFileObj *self)
{
    if(!check_open(self))
        return NULL;
    if(fflush(self->fp) != 0)
        return PyErr_SetFromErrno(PyExc_OSError);
    Py_RETURN_NONE;
}

static PyObject *PyFileObj_seek(PyFileObj *self, PyObject *args)
{
    long offset;
    int whence = SEEK_SET;
    if(!PyArg_ParseTuple(args, "l|i", &offset, &whence) || !check_open(self))
        return NULL;
    if(fseek(self->fp, offset, whence) != 0)
        return PyErr_SetFromErrno(PyExc_OSError);
    return PyLong_FromLong(ftell(self->fp));
}

static PyObject *PyFileObj_tell(PyFileObj *self)
{
    if(!check_open(self))
        return NULL;
    long ret = ftell(self->fp);
    if(ret < 0)
        return PyErr_SetFromErrno(PyExc_OSError);
    return PyLong_FromLong(ret);
}

static PyObject *PyFileObj_close(PyFileObj *self)
{
    if(self->fp) {
        int status = fclose(self->fp);
        self->fp = NULL;
        if(status != 0)
            return PyErr_SetFromErrno(PyExc_OSError);
    }
    Py_RETURN_NONE;
}

static PyObject *PyFileObj_readable(PyFileObj *self)
{
    return check_open(self) ? PyBool_FromLong(self->readable) : NULL;
}

static PyObject *PyFileObj_writable(PyFileObj *self)
{
    return check_open(self) ? PyBool_FromLong(self->writable) : NULL;
}

static PyObject *PyFileObj_seekable(PyFileObj *self)
{
    if(!check_open(self))
        return NULL;
    Py_RETURN_TRUE;
}

static PyObject *PyFileObj_enter(PyFileObj *self)
{
    if(!check_open(self))
        return NULL;
    return Py_NewRef((PyObject*)self);
}

static PyObject *PyFileObj_exit(PyFileObj *self, PyObject *args)
{
    PyObject *ret = PyFileObj_close(self);
    if(!ret)
        return NULL;
    Py_DECREF(ret);
    Py_RETURN_FALSE;
}

static PyObject *PyFileObj_get_closed(PyFileObj *self, void *closure)
{
    return PyBool_FromLong(!self->fp);
}

static PyObject *PyFileObj_get_name(PyFileObj *self, void *closure)
{
    return Py_NewRef(self->name);
}

static PyObject *PyFileObj_get_mode(PyFileObj *self, void *closure)
{
    return PyUnicode_FromString(self->mode);
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool S_File_Init(void)
{
    /* The command line alone names it: nothing of a script's can change it */
    char arg[PATH_MAX];
    s_extra_root[0] = '\0';
    if(Engine_GetArg("files-dir", sizeof(arg), arg) && !resolve(arg, s_extra_root)) {
        fprintf(stderr, "No folder for scripts' files at %s\n", arg);
        s_extra_root[0] = '\0';
    }

    if(S_ReadyType(&PyFileObj_type) < 0)
        return false;

    PyObject *builtins = PyImport_ImportModule("builtins");
    if(!builtins)
        return false;

    PyObject *func = PyCFunction_NewEx(&s_open_def, NULL, NULL);
    PyObject *module = PyUnicode_FromString("builtins");
    bool ret = func && module
            && PyObject_SetAttrString(func, "__module__", module) == 0
            && PyObject_SetAttrString(builtins, "open", func) == 0;

    Py_XDECREF(module);
    Py_XDECREF(func);
    Py_DECREF(builtins);
    return ret;
}

bool S_File_Check(PyObject *obj)
{
    return Py_IS_TYPE(obj, &PyFileObj_type);
}

FILE *S_File_FP(PyObject *obj)
{
    assert(S_File_Check(obj));
    return ((PyFileObj*)obj)->fp;
}
