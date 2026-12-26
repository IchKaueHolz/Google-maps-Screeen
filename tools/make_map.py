#!/usr/bin/env python3
"""
Erzeugt einmalig das dunkle Kartenhintergrundbild fuer den CYD und schreibt include/map_bg.h.

Ablauf:
  1. liest ORIGIN_ADDR / DEST_ADDR aus src/main.cpp und GOOGLE_API_KEY aus include/secrets.h
  2. holt die Routen (1 Routes-API-Anfrage) und berechnet daraus den Kartenausschnitt
  3. holt 1 Static-Maps-Bild (dunkler Stil, ohne Beschriftung)
  4. konvertiert es nach RGB565 und schreibt include/map_bg.h (inkl. Zoom/Zentrum fuer die Projektion)

Aufruf:  python3 tools/make_map.py        (Pillow noetig: pip install pillow)
Danach neu bauen/flashen. Bei neuen Adressen das Skript erneut ausfuehren.
"""
import io, json, math, re, sys, urllib.parse, urllib.request
from pathlib import Path
from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
MAP_W, MAP_H, PAD = 226, 266, 14          # muss zu main.cpp passen (MAP_W/MAP_H/MAP_PAD)

main_src = (ROOT / "src/main.cpp").read_text(encoding="utf-8")
secrets = (ROOT / "include/secrets.h").read_text(encoding="utf-8")
origin = re.search(r'ORIGIN_ADDR\s*=\s*"([^"]+)"', main_src + secrets).group(1)
dest = re.search(r'DEST_ADDR\s*=\s*"([^"]+)"', main_src + secrets).group(1)
key = re.search(r'GOOGLE_API_KEY\s*=\s*"([^"]+)"', secrets).group(1)


def post_routes():
    body = json.dumps({
        "origin": {"address": origin}, "destination": {"address": dest},
        "travelMode": "DRIVE", "routingPreference": "TRAFFIC_AWARE",
        "computeAlternativeRoutes": True,
    }).encode()
    req = urllib.request.Request(
        "https://routes.googleapis.com/directions/v2:computeRoutes", body,
        {"Content-Type": "application/json", "X-Goog-Api-Key": key,
         "X-Goog-FieldMask": "routes.polyline.encodedPolyline"})
    return json.load(urllib.request.urlopen(req))


def decode(poly):
    pts, i, lat, lon = [], 0, 0, 0
    while i < len(poly):
        vals = []
        for _ in range(2):
            shift = result = 0
            while True:
                b = ord(poly[i]) - 63; i += 1
                result |= (b & 0x1F) << shift; shift += 5
                if b < 0x20: break
            vals.append(~(result >> 1) if result & 1 else result >> 1)
        lat += vals[0]; lon += vals[1]
        pts.append((lat * 1e-5, lon * 1e-5))
    return pts


def merc(lat, lon, z):
    s = 256 * 2 ** z
    x = s * (lon + 180) / 360
    y = s * (0.5 - math.log((1 + math.sin(math.radians(lat))) / (1 - math.sin(math.radians(lat)))) / (4 * math.pi))
    return x, y


def unmerc(x, y, z):
    s = 256 * 2 ** z
    lon = x / s * 360 - 180
    n = math.pi - 2 * math.pi * y / s
    lat = math.degrees(math.atan(math.sinh(n)))
    return lat, lon


print(f"Start: {origin}\nZiel:  {dest}")
routes = post_routes().get("routes", [])
pts = [p for r in routes for p in decode(r["polyline"]["encodedPolyline"])]
if not pts:
    sys.exit("Keine Routen erhalten")
lats = [p[0] for p in pts]; lons = [p[1] for p in pts]

zoom = 1
for z in range(18, 0, -1):
    x0, y1 = merc(min(lats), min(lons), z)
    x1, y0 = merc(max(lats), max(lons), z)
    if x1 - x0 <= MAP_W - 2 * PAD and y1 - y0 <= MAP_H - 2 * PAD:
        zoom = z; break
cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
clat, clon = unmerc(cx, cy, zoom)
# Zentrum auf 6 Stellen runden und mit genau diesen Werten projizieren
clat, clon = round(clat, 6), round(clon, 6)
print(f"Zoom {zoom}, Zentrum {clat}, {clon}")

styles = [
    "element:geometry|color:0x1b2430",
    "element:labels|visibility:off",
    "feature:administrative|visibility:off",
    "feature:poi|visibility:off",
    "feature:transit|visibility:off",
    "feature:landscape|element:geometry|color:0x16202b",
    "feature:water|element:geometry|color:0x0b1118",
    "feature:road|element:geometry|color:0x3a4a5c",
    "feature:road.highway|element:geometry|color:0x56708a",
]
q = [("center", f"{clat},{clon}"), ("zoom", zoom), ("size", f"{MAP_W}x{MAP_H}"),
     ("scale", 1), ("format", "png"), ("maptype", "roadmap"), ("key", key)]
url = "https://maps.googleapis.com/maps/api/staticmap?" + urllib.parse.urlencode(q) + \
      "".join("&style=" + urllib.parse.quote(s, safe=":|") for s in styles)
png = urllib.request.urlopen(url).read()
img = Image.open(io.BytesIO(png)).convert("RGB")
if img.size != (MAP_W, MAP_H):
    sys.exit(f"Unerwartete Bildgroesse {img.size}")
(ROOT / "tools/map_preview.png").write_bytes(png)

vals = []
for r, g, b in img.getdata():
    vals.append(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3))

out = ["#pragma once", "// Automatisch erzeugt von tools/make_map.py - nicht von Hand aendern",
       "#include <Arduino.h>",
       f"#define MAP_BG_W {MAP_W}", f"#define MAP_BG_H {MAP_H}", f"#define MAP_BG_ZOOM {zoom}",
       f"#define MAP_BG_CLAT {clat}", f"#define MAP_BG_CLON {clon}",
       "const uint16_t map_bg[] PROGMEM = {"]
for i in range(0, len(vals), 16):
    out.append("  " + ",".join(f"0x{v:04X}" for v in vals[i:i + 16]) + ",")
out.append("};")
(ROOT / "include/map_bg.h").write_text("\n".join(out) + "\n")
print("include/map_bg.h geschrieben, Vorschau: tools/map_preview.png")
