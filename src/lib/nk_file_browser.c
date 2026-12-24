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

#define MEM_FILE_SYS MEM_SYS_LIB
#define MEM_FILE_SUB MEM_SUB_LIB_NK_FILE_BROWSER

#include "public/nk_file_browser.h"
#include "public/pf_string.h"
#include "public/pf_outfile.h"
#include "../perf/public/mem.h"
#include "../main.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#if defined(_WIN32)
#include "public/windows.h"
#include <shlobj.h>
#else
#include <unistd.h>
#include <dirent.h>
#include <pwd.h>
#endif

#undef PF_MALLOC
#undef PF_CALLOC
#undef PF_REALLOC
#define PF_MALLOC(_n)       PF_MALLOC_TAGGED((_n), MEM_SYS_LIB, MEM_SUB_LIB_NK_FILE_BROWSER)
#define PF_CALLOC(_c, _n)   PF_CALLOC_TAGGED((_c), (_n), MEM_SYS_LIB, MEM_SUB_LIB_NK_FILE_BROWSER)
#define PF_REALLOC(_p, _n)  PF_REALLOC_TAGGED((_p), (_n), MEM_SYS_LIB, MEM_SUB_LIB_NK_FILE_BROWSER)


#define DEFAULT_FOLDER_ICON     "assets/icons/folder-icon.png"
#define DEFAULT_FILE_ICON       "assets/icons/file-icon.png"
#define DEFAULT_HOME_ICON       "assets/icons/home-icon.png"
#define DEFAULT_DESKTOP_ICON    "assets/icons/desktop-icon.png"
#define DEFAULT_DISK_ICON       "assets/icons/hard-drive-icon.png"
#define SELECTOR_BAR_HEIGHT     (25)
#define BUTTONS_PER_ROW         (6)
#define PLACE_NAME_LEN          (32)
#define MIN(a, b)               ((a) < (b) ? (a) : (b))
#define ARR_SIZE(a)             (sizeof(a)/sizeof((a)[0]))

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static nk_fb_read_hook  s_read_hook;
static const char      *s_place_icons[] = {
    DEFAULT_HOME_ICON,
    DEFAULT_DESKTOP_ICON,
    DEFAULT_DISK_ICON,
};

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

#if defined(_WIN32)

static void fb_path_fix_separator(char *path)
{
    while(*path) {
        if(*path == '\\')
            *path = '/';
        path++;
    }
}

static struct file *fb_get_list(const char *dir, size_t *out_size)
{
    size_t capacity = 256;
    struct file *files = PF_MALLOC(sizeof(struct file) * capacity);
    if(!files)
        return NULL;

    size_t wlen;
    wchar_t wdir[NK_MAX_PATH_LEN + 1];
    mbstowcs_s(&wlen, wdir, NK_MAX_PATH_LEN, dir, strlen(dir));
    wdir[wlen - 1] = '/';
    wdir[wlen + 0] = '*';
    wdir[wlen + 1] = '\0';

    size_t nfiles = 0;
    WIN32_FIND_DATA entry = {0};
    HANDLE handle;

    handle = FindFirstFile(wdir, &entry);
    if(handle == INVALID_HANDLE_VALUE) {
        PF_FREE(files);
        return NULL;
    }

    do{
        if(nfiles == capacity) {
            capacity *= 2;
            struct file *rfiles = PF_REALLOC(files, sizeof(struct file) * capacity);
            if(!rfiles) {
                FindClose(handle);
                PF_FREE(files);
                return NULL;
            }else{
                files = rfiles;
            }
        }

        char cname[MAX_PATH];
        size_t len = WideCharToMultiByte(CP_UTF8, WC_NO_BEST_FIT_CHARS | WC_COMPOSITECHECK | WC_DEFAULTCHAR,
            entry.cFileName, -1, cname, sizeof(cname), NULL, NULL);

        files[nfiles].is_dir = (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
        pf_strlcpy(files[nfiles].name, cname, NK_MAX_PATH_LEN);
        nfiles++;

    }while(FindNextFile(handle, &entry));

    FindClose(handle);

    *out_size = nfiles;
    return files;
}

static void fb_realpath(const char rel[], char abs[])
{
    if(NULL == _fullpath(abs, rel, NK_MAX_PATH_LEN)) {
        abs[0] = '\0';
    }
    fb_path_fix_separator(abs);
}

static bool fb_homedir(char out[])
{
    PWSTR path;
    KNOWNFOLDERID id = FOLDERID_Profile;
    HRESULT result = SHGetKnownFolderPath(&id, 0, NULL, &path);
    if(result != S_OK)
        return false;

    char cpath[NK_MAX_PATH_LEN];
    size_t len = WideCharToMultiByte(CP_UTF8, WC_NO_BEST_FIT_CHARS | WC_COMPOSITECHECK | WC_DEFAULTCHAR,
        path, -1, cpath, sizeof(cpath), NULL, NULL);

    pf_strlcpy(out, cpath, NK_MAX_PATH_LEN);
    fb_path_fix_separator(out);
    return true;
}

static size_t fb_get_places(size_t maxout, char out[][NK_MAX_PATH_LEN], 
                            char *icons[], char names[][32])
{
    size_t ret = 0;
    if(ret == maxout)
        return ret;

    bool found = fb_homedir(out[0]);
    if(found) {
        icons[ret] = DEFAULT_HOME_ICON;
        pf_strlcpy(names[ret], "Home", 32);
        ret++;
    }
    if(ret == maxout)
        return ret;

    if(found) {
        pf_snprintf(out[ret], NK_MAX_PATH_LEN, "%s/Desktop", out[ret-1]);
        icons[ret] = DEFAULT_DESKTOP_ICON;
        pf_strlcpy(names[ret], "Desktop", 32);
        ret++;
    }

    wchar_t drives[MAX_PATH];
    size_t len = GetLogicalDriveStrings(MAX_PATH, drives);
    size_t cursor = 0;

    while(cursor < len) {

        if(ret == maxout)
            return ret;

        char cpath[MAX_PATH];
        size_t len = WideCharToMultiByte(CP_UTF8, WC_NO_BEST_FIT_CHARS | WC_COMPOSITECHECK | WC_DEFAULTCHAR,
            drives + cursor, -1, cpath, sizeof(cpath), NULL, NULL);

        icons[ret] = DEFAULT_DISK_ICON;
        pf_strlcpy(out[ret], cpath, NK_MAX_PATH_LEN);
        fb_path_fix_separator(out[ret]);
        pf_strlcpy(names[ret], cpath, len-1);
        ret++;

        cursor += len;
    }

    return ret;
}

#else

static struct file *fb_get_list(const char *dir, size_t *out_size)
{
    size_t capacity = 256;
    struct file *files = PF_MALLOC(sizeof(struct file) * capacity);
    if(!files)
        return NULL;

    size_t nfiles = 0;
    struct dirent *entry;
    DIR *d = opendir(dir);
    if(d) {
        while((entry = readdir(d)) != NULL) {
            if(nfiles == capacity) {
                capacity *= 2;
                struct file *rfiles = PF_REALLOC(files, sizeof(struct file) * capacity);
                if(!rfiles) {
                    closedir(d);
                    PF_FREE(files);
                    return NULL;
                }else{
                    files = rfiles;
                }
            }
            files[nfiles].is_dir = (entry->d_type == DT_DIR);
            pf_strlcpy(files[nfiles].name, entry->d_name, NK_MAX_PATH_LEN);
            nfiles++;
        }
        closedir(d);
    }else{
        PF_FREE(files);
        return NULL;
    }

    *out_size = nfiles;
    return files;
}

static void fb_realpath(const char rel[static NK_MAX_PATH_LEN], char abs[static NK_MAX_PATH_LEN])
{
    char relf[PATH_MAX], absf[PATH_MAX];
    pf_strlcpy(relf, rel, sizeof(relf));

    if(NULL == realpath(relf, absf)) {
        abs[0] = '\0';
    }else{
        pf_strlcpy(abs, absf, NK_MAX_PATH_LEN);
    }
}

static bool fb_homedir(char out[static NK_MAX_PATH_LEN])
{
    const char *home = getenv("HOME");
    if(!home) {
        home = getpwuid(getuid())->pw_dir;
    }
    if(!home) {
        return false;
    }
    pf_strlcpy(out, home, NK_MAX_PATH_LEN);
    return true;
}

static size_t fb_get_places(size_t maxout, char out[][NK_MAX_PATH_LEN], 
                            char *icons[], char names[][32])
{
    size_t ret = 0;
    if(ret == maxout)
        return ret;

    bool found = fb_homedir(out[0]);
    if(found) {
        icons[ret] = DEFAULT_HOME_ICON;
        pf_strlcpy(names[ret], "Home", 32);
        ret++;
    }
    if(ret == maxout)
        return ret;

    if(found) {
        pf_snprintf(out[ret], NK_MAX_PATH_LEN, "%s/Desktop", out[ret-1]);
        icons[ret] = DEFAULT_DESKTOP_ICON;
        pf_strlcpy(names[ret], "Desktop", 32);
        ret++;
    }
    if(ret == maxout)
        return ret;

    icons[ret] = DEFAULT_DISK_ICON;
    pf_strlcpy(out[ret], "/", NK_MAX_PATH_LEN);
    pf_strlcpy(names[ret], "File System", 32);
    ret++;

    return ret;
}

#endif

/* A folder the player has clicked into may be written in. 'dir' is as the
 * click left it.
 */
static void fb_grant(const char *dir)
{
    char abs[NK_MAX_PATH_LEN];
    fb_realpath(dir, abs);
    PF_OutFile_Grant(abs);
}

/* 'trusted' says whether a click here grants: the folder shown is one the player
 * reached, or lies in the base folder, not one a script has put there
 */
static void fb_selector_bar(struct nk_context *ctx, struct nk_fb_state *state, bool trusted)
{
    float spacing_x = ctx->style.window.spacing.x;
    ctx->style.window.spacing.x = 0;

    char *d = state->directory;
    char *begin = d;
    if(*begin == '/')
        begin++;

    nk_layout_row_dynamic(ctx, SELECTOR_BAR_HEIGHT, BUTTONS_PER_ROW);

    while(*d++) {
        if(*d == '/') {
            *d = '\0';
            if(nk_button_label(ctx, begin)) {
                *d++ = '/'; 
                *d = '\0';
                begin = d + 1;
                if(trusted)
                    fb_grant(state->directory);
                break;
            }
            *d = '/';
            begin = d + 1;
        }
    }

    if(strlen(begin) > 0) {
        nk_button_label(ctx, begin);
    }

    ctx->style.window.spacing.x = spacing_x;
}

static int files_compare(struct file *a, struct file *b)
{
    if(a->is_dir && !b->is_dir)
        return -1;

    if(!a->is_dir && b->is_dir)
        return 1;

    return strcmp(a->name, b->name);
}

/* Sort the files alphabetically, and putting directories first */
static void fb_sort_list(struct file *files, size_t nfiles)
{
    int i = 1;
    while(i < nfiles) {
        int j = i;
        while(j > 0 && files_compare(&files[j - 1], &files[j]) > 0) {

            struct file tmp = files[j - 1];
            files[j - 1] = files[j];
            files[j] = tmp;
            j--;
        }
        i++;
    }
}

static size_t fb_count_lines(const char *text)
{
    size_t ret = 0;
    for(const char *nl = strchr(text, '\n'); nl; nl = strchr(nl + 1, '\n'))
        ret++;
    return ret;
}

/* The entries as the hook gives them back: a line each, 'd' or 'f' and the
 * name. Names that would break a line are left out.
 */
static struct file *fb_list_through_hook(struct file *files, size_t *inout_size)
{
    size_t len = 1;
    for(size_t i = 0; files && i < *inout_size; i++)
        len += strlen(files[i].name) + 2;
    char *joined = PF_MALLOC(len);
    if(!joined)
        return files;
    char *end = joined;
    *end = '\0';
    for(size_t i = 0; files && i < *inout_size; i++) {
        if(strchr(files[i].name, '\n'))
            continue;
        /* Hidden files are not for picking */
        if(!files[i].is_dir && files[i].name[0] == '.')
            continue;
        end += sprintf(end, "%c%s\n", files[i].is_dir ? 'd' : 'f', files[i].name);
    }

    const char *text = s_read_hook(NK_FB_READ_LIST, files ? joined : NULL);
    size_t n = text ? fb_count_lines(text) : 0;
    struct file *ret = text ? PF_MALLOC(sizeof(struct file) * (n + 1)) : NULL;
    for(size_t i = 0; ret && i < n; i++) {
        const char *nl = strchr(text, '\n');
        ret[i].is_dir = (text[0] == 'd');
        size_t namelen = (nl - text > 0) ? (size_t)(nl - text - 1) : 0;
        pf_strlcpy(ret[i].name, text + 1, MIN(namelen + 1, NK_MAX_PATH_LEN));
        text = nl + 1;
    }
    *inout_size = ret ? n : 0;
    if(files)
        PF_FREE(files);
    PF_FREE(joined);
    return ret;
}

/* The places as the hook gives them back: a line each, the icon's index, the
 * name and the path, apart by tabs
 */
static size_t fb_places_through_hook(size_t nplaces, size_t maxout, char out[][NK_MAX_PATH_LEN],
                                     char *icons[], char names[][PLACE_NAME_LEN])
{
    size_t len = 1;
    for(size_t i = 0; i < nplaces; i++)
        len += strlen(out[i]) + PLACE_NAME_LEN + 8;
    char *joined = PF_MALLOC(len);
    if(!joined)
        return nplaces;
    char *end = joined;
    *end = '\0';
    for(size_t i = 0; i < nplaces; i++) {
        int icon = 0;
        while(icon < (int)ARR_SIZE(s_place_icons) - 1 && 0 != strcmp(s_place_icons[icon], icons[i]))
            icon++;
        end += sprintf(end, "%d\t%s\t%s\n", icon, names[i], out[i]);
    }

    const char *text = s_read_hook(NK_FB_READ_PLACES, joined);
    size_t ret = 0;
    while(text && ret < maxout) {
        const char *nl = strchr(text, '\n');
        const char *tab1 = strchr(text, '\t');
        const char *tab2 = tab1 ? strchr(tab1 + 1, '\t') : NULL;
        if(!nl || !tab2 || tab2 > nl)
            break;
        int icon = atoi(text);
        icons[ret] = (char*)s_place_icons[(icon >= 0 && icon < (int)ARR_SIZE(s_place_icons)) ? icon : 0];
        pf_strlcpy(names[ret], tab1 + 1, MIN((size_t)(tab2 - tab1), PLACE_NAME_LEN));
        pf_strlcpy(out[ret], tab2 + 1, MIN((size_t)(nl - tab2), NK_MAX_PATH_LEN));
        ret++;
        text = nl + 1;
    }
    PF_FREE(joined);
    return ret;
}

static size_t fb_selector_rows(const char *path)
{
    size_t ret = 0;
    char *ch = strchr(path,'/');
    while(ch) {
        ret++;
        ch = strchr(ch + 1, '/');
    }
    return ceil(ret / (float)BUTTONS_PER_ROW);
}

static void fb_file_list(struct nk_context *ctx, struct nk_fb_state *state, bool trusted)
{
    struct nk_rect total_space = nk_window_get_content_region(ctx);
    float height = total_space.h - ctx->style.window.spacing.y 
        - fb_selector_rows(state->directory) * (SELECTOR_BAR_HEIGHT + ctx->style.window.spacing.y);

    size_t nfiles = 0;
    struct file *files = fb_get_list(state->directory, &nfiles);
    if(s_read_hook) {
        files = fb_list_through_hook(files, &nfiles);
    }
    if(!files) {
        return;
    }
    fb_sort_list(files, nfiles);

    nk_layout_row_dynamic(ctx, height, 1);

    char list_name[256];
    pf_snprintf(list_name, sizeof(list_name), "%s.List", state->name);

    int sel_idx = -1;
    int clicked_idx = -1;
    nk_group_begin(ctx, list_name, NK_WINDOW_BORDER);
    {
        for(int i = 0; i < nfiles; i++) {

            nk_layout_row_dynamic(ctx, 25, 1);
            int sel = (0 == strcmp(state->selected, files[i].name));

            /* A 'selected' handed in opens a folder too, but is no click */
            int changed = nk_selectable_texpath_label(ctx, 
                files[i].is_dir ? DEFAULT_FOLDER_ICON : DEFAULT_FILE_ICON, 
                files[i].name, NK_TEXT_ALIGN_LEFT, &sel);
            if(changed && sel)
                clicked_idx = i;

            if(sel) {
                sel_idx = i;
                pf_strlcpy(state->selected, files[i].name, sizeof(state->selected));
            }
        }
    }
    nk_group_end(ctx);

    if(sel_idx >= 0 && files[sel_idx].is_dir) {
        char newpath_rel[NK_MAX_PATH_LEN], newpath_abs[NK_MAX_PATH_LEN];
        pf_snprintf(newpath_rel, sizeof(newpath_rel), "%s/%s", state->directory, files[sel_idx].name);
        fb_realpath(newpath_rel, newpath_abs);

        pf_strlcpy(state->directory, newpath_abs, sizeof(state->directory));
        state->selected[0] = '\0';
        if(trusted && clicked_idx == sel_idx)
            fb_grant(state->directory);
    }

    PF_FREE(files);
}

static void fb_places_list(struct nk_context *ctx, struct nk_fb_state *state)
{
    const size_t max_places = 16;
    STALLOC(char, paths, max_places * NK_MAX_PATH_LEN);
    STALLOC(char*, icons, max_places);
    STALLOC(char, names, max_places * 32);

    size_t nplaces = fb_get_places(max_places, 
        (char(*)[NK_MAX_PATH_LEN])paths, icons, 
        (char(*)[32])names);
    if(s_read_hook) {
        nplaces = fb_places_through_hook(nplaces, max_places,
            (char(*)[NK_MAX_PATH_LEN])paths, icons, (char(*)[PLACE_NAME_LEN])names);
    }

    for(int i = 0; i < nplaces; i++) {

        nk_layout_row_dynamic(ctx, 25, 1);
        if(nk_button_texpath_label(ctx, icons[i], names + (i * 32), NK_TEXT_ALIGN_RIGHT)) {

            pf_strlcpy(state->directory, paths + (i * NK_MAX_PATH_LEN), sizeof(state->directory));
            state->selected[0] = '\0';
            fb_grant(state->directory);
        }
    }

    STFREE(paths);
    STFREE(icons);
    STFREE(names);
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

void nk_file_browser(struct nk_context *ctx, struct nk_fb_state *state)
{
    char abs[NK_MAX_PATH_LEN];
    fb_realpath(state->directory, abs);
    pf_strlcpy(state->directory, abs, sizeof(state->directory));
    bool trusted = PF_OutFile_Trusted(abs);

    nk_group_begin(ctx, state->name, state->flags);
    {
        struct nk_rect total_space = nk_window_get_content_region(ctx);
        float ratio[] = {0.25f, NK_UNDEFINED};
        nk_layout_row(ctx, NK_DYNAMIC, total_space.h - ctx->style.window.group_padding.y * 2, 2, ratio);

        char left_name[256];
        pf_snprintf(left_name, sizeof(left_name), "%s.Left", state->name);

        nk_group_begin(ctx, left_name, NK_WINDOW_NO_SCROLLBAR | NK_WINDOW_BORDER);
        {
            fb_places_list(ctx, state);
        }
        nk_group_end(ctx);

        char right_name[256];
        pf_snprintf(right_name, sizeof(right_name), "%s.Right", state->name);

        nk_group_begin(ctx, right_name, NK_WINDOW_NO_SCROLLBAR);
        {
            /* Nothing is granted through a folder gone to from the places in this frame */
            trusted = trusted && (0 == strcmp(state->directory, abs));
            fb_selector_bar(ctx, state, trusted);
            fb_file_list(ctx, state, trusted);
        }
        nk_group_end(ctx);
    }
    nk_group_end(ctx);
}

struct file *nk_file_list(const char *dir, size_t *out_size)
{
    return fb_get_list(dir, out_size);
}

void nk_file_browser_set_read_hook(nk_fb_read_hook hook)
{
    s_read_hook = hook;
}

