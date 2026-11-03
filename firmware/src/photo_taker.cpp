#include "photo_taker.h"
#include <ArduinoJson.h>
#include <WiFi.h>

PhotoTaker::PhotoTaker(Arducam_Mega& arducam, Client& client, Debug& debug) {
  this->arducam = &arducam;
  this->debug = &debug;
  this->client = &client;
}

bool PhotoTaker::begin(const char* cameraId, const char* serverIp, uint16_t serverPort, const char* key) {
  strlcpy(this->cameraId, cameraId, sizeof(this->cameraId));
  snprintf(authorization, sizeof(authorization), "Bearer %s", key);

  IPAddress serverAddress;
  if (!serverAddress.fromString(serverIp)) {
    return false;
  }
  httpClient = new HttpClient(*client, serverAddress, serverPort);
  // Default is 30s, which would trip the 8.3s watchdog if the server stops responding
  httpClient->setHttpResponseTimeout(5000);
  return true;
}

char* PhotoTaker::getCameraId() {
  return this->cameraId;
}

bool PhotoTaker::getPhotoConfig() {
  char url[40];
  snprintf(url, sizeof(url), "/config/%s", cameraId);
  httpClient->beginRequest();
  httpClient->get(url);
  httpClient->sendHeader("Authorization", authorization);
  httpClient->endRequest();

  // read the status code and body of the response
  int statusCode = httpClient->responseStatusCode();
  String response = httpClient->responseBody();
  httpClient->stop();

  // Wait a full poll interval before asking again, whether or not this request succeeded
  lastStateChange = millis();

  Serial.print("Status code: ");
  Serial.println(statusCode);
  if (statusCode == 401) {
    debug->debug("Server rejected the camera key: check /key and cameraKeys in config.yaml");
  }
  if (statusCode == 200) {
    
    StaticJsonDocument<1024> doc;
    DeserializationError error = deserializeJson(doc, response);

    debug->debug(response.c_str());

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

  sprintf(debug->debugBuffer, "%s after %lums (focus status 0x%02X)",
          focused ? "Focused" : "Focus timed out", now - lastStateChange, status);
  debug->debug(debug->debugBuffer);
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
  debug->debug("Picture taken");
  state = PICTURE_TAKEN;
  lastStateChange = millis();
  return status == CAM_ERR_SUCCESS; 
}

bool PhotoTaker::startUpload() {
  pictureLength = arducam->getTotalLength();
  bytesUploaded = 0;
  bufferPosition = 0;

  sprintf(debug->debugBuffer, "Picture length is: %d\n", pictureLength);
  debug->debug(debug->debugBuffer);

  char url[40];
  snprintf(url, sizeof(url), "/upload/%s", cameraId);
  httpClient->beginRequest();
  int result = httpClient->put(url);
  if (result != HTTP_SUCCESS) {
    sprintf(debug->debugBuffer, "Failed to connect to upload server: %d\n", result);
    debug->debug(debug->debugBuffer);
    httpClient->stop();
    state = IDLE;
    lastStateChange = millis();
    return false;
  }
  httpClient->sendHeader("Authorization", authorization);
  httpClient->sendHeader("Content-Type", "image/jpeg");
  httpClient->sendHeader("Content-Length", pictureLength);
  httpClient->beginBody();

  state = UPLOAD_STARTED;
  lastStateChange = millis();

  return true;
}

bool PhotoTaker::continueUpload() {
  // readBuff() does an SPI burst read but is limited to 255 bytes per call.
  while (bufferPosition < BUFFER_SIZE && arducam->getReceivedLength()) {
    uint8_t bytesRead = arducam->readBuff(imageBuff + bufferPosition, std::min(BUFFER_SIZE - bufferPosition, 255));
    if (bytesRead == 0) {
      break;
    }
    bufferPosition += bytesRead;
  }

  if (bufferPosition > 0) {
    size_t written = httpClient->write(imageBuff, bufferPosition);
    bytesUploaded += written;
    if (written < (size_t) bufferPosition) {
      // The write timed out or the connection dropped. Give up; the server still
      // considers the photo due, so it will be retaken on the next poll.
      sprintf(debug->debugBuffer, "Upload failed after %d bytes out of %d\n", bytesUploaded, pictureLength);
      debug->debug(debug->debugBuffer);
      httpClient->stop();
      state = IDLE;
      lastStateChange = millis();
      return false;
    }
    bufferPosition = 0;

    if (millis() - lastUploadUpdate > 5000) {
      lastUploadUpdate = millis();
      sprintf(debug->debugBuffer, "Written %d bytes out of %d\n", bytesUploaded, pictureLength);
      debug->debug(debug->debugBuffer);  
    }
  }

  if (!arducam->getReceivedLength()) {
    sprintf(debug->debugBuffer, "Written %d bytes\n", bytesUploaded);
    debug->debug(debug->debugBuffer);

    httpClient->endRequest();
    int statusCode = httpClient->responseStatusCode();
    String response = httpClient->responseBody();
    httpClient->stop();

    sprintf(debug->debugBuffer, "Status code after upload %d\n", statusCode);
    debug->debug(debug->debugBuffer);

    sprintf(debug->debugBuffer, "Upload response '%s'\n", response.c_str());
    debug->debug(debug->debugBuffer);

    state = IDLE;
    lastStateChange = millis();
  }

  return true;
}

void PhotoTaker::loop() {
  if (!httpClient) {
    return; // begin() failed, so there is no server to talk to
  }

  long now = millis();

  if (state == IDLE && now - lastStateChange > 30 * 1000) {
    if (WiFi.status() != WL_CONNECTED) {
      // Log once per disconnect, but keep checking every loop so the poll runs as soon as WiFi is back
      if (!wifiDisconnectLogged) {
        debug->debug("WiFi is not connected, skipping api call");
        wifiDisconnectLogged = true;
      }
      return;
    }
    wifiDisconnectLogged = false;
    bool result = getPhotoConfig();
    if (!result) {
      debug->debug("Failed to get photo config");
    } else {
      debug->debug("Photo config updated");
    }
  } else if (state == PHOTO_CONFIG_UPDATED && serverResponse.takePicture) {
    debug->debug("Resetting camera");
    resetCamera();
  } else if (state == CAMERA_RESET && now - lastStateChange > 2 * 1000) {
    debug->debug("Configuring camera");
    configureCamera();
  } else if (state == CAMERA_CONFIGURED) {
    // Focus and auto exposure adjust at the same time; take the photo once both are done
    bool focusing = waitingForFocus(now);
    if (!focusing && now - lastStateChange >= serverResponse.config.exposureSettleSeconds * 1000) {
      sprintf(debug->debugBuffer, "Taking picture %lums after configuring the camera", now - lastStateChange);
      debug->debug(debug->debugBuffer);
      takePicture();
    }
  } else if (state == PICTURE_TAKEN) {
    startUpload();
  } else if (state == UPLOAD_STARTED) {
    continueUpload();
  }
}