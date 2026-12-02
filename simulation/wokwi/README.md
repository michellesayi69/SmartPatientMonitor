# SmartPatientMonitor — Wokwi simulation

This is a separate ESP32-S3 simulation setup for the revised firmware. It
does not replace or overwrite the original Wokwi project linked in the main
README.

## Board and circuit

The diagram uses Wokwi's `board-esp32-s3-devkitc-1` as an ESP32-S3-family
stand-in. It is not an exact electrical or board-layout model of the physical
ESP32-S3-NANO.

- GPIO 2 drives an external red LED through a 220 Ω resistor.
- GPIO 4 is connected to a momentary button and ground. The firmware uses
  `INPUT_PULLUP`, so pressing the button reads LOW.
- TX/RX are connected to Wokwi's serial monitor.

## Build the simulation firmware

Wokwi does not compile the Arduino sketch. Build the binary first from the
repository root using Arduino CLI, the ESP32 Arduino core version and library
versions pinned in `.github/workflows/esp32-build.yml`.

Before compiling, install the same board core and libraries used by CI:

```bash
arduino-cli core update-index
arduino-cli core install esp32:esp32@3.3.12
arduino-cli lib update-index
arduino-cli lib install "PubSubClient@2.8.0"
arduino-cli lib install "ArduinoJson@7.4.3"
```

1. Make a temporary sketch directory, for example
   `/tmp/SmartPatientMonitor`.
2. Copy `firmware/SmartPatientMonitor.ino` into that directory, naming it
   `SmartPatientMonitor.ino`.
3. Create a local `secrets.h` in that temporary directory with the Wokwi
   guest network settings:

   ```cpp
   #define WIFI_SSID "Wokwi-GUEST"
   #define WIFI_PASSWORD ""
   ```

   These are public simulator-network credentials, not private Wi-Fi
   credentials. Never put personal network credentials in this file or in
   Git.
4. Compile for the ESP32-S3 and write the output to the repository's
   `build/wokwi` directory:

   ```bash
   arduino-cli compile \
     --fqbn esp32:esp32:esp32s3 \
     --output-dir build/wokwi \
     /tmp/SmartPatientMonitor-Wokwi
   ```

5. Open this `simulation/wokwi` directory as the Wokwi project in VS Code
   with the Wokwi extension, then start the simulator. The paths in
   `wokwi.toml` point to the generated binary and ELF file.

The GitHub Actions workflow also builds a Wokwi-configured binary and
publishes it as a workflow artifact. Downloading that artifact is an
alternative to compiling locally. Extract the artifact into the repository's `build/` directory so that its `wokwi/` subdirectory lands at `build/wokwi`.

## What this simulation can help check

- ESP32-S3 firmware starts and FreeRTOS tasks are created.
- Serial output shows simulated heart-rate, SpO₂ and temperature readings.
- The GPIO 2 LED follows the alarm state.
- The GPIO 4 button toggles the alarm state.
- Wi-Fi connection and MQTT publishing can be explored using Wokwi's
  `Wokwi-GUEST` network and the project's public MQTT broker.

The firmware uses `SPIFFS.begin(false)`. Wokwi's application-only firmware
image may not reproduce the physical board's flash partition/filesystem
layout. Treat SPIFFS mounting and buffering as unverified unless a matching
full flash image and partition layout are explicitly supplied and tested.
This simulation is not evidence of power-loss recovery, flash durability,
physical sensor accuracy, or clinical validity.

## Test status

**Prepared, not yet simulator-verified.** The diagram and configuration have
been added to the review branch, but the simulation has not yet been run.
Do not describe it as Wokwi-tested until a real simulator run has been
completed and its results recorded.
