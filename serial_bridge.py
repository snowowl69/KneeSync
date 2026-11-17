"""
KneeSync Serial Bridge
──────────────────────
Reads temperature JSON from the ESP32 over USB serial,
POSTs it to the Flask server's /ingest_hw endpoint,
and sends the ML severity back to the ESP32 so it can
drive the LED + buzzer.

Usage:
    python serial_bridge.py              # auto-detect /dev/ttyUSB0
    python serial_bridge.py /dev/ttyUSB1 # specify port
"""

import sys
import json
import time
import serial
import requests

BAUD = 115200
SERVER = "http://localhost:5000/ingest_hw"
PORT = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyUSB0"


def main():
    print(f"[BRIDGE] Opening {PORT} @ {BAUD} baud...")
    ser = serial.Serial(PORT, BAUD, timeout=2)
    time.sleep(2)  # wait for ESP32 to reset after serial open

    print(f"[BRIDGE] Connected. Forwarding to {SERVER}")
    print("[BRIDGE] Press Ctrl+C to stop.\n")

    while True:
        raw = ser.readline()
        if not raw:
            continue

        line = raw.decode("utf-8", errors="ignore").strip()
        if not line:
            continue

        # Only process JSON lines that contain "temp"
        if not line.startswith("{"):
            print(f"[ESP32] {line}")
            continue

        try:
            data = json.loads(line)
        except json.JSONDecodeError:
            print(f"[ESP32] {line}")
            continue

        if "error" in data:
            print(f"[ESP32] error: {data['error']}")
            continue

        temp = data.get("temp")
        if temp is None:
            continue

        # Forward to server
        try:
            resp = requests.post(SERVER, json={"temp": temp}, timeout=2)
            body = resp.json()
            alert = body.get("ml_alert")
            if alert:
                sev = alert.get("severity", 0)
                label = alert.get("label", "?")
                conf = alert.get("confidence", 0)
                print(f"[BRIDGE] temp={temp:.1f}°C → {label} (sev {sev}, {conf}%)")

                # Send severity command back to ESP32
                cmd = f"S{sev}\n"
                ser.write(cmd.encode())
            else:
                print(f"[BRIDGE] temp={temp:.1f}°C → (no alert yet)")
        except requests.RequestException as e:
            print(f"[BRIDGE] POST failed: {e}")


if __name__ == "__main__":
    try:
        main()
    except serial.SerialException as e:
        print(f"[ERROR] Serial: {e}")
        sys.exit(1)
    except KeyboardInterrupt:
        print("\n[BRIDGE] Stopped.")
