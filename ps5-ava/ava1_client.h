/* AVA1 TCP client session: Noise XX handshake, CPace pairing, Ping/Pong liveness,
 * encrypted RpcRequest/RpcResponse, and ps5upload management JSON helpers. */
#ifndef AVA1_CLIENT_H
#define AVA1_CLIENT_H

#include "plugin.h"
#include "ava1_proto.h"

#define AVA1_PING_INTERVAL_MS 2000ULL
#define AVA1_DEAD_AFTER_MS    12000ULL
#define AVA1_PAIR_TIMEOUT_MS  60000ULL
#define AVA1_RPC_TIMEOUT_MS   60000

typedef struct {
    int fd;
    int keyed;
    int paired;
    uint64_t send_ctr;
    uint64_t recv_ctr;
    uint8_t send_key[32];
    uint8_t recv_key[32];
    uint8_t h[64];
    uint8_t peer_pub[32];
    char peer_name[64];
    uint64_t server_caps;
    uint8_t knows_you;
    uint32_t next_ch;
    uint32_t ping_seq;
    uint64_t last_rx_ms;
    uint64_t last_ping_ms;
    uint64_t last_cmd_ms;
    char host[128];
    int port;
} ava1_conn_t;

/* -------------------------------------------------------------------------
 * Hex & persistent key storage in plg_data_dir("ps5-ava")
 * ------------------------------------------------------------------------- */
PLG_FN void ava1_hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[2 * i] = hx[(in[i] >> 4) & 0xF];
        out[2 * i + 1] = hx[in[i] & 0xF];
    }
    out[2 * len] = '\0';
}

PLG_FN int ava1_hex_decode(const char *hex, uint8_t *out, size_t len) {
    if (!hex || strlen(hex) != len * 2) return -1;
    for (size_t i = 0; i < len; i++) {
        int hi = plg_hex_nibble(hex[2 * i]);
        int lo = plg_hex_nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

PLG_FN void ava1_sanitize_host(const char *host, char *out, size_t out_sz) {
    size_t i = 0;
    for (; host && host[i] && i + 1 < out_sz; i++) {
        char c = host[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
            out[i] = c;
        } else {
            out[i] = '_';
        }
    }
    out[i] = '\0';
}

PLG_FN int ava1_load_or_create_identity(const char *data_dir, ava1_identity_t *id) {
    char path[256], buf[128], hex[65];
    uint8_t sec[32];
    snprintf(path, sizeof(path), "%s/identity", data_dir);
    if (plg_read_file(path, buf, sizeof(buf)) == 64 && ava1_hex_decode(buf, sec, 32) == 0) {
        ava1_identity_from_secret(id, sec);
        crypto_wipe(sec, sizeof(sec));
        return 0;
    }
    if (plg_random(sec, sizeof(sec)) != 0) return -1;
    ava1_identity_from_secret(id, sec);
    ava1_hex_encode(sec, 32, hex);
    crypto_wipe(sec, sizeof(sec));
    int rc = plg_write_file(path, hex, 0600);
    crypto_wipe(hex, sizeof(hex));
    return rc;
}

PLG_FN int ava1_peer_load(const char *data_dir, const char *host, uint8_t pub[32]) {
    char safe[80], path[256], buf[256], hex[80] = "";
    ava1_sanitize_host(host, safe, sizeof(safe));
    snprintf(path, sizeof(path), "%s/peer-%s", data_dir, safe);
    if (plg_read_file(path, buf, sizeof(buf)) < 0) return -1;
    plg_json_str(buf, "pub", hex, sizeof(hex));
    return ava1_hex_decode(hex, pub, 32);
}

PLG_FN int ava1_peer_save(const char *data_dir, const char *host, const uint8_t pub[32], const char *name) {
    char safe[80], path[256], hex[65], esc[128], json[256];
    ava1_sanitize_host(host, safe, sizeof(safe));
    snprintf(path, sizeof(path), "%s/peer-%s", data_dir, safe);
    ava1_hex_encode(pub, 32, hex);
    plg_json_escape(name ? name : "", esc, sizeof(esc));
    snprintf(json, sizeof(json), "{\"pub\":\"%s\",\"name\":\"%s\"}\n", hex, esc);
    return plg_write_file(path, json, 0600);
}

/* -------------------------------------------------------------------------
 * Socket I/O & AVA1 frame transport
 * ------------------------------------------------------------------------- */
PLG_FN void ava1_conn_init(ava1_conn_t *c) {
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->next_ch = 1;
}

PLG_FN void ava1_conn_close(ava1_conn_t *c) {
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    crypto_wipe(c->send_key, sizeof(c->send_key));
    crypto_wipe(c->recv_key, sizeof(c->recv_key));
    crypto_wipe(c->h, sizeof(c->h));
    c->keyed = 0;
    c->paired = 0;
}

PLG_FN int ava1_recv_exact(int fd, uint8_t *buf, size_t len, int timeout_ms) {
    size_t got = 0;
    uint64_t deadline = plg_mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 1);
    while (got < len) {
        uint64_t now = plg_mono_ms();
        int rem = now >= deadline ? 0 : (int)(deadline - now);
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) return AVA1_E_TIMEOUT;
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
        if (n == 0) return AVA1_E_IO;
        got += (size_t)n;
    }
    return 0;
}

PLG_FN int ava1_conn_send_frame(ava1_conn_t *c, uint8_t type, uint8_t flags, uint32_t ch,
                                const uint8_t *body, size_t len) {
    if (c->fd < 0) return AVA1_E_IO;
    size_t mac = c->keyed ? AVA1_TAG_LEN : 0u;
    if (len + mac > AVA1_MAX_BODY) return AVA1_E_TOOLONG;
    if (c->keyed && c->send_ctr >= AVA1_NONCE_CEILING) return AVA1_E_IO;

    uint8_t stack_buf[2048];
    size_t total = AVA1_HEADER_LEN + len + mac;
    uint8_t *frame = total <= sizeof(stack_buf) ? stack_buf : (uint8_t *)malloc(total);
    if (!frame) return AVA1_E_IO;

    ava1_header_t h;
    h.type = type;
    h.flags = (uint8_t)(flags | (c->keyed ? AVA1_FLAG_SEALED : 0u));
    h.channel = ch;
    h.body_len = (uint32_t)(len + mac);
    ava1_header_encode(&h, frame);
    if (len) memcpy(frame + AVA1_HEADER_LEN, body, len);
    if (c->keyed) {
        ava1_seal(c->send_key, c->send_ctr++, frame, 12,
                  frame + AVA1_HEADER_LEN, len, frame + AVA1_HEADER_LEN + len);
    }
    int rc = plg_send_all(c->fd, frame, total);
    if (frame != stack_buf) free(frame);
    return rc == 0 ? 0 : AVA1_E_IO;
}

PLG_FN int ava1_conn_send_ping(ava1_conn_t *c) {
    ava1_ping_t p;
    p.seq = ++c->ping_seq;
    p.t_us = plg_mono_ms() * 1000ULL;
    uint8_t body[32];
    ava1_w_t w;
    ava1_w_init(&w, body, sizeof(body));
    ava1_ping_encode(&p, &w);
    c->last_ping_ms = plg_mono_ms();
    return ava1_conn_send_frame(c, AVA1_TYPE_PING, 0, 0, body, w.len);
}

PLG_FN int ava1_conn_send_bye(ava1_conn_t *c) {
    uint8_t body[8];
    ava1_w_t w;
    ava1_w_init(&w, body, sizeof(body));
    ava1_bye_encode(0, &w);
    return ava1_conn_send_frame(c, AVA1_TYPE_BYE, 0, 0, body, w.len);
}

/* Reads one frame, handling Ping -> Pong and skipping unknown ignorable frames.
 * Returns 0 on frame read into buf/len, or negative AVA1_E_* on error/timeout. */
PLG_FN int ava1_conn_recv_frame(ava1_conn_t *c, uint8_t *type, uint8_t *flags, uint32_t *ch,
                                uint8_t *buf, size_t cap, size_t *len, int timeout_ms) {
    uint64_t deadline = plg_mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 1);
    for (;;) {
        uint64_t now = plg_mono_ms();
        int rem = now >= deadline ? 1 : (int)(deadline - now);
        uint8_t hdr_raw[AVA1_HEADER_LEN];
        int rc = ava1_recv_exact(c->fd, hdr_raw, AVA1_HEADER_LEN, rem);
        if (rc != 0) return rc;

        ava1_header_t h;
        rc = ava1_header_decode(hdr_raw, &h);
        if (rc != 0) return rc;

        size_t mac = c->keyed ? AVA1_TAG_LEN : 0u;
        if (c->keyed) {
            if (!(h.flags & AVA1_FLAG_SEALED) || h.body_len < mac) return AVA1_E_TAG;
        } else {
            if (h.flags & AVA1_FLAG_SEALED) return AVA1_E_PROTO;
        }
        size_t plain_len = h.body_len - mac;
        if (plain_len > cap || h.body_len > AVA1_CTRL_MAX) return AVA1_E_TOOLONG;

        uint8_t *rx = buf;
        uint8_t stack_tmp[2048];
        int free_rx = 0;
        if (mac) {
            /* Need plain_len + 16 contiguous bytes to decrypt and verify tag */
            if (h.body_len <= sizeof(stack_tmp)) {
                rx = stack_tmp;
            } else if (h.body_len <= cap) {
                rx = buf;
            } else {
                rx = (uint8_t *)malloc(h.body_len);
                if (!rx) return AVA1_E_IO;
                free_rx = 1;
            }
        }
        if (h.body_len > 0) {
            now = plg_mono_ms();
            rem = now >= deadline ? 1000 : (int)(deadline - now);
            rc = ava1_recv_exact(c->fd, rx, h.body_len, rem);
            if (rc != 0) {
                if (free_rx) free(rx);
                return rc;
            }
        }
        if (c->keyed) {
            if (c->recv_ctr >= AVA1_NONCE_CEILING) {
                if (free_rx) free(rx);
                return AVA1_E_IO;
            }
            rc = ava1_open(c->recv_key, c->recv_ctr++, hdr_raw, 12, rx, plain_len, rx + plain_len);
            if (rc != 0) {
                if (free_rx) free(rx);
                return rc;
            }
        }
        if (rx != buf && plain_len > 0) memcpy(buf, rx, plain_len);
        if (free_rx) free(rx);
        c->last_rx_ms = plg_mono_ms();

        if (h.type == AVA1_TYPE_PING) {
            ava1_ping_t ping;
            if (ava1_ping_decode(buf, plain_len, &ping) != 0) return AVA1_E_PROTO;
            uint8_t pbuf[32];
            ava1_w_t pw;
            ava1_w_init(&pw, pbuf, sizeof(pbuf));
            ava1_ping_encode(&ping, &pw);
            if (ava1_conn_send_frame(c, AVA1_TYPE_PONG, 0, 0, pbuf, pw.len) != 0) return AVA1_E_IO;
            continue;
        }
        if (h.type == AVA1_TYPE_PONG) {
            continue;
        }
        *type = h.type;
        *flags = h.flags;
        *ch = h.channel;
        *len = plain_len;
        return 0;
    }
}

PLG_FN void ava1_format_error_frame(const uint8_t *buf, size_t len, char *out, size_t out_sz) {
    ava1_error_t e;
    if (ava1_error_decode(buf, len, &e) == 0 && e.message && e.message_len > 0) {
        size_t n = e.message_len < out_sz - 1 ? e.message_len : out_sz - 1;
        memcpy(out, e.message, n);
        out[n] = '\0';
    } else {
        snprintf(out, out_sz, "AVA1 error");
    }
}

/* -------------------------------------------------------------------------
 * Noise XX Handshake (Client / Initiator)
 * ------------------------------------------------------------------------- */
PLG_FN int ava1_conn_handshake(ava1_conn_t *c, const char *host, int port,
                               const ava1_identity_t *client_id,
                               const uint8_t *expected_peer_pub,
                               char *err, size_t err_sz) {
    static const uint8_t PROLOGUE[7] = { 'A', 'V', 'A', '1', ' ', 'v', '1' };
    ava1_conn_close(c);
    ava1_conn_init(c);
    snprintf(c->host, sizeof(c->host), "%s", host);
    c->port = port > 0 ? port : AVA1_DEFAULT_PORT;

    c->fd = plg_tcp_connect(host, c->port, 3000);
    if (c->fd < 0) {
        snprintf(err, err_sz, "Could not connect to %s:%d", host, c->port);
        return -1;
    }

    uint8_t eph_sec[32];
    if (plg_random(eph_sec, sizeof(eph_sec)) != 0) {
        snprintf(err, err_sz, "RNG failure");
        ava1_conn_close(c);
        return -1;
    }
    ava1_identity_t eph;
    ava1_identity_from_secret(&eph, eph_sec);
    crypto_wipe(eph_sec, sizeof(eph_sec));

    ava1_noise_t ns;
    ava1_noise_init(&ns, 1, client_id, &eph, PROLOGUE, sizeof(PROLOGUE));
    crypto_wipe(&eph, sizeof(eph));

    uint8_t pl[512], noise_msg[640], wire[700];
    uint8_t *rx_buf = (uint8_t *)malloc(8192);
    if (!rx_buf) {
        ava1_noise_wipe(&ns);
        ava1_conn_close(c);
        snprintf(err, err_sz, "Out of memory");
        return -1;
    }

    int ret = -1;
    ava1_w_t w;
    ava1_hello_info_t hello = { AVA1_PROTOCOL_VERSION, AVA1_PROTOCOL_VERSION, 0 };
    ava1_w_init(&w, pl, sizeof(pl));
    size_t mn = 0;
    if (ava1_hello_info_encode(&hello, &w) != 0 ||
        ava1_noise_write(&ns, pl, w.len, noise_msg, sizeof(noise_msg), &mn) != 0) {
        snprintf(err, err_sz, "Failed building Hs1");
        goto out;
    }
    ava1_w_init(&w, wire, sizeof(wire));
    if (ava1_noise_msg_encode(noise_msg, (uint32_t)mn, &w) != 0 ||
        ava1_conn_send_frame(c, AVA1_TYPE_HS1, 0, 0, wire, w.len) != 0) {
        snprintf(err, err_sz, "Failed sending Hs1");
        goto out;
    }

    uint8_t type = 0, flags = 0;
    uint32_t ch = 0;
    size_t rx_len = 0;
    if (ava1_conn_recv_frame(c, &type, &flags, &ch, rx_buf, 8192, &rx_len, 4000) != 0) {
        snprintf(err, err_sz, "No Hs2 response from PS5");
        goto out;
    }
    if (type == AVA1_TYPE_ERROR) {
        ava1_format_error_frame(rx_buf, rx_len, err, err_sz);
        goto out;
    }
    const uint8_t *m2_noise = NULL;
    uint32_t m2_len = 0;
    size_t pn = 0;
    ava1_server_info_t si;
    if (type != AVA1_TYPE_HS2 ||
        ava1_noise_msg_decode(rx_buf, rx_len, &m2_noise, &m2_len) != 0 ||
        ava1_noise_read(&ns, m2_noise, m2_len, pl, sizeof(pl), &pn) != 0 ||
        ava1_server_info_decode(pl, pn, &si) != 0) {
        snprintf(err, err_sz, "Invalid Hs2 handshake from PS5");
        goto out;
    }

    memcpy(c->peer_pub, ns.rs, 32);
    c->server_caps = si.caps;
    if (si.has_name && si.name && si.name_len > 0) {
        size_t nn = si.name_len < sizeof(c->peer_name) - 1 ? si.name_len : sizeof(c->peer_name) - 1;
        memcpy(c->peer_name, si.name, nn);
        c->peer_name[nn] = '\0';
    } else {
        snprintf(c->peer_name, sizeof(c->peer_name), "PS5");
    }

    /* SPEC §5 step 3: verify expected server static key BEFORE sending Hs3 */
    if (expected_peer_pub && !ava1_ct_eq32(ns.rs, expected_peer_pub)) {
        snprintf(err, err_sz, "PS5 identity key mismatch; re-pair required");
        goto out;
    }

    ava1_client_info_t ci;
    memset(&ci, 0, sizeof(ci));
    if (plg_random(ci.nonce_c, sizeof(ci.nonce_c)) != 0) {
        snprintf(err, err_sz, "RNG failure");
        goto out;
    }
    static const char cli_name[] = "Harmony-NG";
    ci.has_name = 1;
    ci.name = (const uint8_t *)cli_name;
    ci.name_len = sizeof(cli_name) - 1;

    ava1_w_init(&w, pl, sizeof(pl));
    if (ava1_client_info_encode(&ci, &w) != 0 ||
        ava1_noise_write(&ns, pl, w.len, noise_msg, sizeof(noise_msg), &mn) != 0) {
        snprintf(err, err_sz, "Failed building Hs3");
        goto out;
    }
    ava1_w_init(&w, wire, sizeof(wire));
    if (ava1_noise_msg_encode(noise_msg, (uint32_t)mn, &w) != 0 ||
        ava1_conn_send_frame(c, AVA1_TYPE_HS3, 0, 0, wire, w.len) != 0) {
        snprintf(err, err_sz, "Failed sending Hs3");
        goto out;
    }

    uint8_t c2s[32], s2c[32];
    if (ava1_noise_split(&ns, c2s, s2c) != 0) {
        snprintf(err, err_sz, "Noise split failed");
        goto out;
    }
    memcpy(c->h, ns.h, 64);
    ava1_control_key(c2s, c->send_key);
    ava1_control_key(s2c, c->recv_key);
    crypto_wipe(c2s, sizeof(c2s));
    crypto_wipe(s2c, sizeof(s2c));
    c->keyed = 1;

    if (ava1_conn_recv_frame(c, &type, &flags, &ch, rx_buf, 8192, &rx_len, 4000) != 0) {
        snprintf(err, err_sz, "No Welcome response from PS5");
        goto out;
    }
    if (type == AVA1_TYPE_ERROR) {
        ava1_format_error_frame(rx_buf, rx_len, err, err_sz);
        goto out;
    }
    ava1_welcome_t wel;
    if (type != AVA1_TYPE_WELCOME || ava1_welcome_decode(rx_buf, rx_len, &wel) != 0) {
        snprintf(err, err_sz, "Invalid Welcome frame from PS5");
        goto out;
    }
    uint8_t commit_chk[32];
    ava1_pair_commit(wel.nonce_s, commit_chk);
    if (!ava1_ct_eq32(commit_chk, si.pair_commit)) {
        snprintf(err, err_sz, "Welcome pair_commit mismatch");
        goto out;
    }
    c->knows_you = wel.knows_you;
    c->paired = (wel.knows_you != 0);
    c->last_rx_ms = plg_mono_ms();
    c->last_ping_ms = c->last_rx_ms;
    c->last_cmd_ms = c->last_rx_ms;
    ret = 0;

out:
    ava1_noise_wipe(&ns);
    crypto_wipe(pl, sizeof(pl));
    crypto_wipe(noise_msg, sizeof(noise_msg));
    free(rx_buf);
    if (ret != 0) ava1_conn_close(c);
    return ret;
}

/* -------------------------------------------------------------------------
 * CPace 6-digit PIN Pairing (SPEC.md §4.6, §5.5)
 * ------------------------------------------------------------------------- */
PLG_FN int ava1_conn_pair_cpace(ava1_conn_t *c, uint32_t code, char *err, size_t err_sz) {
    if (c->fd < 0 || !c->keyed) {
        snprintf(err, err_sz, "Pairing session not connected");
        return -1;
    }
    uint8_t g[32], x[32], y_cli[32], k[32], mac_cli[32], mac_srv[32];
    ava1_cpace_generator(c->h, code, g);
    if (plg_random(x, sizeof(x)) != 0 || ava1_cpace_public(x, g, y_cli) != 0) {
        crypto_wipe(x, sizeof(x));
        snprintf(err, err_sz, "CPace key generation failed");
        return -1;
    }

    uint32_t ch = c->next_ch++;
    uint8_t wire[128], rx[512];
    ava1_w_t w;
    ava1_pair_pake_t pc;
    memcpy(pc.y, y_cli, 32);
    ava1_w_init(&w, wire, sizeof(wire));
    if (ava1_pair_pake_encode(&pc, &w) != 0 ||
        ava1_conn_send_frame(c, AVA1_TYPE_PAIR_PAKE_CLIENT, 0, ch, wire, w.len) != 0) {
        crypto_wipe(x, sizeof(x));
        snprintf(err, err_sz, "Failed sending PairPakeClient");
        return -1;
    }

    uint8_t type = 0, flags = 0;
    uint32_t rch = 0;
    size_t rlen = 0;
    if (ava1_conn_recv_frame(c, &type, &flags, &rch, rx, sizeof(rx), &rlen, 4000) != 0) {
        crypto_wipe(x, sizeof(x));
        snprintf(err, err_sz, "No PairPakeServer response from PS5");
        return -1;
    }
    if (type == AVA1_TYPE_ERROR) {
        crypto_wipe(x, sizeof(x));
        ava1_format_error_frame(rx, rlen, err, err_sz);
        return -1;
    }
    ava1_pair_pake_t ps;
    if (type != AVA1_TYPE_PAIR_PAKE_SERVER || ava1_pair_pake_decode(rx, rlen, &ps) != 0 ||
        ava1_cpace_key(c->h, x, ps.y, y_cli, ps.y, k) != 0) {
        crypto_wipe(x, sizeof(x));
        snprintf(err, err_sz, "Invalid PairPakeServer response");
        return -1;
    }
    crypto_wipe(x, sizeof(x));

    ava1_cpace_mac(k, 0, c->h, mac_cli);
    ava1_cpace_mac(k, 1, c->h, mac_srv);
    crypto_wipe(k, sizeof(k));

    ava1_pair_confirm_t cf;
    memcpy(cf.mac, mac_cli, 32);
    ava1_w_init(&w, wire, sizeof(wire));
    if (ava1_pair_confirm_encode(&cf, &w) != 0 ||
        ava1_conn_send_frame(c, AVA1_TYPE_PAIR_CONFIRM, 0, ch, wire, w.len) != 0) {
        snprintf(err, err_sz, "Failed sending PairConfirm");
        return -1;
    }

    if (ava1_conn_recv_frame(c, &type, &flags, &rch, rx, sizeof(rx), &rlen, 4000) != 0) {
        snprintf(err, err_sz, "No PairResult response from PS5");
        return -1;
    }
    if (type == AVA1_TYPE_ERROR) {
        ava1_format_error_frame(rx, rlen, err, err_sz);
        return -1;
    }
    ava1_pair_result_t res;
    if (type != AVA1_TYPE_PAIR_RESULT || ava1_pair_result_decode(rx, rlen, &res) != 0) {
        snprintf(err, err_sz, "Invalid PairResult frame");
        return -1;
    }
    if (res.accepted != 1 || !ava1_ct_eq32(res.mac, mac_srv)) {
        snprintf(err, err_sz, "Invalid pairing code or PS5 rejected pairing");
        return -1;
    }
    c->paired = 1;
    c->last_cmd_ms = plg_mono_ms();
    return 0;
}

/* -------------------------------------------------------------------------
 * Encrypted RPC calls (RpcRequest / RpcResponse)
 * ------------------------------------------------------------------------- */
PLG_FN int ava1_conn_rpc_raw(ava1_conn_t *c, uint16_t method, const uint8_t *req_body, size_t req_len,
                             uint8_t *resp_buf, size_t resp_cap, size_t *resp_len,
                             char *err, size_t err_sz) {
    if (c->fd < 0 || !c->keyed || !c->paired) {
        snprintf(err, err_sz, "AVA1 session not connected/paired");
        return -1;
    }
    if (req_len > AVA1_RPC_REQ_MAX) {
        snprintf(err, err_sz, "RPC request too large");
        return -1;
    }
    size_t cap = req_len + 16;
    uint8_t stack_req[2048];
    uint8_t *pkt = cap <= sizeof(stack_req) ? stack_req : (uint8_t *)malloc(cap);
    if (!pkt) {
        snprintf(err, err_sz, "Out of memory");
        return -1;
    }
    uint32_t ch = c->next_ch++;
    if (ch == 0) ch = c->next_ch++;
    ava1_w_t w;
    ava1_rpc_request_t q = { method, req_body, (uint32_t)req_len };
    ava1_w_init(&w, pkt, cap);
    int enc_err = ava1_rpc_request_encode(&q, &w);
    int send_rc = enc_err == 0 ? ava1_conn_send_frame(c, AVA1_TYPE_RPC_REQUEST, 0, ch, pkt, w.len) : -1;
    if (pkt != stack_req) free(pkt);
    if (send_rc != 0) {
        snprintf(err, err_sz, "Failed sending RPC request (method %u)", (unsigned)method);
        return -1;
    }

    uint8_t *rx = (uint8_t *)malloc(AVA1_CTRL_MAX);
    if (!rx) {
        snprintf(err, err_sz, "Out of memory");
        return -1;
    }
    int ret = -1;
    uint64_t deadline = plg_mono_ms() + (uint64_t)AVA1_RPC_TIMEOUT_MS;
    for (;;) {
        uint64_t now = plg_mono_ms();
        if (now >= deadline) {
            snprintf(err, err_sz, "Timed out waiting for RPC method %u", (unsigned)method);
            break;
        }
        uint8_t type = 0, flags = 0;
        uint32_t rch = 0;
        size_t rlen = 0;
        int rrc = ava1_conn_recv_frame(c, &type, &flags, &rch, rx, AVA1_CTRL_MAX, &rlen,
                                       (int)(deadline - now));
        if (rrc != 0) {
            snprintf(err, err_sz, "Connection closed or failed waiting for RPC method %u (%d)",
                     (unsigned)method, rrc);
            ava1_conn_close(c);
            break;
        }
        if (type == AVA1_TYPE_ERROR) {
            ava1_format_error_frame(rx, rlen, err, err_sz);
            break;
        }
        if (type == AVA1_TYPE_BYE) {
            snprintf(err, err_sz, "PS5 closed session (Bye)");
            break;
        }
        if (type != AVA1_TYPE_RPC_RESPONSE) {
            if (flags & AVA1_FLAG_IGNORABLE) continue;
            continue;
        }
        if (rch != ch) continue;

        ava1_rpc_response_t resp;
        if (ava1_rpc_response_decode(rx, rlen, &resp) != 0) {
            snprintf(err, err_sz, "Malformed RpcResponse for method %u", (unsigned)method);
            break;
        }
        if (resp.status != AVA1_STATUS_OK) {
            size_t n = resp.body_len < err_sz - 1 ? resp.body_len : err_sz - 1;
            if (n > 0 && resp.body) {
                memcpy(err, resp.body, n);
                err[n] = '\0';
            } else {
                snprintf(err, err_sz, "RPC method %u failed (status %u)",
                         (unsigned)method, (unsigned)resp.status);
            }
            break;
        }
        if (resp.body_len > resp_cap) {
            snprintf(err, err_sz, "RPC reply exceeds buffer (%u bytes)", (unsigned)resp.body_len);
            break;
        }
        if (resp_buf && resp.body_len > 0) memcpy(resp_buf, resp.body, resp.body_len);
        if (resp_len) *resp_len = resp.body_len;
        c->last_cmd_ms = plg_mono_ms();
        ret = 0;
        break;
    }
    free(rx);
    return ret;
}

/* MgmtText RPC helper: encodes req_json (or empty when NULL) as MgmtText and decodes
 * MgmtText reply into resp_text (NUL-terminated). Sets *more_out if non-NULL. */
PLG_FN int ava1_conn_rpc_text(ava1_conn_t *c, uint16_t method, const char *req_json,
                              char *resp_text, size_t resp_cap, size_t *resp_len_out,
                              int *more_out, char *err, size_t err_sz) {
    if (more_out) *more_out = 0;
    if (resp_len_out) *resp_len_out = 0;
    if (resp_text && resp_cap) resp_text[0] = '\0';

    size_t jlen = req_json ? strlen(req_json) : 0;
    size_t req_cap = jlen + 16;
    uint8_t stack_req[2048];
    uint8_t *req_buf = req_cap <= sizeof(stack_req) ? stack_req : (uint8_t *)malloc(req_cap);
    uint8_t *raw_resp = (uint8_t *)malloc(AVA1_CTRL_MAX);
    if (!req_buf || !raw_resp) {
        if (req_buf && req_buf != stack_req) free(req_buf);
        free(raw_resp);
        snprintf(err, err_sz, "Out of memory");
        return -1;
    }

    size_t wlen = 0;
    if (req_json) {
        ava1_mgmt_text_t mt;
        memset(&mt, 0, sizeof(mt));
        mt.body = (const uint8_t *)req_json;
        mt.body_len = (uint32_t)jlen;
        ava1_w_t w;
        ava1_w_init(&w, req_buf, req_cap);
        if (ava1_mgmt_text_encode(&mt, &w) != 0) {
            if (req_buf != stack_req) free(req_buf);
            free(raw_resp);
            snprintf(err, err_sz, "Failed encoding MgmtText request");
            return -1;
        }
        wlen = w.len;
    }

    size_t raw_len = 0;
    int rc = ava1_conn_rpc_raw(c, method, wlen ? req_buf : NULL, wlen,
                               raw_resp, AVA1_CTRL_MAX, &raw_len, err, err_sz);
    if (req_buf != stack_req) free(req_buf);
    if (rc != 0) {
        free(raw_resp);
        return -1;
    }

    if (raw_len == 0) {
        free(raw_resp);
        return 0;
    }

    ava1_mgmt_text_t reply;
    if (ava1_mgmt_text_decode(raw_resp, raw_len, &reply) != 0) {
        free(raw_resp);
        snprintf(err, err_sz, "Malformed MgmtText reply");
        return -1;
    }
    if (more_out && reply.has_more) *more_out = reply.more ? 1 : 0;
    if (resp_text && resp_cap > 0) {
        size_t copy = reply.body_len < resp_cap - 1 ? reply.body_len : resp_cap - 1;
        if (copy > 0 && reply.body) memcpy(resp_text, reply.body, copy);
        resp_text[copy] = '\0';
        if (resp_len_out) *resp_len_out = copy;
    }
    free(raw_resp);
    return 0;
}

/* Checks incoming socket bytes during idle poll() so Ping is answered immediately and
 * broken/closed connections are detected promptly. Returns 0 ok, -1 disconnected. */
PLG_FN int ava1_conn_poll_rx(ava1_conn_t *c) {
    if (c->fd < 0) return -1;
    uint8_t *rx = (uint8_t *)malloc(AVA1_CTRL_MAX);
    if (!rx) return -1;
    for (;;) {
        struct pollfd pfd = { .fd = c->fd, .events = POLLIN };
        if (poll(&pfd, 1, 0) <= 0) break;
        uint8_t type = 0, flags = 0;
        uint32_t ch = 0;
        size_t len = 0;
        int rc = ava1_conn_recv_frame(c, &type, &flags, &ch, rx, AVA1_CTRL_MAX, &len, 25);
        if (rc == 0) {
            if (type == AVA1_TYPE_BYE || type == AVA1_TYPE_ERROR) {
                free(rx);
                return -1;
            }
            continue;
        }
        if (rc == AVA1_E_TIMEOUT) break;
        free(rx);
        return -1;
    }
    free(rx);
    return 0;
}

#endif
