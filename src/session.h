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

#ifndef SESSION_H
#define SESSION_H

#include <stdbool.h>
#include <stdint.h>

#define MAX_ARGC (32)


struct SDL_RWops;
struct future;

struct arg_desc{
    int   argc;
    char *argv[MAX_ARGC + 1];
};

bool     Session_Init(void);
void     Session_Shutdown(void);
bool     Session_ServiceRequests(struct future *result);

void     Session_RequestSave(const char *path);
void     Session_RequestLoad(const char *path);

/* A pushed or executed script is a part of the game that is being played, as a
 * scene of a mission is, unless it starts a 'new_game': the replay kept begins
 * anew with it, and ends when the session stack is popped below it.
 */
void     Session_RequestPush(const char *script, int argc, char **argv, bool new_game);
void     Session_RequestPop(int argc, char **argv);
void     Session_RequestPopToRoot(int argc, char **argv);
void     Session_RequestExec(const char *script, int argc, char **argv, bool new_game);
/* Puts the running session and its stack aside and starts the one a replay
 * is viewed in: 'path' is its script, or with 'from_save' a saved session.
 * A script is told the stack is as deep as it was when recorded, 'depth'.
 * Session_RequestReturn brings back what was put aside.
 */
void     Session_RequestView(bool from_save, const char *path, int depth, int argc, char **argv);
/* Loads a session within a viewing */
void     Session_RequestViewLoad(const char *path);
void     Session_RequestReturn(void);
/* The session viewed stays the running one, and what was put aside is dropped */
void     Session_KeepViewed(void);
int      Session_StackDepth(void);
uint64_t Session_ChangeTick(void);

#endif

