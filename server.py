"""
KneeSync Bridge Server
──────────────────────
Receives POST /ingest from the ESP32 Wokwi simulation and pushes
the data to the dashboard via Server-Sent Events (SSE).

Run:  python server.py
Then open http://localhost:5000 for the dashboard.
"""

import json
import queue
import threading
import time
import warnings
import numpy as np
from sklearn.ensemble import RandomForestClassifier
from sklearn.preprocessing import StandardScaler
from flask import Flask, request, Response, send_from_directory, jsonify

warnings.filterwarnings('ignore')

# ── ML CLASS DEFINITIONS ─────────────────────────────────────────────────────
ML_CLASSES = {
    0: {"code": "NORMAL",            "label": "All Clear",
        "color": "green",  "hex": "#00ff9d",  "severity": 0,
        "msg":    "Vitals within normal range. Continue rehabilitation.",
        "action": "Continue current exercise program."},
    1: {"code": "MILD_EXERTION",      "label": "Mild Exertion",
        "color": "blue",   "hex": "#00e5ff",  "severity": 1,
        "msg":    "Moderate cardiovascular activity — expected during active exercise.",
        "action": "Monitor closely. Acceptable during the exercise phase."},
    2: {"code": "OVER_EXERTION",       "label": "Over-Exertion",
        "color": "warn",   "hex": "#ff6b35",  "severity": 2,
        "msg":    "Heart rate exceeding safe rehabilitation threshold — normal joint temperature.",
        "action": "Reduce exercise intensity. Take a 2-minute rest break."},
    3: {"code": "INFLAMMATION",        "label": "Joint Inflammation",
        "color": "warn",   "hex": "#ff6b35",  "severity": 2,
        "msg":    "Elevated surface temperature without exertion — possible joint swelling.",
        "action": "Apply ice pack, elevate limb. Inform physiotherapist."},
    4: {"code": "COMBINED_STRESS",     "label": "Combined Stress",
        "color": "danger", "hex": "#ff2d55",  "severity": 3,
        "msg":    "Both heart rate and joint temperature critically elevated simultaneously.",
        "action": "STOP exercise immediately. Rest and hydrate. Seek medical attention if symptoms persist."},
    5: {"code": "CIRCULATION_ALERT",   "label": "Circulation Alert",
        "color": "danger", "hex": "#ff2d55",  "severity": 3,
        "msg":    "Abnormally low heart rate and surface temperature — possible circulatory issue.",
        "action": "Check patient responsiveness. Warm the limb. Contact medical staff."},
}

def _build_features(bpm, temp):
    """Derive 6 features from raw bpm + temp that help the model separate classes."""
    temp_delta  = temp - 36.5
    hr_excess   = max(0.0, bpm  - 85.0)   # how far above normal HR
    hr_deficit  = max(0.0, 60.0 - bpm)    # how far below normal HR
    temp_excess = max(0.0, temp - 37.2)   # how far above warm threshold
    return [bpm, temp, temp_delta, hr_excess, hr_deficit, temp_excess]

def _generate_training_data():
    rng = np.random.default_rng(42)
    n = 600
    X, y = [], []
    def add(bpm_r, temp_r, cls):
        b = rng.uniform(*bpm_r,  n)
        t = rng.uniform(*temp_r, n)
        X.extend([_build_features(b[i], t[i]) for i in range(n)])
        y.extend([cls] * n)

    add((55,  85),  (35.8, 37.1), 0)   # NORMAL
    add((85,  115), (36.2, 37.3), 1)   # MILD_EXERTION
    add((115, 175), (35.5, 37.4), 2)   # OVER_EXERTION  (high HR, normal temp)
    add((55,  100), (37.3, 39.5), 3)   # INFLAMMATION   (normal HR, hot joint)
    add((110, 175), (37.3, 39.5), 4)   # COMBINED_STRESS
    add((30,  55),  (33.0, 36.3), 5)   # CIRCULATION_ALERT
    return np.array(X), np.array(y)

def _train_model():
    X, y = _generate_training_data()
    scaler = StandardScaler()
    X_s = scaler.fit_transform(X)
    clf = RandomForestClassifier(n_estimators=200, max_depth=8,
                                 random_state=42, n_jobs=-1)
    clf.fit(X_s, y)
    print(f"[ML] Model trained on {len(y)} samples across {len(ML_CLASSES)} classes.")
    return clf, scaler

print("[ML] Training classification model...")
_clf, _scaler = _train_model()

def classify(bpm, temp):
    """Return ml_alert dict for given bpm + temp values."""
    feat = np.array([_build_features(float(bpm), float(temp))])
    feat_s = _scaler.transform(feat)
    pred   = int(_clf.predict(feat_s)[0])
    proba  = _clf.predict_proba(feat_s)[0]
    info   = ML_CLASSES[pred]
    return {
        "class_id":  pred,
        "code":      info["code"],
        "label":     info["label"],
        "color":     info["color"],
        "hex":       info["hex"],
        "severity":  info["severity"],
        "msg":       info["msg"],
        "action":    info["action"],
        "confidence": int(round(proba[pred] * 100)),
    }

app = Flask(__name__, static_folder=".")

# Thread-safe store for latest data + SSE broadcast
latest_data = {}
data_lock = threading.Lock()
sse_clients = []
sse_lock = threading.Lock()


def broadcast(data_str):
    """Push a data string to every connected SSE client."""
    dead = []
    with sse_lock:
        for q in sse_clients:
            try:
                q.put_nowait(data_str)
            except queue.Full:
                dead.append(q)
        for q in dead:
            sse_clients.remove(q)


# ── Serve dashboard ──────────────────────────────────────────────────────────
@app.route("/")
def index():
    return send_from_directory(".", "iot.html")


# ── Ingest endpoint (ESP32 / Wokwi POSTs here) ───────────────────────────────
@app.route("/ingest", methods=["POST"])
def ingest():
    try:
        payload = request.get_json(force=True)
    except Exception:
        return jsonify({"error": "bad json"}), 400

    with data_lock:
        latest_data.update(payload)
        latest_data["ts"] = time.time()
        # Run ML classification whenever we have both bpm and temp
        bpm  = latest_data.get("bpm")
        temp = latest_data.get("temp")
        if bpm is not None and temp is not None:
            try:
                alert = classify(bpm, temp)
                latest_data["ml_alert"] = alert
                payload["ml_alert"] = alert          # include in this broadcast
            except Exception as e:
                print(f"[ML] classify error: {e}")

    broadcast(json.dumps(payload))
    return jsonify({"ok": True}), 200


# ── Hardware ingest (real ESP32 sends only temperature) ──────────────────────
@app.route("/ingest_hw", methods=["POST"])
def ingest_hw():
    try:
        payload = request.get_json(force=True)
    except Exception:
        return jsonify({"error": "bad json"}), 400

    temp = payload.get("temp")
    if temp is None:
        return jsonify({"error": "missing temp"}), 400

    with data_lock:
        latest_data["temp"] = float(temp)
        latest_data["ts"] = time.time()
        bpm = latest_data.get("bpm")
        alert = None
        if bpm is not None:
            try:
                alert = classify(bpm, float(temp))
                latest_data["ml_alert"] = alert
            except Exception as e:
                print(f"[ML] classify error: {e}")
        # Broadcast the merged state so dashboard sees updated temp
        broadcast(json.dumps(latest_data))

    return jsonify({"ok": True, "ml_alert": alert}), 200


# ── Latest data (polling fallback) ───────────────────────────────────────────
@app.route("/latest")
def latest():
    with data_lock:
        return jsonify(latest_data)


# ── SSE stream ───────────────────────────────────────────────────────────────
@app.route("/stream")
def stream():
    q = queue.Queue(maxsize=64)
    with sse_lock:
        sse_clients.append(q)

    def generate():
        try:
            while True:
                try:
                    data = q.get(timeout=30)
                    yield f"data: {data}\n\n"
                except queue.Empty:
                    yield ": keepalive\n\n"
        except GeneratorExit:
            with sse_lock:
                if q in sse_clients:
                    sse_clients.remove(q)

    return Response(
        generate(),
        mimetype="text/event-stream",
        headers={
            "Cache-Control": "no-cache",
            "X-Accel-Buffering": "no",
            "Access-Control-Allow-Origin": "*",
        },
    )


# ── Demo classify + actuator trigger ──────────────────────────────────────────
# Dashboard demo page sends custom temp + bpm, server runs ML, updates state,
# and stores actuator command for the fake_monitor to pick up.
actuator_state = {"led": False, "buzz": 0}
actuator_lock = threading.Lock()

@app.route("/demo", methods=["POST"])
def demo():
    try:
        payload = request.get_json(force=True)
    except Exception:
        return jsonify({"error": "bad json"}), 400

    temp = payload.get("temp")
    bpm  = payload.get("bpm")
    if temp is None or bpm is None:
        return jsonify({"error": "need temp and bpm"}), 400

    alert = classify(float(bpm), float(temp))

    with data_lock:
        latest_data["temp"] = float(temp)
        latest_data["bpm"]  = float(bpm)
        latest_data["ml_alert"] = alert
        latest_data["ts"] = time.time()
        broadcast(json.dumps(latest_data))

    # Store actuator intent so fake_monitor triggers hardware
    with actuator_lock:
        actuator_state["buzz"] = alert["severity"]

    return jsonify({"ok": True, "ml_alert": alert}), 200


@app.route("/actuator")
def get_actuator():
    with actuator_lock:
        snap = dict(actuator_state)
        actuator_state["buzz"] = 0      # consumed
        return jsonify(snap)


# ── CORS preflight for /ingest ───────────────────────────────────────────────
@app.after_request
def add_cors(response):
    response.headers["Access-Control-Allow-Origin"] = "*"
    response.headers["Access-Control-Allow-Headers"] = "Content-Type"
    response.headers["Access-Control-Allow-Methods"] = "GET, POST, OPTIONS"
    return response


if __name__ == "__main__":
    print("╔═══════════════════════════════════════════════════════╗")
    print("║  KneeSync Bridge Server                              ║")
    print("║  Dashboard : http://localhost:5000                    ║")
    print("║  Ingest    : POST http://0.0.0.0:5000/ingest         ║")
    print("║  SSE Stream: GET  http://localhost:5000/stream        ║")
    print("╚═══════════════════════════════════════════════════════╝")
    app.run(host="0.0.0.0", port=5000, threaded=True)
