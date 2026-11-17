"""
KneeSync Data Simulator
────────────────────────
Mimics the ESP32 Wokwi simulation by posting realistic sensor data
to the bridge server at http://localhost:5000/ingest every second.

Behaviour matches KneeSync_sim.ino exactly:
  • Angle: sweeps 0→135→0 to simulate knee flexion reps
  • Heart rate: ~70 BPM baseline with ±40 ms jitter
  • Temperature: sine wave around 36.5°C + exercise warming
  • Rep/set counting with 4-phase state machine
"""

import json
import math
import random
import time
import urllib.request

ENDPOINT = "http://localhost:5000/ingest"
TARGET_ANGLE = 90.0
HOLD_TOLERANCE = 5.0
REPS_PER_SET = 10

# State machine
EXTENDED, FLEXING, FLEXED, EXTENDING = range(4)
STATE_NAMES = ["EXTENDED", "FLEXING", "FLEXED", "EXTENDING"]

state = EXTENDED
rep_count = 0
set_count = 0
reps_in_set = 0
temp_baseline = 36.5
t = 0.0


def sim_angle(t):
    """Sweep 0→~110→0 with slight noise like real flex sensor."""
    raw = 55 + 55 * math.sin(t) + 8 * math.sin(t * 3)
    return max(0.0, min(135.0, raw + random.uniform(-1, 1)))


def sim_temp(t, reps):
    phase = (t % 30.0) / 30.0 * 2 * math.pi
    exercise_delta = min(reps * 0.05, 2.0)
    return temp_baseline + 0.3 * math.sin(phase) + exercise_delta


def sim_hr():
    jitter = random.randint(-40, 40)
    interval = max(500, min(1200, 857 + jitter))
    return int(60000 / interval)


def count_reps(angle):
    global state, rep_count, set_count, reps_in_set
    if state == EXTENDED and angle > 20:
        state = FLEXING
    elif state == FLEXING and angle >= TARGET_ANGLE - HOLD_TOLERANCE:
        state = FLEXED
    elif state == FLEXED and angle < TARGET_ANGLE - 10:
        state = EXTENDING
    elif state == EXTENDING and angle < 15:
        state = EXTENDED
        rep_count += 1
        reps_in_set += 1
        if reps_in_set >= REPS_PER_SET:
            set_count += 1
            reps_in_set = 0
            print(f"  *** SET {set_count} COMPLETE! ***")


def send(payload):
    data = json.dumps(payload).encode()
    req = urllib.request.Request(
        ENDPOINT,
        data=data,
        headers={"Content-Type": "application/json"},
    )
    try:
        with urllib.request.urlopen(req, timeout=2) as resp:
            return resp.status
    except Exception as e:
        print(f"  POST failed: {e}")
        return None


def main():
    global t
    print("╔═══════════════════════════════════════════════════════╗")
    print("║  KneeSync Python Simulator                           ║")
    print("║  Posting to http://localhost:5000/ingest every 1s     ║")
    print("║  Ctrl+C to stop                                      ║")
    print("╚═══════════════════════════════════════════════════════╝")

    while True:
        t += 0.12  # ~same rate as ESP32 loop
        angle = sim_angle(t)
        count_reps(angle)
        temp = sim_temp(t, rep_count)
        hr = sim_hr()

        payload = {
            "angle": round(angle, 1),
            "reps": rep_count,
            "sets": set_count,
            "temp": round(temp, 1),
            "bpm": hr,
            "state": STATE_NAMES[state],
        }

        code = send(payload)
        print(
            f"Angle:{angle:5.1f}° | Reps:{rep_count:2d} | Sets:{set_count} "
            f"| Temp:{temp:.1f}°C | HR:{hr} bpm | {STATE_NAMES[state]}"
            f"  → HTTP {code}"
        )
        time.sleep(1)


if __name__ == "__main__":
    main()
