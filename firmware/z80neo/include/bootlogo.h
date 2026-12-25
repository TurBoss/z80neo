#ifndef BOOTLOGO_H
#define BOOTLOGO_H

// Return the console to text mode (a previous gfx program may have left the
// bitmap layer on) and clear the screen, before the boot banner.
void boot_console_reset(void);

// Print the ASCII art z80neo boot logo on the console UART.  Plain text, so it
// needs no graphics-capable display; the Z80 is still in reset when this runs.
void boot_logo_show(void);

#endif
