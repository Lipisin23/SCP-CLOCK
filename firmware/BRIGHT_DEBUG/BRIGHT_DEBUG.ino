/*
 * BRIGHT_DEBUG (ESP32) — Простой стенд для подбора MIN и MAX яркости 7-сегментников
 *
 * Подключение и логика дисплея 1-в-1 как в SCP_CLOCK_ESP32.ino.
 * Откройте Монитор порта (Serial Monitor) на скорости 115200 бод (любое окончание строки).
 *
 * Команды в Мониторе порта:
 *   число 0..2000  -> задать длительность свечения в мкс (напр.: 10, 25, 380, 2000)
 *   +  /  -        -> чуть ярче / чуть темнее (шаг подбирается автоматически)
 *   ++ / --        -> точная подстройка ровно на +1 / -1 мкс (удобно для ночного MIN)
 *   8              -> режим "88.8.8" (все сегменты и точки)
 *   n              -> режим показа текущего числа мкс на экране (по умолчанию)
 *   min            -> запомнить текущее мкс как MIN (или: min 18)
 *   max            -> запомнить текущее мкс как MAX (или: max 2000)
 *   p              -> вывести готовую строку MIN/MAX для отправки в чат
 */

#include <Arduino.h>

// ===================== ПИНЫ (КАК В SCP_CLOCK_ESP32) =====================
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

#define LDR_PIN 34

const uint8_t DIGITS[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};

volatile uint16_t curUs   = 25;    // 0 = выкл, 1..1999 мкс, 2000 = максимум
volatile bool     modeAll = false; // false = число curUs, true = 88.8.8
volatile uint8_t  displayBuf[4] = {0, 0, 0, 0};

int savedMinUs = -1;
int savedMaxUs = -1;

// ===================== ДИСПЛЕЙ (1-В-1 КАК В ОСНОВНОЙ ПРОШИВКЕ) =====================
inline uint8_t flip180(uint8_t m) {
  return ((m & 0x07) << 3) | ((m & 0x38) >> 3) | (m & 0xC0);
}

void displayTask(void *pvParameters) {
  uint8_t cur = 0;
  for (;;) {
    for (int i = 0; i < 4; i++) digitalWrite(digitPins[i], HIGH);

    uint8_t mask = displayBuf[cur];
    if (cur == 2) mask = flip180(mask);

    uint16_t us = curUs;
    if (us > 2000) us = 2000;

    if (us > 0 && mask != 0) {
      for (int s = 0; s < 8; s++) {
        digitalWrite(segPins[s], ((mask >> s) & 1) ? LOW : HIGH);
      }
      digitalWrite(digitPins[cur], LOW);
      if (us < 2000) {
        delayMicroseconds(us);
        digitalWrite(digitPins[cur], HIGH);
      }
    }
    cur = (cur + 1) & 3;
    vTaskDelay(2);
  }
}

void updateDisplay() {
  if (modeAll) {
    for (int i = 0; i < 4; i++) displayBuf[i] = 0xFF;
    return;
  }
  uint16_t v = curUs;
  displayBuf[0] = (v >= 1000) ? DIGITS[(v / 1000) % 10] : 0x00;
  displayBuf[1] = (v >= 100)  ? DIGITS[(v / 100) % 10]  : 0x00;
  displayBuf[2] = (v >= 10)   ? DIGITS[(v / 10) % 10]   : 0x00;
  displayBuf[3] = DIGITS[v % 10];
}

void printStatus() {
  Serial.print(F("Яркость: "));
  Serial.print(curUs);
  Serial.print(F(" мкс | Экран: "));
  Serial.print(modeAll ? F("88.8.8") : F("число"));
  Serial.print(F(" | R16(АЦП): "));
  Serial.println(analogRead(LDR_PIN));
}

void printResult() {
  Serial.println(F("\n===== СКОПИРУЙТЕ И ОТПРАВЬТЕ В ЧАТ ====="));
  Serial.print(F("MIN="));
  Serial.print(savedMinUs >= 0 ? savedMinUs : (int)curUs);
  Serial.print(F(" MAX="));
  Serial.println(savedMaxUs >= 0 ? savedMaxUs : 2000);
  Serial.println(F("========================================\n"));
}

void printHelp() {
  Serial.println(F("\n--- BRIGHT_DEBUG (подбор яркости 0..2000 мкс) ---"));
  Serial.println(F("  0..2000  -> задать яркость в мкс (напр. 15, 25, 400, 2000)"));
  Serial.println(F("  + / -    -> ярче / темнее (автошаг)"));
  Serial.println(F("  ++ / --  -> точно на +1 / -1 мкс"));
  Serial.println(F("  8 / n    -> показать 88.8.8 / показать число мкс"));
  Serial.println(F("  min      -> запомнить текущее значение как MIN (или 'min 15')"));
  Serial.println(F("  max      -> запомнить текущее значение как MAX (или 'max 1800')"));
  Serial.println(F("  p        -> вывести строку MIN=... MAX=... для чата"));
  Serial.println(F("-------------------------------------------------\n"));
}

int stepDelta(uint16_t us) {
  if (us < 30)   return 2;
  if (us < 100)  return 5;
  if (us < 400)  return 20;
  if (us < 1000) return 50;
  return 100;
}

void handleLine(String line) {
  line.trim();
  line.toLowerCase();
  if (line.length() == 0) return;

  if (line == "h" || line == "help" || line == "?") {
    printHelp();
    return;
  }
  if (line == "p") {
    printResult();
    return;
  }
  if (line == "8") {
    modeAll = true;
    updateDisplay();
    printStatus();
    return;
  }
  if (line == "n") {
    modeAll = false;
    updateDisplay();
    printStatus();
    return;
  }
  if (line == "++") {
    if (curUs < 2000) curUs++;
    updateDisplay();
    printStatus();
    return;
  }
  if (line == "--") {
    if (curUs > 0) curUs--;
    updateDisplay();
    printStatus();
    return;
  }
  if (line == "+") {
    int nxt = (int)curUs + stepDelta(curUs);
    curUs = (uint16_t)constrain(nxt, 0, 2000);
    updateDisplay();
    printStatus();
    return;
  }
  if (line == "-") {
    int nxt = (int)curUs - stepDelta(curUs);
    curUs = (uint16_t)constrain(nxt, 0, 2000);
    updateDisplay();
    printStatus();
    return;
  }
  if (line.startsWith("min")) {
    String arg = line.substring(3);
    arg.trim();
    savedMinUs = (arg.length() > 0) ? constrain(arg.toInt(), 1, 2000) : (int)curUs;
    Serial.print(F("Запомнили MIN = "));
    Serial.print(savedMinUs);
    Serial.println(F(" мкс"));
    if (savedMinUs >= 0 && savedMaxUs >= 0) printResult();
    return;
  }
  if (line.startsWith("max")) {
    String arg = line.substring(3);
    arg.trim();
    savedMaxUs = (arg.length() > 0) ? constrain(arg.toInt(), 1, 2000) : (int)curUs;
    Serial.print(F("Запомнили MAX = "));
    Serial.print(savedMaxUs);
    Serial.println(F(" мкс"));
    if (savedMinUs >= 0 && savedMaxUs >= 0) printResult();
    return;
  }

  // Проверка, что введено число 0..2000
  bool isNum = true;
  for (size_t i = 0; i < line.length(); i++) {
    if (!isDigit(line[i])) { isNum = false; break; }
  }
  if (isNum) {
    curUs = (uint16_t)constrain(line.toInt(), 0, 2000);
    updateDisplay();
    printStatus();
  } else {
    Serial.println(F("Неизвестная команда. Введите число 0..2000 или 'h' для справки."));
  }
}

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  for (int i = 0; i < 4; i++) { pinMode(digitPins[i], OUTPUT); digitalWrite(digitPins[i], HIGH); }
  for (int i = 0; i < 8; i++) { pinMode(segPins[i], OUTPUT); digitalWrite(segPins[i], HIGH); }

  updateDisplay();
  xTaskCreatePinnedToCore(displayTask, "Display", 2048, NULL, 3, NULL, 1);

  delay(300);
  printHelp();
  printStatus();
}

String rxBuf;

void loop() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\r' || c == '\n') {
      if (rxBuf.length() > 0) {
        handleLine(rxBuf);
        rxBuf = "";
      }
    } else if (rxBuf.length() < 32) {
      rxBuf += c;
    }
  }
  delay(10);
}
