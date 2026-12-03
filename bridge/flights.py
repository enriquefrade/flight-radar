"""Finds flights near a location (adsb.fi, Flightradar24 API or simulated), and today's weather
where this computer's IP address is located. Standard library only."""

import json
import math
import random
import time
import unicodedata
import urllib.error
import urllib.parse
import urllib.request

FR24_URL = "https://fr24api.flightradar24.com/api/live/flight-positions/full"
ADSBFI_URL = "https://opendata.adsb.fi/api/v3/lat/%.4f/lon/%.4f/dist/%d"
ADSBDB_URL = "https://api.adsbdb.com/v0/callsign/"
IPAPI_URL = "https://ipapi.co/json/"
OPEN_METEO_URL = "https://api.open-meteo.com/v1/forecast"
KM_PER_DEG = 111.195
KM_PER_NM = 1.852
ROUTE_LOOKUPS_PER_POLL = 10
MAX_ROUTES = 1000


class SourceError(Exception):
    def __init__(self, message, retry_after=0):
        super().__init__(message)
        self.retry_after = retry_after


def distance_km(lat1, lon1, lat2, lon2):
    p1, p2 = math.radians(lat1), math.radians(lat2)
    a = (math.sin((p2 - p1) / 2) ** 2
         + math.cos(p1) * math.cos(p2) * math.sin(math.radians(lon2 - lon1) / 2) ** 2)
    return 2 * 6371.0 * math.asin(math.sqrt(min(1.0, a)))


def bounds(lat, lon, radius_km):
    """north,south,west,east around a point, rounded outwards to the API's 3 decimals."""
    dlat = radius_km / KM_PER_DEG
    dlon = min(180.0, dlat / max(0.01, math.cos(math.radians(lat))))
    up = lambda v: math.ceil(v * 1000) / 1000
    down = lambda v: math.floor(v * 1000) / 1000
    wrap = lambda v: v if -180 <= v <= 180 else (v + 180) % 360 - 180
    return "%.3f,%.3f,%.3f,%.3f" % (up(min(90, lat + dlat)), down(max(-90, lat - dlat)),
                                    wrap(down(lon - dlon)), wrap(up(lon + dlon)))


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args):
        return None  # never forward the token to another address


_opener = urllib.request.build_opener(_NoRedirect)


def _fetch_json(req, name, reasons={}):
    try:
        with _opener.open(req, timeout=20) as res:
            return json.load(res)
    except urllib.error.HTTPError as e:
        reason = {429: "API rate limit reached", **reasons}.get(e.code)
        retry = e.headers.get("Retry-After", "") if e.headers else ""
        raise SourceError(reason or "API error HTTP %d" % e.code,
                          int(retry) if retry.isdigit() else 0)
    except (OSError, ValueError):
        raise SourceError("Cannot reach " + name)


def fetch_fr24(cfg):
    if not cfg["token"]:
        raise SourceError("No API token: set it on the config page")
    query = urllib.parse.urlencode(
        {"bounds": bounds(cfg["lat"], cfg["lon"], cfg["radius_km"]), "limit": 20})
    req = urllib.request.Request(FR24_URL + "?" + query, headers={
        "Authorization": "Bearer " + cfg["token"],
        "Accept": "application/json",
        "Accept-Version": "v1",
        "User-Agent": "python-client/1.0",
    })
    data = _fetch_json(req, "the Flightradar24 API", {
        401: "API token rejected", 402: "API credits used up or not in plan"})
    rows = data.get("data") if isinstance(data, dict) else data
    if not isinstance(rows, list):
        raise SourceError("Unexpected API response")
    return [r for r in rows if isinstance(r, dict)]


_routes = {}  # callsign -> (origin, destination), or None if unknown; kept in memory only


def lookup_route(callsign):
    """(origin, destination) or None. adsbdb matches by callsign only, so routes can be wrong."""
    req = urllib.request.Request(ADSBDB_URL + urllib.parse.quote(callsign, safe=""), headers={
        "Accept": "application/json", "User-Agent": "python-client/1.0"})
    try:
        with _opener.open(req, timeout=5) as res:
            data = json.load(res)
    except urllib.error.HTTPError as e:
        if 400 <= e.code < 500 and e.code != 429:
            return None  # unknown or unusual callsign
        raise
    try:
        route = data["response"]["flightroute"]
        return tuple(route[end].get("iata_code") or route[end].get("icao_code")
                     for end in ("origin", "destination"))
    except (KeyError, TypeError, AttributeError):
        return None


def add_routes(rows):
    """Fills in routes, nearest first, a few lookups per poll. Failures are retried next poll."""
    budget = ROUTE_LOOKUPS_PER_POLL
    for r in rows:
        callsign = r["flight"]
        if not callsign.isalnum():
            continue
        if callsign not in _routes:
            if budget == 0:
                continue
            budget -= 1
            try:
                route = lookup_route(callsign)
            except (OSError, ValueError):
                budget = 0  # adsbdb is unavailable or limiting: cached routes only
                continue
            if len(_routes) >= MAX_ROUTES:
                _routes.clear()
            _routes[callsign] = route
        if _routes[callsign]:
            r["orig_iata"], r["dest_iata"] = _routes[callsign]


def fetch_adsbfi(cfg):
    nm = math.ceil(cfg["radius_km"] / KM_PER_NM)
    req = urllib.request.Request(ADSBFI_URL % (cfg["lat"], cfg["lon"], nm), headers={
        "Accept": "application/json", "User-Agent": "python-client/1.0"})
    data = _fetch_json(req, "adsb.fi")
    aircraft = data.get("ac") if isinstance(data, dict) else None
    if not isinstance(aircraft, list):
        raise SourceError("Unexpected API response")
    rows = []
    for a in aircraft:
        try:
            lat, lon = float(a["lat"]), float(a["lon"])
            km = distance_km(cfg["lat"], cfg["lon"], lat, lon)
            alt = a.get("alt_baro", a.get("alt_geom"))
            alt = 0 if alt == "ground" else int(alt or 0)
            speed = int(a.get("gs") or 0)
            callsign = str(a.get("flight") or "").strip()
            # The callsign keeps an aircraft's later flights apart; 15 characters at most.
            fid = "%s-%s" % (a["hex"], callsign)
        except (AttributeError, KeyError, TypeError, ValueError):
            continue
        if alt > 0 and km <= cfg["radius_km"]:
            rows.append((km, {"fr24_id": fid, "flight": callsign, "reg": a.get("r"),
                              "type": a.get("t"), "alt": alt, "gspeed": speed,
                              "lat": lat, "lon": lon}))
    rows = [r for _, r in sorted(rows, key=lambda x: x[0])]
    add_routes(rows)
    return rows


# WMO weather codes, as used by Open-Meteo: each entry covers codes up to the next one.
WEATHER = [(0, "clear"), (1, "mostly clear"), (2, "partly cloudy"), (3, "overcast"), (45, "fog"),
           (51, "drizzle"), (56, "freezing drizzle"), (61, "rain"), (66, "freezing rain"),
           (71, "snow"), (80, "showers"), (85, "snow showers"), (95, "thunderstorm")]


def describe_weather(code):
    return [text for start, text in WEATHER if start <= code][-1]


def _get(url, name):
    return _fetch_json(urllib.request.Request(url, headers={
        "Accept": "application/json", "User-Agent": "python-client/1.0"}), name)


def locate_ip():
    """(city, lat, lon) of this computer's public IP address, from ipapi.co."""
    data = _get(IPAPI_URL, "ipapi.co")
    try:
        return clean(data.get("city"), "Here")[:20], float(data["latitude"]), float(data["longitude"])
    except (AttributeError, KeyError, TypeError, ValueError):
        raise SourceError("Unexpected location response")


def weather_line(place):
    """Today's weather from Open-Meteo, as a firmware serial line."""
    city, lat, lon = place
    query = urllib.parse.urlencode({
        "latitude": "%.2f" % lat, "longitude": "%.2f" % lon, "timezone": "auto", "forecast_days": 1,
        "current": "temperature_2m", "daily": "weather_code,temperature_2m_max,temperature_2m_min"})
    data = _get(OPEN_METEO_URL + "?" + query, "Open-Meteo")
    try:
        day = data["daily"]
        return "weather %s|%d|%s|%d|%d" % (
            city, round(data["current"]["temperature_2m"]), describe_weather(int(day["weather_code"][0])),
            round(day["temperature_2m_min"][0]), round(day["temperature_2m_max"][0]))
    except (KeyError, IndexError, TypeError, ValueError):
        raise SourceError("Unexpected weather response")


AIRLINES = ["SIM1", "SIM2", "SIM3", "SIM4"]
AIRPORTS = ["MAD", "LHR", "CDG", "FRA", "AMS", "LIS", "FCO", "JFK"]
TYPES = ["A320", "B738", "A359", "B77W", "E190"]
SPAWN_S = 40


def fetch_sim(cfg, elapsed):
    """Invented flights crossing the area in straight lines, one every SPAWN_S seconds."""
    r, speed = cfg["radius_km"], 0.23  # km/s
    half = 1.2 * r + 2
    rows = []
    for k in range(max(0, int((elapsed - 2 * half / speed) // SPAWN_S)), int(elapsed // SPAWN_S) + 1):
        along = (elapsed - k * SPAWN_S) * speed - half
        if abs(along) > half:
            continue
        rng = random.Random(k)
        heading = rng.uniform(0, 2 * math.pi)
        offset = rng.uniform(-0.7, 0.7) * r
        north = along * math.cos(heading) - offset * math.sin(heading)
        east = along * math.sin(heading) + offset * math.cos(heading)
        orig, dest = rng.sample(AIRPORTS, 2)
        rows.append({
            "fr24_id": "sim%d" % k, "flight": "%s%02d" % (rng.choice(AIRLINES), k % 100),
            "type": rng.choice(TYPES), "orig_iata": orig, "dest_iata": dest,
            "alt": rng.randrange(8000, 39000, 500), "gspeed": 447,
            "lat": cfg["lat"] + north / KM_PER_DEG,
            "lon": cfg["lon"] + east / (KM_PER_DEG * max(0.01, math.cos(math.radians(cfg["lat"])))),
        })
    return rows


def clean(value, default="-"):
    """Plain ASCII without the '|' separator or control characters."""
    text = unicodedata.normalize("NFKD", str(value or "")).encode("ascii", "ignore").decode()
    text = "".join(c for c in text if c.isprintable() and c != "|").strip()
    return text or default


class Tracker:
    """Turns polled positions into firmware serial lines."""

    def __init__(self):
        self.near = set()

    def poll_lines(self, rows, cfg, now=None):
        found = []
        for r in rows:
            try:
                alt, speed = int(r.get("alt") or 0), int(r.get("gspeed") or 0)
                km = distance_km(cfg["lat"], cfg["lon"], float(r["lat"]), float(r["lon"]))
            except (KeyError, TypeError, ValueError):
                continue
            fid = clean(r.get("fr24_id"), "")[:15]
            if not fid or alt <= 0 or km > cfg["radius_km"]:  # alt 0: on the ground
                continue
            found.append((km, fid, alt, speed, r))
        found.sort(key=lambda f: -f[0])  # when several arrive together, the closest ends on top

        stamp = time.strftime("%H:%M", time.localtime(now))
        lines = ["begin"]
        for km, fid, alt, speed, r in found:
            # Only a newly near flight is a "pass". Otherwise a flight pushed out of the last 3
            # while still near would be added again on every poll.
            verb = "upd" if fid in self.near else "pass"
            name = clean(r.get("flight") or r.get("callsign") or r.get("reg"))
            lines.append("%s %s|%s|%s|%s|%s|%d|%d|%.1f|%s" % (
                verb, fid, name[:11], clean(r.get("type"))[:7], clean(r.get("orig_iata"), "?")[:5],
                clean(r.get("dest_iata"), "?")[:5], alt, speed, km, stamp))
        self.near = {f[1] for f in found}
        return lines + ["end"]
