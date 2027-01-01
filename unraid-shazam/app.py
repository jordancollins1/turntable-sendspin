#!/usr/bin/env python3
"""Shazam, HD Cover Art, Live 256k MP3 Cast Relay & Custom Nest Hub Receiver.

Architecture:
  1. ESP32-S3 captures lossless 48 kHz / 16-bit stereo USB audio (0% encoder CPU)
     and serves http://192.168.1.53:8080/stream.wav over LAN.
  2. This Unraid sidecar (on wired Gigabit Ethernet) transcodes that WAV on-demand
     into crisp 256 kbps CBR MP3 (32 KB/s — 6x lighter than WAV!) at /stream.mp3
     so Google Cast speaker groups (`All Speakers`) have a deep jitter buffer and
     never oscillate buffering -> playing -> buffering.
  3. Handles 5-second WAV clips POSTed by the ESP32 via free ShazamIO, caches both
     160x160 baseline JPEG (for ESP32 ST7789) and 600x600 HD JPEG (for Nest Hub / Kiosk),
     and mirrors metadata to Home Assistant (`sensor.turntable_now_playing`).
  4. Serves a zero-dip Custom Google Cast Web Receiver UI at /cast (CAF v3) that
     live-updates Nest Hub song title/artist/HD art every 4s without reloading audio!
"""

from __future__ import annotations

import asyncio
import base64
from collections import deque
from concurrent.futures import ProcessPoolExecutor
from concurrent.futures.process import BrokenProcessPool
import contextlib
import hashlib
import hmac
import html
import io
import logging
import multiprocessing
import os
import random
import re
import struct
import subprocess
import time
from typing import Any
from urllib.parse import urlparse

import httpx
from fastapi import FastAPI, Request
from fastapi.responses import HTMLResponse, JSONResponse, Response, StreamingResponse
from PIL import Image, ImageDraw, ImageFont
import uvicorn

logging.basicConfig(
    level=os.getenv("LOG_LEVEL", "INFO"),
    format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
)
log = logging.getLogger("turntable-shazam")


class Settings:
    # Accepts both new (PORT/HA_URL/HA_TOKEN) and legacy Unraid container env vars (WEB_PORT/MA_URL/MA_TOKEN)
    port = int(os.getenv("PORT") or os.getenv("WEB_PORT") or "8383")
    name = os.getenv("TURNTABLE_NAME", "Turntable")
    ha_url = (os.getenv("HA_URL") or os.getenv("MA_URL") or "").rstrip("/")
    ha_token = os.getenv("HA_TOKEN") or os.getenv("MA_TOKEN") or ""
    ha_publish = os.getenv("HA_PUBLISH", "true").lower() in {"1", "true", "yes", "on"}
    ha_sensor = os.getenv("HA_SENSOR", "sensor.turntable_now_playing")
    art_size = int(os.getenv("ART_SIZE", "160"))

    # Live MP3 relay pulling lossless 48 kHz WAV from the ESP32-S3 on demand
    esp32_stream_url = os.getenv("ESP32_STREAM_URL", "http://192.168.1.53:8080/stream.wav").strip()
    esp32_status_url = os.getenv("ESP32_STATUS_URL", "").strip()
    mp3_bitrate = os.getenv("MP3_BITRATE", "256k").strip()

    # Optional Custom Cast Receiver launcher (used once user registers Cast App ID)
    cast_app_id = os.getenv("CAST_APP_ID", "").strip()
    cast_group_name = (os.getenv("CAST_GROUP_NAME") or os.getenv("CAST_DEVICE") or "All Speakers").strip()
    cast_tv_name = os.getenv("CAST_TV_NAME", "").strip()
    cast_public_url = os.getenv("CAST_PUBLIC_URL", "").rstrip("/")

    # Optional ACRCloud automatic fallback (free developer tier; great for vinyl pitch drift & deep cuts)
    acrcloud_host = os.getenv("ACRCLOUD_HOST", "").strip()
    acrcloud_access_key = os.getenv("ACRCLOUD_ACCESS_KEY", "").strip()
    acrcloud_access_secret = os.getenv("ACRCLOUD_ACCESS_SECRET", "").strip()
    recognize_clip_sec = float(os.getenv("RECOGNIZE_CLIP_SEC", "12.0"))
    shazam_country = os.getenv("SHAZAM_COUNTRY", "US").strip().upper() or "US"


settings = Settings()
app = FastAPI(title=f"{settings.name} Vinyl Helper & MP3 Cast Relay")

now_playing: dict[str, Any] = {
    "title": "",
    "artist": "",
    "album": "",
    "art_url": "",
    "art_version": 0,
    "source": "idle",
    "is_mystery": False,
}
cached_art_jpeg: bytes = b""
cached_art_hq_jpeg: bytes = b""
last_debug_wav: bytes = b""
last_mystery_idx: int = -1
recognize_lock = asyncio.Lock()
_shazam_pool: ProcessPoolExecutor | None = None

MYSTERY_TRACKS: list[tuple[str, str, str]] = [
    ("Mystery Groove #42", "The Unshazamables", "Too Obscure for Algorithms"),
    ("404: Song Not Found", "Vinyl Purists Anonymous", "Shazam Shrugged"),
    ("Definitely a Banger", "DJ Blank Label", "Trust Me Bro (LP)"),
    ("Stumped the Robot", "Certified Deep Cut", "100% Pure Analog Mystery"),
    ("Your Guess Is Good", "The Unknown Pressing", "Basement Bootleg Vol. 1"),
    ("Too Indie for Apple", "Gatekeeper's Delight", "Only 12 Copies Pressed"),
    ("Shazam Took a Break", "Analog Gremlins", "No Metadata Needed"),
    ("Who Even Is This?", "Crate Digger's Trophy", "Found in the $1 Bin"),
    ("Track ? (Side A-ish)", "The Phantom Needle", "Check the Record Sleeve"),
    ("Algorithm Defeated", "Analog Supremacy", "Robots Can't Dance"),
    ("Secret Bonus Track", "Hidden Groove Society", "Read the Liner Notes"),
    ("Certified Hipster Cut", "You Wouldn't Know Them", "Pressed on Recycled Wax"),
    ("Shazam Is Confused", "The Crackling Classics", "Dust, Pop & Glory"),
    ("Unlisted Masterpiece", "DJ Shrug", "Look at the Jacket"),
    ("Too Cool for Cloud", "Offline Forever", "Streaming Could Never"),
    ("Audio Enigma #7", "The Spinning Question", "33 RPM of Pure Mystery"),
    ("Wait, I Know This!", "Tip of My Stylus", "Give Me a Second..."),
    ("No Match, Still Fire", "The Lost Acetate", "Rare Pressings Only"),
    ("Glitch in the Groove", "Captain Vinyl", "Analog Beats AI"),
    ("Songs AI Can't Hear", "Human Ears Only", "Certified Organic Audio"),
    ("Not on Spotify", "The Vinyl Underground", "Physical Media Wins"),
    ("Mystery Jam Session", "The Uncredited Band", "Recorded Live Somewhere"),
    ("Shazam Needs Coffee", "Sleepy Algorithm", "Try Again Next Chorus"),
    ("Ghost in the Grooves", "Haunted Turntable", "Spooky Warmth Edition"),
    ("Name That Tune!", "Your Turntable", "No Lifelines Remaining"),
    ("Untitled B-Side", "The Forgotten Gems", "Flip the Sleeve Over"),
    ("Top Secret Pressing", "Classified Audio", "Clearance Level: Vinyl"),
    ("Wait... Is This Jazz?", "Genre: Probably Good", "Shazam Left the Chat"),
    ("Too Much Warmth", "Analog Overload", "Digital Brain Melted"),
    ("Outsmarted the Cloud", "Needle & Thread", "Zero Bits Harmed"),
    ("Who Put This On?", "Blame the DJ", "Mystery Crate Edition"),
    ("Groove With No Name", "The Nameless Wonders", "Just Vibe With It"),
    ("Shazam Said IDK", "Literally Nobody Knows", "Ask Your Cool Uncle"),
    ("Deepest Cut Alive", "Subterranean Wax", "Too Underground for Wi-Fi"),
    ("Buffering My Memory", "Dial-Up Shazam", "Still Thinking..."),
    ("Not Nickelback", "Probably Great Music", "Source: Just Vibes"),
    ("Uncharted Vinyl", "Here Be Dragons", "Off the Digital Map"),
    ("Plot Twist: It Slaps", "The Mystery Quartet", "No Spoilers Edition"),
    ("Shazam Is Baffled", "The Analog Outlaws", "Wanted: Track Title"),
    ("Limited Edition ???", "The White Label Club", "Hand-Numbered #001"),
    ("Ask Siri? Nevermind.", "The Unindexed", "Pure Unfiltered Wax"),
    ("Lost in the Static", "Surface Noise Symphony", "Needs a Carbon Brush"),
    ("Certified Head-Nodder", "Unknown Genius", "Banger Status: Alleged"),
    ("Mystery LP #99", "The Thrift Store Find", "Best $2 Ever Spent"),
    ("Shazam Went Outside", "Touch Grass Records", "Listen With Your Ears"),
    ("Too Raw for Servers", "Pure Cartridge Energy", "No Metadata Zone"),
    ("Guess the Band!", "Winner Gets Nothing", "Living Room Trivia"),
    ("Dusty Shelf Classic", "The Forgotten Sleeves", "Back of the Crate"),
    ("Even Google Gave Up", "The Unsearchable", "100% Mystery Press"),
    ("Spinning Good Stuff", "Your Friendly Turntable", "Read the Label Yourself!"),
]

MYSTERY_PALETTES: list[tuple[tuple[int, int, int], tuple[int, int, int], tuple[int, int, int], str]] = [
    ((22, 26, 36), (235, 178, 62), (245, 238, 220), "MYSTERY PRESSING"),
    ((28, 19, 24), (229, 98, 72), (248, 235, 222), "CERTIFIED DEEP CUT"),
    ((16, 34, 34), (78, 205, 184), (236, 247, 244), "UNIDENTIFIED WAX"),
    ((32, 24, 16), (218, 146, 54), (250, 241, 224), "SHAZAM SHRUGGED"),
    ((24, 22, 42), (176, 134, 255), (242, 238, 255), "WHITE LABEL LP"),
    ((24, 33, 22), (156, 208, 92), (240, 247, 232), "404 NOT FOUND"),
]


def render_mystery_art_variants(seed_idx: int, art_size: int = 160) -> tuple[bytes, bytes]:
    """Generate crisp retro vinyl '?' album art in 160x160 (ESP32) and 600x600 (Kiosk/Nest Hub)."""
    bg, accent, cream, banner = MYSTERY_PALETTES[seed_idx % len(MYSTERY_PALETTES)]
    size = 600
    img = Image.new("RGB", (size, size), bg)
    draw = ImageDraw.Draw(img)

    # Subtle sleeve border & vintage corner accents
    draw.rectangle([16, 16, size - 16, size - 16], outline=(accent[0] // 2, accent[1] // 2, accent[2] // 2), width=3)

    # Top retro header pill
    draw.rounded_rectangle([90, 36, size - 90, 96], radius=30, fill=accent)
    try:
        font_hdr = ImageFont.load_default(size=28)
        font_q = ImageFont.load_default(size=140)
        font_sub = ImageFont.load_default(size=24)
    except TypeError:
        font_hdr = ImageFont.load_default()
        font_q = font_hdr
        font_sub = font_hdr

    bbox = draw.textbbox((0, 0), banner, font=font_hdr)
    tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
    draw.text(((size - tw) // 2, 66 - th // 2 - 2), banner, fill=bg, font=font_hdr)

    # Big black vinyl disc in center
    cx, cy = size // 2, 325
    r_disc = 198
    draw.ellipse([cx - r_disc, cy - r_disc, cx + r_disc, cy + r_disc], fill=(14, 15, 18), outline=(55, 58, 66), width=4)

    # Concentric vinyl grooves
    for gr in range(182, 92, -11):
        shade = 34 if (gr // 11) % 2 == 0 else 24
        draw.ellipse([cx - gr, cy - gr, cx + gr, cy + gr], outline=(shade, shade + 2, shade + 6), width=2)

    # Glossy vinyl highlight arcs
    draw.arc([cx - 175, cy - 175, cx + 175, cy + 175], start=210, end=255, fill=(78, 82, 92), width=6)
    draw.arc([cx - 175, cy - 175, cx + 175, cy + 175], start=30, end=75, fill=(78, 82, 92), width=6)

    # Colorful center record label
    r_lbl = 86
    draw.ellipse([cx - r_lbl, cy - r_lbl, cx + r_lbl, cy + r_lbl], fill=accent, outline=cream, width=4)
    draw.ellipse([cx - 72, cy - 72, cx + 72, cy + 72], outline=bg, width=2)

    # Giant bold '?' right on the label + tiny spindle dot
    qb = draw.textbbox((0, 0), "?", font=font_q)
    qw, qh = qb[2] - qb[0], qb[3] - qb[1]
    draw.text((cx - qw // 2 - qb[0], cy - qh // 2 - qb[1] - 4), "?", fill=bg, font=font_q)

    # Retro angled price/mystery sticker in bottom-right corner
    draw.ellipse([442, 430, 562, 550], fill=cream, outline=bg, width=4)
    sb = draw.textbbox((0, 0), "IDK LP", font=font_sub)
    sw, sh = sb[2] - sb[0], sb[3] - sb[1]
    draw.text((502 - sw // 2 - sb[0], 490 - sh // 2 - sb[1]), "IDK LP", fill=bg, font=font_sub)

    # Bottom caption
    foot = "33 1/3 RPM  *  SIDE ?"
    fb = draw.textbbox((0, 0), foot, font=font_sub)
    fw = fb[2] - fb[0]
    draw.text(((size - fw) // 2, 542), foot, fill=cream, font=font_sub)

    out_hq = io.BytesIO()
    img.save(out_hq, format="JPEG", quality=88, progressive=False, optimize=True)

    img_small = img.resize((art_size, art_size), Image.Resampling.LANCZOS)
    out_small = io.BytesIO()
    img_small.save(out_small, format="JPEG", quality=84, progressive=False, optimize=True)

    return out_small.getvalue(), out_hq.getvalue()


def _get_shazam_pool() -> ProcessPoolExecutor:
    """Lazy-created isolated worker process so Shazam FFT + PIL never block the MP3 event loop or GIL."""
    global _shazam_pool
    if _shazam_pool is None:
        ctx = multiprocessing.get_context("spawn")
        _shazam_pool = ProcessPoolExecutor(max_workers=1, mp_context=ctx)
    return _shazam_pool


# =============================================================================
# On-Demand Shared LAME 256 kbps CBR MP3 Relay (ESP32 WAV -> 32 KB/s Cast MP3)
# =============================================================================
class Mp3RelayHub:
    """Single shared ffmpeg transcoder fanning out to any number of Cast/browser clients."""

    FRAME_BYTES = 768       # Exact 256 kbps @ 48 kHz MPEG-1 Layer III frame size (24 ms)
    PREROLL_CHUNKS = 24     # ~1.5s instant pre-roll burst (24 * 2048 B = 48 KB)
    IDLE_STOP_SEC = 8.0

    def __init__(self) -> None:
        self._clients: set[asyncio.Queue[bytes]] = set()
        self._history: deque[bytes] = deque(maxlen=220)  # ~15.8s rolling MP3 history (instant pre-roll & 12s live Shazam)
        self._running: bool = False
        self._proc: asyncio.subprocess.Process | None = None
        self._pump_task: asyncio.Task[None] | None = None
        self._stop_timer: asyncio.Task[None] | None = None
        self._lock = asyncio.Lock()

    @property
    def listener_count(self) -> int:
        return len(self._clients)

    def snapshot_mp3(self, seconds: float = 9.0) -> bytes:
        """Grab up to `seconds` of recent self-contained MP3 frames from RAM (zero ESP32 Wi-Fi upload)."""
        if not self._running or not self._history:
            return b""
        # Each chunk is 3 * 768 B = 2304 B = 72 ms @ 256 kbps / 48 kHz
        needed = max(62, int(seconds / 0.072))
        if len(self._history) < 62:  # Need at least ~4.5s buffered before recognizing
            return b""
        chunks = list(self._history)[-needed:]
        return b"".join(chunks)

    async def subscribe(self) -> asyncio.Queue[bytes]:
        q: asyncio.Queue[bytes] = asyncio.Queue(maxsize=96)
        async with self._lock:
            if self._stop_timer and not self._stop_timer.done():
                self._stop_timer.cancel()
                self._stop_timer = None
            # Seed with frame-aligned recent pre-roll starting on a clean MP3 sync word (0xFF 0xFB)
            hist = list(self._history)[-self.PREROLL_CHUNKS :]
            if hist:
                joined = b"".join(hist)
                sync = joined.find(b"\xff\xfb")
                if sync > 0:
                    joined = joined[sync:]
                for i in range(0, len(joined), 2304):
                    with contextlib.suppress(asyncio.QueueFull):
                        q.put_nowait(joined[i : i + 2304])
            self._clients.add(q)
            self._running = True
            if self._pump_task is None or self._pump_task.done():
                self._pump_task = asyncio.create_task(self._run_ffmpeg())
            log.info("MP3 relay listener connected (active=%d)", len(self._clients))
        return q

    async def unsubscribe(self, q: asyncio.Queue[bytes]) -> None:
        async with self._lock:
            self._clients.discard(q)
            log.info("MP3 relay listener disconnected (active=%d)", len(self._clients))
            if not self._clients and (self._stop_timer is None or self._stop_timer.done()):
                self._stop_timer = asyncio.create_task(self._delayed_stop())

    async def _delayed_stop(self) -> None:
        try:
            await asyncio.sleep(self.IDLE_STOP_SEC)
        except asyncio.CancelledError:
            return
        async with self._lock:
            if self._clients:
                return
            self._running = False
            await self._kill_ffmpeg()
            self._history.clear()

    async def _kill_ffmpeg(self) -> None:
        proc = self._proc
        self._proc = None
        if proc and proc.returncode is None:
            log.info("Stopping idle ffmpeg MP3 transcoder")
            with contextlib.suppress(ProcessLookupError):
                proc.terminate()
            try:
                await asyncio.wait_for(proc.wait(), timeout=2.0)
            except asyncio.TimeoutError:
                with contextlib.suppress(ProcessLookupError):
                    proc.kill()

    async def _drain_stderr(self, stream: asyncio.StreamReader) -> None:
        try:
            while True:
                line = await stream.readline()
                if not line:
                    break
                text = line.decode("utf-8", errors="replace").strip()
                if text:
                    log.warning("ffmpeg: %s", text[:300])
        except asyncio.CancelledError:
            pass

    async def _run_ffmpeg(self) -> None:
        cmd = [
            "ffmpeg",
            "-hide_banner",
            "-loglevel", "warning",
            "-probesize", "32768",
            "-analyzeduration", "500000",
            "-f", "wav",
            "-c:a", "pcm_s16le",
            "-fflags", "+nobuffer",
            "-flags", "low_delay",
            "-rw_timeout", "5000000",
            "-reconnect", "1",
            "-reconnect_streamed", "1",
            "-reconnect_delay_max", "2",
            "-i", settings.esp32_stream_url,
            "-vn",
            "-c:a", "libmp3lame",
            "-b:a", settings.mp3_bitrate,
            "-ar", "48000",
            "-ac", "2",
            "-write_xing", "0",
            "-id3v2_version", "0",
            "-flush_packets", "1",
            "-f", "mp3",
            "pipe:1",
        ]
        while self._running:
            log.info("Starting ffmpeg MP3 relay: %s -> %s CBR MP3", settings.esp32_stream_url, settings.mp3_bitrate)
            stderr_task: asyncio.Task[None] | None = None
            t_start = time.monotonic()
            t_stat = t_start
            stat_bytes = 0
            first_logged = False
            try:
                proc = await asyncio.create_subprocess_exec(
                    *cmd,
                    stdout=asyncio.subprocess.PIPE,
                    stderr=asyncio.subprocess.PIPE,
                )
                self._proc = proc
                assert proc.stdout is not None
                if proc.stderr is not None:
                    stderr_task = asyncio.create_task(self._drain_stderr(proc.stderr))
                # Read exact multiples of 768 B (3 frames = 2304 B = 72 ms) with a 5s stall watchdog
                chunk_size = self.FRAME_BYTES * 3
                buf = bytearray()
                while self._running:
                    try:
                        data = await asyncio.wait_for(proc.stdout.read(chunk_size), timeout=5.0)
                    except asyncio.TimeoutError:
                        log.warning("ffmpeg MP3 relay stalled >5s (ESP32 reboot/socket drop?); restarting ffmpeg")
                        break
                    if not data:
                        break
                    buf.extend(data)
                    while len(buf) >= chunk_size:
                        out = bytes(buf[:chunk_size])
                        del buf[:chunk_size]
                        stat_bytes += len(out)
                        now_m = time.monotonic()
                        if not first_logged:
                            first_logged = True
                            log.info("MP3 relay first audio chunk ready in %.2fs", now_m - t_start)
                        elif now_m - t_stat >= 10.0:
                            kbps = stat_bytes / (1024.0 * (now_m - t_stat))
                            log.info(
                                "MP3 relay stats (10s): rate=%.1f KB/s, hist=%.1fs, clients=%d",
                                kbps,
                                len(self._history) * 0.072,
                                len(self._clients),
                            )
                            t_stat = now_m
                            stat_bytes = 0
                        self._history.append(out)
                        for q in list(self._clients):
                            if q.full():
                                with contextlib.suppress(asyncio.QueueEmpty):
                                    q.get_nowait()
                            with contextlib.suppress(asyncio.QueueFull):
                                q.put_nowait(out)
            except asyncio.CancelledError:
                break
            except Exception as exc:
                log.warning("ffmpeg MP3 relay error: %s", exc)
            finally:
                await self._kill_ffmpeg()
                if stderr_task and not stderr_task.done():
                    stderr_task.cancel()
                    with contextlib.suppress(asyncio.CancelledError):
                        await stderr_task

            if self._running:
                await asyncio.sleep(1.0)


mp3_hub = Mp3RelayHub()


def small_art_url(url: str, size: int = 170) -> str:
    if not url:
        return ""
    return re.sub(r"/\d+x\d+[a-z]{0,2}\.(?:jpg|png)(?=$|\?)", f"/{size}x{size}bb.jpg", url)


def _to_plain_dict(obj: Any) -> dict[str, Any]:
    if isinstance(obj, dict):
        return obj
    if hasattr(obj, "model_dump"):
        return obj.model_dump()
    return {}


def parse_shazam(result: Any) -> dict[str, str] | None:
    data = _to_plain_dict(result)
    track = data.get("track")
    if track is not None and not isinstance(track, dict):
        track = _to_plain_dict(track)
    if not track:
        return None
    album = ""
    for section in track.get("sections", []) or []:
        sec = section if isinstance(section, dict) else _to_plain_dict(section)
        for item in sec.get("metadata", []) or []:
            it = item if isinstance(item, dict) else _to_plain_dict(item)
            if it.get("title") == "Album":
                album = str(it.get("text", ""))
    images = track.get("images") or {}
    if not isinstance(images, dict):
        images = _to_plain_dict(images)
    art = str(track.get("photo_url") or images.get("coverarthq") or images.get("coverart") or "")
    title = str(track.get("title") or "").strip()
    artist = str(track.get("subtitle") or track.get("artist") or "").strip()
    if not title:
        return None
    return {
        "title": title,
        "artist": artist,
        "album": album.strip(),
        "art_url": art.strip(),
    }


async def fetch_art_variants(url: str, art_size: int = 160) -> tuple[bytes, bytes]:
    """Download cover art and generate both 160x160 (ESP32) and 800x800 (TV/Nest Hub/Kiosk) baseline JPEGs."""
    if not url:
        return b"", b""
    target_url = small_art_url(url, size=800)
    try:
        async with httpx.AsyncClient(timeout=8, follow_redirects=True) as client:
            resp = await client.get(target_url)
            resp.raise_for_status()
            raw = resp.content
        src = Image.open(io.BytesIO(raw)).convert("RGB")

        img_small = src.resize((art_size, art_size), Image.Resampling.LANCZOS)
        out_small = io.BytesIO()
        img_small.save(out_small, format="JPEG", quality=82, progressive=False, optimize=True)

        img_hq = src.resize((800, 800), Image.Resampling.LANCZOS)
        out_hq = io.BytesIO()
        img_hq.save(out_hq, format="JPEG", quality=90, progressive=False, optimize=True)

        return out_small.getvalue(), out_hq.getvalue()
    except Exception as exc:
        log.warning("Failed to fetch/resize cover art (%s): %s", target_url, exc)
        return b"", b""


def _wrap_pcm16_wav(pcm: bytes, sample_rate: int = 16000) -> bytes:
    """Wrap raw 16-bit mono PCM in a pristine 44-byte RIFF/WAVE header with exact sizes."""
    # Ensure whole 16-bit samples
    if len(pcm) & 1:
        pcm = pcm[:-1]
    data_sz = len(pcm)
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        36 + data_sz,
        b"WAVE",
        b"fmt ",
        16,
        1,
        1,
        sample_rate,
        sample_rate * 2,
        2,
        16,
        b"data",
        data_sz,
    )
    return hdr + pcm


def _decode_to_clean_pcm16(audio_bytes: bytes, left_only: bool = False) -> bytes:
    """Transcode live MP3/WAV into raw 16 kHz / 16-bit mono PCM with 65 Hz high-pass (strips vinyl rumble)."""
    is_wav = audio_bytes[:4] == b"RIFF"
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error"]
    if not is_wav:
        cmd += ["-f", "mp3"]
    af = "pan=mono|c0=c0,highpass=f=65" if left_only else "highpass=f=65"
    cmd += [
        "-i", "pipe:0",
        "-af", af,
        "-ac", "1",
        "-ar", "16000",
        "-f", "s16le",
        "pipe:1",
    ]
    try:
        proc = subprocess.run(cmd, input=audio_bytes, capture_output=True, timeout=6, check=False)
        if proc.returncode == 0 and len(proc.stdout) >= 16000:
            return proc.stdout
        if proc.stderr:
            log.warning("ffmpeg clean decode stderr: %s", proc.stderr.decode("utf-8", errors="replace").strip()[:300])
    except Exception as exc:
        log.warning("ffmpeg clean decode error: %s", exc)
    return b""


def _pcm16_stats(pcm: bytes) -> tuple[float, float, float]:
    """Return (duration_sec, rms_dbfs, peak_dbfs) for 16 kHz / 16-bit mono PCM."""
    import array
    import math
    n = len(pcm) // 2
    if n == 0:
        return 0.0, -96.0, -96.0
    arr = array.array("h")
    arr.frombytes(pcm[: n * 2])
    sum_sq = 0.0
    peak = 0
    for v in arr:
        sum_sq += v * v
        av = -v if v < 0 else v
        if av > peak:
            peak = av
    rms = math.sqrt(sum_sq / n) / 32768.0
    pk = peak / 32768.0
    rms_db = 20.0 * math.log10(rms) if rms > 1e-6 else -96.0
    pk_db = 20.0 * math.log10(pk) if pk > 1e-6 else -96.0
    return n / 16000.0, rms_db, pk_db


def _summarize_shazam_resp(res: Any) -> str:
    data = _to_plain_dict(res)
    if not data:
        return f"type={type(res).__name__}"
    matches = data.get("matches")
    m_len = len(matches) if isinstance(matches, list) else 0
    retry = data.get("retryms")
    has_track = bool(data.get("track"))
    return f"keys={list(data.keys())} matches={m_len} track={has_track} retryms={retry}"


async def _lookup_itunes_art(artist: str, title: str) -> str:
    """Fetch 600x600 cover art from the free iTunes Search API when ACRCloud identifies a track."""
    q = f"{artist} {title}".strip()
    if not q:
        return ""
    try:
        async with httpx.AsyncClient(timeout=5) as client:
            resp = await client.get(
                "https://itunes.apple.com/search",
                params={"term": q, "entity": "song", "limit": 1},
            )
            resp.raise_for_status()
            items = resp.json().get("results") or []
            if items:
                art = str(items[0].get("artworkUrl100") or "")
                return small_art_url(art, size=600) if art else ""
    except Exception:
        pass
    return ""


async def _recognize_acrcloud(audio_bytes: bytes, acr_cfg: dict[str, str]) -> dict[str, str] | None:
    """Optional ACRCloud REST v1 fallback (highly tolerant of vinyl speed/pitch drift and crackle)."""
    host = acr_cfg.get("host", "")
    key = acr_cfg.get("key", "")
    secret = acr_cfg.get("secret", "")
    if not (host and key and secret):
        return None
    ts = str(int(time.time()))
    sig_str = f"POST\n/v1/identify\n{key}\naudio\n1\n{ts}"
    sig = base64.b64encode(hmac.new(secret.encode("utf-8"), sig_str.encode("utf-8"), hashlib.sha1).digest()).decode("ascii")
    url = host if host.startswith("http") else f"https://{host}/v1/identify"
    if not url.endswith("/v1/identify"):
        url = url.rstrip("/") + "/v1/identify"
    try:
        async with httpx.AsyncClient(timeout=12) as client:
            resp = await client.post(
                url,
                data={
                    "access_key": key,
                    "sample_bytes": str(len(audio_bytes)),
                    "timestamp": ts,
                    "signature": sig,
                    "data_type": "audio",
                    "signature_version": "1",
                },
                files={"sample": ("clip.wav", audio_bytes, "audio/wav")},
            )
            resp.raise_for_status()
            data = resp.json()
        music = ((data.get("metadata") or {}).get("music") or [])
        if not music:
            return None
        top = music[0]
        title = str(top.get("title") or "").strip()
        artists = top.get("artists") or []
        artist = ", ".join(str(a.get("name", "")).strip() for a in artists if a.get("name")).strip()
        album = str((top.get("album") or {}).get("name") or "").strip()
        if not title:
            return None
        art_url = await _lookup_itunes_art(artist, title)
        return {"title": title, "artist": artist, "album": album, "art_url": art_url}
    except Exception as exc:
        log.warning("ACRCloud fallback error: %s", exc)
        return None


async def _try_shazam(wav_bytes: bytes, country: str = "US", timeout_s: float = 15.0) -> tuple[dict[str, str] | None, str]:
    from shazamio import Shazam
    shazam = Shazam(language="en-US", endpoint_country=country)
    try:
        if hasattr(shazam, "__aenter__"):
            async with shazam as client:
                recognize = getattr(client, "recognize", None) or client.recognize_song
                result = await asyncio.wait_for(recognize(wav_bytes), timeout=timeout_s)
        else:
            recognize = getattr(shazam, "recognize", None) or shazam.recognize_song
            result = await asyncio.wait_for(recognize(wav_bytes), timeout=timeout_s)
        match = parse_shazam(result)
        if match and not match["art_url"]:
            match["art_url"] = await _lookup_itunes_art(match["artist"], match["title"])
        return match, _summarize_shazam_resp(result)
    except Exception as exc:
        return None, f"err:{exc}"


async def _recognize_worker_async(
    audio_bytes: bytes,
    art_size: int,
    prev_art_url: str,
    acr_cfg: dict[str, str],
    shazam_country: str = "US",
) -> dict[str, Any]:
    # Decode to clean 65 Hz high-pass 16 kHz mono PCM and build a pristine 44-byte WAV header
    pcm = _decode_to_clean_pcm16(audio_bytes, left_only=False)
    clean_wav = _wrap_pcm16_wav(pcm, 16000) if pcm else audio_bytes
    dur_s, rms_db, pk_db = _pcm16_stats(pcm)
    diag: dict[str, Any] = {
        "in_bytes": len(audio_bytes),
        "dur_s": round(dur_s, 2),
        "rms_db": round(rms_db, 1),
        "peak_db": round(pk_db, 1),
    }
    source = "Shazam"
    match: dict[str, str] | None = None

    # Pass 1: Full clip (~11.5s) at nominal speed with configured North American region (not shazamio's default GB!)
    match, diag["pass1"] = await _try_shazam(clean_wav, country=shazam_country, timeout_s=20.0)

    # Pass 2 (parallel rescue on miss, ~0.4s total):
    #   - Alternate region (CA if US, else US) on tail window
    #   - -1.8% speed compensation (turntable running slightly fast)
    #   - +1.8% speed compensation (turntable running slightly slow)
    if not match and pcm:
        alt_country = "CA" if shazam_country != "CA" else "US"
        tail_pcm = pcm[-int(8.0 * 32000) :] if len(pcm) > int(8.5 * 32000) else pcm
        candidates = [
            (f"alt_{alt_country}", _wrap_pcm16_wav(tail_pcm, 16000), alt_country),
            ("pitch_-1.8%", _wrap_pcm16_wav(pcm, 15712), shazam_country),
            ("pitch_+1.8%", _wrap_pcm16_wav(pcm, 16288), shazam_country),
        ]
        results = await asyncio.gather(*(_try_shazam(w, country=c, timeout_s=15.0) for _, w, c in candidates))
        for (label, _, _), (m, summary) in zip(candidates, results):
            diag[label] = summary
            if m and not match:
                match = m
                diag["won"] = label

    # Pass 3: Optional ACRCloud fallback (configured via ACRCLOUD_HOST/ACCESS_KEY/ACCESS_SECRET)
    if not match and acr_cfg.get("host"):
        match = await _recognize_acrcloud(clean_wav, acr_cfg)
        if match:
            source = "ACRCloud"

    if not match:
        return {"ok": False, "error": "No matching song found", "diag": diag, "debug_wav": clean_wav}

    small_jpg = b""
    hq_jpg = b""
    if match["art_url"] and match["art_url"] != prev_art_url:
        small_jpg, hq_jpg = await fetch_art_variants(match["art_url"], art_size=art_size)
    return {
        "ok": True,
        "match": match,
        "source": source,
        "small_jpg": small_jpg,
        "hq_jpg": hq_jpg,
        "diag": diag,
        "debug_wav": clean_wav,
    }


def _recognize_worker_sync(
    audio_bytes: bytes,
    art_size: int,
    prev_art_url: str,
    acr_cfg: dict[str, str],
    shazam_country: str = "US",
) -> dict[str, Any]:
    """Runs in a dedicated OS worker process so Shazam FFT & PIL never pause the MP3 Cast relay."""
    return asyncio.run(_recognize_worker_async(audio_bytes, art_size, prev_art_url, acr_cfg, shazam_country))


async def publish_to_ha() -> None:
    if not (settings.ha_publish and settings.ha_url and settings.ha_token):
        return
    payload: dict[str, Any] = {
        "state": (now_playing["title"] or "idle")[:255],
        "attributes": {
            "friendly_name": f"{settings.name} Now Playing",
            "icon": "mdi:record-player",
            "title": now_playing["title"],
            "artist": now_playing["artist"],
            "album": now_playing["album"],
            "source": now_playing["source"],
        },
    }
    if now_playing["art_url"]:
        payload["attributes"]["entity_picture"] = now_playing["art_url"]
        payload["attributes"]["art_small"] = small_art_url(now_playing["art_url"], size=170)
    try:
        async with httpx.AsyncClient(timeout=4) as client:
            resp = await client.post(
                f"{settings.ha_url}/api/states/{settings.ha_sensor}",
                headers={"Authorization": f"Bearer {settings.ha_token}"},
                json=payload,
            )
            resp.raise_for_status()
    except Exception as exc:
        log.warning("Could not publish %s to Home Assistant: %s", settings.ha_sensor, exc)


def cors_headers(extra: dict[str, str] | None = None) -> dict[str, str]:
    hdrs = {
        "Access-Control-Allow-Origin": "*",
        "Access-Control-Allow-Methods": "GET, HEAD, OPTIONS, POST, DELETE",
        "Access-Control-Allow-Headers": "*",
    }
    if extra:
        hdrs.update(extra)
    return hdrs


@app.options("/{full_path:path}")
async def handle_options(full_path: str) -> Response:
    return Response(status_code=204, headers=cors_headers({"Access-Control-Max-Age": "86400"}))


@app.get("/favicon.ico")
async def favicon() -> Response:
    return Response(status_code=204)


@app.get("/health")
@app.get("/api/status")
async def health() -> JSONResponse:
    return JSONResponse(
        {
            "ok": True,
            "now_playing": {**now_playing, "has_art": bool(cached_art_jpeg)},
            "mp3_listeners": mp3_hub.listener_count,
            "esp32_stream_url": settings.esp32_stream_url,
            "mp3_bitrate": settings.mp3_bitrate,
            "acrcloud_enabled": bool(
                settings.acrcloud_host and settings.acrcloud_access_key and settings.acrcloud_access_secret
            ),
            "cast": {
                "configured": bool(settings.cast_app_id and settings.cast_public_url),
                "app_id": settings.cast_app_id,
                "group_name": settings.cast_group_name,
                "tv_name": settings.cast_tv_name,
                "public_url": settings.cast_public_url,
            },
        },
        headers=cors_headers({"Cache-Control": "no-store"}),
    )


@app.head("/stream.mp3")
async def stream_mp3_head() -> Response:
    return Response(
        status_code=200,
        media_type="audio/mpeg",
        headers=cors_headers(
            {
                "Accept-Ranges": "none",
                "Cache-Control": "no-cache, no-store, must-revalidate",
                "Pragma": "no-cache",
                "icy-name": settings.name,
                "icy-br": settings.mp3_bitrate.rstrip("kK"),
            }
        ),
    )


@app.get("/stream.mp3")
async def stream_mp3(request: Request) -> StreamingResponse:
    q = await mp3_hub.subscribe()

    async def audio_gen():
        try:
            while True:
                if await request.is_disconnected():
                    break
                try:
                    chunk = await asyncio.wait_for(q.get(), timeout=5.0)
                    yield chunk
                except asyncio.TimeoutError:
                    continue
        finally:
            await mp3_hub.unsubscribe(q)

    return StreamingResponse(
        audio_gen(),
        media_type="audio/mpeg",
        headers=cors_headers(
            {
                "Accept-Ranges": "none",
                "Cache-Control": "no-cache, no-store, must-revalidate",
                "Pragma": "no-cache",
                "X-Accel-Buffering": "no",
                "icy-name": settings.name,
                "icy-br": settings.mp3_bitrate.rstrip("kK"),
            }
        ),
    )


async def _run_shazam_bytes(audio_bytes: bytes, manual: bool = False, base_url: str = "") -> JSONResponse:
    global cached_art_jpeg, cached_art_hq_jpeg, last_debug_wav, last_mystery_idx, _shazam_pool
    acr_cfg = {
        "host": settings.acrcloud_host,
        "key": settings.acrcloud_access_key,
        "secret": settings.acrcloud_access_secret,
    }
    async with recognize_lock:
        try:
            loop = asyncio.get_running_loop()
            try:
                res = await loop.run_in_executor(
                    _get_shazam_pool(),
                    _recognize_worker_sync,
                    audio_bytes,
                    settings.art_size,
                    now_playing["art_url"],
                    acr_cfg,
                    settings.shazam_country,
                )
            except BrokenProcessPool:
                _shazam_pool = None
                res = await loop.run_in_executor(
                    _get_shazam_pool(),
                    _recognize_worker_sync,
                    audio_bytes,
                    settings.art_size,
                    now_playing["art_url"],
                    acr_cfg,
                    settings.shazam_country,
                )

            if res.get("debug_wav"):
                last_debug_wav = res["debug_wav"]

            diag = res.get("diag") or {}
            if not res.get("ok"):
                log.info("No match (%s) diag=%s", res.get("error", "none"), diag)
                # Never overwrite an already-identified real song on a mid-song miss!
                has_real_song = bool(now_playing["title"]) and not now_playing.get("is_mystery", False)
                if has_real_song:
                    return JSONResponse(
                        {"ok": False, "error": res.get("error", "No matching song found"), "diag": diag},
                        headers=cors_headers(),
                    )

                # Show a funny mystery vinyl track + custom retro '?' cover art!
                # Keep the same joke across automatic retries; roll a fresh one on first miss or manual button press.
                if not now_playing["title"] or manual:
                    choices = [i for i in range(len(MYSTERY_TRACKS)) if i != last_mystery_idx]
                    idx = random.choice(choices)
                    last_mystery_idx = idx
                    title, artist, album = MYSTERY_TRACKS[idx]
                    small_jpg, hq_jpg = await asyncio.to_thread(render_mystery_art_variants, idx, settings.art_size)
                    cached_art_jpeg = small_jpg
                    cached_art_hq_jpeg = hq_jpg
                    now_playing["art_version"] += 1
                    art_rel = f"/api/art/hq.jpg?v={now_playing['art_version']}"
                    now_playing.update(
                        {
                            "title": title,
                            "artist": artist,
                            "album": album,
                            "art_url": f"{base_url}{art_rel}" if base_url else art_rel,
                            "source": "Mystery Vinyl",
                            "is_mystery": True,
                        }
                    )
                    log.info("Assigned mystery track #%d: %s - %s", idx + 1, artist, title)
                    await publish_to_ha()

                art_path = f"/api/art/current.jpg?v={now_playing['art_version']}" if cached_art_jpeg else ""
                return JSONResponse(
                    {
                        "ok": True,
                        "matched": False,
                        "is_mystery": True,
                        "title": now_playing["title"],
                        "artist": now_playing["artist"],
                        "album": now_playing["album"],
                        "source": now_playing["source"],
                        "art_path": art_path,
                        "art_version": now_playing["art_version"],
                        "diag": diag,
                    },
                    headers=cors_headers(),
                )

            match = res["match"]
            source = str(res.get("source") or "Shazam")
            small_jpg: bytes = res.get("small_jpg", b"")
            hq_jpg: bytes = res.get("hq_jpg", b"")
            if small_jpg:
                cached_art_jpeg = small_jpg
                cached_art_hq_jpeg = hq_jpg or small_jpg
                now_playing["art_version"] += 1

            now_playing.update({**match, "source": source, "is_mystery": False})
            log.info("Recognized (%s): %s - %s (%s) diag=%s", source, match["artist"], match["title"], match["album"], diag)
            await publish_to_ha()

            art_path = f"/api/art/current.jpg?v={now_playing['art_version']}" if cached_art_jpeg else ""
            return JSONResponse(
                {
                    "ok": True,
                    "matched": True,
                    "is_mystery": False,
                    "title": now_playing["title"],
                    "artist": now_playing["artist"],
                    "album": now_playing["album"],
                    "source": source,
                    "art_path": art_path,
                    "art_version": now_playing["art_version"],
                },
                headers=cors_headers(),
            )
        except Exception as exc:
            log.exception("Recognition failed")
            return JSONResponse({"ok": False, "error": str(exc)}, status_code=502, headers=cors_headers())


@app.get("/api/debug-clip.wav")
async def debug_clip_wav() -> Response:
    """Download/play the exact WAV clip last sent to Shazam for audio inspection."""
    if not last_debug_wav:
        return Response(status_code=404, headers=cors_headers())
    return Response(content=last_debug_wav, media_type="audio/wav", headers=cors_headers({"Cache-Control": "no-store"}))


@app.post("/api/recognize-clip")
async def recognize_clip(request: Request, manual: bool = False) -> JSONResponse:
    base_url = str(request.base_url).rstrip("/")
    wav_bytes = await request.body()
    if len(wav_bytes) < 32000:
        # Allow 0-byte trigger to fingerprint directly from the live MP3 relay buffer!
        live = mp3_hub.snapshot_mp3(settings.recognize_clip_sec)
        if len(live) >= 32000:
            return await _run_shazam_bytes(live, manual=manual, base_url=base_url)
        return JSONResponse({"ok": False, "error": "Clip too short"}, status_code=400, headers=cors_headers())
    return await _run_shazam_bytes(wav_bytes, manual=manual, base_url=base_url)


@app.post("/api/recognize-live")
async def recognize_live(request: Request, manual: bool = False) -> JSONResponse:
    """Fingerprint up to 12s directly from Unraid's live MP3 relay (zero ESP32 Wi-Fi upload!)."""
    base_url = str(request.base_url).rstrip("/")
    live = mp3_hub.snapshot_mp3(settings.recognize_clip_sec)
    if len(live) < 32000:
        return JSONResponse({"ok": False, "error": "Live stream buffer not ready yet"}, status_code=409, headers=cors_headers())
    return await _run_shazam_bytes(live, manual=manual, base_url=base_url)


@app.get("/api/art/current.jpg")
@app.get("/api/art")
async def current_art() -> Response:
    if not cached_art_jpeg:
        return Response(status_code=404, headers=cors_headers())
    return Response(content=cached_art_jpeg, media_type="image/jpeg", headers=cors_headers({"Cache-Control": "no-cache"}))


@app.get("/api/art/hq.jpg")
async def current_art_hq() -> Response:
    data = cached_art_hq_jpeg or cached_art_jpeg
    if not data:
        return Response(status_code=404, headers=cors_headers())
    return Response(content=data, media_type="image/jpeg", headers=cors_headers({"Cache-Control": "no-cache"}))


@app.post("/api/metadata")
async def set_manual_metadata(payload: dict[str, Any]) -> JSONResponse:
    global cached_art_jpeg, cached_art_hq_jpeg
    now_playing.update(
        {
            "title": str(payload.get("title", "")).strip(),
            "artist": str(payload.get("artist", "")).strip(),
            "album": str(payload.get("album", "")).strip(),
            "art_url": "",
            "source": "manual",
            "is_mystery": False,
        }
    )
    cached_art_jpeg = b""
    cached_art_hq_jpeg = b""
    await publish_to_ha()
    return JSONResponse({"ok": True, "now_playing": now_playing})


@app.delete("/api/metadata")
async def clear_metadata() -> JSONResponse:
    global cached_art_jpeg, cached_art_hq_jpeg
    now_playing.update({"title": "", "artist": "", "album": "", "art_url": "", "source": "idle", "is_mystery": False})
    cached_art_jpeg = b""
    cached_art_hq_jpeg = b""
    await publish_to_ha()
    return JSONResponse({"ok": True, "now_playing": now_playing})


# =============================================================================
# Optional Custom Cast Launcher (/api/cast/start, /stop & silent TV visualizer)
# =============================================================================
BACKDROP_APP_IDS = {"", "E8C28D3C", "00000000"}  # Idle / Google TV Ambient screensaver


def _cast_launch_sync(
    action: str,
    group_name: str,
    *,
    visual_only: bool = False,
    only_if_idle: bool = False,
    only_if_our_app: bool = False,
) -> dict[str, Any]:
    import pychromecast
    from pychromecast.controllers.media import BaseMediaPlayer

    if action == "start" and (not settings.cast_app_id or not settings.cast_public_url):
        return {
            "ok": False,
            "status_code": 400,
            "error": "Set CAST_APP_ID and CAST_PUBLIC_URL env vars in the Unraid container first",
        }
    if not group_name:
        return {
            "ok": False,
            "status_code": 400,
            "error": "No Cast device/group name provided (pass ?group=... or set CAST_GROUP_NAME / CAST_TV_NAME)",
        }

    browser = None
    cast = None
    try:
        log.info("Cast %s: discovering '%s' (visual_only=%s)...", action, group_name, visual_only)
        chromecasts, browser = pychromecast.get_listed_chromecasts(
            friendly_names=[group_name],
            discovery_timeout=8,
        )
        if not chromecasts:
            log.warning("Cast %s: target '%s' not found via mDNS", action, group_name)
            return {
                "ok": False,
                "status_code": 500,
                "error": f"Cast target '{group_name}' not found (ensure Unraid container uses Network Type: Host)",
            }
        cast = chromecasts[0]
        cast.wait(timeout=8)
        cur_app = cast.app_id or ""

        if action == "stop":
            if only_if_our_app and cur_app != settings.cast_app_id:
                log.info("Cast stop: skipping '%s' (running app '%s', not ours)", group_name, cur_app)
                return {"ok": True, "action": "stop", "group": group_name, "skipped": True, "current_app": cur_app}
            cast.quit_app()
            log.info("Cast stop: quit app on '%s'", group_name)
            return {"ok": True, "action": "stop", "group": group_name}

        if only_if_idle and cur_app not in BACKDROP_APP_IDS and cur_app != settings.cast_app_id:
            log.info("Cast start: skipping '%s' because another app is active (%s)", group_name, cur_app)
            return {"ok": True, "action": "start", "group": group_name, "skipped": True, "current_app": cur_app}

        if visual_only:
            if cur_app != settings.cast_app_id:
                log.info("Cast TV visualizer: launching app %s silently on '%s'", settings.cast_app_id, group_name)
                cast.start_app(settings.cast_app_id)
                deadline = time.monotonic() + 12.0
                while cast.app_id != settings.cast_app_id and time.monotonic() < deadline:
                    time.sleep(0.2)
            return {
                "ok": True,
                "action": "start",
                "visual_only": True,
                "group": group_name,
                "app_id": settings.cast_app_id,
            }

        custom_mc = BaseMediaPlayer(
            supporting_app_id=settings.cast_app_id,
            app_must_match=True,
        )
        cast.register_handler(custom_mc)

        if cast.app_id != settings.cast_app_id:
            log.info("Cast start: launching app %s on '%s'", settings.cast_app_id, group_name)
            cast.start_app(settings.cast_app_id)
            deadline = time.monotonic() + 12.0
            while cast.app_id != settings.cast_app_id and time.monotonic() < deadline:
                time.sleep(0.2)

        stream_url = f"{settings.cast_public_url}/stream.mp3"
        init_title = now_playing.get("title") or "Vinyl Turntable"
        init_artist = now_playing.get("artist") or "Live Analog Input"
        init_album = now_playing.get("album") or ""
        init_meta: dict[str, Any] = {
            "metadataType": 3,  # MUSIC_TRACK
            "title": init_title,
            "artist": init_artist,
            "subtitle": init_artist,
            "albumName": init_album,
        }
        init_thumb = (
            f"{settings.cast_public_url}/api/art/hq.jpg?v={now_playing.get('art_version', 0)}"
            if cached_art_hq_jpeg or cached_art_jpeg
            else None
        )
        log.info("Cast start: loading %s on '%s' (app=%s)", stream_url, group_name, cast.app_id)
        custom_mc.play_media(
            stream_url,
            "audio/mpeg",
            title=init_title,
            thumb=init_thumb,
            stream_type="LIVE",
            autoplay=True,
            metadata=init_meta,
        )
        try:
            custom_mc.block_until_active(timeout=12)
        except Exception as wait_exc:
            log.warning("Cast start: play_media dispatched but block_until_active timed out (%s)", wait_exc)
        time.sleep(0.25)
        return {
            "ok": True,
            "action": "start",
            "group": group_name,
            "app_id": settings.cast_app_id,
            "stream_url": stream_url,
        }
    except Exception as exc:
        log.exception("Cast %s failed for '%s'", action, group_name)
        return {"ok": False, "status_code": 500, "error": f"{type(exc).__name__}: {exc}"}
    finally:
        if cast is not None:
            with contextlib.suppress(Exception):
                cast.disconnect(timeout=2)
        if browser is not None:
            with contextlib.suppress(Exception):
                browser.stop_discovery()


@app.post("/api/cast/start")
async def api_cast_start(
    group: str | None = None,
    visual_only: bool = False,
    only_if_idle: bool = False,
) -> JSONResponse:
    target = (group or settings.cast_group_name).strip()
    res = await asyncio.to_thread(
        _cast_launch_sync,
        "start",
        target,
        visual_only=visual_only,
        only_if_idle=only_if_idle,
    )
    code = 200 if res.get("ok") else int(res.pop("status_code", 500))
    return JSONResponse(res, status_code=code)


@app.post("/api/cast/stop")
async def api_cast_stop(group: str | None = None, only_if_our_app: bool = False) -> JSONResponse:
    target = (group or settings.cast_group_name).strip()
    res = await asyncio.to_thread(_cast_launch_sync, "stop", target, only_if_our_app=only_if_our_app)
    code = 200 if res.get("ok") else int(res.pop("status_code", 500))
    return JSONResponse(res, status_code=code)


@app.post("/api/cast/tv/start")
async def api_cast_tv_start(group: str | None = None, only_if_idle: bool = False) -> JSONResponse:
    """Launch silent full-screen spinning-vinyl visualizer on a Google TV / Chromecast."""
    target = (group or settings.cast_tv_name).strip()
    res = await asyncio.to_thread(
        _cast_launch_sync,
        "start",
        target,
        visual_only=True,
        only_if_idle=only_if_idle,
    )
    code = 200 if res.get("ok") else int(res.pop("status_code", 500))
    return JSONResponse(res, status_code=code)


@app.post("/api/cast/tv/stop")
async def api_cast_tv_stop(group: str | None = None) -> JSONResponse:
    """Close our vinyl visualizer on the TV (never interrupts Netflix/Plex/other apps)."""
    target = (group or settings.cast_tv_name).strip()
    res = await asyncio.to_thread(_cast_launch_sync, "stop", target, only_if_our_app=True)
    code = 200 if res.get("ok") else int(res.pop("status_code", 500))
    return JSONResponse(res, status_code=code)


# =============================================================================
# Custom Google Cast Web Receiver (CAF v3) — Zero-Dip Live Nest Hub Vinyl UI!
# =============================================================================
@app.get("/cast", response_class=HTMLResponse)
async def cast_receiver() -> str:
    return """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Vinyl Turntable Cast Receiver</title>
<script src="https://www.gstatic.com/cast/sdk/libs/caf_receiver/v3/cast_receiver_framework.js"></script>
<style>
  *{box-sizing:border-box;margin:0;padding:0}
  html,body{width:100%;height:100%;overflow:hidden;background:#0a0b0f;color:#f6f4ef;font-family:system-ui,-apple-system,'Google Sans',Roboto,sans-serif}
  #bg{position:fixed;inset:-60px;background-size:cover;background-position:center;filter:blur(64px) saturate(1.5) brightness(.36);transform:scale(1.14);transition:background-image 1.1s ease,opacity 1.1s ease;opacity:0;animation:bgBreath 24s ease-in-out infinite alternate}
  @keyframes bgBreath{from{transform:scale(1.12) translate3d(-1%,-1%,0)}to{transform:scale(1.18) translate3d(1%,1%,0)}}
  .scrim{position:fixed;inset:0;background:radial-gradient(circle at 28% 50%,rgba(14,15,20,.18),rgba(8,9,13,.88) 78%)}
  .stage{position:relative;z-index:2;display:flex;align-items:center;justify-content:center;gap:clamp(36px,6.5vw,96px);height:100%;padding:clamp(32px,5vmin,72px) clamp(40px,6vw,96px);animation:oledShift 90s ease-in-out infinite alternate}
  @keyframes oledShift{0%{transform:translate3d(-4px,-3px,0)}50%{transform:translate3d(4px,3px,0)}100%{transform:translate3d(-2px,4px,0)}}
  .art-wrap{position:relative;width:clamp(260px,48vmin,480px);height:clamp(260px,48vmin,480px);flex-shrink:0;margin-right:clamp(36px,6vmin,76px)}
  .disc{position:absolute;top:4%;right:-26%;width:92%;height:92%;border-radius:50%;
    background:
      radial-gradient(circle,#0f1014 0 3.5%,#d9a84e 3.6% 4.5%,#e8b655 4.6% 24%,#1a1b22 24.5% 26%,transparent 26.5%),
      repeating-radial-gradient(circle,#13141a 0 2px,#1c1d25 2px 4px);
    box-shadow:0 24px 60px rgba(0,0,0,.78),inset 0 0 0 1px rgba(255,255,255,.08);
    animation:spin 4.5s linear infinite;transition:right .9s cubic-bezier(.2,.8,.2,1),opacity .6s ease}
  .disc::before{content:'';position:absolute;inset:0;border-radius:50%;background:conic-gradient(from 25deg,rgba(255,255,255,.16) 0 14deg,transparent 35deg 180deg,rgba(255,255,255,.12) 195deg 210deg,transparent 230deg 360deg)}
  .disc.paused{animation-play-state:paused;right:-8%;opacity:.65}
  @keyframes spin{from{transform:rotate(0)}to{transform:rotate(360deg)}}
  .cover{position:relative;z-index:2;width:100%;height:100%;border-radius:clamp(16px,2.4vmin,28px);background:#171922;box-shadow:0 28px 72px rgba(0,0,0,.75);overflow:hidden;border:1px solid rgba(255,255,255,.14);display:flex;align-items:center;justify-content:center}
  .cover img{width:100%;height:100%;object-fit:cover;display:none}
  .cover .fallback{font-size:clamp(18px,2.6vmin,28px);letter-spacing:.2em;color:#e8b655;text-transform:uppercase;font-weight:700}
  .meta{flex:1;min-width:0;max-width:52vw}
  .pill{display:inline-flex;align-items:center;gap:10px;padding:clamp(7px,1.1vmin,12px) clamp(14px,2vmin,22px);border-radius:999px;background:rgba(255,255,255,.09);border:1px solid rgba(255,255,255,.14);font-size:clamp(12px,1.7vmin,18px);letter-spacing:.14em;text-transform:uppercase;color:#81c995;font-weight:700;margin-bottom:clamp(16px,2.6vmin,28px)}
  .dot{width:clamp(8px,1.2vmin,12px);height:clamp(8px,1.2vmin,12px);border-radius:50%;background:#81c995;box-shadow:0 0 14px #81c995}
  h1{font-size:clamp(34px,6.2vmin,74px);line-height:1.08;font-weight:750;letter-spacing:-.02em;margin-bottom:clamp(10px,1.8vmin,20px);overflow:hidden;text-overflow:ellipsis;display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;text-shadow:0 4px 24px rgba(0,0,0,.45)}
  .artist{font-size:clamp(22px,3.6vmin,44px);color:#e8b655;font-weight:600;margin-bottom:clamp(6px,1.2vmin,14px);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
  .album{font-size:clamp(16px,2.4vmin,30px);color:rgba(246,244,239,.66);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
  cast-media-player{position:fixed;width:1px;height:1px;opacity:0;pointer-events:none}
</style>
</head>
<body>
<div id="bg"></div>
<div class="scrim"></div>
<div class="stage">
  <div class="art-wrap">
    <div class="disc" id="disc"></div>
    <div class="cover">
      <img id="cover" alt="">
      <div class="fallback" id="fallback">LIVE VINYL</div>
    </div>
  </div>
  <div class="meta">
    <div class="pill"><span class="dot" id="pill-dot"></span><span id="pill-text">NOW SPINNING &middot; LIVE VINYL</span></div>
    <h1 id="title">Vinyl Turntable</h1>
    <div class="artist" id="artist">Live Analog Input</div>
    <div class="album" id="album"></div>
  </div>
</div>
<cast-media-player></cast-media-player>
<script>
const context = cast.framework.CastReceiverContext.getInstance();
const playerManager = context.getPlayerManager();

let lastStreamUrl = window.location.origin + '/stream.mp3';
let hasLoadedOnce = false;
let explicitStop = false;
let reconnecting = false;
let reconnectTimer = null;

function setPill(text, color) {
  const el = document.getElementById('pill-text');
  const dot = document.getElementById('pill-dot');
  if (el) el.textContent = text;
  if (dot && color) {
    dot.style.background = color;
    dot.style.boxShadow = '0 0 12px ' + color;
  }
}

playerManager.setMessageInterceptor(cast.framework.messages.MessageType.LOAD, req => {
  hasLoadedOnce = true;
  explicitStop = false;
  if (req.media && req.media.contentId) {
    lastStreamUrl = req.media.contentId.split('?')[0];
  }
  req.media.streamType = cast.framework.messages.StreamType.LIVE;
  delete req.media.duration;
  if (!req.media.metadata) {
    const m = new cast.framework.messages.MusicTrackMediaMetadata();
    m.title = 'Vinyl Turntable';
    m.artist = 'Live Analog Input';
    req.media.metadata = m;
  }
  return req;
});

playerManager.setMessageInterceptor(cast.framework.messages.MessageType.STOP, req => {
  explicitStop = true;
  if (reconnectTimer) { clearTimeout(reconnectTimer); reconnectTimer = null; }
  reconnecting = false;
  return req;
});

const options = new cast.framework.CastReceiverOptions();
options.disableIdleTimeout = true;
context.start(options);

let lastArtVer = -1;
let lastBroadcastKey = '';
let latestNow = {};

function broadcastCastMetadata(force) {
  const mi = playerManager.getMediaInformation();
  if (!mi) return;
  const n = latestNow || {};
  const title = n.title || 'Vinyl Turntable';
  const artist = n.artist || 'Live Analog Input';
  const album = n.album || '';
  const artVer = (n.has_art && n.art_version) ? n.art_version : 0;
  const key = title + '|' + artist + '|' + album + '|' + artVer;
  if (!force && key === lastBroadcastKey) return;
  lastBroadcastKey = key;

  const meta = new cast.framework.messages.MusicTrackMediaMetadata();
  meta.metadataType = cast.framework.messages.MetadataType.MUSIC_TRACK;
  meta.title = title;
  meta.artist = artist;
  meta.subtitle = artist;
  meta.albumName = album;
  if (artVer) {
    meta.images = [
      new cast.framework.messages.Image(window.location.origin + '/api/art/hq.jpg?v=' + artVer)
    ];
  } else {
    meta.images = [];
  }
  mi.metadata = meta;
  try {
    playerManager.broadcastStatus(true);
  } catch (e) {}
}

function scheduleReconnect(reason) {
  if (explicitStop || reconnecting) return;
  reconnecting = true;
  setPill('RECONNECTING...', '#e8b655');
  const attempt = async () => {
    if (explicitStop) { reconnecting = false; reconnectTimer = null; return; }
    try {
      const r = await fetch('/api/status', { cache: 'no-store' });
      if (!r.ok) throw new Error('status ' + r.status);
      const d = await r.json();
      const n = d.now_playing || {};
      latestNow = n;
      const mi = new cast.framework.messages.MediaInformation();
      mi.contentId = lastStreamUrl + '?r=' + Date.now();
      mi.contentType = 'audio/mpeg';
      mi.streamType = cast.framework.messages.StreamType.LIVE;
      const meta = new cast.framework.messages.MusicTrackMediaMetadata();
      meta.metadataType = cast.framework.messages.MetadataType.MUSIC_TRACK;
      meta.title = n.title || 'Vinyl Turntable';
      meta.artist = n.artist || 'Live Analog Input';
      meta.subtitle = meta.artist;
      meta.albumName = n.album || '';
      if (n.has_art && n.art_version) {
        meta.images = [
          new cast.framework.messages.Image(window.location.origin + '/api/art/hq.jpg?v=' + n.art_version)
        ];
      }
      mi.metadata = meta;
      const req = new cast.framework.messages.LoadRequestData();
      req.media = mi;
      req.autoplay = true;
      reconnecting = false;
      reconnectTimer = null;
      lastBroadcastKey = '';
      playerManager.load(req);
      return;
    } catch (e) {}
    reconnectTimer = setTimeout(attempt, 3000);
  };
  reconnectTimer = setTimeout(attempt, 2500);
}

playerManager.addEventListener(cast.framework.events.EventType.PLAYER_LOAD_COMPLETE, () => {
  reconnecting = false;
  if (reconnectTimer) { clearTimeout(reconnectTimer); reconnectTimer = null; }
  setPill('NOW SPINNING · 256K LIVE', '#81c995');
  broadcastCastMetadata(true);
});

playerManager.addEventListener(cast.framework.events.EventType.PLAYING, () => {
  reconnecting = false;
  if (reconnectTimer) { clearTimeout(reconnectTimer); reconnectTimer = null; }
  setPill('NOW SPINNING · 256K LIVE', '#81c995');
  broadcastCastMetadata(false);
});

playerManager.addEventListener(cast.framework.events.EventType.ERROR, () => {
  scheduleReconnect('error');
});

playerManager.addEventListener(cast.framework.events.EventType.MEDIA_FINISHED, ev => {
  if (ev && ev.endedReason === cast.framework.events.EndedReason.STOPPED) return;
  scheduleReconnect('finished');
});

async function pollMeta() {
  try {
    const r = await fetch('/api/status', { cache: 'no-store' });
    if (!r.ok) return;
    const d = await r.json();
    const n = d.now_playing || {};
    latestNow = n;
    const isSpinning = (d.mp3_listeners > 0) || Boolean(n.title);
    const disc = document.getElementById('disc');
    if (disc) disc.classList.toggle('paused', !isSpinning);
    if (!reconnecting) {
      if (isSpinning) {
        setPill(hasLoadedOnce ? 'NOW SPINNING · 256K LIVE' : 'NOW SPINNING · LIVE VINYL', '#81c995');
      } else {
        setPill('TURNTABLE STANDBY', '#e8b655');
      }
    }
    document.getElementById('title').textContent = n.title || (isSpinning ? 'Listening to Vinyl...' : 'Vinyl Turntable');
    document.getElementById('artist').textContent = n.artist || (isSpinning ? 'Identifying Track...' : 'Drop a Record to Play');
    document.getElementById('album').textContent = n.album || '';
    if (n.has_art && n.art_version && n.art_version !== lastArtVer) {
      lastArtVer = n.art_version;
      const url = '/api/art/hq.jpg?v=' + n.art_version;
      const img = document.getElementById('cover');
      img.onload = () => {
        img.style.display = 'block';
        document.getElementById('fallback').style.display = 'none';
        const bg = document.getElementById('bg');
        bg.style.backgroundImage = 'url(' + url + ')';
        bg.style.opacity = '1';
      };
      img.src = url;
    } else if (!n.has_art && lastArtVer !== 0) {
      lastArtVer = 0;
      document.getElementById('cover').style.display = 'none';
      document.getElementById('fallback').style.display = 'block';
      document.getElementById('bg').style.opacity = '0';
    }
    broadcastCastMetadata(false);
    // Catch silent drop where player went IDLE after Unraid restarted
    if (hasLoadedOnce && !explicitStop && !reconnecting &&
        playerManager.getPlayerState() === cast.framework.messages.PlayerState.IDLE) {
      scheduleReconnect('idle');
    }
  } catch (e) {}
}
pollMeta();
setInterval(pollMeta, 4000);
</script>
</body>
</html>"""


@app.get("/", response_class=HTMLResponse)
async def index() -> str:
    title = html.escape(settings.name)
    return f"""<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>{title} Vinyl Helper</title>
<style>
:root{{--bg:#0e1012;--panel:#171a1e;--line:#2d3138;--ink:#f5f2eb;--muted:#9ea4ad;--gold:#e9b44c;--green:#6fd697}}
*{{box-sizing:border-box}}body{{margin:0;background:var(--bg);color:var(--ink);font:15px/1.5 system-ui,sans-serif;padding:28px 16px}}
.wrap{{max-width:680px;margin:auto}}.card{{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:22px;margin-bottom:16px}}
.eyebrow{{color:var(--gold);font-size:11px;letter-spacing:.15em;text-transform:uppercase}}h1{{margin:4px 0 12px;font:600 28px Georgia,serif}}
.now{{display:flex;gap:18px;align-items:center}}.art{{width:120px;height:120px;border-radius:8px;background:#0b0d0f;border:1px solid var(--line);object-fit:cover}}
.title{{font-size:22px;font-weight:700}}.sub{{color:var(--muted)}}input{{width:100%;padding:9px;margin:6px 0;border-radius:6px;border:1px solid var(--line);background:#0c0e10;color:var(--ink)}}
button{{border:0;border-radius:7px;padding:9px 14px;font-weight:700;cursor:pointer;background:var(--gold);color:#17120a;margin-right:8px}}
button.sec{{background:#262a30;color:var(--ink);border:1px solid #393f47}}
a.stream{{color:var(--green);text-decoration:none;font-weight:700}}
</style></head><body><main class="wrap">
<div class="card"><div class="eyebrow">ESP32-S3 Shazam, Art &amp; 256k MP3 Cast Relay</div><h1>{title}</h1>
<div class="now"><img id="art" class="art" alt=""><div style="flex:1"><div class="title" id="song">Waiting for ESP32 clip...</div><div class="sub" id="artist"></div><div class="sub" id="src" style="font-size:12px;margin-top:6px"></div><div style="margin-top:8px;font-size:13px">MP3 Cast Relay: <a class="stream" href="/stream.mp3" target="_blank">/stream.mp3</a> <span id="lst" class="sub"></span></div></div></div></div>
<div class="card"><div class="eyebrow">Manual Override</div>
<input id="a" placeholder="Artist"><input id="al" placeholder="Album"><input id="t" placeholder="Track">
<div style="margin-top:10px"><button onclick="save()">Set Metadata</button><button class="sec" onclick="clr()">Clear</button></div></div>
</main><script>
async function refresh(){{const d=await(await fetch('/api/status')).json();const n=d.now_playing;
document.getElementById('song').textContent=n.title||'Waiting for ESP32 clip...';
document.getElementById('artist').textContent=[n.artist,n.album].filter(Boolean).join(' · ');
document.getElementById('src').textContent='Source: '+(n.source||'idle');
document.getElementById('lst').textContent=d.mp3_listeners>0?('('+d.mp3_listeners+' active)'):'(standby)';
const img=document.getElementById('art');if(n.has_art&&n.art_version){{img.src='/api/art/hq.jpg?v='+n.art_version+'&t=1';img.style.visibility='visible'}}else{{img.style.visibility='hidden'}}}}
async function save(){{await fetch('/api/metadata',{{method:'POST',headers:{{'Content-Type':'application/json'}},body:JSON.stringify({{artist:a.value,album:al.value,title:t.value}})}});refresh()}}
async function clr(){{await fetch('/api/metadata',{{method:'DELETE'}});refresh()}}
refresh();setInterval(refresh,4000);
</script></body></html>"""


def _esp32_status_url() -> str:
    if settings.esp32_status_url:
        return settings.esp32_status_url
    parsed = urlparse(settings.esp32_stream_url)
    if parsed.hostname:
        return f"http://{parsed.hostname}/api/status"
    return ""


async def _startup_recovery_task() -> None:
    """After an Unraid restart/outage, auto-resume Cast & Shazam if a record is actively spinning."""
    status_url = _esp32_status_url()
    if not status_url:
        return
    # Give any still-open /cast receiver 6 seconds to auto-reconnect on its own first
    await asyncio.sleep(6.0)
    esp_playing = False
    for _ in range(3):
        try:
            async with httpx.AsyncClient(timeout=4.0) as client:
                resp = await client.get(status_url)
                if resp.status_code == 200:
                    data = resp.json()
                    esp_playing = bool(data.get("signal_present"))
                    break
        except Exception:
            await asyncio.sleep(4.0)
    if not esp_playing:
        return

    if mp3_hub.listener_count == 0 and settings.cast_app_id and settings.cast_public_url:
        log.info(
            "Startup recovery: ESP32 is actively playing with 0 Cast listeners -> relaunching '%s'",
            settings.cast_group_name,
        )
        res = await asyncio.to_thread(_cast_launch_sync, "start", settings.cast_group_name)
        log.info("Startup recovery Cast launch result: %s", res)

    # Once audio is flowing again, repopulate now-playing metadata quickly if empty
    if not now_playing.get("title"):
        for _ in range(15):
            await asyncio.sleep(2.0)
            if now_playing.get("title"):
                return
            live = mp3_hub.snapshot_mp3(settings.recognize_clip_sec)
            if len(live) >= 160000:  # ~5+ seconds of fresh MP3 buffered
                log.info("Startup recovery: running automatic Shazam to restore track metadata")
                await _run_shazam_bytes(live, manual=False, base_url=settings.cast_public_url)
                return


@app.on_event("startup")
async def _on_startup() -> None:
    asyncio.create_task(_startup_recovery_task())


if __name__ == "__main__":
    uvicorn.run(app, host="0.0.0.0", port=settings.port, log_level="info")
