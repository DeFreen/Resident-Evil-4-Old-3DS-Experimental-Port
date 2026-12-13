// kos3ds: SD card files through FS:USER directly (not newlib's stdio / libctru's sdmc devoptab).
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif
typedef struct SdFile SdFile;
enum { SD_READ = 1, SD_WRITE = 2, SD_CREATE = 4, SD_TRUNC = 8 };
SdFile* sd_open(const char* path, int mode);           // path: "/3ds/re4dc-3ds/..." (SD root relative)
void sd_close(SdFile* f);
long sd_read_at(SdFile* f, uint64_t off, void* dst, size_t n);
void sd_reserve(SdFile* f, uint64_t bytes);
long sd_write_at(SdFile* f, uint64_t off, const void* src, size_t n);
uint64_t sd_size(SdFile* f);
int sd_mkdir(const char* path);
// directory listing: calls fn(name, is_dir, size, user) per entry
int sd_list(const char* path, void (*fn)(const char* name, int is_dir, uint64_t size, void* user), void* user);
#ifdef __cplusplus
}
#endif
