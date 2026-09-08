#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

/* CH340K transport on ESP32-P4 UART0: TX=GPIO37, RX=GPIO38. */
esp_err_t usb_serial_init(void);
int usb_serial_read_byte(uint8_t *byte, TickType_t timeout);
esp_err_t usb_serial_write_all(const void *data, size_t data_len, TickType_t timeout);
esp_err_t usb_serial_wait_tx_done(TickType_t timeout);
