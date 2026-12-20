/**
 * @file xprs_fopen.c
 * @brief Every fopen() gets a small stdio buffer, not one block of the disk.
 *
 * newlib sizes a FILE's buffer from fstat()'s st_blksize on its first read or
 * write, and esp_littlefs reports its erase block there: 4096 bytes. So every
 * file opened on LittleFS took a 4 KB malloc, two of them for as long as the
 * index keeps its segments open, and one more for each file an index query or
 * the housekeeping pass opens. On the ESP32-C3 (no PSRAM) with WiFi and
 * Bluetooth up, a contiguous 4 KB block is often not there: 110 of 118 failed
 * allocations in one hour on a router-linked C3 were exactly 4096 bytes, all
 * from index queries and housekeeping (2026-12-20).
 *
 * LittleFS caches below stdio already (CONFIG_LITTLEFS_CACHE_SIZE), so a
 * second 4 KB copy above it buys nothing. A read or write larger than the
 * buffer goes straight to the file, so serving a file in big pieces is not
 * slowed by a small buffer.
 *
 * Linked as `-Wl,--wrap=fopen` (CMakeLists.txt), so every fopen() in every
 * component is covered without touching its call. The host tests do not link
 * this file and keep the C library's own fopen().
 */
#include <stdio.h>
#include <sys/stat.h>

#define XPRS_FOPEN_BUF 512

FILE *__real_fopen(const char *path, const char *mode);

FILE *__wrap_fopen(const char *path, const char *mode)
{
    FILE *f = __real_fopen(path, mode);
    if (!f) return NULL;
    // Only where the C library would have taken more: an SD card's FAT or a
    // device keeps whatever it reports.
    struct stat st;
    if (fstat(fileno(f), &st) == 0 && st.st_blksize > 2 * XPRS_FOPEN_BUF) {
        setvbuf(f, NULL, _IOFBF, XPRS_FOPEN_BUF);
    }
    return f;
}
