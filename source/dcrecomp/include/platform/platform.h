/**
 * Platform Abstraction
 *
 * Provides a common interface for windowing, input, and timing
 * across different backends (SDL2, Win32, etc.)
 */

#ifndef PLATFORM_H
#define PLATFORM_H

#include <stdint.h>
#include <stdbool.h>
#include "hal/dc_hardware.h"

/* Initialize the platform (create window, init audio, etc.) */
int platform_init(int width, int height, const char *title);

/* Shutdown and cleanup */
void platform_shutdown(void);
/* Close button / Alt+F4: stop sound, flush logs and end the process now. */
void platform_quit_now(void);
/* Test aid (DCRECOMP_VIRTUAL_PAD=1): drive an SDL virtual gamepad; returns 0 when off. */
int platform_virtual_pad(uint16_t held, uint8_t lt, uint8_t rt, int8_t jx, int8_t jy);

/* Poll input events, returns false if quit requested */
bool platform_poll_events(DCHardware *hw);

/* A setting: DCRECOMP_<KEY> from the environment, else `key = value` in
 * settings.ini (DCRECOMP_CONFIG names another file). NULL if unset. */
const char *platform_setting(const char *key);
int platform_setting_int(const char *key, int def);

/* Swap framebuffer (present frame) */
void platform_swap_buffers(void);

/* Set window title */
void platform_set_title(const char *title);

/* Get current time in milliseconds */
uint64_t platform_get_ticks_ms(void);

/* Microseconds since start. The millisecond clock above is GetTickCount64 on
 * Windows, which moves in 15.6ms steps - too coarse for anything that has to
 * happen more than sixty times a second, such as the AICA's sample-rate
 * timers. Monotonic, but not related to the millisecond clock's origin. */
uint64_t platform_get_ticks_us(void);

/* Sleep for specified milliseconds */
void platform_sleep_ms(uint32_t ms);
/* Audio: 44.1 kHz interleaved stereo S16. queued_ms says how much is waiting. */
void platform_audio_queue(const int16_t *stereo, int frames);
int platform_audio_queued_ms(void);

#endif /* PLATFORM_H */
