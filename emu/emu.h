#ifndef _EMU_H_
#define _EMU_H_

#include <stdbool.h>
#include <stdint.h>

#define EMU_SCREEN_W 128
#define EMU_SCREEN_H 64
#define EMU_GPIO_PINS 64
#define EMU_PIN_NMI 13
#define EMU_PIN_TR_OUT 40

typedef enum { LOG_CV, LOG_TR, LOG_II_TX, LOG_II_RX } emu_log_type_t;

#define EMU_LOG_DATA_MAX 16

typedef struct {
    uint64_t seq;
    uint64_t t;
    emu_log_type_t type;
    uint8_t ch;    // CV/TR: 0-based channel. II: address
    uint16_t value;
    uint8_t len;  // II: data length
    uint8_t data[EMU_LOG_DATA_MAX];
} emu_log_entry_t;

extern uint8_t emu_screen[EMU_SCREEN_H][EMU_SCREEN_W];
extern bool emu_gpio[EMU_GPIO_PINS];
extern uint16_t emu_adc[4];
extern uint16_t emu_dac[4];  // 12-bit DAC values, indexed by CV output (0 = CV 1)
extern uint32_t emu_event_drops;

extern volatile uint64_t tcTicks;

void emu_log(emu_log_type_t type, uint8_t ch, uint16_t value, const uint8_t* data,
             uint8_t len);
uint64_t emu_log_next_seq(void);
// returns the entry with the given seq or the oldest retained one after it, or NULL
const emu_log_entry_t* emu_log_from(uint64_t seq);
const emu_log_entry_t* emu_log_after(const emu_log_entry_t* e);

void emu_ii_set_response(uint8_t addr, uint8_t cmd, const uint8_t* data, uint8_t len);

void emu_screen_text(char lines[8][64]);

#endif
