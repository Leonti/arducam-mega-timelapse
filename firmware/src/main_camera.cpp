#include "Arduino.h"
#include <ArduinoHttpClient.h>
#include <SPI.h>

#include "LittleFS.h"
#include <WiFi.h>
#include <PubSubClient.h>
// #include <ArduinoHA.h>
#include "Arducam_Mega.h"
#include "hardware/watchdog.h"

#include "debug.h"
#include "photo_taker.h"

#define CSN_PIN 17
#define MISO_PIN 16
#define MOSI_PIN 19
#define SCK_PIN 18

#define DEFAULT_SERVER_PORT 9090

WiFiClient wifiClient;
// Plain HTTP to the local timelapse server; separate from the MQTT connection
WiFiClient serverClient;
PubSubClient mqttClient("192.168.1.100", 1883, wifiClient);

Debug debug = Debug(mqttClient);

// Created in setup(): the Arducam_Mega constructor starts SPI, and changing SPI pins
// after that panics, so it has to run after the pins are configured.
Arducam_Mega* arducam = nullptr;
PhotoTaker* photoTaker = nullptr;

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
  if (mqttClient.connect(String(photoTaker->getCameraId()).c_str(), "mqtt", "mqtt")) {
    debug.debug("MQTT Connected");

    static bool bootReported = false;
    if (!bootReported) {
      bootReported = true;
      sprintf(debug.debugBuffer, "Booted%s, camera sensor id 0x%02X",
              watchdog_caused_reboot() ? " after watchdog reset" : "",
              arducam->getCameraInstance()->cameraId);
      debug.debug(debug.debugBuffer);
    }
  }

  return mqttClient.connected();
}

void setup() {

  Serial.begin(9600);
  // while (!Serial) {
  // }

  rp2040.wdt_begin(8300);
  if (!LittleFS.begin()) {
    Serial.println("Failed to set up filesystem!\n");
  }

  initWiFi();

  SPI.setRX(MISO_PIN);
  SPI.setTX(MOSI_PIN);
  SPI.setSCK(SCK_PIN);
  SPI.setCS(CSN_PIN);

  Serial.println("Setting up camera");

  arducam = new Arducam_Mega(CSN_PIN); // also calls SPI.begin()
  // The library never initialises this flag, and takePicture() returns before the
  // capture finishes if it happens to be 1
  arducam->getCameraInstance()->lowPowerMode = CAM_POWER_MODE_NORMAL;
  photoTaker = new PhotoTaker(*arducam, serverClient, debug);

  if (arducam->begin() != CAM_ERR_SUCCESS) {
    Serial.println("Failed to initialise Camera");
  } else {
    Serial.println("Initialised Camera");
  }

  Serial.println(arducam->getCameraInstance()->myCameraInfo.cameraId);
  Serial.printf("Sensor id: 0x%02X\n", arducam->getCameraInstance()->cameraId);

  Serial.println("Camera is set up");

  File cameraConfig = LittleFS.open("/camera", "r");
  if (!cameraConfig) {
      Serial.println("Failed to open camera config file");
  }
  // Line 1: camera id, line 2: IP address of the timelapse server, line 3: server port (optional)
  String cameraId = cameraConfig.readStringUntil('\n');
  String serverIp = cameraConfig.readStringUntil('\n');
  String serverPort = cameraConfig.readStringUntil('\n');
  cameraId.trim();
  serverIp.trim();
  serverPort.trim();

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
  } else if (!photoTaker->begin(cameraId.c_str(), serverIp.c_str(), port, key.c_str())) {
    Serial.printf("Invalid server IP '%s' in camera config file\n", serverIp.c_str());
  }

  debug.begin(String("camera-" + cameraId + "/debug").c_str());
}

bool isWifiConnected = false;
unsigned long lastReconnectAttempt = 0;
unsigned long lastWiFiStatusCheck = 0;
unsigned long lastMqttStatusCheck = 0;
unsigned long lastWifiDisconnectStart = 0;

void loop() {
  rp2040.wdt_reset();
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
        WiFi.disconnect();
        WiFi.end();
        initWiFi();
        long reconnectTime = millis() - now;
        Serial.printf("Reconnect init took %dms\n", reconnectTime);
      }

    } else if (WiFi.status() == WL_CONNECTED && !isWifiConnected) {
      isWifiConnected = true;
      lastWifiDisconnectStart = -1;
      Serial.println("Connected to WiFi!");
      Serial.println(WiFi.localIP());
    }
  }

  if (now - lastMqttStatusCheck > 5000) {
    lastMqttStatusCheck = now;
    if (!mqttClient.connected()) {
      digitalWrite(LED_BUILTIN, LOW);
      // Attempt to reconnect
      mqttReconnect();
    } else {
      digitalWrite(LED_BUILTIN, HIGH);
    }
  }

  mqttClient.loop();
  photoTaker->loop();
}