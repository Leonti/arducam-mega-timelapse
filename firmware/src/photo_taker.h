#ifndef PHOTO_TAKER_H
#define PHOTO_TAKER_H

#include "debug.h"
#include <ArduinoHttpClient.h>
#include <WiFi.h>
#include "Arducam_Mega.h"

// A photo is sent in pieces, each in its own request. The camera only lets the photo be read
// once, so a piece stays in a buffer of this size until the server has confirmed it, and can be
// sent again.
#define  BUFFER_SIZE  32768
// Pieces fill the buffer on a good connection. Each failure halves them, down to this, since
// small ones are more likely to get through a bad one, and each success doubles them again.
#define MIN_PIECE_SIZE  4096
// Bad connections also lose big packets much more often than small ones: 90% of 1400 byte ones
// and 20% of 300 byte ones, on the worst of these cameras. Small ones are slower on a good
// connection, so each failure goes to the next size here, and a photo without any goes back one.
#define PACKET_SIZES  {1500, 600, 300}

// How much of a piece is written to the socket per loop(). Kept small so a slow WiFi link can't
// block a write past the watchdog, but at least a few packets: with 1KB writes, uploads were
// 30% slower.
#define WRITE_SIZE  4096

// How long connecting to the server may take. Long enough for a lost packet to be sent again.
#define CONNECT_TIMEOUT_S  6
// How long a write may block without sending anything. It isn't a failure: loop() carries on
// where it stopped. The ESP32 ignores this, see watchdogBegin().
#define WRITE_TIMEOUT_S    1
// How long a piece may go without sending anything before it's sent again
#define PIECE_STALL_MS     12000
// How long the server gets to answer a piece
#define PIECE_RESPONSE_TIMEOUT_MS 20000
#define PIECE_RETRY_DELAY_MS      1000
// The photo is given up after this long without the server confirming a piece
#define UPLOAD_GIVE_UP_MS  (10 * 60 * 1000)
// How long the server gets to answer the request for the photo config
#define CONFIG_RESPONSE_TIMEOUT_MS 10000
// How long reading a response may stall once it has started to arrive
#define RESPONSE_READ_TIMEOUT_MS   5000

// Values of `autoFocus` in the server's camera config
#define AUTO_FOCUS_OFF         0
#define AUTO_FOCUS_SINGLE      1 // focus once before each photo
#define AUTO_FOCUS_CONTINUOUS  2

// How often loop() looks for a camera that isn't connected
#define CAMERA_CHECK_MS    5000
// How long a camera gets to answer after a reset before it counts as missing
#define CAMERA_RESET_TIMEOUT_MS 1000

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
  CAMERA_WAKING, // reset sent, waiting for the camera to answer
  CAMERA_RESET,
  CAMERA_CONFIGURED,
  PICTURE_TAKEN,
  UPLOAD_STARTED,
};

// Takes a photo with one camera whenever the server says one is due, and uploads it.
//
// The camera can be unplugged and plugged back in at any time. The camera library waits for
// the camera without a timeout, so it would hang on a missing camera: before each step that
// talks to the camera, loop() checks that it answers. A missing camera is looked for every
// CAMERA_CHECK_MS, and only takes photos once it's found.
class PhotoTaker {
public:
  PhotoTaker(const char* cameraId, Arducam_Mega& arducam, WiFiClient& client, Debug& debug);
  bool begin(const char* serverIp, uint16_t serverPort, const char* key);
  void loop();
  char* getCameraId();
  bool isCameraConnected();
  // True once a photo is taken, while it's being sent, a bit per loop()
  bool isUploading();
  // True from when the server asks for a photo until it's uploaded or has failed
  bool isTakingPhoto();
  // True while taking a photo or looking for the camera: either way, the camera may be
  // awake. Other cameras wait until this is false.
  bool isBusy();
  // When the server last answered, 0 for never
  unsigned long lastServerContact();
  // Requests to the server since boot, and how many of them got no answer
  uint32_t requestCount();
  uint32_t failedRequestCount();
  // Failed attempts to send a piece of a photo since the last one that worked
  uint32_t consecutiveFailures();

private:
  char cameraId[20] = "";
  // "Bearer <key>": the server's keys are 64 hex digits
  char authorization[80];
  // Shared, because only one camera takes and sends a photo at a time
  static uint8_t imageBuff[BUFFER_SIZE];
  unsigned long lastConfigCheck = 0;
  Debug* debug;
  WiFiClient* client;
  HttpClient* httpClient = nullptr;
  Arducam_Mega* arducam;
  ServerResponse serverResponse;
  bool cameraConnected = false;
  // While the camera is missing: a reset has been sent and loop() waits for an answer
  bool connecting = false;
  unsigned long resetStarted = 0;
  // When the camera was last looked for and not found
  unsigned long lastCameraCheck = 0;
  // Whether the current outage has been logged
  bool cameraMissingLogged = false;
  // A debug message, starting with the camera ID: a board can have two cameras
  void log(const char* format, ...) __attribute__((format(printf, 2, 3)));
  void connectLoop(unsigned long now);
  void startCameraReset();
  bool cameraAnswers();
  void cameraLost();
  bool getPhotoConfig();
  void resetCamera();
  void configureCamera();
  PICTURE_STATE state = IDLE;
  uint32_t lastStateChange = 0;
  uint32_t pictureLength;
  uint32_t photoId;       // tells the server which pieces belong together
  uint32_t bytesUploaded; // confirmed by the server
  uint32_t bufferStart;   // where in the photo imageBuff starts
  uint32_t bufferLength;
  uint32_t pieceSize;     // the most to send in one piece
  uint32_t pieceLength;   // of the piece being sent, 0 between pieces
  uint32_t pieceSent;     // how much of it has been written to the socket
  uint32_t piecesResent;
  int packetSizeIndex = 0; // in PACKET_SIZES
  unsigned long lastUploadProgress = 0; // when a write last sent something
  unsigned long lastPieceConfirmed = 0;
  unsigned long lastPieceFailure = 0;
  unsigned long lastContact = 0;
  uint32_t requests = 0;
  uint32_t failedRequests = 0;
  uint32_t failuresInARow = 0;
  uint32_t lastUploadUpdate = 0;
  uint32_t lastFocusCheck = 0;
  bool focusDone = false;
  bool wifiDisconnectLogged = false;
  bool waitingForFocus(uint32_t now);
  bool takePicture();
  void startUpload();
  void continueUpload();
  bool fillBuffer();
  bool startPiece();
  void finishPiece();
  void pieceFailed(const char* reason);
  void uploadFailed(const char* reason);
  int waitForStatusCode(unsigned long timeoutMs);
  String readResponseBody();
};
#endif