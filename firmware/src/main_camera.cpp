#include "Arduino.h"
#include <ArduinoHttpClient.h>
#include <SPI.h>

#include "LittleFS.h"
#include <WiFi.h>
#include <PubSubClient.h>
// #include <ArduinoHA.h>
#include "Arducam_Mega.h"

#include "board.h"
#include "debug.h"
#include "ota.h"
#include "photo_taker.h"

#define DEFAULT_SERVER_PORT 9090
#define MAX_CAMERAS 2

// How long loop() sleeps after each pass, except during an upload
#define LOOP_IDLE_MS 50
#define TEMPERATURE_REPORT_MS (5 * 60 * 1000)

WiFiClient wifiClient;
// Plain HTTP to the local timelapse server, one connection per camera; separate from MQTT
WiFiClient serverClients[MAX_CAMERAS];
PubSubClient mqttClient("192.168.1.100", 1883, wifiClient);

Debug debug = Debug(mqttClient);

// The cameras share the SPI bus, each with its own CS pin
const int cameraCsPins[MAX_CAMERAS] = {CSN_PIN, CSN2_PIN};

// Created in setup(): the Arducam_Mega constructor starts SPI, and changing SPI pins
// after that panics, so it has to run after the pins are configured.
Arducam_Mega* arducams[MAX_CAMERAS] = {};
PhotoTaker* photoTakers[MAX_CAMERAS] = {};
// The IDs from the camera config file; there's always at least one, even if it's empty
String cameraIds[MAX_CAMERAS];
int cameraCount = 0;
// The first camera's ID. It names the board for MQTT and OTA.
String boardName;

void initWiFi() {

  File credentials = LittleFS.open("/wifi", "r");
  if (!credentials) {
      Serial.println("file open failed");
  }
  String ssid = credentials.readStringUntil('\n');
  String password = credentials.readStringUntil('\n');

  Serial.printf("'%s'", ssid.c_str());
  Serial.println("");
  Serial.printf("'%s'", password.c_str());

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), password.c_str());
  wifiPowerSave();
  //WiFi.begin("LeontiAndroid", "0abca18a4c50");
  Serial.print("Connecting to WiFi ..");
  WiFi.persistent(true);
}

unsigned int i = 0;
uint8_t imageData = 0;
uint8_t imageDataNext = 0;
uint8_t headFlag = 0;

uint8_t buffer[255];

bool mqttReconnect() {
  Serial.println("Attempting MQTT connection...");
  // Attempt to connect
  if (mqttClient.connect(boardName.c_str(), "mqtt", "mqtt")) {
    debug.debug("MQTT Connected");

    static bool bootReported = false;
    if (!bootReported) {
      bootReported = true;
      int length = snprintf(debug.debugBuffer, sizeof(debug.debugBuffer), "Booted%s, IP %s",
                            rebootedByWatchdog() ? " after watchdog reset" : "",
                            WiFi.localIP().toString().c_str());
      for (int i = 0; i < cameraCount; i++) {
        if (photoTakers[i]->isCameraConnected()) {
          length += snprintf(debug.debugBuffer + length, sizeof(debug.debugBuffer) - length,
                             ", camera %s sensor id 0x%02X", cameraIds[i].c_str(),
                             arducams[i]->getCameraInstance()->cameraId);
        } else {
          length += snprintf(debug.debugBuffer + length, sizeof(debug.debugBuffer) - length,
                             ", camera %s not connected", cameraIds[i].c_str());
        }
      }
      debug.debug(debug.debugBuffer);
    }
  }

  return mqttClient.connected();
}

// Splits the camera config's first line, `front` or `front,back`, into `ids`. Returns how many
// cameras there are: at least 1, so a missing config still runs the first camera.
int parseCameraIds(const String& line, String ids[MAX_CAMERAS]) {
  int count = 0;
  int start = 0;
  while (start <= (int) line.length()) {
    int end = line.indexOf(',', start);
    if (end == -1) {
      end = line.length();
    }
    String id = line.substring(start, end);
    id.trim();
    if (id.length() == 0) {
      // Nothing between two commas, or a trailing comma
    } else if (count == MAX_CAMERAS) {
      Serial.printf("Only %d cameras are supported, ignoring camera %s\n", MAX_CAMERAS, id.c_str());
    } else {
      ids[count++] = id;
    }
    start = end + 1;
  }
  if (count == 0) {
    Serial.println("No camera ID in the camera config file");
    count = 1;
  }
  return count;
}

void setup() {

  Serial.begin(9600);
  // while (!Serial) {
  // }

  watchdogBegin();
  if (!LittleFS.begin()) {
    Serial.println("Failed to set up filesystem!\n");
  }

  initWiFi();

  // Line 1: the camera IDs, separated by commas for two cameras (`front,back`), line 2: IP
  // address of the timelapse server, line 3: server port (optional)
  File cameraConfig = LittleFS.open("/camera", "r");
  if (!cameraConfig) {
      Serial.println("Failed to open camera config file");
  }
  String cameraIdLine = cameraConfig.readStringUntil('\n');
  String serverIp = cameraConfig.readStringUntil('\n');
  String serverPort = cameraConfig.readStringUntil('\n');
  serverIp.trim();
  serverPort.trim();

  cameraCount = parseCameraIds(cameraIdLine, cameraIds);
  boardName = cameraIds[0];

  // The camera's key for the timelapse server, sent with every request. Without it the
  // server answers 401; it's still started so the problem shows up in the debug log.
  File keyFile = LittleFS.open("/key", "r");
  String key = keyFile ? keyFile.readStringUntil('\n') : String();
  key.trim();
  if (key.length() == 0) {
    Serial.println("Missing camera key file /key");
  }

  long port = serverPort.length() > 0 ? serverPort.toInt() : DEFAULT_SERVER_PORT;
  if (port < 1 || port > 65535) {
    Serial.printf("Invalid server port '%s' in camera config file\n", serverPort.c_str());
  }

  cameraSpiBegin();

  // Nothing talks to the cameras yet: PhotoTaker::loop() looks for each one, and sets it up
  // once it answers, so a missing camera doesn't stop the board
  for (int i = 0; i < cameraCount; i++) {
    // Also calls SPI.begin()
    arducams[i] = new Arducam_Mega(cameraCsPins[i]);
    // The constructor sets the CS pin low. The cameras share MISO, so this one would answer
    // along with the other camera.
    digitalWrite(cameraCsPins[i], HIGH);
    // The library never initialises this flag, and takePicture() returns before the
    // capture finishes if it happens to be 1
    arducams[i]->getCameraInstance()->lowPowerMode = CAM_POWER_MODE_NORMAL;

    photoTakers[i] = new PhotoTaker(cameraIds[i].c_str(), *arducams[i], serverClients[i], debug);
    if (port >= 1 && port <= 65535 &&
        !photoTakers[i]->begin(serverIp.c_str(), port, key.c_str())) {
      Serial.printf("Invalid server IP '%s' in camera config file\n", serverIp.c_str());
    }
  }

  debug.begin(String("camera-" + boardName + "/debug").c_str());

  // The camera key doubles as the OTA password; it's in data/key on the uploading computer too
  otaBegin(String("camera-" + boardName).c_str(), key.c_str(), debug);
}

// Lets one camera at a time take and upload a photo, so they don't draw current at the same
// time: while one is busy, the others don't ask the server for a photo, or look for their
// camera if it's missing. The one that just finished a photo waits 30s before asking again,
// so the next one gets its turn.
// Returns the camera that's busy, or nullptr.
PhotoTaker* photoTakersLoop() {
  PhotoTaker* busy = nullptr;
  for (int i = 0; i < cameraCount; i++) {
    if (photoTakers[i]->isBusy()) {
      busy = photoTakers[i];
    }
  }
  for (int i = 0; i < cameraCount; i++) {
    if (busy == nullptr || busy == photoTakers[i]) {
      photoTakers[i]->loop();
      busy = photoTakers[i]->isBusy() ? photoTakers[i] : nullptr;
    }
  }
  return busy;
}

bool isWifiConnected = false;
unsigned long lastReconnectAttempt = 0;
unsigned long lastWiFiStatusCheck = 0;
unsigned long lastMqttStatusCheck = 0;
// When the current WiFi outage was noticed, 0 if none is being timed
unsigned long lastWifiDisconnectStart = 0;
unsigned long lastTemperatureReport = 0;

void loop() {
  watchdogReset();
  long now = millis();

  if (now - lastWiFiStatusCheck > 5000) {
    lastWiFiStatusCheck = now;
    if (WiFi.status() != WL_CONNECTED) {
      isWifiConnected = false;
      Serial.println("WiFi is not connected!");
      if (lastWifiDisconnectStart == 0) {
        lastWifiDisconnectStart = millis();
        Serial.println("WiFi disconnect detecting, waiting for 2 minutes before reconnecting");
      } else if (now - lastWifiDisconnectStart > 60 * 1000 * 2) {
        lastWifiDisconnectStart = 0;
        Serial.println("WiFi has not reconnected by itself in 2 minutes, reconnecting manually");
        wifiOff();
        initWiFi();
        long reconnectTime = millis() - now;
        Serial.printf("Reconnect init took %ldms\n", reconnectTime);
      }

    } else if (WiFi.status() == WL_CONNECTED && !isWifiConnected) {
      isWifiConnected = true;
      lastWifiDisconnectStart = 0;
      Serial.println("Connected to WiFi!");
      Serial.println(WiFi.localIP());
      otaStart();
    }
  }

  if (now - lastMqttStatusCheck > 5000) {
    lastMqttStatusCheck = now;
    if (!mqttClient.connected()) {
      setStatusLed(false);
      // Attempt to reconnect
      mqttReconnect();
    } else {
      setStatusLed(true);
    }
  }

  if (now - lastTemperatureReport > TEMPERATURE_REPORT_MS) {
    lastTemperatureReport = now;
    snprintf(debug.debugBuffer, sizeof(debug.debugBuffer), "CPU temperature %.1fC",
             cpuTemperature());
    debug.debug(debug.debugBuffer);
  }

  mqttClient.loop();
  otaLoop();
  PhotoTaker* busyCamera = photoTakersLoop();

  // Reading the photo from the camera is CPU bound: the library sends each byte to and from
  // the camera with its own SPI call. The low clock between photos keeps the board cool. Not
  // while looking for a missing camera, which is mostly waiting.
  cpuFullSpeed(busyCamera != nullptr && busyCamera->isTakingPhoto());

  // Without this, loop() runs back to back and keeps a CPU core at 100% even with nothing to
  // do. Asleep, the core idles until the next interrupt. MQTT and OTA packets wait in the
  // network stack until the next pass, and an OTA upload itself runs inside otaLoop().
  // An upload sends one chunk per pass, so it doesn't wait.
  if (busyCamera == nullptr || !busyCamera->isUploading()) {
    delay(LOOP_IDLE_MS);
  }
}