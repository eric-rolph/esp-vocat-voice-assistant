// A live kitten face for a round 360 x 360 screen. See face.c.
#pragma once
#include <stdint.h>
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef FACE_SCALE
#define FACE_SCALE 1
#endif
#define FACE_W (360 * FACE_SCALE)
#define FACE_H (360 * FACE_SCALE)
#define FACE_COATS 6
#define FACE_COSTUME_COLORS 14  // 0=auto, 1..12=spectrum colors, 13=rainbow
#define FACE_THREADS 2  // how many threads may draw at the same time
#ifndef FACE_SWAP_BYTES
#define FACE_SWAP_BYTES 0  // 1 for screens that want the high byte first
#endif
#ifdef ESP_PLATFORM
#define FACE_FAR EXT_RAM_BSS_ATTR  // the largest tables go to PSRAM
#define FACE_HOT IRAM_ATTR         // the drawing loop runs from internal memory, which is much faster
#else
#define FACE_FAR
#define FACE_HOT
#endif

enum {
    FACE_NEUTRAL, FACE_HAPPY, FACE_GIGGLING, FACE_LOVING, FACE_SHY, FACE_EXCITED, FACE_PROUD, FACE_SMUG,
    FACE_WINKING, FACE_SILLY, FACE_YUMMY, FACE_SURPRISED, FACE_CURIOUS, FACE_THINKING, FACE_CONFUSED, FACE_DIZZY,
    FACE_SLEEPY, FACE_ASLEEP, FACE_SAD, FACE_CRYING, FACE_WORRIED, FACE_GRUMPY, FACE_LISTENING, FACE_YAWNING,
    FACE_EXPRESSIONS
};

void face_init(uint32_t seed);
void face_expression(int expression);
int face_current(void);
void face_coat(int coat);
void face_costume(int costume);  // 0: casual, 1: hero suit matching the active coat
int face_get_costume(void);
void face_costume_color(int color);  // 0=auto, 1..12=spectrum, 13=rainbow
int face_get_costume_color(void);
void face_talk(float level, float shape);  // 0 to 1: loudness of its voice, and round (0) to wide (1)
void face_hear(float level);               // 0 to 1: loudness of the person talking
void face_look(float x, float y, int on);  // -1 to 1: something to follow with its eyes
void face_pet(float amount);
void face_poke(void);
void face_timer(float progress, int urgent);  // 0 hides ring; (0..1] shows countdown arc; urgent pulses
void face_status(int connecting);  // 1 shows rotating cyan connecting radar arc; 0 hides
void face_toast(uint32_t rgb, float progress, float duration_sec, int rainbow);
void face_ambient(int mode);  // 0=normal, 1=breathing, 2=nightlight
int face_get_ambient(void);
#define FACE_MAX_DICE 20
void face_badge(const char *text, uint32_t accent_rgb, float duration_sec);
void face_badge_icon(const char *text, int icon, uint32_t accent_rgb, float duration_sec);  // icon: 0=coat, 1=sun, 2=moon, 3=cloud, 4=drop, 5=leaf, 6=wind, 7=cal, 8=temp, 9=bolt, 10=none
void face_clock(int hour24, int minute, int show);
void face_clock_mode(int mode);  // 0=on_demand (default), 1=always, 2=bedside
int face_get_clock_mode(void);
void face_timer_detail(float progress, uint32_t remaining_sec, int urgent);
void face_clock_peek(float duration_sec);
// flags: bit0=two_dice, bit1=is_coin, bit2=is_percentile, bit3=crit_high, bit4=crit_low
void face_roll_dice(int sides, int result, int secondary, int count, int flags, uint32_t seed);
void face_roll_dice_many(int sides, const int *values, const uint8_t *kept, int n_shown, int total_count, int flags, uint32_t seed);
int face_dice_turbo(void);  // 1 during high-FPS 3D tumble phase, 0 otherwise
uint64_t face_turbo_dirty_bands(void);  // 45-bit bitmask of dirty 8-row bands during turbo 3D tumble

// Fun Buddy & Utility overlays (100% Flash + PSRAM, +0 B IRAM, +0 B internal SRAM).
void face_boop(void);                                       // playful nose boop sneeze reaction
void face_laser(float x, float y, int active);              // red laser dot (0..360 logical coords) + eye lock
void face_laser_auto(float duration_sec);                   // autonomous zig-zagging laser chase + pounce
void face_treat(int kind);                                  // 0=fish, 1=cookie, 2=berry arcing into chomp
void face_accessory(int mode);                              // 0=none, 1=sunglasses, 2=reading_glasses, 3=party_hat
int face_get_accessory(void);
void face_weather_fx(int kind, float duration_sec);         // 0=none, 1=sunbeams, 2=rain, 3=snow, 4=disco
void face_simon(int active, int lit_quad, int flash_mode);  // Bezel Simon Says (lit_quad: -1, 0..3; flash: 0=norm, 1=win, 2=fail)

void face_step(float seconds);  // move on
void face_prepare(void);        // work out the shapes of this moment
void face_rows(int y0, int y1, uint16_t *rgb565);  // draw rows y0 to y1 - 1
void face_rows_on(int thread, int y0, int y1, uint16_t *rgb565);  // the same, from several threads
float face_mouth(void);  // how far its mouth is open now, in pixels
int face_shapes(void);
int face_points(void);

#ifdef __cplusplus
}
#endif
