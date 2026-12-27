/* Sonos speakers (S1 and S2) over their local UPnP control: SOAP over plain HTTP, port 1400.
 *
 * The device's host is an IP address, a host name, or a Sonos room name ("Kitchen"). The plugin
 * reads the household's group layout (ZoneGroupTopology, cached 30 s) to find the room, the
 * speaker's ID and its group's coordinator: transport commands (play, skip, favourites, play
 * modes) go to the coordinator, as Sonos requires; volume and sound go to the speaker itself (or
 * to the whole group with group_volume). A speaker set by IP that moves to another address is
 * found again by its ID (SSDP discovery). Without a layout, commands go to the configured host.
 *
 * Remote keys: volume ramps while held (press/tap adds volume_step, each repeat hold_step;
 * steps that arrive while a request is in flight are summed into one request), seeks likewise.
 * Rewind/FastForward skip track when tapped and scan when held. Everything else acts once per
 * button. Toggles (mute, play/pause, shuffle, night mode...) read the state, then set the inverse.
 *
 * Device state: a device whose stateSource is "plugin" is read every 10 s (playing, volume, mute,
 * source, plus optional media metadata: title, artist, album, elapsed, duration) and reported to
 * the Hub (docs/API.md 13.4). Any key press interrupts such a read.
 *
 * Replies: each command with an id is answered once, ok when it is queued. A speaker known to be
 * away is still tried (it may be back), and the answer then waits for how that goes.
 *
 * One poll() loop, one non-blocking request at a time: the receive loop never waits on the
 * network. Nothing is written to flash. */
#define _GNU_SOURCE /* strcasestr: before the first include */
#include <ctype.h>
#include <stdarg.h>
#include "plugin.h"
#include "hub_devices.h"

#define ID "sonos-upnp"
#ifndef SONOS_TIMEOUT_MS
#define SONOS_TIMEOUT_MS 2000 /* connect plus answer */
#endif
#ifndef SONOS_ADD_TIMEOUT_MS
#define SONOS_ADD_TIMEOUT_MS 15000 /* a playlist of 200 tracks takes 2 to 3 s to add to the queue */
#endif
#ifndef STEP_TTL_MS
#define STEP_TTL_MS 3000 /* summed volume or seek steps that waited longer are dropped: no late jump */
#endif
#ifndef SSDP_ADDR
#define SSDP_ADDR "239.255.255.250"
#endif
#ifndef SSDP_PORT
#define SSDP_PORT 1900
#endif
#ifndef SSDP_WAIT_MS
#define SSDP_WAIT_MS 2000 /* how long discovery listens for speakers */
#endif
#ifndef STATE_POLL_MS
#define STATE_POLL_MS 10000 /* each reported device is read this often */
#endif
#ifndef STATE_HEARTBEAT_MS
#define STATE_HEARTBEAT_MS 25000 /* a report at least this often: the Hub wants one every 30 s */
#endif
#ifndef HELD_MS
#define HELD_MS 1800 /* a reply waits this long for a speaker that was away: the Hub waits 2 s for it */
#endif
#define LOOKUP_MS 500 /* a host name's lookup: keys wait meanwhile */
#define LOOKUP_RETRY_MS 5000 /* a name with no address yet: looked up again after this */
#define STATE_AFTER_KEY_MS 700 /* read again this long after a command */
#define STATE_COALESCE_MS 2000 /* at most one report in this time */
#define MAX_STATES 16
#define TOPO_MAX_AGE_MS 30000 /* group layout cache */
#define QUEUE_LEN 16
#define RESTART_AFTER_S 3 /* Previous restarts the track after this much of it, as the Sonos app */
#define SCAN_DEADLINE_MS PLG_HOLD_DEADLINE_MS
#define MAX_MEMBERS 64
#define MAX_ALIASES 16
#define FAV_PAGE 10

/* ---- Commands ---- */

enum {
    C_VOLREL, C_SETVOL, C_MUTE_TOGGLE, C_MUTE_ON, C_MUTE_OFF, C_PLAYPAUSE, C_PLAY, C_PAUSE, C_STOP, C_NEXT,
    C_PREV, C_SEEKREL, C_FAV, C_FAV_NAME, C_LINEIN, C_TV, C_JOIN, C_LEAVE, C_GROUPALL, C_SHUFFLE, C_REPEAT,
    C_XFADE, C_SLEEP, C_SLEEP_CYCLE, C_BASS_REL, C_TREBLE_REL, C_SETBASS, C_SETTREBLE, C_LOUDNESS, C_NIGHT,
    C_SPEECH, C_SUB_REL, C_DISCOVER, C_STATE
};

/* Remote command name: what it runs, and its fixed argument (VAL: the datagram's value) */
#define VAL 0x7fff
static const struct { const char *name; int cmd; long arg; } s_names[] = {
    {"SetVolume", C_SETVOL, VAL},       {"MuteToggle", C_MUTE_TOGGLE, 0}, {"MuteOn", C_MUTE_ON, 0},
    {"MuteOff", C_MUTE_OFF, 0},         {"PlayPause", C_PLAYPAUSE, 0},    {"Play", C_PLAY, 0},
    {"Pause", C_PAUSE, 0},              {"PowerOff", C_PAUSE, 0},         {"Stop", C_STOP, 0},
    {"Next", C_NEXT, 0},                {"Previous", C_PREV, 0},          {"Favorite", C_FAV, VAL},
    {"Favorite1", C_FAV, 1},            {"Favorite2", C_FAV, 2},          {"Favorite3", C_FAV, 3},
    {"Favorite4", C_FAV, 4},            {"Favorite5", C_FAV, 5},          {"Favorite6", C_FAV, 6},
    {"Favorite7", C_FAV, 7},            {"Favorite8", C_FAV, 8},          {"Favorite9", C_FAV, 9},
    {"LineIn", C_LINEIN, 0},            {"TV", C_TV, 0},                  {"Leave", C_LEAVE, 0},
    {"GroupAll", C_GROUPALL, 0},        {"ShuffleToggle", C_SHUFFLE, 0},  {"RepeatToggle", C_REPEAT, 0},
    {"CrossfadeToggle", C_XFADE, 0},    {"SleepTimer", C_SLEEP, VAL},     {"SleepTimerCycle", C_SLEEP_CYCLE, 0},
    {"BassUp", C_BASS_REL, 1},          {"BassDown", C_BASS_REL, -1},     {"TrebleUp", C_TREBLE_REL, 1},
    {"TrebleDown", C_TREBLE_REL, -1},   {"SetBass", C_SETBASS, VAL},      {"SetTreble", C_SETTREBLE, VAL},
    {"LoudnessToggle", C_LOUDNESS, 0},  {"NightModeToggle", C_NIGHT, 0},  {"SpeechEnhanceToggle", C_SPEECH, 0},
    {"SubLevelUp", C_SUB_REL, 1},       {"SubLevelDown", C_SUB_REL, -1},  {NULL, 0, 0}};

typedef struct {
    char host[64];  /* as configured: IP address, host name or room name */
    int port;
    int cmd;
    long arg, asked; /* asked: arg as it came in, for a retry (arg becomes the value to set) */
    char text[96];  /* the name in Favorite:<name> and Join:<room> */
    int group;      /* config group_volume */
    int maxvol;     /* config max_volume (100: no cap) */
    int step, idx, retried;
    char refused[40]; /* the coordinator that refused it, when retried */
    uint64_t since;   /* summed steps: when the first of them came */
} job_t;

static job_t s_queue[QUEUE_LEN]; /* commands waiting for the one in flight */
static int s_qhead, s_qlen;
static job_t s_vol;              /* summed volume steps not sent yet (arg 0: none) */
static job_t s_seek;             /* summed seek seconds not sent yet (arg 0: none) */
/* A Rewind/FastForward held down: its skip is sent on release unless it scanned (had a repeat) */
static struct { job_t skip; int active, scanned; uint64_t last; } s_scan;

/* ---- The household's group layout ---- */

typedef struct {
    char uuid[40], ip[16], name[64], coord[40];
    int port, invisible;
} member_t;

static member_t s_m[MAX_MEMBERS];
static int s_nm;
static uint64_t s_topo_at; /* when s_m was read; 0: read it again before the next command */
/* Per configured host: the speaker's ID and where it was last seen (to find it at a new
 * address), its last known volume (max_volume), until when it goes straight to its address
 * (in no layout), its host name's lookup (dns_ip empty: never found), and whether it was away when last
 * asked */
static struct {
    char host[64], uuid[40], at[16], dns_ip[16];
    int at_port, vol, vol_group, away; /* vol_group: vol is the group's (group_volume) */
    int norel;                         /* refuses SetRelativeVolume (error 803, e.g. the Arc's surrounds): volume is read and set */
    uint64_t vol_at, direct_until, dns_until;
} s_alias[MAX_ALIASES];

/* The current job's speaker and its group's coordinator */
static struct { char pip[16], puuid[40], cip[16], cuuid[40], room[64]; int pport, cport; } s_cur;

/* ---- The request in flight ---- */

enum { PH_IDLE, PH_SSDP, PH_TOPO, PH_RUN };
static int s_phase;
static job_t s_job;
static int s_topo_ssdp_tried;

static char s_body[10240];
static char s_out[11264];
static char s_in[65536]; /* a household's layout is about 1 KB per speaker */
static struct {
    int fd; /* -1: nothing in flight */
    char host[16];
    int port;
    const char *action;
    size_t out_len, out_off, in_len;
    uint64_t deadline;
} s_req = {.fd = -1};

static int s_ssdp = -1;
static uint64_t s_ssdp_deadline;
static char s_found[MAX_MEMBERS][24]; /* discovery: "ip:port" of each speaker that answered */
static int s_nfound;

/* The favourite or input being played (from Browse to the requests that play it) */
static char s_fav_uri[1536], s_fav_md[6144], s_fav_title[128];

static const struct { const char *name, *path; } s_svc[] = {
    {"AVTransport", "/MediaRenderer/AVTransport/Control"},
    {"RenderingControl", "/MediaRenderer/RenderingControl/Control"},
    {"GroupRenderingControl", "/MediaRenderer/GroupRenderingControl/Control"},
    {"ZoneGroupTopology", "/ZoneGroupTopology/Control"},
    {"ContentDirectory", "/MediaServer/ContentDirectory/Control"},
};
enum { AVT, RC, GRC, ZGT, CD };

/* ---- Text ---- */

/* XML entities undone in place (&lt; &gt; &quot; &apos; &amp; &#n; &#xn;) */
static void xml_unescape(char *s) {
    static const struct { const char *e; char c; } ents[] = {
        {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&amp;", '&'}};
    char *w = s;
    while (*s) {
        if (*s != '&') {
            *w++ = *s++;
            continue;
        }
        size_t i, n = sizeof(ents) / sizeof(ents[0]);
        for (i = 0; i < n && strncmp(s, ents[i].e, strlen(ents[i].e)) != 0; i++) {}
        if (i < n) {
            *w++ = ents[i].c;
            s += strlen(ents[i].e);
            continue;
        }
        char *end = s;
        unsigned long cp = 0;
        if (s[1] == '#') cp = s[2] == 'x' ? strtoul(s + 3, &end, 16) : strtoul(s + 2, &end, 10);
        if (!cp || cp >= 0x110000 || *end != ';') {
            *w++ = *s++;
            continue;
        }
        if (cp < 0x80) {
            *w++ = (char)cp;
        } else if (cp < 0x800) {
            *w++ = (char)(0xC0 | (cp >> 6));
            *w++ = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            *w++ = (char)(0xE0 | (cp >> 12));
            *w++ = (char)(0x80 | ((cp >> 6) & 0x3F));
            *w++ = (char)(0x80 | (cp & 0x3F));
        } else {
            *w++ = (char)(0xF0 | (cp >> 18));
            *w++ = (char)(0x80 | ((cp >> 12) & 0x3F));
            *w++ = (char)(0x80 | ((cp >> 6) & 0x3F));
            *w++ = (char)(0x80 | (cp & 0x3F));
        }
        s = end + 1;
    }
    *w = '\0';
}

/* The text of <tag ...>...</tag> in xml (entities kept), empty when missing or <tag/>. -1 when it
 * did not fit and was cut off. */
static int xml_tag(const char *xml, const char *tag, char *out, size_t sz) {
    char open[64], close[64];
    snprintf(open, sizeof(open), "<%s", tag);
    snprintf(close, sizeof(close), "</%s>", tag);
    out[0] = '\0';
    const char *p = xml;
    while ((p = strstr(p, open))) {
        p += strlen(open);
        if (*p == '>' || *p == ' ' || *p == '/') break; /* not a longer tag name with the same start */
    }
    if (!p || !(p = strchr(p, '>')) || p[-1] == '/') return 0;
    const char *end = strstr(++p, close);
    if (!end) return 0;
    size_t i = 0;
    for (; p < end && i + 1 < sz; p++) out[i++] = *p;
    out[i] = '\0';
    return p < end ? -1 : 0;
}

/* The value of attribute name in the tag that starts at tag (entities undone) */
static void xml_attr(const char *tag, const char *name, char *out, size_t sz) {
    char key[48];
    snprintf(key, sizeof(key), " %s=\"", name);
    const char *gt = strchr(tag, '>');
    const char *p = strstr(tag, key);
    size_t i = 0;
    out[0] = '\0';
    if (!p || (gt && p > gt)) return;
    for (p += strlen(key); *p && *p != '"' && i + 1 < sz; p++) out[i++] = *p;
    out[i] = '\0';
    xml_unescape(out);
}

/* <tag>H:MM:SS</tag> as seconds, -1 when missing or not a time */
static long hms(const char *xml, const char *tag) {
    char v[32];
    int h, m, s;
    xml_tag(xml, tag, v, sizeof(v));
    return sscanf(v, "%d:%d:%d", &h, &m, &s) == 3 ? h * 3600L + m * 60L + s : -1;
}

static long tag_long(const char *xml, const char *tag, long dflt) {
    char v[32], *end;
    xml_tag(xml, tag, v, sizeof(v));
    long n = strtol(v, &end, 10);
    return v[0] && end != v ? n : dflt;
}

static int is_ip(const char *host) {
    struct in_addr a;
    return plg_parse_ipv4(host, &a) == 0;
}

/* "http://ip:port/..." into ip and port */
static int parse_location(const char *loc, char *ip, size_t ip_sz, int *port) {
    const char *p = strstr(loc, "://");
    if (!p) return -1;
    p += 3;
    size_t i = 0;
    while (*p && *p != ':' && *p != '/' && i + 1 < ip_sz) ip[i++] = *p++;
    ip[i] = '\0';
    *port = *p == ':' ? atoi(p + 1) : 80;
    return is_ip(ip) && *port > 0 && *port < 65536 ? 0 : -1;
}

/* ---- Device state: what is known of each device the Hub wants reported ---- */

typedef struct {
    char id[64];
    job_t job;          /* C_STATE with the device's host, port and group_volume */
    uint64_t due;       /* next read */
    int known, fails;   /* known: read at least once, or found away */
    int available;
    int volume, muted;  /* -1: not known */
    const char *playing, *app; /* NULL: not known */
    char title[128], artist[128], album[128]; /* "" -> null */
    long elapsed_s, duration_s; /* -1 -> null */
    long rep_elapsed;   /* elapsed last sent to the Hub (-1: none) */
    uint64_t rep_at;    /* when rep_elapsed was sent */
} state_t;

static state_t s_st[MAX_STATES];
static int s_nst;
static state_t s_read;       /* the read in progress, taken over when it is complete */
static int s_read_ok;
static int s_read_is_queue;
static char s_read_station[128];
static int s_state_on;       /* this Hub takes state reports */
static int s_dirty;          /* something changed since the last report */
static uint64_t s_reported;  /* when the last report went out */

static void media_clear(state_t *d) {
    d->title[0] = d->artist[0] = d->album[0] = '\0';
    d->elapsed_s = d->duration_s = -1;
}

static int media_active(const state_t *d) {
    return d->available && d->playing && strcmp(d->playing, "idle") != 0;
}

/* Truncates s in place to at most max_bytes without splitting a UTF-8 codepoint. */
static void utf8_truncate(char *s, size_t max_bytes) {
    size_t len = strlen(s);
    if (len <= max_bytes) return;
    size_t cut = max_bytes;
    while (cut > 0 && (((unsigned char)s[cut]) & 0xC0) == 0x80) cut--;
    s[cut] = '\0';
}

/* Cleans a metadata string in place: turns C0/DEL/C1 control chars into spaces, collapses and
 * trims spaces, drops Sonos buffering placeholders and raw stream URIs, and truncates on a UTF-8
 * boundary to max_bytes. */
static void np_clean_text(char *s, size_t max_bytes) {
    char *w = s;
    int prev_sp = 1;
    for (unsigned char *r = (unsigned char *)s; *r; ) {
        unsigned char c = *r;
        if (c == 0xC2 && r[1] >= 0x80 && r[1] <= 0x9F) {
            r += 2;
            c = ' ';
        } else {
            r++;
            if (c < 0x20 || c == 0x7f) c = ' ';
        }
        if (c == ' ') {
            if (prev_sp) continue;
            prev_sp = 1;
        } else {
            prev_sp = 0;
        }
        *w++ = (char)c;
    }
    while (w > s && w[-1] == ' ') w--;
    *w = '\0';
    static const char *const skip_eq[] = {"ZPSTR_BUFFERING", "ZPSTR_CONNECTING", "NOT_IMPLEMENTED", NULL};
    for (int i = 0; skip_eq[i]; i++)
        if (strcasecmp(s, skip_eq[i]) == 0) { s[0] = '\0'; return; }
    static const char *const skip_pfx[] = {
        "x-sonos", "x-rincon", "x-file-cifs:", "http://", "https://", "aac:", "hls-radio:", NULL};
    for (int i = 0; skip_pfx[i]; i++)
        if (strncasecmp(s, skip_pfx[i], strlen(skip_pfx[i])) == 0) { s[0] = '\0'; return; }
    utf8_truncate(s, max_bytes);
}

/* Copies field "KEY val" from a pipe-delimited Sonos Radio / SiriusXM streamContent string */
static int np_pipe_field(const char *src, const char *key, char *out, size_t sz) {
    size_t klen = strlen(key);
    const char *p = src;
    while (p && *p) {
        if (strncasecmp(p, key, klen) == 0 && p[klen] == ' ') {
            p += klen + 1;
            const char *end = strchr(p, '|');
            size_t n = end ? (size_t)(end - p) : strlen(p);
            if (n >= sz) n = sz - 1;
            memcpy(out, p, n);
            out[n] = '\0';
            np_clean_text(out, sz - 1);
            return out[0] != '\0';
        }
        p = strchr(p, '|');
        if (p) p++;
    }
    return 0;
}

static void np_parse_stream_content(const char *raw, state_t *d) {
    char sc[512];
    snprintf(sc, sizeof(sc), "%s", raw);
    np_clean_text(sc, sizeof(sc) - 1);
    if (!sc[0]) return;
    if (strchr(sc, '|')) {
        char t[128] = "", a[128] = "", al[128] = "";
        int got_t = np_pipe_field(sc, "TITLE", t, sizeof(t));
        int got_a = np_pipe_field(sc, "ARTIST", a, sizeof(a));
        int got_al = np_pipe_field(sc, "ALBUM", al, sizeof(al));
        if (got_t || got_a) {
            if (got_t) snprintf(d->title, sizeof(d->title), "%s", t);
            if (got_a) snprintf(d->artist, sizeof(d->artist), "%s", a);
            if (got_al) snprintf(d->album, sizeof(d->album), "%s", al);
            return;
        }
    }
    const char *sep = strstr(sc, " - ");
    if (sep && sep > sc && sep[3]) {
        size_t alen = (size_t)(sep - sc);
        if (alen >= sizeof(d->artist)) alen = sizeof(d->artist) - 1;
        memcpy(d->artist, sc, alen);
        d->artist[alen] = '\0';
        np_clean_text(d->artist, sizeof(d->artist) - 1);
        snprintf(d->title, sizeof(d->title), "%s", sep + 3);
        np_clean_text(d->title, sizeof(d->title) - 1);
        return;
    }
    utf8_truncate(sc, sizeof(d->title) - 1);
    snprintf(d->title, sizeof(d->title), "%.127s", sc);
}

/* Scans <outer_tag>...</outer_tag> directly inside resp for &lt;inner_tag&gt;...&lt;/inner_tag&gt;
 * (falling back to unescaped <inner_tag>...</inner_tag>), avoiding intermediate truncation of
 * large DIDL-Lite payloads with long album-art URLs. */
static void didl_tag_from_soap(const char *resp, const char *outer_tag, const char *inner_tag,
                               char *out, size_t sz) {
    char oopen[64], oclose[64], iopen[80], iclose[80];
    out[0] = '\0';
    snprintf(oopen, sizeof(oopen), "<%s", outer_tag);
    snprintf(oclose, sizeof(oclose), "</%s>", outer_tag);
    const char *p = resp;
    while ((p = strstr(p, oopen))) {
        p += strlen(oopen);
        if (*p == '>' || *p == ' ' || *p == '/') break;
    }
    if (!p || !(p = strchr(p, '>')) || p[-1] == '/') return;
    const char *ostart = p + 1;
    const char *oend = strstr(ostart, oclose);
    if (!oend) return;

    int escaped = 1;
    const char *vstart = NULL, *vend = NULL;
    snprintf(iopen, sizeof(iopen), "&lt;%s", inner_tag);
    snprintf(iclose, sizeof(iclose), "&lt;/%s&gt;", inner_tag);
    size_t iolen = strlen(iopen);
    p = ostart;
    while (p < oend && (p = strstr(p, iopen)) && p < oend) {
        const char *after = p + iolen;
        if (strncmp(after, "&gt;", 4) == 0 || *after == ' ' || *after == '/') {
            const char *gt = strstr(after, "&gt;");
            if (gt && gt < oend && gt[-1] != '/') {
                const char *cand = gt + 4;
                const char *cl = strstr(cand, iclose);
                if (cl && cl < oend) { vstart = cand; vend = cl; }
            }
            break;
        }
        p = after;
    }
    if (!vstart) {
        escaped = 0;
        snprintf(iopen, sizeof(iopen), "<%s", inner_tag);
        snprintf(iclose, sizeof(iclose), "</%s>", inner_tag);
        iolen = strlen(iopen);
        p = ostart;
        while (p < oend && (p = strstr(p, iopen)) && p < oend) {
            const char *after = p + iolen;
            if (*after == '>' || *after == ' ' || *after == '/') {
                const char *gt = strchr(after, '>');
                if (gt && gt < oend && gt[-1] != '/') {
                    const char *cand = gt + 1;
                    const char *cl = strstr(cand, iclose);
                    if (cl && cl < oend) { vstart = cand; vend = cl; }
                }
                break;
            }
            p = after;
        }
    }
    if (!vstart || !vend || vend <= vstart) return;

    char raw[1024];
    size_t n = (size_t)(vend - vstart);
    if (n >= sizeof(raw)) n = sizeof(raw) - 1;
    memcpy(raw, vstart, n);
    raw[n] = '\0';
    xml_unescape(raw);
    if (escaped) xml_unescape(raw);
    np_clean_text(raw, sz - 1);
    snprintf(out, sz, "%s", raw);
}

static void np_parse_media_station(const char *resp) {
    s_read_station[0] = '\0';
    didl_tag_from_soap(resp, "CurrentURIMetaData", "dc:title", s_read_station, sizeof(s_read_station));
}

static void np_parse_position(const char *resp, const char *track_uri, state_t *d) {
    long dur = hms(resp, "TrackDuration");
    long el = hms(resp, "RelTime");
    d->duration_s = dur > 0 ? dur : -1;
    d->elapsed_s = el >= 0 ? el : -1;
    d->title[0] = d->artist[0] = d->album[0] = '\0';

    char sc[512];
    didl_tag_from_soap(resp, "TrackMetaData", "r:streamContent", sc, sizeof(sc));
    didl_tag_from_soap(resp, "TrackMetaData", "dc:title", d->title, sizeof(d->title));
    if (track_uri && track_uri[0] && strcmp(d->title, track_uri) == 0) d->title[0] = '\0';
    didl_tag_from_soap(resp, "TrackMetaData", "dc:creator", d->artist, sizeof(d->artist));
    if (!d->artist[0]) didl_tag_from_soap(resp, "TrackMetaData", "upnp:artist", d->artist, sizeof(d->artist));
    didl_tag_from_soap(resp, "TrackMetaData", "upnp:album", d->album, sizeof(d->album));
    if (sc[0]) np_parse_stream_content(sc, d);

    if (!d->title[0] && s_read_station[0]) {
        snprintf(d->title, sizeof(d->title), "%s", s_read_station);
    } else if (!d->artist[0] && s_read_station[0] && strcmp(d->title, s_read_station) != 0) {
        snprintf(d->artist, sizeof(d->artist), "%s", s_read_station);
    }
    if (!d->title[0] && d->app &&
        (strcmp(d->app, "TV") == 0 || strcmp(d->app, "Line-In") == 0 || strcmp(d->app, "AirPlay") == 0)) {
        snprintf(d->title, sizeof(d->title), "%s", d->app);
    }
}

static int is_state(void) {
    return s_job.cmd == C_STATE;
}

static state_t *state_find(const char *id) {
    for (int i = 0; i < s_nst; i++) if (strcmp(s_st[i].id, id) == 0) return &s_st[i];
    return NULL;
}

static int alias_get(const char *host);

/* The read of s_read ended, complete or not */
static void state_done(void) {
    state_t *d = state_find(s_read.id);
    if (!d) return; /* no longer a reported device */
    uint64_t now = plg_mono_ms();
    if (!s_read_ok) {
        /* one lost answer is no absence: asked once more before the device counts as away */
        d->due = now + (++d->fails < 2 ? 2000 : 3 * STATE_POLL_MS);
        if (d->fails < 2) return;
        s_alias[alias_get(d->job.host)].away = 1; /* no reply here: a waiting key finds out itself */
        if (d->known && !d->available) return;
        printf("[*] " ID ": state: %s does not answer\n", d->job.host);
        d->known = s_dirty = 1;
        d->available = 0;
        media_clear(d);
        d->rep_elapsed = -1;
        d->rep_at = 0;
        return;
    }
    if (!s_read.playing || strcmp(s_read.playing, "idle") == 0) media_clear(&s_read);
    if (d->known && !d->available) printf("[*] " ID ": state: %s answers again\n", d->job.host);
    if (!d->known || !d->available || d->volume != s_read.volume || d->muted != s_read.muted ||
        d->playing != s_read.playing || d->app != s_read.app ||
        strcmp(d->title, s_read.title) != 0 || strcmp(d->artist, s_read.artist) != 0 ||
        strcmp(d->album, s_read.album) != 0 || d->duration_s != s_read.duration_s ||
        (d->elapsed_s < 0) != (s_read.elapsed_s < 0)) {
        s_dirty = 1;
    } else if (d->rep_elapsed >= 0 && s_read.elapsed_s >= 0 && d->rep_at) {
        long dt = (long)((now - d->rep_at) / 1000ULL);
        long expect = (s_read.playing && strcmp(s_read.playing, "playing") == 0)
                      ? d->rep_elapsed + dt : d->rep_elapsed;
        long diff = s_read.elapsed_s - expect;
        if (diff < 0) diff = -diff;
        if (diff >= 5) s_dirty = 1;
    }
    d->known = d->available = 1;
    d->fails = 0;
    d->volume = s_read.volume;
    d->muted = s_read.muted;
    d->playing = s_read.playing;
    d->app = s_read.app;
    snprintf(d->title, sizeof(d->title), "%s", s_read.title);
    snprintf(d->artist, sizeof(d->artist), "%s", s_read.artist);
    snprintf(d->album, sizeof(d->album), "%s", s_read.album);
    d->elapsed_s = s_read.elapsed_s;
    d->duration_s = s_read.duration_s;
    d->due = now + STATE_POLL_MS;
}

static void json_opt_str(const char *s, char *out, size_t out_sz) {
    char esc[264];
    plg_json_escape(s ? s : "", esc, sizeof(esc));
    snprintf(out, out_sz, esc[0] ? "\"%s\"" : "null", esc);
}

static void state_report(int fd) {
    static uint64_t session, seq;
    char pkt[7680];
    uint64_t now = plg_mono_ms();
    if (!session) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        session = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
    }
    size_t len = (size_t)snprintf(pkt, sizeof(pkt),
                                  "{\"reporter\":\"" ID "\",\"session\":%llu,\"seq\":%llu,\"states\":[",
                                  (unsigned long long)session, (unsigned long long)(++seq));
    int count = 0;
    for (int i = 0; i < s_nst; i++) {
        state_t *d = &s_st[i];
        if (!d->known) continue;
        int act = media_active(d);
        char id_e[140], vol[16] = "null", power[44], playing[44], app[44];
        char title[270], artist[270], album[270], elapsed[24] = "null", duration[24] = "null";
        plg_json_escape(d->id, id_e, sizeof(id_e));
        hub_state_str(d->available ? "on" : "unknown", power, sizeof(power));
        hub_state_str(d->available ? d->playing : NULL, playing, sizeof(playing));
        hub_state_str(d->available ? d->app : NULL, app, sizeof(app));
        if (d->available && d->volume >= 0)
            snprintf(vol, sizeof(vol), "%d.%02d", d->volume / 100, d->volume % 100);
        json_opt_str(act ? d->title : NULL, title, sizeof(title));
        json_opt_str(act ? d->artist : NULL, artist, sizeof(artist));
        json_opt_str(act ? d->album : NULL, album, sizeof(album));
        if (act && d->elapsed_s >= 0) snprintf(elapsed, sizeof(elapsed), "%ld", d->elapsed_s);
        if (act && d->duration_s >= 0) snprintf(duration, sizeof(duration), "%ld", d->duration_s);
        char one[1280];
        int n = snprintf(one, sizeof(one),
                         "%s{\"device\":\"%s\",\"available\":%s,\"power\":%s,\"input\":null,"
                         "\"volume\":%s,\"muted\":%s,\"playing\":%s,\"app\":%s,"
                         "\"title\":%s,\"artist\":%s,\"album\":%s,\"elapsed\":%s,\"duration\":%s}",
                         count ? "," : "", id_e, d->available ? "true" : "false", power, vol,
                         !d->available || d->muted < 0 ? "null" : d->muted ? "true" : "false",
                         playing, app, title, artist, album, elapsed, duration);
        if (n < 0 || (size_t)n >= sizeof(one) || len + (size_t)n + 3 > sizeof(pkt)) break;
        memcpy(pkt + len, one, (size_t)n);
        len += (size_t)n;
        count++;
        if (act && d->elapsed_s >= 0) {
            d->rep_elapsed = d->elapsed_s;
            d->rep_at = now;
        } else {
            d->rep_elapsed = -1;
            d->rep_at = 0;
        }
    }
    pkt[len++] = ']';
    pkt[len++] = '}';
    pkt[len] = '\0';
    s_reported = now; /* also when it failed: tried again at the next heartbeat */
    s_dirty = 0;
    plg_hub_sendto(fd, pkt);
}

/* ---- The Hub's device list: which devices to report ---- */

static inv_t s_inv = {.fd = -1};
static state_t s_found_st[MAX_STATES]; /* the devices of the list being read */
static int s_nfound_st;

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    if (s_nfound_st == MAX_STATES) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return;
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    state_t *d = &s_found_st[s_nfound_st];
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "id", d->id, sizeof(d->id));
    plg_json_str(cfg, "host", d->job.host, sizeof(d->job.host));
    if (!d->id[0] || !d->job.host[0]) return;
    d->job.port = (int)plg_json_num(cfg, "port", 1400, 1, 65535);
    d->job.group = plg_json_true(cfg, "group_volume");
    d->job.cmd = C_STATE;
    d->elapsed_s = d->duration_s = d->rep_elapsed = -1;
    s_nfound_st++;
}

/* The list was read: what is known of a device whose settings did not change is kept */
static void inv_done(void) {
    int changed = s_nfound_st != s_nst;
    for (int i = 0; i < s_nfound_st; i++) {
        state_t *f = &s_found_st[i], *old = state_find(f->id);
        if (old && strcmp(old->job.host, f->job.host) == 0 && old->job.port == f->job.port &&
            old->job.group == f->job.group) *f = *old;
        else changed = 1;
    }
    if (!changed) return;
    memcpy(s_st, s_found_st, sizeof(s_st));
    s_nst = s_nfound_st;
    s_dirty = 1;
    printf("[*] " ID ": reporting the state of %d device(s)\n", s_nst);
}

/* ---- Queue ---- */

static int same_dev(const job_t *a, const job_t *b) {
    return strcmp(a->host, b->host) == 0 && a->port == b->port;
}

/* This and the functions below that take a command: NULL when it was taken, else why not */
static const char *push(const job_t *j) {
    if (s_qlen == QUEUE_LEN) return "too many commands waiting";
    s_queue[(s_qhead + s_qlen++) % QUEUE_LEN] = *j;
    /* The summed steps go out after the queue: those pressed before j are dropped when it overrides them */
    int c = j->cmd;
    if (c == C_SETVOL && same_dev(&s_vol, j) && s_vol.group == j->group) s_vol.arg = 0;
    if ((c == C_STOP || c == C_NEXT || c == C_PREV || c == C_FAV || c == C_FAV_NAME || c == C_LINEIN || c == C_TV ||
         c == C_JOIN || c == C_LEAVE) && same_dev(&s_seek, j)) s_seek.arg = 0; /* they were for another track */
    return NULL;
}

static int alias_find(const char *host) {
    for (int i = 0; i < MAX_ALIASES; i++) if (s_alias[i].host[0] && strcmp(s_alias[i].host, host) == 0) return i;
    return -1;
}

static int alias_get(const char *host) {
    int i = alias_find(host);
    if (i >= 0) return i;
    for (i = 0; i < MAX_ALIASES && s_alias[i].host[0]; i++) {}
    if (i == MAX_ALIASES) i = 0; /* shortcut: 16 speakers per plugin, then the first slot is reused */
    memset(&s_alias[i], 0, sizeof(s_alias[i]));
    snprintf(s_alias[i].host, sizeof(s_alias[i].host), "%s", host);
    return i;
}

/* Replies that wait: commands taken for a speaker that was away */
static const char AWAY[] = "the speaker does not answer";
static int s_sock = -1;
static struct { plg_msg_t m; int port; uint64_t at; } s_held[8];
static int s_nheld;

/* Sends the held replies of host */
static void held_reply(const char *host, int ok) {
    int kept = 0;
    for (int i = 0; i < s_nheld; i++) {
        if (strcmp(s_held[i].m.host, host) == 0) plg_reply(s_sock, &s_held[i].m, ok, ok ? NULL : AWAY);
        else s_held[kept++] = s_held[i];
    }
    s_nheld = kept;
}

/* The speaker set as host answered, or not */
static void answered(const char *host, int ok) {
    s_alias[alias_get(host)].away = !ok;
    held_reply(host, ok);
}

/* The speaker of j does not answer: drop what waits for it (no late burst when it is back),
 * keep the commands of other speakers */
static void drop_for(const job_t *j) {
    if (j->cmd == C_STATE) return; /* only a state read: the next command finds out itself */
    answered(j->host, 0);
    job_t keep[QUEUE_LEN];
    int n = 0, kept = 0;
    for (int i = 0; i < s_qlen; i++) {
        job_t *q = &s_queue[(s_qhead + i) % QUEUE_LEN];
        if (same_dev(q, j)) n++;
        else keep[kept++] = *q;
    }
    memcpy(s_queue, keep, sizeof(job_t) * (size_t)kept);
    s_qhead = 0;
    s_qlen = kept;
    if (s_vol.arg && same_dev(&s_vol, j)) n++, s_vol.arg = 0;
    if (s_seek.arg && same_dev(&s_seek, j)) n++, s_seek.arg = 0;
    if (s_scan.active && same_dev(&s_scan.skip, j)) s_scan.active = 0;
    printf("[-] " ID ": %s not answering, %d waiting command(s) for it dropped\n", j->host, n);
}

/* A reply waited HELD_MS: refused, so what still waits for that speaker is dropped. Only the
 * command in flight goes on: it may find the speaker at a new address. */
static void held_expire(void) {
    while (s_nheld && plg_mono_ms() - s_held[0].at >= HELD_MS) {
        job_t j;
        memset(&j, 0, sizeof(j));
        snprintf(j.host, sizeof(j.host), "%s", s_held[0].m.host);
        j.port = s_held[0].port;
        drop_for(&j);
    }
}

/* ---- Group layout ---- */

static member_t *by_uuid(const char *uuid) {
    for (int i = 0; i < s_nm; i++) if (uuid[0] && strcmp(s_m[i].uuid, uuid) == 0) return &s_m[i];
    return NULL;
}

/* Names (rooms, favourites) equal ignoring case, with ' and the Sonos app's ’ the same */
static int name_eq(const char *a, const char *b) {
    static const char rq[] = "\xE2\x80\x99";
    while (*a && *b) {
        int qa = *a == '\'' || strncmp(a, rq, 3) == 0, qb = *b == '\'' || strncmp(b, rq, 3) == 0;
        if (qa || qb) {
            if (!(qa && qb)) return 0;
            a += *a == '\'' ? 1 : 3;
            b += *b == '\'' ? 1 : 3;
            continue;
        }
        if (tolower((unsigned char)*a++) != tolower((unsigned char)*b++)) return 0;
    }
    return *a == *b;
}

/* A room by name (its visible member: the other speaker of a stereo pair is invisible) */
static member_t *by_room(const char *name) {
    for (int i = 0; i < s_nm; i++) if (!s_m[i].invisible && name_eq(s_m[i].name, name)) return &s_m[i];
    return NULL;
}

/* The member a job's host means: its address, its room name, or the ID it had at that address */
static member_t *find_member(const job_t *j) {
    for (int i = 0; i < s_nm; i++)
        if (strcmp(s_m[i].ip, j->host) == 0 && s_m[i].port == j->port) return &s_m[i];
    member_t *m = by_room(j->host);
    if (m) return m;
    int a = alias_find(j->host);
    return a >= 0 ? by_uuid(s_alias[a].uuid) : NULL;
}

/* Parses a GetZoneGroupState answer (in s_in, changed) into s_m. 0 when it had members. */
static int parse_topology(void) {
    char *p = strstr(s_in, "<ZoneGroupState>");
    char *end = p ? strstr(p, "</ZoneGroupState>") : NULL;
    if (!p || !end) return -1;
    p += strlen("<ZoneGroupState>");
    *end = '\0';
    xml_unescape(p); /* the layout is XML escaped once inside the SOAP answer */
    char *groups_end = strstr(p, "</ZoneGroups>");
    if (groups_end) *groups_end = '\0'; /* VanishedDevices after it are not members */
    int n = 0;
    char *g;
    while ((g = strstr(p, "<ZoneGroup ")) && n < MAX_MEMBERS) {
        char coord[40];
        xml_attr(g, "Coordinator", coord, sizeof(coord));
        char *gend = strstr(g, "</ZoneGroup>");
        if (gend) *gend = '\0';
        for (char *q = g; (q = strstr(q, "<ZoneGroupMember ")) && n < MAX_MEMBERS; q++) {
            member_t *m = &s_m[n];
            char loc[160], inv[8];
            xml_attr(q, "UUID", m->uuid, sizeof(m->uuid));
            xml_attr(q, "Location", loc, sizeof(loc));
            xml_attr(q, "ZoneName", m->name, sizeof(m->name));
            xml_attr(q, "Invisible", inv, sizeof(inv));
            m->invisible = strcmp(inv, "1") == 0;
            snprintf(m->coord, sizeof(m->coord), "%s", coord);
            if (m->uuid[0] && parse_location(loc, m->ip, sizeof(m->ip), &m->port) == 0) n++;
        }
        if (!gend) break;
        p = gend + 1;
    }
    if (!n) return -1;
    s_nm = n;
    s_topo_at = plg_mono_ms();
    return 0;
}

/* Fills s_cur for the job from the layout. 0 when its speaker is in it. */
static int resolve(const job_t *j) {
    memset(&s_cur, 0, sizeof(s_cur));
    member_t *m = find_member(j);
    if (!m) return -1;
    member_t *c = by_uuid(m->coord);
    if (!c) c = m;
    snprintf(s_cur.pip, sizeof(s_cur.pip), "%s", m->ip);
    s_cur.pport = m->port;
    snprintf(s_cur.puuid, sizeof(s_cur.puuid), "%s", m->uuid);
    snprintf(s_cur.room, sizeof(s_cur.room), "%s", m->name);
    snprintf(s_cur.cip, sizeof(s_cur.cip), "%s", c->ip);
    s_cur.cport = c->port;
    snprintf(s_cur.cuuid, sizeof(s_cur.cuuid), "%s", c->uuid);
    int a = alias_get(j->host);
    if (is_ip(j->host) && strcmp(j->host, m->ip) != 0 && strcmp(s_alias[a].at, m->ip) != 0)
        printf("[*] " ID ": speaker %s (%s) is now at %s\n", j->host, m->name, m->ip);
    snprintf(s_alias[a].uuid, sizeof(s_alias[a].uuid), "%s", m->uuid);
    snprintf(s_alias[a].at, sizeof(s_alias[a].at), "%s", m->ip);
    s_alias[a].at_port = m->port;
    return 0;
}

/* No layout: everything goes to the configured host. 0 when it is an address. */
static int resolve_direct(const job_t *j) {
    memset(&s_cur, 0, sizeof(s_cur));
    char ip[16];
    if (is_ip(j->host)) {
        snprintf(ip, sizeof(ip), "%.15s", j->host);
    } else { /* a host name: looked up once per layout period */
        int a = alias_get(j->host);
        if (s_alias[a].dns_until <= plg_mono_ms()) {
            if (plg_lookup(j->host, ip, LOOKUP_MS) == 0) /* else the last known address stays */
                snprintf(s_alias[a].dns_ip, sizeof(s_alias[a].dns_ip), "%s", ip);
            s_alias[a].dns_until = plg_mono_ms() + (s_alias[a].dns_ip[0] ? TOPO_MAX_AGE_MS : LOOKUP_RETRY_MS);
        }
        if (!s_alias[a].dns_ip[0]) return -1;
        snprintf(ip, sizeof(ip), "%s", s_alias[a].dns_ip);
    }
    snprintf(s_cur.pip, sizeof(s_cur.pip), "%s", ip);
    snprintf(s_cur.cip, sizeof(s_cur.cip), "%s", ip);
    s_cur.pport = s_cur.cport = j->port;
    return 0;
}

/* ---- HTTP ---- */

static void req_close(void) {
    if (s_req.fd >= 0) close(s_req.fd);
    s_req.fd = -1;
}

/* Starts a SOAP request to ip:port. -1 when it could not connect, -2 when it is too large (logged). */
static int request(const char *ip, int port, int svc, const char *action, const char *args) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    if (plg_parse_ipv4(ip, &sin.sin_addr) != 0) return -1;
    const char *sv = s_svc[svc].name;
    int b = snprintf(s_body, sizeof(s_body),
                     "<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope "
                     "xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                     "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s "
                     "xmlns:u=\"urn:schemas-upnp-org:service:%s:1\">%s</u:%s></s:Body></s:Envelope>",
                     action, sv, args, action);
    int n = b < 0 || (size_t)b >= sizeof(s_body) ? -1
            : snprintf(s_out, sizeof(s_out),
                       "POST %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\n"
                       "Content-Type: text/xml; charset=\"utf-8\"\r\n"
                       "SOAPACTION: \"urn:schemas-upnp-org:service:%s:1#%s\"\r\n"
                       "Content-Length: %d\r\nConnection: close\r\n\r\n%s",
                       s_svc[svc].path, ip, port, sv, action, b, s_body);
    if (n < 0 || (size_t)n >= sizeof(s_out)) {
        printf("[-] " ID ": %s request too large, not sent\n", action);
        return -2;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        if (!is_state()) printf("[-] " ID ": %s to %s:%d: %s\n", action, ip, port, strerror(errno));
        close(fd);
        return -1;
    }
    s_req.fd = fd;
    s_req.out_len = (size_t)n;
    s_req.out_off = s_req.in_len = 0;
    s_req.deadline = plg_mono_ms() + (strcmp(action, "AddURIToQueue") == 0 ? SONOS_ADD_TIMEOUT_MS : SONOS_TIMEOUT_MS);
    snprintf(s_req.host, sizeof(s_req.host), "%s", ip);
    s_req.port = port;
    s_req.action = action;
    return 0;
}

/* ---- The engine: one job at a time, each step one request ---- */

static void step(int code, const char *resp, const char *err);

static void job_end(void) {
    s_phase = PH_IDLE;
    if (is_state()) {
        state_done();
        return;
    }
    held_reply(s_job.host, 1); /* it needed no request; a speaker that is away was refused before this */
    for (int i = 0; i < s_nst; i++) /* a command may have changed it */
        if (same_dev(&s_st[i].job, &s_job)) s_st[i].due = plg_mono_ms() + STATE_AFTER_KEY_MS;
}

/* A SOAP request of the current job, to its speaker or its group's coordinator. The job ends
 * when it cannot be sent. */
static void soap(int to_coord, int svc, const char *action, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void soap(int to_coord, int svc, const char *action, const char *fmt, ...) {
    static char args[sizeof(s_body)];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(args, sizeof(args), fmt, ap);
    va_end(ap);
    int rc = -2;
    if (n >= 0 && (size_t)n < sizeof(args))
        rc = request(to_coord ? s_cur.cip : s_cur.pip, to_coord ? s_cur.cport : s_cur.pport, svc, action, args);
    else printf("[-] " ID ": %s arguments too large, not sent\n", action);
    if (rc == 0) return;
    if (rc == -1) { /* as when no answer comes */
        s_topo_at = 0;
        drop_for(&s_job);
    }
    job_end();
}

static void topo_done(int ok, int no_answer);

static void topo_fetch(const char *ip, int port) {
    s_phase = PH_TOPO;
    if (request(ip, port, ZGT, "GetZoneGroupState", "") != 0) topo_done(0, 1);
}

static void ssdp_start(void) {
    static const char msg[] = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\n"
                              "MX: 1\r\nST: urn:schemas-upnp-org:device:ZonePlayer:1\r\n\r\n";
    if (s_ssdp < 0) {
        s_ssdp = socket(AF_INET, SOCK_DGRAM, 0);
        if (s_ssdp >= 0) fcntl(s_ssdp, F_SETFL, fcntl(s_ssdp, F_GETFL, 0) | O_NONBLOCK);
    }
    char old[1]; /* late answers to an earlier search may name addresses that are gone */
    while (s_ssdp >= 0 && recv(s_ssdp, old, sizeof(old), 0) >= 0) {}
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(SSDP_PORT);
    inet_pton(AF_INET, SSDP_ADDR, &to.sin_addr);
    s_nfound = 0;
    if (s_ssdp >= 0)
        for (int i = 0; i < 2; i++) sendto(s_ssdp, msg, sizeof(msg) - 1, 0, (struct sockaddr *)&to, sizeof(to));
    s_ssdp_deadline = plg_mono_ms() + SSDP_WAIT_MS;
    s_phase = PH_SSDP;
}

/* Answers to the M-SEARCH: the LOCATION of each speaker */
static void ssdp_read(void) {
    char buf[1500], from_ip[16];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    ssize_t n;
    while ((n = recvfrom(s_ssdp, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen)) > 0) {
        buf[n] = '\0';
        flen = sizeof(from);
        inet_ntop(AF_INET, &from.sin_addr, from_ip, sizeof(from_ip));
        if (!strstr(buf, "ZonePlayer")) continue;
        char *loc = strcasestr(buf, "\nLOCATION:");
        if (!loc) continue;
        loc += 10;
        while (*loc == ' ') loc++;
        char *eol = strpbrk(loc, "\r\n");
        if (eol) *eol = '\0';
        char ip[16], key[24];
        int port, dup = 0;
        /* a speaker answers for itself: a reply naming another host is ignored */
        if (parse_location(loc, ip, sizeof(ip), &port) != 0 || strcmp(ip, from_ip) != 0) continue;
        snprintf(key, sizeof(key), "%s:%d", ip, port);
        for (int i = 0; i < s_nfound; i++) dup |= strcmp(s_found[i], key) == 0;
        if (!dup && s_nfound < MAX_MEMBERS) snprintf(s_found[s_nfound++], sizeof(s_found[0]), "%s", key);
    }
}

/* The job's speaker is resolved: run it (a retry only when its group now has another coordinator) */
static void run(void) {
    if (s_job.retried && s_job.refused[0] && strcmp(s_cur.cuuid, s_job.refused) == 0) {
        job_end(); /* the group did not change: the refusal stands (logged) */
        return;
    }
    s_phase = PH_RUN;
    step(0, NULL, NULL);
}

/* The job goes to its configured host as it is (no layout, or the host is in none) */
static void begin_direct(void) {
    if (resolve_direct(&s_job) != 0) {
        if (!is_state()) printf("[-] " ID ": '%s' is not a speaker's address, or a room the Hub can find\n", s_job.host);
        drop_for(&s_job);
        job_end();
        return;
    }
    s_phase = PH_RUN;
    step(0, NULL, NULL);
}

static void begin(const job_t *j) {
    s_job = *j;
    s_job.step = s_job.idx = 0;
    if (s_job.retried) s_job.arg = s_job.asked;
    else s_job.asked = s_job.arg;
    if (s_job.cmd == C_DISCOVER) {
        ssdp_start();
        return;
    }
    if (s_job.cmd == C_GROUPALL) s_topo_at = 0; /* it asks other rooms: never by an old layout */
    int a = alias_find(s_job.host);
    if (a >= 0 && s_alias[a].direct_until > plg_mono_ms()) {
        begin_direct();
        return;
    }
    if (s_topo_at && plg_mono_ms() - s_topo_at < TOPO_MAX_AGE_MS && resolve(&s_job) == 0) {
        run();
        return;
    }
    /* the layout: from the configured address (or where that speaker was last seen), else a
     * speaker already known, else discovery */
    s_topo_ssdp_tried = 0;
    if (is_ip(s_job.host) && a >= 0 && s_alias[a].at[0]) {
        topo_fetch(s_alias[a].at, s_alias[a].at_port);
    } else if (is_ip(s_job.host)) {
        topo_fetch(s_job.host, s_job.port);
    } else if (s_nm) {
        topo_fetch(s_m[0].ip, s_m[0].port);
    } else {
        s_topo_ssdp_tried = 1;
        ssdp_start();
    }
}

/* The answer to the pairing button: the rooms discovery found */
static void discover_done(int ok) {
    char list[400], cfg[160], esc[96], text[600]; /* plg_status escapes up to 512 bytes */
    size_t len = 0;
    int rooms = 0, more = 0;
    cfg[0] = list[0] = '\0';
    for (int i = 0; ok && i < s_nm; i++) {
        if (s_m[i].invisible) continue;
        if (len + strlen(s_m[i].name) + 2 > 300) /* whole names only, the rest counted */
            more++;
        else
            len += (size_t)snprintf(list + len, sizeof(list) - len, "%s%s", rooms ? ", " : "", s_m[i].name);
        if (!rooms++) {
            plg_json_escape(s_m[i].name, esc, sizeof(esc));
            snprintf(cfg, sizeof(cfg), "\"host\": \"%s\"", esc);
        }
    }
    if (!rooms) {
        plg_status(ID, 0, "start_pair", "error", "No Sonos speaker answered. Enter the speaker's IP address "
                   "(discovery does not reach a speaker on another network or VLAN).", "");
        printf("[-] " ID ": discovery found no speaker\n");
    } else {
        char tail[32] = "";
        if (more) snprintf(tail, sizeof(tail), " and %d more", more);
        snprintf(text, sizeof(text), "Found %d room%s: %s%s. Set IP Address or Room to the one this device controls.",
                 rooms, rooms == 1 ? "" : "s", list, tail);
        plg_status(ID, 1, "start_pair", "done", text, cfg);
        printf("[*] " ID ": discovery found %d room(s)\n", rooms);
    }
    job_end();
}

/* The layout arrived, or not (no_answer: the speaker asked did not answer at all) */
static void topo_done(int ok, int no_answer) {
    if (s_job.cmd == C_DISCOVER) {
        discover_done(ok);
        return;
    }
    if (ok && resolve(&s_job) == 0) {
        run();
        return;
    }
    /* Not found: one discovery round finds a room, or a speaker that moved (known by its ID) */
    int a = alias_find(s_job.host);
    int known_id = a >= 0 && s_alias[a].uuid[0];
    if (!s_topo_ssdp_tried && (!is_ip(s_job.host) || known_id)) {
        s_topo_ssdp_tried = 1;
        ssdp_start();
        return;
    }
    if (is_ip(s_job.host) && no_answer) { /* it was asked itself and did not answer */
        drop_for(&s_job);
        job_end();
        return;
    }
    if (!is_ip(s_job.host) && !plg_host_name_ok(s_job.host)) { /* "Living Room": not a host name either */
        if (!is_state()) printf("[-] " ID ": no room named '%s'%s\n", s_job.host, ok ? "" : " (no group layout)");
        drop_for(&s_job);
        job_end();
        return;
    }
    /* An address or host name in no layout: straight to it for a while (a one-word name that is
     * not a room is tried as a host name) */
    a = alias_get(s_job.host);
    s_alias[a].direct_until = plg_mono_ms() + TOPO_MAX_AGE_MS;
    begin_direct();
}

static void ssdp_done(void) {
    if (s_nfound) {
        char ip[16];
        int port = 1400;
        if (sscanf(s_found[0], "%15[^:]:%d", ip, &port) == 2) {
            topo_fetch(ip, port);
            return;
        }
    }
    if (s_job.cmd != C_DISCOVER && !is_state()) printf("[-] " ID ": no Sonos speaker answered discovery\n");
    topo_done(0, 0);
}

/* ---- Commands, step by step: step 0 starts, each answer comes back with the next step ---- */

static const char *s_modes[2][3] = {{"NORMAL", "REPEAT_ALL", "REPEAT_ONE"},
                                    {"SHUFFLE_NOREPEAT", "SHUFFLE", "SHUFFLE_REPEAT_ONE"}};

/* Plays what is in s_fav_*: a stream or input at once, anything else through the queue */
static void play_fav(int st, const char *resp) {
    static const char *const direct[] = {"x-sonosapi-stream:", "x-sonosapi-radio:", "x-rincon-mp3radio:",
                                         "x-sonosapi-hls:", "x-sonosapi-hls-static:", "aac:", "hls-radio:",
                                         "x-rincon-stream:", "x-sonos-htastream:", "x-rincon:", NULL};
    int is_direct = 0;
    for (int i = 0; direct[i]; i++) is_direct |= strncmp(s_fav_uri, direct[i], strlen(direct[i])) == 0;
    if (is_direct) {
        if (st == 0)
            soap(1, AVT, "SetAVTransportURI", "<InstanceID>0</InstanceID><CurrentURI>%s</CurrentURI>"
                 "<CurrentURIMetaData>%s</CurrentURIMetaData>", s_fav_uri, s_fav_md);
        else if (st == 1)
            soap(1, AVT, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>");
        else {
            printf("[*] " ID ": playing %s\n", s_fav_title);
            job_end();
        }
        return;
    }
    if (!s_cur.cuuid[0]) {
        printf("[-] " ID ": %s plays from the queue, which needs the group layout (not known)\n", s_fav_title);
        job_end();
        return;
    }
    switch (st) {
    case 0: /* at the end of the queue: when the speaker refuses it, the old queue is still there */
        soap(1, AVT, "AddURIToQueue", "<InstanceID>0</InstanceID><EnqueuedURI>%s</EnqueuedURI>"
             "<EnqueuedURIMetaData>%s</EnqueuedURIMetaData><DesiredFirstTrackNumberEnqueued>0"
             "</DesiredFirstTrackNumberEnqueued><EnqueueAsNext>0</EnqueueAsNext>", s_fav_uri, s_fav_md);
        break;
    case 1: {
        long first = tag_long(resp, "FirstTrackNumberEnqueued", 1);
        if (first > 1) { /* then what was there before it goes */
            soap(1, AVT, "RemoveTrackRangeFromQueue", "<InstanceID>0</InstanceID><UpdateID>0</UpdateID>"
                 "<StartingIndex>1</StartingIndex><NumberOfTracks>%ld</NumberOfTracks>", first - 1);
            break;
        }
        s_job.step++;
    } /* fall through */
    case 2:
        soap(1, AVT, "SetAVTransportURI", "<InstanceID>0</InstanceID><CurrentURI>x-rincon-queue:%s#0</CurrentURI>"
             "<CurrentURIMetaData></CurrentURIMetaData>", s_cur.cuuid);
        break;
    case 3: soap(1, AVT, "Seek", "<InstanceID>0</InstanceID><Unit>TRACK_NR</Unit><Target>1</Target>"); break;
    case 4: soap(1, AVT, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>"); break;
    default:
        printf("[*] " ID ": playing %s from the queue\n", s_fav_title);
        job_end();
    }
}

/* From a Browse answer (in s_in, changed): the first item, or the one titled title, into
 * s_fav_*. 0 when found, -2 when found but too long to keep. */
static int fav_item(const char *title) {
    char *r = strstr(s_in, "<Result>");
    char *e = r ? strstr(r, "</Result>") : NULL;
    if (!r || !e) return -1;
    r += strlen("<Result>");
    *e = '\0';
    xml_unescape(r); /* DIDL-Lite escaped once inside SOAP: res and resMD are then as SOAP needs them */
    for (char *it = r; (it = strstr(it, "<item")); it++) {
        if (it[5] != ' ' && it[5] != '>') continue; /* another tag, such as <itemGroup> */
        char *iend = strstr(it, "</item>");
        if (!iend) break;
        *iend = '\0';
        char t[sizeof(s_fav_title) - 16]; /* room for "favourite ''" */
        xml_tag(it, "dc:title", t, sizeof(t));
        xml_unescape(t);
        if (!title || name_eq(t, title)) {
            snprintf(s_fav_title, sizeof(s_fav_title), "favourite '%s'", t);
            if (xml_tag(it, "res", s_fav_uri, sizeof(s_fav_uri)) != 0 ||
                xml_tag(it, "r:resMD", s_fav_md, sizeof(s_fav_md)) != 0) return -2;
            return s_fav_uri[0] ? 0 : -1;
        }
        it = iend;
    }
    return -1;
}

static void browse_favs(int start, int count) {
    soap(0, CD, "Browse", "<ObjectID>FV:2</ObjectID><BrowseFlag>BrowseDirectChildren</BrowseFlag>"
         "<Filter>dc:title,res,upnp:class</Filter><StartingIndex>%d</StartingIndex>"
         "<RequestedCount>%d</RequestedCount><SortCriteria></SortCriteria>", start, count);
}

/* What is playing, by its address: an input, a radio, or the service a track comes from. NULL
 * when it is none of these. The sid numbers are Sonos's own (MusicServices ListAvailableServices). */
static const char *source_of(const char *uri) {
    static const struct { const char *start, *name; } by_start[] = {
        {"x-rincon-stream:", "Line-In"},      {"x-sonos-htastream:", "TV"},  {"x-sonos-spotify:", "Spotify"},
        {"x-file-cifs:", "Music Library"},    {"x-rincon-mp3radio:", "Radio"}};
    static const struct { int sid; const char *name; } by_sid[] = {
        {2, "Deezer"},         {12, "Spotify"},        {31, "Qobuz"},   {160, "SoundCloud"},
        {174, "TIDAL"},        {201, "Amazon Music"},  {204, "Apple Music"}, {212, "Plex"},
        {239, "Audible"},      {254, "TuneIn"},        {284, "YouTube Music"}, {303, "Sonos Radio"},
        {333, "TuneIn"}};
    for (size_t i = 0; i < sizeof(by_start) / sizeof(by_start[0]); i++)
        if (strncmp(uri, by_start[i].start, strlen(by_start[i].start)) == 0) return by_start[i].name;
    if (strncmp(uri, "x-sonos-vli:", 12) == 0) /* sent from another app */
        return strstr(uri, "airplay") ? "AirPlay" : strstr(uri, "spotify") ? "Spotify" : NULL;
    const char *p = strstr(uri, "sid=");
    int sid = p ? atoi(p + 4) : 0;
    for (size_t i = 0; sid && i < sizeof(by_sid) / sizeof(by_sid[0]); i++)
        if (by_sid[i].sid == sid) return by_sid[i].name;
    return NULL;
}

/* One state read: what an answer lacks stays not known (-1, NULL) */
static void state_step(int st, int code, const char *resp) {
    const job_t *j = &s_job;
    static const char inst[] = "<InstanceID>0</InstanceID>", master[] = "<Channel>Master</Channel>";
    char v[1024] = "";
    int ok = code == 200;
    switch (st) {
    case 0:
        soap(1, AVT, "GetTransportInfo", "%s", inst);
        return;
    case 1:
        if (ok) xml_tag(resp, "CurrentTransportState", v, sizeof(v));
        s_read.playing = strcmp(v, "PLAYING") == 0 || strcmp(v, "TRANSITIONING") == 0 ? "playing"
                         : strcmp(v, "PAUSED_PLAYBACK") == 0 ? "paused" : v[0] ? "idle" : NULL;
        if (j->group) soap(1, GRC, "GetGroupVolume", "%s", inst);
        else soap(0, RC, "GetVolume", "%s%s", inst, master);
        return;
    case 2:
        s_read.volume = ok ? (int)tag_long(resp, "CurrentVolume", -1) : -1;
        if (s_read.volume > 100) s_read.volume = -1;
        if (j->group) soap(1, GRC, "GetGroupMute", "%s", inst);
        else soap(0, RC, "GetMute", "%s%s", inst, master);
        return;
    case 3:
        s_read.muted = ok ? (int)tag_long(resp, "CurrentMute", -1) : -1;
        soap(1, AVT, "GetMediaInfo", "%s", inst);
        return;
    case 4:
        if (ok) {
            xml_tag(resp, "CurrentURI", v, sizeof(v));
            np_parse_media_station(resp);
        }
        s_read.app = source_of(v);
        s_read_is_queue = strncmp(v, "x-rincon-queue:", 15) == 0;
        if (s_read_is_queue || (s_read.playing && strcmp(s_read.playing, "idle") != 0)) {
            soap(1, AVT, "GetPositionInfo", "%s", inst);
            return;
        }
        break;
    default:
        if (ok) {
            xml_tag(resp, "TrackURI", v, sizeof(v));
            const char *track_app = source_of(v);
            if (s_read_is_queue || track_app) s_read.app = track_app;
            np_parse_position(resp, v, &s_read);
        } else if (s_read.playing && strcmp(s_read.playing, "idle") != 0 && s_read_station[0]) {
            snprintf(s_read.title, sizeof(s_read.title), "%s", s_read_station);
        }
    }
    s_read_ok = 1;
    job_end();
}

/* An answer (or none) to the current job's request: code is the HTTP status, -1 none came */
static void step(int code, const char *resp, const char *err) {
    job_t *j = &s_job;
    int st = j->step++;
    if (st > 0 && code != -1) answered(j->host, 1);
    if (is_state()) {
        if (code == -1) job_end(); /* s_read_ok is not set: away */
        else state_step(st, code, resp);
        return;
    }
    if (j->cmd == C_GROUPALL && st > 0 && code != 200) { /* one room that cannot join: on to the next */
        printf("[-] " ID ": %s did not join (%s)\n", s_m[j->idx].name, code > 0 ? "refused" : err ? err : "failed");
        code = 200;
    }
    if (code == -1) { /* no answer: the speaker is away */
        printf("[-] " ID ": %s to %s:%d %s\n", s_req.action, s_req.host, s_req.port, err ? err : "failed");
        s_topo_at = 0; /* the next command reads the layout again (finds a speaker that moved) */
        drop_for(j);
        job_end();
        return;
    }
    if (code < -1) { /* an answer too large to read */
        job_end();
        return;
    }
    if (code > 0 && code != 200) {
        char e[16];
        xml_tag(resp, "errorCode", e, sizeof(e));
        int ec = atoi(e);
        if (ec == 701 && strcmp(s_req.action, "Pause") == 0) { /* a source that cannot pause (radio) */
            printf("[*] " ID ": cannot pause this source, Stop\n");
            j->step = 1000;
            soap(1, AVT, "Stop", "<InstanceID>0</InstanceID>");
            return;
        }
        if ((ec == 401 || ec == 402) && (strstr(s_req.action, "EQ") || strstr(s_req.action, "Loudness"))) {
            printf("[-] " ID ": %s: this speaker does not have it\n", s_req.action);
            job_end();
            return;
        }
        if (j->cmd == C_VOLREL && !j->group && st == 20) { /* Master refused the read: the LF channel */
            j->step = 21;
            soap(0, RC, "GetVolume", "<InstanceID>0</InstanceID><Channel>LF</Channel>");
            return;
        }
        if (j->cmd == C_VOLREL && !j->group && st == 1 && ec == 803) {
            /* Refuses SetRelativeVolume (e.g. the Arc's surrounds): read its volume and set it,
             * and send it that way from now on */
            printf("[*] " ID ": this speaker refuses SetRelativeVolume, reading and setting its volume\n");
            s_alias[alias_get(j->host)].norel = 1;
            j->step = 20;
            soap(0, RC, "GetVolume", "<InstanceID>0</InstanceID><Channel>Master</Channel>");
            return;
        }
        printf("[-] " ID ": %s answered HTTP %d%s%s\n", s_req.action, code, e[0] ? ", UPnP error " : "", e);
        if (!j->retried && s_topo_at && s_cur.cuuid[0]) { /* the group may have changed: sent again if so */
            job_t again = *j;
            again.retried = 1;
            snprintf(again.refused, sizeof(again.refused), "%s", s_cur.cuuid);
            s_topo_at = 0;
            begin(&again);
            return;
        }
        job_end();
        return;
    }
    if (st >= 1000) { /* the Stop that replaced a Pause */
        printf("[*] " ID ": Stop\n");
        job_end();
        return;
    }

    char v[64];
    long n;
    int a;
    switch (j->cmd) {
    case C_VOLREL:
        a = alias_get(j->host);
        if (st == 0) {
            /* with a cap, up steps go no further than it from the last known volume */
            if (j->maxvol < 100 && j->arg > 0 && s_alias[a].vol_at && s_alias[a].vol_group == j->group &&
                plg_mono_ms() - s_alias[a].vol_at < 10000) {
                if (s_alias[a].vol >= j->maxvol) {
                    printf("[*] " ID ": volume at max_volume %d\n", j->maxvol);
                    job_end();
                    return;
                }
                if (s_alias[a].vol + j->arg > j->maxvol) j->arg = j->maxvol - s_alias[a].vol;
            }
            if (j->group) {
                j->step = 10; /* Sonos scales each speaker from a snapshot of the group volume */
                soap(1, GRC, "SnapshotGroupVolume", "<InstanceID>0</InstanceID>");
            } else if (s_alias[a].norel) { /* known to refuse SetRelativeVolume */
                j->step = 20;
                soap(0, RC, "GetVolume", "<InstanceID>0</InstanceID><Channel>Master</Channel>");
            } else {
                soap(0, RC, "SetRelativeVolume", "<InstanceID>0</InstanceID><Channel>Master</Channel>"
                     "<Adjustment>%ld</Adjustment>", j->arg);
            }
            return;
        }
        if (st == 20 || st == 21) { /* the volume read: set it plus the step, within 0 and max_volume */
            n = tag_long(resp, "CurrentVolume", -1);
            if (n < 0 || n > 100) {
                printf("[-] " ID ": the volume could not be read\n");
                job_end();
                return;
            }
            n += j->arg;
            if (n > j->maxvol) n = j->maxvol;
            if (n < 0) n = 0;
            j->arg = n; /* the volume set, for the log */
            j->step = 22;
            soap(0, RC, "SetVolume", "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredVolume>%ld"
                 "</DesiredVolume>", n);
            return;
        }
        if (st == 22) {
            printf("[*] " ID ": volume -> %ld\n", j->arg);
            s_alias[a].vol = (int)j->arg;
            s_alias[a].vol_group = 0;
            s_alias[a].vol_at = plg_mono_ms();
            job_end();
            return;
        }
        if (st == 10) {
            soap(1, GRC, "SetRelativeGroupVolume", "<InstanceID>0</InstanceID><Adjustment>%ld</Adjustment>", j->arg);
            return;
        }
        if (st == 1 || st == 11) {
            n = tag_long(resp, "NewVolume", -1);
            printf("[*] " ID ": %svolume %+ld -> %ld\n", j->group ? "group " : "", j->arg, n);
            if (n >= 0) {
                s_alias[a].vol = (int)n;
                s_alias[a].vol_group = j->group;
                s_alias[a].vol_at = plg_mono_ms();
            }
            if (j->maxvol < 100 && n > j->maxvol) {
                s_alias[a].vol = j->maxvol;
                if (j->group)
                    soap(1, GRC, "SetGroupVolume", "<InstanceID>0</InstanceID><DesiredVolume>%d</DesiredVolume>",
                         j->maxvol);
                else
                    soap(0, RC, "SetVolume", "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredVolume>%d"
                         "</DesiredVolume>", j->maxvol);
                return;
            }
        }
        job_end();
        return;
    case C_SETVOL:
        if (st == 0) {
            if (j->arg > j->maxvol) j->arg = j->maxvol;
            if (j->group)
                soap(1, GRC, "SetGroupVolume", "<InstanceID>0</InstanceID><DesiredVolume>%ld</DesiredVolume>", j->arg);
            else
                soap(0, RC, "SetVolume", "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredVolume>%ld"
                     "</DesiredVolume>", j->arg);
            return;
        }
        printf("[*] " ID ": %sSetVolume %ld\n", j->group ? "group " : "", j->arg);
        a = alias_get(j->host);
        s_alias[a].vol = (int)j->arg;
        s_alias[a].vol_group = j->group;
        s_alias[a].vol_at = plg_mono_ms();
        job_end();
        return;
    case C_MUTE_TOGGLE:
    case C_MUTE_ON:
    case C_MUTE_OFF:
        if (st == 0 && j->cmd == C_MUTE_TOGGLE) {
            if (j->group) soap(1, GRC, "GetGroupMute", "<InstanceID>0</InstanceID>");
            else soap(0, RC, "GetMute", "<InstanceID>0</InstanceID><Channel>Master</Channel>");
            return;
        }
        if (st == 0 || (st == 1 && j->cmd == C_MUTE_TOGGLE)) {
            if (j->cmd == C_MUTE_TOGGLE) j->arg = !tag_long(resp, "CurrentMute", 0); /* GetGroupMute answers CurrentMute too */
            else j->arg = j->cmd == C_MUTE_ON;
            if (j->group)
                soap(1, GRC, "SetGroupMute", "<InstanceID>0</InstanceID><DesiredMute>%ld</DesiredMute>", j->arg);
            else
                soap(0, RC, "SetMute", "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredMute>%ld"
                     "</DesiredMute>", j->arg);
            return;
        }
        printf("[*] " ID ": %sSetMute %ld\n", j->group ? "group " : "", j->arg);
        job_end();
        return;
    case C_PLAYPAUSE:
        if (st == 0) {
            soap(1, AVT, "GetTransportInfo", "<InstanceID>0</InstanceID>");
        } else if (st == 1) {
            xml_tag(resp, "CurrentTransportState", v, sizeof(v));
            printf("[*] " ID ": PlayPause: %s\n", v);
            if (strcmp(v, "PLAYING") == 0 || strcmp(v, "TRANSITIONING") == 0)
                soap(1, AVT, "Pause", "<InstanceID>0</InstanceID>");
            else
                soap(1, AVT, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>");
        } else {
            printf("[*] " ID ": %s\n", s_req.action);
            job_end();
        }
        return;
    case C_PLAY:
    case C_PAUSE:
    case C_STOP:
    case C_NEXT:
        if (st == 0) {
            if (j->cmd == C_PLAY) soap(1, AVT, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>");
            else soap(1, AVT, j->cmd == C_PAUSE ? "Pause" : j->cmd == C_STOP ? "Stop" : "Next", "<InstanceID>0</InstanceID>");
            return;
        }
        printf("[*] " ID ": %s\n", s_req.action);
        job_end();
        return;
    case C_PREV:
    case C_SEEKREL:
        if (st == 0) {
            soap(1, AVT, "GetPositionInfo", "<InstanceID>0</InstanceID>");
            return;
        }
        if (st == 1) {
            long pos = hms(resp, "RelTime"), dur = hms(resp, "TrackDuration");
            if (j->cmd == C_PREV) {
                if (pos > RESTART_AFTER_S) {
                    soap(1, AVT, "Seek", "<InstanceID>0</InstanceID><Unit>REL_TIME</Unit><Target>0:00:00</Target>");
                } else {
                    j->arg = -1;
                    soap(1, AVT, "Previous", "<InstanceID>0</InstanceID>");
                }
                return;
            }
            if (pos < 0) { /* a stream has no position (NOT_IMPLEMENTED) */
                printf("[-] " ID ": nothing to seek in (no track position)\n");
                job_end();
                return;
            }
            long t = pos + j->arg < 0 ? 0 : pos + j->arg;
            if (dur > 1 && t >= dur) t = dur - 1; /* past the end Sonos refuses the seek */
            j->arg = t;
            soap(1, AVT, "Seek", "<InstanceID>0</InstanceID><Unit>REL_TIME</Unit><Target>%ld:%02ld:%02ld</Target>",
                 t / 3600, t / 60 % 60, t % 60);
            return;
        }
        if (j->cmd == C_PREV && j->arg < 0) printf("[*] " ID ": Previous\n");
        else if (j->cmd == C_PREV) printf("[*] " ID ": Previous: back to the start of the track\n");
        else printf("[*] " ID ": Seek to %ld:%02ld:%02ld\n", j->arg / 3600, j->arg / 60 % 60, j->arg % 60);
        job_end();
        return;
    case C_FAV:
    case C_FAV_NAME:
        if (st == 0) {
            j->idx = j->cmd == C_FAV ? (int)j->arg - 1 : 0;
            browse_favs(j->idx, j->cmd == C_FAV ? 1 : FAV_PAGE);
            return;
        }
        if (st == 1) {
            long total = tag_long(resp, "TotalMatches", 0);
            int found = fav_item(j->cmd == C_FAV ? NULL : j->text);
            if (found == 0) {
                play_fav(0, NULL);
                return;
            }
            if (found == -2) {
                printf("[-] " ID ": %s: its address is too long to play\n", s_fav_title);
                job_end();
                return;
            }
            if (j->cmd == C_FAV_NAME && j->idx + FAV_PAGE < total) { /* the next page */
                j->idx += FAV_PAGE;
                j->step = 1;
                browse_favs(j->idx, FAV_PAGE);
                return;
            }
            if (j->cmd == C_FAV) printf("[-] " ID ": no favourite %ld (My Sonos has %ld)\n", j->arg, total);
            else printf("[-] " ID ": no favourite named '%s'\n", j->text);
            job_end();
            return;
        }
        play_fav(st - 1, resp);
        return;
    case C_LINEIN:
    case C_TV:
        if (st == 0) {
            if (!s_cur.puuid[0]) {
                printf("[-] " ID ": %s needs the group layout (not known)\n", j->cmd == C_TV ? "TV" : "LineIn");
                job_end();
                return;
            }
            snprintf(s_fav_uri, sizeof(s_fav_uri), j->cmd == C_TV ? "x-sonos-htastream:%s:spdif" : "x-rincon-stream:%s",
                     s_cur.puuid);
            snprintf(s_fav_title, sizeof(s_fav_title), "%s", j->cmd == C_TV ? "TV" : "line-in");
            s_fav_md[0] = '\0';
        }
        play_fav(st, resp);
        return;
    case C_JOIN:
        if (st == 0) {
            member_t *t = by_room(j->text);
            if (!s_cur.puuid[0]) printf("[-] " ID ": Join needs the group layout (not known)\n");
            else if (!t) printf("[-] " ID ": Join: no room named '%s'\n", j->text);
            else if (strcmp(t->coord, s_cur.cuuid) == 0) printf("[*] " ID ": already grouped with %s\n", j->text);
            else {
                soap(0, AVT, "SetAVTransportURI", "<InstanceID>0</InstanceID><CurrentURI>x-rincon:%s</CurrentURI>"
                     "<CurrentURIMetaData></CurrentURIMetaData>", t->coord);
                return;
            }
            job_end();
            return;
        }
        printf("[*] " ID ": %s joined %s\n", s_cur.room, j->text);
        s_topo_at = 0;
        job_end();
        return;
    case C_LEAVE:
        if (st == 0) {
            soap(0, AVT, "BecomeCoordinatorOfStandaloneGroup", "<InstanceID>0</InstanceID>");
            return;
        }
        printf("[*] " ID ": %s left its group\n", s_cur.room[0] ? s_cur.room : j->host);
        s_topo_at = 0;
        job_end();
        return;
    case C_GROUPALL:
        if (!s_cur.cuuid[0]) {
            printf("[-] " ID ": GroupAll needs the group layout (not known)\n");
            job_end();
            return;
        }
        if (st > 0) j->idx++;
        for (; j->idx < s_nm; j->idx++) { /* each visible room not yet in this group, one at a time */
            member_t *m = &s_m[j->idx];
            if (m->invisible || strcmp(m->coord, s_cur.cuuid) == 0) continue;
            char args[160];
            snprintf(args, sizeof(args), "<InstanceID>0</InstanceID><CurrentURI>x-rincon:%s</CurrentURI>"
                     "<CurrentURIMetaData></CurrentURIMetaData>", s_cur.cuuid);
            if (request(m->ip, m->port, AVT, "SetAVTransportURI", args) == 0) {
                printf("[*] " ID ": %s joins %s\n", m->name, s_cur.room);
                return;
            }
        }
        s_topo_at = 0;
        job_end();
        return;
    case C_SHUFFLE:
    case C_REPEAT:
        if (st == 0) {
            soap(1, AVT, "GetTransportSettings", "<InstanceID>0</InstanceID>");
        } else if (st == 1) {
            int sh = 0, rp = 0;
            xml_tag(resp, "PlayMode", v, sizeof(v));
            for (int x = 0; x < 2; x++)
                for (int y = 0; y < 3; y++)
                    if (strcmp(v, s_modes[x][y]) == 0) sh = x, rp = y;
            if (j->cmd == C_SHUFFLE) sh = !sh;
            else rp = (rp + 1) % 3; /* off, all, one, off */
            j->arg = sh * 3 + rp;
            soap(1, AVT, "SetPlayMode", "<InstanceID>0</InstanceID><NewPlayMode>%s</NewPlayMode>", s_modes[sh][rp]);
        } else {
            printf("[*] " ID ": play mode %s\n", s_modes[j->arg / 3][j->arg % 3]);
            job_end();
        }
        return;
    case C_XFADE:
        if (st == 0) {
            soap(1, AVT, "GetCrossfadeMode", "<InstanceID>0</InstanceID>");
        } else if (st == 1) {
            j->arg = !tag_long(resp, "CrossfadeMode", 0);
            soap(1, AVT, "SetCrossfadeMode", "<InstanceID>0</InstanceID><CrossfadeMode>%ld</CrossfadeMode>", j->arg);
        } else {
            printf("[*] " ID ": crossfade %s\n", j->arg ? "on" : "off");
            job_end();
        }
        return;
    case C_SLEEP:
    case C_SLEEP_CYCLE:
        if (st == 0 && j->cmd == C_SLEEP_CYCLE) {
            soap(1, AVT, "GetRemainingSleepTimerDuration", "<InstanceID>0</InstanceID>");
            return;
        }
        if (st == 0 || (st == 1 && j->cmd == C_SLEEP_CYCLE)) {
            if (j->cmd == C_SLEEP_CYCLE) { /* off, 15, 30, 60, 90 minutes, off */
                static const int mins[] = {15, 30, 60, 90};
                long left = hms(resp, "RemainingSleepTimerDuration");
                j->arg = 0;
                for (int i = 0; i < 4 && !j->arg; i++)
                    if (left < mins[i] * 60L - 60) j->arg = mins[i];
            }
            if (j->arg > 0)
                soap(1, AVT, "ConfigureSleepTimer", "<InstanceID>0</InstanceID><NewSleepTimerDuration>%ld:%02ld:00"
                     "</NewSleepTimerDuration>", j->arg / 60, j->arg % 60);
            else
                soap(1, AVT, "ConfigureSleepTimer", "<InstanceID>0</InstanceID><NewSleepTimerDuration>"
                     "</NewSleepTimerDuration>");
            return;
        }
        if (j->arg > 0) printf("[*] " ID ": sleep timer %ld min\n", j->arg);
        else printf("[*] " ID ": sleep timer off\n");
        job_end();
        return;
    case C_BASS_REL:
    case C_TREBLE_REL:
    case C_SETBASS:
    case C_SETTREBLE: {
        int bass = j->cmd == C_BASS_REL || j->cmd == C_SETBASS;
        int rel = j->cmd == C_BASS_REL || j->cmd == C_TREBLE_REL;
        const char *what = bass ? "Bass" : "Treble";
        if (st == 0 && rel) {
            soap(0, RC, bass ? "GetBass" : "GetTreble", "<InstanceID>0</InstanceID>");
            return;
        }
        if (st == 0 || (st == 1 && rel)) {
            if (rel) j->arg += tag_long(resp, bass ? "CurrentBass" : "CurrentTreble", 0);
            j->arg = j->arg < -10 ? -10 : j->arg > 10 ? 10 : j->arg;
            soap(0, RC, bass ? "SetBass" : "SetTreble", "<InstanceID>0</InstanceID><Desired%s>%ld</Desired%s>", what,
                 j->arg, what);
            return;
        }
        printf("[*] " ID ": %s %ld\n", what, j->arg);
        job_end();
        return;
    }
    case C_LOUDNESS:
        if (st == 0) {
            soap(0, RC, "GetLoudness", "<InstanceID>0</InstanceID><Channel>Master</Channel>");
        } else if (st == 1) {
            j->arg = !tag_long(resp, "CurrentLoudness", 0);
            soap(0, RC, "SetLoudness", "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredLoudness>%ld"
                 "</DesiredLoudness>", j->arg);
        } else {
            printf("[*] " ID ": loudness %s\n", j->arg ? "on" : "off");
            job_end();
        }
        return;
    case C_NIGHT:
    case C_SPEECH:
    case C_SUB_REL: {
        const char *eq = j->cmd == C_NIGHT ? "NightMode" : j->cmd == C_SPEECH ? "DialogLevel" : "SubGain";
        if (st == 0) {
            soap(0, RC, "GetEQ", "<InstanceID>0</InstanceID><EQType>%s</EQType>", eq);
        } else if (st == 1) {
            long cur = tag_long(resp, "CurrentValue", 0);
            if (j->cmd == C_SUB_REL) j->arg = cur + j->arg < -15 ? -15 : cur + j->arg > 15 ? 15 : cur + j->arg;
            else j->arg = !cur;
            soap(0, RC, "SetEQ", "<InstanceID>0</InstanceID><EQType>%s</EQType><DesiredValue>%ld</DesiredValue>", eq,
                 j->arg);
        } else {
            printf("[*] " ID ": %s %ld\n", eq, j->arg);
            job_end();
        }
        return;
    }
    default:
        job_end();
    }
}

/* The request in flight is over: code is its HTTP status, -1 no answer, -2 too large */
static void req_done(int code, const char *err) {
    if (s_phase == PH_TOPO) {
        int ok = code == 200 && parse_topology() == 0;
        if (code == -1 && !is_state()) printf("[-] " ID ": group layout from %s:%d: %s\n", s_req.host, s_req.port, err);
        topo_done(ok, code == -1);
        return;
    }
    step(code, s_in, err);
}

/* A chunked answer's body joined in place (Sonos sends large answers, such as favourites and the
 * group layout, in 4 KB chunks: the size lines would otherwise land inside the XML) */
static void dechunk(char *buf) {
    char *body = strstr(buf, "\r\n\r\n");
    if (!body) return;
    *body = '\0';
    char *te = strcasestr(buf, "\nTransfer-Encoding:"), *ch = te ? strcasestr(te, "chunked") : NULL;
    int chunked = ch && !memchr(te + 1, '\n', (size_t)(ch - te - 1));
    *body = '\r';
    if (!chunked) return;
    char *r = body + 4, *w = r, *end, *stop = r + strlen(r);
    for (;;) {
        unsigned long n = strtoul(r, &end, 16);
        char *data = strstr(end, "\r\n");
        if (end == r || !data || n == 0) break;
        data += 2;
        size_t have = (size_t)(stop - data);
        if (n > have) n = have; /* a cut answer: keep what came */
        memmove(w, data, n);
        w += n;
        r = data + n;
        if (r[0] == '\r' && r[1] == '\n') r += 2;
    }
    *w = '\0';
}

static void req_step(short revents) {
    if (plg_mono_ms() >= s_req.deadline) {
        const char *why = s_req.out_off < s_req.out_len ? "timed out connecting" : "timed out waiting for an answer";
        req_close();
        req_done(-1, why);
        return;
    }
    if (!revents) return;
    if (s_req.out_off < s_req.out_len) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(s_req.fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err) {
            req_close();
            req_done(-1, strerror(err));
            return;
        }
        ssize_t n = send(s_req.fd, s_out + s_req.out_off, s_req.out_len - s_req.out_off, MSG_NOSIGNAL);
        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            req_close();
            req_done(-1, strerror(errno));
        } else if (n > 0) {
            s_req.out_off += (size_t)n;
        }
        return;
    }
    ssize_t n = recv(s_req.fd, s_in + s_req.in_len, sizeof(s_in) - 1 - s_req.in_len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n > 0) s_req.in_len += (size_t)n;
    s_in[s_req.in_len] = '\0';
    /* chunked, the envelope's end can be split: then the last chunk (of size 0) tells */
    int complete = strstr(s_in, "</s:Envelope>") || strstr(s_in, "\r\n0\r\n\r\n");
    int full = s_req.in_len == sizeof(s_in) - 1;
    /* Sonos closes the connection after the answer; its end also completes it */
    if (n <= 0 || complete || full) {
        req_close();
        if (full && !complete) {
            printf("[-] " ID ": %s answer larger than %u bytes, not read\n", s_req.action, (unsigned)sizeof(s_in));
            req_done(-2, NULL);
            return;
        }
        int code = strncmp(s_in, "HTTP/", 5) == 0 && strchr(s_in, ' ') ? atoi(strchr(s_in, ' ') + 1) : -1;
        dechunk(s_in);
        req_done(code > 0 ? code : -1, code > 0 ? NULL : "gave no HTTP answer");
    }
}

/* ---- Datagrams ---- */

/* Adds d to the summed steps acc (volume or seek) for the speaker of j */
static const char *add(job_t *acc, const job_t *j, int cmd, long d) {
    if (acc->arg && !same_dev(acc, j)) {
        const char *why = push(acc); /* steps still owed to another speaker go out as they are */
        if (why) return why;
        acc->arg = 0;
    }
    long sum = acc->arg + d;
    uint64_t since = acc->arg ? acc->since : plg_mono_ms();
    *acc = *j;
    acc->since = since;
    acc->cmd = cmd;
    acc->arg = sum;
    return NULL;
}

/* A held Rewind/FastForward ends (release, another press, or no frame for a while): it skips
 * track unless it scanned */
static const char *scan_end(void) {
    int skip = s_scan.active && !s_scan.scanned;
    s_scan.active = 0;
    return skip ? push(&s_scan.skip) : NULL;
}

static const char *run_command(const char *buf, const plg_msg_t *m) {
    if (m->stale) return "the repeat waited too long";
    if (!m->command[0]) return "no command";
    if (!m->host[0]) return "the device needs its speaker's IP address or room name";
    int a = alias_find(m->host);
    if (a >= 0 && s_alias[a].away && s_nheld == sizeof(s_held) / sizeof(s_held[0])) return AWAY;
    job_t j;
    memset(&j, 0, sizeof(j));
    snprintf(j.host, sizeof(j.host), "%s", m->host);
    j.port = (int)plg_json_num(buf, "port", 1400, 1, 65535);
    j.group = plg_json_true(buf, "group_volume");
    j.maxvol = (int)plg_json_num(buf, "max_volume", 100, 1, 100);
    long seek = plg_json_num(buf, "seek_step", 10, 1, 3600);

    int up = plg_streq(m->command, "VolumeUp");
    if (up || plg_streq(m->command, "VolumeDown")) {
        if (m->is_release) return NULL;
        long st = plg_json_num(buf, m->is_repeat ? "hold_step" : "volume_step", 2, 1, 100);
        return add(&s_vol, &j, C_VOLREL, up ? st : -st);
    }
    int fwd = plg_streq(m->command, "SeekForward");
    if (fwd || plg_streq(m->command, "SeekBack"))
        return m->is_release ? NULL : add(&s_seek, &j, C_SEEKREL, fwd ? seek : -seek);
    fwd = plg_streq(m->command, "FastForward");
    if (fwd || plg_streq(m->command, "Rewind")) {
        j.cmd = fwd ? C_NEXT : C_PREV;
        if (m->is_tap) return push(&j);
        if (m->is_release) return scan_end();
        if (m->is_press || !s_scan.active) { /* a repeat with no press: its press was lost */
            scan_end();
            s_scan.skip = j;
            s_scan.active = 1;
            s_scan.scanned = 0;
        }
        s_scan.last = plg_mono_ms();
        if (!m->is_repeat) return NULL;
        s_scan.scanned = 1;
        return add(&s_seek, &j, C_SEEKREL, fwd ? seek : -seek);
    }
    if (!plg_once(m)) return NULL; /* everything else acts once per button */
    if (plg_prefix(m->command, "Favorite:") || plg_prefix(m->command, "Join:")) {
        j.cmd = plg_prefix(m->command, "Favorite:") ? C_FAV_NAME : C_JOIN;
        snprintf(j.text, sizeof(j.text), "%s", strchr(m->command, ':') + 1);
        return j.text[0] ? push(&j) : "it needs a name after the colon";
    }
    if (plg_streq(m->command, "DefaultVolume")) { /* SetVolume to the device's default_volume setting */
        j.cmd = C_SETVOL; /* 20, the manifest's default: a device added before 0.1.3 has no value */
        j.arg = plg_json_num(buf, "default_volume", 20, 0, 100);
        return push(&j);
    }
    for (int i = 0; s_names[i].name; i++) {
        if (!plg_streq(m->command, s_names[i].name)) continue;
        j.cmd = s_names[i].cmd;
        j.arg = s_names[i].arg == VAL ? m->value : s_names[i].arg;
        if (j.cmd == C_SETVOL) j.arg = j.arg < 0 ? 0 : j.arg > 100 ? 100 : j.arg;
        if (j.cmd == C_SLEEP) j.arg = j.arg < 0 ? 0 : j.arg > 1439 ? 1439 : j.arg; /* Sonos refuses 24:00:00 */
        if (j.cmd == C_FAV && j.arg < 1) return "it needs a number from 1";
        return push(&j);
    }
    return "unknown command";
}

/* One datagram. Every command is answered here, for a sequence step with stopOnError. */
static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) { /* the "Find speakers" button */
        job_t d;
        memset(&d, 0, sizeof(d));
        d.cmd = C_DISCOVER;
        plg_status(ID, 1, "start_pair", "listening", "Looking for Sonos speakers", ""); /* not the last round's */
        push(&d);
        return;
    }
    const char *why = run_command(buf, &m);
    if (why && !m.is_repeat && m.command[0]) printf("[-] " ID ": %s refused: %s\n", m.command, why);
    int a = why || !m.id[0] ? -1 : alias_find(m.host);
    if (a >= 0 && s_alias[a].away) { /* run_command saw that there is room */
        s_held[s_nheld].m = m;
        s_held[s_nheld].port = (int)plg_json_num(buf, "port", 1400, 1, 65535);
        s_held[s_nheld++].at = plg_mono_ms();
    } else {
        plg_reply(s_sock, &m, !why, why);
    }
}

/* Nothing in flight and no key held: the state read that is due first */
static state_t *state_due(void) {
    state_t *d = NULL;
    for (int i = 0; i < s_nst; i++) if (!d || s_st[i].due < d->due) d = &s_st[i];
    return s_phase == PH_IDLE && !s_scan.active ? d : NULL;
}

/* State work that is due: the device list, a report, a read. The time to the next one in ms, -1
 * when there is none. */
static int state_work(int fd) {
    if (!s_state_on) return -1;
    uint64_t now = plg_mono_ms(), at;
    if (s_inv.fd < 0 && now >= s_inv.next) {
        s_nfound_st = 0;
        inv_start(&s_inv);
    }
    at = s_inv.fd >= 0 ? s_inv.deadline : s_inv.next;
    if (s_nst || s_dirty) {
        uint64_t r = s_reported + (s_dirty ? STATE_COALESCE_MS : STATE_HEARTBEAT_MS);
        if (!s_reported || now >= r) {
            state_report(fd);
            r = now + STATE_HEARTBEAT_MS;
        }
        if (r < at) at = r;
    }
    state_t *d = state_due();
    if (d && now >= d->due) {
        s_read = *d;
        s_read_ok = 0;
        s_read_is_queue = 0;
        s_read_station[0] = '\0';
        s_read.volume = s_read.muted = -1;
        s_read.playing = s_read.app = NULL;
        media_clear(&s_read);
        s_read.rep_elapsed = -1;
        s_read.rep_at = 0;
        begin(&d->job);
        d = state_due(); /* begin can end at once */
    }
    if (d && d->due < at) at = d->due;
    return at > now ? (int)(at - now) : 0;
}

/* Nothing in flight: start the next command, else the summed volume steps, else the seek */
static void next(void) {
    if (s_phase != PH_IDLE && is_state() && (s_qlen || s_vol.arg || s_seek.arg)) {
        req_close(); /* a key never waits for a state read: it is only a question, asked again */
        s_phase = PH_IDLE;
    }
    while (s_phase == PH_IDLE && (s_qlen || s_vol.arg || s_seek.arg)) {
        job_t j;
        if (s_qlen) {
            j = s_queue[s_qhead];
            s_qhead = (s_qhead + 1) % QUEUE_LEN;
            s_qlen--;
        } else {
            job_t *acc = s_vol.arg ? &s_vol : &s_seek;
            j = *acc;
            acc->arg = 0;
            if (plg_mono_ms() - j.since > STEP_TTL_MS) {
                printf("[-] " ID ": %s steps dropped: they waited too long\n", acc == &s_vol ? "volume" : "seek");
                continue;
            }
        }
        begin(&j);
    }
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_sock = fd;
    char buf[4096];
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports */
    s_state_on = hub && hub[0];
    while (plg_running) {
        if (s_scan.active && plg_mono_ms() - s_scan.last > SCAN_DEADLINE_MS) scan_end();
        next();
        held_expire();
        struct pollfd p[4] = {{.fd = fd, .events = POLLIN}, {.fd = -1}, {.fd = -1}, {.fd = -1}};
        int timeout = state_work(fd);
        if (s_scan.active && (timeout < 0 || timeout > SCAN_DEADLINE_MS / 4))
            timeout = SCAN_DEADLINE_MS / 4; /* room for the scan deadline */
        uint64_t now = plg_mono_ms();
        if (s_nheld) { /* the first is the oldest */
            int left = s_held[0].at + HELD_MS > now ? (int)(s_held[0].at + HELD_MS - now) : 0;
            if (timeout < 0 || left < timeout) timeout = left;
        }
        if (s_req.fd >= 0) {
            p[1].fd = s_req.fd;
            p[1].events = s_req.out_off < s_req.out_len ? POLLOUT : POLLIN;
            int left = s_req.deadline > now ? (int)(s_req.deadline - now) : 0;
            if (timeout < 0 || left < timeout) timeout = left;
        }
        if (s_phase == PH_SSDP) {
            p[2].fd = s_ssdp;
            p[2].events = POLLIN;
            int left = s_ssdp_deadline > now ? (int)(s_ssdp_deadline - now) : 0;
            if (timeout < 0 || left < timeout) timeout = left;
        }
        if (s_inv.fd >= 0) {
            p[3].fd = s_inv.fd;
            p[3].events = s_inv.sent ? POLLIN : POLLOUT;
        }
        int r = poll(p, 4, timeout);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (p[0].revents & POLLIN) {
            ssize_t n;
            while ((n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0'; /* an empty datagram is ignored */
                handle(buf);
            }
        }
        if (p[3].fd >= 0 && inv_step(&s_inv, p[3].revents, inv_device)) inv_done();
        if (s_phase == PH_SSDP) {
            if (p[2].revents & POLLIN) ssdp_read();
            /* a command needs one speaker; the pairing button lists every one, so it listens on */
            if ((s_nfound && s_job.cmd != C_DISCOVER) || plg_mono_ms() >= s_ssdp_deadline) ssdp_done();
        } else if (s_req.fd >= 0) {
            req_step(p[1].revents);
        }
    }
    req_close();
    if (s_inv.fd >= 0) close(s_inv.fd);
    if (s_ssdp >= 0) close(s_ssdp);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
