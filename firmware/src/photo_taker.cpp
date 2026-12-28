#include "photo_taker.h"
#include <ArduinoJson.h>
#include <inttypes.h>
#include <stdarg.h>
#include "board.h"

// The camera library's reset command. It doesn't export these.
#define CAM_REG_SENSOR_RESET     0x07
#define CAM_SENSOR_RESET_ENABLE  (1 << 6)

uint8_t PhotoTaker::imageBuff[BUFFER_SIZE];

static const uint16_t packetSizes[] = PACKET_SIZES;
static const int packetSizeCount = sizeof(packetSizes) / sizeof(packetSizes[0]);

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

uint32_t PhotoTaker::consecutiveFailures() {
  return failuresInARow;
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

// Instead of the library's responseBody(), which only recognizes "Content-Length" in exactly that
// case. The server sends it in lower case, and without a length the library waits another
// second for more, for every piece of a photo.
String PhotoTaker::readResponseBody() {
  String line;
  String body;
  int length = -1; // unknown until the header
  bool inBody = false;
  unsigned long lastRead = millis();
  while (!(inBody && length >= 0 && (int) body.length() >= length) &&
         millis() - lastRead < RESPONSE_READ_TIMEOUT_MS) {
    watchdogReset();
    int c = client->available() ? client->read() : -1;
    if (c < 0) {
      if (!client->connected()) {
        break;
      }
      delay(1);
      continue;
    }
    lastRead = millis();
    if (inBody) {
      body += (char) c;
    } else if (c == '\n') {
      line.trim();
      if (line.length() == 0) {
        inBody = true;
      }
      line.toLowerCase();
      if (line.startsWith("content-length:")) {
        length = line.substring(strlen("content-length:")).toInt();
      }
      line = "";
    } else {
      line += (char) c;
    }
  }
  return body;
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
    response = readResponseBody();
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

void PhotoTaker::startUpload() {
  pictureLength = arducam->getTotalLength();
  photoId = randomNumber();
  bytesUploaded = 0;
  bufferStart = 0;
  bufferLength = 0;
  pieceSize = BUFFER_SIZE;
  pieceLength = 0;
  piecesResent = 0;

  log("Picture length is: %" PRIu32 "\n", pictureLength);

  // One connection for all pieces, as long as it works
  httpClient->connectionKeepAlive();
  state = UPLOAD_STARTED;
  lastStateChange = millis();
  lastPieceConfirmed = millis();
  lastPieceFailure = millis() - PIECE_RETRY_DELAY_MS;
}

// Reads the next part of the photo from the camera, once the server has all of the last one
bool PhotoTaker::fillBuffer() {
  bufferStart = bytesUploaded;
  bufferLength = 0;
  // readBuff() does an SPI burst read but is limited to 255 bytes per call.
  while (bufferLength < BUFFER_SIZE && arducam->getReceivedLength()) {
    uint8_t bytesRead = arducam->readBuff(imageBuff + bufferLength, std::min(BUFFER_SIZE - bufferLength, (uint32_t) 255));
    if (bytesRead == 0) {
      break;
    }
    bufferLength += bytesRead;
  }
  watchdogReset();
  return bufferLength > 0;
}

// Sends the headers for the next piece. What it sends is up to pieceSize of what the server
// doesn't have yet.
bool PhotoTaker::startPiece() {
  pieceLength = std::min(pieceSize, bufferStart + bufferLength - bytesUploaded);
  pieceSent = 0;

  char url[100];
  snprintf(url, sizeof(url), "/upload/%s/%08" PRIx32 "?offset=%" PRIu32 "&size=%" PRIu32,
           cameraId, photoId, bytesUploaded, pictureLength);
  requests++;
  watchdogReset();
  // Only matters if this makes a new connection, as it does after a failure
  setPacketSize(packetSizes[packetSizeIndex]);
  setClientTimeout(*client, CONNECT_TIMEOUT_S);
  httpClient->beginRequest();
  int result = httpClient->put(url);
  watchdogReset();
  if (result != HTTP_SUCCESS) {
    return false;
  }
  setClientTimeout(*client, WRITE_TIMEOUT_S);
  httpClient->sendHeader("Authorization", authorization);
  httpClient->sendHeader("Content-Type", "application/octet-stream");
  httpClient->sendHeader("Content-Length", (int) pieceLength);
  httpClient->beginBody();
  watchdogReset();
  lastUploadProgress = millis();
  return true;
}

// The piece is sent again a bit later, on a new connection
void PhotoTaker::pieceFailed(const char* reason) {
  failedRequests++;
  failuresInARow++;
  piecesResent++;
  httpClient->stop();
  log("%s, %" PRIu32 " of %" PRIu32 " bytes uploaded, WiFi signal %ddBm", reason,
      bytesUploaded, pictureLength, (int) WiFi.RSSI());
  pieceSize = std::max(pieceLength / 2, (uint32_t) MIN_PIECE_SIZE);
  packetSizeIndex = std::min(packetSizeIndex + 1, packetSizeCount - 1);
  pieceLength = 0;
  lastPieceFailure = millis();
}

// Gives up on the photo. The server still has it as due, so it's retaken on the next poll.
void PhotoTaker::uploadFailed(const char* reason) {
  log("Upload failed after %" PRIu32 " bytes out of %" PRIu32 ": %s, WiFi signal %ddBm",
      bytesUploaded, pictureLength, reason, (int) WiFi.RSSI());
  httpClient->stop();
  state = IDLE;
  lastStateChange = millis();
}

// The whole piece has been written: finds out whether the server has it
void PhotoTaker::finishPiece() {
  int statusCode = waitForStatusCode(PIECE_RESPONSE_TIMEOUT_MS);
  if (statusCode <= 0 || statusCode == 408) {
    pieceFailed("No answer to a piece");
    return;
  }
  String response = readResponseBody();
  watchdogReset();

  if (statusCode == 201) {
    // lastStateChange is when the upload started
    log("Uploaded %" PRIu32 " bytes in %lums, %" PRIu32 " pieces resent, %u byte packets, WiFi signal %ddBm",
        pictureLength, millis() - lastStateChange, piecesResent, packetSizes[packetSizeIndex],
        (int) WiFi.RSSI());
    if (piecesResent == 0) {
      packetSizeIndex = std::max(packetSizeIndex - 1, 0);
    }
    log("Status code after upload %d\n", statusCode);
    log("Upload response '%s'\n", response.c_str());
    failuresInARow = 0;
    httpClient->stop();
    state = IDLE;
    lastStateChange = millis();
    return;
  }

  // 200 for a piece it could use, 409 for one that doesn't follow on from what it has. Either
  // way it answers how much it has. That can be more than was confirmed plus this piece, if an
  // earlier, bigger one did arrive and only its answer got lost.
  uint32_t received = strtoul(response.c_str(), nullptr, 10);
  if ((statusCode == 200 || statusCode == 409) && received > bytesUploaded &&
      received <= bufferStart + bufferLength) {
    bytesUploaded = received;
    pieceLength = 0;
    pieceSize = std::min(pieceSize * 2, (uint32_t) BUFFER_SIZE);
    failuresInARow = 0;
    lastPieceConfirmed = millis();
    return;
  }

  log("Status code after upload %d\n", statusCode);
  // E.g. the server restarted and lost the photo
  uploadFailed("the server doesn't accept the next piece");
}

void PhotoTaker::continueUpload() {
  if (millis() - lastUploadUpdate > 5000) {
    lastUploadUpdate = millis();
    log("Written %" PRIu32 " bytes out of %" PRIu32 "\n", bytesUploaded, pictureLength);
  }

  if (pieceLength == 0) {
    if (millis() - lastPieceConfirmed > UPLOAD_GIVE_UP_MS) {
      uploadFailed("no progress");
      return;
    }
    if (millis() - lastPieceFailure < PIECE_RETRY_DELAY_MS || WiFi.status() != WL_CONNECTED) {
      delay(20);
      return;
    }
    if (bytesUploaded == bufferStart + bufferLength && !fillBuffer()) {
      uploadFailed("no more data from the camera");
      return;
    }
    if (!startPiece()) {
      pieceFailed("Failed to connect to upload server");
      return;
    }
  }

  size_t length = std::min(pieceLength - pieceSent, (uint32_t) WRITE_SIZE);
  watchdogReset();
  size_t written = httpClient->write(imageBuff + (bytesUploaded - bufferStart) + pieceSent, length);
  watchdogReset();
  if (written > 0) {
    pieceSent += written;
    lastUploadProgress = millis();
  }
  if (written < length) {
    // The write timed out or the connection dropped. While it's still open, the rest is sent on
    // the next loop(): a weak WiFi link often recovers by itself.
    if (!client->connected() || millis() - lastUploadProgress > PIECE_STALL_MS) {
      pieceFailed("Failed to send a piece");
    }
    return;
  }
  if (pieceSent == pieceLength) {
    finishPiece();
  }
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