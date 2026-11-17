/*
  KneeSync — Smart Rehabilitation Knee Sleeve
  Sensors: Flex Sensor (angle) + MLX90614 (temp) + MAX30102 (heart rate)
  Output:  RGB LED + Vibration Motor + BLE to browser dashboard
*/

#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <Wire.h>
#include <Adafruit_MLX90614.h>
#include "MAX30105.h"
#include "heartRate.h"

#define FLEX_PIN    34
#define MOTOR_PIN    5
#define LED_R       18
#define LED_G       19
#define LED_B       21

#define SERVICE_UUID        "12345678-1234-1234-1234-123456789abc"
#define CHARACTERISTIC_UUID "abcd1234-ab12-ab12-ab12-abcdef123456"

BLECharacteristic *pCharacteristic;
bool deviceConnected = false;

Adafruit_MLX90614 mlx = Adafruit_MLX90614();
MAX30105 particleSensor;

int   STRAIGHT_VAL = 1800;
int   BENT_VAL     = 3200;
float tempBaseline = 0.0;

float TARGET_ANGLE     = 90.0;
float HOLD_TOLERANCE   =  5.0;
float DANGER_THRESHOLD = 10.0;
int   REPS_PER_SET     = 10;

int   repCount  = 0;
int   setCount  = 0;
int   repsInSet = 0;
float maxAngle  = 0.0;

typedef enum { EXTENDED, FLEXING, FLEXED, EXTENDING } KneeState;
KneeState state = EXTENDED;

#define SMOOTH_SIZE 8
float smoothBuf[SMOOTH_SIZE] = {0};
int   smoothIdx = 0;

bool wasAtTarget     = false;
bool wasOverExtended = false;

const byte RATE_SIZE = 4;
byte  rates[RATE_SIZE];
byte  rateSpot       = 0;
long  lastBeat       = 0;
float beatsPerMinute = 0;
int   beatAvg        = 0;

unsigned long lastBioRead = 0;
#define BIO_INTERVAL 1000

float currentTempC = 0.0;
float tempDelta    = 0.0;


class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* s)    { deviceConnected = true; }
  void onDisconnect(BLEServer* s) {
    deviceConnected = false;
    BLEDevice::getAdvertising()->start();
  }
};

void setLED(int r, int g, int b) {
  analogWrite(LED_R, r);
  analogWrite(LED_G, g);
  analogWrite(LED_B, b);
}

void buzz(int times, int durationMs) {
  for (int i = 0; i < times; i++) {
    digitalWrite(MOTOR_PIN, HIGH);
    delay(durationMs);
    digitalWrite(MOTOR_PIN, LOW);
    if (i < times - 1) delay(100);
  }
}

void celebrateLED() {
  for (int i = 0; i < 3; i++) {
    setLED(0, 255, 100); delay(150);
    setLED(0, 0, 0);     delay(100);
  }
}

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
  switch(state) {
    case EXTENDED:  return "EXTENDED";
    case FLEXING:   return "FLEXING";
    case FLEXED:    return "FLEXED";
    case EXTENDING: return "EXTENDING";
    default:        return "UNKNOWN";
  }
}


// ── 1. CALIBRATION ──────────────────────────────────────────────────────────
// Patient holds leg straight (Blue LED), then bends to max (Orange LED).
// These two ADC readings become our 0° and 135° anchors for every session.
// Also records resting knee temperature as the baseline for swelling detection.
void calibrate() {
  setLED(0, 0, 255);
  delay(3000);
  long sum = 0;
  for (int i = 0; i < 100; i++) { sum += analogRead(FLEX_PIN); delay(5); }
  STRAIGHT_VAL = sum / 100;
  buzz(1, 150);

  setLED(255, 165, 0);
  delay(3000);
  sum = 0;
  for (int i = 0; i < 100; i++) { sum += analogRead(FLEX_PIN); delay(5); }
  BENT_VAL = sum / 100;
  buzz(2, 150);

  float tempSum = 0;
  for (int i = 0; i < 10; i++) { tempSum += mlx.readObjectTempC(); delay(100); }
  tempBaseline = tempSum / 10.0;

  setLED(0, 255, 0); delay(500);
  setLED(0, 0, 0);
}


void setupBLE() {
  BLEDevice::init("KneeSync");
  BLEServer *server = BLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());
  BLEService *service = server->createService(SERVICE_UUID);
  pCharacteristic = service->createCharacteristic(
    CHARACTERISTIC_UUID,
    BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_READ
  );
  pCharacteristic->addDescriptor(new BLE2902());
  service->start();
  BLEAdvertising *adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->setScanResponse(true);
  adv->start();
}


// ── 2. BLE TRANSMISSION ─────────────────────────────────────────────────────
// Packs all 6 metrics into one CSV string and sends to the browser dashboard.
// Format: "angle , reps , sets , maxAngle , tempC , bpm"
void sendBLE(float angle, float tempC, int bpm) {
  if (!deviceConnected) return;
  char payload[64];
  snprintf(payload, sizeof(payload), "%.1f,%d,%d,%.1f,%.1f,%d",
           angle, repCount, setCount, maxAngle, tempC, bpm);
  pCharacteristic->setValue(payload);
  pCharacteristic->notify();
}

// ── 3. FEEDBACK — LED + VIBRATION ───────────────────────────────────────────
// Blue  = still bending (below target)
// Green = at target zone ±5° → 1 buzz telling patient to hold
// Red   = over-extended beyond target+10° → 2 buzzes warning
void giveFeedback(float angle) {
  if (angle > TARGET_ANGLE + DANGER_THRESHOLD) {
    setLED(255, 0, 0);
    if (!wasOverExtended) { buzz(2, 100); wasOverExtended = true; }
    wasAtTarget = false;
  } else if (abs(angle - TARGET_ANGLE) <= HOLD_TOLERANCE) {
    setLED(0, 255, 0);
    if (!wasAtTarget) { buzz(1, 250); wasAtTarget = true; }
    wasOverExtended = false;
  } else {
    setLED(0, 0, 255);
    wasAtTarget = false;
    wasOverExtended = false;
  }
}


// ── 4. REP COUNTING — STATE MACHINE ─────────────────────────────────────────
// Tracks 4 phases of each rep: EXTENDED → FLEXING → FLEXED → EXTENDING
// Rep is only counted when the patient completes the full movement cycle.
// This prevents noise or partial movements from triggering a false count.
void countReps(float angle) {
  switch (state) {
    case EXTENDED:
      if (angle > 20.0) state = FLEXING;
      break;
    case FLEXING:
      if (angle >= TARGET_ANGLE - HOLD_TOLERANCE) state = FLEXED;
      break;
    case FLEXED:
      if (angle < TARGET_ANGLE - 10.0) state = EXTENDING;
      break;
    case EXTENDING:
      if (angle < 15.0) {
        state = EXTENDED;
        repCount++;
        repsInSet++;
        if (repsInSet >= REPS_PER_SET) {
          setCount++;
          repsInSet = 0;
          buzz(3, 150);
          celebrateLED();
        }
      }
      break;
  }
}


void setup() {
  Serial.begin(115200);
  Wire.begin(21, 22);
  pinMode(MOTOR_PIN, OUTPUT);
  pinMode(LED_R, OUTPUT);
  pinMode(LED_G, OUTPUT);
  pinMode(LED_B, OUTPUT);
  digitalWrite(MOTOR_PIN, LOW);
  startupBlink();
  if (!mlx.begin()) Serial.println("MLX90614 not found");
  if (!particleSensor.begin(Wire, I2C_SPEED_FAST)) {
    Serial.println("MAX30102 not found");
  } else {
    particleSensor.setup();
    particleSensor.setPulseAmplitudeRed(0x0A);
    particleSensor.setPulseAmplitudeGreen(0);
  }
  calibrate();
  setupBLE();
  buzz(1, 300);
}


void loop() {

  // ── 5. ANGLE CALCULATION ────────────────────────────────────────────────
  // Reads the flex sensor voltage, maps it to degrees using calibration anchors,
  // then smooths the result by averaging the last 8 readings to remove noise.
  // Formula: angle = (raw - STRAIGHT_VAL) × (135 / (BENT_VAL - STRAIGHT_VAL))
  int raw = analogRead(FLEX_PIN);
  float angle = mapFloat(raw, STRAIGHT_VAL, BENT_VAL, 0.0, 135.0);
  angle = constrain(angle, 0.0, 150.0);

  smoothBuf[smoothIdx % SMOOTH_SIZE] = angle;
  smoothIdx++;
  float smoothed = 0;
  for (int i = 0; i < SMOOTH_SIZE; i++) smoothed += smoothBuf[i];
  smoothed /= SMOOTH_SIZE;

  if (smoothed > maxAngle) maxAngle = smoothed;

  giveFeedback(smoothed);
  countReps(smoothed);


  long irValue = particleSensor.getIR();
  if (checkForBeat(irValue)) {
    long delta = millis() - lastBeat;
    lastBeat = millis();
    beatsPerMinute = 60000.0 / delta;
    if (beatsPerMinute < 255 && beatsPerMinute > 20) {
      rates[rateSpot++] = (byte)beatsPerMinute;
      rateSpot %= RATE_SIZE;
      beatAvg = 0;
      for (byte x = 0; x < RATE_SIZE; x++) beatAvg += rates[x];
      beatAvg /= RATE_SIZE;
    }
  }


  if (millis() - lastBioRead >= BIO_INTERVAL) {
    lastBioRead = millis();

    // ── 6. TEMPERATURE DELTA — SWELLING DETECTION ─────────────────────────
    // We don't use absolute temperature — every patient's baseline is different.
    // Instead we measure the rise above their own resting temp (captured at calibration).
    // A delta above 1.5°C indicates inflammation. Source: Petrofsky et al. 2012.
    currentTempC = mlx.readObjectTempC();
    tempDelta    = currentTempC - tempBaseline;
    if (tempDelta > 1.5) buzz(1, 80);

    Serial.printf("Angle:%5.1f° | Reps:%2d | Sets:%d | Temp:%.1f°C (delta:%+.1f) | HR:%d bpm | %s\n",
      smoothed, repCount, setCount, currentTempC, tempDelta, beatAvg, stateStr());
  }

  sendBLE(smoothed, currentTempC, beatAvg);

  delay(10);
}
