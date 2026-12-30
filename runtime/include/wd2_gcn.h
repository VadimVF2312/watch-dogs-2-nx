#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * GCN2 (Sea Islands) shader binary -> GLSL 4.60.
 *
 * Every invocation is translated as a one-lane wave: lane masks (EXEC, VCC,
 * compare results) keep the state of this lane in bit 0.
 *
 * Resource descriptors live in guest memory and are fetched by scalar code, so
 * the scalar part is also evaluated on the CPU, in program order, with the user
 * data of the current draw. That gives the descriptors behind each memory
 * instruction. The text therefore depends on the kind of the bound resources,
 * but not on their addresses.
 *
 * There are two dialects. The default one is for Vulkan. The other one (`deko`)
 * is for deko3d on the Switch, compiled with uam: it has no separate samplers,
 * every kind of resource has its own binding numbers, and the constants are a
 * uniform buffer.
 */
#ifdef __cplusplus
extern "C" {
#endif

typedef enum Wd2GcnStage { WD2_GCN_PS, WD2_GCN_VS, WD2_GCN_CS } Wd2GcnStage;
typedef enum Wd2GcnResKind { WD2_RES_BUFFER, WD2_RES_IMAGE, WD2_RES_STORAGE_IMAGE, WD2_RES_SAMPLER } Wd2GcnResKind;

#define WD2_GCN_MAX_RES 96
#define WD2_GCN_MAX_CONSTS 8192
#define WD2_GCN_MAX_TEX 32

typedef struct Wd2GcnRes {
    Wd2GcnResKind kind;
    uint32_t desc[8]; /* V# (4), T# (8) or S# (4) */
    bool written;
    bool array_view;  /* image is declared as an array */
    int storage_mip;  /* relative to the base level, storage images only */
    uint32_t slot;    /* deko: storage buffer or image binding */
} Wd2GcnRes;

typedef struct Wd2GcnInput {
    Wd2GcnStage stage;
    uint64_t code;
    uint32_t user[16], rsrc2;
    uint32_t threads[3];            /* CS */
    uint32_t ps_ena, ps_addr;       /* SPI_PS_INPUT_ENA / _ADDR */
    uint32_t ps_input_cntl[32];
    uint32_t col_format;            /* SPI_SHADER_COL_FORMAT */
    uint8_t rt_type[8];             /* 0 = none, 1 = float, 2 = uint, 3 = sint */
    uint8_t rt_swap[8];             /* CB_COLOR_INFO.COMP_SWAP */
    bool gl_clip_space;             /* VS: z is in [-w, w] */
    uint32_t binding_base;          /* Vulkan only */
    bool deko;
    /* Returns false if [addr, addr + size) is not readable. */
    bool (*read)(uint64_t addr, void* dst, uint32_t size);
} Wd2GcnInput;

typedef struct Wd2GcnOutput {
    char* glsl;                     /* free() */
    /* Binding `binding_base` holds consts[]; resource i is `binding_base + 1 + i`. */
    uint32_t consts[WD2_GCN_MAX_CONSTS], const_count;
    Wd2GcnRes res[WD2_GCN_MAX_RES];
    uint32_t res_count;
    uint32_t params;                /* mask of exported (VS) or read (PS) locations */
    uint32_t flat_params;           /* PS */
    /* deko: texture binding i is image res[tex[i].image] read through sampler
     * res[tex[i].sampler], or without filtering if that is -1. Uniform buffer 0
     * holds consts[], padded to 16 bytes, then the first instance and padding. */
    struct { int16_t image, sampler; } tex[WD2_GCN_MAX_TEX];
    uint32_t tex_count;
    uint64_t hash;                  /* wd2_gcn_hash() of the text */
    char error[128];                /* first unsupported construct, or empty */
} Wd2GcnOutput;

/* Returns false if no usable GLSL was produced; see out->error. */
bool wd2_gcn_translate(const Wd2GcnInput* in, Wd2GcnOutput* out);

/* The same for one thread and repeated calls: a known shader only has its scalar
 * part evaluated again. The cache owns out->glsl. */
bool wd2_gcn_translate_cached(const Wd2GcnInput* in, Wd2GcnOutput* out);

/* Geometry shader that adds the fourth corner of every rectangle; free() it. */
char* wd2_gcn_rect_shader(uint32_t params, uint32_t flat_params);
/* Names a shader text in the caches; kind: a Wd2GcnStage or 3 for geometry. */
uint64_t wd2_gcn_hash(const char* glsl, uint32_t kind);

#ifdef __cplusplus
}
#endif
