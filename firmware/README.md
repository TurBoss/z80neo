# z80neo firmware

Firmware for the **z80neo**: an Olimex **RP2350-PICO2-BB48** (RP2350**B**,
48-GPIO package, 16 MB flash) that acts as the RAM, ROM and all I/O for a real
**Zilog Z0840004** (NMOS Z80). There is no software Z80 emulator here — the
Pico captures the Z80 bus cycle-by-cycle through PIO and services it, stalling
the Z80 with `WAIT`.

The firmware also emulates the console UART, an MMU, a 15-drive CP/M sector
disk, a second UART (SIO channel B), a Standard MIDI File player, an SSD1306
status display with an ADC keypad menu.

## Hardware

| Part | Detail |
|------|--------|
| CPU | Zilog **Z0840004** (NMOS Z80, 4 MHz rated) |
| Host | Olimex **RP2350-PICO2-BB48** (RP2350B, 48 GPIOs, 16 MB flash) |
| Z80 clock | PIO on **GPIO32** (`GPIO_PWM_SIG`) |
| Z80 reset | **GPIO33** (`RESET_OUT`, active low) |
| Console | UART0, 1152000 8N1, **GPIO0 (TX) / GPIO1 (RX)** |
| Second UART | UART1 on **GPIO38 (TX) / GPIO39 (RX)** |
| SD card | SPI1: CS 9, SCK 10, MOSI 11, MISO 24 |
| Status display | SSD1306 over I2C1: SDA 2, SCL 3 |
| ADC keypad | **GPIO40** |
| Z80 bus | D0-D7/A0-A15 on GPIO12-19 through the SEL mux, control on GPIO20-23 |
| Mux/dir | `SEL1/SEL2/SEL3` GPIO26/27/28, `DIR1/DIR2/DIR3` GPIO31/30/29 |

The board header lives in `boards/z80neo_bb48.h`. **Build with
`PICO_BOARD=z80neo_bb48`, never `pico2`** — `pico2` is the RP2350A (30 GPIOs),
so GPIO30-47 (clock, reset, keypad) are silently disabled. `main.c` has an
`#error` guard for the wrong package.

## How it works

### Bus capture (PIO)

`src/z80bus_pio.pio` + `src/z80bus_pio.c`. Two PIO0 state machines watch
`MREQ` (SM0) and `IORQ` (SM1). When a cycle starts the SM asserts `WAIT`,
pushes a snapshot to the RX FIFO and blocks on `PULL`. The ARM services the
cycle from the main loop (`z80bus_pio_poll()`), reads the address/data through
the `SEL` mux, then writes the FIFO to release `WAIT`. Because the Z80 is
stalled for the whole service time, timing is frequency-independent (just
slow).

`WAIT` is a **shared open-drain net** driven by both SMs (GPIO5 and GPIO4,
wired to the same Z80 pin), so the two SMs can never fight. Do not make it
push-pull.

### Memory / MMU

`src/memory.c`. Four 16 KB banks (`ram[20][16384]`) behind a 4-page MMU
selected on ports `0xF0`-`0xF3`; PSRAM (8 MB at CS GPIO8) extends the banks.
The `0x0000` opcode byte is write-protected after boot.

### I/O ports

Handled by `io_read_port()` / `io_write_port()` in `memory.c`:

| Port(s) | Function |
|---------|----------|
| `0x80` / `0x83` | console data (UART0) |
| `0x81` | console status (bit0 RX, bit1 TX) |
| `0x90` / `0x91` | UART1 data / status |
| `0x92` / `0x93` | UART1 baud code / line format config |
| `0xA0`-`0xA7` | SD-card file API (command, name, data, seek/size) |
| `0xD1` | I2C EEPROM emulation |
| `0xE0`-`0xE3` | CP/M disk (data/command, track, sector/status, drive select) |
| `0xF0`-`0xF3` | MMU page select |

### Clock

`src/z80clock.pio` generates the Z80 clock on GPIO32. The **frequency is a
firmware constant** (`CPU_SPEED` in `main.c`, currently **576 kHz**); the
`Z80NEO.INI` `Z80_KHZ` key is no longer read. `Z80_DUTY` (5..95 %) is still
configurable. The period is the SM clock divider and the high/low split is a
pair of X/Y loop counts, so frequency and duty are independent.

The validated board limit is about **576 kHz**: the serial echo diagnostic
passes from 128 kHz up to 1 MHz, but the memory-cycle-timeout rate stays at the
128 kHz baseline only through 576 kHz and then rises sharply (608 kHz ≈ 3.5×).
The *effective* throughput is capped by the per-access bus service time
(~9.6 µs), not by the clock.

### Bus settle times

`BUS_DATA/ADDR_LO/ADDR_HI/IO_PORT_SETTLE_US` in `z80bus_pio.c` are all **3 µs**
on the current board (validated). They dominate throughput and are hidden
behind `WAIT`. 1/1/2/2 µs was marginal on this board (address-mux slewing
caused a previous-address fetch and a `^@` flood). Raise `DATA` first if
data-bit errors appear, then the address/IO values.

### Console and SD file API

UART0 RX is polled. The firmware suppresses terminal local echo by dropping RX
bytes that match a recently transmitted byte within ~30 ms. Program images are
Intel HEX (`.hex` and `.ihx`), loaded at boot into the banks.

The SD file API (`src/fileio.c`) lets Z80 programs browse the card, list
directories (`FILE_ST_DIR` flag), open/read/seek files, and stream MIDI
records. Because the file API and the CP/M disk layer share one FatFS volume,
`FILE_REMOUNT_CPM` (command 9) hands the volume back and re-opens the CP/M
images.

### CP/M disk and Fuzix

`src/cpm_disk.c` emulates 15 sector disks (`CPMDISK0.IMG` … `CPMDISK14.IMG`,
drives A:–O:) on ports `0xE0`-`0xE3`. Geometry is 254 tracks × 26 sectors ×
128 bytes, 2 KB blocks, 128 directory entries, 2 reserved tracks — it must
match `diskdefs` and the BIOS DPB. `src/fuzix_disk.c` serves the Fuzix block
device instead when Fuzix mode is auto-detected (raw `disk.img` MBR or
`FUZIX.IMG`). The Fuzix kernel is built into the firmware
(`src/fuzix_builtin.c`); no `fuzix.ihx` is loaded from the card.

The Fuzix block device supports both the original streamed commands
(`0x01`/`0x02` on `0xE7` + data port `0xE0`) and **DMA commands** (`0x03`/`0x04`
with the Z80 address on `0xE8`/`0xE9`). DMA copies the 512-byte sector through
the current MMU mapping with `mmu_read()`/`mmu_write()` while the Z80 is
stalled, so the kernel does not spend 512 port accesses per sector. A
four-sector read cache is kept in firmware RAM.

### MIDI player

`src/midi.c` parses Standard MIDI Files in the firmware and streams grouped
`(delay_ms, byte_count, raw MIDI bytes...)` records on port `0xA2`; the Z80
just waits and blits the bytes out UART1 at 31250 baud. Playback is scheduled
against an absolute clock (`time_us_64()`), so replay cost is measured and
absorbed rather than compensated by a tuned constant. The Z80-side delay loop
(in the z80neo software repository) is tuned for 576 kHz.

### Display / keys, recovery

`src/display.c` runs on core 1, drives the SSD1306 and the debounced ADC keypad
menu (the menu is the only local UI), and hosts the screensaver demos
(`src/screensaver.c`). Core 0 owns the bus loop and UARTs.

`src/hardfault.c` dumps the fault registers to UART0, then **recovers**: it
holds the Z80 in reset and reboots the Pico once `system_up` is set (a
boot-time fault halts safely). The fault count and last `pc`/`lr`/`cfsr` are
kept in `watchdog_hw->scratch[]` and logged at boot. A 5 s watchdog in the main
loop is a backstop against firmware hangs, and `vdp_xfer`'s SPI wait is bounded
so a dead VDP cannot freeze the Z80.

## Repository layout

```
firmware/
├── CMakeLists.txt
├── build.sh / upload.sh
├── boards/z80neo_bb48.h        RP2350B board header
├── debug/                      OpenOCD/GDB scripts
└── z80neo/
    ├── CMakeLists.txt
    ├── include/                public headers
    ├── src/
    │   ├── main.c              boot, clock, main loop
    │   ├── memory.c            RAM, MMU, I/O ports, UART, INI, HEX loader
    │   ├── z80bus_pio.[ch]     PIO bus capture + settle timings
    │   ├── z80bus_pio.pio      bus SM programs
    │   ├── z80clock.pio        Z80 clock generator
    │   ├── fileio.c            SD-card file API
    │   ├── cpm_disk.c          CP/M sector disks
    │   ├── fuzix_disk.c        Fuzix block device
    │   ├── midi.c              SMF parser / record stream
    │   ├── display.c           core-1 OLED + keypad menu
    │   ├── screensaver.c       idle demos
    │   └── hardfault.c         fault dump + recovery
    └── libs/pico_fatfs/        submodule (SD/FatFS)
```

## Build

Requires Raspberry Pi **pico-sdk 2.x**, `arm-none-eabi-gcc` and OpenOCD.
`build.sh` hard-codes local SDK paths — edit for your setup.

```sh
cd firmware
./build.sh      # cmake -B build -S . -DPICO_BOARD=z80neo_bb48 -DPSRAM_ENABLE=ON
                # cmake --build build --parallel 1
```

Output: `firmware/build/z80neo/z80neo.elf`.

Flash over CMSIS-DAP/OpenOCD:

```sh
cd firmware
./upload.sh     # openocd ... program build/z80neo/z80neo.elf verify reset exit
```

Debug (starts OpenOCD + GDB):

```sh
cd firmware
./debug/debug.sh          # standard: halts at main
./debug/debug.sh serial   # serial-tracing breakpoints
```

There is no unit-test framework: verify by flashing and watching UART0
(1152000 8N1) plus the OLED. `tools/z80_boot_sim.py` (in the z80neo
project) is an offline Z80/CP/M simulator.

## `Z80NEO.INI` (optional legacy overrides)

The default firmware boots from **code defaults** and does not read
`Z80NEO.INI`.  It auto-detects a raw Fuzix `disk.img` card (MBR type
`0x7E`/`0x7F`), then a FAT `FUZIX.IMG` (built-in kernel), then a FAT
`cpmz80neo.hex` (CP/M), otherwise the OLED menu.  Build with
`-DZ80NEO_USE_INI=1` (CMake `Z80NEO_USE_INI=ON`) to restore the overrides
below.  The defaults match the shipped sample.

Preferred format is named `KEY=VALUE` (also `KEY:VALUE` or whitespace; keys are
case-insensitive; `#`/`;` comments; order-independent; unknown keys ignored).
The old positional layout is still accepted as a fallback.

| Key | Meaning |
|-----|---------|
| `MACHINE` | machine name |
| `CANCEL2`, `CANCEL`, `OK`, `BACK`, `DOWN`, `UP` | ADC keypad thresholds (3 hex digits) |
| `PROG1`..`PROG4` | program filenames; only `PROG1` is loaded at boot |
| `DEBUG` | `1` = hold in a busy loop at boot |
| `FUZIX` | full-RAM load + hardware `/INT`; kernel is built into Pico flash |
| `BAUD` | UART0 console baud (default 1152000) |
| `UART1_BAUD`, `UART1_FORMAT` | second UART (e.g. `115200` / `8N1`) |
| `Z80_DUTY` | Z80 clock HIGH-time duty %, 5..95 (default 50) |
| `MIDI_GROUP_X10`, `MIDI_BYTE_X10` | optional MIDI speed trim (tenths of a ms) |
| `SCREENSAVER`, `SS_MODE`, `SS_IDLE` | idle OLED screensaver |

`Z80_KHZ` is no longer read: the clock frequency is the `CPU_SPEED` constant.

## Gotchas

- The PIO `WAIT` instruction is broken in this SDK's `pioasm`; the bus SM uses
  `JMP PIN` polling instead. Do not "simplify" it.
- RP2350B PIO instances address only 32 pins (0-31 or 16-47). Call
  `pio_set_gpio_base(pio, 16)` before `pio_add_program`/`pio_sm_init` for any
  pin ≥ 32 (the clock on GPIO32), or the SM drives the wrong pin.
- Build for `z80neo_bb48` (RP2350B); `pico2` silently disables GPIO30-47.
- `PICO_USE_GPIO_COPROCESSOR=0` is required: the RP2350 GPIO coprocessor
  (`mcr p0`) hard-faults on this SDK/core combination.
- The NMOS Z80 clock input wants a ~5 V swing; the board buffers GPIO32.
