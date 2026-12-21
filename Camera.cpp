#include <Arduino.h>
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_jpeg_enc.h"
#include "img_converters.h"
#include "jpeg_decoder.h"
#include "QuantumKeyboard.h"

namespace {

// Camera ribbon connections on the ESP32-S3 board.
#define PWDN_GPIO_NUM -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 15
#define SIOD_GPIO_NUM 4
#define SIOC_GPIO_NUM 5

#define Y9_GPIO_NUM 16
#define Y8_GPIO_NUM 17
#define Y7_GPIO_NUM 18
#define Y6_GPIO_NUM 12
#define Y5_GPIO_NUM 10
#define Y4_GPIO_NUM 8
#define Y3_GPIO_NUM 9
#define Y2_GPIO_NUM 11

#define VSYNC_GPIO_NUM 6
#define HREF_GPIO_NUM 7
#define PCLK_GPIO_NUM 13

constexpr int CAM_W = H;
constexpr int CAM_H = W;
constexpr size_t PREVIEW_JPEG_CAPACITY = 128 * 1024;
constexpr size_t FAST_CAMERA_JPEG_CAPACITY = 32 * 1024;
constexpr unsigned int FAILED_FRAMES_BEFORE_FALLBACK = 2;
constexpr uint8_t RAW_PREVIEW_QUALITY = 65;

struct CaptureMode {
  pixformat_t pixelFormat;
  framesize_t frameSize;
  int width;
  int height;
  int clockHz;
  int bufferCount;
  camera_fb_location_t bufferLocation;
};

constexpr CaptureMode CAMERA_MODES[] = {
  {PIXFORMAT_JPEG, FRAMESIZE_QVGA, CAM_W, CAM_H, 20000000, 2, CAMERA_FB_IN_PSRAM},
  {PIXFORMAT_JPEG, FRAMESIZE_QVGA, CAM_W, CAM_H, 10000000, 1, CAMERA_FB_IN_DRAM},
  {PIXFORMAT_JPEG, FRAMESIZE_HQVGA, 240, 176, 10000000, 1, CAMERA_FB_IN_DRAM},
  {PIXFORMAT_RGB565, FRAMESIZE_QVGA, CAM_W, CAM_H, 10000000, 1, CAMERA_FB_IN_PSRAM}
};
constexpr size_t CAMERA_MODE_COUNT = sizeof(CAMERA_MODES) / sizeof(CAMERA_MODES[0]);
size_t cameraModeIndex = 0;
bool needsCalibration = true;
uint8_t* decodedLandscape = nullptr;
uint8_t* cameraPixels = nullptr;
uint8_t* previewJpeg = nullptr;
jpeg_dec_handle_t fastDecoder = nullptr;
bool triedFastDecoder = false;
jpeg_enc_handle_t fastEncoder = nullptr;
bool triedFastEncoder = false;

// JPEG DECODING
// =====================================================

bool decodeFastPortrait(size_t jpegLength, const CaptureMode& mode) {
  if (mode.width != CAM_W || mode.height != CAM_H) return false;
  if (!triedFastDecoder) {
    triedFastDecoder = true;
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    config.rotate = JPEG_ROTATE_90D;
    if (jpeg_dec_open(&config, &fastDecoder) != JPEG_ERR_OK) fastDecoder = nullptr;
  }
  if (!fastDecoder) return false;

  jpeg_dec_io_t io = {};
  io.inbuf = previewJpeg;
  io.inbuf_len = static_cast<int>(jpegLength);
  jpeg_dec_header_info_t info = {};
  int outputLength = 0;
  if (jpeg_dec_parse_header(fastDecoder, &io, &info) != JPEG_ERR_OK ||
      info.width != W || info.height != H ||
      jpeg_dec_get_outbuf_len(fastDecoder, &outputLength) != JPEG_ERR_OK ||
      outputLength != TOTAL_PIXELS * 2) {
    return false;
  }

  io.outbuf = cameraPixels;
  return jpeg_dec_process(fastDecoder, &io) == JPEG_ERR_OK;
}

void copyLandscapeToPortrait(const CaptureMode& mode) {
  // Rotate in tiles and keep both capture modes in the same pad coordinates.
  constexpr int tileSize = 16;
  for (int top = 0; top < CAM_H; top += tileSize) {
    int bottom = min(top + tileSize, CAM_H);
    size_t sourceRows[tileSize];
    for (int y = top; y < bottom; ++y) {
      int sourceY = ((2 * y + 1) * mode.height) / (2 * CAM_H);
      sourceRows[y - top] = static_cast<size_t>(sourceY) * mode.width;
    }
    for (int left = 0; left < CAM_W; left += tileSize) {
      int right = min(left + tileSize, CAM_W);
      for (int x = left; x < right; ++x) {
        int sourceX = ((2 * x + 1) * mode.width) / (2 * CAM_W);
        for (int y = top; y < bottom; ++y) {
          size_t src = (sourceRows[y - top] + sourceX) * 2;
          size_t dst = ((size_t)x * W + CAM_H - 1 - y) * 2;
          cameraPixels[dst] = decodedLandscape[src];
          cameraPixels[dst + 1] = decodedLandscape[src + 1];
        }
      }
    }
  }
}

bool decodePortraitFallback(size_t jpegLength, const CaptureMode& mode) {
  esp_jpeg_image_cfg_t config = {};
  config.indata = previewJpeg;
  config.indata_size = jpegLength;
  config.outbuf = decodedLandscape;
  config.outbuf_size = TOTAL_PIXELS * 2;
  config.out_format = JPEG_IMAGE_FORMAT_RGB565;
  config.out_scale = JPEG_IMAGE_SCALE_0;
  config.flags.swap_color_bytes = 1;  // Pad detection expects the high byte first.
  esp_jpeg_image_output_t decoded = {};
  if (esp_jpeg_decode(&config, &decoded) != ESP_OK ||
      decoded.width != mode.width || decoded.height != mode.height) {
    return false;
  }

  copyLandscapeToPortrait(mode);
  return true;
}

struct JpegOutput {
  size_t length = 0;
  bool overflow = false;
};

bool isPreviewJpeg(const uint8_t* bytes, size_t length) {
  return length >= 4 && length <= PREVIEW_JPEG_CAPACITY &&
         bytes[0] == 0xFF && bytes[1] == 0xD8 &&
         bytes[length - 2] == 0xFF && bytes[length - 1] == 0xD9;
}

void closeFastEncoder() {
  if (fastEncoder) jpeg_enc_close(fastEncoder);
  fastEncoder = nullptr;
}

bool encodeFastRawPreview(const CaptureMode& mode, size_t rawLength, size_t& jpegLength) {
  if (!triedFastEncoder) {
    triedFastEncoder = true;
    jpeg_enc_config_t config = DEFAULT_JPEG_ENC_CONFIG();
    config.width = mode.width;
    config.height = mode.height;
    config.src_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    config.quality = RAW_PREVIEW_QUALITY;
    if (jpeg_enc_open(&config, &fastEncoder) != JPEG_ERR_OK) fastEncoder = nullptr;
  }
  if (!fastEncoder) return false;

  int length = 0;
  if (jpeg_enc_process(fastEncoder, decodedLandscape, static_cast<int>(rawLength),
                       previewJpeg, static_cast<int>(PREVIEW_JPEG_CAPACITY), &length) == JPEG_ERR_OK &&
      length > 0 && isPreviewJpeg(previewJpeg, static_cast<size_t>(length))) {
    jpegLength = static_cast<size_t>(length);
    return true;
  }

  // Use the legacy encoder for this mode if the accelerated encoder is unavailable.
  closeFastEncoder();
  return false;
}

size_t writePreviewJpeg(void* context, size_t index, const void* data, size_t length) {
  auto& output = *static_cast<JpegOutput*>(context);
  if (!length || output.overflow) return 0;
  if (index > PREVIEW_JPEG_CAPACITY || length > PREVIEW_JPEG_CAPACITY - index) {
    output.overflow = true;
    return 0;
  }
  memcpy(previewJpeg + index, data, length);
  output.length = index + length;
  return length;
}

bool encodeRawPreview(const CaptureMode& mode, size_t rawLength, size_t& jpegLength) {
  copyLandscapeToPortrait(mode);
  if (encodeFastRawPreview(mode, rawLength, jpegLength)) return true;

  JpegOutput output;
  if (!fmt2jpg_cb(decodedLandscape, rawLength, mode.width, mode.height,
                  PIXFORMAT_RGB565, RAW_PREVIEW_QUALITY, writePreviewJpeg, &output) ||
      output.overflow || !isPreviewJpeg(previewJpeg, output.length)) {
    return false;
  }
  jpegLength = output.length;
  return true;
}

// CAMERA INITIALIZATION
// =====================================================

bool configureCamera(bool restart) {
  if (fastDecoder) {
    jpeg_dec_close(fastDecoder);
    fastDecoder = nullptr;
  }
  triedFastDecoder = false;
  closeFastEncoder();
  triedFastEncoder = false;

  const CaptureMode& mode = CAMERA_MODES[cameraModeIndex];
  camera_config_t config = {};

  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;

  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;

  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;

  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;

  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;

  config.xclk_freq_hz = mode.clockHz;

  config.pixel_format = mode.pixelFormat;
  config.frame_size = mode.frameSize;

  config.jpeg_quality = 15;
  config.fb_count = mode.bufferCount;
  if (mode.pixelFormat == PIXFORMAT_JPEG && mode.bufferLocation == CAMERA_FB_IN_PSRAM) {
    config.jpeg_buffer_size = FAST_CAMERA_JPEG_CAPACITY;
  }

  config.fb_location = mode.bufferLocation;
  config.grab_mode = mode.bufferCount > 1 ? CAMERA_GRAB_LATEST : CAMERA_GRAB_WHEN_EMPTY;

  esp_err_t err = restart ? esp_camera_reconfigure(&config) : esp_camera_init(&config);

  if (err != ESP_OK) {

    Serial.printf(
      "Camera initialization failed: 0x%x\n",
      err
    );

    return false;
  }

  sensor_t* s = esp_camera_sensor_get();

  if (s) {

    s->set_exposure_ctrl(s, 1);
    s->set_gain_ctrl(s, 1);
    s->set_whitebal(s, 1);

    s->set_brightness(s, 0);
    s->set_contrast(s, 1);
    s->set_saturation(s, 0);
  }

  needsCalibration = true;
  Serial.printf("Camera mode: %s %dx%d, %d MHz, %s.\n",
                mode.pixelFormat == PIXFORMAT_JPEG ? "JPEG" : "RGB565",
                mode.width, mode.height, mode.clockHz / 1000000,
                mode.bufferLocation == CAMERA_FB_IN_DRAM ? "internal RAM" : "PSRAM");
  return true;
}

}  // namespace

bool allocateCameraBuffers() {
  decodedLandscape = static_cast<uint8_t*>(heap_caps_aligned_alloc(
    16, TOTAL_PIXELS * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  cameraPixels = static_cast<uint8_t*>(heap_caps_aligned_alloc(
    16, TOTAL_PIXELS * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  previewJpeg = (uint8_t*)ps_malloc(PREVIEW_JPEG_CAPACITY);
  return decodedLandscape && cameraPixels && previewJpeg;
}

bool initializeCamera() {
  for (cameraModeIndex = 0; cameraModeIndex < CAMERA_MODE_COUNT; ++cameraModeIndex) {
    if (configureCamera(cameraModeIndex != 0)) return true;
  }
  return false;
}

const char* captureCameraFrame(CameraFrame& frame) {
  static bool needsRecovery = false;
  static unsigned int failedFrames = 0;
  frame = {};

  // The driver already waits for a frame. Restart on the next request so this
  // request can return promptly after a timeout. Keep retries spaced apart.
  if (needsRecovery) {
    constexpr unsigned long recoveryIntervalMs = 5000;
    unsigned long now = millis();
    static unsigned long lastRecovery = now - recoveryIntervalMs;
    if (now - lastRecovery < recoveryIntervalMs) return "Waiting to retry camera";
    lastRecovery = now;
    if (failedFrames >= FAILED_FRAMES_BEFORE_FALLBACK && cameraModeIndex + 1 < CAMERA_MODE_COUNT) {
      ++cameraModeIndex;
      failedFrames = 0;
    }
    Serial.println("Camera frame unavailable. Restarting camera driver.");
    if (!configureCamera(true)) {
      failedFrames = FAILED_FRAMES_BEFORE_FALLBACK;
      return "Camera restart failed. Retrying...";
    }
    needsRecovery = false;
  }

  const CaptureMode& mode = CAMERA_MODES[cameraModeIndex];
  uint32_t captureStart = micros();
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    if (failedFrames < FAILED_FRAMES_BEFORE_FALLBACK) ++failedFrames;
    needsRecovery = true;
    return "Camera capture timed out. Retrying...";
  }
  // Release the camera before processing either the native JPEG or raw fallback copy.
  const bool nativeJpeg = mode.pixelFormat == PIXFORMAT_JPEG;
  size_t length = fb->len;
  bool valid = fb->buf && fb->format == mode.pixelFormat &&
               fb->width == static_cast<size_t>(mode.width) &&
               fb->height == static_cast<size_t>(mode.height);
  if (valid && nativeJpeg) {
    valid = isPreviewJpeg(fb->buf, length);
  } else if (valid) {
    valid = length == static_cast<size_t>(mode.width) * mode.height * 2 &&
            length <= TOTAL_PIXELS * 2;
  }
  if (valid) memcpy(nativeJpeg ? previewJpeg : decodedLandscape, fb->buf, length);
  esp_camera_fb_return(fb);
  uint32_t decodeStart = micros();

  size_t jpegLength = length;
  bool usedFastDecoder = false;
  const char* processingError = nullptr;
  if (!valid) {
    processingError = "Invalid camera frame";
  } else if (nativeJpeg) {
    usedFastDecoder = decodeFastPortrait(jpegLength, mode);
    if (!usedFastDecoder && !decodePortraitFallback(jpegLength, mode)) {
      processingError = "Camera JPEG decode failed";
    }
  } else if (!encodeRawPreview(mode, length, jpegLength)) {
    processingError = "Camera preview encoding failed";
  }

  if (processingError) {
    if (failedFrames < FAILED_FRAMES_BEFORE_FALLBACK) ++failedFrames;
    needsRecovery = failedFrames >= FAILED_FRAMES_BEFORE_FALLBACK;
    return processingError;
  }

  uint32_t decodeEnd = micros();
  failedFrames = 0;
  frame = {cameraPixels, previewJpeg, jpegLength, needsCalibration,
           decodeStart - captureStart, decodeEnd - decodeStart, usedFastDecoder};
  needsCalibration = false;
  return nullptr;
}
