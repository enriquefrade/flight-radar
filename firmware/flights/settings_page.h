// Settings page served by the board on port 80.
#pragma once

static const char kSettingsPage[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Flight board settings</title>
<style>body{margin:0;font:15px -apple-system,Helvetica,Arial,sans-serif;background:#0f1420;color:#e6edf7}main{max-width:420px;margin:24px auto;padding:0 16px}a{color:#4cc2ff}label{display:block;margin:14px 0 4px}input,select,button{width:100%;box-sizing:border-box;font:inherit;padding:8px;border-radius:6px;border:1px solid #33415c;background:#182032;color:inherit}button{margin-top:18px;background:#4cc2ff;color:#06121f;cursor:pointer}small{color:#8a97ad}</style></head>
<body><main><h2>Flight board</h2>
<form id="f">
<label for="place">Place name</label><input id="place" maxlength="24">
<label for="lat">Latitude</label><input id="lat" type="number" step="any" min="-90" max="90" required>
<label for="lon">Longitude</label><input id="lon" type="number" step="any" min="-180" max="180" required>
<label for="radius_km">Passing within (km)</label><input id="radius_km" type="number" step="any" min="0.5" max="100" required>
<label for="poll_s">Check every (seconds)</label><input id="poll_s" type="number" min="10" max="3600" required>
<label for="colors">Colors</label>
<select id="colors"><option value="light">Dark text on light</option><option value="dark">Light text on dark</option></select>
<button>Save</button> <p id="out" role="status"></p>
</form>
<p><small>Flight data: <a href="https://adsb.fi" target="_blank" rel="noopener">adsb.fi</a>, personal non-commercial use. Routes: <a href="https://www.adsbdb.com" target="_blank" rel="noopener">adsbdb</a>, matched by callsign, can be wrong.</small></p></main>
<script>
const $ = id => document.getElementById(id), keys = ['place', 'lat', 'lon', 'radius_km', 'poll_s', 'colors'];
async function load() {
  const c = await (await fetch('config', {cache: 'no-store'})).json();
  keys.forEach(k => $(k).value = c[k] ?? '');
}
$('f').onsubmit = async e => {
  e.preventDefault();
  const body = {};
  keys.forEach(k => body[k] = $(k).value);
  try {
    const r = await fetch('config', {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)});
    $('out').textContent = r.ok ? 'Saved.' : 'Not saved: ' + await r.text();
    if (r.ok) await load();
  } catch (err) { $('out').textContent = 'Not saved: ' + err.message; }
};
load();
</script></body></html>
)HTML";
