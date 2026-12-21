#pragma once

#include <stddef.h>
#include <stdint.h>

constexpr int W = 240;  // Portrait frame width.
constexpr int H = 320;  // Portrait frame height.
constexpr int TOTAL_PIXELS = W * H;
constexpr int KEY_COUNT = 8;
static_assert(KEY_COUNT <= 8, "Each key needs a bit in the 8-bit note mask.");

struct PadLayout {
  int x[KEY_COUNT];
  int y[KEY_COUNT];
  int radius;
};

struct DetectionStatus {
  const PadLayout* layout;  // Null until the printed circles are located.
  int activeKey;
  int changedPixels;
  uint8_t activeNotes;  // Bit 0 is C4, through bit 7 for C5.
};

struct CameraFrame {
  const uint8_t* pixels;  // Decoded RGB565 in the portrait coordinates of the pads.
  const uint8_t* jpeg;    // Unmodified landscape JPEG from the sensor.
  size_t jpegLength;
  bool recalibrate;       // First usable frame after starting or restarting capture.
  uint32_t captureUs;
  uint32_t decodeUs;
  bool usedFastDecoder;
};

bool allocateCameraBuffers();
bool initializeCamera();
// Returns an error message or null on success. Buffers stay valid until the next capture.
const char* captureCameraFrame(CameraFrame& frame);

bool allocateDetectionBuffers();
void expireTouch();
DetectionStatus trackKeyboard(const uint8_t* pixels);
void rescanPads();
uint8_t currentSpeakerNotes();
const char* noteName(int key);

bool prepareSpeakerAudio();
void startSpeakerOnTouch(uint8_t notes);
void playSpeakerTest();

bool startKeyboardCapture();
bool startKeyboardWeb();
