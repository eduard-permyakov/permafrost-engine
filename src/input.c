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


#define MEM_FILE_SYS MEM_SYS_INPUT

#include "input.h"
#include "main.h"
#include "settings.h"
#include "perf/public/perf.h"
#include "game/public/game.h"
#include "camera/public/camera.h"
#include "event/public/event.h"
#include "sched/public/sched.h"
#include "script/public/script.h"
#include "lib/public/hash64.h"
#include "lib/public/pf_string.h"
#include "lib/public/lockfree.h"
#include "lib/public/nk_file_browser.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>

#define JOURNAL_MAGIC       "PFINPUT"
#define JOURNAL_VERSION     (2)
#define MAX_TREE_DEPTH      (8)
#define MAX_DET_NAME        (32)
#define NFRAME_HASHES       (5)
#define BYTE_ORDER_MARK     (0x01020304u)

#define MIN(a, b)           ((a) < (b) ? (a) : (b))

/* The top-level records of a journal; the chunks of a frame record */
enum{
    REC_HEADER = 'H',
    REC_FRAME  = 'F',
    REC_END    = 'E',
};

enum{
    HDR_ENGINE = 1,
    HDR_SCRIPT,
    HDR_TREE_HASH,
    HDR_SAVE,
    HDR_SEGMENT,
    HDR_FRAME_IDX,
    HDR_SIM_TICK,
    HDR_WINDOW,
    HDR_SEED,
    HDR_SETTING,
    HDR_PLATFORM,
    HDR_CLOCK,
};

enum{
    CH_CLOCK = 1,
    CH_POLL,
    CH_KEYS,
    CH_EVENT,
    CH_SCHED,
    CH_EXT,
    CH_DET,
    CH_FHASH,
};

enum{
    END_SESSION = 1,
    END_QUIT,
};

enum input_mode{
    MODE_LIVE,
    MODE_RECORD,
    MODE_REPLAY,
};

struct bytes{
    uint8_t *data;
    size_t   size;
    size_t   cap;
};

struct poll_state{
    uint32_t buttons;
    int32_t  x, y;
    int32_t  draw_w, draw_h;
};

struct frame_clock{
    uint32_t ticks_ms;
    uint32_t last_frame_ms;
};

/* What a journal's binary layout depends on */
struct platform{
    uint32_t byte_order;
    uint32_t event_size;
    uint8_t  sdl_major, sdl_minor, sdl_patch, pad;
};

/* A recorded frame, pointing into the loaded journal */
struct rframe{
    struct frame_clock clock;
    bool               has_sched;
    int32_t            nticks;
    float              fraction;
    const uint8_t     *chunks;
    size_t             len;
    size_t             next_event;
    bool               has_fhash;
    uint64_t           fhash[NFRAME_HASHES];
};

/* The machine's state that a replay must see as the recording did */
static const char *s_snapshot_settings[] = {
    "pf.game.movement_hz",
    "pf.game.combat_hz",
    "pf.game.movement_use_gpu",
    "pf.game.disable_single_unit_targeting",
    "pf.game.road_keep_right",
    "pf.game.fog_of_war_enabled",
    "pf.game.speed",
    "pf.game.camera_projection",
    "pf.game.camera_tilt",
    "pf.game.default_camera_zoom",
    "pf.game.healthbar_mode",
    "pf.game.storage_site_ui",
    "pf.game.show_map_foliage",
    "pf.video.resolution",
    "pf.debug.nav_field_carry",
    "pf.debug.move_parallel_executor",
    "pf.debug.gpu_move_parity",
    "pf.debug.resume_on_load",
    "pf.debug.exec_on_load",
    "pf.debug.det_hash",
    "pf.debug.det_hash_period",
    NULL
};

static const char *s_fhash_names[NFRAME_HASHES] = {
    "camera", "selection", "hover", "ui_rand", "frame_tasks"
};

/*****************************************************************************/
/* STATIC VARIABLES                                                          */
/*****************************************************************************/

static SDL_Window         *s_window;
static char                s_script[512];
static int                 s_mode;          /* atomic */
static int                 s_segment;
/* Set once a replay has run out, for the rest of the run */
static bool                s_replay_over;
static char                s_loaded_path[512];
/* The journal's segments' path, as the recording or replay under way names them */
static char                s_journal_base[512];

static struct poll_state   s_poll;
static Uint8               s_keys[SDL_NUM_SCANCODES];
static Uint8               s_noted_keys[SDL_NUM_SCANCODES];
static struct frame_clock  s_clock;
/* Input_Ticks goes on from the last value it gave, across a change from live
 * to recorded time and back: the live clock's offset, and the replay's
 */
static uint32_t            s_last_ticks;    /* atomic */
static uint32_t            s_live_ticks_offset;
static uint32_t            s_replay_ticks_offset;
/* The keys and buttons a replay left down get their release in the next live frame */
static bool                s_release_due;
static SDL_DisplayMode     s_desktop;
static uint32_t            s_rng;
static uint64_t            s_frames;
static char               *s_ext_value;

/* Recording */
static FILE               *s_out;
static struct bytes        s_out_buf;
static struct bytes        s_frame_buf;

/* Replaying */
static struct bytes        s_in;
static size_t              s_in_pos;
static struct rframe       s_rframe;
static uint64_t            s_replay_t0_ms;
static uint32_t            s_replay_first_ms;
static unsigned long       s_replay_frame_idx;
static uint64_t            s_det_checked, s_det_diverged, s_det_unmatched;
static uint64_t            s_fhash_checked, s_fhash_diverged;
static uint32_t            s_fhash_parts;
static uint64_t            s_dropped_live;

/*****************************************************************************/
/* STATIC FUNCTIONS                                                          */
/*****************************************************************************/

static int mode(void)
{
    return LF_LOAD(&s_mode, LF_RLX);
}

static void set_mode(int m)
{
    LF_STORE(&s_mode, m, LF_RLX);
    Sched_SetFrameMode(m == MODE_LIVE ? SCHED_FRAME_TIMED
                     : m == MODE_RECORD ? SCHED_FRAME_COUNTED
                     : SCHED_FRAME_COUNTED_UNPACED);
    E_SetViewsHeldAcrossFrames(m != MODE_LIVE);
    E_SetScriptEventsSync(m != MODE_LIVE);
    S_UI_SetFrameSync(m != MODE_LIVE);
}

static bool bytes_put(struct bytes *b, const void *src, size_t n)
{
    if(b->size + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while(cap < b->size + n)
            cap *= 2;
        uint8_t *data = PF_REALLOC(b->data, cap);
        if(!data)
            return false;
        b->data = data;
        b->cap = cap;
    }
    memcpy(b->data + b->size, src, n);
    b->size += n;
    return true;
}

static void bytes_free(struct bytes *b)
{
    if(b->data)
        PF_FREE(b->data);
    *b = (struct bytes){0};
}

static void put_tlv(struct bytes *b, uint8_t tag, const void *data, uint32_t len)
{
    /* All of it or none, so that what follows stays in step */
    size_t size = b->size;
    if(!bytes_put(b, &tag, sizeof(tag)) || !bytes_put(b, &len, sizeof(len)) || !bytes_put(b, data, len))
        b->size = size;
}

static void put_str_tlv(struct bytes *b, uint8_t tag, const char *str)
{
    put_tlv(b, tag, str, (uint32_t)strlen(str));
}

/* Reads the tag and length of the record or chunk at '*pos', leaving '*pos' on its data */
static bool get_tlv(const uint8_t *data, size_t size, size_t *pos, uint8_t *out_tag, uint32_t *out_len)
{
    if(*pos + sizeof(uint8_t) + sizeof(uint32_t) > size)
        return false;
    *out_tag = data[*pos];
    memcpy(out_len, data + *pos + 1, sizeof(uint32_t));
    *pos += sizeof(uint8_t) + sizeof(uint32_t);
    return (*pos + *out_len <= size);
}

static uint64_t hash_bytes(uint64_t h, const uint8_t *data, size_t len)
{
    size_t i = 0;
    for(; i + 8 <= len; i += 8) {
        uint64_t word;
        memcpy(&word, data + i, sizeof(word));
        h = h64_mix(h, word);
    }
    for(; i < len; i++)
        h = h64_mix(h, data[i]);
    return h64_mix(h, len);
}

static bool hash_file(const char *path, uint64_t *out)
{
    SDL_RWops *stream = SDL_RWFromFile(path, "rb");
    if(!stream)
        return false;
    uint64_t h = H64_SEED;
    uint8_t buff[64 * 1024];
    size_t nread;
    while((nread = SDL_RWread(stream, buff, 1, sizeof(buff))) > 0)
        h = hash_bytes(h, buff, nread);
    SDL_RWclose(stream);
    *out = h64_final(h);
    return true;
}

static bool is_script_file(const char *name)
{
    size_t len = strlen(name);
    return (len > 3) && (0 == strcmp(name + len - 3, ".py"));
}

/* The scripts under 'dir' by their path and contents, in no order of the directory's */
static uint64_t hash_tree(const char *root, const char *rel, int depth)
{
    char dir[NK_MAX_PATH_LEN];
    pf_snprintf(dir, sizeof(dir), "%s/%s", root, rel);
    size_t nfiles = 0;
    struct file *files = nk_file_list(dir, &nfiles);
    if(!files)
        return 0;

    uint64_t sum = 0;
    for(size_t i = 0; i < nfiles; i++) {
        const struct file *curr = &files[i];
        if(curr->name[0] == '.')
            continue;
        char path[NK_MAX_PATH_LEN];
        pf_snprintf(path, sizeof(path), "%s/%s", rel, curr->name);
        if(curr->is_dir && depth < MAX_TREE_DEPTH) {
            sum += hash_tree(root, path, depth + 1);
            continue;
        }
        char full[NK_MAX_PATH_LEN];
        pf_snprintf(full, sizeof(full), "%s/%s", root, path);
        uint64_t contents;
        if(!curr->is_dir && is_script_file(curr->name) && hash_file(full, &contents)) {
            sum += h64_final(h64_mix(h64_mix_str(H64_SEED, path), contents));
        }
    }
    PF_FREE(files);
    return sum;
}

static uint64_t tree_hash(void)
{
    char root[NK_MAX_PATH_LEN];
    pf_snprintf(root, sizeof(root), "%s/scripts", g_basepath);
    return hash_tree(root, ".", 0);
}

static void segment_path(const char *base, int segment, char *out, size_t maxout)
{
    if(segment == 0)
        pf_strlcpy(out, base, maxout);
    else
        pf_snprintf(out, maxout, "%s.%d", base, segment);
}

static bool setting_string(const char *name, char *out, size_t maxout)
{
    struct sval val;
    if(Settings_Get(name, &val) != SS_OKAY || val.type != ST_TYPE_STRING || !val.as_string[0])
        return false;
    pf_strlcpy(out, val.as_string, maxout);
    return true;
}

static bool replay_pacing(void)
{
    struct sval val = {.as_bool = false};
    Settings_Get("pf.debug.input_replay_pacing", &val);
    return val.as_bool;
}

static bool path_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_STRING);
}

static bool bool_validate(const struct sval *new_val)
{
    return (new_val->type == ST_TYPE_BOOL);
}

static void live_poll(struct poll_state *out)
{
    int x, y;
    out->buttons = SDL_GetMouseState(&x, &y);
    out->x = x;
    out->y = y;
    int w = 0, h = 0;
    if(s_window) {
        SDL_GL_GetDrawableSize(s_window, &w, &h);
    }
    out->draw_w = w;
    out->draw_h = h;
}

static uint32_t live_ticks(void)
{
    return SDL_GetTicks() + s_live_ticks_offset;
}

static void live_clock(struct frame_clock *out)
{
    out->ticks_ms = live_ticks();
    out->last_frame_ms = Perf_LastFrameMS();
}

/* Releases the keys and buttons the replay left down that are not down live,
 * as the window would have
 */
static void release_held(void)
{
    const Uint8 *live_keys = SDL_GetKeyboardState(NULL);
    for(int sc = 0; sc < SDL_NUM_SCANCODES; sc++) {
        if(!s_keys[sc] || live_keys[sc])
            continue;
        SDL_Event up = {.type = SDL_KEYUP};
        up.key.state = SDL_RELEASED;
        up.key.keysym.scancode = sc;
        up.key.keysym.sym = SDL_GetKeyFromScancode(sc);
        SDL_PushEvent(&up);
    }
    int x, y;
    uint32_t live_buttons = SDL_GetMouseState(&x, &y);
    for(int button = SDL_BUTTON_LEFT; button <= SDL_BUTTON_X2; button++) {
        uint32_t mask = SDL_BUTTON(button);
        if(!(s_poll.buttons & mask) || (live_buttons & mask))
            continue;
        SDL_Event up = {.type = SDL_MOUSEBUTTONUP};
        up.button.button = button;
        up.button.state = SDL_RELEASED;
        up.button.x = x;
        up.button.y = y;
        SDL_PushEvent(&up);
    }
    memcpy(s_keys, live_keys, sizeof(s_keys));
    s_poll.buttons = live_buttons;
}

/* From a replay to live input: the clock goes on from the last value it gave */
static void hand_back(void)
{
    s_live_ticks_offset = LF_LOAD(&s_last_ticks, LF_RLX) - SDL_GetTicks();
    s_release_due = true;
}

static void raise_replay_ended(void)
{
    E_Global_Notify(EVENT_INPUT_REPLAY_ENDED, NULL, ES_ENGINE);
}

static void replay_report(void)
{
    printf("[input] replay segment %d: %llu frames, det checkpoints %llu checked %llu diverged, "
        "frame hashes %llu checked %llu diverged, live events dropped %llu\n", s_segment - 1,
        (unsigned long long)s_frames, (unsigned long long)s_det_checked, (unsigned long long)s_det_diverged,
        (unsigned long long)s_fhash_checked, (unsigned long long)s_fhash_diverged,
        (unsigned long long)s_dropped_live);
    fflush(stdout);
}

/* Live input from here on */
static void replay_stop(const char *why)
{
    replay_report();
    printf("[input] replay ended at frame %llu: %s; live input from here\n",
        (unsigned long long)s_frames, why);
    fflush(stdout);
    bytes_free(&s_in);
    s_in_pos = 0;
    s_replay_over = true;
    set_mode(MODE_LIVE);
    hand_back();
    raise_replay_ended();
}

static void write_header(void)
{
    struct bytes hdr = {0};

    put_str_tlv(&hdr, HDR_ENGINE, g_version);

    SDL_version sdl;
    SDL_GetVersion(&sdl);
    struct platform platform = {
        .byte_order = BYTE_ORDER_MARK,
        .event_size = sizeof(SDL_Event),
        .sdl_major = sdl.major, .sdl_minor = sdl.minor, .sdl_patch = sdl.patch,
    };
    put_tlv(&hdr, HDR_PLATFORM, &platform, sizeof(platform));
    uint32_t last_ticks = LF_LOAD(&s_last_ticks, LF_RLX);
    put_tlv(&hdr, HDR_CLOCK, &last_ticks, sizeof(last_ticks));

    uint64_t script_hash = 0;
    hash_file(s_script, &script_hash);
    struct bytes script = {0};
    bytes_put(&script, &script_hash, sizeof(script_hash));
    bytes_put(&script, s_script, strlen(s_script));
    put_tlv(&hdr, HDR_SCRIPT, script.data, (uint32_t)script.size);
    bytes_free(&script);

    uint64_t tree = tree_hash();
    put_tlv(&hdr, HDR_TREE_HASH, &tree, sizeof(tree));

    uint64_t save_hash = 0;
    if(s_loaded_path[0])
        hash_file(s_loaded_path, &save_hash);
    struct bytes save = {0};
    bytes_put(&save, &save_hash, sizeof(save_hash));
    bytes_put(&save, s_loaded_path, strlen(s_loaded_path));
    put_tlv(&hdr, HDR_SAVE, save.data, (uint32_t)save.size);
    bytes_free(&save);

    int32_t segment = s_segment;
    put_tlv(&hdr, HDR_SEGMENT, &segment, sizeof(segment));
    uint64_t frame_idx = g_frame_idx;
    put_tlv(&hdr, HDR_FRAME_IDX, &frame_idx, sizeof(frame_idx));
    uint64_t tick = G_SimTick();
    put_tlv(&hdr, HDR_SIM_TICK, &tick, sizeof(tick));

    int32_t window[5] = {s_poll.draw_w, s_poll.draw_h, s_desktop.w, s_desktop.h, s_desktop.refresh_rate};
    put_tlv(&hdr, HDR_WINDOW, window, sizeof(window));
    put_tlv(&hdr, HDR_SEED, &s_rng, sizeof(s_rng));

    for(const char **name = s_snapshot_settings; *name; name++) {
        struct sval val;
        memset(&val, 0, sizeof(val));
        if(Settings_Get(*name, &val) != SS_OKAY)
            continue;
        char entry[SETT_NAME_LEN + sizeof(struct sval)];
        size_t namelen = strlen(*name) + 1;
        memcpy(entry, *name, namelen);
        memcpy(entry + namelen, &val, sizeof(val));
        put_tlv(&hdr, HDR_SETTING, entry, (uint32_t)(namelen + sizeof(val)));
    }

    fwrite(JOURNAL_MAGIC, sizeof(JOURNAL_MAGIC), 1, s_out);
    uint16_t version = JOURNAL_VERSION;
    fwrite(&version, sizeof(version), 1, s_out);
    put_tlv(&s_out_buf, REC_HEADER, hdr.data, (uint32_t)hdr.size);
    bytes_free(&hdr);
}

static void record_close(void)
{
    fclose(s_out);
    s_out = NULL;
    bytes_free(&s_out_buf);
    bytes_free(&s_frame_buf);
}

static void flush_out(void)
{
    if(!s_out || !s_out_buf.size)
        return;
    bool written = (fwrite(s_out_buf.data, 1, s_out_buf.size, s_out) == s_out_buf.size)
                && (0 == fflush(s_out));
    s_out_buf.size = 0;
    if(!written) {
        fprintf(stderr, "[input] could not write the journal: the recording stops here\n");
        record_close();
        set_mode(MODE_LIVE);
    }
}

/* A save the segment loaded, kept beside it: the replay loads this copy, as
 * the original may have been saved over since
 */
static void save_copy_path(const char *base, int segment, char *out, size_t maxout)
{
    char path[512];
    segment_path(base, segment, path, sizeof(path));
    pf_snprintf(out, maxout, "%s.pfsave", path);
}

static bool copy_file(const char *from, const char *to)
{
    SDL_RWops *in = SDL_RWFromFile(from, "rb");
    if(!in)
        return false;
    SDL_RWops *out = SDL_RWFromFile(to, "wb");
    bool ret = (out != NULL);
    uint8_t buff[64 * 1024];
    size_t nread;
    while(ret && (nread = SDL_RWread(in, buff, 1, sizeof(buff))) > 0)
        ret = (SDL_RWwrite(out, buff, 1, nread) == nread);
    if(out)
        SDL_RWclose(out);
    SDL_RWclose(in);
    return ret;
}

static bool record_begin(const char *base)
{
    char path[512];
    /* A new recording's segments are the only ones: those an older, longer one left go */
    if(s_segment == 0) {
        for(int i = 1;; i++) {
            save_copy_path(base, i, path, sizeof(path));
            remove(path);
            segment_path(base, i, path, sizeof(path));
            if(0 != remove(path))
                break;
        }
    }
    if(s_loaded_path[0]) {
        save_copy_path(base, s_segment, path, sizeof(path));
        if(!copy_file(s_loaded_path, path)) {
            fprintf(stderr, "[input] could not keep the loaded save %s as %s\n", s_loaded_path, path);
            return false;
        }
        pf_strlcpy(s_loaded_path, path, sizeof(s_loaded_path));
    }
    segment_path(base, s_segment, path, sizeof(path));
    s_out = fopen(path, "wb");
    if(!s_out) {
        fprintf(stderr, "[input] could not open the journal %s for writing\n", path);
        return false;
    }
    pf_strlcpy(s_journal_base, base, sizeof(s_journal_base));
    live_clock(&s_clock);
    s_rng = (uint32_t)(SDL_GetPerformanceCounter() | 1);
    write_header();
    flush_out();
    printf("[input] recording segment %d to %s from tick %llu\n", s_segment, path,
        (unsigned long long)G_SimTick());
    fflush(stdout);
    return true;
}

static void record_end(int reason)
{
    uint8_t why = reason;
    put_tlv(&s_out_buf, REC_END, &why, sizeof(why));
    flush_out();
    if(s_out)
        record_close();
}

static bool read_journal(const char *path)
{
    SDL_RWops *stream = SDL_RWFromFile(path, "rb");
    if(!stream)
        return false;
    Sint64 size = SDL_RWsize(stream);
    bool ret = false;
    if(size > 0) {
        s_in.data = PF_MALLOC(size);
        s_in.size = s_in.cap = s_in.data ? size : 0;
        ret = s_in.data && (SDL_RWread(stream, s_in.data, size, 1) == 1);
    }
    SDL_RWclose(stream);
    return ret;
}

static bool sval_equal(const struct sval *a, const struct sval *b)
{
    if(a->type != b->type)
        return false;
    switch(a->type) {
    case ST_TYPE_STRING: return (0 == strcmp(a->as_string, b->as_string));
    case ST_TYPE_FLOAT:  return (0 == memcmp(&a->as_float, &b->as_float, sizeof(float)));
    case ST_TYPE_INT:    return (a->as_int == b->as_int);
    case ST_TYPE_BOOL:   return (a->as_bool == b->as_bool);
    case ST_TYPE_VEC2:   return (0 == memcmp(&a->as_vec2, &b->as_vec2, sizeof(vec2_t)));
    default:             return false;
    }
}

static void apply_setting(const uint8_t *data, uint32_t len)
{
    const char *name = (const char*)data;
    size_t namelen = strnlen(name, len);
    if(namelen + 1 + sizeof(struct sval) != len)
        return;
    struct sval recorded, curr;
    memcpy(&recorded, data + namelen + 1, sizeof(recorded));
    recorded.as_string[sizeof(recorded.as_string) - 1] = '\0';
    if(Settings_Get(name, &curr) != SS_OKAY || sval_equal(&curr, &recorded))
        return;
    printf("[input] replay takes the recorded value of %s\n", name);
    Settings_SetNoPersist(name, &recorded);
}

/* Takes the header: false when the journal does not fit this run */
static bool replay_header(const uint8_t *data, uint32_t len)
{
    size_t pos = 0;
    uint8_t tag;
    uint32_t clen;
    while(get_tlv(data, len, &pos, &tag, &clen)) {
        const uint8_t *val = data + pos;
        pos += clen;
        switch(tag) {
        case HDR_ENGINE:
            if(clen != strlen(g_version) || 0 != memcmp(val, g_version, clen)) {
                printf("[input] warning: recorded by engine %.*s, replayed by %s\n", (int)clen, val, g_version);
            }
            break;
        case HDR_PLATFORM: {
            struct platform recorded;
            SDL_version sdl;
            SDL_GetVersion(&sdl);
            if(clen != sizeof(recorded))
                return false;
            memcpy(&recorded, val, sizeof(recorded));
            if(recorded.byte_order != BYTE_ORDER_MARK || recorded.event_size != sizeof(SDL_Event)
            || recorded.sdl_major != sdl.major || recorded.sdl_minor != sdl.minor || recorded.sdl_patch != sdl.patch) {
                printf("[input] the journal was recorded on another platform or SDL (%d.%d.%d)\n",
                    recorded.sdl_major, recorded.sdl_minor, recorded.sdl_patch);
                return false;
            }
            break;
        }
        case HDR_CLOCK: {
            uint32_t recorded;
            if(clen != sizeof(recorded))
                return false;
            memcpy(&recorded, val, sizeof(recorded));
            s_replay_ticks_offset = LF_LOAD(&s_last_ticks, LF_RLX) - recorded;
            s_clock.ticks_ms = recorded;
            break;
        }
        case HDR_SCRIPT: {
            uint64_t recorded, curr = 0;
            if(clen < sizeof(recorded))
                return false;
            memcpy(&recorded, val, sizeof(recorded));
            hash_file(s_script, &curr);
            if(recorded != curr) {
                printf("[input] the journal was recorded with another version of the script %.*s\n",
                    (int)(clen - sizeof(recorded)), val + sizeof(recorded));
                return false;
            }
            break;
        }
        case HDR_TREE_HASH: {
            uint64_t recorded, curr = tree_hash();
            if(clen != sizeof(recorded))
                return false;
            memcpy(&recorded, val, sizeof(recorded));
            if(recorded != curr) {
                printf("[input] warning: the scripts under %s/scripts differ from the recording's\n", g_basepath);
            }
            break;
        }
        case HDR_SAVE: {
            uint64_t recorded, curr = 0;
            if(clen < sizeof(recorded))
                return false;
            memcpy(&recorded, val, sizeof(recorded));
            if(s_loaded_path[0])
                hash_file(s_loaded_path, &curr);
            if(recorded != curr) {
                printf("[input] the journal starts from another save than %s\n",
                    s_loaded_path[0] ? s_loaded_path : "the script's own start");
                return false;
            }
            break;
        }
        case HDR_FRAME_IDX: {
            uint64_t idx;
            if(clen != sizeof(idx))
                return false;
            memcpy(&idx, val, sizeof(idx));
            s_replay_frame_idx = (unsigned long)idx;
            break;
        }
        case HDR_SIM_TICK: {
            uint64_t tick;
            if(clen != sizeof(tick))
                return false;
            memcpy(&tick, val, sizeof(tick));
            if(tick != G_SimTick()) {
                printf("[input] the journal starts at tick %llu, this run at %llu\n",
                    (unsigned long long)tick, (unsigned long long)G_SimTick());
                return false;
            }
            break;
        }
        case HDR_WINDOW: {
            int32_t window[5];
            if(clen != sizeof(window))
                return false;
            memcpy(window, val, sizeof(window));
            if(window[0] != s_poll.draw_w || window[1] != s_poll.draw_h) {
                printf("[input] warning: recorded in a %dx%d window, replayed in a %dx%d one\n",
                    window[0], window[1], s_poll.draw_w, s_poll.draw_h);
            }
            s_desktop.w = window[2];
            s_desktop.h = window[3];
            s_desktop.refresh_rate = window[4];
            break;
        }
        case HDR_SEED:
            if(clen != sizeof(s_rng))
                return false;
            memcpy(&s_rng, val, sizeof(s_rng));
            break;
        case HDR_SETTING:
            apply_setting(val, clen);
            break;
        default:
            break;
        }
    }
    return true;
}

static bool replay_begin(const char *base)
{
    char path[512];
    segment_path(base, s_segment, path, sizeof(path));
    if(!read_journal(path)) {
        if(s_segment == 0)
            fprintf(stderr, "[input] could not read the journal %s\n", path);
        return false;
    }

    s_in_pos = sizeof(JOURNAL_MAGIC) + sizeof(uint16_t);
    uint16_t version = 0;
    if(s_in.size >= s_in_pos) {
        memcpy(&version, s_in.data + sizeof(JOURNAL_MAGIC), sizeof(version));
    }
    uint8_t tag;
    uint32_t len;
    if(s_in.size < s_in_pos
    || 0 != memcmp(s_in.data, JOURNAL_MAGIC, sizeof(JOURNAL_MAGIC))
    || version != JOURNAL_VERSION
    || !get_tlv(s_in.data, s_in.size, &s_in_pos, &tag, &len)
    || tag != REC_HEADER) {
        fprintf(stderr, "[input] %s is not a journal this engine reads\n", path);
        bytes_free(&s_in);
        return false;
    }
    const uint8_t *hdr = s_in.data + s_in_pos;
    s_in_pos += len;
    if(!replay_header(hdr, len)) {
        bytes_free(&s_in);
        return false;
    }

    pf_strlcpy(s_journal_base, base, sizeof(s_journal_base));
    s_replay_t0_ms = SDL_GetTicks();
    s_replay_first_ms = 0;
    s_det_checked = s_det_diverged = s_det_unmatched = 0;
    s_fhash_checked = s_fhash_diverged = 0;
    s_fhash_parts = 0;
    s_dropped_live = 0;
    printf("[input] replaying segment %d from %s at tick %llu\n", s_segment, path,
        (unsigned long long)G_SimTick());
    fflush(stdout);
    return true;
}

/* Takes the next frame record: false at the journal's end */
static bool replay_next_frame(uint8_t *out_end)
{
    uint8_t tag;
    uint32_t len;
    *out_end = 0;
    if(!get_tlv(s_in.data, s_in.size, &s_in_pos, &tag, &len))
        return false;
    const uint8_t *data = s_in.data + s_in_pos;
    s_in_pos += len;
    if(tag == REC_END) {
        *out_end = len ? data[0] : 0;
        return false;
    }
    if(tag != REC_FRAME)
        return false;

    memset(&s_rframe, 0, sizeof(s_rframe));
    s_rframe.chunks = data;
    s_rframe.len = len;

    size_t pos = 0;
    uint8_t ctag;
    uint32_t clen;
    while(get_tlv(data, len, &pos, &ctag, &clen)) {
        const uint8_t *val = data + pos;
        pos += clen;
        switch(ctag) {
        case CH_CLOCK:
            if(clen == sizeof(s_rframe.clock))
                memcpy(&s_rframe.clock, val, clen);
            break;
        case CH_POLL:
            if(clen == sizeof(s_poll))
                memcpy(&s_poll, val, clen);
            break;
        case CH_KEYS:
            if(clen == sizeof(s_keys))
                memcpy(s_keys, val, clen);
            break;
        case CH_SCHED:
            if(clen == sizeof(int32_t) + sizeof(float)) {
                s_rframe.has_sched = true;
                memcpy(&s_rframe.nticks, val, sizeof(int32_t));
                memcpy(&s_rframe.fraction, val + sizeof(int32_t), sizeof(float));
            }
            break;
        case CH_FHASH:
            if(clen == sizeof(s_rframe.fhash)) {
                s_rframe.has_fhash = true;
                memcpy(s_rframe.fhash, val, clen);
            }
            break;
        default:
            break;
        }
    }
    s_clock = s_rframe.clock;
    return true;
}

/* The live events that came while replaying: dropped, but for a request to quit,
 * which ends the replay
 */
static bool drain_live_events(void)
{
    SDL_Event event;
    bool quit = false;
    SDL_PumpEvents();
    while(SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT) > 0) {
        if(event.type == SDL_QUIT
        || (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_q && (event.key.keysym.mod & KMOD_LALT)))
            quit = true;
        if(event.type == SDL_DROPFILE || event.type == SDL_DROPTEXT)
            SDL_free(event.drop.file);
        s_dropped_live++;
    }
    return quit;
}

static void pace_replay(void)
{
    if(!replay_pacing())
        return;
    if(!s_replay_first_ms) {
        s_replay_first_ms = s_clock.ticks_ms ? s_clock.ticks_ms : 1;
        s_replay_t0_ms = SDL_GetTicks();
    }
    uint32_t due = s_clock.ticks_ms - s_replay_first_ms;
    for(;;) {
        uint32_t elapsed = SDL_GetTicks() - (uint32_t)s_replay_t0_ms;
        if(elapsed >= due)
            break;
        SDL_Delay(MIN(due - elapsed, 2));
    }
}

static void frame_hashes(uint64_t out[NFRAME_HASHES])
{
    struct camera *cam = G_GetActiveCamera();
    uint64_t h = H64_SEED;
    if(cam) {
        h = h64_mix_vec3(h, Camera_GetPos(cam));
        h = h64_mix_f(h, Camera_GetPitch(cam));
        h = h64_mix_f(h, Camera_GetYaw(cam));
    }
    out[0] = h64_final(h);

    enum selection_type type;
    const vec_entity_t *sel = G_Sel_Get(&type);
    h = h64_mix(H64_SEED, type);
    for(int i = 0; i < vec_size(sel); i++)
        h = h64_mix(h, vec_AT(sel, i));
    out[1] = h64_final(h);

    out[2] = h64_final(h64_mix(H64_SEED, G_Sel_GetHovered()));
    out[3] = h64_final(h64_mix(H64_SEED, s_rng));
    out[4] = Sched_FrameTaskHash();
}

static void note_chunk(uint8_t tag, const void *data, uint32_t len)
{
    if(mode() == MODE_RECORD)
        put_tlv(&s_frame_buf, tag, data, len);
}

static void note_det_checkpoint(uint64_t tick, size_t nmodules, const char **names,
                                const uint64_t *hashes, uint64_t event_chain)
{
    int m = mode();
    if(m == MODE_RECORD) {
        struct bytes det = {0};
        uint32_t n = nmodules;
        bytes_put(&det, &tick, sizeof(tick));
        bytes_put(&det, &event_chain, sizeof(event_chain));
        bytes_put(&det, &n, sizeof(n));
        for(size_t i = 0; i < nmodules; i++) {
            char name[MAX_DET_NAME] = {0};
            pf_strlcpy(name, names[i], sizeof(name));
            bytes_put(&det, name, sizeof(name));
            bytes_put(&det, &hashes[i], sizeof(hashes[i]));
        }
        note_chunk(CH_DET, det.data, (uint32_t)det.size);
        bytes_free(&det);
        return;
    }
    if(m != MODE_REPLAY)
        return;

    size_t pos = 0;
    uint8_t tag;
    uint32_t len;
    while(get_tlv(s_rframe.chunks, s_rframe.len, &pos, &tag, &len)) {
        const uint8_t *val = s_rframe.chunks + pos;
        pos += len;
        uint64_t rtick, rchain;
        uint32_t n;
        size_t head = sizeof(rtick) + sizeof(rchain) + sizeof(n);
        if(tag != CH_DET || len < head)
            continue;
        memcpy(&rtick, val, sizeof(rtick));
        if(rtick != tick)
            continue;
        memcpy(&rchain, val + sizeof(rtick), sizeof(rchain));
        memcpy(&n, val + sizeof(rtick) + sizeof(rchain), sizeof(n));
        if(len != head + n * (MAX_DET_NAME + sizeof(uint64_t)))
            return;

        s_det_checked++;
        const char *what = NULL;
        uint64_t rec = 0, got = 0;
        for(uint32_t i = 0; i < n && !what; i++) {
            const uint8_t *entry = val + head + i * (MAX_DET_NAME + sizeof(uint64_t));
            uint64_t rhash;
            memcpy(&rhash, entry + MAX_DET_NAME, sizeof(rhash));
            for(size_t j = 0; j < nmodules; j++) {
                if(0 != strncmp(names[j], (const char*)entry, MAX_DET_NAME))
                    continue;
                if(hashes[j] != rhash) {
                    what = names[j];
                    rec = rhash;
                    got = hashes[j];
                }
                break;
            }
        }
        if(!what && rchain != event_chain) {
            what = "ev";
            rec = rchain;
            got = event_chain;
        }
        if(what && s_det_diverged++ == 0) {
            printf("[input] replay diverged at tick %llu frame %llu: module=%s recorded %016llx "
                "replayed %016llx\n", (unsigned long long)tick, (unsigned long long)s_frames,
                what, (unsigned long long)rec, (unsigned long long)got);
            fflush(stdout);
        }
        return;
    }
    /* A replay hashing at ticks the recording did not, or the other way round */
    if(s_det_unmatched++ == 0) {
        printf("[input] replay: no recorded checkpoint for tick %llu\n", (unsigned long long)tick);
        fflush(stdout);
    }
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool Input_Init(SDL_Window *window, const char *script)
{
    ss_e status;
    (void)status;

    s_window = window;
    pf_strlcpy(s_script, script, sizeof(s_script));
    SDL_GetDesktopDisplayMode(0, &s_desktop);

    /* A journal of the frames' input to write, from the next start of play */
    status = Settings_Create((struct setting){
        .name = "pf.debug.input_record",
        .val = (struct sval) {
            .type = ST_TYPE_STRING,
            .as_string = ""
        },
        .prio = 0,
        .validate = path_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    /* A journal to run the frames from, instead of the window and the clock */
    status = Settings_Create((struct setting){
        .name = "pf.debug.input_replay",
        .val = (struct sval) {
            .type = ST_TYPE_STRING,
            .as_string = ""
        },
        .prio = 0,
        .validate = path_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    /* A replay keeps the recorded frames' times, rather than running them as fast as it can */
    status = Settings_Create((struct setting){
        .name = "pf.debug.input_replay_pacing",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = false
        },
        .prio = 0,
        .validate = bool_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    /* The command line overrides the settings file, without changing it */
    char arg[SETT_NAME_LEN];
    if(Engine_GetArg("input_record", sizeof(arg), arg)) {
        struct sval val = {.type = ST_TYPE_STRING};
        pf_strlcpy(val.as_string, arg, sizeof(val.as_string));
        Settings_SetNoPersist("pf.debug.input_record", &val);
    }
    if(Engine_GetArg("input_replay", sizeof(arg), arg)) {
        struct sval val = {.type = ST_TYPE_STRING};
        pf_strlcpy(val.as_string, arg, sizeof(val.as_string));
        Settings_SetNoPersist("pf.debug.input_replay", &val);
    }
    if(Engine_GetArg("input_replay_pacing", sizeof(arg), arg)) {
        struct sval val = {.type = ST_TYPE_BOOL, .as_bool = (0 == strcmp(arg, "1"))};
        Settings_SetNoPersist("pf.debug.input_replay_pacing", &val);
    }
    G_Det_SetCheckpointHook(note_det_checkpoint);
    return true;
}

void Input_ApplyRecordedSettings(void)
{
    char base[512];
    if(!setting_string("pf.debug.input_replay", base, sizeof(base)) || !read_journal(base))
        return;

    size_t pos = sizeof(JOURNAL_MAGIC) + sizeof(uint16_t);
    uint16_t version = 0;
    if(s_in.size >= pos) {
        memcpy(&version, s_in.data + sizeof(JOURNAL_MAGIC), sizeof(version));
    }
    uint8_t tag;
    uint32_t len;
    if(s_in.size >= pos
    && 0 == memcmp(s_in.data, JOURNAL_MAGIC, sizeof(JOURNAL_MAGIC))
    && version == JOURNAL_VERSION
    && get_tlv(s_in.data, s_in.size, &pos, &tag, &len)
    && tag == REC_HEADER) {

        const uint8_t *hdr = s_in.data + pos;
        size_t hpos = 0;
        uint8_t htag;
        uint32_t hlen;
        while(get_tlv(hdr, len, &hpos, &htag, &hlen)) {
            if(htag == HDR_SETTING)
                apply_setting(hdr + hpos, hlen);
            hpos += hlen;
        }
    }
    bytes_free(&s_in);
}

void Input_SessionLoadPath(const char *path, char *out, size_t maxout)
{
    char base[512];
    pf_strlcpy(out, path, maxout);
    if(s_replay_over || !setting_string("pf.debug.input_replay", base, sizeof(base)))
        return;
    /* The copy the recording kept of the save its next segment starts from */
    char copy[512];
    save_copy_path(base, s_segment, copy, sizeof(copy));
    SDL_RWops *stream = SDL_RWFromFile(copy, "rb");
    if(!stream)
        return;
    SDL_RWclose(stream);
    pf_strlcpy(out, copy, maxout);
}

void Input_SessionSavePath(const char *path, char *out, size_t maxout)
{
    if(mode() != MODE_REPLAY) {
        pf_strlcpy(out, path, maxout);
        return;
    }
    /* A replay leaves the recording's saves as they are, and puts its own
     * beside the journal, out of the folders the game lists
     */
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    pf_snprintf(out, maxout, "%s.replay-%s", s_journal_base, name);
}

void Input_Shutdown(void)
{
    Input_SegmentEnd(true);
    bytes_free(&s_in);
    if(s_ext_value)
        PF_FREE(s_ext_value);
}

void Input_SegmentBegin(void)
{
    ASSERT_IN_MAIN_THREAD();
    assert(mode() == MODE_LIVE);

    char replay[512], record[512];
    live_poll(&s_poll);
    s_frames = 0;

    /* A recording is never made of a replayed run, which no journal would start */
    bool replaying = setting_string("pf.debug.input_replay", replay, sizeof(replay));
    bool recording = !replaying && setting_string("pf.debug.input_record", record, sizeof(record));
    if(replaying && s_replay_over)
        replaying = false;
    /* The view tasks run only in the joins, as the frames' script work is to
     * run where the journal puts it: held before the journal takes its seed
     */
    if(replaying || recording)
        S_Thread_HoldViews(true);

    if(replaying) {
        if(replay_begin(replay)) {
            set_mode(MODE_REPLAY);
            s_release_due = false;
        }else{
            s_replay_over = true;
            if(s_segment > 0) {
                printf("[input] the journal has no segment %d: live input from here\n", s_segment);
                fflush(stdout);
            }
            raise_replay_ended();
        }
    }else if(recording) {
        if(record_begin(record))
            set_mode(MODE_RECORD);
    }
    s_segment++;
    if(mode() != MODE_LIVE) {
        memcpy(s_noted_keys, SDL_GetKeyboardState(NULL), sizeof(s_noted_keys));
        s_noted_keys[0] ^= 1;
    }else if(replaying || recording) {
        S_Thread_HoldViews(false);
    }
}

void Input_SegmentEnd(bool quit)
{
    switch(mode()) {
    case MODE_RECORD:
        record_end(quit ? END_QUIT : END_SESSION);
        break;
    case MODE_REPLAY:
        replay_report();
        bytes_free(&s_in);
        s_in_pos = 0;
        hand_back();
        break;
    default:
        return;
    }
    set_mode(MODE_LIVE);
    s_loaded_path[0] = '\0';
}

void Input_NoteSessionLoaded(const char *path)
{
    pf_strlcpy(s_loaded_path, path, sizeof(s_loaded_path));
}

void Input_FrameBegin(void)
{
    ASSERT_IN_MAIN_THREAD();

    if(mode() == MODE_LIVE && s_release_due) {
        s_release_due = false;
        release_held();
    }

    switch(mode()) {
    case MODE_RECORD: {
        SDL_PumpEvents();
        live_clock(&s_clock);
        live_poll(&s_poll);
        memcpy(s_keys, SDL_GetKeyboardState(NULL), sizeof(s_keys));

        s_frame_buf.size = 0;
        note_chunk(CH_CLOCK, &s_clock, sizeof(s_clock));
        note_chunk(CH_POLL, &s_poll, sizeof(s_poll));
        if(0 != memcmp(s_keys, s_noted_keys, sizeof(s_keys))) {
            note_chunk(CH_KEYS, s_keys, sizeof(s_keys));
            memcpy(s_noted_keys, s_keys, sizeof(s_keys));
        }
        break;
    }
    case MODE_REPLAY: {
        if(drain_live_events()) {
            replay_stop("asked to quit");
            SDL_Event quit = {.type = SDL_QUIT};
            SDL_PushEvent(&quit);
            return;
        }
        uint8_t end;
        if(!replay_next_frame(&end)) {
            replay_stop(end == END_SESSION ? "the recording changed session here, this run did not"
                      : end == END_QUIT ? "the recording quit here"
                      : "the journal ends");
            return;
        }
        pace_replay();
        break;
    }
    default:
        break;
    }
}

void Input_FrameEnd(void)
{
    ASSERT_IN_MAIN_THREAD();
    int m = mode();
    if(m == MODE_LIVE)
        return;

    uint64_t fhash[NFRAME_HASHES];
    if(G_Det_On()) {
        frame_hashes(fhash);
    }

    if(m == MODE_RECORD) {
        if(G_Det_On()) {
            note_chunk(CH_FHASH, fhash, sizeof(fhash));
        }
        put_tlv(&s_out_buf, REC_FRAME, s_frame_buf.data, (uint32_t)s_frame_buf.size);
        /* To the system every frame, so that a crash loses none */
        flush_out();
    }else if(m == MODE_REPLAY && G_Det_On() && s_rframe.has_fhash) {
        s_fhash_checked++;
        bool diverged = false;
        for(int i = 0; i < NFRAME_HASHES; i++) {
            if(fhash[i] == s_rframe.fhash[i])
                continue;
            diverged = true;
            /* Each part's first divergence is told */
            if(s_fhash_parts & (1u << i))
                continue;
            s_fhash_parts |= (1u << i);
            printf("[input] replay diverged on the frame side at frame %llu tick %llu: %s "
                "recorded %016llx replayed %016llx\n", (unsigned long long)s_frames,
                (unsigned long long)G_SimTick(), s_fhash_names[i],
                (unsigned long long)s_rframe.fhash[i], (unsigned long long)fhash[i]);
            fflush(stdout);
        }
        s_fhash_diverged += diverged;
    }
    s_frames++;
}

bool Input_PollEvent(SDL_Event *out)
{
    switch(mode()) {
    case MODE_RECORD:
        while(SDL_PeepEvents(out, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT) > 0) {
            /* What a drop carries lives outside the event */
            if(out->type == SDL_DROPFILE || out->type == SDL_DROPTEXT) {
                SDL_free(out->drop.file);
                continue;
            }
            note_chunk(CH_EVENT, out, sizeof(*out));
            return true;
        }
        return false;
    case MODE_REPLAY: {
        size_t pos = s_rframe.next_event;
        uint8_t tag;
        uint32_t len;
        while(get_tlv(s_rframe.chunks, s_rframe.len, &pos, &tag, &len)) {
            const uint8_t *val = s_rframe.chunks + pos;
            pos += len;
            if(tag != CH_EVENT || len != sizeof(*out))
                continue;
            memcpy(out, val, sizeof(*out));
            s_rframe.next_event = pos;
            return true;
        }
        s_rframe.next_event = s_rframe.len;
        return false;
    }
    default:
        return SDL_PollEvent(out);
    }
}

int Input_FrameSchedule(int nticks, float *inout_fraction)
{
    switch(mode()) {
    case MODE_RECORD: {
        uint8_t data[sizeof(int32_t) + sizeof(float)];
        int32_t n = nticks;
        memcpy(data, &n, sizeof(n));
        memcpy(data + sizeof(n), inout_fraction, sizeof(float));
        note_chunk(CH_SCHED, data, sizeof(data));
        return nticks;
    }
    case MODE_REPLAY:
        if(!s_rframe.has_sched)
            return 0;
        *inout_fraction = s_rframe.fraction;
        return s_rframe.nticks;
    default:
        return nticks;
    }
}

bool Input_Journalling(void)
{
    return (mode() != MODE_LIVE);
}

bool Input_Replaying(void)
{
    return (mode() == MODE_REPLAY);
}

bool Input_ReplayFrameIdx(unsigned long *out)
{
    if(mode() != MODE_REPLAY)
        return false;
    *out = s_replay_frame_idx;
    return true;
}

uint32_t Input_GetMouseState(int *x, int *y)
{
    if(mode() == MODE_LIVE)
        return SDL_GetMouseState(x, y);
    if(x)
        *x = s_poll.x;
    if(y)
        *y = s_poll.y;
    return s_poll.buttons;
}

const Uint8 *Input_GetKeyboardState(int *numkeys)
{
    if(mode() == MODE_LIVE)
        return SDL_GetKeyboardState(numkeys);
    if(numkeys)
        *numkeys = SDL_NUM_SCANCODES;
    return s_keys;
}

void Input_DrawableSize(int *out_w, int *out_h)
{
    if(mode() == MODE_LIVE) {
        *out_w = *out_h = 0;
        if(s_window) {
            SDL_GL_GetDrawableSize(s_window, out_w, out_h);
        }
        return;
    }
    *out_w = s_poll.draw_w;
    *out_h = s_poll.draw_h;
}

void Input_DesktopDisplayMode(SDL_DisplayMode *out)
{
    if(mode() == MODE_LIVE) {
        SDL_GetDesktopDisplayMode(0, out);
        return;
    }
    *out = s_desktop;
}

uint32_t Input_Ticks(void)
{
    uint32_t ret;
    switch(mode()) {
    case MODE_LIVE:   ret = live_ticks(); break;
    case MODE_REPLAY: ret = s_clock.ticks_ms + s_replay_ticks_offset; break;
    default:          ret = s_clock.ticks_ms; break;
    }
    LF_STORE(&s_last_ticks, ret, LF_RLX);
    return ret;
}

uint32_t Input_LastFrameMS(void)
{
    if(mode() == MODE_LIVE)
        return Perf_LastFrameMS();
    return s_clock.last_frame_ms;
}

uint32_t Input_UIRand(void)
{
    if(mode() == MODE_LIVE)
        return rand();
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return s_rng;
}

uint32_t Input_UIRandMax(void)
{
    if(mode() == MODE_LIVE)
        return RAND_MAX;
    return UINT32_MAX;
}

const char *Input_External(enum input_ext kind, const char *live)
{
    int m = mode();
    if(m == MODE_LIVE)
        return live;

    if(m == MODE_RECORD) {
        size_t len = live ? strlen(live) : 0;
        struct bytes ext = {0};
        uint8_t k = kind;
        uint8_t present = (live != NULL);
        bytes_put(&ext, &k, sizeof(k));
        bytes_put(&ext, &present, sizeof(present));
        bytes_put(&ext, live ? live : "", len);
        note_chunk(CH_EXT, ext.data, (uint32_t)ext.size);
        bytes_free(&ext);
        return live;
    }

    /* The frame's next recorded read of the kind, each read once */
    size_t pos = 0;
    uint8_t tag;
    uint32_t len;
    while(get_tlv(s_rframe.chunks, s_rframe.len, &pos, &tag, &len)) {
        uint8_t *val = (uint8_t*)s_rframe.chunks + pos;
        pos += len;
        if(tag != CH_EXT || len < 2 || val[0] != kind)
            continue;
        /* Marked as taken in the loaded copy */
        val[0] = 0xff;
        if(!val[1])
            return NULL;
        char *str = PF_REALLOC(s_ext_value, len - 1);
        if(!str)
            return live;
        s_ext_value = str;
        memcpy(str, val + 2, len - 2);
        str[len - 2] = '\0';
        return str;
    }
    printf("[input] replay: frame %llu reads from the machine (%d) where the recording did not\n",
        (unsigned long long)s_frames, (int)kind);
    fflush(stdout);
    return live;
}
