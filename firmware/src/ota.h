#ifndef OTA_H
#define OTA_H

#include "debug.h"

// Firmware and filesystem uploads over WiFi with ArduinoOTA, from the -ota environments in
// platformio.ini. The board answers to <hostname>.local and only accepts uploads that log in
// with `password`.

// Sets the name and password. With an empty password OTA stays off. Nothing listens until
// otaStart().
void otaBegin(const char* hostname, const char* password, Debug& debug);

// (Re)starts the OTA server. Call each time WiFi connects: on the Pico, mDNS only answers on
// interfaces that were up when it started.
void otaStart();

// Call from loop(). An upload runs inside this call, so loop() stops until the board reboots
// into the new firmware or the upload fails.
void otaLoop();

#endif
