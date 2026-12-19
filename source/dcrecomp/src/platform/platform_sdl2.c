/**
 * SDL2 Platform Layer
 *
 * Provides window creation, input handling, and audio output using SDL2.
 * This is the bridge between the Dreamcast HAL and the host PC.
 */

#include "recompiler/sh4_cpu.h"
#include "hal/dc_hardware.h"
#include "hal/pvr2.h"
#include <stdio.h>
#include <stdbool.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/* Forward declarations - will use SDL2 when available */
/* For initial build, we use stub implementations */

#ifndef HAS_SDL2

/* Stub platform layer for initial build without SDL2 */

typedef struct {
    int width;
    int height;
    bool fullscreen;
    bool running;
    uint64_t frame_count;
} PlatformState;

static PlatformState g_platform = {0};

/* Settings without SDL: the environment only (DCRECOMP_<KEY>). */
#include <stdlib.h>
const char *platform_setting(const char *key) {
    char env[64] = "DCRECOMP_";
    for (size_t i = 0; key[i] && i < 40; i++) {
        char c = key[i];
        env[9 + i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
        env[10 + i] = 0;
    }
    return getenv(env);
}
int platform_setting_int(const char *key, int def) {
    const char *v = platform_setting(key);
    return v && *v ? atoi(v) : def;
}

int platform_init(int width, int height, const char *title) {
    g_platform.width = width;
    g_platform.height = height;
    g_platform.fullscreen = false;
    g_platform.running = true;
    g_platform.frame_count = 0;

    printf("[PLATFORM] Initialized %dx%d window: %s\n", width, height, title);
    printf("[PLATFORM] (SDL2 not linked - running in headless mode)\n");
    return 0;
}

void platform_shutdown(void) {
    printf("[PLATFORM] Shutdown after %llu frames\n",
           (unsigned long long)g_platform.frame_count);
}

void platform_quit_now(void) { fflush(NULL); _exit(0); }
int platform_virtual_pad(uint16_t held, uint8_t lt, uint8_t rt, int8_t jx, int8_t jy) { (void)held; (void)lt; (void)rt; (void)jx; (void)jy; return 0; }

bool platform_poll_events(DCHardware *hw) {
    (void)hw;
    g_platform.frame_count++;

    /* In headless mode, run for a limited number of frames for testing */
    if (g_platform.frame_count >= 300) {
        printf("[PLATFORM] Headless frame limit reached\n");
        g_platform.running = false;
    }

    return g_platform.running;
}

void platform_swap_buffers(void) {
    /* No-op in headless mode */
}

void platform_set_title(const char *title) {
    printf("[PLATFORM] Title: %s\n", title);
}

uint64_t platform_get_ticks_us(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (uint64_t)((now.QuadPart * 1000000) / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
#endif
}

uint64_t platform_get_ticks_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

void platform_sleep_ms(uint32_t ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
#endif
}

void platform_audio_queue(const int16_t *stereo, int frames) { (void)stereo; (void)frames; }
int platform_audio_queued_ms(void) { return 0; }

#else /* HAS_SDL2 */

#include <SDL.h>
#include <SDL_opengl.h>
#include <string.h>
#include <stdlib.h>
#include "hal/pvr2.h"
#include "platform/platform.h"

static SDL_Window *g_window = NULL;
static SDL_GLContext g_gl_context = NULL;
static bool g_running = true;

/* Settings: DCRECOMP_<KEY> in the environment wins, then `key = value` lines
 * in settings.ini in the working folder (DCRECOMP_CONFIG names another file).
 * Lines starting with # or ; are comments. */
const char *platform_setting(const char *key) {
    static char env[64];
    snprintf(env, sizeof env, "DCRECOMP_");
    for (size_t i = 0; key[i] && i < 40; i++) {
        char c = key[i];
        env[9 + i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
        env[10 + i] = 0;
    }
    const char *e = getenv(env);
    if (e) return e;
    static char lines[64][128];
    static int n = -1;
    if (n < 0) {
        n = 0;
        const char *path = getenv("DCRECOMP_CONFIG");
        FILE *f = fopen(path ? path : "settings.ini", "r");
        if (f) {
            while (n < 64 && fgets(lines[n], sizeof lines[n], f)) {
                char *s = lines[n];
                while (*s == ' ' || *s == '\t') s++;
                if (*s == '#' || *s == ';' || *s == '\n' || !*s) continue;
                n++;
            }
            fclose(f);
        }
    }
    static char val[128];
    size_t kl = strlen(key);
    for (int i = 0; i < n; i++) {
        const char *s = lines[i];
        while (*s == ' ' || *s == '\t') s++;
        if (strncmp(s, key, kl) != 0) continue;
        s += kl;
        while (*s == ' ' || *s == '\t') s++;
        if (*s != '=') continue;
        s++;
        while (*s == ' ' || *s == '\t') s++;
        snprintf(val, sizeof val, "%s", s);
        size_t l = strlen(val);
        while (l && (val[l - 1] == '\n' || val[l - 1] == '\r' || val[l - 1] == ' ')) val[--l] = 0;
        return val;
    }
    return NULL;
}

int platform_setting_int(const char *key, int def) {
    const char *v = platform_setting(key);
    return v && *v ? atoi(v) : def;
}

static void toggle_fullscreen(void) {
    Uint32 f = SDL_GetWindowFlags(g_window);
    SDL_SetWindowFullscreen(g_window, (f & SDL_WINDOW_FULLSCREEN_DESKTOP) ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
}

int platform_init(int width, int height, const char *title) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) < 0) {
        fprintf(stderr, "[PLATFORM] SDL2 init failed: %s\n", SDL_GetError());
        return -1;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    /* Window: 2x the picture by default (or window_scale), 16:9 when
     * widescreen is on; fullscreen = 1 starts on the whole desktop. */
    {
        int ws = platform_setting_int("window_scale", 2);
        if (ws < 1) ws = 1;
        if (platform_setting_int("widescreen", 0)) width = height * 16 / 9;
        SDL_DisplayMode dm;
        if (SDL_GetDesktopDisplayMode(0, &dm) == 0)
            while (ws > 1 && (width * ws > dm.w - 80 || height * ws > dm.h - 80)) ws--;
        width *= ws; height *= ws;
    }
    g_window = SDL_CreateWindow(title,
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width, height,
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
        (platform_setting_int("fullscreen", 0) ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));

    if (!g_window) {
        fprintf(stderr, "[PLATFORM] Window creation failed: %s\n", SDL_GetError());
        return -1;
    }

    g_gl_context = SDL_GL_CreateContext(g_window);
    if (!g_gl_context) {
        fprintf(stderr, "[PLATFORM] GL context failed: %s\n", SDL_GetError());
        return -1;
    }

    /* VSync on by default: without it the moving lake surface tore, which
     * players saw as the water flickering. Measured, it does not slow the
     * game (the guest's VBlank still paces it). vsync = 0 (or
     * DCRECOMP_VSYNC=0) turns it off. */
    SDL_GL_SetSwapInterval(platform_setting_int("vsync", 1) ? 1 : 0);

    printf("[PLATFORM] SDL2 initialized: %dx%d\n", width, height);
    return 0;
}

void platform_shutdown(void) {
    if (g_gl_context) SDL_GL_DeleteContext(g_gl_context);
    if (g_window) SDL_DestroyWindow(g_window);
    SDL_Quit();
    printf("[PLATFORM] SDL2 shutdown\n");
}

/* ---- Input ---------------------------------------------------------------
 *
 * Controller 1 is fed from the keyboard and from the first SDL game
 * controller, whichever moves. Keyboard:
 *   arrows = d-pad, I/J/K/L = analog stick, Z/X/A/S = A/B/X/Y,
 *   Enter = Start, Q/W = L/R triggers.
 * Gamepad (Xbox layout): A/B/X/Y as labelled, Start (Menu) = Start,
 *   d-pad, left stick = analog stick, LT/RT = L/R triggers. */
static SDL_GameController *g_pad;
static int g_kb_x, g_kb_y;   /* keyboard stick: -1, 0, 1 */

/* Keyboard layout. Each action takes a comma-separated list of SDL key names
 * from settings.ini (key_a = Return, Z) or DCRECOMP_KEY_A; these are the
 * defaults. Enter confirms (A) and Space/Esc is Start: the game confirms its
 * menus with A, and Enter as Start alone did nothing there; Enter as A and
 * Start together paused the game while casting. */
enum { KA_A, KA_B, KA_X, KA_Y, KA_START, KA_UP, KA_DOWN, KA_LEFT, KA_RIGHT,
       KA_LTRIG, KA_RTRIG, KA_SUP, KA_SDOWN, KA_SLEFT, KA_SRIGHT, KA_COUNT };
static const struct { const char *name, *def; uint32_t bit; } k_actions[KA_COUNT] = {
    { "key_a", "Return,Keypad Enter,Z", CONT_A }, { "key_b", "Backspace,X", CONT_B },
    { "key_x", "A", CONT_X }, { "key_y", "S", CONT_Y },
    { "key_start", "Space,Escape", CONT_START },
    { "key_up", "Up", CONT_DPAD_UP }, { "key_down", "Down", CONT_DPAD_DOWN },
    { "key_left", "Left", CONT_DPAD_LEFT }, { "key_right", "Right", CONT_DPAD_RIGHT },
    { "key_l", "Q", 0 }, { "key_r", "W", 0 },
    { "key_stick_up", "I", 0 }, { "key_stick_down", "K", 0 },
    { "key_stick_left", "J", 0 }, { "key_stick_right", "L", 0 },
};
static struct { SDL_Keycode key; int action; } g_keymap[96];
static int g_keymap_n = -1;
static int g_kb_held[KA_COUNT];

static void keymap_load(void) {
    g_keymap_n = 0;
    for (int a = 0; a < KA_COUNT; a++) {
        const char *v = platform_setting(k_actions[a].name);
        char list[256];
        snprintf(list, sizeof list, "%s", v && *v ? v : k_actions[a].def);
        for (char *tok = strtok(list, ","); tok; tok = strtok(NULL, ",")) {
            while (*tok == ' ') tok++;
            size_t l = strlen(tok); while (l && tok[l - 1] == ' ') tok[--l] = 0;
            if (!*tok) continue;
            SDL_Keycode k = SDL_GetKeyFromName(tok);
            if (k == SDLK_UNKNOWN) { printf("[INPUT] settings: unknown key name '%s' for %s\n", tok, k_actions[a].name); continue; }
            if (g_keymap_n < (int)(sizeof g_keymap / sizeof g_keymap[0])) {
                g_keymap[g_keymap_n].key = k; g_keymap[g_keymap_n].action = a; g_keymap_n++;
            }
        }
    }
}

static void pad_open_first(void) {
    if (g_pad) return;
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_IsGameController(i) && (g_pad = SDL_GameControllerOpen(i)) != NULL) {
            printf("[INPUT] gamepad: %s\n", SDL_GameControllerName(g_pad));
            return;
        }
    }
}

static void set_bit(MapleController *c, uint32_t bit, bool down) {
    if (down) c->buttons &= ~bit; else c->buttons |= bit;   /* active low */
}

static int8_t axis8(Sint16 v) {
    int s = v / 256;
    if (s > -24 && s < 24) s = 0;          /* dead zone */
    if (s > 127) s = 127; if (s < -128) s = -128;
    return (int8_t)s;
}

/* DCRECOMP_VIRTUAL_PAD=1 (test aid): the input script presses through an SDL
 * virtual gamepad, so the SDL gamepad path below is exercised as with a
 * real pad (button, stick and analog trigger events). */
static SDL_Joystick *g_vpad;
int platform_virtual_pad(uint16_t held, uint8_t lt, uint8_t rt, int8_t jx, int8_t jy) {
    static int state = -1;
    if (state < 0) {
        const char *e = getenv("DCRECOMP_VIRTUAL_PAD");
        state = e && *e == '1';
        if (state) {
            SDL_VirtualJoystickDesc d;
            SDL_zero(d);
            d.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
            d.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
            d.naxes = SDL_CONTROLLER_AXIS_MAX;
            d.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
            d.name = "dcrecomp virtual pad";
            int idx = SDL_JoystickAttachVirtualEx(&d);
            g_vpad = idx >= 0 ? SDL_JoystickOpen(idx) : NULL;
            printf("[INPUT] virtual pad: %s\n", g_vpad ? "attached" : SDL_GetError());
        }
    }
    if (!g_vpad) return 0;
    static const struct { uint16_t bit; int b; } m[] = {
        { CONT_A, SDL_CONTROLLER_BUTTON_A }, { CONT_B, SDL_CONTROLLER_BUTTON_B },
        { CONT_X, SDL_CONTROLLER_BUTTON_X }, { CONT_Y, SDL_CONTROLLER_BUTTON_Y },
        { CONT_START, SDL_CONTROLLER_BUTTON_START },
        { CONT_DPAD_UP, SDL_CONTROLLER_BUTTON_DPAD_UP }, { CONT_DPAD_DOWN, SDL_CONTROLLER_BUTTON_DPAD_DOWN },
        { CONT_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_LEFT }, { CONT_DPAD_RIGHT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT },
    };
    for (unsigned i = 0; i < sizeof m / sizeof m[0]; i++)
        SDL_JoystickSetVirtualButton(g_vpad, m[i].b, (held & m[i].bit) ? 1 : 0);
    SDL_JoystickSetVirtualAxis(g_vpad, SDL_CONTROLLER_AXIS_LEFTX, (Sint16)(jx * 258));
    SDL_JoystickSetVirtualAxis(g_vpad, SDL_CONTROLLER_AXIS_LEFTY, (Sint16)(jy * 258));
    SDL_JoystickSetVirtualAxis(g_vpad, SDL_CONTROLLER_AXIS_TRIGGERLEFT, (Sint16)(lt * 257 - 32768));   /* full-range axis, as SDL maps a virtual pad's triggers */
    SDL_JoystickSetVirtualAxis(g_vpad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, (Sint16)(rt * 257 - 32768));
    return 1;
}

static SDL_AudioDeviceID g_audio_dev;

void platform_quit_now(void) {
    printf("[PLATFORM] window closed: quitting\n");
    if (g_audio_dev) { SDL_PauseAudioDevice(g_audio_dev, 1); SDL_ClearQueuedAudio(g_audio_dev); }
    fflush(NULL);
#ifdef _WIN32
    /* Not exit(): other threads (the sound callback, the watchdog, fibers of
     * the save library) could hold locks that atexit handlers then wait on. */
    TerminateProcess(GetCurrentProcess(), 0);
#endif
    _exit(0);
}

bool platform_poll_events(DCHardware *hw) {
    SDL_Event event;
    pad_open_first();
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
        case SDL_QUIT:
            /* The window's close button or Alt+F4. Nothing ever looked at
             * g_running, so the game played on and only Task Manager could
             * end it. Quit right here: this runs on the game thread between
             * frames, so no save to the memory card file is half written
             * (each one is written and closed at once). */
            g_running = false;
            platform_quit_now();
            break;

        case SDL_CONTROLLERDEVICEADDED:
            pad_open_first();
            break;
        case SDL_CONTROLLERDEVICEREMOVED:
            if (g_pad && !SDL_GameControllerGetAttached(g_pad)) {
                SDL_GameControllerClose(g_pad);
                g_pad = NULL;
                /* Unplugged mid-press: let go of what it held, or a held
                 * trigger keeps reeling and a button stays down. */
                { MapleController *c = dc_maple_get_controller(hw, 0);
                  if (c) { c->buttons |= CONT_A | CONT_B | CONT_X | CONT_Y | CONT_START |
                                         CONT_DPAD_UP | CONT_DPAD_DOWN | CONT_DPAD_LEFT | CONT_DPAD_RIGHT;
                           c->joyx = 0; c->joyy = 0; c->ltrig = 0; c->rtrig = 0; } }
                pad_open_first();
            }
            break;

        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP: {
            MapleController *ctrl = dc_maple_get_controller(hw, 0);
            if (!ctrl) break;
            bool down = event.type == SDL_CONTROLLERBUTTONDOWN;
            switch (event.cbutton.button) {
            case SDL_CONTROLLER_BUTTON_A:          set_bit(ctrl, CONT_A, down); break;
            case SDL_CONTROLLER_BUTTON_B:          set_bit(ctrl, CONT_B, down); break;
            case SDL_CONTROLLER_BUTTON_X:          set_bit(ctrl, CONT_X, down); break;
            case SDL_CONTROLLER_BUTTON_Y:          set_bit(ctrl, CONT_Y, down); break;
            case SDL_CONTROLLER_BUTTON_START:      set_bit(ctrl, CONT_START, down); break;
            case SDL_CONTROLLER_BUTTON_DPAD_UP:    set_bit(ctrl, CONT_DPAD_UP, down); break;
            case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  set_bit(ctrl, CONT_DPAD_DOWN, down); break;
            case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  set_bit(ctrl, CONT_DPAD_LEFT, down); break;
            case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: set_bit(ctrl, CONT_DPAD_RIGHT, down); break;
            default: break;
            }
            if (g_vpad) printf("[INPUT] pad button %d %s -> buttons %04X\n", event.cbutton.button, down ? "down" : "up", ctrl->buttons);
            break;
        }

        case SDL_CONTROLLERAXISMOTION: {
            MapleController *ctrl = dc_maple_get_controller(hw, 0);
            if (!ctrl) break;
            Sint16 v = event.caxis.value;
            switch (event.caxis.axis) {
            case SDL_CONTROLLER_AXIS_LEFTX: ctrl->joyx = axis8(v); break;
            case SDL_CONTROLLER_AXIS_LEFTY: ctrl->joyy = axis8(v); break;
            case SDL_CONTROLLER_AXIS_TRIGGERLEFT:  ctrl->ltrig = (uint8_t)(v < 0 ? 0 : v >> 7); break;
            case SDL_CONTROLLER_AXIS_TRIGGERRIGHT: ctrl->rtrig = (uint8_t)(v < 0 ? 0 : v >> 7); break;
            default: break;
            }
            if (g_vpad) printf("[INPUT] pad axis %d = %d -> joy %d,%d trig %u,%u\n", event.caxis.axis, v, ctrl->joyx, ctrl->joyy, ctrl->ltrig, ctrl->rtrig);
            break;
        }

        case SDL_KEYDOWN:
        case SDL_KEYUP: {
            MapleController *ctrl = dc_maple_get_controller(hw, 0);
            if (!ctrl) break;
            bool pressed = (event.type == SDL_KEYDOWN);
            uint32_t bit = 0;

            /* F11 or Alt+Enter: fullscreen on/off */
            if (pressed && !event.key.repeat &&
                (event.key.keysym.sym == SDLK_F11 ||
                 (event.key.keysym.sym == SDLK_RETURN && (event.key.keysym.mod & KMOD_ALT)))) {
                toggle_fullscreen();
                break;
            }
            if (g_keymap_n < 0) keymap_load();
            if (event.key.repeat) break;
            for (int m = 0; m < g_keymap_n; m++) {
                if (g_keymap[m].key != event.key.keysym.sym) continue;
                int a = g_keymap[m].action;
                g_kb_held[a] += pressed ? 1 : -1;
                if (g_kb_held[a] < 0) g_kb_held[a] = 0;
                int on = g_kb_held[a] > 0;
                /* The confirm key is also Start on the title and attract
                 * screens (they say PRESS START BUTTON and take nothing else),
                 * and only there: in play Start would pause. */
                if (a == KA_A) {
                    static int enter_start;
                    if (on && !enter_start && !g_kb_held[KA_START] && pvr2_start_prompt_shown()) {
                        enter_start = 1; ctrl->buttons &= ~CONT_START;
                    } else if (!on && enter_start) {
                        enter_start = 0; if (!g_kb_held[KA_START]) ctrl->buttons |= CONT_START;
                    }
                }
                if (k_actions[a].bit) {
                    /* Buttons are active LOW on Dreamcast */
                    if (on) ctrl->buttons &= ~k_actions[a].bit; else ctrl->buttons |= k_actions[a].bit;
                } else if (a == KA_LTRIG) ctrl->ltrig = on ? 255 : 0;
                else if (a == KA_RTRIG) ctrl->rtrig = on ? 255 : 0;
                else {
                    g_kb_y = g_kb_held[KA_SUP] ? -1 : g_kb_held[KA_SDOWN] ? 1 : 0;
                    g_kb_x = g_kb_held[KA_SLEFT] ? -1 : g_kb_held[KA_SRIGHT] ? 1 : 0;
                    ctrl->joyy = (int8_t)(g_kb_y * 127); ctrl->joyx = (int8_t)(g_kb_x * 127);
                }
            }

            if (bit) {
                /* Buttons are active LOW on Dreamcast */
                if (pressed) ctrl->buttons &= ~bit;
                else ctrl->buttons |= bit;
            }
            break;
        }
        }
    }
    return g_running;
}

void platform_swap_buffers(void) {
    int dw = 0, dh = 0;
    SDL_GL_GetDrawableSize(g_window, &dw, &dh);
    pvr2_render_to_window(dw, dh);
    SDL_GL_SwapWindow(g_window);
}

void platform_set_title(const char *title) {
    if (g_window) SDL_SetWindowTitle(g_window, title);
}

uint64_t platform_get_ticks_ms(void) {
    return SDL_GetTicks64();
}

uint64_t platform_get_ticks_us(void) {
    static Uint64 freq;
    if (!freq) freq = SDL_GetPerformanceFrequency();
    return (uint64_t)((SDL_GetPerformanceCounter() * 1000000) / freq);
}

void platform_sleep_ms(uint32_t ms) {
    SDL_Delay(ms);
}

/* ---- Audio: the AICA mix, pushed from the emulation thread ---------------- */

static int g_audio_state;   /* 0 untried, 1 open, -1 failed or off */

static int audio_open(void) {
    if (g_audio_state) return g_audio_state > 0;
    g_audio_state = -1;
    if (getenv("DCRECOMP_NO_AUDIO")) return 0;
    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO) < 0)
        return 0;
    SDL_AudioSpec want = {0}, have;
    want.freq = 44100; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 1024;
    g_audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!g_audio_dev) { printf("[AUDIO] no output device: %s\n", SDL_GetError()); return 0; }
    SDL_PauseAudioDevice(g_audio_dev, 0);
    printf("[AUDIO] output open: %d Hz, %d channels\n", have.freq, have.channels);
    g_audio_state = 1;
    return 1;
}

void platform_audio_queue(const int16_t *stereo, int frames) {
    if (!audio_open() || frames <= 0) return;
    SDL_QueueAudio(g_audio_dev, stereo, (Uint32)frames * 4u);
}

int platform_audio_queued_ms(void) {
    if (g_audio_state <= 0) return 0;
    return (int)(SDL_GetQueuedAudioSize(g_audio_dev) / 4u * 1000u / 44100u);
}

#endif /* HAS_SDL2 */
