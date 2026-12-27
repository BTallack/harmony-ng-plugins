/* Host self-check for xbox: packets and keys against fixed vectors, malformed packets, app names,
 * and the console status.
 *
 * The key pairs are those of RFC 5903 section 8.1 (P-256): PUB is ours, Q the console's. The other
 * vectors were made with another implementation (Python cryptography) from the public protocol
 * description, not recorded from a console. */
#include <assert.h>
#include <sys/ioctl.h>
static int fake_ioctl(int fd, unsigned long req, void *arg);
#define main xbox_main
#define ioctl fake_ioctl
#include "xbox.c"
#undef ioctl
#undef main

static const char PUB[] =
    "04dad0b65394221cf9b051e1feca5787d098dfe637fc90b9ef945d0c37725811805271a0461cdb8252d61f1c456fa3e59ab1"
    "f45b33accf5f58389e0577b8990bb3";
static const char Q[] =
    "04d12dfb5289c8d4f81208b70270398c342296970a0bccb74c736fc7554494bf6356fbf3ca366cc23e8157854c13c58d6aac"
    "23f046ada30f8353e74f33039872ab";
static const char KEYS[] =
    "c070e8b6383ffb1848067beec4a69151f1fd2c26b6ba53247987dad3d27ef6dcd37915bc97f49ee077357de4d10ce620cbc8"
    "e1f3329ba6f94985ee8eed2e7b15";
static const char DISC[] =
    "dd01013a0002000000060001000458424f58000006757569642d310000000000011e3082011a3081c0a00302010202010130"
    "0a06082a8648ce3d04030230123110300e06035504030c0754657374204341301e170d3230303130313030303030305a170d"
    "3430303130313030303030305a301b3119301706035504030c10464430303030303030303030303030313059301306072a86"
    "48ce3d020106082a8648ce3d03010703420004d12dfb5289c8d4f81208b70270398c342296970a0bccb74c736fc7554494bf"
    "6356fbf3ca366cc23e8157854c13c58d6aac23f046ada30f8353e74f33039872ab300a06082a8648ce3d0403020349003046"
    "022100ef06e856d4e49b64ef62f6c6cf1b712a5196079ab39b50e22ab6411729ce093f022100c9a26b5e8b97f29c0cb3ab28"
    "3ddfff351119424717aaaf6c92660b9797c503ce";
static const char CONNECT[] =
    "cc00006200120002000102030405060708090a0b0c0d0e0f0000dad0b65394221cf9b051e1feca5787d098dfe637fc90b9ef"
    "945d0c37725811805271a0461cdb8252d61f1c456fa3e59ab1f45b33accf5f58389e0577b8990bb310111213141516171819"
    "1a1b1c1d1e1f7babeb1269f22f85e792c4fee0fdd33bd18ab87623fadc0d0023b7a1cf4c44f86886f54062c622418cc69950"
    "1253c0307137777d6a1b9c3c491b7aeb8f30a045";
static const char CONNECTED[] =
    "cc01001000080002101112131415161718191a1b1c1d1e1f6147dd578e5ccfe47f82f2c2b549774d1e9caa818de3c6546d2c"
    "e8aa257e93b600656dc120d2ec481289add2c3e34dea";
static const char PAD[] =
    "d00d002200000007000000000000001f8f0a00000000000000998153a823d6a220aa8797c652fd0aabbf0ce20df8b714acc2"
    "2339f97806d092e928f2fed5144c10e3f591d1c70995281b435cf1dc8680dab0f369ef699eb22b7908347cb4ecce89759a59"
    "cf5d68ec3642";
static const char ALIGNED[] =
    "d00d001000000008000000000000001f800110000000000000009a0c871ee79c059b8ce5ae0971e8756eb3651b174aeab772"
    "a520a8a0ba828910527fba7e5a89bdabb323ff6ca045be99";
static const char STATUS[] =
    "d00d00ae000000090000001f00000000a01e00000000000000001bf47f0d445560bf7bd37ada06132c7d97bc25eb6c263a8e"
    "395440441867ec7f1db6d38aeb9c8fccaf495f732e5f0b7dcb8612239df733cfb50b699e27a04a5c968e29e47edffcb943f8"
    "672fdb6aed5f00fbced5118eaa1cebaefd927ba0bea1244ac1721ba818b7f72de8ae1ba1971beb629310e6f093cbb1c13efc"
    "8fac6263994d51b7d8725daf1ed34b9b5284080a0d402e7e936e67d8cc7f07ab6dce676bb4a2ce63b781acbd892a509cbd82"
    "4c13bfac21e7afd5d7c7be5bad3dd84cf3c98c17e78a396ee28af4d1eeec3e88a014";

static const char SK[] = "c88f01f510d9ac3f70a292daa2316de544e9aab8afe84049c62a9c57862d1433";

static size_t unhex(const char *h, uint8_t *out) {
    size_t n = strlen(h) / 2;
    for (size_t i = 0; i < n; i++) out[i] = (uint8_t)(plg_hex_nibble(h[2 * i]) << 4 | plg_hex_nibble(h[2 * i + 1]));
    return n;
}

static int is(const uint8_t *got, size_t len, const char *hex) {
    uint8_t want[PKT];
    return unhex(hex, want) == len && memcmp(got, want, len) == 0;
}

/* A copy with nothing behind it: a read past the end is then seen by the address sanitizer */
static uint8_t *exact(const uint8_t *p, size_t len) {
    uint8_t *c = malloc(len ? len : 1);
    assert(c);
    memcpy(c, p, len);
    return c;
}

static sess_t session(void) {
    sess_t s;
    uint8_t sk[32], q[65];
    memset(&s, 0, sizeof(s));
    unhex(SK, sk);
    unhex(Q, q);
    assert(sg_keys(&s, sk, q) == 0);
    for (int i = 0; i < 16; i++) s.uuid[i] = (uint8_t)i;
    s.pid = 31;
    return s;
}

static void test_keys(void) {
    sess_t s = session();
    uint8_t k[64], sk[32], q[65];
    assert(is(s.pub, 64, PUB + 2));
    memcpy(k, s.ek, 16);
    memcpy(k + 16, s.ik, 16);
    memcpy(k + 32, s.hk, 32);
    assert(is(k, 64, KEYS));
    unhex(SK, sk);
    unhex(Q, q);
    q[64] ^= 1; /* no point of the curve */
    assert(sg_keys(&s, sk, q) != 0);
}

static void test_discovery(void) {
    uint8_t pkt[PKT], q[65], bad[PKT];
    found_t f;
    size_t len = unhex(DISC, pkt);
    assert(sg_discovery(pkt, len, &f) == 0);
    assert(f.flags == 6 && strcmp(f.name, "XBOX") == 0 && f.cert_len == 286);
    assert(cert_key(f.cert, f.cert_len, q) == 0 && is(q, 65, Q));
    /* cut anywhere: never read past the end, and no answer when its own length does not fit */
    for (size_t n = 0; n < len; n++) {
        uint8_t *c = exact(pkt, n);
        assert(sg_discovery(c, n, &f) != 0);
        free(c);
    }
    /* cut with the length to match: the certificate is gone, the console is still there */
    for (size_t n = 0; n < len - 6; n++) {
        uint8_t *c = exact(pkt, n + 6);
        wr_int(c + 2, n, 2);
        int r = sg_discovery(c, n + 6, &f);
        assert(n < 13 ? r != 0 : r == 0 && f.cert_len == 0);
        free(c);
    }
    memcpy(bad, pkt, len);
    bad[1] = 0x00;
    assert(sg_discovery(bad, len, &f) != 0);
    assert(cert_key(pkt + len - 286, 200, q) != 0);
    assert(cert_key(pkt, 0, q) != 0);
    assert(cert_key(pkt, 100, q) != 0);
}

static void test_connect(void) {
    sess_t s = session();
    uint8_t iv[16], pkt[PKT];
    for (int i = 0; i < 16; i++) iv[i] = (uint8_t)(16 + i);
    assert(is(pkt, sg_connect(&s, 1, iv, pkt), CONNECT));
    s.pid = 0;
    size_t len = unhex(CONNECTED, pkt);
    assert(sg_connected(&s, pkt, len) == 0 && s.pid == 31);
    for (size_t n = 0; n < len; n++) {
        unhex(CONNECTED, pkt);
        uint8_t *c = exact(pkt, n);
        assert(sg_connected(&s, c, n) == -1);
        free(c);
    }
    for (size_t i = 0; i < len; i++) { /* any changed byte */
        unhex(CONNECTED, pkt);
        pkt[i] ^= 0x40;
        assert(sg_connected(&s, pkt, len) == -1);
    }
}

static void test_messages(void) {
    sess_t s = session();
    uint8_t p[34] = {0}, pkt[PKT], ack[16];
    msg_t m;
    wr_int(wr_int(p, 1700000000000ULL, 8), 0x10, 2);
    assert(is(pkt, sg_build(&s, 7, 0xF0A, 0, 0x99, p, sizeof(p), pkt), PAD));
    wr_int(wr_int(wr_int(wr_int(ack, 5, 4), 1, 4), 5, 4), 0, 4); /* whole blocks: no padding */
    assert(is(pkt, sg_build(&s, 8, M_ACK, 0, CHAN_ACK, ack, sizeof(ack), pkt), ALIGNED));

    uint32_t title;
    char app[33];
    size_t len = unhex(STATUS, pkt);
    int n = sg_open(&s, pkt, len, &m);
    assert(n == 174 && m.type == M_STATUS && (m.flags & F_ACK) && m.seq == 9 && m.chan == 0);
    assert(parse_status(pkt + HDR, (size_t)n, &title, app, sizeof(app)) == 0);
    assert(title == 0x2cb9057f && strcmp(app, "Home") == 0);
    for (size_t k = 0; k < (size_t)n; k++) {
        uint8_t *c = exact(pkt + HDR, k);
        assert(parse_status(c, k, &title, app, sizeof(app)) != 0);
        free(c);
    }
    for (size_t k = 0; k < len; k++) {
        unhex(STATUS, pkt);
        uint8_t *c = exact(pkt, k);
        assert(sg_open(&s, c, k, &m) == -1);
        free(c);
        pkt[k] ^= 1;
        assert(sg_open(&s, pkt, len, &m) == -1);
    }
    s.pid = 30; /* for another client */
    len = unhex(STATUS, pkt);
    assert(sg_open(&s, pkt, len, &m) == -1);
}

static void check_app(const char *aum, const char *want) {
    char app[33];
    app_name(aum, app, sizeof(app));
    if (strcmp(app, want) != 0) printf("%s: %s, not %s\n", aum, app, want);
    assert(strcmp(app, want) == 0);
}

static void test_text(void) {
    char out[33];
    check_app("Xbox.Dashboard_8wekyb3d8bbwe!Xbox.Dashboard.Application", "Home");
    check_app("4DF9E0F8.Netflix_mcm4njqhnhss8!App", "Netflix");
    check_app("Publisher.Game_abc!App", "Publisher.Game");
    check_app("4DF9E0F8._x", "4DF9E0F8.");
    check_app("", "");
    check_app("ABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKLMNOPQRSTUVWXYZ!x", "ABCDEFGHIJKLMNOPQRSTUVWXYZABCDEF");
    check_app("ABCDEFGHIJKLMNOPQRSTUVWXYZABCDE\xc3\xa9_x!App", "ABCDEFGHIJKLMNOPQRSTUVWXYZABCDE"); /* 32 bytes end inside it */
    /* control characters, C1 controls, broken and overlong UTF-8, a surrogate: left out */
    static const uint8_t bad[] = "a\x01" "b\x7f\xc2\x85" "c\xff\xc3" "d\xc0\xaf" "e\xed\xa0\x80" "f\xc3\xa8";
    clean_text(bad, sizeof(bad) - 1, out, sizeof(out));
    assert(strcmp(out, "abcdef\xc3\xa8") == 0);
    clean_text((const uint8_t *)"abc\xc3\xa8", 5, out, 5); /* the character does not fit whole */
    assert(strcmp(out, "abc") == 0);
    clean_text((const uint8_t *)"a\xe2\x82", 3, out, sizeof(out));
    assert(strcmp(out, "a") == 0);
}

/* Random payloads and random changes of good ones, as an authenticated console could send them */
static void test_random(void) {
    static con_t c;
    static const int types[] = {M_ACK, M_STATUS, M_CHAN_STARTED, M_MEDIA_RESULT};
    uint8_t p[PKT], pkt[PKT];
    msg_t m;
    sess_t s = session();
    srand(1);
    c.fd = -1;
    snprintf(c.host, sizeof(c.host), "test");
    for (int i = 0; i < 60000; i++) {
        int type = types[rand() % 4];
        size_t len = (size_t)rand() % 300;
        for (size_t k = 0; k < len; k++) p[k] = (uint8_t)rand();
        if (i % 2 == 0) {
            len = unhex(STATUS, pkt);
            len = (size_t)sg_open(&s, pkt, len, &m);
            memcpy(p, pkt + HDR, len);
            type = M_STATUS;
        }
        for (int k = rand() % 4; len && k > 0; k--) p[(size_t)rand() % len] = (uint8_t)rand();
        c.st = S_UP;
        c.s.status = 0;
        uint8_t *e = exact(p, len);
        on_payload(&c, type, 1, e, len);
        assert(strlen(c.app) <= 32);
        free(e);
        len = unhex(DISC, p);
        for (int k = 0; k < 3; k++) p[(size_t)rand() % len] = (uint8_t)rand();
        e = exact(p, len);
        found_t f;
        uint8_t q[65];
        if (sg_discovery(e, len, &f) == 0 && f.cert_len) cert_key(f.cert, f.cert_len, q);
        free(e);
    }
}

/* One interface with an address and flags, as SIOCGIFCONF and SIOCGIFFLAGS give them */
static const char *s_if_ip;
static int s_if_flags;
static int fake_ioctl(int fd, unsigned long req, void *arg) {
    struct sockaddr_in a = {.sin_family = AF_INET};
    (void)fd;
    if (req == SIOCGIFCONF) {
        struct ifconf *ic = arg;
        assert(ic->ifc_len >= (int)sizeof(struct ifreq));
        ic->ifc_len = sizeof(struct ifreq);
        a.sin_addr.s_addr = inet_addr(s_if_ip);
        memset(ic->ifc_req, 0, sizeof(struct ifreq));
        memcpy(&ic->ifc_req->ifr_addr, &a, sizeof(a));
        return 0;
    }
    assert(req == SIOCGIFFLAGS);
    ((struct ifreq *)arg)->ifr_flags = (short)s_if_flags;
    return 0;
}

static void test_net(void) {
    int fd = open_socket("127.0.0.1");
    assert(fd >= 0);
    s_if_ip = "127.0.0.1";
    s_if_flags = IFF_UP | IFF_RUNNING;
    assert(net_up(fd) == 1);
    s_if_flags = IFF_UP; /* no link */
    assert(net_up(fd) == 0);
    s_if_flags = IFF_RUNNING;
    assert(net_up(fd) == 0);
    s_if_ip = "127.0.0.9"; /* the socket's address is on no interface any more */
    s_if_flags = IFF_UP | IFF_RUNNING;
    assert(net_up(fd) == 0);
    close(fd);
    assert(open_socket("not an address") < 0);
    assert(cmd_find("playpause")->code == 8 && cmd_find("Rewind")->code == 0x200 && !cmd_find("Volume"));
}

/* The kernel writes the addresses as they are in memory */
static void routes(const char *path, const char *gw, const char *dst) {
    FILE *f = fopen(path, "w");
    assert(f);
    fprintf(f, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
    fprintf(f, "wlan0\t%08X\t00000000\t0001\t0\t0\t0\t%08X\t0\t0\t0\n", (unsigned)inet_addr("192.168.1.0"),
            (unsigned)inet_addr("255.255.255.0"));
    if (gw) fprintf(f, "wlan0\t%08X\t%08X\t0003\t0\t0\t0\t00000000\t0\t0\t0\n", (unsigned)inet_addr(dst), (unsigned)inet_addr(gw));
    fclose(f);
}

static void test_gateway(void) {
    char path[] = "xbox_routes_XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    routes(path, "192.168.1.254", "0.0.0.0");
    assert(gateway(path).s_addr == inet_addr("192.168.1.254"));
    routes(path, "192.168.1.253", "10.0.0.0"); /* a route to one network */
    assert(gateway(path).s_addr == 0);
    routes(path, NULL, NULL);
    assert(gateway(path).s_addr == 0);
    unlink(path);
    assert(gateway(path).s_addr == 0);
    /* a real echo request: the kernel answers only one with a right checksum */
    struct in_addr lo = {htonl(INADDR_LOOPBACK)};
    s_gw.fd = gw_open(lo);
    s_gw.ip = lo;
    if (s_gw.fd < 0) {
        printf("[*] no ICMP socket for this user: echo request not tried\n");
        return;
    }
    for (int i = 0; i < 3; i++) {
        uint8_t p[256];
        s_gw.seq = (uint16_t)(i == 0 ? 0 : i == 1 ? 0xAFB0 : 0xFFFE); /* the sum's carry too */
        gw_ping();
        int got = 0;
        for (int k = 0; k < 4 && !got; k++) {
            struct pollfd pfd = {.fd = s_gw.fd, .events = POLLIN};
            assert(poll(&pfd, 1, 1000) == 1);
            ssize_t n = recv(s_gw.fd, p, sizeof(p), MSG_DONTWAIT);
            size_t at = n > 20 && p[0] == 0x45 ? 20 : 0; /* a raw socket gives the IP header too */
            got = n >= 8 && p[at] == 0; /* echo reply; a raw one on loopback sees the request as well */
        }
        assert(got);
    }
    close(s_gw.fd);
    s_gw.fd = -1;
}

int main(void) {
    test_keys();
    test_discovery();
    test_connect();
    test_messages();
    test_text();
    int out = dup(1); /* the refusals of random messages are of no interest */
    fflush(stdout);
    assert(freopen("/dev/null", "w", stdout));
    test_random();
    fflush(stdout);
    dup2(out, 1);
    test_net();
    test_gateway();
    printf("[+] xbox self-check passed\n");
    return 0;
}
