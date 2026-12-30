#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* User settings of the Switch port, read from sdmc:/switch/wd2/settings.ini
 * (template with explanations: switch/settings.ini). */
typedef enum { WD2_QUALITY_LOW, WD2_QUALITY_MEDIUM, WD2_QUALITY_HIGH } Wd2Quality;
typedef enum { WD2_UPSCALE_NEAREST, WD2_UPSCALE_LINEAR, WD2_UPSCALE_SHARP } Wd2Upscale;

typedef struct Wd2Resolution { uint16_t width, height; } Wd2Resolution;

typedef struct Wd2Settings {
    Wd2Resolution handheld, docked; /* rendering resolution */
    uint8_t fps_limit;              /* 30, 60 or 0 = none */
    bool vsync;
    Wd2Upscale upscale;             /* rendering resolution to screen */
    Wd2Quality textures, shadows;
    uint8_t anisotropy;             /* 1, 2, 4, 8 or 16 */
} Wd2Settings;

void wd2_settings_defaults(Wd2Settings* s);
/* Reads path over the current values. A bad line is reported to log (may be
 * NULL) and keeps the previous value. Returns the number of bad lines, or -1 if
 * the file cannot be opened. */
int wd2_settings_load(Wd2Settings* s, const char* path, FILE* log);
Wd2Resolution wd2_settings_resolution(const Wd2Settings* s, bool docked);
void wd2_settings_print(const Wd2Settings* s, FILE* out);
