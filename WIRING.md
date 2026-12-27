# Hardware Wiring Guide — ESP32-S3 N16R8 + ART USB Phono Plus + 1.9" ST7789

> [!WARNING]
> **Always verify your cut USB-B cable with a multimeter in continuity mode before applying power!**
> Third-party cables sometimes swap wire colors. Connecting +5V/GND backwards can permanently damage the ART USB Phono Plus or your ESP32-S3.

---

## 1. Cut 5-Wire USB-B Cable → ESP32-S3 N16R8

Look straight into the **male USB-B plug** (the square cable end that plugs into the ART USB Phono Plus) with the two beveled corners facing up:

```
   /───────────\
  │  [2]   [1]  │   Pin 1 (Top-Right)    = VBUS (+5V)   — usually RED
  │  [3]   [4]  │   Pin 2 (Top-Left)     = D-           — usually WHITE
   \───────────/    Pin 3 (Bottom-Left)  = D+           — usually GREEN
                    Pin 4 (Bottom-Right) = GND          — usually BLACK
                    Outer Metal Shell    = Shield/Drain — usually BLUE (or bare braid)
```

### Connections to ESP32-S3 N16R8

| USB-B Pin | Typical Color | ESP32-S3 N16R8 Pin | Notes |
|---|---|---|---|
| **Pin 1 (VBUS +5V)** | Red *(verify!)* | **5V / VBUS** rail | Feed from a clean **5V / 2A+** USB PSU connected to the board's UART USB-C port (or external 5V pin). Add a **220–470 µF** capacitor across 5V & GND near the preamp cable to suppress Wi-Fi TX noise. |
| **Pin 2 (D-)** | White *(verify!)* | **GPIO 19** | ESP32-S3 native USB D-. Keep D-/D+ wires twisted and as short as practical (< 15 cm for spliced jumpers). |
| **Pin 3 (D+)** | Green *(verify!)* | **GPIO 20** | ESP32-S3 native USB D+. |
| **Pin 4 (GND)** | Black *(verify!)* | **GND** | Common ground with ESP32-S3 and 5V supply. |
| **Metal Shell (Shield)** | Blue *(verify!)* | **GND** *(or leave unconnected at ESP end)* | Connect at **one end only** if you notice hum (prevents ground loops with the turntable's ground wire). |

> [!TIP]
> **Power & Noise Tip:** Power the ESP32-S3 through its **UART/COM USB-C port** (NOT the native USB-OTG port, which shares GPIO 19/20!). Most S3 dev boards pass 5V from the UART USB-C port directly to the `5V` header pin (through a Schottky diode). If the ART preamp ever sounds noisy from Wi-Fi TX bursts, you can also plug a 9V DC wall adapter into the ART preamp's own barrel jack—it will automatically isolate audio power from USB VBUS while keeping USB data on GPIO 19/20.

---

## 2. 1.9" TFT ST7789 (170×320 SPI) → ESP32-S3 N16R8

> [!IMPORTANT]
> On **ESP32-S3 N16R8**, **GPIO 35, 36, and 37 are reserved for 8 MB Octal PSRAM**, and **GPIO 26–32 are reserved for Flash**. Never connect the display to those pins!

The firmware uses clean, PSRAM-safe SPI2 pins by default (and backlight is PWM-dimmable from the Web UI):

| ST7789 Pin | Common Labels | ESP32-S3 N16R8 Pin | Notes |
|---|---|---|---|
| **VCC** | VCC / 3V3 | **3.3V** | Most 1.9" ST7789 modules are 3.3V logic & power (check if your module says 3.3V or 5V). |
| **GND** | GND | **GND** | Common ground. |
| **SCL** | SCLK / CLK / SCK | **GPIO 12** | SPI2 Clock (40 MHz). |
| **SDA** | MOSI / DIN | **GPIO 11** | SPI2 Data Out. |
| **CS** | CS | **GPIO 10** | SPI Chip Select. |
| **DC** | DC / RS / A0 | **GPIO 13** | Data / Command select. |
| **RES** | RST / RESET | **GPIO 14** | Hardware Reset. |
| **BLK** | BL / LED / BACKLIGHT | **GPIO 9** | PWM Backlight (0–100% in Web UI). |

---

## 3. Built-in Button Controls (GPIO 0 / BOOT)

* **Short press (< 1 s):**
  * If Music Assistant is waiting to pair → **confirms the Sendspin pairing window** (just like pressing a physical Pair button!).
  * Otherwise while music is playing → triggers an immediate **Shazam recognition**.
* **Long press (hold 3+ seconds):**
  * Starts the **Wi-Fi Setup Hotspot (`Turntable-Setup`)** captive portal so you can change Wi-Fi credentials anytime.

---

## 4. Planning a Future Custom "Mini Board" PCB

Once you verify this prototype on the dev board, converting it into a tiny custom PCB (~40×65 mm) is super straightforward:
1. Use a bare **ESP32-S3-WROOM-1-N16R8** module (or make a carrier board that plugs directly into the dev board + 8-pin ST7789 header).
2. Add a **USB-C power-only input** (with 5.1 kΩ CC1/CC2 resistors) + a **LC filter / low-noise 3.3V LDO** (e.g. AP2112K-3.3 or TPS73733) + a dedicated **TPS2051B 500 mA USB Host power switch** feeding a real **USB-B or USB-A receptacle** (with 90 Ω differential routing on GPIO 19/20 + USBLC6-2SC6 ESD protection).
3. Put the **1.9" ST7789 ribbon or 8-pin header** on the opposite side of the board so the whole controller sits in a tiny 3D-printed wedge right next to your turntable!
