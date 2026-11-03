#ifndef PHOTO_TAKER_H
#define PHOTO_TAKER_H

#include "debug.h"
#include <ArduinoHttpClient.h>
#include "Arducam_Mega.h"

// Image data is read from the camera and written to the socket in chunks of this size, one
// chunk per loop(). Kept small so a slow WiFi link can't block loop() past the 8.3s watchdog.
#define  BUFFER_SIZE  4096

// Values of `autoFocus` in the server's camera config
#define AUTO_FOCUS_OFF         0
#define AUTO_FOCUS_SINGLE      1 // focus once before each photo
#define AUTO_FOCUS_CONTINUOUS  2

// getAutoFocusSta() value once the lens is in focus
#define FOCUS_FINISHED     0x10
// How long to wait for focus after configureCamera() before taking the photo anyway
#define FOCUS_TIMEOUT_MS   7000

struct CameraConfig {
  uint32_t exposureSettleSeconds; // time auto exposure gets to adjust before the photo
  uint8_t autoExposure;
  uint8_t autoFocus; // AUTO_FOCUS_*
  uint8_t autoISOSensitive;
  uint8_t autoWhiteBalance;
  uint8_t autoWhiteBalanceMode; // 0-4 auto,sunny,office,cloudy,home
  uint32_t absoluteExposure; // exposure in ms? uint32_t
  uint8_t brightness; // 0-8
  uint8_t contrast; // 0-6
  uint8_t EV; // 0-6
  uint8_t ISOSensitivity; // manual gain int
  uint8_t saturation; // 0-6
  uint8_t sharpness; // 0-8     
};

struct ServerResponse {
  bool takePicture;
  CameraConfig config;
};

enum PICTURE_STATE {
  IDLE,
  PHOTO_CONFIG_UPDATED,
  CAMERA_RESET,
  CAMERA_CONFIGURED,
  PICTURE_TAKEN,
  UPLOAD_STARTED,
};

class PhotoTaker {
public:
  PhotoTaker(Arducam_Mega& arducam, Client& client, Debug& debug);
  bool begin(const char* cameraId, const char* serverIp, uint16_t serverPort, const char* key);
  void loop();
  char* getCameraId();

private:
  char cameraId[20];
  // "Bearer <key>": the server's keys are 64 hex digits
  char authorization[80];
  uint8_t imageBuff[BUFFER_SIZE] = {0};
  unsigned long lastConfigCheck = 0;
  Debug* debug;
  Client* client;
  HttpClient* httpClient = nullptr;
  Arducam_Mega* arducam;
  ServerResponse serverResponse;
  bool getPhotoConfig();
  void resetCamera();
  void configureCamera();
  PICTURE_STATE state = IDLE;
  uint32_t lastStateChange;
  uint32_t pictureLength;
  uint32_t bytesUploaded;
  int bufferPosition;
  uint32_t lastUploadUpdate;
  uint32_t lastFocusCheck = 0;
  bool focusDone = false;
  bool wifiDisconnectLogged = false;
  bool waitingForFocus(uint32_t now);
  bool takePicture();
  bool startUpload();
  bool continueUpload();
};
#endif