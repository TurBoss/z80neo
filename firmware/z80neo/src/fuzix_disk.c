// fuzix_disk.c — 512-byte LBA block device for Fuzix
//
// Prefers a 7 MB Fuzix image in Pico flash: it is copied to PSRAM at boot and
// served from RAM, with dirty 4 KB blocks written back to flash when idle.
// Without a flash image it exposes FUZIX.IMG on the SD card, or the raw SD
// when the card itself is a Fuzix disk.img.  The Z80 side sets a 24-bit LBA on
// ports 0xE4-0xE6, starts a transfer with a command on 0xE7 and either streams
// 512 bytes through 0xE0 or asks the firmware to copy the sector directly to
// Z80 RAM (0xE8/0xE9 = destination address).
//
// Port map (only active when fuzix_mode is set):
//   0xE0  W/R  data (streamed commands 0x01/0x02)
//   0xE4  W    LBA bits 0-7
//   0xE5  W    LBA bits 8-15
//   0xE6  W    LBA bits 16-23
//   0xE7  W    command: 0x01 read 512 (stream)
//                      0x02 write 512 (stream)
//                      0x03 read 512 into Z80 address (DMA)
//                      0x04 write 512 from Z80 address (DMA)
//   0xE7  R    status:  0x00 = ok, 0xFF = no device / error
//   0xE8  W    DMA address bits 0-7
//   0xE9  W    DMA address bits 8-15
//
// The DMA path removes 512 Z80 port accesses per sector: the RP2350 copies
// the sector through the current MMU mapping with mmu_read()/mmu_write().
// A small sector cache keeps fsck metadata rereads out of the SD path.
//
// z80neo — TurBoss 2026

#include "fuzix_disk.h"
#include "memory.h"
#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "diskio.h"
#include <hardware/flash.h>
#include <hardware/uart.h>
#include <pico/flash.h>
#include <pico/time.h>

#define FZ_SEC_SIZE   512
#define FZ_CMD_IDLE   0x00
#define FZ_CMD_READ   0x01
#define FZ_CMD_WRITE  0x02
#define FZ_CMD_READ_DMA  0x03
#define FZ_CMD_WRITE_DMA 0x04

#define FZ_CACHE_N    4

static FATFS   fz_fs;
static FIL     fz_file;
static bool    fz_ready = false;
static bool    fz_readonly = false;
bool           fuzix_raw_mode = false;
static uint8_t fz_buf[FZ_SEC_SIZE];
static uint32_t fz_lba = 0;
static uint16_t fz_idx = 0;
static uint8_t fz_cmd = FZ_CMD_IDLE;
static uint8_t fz_status = 0xFF;
static uint16_t fz_dma = 0;

static uint8_t fz_cache[FZ_CACHE_N][FZ_SEC_SIZE];
static uint32_t fz_cache_lba[FZ_CACHE_N];
static uint8_t fz_cache_valid;         /* bit per slot */
static uint8_t fz_cache_next;

/* PSRAM-resident root image copied from flash at boot. */
static uint8_t *fz_ram;
static bool fz_ram_mode;
static uint8_t fz_flash_buf[4096];
#define FZ_FLASH_BLOCK 4096u
#define FZ_FLASH_BLOCKS (FUZIX_IMAGE_BYTES / FZ_FLASH_BLOCK)
static uint8_t fz_dirty[FZ_FLASH_BLOCKS / 8];
static uint16_t fz_dirty_count;
static uint64_t fz_last_write;
#define FZ_FLUSH_IDLE_US 500000ull

static bool fz_flash_valid(void) {
    const uint8_t *mbr = (const uint8_t *)(XIP_BASE + FUZIX_FLASH_OFFSET);
    uint32_t start = (uint32_t)mbr[0x1BE + 8] |
                     ((uint32_t)mbr[0x1BE + 9] << 8) |
                     ((uint32_t)mbr[0x1BE + 10] << 16) |
                     ((uint32_t)mbr[0x1BE + 11] << 24);
    uint32_t len = (uint32_t)mbr[0x1BE + 12] |
                   ((uint32_t)mbr[0x1BE + 13] << 8) |
                   ((uint32_t)mbr[0x1BE + 14] << 16) |
                   ((uint32_t)mbr[0x1BE + 15] << 24);

    if (mbr[510] != 0x55 || mbr[511] != 0xAA)
        return false;
    if (mbr[0x1BE + 4] != 0x7E)
        return false;
    if (start != 2048 || len == 0 || len > (FUZIX_IMAGE_BYTES / FZ_SEC_SIZE) - 2048)
        return false;
    return true;
}

bool fuzix_flash_probe(void) {
    if (!fz_flash_valid())
        return false;
    fuzix_mode = true;
    fuzix_flash_mode = true;
    fuzix_raw_mode = false;
    strcpy(BANK_PROG[0], "builtin");
    return true;
}

static void fz_dirty_mark(uint32_t lba) {
    uint32_t block = (lba * FZ_SEC_SIZE) / FZ_FLASH_BLOCK;
    uint8_t bit;

    if (block >= FZ_FLASH_BLOCKS)
        return;
    bit = (uint8_t)(1u << (block & 7));
    if (!(fz_dirty[block >> 3] & bit)) {
        fz_dirty[block >> 3] |= bit;
        fz_dirty_count++;
    }
    fz_last_write = time_us_64();
}

static void fz_flash_write_cb(void *param) {
    uint32_t off = (uint32_t)(uintptr_t)param;
    flash_range_erase(off, FZ_FLASH_BLOCK);
    flash_range_program(off, fz_flash_buf, FZ_FLASH_BLOCK);
}

static void fz_flush_dirty(void) {
    uint32_t i;

    for (i = 0; i < FZ_FLASH_BLOCKS && fz_dirty_count; i++) {
        uint8_t bit = (uint8_t)(1u << (i & 7));
        uint32_t off = FUZIX_FLASH_OFFSET + i * FZ_FLASH_BLOCK;

        if (!(fz_dirty[i >> 3] & bit))
            continue;
        memcpy(fz_flash_buf, fz_ram + i * FZ_FLASH_BLOCK, FZ_FLASH_BLOCK);
        if (flash_safe_execute(fz_flash_write_cb, (void *)(uintptr_t)off, 1000) != PICO_OK) {
            uart_puts(UART_ID, "Fuzix flash: write failed\r\n");
            fz_last_write = time_us_64();
            return;
        }
        fz_dirty[i >> 3] &= (uint8_t)~bit;
        fz_dirty_count--;
        return;
    }
}

void fuzix_disk_tick(void) {
    if (!fz_ram_mode || !fz_dirty_count)
        return;
    if ((time_us_64() - fz_last_write) < FZ_FLUSH_IDLE_US)
        return;
    fz_flush_dirty();
}

static bool fz_seek(void) {
    FSIZE_t off = (FSIZE_t)fz_lba * FZ_SEC_SIZE;
    return f_lseek(&fz_file, off) == FR_OK;
}

/* Error-only diagnostic on the shared console: an I/O failure otherwise
   surfaces to Fuzix as a bare "hda: I/O error" with no clue whether the
   lseek, the read or a short file is to blame. */
static void fz_fail(const char *what, FRESULT fr, UINT br) {
    char b[80];
    snprintf(b, sizeof(b), "\r\nFuzix disk: %s lba=%lu fr=%d br=%u\r\n",
             what, (unsigned long)fz_lba, (int)fr, (unsigned)br);
    uart_puts(UART_ID, b);
}

static void fz_cache_invalidate(uint32_t lba) {
    for (uint8_t i = 0; i < FZ_CACHE_N; i++) {
        if ((fz_cache_valid & (1u << i)) && fz_cache_lba[i] == lba)
            fz_cache_valid &= (uint8_t)~(1u << i);
    }
}

static void fz_cache_store(void) {
    uint8_t slot = fz_cache_next++ % FZ_CACHE_N;
    memcpy(fz_cache[slot], fz_buf, FZ_SEC_SIZE);
    fz_cache_lba[slot] = fz_lba;
    fz_cache_valid |= (uint8_t)(1u << slot);
}

/* Read fz_lba into fz_buf, using the sector cache when possible. */
static bool fz_read_sector(void) {
    UINT br = 0;
    FRESULT fr = FR_OK;
    bool ok = false;

    for (uint8_t i = 0; i < FZ_CACHE_N; i++) {
        if ((fz_cache_valid & (1u << i)) && fz_cache_lba[i] == fz_lba) {
            memcpy(fz_buf, fz_cache[i], FZ_SEC_SIZE);
            return true;
        }
    }

    if (fz_ram_mode) {
        uint32_t off = fz_lba * FZ_SEC_SIZE;
        if (off + FZ_SEC_SIZE > FUZIX_IMAGE_BYTES)
            return false;
        memcpy(fz_buf, fz_ram + off, FZ_SEC_SIZE);
        return true;
    }

    /* One retry: a card that fails the first access after idle otherwise
       turns into a fatal "hda: I/O error" at boot. */
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        if (fuzix_raw_mode) {
            ok = (disk_read(0, fz_buf, fz_lba, 1) == RES_OK);
            fr = ok ? FR_OK : FR_DISK_ERR;
            br = ok ? FZ_SEC_SIZE : 0;
        } else {
            if (!fz_seek()) {
                fr = FR_DISK_ERR;
                continue;
            }
            fr = f_read(&fz_file, fz_buf, FZ_SEC_SIZE, &br);
            ok = (fr == FR_OK && br == FZ_SEC_SIZE);
        }
    }
    if (!ok) {
        fz_fail("read failed", fr, br);
        return false;
    }
    fz_cache_store();
    return true;
}

static bool fz_write_sector(void) {
    UINT bw = 0;
    FRESULT fr = FR_OK;

    fz_cache_invalidate(fz_lba);

    if (fz_ram_mode) {
        uint32_t off = fz_lba * FZ_SEC_SIZE;
        if (off + FZ_SEC_SIZE > FUZIX_IMAGE_BYTES)
            return false;
        memcpy(fz_ram + off, fz_buf, FZ_SEC_SIZE);
        fz_dirty_mark(fz_lba);
        return true;
    }

    if (fuzix_raw_mode) {
        if (disk_write(0, fz_buf, fz_lba, 1) != RES_OK) {
            fz_fail("raw write failed", 0, 0);
            return false;
        }
        return true;
    }
    if (!fz_seek()) {
        fz_fail("write seek failed", 0, bw);
        return false;
    }
    if ((fr = f_write(&fz_file, fz_buf, FZ_SEC_SIZE, &bw)) != FR_OK ||
        bw != FZ_SEC_SIZE) {
        fz_fail("write failed", fr, bw);
        return false;
    }
    f_sync(&fz_file);
    return true;
}

bool fuzix_disk_init(void) {
    fz_ready = false;
    fz_readonly = false;
    fz_ram_mode = false;
    fz_dirty_count = 0;
    fz_cache_valid = 0;
    fz_cache_next = 0;
    if (fuzix_flash_mode) {
        uint32_t i;

        if (!psram_base || !fz_flash_valid())
            return false;
        fz_ram = psram_base + FUZIX_PSRAM_OFFSET;
        for (i = 0; i < FUZIX_IMAGE_BYTES; i += 4)
            *(uint32_t *)(fz_ram + i) =
                *(const uint32_t *)(XIP_BASE + FUZIX_FLASH_OFFSET + i);
        memset(fz_dirty, 0, sizeof(fz_dirty));
        fz_lba = 0;
        fz_idx = 0;
        fz_cmd = FZ_CMD_IDLE;
        fz_status = 0x00;
        fz_ram_mode = true;
        fz_ready = true;
        uart_puts(UART_ID, "Fuzix disk: PSRAM root from Pico flash\r\n");
        return true;
    }
    if (fuzix_raw_mode) {
        if (disk_initialize(0) != RES_OK) return false;
        fz_lba = 0;
        fz_idx = 0;
        fz_cmd = FZ_CMD_IDLE;
        fz_status = 0x00;
        fz_ready = true;
        uart_puts(UART_ID, "Fuzix disk: raw SD\r\n");
        return true;
    }
    if (f_mount(&fz_fs, "0:", 1) != FR_OK) return false;
    /* A write-protected card (or a read-only FAT mount) must still boot:
       only fall back to read-only if the read-write open fails. */
    if (f_open(&fz_file, "FUZIX.IMG", FA_READ | FA_WRITE) != FR_OK) {
        if (f_open(&fz_file, "FUZIX.IMG", FA_READ) != FR_OK) return false;
        fz_readonly = true;
    }
    fz_lba = 0;
    fz_idx = 0;
    fz_cmd = FZ_CMD_IDLE;
    fz_status = 0x00;
    fz_ready = true;
    {
        char b[72];
        snprintf(b, sizeof(b), "Fuzix disk: FUZIX.IMG %lu bytes%s\r\n",
                 (unsigned long)f_size(&fz_file),
                 fz_readonly ? " (read-only)" : "");
        uart_puts(UART_ID, b);
    }
    return true;
}

void fuzix_disk_write_port(uint8_t port, uint8_t data) {
    if (!fz_ready) { fz_status = 0xFF; return; }

    switch (port) {
    case 0xE4: fz_lba = (fz_lba & 0xFFFF00UL) | data; break;
    case 0xE5: fz_lba = (fz_lba & 0xFF00FFUL) | ((uint32_t)data << 8); break;
    case 0xE6: fz_lba = (fz_lba & 0x00FFFFUL) | ((uint32_t)data << 16); break;
    case 0xE8: fz_dma = (fz_dma & 0xFF00) | data; break;
    case 0xE9: fz_dma = (fz_dma & 0x00FF) | ((uint16_t)data << 8); break;

    case 0xE7:
        fz_idx = 0;
        if (data == FZ_CMD_READ) {
            if (fz_read_sector()) {
                fz_status = 0x00;
                fz_cmd = FZ_CMD_READ;
            } else {
                fz_status = 0xFF;
                fz_cmd = FZ_CMD_IDLE;
            }
        } else if (data == FZ_CMD_READ_DMA) {
            if (fz_read_sector()) {
                /* The Z80 is stalled inside the OUT that issued the command;
                   the current MMU mapping is still active. */
                for (uint16_t i = 0; i < FZ_SEC_SIZE; i++)
                    mmu_write((uint16_t)(fz_dma + i), fz_buf[i]);
                fz_status = 0x00;
            } else {
                fz_status = 0xFF;
            }
            fz_cmd = FZ_CMD_IDLE;
        } else if (data == FZ_CMD_WRITE_DMA) {
            if (fz_readonly) {
                fz_status = 0xFF;
                fz_cmd = FZ_CMD_IDLE;
                break;
            }
            for (uint16_t i = 0; i < FZ_SEC_SIZE; i++)
                fz_buf[i] = mmu_read((uint16_t)(fz_dma + i));
            fz_status = fz_write_sector() ? 0x00 : 0xFF;
            fz_cmd = FZ_CMD_IDLE;
        } else if (data == FZ_CMD_WRITE) {
            if (fz_readonly) {
                fz_status = 0xFF;
                fz_cmd = FZ_CMD_IDLE;
            } else {
                fz_status = 0x00;
                fz_cmd = FZ_CMD_WRITE;
            }
        } else {
            fz_cmd = FZ_CMD_IDLE;
        }
        break;

    case 0xE0:
        if (fz_cmd == FZ_CMD_WRITE) {
            if (fz_idx < FZ_SEC_SIZE) fz_buf[fz_idx++] = data;
            if (fz_idx >= FZ_SEC_SIZE) {
                fz_status = fz_write_sector() ? 0x00 : 0xFF;
                fz_cmd = FZ_CMD_IDLE;
            }
        }
        break;

    default:
        break;
    }
}

uint8_t fuzix_disk_read_port(uint8_t port) {
    if (!fz_ready && port == 0xE7) return 0xFF;
    switch (port) {
    case 0xE0:
        if (fz_cmd == FZ_CMD_READ && fz_idx < FZ_SEC_SIZE)
            return fz_buf[fz_idx++];
        return 0x00;
    case 0xE7:
        return fz_status;
    default:
        return 0x00;
    }
}
