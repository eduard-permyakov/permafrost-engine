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

#if defined(__linux__)
#define _GNU_SOURCE
#endif

#include "public/watchdog.h"
#include "../lib/public/lockfree.h"

#include <stdint.h>

#if defined(__linux__) && (!defined(NDEBUG) || defined(PF_WATCHDOG))

#include <SDL.h>
#include <dirent.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Longer than the longest single step of a load or a save in a debug build */
#define WATCHDOG_HANG_S     (30)
#define WATCHDOG_POLL_MS    (500)
/* How long a thread is given to tell its stack: one that has blocked the signal never does */
#define WATCHDOG_TELL_MS    (1000)
#define WATCHDOG_MAX_DEPTH  (64)
#define WATCHDOG_SIGNAL     (SIGRTMIN + 5)

static uint32_t     s_beats;
static uint32_t     s_told;
static int          s_quit;
static SDL_Thread  *s_thread;

static const int    s_crash_signals[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static pid_t thread_id(void)
{
    return syscall(SYS_gettid);
}

/* Nothing here may allocate or take a lock: it runs in signal handlers */
static void tell(const char *str)
{
    ssize_t n = write(STDERR_FILENO, str, strlen(str));
    (void)n;
}

static void tell_num(unsigned num)
{
    char buff[16];
    int i = sizeof(buff) - 1;
    buff[i] = '\0';
    do{
        buff[--i] = '0' + num % 10;
        num /= 10;
    }while(num);
    tell(buff + i);
}

static void tell_own_stack(void)
{
    void *frames[WATCHDOG_MAX_DEPTH];
    int n = backtrace(frames, WATCHDOG_MAX_DEPTH);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
}

static void on_tell_signal(int sig)
{
    int err = errno;
    tell_own_stack();
    LF_STORE(&s_told, LF_LOAD(&s_told, LF_RLX) + 1, LF_REL);
    errno = err;
}

/* The signal's default action is back in place by now, so that returning to the
 * faulting instruction, or to abort(), ends the process as it would have ended */
static void on_crash_signal(int sig)
{
    int err = errno;
    tell("[watchdog] crash, signal ");
    tell_num(sig);
    tell(", thread ");
    tell_num(thread_id());
    tell("\n");
    tell_own_stack();
    errno = err;
}

static void tell_thread(pid_t tid)
{
    char path[64], name[32] = "";
    snprintf(path, sizeof(path), "/proc/self/task/%d/comm", (int)tid);
    int fd = open(path, O_RDONLY);
    if(fd >= 0) {
        ssize_t n = read(fd, name, sizeof(name) - 1);
        name[n > 0 ? n - 1 : 0] = '\0';
        close(fd);
    }
    fprintf(stderr, "[watchdog] thread %d %s\n", (int)tid, name);
    fflush(stderr);

    uint32_t told = LF_LOAD(&s_told, LF_ACQ);
    if(syscall(SYS_tgkill, getpid(), tid, WATCHDOG_SIGNAL) != 0)
        return;
    for(int i = 0; i < WATCHDOG_TELL_MS && LF_LOAD(&s_told, LF_ACQ) == told; i++) {
        SDL_Delay(1);
    }
}

static void tell_all_threads(void)
{
    DIR *dir = opendir("/proc/self/task");
    if(!dir)
        return;
    struct dirent *entry;
    while((entry = readdir(dir))) {
        pid_t tid = atoi(entry->d_name);
        if(tid > 0 && tid != thread_id()) {
            tell_thread(tid);
        }
    }
    closedir(dir);
}

/* Its own waits are counted and not the clock, so that a process that was
 * stopped, or a machine that slept, is not taken for a hang */
static int watchdog_threadfn(void *unused)
{
    uint32_t seen = LF_LOAD(&s_beats, LF_ACQ);
    int waited_ms = 0;
    bool hung = false;

    while(!LF_LOAD(&s_quit, LF_ACQ)) {

        SDL_Delay(WATCHDOG_POLL_MS);
        uint32_t beats = LF_LOAD(&s_beats, LF_ACQ);
        /* Starting up may take longer; the first frame ends it */
        if(beats == 0)
            continue;
        if(beats != seen) {
            if(hung) {
                fprintf(stderr, "[watchdog] the engine goes on\n");
            }
            seen = beats;
            waited_ms = 0;
            hung = false;
            continue;
        }
        waited_ms += WATCHDOG_POLL_MS;
        if(hung || waited_ms < WATCHDOG_HANG_S * 1000)
            continue;
        hung = true;
        fprintf(stderr, "[watchdog] no frame for %d s; every thread's stack:\n", WATCHDOG_HANG_S);
        tell_all_threads();
        fprintf(stderr, "[watchdog] end of the stacks\n");
    }
    return 0;
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void Watchdog_Init(void)
{
    /* The first call loads the unwinder, which a signal handler must not */
    void *frames[1];
    backtrace(frames, 1);

    struct sigaction action = {0};
    action.sa_handler = on_tell_signal;
    action.sa_flags = SA_RESTART;
    sigaction(WATCHDOG_SIGNAL, &action, NULL);

    action.sa_handler = on_crash_signal;
    action.sa_flags = SA_RESETHAND;
    for(int i = 0; i < sizeof(s_crash_signals) / sizeof(s_crash_signals[0]); i++) {
        sigaction(s_crash_signals[i], &action, NULL);
    }

    LF_STORE(&s_quit, 0, LF_REL);
    s_thread = SDL_CreateThread(watchdog_threadfn, "watchdog", NULL);
}

void Watchdog_Shutdown(void)
{
    if(!s_thread)
        return;
    LF_STORE(&s_quit, 1, LF_REL);
    SDL_WaitThread(s_thread, NULL);
    s_thread = NULL;
}

void Watchdog_Beat(void)
{
    LF_STORE(&s_beats, LF_LOAD(&s_beats, LF_RLX) + 1, LF_REL);
}

#else

void Watchdog_Init(void) {}
void Watchdog_Shutdown(void) {}
void Watchdog_Beat(void) {}

#endif

