/* PS5 Remote Play LAN registration (pairing) & persistent credential store.
 *
 * Protocol specification attributed to:
 * - reactor (https://gitlab.com/psreactor/core, AGPL-3.0)
 * - chiaki / chiaki-ng (https://github.com/streetpea/chiaki-ng, AGPL-3.0)
 * Independent C implementation on BearSSL (libbearssl.so.0); no upstream code copied. */
#ifndef PS5_REGIST_H
#define PS5_REGIST_H

#include "ps5_proto.h"

#ifndef PS5_REGIST_SETTLE_MS
#define PS5_REGIST_SETTLE_MS 100
#endif

#define PS5_PLUGIN_ID "ps5-remote"
#define PS5_CLIENT_TYPE_STR "dabfa2ec873de5839bee8d3f4c0239c4282c07c25c6077a2931afcf0adc0d34f"

typedef struct {
    int valid;
    char regist_key[17];   /* 1..16 printable ASCII */
    char morning_hex[33];  /* 32 lowercase hex chars */
    uint8_t morning[16];
    char login_pin[8];     /* optional 4 ASCII digits */
    char nickname[64];
} ps5_creds_t;

/* =========================================================================
 * Shared String, HTTP & Socket Helpers
 * ========================================================================= */
PLG_FN int ps5_ascii_tolower(int c) {
    return (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c;
}

PLG_FN int ps5_strncasecmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int ca = ps5_ascii_tolower((unsigned char)a[i]);
        int cb = ps5_ascii_tolower((unsigned char)b[i]);
        if (ca != cb) return ca - cb;
        if (ca == 0) return 0;
    }
    return 0;
}

PLG_FN int ps5_strcasecmp(const char *a, const char *b) {
    while (*a || *b) {
        int ca = ps5_ascii_tolower((unsigned char)*a);
        int cb = ps5_ascii_tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return 0;
}

/* Parse "Key: Value\r\n..." header block (case-insensitive key). */
PLG_FN int ps5_http_header(const char *hdrs, const char *name, char *out, size_t out_sz) {
    if (!hdrs || !name || !out || out_sz == 0) return -1;
    out[0] = '\0';
    size_t nlen = strlen(name);
    const char *p = hdrs;
    while (*p) {
        const char *eol = strpbrk(p, "\r\n");
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        if (llen > nlen + 1 && ps5_strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            const char *lend = p + llen;
            while (v < lend && (*v == ' ' || *v == '\t')) v++;
            while (lend > v && (lend[-1] == ' ' || lend[-1] == '\t')) lend--;
            size_t cp = (size_t)(lend - v);
            if (cp >= out_sz) cp = out_sz - 1;
            memcpy(out, v, cp);
            out[cp] = '\0';
            return 0;
        }
        if (!eol) break;
        p = eol;
        while (*p == '\r' || *p == '\n') p++;
    }
    return -1;
}

PLG_FN void ps5_local_ipv4(const char *host, int port, char *out, size_t out_sz) {
    snprintf(out, out_sz, "127.0.0.1");
    struct in_addr dst;
    if (plg_resolve_ipv4(host, &dst) != 0) return;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr = dst;
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0) {
        struct sockaddr_in local;
        socklen_t llen = sizeof(local);
        if (getsockname(fd, (struct sockaddr *)&local, &llen) == 0) {
            if (!inet_ntop(AF_INET, &local.sin_addr, out, (socklen_t)out_sz)) {
                snprintf(out, out_sz, "127.0.0.1");
            }
        }
    }
    close(fd);
}

/* Read an HTTP response up to EOF or headers + Content-Length.
 * Returns total bytes read, sets *hdr_end_out to offset right after "\r\n\r\n", or -1. */
PLG_FN int ps5_http_read_response(int fd, uint8_t *buf, size_t buf_sz, int timeout_ms,
                                  int *status_out, size_t *hdr_end_out, size_t *body_len_out) {
    size_t used = 0;
    size_t hdr_end = 0;
    long content_len = -1;
    int have_hdrs = 0;
    uint64_t deadline = plg_mono_ms() + (uint64_t)timeout_ms;

    while (used + 1 < buf_sz) {
        if (have_hdrs && content_len >= 0 && used >= hdr_end + (size_t)content_len) break;
        int64_t rem = (int64_t)(deadline - plg_mono_ms());
        if (rem <= 0) break;

        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)(rem > 500 ? 500 : rem));
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) continue;

        ssize_t n = recv(fd, buf + used, buf_sz - 1 - used, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
        if (n == 0) break;
        used += (size_t)n;
        buf[used] = '\0';

        if (!have_hdrs) {
            char *sep = strstr((char *)buf, "\r\n\r\n");
            if (sep) {
                have_hdrs = 1;
                hdr_end = (size_t)(sep - (char *)buf) + 4;
                char cl_str[32];
                *sep = '\0';
                if (ps5_http_header((const char *)buf, "Content-Length", cl_str, sizeof(cl_str)) == 0) {
                    content_len = strtol(cl_str, NULL, 10);
                    if (content_len < 0) content_len = 0;
                }
                *sep = '\r';
            }
        }
    }

    if (!have_hdrs) return -1;
    int status = 0;
    if (strncmp((const char *)buf, "HTTP/", 5) == 0) {
        const char *sp = strchr((const char *)buf, ' ');
        if (sp) status = (int)strtol(sp + 1, NULL, 10);
    }
    if (status <= 0) return -1;

    size_t body_len = used > hdr_end ? used - hdr_end : 0;
    if (content_len >= 0 && body_len > (size_t)content_len) body_len = (size_t)content_len;
    *status_out = status;
    *hdr_end_out = hdr_end;
    *body_len_out = body_len;
    return (int)used;
}

/* =========================================================================
 * Credential Validation & Persistent Storage
 * ========================================================================= */
PLG_FN void ps5_sanitize_host(const char *host, char *out, size_t sz) {
    if (!out || sz == 0) return;
    size_t j = 0;
    if (!host || !host[0]) {
        snprintf(out, sz, "default");
        return;
    }
    for (size_t i = 0; host[i] && j + 1 < sz; i++) {
        char c = host[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        out[j++] = ok ? c : '_';
    }
    out[j] = '\0';
}

PLG_FN int ps5_valid_login_pin(const char *pin) {
    if (!pin || strlen(pin) != 4) return 0;
    for (int i = 0; i < 4; i++) {
        if (pin[i] < '0' || pin[i] > '9') return 0;
    }
    return 1;
}

PLG_FN int ps5_parse_creds_values(const char *regist_key, const char *morning_hex,
                                  const char *login_pin, ps5_creds_t *out,
                                  char *err, size_t err_sz) {
    memset(out, 0, sizeof(*out));
    if (!regist_key) {
        if (err) snprintf(err, err_sz, "Missing regist_key");
        return -1;
    }
    while (*regist_key == ' ' || *regist_key == '\t') regist_key++;
    size_t rlen = strlen(regist_key);
    while (rlen > 0 && (regist_key[rlen - 1] == ' ' || regist_key[rlen - 1] == '\t' ||
                        regist_key[rlen - 1] == '\r' || regist_key[rlen - 1] == '\n')) rlen--;
    if (rlen == 0 || rlen > 16) {
        if (err) snprintf(err, err_sz, "regist_key must be 1-16 characters");
        return -1;
    }
    for (size_t i = 0; i < rlen; i++) {
        unsigned char c = (unsigned char)regist_key[i];
        if (c < 0x21 || c > 0x7e || c == '"' || c == '\\') {
            if (err) snprintf(err, err_sz, "regist_key contains invalid characters");
            return -1;
        }
    }
    memcpy(out->regist_key, regist_key, rlen);
    out->regist_key[rlen] = '\0';

    if (!morning_hex) {
        if (err) snprintf(err, err_sz, "Missing morning key");
        return -1;
    }
    while (*morning_hex == ' ' || *morning_hex == '\t') morning_hex++;
    size_t mlen = strlen(morning_hex);
    while (mlen > 0 && (morning_hex[mlen - 1] == ' ' || morning_hex[mlen - 1] == '\t' ||
                        morning_hex[mlen - 1] == '\r' || morning_hex[mlen - 1] == '\n')) mlen--;
    if (mlen != 32) {
        if (err) snprintf(err, err_sz, "morning must be 32 hex characters");
        return -1;
    }
    char m_clean[33];
    for (size_t i = 0; i < 32; i++) {
        if (plg_hex_nibble(morning_hex[i]) < 0) {
            if (err) snprintf(err, err_sz, "morning must be hexadecimal");
            return -1;
        }
        m_clean[i] = (char)ps5_ascii_tolower((unsigned char)morning_hex[i]);
    }
    m_clean[32] = '\0';
    memcpy(out->morning_hex, m_clean, 33);
    if (ps5_hex_decode(m_clean, out->morning, sizeof(out->morning), NULL) != 0) {
        if (err) snprintf(err, err_sz, "Invalid morning hex");
        return -1;
    }

    if (login_pin && login_pin[0]) {
        if (!ps5_valid_login_pin(login_pin)) {
            if (err) snprintf(err, err_sz, "login_pin must be 4 digits");
            return -1;
        }
        snprintf(out->login_pin, sizeof(out->login_pin), "%s", login_pin);
    }
    out->valid = 1;
    return 0;
}

PLG_FN void ps5_cred_path(const char *host, char *out, size_t sz) {
    char safe[128];
    ps5_sanitize_host(host, safe, sizeof(safe));
    const char *dir = plg_data_dir(PS5_PLUGIN_ID);
    int n = snprintf(out, sz, "%s/cred-%s.json", dir, safe);
    if (n < 0 || (size_t)n >= sz) out[0] = '\0';
}

PLG_FN void ps5_acct_path(const char *host, char *out, size_t sz) {
    char safe[128];
    ps5_sanitize_host(host, safe, sizeof(safe));
    const char *dir = plg_data_dir(PS5_PLUGIN_ID);
    int n = snprintf(out, sz, "%s/acct-%s.txt", dir, safe);
    if (n < 0 || (size_t)n >= sz) out[0] = '\0';
}

PLG_FN int ps5_load_creds(const char *host, ps5_creds_t *out) {
    memset(out, 0, sizeof(*out));
    char path[256], buf[1024];
    ps5_cred_path(host, path, sizeof(path));
    if (plg_read_file(path, buf, sizeof(buf)) <= 0) return -1;

    char rk[32] = "", morning[48] = "", pin[16] = "", nick[64] = "";
    plg_json_str(buf, "regist_key", rk, sizeof(rk));
    plg_json_str(buf, "morning", morning, sizeof(morning));
    plg_json_str(buf, "login_pin", pin, sizeof(pin));
    plg_json_str(buf, "nickname", nick, sizeof(nick));
    if (ps5_parse_creds_values(rk, morning, pin, out, NULL, 0) != 0) return -1;
    snprintf(out->nickname, sizeof(out->nickname), "%s", nick);
    return 0;
}

PLG_FN int ps5_save_creds(const char *host, const ps5_creds_t *c) {
    if (!c || !c->valid) return -1;
    char path[256], nick_esc[140], json[512];
    ps5_cred_path(host, path, sizeof(path));
    plg_json_escape(c->nickname, nick_esc, sizeof(nick_esc));
    if (c->login_pin[0]) {
        snprintf(json, sizeof(json),
                 "{\"regist_key\":\"%s\",\"morning\":\"%s\",\"login_pin\":\"%s\",\"nickname\":\"%s\"}\n",
                 c->regist_key, c->morning_hex, c->login_pin, nick_esc);
    } else {
        snprintf(json, sizeof(json),
                 "{\"regist_key\":\"%s\",\"morning\":\"%s\",\"nickname\":\"%s\"}\n",
                 c->regist_key, c->morning_hex, nick_esc);
    }
    return plg_write_file(path, json, 0600);
}

PLG_FN int ps5_load_account_id(const char *host, char *out, size_t sz) {
    char path[256];
    ps5_acct_path(host, path, sizeof(path));
    int n = plg_read_file(path, out, sz);
    if (n <= 0) return -1;
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\r' || out[len - 1] == '\n' || out[len - 1] == ' ')) {
        out[--len] = '\0';
    }
    return len > 0 ? 0 : -1;
}

PLG_FN int ps5_save_account_id(const char *host, const char *acct) {
    if (!acct || !acct[0]) return -1;
    char path[256], line[80];
    ps5_acct_path(host, path, sizeof(path));
    if (!path[0]) return -1;
    snprintf(line, sizeof(line), "%s\n", acct);
    return plg_write_file(path, line, 0600);
}

PLG_FN void ps5_copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t len = strlen(src);
    if (len >= dst_sz) len = dst_sz - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

PLG_FN void ps5_json_skip_ws(const char **p) {
    while (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n') (*p)++;
}

PLG_FN int ps5_json_read_str(const char **p, char *out, size_t out_sz) {
    ps5_json_skip_ws(p);
    if (**p != '"') return -1;
    (*p)++;
    size_t i = 0;
    while (**p && **p != '"') {
        char c = *(*p)++;
        if (c == '\\' && **p) {
            char esc = *(*p)++;
            switch (esc) {
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                default: c = esc; break;
            }
        }
        if (out && i + 1 < out_sz) out[i++] = c;
    }
    if (out && out_sz > 0) out[i] = '\0';
    if (**p != '"') return -1;
    (*p)++;
    return 0;
}

/* Look up account_id for a ps5-remote device matching `host` in Hub devices.json.
 * Hub's /api/plugins/pair does not forward device config fields in pair datagrams,
 * so reading devices.json keeps pairing in sync when account_id is configured or fixed. */
PLG_FN int ps5_lookup_hub_account_id(const char *host, char *out, size_t out_sz) {
    if (!host || !host[0] || !out || out_sz == 0) return -1;
    out[0] = '\0';
    const char *env_path = getenv("HARMONY_DEVICES_FILE");
    const char *path = (env_path && env_path[0]) ? env_path : "/data/harmony/config/devices.json";
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
    long fsz = ftell(fp);
    if (fsz <= 0 || fsz > 1024 * 1024 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return -1;
    }
    char *json = (char *)malloc((size_t)fsz + 1);
    if (!json) { fclose(fp); return -1; }
    size_t nread = fread(json, 1, (size_t)fsz, fp);
    fclose(fp);
    json[nread] = '\0';

    typedef struct {
        int is_ps5;
        int is_config;
        int expect_val;
        char key[32];
        char host[64];
        char acct[96];
    } ps5_jframe_t;

    ps5_jframe_t stk[10];
    int sp = -1;
    int overflow_depth = 0;
    const char *p = json;
    int found = -1;

    while (*p) {
        ps5_json_skip_ws(&p);
        char c = *p;
        if (!c) break;
        if (overflow_depth > 0) {
            if (c == '"') {
                if (ps5_json_read_str(&p, NULL, 0) != 0) break;
            } else {
                if (c == '{') overflow_depth++;
                else if (c == '}') overflow_depth--;
                p++;
            }
            continue;
        }
        if (c == '{') {
            int in_cfg = (sp >= 0 && stk[sp].expect_val && strcmp(stk[sp].key, "config") == 0);
            if (sp >= 0) stk[sp].expect_val = 0;
            if (sp + 1 < 10) {
                sp++;
                memset(&stk[sp], 0, sizeof(stk[sp]));
                stk[sp].is_config = in_cfg;
            } else {
                overflow_depth = 1;
            }
            p++;
        } else if (c == '}') {
            if (sp >= 0) {
                if (stk[sp].is_config && sp > 0) {
                    if (stk[sp].host[0]) ps5_copy_str(stk[sp - 1].host, sizeof(stk[sp - 1].host), stk[sp].host);
                    if (stk[sp].acct[0]) ps5_copy_str(stk[sp - 1].acct, sizeof(stk[sp - 1].acct), stk[sp].acct);
                } else if (stk[sp].is_ps5 && stk[sp].host[0] && stk[sp].acct[0] &&
                           ps5_strcasecmp(stk[sp].host, host) == 0) {
                    ps5_copy_str(out, out_sz, stk[sp].acct);
                    found = 0;
                    break;
                }
                sp--;
            }
            p++;
        } else if (c == '"') {
            char str[128];
            if (ps5_json_read_str(&p, str, sizeof(str)) != 0) break;
            ps5_json_skip_ws(&p);
            if (*p == ':') {
                p++;
                if (sp >= 0) {
                    ps5_copy_str(stk[sp].key, sizeof(stk[sp].key), str);
                    stk[sp].expect_val = 1;
                }
            } else if (sp >= 0 && stk[sp].expect_val) {
                if (strcmp(stk[sp].key, "plugin") == 0 && strcmp(str, PS5_PLUGIN_ID) == 0) {
                    stk[sp].is_ps5 = 1;
                } else if (strcmp(stk[sp].key, "type") == 0 && strcmp(str, "plugin:" PS5_PLUGIN_ID) == 0) {
                    stk[sp].is_ps5 = 1;
                } else if (stk[sp].is_config && strcmp(stk[sp].key, "host") == 0) {
                    ps5_copy_str(stk[sp].host, sizeof(stk[sp].host), str);
                } else if (stk[sp].is_config && strcmp(stk[sp].key, "account_id") == 0) {
                    ps5_copy_str(stk[sp].acct, sizeof(stk[sp].acct), str);
                }
                stk[sp].expect_val = 0;
            }
        } else {
            if (c != '[' && c != ']' && c != ',' && sp >= 0 && stk[sp].expect_val) {
                /* Primitive JSON token (number, bool, null) ends key:value expectation */
                while (*p && *p != ',' && *p != '}' && *p != ']' &&
                       *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
                stk[sp].expect_val = 0;
            } else {
                if (c == ']' && sp >= 0) stk[sp].expect_val = 0;
                p++;
            }
        }
    }

    free(json);
    return found;
}

/* =========================================================================
 * LAN Pairing (UDP 9295 SRC3/RES3 + TCP 9295 /sie/ps5/rp/sess/rgst)
 * ========================================================================= */
PLG_FN int ps5_search_regist(const char *host, int port, int timeout_ms) {
    struct in_addr dst;
    if (plg_resolve_ipv4(host, &dst) != 0) return -1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr = dst;
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
        close(fd);
        return -1;
    }

    static const uint8_t probe[5] = {'S', 'R', 'C', '3', 0};
    uint64_t deadline = plg_mono_ms() + (uint64_t)timeout_ms;
    uint64_t next_send = 0;

    while (1) {
        uint64_t now = plg_mono_ms();
        if (now >= deadline) break;
        if (now >= next_send) {
            if (send(fd, probe, sizeof(probe), 0) < 0) {
                close(fd);
                return -1;
            }
            next_send = now + 500;
        }
        int64_t rem = (int64_t)(deadline - now);
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int wait_ms = rem > 300 ? 300 : (int)rem;
        int pr = poll(&pfd, 1, wait_ms);
        if (pr == 1) {
            if (pfd.revents & (POLLERR | POLLHUP)) {
                close(fd);
                return -1;
            }
            if (pfd.revents & POLLIN) {
                char rbuf[256];
                ssize_t n = recv(fd, rbuf, sizeof(rbuf), 0);
                if (n < 0) {
                    close(fd);
                    return -1;
                }
                if (n >= 4 && memcmp(rbuf, "RES3", 4) == 0) {
                    close(fd);
                    return 0;
                }
            }
        }
    }
    close(fd);
    return -1;
}

PLG_FN int ps5_map_app_reason(const char *reason, char *err, size_t err_sz) {
    if (!reason || !reason[0]) return 0;
    const char *r = (reason[0] == '0' && (reason[1] == 'x' || reason[1] == 'X')) ? reason + 2 : reason;
    if (ps5_strcasecmp(r, "80108b09") == 0) {
        snprintf(err, err_sz, "Invalid or expired PS5 Link Device PIN (0x80108b09)");
    } else if (ps5_strcasecmp(r, "80108b02") == 0) {
        snprintf(err, err_sz, "Invalid PSN Account ID for this PS5 profile (0x80108b02)");
    } else if (ps5_strcasecmp(r, "80108b11") == 0) {
        snprintf(err, err_sz, "Remote Play protocol version mismatch (0x80108b11)");
    } else if (ps5_strcasecmp(r, "80108b10") == 0) {
        snprintf(err, err_sz, "Another Remote Play session is already active (0x80108b10)");
    } else if (ps5_strcasecmp(r, "80108b15") == 0) {
        snprintf(err, err_sz, "PS5 Remote Play service temporarily unavailable (0x80108b15)");
    } else if (ps5_strcasecmp(r, "80108bff") == 0) {
        snprintf(err, err_sz, "PS5 pairing mode not active or malformed request (0x80108bff)");
    } else {
        snprintf(err, err_sz, "PS5 refused request (reason %s)", reason);
    }
    return 1;
}

PLG_FN int ps5_register_console(const char *host, int port, const uint8_t account_id[8],
                                uint32_t pin, int timeout_ms, ps5_creds_t *out,
                                char *err, size_t err_sz) {
    memset(out, 0, sizeof(*out));
    int search_ms = timeout_ms < 1200 ? timeout_ms : 1200;
    /* Stock Link Device responds to UDP SRC3 with RES3; Onion HEN / direct IP
     * exposes TCP /sie/ps5/rp/sess/rgst without binding UDP 9295, so continue
     * directly to TCP if UDP search fails or gets ECONNREFUSED. */
    if (ps5_search_regist(host, port, search_ms) == 0) {
        if (PS5_REGIST_SETTLE_MS > 0) usleep((useconds_t)PS5_REGIST_SETTLE_MS * 1000);
    }

    uint8_t payload[640];
    if (plg_random(payload, 0x1e0) != 0) {
        memset(payload, 'A', 0x1e0);
    }
    size_t key_0_off = (size_t)(payload[0x18D] & 0x1F);
    size_t key_1_off = (size_t)(payload[0] >> 3);

    uint8_t ambassador[16], aeropause[16];
    if (plg_random(ambassador, sizeof(ambassador)) != 0) {
        memset(ambassador, 0x42, sizeof(ambassador));
    }
    ps5_rpcrypt_t rc;
    ps5_rpcrypt_init_regist(&rc, ambassador, key_0_off, pin);
    ps5_rpcrypt_aeropause(key_1_off, aeropause, rc.ambassador);
    memcpy(payload + 0xc7, aeropause + 8, 8);
    memcpy(payload + 0x191, aeropause, 8);

    char acct_b64[24];
    plg_base64(account_id, 8, acct_b64, sizeof(acct_b64));
    char inner[160];
    int inner_len = snprintf(inner, sizeof(inner),
                             "Client-Type: %s\r\nNp-AccountId: %s\r\n",
                             PS5_CLIENT_TYPE_STR, acct_b64);
    if (inner_len <= 0 || 0x1e0 + (size_t)inner_len > sizeof(payload)) {
        snprintf(err, err_sz, "Internal registration payload overflow");
        return -1;
    }
    ps5_rpcrypt_crypt(&rc, 0, (const uint8_t *)inner, payload + 0x1e0, (size_t)inner_len, 1);
    size_t payload_len = 0x1e0 + (size_t)inner_len;

    char local_ip[64];
    ps5_local_ipv4(host, port, local_ip, sizeof(local_ip));

    int fd = plg_tcp_connect(host, port, 3000);
    if (fd < 0) {
        snprintf(err, err_sz, "Cannot connect to PS5 pairing port %d TCP", port);
        return -1;
    }

    char hdr[384];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "POST /sie/ps5/rp/sess/rgst HTTP/1.1\r\n"
                        "HOST: %s\r\n"
                        "User-Agent: remoteplay Windows\r\n"
                        "Connection: close\r\n"
                        "Content-Length: %zu\r\n"
                        "RP-Version: 1.0\r\n\r\n",
                        local_ip, payload_len);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr) ||
        plg_send_all(fd, hdr, (size_t)hlen) != 0 ||
        plg_send_all(fd, payload, payload_len) != 0) {
        close(fd);
        snprintf(err, err_sz, "Failed sending registration request");
        return -1;
    }

    uint8_t resp[4096];
    int status = 0;
    size_t hdr_end = 0, body_len = 0;
    int rlen = ps5_http_read_response(fd, resp, sizeof(resp), timeout_ms, &status, &hdr_end, &body_len);
    close(fd);
    if (rlen < 0) {
        snprintf(err, err_sz, "Timed out reading pairing response from PS5");
        return -1;
    }

    if (hdr_end < sizeof(resp)) resp[hdr_end - 1] = '\0';
    if (status != 200) {
        char reason[32] = "";
        ps5_http_header((const char *)resp, "RP-Application-Reason", reason, sizeof(reason));
        if (!ps5_map_app_reason(reason, err, err_sz)) {
            snprintf(err, err_sz, "PS5 rejected registration (HTTP %d)", status);
        }
        return -1;
    }
    if (body_len == 0 || body_len >= sizeof(resp)) {
        snprintf(err, err_sz, "Empty pairing response body from PS5");
        return -1;
    }

    char plain[4096];
    ps5_rpcrypt_crypt(&rc, 0, resp + hdr_end, (uint8_t *)plain, body_len, 0);
    plain[body_len] = '\0';

    char rk_hex[64] = "", rp_key[64] = "", nick[64] = "";
    ps5_http_header(plain, "PS5-RegistKey", rk_hex, sizeof(rk_hex));
    ps5_http_header(plain, "RP-Key", rp_key, sizeof(rp_key));
    ps5_http_header(plain, "PS5-Nickname", nick, sizeof(nick));

    uint8_t rk_raw[32];
    size_t rk_raw_len = 0;
    if (!rk_hex[0] || ps5_hex_decode(rk_hex, rk_raw, sizeof(rk_raw) - 1, &rk_raw_len) != 0 || rk_raw_len == 0) {
        snprintf(err, err_sz, "Missing or malformed PS5-RegistKey in pairing response");
        return -1;
    }
    rk_raw[rk_raw_len] = '\0';
    char rk_str[17];
    size_t text_len = strlen((const char *)rk_raw);
    if (text_len == 0 || text_len > 16) {
        snprintf(err, err_sz, "Unexpected PS5-RegistKey length (%zu)", text_len);
        return -1;
    }
    memcpy(rk_str, rk_raw, text_len + 1);

    if (ps5_parse_creds_values(rk_str, rp_key, NULL, out, err, err_sz) != 0) {
        return -1;
    }
    snprintf(out->nickname, sizeof(out->nickname), "%s", nick);
    return 0;
}

#endif
