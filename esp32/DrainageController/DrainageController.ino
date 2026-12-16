/*
  DrainageGuard - ESP32 standalone controller + Firebase Realtime Database

  BLOCKAGE RULE (updated per user request):
    - BOTH float switches must be active continuously for 5 seconds.
    - YF-S201 flow rate is telemetry ONLY and is NOT part of blockage detection.

  Cleaning verification:
    - After each cycle, wait 5 seconds.
    - If the upper float is now inactive, treat the high-water condition as cleared.
    - Otherwise retry once.
    - If the upper float remains active after 2 cycles, stop the motors and
      publish a manual-cleaning-required alert to the website (no SMS).

  Required libraries:
    - ESP32Servo
    - ArduinoJson (v6 or v7)

  Copy secrets.example.h to secrets.h and enter your own private credentials.
*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <ESP32Servo.h>
#include "secrets.h"

// ---------------- GPIO ----------------
#define LOWER_FLOAT_PIN 27
#define UPPER_FLOAT_PIN 26
#define RAIN_PIN        25
#define FLOW_PIN        32
#define SERVO_PIN       18
#define MOTOR_IN1       19
#define MOTOR_IN2       23

// ---------------- Hardware configuration ----------------
const bool FLOAT_ACTIVE_LOW = true;
const bool RAIN_ACTIVE_LOW = true;
const float CALIBRATION_FACTOR = 377.2f; // provisional user-calibrated value

const int SERVO_HOME_ANGLE = 90;
const int SERVO_CLEAN_ANGLE = 75;

const unsigned long BLOCKAGE_CONFIRM_MS = 5000;
const unsigned long SERVO_MOVE_MS = 1500;
const unsigned long MOTOR_RUN_MS = 2000;
const unsigned long VERIFY_SETTLE_MS = 5000;
const unsigned long COOLDOWN_MS = 30000;
const uint8_t MAX_AUTO_ATTEMPTS = 2;

// Automatic mode is deliberately OFF on first commissioning.
// Enable it from the website only after supervised dry/clear tests.
bool automaticMode = false;

const char *DEVICE_PATH = "/drainage/device1";

// ---------------- Hardware objects/state ----------------
Servo cleaningServo;
Preferences preferences;

volatile uint32_t pulseCount = 0;
uint32_t totalPulses = 0;
float flowRateLpm = 0.0f;
float totalWaterLitres = 0.0f;
unsigned long lastFlowSampleMs = 0;

bool lowerWaterLevel = false;
bool upperWaterLevel = false;
bool rainDetected = false;

bool manualCleaningRequired = false;
bool blockageDetected = false;
bool blockageTimerStarted = false;
bool blockageLatched = false;
unsigned long blockageStartMs = 0;

bool boMotorRunning = false;
int servoAngleCommanded = SERVO_HOME_ANGLE;
uint8_t cleaningAttempts = 0;
String cleaningStatus = "IDLE";

// ---------------- Cleaning state machine ----------------
enum CleaningState {
  CLEAN_IDLE,
  CLEAN_SERVO_TO_WORK,
  CLEAN_MOTOR_RUNNING,
  CLEAN_SERVO_HOME,
  CLEAN_VERIFY_WAIT,
  CLEAN_COOLDOWN,
  SERVO_TEST_TO_WORK,
  SERVO_TEST_HOME,
  BRUSH_TEST_RUNNING
};
CleaningState cleaningState = CLEAN_IDLE;
unsigned long cleaningStateStartedMs = 0;
bool currentCycleIsAutomatic = false;
String activeCommandId = "";

// ---------------- Firebase / Wi-Fi state ----------------
String firebaseIdToken = "";
String lastProcessedCommandId = "";
unsigned long lastAuthMs = 0;
unsigned long lastWifiAttemptMs = 0;
unsigned long lastTelemetryMs = 0;
unsigned long lastCommandPollMs = 0;
bool firebaseReady = false;

// ============================================================
// FLOW SENSOR ISR
// ============================================================
void IRAM_ATTR flowPulseISR() {
  pulseCount++;
}

// ============================================================
// LOW-LEVEL MOTOR CONTROL
// ============================================================
void stopBOMotor() {
  digitalWrite(MOTOR_IN1, LOW);
  digitalWrite(MOTOR_IN2, LOW);
  boMotorRunning = false;
}

void startBOMotor() {
  digitalWrite(MOTOR_IN1, HIGH);
  digitalWrite(MOTOR_IN2, LOW);
  boMotorRunning = true;
}

void setServoAngle(int angle) {
  servoAngleCommanded = angle;
  cleaningServo.write(angle);
}

// ============================================================
// SENSOR READS
// ============================================================
bool readActiveInput(int pin, bool activeLow) {
  int value = digitalRead(pin);
  return activeLow ? (value == LOW) : (value == HIGH);
}

void readSensors() {
  lowerWaterLevel = readActiveInput(LOWER_FLOAT_PIN, FLOAT_ACTIVE_LOW);
  upperWaterLevel = readActiveInput(UPPER_FLOAT_PIN, FLOAT_ACTIVE_LOW);
  rainDetected = readActiveInput(RAIN_PIN, RAIN_ACTIVE_LOW);
}

void updateFlowMeasurement() {
  const unsigned long now = millis();
  const unsigned long elapsed = now - lastFlowSampleMs;
  if (elapsed < 1000) return;

  noInterrupts();
  const uint32_t pulses = pulseCount;
  pulseCount = 0;
  interrupts();

  totalPulses += pulses;
  const float pulsesPerSecond = (pulses * 1000.0f) / (float)elapsed;
  flowRateLpm = (pulsesPerSecond * 60.0f) / CALIBRATION_FACTOR;
  totalWaterLitres = (float)totalPulses / CALIBRATION_FACTOR;
  lastFlowSampleMs = now;
}

// ============================================================
// FIREBASE HTTPS HELPERS
// Prototype note: setInsecure() disables certificate validation.
// For deployment, replace it with trusted CA certificate validation.
// ============================================================
String databaseUrl() {
  String base = String(FIREBASE_DATABASE_URL);
  while (base.endsWith("/")) base.remove(base.length() - 1);
  return base;
}

bool httpsRequest(const String &url, const String &method,
                  const String &body, String &response,
                  const String &contentType = "application/json") {
  WiFiClientSecure client;
  client.setInsecure(); // Prototype convenience; use CA validation in deployment.
  HTTPClient http;
  http.setTimeout(2500);

  if (!http.begin(client, url)) return false;
  http.addHeader("Content-Type", contentType);

  int code = -1;
  if (method == "GET") {
    code = http.GET();
  } else {
    code = http.sendRequest(method.c_str(), body);
  }

  response = http.getString();
  http.end();

  if (code >= 200 && code < 300) return true;
  Serial.printf("HTTPS %s failed: HTTP %d\n", method.c_str(), code);
  if (response.length()) Serial.println(response);
  if (code == 401) firebaseIdToken = "";
  return false;
}

bool firebaseSignIn() {
  if (WiFi.status() != WL_CONNECTED) return false;

  const String url = String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + FIREBASE_API_KEY;
  DynamicJsonDocument payload(512);
  payload["email"] = FIREBASE_USER_EMAIL;
  payload["password"] = FIREBASE_USER_PASSWORD;
  payload["returnSecureToken"] = true;
  String body;
  serializeJson(payload, body);

  String response;
  if (!httpsRequest(url, "POST", body, response)) {
    firebaseReady = false;
    return false;
  }

  DynamicJsonDocument result(4096);
  DeserializationError error = deserializeJson(result, response);
  if (error) {
    Serial.println("Firebase sign-in response parse error.");
    firebaseReady = false;
    return false;
  }

  firebaseIdToken = result["idToken"].as<String>();
  if (firebaseIdToken.isEmpty()) {
    Serial.println("Firebase sign-in returned no ID token.");
    firebaseReady = false;
    return false;
  }

  lastAuthMs = millis();
  firebaseReady = true;
  Serial.println("Firebase authenticated.");
  return true;
}

bool ensureFirebaseAuth() {
  if (WiFi.status() != WL_CONNECTED) {
    firebaseReady = false;
    return false;
  }

  // Re-authenticate periodically before the ID token expires.
  if (!firebaseReady || firebaseIdToken.isEmpty() ||
      millis() - lastAuthMs > 50UL * 60UL * 1000UL) {
    return firebaseSignIn();
  }
  return true;
}

bool firebaseRequest(const String &path, const String &method,
                     const String &body, String &response) {
  if (!ensureFirebaseAuth()) return false;
  String url = databaseUrl() + path + ".json?auth=" + firebaseIdToken;
  return httpsRequest(url, method, body, response);
}

bool firebasePatch(const String &path, const String &jsonBody) {
  String response;
  return firebaseRequest(path, "PATCH", jsonBody, response);
}

bool firebasePut(const String &path, const String &jsonBody) {
  String response;
  return firebaseRequest(path, "PUT", jsonBody, response);
}

// ============================================================
// DATABASE TELEMETRY / ALERTS
// ============================================================
const char *cleaningStateName() {
  switch (cleaningState) {
    case CLEAN_IDLE: return "IDLE";
    case CLEAN_SERVO_TO_WORK: return "SERVO_MOVING_TO_CLEAN";
    case CLEAN_MOTOR_RUNNING: return "BO_MOTOR_RUNNING";
    case CLEAN_SERVO_HOME: return "SERVO_RETURNING_HOME";
    case CLEAN_VERIFY_WAIT: return "VERIFYING_WATER_LEVEL";
    case CLEAN_COOLDOWN: return "COOLDOWN";
    case SERVO_TEST_TO_WORK: return "SERVO_TEST";
    case SERVO_TEST_HOME: return "SERVO_RETURNING_HOME";
    case BRUSH_TEST_RUNNING: return "BRUSH_TEST";
  }
  return "UNKNOWN";
}

void publishTelemetry() {
  DynamicJsonDocument doc(1536);
  doc["lowerFloatActive"] = lowerWaterLevel;
  doc["upperFloatActive"] = upperWaterLevel;
  doc["rainDetected"] = rainDetected;
  doc["flowRateLpm"] = flowRateLpm;
  doc["totalWaterLitres"] = totalWaterLitres;
  doc["totalPulses"] = totalPulses;
  doc["automaticMode"] = automaticMode;
  doc["blockageDetected"] = blockageDetected;
  doc["manualCleaningRequired"] = manualCleaningRequired;
  doc["cleaningStatus"] = cleaningStatus;
  doc["cleaningState"] = cleaningStateName();
  doc["cleaningAttempts"] = cleaningAttempts;
  doc["servoAngle"] = servoAngleCommanded;
  doc["servoStatus"] = (cleaningState == CLEAN_IDLE || cleaningState == CLEAN_COOLDOWN) ? "Standby" : "Moving / commanded";
  doc["boMotorRunning"] = boMotorRunning;
  JsonObject stamp = doc.createNestedObject("lastUpdated");
  stamp[".sv"] = "timestamp";

  String body;
  serializeJson(doc, body);
  firebasePut(String(DEVICE_PATH) + "/telemetry", body);

}

void publishManualAlert() {
  DynamicJsonDocument doc(768);
  doc["required"] = true;
  doc["message"] = "Automatic cleaning failed after two attempts. Manual cleaning and inspection are required.";
  doc["attempts"] = cleaningAttempts;
  doc["status"] = "PENDING";
  JsonObject stamp = doc.createNestedObject("createdAt");
  stamp[".sv"] = "timestamp";
  String body;
  serializeJson(doc, body);
  firebasePut(String(DEVICE_PATH) + "/alerts/manualCleaningRequired", body);
}

void clearManualAlert() {
  DynamicJsonDocument doc(256);
  doc["required"] = false;
  doc["message"] = "Manual cleaning alert acknowledged after upper float returned to normal.";
  doc["attempts"] = cleaningAttempts;
  doc["status"] = "RESOLVED";
  JsonObject stamp = doc.createNestedObject("resolvedAt");
  stamp[".sv"] = "timestamp";
  String body;
  serializeJson(doc, body);
  firebasePut(String(DEVICE_PATH) + "/alerts/manualCleaningRequired", body);
}

// ============================================================
// COMMAND ACKNOWLEDGEMENT
// ============================================================
void updateCommandStatus(const String &status, const String &message) {
  if (activeCommandId.isEmpty()) return;
  DynamicJsonDocument doc(384);
  doc["status"] = status;
  doc["message"] = message;
  JsonObject stamp = doc.createNestedObject("updatedAt");
  stamp[".sv"] = "timestamp";
  String body;
  serializeJson(doc, body);
  firebasePatch(String(DEVICE_PATH) + "/commands/latest", body);
}

void finishActiveCommand(const String &status, const String &message) {
  updateCommandStatus(status, message);
  activeCommandId = "";
}

// ============================================================
// CLEANING MECHANISM
// ============================================================
bool mechanismBusy() {
  return cleaningState != CLEAN_IDLE && cleaningState != CLEAN_COOLDOWN;
}

void startNextCleaningAttempt();

void startAutomaticCleaning() {
  if (manualCleaningRequired || mechanismBusy()) return;
  cleaningAttempts = 0;
  currentCycleIsAutomatic = true;
  startNextCleaningAttempt();
}

void startNextCleaningAttempt() {
  if (cleaningAttempts >= MAX_AUTO_ATTEMPTS) return;
  cleaningAttempts++;
  cleaningStatus = "CLEANING_ATTEMPT_" + String(cleaningAttempts);
  Serial.printf("Starting automatic cleaning attempt %u of %u\n", cleaningAttempts, MAX_AUTO_ATTEMPTS);
  stopBOMotor();
  setServoAngle(SERVO_CLEAN_ANGLE);
  cleaningState = CLEAN_SERVO_TO_WORK;
  cleaningStateStartedMs = millis();
}

void startManualCleaning() {
  if (mechanismBusy() || manualCleaningRequired) {
    finishActiveCommand("REJECTED", "Cleaner is busy or manual cleaning is required.");
    return;
  }
  currentCycleIsAutomatic = false;
  cleaningAttempts = 1;
  cleaningStatus = "MANUAL_CLEANING";
  stopBOMotor();
  setServoAngle(SERVO_CLEAN_ANGLE);
  cleaningState = CLEAN_SERVO_TO_WORK;
  cleaningStateStartedMs = millis();
}

void startServoTest() {
  if (mechanismBusy()) {
    finishActiveCommand("REJECTED", "Cleaner is busy.");
    return;
  }
  stopBOMotor();
  cleaningStatus = "SERVO_TEST";
  setServoAngle(SERVO_CLEAN_ANGLE);
  cleaningState = SERVO_TEST_TO_WORK;
  cleaningStateStartedMs = millis();
}

void startBrushTest() {
  if (mechanismBusy()) {
    finishActiveCommand("REJECTED", "Cleaner is busy.");
    return;
  }
  cleaningStatus = "BRUSH_TEST";
  startBOMotor();
  cleaningState = BRUSH_TEST_RUNNING;
  cleaningStateStartedMs = millis();
}

void stopAllCleaning() {
  stopBOMotor();
  automaticMode = false;
  preferences.putBool("autoMode", false);
  blockageLatched = true;
  // Move to home only as a command; a mechanically jammed servo
  // may not reach it. Keep a physical power cutoff accessible.
  setServoAngle(SERVO_HOME_ANGLE);
  cleaningState = CLEAN_IDLE;
  cleaningStatus = manualCleaningRequired ? "MANUAL_CLEANING_REQUIRED" : "STOPPED";
  currentCycleIsAutomatic = false;
  blockageTimerStarted = false;
}

void updateCleaningStateMachine() {
  const unsigned long now = millis();

  switch (cleaningState) {
    case CLEAN_IDLE:
      break;

    case CLEAN_SERVO_TO_WORK:
      if (now - cleaningStateStartedMs >= SERVO_MOVE_MS) {
        startBOMotor();
        cleaningStatus = "BO_MOTOR_RUNNING";
        cleaningState = CLEAN_MOTOR_RUNNING;
        cleaningStateStartedMs = now;
      }
      break;

    case CLEAN_MOTOR_RUNNING:
      if (now - cleaningStateStartedMs >= MOTOR_RUN_MS) {
        stopBOMotor();
        setServoAngle(SERVO_HOME_ANGLE);
        cleaningStatus = "SERVO_RETURNING_HOME";
        cleaningState = CLEAN_SERVO_HOME;
        cleaningStateStartedMs = now;
      }
      break;

    case CLEAN_SERVO_HOME:
      if (now - cleaningStateStartedMs >= SERVO_MOVE_MS) {
        if (currentCycleIsAutomatic) {
          cleaningStatus = "WAITING_TO_VERIFY";
          cleaningState = CLEAN_VERIFY_WAIT;
          cleaningStateStartedMs = now;
        } else {
          cleaningStatus = "CLEANING_COMPLETED";
          cleaningState = CLEAN_COOLDOWN;
          cleaningStateStartedMs = now;
          finishActiveCommand("COMPLETED", "Manual cleaning cycle completed.");
        }
      }
      break;

    case CLEAN_VERIFY_WAIT:
      if (now - cleaningStateStartedMs >= VERIFY_SETTLE_MS) {
        readSensors();
        // Flow is deliberately NOT checked here. Success is based on
        // upper float returning to NORMAL only.
        if (!upperWaterLevel) {
          cleaningStatus = "CLEANING_SUCCESSFUL";
          blockageDetected = false;
          Serial.println("Cleaning verification successful: upper float is normal.");
          cleaningState = CLEAN_COOLDOWN;
          cleaningStateStartedMs = now;
        } else if (cleaningAttempts < MAX_AUTO_ATTEMPTS) {
          Serial.println("Upper float still active. Retrying once.");
          startNextCleaningAttempt();
        } else {
          stopBOMotor();
          setServoAngle(SERVO_HOME_ANGLE);
          manualCleaningRequired = true;
          preferences.putBool("manualReq", true);
          cleaningStatus = "MANUAL_CLEANING_REQUIRED";
          blockageDetected = true;
          Serial.println("Automatic cleaning failed twice. Manual cleaning required.");
          publishManualAlert();
          cleaningState = CLEAN_IDLE;
          finishActiveCommand("FAILED", "Automatic cleaning failed. Manual cleaning required.");
        }
      }
      break;

    case CLEAN_COOLDOWN:
      if (now - cleaningStateStartedMs >= COOLDOWN_MS) {
        cleaningState = CLEAN_IDLE;
        if (!manualCleaningRequired) cleaningStatus = "IDLE";
      }
      break;

    case SERVO_TEST_TO_WORK:
      if (now - cleaningStateStartedMs >= SERVO_MOVE_MS) {
        setServoAngle(SERVO_HOME_ANGLE);
        cleaningState = SERVO_TEST_HOME;
        cleaningStateStartedMs = now;
      }
      break;

    case SERVO_TEST_HOME:
      if (now - cleaningStateStartedMs >= SERVO_MOVE_MS) {
        cleaningStatus = "IDLE";
        cleaningState = CLEAN_IDLE;
        finishActiveCommand("COMPLETED", "Servo test completed.");
      }
      break;

    case BRUSH_TEST_RUNNING:
      if (now - cleaningStateStartedMs >= 1500) {
        stopBOMotor();
        cleaningStatus = "IDLE";
        cleaningState = CLEAN_IDLE;
        finishActiveCommand("COMPLETED", "Brush motor test completed.");
      }
      break;
  }
}

// ============================================================
// BLOCKAGE DETECTION — BOTH FLOATS ONLY, NO FLOW CONDITION
// ============================================================
void monitorBlockage() {
  const unsigned long now = millis();
  const bool bothFloatsActive = lowerWaterLevel && upperWaterLevel;
  blockageDetected = bothFloatsActive || manualCleaningRequired;

  // Rearm after the water level has fallen: either float becomes inactive.
  if (!lowerWaterLevel || !upperWaterLevel) {
    blockageLatched = false;
    blockageTimerStarted = false;
  }

  if (!automaticMode || manualCleaningRequired ||
      cleaningState != CLEAN_IDLE || blockageLatched) {
    if (!bothFloatsActive) blockageTimerStarted = false;
    return;
  }

  if (bothFloatsActive) {
    if (!blockageTimerStarted) {
      blockageTimerStarted = true;
      blockageStartMs = now;
      Serial.println("Both floats active. Confirming high-water condition...");
    }

    if (now - blockageStartMs >= BLOCKAGE_CONFIRM_MS) {
      blockageTimerStarted = false;
      blockageLatched = true;
      blockageDetected = true;
      startAutomaticCleaning();
    }
  } else {
    blockageTimerStarted = false;
  }
}

// ============================================================
// FIREBASE COMMAND POLLING
// ============================================================
void processFirebaseCommand(const String &json) {
  if (json.isEmpty() || json == "null") return;

  DynamicJsonDocument doc(1536);
  if (deserializeJson(doc, json)) return;

  String commandId = doc["commandId"] | "";
  String action = doc["action"] | "";
  String status = doc["status"] | "";

  if (commandId.length() == 0 || action.length() == 0 || status != "PENDING") return;
  if (commandId == lastProcessedCommandId) return;

  // Persist command ID before doing any physical action to avoid replay after reboot.
  lastProcessedCommandId = commandId;
  preferences.putString("lastCmdId", lastProcessedCommandId);
  activeCommandId = commandId;
  updateCommandStatus("RUNNING", "ESP32 accepted command.");

  Serial.printf("Firebase command: %s\n", action.c_str());

  if (action == "SET_AUTO") {
    automaticMode = doc["enabled"] | false;
    preferences.putBool("autoMode", automaticMode);
    blockageTimerStarted = false;
    finishActiveCommand("COMPLETED", automaticMode ? "Automatic mode enabled." : "Automatic mode disabled.");
  } else if (action == "SERVO_TEST") {
    startServoTest();
  } else if (action == "BRUSH_TEST") {
    startBrushTest();
  } else if (action == "CLEAN_NOW") {
    startManualCleaning();
  } else if (action == "STOP") {
    stopAllCleaning();
    finishActiveCommand("COMPLETED", "BO motor stopped; cleaning sequence cancelled.");
  } else if (action == "ACK_MANUAL_CLEANED") {
    readSensors();
    if (!upperWaterLevel) {
      manualCleaningRequired = false;
  preferences.putBool("manualReq", false);
      blockageDetected = false;
      blockageLatched = false;
      cleaningStatus = "MANUAL_CLEANING_ACKNOWLEDGED";
      clearManualAlert();
      finishActiveCommand("COMPLETED", "Manual cleaning acknowledged; upper float is normal.");
    } else {
      finishActiveCommand("REJECTED", "Upper float is still active. Inspect the drain and wait for level to return to normal.");
    }
  } else {
    finishActiveCommand("REJECTED", "Unknown command.");
  }
}

void pollFirebaseCommands() {
  if (!ensureFirebaseAuth()) return;
  const unsigned long now = millis();
  if (now - lastCommandPollMs < 1200) return;
  lastCommandPollMs = now;

  String response;
  if (firebaseRequest(String(DEVICE_PATH) + "/commands/latest", "GET", "", response)) {
    processFirebaseCommand(response);
  }
}

// ============================================================
// WIFI CONNECTIVITY
// ============================================================
void maintainWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  firebaseReady = false;
  if (millis() - lastWifiAttemptMs >= 10000) {
    lastWifiAttemptMs = millis();
    Serial.println("Wi-Fi reconnecting...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
}

// ============================================================
// SERIAL DEBUG STATUS
// ============================================================
void printStatus() {
  static unsigned long lastPrint = 0;
  if (millis() - lastPrint < 2000) return;
  lastPrint = millis();

  Serial.println();
  Serial.println("===== DRAINAGE MONITOR =====");
  Serial.printf("Lower float: %s\n", lowerWaterLevel ? "ACTIVE" : "INACTIVE");
  Serial.printf("Upper float: %s\n", upperWaterLevel ? "HIGH WATER" : "NORMAL");
  Serial.printf("Rain: %s\n", rainDetected ? "DETECTED" : "NO RAIN");
  Serial.printf("Flow rate: %.2f L/min (monitor only)\n", flowRateLpm);
  Serial.printf("Total water: %.3f L\n", totalWaterLitres);
  Serial.printf("Total pulses: %lu\n", (unsigned long)totalPulses);
  Serial.printf("Automatic mode: %s\n", automaticMode ? "ENABLED" : "DISABLED");
  Serial.printf("Blockage detected: %s\n", blockageDetected ? "YES" : "NO");
  Serial.printf("Cleaning attempts: %u / %u\n", cleaningAttempts, MAX_AUTO_ATTEMPTS);
  Serial.printf("Cleaning status: %s\n", cleaningStatus.c_str());
  Serial.printf("Manual cleaning required: %s\n", manualCleaningRequired ? "YES" : "NO");
  Serial.printf("Firebase: %s\n", firebaseReady ? "CONNECTED" : "NOT CONNECTED");
  Serial.println("============================");
}

// ============================================================
// SETUP
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(300);

  preferences.begin("drainage", false);
  automaticMode = preferences.getBool("autoMode", false);
  manualCleaningRequired = preferences.getBool("manualReq", false);
  blockageLatched = manualCleaningRequired;
  if (manualCleaningRequired) cleaningStatus = "MANUAL_CLEANING_REQUIRED";
  lastProcessedCommandId = preferences.getString("lastCmdId", "");

  pinMode(LOWER_FLOAT_PIN, INPUT_PULLUP);
  pinMode(UPPER_FLOAT_PIN, INPUT_PULLUP);
  pinMode(RAIN_PIN, INPUT);
  pinMode(FLOW_PIN, INPUT); // External 10k pull-up to 3V3 assumed for open-collector YF-S201.

  pinMode(MOTOR_IN1, OUTPUT);
  pinMode(MOTOR_IN2, OUTPUT);
  stopBOMotor();

  cleaningServo.setPeriodHertz(50);
  cleaningServo.attach(SERVO_PIN, 1000, 2000);
  setServoAngle(SERVO_HOME_ANGLE);

  attachInterrupt(digitalPinToInterrupt(FLOW_PIN), flowPulseISR, FALLING);

  readSensors();
  lastFlowSampleMs = millis();

  Serial.println();
  Serial.println("DRAINAGEGUARD ESP32 CONTROLLER");
  Serial.println("Blockage condition: BOTH floats active for 5 seconds.");
  Serial.println("YF-S201 flow is telemetry only; not used for blockage detection.");
  Serial.printf("Automatic mode restored: %s\n", automaticMode ? "ON" : "OFF");

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiAttemptMs = millis();
}

// ============================================================
// MAIN LOOP — LOCAL CONTROL CONTINUES WITHOUT INTERNET
// ============================================================
void loop() {
  readSensors();
  updateFlowMeasurement();
  updateCleaningStateMachine();
  monitorBlockage();

  maintainWiFi();

  // Firebase HTTPS requests are synchronous. Do not perform them while
  // the servo or BO motor is physically moving, so network delays cannot
  // extend a timed motor run. Local sensor/cleaning logic always runs first.
  const bool actuatorMoving =
      boMotorRunning ||
      cleaningState == CLEAN_SERVO_TO_WORK ||
      cleaningState == CLEAN_SERVO_HOME ||
      cleaningState == SERVO_TEST_TO_WORK ||
      cleaningState == SERVO_TEST_HOME;

  if (WiFi.status() == WL_CONNECTED && !actuatorMoving) {
    ensureFirebaseAuth();
    pollFirebaseCommands();

    if (firebaseReady && !blockageTimerStarted &&
        millis() - lastTelemetryMs >= 2500) {
      lastTelemetryMs = millis();
      publishTelemetry();
    }
  }

  printStatus();
  delay(5);
}
