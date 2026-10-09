#!/usr/bin/env node
'use strict';

// One-off end-to-end pixel probe for SBS alpha packing.
//
// Runs the real game-capture.exe against a live Spout sender, publishes to
// VDO.Ninja, opens a real Chromium viewer, and reads the DECODED WIRE PIXELS
// back out of the <video> element via canvas. That is the only way to check the
// packed wire contract (left = colour, right = greyscale mask, colour straight)
// on actual transported frames rather than on the packer's own unit tests.
//
// usage: node e2e/sbs-alpha-pixel-probe.js --stream=<id> [--codec=h264|av1]
//        [--encoder=nvenc] [--width=1920] [--height=1080] [--fps=30]
//        [--bitrate=12000] [--out=<dir>]

const fs = require('fs');
const path = require('path');
const { spawn } = require('child_process');
const { chromium } = require('playwright');

function arg(name, fallback) {
  const hit = process.argv.find((a) => a.startsWith(`--${name}=`));
  return hit ? hit.slice(name.length + 3) : fallback;
}

const streamId = arg('stream', `sbs_probe_${Date.now()}`);
const codec = arg('codec', 'h264');
const encoder = arg('encoder', 'nvenc');
const width = Number(arg('width', '1920'));
const height = Number(arg('height', '1080'));
const fps = Number(arg('fps', '30'));
const bitrate = Number(arg('bitrate', '12000'));
const sender = arg('sender', 'Game Capture Spout Alpha Test');
const outDir = path.resolve(arg('out', path.resolve(__dirname, '../../.research/e2e-probe')));
fs.mkdirSync(outDir, { recursive: true });

const exe = path.resolve(__dirname, '../build-ci/bin/game-capture.exe');

const args = [
  '--headless',
  `--stream=${streamId}`,
  '--source=spout',
  `--spout-sender=${sender}`,
  '--alpha-packing=side-by-side-horizontal',
  `--video-encoder=${encoder}`,
  `--video-codec=${codec}`,
  `--width=${width}`,
  `--height=${height}`,
  `--fps=${fps}`,
  `--bitrate-kbps=${bitrate}`,
  `--duration-ms=60000`,
  `--diagnostics-out=${path.join(outDir, `diag-${codec}.json`)}`
];

const env = { ...process.env };
env.QT_PLUGIN_PATH = env.QT_PLUGIN_PATH || 'C:/vcpkg/installed/x64-windows/Qt6/plugins';
env.QT_QPA_PLATFORM = env.QT_QPA_PLATFORM || 'offscreen';

console.log(`[probe] codec=${codec} encoder=${encoder} ${width}x${height}@${fps} ${bitrate}kbps`);
console.log(`[probe] stream=${streamId}`);
console.log(`[probe] argv: ${args.join(' ')}`);

const publisher = spawn(exe, args, { env, stdio: ['ignore', 'pipe', 'pipe'], windowsHide: true });
const pubOut = [];
publisher.stdout.on('data', (c) => pubOut.push(c.toString()));
publisher.stderr.on('data', (c) => pubOut.push(c.toString()));

const wait = (ms) => new Promise((r) => setTimeout(r, ms));

async function waitForViewUrl(timeoutMs) {
  const start = Date.now();
  while (Date.now() - start < timeoutMs) {
    if (publisher.exitCode !== null) {
      throw new Error(`publisher exited early code=${publisher.exitCode}\n${pubOut.join('')}`);
    }
    if (/VIEW URL:/i.test(pubOut.join(''))) return true;
    await wait(300);
  }
  throw new Error('publisher never published a view URL');
}

// Runs in the page: pull decoded frames off the <video> and summarise the
// packed halves. Colour half stats + mask half stats + straight-alpha checks.
const pageProbe = () => {
  const video = document.querySelector('video');
  if (!video || !video.videoWidth) return { ready: false };
  const w = video.videoWidth;
  const h = video.videoHeight;
  if (w % 2 !== 0) return { ready: false, reason: 'odd width', w };

  const c = document.createElement('canvas');
  c.width = w; c.height = h;
  const ctx = c.getContext('2d', { willReadFrequently: true });

  const frames = [];
  return new Promise((resolve) => {
    let grabbed = 0;
    const grab = () => {
      ctx.drawImage(video, 0, 0, w, h);
      let data;
      try { data = ctx.getImageData(0, 0, w, h).data; } catch (e) { resolve({ ready: false, reason: 'tainted: ' + e.message }); return; }
      const halfW = w / 2;
      let maskRgbEqual = 0, maskPixels = 0;
      let colourViolations = 0, colourOpaquePixels = 0;
      let transparentPixels = 0, transparentNonBlack = 0;
      let maskMin = 255, maskMax = 0;
      // Alpha-edge quality: for partially transparent pixels, record how far the
      // colour channels sit above the alpha level. Straight (unassociated) data
      // legitimately can do that; premultiplied data cannot. A large share of
      // large excesses is what a soft edge looks like, and is the input the OBS
      // shader's no-un-premultiply path is designed for.
      let partialPixels = 0, excessGt8 = 0, excessGt32 = 0, excessGt96 = 0;
      const excessHistogram = { '0-8': 0, '9-32': 0, '33-96': 0, '97-255': 0 };
      // sample a stride to keep it fast but still cover the frame
      const step = 2;
      for (let y = 0; y < h; y += step) {
        for (let x = 0; x < halfW; x += step) {
          const li = (y * w + x) * 4;
          const ri = (y * w + (x + halfW)) * 4;
          const r = data[li], g = data[li + 1], b = data[li + 2];
          const mr = data[ri], mg = data[ri + 1], mb = data[ri + 2];
          maskPixels++;
          if (mr === mg && mg === mb) maskRgbEqual++;
          if (mr < maskMin) maskMin = mr;
          if (mr > maskMax) maskMax = mr;
          // The mask half carries alpha as luma; the colour half's original alpha
          // is not in the RGB, so straightness is checked against the mask value.
          colourOpaquePixels++;
          if (Math.max(r, g, b) > mr + 2) colourViolations++;
          if (mr <= 1) { transparentPixels++; if (r > 8 || g > 8 || b > 8) transparentNonBlack++; }
          if (mr > 8 && mr < 247) {
            partialPixels++;
            let excess = 0;
            for (let k = 0; k < 3; k++) {
              const d = data[li + k] - mr;
              if (d > excess) excess = d;
            }
            if (excess > 8) excessGt8++;
            if (excess > 32) excessGt32++;
            if (excess > 96) excessGt96++;
            if (excess <= 8) excessHistogram['0-8']++;
            else if (excess <= 32) excessHistogram['9-32']++;
            else if (excess <= 96) excessHistogram['33-96']++;
            else excessHistogram['97-255']++;
          }
        }
      }
      frames.push({
        maskRgbEqualFraction: maskPixels ? maskRgbEqual / maskPixels : 0,
        maskMin, maskMax,
        colourViolations,
        colourOpaquePixels,
        transparentPixels,
        transparentNonBlack,
        partialPixels,
        excessGt8, excessGt32, excessGt96,
        excessHistogram
      });
      grabbed++;
      if (grabbed >= 5) { resolve({ ready: true, w, h, frames }); return; }
      setTimeout(grab, 400);
    };
    grab();
  });
};

(async () => {
  let browser;
  try {
    await waitForViewUrl(30000);
    console.log('[probe] publisher published; opening viewer');
    await wait(6000);

    browser = await chromium.launch({ headless: true, args: ['--autoplay-policy=no-user-gesture-required', '--mute-audio'] });
    const page = await browser.newPage({ viewport: { width: 1000, height: 700 } });
    const url = `https://vdo.ninja/?view=${encodeURIComponent(streamId)}&autostart=&muted=`;
    await page.goto(url, { waitUntil: 'domcontentloaded', timeout: 45000 });

    // wait for a decoded frame
    const deadline = Date.now() + 45000;
    let state = null;
    while (Date.now() < deadline) {
      state = await page.evaluate(() => {
        const v = document.querySelector('video');
        return v ? { rs: v.readyState, w: v.videoWidth, h: v.videoHeight, t: v.currentTime } : null;
      });
      if (state && state.rs >= 2 && state.w > 0) break;
      await wait(1000);
    }
    if (!state || !state.w) throw new Error('viewer never decoded a frame: ' + JSON.stringify(state));
    console.log(`[probe] viewer decoded ${state.w}x${state.h} readyState=${state.rs} t=${state.t}`);

    const result = await page.evaluate(pageProbe);
    console.log('[probe] page result: ' + JSON.stringify(result));

    await page.screenshot({ path: path.join(outDir, `viewer-${codec}.png`) });

    fs.writeFileSync(path.join(outDir, `probe-${codec}.json`), JSON.stringify({
      streamId, codec, encoder, width, height, fps, bitrate,
      viewer: state, result
    }, null, 2));

    // park a little so packing is exercised over time
    await wait(6000);
  } catch (err) {
    console.error('[probe] ERROR: ' + err.message);
    process.exitCode = 1;
  } finally {
    if (browser) await browser.close().catch(() => {});
    try { publisher.kill(); } catch {}
    await wait(1500);
    const log = pubOut.join('');
    fs.writeFileSync(path.join(outDir, `publisher-${codec}.log`), log);
    console.log('[probe] publisher log lines: ' + log.split('\n').length);
    for (const line of log.split('\n')) {
      if (/\[AlphaPack\]|Packing|alpha_source|No Spout2|encode_failure|timeout|frames_sent|dropped/i.test(line)) {
        console.log('  PUB| ' + line.trim());
      }
    }
  }
})();
