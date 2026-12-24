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

#ifndef PF_OUTFILE_H
#define PF_OUTFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/* Where the engine writes at a script's asking, and how it opens what it writes.
 * A script names a file; only the player, by the file window, adds a folder.
 */

#define PF_PATH_LEN (4096)

enum pf_filekind{
    PF_FILE_SESSION,
    PF_FILE_REPLAY,
    PF_FILE_FRAMEBUFFER,
    PF_FILE_PROFILE,
    PF_FILE_SCHED_TRACE,
};

/* Makes the 'saves' and 'replays' folders of the base directory. Where it can't
 * be written there are none, which is no error.
 */
void        PF_OutFile_MakeFolders(void);

/* The folder named by --files-dir, with its links followed, or "" */
const char *PF_OutFile_FilesDir(void);

/* The path with every link followed, of the file or, for one yet to be made,
 * of the folder it goes in.
 */
bool        PF_Path_Resolve(const char *path, char out[PF_PATH_LEN]);

#if !defined(_WIN32)
/* Opens 'rest', in which there are no links, from the folder 'root' one name at
 * a time: a link put in its way after the path was resolved is not followed.
 */
int         PF_OpenBeneath(const char *root, const char *rest, int flags);
#endif

/* A folder the player has opened in the file window, to be kept for the life of
 * the process. Trusted folders are those, and all that lies in the base folder.
 */
void        PF_OutFile_Grant(const char *dir);
bool        PF_OutFile_Trusted(const char *dir);

/* Whether open() may write at 'path', which resolves to 'resolved', by the
 * player's click alone: a map or a scene in a folder of the file window
 */
bool        PF_OutFile_PlayerScene(const char *path, const char *resolved);

/* Whether a file of the kind may be written at 'path', taken from the kind's own
 * folder if relative. 'out' is the path to hand to PF_OutFile_Open, 'err' says
 * why not and where it may.
 */
bool        PF_OutFile_Check(const char *path, enum pf_filekind kind, 
                             char out[PF_PATH_LEN], char *err, size_t errlen);

/* Opens a path with no links in it for writing from the start. Makes the file,
 * or empties a regular one that is already of the kind.
 */
FILE       *PF_OutFile_Open(const char *path, enum pf_filekind kind);

#endif
