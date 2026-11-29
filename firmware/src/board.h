#ifndef BOARD_H
#define BOARD_H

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

// Resets the board if watchdogReset() isn't called for a few seconds
void watchdogBegin();
void watchdogReset();
bool rebootedByWatchdog();

void setStatusLed(bool on);

// Disconnects and turns the WiFi radio off, so initWiFi() can start it again
void wifiOff();

// Lets the WiFi radio sleep between the access point's beacons; it stays connected. Call
// after WiFi.begin(), which turns this off on the Pico W.
void wifiPowerSave();

// Degrees Celsius, from the chip's own sensor
float cpuTemperature();

// ESP32: full speed (240MHz) while `on`, otherwise board_build.f_cpu from platformio.ini.
// The Pico always runs at full speed, so there it does nothing.
void cpuFullSpeed(bool on);

#endif
