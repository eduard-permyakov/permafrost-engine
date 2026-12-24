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
 *
 */

/* For O_PATH: a folder on the way need only be passed through */
#if !defined(_WIN32)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include "public/pf_outfile.h"
#include "public/pf_string.h"
#include "../main.h"

#include <SDL_atomic.h>

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#if defined(_WIN32)
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#define MAX_GRANTS  (256)
#define GRANT_LEN   (512)
/* The buffers of those who write are of this size */
#define OUT_LEN     (512)

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

/* The process's alone: no save or hash of the simulation holds them */
static char         s_grants[MAX_GRANTS][GRANT_LEN];
static size_t       s_ngrants;
static size_t       s_next_grant;
static SDL_SpinLock s_grants_lock;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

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

static bool granted(const char *dir)
{
    bool ret = false;
    SDL_AtomicLock(&s_grants_lock);
    for(size_t i = 0; i < s_ngrants && !ret; i++)
        ret = (0 == strcmp(s_grants[i], dir));
    SDL_AtomicUnlock(&s_grants_lock);
    return ret;
}

/* One of the folders that are written in without the player's say */
static bool fixed_folder(const char *dir)
{
    static const char *names[] = {"saves", "replays"};
    for(int i = 0; i < sizeof(names)/sizeof(names[0]); i++) {
        char path[PF_PATH_LEN], resolved[PF_PATH_LEN];
        pf_snprintf(path, sizeof(path), "%s/%s", g_basepath, names[i]);
        if(PF_Path_Resolve(path, resolved) && 0 == strcmp(dir, resolved))
            return true;
    }
    /* The command line's folder is a whole tree, as it is for open() */
    const char *extra = PF_OutFile_FilesDir();
    return (extra[0] && (0 == strcmp(dir, extra) || path_under(dir, extra)));
}

static bool header_is(enum pf_filekind kind, const char *head, size_t len)
{
    static const struct{
        const char *magic;
        size_t      len;
    }magics[] = {
        [PF_FILE_REPLAY]      = {"PFINPUT",        8},
        [PF_FILE_FRAMEBUFFER] = {"P6\n",           3},
        [PF_FILE_PROFILE]     = {"PYPROF1\n",      8},
        [PF_FILE_SCHED_TRACE] = {"PFSCHEDTRACE ", 13},
    };
    if(kind != PF_FILE_SESSION)
        return (len >= magics[kind].len && 0 == memcmp(head, magics[kind].magic, magics[kind].len));

    /* The two lines a session begins with, and the version of this format */
    static const char first[] = "version float 2", second[] = "num_subsessions int ";
    if(len < strlen(first) || memcmp(head, first, strlen(first)))
        return false;
    const char *end = memchr(head, '\n', len);
    if(!end || (end != head + strlen(first) && !(end == head + strlen(first) + 1 && end[-1] == '\r')))
        return false;
    end++;
    return ((size_t)(head + len - end) >= strlen(second) && 0 == memcmp(end, second, strlen(second)));
}

/* Whether the file open at 'fd' is a regular one of the kind */
static bool may_overwrite(int fd, enum pf_filekind kind)
{
#if defined(_WIN32)
    struct _stat64 st;
    if(_fstat64(fd, &st) || (st.st_mode & S_IFMT) != S_IFREG)
        return false;
#else
    struct stat st;
    if(fstat(fd, &st) || !S_ISREG(st.st_mode))
        return false;
#endif
    char head[64];
#if defined(_WIN32)
    int len = _read(fd, head, sizeof(head));
#else
    ssize_t len = read(fd, head, sizeof(head));
#endif
    return (len > 0 && header_is(kind, head, len));
}

static void make_folder(const char *path)
{
#if defined(_WIN32)
    _mkdir(path);
#else
    mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH);
#endif
}

/* The kind of what already stands at 'path', without following a link there */
static bool may_replace(const char *path, enum pf_filekind kind)
{
#if defined(_WIN32)
    int fd;
    if(_sopen_s(&fd, path, _O_RDONLY | _O_BINARY, _SH_DENYNO, 0))
        return (errno == ENOENT);
    bool ret = may_overwrite(fd, kind);
    _close(fd);
#else
    struct stat st;
    if(lstat(path, &st))
        return (errno == ENOENT);
    if(!S_ISREG(st.st_mode))
        return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if(fd < 0)
        return false;
    bool ret = may_overwrite(fd, kind);
    close(fd);
#endif
    return ret;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void PF_OutFile_MakeFolders(void)
{
    static const char *names[] = {"saves", "replays"};
    for(int i = 0; i < sizeof(names)/sizeof(names[0]); i++) {
        char path[PF_PATH_LEN];
        pf_snprintf(path, sizeof(path), "%s/%s", g_basepath, names[i]);
        make_folder(path);
    }
}

const char *PF_OutFile_FilesDir(void)
{
    static char         s_dir[PF_PATH_LEN];
    static bool         s_read;
    static SDL_SpinLock s_lock;

    SDL_AtomicLock(&s_lock);
    if(!s_read) {
        /* The command line alone names it: nothing of a script's can change it */
        char arg[PF_PATH_LEN];
        if(Engine_GetArg("files-dir", sizeof(arg), arg) && !PF_Path_Resolve(arg, s_dir)) {
            fprintf(stderr, "No folder for scripts' files at %s\n", arg);
            s_dir[0] = '\0';
        }
        s_read = true;
    }
    SDL_AtomicUnlock(&s_lock);
    return s_dir;
}

bool PF_Path_Resolve(const char *path, char out[PF_PATH_LEN])
{
#if defined(_WIN32)
    return (_fullpath(out, path, PF_PATH_LEN) != NULL);
#else
    char buff[PATH_MAX];
    if(realpath(path, buff)) {
        pf_strlcpy(out, buff, PF_PATH_LEN);
        return true;
    }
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
    if(!realpath(dir, buff))
        return false;
    if(strlen(buff) + strlen(name) + 2 > PF_PATH_LEN)
        return false;
    pf_snprintf(out, PF_PATH_LEN, "%s/%s", buff, name);
    return true;
#endif
}

#if !defined(_WIN32)

int PF_OpenBeneath(const char *root, const char *rest, int flags)
{
#if defined(O_PATH)
    const int dirflags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
#else
    const int dirflags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
#endif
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

void PF_OutFile_Grant(const char *dir)
{
    if(!*dir || strlen(dir) >= GRANT_LEN || granted(dir))
        return;
    SDL_AtomicLock(&s_grants_lock);
    /* The oldest makes way once all are taken */
    pf_strlcpy(s_grants[s_next_grant], dir, GRANT_LEN);
    s_next_grant = (s_next_grant + 1) % MAX_GRANTS;
    if(s_ngrants < MAX_GRANTS)
        s_ngrants++;
    SDL_AtomicUnlock(&s_grants_lock);
}

bool PF_OutFile_Trusted(const char *dir)
{
    char base[PF_PATH_LEN];
    if(PF_Path_Resolve(g_basepath, base) && (0 == strcmp(dir, base) || path_under(dir, base)))
        return true;
    return granted(dir);
}

bool PF_OutFile_PlayerScene(const char *path, const char *resolved)
{
    static const char *endings[] = {".pfmap", ".pfscene"};

    const char *slash = strrchr(resolved, '/');
#if defined(_WIN32)
    const char *back = strrchr(resolved, '\\');
    if(back && (!slash || back > slash))
        slash = back;
#endif
    if(!slash || slash[1] == '.')
        return false;

    const char *name = slash + 1;
    size_t len = strlen(name);
    bool ending = false;
    for(int i = 0; i < sizeof(endings)/sizeof(endings[0]); i++) {
        size_t elen = strlen(endings[i]);
        ending = ending || (len > elen && 0 == strcmp(name + len - elen, endings[i]));
    }
    if(!ending)
        return false;

    char dir[PF_PATH_LEN];
    pf_snprintf(dir, sizeof(dir), "%.*s", (int)(slash == resolved ? 1 : slash - resolved), resolved);
    if(!granted(dir))
        return false;

    /* What stands there is replaced only if a file itself, not a link */
#if defined(_WIN32)
    struct _stat64 st;
    return (0 == _stat64(path, &st)) ? ((st.st_mode & S_IFMT) == S_IFREG) : (errno == ENOENT);
#else
    struct stat st;
    return (0 == lstat(path, &st)) ? S_ISREG(st.st_mode) : (errno == ENOENT);
#endif
}

bool PF_OutFile_Check(const char *path, enum pf_filekind kind, 
                      char out[PF_PATH_LEN], char *err, size_t errlen)
{
    const char *why = NULL;
    char full[PF_PATH_LEN], dir[PF_PATH_LEN], resolved[PF_PATH_LEN];

#if defined(_WIN32)
    bool absolute = (path[0] == '/' || path[0] == '\\' || (path[0] && path[1] == ':'));
#else
    bool absolute = (path[0] == '/');
#endif
    char saves[PF_PATH_LEN];
    pf_snprintf(saves, sizeof(saves), "%s/saves", g_basepath);

    int len = absolute ? pf_snprintf(full, sizeof(full), "%s", path)
                       : pf_snprintf(full, sizeof(full), "%s/%s/%s", g_basepath, 
                           kind == PF_FILE_REPLAY ? "replays" : "saves", path);
    if(len < 0 || len >= sizeof(full)) {
        why = "The path is too long";
        goto refuse;
    }

    char *slash = strrchr(full, '/');
#if defined(_WIN32)
    char *back = strrchr(full, '\\');
    if(back && (!slash || back > slash))
        slash = back;
#endif
    const char *name = slash ? slash + 1 : "";
    if(!name[0] || name[0] == '.') {
        why = "The file needs a name, and one which does not begin with a dot";
        goto refuse;
    }
#if defined(_WIN32)
    if(strchr(name, ':')) {
        why = "The name of the file must not hold a ':'";
        goto refuse;
    }
#endif
    pf_snprintf(dir, sizeof(dir), "%.*s", (int)(slash == full ? 1 : slash - full), full);

    /* The folder for saves is made when something is first to go in it */
    if(!absolute && kind != PF_FILE_REPLAY) {
        make_folder(saves);
    }else if(absolute && 0 == strcmp(dir, saves)) {
        make_folder(saves);
    }

    if(!PF_Path_Resolve(dir, resolved) || !(fixed_folder(resolved) || granted(resolved))) {
        why = "Files may not be written in that folder";
        goto refuse;
    }
    if(pf_snprintf(out, PF_PATH_LEN, "%s/%s", resolved, name) >= OUT_LEN) {
        why = "The path is too long";
        goto refuse;
    }
    if(!may_replace(out, kind)) {
        why = "What is there already is not a file of this kind, and is not written over";
        goto refuse;
    }
    return true;

refuse:
    out[0] = '\0';
    pf_snprintf(err, errlen, "%s: %s. Saving is possible in %s/saves, %s/replays%s, or in a folder "
        "opened in the file window.", why, path, g_basepath, g_basepath, 
        PF_OutFile_FilesDir()[0] ? ", the --files-dir folder" : "");
    return false;
}

FILE *PF_OutFile_Open(const char *path, enum pf_filekind kind)
{
    bool made = true;
#if defined(_WIN32)
    int fd;
    if(_sopen_s(&fd, path, _O_RDWR | _O_BINARY | _O_CREAT | _O_EXCL, _SH_DENYNO, _S_IREAD | _S_IWRITE)) {
        made = false;
        if(_sopen_s(&fd, path, _O_RDWR | _O_BINARY, _SH_DENYNO, _S_IREAD | _S_IWRITE))
            return NULL;
    }
    if(!made && !(may_overwrite(fd, kind) && 0 == _chsize_s(fd, 0) && 0 == _lseek(fd, 0, SEEK_SET))) {
        _close(fd);
        return NULL;
    }
    FILE *ret = _fdopen(fd, "wb");
    if(!ret)
        _close(fd);
#else
    if(path[0] != '/')
        return NULL;
    int fd = PF_OpenBeneath("/", path + 1, O_RDWR | O_CREAT | O_EXCL);
    if(fd < 0 && errno == EEXIST) {
        made = false;
        fd = PF_OpenBeneath("/", path + 1, O_RDWR);
    }
    if(fd < 0)
        return NULL;
    /* Nothing is emptied before it is known to be of the kind */
    if(!made && !(may_overwrite(fd, kind) && 0 == ftruncate(fd, 0) && 0 == lseek(fd, 0, SEEK_SET))) {
        close(fd);
        return NULL;
    }
    FILE *ret = fdopen(fd, "wb");
    if(!ret)
        close(fd);
#endif
    return ret;
}

