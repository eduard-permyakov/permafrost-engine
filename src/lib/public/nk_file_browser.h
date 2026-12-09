/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2020-2026 Eduard Permyakov 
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

#ifndef NK_FILE_BROWSER_H
#define NK_FILE_BROWSER_H

#include "pf_nuklear.h"
#include <stdbool.h>

#define NK_MAX_PATH_LEN (512)

struct nk_fb_state{
    nk_flags flags;                      /* nk_panel_flags */
    char     name[128];                  /* unique name for the instance */
    char     directory[NK_MAX_PATH_LEN]; /* path of the current selected directory */
    char     selected[NK_MAX_PATH_LEN];  /* empty string for no selection */
};

struct file{
    bool is_dir;
    char name[NK_MAX_PATH_LEN];
};

enum nk_fb_read{
    NK_FB_READ_LIST,
    NK_FB_READ_PLACES,
};

/* What the browser reads from the machine, as lines of text: a directory's
 * entries, or the places. Returns what the browser shows in their place, as a
 * journal of the input may have it.
 */
typedef const char *(*nk_fb_read_hook)(enum nk_fb_read what, const char *live);

void         nk_file_browser(struct nk_context *ctx, struct nk_fb_state *state);
struct file *nk_file_list(const char *dir, size_t *out_size);
void         nk_file_browser_set_read_hook(nk_fb_read_hook hook);

#endif

