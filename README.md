# Quantum Keyboard ESP32

**GitHub description:** ESP32-S3 paper piano with automatic eight-key detection, simultaneous note playback, and an optional Wi-Fi camera page.

Quantum Keyboard is a camera-based paper piano. An ESP32-S3-CAM with an OV2640 camera watches an A4 sheet printed with eight note circles, from C4 through C5. The firmware finds the circle layout, detects fingers over the printed keys, and plays the corresponding recordings through an I²S amplifier and speaker. Multiple notes can play at the same time.

The camera and speaker operate on the board. Wi-Fi is only needed for the optional local camera/status page; an internet connection is not required for playing notes.

## Hardware

- ESP32-S3-CAM N16R8 board with OV2640 camera (16 MB flash and 8 MB PSRAM)
- MAX98357A I²S mono amplifier
- 8 Ω speaker
- USB power supply and USB cable
- Breadboard and jumper wires
- Printed A4 eight-key sheet and a stable overhead camera mount

### Amplifier wiring

| ESP32-S3-CAM | MAX98357A |
| --- | --- |
| GPIO 14 | BCLK |
| GPIO 2 | LRC / WS |
| GPIO 1 | DIN |
| 5 V | VIN |
| GND | GND |
| — | Connect the speaker between OUT+ and OUT− |

Keep both speaker terminals isolated from GND. The OV2640 connects to the board through its camera ribbon connector.

## Arduino IDE setup

1. Install the Espressif **Arduino-ESP32** board package and select an ESP32-S3 board definition that matches the camera module. Enable the board's PSRAM and configure its flash/PSRAM type for the N16R8 module.
2. Make sure the ESP32 libraries and compatible decoder libraries provide these headers used by the sketch: `esp_camera.h`, `esp_jpeg_dec.h`, `img_converters.h`, `jpeg_decoder.h`, `ESP_I2S.h`, and `mp3dec.h`.
3. Open `QuantumKeyboardFastCamera.ino` in Arduino IDE. Keep the `.ino`, `.cpp`, and `.h` files together in this sketch folder.
4. Select the ESP32-S3 board and serial port, then compile and upload.
5. Open Serial Monitor at **115200 baud**. Keep the printed circles uncovered while the board calibrates. Keep the complete sheet and its divider lines in the camera view under steady lighting.
6. Touch the printed circles to play C4, D4, E4, F4, G4, A4, B4, and C5. Send `t` in Serial Monitor to run the speaker test.

For the browser page, configure the Wi-Fi credentials locally in the `.ino` file. When connected to the same local network, the device prints its address in Serial Monitor; open `http://<device-address>` in a browser. The page shows camera and key status and can request a rescan.

> **Before publishing:** The sketch currently contains local Wi-Fi credentials in `QuantumKeyboardFastCamera.ino`. Replace or remove those values before committing the source to a public repository. Do not put real passwords in this README or in committed code.

## How circle detection works

At startup, the firmware searches the camera image for the first and last printed circles, predicts the six circles between them, and checks the circle and divider pattern. After it accepts the layout, it stores the circle centers and an unobstructed RGB565 background image in PSRAM. While playing, it compares each live key area against that reference and applies changed-pixel and skin-color thresholds. A qualifying key changes the active-note state; two consecutive qualifying frames are required to press or release a key. The detector uses image coverage, so it does not measure physical contact or key pressure. Shadows, lighting changes, and fingers covering neighboring circles can affect detection.

## Audio

Eight compressed mono MP3 clips are embedded in `PianoSamples.h`. At startup, `Speaker.cpp` decodes them to 16-bit PCM in PSRAM. The speaker task mixes active notes and sends 32 kHz stereo I²S data to the MAX98357A. The amplifier drives the speaker from its OUT+ and OUT− terminals.

## Source files

| File | Role |
| --- | --- |
| `QuantumKeyboardFastCamera.ino` | Startup, optional Wi-Fi connection, browser startup, and main loop |
| `Camera.cpp` | Camera initialization, fallback capture modes, JPEG decoding, and frame handling |
| `PadDetection.cpp` | Circle search/calibration, finger detection, key state, and C4–C5 mapping |
| `Speaker.cpp` | MP3 decoding, concurrent note mixing, and I²S speaker output |
| `KeyboardWeb.cpp` | Local HTTP server and camera/status endpoints |
| `CameraPage.h` | Embedded browser page HTML, CSS, and JavaScript |
| `QuantumKeyboard.h` | Shared types, constants, and module declarations |
| `PianoSamples.h` | Embedded compressed piano audio clips |

## Repository notes

- Keep the Arduino sketch folder name the same as the main `.ino` filename: `QuantumKeyboardFastCamera`.
- Keep the full sketch module set together when copying or cloning the project; the `.ino` alone is not sufficient to build it.
- The firmware expects PSRAM. It stops during setup if PSRAM is not detected or required image buffers cannot be allocated.
- Detection quality depends on the whole printed pattern being visible and reasonably even lighting. The paper may move within the camera view, but the camera should remain fixed and all eight circles should be clear during calibration.
