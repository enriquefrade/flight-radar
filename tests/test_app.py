import json
import os
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "bridge"))
import bridge  # noqa: E402
import flights  # noqa: E402

BIN = os.path.join(ROOT, "build", "flights_emu")
CFG = {"lat": 10.0, "lon": 20.0, "radius_km": 10.0, "token": "t", "poll_s": 60}


def row(fid, lat=10.0, lon=20.0, alt=5000):
    return {"fr24_id": fid, "flight": fid.upper(), "type": "A320", "orig_iata": "AAA",
            "dest_iata": "BBB", "alt": alt, "gspeed": 300, "lat": lat, "lon": lon}


def firmware(lines):
    with tempfile.NamedTemporaryFile("w", suffix=".txt") as f:
        f.writelines("@%d %s\n" % (100 + 10 * i, s) for i, s in enumerate(lines))
        f.flush()
        return subprocess.run([BIN, "--script", f.name, "--duration", "2000"],
                              capture_output=True, text=True, check=True).stdout


def frames(lines, times, events=()):
    """Screens at the given virtual times (ms). events: (ms, hardware event) pairs."""
    with tempfile.TemporaryDirectory() as d:
        script = os.path.join(d, "s.txt")
        with open(script, "w") as f:
            f.writelines("@%d %s\n" % (100 + 10 * i, s) for i, s in enumerate(lines))
            f.writelines("@%d !%s\n" % e for e in events)
            f.writelines("@%d !frame %s\n" % (t, os.path.join(d, "%d.pbm" % t)) for t in times)
        subprocess.run([BIN, "--script", script, "--duration", str(max(times) + 100)],
                       capture_output=True, check=True)
        out = []
        for t in times:
            with open(os.path.join(d, "%d.pbm" % t), "rb") as f:
                out.append(f.read().split(b"\n", 2)[2])
        return out


def rows(frame, top, bottom):
    return frame[top * 50:bottom * 50]


class FirmwareTest(unittest.TestCase):
    def test_key_shows_the_address_for_a_while(self):
        lines = ["info Home|10|SIM", "addr http://10.0.0.1:8091/", "weather Here|8|rain|7|9"]
        before, shown, after = frames(lines, [1000, 1500, 17000],
                                      [(1200, "key down"), (1300, "key up")])
        self.assertNotEqual(rows(before, 278, 300), rows(shown, 278, 300))
        self.assertEqual(rows(before, 278, 300), rows(after, 278, 300))

    def test_second_key_press_brings_back_the_weather(self):
        lines = ["info Home|10|SIM", "addr http://10.0.0.1:8091/", "weather Here|8|rain|7|9"]
        before, shown, hidden = frames(lines, [1000, 1500, 2500],
                                       [(1200, "key down"), (1300, "key up"),
                                        (2000, "key down"), (2100, "key up")])
        self.assertNotEqual(rows(before, 278, 300), rows(shown, 278, 300))
        self.assertEqual(rows(before, 278, 300), rows(hidden, 278, 300))

    def test_plane_flies_along_the_header_only(self):
        a, b = frames(["info Home|10|SIM"], [1000, 1600])
        self.assertNotEqual(rows(a, 0, 20), rows(b, 0, 20))
        self.assertEqual(rows(a, 20, 300), rows(b, 20, 300))

    def test_plane_wanders_and_hovers(self):
        shots = frames(["info Home|10|SIM"], list(range(1000, 301000, 200)))  # 5 minutes, so it rests
        headers = [rows(f, 0, 20) for f in shots]
        moves = [a != b for a, b in zip(headers, headers[1:])]
        self.assertTrue(any(moves) and not all(moves))  # flies and hovers
        self.assertTrue(all(rows(f, 20, 300) == rows(shots[0], 20, 300) for f in shots))

    def test_battery_in_the_footer(self):
        base = ["info Home|10|SIM", "weather Here|8|rain|7|9"]
        none, half, full = frames(base, [1000]), frames(base + ["battery 50"], [1000]), \
            frames(base + ["battery 100"], [1000])
        corner = lambda f: bytes(f[y * 50 + c] for y in range(280, 300) for c in range(40, 50))
        self.assertTrue(any(corner(half[0])) and not any(corner(none[0])))
        self.assertNotEqual(corner(half[0]), corner(full[0]))
        out = firmware(["battery 101", "battery x", "battery 40", "battery"])
        self.assertEqual(out.count("ERR battery needs 0 to 100"), 2)
        self.assertIn("battery 0mV 40%", out)

    def test_room_reading_in_the_footer(self):
        long_msg = "msg " + "x" * 60  # would run under the room reading if not cut short
        base = ["info Home|10|SIM", "battery 50"]
        plain, room, crowded = (frames(base + extra, [1000])[0] for extra in
                                ([], ["room 21.5|45"], ["room 21.5|45", long_msg]))
        area = lambda f: bytes(f[y * 50 + c] for y in range(280, 300) for c in range(33, 42))
        self.assertTrue(any(area(room)) and not any(area(plain)))
        self.assertEqual(area(room), area(crowded))
        out = firmware(["room 21.5", "room x|40", "room 20|101", "room 19.5|40", "room"])
        self.assertEqual(out.count("ERR room needs"), 3)
        self.assertIn("room 19.5C 40%", out)

    def test_weather_needs_five_fields(self):
        self.assertIn("ERR weather needs 5 fields", firmware(["weather Here|8"]))

    def test_keeps_last_three_newest_first(self):
        t = flights.Tracker()
        lines = []
        for n in ("f1", "f2", "f3", "f4"):
            lines += t.poll_lines([row(n)], CFG)
        out = firmware(lines + ["list"]).splitlines()
        self.assertEqual([l.split()[1] for l in out[:3]], ["F4", "F3", "F2"])
        self.assertEqual(out[3], "count=3")
        self.assertTrue(out[0].endswith("near"))
        self.assertTrue(out[1].endswith("gone"))

    def test_four_near_at_once_does_not_churn(self):
        t = flights.Tracker()
        rows = [row("f%d" % i, lat=10 + i / 1000) for i in range(4)]
        once = t.poll_lines(rows, CFG)
        again = t.poll_lines(rows, CFG)
        self.assertEqual(firmware(once + ["list"]), firmware(once + again + ["list"]))

    def test_closest_distance_is_kept(self):
        t = flights.Tracker()
        lines = [l for lat in (10.05, 10.01, 10.08) for l in t.poll_lines([row("f1", lat)], CFG)]
        self.assertIn(" 1.1km ", firmware(lines + ["list"]))

    def test_dark_colors_invert_the_screen(self):
        def frame(lines):
            return frames(lines, [2000])[0]
        base = ["info Home|10|SIM"] + flights.Tracker().poll_lines([row("f1")], CFG, now=0)
        light, dark = frame(base), frame(["colors dark"] + base)
        below = lambda f: rows(f, 20, 300)  # the plane above wanders differently in each run
        self.assertEqual(bytes(b ^ 0xFF for b in below(light)), below(dark))
        self.assertEqual(below(frame(["colors dark", "colors light"] + base)), below(light))
        self.assertIn("ERR colors needs light or dark", firmware(["colors blue"]))

    def test_bad_lines(self):
        out = firmware(["pass a|b", "nope", "x" * 400, "clear", "list"])
        self.assertIn("ERR flight needs 9 fields", out)
        self.assertIn("ERR unknown command", out)
        self.assertIn("count=0", out)


class SourceTest(unittest.TestCase):
    def test_filters_far_and_grounded(self):
        lines = flights.Tracker().poll_lines(
            [row("far", lat=11), row("gnd", alt=0), {"fr24_id": "x"}, row("ok")], CFG)
        self.assertEqual(len(lines), 3)
        self.assertTrue(lines[1].startswith("pass ok|"))

    def test_bounds_order(self):
        n, s, w, e = map(float, flights.bounds(10, 20, 10).split(","))
        self.assertTrue(n > 10 > s and w < 20 < e)

    def test_bounds_wrap(self):
        _, _, w, e = map(float, flights.bounds(0, 179.99, 10).split(","))
        self.assertTrue(w > 179 and e < -179)

    def test_fr24_request_and_both_envelopes(self):
        for payload in ({"data": [row("a")]}, [row("a")]):
            res = mock.MagicMock()
            res.__enter__.return_value.read.return_value = json.dumps(payload)
            with mock.patch.object(flights._opener, "open", return_value=res) as op:
                self.assertEqual(flights.fetch_fr24(CFG)[0]["fr24_id"], "a")
            req = op.call_args[0][0]
            self.assertEqual(req.get_header("Authorization"), "Bearer t")
            self.assertEqual(req.get_header("Accept-version"), "v1")

    def test_adsbfi_filters_and_adds_routes(self):
        def ac(hex_, callsign, lat=10.0, alt=5000):
            return {"hex": hex_, "flight": callsign + "  ", "t": "A320", "r": "REG",
                    "alt_baro": alt, "gs": 291.7, "lat": lat, "lon": 20.0}

        feed = {"ac": [ac("aaa", "AAA1"), ac("bbb", "BBB2", alt="ground"), ac("ccc", "CCC3", lat=11),
                       ac("ddd", "DDD4", lat=10.05), {"hex": "eee"}]}
        with mock.patch.dict(flights._routes, clear=True), \
                mock.patch.object(flights, "_fetch_json", return_value=feed) as get, \
                mock.patch.object(flights, "lookup_route",
                                  side_effect=lambda c: ("MAD", "LHR") if c == "AAA1" else None) as route:
            rows = flights.fetch_adsbfi(CFG)
            flights.fetch_adsbfi(CFG)
        self.assertTrue(get.call_args[0][0].full_url.endswith("/lat/10.0000/lon/20.0000/dist/6"))
        self.assertEqual([r["flight"] for r in rows], ["AAA1", "DDD4"])
        self.assertEqual([c[0][0] for c in route.call_args_list], ["AAA1", "DDD4"])  # cached after
        lines = flights.Tracker().poll_lines(rows, CFG, now=0)
        self.assertIn("pass aaa-AAA1|AAA1|A320|MAD|LHR|5000|291|0.0|", "\n".join(lines))
        self.assertIn("pass ddd-DDD4|DDD4|A320|?|?|", "\n".join(lines))

    def test_route_outage_keeps_flights_and_retries(self):
        rows = [{"flight": "AAA1"}, {"flight": "BBB2"}]
        with mock.patch.dict(flights._routes, clear=True), \
                mock.patch.object(flights, "lookup_route", side_effect=OSError) as route:
            flights.add_routes(rows)
            self.assertEqual(route.call_count, 1)
            self.assertEqual(flights._routes, {})
        self.assertNotIn("orig_iata", rows[0])

    def test_weather_from_ip_location(self):
        replies = [{"city": "Testville", "latitude": 10.0, "longitude": 20.0},
                   {"current": {"temperature_2m": 8.4},
                    "daily": {"weather_code": [63], "temperature_2m_min": [7.4],
                              "temperature_2m_max": [9.0]}}]
        with mock.patch.object(flights, "_fetch_json", side_effect=replies) as get:
            line = flights.weather_line(flights.locate_ip())
        self.assertEqual(line, "weather Testville|8|rain|7|9")
        self.assertIn("latitude=10.00", get.call_args[0][0].full_url)
        self.assertEqual(flights.describe_weather(0), "clear")
        self.assertEqual(flights.describe_weather(99), "thunderstorm")
        with mock.patch.object(flights, "_fetch_json", return_value={"city": "X"}):
            self.assertRaises(flights.SourceError, flights.locate_ip)

    def test_sim_flights_pass_through(self):
        seen = [l for t in range(0, 300, 2)
                for l in flights.Tracker().poll_lines(flights.fetch_sim(CFG, t), CFG) if "|" in l]
        self.assertTrue(seen)


class ConfigTest(unittest.TestCase):
    def test_token_hidden_and_kept(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "c.json")
            s = bridge.Store(path)
            s.update({"token": "secret", "lat": "1", "lon": "2"})
            s.update({"token": "", "radius_km": 5})
            self.assertEqual(bridge.Store(path).get()["token"], "secret")
            self.assertNotIn("secret", json.dumps(s.public()))
            self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)

    def test_rejects_bad_values(self):
        for bad in ({"lat": 91}, {"lon": "nan"}, {"radius_km": 0}, {"source": "x"}, {"colors": "blue"}, {"token": "a\nb"}, []):
            with self.assertRaises(ValueError):
                bridge.validate(bad, bridge.DEFAULTS)

    def test_hosts(self):
        self.assertTrue(bridge.allowed_host("192.168.1.5:8091"))
        self.assertTrue(bridge.allowed_host("localhost:8091"))
        self.assertFalse(bridge.allowed_host("evil.example"))


if __name__ == "__main__":
    unittest.main()
