#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <Preferences.h>
#include <time.h>

// ===================== KONFIGURATION =====================
// 1 = Stau simulieren (nur zum Testen der Darstellung), 0 = echte Daten
#define SIMULATE_JAM 0
#if __has_include("map_bg.h")
#include "map_bg.h"      // von tools/make_map.py erzeugt (dunkles Kartenbild)
#define HAVE_MAP_BG 1
#endif
#include "secrets.h"   // definiert GOOGLE_API_KEY, ORIGIN_ADDR, DEST_ADDR 


// Update-Intervalle (werktags 6-13 Uhr alle 5 min, sonst 1h -> ~2.414/Monat, im 5.000er Pro-Limit)
const unsigned long INTERVAL_PEAK_MS    = 5UL  * 60UL * 1000UL;
const unsigned long INTERVAL_OFFPEAK_MS = 60UL * 60UL * 1000UL;
const unsigned long TOUCH_COOLDOWN_MS   = 30UL * 1000UL;

// NTP (deutsche Zeit inkl. Sommer-/Winterzeit)
const char* NTP_SERVER = "pool.ntp.org";
const char* TZ_INFO    = "CET-1CEST,M3.5.0,M10.5.0/3";

// Displaygröße im Querformat (setRotation(1))
const int SCREEN_W = 480;
const int SCREEN_H = 320;

#define TFT_BL 27

// Touch: XPT2046 am Display-SPI, TOUCH_CS=33 (platformio.ini)
// Kalibrierdaten fuer tft.setTouch(): {x0, x1, y0, y1, flags}
uint16_t touchCal[5] = {300, 3600, 300, 3600, 7};

// Ampel-Schwellenwerte (Verzögerung in Minuten)
const int DELAY_ORANGE_MIN = 5;
const int DELAY_RED_MIN    = 12;

// Layout-Konstanten für 480x320
const int BAR_H   = 32;
const int MAP_X   = 244;
const int MAP_Y   = 44;
const int MAP_W   = 226;
const int MAP_H   = 266;
const int MAP_PAD = 14;

// ===================== DATENSTRUKTUREN =====================
struct SpeedInterval {
  int startIdx;
  int endIdx;
  uint16_t color;
};

struct RouteData {
  String desc;
  String polyline;
  int durationMin;
  int staticMin;
  int delayMin;
  float distanceKm;
  bool valid;
  SpeedInterval intervals[64];
  int intervalCount;
};

enum UiMode { MODE_MAIN, MODE_WIFI_LIST, MODE_WIFI_KB };

TFT_eSPI tft = TFT_eSPI();
Preferences prefs;

RouteData routes[3];
int routeCount = 0;

UiMode uiMode   = MODE_MAIN;
String wifiSsid = "";
String wifiPass = "";

String scannedSsids[5];
int scannedRssi[5];
int scannedCount = 0;

String selectedSsid = "";
String typedPass    = "";
int kbLayer         = 0; // 0 = klein, 1 = GROSS, 2 = 123/Symbole

const char* KB_ROWS[3][4] = {
  { "qwertzuiop", "asdfghjkl", "yxcvbnm", "-_." },
  { "QWERTZUIOP", "ASDFGHJKL", "YXCVBNM", "!@#" },
  { "1234567890", "!@#$%^&*()", "+-=_/\\:", ".,;?" }
};

unsigned long lastUpdate    = 0;
unsigned long lastClockDraw = 0;
bool wasTouched             = false;

// Vorwärtsdeklarationen
void drawStatusBar(const char* msg);
void drawIdleStatus();
void drawRouteCards();
void drawOverviewMap();
void drawWifiList();
void drawKeyboard();
bool fetchRoutes();
bool connectWiFi();

// Eigene Namen fuer die bekannte Strecke. Googles Beschreibung ("A8" / "L1192 und A8") ist nicht
// stabil, daher: B10-Route per Name, die beiden A8-Routen per Laenge (laengere = A8/A831).
// Passt das Muster nicht (andere Adressen/Routen), bleiben Googles Namen unveraendert.
void applyRouteNames() {
  int a8[3], a8n = 0, b10 = -1;
  for (int i = 0; i < routeCount; i++) {
    if (!routes[i].valid) continue;
    if (routes[i].desc.indexOf("B10") >= 0) b10 = i;
    else if (routes[i].desc.indexOf("A8") >= 0 && a8n < 3) a8[a8n++] = i;
  }
  if (b10 < 0 || a8n != 2) return;
  int longer  = (routes[a8[0]].distanceKm >= routes[a8[1]].distanceKm) ? a8[0] : a8[1];
  int shorter = (longer == a8[0]) ? a8[1] : a8[0];
  routes[longer].desc  = "A8/A831";
  routes[shorter].desc = "A8/Nord-Sued";
  routes[b10].desc     = "B10/B14";
}

// Kurzname aus Adresse: Teil nach dem letzten Komma ohne PLZ ("..., 73730 Esslingen" -> "Esslingen")
String labelFromAddress(const char* addr) {
  String a = String(addr);
  int c = a.lastIndexOf(',');
  String t = (c >= 0) ? a.substring(c + 1) : a;
  t.trim();
  int i = 0;
  while (i < (int)t.length() && (isdigit(t[i]) || t[i] == ' ')) i++;
  t = t.substring(i);
  return t.length() ? t : a;
}

// ===================== ZEIT & HILFSFUNKTIONEN =====================

bool getCurrentTime(struct tm &ti) {
  return getLocalTime(&ti, 200);
}

bool isPeakWindow() {
  struct tm ti;
  if (!getCurrentTime(ti)) return false;
  bool isWeekday = (ti.tm_wday >= 1 && ti.tm_wday <= 5);
  bool inHours   = (ti.tm_hour >= 6 && ti.tm_hour < 13);
  return isWeekday && inHours;
}

unsigned long getActiveInterval() {
  return isPeakWindow() ? INTERVAL_PEAK_MS : INTERVAL_OFFPEAK_MS;
}

String getClockString() {
  struct tm ti;
  if (!getCurrentTime(ti)) return "--:--";
  char buf[10];
  snprintf(buf, sizeof(buf), "%02d:%02d", ti.tm_hour, ti.tm_min);
  return String(buf);
}

int parseSeconds(const char* s) {
  if (!s || s[0] == '\0') return -1;
  return atoi(s);
}

uint16_t getTrafficColor(int delayMin) {
  if (delayMin >= DELAY_RED_MIN)    return TFT_RED;
  if (delayMin >= DELAY_ORANGE_MIN) return TFT_ORANGE;
  return TFT_GREEN;
}

uint16_t getSpeedColor(const char* speed) {
  if (!speed) return TFT_GREEN;
  if (strcmp(speed, "TRAFFIC_JAM") == 0) return TFT_RED;
  if (strcmp(speed, "SLOW") == 0)        return TFT_ORANGE;
  return TFT_GREEN;
}

uint16_t getColorForPoint(const RouteData &r, int ptIdx) {
  for (int i = 0; i < r.intervalCount; i++) {
    if (ptIdx >= r.intervals[i].startIdx && ptIdx < r.intervals[i].endIdx) {
      return r.intervals[i].color;
    }
  }
  return getTrafficColor(r.delayMin);
}

bool decodeNextDelta(const char* poly, int &pos, int len, long &delta) {
  if (pos >= len) return false;
  long result = 0;
  int shift = 0;
  int b;
  do {
    if (pos >= len) return false;
    b = poly[pos++] - 63;
    result |= (long)(b & 0x1f) << shift;
    shift += 5;
  } while (b >= 0x20);
  delta = (result & 1) ? ~(result >> 1) : (result >> 1);
  return true;
}

bool getTouchPoint(int &tx, int &ty) {
  uint16_t x = 0, y = 0;
  if (!tft.getTouch(&x, &y)) return false;
  tx = x;
  ty = y;
  return true;
}
void loadWifiCreds() {
  prefs.begin("wifi", true);
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  prefs.end();
}

void saveWifiCreds(const String &s, const String &p) {
  prefs.begin("wifi", false);
  prefs.putString("ssid", s);
  prefs.putString("pass", p);
  prefs.end();
  wifiSsid = s;
  wifiPass = p;
}

// ===================== HAUPTBILDSCHIRM ZEICHNEN =====================

void drawStatusBar(const char* msg) {
  tft.fillRect(0, 0, SCREEN_W, BAR_H, TFT_NAVY);

  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_NAVY);
  tft.drawString("STAU-MONITOR", 12, BAR_H / 2, 2);

  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_YELLOW, TFT_NAVY);
  tft.drawString(getClockString(), SCREEN_W / 2, BAR_H / 2, 2);

  tft.setTextDatum(MR_DATUM);
  tft.setTextColor(TFT_LIGHTGREY, TFT_NAVY);
  tft.drawString(msg, SCREEN_W - 12, BAR_H / 2, 2);
}

String lastErr = "";
String lastOkTime = "";   // Uhrzeit der letzten erfolgreichen Aktualisierung
void setErr(const String &m) { lastErr = m; drawStatusBar(m.c_str()); }

void drawIdleStatus() {
  if (lastErr.length()) { drawStatusBar(lastErr.c_str()); return; }
  String t = isPeakWindow() ? "5m-Takt" : "1h-Takt";
  if (lastOkTime.length()) t = "Stand " + lastOkTime + " | " + t;
  drawStatusBar(t.c_str());
}

void drawRouteCards() {
  tft.fillRect(0, BAR_H, MAP_X - 4, SCREEN_H - BAR_H, TFT_BLACK);

  const int cardX = 10;
  const int cardW = 224;
  const int cardH = 84;
  const int gap   = 10;
  int startY      = 44;

  for (int i = 0; i < 3; i++) {
    int y = startY + i * (cardH + gap);
    uint16_t bgCard = 0x18E3;
    tft.fillRoundRect(cardX, y, cardW, cardH, 8, bgCard);

    if (i >= routeCount || !routes[i].valid) {
      tft.fillRoundRect(cardX, y, 8, cardH, 4, TFT_DARKGREY);
      tft.setTextDatum(ML_DATUM);
      tft.setTextColor(TFT_LIGHTGREY, bgCard);
      tft.drawString(i == 0 ? "Keine Daten" : "-", cardX + 20, y + cardH / 2, 2);
      continue;
    }

    uint16_t col = getTrafficColor(routes[i].delayMin);
    tft.fillRoundRect(cardX, y, 8, cardH, 4, col);

    String title = routes[i].desc;
    if (title.length() > 16) title = title.substring(0, 15) + ".";
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, bgCard);
    tft.drawString(title, cardX + 18, y + 14, 2);

    tft.setTextDatum(BL_DATUM);
    tft.setTextColor(TFT_SILVER, bgCard);
    tft.drawString(String(routes[i].distanceKm, 1) + " km", cardX + 18, y + cardH - 14, 2);

    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(TFT_WHITE, bgCard);
    tft.drawString(String(routes[i].durationMin) + " min", cardX + cardW - 12, y + 14, 4);

    String delayStr = (routes[i].delayMin > 0)
                      ? ("+" + String(routes[i].delayMin) + " min Stau")
                      : "Freie Fahrt";
    tft.setTextDatum(BR_DATUM);
    tft.setTextColor(col, bgCard);
    tft.drawString(delayStr, cardX + cardW - 12, y + cardH - 12, 2);
  }
}

// Hauptroute: hell (hellblau, Stau hellrot/-orange) -> aus jedem Blickwinkel gut sichtbar
// Alternativen: dunklere Toene, damit sie sich klar von der Hauptroute abheben
uint16_t shadeColor(uint16_t c, bool mainRoute) {
  if (c == TFT_RED)    return mainRoute ? tft.color565(255, 60, 60)   : tft.color565(150, 20, 20);
  if (c == TFT_ORANGE) return mainRoute ? tft.color565(255, 180, 40)  : tft.color565(160, 90, 0);
  return                      mainRoute ? tft.color565(150, 255, 160) : tft.color565(13, 133, 30);
}

void drawOverviewMap() {
  uint16_t bgMap = 0x10A2;
  tft.fillRoundRect(MAP_X, MAP_Y, MAP_W, MAP_H, 8, bgMap);
  tft.drawRoundRect(MAP_X, MAP_Y, MAP_W, MAP_H, 8, TFT_DARKGREY);

  if (routeCount == 0) return;

  double minLat = 90.0, maxLat = -90.0;
  double minLon = 180.0, maxLon = -180.0;
  bool hasPoint = false;

  for (int i = 0; i < routeCount; i++) {
    if (!routes[i].valid || routes[i].polyline.length() == 0) continue;
    const char* p = routes[i].polyline.c_str();
    int len = routes[i].polyline.length();
    int pos = 0;
    long lat = 0, lon = 0, dLat = 0, dLon = 0;

    while (decodeNextDelta(p, pos, len, dLat) && decodeNextDelta(p, pos, len, dLon)) {
      lat += dLat;
      lon += dLon;
      double fLat = lat * 1e-5;
      double fLon = lon * 1e-5;
      if (fLat < minLat) minLat = fLat;
      if (fLat > maxLat) maxLat = fLat;
      if (fLon < minLon) minLon = fLon;
      if (fLon > maxLon) maxLon = fLon;
      hasPoint = true;
    }
  }

  if (!hasPoint) return;

  double midLat  = (minLat + maxLat) * 0.5;
  double cosLat  = cos(midLat * DEG_TO_RAD);
  double spanLon = max((maxLon - minLon) * cosLat, 1e-4);
  double spanLat = max(maxLat - minLat, 1e-4);

  double drawW = MAP_W - 2 * MAP_PAD;
  double drawH = MAP_H - 2 * MAP_PAD;
  double scale = min(drawW / spanLon, drawH / spanLat);

  double offX = MAP_X + MAP_PAD + (drawW - spanLon * scale) * 0.5;
  double offY = MAP_Y + MAP_PAD + (drawH - spanLat * scale) * 0.5;

#ifdef HAVE_MAP_BG
  // Web-Mercator passend zum Hintergrundbild (Bildmitte = MAP_BG_CLAT/CLON)
  {
    tft.setSwapBytes(true);
    tft.pushImage(MAP_X, MAP_Y, MAP_BG_W, MAP_BG_H, (uint16_t*)map_bg);
    tft.drawRoundRect(MAP_X, MAP_Y, MAP_W, MAP_H, 8, TFT_DARKGREY);
  }
  const double worldPx = 256.0 * (double)(1UL << MAP_BG_ZOOM);
  auto mercX = [&](double lonDeg) { return worldPx * (lonDeg + 180.0) / 360.0; };
  auto mercY = [&](double latDeg) {
    double sn = sin(latDeg * DEG_TO_RAD);
    return worldPx * (0.5 - log((1 + sn) / (1 - sn)) / (4 * PI));
  };
  const double cMx = mercX(MAP_BG_CLON), cMy = mercY(MAP_BG_CLAT);
  auto toX = [&](double lonDeg) -> int { return (int)round(MAP_X + MAP_BG_W / 2.0 + (mercX(lonDeg) - cMx)); };
  auto toY = [&](double latDeg) -> int { return (int)round(MAP_Y + MAP_BG_H / 2.0 + (mercY(latDeg) - cMy)); };
#else
  auto toX = [&](double lonDeg) -> int {
    return (int)round(offX + (lonDeg - minLon) * cosLat * scale);
  };
  auto toY = [&](double latDeg) -> int {
    return (int)round(offY + (maxLat - latDeg) * scale);
  };

#endif

  int startX = 0, startY = 0, endX = 0, endY = 0;

  // Alternativen zuerst (hell), Hauptroute zuletzt (dunkel) -> bei Ueberlappung liegt die Hauptroute oben
  for (int i = routeCount - 1; i >= 0; i--) {
    if (!routes[i].valid || routes[i].polyline.length() == 0) continue;
    const char* p = routes[i].polyline.c_str();
    int len = routes[i].polyline.length();
    int pos = 0;
    long lat = 0, lon = 0, dLat = 0, dLon = 0;
    int ptIdx = 0;
    int prevX = 0, prevY = 0;

    while (decodeNextDelta(p, pos, len, dLat) && decodeNextDelta(p, pos, len, dLon)) {
      lat += dLat;
      lon += dLon;
      int curX = toX(lon * 1e-5);
      int curY = toY(lat * 1e-5);

      if (ptIdx == 0 && i == 0) {
        startX = curX;
        startY = curY;
      }

      if (ptIdx > 0) {
        uint16_t segColor = shadeColor(getColorForPoint(routes[i], ptIdx - 1), i == 0);
        // gleiche Liniendicke fuer alle Routen
        tft.drawLine(prevX, prevY, curX, curY, segColor);
        tft.drawLine(prevX + 1, prevY, curX + 1, curY, segColor);
        tft.drawLine(prevX, prevY + 1, curX, curY + 1, segColor);
        tft.drawLine(prevX - 1, prevY, curX - 1, curY, segColor);
        tft.drawLine(prevX, prevY - 1, curX, curY - 1, segColor);
      }

      prevX = curX;
      prevY = curY;
      ptIdx++;
    }

    if (i == 0) {
      endX = prevX;
      endY = prevY;
    }
  }

  tft.fillCircle(startX, startY, 5, TFT_WHITE);
  tft.fillCircle(endX, endY, 6, TFT_WHITE);
  tft.drawCircle(endX, endY, 6, TFT_BLACK);

  // Beschriftung ueber Start und Ziel (automatisch aus den Adressen)
  String startLabel = labelFromAddress(ORIGIN_ADDR);
  String endLabel   = labelFromAddress(DEST_ADDR);
  tft.setTextDatum(BC_DATUM);
  tft.setTextColor(TFT_WHITE);
  {
    int w1 = tft.textWidth(startLabel, 2) / 2;
    int w2 = tft.textWidth(endLabel, 2) / 2;
    int lx1 = constrain(startX, MAP_X + 4 + w1, MAP_X + MAP_W - 4 - w1);
    int lx2 = constrain(endX,   MAP_X + 4 + w2, MAP_X + MAP_W - 4 - w2);
    tft.drawString(startLabel, lx1, startY - 8, 2);
    tft.drawString(endLabel, lx2, endY - 9, 2);
  }

  tft.setTextDatum(BL_DATUM);
  tft.setTextColor(TFT_LIGHTGREY, bgMap);
}

// ===================== WLAN-MENÜ & TASTATUR =====================

void drawWifiList() {
  uiMode = MODE_WIFI_LIST;
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(0, 0, SCREEN_W, BAR_H, TFT_NAVY);
  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_NAVY);
  tft.drawString("WLAN WAEHLEN", 12, BAR_H / 2, 2);

  tft.fillRoundRect(390, 4, 80, 24, 5, TFT_DARKGREY);
  tft.setTextDatum(MC_DATUM);
  tft.drawString("Zurueck", 430, BAR_H / 2, 2);

  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString("Scanne Netzwerke...", SCREEN_W / 2, SCREEN_H / 2, 2);

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
  int n = WiFi.scanNetworks();
  if (n <= 0) {            // zweiter Versuch
    delay(500);
    n = WiFi.scanNetworks();
  }
  if (n < 0) n = 0;
  scannedCount = min(n, 5);

  tft.fillRect(0, BAR_H, SCREEN_W, SCREEN_H - BAR_H, TFT_BLACK);
  for (int i = 0; i < scannedCount; i++) {
    scannedSsids[i] = WiFi.SSID(i);
    scannedRssi[i]  = WiFi.RSSI(i);

    int y = 44 + i * 54;
    tft.fillRoundRect(16, y, SCREEN_W - 32, 46, 8, 0x18E3);

    String name = scannedSsids[i];
    if (name.length() > 28) name = name.substring(0, 27) + ".";
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(TFT_WHITE, 0x18E3);
    tft.drawString(name, 30, y + 23, 2);

    tft.setTextDatum(MR_DATUM);
    tft.setTextColor(scannedRssi[i] > -70 ? TFT_GREEN : TFT_ORANGE, 0x18E3);
    tft.drawString(String(scannedRssi[i]) + " dBm", SCREEN_W - 30, y + 23, 2);
  }

  if (scannedCount == 0) {
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(TFT_ORANGE, TFT_BLACK);
    tft.drawString("Keine WLANs gefunden", SCREEN_W / 2, SCREEN_H / 2, 2);
  }
}

void drawKeyboard() {
  uiMode = MODE_WIFI_KB;
  tft.fillScreen(TFT_BLACK);

  tft.fillRect(0, 0, SCREEN_W, BAR_H, TFT_NAVY);
  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_NAVY);
  String title = "Passwort: " + selectedSsid;
  if (title.length() > 40) title = title.substring(0, 39) + ".";
  tft.drawString(title, 12, BAR_H / 2, 2);

  tft.fillRoundRect(10, 38, SCREEN_W - 20, 36, 6, 0x18E3);
  tft.drawRoundRect(10, 38, SCREEN_W - 20, 36, 6, TFT_CYAN);
  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(TFT_WHITE, 0x18E3);
  String shown = typedPass;
  if (shown.length() > 34) shown = shown.substring(shown.length() - 34);
  tft.drawString(shown + "_", 20, 56, 2);

  for (int r = 0; r < 4; r++) {
    const char* row = KB_ROWS[kbLayer][r];
    int len = strlen(row);
    int keyW = (SCREEN_W - 12) / len;
    int startX = 6 + ((SCREEN_W - 12) - keyW * len) / 2;
    int y = 84 + r * 44;

    for (int c = 0; c < len; c++) {
      int x = startX + c * keyW;
      tft.fillRoundRect(x + 2, y + 2, keyW - 4, 38, 6, 0x2965);
      tft.setTextDatum(MC_DATUM);
      tft.setTextColor(TFT_WHITE, 0x2965);
      char ch[2] = { row[c], '\0' };
      tft.drawString(ch, x + keyW / 2, y + 21, 2);
    }
  }

  tft.fillRoundRect(8,   268, 96, 42, 6, TFT_DARKGREY);
  tft.fillRoundRect(110, 268, 96, 42, 6, TFT_DARKGREY);
  tft.fillRoundRect(212, 268, 86, 42, 6, 0x528A);
  tft.fillRoundRect(304, 268, 78, 42, 6, TFT_MAROON);
  tft.fillRoundRect(388, 268, 84, 42, 6, TFT_DARKGREEN);

  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_WHITE);
  const char* layerLbl = (kbLayer == 0) ? "abc" : (kbLayer == 1 ? "ABC" : "123");
  tft.drawString(layerLbl, 56,  289, 2);
  tft.drawString("SPACE",  158, 289, 2);
  tft.drawString("DEL",    255, 289, 2);
  tft.drawString("ESC",    343, 289, 2);
  tft.drawString("OK",     430, 289, 2);
}

void handleWifiListTouch(int tx, int ty) {
  if (ty < BAR_H + 6 && tx > 380) {
    uiMode = MODE_MAIN;
    tft.fillScreen(TFT_BLACK);
    drawRouteCards();
    drawOverviewMap();
    drawIdleStatus();
    if (routeCount == 0) {
      if (WiFi.status() != WL_CONNECTED) connectWiFi();
      fetchRoutes();
      lastUpdate = millis();
    }
    return;
  }

  for (int i = 0; i < scannedCount; i++) {
    int y = 44 + i * 54;
    if (ty >= y && ty <= y + 46) {
      selectedSsid = scannedSsids[i];
      typedPass = "";
      kbLayer = 0;
      drawKeyboard();
      return;
    }
  }
}

void handleKeyboardTouch(int tx, int ty) {
  if (ty >= 84 && ty < 260) {
    int r = (ty - 84) / 44;
    if (r >= 0 && r < 4) {
      const char* row = KB_ROWS[kbLayer][r];
      int len = strlen(row);
      int keyW = (SCREEN_W - 12) / len;
      int startX = 6 + ((SCREEN_W - 12) - keyW * len) / 2;
      int c = (tx - startX) / keyW;
      if (c >= 0 && c < len && typedPass.length() < 63) {
        typedPass += row[c];
        drawKeyboard();
      }
    }
    return;
  }

  if (ty >= 268 && ty <= 310) {
    if (tx < 107) {
      kbLayer = (kbLayer + 1) % 3;
      drawKeyboard();
    } else if (tx < 209) {
      if (typedPass.length() < 63) typedPass += ' ';
      drawKeyboard();
    } else if (tx < 301) {
      if (typedPass.length() > 0) typedPass.remove(typedPass.length() - 1);
      drawKeyboard();
    } else if (tx < 385) {
      drawWifiList();
    } else {
      saveWifiCreds(selectedSsid, typedPass);
      uiMode = MODE_MAIN;
      tft.fillScreen(TFT_BLACK);
      if (connectWiFi()) {
        fetchRoutes();
        lastUpdate = millis();
      } else {
        drawWifiList();
      }
    }
  }
}

// ===================== API & WLAN =====================

bool fetchRoutes() {
  if (WiFi.status() != WL_CONNECTED) {
    setErr("Kein WLAN!");
    return false;
  }

  drawStatusBar("Lade...");

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient https;
  const char* url = "https://routes.googleapis.com/directions/v2:computeRoutes";

  if (!https.begin(client, url)) {
    setErr("HTTPS-Err");
    return false;
  }

  https.addHeader("Content-Type", "application/json");
  https.addHeader("X-Goog-Api-Key", GOOGLE_API_KEY);
  https.addHeader(
    "X-Goog-FieldMask",
    "routes.description,routes.duration,routes.staticDuration,routes.distanceMeters,"
    "routes.polyline.encodedPolyline,routes.travelAdvisory.speedReadingIntervals"
  );

  JsonDocument reqDoc;
  reqDoc["origin"]["address"]        = ORIGIN_ADDR;
  reqDoc["destination"]["address"]   = DEST_ADDR;
  reqDoc["travelMode"]               = "DRIVE";
  reqDoc["routingPreference"]        = "TRAFFIC_AWARE";
  reqDoc["computeAlternativeRoutes"] = true;
  reqDoc["extraComputations"][0]     = "TRAFFIC_ON_POLYLINE";

  String payload;
  serializeJson(reqDoc, payload);

  https.useHTTP10(true);   // kein Chunked-Encoding
  https.setTimeout(15000);
  int httpCode = https.POST(payload);
  if (httpCode != HTTP_CODE_OK) {
    Serial.printf("[Routes] HTTP %d\n%s\n", httpCode, https.getString().c_str());
    setErr("HTTP " + String(httpCode));
    https.end();
    return false;
  }

  JsonDocument resDoc;
  String body = https.getString();
  Serial.printf("[Routes] %u Bytes\n", (unsigned)body.length());
  DeserializationError error = deserializeJson(resDoc, body);
  https.end();

  if (error) {
    Serial.printf("[JSON] Parse-Fehler: %s\n", error.c_str());
    setErr("JSON-Err");
    return false;
  }

  routeCount = 0;
  for (int i = 0; i < 3; i++) {
    routes[i].valid = false;
    routes[i].intervalCount = 0;
    routes[i].polyline = "";
  }

  JsonArray arr = resDoc["routes"].as<JsonArray>();
  for (JsonObject rObj : arr) {
    if (routeCount >= 3) break;

    RouteData &r = routes[routeCount];
    r.desc     = String(rObj["description"] | "Route");
    r.polyline = String(rObj["polyline"]["encodedPolyline"] | "");

    int durSec    = parseSeconds(rObj["duration"] | "");
    int staticSec = parseSeconds(rObj["staticDuration"] | "");
    int distM     = rObj["distanceMeters"] | 0;


    if (durSec >= 0 && staticSec >= 0) {
      r.durationMin = (durSec + 30) / 60;
      r.staticMin   = (staticSec + 30) / 60;
      r.delayMin    = max(0, r.durationMin - r.staticMin);
      r.distanceKm  = distM / 1000.0f;
      r.valid       = true;
    }

    JsonArray ivs = rObj["travelAdvisory"]["speedReadingIntervals"].as<JsonArray>();
    for (JsonObject iv : ivs) {
      if (r.intervalCount >= 64) break;
      r.intervals[r.intervalCount].startIdx = iv["startPolylinePointIndex"] | 0;
      r.intervals[r.intervalCount].endIdx   = iv["endPolylinePointIndex"]   | 0;
      r.intervals[r.intervalCount].color    = getSpeedColor(iv["speed"] | "NORMAL");
      r.intervalCount++;
    }

#if SIMULATE_JAM
    {
      // Geografischer Fake-Stau: Zentrum bei 20% der Hauptroute -> gleiche Strasse = gleiche Farbe
      static double jamLat = 0, jamLon = 0;
      static float  refScore = 1;
      const char* pp = r.polyline.c_str();
      int plen = r.polyline.length();
      int total = 0, ppos = 0; long d1, d2;
      while (decodeNextDelta(pp, ppos, plen, d1) && decodeNextDelta(pp, ppos, plen, d2)) total++;
      if (routeCount == 0 && total > 10) {
        ppos = 0; long la = 0, lo = 0; int k = 0;
        while (decodeNextDelta(pp, ppos, plen, d1) && decodeNextDelta(pp, ppos, plen, d2)) {
          la += d1; lo += d2;
          if (k++ == total * 20 / 100) { jamLat = la * 1e-5; jamLon = lo * 1e-5; break; }
        }
      }
      if (total > 10 && jamLat != 0) {
        ppos = 0; long la = 0, lo = 0; int k = 0;
        r.intervalCount = 0;
        uint16_t curCol = 0; int curStart = 0;
        float score = 0;
        while (decodeNextDelta(pp, ppos, plen, d1) && decodeNextDelta(pp, ppos, plen, d2)) {
          la += d1; lo += d2;
          double dy = (la * 1e-5 - jamLat) * 111000.0;
          double dx = (lo * 1e-5 - jamLon) * 111000.0 * 0.66;
          double dist = sqrt(dx * dx + dy * dy);
          uint16_t col = (dist < 2500) ? TFT_RED : (dist < 5000 ? TFT_ORANGE : TFT_GREEN);
          score += (col == TFT_RED) ? 1.0f : (col == TFT_ORANGE ? 0.5f : 0.0f);
          if (k == 0) { curCol = col; curStart = 0; }
          else if (col != curCol && r.intervalCount < 23) {
            r.intervals[r.intervalCount++] = { curStart, k, curCol };
            curStart = k; curCol = col;
          }
          k++;
        }
        r.intervals[r.intervalCount++] = { curStart, k, curCol };
        if (routeCount == 0) refScore = max(score, 1.0f);
        r.delayMin    = (int)(15.0f * score / refScore + 0.5f);
        r.durationMin = r.staticMin + r.delayMin;
      }
    }
#endif

    routeCount++;
  }

  applyRouteNames();
  lastErr = (routeCount == 0) ? "Keine Route" : "";
  if (routeCount > 0) lastOkTime = getClockString();
  drawRouteCards();
  drawOverviewMap();
  drawIdleStatus();
  return true;
}

bool connectWiFi() {
  if (wifiSsid.length() == 0) return false;

  drawStatusBar("WLAN...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());

  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 30) {
    delay(500);
    tries++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    configTzTime(TZ_INFO, NTP_SERVER);
    struct tm ti;
    int ntpTries = 0;
    while (!getLocalTime(&ti, 500) && ntpTries < 10) {
      ntpTries++;
    }
    drawIdleStatus();
    return true;
  }

  drawStatusBar("WLAN-Err");
  return false;
}

// ===================== SETUP & LOOP =====================

void setup() {
  Serial.begin(115200);

  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  tft.init();
  tft.setRotation(1);
  tft.fillScreen(TFT_BLACK);

  // Touch-Kalibrierung: beim ersten Start (oder wenn beim Boot der Bildschirm
  // beruehrt wird) 4 Ecken antippen; Ergebnis liegt dauerhaft im NVS.
  prefs.begin("touch", false);
  bool haveCal = prefs.getBytesLength("cal") == sizeof(touchCal);
  uint16_t dummyX, dummyY;
  bool forceCal = tft.getTouch(&dummyX, &dummyY);
  if (haveCal && !forceCal) {
    prefs.getBytes("cal", touchCal, sizeof(touchCal));
  } else {
    tft.fillScreen(TFT_BLACK);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.setCursor(20, 150, 2);
    tft.println("Touch-Kalibrierung: Ecken antippen");
    delay(1500);
    tft.calibrateTouch(touchCal, TFT_WHITE, TFT_BLACK, 15);
    prefs.putBytes("cal", touchCal, sizeof(touchCal));
    tft.fillScreen(TFT_BLACK);
  }
  prefs.end();
  tft.setTouch(touchCal);

  loadWifiCreds();
  if (wifiSsid.length() == 0 || !connectWiFi()) {
    drawWifiList();
  } else {
    fetchRoutes();
    lastUpdate = millis();
  }
}

void loop() {
  unsigned long now = millis();

  int tx = 0, ty = 0;
  bool touched = getTouchPoint(tx, ty);
  if (touched && !wasTouched) {
    if (uiMode == MODE_WIFI_LIST) {
      handleWifiListTouch(tx, ty);
    } else if (uiMode == MODE_WIFI_KB) {
      handleKeyboardTouch(tx, ty);
    } else {
      // Tipp oben links ("STAU-MONITOR") -> WLAN-Menü
      if (ty <= BAR_H + 4 && tx <= 180) {
        drawWifiList();
      } else if (now - lastUpdate >= TOUCH_COOLDOWN_MS) {
        if (WiFi.status() != WL_CONNECTED) connectWiFi();
        fetchRoutes();
        lastUpdate = millis();
      } else {
        drawStatusBar("Kurz warten");
      }
    }
  }
  wasTouched = touched;

  if (uiMode == MODE_MAIN) {
    if (now - lastUpdate >= getActiveInterval()) {
      if (WiFi.status() != WL_CONNECTED) connectWiFi();
      fetchRoutes();
      lastUpdate = millis();
    }
    if (now - lastClockDraw >= 15000UL) {
      drawIdleStatus();
      lastClockDraw = now;
    }
  }
  delay(50);
}