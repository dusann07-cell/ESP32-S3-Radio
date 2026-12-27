# ESP32-S3 Internet Radio (ILI9488 + XPT2046 + MAX98357A)

Internetové rádio pro modul **ESP32-S3 N16R8** (16 MB Flash, 8 MB Octal PSRAM) s dotykovým 3,5" displejem **ILI9488** (grafika LVGL 8), dotykovým řadičem **XPT2046** a I2S zesilovačem **MAX98357A**.

Díky **1 MB vyrovnávací paměti v Octal PSRAM** (cca 65 sekund zvuku při 128 kbps) a přednaplnění 48 KB přehrává rádio plynule bez zakoktávání při kolísání Wi-Fi.

---

## Hlavní vlastnosti
- **12 přednastavených českých stanic** (ČRo Radiožurnál, Dvojka, Evropa 2, Frekvence 1, Blaník, Impuls, Kiss, Fajn, Beat, Country, Color Music, Rádio 1)
- **LVGL 8 dotykové rozhraní** na 3,5" 480×320 ILI9488 s českými fonty, indikátorem Wi-Fi RSSI a posuvníkem hlasitosti
- **Dvoujádrová architektura FreeRTOS:** Core 0 (I2S audio + síťový stream), Core 1 (LVGL UI, dotyk, WebServer, OTA)
- **1 MB Octal PSRAM audio buffer** + ochrana proti výpadku streamu (underrun protection + automatické znovupřipojení + Watchdog)
- **Webový dashboard & REST API:** `http://esp32-radio.local` (`/status`, `/i2s`, `/log`, `/touch`, `/play?station=0..11`, `/volume?val=0..5`, `/next`, `/prev`, `/restart`)
- **Ukládání stavu do NVS** (poslední stanice a hlasitost) a podpora **ArduinoOTA**

---

## Zapojení pinů (ESP32-S3 N16R8 DevKitC-1)

Všechny signálové piny se vyhýbají zakázaným pinům Octal PSRAM (**GPIO 33–37**), boot/strapping pinům (**GPIO 0, 3, 45, 46**), nativnímu USB (**GPIO 19–20**) i UART0 (**GPIO 43–44**).

### Displej 3,5" ILI9488 + Dotyk XPT2046 (sdílená sběrnice FSPI)
| Pin na displeji / dotyku | ESP32-S3 | Poznámka |
| :--- | :---: | :--- |
| **VCC** | **3V3** *(nebo 5V dle desky)* | Napájení displeje |
| **GND** | **GND** | Společná zem |
| **SCK** + **T_CLK** | **GPIO 12** | Nativní FSPI CLK (propojit displej i dotyk) |
| **SDI (MOSI)** + **T_DIN** | **GPIO 11** | Nativní FSPI MOSI (propojit displej i dotyk) |
| **T_DO (MISO dotyku)** | **GPIO 13** | **Pouze `T_DO`!** Pin `SDO (MISO)` displeje ILI9488 **nezapojovat** |
| **CS** (displej) | **GPIO 10** | Chip Select displeje |
| **DC (RS)** | **GPIO 9** | Data / Command |
| **RESET (RST)** | **GPIO 8** | Reset displeje |
| **LED (BL)** | **GPIO 7** | Podsvícení displeje |
| **T_CS** (dotyk) | **GPIO 14** | Chip Select dotyku XPT2046 |

### I2S Audio zesilovač MAX98357A
| Pin na MAX98357A | ESP32-S3 | Poznámka |
| :--- | :---: | :--- |
| **VIN** | **5V** | Doporučeno 5 V (rozsah 2,5–5,5 V) |
| **GND** | **GND** | Společná zem |
| **DIN** | **GPIO 16** | `I2S_DOUT` – audio data |
| **BCLK** | **GPIO 17** | `I2S_BCLK` – bitový takt |
| **LRC** | **GPIO 18** | `I2S_LRC` – výběr kanálu (WS) |

> **Pozor u ESP32-S3 N16R8:** Piny **GPIO 33 až 37** jsou interně vyhrazeny pro Octal PSRAM a nesmí se použít.

---

## Sestavení a nahrání (PlatformIO)

1. Zkopírujte šablonu přihlašovacích údajů a doplňte své Wi-Fi údaje:
   ```bash
   cp include/secrets.example.h include/secrets.h
   ```
2. V `platformio.ini` případně upravte `upload_port` podle vašeho COM portu.
3. Zkompilujte a nahrajte firmware:
   ```bash
   pio run -t upload
   ```

---

## Technické poznámky k ESP32-S3
- **TFT_eSPI:** V `platformio.ini` je zapnut příznak `-D USE_FSPI_PORT=1`, který obchází chybu adresování SPI2 registrů v `TFT_eSPI` 2.5.43 na ESP32-S3.
- **ESP32-audioI2S (lokální úpravy v `lib/ESP32-audioI2S`):**
  - Vynulování `m_filterBuff` v konstruktoru `Audio` a v `setDefaults()` (opravuje tichý/poškozený IIR výstup po alokaci na haldě ESP32-S3).
  - Pre-buffering 48 KB při dostupné PSRAM + underrun protection v `processWebStream()` / `processWebFile()`.
