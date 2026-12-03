# SmartPatientMonitor — ESP32-S3 IoT Monitoring Prototype

[![ESP32-S3 CI](https://github.com/michellesayi69/SmartPatientMonitor/actions/workflows/esp32-build.yml/badge.svg?branch=main)](https://github.com/michellesayi69/SmartPatientMonitor/actions/workflows/esp32-build.yml)

An ESP32-S3 embedded-systems prototype that generates simulated physiological
readings, performs on-device threshold checks, and sends readings and alerts
through MQTT. It demonstrates FreeRTOS task coordination, message queues,
network communication, and best-effort offline buffering.

**Important:** This is an educational prototype, not a medical device. It has
not been clinically validated. The current firmware uses simulated vitals;
physical sensor integration and physical-board validation are deferred.

## Project status

| Component | Status | Notes |
|---|---|---|
| ESP32-S3 firmware | CI compile passed; runtime not yet tested | Arduino/C++, ESP32 Arduino core 3.3.12 |
| FreeRTOS tasks and queues | CI compile passed; runtime not yet tested | Sensor, network, and alert/button tasks |
| MQTT communication | CI compile passed; broker integration not yet simulator-tested | PubSubClient, public broker, QoS 0 |
| Edge threshold checks | CI compile passed; runtime not yet tested | Heart-rate and SpO₂ demonstration thresholds |
| SPIFFS offline buffer | CI compile passed; storage/recovery not validated | Best-effort persistence and recovery safeguards |
| Simulated vitals | CI compile passed; simulator not yet run | Constrained random values, not real measurements |
| Wokwi setup | Configuration and firmware build prepared; simulator not yet run | ESP32-S3 DevKitC-1 stand-in |
| Browser dashboard logic | CI behavior tests passed | Mocked MQTT events, telemetry, threshold recovery, malformed payloads, and connection states |
| Physical sensors | Deferred | No physical sensor readings are currently collected |
| Deep sleep | Present in source but disabled and unvalidated | `ENABLE_DEEP_SLEEP 0` |
| Clinical validation | Not performed | Not intended for diagnosis or treatment |

## Architecture

```text
                  ESP32-S3
  ┌───────────────────────────────────────────┐
  │                                           │
  │  SensorTask ───────┐                      │
  │  (simulated data)  │                      │
  │                    ▼                      │
  │              Sensor Queue ──────┐         │
  │                                 │         │
  │  AlertTask ─── Alert Queue ─────┼──► NetworkTask
  │  (button/LED)                   │    (sole MQTT owner)
  │                                 │         │
  │                                 │         ├──► MQTT broker
  │                                 │         │
  │                                 └─────────┴──► SPIFFS buffer
  └───────────────────────────────────────────┘
```

The sensor and alert tasks enqueue messages. The network task owns all
PubSubClient operations and drains the alert queue before the sensor queue.
When publishing is unavailable or fails locally, it attempts to append the
message to SPIFFS.

## MQTT topics

| Topic | Direction | Payload |
|---|---|---|
| `patient/sensor` | Device → broker | JSON containing `hr`, `spo2`, and `temp` |
| `patient/alert` | Device → broker | `CRITICAL`, `ALARM_ON`, or `ALARM_OFF` |
| `patient/command` | Client → device | `ALARM_ON` or `ALARM_OFF` |

The public HiveMQ broker used by the demo is unauthenticated and unencrypted
on port 1883. Do not send real patient information or sensitive data through
this broker.

## Implemented behavior

- **FreeRTOS task separation:** sensor generation, network/MQTT handling, and
  button/LED handling run in separate tasks.
- **Queue-based communication:** sensor and alert tasks pass messages to the
  network task through FreeRTOS queues.
- **Single MQTT owner:** PubSubClient calls are kept in the network task;
  the MQTT callback is invoked through that task's `client.loop()`.
- **Bounded reconnect attempts:** MQTT connection attempts are rate-limited
  to one every five seconds while Wi-Fi is connected.
- **Edge threshold checks:** the firmware flags a critical state when
  heart rate is above 120 or SpO₂ is below 92. These are demonstration
  thresholds, not clinical recommendations.
- **Notification cooldown:** repeated notifications for a continuous
  critical state are rate-limited; a normal reading resets the notification
  cycle.
- **Best-effort offline buffering:** messages are appended to SPIFFS when
  the network is unavailable or a local publish attempt fails.
- **Remote and physical controls:** MQTT commands and the local button can
  change the alarm state. A subsequent sensor sample recalculates the state
  from the simulated readings.

## Buffering and recovery limitations

The buffer stores records as `topic|payload`, one record per line. During
replay, records are published in order until a publish failure or malformed
record is encountered. The remaining records are written to a temporary file,
verified, and then installed using a backup-file sequence.

- If a malformed record is encountered, it and all later records are
  preserved. That record blocks later replay until the buffer is manually
  inspected and repaired.
- Before appending a record, the firmware creates `/buffer.pending`.
  It removes the marker only after the append and file-size check succeed. If
  the marker remains at startup, the firmware disables buffering and
  preserves the files for manual inspection; it does not risk replaying a
  possibly partial final record.
- If both `/buffer.txt` and `/buffer.bak` exist at startup, the firmware
  preserves both and disables further buffering pending manual recovery. It
  does not guess which copy is authoritative.
- If power is lost during the file swap, recovery may require manual
  inspection. SPIFFS rename operations are not a transactional storage
  system, and this procedure is not crash-proof.
- If a message was published but power is lost before the buffer update is
  completed, that message may be published again after recovery.
- MQTT QoS 0 is best effort. A successful `client.publish()` return does not
  confirm that the broker received or stored the message.
- If SPIFFS is unavailable, full, or a write fails, messages can be lost.
  Messages can also be dropped if the in-memory queues fill.
- Only one queued message is handled per network-task iteration. Alert
  messages are given priority over sensor messages.

## SPIFFS first-time provisioning

The firmware calls `SPIFFS.begin(false)` so a mount failure does not trigger
automatic formatting and erase potentially recoverable data.

If the device's SPIFFS partition has never been formatted, perform a
**deliberate one-time formatting operation** using a dedicated provisioning
sketch for the correct ESP32 board and partition layout. That sketch should
mount SPIFFS without auto-formatting, explicitly call `SPIFFS.format()`,
check the result, and then stop. Upload the normal project firmware afterward.

**Warning:** Formatting erases all data stored in SPIFFS, including buffered
messages and recovery files. Never format a device if its buffer may contain
data you need to preserve. Do not use a general flash-erase operation as a
routine way to provision SPIFFS.

## Setup

1. Install the ESP32 Arduino board support package.
2. Install the PubSubClient and ArduinoJson libraries.
3. Create `firmware/secrets.h` with `WIFI_SSID` and `WIFI_PASSWORD`
   definitions. Keep this file out of Git; do not commit credentials.
4. Select the appropriate ESP32-S3 board and partition layout.
5. Provision SPIFFS once if required, following the warning above.
6. Build and upload `firmware/SmartPatientMonitor.ino`.

## Browser dashboard

The optional browser dashboard is in [`dashboard/index.html`](dashboard/index.html).
Open the file in a browser with an internet connection to view messages from
the public HiveMQ WebSocket broker. It subscribes to the same
`patient/sensor` and `patient/alert` topics as the firmware.

The dashboard is a demonstration interface for synthetic readings, not a
medical monitoring application. The broker and topic names are public and
shared; do not publish or display real patient information. Its displayed
threshold state is derived from each incoming simulated sample and is not a
clinical assessment.

Run the dependency-free dashboard behavior tests with `node dashboard/tests/dashboard.test.cjs`. They exercise telemetry rendering, threshold alerts, recovery, manual alarm messages, malformed payloads, and connection-state handling using a mocked MQTT client.

### Dashboard verification checklist

These are manual checks to perform; they are **not yet recorded as passed**:

- Confirm the dashboard connects and subscribes to both MQTT topics.
- Confirm new sensor JSON updates all three displayed values.
- Confirm an HR value above 120 or SpO₂ below 92 displays a critical demo state.
- Confirm a later normal sample clears the previous critical state.
- Confirm `ALARM_ON` and `ALARM_OFF` messages display their respective states.
- Confirm malformed sensor JSON does not break subsequent dashboard updates.
- Disconnect and restore network access to observe offline and reconnect messages.

## Wokwi simulation

A separate ESP32-S3 Wokwi project configuration is available in
[`simulation/wokwi/`](simulation/wokwi/README.md). It uses the Wokwi
ESP32-S3 DevKitC-1 as a family-level stand-in, with a button on GPIO 4 and an
external LED on GPIO 2. The simulation setup is prepared but has **not yet
been run or verified**.

The [original Wokwi project](https://wokwi.com/projects/464887465868320769)
is retained as a historical development reference. It uses older firmware
and an ESP32 DevKit board; it must not be presented as validation of the
revised ESP32-S3 firmware.

Wokwi's application-only firmware image is not sufficient evidence for
SPIFFS durability or recovery. Those behaviors require a matching flash
partition image and, ultimately, physical-board testing.

## Reproducible test checklist

The standard and Wokwi-targeted ESP32-S3 firmware builds and the
browser-dashboard behavior tests passed in
[successful main-branch CI run](https://github.com/michellesayi69/SmartPatientMonitor/actions/runs/47029819944).
The workflow also validates the Wokwi diagram, GPIO connections, and
compiled firmware/ELF paths. CI verifies both firmware builds and the
dashboard's mocked event-handling logic; it does not verify physical-board
runtime, actual Wokwi execution, broker availability, SPIFFS durability, or
power-loss recovery.

The compiler reported approximately 928 KB of application code for the
standard build (70% of the configured 1,310,720-byte application partition)
and 46,136 bytes of global variables (14% of 327,680 bytes). These are
compile-time size figures, not runtime memory or power measurements.

| Test | Environment | Procedure |
|---|---|---|
| Task startup and allocation | Wokwi / physical board | Start the compiled sketch and confirm tasks start without allocation errors |
| Initial Wi-Fi failure and recovery | Wokwi / physical board | Use invalid credentials, then restore valid credentials and observe reconnect attempts |
| First critical alert | Wokwi / physical board | Force a simulated reading above the HR threshold and check the Serial log |
| Cooldown reset | Wokwi / physical board | Trigger critical readings, return to normal, then trigger critical readings again |
| Queue priority and offline draining | Wokwi / physical board | Disconnect MQTT and observe alert/sensor queue handling and SPIFFS writes |
| Remote command | Wokwi / physical board | Publish `ALARM_ON` and `ALARM_OFF` to `patient/command` |
| Replay after reconnect | Physical board recommended | Create buffered records, reconnect, and inspect published topics and remaining buffer |
| Interrupted append recovery | Physical board | Interrupt power after `/buffer.pending` is created and confirm startup preserves the buffer and disables replay |
| Interrupted swap recovery | Physical board | Interrupt power during replay and inspect `/buffer.txt`, `/buffer.bak`, and `/temp.txt` |
| Malformed record preservation | Physical board | Insert a malformed line and verify that it and later records remain preserved |
| SPIFFS write failure | Physical board | Simulate a full or failing filesystem and verify that the firmware reports failure without claiming delivery |

## Contribution and ownership

The project was designed and architected by Michelle Sayi. Coding and
implementation assistance was received during development. Contributions
included system design, architecture decisions, firmware/dashboard
integration, documentation, and the test/CI plan. The current CI verifies
firmware compilation, Wokwi configuration paths, and mocked dashboard
behavior. Physical-board runtime, actual Wokwi execution, broker integration,
SPIFFS durability, and power-loss recovery remain unverified.

## License

MIT — see the `LICENSE` file.
