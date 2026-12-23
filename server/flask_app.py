# -*- coding: utf-8 -*-
"""
SCP-CLOCK — Сервер для VK Маруси (DIY Hooks) и обмена с ESP32 / симулятором.

Подходит:
1) Для локального запуска на ПК:
       python server/flask_app.py
2) Для бесплатного хостинга PythonAnywhere:
   Скопируйте этот файл в /home/<ваш_логин>/mysite/flask_app.py
   и нажмите Reload на вкладке Web.
"""

import json
import os
import threading
import time
from flask import Flask, jsonify, request

app = Flask(__name__)

# ===================== НАСТРОЙКИ =====================
# Придумайте свой секретный ключ и укажите такой же в diy_hooks.yaml и симуляторе/ESP32
API_KEY = os.environ.get("SCP_CLOCK_API_KEY", "scp-clock-secret-123")

# Если часы не выходили на связь дольше этого времени (сек), считаем их оффлайн
OFFLINE_TIMEOUT_SEC = 45

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
STATE_FILE = os.path.join(BASE_DIR, "clock_state.json")

_lock = threading.Lock()

DEFAULT_STATE = {
    "temp": None,
    "temp_valid": False,
    "lux": None,
    "bright_level": 1,   # 0=ночь, 1=комната, 2=день
    "brightness": 5,     # 0..10
    "auto_bright": True,
    "screen": "TIME",
    "last_seen": 0.0,
    "pending_cmd": "none",
    "pending_arg": 0,
    "cmd_id": 0,
    "last_cmd_text": "—",
    "last_hook_time": 0.0,
    "hook_log": [],
}


# ===================== СОСТОЯНИЕ =====================
def load_state() -> dict:
    if not os.path.exists(STATE_FILE):
        return dict(DEFAULT_STATE)
    try:
        with open(STATE_FILE, "r", encoding="utf-8") as f:
            data = json.load(f)
        merged = dict(DEFAULT_STATE)
        merged.update(data)
        return merged
    except Exception:
        return dict(DEFAULT_STATE)


def save_state(state: dict) -> None:
    tmp_path = STATE_FILE + ".tmp"
    with open(tmp_path, "w", encoding="utf-8") as f:
        json.dump(state, f, ensure_ascii=False)
    os.replace(tmp_path, STATE_FILE)


def check_auth(payload: dict) -> bool:
    """Проверяет ключ в Bearer-заголовке, X-Api-Key, query (?key=...) или JSON."""
    auth_header = request.headers.get("Authorization", "")
    if auth_header.startswith("Bearer "):
        token = auth_header[7:].strip()
        if token == API_KEY:
            return True
    if request.headers.get("X-Api-Key", "").strip() == API_KEY:
        return True
    if request.args.get("key", "").strip() == API_KEY:
        return True
    if isinstance(payload, dict) and str(payload.get("key", "")).strip() == API_KEY:
        return True
    return False


def log_hook_event(text: str) -> None:
    with _lock:
        state = load_state()
        ts = time.strftime("%H:%M:%S")
        entries = list(state.get("hook_log", []))
        entries.insert(0, f"[{ts}] {text}")
        state["hook_log"] = entries[:12]
        save_state(state)


def queue_command(cmd: str, arg: int = 0, label: str = "") -> dict:
    with _lock:
        state = load_state()
        state["pending_cmd"] = cmd
        state["pending_arg"] = int(arg)
        state["cmd_id"] = int(state.get("cmd_id", 0)) + 1
        state["last_cmd_text"] = label or f"{cmd}({arg})"
        state["last_hook_time"] = time.time()
        ts = time.strftime("%H:%M:%S")
        entries = list(state.get("hook_log", []))
        entries.insert(0, f"[{ts}] CMD: {state['last_cmd_text']}")
        state["hook_log"] = entries[:12]
        save_state(state)
        return state


# ===================== СТАТУС В БРАУЗЕРЕ =====================
@app.route("/", methods=["GET"])
def index():
    state = load_state()
    last_seen = float(state.get("last_seen", 0.0))
    age = (time.time() - last_seen) if last_seen > 0 else None
    online = age is not None and age <= OFFLINE_TIMEOUT_SEC

    if online:
        status_badge = f"<span style='color:#00ff66'>ОНЛАЙН ({int(age)} сек назад)</span>"
    elif age is not None:
        status_badge = f"<span style='color:#ff6b6b'>ОФФЛАЙН ({int(age)} сек назад)</span>"
    else:
        status_badge = "<span style='color:#8b949e'>Ещё не подключались</span>"

    temp_str = f"{state['temp']:.1f} °C" if (state.get("temp_valid") and state.get("temp") is not None) else "—"
    lux_str = f"{int(state['lux'])} лк" if state.get("lux") is not None else "—"
    lvl_names = {0: "Ночь", 1: "Комната", 2: "День"}
    lvl_str = lvl_names.get(state.get("bright_level", 1), "Комната")
    br_mode = "Авто" if state.get("auto_bright") else "Статичная"

    hook_log_html = "<br>".join(state.get("hook_log", [])) or "Пока запросов от Маруси не было"

    return f"""<!DOCTYPE html>
<html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta http-equiv="refresh" content="5">
<title>SCP-CLOCK Server</title>
<style>
  body {{ font-family: system-ui, sans-serif; background: #0d1117; color: #e6edf3; padding: 24px; }}
  .card {{ max-width: 500px; margin: 0 auto; background: #161b22; border: 1px solid #30363d; border-radius: 12px; padding: 20px; }}
  h2 {{ margin: 0 0 12px; color: #00ff66; }}
  h3 {{ margin: 16px 0 8px; color: #8b949e; font-size: 13px; text-transform: uppercase; }}
  .row {{ display: flex; justify-content: space-between; padding: 8px 0; border-bottom: 1px solid #21262d; }}
  .val {{ font-weight: 600; }}
  .log {{ background: #070a0d; border: 1px solid #21262d; border-radius: 8px; padding: 10px; font-family: monospace; font-size: 12px; color: #a5d6ff; line-height: 1.5; }}
  .hint {{ margin-top: 14px; font-size: 12px; color: #8b949e; line-height: 1.5; }}
  code {{ background: #0d1117; padding: 2px 6px; border-radius: 4px; color: #79c0ff; }}
</style></head><body>
<div class="card">
  <h2>SCP-CLOCK ↔ Маруся (DIY Hooks)</h2>
  <div class="row"><span>Статус часов</span><span class="val">{status_badge}</span></div>
  <div class="row"><span>Температура (R17)</span><span class="val">{temp_str}</span></div>
  <div class="row"><span>Освещённость (R16)</span><span class="val">{lux_str} ({lvl_str})</span></div>
  <div class="row"><span>Яркость экрана</span><span class="val">{state.get('brightness')} / 10 ({br_mode})</span></div>
  <div class="row"><span>Экран сейчас</span><span class="val">{state.get('screen')}</span></div>
  <div class="row"><span>Последний хук Маруси</span><span class="val">{state.get('last_cmd_text')}</span></div>
  <div class="row"><span>В очереди на часы</span><span class="val">{state.get('pending_cmd')} ({state.get('pending_arg')})</span></div>
  <h3>Последние запросы от Маруси</h3>
  <div class="log">{hook_log_html}</div>
  <div class="hint">
    DIY Hooks (POST): <code>/hook/cmd</code><br>
    DIY Hooks (GET state): <code>/hook/state/&lt;device&gt;</code><br>
    DIY Hooks (GET sensor): <code>/hook/sensor/temperature</code>, <code>/hook/sensor/illumination</code><br>
    Обмен с ESP32/симулятором (POST): <code>/esp</code>
  </div>
</div>
</body></html>"""


# ===================== ОБМЕН С ESP32 / СИМУЛЯТОРОМ =====================
@app.route("/esp", methods=["POST"])
def esp_sync():
    payload = request.get_json(silent=True) or {}
    if not check_auth(payload):
        return jsonify({"ok": False, "error": "invalid_key"}), 403

    with _lock:
        state = load_state()

        if "temp" in payload and payload["temp"] is not None:
            try:
                state["temp"] = round(float(payload["temp"]), 1)
            except (TypeError, ValueError):
                pass
        if "temp_valid" in payload:
            state["temp_valid"] = bool(payload["temp_valid"])
        if "lux" in payload and payload["lux"] is not None:
            try:
                state["lux"] = int(round(float(payload["lux"])))
            except (TypeError, ValueError):
                pass
        if "bright_level" in payload:
            state["bright_level"] = int(payload["bright_level"])
        if "brightness" in payload:
            state["brightness"] = int(payload["brightness"])
        if "auto_bright" in payload:
            state["auto_bright"] = bool(payload["auto_bright"])
        if "screen" in payload:
            state["screen"] = str(payload["screen"])[:16]

        state["last_seen"] = time.time()

        # Забираем ожидающую команду 1 раз и очищаем очередь
        cmd = state.get("pending_cmd", "none")
        arg = int(state.get("pending_arg", 0))
        cmd_id = int(state.get("cmd_id", 0))

        if cmd != "none":
            state["pending_cmd"] = "none"
            state["pending_arg"] = 0

        save_state(state)

    return jsonify({
        "ok": True,
        "cmd": cmd,
        "arg": arg,
        "cmd_id": cmd_id,
    })


# ===================== DIY HOOKS ОТ VK МАРУСИ =====================
@app.route("/hook/cmd", methods=["POST", "GET"])
def hook_cmd():
    """
    Принимает вебхук от Маруси (DIY Hooks).
    Параметры можно передать в JSON-теле ({"cmd": "temp", "arg": 8})
    или в query-параметрах (?cmd=temp&arg=8&key=...).
    """
    payload = request.get_json(silent=True) or {}
    if not check_auth(payload):
        return jsonify({"ok": False, "error": "unauthorized"}), 403

    cmd = str(payload.get("cmd") or request.args.get("cmd") or "none").strip().lower()
    raw_arg = payload.get("arg", request.args.get("arg", 0))
    try:
        arg = int(raw_arg)
    except (TypeError, ValueError):
        arg = 0

    labels = {
        "temp": f"Показать температуру ({arg or 8}с)",
        "lux": f"Показать люксы ({arg or 8}с)",
        "all": f"Показать все данные (шаг {arg or 4}с)",
        "time": "Вернуть время",
        "bright": "Выключить экран" if arg == 0 else f"Яркость {arg}/10",
        "autobright": "Автояркость ВКЛ",
    }

    if cmd not in labels:
        return jsonify({"ok": False, "error": f"unknown_cmd: {cmd}"}), 400

    queue_command(cmd, arg, labels[cmd])
    # Возвращаем формат {"state": ...}, совместимый с DIY Hooks
    state_str = "off" if (cmd == "time" or (cmd == "bright" and arg == 0)) else "on"
    return jsonify({"ok": True, "state": state_str, "cmd": cmd, "arg": arg})


@app.route("/hook/state/<device>", methods=["GET"])
def hook_state(device: str):
    """Возвращает текущее состояние виртуального устройства для DIY Hooks."""
    if not check_auth({}):
        return jsonify({"ok": False, "error": "unauthorized"}), 403

    state = load_state()
    dev = device.strip().lower()

    if dev == "screen":
        is_on = int(state.get("brightness", 5)) > 0
    elif dev == "night":
        is_on = (not bool(state.get("auto_bright", True))) and int(state.get("brightness", 5)) == 1
    elif dev == "temp":
        is_on = state.get("screen") == "TEMP"
    elif dev == "lux":
        is_on = state.get("screen") == "LUX"
    elif dev == "all":
        is_on = state.get("screen") in ("TEMP", "LUX", "DATE", "WDAY")
    else:
        is_on = False

    res = "on" if is_on else "off"
    log_hook_event(f"GET /hook/state/{dev} -> {res}")
    return jsonify({"state": res})


@app.route("/hook/sensor/<metric>", methods=["GET"])
def hook_sensor(metric: str):
    """Экспериментальный эндпоинт для проверки properties (temperature / illumination) в DIY Hooks."""
    if not check_auth({}):
        return jsonify({"ok": False, "error": "unauthorized"}), 403

    state = load_state()
    m = metric.strip().lower()
    if m == "temperature":
        val = state.get("temp") if state.get("temp_valid") else 0.0
        val = 0.0 if val is None else round(float(val), 1)
        log_hook_event(f"GET /hook/sensor/temperature -> {val}")
        return jsonify({"state": val, "value": val})
    if m == "illumination":
        val = 0 if state.get("lux") is None else int(state["lux"])
        log_hook_event(f"GET /hook/sensor/illumination -> {val}")
        return jsonify({"state": val, "value": val})
    return jsonify({"ok": False, "error": "unknown_metric"}), 400


if __name__ == "__main__":
    print("=== SCP-CLOCK Server (DIY Hooks) запущен локально ===")
    print("Статус в браузере : http://127.0.0.1:5000/")
    print("Эндпоинт ESP32    : http://127.0.0.1:5000/esp")
    print("DIY Hooks (POST)  : http://127.0.0.1:5000/hook/cmd")
    print("DIY Hooks (GET)   : http://127.0.0.1:5000/hook/state/<device>")
    print(f"API_KEY           : {API_KEY}")
    app.run(host="127.0.0.1", port=5000, debug=False)
