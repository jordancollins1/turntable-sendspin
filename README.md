# ESP32-S3 Direct Sendspin Turntable Controller

A clean, from-scratch **ESP32-S3 N16R8** turntable controller that captures audio directly from an **ART USB Phono Plus (Project Series)** preamp over native USB Host (UAC 1.0), streams **directly to Home Assistant / Music Assistant via Sendspin (`source@v1`)** with zero Unraid audio hop, and drives a **1.9" 170×320 ST7789** now-playing display.

```
                     ┌──(Direct Sendspin FLAC/PCM/Opus, 20ms)──▶ HA / Music Assistant ──▶ Speaker Group
                     │       (mDNS + Noise KKpsk2 + line_sense)
ART USB Phono ─USB─▶ ESP32-S3 N16R8 ──SPI──▶ 1.9" ST7789 (Album art + Title + VU + PIN)
                     │       ▲ (Track info + 160x160 baseline JPEG)
                     └──(8-sec 16kHz WAV clip on new song)─────▶ Unraid Shazam Helper (Optional)
                                                                       │
                                                                       └──▶ HA sensor.turntable_now_playing
```

---

## Key Features
- **Zero-hop low-latency audio:** Streams 20 ms chunks directly from the ESP32-S3 to Music Assistant via the official `sendspin/sendspin-cpp` library (`FLAC`, `PCM`, or `Opus`). No Pi Zero W, no SSH, no ALSA 500 ms buffer!
- **Automatic needle-drop detection (`line_sense`):** Real-time RMS dBFS detector with configurable threshold & hold times signals `PRESENT`/`ABSENT` to Music Assistant (plus an optional direct HA webhook/script trigger).
- **Hotspot Captive Portal + Local Web UI + Browser OTA:**
  - First boot (or holding the **BOOT** button for 3 seconds) opens Wi-Fi AP **`Turntable-Setup`** (`http://192.168.4.1`) with automatic captive portal popup.
  - Once on Wi-Fi, open **`http://turntable.local`** to tweak thresholds, codec, screen brightness/flip, Shazam URL, pairing, and flash future firmware `.bin` updates over Wi-Fi.
- **1.9" ST7789 Now-Playing Screen:** Shows 160×160 album art (or spinning vinyl icon), track title/artist/album, live VU meter, Wi-Fi setup screen, and Sendspin 6-digit pairing PIN.

---

## 1. Hardware Wiring
See **[WIRING.md](WIRING.md)** for the complete multimeter verification checklist for your 5-wire cut USB-B cable, 5V power filtering tips, and PSRAM-safe ST7789 GPIO pins.

---

## 2. Building & Flashing the ESP32-S3 Firmware

### Option A: Zero-install build using Docker (Recommended on Windows)
```powershell
cd firmware
docker run --rm -v "${PWD}:/project" -w /project espressif/idf:v5.5.5 bash -c "idf.py set-target esp32s3 && idf.py build"
```

### Option B: Local ESP-IDF v5.5.5+ (CLI or VS Code ESP-IDF Extension)
```powershell
cd firmware
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

### Flashing the Docker-built binaries on Windows (using `esptool`)
Once built (either via Docker or downloaded from the GitHub Actions workflow artifact), flash once over USB (UART USB-C port on the S3 board):
```powershell
pip install esptool
esptool --chip esp32s3 -p COMx -b 460800 --before default_reset --after hard_reset write_flash `
  --flash_mode qio --flash_freq 80m --flash_size 16MB `
  0x0 firmware/build/bootloader/bootloader.bin `
  0x8000 firmware/build/partition_table/partition-table.bin `
  0x20000 firmware/build/turntable_sendspin.bin
```
After the first USB flash, all future updates can be uploaded straight from **`http://turntable.local`** using the **OTA Firmware Update** button!

---

## 3. First-Time Setup & Pairing With Music Assistant

1. Power the ESP32-S3 via its **UART USB-C port** (5V / 2A+ PSU). The ST7789 will show **`WIFI SETUP MODE — Turntable-Setup`**.
2. Join **`Turntable-Setup`** from your phone or PC and enter your Wi-Fi credentials in the captive portal, then click **Save & Reboot**.
3. Open **`http://turntable.local`** (or the IP shown at the bottom right of the ST7789).
4. Click **Open Pairing (5m)** (or short-press the **BOOT** button on the ESP32).
5. In **Music Assistant → Settings → Providers → Sendspin**, add/pair the discovered **Turntable** source and enter the 6-digit PIN displayed on the ST7789 screen / Web UI.
6. In Music Assistant, enable **Auto-play** on the Turntable live input targeting your desired speaker group (or use the optional HA webhook/script fields in the ESP32 Web UI).

---

## 4. Optional: Unraid Shazam & Album Art Helper
Live audio **never** passes through Unraid. If you want automatic song recognition + 160×160 album art on the ST7789 + Home Assistant `sensor.turntable_now_playing`:

```bash
cd unraid-shazam
cp .env.example .env   # Fill in HA_URL and HA_TOKEN
docker compose up -d --build
```
Then enter `http://<UNRAID_IP>:8383` into the **Unraid Shazam Service URL** field on `http://turntable.local` and click **Save Settings**.
