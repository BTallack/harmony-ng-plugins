/* Mutation fuzzer for music-assistant: server messages, raw WebSocket frames, the Hub's device list
 * and datagrams, each mutated and run through the plugin's parsers and command paths. Built with
 * ASan+UBSan by run.sh; a crash leaves its input in the output folder as crash-<seed>.
 * No network: socket, connect and sendto are stubbed, commands go to /dev/null, and the Check
 * connection answer is kept in memory instead of /tmp/plugins. */
#include <sys/socket.h>
#include <sys/types.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <unistd.h>
static int fuzz_socket(int d, int t, int p) { (void)d; (void)t; (void)p; return open("/dev/null", O_RDWR); }
static int fuzz_connect(int fd, const struct sockaddr *a, socklen_t l) { (void)fd; (void)a; (void)l; errno = EINPROGRESS; return -1; }
static ssize_t fuzz_sendto(int fd, const void *b, size_t n, int f, const struct sockaddr *a, socklen_t l) { (void)fd; (void)b; (void)f; (void)a; (void)l; return (ssize_t)n; }
#define socket fuzz_socket
#define connect fuzz_connect
#define sendto fuzz_sendto
#define plg_status plg_status_unused /* the real one writes /tmp/plugins/<id>.status */
#include "plugin.h"
#include "ws.h"
#include "hub_devices.h"
#undef plg_status
static char s_status[1200];
static void plg_status(const char *id, int ok, const char *action, const char *stage, const char *msg, const char *cfg) {
    snprintf(s_status, sizeof(s_status), "%s %d %s %s %s %s", id, ok, action, stage, msg, cfg);
}
#define main plugin_main
#include "music_assistant.c"
#undef main
#undef socket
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
static const char *toks[] = {"{", "}", "[", "]", "\"", "\\", "\\\"", ":", ",", " ", "\t", "\r\n", "\0", "null", "true",
    "false", "-1", "0", "100", "99999999999", "1e400", "\"message_id\":\"1\"", "\"message_id\":\"2\"", "\"message_id\":2",
    "\"error_code\":23", "\"error_code\":999", "\"result\":", "\"event\":\"player_updated\"", "\"event\":\"player_added\"",
    "\"event\":\"player_removed\"", "\"object_id\":\"RINCON_A\"", "\"data\":", "\"player_id\":\"RINCON_A\"",
    "\"volume_level\":", "\"group_volume\":", "\"playback_state\":\"playing\"", "\"available\":", "\"powered\":",
    "\"config\":", "\"devices\":", "\"plugin\":\"music-assistant\"", "\"stateSource\":\"plugin\"", "\"action\":\"press\"",
    "\"action\":\"repeat\"", "\"action\":\"release\"", "\"command\":\"VolumeUp\"", "\"group_volume\":true", "\"value\":",
    "\x81", "\x01", "\x80", "\x89\x00", "\x8a\x00", "\x88\x00", "\x7e", "\x7f", "\xff\xff", "\xe2\x80\x99", "%s", "%n"};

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
                if (in_n + l <= MAXIN) { memmove(in + pos + l, in + pos, in_n - pos); memmove(in + pos, in + a, l); in_n += l; } } break;
        case 4: in_n = pos; break; /* cut off */
        case 5: if (in_n) { size_t l = 1 + rnd() % 4000; while (l-- && in_n < MAXIN) { unsigned char c = in[rnd() % in_n]; in[in_n++] = c; } } break;
        default: { int o = (int)(rnd() % (unsigned)nseed); size_t l = seed_n[o] > 2000 ? 2000 : seed_n[o];
                if (in_n + l <= MAXIN) { memmove(in + pos + l, in + pos, in_n - pos); memcpy(in + pos, seed[o], l); in_n += l; } }
        }
    }
    in[in_n] = 0;
}

/* A signed-in connection to /dev/null with two players, some looked up, some with a message on its way */
static void setup(void) {
    if (s_ws.fd >= 0) ws_close(&s_ws);
    s_ws.fd = open("/dev/null", O_RDWR);
    s_ws.secure = 0;
    s_ws.last_rx_ms = plg_mono_ms();
    memset(&s_srv, 0, sizeof(s_srv));
    snprintf(s_srv.host, sizeof(s_srv.host), "127.0.0.1");
    snprintf(s_srv.token, sizeof(s_srv.token), "tok");
    s_srv.port = 8095;
    memset(s_p, 0, sizeof(s_p));
    s_qlen = 0; s_ndev = 0; s_refused = 0; s_ping_at = 0;
    memset(&s_scan, 0, sizeof(s_scan));
    s_st = rnd() % 4 ? ST_READY : ST_AUTH;
    s_auth_msg = 1; s_msg = 5;
    s_pair_until = rnd() & 1 ? plg_mono_ms() + 12000 : 0; s_pair_check = (int)(rnd() & 1);
    const char *names[2] = {"Living Room", "RINCON_A"};
    for (int k = 0; k < 2; k++) {
        int i = player_get(names[k]);
        player_t *p = &s_p[i];
        p->asked = (int)(rnd() % 4);
        if (p->asked == 3 && rnd() % 4) snprintf(p->pid, sizeof(p->pid), "RINCON_A");
        p->look_msg = 2 + k; p->vol_msg = rnd() & 1 ? 4 : 0; p->seek_msg = rnd() & 1 ? 5 : 0;
        if (rnd() & 1) { p->vol[0] = (int)(rnd() % 101); p->vol[1] = (int)(rnd() % 101); }
    }
    /* a device of this server, so that reports have something to say */
    dev_t_ *d = &s_dev[0];
    memset(d, 0, sizeof(*d));
    snprintf(d->id, sizeof(d->id), "8"); snprintf(d->want, sizeof(d->want), "Living Room");
    d->srv = s_srv; d->report = 1; d->group = (int)(rnd() & 1);
    s_ndev = 1;
}

static void run_one(void) {
    const char *b = (const char *)in;
    char out[256];
    /* the JSON helpers on anything */
    top_str(b, "player_id", out, sizeof(out)); top_str(b, "event", out, 8); top_obj(b, "result"); top_obj(b, "data");
    /* a whole message as ws_recv hands it over */
    setup();
    size_t n = in_n < sizeof(s_in) - 1 ? in_n : sizeof(s_in) - 1;
    memcpy(s_in, in, n); s_in[n] = 0;
    on_message(s_in);
    flush_out();
    /* the same bytes as frames off the connection */
    setup();
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
        int big = 1 << 18;
        setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
        setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
        fcntl(sv[1], F_SETFL, O_NONBLOCK);
        if (write(sv[1], in, in_n) < 0) {} /* what does not fit is cut off: also a case */
        shutdown(sv[1], SHUT_WR);
        ws_t w = {.fd = sv[0]};
        for (int k = 0; k < 64; k++) {
            int r = ws_recv(&w, s_in, sizeof(s_in));
            if (r < 0) break;
            if (r > 0 && r < (int)sizeof(s_in) - 1) on_message(s_in);
        }
        ws_close(&w);
        close(sv[1]);
    }
    /* a datagram from the Hub, then whatever it queued */
    setup();
    handle(b);
    flush_out();
    if (s_scan.active) scan_end();
    flush_out();
    /* the Hub's device list */
    setup();
    inv_t v; memset(&v, 0, sizeof(v)); v.fd = -1; s_nfound = 0;
    for (size_t i = 0; i < in_n && !v.ok; i++) inv_char(&v, b[i], inv_device);
    if (v.ok) inv_done();
    /* a state report from what that left */
    for (int i = 0; i < MAX_PLAYERS; i++) { s_p[i].available = (int)(rnd() & 1); s_p[i].vol[0] = (int)(rnd() % 102) - 1;
        s_p[i].muted[1] = (int)(rnd() % 3) - 1; }
    state_report(-1);
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "fuzz <seeddir> <iterations> <rngseed> [dumpdir]\n"); return 2; }
    setenv("HARMONY_HUB_SOCKET", "/nowhere", 1); /* so that replies and reports are built; sendto is stubbed */
    signal(SIGPIPE, SIG_IGN);
    DIR *d = opendir(argv[1]); struct dirent *e;
    while (d && (e = readdir(d)) && nseed < 64) {
        if (e->d_name[0] == '.') continue;
        char p[1024]; snprintf(p, sizeof(p), "%s/%s", argv[1], e->d_name);
        FILE *f = fopen(p, "rb"); if (!f) continue;
        seed[nseed] = malloc(MAXIN); seed_n[nseed] = fread(seed[nseed], 1, MAXIN, f); fclose(f); nseed++;
    }
    if (d) closedir(d);
    if (!nseed) { fprintf(stderr, "no seeds in %s\n", argv[1]); return 2; }
    long iters = atol(argv[2]); rs ^= (uint64_t)atol(argv[3]) * 0x9E3779B97F4A7C15ULL;
    snprintf(dump_path, sizeof(dump_path), "%s/crash-%s", argc > 4 ? argv[4] : ".", argv[3]);
    __sanitizer_set_death_callback(dump);
    if (!freopen("/dev/null", "w", stdout)) return 2;
    for (int k = 0; k < nseed; k++) { in_n = seed_n[k]; memcpy(in, seed[k], in_n); in[in_n] = 0; run_one(); }
    for (long i = 0; i < iters; i++) { mutate(); run_one(); }
    fprintf(stderr, "ok %ld\n", iters);
    return 0;
}
