#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Adafruit_BME280.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <esp32-hal-cpu.h>
#include <math.h>

//TODO 
// 1. переход на RTC для глубого сна: просыпаться раз в минуту, отправлять измерения. Раз в 5 минут отсылать данные по WiFi (главное потребление)
// 2. логирование на microSD
// 3. калибровка алгоритма прогнозирования
// 4. питание от батареи

// picocom -b 115200 /dev/cu.usbserial-10

constexpr int RAIN_PIN = 34;
constexpr int SCREEN_WIDTH = 128;
constexpr int SCREEN_HEIGHT = 64;
constexpr uint8_t OLED_ADDRESS = 0x3C;
constexpr uint32_t UPDATE_MS = 1000;
constexpr uint32_t HISTORY_MS = 60000;
constexpr uint32_t WARMUP_MS = 30UL * 60000;

constexpr char WIFI_SSID[] = "Kirpich";
constexpr char WIFI_PASSWORD[] = "1qaz2wsx";
constexpr char SERVER_URL[] = "http://10.65.11.44:8080/data";
constexpr uint32_t SEND_MS = 5000;
constexpr uint32_t WIFI_RETRY_MS = 15000;
uint32_t lastSend = 0;
uint32_t lastWifiRetry = 0;
bool hasSent = false;
bool wifiWasConnected = false;

constexpr bool WET_IS_LOW = true;
constexpr int WET_THRESHOLD = 2500;
constexpr int WET_HYSTERESIS = 150;

constexpr float HUMID_MEDIUM = 70.0f;
constexpr float HUMID_HIGH = 85.0f;
constexpr float PRESSURE_FALL = -0.5f;       // hPa/hour
constexpr float PRESSURE_FALL_FAST = -1.5f;  // hPa/hour

Adafruit_BME280 bme;
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
bool bmeReady = false;
bool oledReady = false;
bool plateWet = false;
bool firstUpdate = true;
uint32_t lastUpdate = 0;
uint32_t lastHistory = 0;

constexpr int HISTORY_SIZE = 61;
float pressureHistory[HISTORY_SIZE];
uint32_t timeHistory[HISTORY_SIZE];
int historyCount = 0;
int historyNext = 0;
float pressureSum = 0;
int pressureCount = 0;

bool i2cResponds(uint8_t address) {
  Wire.beginTransmission(address);
  return Wire.endTransmission() == 0;
}

void message(const char* text) {
  Serial.println(text);
  if (oledReady) {
    display.clearDisplay();
    display.setCursor(0, 0);
    display.println(text);
    display.display();
  }
}

int readRain() {
  uint32_t total = 0;
  for (int i = 0; i < 16; ++i) total += analogRead(RAIN_PIN);
  const int raw = total / 16;
  const int value = WET_IS_LOW ? raw : 4095 - raw;
  if (value < WET_THRESHOLD - WET_HYSTERESIS) plateWet = true;
  if (value > WET_THRESHOLD + WET_HYSTERESIS) plateWet = false;
  return raw;
}

void savePressure(float pressure, uint32_t now) {
  pressureSum += pressure;
  ++pressureCount;
  if (historyCount == 0 || now - lastHistory >= HISTORY_MS) {
    pressureHistory[historyNext] = pressureSum / pressureCount;
    timeHistory[historyNext] = now;
    historyNext = (historyNext + 1) % HISTORY_SIZE;
    if (historyCount < HISTORY_SIZE) ++historyCount;
    pressureSum = 0;
    pressureCount = 0;
    lastHistory = now;
  }
}

bool getPressureTrend(float& trend) {
  if (historyCount < 2) return false;
  const int oldest = historyCount < HISTORY_SIZE ? 0 : historyNext;
  const int newest = (historyNext + HISTORY_SIZE - 1) % HISTORY_SIZE;
  const uint32_t elapsed = timeHistory[newest] - timeHistory[oldest];
  if (elapsed < WARMUP_MS) return false;
  trend = (pressureHistory[newest] - pressureHistory[oldest]) *
          3600000.0f / elapsed;
  return true;
}

uint32_t warmupMinutesLeft(uint32_t now) {
  if (historyCount == 0) return (WARMUP_MS + 59999UL) / 60000UL;

  const int oldest = historyCount < HISTORY_SIZE ? 0 : historyNext;
  const uint32_t elapsed = now - timeHistory[oldest];

  if (elapsed >= WARMUP_MS) return 1;

  return (WARMUP_MS - elapsed + 59999UL) / 60000UL;
}

// TODO сделать числовой шкалой, больше для ui на сервере
const char* rainRisk(float humidity, float trend) {
  if ((humidity >= HUMID_MEDIUM && trend <= PRESSURE_FALL_FAST) ||
      (humidity >= HUMID_HIGH && trend <= PRESSURE_FALL)) return "HIGH";
  if (humidity >= HUMID_HIGH ||
      (humidity >= HUMID_MEDIUM && trend <= PRESSURE_FALL) ||
      trend <= PRESSURE_FALL_FAST) return "MEDIUM";
  return "LOW";
}

void maintainWiFi(uint32_t now) {
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !wifiWasConnected) {
    Serial.print("WiFi connected. ESP32 IP: ");
    Serial.println(WiFi.localIP());
  }
  if (!connected && wifiWasConnected) Serial.println("WiFi disconnected.");
  wifiWasConnected = connected;
  if (!connected && now - lastWifiRetry >= WIFI_RETRY_MS) {
    lastWifiRetry = now;
    Serial.println("WiFi: reconnecting...");
    WiFi.reconnect();
  }
}

void sendData(uint32_t now, int rainRaw, const char* error,
              float temperature, float humidity, float pressurePa,
              bool trendReady, float trend, unsigned int minutesLeft,
              const char* risk) {
  if (WiFi.status() != WL_CONNECTED) return;
  if (hasSent && now - lastSend < SEND_MS) return;
  hasSent = true;
  lastSend = now;

  char measurements[160];
  if (error[0]) {
    snprintf(measurements, sizeof(measurements),
             "\"temperature_c\":null,\"humidity_pct\":null,"
             "\"pressure_pa\":null,\"pressure_mmhg\":null");
  } else {
    snprintf(measurements, sizeof(measurements),
             "\"temperature_c\":%.2f,\"humidity_pct\":%.2f,"
             "\"pressure_pa\":%.2f,\"pressure_mmhg\":%.2f",
             temperature, humidity, pressurePa, pressurePa / 133.322f);
  }
  char trendText[32] = "null";
  if (trendReady) snprintf(trendText, sizeof(trendText), "%.3f", trend);
  char payload[640];
  const int length = snprintf(payload, sizeof(payload),
      "{\"uptime_ms\":%lu,%s,\"rain_adc\":%d,\"plate_wet\":%s,"
      "\"rain_risk\":\"%s\",\"trend_ready\":%s,\"dp_hpa_h\":%s,"
      "\"warmup_minutes_left\":%u,\"bme_ok\":%s,\"oled_ok\":%s,"
      "\"wifi_rssi_dbm\":%d,\"error\":\"%s\"}",
      (unsigned long)now, measurements, rainRaw, plateWet ? "true" : "false",
      risk, trendReady ? "true" : "false", trendText, minutesLeft,
      error[0] ? "false" : "true", oledReady ? "true" : "false",
      (int)WiFi.RSSI(), error);
  if (length < 0 || length >= (int)sizeof(payload)) {
    Serial.println("HTTP: payload too large.");
    return;
  }
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(400);
  http.setTimeout(400);
  if (!http.begin(client, SERVER_URL)) {
    Serial.println("HTTP: invalid server URL.");
    return;
  }
  http.addHeader("Content-Type", "application/json");
  const int status = http.POST((uint8_t*)payload, length);
  if (status >= 200 && status < 300) Serial.println("HTTP: data sent.");
  else Serial.printf("HTTP send failed: %d\n", status);
  http.end();
}

void updateStation(uint32_t now) {
  const int rainRaw = readRain();
  if (!bmeReady) {
    Serial.printf("Rain ADC: %d | Plate: %s\n", rainRaw,
                  plateWet ? "WET" : "DRY");
    message("BME280 not found\nCheck 0x76 / 0x77\nRestart after fix");
    sendData(now, rainRaw, "BME280 not found", 0, 0, 0,
             false, 0, 30, "UNKNOWN");
    return;
  }

  const float temperature = bme.readTemperature();
  const float humidity = bme.readHumidity();
  const float pressurePa = bme.readPressure();
  if (!isfinite(temperature) || !isfinite(humidity) ||
      !isfinite(pressurePa) || pressurePa <= 0 || humidity < 0 || humidity > 100) {
    historyCount = historyNext = pressureCount = 0;
    pressureSum = 0;
    message("BME280 read error\nCheck wiring");
    sendData(now, rainRaw, "BME280 read error", 0, 0, 0,
             false, 0, 30, "UNKNOWN");
    return;
  }

  savePressure(pressurePa / 100.0f, now);
  float trend = 0;
  const bool trendReady = getPressureTrend(trend);
  const char* risk = trendReady ? rainRisk(humidity, trend) : "WAIT";
  const unsigned int minutesLeft = trendReady ? 0 : warmupMinutesLeft(now);

  Serial.printf("Temp: %.1f C | Hum: %.1f %% | Press: %.1f mmHg | "
                "Rain ADC: %d | Plate: %s | Risk: %s",
                temperature, humidity, pressurePa / 133.322f,
                rainRaw, plateWet ? "WET" : "DRY", risk);
  if (trendReady) Serial.printf(" | dP: %+.2f hPa/h\n", trend);
  else Serial.printf(" | Ready in: %u min\n", minutesLeft);

  sendData(now, rainRaw, "", temperature, humidity, pressurePa,
           trendReady, trend, minutesLeft, risk);

  if (!oledReady) return;
  display.clearDisplay();
  display.setCursor(0, 0);
  display.printf("Temp: %.1f C\n", temperature);
  display.printf("Hum: %.1f %%\n", humidity);
  display.printf("Press: %.1f mmHg\n", pressurePa / 133.322f);
  display.printf("Plate: %s\n", plateWet ? "WET" : "DRY");
  display.printf("Rain risk: %s\n", risk);
  if (trendReady) display.printf("dP: %+.2f hPa/h", trend);
  else display.printf("Ready in: %u min", minutesLeft);
  display.display();
}

void setup() {
  const bool cpuOK = setCpuFrequencyMhz(160);
  Serial.begin(115200);
  delay(200);
  Wire.begin(21, 22);
  Wire.setClock(100000);
  pinMode(RAIN_PIN, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(RAIN_PIN, ADC_11db);

  if (i2cResponds(OLED_ADDRESS)) {
    oledReady = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS, true, false);
  }
  if (oledReady) {
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setTextWrap(false);
    Serial.println("OLED initialized; controller/resolution not verified.");
  } else {
    Serial.println("ERROR: OLED unavailable. Check address, wiring and model.");
  }

  if (!cpuOK || getCpuFrequencyMhz() != 160) {
    message("CPU error\nNeed 160 MHz");
    while (true) delay(1000);
  }
  Serial.println("CPU: 160 MHz. Rain risk is an experimental heuristic.");
  if (bme.begin(0x76, &Wire)) {
    bmeReady = true;
    Serial.println("BME280: 0x76");
  } else if (bme.begin(0x77, &Wire)) {
    bmeReady = true;
    Serial.println("BME280: 0x77");
  }
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiRetry = millis();
  Serial.println("WiFi: connecting...");
}

void loop() {
  const uint32_t now = millis();
  maintainWiFi(now);
  if (firstUpdate || now - lastUpdate >= UPDATE_MS) {
    firstUpdate = false;
    lastUpdate = now;
    updateStation(now);
  }
  delay(1);
}
