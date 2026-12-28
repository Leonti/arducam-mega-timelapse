#include "debug.h"
#include "board.h"

Debug::Debug(PubSubClient& pubsub) {
  this->pubsub = &pubsub; 
}

bool Debug::begin(const char* debugTopic) {
  strcpy(this->debugTopic, debugTopic);
  isReady = true;
  return true;
}

void Debug::debug(const char* message) {
  if (isReady) {
    // Publishing can block for a few seconds on a bad connection, on top of whatever the
    // caller has just been waiting for
    watchdogReset();
    pubsub->publish(debugTopic, message);
    watchdogReset();
  }
  Serial.println(message);
}