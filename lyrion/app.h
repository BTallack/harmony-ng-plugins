/* What an app on a screen remote asks (docs/REMOTE_PLUGINS.md of the Hub: the gateway's plugin.call).
 * A question comes as the command "app" with "ask" and params; its answer is the reply's "data".
 * The radio brings a remote 200 to 450 bytes a second and everything else on it waits meanwhile: answers
 * are short, and what is longer comes in parts.
 *
 *   now     {"seq"}               what the chosen player does; only the time when nothing else changed
 *   players {"seq"|"from"}        the players, the chosen one first; from: the rest, when "n" says there are more
 *   pick    {"id"}                choose a player
 *   set     {"shuffle"|"repeat"}  shuffle 0 off, 1 songs, 2 albums; repeat 0 off, 1 all, 2 one
 *   open    {"h","key","t"|"back","player","at","n"}  a step in one of the lists, with its first rows; t: the row's name
 *   page    {"h","player","at","n"}  more rows of the list that is open
 *   cover   {"key","size","at"}   a part of a cover: the data of a JPEG without its header (picture.h), in base64
 *
 * The lists (h): favorites, radios, apps, playlists, albums, artists, and queue. Where an app is in them is
 * kept here, for each remote.
 *
 * The player is that of the running activity's Lyrion device: the Hub is asked which activity runs and
 * which devices it has. A choice belongs to that device, whose keys go to the chosen player too; the
 * other Lyrion devices keep theirs. With no such activity the app shows the only Lyrion device's player, or
 * none when there are several, and a choice is the app's alone. No choice is kept: it ends with the
 * activity (PowerOff, or another one runs) and when the plugin stops, because another player can be
 * much louder at the same setting of the amplifier.
 *
 * Nothing here starts music, except Play Now and a track picked in the queue. */
#include <stdarg.h>
#include "picture.h"

#define MAX_ASKS (CALLS - C_ASK)
#define APP_DATA 440              /* the most bytes of an answer's data, */
#define APP_PAGE 360              /* and of one that can come in parts */
#define APP_WAIT_MS 4000          /* the Hub waits 5 s for the answer */
#define COVER_SMALL 8192          /* the most bytes of a cover for the remote */
#define COVER_PART 180            /* bytes, 240 in base64 */
#define APP_TEXT 72
#define ROW_TEXT 48
#define ACT_FRESH_MS 1000         /* what the Hub said about the running activity counts this long, */
#define ACT_LOOK_MS 2000          /* and is asked for this often while a player is chosen */
#define ACT_MAX (256 * 1024)      /* the most bytes of the Hub's activities */
#define MAX_NAV 4
#define DEEP 12
#define KEY 80

enum { ASK_NONE, ASK_PAGE, ASK_LOOK, ASK_DO, ASK_COVER }; /* LOOK: is the track of the queue still in its place? */

/* A question that the server has to answer first */
typedef struct {
    char id[32];
    int kind, sent, head;         /* head: the list's name goes before its rows */
    uint64_t at;
    int nav, row, rows;
    char player[32], img[IMG_PATH], args[400];
    char title[ROW_TEXT + 1];     /* LOOK: the track that was picked */
} ask_t;

/* A level of the lists. Kinds: F a list of a plugin or the favorites, R radios, A apps, P playlists, T a playlist's
 * tracks, L albums, I artists, S an album's tracks, Q the queue, X what can be done with an item */
typedef struct {
    char kind, cmd[32], id[KEY], title[ROW_TEXT + 1];
    char open;                    /* X: the kind of list the item opens, 0 none */
} level_t;

typedef struct {
    int used, slot, depth;
    uint64_t at;
    char h[12], player[32];
    level_t l[DEEP];
} nav_t;

static ask_t s_ask[MAX_ASKS];
static nav_t s_nav[MAX_NAV];
static char s_pick[32];           /* the player chosen in an app, empty: the device's own */
static char s_pick_for[128];      /* the player of the Lyrion device it was chosen for, as configured; empty: for the app only */
static char s_act[32];            /* the running activity, empty: not known yet */
static char s_act_dev[64];        /* its Lyrion device, empty: none */
static uint64_t s_act_at;         /* when the Hub was asked */
static int s_act_stale = 1;       /* the devices or activities may be others now */
static unsigned char s_cover[COVER_SMALL];
static int s_cover_len, s_cover_size, s_cover_w, s_cover_h;
static char s_cover_img[IMG_PATH];

/* The player a device's commands and state are for */
static const char *follow(const char *want) {
    return s_pick[0] && s_pick_for[0] && strcasecmp(s_pick_for, want) == 0 ? s_pick : want;
}

static void pick_end(void) {
    if (s_pick[0]) s_dirty = 1;
    s_pick[0] = s_pick_for[0] = '\0';
}

/* After the players came: a chosen one that is gone is no choice any more */
static void pick_check(void) {
    if (s_pick[0] && !by_id(s_pick)) pick_end();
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

/* The first Lyrion device of the activity: in its list of devices, or a step of its start */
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

/* The Lyrion device of the running activity */
static const dev_t_ *act_dev(void) {
    for (int i = 0; s_act_dev[0] && i < s_ndev; i++) if (strcmp(s_dev[i].id, s_act_dev) == 0) return &s_dev[i];
    return NULL;
}

/* The device whose player an app starts with */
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

static player_t *home(void) {
    const dev_t_ *d = app_dev();
    return d ? by_want(d->want) : NULL;
}

static player_t *chosen(void) {
    player_t *p = by_id(s_pick);
    return p ? p : home();
}

static void choose(const char *id) {
    const player_t *own = home();
    const dev_t_ *d = act_dev();
    pick_end();
    if (!own || strcmp(own->id, id) != 0) {
        snprintf(s_pick, sizeof(s_pick), "%.31s", id);
        snprintf(s_pick_for, sizeof(s_pick_for), "%s", d ? d->want : "");
    }
    s_dirty = 1;
}

/* ---- What needs no question to the server ---- */

#define SUM_START 2166136261u

static uint32_t sum_of(uint32_t sum, const char *p) {
    for (; *p; p++) sum = (sum ^ (unsigned char)*p) * 16777619u;
    return sum;
}

/* What an app calls a picture: its path is long */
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

/* Texts of up to cut bytes. 0: it does not fit */
static int now_data(const player_t *p, int cut) {
    char t[4][APP_TEXT + 1];
    data_start();
    int ok = add("{\"keys\":%d", act_dev() != NULL);
    if (!p && app_dev()) {
        const char *want = app_dev()->want;
        hub_media_text(id_ok(want) && strchr(want, ':') ? "Lyrion" : want, t[0], sizeof(t[0])); /* an id says nothing to anyone */
        ok &= add(",\"want\":\"%s\"", esc(t[0]));
    }
    if (p) {
        hub_media_text(p->title, t[0], (size_t)cut + 1);
        hub_media_text(p->artist, t[1], (size_t)cut + 1);
        hub_media_text(p->album, t[2], (size_t)cut + 1);
        hub_media_text(p->name, t[3], ROW_TEXT + 1);
        ok &= add(",\"pid\":\"%s\",\"player\":\"%s\",\"state\":%d,\"shuffle\":%d,\"repeat\":%d,\"pos\":%d,\"tracks\":%d,\"len\":%ld", p->id, esc(t[3]), p->state,
            p->shuffle, p->repeat, p->pos, p->tracks, p->duration);
        ok &= add(",\"title\":\"%s\",\"artist\":\"%s\",\"album\":\"%s\",\"img\":\"%s\"", esc(t[0]), esc(t[1]), esc(t[2]), img_name(p->img));
    }
    return ok & add("}");
}

static void tell_now(const char *id, long seq) {
    const player_t *p = chosen();
    char when[80];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(when, sizeof(when), ",\"clock\":%d,\"at\":%ld", tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec, p ? elapsed_now(p) : -1);
    static const int cuts[] = {APP_TEXT, 48, 36, 24, 12};
    int most = (int)sizeof(s_data) - 60; /* room for seq and when */
    for (size_t c = 0; c < sizeof(cuts) / sizeof(cuts[0]); c++) {
        if (now_data(p, cuts[c]) && (int)s_data_n <= most) break;
    }
    answer_since(id, seq, (long)(sum_of(SUM_START, s_data) & 0x7FFFFFFF), when);
}

static const player_t *s_first;

static int by_name(const void *a, const void *b) {
    const player_t *x = *(const player_t *const *)a, *y = *(const player_t *const *)b;
    if ((x == s_first) != (y == s_first)) return x == s_first ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->id, y->id);
}

static void tell_players(const char *id, long seq, long from) {
    const player_t *p[MAX_PLAYERS];
    char one[400], name[ROW_TEXT + 1], title[33];
    uint32_t sum = sum_of(SUM_START, act_dev() ? "1" : "0");
    int count = 0, n = 0, full = 0;
    for (int i = 0; i < MAX_PLAYERS; i++) if (s_p[i].id[0]) p[count++] = &s_p[i];
    s_first = chosen();
    qsort(p, (size_t)count, sizeof(p[0]), by_name);
    data_start();
    add("{\"keys\":%d,\"pick\":\"%s\",\"n\":%d,\"players\":[", act_dev() != NULL, s_first ? s_first->id : "", count);
    for (int i = 0; i < count; i++) {
        hub_media_text(p[i]->name, name, sizeof(name));
        hub_media_text(p[i]->state == STOPPED ? "" : p[i]->title, title, sizeof(title));
        snprintf(one, sizeof(one), "{\"i\":\"%s\",\"n\":\"%s\",\"s\":%d,\"t\":\"%s\"}", p[i]->id, esc(name), p[i]->state, esc(title));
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

/* ---- The lists ---- */

static const struct { const char *h, *title; char kind; } ROOTS[] = {{"favorites", "Favorites", 'F'}, {"radios", "Radio", 'R'}, {"apps", "Apps", 'A'}, {"playlists", "Playlists", 'P'},
    {"albums", "Albums", 'L'}, {"artists", "Artists", 'I'}, {"queue", "Queue", 'Q'}};

static const struct { const char *key, *title, *sub, *cmd, *how; } DO[] = {{"x:play", "Play Now", "Replaces the queue", "load", "play"},
    {"x:next", "Play Next", "", "insert", "insert"}, {"x:add", "Add to Queue", "", "add", "add"}};

/* The request for rows of a level. 0: it does not fit */
static int list_query(const level_t *l, int at, int n, char *out, size_t sz) {
    char id[2 * KEY + 8];
    int k = -1;
    plg_json_escape(l->id, id, sizeof(id));
    switch (l->kind) {
    case 'F': k = snprintf(out, sz, "[\"%s\",\"items\",%d,%d%s%s%s]", l->cmd, at, n, id[0] ? ",\"item_id:" : "", id, id[0] ? "\"" : ""); break;
    case 'R': k = snprintf(out, sz, "[\"radios\",%d,%d]", at, n); break;
    case 'A': k = snprintf(out, sz, "[\"apps\",%d,%d]", at, n); break;
    case 'P': k = snprintf(out, sz, "[\"playlists\",%d,%d]", at, n); break;
    case 'T': k = snprintf(out, sz, "[\"playlists\",\"tracks\",%d,%d,\"playlist_id:%s\",\"tags:a\"]", at, n, id); break;
    case 'L': k = snprintf(out, sz, "[\"albums\",%d,%d,\"sort:%s\",\"tags:la\"%s%s%s]", at, n, id[0] ? "yearalbum" : "album", id[0] ? ",\"artist_id:" : "", id, id[0] ? "\"" : ""); break;
    case 'I': k = snprintf(out, sz, "[\"artists\",%d,%d]", at, n); break;
    case 'S': k = snprintf(out, sz, "[\"titles\",%d,%d,\"album_id:%s\",\"sort:tracknum\",\"tags:a\"]", at, n, id); break;
    case 'Q': k = snprintf(out, sz, "[\"status\",%d,%d,\"tags:a\"]", at, n); break;
    default: break;
    }
    return k > 0 && (size_t)k < sz;
}

/* A row: its key (what a pick sends back), texts, and h: l a list, m a list of actions, a an action, x nothing to pick */
static char list_row(const level_t *l, const char *o, int idx, char *key, char *title, char *sub) {
    char id[KEY - 3], type[24], h = 'x';
    sub[0] = '\0';
    str(o, l->kind == 'R' || l->kind == 'A' ? "cmd" : "id", id, sizeof(id));
    if (strlen(id) == sizeof(id) - 1) id[0] = '\0'; /* a part of an id is none */
    str(o, "type", type, sizeof(type));
    char c = 'i';
    switch (l->kind) {
    case 'R': case 'A':
        text_of(o, "name", title, ROW_TEXT + 1);
        c = 'c';
        if (strcmp(type, "xmlbrowser") == 0) h = 'l';
        break;
    case 'F': {
        text_of(o, val(o, "name") ? "name" : "title", title, ROW_TEXT + 1);
        int audio = num(o, "isaudio", 0) == 1, more = num(o, "hasitems", 0) > 0;
        if (strcmp(type, "search") == 0 || strncmp(type, "text", 4) == 0) h = 'x'; /* it wants typing, or is only a text */
        else if (more && (!audio || strcmp(type, "outline") == 0 || strcmp(type, "link") == 0)) h = 'l', c = 'o';
        else if (audio) h = 'm', c = more ? 'b' : 'i';
        break;
    }
    case 'P': text_of(o, "playlist", title, ROW_TEXT + 1); c = 'p'; h = 'm'; break;
    case 'L': text_of(o, "album", title, ROW_TEXT + 1); text_of(o, "artist", sub, ROW_TEXT + 1); c = 'a'; h = 'm'; break;
    case 'I': text_of(o, "artist", title, ROW_TEXT + 1); c = 'r'; h = 'l'; break;
    case 'Q':
        text_of(o, "title", title, ROW_TEXT + 1);
        text_of(o, "artist", sub, ROW_TEXT + 1);
        snprintf(id, sizeof(id), "%ld", num(o, "playlist index", idx));
        c = 'q';
        h = 'a';
        break;
    default: text_of(o, "title", title, ROW_TEXT + 1); text_of(o, "artist", sub, ROW_TEXT + 1); c = 't'; h = 'm'; break;
    }
    if (!id[0]) h = 'x';
    snprintf(key, KEY, "%c:%s", c, id);
    return h;
}

static void list_head(const nav_t *v) {
    const level_t *l = &v->l[v->depth - 1];
    add("\"title\":\"%s\",\"level\":%d,\"act\":%d,", esc(l->title), v->depth - 1, l->kind == 'X');
}

/* 0: the page is full, and the row is not in it */
static int put_row(int n, const char *key, const char *title, const char *sub, char h) {
    size_t was = s_data_n;
    if (add("%s{\"k\":\"%s\",\"t\":\"%s\",\"s\":\"%s\",\"h\":\"%c\"}", n ? "," : "", esc(h == 'x' ? "" : key), esc(title), esc(sub), h) && (!n || s_data_n <= APP_PAGE - 4)) return 1;
    s_data_n = was;
    s_data[was] = '\0';
    return 0;
}

static void tell_rows(ask_t *a, const char *body) {
    const nav_t *v = &s_nav[a->nav];
    const level_t *l = &v->l[v->depth - 1];
    const char *res = val(body, "result"), *arr = NULL;
    static const char *const loops[] = {"loop_loop", "radioss_loop", "appss_loop", "playlists_loop", "playlisttracks_loop", "albums_loop", "artists_loop", "titles_loop", "playlist_loop"};
    for (size_t i = 0; i < sizeof(loops) / sizeof(loops[0]) && !arr; i++) arr = val(res, loops[i]);
    long count = num(res, l->kind == 'Q' ? "playlist_tracks" : "count", 0);
    char key[KEY], title[ROW_TEXT + 1], sub[ROW_TEXT + 1];
    if (!res || *res != '{') {
        ask_end(a, "Lyrion has no such list now");
        return;
    }
    data_start();
    add("{");
    if (a->head) list_head(v);
    add("\"count\":%ld,\"at\":%d,\"items\":[", count, a->row);
    int n = 0;
    for (const char *o = item(arr, NULL); o && n < a->rows; o = item(arr, o), n++) {
        char h = list_row(l, o, a->row + n, key, title, sub);
        if (!put_row(n, key, title, sub, h)) break;
    }
    add("]}");
    ask_end(a, NULL);
}

/* What can be done with an item needs no question */
static void tell_actions(const char *id, const nav_t *v) {
    const level_t *l = &v->l[v->depth - 1];
    int n = 0, all = (int)(sizeof(DO) / sizeof(DO[0]));
    data_start();
    add("{");
    list_head(v);
    add("\"count\":%d,\"at\":0,\"items\":[", all + (l->open != 0));
    for (; n < all; n++) put_row(n, DO[n].key, DO[n].title, DO[n].sub, 'a');
    if (l->open) put_row(n, "x:open", l->open == 'F' ? "Open" : "Tracks", "", 'l');
    add("]}");
    answer(id);
}

static nav_t *nav_of(int slot, int make) {
    nav_t *v = &s_nav[0];
    for (int i = 0; i < MAX_NAV; i++) if (s_nav[i].used && s_nav[i].slot == slot) return &s_nav[i];
    if (!make) return NULL;
    for (int i = 0; i < MAX_NAV; i++) if (!s_nav[i].used || (v->used && s_nav[i].at < v->at)) v = &s_nav[i];
    memset(v, 0, sizeof(*v));
    v->used = 1;
    v->slot = slot;
    return v;
}

/* The request that plays, or queues, the item of the level of actions */
static const char *do_args(const level_t *l, const char *key, char *out, size_t sz) {
    char id[2 * KEY + 8];
    plg_json_escape(l->id + 2, id, sizeof(id));
    for (size_t i = 0; i < sizeof(DO) / sizeof(DO[0]); i++) {
        if (strcmp(DO[i].key, key) != 0) continue;
        const char *what = l->id[0] == 'a' ? "album_id" : l->id[0] == 'p' ? "playlist_id" : l->id[0] == 't' ? "track_id" : NULL;
        int n = what ? snprintf(out, sz, "[\"playlistcontrol\",\"cmd:%s\",\"%s:%s\"]", DO[i].cmd, what, id)
                     : snprintf(out, sz, "[\"%s\",\"playlist\",\"%s\",\"item_id:%s\"]", l->cmd, DO[i].how, id);
        return n > 0 && (size_t)n < sz ? NULL : "too long";
    }
    return "no such action";
}

/* A step in the lists: NULL when it was taken. a->kind stays ASK_NONE when it was answered here */
static const char *list_open(const char *p, ask_t *a, int slot, const player_t *pl) {
    char h[12], key[KEY], title[ROW_TEXT + 1];
    str(p, "h", h, sizeof(h));
    str(p, "key", key, sizeof(key));
    text_of(p, "t", title, sizeof(title));
    nav_t *v = nav_of(slot, 1);
    v->at = a->at;
    a->nav = (int)(v - s_nav);
    a->head = 1;
    int back = !key[0] && num(p, "back", 0);
    if (!key[0] && !back) {
        size_t i = 0, all = sizeof(ROOTS) / sizeof(ROOTS[0]);
        while (i < all && strcmp(ROOTS[i].h, h) != 0) i++;
        if (i == all) return "no such list";
        snprintf(v->h, sizeof(v->h), "%s", h);
        snprintf(v->player, sizeof(v->player), "%s", pl->id);
        v->depth = 1;
        v->l[0] = (level_t){.kind = ROOTS[i].kind, .cmd = "favorites"};
        snprintf(v->l[0].title, sizeof(v->l[0].title), "%s", ROOTS[i].title);
    } else {
        if (!v->depth || strcmp(v->h, h) != 0 || strcmp(v->player, pl->id) != 0) return "Open the list again";
        level_t *l = &v->l[v->depth - 1];
        if (back) {
            if (v->depth > 1) v->depth--;
        } else if (key[0] == 'q' && l->kind == 'Q') {
            if (!key[2] || strlen(key) > 8 || key[2 + strspn(key + 2, "0123456789")]) return "no such track";
            a->kind = ASK_LOOK;
            a->row = atoi(key + 2);
            snprintf(a->title, sizeof(a->title), "%s", title);
            return list_query(l, a->row, 1, a->args, sizeof(a->args)) ? NULL : "too long";
        } else if (l->kind == 'X' && strcmp(key, "x:open") != 0) {
            a->kind = ASK_DO;
            return do_args(l, key, a->args, sizeof(a->args));
        } else {
            if (v->depth == DEEP || strlen(key) < 3) return "The list ends here";
            level_t to = {0};
            snprintf(to.title, sizeof(to.title), "%s", title);
            snprintf(to.cmd, sizeof(to.cmd), "%s", l->cmd);
            snprintf(to.id, sizeof(to.id), "%s", key + 2);
            if (l->kind == 'X') { /* the item's own rows */
                if (!l->open) return "no such list";
                to.kind = l->open;
                snprintf(to.id, sizeof(to.id), "%s", l->id + 2);
                snprintf(to.title, sizeof(to.title), "%s", l->title);
            } else if (key[0] == 'c' && (l->kind == 'R' || l->kind == 'A')) {
                if (strlen(key + 2) >= sizeof(to.cmd) || key[2 + strspn(key + 2, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-")]) return "no such list";
                to.kind = 'F';
                to.id[0] = '\0';
                snprintf(to.cmd, sizeof(to.cmd), "%.31s", key + 2);
            } else if (key[0] == 'r' && l->kind == 'I') {
                to.kind = 'L';
            } else if (key[0] == 'o' && l->kind == 'F') {
                to.kind = 'F';
            } else if (strchr("ibpat", key[0])) {
                to.kind = 'X';
                snprintf(to.id, sizeof(to.id), "%s", key);
                to.open = key[0] == 'b' ? 'F' : key[0] == 'p' ? 'T' : key[0] == 'a' ? 'S' : 0;
            } else {
                return "no such row";
            }
            v->l[v->depth++] = to;
            a->row = 0;
        }
    }
    if (v->l[v->depth - 1].kind == 'X') {
        tell_actions(a->id, v);
        return NULL;
    }
    a->kind = ASK_PAGE;
    return list_query(&v->l[v->depth - 1], a->row, a->rows, a->args, sizeof(a->args)) ? NULL : "too long";
}

/* ---- What the server answers ---- */

/* The questions that wait */
static void asks_work(void) {
    char path[IMG_PATH + 24];
    for (int i = 0; i < MAX_ASKS; i++) {
        ask_t *a = &s_ask[i];
        if (!a->kind) continue;
        if (plg_mono_ms() - a->at > APP_WAIT_MS) {
            int music = a->kind == ASK_DO;
            call_close(C_ASK + i);
            ask_end(a, music ? "Lyrion is slow: it may still do it" : "Lyrion is slow: try again");
        } else if (!a->sent && s_st == ST_READY) {
            a->sent = 1;
            int bad = a->kind == ASK_COVER ? cover_path(a->img, a->rows, path, sizeof(path)) || call_start(C_ASK + i, path, NULL) : call_rpc(C_ASK + i, a->player, a->args);
            if (bad) ask_end(a, "Lyrion does not answer");
        }
    }
}

/* Jumps to the picked track of the queue, when it is still in that place */
static void look_answer(ask_t *a, const char *body) {
    static const level_t queue = {.kind = 'Q'};
    char key[KEY], title[ROW_TEXT + 1] = "", sub[ROW_TEXT + 1];
    const char *o = item(val(val(body, "result"), "playlist_loop"), NULL);
    if (o) list_row(&queue, o, a->row, key, title, sub);
    if (!o || !a->title[0] || strcmp(title, a->title) != 0 || num(o, "playlist index", -1) != a->row) {
        ask_end(a, "The queue has changed");
        return;
    }
    a->kind = ASK_DO;
    a->sent = 0;
    snprintf(a->args, sizeof(a->args), "[\"playlist\",\"index\",\"%d\"]", a->row);
}

static void ask_answer(ask_t *a, int code, const char *body, size_t len) {
    if (!a->kind) return;
    if (code != 200) {
        ask_end(a, a->kind == ASK_COVER ? "Lyrion has no such picture" : "Lyrion refused");
    } else if (a->kind == ASK_PAGE) {
        tell_rows(a, body);
    } else if (a->kind == ASK_LOOK) {
        look_answer(a, body);
    } else if (a->kind == ASK_DO) {
        data_start();
        add("{\"done\":1}");
        ask_end(a, NULL);
    } else {
        s_cover_len = (int)picture_small((const unsigned char *)body, len, s_cover, sizeof(s_cover), &s_cover_w, &s_cover_h);
        if (!s_cover_len) {
            ask_end(a, "Lyrion has no such picture");
            return;
        }
        s_cover_size = a->rows;
        snprintf(s_cover_img, sizeof(s_cover_img), "%s", a->img);
        tell_cover(a->id, a->row);
        a->kind = ASK_NONE;
    }
}

/* ---- Questions ---- */

static const char *set_mode(player_t *p, int repeat, int to);

static const char *ask_new(const char *what, const char *p, const char *buf, ask_t *a) {
    player_t *pl = chosen();
    char key[KEY], id[80];
    int slot = (int)num(buf, "slot", 0);
    a->row = (int)num(p, "at", 0);
    a->rows = (int)num(p, "n", 12);
    if (a->row < 0) a->row = 0;
    if (a->rows < 1 || a->rows > 50) a->rows = 12;
    if (pl) snprintf(a->player, sizeof(a->player), "%s", pl->id);
    if (strcmp(what, "page") == 0 || strcmp(what, "open") == 0) {
        if (!pl) return "Pick a player first";
        /* what the user picked is meant for the player that was on the screen */
        str(p, "player", id, sizeof(id));
        if (strcmp(id, pl->id) != 0) return "The player has changed";
        if (what[0] == 'o') return list_open(p, a, slot, pl);
        nav_t *v = nav_of(slot, 0);
        str(p, "h", id, sizeof(id));
        if (!v || !v->depth || strcmp(v->h, id) != 0 || strcmp(v->player, pl->id) != 0 || v->l[v->depth - 1].kind == 'X') return "Open the list again";
        a->nav = (int)(v - s_nav);
        a->kind = ASK_PAGE;
        return list_query(&v->l[v->depth - 1], a->row, a->rows, a->args, sizeof(a->args)) ? NULL : "too long";
    }
    if (strcmp(what, "cover") == 0) {
        long size = num(p, "size", 92);
        str(p, "key", key, sizeof(key));
        const char *img = s_cover_len && strcmp(img_name(s_cover_img), key) == 0 ? s_cover_img : NULL;
        for (int i = 0; i < MAX_PLAYERS && !img; i++) if (s_p[i].img[0] && strcmp(img_name(s_p[i].img), key) == 0) img = s_p[i].img;
        if (!img || size < 16 || size > 240) return "no such picture now";
        snprintf(a->img, sizeof(a->img), "%s", img);
        a->rows = (int)size;
        a->kind = ASK_COVER;
        return NULL;
    }
    return "unknown question";
}

static const char *app_set(const char *p) {
    player_t *pl = chosen();
    long sh = num(p, "shuffle", -1), rp = num(p, "repeat", -1);
    if (!pl) return "Pick a player first";
    if (sh >= 0 && sh <= 2) return set_mode(pl, 0, (int)sh);
    return rp >= 0 && rp <= 2 ? set_mode(pl, 1, (int)rp) : "nothing to set";
}

static void app_ask(const char *buf, const plg_msg_t *m) {
    char what[24], id[80];
    const char *p = val(buf, "params"), *why = NULL;
    str(buf, "ask", what, sizeof(what));
    if (s_st != ST_READY && !s_away_at) {
        refuse(m->id, s_ndev ? "The Hub is not connected to Lyrion" : "Add a Lyrion Player device on the Hub first");
        return;
    }
    int looks = strcmp(what, "now") == 0 || strcmp(what, "players") == 0 || strcmp(what, "page") == 0 || strcmp(what, "cover") == 0;
    act_look(looks ? ACT_FRESH_MS : 0);
    if (strcmp(what, "now") == 0) {
        tell_now(m->id, num(p, "seq", -1));
        return;
    }
    if (strcmp(what, "players") == 0) {
        tell_players(m->id, num(p, "seq", -1), num(p, "from", 0));
        return;
    }
    if (strcmp(what, "pick") == 0 || strcmp(what, "set") == 0) {
        if (what[0] == 's') {
            why = app_set(p);
        } else {
            str(p, "id", id, sizeof(id));
            if (by_id(id)) choose(id);
            else why = "Lyrion has no such player now";
        }
        if (why) {
            refuse(m->id, why);
            return;
        }
        data_start();
        add("{\"done\":1}");
        answer(m->id);
        return;
    }
    int i = 0;
    while (i < MAX_ASKS && s_ask[i].kind) i++;
    if (i == MAX_ASKS) {
        refuse(m->id, "too many questions at once");
        return;
    }
    ask_t a = {0};
    snprintf(a.id, sizeof(a.id), "%s", m->id);
    a.at = plg_mono_ms();
    why = ask_new(what, p, buf, &a);
    if (why) refuse(m->id, why);
    else if (a.kind == ASK_COVER && s_cover_len && strcmp(s_cover_img, a.img) == 0 && s_cover_size == a.rows) tell_cover(a.id, a.row);
    else if (a.kind) s_ask[i] = a;
}
