/* Xbox consoles over the local network (SmartGlass, UDP port 5050), without a Microsoft account:
 * - on or off: a discovery request every second, a console that is on answers it;
 * - the running app and media keys: an encrypted session (P-256, AES-128-CBC, HMAC-SHA-256), opened
 *   when the console is on.
 * A sleeping console answers nothing and takes no command, power on included: power stays on
 * infrared (a Combined device). So do the controller buttons: a Series X acknowledges them and mostly
 * does nothing. Nor does it tell what plays.
 *
 * Based on the protocol documentation of OpenXbox, https://openxbox.org/smartglass-documentation/.
 * Nothing received is used before its length is checked, nor from a session before its HMAC is. */
#include "../common/plugin.h"
#include "../common/hub_devices.h"
#include <net/if.h>
#include <net/route.h>
#include <sys/ioctl.h>
#include <bearssl.h>

#define ID "xbox"
#ifndef XBOX_PORT
#define XBOX_PORT 5050
#endif
#ifndef FIND_ADDRS /* where "Find my Xbox" asks */
#define FIND_ADDRS "255.255.255.255", "239.255.255.250"
#endif
#define ASK_MS 1000         /* a discovery request this often, */
#define ASK_AGAIN_MS 200    /* and again after this without an answer: */
#define ASK_MISSES 4        /* this many in a row without one, and the console is off, */
#define NET_MISSES 8        /* unless the gateway is silent too: after this many it is unknown */
#define GW_LEARN_MS 10000   /* a gateway that never answered is asked this often */
#define LOOKUP_MS 500       /* a host name; the plugin does nothing else meanwhile */
#ifndef LOOKUP_AGAIN_MS
#define LOOKUP_AGAIN_MS 60000 /* the name of a silent console is looked up again this often */
#endif
#define REPORT_GAP_MS 1100  /* the Hub refuses a second report within 1 s */
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 5000   /* a step that checks the power waits for a report made after its command */
#endif
#ifndef STEP_MS
#define STEP_MS 700         /* an answer of the console while the session opens, asked STEP_TRIES times */
#endif
#define STEP_TRIES 3
#define PENDING_MS 5000     /* the console said "pending" */
#ifndef BEAT_MS
#define BEAT_MS 3000        /* a sign of life in the session this often, */
#define LOST_MS 10000       /* and none from the console for this long: the session is gone */
#endif
#ifndef RETRY_MS
#define RETRY_MS 5000       /* a session that failed: again after this, doubled up to RETRY_MAX_MS */
#endif
#define RETRY_MAX_MS 300000
#define RETRY_SOON_MS 800   /* a session that the console closed: again after this, if it is still on */
#ifndef STABLE_MS
#define STABLE_MS 60000     /* one that ended before this counts as failed */
#endif
#define KEY_TTL_MS 1800     /* a key that waited this long is dropped (a sequence waits 2 s for the answer) */
#ifndef IDLE_MS
#define IDLE_MS 60000       /* a console no reported device has is let go this long after its last key */
#endif
#ifndef FIND_MS
#define FIND_MS 2500
#endif
#define MAX_CONS 4
#define MAX_DEVS 8
#define MEDIAQ 4
#define PKT 2048            /* the console splits what is longer than about 1 KB */

/* ---- Reading and writing packets (big-endian) ---- */

typedef struct {
    const uint8_t *p, *end;
    int bad; /* a read past the end; what was read is then 0 or empty */
} rd_t;

static const uint8_t *rd_skip(rd_t *r, size_t n) {
    if (r->bad || (size_t)(r->end - r->p) < n) {
        r->bad = 1;
        return NULL;
    }
    r->p += n;
    return r->p - n;
}

static uint64_t rd_int(rd_t *r, int n) {
    const uint8_t *p = rd_skip(r, (size_t)n);
    uint64_t v = 0;
    for (int i = 0; p && i < n; i++) v = v << 8 | p[i];
    return v;
}

/* Text for the Hub and the log: valid UTF-8 without control characters (the Hub refuses the state
 * of a device with any other), cut between characters to at most out_sz - 1 bytes */
static void clean_text(const uint8_t *s, size_t n, char *out, size_t out_sz) {
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        uint8_t c = s[i];
        size_t k = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        int ok = k && i + k <= n && c >= 0x20 && c != 0x7F;
        for (size_t j = 1; ok && j < k; j++) ok = (s[i + j] & 0xC0) == 0x80;
        if (ok && ((c == 0xC2 && s[i + 1] < 0xA0) || (c == 0xE0 && s[i + 1] < 0xA0) || (c == 0xED && s[i + 1] > 0x9F) ||
                   (c == 0xF0 && s[i + 1] < 0x90) || (c == 0xF4 && s[i + 1] > 0x8F))) ok = 0;
        if (!ok) {
            i++;
            continue;
        }
        if (o + k >= out_sz) break;
        memcpy(out + o, s + i, k);
        o += k;
        i += k;
    }
    out[o] = '\0';
}

/* A string of the protocol: length, bytes, a zero byte */
static void rd_str(rd_t *r, char *out, size_t out_sz) {
    size_t n = (size_t)rd_int(r, 2);
    const uint8_t *p = rd_skip(r, n + 1);
    out[0] = '\0';
    if (p) clean_text(p, n, out, out_sz);
}

static uint8_t *wr_int(uint8_t *p, uint64_t v, int n) {
    for (int i = n - 1; i >= 0; i--, v >>= 8) p[i] = (uint8_t)v;
    return p + n;
}

static uint8_t *wr_str(uint8_t *p, const char *s) {
    size_t n = strlen(s);
    p = wr_int(p, n, 2);
    memcpy(p, s, n + 1);
    return p + n + 1;
}

/* ---- Discovery ---- */

/* Request 0xDD00: flags 0, client type 4 (a Windows app), protocol versions 0 to 2 */
static const uint8_t ASK[16] = {0xDD, 0x00, 0x00, 0x0A, 0, 0, 0, 0, 0, 0, 0x00, 0x04, 0x00, 0x00, 0x00, 0x02};

typedef struct {
    uint32_t flags; /* 4: connections without an account are allowed */
    char name[64], id[64];
    const uint8_t *cert;
    size_t cert_len; /* 0: none, or cut off */
} found_t;

/* An answer to a discovery request (0xDD01): 0 when it is one */
static int sg_discovery(const uint8_t *pkt, size_t len, found_t *f) {
    rd_t r = {pkt, pkt + len, 0};
    memset(f, 0, sizeof(*f));
    if (rd_int(&r, 2) != 0xDD01) return -1;
    size_t n = (size_t)rd_int(&r, 2);
    rd_int(&r, 2);
    if (r.bad || (size_t)(r.end - r.p) < n) return -1;
    r.end = r.p + n;
    f->flags = (uint32_t)rd_int(&r, 4);
    rd_int(&r, 2);
    rd_str(&r, f->name, sizeof(f->name));
    if (r.bad) return -1;
    rd_str(&r, f->id, sizeof(f->id));
    rd_int(&r, 4);
    n = (size_t)rd_int(&r, 2);
    f->cert = rd_skip(&r, n);
    f->cert_len = f->cert ? n : 0;
    return 0;
}

/* The console's P-256 key (65 bytes, uncompressed) from its certificate: 0 when it has one. The
 * certificate is not checked further: the console makes it itself, on the local network. */
static int cert_key(const uint8_t *cert, size_t len, uint8_t q[65]) {
    static br_x509_decoder_context dc;
    br_x509_decoder_init(&dc, NULL, NULL);
    br_x509_decoder_push(&dc, cert, len);
    const br_x509_pkey *pk = br_x509_decoder_get_pkey(&dc);
    if (!pk || pk->key_type != BR_KEYTYPE_EC || pk->key.ec.curve != BR_EC_secp256r1 || pk->key.ec.qlen != 65) return -1;
    memcpy(q, pk->key.ec.q, 65);
    return 0;
}

/* ---- Session: keys and packets ---- */

typedef struct {
    uint8_t uuid[16], pub[64]; /* ours: a new one for each session */
    uint8_t ek[16], ik[16], hk[32];
    uint32_t pid, seq;         /* our number from the console, the last message we numbered */
    uint32_t top, status;      /* the console's: the highest, and that of the status in use */
} sess_t;

enum { M_ACK = 0x01, M_JOIN = 0x03, M_STATUS = 0x1E, M_CHAN_START = 0x26, M_CHAN_STARTED = 0x27, M_DISCONNECT = 0x2A,
       M_MEDIA_CMD = 0xF01, M_MEDIA_RESULT = 0xF02 };
#define F_VERSION 0x8000
#define F_ACK 0x2000
#define F_FRAGMENT 0x1000
#define CHAN_ACK 0x1000000000000000ULL
#define HDR 26
#define MAC 32

typedef struct {
    int type, flags;
    uint32_t seq;
    uint64_t chan;
} msg_t;

static size_t padded(size_t n) {
    return (n + 15) & ~(size_t)15;
}

static void aes_cbc(const uint8_t key[16], const uint8_t iv[16], uint8_t *data, size_t len, int enc) {
    uint8_t v[16];
    memcpy(v, iv, 16);
    if (enc) {
        br_aes_ct_cbcenc_keys k;
        br_aes_ct_cbcenc_init(&k, key, 16);
        br_aes_ct_cbcenc_run(&k, v, data, len);
    } else {
        br_aes_ct_cbcdec_keys k;
        br_aes_ct_cbcdec_init(&k, key, 16);
        br_aes_ct_cbcdec_run(&k, v, data, len);
    }
}

static void mac(const sess_t *s, const uint8_t *pkt, size_t len, uint8_t out[MAC]) {
    br_hmac_key_context k;
    br_hmac_context h;
    br_hmac_key_init(&k, &br_sha256_vtable, s->hk, sizeof(s->hk));
    br_hmac_init(&h, &k, 0);
    br_hmac_update(&h, pkt, len);
    br_hmac_out(&h, out);
}

/* The last 32 bytes are the HMAC of the rest */
static int mac_ok(const sess_t *s, const uint8_t *pkt, size_t len) {
    uint8_t m[MAC], d = 0;
    mac(s, pkt, len - MAC, m);
    for (int i = 0; i < MAC; i++) d |= m[i] ^ pkt[len - MAC + (size_t)i];
    return d == 0;
}

/* Session keys from our private key and the console's public one: 0 when that is a point of the
 * curve */
static int sg_keys(sess_t *s, const uint8_t sk[32], const uint8_t q[65]) {
    static const uint8_t pre[8] = {0xD6, 0x37, 0xF1, 0xAA, 0xE2, 0xF0, 0x41, 0x8C};
    static const uint8_t post[8] = {0xA8, 0xF8, 0x1A, 0x57, 0x4E, 0x22, 0x8A, 0xB7};
    const br_ec_impl *ec = br_ec_get_default();
    uint8_t mine[BR_EC_KBUF_PUB_MAX_SIZE], z[65], h[64], x[32];
    br_ec_private_key k = {BR_EC_secp256r1, x, 32};
    memcpy(x, sk, 32);
    memcpy(z, q, 65);
    if (br_ec_compute_pub(ec, NULL, mine, &k) != 65 || !ec->mul(z, 65, sk, 32, BR_EC_secp256r1)) return -1;
    memcpy(s->pub, mine + 1, 64);
    br_sha512_context sc;
    br_sha512_init(&sc);
    br_sha512_update(&sc, pre, 8);
    br_sha512_update(&sc, z + 1, 32);
    br_sha512_update(&sc, post, 8);
    br_sha512_out(&sc, h);
    memcpy(s->ek, h, 16);
    memcpy(s->ik, h + 16, 16);
    memcpy(s->hk, h + 32, 32);
    return 0;
}

/* data padded to whole blocks: the count of added bytes in each, none when it fits already */
static size_t pad(uint8_t *data, size_t len) {
    size_t n = padded(len);
    memset(data + len, (int)(n - len), n - len);
    return n;
}

/* Connect request number n, without an account (empty user hash and token). Its length. */
static size_t sg_connect(const sess_t *s, uint32_t n, const uint8_t iv[16], uint8_t *out) {
    uint8_t *p = wr_int(out, 0xCC00, 2), *plen = p + 2, *prot;
    p = wr_int(p, 16 + 2 + 64 + 16, 2);
    p = wr_int(p + 2, 2, 2);
    memcpy(p, s->uuid, 16);
    p = wr_int(p + 16, 0, 2); /* key type: P-256 */
    memcpy(p, s->pub, 64);
    memcpy(p + 64, iv, 16);
    prot = p = p + 80;
    p = wr_str(wr_str(p, ""), "");
    p = wr_int(wr_int(wr_int(p, n, 4), n, 4), n + 1, 4);
    wr_int(plen, (uint64_t)(p - prot), 2);
    size_t len = pad(prot, (size_t)(p - prot));
    aes_cbc(s->ek, iv, prot, len, 1);
    len += (size_t)(prot - out);
    mac(s, out, len, out + len);
    return len + MAC;
}

/* The answer to it (decrypted in place): the console's result, 0 for connected; -1 when the packet
 * is not one of this session */
static int sg_connected(sess_t *s, uint8_t *pkt, size_t len) {
    rd_t r = {pkt, pkt + len, 0};
    int type = (int)rd_int(&r, 2);
    size_t ul = (size_t)rd_int(&r, 2), pl = (size_t)rd_int(&r, 2);
    if (type != 0xCC01 || ul != 16 || pl < 8 || len != 8 + ul + padded(pl) + MAC || !mac_ok(s, pkt, len)) return -1;
    aes_cbc(s->ek, pkt + 8, pkt + 24, padded(pl), 0);
    r.p = pkt + 24;
    int result = (int)rd_int(&r, 2);
    rd_int(&r, 2); /* pairing state */
    if (result == 0) s->pid = (uint32_t)rd_int(&r, 4);
    return result;
}

/* The IV of a message: the first 16 bytes of its header, encrypted */
static void msg_iv(const sess_t *s, const uint8_t *hdr, uint8_t iv[16]) {
    static const uint8_t zero[16];
    memcpy(iv, hdr, 16);
    aes_cbc(s->ik, zero, iv, 16, 1);
}

/* Message seq with len bytes of payload (at most PKT - 80). Its length. */
static size_t sg_build(const sess_t *s, uint32_t seq, int type, int flags, uint64_t chan, const uint8_t *payload,
                       size_t len, uint8_t *out) {
    uint8_t iv[16], *p = wr_int(out, 0xD00D, 2);
    p = wr_int(p, len, 2);
    p = wr_int(p, seq, 4);
    p = wr_int(p, 0, 4); /* to the console */
    p = wr_int(p, s->pid, 4);
    p = wr_int(p, (uint64_t)(F_VERSION | flags | type), 2);
    p = wr_int(p, chan, 8);
    if (len) memcpy(p, payload, len);
    size_t n = pad(p, len);
    msg_iv(s, out, iv);
    aes_cbc(s->ek, iv, p, n, 1);
    mac(s, out, HDR + n, out + HDR + n);
    return HDR + n + MAC;
}

/* A message of the console, decrypted in place: the length of its payload (at pkt + HDR), -1 when
 * it is not one of this session */
static int sg_open(const sess_t *s, uint8_t *pkt, size_t len, msg_t *m) {
    rd_t r = {pkt, pkt + len, 0};
    uint8_t iv[16];
    int magic = (int)rd_int(&r, 2);
    size_t pl = (size_t)rd_int(&r, 2);
    m->seq = (uint32_t)rd_int(&r, 4);
    uint32_t to = (uint32_t)rd_int(&r, 4);
    rd_int(&r, 4);
    m->flags = (int)rd_int(&r, 2);
    m->type = m->flags & 0xFFF;
    m->chan = rd_int(&r, 8);
    if (r.bad || magic != 0xD00D || len != HDR + padded(pl) + MAC || !mac_ok(s, pkt, len) || to != s->pid) return -1;
    msg_iv(s, pkt, iv);
    aes_cbc(s->ek, iv, pkt + HDR, padded(pl), 0);
    return (int)pl;
}

/* ---- What the console tells ---- */

/* The app's name from its application id ("4DF9E0F8.Netflix_mcm4njqhnhss8!App"): the package's
 * name, without the publisher's number in front. A game's can be a number too: its real name is
 * only known to Microsoft's servers. */
static void app_name(const char *aum, char *out, size_t out_sz) {
    size_t n = strcspn(aum, "_!");
    if (n > 9 && aum[8] == '.' && strspn(aum, "0123456789ABCDEF") == 8) {
        aum += 9;
        n -= 9;
    }
    if (n == 14 && strncmp(aum, "Xbox.Dashboard", n) == 0) snprintf(out, out_sz, "Home");
    else clean_text((const uint8_t *)aum, n, out, out_sz);
}

/* Console status: the app in focus, else the first one. 0 when the message is whole. */
static int parse_status(const uint8_t *p, size_t len, uint32_t *title, char *app, size_t app_sz) {
    rd_t r = {p, p + len, 0};
    char s[160];
    int focus = 0;
    rd_skip(&r, 16); /* TV provider, system version */
    rd_str(&r, s, sizeof(s));
    int n = (int)rd_int(&r, 2);
    app[0] = '\0';
    *title = 0;
    for (int i = 0; i < n && !r.bad; i++) {
        uint32_t id = (uint32_t)rd_int(&r, 4);
        int f = (rd_int(&r, 2) & 0x8000) != 0;
        rd_skip(&r, 32);
        rd_str(&r, s, sizeof(s));
        if (r.bad || (i && (!f || focus))) continue;
        focus = f;
        *title = id;
        app_name(s, app, app_sz);
    }
    return r.bad ? -1 : 0;
}

/* ---- Commands ---- */

typedef struct {
    const char *name;
    uint32_t code;
} cmd_t;

static const cmd_t CMDS[] = {
    {"Play", 0x02}, {"Pause", 0x04}, {"PlayPause", 0x08}, {"Stop", 0x10}, {"Next", 0x40}, {"Previous", 0x80},
    {"FastForward", 0x100}, {"Rewind", 0x200},
};

static const cmd_t *cmd_find(const char *name) {
    for (size_t i = 0; i < sizeof(CMDS) / sizeof(CMDS[0]); i++)
        if (plg_streq(CMDS[i].name, name)) return &CMDS[i];
    return NULL;
}

/* ---- Consoles ---- */

enum { PW_UNKNOWN, PW_OFF, PW_ON };
enum { S_NONE, S_CONNECT, S_JOIN, S_UP };
enum { C_NONE, C_ASKED, C_OPEN, C_REFUSED };

typedef struct {
    char reply[32];     /* the Hub's request id; empty: no answer wanted, or given */
    uint32_t code, req; /* req: 0 not sent yet */
    uint32_t seq;       /* the number of its message, for the ack */
    uint64_t at;        /* 0: a free slot */
} mcmd_t;

typedef struct {
    char host[64]; /* as configured; empty: a free slot */
    int listed;    /* a device whose state the plugin reports has it */
    uint64_t cmd_at;
    char ip[16];
    uint64_t lookup_at;
    int fd;

    int power, seen; /* seen: it answered from this address, 1 in an earlier run, 2 in this one */
    char box[64];    /* the console's own id */
    int waiting, misses, alone; /* alone: misses while the gateway answered */
    uint64_t asked_at, due;

    int st, tries, keys_ms;
    uint32_t request;
    uint64_t st_at, up_at, retry_at, retry_ms, heard_at, beat_at;
    char why[160]; /* why there is no session */
    sess_t s;
    struct { int st, tries; uint64_t id, at; } ch; /* the channel for media keys */
    uint32_t title;
    char app[33]; /* 32 bytes: the Hub refuses the state of a device with a longer one */

    mcmd_t mc[MEDIAQ];
    uint32_t mc_req;
} con_t;

typedef struct {
    char id[64], host[64];
} hdev_t;

static con_t s_con[MAX_CONS];
static hdev_t s_dev[MAX_DEVS], s_new[MAX_DEVS]; /* s_new: the list being read */
static int s_ndev, s_nnew;
static int s_sock = -1;
static int s_dirty, s_urgent; /* to report: anything, on or off */
static uint64_t s_reported, s_wake;

/* An answer of a console that is on is late: it may be going off */
static int in_doubt(void) {
    for (int i = 0; i < MAX_CONS; i++)
        if (s_con[i].host[0] && s_con[i].listed && s_con[i].power == PW_ON && (s_con[i].waiting || s_con[i].misses)) return 1;
    return 0;
}

/* poll() ends at t at the latest */
static void wake_at(uint64_t t) {
    if (t < s_wake) s_wake = t;
}

static void answer(char *id, const char *why) {
    plg_msg_t m;
    if (!id[0]) return;
    memset(&m, 0, sizeof(m));
    snprintf(m.id, sizeof(m.id), "%s", id);
    plg_reply(s_sock, &m, !why, why);
    id[0] = '\0';
}

/* sent: only those the console was sent */
static void drop_media(con_t *c, int sent, const char *why) {
    for (int i = 0; i < MEDIAQ; i++) {
        if (!c->mc[i].at || (sent && !c->mc[i].req)) continue;
        printf("[-] " ID ": %s: media key dropped: %s\n", c->host, why);
        answer(c->mc[i].reply, why);
        c->mc[i].at = 0;
    }
}

/* ---- Session ---- */

static void send_msg(con_t *c, int type, int flags, uint64_t chan, const uint8_t *payload, size_t len) {
    uint8_t pkt[512];
    send(c->fd, pkt, sg_build(&c->s, ++c->s.seq, type, flags, chan, payload, len, pkt), MSG_NOSIGNAL);
}

/* The session is over. tell: the console is told (it may still be there). */
static void session_end(con_t *c, int tell) {
    if (tell && c->fd >= 0 && c->st >= S_JOIN) {
        uint8_t p[8] = {0}; /* reason and error code 0 */
        send_msg(c, M_DISCONNECT, 0, 0, p, sizeof(p));
    }
    if (c->app[0]) s_dirty = 1;
    c->st = S_NONE;
    c->title = 0;
    c->app[0] = '\0';
    memset(&c->ch, 0, sizeof(c->ch));
    /* not sent again in the next session: "Next" could act twice */
    drop_media(c, 1, "the session ended before the console answered the media key");
}

/* The session ended by itself: the console may be going off, so do not wait for the next request */
static void look_now(con_t *c) {
    if (!c->waiting) c->due = plg_mono_ms();
}

/* No session, for now. On and off go on without it. */
static void session_fail(con_t *c, const char *why) {
    if (strcmp(why, c->why) != 0) /* once, not at every try */
        printf("[-] " ID ": %s: no app and no media keys: %s. On and off go on working.\n", c->host, why);
    snprintf(c->why, sizeof(c->why), "%s", why);
    session_end(c, 1);
    c->retry_at = plg_mono_ms() + c->retry_ms;
    c->retry_ms = c->retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : c->retry_ms * 2;
    drop_media(c, 0, why);
}

/* A session that was open is over. The next one comes soon when this one lived for a while, else as
 * after a failed try: a console that closes each session would get a new one every second. */
static void session_over(con_t *c, int tell, const char *why) {
    uint64_t now = plg_mono_ms();
    int lived = c->st == S_UP && now - c->up_at >= STABLE_MS;
    session_end(c, tell);
    if (lived) {
        c->why[0] = '\0';
        c->retry_ms = RETRY_MS;
        c->retry_at = now + (tell ? 0 : RETRY_SOON_MS);
    } else {
        session_fail(c, why);
    }
    look_now(c);
}

static void send_connect(con_t *c) {
    uint8_t iv[16], pkt[256];
    if (plg_random(iv, sizeof(iv)) != 0) return; /* the next try is in STEP_MS */
    send(c->fd, pkt, sg_connect(&c->s, c->request++, iv, pkt), MSG_NOSIGNAL);
}

/* The numbers a PC app sends (screen, capabilities, versions); the console shows the name */
static void send_join(con_t *c) {
    uint8_t p[64], *q = p;
    q = wr_int(q, 4, 2);
    q = wr_int(wr_int(q, 1080, 2), 1920, 2);
    q = wr_int(wr_int(q, 96, 2), 96, 2);
    q = wr_int(q, UINT64_MAX, 8);
    q = wr_int(wr_int(wr_int(q, 15, 4), 6, 4), 2, 4);
    q = wr_str(q, "Harmony-NG");
    uint32_t seq = c->s.seq;
    c->s.seq = 0; /* the first message, and a repeat has the same number */
    send_msg(c, M_JOIN, F_ACK, 0, p, (size_t)(q - p));
    if (seq > c->s.seq) c->s.seq = seq;
}

static void session_start(con_t *c, const found_t *f) {
    uint8_t sk[32], q[65], seed[32];
    uint64_t now = plg_mono_ms();
    br_hmac_drbg_context rng;
    memset(&c->s, 0, sizeof(c->s));
    if (!f->cert_len || cert_key(f->cert, f->cert_len, q) != 0) {
        session_fail(c, "the console's certificate has no key the plugin can use");
        return;
    }
    if (plg_random(seed, sizeof(seed)) != 0 || plg_random(c->s.uuid, sizeof(c->s.uuid)) != 0) {
        session_fail(c, "no random numbers");
        return;
    }
    br_hmac_drbg_init(&rng, &br_sha256_vtable, seed, sizeof(seed));
    br_ec_private_key k;
    if (br_ec_keygen(&rng.vtable, br_ec_get_default(), &k, sk, BR_EC_secp256r1) != 32 || sg_keys(&c->s, sk, q) != 0) {
        session_fail(c, "the console's key is not valid");
        return;
    }
    c->keys_ms = (int)(plg_mono_ms() - now);
    c->st = S_CONNECT;
    c->tries = 1;
    c->request = 0;
    c->st_at = plg_mono_ms() + STEP_MS;
    send_connect(c);
}

static void on_connected(con_t *c, int result) {
    char why[96];
    uint64_t now = plg_mono_ms();
    if (result == 0) {
        c->st = S_JOIN;
        c->tries = 1;
        c->st_at = now + STEP_MS;
        c->heard_at = now;
        send_join(c);
    } else if (result == 1) {
        c->tries = STEP_TRIES; /* the answer comes later, do not ask again */
        c->st_at = now + PENDING_MS;
    } else {
        if (result == 3) snprintf(why, sizeof(why), "the console does not allow connections without an account");
        else if (result == 4) snprintf(why, sizeof(why), "too many apps are connected to the console");
        else if (result == 5) snprintf(why, sizeof(why), "connections are turned off on the console");
        else snprintf(why, sizeof(why), "the console refused the connection (%d)", result);
        session_fail(c, why);
    }
}

static void ask_channel(con_t *c) {
    static const uint8_t media[16] = {0x48, 0xa9, 0xca, 0x24, 0xeb, 0x6d, 0x4e, 0x12, 0x8c, 0x43, 0xd5, 0x74, 0x69, 0xed, 0xd3, 0xcd};
    uint8_t p[28] = {0}; /* request number 0 */
    memcpy(p + 8, media, 16);
    c->ch.st = C_ASKED;
    c->ch.tries++;
    c->ch.at = plg_mono_ms() + STEP_MS;
    send_msg(c, M_CHAN_START, 0, 0, p, sizeof(p));
}

static void session_up(con_t *c) {
    if (c->st != S_JOIN) return;
    printf("[+] " ID ": %s: session open (its keys took %d ms)\n", c->host, c->keys_ms);
    c->st = S_UP;
    c->up_at = plg_mono_ms();
    c->beat_at = c->up_at + BEAT_MS;
    ask_channel(c);
}

static void refuse_channel(con_t *c, const char *how) {
    c->ch.st = C_REFUSED;
    printf("[-] " ID ": %s: no media keys: the console %s\n", c->host, how);
}

/* A Series X acts on a media key but sends no result, so its ack is what counts */
static void on_ack(con_t *c, uint32_t seq) {
    for (int i = 0; i < MEDIAQ; i++) {
        mcmd_t *m = &c->mc[i];
        if (!m->at || !m->req || m->seq != seq) continue;
        answer(m->reply, NULL);
        m->at = 0;
    }
}

static void on_media_result(con_t *c, const uint8_t *p, size_t len) {
    rd_t r = {p, p + len, 0};
    uint64_t req = rd_int(&r, 8);
    uint32_t result = (uint32_t)rd_int(&r, 4);
    char why[64];
    if (r.bad) return;
    snprintf(why, sizeof(why), "the console refused the media key (0x%x)", (unsigned)result);
    if (result) printf("[-] " ID ": %s: %s\n", c->host, why);
    for (int i = 0; i < MEDIAQ; i++) {
        mcmd_t *m = &c->mc[i];
        if (!m->at || !m->req || m->req != req) continue;
        answer(m->reply, result ? why : NULL);
        m->at = 0;
    }
}

/* seq: the console's number of the message. It repeats one whose ack got lost: an old state must not
 * replace a newer one. */
static void on_payload(con_t *c, int type, uint32_t seq, const uint8_t *p, size_t len) {
    if (type == M_ACK) {
        rd_t r = {p, p + len, 0};
        rd_int(&r, 4);
        uint32_t n = (uint32_t)rd_int(&r, 4);
        if (n > 0 && !r.bad) session_up(c); /* before that only the join was sent */
        for (; n > 0 && !r.bad; n--) {
            uint32_t acked = (uint32_t)rd_int(&r, 4);
            if (!r.bad) on_ack(c, acked);
        }
    } else if (type == M_STATUS) {
        char app[33];
        uint32_t title;
        session_up(c);
        if (seq <= c->s.status) return;
        c->s.status = seq;
        if (parse_status(p, len, &title, app, sizeof(app)) != 0) return;
        c->title = title;
        if (strcmp(app, c->app) == 0) return;
        snprintf(c->app, sizeof(c->app), "%s", app);
        printf("[*] " ID ": %s: app %s\n", c->host, app[0] ? app : "none");
        s_dirty = 1;
    } else if (type == M_CHAN_STARTED) {
        rd_t r = {p, p + len, 0};
        uint64_t i = rd_int(&r, 4), id = rd_int(&r, 8);
        uint32_t result = (uint32_t)rd_int(&r, 4);
        if (r.bad || i || c->ch.st != C_ASKED) return;
        if (result) {
            char how[48];
            snprintf(how, sizeof(how), "refused them (0x%x)", (unsigned)result);
            refuse_channel(c, how);
            return;
        }
        c->ch.st = C_OPEN;
        c->ch.id = id;
    } else if (type == M_MEDIA_RESULT) {
        on_media_result(c, p, len);
    } else if (type == M_DISCONNECT && seq > c->s.top) {
        printf("[*] " ID ": %s: the console closed the session\n", c->host);
        session_over(c, 0, "the console closes the session soon after it opened");
    }
}

static void on_message(con_t *c, uint8_t *pkt, size_t len) {
    msg_t m;
    if (c->st < S_JOIN) return;
    int n = sg_open(&c->s, pkt, len, &m);
    if (n < 0) return;
    c->heard_at = plg_mono_ms();
    /* a part of a longer message: none that the plugin reads is that long */
    if (!(m.flags & F_FRAGMENT)) on_payload(c, m.type, m.seq, pkt + HDR, (size_t)n);
    if (m.seq > c->s.top) c->s.top = m.seq;
    if ((m.flags & F_ACK) && c->st >= S_JOIN) {
        uint8_t p[16];
        wr_int(wr_int(wr_int(wr_int(p, m.seq, 4), 1, 4), m.seq, 4), 0, 4);
        send_msg(c, M_ACK, 0, CHAN_ACK, p, sizeof(p));
    }
}

static void session_step(con_t *c, uint64_t now) {
    if (c->st == S_CONNECT || c->st == S_JOIN) {
        if (now >= c->st_at) {
            if (c->tries >= STEP_TRIES) {
                session_fail(c, c->st == S_CONNECT ? "the console does not answer the connection request"
                                                   : "the console does not answer in the session");
                return;
            }
            c->tries++;
            c->st_at = now + STEP_MS;
            if (c->st == S_CONNECT) send_connect(c);
            else send_join(c);
        }
        wake_at(c->st_at);
    } else if (c->st == S_UP) {
        if (now - c->heard_at >= LOST_MS) {
            printf("[-] " ID ": %s: nothing heard in the session for %d s, opening a new one\n", c->host,
                   LOST_MS / 1000);
            session_over(c, 1, "the console goes silent soon after the session opened");
            return;
        }
        if (now >= c->beat_at) {
            uint8_t p[12] = {0}; /* an ack of nothing that wants one itself */
            c->beat_at = now + BEAT_MS;
            send_msg(c, M_ACK, F_ACK, CHAN_ACK, p, sizeof(p));
        }
        if (c->ch.st == C_ASKED && now >= c->ch.at) {
            if (c->ch.tries >= STEP_TRIES) refuse_channel(c, "does not answer the request for them");
            else ask_channel(c);
        }
        if (c->ch.st == C_ASKED) wake_at(c->ch.at);
        wake_at(c->beat_at);
        wake_at(c->heard_at + LOST_MS);
    }
}

/* ---- Keys ---- */

/* Why a key cannot go out, NULL when it can or may soon */
static const char *cannot(const con_t *c) {
    if (c->power == PW_OFF) return "the Xbox is off";
    if (c->st == S_NONE && c->why[0]) return c->why;
    if (c->st == S_UP && c->ch.st == C_REFUSED) return "the console does not take these keys over the network";
    return NULL;
}

static const char *late(const con_t *c) {
    return c->power == PW_ON ? "no session with the console in time" : "the Xbox does not answer";
}

static void on_media_key(con_t *c, const plg_msg_t *m, uint32_t code) {
    char id[32];
    snprintf(id, sizeof(id), "%s", m->id);
    if (!plg_once(m)) {
        answer(id, NULL);
        return;
    }
    const char *why = cannot(c);
    int i = 0;
    while (i < MEDIAQ && c->mc[i].at) i++;
    if (!why && i == MEDIAQ) why = "too many keys waiting";
    if (why) {
        answer(id, why);
        return;
    }
    memset(&c->mc[i], 0, sizeof(c->mc[i]));
    snprintf(c->mc[i].reply, sizeof(c->mc[i].reply), "%s", id);
    c->mc[i].code = code;
    c->mc[i].at = plg_mono_ms();
}

static void keys_step(con_t *c, uint64_t now) {
    for (int i = 0; i < MEDIAQ; i++) {
        mcmd_t *m = &c->mc[i];
        if (!m->at) continue;
        const char *why = m->req ? NULL : cannot(c);
        if (!why && now - m->at >= KEY_TTL_MS) why = m->req ? "the console did not answer the media key" : late(c);
        if (why) {
            printf("[-] " ID ": %s: media key dropped: %s\n", c->host, why);
            answer(m->reply, why);
            m->at = 0;
            continue;
        }
        if (!m->req && c->st == S_UP && c->ch.st == C_OPEN) {
            uint8_t p[16];
            m->req = ++c->mc_req;
            wr_int(wr_int(wr_int(p, m->req, 8), c->title, 4), m->code, 4);
            send_msg(c, M_MEDIA_CMD, F_ACK, c->ch.id, p, sizeof(p));
            m->seq = c->s.seq;
        }
        wake_at(m->at + KEY_TTL_MS);
    }
}

/* ---- On or off ---- */

/* The interface this socket goes out of has a link. Without this check a Hub that lost its Wi-Fi
 * would call every console off. */
PLG_FN int net_up(int fd) {
    struct sockaddr_in me;
    socklen_t len = sizeof(me);
    struct ifreq ifr[16];
    struct ifconf ic = {.ifc_len = sizeof(ifr), .ifc_req = ifr};
    if (getsockname(fd, (struct sockaddr *)&me, &len) != 0 || ioctl(fd, SIOCGIFCONF, &ic) != 0)
        return 1; /* cannot tell */
    for (int i = 0; i < ic.ifc_len / (int)sizeof(ifr[0]); i++) {
        struct sockaddr_in a;
        memcpy(&a, &ifr[i].ifr_addr, sizeof(a));
        if (a.sin_family != AF_INET || a.sin_addr.s_addr != me.sin_addr.s_addr) continue;
        if (ioctl(fd, SIOCGIFFLAGS, &ifr[i]) != 0) return 1;
        return (ifr[i].ifr_flags & IFF_UP) && (ifr[i].ifr_flags & IFF_RUNNING);
    }
    return 0; /* the Hub's address changed: a new socket takes the new one */
}
#ifndef NET_UP
#define NET_UP net_up /* a test puts its own here */
#endif

/* The default gateway, a witness for the network: when it is silent too, a silent console says
 * nothing. One that never answered (some take no ping) is no witness. */
static struct {
    int fd;
    struct in_addr ip;
    uint64_t heard, asked;
    uint16_t seq;
} s_gw = {.fd = -1};

/* Its address from the kernel's list of routes, 0.0.0.0 when there is none */
PLG_FN struct in_addr gateway(const char *path) {
    struct in_addr ip = {0};
    char line[256];
    unsigned dst, gw, flags, mask;
    FILE *f = fopen(path, "r");
    while (f && !ip.s_addr && fgets(line, sizeof(line), f)) /* the header line has no numbers */
        if (sscanf(line, "%*s %x %x %x %*d %*d %*d %x", &dst, &gw, &flags, &mask) == 4 && !dst && !mask &&
            (flags & RTF_GATEWAY)) ip.s_addr = gw;
    if (f) fclose(f);
    return ip;
}

/* A socket for echo requests to ip and what it answers */
PLG_FN int gw_open(struct in_addr ip) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr = ip;
    int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (fd < 0) fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP); /* not root, on other systems than the Hub */
    if (fd < 0 || connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0) return fd;
    close(fd);
    return -1;
}
#ifndef GATEWAY /* a test puts its own here */
#define GATEWAY() gateway("/proc/net/route")
#define GW_OPEN gw_open
#endif

static void gw_ping(void) {
    uint8_t p[8];
    uint32_t sum = 0x0800 + 0x484E + ++s_gw.seq; /* echo request, our id, its number */
    wr_int(wr_int(wr_int(wr_int(p, 0x0800, 2), ~(sum + (sum >> 16)) & 0xFFFF, 2), 0x484E, 2), s_gw.seq, 2);
    send(s_gw.fd, p, sizeof(p), MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void gw_ask(uint64_t now) {
    struct in_addr ip = GATEWAY();
    s_gw.asked = now;
    if (ip.s_addr != s_gw.ip.s_addr || s_gw.fd < 0) {
        if (s_gw.fd >= 0) close(s_gw.fd);
        s_gw.fd = ip.s_addr ? GW_OPEN(ip) : -1;
        s_gw.ip = ip;
        s_gw.heard = 0;
    }
    if (s_gw.fd >= 0) gw_ping();
}

/* The socket gives only what comes from the gateway: anything shows that the network works */
static void gw_read(void) {
    uint8_t p[256];
    for (int i = 0; i < 32; i++) {
        ssize_t n = recv(s_gw.fd, p, sizeof(p), MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n > 0) s_gw.heard = plg_mono_ms(); /* else an error for an earlier request */
    }
}

/* The addresses an Xbox answered from (the last 8) outlive a restart: a silent one is then a console
 * that is off, not a wrong address. 1 when ip is one of them; add: it is from now on. */
static int known(const char *ip, int add) {
    char path[180], old[8 * 16 + 1], text[sizeof(old) + 24];
    int n = 0, o = snprintf(text, sizeof(text), "%s\n", ip);
    snprintf(path, sizeof(path), "%s/consoles", plg_data_dir(ID));
    if (plg_read_file(path, old, sizeof(old)) < 0) old[0] = '\0';
    for (char *a = strtok(old, "\n"); a; a = strtok(NULL, "\n")) {
        if (strcmp(a, ip) == 0) return 1;
        if (++n < 8) o += snprintf(text + o, sizeof(text) - (size_t)o, "%s\n", a);
    }
    if (add) plg_write_file(path, text, 0600);
    return 0;
}

static void set_power(con_t *c, int power) {
    if (power == c->power) return;
    c->power = power;
    s_dirty = s_urgent = 1;
    printf("[*] " ID ": %s is %s\n", c->host,
           power == PW_ON ? "on" : power == PW_OFF ? "off" : "unknown: the Hub has no network");
    if (power == PW_ON) {
        c->retry_at = 0;
        c->retry_ms = RETRY_MS;
        c->why[0] = '\0';
        return;
    }
    session_end(c, 0);
    drop_media(c, 0, "the Xbox does not answer");
}

static void net_down(con_t *c, uint64_t now) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->waiting = c->misses = c->alone = 0;
    c->due = now + ASK_MS;
    set_power(c, PW_UNKNOWN);
}

static int open_socket(const char *ip) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(XBOX_PORT);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    if (plg_parse_ipv4(ip, &sin.sin_addr) == 0 && connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0) return fd;
    close(fd);
    return -1;
}

/* The address of a host name; again now and then while the console is silent */
static void find_ip(con_t *c, uint64_t now) {
    char ip[16];
    if ((c->ip[0] && c->power == PW_ON) || now < c->lookup_at) return;
    int ok = plg_lookup(c->host, ip, LOOKUP_MS) == 0;
    if (!ok && !c->ip[0] && !c->lookup_at) printf("[-] " ID ": no address found for %s\n", c->host);
    c->lookup_at = plg_mono_ms() + (ok ? LOOKUP_AGAIN_MS : LOOKUP_AGAIN_MS / 6);
    if (!ok || strcmp(ip, c->ip) == 0) return;
    strcpy(c->ip, ip);
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->waiting = c->misses = c->alone = 0;
    c->seen = known(ip, 0);
    c->box[0] = '\0';
    c->power = PW_UNKNOWN;
    s_dirty = 1;
}

static void power_step(con_t *c, uint64_t now) {
    if (now >= c->due && c->waiting) {
        c->waiting = 0;
        if (s_gw.heard >= c->asked_at) c->alone++;
        if (c->misses < NET_MISSES) c->misses++;
        if (c->misses >= ASK_MISSES) {
            /* never seen: perhaps a wrong address */
            if (c->seen && (c->alone >= 2 || (c->seen == 2 && !s_gw.heard))) set_power(c, PW_OFF);
            else if (c->power == PW_ON && c->misses == NET_MISSES) set_power(c, PW_UNKNOWN);
            if (c->power != PW_ON) c->due = c->asked_at + ASK_MS;
        }
    }
    if (now >= c->due) {
        find_ip(c, now);
        now = plg_mono_ms();
        c->due = now + ASK_MS;
        if (c->ip[0]) {
            if (c->fd < 0) c->fd = open_socket(c->ip);
            if (c->fd < 0 || !NET_UP(c->fd)) {
                net_down(c, now);
            } else if (send(c->fd, ASK, sizeof(ASK), MSG_NOSIGNAL) < 0 && (errno == ENETUNREACH || errno == ENETDOWN)) {
                net_down(c, now);
            } else {
                c->asked_at = now;
                c->waiting = 1;
                c->due = now + ASK_AGAIN_MS;
                if (c->seen && c->power != PW_OFF && (c->misses || (!s_gw.heard && now - s_gw.asked >= GW_LEARN_MS)))
                    gw_ask(now);
            }
        }
    }
    wake_at(c->due);
}

static void on_discovery(con_t *c, const uint8_t *pkt, size_t len) {
    found_t f;
    if (sg_discovery(pkt, len, &f) != 0) return;
    if (c->waiting) c->due = c->asked_at + ASK_MS;
    c->waiting = c->misses = c->alone = 0;
    if (c->box[0] && strcmp(c->box, f.id) != 0)
        printf("[-] " ID ": %s: another Xbox has this address now, give each a fixed one\n", c->host);
    snprintf(c->box, sizeof(c->box), "%s", f.id);
    if (c->seen != 2) known(c->ip, 1);
    c->seen = 2;
    set_power(c, PW_ON);
    if (c->st == S_NONE && plg_mono_ms() >= c->retry_at) session_start(c, &f);
}

static void con_read(con_t *c) {
    uint8_t pkt[PKT];
    for (int i = 0; i < 32 && c->fd >= 0; i++) { /* the other consoles and the keys get their turn */
        ssize_t n = recv(c->fd, pkt, sizeof(pkt), 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n < 2) continue; /* or an error for an earlier request: a console that is off */
        int type = pkt[0] << 8 | pkt[1];
        if (type == 0xDD01) {
            on_discovery(c, pkt, (size_t)n);
        } else if (type == 0xCC01 && c->st == S_CONNECT) {
            int result = sg_connected(&c->s, pkt, (size_t)n);
            if (result >= 0) on_connected(c, result);
        } else if (type == 0xD00D) {
            on_message(c, pkt, (size_t)n);
        }
    }
}

static con_t *con_find(const char *host) {
    for (int i = 0; i < MAX_CONS; i++) if (plg_streq(s_con[i].host, host)) return &s_con[i];
    return NULL;
}

/* The console at host, a new one when needed; NULL when there are too many */
static con_t *con_get(const char *host) {
    con_t *c = con_find(host);
    if (c || !(c = con_find(""))) return c;
    memset(c, 0, sizeof(*c));
    snprintf(c->host, sizeof(c->host), "%s", host);
    c->fd = -1;
    c->retry_ms = RETRY_MS;
    return c;
}

static void con_close(con_t *c) {
    session_end(c, 1);
    drop_media(c, 0, "the plugin stops");
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->host[0] = '\0';
}

/* ---- State reports ---- */

static void report(uint64_t now) {
    static int sent; /* the devices in the last report: when the last one goes, the Hub is told */
    if (!s_ndev && !sent) s_dirty = 0;
    if (!s_dirty && !(s_ndev && now - s_reported >= HEARTBEAT_MS)) {
        if (s_ndev) wake_at(s_reported + HEARTBEAT_MS);
        return;
    }
    if (s_reported && now - s_reported < REPORT_GAP_MS) {
        wake_at(s_reported + REPORT_GAP_MS);
        return;
    }
    /* a console that goes off ends the session first: the report of that would hold up the one of
     * the off by a second, so would a heartbeat */
    if (!s_urgent && now - s_reported < HEARTBEAT_MS + NET_MISSES * ASK_AGAIN_MS && in_doubt()) return;
    for (int i = 0; i < s_ndev; i++) {
        const con_t *c = con_find(s_dev[i].host);
        if (!c) continue;
        hub_state_add(&(hub_state_t){s_dev[i].id, c->power != PW_UNKNOWN, c->power == PW_ON ? "on" : "off", -1, -1,
                                     NULL, c->app});
    }
    errno = 0; /* common/ does not return whether the Hub took it */
    hub_state_send(s_sock, ID);
    int lost = errno != 0;
    s_reported = now;
    s_dirty = s_urgent = lost; /* again after REPORT_GAP_MS */
    if (!lost) sent = s_ndev;
    if (lost || s_ndev) wake_at(now + (lost ? REPORT_GAP_MS : HEARTBEAT_MS));
}

/* ---- The Hub's device list: which consoles to watch ---- */

static inv_t s_inv = {.fd = -1};

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    hdev_t *d = &s_new[s_nnew];
    if (s_nnew == MAX_DEVS) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return;
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    plg_json_str(dev, "id", d->id, sizeof(d->id));
    plg_json_str(cfg, "host", d->host, sizeof(d->host));
    if (d->id[0] && d->host[0]) s_nnew++;
}

static void inv_done(void) {
    for (int i = 0; i < MAX_CONS; i++) s_con[i].listed = 0;
    for (int i = 0; i < s_nnew; i++) {
        con_t *c = con_find(s_new[i].host);
        if (c) c->listed = 1;
    }
    /* those no device has any more make room first */
    for (int i = 0; i < MAX_CONS; i++)
        if (s_con[i].host[0] && !s_con[i].listed && !s_con[i].cmd_at) con_close(&s_con[i]);
    for (int i = 0; i < s_nnew; i++) {
        con_t *c = con_get(s_new[i].host);
        if (c) c->listed = 1;
        else printf("[-] " ID ": more than %d consoles, %s is left out\n", MAX_CONS, s_new[i].host);
    }
    if (s_nnew != s_ndev || memcmp(s_new, s_dev, sizeof(s_dev)) != 0) {
        memcpy(s_dev, s_new, sizeof(s_dev));
        s_ndev = s_nnew;
        s_dirty = 1;
        printf("[*] " ID ": reporting the state of %d device(s)\n", s_ndev);
    }
}

/* ---- Find my Xbox (the pairing button) ---- */

static struct {
    int fd, n, sent;
    uint64_t next, end;
    char ip[8][16];
    found_t f[8];
} s_find = {.fd = -1};

static void find_start(void) {
    int one = 1;
    if (s_find.fd >= 0) close(s_find.fd);
    memset(&s_find, 0, sizeof(s_find));
    s_find.fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (s_find.fd < 0) {
        plg_status(ID, 0, "start_pair", "error", "The search could not start", "");
        return;
    }
    setsockopt(s_find.fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    fcntl(s_find.fd, F_SETFL, fcntl(s_find.fd, F_GETFL, 0) | O_NONBLOCK);
    s_find.end = plg_mono_ms() + FIND_MS;
}

static void find_read(void) {
    uint8_t pkt[PKT];
    for (int i = 0; i < 32; i++) {
        struct sockaddr_in from;
        socklen_t len = sizeof(from);
        found_t f;
        char ip[16];
        ssize_t n = recvfrom(s_find.fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &len);
        if (n < 0) return;
        if (sg_discovery(pkt, (size_t)n, &f) != 0 || !inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip))) continue;
        int k = 0;
        while (k < s_find.n && strcmp(s_find.ip[k], ip) != 0) k++;
        if (k < s_find.n || k == 8) continue;
        strcpy(s_find.ip[k], ip);
        s_find.f[k] = f;
        s_find.n++;
    }
}

static void find_end(void) {
    char msg[480] = "", cfg[40];
    size_t o = 0;
    close(s_find.fd);
    s_find.fd = -1;
    printf("[*] " ID ": search: %d console(s) found\n", s_find.n);
    if (!s_find.n) {
        plg_status(ID, 0, "start_pair", "error",
                   "No Xbox answered. Turn the Xbox on first (a sleeping one does not answer); one on another network "
                   "is not found: enter its IP address.", "");
        return;
    }
    for (int i = 0; i < s_find.n && o < sizeof(msg) - 120; i++)
        o += (size_t)snprintf(msg + o, sizeof(msg) - o, "%s%s at %s%s", i ? "; " : "Found ",
                              s_find.f[i].name[0] ? s_find.f[i].name : "an Xbox", s_find.ip[i],
                              s_find.f[i].flags & 4 ? "" : " (allows no connections without an account: only on and off)");
    snprintf(cfg, sizeof(cfg), "\"host\": \"%s\"", s_find.ip[0]);
    plg_status(ID, 1, "start_pair", "done", msg, cfg);
}

static void find_step(uint64_t now) {
    static const char *const to[] = {FIND_ADDRS};
    if (s_find.fd < 0) return;
    if (now >= s_find.end) {
        find_end();
        return;
    }
    if (now >= s_find.next) {
        for (size_t i = 0; i < sizeof(to) / sizeof(to[0]); i++) {
            struct sockaddr_in sin;
            memset(&sin, 0, sizeof(sin));
            sin.sin_family = AF_INET;
            sin.sin_port = htons(XBOX_PORT);
            sin.sin_addr.s_addr = inet_addr(to[i]);
            sendto(s_find.fd, ASK, sizeof(ASK), MSG_NOSIGNAL, (struct sockaddr *)&sin, sizeof(sin));
        }
        s_find.next = now + FIND_MS / 4;
    }
    wake_at(s_find.next);
    wake_at(s_find.end);
}

/* ---- Main loop ---- */

static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (strcmp(m.action, "start_pair") == 0) {
        find_start();
        return;
    }
    if (!m.command[0]) return;
    const cmd_t *cmd = cmd_find(m.command);
    const char *why = NULL;
    con_t *c = NULL;
    if (plg_prefix(m.command, "Power")) why = "the Xbox takes no power command over the network: use infrared";
    else if (!cmd) why = "unknown command";
    else if (!m.host[0]) why = "set the Xbox's IP address first";
    else if (!(c = con_get(m.host))) why = "too many consoles";
    if (why) {
        if (plg_once(&m)) printf("[-] " ID ": %s: %s\n", m.command, why);
        plg_reply(s_sock, &m, 0, why);
        return;
    }
    if (plg_once(&m)) printf("[*] " ID ": %s: %s\n", c->host, m.command);
    c->cmd_at = plg_mono_ms();
    on_media_key(c, &m, cmd->code);
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    s_sock = plg_open(argc, argv, ID, path, sizeof(path));
    if (s_sock < 0) return 1;
    for (int i = 0; i < MAX_CONS; i++) s_con[i].fd = -1;
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports */
    int reports = hub && hub[0];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        s_wake = now + 60000;
        if (reports && s_inv.fd < 0) {
            if (now >= s_inv.next) {
                memset(s_new, 0, sizeof(s_new));
                s_nnew = 0;
                inv_start(&s_inv);
            }
            wake_at(s_inv.next);
        }
        if (s_inv.fd >= 0) wake_at(s_inv.deadline);
        for (int i = 0; i < MAX_CONS; i++) {
            con_t *c = &s_con[i];
            if (!c->host[0]) continue;
            if (c->cmd_at && now - c->cmd_at >= IDLE_MS) c->cmd_at = 0;
            if (!c->listed && !c->cmd_at) {
                con_close(c);
                continue;
            }
            if (c->cmd_at) wake_at(c->cmd_at + IDLE_MS);
            power_step(c, now);
            session_step(c, plg_mono_ms());
            keys_step(c, plg_mono_ms());
        }
        find_step(now);
        if (reports) report(plg_mono_ms());

        struct pollfd p[4 + MAX_CONS];
        p[0] = (struct pollfd){.fd = s_sock, .events = POLLIN};
        p[1] = (struct pollfd){.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT};
        p[2] = (struct pollfd){.fd = s_find.fd, .events = POLLIN};
        for (int i = 0; i < MAX_CONS; i++) p[3 + i] = (struct pollfd){.fd = s_con[i].fd, .events = POLLIN};
        p[3 + MAX_CONS] = (struct pollfd){.fd = s_gw.fd, .events = POLLIN};
        now = plg_mono_ms();
        if (poll(p, 4 + MAX_CONS, s_wake > now ? (int)(s_wake - now) : 0) < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        /* the consoles first: an answer that is there already is not a missed one */
        for (int i = 0; i < MAX_CONS; i++) if (p[3 + i].revents) con_read(&s_con[i]);
        if (p[3 + MAX_CONS].revents) gw_read();
        if (p[2].revents) find_read();
        if (s_inv.fd >= 0 && inv_step(&s_inv, p[1].revents, inv_device)) inv_done();
        if (p[0].revents & POLLIN) {
            ssize_t n;
            while ((n = recv(s_sock, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0';
                handle(buf);
            }
        }
    }
    for (int i = 0; i < MAX_CONS; i++) if (s_con[i].host[0]) con_close(&s_con[i]);
    if (s_find.fd >= 0) close(s_find.fd);
    if (s_inv.fd >= 0) close(s_inv.fd);
    if (s_gw.fd >= 0) close(s_gw.fd);
    close(s_sock);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
