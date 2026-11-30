#pragma once
#include <stdbool.h>
#include <stdint.h>

struct emu;

/* Two daisy-chained 2-channel SPI DACs (CV 1-4). Each chip-select writes the far
 * device (CV 3/4) then the near one (CV 1/2): 0x31 = channel A, 0x38 = channel
 * B, each followed by a 12-bit value left-aligned in 16 bits. */
struct dac_chain {
    enum { DAC_CMD, DAC_HI, DAC_LO, DAC_ARG1, DAC_ARG2 } st;
    uint8_t cmd;
    uint16_t word;
    int word_index;
};
void dac_chain_select(struct dac_chain *d);
/* feeds one byte; logs CV changes into e->dac and the output log */
void dac_chain_byte(struct dac_chain *d, struct emu *e, uint8_t byte);

/* AD7923 4-channel SPI ADC: a 16-bit frame returns the conversion of the
 * channel addressed by the previous frame, as 4 bits of channel id and 12 bits
 * of data. */
struct ad7923 {
    int next_channel;
};
uint32_t ad7923_xfer(struct ad7923 *a, struct emu *e, uint32_t mosi);

/* 128x64 4-bit grayscale OLED (SSD1322 family) as driven by libavr32's screen.c:
 * commands with DC low (0x15 column window, 0x75 row window, 0x5C write RAM),
 * data with DC high, two pixels per byte, low nibble first. */
#define OLED_W 128
#define OLED_H 64
struct oled {
    bool dc;              /* data/command pin level */
    uint8_t pending_cmd;  /* command awaiting its arguments */
    int args_left;
    uint8_t args[2];
    int col_start, col_end, row_start, row_end;   /* window, in 2-pixel columns */
    int col, row;
    int col_offset;       /* rev 2 panels start at column 28 */
    bool nibble_dup;      /* rev 2 duplicates each nibble */
    uint8_t px[OLED_H][OLED_W];
};
void oled_reset(struct oled *o);
void oled_byte(struct oled *o, uint8_t byte);
