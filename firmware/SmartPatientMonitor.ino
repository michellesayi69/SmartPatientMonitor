/*
 * SmartPatientMonitor - ESP32-S3 firmware
 *
 * Prototype using simulated vitals. Not a clinically validated device.
 * PubSubClient is owned exclusively by networkTask.
 */

#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <FS.h>
#include <SPIFFS.h>
#include <string.h>

#include "secrets.h"  // Keep this file local; never commit credentials.

// ================= MQTT =================
const char* mqtt_server = "broker.hivemq.com";
const int mqtt_port = 1883;
const unsigned long MQTT_RETRY_INTERVAL_MS = 5000;

// ================= Pins =================
const int LED_PIN = 2;
const int BUTTON_PIN = 4;

// ================= Thresholds =================
const int CRITICAL_HR = 120;
const int CRITICAL_SPO2 = 92;
const int NORMAL_HR_MIN = 60;
const int NORMAL_HR_MAX = 100;
const int NORMAL_SPO2_MIN = 95;
const float NORMAL_TEMP_MAX = 38.0;

// ================= Power =================
#define ENABLE_DEEP_SLEEP 0
const unsigned long STABLE_SLEEP_MS = 10000;

// ================= State and concurrency =================
portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;
bool alarmActive = false;
bool hasSentAlert = false;
unsigned long lastAlertTime = 0;
const unsigned long ALERT_COOLDOWN_MS = 10000;

bool spiffsAvailable = false;
bool spiffsRecoveryRequired = false;

QueueHandle_t sensorQueue = NULL;
QueueHandle_t alertQueue = NULL;

typedef struct {
  char topic[32];
  char payload[128];
} AppMessage;

TaskHandle_t sensorTaskHandle = NULL;
TaskHandle_t networkTaskHandle = NULL;
TaskHandle_t alertTaskHandle = NULL;

WiFiClient espClient;
PubSubClient client(espClient);

// ================= SPIFFS helpers =================

// Write one complete topic|payload record followed by an explicit LF.
// File.close() returns void in the ESP32 Arduino FS API, so write counts
// and getWriteError() are checked before closing.
bool writeRecord(File& file, const char* topic, const char* payload) {
  const size_t topicLen = strnlen(topic, sizeof(AppMessage::topic));
  const size_t payloadLen = strnlen(payload, sizeof(AppMessage::payload));
  if (topicLen == 0 || topicLen >= sizeof(AppMessage::topic) ||
      payloadLen == 0 || payloadLen >= sizeof(AppMessage::payload)) {
    return false;
  }

  const uint8_t separator = '|';
  const uint8_t newline = '\n';

  const bool ok =
      file.write(reinterpret_cast<const uint8_t*>(topic), topicLen) == topicLen &&
      file.write(&separator, 1) == 1 &&
      file.write(reinterpret_cast<const uint8_t*>(payload), payloadLen) == payloadLen &&
      file.write(&newline, 1) == 1 &&
      file.getWriteError() == 0;
  return ok;
}

void markSpiffsRecoveryRequired(const char* reason);

bool saveToBuffer(const AppMessage& msg) {
  if (!spiffsAvailable || spiffsRecoveryRequired) return false;

  // Persist an intent marker before appending. If power is lost during the
  // append or before the marker is removed, startup will stop and preserve
  // the files for manual inspection rather than replaying a partial record.
  if (SPIFFS.exists("/buffer.pending")) {
    markSpiffsRecoveryRequired("pending append marker already exists");
    return false;
  }

  File marker = SPIFFS.open("/buffer.pending", FILE_WRITE);
  if (!marker) return false;
  marker.close();

  File markerCheck = SPIFFS.open("/buffer.pending", FILE_READ);
  if (!markerCheck) {
    markSpiffsRecoveryRequired("could not verify pending append marker");
    return false;
  }
  const bool markerValid = markerCheck.size() == 0;
  markerCheck.close();
  if (!markerValid) {
    markSpiffsRecoveryRequired("pending append marker is invalid");
    return false;
  }

  File file = SPIFFS.open("/buffer.txt", FILE_APPEND);
  if (!file) {
    markSpiffsRecoveryRequired("could not open buffer after creating pending marker");
    return false;
  }

  const size_t originalSize = file.size();
  const size_t expectedRecordSize =
      strlen(msg.topic) + 1 + strlen(msg.payload) + 1;
  const bool written = writeRecord(file, msg.topic, msg.payload);
  file.close();
  if (!written) {
    markSpiffsRecoveryRequired("buffer append failed; pending marker retained");
    return false;
  }

  // Verify the exact expected growth, not merely that the file is non-empty.
  File verify = SPIFFS.open("/buffer.txt", FILE_READ);
  if (!verify) {
    markSpiffsRecoveryRequired("could not reopen buffer after append");
    return false;
  }
  const bool sizeLooksValid =
      verify.size() == originalSize + expectedRecordSize;
  verify.close();
  if (!sizeLooksValid) {
    markSpiffsRecoveryRequired("buffer size did not match the appended record");
    return false;
  }

  if (!SPIFFS.remove("/buffer.pending")) {
    markSpiffsRecoveryRequired("append verified but pending marker could not be removed");
    return false;
  }
  return true;
}

// FNV-1a checksum used only to compare the replacement file with the exact
// bytes written during this replay. It is an integrity check, not encryption.
uint32_t checksumFile(File& file) {
  uint32_t hash = 2166136261UL;
  while (file.available()) {
    const int value = file.read();
    if (value < 0) break;
    hash ^= static_cast<uint8_t>(value);
    hash *= 16777619UL;
  }
  return hash;
}

void markSpiffsRecoveryRequired(const char* reason) {
  spiffsRecoveryRequired = true;
  spiffsAvailable = false;
  Serial.print("CRITICAL: SPIFFS recovery required: ");
  Serial.println(reason);
}

// Called once after mounting. Never formats or deletes an existing backup.
void prepareSpiffsFiles() {
  const bool hasBuffer = SPIFFS.exists("/buffer.txt");
  const bool hasBackup = SPIFFS.exists("/buffer.bak");
  const bool hasTemp = SPIFFS.exists("/temp.txt");
  const bool hasPendingAppend = SPIFFS.exists("/buffer.pending");

  if (hasPendingAppend) {
    markSpiffsRecoveryRequired(
        "pending append marker exists; buffer may contain a partial record");
    return;
  }

  if (hasBackup && hasBuffer) {
    markSpiffsRecoveryRequired(
        "both /buffer.txt and /buffer.bak exist; preserving both for manual recovery");
    return;
  }

  if (hasBackup && !hasBuffer) {
    if (!SPIFFS.rename("/buffer.bak", "/buffer.txt")) {
      markSpiffsRecoveryRequired("could not restore /buffer.bak");
      return;
    }
    Serial.println("Recovered original buffer from /buffer.bak.");
    // The backup was restored. A leftover temp file is not authoritative.
    if (SPIFFS.exists("/temp.txt")) SPIFFS.remove("/temp.txt");
    return;
  }

  if (!hasBuffer && hasTemp) {
    markSpiffsRecoveryRequired(
        "orphaned /temp.txt exists without an original buffer; preserving it");
    return;
  }

  // With the original buffer present and no backup, a temp file is from an
  // interrupted pre-swap attempt. The original remains authoritative.
  if (hasBuffer && hasTemp) {
    if (!SPIFFS.remove("/temp.txt")) {
      markSpiffsRecoveryRequired("could not remove stale /temp.txt");
      return;
    }
  }
}

void replayBuffer() {
  if (!spiffsAvailable || spiffsRecoveryRequired ||
      !SPIFFS.exists("/buffer.txt")) {
    return;
  }

  // Do not overwrite or delete an earlier backup.
  if (SPIFFS.exists("/buffer.bak")) {
    markSpiffsRecoveryRequired("existing /buffer.bak must be inspected before replay");
    return;
  }

  // A stale temp file is safe to remove only because the original buffer
  // exists and no backup/swap is in progress.
  if (SPIFFS.exists("/temp.txt") && !SPIFFS.remove("/temp.txt")) {
    markSpiffsRecoveryRequired("could not clear stale /temp.txt");
    return;
  }

  File source = SPIFFS.open("/buffer.txt", FILE_READ);
  File temp = SPIFFS.open("/temp.txt", FILE_WRITE);
  if (!source || !temp) {
    if (source) source.close();
    if (temp) temp.close();
    markSpiffsRecoveryRequired("could not open replay files");
    return;
  }

  bool preserveRemainder = false;
  bool writeFailed = false;
  size_t expectedBytes = 0;
  uint32_t expectedHash = 2166136261UL;

  while (source.available()) {
    String line = source.readStringUntil('\n');

    // Remove only CR from CRLF input. Do not trim or alter payload whitespace.
    if (line.endsWith("\r")) line.remove(line.length() - 1);

    if (line.length() == 0) continue;

    const int separator = line.indexOf('|');
    bool keepThisRecord = preserveRemainder;

    if (separator <= 0) {
      Serial.println("Malformed record encountered; preserving it and all later records.");
      preserveRemainder = true;
      keepThisRecord = true;
    } else if (!preserveRemainder) {
      if (!client.connected()) {
        preserveRemainder = true;
        keepThisRecord = true;
      } else {
        const String topic = line.substring(0, separator);
        const String payload = line.substring(separator + 1);
        if (!client.publish(topic.c_str(), payload.c_str())) {
          preserveRemainder = true;
          keepThisRecord = true;
        }
      }
    }

    if (keepThisRecord) {
      const size_t lineLen = line.length();
      const uint8_t newline = '\n';
      const bool lineWritten =
          temp.write(reinterpret_cast<const uint8_t*>(line.c_str()), lineLen) == lineLen &&
          temp.write(&newline, 1) == 1 &&
          temp.getWriteError() == 0;

      if (!lineWritten) {
        writeFailed = true;
        break;
      }

      expectedBytes += lineLen + 1;
      for (size_t i = 0; i < lineLen; ++i) {
        expectedHash ^= static_cast<uint8_t>(line[i]);
        expectedHash *= 16777619UL;
      }
      expectedHash ^= newline;
      expectedHash *= 16777619UL;
    }
  }

  source.close();
  temp.close();

  if (writeFailed) {
    markSpiffsRecoveryRequired("temporary replay write failed; original buffer retained");
    return;
  }

  if (!preserveRemainder) {
    // All records were handed to PubSubClient. QoS 0 does not confirm broker
    // receipt. If removal fails, a later replay may publish duplicates.
    if (!SPIFFS.remove("/temp.txt")) {
      markSpiffsRecoveryRequired("could not remove empty replay temp file");
      return;
    }
    if (!SPIFFS.remove("/buffer.txt")) {
      markSpiffsRecoveryRequired("published buffer could not be removed; duplicates may occur");
      return;
    }
    Serial.println("Buffer replay completed (QoS 0 best effort).");
    return;
  }

  // Verify the complete temp file before moving the original.
  File tempCheck = SPIFFS.open("/temp.txt", FILE_READ);
  if (!tempCheck) {
    markSpiffsRecoveryRequired("could not reopen temporary replay file");
    return;
  }
  const bool tempValid =
      tempCheck.size() == expectedBytes &&
      checksumFile(tempCheck) == expectedHash;
  tempCheck.close();

  if (!tempValid) {
    markSpiffsRecoveryRequired("temporary replay file failed size/checksum verification");
    return;
  }

  // Two-step swap. If power fails between renames, startup preserves/reports
  // both files rather than guessing which copy is authoritative.
  if (!SPIFFS.rename("/buffer.txt", "/buffer.bak")) {
    markSpiffsRecoveryRequired("could not move original buffer to backup");
    return;
  }

  if (!SPIFFS.rename("/temp.txt", "/buffer.txt")) {
    Serial.println("Replacement rename failed; attempting to restore original backup.");
    if (!SPIFFS.rename("/buffer.bak", "/buffer.txt")) {
      markSpiffsRecoveryRequired("replacement and backup restore failed; backup retained");
    } else {
      markSpiffsRecoveryRequired("replacement failed; original buffer restored");
    }
    return;
  }

  // Verify the replacement after rename before deleting the original backup.
  File replacement = SPIFFS.open("/buffer.txt", FILE_READ);
  if (!replacement) {
    markSpiffsRecoveryRequired("replacement buffer cannot be reopened; backup retained");
    return;
  }
  const bool replacementValid =
      replacement.size() == expectedBytes &&
      checksumFile(replacement) == expectedHash;
  replacement.close();

  if (!replacementValid) {
    markSpiffsRecoveryRequired("replacement buffer failed verification; backup retained");
    return;
  }

  if (!SPIFFS.remove("/buffer.bak")) {
    markSpiffsRecoveryRequired("replacement verified but original backup could not be removed");
    return;
  }

  Serial.println("Replay interrupted; unsent records preserved in replacement buffer.");
}

// ================= Alarm state =================
void checkThresholds(int hr, int spo2) {
  const bool isCritical = (hr > CRITICAL_HR || spo2 < CRITICAL_SPO2);
  const unsigned long now = millis();
  bool shouldNotify = false;

  portENTER_CRITICAL(&stateMux);
  alarmActive = isCritical;

  if (isCritical) {
    if (!hasSentAlert || (now - lastAlertTime > ALERT_COOLDOWN_MS)) {
      shouldNotify = true;
    }
  } else {
    // A normal reading starts a new notification cycle.
    hasSentAlert = false;
  }
  portEXIT_CRITICAL(&stateMux);

  if (shouldNotify) {
    AppMessage alertMsg = {};
    strlcpy(alertMsg.topic, "patient/alert", sizeof(alertMsg.topic));
    strlcpy(alertMsg.payload, "CRITICAL", sizeof(alertMsg.payload));

    if (xQueueSend(alertQueue, &alertMsg, 0) == pdTRUE) {
      portENTER_CRITICAL(&stateMux);
      lastAlertTime = now;
      hasSentAlert = true;
      portEXIT_CRITICAL(&stateMux);
      Serial.println("Critical alert queued.");
    } else {
      Serial.println("Alert queue full; critical notification not queued.");
    }
  }
}

// ================= MQTT callback =================
// PubSubClient invokes this from networkTask through client.loop().
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String cmd;
  cmd.reserve(length);
  for (unsigned int i = 0; i < length; ++i) {
    cmd += static_cast<char>(payload[i]);
  }

  bool doUpdate = false;
  bool newState = false;

  if (cmd == "ALARM_ON") {
    newState = true;
    doUpdate = true;
  } else if (cmd == "ALARM_OFF") {
    newState = false;
    doUpdate = true;
  }

  if (doUpdate) {
    portENTER_CRITICAL(&stateMux);
    alarmActive = newState;
    portEXIT_CRITICAL(&stateMux);
    Serial.print("Remote command received: ");
    Serial.println(cmd);
  }
}

// ================= Task 1: Sensor =================
void sensorTask(void* pv) {
  int hr = 75;
  int spo2 = 98;
  float temp = 37.0;

  while (true) {
    hr = constrain(hr + random(-4, 5), 50, 140);
    spo2 = constrain(spo2 + random(-2, 3), 90, 100);
    temp = constrain(temp + random(-5, 6) / 10.0, 35.0, 39.5);

    JsonDocument doc;
    doc["hr"] = hr;
    doc["spo2"] = spo2;
    doc["temp"] = temp;

    AppMessage msg = {};
    strlcpy(msg.topic, "patient/sensor", sizeof(msg.topic));
    serializeJson(doc, msg.payload);

    // Diagnostic output for simulator testing.
    Serial.println(msg.payload);

    if (xQueueSend(sensorQueue, &msg, 0) != pdTRUE) {
      Serial.println("Sensor queue full; reading dropped.");
    }

    checkThresholds(hr, spo2);

#if ENABLE_DEEP_SLEEP
    bool currentAlarm;
    portENTER_CRITICAL(&stateMux);
    currentAlarm = alarmActive;
    portEXIT_CRITICAL(&stateMux);

    if (!currentAlarm &&
        hr >= NORMAL_HR_MIN && hr <= NORMAL_HR_MAX &&
        spo2 >= NORMAL_SPO2_MIN && temp <= NORMAL_TEMP_MAX) {
      esp_sleep_enable_timer_wakeup(STABLE_SLEEP_MS * 1000ULL);
      esp_deep_sleep_start();
    }
#endif

    vTaskDelay(2000 / portTICK_PERIOD_MS);
  }
}

// ================= Task 2: Network =================
void networkTask(void* pv) {
  AppMessage msg;
  unsigned long lastWifiAttempt = 0;
  unsigned long lastMqttAttempt = 0;

  while (true) {
    bool connected = false;

    if (WiFi.status() == WL_CONNECTED) {
      if (!client.connected() &&
          (lastMqttAttempt == 0 ||
           millis() - lastMqttAttempt >= MQTT_RETRY_INTERVAL_MS)) {
        lastMqttAttempt = millis();
        Serial.println("MQTT connecting...");
        if (client.connect("ESP32_SmartPatientMonitor")) {
          client.subscribe("patient/command");
          replayBuffer();
          Serial.println("MQTT connection established.");
        }
      }
      connected = client.connected();
    } else if (lastWifiAttempt == 0 || millis() - lastWifiAttempt >= 5000) {
      Serial.println("Wi-Fi reconnect attempt...");
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      lastWifiAttempt = millis();
    }

    // Alerts are drained before sensor readings. Both queues are drained even
    // while offline, so the network task can move messages into SPIFFS.
    bool handledMessage = false;

    if (xQueueReceive(alertQueue, &msg, 0) == pdTRUE) {
      if (!connected || !client.publish(msg.topic, msg.payload)) {
        if (!saveToBuffer(msg)) {
          Serial.println("CRITICAL: Alert could not be buffered.");
        }
      }
      handledMessage = true;
    }

    if (!handledMessage && xQueueReceive(sensorQueue, &msg, 0) == pdTRUE) {
      if (!connected || !client.publish(msg.topic, msg.payload)) {
        if (!saveToBuffer(msg)) {
          Serial.println("CRITICAL: Sensor reading could not be buffered.");
        }
      }
    }

    if (connected) client.loop();
    vTaskDelay(100 / portTICK_PERIOD_MS);
  }
}

// ================= Task 3: Alert button and LED =================
void alertTask(void* pv) {
  bool lastButton = HIGH;

  while (true) {
    bool currentAlarm;
    portENTER_CRITICAL(&stateMux);
    currentAlarm = alarmActive;
    portEXIT_CRITICAL(&stateMux);

    digitalWrite(LED_PIN, currentAlarm ? HIGH : LOW);

    const bool button = digitalRead(BUTTON_PIN);
    if (button == LOW && lastButton == HIGH) {
      portENTER_CRITICAL(&stateMux);
      alarmActive = !alarmActive;
      const bool newState = alarmActive;
      portEXIT_CRITICAL(&stateMux);

      AppMessage buttonMsg = {};
      strlcpy(buttonMsg.topic, "patient/alert", sizeof(buttonMsg.topic));
      strlcpy(buttonMsg.payload, newState ? "ALARM_ON" : "ALARM_OFF",
              sizeof(buttonMsg.payload));

      if (xQueueSend(alertQueue, &buttonMsg, 0) != pdTRUE) {
        Serial.println("Alert queue full; button command dropped.");
      }
      vTaskDelay(200 / portTICK_PERIOD_MS);
    }

    lastButton = button;
    vTaskDelay(100 / portTICK_PERIOD_MS);
  }
}

// ================= Setup =================
void setup() {
  Serial.begin(115200);
  delay(500);

  pinMode(LED_PIN, OUTPUT);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  digitalWrite(LED_PIN, LOW);

  // Do not auto-format: formatting on mount failure could erase buffered data.
  if (!SPIFFS.begin(false)) {
    Serial.println("SPIFFS mount failed. Offline buffering disabled.");
    spiffsAvailable = false;
  } else {
    spiffsAvailable = true;
    prepareSpiffsFiles();
    Serial.println(spiffsAvailable
                       ? "SPIFFS mounted and ready."
                       : "SPIFFS mounted, but buffering is disabled pending recovery.");
  }

  sensorQueue = xQueueCreate(20, sizeof(AppMessage));
  alertQueue = xQueueCreate(10, sizeof(AppMessage));

  if (sensorQueue == NULL || alertQueue == NULL) {
    Serial.println("CRITICAL: FreeRTOS queue creation failed; halting.");
    while (true) vTaskDelay(1000 / portTICK_PERIOD_MS);
  }

  WiFi.mode(WIFI_STA);
  client.setServer(mqtt_server, mqtt_port);
  client.setCallback(mqttCallback);

  const BaseType_t sensorCreated =
      xTaskCreatePinnedToCore(sensorTask, "SensorTask", 4096, NULL, 1,
                              &sensorTaskHandle, 1);
  const BaseType_t networkCreated =
      xTaskCreatePinnedToCore(networkTask, "NetworkTask", 6144, NULL, 2,
                              &networkTaskHandle, 1);
  const BaseType_t alertCreated =
      xTaskCreatePinnedToCore(alertTask, "AlertTask", 2048, NULL, 1,
                              &alertTaskHandle, 1);

  if (sensorCreated != pdPASS || networkCreated != pdPASS ||
      alertCreated != pdPASS) {
    Serial.println("CRITICAL: FreeRTOS task creation failed; halting.");
    while (true) vTaskDelay(1000 / portTICK_PERIOD_MS);
  }

  Serial.println("FreeRTOS tasks started.");
}

void loop() {
  vTaskDelay(portMAX_DELAY);
}
