#ifndef PICO_KEYBOARD_TEST_HARDWARE_UART_H
#define PICO_KEYBOARD_TEST_HARDWARE_UART_H

// Host-test stand-in for pico-sdk's hardware/uart.h. It models only the
// PL011 surface uart_transport_pico.c touches, with a recording fake the
// tests implement: enough to prove the RX FIFO is enabled before the IRQ is,
// that stale RSR error bits are cleared before the IRQ can see them, and that
// one interrupt drains a multi-byte FIFO.

#include <stdbool.h>
#include <stdint.h>

typedef struct uart_inst uart_inst_t;

extern uart_inst_t *const uart0;

typedef enum {
    UART_PARITY_NONE,
    UART_PARITY_EVEN,
    UART_PARITY_ODD,
} uart_parity_t;

// The two registers this project reads/writes directly. fr is the (read-only)
// flag register; rsr is the raw interrupt/error status, cleared by writing it
// back on RP2350.
typedef struct {
    volatile uint32_t fr;
    volatile uint32_t rsr;
} uart_hw_t;

uart_hw_t *uart_get_hw(uart_inst_t *uart);

void uart_init(uart_inst_t *uart, uint32_t baudrate);
void uart_set_format(
    uart_inst_t *uart,
    uint32_t data_bits,
    uint32_t stop_bits,
    uart_parity_t parity);
void uart_set_hw_flow(uart_inst_t *uart, bool cts, bool rts);
void uart_set_fifo_enabled(uart_inst_t *uart, bool enabled);
void uart_set_irq_enables(
    uart_inst_t *uart,
    bool rx_has_data,
    bool tx_needs_data);

bool uart_is_readable(uart_inst_t *uart);
char uart_getc(uart_inst_t *uart);
bool uart_is_writable(uart_inst_t *uart);
void uart_putc_raw(uart_inst_t *uart, char c);

#endif  // PICO_KEYBOARD_TEST_HARDWARE_UART_H
