#ifndef PICO_KEYBOARD_TEST_HARDWARE_GPIO_H
#define PICO_KEYBOARD_TEST_HARDWARE_GPIO_H

// Host-test stand-in for pico-sdk's hardware/gpio.h: only the pin-function
// call uart_transport_pico.c makes, recorded by the test's fake.

#include <stdint.h>

typedef enum {
    GPIO_FUNC_XIP = 0,
    GPIO_FUNC_SPI = 1,
    GPIO_FUNC_UART = 2,
    GPIO_FUNC_NULL = 0x1f,
} gpio_function_t;

void gpio_set_function(uint32_t gpio, gpio_function_t fn);

#endif  // PICO_KEYBOARD_TEST_HARDWARE_GPIO_H
