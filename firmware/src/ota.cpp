#include "ota.h"
#include <ArduinoOTA.h>
#include <WiFi.h>

#include "board.h"

static Debug* otaDebug = nullptr;
static bool otaRunning = false;

static const char* otaErrorMessage(ota_error_t error) {
  switch (error) {
    case OTA_AUTH_ERROR: return "wrong password, data/key doesn't match the board's /key";
    case OTA_BEGIN_ERROR: return "couldn't start, the image may not fit";
    case OTA_CONNECT_ERROR: return "couldn't connect back to the uploading computer, check its firewall";
    case OTA_RECEIVE_ERROR: return "upload stalled";
    case OTA_END_ERROR: return "image incomplete or corrupt";
    default: return "unknown error";
  }
}

void otaBegin(const char* hostname, const char* password, Debug& debug) {
  if (strlen(password) == 0) {
    // Anyone on the network could replace the firmware
    Serial.println("No OTA password, OTA updates are off");
    return;
  }
  otaDebug = &debug;

  ArduinoOTA.setHostname(hostname);
  ArduinoOTA.setPassword(password);
#if defined(ESP32)
  // An update fails after 4 times this long without data. The default of 1s is too short for
  // weak WiFi; the 4 together have to stay below the watchdog's 40s.
  ArduinoOTA.setTimeout(5000);
#endif

  // The whole upload runs inside ArduinoOTA.handle(), so the watchdog is fed from these
  ArduinoOTA.onStart([]() {
    watchdogReset();
    wifiPowerSave(false);
    otaDebug->debug(ArduinoOTA.getCommand() == U_FLASH
                    ? "OTA firmware update started" : "OTA filesystem update started");
  });
  ArduinoOTA.onProgress([](unsigned int, unsigned int) {
    watchdogReset();
  });
  ArduinoOTA.onEnd([]() {
    watchdogReset();
    otaDebug->debug("OTA update finished, rebooting");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    watchdogReset();
    wifiPowerSave(true);
    snprintf(otaDebug->debugBuffer, sizeof(otaDebug->debugBuffer),
             "OTA update failed: %s", otaErrorMessage(error));
    otaDebug->debug(otaDebug->debugBuffer);
  });
}

void otaStart() {
  if (!otaDebug) {
    return; // no password
  }
  if (otaRunning) {
    ArduinoOTA.end();
  }
  ArduinoOTA.begin();
  otaRunning = true;
  Serial.printf("OTA updates at %s.local (%s)\n",
                ArduinoOTA.getHostname().c_str(), WiFi.localIP().toString().c_str());
}

void otaLoop() {
  if (otaRunning) {
    ArduinoOTA.handle();
  }
}
