// cpm_disk.c — CP/M disk emulation (multi-drive)
// z80neo — TurBoss 2026
#include "cpm_disk.h"
#include <stdio.h>
#include <string.h>
#include <pico/stdlib.h>
#include "ff.h"
#include "memory.h"

#ifndef SD_DIAG
#define SD_DIAG 1        /* boot-time SD timing + disk read/hit counters */
#endif

#define CMD_IDLE   0x00
#define CMD_READ   0x10
#define CMD_WRITE  0x11

typedef struct {
    FIL      file;
    bool     ready;
    uint32_t img_size;
    uint8_t  track;
    uint8_t  sector;
    uint8_t  buf[CPM_SEC_SIZE];
    uint8_t  idx;
    uint8_t  cmd;
    uint8_t  error;
} cpm_drive_t;

static FATFS       cpm_fs;
static cpm_drive_t cpm[CPM_DRIVES];
static uint8_t     cpm_cur = 0;
static uint16_t    cpm_dma = 0;     /* Z80 address for the DMA commands */
static uint8_t     cpm_sectors_per_track = CPM_SECTORS;

// Sector cache.  CP/M recomputes a drive's directory checksum by reading the
// whole 4 KB directory (32 x 128 B sectors) before a directory operation, so a
// simple DIR() issues thousands of sector reads of the same 32 sectors.  The
// cache must hold that working set or it has a 0% hit rate: 64 entries covers
// two drives' directories (64 x 132 B = 8.25 KB of SRAM).
//
// Set CPM_CACHE_ENABLE to 0 to build without it (A/B measurement).
#define CPM_CACHE_ENABLE 1
#define CPM_CACHE_N    64
#define CPM_CACHE_NONE 0xFFFFFFFFu

typedef struct {
    uint32_t key;
    uint8_t  data[CPM_SEC_SIZE];
} cpm_cache_t;

static cpm_cache_t cpm_cache[CPM_CACHE_N];
static uint8_t     cpm_cache_next;


static uint32_t cache_key(uint8_t drive, uint8_t track, uint8_t sector) {
    return ((uint32_t)drive << 16) | ((uint32_t)track << 8) | sector;
}

static void cache_clear(void) {
    for (uint8_t i = 0; i < CPM_CACHE_N; i++)
        cpm_cache[i].key = CPM_CACHE_NONE;
    cpm_cache_next = 0;
}

static bool cache_get(uint32_t key, uint8_t *dst) {
#if !CPM_CACHE_ENABLE
    (void)key;
    (void)dst;
    return false;
#else
    for (uint8_t i = 0; i < CPM_CACHE_N; i++) {
        if (cpm_cache[i].key == key) {
            memcpy(dst, cpm_cache[i].data, CPM_SEC_SIZE);
            return true;
        }
    }
    return false;
#endif
}

static void cache_put(uint32_t key, const uint8_t *src) {
#if !CPM_CACHE_ENABLE
    (void)key;
    (void)src;
#else
    cpm_cache_t *e = &cpm_cache[cpm_cache_next++ & (CPM_CACHE_N - 1)];
    memcpy(e->data, src, CPM_SEC_SIZE);
    e->key = key;
#endif
}

static void cache_drop(uint32_t key) {
    for (uint8_t i = 0; i < CPM_CACHE_N; i++)
        if (cpm_cache[i].key == key)
            cpm_cache[i].key = CPM_CACHE_NONE;
}

// Images are CPMDISK0.IMG (A:) .. CPMDISK3.IMG (D:).
static void drive_name(uint8_t d, char *out, size_t n) {
    snprintf(out, n, "CPMDISK%u.IMG", (unsigned)d);
}

static uint32_t sector_to_offset(uint8_t track, uint8_t sector) {
    return ((uint32_t)track * cpm_sectors_per_track + sector) * CPM_SEC_SIZE;
}

static bool seek_to_sector(cpm_drive_t *dr, uint8_t track, uint8_t sector) {
    uint32_t off = sector_to_offset(track, sector);
    if (off >= dr->img_size) { dr->error = 1; return false; }
    if (f_lseek(&dr->file, off) != FR_OK) { dr->error = 1; return false; }
    dr->error = 0;
    return true;
}

bool cpm_disk_init(void) {
    FRESULT fr;
    FILINFO fi;
    uint8_t mounted = 0;

    fr = f_mount(&cpm_fs, "0:", 1);
    if (fr != FR_OK) return false;
    cache_clear();

    for (uint8_t d = 0; d < CPM_DRIVES; d++) {
        cpm_drive_t *dr = &cpm[d];
        char name[16];
        memset(dr, 0, sizeof(*dr));
        drive_name(d, name, sizeof(name));
        if (f_stat(name, &fi) != FR_OK) continue;
        if (fi.fsize == 0 || fi.fsize > CPM_IMAGE_MAX_SIZE) continue;
        fr = f_open(&dr->file, name, FA_READ | FA_WRITE);
        if (fr != FR_OK) fr = f_open(&dr->file, name, FA_READ);
        if (fr != FR_OK) continue;
        dr->img_size = fi.fsize;
        dr->ready    = true;
        dr->cmd      = CMD_IDLE;
        mounted++;
    }
    // Keep the live selection: this runs while CP/M is using the disk
    // (FILE_REMOUNT_CPM, OLED Files page) and the BDOS will not re-send the
    // drive until it changes.  Falling back to A: silently redirects I/O.
    if (cpm_cur >= CPM_DRIVES || !cpm[cpm_cur].ready)
        cpm_cur = 0;
    return mounted > 0;
}

uint8_t cpm_disk_count(void) {
    uint8_t n = 0;
    for (uint8_t d = 0; d < CPM_DRIVES; d++)
        if (cpm[d].ready) n++;
    return n;
}

void cpm_disk_state(uint8_t *drive, uint8_t *track, uint8_t *sector) {
    if (drive)  *drive  = cpm_cur;
    if (track)  *track  = cpm[cpm_cur].track;
    if (sector) *sector = cpm[cpm_cur].sector;
}

void cpm_disk_write_port(uint8_t port, uint8_t data) {
    if (port == CPM_DRIVE_PORT) {
        if (data < CPM_DRIVES) cpm_cur = data;
        return;
    }

    cpm_drive_t *dr = &cpm[cpm_cur];
    if (!dr->ready) return;

    switch (port) {
    case 0xE1: dr->track = data; break;
    case 0xE2: dr->sector = data; break;
    case 0xE4: cpm_dma = (uint16_t)((cpm_dma & 0xFF00) | data); break;
    case 0xE5: cpm_dma = (uint16_t)((cpm_dma & 0x00FF) | ((uint16_t)data << 8)); break;
    case 0xE0:
        if (dr->cmd == CMD_IDLE) {
            if (data == 0x00) {
                uint32_t key = cache_key(cpm_cur, dr->track, dr->sector);
                dr->cmd = CMD_READ; dr->idx = 0;
                if (cache_get(key, dr->buf)) {
                    dr->error = 0;
                } else if (seek_to_sector(dr, dr->track, dr->sector)) {
                    UINT br;
                    FRESULT r = f_read(&dr->file, dr->buf, CPM_SEC_SIZE, &br);
                    dr->error = (r == FR_OK && br == CPM_SEC_SIZE) ? 0 : 1;
                    if (!dr->error)
                        cache_put(key, dr->buf);
                }
                // A failed read leaves cmd = CMD_READ, but the Z80 aborts
                // without draining the 128 bytes, so nothing would ever clear
                // it: every later command byte was ignored and the drive stayed
                // dead until a re-init.
                if (dr->error)
                    dr->cmd = CMD_IDLE;
            } else if (data == 0x01) {
                cache_drop(cache_key(cpm_cur, dr->track, dr->sector));
                dr->cmd = CMD_WRITE; dr->idx = 0; dr->error = 0;
            } else if (data == 0x02) {
                // Read the sector and copy it straight into Z80 RAM.  The
                // streamed command costs 128 WAIT-stalled port reads (~2.3 ms
                // at 3 us settles); this costs the ARM copy instead.
                uint32_t key = cache_key(cpm_cur, dr->track, dr->sector);
                dr->cmd = CMD_IDLE;
                dr->idx = CPM_SEC_SIZE;
                if (cache_get(key, dr->buf)) {
                    dr->error = 0;
                } else if (seek_to_sector(dr, dr->track, dr->sector)) {
                    UINT br;
                    FRESULT r = f_read(&dr->file, dr->buf, CPM_SEC_SIZE, &br);
                    dr->error = (r == FR_OK && br == CPM_SEC_SIZE) ? 0 : 1;
                    if (!dr->error)
                        cache_put(key, dr->buf);
                }
                if (!dr->error)
                    for (uint16_t i = 0; i < CPM_SEC_SIZE; i++)
                        mmu_write((uint16_t)(cpm_dma + i), dr->buf[i]);
            } else if (data == 0x03) {
                // Write the sector from Z80 RAM.
                uint32_t key = cache_key(cpm_cur, dr->track, dr->sector);
                dr->cmd = CMD_IDLE;
                dr->idx = CPM_SEC_SIZE;
                cache_drop(key);
                for (uint16_t i = 0; i < CPM_SEC_SIZE; i++)
                    dr->buf[i] = mmu_read((uint16_t)(cpm_dma + i));
                if (seek_to_sector(dr, dr->track, dr->sector)) {
                    UINT bw;
                    FRESULT r = f_write(&dr->file, dr->buf, CPM_SEC_SIZE, &bw);
                    dr->error = (r == FR_OK && bw == CPM_SEC_SIZE) ? 0 : 1;
                    if (!dr->error)
                        f_sync(&dr->file);
                } else {
                    dr->error = 1;
                }
            }
        } else if (dr->cmd == CMD_WRITE) {
            if (dr->idx < CPM_SEC_SIZE) dr->buf[dr->idx++] = data;
            if (dr->idx >= CPM_SEC_SIZE) {
                if (seek_to_sector(dr, dr->track, dr->sector)) {
                    UINT bw; FRESULT r = f_write(&dr->file, dr->buf, CPM_SEC_SIZE, &bw);
                    dr->error = (r == FR_OK && bw == CPM_SEC_SIZE) ? 0 : 1;
                    if (!dr->error) f_sync(&dr->file);
                } else { dr->error = 1; }
                dr->cmd = CMD_IDLE;
            }
        }
        break;
    }
}

uint8_t cpm_disk_read_port(uint8_t port) {
    cpm_drive_t *dr = &cpm[cpm_cur];
    if (!dr->ready) return 0xFF;
    if (port == 0xE2) return dr->error;
    if (port == 0xE0) {
        if (dr->cmd == CMD_READ && dr->idx < CPM_SEC_SIZE) {
            uint8_t b = dr->buf[dr->idx++];
            if (dr->idx >= CPM_SEC_SIZE) dr->cmd = CMD_IDLE;
            return b;
        }
        return 0;
    }
    return 0;
}
