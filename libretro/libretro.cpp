/*
 * DOSBox-X as a libretro core.
 *
 * DOSBox-X runs as it does on its own, with its in-tree SDL 1.2 built with
 * the dummy video and audio drivers (vs/sdl/include/SDL_config_libretro.h):
 * its main() (dosbox_main here) runs on a libco thread and gives control
 * back to the frontend once per frame's worth of emulated time
 * (increaseticks, src/dosbox.cpp). The frame is the SDL surface DOSBox-X
 * draws into (GFX_EndUpdate, src/gui/sdlmain.cpp), the sound what its mixer
 * has ready (MIXER_LibretroPull, src/hardware/mixer.cpp), and the keyboard
 * and mouse reach it as SDL events, as they would from a window.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "libretro.h"
#include "libco.h"
#include "SDL.h"

#include "libretro_dosbox_x.h"
#include "libretro_vfs.h"

int dosbox_main(int argc, char *argv[]);
void MIXER_LibretroPull(int16_t *out, unsigned frames);
unsigned MIXER_LibretroRate(void);

static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static retro_log_printf_t log_cb;

static cothread_t main_thread;
static cothread_t emu_thread;
static bool emu_done;

static std::string content_path;
static std::string system_dir;
static std::string save_dir;

#define CORE_FPS 60.0
#define CORE_RATE 48000

static double frame_ms_frac;

/* the last frame DOSBox-X drew, XRGB8888 */
static std::vector<uint32_t> frame;
static unsigned frame_w = 640, frame_h = 400;
static bool frame_new;

static void log_printf(enum retro_log_level level, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (log_cb)
        log_cb(level, "%s", buf);
    else
        fputs(buf, stderr);
}

/* ---- called from DOSBox-X, on the emulation thread ---- */

void libretro_yield(void)
{
    co_switch(main_thread);
}

unsigned libretro_frame_ms(void)
{
    frame_ms_frac += 1000.0 / CORE_FPS;
    unsigned ms = (unsigned)frame_ms_frac;
    frame_ms_frac -= ms;
    return ms;
}

void libretro_present(SDL_Surface *surface)
{
    if (!surface || !surface->pixels || surface->w <= 0 || surface->h <= 0)
        return;
    const unsigned w = (unsigned)surface->w, h = (unsigned)surface->h;
    frame.resize((size_t)w * h);
    const SDL_PixelFormat *fmt = surface->format;
    const uint8_t *src = (const uint8_t *)surface->pixels;
    if (fmt->BytesPerPixel == 4) {
        for (unsigned y = 0; y < h; y++)
            memcpy(&frame[(size_t)y * w], src + (size_t)y * surface->pitch, (size_t)w * 4);
    } else {
        for (unsigned y = 0; y < h; y++) {
            const uint8_t *row = src + (size_t)y * surface->pitch;
            for (unsigned x = 0; x < w; x++) {
                Uint32 px = 0;
                switch (fmt->BytesPerPixel) {
                case 1: px = row[x]; break;
                case 2: px = ((const Uint16 *)row)[x]; break;
                case 3: px = row[x * 3] | (row[x * 3 + 1] << 8) | (row[x * 3 + 2] << 16); break;
                }
                Uint8 r, g, b;
                SDL_GetRGB(px, (SDL_PixelFormat *)fmt, &r, &g, &b);
                frame[(size_t)y * w + x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            }
        }
    }
    frame_w = w;
    frame_h = h;
    frame_new = true;
}

extern "C" int libretro_putenv(const char *s)
{
    const char *eq = strchr(s, '=');
#ifdef _WIN32
    /* "NAME=" removes it there */
    if (!eq)
        return _putenv((std::string(s) + "=").c_str());
    return _putenv(s);
#else
    if (!eq)
        return unsetenv(s);
    return setenv(std::string(s, (size_t)(eq - s)).c_str(), eq + 1, 1);
#endif
}

static bool reset_requested;

bool libretro_reset_requested(void)
{
    const bool r = reset_requested;
    reset_requested = false;
    return r;
}

void libretro_log_msg(const char *msg)
{
    log_printf(RETRO_LOG_INFO, "[dosbox-x] %s\n", msg);
}

[[noreturn]] void libretro_emu_exit(const char *why)
{
    log_printf(RETRO_LOG_ERROR, "[dosbox-x] %s", why);
    emu_done = true;
    for (;;)
        co_switch(main_thread);
}

/* ---- core options: DOSBox-X settings, set when the content starts ---- */

struct CoreOption {
    const char *key;
    const char *setting; /* "section key" for -set */
    const char *desc;    /* "Label; default|value|..." */
};

static const CoreOption core_options[] = {
    { "dosbox_x_machine", "dosbox machine",
      "Machine (restart); svga_s3|vgaonly|svga_et4000|svga_paradise|ega|cga|tandy|pcjr|hercules|pc98" },
    { "dosbox_x_memsize", "dosbox memsize", "Memory in MB (restart); 16|1|2|4|8|32|64|128|256|512" },
    { "dosbox_x_core", "cpu core", "CPU core (restart); auto|dynamic|normal|simple" },
    { "dosbox_x_cycles", "cpu cycles", "CPU cycles (restart); max|auto|3000|8000|20000|50000|100000|200000" },
    { "dosbox_x_sbtype", "sblaster sbtype", "Sound Blaster (restart); sb16|sbpro2|sb2|sb1|gb|ess1688|none" },
    { "dosbox_x_gus", "gus gus", "Gravis Ultrasound (restart); false|true" },
};

static void set_core_options(retro_environment_t cb)
{
    std::vector<retro_variable> vars;
    for (const auto &o : core_options)
        vars.push_back({ o.key, o.desc });
    vars.push_back({ nullptr, nullptr });
    cb(RETRO_ENVIRONMENT_SET_VARIABLES, vars.data());
}

static void core_option_args(std::vector<std::string> &args)
{
    for (const auto &o : core_options) {
        retro_variable var = { o.key, nullptr };
        if (!environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) || !var.value)
            continue;
        args.push_back("-set");
        args.push_back(std::string(o.setting) + "=" + var.value);
    }
}

/* ---- ZIP content ---- */

/* The file names in a ZIP's central directory */
static std::vector<std::string> zip_names(const std::string &path)
{
    std::vector<std::string> names;
    FILE *f = lrvfs_fopen_any(path.c_str(), "rb");
    if (!f)
        return names;
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    /* the end of central directory record: within the last 64 KB + 22 */
    const long tail = size < 65557 ? size : 65557;
    std::vector<unsigned char> buf((size_t)tail);
    fseek(f, size - tail, SEEK_SET);
    if (fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        fclose(f);
        return names;
    }
    auto u16 = [](const unsigned char *p) { return (unsigned)p[0] | ((unsigned)p[1] << 8); };
    auto u32 = [](const unsigned char *p) {
        return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24);
    };
    long eocd = -1;
    for (long i = tail - 22; i >= 0; i--)
        if (buf[i] == 'P' && buf[i + 1] == 'K' && buf[i + 2] == 5 && buf[i + 3] == 6) {
            eocd = i;
            break;
        }
    if (eocd < 0) {
        fclose(f);
        return names;
    }
    const unsigned count = u16(&buf[eocd + 10]);
    const unsigned long cd_size = u32(&buf[eocd + 12]), cd_offset = u32(&buf[eocd + 16]);
    std::vector<unsigned char> cd(cd_size);
    fseek(f, (long)cd_offset, SEEK_SET);
    if (fread(cd.data(), 1, cd.size(), f) == cd.size()) {
        size_t at = 0;
        for (unsigned n = 0; n < count && at + 46 <= cd.size(); n++) {
            const unsigned name_len = u16(&cd[at + 28]), extra = u16(&cd[at + 30]), comment = u16(&cd[at + 32]);
            if (at + 46 + name_len > cd.size())
                break;
            names.emplace_back((const char *)&cd[at + 46], name_len);
            at += 46 + name_len + extra + comment;
        }
    }
    fclose(f);
    return names;
}

static std::string lower(std::string s)
{
    for (auto &c : s)
        c = (char)tolower((unsigned char)c);
    return s;
}

/* The program a ZIP of a game runs: its folder (when everything is in one)
 * and the one .exe/.com/.bat there that is not a setup program, the one
 * named as the folder or the ZIP if there are more; empty when unsure */
static void zip_program(const std::string &path, std::string &folder, std::string &program)
{
    const std::vector<std::string> names = zip_names(path);
    folder.clear();
    program.clear();
    if (names.empty())
        return;
    std::string top;
    bool one_top = true;
    for (const auto &n : names) {
        const size_t slash = n.find('/');
        const std::string t = slash == std::string::npos ? std::string() : n.substr(0, slash);
        if (t.empty() || (!top.empty() && t != top)) {
            one_top = false;
            break;
        }
        top = t;
    }
    if (one_top)
        folder = top;
    std::string base = path.substr(path.find_last_of("/\\") + 1);
    base = lower(base.substr(0, base.find_first_of(" .(")));
    std::vector<std::string> found;
    for (const auto &n : names) {
        std::string rel = one_top ? n.substr(top.size() + 1) : n;
        if (rel.empty() || rel.find('/') != std::string::npos || rel.size() < 5)
            continue;
        const std::string l = lower(rel), ext = l.substr(l.size() - 4);
        if (ext != ".exe" && ext != ".com" && ext != ".bat")
            continue;
        if (l.find("setup") != std::string::npos || l.find("install") != std::string::npos ||
            l.find("config") != std::string::npos || l.find("setsound") != std::string::npos)
            continue;
        found.push_back(rel);
    }
    if (found.size() == 1) {
        program = found[0];
        return;
    }
    const std::string want = lower(one_top ? top.substr(0, top.find_first_of(" .(")) : base);
    for (const auto &rel : found) {
        const std::string l = lower(rel);
        if (l.substr(0, l.size() - 4) == want || l.substr(0, l.size() - 4) == base) {
            program = rel;
            return;
        }
    }
}

static void emu_entry(void)
{
    std::vector<std::string> args;
    args.push_back("dosbox-x");
    args.push_back("-fastlaunch");
    args.push_back("-nomenu");
    /* its own settings, not a dosbox-x.conf of the user's (nor one written) */
    args.push_back("-defaultconf");
    args.push_back("-nopromptfolder");
    args.push_back("-set");
    args.push_back("sdl output=surface");
    args.push_back("-set");
    args.push_back("sdl usescancodes=false");
    args.push_back("-set");
    args.push_back("mixer rate=48000");
    /* closing the content quits without asking */
    args.push_back("-set");
    args.push_back("dosbox quit warning=false");
    core_option_args(args);
    const std::string ext = content_path.size() > 4 ? lower(content_path.substr(content_path.size() - 4)) : "";
    if (ext == ".zip" || ext == ".7z") {
        /* mounted as C: (physfs), the game's program run if it is clear
         * which one; else at the prompt in its folder */
        std::string folder, program;
        if (ext == ".zip")
            zip_program(content_path, folder, program);
        args.push_back("-c");
        args.push_back("MOUNT C \"" + content_path + "\"");
        args.push_back("-c");
        args.push_back("C:");
        if (!folder.empty()) {
            args.push_back("-c");
            args.push_back("CD \"" + folder + "\"");
        }
        if (!program.empty()) {
            args.push_back("-c");
            args.push_back(program);
        }
        log_printf(RETRO_LOG_INFO, "[dosbox-x] %s: folder \"%s\", program \"%s\"\n", content_path.c_str(),
                   folder.c_str(), program.c_str());
    } else if (ext == ".iso" || ext == ".cue" || ext == ".chd") {
        /* a CD in D:, the prompt there (its own command line would mount
         * the image's folder as C:, no folder of the frontend's VFS) */
        args.push_back("-c");
        args.push_back("IMGMOUNT D \"" + content_path + "\" -t iso");
        args.push_back("-c");
        args.push_back("D:");
    } else if (!content_path.empty()) {
        args.push_back(content_path);
    }

    std::vector<char *> argv;
    for (auto &a : args)
        argv.push_back(&a[0]);
    argv.push_back(nullptr);

    dosbox_main((int)args.size(), argv.data());

    emu_done = true;
    log_printf(RETRO_LOG_INFO, "[dosbox-x] emulation ended\n");
    for (;;)
        co_switch(main_thread);
}

/* ---- input ---- */

static bool key_down[RETROK_LAST];

static void push_key(unsigned code, bool down)
{
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    ev.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    /* libretro's key codes are SDL 1.2's */
    ev.key.keysym.sym = (SDLKey)code;
    SDL_PushEvent(&ev);
}

/* The frontend's key events (not every key polled each frame); the
 * frontend's own key repeats are left out, DOS repeats keys itself */
static void RETRO_CALLCONV keyboard_event(bool down, unsigned keycode, uint32_t character, uint16_t key_modifiers)
{
    (void)character;
    (void)key_modifiers;
    if (keycode == 0 || keycode >= RETROK_LAST || key_down[keycode] == down)
        return;
    key_down[keycode] = down;
    push_key(keycode, down);
}

static bool mouse_buttons[3];

static void poll_mouse(void)
{
    const int dx = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
    const int dy = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y);
    if (dx || dy) {
        SDL_Event ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = SDL_MOUSEMOTION;
        ev.motion.xrel = (Sint16)dx;
        ev.motion.yrel = (Sint16)dy;
        SDL_PushEvent(&ev);
    }
    static const unsigned ids[3] = { RETRO_DEVICE_ID_MOUSE_LEFT, RETRO_DEVICE_ID_MOUSE_MIDDLE,
                                     RETRO_DEVICE_ID_MOUSE_RIGHT };
    static const Uint8 sdl_buttons[3] = { SDL_BUTTON_LEFT, SDL_BUTTON_MIDDLE, SDL_BUTTON_RIGHT };
    for (int i = 0; i < 3; i++) {
        const bool down = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, ids[i]) != 0;
        if (down != mouse_buttons[i]) {
            mouse_buttons[i] = down;
            SDL_Event ev;
            memset(&ev, 0, sizeof(ev));
            ev.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
            ev.button.button = sdl_buttons[i];
            ev.button.state = down ? SDL_PRESSED : SDL_RELEASED;
            SDL_PushEvent(&ev);
        }
    }
}

/* ---- libretro API ---- */

RETRO_API unsigned retro_api_version(void)
{
    return RETRO_API_VERSION;
}

RETRO_API void retro_set_environment(retro_environment_t cb)
{
    environ_cb = cb;
    struct retro_log_callback logging;
    if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging))
        log_cb = logging.log;
    bool no_game = true;
    cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);
    set_core_options(cb);
    lrvfs_init((void *)cb);
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t) { }
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

RETRO_API void retro_get_system_info(struct retro_system_info *info)
{
    memset(info, 0, sizeof(*info));
    info->library_name = "DOSBox-X";
    info->library_version = "2026.12.01";
    info->valid_extensions = "exe|com|bat|conf|img|ima|vhd|iso|cue|chd|zip|7z";
    info->need_fullpath = true;
    info->block_extract = true;
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info *info)
{
    memset(info, 0, sizeof(*info));
    info->geometry.base_width = frame_w;
    info->geometry.base_height = frame_h;
    info->geometry.max_width = 1920;
    info->geometry.max_height = 1200;
    info->geometry.aspect_ratio = 4.0f / 3.0f;
    info->timing.fps = CORE_FPS;
    info->timing.sample_rate = CORE_RATE;
}

RETRO_API void retro_init(void)
{
    const char *dir = nullptr;
    if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) && dir)
        system_dir = dir;
    if (environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &dir) && dir)
        save_dir = dir;
}

RETRO_API void retro_deinit(void)
{
}

RETRO_API void retro_set_controller_port_device(unsigned, unsigned) { }

RETRO_API void retro_reset(void)
{
    /* the guest reboots (as DOSBox-X's own Reboot), on the emulation
     * thread at its next frame */
    reset_requested = true;
}

RETRO_API bool retro_load_game(const struct retro_game_info *game)
{
    static retro_keyboard_callback kb = { keyboard_event };
    environ_cb(RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK, &kb);
    enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
    if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt))
        return false;

    content_path = (game && game->path) ? game->path : "";

    main_thread = co_active();
    emu_thread = co_create(8 * 1024 * 1024, emu_entry);
    if (!emu_thread)
        return false;
    frame.assign((size_t)frame_w * frame_h, 0);
    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const struct retro_game_info *, size_t)
{
    return false;
}

RETRO_API void retro_unload_game(void)
{
    /* DOSBox-X quits as when its window is closed (SDL_QUIT), and runs
     * its shutdown on the emulation thread until dosbox_main returns */
    if (emu_thread && !emu_done) {
        SDL_Event ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = SDL_QUIT;
        SDL_PushEvent(&ev);
        for (int i = 0; i < 600 && !emu_done; i++)
            co_switch(emu_thread);
        if (!emu_done)
            log_printf(RETRO_LOG_WARN, "[dosbox-x] did not shut down\n");
    }
    if (emu_thread && emu_done) {
        co_delete(emu_thread);
        emu_thread = nullptr;
    }
}

RETRO_API unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

RETRO_API void retro_run(void)
{
    input_poll_cb();
    poll_mouse();

    if (!emu_done)
        co_switch(emu_thread);
    if (emu_done) {
        environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
        return;
    }

    static unsigned last_w, last_h;
    if (frame_w != last_w || frame_h != last_h) {
        last_w = frame_w;
        last_h = frame_h;
        struct retro_game_geometry geom = { frame_w, frame_h, 1920, 1200, 4.0f / 3.0f };
        environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geom);
    }
    if (frame_new || frame.empty()) {
        frame_new = false;
        video_cb(frame.data(), frame_w, frame_h, frame_w * 4);
    } else {
        video_cb(nullptr, frame_w, frame_h, frame_w * 4);
    }

    static double samples_frac;
    samples_frac += CORE_RATE / CORE_FPS;
    unsigned n = (unsigned)samples_frac;
    samples_frac -= n;
    static int16_t audio[2 * 4096];
    if (n > 4096)
        n = 4096;
    MIXER_LibretroPull(audio, n);
    audio_batch_cb(audio, n);
}

RETRO_API size_t retro_serialize_size(void) { return 0; }
RETRO_API bool retro_serialize(void *, size_t) { return false; }
RETRO_API bool retro_unserialize(const void *, size_t) { return false; }
RETRO_API void retro_cheat_reset(void) { }
RETRO_API void retro_cheat_set(unsigned, bool, const char *) { }
RETRO_API void *retro_get_memory_data(unsigned) { return nullptr; }
RETRO_API size_t retro_get_memory_size(unsigned) { return 0; }
