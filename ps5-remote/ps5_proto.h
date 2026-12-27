/* PS5 Remote Play wire protocol helpers (Discovery, Takion Protobuf, DualSense Feedback, Macro DSL).
 *
 * Protocol specification attributed to:
 * - reactor (https://gitlab.com/psreactor/core, AGPL-3.0)
 * - chiaki / chiaki-ng (https://github.com/streetpea/chiaki-ng, AGPL-3.0)
 * Independent C implementation; no upstream code copied. */
#ifndef PS5_PROTO_H
#define PS5_PROTO_H

#include "ps5_crypto.h"

#ifndef PS5_DISCOVERY_PORT
#define PS5_DISCOVERY_PORT 9302
#endif
#ifndef PS5_SESSION_PORT
#define PS5_SESSION_PORT   9295
#endif
#ifndef PS5_STREAM_PORT
#define PS5_STREAM_PORT    9296
#endif
#define PS5_DISCOVERY_VER  "00030010"

/* Controller button masks (matching Remote Play feedback history & state) */
#define PS5_BTN_CROSS    (1U << 0)
#define PS5_BTN_CIRCLE   (1U << 1)
#define PS5_BTN_SQUARE   (1U << 2)
#define PS5_BTN_TRIANGLE (1U << 3)
#define PS5_BTN_LEFT     (1U << 4)
#define PS5_BTN_RIGHT    (1U << 5)
#define PS5_BTN_UP       (1U << 6)
#define PS5_BTN_DOWN     (1U << 7)
#define PS5_BTN_L1       (1U << 8)
#define PS5_BTN_R1       (1U << 9)
#define PS5_BTN_L3       (1U << 10)
#define PS5_BTN_R3       (1U << 11)
#define PS5_BTN_OPTIONS  (1U << 12)
#define PS5_BTN_SHARE    (1U << 13)
#define PS5_BTN_TOUCHPAD (1U << 14)
#define PS5_BTN_PS       (1U << 15)
#define PS5_BTN_L2       (1U << 16)
#define PS5_BTN_R2       (1U << 17)

/* =========================================================================
 * UDP Discovery & Wake (port 9302)
 * ========================================================================= */
typedef enum {
    PS5_DISC_NO_ANSWER = 0,
    PS5_DISC_AWAKE,
    PS5_DISC_STANDBY,
    PS5_DISC_OTHER
} ps5_disc_state_t;

typedef struct {
    ps5_disc_state_t state;
    char running_app[32];
    char host_name[64];
} ps5_disc_info_t;

PLG_FN size_t ps5_format_search(char *out, size_t sz) {
    int n = snprintf(out, sz, "SRCH * HTTP/1.1\ndevice-discovery-protocol-version:%s\n", PS5_DISCOVERY_VER);
    if (n <= 0 || (size_t)n + 1 >= sz) return 0;
    out[n] = '\0';
    return (size_t)n + 1; /* NUL-terminated on wire */
}

PLG_FN int ps5_regist_key_to_credential(const char *regist_key, uint64_t *out) {
    if (!regist_key || !regist_key[0]) return -1;
    uint64_t val = 0;
    for (const char *p = regist_key; *p; p++) {
        int nib = plg_hex_nibble(*p);
        if (nib < 0) return -1;
        val = (val << 4) | (uint64_t)nib;
    }
    *out = val;
    return 0;
}

PLG_FN size_t ps5_format_wakeup(uint64_t credential, char *out, size_t sz) {
    int n = snprintf(out, sz,
                     "WAKEUP * HTTP/1.1\nclient-type:vr\nauth-type:R\nmodel:w\napp-type:r\n"
                     "user-credential:%llu\ndevice-discovery-protocol-version:%s\n",
                     (unsigned long long)credential, PS5_DISCOVERY_VER);
    if (n <= 0 || (size_t)n + 1 >= sz) return 0;
    out[n] = '\0';
    return (size_t)n + 1;
}

PLG_FN void ps5_parse_discovery(const char *reply, size_t len, ps5_disc_info_t *info) {
    memset(info, 0, sizeof(*info));
    info->state = PS5_DISC_OTHER;
    if (!reply || len == 0) return;

    char buf[1024];
    size_t copy = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
    memcpy(buf, reply, copy);
    buf[copy] = '\0';

    if (strncmp(buf, "HTTP/1.1 200", 12) == 0) {
        info->state = PS5_DISC_AWAKE;
    } else if (strncmp(buf, "HTTP/1.1 620", 12) == 0) {
        info->state = PS5_DISC_STANDBY;
    }

    char *line = buf;
    while (line && *line) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl++ = '\0';
        char *col = strchr(line, ':');
        if (col) {
            *col = '\0';
            const char *val = col + 1;
            while (*val == ' ' || *val == '\t') val++;
            if (plg_streq(line, "running-app-titleid")) {
                snprintf(info->running_app, sizeof(info->running_app), "%s", val);
            } else if (plg_streq(line, "host-name")) {
                snprintf(info->host_name, sizeof(info->host_name), "%s", val);
            }
        }
        line = nl;
        while (line && (*line == '\r' || *line == '\n')) line++;
    }
}

PLG_FN ps5_disc_state_t ps5_discover(const char *host, int port, int timeout_ms, ps5_disc_info_t *info) {
    memset(info, 0, sizeof(*info));
    info->state = PS5_DISC_NO_ANSWER;

    struct in_addr addr;
    if (plg_resolve_ipv4(host, &addr) != 0) return PS5_DISC_NO_ANSWER;

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return PS5_DISC_NO_ANSWER;

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr = addr;

    char req[160];
    size_t rlen = ps5_format_search(req, sizeof(req));
    if (rlen == 0 || sendto(fd, req, rlen, 0, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
        close(fd);
        return PS5_DISC_NO_ANSWER;
    }

    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    if (poll(&pfd, 1, timeout_ms) == 1 && (pfd.revents & POLLIN)) {
        char resp[1024];
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, resp, sizeof(resp) - 1, 0, (struct sockaddr *)&from, &flen);
        if (n > 0 && from.sin_addr.s_addr == sin.sin_addr.s_addr) {
            ps5_parse_discovery(resp, (size_t)n, info);
        }
    }
    close(fd);
    return info->state;
}

PLG_FN int ps5_send_wake(const char *host, int port, const char *regist_key) {
    uint64_t cred = 0;
    if (ps5_regist_key_to_credential(regist_key, &cred) != 0) return -1;

    struct in_addr addr;
    if (plg_resolve_ipv4(host, &addr) != 0) return -1;

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr = addr;

    char pkt[256];
    size_t plen = ps5_format_wakeup(cred, pkt, sizeof(pkt));
    int rc = 0;
    for (int i = 0; i < 3; i++) {
        if (i > 0) usleep(300000);
        if (sendto(fd, pkt, plen, 0, (struct sockaddr *)&sin, sizeof(sin)) < 0) rc = -1;
    }
    close(fd);
    return rc;
}

/* =========================================================================
 * DualSense Button Mapping & Feedback State / History Encoding
 * ========================================================================= */
PLG_FN uint32_t ps5_parse_button(const char *name) {
    if (!name || !name[0]) return 0;
    static const struct { const char *name; uint32_t mask; } map[] = {
        {"Cross", PS5_BTN_CROSS}, {"X", PS5_BTN_CROSS}, {"Select", PS5_BTN_CROSS},
        {"Circle", PS5_BTN_CIRCLE}, {"Moon", PS5_BTN_CIRCLE}, {"Back", PS5_BTN_CIRCLE},
        {"Square", PS5_BTN_SQUARE}, {"Box", PS5_BTN_SQUARE},
        {"Triangle", PS5_BTN_TRIANGLE}, {"Pyramid", PS5_BTN_TRIANGLE},
        {"Left", PS5_BTN_LEFT}, {"DirectionLeft", PS5_BTN_LEFT},
        {"Right", PS5_BTN_RIGHT}, {"DirectionRight", PS5_BTN_RIGHT},
        {"Up", PS5_BTN_UP}, {"DirectionUp", PS5_BTN_UP},
        {"Down", PS5_BTN_DOWN}, {"DirectionDown", PS5_BTN_DOWN},
        {"L1", PS5_BTN_L1}, {"R1", PS5_BTN_R1},
        {"L2", PS5_BTN_L2}, {"R2", PS5_BTN_R2},
        {"L3", PS5_BTN_L3}, {"R3", PS5_BTN_R3},
        {"Options", PS5_BTN_OPTIONS}, {"Menu", PS5_BTN_OPTIONS},
        {"Share", PS5_BTN_SHARE}, {"Create", PS5_BTN_SHARE},
        {"Touchpad", PS5_BTN_TOUCHPAD},
        {"PS", PS5_BTN_PS}
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (plg_streq(name, map[i].name)) return map[i].mask;
    }
    return 0;
}

/* Neutral 28-byte v12 FeedbackState (idle sticks, upright unit quaternion, zero gyro/accel). */
PLG_FN void ps5_format_feedback_state_v12(uint8_t out[28]) {
    memset(out, 0, 28);
    out[0] = 0xa0;
    /* Neutral gyro (0 in [-30, 30]) -> 0x7fff LE */
    for (int i = 0; i < 3; i++) {
        out[1 + 2 * i] = 0xff;
        out[2 + 2 * i] = 0x7f;
    }
    /* Neutral accel (0, 0, 1g in [-5, 5]): 0x7fff, 0x7fff, 0x9999 LE */
    out[7] = 0xff; out[8] = 0x7f;
    out[9] = 0xff; out[10] = 0x7f;
    out[11] = 0x99; out[12] = 0x99;
    /* Compressed identity quaternion (0, 0, 0, 1) -> largest_i=3, components=0.5*0x1ff */
    uint32_t qc = (3U << 1) | (0xffU << 3) | (0xffU << 12) | (0xffU << 21);
    ps5_put_u32_le(out + 13, qc);
    /* Neutral left_x, left_y, right_x, right_y = 0 (int16 BE) */
    /* v12 trailing bytes */
    out[25] = 0x00;
    out[26] = 0x00;
    out[27] = 0x01;
}

/* Encode one button transition event (2 or 3 bytes). Returns event length (0 if unknown). */
PLG_FN size_t ps5_encode_history_event(uint32_t btn, int pressed, uint8_t out[3]) {
    out[0] = 0x80;
    uint8_t val = pressed ? 0xff : 0x00;
    switch (btn) {
        case PS5_BTN_CROSS:    out[1] = 0x88; out[2] = val; return 3;
        case PS5_BTN_CIRCLE:   out[1] = 0x89; out[2] = val; return 3;
        case PS5_BTN_SQUARE:   out[1] = 0x8a; out[2] = val; return 3;
        case PS5_BTN_TRIANGLE: out[1] = 0x8b; out[2] = val; return 3;
        case PS5_BTN_LEFT:     out[1] = 0x82; out[2] = val; return 3;
        case PS5_BTN_RIGHT:    out[1] = 0x83; out[2] = val; return 3;
        case PS5_BTN_UP:       out[1] = 0x80; out[2] = val; return 3;
        case PS5_BTN_DOWN:     out[1] = 0x81; out[2] = val; return 3;
        case PS5_BTN_L1:       out[1] = 0x84; out[2] = val; return 3;
        case PS5_BTN_R1:       out[1] = 0x85; out[2] = val; return 3;
        case PS5_BTN_L2:       out[1] = 0x86; out[2] = val; return 3;
        case PS5_BTN_R2:       out[1] = 0x87; out[2] = val; return 3;
        case PS5_BTN_L3:       out[1] = pressed ? 0xaf : 0x8f; return 2;
        case PS5_BTN_R3:       out[1] = pressed ? 0xb0 : 0x90; return 2;
        case PS5_BTN_OPTIONS:  out[1] = pressed ? 0xac : 0x8c; return 2;
        case PS5_BTN_SHARE:    out[1] = pressed ? 0xad : 0x8d; return 2;
        case PS5_BTN_TOUCHPAD: out[1] = pressed ? 0xb1 : 0x91; return 2;
        case PS5_BTN_PS:       out[1] = pressed ? 0xae : 0x8e; return 2;
        default: return 0;
    }
}

/* =========================================================================
 * Minimal Protobuf Wire Codec for TakionMessages
 * ========================================================================= */
typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    int err;
} ps5_pb_enc_t;

PLG_FN void pb_put_byte(ps5_pb_enc_t *e, uint8_t b) {
    if (e->err || e->len >= e->cap) { e->err = 1; return; }
    e->buf[e->len++] = b;
}

PLG_FN void pb_put_varint(ps5_pb_enc_t *e, uint64_t v) {
    do {
        uint8_t b = (uint8_t)(v & 0x7F);
        v >>= 7;
        if (v) b |= 0x80;
        pb_put_byte(e, b);
    } while (v && !e->err);
}

PLG_FN void pb_put_tag(ps5_pb_enc_t *e, uint32_t field, uint32_t wire_type) {
    pb_put_varint(e, ((uint64_t)field << 3) | wire_type);
}

PLG_FN void pb_put_bytes(ps5_pb_enc_t *e, uint32_t field, const void *data, size_t len) {
    pb_put_tag(e, field, 2);
    pb_put_varint(e, len);
    if (e->err || e->len + len > e->cap) { e->err = 1; return; }
    if (len) memcpy(e->buf + e->len, data, len);
    e->len += len;
}

PLG_FN void pb_put_str(ps5_pb_enc_t *e, uint32_t field, const char *s) {
    pb_put_bytes(e, field, s, strlen(s));
}

PLG_FN void pb_put_u32(ps5_pb_enc_t *e, uint32_t field, uint32_t v) {
    pb_put_tag(e, field, 0);
    pb_put_varint(e, v);
}

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
} ps5_pb_dec_t;

PLG_FN int pb_read_varint(ps5_pb_dec_t *d, uint64_t *out) {
    uint64_t v = 0;
    int shift = 0;
    while (d->p < d->end) {
        uint8_t b = *d->p++;
        v |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) { *out = v; return 0; }
        shift += 7;
        if (shift >= 64) return -1;
    }
    return -1;
}

PLG_FN int pb_skip_field(ps5_pb_dec_t *d, uint32_t wire_type) {
    uint64_t v;
    switch (wire_type) {
        case 0: return pb_read_varint(d, &v);
        case 1: if (d->end - d->p < 8) return -1; d->p += 8; return 0;
        case 2:
            if (pb_read_varint(d, &v) != 0 || (uint64_t)(d->end - d->p) < v) return -1;
            d->p += (size_t)v;
            return 0;
        case 5: if (d->end - d->p < 4) return -1; d->p += 4; return 0;
        default: return -1;
    }
}

/* TakionMessage.PayloadType values */
#define TK_MSG_BIG                  0
#define TK_MSG_BANG                 1
#define TK_MSG_HEARTBEAT            3
#define TK_MSG_DISCONNECT           8
#define TK_MSG_STREAMINFO           13
#define TK_MSG_STREAMINFOACK        14
#define TK_MSG_CONTROLLERCONNECTION 21

typedef struct {
    uint32_t type;
    int have_type;
    /* BANG fields */
    int version_accepted;
    int encrypted_key_accepted;
    uint8_t ecdh_pub[128];
    size_t ecdh_pub_len;
    uint8_t ecdh_sig[32];
    size_t ecdh_sig_len;
    /* DISCONNECT field */
    char disconnect_reason[128];
} ps5_tk_parsed_t;

PLG_FN int ps5_tk_decode(const uint8_t *buf, size_t len, ps5_tk_parsed_t *out) {
    memset(out, 0, sizeof(*out));
    ps5_pb_dec_t d = { buf, buf + len };
    while (d.p < d.end) {
        uint64_t tag;
        if (pb_read_varint(&d, &tag) != 0) return -1;
        uint32_t field = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7);
        if (field == 1 && wt == 0) {
            uint64_t v;
            if (pb_read_varint(&d, &v) != 0) return -1;
            out->type = (uint32_t)v;
            out->have_type = 1;
        } else if (field == 3 && wt == 2) {
            uint64_t slen;
            if (pb_read_varint(&d, &slen) != 0 || (uint64_t)(d.end - d.p) < slen) return -1;
            ps5_pb_dec_t sub = { d.p, d.p + (size_t)slen };
            d.p += (size_t)slen;
            while (sub.p < sub.end) {
                uint64_t stag;
                if (pb_read_varint(&sub, &stag) != 0) return -1;
                uint32_t sf = (uint32_t)(stag >> 3), swt = (uint32_t)(stag & 7);
                if (sf == 3 && swt == 0) {
                    uint64_t v; if (pb_read_varint(&sub, &v) != 0) return -1;
                    out->encrypted_key_accepted = v != 0;
                } else if (sf == 4 && swt == 0) {
                    uint64_t v; if (pb_read_varint(&sub, &v) != 0) return -1;
                    out->version_accepted = v != 0;
                } else if (sf == 8 && swt == 2) {
                    uint64_t l; if (pb_read_varint(&sub, &l) != 0 || (uint64_t)(sub.end - sub.p) < l) return -1;
                    if (l <= sizeof(out->ecdh_pub)) { memcpy(out->ecdh_pub, sub.p, (size_t)l); out->ecdh_pub_len = (size_t)l; }
                    sub.p += (size_t)l;
                } else if (sf == 9 && swt == 2) {
                    uint64_t l; if (pb_read_varint(&sub, &l) != 0 || (uint64_t)(sub.end - sub.p) < l) return -1;
                    if (l <= sizeof(out->ecdh_sig)) { memcpy(out->ecdh_sig, sub.p, (size_t)l); out->ecdh_sig_len = (size_t)l; }
                    sub.p += (size_t)l;
                } else {
                    if (pb_skip_field(&sub, swt) != 0) return -1;
                }
            }
        } else if (field == 10 && wt == 2) {
            uint64_t slen;
            if (pb_read_varint(&d, &slen) != 0 || (uint64_t)(d.end - d.p) < slen) return -1;
            ps5_pb_dec_t sub = { d.p, d.p + (size_t)slen };
            d.p += (size_t)slen;
            while (sub.p < sub.end) {
                uint64_t stag;
                if (pb_read_varint(&sub, &stag) != 0) return -1;
                uint32_t sf = (uint32_t)(stag >> 3), swt = (uint32_t)(stag & 7);
                if (sf == 1 && swt == 2) {
                    uint64_t l; if (pb_read_varint(&sub, &l) != 0 || (uint64_t)(sub.end - sub.p) < l) return -1;
                    size_t cp = l < sizeof(out->disconnect_reason) - 1 ? (size_t)l : sizeof(out->disconnect_reason) - 1;
                    memcpy(out->disconnect_reason, sub.p, cp);
                    out->disconnect_reason[cp] = '\0';
                    sub.p += (size_t)l;
                } else {
                    if (pb_skip_field(&sub, swt) != 0) return -1;
                }
            }
        } else {
            if (pb_skip_field(&d, wt) != 0) return -1;
        }
    }
    return out->have_type ? 0 : -1;
}

/* =========================================================================
 * Liberation Macro DSL Parser
 * Syntax: comma-separated steps:
 *   home[:wait_ms]
 *   wait[:ms]
 *   <button>[*repeat][:wait_ms]
 * ========================================================================= */
#define PS5_MACRO_MAX_STEPS 64
#define PS5_DEFAULT_MACRO "home,up,right,cross,right,cross,wait:7000,circle,wait:2000,up,left,cross"

typedef enum {
    PS5_STEP_BTN = 0,
    PS5_STEP_HOME,
    PS5_STEP_WAIT
} ps5_step_kind_t;

typedef struct {
    ps5_step_kind_t kind;
    uint32_t btn;
    uint16_t hold_ms;
    uint16_t wait_ms;
    uint8_t repeat;
} ps5_macro_step_t;

PLG_FN int ps5_parse_macro(const char *spec, ps5_macro_step_t *steps, size_t max_steps, size_t *count_out) {
    if (!spec || !spec[0]) return -1;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", spec);

    size_t count = 0;
    char *p = buf;
    while (p && *p) {
        char *comma = strchr(p, ',');
        if (comma) *comma++ = '\0';
        while (*p == ' ' || *p == '\t') p++;
        char *end = p + strlen(p);
        while (end > p && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';

        if (*p) {
            if (count >= max_steps) return -1;
            ps5_macro_step_t st;
            memset(&st, 0, sizeof(st));
            st.hold_ms = 150;
            st.wait_ms = 200;
            st.repeat = 1;

            char *colon = strchr(p, ':');
            long wait_val = -1;
            if (colon) {
                *colon++ = '\0';
                char *wend = NULL;
                wait_val = strtol(colon, &wend, 10);
                if (!colon[0] || !wend || *wend != '\0' || wait_val < 0 || wait_val > 60000) return -1;
            }

            char *star = strchr(p, '*');
            if (star) {
                *star++ = '\0';
                char *rend = NULL;
                long rep = strtol(star, &rend, 10);
                if (!star[0] || !rend || *rend != '\0' || rep < 1 || rep > 32) return -1;
                st.repeat = (uint8_t)rep;
            }

            if (plg_streq(p, "home")) {
                if (star) return -1;
                st.kind = PS5_STEP_HOME;
                st.wait_ms = (uint16_t)(wait_val >= 0 ? wait_val : 1000);
            } else if (plg_streq(p, "wait")) {
                if (star) return -1;
                st.kind = PS5_STEP_WAIT;
                st.wait_ms = (uint16_t)(wait_val >= 0 ? wait_val : 1000);
            } else {
                uint32_t btn = ps5_parse_button(p);
                if (!btn) return -1;
                st.kind = PS5_STEP_BTN;
                st.btn = btn;
                if (wait_val >= 0) st.wait_ms = (uint16_t)wait_val;
            }
            steps[count++] = st;
        }
        p = comma;
    }
    if (count == 0) return -1;
    *count_out = count;
    return 0;
}

#endif
