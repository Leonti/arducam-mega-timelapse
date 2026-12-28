#ifndef BOARD_H
#define BOARD_H

#include <WiFi.h>

// Everything that differs between the supported boards: camera wiring, the watchdog,
// the status LED, WiFi power, the CPU clock and the temperature sensor. The PlatformIO env picks the board.

#if defined(ARDUINO_ARCH_RP2040)
// Raspberry Pi Pico W, SPI0
#define CSN_PIN 17
#define CSN2_PIN 20
#define MISO_PIN 16
#define MOSI_PIN 19
#define SCK_PIN 18
#elif defined(ESP32)
// Waveshare ESP32-S3-Zero
#define CSN_PIN 1
#define CSN2_PIN 5
#define MISO_PIN 3
#define MOSI_PIN 2
#define SCK_PIN 4
#else
#error "Unsupported board, see board.h"
#endif
// CSN2_PIN is the second camera's CS. It shares MISO, MOSI and SCK with the first camera.

// Sets the SPI pins and starts SPI. Must run before the Arducam_Mega constructor.
// Also pulls MISO up: with no camera answering, every byte reads 0xFF, which the camera checks
// in PhotoTaker take as "not connected". The camera library's wait for a capture also ends on
// 0xFF, where it would wait forever on 0x00.
void cameraSpiBegin();

// Resets the board if watchdogReset() isn't called for 8.3s on the Pico, 40s on the ESP32
void watchdogBegin();
void watchdogReset();
bool rebootedByWatchdog();
// Restarts the board on purpose; rebootedByWatchdog() is false afterwards
void restartBoard();

void setStatusLed(bool on);

// Disconnects and turns the WiFi radio off, so initWiFi() can start it again
void wifiOff();

// Starts connecting, without waiting for it to finish. The ESP32 picks the strongest access
// point with that name. On the Pico W, the radio's own firmware picks.
void wifiBegin(const char* ssid, const char* password);

// On: the WiFi radio sleeps between the access point's beacons; it stays connected. Off: it's
// always listening, for uploads. Call after wifiBegin(), which turns this off on the Pico W.
void wifiPowerSave(bool on);

// How long connect() and each write() on `client` may block. The two cores' setTimeout()
// take different units.
void setClientTimeout(WiFiClient& client, int seconds);

// The size of the packets that connections made after this send, 1500 by default
void setPacketSize(uint16_t bytes);

// From the chip's random number generator
uint32_t randomNumber();

// Degrees Celsius, from the chip's own sensor
float cpuTemperature();

// ESP32: full speed (240MHz) while `on`. Otherwise board_build.f_cpu from platformio.ini while
// there's something to do, and light sleep, which keeps WiFi connected, while there isn't.
// The Pico always runs at full speed, so there it does nothing.
void cpuFullSpeed(bool on);

// ESP32: keeps the firmware that's running. After an OTA update, a board that restarts before
// this is called goes back to the firmware it had. The Pico can't do that.
void acceptFirmware();

#endif
