// bootlogo.c — ASCII art boot logo printed on the console UART
// z80neo — TurBoss 2026
//
// The logo is plain text, so every console target renders it without the
// "ESC g" bitmap layer: the sdl_client, a VoidVDP board or a bare serial
// terminal all show it identically.  Nothing here touches the graphics layer
// except to switch a previous program's bitmap mode off.

#include "bootlogo.h"

#include <pico/stdlib.h>

#include "memory.h"

// The art is 52 columns wide; centred in an 80-column console.
#define LOGO_INDENT "              "

static const char *const logo[] = {
    "          _______   _______",
    " .-----. |   _   | |   _   | .-----. .-----. .-----.",
    " |-- __| |.  |   | |.  |   | |     | |  -__| |  _  |",
    " |_____| |.  _   | |.  |   | |__|__| |_____| |_____|",
    "         |:  1   | |:  1   |",
    "         |::.. . | |::.. . |",
    "         `-------' `-------'",
};

static void vput(uint8_t c) {
    uart_putc(UART_ID, c);
}

static void vputs(const char *s) {
    while (*s)
        vput((uint8_t)*s++);
}

void boot_console_reset(void) {
    static const char ansi[] = "\033[2J\033[H"; // ANSI clear + home

    // A previous graphics program may have left the bitmap layer on.  The
    // ESC g command carries a payload byte, so it cannot be a plain C string.
    vput(27);
    vput('g');
    vput(1); // command 1 = bitmap mode on/off
    vput(0); // off

    vputs(ansi);
}

void boot_logo_show(void) {
    for (unsigned int i = 0; i < sizeof logo / sizeof logo[0]; i++) {
        vputs(LOGO_INDENT);
        vputs(logo[i]);
        vputs("\r\n");
    }
}
