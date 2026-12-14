// kos3ds: the GD-ROM as an image on the SD card, and KOS's file API (fs_open / fs_read ...) over its ISO9660.
//
// The image is the GDEMU disc as released (disc.gdi + track files) in sdmc:/re4dc/disc/. Data tracks may be raw
// (2352-byte sectors, user data at +16) or cooked (2048). /cd/<path> resolves through the high-density track's
// ISO9660 directory tree (absolute LBAs, as on the console); names compare case-insensitively without ";1".
#include <3ds.h>
#include <kos/fs.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <malloc.h>
#include "k3ds.h"
#include "sdfs.h"

extern "C" void re4dc_log(const char* fmt, ...);

namespace {
struct Track { uint32_t lba; uint32_t sector_size; int type; SdFile* f; uint32_t sectors; char name[96]; };
Track g_tracks[8];
int g_ntracks;
LightLock g_disc_lock = 1;           // unlocked: usable from static constructors, before main
bool g_disc_ok;

constexpr int kRawBuf = 128;       // sectors per raw read (each FS call costs a lot on the console)
uint8_t* g_raw;                    // kRawBuf * 2352

const Track* track_of(uint32_t lba) {
    const Track* best = nullptr;
    for (int i = 0; i < g_ntracks; ++i)
        if (g_tracks[i].type == 4 && lba >= g_tracks[i].lba && lba < g_tracks[i].lba + g_tracks[i].sectors &&
            (!best || g_tracks[i].lba > best->lba))
            best = &g_tracks[i];
    return best;
}

// --------------------------------------------------------------------------------------------- iso9660
struct Entry { uint32_t lba, size; bool dir; };
uint32_t g_root_lba, g_root_size;

struct DirCache { uint32_t lba; uint32_t size; uint8_t* data; };
DirCache g_dirs[64];
int g_ndirs;

const uint8_t* dir_data(uint32_t lba, uint32_t size) {
    for (int i = 0; i < g_ndirs; ++i)
        if (g_dirs[i].lba == lba) return g_dirs[i].data;
    uint8_t* d = static_cast<uint8_t*>(malloc((size + 2047) & ~2047u));
    if (!d || k3ds_disc_read(lba, (size + 2047) / 2048, d) < 0) { free(d); return nullptr; }
    if (g_ndirs < 64) g_dirs[g_ndirs++] = { lba, size, d };
    return d;
}

bool name_eq(const char* a, size_t alen, const uint8_t* rec_name, size_t rlen) {
    // strip ";1" and a trailing '.'
    while (rlen && (rec_name[rlen - 1] == '1' || rec_name[rlen - 1] == ';')) {
        if (rec_name[rlen - 1] == ';') { --rlen; break; }
        if (rlen >= 2 && rec_name[rlen - 2] == ';') { rlen -= 2; break; }
        break;
    }
    if (rlen && rec_name[rlen - 1] == '.') --rlen;
    if (alen != rlen) return false;
    // ISO9660 d-characters: the disc builder wrote '-' as '_' (dc/mot/<a>-<b>.fcv is <A>_<B>.FCV on the disc).
    for (size_t i = 0; i < alen; ++i) {
        char x = a[i], y = char(rec_name[i]);
        if (x >= 'a' && x <= 'z') x = char(x - 32);
        if (y >= 'a' && y <= 'z') y = char(y - 32);
        if (x == '-') x = '_';
        if (y == '-') y = '_';
        if (x != y) return false;
    }
    return true;
}

bool lookup(const char* path, Entry* out) {
    Entry cur = { g_root_lba, g_root_size, true };
    while (*path == '/') ++path;
    while (*path) {
        const char* end = strchr(path, '/');
        const size_t len = end ? size_t(end - path) : strlen(path);
        if (!cur.dir) return false;
        const uint8_t* d = dir_data(cur.lba, cur.size);
        if (!d) return false;
        bool found = false;
        for (uint32_t off = 0; off < cur.size;) {
            const uint8_t rl = d[off];
            if (!rl) { off = (off / 2048 + 1) * 2048; continue; }
            const uint8_t nl = d[off + 32];
            const uint8_t* nm = d + off + 33;
            if (!(nl == 1 && (nm[0] == 0 || nm[0] == 1)) && name_eq(path, len, nm, nl)) {
                cur.lba = d[off + 2] | d[off + 3] << 8 | d[off + 4] << 16 | uint32_t(d[off + 5]) << 24;
                cur.size = d[off + 10] | d[off + 11] << 8 | d[off + 12] << 16 | uint32_t(d[off + 13]) << 24;
                cur.dir = (d[off + 25] & 2) != 0;
                found = true;
                break;
            }
            off += rl;
        }
        if (!found) return false;
        path += len;
        while (*path == '/') ++path;
    }
    *out = cur;
    return true;
}

// --------------------------------------------------------------------------------------------- handles
struct FileH { bool used; bool dir; uint32_t lba, size, pos; uint8_t* map; SdFile* host; uint64_t hpos; dirent_t dent; uint32_t dir_off; char name[40]; };
// per-file read totals between two watch.txt reports (which file a stall is reading)
struct IoFile { char name[40]; uint32_t bytes, reads, opens; uint64_t us; };
IoFile g_iof[24];
IoFile* iofile(const char* name) {
    IoFile* low = &g_iof[0];
    for (auto& f : g_iof) {
        if (!strcmp(f.name, name)) return &f;
        if (f.bytes < low->bytes) low = &f;
    }
    memset(low, 0, sizeof *low);
    snprintf(low->name, sizeof low->name, "%s", name);
    return low;
}
FileH g_h[64];
LightLock g_h_lock = 1;           // unlocked: usable from static constructors, before main

FileH* handle(file_t h) { return (h >= 1 && h < 64 && g_h[h].used) ? &g_h[h] : nullptr; }

file_t new_handle() {
    LightLock_Lock(&g_h_lock);
    for (int i = 1; i < 64; ++i)
        if (!g_h[i].used) { memset(&g_h[i], 0, sizeof g_h[i]); g_h[i].used = true; LightLock_Unlock(&g_h_lock); return i; }
    LightLock_Unlock(&g_h_lock);
    return -1;
}

const char* kSdRoot = "/3ds/re4dc-3ds";
}  // namespace

extern "C" {

int k3ds_disc_open(void) {
    g_raw = static_cast<uint8_t*>(linearAlloc(kRawBuf * 2352));   // linear memory: the game's heap is tight
    char dir[96], gdi[160] = "";
    snprintf(dir, sizeof dir, "%s/disc", kSdRoot);
    struct Find { char* out; const char* dir; } fd = { gdi, dir };
    sd_list(dir, [](const char* name, int is_dir, uint64_t, void* u) {
        Find* f = static_cast<Find*>(u);
        const size_t n = strlen(name);
        if (!is_dir && !f->out[0] && n > 4 && !strcasecmp(name + n - 4, ".gdi")) snprintf(f->out, 160, "%s/%s", f->dir, name);
    }, &fd);
    SdFile* g = gdi[0] ? sd_open(gdi, SD_READ) : nullptr;
    if (!g) { re4dc_log("disc: no .gdi in sdmc:%s\n", dir); return -1; }
    char text[1024] = "";
    const long tn = sd_read_at(g, 0, text, sizeof text - 1);
    sd_close(g);
    if (tn > 0) text[tn] = 0;
    const char* tp = text;
    int n = 0, used = 0;
    if (sscanf(tp, "%d%n", &n, &used) != 1) n = 0;
    tp += used;
    for (int i = 0; i < n && g_ntracks < 8; ++i) {
        int no = 0, type = 0; unsigned lba = 0, ss = 0; char name[96] = ""; long off = 0;
        if (sscanf(tp, "%d %u %d %u %95s %ld%n", &no, &lba, &type, &ss, name, &off, &used) != 6) break;
        tp += used;
        Track& t = g_tracks[g_ntracks++];
        t.lba = lba; t.type = type; t.sector_size = ss;
        snprintf(t.name, sizeof t.name, "%s/%s", dir, name);
        t.f = type == 4 ? sd_open(t.name, SD_READ) : nullptr;
        t.sectors = t.f ? uint32_t(sd_size(t.f) / ss) : 0;
        re4dc_log("disc: track %d lba %u type %d %u-byte sectors %s (%u sectors%s)\n", no, lba, type, ss, name,
                  t.sectors, type == 4 && !t.f ? ", MISSING" : "");
    }
    // The ISO9660 volume of the last data track (the high-density area).
    const Track* hd = nullptr;
    for (int i = 0; i < g_ntracks; ++i)
        if (g_tracks[i].type == 4 && g_tracks[i].f && (!hd || g_tracks[i].lba > hd->lba)) hd = &g_tracks[i];
    if (!hd) return -1;
    uint8_t pvd[2048];
    if (k3ds_disc_read(hd->lba + 16, 1, pvd) < 0 || memcmp(pvd + 1, "CD001", 5)) {
        re4dc_log("disc: no ISO9660 volume at lba %u\n", hd->lba + 16);
        return -1;
    }
    const uint8_t* r = pvd + 156;
    g_root_lba = r[2] | r[3] << 8 | r[4] << 16 | uint32_t(r[5]) << 24;
    g_root_size = r[10] | r[11] << 8 | r[12] << 16 | uint32_t(r[13]) << 24;
    re4dc_log("disc: ISO9660 '%.32s' root lba %u size %u\n", reinterpret_cast<const char*>(pvd + 40), g_root_lba,
              g_root_size);
    g_disc_ok = true;
    return 0;
}

namespace {
uint32_t g_io_reads, g_io_bytes; uint64_t g_io_us;   // SD reads (perf line)
int disc_read_direct(uint32_t lba, uint32_t count, void* dst);
// Small reads (sector by sector, as fs_read does for unaligned or short requests) go through a 64 KiB read-ahead:
// every SD read through FS:USER costs about a millisecond on the console whatever its size.
constexpr uint32_t kAhead = 64;   // 512 KiB: the game reads 64 KiB at a time, mostly in sequence
uint8_t* g_ahead;
uint32_t g_seq_next = ~0u;   // the sector after the last request: only a request continuing it reads far ahead
LightLock g_ahead_lock = 1;
}  // namespace
extern "C" int k3ds_io_files(char* b, int cap) {
    int n = 0;
    for (int r = 0; r < 6 && n < cap - 100; ++r) {
        IoFile* best = nullptr;
        for (auto& f : g_iof) if (f.reads && (!best || f.us > best->us)) best = &f;
        if (!best) break;
        n += snprintf(b + n, size_t(cap - n), " io %-39s %4lu KiB %4lu reads %3lu opens %5lu ms\n", best->name,
                      (unsigned long)(best->bytes >> 10), (unsigned long)best->reads, (unsigned long)best->opens,
                      (unsigned long)(best->us / 1000));
        best->reads = 0;
    }
    memset(g_iof, 0, sizeof g_iof);
    return n;
}
extern "C" void k3ds_io_stats(uint32_t* reads, uint32_t* bytes, uint32_t* us) {
    *reads = g_io_reads; *bytes = g_io_bytes; *us = uint32_t(g_io_us);
    g_io_reads = g_io_bytes = 0; g_io_us = 0;
}
// Small reads go through a block cache in linear memory: 64 blocks of 64 KiB (32 sectors, aligned to the track's
// start), least recently used out. The room start reads the texture pack and resident.bin in small pieces, hundreds
// of times every few seconds, much of it again and again; every SD read costs tens of milliseconds on the console.
// A miss that continues the previous request (sequential) fetches 8 blocks in one SD read.
constexpr uint32_t kBlock = 8, kBlocks = 80, kRun = 8;   // v77: sequential misses (cutscene movie) fetch 8 blocks = 128 KiB in one SD call
struct Block { uint32_t lba; uint32_t used; uint8_t* data; };
Block g_blk[kBlocks];
uint32_t g_tick;
Block* find_block(uint32_t base) {
    for (auto& b : g_blk) if (b.data && b.lba == base) { b.used = ++g_tick; return &b; }
    return nullptr;
}
Block* victim() {
    Block* v = &g_blk[0];
    for (auto& b : g_blk) if (b.used < v->used) v = &b;
    return v;
}
int k3ds_disc_read(uint32_t lba, uint32_t count, void* dst) {
    if (count >= kAhead / 2) return disc_read_direct(lba, count, dst);
    // Readers run above the game tasks until done (no time slicing between equal priorities on the 3DS).
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio > 0x2a) svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2a);
    struct Restore { s32 p; ~Restore() { if (p > 0x2a) svcSetThreadPriority(CUR_THREAD_HANDLE, p); } } restore{prio};
    LightLock_Lock(&g_ahead_lock);
    if (!g_ahead) {
        g_ahead = static_cast<uint8_t*>(linearAlloc(kAhead * 2048));
        for (auto& b : g_blk) { b.data = static_cast<uint8_t*>(linearAlloc(kBlock * 2048)); b.lba = ~0u; b.used = 0; }
    }
    if (!g_ahead || !g_blk[kBlocks - 1].data) { LightLock_Unlock(&g_ahead_lock); return disc_read_direct(lba, count, dst); }
    uint8_t* out = static_cast<uint8_t*>(dst);
    for (uint32_t i = 0; i < count;) {
        const uint32_t l = lba + i;
        const Track* t = track_of(l);
        if (!t) { LightLock_Unlock(&g_ahead_lock); return -1; }
        const uint32_t base = t->lba + ((l - t->lba) & ~(kBlock - 1));
        Block* b = find_block(base);
        if (!b) {
            const bool seq = l == g_seq_next || (l > g_seq_next && l - g_seq_next < kBlock);
            uint32_t nblk = seq ? kRun : 1;
            uint32_t n = nblk * kBlock;
            if (base + n > t->lba + t->sectors) n = t->lba + t->sectors - base;
            if (disc_read_direct(base, n, g_ahead) < 0) { LightLock_Unlock(&g_ahead_lock); return -1; }
            for (uint32_t k = 0; k * kBlock < n; ++k) {
                const uint32_t bl = base + k * kBlock;
                Block* d = find_block(bl);
                if (!d) { d = victim(); d->lba = bl; }
                d->used = ++g_tick;
                const uint32_t m = n - k * kBlock < kBlock ? n - k * kBlock : kBlock;
                memcpy(d->data, g_ahead + k * kBlock * 2048, m * 2048);
                if (m < kBlock) memset(d->data + m * 2048, 0, (kBlock - m) * 2048);
            }
            b = find_block(base);
            if (!b) { LightLock_Unlock(&g_ahead_lock); return -1; }
        }
        uint32_t take = base + kBlock - l;
        if (take > count - i) take = count - i;
        memcpy(out + i * 2048, b->data + (l - base) * 2048, take * 2048);
        i += take;
    }
    g_seq_next = lba + count;
    LightLock_Unlock(&g_ahead_lock);
    return 0;
}
namespace {
int disc_read_direct(uint32_t lba, uint32_t count, void* dst) {
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio > 0x2a) svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2a);
    struct Restore { s32 p; ~Restore() { if (p > 0x2a) svcSetThreadPriority(CUR_THREAD_HANDLE, p); } } restore{prio};
    const uint64_t io_t0 = k3ds_us();
    ++g_io_reads; g_io_bytes += count * 2048;
    struct IoTime { uint64_t t0; ~IoTime() { g_io_us += k3ds_us() - t0; } } io_time{io_t0};
    uint8_t* out = static_cast<uint8_t*>(dst);
    LightLock_Lock(&g_disc_lock);
    while (count) {
        const Track* t = track_of(lba);
        if (!t || !t->f) { LightLock_Unlock(&g_disc_lock); return -1; }
        uint32_t n = count;
        if (lba + n > t->lba + t->sectors) n = t->lba + t->sectors - lba;
        const uint64_t at = uint64_t(lba - t->lba) * t->sector_size;
        if (t->sector_size == 2048) {
            if (sd_read_at(t->f, at, out, size_t(n) * 2048) != long(n) * 2048) { LightLock_Unlock(&g_disc_lock); return -1; }
        } else {
            const uint32_t data_off = t->sector_size == 2352 ? 16 : (t->sector_size == 2336 ? 8 : 0);
            for (uint32_t done = 0; done < n;) {
                const uint32_t k = n - done < uint32_t(kRawBuf) ? n - done : uint32_t(kRawBuf);
                if (sd_read_at(t->f, at + uint64_t(done) * t->sector_size, g_raw, size_t(k) * t->sector_size) !=
                    long(k) * long(t->sector_size)) { LightLock_Unlock(&g_disc_lock); return -1; }
                for (uint32_t i = 0; i < k; ++i) memcpy(out + (done + i) * 2048, g_raw + i * t->sector_size + data_off, 2048);
                done += k;
            }
        }
        out += n * 2048; lba += n; count -= n;
    }
    LightLock_Unlock(&g_disc_lock);
    return 0;
}
}  // namespace

// --------------------------------------------------------------------------------------------- KOS fs API
file_t fs_open(const char* fn, int mode) {
    if (!fn) return -1;
    if (!strncmp(fn, "/cd/", 4) || !strcmp(fn, "/cd")) {
        if (!g_disc_ok) return -1;
        if ((mode & O_MODE_MASK) != O_RDONLY && !(mode & O_DIR)) return -1;
        Entry e;
        if (!lookup(fn + 3, &e)) return -1;
        if (bool(mode & O_DIR) != e.dir) return -1;
        const file_t h = new_handle();
        if (h < 0) return -1;
        g_h[h].dir = e.dir; g_h[h].lba = e.lba; g_h[h].size = e.size;
        {
            const size_t n = strlen(fn);
            snprintf(g_h[h].name, sizeof g_h[h].name, "%s", n > 39 ? fn + n - 39 : fn);
            if (!e.dir) ++iofile(g_h[h].name)->opens;
        }
        return h;
    }
    // Anything else (/pc, /vmu ...): files under sdmc:/re4dc/<first component>/...
    char p[256];
    snprintf(p, sizeof p, "%s%s", kSdRoot, fn);
    const int acc = mode & O_MODE_MASK;
    int m = SD_READ;
    if (acc == O_WRONLY) m = SD_WRITE | SD_CREATE | ((mode & O_APPEND) ? 0 : SD_TRUNC);
    else if (acc == O_RDWR) m = SD_READ | SD_WRITE | ((mode & O_TRUNC) ? SD_CREATE | SD_TRUNC : 0);
    if (mode & O_DIR) return -1;
    SdFile* f = sd_open(p, m);
    if (!f) return -1;
    const file_t h = new_handle();
    if (h < 0) { sd_close(f); return -1; }
    g_h[h].host = f;
    g_h[h].hpos = (mode & O_APPEND) ? sd_size(f) : 0;
    return h;
}

int fs_close(file_t h) {
    FileH* x = handle(h);
    if (!x) return -1;
    if (x->host) sd_close(x->host);
    free(x->map);
    x->used = false;
    return 0;
}

ssize_t fs_read(file_t h, void* buf, size_t cnt) {
    FileH* x = handle(h);
    if (!x || x->dir) return -1;
    if (x->host) { const long r = sd_read_at(x->host, x->hpos, buf, cnt); if (r > 0) x->hpos += uint64_t(r); return ssize_t(r); }
    if (x->pos >= x->size) return 0;
    if (cnt > x->size - x->pos) cnt = x->size - x->pos;
    const uint64_t io_t0 = k3ds_us();
    struct Account { FileH* x; size_t n; uint64_t t0; ~Account() { IoFile* f = iofile(x->name); f->bytes += uint32_t(n); ++f->reads; f->us += k3ds_us() - t0; } } account{x, cnt, io_t0};
    uint8_t* out = static_cast<uint8_t*>(buf);
    size_t done = 0;
    uint8_t sec[2048];
    while (done < cnt) {
        const uint32_t lba = x->lba + x->pos / 2048, in = x->pos % 2048;
        if (in == 0 && cnt - done >= 2048) {
            const uint32_t n = uint32_t((cnt - done) / 2048);
            if (k3ds_disc_read(lba, n, out + done) < 0) return done ? ssize_t(done) : -1;
            done += size_t(n) * 2048; x->pos += n * 2048;
        } else {
            if (k3ds_disc_read(lba, 1, sec) < 0) return done ? ssize_t(done) : -1;
            size_t k = 2048 - in;
            if (k > cnt - done) k = cnt - done;
            memcpy(out + done, sec + in, k);
            done += k; x->pos += uint32_t(k);
        }
    }
    return ssize_t(done);
}

ssize_t fs_write(file_t h, const void* buf, size_t cnt) {
    FileH* x = handle(h);
    if (!x || !x->host) return -1;
    const long r = sd_write_at(x->host, x->hpos, buf, cnt);
    if (r > 0) x->hpos += uint64_t(r);
    return ssize_t(r);
}

off_t fs_seek(file_t h, off_t offset, int whence) {
    FileH* x = handle(h);
    if (!x) return -1;
    if (x->host) {
        const int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? int64_t(x->hpos) : int64_t(sd_size(x->host));
        x->hpos = uint64_t(base + offset < 0 ? 0 : base + offset);
        return off_t(x->hpos);
    }
    off_t p = whence == SEEK_SET ? offset : whence == SEEK_CUR ? off_t(x->pos) + offset : off_t(x->size) + offset;
    if (p < 0) p = 0;
    x->pos = uint32_t(p);
    return p;
}
off_t fs_tell(file_t h) {
    FileH* x = handle(h);
    if (!x) return -1;
    return x->host ? off_t(x->hpos) : off_t(x->pos);
}
ssize_t fs_total(file_t h) {
    FileH* x = handle(h);
    if (!x) return -1;
    if (x->host) return ssize_t(sd_size(x->host));
    return ssize_t(x->size);
}
void* fs_mmap(file_t h) {
    FileH* x = handle(h);
    if (!x) return nullptr;
    if (!x->map) {
        const ssize_t n = fs_total(h);
        x->map = static_cast<uint8_t*>(memalign(32, size_t(n) + 32));
        const off_t p = fs_tell(h);
        fs_seek(h, 0, SEEK_SET);
        if (!x->map) re4dc_log("fs_mmap: NO MEMORY for %ld bytes\n", long(n));
        if (!x->map || fs_read(h, x->map, size_t(n)) != n) { free(x->map); x->map = nullptr; }
        fs_seek(h, p, SEEK_SET);
    }
    return x->map;
}
const dirent_t* fs_readdir(file_t h) {
    FileH* x = handle(h);
    if (!x || !x->dir) return nullptr;
    const uint8_t* d = dir_data(x->lba, x->size);
    while (d && x->dir_off < x->size) {
        const uint32_t off = x->dir_off;
        const uint8_t rl = d[off];
        if (!rl) { x->dir_off = (off / 2048 + 1) * 2048; continue; }
        x->dir_off += rl;
        const uint8_t nl = d[off + 32];
        const char* nm = reinterpret_cast<const char*>(d + off + 33);
        if (nl == 1 && (nm[0] == 0 || nm[0] == 1)) continue;
        size_t k = nl;
        if (k >= 2 && nm[k - 2] == ';') k -= 2;
        if (k >= sizeof x->dent.name) k = sizeof x->dent.name - 1;
        memcpy(x->dent.name, nm, k); x->dent.name[k] = 0;
        x->dent.size = (d[off + 25] & 2) ? -1 : int(d[off + 10] | d[off + 11] << 8 | d[off + 12] << 16 | uint32_t(d[off + 13]) << 24);
        x->dent.attr = (d[off + 25] & 2) ? O_DIR : 0;
        x->dent.time = 0;
        return &x->dent;
    }
    return nullptr;
}
int fs_ioctl(file_t h, int cmd, ...) {
    (void)h;
    re4dc_log("kos3ds: fs_ioctl(%d, 0x%x) unsupported\n", h, cmd);
    errno = EINVAL;
    return -1;
}
int fs_complete(file_t, ssize_t* rv) { if (rv) *rv = 0; return 0; }
int fs_unlink(const char*) { return -1; }
int fs_mkdir(const char* fn) { char p[256]; snprintf(p, sizeof p, "%s%s", kSdRoot, fn); return sd_mkdir(p); }

// The disc driver's DMA counters (kos-804b319-cdrom-dma-done.patch): no DMA here.
unsigned re4dc_cdrom_stale_done, re4dc_cdrom_early_done;

}  // extern "C"
