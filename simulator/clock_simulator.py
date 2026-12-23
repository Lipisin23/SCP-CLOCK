# -*- coding: utf-8 -*-
"""
SCP-CLOCK — Визуальный симулятор часов ESP32 для WQTT.RU <-> VK Маруся.

Запуск:
    python simulator/clock_simulator.py

Не требует сторонних библиотек (использует только стандартные модули Python).
Автоматически подключается к брокеру WQTT.RU из sim_settings.json.
"""

import datetime
import json
import os
import queue
import sys
import threading
import time
import tkinter as tk
from tkinter import scrolledtext

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)
from wqtt_mqtt import SimpleMQTTClient

SETTINGS_FILE = os.path.join(SCRIPT_DIR, "sim_settings.json")

# ===================== ТАБЛИЦЫ ИЗ ПРОШИВКИ ESP32 =====================
BRIGHT_US = [0, 5, 10, 20, 40, 75, 140, 270, 520, 1020, 2000]

# Биты: 0=A, 1=B, 2=C, 3=D, 4=E, 5=F, 6=G, 7=DP
DIGITS = [0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F]
CHAR_DEG = 0x63
CHAR_MINUS = 0x40
CHAR_L = 0x38

# Дни недели (0=Вс .. 6=Сб): bC-7, ПН-1, bt-2, CP-3, Чt-4, Пt-5, Cb-6
WEEKDAYS = [
    [0x7C, 0x39, 0x40, 0x07],
    [0x37, 0x76, 0x40, 0x06],
    [0x7C, 0x78, 0x40, 0x5B],
    [0x39, 0x73, 0x40, 0x4F],
    [0x66, 0x78, 0x40, 0x66],
    [0x37, 0x78, 0x40, 0x6D],
    [0x39, 0x7C, 0x40, 0x7D],
]

BG_MAIN = "#0d1117"
BG_CARD = "#161b22"
BG_INPUT = "#0d1117"
BORDER = "#30363d"
FG_TEXT = "#e6edf3"
FG_MUTED = "#8b949e"
LED_OFF = "#131e18"


def parse_bool(val: str) -> bool:
    return str(val).strip().lower() in ("1", "true", "on", "yes", "вкл")


def brightness_to_led_color(level: int) -> str:
    level = max(0, min(10, int(level)))
    if level == 0:
        return LED_OFF
    ratio = 0.22 + 0.78 * ((level / 10.0) ** 0.7)
    r = int(0 + 25 * (ratio ** 2))
    g = int(45 + 210 * ratio)
    b = int(20 + 85 * ratio)
    return f"#{r:02x}{g:02x}{b:02x}"


class SevenSegmentCanvas(tk.Canvas):
    """4 семисегментника с двоеточием (3-й разряд перевёрнут, как на плате)."""

    def __init__(self, parent, **kwargs):
        super().__init__(
            parent,
            width=540,
            height=160,
            bg="#070a0d",
            highlightthickness=1,
            highlightbackground=BORDER,
            **kwargs,
        )
        self.digits_items = []
        self._build_geometry()

    def _build_geometry(self):
        x_positions = [35, 160, 305, 430]
        top_y = 20
        seg_w = 62
        seg_h = 52
        thick = 11

        for idx, x0 in enumerate(x_positions):
            a = [
                x0 + 6, top_y,
                x0 + seg_w - 6, top_y,
                x0 + seg_w - 12, top_y + thick,
                x0 + 12, top_y + thick,
            ]
            b = [
                x0 + seg_w, top_y + 5,
                x0 + seg_w, top_y + seg_h - 3,
                x0 + seg_w - thick, top_y + seg_h - 9,
                x0 + seg_w - thick, top_y + 11,
            ]
            c = [
                x0 + seg_w, top_y + seg_h + 3,
                x0 + seg_w, top_y + seg_h * 2 - 5,
                x0 + seg_w - thick, top_y + seg_h * 2 - 11,
                x0 + seg_w - thick, top_y + seg_h + 9,
            ]
            d = [
                x0 + 12, top_y + seg_h * 2 - thick,
                x0 + seg_w - 12, top_y + seg_h * 2 - thick,
                x0 + seg_w - 6, top_y + seg_h * 2,
                x0 + 6, top_y + seg_h * 2,
            ]
            e = [
                x0, top_y + seg_h + 3,
                x0 + thick, top_y + seg_h + 9,
                x0 + thick, top_y + seg_h * 2 - 11,
                x0, top_y + seg_h * 2 - 5,
            ]
            f = [
                x0, top_y + 5,
                x0 + thick, top_y + 11,
                x0 + thick, top_y + seg_h - 9,
                x0, top_y + seg_h - 3,
            ]
            g = [
                x0 + 6, top_y + seg_h,
                x0 + 12, top_y + seg_h - thick // 2,
                x0 + seg_w - 12, top_y + seg_h - thick // 2,
                x0 + seg_w - 6, top_y + seg_h,
                x0 + seg_w - 12, top_y + seg_h + thick // 2,
                x0 + 12, top_y + seg_h + thick // 2,
            ]

            segs = [self.create_polygon(pts, fill=LED_OFF, outline="") for pts in (a, b, c, d, e, f, g)]

            r = 6
            if idx == 2:
                cx, cy = x0 - 30, top_y + 32
            elif idx == 1:
                cx, cy = x0 + seg_w + 26, top_y + seg_h * 2 - 32
            else:
                cx, cy = x0 + seg_w + 14, top_y + seg_h * 2 - 6

            dp = self.create_oval(cx - r, cy - r, cx + r, cy + r, fill=LED_OFF, outline="")
            segs.append(dp)
            self.digits_items.append(segs)

    def render(self, buf: list[int], brightness: int):
        on_color = brightness_to_led_color(brightness)
        for d_idx in range(4):
            mask = buf[d_idx] if brightness > 0 else 0
            items = self.digits_items[d_idx]
            for s in range(8):
                color = on_color if ((mask >> s) & 1) else LED_OFF
                self.itemconfig(items[s], fill=color)


class SCPClockSimulator:
    def __init__(self, root: tk.Tk):
        self.root = root
        self.root.title("SCP-CLOCK — Симулятор ESP32 (WQTT.RU ↔ Маруся)")
        self.root.configure(bg=BG_MAIN)
        self.root.resizable(False, False)

        # Состояние часов (как в реальной ESP32)
        self.screen_on = True
        self.auto_bright = True
        self.static_bright = 7
        self.auto_min = 1
        self.auto_mid = 5
        self.auto_max = 10
        self.bright_level = 1  # 0=ночь, 1=комната, 2=день
        self.brightness = 5

        self.screen_state = "TIME"  # TIME, TEMP, LUX, DATE, WDAY
        self.carousel_active = False
        self.state_start = time.monotonic()
        self.state_duration = 4.0

        self.mqtt_enabled = False
        self.state_dirty = threading.Event()
        self.immediate_pub = threading.Event()
        self.stop_event = threading.Event()
        self.ui_queue: queue.Queue = queue.Queue()

        saved = self._load_settings()

        # Переменные Tkinter
        self.temp_var = tk.DoubleVar(value=24.5)
        self.lux_var = tk.IntVar(value=320)
        self.host_var = tk.StringVar(value=saved.get("wqtt_host", "m1.wqtt.ru"))
        self.port_var = tk.StringVar(value=str(saved.get("wqtt_port", "1883")))
        self.user_var = tk.StringVar(value=saved.get("wqtt_user", ""))
        self.pass_var = tk.StringVar(value=saved.get("wqtt_pass", ""))

        self._build_ui()
        self._update_brightness()
        self._log("CLOCK", "Симулятор SCP-CLOCK запущен (режим WQTT.RU MQTT).")

        # Фоновый поток MQTT (аналог Core 0 на ESP32)
        threading.Thread(target=self._mqtt_loop, daemon=True).start()

        # Автоподключение, если реквизиты WQTT уже заполнены
        if self.host_var.get().strip() and self.user_var.get().strip():
            self._toggle_mqtt()

        self._tick()
        self.root.protocol("WM_DELETE_WINDOW", self._on_close)

    def _load_settings(self) -> dict:
        if not os.path.exists(SETTINGS_FILE):
            return {}
        try:
            with open(SETTINGS_FILE, "r", encoding="utf-8") as f:
                return json.load(f)
        except Exception:
            return {}

    def _save_settings(self):
        data = {
            "wqtt_host": self.host_var.get().strip(),
            "wqtt_port": self.port_var.get().strip(),
            "wqtt_user": self.user_var.get().strip(),
            "wqtt_pass": self.pass_var.get().strip(),
        }
        try:
            with open(SETTINGS_FILE, "w", encoding="utf-8") as f:
                json.dump(data, f, ensure_ascii=False, indent=2)
        except Exception:
            pass

    # ===================== UI =====================
    def _build_ui(self):
        pad = {"padx": 10, "pady": 5}

        # --- Блок 1: Дисплей ---
        top_frame = tk.Frame(self.root, bg=BG_CARD, bd=1, relief="solid")
        top_frame.pack(fill="x", **pad)

        header = tk.Frame(top_frame, bg=BG_CARD)
        header.pack(fill="x", padx=12, pady=(8, 4))
        tk.Label(header, text="SCP-CLOCK (ESP32 SIMULATOR)", fg="#00ff66", bg=BG_CARD,
                 font=("Consolas", 12, "bold")).pack(side="left")
        self.status_lbl = tk.Label(header, text="○ WQTT ОТКЛ", fg=FG_MUTED, bg=BG_CARD,
                                   font=("Consolas", 10, "bold"))
        self.status_lbl.pack(side="right")

        self.display = SevenSegmentCanvas(top_frame)
        self.display.pack(padx=12, pady=4)

        info_bar = tk.Frame(top_frame, bg=BG_CARD)
        info_bar.pack(fill="x", padx=12, pady=(0, 8))
        self.screen_lbl = tk.Label(info_bar, text="Экран: TIME", fg=FG_TEXT, bg=BG_CARD, font=("Consolas", 10))
        self.screen_lbl.pack(side="left")
        self.bright_lbl = tk.Label(info_bar, text="Яркость: 5/10 (Авто · Комната)", fg=FG_MUTED, bg=BG_CARD,
                                   font=("Consolas", 10))
        self.bright_lbl.pack(side="right")

        # --- Блок 2: Датчики + WQTT Брокер ---
        mid_frame = tk.Frame(self.root, bg=BG_MAIN)
        mid_frame.pack(fill="x", padx=10, pady=2)

        sensors_card = tk.Frame(mid_frame, bg=BG_CARD, bd=1, relief="solid")
        sensors_card.pack(side="left", fill="both", expand=True, padx=(0, 5))

        tk.Label(sensors_card, text="ДАТЧИКИ (R17 / R16)", fg=FG_MUTED, bg=BG_CARD,
                 font=("Consolas", 9, "bold")).pack(anchor="w", padx=10, pady=(6, 2))

        self.temp_val_lbl = tk.Label(sensors_card, text="Температура: 24.5 °C", fg="#00ff66", bg=BG_CARD,
                                     font=("Consolas", 10))
        self.temp_val_lbl.pack(anchor="w", padx=10)
        tk.Scale(
            sensors_card, from_=-10.0, to=45.0, resolution=0.1, orient="horizontal",
            variable=self.temp_var, showvalue=False, bg=BG_CARD, fg=FG_TEXT,
            troughcolor=BG_INPUT, highlightthickness=0, command=self._on_sensor_change
        ).pack(fill="x", padx=10)

        self.lux_val_lbl = tk.Label(sensors_card, text="Освещённость: 320 лк (Комната)", fg="#58a6ff", bg=BG_CARD,
                                    font=("Consolas", 10))
        self.lux_val_lbl.pack(anchor="w", padx=10)
        tk.Scale(
            sensors_card, from_=0, to=1500, resolution=5, orient="horizontal",
            variable=self.lux_var, showvalue=False, bg=BG_CARD, fg=FG_TEXT,
            troughcolor=BG_INPUT, highlightthickness=0, command=self._on_sensor_change
        ).pack(fill="x", padx=10, pady=(0, 6))

        btn_row = tk.Frame(sensors_card, bg=BG_CARD)
        btn_row.pack(fill="x", padx=10, pady=(0, 8))
        tk.Button(btn_row, text="S1: Автояркость", bg="#21262d", fg=FG_TEXT, relief="flat", font=("Consolas", 9),
                  command=self._press_s1).pack(side="left", expand=True, fill="x", padx=(0, 4))
        tk.Button(btn_row, text="S2: Карусель", bg="#21262d", fg=FG_TEXT, relief="flat", font=("Consolas", 9),
                  command=self._press_s2).pack(side="right", expand=True, fill="x", padx=(4, 0))

        # Карточка WQTT.RU
        mqtt_card = tk.Frame(mid_frame, bg=BG_CARD, bd=1, relief="solid")
        mqtt_card.pack(side="right", fill="both", expand=True, padx=(5, 0))

        tk.Label(mqtt_card, text="БРОКЕР WQTT.RU (MQTT)", fg="#39d353", bg=BG_CARD,
                 font=("Consolas", 9, "bold")).pack(anchor="w", padx=10, pady=(6, 2))

        hp_row = tk.Frame(mqtt_card, bg=BG_CARD)
        hp_row.pack(fill="x", padx=10, pady=(0, 4))
        h_box = tk.Frame(hp_row, bg=BG_CARD)
        h_box.pack(side="left", fill="x", expand=True, padx=(0, 4))
        tk.Label(h_box, text="Адрес:", fg=FG_TEXT, bg=BG_CARD, font=("Consolas", 8)).pack(anchor="w")
        tk.Entry(h_box, textvariable=self.host_var, bg=BG_INPUT, fg=FG_TEXT, insertbackground=FG_TEXT,
                 relief="flat", font=("Consolas", 9)).pack(fill="x")
        p_box = tk.Frame(hp_row, bg=BG_CARD)
        p_box.pack(side="right")
        tk.Label(p_box, text="Порт:", fg=FG_TEXT, bg=BG_CARD, font=("Consolas", 8)).pack(anchor="w")
        tk.Entry(p_box, textvariable=self.port_var, width=7, bg=BG_INPUT, fg=FG_TEXT, insertbackground=FG_TEXT,
                 relief="flat", font=("Consolas", 9)).pack(fill="x")

        up_row = tk.Frame(mqtt_card, bg=BG_CARD)
        up_row.pack(fill="x", padx=10, pady=(0, 6))
        u_box = tk.Frame(up_row, bg=BG_CARD)
        u_box.pack(side="left", fill="x", expand=True, padx=(0, 4))
        tk.Label(u_box, text="Пользователь:", fg=FG_TEXT, bg=BG_CARD, font=("Consolas", 8)).pack(anchor="w")
        tk.Entry(u_box, textvariable=self.user_var, bg=BG_INPUT, fg=FG_TEXT, insertbackground=FG_TEXT,
                 relief="flat", font=("Consolas", 9)).pack(fill="x")
        pw_box = tk.Frame(up_row, bg=BG_CARD)
        pw_box.pack(side="right", fill="x", expand=True, padx=(4, 0))
        tk.Label(pw_box, text="Пароль:", fg=FG_TEXT, bg=BG_CARD, font=("Consolas", 8)).pack(anchor="w")
        tk.Entry(pw_box, textvariable=self.pass_var, show="*", bg=BG_INPUT, fg=FG_TEXT, insertbackground=FG_TEXT,
                 relief="flat", font=("Consolas", 9)).pack(fill="x")

        m_btns = tk.Frame(mqtt_card, bg=BG_CARD)
        m_btns.pack(fill="x", padx=10, pady=(0, 8))
        self.mqtt_btn = tk.Button(m_btns, text="Подключить WQTT", bg="#238636", fg="#ffffff", relief="flat",
                                  font=("Consolas", 9, "bold"), command=self._toggle_mqtt)
        self.mqtt_btn.pack(side="left", expand=True, fill="x", padx=(0, 4), ipady=2)
        tk.Button(m_btns, text="Отправить всё", bg="#21262d", fg=FG_TEXT, relief="flat", font=("Consolas", 9),
                  command=self._force_publish).pack(side="right", padx=(4, 0), ipady=2)

        # --- Блок 3: Быстрая проверка топиков (локально) ---
        test_card = tk.Frame(self.root, bg=BG_CARD, bd=1, relief="solid")
        test_card.pack(fill="x", **pad)
        tk.Label(test_card, text="БЫСТРАЯ ПРОВЕРКА ЭКРАНОВ (или командуйте голосом через Марусю!)",
                 fg="#a371f7", bg=BG_CARD, font=("Consolas", 8, "bold")).pack(anchor="w", padx=10, pady=(5, 3))
        q_row = tk.Frame(test_card, bg=BG_CARD)
        q_row.pack(fill="x", padx=10, pady=(0, 6))
        for label, topic, val in [
            ("Температура", "scpclock/show_temp/set", "1"),
            ("Люксы", "scpclock/show_lux/set", "1"),
            ("Всё (карусель)", "scpclock/show_all/set", "1"),
            ("Яркость 20%", "scpclock/bright/set", "20"),
            ("Экран ВЫКЛ", "scpclock/screen/set", "0"),
            ("Экран ВКЛ", "scpclock/screen/set", "1"),
        ]:
            tk.Button(
                q_row, text=label, bg="#21262d", fg=FG_TEXT, relief="flat", font=("Consolas", 8),
                command=lambda t=topic, v=val: self._handle_mqtt_command(t, v)
            ).pack(side="left", expand=True, fill="x", padx=2, ipady=2)

        # --- Блок 4: Логи ---
        log_card = tk.Frame(self.root, bg=BG_CARD, bd=1, relief="solid")
        log_card.pack(fill="both", expand=True, **pad)

        log_hdr = tk.Frame(log_card, bg=BG_CARD)
        log_hdr.pack(fill="x", padx=10, pady=(5, 2))
        tk.Label(log_hdr, text="ЛОГИ MQTT ОБМЕНА", fg=FG_MUTED, bg=BG_CARD, font=("Consolas", 8, "bold")).pack(side="left")
        tk.Button(log_hdr, text="Очистить", bg="#21262d", fg=FG_MUTED, relief="flat", font=("Consolas", 8),
                  command=self._clear_logs).pack(side="right")

        self.log_box = scrolledtext.ScrolledText(
            log_card, height=10, bg="#070a0d", fg=FG_TEXT, font=("Consolas", 9),
            relief="flat", state="disabled", wrap="word"
        )
        self.log_box.pack(fill="both", expand=True, padx=10, pady=(0, 8))
        self.log_box.tag_config("CLOCK", foreground="#00ff66")
        self.log_box.tag_config("TX", foreground="#58a6ff")
        self.log_box.tag_config("RX", foreground="#f2cc60")
        self.log_box.tag_config("WQTT", foreground="#39d353")
        self.log_box.tag_config("ERR", foreground="#ff7b72")

    # ===================== ЛОГИ =====================
    def _log(self, tag: str, message: str):
        ts = datetime.datetime.now().strftime("%H:%M:%S")
        self.log_box.configure(state="normal")
        self.log_box.insert("end", f"[{ts}] [{tag}] {message}\n", tag)
        self.log_box.see("end")
        self.log_box.configure(state="disabled")

    def _clear_logs(self):
        self.log_box.configure(state="normal")
        self.log_box.delete("1.0", "end")
        self.log_box.configure(state="disabled")

    # ===================== ЛОГИКА ЧАСОВ =====================
    def _on_sensor_change(self, _val=None):
        self._update_brightness()
        self.immediate_pub.set()
        self.state_dirty.set()

    def _update_brightness(self):
        lux = self.lux_var.get()
        if lux < 30:
            self.bright_level, lvl_name = 0, "Ночь"
        elif lux <= 500:
            self.bright_level, lvl_name = 1, "Комната"
        else:
            self.bright_level, lvl_name = 2, "День"

        if not self.screen_on:
            self.brightness = 0
        elif self.auto_bright:
            self.brightness = [self.auto_min, self.auto_mid, self.auto_max][self.bright_level]
        else:
            self.brightness = max(1, min(10, self.static_bright))

        self.temp_val_lbl.config(text=f"Температура: {self.temp_var.get():.1f} °C")
        self.lux_val_lbl.config(text=f"Освещённость: {lux} лк ({lvl_name})")
        if not self.screen_on:
            self.bright_lbl.config(text="Яркость: ВЫКЛ (0/10)")
        else:
            mode_str = f"Авто · {lvl_name}" if self.auto_bright else "Статичная"
            self.bright_lbl.config(text=f"Яркость: {self.brightness}/10 ({mode_str})")

    def _press_s1(self):
        self.screen_on = True
        self.auto_bright = not self.auto_bright
        self._update_brightness()
        self.immediate_pub.set()
        self.state_dirty.set()
        self._log("CLOCK", f"Кнопка S1 -> Автояркость: {'ВКЛ' if self.auto_bright else 'ВЫКЛ'}")

    def _press_s2(self):
        self.screen_on = True
        self._update_brightness()
        self._start_carousel(3.0)
        self.immediate_pub.set()
        self.state_dirty.set()
        self._log("CLOCK", "Кнопка S2 -> Запущена карусель всех данных")

    def _start_carousel(self, step_sec: float = 4.0):
        self.carousel_active = True
        self.screen_state = "TEMP"
        self.state_duration = max(1.0, float(step_sec))
        self.state_start = time.monotonic()

    def _handle_mqtt_command(self, topic: str, val: str):
        self._log("RX", f"Получено <- {topic} = '{val}'")
        if topic == "scpclock/screen/set":
            self.screen_on = parse_bool(val)
            self._update_brightness()
            self._log("CLOCK", f"Экран часов -> {'ВКЛ' if self.screen_on else 'ВЫКЛ'}")
        elif topic == "scpclock/bright/set":
            try:
                pct = float(val.replace(",", "."))
            except ValueError:
                return
            step = max(0, min(10, int(round(pct / 10.0))))
            if step <= 0:
                self.screen_on = False
            else:
                self.screen_on = True
                self.auto_bright = False
                self.static_bright = step
            self._update_brightness()
            self._log("CLOCK", f"Яркость -> {self.brightness * 10}% (ступень {self.brightness}/10, автояркость ВЫКЛ)")
        elif topic in ("scpclock/autobright/set", "scpclock/bright_auto/set"):
            v = val.strip().lower()
            self.auto_bright = (v == "auto") or parse_bool(v)
            if self.auto_bright:
                self.screen_on = True
            self._update_brightness()
            self._log("CLOCK", f"Автояркость -> {'ВКЛ (auto=1)' if self.auto_bright else 'ВЫКЛ (eco=0)'}")
        elif topic == "scpclock/show_temp/set":
            if parse_bool(val):
                self.screen_on = True
                self._update_brightness()
                self.carousel_active = False
                self.screen_state = "TEMP"
                self.state_duration = 8.0
                self.state_start = time.monotonic()
                self._log("CLOCK", "Показываю температуру (8 сек)")
            else:
                self.carousel_active = False
                self.screen_state = "TIME"
        elif topic == "scpclock/show_lux/set":
            if parse_bool(val):
                self.screen_on = True
                self._update_brightness()
                self.carousel_active = False
                self.screen_state = "LUX"
                self.state_duration = 8.0
                self.state_start = time.monotonic()
                self._log("CLOCK", "Показываю освещённость (8 сек)")
            else:
                self.carousel_active = False
                self.screen_state = "TIME"
        elif topic == "scpclock/show_all/set":
            if parse_bool(val):
                self.screen_on = True
                self._update_brightness()
                self._start_carousel(4.0)
                self._log("CLOCK", "Запущена карусель всех данных")
            else:
                self.carousel_active = False
                self.screen_state = "TIME"

        self.immediate_pub.set()
        self.state_dirty.set()

    # ===================== ЭКРАНЫ =====================
    def _build_display_buffer(self) -> list[int]:
        now = datetime.datetime.now()
        if self.screen_state == "TIME":
            colon = 0x80 if (now.second % 2 == 0) else 0x00
            return [
                DIGITS[now.hour // 10],
                DIGITS[now.hour % 10] | colon,
                DIGITS[now.minute // 10] | colon,
                DIGITS[now.minute % 10],
            ]
        if self.screen_state == "TEMP":
            t10 = int(round(self.temp_var.get() * 10))
            neg = t10 < 0
            t10 = min(999, abs(t10))
            d0 = CHAR_MINUS if neg else (DIGITS[t10 // 100] if t10 >= 100 else 0x00)
            return [d0, DIGITS[(t10 // 10) % 10] | 0x80, DIGITS[t10 % 10], CHAR_DEG]
        if self.screen_state == "LUX":
            lux = max(0, min(9999, int(self.lux_var.get())))
            if lux < 1000:
                return [
                    CHAR_L,
                    DIGITS[lux // 100] if lux >= 100 else 0x00,
                    DIGITS[(lux // 10) % 10] if lux >= 10 else 0x00,
                    DIGITS[lux % 10],
                ]
            return [DIGITS[(lux // 1000) % 10], DIGITS[(lux // 100) % 10], DIGITS[(lux // 10) % 10], DIGITS[lux % 10]]
        if self.screen_state == "DATE":
            return [DIGITS[now.day // 10], DIGITS[now.day % 10] | 0x80, DIGITS[now.month // 10], DIGITS[now.month % 10]]
        if self.screen_state == "WDAY":
            return list(WEEKDAYS[(now.weekday() + 1) % 7])
        return [0x40, 0x40, 0x40, 0x40]

    def _tick(self):
        while not self.ui_queue.empty():
            ev_type, data = self.ui_queue.get_nowait()
            if ev_type == "log":
                self._log(*data)
            elif ev_type == "status":
                text, color = data
                self.status_lbl.config(text=text, fg=color)
            elif ev_type == "rx":
                self._handle_mqtt_command(*data)

        if self.screen_state != "TIME":
            if time.monotonic() - self.state_start >= self.state_duration:
                self.state_start = time.monotonic()
                if self.carousel_active:
                    order = ["TEMP", "LUX", "DATE", "WDAY", "TIME"]
                    idx = order.index(self.screen_state) if self.screen_state in order else 4
                    nxt = order[min(idx + 1, len(order) - 1)]
                    self.screen_state = nxt
                    if nxt == "TIME":
                        self.carousel_active = False
                        self.immediate_pub.set()
                        self._log("CLOCK", "Карусель завершена -> TIME")
                    else:
                        self._log("CLOCK", f"Карусель -> {nxt}")
                else:
                    self.screen_state = "TIME"
                    self.immediate_pub.set()
                    self._log("CLOCK", "Возврат -> TIME")

        self.display.render(self._build_display_buffer(), self.brightness)
        self.screen_lbl.config(text=f"Экран: {self.screen_state}" + (" (карусель)" if self.carousel_active else ""))

        if not self.stop_event.is_set():
            self.root.after(100, self._tick)

    # ===================== ПОТОК MQTT (WQTT.RU) =====================
    def _toggle_mqtt(self):
        self._save_settings()
        if not self.mqtt_enabled:
            if not self.host_var.get().strip() or not self.user_var.get().strip():
                self._log("ERR", "Заполните Адрес, Порт, Пользователя и Пароль WQTT.RU!")
                return
            self.mqtt_enabled = True
            self.immediate_pub.set()
            self.mqtt_btn.config(text="Отключить WQTT", bg="#da3633")
            self._log("WQTT", f"Подключаюсь к {self.host_var.get()}:{self.port_var.get()}...")
        else:
            self.mqtt_enabled = False
            self.mqtt_btn.config(text="Подключить WQTT", bg="#238636")
            self._log("WQTT", "Отключение от WQTT.RU...")

    def _force_publish(self):
        if not self.mqtt_enabled:
            self._log("ERR", "Сначала подключитесь к WQTT.RU")
            return
        self.immediate_pub.set()
        self.state_dirty.set()

    def _snapshot_topics(self) -> dict[str, str]:
        return {
            "scpclock/temp": f"{self.temp_var.get():.1f}",
            "scpclock/lux": str(int(self.lux_var.get())),
            "scpclock/screen/state": "1" if self.screen_on else "0",
            "scpclock/bright/state": str((self.brightness * 10) if self.screen_on else 0),
            "scpclock/autobright/state": "1" if self.auto_bright else "0",
            "scpclock/bright_auto/state": "1" if self.auto_bright else "0",
            "scpclock/show_temp/state": "1" if (self.screen_state == "TEMP" and not self.carousel_active) else "0",
            "scpclock/show_lux/state": "1" if (self.screen_state == "LUX" and not self.carousel_active) else "0",
            "scpclock/show_all/state": "1" if self.carousel_active else "0",
        }

    def _mqtt_loop(self):
        client: SimpleMQTTClient | None = None
        last_pub = 0.0
        last_sent: dict[str, str] = {}

        while not self.stop_event.is_set():
            if not self.mqtt_enabled:
                if client is not None:
                    client.disconnect()
                    client = None
                    last_sent = {}
                    self.ui_queue.put(("status", ("○ WQTT ОТКЛ", FG_MUTED)))
                self.stop_event.wait(0.25)
                continue

            if client is None:
                host = self.host_var.get().strip()
                port = int(self.port_var.get().strip() or "1883")
                user = self.user_var.get().strip()
                pwd = self.pass_var.get().strip()
                try:
                    c = SimpleMQTTClient(host, port, user, pwd, use_tls=False)
                    c.connect()
                    c.subscribe("scpclock/+/set")
                    client = c
                    last_sent = {}
                    last_pub = 0.0
                    self.immediate_pub.set()
                    self.ui_queue.put(("status", ("● WQTT ОНЛАЙН", "#00ff66")))
                    self.ui_queue.put(("log", ("WQTT", f"Подключено к {host}:{port} | подписка на scpclock/+/set")))
                except Exception as exc:
                    self.ui_queue.put(("status", ("● ОШИБКА WQTT", "#ff6b6b")))
                    self.ui_queue.put(("log", ("ERR", f"Ошибка подключения: {exc}")))
                    self.stop_event.wait(4.0)
                    continue

            try:
                # 1. Публикуем изменившиеся состояния (или раз в 20 сек принудительно)
                now = time.monotonic()
                force_all = (now - last_pub >= 20.0) or (not last_sent)
                if self.immediate_pub.is_set() or self.state_dirty.is_set() or force_all:
                    if self.immediate_pub.is_set():
                        self.immediate_pub.clear()
                        self.state_dirty.clear()
                    elif self.state_dirty.is_set():
                        self.state_dirty.clear()
                        self.stop_event.wait(0.35)
                        if not self.mqtt_enabled:
                            continue

                    snap = self._snapshot_topics()
                    changed = []
                    for topic, val in snap.items():
                        if force_all or last_sent.get(topic) != val:
                            client.publish(topic, val, retain=True)
                            last_sent[topic] = val
                            changed.append(f"{topic.replace('scpclock/', '')}={val}")
                    if changed:
                        last_pub = time.monotonic()
                        self.ui_queue.put(("log", ("TX", "-> " + ", ".join(changed))))

                # 2. Мгновенно принимаем входящие команды от Маруси
                for topic, val in client.poll_incoming():
                    self.ui_queue.put(("rx", (topic, val)))

            except Exception as exc:
                self.ui_queue.put(("status", ("● РАЗРЫВ WQTT", "#ff6b6b")))
                self.ui_queue.put(("log", ("ERR", f"Потеря связи MQTT: {exc}")))
                if client is not None:
                    client.disconnect()
                    client = None
                self.stop_event.wait(3.0)

        if client is not None:
            client.disconnect()

    def _on_close(self):
        self._save_settings()
        self.stop_event.set()
        self.root.destroy()


if __name__ == "__main__":
    root = tk.Tk()
    app = SCPClockSimulator(root)
    root.mainloop()
