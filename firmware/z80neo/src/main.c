// main.c
// Z80NEO Firmware
// TurBoss 2026

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Pico 2
#include <pico/binary_info.h>
#include <pico/multicore.h>
#include <pico/stdlib.h>
#include <pico/time.h>

// Pico hardware
#include <hardware/adc.h>
#include <hardware/clocks.h>
#include <hardware/gpio.h>
#include <hardware/i2c.h>
#include <hardware/irq.h>
#include <hardware/pwm.h>
#include <hardware/spi.h>
#include <hardware/uart.h>
#include <hardware/vreg.h>
#include <hardware/psram.h>
#include <hardware/watchdog.h>
#include <hardware/structs/watchdog.h>

// This firmware drives GPIO30-47 (RP2350B / BB48).  Building for the RP2350A
// (e.g. PICO_BOARD=pico2) caps NUM_BANK0_GPIOS at 30 and silently disables
// every gpio_*/PIO call above GPIO29.
#if defined(PICO_RP2350A) && PICO_RP2350A
#error "z80neo requires the RP2350B (48-GPIO) package: build with PICO_BOARD=z80neo_bb48"
#endif

// PIO clock generator (replaces PWM to free GPIO33/RESET)
#include "z80clock.pio.h"

// SD Card
#include "ff.h"
#include "tf_card.h"

// Screen
#include "ssd1306_i2c.h"

// Boot logo
#include "logo.h"
#include "bootlogo.h"

// Project modules
#include "display.h"
#include "cpm_disk.h"
#include "fuzix_disk.h"
#include "memory.h"
#include "midi.h"
#include "i2c_ee.h"
#include "z80bus_pio.h"

#ifndef SD_DIAG
#define SD_DIAG 1
#endif

#ifndef Z80_CLOCK_HZ
#define Z80_CLOCK_HZ 3500000.0f
#endif
float CPU_SPEED = Z80_CLOCK_HZ; // Z80 clock (PIO generator on GPIO32)
float CPU_DUTY  = 0.50f;        // Z80 clock HIGH-time fraction (0.05..0.95)

// Boot log: write the banner / boot diagnostics to the console UART.
static void boot_log(const char *s) {
    while (*s)
        uart_putc(UART_ID, *s++);
}

// Print the configured Z80 clock to the boot log (MHz + Hz).
static float clock_actual_hz;   /* what the generator really produces */
static uint32_t clock_prime_word;
static uint32_t clock_prog_off;

static void log_cpu_clock(void) {
    uint32_t want = (uint32_t)(CPU_SPEED + 0.5f);
    uint32_t got  = (uint32_t)(clock_actual_hz + 0.5f);
    char b[96];
    snprintf(b, sizeof(b),
             "Z80 clock: %lu Hz requested, %lu Hz actual (%lu%% duty)\r\n",
             (unsigned long)want, (unsigned long)got,
             (unsigned long)(CPU_DUTY * 100.0f + 0.5f));
    boot_log(b);
}

// Z80 clock SM state, kept at file scope so the generator can be re-applied
// while the Z80 is held in reset.
static PIO  clock_pio   = pio1;
static uint clock_sm    = 2;
static uint clock_off   = 0;
static bool clock_ready = false;

// Configure (or reconfigure) the Z80 clock generator on GPIO_PWM_SIG.
static void z80_clock_apply(void) {
    if (clock_ready)
        pio_sm_set_enabled(clock_pio, clock_sm, false);
    // PIO clock generator — clean 50% duty at any frequency.
    gpio_set_drive_strength(GPIO_PWM_SIG, GPIO_DRIVE_STRENGTH_12MA);
    gpio_set_slew_rate(GPIO_PWM_SIG, GPIO_SLEW_RATE_FAST);
    gpio_set_function(GPIO_PWM_SIG, GPIO_FUNC_PIO1);  // Z80 clock pin → PIO1
    // On RP2350B each PIO instance can only address 32 pins, either 0-31 or
    // 16-47.  Select the upper window when the clock pin is >= 32; this must
    // happen before pio_add_program/pio_sm_init (pio_sm_set_config does not set
    // the GPIO base for you), otherwise the SET base wraps and drives pin 0.
    pio_set_gpio_base(clock_pio, (GPIO_PWM_SIG >= 32) ? 16 : 0);
    if (!clock_ready) {
        clock_off = pio_add_program(clock_pio, &z80clock_program);
        clock_ready = true;
    }
    clock_prog_off = clock_off;
    z80clock_program_init(clock_pio, clock_sm, clock_off, CPU_SPEED, CPU_DUTY,
                          GPIO_PWM_SIG, &clock_actual_hz, &clock_prime_word);
    log_cpu_clock();
}

// Runtime CPU clock selection.  The Z80 selects a code by writing port 0xAC;
// the change is applied from the I/O handler while the Z80 is held in WAIT,
// so the clock can stop/reconfigure safely between bus cycles.
static const uint32_t z80_speed_codes[] = {
    128000, 192000, 256000, 384000, 512000, 576000, 640000,
    768000, 896000, 1000000, 1152000, 1500000, 2000000,
    2500000, 3000000, 3500000, 4000000,
};
#define Z80_SPEED_CODE_COUNT (sizeof(z80_speed_codes) / sizeof(z80_speed_codes[0]))
static uint8_t z80_speed_code = 15; // 3.5 MHz

void z80_clock_set_code(uint8_t code) {
    if (code >= Z80_SPEED_CODE_COUNT)
        code = Z80_SPEED_CODE_COUNT - 1;
    z80_speed_code = code;
    uint32_t hz = z80_speed_codes[code];
    if ((uint32_t)(CPU_SPEED + 0.5f) == hz)
        return;
    CPU_SPEED = (float)hz;
    z80_clock_apply();
}

uint8_t z80_clock_get_code(void) {
    return z80_speed_code;
}

// The clock SM runs a priming `pull` once, then loops.  If it is re-initialised
// (a stray OUT to 0xAC re-applies the generator) or the SM is restarted, its PC
// returns to that `pull` and, with an empty FIFO, the Z80 clock stops dead —
// the CPU then makes no bus cycles at all and the machine looks hung.  Re-send
// the counts whenever the SM is parked there.
static void z80_clock_health(void) {
    if (!clock_ready)
        return;
    if (clock_pio->sm[clock_sm].addr != (uint32_t)clock_prog_off)
        return;
    if (!pio_sm_is_tx_fifo_empty(clock_pio, clock_sm))
        return;
    pio_sm_put(clock_pio, clock_sm, clock_prime_word);
}

// ===========================================================================
// main()
// ===========================================================================

// Enable the Cortex-M33 FPU (CP10/CP11).  The SDK is compiled with
// -march=armv8-m.main+fp, so parts of it (notably the pico_time alarm-pool IRQ
// handler) execute VFP instructions such as `vpush {d8}`.  The RP2350 RCP
// bring-up in crt0.S stores CPACR with only the CP7 bits, wiping the FPU
// enable that runtime_init sets, so the first VFP instruction traps as a
// UsageFault (CFSR UFSR NOCP) and the firmware dies in isr_hardfault, leaving
// the PIO holding Z80 WAIT.  Re-enable it before anything can use it.
void enable_fpu(void) {
    volatile uint32_t *cpacr = (volatile uint32_t *)0xE000ED88u;
    *cpacr |= (0xFu << 20);         // CP10/CP11: full access
    __asm__ volatile("dsb\nisb" ::: "memory");
}

// ---------------------------------------------------------------------------
// Main-stack high-water instrumentation.
//
// The core-0 stack is capped at PICO_STACK_SIZE (4 KB) by the SCRATCH_Y region
// while the Z80 bus handler can reach deep FatFS/SPI paths, so a stack overflow
// is a prime suspect for the "core 0 derails into ram[]" bug.  Paint the unused
// stack once at boot and scan for the deepest untouched word to measure actual
// peak usage (read `diag_stack_hwm` over SWD / the boot log).
// ---------------------------------------------------------------------------
extern char __StackBottom;
extern char __StackTop;
volatile uint32_t diag_stack_hwm = 0;

#define STACK_PAINT_WORD 0xC0C0C0C0u

static void stack_paint(void) {
    uint32_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    uint32_t *p   = (uint32_t *)(uintptr_t)&__StackBottom;
    uint32_t *end = (uint32_t *)(uintptr_t)(sp & ~3u) - 8; // keep 32 B live
    while (p < end)
        *p++ = STACK_PAINT_WORD;
}

static uint32_t stack_used(void) {
    const uint32_t *p   = (const uint32_t *)(uintptr_t)&__StackBottom;
    const uint32_t *top = (const uint32_t *)(uintptr_t)&__StackTop;
    while (p < top && *p == STACK_PAINT_WORD)
        p++;
    return (uint32_t)((uintptr_t)top - (uintptr_t)p);
}

int main(void) {
    enable_fpu();
    stack_paint();

    // UART
    uart_init(UART_ID, BAUD_RATE);
    sleep_ms(50);


    // PICO
    stdio_init_all();
    sleep_ms(100);

    // useful information for picotool
    bi_decl(bi_2pins_with_func(PICO_I2C_SDA_PIN, PICO_I2C_SCL_PIN, GPIO_FUNC_I2C));
    bi_decl(bi_program_description("z80neo firmware"));

    // I2C_1 SCREEN (recover the bus first in case a slave holds SCL low)
    i2c_bus_recover();
    gpio_set_function(PICO_I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(PICO_I2C_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(PICO_I2C_SDA_PIN);
    gpio_pull_up(PICO_I2C_SCL_PIN);

    // STATUS LED
    gpio_init(LED_PIN);
    gpio_set_dir(LED_PIN, GPIO_OUT);

	    // Uart GPIO Init
	    gpio_pull_up(UART_RX_PIN);  // prevent floating RX → garbage null bytes
	    gpio_set_function(UART_TX_PIN, GPIO_FUNC_UART);
	    gpio_set_function(UART_RX_PIN, GPIO_FUNC_UART);

    // Uart config
    int __unused actual = uart_set_baudrate(UART_ID, BAUD_RATE);
    uart_set_hw_flow(UART_ID, false, false);
    uart_set_format(UART_ID, DATA_BITS, STOP_BITS, PARITY);
    // Keep FIFO enabled (default) for hardware buffering —
    // our software TX buffer in uart_status_handler flushes into it safely.

    // Second UART (SIO channel B, Z80 ports 0x90/0x91) on GPIO38/39.
    uart1_init();

    uart_status_handler();

    // Wipe any output left by the previous program/OS on the console and force
    // it back to text mode before the banner.
    boot_console_reset();

    // Boot logo (ASCII art) and banner, printed on the console UART.
    boot_logo_show();
    boot_log("\r\nz80neo - TurBoss 2026\r\n");

    // Report any recovered ARM hard faults (isr_hardfault reboots the Pico and
    // leaves the count + faulting PC/LR/CFSR in the watchdog scratch).  A
    // rising count across boots means the firmware is crashing and recovering.
    if (watchdog_caused_reboot())
        boot_log("Reset cause: watchdog (main loop stalled)\r\n");

    if (watchdog_hw->scratch[0]) {
        char fault_buf[96];
        snprintf(fault_buf, sizeof(fault_buf),
                 "Recovered ARM faults: %lu (last pc=%08lx lr=%08lx cfsr=%08lx)\r\n",
                 (unsigned long)watchdog_hw->scratch[0],
                 (unsigned long)watchdog_hw->scratch[1],
                 (unsigned long)watchdog_hw->scratch[2],
                 (unsigned long)watchdog_hw->scratch[3]);
        boot_log(fault_buf);
    }

    boot_log("\r\n");
    boot_log("Boot init\r\n");
    boot_log("Configure CPU clock\r\n");

    z80_clock_apply();
    boot_log("Initialize SD card\r\n");

    // SD card config
    pico_fatfs_spi_config_t fs_config = {
        spi1,             // SPI instance
        CLK_SLOW_DEFAULT, // slow clock
        CLK_FAST_DEFAULT, // fast clock
        PIN_SPI1_MISO,    // SPIx_RX
        PIN_SPI1_CS,      // SPIx_CS
        PIN_SPI1_SCK,     // SPIx_SCK
        PIN_SPI1_MOSI,    // SPIx_TX
        true              // use internal pullup
    };

    spi_configured = pico_fatfs_set_config(&fs_config);

    if (!spi_configured) {
        while (true) {
            gpio_put(LED_PIN, 1);
            for(volatile int d=0;d<150*30000;d++){};
            gpio_put(LED_PIN, 0);
            for(volatile int d=0;d<100*30000;d++){};
        }
    }

    // Reset GPIO
    gpio_init(RESET_OUT);
    gpio_set_dir(RESET_OUT, GPIO_OUT);
    gpio_put(RESET_OUT, true);
    gpio_set_function(RESET_OUT, GPIO_FUNC_SIO);
    reset_hold();

    // Z80 /INT (Fuzix hardware mod).  Active low; idle high.
    gpio_init(INT_OUT);
    gpio_set_dir(INT_OUT, GPIO_OUT);
    gpio_set_function(INT_OUT, GPIO_FUNC_SIO);
    gpio_put(INT_OUT, 1);

    // Init ADC keys
    boot_log("Init Keys\r\n");
    adc_init();
    adc_gpio_init(ADC_KEYS_INPUT);

    // Init I2C EEPROM emulation (port 0xD1)
    i2c_ee_init();

    // Init display
    boot_log("Init Display\r\n");
    SSD1306_init();
    calc_render_area_buflen(&frame_area);

    // zero the entire display
    {
        static uint8_t init_buf[SSD1306_BUF_LEN];
        memset(init_buf, 0, SSD1306_BUF_LEN);
        render(init_buf, &frame_area);
    }

    // Show logo
    show_logo();
    sleep_ms(DISPLAY_DELAY);

    // Boot info
    boot_screen();
    sleep_ms(DISPLAY_DELAY);
    sleep_ms(DISPLAY_DELAY);

    // Clear banks
    cur_bank = 0;
    for (uint8_t pgm = 0; pgm < MAX_BANKS; pgm++) {
        clear_bank(pgm);
    }

    clear_screen();

    boot_log("Read SD Card\r\n");
    WriteString(buf, 3, 0, "SD READ");
    render(buf, &frame_area);
    sleep_ms(DISPLAY_DELAY_SHORT);

    sd_read_init();

#if SD_DIAG
    // Temporary: measure the SD/FatFS read path in microseconds.
    {
        FIL f;
        UINT br = 0;
        uint8_t b[512];
        char m[112];
        uint64_t t_open = 0, t_seq = 0, t_rnd = 0;

        FATFS sdfs;
        (void)f_mount(&sdfs, "0:", 1);
        if (f_open(&f, "CPMDISK0.IMG", FA_READ) == FR_OK) {
            uint64_t t0 = time_us_64();
            for (int i = 0; i < 8; i++)
                f_read(&f, b, 512, &br);
            t_seq = (time_us_64() - t0) / 8;
            t0 = time_us_64();
            for (int i = 0; i < 8; i++) {
                f_lseek(&f, (FSIZE_t)(8192 + i * 4096));
                f_read(&f, b, 512, &br);
            }
            t_rnd = (time_us_64() - t0) / 8;
            f_close(&f);
            snprintf(m, sizeof m,
                     "SD diag: seq512=%luus lseek+512=%luus (x8)\r\n",
                     (unsigned long)t_seq, (unsigned long)t_rnd);
            boot_log(m);
        } else {
            boot_log("SD diag: open CPMDISK0.IMG failed\r\n");
        }
        (void)t_open;
    }
#endif

    // Apply the console baud rate read from Z80NEO.INI.  Everything printed up
    // to here (boot log/banner) is at the BAUD_RATE default; the Z80/CP/M
    // console runs at UART_BAUD from this point on.
    if (UART_BAUD != BAUD_RATE) {
        uart_tx_wait_blocking(UART_ID);
        uart_set_baudrate(UART_ID, UART_BAUD);
    }

    // Apply the second-UART settings read from Z80NEO.INI (UART1_BAUD /
    // UART1_FORMAT).  uart1_init() ran before the INI was parsed, so re-tune it
    // here; the native uart1term and CP/M both use this line afterwards.
    uart1_configure(UART1_BAUD, UART1_DATA_BITS, UART1_STOP_BITS, UART1_PARITY);

    // Re-apply the firmware-selected Z80 clock while the Z80 is held in reset.
    z80_clock_apply();

    clear_screen();

    boot_log("Loading program...\r\n");
    WriteString(buf, 0, 0, "LOAD PROGS");
    render(buf, &frame_area);
    sleep_ms(DISPLAY_DELAY_SHORT);

    load_init_progs();
    // load_file() releases the Z80 reset when it finishes.  Re-assert it here
    // so the Z80 stays stopped until the PIO bus handler is fully initialized
    // and ready to service cycles — otherwise it runs freely for ~100ms with a
    // floating data bus and its PC derails before the first real fetch.
    reset_hold();
    sleep_ms(DISPLAY_DELAY_SHORT);
    boot_log("\r\nOk!\r\n");
    sleep_ms(DISPLAY_DELAY_SHORT);

    clear_screen();

    WriteString(buf, 3, 0, "SHOW INFO");
    render(buf, &frame_area);
    sleep_ms(DISPLAY_DELAY_SHORT);

    show_info();

#ifdef PSRAM_ENABLE
    boot_log("PSRAM...");
    psram_base = NULL;
    bool ok = psram_is_available();
    boot_log(ok ? "OK\r\n" : "NOPE\r\n");
    if (ok) {
        psram_base = (uint8_t *)(XIP_BASE + 0x1000000);
        for (uint8_t p = MAX_BANKS; p < TOTAL_BANKS; p++)
            clear_bank(p);
        boot_log("PSRAM OK\r\n");
    }
#endif

     	if (fuzix_mode) {
    	    boot_log(fuzix_disk_init()
    	                      ? (fuzix_flash_mode
    	                             ? "Fuzix disk: PSRAM root from flash\r\n"
    	                             : (fuzix_raw_mode ? "Fuzix disk: raw SD mounted\r\n"
    	                                               : "Fuzix disk: FUZIX.IMG mounted\r\n"))
    	                      : "Fuzix disk: not found\r\n");
    	} else if (cpm_disk_init()) {
    	    char cpm_msg[48];
    	    snprintf(cpm_msg, sizeof(cpm_msg), "CP/M disk: %u drive(s) mounted\r\n",
    	             (unsigned)cpm_disk_count());
    	    boot_log(cpm_msg);
    	} else {
    	    boot_log("No CP/M disk images found — disk I/O disabled\r\n");
    	}

    post_dump();

    // Init GPIO bus pins
    boot_log("Init GPIO pins\r\n");
    uint32_t gpio;
    for (gpio = BUS_GPIO_START; gpio <= BUS_GPIO_END; gpio++) {
        bus_mask |= (1 << gpio);
        gpio_init(gpio);
        gpio_set_function(gpio, GPIO_FUNC_SIO);
        gpio_set_dir(gpio, GPIO_IN);
    }

    // Address select 0-7
    gpio_init(SEL1_OUT);
    gpio_set_function(SEL1_OUT, GPIO_FUNC_SIO);
    gpio_set_dir(SEL1_OUT, GPIO_OUT);
    gpio_set_outover(SEL1_OUT, GPIO_OVERRIDE_NORMAL);
    gpio_put(SEL1_OUT, 1);

    // Address select 8-15
    gpio_init(SEL2_OUT);
    gpio_set_function(SEL2_OUT, GPIO_FUNC_SIO);
    gpio_set_dir(SEL2_OUT, GPIO_OUT);
    gpio_set_outover(SEL2_OUT, GPIO_OVERRIDE_NORMAL);
    gpio_put(SEL2_OUT, 1);

    // Data select 0-7 — HIGH DRIVE to overpower OE pullup on HC245
    gpio_init(SEL3_OUT);
    gpio_set_function(SEL3_OUT, GPIO_FUNC_SIO);
    gpio_set_dir(SEL3_OUT, GPIO_OUT);
    gpio_set_drive_strength(SEL3_OUT, GPIO_DRIVE_STRENGTH_12MA);
    gpio_set_outover(SEL3_OUT, GPIO_OVERRIDE_NORMAL);
    gpio_put(SEL3_OUT, 1);

    // Bus direction — HIGH DRIVE
    gpio_init(DIR1_OUT);
    gpio_set_function(DIR1_OUT, GPIO_FUNC_SIO);
    gpio_set_dir(DIR1_OUT, GPIO_OUT);
    gpio_set_drive_strength(DIR1_OUT, GPIO_DRIVE_STRENGTH_12MA);
    gpio_set_outover(DIR1_OUT, GPIO_OVERRIDE_NORMAL);
    gpio_put(DIR1_OUT, 0);

    gpio_init(DIR2_OUT);
    gpio_set_function(DIR2_OUT, GPIO_FUNC_SIO);
    gpio_set_dir(DIR2_OUT, GPIO_OUT);
    gpio_set_drive_strength(DIR2_OUT, GPIO_DRIVE_STRENGTH_12MA);
    gpio_set_outover(DIR2_OUT, GPIO_OVERRIDE_NORMAL);
    gpio_put(DIR2_OUT, 0);

    gpio_init(DIR3_OUT);
    gpio_set_function(DIR3_OUT, GPIO_FUNC_SIO);
    gpio_set_dir(DIR3_OUT, GPIO_OUT);
    gpio_set_drive_strength(DIR3_OUT, GPIO_DRIVE_STRENGTH_12MA);
    gpio_set_outover(DIR3_OUT, GPIO_OVERRIDE_NORMAL);
    gpio_put(DIR3_OUT, 0);

 	    // CPU MREQ — must be PIO0 function so the PIO bus SMs can read it via
	    // JMP PIN / WAIT.  gpio_get() still reads the pad via SIO regardless
	    // of function select.  Pull-up prevents false triggers during idle.
	    gpio_init(MREQ_INPUT);
	    gpio_set_function(MREQ_INPUT, GPIO_FUNC_PIO0);
	    gpio_set_dir(MREQ_INPUT, GPIO_IN);
	    gpio_pull_up(MREQ_INPUT);
	    gpio_set_inover(MREQ_INPUT, GPIO_OVERRIDE_NORMAL);

	    // CPU RD
	    gpio_init(RD_INPUT);
	    gpio_set_function(RD_INPUT, GPIO_FUNC_SIO);
	    gpio_set_dir(RD_INPUT, GPIO_IN);
	    gpio_pull_up(RD_INPUT);
	    gpio_set_inover(RD_INPUT, GPIO_OVERRIDE_NORMAL);

	    // CPU IORQ — PIO0 function so the io SM's WAIT GPIO 22 can read it.
	    // MUST have pull-up: glitches cause false I/O cycles.
	    gpio_init(IORQ_INPUT);
	    gpio_set_function(IORQ_INPUT, GPIO_FUNC_PIO0);
	    gpio_set_dir(IORQ_INPUT, GPIO_IN);
	    gpio_pull_up(IORQ_INPUT);
	    gpio_set_inover(IORQ_INPUT, GPIO_OVERRIDE_NORMAL);

	    // CPU WR
	    gpio_init(WR_INPUT);
	    gpio_set_function(WR_INPUT, GPIO_FUNC_SIO);
	    gpio_set_dir(WR_INPUT, GPIO_IN);
	    gpio_pull_up(WR_INPUT);
	    gpio_set_inover(WR_INPUT, GPIO_OVERRIDE_NORMAL);

    // Reset bus / address state
    m_adr     = 0;
    io_r_op   = 0;
    io_w_op   = 0;
    mem_r_op  = 0;
    mem_w_op  = 0;

    boot_log("Start Display handler\r\n");

    // Launch display loop on core 1
    multicore_launch_core1(display_loop);

    while (DEBUG_ADC) {
        for(volatile int d=0;d<1000*30000;d++){};
    }

    gpio_set_dir_masked(bus_mask, 0);

    gpio_put(SEL1_OUT, 1);
    gpio_put(SEL2_OUT, 1);
    gpio_put(SEL3_OUT, 1);

    // Ensure WAIT is HIGH before the PIO SMs take the pin
    // WAIT is open-drain (pull-up held HIGH, PIO drives LOW to assert)
    gpio_init(4); gpio_set_dir(4, GPIO_IN); gpio_pull_up(4);

    // UART0 RX — polled in main loop, no IRQ
    int UART_IRQ = UART_ID == uart0 ? UART0_IRQ : UART1_IRQ;
    irq_set_enabled(UART_IRQ, false);
    uart_set_irq_enables(UART_ID, false, false);

    boot_log("\r\nSystem UP!\a\r\n");
    sleep_ms(10);

    z80bus_pio_init((uint32_t)(CPU_SPEED / 1000.0f));
    // PIO SMs start with WAIT released (SET PINS, 1).
    // They will assert WAIT as soon as Z80 starts its first bus cycle.
    sleep_ms(10);
    // Wait a short time for MREQ to go HIGH (clean start).  Bounded so we can
    // never deadlock if the Z80 is already running/asserting MREQ.
    { int mq = 10000; while (!gpio_get(MREQ_INPUT) && --mq) tight_loop_contents(); }
    reset_release();
    system_up = true;

    // Backstop watchdog: the Z80 is stalled on WAIT for every bus cycle the ARM
    // services, so any firmware hang (a blocked SPI reply, a lost lock, …)
    // would freeze the Z80 until a manual reset.  Kick it every loop iteration
    // so a live loop never trips it; pause-on-debug keeps SWD from doing so.
    watchdog_enable(5000, 1);

    uint32_t fuzix_last_tick = time_us_32();
    uint32_t z80_idle_since_ms = 0;
    uint32_t stack_probe_tick = 0;
    uint8_t tx_burst;
    while (true) {
        watchdog_update();
        // Fuzix clock.  The Z80 is slow (stalled on every bus cycle), and a
        // full timer interrupt costs tens of ms, so tick slowly (10 Hz) to
        // leave the kernel useful time between interrupts.
        if (fuzix_mode) {
            uint32_t now = time_us_32();
            if ((uint32_t)(now - fuzix_last_tick) >= 100000u) {
                fuzix_last_tick = now;
                fuzix_int_raise(FUZIX_IRQ_TIMER);
            }
        }
        if (disabled) {
            z80bus_pio_suspend();
            pio_sm_set_enabled(clock_pio, clock_sm, false);
            reset_hold(); gpio_put(LED_PIN, 1);
            confirmed = true;
            while (disabled) { watchdog_update(); };
            pio_sm_set_enabled(clock_pio, clock_sm, true);
            gpio_put(LED_PIN, 0); reset_release();
            z80bus_pio_resume();
        }
        z80_clock_health();
        if (z80bus_pio_poll())
            z80_idle_since_ms = 0;
        else if (system_up && !disabled) {
            uint32_t now = time_us_32() / 1000u;
            if (z80_idle_since_ms == 0)
                z80_idle_since_ms = now ? now : 1;
            else if ((uint32_t)(now - z80_idle_since_ms) > 3000u) {
                // The Z80 has stopped issuing bus cycles: a HALT (CP/M has no
                // interrupt source), a wedged WAIT, or a stray RESET.  Pulse
                // its RESET line so the machine recovers without a power cycle.
                boot_log("Z80 idle >3 s: pulsing reset\r\n");
                reset_hold();
                sleep_ms(5);
                reset_release();
                z80_idle_since_ms = 0;
            }
        }
        fuzix_disk_tick();
        // Track the main-stack high-water mark occasionally (the scan walks up
        // to 1 KB of words, so run it rarely to avoid perturbing bus timing).
        if ((++stack_probe_tick & 0xFFFFu) == 0) {
            uint32_t used = stack_used();
            if (used > diag_stack_hwm)
                diag_stack_hwm = used;
        }
        // Timing-trace dump/reset requested from gdb.
        if (z80bus_diag_reset) { z80bus_diag_reset = false; z80bus_pio_diag_reset(); }
        if (z80bus_diag_dump)  { z80bus_diag_dump = false;  z80bus_pio_dump(); }
        // Drain a burst per poll.  One byte per main-loop pass is far too slow
        // while the Z80 is hammering the console ports (the kernel copyright
        // banner crawls); the UART FIFO provides the backpressure.
        for (tx_burst = 0; tx_burst < 64 && tx_count > 0 &&
                           uart_is_writable(UART_ID);
             tx_burst++) {
            echo_track_tx(tx_buffer[tx_tail]);
            uart_putc(UART_ID, tx_buffer[tx_tail]);
            tx_tail = (tx_tail + 1) % UART_TX_BUF_SIZE;
            tx_count--;
        }
        serial_status_1 = (tx_count < UART_TX_BUF_SIZE) ? (serial_status_1 | 0x02) : (serial_status_1 & ~0x02);
        // Poll UART RX into the software buffer.  Do NOT drop bytes while TX is
        // in flight: the CCP echoes every typed character, and discarding RX
        // during that echo throws away the user's next character (fast typing /
        // paste loses input).  The terminal must run with local echo OFF.
        uart_rx_poll();

        // Second UART: flush TX and drain RX (Z80 ports 0x90/0x91).
        uart1_poll();
    }
}
