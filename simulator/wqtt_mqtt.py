# -*- coding: utf-8 -*-
"""
Лёгкий клиент MQTT 3.1.1 (TCP или TLS) для WQTT.RU на чистой стандартной библиотеке Python.
Поддерживает publish с флагом retain=True и мгновенный приём команд через subscribe.
"""

import random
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


class SimpleMQTTClient:
    def __init__(self, host: str, port: int, username: str, password: str, use_tls: bool = False):
        self.host = host.strip()
        self.port = int(port)
        self.username = username.strip()
        self.password = password.strip()
        self.use_tls = bool(use_tls)
        self.sock: socket.socket | None = None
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
                raise ConnectionError("Брокер закрыл соединение")
            buf.extend(chunk)
        return bytes(buf)

    def _read_packet(self, timeout: float = 0.15):
        if not self.sock:
            return None
        self.sock.settimeout(timeout)
        try:
            first = self.sock.recv(1)
        except socket.timeout:
            return None
        if not first:
            raise ConnectionError("Брокер закрыл соединение")

        pkt_type = first[0]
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
        raw = socket.create_connection((self.host, self.port), timeout=10)
        if self.use_tls:
            ctx = ssl.create_default_context()
            self.sock = ctx.wrap_socket(raw, server_hostname=self.host)
        else:
            self.sock = raw
        self.sock.settimeout(10)

        client_id = f"scpclock_sim_{random.randint(10000, 99999)}"
        flags = 0x02  # Clean Session
        body = _enc_str(client_id)
        if self.username:
            flags |= 0x80
            body += _enc_str(self.username)
        if self.password:
            flags |= 0x40
            body += _enc_str(self.password)

        var_hdr = b"\x00\x04MQTT\x04" + bytes([flags]) + struct.pack("!H", 60)
        packet = b"\x10" + _encode_rem_len(len(var_hdr) + len(body)) + var_hdr + body
        self.sock.sendall(packet)

        res = self._read_packet(timeout=10.0)
        if not res or res[0] != 0x20 or len(res[1]) < 2:
            raise ConnectionError("Не получен CONNACK от брокера")

        rc = res[1][1]
        if rc != 0:
            reasons = {
                1: "неверная версия MQTT",
                2: "отклонён ClientID",
                3: "брокер недоступен",
                4: "неверный логин или пароль",
                5: "нет авторизации (проверьте логин/пароль или статус подписки)",
            }
            raise ConnectionError(f"CONNACK rc={rc}: {reasons.get(rc, 'ошибка')}")

        self.last_ping = time.monotonic()

    def subscribe(self, topic: str) -> None:
        if not self.sock:
            return
        pid = self._next_pkt_id()
        body = struct.pack("!H", pid) + _enc_str(topic) + b"\x00"
        packet = b"\x82" + _encode_rem_len(len(body)) + body
        self.sock.sendall(packet)

    def publish(self, topic: str, payload: str, retain: bool = True) -> None:
        if not self.sock:
            raise ConnectionError("Нет подключения к MQTT")
        header_byte = 0x31 if retain else 0x30  # QoS 0 + опциональный флаг RETAIN
        body = _enc_str(topic) + str(payload).encode("utf-8")
        packet = bytes([header_byte]) + _encode_rem_len(len(body)) + body
        self.sock.sendall(packet)

    def poll_incoming(self) -> list[tuple[str, str]]:
        if not self.sock:
            return []
        if time.monotonic() - self.last_ping >= 25.0:
            self.sock.sendall(b"\xC0\x00")  # PINGREQ
            self.last_ping = time.monotonic()

        messages = []
        for _ in range(10):
            pkt = self._read_packet(timeout=0.12)
            if pkt is None:
                break
            pkt_type, payload = pkt
            if (pkt_type & 0xF0) == 0x30 and len(payload) >= 2:
                t_len = struct.unpack("!H", payload[:2])[0]
                topic = payload[2:2 + t_len].decode("utf-8", errors="replace")
                qos = (pkt_type >> 1) & 0x03
                offset = 2 + t_len + (2 if qos > 0 else 0)
                body_str = payload[offset:].decode("utf-8", errors="replace").strip()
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
