// busy waits advance virtual time (emu/core/main.c)
#include <stdint.h>
void emu_delay_us(uint32_t us);
void emu_delay_ms(uint32_t ms);
#define delay_ms(delay) emu_delay_ms(delay)
#define delay_us(delay) emu_delay_us(delay)
