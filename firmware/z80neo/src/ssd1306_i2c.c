/**
 * Copyright (c) 2021 Raspberry Pi (Trading) Ltd.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

#include <pico/stdlib.h>
#include <pico/binary_info.h>
#include <hardware/i2c.h>

#include "ssd1306_font.h"
#include "ssd1306_i2c.h"

// Counts text draws that were rejected because they would have written outside
// the framebuffer (negative origin, or a glyph index outside the font table).
// Read over SWD while hunting the core-0 derail.
volatile uint32_t diag_ui_oob = 0;


#define PICO_I2C_INSTANCE i2c1

#define PICO_I2C_SDA_PIN 2
#define PICO_I2C_SCL_PIN 3

// I2C bus recovery: a slave can hold SCL low (stuck mid-transaction) so the
// controller can never finish a write.  Bit-bang SCL as GPIO to release it,
// emit a STOP, then bring I2C back up.
void i2c_bus_recover(void) {
    gpio_set_function(PICO_I2C_SDA_PIN, GPIO_FUNC_SIO);
    gpio_set_function(PICO_I2C_SCL_PIN, GPIO_FUNC_SIO);
    gpio_set_dir(PICO_I2C_SDA_PIN, GPIO_IN);
    gpio_set_dir(PICO_I2C_SCL_PIN, GPIO_OUT);
    gpio_pull_up(PICO_I2C_SDA_PIN);
    gpio_pull_up(PICO_I2C_SCL_PIN);
    for (int i = 0; i < 9; i++) {
        gpio_put(PICO_I2C_SCL_PIN, 0); busy_wait_us(5);
        gpio_put(PICO_I2C_SCL_PIN, 1); busy_wait_us(5);
    }
    gpio_set_dir(PICO_I2C_SDA_PIN, GPIO_OUT);
    gpio_put(PICO_I2C_SDA_PIN, 0); busy_wait_us(5);   // STOP: SDA low...
    gpio_put(PICO_I2C_SCL_PIN, 1); busy_wait_us(5);   // ...SCL high...
    gpio_put(PICO_I2C_SDA_PIN, 1); busy_wait_us(5);   // ...then SDA high
    gpio_set_function(PICO_I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(PICO_I2C_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(PICO_I2C_SDA_PIN);
    gpio_pull_up(PICO_I2C_SCL_PIN);
    i2c_init(PICO_I2C_INSTANCE, SSD1306_I2C_CLK * 1000);
}

// Bounded I2C write: never let a stuck/absent SSD1306 hang the boot.  On a
// timeout, recover the bus, re-init and retry once; only then give up.
static bool ssd1306_alive = true;

static void ssd1306_i2c_write(const uint8_t *buf, size_t len) {
    if (!ssd1306_alive) return;
    // ~9 us/byte at 1 MHz, plus start/addr overhead and a margin.
    uint32_t to = 3000u + (uint32_t)len * 15u;
    if (i2c_write_timeout_us(PICO_I2C_INSTANCE, SSD1306_I2C_ADDR, buf, len, false, to) < 0) {
        i2c_bus_recover();
        if (i2c_write_timeout_us(PICO_I2C_INSTANCE, SSD1306_I2C_ADDR, buf, len, false, to) < 0)
            ssd1306_alive = false;
    }
}



void calc_render_area_buflen(struct render_area *area) {
    // calculate how long the flattened buffer will be for a render area
    area->buflen = (area->end_col - area->start_col + 1) * (area->end_page - area->start_page + 1);
}

void SSD1306_send_cmd(uint8_t cmd) {
    // I2C write process expects a control byte followed by data
    // this "data" can be a command or data to follow up a command
    // Co = 1, D/C = 0 => the driver expects a command
    uint8_t display_buf[2] = {0x80, cmd};
    ssd1306_i2c_write(display_buf, 2);
}

void SSD1306_send_cmd_list(uint8_t *display_buf, int num) {
    for (int i=0;i<num;i++)
        SSD1306_send_cmd(display_buf[i]);
}

void SSD1306_send_buf(uint8_t display_buf[], int buflen) {
    // in horizontal addressing mode, the column address pointer auto-increments
    // and then wraps around to the next page, so we can send the entire frame
    // buffer in one gooooooo!

    // copy our frame buffer into a new buffer because we need to add the control byte
    // to the beginning

    uint8_t * temp_buf = (uint8_t *) malloc(buflen + 1);

    temp_buf[0] = 0x40;
    memcpy(temp_buf+1, display_buf, buflen);

    ssd1306_i2c_write(temp_buf, buflen + 1);

    free(temp_buf);
}

void SSD1306_init() {
    // Some of these commands are not strictly necessary as the reset
    // process defaults to some of these but they are shown here
    // to demonstrate what the initialization sequence looks like
    // Some configuration values are recommended by the board manufacturer

    uint8_t cmds[] = {
        SSD1306_SET_DISP,               // set display off
        /* memory mapping */
        SSD1306_SET_MEM_MODE,           // set memory address mode 0 = horizontal, 1 = vertical, 2 = page
        0x00,                           // horizontal addressing mode
        /* resolution and layout */
        SSD1306_SET_DISP_START_LINE,    // set display start line to 0
        SSD1306_SET_SEG_REMAP | 0x01,   // set segment re-map, column address 127 is mapped to SEG0
        SSD1306_SET_MUX_RATIO,          // set multiplex ratio
        SSD1306_HEIGHT - 1,             // Display height - 1
        SSD1306_SET_COM_OUT_DIR | 0x08, // set COM (common) output scan direction. Scan from bottom up, COM[N-1] to COM0
        SSD1306_SET_DISP_OFFSET,        // set display offset
        0x00,                           // no offset
        SSD1306_SET_COM_PIN_CFG,        // set COM (common) pins hardware configuration. Board specific magic number. 
                                        // 0x02 Works for 128x32, 0x12 Possibly works for 128x64. Other options 0x22, 0x32
#if ((SSD1306_WIDTH == 128) && (SSD1306_HEIGHT == 32))
        0x02,                           
#elif ((SSD1306_WIDTH == 128) && (SSD1306_HEIGHT == 64))
        0x12,
#else
        0x02,
#endif
        /* timing and driving scheme */
        SSD1306_SET_DISP_CLK_DIV,       // set display clock divide ratio
        0x80,                           // div ratio of 1, standard freq
        SSD1306_SET_PRECHARGE,          // set pre-charge period
        0xF1,                           // Vcc internally generated on our board
        SSD1306_SET_VCOM_DESEL,         // set VCOMH deselect level
        0x30,                           // 0.83xVcc
        /* display */
        SSD1306_SET_CONTRAST,           // set contrast control
        0xFF,
        SSD1306_SET_ENTIRE_ON,          // set entire display on to follow RAM content
        SSD1306_SET_NORM_DISP,           // set normal (not inverted) display
        SSD1306_SET_CHARGE_PUMP,        // set charge pump
        0x14,                           // Vcc internally generated on our board
        SSD1306_SET_SCROLL | 0x00,      // deactivate horizontal scrolling if set. This is necessary as memory writes will corrupt if scrolling was enabled
        SSD1306_SET_DISP | 0x01, // turn display on
    };

    SSD1306_send_cmd_list(cmds, count_of(cmds));
}

void SSD1306_scroll(bool on) {
    // configure horizontal scrolling
    uint8_t cmds[] = {
        SSD1306_SET_HORIZ_SCROLL | 0x00,
        0x00, // dummy byte
        0x00, // start page 0
        0x00, // time interval
        0x03, // end page 3 SSD1306_NUM_PAGES ??
        0x00, // dummy byte
        0xFF, // dummy byte
        SSD1306_SET_SCROLL | (on ? 0x01 : 0) // Start/stop scrolling
    };

    SSD1306_send_cmd_list(cmds, count_of(cmds));
}

void render(uint8_t *display_buf, struct render_area *area) {
    // update a portion of the display with a render area
    uint8_t cmds[] = {
        SSD1306_SET_COL_ADDR,
        area->start_col,
        area->end_col,
        SSD1306_SET_PAGE_ADDR,
        area->start_page,
        area->end_page
    };
    
    SSD1306_send_cmd_list(cmds, count_of(cmds));
    // Offset buffer to match the start page (each page = SSD1306_WIDTH bytes)
    SSD1306_send_buf(display_buf + (area->start_page * SSD1306_WIDTH), area->buflen);
}

void SetPixel(uint8_t *display_buf, int x,int y, bool on) {
    assert(x >= 0 && x < SSD1306_WIDTH && y >=0 && y < SSD1306_HEIGHT);

    // The calculation to determine the correct bit to set depends on which address
    // mode we are in. This code assumes horizontal

    // The video ram on the SSD1306 is split up in to 8 rows, one bit per pixel.
    // Each row is 128 long by 8 pixels high, each byte vertically arranged, so byte 0 is x=0, y=0->7,
    // byte 1 is x = 1, y=0->7 etc

    // This code could be optimised, but is like this for clarity. The compiler
    // should do a half decent job optimising it anyway.

    const int BytesPerRow = SSD1306_WIDTH ; // x pixels, 1bpp, but each row is 8 pixel high, so (x / 8) * 8

    int byte_idx = (y / 8) * BytesPerRow + x;
    uint8_t byte = display_buf[byte_idx];

    if (on)
        byte |=  1 << (y % 8);
    else
        byte &= ~(1 << (y % 8));

    display_buf[byte_idx] = byte;
}

// Basic Bresenhams.
void DrawLine(uint8_t *display_buf, int x0, int y0, int x1, int y1, bool on) {

    int dx =  abs(x1-x0);
    int sx = x0<x1 ? 1 : -1;
    int dy = -abs(y1-y0);
    int sy = y0<y1 ? 1 : -1;
    int err = dx+dy;
    int e2;

    while (true) {
        SetPixel(display_buf, x0, y0, on);
        if (x0 == x1 && y0 == y1)
            break;
        e2 = 2*err;

        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

/* 
int GetFontIndex(uint8_t ch) {
    if (ch >= 'A' && ch <='Z') {
        return  ch - 'A' + 1;
    }
    else if (ch >= '0' && ch <='9') {
        return  ch - '0' + 27;
    }
    else return  0; // Not got that char so space.
}
*/ 

int GetFontIndex(uint8_t ch) {
  return ch - 32;
  //return ch; 
}

uint8_t reversed[sizeof(font)] = {0};

uint8_t reverse(uint8_t b) {
   b = (b & 0xF0) >> 4 | (b & 0x0F) << 4;
   b = (b & 0xCC) >> 2 | (b & 0x33) << 2;
   b = (b & 0xAA) >> 1 | (b & 0x55) << 1;
   return b;
}
void FillReversedCache() {
    // calculate and cache a reversed version of fhe font, because I defined it upside down...doh!
    for (int i=0;i<sizeof(font);i++)
      //reversed[i] = reverse(font[i]);
      reversed[i] = font[i]; 
}

void WriteChar(uint8_t *display_buf, int16_t x, int16_t y, uint8_t ch) {
    if (reversed[0] == 0) 
        FillReversedCache();

    // A negative x/y would index the framebuffer BEFORE its start and corrupt
    // the globals that live in front of `buf32` (e.g. the screen[] pointer
    // table) — count it instead of doing a wild write.
    if (x < 0 || y < 0) {
        diag_ui_oob++;
        return;
    }

    // Cull out any glyph that starts off the right/bottom edge (normal for a
    // string longer than the screen).
    if (x > SSD1306_WIDTH - 8 || y > SSD1306_HEIGHT - 8)
        return;

    // For the moment, only write on Y row boundaries (every 8 vertical pixels)
    y = y/8;

    ch = (uint8_t)toupper(ch);
    int idx = GetFontIndex(ch);
    // GetFontIndex returns ch-32; a control char (<32) or a glyph past the
    // font table would read out of `reversed[]`.
    if (idx < 0 || idx >= (int)(sizeof(font) / 8)) {
        diag_ui_oob++;
        return;
    }
    int fb_idx = y * 128 + x;

    for (int i=0;i<8;i++) {
        display_buf[fb_idx++] = reversed[idx * 8 + i];
    }
}

void WriteString(uint8_t *display_buf, int16_t x, int16_t y, char *str) {
    // A negative origin is a bug, not an off-screen cull.
    if (x < 0 || y < 0) {
        diag_ui_oob++;
        return;
    }
    // Cull out any string off the screen
    if (x > SSD1306_WIDTH - 8 || y > SSD1306_HEIGHT - 8)
        return;

    while (*str) {
        WriteChar(display_buf, x, y, *str++);
        x+=8;
    }
}



int ssd1306_setup() {
    // stdio_init_all(); // done in main



    // run through the complete initialization process
    SSD1306_init();
 
    // Initialize render area for entire frame (SSD1306_WIDTH pixels by SSD1306_NUM_PAGES pages)



    SSD1306_send_cmd(SSD1306_SET_ALL_ON);    // Set all pixels on
    sleep_ms(50);
    SSD1306_send_cmd(SSD1306_SET_ENTIRE_ON); // go back to following RAM for pixel state
    
}

