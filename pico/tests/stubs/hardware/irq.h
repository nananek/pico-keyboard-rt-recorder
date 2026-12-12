#ifndef PICO_KEYBOARD_TEST_HARDWARE_IRQ_H
#define PICO_KEYBOARD_TEST_HARDWARE_IRQ_H

// Host-test stand-in for pico-sdk's hardware/irq.h: records the exclusive
// handler the transport installs so the test can invoke it as the interrupt
// would, and remembers whether the IRQ line was enabled.

#include <stdbool.h>
#include <stdint.h>

// RP2350 IRQ number for UART0. The value only has to be stable within these
// tests; production code uses the SDK's own definition.
enum { UART0_IRQ = 20u };

typedef void (*irq_handler_t)(void);

void irq_set_exclusive_handler(uint32_t num, irq_handler_t handler);
void irq_set_enabled(uint32_t num, bool enabled);

#endif  // PICO_KEYBOARD_TEST_HARDWARE_IRQ_H
