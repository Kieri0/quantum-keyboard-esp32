#include <Arduino.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <ESP_I2S.h>
#include <mp3dec.h>
#include "PianoSamples.h"
#include "QuantumKeyboard.h"

namespace {

// Set to true when the MAX98357A is connected.
constexpr bool SPEAKER_ENABLED = true;
constexpr int SPEAKER_BCLK_GPIO = 14;
constexpr int SPEAKER_LRCLK_GPIO = 2;
constexpr int SPEAKER_DATA_GPIO = 1;
constexpr int SPEAKER_SAMPLE_RATE = 32000;
// The bundled 1.95 s clips use 32 kHz mono MPEG-1 at 48 kbps.
constexpr size_t PIANO_PCM_FRAMES = SPEAKER_SAMPLE_RATE * 1950 / 1000;
constexpr size_t MP3_INFO_BYTES = 216;  // The first frame contains the Xing/LAME Info tag.
constexpr int MP3_PRIMING_SAMPLES = 1105;  // Gapless start trim for these clips.
constexpr int MP3_MAX_FRAME_SAMPLES = MAX_NCHAN * MAX_NGRAN * MAX_NSAMP;
constexpr uint32_t KEY_RELEASE_GRACE_MS = 120;
constexpr uint32_t KEY_REPLACEMENT_GRACE_MS = 48;
constexpr int RELEASE_FRAMES = SPEAKER_SAMPLE_RATE * 32 / 1000;
constexpr int RETRIGGER_FADE_FRAMES = SPEAKER_SAMPLE_RATE * 4 / 1000;
static_assert(sizeof(PIANO_SAMPLES) / sizeof(PIANO_SAMPLES[0]) == KEY_COUNT);

I2SClass speakerI2S;
std::atomic<bool> testRequested{ false };
int16_t* pianoPcm = nullptr;

struct PianoVoice {
  size_t position = PIANO_PCM_FRAMES;
  uint32_t changedAt = 0;
  int releaseRemaining = 0;
  int fadeRemaining = 0;
  int fadeFrom = 0;
  int lastSample = 0;
};

bool decodePianoNote(const PianoSample& sample, uint8_t* encoded,
                     int16_t* frame, int16_t* output) {
  if (sample.length <= MP3_INFO_BYTES) return false;
  int remaining = static_cast<int>(sample.length - MP3_INFO_BYTES);
  memcpy(encoded, PIANO_SAMPLE_DATA + sample.offset + MP3_INFO_BYTES, remaining);
  auto* input = encoded;
  HMP3Decoder decoder = MP3InitDecoder();
  if (!decoder) return false;

  int priming = MP3_PRIMING_SAMPLES;
  size_t written = 0;
  while (remaining > 0 && written < PIANO_PCM_FRAMES) {
    int before = remaining;
    if (MP3Decode(decoder, &input, &remaining, frame, 0) != ERR_MP3_NONE ||
        remaining >= before) break;

    MP3FrameInfo info = {};
    MP3GetLastFrameInfo(decoder, &info);
    if (info.nChans != 1 || info.samprate != SPEAKER_SAMPLE_RATE ||
        info.bitsPerSample != 16 || info.outputSamps <= 0 ||
        info.outputSamps > MP3_MAX_FRAME_SAMPLES) break;

    int skip = min(priming, info.outputSamps);
    priming -= skip;
    size_t count = min(static_cast<size_t>(info.outputSamps - skip), PIANO_PCM_FRAMES - written);
    memcpy(output + written, frame + skip, count * sizeof(*output));
    written += count;
  }
  MP3FreeDecoder(decoder);
  return written == PIANO_PCM_FRAMES;
}

int voiceSample(PianoVoice& voice, int note) {
  int sample = 0;
  if (voice.position < PIANO_PCM_FRAMES) {
    sample = pianoPcm[note * PIANO_PCM_FRAMES + voice.position++];
    if (voice.releaseRemaining > 0) {
      sample = sample * voice.releaseRemaining / RELEASE_FRAMES;
      if (--voice.releaseRemaining == 0) voice.position = PIANO_PCM_FRAMES;
    }
  }
  if (voice.fadeRemaining > 0) {
    sample = (sample * (RETRIGGER_FADE_FRAMES - voice.fadeRemaining) +
              voice.fadeFrom * voice.fadeRemaining) / RETRIGGER_FADE_FRAMES;
    --voice.fadeRemaining;
  }
  voice.lastSample = sample;
  return sample;
}

int16_t limitSpeakerMix(int mixed) {
  constexpr int knee = 24576;
  constexpr int headroom = 32767 - knee;
  int magnitude = abs(mixed);
  if (magnitude <= knee) return static_cast<int16_t>(mixed);
  // A soft knee limits loud chords without changing the gain of quiet notes.
  int excess = magnitude - knee;
  int limited = knee + excess * headroom / (excess + headroom);
  return static_cast<int16_t>(mixed < 0 ? -limited : limited);
}

void speakerTask(void*) {
  constexpr size_t framesPerBlock = 128;
  constexpr size_t blocksPerTestNote = SPEAKER_SAMPLE_RATE * 500 / (1000 * framesPerBlock);
  constexpr size_t toneBlocks = SPEAKER_SAMPLE_RATE * 400 / (1000 * framesPerBlock);
  constexpr size_t testBlocks = KEY_COUNT * blocksPerTestNote;
  constexpr size_t standbyBlocks = SPEAKER_SAMPLE_RATE * 200 / (1000 * framesPerBlock);
  int16_t samples[framesPerBlock * 2];
  PianoVoice voices[KEY_COUNT];
  uint8_t heldNotes = 0;
  uint8_t observedNotes = 0;
  size_t testBlock = testBlocks;
  size_t silentBlocks = 0;
  bool clocksRunning = true;
  const i2s_chan_handle_t txChannel = speakerI2S.txChan();
  while (true) {
    bool restartTest = testRequested.exchange(false, std::memory_order_relaxed);
    if (restartTest) {
      testBlock = 0;
      heldNotes = 0;
      for (auto& voice : voices) voice.releaseRemaining = RELEASE_FRAMES;
    }
    uint8_t notes = currentSpeakerNotes();
    bool testing = testBlock < testBlocks;
    if (testing) {
      bool inTone = testBlock % blocksPerTestNote < toneBlocks;
      notes = inTone ? static_cast<uint8_t>(1U << (testBlock / blocksPerTestNote)) : 0;
    }
    uint32_t now = millis();
    uint8_t changed = observedNotes ^ notes;
    bool aHeldNoteDropped = (heldNotes & ~notes) != 0;
    observedNotes = notes;
    bool silent = true;
    for (int note = 0; note < KEY_COUNT; ++note) {
      uint8_t bit = 1U << note;
      PianoVoice& voice = voices[note];
      if (changed & bit) voice.changedAt = now;
      uint32_t elapsed = now - voice.changedAt;
      bool pressed = (notes & bit) != 0;
      bool held = (heldNotes & bit) != 0;
      if (pressed && !held &&
          (testing || !aHeldNoteDropped || elapsed >= KEY_REPLACEMENT_GRACE_MS)) {
        heldNotes |= bit;
        voice.position = 0;
        voice.releaseRemaining = 0;
        voice.fadeFrom = voice.lastSample;
        voice.fadeRemaining = voice.fadeFrom ? RETRIGGER_FADE_FRAMES : 0;
      } else if (!pressed && held && (testing || elapsed >= KEY_RELEASE_GRACE_MS)) {
        heldNotes &= ~bit;
        voice.releaseRemaining = RELEASE_FRAMES;
      }
      if (voice.position < PIANO_PCM_FRAMES || voice.fadeRemaining > 0) silent = false;
    }

    if (!clocksRunning) {
      if ((silent && !testing) || i2s_channel_enable(txChannel) != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(5));
        continue;
      }
      clocksRunning = true;
      // Let the amplifier wake before sending the first note.
      vTaskDelay(pdMS_TO_TICKS(12));
    }
    if (testing) ++testBlock;
    if (!silent) silentBlocks = 0;
    for (size_t frame = 0; frame < framesPerBlock; frame++) {
      int mixed = 0;
      for (int note = 0; note < KEY_COUNT; ++note) mixed += voiceSample(voices[note], note);
      int16_t sample = limitSpeakerMix(mixed);
      samples[frame * 2] = sample;
      samples[frame * 2 + 1] = sample;
    }

    if (speakerI2S.write(samples, sizeof(samples)) != sizeof(samples)) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    if (silent && ++silentBlocks == standbyBlocks) {
      // Stop BCLK and LRCLK together so the MAX98357A enters standby.
      clocksRunning = i2s_channel_disable(txChannel) != ESP_OK;
      silentBlocks = 0;
    }
  }
}

bool initializeSpeaker() {
  speakerI2S.setPins(SPEAKER_BCLK_GPIO, SPEAKER_LRCLK_GPIO, SPEAKER_DATA_GPIO);
  if (!speakerI2S.begin(I2S_MODE_STD, SPEAKER_SAMPLE_RATE,
                        I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    return false;
  }

  if (xTaskCreate(speakerTask, "keyboard speaker", 4096, nullptr, 1, nullptr) != pdPASS) {
    speakerI2S.end();
    return false;
  }
  return true;
}

bool startSpeaker() {
  static bool attempted = false;
  static bool ready = false;
  if (!pianoPcm) return false;
  if (!attempted) {
    attempted = true;
    ready = initializeSpeaker();
    Serial.println(ready ? "Speaker initialized." : "Speaker initialization failed.");
  }
  return ready;
}

}  // namespace

bool prepareSpeakerAudio() {
  if (!SPEAKER_ENABLED || pianoPcm) return true;

  size_t encodedCapacity = 0;
  for (const auto& sample : PIANO_SAMPLES) encodedCapacity = max(encodedCapacity, sample.length);
  auto* encoded = static_cast<uint8_t*>(malloc(encodedCapacity));
  auto* frame = static_cast<int16_t*>(malloc(MP3_MAX_FRAME_SAMPLES * sizeof(int16_t)));
  auto* pcm = static_cast<int16_t*>(ps_malloc(KEY_COUNT * PIANO_PCM_FRAMES * sizeof(int16_t)));
  bool ready = encoded && frame && pcm;
  for (int note = 0; ready && note < KEY_COUNT; ++note) {
    ready = decodePianoNote(PIANO_SAMPLES[note], encoded, frame, pcm + note * PIANO_PCM_FRAMES);
    if (!ready) Serial.printf("Speaker could not decode %s.\n", PIANO_SAMPLES[note].note);
    delay(1);
  }
  free(encoded);
  free(frame);
  if (ready) pianoPcm = pcm;
  else free(pcm);
  return ready;
}

void startSpeakerOnTouch(uint8_t notes) {
  if (SPEAKER_ENABLED && notes) startSpeaker();
}

void playSpeakerTest() {
  if (!SPEAKER_ENABLED) {
    Serial.println("Speaker is disabled in Speaker.cpp.");
    return;
  }
  if (startSpeaker()) {
    testRequested.store(true, std::memory_order_relaxed);
    Serial.println("Speaker test: playing the eight notes from C4 through C5.");
  } else {
    Serial.println("Speaker test unavailable. Restart the ESP32 and retry.");
  }
}
