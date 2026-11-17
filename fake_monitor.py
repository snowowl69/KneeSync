"""
KneeSync Fake Serial Monitor
─────────────────────────────
Generates fake room-temperature readings every 3-4 s,
prints them to the terminal like a serial monitor,
posts them to the server, and controls the real ESP32
LED + buzzer over USB serial.

  LED  → ON when bend angle > 100° (over-extension)
  Buzz → triggered when ML severity ≥ 3 (danger)

Usage:
    python fake_monitor.py                # auto /dev/ttyUSB0
    python fake_monitor.py /dev/ttyUSB0   # explicit port
    python fake_monitor.py --no-serial    # no ESP32 attached
"""

import sys
import json
import time
import random
import requests

SERVER   = "http://localhost:5000"
BAUD     = 115200
ANGLE_THRESHOLD = 100.0   # LED on when angle exceeds this

# ── Parse args ───────────────────────────────────────────────────────────────
no_serial = "--no-serial" in sys.argv
port = None
if not no_serial:
    for a in sys.argv[1:]:
        if a != "--no-serial":
            port = a
            break
    if port is None:
        port = "/dev/ttyUSB0"

ser = None

def open_serial():
    global ser
    if no_serial:
        return
    import serial as pyserial
    try:
        ser = pyserial.Serial(port, BAUD, timeout=1)
        time.sleep(2)  # ESP32 resets on serial open
        ser.reset_input_buffer()
        print(f"[HW] Serial opened: {port}")
    except Exception as e:
        print(f"[HW] Could not open {port}: {e}")
        print("[HW] Running without hardware.")

def send_cmd(cmd):
    """Send a command to the ESP32."""
    if ser is None:
        return
    try:
        ser.write((cmd + "\n").encode())
        ser.flush()
    except Exception as e:
        print(f"  [HW] write error: {e}")


# ── State ────────────────────────────────────────────────────────────────────
led_on      = False
last_buzz   = 0      # severity that last triggered a buzz


def control_actuators(angle, severity):
    """Drive LED (angle threshold) and buzzer (ML danger) independently."""
    global led_on, last_buzz

    # LED: over-extension
    want_led = angle is not None and angle > ANGLE_THRESHOLD
    if want_led and not led_on:
        send_cmd("L1")
        led_on = True
    elif not want_led and led_on:
        send_cmd("L0")
        led_on = False

    # Buzzer: danger from ML
    if severity >= 3 and last_buzz != severity:
        send_cmd("B3")
        last_buzz = severity
    elif severity < 3:
        last_buzz = 0


def fake_temp():
    """Room temperature: 24.5–26.5 °C with small jitter."""
    return round(random.uniform(24.5, 26.5) + random.gauss(0, 0.3), 1)


def main():
    global last_buzz
    open_serial()

    print("╔══════════════════════════════════════════════════════╗")
    print("║  KneeSync — Fake Serial Monitor                     ║")
    print("║  Temp: ~25°C (room)   Interval: 3-4 s               ║")
    print("║  LED = angle > 100°   Buzzer = ML danger             ║")
    print("╚══════════════════════════════════════════════════════╝")
    print()

    while True:
        temp = fake_temp()
        now  = time.strftime("%H:%M:%S")

        # ── Post fake temp to server ─────────────────────────────────
        angle    = None
        severity = 0
        ml_label = "—"
        bpm      = "—"
        try:
            r = requests.post(f"{SERVER}/ingest_hw",
                              json={"temp": temp}, timeout=2)
            body = r.json()
            alert = body.get("ml_alert")
            if alert:
                severity = alert.get("severity", 0)
                ml_label = alert.get("label", "?")
        except Exception as e:
            ml_label = f"ERR: {e}"

        # ── Fetch full state for angle ───────────────────────────────
        try:
            state = requests.get(f"{SERVER}/latest", timeout=2).json()
            angle = state.get("angle")
            bpm   = state.get("bpm", "—")
        except Exception:
            pass

        # ── Print like a serial monitor ──────────────────────────────
        angle_str = f"{angle:6.1f}°" if angle is not None else "   —  "
        sev_bar   = "█" * severity + "░" * (3 - severity)
        led_flag  = "●" if (angle is not None and angle > ANGLE_THRESHOLD) else "○"
        print(f"[{now}]  Temp: {temp:5.1f}°C  |  Angle: {angle_str}  |  "
              f"BPM: {str(bpm):>3s}  |  ML: {ml_label:<22s} "
              f"[{sev_bar}]  LED:{led_flag}")

        # ── Actuators ────────────────────────────────────────────────
        control_actuators(angle, severity)

        # ── Check for demo-triggered actuator commands ───────────────
        try:
            act = requests.get(f"{SERVER}/actuator", timeout=1).json()
            demo_buzz = act.get("buzz", 0)
            if demo_buzz >= 3 and last_buzz != demo_buzz:
                send_cmd("B3")
                last_buzz = demo_buzz
        except Exception:
            pass

        # ── Wait 3-4 s ───────────────────────────────────────────────
        time.sleep(random.uniform(3.0, 4.0))


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        if ser:
            send_cmd("L0")  # turn off LED on exit
        print("\n[MONITOR] Stopped.")
