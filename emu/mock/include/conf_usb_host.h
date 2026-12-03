#include "compiler.h"

// The real libavr32/conf/conf_usb_host.h pulls in usb.h (and the ASF host
// interfaces) for every consumer; firmware code reads this flag through it.
// Defined in core/hw.c: no enumeration ever happens here.
extern volatile uint8_t usb_enumeration_active;
