#pragma once

#include <Arduino.h>

static const char PAGE[] PROGMEM = R"HTML(
<!DOCTYPE html>
<html>
<head>

<meta name="viewport"
content="width=device-width, initial-scale=1">

<title>Quantum Keyboard Fast Camera</title>

<style>

body {
  background:#101820;
  color:white;
  font-family:Arial,sans-serif;
  text-align:center;
  margin:0;
  padding:12px;
}

h1 {
  color:#00e5ff;
}

.panel {
  max-width:600px;
  margin:14px auto;
  padding:18px;
  background:#1d2935;
  border-radius:14px;
}

canvas {
  width:100%;
  max-width:400px;
  height:auto;
  border:2px solid #00e5ff;
  border-radius:8px;
}

.status {
  font-size:18px;
  font-weight:bold;
  margin:12px;
}

.pill {
  display:inline-block;
  padding:8px 14px;
  border-radius:20px;
  font-weight:bold;
  margin:8px;
}

.online {
  background:#064e3b;
  color:#00ff99;
}

.waiting {
  background:#665000;
  color:#ffe066;
}

.error {
  background:#601c25;
  color:#ff7777;
}

.fps {
  color:#00e5ff;
  font-size:22px;
  font-weight:bold;
  margin:10px;
}

.grid {
  display:grid;
  grid-template-columns:repeat(2,1fr);
  gap:7px;
}

.key {
  background:#344454;
  border:2px solid #526477;
  padding:13px 3px;
  border-radius:8px;
}

.key.active {
  background:#008b5b;
  border-color:#00ff99;
  box-shadow:0 0 12px #00ff99;
}

button {
  background:#00a878;
  color:white;
  border:0;
  padding:13px 18px;
  border-radius:8px;
  font-weight:bold;
  cursor:pointer;
}

.sound-actions, .sample-inputs {
  display:flex;
  flex-wrap:wrap;
  justify-content:center;
  align-items:center;
  gap:10px;
  margin:12px 0;
}

.sample-inputs input {
  max-width:100%;
}

</style>
</head>

<body>

<h1>QUANTUM KEYBOARD</h1>

<p>Fast Camera - Auto Circle Detection and Sound</p>

<div class="panel">

<h3>Live Camera</h3>

<div id="cameraStatus" class="pill waiting">
INITIALIZING CAMERA
</div>

<div class="fps">
FPS: <span id="fps">0.0</span>
</div>

<canvas id="view"
width="240"
height="320"></canvas>

<div id="paperStatus" class="status" role="status">
LOOKING FOR PRINTED CIRCLES
</div>

<p id="fingerInfo">NO PAD DETECTED</p>

<p id="areaInfo">Changed skin pixels: 0</p>

</div>

<div class="panel">

<h3>Circle Detection</h3>

<p>
Show all eight circles with your hands off the paper.
The camera finds the circles again if the paper moves.
</p>

<button onclick="calibrate()">
RESCAN CIRCLES
</button>

<p id="calStatus" class="pill waiting">
SCANNING
</p>

<p id="calInfo"></p>

</div>

<div class="panel">

<h3>Currently Detected Keys</h3>

<div id="current" class="status">
NO PAD DETECTED
</div>

<h3>Eight White Keys</h3>

<div id="keys" class="grid"></div>

</div>

<div class="panel">
<h3>Laptop sound</h3>
<div class="sound-actions">
  <button id="laptopSoundToggle" type="button">Enable laptop sound</button>
  <button id="testSample" type="button">Test note</button>
</div>
<div class="sample-inputs">
  <label for="sampleNote">Key</label>
  <select id="sampleNote"></select>
  <label for="sampleFile">WAV file</label>
  <input id="sampleFile" type="file" accept=".wav,audio/wav,audio/x-wav">
</div>
<p id="sampleStatus" role="status"></p>
</div>

<script>

const canvas =
  document.getElementById("view");

const ctx = canvas.getContext("2d");

const notes = [
  "C4","D4","E4","F4",
  "G4","A4","B4","C5"
];

let lastTime = 0;
let fps = 0;
let displayedNotes = null;

const keyGrid =
  document.getElementById("keys");

notes.forEach(note => {

  const element =
    document.createElement("div");

  element.className = "key";
  element.id = "key-" + note;

  element.innerHTML =
    note + "<br><small>WAITING</small>";

  keyGrid.appendChild(element);
});

const frequencies = [261.626, 293.665, 329.628, 349.228, 391.995, 440, 493.883, 523.251];
const laptopSoundToggle = document.getElementById("laptopSoundToggle");
const sampleNote = document.getElementById("sampleNote");
const sampleFile = document.getElementById("sampleFile");
const testSample = document.getElementById("testSample");
const sampleStatus = document.getElementById("sampleStatus");
const samples = new Map();
const pendingPiano = new Map();
let pianoStarted = false;
let laptopAudio;
let laptopMix;
let laptopSoundEnabled = false;
let lastDetectedNotes = [];
const playingSounds = new Map();

notes.forEach(note => {
  const option = document.createElement("option");
  option.value = note;
  option.textContent = note;
  sampleNote.appendChild(option);
});
sampleNote.value = notes[0];

function showSample() {
  const note = sampleNote.value;
  const sample = samples.get(note);
  if (sample) {
    sampleStatus.textContent = sample.bundled
      ? note + " plays the piano recording."
      : note + " plays " + sample.name;
  } else if (!pianoStarted) {
    sampleStatus.textContent = "Enable laptop sound to load the piano recordings.";
  } else if (pendingPiano.has(note)) {
    sampleStatus.textContent = "Loading the " + note + " piano recording…";
  } else {
    sampleStatus.textContent = note + " plays a built-in tone.";
  }
}

function getLaptopAudio() {
  if (!laptopAudio) {
    const Audio = window.AudioContext || window.webkitAudioContext;
    if (!Audio) throw new Error("Browser audio is unavailable.");
    laptopAudio = new Audio();
    // Keep single notes at their usual gain and limit overlapping peaks.
    laptopMix = laptopAudio.createDynamicsCompressor();
    laptopMix.threshold.value = -2;
    laptopMix.knee.value = 1;
    laptopMix.ratio.value = 20;
    laptopMix.attack.value = 0.001;
    laptopMix.release.value = 0.10;
    laptopMix.connect(laptopAudio.destination);
  }
  return laptopAudio;
}

async function loadPianoNote(audio, note) {
  try {
    if (samples.has(note)) return;
    const response = await fetch("/piano?note=" + note);
    if (!response.ok) return;
    const buffer = await audio.decodeAudioData(await response.arrayBuffer());
    if (!samples.has(note)) samples.set(note, {buffer, bundled: true});
  } catch {
    // Keep the synthetic tone available if a recording cannot load.
  } finally {
    pendingPiano.delete(note);
    if (sampleNote.value === note) showSample();
  }
}

async function enableLaptopSound() {
  const audio = getLaptopAudio();
  if (audio.state !== "running") await audio.resume();
  laptopSoundEnabled = true;
  laptopSoundToggle.textContent = "Mute laptop sound";
  if (!pianoStarted) {
    pianoStarted = true;
    // One audio download at a time leaves room for camera requests.
    let next = Promise.resolve();
    for (const note of notes) {
      next = next.then(() => loadPianoNote(audio, note));
      pendingPiano.set(note, next);
    }
    showSample();
  }
}

function stopLaptopNote(note) {
  const source = playingSounds.get(note);
  if (!source) return;
  playingSounds.delete(note);
  source.stop();
}

function playLaptopNote(note) {
  const pitch = frequencies[notes.indexOf(note)];
  if (!pitch || !laptopSoundEnabled || laptopAudio?.state !== "running") return;

  try {
    stopLaptopNote(note);
    const sample = samples.get(note);
    const start = laptopAudio.currentTime;
    const volume = laptopAudio.createGain();
    const source = sample ? laptopAudio.createBufferSource() : laptopAudio.createOscillator();
    if (sample) {
      source.buffer = sample.buffer;
      volume.gain.setValueAtTime(0.95, start);
    } else {
      source.type = "sine";
      source.frequency.setValueAtTime(pitch, start);
      volume.gain.setValueAtTime(0.001, start);
      volume.gain.exponentialRampToValueAtTime(0.75, start + 0.008);
      volume.gain.exponentialRampToValueAtTime(0.001, start + 0.28);
    }
    source.connect(volume);
    volume.connect(laptopMix);
    source.onended = () => {
      if (playingSounds.get(note) === source) playingSounds.delete(note);
      source.disconnect();
      volume.disconnect();
    };
    source.start(start);
    playingSounds.set(note, source);
    if (!sample) source.stop(start + 0.28);
  } catch {
    sampleStatus.textContent = "Laptop sound could not play.";
  }
}

function playDetectedNotes(active) {
  if (!laptopSoundEnabled) return;
  for (const note of active) {
    if (!lastDetectedNotes.includes(note)) playLaptopNote(note);
  }
  lastDetectedNotes = active;
}

laptopSoundToggle.addEventListener("click", async () => {
  try {
    if (laptopSoundEnabled) {
      laptopSoundEnabled = false;
      lastDetectedNotes = [];
      for (const note of playingSounds.keys()) stopLaptopNote(note);
      laptopSoundToggle.textContent = "Enable laptop sound";
    } else {
      await enableLaptopSound();
    }
  } catch {
    sampleStatus.textContent = "Could not turn on laptop sound.";
  }
});

testSample.addEventListener("click", async () => {
  const note = sampleNote.value;
  try {
    await enableLaptopSound();
    if (!samples.has(note)) await pendingPiano.get(note);
    playLaptopNote(note);
  } catch {
    sampleStatus.textContent = "Could not turn on laptop sound.";
  }
});

sampleNote.addEventListener("change", showSample);
sampleFile.addEventListener("change", async () => {
  const file = sampleFile.files[0];
  if (!file) return;

  const note = sampleNote.value;
  sampleFile.disabled = true;
  sampleStatus.textContent = "Reading WAV for " + note + "…";
  try {
    const buffer = await getLaptopAudio().decodeAudioData(await file.arrayBuffer());
    samples.set(note, {name: file.name, buffer});
    sampleStatus.textContent = note + " loaded " + file.name;
  } catch {
    sampleStatus.textContent = "Could not read that WAV. Try a PCM WAV file.";
  } finally {
    sampleFile.value = "";
    sampleFile.disabled = false;
  }
});
showSample();

// =====================================================
// FPS
// =====================================================

function updateFPS() {

  const now = performance.now();

  if (lastTime > 0) {

    const value =
      1000 / (now - lastTime);

    fps =
      fps === 0
        ? value
        : fps * 0.8 + value * 0.2;

    setText("fps", fps.toFixed(1));
  }

  lastTime = now;
}

// =====================================================
// DRAW PAD OVERLAYS
// =====================================================

function drawPads(active, pads, radius) {

  for (let i = 0; i < notes.length; i++) {
    const [x, y] = pads[i];


    ctx.beginPath();

    ctx.arc(
      x,
      y,
      radius,
      0,
      Math.PI * 2
    );

    ctx.lineWidth = 2.5;

    ctx.strokeStyle =
      active.includes(notes[i])
        ? "#00ff99"
        : "#00d9ff";

    ctx.stroke();

    ctx.fillStyle = "white";
    ctx.font = "bold 10px Arial";
    ctx.textAlign = "center";

    ctx.fillText(
      notes[i],
      x,
      y - radius - 4
    );
  }
}

// =====================================================
// UPDATE KEY DISPLAY
// =====================================================

function updateKeys(active, label) {
  if (label === displayedNotes) return;
  displayedNotes = label;

  notes.forEach(note => {

    const element =
      document.getElementById("key-" + note);

    const isActive =
      active.includes(note);

    element.classList.toggle(
      "active",
      isActive
    );

    element.innerHTML =
      note +
      "<br><small>" +
      (isActive ? "PAD DETECTED" : "WAITING") +
      "</small>";
  });

  document.getElementById("current").innerText =
    label || "NO PAD DETECTED";
}

// =====================================================
// STATUS
// =====================================================

function setStatus(id, className, message) {
  const element = document.getElementById(id);
  const classes = "pill " + className;
  if (element.className !== classes) element.className = classes;
  if (element.textContent !== message) element.textContent = message;
}

function setText(id, message) {
  const element = document.getElementById(id);
  if (element.textContent !== message) element.textContent = message;
}

// =====================================================
// CALIBRATION
// =====================================================

async function calibrate() {

  setStatus("calStatus", "waiting", "SCANNING");
  document.getElementById("calInfo").innerText = "";

  try {
    const response = await fetch("/calibrate", {cache:"no-store"});
    if (!response.ok) throw new Error(await response.text());
  } catch (error) {
    setStatus("calStatus", "error", "RESCAN FAILED");
    document.getElementById("calInfo").innerText = error.message;
  }
}

// =====================================================
// =====================================================
// LIVE CAMERA
// =====================================================

function requestFrame(after) {
  return fetch("/frame?after=" + after, {cache:"no-store"}).then(
    response => ({response}),
    error => ({error})
  );
}

async function loop() {
  let lastSequence = 0;
  let nextFrame = requestFrame(lastSequence);
  while (true) {
    try {
      const {response, error} = await nextFrame;
      nextFrame = null;
      if (error) throw error;
      if (response.status === 204) {
        nextFrame = requestFrame(lastSequence);
        continue;
      }
      if (!response.ok) {
        throw new Error(await response.text() || "Camera frame failed");
      }

      const blob = await response.blob();
      lastSequence = Number(response.headers.get("X-Frame")) || 0;
      nextFrame = requestFrame(lastSequence);

      const bitmap =
        await createImageBitmap(blob);

      ctx.clearRect(0, 0, canvas.width, canvas.height);
      if (bitmap.width > bitmap.height) {
        ctx.save();
        ctx.translate(canvas.width, 0);
        ctx.rotate(Math.PI / 2);
        ctx.drawImage(bitmap, 0, 0, canvas.height, canvas.width);
        ctx.restore();
      } else {
        ctx.drawImage(bitmap, 0, 0, canvas.width, canvas.height);
      }

      bitmap.close();

      const detected =
        (response.headers.get("X-Keys") ?? response.headers.get("X-Key") ?? "").split(",");
      const active = notes.filter(note => detected.includes(note));
      const activeLabel = active.join(", ");

      const pixels = Number(
        response.headers.get("X-Pixels") || 0
      );

      const ready =
        response.headers.get("X-Ready") === "1";

      if (ready) {
        const coordinates = response.headers.get("X-Pads") || "";
        const pads = coordinates.split(";").map(pair => pair.split(",").map(Number));
        const radius = Number(response.headers.get("X-Pad-Radius"));
        if (pads.length === notes.length && radius > 0) {
          drawPads(active, pads, radius);
        }
      }
      updateKeys(active, activeLabel);
      playDetectedNotes(ready ? active : []);
      updateFPS();

      setText("fingerInfo", activeLabel
        ? (active.length === 1 ? "PAD DETECTED: " : "PADS DETECTED: ") + activeLabel
        : "NO PAD DETECTED");
      setText("areaInfo", "Changed skin pixels: " + pixels);

      setStatus(
        "cameraStatus",
        "online",
        "CAMERA ONLINE"
      );

      setText("paperStatus",
        ready ? "PRINTED CIRCLES DETECTED" : "LOOKING FOR PRINTED CIRCLES");
      setStatus("calStatus", ready ? "online" : "waiting",
        ready ? "READY TO PLAY" : "SCANNING");
      if (ready) setText("calInfo", "");

    } catch(error) {

      setStatus(
        "cameraStatus",
        "error",
        "CAMERA CONNECTION ERROR"
      );

      setText("fingerInfo", error.message);
      await new Promise(resolve => setTimeout(resolve, 150));
    }
    if (!nextFrame) nextFrame = requestFrame(lastSequence);
  }
}

loop();

</script>

</body>
</html>
)HTML";
