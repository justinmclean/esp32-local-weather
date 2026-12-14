// Local weather, for the M5Stack CoreS3.
//
// The latest readings from the Bureau of Meteorology's weather stations nearest you. The Bureau
// puts one file per state on its anonymous FTP server, with every station's latest reading,
// every 10 minutes; the board fetches its state's file, keeps the readings, and builds up a
// history while it runs, for the trend graph.
//
// The data is the Bureau's, for personal use: each board fetches its own copy and nothing is
// passed on. Data (c) Bureau of Meteorology.
//
// Screens:
//   Now:    the nearest station with a thermometer (or the one you picked), in full.
//   Nearby: the stations closest to you. Tap one to pick it.
//   Trend:  temperature, wind, rain or pressure since the app started.
//   Info:   location, data age, credits and Setup.
//
// First run: the board makes its own Wi-Fi network, Local-Weather. Join it from a phone and fill
// in your Wi-Fi, your rough latitude and longitude, and your time zone. They're kept on the
// board only.
//
// Serial: "stats" lists the stations; "shot" sends the screen to tools/screenshot.py; "tap X Y"
// touches it.
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <time.h>
#include <algorithm>
#include "weather.h"

static const int W = 240, H = 320;                  // portrait, as the other CoreS3 demos
static const int BAR_H = 20, TAB_H = 40, TAB_Y = H - TAB_H, AREA_Y = BAR_H, AREA_H = TAB_Y - BAR_H;
static M5Canvas canvas(&M5.Display);

static const char *AP_NAME = "Local-Weather";
static const char *FTP_HOST = "ftp.bom.gov.au";
static const uint32_t FETCH_MS = 10 * 60000, SAME_MS = 3 * 60000;   // new file every 10 minutes
static const int MAX_ST = 400;                       // Queensland, the biggest file, has about 300
static const int MAX_HIST = 48, HIST_N = 144;        // history for the 48 nearest, 24 hours each
static const int STALE_S = 2 * 3600;                 // a reading older than this is greyed

// ---- settings, kept on the board --------------------------------------------------------
static Preferences prefs;
static float latDeg, lonDeg;
static char tz[48] = "AEST-10AEDT,M10.1.0,M4.1.0/3";
static bool haveLocation, guessed;                   // guessed: from the internet address, not typed
static char selId[8];                                // the picked station; empty: the nearest
static int measure;                                  // trend graph: temp, wind, rain, pressure

static void loadSettings() {
  prefs.begin("weather", true);
  haveLocation = prefs.isKey("lat");
  latDeg = prefs.getFloat("lat", 0);
  lonDeg = prefs.getFloat("lon", 0);
  prefs.getString("tz", tz, sizeof tz);
  guessed = prefs.getBool("guessed", false);
  prefs.getString("sel", selId, sizeof selId);
  measure = prefs.getInt("measure", 0);
  prefs.end();
}

static void saveSettings(float lat, float lon, const char *zone, bool guess) {
  prefs.begin("weather", false);
  prefs.putFloat("lat", lat);
  prefs.putFloat("lon", lon);
  if (zone && *zone) prefs.putString("tz", zone);
  prefs.putBool("guessed", guess);
  prefs.remove("sel");                               // a new place: back to the nearest station
  prefs.end();
}

static void saveChoice() {
  prefs.begin("weather", false);
  prefs.putString("sel", selId);
  prefs.putInt("measure", measure);
  prefs.end();
}

// ---- stations and their history, fetched on core 0 ---------------------------------------
struct Sample {
  int64_t utc;
  float temp, hum, wind, gust, pres, rain;
};
struct History {
  char id[8];
  int n;
  Sample s[HIST_N];
};

static SemaphoreHandle_t lock;                       // guards everything below
static Station *stations, *incoming;
static int nStations, nIncoming;
static History *hist;
static int nHist;
static char issued[26];                              // the file's issue time, UTC
static uint32_t fixMs;                               // millis() when the readings arrived
static volatile uint32_t dataGen, nextFetchMs;
static char dataError[48], fileName[12];
static int errorsInRow;
static uint32_t lastBytes;

static void *bigAlloc(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
  return p ? p : malloc(n);
}

static int64_t nowUtc() { return time(nullptr) > 1700000000 ? (int64_t)time(nullptr) : 0; }

// Reads one line of an FTP reply into line. False on timeout.
static bool readLine(WiFiClient &c, char *line, size_t n, uint32_t timeoutMs) {
  size_t len = 0;
  uint32_t start = millis();
  while (millis() - start < timeoutMs) {
    if (!c.available()) {
      if (!c.connected()) break;
      delay(2);
      continue;
    }
    char ch = c.read();
    if (ch == '\n') { line[len] = 0; return true; }
    if (ch != '\r' && len < n - 1) line[len++] = ch;
  }
  line[len] = 0;
  return false;
}

// The code of the next FTP reply, skipping the lines of a long one ("220-..." up to "220 ...").
static int ftpReply(WiFiClient &c, char *line, size_t n) {
  while (readLine(c, line, n, 15000)) {
    if (strlen(line) >= 4 && isdigit(line[0]) && isdigit(line[1]) && isdigit(line[2]) && line[3] == ' ')
      return atoi(line);
  }
  return -1;
}

static int ftpCmd(WiFiClient &c, const char *cmd, char *line, size_t n) {
  c.print(cmd);
  c.print("\r\n");
  return ftpReply(c, line, n);
}

static void onStation(const Station &s, void *) {
  if (nIncoming < MAX_ST) incoming[nIncoming++] = s;
}

// Fetches the state's file over anonymous FTP and reads it as it arrives. Returns an error, or
// null.
static const char *fetchFile(const char *path) {
  WiFiClient ctrl, data;
  char line[160];
  if (!ctrl.connect(FTP_HOST, 21, 10000)) return "Bureau: no connection";
  if (ftpReply(ctrl, line, sizeof line) != 220) return "Bureau: no FTP welcome";
  int code = ftpCmd(ctrl, "USER anonymous", line, sizeof line);
  if (code == 331) code = ftpCmd(ctrl, "PASS guest@", line, sizeof line);
  if (code != 230) return "Bureau: login refused";
  ftpCmd(ctrl, "TYPE I", line, sizeof line);
  if (ftpCmd(ctrl, "PASV", line, sizeof line) != 227) return "Bureau: no passive mode";
  uint8_t ip[4];
  uint16_t port;
  if (!parsePasv(line, ip, port)) return "Bureau: odd passive reply";
  // The address in the reply can be a private one; the server we're talking to is what counts.
  if (!data.connect(ctrl.remoteIP(), port, 10000)) return "Bureau: no data connection";
  char cmd[64];
  snprintf(cmd, sizeof cmd, "RETR %s", path);
  code = ftpCmd(ctrl, cmd, line, sizeof line);
  if (code != 150 && code != 125) return "Bureau: file not sent";
  ObsParser parser;
  parser.onStation = onStation;
  static LineSplitter split;                         // 640-byte line buffer: keep it off the stack
  split.p = &parser;
  split.len = 0;
  nIncoming = 0;
  static uint8_t buf[1460];
  uint32_t bytes = 0, idle = millis();
  while (millis() - idle < 20000) {
    int n = data.available() ? data.read(buf, sizeof buf) : 0;
    if (n > 0) { split.feed(buf, n); bytes += n; idle = millis(); }
    else if (!data.connected()) break;
    else delay(5);
  }
  split.finish();
  data.stop();
  code = ftpReply(ctrl, line, sizeof line);
  ctrl.print("QUIT\r\n");
  ctrl.stop();
  lastBytes = bytes;
  strcpy(issued, parser.issued);
  if (code != 226) return "Bureau: file cut short";
  if (!nIncoming) return "Bureau: no stations in file";
  return nullptr;
}

// Keeps a reading in the station's history, if it's new.
static void remember(const Station &s) {
  History *h = nullptr;
  for (int i = 0; i < nHist && !h; i++)
    if (!strcmp(hist[i].id, s.id)) h = &hist[i];
  if (!h) return;
  if (h->n && h->s[h->n - 1].utc >= s.utc) return;
  if (h->n == HIST_N) { memmove(h->s, h->s + 1, (HIST_N - 1) * sizeof(Sample)); h->n--; }
  h->s[h->n++] = {s.utc, s.temp, s.hum, s.wind, s.gust, s.pres, s.rain};
}

// The history slots go to the nearest stations; a slot whose station has dropped out of the
// nearest is given to a new one.
static void keepHistories() {
  int want = min(nStations, MAX_HIST);
  bool used[MAX_HIST] = {};
  for (int k = 0; k < want; k++)
    for (int i = 0; i < nHist; i++)
      if (!strcmp(hist[i].id, stations[k].id)) used[i] = true;
  for (int k = 0; k < want; k++) {
    bool have = false;
    for (int i = 0; i < nHist && !have; i++) have = !strcmp(hist[i].id, stations[k].id);
    if (have) continue;
    int slot = -1;
    if (nHist < MAX_HIST) slot = nHist++;
    else
      for (int i = 0; i < MAX_HIST && slot < 0; i++)
        if (!used[i]) slot = i;
    if (slot < 0) break;
    used[slot] = true;
    memset(&hist[slot], 0, sizeof(History));
    strcpy(hist[slot].id, stations[k].id);
  }
  for (int k = 0; k < want; k++) remember(stations[k]);
}

static void fetchWeather() {
  snprintf(fileName, sizeof fileName, "%s", stateFile(latDeg, lonDeg));
  char path[48];
  snprintf(path, sizeof path, "/anon/gen/fwo/%s.xml", fileName);
  char was[26];
  strcpy(was, issued);
  uint32_t t0 = millis();
  const char *err = fetchFile(path);
  xSemaphoreTake(lock, portMAX_DELAY);
  if (err) {
    errorsInRow++;
    snprintf(dataError, sizeof dataError, "%s", err);
    nextFetchMs = millis() + min(600000UL, 30000UL << min(errorsInRow - 1, 5));
  } else {
    std::swap(stations, incoming);
    nStations = nIncoming;
    for (int i = 0; i < nStations; i++) distBearing(latDeg, lonDeg, stations[i].lat, stations[i].lon, stations[i].dist, stations[i].brg);
    std::sort(stations, stations + nStations, [](const Station &a, const Station &b) { return a.dist < b.dist; });
    keepHistories();
    fixMs = millis();
    dataError[0] = 0;
    errorsInRow = 0;
    // A file we already had: the new one is late, so look again sooner.
    nextFetchMs = fixMs + (strcmp(was, issued) ? FETCH_MS : SAME_MS);
    dataGen = dataGen + 1;
  }
  xSemaphoreGive(lock);
  Serial.printf("--- %s: %d stations, %u bytes, %u ms, issued %s%s%s\n", fileName, err ? 0 : nStations,
                (unsigned)lastBytes, (unsigned)(millis() - t0), issued, err ? ", " : "", err ? err : "");
}

static void netTask(void *) {
  while (true) {
    if (WiFi.isConnected() && (int32_t)(millis() - nextFetchMs) >= 0) fetchWeather();
    delay(200);
  }
}

// ---- which station to show ---------------------------------------------------------------
static bool fresh(const Station &s) {
  int64_t now = nowUtc();
  return !now || now - s.utc < STALE_S;
}

// The picked station, or the nearest with a thermometer and a recent reading. Call with the
// lock held.
static const Station *shown() {
  if (selId[0])
    for (int i = 0; i < nStations; i++)
      if (!strcmp(stations[i].id, selId)) return &stations[i];
  for (int i = 0; i < nStations; i++)
    if (stations[i].temp != NONE && fresh(stations[i])) return &stations[i];
  return nStations ? &stations[0] : nullptr;
}

static const History *historyOf(const Station &s) {
  for (int i = 0; i < nHist; i++)
    if (!strcmp(hist[i].id, s.id)) return &hist[i];
  return nullptr;
}

// ---- drawing helpers ---------------------------------------------------------------------
static void fmtTime(char *out, size_t n, int64_t t, const char *fmt) {
  time_t tt = (time_t)t;
  struct tm tm;
  localtime_r(&tt, &tm);
  strftime(out, n, fmt, &tm);
}

static void fmtDist(char *out, size_t n, float km) {
  if (km < 10) snprintf(out, n, "%.1f km", km);
  else snprintf(out, n, "%d km", (int)lroundf(km));
}

// "29.5" then a small degree ring and C, the fonts having no degree sign. Returns the width.
static int drawTemp(LGFX_Sprite &c, float t, int x, int y, const lgfx::IFont *font, uint16_t colour) {
  char s[16];
  if (t == NONE) strcpy(s, "-");
  else snprintf(s, sizeof s, "%.1f", t);
  c.setFont(font);
  c.setTextDatum(top_left);
  c.setTextColor(colour);
  c.drawString(s, x, y);
  int w = c.textWidth(s);
  if (t == NONE) return w;
  int fh = c.fontHeight(), r = max(2, fh / 10);
  c.drawCircle(x + w + r + 2, y + r + 1, r, colour);
  if (fh > 20) c.drawCircle(x + w + r + 2, y + r + 1, r - 1, colour);
  c.drawString("C", x + w + 2 * r + 5, y);
  return w + 2 * r + 5 + c.textWidth("C");
}

static uint16_t tempColour(float t) {
  if (t == NONE) return TFT_DARKGREY;
  if (t < 10) return 0x5DDF;                         // light blue
  if (t < 20) return TFT_CYAN;
  if (t < 28) return TFT_GREEN;
  if (t < 35) return TFT_YELLOW;
  return TFT_ORANGE;
}

// An arrow showing where the wind is blowing to, from the direction it comes from.
static void windArrow(int cx, int cy, int r, float fromDeg, uint16_t colour) {
  canvas.drawCircle(cx, cy, r, 0x4208);
  if (fromDeg == NONE) return;
  double a = (fromDeg + 180) * DEG, s = sin(a), c = cos(a);
  int tx = cx + lround(s * (r - 3)), ty = cy - lround(c * (r - 3));
  int bx = cx - lround(s * (r - 3)), by = cy + lround(c * (r - 3));
  canvas.drawWideLine(bx, by, tx, ty, 2, colour);
  int lx = tx - lround(s * 9 + c * 6), ly = ty + lround(c * 9 - s * 6);
  int rx = tx - lround(s * 9 - c * 6), ry = ty + lround(c * 9 + s * 6);
  canvas.fillTriangle(tx, ty, lx, ly, rx, ry, colour);
}

static void fmtWind(char *out, size_t n, const Station &s) {
  if (s.wind == NONE) snprintf(out, n, "no wind reading");
  else if (s.wind == 0 || !strcmp(s.windDir, "CALM")) snprintf(out, n, "Calm");
  else snprintf(out, n, "%s %d km/h", s.windDir, (int)lroundf(s.wind));
}

// Pressure change over about the last 3 hours, from the history. False if too short.
static bool presTrend(const History *h, float &change, float &hours) {
  if (!h || h->n < 2 || h->s[h->n - 1].pres == NONE) return false;
  const Sample &now = h->s[h->n - 1];
  for (int i = 0; i < h->n - 1; i++) {
    const Sample &then = h->s[i];
    if (then.pres == NONE || now.utc - then.utc > 3 * 3600 + 600) continue;
    hours = (now.utc - then.utc) / 3600.0f;
    if (hours < 1) return false;
    change = now.pres - then.pres;
    return true;
  }
  return false;
}

// ---- screens ----------------------------------------------------------------------------
enum { SC_NOW, SC_NEARBY, SC_TREND, SC_INFO, NSCREEN };
static const char *TAB[] = {"Now", "Nearby", "Trend", "Info"};
static int screen = SC_NOW;
static int listTop;
static const int ROW_H = 38, CTRL_H = 32, ROWS = (AREA_H - CTRL_H) / ROW_H;

static void drawBar() {
  M5.Display.fillRect(0, 0, W, BAR_H, TFT_BLACK);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextDatum(top_left);
  M5.Display.setTextColor(TFT_WHITE);
  char s[40];
  if (nowUtc()) fmtTime(s, sizeof s, nowUtc(), "%a %H:%M:%S");
  else strcpy(s, "--:--");
  M5.Display.drawString(s, 4, 2);
  M5.Display.setTextDatum(top_right);
  xSemaphoreTake(lock, portMAX_DELAY);
  if (dataError[0] && !fixMs) {
    strcpy(s, "Data error");
    M5.Display.setTextColor(TFT_RED);
  } else if (!fixMs) {
    strcpy(s, "Asking...");
    M5.Display.setTextColor(TFT_CYAN);
  } else {
    unsigned mins = (millis() - fixMs) / 60000;
    if (!WiFi.isConnected()) snprintf(s, sizeof s, "no Wi-Fi");
    else if (mins == 0) snprintf(s, sizeof s, "updated now");
    else snprintf(s, sizeof s, "updated %u min ago", mins);
    M5.Display.setTextColor(dataError[0] ? TFT_ORANGE : TFT_LIGHTGREY);
  }
  xSemaphoreGive(lock);
  M5.Display.drawString(s, W - 4, 2);
}

static void drawTabs() {
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextDatum(middle_center);
  int tw = W / NSCREEN;
  for (int i = 0; i < NSCREEN; i++) {
    M5.Display.fillRoundRect(i * tw + 2, TAB_Y + 2, tw - 4, TAB_H - 4, 5, i == screen ? 0x2B5F : 0x2104);
    M5.Display.setTextColor(TFT_WHITE);
    M5.Display.drawString(TAB[i], i * tw + tw / 2, TAB_Y + TAB_H / 2);
  }
}

static void button(int x, int y, int w, int h, const char *label, bool on = true) {
  canvas.fillRoundRect(x, y, w, h, 6, on ? 0x3186 : 0x18C3);
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(middle_center);
  canvas.setTextColor(on ? TFT_WHITE : TFT_DARKGREY);
  canvas.drawString(label, x + w / 2, y + h / 2);
}

static void note(const char *s, int y, uint16_t colour = TFT_LIGHTGREY) {
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(top_center);
  canvas.setTextColor(colour);
  canvas.drawString(s, W / 2, y);
}

static const char *emptyNote() {
  if (dataError[0]) return dataError;
  return "Asking the Bureau...";
}

// Draws s in the font, cut to fit width with "..." if it's too long.
static void fitString(const char *s, int x, int y, int width) {
  char t[48];
  snprintf(t, sizeof t, "%s", s);
  while (canvas.textWidth(t) > width && strlen(t) > 4) strcpy(t + strlen(t) - 4, "...");
  canvas.drawString(t, x, y);
}

static const int NEAREST_X = W - 80;                // the "Nearest" button on Now, when one is picked

static void drawNow() {
  const Station *sp = shown();
  if (!sp) { note(emptyNote(), 80); return; }
  const Station &s = *sp;
  char t[64], d[16];
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(TFT_WHITE);
  fitString(s.name, 6, 4, selId[0] ? NEAREST_X - 10 : W - 12);
  if (selId[0]) button(NEAREST_X, 2, 76, 26, "Nearest");
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(TFT_LIGHTGREY);
  fmtDist(d, sizeof d, s.dist);
  snprintf(t, sizeof t, "%s %s, at %s", d, compass(s.brg), s.localTime);
  canvas.setTextColor(fresh(s) ? TFT_LIGHTGREY : TFT_ORANGE);
  canvas.drawString(t, 6, 30);
  int y = 54;
  int w = drawTemp(canvas, s.temp, 6, y, &fonts::FreeSansBold24pt7b, tempColour(s.temp));
  canvas.setFont(&fonts::Font2);
  int x = max(150, 6 + w + 12);
  if (s.feels != NONE) {
    canvas.setTextColor(TFT_LIGHTGREY);
    canvas.drawString("Feels", x, y);
    drawTemp(canvas, s.feels, x + 38, y, &fonts::Font2, TFT_WHITE);
  }
  if (s.tmax != NONE) {
    canvas.setTextColor(TFT_LIGHTGREY);
    canvas.drawString("Max", x, y + 18);
    drawTemp(canvas, s.tmax, x + 38, y + 18, &fonts::Font2, TFT_WHITE);
  }
  if (s.tmin != NONE) {
    canvas.setTextColor(TFT_LIGHTGREY);
    canvas.drawString("Min", x, y + 36);
    drawTemp(canvas, s.tmin, x + 38, y + 36, &fonts::Font2, TFT_WHITE);
  }
  y = 112;
  canvas.setTextDatum(top_left);
  canvas.setTextColor(TFT_LIGHTGREY);
  if (s.weather[0] || s.cloud[0]) {
    snprintf(t, sizeof t, "%s%s%s", s.weather, s.weather[0] && s.cloud[0] ? ", " : "", s.cloud);
    fitString(t, 6, y, W - 12);
  }
  y = 136;
  windArrow(30, y + 22, 22, s.windDeg, TFT_WHITE);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(TFT_WHITE);
  fmtWind(t, sizeof t, s);
  canvas.drawString(t, 62, y + 4);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(TFT_LIGHTGREY);
  if (s.gust != NONE) {
    snprintf(t, sizeof t, "gusts %d km/h", (int)lroundf(s.gust));
    canvas.drawString(t, 62, y + 26);
  }
  y = 190;
  auto line = [&](const char *label, const char *value) {
    canvas.setTextColor(TFT_LIGHTGREY);
    canvas.drawString(label, 6, y);
    canvas.setTextColor(TFT_WHITE);
    canvas.drawString(value, 96, y);
    y += 18;
  };
  if (s.hum != NONE) snprintf(t, sizeof t, "%d%%", (int)lroundf(s.hum));
  else strcpy(t, "-");
  line("Humidity", t);
  if (s.rain != NONE) snprintf(t, sizeof t, "%.1f mm since 9 am", s.rain);
  else strcpy(t, "-");
  line("Rain", t);
  float change, hours;
  if (s.pres == NONE) strcpy(t, "-");
  else if (presTrend(historyOf(s), change, hours))
    snprintf(t, sizeof t, "%.0f hPa, %s", s.pres,
             fabsf(change) < 1 ? "steady" : change > 0 ? "rising" : "falling");
  else snprintf(t, sizeof t, "%.0f hPa", s.pres);
  line("Pressure", t);
}

static void drawNearby() {
  char s[64], d[16], w[24];
  listTop = constrain(listTop, 0, max(0, nStations - ROWS));
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(TFT_LIGHTGREY);
  canvas.drawString("Tap one to pick it", 4, 8);
  button(110, 2, 62, CTRL_H - 4, "Up", listTop > 0);
  button(176, 2, 62, CTRL_H - 4, "Down", listTop + ROWS < nStations);
  if (!nStations) { note(emptyNote(), 80); return; }
  const Station *sh = shown();
  for (int r = 0; r < ROWS && listTop + r < nStations; r++) {
    const Station &st = stations[listTop + r];
    int y = CTRL_H + r * ROW_H;
    if (sh == &st) canvas.fillRect(0, y, W, ROW_H - 2, 0x10A2);
    bool ok = fresh(st);
    canvas.setFont(&fonts::Font2);
    canvas.setTextDatum(top_left);
    canvas.setTextColor(ok ? TFT_WHITE : TFT_DARKGREY);
    fitString(st.name, 4, y + 1, W - 70);
    if (st.temp != NONE) {
      snprintf(s, sizeof s, "%.1f", st.temp);
      int tw = canvas.textWidth(s) + 12;
      drawTemp(canvas, st.temp, W - 4 - tw, y + 1, &fonts::Font2, ok ? tempColour(st.temp) : TFT_DARKGREY);
    }
    fmtDist(d, sizeof d, st.dist);
    fmtWind(w, sizeof w, st);
    if (!ok) snprintf(s, sizeof s, "%s %s, reading from %s", d, compass(st.brg), st.localTime);
    else if (st.rain > 0) snprintf(s, sizeof s, "%s %s, %s, rain %.1f mm", d, compass(st.brg), w, st.rain);
    else snprintf(s, sizeof s, "%s %s, %s", d, compass(st.brg), w);
    canvas.setTextColor(ok ? TFT_LIGHTGREY : TFT_DARKGREY);
    fitString(s, 14, y + 18, W - 18);
  }
}

static const char *MEASURE[] = {"Temp", "Wind", "Rain", "Pressure"};

static float valueOf(const Sample &s, int m) {
  switch (m) {
    case 0: return s.temp;
    case 1: return s.wind;
    case 2: return s.rain;
    default: return s.pres;
  }
}

static void drawTrend() {
  int bw = (W - 8) / 4;
  for (int i = 0; i < 4; i++) {
    canvas.fillRoundRect(4 + i * bw, 2, bw - 4, 28, 6, i == measure ? 0x2B5F : 0x3186);
    canvas.setFont(&fonts::Font2);
    canvas.setTextDatum(middle_center);
    canvas.setTextColor(TFT_WHITE);
    canvas.drawString(MEASURE[i], 4 + i * bw + (bw - 4) / 2, 16);
  }
  const Station *sp = shown();
  if (!sp) { note(emptyNote(), 80); return; }
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(TFT_LIGHTGREY);
  fitString(sp->name, 6, 36, W - 12);
  const History *h = historyOf(*sp);
  int n = 0;
  float lo = 1e9, hi = -1e9;
  for (int i = 0; h && i < h->n; i++) {
    float v = valueOf(h->s[i], measure);
    if (v == NONE) continue;
    if (measure == 1 && h->s[i].gust != NONE) hi = max(hi, h->s[i].gust);
    lo = min(lo, v);
    hi = max(hi, v);
    n++;
  }
  char s[64];
  if (n < 2) {
    note("The trend builds up while the", 90);
    note("app runs: a new reading every", 108);
    note("10 minutes.", 126);
    if (n == 1) {
      char t[16];
      fmtTime(t, sizeof t, h->s[0].utc, "%H:%M");
      snprintf(s, sizeof s, "First one at %s.", t);
      note(s, 154, TFT_DARKGREY);
    } else if (h && h->n) note("This station doesn't report it.", 154, TFT_DARKGREY);
    return;
  }
  // Round the scale out a little, so a flat line sits in the middle.
  float pad = measure == 3 ? 1 : measure == 0 ? 0.5f : 2;
  if (hi - lo < 2 * pad) { float mid = (hi + lo) / 2; lo = mid - pad; hi = mid + pad; }
  if (measure != 0 && measure != 3) lo = 0;
  const int gx = 40, gy = 58, gw = W - gx - 8, gh = AREA_H - gy - 30;
  int64_t t0 = h->s[0].utc, t1 = h->s[h->n - 1].utc;
  if (t1 - t0 < 3600) t1 = t0 + 3600;               // at least an hour across
  canvas.drawRect(gx, gy, gw, gh, 0x4208);
  canvas.setFont(&fonts::Font0);
  canvas.setTextColor(TFT_LIGHTGREY);
  canvas.setTextDatum(middle_right);
  for (int k = 0; k <= 2; k++) {
    float v = lo + (hi - lo) * k / 2;
    int y = gy + gh - lround((double)gh * k / 2);
    snprintf(s, sizeof s, measure == 3 ? "%.0f" : "%.1f", v);
    canvas.drawString(s, gx - 3, y);
    if (k == 1) canvas.drawFastHLine(gx + 1, y, gw - 2, 0x2104);
  }
  canvas.setTextDatum(top_center);
  char t[16];
  fmtTime(t, sizeof t, t0, "%H:%M");
  canvas.drawString(t, gx + 12, gy + gh + 4);
  fmtTime(t, sizeof t, t1, "%H:%M");                 // the right edge: an hour on until there's an hour
  canvas.drawString(t, gx + gw - 12, gy + gh + 4);
  auto px = [&](int64_t u) { return gx + 1 + (int)((double)(u - t0) / (t1 - t0) * (gw - 3)); };
  auto py = [&](float v) { return gy + gh - 2 - (int)lround((v - lo) / (hi - lo) * (gh - 4)); };
  uint16_t colour = measure == 0 ? TFT_YELLOW : measure == 1 ? TFT_CYAN : measure == 2 ? 0x5DDF : TFT_GREEN;
  for (int pass = 0; pass < (measure == 1 ? 2 : 1); pass++) {   // wind: gusts first, dimmer
    int lx = -1, ly = -1;
    for (int i = 0; i < h->n; i++) {
      float v = pass == 0 && measure == 1 ? h->s[i].gust : valueOf(h->s[i], measure);
      if (v == NONE) { lx = -1; continue; }
      int x = px(h->s[i].utc), y = py(v);
      uint16_t c = pass == 0 && measure == 1 ? 0x4208 : colour;
      if (lx >= 0) canvas.drawWideLine(lx, ly, x, y, 1.5f, c);
      else canvas.fillCircle(x, y, 2, c);
      lx = x;
      ly = y;
    }
  }
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(TFT_LIGHTGREY);
  const char *unit = measure == 0 ? "C" : measure == 1 ? "km/h, gusts grey" : measure == 2 ? "mm since 9 am" : "hPa";
  snprintf(s, sizeof s, "%d readings, %s", n, unit);
  canvas.drawString(s, 6, AREA_H - 18);
}

static const char *zoneName();

static void drawInfo() {
  char s[80];
  int y = 6;
  auto line = [&](const char *label, const char *value, uint16_t colour = TFT_WHITE) {
    canvas.setFont(&fonts::Font2);
    canvas.setTextDatum(top_left);
    canvas.setTextColor(TFT_LIGHTGREY);
    canvas.drawString(label, 6, y);
    canvas.setTextColor(colour);
    canvas.drawString(value, 92, y);
    y += 20;
  };
  snprintf(s, sizeof s, "%.2f, %.2f", latDeg, lonDeg);
  line("Location", haveLocation ? s : "not set");
  if (haveLocation && guessed) line("", "guessed from your IP");
  line("Time zone", zoneName());
  line("Wi-Fi", WiFi.isConnected() ? WiFi.SSID().c_str() : "not connected");
  line("Bureau file", fileName[0] ? fileName : stateFile(latDeg, lonDeg));
  if (issued[0]) {
    int64_t t = parseUtc(issued);
    fmtTime(s, sizeof s, t, "%H:%M, %d %b");
    line("Issued", s);
  } else line("Issued", "not yet");
  snprintf(s, sizeof s, "%d, nearest %.1f km", nStations, nStations ? stations[0].dist : 0.0f);
  line("Stations", nStations ? s : "none yet");
  int next = (int32_t)(nextFetchMs - millis()) / 60000;
  snprintf(s, sizeof s, "in %d min", max(0, next) + 1);
  line("Next update", s);
  if (dataError[0]) line("Error", dataError, TFT_RED);
  note("Data (c) Bureau of Meteorology", AREA_H - 76, TFT_LIGHTGREY);
  note("for personal use, not passed on", AREA_H - 58, TFT_DARKGREY);
  button(126, AREA_H - 38, 108, 34, "Setup");
}

static void drawScreen() {
  canvas.fillSprite(TFT_BLACK);
  xSemaphoreTake(lock, portMAX_DELAY);
  switch (screen) {
    case SC_NOW: drawNow(); break;
    case SC_NEARBY: drawNearby(); break;
    case SC_TREND: drawTrend(); break;
    case SC_INFO: drawInfo(); break;
  }
  xSemaphoreGive(lock);
  canvas.pushSprite(0, AREA_Y);
}

// Full-screen messages while starting up.
static void status(const char *a, const char *b = "", uint16_t colour = TFT_WHITE) {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setFont(&fonts::FreeSansBold9pt7b);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(colour);
  M5.Display.drawString(a, W / 2, H / 2 - 12);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextColor(TFT_LIGHTGREY);
  M5.Display.drawString(b, W / 2, H / 2 + 14);
}

// ---- setup page on the board's own Wi-Fi ------------------------------------------------
// Name, rule for the clock (offset from UTC and daylight saving), and the IANA names that
// ip-api.com may give for it. The Bureau only covers Australia.
static const char *ZONES[][3] = {
  {"Sydney, Melbourne", "AEST-10AEDT,M10.1.0,M4.1.0/3",
   " Australia/Sydney Australia/Melbourne Australia/Canberra Australia/Currie "},
  {"Hobart", "AEST-10AEDT,M10.1.0,M4.1.0/3", " Australia/Hobart "},
  {"Brisbane", "AEST-10", " Australia/Brisbane Australia/Lindeman "},
  {"Adelaide", "ACST-9:30ACDT,M10.1.0,M4.1.0/3", " Australia/Adelaide Australia/Broken_Hill "},
  {"Darwin", "ACST-9:30", " Australia/Darwin "},
  {"Perth", "AWST-8", " Australia/Perth "},
  {"Lord Howe Island", "<+1030>-10:30<+11>-11,M10.1.0,M4.1.0", " Australia/Lord_Howe "},
};

// Rough location and time zone from the board's internet address, via ip-api.com (free, no
// key, plain HTTP only). Usually right to the city. Leaves zone empty if it isn't in the list.
static bool guessLocation(float &lat, float &lon, char *zone, size_t zoneLen) {
  WiFiClient client;
  HTTPClient http;
  if (!http.begin(client, "http://ip-api.com/json/?fields=status,lat,lon,timezone")) return false;
  http.setTimeout(8000);
  int code = http.GET();
  String body = code == 200 ? http.getString() : String();
  http.end();
  int a = body.indexOf("\"lat\":"), b = body.indexOf("\"lon\":"), c = body.indexOf("\"timezone\":\"");
  if (body.indexOf("success") < 0 || a < 0 || b < 0) return false;
  lat = body.substring(a + 6).toFloat();
  lon = body.substring(b + 6).toFloat();
  zone[0] = 0;
  if (c >= 0) {
    String name = " " + body.substring(c + 12, body.indexOf('"', c + 12)) + " ";
    for (auto &z : ZONES)
      if (strstr(z[2], name.c_str())) { strncpy(zone, z[1], zoneLen - 1); zone[zoneLen - 1] = 0; }
  }
  return true;
}

static const char *zoneName() {
  for (auto &z : ZONES)
    if (!strcmp(z[1], tz)) return z[0];
  return tz;
}

static void runSetupPortal() {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setFont(&fonts::FreeSansBold9pt7b);
  M5.Display.setTextDatum(top_center);
  M5.Display.setTextColor(TFT_WHITE);
  M5.Display.drawString("Setup", W / 2, 10);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextColor(TFT_LIGHTGREY);
  M5.Display.drawString("Scan to join this board's Wi-Fi,", W / 2, 36);
  M5.Display.drawString("or join Local-Weather", W / 2, 54);
  char qr[64];
  snprintf(qr, sizeof qr, "WIFI:T:nopass;S:%s;;", AP_NAME);
  // A white border round the code (its "quiet zone", 4 modules): phone cameras can't find a
  // code drawn edge to edge on a black screen.
  M5.Display.fillRect((W - 170) / 2, 70, 170, 170, TFT_WHITE);
  M5.Display.qrcode(qr, (W - 138) / 2, 86, 138);
  M5.Display.drawString("Fill in the page that opens.", W / 2, 248);
  M5.Display.drawString("If none opens, go to 192.168.4.1", W / 2, 266);
  M5.Display.drawString("Closes after 10 minutes.", W / 2, 286);

  float lat = latDeg, lon = lonDeg;
  bool known = haveLocation;
  if (!known && WiFi.isConnected()) {
    M5.Display.drawString("Looking up your rough location...", W / 2, 304);
    char zone[48];
    if (guessLocation(lat, lon, zone, sizeof zone)) { known = true; if (zone[0]) strcpy(tz, zone); }
    M5.Display.fillRect(0, 303, W, 17, TFT_BLACK);
  }
  char latS[16], lonS[16];
  snprintf(latS, sizeof latS, known ? "%.2f" : "", lat);
  snprintf(lonS, sizeof lonS, known ? "%.2f" : "", lon);
  static String zoneHtml;
  zoneHtml = "<br><label>Time zone</label><select onchange=\"document.getElementById('tz').value=this.value\">";
  for (auto &z : ZONES)
    zoneHtml += String("<option value='") + z[1] + "'" + (strcmp(z[1], tz) ? "" : " selected") + ">" + z[0] + "</option>";
  zoneHtml += "</select>";
  WiFiManagerParameter intro("<p>Your rough location, to 2 decimal places, is enough: it stays on this board. "
                             "South is negative, e.g. Sydney is -33.87, 151.21. Leave it blank and the board "
                             "guesses it from your internet address once it's online.</p>");
  WiFiManagerParameter latP("lat", "Latitude", latS, 15, "type='number' step='any'");
  WiFiManagerParameter lonP("lon", "Longitude", lonS, 15, "type='number' step='any'");
  WiFiManagerParameter zoneP(zoneHtml.c_str());
  WiFiManagerParameter tzP("tz", "Time zone rule (filled in from the list)", tz, 47);

  WiFiManager wm;
  wm.setTitle("Local weather");
  wm.setParamsPage(true);                            // location on its own page: no need to retype Wi-Fi
  std::vector<const char *> menu = {"wifi", "param", "exit"};
  wm.setMenu(menu);
  wm.addParameter(&intro);
  wm.addParameter(&latP);
  wm.addParameter(&lonP);
  wm.addParameter(&zoneP);
  wm.addParameter(&tzP);
  wm.setBreakAfterConfig(true);
  wm.setConfigPortalTimeout(600);
  auto save = [&] {
    if (strlen(latP.getValue()) && strlen(lonP.getValue()))
      saveSettings(atof(latP.getValue()), atof(lonP.getValue()), tzP.getValue(), false);
    else if (strlen(tzP.getValue())) {
      prefs.begin("weather", false);
      prefs.putString("tz", tzP.getValue());
      prefs.end();
    }
  };
  wm.setSaveConfigCallback(save);
  wm.setSaveParamsCallback([&] { save(); wm.stopConfigPortal(); });
  wm.startConfigPortal(AP_NAME);
  status("Restarting", "", TFT_CYAN);
  delay(1000);
  ESP.restart();
}

static bool connectWifi() {
  status("Joining Wi-Fi", "");
  WiFi.mode(WIFI_STA);
  WiFi.begin();                                      // the network saved by the setup page
  for (int i = 0; i < 150 && !WiFi.isConnected(); i++) delay(100);
  return WiFi.isConnected();
}

static void setClock() {
  status("Setting the clock", "pool.ntp.org");
  configTzTime(tz, "pool.ntp.org", "time.google.com");
  for (int i = 0; i < 100 && time(nullptr) < 1700000000; i++) delay(100);
}

// ---- touch and serial -------------------------------------------------------------------
static void touch(int x, int y) {
  if (y >= TAB_Y) {
    screen = min(x / (W / NSCREEN), NSCREEN - 1);
    drawTabs();
    drawScreen();
    return;
  }
  int ay = y - AREA_Y;
  xSemaphoreTake(lock, portMAX_DELAY);
  if (screen == SC_NOW) {
    if (selId[0] && x >= NEAREST_X && ay < 32) { selId[0] = 0; saveChoice(); }
  } else if (screen == SC_NEARBY) {
    if (ay < CTRL_H) {
      if (x >= 176) listTop += ROWS;
      else if (x >= 110) listTop -= ROWS;
    } else {
      int r = listTop + (ay - CTRL_H) / ROW_H;
      if (r < nStations) {
        strcpy(selId, stations[r].id);
        saveChoice();
        screen = SC_NOW;
      }
    }
  } else if (screen == SC_TREND) {
    if (ay < 32) {
      measure = constrain((x - 4) / ((W - 8) / 4), 0, 3);
      saveChoice();
    }
  } else if (screen == SC_INFO && ay >= AREA_H - 40 && x >= 120) {
    xSemaphoreGive(lock);
    runSetupPortal();                                // restarts when done
  }
  xSemaphoreGive(lock);
  drawTabs();
  drawScreen();
}

static void screenshot() {
  static uint16_t row[W];
  Serial.printf("SHOT %d %d\n", W, H);
  for (int y = 0; y < H; y++) {
    M5.Display.readRect(0, y, W, 1, row);
    Serial.write((const uint8_t *)row, W * 2);
  }
  Serial.flush();
}

static void printStats() {
  xSemaphoreTake(lock, portMAX_DELAY);
  Serial.printf("--- %s issued %s, %d stations, %d histories, PSRAM %u free, heap %u free\n", fileName, issued,
                nStations, nHist, (unsigned)ESP.getFreePsram(), (unsigned)ESP.getFreeHeap());
  if (dataError[0]) Serial.printf("--- error: %s\n", dataError);
  for (int i = 0; i < nStations && i < 15; i++) {
    const Station &s = stations[i];
    const History *h = historyOf(s);
    Serial.printf("  %5.1f km %-3s %-30s %s %6.1f C  hum %4.0f  wind %-4s %4.0f gust %4.0f  rain %5.1f  %6.1f hPa  %d kept\n",
                  s.dist, compass(s.brg), s.name, s.localTime, s.temp, s.hum, s.windDir, s.wind, s.gust, s.rain, s.pres,
                  h ? h->n : 0);
  }
  xSemaphoreGive(lock);
}

static int fakeX = -1, fakeY = -1;
static bool clicked(int &x, int &y) {
  static char line[24];
  static int len;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      line[len] = 0;
      if (!strcmp(line, "shot")) screenshot();
      if (!strcmp(line, "stats")) printStats();
      if (!strcmp(line, "fetch")) nextFetchMs = millis();
      if (!strncmp(line, "tap ", 4)) sscanf(line + 4, "%d %d", &fakeX, &fakeY);
      len = 0;
    } else if (len < 23) line[len++] = c;
  }
  M5.update();
  if (fakeX >= 0) { x = fakeX; y = fakeY; fakeX = -1; return true; }
  auto t = M5.Touch.getDetail();
  if (!t.wasClicked()) return false;
  x = t.x;
  y = t.y;
  return true;
}

void setup() {
  M5.begin();
  Serial.begin(115200);
  M5.Display.setRotation(1);                         // portrait on the CoreS3, as the other demos
  canvas.createSprite(W, AREA_H);
  lock = xSemaphoreCreateMutex();
  stations = (Station *)bigAlloc(MAX_ST * sizeof(Station));
  incoming = (Station *)bigAlloc(MAX_ST * sizeof(Station));
  hist = (History *)bigAlloc(MAX_HIST * sizeof(History));
  loadSettings();
  if (!connectWifi()) {
    status(haveLocation ? "Can't join Wi-Fi" : "Welcome", "Opening setup...", haveLocation ? TFT_RED : TFT_WHITE);
    delay(2000);
    runSetupPortal();                                // restarts when done
  }
  if (!haveLocation) {                               // left blank in setup: guess it, change it in Setup
    status("Looking up your rough location", "ip-api.com");
    char zone[48];
    float lat, lon;
    if (!guessLocation(lat, lon, zone, sizeof zone)) runSetupPortal();
    saveSettings(lat, lon, zone, true);
    loadSettings();
  }
  setClock();                                        // for the clock and the age of readings
  nextFetchMs = millis();
  xTaskCreatePinnedToCore(netTask, "net", 8192, nullptr, 1, nullptr, 0);
  M5.Display.fillScreen(TFT_BLACK);
  drawBar();
  drawTabs();
  drawScreen();
}

void loop() {
  static uint32_t lastDraw, lastGen;
  uint32_t ms = millis();
  int x, y;
  if (clicked(x, y)) touch(x, y);
  // The bar's clock every second; the screen when new readings arrive, or every 30 s for ages.
  static uint32_t lastBar;
  if (ms - lastBar >= 1000) { lastBar = ms; drawBar(); }
  if (ms - lastDraw >= 30000 || lastGen != dataGen) {
    lastGen = dataGen;
    lastDraw = ms;
    drawScreen();
  }
  delay(5);
}
