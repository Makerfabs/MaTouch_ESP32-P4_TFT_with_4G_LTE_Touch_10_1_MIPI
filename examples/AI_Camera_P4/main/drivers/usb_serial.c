#include "usb_serial.h"

#include "driver/uart.h"
#include "esp_check.h"

#define CAPTURE_UART_PORT           UART_NUM_0
#define CAPTURE_UART_BAUD_RATE      115200
#define CAPTURE_UART_RX_BUFFER_SIZE 512
#define CAPTURE_UART_TX_BUFFER_SIZE (32 * 1024)
#define CAPTURE_WRITE_CHUNK_SIZE    1024

esp_err_t usb_serial_init(void)
{
    if (uart_is_driver_installed(CAPTURE_UART_PORT)) {
        return ESP_OK;
    }
    const uart_config_t config = {
        .baud_rate = CAPTURE_UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_param_config(CAPTURE_UART_PORT, &config),
                        "capture_uart",
                        "UART0 config failed");
    return uart_driver_install(CAPTURE_UART_PORT,
                               CAPTURE_UART_RX_BUFFER_SIZE,
                               CAPTURE_UART_TX_BUFFER_SIZE,
                               0,
                               NULL,
                               0);
}

int usb_serial_read_byte(uint8_t *byte, TickType_t timeout)
{
    return uart_read_bytes(CAPTURE_UART_PORT, byte, 1, timeout);
}

esp_err_t usb_serial_write_all(const void *data, size_t data_len, TickType_t timeout)
{
    (void)timeout;
    const uint8_t *bytes = (const uint8_t *)data;
    size_t offset = 0;
    while (offset < data_len) {
        size_t chunk_len = data_len - offset;
        if (chunk_len > CAPTURE_WRITE_CHUNK_SIZE) {
            chunk_len = CAPTURE_WRITE_CHUNK_SIZE;
        }
        int written = uart_write_bytes(CAPTURE_UART_PORT, bytes + offset, chunk_len);
        if (written <= 0) {
            return ESP_FAIL;
        }
        offset += (size_t)written;
    }
    return ESP_OK;
}

esp_err_t usb_serial_wait_tx_done(TickType_t timeout)
{
    return uart_wait_tx_done(CAPTURE_UART_PORT, timeout);
}
