#include "uart_transport.h"

#include <stdio.h>
#include <string.h>

#include "hardware_config.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/uart.h"

static int failures;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,   \
                    #condition);                                                \
            ++failures;                                                         \
        }                                                                       \
    } while (0)

/* ---- fake PL011 ----------------------------------------------------------
 *
 * Models the one behaviour the fix depends on: with the RX FIFO disabled the
 * peripheral holds a single received byte, so the transport's IRQ handler
 * would have to be entered once per byte (and any interrupt latency longer
 * than a character time overruns). With the FIFO enabled it holds many, and
 * one handler entry drains them all.
 */
enum { FAKE_FIFO_CAPACITY = 32 };
// Bit chosen to mirror PL011's overrun error bit, the one a too-shallow RX
// path produces at 921600 baud.
enum { FAKE_RSR_OVERRUN = 0x8u };

uint8_t fake_fifo[FAKE_FIFO_CAPACITY];
size_t fake_fifo_len;
size_t fake_fifo_read_pos;
bool fake_fifo_enabled;
uart_hw_t fake_hw;

// uart0's address is irrelevant to the fake; it only has to be a stable,
// non-NULL value the transport can pass back into uart_get_hw().
uart_inst_t *const uart0 = (uart_inst_t *)0x40070000u;

// Ordering recorder: uart_transport_pico_hw_init() must enable the RX FIFO
// (and clear stale error bits) *before* it turns the IRQ on, otherwise the
// first interrupt can arrive on a one-byte-deep FIFO.
static uint32_t call_sequence;
static uint32_t fifo_enable_sequence;
static uint32_t irq_enable_sequence;

static uint32_t init_baud;
static uint32_t init_data_bits;
static uint32_t init_stop_bits;
static uart_parity_t init_parity;
static bool init_flow_cts;
static bool init_flow_rts;
static bool init_rx_irq_enabled;
static bool init_tx_irq_enabled;
static bool irq_line_enabled;
static irq_handler_t installed_irq_handler;
static uint32_t uart_gpio_mask;
static uint32_t tx_byte_count;

uart_hw_t *uart_get_hw(uart_inst_t *uart) {
    CHECK(uart == uart0);
    return &fake_hw;
}

void gpio_set_function(uint32_t gpio, gpio_function_t fn) {
    if (fn == GPIO_FUNC_UART && gpio < 32u) {
        uart_gpio_mask |= (uint32_t)1u << gpio;
    }
}

// Deliberately does NOT clear fake_hw.rsr: the test seeds a stale error bit
// beforehand, exactly as a glitch during pin muxing/uart_init would leave
// one, and only the transport's own explicit write may clear it.
void uart_init(uart_inst_t *uart, uint32_t baudrate) {
    CHECK(uart == uart0);
    ++call_sequence;
    init_baud = baudrate;
}

void uart_set_format(
    uart_inst_t *uart,
    uint32_t data_bits,
    uint32_t stop_bits,
    uart_parity_t parity) {
    CHECK(uart == uart0);
    ++call_sequence;
    init_data_bits = data_bits;
    init_stop_bits = stop_bits;
    init_parity = parity;
}

void uart_set_hw_flow(uart_inst_t *uart, bool cts, bool rts) {
    CHECK(uart == uart0);
    ++call_sequence;
    init_flow_cts = cts;
    init_flow_rts = rts;
}

void uart_set_fifo_enabled(uart_inst_t *uart, bool enabled) {
    CHECK(uart == uart0);
    ++call_sequence;
    fake_fifo_enabled = enabled;
    fifo_enable_sequence = call_sequence;
}

void uart_set_irq_enables(
    uart_inst_t *uart,
    bool rx_has_data,
    bool tx_needs_data) {
    CHECK(uart == uart0);
    ++call_sequence;
    init_rx_irq_enabled = rx_has_data;
    init_tx_irq_enabled = tx_needs_data;
}

void irq_set_exclusive_handler(uint32_t num, irq_handler_t handler) {
    CHECK(num == UART0_IRQ);
    installed_irq_handler = handler;
}

void irq_set_enabled(uint32_t num, bool enabled) {
    CHECK(num == UART0_IRQ);
    ++call_sequence;
    irq_line_enabled = enabled;
    irq_enable_sequence = call_sequence;
}

bool uart_is_readable(uart_inst_t *uart) {
    CHECK(uart == uart0);
    if (!fake_fifo_enabled) {
        // One-byte holding register semantics.
        return fake_fifo_read_pos < fake_fifo_len &&
               fake_fifo_read_pos + 1u >= fake_fifo_len;
    }
    return fake_fifo_read_pos < fake_fifo_len;
}

char uart_getc(uart_inst_t *uart) {
    CHECK(uart == uart0);
    CHECK(fake_fifo_read_pos < fake_fifo_len);
    return (char)fake_fifo[fake_fifo_read_pos++];
}

bool uart_is_writable(uart_inst_t *uart) {
    CHECK(uart == uart0);
    return true;
}

void uart_putc_raw(uart_inst_t *uart, char c) {
    (void)c;
    CHECK(uart == uart0);
    ++tx_byte_count;
}

/* ---- helpers ---- */

static void reset_fake(void) {
    memset(fake_fifo, 0, sizeof(fake_fifo));
    fake_fifo_len = 0u;
    fake_fifo_read_pos = 0u;
    fake_fifo_enabled = false;
    memset(&fake_hw, 0, sizeof(fake_hw));

    call_sequence = 0u;
    fifo_enable_sequence = 0u;
    irq_enable_sequence = 0u;

    init_baud = 0u;
    init_data_bits = 0u;
    init_stop_bits = 0u;
    init_parity = UART_PARITY_NONE;
    init_flow_cts = true;
    init_flow_rts = true;
    init_rx_irq_enabled = false;
    init_tx_irq_enabled = false;
    irq_line_enabled = false;
    installed_irq_handler = NULL;
    uart_gpio_mask = 0u;
    tx_byte_count = 0u;
}

// Feeds bytes into the fake receive FIFO as the line would.
static void fifo_receive(const uint8_t *bytes, size_t length) {
    CHECK(length <= FAKE_FIFO_CAPACITY);
    memcpy(fake_fifo, bytes, length);
    fake_fifo_len = length;
    fake_fifo_read_pos = 0u;
}

// Runs the interrupt the transport installed, as the NVIC would.
static void raise_uart_irq(void) {
    CHECK(installed_irq_handler != NULL);
    installed_irq_handler();
}

static size_t rx_ring_count(const pico_uart_transport_t *transport) {
    return (size_t)(uint16_t)(transport->rx_head - transport->rx_tail);
}

/* ---- tests ---- */

// The bug this covers: the RX FIFO was never enabled, so the peripheral held a
// single byte and any interrupt latency longer than ~10.8us (one character at
// 921600 baud) overran it, latching an RSR error that the ISR turns into a
// permanent hardware fault. init must also clear error bits latched before the
// IRQ is enabled, or that same fault appears before one valid byte arrives.
static void test_init_enables_rx_fifo_and_clears_stale_rsr(void) {
    pico_uart_transport_t transport;

    reset_fake();
    fake_hw.rsr = FAKE_RSR_OVERRUN;

    pico_uart_transport_init(&transport);
    pico_uart_transport_hw_init(&transport);

    CHECK(init_baud == PICO_KEYBOARD_UART_BAUD);
    CHECK(init_data_bits == 8u);
    CHECK(init_stop_bits == 1u);
    CHECK(init_parity == UART_PARITY_NONE);
    CHECK(!init_flow_cts && !init_flow_rts);

    // RX FIFO on, and on before the IRQ line can be taken.
    CHECK(fake_fifo_enabled);
    CHECK(fifo_enable_sequence != 0u);
    CHECK(irq_enable_sequence != 0u);
    CHECK(fifo_enable_sequence < irq_enable_sequence);

    // Stale error bits cleared before the handler can observe them.
    CHECK(fake_hw.rsr == 0u);

    CHECK(init_rx_irq_enabled && !init_tx_irq_enabled);
    CHECK(irq_line_enabled && installed_irq_handler != NULL);
    CHECK((uart_gpio_mask & 0x3u) == 0x3u);  // TX GP0, RX GP1

    // Nothing latched a fault just by initialising.
    const pico_uart_transport_stats_t stats =
        pico_uart_transport_get_stats(&transport);
    CHECK(stats.hardware_errors == 0u);
    CHECK(!pico_uart_transport_take_fault(&transport));
}

// With the FIFO enabled one interrupt delivers everything it holds: this is
// the latency headroom the fix buys (32 characters ~= 347us at 921600 baud
// instead of 10.8us). Bytes must arrive in order and parse normally.
static void test_one_irq_drains_multi_byte_fifo(void) {
    pico_uart_transport_t transport;
    pico_uart_frame_t command;
    uint8_t payload[1] = {PICO_UART_MODE_ARMED};
    uint8_t frame[8];
    const size_t length = pico_uart_encode_frame(
        PICO_UART_MODE_SET, payload, sizeof(payload), frame, sizeof(frame));
    CHECK(length > 1u && length <= FAKE_FIFO_CAPACITY);

    reset_fake();
    pico_uart_transport_init(&transport);
    pico_uart_transport_hw_init(&transport);

    fifo_receive(frame, length);
    raise_uart_irq();

    // Every byte of the frame was taken in a single interrupt, not one per
    // handler entry, and the FIFO is empty afterwards.
    CHECK(rx_ring_count(&transport) == length);
    CHECK(fake_fifo_read_pos == fake_fifo_len);

    pico_uart_transport_poll(&transport);
    CHECK(pico_uart_transport_pop_command(&transport, &command));
    CHECK(command.type == PICO_UART_MODE_SET);
    CHECK(command.payload[0] == PICO_UART_MODE_ARMED);
    CHECK(!pico_uart_transport_take_fault(&transport));
}

// The ISR must still latch a genuine receive error (and clear it), while the
// valid bytes already in the FIFO are not dropped on the way out.
static void test_genuine_rsr_error_still_latches_fault(void) {
    pico_uart_transport_t transport;
    const uint8_t bytes[2] = {0x5Au, 0xA5u};

    reset_fake();
    pico_uart_transport_init(&transport);
    pico_uart_transport_hw_init(&transport);
    CHECK(fake_hw.rsr == 0u);

    fake_hw.rsr = FAKE_RSR_OVERRUN;
    fifo_receive(bytes, sizeof(bytes));
    raise_uart_irq();

    CHECK(fake_hw.rsr == 0u);
    CHECK(pico_uart_transport_take_fault(&transport));
    const pico_uart_transport_stats_t stats =
        pico_uart_transport_get_stats(&transport);
    CHECK(stats.hardware_errors == 1u);
    CHECK(rx_ring_count(&transport) == sizeof(bytes));
}

// TX keeps working against the same fake: bytes queued by the transport are
// drained by tx_task while the peripheral reports writable.
static void test_tx_task_drains_queued_bytes(void) {
    pico_uart_transport_t transport;

    reset_fake();
    pico_uart_transport_init(&transport);
    pico_uart_transport_hw_init(&transport);

    const uint8_t payload[2] = {0x11u, 0x22u};
    CHECK(pico_uart_transport_queue_frame(
        &transport, PICO_UART_PING, payload, sizeof(payload)));
    pico_uart_transport_tx_task(&transport);

    // Header + payload + CRC all reached the fake peripheral.
    CHECK(tx_byte_count ==
          PICO_UART_PROTOCOL_HEADER_LEN + sizeof(payload) +
              PICO_UART_PROTOCOL_CRC_LEN);
    uint8_t byte;
    CHECK(!pico_uart_transport_pop_tx_byte(&transport, &byte));
}

int main(void) {
    test_init_enables_rx_fifo_and_clears_stale_rsr();
    test_one_irq_drains_multi_byte_fifo();
    test_genuine_rsr_error_still_latches_fault();
    test_tx_task_drains_queued_bytes();
    return failures == 0 ? 0 : 1;
}
