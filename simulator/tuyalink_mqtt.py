# -*- coding: utf-8 -*-
"""
Лёгкий клиент TuyaLink MQTT 3.1.1 поверх TLS (только стандартная библиотека Python).
Не требует pip install paho-mqtt!
"""

import hashlib
import hmac
import json
import socket
import ssl
import struct
import time


def _encode_rem_len(length: int) -> bytes:
    out = bytearray()
    while True:
        byte = length % 128
        length //= 128
        if length > 0:
            byte |= 0x80
        out.append(byte)
        if length == 0:
            break
    return bytes(out)


def _enc_str(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack("!H", len(b)) + b


def make_tuyalink_credentials(device_id: str, device_secret: str) -> tuple[str, str, str]:
    """Генерирует client_id, username и HMAC-SHA256 password для TuyaLink MQTT."""
    ts = str(int(time.time()))
    client_id = f"tuyalink_{device_id}"
    username = f"{device_id}|signMethod=hmacSha256,timestamp={ts},secureMode=1,accessType=1"
    content = f"deviceId={device_id},timestamp={ts},secureMode=1,accessType=1"
    password = hmac.new(
        device_secret.encode("utf-8"),
        content.encode("utf-8"),
        hashlib.sha256,
    ).hexdigest().lower()
    return client_id, username, password


class TuyaLinkClient:
    """Минимальный синхронный клиент MQTT 3.1.1 over TLS для TuyaLink."""

    def __init__(self, device_id: str, device_secret: str, host: str = "m1.tuyaeu.com", port: int = 8883):
        self.device_id = device_id.strip()
        self.device_secret = device_secret.strip()
        self.host = host.strip()
        self.port = int(port)
        self.sock: ssl.SSLSocket | None = None
        self.pkt_id = 1
        self.last_ping = 0.0

    def _next_pkt_id(self) -> int:
        pid = self.pkt_id
        self.pkt_id = (self.pkt_id % 65535) + 1
        return pid

    def _recv_exact(self, n: int) -> bytes:
        buf = bytearray()
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("Соединение закрыто сервером Tuya")
            buf.extend(chunk)
        return bytes(buf)

    def _read_packet(self, timeout: float = 0.2):
        """Читает один входящий MQTT-пакет, если он есть, иначе возвращает None."""
        if not self.sock:
            return None
        self.sock.settimeout(timeout)
        try:
            first = self.sock.recv(1)
        except socket.timeout:
            return None
        if not first:
            raise ConnectionError("Сервер Tuya закрыл соединение")

        pkt_type = first[0]
        # Читаем variable remaining length
        mult = 1
        rem_len = 0
        while True:
            b = self._recv_exact(1)[0]
            rem_len += (b & 0x7F) * mult
            if (b & 0x80) == 0:
                break
            mult *= 128

        payload = self._recv_exact(rem_len) if rem_len > 0 else b""
        return pkt_type, payload

    def connect(self) -> None:
        self.disconnect()
        client_id, username, password = make_tuyalink_credentials(self.device_id, self.device_secret)

        raw = socket.create_connection((self.host, self.port), timeout=10)
        ctx = ssl.create_default_context()
        self.sock = ctx.wrap_socket(raw, server_hostname=self.host)
        self.sock.settimeout(10)

        # MQTT 3.1.1 CONNECT (flags = 0xC2: user + pass + clean session)
        var_hdr = b"\x00\x04MQTT\x04\xC2" + struct.pack("!H", 60)
        body = _enc_str(client_id) + _enc_str(username) + _enc_str(password)
        packet = b"\x10" + _encode_rem_len(len(var_hdr) + len(body)) + var_hdr + body
        self.sock.sendall(packet)

        res = self._read_packet(timeout=10.0)
        if not res or res[0] != 0x20 or len(res[1]) < 2:
            raise ConnectionError("Не получен корректный CONNACK от Tuya")

        rc = res[1][1]
        if rc != 0:
            reasons = {
                1: "неверная версия протокола",
                2: "отклонён ClientID",
                3: "брокер недоступен",
                4: "неверный DeviceID или DeviceSecret",
                5: "нет авторизации (проверьте регион Data Center и лицензию)",
            }
            raise ConnectionError(f"Tuya CONNACK rc={rc}: {reasons.get(rc, 'ошибка')}")

        self.last_ping = time.monotonic()

        # Подписываемся на ответ от Tuya (чтобы видеть подтверждение приёма данных)
        self.subscribe(f"tylink/{self.device_id}/thing/property/report_response")

    def subscribe(self, topic: str) -> None:
        if not self.sock:
            return
        pid = self._next_pkt_id()
        body = struct.pack("!H", pid) + _enc_str(topic) + b"\x00"
        packet = b"\x82" + _encode_rem_len(len(body)) + body
        self.sock.sendall(packet)

    def publish_properties(self, props: dict) -> dict:
        """Отправляет свойства в tylink/{device_id}/thing/property/report."""
        if not self.sock:
            raise ConnectionError("Нет подключения к TuyaLink")

        now_ms = int(time.time() * 1000)
        data_block = {k: {"value": v, "time": now_ms} for k, v in props.items()}
        msg = {
            "msgId": str(now_ms),
            "time": now_ms,
            "sys": {"ack": 1},
            "data": data_block,
        }
        topic = f"tylink/{self.device_id}/thing/property/report"
        payload_bytes = json.dumps(msg, separators=(",", ":")).encode("utf-8")

        body = _enc_str(topic) + payload_bytes
        packet = b"\x30" + _encode_rem_len(len(body)) + body  # QoS 0
        self.sock.sendall(packet)
        return msg

    def poll_incoming(self) -> list[tuple[str, str]]:
        """Поддерживает keepalive PINGREQ и читает входящие ответы от Tuya."""
        if not self.sock:
            return []
        if time.monotonic() - self.last_ping >= 25.0:
            self.sock.sendall(b"\xC0\x00")  # PINGREQ
            self.last_ping = time.monotonic()

        messages = []
        for _ in range(5):
            pkt = self._read_packet(timeout=0.15)
            if pkt is None:
                break
            pkt_type, payload = pkt
            if (pkt_type & 0xF0) == 0x30 and len(payload) >= 2:
                t_len = struct.unpack("!H", payload[:2])[0]
                topic = payload[2:2 + t_len].decode("utf-8", errors="replace")
                qos = (pkt_type >> 1) & 0x03
                offset = 2 + t_len + (2 if qos > 0 else 0)
                body_str = payload[offset:].decode("utf-8", errors="replace")
                messages.append((topic, body_str))
        return messages

    def disconnect(self) -> None:
        if self.sock:
            try:
                self.sock.sendall(b"\xE0\x00")
            except Exception:
                pass
            try:
                self.sock.close()
            except Exception:
                pass
            self.sock = None
