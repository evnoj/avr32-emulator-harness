// Mock of ASF's USB host mass storage interface (uhi_msc_mem.h) and the
// Ctrl_status codes it returns (ctrl_access.h). USB disk mode isn't emulated,
// so no card reader is ever attached: the firmware's media-present check finds
// no LUNs and stays in the normal app UI.
//
// Values match ASF's (PASS 0, FAIL 1) so comparisons behave as on hardware.

#pragma once
#include <stdint.h>

typedef enum {
    CTRL_GOOD = 0,
    CTRL_FAIL = 1,
    CTRL_NO_PRESENT = 2,
    CTRL_BUSY = 3,
} Ctrl_status;

static inline uint8_t uhi_msc_mem_get_lun(void) {
    return 0;
}

static inline Ctrl_status uhi_msc_mem_test_unit_ready(uint8_t lun) {
    return CTRL_NO_PRESENT;
}
