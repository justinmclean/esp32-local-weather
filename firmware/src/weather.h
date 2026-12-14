// Reading the Bureau of Meteorology's latest observations, and the sums around them. No
// Arduino calls, so tools/weather_test.cpp can check it on a Mac with a saved file.
//
// The Bureau publishes one XML file per state on its anonymous FTP server, with the latest
// reading from every station in that state, every 10 minutes:
//   ftp://ftp.bom.gov.au/anon/gen/fwo/IDN60920.xml   (New South Wales and the ACT)
// It's about half a megabyte, more than the board wants to hold, so it's read a line at a time
// as it arrives and only the readings are kept.
#pragma once
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <time.h>

static const double DEG = M_PI / 180;
static const float NONE = -999;                      // reading not given

struct Station {
  char id[8];                                        // Bureau station number, e.g. 066214
  char name[40];                                     // "Sydney - Observatory Hill"
  float lat, lon;
  float dist, brg;                                   // km and degrees from you, filled in later
  char localTime[6];                                 // "13:10", in the station's time zone
  int64_t utc;                                       // when the reading was taken, seconds
  float temp, feels, dew, hum;                       // C, C, C, %
  float wind, gust, windDeg;                         // km/h, km/h, degrees from
  char windDir[5];                                   // "ESE", "CALM"
  float rain;                                        // mm since 9 am
  float pres;                                        // hPa, sea level
  float tmax, tmin;                                  // today's so far
  char cloud[24], weather[24];                       // "Partly cloudy", "Haze": only some stations
};

static void clearStation(Station &s) {
  memset(&s, 0, sizeof s);
  s.temp = s.feels = s.dew = s.hum = s.wind = s.gust = s.windDeg = s.rain = s.pres = s.tmax = s.tmin = NONE;
}

// Copies the value of attribute name="..." from line into out. False if it isn't there.
static bool attr(const char *line, const char *name, char *out, size_t n) {
  char key[32];
  snprintf(key, sizeof key, " %s=\"", name);
  const char *p = strstr(line, key);
  if (!p) return false;
  p += strlen(key);
  const char *e = strchr(p, '"');
  if (!e) return false;
  size_t len = (size_t)(e - p) < n - 1 ? (size_t)(e - p) : n - 1;
  memcpy(out, p, len);
  out[len] = 0;
  return true;
}

// Seconds since 1970 from "2026-12-14T02:10:00+00:00" (always UTC in the time-utc attributes).
static int64_t parseUtc(const char *s) {
  int y, mo, d, h, mi, se;
  if (sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
  y -= mo <= 2;                                      // days from civil, Howard Hinnant's method
  int era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  int64_t days = (int64_t)era * 146097 + doe - 719468;
  return days * 86400 + h * 3600 + mi * 60 + se;
}

// Fed the file a line at a time. Calls back with each station once its readings are in.
struct ObsParser {
  Station cur;
  bool in = false;
  char issued[26] = "";                              // when the Bureau made the file, UTC
  void (*onStation)(const Station &, void *) = nullptr;
  void *ctx = nullptr;

  void line(const char *l) {
    char v[64];
    if (!issued[0] && strstr(l, "<issue-time-utc>")) {
      const char *p = strchr(l, '>') + 1;
      size_t n = strcspn(p, "<");
      if (n > sizeof issued - 1) n = sizeof issued - 1;
      memcpy(issued, p, n);
      issued[n] = 0;
    } else if (strstr(l, "<station ")) {
      clearStation(cur);
      in = true;
      attr(l, "bom-id", cur.id, sizeof cur.id);
      if (!attr(l, "description", cur.name, sizeof cur.name)) attr(l, "stn-name", cur.name, sizeof cur.name);
      if (attr(l, "lat", v, sizeof v)) cur.lat = atof(v);
      if (attr(l, "lon", v, sizeof v)) cur.lon = atof(v);
    } else if (in && strstr(l, "<period ")) {
      if (attr(l, "time-utc", v, sizeof v)) cur.utc = parseUtc(v);
      if (attr(l, "time-local", v, sizeof v) && strlen(v) >= 16) { memcpy(cur.localTime, v + 11, 5); cur.localTime[5] = 0; }
    } else if (in && strstr(l, "<element ")) {
      char type[32];
      if (!attr(l, "type", type, sizeof type)) return;
      const char *p = strchr(l, '>');
      if (!p) return;
      p++;
      size_t n = strcspn(p, "<");
      if (n > sizeof v - 1) n = sizeof v - 1;
      memcpy(v, p, n);
      v[n] = 0;
      float f = atof(v);
      if (!strcmp(type, "air_temperature")) cur.temp = f;
      else if (!strcmp(type, "apparent_temp")) cur.feels = f;
      else if (!strcmp(type, "dew_point")) cur.dew = f;
      else if (!strcmp(type, "rel-humidity")) cur.hum = f;
      else if (!strcmp(type, "wind_spd_kmh")) cur.wind = f;
      else if (!strcmp(type, "gust_kmh")) cur.gust = f;
      else if (!strcmp(type, "wind_dir_deg")) cur.windDeg = f;
      else if (!strcmp(type, "wind_dir")) { strncpy(cur.windDir, v, sizeof cur.windDir - 1); }
      else if (!strcmp(type, "rainfall")) cur.rain = f;
      else if (!strcmp(type, "msl_pres")) cur.pres = f;
      else if (!strcmp(type, "pres") && cur.pres == NONE) cur.pres = f;
      else if (!strcmp(type, "maximum_air_temperature")) cur.tmax = f;
      else if (!strcmp(type, "minimum_air_temperature")) cur.tmin = f;
      else if (!strcmp(type, "cloud")) { strncpy(cur.cloud, v, sizeof cur.cloud - 1); }
      else if (!strcmp(type, "weather")) { strncpy(cur.weather, v, sizeof cur.weather - 1); }
    } else if (in && strstr(l, "</station>")) {
      in = false;
      if (cur.utc && onStation) onStation(cur, ctx);
    }
  }
};

// Splits a stream of bytes into lines for the parser. Lines longer than the buffer are cut,
// which only loses the end of an over-long one.
struct LineSplitter {
  char buf[640];
  size_t len = 0;
  ObsParser *p;
  void feed(const uint8_t *d, size_t n) {
    for (size_t i = 0; i < n; i++) {
      char c = (char)d[i];
      if (c == '\n') { buf[len] = 0; p->line(buf); len = 0; }
      else if (c != '\r' && len < sizeof buf - 1) buf[len++] = c;
    }
  }
  void finish() { if (len) { buf[len] = 0; p->line(buf); len = 0; } }
};

// ---- where things are --------------------------------------------------------------------
// Great-circle distance in km and the bearing, degrees clockwise from north.
static void distBearing(double lat1, double lon1, double lat2, double lon2, float &km, float &brg) {
  double p1 = lat1 * DEG, p2 = lat2 * DEG, dl = (lon2 - lon1) * DEG;
  double a = sin((p2 - p1) / 2) * sin((p2 - p1) / 2) + cos(p1) * cos(p2) * sin(dl / 2) * sin(dl / 2);
  km = 2 * 6371.0 * atan2(sqrt(a), sqrt(1 - a));
  double b = atan2(sin(dl) * cos(p2), cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dl)) / DEG;
  brg = fmod(b + 360, 360);
}

static const char *compass(double deg) {
  static const char *P[] = {"N", "NNE", "NE", "ENE", "E", "ESE", "SE", "SSE",
                            "S", "SSW", "SW", "WSW", "W", "WNW", "NW", "NNW"};
  return P[(int)floor(fmod(deg + 371.25, 360) / 22.5) % 16];
}

// The Bureau file for the state a point is in, from rough borders. Near a border the other
// state's stations are left out, which only matters for the few nearest it.
static const char *stateFile(double lat, double lon) {
  if (lat < -39.2) return "IDT60920";                // Tasmania
  if (lon < 129) return "IDW60920";                  // Western Australia
  if (lon < 138) return lat > -26 ? "IDD60920" : "IDS60920";   // Northern Territory, South Australia
  if (lon < 141) return lat > -26 ? "IDQ60920" : "IDS60920";
  if (lat > -29 && !(lon > 153 && lat < -28.17)) return "IDQ60920";   // Queensland, Tweed Heads is NSW
  // Victoria: south of the Murray, then the line from its source to Cape Howe.
  static const float MURRAY[][2] = {{141, -34.0f}, {142.2f, -34.15f}, {143.55f, -35.34f}, {144.75f, -36.13f},
                                    {146.92f, -36.08f}, {148.2f, -36.8f}, {150, -37.5f}};
  if (lon >= 150) return "IDN60920";
  for (int i = 0; i < 6; i++)
    if (lon <= MURRAY[i + 1][0]) {
      float t = (lon - MURRAY[i][0]) / (MURRAY[i + 1][0] - MURRAY[i][0]);
      float border = MURRAY[i][1] + t * (MURRAY[i + 1][1] - MURRAY[i][1]);
      return lat < border ? "IDV60920" : "IDN60920";
    }
  return "IDN60920";
}

// Parses the PASV reply "227 Entering Passive Mode (134,178,253,145,195,80)" into an address and
// port. False if it isn't one.
static bool parsePasv(const char *reply, uint8_t ip[4], uint16_t &port) {
  const char *p = strchr(reply, '(');
  int a[6];
  if (!p || sscanf(p + 1, "%d,%d,%d,%d,%d,%d", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) != 6) return false;
  for (int i = 0; i < 6; i++)
    if (a[i] < 0 || a[i] > 255) return false;
  for (int i = 0; i < 4; i++) ip[i] = (uint8_t)a[i];
  port = (uint16_t)(a[4] * 256 + a[5]);
  return true;
}
