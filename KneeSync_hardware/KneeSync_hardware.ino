/*
  ╔══════════════════════════════════════════════════════════════════╗
  ║   KneeSync — Hardware Actuator Module (USB Serial)              ║
  ╠══════════════════════════════════════════════════════════════════╣
  ║  LED      → GPIO 4   (bend over-extension warning)             ║
  ║  Buzzer   → GPIO 5   (ML danger alert)                         ║
  ╠══════════════════════════════════════════════════════════════════╣
  ║  Listens for commands over USB serial from the bridge script.   ║
  ║  Temperature is faked on the PC side — no sensor needed.        ║
  ╚══════════════════════════════════════════════════════════════════╝

  PROTOCOL (PC → ESP32 over USB serial @ 115200):
  ────────────────────────────────────────────────
  L0  →  LED off           L1  →  LED on
  B0  →  buzzer off        B1  →  1 short buzz
  B3  →  3 rapid buzzes (danger)
*/

#define LED_PIN     4
#define BUZZER_PIN  5

// Rapid pulsing buzz for `durationMs` — creates strong vibration feel
void buzzLong(unsigned long durationMs) {
  unsigned long start = millis();
  while (millis() - start < durationMs) {
    digitalWrite(BUZZER_PIN, HIGH);
    delay(30);                           // short ON  → aggressive pulse
    digitalWrite(BUZZER_PIN, LOW);
    delay(15);                           // short OFF → barely any gap
  }
  digitalWrite(BUZZER_PIN, LOW);
}

void setup() {
  Serial.begin(115200);
  delay(300);

  pinMode(LED_PIN,    OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(LED_PIN,    LOW);
  digitalWrite(BUZZER_PIN, LOW);

  // Startup blink
  digitalWrite(LED_PIN, HIGH); delay(200);
  digitalWrite(LED_PIN, LOW);  delay(200);
  digitalWrite(LED_PIN, HIGH); delay(200);
  digitalWrite(LED_PIN, LOW);

  Serial.println("KNEESYNC_HW_READY");
}

void loop() {
  while (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd == "L1")      { digitalWrite(LED_PIN, HIGH); Serial.println("LED:ON");  }
    else if (cmd == "L0") { digitalWrite(LED_PIN, LOW);  Serial.println("LED:OFF"); }
    else if (cmd == "B1") { buzzLong(3000);               Serial.println("BUZZ:1");  }
    else if (cmd == "B3") { buzzLong(10000);              Serial.println("BUZZ:3");  }
    else if (cmd == "B0") {                              Serial.println("BUZZ:0");  }
  }
  delay(10);
}
