#include "photo_taker.h"
#include <ArduinoJson.h>
#include <inttypes.h>
#include <stdarg.h>
#include "board.h"

// The camera library's reset command. It doesn't export these.
#define CAM_REG_SENSOR_RESET     0x07
#define CAM_SENSOR_RESET_ENABLE  (1 << 6)

PhotoTaker::PhotoTaker(const char* cameraId, Arducam_Mega& arducam, WiFiClient& client, Debug& debug) {
  strlcpy(this->cameraId, cameraId, sizeof(this->cameraId));
  this->arducam = &arducam;
  this->debug = &debug;
  this->client = &client;
  // The first loop() looks for the camera straight away
  lastCameraCheck = millis() - CAMERA_CHECK_MS;
}

bool PhotoTaker::begin(const char* serverIp, uint16_t serverPort, const char* key) {
  snprintf(authorization, sizeof(authorization), "Bearer %s", key);

  IPAddress serverAddress;
  if (!serverAddress.fromString(serverIp)) {
    return false;
  }
  httpClient = new HttpClient(*client, serverAddress, serverPort);
  return true;
}

char* PhotoTaker::getCameraId() {
  return this->cameraId;
}

bool PhotoTaker::isUploading() {
  return state == PICTURE_TAKEN || state == UPLOAD_STARTED;
}

bool PhotoTaker::isTakingPhoto() {
  return state != IDLE;
}

bool PhotoTaker::isBusy() {
  return isTakingPhoto() || connecting;
}

bool PhotoTaker::isCameraConnected() {
  return cameraConnected;
}

unsigned long PhotoTaker::lastServerContact() {
  return lastContact;
}

uint32_t PhotoTaker::requestCount() {
  return requests;
}

uint32_t PhotoTaker::failedRequestCount() {
  return failedRequests;
}

uint32_t PhotoTaker::consecutiveFailedUploads() {
  return failedUploadsInARow;
}

// Starts the reset that every photo begins with, without the library's reset(), which waits
// for the camera to finish it with no timeout. With no camera there, it goes nowhere.
void PhotoTaker::startCameraReset() {
  ArducamCamera* camera = arducam->getCameraInstance();
  camera->arducamCameraOp->writeReg(camera, CAM_REG_SENSOR_RESET, CAM_SENSOR_RESET_ENABLE);
  resetStarted = millis();
}

// Whether the camera says it's idle, ready for a command. This is the status the library's
// waits poll, and what Arducam's multi-camera example checks to find cameras. With no camera
// there, MISO's pull-up makes every read 0xFF, which isn't idle.
bool PhotoTaker::cameraAnswers() {
  ArducamCamera* camera = arducam->getCameraInstance();
  // A few reads, in case it's still finishing the last command
  for (int attempt = 0; attempt < 3; attempt++) {
    if (cameraHeartBeat(camera)) {
      return true;
    }
    delay(1);
  }
  return false;
}

// While the camera is missing: every CAMERA_CHECK_MS, resets it and gives it
// CAMERA_RESET_TIMEOUT_MS to answer, over several loop() passes. The reset makes it answer
// even if it was left in low power mode, e.g. by the firmware before an OTA update.
void PhotoTaker::connectLoop(unsigned long now) {
  if (!connecting) {
    if (now - lastCameraCheck >= CAMERA_CHECK_MS) {
      startCameraReset();
      connecting = true;
    }
    return;
  }

  if (cameraAnswers()) {
    connecting = false;
    // Safe now that it answers: begin() resets the camera again and reads which sensor it has
    arducam->begin();
    // Low power until the first photo, as it is between photos: each photo wakes the camera
    // and takePicture() puts it back to low power
    arducam->lowPowerOn();
    cameraConnected = true;
    cameraMissingLogged = false;
    log("Camera connected, sensor id 0x%02X", arducam->getCameraInstance()->cameraId);
  } else if (now - resetStarted > CAMERA_RESET_TIMEOUT_MS) {
    connecting = false;
    lastCameraCheck = now;
    if (!cameraMissingLogged) {
      cameraMissingLogged = true;
      log("Camera not connected, looking for it every %ds", CAMERA_CHECK_MS / 1000);
    }
  }
}

// The camera stopped answering partway through a photo. The server still has the photo as
// due, so it's taken once the camera is back.
void PhotoTaker::cameraLost() {
  log("Camera disconnected, photo abandoned. Looking for it every %ds", CAMERA_CHECK_MS / 1000);
  cameraConnected = false;
  cameraMissingLogged = true;
  lastCameraCheck = millis();
  state = IDLE;
  lastStateChange = millis();
}

void PhotoTaker::log(const char* format, ...) {
  int prefixLength = snprintf(debug->debugBuffer, sizeof(debug->debugBuffer), "%s: ", cameraId);
  va_list args;
  va_start(args, format);
  vsnprintf(debug->debugBuffer + prefixLength, sizeof(debug->debugBuffer) - prefixLength, format, args);
  va_end(args);
  debug->debug(debug->debugBuffer);
}

// Waits for the server to answer the request that was just sent. Returns the status code, or a
// negative HTTP_ERROR_* if there was no answer.
int PhotoTaker::waitForStatusCode(unsigned long timeoutMs) {
  // Not left to responseStatusCode(), which would wait without feeding the watchdog
  unsigned long started = millis();
  while (!client->available() && client->connected() && millis() - started < timeoutMs) {
    watchdogReset();
    delay(10);
  }
  watchdogReset();
  if (!client->available()) {
    return HTTP_ERROR_TIMED_OUT;
  }
  // Set for every request: HttpClient::stop() puts back the default of 30s, which is longer
  // than the watchdog allows
  httpClient->setHttpResponseTimeout(RESPONSE_READ_TIMEOUT_MS);
  int statusCode = httpClient->responseStatusCode();
  watchdogReset();
  if (statusCode > 0) {
    lastContact = millis();
  }
  return statusCode;
}

bool PhotoTaker::getPhotoConfig() {
  char url[40];
  snprintf(url, sizeof(url), "/config/%s", cameraId);
  requests++;
  watchdogReset();
  setClientTimeout(*client, CONNECT_TIMEOUT_S);
  httpClient->beginRequest();
  int result = httpClient->get(url);
  watchdogReset();
  if (result != HTTP_SUCCESS) {
    failedRequests++;
    httpClient->stop();
    lastStateChange = millis();
    log("Failed to connect to the server: %d, WiFi signal %ddBm", result, (int) WiFi.RSSI());
    return false;
  }
  setClientTimeout(*client, WRITE_TIMEOUT_S);
  httpClient->sendHeader("Authorization", authorization);
  httpClient->endRequest();

  // read the status code and body of the response
  int statusCode = waitForStatusCode(CONFIG_RESPONSE_TIMEOUT_MS);
  String response;
  if (statusCode > 0) {
    response = httpClient->responseBody();
    watchdogReset();
  } else {
    failedRequests++;
    log("No answer from the server: %d, WiFi signal %ddBm", statusCode, (int) WiFi.RSSI());
  }
  httpClient->stop();

  // Wait a full poll interval before asking again, whether or not this request succeeded
  lastStateChange = millis();

  Serial.print("Status code: ");
  Serial.println(statusCode);
  if (statusCode == 401) {
    log("Server rejected the camera key: check /key and cameraKeys in config.yaml");
  }
  if (statusCode == 200) {
    
    StaticJsonDocument<1024> doc;
    DeserializationError error = deserializeJson(doc, response);

    // Not log(): the response can be longer than debugBuffer
    debug->debug((String(cameraId) + ": " + response).c_str());

    // Test if parsing succeeds.
    if (error) {
      Serial.print(F("deserializeJson() failed: "));
      Serial.println(error.f_str());
      return false;
    }

    serverResponse.takePicture = doc["takePicture"];
    serverResponse.config.exposureSettleSeconds = doc["config"]["exposureSettleSeconds"] | 2;
    serverResponse.config.autoExposure = doc["config"]["autoExposure"];
    serverResponse.config.autoFocus = doc["config"]["autoFocus"];
    serverResponse.config.autoISOSensitive = doc["config"]["autoISOSensitive"];
    serverResponse.config.autoWhiteBalance = doc["config"]["autoWhiteBalance"];
    serverResponse.config.autoWhiteBalanceMode = doc["config"]["autoWhiteBalanceMode"];
    serverResponse.config.absoluteExposure = doc["config"]["absoluteExposure"];
    serverResponse.config.brightness = doc["config"]["brightness"];
    serverResponse.config.contrast = doc["config"]["contrast"];
    serverResponse.config.EV = doc["config"]["EV"];
    serverResponse.config.ISOSensitivity = doc["config"]["ISOSensitivity"];
    serverResponse.config.saturation = doc["config"]["saturation"];
    serverResponse.config.sharpness = doc["config"]["sharpness"];

    // The server decides when a photo is due; otherwise stay idle until the next poll
    state = serverResponse.takePicture ? PHOTO_CONFIG_UPDATED : IDLE;

    return true;
  }

  return false;
}

void PhotoTaker::resetCamera() {
  // Resets the camera again, now that it's known to answer: the library also clears what it
  // remembers about the camera's format and resolution, so takePicture() sets them again
  arducam->reset();
  arducam->lowPowerOff();
  state = CAMERA_RESET;
  lastStateChange = millis();
}

void PhotoTaker::configureCamera() {
    // Manual exposure and gain are only written when the matching auto mode is off. Writing
    // them with auto on (absoluteExposure is 0 by default) restarts auto exposure from a
    // black frame, which makes it take even longer to adjust in dim light.
    if (!serverResponse.config.autoExposure) {
      arducam->setAbsoluteExposure(serverResponse.config.absoluteExposure);
    }
    arducam->setAutoExposure(serverResponse.config.autoExposure);
    if (!serverResponse.config.autoISOSensitive) {
      arducam->setISOSensitivity(serverResponse.config.ISOSensitivity);
    }
    arducam->setAutoISOSensitive(serverResponse.config.autoISOSensitive);
    arducam->setAutoWhiteBalance(serverResponse.config.autoWhiteBalance);
    arducam->setAutoWhiteBalanceMode(CAM_WHITE_BALANCE(serverResponse.config.autoWhiteBalanceMode));
    arducam->setBrightness(CAM_BRIGHTNESS_LEVEL(serverResponse.config.brightness));
    arducam->setContrast(CAM_CONTRAST_LEVEL(serverResponse.config.contrast));
    arducam->setEV(CAM_EV_LEVEL(serverResponse.config.EV));
    arducam->setSaturation(CAM_STAURATION_LEVEL(serverResponse.config.saturation));
    arducam->setSharpness(CAM_SHARPNESS_LEVEL(serverResponse.config.sharpness));
    arducam->setImageQuality(HIGH_QUALITY);

    if (serverResponse.config.autoFocus != AUTO_FOCUS_OFF) {
      // Writing 0 loads the autofocus configuration into the sensor. It's lost on every
      // reset, and focus commands do nothing without it. Then 1 runs a single focus or
      // 2 starts continuous focus (Arducam Mega application note, register 0x29).
      arducam->setAutoFocus(0);
      arducam->setAutoFocus(serverResponse.config.autoFocus);
    }

    focusDone = false;
    state = CAMERA_CONFIGURED;
    lastStateChange = millis();
}

// Returns true until the camera reports the lens is in focus, or FOCUS_TIMEOUT_MS has passed
bool PhotoTaker::waitingForFocus(uint32_t now) {
  if (serverResponse.config.autoFocus == AUTO_FOCUS_OFF || focusDone) {
    return false;
  }
  if (now - lastFocusCheck < 100) {
    return true;
  }
  lastFocusCheck = now;

  uint8_t status = arducam->getAutoFocusSta();
  bool focused = status == FOCUS_FINISHED;
  if (!focused && now - lastStateChange < FOCUS_TIMEOUT_MS) {
    return true;
  }

  log("%s after %" PRIu32 "ms (focus status 0x%02X)",
      focused ? "Focused" : "Focus timed out", now - lastStateChange, status);
  focusDone = true;
  return false;
}

bool PhotoTaker::takePicture() {
  arducam->stopPreview();
  // The first capture after reset/configure can start mid-frame, giving JPEG data with
  // no header. Capture once to let the sensor settle, then keep the second frame.
  arducam->takePicture(CAM_IMAGE_MODE_WQXGA2, CAM_IMAGE_PIX_FMT_JPG);
  CamStatus status = arducam->takePicture(CAM_IMAGE_MODE_WQXGA2, CAM_IMAGE_PIX_FMT_JPG);
  arducam->lowPowerOn();
  log("Picture taken");
  state = PICTURE_TAKEN;
  lastStateChange = millis();
  return status == CAM_ERR_SUCCESS; 
}

bool PhotoTaker::startUpload() {
  pictureLength = arducam->getTotalLength();
  bytesUploaded = 0;
  bufferPosition = 0;
  bufferSent = 0;

  log("Picture length is: %" PRIu32 "\n", pictureLength);

  char url[40];
  snprintf(url, sizeof(url), "/upload/%s", cameraId);
  requests++;
  watchdogReset();
  setClientTimeout(*client, CONNECT_TIMEOUT_S);
  httpClient->beginRequest();
  int result = httpClient->put(url);
  watchdogReset();
  if (result != HTTP_SUCCESS) {
    failedRequests++;
    failedUploadsInARow++;
    log("Failed to connect to upload server: %d, WiFi signal %ddBm", result, (int) WiFi.RSSI());
    httpClient->stop();
    state = IDLE;
    lastStateChange = millis();
    return false;
  }
  setClientTimeout(*client, WRITE_TIMEOUT_S);
  httpClient->sendHeader("Authorization", authorization);
  httpClient->sendHeader("Content-Type", "image/jpeg");
  httpClient->sendHeader("Content-Length", pictureLength);
  httpClient->beginBody();

  state = UPLOAD_STARTED;
  lastStateChange = millis();
  lastUploadProgress = millis();

  return true;
}

// Gives up on the photo. The server still has it as due, so it's retaken on the next poll.
void PhotoTaker::uploadFailed() {
  failedRequests++;
  failedUploadsInARow++;
  log("Upload failed after %" PRIu32 " bytes out of %" PRIu32 ", WiFi signal %ddBm",
      bytesUploaded, pictureLength, (int) WiFi.RSSI());
  httpClient->stop();
  state = IDLE;
  lastStateChange = millis();
}

bool PhotoTaker::continueUpload() {
  if (bufferSent == bufferPosition) {
    bufferPosition = 0;
    bufferSent = 0;
    // readBuff() does an SPI burst read but is limited to 255 bytes per call.
    while (bufferPosition < BUFFER_SIZE && arducam->getReceivedLength()) {
      uint8_t bytesRead = arducam->readBuff(imageBuff + bufferPosition, std::min(BUFFER_SIZE - bufferPosition, 255));
      if (bytesRead == 0) {
        break;
      }
      bufferPosition += bytesRead;
    }
  }

  if (bufferSent < bufferPosition) {
    size_t length = bufferPosition - bufferSent;
    watchdogReset();
    size_t written = httpClient->write(imageBuff + bufferSent, length);
    watchdogReset();
    if (written > 0) {
      bufferSent += written;
      bytesUploaded += written;
      lastUploadProgress = millis();
      lastContact = lastUploadProgress;
    }
    if (written < length) {
      // The write timed out or the connection dropped. While it's still open, the rest of the
      // buffer is sent on the next loop(): a weak WiFi link often recovers by itself.
      if (!client->connected() || millis() - lastUploadProgress > UPLOAD_STALL_MS) {
        uploadFailed();
        return false;
      }
      return true;
    }
  }

  if (millis() - lastUploadUpdate > 5000) {
    lastUploadUpdate = millis();
    log("Written %" PRIu32 " bytes out of %" PRIu32 "\n", bytesUploaded, pictureLength);
  }

  if (!arducam->getReceivedLength()) {
    // lastStateChange is when the upload started
    log("Written %" PRIu32 " bytes in %lums, WiFi signal %ddBm", bytesUploaded,
        millis() - lastStateChange, (int) WiFi.RSSI());

    httpClient->endRequest();
    // The end of the photo may still be on its way, so this waits as long as a stalled write
    int statusCode = waitForStatusCode(UPLOAD_STALL_MS);
    if (statusCode <= 0) {
      uploadFailed();
      return false;
    }
    String response = httpClient->responseBody();
    watchdogReset();
    httpClient->stop();

    if (statusCode >= 200 && statusCode < 300) {
      failedUploadsInARow = 0;
    } else if (statusCode == 408) {
      // The server gave up waiting for the photo. Other errors aren't about the connection.
      failedUploadsInARow++;
    }

    log("Status code after upload %d\n", statusCode);
    log("Upload response '%s'\n", response.c_str());

    state = IDLE;
    lastStateChange = millis();
  }

  return true;
}

void PhotoTaker::loop() {
  long now = millis();

  if (!cameraConnected) {
    connectLoop(now);
    return;
  }

  if (!httpClient) {
    return; // begin() failed, so there is no server to talk to
  }

  // These steps talk to an awake camera. A single check covers each one: the camera answers
  // as soon as a command is done. Not needed for the upload, whose FIFO reads don't wait for
  // the camera; a camera unplugged then reads as 0xFF and spoils that photo.
  if ((state == CAMERA_RESET || state == CAMERA_CONFIGURED) && !cameraAnswers()) {
    cameraLost();
    return;
  }

  if (state == IDLE && now - lastStateChange > 30 * 1000) {
    if (WiFi.status() != WL_CONNECTED) {
      // Log once per disconnect, but keep checking every loop so the poll runs as soon as WiFi is back
      if (!wifiDisconnectLogged) {
        log("WiFi is not connected, skipping api call");
        wifiDisconnectLogged = true;
      }
      return;
    }
    wifiDisconnectLogged = false;
    bool result = getPhotoConfig();
    if (!result) {
      log("Failed to get photo config");
    } else {
      log("Photo config updated");
    }
  } else if (state == PHOTO_CONFIG_UPDATED && serverResponse.takePicture) {
    log("Resetting camera");
    // The camera is in low power mode, and may have been unplugged since the last photo
    startCameraReset();
    state = CAMERA_WAKING;
    lastStateChange = now;
  } else if (state == CAMERA_WAKING) {
    if (cameraAnswers()) {
      resetCamera();
    } else if (now - resetStarted > CAMERA_RESET_TIMEOUT_MS) {
      cameraLost();
    }
  } else if (state == CAMERA_RESET && now - lastStateChange > 2 * 1000) {
    log("Configuring camera");
    configureCamera();
  } else if (state == CAMERA_CONFIGURED) {
    // Focus and auto exposure adjust at the same time; take the photo once both are done
    bool focusing = waitingForFocus(now);
    if (!focusing && now - lastStateChange >= serverResponse.config.exposureSettleSeconds * 1000) {
      log("Taking picture %lums after configuring the camera", (unsigned long) (now - lastStateChange));
      takePicture();
    }
  } else if (state == PICTURE_TAKEN) {
    startUpload();
  } else if (state == UPLOAD_STARTED) {
    continueUpload();
  }
}