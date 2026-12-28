#include "board.h"
#include "Arduino.h"
#include <SPI.h>
#include <WiFi.h>
#include <lwip/netif.h>

void setPacketSize(uint16_t bytes) {
  // lwIP works out a connection's segment size from this when it connects
  if (netif_default != nullptr) {
    netif_default->mtu = bytes;
  }
}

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

uint32_t randomNumber() {
  return rp2040.hwrand32();
}

float cpuTemperature() {
  return analogReadTemp();
}

void cpuFullSpeed(bool) {
}

void acceptFirmware() {
}

#elif defined(ESP32)

#include <driver/gpio.h>
#include <esp_ota_ops.h>
#include <esp_pm.h>
#include <esp_task_wdt.h>
#include <esp_wifi.h>

// WS2812 RGB LED on the ESP32-S3-Zero
#define RGB_LED_PIN 21

#define STAY_AWAKE_AFTER_BOOT_MS (30 * 1000)
// The radio wakes up for one in this many of the access point's beacons, usually 10 per second
#define WIFI_LISTEN_INTERVAL 10

void cameraSpiBegin() {
  // The Arducam_Mega constructor calls SPI.begin() without pins, which does nothing
  // once SPI is running, so start it here with the camera's pins
  SPI.begin(SCK_PIN, MISO_PIN, MOSI_PIN);
  // MISO floats otherwise, see board.h
  gpio_pullup_en((gpio_num_t) MISO_PIN);
  // Pins keep their state in light sleep, so the cameras stay deselected
  for (int pin : {SCK_PIN, MISO_PIN, MOSI_PIN, CSN_PIN, CSN2_PIN, RGB_LED_PIN}) {
    gpio_sleep_sel_dis((gpio_num_t) pin);
  }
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
#if CONFIG_PM_ENABLE
  // The LED's signal is timed with a clock that slows down when the CPU does, which would turn
  // it into another color, so that has to wait
  static esp_pm_lock_handle_t lock = nullptr;
  if (lock == nullptr && esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "led", &lock) != ESP_OK) {
    return;
  }
  esp_pm_lock_acquire(lock);
#endif
  // Dim blue: some boards swap the LED's red and green
  neopixelWrite(RGB_LED_PIN, 0, 0, on ? 16 : 0);
#if CONFIG_PM_ENABLE
  esp_pm_lock_release(lock);
#endif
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
  // Without connecting yet, because begin() can't set the listen interval
  WiFi.begin(ssid, password, 0, nullptr, false);
  wifi_config_t config;
  if (esp_wifi_get_config(WIFI_IF_STA, &config) == ESP_OK) {
    config.sta.listen_interval = WIFI_LISTEN_INTERVAL;
    esp_wifi_set_config(WIFI_IF_STA, &config);
  }
  esp_wifi_connect();
}

void wifiPowerSave(bool on) {
  // The default, WIFI_PS_MIN_MODEM, wakes up for every beacon that announces broadcasts. That
  // kept the radio on for 90% of the time, and it was the board's main source of heat. This
  // wakes up every WIFI_LISTEN_INTERVAL beacons and misses most broadcasts in between, like
  // ARP and mDNS, so finding the board on the network can take a few tries.
  WiFi.setSleep(on ? WIFI_PS_MAX_MODEM : WIFI_PS_NONE);
}

void setClientTimeout(WiFiClient& client, int seconds) {
  client.setTimeout(seconds);
}

uint32_t randomNumber() {
  return esp_random();
}

float cpuTemperature() {
  return temperatureRead();
}

void cpuFullSpeed(bool on) {
#if CONFIG_PM_ENABLE
  enum PowerMode { NOT_SET, FULL_SPEED, SLOW, LIGHT_SLEEP };
  static PowerMode current = NOT_SET;

  // USB stops working in light sleep, so not while a computer is connected (a charger doesn't
  // count). One connected during light sleep is noticed at the next photo. A computer needs a
  // moment to show up after booting, and staying awake then also leaves time to flash the board.
  bool stayAwake = millis() < STAY_AWAKE_AFTER_BOOT_MS || Serial.isPlugged();
  PowerMode wanted = on ? FULL_SPEED : (stayAwake ? SLOW : LIGHT_SLEEP);
  if (wanted == current) {
    return;
  }
  // The clock is at max_freq_mhz while any task runs. When all of them wait, it drops to
  // min_freq_mhz, or the chip sleeps. WiFi keeps it awake while the radio is in use.
  esp_pm_config_esp32s3_t config = {};
  config.max_freq_mhz = on ? 240 : F_CPU / 1000000;
  config.min_freq_mhz = on ? 240 : 40;
  config.light_sleep_enable = wanted == LIGHT_SLEEP;
  esp_err_t result = esp_pm_configure(&config);
  if (result == ESP_OK) {
    current = wanted;
  } else {
    Serial.printf("Setting the CPU speed failed: %s\n", esp_err_to_name(result));
  }
#else
  // The core starts at F_CPU, before setup()
  static bool isFullSpeed = false;
  if (on == isFullSpeed) {
    return;
  }
  isFullSpeed = on;
  setCpuFrequencyMhz(on ? 240 : F_CPU / 1000000);
#endif
}

// Called by the Arduino core at boot. Otherwise it accepts new firmware straight away.
extern "C" bool verifyRollbackLater() {
  return true;
}

void acceptFirmware() {
  static bool accepted = false;
  if (!accepted) {
    accepted = true;
    esp_ota_mark_app_valid_cancel_rollback();
  }
}

#endif
