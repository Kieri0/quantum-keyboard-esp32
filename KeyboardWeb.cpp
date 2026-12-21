#include <Arduino.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include "esp_http_server.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "CameraPage.h"
#include "PianoSamples.h"
#include "QuantumKeyboard.h"

namespace {

constexpr size_t PREVIEW_CAPACITY = 128 * 1024;

struct PreviewFrame {
  PadLayout layout;
  const char* error;
  size_t length;
  uint32_t sequence;
  uint32_t captureUs;
  uint32_t decodeUs;
  uint32_t detectionUs;
  int activeKey;
  int changedPixels;
  uint8_t activeNotes;
  bool calibrated;
  bool usedFastDecoder;
};

uint8_t* latestJpeg = nullptr;
uint8_t* responseJpeg = nullptr;
SemaphoreHandle_t previewMutex = nullptr;
SemaphoreHandle_t previewAvailable = nullptr;
PreviewFrame latest = {};
std::atomic<bool> rescanRequested{false};
std::atomic<bool> previewEnabled{false};
bool captureStarted = false;

bool updatePreview() {
  bool publish = previewEnabled.load(std::memory_order_acquire);
  expireTouch();
  if (rescanRequested.exchange(false, std::memory_order_relaxed)) rescanPads();

  CameraFrame frame = {};
  const char* error = captureCameraFrame(frame);
  if (!error && publish && (!frame.jpeg || !frame.jpegLength || frame.jpegLength > PREVIEW_CAPACITY)) {
    error = "Invalid camera preview";
  }
  if (error) {
    trackKeyboard(nullptr);
    if (!publish) return false;
    xSemaphoreTake(previewMutex, portMAX_DELAY);
    latest.error = error;
    latest.length = 0;
    xSemaphoreGive(previewMutex);
    xSemaphoreGive(previewAvailable);
    return false;
  }

  uint32_t start = micros();
  if (frame.recalibrate) rescanPads();
  DetectionStatus state = trackKeyboard(frame.pixels);
  if (!publish) return true;
  uint32_t detectionUs = micros() - start;

  xSemaphoreTake(previewMutex, portMAX_DELAY);
  // The HTTP task copies this slot before sending so a slow client never owns it.
  memcpy(latestJpeg, frame.jpeg, frame.jpegLength);
  latest.length = frame.jpegLength;
  if (++latest.sequence == 0) ++latest.sequence;
  latest.error = nullptr;
  latest.captureUs = frame.captureUs;
  latest.decodeUs = frame.decodeUs;
  latest.detectionUs = detectionUs;
  latest.activeKey = state.activeKey;
  latest.changedPixels = state.changedPixels;
  latest.activeNotes = state.activeNotes;
  latest.calibrated = state.layout != nullptr;
  if (state.layout) latest.layout = *state.layout;
  latest.usedFastDecoder = frame.usedFastDecoder;
  xSemaphoreGive(previewMutex);
  xSemaphoreGive(previewAvailable);
  return true;
}

void cameraTask(void*) {
  while (true) {
    bool captured = updatePreview();
    vTaskDelay(captured ? 1 : pdMS_TO_TICKS(100));
  }
}

bool waitForPreview(uint32_t after, PreviewFrame& frame) {
  const TickType_t budget = pdMS_TO_TICKS(120);
  const TickType_t start = xTaskGetTickCount();
  while (true) {
    xSemaphoreTake(previewMutex, portMAX_DELAY);
    if (latest.error || (latest.length && latest.sequence != after)) {
      frame = latest;
      if (frame.length) memcpy(responseJpeg, latestJpeg, frame.length);
      xSemaphoreGive(previewMutex);
      return true;
    }
    xSemaphoreGive(previewMutex);

    TickType_t elapsed = xTaskGetTickCount() - start;
    if (elapsed >= budget || !xSemaphoreTake(previewAvailable, budget - elapsed)) return false;
  }
}

uint32_t requestedSequence(httpd_req_t* request) {
  char query[48], value[12];
  if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "after", value, sizeof(value)) != ESP_OK) {
    return 0;
  }
  char* end = nullptr;
  unsigned long sequence = strtoul(value, &end, 10);
  return *end == '\0' && sequence <= UINT32_MAX ? static_cast<uint32_t>(sequence) : 0;
}

void reportFrameTiming(const PreviewFrame& frame, uint32_t sendUs) {
  struct FrameTotals {
    unsigned int frames;
    unsigned int fastFrames;
    uint32_t captureUs;
    uint32_t decodeUs;
    uint32_t detectionUs;
    uint32_t sendUs;
  };
  static FrameTotals totals = {};
  static unsigned long windowStart = millis();
  static uint32_t firstSequence = frame.sequence - 1;
  totals.frames++;
  totals.fastFrames += frame.usedFastDecoder;
  totals.captureUs += frame.captureUs;
  totals.decodeUs += frame.decodeUs;
  totals.detectionUs += frame.detectionUs;
  totals.sendUs += sendUs;

  unsigned long now = millis();
  unsigned long elapsed = now - windowStart;
  if (elapsed < 3000) return;
  float timeScale = 1.0f / (1000.0f * totals.frames);
  Serial.printf(
    "Camera %.1f FPS | preview %.1f FPS | capture %.1f ms | decode/encode %.1f ms | pads %.1f ms | Wi-Fi %.1f ms | fast JPEG %u/%u\n",
    1000.0f * (frame.sequence - firstSequence) / elapsed,
    1000.0f * totals.frames / elapsed,
    totals.captureUs * timeScale, totals.decodeUs * timeScale,
    totals.detectionUs * timeScale, totals.sendUs * timeScale,
    totals.fastFrames, totals.frames
  );
  totals = {};
  windowStart = now;
  firstSequence = frame.sequence;
}

esp_err_t sendText(httpd_req_t* request, const char* status, const char* body) {
  httpd_resp_set_status(request, status);
  httpd_resp_set_type(request, "text/plain");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_send(request, body, HTTPD_RESP_USE_STRLEN);
}

esp_err_t handleFrame(httpd_req_t* request) {
  PreviewFrame frame;
  if (!waitForPreview(requestedSequence(request), frame)) {
    return sendText(request, "204 No Content", "");
  }
  if (frame.error) return sendText(request, "503 Service Unavailable", frame.error);

  char sequence[12];
  char changedPixels[16];
  char activeNames[KEY_COUNT * 3] = {};
  char padHeader[KEY_COUNT * 8 + 1];
  char padRadius[12];
  snprintf(sequence, sizeof(sequence), "%lu", static_cast<unsigned long>(frame.sequence));
  snprintf(changedPixels, sizeof(changedPixels), "%d", frame.changedPixels);
  int activeLength = 0;
  for (int note = 0; note < KEY_COUNT; ++note) {
    if ((frame.activeNotes & (1U << note)) == 0) continue;
    activeLength += snprintf(activeNames + activeLength, sizeof(activeNames) - activeLength,
                             "%s%s", activeLength ? "," : "", noteName(note));
  }

  httpd_resp_set_type(request, "image/jpeg");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  httpd_resp_set_hdr(request, "Access-Control-Expose-Headers",
                     "X-Frame, X-Key, X-Keys, X-Pixels, X-Ready, X-Pads, X-Pad-Radius");
  httpd_resp_set_hdr(request, "X-Frame", sequence);
  httpd_resp_set_hdr(request, "X-Key", noteName(frame.activeKey));
  httpd_resp_set_hdr(request, "X-Keys", activeNames);
  httpd_resp_set_hdr(request, "X-Pixels", changedPixels);
  httpd_resp_set_hdr(request, "X-Ready", frame.calibrated ? "1" : "0");
  if (frame.calibrated) {
    int length = 0;
    for (int i = 0; i < KEY_COUNT; i++) {
      length += snprintf(padHeader + length, sizeof(padHeader) - length,
                         "%s%d,%d", i == 0 ? "" : ";", frame.layout.x[i], frame.layout.y[i]);
    }
    snprintf(padRadius, sizeof(padRadius), "%d", frame.layout.radius);
    httpd_resp_set_hdr(request, "X-Pads", padHeader);
    httpd_resp_set_hdr(request, "X-Pad-Radius", padRadius);
  }

  uint32_t sendStart = micros();
  esp_err_t result = httpd_resp_send(
    request, reinterpret_cast<const char*>(responseJpeg), frame.length);
  if (result == ESP_OK) reportFrameTiming(frame, micros() - sendStart);
  return result;
}

esp_err_t handleCalibration(httpd_req_t* request) {
  rescanRequested.store(true, std::memory_order_relaxed);
  return sendText(request, "202 Accepted", "Scanning for printed circles.");
}

esp_err_t handlePianoSample(httpd_req_t* request) {
  char query[24];
  char note[3];
  if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "note", note, sizeof(note)) != ESP_OK) {
    return sendText(request, "400 Bad Request", "Provide a piano note.");
  }

  for (const auto& sample : PIANO_SAMPLES) {
    if (strcmp(sample.note, note) != 0) continue;
    httpd_resp_set_type(request, "audio/mpeg");
    httpd_resp_set_hdr(request, "Cache-Control", "private, max-age=86400");
    return httpd_resp_send(request,
      reinterpret_cast<const char*>(PIANO_SAMPLE_DATA + sample.offset), sample.length);
  }
  return sendText(request, "404 Not Found", "Piano note not found.");
}

esp_err_t handleHome(httpd_req_t* request) {
  httpd_resp_set_type(request, "text/html");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_send(request, PAGE, HTTPD_RESP_USE_STRLEN);
}

esp_err_t configureClient(httpd_handle_t, int socket) {
  const int enabled = 1;
  setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
  return ESP_OK;
}

bool registerGet(httpd_handle_t server, const char* path,
                 esp_err_t (*handler)(httpd_req_t*)) {
  httpd_uri_t route = {};
  route.uri = path;
  route.method = HTTP_GET;
  route.handler = handler;
  return httpd_register_uri_handler(server, &route) == ESP_OK;
}

void releasePreviewBuffers() {
  free(latestJpeg);
  free(responseJpeg);
  if (previewMutex) vSemaphoreDelete(previewMutex);
  if (previewAvailable) vSemaphoreDelete(previewAvailable);
  latestJpeg = responseJpeg = nullptr;
  previewMutex = previewAvailable = nullptr;
}

}  // namespace

bool startKeyboardCapture() {
  if (!captureStarted) {
    captureStarted = xTaskCreate(cameraTask, "keyboard camera", 8192, nullptr, 2, nullptr) == pdPASS;
  }
  return captureStarted;
}

bool startKeyboardWeb() {
  if (!captureStarted) return false;
  if (previewEnabled.load(std::memory_order_acquire)) return true;

  latestJpeg = static_cast<uint8_t*>(ps_malloc(PREVIEW_CAPACITY));
  responseJpeg = static_cast<uint8_t*>(ps_malloc(PREVIEW_CAPACITY));
  previewMutex = xSemaphoreCreateMutex();
  previewAvailable = xSemaphoreCreateBinary();
  if (!latestJpeg || !responseJpeg || !previewMutex || !previewAvailable) {
    releasePreviewBuffers();
    return false;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.max_resp_headers = 12;
  config.lru_purge_enable = true;
  config.open_fn = configureClient;
  httpd_handle_t server = nullptr;
  if (httpd_start(&server, &config) != ESP_OK) {
    releasePreviewBuffers();
    return false;
  }

  if (registerGet(server, "/", handleHome) &&
      registerGet(server, "/frame", handleFrame) &&
      registerGet(server, "/calibrate", handleCalibration) &&
      registerGet(server, "/piano", handlePianoSample)) {
    // The camera can use the shared preview slot after its buffers and routes exist.
    previewEnabled.store(true, std::memory_order_release);
    return true;
  }
  httpd_stop(server);
  releasePreviewBuffers();
  return false;
}

