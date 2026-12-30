#include "wd2_settings.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static const char* const k_quality[] = { "low", "medium", "high", NULL };
static const char* const k_upscale[] = { "nearest", "linear", "sharp", NULL };
static const char* const k_bool[] = { "off", "on", NULL };

void wd2_settings_defaults(Wd2Settings* s) {
    *s = (Wd2Settings){
        .handheld = { 1280, 720 }, .docked = { 1920, 1080 },
        .fps_limit = 30, .vsync = true, .upscale = WD2_UPSCALE_LINEAR,
        .textures = WD2_QUALITY_MEDIUM, .shadows = WD2_QUALITY_MEDIUM, .anisotropy = 4,
    };
}

static char* trim(char* p) {
    while (isspace((unsigned char)*p)) p++;
    size_t n = strlen(p);
    while (n && isspace((unsigned char)p[n - 1])) p[--n] = 0;
    return p;
}

static bool choice(const char* v, const char* const* names, int* out) {
    for (int i = 0; names[i]; i++)
        if (!strcmp(v, names[i])) { *out = i; return true; }
    return false;
}

static bool number(const char* v, char stop, const char** end, long* out) {
    if (!isdigit((unsigned char)*v)) return false;
    char* e;
    *out = strtol(v, &e, 10);
    if (*e != stop) return false;
    if (end) *end = e + 1;
    return true;
}

static bool resolution(const char* v, Wd2Resolution* out) {
    long w, h;
    const char* rest;
    if (!number(v, 'x', &rest, &w) || !number(rest, 0, NULL, &h)) return false;
    if (w < 640 || w > 1920 || h < 360 || h > 1080 || (w | h) & 1) return false;
    *out = (Wd2Resolution){ (uint16_t)w, (uint16_t)h };
    return true;
}

static bool set(Wd2Settings* s, const char* section, const char* key, const char* v) {
    int i;
    long n;
    if (!strcmp(section, "display")) {
        if (!strcmp(key, "resolution_handheld")) return resolution(v, &s->handheld);
        if (!strcmp(key, "resolution_docked")) return resolution(v, &s->docked);
        if (!strcmp(key, "fps_limit")) {
            if (!number(v, 0, NULL, &n) || (n != 0 && n != 30 && n != 60)) return false;
            s->fps_limit = (uint8_t)n;
            return true;
        }
        if (!strcmp(key, "vsync")) { if (!choice(v, k_bool, &i)) return false; s->vsync = i; return true; }
        if (!strcmp(key, "upscale")) { if (!choice(v, k_upscale, &i)) return false; s->upscale = (Wd2Upscale)i; return true; }
    } else if (!strcmp(section, "graphics")) {
        if (!strcmp(key, "textures")) { if (!choice(v, k_quality, &i)) return false; s->textures = (Wd2Quality)i; return true; }
        if (!strcmp(key, "shadows")) { if (!choice(v, k_quality, &i)) return false; s->shadows = (Wd2Quality)i; return true; }
        if (!strcmp(key, "anisotropy")) {
            if (!number(v, 0, NULL, &n) || n < 1 || n > 16 || (n & (n - 1))) return false;
            s->anisotropy = (uint8_t)n;
            return true;
        }
    }
    return false;
}

int wd2_settings_load(Wd2Settings* s, const char* path, FILE* log) {
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    char line[256], section[32] = "";
    int bad = 0;
    for (int no = 1; fgets(line, sizeof line, f); no++) {
        size_t n = strlen(line);
        if (n && line[n - 1] != '\n') /* the rest of an overlong line */
            for (int c; (c = fgetc(f)) != EOF && c != '\n';) { }
        char* p = line;
        if (no == 1 && !strncmp(p, "\xEF\xBB\xBF", 3)) p += 3; /* Windows Notepad */
        p[strcspn(p, ";#")] = 0;
        p = trim(p);
        if (!*p) continue;
        for (char* q = p; *q; q++) *q = (char)tolower((unsigned char)*q);
        n = strlen(p);
        if (*p == '[' && p[n - 1] == ']') {
            p[n - 1] = 0;
            snprintf(section, sizeof section, "%s", trim(p + 1));
            continue;
        }
        char* eq = strchr(p, '=');
        if (eq) *eq = 0;
        const char* key = trim(p);
        const char* value = eq ? trim(eq + 1) : "";
        if (!eq || !set(s, section, key, value)) {
            bad++;
            if (log) fprintf(log, "settings line %d ignored: [%s] %s = %s\n", no, section, key, value);
        }
    }
    fclose(f);
    return bad;
}

Wd2Resolution wd2_settings_resolution(const Wd2Settings* s, bool docked) { return docked ? s->docked : s->handheld; }

void wd2_settings_print(const Wd2Settings* s, FILE* out) {
    fprintf(out, "Settings: handheld %ux%u, docked %ux%u, fps limit %u, vsync %s, upscale %s, "
                 "textures %s, shadows %s, anisotropy %u\n",
            s->handheld.width, s->handheld.height, s->docked.width, s->docked.height, s->fps_limit,
            k_bool[s->vsync], k_upscale[s->upscale], k_quality[s->textures], k_quality[s->shadows], s->anisotropy);
}
