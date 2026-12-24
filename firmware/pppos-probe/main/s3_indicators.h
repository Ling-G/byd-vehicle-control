#pragma once

#include <stdbool.h>

// Called only by the serial console task, which also owns UART0 writes.
void s3_indicators_init(void);
void s3_indicators_serial_activity(void);
bool s3_indicators_prepare_uart_reply(void);
void s3_indicators_poll(bool uart_ready, bool serial_busy);
