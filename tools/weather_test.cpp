// Checks firmware/src/weather.h on a Mac with a saved Bureau file.
//   c++ -O2 -std=c++17 -I firmware/src tools/weather_test.cpp -o weather_test
//   ./weather_test LAT LON IDN60920.xml
#include "weather.h"
#include <algorithm>
#include <vector>

static std::vector<Station> got;

int main(int argc, char **argv) {
  if (argc < 4) { fprintf(stderr, "usage: weather_test LAT LON FILE.xml\n"); return 1; }
  double lat = atof(argv[1]), lon = atof(argv[2]);
  printf("state file for %.2f, %.2f: %s\n", lat, lon, stateFile(lat, lon));
  // Spot checks of the borders.
  struct { const char *place; double lat, lon; const char *want; } towns[] = {
    {"Sydney", -33.87, 151.21, "IDN60920"}, {"Melbourne", -37.81, 144.96, "IDV60920"},
    {"Albury", -36.08, 146.92, "IDN60920"}, {"Wodonga", -36.12, 146.89, "IDV60920"},
    {"Mildura", -34.19, 142.16, "IDV60920"}, {"Brisbane", -27.47, 153.03, "IDQ60920"},
    {"Tweed Heads", -28.18, 153.54, "IDN60920"}, {"Coolangatta", -28.17, 153.53, "IDQ60920"},
    {"Canberra", -35.28, 149.13, "IDN60920"}, {"Adelaide", -34.93, 138.6, "IDS60920"},
    {"Perth", -31.95, 115.86, "IDW60920"}, {"Darwin", -12.46, 130.84, "IDD60920"},
    {"Hobart", -42.88, 147.33, "IDT60920"}, {"Mt Isa", -20.73, 139.49, "IDQ60920"},
    {"Broken Hill", -31.95, 141.45, "IDN60920"}, {"Bombala", -36.91, 149.24, "IDN60920"},
    {"Mallacoota", -37.56, 149.75, "IDV60920"},
  };
  int bad = 0;
  for (auto &t : towns) {
    const char *f = stateFile(t.lat, t.lon);
    if (strcmp(f, t.want)) { printf("  WRONG %s: %s, want %s\n", t.place, f, t.want); bad++; }
  }
  printf("borders: %d of %d right\n", (int)(sizeof towns / sizeof *towns) - bad, (int)(sizeof towns / sizeof *towns));

  uint8_t ip[4];
  uint16_t port;
  bool ok = parsePasv("227 Entering Passive Mode (134,178,253,145,195,80).", ip, port);
  printf("pasv: %s %d.%d.%d.%d:%u\n", ok ? "ok" : "FAILED", ip[0], ip[1], ip[2], ip[3], port);
  printf("utc: %lld (want 1765678200)\n", (long long)parseUtc("2025-12-14T02:10:00+00:00"));

  ObsParser p;
  p.onStation = [](const Station &s, void *) { got.push_back(s); };
  LineSplitter sp;
  sp.p = &p;
  FILE *fp = fopen(argv[3], "rb");
  if (!fp) { perror(argv[3]); return 1; }
  uint8_t buf[1460];                                 // arrives in network-sized pieces on the board
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, fp)) > 0) sp.feed(buf, n);
  sp.finish();
  fclose(fp);
  printf("issued %s, %zu stations, %zu bytes each\n", p.issued, got.size(), sizeof(Station));
  for (auto &s : got) distBearing(lat, lon, s.lat, s.lon, s.dist, s.brg);
  std::sort(got.begin(), got.end(), [](const Station &a, const Station &b) { return a.dist < b.dist; });
  for (size_t i = 0; i < got.size() && i < 10; i++) {
    const Station &s = got[i];
    printf("%5.1f km %-3s %-32s %s  %5.1fC feels %5.1f  hum %3.0f  wind %-4s %3.0f gust %4.0f  rain %5.1f  %7.1f hPa  max %5.1f min %5.1f  %s %s\n",
           s.dist, compass(s.brg), s.name, s.localTime, s.temp, s.feels, s.hum, s.windDir, s.wind, s.gust, s.rain,
           s.pres, s.tmax, s.tmin, s.cloud, s.weather);
  }
  return bad;
}
