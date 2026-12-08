"use strict";

const wave = document.querySelector("#wave");
const drawing = wave.getContext("2d");
const frequency = document.querySelector("#frequency");
const play = document.querySelector("#play");
const status = document.querySelector("#status");
const level = document.querySelector("#volume");
const levelValue = document.querySelector("#volume-value");
const pitches = document.querySelectorAll('input[name="pitch"]');
let audio;
let playing = false;

function selectedPitch() {
  return Number(document.querySelector('input[name="pitch"]:checked').value);
}

function draw() {
  const pitch = selectedPitch();
  frequency.textContent = pitch + " Hz";
  if (!drawing) return;

  drawing.clearRect(0, 0, wave.width, wave.height);
  drawing.beginPath();
  const cycles = (pitch / 220) * 2;
  for (let x = 0; x <= wave.width; x += 2) {
    const y = wave.height * (0.5 + 0.3 * Math.sin(x / wave.width * cycles * 2 * Math.PI));
    drawing.lineTo(x, y);
  }
  drawing.lineWidth = 3;
  drawing.strokeStyle = "#f6b88a";
  drawing.stroke();
}

for (const pitch of pitches) pitch.addEventListener("change", draw);
level.addEventListener("input", () => { levelValue.value = level.value + "%"; });
draw();

const AudioEngine = window.AudioContext || window.webkitAudioContext;
if (AudioEngine) {
  play.disabled = false;
  play.addEventListener("click", async () => {
    if (playing) return;
    playing = true;
    play.disabled = true;

    try {
      audio ??= new AudioEngine();
      await audio.resume();
      const pitch = selectedPitch();
      const tone = audio.createOscillator();
      const volume = audio.createGain();
      const now = audio.currentTime;
      tone.frequency.value = pitch;
      volume.gain.setValueAtTime(0, now);
      volume.gain.linearRampToValueAtTime(0.18 * Number(level.value) / 100, now + 0.05);
      volume.gain.linearRampToValueAtTime(0, now + 1);
      tone.connect(volume).connect(audio.destination);
      tone.addEventListener("ended", () => {
        tone.disconnect();
        volume.disconnect();
        status.textContent = "Each tone plays for one second.";
        playing = false;
        play.disabled = false;
      }, { once: true });
      status.textContent = "Playing " + pitch + " Hz.";
      tone.start(now);
      tone.stop(now + 1);
    } catch (error) {
      status.textContent = "Audio playback was blocked. Press Play again or check browser audio settings.";
      playing = false;
      play.disabled = false;
    }
  });
} else {
  status.textContent = "This browser does not support audio playback.";
}
