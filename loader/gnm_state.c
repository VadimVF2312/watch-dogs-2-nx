#include "gnm_state.h"
#include "wd2_gpu.h"

#include <stdlib.h>

static uint32_t* g_regs[65];
static uint32_t* queue_regs(int q) {
    if (q < 0 || q > 64) return NULL;
    /* 0x10000 + i: size of target i; 0x10010: index type; 11/12: index base;
     * 13/14: indirect base; 15: instances */
    if (!g_regs[q]) { g_regs[q] = calloc(WD2_REG_COUNT, 4); if (g_regs[q]) g_regs[q][0x10015] = 1; }
    return g_regs[q];
}
static void set_regs(uint32_t* R, uint32_t base, const uint32_t* v, uint32_t n) {
    for (uint32_t i = 0; i < n && base + i < 0x10000; i++) R[base + i] = v[i];
}

static void gnm_shader(const Wd2GnmSink* sink, uint32_t* R, const uint32_t* a, uint32_t n) {
    static const uint16_t base[6] = { 0x2C08, 0x2C48, 0x2C88, 0x2CC8, 0x2D08, 0x2D48 };
    uint32_t k = a[0];
    a++;
    n--;
    if (k & 0x10) { sink->skipped("embedded shader", "not supported"); return; }
    if (k == 6 && n >= 7) {
        static const uint16_t cs[7] = { 0x2E0C, 0x2E0D, 0x2E12, 0x2E13, 0x2E07, 0x2E08, 0x2E09 };
        for (int i = 0; i < 7; i++) R[cs[i]] = a[i];
    } else if (k < 6 && n >= 4) {
        set_regs(R, base[k], a, 4);
        if (k == 0 && n >= 12) {
            static const uint16_t ps[8] = { 0xA1C4, 0xA1C5, 0xA1B3, 0xA1B4, 0xA1B6, 0xA1B8, 0xA203, 0xA08F };
            for (int i = 0; i < 8; i++) R[ps[i]] = a[4 + i];
        } else if (k == 1 && n >= 7) {
            R[0xA1B1] = a[4]; R[0xA1C3] = a[5]; R[0xA207] = a[6];
        }
    }
}

static void gnm_draw(const Wd2GnmSink* sink, uint32_t* R, const uint32_t* a, uint32_t n) {
    uint64_t ib = R[0x10011] | (uint64_t)R[0x10012] << 32, ind = R[0x10013] | (uint64_t)R[0x10014] << 32;
    Wd2DrawCall d = { .instances = R[0x10015], .index_addr = ib };
    uint32_t v[5];
    if (n < 5) return;
    switch (a[0]) {
    case 0: d.count = a[1]; d.indexed = true; d.index_addr = a[2] | (uint64_t)a[3] << 32; break;
    case 1: d.count = a[1]; break;
    case 3: d.count = a[1]; d.instances = a[2]; d.indexed = true; d.index_addr = a[3] | (uint64_t)a[4] << 32; break;
    case 4: d.first = a[1]; d.count = a[2]; d.indexed = true; break;
    case 5:
        if (!sink->read(ind + a[1], v, 16)) return;
        d.count = v[0]; d.instances = v[1]; d.first = v[2]; d.first_instance = v[3];
        break;
    case 7:
        if (!sink->read(ind + a[1], v, 20)) return;
        d.count = v[0]; d.instances = v[1]; d.first = v[2]; d.base = (int32_t)v[3]; d.first_instance = v[4]; d.indexed = true;
        break;
    case 6: case 8: {
        /* The same records one after another: offset, how many. */
        const uint32_t words = a[0] == 8 ? 5 : 4;
        if (a[2] > 0x10000) { sink->skipped("draw skipped", "multi-draw count"); return; }
        for (uint32_t i = 0; i < a[2]; i++) {
            if (!sink->read(ind + a[1] + (uint64_t)i * 4 * words, v, 4 * words)) return;
            if (!v[0] || !v[1]) continue;
            d.count = v[0]; d.instances = v[1]; d.first = v[2];
            d.indexed = words == 5;
            d.base = d.indexed ? (int32_t)v[3] : 0;
            d.first_instance = v[words - 1];
            sink->draw(R, &d);
        }
        return;
    }
    default: sink->skipped("draw skipped", "stream output"); return;
    }
    sink->draw(R, &d);
}

void wd2_gnm_state_packet(const Wd2GnmSink* sink, int queue, uint32_t op, const uint32_t* p, uint32_t n) {
    uint32_t* R = queue_regs(queue);
    if (!R || !n) return;
    switch (op) {
    case 0x69: {
        uint32_t r = p[0] & 0xFFFF;
        set_regs(R, 0xA000 + r, p + 1, n - 1);
        for (uint32_t i = 0; i < 8; i++) if (r == 0x318 + 15 * i) { R[0x10000 + i] = 0; R[0x1001F] = i + 1; return; }
        break;
    }
    case 0x76: set_regs(R, 0x2C00 + (p[0] & 0xFFFF), p + 1, n - 1); break;
    case 0x79: set_regs(R, 0xC000 + (p[0] & 0xFFFF), p + 1, n - 1); break;
    case 0x2A: R[0x10010] = p[0]; break;
    case 0x26: if (n >= 2) { R[0x10011] = p[0]; R[0x10012] = p[1] & 0xFFFF; } break;
    case 0x11: if (n >= 3 && (p[0] & 15) == 1) { R[0x10013] = p[1]; R[0x10014] = p[2] & 0xFFFF; } break;
    case 0x2F: R[0x10015] = p[0]; break;
    case 0x10:
        if ((p[0] & WD2_GNM_MAGIC_MASK) != WD2_GNM_MAGIC) {
            /* A colour target is followed by its size: height << 16 | width. */
            if (n == 1 && R[0x1001F]) R[0x10000 + R[0x1001F] - 1] = p[0];
            break;
        }
        switch (p[0] & 0xFFFF) {
        case WD2_GNM_SHADER: if (n > 5) gnm_shader(sink, R, p + 1, n - 1); break;
        case WD2_GNM_DRAW: gnm_draw(sink, R, p + 1, n - 1); break;
        case WD2_GNM_DISPATCH: {
            uint32_t v[3];
            if (n < 4) break;
            uint64_t at = p[1] == 1 ? (R[0x10013] | (uint64_t)R[0x10014] << 32) + p[2] : p[2] | (uint64_t)p[3] << 32;
            if (!p[1]) sink->dispatch(R, p[2], p[3], n > 4 ? p[4] : 1);
            else if (sink->read(at, v, 12)) sink->dispatch(R, v[0], v[1], v[2]);
            break;
        }
        default: break;
        }
        break;
    default: break;
    }
    R[0x1001F] = 0;
}
