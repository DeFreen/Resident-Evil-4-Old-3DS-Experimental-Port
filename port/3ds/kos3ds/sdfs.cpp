// kos3ds: SD card files through FS:USER directly. libctru's sdmc devoptab converts paths in a thread-local buffer
// that the clang + ld.lld build does not reach correctly; FS:USER with ASCII paths has no such state.
#include <3ds.h>
#include <stdlib.h>
#include <string.h>
#include "sdfs.h"

struct SdFile { Handle h; };

namespace {
FS_Archive g_sd;
bool g_open;
LightLock g_lock = 1;

bool sd() {
    if (g_open) return true;
    LightLock_Lock(&g_lock);
    if (!g_open && R_SUCCEEDED(FSUSER_OpenArchive(&g_sd, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) g_open = true;
    LightLock_Unlock(&g_lock);
    return g_open;
}
}  // namespace

extern "C" {

SdFile* sd_open(const char* path, int mode) {
    if (!sd()) return nullptr;
    u32 flags = 0;
    if (mode & SD_READ) flags |= FS_OPEN_READ;
    if (mode & SD_WRITE) flags |= FS_OPEN_WRITE;
    if (mode & SD_CREATE) flags |= FS_OPEN_CREATE;
    Handle h;
    if (R_FAILED(FSUSER_OpenFile(&h, g_sd, fsMakePath(PATH_ASCII, path), flags, 0))) return nullptr;
    if (mode & SD_TRUNC) FSFILE_SetSize(h, 0);
    SdFile* f = static_cast<SdFile*>(malloc(sizeof(SdFile)));
    if (!f) { FSFILE_Close(h); return nullptr; }
    f->h = h;
    return f;
}
void sd_close(SdFile* f) {
    if (!f) return;
    FSFILE_Close(f->h);
    free(f);
}
// SD timing for the diagnostics: the longest finished read/write since the last query, and how long the call
// that is still running has been going (0 when idle).
static volatile uint32_t g_rd_max_ms, g_wr_max_ms;
static volatile uint64_t g_rd_start_us, g_wr_start_us;
extern "C" uint64_t k3ds_us(void);
extern "C" void k3ds_sd_stats(unsigned* rd_max, unsigned* wr_max, unsigned* rd_now, unsigned* wr_now) {
    const uint64_t t = k3ds_us(), a = g_rd_start_us, b = g_wr_start_us;
    *rd_max = g_rd_max_ms; *wr_max = g_wr_max_ms;
    *rd_now = a ? unsigned((t - a) / 1000) : 0; *wr_now = b ? unsigned((t - b) / 1000) : 0;
    g_rd_max_ms = g_wr_max_ms = 0;
}
long sd_read_at(SdFile* f, uint64_t off, void* dst, size_t n) {
    u32 got = 0;
    const uint64_t t0 = k3ds_us();
    g_rd_start_us = t0;
    const bool bad = !f || R_FAILED(FSFILE_Read(f->h, &got, off, dst, u32(n)));
    g_rd_start_us = 0;
    const uint32_t ms = uint32_t((k3ds_us() - t0) / 1000);
    if (ms > g_rd_max_ms) g_rd_max_ms = ms;
    if (bad) return -1;
    return long(got);
}
long sd_write_at(SdFile* f, uint64_t off, const void* src, size_t n) {
    u32 put = 0;
    const uint64_t t0 = k3ds_us();
    g_wr_start_us = t0;
    const bool bad = !f || R_FAILED(FSFILE_Write(f->h, &put, off, src, u32(n), 0));
    g_wr_start_us = 0;
    const uint32_t ms = uint32_t((k3ds_us() - t0) / 1000);
    if (ms > g_wr_max_ms) g_wr_max_ms = ms;
    if (bad) return -1;
    return long(put);
}
// Grows a file to `bytes` up front: appends inside it then never allocate clusters or rewrite the FAT, which on the
// console's SD card took hundreds of milliseconds per write and stalled every read behind them.
void sd_reserve(SdFile* f, uint64_t bytes) { if (f) FSFILE_SetSize(f->h, bytes); }
uint64_t sd_size(SdFile* f) {
    u64 s = 0;
    if (f) FSFILE_GetSize(f->h, &s);
    return s;
}
int sd_mkdir(const char* path) {
    if (!sd()) return -1;
    return R_SUCCEEDED(FSUSER_CreateDirectory(g_sd, fsMakePath(PATH_ASCII, path), 0)) ? 0 : -1;
}
int sd_list(const char* path, void (*fn)(const char*, int, uint64_t, void*), void* user) {
    if (!sd()) return -1;
    Handle d;
    if (R_FAILED(FSUSER_OpenDirectory(&d, g_sd, fsMakePath(PATH_ASCII, path)))) return -1;
    FS_DirectoryEntry e;
    u32 n = 0;
    while (R_SUCCEEDED(FSDIR_Read(d, &n, 1, &e)) && n == 1) {
        char name[262];
        size_t k = 0;
        for (; k < 261 && e.name[k]; ++k) name[k] = e.name[k] < 128 ? char(e.name[k]) : '?';
        name[k] = 0;
        fn(name, (e.attributes & FS_ATTRIBUTE_DIRECTORY) != 0, e.fileSize, user);
    }
    FSDIR_Close(d);
    return 0;
}

}  // extern "C"
