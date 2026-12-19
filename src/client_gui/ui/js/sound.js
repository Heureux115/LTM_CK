/* ==========================================================================
   PulseChat — Subtle Web Audio Tactile & Notification Chimes
   ========================================================================== */
(function () {
  "use strict";

  let audioCtx = null;

  function ensureCtx() {
    if (!audioCtx) {
      const AC = window.AudioContext || window.webkitAudioContext;
      if (AC) {
        audioCtx = new AC();
      }
    }
    if (audioCtx && audioCtx.state === "suspended") {
      audioCtx.resume().catch(function () {});
    }
    return audioCtx;
  }

  function playTone(freqA, freqB, durationSec, peakGain) {
    try {
      const ctx = ensureCtx();
      if (!ctx) return;
      const now = ctx.currentTime;
      const osc = ctx.createOscillator();
      const gain = ctx.createGain();

      osc.type = "sine";
      osc.frequency.setValueAtTime(freqA, now);
      if (freqB) {
        osc.frequency.exponentialRampToValueAtTime(freqB, now + durationSec * 0.65);
      }

      gain.gain.setValueAtTime(0.0001, now);
      gain.gain.exponentialRampToValueAtTime(peakGain, now + 0.015);
      gain.gain.exponentialRampToValueAtTime(0.0001, now + durationSec);

      osc.connect(gain);
      gain.connect(ctx.destination);
      osc.start(now);
      osc.stop(now + durationSec + 0.02);
    } catch (_) {
      /* Bỏ qua nếu thiết bị âm thanh không khả dụng */
    }
  }

  window.PulseSound = {
    playIncoming: function (enabled) {
      if (!enabled) return;
      playTone(587.33, 880.0, 0.19, 0.055);
    },
    playSent: function (enabled) {
      if (!enabled) return;
      playTone(440.0, 554.37, 0.09, 0.03);
    }
  };
})();
