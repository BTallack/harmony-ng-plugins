/* Weather for the Weather app of the touchscreen remotes, from Open-Meteo (no account, no key).
 *
 * The remotes have no network, so the Hub fetches the forecast every 15 minutes with its own HTTPS
 * client (hub_fetch, which checks the server's certificate) and reports it as the state of the
 * plugin's device. The state's text fields carry the numbers (127 bytes each):
 *   app     the place's name
 *   title   "64°F Partly Cloudy"
 *   artist  "w1 <minutes since 1970> <UTC offset, minutes> <code> <temp> <feels like>|<hour> <code>,<temp>,<rain %> ..."
 *           (the next 6 hours, <hour> being the first one's), then a count of the Refresh commands: the Hub
 *           sends an event only for a state that changed, and Refresh is how the app asks for one
 *   album   "<wind> <humidity> <rain % now> <F|C> <sunrise> <sunset>|<code>,<high>,<low>,<rain %> ..."
 *           (today and the next 5 days)
 * A code is Open-Meteo's weather code, plus 100 at night; sunrise and sunset are minutes of the day. */
#include <sys/wait.h>
#include "plugin.h"
#include "hub_devices.h"

#define ID "weather"
#define PLACES 4
#ifndef FETCH_MS
#define FETCH_MS (15 * 60 * 1000)
#endif
#ifndef RETRY_MIN_MS
#define RETRY_MIN_MS 30000
#endif
#define FETCH_MAX_MS 40000
#ifndef KEEP_MS
#define KEEP_MS (6 * 3600 * 1000) /* weather older than this is not reported any more */
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#ifndef REFRESH_MS
#define REFRESH_MS 300000 /* the Refresh command fetches when the weather is older than this */
#endif
#define FIELD 128

typedef struct {
    int used, seen, celsius, fails, have_pos, count; /* count: Refresh commands, so that each changes the report */
    char id[64], place[96], label[64];
    char lat[16], lon[16], town[64];
    uint64_t next, got; /* when to fetch, when the last good answer came (0: none) */
    char title[FIELD], artist[FIELD - 3], album[FIELD]; /* artist: room for the count */
} place_t;

static place_t s_places[PLACES];
static int s_fd, s_changed, s_listed;
static char s_out[128];

/* ---- JSON: only what Open-Meteo's answers need ---- */

/* The inside of the object "key":{...} that has no object in it */
static const char *section(const char *json, const char *key, const char **end) {
    char pat[40];
    snprintf(pat, sizeof(pat), "\"%s\":{", key);
    const char *p = strstr(json, pat);
    if (!p) return NULL;
    p += strlen(pat);
    *end = strchr(p, '}');
    return *end ? p : NULL;
}

/* Value i of "key":[...] (or the value of "key" itself, i 0) in p..end; NULL for null or missing */
static const char *value_at(const char *p, const char *end, const char *key, int i) {
    char pat[48];
    int n = snprintf(pat, sizeof(pat), "\"%s\":", key);
    p = strstr(p, pat);
    if (!p || p >= end) return NULL;
    p += n;
    if (*p == '[') p++;
    else if (i) return NULL;
    for (; i > 0; i--) {
        while (p < end && *p != ',' && *p != ']') p++;
        if (p >= end || *p == ']') return NULL;
        p++;
    }
    return *p == ']' || strncmp(p, "null", 4) == 0 ? NULL : p;
}

static int num_at(const char *p, const char *end, const char *key, int i, int lo, int hi, int *out) {
    const char *v = value_at(p, end, key, i);
    char *stop;
    if (!v) return 0;
    double d = strtod(v, &stop);
    if (stop == v || !(d > -100000 && d < 100000)) return 0;
    int r = (int)(d < 0 ? d - 0.5 : d + 0.5);
    *out = r < lo ? lo : r > hi ? hi : r;
    return 1;
}

/* Minutes of the day of "2026-12-27T06:44"; the hour alone is /60 */
static int clock_at(const char *p, const char *end, const char *key, int i, int *out) {
    const char *v = value_at(p, end, key, i);
    int h, m;
    if (!v || sscanf(v, "\"%*4d-%*2d-%*2dT%2d:%2d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return 0;
    *out = h * 60 + m;
    return 1;
}

static const char *words(int code) {
    switch (code) {
        case 0: return "Clear Sky";
        case 1: return "Mostly Clear";
        case 2: return "Partly Cloudy";
        case 3: return "Cloudy";
        case 45: return "Fog";
        case 48: return "Icy Fog";
        case 51: return "Light Drizzle";
        case 53: return "Drizzle";
        case 55: return "Heavy Drizzle";
        case 56: case 57: return "Freezing Drizzle";
        case 61: return "Light Rain";
        case 63: return "Rain";
        case 65: return "Heavy Rain";
        case 66: case 67: return "Freezing Rain";
        case 71: return "Light Snow";
        case 73: return "Snow";
        case 75: return "Heavy Snow";
        case 77: return "Snow Grains";
        case 80: return "Light Showers";
        case 81: return "Showers";
        case 82: return "Heavy Showers";
        case 85: return "Snow Showers";
        case 86: return "Heavy Snow Showers";
        case 95: return "Thunderstorm";
        case 96: case 99: return "Storm With Hail";
        default: return "Unknown";
    }
}

/* The forecast into the place's three texts. 1 when all of it was there; else nothing changes. */
static int take_forecast(place_t *w, const char *json, long now_min) {
    const char *ce, *he, *de, *c = section(json, "current", &ce), *h = section(json, "hourly", &he),
               *d = section(json, "daily", &de);
    int offset, code, day, temp, feels, wind, hum, rain, sunrise, sunset, first, v[4], n;
    char artist[FIELD - 3], album[FIELD];
    if (!c || !h || !d || !num_at(json, json + strlen(json), "utc_offset_seconds", 0, -50400, 50400, &offset)) return 0;
    if (!num_at(c, ce, "weather_code", 0, 0, 99, &code) || !num_at(c, ce, "is_day", 0, 0, 1, &day) ||
        !num_at(c, ce, "temperature_2m", 0, -99, 199, &temp) || !num_at(c, ce, "apparent_temperature", 0, -99, 199, &feels) ||
        !num_at(c, ce, "wind_speed_10m", 0, 0, 999, &wind) || !num_at(c, ce, "relative_humidity_2m", 0, 0, 100, &hum) ||
        !clock_at(d, de, "sunrise", 0, &sunrise) || !clock_at(d, de, "sunset", 0, &sunset) ||
        !clock_at(h, he, "time", 1, &first))
        return 0;
    /* the first hour of the list is the running one */
    if (!num_at(h, he, "precipitation_probability", 0, 0, 100, &rain)) rain = 0;
    n = snprintf(artist, sizeof(artist), "w1 %ld %d %d %d %d|%d", now_min, offset / 60, code + (day ? 0 : 100), temp, feels, first / 60);
    for (int i = 1; i <= 6; i++) {
        if (!num_at(h, he, "weather_code", i, 0, 99, &v[0]) || !num_at(h, he, "is_day", i, 0, 1, &v[1]) ||
            !num_at(h, he, "temperature_2m", i, -99, 199, &v[2]))
            return 0;
        if (!num_at(h, he, "precipitation_probability", i, 0, 100, &v[3])) v[3] = 0;
        n += snprintf(artist + n, sizeof(artist) - (size_t)n, " %d,%d,%d", v[0] + (v[1] ? 0 : 100), v[2], v[3]);
        if (n >= (int)sizeof(artist)) return 0;
    }
    n = snprintf(album, sizeof(album), "%d %d %d %c %d %d|", wind, hum, rain, w->celsius ? 'C' : 'F', sunrise, sunset);
    for (int i = 0; i <= 5; i++) {
        if (!num_at(d, de, "weather_code", i, 0, 99, &v[0]) || !num_at(d, de, "temperature_2m_max", i, -99, 199, &v[1]) ||
            !num_at(d, de, "temperature_2m_min", i, -99, 199, &v[2]))
            return 0;
        if (!num_at(d, de, "precipitation_probability_max", i, 0, 100, &v[3])) v[3] = 0;
        n += snprintf(album + n, sizeof(album) - (size_t)n, "%s%d,%d,%d,%d", i ? " " : "", v[0], v[1], v[2], v[3]);
        if (n >= (int)sizeof(album)) return 0;
    }
    snprintf(w->title, sizeof(w->title), "%d\xC2\xB0%c %s", temp, w->celsius ? 'C' : 'F', words(code));
    strcpy(w->artist, artist);
    strcpy(w->album, album);
    return 1;
}

/* ---- the place ---- */

/* "41.9,-87.6" (or with a space): kept with two decimals, about 1 km */
static int read_position(const char *s, char *lat, char *lon, size_t sz) {
    double a, b;
    int n = 0;
    if ((sscanf(s, " %lf , %lf %n", &a, &b, &n) != 2 && sscanf(s, " %lf %lf %n", &a, &b, &n) != 2) || !n || s[n]) return 0;
    if (!(a >= -90 && a <= 90 && b >= -180 && b <= 180)) return 0;
    snprintf(lat, sz, "%.2f", a);
    snprintf(lon, sz, "%.2f", b);
    return 1;
}

static void url_text(const char *s, char *out, size_t sz) {
    size_t n = 0;
    for (; *s && n + 4 < sz; s++) {
        if (isalnum((unsigned char)*s)) out[n++] = *s;
        else n += (size_t)snprintf(out + n, sz - n, "%%%02X", (unsigned char)*s);
    }
    out[n] = '\0';
}

/* "Paris, France": the town and what must follow it (country, code, or state; may be empty) */
static void split_place(const char *place, char *town, size_t tsz, char *where, size_t wsz) {
    const char *comma = strchr(place, ',');
    snprintf(town, tsz, "%.*s", comma ? (int)(comma - place) : (int)strlen(place), place);
    while (comma && (*comma == ',' || *comma == ' ')) comma++;
    snprintf(where, wsz, "%s", comma ? comma : "");
    for (size_t n = strlen(where); n && where[n - 1] == ' ';) where[--n] = '\0';
}

/* "AL" and "Alabama": the search gives a state's name only, in the US people write its code */
static int us_state(const char *code, const char *name) {
    static const char all[] =
        "AL Alabama|AK Alaska|AZ Arizona|AR Arkansas|CA California|CO Colorado|CT Connecticut|DE Delaware|DC District of Columbia|"
        "FL Florida|GA Georgia|HI Hawaii|ID Idaho|IL Illinois|IN Indiana|IA Iowa|KS Kansas|KY Kentucky|LA Louisiana|ME Maine|"
        "MD Maryland|MA Massachusetts|MI Michigan|MN Minnesota|MS Mississippi|MO Missouri|MT Montana|NE Nebraska|NV Nevada|"
        "NH New Hampshire|NJ New Jersey|NM New Mexico|NY New York|NC North Carolina|ND North Dakota|OH Ohio|OK Oklahoma|"
        "OR Oregon|PA Pennsylvania|RI Rhode Island|SC South Carolina|SD South Dakota|TN Tennessee|TX Texas|UT Utah|VT Vermont|"
        "VA Virginia|WA Washington|WV West Virginia|WI Wisconsin|WY Wyoming|";
    size_t n = strlen(name);
    if (strlen(code) != 2 || !n) return 0;
    for (const char *p = all; *p; p = strchr(p, '|') + 1)
        if (strncasecmp(p, code, 2) == 0) return strncmp(p + 3, name, n) == 0 && p[3 + n] == '|';
    return 0;
}

/* The first town of the search's answer that is where the user said. 1 when there is one. */
static int take_town(place_t *w, const char *json) {
    static const char *const keys[] = { "country", "country_code", "admin1", "admin2" };
    char town[96], where[96];
    split_place(w->place, town, sizeof(town), where, sizeof(where));
    const char *p = strstr(json, "\"results\":[");
    while (p && (p = strstr(p, "{\"id\":")) != NULL) {
        const char *end = strchr(p + 1, '}');
        char one[8192], lat[24], text[96]; /* a big city lists all its post codes */
        if (!end) return 0;
        if ((size_t)(end - p) >= sizeof(one)) {
            p = end;
            continue;
        }
        snprintf(one, sizeof(one), "%.*s", (int)(end - p), p);
        int fits = !where[0];
        for (size_t k = 0; !fits && k < sizeof(keys) / sizeof(keys[0]); k++) {
            plg_json_str(one, keys[k], text, sizeof(text));
            fits = strcasecmp(text, where) == 0;
        }
        plg_json_str(one, "country_code", lat, sizeof(lat));
        plg_json_str(one, "admin1", text, sizeof(text));
        fits = fits || (strcmp(lat, "US") == 0 && us_state(where, text));
        const char *la = value_at(one, one + strlen(one), "latitude", 0), *lo = value_at(one, one + strlen(one), "longitude", 0);
        if (fits && la && lo) {
            snprintf(lat, sizeof(lat), "%.10g", strtod(la, NULL));
            snprintf(text, sizeof(text), "%s,%.10g", lat, strtod(lo, NULL));
            plg_json_str(one, "name", w->town, sizeof(w->town));
            return read_position(text, w->lat, w->lon, sizeof(w->lat));
        }
        p = end;
    }
    return 0;
}

/* ---- the Hub's device list ---- */

static void on_device(const char *dev, const char *cfg) {
    char plugin[32], id[64], place[96], label[64];
    plg_json_str(dev, "plugin", plugin, sizeof(plugin));
    plg_json_str(dev, "id", id, sizeof(id));
    if (strcmp(plugin, ID) != 0 || !id[0]) return;
    plg_json_str(cfg, "place", place, sizeof(place));
    plg_json_str(cfg, "label", label, sizeof(label));
    int celsius = plg_json_true(cfg, "celsius");
    place_t *w = NULL;
    for (int i = 0; i < PLACES && !w; i++)
        if (s_places[i].used && strcmp(s_places[i].id, id) == 0) w = &s_places[i];
    for (int i = 0; i < PLACES && !w; i++)
        if (!s_places[i].used) w = &s_places[i];
    if (!w) return;
    if (!w->used || strcmp(w->place, place) != 0 || w->celsius != celsius) {
        memset(w, 0, sizeof(*w));
        w->used = 1;
        w->celsius = celsius;
        strcpy(w->id, id);
        strcpy(w->place, place);
        w->have_pos = read_position(place, w->lat, w->lon, sizeof(w->lat));
        w->next = plg_mono_ms();
        s_changed = 1;
    }
    if (strcmp(w->label, label) != 0) {
        strcpy(w->label, label);
        s_changed = 1;
    }
    w->seen = 1;
}

/* ---- fetching: one hub_fetch at a time, never waited for ---- */

static pid_t s_pid;
static place_t *s_for;
static int s_town; /* the running fetch looks for the town */
static uint64_t s_started;
static char s_for_place[96];

static const char *env_or(const char *name, const char *dflt) {
    const char *v = getenv(name);
    return v && v[0] ? v : dflt;
}

static void start_fetch(place_t *w) {
    char url[900], town[96], where[96], esc[300];
    s_town = !w->have_pos;
    if (s_town) {
        split_place(w->place, town, sizeof(town), where, sizeof(where));
        url_text(town, esc, sizeof(esc));
        snprintf(url, sizeof(url), "%s/v1/search?name=%s&count=20&language=en&format=json",
                 env_or("WEATHER_TOWNS", "https://geocoding-api.open-meteo.com"), esc);
    } else {
        snprintf(url, sizeof(url),
                 "%s/v1/forecast?latitude=%s&longitude=%s"
                 "&current=temperature_2m,apparent_temperature,weather_code,is_day,relative_humidity_2m,wind_speed_10m"
                 "&hourly=temperature_2m,weather_code,is_day,precipitation_probability&forecast_hours=7"
                 "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,sunrise,sunset"
                 "&forecast_days=6&timezone=auto%s",
                 env_or("WEATHER_API", "https://api.open-meteo.com"), w->lat, w->lon,
                 w->celsius ? "" : "&temperature_unit=fahrenheit&wind_speed_unit=mph");
    }
    unlink(s_out);
    fflush(stdout);
    s_pid = fork();
    if (s_pid == 0) {
        const char *bin = env_or("HUB_FETCH", "/data/harmony/bin/hub_fetch");
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        for (int fd = 3; fd < 64; fd++) close(fd);
        setenv("LD_LIBRARY_PATH", "/data/harmony/lib", 1);
        execl(bin, bin, "-T", "20", "--ca", "/data/harmony/cacert.pem", "--max", "32768", "-o", s_out, url, (char *)NULL);
        _exit(127);
    }
    s_started = plg_mono_ms();
    s_for = w;
    strcpy(s_for_place, w->place);
    if (s_pid < 0) {
        s_pid = 0;
        w->next = s_started + RETRY_MIN_MS;
    }
}

static void end_fetch(void) {
    int status;
    uint64_t now = plg_mono_ms();
    if (now - s_started > FETCH_MAX_MS) kill(s_pid, SIGKILL);
    pid_t r = waitpid(s_pid, &status, WNOHANG);
    if (r == 0 || (r < 0 && errno == EINTR)) return;
    s_pid = 0;
    place_t *w = s_for;
    /* the device was removed or moved to another town while the answer was on its way */
    int mine = w->used && strcmp(w->place, s_for_place) == 0 && !!w->have_pos == !s_town;
    static char json[32768 + 1];
    int ok = r > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 && plg_read_file(s_out, json, sizeof(json)) > 0;
    unlink(s_out);
    if (!mine) return;
    if (ok && s_town) {
        w->have_pos = take_town(w, json);
        if (w->have_pos) {
            printf("[+] " ID ": found the town of device %s\n", w->id);
            w->next = now;
            return;
        }
        printf("[-] " ID ": no such town for device %s: try the ZIP code, or \"town, country\"\n", w->id);
        ok = 0;
    } else if (ok) {
        ok = take_forecast(w, json, (long)(time(NULL) / 60));
        if (!ok) printf("[-] " ID ": the forecast for device %s is not complete\n", w->id);
    } else {
        printf("[-] " ID ": open-meteo.com did not answer for device %s\n", w->id);
    }
    if (ok) {
        if (!w->got || w->fails) printf("[+] " ID ": got the weather for device %s\n", w->id);
        w->got = now;
        w->fails = 0;
        w->next = now + FETCH_MS;
        s_changed = 1;
    } else {
        w->next = now + ((uint64_t)RETRY_MIN_MS << (w->fails < 5 ? w->fails : 5)); /* 30 s to 16 min */
        w->fails++;
    }
}

/* ---- the state ---- */

static void report(void) {
    static uint64_t session, seq;
    static char all[3500];
    uint64_t now = plg_mono_ms();
    size_t n = 1;
    if (!session) session = (uint64_t)time(NULL) * 1000ULL;
    strcpy(all, "[");
    for (int i = 0; i < PLACES; i++) {
        place_t *w = &s_places[i];
        char id[140], name[32], app[80];
        if (!w->used) continue;
        int fresh = w->got && now - w->got < KEEP_MS;
        plg_json_escape(w->id, id, sizeof(id));
        /* 31 bytes at most, no half letter at the end */
        const char *src = w->label[0] ? w->label : w->town[0] ? w->town : "Weather";
        size_t len = strlen(src);
        if (len > sizeof(name) - 1)
            for (len = sizeof(name) - 1; len && ((unsigned char)src[len] & 0xC0) == 0x80;) len--;
        snprintf(name, sizeof(name), "%.*s", (int)len, src);
        plg_json_escape(name, app, sizeof(app));
        if (fresh)
            n += (size_t)snprintf(all + n, sizeof(all) - n,
                                  "%s{\"device\":\"%s\",\"available\":true,\"power\":\"unknown\",\"app\":\"%s\",\"title\":\"%s\","
                                  "\"artist\":\"%s %d\",\"album\":\"%s\"}",
                                  n > 1 ? "," : "", id, app, w->title, w->artist, w->count, w->album);
        else
            n += (size_t)snprintf(all + n, sizeof(all) - n, "%s{\"device\":\"%s\",\"available\":false,\"power\":\"unknown\"}",
                                  n > 1 ? "," : "", id);
        if (n + 2 > sizeof(all)) return;
    }
    if (n == 1) return;
    strcpy(all + n, "]");
    plg_state_send(s_fd, ID, session, ++seq, all);
}

static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (!plg_streq(m.command, "Refresh") || !plg_once(&m)) return;
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < PLACES; i++) {
        place_t *w = &s_places[i];
        if (!w->used || strcmp(w->id, m.device_id) != 0) continue;
        if (!w->got || now - w->got >= REFRESH_MS) w->next = now;
        w->count = (w->count + 1) % 100;
        s_changed = 1;
        plg_reply(s_fd, &m, 1, NULL);
        return;
    }
    plg_reply(s_fd, &m, 0, "the plugin does not know this device yet");
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    static inv_t inv = { .fd = -1 };
    uint64_t sent = 0;
    s_fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (s_fd < 0) return 1;
    snprintf(s_out, sizeof(s_out), "%s/weather-answer.json", env_or("WEATHER_TMP", "/tmp/plugins"));
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if (inv.fd < 0 && now >= inv.next) inv_start(&inv);
        struct pollfd p[2] = { { .fd = s_fd, .events = POLLIN }, { .fd = inv.fd, .events = inv.sent ? POLLIN : POLLOUT } };
        int r = poll(p, inv.fd >= 0 ? 2 : 1, s_pid ? 200 : 1000);
        if (r < 0 && errno != EINTR) break;
        if (r > 0 && (p[0].revents & POLLIN) && plg_recv(s_fd, buf, sizeof(buf), 0) > 0) handle(buf);
        if (inv.fd >= 0) {
            if (!inv.sent)
                for (int i = 0; i < PLACES; i++) s_places[i].seen = 0;
            if (inv_step(&inv, r > 0 ? p[1].revents : 0, on_device)) {
                s_listed = 1;
                for (int i = 0; i < PLACES; i++)
                    if (s_places[i].used && !s_places[i].seen) {
                        memset(&s_places[i], 0, sizeof(s_places[i]));
                        s_changed = 1;
                    }
            }
        }
        now = plg_mono_ms();
        if (s_pid) end_fetch();
        for (int i = 0; i < PLACES && !s_pid; i++)
            if (s_places[i].used && s_places[i].place[0] && now >= s_places[i].next) start_fetch(&s_places[i]);
        if (s_listed && ((s_changed && now - sent >= 1100) || now - sent >= HEARTBEAT_MS)) {
            report();
            s_changed = 0;
            sent = now;
        }
    }
    if (s_pid) {
        kill(s_pid, SIGKILL);
        waitpid(s_pid, NULL, 0);
    }
    unlink(s_out);
    close(s_fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
