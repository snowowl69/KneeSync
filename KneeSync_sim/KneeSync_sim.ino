/*
  ╔══════════════════════════════════════════════════════════════════╗
  ║   KneeSync — Smart Rehabilitation Knee Sleeve                   ║
  ║   WOKWI SIMULATION VERSION                                      ║
  ╠══════════════════════════════════════════════════════════════════╣
  ║  REPLACEMENTS FROM REAL HARDWARE:                               ║
  ║  • Flex Sensor   → Potentiometer on GPIO34                      ║
  ║  • MLX90614      → Simulated temperature (sine wave + exercise) ║
  ║  • MAX30102      → Simulated heart rate (~70 BPM with jitter)   ║
  ║  • BLE Notify    → Serial Monitor + CSV Serial Plotter output   ║
  ║  • Vibration Motor → Yellow LED indicator on GPIO5              ║
  ║  • LED_B pin 21→4  (21 was conflicting with I2C SDA)           ║
  ╚══════════════════════════════════════════════════════════════════╝

  HOW TO TEST IN WOKWI:
  ─────────────────────
  • Turn potentiometer LEFT  → knee extends  (angle → 0°)
  • Turn potentiometer RIGHT → knee flexes   (angle → 135°)
  • Target zone is 90° ± 5°  → Green LED + 1 buzz
  • Over-extended (>100°)    → Red LED + 2 buzzes
  • Still bending            → Blue LED

  SERIAL PLOTTER:
  ───────────────
  Open Serial Plotter to visualise angle, HR, and temperature live.
  Open Serial Monitor (115200) to see rep / set counts and state.
*/

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

// ── PIN DEFINITIONS ──────────────────────────────────────────────────────────
#define FLEX_PIN    34   // Potentiometer wiper → simulates flex sensor
#define MOTOR_PIN    5   // Yellow LED → simulates vibration motor
#define LED_R       18   // Red   channel of status RGB LED
#define LED_G       19   // Green channel of status RGB LED
#define LED_B        4   // Blue  channel (moved from 21 to free I2C SDA)

// ── DASHBOARD ENDPOINT ───────────────────────────────────────────────────────
// Replace hostname with your system hostname or LAN name.
const char* serverName = "http://172.17.212.236:5000/ingest";

// Replace with your WiFi credentials for the ESP32 / Wokwi network.
const char* WIFI_SSID = "Wokwi-GUEST";
const char* WIFI_PASSWORD = "";

// Keep serial output dashboard-safe: emit only CSV lines in loop.
const bool STRICT_DASHBOARD_SERIAL = true;
const bool FAST_SIM_CALIBRATION = true;

bool dashboardReady = false;
unsigned long lastReconnectAttempt = 0;
#define RECONNECT_INTERVAL 10000

// ── CALIBRATION ANCHORS ───────────────────────────────────────────────────────
// These are set during calibrate(). Defaults cover the full 12-bit ADC range.
int   STRAIGHT_VAL = 0;
int   BENT_VAL     = 4095;
float tempBaseline = 36.5;   // Patient resting temperature (°C)

// ── EXERCISE TARGETS ─────────────────────────────────────────────────────────
float TARGET_ANGLE     = 90.0;  // Prescribed flexion target (degrees)
float HOLD_TOLERANCE   =  5.0;  // ±° around target = "green zone"
float DANGER_THRESHOLD = 10.0;  // °  above target  = over-extension warning
int   REPS_PER_SET     = 10;    // Reps before a set is recorded

// ── SESSION COUNTERS ──────────────────────────────────────────────────────────
int   repCount  = 0;
int   setCount  = 0;
int   repsInSet = 0;
float maxAngle  = 0.0;

// ── REP STATE MACHINE ─────────────────────────────────────────────────────────
typedef enum { EXTENDED, FLEXING, FLEXED, EXTENDING } KneeState;
KneeState state = EXTENDED;

// ── ANGLE SMOOTHING ───────────────────────────────────────────────────────────
#define SMOOTH_SIZE 8
float smoothBuf[SMOOTH_SIZE] = {0};
int   smoothIdx = 0;

bool wasAtTarget     = false;
bool wasOverExtended = false;

// ── SIMULATED HEART RATE ──────────────────────────────────────────────────────
// A realistic beat interval is generated and jittered to mimic real HR data.
// ~70 BPM baseline with ±40 ms jitter and a rolling 4-sample average.
unsigned long lastSimBeat   = 0;
unsigned long beatInterval  = 857;   // ms ≈ 70 BPM
int           beatsPerMinute = 70;
int           beatAvg        = 70;

// ── SIMULATED TEMPERATURE ─────────────────────────────────────────────────────
// Rests near tempBaseline, oscillates gently (±0.3°C sine),
// then rises proportionally with repCount to mimic exercise-induced warming.
float currentTempC = 36.5;
float tempDelta    = 0.0;

unsigned long lastBioRead = 0;
#define BIO_INTERVAL 1000   // How often to print to Serial (ms)


// ─────────────────────────────────────────────────────────────────────────────
// HELPERS
// ─────────────────────────────────────────────────────────────────────────────

void setLED(int r, int g, int b) {
  analogWrite(LED_R, r);
  analogWrite(LED_G, g);
  analogWrite(LED_B, b);
}

// Pulses the motor LED the requested number of times.
void buzz(int times, int durationMs) {
  for (int i = 0; i < times; i++) {
    digitalWrite(MOTOR_PIN, HIGH);
    delay(durationMs);
    digitalWrite(MOTOR_PIN, LOW);
    if (i < times - 1) delay(100);
  }
}

// Set-complete celebration: cyan flash × 3
void celebrateLED() {
  for (int i = 0; i < 3; i++) {
    setLED(0, 255, 100); delay(150);
    setLED(0, 0, 0);     delay(100);
  }
}

// Red → Green → Blue startup blink to confirm all LED channels are alive
void startupBlink() {
  setLED(255, 0, 0); delay(200);
  setLED(0, 255, 0); delay(200);
  setLED(0, 0, 255); delay(200);
  setLED(0, 0, 0);   delay(100);
}

float mapFloat(float x, float in_min, float in_max, float out_min, float out_max) {
  if (in_max == in_min) return out_min;
  return (x - in_min) * (out_max - out_min) / (in_max - in_min) + out_min;
}

const char* stateStr() {
  switch (state) {
    case EXTENDED:  return "EXTENDED";
    case FLEXING:   return "FLEXING";
    case FLEXED:    return "FLEXED";
    case EXTENDING: return "EXTENDING";
    default:        return "UNKNOWN";
  }
}

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    dashboardReady = true;
    return;
  }

  Serial.printf("[NET] Connecting SSID '%s'\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("[NET] Connecting to WiFi");
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    Serial.print(".");
    delay(500);
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    dashboardReady = true;
    Serial.printf("[NET] WiFi connected. IP: %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("[NET] Dashboard endpoint: %s\n", serverName);
  } else {
    dashboardReady = false;
    Serial.println("[NET] WiFi connection failed; dashboard ingest disabled.");
  }
}

bool sendToDashboard(float angle, int reps, int sets, float tempC, int bpm, const char* stateName) {
  if (!dashboardReady || WiFi.status() != WL_CONNECTED) return false;

  String endpoint = String(serverName);
  bool isHttps = endpoint.startsWith("https://");

  String payload = String("{") +
                   "\"angle\":" + String(angle, 1) + "," +
                   "\"reps\":" + String(reps) + "," +
                   "\"sets\":" + String(sets) + "," +
                   "\"temp\":" + String(tempC, 1) + "," +
                   "\"bpm\":" + String(bpm) + "," +
                   "\"state\":\"" + String(stateName) + "\"" +
                   "}";

  auto postToEndpoint = [&](const String& url) -> int {
    HTTPClient http;
    if (url.startsWith("https://")) {
      WiFiClientSecure client;
      client.setInsecure();
      if (!http.begin(client, url)) return -1000;
    } else {
      if (!http.begin(url)) return -1001;
    }
    // Keep loop responsive even when ingest endpoint is unreachable.
    http.setTimeout(700);
    http.addHeader("Content-Type", "application/json");
    int code = http.POST(payload);
    http.end();
    return code;
  };

  int httpCode = postToEndpoint(endpoint);
  if (httpCode > 0) {
    Serial.printf("[NET] POST %s -> HTTP %d\n", endpoint.c_str(), httpCode);
    return true;
  }

  // If HTTPS fails, retry once via HTTP to match non-TLS local bridges.
  if (isHttps) {
    String httpEndpoint = endpoint;
    httpEndpoint.replace("https://", "http://");
    int retryCode = postToEndpoint(httpEndpoint);
    if (retryCode > 0) {
      Serial.printf("[NET] POST fallback %s -> HTTP %d\n", httpEndpoint.c_str(), retryCode);
      return true;
    }
    Serial.printf("[NET] POST failed on HTTPS and HTTP fallback (%d / %d)\n", httpCode, retryCode);
    return false;
  }

  Serial.printf("[NET] POST failed with code %d\n", httpCode);
  return false;
}

void ensureNetwork() {
  if (WiFi.status() == WL_CONNECTED) {
    dashboardReady = true;
    return;
  }

  dashboardReady = false;
  if (millis() - lastReconnectAttempt < RECONNECT_INTERVAL) return;

  lastReconnectAttempt = millis();
  Serial.println("[NET] WiFi disconnected; retrying...");
  connectWiFi();
}


// ─────────────────────────────────────────────────────────────────────────────
// 1. CALIBRATION (SIMULATION ADAPTED)
// ─────────────────────────────────────────────────────────────────────────────
// Real hardware: patient physically straightens then bends their knee.
// Simulation: turn the potentiometer to its minimum during the Blue phase,
//             then to its maximum during the Orange phase.
// The two ADC readings become the 0° and 135° anchors for the session.
// Temperature baseline is fixed at 36.5°C (no MLX90614 in simulation).
void calibrate() {
  if (FAST_SIM_CALIBRATION) {
    STRAIGHT_VAL = 0;
    BENT_VAL = 4095;
    tempBaseline = 36.5;
    if (!STRICT_DASHBOARD_SERIAL) {
      Serial.println("[CAL] Fast simulation calibration enabled.");
    }
    return;
  }

  Serial.println("==========================================================");
  Serial.println("[CAL] STEP 1 — Set pot to MINIMUM (straight leg) — Blue LED");
  Serial.println("[CAL] Sampling in 3 seconds...");
  setLED(0, 0, 255);
  delay(3000);

  long sum = 0;
  for (int i = 0; i < 100; i++) { sum += analogRead(FLEX_PIN); delay(5); }
  STRAIGHT_VAL = sum / 100;
  Serial.printf("[CAL]   → Straight ADC = %d\n", STRAIGHT_VAL);
  buzz(1, 150);

  Serial.println("[CAL] STEP 2 — Set pot to MAXIMUM (fully bent) — Orange LED");
  Serial.println("[CAL] Sampling in 3 seconds...");
  setLED(255, 100, 0);
  delay(3000);

  sum = 0;
  for (int i = 0; i < 100; i++) { sum += analogRead(FLEX_PIN); delay(5); }
  BENT_VAL = sum / 100;
  Serial.printf("[CAL]   → Bent ADC     = %d\n", BENT_VAL);
  buzz(2, 150);

  tempBaseline = 36.5;
  Serial.printf("[CAL]   → Temp baseline = %.1f°C (simulated)\n", tempBaseline);

  setLED(0, 255, 0); delay(500);
  setLED(0, 0, 0);
  Serial.println("[CAL] Calibration done! Starting rehab session...");
  Serial.println("==========================================================");
}


// ─────────────────────────────────────────────────────────────────────────────
// 2. SIMULATED SENSORS
// ─────────────────────────────────────────────────────────────────────────────
// Heart rate: generates timed beats with ±40 ms jitter, rolling 4-sample avg.
// Temperature: sinewave ±0.3°C around baseline, rises 0.05°C per rep to mimic
//              exercise-induced joint warming (capped at +2°C above baseline).
void updateSimulatedSensors() {
  unsigned long now = millis();

  // ── Heart Rate ─────────────────────────────────────────────────────────────
  if (now - lastSimBeat >= beatInterval) {
    lastSimBeat = now;
    long jitter  = random(-40, 40);
    beatInterval = (unsigned long)constrain(857L + jitter, 500L, 1200L);
    beatsPerMinute = (int)(60000UL / beatInterval);
    beatAvg = (beatAvg * 3 + beatsPerMinute) / 4;
  }

  // ── Temperature ────────────────────────────────────────────────────────────
  float phase         = (float)(now % 30000) / 30000.0f * TWO_PI;
  float exerciseDelta = min((float)repCount * 0.05f, 2.0f);
  currentTempC        = tempBaseline + 0.3f * sinf(phase) + exerciseDelta;
  tempDelta           = currentTempC - tempBaseline;
}


// ─────────────────────────────────────────────────────────────────────────────
// 3. FEEDBACK — RGB LED + MOTOR LED
// ─────────────────────────────────────────────────────────────────────────────
// Blue  = still bending toward target
// Green = inside ±5° of target (hold position) → 1 buzz
// Red   = flexed beyond target+10° (over-extension) → 2 buzzes
void giveFeedback(float angle) {
  if (angle > TARGET_ANGLE + DANGER_THRESHOLD) {
    setLED(255, 0, 0);
    if (!wasOverExtended) { buzz(2, 100); wasOverExtended = true; }
    wasAtTarget = false;

  } else if (fabsf(angle - TARGET_ANGLE) <= HOLD_TOLERANCE) {
    setLED(0, 255, 0);
    if (!wasAtTarget) { buzz(1, 250); wasAtTarget = true; }
    wasOverExtended = false;

  } else {
    setLED(0, 0, 255);
    wasAtTarget     = false;
    wasOverExtended = false;
  }
}


// ─────────────────────────────────────────────────────────────────────────────
// 4. REP COUNTING — 4-PHASE STATE MACHINE
// ─────────────────────────────────────────────────────────────────────────────
// EXTENDED  → starts moving (>20°)          → FLEXING
// FLEXING   → reaches target zone           → FLEXED
// FLEXED    → starts returning (<target-10°)→ EXTENDING
// EXTENDING → fully back (<15°)             → EXTENDED + rep logged
// Set completes every REPS_PER_SET reps: 3 buzzes + cyan celebrate
void countReps(float angle) {
  switch (state) {
    case EXTENDED:
      if (angle > 20.0f) state = FLEXING;
      break;

    case FLEXING:
      if (angle >= TARGET_ANGLE - HOLD_TOLERANCE) state = FLEXED;
      break;

    case FLEXED:
      if (angle < TARGET_ANGLE - 10.0f) state = EXTENDING;
      break;

    case EXTENDING:
      if (angle < 15.0f) {
        state = EXTENDED;
        repCount++;
        repsInSet++;
        Serial.printf("[REP] Rep %d completed! (set rep %d/%d)\n",
                      repCount, repsInSet, REPS_PER_SET);

        if (repsInSet >= REPS_PER_SET) {
          setCount++;
          repsInSet = 0;
          Serial.printf("[SET] *** SET %d COMPLETE! *** Great work!\n", setCount);
          buzz(3, 150);
          celebrateLED();
        }
      }
      break;
  }
}


// ─────────────────────────────────────────────────────────────────────────────
// SETUP
// ─────────────────────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(500);

  pinMode(MOTOR_PIN, OUTPUT);
  pinMode(LED_R,     OUTPUT);
  pinMode(LED_G,     OUTPUT);
  pinMode(LED_B,     OUTPUT);
  digitalWrite(MOTOR_PIN, LOW);

  Serial.println("╔══════════════════════════════════════════════╗");
  Serial.println("║  KneeSync Wokwi Simulation — ESP32           ║");
  Serial.println("║  Potentiometer  = Flex Sensor                ║");
  Serial.println("║  Serial Monitor = BLE Dashboard              ║");
  Serial.println("║  Yellow LED     = Vibration Motor            ║");
  Serial.println("╚══════════════════════════════════════════════╝");

  connectWiFi();
  startupBlink();
  calibrate();

  Serial.println("[INFO] Simulation ready. Rotate pot to flex/extend knee.");
  Serial.println("[INFO] Angle:  0°  = fully straight");
  Serial.println("[INFO] Angle: 90°  = target (green zone)");
  Serial.println("[INFO] Angle:>100° = over-extended (red, 2 buzzes)");
  Serial.println("--------------------------------------------------");

  // Serial Plotter header
  Serial.println("Angle(°):BPM:Temp(°C)");

  buzz(1, 300);
}


// ─────────────────────────────────────────────────────────────────────────────
// LOOP
// ─────────────────────────────────────────────────────────────────────────────
void loop() {
  ensureNetwork();

  // ── 5. ANGLE CALCULATION ─────────────────────────────────────────────────
  // Reads the potentiometer (0–4095 on ESP32 12-bit ADC), maps it to 0–135°
  // using the calibration anchors, then applies an 8-sample moving average.
  int   raw   = analogRead(FLEX_PIN);
  float angle = mapFloat((float)raw, (float)STRAIGHT_VAL, (float)BENT_VAL, 0.0f, 135.0f);
  angle = constrain(angle, 0.0f, 150.0f);

  smoothBuf[smoothIdx % SMOOTH_SIZE] = angle;
  smoothIdx++;
  float smoothed = 0.0f;
  for (int i = 0; i < SMOOTH_SIZE; i++) smoothed += smoothBuf[i];
  smoothed /= (float)SMOOTH_SIZE;

  if (smoothed > maxAngle) maxAngle = smoothed;

  // Core logic
  giveFeedback(smoothed);
  countReps(smoothed);
  updateSimulatedSensors();

  // ── 6. SERIAL OUTPUT (replaces BLE + swelling detection) ─────────────────
  if (millis() - lastBioRead >= BIO_INTERVAL) {
    lastBioRead = millis();

    // ── 7. TEMPERATURE DELTA — SWELLING DETECTION ────────────────────────
    // Delta above 1.5°C above resting baseline indicates inflammation.
    // Same threshold as real hardware. (Petrofsky et al. 2012)
    if (tempDelta > 1.5f) {
      if (!STRICT_DASHBOARD_SERIAL) {
        Serial.println("[WARN] Swelling alert: temperature elevated >1.5C above baseline.");
      }
      buzz(1, 80);
    }

    if (!STRICT_DASHBOARD_SERIAL) {
      Serial.printf(
        "Angle:%5.1f° | Reps:%2d | Sets:%d | Max:%.1f° | Temp:%.1f°C (Δ%+.1f) | HR:%d bpm | %s\n",
        smoothed, repCount, setCount, maxAngle,
        currentTempC, tempDelta, beatAvg, stateStr()
      );
    }

    // CSV line for dashboard WebSerial/BLE bridge.
    // Format: angle,reps,sets,temp,bpm,state
    Serial.printf("%.1f,%d,%d,%.1f,%d,%s\n",
                  smoothed, repCount, setCount, currentTempC, beatAvg, stateStr());

    sendToDashboard(smoothed, repCount, setCount, currentTempC, beatAvg, stateStr());
  }

  delay(10);
}
