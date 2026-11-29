#!/usr/bin/env python3
"""Entwicklung (feat-001): Last auf der verschlüsselten App-API erzeugen und den Speicher der Box mitschreiben.

Öffnet N verschlüsselte Live-Kanäle (wss://<host>:8443/api/v1/ws) wie N Handys, fragt nebenbei /state ab und
liest alle 10 s /diag (freier Speicher, Tiefststand). Nur Standardbibliothek.

    PY=~/.platformio/penv/Scripts/python.exe
    $PY tools/ota.py pair --host 192.168.178.50          # einmalig, Token nach ~/.ruehrlink/bridges.json
    $PY tools/tls_last.py --host 192.168.178.50 --clients 3 --minutes 10

Das Zertifikat wird hier NICHT geprüft (Messwerkzeug) – der Fingerabdruck wird nur angezeigt.
"""
import argparse
import base64
import hashlib
import http.client
import json
import os
import socket
import ssl
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from ota import token_for  # noqa: E402

PORT = 8443


def ctx():
    c = ssl.create_default_context()
    c.check_hostname = False
    c.verify_mode = ssl.CERT_NONE
    return c


def https(host, path, token, timeout=10):
    t0 = time.perf_counter()
    c = http.client.HTTPSConnection(host, PORT, timeout=timeout, context=ctx())
    c.request("GET", "/api/v1/" + path, headers={"Authorization": f"Bearer {token}"})
    r = c.getresponse()
    body = r.read()
    c.close()
    return r.status, body, (time.perf_counter() - t0) * 1000


def fingerprint(host):
    with socket.create_connection((host, PORT), timeout=10) as s:
        with ctx().wrap_socket(s) as t:
            der = t.getpeercert(binary_form=True)
    return hashlib.sha256(der).hexdigest()


def ws_client(host, token, nr, stop, stats):
    while not stop.is_set():
        try:
            t0 = time.perf_counter()
            raw = socket.create_connection((host, PORT), timeout=15)
            s = ctx().wrap_socket(raw)
            hs_ms = (time.perf_counter() - t0) * 1000
            key = base64.b64encode(os.urandom(16)).decode()
            s.sendall((f"GET /api/v1/ws?token={token} HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\n"
                       f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
            head = b""
            while b"\r\n\r\n" not in head:
                chunk = s.recv(1024)
                if not chunk:
                    raise ConnectionError("Handshake abgebrochen")
                head += chunk
            if b" 101 " not in head.split(b"\r\n", 1)[0]:
                raise ConnectionError(head.split(b"\r\n", 1)[0].decode(errors="replace"))
            stats["handshake_ms"].append(hs_ms)
            print(f"[ws{nr}] verbunden (TLS+WS {hs_ms:.0f} ms)")
            s.settimeout(30)
            while not stop.is_set():
                data = s.recv(4096)
                if not data:
                    raise ConnectionError("geschlossen")
                stats["bytes"][nr] += len(data)
        except Exception as e:  # Messwerkzeug: weitermachen und zählen
            stats["errors"] += 1
            print(f"[ws{nr}] {e} – neuer Versuch in 3 s")
            time.sleep(3)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True)
    ap.add_argument("--clients", type=int, default=3)
    ap.add_argument("--minutes", type=float, default=10)
    a = ap.parse_args()
    token = token_for(a.host)

    print("Fingerabdruck:", fingerprint(a.host))
    st, body, ms = https(a.host, "info", token)
    print(f"/info über TLS: {st} in {ms:.0f} ms – {body[:120]!r}")

    stop = threading.Event()
    stats = {"handshake_ms": [], "bytes": [0] * a.clients, "errors": 0}
    for i in range(a.clients):
        threading.Thread(target=ws_client, args=(a.host, token, i, stop, stats), daemon=True).start()
        time.sleep(1)

    end = time.time() + a.minutes * 60
    tiefst = None
    while time.time() < end:
        try:
            https(a.host, "state", token)
            st, body, ms = https(a.host, "diag", token)
            heap = json.loads(body).get("heap", {}) if st == 200 else {}
            mi = heap.get("internalMinFree")
            if mi is not None:
                tiefst = mi if tiefst is None else min(tiefst, mi)
            print(f"{time.strftime('%H:%M:%S')} frei {heap.get('internalFree', '?')} B, Tiefststand "
                  f"{mi} B, größter Block {heap.get('largestBlock', '?')} B, /diag {ms:.0f} ms")
        except Exception as e:
            stats["errors"] += 1
            print("diag:", e)
        time.sleep(10)
    stop.set()
    hs = stats["handshake_ms"]
    print("\n=== Ergebnis ===")
    print(f"Clients {a.clients}, Tiefststand intern {tiefst} B ({(tiefst or 0) / 1024:.1f} KB)")
    if hs:
        print(f"Handshake TLS+WS: min {min(hs):.0f} ms, max {max(hs):.0f} ms, n={len(hs)}")
    print(f"Fehler/Neuverbindungen: {stats['errors']}, empfangene Bytes je Kanal: {stats['bytes']}")


if __name__ == "__main__":
    main()
