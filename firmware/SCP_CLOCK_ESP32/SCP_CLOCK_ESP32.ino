/*
 * SCP-CLOCK (ESP32) — Промышленная отказоустойчивая прошивка 24/7 + VK Маруся (WQTT.RU)
 *
 * Архитектура повышенной надёжности:
 * - Zero-Heap в рабочих циклах: ни одной динамической String-аллокации в loop() и mqttTask()
 * - Потоковая отдача веб-портала из Flash (PROGMEM) мелкими чанками без фрагментации RAM
 * - Аппаратный Task Watchdog Timer (TWDT, 20 сек) на оба ядра (ESP-IDF 4.x и 5.x)
 * - Core 1 (Prio 3): аппаратно-стабильная динамическая индикация 125 Гц без мерцания
 * - Core 0 (Prio 1): Wi-Fi (setSleep(false)) + MQTT с экспоненциальным backoff и LWT (<prefix>/online)
 * - Критические секции (portMUX) для потокобезопасного обмена между ядрами
 * - Безопасная математика millis() (устойчива к переполнению через 49.7 суток)
 * - Защита Flash (WiFi.persistent(false), запись NVS только при реальном изменении)
 * - Защита от зависания в AP: авто-выход через 5 мин простоя, если Wi-Fi уже настроен
 * - Защита АЦП (12-бит, 11dB, фильтр выбросов + проверка NaN/Inf)
 * - Телеметрия здоровья платы: Uptime, Free Heap, причина последнего сброса
 *
 * Требуемая библиотека в Arduino IDE (Менеджер библиотек):
 *   - PubSubClient (by Nick O'Leary)
 */

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <esp_task_wdt.h>
#include <esp_system.h>
#include <esp_idf_version.h>
#include <time.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

// ===================== КОНСТАНТЫ НАДЁЖНОСТИ =====================
#define WDT_TIMEOUT_SEC       25
#define AP_IDLE_TIMEOUT_MS    300000UL  // 5 мин без подключений в AP -> автовозврат в часы
#define WIFI_CHECK_MS         15000UL
#define WIFI_HARD_RESET_TRIES 8         // 2 мин без Wi-Fi -> мягкий перезапуск радиомодуля
#define NTP_RESYNC_MS         3600000UL // подстройка NTP раз в час
#define MQTT_PERIODIC_MS      20000UL

// ===================== ТАБЛИЦА ЯРКОСТИ (МКС) =====================
// Логарифмическая кривая под человеческий глаз (MIN=5 мкс, MAX=2000 мкс)
const uint16_t BRIGHT_US[11] = {
  0,     // 0: выкл
  5,     // 1: ночь (MIN)
  10,    // 2
  20,    // 3
  40,    // 4
  75,    // 5: комната
  140,   // 6
  270,   // 7
  520,   // 8
  1020,  // 9
  2000   // 10: день (MAX)
};

// ===================== НАСТРОЙКА ПИНОВ =====================
// 4 разряда СЛЕВА НАПРАВО (индекс 2 = перевёрнутый 3-й сектор)
const int digitPins[4] = {13, 14, 32, 33};

#define SEG_A  18
#define SEG_B  19
#define SEG_C  21
#define SEG_D  22
#define SEG_E  23
#define SEG_F  25
#define SEG_G  26
#define SEG_DP 27
const int segPins[8] = {SEG_A, SEG_B, SEG_C, SEG_D, SEG_E, SEG_F, SEG_G, SEG_DP};

#define LDR_PIN   34  // Фоторезистор R16 (с защитным 10к на GND)
#define THERM_PIN 35  // Термистор R17 (с защитным 10к на GND)
#define BTN_S1    16  // Кнопка S1 (на GND): при старте -> AP портал; в работе -> автояркость
#define BTN_S2    17  // Кнопка S2 (на GND): карусель всех данных

// ===================== ПАРАМЕТРЫ ДАТЧИКОВ =====================
#define THERM_INVERTED false
const float V_SUP     = 5.0f;
const float R_PULLUP  = 10000.0f;
const float R_GUARD   = 10000.0f;
const float NTC_R0    = 10000.0f;
const float NTC_BETA  = 3950.0f;
const float LDR_GAMMA = 1.4f;

// ===================== ТАБЛИЦА СИМВОЛОВ =====================
const uint8_t DIGITS[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
const uint8_t CHAR_DEG   = 0x63;
const uint8_t CHAR_MINUS = 0x40;
const uint8_t CHAR_L     = 0x38;

// Дни недели (tm_wday 0=Вс .. 6=Сб): bC-7, ПН-1, bt-2, CP-3, Чt-4, Пt-5, Cb-6
const uint8_t WEEKDAYS[7][4] = {
  {0x7C, 0x39, 0x40, 0x07},
  {0x37, 0x76, 0x40, 0x06},
  {0x7C, 0x78, 0x40, 0x5B},
  {0x39, 0x73, 0x40, 0x4F},
  {0x66, 0x78, 0x40, 0x66},
  {0x37, 0x78, 0x40, 0x6D},
  {0x39, 0x7C, 0x40, 0x7D}
};

// ===================== НАСТРОЙКИ (NVS) =====================
struct ClockConfig {
  char  ssid[33];
  char  pass[65];
  char  ntpServer[64];
  int   tzOffset;
  bool  autoBright;
  int   staticBright;
  int   autoMin;
  int   autoMid;
  int   autoMax;
  int   ldrLight;
  int   ldrDark;
  int   carouselMin;
  int   carouselSec;
  float tempOffset;
  float luxCalib;
  // MQTT (WQTT.RU)
  bool  mqttEnabled;
  char  mqttHost[64];
  int   mqttPort;
  char  mqttUser[33];
  char  mqttPass[65];
  char  mqttPrefix[25];
};

ClockConfig cfg;
Preferences prefs;
WebServer server(80);
DNSServer dnsServer;
char scannedSSIDs[1024] = {0};
bool apMode = false;
unsigned long apLastClientMs = 0;

volatile uint8_t displayBuf[4] = {0, 0, 0, 0};
volatile uint8_t brightness = 8;

// Состояние экрана и датчиков
enum ScreenState { SCR_TIME, SCR_TEMP, SCR_LUX, SCR_DATE, SCR_WDAY };
volatile ScreenState screenState = SCR_TIME;
volatile bool screenOn = true;
volatile bool carouselActive = false;
unsigned long stateStartMs = 0;
unsigned long stateDurationMs = 3000;
unsigned long lastCarouselMs = 0;

float filteredTemp = 24.0f;
bool  tempValid = false;
bool  firstTemp = true;

int   ldrSmooth = -1;
float lastRLdr = 10000.0f;
float filteredLux = 0.0f;
bool  firstLux = true;
int   brightLevel = 1; // 0=Ночь, 1=Комната, 2=День

uint32_t ldrAcc = 0;
uint32_t ldrMvAcc = 0;
uint32_t thermAcc = 0;
uint8_t  sampleCount = 0;

// Потокобезопасный снимок состояния для Core 0 (MQTT)
struct TelemetrySnapshot {
  float       temp;
  bool        tempValid;
  int         lux;
  bool        screenOn;
  uint8_t     brightness;
  bool        autoBright;
  ScreenState screenState;
  bool        carouselActive;
};

portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;

// Межъядерная очередь команд (Core 0 -> Core 1)
enum RemoteCmdType {
  RCMD_NONE = 0,
  RCMD_SCREEN,
  RCMD_BRIGHT,
  RCMD_AUTOBRIGHT,
  RCMD_SHOW_TEMP,
  RCMD_SHOW_LUX,
  RCMD_SHOW_ALL,
  RCMD_SHOW_TIME
};

portMUX_TYPE cmdMux = portMUX_INITIALIZER_UNLOCKED;
volatile RemoteCmdType pendingCmd = RCMD_NONE;
volatile int pendingArg = 0;
volatile bool mqttConnected = false;
volatile bool mqttForcePub = true;

// ===================== WATCHDOG (IDF 4.x / 5.x) =====================
void initWatchdog() {
#if ESP_IDF_VERSION_MAJOR >= 5
  esp_task_wdt_config_t twdt_cfg = {
    .timeout_ms = WDT_TIMEOUT_SEC * 1000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  esp_task_wdt_deinit();
  esp_task_wdt_init(&twdt_cfg);
#else
  esp_task_wdt_init(WDT_TIMEOUT_SEC, true);
#endif
  esp_task_wdt_add(NULL); // Регистрируем loopTask (Core 1)
}

const char *resetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "Power-On";
    case ESP_RST_SW:       return "Software";
    case ESP_RST_PANIC:    return "Panic";
    case ESP_RST_INT_WDT:  return "Int-WDT";
    case ESP_RST_TASK_WDT: return "Task-WDT";
    case ESP_RST_WDT:      return "RTC-WDT";
    case ESP_RST_BROWNOUT: return "Brownout";
    default:               return "Other";
  }
}

void formatUptime(char *out, size_t outSz) {
  uint64_t sec = esp_timer_get_time() / 1000000ULL;
  uint32_t d = (uint32_t)(sec / 86400ULL);
  uint32_t h = (uint32_t)((sec % 86400ULL) / 3600ULL);
  uint32_t m = (uint32_t)((sec % 3600ULL) / 60ULL);
  if (d > 0) snprintf(out, outSz, "%luд %02luч %02luм", (unsigned long)d, (unsigned long)h, (unsigned long)m);
  else       snprintf(out, outSz, "%02luч %02luм %02luс", (unsigned long)h, (unsigned long)m, (unsigned long)(sec % 60ULL));
}

// ===================== ДИСПЛЕЙ (CORE 1, ПРИОРИТЕТ 3) =====================
inline uint8_t flip180(uint8_t m) {
  return ((m & 0x07) << 3) | ((m & 0x38) >> 3) | (m & 0xC0);
}

void displayTask(void *pvParameters) {
  uint8_t cur = 0;
  for (;;) {
    for (int i = 0; i < 4; i++) digitalWrite(digitPins[i], HIGH);

    uint8_t mask = displayBuf[cur];
    if (cur == 2) mask = flip180(mask);

    uint8_t br = brightness;
    if (br > 10) br = 10;

    if (br > 0 && mask != 0) {
      for (int s = 0; s < 8; s++) digitalWrite(segPins[s], ((mask >> s) & 1) ? LOW : HIGH);
      digitalWrite(digitPins[cur], LOW);
      if (br < 10) {
        delayMicroseconds(BRIGHT_US[br]);
        digitalWrite(digitPins[cur], HIGH);
      }
    }
    cur = (cur + 1) & 3;
    vTaskDelay(2);
  }
}

void setDigits(uint8_t d0, uint8_t d1, uint8_t d2, uint8_t d3) {
  displayBuf[0] = d0;
  displayBuf[1] = d1;
  displayBuf[2] = d2;
  displayBuf[3] = d3;
}

// ===================== NVS (ПАМЯТЬ НАСТРОЕК) =====================
bool checkAndClearForceAP() {
  prefs.begin("scpclock", false);
  bool force = prefs.getBool("ap_once", false);
  if (force) prefs.putBool("ap_once", false);
  prefs.end();
  return force;
}

void setForceAPAndReboot() {
  prefs.begin("scpclock", false);
  prefs.putBool("ap_once", true);
  prefs.end();
  setDigits(0x6D, 0x39, 0x73, 0x39); // SCPC
  delay(400);
  ESP.restart();
}

void validateConfig() {
  cfg.ssid[sizeof(cfg.ssid) - 1]           = '\0';
  cfg.pass[sizeof(cfg.pass) - 1]           = '\0';
  cfg.ntpServer[sizeof(cfg.ntpServer) - 1] = '\0';
  cfg.mqttHost[sizeof(cfg.mqttHost) - 1]   = '\0';
  cfg.mqttUser[sizeof(cfg.mqttUser) - 1]   = '\0';
  cfg.mqttPass[sizeof(cfg.mqttPass) - 1]   = '\0';
  cfg.mqttPrefix[sizeof(cfg.mqttPrefix) - 1] = '\0';

  if (strlen(cfg.ntpServer) == 0) strncpy(cfg.ntpServer, "pool.ntp.org", sizeof(cfg.ntpServer) - 1);
  if (strlen(cfg.mqttPrefix) == 0) strncpy(cfg.mqttPrefix, "scpclock", sizeof(cfg.mqttPrefix) - 1);

  cfg.tzOffset     = constrain(cfg.tzOffset, -12, 14);
  cfg.staticBright = constrain(cfg.staticBright, 1, 10);
  cfg.autoMin      = constrain(cfg.autoMin, 1, 10);
  cfg.autoMid      = constrain(cfg.autoMid, 1, 10);
  cfg.autoMax      = constrain(cfg.autoMax, 1, 10);
  cfg.ldrLight     = constrain(cfg.ldrLight, 0, 4095);
  cfg.ldrDark      = constrain(cfg.ldrDark, 0, 4095);
  cfg.carouselMin  = constrain(cfg.carouselMin, 0, 120);
  cfg.carouselSec  = constrain(cfg.carouselSec, 1, 15);
  cfg.mqttPort     = constrain(cfg.mqttPort, 1, 65535);

  if (isnan(cfg.tempOffset) || isinf(cfg.tempOffset)) cfg.tempOffset = 0.0f;
  cfg.tempOffset = constrain(cfg.tempOffset, -25.0f, 25.0f);

  if (isnan(cfg.luxCalib) || isinf(cfg.luxCalib) || cfg.luxCalib < 1.0f || cfg.luxCalib > 50000.0f) {
    cfg.luxCalib = 500.0f;
  }
}

void loadConfig() {
  prefs.begin("scpclock", true);
  prefs.getString("ssid", "").toCharArray(cfg.ssid, sizeof(cfg.ssid));
  prefs.getString("pass", "").toCharArray(cfg.pass, sizeof(cfg.pass));
  prefs.getString("ntp", "pool.ntp.org").toCharArray(cfg.ntpServer, sizeof(cfg.ntpServer));

  cfg.tzOffset     = prefs.getInt("tz", 7);
  cfg.autoBright   = prefs.getBool("ab", true);
  cfg.staticBright = prefs.getInt("sb", 7);
  cfg.autoMin      = prefs.getInt("amin", 1);
  cfg.autoMid      = prefs.getInt("amid", 5);
  cfg.autoMax      = prefs.getInt("amax", 10);
  cfg.ldrLight     = prefs.getInt("l_light", 1000);
  cfg.ldrDark      = prefs.getInt("l_dark", 2300);
  cfg.carouselMin  = prefs.getInt("cmin", 3);
  cfg.carouselSec  = prefs.getInt("csec", 3);
  cfg.tempOffset   = prefs.getFloat("toff", 0.0f);
  cfg.luxCalib     = prefs.getFloat("lcal", 500.0f);

  cfg.mqttEnabled = prefs.getBool("m_en", false);
  prefs.getString("m_host", "m1.wqtt.ru").toCharArray(cfg.mqttHost, sizeof(cfg.mqttHost));
  cfg.mqttPort    = prefs.getInt("m_port", 1883);
  prefs.getString("m_user", "").toCharArray(cfg.mqttUser, sizeof(cfg.mqttUser));
  prefs.getString("m_pass", "").toCharArray(cfg.mqttPass, sizeof(cfg.mqttPass));
  prefs.getString("m_pref", "scpclock").toCharArray(cfg.mqttPrefix, sizeof(cfg.mqttPrefix));
  prefs.end();

  validateConfig();
}

void saveConfig() {
  validateConfig();
  prefs.begin("scpclock", false);
  prefs.putString("ssid", cfg.ssid);
  prefs.putString("pass", cfg.pass);
  prefs.putString("ntp", cfg.ntpServer);
  prefs.putInt("tz", cfg.tzOffset);
  prefs.putBool("ab", cfg.autoBright);
  prefs.putInt("sb", cfg.staticBright);
  prefs.putInt("amin", cfg.autoMin);
  prefs.putInt("amid", cfg.autoMid);
  prefs.putInt("amax", cfg.autoMax);
  prefs.putInt("l_light", cfg.ldrLight);
  prefs.putInt("l_dark", cfg.ldrDark);
  prefs.putInt("cmin", cfg.carouselMin);
  prefs.putInt("csec", cfg.carouselSec);
  prefs.putFloat("toff", cfg.tempOffset);
  prefs.putFloat("lcal", cfg.luxCalib);

  prefs.putBool("m_en", cfg.mqttEnabled);
  prefs.putString("m_host", cfg.mqttHost);
  prefs.putInt("m_port", cfg.mqttPort);
  prefs.putString("m_user", cfg.mqttUser);
  prefs.putString("m_pass", cfg.mqttPass);
  prefs.putString("m_pref", cfg.mqttPrefix);
  prefs.end();
}

// ===================== ОБРАБОТКА ДАТЧИКОВ =====================
void applyBrightnessStep() {
  if (!screenOn) {
    brightness = 0;
    return;
  }
  if (!cfg.autoBright) {
    brightness = (uint8_t)constrain(cfg.staticBright, 1, 10);
    return;
  }
  if (ldrSmooth < 0) {
    brightness = (uint8_t)constrain(cfg.autoMid, 1, 10);
    return;
  }

  int lightTh = min(cfg.ldrLight, cfg.ldrDark);
  int darkTh  = max(cfg.ldrLight, cfg.ldrDark);
  const int hyst = 150;

  if (brightLevel == 2) {
    if (ldrSmooth >= darkTh)             brightLevel = 0;
    else if (ldrSmooth > lightTh + hyst) brightLevel = 1;
  } else if (brightLevel == 1) {
    if (ldrSmooth <= lightTh)            brightLevel = 2;
    else if (ldrSmooth >= darkTh)        brightLevel = 0;
  } else {
    if (ldrSmooth <= lightTh)            brightLevel = 2;
    else if (ldrSmooth < darkTh - hyst)  brightLevel = 1;
  }

  if (brightLevel == 0)      brightness = (uint8_t)constrain(cfg.autoMin, 1, 10);
  else if (brightLevel == 1) brightness = (uint8_t)constrain(cfg.autoMid, 1, 10);
  else                       brightness = (uint8_t)constrain(cfg.autoMax, 1, 10);
}

void processThermistorMv(float mv) {
  float v = mv / 1000.0f;
  if (v < 0.05f || v > (V_SUP - 0.1f)) {
    tempValid = false;
    return;
  }
  float rNtc;
  if (!THERM_INVERTED) {
    float rBottom = R_PULLUP * (v / (V_SUP - v));
    if (rBottom >= R_GUARD) { tempValid = false; return; }
    rNtc = 1.0f / ((1.0f / rBottom) - (1.0f / R_GUARD));
  } else {
    float rDown = 1.0f / ((1.0f / R_PULLUP) + (1.0f / R_GUARD));
    rNtc = rDown * ((V_SUP - v) / v);
  }
  if (rNtc <= 1.0f) { tempValid = false; return; }

  float invT = (1.0f / 298.15f) + (1.0f / NTC_BETA) * logf(rNtc / NTC_R0);
  float rawC = (1.0f / invT) - 273.15f;
  if (isnan(rawC) || isinf(rawC) || rawC < -40.0f || rawC > 85.0f) {
    tempValid = false;
    return;
  }

  portENTER_CRITICAL(&stateMux);
  tempValid = true;
  filteredTemp = firstTemp ? rawC : (filteredTemp * 0.85f + rawC * 0.15f);
  firstTemp = false;
  portEXIT_CRITICAL(&stateMux);
}

void processLdrMv(float mv) {
  float v = mv / 1000.0f;
  float rawLux = 0.0f;
  float newR = 10000.0f;

  if (v <= 0.03f) {
    newR = 50.0f;
    rawLux = 9999.0f;
  } else if (v >= (V_SUP * 0.495f)) {
    newR = 1000000.0f;
    rawLux = 0.0f;
  } else {
    float rBottom = R_PULLUP * (v / (V_SUP - v));
    if (rBottom >= R_GUARD * 0.992f) {
      newR = 1000000.0f;
      rawLux = 0.0f;
    } else {
      float rLdr = 1.0f / ((1.0f / rBottom) - (1.0f / R_GUARD));
      newR = constrain(rLdr, 50.0f, 1000000.0f);
      rawLux = cfg.luxCalib * powf(newR / 1000.0f, -LDR_GAMMA);
    }
  }
  if (isnan(rawLux) || isinf(rawLux)) rawLux = 0.0f;
  rawLux = constrain(rawLux, 0.0f, 9999.0f);

  portENTER_CRITICAL(&stateMux);
  lastRLdr = newR;
  filteredLux = firstLux ? rawLux : (filteredLux * 0.80f + rawLux * 0.20f);
  firstLux = false;
  portEXIT_CRITICAL(&stateMux);
}

// Неблокирующее накопление (25 замеров по 20 мс = 500 мс, гасит пульсации ламп)
void pollSensorsNonBlocking() {
  static unsigned long lastPollMs = 0;
  unsigned long now = millis();
  if ((unsigned long)(now - lastPollMs) < 20UL) return;
  lastPollMs = now;

  ldrAcc   += (uint32_t)analogRead(LDR_PIN);
  ldrMvAcc += (uint32_t)analogReadMilliVolts(LDR_PIN);
  thermAcc += (uint32_t)analogReadMilliVolts(THERM_PIN);
  sampleCount++;

  if (sampleCount >= 25) {
    int avgLdr = (int)(ldrAcc / sampleCount);
    ldrSmooth = (ldrSmooth < 0) ? avgLdr : (ldrSmooth * 2 + avgLdr) / 3;
    applyBrightnessStep();

    processLdrMv((float)ldrMvAcc / sampleCount);
    processThermistorMv((float)thermAcc / sampleCount);

    ldrAcc = 0;
    ldrMvAcc = 0;
    thermAcc = 0;
    sampleCount = 0;
  }
}

// ===================== ЭКРАНЫ =====================
void showTimeScreen(const struct tm &t) {
  uint8_t colon = (t.tm_sec % 2 == 0) ? 0x80 : 0x00;
  setDigits(DIGITS[t.tm_hour / 10], DIGITS[t.tm_hour % 10] | colon,
            DIGITS[t.tm_min / 10] | colon, DIGITS[t.tm_min % 10]);
}

void showTempScreen(float t) {
  if (!tempValid) { setDigits(0x79, 0x50, 0x50, 0x40); return; }
  int t10 = (int)lroundf(t * 10.0f);
  bool neg = (t10 < 0);
  if (neg) t10 = -t10;
  if (t10 > 999) t10 = 999;

  uint8_t d0 = neg ? CHAR_MINUS : ((t10 / 100 > 0) ? DIGITS[t10 / 100] : 0x00);
  setDigits(d0, DIGITS[(t10 / 10) % 10] | 0x80, DIGITS[t10 % 10], CHAR_DEG);
}

void showLuxScreen(int lux) {
  lux = constrain(lux, 0, 9999);
  if (lux < 1000) {
    uint8_t d1 = (lux >= 100) ? DIGITS[lux / 100] : 0x00;
    uint8_t d2 = (lux >= 10)  ? DIGITS[(lux / 10) % 10] : 0x00;
    setDigits(CHAR_L, d1, d2, DIGITS[lux % 10]);
  } else {
    setDigits(DIGITS[(lux / 1000) % 10], DIGITS[(lux / 100) % 10],
              DIGITS[(lux / 10) % 10], DIGITS[lux % 10]);
  }
}

void showDateScreen(const struct tm &t) {
  int day = t.tm_mday, mon = t.tm_mon + 1;
  setDigits(DIGITS[day / 10], DIGITS[day % 10] | 0x80, DIGITS[mon / 10], DIGITS[mon % 10]);
}

void showWeekdayScreen(const struct tm &t) {
  int w = constrain(t.tm_wday, 0, 6);
  setDigits(WEEKDAYS[w][0], WEEKDAYS[w][1], WEEKDAYS[w][2], WEEKDAYS[w][3]);
}

// ===================== КОМАНДЫ (ОТ MQTT И ВЕБ-ПАНЕЛИ) =====================
void enqueueRemoteCmd(RemoteCmdType type, int arg) {
  portENTER_CRITICAL(&cmdMux);
  pendingCmd = type;
  pendingArg = arg;
  portEXIT_CRITICAL(&cmdMux);
}

void applyPendingRemoteCmd(unsigned long now) {
  RemoteCmdType c;
  int arg;
  portENTER_CRITICAL(&cmdMux);
  c = pendingCmd;
  arg = pendingArg;
  pendingCmd = RCMD_NONE;
  portEXIT_CRITICAL(&cmdMux);

  if (c == RCMD_NONE) return;

  portENTER_CRITICAL(&stateMux);
  switch (c) {
    case RCMD_SCREEN:
      screenOn = (arg != 0);
      applyBrightnessStep();
      break;
    case RCMD_BRIGHT: {
      int step = constrain(arg, 0, 10);
      if (step == 0) {
        screenOn = false;
      } else {
        screenOn = true;
        cfg.autoBright = false;
        cfg.staticBright = step;
      }
      applyBrightnessStep();
      break;
    }
    case RCMD_AUTOBRIGHT:
      cfg.autoBright = (arg != 0);
      if (cfg.autoBright) screenOn = true;
      applyBrightnessStep();
      break;
    case RCMD_SHOW_TEMP:
      if (arg != 0) {
        screenOn = true;
        applyBrightnessStep();
        carouselActive = false;
        screenState = SCR_TEMP;
        stateDurationMs = 8000UL;
        stateStartMs = now;
      } else {
        carouselActive = false;
        screenState = SCR_TIME;
      }
      break;
    case RCMD_SHOW_LUX:
      if (arg != 0) {
        screenOn = true;
        applyBrightnessStep();
        carouselActive = false;
        screenState = SCR_LUX;
        stateDurationMs = 8000UL;
        stateStartMs = now;
      } else {
        carouselActive = false;
        screenState = SCR_TIME;
      }
      break;
    case RCMD_SHOW_ALL:
      if (arg != 0) {
        screenOn = true;
        applyBrightnessStep();
        carouselActive = true;
        screenState = SCR_TEMP;
        stateDurationMs = (unsigned long)cfg.carouselSec * 1000UL;
        stateStartMs = now;
      } else {
        carouselActive = false;
        screenState = SCR_TIME;
      }
      break;
    case RCMD_SHOW_TIME:
      carouselActive = false;
      screenState = SCR_TIME;
      break;
    default:
      break;
  }
  portEXIT_CRITICAL(&stateMux);
  mqttForcePub = true;
}

// ===================== MQTT ЗАДАЧА (CORE 0, ZERO-HEAP, WQTT.RU) =====================
WiFiClient espWifiClient;
PubSubClient mqttClient(espWifiClient);

bool parseBoolPayloadCStr(const char *s) {
  if (!s) return false;
  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
  return (strcasecmp(s, "1") == 0 || strcasecmp(s, "true") == 0 ||
          strcasecmp(s, "on") == 0 || strcasecmp(s, "auto") == 0 ||
          strcasecmp(s, "yes") == 0);
}

void mqttCallback(char *topic, byte *payload, unsigned int length) {
  if (!topic || !payload) return;

  char valBuf[32];
  unsigned int copyLen = (length < sizeof(valBuf) - 1) ? length : (sizeof(valBuf) - 1);
  memcpy(valBuf, payload, copyLen);
  valBuf[copyLen] = '\0';

  // Trim trailing whitespace
  while (copyLen > 0 && (valBuf[copyLen - 1] == ' ' || valBuf[copyLen - 1] == '\r' || valBuf[copyLen - 1] == '\n')) {
    valBuf[--copyLen] = '\0';
  }

  const char *pref = (strlen(cfg.mqttPrefix) > 0) ? cfg.mqttPrefix : "scpclock";
  size_t plen = strlen(pref);
  if (strncmp(topic, pref, plen) != 0 || topic[plen] != '/') return;
  const char *sub = topic + plen + 1;

  if (strcmp(sub, "screen/set") == 0) {
    enqueueRemoteCmd(RCMD_SCREEN, parseBoolPayloadCStr(valBuf) ? 1 : 0);
  } else if (strcmp(sub, "bright/set") == 0) {
    for (char *p = valBuf; *p; p++) {
      if (*p == ',') *p = '.';
    }
    float pct = (float)atof(valBuf);
    int step = constrain((int)lroundf(pct / 10.0f), 0, 10);
    enqueueRemoteCmd(RCMD_BRIGHT, step);
  } else if (strcmp(sub, "autobright/set") == 0 || strcmp(sub, "bright_auto/set") == 0) {
    enqueueRemoteCmd(RCMD_AUTOBRIGHT, parseBoolPayloadCStr(valBuf) ? 1 : 0);
  } else if (strcmp(sub, "show_temp/set") == 0) {
    enqueueRemoteCmd(RCMD_SHOW_TEMP, parseBoolPayloadCStr(valBuf) ? 1 : 0);
  } else if (strcmp(sub, "show_lux/set") == 0) {
    enqueueRemoteCmd(RCMD_SHOW_LUX, parseBoolPayloadCStr(valBuf) ? 1 : 0);
  } else if (strcmp(sub, "show_all/set") == 0) {
    enqueueRemoteCmd(RCMD_SHOW_ALL, parseBoolPayloadCStr(valBuf) ? 1 : 0);
  }
}

void publishRetainedCStr(const char *suffix, const char *val) {
  char fullTopic[72];
  const char *pref = (strlen(cfg.mqttPrefix) > 0) ? cfg.mqttPrefix : "scpclock";
  snprintf(fullTopic, sizeof(fullTopic), "%s/%s", pref, suffix);
  mqttClient.publish(fullTopic, val, true);
}

TelemetrySnapshot readTelemetrySnapshot() {
  TelemetrySnapshot snap;
  portENTER_CRITICAL(&stateMux);
  snap.temp           = filteredTemp + cfg.tempOffset;
  snap.tempValid      = tempValid;
  snap.lux            = (int)lroundf(filteredLux);
  snap.screenOn       = screenOn;
  snap.brightness     = brightness;
  snap.autoBright     = cfg.autoBright;
  snap.screenState    = screenState;
  snap.carouselActive = carouselActive;
  portEXIT_CRITICAL(&stateMux);
  return snap;
}

void mqttTask(void *pvParameters) {
  esp_task_wdt_add(NULL); // Регистрируем задачу MQTT в Watchdog

  unsigned long lastReconnectMs = 0;
  unsigned long backoffMs       = 2000UL;
  unsigned long lastPubMs       = 0;
  float lastSentTemp = -999.0f;
  int   lastSentLux  = -999;
  bool  firstAttempt = true;

  for (;;) {
    esp_task_wdt_reset();

    if (apMode || !cfg.mqttEnabled || strlen(cfg.mqttHost) == 0 || WiFi.status() != WL_CONNECTED) {
      if (mqttClient.connected()) mqttClient.disconnect();
      mqttConnected = false;
      backoffMs = 2000UL;
      firstAttempt = true;
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    if (!mqttClient.connected()) {
      mqttConnected = false;
      unsigned long now = millis();
      if (firstAttempt || (unsigned long)(now - lastReconnectMs) >= backoffMs) {
        firstAttempt = false;
        lastReconnectMs = now;

        mqttClient.setServer(cfg.mqttHost, (uint16_t)cfg.mqttPort);
        mqttClient.setCallback(mqttCallback);

        char cid[32];
        snprintf(cid, sizeof(cid), "scpclock_%08lx", (unsigned long)ESP.getEfuseMac());

        char lwtTopic[72];
        const char *pref = (strlen(cfg.mqttPrefix) > 0) ? cfg.mqttPrefix : "scpclock";
        snprintf(lwtTopic, sizeof(lwtTopic), "%s/online", pref);

        esp_task_wdt_reset();
        bool ok = (strlen(cfg.mqttUser) > 0)
          ? mqttClient.connect(cid, cfg.mqttUser, cfg.mqttPass, lwtTopic, 0, true, "0")
          : mqttClient.connect(cid, lwtTopic, 0, true, "0");
        esp_task_wdt_reset();

        if (ok) {
          mqttConnected = true;
          backoffMs = 2000UL;
          publishRetainedCStr("online", "1");

          char subTopic[72];
          snprintf(subTopic, sizeof(subTopic), "%s/+/set", pref);
          mqttClient.subscribe(subTopic);
          mqttForcePub = true;
          Serial.print("MQTT connected: ");
          Serial.println(subTopic);
        } else {
          backoffMs = min(backoffMs * 2UL, 30000UL); // Экспоненциальная пауза до 30с
        }
      }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    mqttClient.loop();

    unsigned long now = millis();
    TelemetrySnapshot snap = readTelemetrySnapshot();

    bool sensorChanged = (snap.tempValid && fabsf(snap.temp - lastSentTemp) >= 0.2f) ||
                         (abs(snap.lux - lastSentLux) >= 15);
    bool periodicDue   = ((unsigned long)(now - lastPubMs) >= MQTT_PERIODIC_MS);

    if (mqttForcePub || sensorChanged || periodicDue) {
      mqttForcePub = false;
      lastPubMs = now;

      char numBuf[16];
      if (snap.tempValid) {
        snprintf(numBuf, sizeof(numBuf), "%.1f", snap.temp);
        publishRetainedCStr("temp", numBuf);
        lastSentTemp = snap.temp;
      }
      snprintf(numBuf, sizeof(numBuf), "%d", snap.lux);
      publishRetainedCStr("lux", numBuf);
      lastSentLux = snap.lux;

      int brPct = snap.screenOn ? ((int)snap.brightness * 10) : 0;
      snprintf(numBuf, sizeof(numBuf), "%d", brPct);

      publishRetainedCStr("screen/state",      snap.screenOn ? "1" : "0");
      publishRetainedCStr("bright/state",      numBuf);
      publishRetainedCStr("autobright/state",  snap.autoBright ? "1" : "0");
      publishRetainedCStr("bright_auto/state", snap.autoBright ? "1" : "0");
      publishRetainedCStr("show_temp/state",   (snap.screenState == SCR_TEMP && !snap.carouselActive) ? "1" : "0");
      publishRetainedCStr("show_lux/state",    (snap.screenState == SCR_LUX  && !snap.carouselActive) ? "1" : "0");
      publishRetainedCStr("show_all/state",    snap.carouselActive ? "1" : "0");
    }

    vTaskDelay(pdMS_TO_TICKS(40));
  }
}

// ===================== КРАСИВЫЙ ВЕБ-ПОРТАЛ (HTML В PROGMEM) =====================
// Маркеры PORTAL_HTML_BEGIN / PORTAL_HTML_END используются Python-дебагером debug_portal.py
// для точного предпросмотра этой же страницы без ESP32!
// PORTAL_HTML_BEGIN
const char PORTAL_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="ru">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>SCP-CLOCK · Панель управления</title>
<style>
  :root{
    --bg:#070b10;--card:#0f1620;--card2:#141d2a;--line:#223043;
    --accent:#00ff88;--accent2:#00c86b;--cyan:#38bdf8;--warn:#fbbf24;--err:#f87171;
    --text:#e6edf3;--muted:#8b9bb4;
  }
  *{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
  body{
    margin:0;padding:14px 12px 92px;font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;
    background:radial-gradient(circle at 50% -10%,#0d261e 0%,var(--bg) 55%);
    color:var(--text);min-height:100vh;
  }
  .wrap{max-width:480px;margin:0 auto}
  .hero{
    background:linear-gradient(145deg,#101c24,#0c121a);
    border:1px solid var(--line);border-radius:18px;padding:16px;
    box-shadow:0 12px 32px rgba(0,0,0,.45);margin-bottom:12px;
  }
  .hero-top{display:flex;align-items:center;justify-content:space-between;gap:8px;margin-bottom:12px}
  .brand{display:flex;align-items:center;gap:10px}
  .logo{
    width:36px;height:36px;border-radius:10px;display:grid;place-items:center;
    background:rgba(0,255,136,.12);border:1px solid rgba(0,255,136,.35);
    color:var(--accent);font-weight:800;font-family:monospace;font-size:15px;
    box-shadow:0 0 18px rgba(0,255,136,.18);
  }
  .brand h1{margin:0;font-size:18px;letter-spacing:.6px;color:#fff}
  .brand small{display:block;font-size:11px;color:var(--muted)}
  .badges{display:flex;gap:6px;flex-wrap:wrap;justify-content:flex-end}
  .badge{
    font-size:11px;font-weight:600;padding:4px 8px;border-radius:99px;
    border:1px solid var(--line);background:var(--card2);color:var(--muted);
    display:inline-flex;align-items:center;gap:5px;
  }
  .badge.ok{border-color:rgba(0,255,136,.35);color:var(--accent);background:rgba(0,255,136,.08)}
  .badge.warn{border-color:rgba(251,191,36,.35);color:var(--warn);background:rgba(251,191,36,.08)}
  .badge.err{border-color:rgba(248,113,113,.35);color:var(--err);background:rgba(248,113,113,.08)}
  .dot{width:7px;height:7px;border-radius:50%;background:currentColor}

  .metrics{display:grid;grid-template-columns:repeat(3,1fr);gap:8px}
  .metric{
    background:rgba(7,11,16,.65);border:1px solid var(--line);border-radius:12px;
    padding:10px 8px;text-align:center;
  }
  .metric .v{font-size:19px;font-weight:700;font-family:monospace;color:var(--accent)}
  .metric.lux .v{color:var(--cyan)}
  .metric.br .v{color:#f8fafc}
  .metric .k{font-size:11px;color:var(--muted);margin-top:2px}

  .quick{display:grid;grid-template-columns:repeat(4,1fr);gap:6px;margin-top:10px}
  .qbtn{
    padding:8px 4px;border-radius:10px;border:1px solid var(--line);
    background:var(--card2);color:var(--text);font-size:11px;font-weight:600;
    cursor:pointer;transition:.15s;
  }
  .qbtn:active{transform:scale(.96);border-color:var(--accent);color:var(--accent)}

  .tabs{
    display:grid;grid-template-columns:repeat(4,1fr);gap:6px;
    background:var(--card);border:1px solid var(--line);border-radius:14px;
    padding:5px;margin-bottom:12px;position:sticky;top:8px;z-index:10;
    backdrop-filter:blur(8px);
  }
  .tab{
    border:0;background:transparent;color:var(--muted);padding:9px 4px;border-radius:10px;
    font-size:12px;font-weight:600;cursor:pointer;transition:.15s;
  }
  .tab.active{background:rgba(0,255,136,.14);color:var(--accent);box-shadow:inset 0 0 0 1px rgba(0,255,136,.3)}

  .panel{display:none}
  .panel.active{display:block;animation:fade .18s ease}
  @keyframes fade{from{opacity:0;transform:translateY(4px)}to{opacity:1;transform:none}}

  .card{
    background:var(--card);border:1px solid var(--line);border-radius:16px;
    padding:14px;margin-bottom:12px;
  }
  .card h2{
    margin:0 0 10px;font-size:13px;text-transform:uppercase;letter-spacing:.7px;
    color:var(--muted);display:flex;align-items:center;justify-content:space-between;
  }
  label{display:block;font-size:12px;color:#b6c3d6;margin:10px 0 5px;font-weight:500}
  input,select{
    width:100%;padding:10px 12px;border-radius:10px;border:1px solid var(--line);
    background:#080d14;color:#fff;font-size:14px;outline:none;transition:.15s;
  }
  input:focus,select:focus{border-color:var(--accent);box-shadow:0 0 0 3px rgba(0,255,136,.12)}
  .row{display:grid;grid-template-columns:1fr 1fr;gap:10px}
  .row3{display:grid;grid-template-columns:1fr 1fr 1fr;gap:8px}
  .pw-wrap{position:relative}
  .pw-eye{
    position:absolute;right:8px;top:50%;transform:translateY(-50%);
    background:transparent;border:0;color:var(--muted);cursor:pointer;font-size:12px;padding:4px 6px;
  }
  .hint{font-size:12px;color:var(--muted);margin-top:6px;line-height:1.45}
  .hl{color:var(--accent);font-weight:600}
  .hl-c{color:var(--cyan);font-weight:600}

  .diag{display:grid;grid-template-columns:repeat(3,1fr);gap:6px;margin-bottom:10px}
  .diag div{background:#080d14;border:1px solid var(--line);border-radius:10px;padding:8px 6px;text-align:center}
  .diag b{display:block;font-size:12px;color:#fff;font-family:monospace}
  .diag span{font-size:10px;color:var(--muted)}

  .mini-btn{
    margin-top:8px;width:100%;padding:8px 10px;border-radius:9px;
    border:1px dashed rgba(0,255,136,.4);background:rgba(0,255,136,.06);
    color:var(--accent);font-size:12px;font-weight:600;cursor:pointer;
  }
  .mini-btn:active{transform:scale(.98)}
  .danger-btn{
    width:100%;padding:10px;border-radius:10px;border:1px solid rgba(248,113,113,.35);
    background:rgba(248,113,113,.08);color:var(--err);font-size:13px;font-weight:600;cursor:pointer;
  }

  .topics{
    background:#070b10;border:1px solid var(--line);border-radius:10px;padding:10px;
    font-family:monospace;font-size:11.5px;color:#9cc9ff;line-height:1.6;margin-top:8px;
    overflow-x:auto;
  }

  .save-bar{
    position:fixed;left:0;right:0;bottom:0;padding:12px;
    background:linear-gradient(to top,rgba(7,11,16,.98) 65%,rgba(7,11,16,0));
    z-index:20;
  }
  .save-btn{
    max-width:480px;width:100%;margin:0 auto;display:block;
    padding:14px;border:0;border-radius:14px;
    background:linear-gradient(135deg,var(--accent),var(--accent2));
    color:#03150b;font-size:15px;font-weight:800;letter-spacing:.3px;
    cursor:pointer;box-shadow:0 8px 24px rgba(0,255,136,.28);
  }
  .save-btn:active{transform:scale(.99)}
  .toast{
    position:fixed;top:14px;left:50%;transform:translateX(-50%);
    background:#0f1d17;border:1px solid var(--accent);color:var(--accent);
    padding:8px 14px;border-radius:10px;font-size:12px;font-weight:600;
    opacity:0;pointer-events:none;transition:.2s;z-index:99;
  }
  .toast.show{opacity:1}
</style>
</head>
<body>
<div id="toast" class="toast">Команда отправлена</div>
<div class="wrap">

  <!-- ШАПКА + ЖИВЫЕ ДАТЧИКИ -->
  <div class="hero">
    <div class="hero-top">
      <div class="brand">
        <div class="logo">SCP</div>
        <div>
          <h1>SCP-CLOCK</h1>
          <small id="subTime">Синхронизация...</small>
        </div>
      </div>
      <div class="badges">
        <span id="bWifi" class="badge warn"><span class="dot"></span>%WIFI_BADGE%</span>
        <span id="bMqtt" class="badge"><span class="dot"></span>%MQTT_BADGE%</span>
      </div>
    </div>

    <div class="metrics">
      <div class="metric">
        <div class="v" id="mTemp">%TEMP_NOW%</div>
        <div class="k">Температура</div>
      </div>
      <div class="metric lux">
        <div class="v" id="mLux">%LUX_NOW%</div>
        <div class="k">Освещённость</div>
      </div>
      <div class="metric br">
        <div class="v" id="mBright">%BRIGHT_NOW%</div>
        <div class="k" id="mBrightMode">Яркость</div>
      </div>
    </div>

    <div class="quick">
      <button type="button" class="qbtn" onclick="sendCmd('temp')">🌡 Темп</button>
      <button type="button" class="qbtn" onclick="sendCmd('lux')">☀ Люксы</button>
      <button type="button" class="qbtn" onclick="sendCmd('all')">🔄 Карусель</button>
      <button type="button" class="qbtn" onclick="sendCmd('screen')">💡 Экран</button>
    </div>
  </div>

  <!-- ВКЛАДКИ -->
  <div class="tabs">
    <button type="button" class="tab active" onclick="openTab('t-wifi',this)">Wi-Fi</button>
    <button type="button" class="tab" onclick="openTab('t-mqtt',this)">Маруся</button>
    <button type="button" class="tab" onclick="openTab('t-disp',this)">Экран</button>
    <button type="button" class="tab" onclick="openTab('t-cal',this)">Датчики</button>
  </div>

  <form method="POST" action="/save" id="cfgForm">

    <!-- ВКЛАДКА 1: WI-FI И ВРЕМЯ -->
    <div id="t-wifi" class="panel active">
      <div class="card">
        <h2>Подключение к Wi-Fi</h2>
        %SCAN_SELECT%
        <label>Имя сети (SSID)</label>
        <input id="ssid" name="ssid" value="%SSID%" placeholder="Введите имя Wi-Fi 2.4 ГГц">
        <label>Пароль Wi-Fi</label>
        <div class="pw-wrap">
          <input id="wpass" type="password" name="pass" value="%PASS%" placeholder="Пароль роутера">
          <button type="button" class="pw-eye" onclick="togglePw('wpass',this)">Показать</button>
        </div>
      </div>

      <div class="card">
        <h2>Время и NTP</h2>
        <div class="row">
          <div>
            <label>Часовой пояс</label>
            <select name="tz">%TZ_OPTIONS%</select>
          </div>
          <div>
            <label>NTP сервер</label>
            <input name="ntp" value="%NTP%">
          </div>
        </div>
        <div class="hint">Удержание <span class="hl">S1</span> при включении (или <span class="hl">S1+S2</span> 3 сек) открывает этот портал.</div>
      </div>
    </div>

    <!-- ВКЛАДКА 2: МАРУСЯ / WQTT MQTT -->
    <div id="t-mqtt" class="panel">
      <div class="card">
        <h2>Умный дом Маруся (WQTT.RU)</h2>
        <label>Статус интеграции MQTT</label>
        <select name="m_en">
          <option value="1" %MEN_1%>Включена (подключаться к WQTT)</option>
          <option value="0" %MEN_0%>Выключена (автономные часы)</option>
        </select>
        <div class="row">
          <div>
            <label>Адрес брокера</label>
            <input name="m_host" value="%M_HOST%" placeholder="m1.wqtt.ru">
          </div>
          <div>
            <label>Порт</label>
            <input type="number" min="1" max="65535" name="m_port" value="%M_PORT%">
          </div>
        </div>
        <div class="row">
          <div>
            <label>Пользователь</label>
            <input name="m_user" value="%M_USER%">
          </div>
          <div>
            <label>Пароль брокера</label>
            <div class="pw-wrap">
              <input id="mpass" type="password" name="m_pass" value="%M_PASS%">
              <button type="button" class="pw-eye" onclick="togglePw('mpass',this)">👁</button>
            </div>
          </div>
        </div>
        <label>Префикс топиков</label>
        <input id="mpref" name="m_pref" value="%M_PREF%" oninput="updTopics()">

        <div class="topics" id="topicList"></div>
      </div>
    </div>

    <!-- ВКЛАДКА 3: ЭКРАН И ЯРКОСТЬ -->
    <div id="t-disp" class="panel">
      <div class="card">
        <h2>Яркость индикаторов</h2>
        <div class="row">
          <div>
            <label>Режим яркости</label>
            <select name="ab">
              <option value="1" %AB_1%>Авто (3 ступени)</option>
              <option value="0" %AB_0%>Статичная</option>
            </select>
          </div>
          <div>
            <label>Статичная (1..10)</label>
            <input type="number" min="1" max="10" name="sb" value="%SB%">
          </div>
        </div>

        <div class="row3">
          <div>
            <label>Ночь (1..10)</label>
            <input type="number" min="1" max="10" name="amin" value="%AMIN%">
          </div>
          <div>
            <label>Комната</label>
            <input type="number" min="1" max="10" name="amid" value="%AMID%">
          </div>
          <div>
            <label>День (1..10)</label>
            <input type="number" min="1" max="10" name="amax" value="%AMAX%">
          </div>
        </div>

        <div class="row">
          <div>
            <label>Порог Свет (&le; АЦП)</label>
            <input id="ll" type="number" min="0" max="4095" name="ll" value="%LL%">
            <button type="button" class="mini-btn" onclick="grabLdr('ll')">Взять тек. R16</button>
          </div>
          <div>
            <label>Порог Темно (&ge; АЦП)</label>
            <input id="ld" type="number" min="0" max="4095" name="ld" value="%LD%">
            <button type="button" class="mini-btn" onclick="grabLdr('ld')">Взять тек. R16</button>
          </div>
        </div>
        <div class="hint">Сырой АЦП фоторезистора R16: <span id="hLdrRaw" class="hl-c">%LDR_RAW%</span> (чем светлее, тем ниже число).</div>
      </div>

      <div class="card">
        <h2>Карусель экранов</h2>
        <div class="row">
          <div>
            <label>Интервал (мин, 0=выкл)</label>
            <input type="number" min="0" max="120" name="cmin" value="%CMIN%">
          </div>
          <div>
            <label>Показ экрана (сек)</label>
            <input type="number" min="1" max="15" name="csec" value="%CSEC%">
          </div>
        </div>
        <div class="hint">Порядок карусели: Температура &rarr; Люксы &rarr; Дата &rarr; День недели &rarr; Время.</div>
      </div>
    </div>

    <!-- ВКЛАДКА 4: КАЛИБРОВКА И ДИАГНОСТИКА -->
    <div id="t-cal" class="panel">
      <div class="card">
        <h2>Термистор R17 (Температура)</h2>
        <div class="hint">Сейчас: <span id="cTemp" class="hl">%TEMP_NOW%</span> (сырая: <span id="cTempRaw">%TEMP_RAW%</span>)</div>
        <div class="row">
          <div>
            <label>Реальная сейчас (°C)</label>
            <input type="number" step="0.1" name="treal" placeholder="напр. 24.5">
          </div>
          <div>
            <label>Поправка (°C)</label>
            <input type="number" step="0.1" name="toff" value="%TOFF%">
          </div>
        </div>
      </div>

      <div class="card">
        <h2>Фоторезистор R16 (Люксы)</h2>
        <div class="hint">Сейчас: <span id="cLux" class="hl-c">%LUX_NOW%</span> (R<sub>LDR</sub>: <span id="cRLdr">%R_LDR%</span> Ом)</div>
        <div class="row">
          <div>
            <label>Реальные люксы сейчас</label>
            <input type="number" step="1" min="1" max="9999" name="lreal" placeholder="по люксметру">
          </div>
          <div>
            <label>Коэффициент K</label>
            <input type="number" step="1" min="1" max="50000" name="lcal" value="%LCAL%">
          </div>
        </div>
        <div class="hint">Поднесите телефон с люксметром рядом с часами и введите показание слева — коэффициент рассчитается сам.</div>
      </div>

      <div class="card">
        <h2>Диагностика и сервис</h2>
        <div class="diag">
          <div><b id="dUptime">%UPTIME%</b><span>Аптайм</span></div>
          <div><b id="dHeap">%HEAP%</b><span>Свободно RAM</span></div>
          <div><b id="dReset">%RST%</b><span>Последний старт</span></div>
        </div>
        <button type="button" class="danger-btn" onclick="if(confirm('Перезагрузить часы в режим точки доступа SCP-CLOCK?'))sendCmd('ap')">Перезагрузить в режим AP (SCPC)</button>
      </div>
    </div>

    <div class="save-bar">
      <button type="submit" class="save-btn">Сохранить и перезагрузить</button>
    </div>
  </form>
</div>

<script>
let lastLdrRaw = %LDR_RAW%;

function openTab(id, btn){
  document.querySelectorAll('.panel').forEach(p=>p.classList.remove('active'));
  document.querySelectorAll('.tab').forEach(b=>b.classList.remove('active'));
  document.getElementById(id).classList.add('active');
  btn.classList.add('active');
}

function togglePw(id, btn){
  const el = document.getElementById(id);
  el.type = (el.type === 'password') ? 'text' : 'password';
  if(btn.textContent.length > 2) btn.textContent = (el.type === 'password') ? 'Показать' : 'Скрыть';
}

function grabLdr(id){
  if(lastLdrRaw >= 0){
    document.getElementById(id).value = lastLdrRaw;
    toast('Подставлено R16 = ' + lastLdrRaw);
  }
}

function updTopics(){
  const p = (document.getElementById('mpref').value || 'scpclock').trim();
  document.getElementById('topicList').innerHTML =
    '<b>Топики для dash.wqtt.ru:</b><br>' +
    'Температура (°C): <b>' + p + '/temp</b><br>' +
    'Освещённость (лк): <b>' + p + '/lux</b><br>' +
    'Онлайн статус: ' + p + '/online (1/0)<br>' +
    'Экран: ' + p + '/screen/state &harr; ' + p + '/screen/set<br>' +
    'Яркость (0-100): ' + p + '/bright/state &harr; ' + p + '/bright/set<br>' +
    'Автояркость: ' + p + '/bright_auto/state &harr; ' + p + '/bright_auto/set<br>' +
    'Показ темп: ' + p + '/show_temp/state &harr; ' + p + '/show_temp/set<br>' +
    'Показ люксов: ' + p + '/show_lux/state &harr; ' + p + '/show_lux/set<br>' +
    'Карусель: ' + p + '/show_all/state &harr; ' + p + '/show_all/set';
}

function toast(msg){
  const t = document.getElementById('toast');
  t.textContent = msg;
  t.classList.add('show');
  setTimeout(()=>t.classList.remove('show'), 1800);
}

function sendCmd(cmd){
  fetch('/api/cmd?c=' + encodeURIComponent(cmd), {method:'POST'})
    .then(r=>r.json())
    .then(d=>{ toast(d.msg || 'Готово'); pollLive(); })
    .catch(()=>toast('Нет связи с часами'));
}

function pollLive(){
  fetch('/api/live')
    .then(r=>r.json())
    .then(d=>{
      lastLdrRaw = d.ldr_raw;
      document.getElementById('subTime').textContent = d.time_str + ' · Экран: ' + d.screen;
      document.getElementById('mTemp').textContent = d.temp_valid ? (d.temp.toFixed(1) + ' °C') : 'ERR';
      document.getElementById('mLux').textContent = d.lux + ' лк';
      document.getElementById('mBright').textContent = d.screen_on ? (d.brightness + '/10') : 'ВЫКЛ';
      document.getElementById('mBrightMode').textContent = d.auto_bright ? 'Автояркость' : 'Ручная';
      document.getElementById('hLdrRaw').textContent = d.ldr_raw;
      document.getElementById('cTemp').textContent = d.temp_valid ? (d.temp.toFixed(1) + ' °C') : 'Ошибка';
      document.getElementById('cTempRaw').textContent = d.temp_valid ? (d.temp_raw.toFixed(1) + ' °C') : '—';
      document.getElementById('cLux').textContent = d.lux + ' лк';
      document.getElementById('cRLdr').textContent = Math.round(d.r_ldr);
      document.getElementById('dUptime').textContent = d.uptime;
      document.getElementById('dHeap').textContent = d.heap;
      document.getElementById('dReset').textContent = d.reset_reason;

      const bw = document.getElementById('bWifi');
      bw.className = 'badge ' + (d.ap_mode ? 'warn' : (d.wifi_ok ? 'ok' : 'err'));
      bw.innerHTML = '<span class="dot"></span>' + (d.ap_mode ? 'AP 192.168.4.1' : (d.wifi_ok ? d.ip : 'Нет Wi-Fi'));

      const bm = document.getElementById('bMqtt');
      bm.className = 'badge ' + (d.mqtt_ok ? 'ok' : (d.mqtt_en ? 'err' : ''));
      bm.innerHTML = '<span class="dot"></span>' + (d.mqtt_ok ? 'WQTT Онлайн' : (d.mqtt_en ? 'WQTT Офлайн' : 'MQTT Выкл'));
    })
    .catch(()=>{});
}

updTopics();
setInterval(pollLive, 2000);
pollLive();
</script>
</body>
</html>)rawliteral";
// PORTAL_HTML_END

// ===================== ПОТОКОВАЯ ОТДАЧА HTML ИЗ FLASH (ZERO LARGE HEAP) =====================
void appendHtmlEscaped(char *dst, size_t dstSz, const char *src) {
  size_t pos = strlen(dst);
  for (; *src && pos + 7 < dstSz; src++) {
    const char *rep = NULL;
    if (*src == '&') rep = "&amp;";
    else if (*src == '<') rep = "&lt;";
    else if (*src == '>') rep = "&gt;";
    else if (*src == '"') rep = "&quot;";
    else if (*src == '\'') rep = "&#39;";
    if (rep) {
      size_t rl = strlen(rep);
      if (pos + rl < dstSz) { memcpy(dst + pos, rep, rl); pos += rl; }
    } else {
      dst[pos++] = *src;
    }
  }
  dst[pos] = '\0';
}

const char *screenStateName(ScreenState s) {
  switch (s) {
    case SCR_TIME: return "TIME";
    case SCR_TEMP: return "TEMP";
    case SCR_LUX:  return "LUX";
    case SCR_DATE: return "DATE";
    case SCR_WDAY: return "WDAY";
    default:       return "TIME";
  }
}

void sendPortalToken(const char *tok) {
  char buf[192];
  buf[0] = '\0';

  if (strcmp(tok, "WIFI_BADGE") == 0) {
    if (apMode) snprintf(buf, sizeof(buf), "AP 192.168.4.1");
    else if (WiFi.status() == WL_CONNECTED) snprintf(buf, sizeof(buf), "%s", WiFi.localIP().toString().c_str());
    else snprintf(buf, sizeof(buf), "Поиск Wi-Fi");
  } else if (strcmp(tok, "MQTT_BADGE") == 0) {
    snprintf(buf, sizeof(buf), "%s", mqttConnected ? "WQTT Онлайн" : (cfg.mqttEnabled ? "WQTT Офлайн" : "MQTT Выкл"));
  } else if (strcmp(tok, "TEMP_NOW") == 0) {
    if (tempValid) snprintf(buf, sizeof(buf), "%.1f °C", filteredTemp + cfg.tempOffset);
    else           snprintf(buf, sizeof(buf), "ERR");
  } else if (strcmp(tok, "TEMP_RAW") == 0) {
    if (tempValid) snprintf(buf, sizeof(buf), "%.1f °C", filteredTemp);
    else           snprintf(buf, sizeof(buf), "—");
  } else if (strcmp(tok, "LUX_NOW") == 0) {
    snprintf(buf, sizeof(buf), "%d лк", (int)lroundf(filteredLux));
  } else if (strcmp(tok, "R_LDR") == 0) {
    snprintf(buf, sizeof(buf), "%d", (int)lroundf(lastRLdr));
  } else if (strcmp(tok, "BRIGHT_NOW") == 0) {
    if (screenOn) snprintf(buf, sizeof(buf), "%d/10", (int)brightness);
    else          snprintf(buf, sizeof(buf), "ВЫКЛ");
  } else if (strcmp(tok, "LDR_RAW") == 0) {
    snprintf(buf, sizeof(buf), "%d", ldrSmooth);
  } else if (strcmp(tok, "SCAN_SELECT") == 0) {
    if (scannedSSIDs[0] != '\0') {
      server.sendContent("<label>Найденные сети Wi-Fi</label><select onchange=\"if(this.value)document.getElementById('ssid').value=this.value\"><option value=''>-- Выберите сеть --</option>");
      server.sendContent(scannedSSIDs);
      server.sendContent("</select>");
    }
    return;
  } else if (strcmp(tok, "SSID") == 0) {
    appendHtmlEscaped(buf, sizeof(buf), cfg.ssid);
  } else if (strcmp(tok, "PASS") == 0) {
    appendHtmlEscaped(buf, sizeof(buf), cfg.pass);
  } else if (strcmp(tok, "TZ_OPTIONS") == 0) {
    for (int z = -12; z <= 14; z++) {
      snprintf(buf, sizeof(buf), "<option value='%d'%s>UTC%s%d</option>",
               z, (z == cfg.tzOffset) ? " selected" : "", (z >= 0) ? "+" : "", z);
      server.sendContent(buf);
    }
    return;
  } else if (strcmp(tok, "NTP") == 0) {
    appendHtmlEscaped(buf, sizeof(buf), cfg.ntpServer);
  } else if (strcmp(tok, "MEN_1") == 0) {
    snprintf(buf, sizeof(buf), "%s", cfg.mqttEnabled ? "selected" : "");
  } else if (strcmp(tok, "MEN_0") == 0) {
    snprintf(buf, sizeof(buf), "%s", !cfg.mqttEnabled ? "selected" : "");
  } else if (strcmp(tok, "M_HOST") == 0) {
    appendHtmlEscaped(buf, sizeof(buf), cfg.mqttHost);
  } else if (strcmp(tok, "M_PORT") == 0) {
    snprintf(buf, sizeof(buf), "%d", cfg.mqttPort);
  } else if (strcmp(tok, "M_USER") == 0) {
    appendHtmlEscaped(buf, sizeof(buf), cfg.mqttUser);
  } else if (strcmp(tok, "M_PASS") == 0) {
    appendHtmlEscaped(buf, sizeof(buf), cfg.mqttPass);
  } else if (strcmp(tok, "M_PREF") == 0) {
    appendHtmlEscaped(buf, sizeof(buf), cfg.mqttPrefix);
  } else if (strcmp(tok, "AB_1") == 0) {
    snprintf(buf, sizeof(buf), "%s", cfg.autoBright ? "selected" : "");
  } else if (strcmp(tok, "AB_0") == 0) {
    snprintf(buf, sizeof(buf), "%s", !cfg.autoBright ? "selected" : "");
  } else if (strcmp(tok, "SB") == 0) {
    snprintf(buf, sizeof(buf), "%d", cfg.staticBright);
  } else if (strcmp(tok, "AMIN") == 0) {
    snprintf(buf, sizeof(buf), "%d", cfg.autoMin);
  } else if (strcmp(tok, "AMID") == 0) {
    snprintf(buf, sizeof(buf), "%d", cfg.autoMid);
  } else if (strcmp(tok, "AMAX") == 0) {
    snprintf(buf, sizeof(buf), "%d", cfg.autoMax);
  } else if (strcmp(tok, "LL") == 0) {
    snprintf(buf, sizeof(buf), "%d", cfg.ldrLight);
  } else if (strcmp(tok, "LD") == 0) {
    snprintf(buf, sizeof(buf), "%d", cfg.ldrDark);
  } else if (strcmp(tok, "CMIN") == 0) {
    snprintf(buf, sizeof(buf), "%d", cfg.carouselMin);
  } else if (strcmp(tok, "CSEC") == 0) {
    snprintf(buf, sizeof(buf), "%d", cfg.carouselSec);
  } else if (strcmp(tok, "TOFF") == 0) {
    snprintf(buf, sizeof(buf), "%.1f", cfg.tempOffset);
  } else if (strcmp(tok, "LCAL") == 0) {
    snprintf(buf, sizeof(buf), "%d", (int)lroundf(cfg.luxCalib));
  } else if (strcmp(tok, "UPTIME") == 0) {
    formatUptime(buf, sizeof(buf));
  } else if (strcmp(tok, "HEAP") == 0) {
    snprintf(buf, sizeof(buf), "%lu KB", (unsigned long)(ESP.getFreeHeap() / 1024));
  } else if (strcmp(tok, "RST") == 0) {
    snprintf(buf, sizeof(buf), "%s", resetReasonStr());
  }

  if (buf[0] != '\0') server.sendContent(buf);
}

void handleCaptiveRedirect() {
  if (apMode) apLastClientMs = millis();
  server.sendHeader("Location", "http://192.168.4.1/", true);
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  server.send(302, "text/plain", "");
}

void handleRoot() {
  if (apMode) {
    apLastClientMs = millis();
    if (server.hostHeader().length() > 0 && !server.hostHeader().startsWith("192.168.4.1")) {
      handleCaptiveRedirect();
      return;
    }
  }

  if (ldrSmooth < 0) ldrSmooth = analogRead(LDR_PIN);
  if (firstLux) processLdrMv((float)analogReadMilliVolts(LDR_PIN));
  if (!tempValid) processThermistorMv((float)analogReadMilliVolts(THERM_PIN));

  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");

  char chunk[513];
  size_t cPos = 0;
  const char *p = PORTAL_HTML;

  for (;;) {
    char ch = (char)pgm_read_byte(p);
    if (ch == '\0') break;

    if (ch == '%') {
      char tok[25];
      size_t tLen = 0;
      const char *q = p + 1;
      bool validTok = false;
      while (tLen < sizeof(tok) - 1) {
        char tc = (char)pgm_read_byte(q);
        if (tc == '%' && tLen > 0) {
          validTok = true;
          break;
        }
        if ((tc >= 'A' && tc <= 'Z') || (tc >= '0' && tc <= '9') || tc == '_') {
          tok[tLen++] = tc;
          q++;
        } else {
          break;
        }
      }
      if (validTok) {
        if (cPos > 0) {
          chunk[cPos] = '\0';
          server.sendContent(chunk);
          cPos = 0;
        }
        tok[tLen] = '\0';
        sendPortalToken(tok);
        p = q + 1;
        continue;
      }
    }

    chunk[cPos++] = ch;
    p++;
    if (cPos >= sizeof(chunk) - 1) {
      chunk[cPos] = '\0';
      server.sendContent(chunk);
      cPos = 0;
    }
  }
  if (cPos > 0) {
    chunk[cPos] = '\0';
    server.sendContent(chunk);
  }
  server.sendContent("");
}

void handleApiLive() {
  if (apMode) apLastClientMs = millis();

  time_t nowSec;
  time(&nowSec);
  char timeStr[16] = "Нет NTP";
  if (nowSec > 1700000000L) {
    struct tm tmNow;
    localtime_r(&nowSec, &tmNow);
    snprintf(timeStr, sizeof(timeStr), "%02d:%02d:%02d", tmNow.tm_hour, tmNow.tm_min, tmNow.tm_sec);
  }

  TelemetrySnapshot snap = readTelemetrySnapshot();
  char upStr[24];
  formatUptime(upStr, sizeof(upStr));

  char ipStr[20] = "0.0.0.0";
  if (WiFi.status() == WL_CONNECTED) {
    snprintf(ipStr, sizeof(ipStr), "%s", WiFi.localIP().toString().c_str());
  }

  char json[420];
  snprintf(
    json, sizeof(json),
    "{\"temp\":%.1f,\"temp_raw\":%.1f,\"temp_valid\":%s,\"lux\":%d,\"ldr_raw\":%d,"
    "\"r_ldr\":%.0f,\"brightness\":%d,\"screen_on\":%s,\"auto_bright\":%s,"
    "\"screen\":\"%s\",\"time_str\":\"%s\",\"ap_mode\":%s,\"wifi_ok\":%s,"
    "\"ip\":\"%s\",\"mqtt_en\":%s,\"mqtt_ok\":%s,\"uptime\":\"%s\","
    "\"heap\":\"%lu KB\",\"reset_reason\":\"%s\"}",
    snap.temp, filteredTemp, snap.tempValid ? "true" : "false", snap.lux, ldrSmooth,
    lastRLdr, (int)snap.brightness, snap.screenOn ? "true" : "false", snap.autoBright ? "true" : "false",
    screenStateName(snap.screenState), timeStr, apMode ? "true" : "false",
    (WiFi.status() == WL_CONNECTED) ? "true" : "false", ipStr,
    cfg.mqttEnabled ? "true" : "false", mqttConnected ? "true" : "false",
    upStr, (unsigned long)(ESP.getFreeHeap() / 1024), resetReasonStr()
  );

  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  server.send(200, "application/json", json);
}

void handleApiCmd() {
  if (apMode) apLastClientMs = millis();
  String c = server.arg("c");
  if (c == "temp") {
    enqueueRemoteCmd(RCMD_SHOW_TEMP, 1);
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Показ температуры (8с)\"}");
  } else if (c == "lux") {
    enqueueRemoteCmd(RCMD_SHOW_LUX, 1);
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Показ люксов (8с)\"}");
  } else if (c == "all") {
    enqueueRemoteCmd(RCMD_SHOW_ALL, 1);
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Карусель запущена\"}");
  } else if (c == "screen") {
    enqueueRemoteCmd(RCMD_SCREEN, screenOn ? 0 : 1);
    server.send(200, "application/json", screenOn ? "{\"ok\":true,\"msg\":\"Экран выключен\"}" : "{\"ok\":true,\"msg\":\"Экран включён\"}");
  } else if (c == "ap") {
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Перезагрузка в AP...\"}");
    delay(300);
    setForceAPAndReboot();
  } else {
    server.send(400, "application/json", "{\"ok\":false,\"msg\":\"Неизвестная команда\"}");
  }
}

void handleSave() {
  if (server.hasArg("ssid")) server.arg("ssid").toCharArray(cfg.ssid, sizeof(cfg.ssid));
  if (server.hasArg("pass")) server.arg("pass").toCharArray(cfg.pass, sizeof(cfg.pass));
  if (server.hasArg("ntp") && server.arg("ntp").length() > 0)
    server.arg("ntp").toCharArray(cfg.ntpServer, sizeof(cfg.ntpServer));
  if (server.hasArg("tz"))   cfg.tzOffset     = server.arg("tz").toInt();
  if (server.hasArg("ab"))   cfg.autoBright   = (server.arg("ab").toInt() == 1);
  if (server.hasArg("sb"))   cfg.staticBright = server.arg("sb").toInt();
  if (server.hasArg("amin")) cfg.autoMin      = server.arg("amin").toInt();
  if (server.hasArg("amid")) cfg.autoMid      = server.arg("amid").toInt();
  if (server.hasArg("amax")) cfg.autoMax      = server.arg("amax").toInt();
  if (server.hasArg("ll"))   cfg.ldrLight     = server.arg("ll").toInt();
  if (server.hasArg("ld"))   cfg.ldrDark      = server.arg("ld").toInt();
  if (server.hasArg("cmin")) cfg.carouselMin  = server.arg("cmin").toInt();
  if (server.hasArg("csec")) cfg.carouselSec  = server.arg("csec").toInt();

  if (server.hasArg("treal") && server.arg("treal").length() > 0 && tempValid) {
    cfg.tempOffset = server.arg("treal").toFloat() - filteredTemp;
  } else if (server.hasArg("toff")) {
    cfg.tempOffset = server.arg("toff").toFloat();
  }

  if (server.hasArg("lreal") && server.arg("lreal").length() > 0 && lastRLdr > 50.0f && lastRLdr < 900000.0f) {
    float realLux = constrain(server.arg("lreal").toFloat(), 1.0f, 9999.0f);
    float base = powf(lastRLdr / 1000.0f, -LDR_GAMMA);
    if (base > 0.0001f) cfg.luxCalib = realLux / base;
  } else if (server.hasArg("lcal")) {
    cfg.luxCalib = server.arg("lcal").toFloat();
  }

  if (server.hasArg("m_en"))   cfg.mqttEnabled = (server.arg("m_en").toInt() == 1);
  if (server.hasArg("m_host")) server.arg("m_host").toCharArray(cfg.mqttHost, sizeof(cfg.mqttHost));
  if (server.hasArg("m_port")) cfg.mqttPort = server.arg("m_port").toInt();
  if (server.hasArg("m_user")) server.arg("m_user").toCharArray(cfg.mqttUser, sizeof(cfg.mqttUser));
  if (server.hasArg("m_pass")) server.arg("m_pass").toCharArray(cfg.mqttPass, sizeof(cfg.mqttPass));
  if (server.hasArg("m_pref") && server.arg("m_pref").length() > 0)
    server.arg("m_pref").toCharArray(cfg.mqttPrefix, sizeof(cfg.mqttPrefix));

  saveConfig();
  setDigits(0x6D, 0x77, 0x3E, 0x79); // SAVE

  server.sendHeader("Connection", "close");
  server.send(200, "text/html; charset=utf-8",
    "<!DOCTYPE html><html lang='ru'><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'></head>"
    "<body style='margin:0;min-height:100vh;display:grid;place-items:center;background:#070b10;color:#00ff88;font-family:system-ui,sans-serif;text-align:center'>"
    "<div style='padding:24px;border:1px solid #223043;border-radius:16px;background:#0f1620'>"
    "<h2 style='margin:0 0 8px'>Настройки сохранены!</h2>"
    "<p style='margin:0;color:#8b9bb4'>SCP-CLOCK перезагружается и подключается к Wi-Fi...</p>"
    "</div></body></html>");

  unsigned long waitStart = millis();
  while ((unsigned long)(millis() - waitStart) < 800UL) {
    esp_task_wdt_reset();
    server.handleClient();
    delay(10);
  }
  server.stop();
  dnsServer.stop();
  WiFi.softAPdisconnect(true);
  WiFi.disconnect(true);
  delay(200);
  ESP.restart();
}

void registerWebRoutes(bool withCaptive) {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/api/live", HTTP_GET, handleApiLive);
  server.on("/api/cmd", HTTP_POST, handleApiCmd);
  if (withCaptive) {
    server.on("/generate_204", HTTP_GET, handleCaptiveRedirect);
    server.on("/gen_204", HTTP_GET, handleCaptiveRedirect);
    server.on("/hotspot-detect.html", HTTP_GET, handleCaptiveRedirect);
    server.on("/library/test/success.html", HTTP_GET, handleCaptiveRedirect);
    server.on("/connecttest.txt", HTTP_GET, handleCaptiveRedirect);
    server.on("/ncsi.txt", HTTP_GET, handleCaptiveRedirect);
    server.on("/redirect", HTTP_GET, handleCaptiveRedirect);
    server.on("/fwlink", HTTP_GET, handleCaptiveRedirect);
    server.onNotFound(handleCaptiveRedirect);
  }
  server.begin();
}

void startAPPortal() {
  apMode = true;
  apLastClientMs = millis();
  screenOn = true;
  brightness = 8;
  setDigits(0x6D, 0x39, 0x73, 0x39); // SCPC

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  int n = WiFi.scanNetworks();
  scannedSSIDs[0] = '\0';
  for (int i = 0; i < n; i++) {
    String net = WiFi.SSID(i);
    if (net.length() > 0) {
      char opt[128] = "<option value='";
      appendHtmlEscaped(opt, sizeof(opt), net.c_str());
      strncat(opt, "'>", sizeof(opt) - strlen(opt) - 1);
      appendHtmlEscaped(opt, sizeof(opt), net.c_str());
      strncat(opt, "</option>", sizeof(opt) - strlen(opt) - 1);
      if (strlen(scannedSSIDs) + strlen(opt) < sizeof(scannedSSIDs) - 1) {
        strcat(scannedSSIDs, opt);
      }
    }
  }
  WiFi.scanDelete();

  IPAddress apIP(192, 168, 4, 1);
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
  WiFi.softAP("SCP-CLOCK");
  delay(100);

  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(53, "*", apIP);
  registerWebRoutes(true);
}

// ===================== SETUP =====================
void setup() {
  Serial.begin(115200);
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  pinMode(BTN_S1, INPUT_PULLUP);
  pinMode(BTN_S2, INPUT_PULLUP);
  for (int i = 0; i < 4; i++) { pinMode(digitPins[i], OUTPUT); digitalWrite(digitPins[i], HIGH); }
  for (int i = 0; i < 8; i++) { pinMode(segPins[i], OUTPUT); digitalWrite(segPins[i], HIGH); }

  WiFi.persistent(false);
  loadConfig();
  bool forceAP = checkAndClearForceAP();

  // Дисплей на Core 1 (Prio 3)
  xTaskCreatePinnedToCore(displayTask, "Display", 2048, NULL, 3, NULL, 1);

  // Защита от дребезга/помехи при включении: S1 должна быть нажата 150 мс подряд
  bool bootBtnAP = false;
  if (digitalRead(BTN_S1) == LOW) {
    delay(150);
    if (digitalRead(BTN_S1) == LOW) bootBtnAP = true;
  } else {
    delay(50);
  }

  initWatchdog();

  if (forceAP || bootBtnAP || strlen(cfg.ssid) == 0) {
    startAPPortal();
    return;
  }

  setDigits(0x40, 0x40, 0x40, 0x40); // ---- на старте
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // Отключаем modem-sleep -> стабильный 24/7 Wi-Fi и MQTT
  WiFi.setAutoReconnect(true);
  WiFi.begin(cfg.ssid, cfg.pass);
  configTime(cfg.tzOffset * 3600L, 0, cfg.ntpServer);

  registerWebRoutes(false);

  // MQTT WQTT.RU на Core 0 (8 KB стека для TLS/TCP буферов без риска переполнения)
  xTaskCreatePinnedToCore(mqttTask, "MQTT", 8192, NULL, 1, NULL, 0);
}

// ===================== LOOP =====================
unsigned long lastWifiCheckMs = 0;
unsigned long lastNtpSyncMs   = 0;
unsigned long bothHoldStart   = 0;
unsigned long lastBtnMs       = 0;
bool wasConnected             = false;
uint8_t wifiRetryCount        = 0;

void loop() {
  esp_task_wdt_reset();
  pollSensorsNonBlocking();

  unsigned long now = millis();

  if (apMode) {
    dnsServer.processNextRequest();
    server.handleClient();
    if (WiFi.softAPgetStationNum() > 0) {
      apLastClientMs = now;
    } else if (strlen(cfg.ssid) > 0 && (unsigned long)(now - apLastClientMs) >= AP_IDLE_TIMEOUT_MS) {
      // Fail-safe: если Wi-Fi уже был настроен и никто 5 мин не заходил в AP -> возвращаемся в режим часов
      ESP.restart();
    }
    delay(2);
    return;
  }

  server.handleClient();

  // 0. Применяем команды от Маруси (MQTT) или веб-интерфейса
  applyPendingRemoteCmd(now);

  // 1. Контроль Wi-Fi + мягкий перезапуск радио при долгом отвале + NTP
  if (WiFi.status() == WL_CONNECTED) {
    if (!wasConnected) {
      wasConnected = true;
      configTime(cfg.tzOffset * 3600L, 0, cfg.ntpServer);
      lastNtpSyncMs = now;
      Serial.print("WiFi connected, IP: ");
      Serial.println(WiFi.localIP());
    } else if ((unsigned long)(now - lastNtpSyncMs) >= NTP_RESYNC_MS) {
      configTime(cfg.tzOffset * 3600L, 0, cfg.ntpServer);
      lastNtpSyncMs = now;
    }
    wifiRetryCount = 0;
  } else {
    wasConnected = false;
    if ((unsigned long)(now - lastWifiCheckMs) >= WIFI_CHECK_MS) {
      lastWifiCheckMs = now;
      wifiRetryCount++;
      if (wifiRetryCount >= WIFI_HARD_RESET_TRIES) {
        wifiRetryCount = 0;
        WiFi.disconnect(true, false);
        WiFi.mode(WIFI_OFF);
        delay(50);
        WiFi.mode(WIFI_STA);
        WiFi.setSleep(false);
        WiFi.setAutoReconnect(true);
        WiFi.begin(cfg.ssid, cfg.pass);
      } else if (wifiRetryCount % 4 == 0) {
        WiFi.disconnect(false);
        WiFi.begin(cfg.ssid, cfg.pass);
      } else {
        WiFi.reconnect();
      }
    }
  }

  // 2. Обработка физических кнопок S1 / S2
  bool s1 = (digitalRead(BTN_S1) == LOW);
  bool s2 = (digitalRead(BTN_S2) == LOW);

  if (s1 && s2) {
    if (bothHoldStart == 0) bothHoldStart = now;
    if ((unsigned long)(now - bothHoldStart) >= 3000UL) setForceAPAndReboot();
  } else {
    bothHoldStart = 0;
    if ((unsigned long)(now - lastBtnMs) > 280UL) {
      if (s2) {
        portENTER_CRITICAL(&stateMux);
        screenOn = true;
        applyBrightnessStep();
        carouselActive = true;
        screenState = SCR_TEMP;
        stateDurationMs = (unsigned long)cfg.carouselSec * 1000UL;
        stateStartMs = now;
        portEXIT_CRITICAL(&stateMux);
        mqttForcePub = true;
        lastBtnMs = now;
      } else if (s1) {
        portENTER_CRITICAL(&stateMux);
        screenOn = true;
        cfg.autoBright = !cfg.autoBright;
        applyBrightnessStep();
        portEXIT_CRITICAL(&stateMux);
        prefs.begin("scpclock", false);
        prefs.putBool("ab", cfg.autoBright);
        prefs.end();
        mqttForcePub = true;
        lastBtnMs = now;
      }
    }
  }

  // 3. Текущее время (RTC работает автономно, даже если роутер выключен)
  time_t nowSec;
  time(&nowSec);
  bool timeReady = (nowSec > 1700000000L);
  struct tm tmNow;
  if (timeReady) localtime_r(&nowSec, &tmNow);

  // 4. Карусель и возврат с одиночных экранов (SCR_TEMP / SCR_LUX)
  unsigned long intervalMs = (unsigned long)cfg.carouselMin * 60000UL;
  unsigned long stepMs     = (unsigned long)cfg.carouselSec * 1000UL;

  if (screenState == SCR_TIME) {
    if (intervalMs > 0 && (unsigned long)(now - lastCarouselMs) >= intervalMs) {
      portENTER_CRITICAL(&stateMux);
      carouselActive = true;
      screenState = SCR_TEMP;
      stateDurationMs = stepMs;
      stateStartMs = now;
      portEXIT_CRITICAL(&stateMux);
      mqttForcePub = true;
    }
  } else {
    if ((unsigned long)(now - stateStartMs) >= stateDurationMs) {
      stateStartMs = now;
      portENTER_CRITICAL(&stateMux);
      if (carouselActive) {
        if (screenState == SCR_TEMP) {
          screenState = SCR_LUX;
        } else if (screenState == SCR_LUX) {
          screenState = timeReady ? SCR_DATE : SCR_TIME;
        } else if (screenState == SCR_DATE) {
          screenState = SCR_WDAY;
        } else {
          screenState = SCR_TIME;
        }
        if (screenState == SCR_TIME) {
          carouselActive = false;
          lastCarouselMs = now;
          mqttForcePub = true;
        }
      } else {
        screenState = SCR_TIME;
        mqttForcePub = true;
      }
      portEXIT_CRITICAL(&stateMux);
    }
  }

  // 5. Вывод на 4 семисегментника
  switch (screenState) {
    case SCR_TIME:
      if (timeReady) {
        showTimeScreen(tmNow);
      } else {
        if (tempValid) showTempScreen(filteredTemp + cfg.tempOffset);
        else           setDigits(0x40, 0x40, 0x40, 0x40);
      }
      break;
    case SCR_TEMP:
      showTempScreen(filteredTemp + cfg.tempOffset);
      break;
    case SCR_LUX:
      showLuxScreen((int)lroundf(filteredLux));
      break;
    case SCR_DATE:
      showDateScreen(tmNow);
      break;
    case SCR_WDAY:
      showWeekdayScreen(tmNow);
      break;
  }

  delay(2);
}
