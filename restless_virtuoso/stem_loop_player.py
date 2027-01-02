#!/usr/bin/env python3
"""Play every WAV stem in [stems] together, select the loop and save it to song.json.

Put this file anywhere inside the song's folder tree and double-click it.
"""

import http.server
import json
import math
import os
import re
import shutil
import sys
import tempfile
import threading
import webbrowser
from urllib.parse import parse_qs, urlparse

import numpy as np
from scipy.io import wavfile

MIN_LOOP_SECONDS = 0.01
MAX_CROSSFADE_MS = 4999.0


def natural(name):
    return [int(part) if part.isdigit() else part.lower() for part in re.split(r'(\d+)', name)]


def find_stems(start):
    folder = os.path.abspath(start)
    while True:
        if os.path.basename(folder).lower() == '[stems]' and os.path.isdir(folder):
            return folder
        path = os.path.join(folder, '[stems]')
        if os.path.isdir(path):
            return path
        parent = os.path.dirname(folder)
        if parent == folder:
            return None
        folder = parent


def find_song(start, stems_dir):
    folder = os.path.abspath(start)
    while True:
        path = os.path.join(folder, 'song.json')
        if os.path.isfile(path):
            return path
        parent = os.path.dirname(folder)
        if parent == folder:
            break
        folder = parent
    return os.path.join(os.path.dirname(stems_dir), 'song.json')


def read_song(path):
    if not os.path.isfile(path):
        return {}
    with open(path, 'r', encoding='utf-8') as f:
        text = f.read()
    if not text.strip():
        return {}
    data = json.loads(text)
    if not isinstance(data, dict):
        raise ValueError('song.json does not hold a JSON object')
    return data


def read_loop(song, duration):
    value = song.get('loop')
    if not isinstance(value, list) or len(value) != 2:
        return None
    try:
        start = float(value[0]) * 1000.0
        end = float(value[1]) * 1000.0
    except (TypeError, ValueError):
        return None
    if not (math.isfinite(start) and math.isfinite(end)) or end <= start:
        return None
    duration_ms = duration * 1000.0
    start = max(0.0, min(duration_ms, start))
    end = max(0.0, min(duration_ms, end))
    if end - start < MIN_LOOP_SECONDS * 1000.0:
        return None
    return {'from': round(start, 3), 'to': round(end, 3)}


def to_float(raw):
    if raw.dtype == np.int16:
        return raw.astype(np.float32) / 32768.0
    if raw.dtype == np.int32:
        return raw.astype(np.float32) / 2147483648.0
    if raw.dtype == np.uint8:
        return (raw.astype(np.float32) - 128.0) / 128.0
    return raw.astype(np.float32)


# A Python copy of analysis/crossfade.c: each ramp's fade length follows the peak
# amplitude of its own signal, between the low and high lengths.
class Ramp:
    def __init__(self, rate, high_ms):
        self.length = rate / 1000.0 * high_ms
        self.toggle = 0.0
        self.go = 0.0
        self.last_amp = 0.0


def ramp_process(ramp, signal, movement, elapsed, rate, low_ms, high_ms):
    samples_per_ms = rate / 1000.0
    high_samples = samples_per_ms * high_ms
    low_samples = samples_per_ms * low_ms
    if movement != 0.0:
        ramp.length = high_samples
        ramp.go = float(elapsed)
        ramp.toggle = 1.0 if movement > 0.0 else 0.0

    magnitude = abs(signal)
    if magnitude > ramp.last_amp:
        amp = magnitude
    elif low_samples > 1.0:
        amp = ramp.last_amp + (magnitude - ramp.last_amp) / low_samples
    else:
        amp = magnitude
    ramp.last_amp = amp

    target = amp * high_samples
    if target < low_samples:
        target = low_samples
    if target > ramp.length:
        target = ramp.length
    ramp.length = target

    age = float(elapsed) - ramp.go
    fade = age / ramp.length if ramp.length > 0 else 1.0
    fade = min(1.0, max(0.0, fade))
    fade = abs(ramp.toggle - fade)
    return signal * fade, fade


class Crossfade:
    def __init__(self, rate, low_ms, high_ms):
        if low_ms < 0.001:
            low_ms = 0.001
        if high_ms < low_ms:
            high_ms = low_ms
        self.rate = rate if rate > 0 else 44100.0
        self.low_ms = low_ms
        self.high_ms = high_ms
        self.ramp1 = Ramp(self.rate, high_ms)
        self.ramp2 = Ramp(self.rate, high_ms)
        self.direction = -1.0
        self.last_control = 0.0
        self.elapsed = 0

    def process(self, control, s1, s2):
        m1, f1 = ramp_process(self.ramp1, s1, self.direction, self.elapsed,
                              self.rate, self.low_ms, self.high_ms)
        m2, f2 = ramp_process(self.ramp2, s2, self.direction * -1.0, self.elapsed,
                              self.rate, self.low_ms, self.high_ms)
        done1 = f1 <= 0.0 if self.ramp1.toggle > 0.5 else f1 >= 1.0
        done2 = f2 <= 0.0 if self.ramp2.toggle > 0.5 else f2 >= 1.0
        finished = done1 and done2
        self.direction = 0.0
        if finished:
            diff = control - self.last_control
            if diff != 0.0:
                self.direction = diff
        self.last_control = control
        self.elapsed += 1
        return m1 + m2, not finished


def dynamic_crossfade(tail, head, rate, low_ms, high_ms, limit):
    cf = Crossfade(rate, low_ms, high_ms)
    cf.direction = 1.0
    cf.last_control = 1.0
    blend = np.zeros(limit, np.float32)
    count = 0
    for i in range(limit):
        value, busy = cf.process(1.0, float(tail[i]), float(head[i]))
        blend[i] = value
        count = i + 1
        if not busy:
            break
    return blend, count


def channel_signal(stem, output, rate):
    sig = stem['data'][:, output % stem['channels']]
    if stem['rate'] != rate:
        length = int(round(len(sig) * rate / stem['rate']))
        if length > 1:
            sig = np.interp(np.linspace(0, len(sig) - 1, length),
                            np.arange(len(sig)), sig).astype(np.float32)
        else:
            sig = np.zeros(0, np.float32)
    return sig


def render_loop(loop, stems, rate, scale):
    s0 = max(0, int(round(loop['from'] / 1000.0 * rate)))
    s1 = max(s0 + 1, int(round(loop['to'] / 1000.0 * rate)))
    length = s1 - s0
    low = 999000.0 / rate
    high = min((length / float(rate)) * 500.0, MAX_CROSSFADE_MS)
    if high < low:
        high = low

    mixed = np.zeros((length, 2), np.float32)
    for stem in stems:
        for output in (0, 1):
            sig = channel_signal(stem, output, rate)
            total = len(sig)
            span = min(max(1, int(math.ceil(high * rate / 1000.0)) + 2), length)
            head = np.zeros(span, np.float32)
            m = max(0, min(total - s0, span))
            if m > 0:
                head[:m] = sig[s0:s0 + m]
            tail = np.zeros(span, np.float32)
            m = max(0, min(total - s1, span))
            if m > 0:
                tail[:m] = sig[s1:s1 + m]
            blend, count = dynamic_crossfade(tail, head, rate, low, high, span)
            mixed[:count, output] += blend[:count]
            if count < length:
                m = max(0, min(total - (s0 + count), length - count))
                if m > 0:
                    mixed[count:count + m, output] += sig[s0 + count:s0 + count + m]
    pcm = np.clip(np.round(mixed * scale * 32767.0), -32768, 32767).astype('<i2')
    return pcm


def peak_pairs(arr, a, b, width):
    total = len(arr)
    a = max(0, a)
    b = max(a, b)
    out = np.zeros((width, 2), dtype='<i2')
    if b <= a or a >= total:
        return out.tobytes()
    length = b - a
    if length < width:
        idx = a + ((np.arange(width, dtype=np.int64) * length) // width)
        out[:, 0] = np.where(idx < total, arr[np.minimum(idx, total - 1)], 0)
        out[:, 1] = out[:, 0]
        return out.tobytes()
    starts = (np.arange(width, dtype=np.int64) * length) // width
    segment = arr[a:min(total, b)]
    count = int(np.searchsorted(starts, len(segment), 'left'))
    out[:count, 0] = np.minimum.reduceat(segment, starts[:count])
    out[:count, 1] = np.maximum.reduceat(segment, starts[:count])
    return out.tobytes()


DATA = {}


def build_project(script_dir):
    stems_dir = find_stems(script_dir)
    if not stems_dir:
        raise RuntimeError('No [stems] folder was found in %s or any parent folder.' % script_dir)
    song_path = find_song(script_dir, stems_dir)

    names = sorted((name for name in os.listdir(stems_dir)
                    if name.lower().endswith('.wav')
                    and os.path.isfile(os.path.join(stems_dir, name))), key=natural)
    if not names:
        raise RuntimeError('No WAV files were found in %s.' % stems_dir)

    stems = []
    for name in names:
        path = os.path.join(stems_dir, name)
        try:
            rate, raw = wavfile.read(path)
        except Exception as error:
            print('%s: could not read (%s)' % (name, error))
            continue
        if raw.ndim == 1:
            raw = raw[:, None]
        if raw.size == 0 or not rate:
            print('%s: no audio; skipped' % name)
            continue
        data = to_float(raw)
        frames = data.shape[0]
        mono = data.mean(axis=1)
        pcm = np.clip(np.round(mono * 32768.0), -32768, 32767).astype('<i2')
        stems.append({
            'name': os.path.splitext(name)[0],
            'rate': int(rate),
            'channels': int(data.shape[1]),
            'frames': int(frames),
            'duration': frames / float(rate),
            'data': data,
            'pcm': pcm,
        })
    if not stems:
        raise RuntimeError('Every WAV file in %s could not be read.' % stems_dir)

    mix_rate = max(stem['rate'] for stem in stems)
    duration = max(stem['duration'] for stem in stems)
    frames = max(int(round(stem['duration'] * mix_rate)) for stem in stems)
    mix = np.zeros((frames, 2), np.float32)
    for stem in stems:
        for output in (0, 1):
            sig = channel_signal(stem, output, mix_rate)
            count = min(len(sig), frames)
            mix[:count, output] += sig[:count]
    peak = float(np.max(np.abs(mix))) if mix.size else 0.0
    scale = 1.0 / peak if peak > 0.0 else 1.0
    master = np.clip(np.round(mix * scale * 32767.0), -32768, 32767).astype('<i2')

    temp_dir = tempfile.mkdtemp(prefix='stem_loop_player_')
    master_path = os.path.join(temp_dir, 'master.wav')
    wavfile.write(master_path, mix_rate, master)

    try:
        song = read_song(song_path)
    except (ValueError, OSError) as error:
        print('Could not read %s: %s' % (song_path, error))
        song = {}
    loop = read_loop(song, duration)

    meta = {
        'project': os.path.basename(os.path.dirname(stems_dir)),
        'stemsDir': stems_dir,
        'songPath': song_path,
        'duration': duration,
        'loop': loop,
        'loopVersion': 0,
        'stems': [{
            'name': stem['name'],
            'rate': stem['rate'],
            'channels': stem['channels'],
            'samples': stem['frames'],
            'duration': round(stem['duration'], 6),
        } for stem in stems],
    }

    DATA.update({
        'stems': stems,
        'master_path': master_path,
        'mix_rate': mix_rate,
        'duration': duration,
        'scale': scale,
        'song_path': song_path,
        'meta': meta,
        'loop_wav': None,
        'version': 0,
        'lock': threading.Lock(),
    })
    if loop:
        save_loop_to_song(loop, write_json=False)


def write_song(path, song):
    folder = os.path.dirname(path)
    temp = os.path.join(folder, '.song.json.tmp')
    with open(temp, 'w', encoding='utf-8') as f:
        json.dump(song, f, indent=2)
        f.write('\n')
    os.replace(temp, path)


def save_loop_to_song(loop, write_json=True):
    duration_ms = DATA['duration'] * 1000.0
    start = max(0.0, min(duration_ms, float(loop['from'])))
    end = max(0.0, min(duration_ms, float(loop['to'])))
    if end - start < MIN_LOOP_SECONDS * 1000.0:
        raise ValueError('The loop is too short.')
    loop = {'from': round(start, 3), 'to': round(end, 3)}

    song = {}
    if write_json:
        song = read_song(DATA['song_path'])
        song['loop'] = [round(loop['from'] / 1000.0, 6), round(loop['to'] / 1000.0, 6)]

    pcm = render_loop(loop, DATA['stems'], DATA['mix_rate'], DATA['scale'])
    temp = os.path.join(os.path.dirname(DATA['master_path']), 'loop.wav')
    wavfile.write(temp, DATA['mix_rate'], pcm)
    with open(temp, 'rb') as f:
        loop_bytes = f.read()

    if write_json:
        write_song(DATA['song_path'], song)

    with DATA['lock']:
        DATA['loop_wav'] = loop_bytes
        DATA['version'] += 1
        DATA['meta']['loop'] = loop
        DATA['meta']['loopVersion'] = DATA['version']
    return loop


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def send_json(self, code, payload):
        body = json.dumps(payload).encode('utf-8')
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        parsed = urlparse(self.path)
        route = parsed.path
        try:
            if route == '/':
                body = HTML.encode('utf-8')
                self.send_response(200)
                self.send_header('Content-Type', 'text/html; charset=utf-8')
                self.send_header('Content-Length', str(len(body)))
                self.send_header('Cache-Control', 'no-store')
                self.end_headers()
                self.wfile.write(body)
            elif route == '/meta':
                self.send_json(200, DATA['meta'])
            elif route == '/audio':
                self.serve_file(DATA['master_path'], 'audio/wav')
            elif route == '/loop.wav':
                with DATA['lock']:
                    body = DATA['loop_wav']
                if not body:
                    self.send_error(404)
                    return
                self.send_response(200)
                self.send_header('Content-Type', 'audio/wav')
                self.send_header('Content-Length', str(len(body)))
                self.send_header('Cache-Control', 'no-store')
                self.end_headers()
                self.wfile.write(body)
            elif route == '/wave':
                query = parse_qs(parsed.query)
                index = int(query.get('i', ['0'])[0])
                a = int(float(query.get('start', ['0'])[0]))
                b = int(float(query.get('end', ['0'])[0]))
                width = max(1, min(4096, int(query.get('w', ['1000'])[0])))
                arr = DATA['stems'][index]['pcm']
                body = peak_pairs(arr, a, b, width)
                self.send_response(200)
                self.send_header('Content-Type', 'application/octet-stream')
                self.send_header('Content-Length', str(len(body)))
                self.send_header('Cache-Control', 'no-store')
                self.end_headers()
                self.wfile.write(body)
            else:
                self.send_error(404)
        except (OSError, ValueError, IndexError) as error:
            self.send_json(500, {'ok': False, 'error': str(error)})

    def do_POST(self):
        parsed = urlparse(self.path)
        if parsed.path != '/loop':
            self.send_error(404)
            return
        try:
            length = int(self.headers.get('Content-Length', '0'))
            body = self.rfile.read(min(length, 65536))
            payload = json.loads(body.decode('utf-8'))
            loop = save_loop_to_song(payload, write_json=True)
            with DATA['lock']:
                version = DATA['version']
            self.send_json(200, {'ok': True, 'loop': loop, 'version': version,
                                 'path': DATA['song_path']})
        except (ValueError, KeyError, OSError, TypeError) as error:
            self.send_json(400, {'ok': False, 'error': str(error)})

    def serve_file(self, path, content_type):
        size = os.path.getsize(path)
        self.send_response(200)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(size))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        with open(path, 'rb') as f:
            while True:
                chunk = f.read(65536)
                if not chunk:
                    break
                self.wfile.write(chunk)


HTML = r"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<link rel="icon" href="data:,">
<title>Stem Loop Player</title>
<style>
  * { box-sizing:border-box; margin:0; padding:0; }
  body { font-family:'Segoe UI',-apple-system,BlinkMacSystemFont,Roboto,Helvetica,Arial,sans-serif; background:#f8f9fa; color:#2c3e50; padding:20px; }
  .container { max-width:1250px; margin:0 auto; background:#fff; padding:25px; border-radius:10px; box-shadow:0 4px 15px rgba(0,0,0,.1); }
  h1 { color:#2c3e50; border-bottom:2px solid #ecf0f1; padding-bottom:10px; margin-top:0; font-size:1.45rem; }
  #subtitle { font-size:14px; color:#7f8c8d; margin-bottom:18px; }
  .section-title { font-size:18px; font-weight:bold; margin-top:22px; margin-bottom:12px; color:#34495e; }
  .canvas-container { position:relative; margin-top:6px; border:1px solid #dcdde1; border-radius:8px; overflow:hidden; background:#fff; }
  canvas { display:block; width:100%; cursor:crosshair; }
  .stem-canvas { height:80px; }
  .legend { display:flex; gap:16px; flex-wrap:wrap; font-size:13px; color:#7f8c8d; margin-top:10px; align-items:center; }
  .swatch { display:inline-block; width:18px; height:10px; border-radius:2px; vertical-align:middle; margin-right:5px; }
  #loopInfo { color:#2980b9; font-weight:600; }
  #saveStatus { color:#7f8c8d; }
  .hint { font-size:12px; color:#7f8c8d; margin-top:6px; }
  .playbar { display:flex; align-items:center; gap:14px; margin:14px 0 4px; background:#f4f6f8; border:1px solid #dcdde1; border-radius:8px; padding:10px 14px; }
  #playBtn { width:42px; height:36px; border:none; border-radius:6px; background:#2980b9; color:#fff; font-size:16px; cursor:pointer; }
  #playBtn:hover { opacity:.88; }
  #timeText { font-family:monospace; font-size:13px; color:#2c3e50; white-space:nowrap; }
  #progress { position:relative; flex:1; height:22px; background:#dfe4ea; border-radius:5px; cursor:pointer; overflow:hidden; }
  #progressFill { position:absolute; left:0; top:0; bottom:0; width:0; background:#74b9ff; }
  #progressLoop { position:absolute; top:0; bottom:0; background:rgba(41,128,185,0.35); display:none; }
  #progressHead { position:absolute; top:0; bottom:0; width:2px; background:#e67e22; left:0; }
  .card { border:1px solid #dcdde1; border-radius:8px; padding:8px 10px; margin-bottom:10px; }
  .card-head { display:flex; align-items:center; gap:12px; margin-bottom:4px; flex-wrap:wrap; }
  .stem-name { font-size:13px; font-weight:bold; color:#2c3e50; font-family:monospace; }
  .stem-meta { font-size:12px; color:#7f8c8d; }
  .view-range { margin-left:auto; font-size:12px; color:#2980b9; font-family:monospace; font-weight:bold; }
  .btn { background:#2980b9; color:#fff; border:none; border-radius:6px; padding:3px 10px; font-size:11px; font-weight:600; cursor:pointer; }
  .btn:hover { opacity:.85; }
  footer { font-size:12px; color:#7f8c8d; margin-top:12px; }
</style>
</head>
<body>
<div class="container">
  <h1>Stem Loop Player</h1>
  <div id="subtitle"></div>

  <div class="legend">
    <span><span class="swatch" style="background:rgba(44,62,80,0.55)"></span>Stem waveform</span>
    <span><span class="swatch" style="background:rgba(52,152,219,0.35);border:1px dashed #2980b9"></span>Loop</span>
    <span><span class="swatch" style="background:#e67e22"></span>Playhead</span>
    <span id="loopInfo">No loop selected</span>
    <span id="saveStatus"></span>
  </div>

  <div class="playbar">
    <button id="playBtn" title="Play / pause">&#9654;</button>
    <span id="timeText">0:00.00 / 0:00.00</span>
    <div id="progress"><div id="progressLoop"></div><div id="progressFill"></div><div id="progressHead"></div></div>
  </div>
  <div class="hint">The master player mixes every stem the way the Restless Virtuoso master mix does: all stems summed and peak-normalized to 1. Drag across the time numbers under any stem graph to select the loop; release to save it to song.json. Playback loops the selection at its exact points and crossfades each stem individually at the loop return, as crossfade.c does.</div>

  <div class="section-title">Stems</div>
  <div id="rows"></div>
  <footer>Each graph: drag horizontally on the waveform to zoom, right-click to zoom out one level, click the waveform to move the playhead and play, Reset Zoom restores the whole song. A zoomed graph follows the playhead while the song plays.</footer>
</div>
<script>
const $ = id => document.getElementById(id);
const MIN_ZOOM_MS = 10;
let META = null;
let loop = null;
let loopFromSec = 0, loopLenSec = 0;
let ctx = null, masterBuf = null, loopBuf = null;
let playing = false, pos = 0;
let playingMode = 'full', startedAt = 0, basePos = 0, loopOffset = 0, switchTime = null;
let fullSrc = null, loopSrc = null;
let raf = 0, lastPaint = 0;
let views = [], loopPreview = null, saveToken = 0;

function fmtClock(sec, decimals) {
  sec = Math.max(0, sec);
  const m = Math.floor(sec / 60), s = sec - m * 60;
  return m + ':' + (s < 10 ? '0' : '') + s.toFixed(decimals === undefined ? 2 : decimals);
}

function setStatus(text) { $('saveStatus').textContent = text; }

function nowPos() {
  if (!ctx || !playing) return pos;
  const t = ctx.currentTime;
  if (playingMode === 'loop') {
    return loopFromSec + (((t - startedAt + loopOffset) % loopLenSec) + loopLenSec) % loopLenSec;
  }
  if (playingMode === 'preloop') {
    if (t >= switchTime) return loopFromSec + (((t - switchTime) % loopLenSec) + loopLenSec) % loopLenSec;
    return basePos + (t - startedAt);
  }
  return Math.min(META.duration, basePos + (t - startedAt));
}

function stopSources() {
  for (const src of [fullSrc, loopSrc]) {
    if (!src) continue;
    try { src.onended = null; src.stop(); } catch (e) {}
    try { src.disconnect(); } catch (e) {}
  }
  fullSrc = null; loopSrc = null;
}

async function ensureAudio() {
  if (!ctx) {
    ctx = new (window.AudioContext || window.webkitAudioContext)();
    const [m, l] = await Promise.all([
      fetch('/audio').then(r => r.arrayBuffer()).then(b => ctx.decodeAudioData(b)),
      fetchLoopBuffer()
    ]);
    masterBuf = m; loopBuf = l;
  }
  if (ctx.state === 'suspended') await ctx.resume();
}

async function fetchLoopBuffer() {
  if (!loop) return null;
  const res = await fetch('/loop.wav?v=' + META.loopVersion);
  if (!res.ok) return null;
  return ctx.decodeAudioData(await res.arrayBuffer());
}

function startFrom(fromSec) {
  if (!ctx || !masterBuf) return;
  stopSources();
  pos = Math.max(0, Math.min(META.duration, fromSec));
  const t0 = ctx.currentTime;
  startedAt = t0; switchTime = null; loopOffset = 0; basePos = pos;
  if (loop && loopBuf && loopLenSec > 0) {
    const f = loopFromSec, len = loopLenSec;
    if (pos >= f - 1e-4) {
      loopOffset = (((pos - f) % len) + len) % len;
      loopSrc = ctx.createBufferSource();
      loopSrc.buffer = loopBuf; loopSrc.loop = true; loopSrc.connect(ctx.destination);
      loopSrc.start(t0, Math.min(loopOffset, Math.max(0, loopBuf.duration - 1e-4)));
      playingMode = 'loop';
    } else {
      fullSrc = ctx.createBufferSource();
      fullSrc.buffer = masterBuf; fullSrc.connect(ctx.destination);
      fullSrc.start(t0, Math.min(pos, Math.max(0, masterBuf.duration - 1e-4)));
      const delay = Math.max(0, (loop.to / 1000) - pos);
      switchTime = t0 + delay;
      try { fullSrc.stop(switchTime); } catch (e) {}
      loopSrc = ctx.createBufferSource();
      loopSrc.buffer = loopBuf; loopSrc.loop = true; loopSrc.connect(ctx.destination);
      loopSrc.start(switchTime, 0);
      playingMode = 'preloop';
    }
  } else {
    fullSrc = ctx.createBufferSource();
    fullSrc.buffer = masterBuf; fullSrc.connect(ctx.destination);
    fullSrc.start(t0, Math.min(pos, Math.max(0, masterBuf.duration - 1e-4)));
    fullSrc.onended = () => {
      if (playingMode === 'full' && playing) {
        playing = false; pos = 0; stopSources(); updateTransport(); drawAll();
      }
    };
    playingMode = 'full';
  }
  playing = true;
  updateTransport();
  requestTick();
}

async function togglePlay() {
  try {
    if (!masterBuf) await ensureAudio();
  } catch (e) { setStatus('Could not load audio: ' + e.message); return; }
  if (playing) {
    pos = nowPos(); stopSources(); playing = false; updateTransport(); drawAll();
    return;
  }
  if (ctx.state === 'suspended') await ctx.resume();
  startFrom(pos >= META.duration - 0.001 ? 0 : pos);
}

async function seekAndPlay(tSec) {
  try {
    if (!masterBuf) await ensureAudio();
  } catch (e) { setStatus('Could not load audio: ' + e.message); return; }
  if (ctx.state === 'suspended') await ctx.resume();
  startFrom(tSec);
}

function updateTransport() {
  $('playBtn').textContent = playing ? '\u23F8' : '\u25B6';
  const t = nowPos();
  $('timeText').textContent = fmtClock(t, 2) + ' / ' + fmtClock(META.duration, 2);
  const frac = META.duration > 0 ? Math.max(0, Math.min(1, t / META.duration)) : 0;
  $('progressFill').style.width = (frac * 100) + '%';
  $('progressHead').style.left = (frac * 100) + '%';
  const loopBar = $('progressLoop');
  if (loop) {
    loopBar.style.display = 'block';
    loopBar.style.left = (loop.from / 1000 / META.duration * 100) + '%';
    loopBar.style.width = ((loop.to - loop.from) / 1000 / META.duration * 100) + '%';
  } else loopBar.style.display = 'none';
}

function updateLoopText() {
  $('loopInfo').textContent = loop
    ? 'Loop: ' + fmtClock(loop.from / 1000, 3) + ' \u2013 ' + fmtClock(loop.to / 1000, 3) + ' (' + ((loop.to - loop.from) / 1000).toFixed(3) + ' s)'
    : 'No loop selected';
}

function followPlayhead() {
  const tMs = nowPos() * 1000;
  for (const v of views) {
    const total = v.duration * 1000, span = v.view1 - v.view0;
    if (span >= total - 1) continue;
    const start = Math.max(0, Math.min(total - span, tMs - span / 2));
    if (Math.abs(start - v.view0) > 0.001) {
      v.view0 = start; v.view1 = start + span; syncViewLabel(v);
    }
  }
}

function viewKey(v, width) {
  return v.rate + ':' + v.view0.toFixed(3) + ':' + v.view1.toFixed(3) + ':' + width;
}

async function requestWave(v, key, width) {
  if (v.pending) return;
  v.pending = key;
  const view0 = v.view0, view1 = v.view1;
  const a = Math.max(0, Math.floor(view0 / 1000 * v.rate));
  const b = Math.max(a + 1, Math.ceil(view1 / 1000 * v.rate));
  try {
    const res = await fetch('/wave?i=' + v.idx + '&start=' + a + '&end=' + b + '&w=' + width);
    if (!res.ok) throw new Error('wave');
    const data = new Int16Array(await res.arrayBuffer());
    if (v.pending === key) {
      v.pending = null;
      v.wave = { key: key, view0: view0, view1: view1, data: data };
      drawView(v);
    }
  } catch (e) {
    if (v.pending === key) v.pending = null;
  }
}

function drawCachedWave(g, wave, view0, span, w, centerY, amp) {
  const count = wave.data.length >> 1;
  const waveSpan = wave.view1 - wave.view0;
  if (!count || !(waveSpan > 0)) return;
  g.beginPath();
  for (let i = 0; i < count; i++) {
    const t = wave.view0 + (i / Math.max(1, count - 1)) * waveSpan;
    const x = (t - view0) / span * w;
    if (x < -2 || x > w + 2) continue;
    const lo = wave.data[i * 2] / 32768, hi = wave.data[i * 2 + 1] / 32768;
    g.moveTo(x, centerY - hi * amp);
    g.lineTo(x, centerY - lo * amp);
  }
  g.strokeStyle = 'rgba(44,62,80,0.55)';
  g.lineWidth = 1;
  g.stroke();
}

function drawView(v) {
  const c = v.canvas, g = c.getContext('2d');
  const w = c.clientWidth, h = c.clientHeight;
  if (!w || !h) return;
  const dpr = window.devicePixelRatio || 1;
  if (c.width !== Math.round(w * dpr) || c.height !== Math.round(h * dpr)) {
    c.width = Math.round(w * dpr);
    c.height = Math.round(h * dpr);
  }
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, w, h);
  g.fillStyle = '#f8f9fa';
  g.fillRect(0, 0, w, h);

  const top = 6, axisH = 24, base = h - axisH;
  const centerY = top + (base - top) / 2;
  const amp = (base - top) * 0.44;
  const span = Math.max(1, v.view1 - v.view0);
  const xOf = ms => (ms - v.view0) / span * w;

  if (loop) {
    const x1 = Math.max(0, xOf(loop.from)), x2 = Math.min(w, xOf(loop.to));
    if (x2 > x1) {
      g.fillStyle = 'rgba(52,152,219,0.14)';
      g.fillRect(x1, top, x2 - x1, base - top);
      g.strokeStyle = '#2980b9';
      g.lineWidth = 2;
      g.setLineDash([5, 4]);
      g.beginPath();
      g.moveTo(x1, top); g.lineTo(x1, base);
      g.moveTo(x2, top); g.lineTo(x2, base);
      g.stroke();
      g.setLineDash([]);
    }
  }

  g.strokeStyle = '#cfd6dd';
  g.lineWidth = 1;
  g.beginPath();
  g.moveTo(0, centerY + 0.5);
  g.lineTo(w, centerY + 0.5);
  g.stroke();

  const width = Math.max(1, Math.round(w));
  const key = viewKey(v, width);
  if (v.wave) drawCachedWave(g, v.wave, v.view0, span, w, centerY, amp);
  if (!v.wave || v.wave.key !== key) requestWave(v, key, width);

  g.strokeStyle = '#7f8c8d';
  g.lineWidth = 1;
  g.beginPath();
  g.moveTo(0, base + 0.5);
  g.lineTo(w, base + 0.5);
  g.stroke();
  g.fillStyle = '#7f8c8d';
  g.font = '11px Segoe UI, sans-serif';
  const showDecimals = span < 5000 ? 2 : span < 60000 ? 1 : 0;
  for (let i = 0; i <= 10; i++) {
    const frac = i / 10, x = frac * w, ms = v.view0 + frac * span;
    g.beginPath();
    g.moveTo(x, base);
    g.lineTo(x, base + 5);
    g.stroke();
    g.textAlign = i === 0 ? 'left' : i === 10 ? 'right' : 'center';
    g.fillText(fmtClock(ms / 1000, showDecimals), x, h - 7);
  }

  const nowMs = nowPos() * 1000;
  if (nowMs >= v.view0 && nowMs <= v.view1) {
    const px = xOf(nowMs);
    g.strokeStyle = '#e67e22';
    g.lineWidth = 2.5;
    g.beginPath();
    g.moveTo(px, 0);
    g.lineTo(px, h);
    g.stroke();
  }

  if (v.drag) {
    const x1 = Math.max(0, Math.min(w, Math.min(v.drag.x0, v.drag.x1)));
    const x2 = Math.max(0, Math.min(w, Math.max(v.drag.x0, v.drag.x1)));
    if (x2 > x1) {
      g.fillStyle = 'rgba(52,152,219,0.22)';
      g.fillRect(x1, top, x2 - x1, base - top);
      g.strokeStyle = '#2980b9';
      g.lineWidth = 1;
      g.strokeRect(x1 + 0.5, top + 0.5, Math.max(0, x2 - x1 - 1), base - top - 1);
    }
  }
  if (loopPreview) {
    const x1 = Math.max(0, xOf(loopPreview.from), 0);
    const x2 = Math.min(w, xOf(loopPreview.to), w);
    if (x2 > x1) {
      g.fillStyle = 'rgba(52,152,219,0.18)';
      g.fillRect(x1, top, x2 - x1, base - top);
      g.strokeStyle = '#2980b9';
      g.lineWidth = 2;
      g.beginPath();
      g.moveTo(x1, top); g.lineTo(x1, base);
      g.moveTo(x2, top); g.lineTo(x2, base);
      g.stroke();
    }
  }
}

function drawAll() {
  for (const v of views) drawView(v);
}

function syncViewLabel(v) {
  if (!v.viewLabel) return;
  const span = Math.max(1e-6, v.view1 - v.view0);
  const factor = (v.duration * 1000) / span;
  v.viewLabel.textContent = fmtClock(v.view0 / 1000, 2) + ' \u2013 ' + fmtClock(v.view1 / 1000, 2) +
    '  (x' + factor.toFixed(1) + ')';
}

function attachStemView(v) {
  const c = v.canvas;
  const AXIS_H = 24;
  const mouseX = (e, r) => Math.max(0, Math.min(r.width, e.clientX - r.left));
  const inAxis = (e, r) => (e.clientY - r.top) >= r.height - AXIS_H;
  const viewTime = (x, r) => v.view0 + (x / r.width) * (v.view1 - v.view0);

  const moveLoop = (ev, x0, st) => {
    const x1 = mouseX(ev, st.rect);
    st.x1 = x1;
    st.moved = Math.abs(x1 - x0) > 3;
    if (!st.moved) return;
    const a = Math.min(viewTime(x0, st.rect), viewTime(x1, st.rect));
    const b = Math.max(viewTime(x0, st.rect), viewTime(x1, st.rect));
    loopPreview = {
      from: Math.max(0, a * 1000),
      to: Math.min(META.duration * 1000, b * 1000)
    };
    $('loopInfo').textContent = 'Selecting: ' + fmtClock(loopPreview.from / 1000, 3) +
      ' \u2013 ' + fmtClock(loopPreview.to / 1000, 3);
    drawAll();
  };
  const upLoop = st => {
    window.removeEventListener('mousemove', st.move);
    window.removeEventListener('mouseup', st.up);
    loopPreview = null;
    if (st.moved) {
      const a = Math.min(viewTime(st.x0, st.rect), viewTime(st.x1, st.rect)) * 1000;
      const b = Math.max(viewTime(st.x0, st.rect), viewTime(st.x1, st.rect)) * 1000;
      if (b - a >= MIN_ZOOM_MS) applyLoopSelection(a, b);
      else { updateLoopText(); drawAll(); }
    } else {
      seekAndPlay(viewTime(st.x0, st.rect) / 1000);
    }
  };

  c.addEventListener('mousedown', e => {
    if (e.button !== 0) return;
    e.preventDefault();
    const r = c.getBoundingClientRect();
    const x = mouseX(e, r);
    if (inAxis(e, r)) {
      const st = { rect: r, x0: x, x1: x, moved: false };
      st.move = ev => moveLoop(ev, x, st);
      st.up = () => upLoop(st);
      window.addEventListener('mousemove', st.move);
      window.addEventListener('mouseup', st.up);
      return;
    }
    v.drag = { x0: x, x1: x };
    drawView(v);
  });
  c.addEventListener('mousemove', e => {
    const r = c.getBoundingClientRect();
    c.style.cursor = inAxis(e, r) ? 'col-resize' : 'crosshair';
    if (!v.drag) return;
    v.drag.x1 = mouseX(e, r);
    drawView(v);
  });
  c.addEventListener('mouseup', e => {
    if (!v.drag) return;
    const d = v.drag;
    v.drag = null;
    const r = c.getBoundingClientRect();
    const span = v.view1 - v.view0;
    if (Math.abs(d.x1 - d.x0) > 4) {
      const a = v.view0 + Math.min(d.x0, d.x1) / r.width * span;
      const b = v.view0 + Math.max(d.x0, d.x1) / r.width * span;
      if (b - a >= MIN_ZOOM_MS) {
        v.hist.push([v.view0, v.view1]);
        v.view0 = a; v.view1 = b;
        syncViewLabel(v);
      }
    } else {
      seekAndPlay((v.view0 + d.x0 / r.width * span) / 1000);
    }
    drawView(v);
  });
  c.addEventListener('mouseleave', () => {
    c.style.cursor = 'crosshair';
    if (v.drag) { v.drag = null; drawView(v); }
  });
  c.addEventListener('contextmenu', e => {
    e.preventDefault();
    const prev = v.hist.pop();
    if (prev) { v.view0 = prev[0]; v.view1 = prev[1]; }
    else { v.view0 = 0; v.view1 = v.duration * 1000; }
    syncViewLabel(v);
    drawView(v);
  });
  v.resetBtn.addEventListener('click', () => {
    v.hist = [];
    v.view0 = 0;
    v.view1 = v.duration * 1000;
    syncViewLabel(v);
    drawView(v);
  });
}

async function applyLoopSelection(fromMs, toMs) {
  const token = ++saveToken;
  const limit = META.duration * 1000;
  fromMs = Math.max(0, Math.min(limit, fromMs));
  toMs = Math.max(0, Math.min(limit, toMs));
  loop = { from: fromMs, to: toMs };
  updateLoopText();
  updateTransport();
  drawAll();
  setStatus('Saving...');
  try {
    const res = await fetch('/loop', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(loop)
    });
    const out = await res.json();
    if (!out.ok) throw new Error(out.error || 'could not save');
    if (token !== saveToken) return;
    loop = { from: out.loop.from, to: out.loop.to };
    loopFromSec = loop.from / 1000;
    loopLenSec = (loop.to - loop.from) / 1000;
    META.loopVersion = out.version;
    setStatus('Saved loop to ' + out.path);
    if (ctx) {
      const wasPlaying = playing, current = nowPos();
      try { loopBuf = await fetchLoopBuffer(); } catch (e) { loopBuf = null; }
      if (wasPlaying) startFrom(current);
      else drawAll();
    }
  } catch (e) {
    if (token === saveToken) setStatus('Could not save loop: ' + e.message);
  }
  if (token === saveToken) { updateLoopText(); updateTransport(); drawAll(); }
}

function seekFromProgress(e) {
  const bar = $('progress');
  const r = bar.getBoundingClientRect();
  const frac = Math.max(0, Math.min(1, (e.clientX - r.left) / r.width));
  const t = frac * META.duration;
  if (playing) startFrom(t);
  else { pos = t; updateTransport(); drawAll(); }
}

function requestTick() {
  if (raf) return;
  raf = requestAnimationFrame(tick);
}

function tick(ts) {
  raf = 0;
  if (!playing) { updateTransport(); drawAll(); return; }
  if (ts - lastPaint >= 33) {
    lastPaint = ts;
    followPlayhead();
    drawAll();
  }
  updateTransport();
  raf = requestAnimationFrame(tick);
}

function el(tag, className, text) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  if (text !== undefined) node.textContent = text;
  return node;
}

async function init() {
  META = await (await fetch('/meta')).json();
  document.title = 'Stem Loop Player \u2014 ' + META.project;
  $('subtitle').textContent = 'Project: ' + META.project + '  |  Stems: ' + META.stems.length +
    '  |  Song: ' + fmtClock(META.duration, 2) + '  |  song.json: ' + META.songPath;

  if (META.loop) {
    loop = { from: META.loop.from, to: META.loop.to };
    loopFromSec = loop.from / 1000;
    loopLenSec = (loop.to - loop.from) / 1000;
    setStatus('Loaded loop from song.json');
  }
  updateLoopText();

  const rows = $('rows');
  META.stems.forEach((stem, index) => {
    const card = el('div', 'card');
    const head = el('div', 'card-head');
    head.appendChild(el('span', 'stem-name', stem.name));
    head.appendChild(el('span', 'stem-meta', fmtClock(stem.duration, 2) + ' \u00b7 ' +
      stem.rate + ' Hz \u00b7 ' + (stem.channels === 1 ? 'mono' : stem.channels + ' ch')));
    const viewLabel = el('span', 'view-range');
    head.appendChild(viewLabel);
    const resetBtn = el('button', 'btn', 'Reset Zoom');
    head.appendChild(resetBtn);
    card.appendChild(head);

    const wrap = el('div', 'canvas-container');
    const canvas = document.createElement('canvas');
    canvas.className = 'stem-canvas';
    wrap.appendChild(canvas);
    card.appendChild(wrap);
    rows.appendChild(card);

    const view = {
      idx: index, rate: stem.rate, duration: META.duration,
      canvas: canvas, resetBtn: resetBtn, viewLabel: viewLabel,
      view0: 0, view1: META.duration * 1000, hist: [], wave: null, pending: null, drag: null
    };
    views.push(view);
    attachStemView(view);
    syncViewLabel(view);
  });

  $('playBtn').addEventListener('click', togglePlay);
  $('progress').addEventListener('mousedown', e => {
    if (e.button !== 0) return;
    e.preventDefault();
    seekFromProgress(e);
    const move = ev => seekFromProgress(ev);
    const up = () => {
      window.removeEventListener('mousemove', move);
      window.removeEventListener('mouseup', up);
    };
    window.addEventListener('mousemove', move);
    window.addEventListener('mouseup', up);
  });
  window.addEventListener('resize', () => drawAll());

  ctx = new (window.AudioContext || window.webkitAudioContext)();
  try {
    masterBuf = await ctx.decodeAudioData(await (await fetch('/audio')).arrayBuffer());
    loopBuf = await fetchLoopBuffer();
  } catch (e) {
    setStatus('Could not load audio: ' + e.message);
  }

  updateTransport();
  requestAnimationFrame(() => drawAll());
}

init();
</script>
</body>
</html>
"""


def main():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    try:
        build_project(script_dir)
    except Exception as error:
        print(error)
        try:
            input('Press Enter to exit...')
        except EOFError:
            pass
        return 1

    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    url = 'http://127.0.0.1:%d/' % server.server_address[1]
    print('Stems: %s' % DATA['meta']['stemsDir'], flush=True)
    print('song.json: %s' % DATA['meta']['songPath'], flush=True)
    print('Song: %.2fs, %d stems, mixed at %d Hz' % (
        DATA['duration'], len(DATA['stems']), DATA['mix_rate']), flush=True)
    print('Open: %s' % url, flush=True)
    print('Close this window or press Ctrl+C to stop.', flush=True)
    threading.Thread(target=lambda: webbrowser.open(url), daemon=True).start()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        shutil.rmtree(os.path.dirname(DATA['master_path']), ignore_errors=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
