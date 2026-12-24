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
#include "session.h"
#include "render/public/render_ctrl.h"
#include "ui/public/ui.h"
#include "lib/public/hash64.h"
#include "lib/public/pf_string.h"
#include "lib/public/lockfree.h"
#include "lib/public/nk_file_browser.h"
#include "lib/public/pf_outfile.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif

#define JOURNAL_MAGIC       "PFINPUT"
#define JOURNAL_VERSION     (3)
#define REPLAY_DIR          "replays"
#define AUTO_FILE           ".recording.pfreplay"
#define VIEW_SAVE_FILE      ".view.pfsave"
#define VIEW_DISCARD_FILE   ".view-discard.pfsave"
/* The ticks between the checkpoints an automatic recording keeps */
#define AUTO_DET_PERIOD     (600)
#define MAX_VIEW_SETTINGS   (48)
#define MAX_VIEW_CUES       (32)
#define VIEW_NSPEEDS        (4)
/* The longest a viewer goes without showing a frame while it catches up, in ms */
#define VIEW_SKIP_MAX_MS    (50)
/* How far a viewer may fall behind the pace asked and still catch up, in ms of real time */
#define VIEW_BEHIND_MAX_MS  (100)
/* The longest the viewer sleeps between its own frames, which take its controls' input */
#define VIEW_HOLD_MS        (30)
#define MAX_TREE_DEPTH      (8)
/* What ends a saved session that carries its replay: the replay's size and this */
#define SAVE_REPLAY_MAGIC   "PFRPSAV"
#define MAX_DET_NAME        (32)
#define NFRAME_HASHES       (5)
#define BYTE_ORDER_MARK     (0x01020304u)

#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define MAX(a, b)           ((a) > (b) ? (a) : (b))

/* The top-level records of a journal; the chunks of a frame record */
enum{
    REC_HEADER = 'H',
    REC_FRAME  = 'F',
    REC_END    = 'E',
    REC_SAVE   = 'S',
};

/* 2, 4 and 5 are in older journals, and are passed over */
enum{
    HDR_ENGINE = 1,
    HDR_TREE_HASH = 3,
    HDR_FRAME_IDX = 6,
    HDR_SIM_TICK,
    HDR_WINDOW,
    HDR_SEED,
    HDR_SETTING,
    HDR_PLATFORM,
    HDR_CLOCK,
    HDR_START,
    HDR_DEPTH,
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

/* How the session a segment covers was started, as the header keeps it */
struct start{
    int      kind;
    bool     automatic;
    int      argc;
    uint64_t script_hash;
    char     script[512];
    char     argv[MAX_ARGC][128];
};

struct view_setting{
    char        name[SETT_NAME_LEN];
    struct sval val;
};

/* A change of the viewer's controls at a shown frame, for automated runs */
struct view_cue{
    uint64_t frame;
    char     what[16];
};

/* What a look through a whole journal finds */
struct scan{
    struct input_replay_info info;
    struct start             start;
    const uint8_t           *hdr;
    uint32_t                 hdr_len;
    const uint8_t           *save;
    uint32_t                 save_len;
    uint64_t                 tree_hash;
    char                     engine[64];
    /* How long it takes to watch at speed 1 */
    uint32_t                 watch_ms;
    /* Later parts are from another engine or other scripts than the first */
    bool                     mixed;
    /* The session stack's depth where the recording began */
    int                      depth;
    int32_t                  window[5];
    /* Where the records that can be played end */
    size_t                   end;
    /* What follows them is not a record: the file breaks off or is damaged there */
    bool                     torn;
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
    "pf.game.natural_routes",
    "pf.game.crowd_spread",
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
static int                 s_mode;          /* atomic */
static char                s_loaded_path[512];
static struct start        s_start;
/* The file the recording under way is written to */
static char                s_record_path[512];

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

/* The automatic recording: its file stays open across a session's saves */
static bool                s_auto;
/* The session stack's depth where the game recorded begins: below it, the game was left */
static int                 s_base_depth;
/* The session was started as a new game, and not as a part of the one recorded */
static bool                s_new_game;
static bool                s_auto_det;
static struct sval         s_auto_det_hash, s_auto_det_period;

/* Replaying */
/* Whether the journal replayed was kept by the engine itself, as its header says */
static bool                s_replay_automatic;
static struct bytes        s_in;
static size_t              s_in_pos;
static struct rframe       s_rframe;
static unsigned long       s_replay_frame_idx;
static uint64_t            s_det_checked, s_det_diverged, s_det_unmatched;
static uint64_t            s_fhash_checked, s_fhash_diverged;
static uint32_t            s_fhash_parts;

/* Viewing a replay: the journal runs the session, the window's input reaches
 * the viewer's controls alone
 */
static struct{
    bool                armed;
    bool                active;
    bool                returning;
    bool                ended;
    bool                paused;
    bool                still;
    bool                quit;
    bool                free_cam;
    bool                reveal;
    bool                skip_render;
    bool                input_taken;
    bool                automatic;
    bool                diverged;
    int                 speed;
    enum input_view_end at_end;
    int                 end_asked;      /* atomic */
    uint64_t            total_frames, total_ticks;
    uint64_t            frames, ticks;
    uint64_t            shown;
    uint64_t            diverged_tick;
    uint32_t            duration_ms;
    uint32_t            last_frame_ms;
    /* How long the frames so far take to watch at speed 1, see frame_watch_ms() */
    double              rel_ms;
    bool                new_segment;
    /* The session is being loaded where the recorded one was */
    bool                loading;
    int                 base_depth;
    bool                has_first;
    double              play_ms;
    uint32_t            last_live_ms;
    uint32_t            last_shown_ms;
    int32_t             rec_w, rec_h;
    float               zoom;
    /* A left click since the last shown frame and where, which a slow frame's polling would miss */
    bool                clicked;
    int                 click_x, click_y;
    bool                minimap_drag;
    char                path[512];
    char                why[128];
    char                fail[256];
    struct view_setting saved[MAX_VIEW_SETTINGS];
    int                 nsaved;
    struct view_cue     cues[MAX_VIEW_CUES];
    int                 ncues;
}s_view;
/* A viewing asked for by a script, started by the main thread's next frame */
static int                 s_view_asked;    /* atomic */
static char                s_view_path[512];
static int                 s_view_speed;
static enum input_view_end s_view_at_end;
/* What the last viewing came to, for the session that goes on after it */
static struct input_replay_result s_result;
static int                 s_has_result;    /* atomic */
/* The session a viewing was asked from is told of its end once it is back */
static bool                s_view_end_due;

static const float         s_view_speeds[VIEW_NSPEEDS] = {1.0f, 2.0f, 4.0f, 0.0f};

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

/* How long a frame takes to watch at speed 1: the game time of its ticks,
 * whatever speed the game was recorded at, or the frame's own time where the
 * game stood still
 */
static double frame_watch_ms(int32_t nticks, uint32_t elapsed_ms)
{
    return (nticks > 0) ? nticks * 1000.0 / SIM_TICK_HZ : elapsed_ms;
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
    printf("[input] replay: %llu frames, det checkpoints %llu checked %llu diverged, "
        "frame hashes %llu checked %llu diverged\n",
        (unsigned long long)s_view.frames, (unsigned long long)s_det_checked, (unsigned long long)s_det_diverged,
        (unsigned long long)s_fhash_checked, (unsigned long long)s_fhash_diverged);
    fflush(stdout);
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

    uint64_t tree = tree_hash();
    put_tlv(&hdr, HDR_TREE_HASH, &tree, sizeof(tree));

    struct bytes start = {0};
    uint8_t kind = s_start.kind, automatic = s_auto;
    int32_t argc = s_start.argc;
    uint64_t start_hash = 0;
    if(s_start.kind == INPUT_START_SCRIPT)
        hash_file(s_start.script, &start_hash);
    bytes_put(&start, &kind, sizeof(kind));
    bytes_put(&start, &automatic, sizeof(automatic));
    bytes_put(&start, &argc, sizeof(argc));
    bytes_put(&start, &start_hash, sizeof(start_hash));
    bytes_put(&start, s_start.script, strlen(s_start.script) + 1);
    for(int i = 0; i < s_start.argc; i++)
        bytes_put(&start, s_start.argv[i], strlen(s_start.argv[i]) + 1);
    put_tlv(&hdr, HDR_START, start.data, (uint32_t)start.size);
    bytes_free(&start);

    int32_t depth = s_base_depth;
    put_tlv(&hdr, HDR_DEPTH, &depth, sizeof(depth));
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

    put_tlv(&s_out_buf, REC_HEADER, hdr.data, (uint32_t)hdr.size);
    bytes_free(&hdr);
}

static void write_magic(void)
{
    fwrite(JOURNAL_MAGIC, sizeof(JOURNAL_MAGIC), 1, s_out);
    uint16_t version = JOURNAL_VERSION;
    fwrite(&version, sizeof(version), 1, s_out);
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

static bool copy_file(const char *from, const char *to)
{
    SDL_RWops *in = SDL_RWFromFile(from, "rb");
    if(!in)
        return false;
    /* Emptying the destination would empty what is read, were they one */
    char a[PF_PATH_LEN], b[PF_PATH_LEN];
    bool same = PF_Path_Resolve(from, a) && PF_Path_Resolve(to, b) && (0 == strcmp(a, b));
    FILE *file = same ? NULL : PF_OutFile_Open(to, PF_FILE_REPLAY);
    bool ret = (file != NULL);
    uint8_t buff[64 * 1024];
    size_t nread;
    while(ret && (nread = SDL_RWread(in, buff, 1, sizeof(buff))) > 0)
        ret = (fwrite(buff, 1, nread, file) == nread);
    if(file)
        ret = (0 == fclose(file)) && ret;
    SDL_RWclose(in);
    return ret;
}

static void record_end(int reason)
{
    uint8_t why = reason;
    put_tlv(&s_out_buf, REC_END, &why, sizeof(why));
    flush_out();
    if(s_out)
        record_close();
}

static bool read_file(const char *path, struct bytes *out)
{
    SDL_RWops *stream = SDL_RWFromFile(path, "rb");
    if(!stream)
        return false;
    Sint64 size = SDL_RWsize(stream);
    bool ret = false;
    if(size > 0) {
        out->data = PF_MALLOC(size);
        out->size = out->cap = out->data ? size : 0;
        ret = out->data && (SDL_RWread(stream, out->data, size, 1) == 1);
    }
    SDL_RWclose(stream);
    return ret;
}

static bool read_journal(const char *path)
{
    return read_file(path, &s_in);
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
        case HDR_START:
            s_replay_automatic = (clen >= 2) && val[1];
            break;
        case HDR_CLOCK: {
            uint32_t recorded;
            if(clen != sizeof(recorded))
                return false;
            memcpy(&recorded, val, sizeof(recorded));
            s_replay_ticks_offset = LF_LOAD(&s_last_ticks, LF_RLX) - recorded;
            s_clock.ticks_ms = recorded;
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
            s_view.rec_w = window[0];
            s_view.rec_h = window[1];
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
        default:
            break;
        }
    }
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
        if(what && s_view.active && !s_view.diverged) {
            s_view.diverged = true;
            s_view.diverged_tick = tick;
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

static void make_dir(const char *path)
{
#ifdef _WIN32
    _mkdir(path);
#else
    mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH);
#endif
}

static void replay_dir_path(const char *file, char *out, size_t maxout)
{
    pf_snprintf(out, maxout, "%s/%s/%s", g_basepath, REPLAY_DIR, file);
}

static bool setting_bool(const char *name, bool otherwise)
{
    struct sval val;
    if(Settings_Get(name, &val) != SS_OKAY || val.type != ST_TYPE_BOOL)
        return otherwise;
    return val.as_bool;
}

/* A recorded script's path on this machine: as recorded, or under this
 * game's own scripts when the recording was made somewhere else
 */
static bool local_script_path(const char *recorded, char *out, size_t maxout)
{
    pf_strlcpy(out, recorded, maxout);
    SDL_RWops *stream = SDL_RWFromFile(out, "rb");
    if(!stream) {
        const char *rel = strstr(recorded, "/scripts/");
        if(!rel)
            return false;
        pf_snprintf(out, maxout, "%s%s", g_basepath, rel);
        stream = SDL_RWFromFile(out, "rb");
    }
    if(!stream)
        return false;
    SDL_RWclose(stream);
    return true;
}

/* While an automatic recording is kept, the simulation is hashed at a long
 * period, so that a viewer can tell a replay that has left the recording
 */
static void auto_det_begin(void)
{
    if(G_Det_On() || !setting_bool("pf.game.replay_checkpoints", true))
        return;
    if(Settings_Get("pf.debug.det_hash", &s_auto_det_hash) != SS_OKAY
    || Settings_Get("pf.debug.det_hash_period", &s_auto_det_period) != SS_OKAY)
        return;
    struct sval period = {.type = ST_TYPE_INT, .as_int = AUTO_DET_PERIOD};
    /* Tests ask for closer checkpoints */
    const char *asked = getenv("PF_REPLAY_DET_PERIOD");
    if(asked && atoi(asked) > 0)
        period.as_int = atoi(asked);
    struct sval on = {.type = ST_TYPE_BOOL, .as_bool = true};
    Settings_SetNoPersist("pf.debug.det_hash_period", &period);
    Settings_SetNoPersist("pf.debug.det_hash", &on);
    s_auto_det = true;
}

static void auto_det_end(void)
{
    if(!s_auto_det)
        return;
    s_auto_det = false;
    Settings_SetNoPersist("pf.debug.det_hash", &s_auto_det_hash);
    Settings_SetNoPersist("pf.debug.det_hash_period", &s_auto_det_period);
}

static bool embed_save(const char *path)
{
    SDL_RWops *stream = SDL_RWFromFile(path, "rb");
    if(!stream)
        return false;
    Sint64 size = SDL_RWsize(stream);
    uint8_t *data = (size > 0 && size < UINT32_MAX) ? PF_MALLOC(size) : NULL;
    bool ret = data && (SDL_RWread(stream, data, size, 1) == 1);
    SDL_RWclose(stream);
    if(ret) {
        put_tlv(&s_out_buf, REC_SAVE, data, (uint32_t)size);
    }
    PF_FREE(data);
    return ret;
}

static void auto_end(int reason)
{
    record_end(reason);
    s_auto = false;
    auto_det_end();
}

static bool parse_start(const uint8_t *val, uint32_t len, struct start *out)
{
    uint8_t kind, automatic;
    int32_t argc;
    size_t head = sizeof(kind) + sizeof(automatic) + sizeof(argc) + sizeof(out->script_hash);
    if(len < head + 1 || val[len - 1] != '\0')
        return false;
    memset(out, 0, sizeof(*out));
    kind = val[0];
    automatic = val[1];
    memcpy(&argc, val + 2, sizeof(argc));
    memcpy(&out->script_hash, val + 2 + sizeof(argc), sizeof(out->script_hash));
    if(argc < 0 || argc > MAX_ARGC)
        return false;
    out->kind = kind;
    out->automatic = automatic;

    const char *str = (const char*)val + head;
    const char *end = (const char*)val + len;
    pf_strlcpy(out->script, str, sizeof(out->script));
    str += strlen(str) + 1;
    for(int i = 0; i < argc; i++) {
        if(str >= end)
            return false;
        pf_strlcpy(out->argv[i], str, sizeof(out->argv[i]));
        str += strlen(str) + 1;
    }
    out->argc = argc;
    return true;
}

/* Whether a later segment is from another engine or other scripts than the first */
static bool header_differs(const struct scan *scan, const uint8_t *hdr, uint32_t len)
{
    size_t pos = 0;
    uint8_t tag;
    uint32_t clen;
    while(get_tlv(hdr, len, &pos, &tag, &clen)) {
        const uint8_t *val = hdr + pos;
        pos += clen;
        if(tag == HDR_ENGINE && (clen != strlen(scan->engine) || 0 != memcmp(val, scan->engine, clen)))
            return true;
        if(tag == HDR_TREE_HASH
        && (clen != sizeof(scan->tree_hash) || 0 != memcmp(val, &scan->tree_hash, sizeof(scan->tree_hash))))
            return true;
    }
    return false;
}

/* Reads a journal through, from its first header to the last record that is
 * whole. False, with the reason, when it cannot be viewed.
 */
static bool scan_journal(const struct bytes *in, struct scan *out, char *err, size_t errlen)
{
    memset(out, 0, sizeof(*out));
    out->depth = 1;
    size_t pos = sizeof(JOURNAL_MAGIC) + sizeof(uint16_t);
    if(in->size < pos || 0 != memcmp(in->data, JOURNAL_MAGIC, sizeof(JOURNAL_MAGIC))) {
        pf_snprintf(err, errlen, "The file is not a replay.");
        return false;
    }
    uint16_t version;
    memcpy(&version, in->data + sizeof(JOURNAL_MAGIC), sizeof(version));
    if(version != JOURNAL_VERSION) {
        pf_snprintf(err, errlen, "The replay is of format %d, and this version of the game reads format %d.",
            (int)version, JOURNAL_VERSION);
        return false;
    }
    uint8_t tag;
    uint32_t len;
    if(!get_tlv(in->data, in->size, &pos, &tag, &len) || tag != REC_HEADER) {
        pf_snprintf(err, errlen, "The replay is cut short: its header is not whole.");
        return false;
    }
    out->hdr = in->data + pos;
    out->hdr_len = len;
    pos += len;

    bool has_start = false, has_platform = false;
    size_t hpos = 0;
    uint8_t htag;
    uint32_t hlen;
    while(get_tlv(out->hdr, out->hdr_len, &hpos, &htag, &hlen)) {
        const uint8_t *val = out->hdr + hpos;
        hpos += hlen;
        switch(htag) {
        case HDR_ENGINE:
            pf_snprintf(out->engine, sizeof(out->engine), "%.*s", (int)hlen, val);
            break;
        case HDR_PLATFORM: {
            struct platform recorded;
            SDL_version sdl;
            SDL_GetVersion(&sdl);
            if(hlen != sizeof(recorded))
                break;
            memcpy(&recorded, val, sizeof(recorded));
            has_platform = true;
            if(recorded.byte_order != BYTE_ORDER_MARK || recorded.event_size != sizeof(SDL_Event)
            || recorded.sdl_major != sdl.major || recorded.sdl_minor != sdl.minor
            || recorded.sdl_patch != sdl.patch) {
                pf_snprintf(err, errlen, "The replay was recorded on another kind of machine, or with "
                    "another version of SDL (%d.%d.%d), and cannot be played here.",
                    recorded.sdl_major, recorded.sdl_minor, recorded.sdl_patch);
                return false;
            }
            break;
        }
        case HDR_START:
            has_start = parse_start(val, hlen, &out->start);
            break;
        case HDR_TREE_HASH:
            if(hlen == sizeof(out->tree_hash))
                memcpy(&out->tree_hash, val, sizeof(out->tree_hash));
            break;
        case HDR_DEPTH: {
            int32_t depth;
            if(hlen == sizeof(depth)) {
                memcpy(&depth, val, sizeof(depth));
                out->depth = MAX(depth, 1);
            }
            break;
        }
        case HDR_WINDOW:
            if(hlen == sizeof(out->window))
                memcpy(out->window, val, sizeof(out->window));
            break;
        default:
            break;
        }
    }
    if(!has_start || !has_platform
    || (out->start.kind != INPUT_START_SCRIPT && out->start.kind != INPUT_START_SAVE)) {
        pf_snprintf(err, errlen, "The replay does not say how its session starts, and cannot be played "
            "on its own.");
        return false;
    }

    /* The time is the frames' own: each segment's clock starts anywhere */
    uint32_t first_ms = 0, last_ms = 0;
    double watch_ms = 0.0;
    bool seg_begins = true;
    out->end = pos;
    while(get_tlv(in->data, in->size, &pos, &tag, &len)) {
        const uint8_t *data = in->data + pos;
        pos += len;
        if(tag == REC_END) {
            out->end = in->size;
            break;
        }
        if(tag == REC_SAVE) {
            if(!out->save) {
                out->save = data;
                out->save_len = len;
            }
        }else if(tag == REC_FRAME) {
            size_t cpos = 0;
            uint8_t ctag;
            uint32_t clen;
            int32_t nticks = 0;
            uint32_t elapsed_ms = 0;
            while(get_tlv(data, len, &cpos, &ctag, &clen)) {
                const uint8_t *val = data + cpos;
                cpos += clen;
                if(ctag == CH_SCHED && clen == sizeof(int32_t) + sizeof(float)) {
                    memcpy(&nticks, val, sizeof(nticks));
                    out->info.ticks += (nticks > 0) ? nticks : 0;
                }else if(ctag == CH_CLOCK && clen == sizeof(struct frame_clock)) {
                    struct frame_clock clock;
                    memcpy(&clock, val, sizeof(clock));
                    if(seg_begins) {
                        out->info.duration_ms += last_ms - first_ms;
                        first_ms = clock.ticks_ms;
                        last_ms = first_ms;
                        seg_begins = false;
                    }
                    elapsed_ms = clock.ticks_ms - last_ms;
                    last_ms = clock.ticks_ms;
                }
            }
            watch_ms += frame_watch_ms(nticks, elapsed_ms);
            out->info.frames++;
        }else if(tag == REC_HEADER) {
            seg_begins = true;
            out->mixed |= header_differs(out, data, len);
        }else{
            break;
        }
        out->end = pos;
    }
    out->torn = (out->end < in->size);
    if(out->start.kind == INPUT_START_SAVE && !out->save) {
        pf_snprintf(err, errlen, "The replay starts from a saved session that the file does not hold.");
        return false;
    }
    if(!out->info.frames) {
        pf_snprintf(err, errlen, "The replay holds no frames.");
        return false;
    }

    pf_strlcpy(out->info.engine, out->engine, sizeof(out->info.engine));
    pf_strlcpy(out->info.script, out->start.script, sizeof(out->info.script));
    out->info.from_save = (out->start.kind == INPUT_START_SAVE);
    out->info.duration_ms += last_ms - first_ms;
    out->watch_ms = (uint32_t)watch_ms;
    out->info.width = out->window[0];
    out->info.height = out->window[1];
    return true;
}

static void warn_put(char *warn, size_t warnlen, const char *text)
{
    if(!warn || !warnlen)
        return;
    if(warn[0])
        pf_strlcat(warn, "\n", warnlen);
    pf_strlcat(warn, text, warnlen);
}

/* What this machine cannot play a scanned journal with: false for what stops
 * it, the rest as warnings
 */
static bool scan_fits(const struct scan *scan, char *script, size_t scriptlen,
                      char *err, size_t errlen, char *warn, size_t warnlen)
{
    char text[512];
    if(warn && warnlen)
        warn[0] = '\0';
    if(scan->start.kind == INPUT_START_SCRIPT) {
        if(!local_script_path(scan->start.script, script, scriptlen)) {
            pf_snprintf(err, errlen, "The script the replay starts with is not found: %s", scan->start.script);
            return false;
        }
        uint64_t hash = 0;
        hash_file(script, &hash);
        if(hash != scan->start.script_hash)
            warn_put(warn, warnlen, "The script the replay starts with has changed since it was recorded.");
    }
    if(0 != strcmp(scan->engine, g_version)) {
        pf_snprintf(text, sizeof(text), "The replay was recorded by version %s of the engine, and this is "
            "version %s.", scan->engine, g_version);
        warn_put(warn, warnlen, text);
    }
    if(scan->tree_hash != tree_hash())
        warn_put(warn, warnlen, "The game's scripts have changed since the replay was recorded.");
    if(scan->mixed)
        warn_put(warn, warnlen, "The game was saved and gone on with in another version of the engine or its "
            "scripts.");
    if(scan->torn)
        warn_put(warn, warnlen, "The file breaks off or is damaged part way: the replay plays up to there.");

    SDL_DisplayMode dm;
    if(0 == SDL_GetDesktopDisplayMode(0, &dm) && (scan->window[0] > dm.w || scan->window[1] > dm.h)) {
        pf_snprintf(text, sizeof(text), "The replay was recorded in a %dx%d window, larger than this "
            "display.", scan->window[0], scan->window[1]);
        warn_put(warn, warnlen, text);
    }
    return true;
}

/* Where the replay a saved session carries lies in its file: false when it has none */
static bool save_replay_find(SDL_RWops *stream, Sint64 *out_start, uint64_t *out_size)
{
    char magic[sizeof(SAVE_REPLAY_MAGIC)];
    uint64_t size;
    const Sint64 foot = sizeof(size) + sizeof(magic);
    const Sint64 total = SDL_RWsize(stream);
    if(total < foot || SDL_RWseek(stream, total - foot, RW_SEEK_SET) < 0
    || SDL_RWread(stream, &size, sizeof(size), 1) != 1
    || SDL_RWread(stream, magic, sizeof(magic), 1) != 1
    || 0 != memcmp(magic, SAVE_REPLAY_MAGIC, sizeof(magic))
    || !size || size > (uint64_t)(total - foot))
        return false;
    *out_start = total - foot - (Sint64)size;
    *out_size = size;
    return true;
}

static bool save_replay_read(const char *path, struct bytes *out)
{
    SDL_RWops *stream = SDL_RWFromFile(path, "rb");
    if(!stream)
        return false;
    Sint64 start;
    uint64_t size;
    bool ret = false;
    if(save_replay_find(stream, &start, &size) && SDL_RWseek(stream, start, RW_SEEK_SET) >= 0) {
        out->data = PF_MALLOC(size);
        out->size = out->cap = out->data ? size : 0;
        ret = out->data && (SDL_RWread(stream, out->data, size, 1) == 1);
    }
    SDL_RWclose(stream);
    return ret;
}

/* The replay of the session loaded up to its save, for the recording to go on
 * from: false when the save has none, or none this engine can go on with
 */
static bool auto_take_saved(void)
{
    struct bytes saved = {0};
    struct scan scan;
    char err[256];
    bool ret = save_replay_read(s_loaded_path, &saved)
            && scan_journal(&saved, &scan, err, sizeof(err)) && !scan.torn
            && (fwrite(saved.data, saved.size, 1, s_out) == 1);
    if(ret)
        s_base_depth = scan.depth;
    bytes_free(&saved);
    return ret;
}

/* The automatic recording of a session, from its start, or from that of the
 * game a loaded one goes on with: one file that holds all a viewer needs
 */
static bool auto_begin(void)
{
    char dir[512], path[512];
    pf_snprintf(dir, sizeof(dir), "%s/%s", g_basepath, REPLAY_DIR);
    make_dir(dir);
    replay_dir_path(AUTO_FILE, path, sizeof(path));

    s_out = fopen(path, "wb");
    if(!s_out) {
        fprintf(stderr, "[input] could not open %s: no replay is kept of this session\n", path);
        return false;
    }
    s_auto = true;
    auto_det_begin();
    pf_strlcpy(s_record_path, path, sizeof(s_record_path));
    live_clock(&s_clock);
    s_rng = (uint32_t)(SDL_GetPerformanceCounter() | 1);

    bool from_save = (s_start.kind == INPUT_START_SAVE);
    if(from_save && auto_take_saved()) {
        write_header();
        flush_out();
        return (s_out != NULL);
    }
    s_base_depth = Session_StackDepth();
    rewind(s_out);
    write_magic();
    write_header();
    if(from_save && !embed_save(s_loaded_path)) {
        fprintf(stderr, "[input] could not keep the loaded save %s: no replay is kept of this session\n",
            s_loaded_path);
        auto_end(END_SESSION);
        return false;
    }
    flush_out();
    return (s_out != NULL);
}

/* The game goes on after a save or in another of its sessions: a further
 * header, in the same file
 */
static bool auto_continue(void)
{
    live_clock(&s_clock);
    s_rng = (uint32_t)(SDL_GetPerformanceCounter() | 1);
    write_header();
    flush_out();
    return (s_out != NULL);
}

/* Whether the session now begun is of the game being recorded */
static bool auto_goes_on(void)
{
    if(!s_auto || s_start.kind == INPUT_START_SAVE)
        return false;
    if(s_start.kind == INPUT_START_SAME)
        return true;
    return !s_new_game && Session_StackDepth() >= s_base_depth;
}

static void view_restore_settings(void)
{
    for(int i = s_view.nsaved - 1; i >= 0; i--)
        Settings_SetNoPersist(s_view.saved[i].name, &s_view.saved[i].val);
    s_view.nsaved = 0;
}

/* The recorded settings, for the viewing alone: what they replace is kept */
static void view_apply_settings(const uint8_t *hdr, uint32_t len)
{
    size_t pos = 0;
    uint8_t tag;
    uint32_t clen;
    while(get_tlv(hdr, len, &pos, &tag, &clen)) {
        const uint8_t *val = hdr + pos;
        pos += clen;
        if(tag != HDR_SETTING)
            continue;
        const char *name = (const char*)val;
        size_t namelen = strnlen(name, clen);
        if(namelen + 1 + sizeof(struct sval) != clen || namelen >= SETT_NAME_LEN)
            continue;
        struct sval recorded, curr;
        memcpy(&recorded, val + namelen + 1, sizeof(recorded));
        recorded.as_string[sizeof(recorded.as_string) - 1] = '\0';
        if(Settings_Get(name, &curr) != SS_OKAY || sval_equal(&curr, &recorded))
            continue;
        bool saved = false;
        for(int i = 0; i < s_view.nsaved && !saved; i++)
            saved = (0 == strcmp(s_view.saved[i].name, name));
        if(!saved && s_view.nsaved == MAX_VIEW_SETTINGS)
            continue;
        if(Settings_SetNoPersist(name, &recorded) != SS_OKAY || saved)
            continue;
        pf_strlcpy(s_view.saved[s_view.nsaved].name, name, SETT_NAME_LEN);
        s_view.saved[s_view.nsaved].val = curr;
        s_view.nsaved++;
    }
}

static void view_remove_files(void)
{
    char path[512];
    replay_dir_path(VIEW_SAVE_FILE, path, sizeof(path));
    remove(path);
    replay_dir_path(VIEW_DISCARD_FILE, path, sizeof(path));
    remove(path);
}

static void view_note_result(void)
{
    LF_STORE(&s_has_result, 0, LF_REL);
    memset(&s_result, 0, sizeof(s_result));
    pf_strlcpy(s_result.path, s_view.path, sizeof(s_result.path));
    pf_strlcpy(s_result.why, s_view.ended ? s_view.why : "The replay was left.", sizeof(s_result.why));
    s_result.finished = (s_view.frames >= s_view.total_frames);
    s_result.frames = s_view.frames;
    s_result.total_frames = s_view.total_frames;
    s_result.ticks = s_view.ticks;
    s_result.total_ticks = s_view.total_ticks;
    s_result.checkpoints = s_det_checked;
    s_result.checkpoints_diverged = s_det_diverged;
    s_result.diverged_tick = s_view.diverged_tick;
    s_result.frame_hashes = s_fhash_checked;
    s_result.frame_hashes_diverged = s_fhash_diverged;
    LF_STORE(&s_has_result, 1, LF_REL);
}

/* The viewer lets go of everything: live input from here on */
static void view_close(void)
{
    bool was_replaying = (mode() == MODE_REPLAY);
    if(was_replaying) {
        replay_report();
        view_note_result();
        s_view_end_due = true;
    }
    bytes_free(&s_in);
    s_in_pos = 0;
    view_restore_settings();
    view_remove_files();
    G_View_Reset();

    char fail[sizeof(s_view.fail)];
    pf_strlcpy(fail, s_view.fail, sizeof(fail));
    memset(&s_view, 0, sizeof(s_view));
    pf_strlcpy(s_view.fail, fail, sizeof(s_view.fail));

    if(was_replaying) {
        set_mode(MODE_LIVE);
        hand_back();
    }
}

/* The replay stops where it is and the world stays as it stands */
static void view_end(const char *why)
{
    if(s_view.ended)
        return;
    s_view.ended = true;
    pf_strlcpy(s_view.why, why, sizeof(s_view.why));
    printf("[input] viewing ended at frame %llu tick %llu: %s\n", (unsigned long long)s_view.frames,
        (unsigned long long)G_SimTick(), why);
    fflush(stdout);
}

/* The session viewed goes on with live input, under the recorded settings, and
 * the one that was put aside for it is dropped
 */
static void view_take_over(void)
{
    s_view.nsaved = 0;
    view_close();
    s_loaded_path[0] = '\0';
    Session_KeepViewed();
    s_view_end_due = false;
    E_Global_Notify(EVENT_INPUT_REPLAY_ENDED, NULL, ES_ENGINE);
}

/* The next header of the journal being viewed, and the save it may carry */
static bool view_peek_header(const uint8_t **out_hdr, uint32_t *out_len, struct start *out_start)
{
    size_t pos = s_in_pos;
    uint8_t tag;
    if(!get_tlv(s_in.data, s_in.size, &pos, &tag, out_len) || tag != REC_HEADER)
        return false;
    *out_hdr = s_in.data + pos;
    memset(out_start, 0, sizeof(*out_start));
    pos = 0;
    uint32_t len;
    while(get_tlv(*out_hdr, *out_len, &pos, &tag, &len)) {
        if(tag == HDR_START)
            return parse_start(*out_hdr + pos, len, out_start);
        pos += len;
    }
    return false;
}

static bool view_take_header(void)
{
    size_t pos = s_in_pos;
    uint8_t tag;
    uint32_t len;
    if(!get_tlv(s_in.data, s_in.size, &pos, &tag, &len) || tag != REC_HEADER)
        return false;
    const uint8_t *hdr = s_in.data + pos;
    pos += len;
    view_apply_settings(hdr, len);
    if(!replay_header(hdr, len))
        return false;
    s_view.new_segment = true;
    size_t next = pos;
    if(get_tlv(s_in.data, s_in.size, &next, &tag, &len) && tag == REC_SAVE)
        pos = next + len;
    s_in_pos = pos;
    return true;
}

static void view_parse_cues(void)
{
    const char *cues = getenv("PF_REPLAY_VIEW_CUES");
    s_view.ncues = 0;
    while(cues && *cues && s_view.ncues < MAX_VIEW_CUES) {
        struct view_cue *cue = &s_view.cues[s_view.ncues];
        unsigned long long frame;
        if(2 != sscanf(cues, "%llu:%15[a-z0-9]", &frame, cue->what))
            break;
        cue->frame = frame;
        s_view.ncues++;
        cues = strchr(cues, ',');
        cues = cues ? cues + 1 : NULL;
    }
}

static void view_act(const struct ui_view_actions *act)
{
    if(act->toggle_pause && !s_view.ended)
        s_view.paused = !s_view.paused;
    if(act->speed >= 0 && act->speed < VIEW_NSPEEDS) {
        /* What the last speed was behind by is not made up for at the new one */
        if(act->speed != s_view.speed && s_view.has_first)
            s_view.play_ms = s_view.rel_ms;
        s_view.speed = act->speed;
    }
    if(act->toggle_view) {
        s_view.free_cam = !s_view.free_cam;
        G_View_SetFreeCamera(s_view.free_cam);
    }
    if(act->toggle_fog) {
        s_view.reveal = !s_view.reveal;
        G_View_SetReveal(s_view.reveal);
    }
    if(act->exit && !s_view.returning) {
        s_view.returning = true;
        Session_RequestReturn();
    }
}

static void view_run_cues(void)
{
    for(int i = 0; i < s_view.ncues; i++) {
        const struct view_cue *cue = &s_view.cues[i];
        if(cue->frame != s_view.shown)
            continue;
        struct ui_view_actions act = {.speed = -1};
        if(0 == strcmp(cue->what, "pause"))
            act.toggle_pause = !s_view.paused;
        else if(0 == strcmp(cue->what, "play"))
            act.toggle_pause = s_view.paused;
        else if(0 == strcmp(cue->what, "free"))
            act.toggle_view = !s_view.free_cam;
        else if(0 == strcmp(cue->what, "player"))
            act.toggle_view = s_view.free_cam;
        else if(0 == strcmp(cue->what, "fog"))
            act.toggle_fog = s_view.reveal;
        else if(0 == strcmp(cue->what, "nofog"))
            act.toggle_fog = !s_view.reveal;
        else if(0 == strncmp(cue->what, "speed", 5))
            act.speed = atoi(cue->what + 5);
        else if(0 == strcmp(cue->what, "pan"))
            G_View_MoveCamera(40.0f, 25.0f, -1);
        else if(0 == strcmp(cue->what, "shot") && getenv("PF_REPLAY_VIEW_SHOTS")) {
            char path[512];
            pf_snprintf(path, sizeof(path), "%s/shot-%llu.ppm", getenv("PF_REPLAY_VIEW_SHOTS"),
                (unsigned long long)s_view.shown);
            char resolved[PF_PATH_LEN];
            if(PF_Path_Resolve(path, resolved))
                R_RequestFramebufferDump(resolved);
        }else if(0 == strcmp(cue->what, "exit"))
            act.exit = true;
        printf("[input] viewer cue at shown frame %llu: %s\n", (unsigned long long)s_view.shown, cue->what);
        fflush(stdout);
        view_act(&act);
    }
    /* The cue "0:endexit" leaves once the recording has run out */
    if(s_view.ended && !s_view.returning) {
        for(int i = 0; i < s_view.ncues; i++) {
            if(0 == strcmp(s_view.cues[i].what, "endexit")) {
                struct ui_view_actions act = {.speed = -1, .exit = true};
                view_act(&act);
                break;
            }
        }
    }
}

/* The window's own input, for the viewer's controls and nothing else */
static void view_live_input(void)
{
    SDL_Event event;
    int wheel = 0;
    bool space = false;

    SDL_PumpEvents();
    UI_ViewInputBegin();
    while(SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT) > 0) {
        if(event.type == SDL_QUIT
        || (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_q && (event.key.keysym.mod & KMOD_LALT)))
            s_view.quit = true;
        if(event.type == SDL_DROPFILE || event.type == SDL_DROPTEXT) {
            SDL_free(event.drop.file);
            continue;
        }
        if(event.type == SDL_KEYDOWN && !event.key.repeat && event.key.keysym.sym == SDLK_SPACE)
            space = true;
        if(event.type == SDL_MOUSEWHEEL)
            wheel += (event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) ? -event.wheel.y : event.wheel.y;
        if(event.type == SDL_MOUSEBUTTONDOWN && event.button.button == SDL_BUTTON_LEFT) {
            s_view.clicked = true;
            s_view.click_x = event.button.x;
            s_view.click_y = event.button.y;
        }
        UI_ViewHandleEvent(&event);
    }
    UI_ViewInputEnd();
    s_view.input_taken = true;

    if(space && !s_view.ended)
        s_view.paused = !s_view.paused;
    s_view.zoom += wheel;
}

static void view_move_camera(bool over_controls, uint32_t dt_ms)
{
    bool clicked = s_view.clicked;
    s_view.clicked = false;
    if(!s_view.free_cam) {
        s_view.minimap_drag = false;
        return;
    }
    const Uint8 *keys = SDL_GetKeyboardState(NULL);
    int x, y, w = 0, h = 0;
    Uint32 buttons = SDL_GetMouseState(&x, &y);
    SDL_GetWindowSize(s_window, &w, &h);

    if(clicked && w > 0 && h > 0) {
        s_view.minimap_drag = !over_controls
            && G_View_LookAtMinimap((float)s_view.click_x / w, (float)s_view.click_y / h, false);
    }
    if(!(buttons & SDL_BUTTON_LMASK))
        s_view.minimap_drag = false;
    if(s_view.minimap_drag)
        G_View_LookAtMinimap((float)x / w, (float)y / h, true);
    bool focused = (SDL_GetWindowFlags(s_window) & SDL_WINDOW_MOUSE_FOCUS);

    float right = 0.0f, front = 0.0f;
    if(keys[SDL_SCANCODE_RIGHT] || keys[SDL_SCANCODE_D] || (focused && x >= w - 1))
        right += 1.0f;
    if(keys[SDL_SCANCODE_LEFT] || keys[SDL_SCANCODE_A] || (focused && x <= 0))
        right -= 1.0f;
    if(keys[SDL_SCANCODE_UP] || keys[SDL_SCANCODE_W] || (focused && y <= 0))
        front += 1.0f;
    if(keys[SDL_SCANCODE_DOWN] || keys[SDL_SCANCODE_S] || (focused && y >= h - 1))
        front -= 1.0f;

    int zoom = over_controls ? 0 : (int)s_view.zoom;
    s_view.zoom = 0.0f;
    float step = dt_ms / 1000.0f;
    if(right != 0.0f || front != 0.0f || zoom)
        G_View_MoveCamera(right * step, front * step, zoom);
}

/* The viewer's controls, drawn over the frame about to be shown */
static void view_controls(void)
{
    uint32_t now = SDL_GetTicks();
    uint32_t dt = MIN(now - s_view.last_shown_ms, 100);
    s_view.last_shown_ms = now;

    struct ui_view_state state = {
        .paused = s_view.paused,
        .ended = s_view.ended,
        .free_cam = s_view.free_cam,
        .reveal = s_view.reveal,
        .diverged = s_view.diverged,
        .speed = s_view.speed,
        .tick = s_view.ticks,
        .total_ticks = s_view.total_ticks,
        .ms = s_view.rel_ms,
        .total_ms = s_view.duration_ms,
        .diverged_tick = s_view.diverged_tick,
        .why = s_view.why,
        .cursor = !s_view.free_cam && s_view.rec_w > 0 && s_view.rec_h > 0,
        .cursor_x = s_view.rec_w > 0 ? (float)s_poll.x / s_view.rec_w : 0.0f,
        .cursor_y = s_view.rec_h > 0 ? (float)s_poll.y / s_view.rec_h : 0.0f,
    };
    struct ui_view_actions act;
    UI_ViewControls(&state, &act);
    s_view.input_taken = false;

    view_act(&act);
    view_run_cues();
    view_move_camera(act.hovered, dt);
    s_view.shown++;
}

/* How long the next recorded frame takes to watch, or false at the journal's end */
static bool view_peek_frame_ms(double *out)
{
    size_t pos = s_in_pos;
    uint8_t tag;
    uint32_t len;
    if(!get_tlv(s_in.data, s_in.size, &pos, &tag, &len) || tag != REC_FRAME)
        return false;
    const uint8_t *data = s_in.data + pos;
    size_t cpos = 0;
    uint8_t ctag;
    uint32_t clen;
    int32_t nticks = 0;
    bool has_clock = false;
    struct frame_clock clock;
    while(get_tlv(data, len, &cpos, &ctag, &clen)) {
        if(ctag == CH_CLOCK && clen == sizeof(clock)) {
            memcpy(&clock, data + cpos, sizeof(clock));
            has_clock = true;
        }else if(ctag == CH_SCHED && clen == sizeof(int32_t) + sizeof(float)) {
            memcpy(&nticks, data + cpos, sizeof(nticks));
        }
        cpos += clen;
    }
    if(!has_clock)
        return false;
    *out = frame_watch_ms(nticks, clock.ticks_ms - s_view.last_frame_ms);
    return true;
}

/* Starts the viewing asked for: false with the reason when it cannot */
static bool view_start(const char *path, int speed, enum input_view_end at_end, char *err, size_t errlen)
{
    struct scan scan;
    char script[512] = {0};

    bytes_free(&s_in);
    if(!read_journal(path)) {
        pf_snprintf(err, errlen, "The file could not be read: %s", path);
        return false;
    }
    if(!scan_journal(&s_in, &scan, err, errlen)
    || !scan_fits(&scan, script, sizeof(script), err, errlen, NULL, 0)) {
        bytes_free(&s_in);
        return false;
    }

    char save[512] = {0};
    if(scan.start.kind == INPUT_START_SAVE) {
        char dir[512];
        pf_snprintf(dir, sizeof(dir), "%s/%s", g_basepath, REPLAY_DIR);
        make_dir(dir);
        replay_dir_path(VIEW_SAVE_FILE, save, sizeof(save));
        SDL_RWops *stream = SDL_RWFromFile(save, "wb");
        bool written = stream && (SDL_RWwrite(stream, scan.save, 1, scan.save_len) == scan.save_len);
        if(stream)
            SDL_RWclose(stream);
        if(!written) {
            pf_snprintf(err, errlen, "The replay's saved session could not be written to %s", save);
            bytes_free(&s_in);
            remove(save);
            return false;
        }
    }

    /* What the recording of the session that asks changed is put back ahead of
     * the viewer's own settings: the recording itself ends with the segment
     */
    auto_det_end();

    memset(&s_view, 0, sizeof(s_view));
    s_view.armed = true;
    s_view.speed = speed;
    s_view.at_end = at_end;
    pf_strlcpy(s_view.path, path, sizeof(s_view.path));
    s_view.automatic = scan.start.automatic;
    s_view.total_frames = scan.info.frames;
    s_view.total_ticks = scan.info.ticks;
    s_view.duration_ms = scan.watch_ms;
    s_view.base_depth = scan.depth;
    s_view.rec_w = scan.window[0];
    s_view.rec_h = scan.window[1];
    /* What is past the last whole record is never read */
    s_in.size = scan.end;
    s_in_pos = sizeof(JOURNAL_MAGIC) + sizeof(uint16_t);
    view_apply_settings(scan.hdr, scan.hdr_len);

    char *argv[MAX_ARGC + 1];
    for(int i = 0; i < scan.start.argc; i++)
        argv[i] = scan.start.argv[i];
    bool from_save = (scan.start.kind == INPUT_START_SAVE);
    Session_RequestView(from_save, from_save ? save : script, scan.depth, scan.start.argc, argv);
    return true;
}

/* A viewer's frame: the window's input to the controls, then the next
 * recorded frame at the pace asked, or none while the replay stands still
 */
static void view_frame_begin(void)
{
    if(!s_view.input_taken)
        view_live_input();

    if(LF_XCHG(&s_view.end_asked, 0, LF_AR))
        view_end("The recorded session ended here.");

    uint32_t now = SDL_GetTicks();
    uint32_t live_dt = MIN(now - s_view.last_live_ms, 100);
    s_view.last_live_ms = now;
    s_view.skip_render = false;
    s_view.still = (s_view.paused || s_view.ended || s_view.returning);

    /* A frame recorded with many ticks is held for as long as they take, the controls at work meanwhile */
    float held_speed = s_view_speeds[s_view.speed];
    if(!s_view.still && s_view.has_first && held_speed > 0.0f && s_view.rel_ms > s_view.play_ms) {
        s_view.play_ms = MIN(s_view.play_ms + live_dt * held_speed, s_view.rel_ms);
        if(s_view.rel_ms > s_view.play_ms) {
            SDL_Delay(MIN((uint32_t)((s_view.rel_ms - s_view.play_ms) / held_speed), VIEW_HOLD_MS));
            s_view.still = true;
        }
        live_dt = 0;
    }

    if(!s_view.still) {
        uint8_t end;
        size_t pos = s_in_pos;
        uint8_t tag = 0;
        uint32_t len;
        bool more = get_tlv(s_in.data, s_in.size, &pos, &tag, &len);
        if(more && tag == REC_HEADER) {
            view_end("The replay no longer follows the recording: it saved or changed session here, "
                "and this run did not.");
            s_view.still = true;
        }else if(!replay_next_frame(&end)) {
            view_end(end == END_QUIT ? "The recording quit here."
                   : end == END_SESSION ? "The recorded session ended here."
                   : "The replay ends here.");
            s_view.still = true;
        }
    }

    if(s_view.ended && !s_view.returning) {
        if(s_view.at_end == INPUT_VIEW_END_CONTINUE) {
            view_take_over();
            return;
        }
        if(s_view.at_end == INPUT_VIEW_END_RETURN) {
            s_view.returning = true;
            Session_RequestReturn();
        }
    }

    if(!s_view.still) {
        if(!s_view.has_first) {
            s_view.has_first = true;
            s_view.play_ms = 0.0;
        }
        if(s_view.new_segment) {
            s_view.new_segment = false;
            s_view.last_frame_ms = s_clock.ticks_ms;
        }
        float speed = s_view_speeds[s_view.speed];
        s_view.rel_ms += frame_watch_ms(s_rframe.has_sched ? s_rframe.nticks : 0,
            s_clock.ticks_ms - s_view.last_frame_ms);
        s_view.last_frame_ms = s_clock.ticks_ms;
        double rel = s_view.rel_ms;
        double next_ms;
        bool has_next = view_peek_frame_ms(&next_ms);
        bool shown_lately = (now - s_view.last_shown_ms < VIEW_SKIP_MAX_MS);

        if(speed == 0.0f) {
            s_view.play_ms = rel;
            s_view.skip_render = has_next && shown_lately;
        }else{
            s_view.play_ms += live_dt * speed;
            /* A stretch too heavy for the pace plays as fast as it can, and
             * leaves nothing to rush through after it
             */
            s_view.play_ms = MIN(s_view.play_ms, rel + VIEW_BEHIND_MAX_MS * speed);
            if(rel > s_view.play_ms) {
                uint32_t wait = (uint32_t)((rel - s_view.play_ms) / speed);
                if(wait <= VIEW_HOLD_MS) {
                    SDL_Delay(wait);
                    s_view.play_ms = rel;
                    s_view.last_live_ms = SDL_GetTicks();
                }
            }else{
                /* Behind the pace: the frame is run and the next one shown instead */
                s_view.skip_render = has_next && shown_lately && (rel + next_ms <= s_view.play_ms);
            }
        }
    }
    if(!s_view.skip_render)
        view_controls();
}

/*****************************************************************************/
/* EXTERN FUNCTIONS                                                          */
/*****************************************************************************/

bool Input_Init(SDL_Window *window, const char *script)
{
    ss_e status;
    (void)status;

    s_window = window;
    SDL_GetDesktopDisplayMode(0, &s_desktop);

    /* A replay is kept of every session, for the player to save */
    status = Settings_Create((struct setting){
        .name = "pf.game.replay_recording",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = true
        },
        .prio = 0,
        .validate = bool_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    /* The kept replay holds hashes of the simulation, to check a viewing against */
    status = Settings_Create((struct setting){
        .name = "pf.game.replay_checkpoints",
        .val = (struct sval) {
            .type = ST_TYPE_BOOL,
            .as_bool = true
        },
        .prio = 0,
        .validate = bool_validate,
        .commit = NULL,
    });
    assert(status == SS_OKAY);

    char dir[512];
    pf_snprintf(dir, sizeof(dir), "%s/%s", g_basepath, REPLAY_DIR);
    make_dir(dir);

    memset(&s_start, 0, sizeof(s_start));
    s_start.kind = INPUT_START_SCRIPT;
    pf_strlcpy(s_start.script, script, sizeof(s_start.script));

    G_Det_SetCheckpointHook(note_det_checkpoint);
    return true;
}

void Input_SessionSavePath(const char *path, char *out, size_t maxout)
{
    /* A viewed replay's saves are made, as the recording's were, and thrown away */
    if(s_view.active) {
        char path[512], resolved[PF_PATH_LEN];
        replay_dir_path(VIEW_DISCARD_FILE, path, sizeof(path));
        pf_strlcpy(out, PF_Path_Resolve(path, resolved) ? resolved : "", maxout);
        return;
    }
    pf_strlcpy(out, path, maxout);
}

void Input_Shutdown(void)
{
    Input_SegmentEnd(true);
    if(s_auto)
        auto_end(END_QUIT);
    if(s_view.active || s_view.armed)
        view_close();
    bytes_free(&s_in);
    if(s_ext_value)
        PF_FREE(s_ext_value);
}

void Input_SegmentBegin(void)
{
    ASSERT_IN_MAIN_THREAD();
    assert(mode() == MODE_LIVE);

    live_poll(&s_poll);
    s_frames = 0;

    if(s_view.fail[0] && !s_view.armed && !s_view.active) {
        static char fail[sizeof(s_view.fail)];
        pf_strlcpy(fail, s_view.fail, sizeof(fail));
        s_view.fail[0] = '\0';
        E_Global_Notify(EVENT_SESSION_FAIL_LOAD, fail, ES_ENGINE);
    }
    if(s_view_end_due) {
        s_view_end_due = false;
        E_Global_Notify(EVENT_INPUT_REPLAY_ENDED, NULL, ES_ENGINE);
    }

    /* A viewing starts with the session its journal describes, and goes on
     * across the saves the recording made
     */
    if(s_view.armed || s_view.active) {
        if(s_auto)
            auto_end(END_SESSION);
        char discard[512];
        replay_dir_path(VIEW_DISCARD_FILE, discard, sizeof(discard));
        bool first = s_view.armed;
        s_view.armed = false;
        const uint8_t *hdr;
        uint32_t len;
        struct start start;
        bool more = view_peek_header(&hdr, &len, &start);
        /* The game was loaded from this save when it went on: so is the viewing */
        if(more && !first && !s_view.loading && start.kind == INPUT_START_SAVE) {
            s_view.loading = true;
            view_apply_settings(hdr, len);
            Session_RequestViewLoad(discard);
            return;
        }
        s_view.loading = false;
        remove(discard);
        S_Thread_HoldViews(true);
        if(view_take_header()) {
            if(first) {
                s_view.active = true;
                s_det_checked = s_det_diverged = s_det_unmatched = 0;
                s_fhash_checked = s_fhash_diverged = 0;
                s_fhash_parts = 0;
                s_view.last_live_ms = s_view.last_shown_ms = SDL_GetTicks();
                view_parse_cues();
                printf("[input] viewing %llu frames, %llu ticks from tick %llu\n",
                    (unsigned long long)s_view.total_frames, (unsigned long long)s_view.total_ticks,
                    (unsigned long long)G_SimTick());
                fflush(stdout);
            }
            set_mode(MODE_REPLAY);
            s_release_due = false;
            memcpy(s_noted_keys, SDL_GetKeyboardState(NULL), sizeof(s_noted_keys));
            s_noted_keys[0] ^= 1;
            return;
        }
        S_Thread_HoldViews(false);
        if(first) {
            /* The session is not the one recorded: back to where the viewing was asked for */
            pf_snprintf(s_view.fail, sizeof(s_view.fail), "The replay does not fit the session it starts: "
                "the game may have changed since it was recorded.");
            s_view.active = true;
            s_view.returning = true;
            s_view.ended = true;
            Session_RequestReturn();
        }else{
            set_mode(MODE_REPLAY);
            view_end(more ? "The replay no longer follows the recording." : "The recorded session ended here.");
        }
        return;
    }

    /* The recording goes on in its file through the sessions of one game */
    bool wanted = setting_bool("pf.game.replay_recording", true);
    if(s_auto && (!wanted || !auto_goes_on()))
        auto_end(END_SESSION);
    if(!wanted)
        return;
    if(!s_auto && s_start.kind != INPUT_START_SCRIPT && s_start.kind != INPUT_START_SAVE)
        return;

    /* The view tasks run only in the joins, as the frames' script work is to
     * run where the journal puts it: held before the journal takes its seed
     */
    S_Thread_HoldViews(true);
    if(!(s_auto ? auto_continue() : auto_begin())) {
        S_Thread_HoldViews(false);
        return;
    }
    set_mode(MODE_RECORD);
    memcpy(s_noted_keys, SDL_GetKeyboardState(NULL), sizeof(s_noted_keys));
    s_noted_keys[0] ^= 1;
}

void Input_SegmentEnd(bool quit)
{
    if(s_view.active) {
        /* A save or a change of session the recording made: the journal goes on after it */
        if(!quit && !s_view.returning) {
            set_mode(MODE_LIVE);
            return;
        }
        view_close();
        s_loaded_path[0] = '\0';
        return;
    }
    if(mode() != MODE_RECORD)
        return;
    /* The recording's file stays open: the session may go on */
    if(quit)
        auto_end(END_QUIT);
    else
        flush_out();
    set_mode(MODE_LIVE);
    s_loaded_path[0] = '\0';
}

void Input_NoteSessionStart(enum input_start kind, const char *path, int argc, char **argv, bool new_game)
{
    s_new_game = new_game;
    if(kind == INPUT_START_SAME) {
        s_start.kind = kind;
        return;
    }
    memset(&s_start, 0, sizeof(s_start));
    s_start.kind = kind;
    s_loaded_path[0] = '\0';
    if(kind == INPUT_START_SAVE) {
        pf_strlcpy(s_loaded_path, path, sizeof(s_loaded_path));
    }else if(kind == INPUT_START_SCRIPT) {
        pf_strlcpy(s_start.script, path, sizeof(s_start.script));
        s_start.argc = MIN(argc, MAX_ARGC);
        for(int i = 0; i < s_start.argc; i++)
            pf_strlcpy(s_start.argv[i], argv[i], sizeof(s_start.argv[i]));
    }
}

void Input_FrameBegin(void)
{
    ASSERT_IN_MAIN_THREAD();

    if(LF_XCHG(&s_view_asked, 0, LF_AR)) {
        static char fail[256];
        if(!view_start(s_view_path, s_view_speed, s_view_at_end, fail, sizeof(fail)))
            E_Global_Notify(EVENT_SESSION_FAIL_LOAD, fail, ES_ENGINE);
    }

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
    case MODE_REPLAY:
        view_frame_begin();
        break;
    default:
        break;
    }
    /* A frame's size is the one polled or recorded for it, which a change of resolution comes ahead of */
    R_FollowDrawableSize();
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
    }else if(m == MODE_REPLAY && G_Det_On() && s_rframe.has_fhash && !s_view.free_cam) {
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
    if(s_view.active) {
        s_view.frames++;
        s_view.ticks += (s_rframe.has_sched && s_rframe.nticks > 0) ? s_rframe.nticks : 0;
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

bool Input_AppendReplay(SDL_RWops *stream)
{
    if(!s_auto || !s_out)
        return true;
    SDL_RWops *in = SDL_RWFromFile(s_record_path, "rb");
    if(!in)
        return false;
    uint64_t size = 0;
    uint8_t buff[64 * 1024];
    size_t nread;
    bool ret = true;
    while(ret && (nread = SDL_RWread(in, buff, 1, sizeof(buff))) > 0) {
        ret = (SDL_RWwrite(stream, buff, 1, nread) == nread);
        size += nread;
    }
    SDL_RWclose(in);
    return ret && (SDL_RWwrite(stream, &size, sizeof(size), 1) == 1)
        && (SDL_RWwrite(stream, SAVE_REPLAY_MAGIC, sizeof(SAVE_REPLAY_MAGIC), 1) == 1);
}

bool Input_Recording(void)
{
    /* A replayed script is told what the recorded one was */
    if(mode() == MODE_REPLAY)
        return s_replay_automatic;
    return (mode() == MODE_RECORD) && s_auto;
}

bool Input_SaveReplay(const char *path, char *err, size_t errlen)
{
    char live[600] = "";
    if(mode() == MODE_RECORD && s_auto) {
        /* What the file holds is whole up to the last frame: it is written every frame */
        if(!copy_file(s_record_path, path))
            pf_snprintf(live, sizeof(live), "Could not write the replay to %s", path);
    }else if(mode() != MODE_REPLAY) {
        pf_snprintf(live, sizeof(live), "No replay is being kept of this session.");
    }
    /* A replayed session is told what the recorded one was, and writes nothing */
    const char *said = Input_External(INPUT_EXT_REPLAY_SAVE, live);
    pf_snprintf(err, errlen, "%s", said ? said : "");
    return (err[0] == '\0');
}

bool Input_ReplayCheck(const char *path, struct input_replay_info *out, char *err, size_t errlen,
                       char *warn, size_t warnlen)
{
    struct bytes in = {0};
    struct scan scan;
    char script[512];
    bool ret = false;

    if(!read_file(path, &in)) {
        pf_snprintf(err, errlen, "The file could not be read: %s", path);
    }else{
        ret = scan_journal(&in, &scan, err, errlen)
           && scan_fits(&scan, script, sizeof(script), err, errlen, warn, warnlen);
        if(ret && out)
            *out = scan.info;
    }
    bytes_free(&in);
    return ret;
}

bool Input_ReplayStart(const char *path, float speed, enum input_view_end at_end, char *err, size_t errlen)
{
    int idx = 0;
    while(idx < VIEW_NSPEEDS && s_view_speeds[idx] != speed)
        idx++;
    if(idx == VIEW_NSPEEDS) {
        pf_snprintf(err, errlen, "A replay plays at speed 1, 2 or 4, or 0 for as fast as it can.");
        return false;
    }
    if(s_view.active || s_view.armed || mode() == MODE_REPLAY || LF_LOAD(&s_view_asked, LF_ACQ)) {
        pf_snprintf(err, errlen, "A replay is already playing.");
        return false;
    }
    if(!Input_ReplayCheck(path, NULL, err, errlen, NULL, 0))
        return false;
    pf_strlcpy(s_view_path, path, sizeof(s_view_path));
    s_view_speed = idx;
    s_view_at_end = at_end;
    LF_STORE(&s_view_asked, 1, LF_REL);
    return true;
}

bool Input_ReplayResult(struct input_replay_result *out)
{
    /* A session that is recorded, or replayed, is always told of none */
    if(mode() != MODE_LIVE || !LF_LOAD(&s_has_result, LF_ACQ))
        return false;
    *out = s_result;
    return true;
}

void Input_ViewStartFailed(void)
{
    if(!s_view.armed)
        return;
    view_close();
    /* The session that asked goes on, and so does the recording kept of it */
    if(s_auto)
        auto_det_begin();
}

bool Input_ViewAllowsRequest(int depth, bool new_game)
{
    if(!s_view.active || s_view.returning)
        return true;
    if(!new_game && depth >= s_view.base_depth)
        return true;
    /* The recorded session left here: the viewing stands still instead */
    LF_STORE(&s_view.end_asked, 1, LF_REL);
    return false;
}

bool Input_Viewing(void)
{
    return s_view.active;
}

bool Input_ViewStill(void)
{
    return s_view.active && s_view.still;
}

bool Input_ViewSkipsRender(void)
{
    return s_view.active && s_view.skip_render;
}

bool Input_ViewHidesUI(void)
{
    return s_view.active && s_view.free_cam;
}

bool Input_ViewQuit(void)
{
    return s_view.active && s_view.quit;
}

void Input_ViewEnd(const char *why)
{
    if(s_view.active)
        view_end(why);
}
