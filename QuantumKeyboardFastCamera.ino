#include <Arduino.h>
#include <WiFi.h>
#include "QuantumKeyboard.h"

// Set the Wi-Fi network for the camera page here.
const char* WIFI_SSID = "(WIFI-SSD)";
const char* WIFI_PASS = "(WIFI-PASSWORD)";

bool wifiStarted = false;
bool webStarted = false;
unsigned long lastWebAttempt = 0;
constexpr unsigned long WEB_RETRY_MS = 5000;

void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println();
  Serial.println("QUANTUM KEYBOARD FAST CAMERA");
  Serial.println("Send t in Serial Monitor to test the speaker.");

  if (!psramFound()) {
    Serial.println("ERROR: PSRAM NOT FOUND");
    return;
  }
  if (!allocateCameraBuffers() || !allocateDetectionBuffers()) {
    Serial.println("ERROR: MEMORY ALLOCATION FAILED");
    return;
  }
  if (!prepareSpeakerAudio()) {
    Serial.println("Could not prepare piano recordings for the ESP32 speaker.");
  }

  Serial.println("Initializing camera...");
  if (!initializeCamera()) {
    Serial.println("CAMERA INITIALIZATION FAILED");
    return;
  }
  if (!startKeyboardCapture()) {
    Serial.println("CAMERA CAPTURE FAILED TO START");
    return;
  }
  Serial.println("Paper keyboard started. Keep all eight circles clear for calibration.");

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  wifiStarted = true;
  Serial.println("Looking for Wi-Fi for the optional camera page.");
}

void loop() {
  if (Serial.available() > 0) {
    int command = Serial.read();
    if (command == 't' || command == 'T') playSpeakerTest();
  }
  // Initialize the I2S speaker on the same task as the manual speaker test.
  startSpeakerOnTouch(currentSpeakerNotes());
  unsigned long now = millis();
  if (wifiStarted && !webStarted &&
      (!lastWebAttempt || now - lastWebAttempt >= WEB_RETRY_MS) &&
      WiFi.status() == WL_CONNECTED) {
    lastWebAttempt = now;
    webStarted = startKeyboardWeb();
    if (webStarted) {
      Serial.print("Website: http://");
      Serial.println(WiFi.localIP());
    } else {
      Serial.println("Camera website failed to start. The paper keyboard is still running.");
    }
  }
  delay(1);
}

