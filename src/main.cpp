#include <Arduino.h>
#include <ArduinoOTA.h>
#include <Audio.h>
#include <Preferences.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <XPT2046_Touchscreen.h>
#include <lvgl.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <esp_task_wdt.h>
#include <esp_system.h>
#include <soc/gpio_reg.h>
#include <soc/gpio_sig_map.h>

// ============================================================================
// --- Wi-Fi Nastavení (načítá se z lokálního include/secrets.h) ---
// ============================================================================
#include "secrets.h"
const char *ssid = WIFI_SSID;
const char *password = WIFI_PASSWORD;

// ============================================================================
// --- Piny a Hardware (ESP32-S3 N16R8 - 16 MB Flash, 8 MB Octal PSRAM) ---
// ============================================================================
#define TOUCH_CS 14
// SPI piny displeje jsou definovány v platformio.ini (FSPI: SCK=12, MOSI=11, MISO=13, CS=10, DC=9, RST=8, BL=7)
// POZOR: Fyzický pin MISO (SDO) na displeji ILI9488 NEZAPOJOVAT, aby neblokoval dotyk XPT2046!
// POZOR: Piny GPIO 33 až 37 jsou interně vyhrazeny pro Octal PSRAM (N16R8) a nesmí se použít!
#define I2S_BCLK 17
#define I2S_LRC  18
#define I2S_DOUT 16

static const int kAudioRamBufSize   = 28000;
static const int kAudioPsramBufSize = 1024 * 1024; // 1 MB PSRAM audio buffer (~65 s při 128 kbps)

XPT2046_Touchscreen ts(TOUCH_CS);
TFT_eSPI tft = TFT_eSPI();
WebServer server(80);

// ============================================================================
// --- Displej a LVGL Buffery ---
// ============================================================================
static const uint16_t screenWidth = 480;  // ILI9488 orientace na šířku (landscape)
static const uint16_t screenHeight = 320;
static lv_disp_draw_buf_t draw_buf;
static lv_color_t *buf = nullptr;

// Komponenty GUI
lv_obj_t *label_station = nullptr;
lv_obj_t *label_song = nullptr;
lv_obj_t *slider_vol = nullptr;
lv_obj_t *wifiBars[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
lv_obj_t *label_wifi_rssi = nullptr;

// Externí fonty s českou diakritikou
extern "C" {
  extern lv_font_t font_cz_32;
  extern lv_font_t font_cz_24;
}

// ============================================================================
// --- Seznam Stanic a Nastavení Audia ---
// ============================================================================
const int totalStations = 12;
const char *stations[totalStations] = {
    "http://icecast8.play.cz/cro1-128.mp3",         // 1. Český rozhlas Radiožurnál
    "http://icecast8.play.cz/cro2-128.mp3",         // 2. Český rozhlas Dvojka
    "http://ice.actve.net/fm-evropa2-128",          // 3. Evropa 2
    "http://ice.actve.net/fm-frekvence1-128",       // 4. Frekvence 1
    "http://ice.radia.cz/blanikfm128.mp3",          // 5. Rádio Blaník (platný 128k přímý stream)
    "http://stream.sepia.sk:8000/impuls128.mp3",    // 6. Rádio Impuls (platný 128k přímý stream)
    "http://icecast4.play.cz/kiss128.mp3",          // 7. Rádio Kiss (přímý 128k stream)
    "http://ice.abradio.cz/fajn128.mp3",            // 8. Fajn Rádio
    "http://icecast2.play.cz/radiobeat128.mp3",     // 9. Rádio Beat
    "http://icecast4.play.cz/country128.mp3",       // 10. Country Rádio
    "http://icecast8.play.cz/color128.mp3",         // 11. Color Music Radio
    "http://icecast6.play.cz/radio1-128.mp3"        // 12. Rádio 1
};

const char *stationNames[totalStations] = {
    "Radiozurnal",  "Dvojka",        "Evropa 2",    "Frekvence 1",
    "Radio Blanik", "Impuls",        "Kiss",        "Fajn Radio",
    "Radio Beat",   "Country Radio", "Color Music", "Radio 1"
};

const int kVolumeRangeMax = 5;
const int kDefaultStation = 9; // Rádio Country / Beat
const int kDefaultVolume = 3;

int currentStation = kDefaultStation;
int currentVolume = kDefaultVolume;
Preferences preferences;

// ============================================================================
// --- Diagnostický Kruhový Log Buffer v Paměti RAM ---
// ============================================================================
#define LOG_BUFFER_LINES 35
#define LOG_LINE_MAX_LEN 80
char logBuffer[LOG_BUFFER_LINES][LOG_LINE_MAX_LEN];
int logHead = 0;
int logCount = 0;
SemaphoreHandle_t logMutex = NULL;

void addLog(const char *msg) {
  if (!msg) return;
  Serial.println(msg);
  if (logMutex && xSemaphoreTake(logMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    unsigned long ms = millis();
    snprintf(logBuffer[logHead], LOG_LINE_MAX_LEN, "[%5lu s] %s", ms / 1000, msg);
    logHead = (logHead + 1) % LOG_BUFFER_LINES;
    if (logCount < LOG_BUFFER_LINES) logCount++;
    xSemaphoreGive(logMutex);
  }
}

void addLogF(const char *format, ...) {
  char buf[LOG_LINE_MAX_LEN];
  va_list args;
  va_start(args, format);
  vsnprintf(buf, sizeof(buf), format, args);
  va_end(args);
  addLog(buf);
}

// ============================================================================
// --- Bezpečná Meziprocesorová Komunikace (Core 0 <-> Core 1) ---
// ============================================================================
Audio *audio = nullptr;
TaskHandle_t TaskAudio = NULL;

// Povelové příznaky z Core 1 (UI) do Core 0 (Audio)
volatile bool changeStationRequested = false;
volatile bool requestVolumeChange = false;
volatile int nextVolume = kDefaultVolume;

// Zpětné zprávy z Core 0 (Audio) do Core 1 (UI)
// KRITICKÉ: LVGL není thread-safe! Zprávy se pouze zkopírují do bufferu
// a grafika je zpracuje ve své vlastní smyčce na Core 1.
char incomingTitleRaw[128] = "";
char cleanTitleBuffer[128] = "";
volatile bool newTitleAvailable = false;
volatile bool streamStoppedUnexpectedly = false;

// Stavové proměnné pro audio a diagnostiku
volatile bool isConnecting = false;
volatile unsigned long connectStartTime = 0;
volatile int reconnectAttempts = 0;
volatile uint32_t audioBufferFilledBytes = 0;
volatile uint32_t audioBufferTotalBytes = 0;
volatile bool audioIsRunning = false;
volatile bool i2sPinoutOk = false;
volatile uint32_t i2sSampleCount = 0;
volatile uint32_t i2sNonZeroCount = 0;
volatile int16_t i2sPeakL = 0;
volatile int16_t i2sPeakR = 0;
volatile int16_t rawPeakL = 0;
volatile int16_t rawPeakR = 0;

// Diagnostika dotyku pro HTTP endpoint
volatile int touchRawX = 0;
volatile int touchRawY = 0;
volatile int touchRawZ = 0;
volatile bool touchPressed = false;

// Časovače pro neblokující úlohy
unsigned long lastWifiCheck = 0;
unsigned long lastStreamRecoveryCheck = 0;
bool radioShouldBePlaying = false;

// ============================================================================
// --- Bezpečné Odstranění Diakritiky (Bez alokace paměti na haldě) ---
// ============================================================================
void removeDiacriticsSafe(const char *in, char *out, size_t maxLen) {
  if (!in || !out || maxLen == 0) return;
  size_t inIdx = 0;
  size_t outIdx = 0;
  size_t inLen = strlen(in);

  while (inIdx < inLen && outIdx < maxLen - 1) {
    unsigned char c = (unsigned char)in[inIdx];
    if (c < 128) {
      out[outIdx++] = (char)c;
      inIdx++;
      continue;
    }

    // Vícebajtové UTF-8 české znaky s ochranou přetečení pole
    if (c == 0xC3 && (inIdx + 1) < inLen) {
      inIdx++;
      unsigned char c2 = (unsigned char)in[inIdx];
      if (c2 == 0xA1 || c2 == 0x81) out[outIdx++] = 'a';
      else if (c2 == 0xA9 || c2 == 0x89) out[outIdx++] = 'e';
      else if (c2 == 0xAD || c2 == 0x8D) out[outIdx++] = 'i';
      else if (c2 == 0xB3 || c2 == 0x93) out[outIdx++] = 'o';
      else if (c2 == 0xBA || c2 == 0x9A) out[outIdx++] = 'u';
      else if (c2 == 0xBD || c2 == 0x9D) out[outIdx++] = 'y';
      else out[outIdx++] = ' ';
      inIdx++;
    } else if (c == 0xC4 && (inIdx + 1) < inLen) {
      inIdx++;
      unsigned char c2 = (unsigned char)in[inIdx];
      if (c2 == 0x8D || c2 == 0x8C) out[outIdx++] = 'c';
      else if (c2 == 0x8F || c2 == 0x8E) out[outIdx++] = 'd';
      else if (c2 == 0x9B || c2 == 0x9A) out[outIdx++] = 'e';
      else out[outIdx++] = ' ';
      inIdx++;
    } else if (c == 0xC5 && (inIdx + 1) < inLen) {
      inIdx++;
      unsigned char c2 = (unsigned char)in[inIdx];
      if (c2 == 0x88 || c2 == 0x87) out[outIdx++] = 'n';
      else if (c2 == 0x99 || c2 == 0x98) out[outIdx++] = 'r';
      else if (c2 == 0xA1 || c2 == 0xA0) out[outIdx++] = 's';
      else if (c2 == 0xA5 || c2 == 0xA4) out[outIdx++] = 't';
      else if (c2 == 0xBE || c2 == 0xBD) out[outIdx++] = 'z';
      else if (c2 == 0xAF || c2 == 0xAE) out[outIdx++] = 'u';
      else out[outIdx++] = ' ';
      inIdx++;
    } else {
      inIdx++; // Přeskočíme nepodporovaný vícebajtový znak
    }
  }
  out[outIdx] = '\0';
}

// ============================================================================
// --- Práce s Pamětí NVS (Ukládání stavu bez blokování CPU) ---
// ============================================================================
void loadPersistentState() {
  preferences.begin("radio_state", true); // Režim pouze pro čtení (šetří čas i flash)
  currentStation = preferences.getInt("station", kDefaultStation);
  if (currentStation < 0 || currentStation >= totalStations) {
    currentStation = kDefaultStation;
  }

  currentVolume = preferences.getInt("volume", kDefaultVolume);
  if (currentVolume < 0 || currentVolume > kVolumeRangeMax) {
    currentVolume = kDefaultVolume;
  }
  nextVolume = currentVolume;
  preferences.end();
  Serial.printf("Nacten stav z NVS: Stanice=%d (%s), Hlasitost=%d\n",
                currentStation, stationNames[currentStation], currentVolume);
}

void savePersistentState() {
  preferences.begin("radio_state", false);
  preferences.putInt("station", currentStation);
  preferences.putInt("volume", currentVolume);
  preferences.end();
  Serial.printf("Ulozen stav do NVS: Stanice=%d, Hlasitost=%d\n",
                currentStation, currentVolume);
}

// ============================================================================
// --- Diagnostika zamrzání a Watchdog ---
// ============================================================================
const uint32_t kWdtTimeoutSec = 20;       // loop() i audioTask musí krmit WDT
const uint32_t kLowHeapLimit = 10000;     // volná halda pod limitem...
const uint32_t kLowHeapRestartMs = 15000; // ...po tuto dobu => řízený restart
volatile uint32_t audioTaskBeat = 0;      // počítadlo průchodů audioTask
volatile uint32_t audioTaskLastBeatMs = 0;
String lastResetInfo = "";

const char *resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_SW: return "SW_RESTART";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "OTHER_WDT";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    default: return "UNKNOWN";
  }
}

// Důvod restartu vyvolaného softwarem uložíme do NVS, aby byl vidět po startu
void restartWithReason(const char *reason) {
  Serial.printf("RESTART: %s\n", reason);
  preferences.begin("radio_state", false);
  preferences.putString("rstWhy", reason);
  preferences.end();
  delay(100);
  ESP.restart();
}

void printHeartbeat() {
  Serial.printf("HB up=%lus heap=%u min=%u maxBlk=%u psram=%u/%u rssi=%d buf=%u/%u run=%d audioBeat=%u audioStackMin=%u\n",
                millis() / 1000, ESP.getFreeHeap(), ESP.getMinFreeHeap(),
                ESP.getMaxAllocHeap(), (unsigned)ESP.getFreePsram(), (unsigned)ESP.getPsramSize(),
                WiFi.RSSI(), (unsigned)audioBufferFilledBytes, (unsigned)audioBufferTotalBytes,
                (int)audioIsRunning, (unsigned)audioTaskBeat,
                TaskAudio ? (unsigned)uxTaskGetStackHighWaterMark(TaskAudio) : 0u);
}

// ============================================================================
// --- FreeRTOS Audio Task (Core 0 - Samostatné Vlákno pro Zvuk) ---
// ============================================================================
void audioTask(void *pvParameters) {
  addLog("AudioTask spusten na Core 0.");
  esp_task_wdt_add(NULL);
  static unsigned long stoppedTime = 0;
  while (1) {
    esp_task_wdt_reset();
    audioTaskBeat++;
    audioTaskLastBeatMs = millis();

    // 1. Zpracování požadavku na přepnutí stanice
    if (changeStationRequested) {
      audio->stopSong();
      addLogF("AudioTask: Pripajim ke stanici %d: %s", currentStation, stationNames[currentStation]);
      audio->connecttohost(stations[currentStation]);
      changeStationRequested = false;
      radioShouldBePlaying = true;
      isConnecting = true;
      connectStartTime = millis();
      streamStoppedUnexpectedly = false;
    }

    // 2. Zpracování změny hlasitosti (mapování UI 0..5 na HW 0..21)
    if (requestVolumeChange) {
      const uint8_t volMap[6] = {0, 6, 10, 14, 18, 21};
      uint8_t hwVol = (nextVolume >= 0 && nextVolume <= 5) ? volMap[nextVolume] : 14;
      audio->setVolume(hwVol);
      currentVolume = nextVolume;
      requestVolumeChange = false;
      addLogF("AudioTask: Hlasitost UI=%d (HW=%d)", currentVolume, hwVol);
    }

    // 3. Obsluha audio streamu
    audio->loop();

    // Uložíme aktuální diagnostické informace
    audioIsRunning = audio->isRunning();
    audioBufferFilledBytes = audio->inBufferFilled();
    audioBufferTotalBytes = audioBufferFilledBytes + audio->inBufferFree();

    // 4. Detekce stavu připojení a nečekaného zastavení streamu
    if (isConnecting) {
      stoppedTime = 0;
      if (audioIsRunning && audioBufferFilledBytes >= 1600) {
        isConnecting = false;
        reconnectAttempts = 0;
        addLogF("AudioTask: Stream bezi (buffer: %u B)", (unsigned int)audioBufferFilledBytes);
      } else if (millis() - connectStartTime > 15000 && !audioIsRunning) {
        isConnecting = false;
        addLog("AudioTask: Timeout pripojovani ke streamu!");
        streamStoppedUnexpectedly = true;
      }
    } else if (radioShouldBePlaying && !audioIsRunning && !changeStationRequested) {
      if (stoppedTime == 0) stoppedTime = millis();
      if (millis() - stoppedTime > 6000) {
        stoppedTime = 0;
        streamStoppedUnexpectedly = true;
      }
    } else {
      stoppedTime = 0;
    }

    // 5. Uvolnění CPU pro Wi-Fi stack a Task Watchdog (IDLE0) na Core 0:
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

// ============================================================================
// --- Callbacks z Knihovny ESP32-audioI2S (Běží v kontextu Core 0!) ---
// ============================================================================
void audio_info(const char *info) {
  if (!info) return;
  addLogF("INFO: %s", info);
}

void audio_error(const char *info) {
  if (!info) return;
  addLogF("ERROR: %s", info);
}

void audio_showstation(const char *info) {
  if (!info || strlen(info) == 0) return;
  addLogF("STANICE: %s", info);
}

void audio_showstreamtitle(const char *info) {
  if (!info || strlen(info) == 0) return;
  addLogF("TITLE: %s", info);

  // Bezpečně zkopírujeme do mezipaměti a nastavíme flag pro Core 1
  strncpy(incomingTitleRaw, info, sizeof(incomingTitleRaw) - 1);
  incomingTitleRaw[sizeof(incomingTitleRaw) - 1] = '\0';
  newTitleAvailable = true;
}

void audio_eof_mp3(const char *info) {
  addLogF("EOF MP3: %s", info ? info : "");
}

void audio_process_extern(int16_t *buff, uint16_t len, bool *continueI2S) {
  *continueI2S = true;
  if (!buff) return;
  for (uint16_t i = 0; i < len; i++) {
    int16_t l = buff[i * 2];
    int16_t r = buff[i * 2 + 1];
    int16_t al = (l < 0) ? (l == -32768 ? 32767 : -l) : l;
    int16_t ar = (r < 0) ? (r == -32768 ? 32767 : -r) : r;
    if (al > rawPeakL) rawPeakL = al;
    if (ar > rawPeakR) rawPeakR = ar;
  }
}

void audio_process_i2s(uint32_t *sample, bool *continueI2S) {
  *continueI2S = true;
  if (!sample) return;
  uint32_t s = *sample;
  int16_t l = (int16_t)(s >> 16);
  int16_t r = (int16_t)(s & 0xFFFF);
  int16_t al = (l < 0) ? (l == -32768 ? 32767 : -l) : l;
  int16_t ar = (r < 0) ? (r == -32768 ? 32767 : -r) : r;
  i2sSampleCount++;
  if (al > 0 || ar > 0) i2sNonZeroCount++;
  if (al > i2sPeakL) i2sPeakL = al;
  if (ar > i2sPeakR) i2sPeakR = ar;
}

// ============================================================================
// --- Ovladače Displeje a Dotyku pro LVGL ---
// ============================================================================
void my_disp_flush(lv_disp_drv_t *disp_drv, const lv_area_t *area, lv_color_t *color_p) {
  uint32_t w = (area->x2 - area->x1 + 1);
  uint32_t h = (area->y2 - area->y1 + 1);

  tft.startWrite();
  tft.setAddrWindow(area->x1, area->y1, w, h);
  tft.pushColors((uint16_t *)&color_p->full, w * h, true);
  tft.endWrite();

  lv_disp_flush_ready(disp_drv);
}

void my_touch_read(lv_indev_drv_t *indev_drv, lv_indev_data_t *data) {
  if (ts.touched()) {
    TS_Point p = ts.getPoint();
    data->state = LV_INDEV_STATE_PR;
    data->point.x = map(p.x, 3800, 200, 0, screenWidth);
    data->point.y = map(p.y, 3800, 200, 0, screenHeight);

    touchRawX = p.x;
    touchRawY = p.y;
    touchRawZ = p.z;
    touchPressed = true;
  } else {
    touchPressed = false;
    data->state = LV_INDEV_STATE_REL;
  }
}

// ============================================================================
// --- UI Logika a Události Tlačítek ---
// ============================================================================
void triggerStationChange() {
  reconnectAttempts = 0;
  if (label_song) {
    lv_label_set_text(label_song, "Pripravuji stream...");
  }
  if (label_station) {
    lv_label_set_text(label_station, stationNames[currentStation]);
  }
  
  if (slider_vol) {
    nextVolume = lv_slider_get_value(slider_vol);
  }
  requestVolumeChange = true;
  changeStationRequested = true;
  
  // Uložíme volbu stanice do paměti
  savePersistentState();
}

static void btn_prev_event_cb(lv_event_t *e) {
  if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
    currentStation--;
    if (currentStation < 0) currentStation = totalStations - 1;
    triggerStationChange();
  }
}

static void btn_next_event_cb(lv_event_t *e) {
  if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
    currentStation++;
    if (currentStation >= totalStations) currentStation = 0;
    triggerStationChange();
  }
}

static void slider_event_cb(lv_event_t *e) {
  lv_event_code_t code = lv_event_get_code(e);
  if (code == LV_EVENT_VALUE_CHANGED) {
    lv_obj_t *slider = lv_event_get_target(e);
    nextVolume = lv_slider_get_value(slider);
    requestVolumeChange = true;
  } else if (code == LV_EVENT_RELEASED) {
    // Do paměti Flash (NVS) zapisujeme AŽ PO uvolnění prstu!
    // To zabrání zásekům audia a blokování CPU během tažení po slideru.
    currentVolume = nextVolume;
    savePersistentState();
  }
}

void updateWifiIndicator() {
  if (!label_wifi_rssi) return;

  if (WiFi.status() != WL_CONNECTED) {
    lv_label_set_text(label_wifi_rssi, "WiFi");
    for (lv_obj_t *bar : wifiBars) {
      lv_obj_set_style_bg_color(bar, lv_color_hex(0x666666), LV_PART_MAIN);
    }
    return;
  }

  int rssi = WiFi.RSSI();
  int activeBars = (rssi >= -60) ? 5 : (rssi >= -70) ? 4 : (rssi >= -78) ? 3 : (rssi >= -86) ? 2 : 1;
  lv_color_t qualityColor = (activeBars >= 4) ? lv_color_hex(0x4CAF50)
                              : (activeBars == 3) ? lv_color_hex(0xFFC107)
                                                  : lv_color_hex(0xF44336);
  for (int i = 0; i < 5; i++) {
    lv_obj_set_style_bg_color(wifiBars[i],
                              (i < activeBars) ? qualityColor : lv_color_hex(0x444444),
                              LV_PART_MAIN);
  }

  char rssiText[12];
  snprintf(rssiText, sizeof(rssiText), "%d dBm", rssi);
  lv_label_set_text(label_wifi_rssi, rssiText);
}

// ============================================================================
// --- Tvorba Grafického Rozhraní (LVGL UI) ---
// ============================================================================
void build_ui() {
  lv_theme_t *th = lv_theme_default_init(NULL, lv_color_hex(0x48CAE4),
                                         lv_color_hex(0x0096C7), true,
                                         LV_FONT_DEFAULT);
  lv_disp_get_default()->theme = th;

  lv_obj_t *scr = lv_scr_act();
  lv_obj_set_style_bg_color(scr, lv_color_hex(0x121212), LV_PART_MAIN);

  lv_obj_t *wifi_indicator = lv_obj_create(scr);
  lv_obj_set_size(wifi_indicator, 82, 20);
  lv_obj_align(wifi_indicator, LV_ALIGN_TOP_RIGHT, -8, 1);
  lv_obj_set_style_bg_opa(wifi_indicator, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(wifi_indicator, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(wifi_indicator, 0, LV_PART_MAIN);
  lv_obj_clear_flag(wifi_indicator, LV_OBJ_FLAG_SCROLLABLE);

  const int bar_heights[5] = {5, 8, 11, 14, 17};
  for (int i = 0; i < 5; i++) {
    wifiBars[i] = lv_obj_create(wifi_indicator);
    lv_obj_set_size(wifiBars[i], 4, bar_heights[i]);
    lv_obj_align(wifiBars[i], LV_ALIGN_BOTTOM_LEFT, i * 6, 0);
    lv_obj_set_style_bg_color(wifiBars[i], lv_color_hex(0x444444), LV_PART_MAIN);
    lv_obj_set_style_border_width(wifiBars[i], 0, LV_PART_MAIN);
    lv_obj_set_style_radius(wifiBars[i], 1, LV_PART_MAIN);
    lv_obj_set_style_pad_all(wifiBars[i], 0, LV_PART_MAIN);
  }

  label_wifi_rssi = lv_label_create(wifi_indicator);
  lv_obj_set_width(label_wifi_rssi, 46);
  lv_obj_set_style_text_font(label_wifi_rssi, &lv_font_montserrat_14, LV_PART_MAIN);
  lv_obj_set_style_text_color(label_wifi_rssi, lv_color_hex(0xBDBDBD), LV_PART_MAIN);
  lv_label_set_text(label_wifi_rssi, "WiFi");
  lv_obj_align(label_wifi_rssi, LV_ALIGN_RIGHT_MID, 0, 0);

  // Horní Karta: Informace o stanici a skladbě
  lv_obj_t *card = lv_obj_create(scr);
  lv_obj_set_size(card, 440, 140);
  lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 20);
  lv_obj_set_style_bg_color(card, lv_color_hex(0x212121), LV_PART_MAIN);
  lv_obj_set_style_border_width(card, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(card, 16, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(card, 40, LV_PART_MAIN);
  lv_obj_set_style_shadow_color(card, lv_color_hex(0x000000), LV_PART_MAIN);
  lv_obj_set_style_shadow_opa(card, LV_OPA_60, LV_PART_MAIN);

  // Logo box (světle modrý čtverec s ikonou audia)
  lv_obj_t *logo_box = lv_obj_create(card);
  lv_obj_set_size(logo_box, 100, 100);
  lv_obj_align(logo_box, LV_ALIGN_LEFT_MID, 5, 0);
  lv_obj_set_style_bg_color(logo_box, lv_color_hex(0x48CAE4), LV_PART_MAIN);
  lv_obj_set_style_bg_grad_color(logo_box, lv_color_hex(0x0096C7), LV_PART_MAIN);
  lv_obj_set_style_bg_grad_dir(logo_box, LV_GRAD_DIR_VER, LV_PART_MAIN);
  lv_obj_set_style_border_width(logo_box, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(logo_box, 15, LV_PART_MAIN);

  lv_obj_t *logo_icon = lv_label_create(logo_box);
  lv_label_set_text(logo_icon, LV_SYMBOL_AUDIO);
  lv_obj_set_style_text_font(logo_icon, &lv_font_montserrat_32, LV_PART_MAIN);
  lv_obj_align(logo_icon, LV_ALIGN_CENTER, 0, 0);

  // Popisek: Název aktuální stanice
  label_station = lv_label_create(card);
  lv_label_set_text(label_station, stationNames[currentStation]);
  lv_obj_set_style_text_font(label_station, &font_cz_32, LV_PART_MAIN);
  lv_obj_align(label_station, LV_ALIGN_LEFT_MID, 130, -20);
  lv_obj_set_style_text_color(label_station, lv_color_hex(0xffffff), LV_PART_MAIN);

  // Popisek: Scrollovací název skladby / stream info
  label_song = lv_label_create(card);
  lv_label_set_long_mode(label_song, LV_LABEL_LONG_SCROLL_CIRCULAR);
  lv_obj_set_width(label_song, 260);
  lv_label_set_text(label_song, "Pripojuji k siti...");
  lv_obj_set_style_text_color(label_song, lv_color_hex(0x90E0EF), LV_PART_MAIN);
  lv_obj_set_style_text_font(label_song, &font_cz_24, LV_PART_MAIN);
  lv_obj_align(label_song, LV_ALIGN_LEFT_MID, 130, 25);

  // Spodní Panel: Ovládací tlačítka a hlasitost
  lv_obj_t *control_card = lv_obj_create(scr);
  lv_obj_set_size(control_card, 440, 110);
  lv_obj_align(control_card, LV_ALIGN_BOTTOM_MID, 0, -20);
  lv_obj_set_style_bg_color(control_card, lv_color_hex(0x212121), LV_PART_MAIN);
  lv_obj_set_style_border_width(control_card, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(control_card, 16, LV_PART_MAIN);

  // Tlačítko Předchozí Stanice (PREV)
  lv_obj_t *btn_prev = lv_btn_create(control_card);
  lv_obj_set_size(btn_prev, 70, 70);
  lv_obj_align(btn_prev, LV_ALIGN_LEFT_MID, 10, 0);
  lv_obj_set_style_radius(btn_prev, 35, LV_PART_MAIN);
  lv_obj_add_event_cb(btn_prev, btn_prev_event_cb, LV_EVENT_ALL, NULL);
  lv_obj_t *label_prev = lv_label_create(btn_prev);
  lv_label_set_text(label_prev, LV_SYMBOL_PREV);
  lv_obj_align(label_prev, LV_ALIGN_CENTER, 0, 0);

  // Tlačítko Další Stanice (NEXT)
  lv_obj_t *btn_next = lv_btn_create(control_card);
  lv_obj_set_size(btn_next, 70, 70);
  lv_obj_align(btn_next, LV_ALIGN_LEFT_MID, 100, 0);
  lv_obj_set_style_radius(btn_next, 35, LV_PART_MAIN);
  lv_obj_add_event_cb(btn_next, btn_next_event_cb, LV_EVENT_ALL, NULL);
  lv_obj_t *label_next = lv_label_create(btn_next);
  lv_label_set_text(label_next, LV_SYMBOL_NEXT);
  lv_obj_align(label_next, LV_ALIGN_CENTER, 0, 0);

  // Ikona Hlasitosti
  lv_obj_t *vol_icon = lv_label_create(control_card);
  lv_label_set_text(vol_icon, LV_SYMBOL_VOLUME_MAX);
  lv_obj_align(vol_icon, LV_ALIGN_RIGHT_MID, -210, 0);

  // Posuvník Hlasitosti (Slider)
  slider_vol = lv_slider_create(control_card);
  lv_obj_set_size(slider_vol, 160, 15);
  lv_obj_align(slider_vol, LV_ALIGN_RIGHT_MID, -20, 0);
  lv_slider_set_range(slider_vol, 0, kVolumeRangeMax);
  lv_slider_set_value(slider_vol, currentVolume, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(slider_vol, lv_color_hex(0x48CAE4), LV_PART_KNOB);
  lv_obj_add_event_cb(slider_vol, slider_event_cb, LV_EVENT_ALL, NULL);
}



// ============================================================================
// --- Web Dashboard (HTML v paměti Flash - PROGMEM) ---
// ============================================================================
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="cs">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>ESP32 Rádio Ovládání</title>
<style>
body { font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, sans-serif; background: #121212; color: #eee; margin: 0; padding: 15px; }
.card { background: #1e1e1e; border-radius: 12px; padding: 16px; margin-bottom: 16px; box-shadow: 0 4px 12px rgba(0,0,0,0.5); }
h1 { font-size: 1.4rem; color: #48CAE4; margin: 0 0 10px 0; }
h2 { font-size: 1.1rem; color: #90E0EF; margin: 0 0 8px 0; }
.now-playing { font-size: 1.6rem; font-weight: bold; color: #fff; }
.song-title { font-size: 1.1rem; color: #48CAE4; margin: 6px 0 12px 0; min-height: 1.4em; }
.btn-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(130px, 1fr)); gap: 8px; margin: 10px 0; }
button { background: #0077b6; color: #fff; border: none; padding: 10px 12px; border-radius: 8px; font-size: 0.95rem; cursor: pointer; transition: 0.2s; }
button:hover { background: #0096c7; }
button.active { background: #48CAE4; color: #000; font-weight: bold; }
.controls { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; margin: 10px 0; }
.vol-btn { width: 40px; height: 40px; font-size: 1.05rem; font-weight: bold; }
.meter { background: #333; border-radius: 6px; height: 16px; overflow: hidden; margin: 8px 0; }
.meter-fill { background: #00b4d8; height: 100%; width: 0%; transition: width 0.3s; }
.stats { display: flex; flex-wrap: wrap; gap: 15px; font-size: 0.85rem; color: #aaa; }
.stat-item b { color: #fff; }
#logBox { background: #0a0a0a; color: #00ff88; font-family: monospace; font-size: 0.78rem; padding: 10px; border-radius: 6px; height: 220px; overflow-y: scroll; white-space: pre-wrap; word-break: break-all; }
</style>
</head>
<body>
<div class="card">
  <h1>📻 ESP32 LVGL Rádio</h1>
  <div class="now-playing" id="stationName">Načítání...</div>
  <div class="song-title" id="songTitle">Připojuji...</div>
  <div>Buffer naplněn: <b id="bufInfo">0 B</b></div>
  <div class="meter"><div class="meter-fill" id="bufBar"></div></div>
  <div class="controls">
    <button onclick="fetch('/prev').then(update)">⏮ Předchozí</button>
    <button onclick="fetch('/next').then(update)">Další ⏭</button>
    <span style="margin-left:10px;">Hlasitost:</span>
    <button class="vol-btn" onclick="setVol(0)">0</button>
    <button class="vol-btn" onclick="setVol(1)">1</button>
    <button class="vol-btn" onclick="setVol(2)">2</button>
    <button class="vol-btn" onclick="setVol(3)">3</button>
    <button class="vol-btn" onclick="setVol(4)">4</button>
    <button class="vol-btn" onclick="setVol(5)">5</button>
  </div>
</div>
<div class="card">
  <h2>Stanice</h2>
  <div class="btn-grid" id="stationGrid"></div>
</div>
<div class="card">
  <h2>Systém & Diagnostika</h2>
  <div class="stats">
    <div class="stat-item">Stav: <b id="stState">-</b></div>
    <div class="stat-item">Free RAM: <b id="stHeap">-</b></div>
    <div class="stat-item">Free PSRAM: <b id="stPsram">-</b></div>
    <div class="stat-item">Wi-Fi RSSI: <b id="stRssi">-</b></div>
    <div class="stat-item">Uptime: <b id="stUptime">-</b></div>
    <div class="stat-item">Znovupřipojení: <b id="stRec">-</b></div>
  </div>
  <div style="margin-top:12px;">
    <b>Živý záznam (Log):</b>
    <button style="float:right; padding:4px 8px; font-size:0.8rem;" onclick="fetch('/log/clear')">Vymazat</button>
    <div style="clear:both; margin-bottom:6px;"></div>
    <div id="logBox">Načítám log...</div>
  </div>
</div>
<script>
const stations = ["Radiožurnál","Dvojka","Evropa 2","Frekvence 1","Rádio Blaník","Impuls","Kiss","Fajn Rádio","Rádio Beat","Country Rádio","Color Music","Rádio 1"];
function buildGrid() {
  const g = document.getElementById('stationGrid');
  g.innerHTML = '';
  stations.forEach((st, idx) => {
    const b = document.createElement('button');
    b.innerText = (idx+1) + ". " + st;
    b.id = 'btnSt' + idx;
    b.onclick = () => { fetch('/play?station=' + idx).then(update); };
    g.appendChild(b);
  });
}
function setVol(v) { fetch('/volume?val=' + v).then(update); }
let updatingStatus = false;
function update() {
  if (updatingStatus) return;
  updatingStatus = true;
  fetch('/status').then(r => r.json()).then(d => {
    document.getElementById('stationName').innerText = (d.station + 1) + ". " + d.stationName;
    document.getElementById('songTitle').innerText = d.streamTitle || '(Žádný název skladby)';
    const pct = d.bufferSize > 0 ? Math.min(100, Math.round((d.inBufferFilled / d.bufferSize) * 100)) : 0;
    document.getElementById('bufBar').style.width = pct + '%';
    document.getElementById('bufInfo').innerText = (d.inBufferFilled / 1024).toFixed(1) + ' / ' + Math.round(d.bufferSize / 1024) + ' KB (' + pct + '%)';
    document.getElementById('stState').innerText = d.isConnecting ? 'Připojuji...' : (d.isRunning ? 'Hraje' : 'Zastaveno');
    document.getElementById('stHeap').innerText = Math.round(d.freeHeap / 1024) + ' KB';
    document.getElementById('stPsram').innerText = d.psramSize > 0 ? (Math.round(d.freePsram / 1024) + ' / ' + Math.round(d.psramSize / 1024) + ' KB') : 'N/A';
    document.getElementById('stRssi').innerText = d.wifiRssi + ' dBm';
    const upM = Math.floor(d.uptimeSec / 60); const upS = d.uptimeSec % 60;
    document.getElementById('stUptime').innerText = upM + 'm ' + upS + 's';
    document.getElementById('stRec').innerText = d.reconnectCount;
    for (let i = 0; i < stations.length; i++) {
      const b = document.getElementById('btnSt' + i);
      if (b) {
        if (i === d.station) b.classList.add('active');
        else b.classList.remove('active');
      }
    }
  }).catch(()=>{}).finally(() => { updatingStatus = false; });
}
let updatingLog = false;
function updateLog() {
  if (updatingLog) return;
  updatingLog = true;
  fetch('/log').then(r => r.text()).then(t => {
    const el = document.getElementById('logBox');
    const atBottom = (el.scrollHeight - el.scrollTop - el.clientHeight) < 40;
    el.innerText = t;
    if (atBottom) el.scrollTop = el.scrollHeight;
  }).catch(()=>{}).finally(() => { updatingLog = false; });
}
buildGrid();
update();
updateLog();
setInterval(update, 2000);
setInterval(updateLog, 5000);
</script>
</body>
</html>
)rawliteral";

// ============================================================================
// --- SETUP() ---
// ============================================================================
void setup() {
  Serial.begin(115200);
  delay(300);
  logMutex = xSemaphoreCreateMutex();
  Serial.println("\n=========================================");
  Serial.println("  ESP32-S3 N16R8 RADIO - START           ");
  Serial.println("=========================================");
  Serial.printf("Flash: %u MB | PSRAM: %s (%u KB celkem, %u KB volno)\n",
                (unsigned)(ESP.getFlashChipSize() / (1024 * 1024)),
                psramFound() ? "OK" : "NENALEZENA",
                (unsigned)(ESP.getPsramSize() / 1024),
                (unsigned)(ESP.getFreePsram() / 1024));
  {
    esp_reset_reason_t rr = esp_reset_reason();
    preferences.begin("radio_state", false);
    String why = preferences.getString("rstWhy", "");
    preferences.remove("rstWhy");
    preferences.end();
    lastResetInfo = String(resetReasonName(rr)) + (why.length() ? " (" + why + ")" : "");
    Serial.printf("RESET REASON: %s | heap=%u\n", lastResetInfo.c_str(), ESP.getFreeHeap());
  }
  // Watchdog: při zamrznutí loop() nebo audioTask => panic + backtrace + reboot
  esp_task_wdt_init(kWdtTimeoutSec, true);

  // 1. Načtení uloženého stavu z NVS paměti
  loadPersistentState();

  // 2. Alokace a inicializace I2S audio enginu (1 MB buffer v Octal PSRAM)
  Serial.printf("Inicializuji Audio I2S (PSRAM buffer %d KB, RAM fallback %d KB)...\n",
                kAudioPsramBufSize / 1024, kAudioRamBufSize / 1024);
  audio = new Audio();
  audio->setBufsize(kAudioRamBufSize, kAudioPsramBufSize);
  i2sPinoutOk = audio->setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  Serial.printf("Audio setPinout(BCLK=%d, LRC=%d, DOUT=%d) => %s\n",
                I2S_BCLK, I2S_LRC, I2S_DOUT, i2sPinoutOk ? "OK" : "FAIL");
  Serial.printf("GPIO matrix: G16(DOUT)=%lu (expect %d) | G17(BCLK)=%lu (expect %d) | G18(LRC)=%lu (expect %d) | EN=0x%08lx\n",
                (unsigned long)(REG_READ(GPIO_FUNC16_OUT_SEL_CFG_REG) & 0x1FF), I2S0O_SD_OUT_IDX,
                (unsigned long)(REG_READ(GPIO_FUNC17_OUT_SEL_CFG_REG) & 0x1FF), I2S0O_BCK_OUT_IDX,
                (unsigned long)(REG_READ(GPIO_FUNC18_OUT_SEL_CFG_REG) & 0x1FF), I2S0O_WS_OUT_IDX,
                (unsigned long)REG_READ(GPIO_ENABLE_REG));
  const uint8_t volMapInit[6] = {0, 6, 10, 14, 18, 21};
  uint8_t initialHwVol = (currentVolume >= 0 && currentVolume <= 5) ? volMapInit[currentVolume] : 14;
  audio->setVolume(initialHwVol);

  // 3. Inicializace sdílené FSPI sběrnice (SCK=12, MISO=13, MOSI=11), Touch a TFT
  pinMode(TFT_CS, OUTPUT);
  digitalWrite(TFT_CS, HIGH);
  pinMode(TOUCH_CS, OUTPUT);
  digitalWrite(TOUCH_CS, HIGH);
  SPI.begin(TFT_SCLK, TFT_MISO, TFT_MOSI, -1);

  Serial.println("Inicializuji Touch řadič...");
  ts.begin();
  ts.setRotation(3);

  Serial.println("Inicializuji TFT displej...");
  tft.begin();
  tft.setRotation(3);
  tft.fillScreen(TFT_BLACK);

  // 4. Inicializace LVGL grafického enginu
  Serial.println("Inicializuji LVGL...");
  lv_init();

  static const uint16_t lvglBufLines = 20;
  buf = (lv_color_t *)malloc(screenWidth * lvglBufLines * sizeof(lv_color_t));
  if (buf == NULL) {
    Serial.println("FATAL: Alokace LVGL draw bufferu selhala!");
    while (1) delay(1000);
  }
  lv_disp_draw_buf_init(&draw_buf, buf, NULL, screenWidth * lvglBufLines);

  static lv_disp_drv_t disp_drv;
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = screenWidth;
  disp_drv.ver_res = screenHeight;
  disp_drv.flush_cb = my_disp_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  static lv_indev_drv_t indev_drv;
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = my_touch_read;
  lv_indev_drv_register(&indev_drv);

  // 5. Sestavení GUI
  build_ui();
  lv_timer_handler();

  // 6. Připojení k Wi-Fi síti s plynulým překreslováním displeje
  Serial.printf("Pripojuji k Wi-Fi: %s\n", ssid);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(ssid, password);

  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - wifiStart < 15000)) {
    delay(20);
    lv_timer_handler();
  }

  if (WiFi.status() == WL_CONNECTED) {
    WiFi.setSleep(false);
    Serial.printf("Wi-Fi pripojeno! IP: %s\n", WiFi.localIP().toString().c_str());
    String ipMsg = WiFi.localIP().toString() + " | esp32-radio.local";
    lv_label_set_text(label_song, ipMsg.c_str());
    for (int i = 0; i < 150; i++) {
      delay(10);
      lv_timer_handler();
    }
  } else {
    Serial.println("Wi-Fi se nepodarilo pripojit, pokracuji v behu...");
    lv_label_set_text(label_song, "Chyba Wi-Fi pripojeni!");
  }

  // 7. Síťové služby: mDNS, ArduinoOTA, WebServer
  if (MDNS.begin("esp32-radio")) {
    Serial.println("mDNS spusten: esp32-radio.local");
    MDNS.addService("http", "tcp", 80);
  }

  ArduinoOTA.setHostname("ESP32-S3-LVGL-Radio");
  ArduinoOTA.onStart([]() {
    if (TaskAudio) {
      vTaskSuspend(TaskAudio);
    }
    if (audio) {
      audio->stopSong();
    }
    radioShouldBePlaying = false;
    Serial.println("OTA Update zahajen, TaskAudio pozastaven.");
  });
  ArduinoOTA.onEnd([]() {
    Serial.println("OTA Update uspesne dokoncen, restartuji...");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    if (TaskAudio) {
      vTaskResume(TaskAudio);
    }
    Serial.printf("OTA Chyba [%u]\n", error);
  });
  ArduinoOTA.begin();

  // Hlavní webové rozhraní (Dashboard)
  server.on("/", []() {
    server.send_P(200, "text/html; charset=utf-8", INDEX_HTML);
  });

  // REST API: Touch diagnostika
  server.on("/touch", []() {
    String resp = "{";
    resp += "\"pressed\":" + String(touchPressed ? "true" : "false") + ",";
    resp += "\"x\":" + String(touchRawX) + ",";
    resp += "\"y\":" + String(touchRawY) + ",";
    resp += "\"z\":" + String(touchRawZ);
    resp += "}";
    server.send(200, "application/json", resp);
  });

  // REST API: I2S diagnostika dat a pinů
  server.on("/i2s", []() {
    uint32_t samples = i2sSampleCount;
    uint32_t nonZero = i2sNonZeroCount;
    int16_t pkL = i2sPeakL;
    int16_t pkR = i2sPeakR;
    int16_t rPkL = rawPeakL;
    int16_t rPkR = rawPeakR;
    i2sPeakL = 0;
    i2sPeakR = 0;
    rawPeakL = 0;
    rawPeakR = 0;
    String resp = "{";
    resp += "\"pinoutOk\":" + String(i2sPinoutOk ? "true" : "false") + ",";
    resp += "\"pins\":{\"DOUT\":16,\"BCLK\":17,\"LRC\":18},";
    resp += "\"gpioFunc\":{\"G16\":" + String(REG_READ(GPIO_FUNC16_OUT_SEL_CFG_REG) & 0x1FF) +
            ",\"expectDOUT\":" + String(I2S0O_SD_OUT_IDX) +
            ",\"G17\":" + String(REG_READ(GPIO_FUNC17_OUT_SEL_CFG_REG) & 0x1FF) +
            ",\"expectBCLK\":" + String(I2S0O_BCK_OUT_IDX) +
            ",\"G18\":" + String(REG_READ(GPIO_FUNC18_OUT_SEL_CFG_REG) & 0x1FF) +
            ",\"expectLRC\":" + String(I2S0O_WS_OUT_IDX) + "},";
    resp += "\"gpioEnableMask\":\"0x" + String((unsigned long)REG_READ(GPIO_ENABLE_REG), HEX) + "\",";
    resp += "\"sampleRate\":" + String(audio ? audio->getSampleRate() : 0) + ",";
    resp += "\"hwVolume\":" + String(audio ? audio->getVolume() : 0) + ",";
    resp += "\"samplesTotal\":" + String(samples) + ",";
    resp += "\"nonZeroSamples\":" + String(nonZero) + ",";
    resp += "\"rawPeakL\":" + String(rPkL) + ",";
    resp += "\"rawPeakR\":" + String(rPkR) + ",";
    resp += "\"peakL\":" + String(pkL) + ",";
    resp += "\"peakR\":" + String(pkR);
    resp += "}";
    server.sendHeader("Connection", "close");
    server.send(200, "application/json", resp);
  });

  // REST API: Detailní stav rádia
  server.on("/status", []() {
    String resp = "{";
    resp += "\"station\":" + String(currentStation) + ",";
    resp += "\"stationName\":\"" + String(stationNames[currentStation]) + "\",";
    resp += "\"volume\":" + String(currentVolume) + ",";
    resp += "\"isRunning\":" + String(audioIsRunning ? "true" : "false") + ",";
    resp += "\"isConnecting\":" + String(isConnecting ? "true" : "false") + ",";
    uint32_t bufTotal = (audioBufferTotalBytes > 0) ? audioBufferTotalBytes : (psramFound() ? kAudioPsramBufSize : kAudioRamBufSize);
    resp += "\"inBufferFilled\":" + String(audioBufferFilledBytes) + ",";
    resp += "\"bufferSize\":" + String(bufTotal) + ",";
    resp += "\"psramSize\":" + String(ESP.getPsramSize()) + ",";
    resp += "\"freePsram\":" + String(ESP.getFreePsram()) + ",";
    resp += "\"freeHeap\":" + String(ESP.getFreeHeap()) + ",";
    resp += "\"minFreeHeap\":" + String(ESP.getMinFreeHeap()) + ",";
    resp += "\"maxAllocHeap\":" + String(ESP.getMaxAllocHeap()) + ",";
    resp += "\"audioBeat\":" + String(audioTaskBeat) + ",";
    resp += "\"audioStackMin\":" + String(TaskAudio ? uxTaskGetStackHighWaterMark(TaskAudio) : 0) + ",";
    resp += "\"resetReason\":\"" + lastResetInfo + "\",";
    resp += "\"wifiRssi\":" + String(WiFi.RSSI()) + ",";
    resp += "\"uptimeSec\":" + String(millis() / 1000) + ",";
    resp += "\"reconnectCount\":" + String(reconnectAttempts) + ",";
    resp += "\"streamTitle\":\"" + String(cleanTitleBuffer) + "\"";
    resp += "}";
    server.sendHeader("Connection", "close");
    server.send(200, "application/json", resp);
  });

  // REST API: Textový log z paměti RAM
  server.on("/log", []() {
    String out = "";
    out.reserve(LOG_BUFFER_LINES * LOG_LINE_MAX_LEN);
    if (logMutex && xSemaphoreTake(logMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      int start = (logCount < LOG_BUFFER_LINES) ? 0 : logHead;
      for (int i = 0; i < logCount; i++) {
        int idx = (start + i) % LOG_BUFFER_LINES;
        out += logBuffer[idx];
        out += "\n";
      }
      xSemaphoreGive(logMutex);
    }
    server.sendHeader("Connection", "close");
    server.send(200, "text/plain; charset=utf-8", out);
  });

  server.on("/log/clear", []() {
    if (logMutex && xSemaphoreTake(logMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      logHead = 0;
      logCount = 0;
      xSemaphoreGive(logMutex);
    }
    server.send(200, "text/plain", "Log cleared");
  });

  // REST API: Přepnutí stanice
  server.on("/play", []() {
    if (server.hasArg("station")) {
      int st = server.arg("station").toInt();
      if (st >= 0 && st < totalStations) {
        currentStation = st;
        triggerStationChange();
        server.send(200, "text/plain", "OK");
        return;
      }
    }
    server.send(400, "text/plain", "Invalid station");
  });

  // REST API: Změna hlasitosti
  server.on("/volume", []() {
    if (server.hasArg("val")) {
      int v = server.arg("val").toInt();
      if (v >= 0 && v <= kVolumeRangeMax) {
        nextVolume = v;
        requestVolumeChange = true;
        currentVolume = v;
        if (slider_vol) {
          lv_slider_set_value(slider_vol, v, LV_ANIM_OFF);
        }
        savePersistentState();
        server.send(200, "text/plain", "OK");
        return;
      }
    }
    server.send(400, "text/plain", "Invalid volume");
  });

  server.on("/next", []() {
    currentStation++;
    if (currentStation >= totalStations) currentStation = 0;
    triggerStationChange();
    server.send(200, "text/plain", "OK");
  });

  server.on("/prev", []() {
    currentStation--;
    if (currentStation < 0) currentStation = totalStations - 1;
    triggerStationChange();
    server.send(200, "text/plain", "OK");
  });

  server.on("/restart", []() {
    server.send(200, "text/plain", "Restarting...");
    delay(500);
    ESP.restart();
  });

  server.begin();

  // 8. Spuštění nezávislého audio vlákna na Core 0
  Serial.println("Spoustim AudioTask na Core 0...");
  xTaskCreatePinnedToCore(audioTask,
                          "AudioTask",
                          10000,
                          NULL,
                          1,
                          &TaskAudio,
                          0);

  // 9. Spuštění první rádiové stanice
  triggerStationChange();
  esp_task_wdt_add(NULL); // loop() začíná krmit WDT až po dokončení setupu
}

// ============================================================================
// --- HLAVNÍ SMYČKA RÁDIA (Core 1) ---
// ============================================================================
void loop() {
  esp_task_wdt_reset();
  ArduinoOTA.handle();
  server.handleClient();

  static unsigned long lastWifiIndicatorUpdate = 0;
  if (millis() - lastWifiIndicatorUpdate >= 2000) {
    lastWifiIndicatorUpdate = millis();
    updateWifiIndicator();
  }

  // 1. Thread-safe aktualizace názvu písně v LVGL (zde na Core 1)
  if (newTitleAvailable) {
    newTitleAvailable = false;
    removeDiacriticsSafe(incomingTitleRaw, cleanTitleBuffer, sizeof(cleanTitleBuffer));
    if (label_song) {
      lv_label_set_text(label_song, cleanTitleBuffer);
    }
  }

  // 2. Automatické zotavení při nečekaném výpadku streamu
  if (streamStoppedUnexpectedly && WiFi.status() == WL_CONNECTED) {
    if (millis() - lastStreamRecoveryCheck > 4000) {
      lastStreamRecoveryCheck = millis();
      streamStoppedUnexpectedly = false;
      reconnectAttempts++;
      if (reconnectAttempts <= 8) {
        addLogF("Detekovan vypadek, pokus o obnoveni #%d...", reconnectAttempts);
        if (label_song) {
          char recMsg[32];
          snprintf(recMsg, sizeof(recMsg), "Obnovuji spojeni #%d...", reconnectAttempts);
          lv_label_set_text(label_song, recMsg);
        }
        changeStationRequested = true;
      } else {
        addLog("Docasna pauza po vice vypadcich, zkusim obnovit za 10s...");
        reconnectAttempts = 0;
        lastStreamRecoveryCheck = millis() + 6000;
        changeStationRequested = true;
      }
    }
  }

  // 3. Neblokující hlídání stavu Wi-Fi připojení (každých 5 sekund)
  if (millis() - lastWifiCheck > 5000) {
    lastWifiCheck = millis();
    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("Wi-Fi odpojeno! Pokus o reconnect...");
      WiFi.reconnect();
      if (label_song) {
        lv_label_set_text(label_song, "Obnovuji Wi-Fi spojeni...");
      }
    }
  }

  // 3b. Heartbeat do sériové linky + hlídání vyčerpání paměti
  static unsigned long lastHeartbeat = 0;
  static unsigned long lowHeapSince = 0;
  if (millis() - lastHeartbeat >= 10000) {
    lastHeartbeat = millis();
    printHeartbeat();
  }
  if (ESP.getFreeHeap() < kLowHeapLimit) {
    if (lowHeapSince == 0) lowHeapSince = millis();
    if (millis() - lowHeapSince > kLowHeapRestartMs) restartWithReason("low heap");
  } else {
    lowHeapSince = 0;
  }

  // 3c. Hlídání zdraví streamu: buffer se dlouho nenaplní => obnova Wi-Fi, pak restart
  static unsigned long streamUnhealthySince = 0;
  static uint8_t recoveryStage = 0;
  if (audioBufferFilledBytes >= 4000) {
    streamUnhealthySince = 0;
    recoveryStage = 0;
  } else if (streamUnhealthySince == 0) {
    streamUnhealthySince = millis();
  } else if (millis() - streamUnhealthySince > 90000) {
    streamUnhealthySince = millis();
    if (recoveryStage == 0) {
      recoveryStage = 1;
      addLog("Stream nezdravy 90 s => restart Wi-Fi");
      WiFi.disconnect(false, false);
      delay(300);
      WiFi.begin(ssid, password);
      changeStationRequested = true;
    } else {
      restartWithReason("stream nezdravy, Wi-Fi nepomohla");
    }
  }

  // 4. Obsluha LVGL grafiky a dotyku (každých 5 ms na Core 1)
  static unsigned long lastLVGLTick = 0;
  if (millis() - lastLVGLTick >= 5) {
    lastLVGLTick = millis();
    lv_timer_handler();
  }

  // Uvolnění Core 1 pro IDLE1 (krmení watchdogu)
  delay(1);
}
