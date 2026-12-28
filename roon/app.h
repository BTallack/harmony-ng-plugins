/* What an app on a screen remote asks (docs/REMOTE_PLUGINS.md of the Hub: the gateway's plugin.call).
 * A question comes as the command "app" with an action and params; its answer is the reply's "data".
 * The radio brings a remote 200 to 450 bytes a second, everything else on it waits meanwhile, and the
 * Hub gives an answer up after 4 s: they are short, and what is longer comes in parts.
 *
 *   now    {"seq"}                what the chosen zone plays; only the time when nothing else changed
 *   zones  {"seq"|"from"}         the zones Roon has, the chosen one first; from: the rest, when "n" says there are more
 *   pick   {"id"}                 choose a zone
 *   move   {"id"}                 move the music there, and choose it: it arrives paused
 *   set    {"shuffle"|"radio"|"repeat"}  0 or 1; repeat 0 off, 1 all, 2 one
 *   open   {"h","key"|"back","zone","at","n"}  a step in one of Roon's lists, with its first rows
 *   page   {"h","at","n"}         more rows of the list that is open
 *   cover  {"key","size","at"}    a part of a cover: the data of a JPEG without its header (jpeg.h), in base64
 *
 * The zone is that of the running activity's Roon device: the Hub is asked which activity runs and
 * which devices it has. A choice belongs to that device, whose keys go to the chosen zone too; the
 * other Roon devices keep theirs. With no such activity the app shows the only Roon device's zone, or
 * none when there are several, and a choice is the app's alone. No choice is kept: it ends with the
 * activity (PowerOff, or another one runs) and when the plugin stops, because another zone can be
 * much louder at the same setting of the amplifier.
 *
 * Nothing here starts music, except an action the user picks in Roon's own lists. */
#include <stdarg.h>
#include "jpeg.h"

#define BROWSE "com.roonlabs.browse:1"
#define IMAGE "com.roonlabs.image:1"
#define MAX_ALL 32
#define MAX_ASKS 4
#define APP_DATA 440              /* the most bytes of an answer's data, */
#define APP_PAGE 360              /* and of one that can come in parts */
#define APP_WAIT_MS 4000          /* the Hub waits 5 s for the answer */
#define COVER_MAX 24576           /* the most bytes Roon may send, */
#define COVER_SMALL 8192          /* and what is made of them */
#define COVER_PART 180            /* bytes, 240 in base64 */
#define HOLD_MS 4000              /* a zone that starts to play this soon after music came is paused */
#define APP_TEXT 72
#define ROW_TEXT 48
#define ACT_FRESH_MS 1000         /* what the Hub said about the running activity counts this long, */
#define ACT_LOOK_MS 2000          /* and is asked for this often while a zone is chosen */
#define ACT_MAX (256 * 1024)      /* the most bytes of the Hub's activities */
#define IMG_KEY 320               /* Roon's picture ids: 32 or 224 characters */

enum { STOPPED, PAUSED, PLAYING };

/* Every zone Roon has */
typedef struct {
    char zone[80], out[80], name[APP_TEXT + 1]; /* out: its first output, whose id stays */
    int state, can_pause, shuffle, radio, repeat;
    char title[APP_TEXT + 1], artist[APP_TEXT + 1], album[APP_TEXT + 1], img[IMG_KEY];
    long elapsed, duration;
    uint64_t elapsed_at;
} all_t;

enum { ASK_NONE, ASK_OPEN, ASK_PAGE, ASK_MOVE, ASK_SET, ASK_COVER };

/* A question that Roon has to answer first */
typedef struct {
    char id[32];
    int kind, req, step;          /* req: Roon's answer that is awaited, 0 none */
    uint64_t at;
    int slot, row, rows;
    char h[20], key[IMG_KEY], to[80], act[32]; /* act: the activity a move was asked in */
    char args[800];
} ask_t;

static all_t s_all[MAX_ALL];
static int s_nall;
static ask_t s_ask[MAX_ASKS];
static char s_pick[80];           /* the output chosen in an app, empty: the device's own zone */
static char s_pick_for[128];      /* the zone of the Roon device it was chosen for, as configured; empty: for the app only */
static char s_act[32];            /* the running activity, empty: not known yet */
static char s_act_dev[64];        /* its Roon device, empty: none */
static uint64_t s_act_at;         /* when the Hub was asked */
static int s_act_stale = 1;       /* the devices or activities may be others now */
static char s_hold[80];
static uint64_t s_hold_until;
static unsigned char s_cover[COVER_SMALL];
static int s_cover_len, s_cover_size, s_cover_w, s_cover_h;
static char s_cover_key[IMG_KEY];

/* The zone a device's commands and state are for */
static const char *follow(const char *want) {
    return s_pick[0] && s_pick_for[0] && strcasecmp(s_pick_for, want) == 0 ? s_pick : want;
}

static void pick_end(void) {
    if (s_pick[0]) s_dirty = 1;
    s_pick[0] = s_pick_for[0] = '\0';
}

/* ---- The running activity ---- */

/* The JSON at path on the Hub itself (loopback, no token needed), to be freed; NULL: no answer within a second */
static char *hub_get(const char *path) {
    uint64_t until = plg_mono_ms() + 1000;
    char req[128], *buf = NULL, *body = NULL;
    size_t have = 0, room = 0;
    int fd = plg_tcp_connect("127.0.0.1", HUB_API_PORT, 500);
    if (fd < 0) return NULL;
    int n = snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", path);
    if (plg_send_all(fd, req, (size_t)n) != 0) {
        close(fd);
        return NULL;
    }
    ssize_t got = -1;
    for (;;) {
        if (room - have < 2) {
            char *more = room < ACT_MAX ? realloc(buf, room + 8192) : NULL;
            if (!more) {
                got = -1;
                break;
            }
            buf = more;
            room += 8192;
        }
        uint64_t now = plg_mono_ms();
        struct pollfd p = {.fd = fd, .events = POLLIN};
        got = now < until && poll(&p, 1, (int)(until - now)) > 0 ? recv(fd, buf + have, room - have - 1, 0) : -1;
        if (got <= 0) break;
        have += (size_t)got;
    }
    close(fd);
    if (buf) buf[have] = '\0';
    if (got == 0 && have > 12 && strncmp(buf, "HTTP/1.", 7) == 0 && strncmp(buf + 8, " 200", 4) == 0) body = strstr(buf, "\r\n\r\n");
    if (!body) {
        free(buf);
        return NULL;
    }
    memmove(buf, body + 4, strlen(body + 4) + 1);
    return buf;
}

/* The first Roon device of the activity: in its list of devices, or a step of its start */
static void act_device(const char *act, char *out, size_t sz) {
    const char *ids = val(act, "deviceIds"), *steps = val(act, "startSequence");
    char id[64];
    out[0] = '\0';
    for (const char *p = item(ids, NULL); p && !out[0]; p = item(ids, p)) {
        item_str(p, id, sizeof(id));
        for (int i = 0; i < s_ndev; i++) if (strcmp(s_dev[i].id, id) == 0) snprintf(out, sz, "%s", id);
    }
    for (const char *p = item(steps, NULL); p && !out[0]; p = item(steps, p)) {
        str(p, "deviceId", id, sizeof(id));
        for (int i = 0; i < s_ndev; i++) if (strcmp(s_dev[i].id, id) == 0) snprintf(out, sz, "%s", id);
    }
}

/* Asks the Hub what runs, when the last answer is older than fresh ms. Without an answer the last one counts. */
static void act_look(uint64_t fresh) {
    uint64_t now = plg_mono_ms();
    if (s_act_at && now - s_act_at < fresh) return;
    s_act_at = now;
    char id[32] = "";
    char *o = hub_get("/api/activity");
    if (o) str(o, "activity", id, sizeof(id));
    free(o);
    if (!id[0] || (strcmp(id, s_act) == 0 && !s_act_stale)) return;
    if (strcmp(id, s_act) != 0) {
        if (s_act[0]) pick_end();
        snprintf(s_act, sizeof(s_act), "%s", id);
        s_act_dev[0] = '\0';
        s_act_stale = 1;
    }
    char dev[64] = "";
    if (strcmp(id, "-1") != 0) {
        char one[32];
        o = hub_get("/api/activities");
        const char *all = val(o, "activities");
        if (!all) {
            free(o);
            return;
        }
        for (const char *p = item(all, NULL); p; p = item(all, p)) {
            str(p, "id", one, sizeof(one));
            if (strcmp(one, id) == 0) act_device(p, dev, sizeof(dev));
        }
        free(o);
    }
    if (strcmp(dev, s_act_dev) != 0) pick_end();
    snprintf(s_act_dev, sizeof(s_act_dev), "%s", dev);
    s_act_stale = 0;
}

/* The Hub's devices were read again: a changed activity counts too */
static void act_stale(void) {
    s_act_stale = 1;
}

/* The Roon device of the running activity */
static const dev_t_ *act_dev(void) {
    for (int i = 0; s_act_dev[0] && i < s_ndev; i++) if (strcmp(s_dev[i].id, s_act_dev) == 0) return &s_dev[i];
    return NULL;
}

/* The device whose zone an app starts with */
static const dev_t_ *app_dev(void) {
    const dev_t_ *d = act_dev();
    return d ? d : s_ndev == 1 ? &s_dev[0] : NULL;
}

/* ---- Answers ---- */

static char s_data[APP_DATA + 1];
static size_t s_data_n;

/* 0 when it does not fit: nothing is added */
static int __attribute__((format(printf, 1, 2))) add(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s_data + s_data_n, sizeof(s_data) - s_data_n, fmt, ap);
    va_end(ap);
    if (n < 0 || s_data_n + (size_t)n >= sizeof(s_data)) {
        s_data[s_data_n] = '\0';
        return 0;
    }
    s_data_n += (size_t)n;
    return 1;
}

static const char *esc(const char *s) {
    static char buf[4][6 * APP_TEXT + 8];
    static int k;
    k = (k + 1) % 4;
    plg_json_escape(s, buf[k], sizeof(buf[k]));
    return buf[k];
}

static void data_start(void) {
    s_data_n = 0;
    s_data[0] = '\0';
}

static void answer(const char *id) {
    static char msg[APP_DATA + 128];
    snprintf(msg, sizeof(msg), "{\"id\":\"%s\",\"ok\":true,\"data\":%s}", id, s_data);
    plg_hub_sendto(s_sock, msg);
}

static void refuse(const char *id, const char *why) {
    plg_msg_t m = {0};
    snprintf(m.id, sizeof(m.id), "%s", id);
    plg_reply(s_sock, &m, 0, why);
}

static void ask_end(ask_t *a, const char *why) {
    if (why) refuse(a->id, why);
    else answer(a->id);
    a->kind = ASK_NONE;
}

static void asks_drop(const char *why) {
    for (int i = 0; i < MAX_ASKS; i++) if (s_ask[i].kind) ask_end(&s_ask[i], why);
}

/* A text for the screen: Roon's links "[[123|Miles Davis]]" become their names */
static void text_of(const char *obj, const char *key, char *out, size_t sz) {
    char raw[1024], *w = raw;
    const char *v = val(obj, key);
    out[0] = '\0';
    if (!v || *v != '"') return;
    str(obj, key, raw, sizeof(raw));
    for (const char *p = raw; *p;) {
        size_t digits = strncmp(p, "[[", 2) == 0 ? strspn(p + 2, "0123456789") : 0;
        const char *bar = digits ? p + 2 + digits : NULL, *end = bar && *bar == '|' ? strstr(bar, "]]") : NULL;
        if (!end) {
            *w++ = *p++;
            continue;
        }
        memmove(w, bar + 1, (size_t)(end - bar - 1));
        w += end - bar - 1;
        p = end + 2;
    }
    *w = '\0';
    hub_media_text(raw, out, sz);
}

/* ---- Zones ---- */

static all_t *all_out(const char *out) {
    for (int i = 0; i < s_nall; i++) if (out[0] && strcmp(s_all[i].out, out) == 0) return &s_all[i];
    return NULL;
}

/* The zone the app's device names */
static all_t *all_home(void) {
    const dev_t_ *d = app_dev();
    for (int k = 0; d && d->want[0] && k < MAX_ZONES; k++)
        for (int i = 0; strcmp(s_z[k].want, d->want) == 0 && s_z[k].zone[0] && i < s_nall; i++)
            if (strcmp(s_all[i].zone, s_z[k].zone) == 0) return &s_all[i];
    return NULL;
}

static all_t *chosen(void) {
    all_t *z = all_out(s_pick);
    return z ? z : all_home();
}

static void choose(const char *out) {
    all_t *home = all_home();
    const dev_t_ *d = act_dev();
    pick_end();
    if (!home || strcmp(home->out, out) != 0) {
        snprintf(s_pick, sizeof(s_pick), "%s", out);
        snprintf(s_pick_for, sizeof(s_pick_for), "%s", d ? d->want : "");
    }
    if (s_pick_for[0]) zone_get(s_pick); /* its state is read for the Hub */
    s_dirty = 1;
}

static int stop_music(const all_t *z) {
    char body[256];
    snprintf(body, sizeof(body), "{\"zone_or_output_id\":\"%s\",\"control\":\"%s\"}", esc(z->out), z->can_pause ? "pause" : "stop");
    return request(TRANSPORT "/control", body);
}

static void all_update(const char *arr) {
    for (const char *o = item(arr, NULL); o; o = item(arr, o)) {
        char id[80], v[16];
        str(o, "zone_id", id, sizeof(id));
        int i = 0;
        while (i < s_nall && strcmp(s_all[i].zone, id) != 0) i++;
        if (!id[0] || i == MAX_ALL) continue;
        all_t *z = &s_all[i];
        if (i == s_nall) s_nall++;
        memset(z, 0, sizeof(*z));
        const char *first = item(val(o, "outputs"), NULL), *np = val(o, "now_playing"), *lines = val(np, "three_line"), *set = val(o, "settings");
        snprintf(z->zone, sizeof(z->zone), "%s", id);
        str(first, "output_id", z->out, sizeof(z->out));
        if (!z->out[0]) snprintf(z->out, sizeof(z->out), "%s", id);
        text_of(o, "display_name", z->name, sizeof(z->name));
        str(o, "state", v, sizeof(v));
        z->state = strcmp(v, "playing") == 0 || strcmp(v, "loading") == 0 ? PLAYING : strcmp(v, "paused") == 0 ? PAUSED : STOPPED;
        z->can_pause = yes(o, "is_pause_allowed");
        z->shuffle = yes(set, "shuffle");
        z->radio = yes(set, "auto_radio");
        str(set, "loop", v, sizeof(v));
        z->repeat = strcmp(v, "loop") == 0 ? 1 : strcmp(v, "loop_one") == 0 ? 2 : 0;
        text_of(lines, "line1", z->title, sizeof(z->title));
        text_of(lines, "line2", z->artist, sizeof(z->artist));
        text_of(lines, "line3", z->album, sizeof(z->album));
        if (val(np, "image_key") && *val(np, "image_key") == '"') str(np, "image_key", z->img, sizeof(z->img));
        if (strlen(z->img) == sizeof(z->img) - 1) z->img[0] = '\0'; /* a part of an id is none */
        z->duration = num(np, "length", -1);
        if (z->duration <= 0) z->duration = -1;
        z->elapsed = z->duration > 0 ? num(np, "seek_position", -1) : -1;
        z->elapsed_at = plg_mono_ms();
        if (z->state == PLAYING && s_hold_until > plg_mono_ms() && strcmp(z->out, s_hold) == 0) {
            printf("[*] " ID ": the music moved to '%s' started by itself: paused\n", z->name);
            s_hold_until = 0;
            stop_music(z);
        }
    }
}

static void all_removed(const char *id) {
    for (int i = 0; i < s_nall; i++) {
        if (strcmp(s_all[i].zone, id) != 0) continue;
        memmove(&s_all[i], &s_all[i + 1], sizeof(all_t) * (size_t)(s_nall - i - 1));
        s_nall--;
        return;
    }
}

/* After every message about zones: a chosen zone that is gone is no choice any more */
static void all_check(void) {
    if (s_pick[0] && !all_out(s_pick)) pick_end();
}

static void all_seek(const char *id, long s) {
    for (int i = 0; i < s_nall; i++) {
        if (strcmp(s_all[i].zone, id) != 0 || s_all[i].duration <= 0) continue;
        s_all[i].elapsed = s;
        s_all[i].elapsed_at = plg_mono_ms();
    }
}

static long all_elapsed(const all_t *z) {
    long s = z->elapsed;
    if (s >= 0 && z->state == PLAYING) s += (long)((plg_mono_ms() - z->elapsed_at) / 1000);
    return z->duration > 0 && s > z->duration ? z->duration : s;
}

/* ---- What needs no question to Roon ---- */

#define SUM_START 2166136261u

static uint32_t sum_of(uint32_t sum, const char *p) {
    for (; *p; p++) sum = (sum ^ (unsigned char)*p) * 16777619u;
    return sum;
}

/* What an app calls a picture: Roon's own id is up to 224 characters */
static const char *img_name(const char *img) {
    static char s[20];
    snprintf(s, sizeof(s), "%08x%08x", (unsigned)sum_of(SUM_START, img), (unsigned)sum_of(~SUM_START, img));
    return img[0] ? s : "";
}

/* The answer without what did not change since the app's last one: seq tells */
static void answer_since(const char *id, long seq, long now, const char *time) {
    if (now == seq) data_start();
    else s_data_n--; /* the closing brace */
    add("%s\"seq\":%ld%s}", now == seq ? "{" : ",", now, time);
    answer(id);
}

/* The zone of a device, as configured, for the screen */
static const char *want_text(const dev_t_ *d) {
    static char t[APP_TEXT + 1];
    hub_media_text(d->want, t, sizeof(t));
    return t;
}

/* Texts of up to cut bytes. 0: it does not fit */
static int now_data(const all_t *z, int cut) {
    char t[3][APP_TEXT + 1];
    data_start();
    int ok = add("{\"keys\":%d", act_dev() != NULL);
    if (!z && app_dev()) ok &= add(",\"want\":\"%s\"", esc(want_text(app_dev())));
    if (z) {
        hub_media_text(z->title, t[0], (size_t)cut + 1);
        hub_media_text(z->artist, t[1], (size_t)cut + 1);
        hub_media_text(z->album, t[2], (size_t)cut + 1);
        ok &= add(",\"out\":\"%s\",\"zone\":\"%s\",\"state\":%d,\"shuffle\":%d,\"repeat\":%d,\"radio\":%d,\"len\":%ld", esc(z->out), esc(z->name), z->state,
            z->shuffle, z->repeat, z->radio, z->duration);
        ok &= add(",\"title\":\"%s\",\"artist\":\"%s\",\"album\":\"%s\",\"img\":\"%s\"", esc(t[0]), esc(t[1]), esc(t[2]), img_name(z->img));
    }
    return ok & add("}");
}

static void tell_now(const char *id, long seq) {
    const all_t *z = chosen();
    char when[80];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(when, sizeof(when), ",\"clock\":%d,\"at\":%ld", tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec, z ? all_elapsed(z) : -1);
    static const int cuts[] = {APP_TEXT, 48, 36, 24};
    int most = (int)sizeof(s_data) - 60; /* room for seq and when */
    for (size_t c = 0; c < sizeof(cuts) / sizeof(cuts[0]); c++) {
        if (now_data(z, cuts[c]) && (int)s_data_n <= most) break;
    }
    answer_since(id, seq, (long)(sum_of(SUM_START, s_data) & 0x7FFFFFFF), when);
}

static const all_t *s_first;

static int by_name(const void *a, const void *b) {
    const all_t *x = *(const all_t *const *)a, *y = *(const all_t *const *)b;
    if ((x == s_first) != (y == s_first)) return x == s_first ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->out, y->out);
}

static void tell_zones(const char *id, long seq, long from) {
    const all_t *z[MAX_ALL];
    char one[400], name[ROW_TEXT + 1], title[33];
    uint32_t sum = sum_of(SUM_START, act_dev() ? "1" : "0");
    int n = 0, full = 0;
    for (int i = 0; i < s_nall; i++) z[i] = &s_all[i];
    s_first = chosen();
    qsort(z, (size_t)s_nall, sizeof(z[0]), by_name);
    data_start();
    add("{\"keys\":%d,\"pick\":\"%s\",\"n\":%d,\"zones\":[", act_dev() != NULL, s_first ? esc(s_first->out) : "", s_nall);
    for (int i = 0; i < s_nall; i++) {
        hub_media_text(z[i]->name, name, sizeof(name));
        hub_media_text(z[i]->title, title, sizeof(title));
        snprintf(one, sizeof(one), "{\"i\":\"%s\",\"n\":\"%s\",\"s\":%d,\"t\":\"%s\"}", esc(z[i]->out), esc(name), z[i]->state, esc(title));
        sum = sum_of(sum, one);
        if (i < from || full) continue;
        if (s_data_n + strlen(one) > APP_PAGE - 24 && n) full = 1; /* room for the end */
        else add("%s%s", n++ ? "," : "", one);
    }
    add("]}");
    answer_since(id, from > 0 ? -1 : seq, (long)(sum & 0x7FFFFFFF), "");
}

static void tell_cover(const char *id, long at) {
    static char b64[COVER_PART / 3 * 4 + 8];
    if (at < 0 || at >= s_cover_len) {
        refuse(id, "no such part");
        return;
    }
    size_t n = (size_t)(s_cover_len - at < COVER_PART ? s_cover_len - at : COVER_PART);
    plg_base64(s_cover + at, n, b64, sizeof(b64));
    data_start();
    add("{\"size\":%d,\"at\":%ld", s_cover_len, at);
    if (!at) add(",\"w\":%d,\"h\":%d", s_cover_w, s_cover_h);
    add(",\"d\":\"%s\"}", b64);
    answer(id);
}

/* ---- What Roon answers ---- */

/* The first of the calls a question needs */
static void ask_send(ask_t *a) {
    char body[700];
    switch (a->kind) {
    case ASK_OPEN: a->req = request(BROWSE "/browse", a->args); break;
    case ASK_PAGE:
        snprintf(body, sizeof(body), "{\"hierarchy\":\"%s\",\"multi_session_key\":\"hng-%d\",\"offset\":%d,\"count\":%d}", a->h, a->slot, a->row, a->rows);
        a->req = request(BROWSE "/load", body);
        break;
    case ASK_SET: a->req = request(TRANSPORT "/change_settings", a->args); break;
    case ASK_COVER: a->req = request(IMAGE "/get_image", a->args); break;
    default: break;
    }
}

/* Moving: both zones are silent first, and Roon has said so; then the music goes */
static void ask_move(ask_t *a) {
    all_t *from = all_out(a->key), *to = all_out(a->to);
    if (!from || !to) {
        ask_end(a, "The zone is gone");
        return;
    }
    if (a->step == 0) {
        a->step = 1;
        if (from->state == PLAYING) a->req = stop_music(from);
        if (a->kind && to->state == PLAYING) stop_music(to);
    }
    if (!a->kind || a->step != 1 || from->state == PLAYING || to->state == PLAYING) return;
    char body[800];
    snprintf(body, sizeof(body), "{\"from_zone_or_output_id\":\"%s\",\"to_zone_or_output_id\":\"%s\"}", esc(a->key), esc(a->to));
    a->step = 2;
    a->req = request(TRANSPORT "/transfer_zone", body);
    snprintf(s_hold, sizeof(s_hold), "%s", a->to);
    s_hold_until = plg_mono_ms() + HOLD_MS;
}

/* The questions that wait */
static void asks_work(void) {
    for (int i = 0; i < MAX_ASKS; i++) {
        ask_t *a = &s_ask[i];
        if (!a->kind) continue;
        if (plg_mono_ms() - a->at > APP_WAIT_MS) {
            ask_end(a, a->kind == ASK_MOVE && a->step < 2 ? "Roon did not pause the music: nothing was moved" : "Roon does not answer");
        } else if (a->kind == ASK_MOVE) {
            if (a->step || can_send()) ask_move(a);
        } else if (!a->req && can_send()) {
            ask_send(a);
        }
    }
}

static void tell_rows(ask_t *a, const char *body) {
    const char *list = val(body, "list"), *arr = val(body, "items");
    char title[ROW_TEXT + 1], sub[ROW_TEXT + 1], hint[16];
    text_of(list, "title", title, sizeof(title));
    text_of(list, "subtitle", sub, sizeof(sub));
    str(list, "hint", hint, sizeof(hint));
    data_start();
    add("{");
    if (a->step) add("\"title\":\"%s\",\"sub\":\"%s\",\"level\":%ld,\"act\":%d,", esc(title), esc(sub), num(list, "level", 0), strcmp(hint, "action_list") == 0);
    add("\"count\":%ld,\"at\":%ld,\"items\":[", num(list, "count", 0), num(body, "offset", a->row));
    int n = 0;
    for (const char *o = item(arr, NULL); o && n < a->rows; o = item(arr, o), n++) {
        char key[80] = "";
        const char *k = val(o, "item_key"), *in = val(o, "input_prompt");
        if (k && *k == '"') str(o, "item_key", key, sizeof(key));
        text_of(o, "title", title, sizeof(title));
        text_of(o, "subtitle", sub, sizeof(sub));
        str(o, "hint", hint, sizeof(hint));
        /* l: a list, m: a list of actions, a: an action, x: nothing to pick (a header, or it wants typing) */
        char h = !key[0] || (in && *in == '{') || strcmp(hint, "header") == 0 ? 'x' : strcmp(hint, "action") == 0 ? 'a' : strcmp(hint, "action_list") == 0 ? 'm' : 'l';
        size_t was = s_data_n;
        if (!add("%s{\"k\":\"%s\",\"t\":\"%s\",\"s\":\"%s\",\"h\":\"%c\"}", n ? "," : "", esc(key), esc(title), esc(sub), h) || (n && s_data_n > APP_PAGE - 4)) {
            s_data_n = was;
            s_data[was] = '\0';
            break;
        }
    }
    add("]}");
    ask_end(a, NULL);
}

static void browse_answer(ask_t *a, const char *body) {
    char action[16], msg[APP_TEXT + 1];
    str(body, "action", action, sizeof(action));
    if (strcmp(action, "list") == 0) {
        long count = num(val(body, "list"), "count", 0);
        if (a->row >= count) a->row = 0;
        a->kind = ASK_PAGE;
        a->step = 1; /* what list it is comes too */
        a->req = 0;
        ask_send(a);
        return;
    }
    data_start();
    if (strcmp(action, "message") == 0) {
        text_of(body, "message", msg, sizeof(msg));
        add("{\"msg\":\"%s\",\"err\":%d}", esc(msg), yes(body, "is_error"));
    } else {
        add("{\"done\":1}");
    }
    ask_end(a, NULL);
}

/* Roon's answer to a question. 0 when it is to something else */
static int asks_answer(int req, int ok, const char *name, const char *body, size_t len) {
    ask_t *a = NULL;
    for (int i = 0; i < MAX_ASKS; i++) if (s_ask[i].kind && s_ask[i].req == req) a = &s_ask[i];
    if (!a) return 0;
    if (!ok) {
        char why[100];
        snprintf(why, sizeof(why), "Roon refused: %.80s", name);
        ask_end(a, why);
        return 1;
    }
    switch (a->kind) {
    case ASK_OPEN: browse_answer(a, body); break;
    case ASK_PAGE: tell_rows(a, body); break;
    case ASK_MOVE:
        if (a->step < 2) break; /* paused: the zone's state tells when */
        act_look(0);
        if (strcmp(a->act, s_act) == 0) choose(a->to); /* else its choice has ended already */
        data_start();
        add("{\"done\":1}");
        ask_end(a, NULL);
        break;
    case ASK_COVER:
        s_cover_len = 0;
        if (len > 3 && len <= COVER_MAX) s_cover_len = (int)jpeg_small((const unsigned char *)body, len, s_cover, sizeof(s_cover), &s_cover_w, &s_cover_h);
        if (!s_cover_len) {
            ask_end(a, "Roon has no such picture");
            break;
        }
        s_cover_size = a->rows;
        snprintf(s_cover_key, sizeof(s_cover_key), "%s", a->key);
        tell_cover(a->id, a->row);
        a->kind = ASK_NONE;
        break;
    default:
        data_start();
        add("{\"done\":1}");
        ask_end(a, NULL);
    }
    return 1;
}

/* ---- Questions ---- */

static const char *not_ready(void) {
    if (s_st == ST_READY) return NULL;
    if (!s_ndev) return "Add a Roon Zone device on the Hub first";
    if (not_enabled()) return "In Roon, open Settings, Extensions and press Enable next to Harmony Hub";
    return "The Hub is not connected to Roon";
}

static int hierarchy_ok(const char *h) {
    static const char *const known[] = {"playlists", "albums", "artists", "genres", "internet_radio"};
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) if (strcmp(h, known[i]) == 0) return 1;
    return 0;
}

static const char *ask_new(const char *what, const char *p, const char *buf, ask_t *a) {
    const all_t *z = chosen();
    char zone[80];
    a->slot = (int)num(buf, "slot", 0);
    a->row = (int)num(p, "at", 0);
    a->rows = (int)num(p, "n", 12);
    if (a->row < 0) a->row = 0;
    if (a->rows < 1 || a->rows > 50) a->rows = 12;
    str(p, "h", a->h, sizeof(a->h));
    str(p, "key", a->key, sizeof(a->key));
    if (strcmp(what, "page") == 0 || strcmp(what, "open") == 0) {
        if (!hierarchy_ok(a->h)) return "no such list";
        a->kind = what[0] == 'p' ? ASK_PAGE : ASK_OPEN;
        if (a->kind == ASK_PAGE) return NULL;
        /* what the user picked is meant for the zone that was on the screen */
        str(p, "zone", zone, sizeof(zone));
        if (strcmp(zone, z ? z->out : "") != 0) return "The zone has changed";
        if (a->key[0]) s_hold_until = 0; /* it may be a Play */
        int n = snprintf(a->args, sizeof(a->args), "{\"hierarchy\":\"%s\",\"multi_session_key\":\"hng-%d\"", a->h, a->slot);
        if (z) n += snprintf(a->args + n, sizeof(a->args) - (size_t)n, ",\"zone_or_output_id\":\"%s\"", esc(zone));
        if ((size_t)n >= sizeof(a->args)) return "too long";
        if (a->key[0]) n += snprintf(a->args + n, sizeof(a->args) - (size_t)n, ",\"item_key\":\"%s\"}", esc(a->key));
        else if (num(p, "back", 0)) n += snprintf(a->args + n, sizeof(a->args) - (size_t)n, ",\"pop_levels\":1}");
        else n += snprintf(a->args + n, sizeof(a->args) - (size_t)n, ",\"pop_all\":true}");
        return (size_t)n >= sizeof(a->args) ? "too long" : NULL;
    }
    if (strcmp(what, "set") == 0) {
        static const char *const loops[] = {"disabled", "loop", "loop_one"};
        char set[40];
        long sh = num(p, "shuffle", -1), rd = num(p, "radio", -1), rp = num(p, "repeat", -1);
        if (!z) return "Pick a zone first";
        if (sh == 0 || sh == 1) snprintf(set, sizeof(set), "\"shuffle\":%s", sh ? "true" : "false");
        else if (rd == 0 || rd == 1) snprintf(set, sizeof(set), "\"auto_radio\":%s", rd ? "true" : "false");
        else if (rp >= 0 && rp <= 2) snprintf(set, sizeof(set), "\"loop\":\"%s\"", loops[rp]);
        else return "nothing to set";
        a->kind = ASK_SET;
        snprintf(a->args, sizeof(a->args), "{\"zone_or_output_id\":\"%s\",%s}", esc(z->out), set);
        return NULL;
    }
    if (strcmp(what, "move") == 0) {
        str(p, "id", a->to, sizeof(a->to));
        const all_t *to = all_out(a->to);
        if (!to) return "Roon has no such zone now";
        if (!z || !z->title[0]) return "There is no music to move";
        if (z == to) return "The music is there already";
        a->kind = ASK_MOVE;
        snprintf(a->act, sizeof(a->act), "%s", s_act);
        snprintf(a->key, sizeof(a->key), "%s", z->out);
        return NULL;
    }
    if (strcmp(what, "cover") == 0) {
        long size = num(p, "size", 92);
        const char *img = s_cover_len && strcmp(img_name(s_cover_key), a->key) == 0 ? s_cover_key : NULL;
        for (int i = 0; i < s_nall && !img; i++) if (s_all[i].img[0] && strcmp(img_name(s_all[i].img), a->key) == 0) img = s_all[i].img;
        if (!img) return "no such picture now";
        snprintf(a->key, sizeof(a->key), "%s", img);
        if (a->key[strspn(a->key, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-")] || size < 16 || size > 240) return "no such picture";
        a->rows = (int)size;
        a->kind = ASK_COVER;
        snprintf(a->args, sizeof(a->args), "{\"image_key\":\"%s\",\"scale\":\"fit\",\"width\":%ld,\"height\":%ld,\"format\":\"image/jpeg\"}", a->key, size, size);
        return NULL;
    }
    return "unknown question";
}

static void app_ask(const char *buf, const plg_msg_t *m) {
    char what[24], id[80];
    const char *p = val(buf, "params"), *why = not_ready();
    str(buf, "action", what, sizeof(what));
    if (why) {
        refuse(m->id, why);
        return;
    }
    act_look(strcmp(what, "now") == 0 || strcmp(what, "zones") == 0 || strcmp(what, "page") == 0 || strcmp(what, "cover") == 0 ? ACT_FRESH_MS : 0);
    if (strcmp(what, "now") == 0) {
        tell_now(m->id, num(p, "seq", -1));
        return;
    }
    if (strcmp(what, "zones") == 0) {
        tell_zones(m->id, num(p, "seq", -1), num(p, "from", 0));
        return;
    }
    if (strcmp(what, "pick") == 0) {
        str(p, "id", id, sizeof(id));
        if (!all_out(id)) {
            refuse(m->id, "Roon has no such zone now");
            return;
        }
        choose(id);
        data_start();
        add("{\"done\":1}");
        answer(m->id);
        return;
    }
    ask_t a = {0};
    snprintf(a.id, sizeof(a.id), "%s", m->id);
    a.at = plg_mono_ms();
    why = ask_new(what, p, buf, &a);
    if (!why && a.kind == ASK_COVER && s_cover_len && strcmp(s_cover_key, a.key) == 0 && s_cover_size == a.rows) {
        tell_cover(a.id, a.row);
        return;
    }
    int i = 0;
    while (i < MAX_ASKS && s_ask[i].kind) i++;
    if (!why && i == MAX_ASKS) why = "too many questions at once";
    if (why) refuse(m->id, why);
    else s_ask[i] = a;
}
