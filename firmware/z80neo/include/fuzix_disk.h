// fuzix_disk.h — raw 512-byte LBA block device for Fuzix
// z80neo — TurBoss 2026
#ifndef FUZIX_DISK_H
#define FUZIX_DISK_H

#include <stdbool.h>
#include <stdint.h>

// True when the SD is a dedicated raw Fuzix disk (no FAT).
extern bool fuzix_raw_mode;

// Fuzix root image in Pico flash, copied to PSRAM at boot.
#define FUZIX_FLASH_OFFSET  (1u * 1024u * 1024u)
#define FUZIX_IMAGE_BYTES   (7u * 1024u * 1024u)
#define FUZIX_PSRAM_OFFSET  (64u * 1024u)

bool fuzix_flash_probe(void);
void fuzix_disk_tick(void);

// Open FUZIX.IMG (FAT) or the raw SD, and prepare the 512-byte LBA interface.
bool fuzix_disk_init(void);

// Port handlers, called from the IORQ path when fuzix_mode is set.
uint8_t fuzix_disk_read_port(uint8_t port);
void    fuzix_disk_write_port(uint8_t port, uint8_t data);

#endif
