# Makerfabs MaTouch ESP32-P4 10.1-inch MIPI

This port targets the Makerfabs MaTouch ESP32-P4 TFT with 4G LTE Touch 10.1 MIPI board, with a JD9365 display, GT911 touch controller, ES8311 audio codec, 16 MB flash, and 32 MB PSRAM. It requires ESP-IDF **v5.5.3** and an ESP32-P4 revision **v3.1 or later**.

The firmware reuses the project's 1280 × 800 P4 aquarium, PPA display path, GT911 touch gestures, offline AI, sound effects, and NVS saves. The board is selected with `CONFIG_POCKET_TANK_MATOUCH_P4`, and its firmware identifier is `matouchp4101`.

OTA is not implemented in this build. The Updates page remains available and displays `NO INTERNET OTA IN THIS BUILD`, with instructions to build and flash through VSCode over USB/UART. The Tank Link entry also remains visible and opens an unavailable notice; wireless communication is not supported by this build. Wi-Fi time sync, 4G, Ethernet, and camera support are not connected. Offline time follows the project's existing behavior and is not guaranteed to remain accurate after power loss.

## Hardware adaptation references

The board adaptation was based on these directories in the Makerfabs-provided examples:

- `examples/idf/common_components/esp32_p4_function_ev_board/`
- `examples/idf/common_components/esp_lcd_jd9365/`
- `examples/idf/common_components/esp_lcd_touch_gt911/`
- `examples/idf/esp_brookesia_phone/sdkconfig` (ESP-IDF 5.5.3)

| Function | Board configuration |
| --- | --- |
| I2C SDA / SCL | GPIO7 / GPIO8 |
| LCD backlight | GPIO23, LEDC PWM |
| LCD reset | No GPIO; the JD9365 is reset in software |
| GT911 reset | GPIO22; hold low for 10 ms, release, then wait 50 ms; probe 0x5D / 0x14 |
| MIPI DSI | Two data lanes at 1500 Mbps; LDO3 at 2500 mV |
| Native display resolution | 800 × 1280; PPA rotates it to 1280 × 800 landscape |
| Pixel clock | 60 MHz; H sync/back/front = 20/20/40, V = 4/8/20 |
| I2S MCLK / BCLK / WS / DOUT | GPIO13 / GPIO12 / GPIO10 / GPIO9 |
| Amplifier enable | GPIO53 |

### Backlight PWM

The Makerfabs P4 function-board BSP configures backlight GPIO23 with `output_invert = 1`, 10-bit PWM, and a 20 kHz frequency. This port uses the same inversion and frequency. At 100% brightness it still outputs the maximum LEDC duty; the project's shared brightness curve and minimum duty are retained.

The panel initialization commands and delays from the vendor example are preserved in `firmware/main/display_matouch_p4_table.h`, together with the original license notice. The existing double DSI frame buffers, PPA chunked rotation, and display-cache synchronization are reused.

## Build and flash

Open the root `MaTouch-P4.code-workspace` file, or open the `firmware` directory in VSCode. Select ESP-IDF 5.5.3, target `esp32p4`, UART flashing, and the board's COM port, then run **Build** and **Flash**. No signing key or additional board-specific sdkconfig fragment is required.

For the full instructions, separate model-flashing command, and partition addresses, see the [root README](../README.md). The model and tokenizer are unchanged. The model remains at address `0x290000` and is not included in the normal project flash operation.

## Verification status

This port has been built and linked with ESP-IDF 5.5.3, and the application partition size has been checked. The DPI refresh path uses the `on_refresh_done` callback available in this IDF version. The model SHA-256 matches the recorded value, and the two tokenizer files match.

The board has not been connected or flashed here. Display orientation, backlight polarity, touch coordinates, and audio still need to be checked on the actual hardware.
