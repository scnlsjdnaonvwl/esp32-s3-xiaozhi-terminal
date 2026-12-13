#pragma once

/* Call once after NVS has been initialized. Radio services remain active. */
void radio_tests_run(void);

/* Safe to call from the main task while radio callbacks are running. */
void radio_tests_print_status(void);
