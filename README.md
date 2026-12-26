# ESP32 CYD Stau-Monitor (`cyd-stau`)

Eigenständiger Live-Stau-Monitor für das **Freenove 4.0" CYD (ESP32-32E, 480×320, ST7796, resistiver Touch)**(https://www.amazon.de/dp/B0GVXJV8GR?ref=fed_asin_title&th=1) auf Basis von PlatformIO und der Google Routes API. Kein Server und kein Browser-Proxy nötig: Die Übersichtskarte wird direkt auf dem ESP32 aus den API-Polylines über ein vorab erzeugtes dunkles Kartenbild gezeichnet.

| | |
|---|---|
| ![Display Esslingen → Stuttgart](docs/display-1.jpg) | ![Display Esslingen → Marnheim](docs/display-2.jpg) |

## Features

- **Statusleiste:** Titel `STAU-MONITOR`, NTP-Uhrzeit, rechts Takt bzw. `Stand HH:MM | Takt` (Zeit der letzten erfolgreichen Abfrage) oder eine Fehlermeldung.
- **Routenkarten (links):** bis zu 3 Routen mit Google-Routenname, km, Fahrzeit und Verzögerung (Grün / Orange ab 5 min / Rot ab 12 min).
- **Übersichtskarte (rechts):** dunkles Straßenkarten-Hintergrundbild, darüber alle Routen mit Tempo-Farben je Abschnitt (`speedReadingIntervals`: Grün / Orange / Rot). Hauptroute in dunkleren Tönen und oben, Alternativen heller. Alle Routen sind gleich dick. Start und Ziel sind markiert und automatisch beschriftet (Ort aus der Adresse).
- **WLAN-Konfiguration:** Touch-Menü mit Netzwerk-Scan (Top 5) und On-Screen-Tastatur (3 Ebenen). Aufruf per Tipp auf `STAU-MONITOR` oder automatisch, wenn kein WLAN gespeichert ist.
- **Touch-Kalibrierung:** beim ersten Start vier Ecken antippen, Werte liegen im NVS. Neu kalibrieren: beim Einschalten den Bildschirm berührt halten.
- **Tipp auf den Hauptbildschirm:** Sofort-Aktualisierung (30 s Cooldown).

## Hardware (`FNK0114S_4P0`)

| Funktion | Pin |
|---|---|
| Display `MOSI` / `MISO` / `SCLK` | 13 / 12 / 14 |
| Display `DC` / `CS` | 2 / 15 |
| Backlight `BL` (HIGH = an) | 27 |
| Touch (XPT2046 am Display-SPI) `TOUCH_CS` | 33 |
| RGB-LED `R` / `G` / `B` | 22 / 16 / 17 |
| SD-Karte `CMD` / `CLK` / `D0` / `CS` | 23 / 18 / 19 / 5 |

Display: `ST7796_DRIVER`, 320×480, im Querformat (`setRotation(1)`) 480×320, `SPI_FREQUENCY=27000000`.

## Software-Stack

- PlatformIO (Arduino / ESP32)
- Libraries: `bodmer/TFT_eSPI`, `bblanchon/ArduinoJson` (v7)
- Speicher: `Preferences` (NVS) für WLAN-Zugangsdaten und Touch-Kalibrierung
- Zeit: NTP (`pool.ntp.org`, `CET-1CEST,M3.5.0,M10.5.0/3`)

## Einrichtung

1. **Geheimnisse anlegen:** `include/secrets.h.example` nach `include/secrets.h` kopieren und ausfüllen. Die Datei steht in `.gitignore`.
   ```cpp
   const char* GOOGLE_API_KEY = "…";
   const char* ORIGIN_ADDR    = "Straße Nr, PLZ Ort";
   const char* DEST_ADDR      = "Straße Nr, PLZ Ort";
   ```
2. **Kartenhintergrund erzeugen** (einmalig, und nach jeder Änderung von Start/Ziel):
   ```bash
   pip install pillow
   python3 tools/make_map.py
   ```
   Das Skript holt die Routen (1 Routes-Anfrage), berechnet den Ausschnitt, holt ein dunkles Bild der Static Maps API (1 Anfrage) und schreibt `include/map_bg.h` (RGB565 im Flash). Vorschau: `tools/map_preview.png`. Ohne `map_bg.h` zeichnet das Gerät die Routen auf einfarbigem Hintergrund.
3. **Bauen und flashen:** `pio run -t upload`
4. **WLAN wählen:** Beim ersten Start Touch kalibrieren, dann Netzwerk wählen und Passwort eingeben.

Die Routennamen (`A8`, `B10 und B14` …) liefert Google automatisch. Die Beschriftungen über Start und Ziel werden aus dem Ortsteil der Adressen abgeleitet.

## API & Kosten

- **Google-Cloud-Projekt:** `cyd-stau` (Pay as you go)
- **Endpoint:** `https://routes.googleapis.com/directions/v2:computeRoutes` (`TRAFFIC_AWARE`, `computeAlternativeRoutes: true`)
- **Update-Takt:**
  - Werktags 06:00–13:00 Uhr alle **5 min**
  - sonst alle **60 min** (~2.414 Abfragen/Monat)
  - Touch-Refresh-Cooldown 30 s
- **Absicherung in GCP:** Kontingent `Directions - ComputeRoutes per request quota per day` auf **150** begrenzt (max. ~4.500/Monat).
- **Static Maps API:** nur beim Erzeugen des Hintergrunds (1 Anfrage pro Lauf), nicht im Betrieb. Die ersten 10.000 Anfragen pro Monat sind laut Google kostenlos. Empfehlung: Tageslimit niedrig setzen, z. B. 20.
- Der API-Schlüssel sollte auf **Routes API** und **Maps Static API** beschränkt sein.

## Tests: Stau simulieren

In `src/main.cpp` steht oben `#define SIMULATE_JAM`. Mit `1` werden über die echten Routen Fake-Staudaten gelegt (ortsfest, gleiche Straße = gleiche Farbe). **Für den Dauerbetrieb auf `0` setzen.**

## Projektstruktur

```
platformio.ini          Board, Libraries, TFT_eSPI-Flags (Pins, Touch)
src/main.cpp            Anwendung
include/secrets.h       API-Key, Start, Ziel (nicht im Git)
include/map_bg.h        erzeugtes Kartenbild + Zoom/Zentrum (tools/make_map.py)
tools/make_map.py       Generator für den Kartenhintergrund
docs/                   Fotos
```

## Hinweise

- Die Static-Maps-Kachel enthält das Google-Logo und den Copyright-Hinweis. Sie müssen laut Nutzungsbedingungen sichtbar bleiben.
- Der ESP32 sieht nur 2,4-GHz-WLANs.
- Das Display zeigt nur an, was Google liefert. Die Routenreihenfolge und die Namen können sich je nach Verkehr ändern.
