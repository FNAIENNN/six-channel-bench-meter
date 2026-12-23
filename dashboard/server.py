"""Local dashboard with Wi-Fi telemetry and one-time USB Wi-Fi provisioning."""

import argparse
import json
import math
import os
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import queue
import socket
import threading
import time

import serial
from serial.tools import list_ports


ROOT = Path(__file__).resolve().parent
# Set METER_DEVICE_ID to accept readings from one board only. Empty accepts any meter.
DEVICE_SERIAL = os.environ.get("METER_DEVICE_ID", "")
TELEMETRY_PORT = 37655
lock = threading.Lock()
state = {
    "port": None, "serial_open": False, "setup_ready": False, "wifi_connected": False,
    "configured": False, "device_ip": None, "transport": "wifi",
    "setup_message": "Connect USB once to configure Wi-Fi",
    "message": "Waiting for Wi-Fi readings", "frame": None,
}
received_at = 0.0
CHANNEL_LABELS = ("R", "Y", "B", "G", "IR", "IY")
CHANNEL_KINDS = ("voltage",) * 4 + ("current",) * 2
frames = [None] * 6
channel_received_at = [0.0] * 6
packet_sizes = [0] * 6
stop = threading.Event()
configurations = queue.Queue(maxsize=1)


def valid_frame(frame):
    if not isinstance(frame, dict):
        return False
    version = frame.get("firmware")
    channel = frame.get("channel")
    if type(channel) is not int or channel not in range(6):
        return False
    if version == "r-channel-wifi-v2":
        if channel != 0:
            return False
    elif version == "four-voltage-wifi-v3":
        if channel >= 4 or frame.get("label") != CHANNEL_LABELS[channel] or frame.get("active_channels") != 4:
            return False
    elif version == "meter-4v2i-wifi-v4":
        if (frame.get("label") != CHANNEL_LABELS[channel] or frame.get("active_channels") != 6
                or frame.get("measurement") != CHANNEL_KINDS[channel]):
            return False
    else:
        return False
    if version in ("four-voltage-wifi-v3", "meter-4v2i-wifi-v4"):
        offset = frame.get("mean_scan_offset_us")
        if type(offset) is not int or offset < 0:
            return False
        if frame.get("interval_us") != 500 or frame.get("wave_interval_us") != 1000:
            return False
    if DEVICE_SERIAL and frame.get("device") != DEVICE_SERIAL:
        return False
    for key in ("seq", "uptime_ms", "mean", "rms_counts", "min", "max", "duration_us",
                "samples", "late_samples", "overruns", "wave_interval_us"):
        value = frame.get(key)
        if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
            return False
    for key in ("seq", "uptime_ms", "late_samples", "overruns"):
        if type(frame[key]) is not int or frame[key] < 0:
            return False
    wave = frame.get("wave")
    return (frame["samples"] == 400
            and 0 <= frame["min"] <= frame["mean"] <= frame["max"] <= 4095
            and 0 <= frame["rms_counts"] <= 4095
            and frame["duration_us"] > 0 and frame["wave_interval_us"] > 0
            and isinstance(wave, list) and len(wave) == 200
            and all(type(value) is int and 0 <= value <= 4095 for value in wave))


def find_port(explicit_port):
    if explicit_port:
        return explicit_port
    ports = list(list_ports.comports())
    for port in ports:
        if DEVICE_SERIAL and port.serial_number == DEVICE_SERIAL:
            return port.device
    matches = [port.device for port in ports if port.vid == 0x303A and port.pid == 0x1001]
    return matches[0] if len(matches) == 1 else None


def receive_wifi(receiver):
    global received_at
    while not stop.is_set():
        try:
            packet, sender = receiver.recvfrom(8192)
        except socket.timeout:
            continue
        except OSError:
            return
        try:
            frame = json.loads(packet)
        except (ValueError, UnicodeDecodeError):
            continue
        if not valid_frame(frame):
            continue
        with lock:
            received_at = time.monotonic()
            channel = frame["channel"]
            frames[channel] = frame
            channel_received_at[channel] = received_at
            packet_sizes[channel] = len(packet)
            state.update(frame=frames[0], device_ip=sender[0], configured=True,
                         wifi_connected=True, message="Receiving voltage and current channels over Wi-Fi",
                         setup_message="Wi-Fi readings are arriving")


def read_serial(explicit_port):
    while not stop.is_set():
        port = find_port(explicit_port)
        if port is None:
            with lock:
                state.update(port=None, serial_open=False, setup_ready=False)
            stop.wait(1)
            continue
        try:
            connection = serial.Serial(port=None, baudrate=115200, timeout=.25, exclusive=True)
            connection.port = port
            connection.dtr = True
            connection.rts = False
            with connection:
                with lock:
                    state.update(port=port, serial_open=True, setup_ready=False)
                last_target = None
                while not stop.is_set():
                    try:
                        command = configurations.get_nowait()
                    except queue.Empty:
                        command = None
                    if command is not None:
                        connection.write(command)
                        connection.flush()
                    try:
                        status = json.loads(connection.readline(8192))
                    except (ValueError, UnicodeDecodeError):
                        continue
                    if not isinstance(status, dict):
                        continue
                    if status.get("kind") == "wifi-config":
                        with lock:
                            state["setup_message"] = (
                                "Saved on ESP32; joining Wi-Fi…"
                                if status.get("ok") else "Could not save settings. Check the network details.")
                    elif status.get("kind") == "wifi-status" and DEVICE_SERIAL in ("", status.get("device")):
                        connected = status.get("connected") is True
                        configured = status.get("configured") is True
                        with lock:
                            state.update(configured=configured, wifi_connected=connected, setup_ready=True)
                            if connected:
                                state["device_ip"] = status.get("ip")
                                state["rssi"] = status.get("rssi")
                                state["setup_message"] = "ESP32 joined Wi-Fi"
                                if state["frame"] is None:
                                    state["message"] = "Wi-Fi joined; waiting for measurement packets"
                            elif configured:
                                state["setup_message"] = "Trying to join Wi-Fi. Check 2.4 GHz availability and password."
                                state["message"] = "Waiting for the ESP32 Wi-Fi connection"
                            else:
                                state["setup_message"] = "Enter your 2.4 GHz Wi-Fi details below"
                        if connected:
                            # Choose the laptop interface that reaches this board;
                            # directed UDP also works when routers filter broadcasts.
                            try:
                                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
                                    route.connect((status["ip"], TELEMETRY_PORT))
                                    target = route.getsockname()[0]
                                if target != last_target:
                                    connection.write(f"NETTARGET {target}\n".encode())
                                    connection.flush()
                                    last_target = target
                            except (OSError, KeyError, TypeError):
                                pass
        except (OSError, serial.SerialException):
            with lock:
                state.update(serial_open=False, setup_ready=False)
            stop.wait(1)


class Handler(BaseHTTPRequestHandler):
    def send_body(self, status, payload, content_type="application/json"):
        body = json.dumps(payload, allow_nan=False).encode() if content_type == "application/json" else payload
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def do_GET(self):
        route = self.path.split("?", 1)[0]
        if route == "/api/state":
            with lock:
                payload = dict(state)
                age = time.monotonic() - received_at if received_at else None
                payload.update(age_seconds=age, live=age is not None and age < 2)
                payload["channels"] = []
                for index, label in enumerate(CHANNEL_LABELS):
                    channel_age = (time.monotonic() - channel_received_at[index]
                                   if channel_received_at[index] else None)
                    payload["channels"].append({
                        "channel": index, "label": label, "measurement": CHANNEL_KINDS[index],
                        "frame": frames[index],
                        "age_seconds": channel_age,
                        "live": channel_age is not None and channel_age < 2,
                        "packet_bytes": packet_sizes[index],
                    })
            self.send_body(200, payload)
        elif route in ("/", "/index.html"):
            self.send_body(200, (ROOT / "index.html").read_bytes(), "text/html; charset=utf-8")
        elif route == "/favicon.ico":
            self.send_response(204)
            self.end_headers()
        else:
            self.send_error(404)

    def do_POST(self):
        if self.path != "/api/wifi":
            self.send_error(404)
            return
        # Credentials are accepted only from the same-origin loopback dashboard.
        origin = self.headers.get("Origin", "")
        if origin != f"http://{self.headers.get('Host', '')}" or self.headers.get("Content-Type") != "application/json":
            self.send_body(403, {"error": "Use the local dashboard Wi-Fi form."})
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= 2048:
                raise ValueError("Invalid request size")
            details = json.loads(self.rfile.read(length))
            ssid, password = details["ssid"], details["password"]
            if not isinstance(ssid, str) or not isinstance(password, str):
                raise ValueError("Invalid network details")
            name_bytes, password_bytes = ssid.encode(), password.encode()
            if not 1 <= len(name_bytes) <= 32 or b"\0" in name_bytes:
                raise ValueError("Network name must contain 1–32 UTF-8 bytes.")
            if (password_bytes and not 8 <= len(password_bytes) <= 63) or b"\0" in password_bytes:
                raise ValueError("Password must contain 8–63 UTF-8 bytes, or be empty for an open network.")
        except (KeyError, TypeError, ValueError, UnicodeError):
            self.send_body(400, {"error": "Check the Wi-Fi name and password length."})
            return
        with lock:
            if not state["setup_ready"]:
                self.send_body(409, {"error": "Connect USB and wait for the Wi-Fi firmware to start before sending settings."})
                return
            try:
                command = f"NETCONFIG {name_bytes.hex()}:{password_bytes.hex()}\n".encode()
                configurations.put_nowait(command)
            except queue.Full:
                self.send_body(409, {"error": "A configuration request is already pending."})
                return
            state["setup_message"] = "Sending Wi-Fi settings to ESP32…"
        self.send_body(202, {"message": "Settings queued. The ESP32 will save them and join Wi-Fi."})

    def log_message(self, *_):
        pass


class IPv6Server(ThreadingHTTPServer):
    address_family = socket.AF_INET6


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--serial-port", help="Optional fixed USB device for Wi-Fi setup")
    parser.add_argument("--port", type=int, default=8767)
    args = parser.parse_args()
    receiver = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    receiver.bind(("0.0.0.0", TELEMETRY_PORT))
    receiver.settimeout(.5)
    server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    ipv6_server = IPv6Server(("::1", args.port), Handler)
    threads = [
        threading.Thread(target=read_serial, args=(args.serial_port,), daemon=True),
        threading.Thread(target=receive_wifi, args=(receiver,), daemon=True),
        threading.Thread(target=ipv6_server.serve_forever, daemon=True),
    ]
    for thread in threads:
        thread.start()
    print(f"Voltage/current Wi-Fi dashboard: http://localhost:{args.port}", flush=True)
    print(f"Waiting for ESP32 Wi-Fi measurements on UDP {TELEMETRY_PORT}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        stop.set()
        receiver.close()
        ipv6_server.shutdown()
        ipv6_server.server_close()
        server.server_close()
        for thread in threads:
            thread.join(timeout=3)


if __name__ == "__main__":
    main()
