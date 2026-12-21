/* Mutation fuzzer for sonos-upnp: speaker answers, the Hub's device list and datagrams, each mutated
 * and run through the parsers and every command's steps. Built with ASan+UBSan by run.sh; a crash
 * leaves its input in the output folder as crash-<seed>. No network: socket, connect and sendto are stubbed. */
#include <sys/socket.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
/* no network: every socket is /dev/null and every connect is "in progress" */
static int fuzz_socket(int d, int t, int p) { (void)d; (void)t; (void)p; return open("/dev/null", O_RDWR); }
static int fuzz_connect(int fd, const struct sockaddr *a, socklen_t l) { (void)fd; (void)a; (void)l; errno = EINPROGRESS; return -1; }
static ssize_t fuzz_sendto(int fd, const void *b, size_t n, int f, const struct sockaddr *a, socklen_t l) { (void)fd; (void)b; (void)f; (void)a; (void)l; return (ssize_t)n; }
#define socket fuzz_socket
#define connect fuzz_connect
#define sendto fuzz_sendto
#define main plugin_main
#include "sonos_upnp.c"
#undef main
#include <sanitizer/asan_interface.h>
#include <dirent.h>

#define MAXIN 70000
static unsigned char in[MAXIN + 1];
static size_t in_n;
static char dump_path[512];
static void dump(void) {
    FILE *f = fopen(dump_path, "wb");
    if (f) { fwrite(in, 1, in_n, f); fclose(f); }
}

static unsigned char *seed[64];
static size_t seed_n[64];
static int nseed;
static uint64_t rs = 88172645463325252ULL;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static const char *toks[] = {"<", ">", "</", "/>", "&amp;", "&lt;", "&#x", "&#", ";", "\r\n", "\r\n\r\n", "0\r\n\r\n",
    "\"config\":", "{", "}", "[", "]", "\"", "\\", ":", ",", "<item", "<item>", "</item>", "<Result>", "</Result>",
    "<ZoneGroupMember ", "<ZoneGroup ", "</ZoneGroup>", "</ZoneGroups>", "</s:Envelope>", "Transfer-Encoding: chunked",
    "ffffffff", "7fffffff", "-1", "99999999999", "\xE2\x80\x99", "'", "\xff", " ", "\t", "\0", "Location=\"http://1.2.3.4:",
    "\"devices\":", "\"stateSource\":\"plugin\"", "\"plugin\":\"sonos-upnp\"", "Favorite:", "Join:", "%s", "%n"};

static void mutate(void) {
    int k = (int)(rnd() % (unsigned)nseed);
    in_n = seed_n[k] > MAXIN ? MAXIN : seed_n[k];
    memcpy(in, seed[k], in_n);
    int muts = 1 + (int)(rnd() % 8);
    for (int m = 0; m < muts; m++) {
        size_t pos = in_n ? rnd() % (in_n + 1) : 0;
        switch (rnd() % 7) {
        case 0: if (in_n) in[rnd() % in_n] = (unsigned char)rnd(); break;
        case 1: if (pos < in_n) { size_t l = 1 + rnd() % 64; if (pos + l > in_n) l = in_n - pos;
                memmove(in + pos, in + pos + l, in_n - pos - l); in_n -= l; } break;
        case 2: { const char *t = toks[rnd() % (sizeof(toks) / sizeof(toks[0]))]; size_t l = strlen(t) ? strlen(t) : 1;
                if (in_n + l <= MAXIN) { memmove(in + pos + l, in + pos, in_n - pos); memcpy(in + pos, t, l); in_n += l; } } break;
        case 3: if (in_n) { size_t a = rnd() % in_n, l = 1 + rnd() % 512; if (a + l > in_n) l = in_n - a;
                if (in_n + l <= MAXIN) { memmove(in + pos + l, in + pos, in_n - pos); memmove(in + pos, in + a, l);
                /* a overlapping is fine: content only */ in_n += l; } } break;
        case 4: in_n = pos; break; /* cut off */
        case 5: if (in_n) { size_t l = 1 + rnd() % 4000; while (l-- && in_n < MAXIN) { unsigned char c = in[rnd() % in_n]; in[in_n++] = c; } } break;
        default: { int o = (int)(rnd() % (unsigned)nseed); size_t l = seed_n[o] > 2000 ? 2000 : seed_n[o];
                if (in_n + l <= MAXIN) { memmove(in + pos + l, in + pos, in_n - pos); memcpy(in + pos, seed[o], l); in_n += l; } }
        }
    }
    in[in_n] = 0;
}

static void inv_cb(const char *dev, const char *cfg) { inv_device(dev, cfg); }

static void run_one(void) {
    const char *b = (const char *)in;
    char out[8192];
    /* text helpers */
    xml_tag(b, "res", out, 1536); xml_tag(b, "dc:title", out, 64); xml_tag(b, "a", out, 2);
    xml_attr(b, "UUID", out, 40); hms(b, "RelTime"); tag_long(b, "NewVolume", -1);
    snprintf(out, sizeof(out), "%s", b); xml_unescape(out);
    source_of(b); { char ip[16]; int port; parse_location(b, ip, sizeof(ip), &port); }
    name_eq(b, b + in_n / 2);
    /* a speaker's answer: as req_step ends it */
    size_t n = in_n < sizeof(s_in) - 1 ? in_n : sizeof(s_in) - 1;
    memcpy(s_in, in, n); s_in[n] = 0; dechunk(s_in);
    char resp[sizeof(s_in)]; memcpy(resp, s_in, sizeof(s_in));
    s_nm = 0; s_topo_at = 0;
    if (parse_topology() == 0) {
        job_t j; memset(&j, 0, sizeof(j));
        snprintf(j.host, sizeof(j.host), "%.40s", s_m[rnd() % (unsigned)s_nm].name); j.port = 1400;
        resolve(&j); by_room(b);
        discover_done(0); /* fills nothing: ok 0 */
    }
    s_topo_at = 0;
    memcpy(s_in, resp, sizeof(s_in)); fav_item(NULL);
    memcpy(s_in, resp, sizeof(s_in)); fav_item("Chill Mix");
    /* each command from its start, every answer this one (requests go nowhere) */
    s_nm = 0; memcpy(s_in, resp, sizeof(s_in)); if (parse_topology() != 0) s_nm = 0;
    s_topo_at = 0;
    for (int k = 0; k <= C_STATE; k++) {
        if (k == C_DISCOVER) continue; /* would reach real addresses */
        memset(&s_job, 0, sizeof(s_job));
        s_job.cmd = k;
        switch (k) {
        case C_VOLREL: s_job.arg = (long)(rnd() % 40) - 20; if (!s_job.arg) s_job.arg = 1; break;
        case C_SEEKREL: s_job.arg = (long)(rnd() % 7200) - 3600; break;
        case C_SETVOL: s_job.arg = (long)(rnd() % 101); break;
        case C_FAV: s_job.arg = 1 + (long)(rnd() % 99); break;
        case C_SLEEP: s_job.arg = (long)(rnd() % 1440); break;
        case C_BASS_REL: case C_TREBLE_REL: case C_SUB_REL: s_job.arg = rnd() & 1 ? 1 : -1; break;
        case C_SETBASS: case C_SETTREBLE: s_job.arg = (long)(rnd() % 21) - 10; break;
        default: break;
        }
        snprintf(s_job.host, sizeof(s_job.host), "Kitchen");
        snprintf(s_job.text, sizeof(s_job.text), rnd() & 1 ? "Chill Mix" : "Kitchen");
        s_job.maxvol = 1 + (int)(rnd() % 100); s_job.group = rnd() & 1; s_job.port = 1400;
        s_job.asked = s_job.arg;
        if (k == C_STATE) { memset(&s_read, 0, sizeof(s_read)); s_read_ok = 0; }
        memset(&s_cur, 0, sizeof(s_cur));
        snprintf(s_cur.pip, 16, "127.0.0.1"); snprintf(s_cur.cip, 16, "127.0.0.1"); s_cur.pport = s_cur.cport = 1400;
        if (rnd() % 4) { snprintf(s_cur.cuuid, 40, "RINCON_LR"); snprintf(s_cur.puuid, 40, "RINCON_KL"); snprintf(s_cur.room, 64, "Kitchen"); }
        s_phase = PH_RUN;
        int code = 0;
        for (int st = 0; st < 12 && s_phase == PH_RUN; st++) {
            req_close();
            s_topo_at = 0; /* no retry: it would read the layout */
            memcpy(s_in, resp, sizeof(s_in));
            step(code, s_in, NULL);
            code = rnd() % 5 ? 200 : (rnd() & 1 ? 500 : -1);
        }
        req_close(); s_phase = PH_IDLE;
    }
    /* the Hub's device list */
    inv_t v; memset(&v, 0, sizeof(v)); v.fd = -1; s_nfound_st = 0;
    for (size_t i = 0; i < in_n && !v.ok; i++) inv_char(&v, b[i], inv_cb);
    if (v.ok) inv_done();
    /* a datagram (not start_pair: it writes /tmp/plugins) */
    if (!strstr(b, "start_pair")) handle(b);
    s_qlen = s_qhead = 0; s_vol.arg = s_seek.arg = 0; s_scan.active = 0;
    /* a state report from what the list gave */
    for (int i = 0; i < s_nst; i++) { s_st[i].known = 1; s_st[i].available = rnd() & 1; s_st[i].volume = (int)(rnd() % 102) - 1;
        s_st[i].playing = rnd() & 1 ? "playing" : NULL; }
    state_report(-1);
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "fuzz <seeddir> <iterations> <rngseed> [dumpdir]\n"); return 2; }
    setenv("HARMONY_HUB_SOCKET", "/nowhere", 1); /* so that replies and reports are built; sendto is stubbed */
    DIR *d = opendir(argv[1]); struct dirent *e;
    while (d && (e = readdir(d)) && nseed < 64) {
        if (e->d_name[0] == '.') continue;
        char p[1024]; snprintf(p, sizeof(p), "%s/%s", argv[1], e->d_name);
        FILE *f = fopen(p, "rb"); if (!f) continue;
        seed[nseed] = malloc(MAXIN); seed_n[nseed] = fread(seed[nseed], 1, MAXIN, f); fclose(f); nseed++;
    }
    long iters = atol(argv[2]); rs ^= (uint64_t)atol(argv[3]) * 0x9E3779B97F4A7C15ULL;
    snprintf(dump_path, sizeof(dump_path), "%s/crash-%s", argc > 4 ? argv[4] : ".", argv[3]);
    __sanitizer_set_death_callback(dump);
    freopen("/dev/null", "w", stdout);
    for (int k = 0; k < nseed; k++) { in_n = seed_n[k]; memcpy(in, seed[k], in_n); in[in_n] = 0; run_one(); }
    for (long i = 0; i < iters; i++) { mutate(); run_one(); }
    fprintf(stderr, "ok %ld\n", iters);
    return 0;
}
