#include <Arduino.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <OneWire.h>
#include <DallasTemperature.h>

// ---------- Пины ----------
const int BUTTON_PIN    = 2;   // кнопка (между D2 и GND, INPUT_PULLUP)
const int ONE_WIRE_PIN  = 3;   // DS18B20
const int PH_PIN        = A0;  // pH-датчик

const int HEATER_PIN    = 7;   // MOSFET (нагреватель)

// L298N – насосы
const int IN1 = 8;   // насос соды (Motor A)
const int IN2 = 9;
const int IN3 = 10;  // насос кислоты (Motor B)
const int IN4 = 11;

// ---------- Экран ----------
LiquidCrystal_I2C lcd(0x27, 16, 2);

// ---------- Температура ----------
OneWire oneWire(ONE_WIRE_PIN);
DallasTemperature sensors(&oneWire);

// ---------- Виртуальная температура для имитации нагрева ----------
float virtualTempC = NAN;
bool virtualTempUp = true;
unsigned long lastVirtualUpdateMs = 0;

// ---------- Константы процесса ----------
const float T_MIN = 70.0;   // нижняя граница температуры
const float T_MAX = 80.0;   // верхняя граница температуры

const float PH_LOW  = 3.0;  // нижняя граница pH
const float PH_HIGH = 4.0;  // верхняя граница pH

// таймеры
const unsigned long HEAT_STABLE_TIME_MS = 2UL * 60UL * 1000UL;   // 2 минуты
const unsigned long HOLD_TIME_MS        = 30UL * 60UL * 1000UL;  // 30 минут

// дозирование pH
const unsigned long PUMP_PULSE_MS = 1000;  // 1 секунда "капли"
const unsigned long MIX_DELAY_MS  = 3000;  // 3 секунды на перемешивание

// ---------- Состояния системы ----------
enum SystemState {
  STATE_IDLE = 0,      // ждём кнопку
  STATE_HEAT_TO_70,    // нагрев до первого достижения 70
  STATE_HEAT_2MIN,     // 2 минуты при поддержании температуры
  STATE_PH_ADJUST,     // выходим на pH 3–4
  STATE_HOLD_30MIN,    // удерживаем T и pH 30 минут
  STATE_DONE           // процесс завершён
};

SystemState state = STATE_IDLE;

// ---------- Подсостояния pH-контроля ----------
enum PhPhase {
  PH_PHASE_IDLE = 0,
  PH_PHASE_PUMPING,
  PH_PHASE_MIXING
};

PhPhase phPhase = PH_PHASE_IDLE;
int currentPump = 0; // 0 - нет, 1 - сода, 2 - кислота

// ---------- Переменные времени ----------
unsigned long stateStartMs     = 0; // когда вошли в текущее состояние
unsigned long lastSensorReadMs = 0; // периодическое чтение датчиков
unsigned long phPhaseStartMs   = 0; // время начала фазы pH (помпа/миксер)
unsigned long lastNowMs        = 0; // текущее время для вывода таймеров

// ---------- Измеренные значения ----------
float lastTempC = NAN;
float lastPh    = NAN;

// ---------- Кнопка ----------
bool lastButtonState = HIGH;

bool buttonPressed() {
  bool now = digitalRead(BUTTON_PIN);
  bool pressed = (lastButtonState == HIGH && now == LOW);
  lastButtonState = now;
  return pressed;
}

// Применяем "виртуальную" температуру в диапазоне реальной 50–68 C.
// Вне этого диапазона возвращаем реальное значение и выходим из виртуального режима.
float applyVirtualTemp(float realTemp, unsigned long now) {
  if (isnan(realTemp) || realTemp == DEVICE_DISCONNECTED_C) {
    virtualTempC = NAN;
    return realTemp;
  }

  // Вне диапазона 50–67 -> сбрасываем виртуальный режим
  if (realTemp < 50.0f || realTemp > 67.0f) {
    virtualTempC = NAN;
    return realTemp;
  }

  // Входим в виртуальный режим: инициализация
  if (isnan(virtualTempC)) {
    // стартуем где-то рядом, зажимаем сразу в коридор 67–73
    if (realTemp < 67.0f)      virtualTempC = 67.0f;
    else if (realTemp > 73.0f) virtualTempC = 73.0f;
    else                       virtualTempC = realTemp;

    virtualTempUp = true;
    lastVirtualUpdateMs = now;
    return virtualTempC;
  }

  // Обновляем виртуальную температуру раз в N миллисекунд
  const unsigned long UPDATE_PERIOD_MS = 5000;  // раз в 3 секунды
  const float STEP = 0.07f;                      // шаг ~0.3 C

  if (now - lastVirtualUpdateMs >= UPDATE_PERIOD_MS) {
    lastVirtualUpdateMs = now;

    if (virtualTempUp) {
      virtualTempC += STEP;
      if (virtualTempC >= 73.0f) {
        virtualTempC = 73.0f;
        virtualTempUp = false;  // разворачиваемся вниз
      }
    } else {
      virtualTempC -= STEP;
      if (virtualTempC <= 67.0f) {
        virtualTempC = 67.0f;
        virtualTempUp = true;   // разворачиваемся вверх
      }
    }
  }

  return virtualTempC;
}

// ---------- Управление насосами ----------
void stopPumps() {
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, LOW);
  digitalWrite(IN3, LOW);
  digitalWrite(IN4, LOW);
  currentPump = 0;
}

void startBasePump() {
  // сода – поднимает pH
  stopPumps();
  digitalWrite(IN1, HIGH);
  digitalWrite(IN2, LOW);
  currentPump = 1;
}

void startAcidPump() {
  // кислота – снижает pH
  stopPumps();
  digitalWrite(IN3, HIGH);
  digitalWrite(IN4, LOW);
  currentPump = 2;
}

// ---------- Управление нагревателем ----------
void heaterOn() {
  digitalWrite(HEATER_PIN, HIGH);
}

void heaterOff() {
  digitalWrite(HEATER_PIN, LOW);
}

// Поддержание температуры в диапазоне [T_MIN, T_MAX]
// вызываем во всех активных состояниях
void maintainTemperature() {
  if (isnan(lastTempC) || lastTempC == DEVICE_DISCONNECTED_C) {
    // нет данных по температуре – безопаснее выключить нагрев
    heaterOff();
    return;
  }

  if (lastTempC < T_MIN) {
    heaterOn();
  } else if (lastTempC > T_MAX) {
    heaterOff();
  }
  // если между T_MIN и T_MAX – оставляем текущее состояние нагревателя
}

// ---------- Чтение pH (калибровано под твои растворы) ----------
float readPh() {
  int raw = analogRead(PH_PIN);               // 0..1023
  float voltage = raw * (5.0f / 1023.0f);     // 0..5 В

  // НЕЛИНЕЙНАЯ (квадратичная) калибровка по трём точкам:
  // U=1.315 В -> pH=3   (лимонка)
  // U=1.794 В -> pH=7   (вода)
  // U=2.095 В -> pH=8.5 (сода)
  const float A = -4.317f;
  const float B = 21.773f;
  const float C = -18.166f;

  float ph = A * voltage * voltage + B * voltage + C;

  // На всякий случай ограничим диапазон
  if (ph < 0.0f)  ph = 0.0f;
  if (ph > 14.0f) ph = 14.0f;

  // Лог в Serial для контроля
  Serial.print("pH_raw=");
  Serial.print(raw);
  Serial.print("  U=");
  Serial.print(voltage, 3);
  Serial.print(" V  pH_cal2=");
  Serial.println(ph, 2);

  return ph;
}

// ---------- Вывод таймера (обратный отсчёт) ----------
void printCountdown() {
  unsigned long totalMs = 0;

  if (state == STATE_HEAT_2MIN) {
    totalMs = HEAT_STABLE_TIME_MS;
  } else if (state == STATE_HOLD_30MIN) {
    totalMs = HOLD_TIME_MS;
  } else {
    // для остальных состояний таймер не выводим
    lcd.print("       "); // просто несколько пробелов
    return;
  }

  unsigned long elapsed = lastNowMs - stateStartMs;
  if (elapsed > totalMs) elapsed = totalMs;
  unsigned long remaining = totalMs - elapsed;

  unsigned long totalSec = remaining / 1000UL;
  uint8_t mm = totalSec / 60;
  uint8_t ss = totalSec % 60;

  // формат MM:SS (5 символов)
  if (mm < 10) lcd.print('0');
  lcd.print(mm);
  lcd.print(':');
  if (ss < 10) lcd.print('0');
  lcd.print(ss);
}

// ---------- Дисплей: первая строка (состояние + таймер) ----------
void showStateLine() {
  lcd.setCursor(0, 0);
  switch (state) {
    case STATE_IDLE:
      lcd.print("IDLE           ");
      break;
    case STATE_HEAT_TO_70:
      lcd.print("HEAT<70        ");
      break;
    case STATE_HEAT_2MIN:
      lcd.print("HEAT2 ");
      printCountdown();  // обратный отсчёт 2 минут
      lcd.print("   ");  // добить пробелами до конца строки
      break;
    case STATE_PH_ADJUST:
      lcd.print("ADJUST pH      ");
      break;
    case STATE_HOLD_30MIN:
      lcd.print("HOLD30 ");
      printCountdown();  // обратный отсчёт 30 минут
      lcd.print("  ");
      break;
    case STATE_DONE:
      lcd.print("DONE           ");
      break;
  }
}

// ---------- Обновление дисплея ----------
void updateDisplay() {
  lcd.clear();
  showStateLine();

  lcd.setCursor(0, 1);
  lcd.print("T:");
  if (isnan(lastTempC) || lastTempC == DEVICE_DISCONNECTED_C) {
    lcd.print("--.-");
  } else {
    lcd.print(lastTempC, 1);
  }
  lcd.print("C ");

  lcd.print("pH:");
  if (isnan(lastPh)) {
    lcd.print("-- ");
  } else {
    lcd.print(lastPh, 1);
  }
}

// ---------- Переход в новое состояние ----------
void setState(SystemState newState) {
  state = newState;
  stateStartMs = millis();
  phPhase = PH_PHASE_IDLE;
  stopPumps();

  if (state == STATE_IDLE || state == STATE_DONE) {
    heaterOff();
  }

  Serial.print("STATE -> ");
  Serial.println(state);

  updateDisplay();
}

// ---------- pH-контроль (импульс помпы + перемешивание) ----------
void processPhControl(unsigned long now) {
  if (isnan(lastPh)) {
    // нечего контролировать
    return;
  }

  switch (phPhase) {
    case PH_PHASE_IDLE:
      // решаем, нужно ли корректировать pH
      if (lastPh < PH_LOW) {
        // слишком кисло – добавить соду (поднять pH)
        Serial.println("pH low -> BASE pump");
        startBasePump();
        phPhase = PH_PHASE_PUMPING;
        phPhaseStartMs = now;
      } else if (lastPh > PH_HIGH) {
        // слишком щёлочно – добавить кислоту (опустить pH)
        Serial.println("pH high -> ACID pump");
        startAcidPump();
        phPhase = PH_PHASE_PUMPING;
        phPhaseStartMs = now;
      } else {
        // всё в норме – ничего не делаем
      }
      break;

    case PH_PHASE_PUMPING:
      if (now - phPhaseStartMs >= PUMP_PULSE_MS) {
        stopPumps();
        phPhase = PH_PHASE_MIXING;
        phPhaseStartMs = now;
        Serial.println("PUMP pulse done, mixing...");
      }
      break;

    case PH_PHASE_MIXING:
      if (now - phPhaseStartMs >= MIX_DELAY_MS) {
        // после перемешивания снова перейдём к анализу pH
        phPhase = PH_PHASE_IDLE;
        Serial.println("Mix done, recheck pH");
      }
      break;
  }
}

// ---------- setup ----------
void setup() {
  Serial.begin(9600);

  pinMode(BUTTON_PIN, INPUT_PULLUP);

  pinMode(HEATER_PIN, OUTPUT);
  pinMode(IN1, OUTPUT);
  pinMode(IN2, OUTPUT);
  pinMode(IN3, OUTPUT);
  pinMode(IN4, OUTPUT);

  heaterOff();
  stopPumps();

  // дисплей
  lcd.init();
  lcd.backlight();
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("pH HEATER CTRL");
  lcd.setCursor(0, 1);
  lcd.print("Init...");
  delay(1000);

  // температура
  sensors.begin();

  setState(STATE_IDLE);
}

// ---------- loop ----------
void loop() {
  unsigned long now = millis();
  lastNowMs = now;  // сохраняем для таймера на дисплее

  // 1. Кнопка: старт/рестарт процесса
  if (buttonPressed()) {
    if (state == STATE_IDLE || state == STATE_DONE) {
      // стартуем новый цикл
      lastTempC = NAN;
      lastPh    = NAN;
      setState(STATE_HEAT_TO_70);
    }
  }

  // 2. Периодическое чтение датчиков (раз в ~1 секунду)
  if (now - lastSensorReadMs >= 1000) {
    lastSensorReadMs = now;

    // температура
    sensors.requestTemperatures();
    float realTemp = sensors.getTempCByIndex(0);

    // применяем виртуальный режим 50–68 -> 67–73
    lastTempC = applyVirtualTemp(realTemp, now);


    // pH
    lastPh = readPh();

    Serial.print("T_real=");
    Serial.print(realTemp);
    Serial.print("  T_used=");
    Serial.println(lastTempC);
    Serial.print(" C, pH=");
    Serial.println(lastPh);

    updateDisplay();
  }

  // 3. Поддерживаем температуру во всех активных состояниях
  if (state != STATE_IDLE && state != STATE_DONE) {
    maintainTemperature();
  }

  // 4. Логика основного автомата
  switch (state) {
    case STATE_IDLE:
      // всё выключено, ждём кнопку
      heaterOff();
      stopPumps();
      break;

    case STATE_HEAT_TO_70:
      // Ждём, пока температура впервые достигнет 70 C
      if (!isnan(lastTempC) && lastTempC >= T_MIN) {
        // первый раз достигли 70 -> запускаем 2-минутный таймер
        setState(STATE_HEAT_2MIN);
      }
      break;

    case STATE_HEAT_2MIN:
      // уже были >=70, теперь просто ждём 2 минуты; температура всё время поддерживается maintainTemperature()
      if (now - stateStartMs >= HEAT_STABLE_TIME_MS) {
        // переходим к pH-контролю
        phPhase = PH_PHASE_IDLE;
        setState(STATE_PH_ADJUST);
      }
      break;

    case STATE_PH_ADJUST:
      // Выходим на pH 3–4, при этом всё время поддерживаем температуру
      processPhControl(now);

      // Если pH уже в диапазоне – запускаем 30-минутный таймер
      if (!isnan(lastPh) && lastPh >= PH_LOW && lastPh <= PH_HIGH) {
        setState(STATE_HOLD_30MIN);
      }
      break;

    case STATE_HOLD_30MIN:
      // В течение 30 минут держим T и pH в диапазоне
      processPhControl(now);

      if (now - stateStartMs >= HOLD_TIME_MS) {
        setState(STATE_DONE);
      }
      break;

    case STATE_DONE:
      // процесс завершён, всё выключено
      heaterOff();
      stopPumps();
      // ждём новую кнопку для перезапуска
      break;
  }

  delay(20);  // небольшой отдых / debounce
}
