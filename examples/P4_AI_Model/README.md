# P4_AI: USB Camera AI Demo for MaTouch ESP32-P4

This project captures video from a USB UVC camera, displays a live preview, and runs AI inference on the ESP32-P4. The included gesture model detects **Paper, Rock, and Scissors**.

The application firmware and model are flashed separately. Complete both flashing steps before starting the demo.

## 1. Hardware Requirements

- A compatible MaTouch ESP32-P4 board with a JD9365 800 x 1280 LCD, 16 MB Flash, and PSRAM compatible with the included 200 MHz configuration.
- The included `sdkconfig` targets ESP32-P4 silicon revision 3.1 or later within the 3.x series. Check your board revision before flashing.
- A USB UVC camera supporting **640 x 480 MJPEG at 15 FPS**.
- A USB cable for programming and an appropriate connection for the camera to the board's USB host port.

The display and USB configuration are specific to this board. Other ESP32-P4 boards may require changes to `main/board/` and the project configuration.

## 2. Install ESP-IDF and Download the Project

Install **ESP-IDF 5.5.3** with the ESP32-P4 tools using the [official installation guide](https://docs.espressif.com/projects/esp-idf/en/v5.5.3/esp32p4/get-started/index.html).

Download this repository as a ZIP and extract it, or clone it with Git. Open an ESP-IDF 5.5.3 terminal and change to the extracted project directory containing `CMakeLists.txt`.

Run all commands below from that directory. The examples use PowerShell on Windows. Replace `COMx` with your board's programming port, such as `COM5`. On Linux or macOS, use the appropriate serial device path.

Confirm the environment:

```powershell
idf.py --version
```

Use ESP-IDF 5.5.3 for the documented configuration. Other versions have not been validated for these instructions.

## 3. Build the Firmware

Keep the supplied `sdkconfig` to use the current board settings. The project is already configured for `esp32p4`.

```powershell
idf.py -B buildidf build
```

The first build requires internet access to download components automatically, including ESP-DL **3.3.16** and TensorFlow Lite Micro. No separate local ESP-DL checkout is required.

Generated files are stored in `buildidf/`. A successful build produces `buildidf/P4_AI.bin` and the files needed by the ESP-IDF flashing command.

## 4. Flash the Application Firmware

Connect the board's programming port to your computer, then run:

```powershell
idf.py -B buildidf -p COMx flash
```

This command flashes the bootloader, partition table, and application. It does **not** flash the gesture model.

If the tool cannot connect, check the serial port, USB cable, and board-specific download-mode procedure.

## 5. Flash the Included Gesture Model

The ready-to-flash model package is included at `model/gesture_model.bin`. It uses a 192 x 192 RGB input and the labels `Paper`, `Rock`, and `Scissors`. You do not need to repackage it.

```powershell
esptool.py --chip esp32p4 -p COMx write_flash 0xA10000 model/gesture_model.bin
```

The model partition in `partitions.csv` starts at **0xA10000** and has a size of **0x400000 (4 MiB)**. This address must match the flashed partition table. Use the model package above, rather than a raw `.tflite` or `.espdl` file.

## 6. Start the Demo

Connect the camera to the board's USB host port, reset the board, and open the serial monitor:

```powershell
idf.py -B buildidf -p COMx monitor
```

The screen should display a centered 640 x 480 camera preview with detection boxes and labels when gestures are detected. The current preview orientation is rotated 180 degrees.

Serial output includes:

- `AI FPS`: completed inference cycles per second.
- `Invoke`: model execution time.
- `total`: processing time for one AI cycle.
- `Preview FPS`: camera preview frame rate.
- `PSRAM free`: available PSRAM.

Performance depends on the model, camera, and board configuration. Preview and inference run independently, so detection boxes may lag behind moving objects.

Press **Ctrl+]** to exit the serial monitor. Close it before flashing again.

## Updating the Firmware or Model

After changing the application code, rebuild and flash the firmware:

```powershell
idf.py -B buildidf build
idf.py -B buildidf -p COMx flash
```

To replace only a compatible model package, flash the new package to `0xA10000` and reset the board. Rebuilding the application is not required if the model is supported by the current firmware and fits the model partition. If you change the partition table, review both flashing steps and the model address.

## Optional: Package Your Own Model

Skip this section when using the included gesture model.

`tools/pack_model.py` packages supported TFLite or ESP-DL models for the model partition. Arbitrary model formats, output layouts, and operators are not automatically supported. To see the available profiles and options:

```powershell
python tools/pack_model.py --help
```

For ESP-DL packaging, the tool defaults to `managed_components/espressif__esp-dl`, located relative to the script. To download that component before building:

```powershell
idf.py -B buildidf reconfigure
```

You can use a separate ESP-DL 3.3.16 component directory with `--espdl-dir`. It must contain `spec/fbs.py`. For example, with a compatible one-class ESPDet model:

```powershell
python tools/pack_model.py --model ./my_model.espdl --espdl-dir ./external/esp-dl/esp-dl --profile espdl_espdet_v1 --labels cat --output model/my_model.bin
```

Replace the model path and labels with your actual model and its output class order. Explicit relative paths are resolved from the current working directory. TFLite packaging does not require the ESP-DL graph reader; application builds still require the ESP-DL component.

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| Component download fails | Check internet access to the Espressif component registry, then retry the build. |
| Flashing cannot connect | Check the serial port, close other serial tools, and follow the board's download-mode procedure. |
| Model initialization or SHA-256 verification fails | Flash `model/gesture_model.bin` again at `0xA10000` and confirm you used this project's partition table. |
| No camera preview | Check the USB host connection, camera power, and support for 640 x 480 MJPEG at 15 FPS. Review the camera modes in the serial log. |
| Preview works but no detections appear | Try clear Paper/Rock/Scissors gestures with suitable lighting and distance. Check the inference logs. |
| Display or orientation is incorrect | Confirm the board and panel match the configuration in `main/board/`. |

Dependency resolution and CMake configuration have been verified with the official ESP-DL component. A complete build and hardware test of the current distribution are still pending.
