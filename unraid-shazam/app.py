#!/usr/bin/env python3
"""Lightweight Shazam & cover-art sidecar for the ESP32-S3 Turntable Controller.

Live audio NEVER passes through Unraid — the ESP32-S3 streams directly to
Home Assistant / Music Assistant via Sendspin (`source@v1`).

This service handles on-demand 8-second WAV clips POSTed by the ESP32:
  1. Runs free ShazamIO (no API key required) to identify the vinyl track
  2. Downloads & converts cover art to a crisp 160x160 baseline JPEG for the ST7789
  3. Mirrors now-playing metadata & art to Home Assistant (`sensor.turntable_now_playing`)
"""

from __future__ import annotations

import asyncio
import html
import io
import logging
import os
import re
from typing import Any

import httpx
from fastapi import FastAPI, Request
from fastapi.responses import HTMLResponse, JSONResponse, Response
from PIL import Image
from shazamio import Shazam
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


settings = Settings()
app = FastAPI(title=f"{settings.name} Shazam Helper")

shazam_client = Shazam()
now_playing: dict[str, Any] = {
    "title": "",
    "artist": "",
    "album": "",
    "art_url": "",
    "art_version": 0,
    "source": "idle",
}
cached_art_jpeg: bytes = b""
recognize_lock = asyncio.Lock()


def small_art_url(url: str, size: int = 170) -> str:
    if not url:
        return ""
    return re.sub(r"/\d+x\d+[a-z]{0,2}\.(?:jpg|png)(?=$|\?)", f"/{size}x{size}bb.jpg", url)


def parse_shazam(result: dict[str, Any] | None) -> dict[str, str] | None:
    track = (result or {}).get("track")
    if not track:
        return None
    album = ""
    for section in track.get("sections", []) or []:
        for item in section.get("metadata", []) or []:
            if item.get("title") == "Album":
                album = str(item.get("text", ""))
    images = track.get("images") or {}
    art = str(images.get("coverarthq") or images.get("coverart") or "")
    return {
        "title": str(track.get("title", "")).strip(),
        "artist": str(track.get("subtitle", "")).strip(),
        "album": album.strip(),
        "art_url": art.strip(),
    }


async def fetch_baseline_jpeg(url: str) -> bytes:
    """Download cover art and convert to a baseline RGB JPEG sized for the ST7789."""
    if not url:
        return b""
    target_url = small_art_url(url, size=max(settings.art_size * 2, 320))
    try:
        async with httpx.AsyncClient(timeout=8, follow_redirects=True) as client:
            resp = await client.get(target_url)
            resp.raise_for_status()
            raw = resp.content
        img = Image.open(io.BytesIO(raw)).convert("RGB")
        img = img.resize((settings.art_size, settings.art_size), Image.Resampling.LANCZOS)
        out = io.BytesIO()
        # progressive=False ensures esp_jpeg decodes it cleanly every time
        img.save(out, format="JPEG", quality=82, progressive=False, optimize=True)
        return out.getvalue()
    except Exception as exc:
        log.warning("Failed to fetch/resize cover art (%s): %s", target_url, exc)
        return b""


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


@app.get("/health")
@app.get("/api/status")
async def health() -> JSONResponse:
    return JSONResponse({"ok": True, "now_playing": now_playing})


@app.post("/api/recognize-clip")
async def recognize_clip(request: Request) -> JSONResponse:
    global cached_art_jpeg
    wav_bytes = await request.body()
    if len(wav_bytes) < 32000:
        return JSONResponse({"ok": False, "error": "Clip too short"}, status_code=400)

    async with recognize_lock:
        try:
            recognize = getattr(shazam_client, "recognize", None) or shazam_client.recognize_song
            result = await asyncio.wait_for(recognize(wav_bytes), timeout=25)
            match = parse_shazam(result)
            if not match:
                return JSONResponse({"ok": False, "error": "No matching song found"})

            art_changed = match["art_url"] != now_playing["art_url"]
            if art_changed and match["art_url"]:
                jpeg = await fetch_baseline_jpeg(match["art_url"])
                if jpeg:
                    cached_art_jpeg = jpeg
                    now_playing["art_version"] += 1

            now_playing.update({**match, "source": "Shazam"})
            log.info("Recognized: %s - %s (%s)", match["artist"], match["title"], match["album"])
            await publish_to_ha()

            art_path = f"/api/art/current.jpg?v={now_playing['art_version']}" if cached_art_jpeg else ""
            return JSONResponse(
                {
                    "ok": True,
                    "title": now_playing["title"],
                    "artist": now_playing["artist"],
                    "album": now_playing["album"],
                    "art_path": art_path,
                    "art_version": now_playing["art_version"],
                }
            )
        except Exception as exc:
            log.exception("Shazam recognition failed")
            return JSONResponse({"ok": False, "error": str(exc)}, status_code=502)


@app.get("/api/art/current.jpg")
async def current_art() -> Response:
    if not cached_art_jpeg:
        return Response(status_code=404)
    return Response(content=cached_art_jpeg, media_type="image/jpeg")


@app.post("/api/metadata")
async def set_manual_metadata(payload: dict[str, Any]) -> JSONResponse:
    global cached_art_jpeg
    now_playing.update(
        {
            "title": str(payload.get("title", "")).strip(),
            "artist": str(payload.get("artist", "")).strip(),
            "album": str(payload.get("album", "")).strip(),
            "art_url": "",
            "source": "manual",
        }
    )
    cached_art_jpeg = b""
    await publish_to_ha()
    return JSONResponse({"ok": True, "now_playing": now_playing})


@app.delete("/api/metadata")
async def clear_metadata() -> JSONResponse:
    global cached_art_jpeg
    now_playing.update({"title": "", "artist": "", "album": "", "art_url": "", "source": "idle"})
    cached_art_jpeg = b""
    await publish_to_ha()
    return JSONResponse({"ok": True, "now_playing": now_playing})


@app.get("/", response_class=HTMLResponse)
async def index() -> str:
    title = html.escape(settings.name)
    return f"""<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>{title} Shazam Helper</title>
<style>
:root{{--bg:#0e1012;--panel:#171a1e;--line:#2d3138;--ink:#f5f2eb;--muted:#9ea4ad;--gold:#e9b44c}}
*{{box-sizing:border-box}}body{{margin:0;background:var(--bg);color:var(--ink);font:15px/1.5 system-ui,sans-serif;padding:28px 16px}}
.wrap{{max-width:680px;margin:auto}}.card{{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:22px;margin-bottom:16px}}
.eyebrow{{color:var(--gold);font-size:11px;letter-spacing:.15em;text-transform:uppercase}}h1{{margin:4px 0 12px;font:600 28px Georgia,serif}}
.now{{display:flex;gap:18px;align-items:center}}.art{{width:120px;height:120px;border-radius:8px;background:#0b0d0f;border:1px solid var(--line);object-fit:cover}}
.title{{font-size:22px;font-weight:700}}.sub{{color:var(--muted)}}input{{width:100%;padding:9px;margin:6px 0;border-radius:6px;border:1px solid var(--line);background:#0c0e10;color:var(--ink)}}
button{{border:0;border-radius:7px;padding:9px 14px;font-weight:700;cursor:pointer;background:var(--gold);color:#17120a;margin-right:8px}}
button.sec{{background:#262a30;color:var(--ink);border:1px solid #393f47}}
</style></head><body><main class="wrap">
<div class="card"><div class="eyebrow">ESP32-S3 Shazam &amp; Art Helper (Free ShazamIO)</div><h1>{title}</h1>
<div class="now"><img id="art" class="art" alt=""><div style="flex:1"><div class="title" id="song">Waiting for ESP32 clip...</div><div class="sub" id="artist"></div><div class="sub" id="src" style="font-size:12px;margin-top:6px"></div></div></div></div>
<div class="card"><div class="eyebrow">Manual Override</div>
<input id="a" placeholder="Artist"><input id="al" placeholder="Album"><input id="t" placeholder="Track">
<div style="margin-top:10px"><button onclick="save()">Set Metadata</button><button class="sec" onclick="clr()">Clear</button></div></div>
</main><script>
async function refresh(){{const d=await(await fetch('/api/status')).json();const n=d.now_playing;
document.getElementById('song').textContent=n.title||'Waiting for ESP32 clip...';
document.getElementById('artist').textContent=[n.artist,n.album].filter(Boolean).join(' · ');
document.getElementById('src').textContent='Source: '+(n.source||'idle');
const img=document.getElementById('art');if(n.art_version){{img.src='/api/art/current.jpg?v='+n.art_version;img.style.visibility='visible'}}else{{img.style.visibility='hidden'}}}}
async function save(){{await fetch('/api/metadata',{{method:'POST',headers:{{'Content-Type':'application/json'}},body:JSON.stringify({{artist:a.value,album:al.value,title:t.value}})}});refresh()}}
async function clr(){{await fetch('/api/metadata',{{method:'DELETE'}});refresh()}}
refresh();setInterval(refresh,4000);
</script></body></html>"""


if __name__ == "__main__":
    uvicorn.run(app, host="0.0.0.0", port=settings.port, log_level="info")
