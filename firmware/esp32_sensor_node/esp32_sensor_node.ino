#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <math.h>

// =====================================================
// SAFERIDE - ESP32 #1 SENSOR NODE + MOTOR CONTROLLER
// =====================================================

// ---------------- WIFI CONFIGURATION ----------------

const char* AP_SSID = "CollisionNet";
const char* AP_PASSWORD = "Saferide123";

const char* HOTSPOT_SSID = "realme P3 5G w24h";
const char* HOTSPOT_PASSWORD = "1a2b3c4d";

// ---------------- CLOUD CONFIGURATION ----------------

const char* API_URL =
  "https://iot-collision-detection.onrender.com/api/events";
// Cloud health endpoint — separate from collision uploads
const char* CLOUD_HEALTH_URL =
  "https://iot-collision-detection.onrender.com/health";

// Set when ESP32 #2 requests a cloud health check
portMUX_TYPE healthMux = portMUX_INITIALIZER_UNLOCKED;
bool cloudHealthCheckRequested = false;
// Generate a new key if the previous key was exposed.
const char* API_KEY = "5ecd4d1928d83ba7eade55bb763e71cdfb3a2efb9e4024c2f23e852d284bfb53";
// ---------------- EMERGENCY CONTACT ------------------

// Include country code, e.g. +91XXXXXXXXXX.
const char* EMERGENCY_PHONE = "+919380056982";

// ---------------- TELEGRAM ALERTS --------------------
// 1) Telegram -> search @BotFather -> /newbot -> copy the token.
// 2) Open your new bot in Telegram and press Start (send it any message).
// 3) In a browser open: https://api.telegram.org/bot<TOKEN>/getUpdates
//    and copy the number after "chat":{"id": (group ids are negative).
const char* TELEGRAM_BOT_TOKEN = "9242466033:AAEHsp71g-IPaqbA2nShRkFUB2A-oyF9wjY";
const char* TELEGRAM_CHAT_ID   = "9012760457";

// Set to true again once the SIM800L is working and you want SMS as a backup.
const bool ENABLE_SMS = false;

// ---------------- SENSOR PINS -----------------------

const int SDA_PIN = 21;
const int SCL_PIN = 22;
const int VIBRATION_PIN = 18;

// MPU6050 address: 0x68 (AD0 low) or 0x69 (AD0 high).
// Auto-detected in initializeMPU6050().
uint8_t MPU6050_ADDR = 0x68;

// ---------------- MOTOR PINS -------------------------

const int IN1 = 26;
const int IN2 = 27;
const int IN3 = 14;
const int IN4 = 13;

// ---------------- SIM800L UART -----------------------

// ESP32 RX receives SIM800L TXD.
// ESP32 TX transmits to SIM800L RXD.
const int GSM_RX_PIN = 32;
const int GSM_TX_PIN = 33;

HardwareSerial GSMSerial(1);

// ---------------- COMMUNICATION ----------------------

WiFiServer sensorServer(3333);
WiFiClient gatewayClient;
WebServer webServer(80);

SemaphoreHandle_t gatewayMutex = nullptr;
QueueHandle_t collisionQueue = nullptr;

// Only ONE TLS/HTTPS connection at a time (each needs ~40-50 KB heap).
SemaphoreHandle_t httpsMutex = nullptr;

struct HttpsLock {
  bool ok;
  explicit HttpsLock(TickType_t waitTicks) {
    ok = (httpsMutex != nullptr) &&
         (xSemaphoreTake(httpsMutex, waitTicks) == pdTRUE);
  }
  ~HttpsLock() {
    if (ok) xSemaphoreGive(httpsMutex);
  }
};

// ---------------- COLLISION SETTINGS -----------------

const int IMPACT_DELTA_THRESHOLD = 200;
const int VIBRATION_DELTA_THRESHOLD = 70;

const unsigned long EVENT_COOLDOWN_MS = 3000;
const unsigned long SAMPLE_INTERVAL_MS = 50;
const unsigned long COMMAND_TIMEOUT_MS = 800;
const unsigned long GPS_FRESH_MS = 15000;
const unsigned long SERIAL_PRINT_INTERVAL_MS = 500;  // Serial Monitor print rate
unsigned long lastSerialPrint = 0;

int16_t prevX = 0;
int16_t prevY = 0;
int16_t prevZ = 0;

bool havePrevious = false;
bool mpuReady = false;
unsigned long lastMpuRetry = 0;
unsigned long lastMpuErrorPrint = 0;
unsigned int consecutiveMpuErrors = 0;
const unsigned long MPU_RETRY_INTERVAL_MS = 5000;
const unsigned int MPU_ERROR_REINIT_COUNT = 10;
portMUX_TYPE sensorDataMux = portMUX_INITIALIZER_UNLOCKED;

unsigned long lastSample = 0;
unsigned long lastEvent = 0;
unsigned long lastTelemetryPrint = 0;
const unsigned long DASHBOARD_HEARTBEAT_INTERVAL_MS = 20000;

// Latest sensor readings for heartbeat telemetry
int16_t latestX = 0;
int16_t latestY = 0;
int16_t latestZ = 0;
int latestVibration = 0;
int latestDelta = 0;
unsigned long lastMotionCommand = 0;
unsigned long lastHotspotAttempt = 0;

char currentMotion = 'S';

float latestLat = 0.0f;
float latestLon = 0.0f;
bool latestGpsValid = false;
unsigned long latestGpsAt = 0;

String gatewayLine;
void sendLineToGateway(const String &line, bool logToSerial = true);

// ---------------- COLLISION QUEUE DATA ---------------

struct CollisionEvent {
  int16_t x;
  int16_t y;
  int16_t z;

  int vibration;
  int delta;

  float latitude;
  float longitude;
  bool gpsValid;
};

volatile unsigned long cloudSuccessCount = 0;
volatile unsigned long cloudFailureCount = 0;
volatile unsigned long smsSuccessCount = 0;
volatile unsigned long smsFailureCount = 0;

// =====================================================
// CLOUD HEALTH CHECK
// =====================================================

bool checkCloudHealth() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Cloud heartbeat failed: no internet.");
    return false;
  }

  HttpsLock lock(pdMS_TO_TICKS(15000));
  if (!lock.ok) {
    Serial.println("Cloud health: HTTPS busy, skipped.");
    return false;
  }

  WiFiClientSecure secureClient;

  // Prototype only; production should validate the certificate.
  secureClient.setInsecure();

  HTTPClient https;
  https.setConnectTimeout(4000);
  https.setTimeout(4000);

  if (!https.begin(secureClient, CLOUD_HEALTH_URL)) {
    Serial.println("Cloud heartbeat: HTTPS begin failed.");
    return false;
  }

  int code = https.GET();
  String response = https.getString();

  https.end();

  Serial.printf("Cloud health HTTP status: %d\n", code);

  if (response.length()) {
    Serial.println("Health response: " + response);
  }

  return code >= 200 && code < 300;
}

// =====================================================
// CLOUD HEALTH MONITOR TASK
// =====================================================

void cloudHealthTask(void *parameter) {
  for (;;) {
    bool runHealthCheck;

    portENTER_CRITICAL(&healthMux);
    runHealthCheck = cloudHealthCheckRequested;
    cloudHealthCheckRequested = false;
    portEXIT_CRITICAL(&healthMux);

    if (runHealthCheck) {
      Serial.println("Checking Render cloud health...");

      if (checkCloudHealth()) {
        sendLineToGateway("STATUS,CLOUD_HEARTBEAT_OK");
      } else {
        sendLineToGateway("STATUS,CLOUD_HEARTBEAT_FAILED");
      }
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// =====================================================
// MOTOR CONTROL
// =====================================================

void stopMotors() {
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, LOW);
  digitalWrite(IN3, LOW);
  digitalWrite(IN4, LOW);

  currentMotion = 'S';
}

void driveForward() {
  digitalWrite(IN1, HIGH);
  digitalWrite(IN2, LOW);
  digitalWrite(IN3, HIGH);
  digitalWrite(IN4, LOW);

  currentMotion = 'F';
}

void driveReverse() {
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, HIGH);
  digitalWrite(IN3, LOW);
  digitalWrite(IN4, HIGH);

  currentMotion = 'B';
}

void turnLeft() {
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, HIGH);
  digitalWrite(IN3, HIGH);
  digitalWrite(IN4, LOW);

  currentMotion = 'L';
}

void turnRight() {
  digitalWrite(IN1, HIGH);
  digitalWrite(IN2, LOW);
  digitalWrite(IN3, LOW);
  digitalWrite(IN4, HIGH);

  currentMotion = 'R';
}

// =====================================================
// WEB MOTOR CONTROL
// =====================================================

void handleCommand() {
  if (!webServer.hasArg("m") ||
      webServer.arg("m").length() == 0) {
    webServer.send(400, "text/plain", "Missing command");
    return;
  }

  char cmd = webServer.arg("m").charAt(0);

  switch (cmd) {
    case 'F':
      driveForward();
      break;

    case 'B':
      driveReverse();
      break;

    case 'L':
      turnLeft();
      break;

    case 'R':
      turnRight();
      break;

    case 'S':
      stopMotors();
      break;

    default:
      stopMotors();
      webServer.send(400, "text/plain", "Invalid command");
      return;
  }

  lastMotionCommand = millis();
  webServer.send(200, "text/plain", "OK");
}

const char PAGE[] PROGMEM = R"HTML(
<!doctype html>
<html>
<head>
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SafeRide Control</title>

<style>
body {
  font-family: Arial, sans-serif;
  text-align: center;
  background: #101827;
  color: white;
  margin: 0;
  padding: 20px;
}

h1 { margin-bottom: 5px; }

.panel {
  max-width: 380px;
  margin: 20px auto;
  padding: 20px;
  background: #1e293b;
  border-radius: 18px;
}

.grid {
  display: grid;
  grid-template-columns: repeat(3, 1fr);
  gap: 10px;
}

button {
  height: 75px;
  border: 0;
  border-radius: 14px;
  font-size: 17px;
  font-weight: bold;
  background: #38bdf8;
  color: #082f49;
  touch-action: none;
  user-select: none;
}

.stop {
  background: #fb7185;
  color: #4c0519;
}

small { color: #cbd5e1; }
</style>
</head>

<body>
<h1>SafeRide</h1>
<p>Local Wi-Fi motor control</p>

<div class="panel">
  <div class="grid">
    <div></div>
    <button data-cmd="F">FORWARD ▲</button>
    <div></div>

    <button data-cmd="L">LEFT ◀</button>
    <button class="stop" data-cmd="S">STOP</button>
    <button data-cmd="R">RIGHT ▶</button>

    <div></div>
    <button data-cmd="B">REVERSE ▼</button>
    <div></div>
  </div>

  <p id="status">Connecting...</p>
  <small>Release a direction button to stop.</small>
</div>

<script>
let active = null;
let timer = null;
let busy = false;
let pendingStop = false;
let requestController = null;

const statusEl = document.getElementById('status');

async function sendCommand(cmd) {
  if (cmd === 'S') {
    pendingStop = true;

    // Abort an outstanding browser request so STOP can be sent.
    if (requestController) {
      requestController.abort();
    }
  }

  if (busy && cmd !== 'S') return;

  busy = true;
  pendingStop = false;

  const controller = new AbortController();
  requestController = controller;

  try {
    const r = await fetch('/cmd?m=' + cmd + '&t=' + Date.now(), {
      cache: 'no-store',
      signal: controller.signal
    });

    statusEl.textContent = r.ok
      ? (cmd === 'S' ? 'Car stopped' : 'Car connected')
      : 'Command failed';

  } catch (e) {
    if (e.name !== 'AbortError') {
      statusEl.textContent = 'Connection lost';
    }
  } finally {
    if (requestController === controller) {
      requestController = null;
    }

    busy = false;

    if (pendingStop) {
      pendingStop = false;
      sendCommand('S');
    }
  }
}

function start(cmd) {
  clearInterval(timer);
  active = cmd;

  if (cmd === 'S') {
    stop();
    return;
  }

  sendCommand(cmd);

  // Repeat while held, helping maintain control.
  timer = setInterval(() => {
    if (active === cmd && !busy) {
      sendCommand(cmd);
    }
  }, 250);
}

function stop() {
  active = null;
  clearInterval(timer);
  sendCommand('S');
}

document.querySelectorAll('button[data-cmd]').forEach(btn => {
  const cmd = btn.dataset.cmd;

  btn.addEventListener('pointerdown', e => {
    e.preventDefault();
    start(cmd);
  });

  btn.addEventListener('pointerup', e => {
    e.preventDefault();
    stop();
  });

  btn.addEventListener('pointercancel', stop);

  btn.addEventListener('lostpointercapture', stop);

  btn.addEventListener('pointerleave', () => {
    if (active === cmd) stop();
  });
});

window.addEventListener('blur', stop);

document.addEventListener('visibilitychange', () => {
  if (document.hidden) stop();
});

sendCommand('S');
</script>
</body>
</html>
)HTML";

// =====================================================
// MPU6050 / GY-521 ACCELEROMETER
// =====================================================

bool writeRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(MPU6050_ADDR);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

bool readRegister(uint8_t reg, uint8_t &value) {
  Wire.beginTransmission(MPU6050_ADDR);
  Wire.write(reg);

  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(MPU6050_ADDR, (uint8_t)1) != 1) return false;

  value = Wire.read();
  return true;
}

// Restart the I2C peripheral (recovers a stuck bus).
void restartI2C() {
  Wire.end();
  delay(10);
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);   // Stable 100 kHz I2C bus
  Wire.setTimeOut(50);     // Avoid long I2C hangs on a bad read
}

// Print every I2C device that answers (debug aid).
void scanI2C() {
  Serial.println("I2C scan...");
  int found = 0;

  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      Serial.printf("  I2C device found at 0x%02X\n", addr);
      found++;
    }
  }

  if (found == 0) {
    Serial.println("  No I2C devices found. Check SDA(21)/SCL(22), VCC, GND and power.");
  }
}

// Wake and configure the MPU6050. Tries 0x68 then 0x69.
bool initializeMPU6050() {
  const uint8_t candidates[2] = {0x68, 0x69};
  bool found = false;

  for (uint8_t i = 0; i < 2; i++) {
    MPU6050_ADDR = candidates[i];

    Wire.beginTransmission(MPU6050_ADDR);
    if (Wire.endTransmission() == 0) {
      found = true;
      break;
    }
  }

  if (!found) {
    Serial.println("MPU6050 not found at 0x68 or 0x69.");
    scanI2C();
    return false;
  }

  uint8_t whoAmI = 0;
  if (readRegister(0x75, whoAmI)) {
    Serial.printf("MPU addr 0x%02X, WHO_AM_I = 0x%02X\n", MPU6050_ADDR, whoAmI);
    // 0x68 = genuine MPU6050. Clones/MPU6500 may report 0x70/0x71/0x72/0x98;
    // we only warn, since many clones still work fine.
    if (whoAmI != 0x68) {
      Serial.println("Note: unexpected WHO_AM_I (clone or different chip) - continuing.");
    }
  }

  // Device reset, then wake with PLL clock source.
  if (!writeRegister(0x6B, 0x80)) {
    Serial.println("MPU6050: reset write failed.");
    return false;
  }
  delay(100);

  if (!writeRegister(0x6B, 0x01)) {   // Sleep off, clock = gyro X PLL
    Serial.println("MPU6050: wake write failed.");
    return false;
  }
  delay(10);

  writeRegister(0x1C, 0x00);  // Accel range +/-2 g (16384 LSB/g)
  writeRegister(0x1A, 0x03);  // Digital low-pass filter ~44 Hz
  writeRegister(0x19, 0x07);  // Sample rate divider
  delay(50);

  // Verify the chip actually returns readings.
  int16_t x, y, z;
  if (!readAxisData(x, y, z)) {
    Serial.println("MPU6050: configured but test read failed.");
    return false;
  }

  Serial.printf("MPU6050 ready. Test read: X=%d Y=%d Z=%d\n", x, y, z);
  return true;
}

// Read accelerometer X/Y/Z. Convert MPU6050 raw counts (16384 LSB/g)
// to approximately 256 counts/g so the existing sensor-calibrated
// thresholds remain in a comparable scale as a starting point.
bool readAxisData(int16_t &x, int16_t &y, int16_t &z) {
  Wire.beginTransmission(MPU6050_ADDR);
  Wire.write(0x3B); // ACCEL_XOUT_H; six consecutive big-endian bytes

  if (Wire.endTransmission(false) != 0) return false;

  uint8_t received = Wire.requestFrom(MPU6050_ADDR, (uint8_t)6);
  if (received != 6 || Wire.available() < 6) {
    while (Wire.available()) Wire.read();
    return false;
  }

  int16_t rawX = (int16_t)(((uint16_t)Wire.read() << 8) | Wire.read());
  int16_t rawY = (int16_t)(((uint16_t)Wire.read() << 8) | Wire.read());
  int16_t rawZ = (int16_t)(((uint16_t)Wire.read() << 8) | Wire.read());

  x = (int16_t)lroundf((float)rawX / 64.0f);
  y = (int16_t)lroundf((float)rawY / 64.0f);
  z = (int16_t)lroundf((float)rawZ / 64.0f);

  return true;
}

// =====================================================
// ESP32 #2 TCP COMMUNICATION
// =====================================================

void sendLineToGateway(const String &line, bool logToSerial) {
  if (logToSerial) Serial.println(line);

  if (gatewayMutex == nullptr) return;

  if (xSemaphoreTake(gatewayMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    if (gatewayClient && gatewayClient.connected()) {
      gatewayClient.println(line);
    }

    xSemaphoreGive(gatewayMutex);
  }
}

void processGatewayLine(String line) {
  line.trim();

  // ESP32 #2 requested a cloud health check
  if (line == "HEALTH_CHECK") {
    portENTER_CRITICAL(&healthMux);
    cloudHealthCheckRequested = true;
    portEXIT_CRITICAL(&healthMux);
    return;
  }

  if (!line.startsWith("GPS,")) return;

  int validPos = line.indexOf("VALID=");
  int latPos = line.indexOf("LAT=");
  int lonPos = line.indexOf("LON=");

  if (validPos < 0 || latPos < 0 || lonPos < 0) return;

  int validEnd = line.indexOf(',', validPos);

  String validText = validEnd >= 0
    ? line.substring(validPos + 6, validEnd)
    : line.substring(validPos + 6);

  int latEnd = line.indexOf(',', latPos);
  String latText = latEnd >= 0
    ? line.substring(latPos + 4, latEnd)
    : line.substring(latPos + 4);

  int lonEnd = line.indexOf(',', lonPos);
  String lonText = lonEnd >= 0
    ? line.substring(lonPos + 4, lonEnd)
    : line.substring(lonPos + 4);

  portENTER_CRITICAL(&sensorDataMux);
  latestGpsValid = (validText == "1");
  latestLat = latText.toFloat();
  latestLon = lonText.toFloat();
  latestGpsAt = millis();
  portEXIT_CRITICAL(&sensorDataMux);
}

void acceptGateway() {
  if (gatewayMutex == nullptr) return;

  if (xSemaphoreTake(gatewayMutex, 0) != pdTRUE) return;

  if (!gatewayClient || !gatewayClient.connected()) {
    WiFiClient incoming = sensorServer.available();

    if (incoming) {
      gatewayClient.stop();
      gatewayClient = incoming;
      gatewayClient.setNoDelay(true);

      Serial.println("ESP32 #2 connected over TCP.");
      gatewayClient.println("STATUS,ESP32_1_READY");
    }
  }

  while (gatewayClient &&
         gatewayClient.connected() &&
         gatewayClient.available()) {
    char c = (char)gatewayClient.read();

    if (c == '\n') {
      String line = gatewayLine;
      gatewayLine = "";

      xSemaphoreGive(gatewayMutex);
      processGatewayLine(line);

      if (xSemaphoreTake(gatewayMutex, 0) != pdTRUE) {
        return;
      }
    } else if (c != '\r') {
      if (gatewayLine.length() < 220) {
        gatewayLine += c;
      } else {
        gatewayLine = "";
      }
    }
  }

  xSemaphoreGive(gatewayMutex);
}

// =====================================================
// SIM800L DIAGNOSTICS AND SMS
// =====================================================

bool gsmCommand(
  const String &command,
  const char* expected,
  unsigned long timeoutMs
) {
  while (GSMSerial.available()) {
    GSMSerial.read();
  }

  GSMSerial.println(command);

  unsigned long started = millis();
  String response;

  while (millis() - started < timeoutMs) {
    while (GSMSerial.available()) {
      response += (char)GSMSerial.read();

      if (response.indexOf(expected) >= 0) {
        Serial.println("GSM response: " + response);
        return true;
      }

      if (response.indexOf("ERROR") >= 0) {
        Serial.println("GSM modem error: " + response);
        return false;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(2));
  }

  Serial.println("GSM timeout for command: " + command);

  if (response.length()) {
    Serial.println("GSM received: " + response);
  }

  return false;
}

bool sendSMS(const String &message) {
  String phone = String(EMERGENCY_PHONE);
  phone.trim();

  if (phone.length() < 8 ||
      phone.indexOf("REPLACE_") >= 0) {
    Serial.println("SMS skipped: configure EMERGENCY_PHONE.");
    return false;
  }

  // Diagnose modem response before trying to send an SMS.
  if (!gsmCommand("AT", "OK", 2500)) {
    Serial.println("Check SIM800L power, ground and UART wiring.");
    return false;
  }

  gsmCommand("ATE0", "OK", 1500);

  if (!gsmCommand("AT+CPIN?", "OK", 2500)) {
    Serial.println("SIM readiness check failed.");
    return false;
  }

  if (!gsmCommand("AT+CREG?", "OK", 2500)) {
    Serial.println("Network registration query failed.");
    return false;
  }

  if (!gsmCommand("AT+CMGF=1", "OK", 2500)) {
    Serial.println("Could not enable SMS text mode.");
    return false;
  }

  while (GSMSerial.available()) GSMSerial.read();

  GSMSerial.print("AT+CMGS=\"");
  GSMSerial.print(phone);
  GSMSerial.println("\"");

  unsigned long started = millis();
  String response;
  bool promptReceived = false;

  while (millis() - started < 7000) {
    while (GSMSerial.available()) {
      char c = (char)GSMSerial.read();
      response += c;

      if (c == '>') {
        promptReceived = true;
        break;
      }

      if (response.indexOf("ERROR") >= 0) {
        Serial.println("SMS command rejected: " + response);
        return false;
      }
    }

    if (promptReceived) break;

    vTaskDelay(pdMS_TO_TICKS(2));
  }

  if (!promptReceived) {
    Serial.println("SMS failed: no message-entry prompt.");
    Serial.println(response);
    return false;
  }

  GSMSerial.print(message);
  GSMSerial.write(26); // Ctrl+Z submits the message.

  started = millis();
  response = "";

  while (millis() - started < 25000) {
    while (GSMSerial.available()) {
      response += (char)GSMSerial.read();

      if (response.indexOf("+CMGS:") >= 0) {
        Serial.println("SMS accepted by modem: " + response);
        return true;
      }

      if (response.indexOf("ERROR") >= 0) {
        Serial.println("SMS sending error: " + response);
        return false;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(5));
  }

  Serial.println("SMS result unknown: " + response);
  return false;
}

// =====================================================
// CLOUD EVENT UPLOAD
// =====================================================

bool uploadCollisionEvent(const CollisionEvent &event) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Cloud upload failed: hotspot not connected.");
    return false;
  }

  String key = String(API_KEY);

  if (key.length() < 8 ||
      key.indexOf("REPLACE_") >= 0) {
    Serial.println("Cloud upload skipped: configure API_KEY.");
    return false;
  }

  // Collision uploads have priority: wait for any other HTTPS job.
  HttpsLock lock(pdMS_TO_TICKS(30000));
  if (!lock.ok) {
    Serial.println("Cloud upload failed: HTTPS busy.");
    return false;
  }

  WiFiClientSecure secureClient;

  // Prototype only. For production, validate the server certificate.
  secureClient.setInsecure();

  HTTPClient https;
  // Render free tier can take 30-50 s to wake from sleep; -11 = read timeout.
  https.setConnectTimeout(10000);
  https.setTimeout(45000);

  if (!https.begin(secureClient, API_URL)) {
    Serial.println("Cloud HTTPS begin failed.");
    return false;
  }

  https.addHeader("Content-Type", "application/json");
  https.addHeader("X-API-Key", API_KEY);

  String body = "{\"event_type\":\"POSSIBLE_COLLISION\",\"latitude\":";

  body += event.gpsValid
    ? String(event.latitude, 6)
    : "null";

  body += ",\"longitude\":";

  body += event.gpsValid
    ? String(event.longitude, 6)
    : "null";

  body += ",\"x\":" + String(event.x);
  body += ",\"y\":" + String(event.y);
  body += ",\"z\":" + String(event.z);
  body += ",\"vibration\":" + String(event.vibration);
  body += ",\"delta\":" + String(event.delta);
  body += "}";

  int code = https.POST(body);
  String response = https.getString();

  https.end();

  Serial.printf("Cloud HTTP status: %d\n", code);

  if (response.length()) {
    Serial.println(response);
  }

  return code >= 200 && code < 300;
}

// =====================================================
// DASHBOARD DEVICE HEARTBEAT
// =====================================================

bool uploadDeviceHeartbeat(
  const String &deviceId,
  const String &components,
  const String &telemetry = ""
) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Heartbeat failed: no internet.");
    return false;
  }

  // Heartbeats are low priority: skip if another HTTPS job is running.
  HttpsLock lock(pdMS_TO_TICKS(2000));
  if (!lock.ok) {
    Serial.println("Heartbeat skipped: HTTPS busy.");
    return false;
  }

  WiFiClientSecure secureClient;
  secureClient.setInsecure();

  HTTPClient https;
  https.setConnectTimeout(4000);
  https.setTimeout(5000);

  const char* heartbeatURL =
    "https://iot-collision-detection.onrender.com/api/heartbeat";

  if (!https.begin(secureClient, heartbeatURL)) {
    Serial.println("Heartbeat HTTPS begin failed.");
    return false;
  }

  https.addHeader("Content-Type", "application/json");
  https.addHeader("X-API-Key", API_KEY);

  String body =
    "{\"device_id\":\"" + deviceId +
    "\",\"components\":" + components;

  if (telemetry.length() > 0) {
    body += ",\"telemetry\":" + telemetry;
  }

  body += "}";

  Serial.println("Heartbeat JSON being sent:");
  Serial.println(body);

  int code = https.POST(body);
  String response = https.getString();

  https.end();

  Serial.printf(
    "Heartbeat [%s] HTTP status: %d\n",
    deviceId.c_str(),
    code
  );

  if (response.length()) {
    Serial.println(response);
  }

  return code >= 200 && code < 300;
}


// Send heartbeat records for both ESP32 boards
void sendDashboardHeartbeats() {

  // ---------------- ESP32 #1 SENSOR NODE ----------------

  int16_t xSnapshot, ySnapshot, zSnapshot;
  int vibrationSnapshot, deltaSnapshot;
  bool sensorReadySnapshot;
  float latSnapshot, lonSnapshot;
  bool gpsValidSnapshot;
  unsigned long gpsAtSnapshot;

  portENTER_CRITICAL(&sensorDataMux);
  xSnapshot = latestX;
  ySnapshot = latestY;
  zSnapshot = latestZ;
  vibrationSnapshot = latestVibration;
  deltaSnapshot = latestDelta;
  sensorReadySnapshot = mpuReady;
  latSnapshot = latestLat;
  lonSnapshot = latestLon;
  gpsValidSnapshot = latestGpsValid;
  gpsAtSnapshot = latestGpsAt;
  portEXIT_CRITICAL(&sensorDataMux);

  bool gpsFresh = gpsValidSnapshot &&
    (millis() - gpsAtSnapshot < GPS_FRESH_MS);

  String sensorComponents =
    "{\"mpu6050\":\"" +
    String(sensorReadySnapshot ? "ok" : "error") +
    "\",\"sw420\":\"unknown\"}";

  String sensorTelemetry =
    "{\"x\":" + String(xSnapshot) +
    ",\"y\":" + String(ySnapshot) +
    ",\"z\":" + String(zSnapshot) +
    ",\"vibration\":" + String(vibrationSnapshot) +
    ",\"delta\":" + String(deltaSnapshot) +
    ",\"latitude\":" +
    (gpsFresh ? String(latSnapshot, 6) : "null") +
    ",\"longitude\":" +
    (gpsFresh ? String(lonSnapshot, 6) : "null") +
    "}";

  uploadDeviceHeartbeat(
    "sensor-node-1",
    sensorComponents,
    sensorTelemetry
  );


  // ---------------- ESP32 #2 GATEWAY NODE ----------------

  bool gatewayConnected = false;

  if (gatewayMutex != nullptr &&
      xSemaphoreTake(gatewayMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

    gatewayConnected =
      gatewayClient && gatewayClient.connected();

    xSemaphoreGive(gatewayMutex);
  }

  bool gpsValidForGateway;
  unsigned long gpsAtForGateway;
  portENTER_CRITICAL(&sensorDataMux);
  gpsValidForGateway = latestGpsValid;
  gpsAtForGateway = latestGpsAt;
  portEXIT_CRITICAL(&sensorDataMux);

  bool gatewayGpsFresh = gatewayConnected && gpsValidForGateway &&
    (millis() - gpsAtForGateway < GPS_FRESH_MS);

  String gatewayComponents =
    "{\"tcp_link\":\"" +
    String(gatewayConnected ? "connected" : "disconnected") +
    "\",\"gps_fix\":\"" +
    String(gatewayGpsFresh ? "valid" : "no_fix") +
    "\"}";

  uploadDeviceHeartbeat(
    "gateway-node-2",
    gatewayComponents
  );
}

void dashboardHeartbeatTask(void *parameter) {
  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      Serial.println("Sending dashboard device heartbeats...");
      sendDashboardHeartbeats();
    }

    vTaskDelay(
      pdMS_TO_TICKS(DASHBOARD_HEARTBEAT_INTERVAL_MS)
    );
  }
}

// =====================================================
// TELEGRAM ALERTS
// =====================================================

volatile unsigned long telegramSuccessCount = 0;
volatile unsigned long telegramFailureCount = 0;

String jsonEscape(const String &in) {
  String out;
  out.reserve(in.length() + 8);

  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];

    if (c == '"')       out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') { /* skip */ }
    else                out += c;
  }

  return out;
}

bool telegramPost(const char* method, const String &body) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Telegram failed: hotspot not connected.");
    return false;
  }

  String token = String(TELEGRAM_BOT_TOKEN);

  if (token.length() < 20 || token.indexOf("REPLACE_") >= 0) {
    Serial.println("Telegram skipped: configure TELEGRAM_BOT_TOKEN.");
    return false;
  }

  String chat = String(TELEGRAM_CHAT_ID);

  if (chat.length() < 3 || chat.indexOf("REPLACE_") >= 0) {
    Serial.println("Telegram skipped: configure TELEGRAM_CHAT_ID.");
    return false;
  }

  HttpsLock lock(pdMS_TO_TICKS(30000));
  if (!lock.ok) {
    Serial.println("Telegram failed: HTTPS busy.");
    return false;
  }

  WiFiClientSecure secureClient;
  secureClient.setInsecure();   // Prototype only.

  HTTPClient https;
  https.setConnectTimeout(10000);
  https.setTimeout(15000);

  String url = "https://api.telegram.org/bot" + token + "/" + method;

  if (!https.begin(secureClient, url)) {
    Serial.println("Telegram HTTPS begin failed.");
    return false;
  }

  https.addHeader("Content-Type", "application/json");

  int code = https.POST(body);
  String response = https.getString();

  https.end();

  Serial.printf("Telegram %s HTTP status: %d\n", method, code);

  if (code != 200) {
    Serial.println(response);   // Shows the reason, e.g. "chat not found"
  }

  return code == 200 && response.indexOf("\"ok\":true") >= 0;
}

bool sendTelegram(const String &text) {
  String body =
    "{\"chat_id\":\"" + String(TELEGRAM_CHAT_ID) +
    "\",\"text\":\"" + jsonEscape(text) + "\"}";

  return telegramPost("sendMessage", body);
}

bool sendTelegramLocation(float lat, float lon) {
  String body =
    "{\"chat_id\":\"" + String(TELEGRAM_CHAT_ID) +
    "\",\"latitude\":" + String(lat, 6) +
    ",\"longitude\":" + String(lon, 6) + "}";

  return telegramPost("sendLocation", body);
}

// =====================================================
// BACKGROUND COLLISION RESPONSE TASK
// =====================================================

// This task performs slow GSM and HTTPS operations away
// from the main motor-control loop.
void collisionWorker(void *parameter) {
  CollisionEvent event;

  for (;;) {
    if (xQueueReceive(
          collisionQueue,
          &event,
          portMAX_DELAY
        ) != pdTRUE) {
      continue;
    }

    String sms = "SafeRide ALERT: possible vehicle collision detected.";

    if (event.gpsValid) {
      sms += " Location: https://maps.google.com/?q=";
      sms += String(event.latitude, 6);
      sms += ",";
      sms += String(event.longitude, 6);
    } else {
      sms += " GPS location is currently unavailable.";
    }

    // Telegram first: it is fast and only needs the Wi-Fi hotspot.
    Serial.println("Sending Telegram alert...");

    String tgMsg = sms + "\nImpact delta: " + String(event.delta);

    if (sendTelegram(tgMsg)) {
      telegramSuccessCount++;
      sendLineToGateway("STATUS,TELEGRAM_SENT");

      if (event.gpsValid) {
        sendTelegramLocation(event.latitude, event.longitude);
      }
    } else {
      telegramFailureCount++;
      sendLineToGateway("STATUS,TELEGRAM_FAILED");
    }

    // Optional SMS backup (needs a working SIM800L).
    if (ENABLE_SMS) {
      Serial.println("Sending emergency SMS...");

      if (sendSMS(sms)) {
        smsSuccessCount++;
        sendLineToGateway("STATUS,SMS_SUBMITTED");
      } else {
        smsFailureCount++;
        sendLineToGateway("STATUS,SMS_FAILED_CHECK_MODEM");
      }
    }

    Serial.println("Uploading collision to cloud...");

    if (uploadCollisionEvent(event)) {
      cloudSuccessCount++;
      sendLineToGateway("STATUS,CLOUD_UPLOAD_OK");
    } else {
      cloudFailureCount++;
      sendLineToGateway("STATUS,CLOUD_UPLOAD_FAILED");
    }

    Serial.printf(
      "Totals: SMS success=%lu fail=%lu; Cloud success=%lu fail=%lu\n",
      (unsigned long)smsSuccessCount,
      (unsigned long)smsFailureCount,
      (unsigned long)cloudSuccessCount,
      (unsigned long)cloudFailureCount
    );
  }
}

// =====================================================
// COLLISION DETECTION
// =====================================================

void handleCollision(
  int16_t x,
  int16_t y,
  int16_t z,
  int vibration,
  int delta
) {
  String line =
    "EVENT,POSSIBLE_COLLISION,X=" + String(x) +
    ",Y=" + String(y) +
    ",Z=" + String(z) +
    ",VIB=" + String(vibration) +
    ",DELTA=" + String(delta);

  sendLineToGateway(line);

  CollisionEvent event;

  event.x = x;
  event.y = y;
  event.z = z;
  event.vibration = vibration;
  event.delta = delta;

  // Take a consistent GPS snapshot.
  bool gpsValidSnap;
  float latSnap, lonSnap;
  unsigned long gpsAtSnap;

  portENTER_CRITICAL(&sensorDataMux);
  gpsValidSnap = latestGpsValid;
  latSnap = latestLat;
  lonSnap = latestLon;
  gpsAtSnap = latestGpsAt;
  portEXIT_CRITICAL(&sensorDataMux);

  event.gpsValid = gpsValidSnap && (millis() - gpsAtSnap < GPS_FRESH_MS);
  event.latitude = latSnap;
  event.longitude = lonSnap;

  // Never wait for SMS/cloud operations here.
  if (xQueueSend(collisionQueue, &event, 0) != pdTRUE) {
    Serial.println("WARNING: Collision queue full; event not queued.");
    sendLineToGateway("STATUS,COLLISION_QUEUE_FULL");
  } else {
    Serial.println("Collision queued for background processing.");
  }
}

// =====================================================
// SETUP
// =====================================================

void setup() {
  Serial.begin(115200);
  delay(500);

  Serial.println();
  Serial.println("SafeRide ESP32 #1 booting...");

  pinMode(IN1, OUTPUT);
  pinMode(IN2, OUTPUT);
  pinMode(IN3, OUTPUT);
  pinMode(IN4, OUTPUT);

  stopMotors();

  pinMode(VIBRATION_PIN, INPUT);

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);       // Stable 100 kHz I2C bus
  Wire.setTimeOut(50);         // Avoid long I2C hangs on a bad read

  mpuReady = initializeMPU6050();
  lastMpuRetry = millis();
  if (!mpuReady) {
    Serial.println("WARNING: MPU6050 unavailable; automatic retry every 5 seconds.");
  }

  GSMSerial.begin(
    9600,
    SERIAL_8N1,
    GSM_RX_PIN,
    GSM_TX_PIN
  );

  Serial.println("SIM800L UART initialized.");

  gatewayMutex = xSemaphoreCreateMutex();
  httpsMutex = xSemaphoreCreateMutex();

  collisionQueue = xQueueCreate(
    5,
    sizeof(CollisionEvent)
  );

  if (gatewayMutex == nullptr ||
      httpsMutex == nullptr ||
      collisionQueue == nullptr) {
    Serial.println("FATAL: Failed to create RTOS resources.");
    stopMotors();

    while (true) {
      delay(1000);
    }
  }

  BaseType_t taskResult = xTaskCreate(
    collisionWorker,
    "CollisionWorker",
    12288,
    nullptr,
    1,
    nullptr
  );

  if (taskResult != pdPASS) {
    Serial.println("FATAL: Could not start collision worker.");
    stopMotors();

    while (true) {
      delay(1000);
    }
  }

  BaseType_t healthTaskResult = xTaskCreate(
    cloudHealthTask,
    "CloudHealth",
    12288,
    nullptr,
    1,
    nullptr
  );

  if (healthTaskResult != pdPASS) {
    Serial.println("WARNING: Cloud health task failed to start.");
  }

  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);

  bool apOk = WiFi.softAP(AP_SSID, AP_PASSWORD);

  Serial.println(
    apOk
      ? "CollisionNet AP started."
      : "ERROR: AP failed."
  );

  BaseType_t heartbeatTaskResult = xTaskCreate(
    dashboardHeartbeatTask,
    "DashboardHeartbeat",
    12288,
    nullptr,
    1,
    nullptr
  );

  if (heartbeatTaskResult != pdPASS) {
    Serial.println("WARNING: Dashboard heartbeat task failed.");
  }

  Serial.print("CollisionNet IP: ");
  Serial.println(WiFi.softAPIP());

  sensorServer.begin();
  sensorServer.setNoDelay(true);

  webServer.on("/", HTTP_GET, []() {
    webServer.send_P(200, "text/html", PAGE);
  });

  webServer.on("/cmd", HTTP_GET, handleCommand);

  webServer.on("/health", HTTP_GET, []() {
    String json = "{\"status\":\"ok\",\"mpu6050\":";
    json += mpuReady ? "true" : "false";
    json += ",\"internet\":";
    json += WiFi.status() == WL_CONNECTED ? "true" : "false";
    json += ",\"motion\":\"";
    json += currentMotion;
    json += "\"}";

    webServer.send(200, "application/json", json);
  });

  webServer.onNotFound([]() {
    webServer.send(404, "text/plain", "Not found");
  });

  webServer.begin();

  Serial.println("SafeRide ESP32 #1 ready.");
  Serial.println("Motors are STOPPED.");
  Serial.println("Join CollisionNet and open http://192.168.4.1");
  Serial.println("ESP32 #2 TCP port: 3333");

  if (String(HOTSPOT_SSID).length() > 0 &&
      String(HOTSPOT_SSID).indexOf("REPLACE_") < 0) {
    WiFi.begin(HOTSPOT_SSID, HOTSPOT_PASSWORD);
    lastHotspotAttempt = millis();
    Serial.println("Connecting to phone hotspot...");
  } else {
    Serial.println("Configure hotspot credentials for cloud uploads.");
  }
}

// =====================================================
// MAIN LOOP
// =====================================================

void loop() {
  // Keep local control requests serviced frequently.
  webServer.handleClient();

  acceptGateway();

  // Fallback stop if repeated movement commands disappear.
  if (currentMotion != 'S' &&
      millis() - lastMotionCommand > COMMAND_TIMEOUT_MS) {
    stopMotors();
    Serial.println("Safety timeout: motors stopped.");
  }

  // Reconnect to phone hotspot when disconnected.
  if (String(HOTSPOT_SSID).length() > 0 &&
      String(HOTSPOT_SSID).indexOf("REPLACE_") < 0 &&
      WiFi.status() != WL_CONNECTED &&
      millis() - lastHotspotAttempt > 15000) {
    lastHotspotAttempt = millis();
    WiFi.begin(HOTSPOT_SSID, HOTSPOT_PASSWORD);
  }

  // Retry MPU6050 initialization if it was absent or repeatedly stopped responding.
  if (!mpuReady && millis() - lastMpuRetry >= MPU_RETRY_INTERVAL_MS) {
    lastMpuRetry = millis();
    restartI2C();   // recover a possibly stuck I2C bus first
    mpuReady = initializeMPU6050();
    if (mpuReady) {
      havePrevious = false;
      consecutiveMpuErrors = 0;
      Serial.println("MPU6050 recovered; live readings resumed.");
    } else {
      Serial.println("MPU6050 still unavailable; will retry in 5 seconds.");
    }
  }

  // Periodic sensor sampling (20 samples/second).
  if (millis() - lastSample >= SAMPLE_INTERVAL_MS) {
    lastSample = millis();

    if (mpuReady) {
      int16_t x, y, z;

      if (readAxisData(x, y, z)) {
        consecutiveMpuErrors = 0;
        int vibration = digitalRead(VIBRATION_PIN);
        int delta = 0;

        if (havePrevious) {
          float dx = (float)x - prevX;
          float dy = (float)y - prevY;
          float dz = (float)z - prevZ;
          delta = (int)sqrtf(dx * dx + dy * dy + dz * dz);
        }

        prevX = x;
        prevY = y;
        prevZ = z;
        havePrevious = true;

        // Publish a consistent snapshot for the background heartbeat task.
        portENTER_CRITICAL(&sensorDataMux);
        latestX = x;
        latestY = y;
        latestZ = z;
        latestVibration = vibration;
        latestDelta = delta;
        portEXIT_CRITICAL(&sensorDataMux);

        String data =
          "DATA,X=" + String(x) +
          ",Y=" + String(y) +
          ",Z=" + String(z) +
          ",VIB=" + String(vibration) +
          ",DELTA=" + String(delta);

        // Local Serial Monitor: throttled (sampling itself stays at 50 ms).
        if (millis() - lastSerialPrint >= SERIAL_PRINT_INTERVAL_MS) {
          lastSerialPrint = millis();
          Serial.println(data);
        }

        // ESP32 #2 receives the same data once per second (no duplicate Serial line).
        if (millis() - lastTelemetryPrint >= 1000) {
          lastTelemetryPrint = millis();
          sendLineToGateway(data, false);
        }

        bool sharpChange = delta >= IMPACT_DELTA_THRESHOLD;
        bool vibrationWithChange =
          (vibration == HIGH && delta >= VIBRATION_DELTA_THRESHOLD);

        if ((sharpChange || vibrationWithChange) &&
            (lastEvent == 0 || millis() - lastEvent >= EVENT_COOLDOWN_MS)) {
          lastEvent = millis();
          handleCollision(x, y, z, vibration, delta);
        }
      } else {
        consecutiveMpuErrors++;
        if (millis() - lastMpuErrorPrint >= 1000) {
          lastMpuErrorPrint = millis();
          Serial.printf("MPU6050 I2C read failed (%u consecutive failures).\n", consecutiveMpuErrors);
        }

        havePrevious = false;
        if (consecutiveMpuErrors >= MPU_ERROR_REINIT_COUNT) {
          mpuReady = false;
          lastMpuRetry = millis();
          Serial.println("MPU6050 marked offline; will reinitialize in 5 seconds.");
        }
      }
    }
  }

  delay(1);
}