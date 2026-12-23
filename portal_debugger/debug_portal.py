# -*- coding: utf-8 -*-
"""
SCP-CLOCK — Локальный дебагер веб-портала настроек ESP32 (без самой платы!).

Запуск:
    python portal_debugger/debug_portal.py

Особенности:
- Читает HTML/CSS/JS НАПРЯМУЮ из firmware/SCP_CLOCK_ESP32/SCP_CLOCK_ESP32.ino
  (любые правки дизайна в .ino видны сразу по F5 в браузере, даже без перезапуска Python!).
- Полностью эмулирует /api/live, /api/cmd, /save, NVS-память (debug_nvs.json),
  сканирование Wi-Fi, калибровку R17/R16 и режим точки доступа AP (192.168.4.1).
- Добавляет сверху удобную панель дебага (только в режиме отладки на ПК):
  переключение AP / Wi-Fi, WQTT Онлайн / Офлайн, имитация датчиков и мобильный вид.
"""

import datetime
import html as html_lib
import json
import math
import os
import re
import threading
import time
import webbrowser
from flask import Flask, jsonify, request

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_ROOT = os.path.dirname(BASE_DIR)
INO_PATH = os.path.join(PROJECT_ROOT, "firmware", "SCP_CLOCK_ESP32", "SCP_CLOCK_ESP32.ino")
NVS_FILE = os.path.join(BASE_DIR, "debug_nvs.json")

LDR_GAMMA = 1.4

app = Flask(__name__)

# ===================== СИМУЛЯЦИЯ NVS (Preferences) =====================
DEFAULT_CFG = {
    "ssid": "Home_WiFi_2.4G",
    "pass": "12345678",
    "ntp": "pool.ntp.org",
    "tz": 7,
    "ab": True,
    "sb": 7,
    "amin": 1,
    "amid": 5,
    "amax": 10,
    "l_light": 1000,
    "l_dark": 2300,
    "cmin": 3,
    "csec": 3,
    "toff": 0.0,
    "lcal": 500.0,
    "m_en": True,
    "m_host": "m1.wqtt.ru",
    "m_port": 1883,
    "m_user": "",
    "m_pass": "",
    "m_pref": "scpclock",
}

# Симулируемое живое состояние железа ESP32
START_TS = time.monotonic()
SIM = {
    "ap_mode": True,          # По умолчанию открываемся как AP-портал по кнопке S1!
    "wifi_ok": True,
    "ip": "192.168.1.42",
    "mqtt_ok": True,
    "temp_raw": 24.3,
    "temp_valid": True,
    "ldr_raw": 1480,
    "r_ldr": 1400.0,
    "screen_on": True,
    "screen": "TIME",
    "screen_until": 0.0,
}


def format_uptime() -> str:
    sec = int(time.monotonic() - START_TS)
    d, rem = divmod(sec, 86400)
    h, rem = divmod(rem, 3600)
    m, s = divmod(rem, 60)
    if d > 0:
        return f"{d}д {h:02d}ч {m:02d}м"
    return f"{h:02d}ч {m:02d}м {s:02d}с"

FAKE_WIFIS = ["Home_WiFi_2.4G", "Keenetic-9412", "TP-Link_58A0", "MGTS_GPON_24"]


def load_nvs() -> dict:
    cfg = dict(DEFAULT_CFG)
    if os.path.exists(NVS_FILE):
        try:
            with open(NVS_FILE, "r", encoding="utf-8") as f:
                cfg.update(json.load(f))
        except Exception:
            pass
    return cfg


def save_nvs(cfg: dict) -> None:
    with open(NVS_FILE, "w", encoding="utf-8") as f:
        json.dump(cfg, f, ensure_ascii=False, indent=2)


def extract_portal_html() -> str:
    """Извлекает PORTAL_HTML напрямую из SCP_CLOCK_ESP32.ino."""
    with open(INO_PATH, "r", encoding="utf-8") as f:
        src = f.read()
    m = re.search(r'R"rawliteral\((.*?)\)rawliteral";', src, re.S)
    if not m:
        raise RuntimeError(f"Не найден блок PORTAL_HTML в {INO_PATH}")
    return m.group(1)


def compute_lux(cfg: dict) -> int:
    r_ldr = max(50.0, float(SIM["r_ldr"]))
    lux = float(cfg["lcal"]) * ((r_ldr / 1000.0) ** (-LDR_GAMMA))
    return int(round(max(0.0, min(9999.0, lux))))


def compute_brightness(cfg: dict) -> int:
    if not SIM["screen_on"]:
        return 0
    if not cfg["ab"]:
        return max(1, min(10, int(cfg["sb"])))
    ldr = int(SIM["ldr_raw"])
    l_th = min(int(cfg["l_light"]), int(cfg["l_dark"]))
    d_th = max(int(cfg["l_light"]), int(cfg["l_dark"]))
    if ldr <= l_th:
        return int(cfg["amax"])
    if ldr >= d_th:
        return int(cfg["amin"])
    return int(cfg["amid"])


# Встраиваемая панель отладки (показывается ТОЛЬКО в Python-дебагере, на ESP32 её нет!)
DEBUG_BAR_HTML = """
<div id="dbgBar" style="
  max-width:480px;margin:0 auto 12px;padding:10px 12px;border-radius:14px;
  background:#1c1427;border:1px dashed #a855f7;color:#e9d5ff;font-size:12px;
  font-family:system-ui,sans-serif;
">
  <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:8px">
    <b style="color:#c084fc">🛠 PYTHON DEBUGGER (без ESP32)</b>
    <span style="font-size:11px;color:#a78bfa">HTML читается прямо из .ino</span>
  </div>
  <div style="display:flex;gap:6px;flex-wrap:wrap;margin-bottom:8px">
    <button type="button" onclick="dbgSet({ap_mode:true})" style="flex:1;padding:6px;border-radius:8px;border:1px solid #7e22ce;background:#2e1065;color:#fff;cursor:pointer;font-size:11px">Режим AP (S1)</button>
    <button type="button" onclick="dbgSet({ap_mode:false,wifi_ok:true,mqtt_ok:true})" style="flex:1;padding:6px;border-radius:8px;border:1px solid #15803d;background:#052e16;color:#fff;cursor:pointer;font-size:11px">Wi-Fi + WQTT</button>
    <button type="button" onclick="dbgSet({ap_mode:false,wifi_ok:true,mqtt_ok:false})" style="flex:1;padding:6px;border-radius:8px;border:1px solid #b91c1c;background:#450a0a;color:#fff;cursor:pointer;font-size:11px">WQTT Офлайн</button>
    <button type="button" onclick="toggleMobile()" style="padding:6px 8px;border-radius:8px;border:1px solid #475569;background:#1e293b;color:#fff;cursor:pointer;font-size:11px">📱 390px</button>
  </div>
  <div style="display:grid;grid-template-columns:1fr 1fr;gap:8px;font-size:11px">
    <div>
      Темп R17: <b id="dbgTVal">24.3°C</b>
      <input type="range" min="-5" max="40" step="0.1" value="24.3" oninput="document.getElementById('dbgTVal').textContent=this.value+'°C';dbgSet({temp_raw:parseFloat(this.value)})" style="padding:0;margin-top:2px">
    </div>
    <div>
      R16 АЦП: <b id="dbgLVal">1480</b>
      <input type="range" min="200" max="3600" step="20" value="1480" oninput="document.getElementById('dbgLVal').textContent=this.value;dbgSet({ldr_raw:parseInt(this.value),r_ldr:Math.round(Math.pow(parseInt(this.value)/300,2.2)*200)})" style="padding:0;margin-top:2px">
    </div>
  </div>
</div>
<script>
function dbgSet(patch){
  fetch('/_debug/sim', {method:'POST', headers:{'Content-Type':'application/json'}, body:JSON.stringify(patch)})
    .then(()=>pollLive());
}
let mobMode = false;
function toggleMobile(){
  mobMode = !mobMode;
  document.querySelector('.wrap').style.maxWidth = mobMode ? '390px' : '480px';
  document.getElementById('dbgBar').style.maxWidth = mobMode ? '390px' : '480px';
}
</script>
"""


# ===================== МАРШРУТЫ (1-в-1 КАК НА ESP32) =====================
@app.route("/", methods=["GET"])
def root():
    cfg = load_nvs()
    page = extract_portal_html()

    # Инъекция панели дебага сразу после <body>
    page = page.replace('<div class="wrap">', DEBUG_BAR_HTML + '\n<div class="wrap">', 1)

    scan_html = ""
    if SIM["ap_mode"]:
        opts = "".join(f"<option value='{html_lib.escape(n)}'>{html_lib.escape(n)}</option>" for n in FAKE_WIFIS)
        scan_html = (
            "<label>Найденные сети Wi-Fi</label>"
            "<select onchange=\"if(this.value)document.getElementById('ssid').value=this.value\">"
            "<option value=''>-- Выберите сеть --</option>" + opts + "</select>"
        )

    tz_opts = []
    for z in range(-12, 15):
        sel = " selected" if z == int(cfg["tz"]) else ""
        sign = "+" if z >= 0 else ""
        tz_opts.append(f"<option value='{z}'{sel}>UTC{sign}{z}</option>")
    tz_html = "".join(tz_opts)

    cur_temp = float(SIM["temp_raw"]) + float(cfg["toff"])
    cur_lux = compute_lux(cfg)
    cur_br = compute_brightness(cfg)

    replacements = {
        "%WIFI_BADGE%": "AP 192.168.4.1" if SIM["ap_mode"] else (SIM["ip"] if SIM["wifi_ok"] else "Поиск Wi-Fi"),
        "%MQTT_BADGE%": "WQTT Онлайн" if (cfg["m_en"] and SIM["mqtt_ok"] and not SIM["ap_mode"]) else ("WQTT Офлайн" if cfg["m_en"] else "MQTT Выкл"),
        "%TEMP_NOW%": f"{cur_temp:.1f} °C" if SIM["temp_valid"] else "ERR",
        "%TEMP_RAW%": f"{SIM['temp_raw']:.1f} °C" if SIM["temp_valid"] else "—",
        "%LUX_NOW%": f"{cur_lux} лк",
        "%R_LDR%": str(int(round(SIM["r_ldr"]))),
        "%BRIGHT_NOW%": f"{cur_br}/10" if SIM["screen_on"] else "ВЫКЛ",
        "%LDR_RAW%": str(int(SIM["ldr_raw"])),
        "%SCAN_SELECT%": scan_html,
        "%SSID%": html_lib.escape(str(cfg["ssid"])),
        "%PASS%": html_lib.escape(str(cfg["pass"])),
        "%TZ_OPTIONS%": tz_html,
        "%NTP%": html_lib.escape(str(cfg["ntp"])),
        "%MEN_1%": "selected" if cfg["m_en"] else "",
        "%MEN_0%": "" if cfg["m_en"] else "selected",
        "%M_HOST%": html_lib.escape(str(cfg["m_host"])),
        "%M_PORT%": str(cfg["m_port"]),
        "%M_USER%": html_lib.escape(str(cfg["m_user"])),
        "%M_PASS%": html_lib.escape(str(cfg["m_pass"])),
        "%M_PREF%": html_lib.escape(str(cfg["m_pref"])),
        "%AB_1%": "selected" if cfg["ab"] else "",
        "%AB_0%": "" if cfg["ab"] else "selected",
        "%SB%": str(cfg["sb"]),
        "%AMIN%": str(cfg["amin"]),
        "%AMID%": str(cfg["amid"]),
        "%AMAX%": str(cfg["amax"]),
        "%LL%": str(cfg["l_light"]),
        "%LD%": str(cfg["l_dark"]),
        "%CMIN%": str(cfg["cmin"]),
        "%CSEC%": str(cfg["csec"]),
        "%TOFF%": f"{float(cfg['toff']):.1f}",
        "%LCAL%": str(int(round(float(cfg["lcal"])))),
        "%UPTIME%": format_uptime(),
        "%HEAP%": "196 KB",
        "%RST%": "Power-On",
    }
    for k, v in replacements.items():
        page = page.replace(k, v)
    return page


@app.route("/api/live", methods=["GET"])
def api_live():
    cfg = load_nvs()
    if SIM["screen"] != "TIME" and time.time() > SIM["screen_until"]:
        SIM["screen"] = "TIME"

    cur_temp = float(SIM["temp_raw"]) + float(cfg["toff"])
    cur_lux = compute_lux(cfg)
    cur_br = compute_brightness(cfg)
    return jsonify({
        "temp": round(cur_temp, 1),
        "temp_raw": round(float(SIM["temp_raw"]), 1),
        "temp_valid": bool(SIM["temp_valid"]),
        "lux": cur_lux,
        "ldr_raw": int(SIM["ldr_raw"]),
        "r_ldr": round(float(SIM["r_ldr"])),
        "brightness": cur_br,
        "screen_on": bool(SIM["screen_on"]),
        "auto_bright": bool(cfg["ab"]),
        "screen": SIM["screen"],
        "time_str": datetime.datetime.now().strftime("%H:%M:%S"),
        "ap_mode": bool(SIM["ap_mode"]),
        "wifi_ok": bool(SIM["wifi_ok"]) and not SIM["ap_mode"],
        "ip": SIM["ip"],
        "mqtt_en": bool(cfg["m_en"]),
        "mqtt_ok": bool(cfg["m_en"] and SIM["mqtt_ok"] and not SIM["ap_mode"]),
        "uptime": format_uptime(),
        "heap": "196 KB",
        "reset_reason": "Power-On",
    })


@app.route("/api/cmd", methods=["POST"])
def api_cmd():
    c = request.args.get("c", "")
    print(f"[DEBUG CMD] /api/cmd?c={c}")
    if c == "temp":
        SIM["screen"] = "TEMP"
        SIM["screen_until"] = time.time() + 8
        return jsonify({"ok": True, "msg": "Показ температуры (8с)"})
    if c == "lux":
        SIM["screen"] = "LUX"
        SIM["screen_until"] = time.time() + 8
        return jsonify({"ok": True, "msg": "Показ люксов (8с)"})
    if c == "all":
        SIM["screen"] = "TEMP (карусель)"
        SIM["screen_until"] = time.time() + 10
        return jsonify({"ok": True, "msg": "Карусель запущена"})
    if c == "screen":
        SIM["screen_on"] = not SIM["screen_on"]
        return jsonify({"ok": True, "msg": "Экран включён" if SIM["screen_on"] else "Экран выключен"})
    if c == "ap":
        SIM["ap_mode"] = True
        return jsonify({"ok": True, "msg": "Симуляция перезагрузки в AP!"})
    return jsonify({"ok": False, "msg": "Неизвестная команда"}), 400


@app.route("/save", methods=["POST"])
def handle_save():
    cfg = load_nvs()
    f = request.form

    if "ssid" in f: cfg["ssid"] = f["ssid"][:32]
    if "pass" in f: cfg["pass"] = f["pass"][:64]
    if f.get("ntp"): cfg["ntp"] = f["ntp"][:63]
    if "tz" in f:   cfg["tz"] = max(-12, min(14, int(f["tz"])))
    if "ab" in f:   cfg["ab"] = (int(f["ab"]) == 1)
    if "sb" in f:   cfg["sb"] = max(1, min(10, int(f["sb"])))
    if "amin" in f: cfg["amin"] = max(1, min(10, int(f["amin"])))
    if "amid" in f: cfg["amid"] = max(1, min(10, int(f["amid"])))
    if "amax" in f: cfg["amax"] = max(1, min(10, int(f["amax"])))
    if "ll" in f:   cfg["l_light"] = max(0, min(4095, int(f["ll"])))
    if "ld" in f:   cfg["l_dark"] = max(0, min(4095, int(f["ld"])))
    if "cmin" in f: cfg["cmin"] = max(0, min(120, int(f["cmin"])))
    if "csec" in f: cfg["csec"] = max(1, min(15, int(f["csec"])))

    if f.get("treal"):
        cfg["toff"] = round(max(-25.0, min(25.0, float(f["treal"]) - float(SIM["temp_raw"]))), 1)
    elif "toff" in f:
        cfg["toff"] = round(max(-25.0, min(25.0, float(f["toff"]))), 1)

    if f.get("lreal"):
        real_lux = max(1.0, min(9999.0, float(f["lreal"])))
        base = (float(SIM["r_ldr"]) / 1000.0) ** (-LDR_GAMMA)
        if base > 0.0001:
            cfg["lcal"] = round(max(1.0, min(50000.0, real_lux / base)), 1)
    elif "lcal" in f:
        cfg["lcal"] = round(max(1.0, min(50000.0, float(f["lcal"]))), 1)

    if "m_en" in f:   cfg["m_en"] = (int(f["m_en"]) == 1)
    if "m_host" in f: cfg["m_host"] = f["m_host"][:63]
    if "m_port" in f: cfg["m_port"] = max(1, min(65535, int(f["m_port"])))
    if "m_user" in f: cfg["m_user"] = f["m_user"][:32]
    if "m_pass" in f: cfg["m_pass"] = f["m_pass"][:64]
    if f.get("m_pref"): cfg["m_pref"] = f["m_pref"][:24]

    save_nvs(cfg)
    SIM["ap_mode"] = False  # После сохранения симулируем выход из AP в обычный режим Wi-Fi!
    print("[DEBUG SAVE] Сохранено в debug_nvs.json:")
    print(json.dumps(cfg, ensure_ascii=False, indent=2))

    return (
        "<!DOCTYPE html><html lang='ru'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<meta http-equiv='refresh' content='1.5;url=/'></head>"
        "<body style='margin:0;min-height:100vh;display:grid;place-items:center;background:#070b10;color:#00ff88;font-family:system-ui,sans-serif;text-align:center'>"
        "<div style='padding:24px;border:1px solid #223043;border-radius:16px;background:#0f1620'>"
        "<h2 style='margin:0 0 8px'>Настройки сохранены!</h2>"
        "<p style='margin:0;color:#8b9bb4'>Симуляция перезагрузки ESP32... возврат через 1.5 сек</p>"
        "</div></body></html>"
    )


@app.route("/_debug/sim", methods=["POST"])
def debug_sim():
    patch = request.get_json(silent=True) or {}
    for k in ("ap_mode", "wifi_ok", "mqtt_ok", "temp_raw", "ldr_raw", "r_ldr"):
        if k in patch:
            SIM[k] = patch[k]
    print(f"[DEBUG SIM] Обновлено состояние: {patch}")
    return jsonify({"ok": True})


if __name__ == "__main__":
    url = "http://127.0.0.1:8080/"
    print("=== SCP-CLOCK Portal Debugger ===")
    print(f"Источник HTML : {INO_PATH}")
    print(f"Адрес панели  : {url}")
    print("Любые правки HTML/CSS/JS в .ino видны сразу по F5!")
    threading.Timer(0.8, lambda: webbrowser.open(url)).start()
    app.run(host="127.0.0.1", port=8080, debug=False)
