#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "devices.h"
#include "emu.h"

/* ---- DAC chain -------------------------------------------------------------- */

void dac_chain_select(struct dac_chain *d)
{
    d->st = DAC_CMD;
    d->word_index = 0;
}

void dac_chain_byte(struct dac_chain *d, struct emu *e, uint8_t byte)
{
    switch (d->st) {
    case DAC_CMD:
        d->cmd = byte;
        d->st = (byte == 0x31 || byte == 0x38) ? DAC_HI : DAC_ARG1;
        break;
    case DAC_HI:
        d->word = (uint16_t)(byte << 8);
        d->st = DAC_LO;
        break;
    case DAC_LO: {
        d->word |= byte;
        int cv = (d->word_index == 0 ? 2 : 0) + (d->cmd == 0x38 ? 1 : 0);
        uint16_t v = d->word >> 4;
        if (e->dac[cv] != v) {
            e->dac[cv] = v;
            emu_log(e, LOG_CV, (uint8_t)cv, v, NULL, 0);
        }
        d->word_index++;
        d->st = DAC_CMD;
        break;
    }
    case DAC_ARG1: d->st = DAC_ARG2; break;
    case DAC_ARG2: d->st = DAC_CMD; break;
    }
}

/* ---- AD7923 ------------------------------------------------------------------ */

uint32_t ad7923_xfer(struct ad7923 *a, struct emu *e, uint32_t mosi)
{
    int ch = a->next_channel;
    uint32_t result = ((uint32_t)ch << 12) | (e->adc[ch] & 0xfff);
    /* control word is left-aligned: WRITE bit 15, ADD1:ADD0 at bits 11:10 */
    if (mosi & (1u << 15))
        a->next_channel = (int)((mosi >> 10) & 3);
    return result;
}

/* ---- OLED --------------------------------------------------------------------- */

void oled_reset(struct oled *o)
{
    memset(o, 0, sizeof *o);
    o->col_end = OLED_W / 2 - 1;
    o->row_end = OLED_H - 1;
}

void oled_byte(struct oled *o, uint8_t byte)
{
    if (!o->dc) {
        /* commands; the rev 2 driver sends their arguments as data instead */
        if (o->args_left) {
            o->args[2 - o->args_left] = byte;
            o->args_left--;
            if (o->args_left)
                return;
            goto apply;
        }
        switch (byte) {
        case 0x15: case 0x75:
            o->pending_cmd = byte;
            o->args_left = 2;
            break;
        case 0x5C:
            o->nibble_dup = true;
            o->col_offset = 28;
            o->col = o->col_start;
            o->row = o->row_start;
            break;
        default:
            break;   /* setup commands: no effect on the framebuffer */
        }
        return;
    }
    if (o->args_left) {
        /* rev 2: window bounds arrive with DC high */
        o->args[2 - o->args_left] = byte;
        o->args_left--;
        if (o->args_left)
            return;
        goto apply;
    }
    /* pixel data */
    if (o->row > o->row_end)
        return;
    int x = (o->col - o->col_offset) * 2, y = o->row;
    uint8_t hi = byte >> 4, lo = byte & 0xf;
    if (o->nibble_dup) {
        /* each pixel's nibble is sent duplicated in its own byte */
        if (x >= 0 && x < OLED_W && y >= 0 && y < OLED_H)
            o->px[y][x + (o->col & 1 ? 0 : 0)] = hi;
    } else if (x >= 0 && x + 1 < OLED_W && y >= 0 && y < OLED_H) {
        o->px[y][x] = lo;
        o->px[y][x + 1] = hi;
    }
    if (++o->col > o->col_end) {
        o->col = o->col_start;
        o->row++;
    }
    return;

apply:
    if (getenv("EMU_OLED_DEBUG"))
        fprintf(stderr, "oled: %s window %u-%u\n", o->pending_cmd == 0x15 ? "col" : "row", o->args[0], o->args[1]);
    if (o->pending_cmd == 0x15) {
        o->col_start = o->args[0];
        o->col_end = o->args[1];
        o->col = o->col_start;
    } else {
        o->row_start = o->args[0];
        o->row_end = o->args[1];
        o->row = o->row_start;
    }
}
