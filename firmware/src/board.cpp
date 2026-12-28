#include "board.h"
#include "Arduino.h"
#include <SPI.h>
#include <WiFi.h>

#if defined(ARDUINO_ARCH_RP2040)

#include "hardware/watchdog.h"

void cameraSpiBegin() {
  // Instead of the default pull-down, see board.h. SPI.begin() leaves the pulls alone.
  gpio_pull_up(MISO_PIN);
  // The Arducam_Mega constructor calls SPI.begin(), and changing the pins after that panics
  SPI.setRX(MISO_PIN);
  SPI.setTX(MOSI_PIN);
  SPI.setSCK(SCK_PIN);
  SPI.setCS(CSN_PIN);
}

void watchdogBegin() {
  rp2040.wdt_begin(8300);
}

void watchdogReset() {
  rp2040.wdt_reset();
}

bool rebootedByWatchdog() {
  // Not watchdog_caused_reboot(): rp2040.reboot(), used after an OTA update, resets through
  // the watchdog too. This is only true when the timeout from watchdogBegin() ran out.
  return watchdog_enable_caused_reboot();
}

void restartBoard() {
  rp2040.reboot();
}

void setStatusLed(bool on) {
  digitalWrite(LED_BUILTIN, on ? HIGH : LOW);
}

void wifiOff() {
  WiFi.disconnect();
  WiFi.end();
}

void wifiBegin(const char* ssid, const char* password) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
}

void wifiPowerSave(bool on) {
  if (on) {
    // The Pico SDK's default power saving, which WiFi.begin() replaces with none. The radio
    // still wakes for every DTIM beacon, so broadcasts like ARP and mDNS (OTA) get through.
    WiFi.defaultLowPowerMode();
  } else {
    WiFi.noLowPowerMode();
  }
}

void setClientTimeout(WiFiClient& client, int seconds) {
  client.setTimeout(seconds * 1000);
}

float cpuTemperature() {
  return analogReadTemp();
}

void cpuFullSpeed(bool) {
}

#elif defined(ESP32)

#include <driver/gpio.h>
#include <esp_task_wdt.h>

// WS2812 RGB LED on the ESP32-S3-Zero
#define RGB_LED_PIN 21

void cameraSpiBegin() {
  // The Arducam_Mega constructor calls SPI.begin() without pins, which does nothing
  // once SPI is running, so start it here with the camera's pins
  SPI.begin(SCK_PIN, MISO_PIN, MOSI_PIN);
  // MISO floats otherwise, see board.h
  gpio_pullup_en((gpio_num_t) MISO_PIN);
  // The library never sets a clock, and the ESP32 default is 1MHz. 4MHz is the Pico's default.
  SPI.setFrequency(4000000);
}

void watchdogBegin() {
  // Whole seconds only. Longer than the Pico's 8.3s, which is the most its hardware can do,
  // because WiFiClient::write() on the ESP32 blocks until nothing has been sent for 10s, and
  // setClientTimeout() doesn't change that. The 10s start over each time it sends part of
  // the data, a packet or more, and PhotoTaker writes about 3 packets at a time.
  esp_task_wdt_init(40, true);
  // setup() and loop() run in the same task
  esp_task_wdt_add(NULL);
}

void watchdogReset() {
  esp_task_wdt_reset();
}

bool rebootedByWatchdog() {
  esp_reset_reason_t reason = esp_reset_reason();
  return reason == ESP_RST_TASK_WDT || reason == ESP_RST_INT_WDT || reason == ESP_RST_WDT;
}

void restartBoard() {
  ESP.restart();
}

void setStatusLed(bool on) {
  // Dim blue: some boards swap the LED's red and green
  neopixelWrite(RGB_LED_PIN, 0, 0, on ? 16 : 0);
}

void wifiOff() {
  // true also turns the radio off; there's no WiFi.end() on the ESP32
  WiFi.disconnect(true);
}

void wifiBegin(const char* ssid, const char* password) {
  WiFi.mode(WIFI_STA);
  // The default is to join the first access point found, however weak. A full scan takes a
  // couple of seconds longer, and the results are sorted by signal strength.
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  WiFi.begin(ssid, password);
}

void wifiPowerSave(bool on) {
  // Min modem is the default. Not WIFI_PS_MAX_MODEM: it sleeps through some DTIM beacons and
  // can miss broadcasts like ARP and mDNS, which OTA uploads need.
  WiFi.setSleep(on ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
}

void setClientTimeout(WiFiClient& client, int seconds) {
  client.setTimeout(seconds);
}

float cpuTemperature() {
  return temperatureRead();
}

void cpuFullSpeed(bool on) {
  // The core starts at F_CPU, before setup()
  static bool isFullSpeed = false;
  if (on == isFullSpeed) {
    return;
  }
  isFullSpeed = on;
  // 80, 160 and 240MHz all come from the same PLL with an 80MHz APB, so switching between
  // them leaves the SPI clock, timers and WiFi alone
  setCpuFrequencyMhz(on ? 240 : F_CPU / 1000000);
}

#endif
