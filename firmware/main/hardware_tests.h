#pragma once

void hardware_tests_init(void);
void hardware_tests_run(void);
void hardware_tests_print_status(void);
/* Poll at least every 20 ms after startup: BOOT debounce and RGB sequence. */
void hardware_tests_poll(void);
/* Requires a user-installed jumper between GPIO12 and GPIO13. */
void hardware_tests_gpio_loopback(void);
