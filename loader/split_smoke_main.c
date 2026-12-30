#define _FILE_OFFSET_BITS 64
#include "loader.h"
#include "import_dispatch.h"
#include "shim_registry.h"
#include "wd2_runtime.h"
#include "wd2_split_file.h"
#include "orbis_fios2.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32) && !defined(__SWITCH__)
#include <direct.h>
#define SMOKE_MKDIR(p) _mkdir(p)
#define SMOKE_FSEEK _fseeki64
#define SMOKE_FTELL _ftelli64
#else
#include <unistd.h>
#define SMOKE_MKDIR(p) mkdir((p), 0777)
#define SMOKE_FSEEK fseeko
#define SMOKE_FTELL ftello
#endif

/*
 * Smoke test for the FAT32 split-file layer and the Fios2 shim that exposes
 * split files as one logical file.
 *
 *   wd2_split_smoke
 *       creates tiny synthetic split files in ./split_smoke_tmp and checks
 *       reads/seeks across part boundaries, plain files, bad manifests, and
 *       the dispatcher -> Fios2 shim path.
 *
 *   wd2_split_smoke --real <split_base> <original> [--vfs-root <data_orbis> --guest-path /app0/...]
 *       additionally opens the real (e.g. 7.6 GiB) split archive and compares
 *       windows around part boundaries against the original file, both through
 *       the C API and through sceFiosFH* dispatched via synthetic stubs.
 */

static int g_checks = 0;
static int g_failures = 0;

static void check_impl(int ok, const char* what) {
    g_checks++;
    if (ok) {
        printf("  PASS  %s\n", what);
    } else {
        g_failures++;
        printf("  FAIL  %s\n", what);
    }
}

#define CHECK(cond, what) check_impl((cond) ? 1 : 0, what)

static const char* const kFios2Names[] = {
    "sceFiosDHCloseSync", "sceFiosDHOpen", "sceFiosDHOpenSync", "sceFiosDHReadSync",
    "sceFiosDirectoryCreate", "sceFiosFHClose", "sceFiosFHCloseSync", "sceFiosFHGetSize",
    "sceFiosFHOpenSync", "sceFiosFHPread", "sceFiosFHPwrite", "sceFiosFHReadSync",
    "sceFiosFHSeek", "sceFiosFHSyncSync", "sceFiosFHTell", "sceFiosFHWriteSync",
    "sceFiosFileDeleteSync", "sceFiosInitialize", "sceFiosOpCancel", "sceFiosOpDelete",
    "sceFiosOpGetActualCount", "sceFiosOpWait", "sceFiosStatSync", "sceFiosTerminate",
};

typedef struct FakeFios {
    Wd2Image image;
    Wd2ImportSymbol symbols[24];
    Wd2ImportDispatcher dispatcher;
    int ready;
} FakeFios;

static int fake_fios_init(FakeFios* f) {
    memset(f, 0, sizeof(*f));
    for (size_t i = 0; i < 24; i++) {
        Wd2ImportSymbol* s = &f->symbols[i];
        snprintf(s->full_name, sizeof(s->full_name), "%s#M#N", kFios2Names[i]);
        snprintf(s->import_lib_name, sizeof(s->import_lib_name), "libSceFios2");
        snprintf(s->category, sizeof(s->category), "filesystem");
        s->resolved_name = kFios2Names[i];
        s->stub_addr = WD2_IMPORT_STUB_BASE + (uint64_t)i * WD2_IMPORT_STUB_STRIDE;
        s->plt_refs = 1;
        s->sym_type = 2;
        s->sym_bind = 1;
    }
    f->image.symbols = f->symbols;
    f->image.symbol_count = 24;
    if (!wd2_dispatcher_init(&f->dispatcher, &f->image)) return 0;
    f->ready = 1;
    return 1;
}

static void fake_fios_destroy(FakeFios* f) {
    if (f->ready) wd2_dispatcher_shutdown(&f->dispatcher);
    f->ready = 0;
}

static int64_t fios_call(FakeFios* f, const char* name, const uint64_t* args, uint32_t argc) {
    Wd2ImportBinding* b = wd2_dispatcher_find_by_name(&f->dispatcher, name);
    if (!b) {
        printf("  (no binding named %s)\n", name);
        return -12345;
    }
    bool handled = false;
    int64_t r = wd2_dispatcher_invoke(&f->dispatcher, b->stub_addr, args, argc, &handled);
    if (!handled) {
        printf("  (binding %s has no handler)\n", name);
        return -12345;
    }
    return r;
}

static uint8_t pattern_byte(uint64_t i) {
    return (uint8_t)(((i * 31u) + 7u) ^ (i >> 8));
}

static int fill_pattern(uint8_t* buf, uint64_t offset, size_t n) {
    for (size_t i = 0; i < n; i++) buf[i] = pattern_byte(offset + i);
    return 1;
}

static int write_file_bytes(const char* path, const uint8_t* data, size_t n) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    size_t w = n ? fwrite(data, 1, n, f) : 0;
    fclose(f);
    return w == n;
}

static int write_synthetic_split(const char* dir) {
    char path[512];
    const uint64_t sizes[3] = { 5000, 4096, 777 };
    uint64_t off = 0;
    uint8_t buf[5000];
    for (int p = 0; p < 3; p++) {
        fill_pattern(buf, off, (size_t)sizes[p]);
        snprintf(path, sizeof(path), "%s/synthetic.bin.part%03d", dir, p);
        if (!write_file_bytes(path, buf, (size_t)sizes[p])) return 0;
        off += sizes[p];
    }
    snprintf(path, sizeof(path), "%s/synthetic.bin.wd2split", dir);
    FILE* m = fopen(path, "wb");
    if (!m) return 0;
    fprintf(m,
            "WD2SPLIT 1\n"
            "size 9873\n"
            "chunk_size 5000\n"
            "sha256 0000000000000000000000000000000000000000000000000000000000000000\n"
            "parts 3\n"
            "part 0 synthetic.bin.part000 5000\n"
            "part 1 synthetic.bin.part001 4096\n"
            "part 2 synthetic.bin.part002 777\n");
    fclose(m);
    return 1;
}

static int compare_with_pattern(const uint8_t* buf, uint64_t offset, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (buf[i] != pattern_byte(offset + i)) return 0;
    }
    return 1;
}

static void test_synthetic(void) {
    const char* dir = "split_smoke_tmp";
    char path[512];
    char mpath[512];
    SMOKE_MKDIR(dir);

    /* Clean up any leftovers from a previous run. */
    const char* names[] = { "synthetic.bin.wd2split", "synthetic.bin.part000", "synthetic.bin.part001",
                            "synthetic.bin.part002", "plain.bin", "broken.bin.wd2split" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        remove(path);
    }

    CHECK(write_synthetic_split(dir), "write synthetic split files (3 parts, 9873 bytes)");
    uint8_t plain[123];
    for (int i = 0; i < 123; i++) plain[i] = (uint8_t)(i * 3 + 1);
    snprintf(path, sizeof(path), "%s/plain.bin", dir);
    CHECK(write_file_bytes(path, plain, sizeof(plain)), "write plain unsplit file");

    snprintf(path, sizeof(path), "%s/synthetic.bin", dir);
    Wd2SplitInfo info;
    CHECK(wd2_split_probe(path, &info) && info.exists && info.is_split && info.size == 9873 &&
              info.part_count == 3,
          "probe recognizes manifest (split, 9873 bytes, 3 parts)");

    Wd2SplitFile sf;
    CHECK(wd2_split_open(&sf, path), "open split file via base path");
    CHECK(sf.is_split && wd2_split_size(&sf) == 9873 && sf.part_count == 3,
          "split file exposes merged size and 3 parts");

    uint8_t* all = (uint8_t*)malloc(10000);
    CHECK(all != NULL, "allocate read buffer");
    if (all) {
        int64_t got = wd2_split_read(&sf, all, 10000);
        CHECK(got == 9873, "single read returns full merged size (crosses both boundaries)");
        CHECK(compare_with_pattern(all, 0, 9873), "merged contents match across all 3 parts");
        CHECK(wd2_split_tell(&sf) == 9873, "tell == 9873 after full read");
        CHECK(wd2_split_read(&sf, all, 16) == 0, "read at EOF returns 0");

        CHECK(wd2_split_seek(&sf, 4995, 0) == 4995, "seek SET 4995");
        int64_t got2 = wd2_split_read(&sf, all, 20);
        CHECK(got2 == 20 && compare_with_pattern(all, 4995, 20),
              "read 20 bytes straddling part000/part001 boundary (at 5000)");

        CHECK(wd2_split_seek(&sf, -10, 2) == 9863, "seek END -10");
        CHECK(wd2_split_tell(&sf) == 9863, "tell == 9863");
        got2 = wd2_split_read(&sf, all, 50);
        CHECK(got2 == 10 && compare_with_pattern(all, 9863, 10), "read tail returns 10 bytes");
        CHECK(wd2_split_read(&sf, all, 1) == 0, "read past tail returns 0");

        CHECK(wd2_split_seek(&sf, 9091, 0) == 9091, "seek to part001/part002 boundary - 5");
        got2 = wd2_split_read(&sf, all, 12);
        CHECK(got2 == 12 && compare_with_pattern(all, 9091, 12),
              "read straddling part001/part002 boundary (at 9096)");

        CHECK(wd2_split_seek(&sf, 0, 1) == 9103, "seek CUR 0 keeps position");
        CHECK(wd2_split_seek(&sf, 20000, 0) == -1, "seek past EOF fails");
        CHECK(wd2_split_tell(&sf) == 9103, "failed seek leaves position unchanged");
        CHECK(wd2_split_seek(&sf, -1, 0) == -1, "negative seek fails");
        CHECK(wd2_split_seek(&sf, -10000, 1) == -1, "seek CUR before start fails");
        CHECK(wd2_split_tell(&sf) == 9103, "failed CUR seek leaves position unchanged");
    }
    wd2_split_close(&sf);
    CHECK(!sf.is_open, "close resets split file");

    /* Regular file fallback. */
    snprintf(path, sizeof(path), "%s/plain.bin", dir);
    CHECK(wd2_split_open(&sf, path), "open plain unsplit file");
    CHECK(!sf.is_split && wd2_split_size(&sf) == 123 && sf.part_count == 1, "plain file size 123");
    if (all) {
        CHECK(wd2_split_read(&sf, all, 200) == 123 && memcmp(all, plain, 123) == 0,
              "plain file read matches");
    }
    wd2_split_close(&sf);

    /* Bad manifest must not be accepted as split; without a regular file open fails. */
    snprintf(path, sizeof(path), "%s/broken.bin", dir);
    snprintf(mpath, sizeof(mpath), "%s/broken.bin.wd2split", dir);
    FILE* bm = fopen(mpath, "wb");
    if (bm) {
        fprintf(bm, "WD2SPLIT 1\nsize 100\nparts 2\npart 0 broken.bin.part000 50\n");
        fclose(bm);
    }
    CHECK(!wd2_split_probe(path, &info) || !info.exists, "invalid manifest not reported as existing file");
    CHECK(!wd2_split_open(&sf, path), "open fails for invalid manifest without underlying file");

    /* Dispatcher + Fios2 shim path (synthetic file mounted as /app0). */
    FakeFios ff;
    CHECK(fake_fios_init(&ff), "init fake Fios2 dispatcher (24 symbols)");
    unsigned bound = wd2_register_runtime_shims(&ff.dispatcher);
    CHECK(bound == 24u, "wd2_register_runtime_shims binds all 24 Fios2 names");
    CHECK(wd2_vfs_mount("/app0", dir) == SCE_OK, "mount /app0 -> synthetic temp dir");

    int32_t fh = 0;
    const char* guest = "/app0/synthetic.bin";
    uint64_t args[8] = { 0, (uint64_t)(uintptr_t)&fh, (uint64_t)(uintptr_t)guest, 0 };
    CHECK(fios_call(&ff, "sceFiosFHOpenSync", args, 4) == 0 && fh >= 3,
          "Fios2 FHOpenSync opens split file as one file");
    args[0] = (uint64_t)(uint32_t)fh;
    CHECK(fios_call(&ff, "sceFiosFHGetSize", args, 1) == 9873, "Fios2 FHGetSize == 9873 merged size");

    if (all) {
        args[0] = 0;
        args[1] = (uint64_t)(uint32_t)fh;
        args[2] = (uint64_t)(uintptr_t)all;
        args[3] = 4096;
        int64_t got = fios_call(&ff, "sceFiosFHReadSync", args, 4);
        CHECK(got == 4096 && compare_with_pattern(all, 0, 4096), "Fios2 FHReadSync reads first 4096 bytes");

        args[0] = (uint64_t)(uint32_t)fh;
        args[1] = 1000;
        args[2] = 0;
        CHECK(fios_call(&ff, "sceFiosFHSeek", args, 3) == 1000, "Fios2 FHSeek returns new offset 1000");
        args[0] = 0;
        args[1] = (uint64_t)(uint32_t)fh;
        args[2] = (uint64_t)(uintptr_t)all;
        args[3] = 5000;
        got = fios_call(&ff, "sceFiosFHReadSync", args, 4);
        CHECK(got == 5000 && compare_with_pattern(all, 1000, 5000),
              "Fios2 FHReadSync 5000 bytes crossing boundary at 5000");
        args[0] = (uint64_t)(uint32_t)fh;
        CHECK(fios_call(&ff, "sceFiosFHTell", args, 1) == 6000, "Fios2 FHTell == 6000");

        /* Positional read via async-style FHPread + OpWait/GetActualCount/Delete. */
        args[0] = 0;
        args[1] = (uint64_t)(uint32_t)fh;
        args[2] = (uint64_t)(uintptr_t)all;
        args[3] = 64;
        args[4] = 4970;
        int64_t op = fios_call(&ff, "sceFiosFHPread", args, 5);
        CHECK(op >= 0x1000, "Fios2 FHPread returns completed op handle");
        uint64_t op_args[1] = { (uint64_t)(uint32_t)op };
        CHECK(fios_call(&ff, "sceFiosOpWait", op_args, 1) == 0, "Fios2 OpWait status == 0");
        CHECK(fios_call(&ff, "sceFiosOpGetActualCount", op_args, 1) == 64,
              "Fios2 OpGetActualCount == 64");
        CHECK(compare_with_pattern(all, 4970, 64), "Fios2 FHPread bytes cross boundary correctly");
        CHECK(fios_call(&ff, "sceFiosOpDelete", op_args, 1) == 0, "Fios2 OpDelete succeeds");
        args[0] = (uint64_t)(uint32_t)fh;
        CHECK(fios_call(&ff, "sceFiosFHTell", args, 1) == 6000,
              "Fios2 FHPread does not disturb FH position");
    }

    SceFiosStat st;
    memset(&st, 0, sizeof(st));
    args[0] = 0;
    args[1] = (uint64_t)(uintptr_t)guest;
    args[2] = (uint64_t)(uintptr_t)&st;
    CHECK(fios_call(&ff, "sceFiosStatSync", args, 3) == 0 && st.fileSize == 9873,
          "Fios2 StatSync reports merged size 9873");

    /* Unsupported write must fail, not corrupt split output. */
    args[0] = 0;
    args[1] = (uint64_t)(uint32_t)fh;
    args[2] = (uint64_t)(uintptr_t)all;
    args[3] = 4;
    CHECK(fios_call(&ff, "sceFiosFHWriteSync", args, 4) < 0, "Fios2 FHWriteSync rejected (read-only)");

    /* Missing file -> negative error. */
    args[0] = 0;
    args[1] = (uint64_t)(uintptr_t)&fh;
    args[2] = (uint64_t)(uintptr_t)"/app0/does_not_exist.bin";
    args[3] = 0;
    CHECK(fios_call(&ff, "sceFiosFHOpenSync", args, 4) < 0, "Fios2 FHOpenSync missing file fails");

    args[0] = 0;
    args[1] = (uint64_t)(uint32_t)fh;
    CHECK(fios_call(&ff, "sceFiosFHCloseSync", args, 2) == 0, "Fios2 FHCloseSync succeeds");
    args[0] = (uint64_t)(uint32_t)fh;
    CHECK(fios_call(&ff, "sceFiosFHGetSize", args, 1) < 0, "closed handle is invalid");

    fios_call(&ff, "sceFiosTerminate", NULL, 0);
    fake_fios_destroy(&ff);

    free(all);
    /* Cleanup synthetic files. */
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        remove(path);
    }
    rmdir(dir);
}

static int compare_split_vs_original(Wd2SplitFile* sf, FILE* orig, uint64_t orig_size,
                                     uint64_t offset, size_t len) {
    if (offset + len > orig_size) len = (size_t)(orig_size - offset);
    uint8_t* a = (uint8_t*)malloc(len);
    uint8_t* b = (uint8_t*)malloc(len);
    if (!a || !b) {
        free(a);
        free(b);
        return 0;
    }
    int ok = 0;
    if (wd2_split_seek(sf, (int64_t)offset, 0) == (int64_t)offset &&
        wd2_split_read(sf, a, len) == (int64_t)len &&
        SMOKE_FSEEK(orig, (int64_t)offset, SEEK_SET) == 0 &&
        fread(b, 1, len, orig) == len && memcmp(a, b, len) == 0) {
        ok = 1;
    }
    free(a);
    free(b);
    return ok;
}

static void test_real(const char* split_base, const char* original, const char* vfs_root,
                      const char* guest_path) {
    printf("  -- real split file: %s\n", split_base);
    Wd2SplitInfo info;
    CHECK(wd2_split_probe(split_base, &info) && info.exists && info.is_split && info.part_count == 2,
          "real split manifest recognized (2 parts)");
    CHECK(info.size == 7822942107ULL, "real merged size == 7,822,942,107 bytes");

    FILE* orig = fopen(original, "rb");
    CHECK(orig != NULL, "open original file for comparison");
    if (!orig) return;
    SMOKE_FSEEK(orig, 0, SEEK_END);
    int64_t orig_end = SMOKE_FTELL(orig);
    CHECK((uint64_t)orig_end == info.size, "original size == merged split size");

    Wd2SplitFile sf;
    CHECK(wd2_split_open(&sf, split_base), "open real split file");
    CHECK(sf.is_split && wd2_split_size(&sf) == (uint64_t)orig_end, "real split reports merged size");
    uint64_t boundary = sf.part_count > 1 ? sf.parts[0].size : info.size;
    printf("  INFO  part boundary at offset %llu (0x%llx)\n",
           (unsigned long long)boundary, (unsigned long long)boundary);

    const size_t win = 262144;
    uint64_t offsets[] = {
        0ULL,
        123456789ULL,
        boundary - win / 2,
        boundary - 1,
        boundary,
        boundary + win / 2,
        3000000000ULL,
        6000000000ULL,
        info.size - win,
    };
    for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        char what[160];
        snprintf(what, sizeof(what), "real window at offset %llu (%zu bytes) matches original",
                 (unsigned long long)offsets[i], win);
        CHECK(compare_split_vs_original(&sf, orig, info.size, offsets[i], win), what);
    }
    /* Tiny reads exactly across the boundary. */
    {
        uint8_t pair[2] = {0, 0};
        CHECK(wd2_split_seek(&sf, (int64_t)(boundary - 1), 0) == (int64_t)(boundary - 1), "seek boundary - 1");
        CHECK(wd2_split_read(&sf, pair, 2) == 2, "read 2 bytes across boundary");
        CHECK(SMOKE_FSEEK(orig, (int64_t)(boundary - 1), SEEK_SET) == 0, "seek original boundary - 1");
        uint8_t want[2];
        CHECK(fread(want, 1, 2, orig) == 2 && pair[0] == want[0] && pair[1] == want[1],
              "2-byte read across part boundary matches original");
    }
    fclose(orig);

    if (vfs_root && guest_path) {
        FakeFios ff;
        CHECK(fake_fios_init(&ff), "init fake Fios2 dispatcher for real file");
        CHECK(wd2_register_runtime_shims(&ff.dispatcher) == 24u, "register Fios2 shims");
        CHECK(wd2_vfs_mount("/app0", vfs_root) == SCE_OK, "mount /app0 -> data_orbis root");
        int32_t fh = 0;
        uint64_t args[8] = { 0, (uint64_t)(uintptr_t)&fh, (uint64_t)(uintptr_t)guest_path, 0 };
        CHECK(fios_call(&ff, "sceFiosFHOpenSync", args, 4) == 0 && fh >= 3,
              "Fios2 FHOpenSync opens real split archive as one file");
        args[0] = (uint64_t)(uint32_t)fh;
        CHECK(fios_call(&ff, "sceFiosFHGetSize", args, 1) == 7822942107LL,
              "Fios2 FHGetSize returns 7,822,942,107 for split archive");

        size_t n = 131072;
        uint8_t* buf = (uint8_t*)malloc(n);
        CHECK(buf != NULL, "allocate Fios2 window buffer");
        if (buf) {
            uint64_t read_off = boundary - 65536;
            args[0] = 0;
            args[1] = (uint64_t)(uint32_t)fh;
            args[2] = (uint64_t)(uintptr_t)buf;
            args[3] = (uint64_t)n;
            args[4] = read_off;
            int64_t op = fios_call(&ff, "sceFiosFHPread", args, 5);
            CHECK(op >= 0x1000, "Fios2 FHPread across real boundary returns op");
            uint64_t op_args[1] = { (uint64_t)(uint32_t)op };
            CHECK(fios_call(&ff, "sceFiosOpWait", op_args, 1) == 0 &&
                      fios_call(&ff, "sceFiosOpGetActualCount", op_args, 1) == (int64_t)n,
                  "Fios2 FHPread read 131072 bytes across real boundary");
            FILE* o2 = fopen(original, "rb");
            int match = 0;
            if (o2) {
                uint8_t* ref = (uint8_t*)malloc(n);
                if (ref && SMOKE_FSEEK(o2, (int64_t)read_off, SEEK_SET) == 0 &&
                    fread(ref, 1, n, o2) == n && memcmp(ref, buf, n) == 0) {
                    match = 1;
                }
                free(ref);
                fclose(o2);
            }
            CHECK(match, "Fios2 FHPread bytes across real boundary match original");
            free(buf);
        }
        args[0] = 0;
        args[1] = (uint64_t)(uint32_t)fh;
        CHECK(fios_call(&ff, "sceFiosFHCloseSync", args, 2) == 0, "Fios2 FHCloseSync real handle");
        fake_fios_destroy(&ff);
    }
    wd2_split_close(&sf);
}

int main(int argc, char** argv) {
    const char* real_base = NULL;
    const char* real_orig = NULL;
    const char* vfs_root = NULL;
    const char* guest_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--real") == 0 && i + 2 < argc) {
            real_base = argv[++i];
            real_orig = argv[++i];
        } else if (strcmp(argv[i], "--vfs-root") == 0 && i + 1 < argc) {
            vfs_root = argv[++i];
        } else if (strcmp(argv[i], "--guest-path") == 0 && i + 1 < argc) {
            guest_path = argv[++i];
        } else {
            fprintf(stderr, "usage: %s [--real <split_base> <original>] "
                            "[--vfs-root <data_orbis_root> --guest-path /app0/...]\n",
                    argv[0]);
            return 2;
        }
    }

    Wd2RuntimeConfig cfg = {0};
    wd2_runtime_init(&cfg);

    printf("== synthetic split-file + Fios2 shim tests ==\n");
    test_synthetic();
    if (real_base && real_orig) {
        printf("== real split-file tests ==\n");
        test_real(real_base, real_orig, vfs_root, guest_path);
    }

    wd2_runtime_shutdown();
    printf("\n%s: %d checks, %d failed\n", g_failures == 0 ? "PASSED" : "FAILED", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
