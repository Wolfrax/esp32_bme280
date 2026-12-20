from flask import Blueprint, render_template, request, jsonify, send_from_directory, abort
from collections import deque
from datetime import datetime, timedelta, timezone
import json
import os
import re
import threading
import struct
import paho.mqtt.publish as mqtt_pub


DATA_DIR = "data"

FIRMWARE_DIR = os.path.abspath(os.environ.get("FIRMWARE_DIR", "firmware"))

MQTT_HOST = os.environ.get("MQTT_HOST", "localhost")
MQTT_PORT = int(os.environ.get("MQTT_PORT", "1883"))

# HA marks a node's entities unavailable when no state arrives for this long
# (3 missed 10-minute samples), so a dead battery shows up instead of a frozen value.
MQTT_EXPIRE_AFTER_S = int(os.environ.get("MQTT_EXPIRE_AFTER_S", "1800"))


# Optional per-sample numeric fields, stored in the 7-day window when present.
# batt_*: from the sample; the rest are copied from the payload's "diag" object.
OPTIONAL_SAMPLE_FIELDS = ("batt_v", "batt_pct", "batt_v_idle", "batt_crate")
OPTIONAL_DIAG_FIELDS = ("rssi", "wifi_ms", "wifi_disconnects", "prev_awake_ms", "prev_http_ms")
OPTIONAL_FIELDS = OPTIONAL_SAMPLE_FIELDS + OPTIONAL_DIAG_FIELDS


def _diag_sensors(sample, diag):
    """Diagnostic HA sensors (definition, value) for whatever the node reported."""
    out = []

    def add(key, value, name, unit=None, device_class=None, icon=None, numeric=True, ndigits=None):
        if value is None:
            return
        s = {"metric": key, "name": name, "key": key, "entity_category": "diagnostic"}
        if numeric:
            s["state_class"] = "measurement"
            value = round(float(value), ndigits) if ndigits is not None else int(value)
        if unit:
            s["unit"] = unit
        if device_class:
            s["device_class"] = device_class
        if icon:
            s["icon"] = icon
        out.append((s, value))

    sag = None
    if sample.get("batt_v_idle") is not None and sample.get("batt_v") is not None:
        sag = (float(sample["batt_v_idle"]) - float(sample["batt_v"])) * 1000.0

    add("battery_rate", sample.get("batt_crate"), "Battery Rate", unit="%/h", icon="mdi:battery-arrow-down", ndigits=2)
    add("battery_voltage_idle", sample.get("batt_v_idle"), "Battery Voltage Idle", unit="V", device_class="voltage", ndigits=3)
    add("battery_sag", sag, "Battery Sag", unit="mV", icon="mdi:battery-alert-variant-outline", ndigits=0)
    add("wifi_rssi", diag.get("rssi"), "WiFi RSSI", unit="dBm", device_class="signal_strength")
    add("wifi_channel", diag.get("channel"), "WiFi Channel", icon="mdi:wifi")
    add("wifi_connect_time", diag.get("wifi_ms"), "WiFi Connect Time", unit="ms", device_class="duration")
    add("wifi_disconnects", diag.get("wifi_disconnects"), "WiFi Retries", icon="mdi:wifi-alert")
    add("wifi_fail_count", diag.get("wifi_fail_count"), "WiFi Failed Wakes", icon="mdi:wifi-off")
    add("awake_time", diag.get("prev_awake_ms"), "Awake Time", unit="ms", device_class="duration")
    add("http_time", diag.get("prev_http_ms"), "HTTP Post Time", unit="ms", device_class="duration")
    add("reset_reason", diag.get("reset_reason"), "Reset Reason", icon="mdi:restart", numeric=False)
    add("fw_version", diag.get("fw_version"), "Firmware Version", icon="mdi:chip", numeric=False)
    add("fw_partition", diag.get("fw_part"), "Firmware Partition", icon="mdi:memory", numeric=False)
    add("wifi_bssid", diag.get("bssid"), "WiFi BSSID", icon="mdi:access-point", numeric=False)
    return out


def _mqtt_publish(node_id, node, temp, humidity, pressure, batt_v=None, batt_pct=None,
                  sample=None, diag=None):
    node_name = node.get("name", node_id)
    location = node.get("location", "")
    device_name = f"{node_name} {location}".strip()

    state_topic = f"homeassistant/sensor/{node_id}/state"
    device_info = {
        "identifiers": [node_id],
        "name": device_name,
        "model": "ESP32 + BME280",
        "manufacturer": "DIY",
    }

    sensors = [
        {"metric": "temperature", "name": "Temperature", "device_class": "temperature",           "unit": "°C",  "key": "temperature", "state_class": "measurement"},
        {"metric": "humidity",    "name": "Humidity",    "device_class": "humidity",              "unit": "%",   "key": "humidity",    "state_class": "measurement"},
        {"metric": "pressure",    "name": "Pressure",    "device_class": "atmospheric_pressure",  "unit": "hPa", "key": "pressure",    "state_class": "measurement"},
    ]

    state = {
        "temperature": round(temp, 2),
        "humidity": round(humidity, 2),
        "pressure": round(pressure, 2),
    }

    if batt_pct is not None:
        sensors.append({"metric": "battery",         "name": "Battery",         "device_class": "battery",  "unit": "%", "key": "battery", "state_class": "measurement"})
        state["battery"] = round(batt_pct, 2)

    if batt_v is not None:
        sensors.append({"metric": "battery_voltage", "name": "Battery Voltage", "device_class": "voltage",  "unit": "V", "key": "battery_voltage", "state_class": "measurement"})
        state["battery_voltage"] = round(batt_v, 3)

    boot_count = node.get("boot_count")
    if boot_count is not None:
        sensors.append({
            "metric": "boot_count", "name": "Boot Count", "key": "boot_count",
            "state_class": "total_increasing", "icon": "mdi:counter",
            "entity_category": "diagnostic",
        })
        state["boot_count"] = int(boot_count)

    for s, value in _diag_sensors(sample or {}, diag or {}):
        sensors.append(s)
        state[s["key"]] = value

    messages = []
    for s in sensors:
        config = {
            "name": s["name"],
            "state_topic": state_topic,
            "value_template": f"{{{{ value_json.{s['key']} }}}}",
            "unique_id": f"{node_id}_{s['metric']}",
            "device": device_info,
        }
        if MQTT_EXPIRE_AFTER_S > 0:
            config["expire_after"] = MQTT_EXPIRE_AFTER_S
        if s.get("device_class"):
            config["device_class"] = s["device_class"]
        if s.get("unit"):
            config["unit_of_measurement"] = s["unit"]
        if s.get("state_class"):
            config["state_class"] = s["state_class"]
        if s.get("icon"):
            config["icon"] = s["icon"]
        if s.get("entity_category"):
            config["entity_category"] = s["entity_category"]
        messages.append({
            "topic": f"homeassistant/sensor/{node_id}_{s['metric']}/config",
            "payload": json.dumps(config),
            "retain": True,
            "qos": 1,
        })

    messages.append({
        "topic": state_topic,
        "payload": json.dumps(state),
        "retain": True,
        "qos": 1,
    })

    mqtt_pub.multiple(messages, hostname=MQTT_HOST, port=MQTT_PORT)


# ---------------- OTA ----------------
# Images live in FIRMWARE_DIR/<node_id>.bin (one per node: LOCATION_STR is compiled in).
# The node reports a prefix of its app ELF sha256 (9+ hex chars); the same value is read
# from the image's esp_app_desc_t, so publishing a new .bin is all it takes to roll out.
_APP_DESC_OFFSET = 0x20          # image header (0x18) + first segment header (0x8)
_APP_DESC_MAGIC = 0xABCD5432
_fw_cache = {}


def firmware_info(node_id):
    """(sha16, version) of the published image for node_id, or None."""
    path = os.path.join(FIRMWARE_DIR, f"{node_id}.bin")
    try:
        st = os.stat(path)
    except OSError:
        return None
    key = (st.st_mtime_ns, st.st_size)
    cached = _fw_cache.get(node_id)
    if cached and cached[0] == key:
        return cached[1]
    with open(path, "rb") as f:
        head = f.read(_APP_DESC_OFFSET + 0xB0)
    desc = head[_APP_DESC_OFFSET:]
    if len(desc) < 0xB0 or struct.unpack_from("<I", desc, 0)[0] != _APP_DESC_MAGIC:
        print(f"Firmware {path}: no app descriptor, ignored")
        info = None
    else:
        version = desc[16:48].split(b"\0")[0].decode(errors="replace")
        info = (desc[0x90:0xB0].hex()[:16], version)
    _fw_cache[node_id] = (key, info)
    return info


def ota_offer(node_id, diag):
    running = (diag.get("fw_sha") or "").lower()
    if len(running) < 8:
        return None             # firmware without OTA support
    info = firmware_info(node_id)
    # The node reports only CONFIG_APP_RETRIEVE_LEN_ELF_SHA hex chars (default 9), so
    # compare on the shorter of the two.
    n = min(len(running), len(info[0])) if info else 0
    if info is None or info[0][:n] == running[:n]:
        return None
    print(f"OTA offer to {node_id}: {running} -> {info[0]} ({info[1]})")
    return {"path": f"/firmware/{node_id}.bin", "sha": info[0], "version": info[1]}


def safe_id(value):
    return re.sub(r"[^A-Za-z0-9_-]", "_", str(value))


def make_node_id(node):
    name = safe_id(node.get("name", "unknown"))
    location = safe_id(node.get("location", "unknown"))
    return f"{name}_{location}"

def parse_timestamp(timestamp):
    if timestamp is None:
        return datetime.now(timezone.utc)

    if isinstance(timestamp, datetime):
        dt = timestamp
    elif isinstance(timestamp, str):
        dt = datetime.fromisoformat(timestamp.replace("Z", "+00:00"))
    else:
        raise ValueError(f"Unsupported timestamp: {timestamp!r}")

    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=timezone.utc)
    else:
        dt = dt.astimezone(timezone.utc)

    return dt

class TimeWindowStore:
    def __init__(self, file_path, window_days=7):
        self.file_path = file_path
        self.window = timedelta(days=window_days)
        self.node = None
        self.data = deque()
        self.logs = deque(maxlen=50)
        self.lock = threading.Lock()
        self._load()

    def add(self, temp, humidity, pressure, timestamp=None, node=None, logs=None, **optional):
        timestamp = parse_timestamp(timestamp)

        entry = {
            "t": float(temp),
            "h": float(humidity),
            "p": float(pressure),
            "ts": timestamp,
        }
        for key in OPTIONAL_FIELDS:
            value = optional.get(key)
            entry[key] = float(value) if value is not None else None

        with self.lock:
            if node is not None:
                self.node = node

            if logs:
                self.logs.clear()
                for line in logs[-50:]:
                    self.logs.append(str(line))

            self.data.append(entry)
            self._cleanup(timestamp)
            self._save()

    @staticmethod
    def _entry_out(d):
        out = {"t": d["t"], "h": d["h"], "p": d["p"], "ts": d["ts"].isoformat()}
        for key in OPTIONAL_FIELDS:
            out[key] = d.get(key)
        return out

    def get_all(self):
        with self.lock:
            return [
                self._entry_out(d)
                for d in self.data
            ]

    def get_node(self):
        with self.lock:
            return self.node

    def __len__(self):
        with self.lock:
            return len(self.data)

    def _cleanup(self, reference_time):
        cutoff = reference_time - self.window

        while self.data and self.data[0]["ts"] < cutoff:
            self.data.popleft()

    def _serialize(self):
        return {
            "node": self.node,
            "logs": list(self.logs),
            "data": [
                self._entry_out(d)
                for d in self.data
            ],
        }

    def _deserialize(self, obj):
        self.node = obj.get("node")
        self.logs = deque(obj.get("logs", []), maxlen=50)

        def _optional_float(value):
            return float(value) if value is not None else None

        return deque(
            {
                "t": float(d["t"]),
                "h": float(d["h"]),
                "p": float(d["p"]),
                "ts": parse_timestamp(d["ts"]),
                **{key: _optional_float(d.get(key)) for key in OPTIONAL_FIELDS},
            }
            for d in obj.get("data", [])
        )

    def _save(self):
        os.makedirs(os.path.dirname(self.file_path), exist_ok=True)

        tmp_file = self.file_path + ".tmp"

        with open(tmp_file, "w", encoding="utf-8") as f:
            json.dump(self._serialize(), f, indent=2)

        os.replace(tmp_file, self.file_path)

    def _load(self):
        if not self.file_path or not os.path.exists(self.file_path):
            self.data = deque()
            self.node = None
            return

        try:
            with open(self.file_path, "r", encoding="utf-8") as f:
                obj = json.load(f)

            self.data = self._deserialize(obj)

            now = datetime.now(timezone.utc)
            self._cleanup(now)

        except Exception as err:
            print(f"Failed to load {self.file_path}: {err}")
            self.data = deque()
            self.node = None


class StoreManager:
    def __init__(self, data_dir=DATA_DIR, window_days=7):
        self.data_dir = data_dir
        self.window_days = window_days
        self.stores = {}
        self.lock = threading.Lock()

        os.makedirs(self.data_dir, exist_ok=True)

    def get_store(self, node_id):
        node_id = safe_id(node_id)

        with self.lock:
            if node_id not in self.stores:
                file_path = os.path.join(self.data_dir, f"{node_id}.json")
                self.stores[node_id] = TimeWindowStore(
                    file_path=file_path,
                    window_days=self.window_days,
                )

            return self.stores[node_id]

    def known_nodes(self):
        nodes = set(self.stores.keys())

        if os.path.exists(self.data_dir):
            for filename in os.listdir(self.data_dir):
                if filename.endswith(".json"):
                    nodes.add(filename[:-5])

        return sorted(nodes)


bp = Blueprint("main", __name__)
store_manager = StoreManager(window_days=7)


@bp.route("/", methods=["GET"])
def index():
    return render_template("index.html")


@bp.route("/node/<node_id>", methods=["GET"])
def node_dashboard(node_id):
    return render_template("index.html")


@bp.route("/esp32_bme280", methods=["POST"])
def post_data():
    data = request.get_json(silent=True)

    if not data:
        return jsonify({"status": "error", "message": "Missing JSON body"}), 400

    if "node" not in data or "sample" not in data:
        return jsonify({"status": "error", "message": "Missing node or sample"}), 400

    node = data["node"]
    sample = data["sample"]

    try:
        node_id = make_node_id(node)
        store = store_manager.get_store(node_id)

        print(
            f"Received from {node_id}: "
            f"{sample.get('ts')}: "
            f"{sample.get('t')}, {sample.get('h')}, {sample.get('p')}"
        )

        logs = data.get("logs", [])

        batt_v = sample.get("batt_v")
        batt_pct = sample.get("batt_pct")

        diag = data.get("diag") or {}

        optional = {k: sample.get(k) for k in OPTIONAL_SAMPLE_FIELDS}
        optional.update({k: diag.get(k) for k in OPTIONAL_DIAG_FIELDS})

        store.add(
            temp=sample["t"],
            humidity=sample["h"],
            pressure=sample["p"],
            timestamp=sample.get("ts"),
            node=node,
            logs=logs,
            **optional,
        )

        try:
            _mqtt_publish(node_id, node, sample["t"], sample["h"], sample["p"],
                          batt_v=batt_v, batt_pct=batt_pct, sample=sample, diag=diag)
        except Exception as mqtt_err:
            print(f"MQTT publish failed for {node_id}: {mqtt_err}")

        response = {
            "status": "ok",
            "node_id": node_id,
            "samples": len(store),
        }
        offer = ota_offer(node_id, diag)
        if offer:
            response["ota"] = offer
        return jsonify(response)

    except Exception as err:
        print(f"POST /esp32_bme280 failed: {err}")
        return jsonify({"status": "error", "message": str(err)}), 400

@bp.route("/firmware/<node_id>.bin", methods=["GET"])
def firmware(node_id):
    if safe_id(node_id) != node_id:
        abort(404)
    return send_from_directory(FIRMWARE_DIR, f"{node_id}.bin", mimetype="application/octet-stream")


@bp.route("/nodes", methods=["GET"])
def list_nodes():
    return jsonify(store_manager.known_nodes())


@bp.route("/nodes/<node_id>/data", methods=["GET"])
def get_data(node_id):
    store = store_manager.get_store(node_id)
    return jsonify(store.get_all())


@bp.route("/nodes/<node_id>/info", methods=["GET"])
def get_node(node_id):
    store = store_manager.get_store(node_id)

    node = store.get_node()

    if node is None:
        return jsonify({}), 404

    info = dict(node)
    info["logs"] = list(store.logs)
    return jsonify(info)