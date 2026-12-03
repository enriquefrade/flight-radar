#!/usr/bin/env python3
"""Runs flights_emu, feeds it flights, and serves two pages:

  board page   http://127.0.0.1:8090/   the emulated screen (this computer only)
  config page  http://<LAN address>:8091/   all settings (local network)

Reuses the esp-synth emulator's server.py for the emulator process and frame streaming.
"""

import argparse
import ipaddress
import json
import os
import signal
import socket
import subprocess
import sys
import threading
import time
from http.server import ThreadingHTTPServer
from urllib.parse import urlsplit

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
ESP_SYNTH = os.environ.get("ESP_SYNTH") or os.path.expanduser("~/projects/esp-synth")
sys.dont_write_bytecode = True  # leave the esp-synth folder untouched
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ESP_SYNTH, "emulator"))

import server as synth_server  # noqa: E402
import flights  # noqa: E402

CONFIG_PATH = os.path.join(ROOT, "config.json")
DEFAULTS = {"place": "Home", "lat": None, "lon": None, "radius_km": 10.0,
            "poll_s": 60, "source": "sim", "token": "", "colors": "light"}
SIM_POLL_S = 2
WEATHER_S = 30 * 60
LOCATE_S = 6 * 3600
SOURCES = {"sim": "SIM", "adsbfi": "adsb.fi", "fr24": "FR24"}  # header labels, 7 characters at most


def validate(new, old):
    """Returns a full config from a submitted one, or raises ValueError."""
    if not isinstance(new, dict):
        raise ValueError("Expected a JSON object")
    cfg = dict(old)
    for key, lo, hi, label in (("lat", -90, 90, "Latitude"), ("lon", -180, 180, "Longitude"),
                               ("radius_km", 0.5, 100, "Radius"),
                               ("poll_s", 10, 3600, "Poll interval")):
        if key not in new:
            continue
        try:
            value = float(new[key])
        except (TypeError, ValueError):
            raise ValueError("%s must be a number" % label)
        if not lo <= value <= hi:
            raise ValueError("%s must be between %g and %g" % (label, lo, hi))
        cfg[key] = int(value) if key == "poll_s" else value
    if "place" in new:
        cfg["place"] = flights.clean(new["place"], "Home")[:24]
    if "source" in new:
        if new["source"] not in SOURCES:
            raise ValueError("Unknown source")
        cfg["source"] = new["source"]
    if "colors" in new:
        if new["colors"] not in ("light", "dark"):
            raise ValueError("Colors must be light or dark")
        cfg["colors"] = new["colors"]
    if new.get("clear_token"):
        cfg["token"] = ""
    elif new.get("token"):  # empty keeps the stored token
        token = str(new["token"]).strip()
        if not token.isascii() or not token.isprintable() or " " in token:
            raise ValueError("Token has invalid characters")
        cfg["token"] = token
    return cfg


class Store:
    def __init__(self, path=CONFIG_PATH):
        self.path = path
        self.lock = threading.Lock()
        self.changed = threading.Event()
        self.cfg = dict(DEFAULTS)
        if os.path.exists(path):
            with open(path) as f:
                saved = json.load(f)
            self.cfg = validate({k: v for k, v in saved.items() if v is not None}, self.cfg)

    def get(self):
        with self.lock:
            return dict(self.cfg)

    def update(self, new):
        with self.lock:
            cfg = validate(new, self.cfg)
            tmp = self.path + ".tmp"
            with open(os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "w") as f:
                json.dump(cfg, f, indent=2)
            os.replace(tmp, self.path)
            self.cfg = cfg
        self.changed.set()

    def public(self):
        cfg = self.get()
        cfg["has_token"] = bool(cfg.pop("token"))  # the token never leaves this process
        return cfg


def poll_loop(emu, store, config_url):
    tracker, area, start = flights.Tracker(), None, time.monotonic()
    while not emu.exited.is_set():
        store.changed.clear()
        cfg = store.get()
        wait = cfg["poll_s"]
        try:
            new_area = (cfg["lat"], cfg["lon"], cfg["radius_km"], cfg["source"])
            if new_area != area:
                area, tracker, start = new_area, flights.Tracker(), time.monotonic()
                emu.write_serial(["clear"])
            emu.write_serial(["colors " + cfg["colors"], "addr " + config_url])
            emu.write_serial(["info %s|%g|%s" % (cfg["place"], cfg["radius_km"],
                                                SOURCES[cfg["source"]])])
            if cfg["lat"] is None or cfg["lon"] is None:
                emu.write_serial(["msg Set location: press KEY for the address"])
                store.changed.wait()
                continue
            try:
                if cfg["source"] == "sim":
                    wait = SIM_POLL_S
                    rows = flights.fetch_sim(cfg, time.monotonic() - start)
                elif cfg["source"] == "adsbfi":
                    rows = flights.fetch_adsbfi(cfg)
                else:
                    rows = flights.fetch_fr24(cfg)
            except flights.SourceError as e:
                wait = max(wait, e.retry_after)
                emu.write_serial(["begin", "msg " + str(e), "end"])
            else:
                if not store.changed.is_set():  # settings changed meanwhile: drop stale rows
                    emu.write_serial(tracker.poll_lines(rows, cfg) + ["msg"])  # footer: weather
        except OSError:
            return  # emulator ended
        store.changed.wait(wait)


def weather_loop(emu):
    """Today's weather where this computer's IP address is, for the footer."""
    place, located = None, 0
    while not emu.exited.is_set():
        wait = WEATHER_S
        try:
            if place is None or time.monotonic() - located > LOCATE_S:
                place, located = flights.locate_ip(), time.monotonic()
            emu.write_serial([flights.weather_line(place)])
        except flights.SourceError as e:
            print("Weather: %s" % e, file=sys.stderr, flush=True)
            wait = max(300, e.retry_after)
        except OSError:
            return  # emulator ended
        emu.exited.wait(wait)


class BoardHandler(synth_server.Handler):
    def do_GET(self):
        path = urlsplit(self.path).path
        try:
            if path == "/":
                self._file(os.path.join(HERE, "board.html"))
            elif path == "/frame/events":
                self._sse(self.emu.frame_hub)
            elif path == "/info":
                self._reply(200, "application/json",
                            json.dumps({"config_url": self.server.config_url}).encode())
            else:
                self._reply(404, "text/plain", b"not found\n")
        except OSError:
            pass  # client went away

    def do_POST(self):
        """POST /hw {"key": "down" | "up"}: presses or releases the emulated KEY button."""
        try:
            if (urlsplit(self.path).path != "/hw" or not allowed_host(self.headers.get("Host"))
                    or self.headers.get("Content-Type") != "application/json"):
                self._reply(403, "text/plain", b"forbidden\n")
                return
            try:
                length = int(self.headers.get("Content-Length") or 0)
                state = json.loads(self.rfile.read(length)).get("key") if 0 < length <= 64 else None
            except (ValueError, AttributeError):
                state = None
            if state not in ("down", "up"):
                self._reply(400, "text/plain", b"expected {\"key\": \"down\" or \"up\"}\n")
                return
            self.emu.write_hw(["key " + state])
            self._reply(204)
        except OSError:
            pass

    def log_message(self, fmt, *args):
        pass


def allowed_host(header):
    """Only IP addresses and local names, so a web site cannot reach this page by DNS rebinding."""
    host = urlsplit("//" + (header or "")).hostname or ""
    if host == "localhost" or host.endswith(".local"):
        return True
    try:
        ipaddress.ip_address(host)
        return True
    except ValueError:
        return False


class ConfigHandler(BoardHandler):
    def do_GET(self):
        path = urlsplit(self.path).path
        try:
            if not allowed_host(self.headers.get("Host")):
                self._reply(403, "text/plain", b"forbidden\n")
            elif path == "/":
                self._file(os.path.join(HERE, "config.html"))
            elif path == "/config":
                self._reply(200, "application/json", json.dumps(self.server.store.public()).encode())
            else:
                self._reply(404, "text/plain", b"not found\n")
        except OSError:
            pass

    def do_POST(self):
        try:
            # Requiring JSON stops other sites' forms: browsers ask permission (CORS) first.
            if (urlsplit(self.path).path != "/config" or not allowed_host(self.headers.get("Host"))
                    or self.headers.get("Content-Type") != "application/json"):
                self._reply(403, "text/plain", b"forbidden\n")
                return
            try:
                length = int(self.headers.get("Content-Length") or 0)
                if not 0 < length <= 4096:
                    raise ValueError("Bad request size")
                self.server.store.update(json.loads(self.rfile.read(length)))
            except ValueError as e:
                self._reply(400, "text/plain; charset=utf-8", str(e).encode())
                return
            self._reply(204)
        except OSError:
            pass


def lan_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))  # documentation address; UDP connect sends nothing
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()


def _on_sigterm(signum, frame):
    raise SystemExit(0)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", default=os.path.join(ROOT, "build", "flights_emu"))
    ap.add_argument("--port", type=int, default=8090, help="board page")
    ap.add_argument("--config-port", type=int, default=8091, help="config page")
    args = ap.parse_args()

    store = Store()
    board = ThreadingHTTPServer(("127.0.0.1", args.port), BoardHandler)
    config = ThreadingHTTPServer(("0.0.0.0", args.config_port), ConfigHandler)
    board.daemon_threads = config.daemon_threads = True
    config_url = "http://%s:%d/" % (lan_ip(), args.config_port)

    frame_r, frame_w = os.pipe()
    hw_r, hw_w = os.pipe()
    proc = subprocess.Popen([os.path.abspath(args.bin), "--frame-fd", str(frame_w),
                             "--hw-fd", str(hw_r)],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, pass_fds=(frame_w, hw_r))
    os.close(frame_w)
    os.close(hw_r)
    emu = synth_server.Emulator(proc, hw_w)
    board.emu = config.emu = emu
    board.config_url, config.store = config_url, store

    for target, targs in ((synth_server.serial_reader, (emu,)),
                          (synth_server.frame_reader, (emu, frame_r)),
                          (synth_server.watcher, (emu,)),
                          (poll_loop, (emu, store, config_url)),
                          (weather_loop, (emu,)),
                          (config.serve_forever, ())):
        threading.Thread(target=target, args=targs, daemon=True).start()

    signal.signal(signal.SIGTERM, _on_sigterm)
    print("Board:  http://127.0.0.1:%d/\nConfig: %s" % (args.port, config_url), flush=True)
    try:
        board.serve_forever()
    except (KeyboardInterrupt, SystemExit):
        pass
    finally:
        config.server_close()
        board.server_close()
        synth_server.stop_child(emu, hw_w)


if __name__ == "__main__":
    main()
