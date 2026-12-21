#include <Arduino.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "QuantumKeyboard.h"

namespace {

// Circle calibration and touch thresholds.
constexpr unsigned long CIRCLE_SEARCH_INTERVAL_MS = 1000;
constexpr unsigned long TOUCH_TIMEOUT_MS = 1500;
constexpr unsigned int ALL_PADS = (1U << KEY_COUNT) - 1;

// A pixel must change enough compared with
// the saved empty-keyboard background.

#define MIN_COLOR_DIFFERENCE 45
#define MIN_CHANNEL_DIFFERENCE 15

// Minimum changed skin pixels inside a pad.

#define MIN_CHANGED_SKIN_PIXELS 18

// Minimum percentage of valid pad pixels.

#define MIN_CHANGED_RATIO 0.055f

// Stable detection.

#define REQUIRED_FRAMES 2
#define RELEASE_FRAMES 2

uint16_t* backgroundFrame = nullptr;
uint8_t* grayFrame = nullptr;
PadLayout layout = {};

const char* const notes[] = {
  "C4", "D4", "E4", "F4",
  "G4", "A4", "B4", "C5"
};
static_assert(sizeof(notes) / sizeof(notes[0]) == KEY_COUNT);

bool calibrated = false;
unsigned long lastCircleSearch = 0;

enum class SearchState { Idle, Pending, Ready };
std::atomic<SearchState> searchState{SearchState::Idle};
TaskHandle_t circleSearchTask = nullptr;
uint32_t calibrationGeneration = 0;
uint32_t searchGeneration = 0;
PadLayout foundLayout = {};
bool foundCircles = false;

int padPixels[KEY_COUNT] = {};

std::atomic<uint8_t> activeNotes{0};
std::atomic<unsigned long> lastTouchFrame{0};
int activeKey = -1;
uint8_t transitionFrames[KEY_COUNT] = {};

int detectedPixels = 0;

// PIXEL ACCESS
// =====================================================

const uint8_t* cameraPixelAt(const uint8_t* frame, int x, int y) {
  return frame + ((size_t)y * W + x) * 2;
}

uint16_t readRGB565(const uint8_t* pixel) {
  return ((uint16_t)pixel[0] << 8) | pixel[1];
}

uint16_t getPixel(
  const uint8_t* frame,
  int x,
  int y
) {
  if (
    x < 0 || x >= W ||
    y < 0 || y >= H
  ) {
    return 0;
  }

  return readRGB565(cameraPixelAt(frame, x, y));
}

// =====================================================
// RGB565 TO RGB
// =====================================================

void getRGB(
  uint16_t pixel,
  int& r,
  int& g,
  int& b
) {
  r = ((pixel >> 11) & 0x1F) * 255 / 31;
  g = ((pixel >> 5) & 0x3F) * 255 / 63;
  b = (pixel & 0x1F) * 255 / 31;
}

// =====================================================
// SKIN COLOR FILTER
// =====================================================

bool isSkinPixel(uint16_t pixel) {

  int r, g, b;

  getRGB(pixel, r, g, b);

  float cb =
    128.0f
    - 0.168736f * r
    - 0.331264f * g
    + 0.500000f * b;

  float cr =
    128.0f
    + 0.500000f * r
    - 0.418688f * g
    - 0.081312f * b;

  if (r < 35 || g < 20 || b < 10) {
    return false;
  }

  if (r <= g) {
    return false;
  }

  if (r - g < 5) {
    return false;
  }

  if (cb < 65 || cb > 140) {
    return false;
  }

  if (cr < 122 || cr > 185) {
    return false;
  }

  return true;
}

// =====================================================
// BACKGROUND DIFFERENCE
// =====================================================

bool isChangedPixel(
  uint16_t current,
  uint16_t background
) {

  int cr, cg, cb;
  int br, bg, bb;

  getRGB(current, cr, cg, cb);
  getRGB(background, br, bg, bb);

  int dr = abs(cr - br);
  int dg = abs(cg - bg);
  int db = abs(cb - bb);

  int totalDifference =
    dr + dg + db;

  int maximumDifference =
    max(dr, max(dg, db));

  if (
    totalDifference < MIN_COLOR_DIFFERENCE
  ) {
    return false;
  }

  if (
    maximumDifference < MIN_CHANNEL_DIFFERENCE
  ) {
    return false;
  }

  return true;
}

// PRINTED CIRCLE DETECTION
// =====================================================

constexpr int MIN_CIRCLE_RADIUS = 4;
constexpr int MAX_CIRCLE_RADIUS = 17;

void makeCircleOffsets(int radius, int offsets[5][16], int xStride, int yStride) {
  const int directions[] = {
    100, 92, 71, 38, 0, -38, -71, -92,
    -100, -92, -71, -38, 0, 38, 71, 92
  };
  const int distances[] = {
    radius - 3, radius - 1, radius, radius + 1, radius + 3
  };

  for (int sample = 0; sample < 5; sample++) {
    for (int angle = 0; angle < 16; angle++) {
      int x = distances[sample] * directions[angle];
      int y = distances[sample] * directions[(angle + 12) % 16];
      x = (x + (x < 0 ? -50 : 50)) / 100;
      y = (y + (y < 0 ? -50 : 50)) / 100;
      offsets[sample][angle] = y * yStride + x * xStride;
    }
  }
}

template <typename ReadGray>
int scoreCircleSamples(const ReadGray& readGray, const int offsets[5][16]) {
  constexpr int MIN_SPOKES = 9;
  int score = 0;
  int spokes = 0;

  for (int angle = 0; angle < 16; angle++) {
    int inside = readGray(offsets[0][angle]);
    int outside = readGray(offsets[4][angle]);
    int ring = (readGray(offsets[1][angle]) + readGray(offsets[2][angle]) +
                readGray(offsets[3][angle])) / 3;
    // A dark outline has brighter paper on both sides of the stroke.
    int contrast = min(inside, outside) - ring;
    if (contrast >= 5) spokes++;
    score += max(0, min(30, contrast - 2));
    if (spokes + 15 - angle < MIN_SPOKES) return 0;
  }

  return score >= 85 ? score : 0;
}

int scorePrintedCircle(const uint8_t* center, const int offsets[5][16]) {
  return scoreCircleSamples([center](int offset) { return center[offset]; }, offsets);
}

int interpolatePadCoordinate(int first, int last, int key) {
  constexpr int gaps = KEY_COUNT - 1;
  return (first * (gaps - key) + last * key + gaps / 2) / gaps;
}

bool hasPrintedDivider(const uint8_t* gray, int x, int y,
                       int rowDx, int rowDy, int radius) {
  int samples = 0;
  int darkSamples = 0;
  int tolerance = (radius + 1) / 2;
  for (int step = 2; step <= 12; step++) {
    int across = step * radius;
    int sampleX = x + across;
    int sampleY = y - across * rowDx / rowDy;
    if (sampleX >= W || sampleY < 2 || sampleY >= H - 2) continue;
    samples++;
    for (int yy = max(2, sampleY - tolerance);
         yy <= min(H - 3, sampleY + tolerance); yy++) {
      const uint8_t* pixel = gray + yy * W + sampleX;
      if (min(pixel[-2 * W], pixel[2 * W]) - pixel[0] >= 6) {
        darkSamples++;
        break;
      }
    }
  }
  return samples >= 5 && darkSamples * 2 >= samples;
}

bool findPrintedPads(const uint8_t* gray, int* xs, int* ys, int& circleRadius) {
  struct Circle {
    int x, y, radius, score;
  };
  constexpr int MAX_CANDIDATES = 80;
  Circle circles[MAX_CANDIDATES];
  int count = 0;
  int offsets[5][16];

  // Search the full image for small outlined circles, at multiple scales.
  for (int radius = MIN_CIRCLE_RADIUS; radius <= MAX_CIRCLE_RADIUS; radius++) {
    makeCircleOffsets(radius, offsets, 1, W);
    int margin = radius + 3;
    for (int y = margin; y < H - margin; y += 2) {
      for (int x = margin; x < W - margin; x += 2) {
        int score = scorePrintedCircle(gray + y * W + x, offsets);
        if (score == 0) continue;

        int nearby = -1;
        int weakest = 0;
        for (int i = 0; i < count; i++) {
          if (abs(x - circles[i].x) <= 4 && abs(y - circles[i].y) <= 4) {
            nearby = i;
            break;
          }
          if (circles[i].score < circles[weakest].score) weakest = i;
        }

        int index = nearby >= 0 ? nearby : weakest;
        if (nearby < 0 && count < MAX_CANDIDATES) {
          index = count++;
        } else if (score <= circles[index].score) {
          continue;
        }
        circles[index] = {x, y, radius, score};
      }
    }
    yield();
  }

  // Refine the coarse search to single-pixel centers.
  for (int i = 0; i < count; i++) {
    Circle& circle = circles[i];
    makeCircleOffsets(circle.radius, offsets, 1, W);
    int margin = circle.radius + 3;
    int x = circle.x;
    int y = circle.y;
    for (int yy = max(margin, y - 1); yy <= min(H - 1 - margin, y + 1); yy++) {
      for (int xx = max(margin, x - 1); xx <= min(W - 1 - margin, x + 1); xx++) {
        int score = scorePrintedCircle(gray + yy * W + xx, offsets);
        if (score > circle.score) circle = {xx, yy, circle.radius, score};
      }
    }
  }

  int bestScore = 0;
  for (int i = 0; i < count; i++) {
    const Circle& first = circles[i];
    for (int j = 0; j < count; j++) {
      const Circle& last = circles[j];
      int dx = last.x - first.x;
      int dy = last.y - first.y;
      if (dy <= 0 || abs(dx) > dy) continue;
      if (abs(first.radius - last.radius) > max(2, max(first.radius, last.radius) / 3)) {
        continue;
      }
      int radius = (first.radius + last.radius + 1) / 2;
      int spanSquared = dx * dx + dy * dy;
      // The eight circles span seven gaps, each several circle radii wide.
      if (spanSquared < 16 * 16 * radius * radius ||
          spanSquared > 32 * 32 * radius * radius) continue;

      int tolerance = max(2, dy / 32);
      int score = first.score + last.score;
      int matched[KEY_COUNT] = {};
      matched[0] = i;
      matched[KEY_COUNT - 1] = j;
      int key = 1;
      for (; key < KEY_COUNT - 1; key++) {
        int x = interpolatePadCoordinate(first.x, last.x, key);
        int y = interpolatePadCoordinate(first.y, last.y, key);
        int expectedRadius = interpolatePadCoordinate(first.radius, last.radius, key);
        int bestMatch = 0;
        for (int k = 0; k < count; k++) {
          const Circle& middle = circles[k];
          int distanceX = abs(middle.x - x);
          int distanceY = abs(middle.y - y);
          int radiusDifference = abs(middle.radius - expectedRadius);
          if (distanceX > tolerance || distanceY > tolerance ||
              radiusDifference > max(2, expectedRadius / 3)) continue;
          int match = middle.score - 8 * (distanceX + distanceY) - 12 * radiusDifference;
          if (match > bestMatch) {
            bestMatch = match;
            matched[key] = k;
          }
        }
        if (bestMatch == 0) break;
        score += bestMatch;
      }
      if (key != KEY_COUNT - 1 || score <= bestScore) continue;

      // The printed sheet has a divider halfway between each pair of notes.
      // This rejects smaller false circles at roughly half the real spacing.
      int dividers = 0;
      for (int k = 1; k < KEY_COUNT; k++) {
        const Circle& before = circles[matched[k - 1]];
        const Circle& after = circles[matched[k]];
        int x = (before.x + after.x + 1) / 2;
        int y = (before.y + after.y + 1) / 2;
        if (hasPrintedDivider(gray, x, y, dx, dy, radius)) dividers++;
      }
      if (dividers < 4) continue;

      bestScore = score;
      circleRadius = radius;
      for (int k = 0; k < KEY_COUNT; k++) {
        xs[k] = circles[matched[k]].x;
        ys[k] = circles[matched[k]].y;
      }
    }
  }

  return bestScore > 0;
}

void searchCircles(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (searchState.load(std::memory_order_acquire) != SearchState::Pending) continue;
    foundCircles = findPrintedPads(grayFrame, foundLayout.x, foundLayout.y, foundLayout.radius);
    searchState.store(SearchState::Ready, std::memory_order_release);
  }
}

// =====================================================
// CAPTURE EMPTY KEYBOARD BACKGROUND
// =====================================================

void resetPadDetection() {
  activeNotes.store(0, std::memory_order_relaxed);
  activeKey = -1;
  for (auto& count : transitionFrames) count = 0;
  detectedPixels = 0;
}

int pixelLuma(const uint8_t* pixel) {
  int r, g, b;
  getRGB(readRGB565(pixel), r, g, b);
  return (77 * r + 150 * g + 29 * b) >> 8;
}

unsigned int visiblePadMask(const uint8_t* pixels, const PadLayout& pads) {
  unsigned int visible = 0;
  int offsets[5][16];
  int minRadius = max(MIN_CIRCLE_RADIUS, pads.radius - 2);
  int maxRadius = min(MAX_CIRCLE_RADIUS, pads.radius + 2);
  for (int radius = minRadius; radius <= maxRadius; radius++) {
    makeCircleOffsets(radius, offsets, 2, 2 * W);
    int margin = radius + 3;
    for (int key = 0; key < KEY_COUNT; key++) {
      unsigned int bit = 1U << key;
      if (visible & bit) continue;
      int x = pads.x[key];
      int y = pads.y[key];
      if (x < margin || x >= W - margin || y < margin || y >= H - margin) continue;
      const uint8_t* center = cameraPixelAt(pixels, x, y);
      int score = scoreCircleSamples(
        [center](int offset) { return pixelLuma(center + offset); }, offsets);
      if (score > 0) visible |= bit;
    }
  }
  return visible;
}

void acceptSearchResult(const uint8_t* pixels) {
  if (!foundCircles || searchGeneration != calibrationGeneration) return;

  bool moved = !calibrated || abs(foundLayout.radius - layout.radius) > 1;
  for (int key = 0; key < KEY_COUNT && !moved; key++) {
    moved = abs(foundLayout.x[key] - layout.x[key]) > 2 ||
            abs(foundLayout.y[key] - layout.y[key]) > 2;
  }
  // The sheet can move or a finger can cover a circle while the worker scans.
  if (!moved || visiblePadMask(pixels, foundLayout) != ALL_PADS) return;

  layout = foundLayout;
  for (int i = 0; i < TOTAL_PIXELS; i++) {
    backgroundFrame[i] = readRGB565(pixels + i * 2);
  }
  resetPadDetection();
  calibrated = true;
  Serial.println("PRINTED CIRCLES FOUND. BACKGROUND SAVED.");
}

int checkPad(const uint8_t* pixels, int key);

uint8_t tryCalibratingPads(const uint8_t* pixels) {
  uint8_t touched = 0;
  SearchState state = searchState.load(std::memory_order_acquire);
  if (state == SearchState::Ready) {
    acceptSearchResult(pixels);
    searchState.store(SearchState::Idle, std::memory_order_relaxed);
    state = SearchState::Idle;
  }

  unsigned long now = millis();
  bool searchDue = state == SearchState::Idle &&
    (!lastCircleSearch || now - lastCircleSearch >= CIRCLE_SEARCH_INTERVAL_MS);
  if (calibrated) {
    constexpr unsigned int anchors = 1U | (1U << (KEY_COUNT - 1));
    unsigned int visible = visiblePadMask(pixels, layout);
    for (int key = 0; key < KEY_COUNT; ++key) {
      padPixels[key] = checkPad(pixels, key);
      if (padPixels[key] > 0) touched |= 1U << key;
    }
    unsigned int supported = visible | touched;
    int visibleCount = __builtin_popcount(visible);
    // A chord can hide most of the rings. Keep a mostly obscured sheet only
    // when each missing ring is accounted for by contact at that exact pad.
    if (visibleCount < (KEY_COUNT + 1) / 2 && supported != ALL_PADS) {
      calibrated = false;
      resetPadDetection();
      touched = 0;
    } else if ((supported & anchors) == anchors) {
      return touched;
    }
  }
  if (!searchDue) return touched;

  // One snapshot is owned by the worker until its result is consumed.
  for (int i = 0; i < TOTAL_PIXELS; i++) {
    grayFrame[i] = pixelLuma(pixels + i * 2);
  }
  lastCircleSearch = now;
  searchGeneration = calibrationGeneration;
  searchState.store(SearchState::Pending, std::memory_order_release);
  xTaskNotifyGive(circleSearchTask);
  return touched;
}

// =====================================================
// CHECK ONE PAD
// =====================================================

int checkPad(const uint8_t* pixels, int key) {

  int cx = layout.x[key];
  int cy = layout.y[key];
  int touchRadius = layout.radius + max(2, layout.radius / 2);

  int changedSkinPixels = 0;
  int totalSamples = 0;

  int radiusSquared =
    touchRadius * touchRadius;

  for (
    int y = cy - touchRadius;
    y <= cy + touchRadius;
    y++
  ) {

    if (y < 0 || y >= H) continue;

    for (
      int x = cx - touchRadius;
      x <= cx + touchRadius;
      x++
    ) {

      if (x < 0 || x >= W) continue;

      int dx = x - cx;
      int dy = y - cy;

      int distanceSquared =
        dx * dx + dy * dy;

      if (distanceSquared > radiusSquared) {
        continue;
      }

      totalSamples++;

      size_t index =
        (size_t)y * W + x;

      uint16_t current =
        getPixel(pixels, x, y);

      uint16_t background =
        backgroundFrame[index];

      // Both conditions must be true:
      // 1. Pixel changed from the empty background.
      // 2. Current pixel matches the skin filter.

      if (isChangedPixel(current, background) && isSkinPixel(current)) {
        changedSkinPixels++;
      }
    }
  }

  return changedSkinPixels >= MIN_CHANGED_SKIN_PIXELS &&
         changedSkinPixels >= totalSamples * MIN_CHANGED_RATIO ? changedSkinPixels : 0;
}

// =====================================================
// DEBOUNCE THE PADS
// =====================================================

void updateDetection(uint8_t touched) {
  uint8_t pressed = activeNotes.load(std::memory_order_relaxed);
  int strongest = -1;
  activeKey = -1;
  detectedPixels = 0;
  for (int key = 0; key < KEY_COUNT; ++key) {
    uint8_t bit = 1U << key;
    bool contacting = (touched & bit) != 0;
    bool wasPressed = (pressed & bit) != 0;
    if (contacting == wasPressed) {
      transitionFrames[key] = 0;
    } else if (++transitionFrames[key] >= (contacting ? REQUIRED_FRAMES : RELEASE_FRAMES)) {
      pressed ^= bit;
      transitionFrames[key] = 0;
    }
    detectedPixels = max(detectedPixels, padPixels[key]);
    if ((pressed & bit) && padPixels[key] > strongest) {
      activeKey = key;
      strongest = padPixels[key];
    }
  }
  activeNotes.store(pressed, std::memory_order_relaxed);
}

}  // namespace

bool allocateDetectionBuffers() {
  backgroundFrame = (uint16_t*)ps_malloc(TOTAL_PIXELS * sizeof(uint16_t));
  grayFrame = (uint8_t*)ps_malloc(TOTAL_PIXELS);
  if (backgroundFrame && grayFrame &&
      xTaskCreate(searchCircles, "circle search", 4096, nullptr, tskIDLE_PRIORITY + 1,
                  &circleSearchTask) == pdPASS) {
    return true;
  }
  free(backgroundFrame);
  free(grayFrame);
  backgroundFrame = nullptr;
  grayFrame = nullptr;
  return false;
}

void expireTouch() {
  if (millis() - lastTouchFrame.load(std::memory_order_relaxed) > TOUCH_TIMEOUT_MS) {
    resetPadDetection();
  }
}

DetectionStatus trackKeyboard(const uint8_t* pixels) {
  if (pixels) {
    uint8_t touched = tryCalibratingPads(pixels);
    lastTouchFrame.store(millis(), std::memory_order_relaxed);
    if (calibrated) updateDetection(touched);
  } else {
    resetPadDetection();
  }

  return {calibrated ? &layout : nullptr, activeKey, detectedPixels,
          activeNotes.load(std::memory_order_relaxed)};
}

void rescanPads() {
  calibrated = false;
  lastCircleSearch = 0;
  ++calibrationGeneration;
  resetPadDetection();
}

uint8_t currentSpeakerNotes() {
  if (millis() - lastTouchFrame.load(std::memory_order_relaxed) > TOUCH_TIMEOUT_MS) return 0;
  return activeNotes.load(std::memory_order_relaxed);
}

const char* noteName(int key) {
  return key >= 0 && key < KEY_COUNT ? notes[key] : "";
}
