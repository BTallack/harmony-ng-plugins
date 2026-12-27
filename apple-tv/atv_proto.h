/* Companion Link wire protocol helpers for Apple TV:
 * - HAP TLV8 encoder/decoder (supports fragmented >255-byte tags)
 * - Apple OPACK binary serializer & parser (supports sized/endless containers & back-refs)
 * - Companion frame types, HidCommand table, app aliases
 * - mDNS (_companion-link._tcp.local.) ephemeral port discovery
 *
 * Protocol specification attributed to pyatv (https://pyatv.dev/documentation/, MIT License).
 * Independent C implementation; no upstream code is copied. */
#ifndef ATV_PROTO_H
#define ATV_PROTO_H

#include "plugin.h"

/* =========================================================================
 * Companion Link Frame Types & HAP TLV8 Tags
 * ========================================================================= */
#define ATV_FRAME_NOOP     0x01
#define ATV_FRAME_PS_START 0x03
#define ATV_FRAME_PS_NEXT  0x04
#define ATV_FRAME_PV_START 0x05
#define ATV_FRAME_PV_NEXT  0x06
#define ATV_FRAME_U_OPACK  0x07
#define ATV_FRAME_E_OPACK  0x08

#define TLV_METHOD         0x00
#define TLV_IDENTIFIER     0x01
#define TLV_SALT           0x02
#define TLV_PUBLIC_KEY     0x03
#define TLV_PROOF          0x04
#define TLV_ENCRYPTED_DATA 0x05
#define TLV_STATE          0x06
#define TLV_ERROR          0x07
#define TLV_RETRY_DELAY    0x08
#define TLV_CERTIFICATE    0x09
#define TLV_SIGNATURE      0x0A
#define TLV_PERMISSIONS    0x0B
#define TLV_NAME           0x11

#define COMP_MSG_EVENT     1
#define COMP_MSG_REQUEST   2
#define COMP_MSG_RESPONSE  3

#define COMP_BTN_DOWN      1
#define COMP_BTN_UP        2

/* Companion HidCommand codes. 1-17 follow pyatv; 18/19 are modified to reflect current Apple TV implementations. */
typedef enum {
    HID_UNKNOWN      = 0,
    HID_UP           = 1,
    HID_DOWN         = 2,
    HID_LEFT         = 3,
    HID_RIGHT        = 4,
    HID_MENU         = 5,
    HID_SELECT       = 6,
    HID_HOME         = 7,
    HID_VOLUME_UP    = 8,
    HID_VOLUME_DOWN  = 9,
    HID_SIRI         = 10,
    HID_SCREENSAVER  = 11,
    HID_SLEEP        = 12,
    HID_WAKE         = 13,
    HID_PLAY_PAUSE   = 14,
    HID_CHANNEL_UP   = 15,
    HID_CHANNEL_DOWN = 16,
    HID_GUIDE        = 17,
    HID_MUTE           = 18,
    HID_CONTROL_CENTER = 19
} atv_hid_cmd_t;

typedef struct {
    const char *name;
    atv_hid_cmd_t code;
} atv_cmd_map_t;

static const atv_cmd_map_t ATV_CMD_MAP[] = {
    {"Up", HID_UP},
    {"DirectionUp", HID_UP},
    {"Down", HID_DOWN},
    {"DirectionDown", HID_DOWN},
    {"Left", HID_LEFT},
    {"DirectionLeft", HID_LEFT},
    {"Right", HID_RIGHT},
    {"DirectionRight", HID_RIGHT},
    {"Select", HID_SELECT},
    {"OK", HID_SELECT},
    {"Enter", HID_SELECT},
    {"Menu", HID_MENU},
    {"Back", HID_MENU},
    {"Return", HID_MENU},
    {"Exit", HID_MENU},
    {"Home", HID_HOME},
    {"TopMenu", HID_HOME},
    {"TV", HID_HOME},
    {"VolumeUp", HID_VOLUME_UP},
    {"VolumeDown", HID_VOLUME_DOWN},
    {"Siri", HID_SIRI},
    {"Voice", HID_SIRI},
    {"Search", HID_SIRI},
    {"Screensaver", HID_SCREENSAVER},
    {"Sleep", HID_SLEEP},
    {"PowerOff", HID_SLEEP},
    {"Wake", HID_WAKE},
    {"PlayPause", HID_PLAY_PAUSE},
    {"ChannelUp", HID_CHANNEL_UP},
    {"ChannelDown", HID_CHANNEL_DOWN},
    {"Guide", HID_GUIDE},
    {"Mute", HID_MUTE},
    {"ControlCenter", HID_CONTROL_CENTER},
};

/* Media Control commands (_mcc), sent as one request each: a discrete Play and Pause (not the
 * PlayPause toggle, so an activity's Play never pauses and Stop never resumes), tracks, and SkipBy in seconds as the
 * Siri Remote's ring skips (pyatv skip_forward / skip_backward). Looked up before ATV_CMD_MAP. */
enum { MCC_PLAY = 1, MCC_PAUSE = 2, MCC_NEXT_TRACK = 3, MCC_PREVIOUS_TRACK = 4, MCC_SKIP_BY = 7 };

typedef struct {
    const char *name;
    int mcc;
    int skip_s;
} atv_media_map_t;

static const atv_media_map_t ATV_MEDIA_MAP[] = {
    {"Play", MCC_PLAY, 0},
    {"Pause", MCC_PAUSE, 0},
    {"Stop", MCC_PAUSE, 0}, /* tvOS has no Stop: Pause, never the toggle that resumes */
    {"NextTrack", MCC_NEXT_TRACK, 0},
    {"Next", MCC_NEXT_TRACK, 0},
    {"PreviousTrack", MCC_PREVIOUS_TRACK, 0},
    {"Previous", MCC_PREVIOUS_TRACK, 0},
    {"Prev", MCC_PREVIOUS_TRACK, 0},
    {"SkipForward", MCC_SKIP_BY, 10},
    {"FastForward", MCC_SKIP_BY, 10},
    {"Fwd", MCC_SKIP_BY, 10},
    {"SkipBackward", MCC_SKIP_BY, -10},
    {"Rewind", MCC_SKIP_BY, -10},
    {"Rev", MCC_SKIP_BY, -10},
    {"SkipBack", MCC_SKIP_BY, -10},
};

static const atv_media_map_t *atv_map_media(const char *cmd) {
    if (!cmd || !cmd[0]) return NULL;
    for (size_t i = 0; i < sizeof(ATV_MEDIA_MAP) / sizeof(ATV_MEDIA_MAP[0]); i++) {
        if (plg_streq(cmd, ATV_MEDIA_MAP[i].name)) return &ATV_MEDIA_MAP[i];
    }
    return NULL;
}

static atv_hid_cmd_t atv_map_command(const char *cmd) {
    if (!cmd || !cmd[0]) return HID_UNKNOWN;
    for (size_t i = 0; i < sizeof(ATV_CMD_MAP) / sizeof(ATV_CMD_MAP[0]); i++) {
        if (plg_streq(cmd, ATV_CMD_MAP[i].name)) return ATV_CMD_MAP[i].code;
    }
    return HID_UNKNOWN;
}

typedef struct {
    const char *alias;
    const char *bundle_id;
} atv_app_alias_t;

static const atv_app_alias_t ATV_APP_ALIASES[] = {
    {"youtube", "com.google.ios.youtube"},
    {"netflix", "com.netflix.Netflix"},
    {"prime", "com.amazon.aiv.AIVApp"},
    {"primevideo", "com.amazon.aiv.AIVApp"},
    {"disney", "com.disney.disneyplus"},
    {"disneyplus", "com.disney.disneyplus"},
    {"plex", "com.plexapp.plex"},
    {"spotify", "com.spotify.client"},
    {"appletv", "com.apple.TVWatchList"},
    {"tv", "com.apple.TVWatchList"},
    {"music", "com.apple.TVMusic"},
    {"applemusic", "com.apple.TVMusic"},
    {"infuse", "com.firecore.infuse"},
    {"hulu", "com.hulu.plus"},
    {"max", "com.wbd.stream"},
    {"hbomax", "com.wbd.stream"},
    {"settings", "com.apple.TVSettings"},
    {"photos", "com.apple.TVPhotos"},
    {"appstore", "com.apple.TVAppStore"},
};

static const char *atv_resolve_app(const char *name) {
    if (!name || !name[0]) return NULL;
    for (size_t i = 0; i < sizeof(ATV_APP_ALIASES) / sizeof(ATV_APP_ALIASES[0]); i++) {
        if (plg_streq(name, ATV_APP_ALIASES[i].alias)) return ATV_APP_ALIASES[i].bundle_id;
    }
    /* Pass through explicit bundle IDs (e.g. com.foo.bar) */
    if (strchr(name, '.')) return name;
    return NULL;
}

/* =========================================================================
 * TLV8 Encoder / Decoder
 * ========================================================================= */
typedef struct {
    uint8_t buf[2048];
    size_t len;
} tlv_buf_t;

static void tlv_init(tlv_buf_t *t) {
    t->len = 0;
}

static int tlv_add(tlv_buf_t *t, uint8_t tag, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    if (len == 0) {
        if (t->len + 2 > sizeof(t->buf)) return -1;
        t->buf[t->len++] = tag;
        t->buf[t->len++] = 0;
        return 0;
    }
    while (len > 0) {
        size_t chunk = len > 255 ? 255 : len;
        if (t->len + 2 + chunk > sizeof(t->buf)) return -1;
        t->buf[t->len++] = tag;
        t->buf[t->len++] = (uint8_t)chunk;
        memcpy(t->buf + t->len, p, chunk);
        t->len += chunk;
        p += chunk;
        len -= chunk;
    }
    return 0;
}

static int tlv_add_u8(tlv_buf_t *t, uint8_t tag, uint8_t val) {
    return tlv_add(t, tag, &val, 1);
}

/* Extract and reassemble contiguous chunks for a given TLV8 tag.
 * Returns decoded length (>= 0) or -1 if missing / truncated. */
static int tlv_get(const uint8_t *buf, size_t len, uint8_t want_tag, uint8_t *out, size_t out_sz) {
    size_t pos = 0, got = 0;
    int found = 0;
    while (pos < len) {
        if (pos + 2 > len) return -1;
        uint8_t tag = buf[pos];
        uint8_t flen = buf[pos + 1];
        pos += 2;
        if (pos + flen > len) return -1;
        if (tag == want_tag) {
            found = 1;
            if (got + flen > out_sz) return -1;
            if (flen) memcpy(out + got, buf + pos, flen);
            got += flen;
        } else if (found) {
            break;
        }
        pos += flen;
    }
    return found ? (int)got : -1;
}

/* =========================================================================
 * OPACK Binary Encoder & Decoder
 * ========================================================================= */
typedef struct {
    uint8_t buf[2048];
    size_t len;
} opack_buf_t;

static void opack_init(opack_buf_t *o) {
    o->len = 0;
}

static int opack_put_byte(opack_buf_t *o, uint8_t b) {
    if (o->len + 1 > sizeof(o->buf)) return -1;
    o->buf[o->len++] = b;
    return 0;
}

static int opack_put_raw(opack_buf_t *o, const void *p, size_t n) {
    if (o->len + n > sizeof(o->buf)) return -1;
    if (n) memcpy(o->buf + o->len, p, n);
    o->len += n;
    return 0;
}

static int opack_dict_start(opack_buf_t *o, int count) {
    if (count >= 0 && count <= 14) return opack_put_byte(o, (uint8_t)(0xE0 + count));
    return opack_put_byte(o, 0xEF);
}

PLG_FN int opack_dict_end_endless(opack_buf_t *o) {
    return opack_put_byte(o, 0x03);
}

static int opack_str(opack_buf_t *o, const char *s) {
    size_t n = strlen(s);
    if (n <= 32) {
        if (opack_put_byte(o, (uint8_t)(0x40 + n)) != 0) return -1;
    } else if (n <= 255) {
        if (opack_put_byte(o, 0x61) != 0 || opack_put_byte(o, (uint8_t)n) != 0) return -1;
    } else if (n <= 65535) {
        uint8_t hdr[3] = {0x62, (uint8_t)(n & 0xFF), (uint8_t)(n >> 8)};
        if (opack_put_raw(o, hdr, 3) != 0) return -1;
    } else {
        return -1;
    }
    return opack_put_raw(o, s, n);
}

static int opack_bytes(opack_buf_t *o, const void *data, size_t n) {
    if (n <= 32) {
        if (opack_put_byte(o, (uint8_t)(0x70 + n)) != 0) return -1;
    } else if (n <= 255) {
        if (opack_put_byte(o, 0x91) != 0 || opack_put_byte(o, (uint8_t)n) != 0) return -1;
    } else if (n <= 65535) {
        uint8_t hdr[3] = {0x92, (uint8_t)(n & 0xFF), (uint8_t)(n >> 8)};
        if (opack_put_raw(o, hdr, 3) != 0) return -1;
    } else {
        return -1;
    }
    return opack_put_raw(o, data, n);
}

/* OPACK float64 (0x36, little endian): SkipBy's _skpS */
static int opack_double(opack_buf_t *o, double v) {
    uint64_t u;
    memcpy(&u, &v, 8);
    uint8_t b[9] = {0x36};
    for (int i = 0; i < 8; i++) b[1 + i] = (uint8_t)(u >> (8 * i));
    return opack_put_raw(o, b, 9);
}

static int opack_int(opack_buf_t *o, int64_t v) {
    if (v >= 0 && v <= 39) return opack_put_byte(o, (uint8_t)(0x08 + v));
    if (v >= 0 && v <= 0xFF) {
        uint8_t b[2] = {0x30, (uint8_t)v};
        return opack_put_raw(o, b, 2);
    }
    if (v >= 0 && v <= 0xFFFF) {
        uint8_t b[3] = {0x31, (uint8_t)v, (uint8_t)(v >> 8)};
        return opack_put_raw(o, b, 3);
    }
    if (v >= -2147483648LL && v <= 0xFFFFFFFFLL) {
        uint32_t u = (uint32_t)v;
        uint8_t b[5] = {0x32, (uint8_t)u, (uint8_t)(u >> 8), (uint8_t)(u >> 16), (uint8_t)(u >> 24)};
        return opack_put_raw(o, b, 5);
    }
    uint64_t u = (uint64_t)v;
    uint8_t b[9];
    b[0] = 0x33;
    for (int i = 0; i < 8; i++) b[1 + i] = (uint8_t)((u >> (8 * i)) & 0xFFU);
    return opack_put_raw(o, b, 9);
}

PLG_FN int opack_bool(opack_buf_t *o, int val) {
    return opack_put_byte(o, val ? 0x01 : 0x02);
}

/* Parsed OPACK node tree for small Companion messages */
#define OPACK_MAX_NODES 128

typedef enum {
    OPACK_NULL = 0,
    OPACK_BOOL,
    OPACK_INT,
    OPACK_STR,
    OPACK_BYTES,
    OPACK_ARRAY,
    OPACK_DICT
} opack_type_t;

typedef struct {
    opack_type_t type;
    int64_t ival;
    const uint8_t *ptr;
    size_t len;
    int first_child;  /* for dict/array: index of first child node, -1 if empty */
    int next_sibling; /* linked sibling index, -1 if last */
    int key_node;     /* for dict value nodes: index of key node */
} opack_node_t;

typedef struct {
    opack_node_t nodes[OPACK_MAX_NODES];
    int count;
    int obj_refs[OPACK_MAX_NODES];
    int obj_count;
} opack_doc_t;

static uint64_t opack_read_le(const uint8_t *p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static int opack_alloc_node(opack_doc_t *d, opack_type_t type, int add_ref) {
    if (d->count >= OPACK_MAX_NODES) return -1;
    int idx = d->count++;
    memset(&d->nodes[idx], 0, sizeof(d->nodes[idx]));
    d->nodes[idx].type = type;
    d->nodes[idx].first_child = -1;
    d->nodes[idx].next_sibling = -1;
    d->nodes[idx].key_node = -1;
    if (add_ref && d->obj_count < OPACK_MAX_NODES) {
        d->obj_refs[d->obj_count++] = idx;
    }
    return idx;
}

static int opack_parse_val(opack_doc_t *d, const uint8_t *buf, size_t len, size_t *pos, int depth) {
    if (depth > 12 || *pos >= len) return -1;
    uint8_t tag = buf[(*pos)++];

    if (tag == 0x01 || tag == 0x02) {
        int idx = opack_alloc_node(d, OPACK_BOOL, 0);
        if (idx >= 0) d->nodes[idx].ival = (tag == 0x01) ? 1 : 0;
        return idx;
    }
    if (tag == 0x04) {
        return opack_alloc_node(d, OPACK_NULL, 0);
    }
    if (tag == 0x05) {
        if (*pos + 16 > len) return -1;
        int idx = opack_alloc_node(d, OPACK_BYTES, 1);
        if (idx >= 0) { d->nodes[idx].ptr = buf + *pos; d->nodes[idx].len = 16; }
        *pos += 16;
        return idx;
    }
    if (tag == 0x06) {
        if (*pos + 8 > len) return -1;
        int idx = opack_alloc_node(d, OPACK_INT, 1);
        if (idx >= 0) d->nodes[idx].ival = (int64_t)opack_read_le(buf + *pos, 8);
        *pos += 8;
        return idx;
    }
    if (tag >= 0x08 && tag <= 0x2F) {
        int idx = opack_alloc_node(d, OPACK_INT, 0);
        if (idx >= 0) d->nodes[idx].ival = (int64_t)(tag - 0x08);
        return idx;
    }
    if (tag >= 0x30 && tag <= 0x33) {
        int n = 1 << (tag - 0x30);
        if (*pos + (size_t)n > len) return -1;
        int idx = opack_alloc_node(d, OPACK_INT, 1);
        if (idx >= 0) d->nodes[idx].ival = (int64_t)opack_read_le(buf + *pos, n);
        *pos += (size_t)n;
        return idx;
    }
    if (tag >= 0x35 && tag <= 0x36) {
        size_t n = (tag == 0x35) ? 4 : 8;
        if (*pos + n > len) return -1;
        int idx = opack_alloc_node(d, OPACK_NULL, 1);
        *pos += n;
        return idx;
    }
    if (tag >= 0x40 && tag <= 0x60) {
        size_t slen = (size_t)(tag - 0x40);
        if (*pos + slen > len) return -1;
        int idx = opack_alloc_node(d, OPACK_STR, slen > 0);
        if (idx >= 0) { d->nodes[idx].ptr = buf + *pos; d->nodes[idx].len = slen; }
        *pos += slen;
        return idx;
    }
    if (tag >= 0x61 && tag <= 0x64) {
        int lbytes = tag - 0x60;
        if (*pos + (size_t)lbytes > len) return -1;
        size_t slen = (size_t)opack_read_le(buf + *pos, lbytes);
        *pos += (size_t)lbytes;
        if (*pos + slen > len) return -1;
        int idx = opack_alloc_node(d, OPACK_STR, 1);
        if (idx >= 0) { d->nodes[idx].ptr = buf + *pos; d->nodes[idx].len = slen; }
        *pos += slen;
        return idx;
    }
    if (tag >= 0x70 && tag <= 0x90) {
        size_t blen = (size_t)(tag - 0x70);
        if (*pos + blen > len) return -1;
        int idx = opack_alloc_node(d, OPACK_BYTES, blen > 0);
        if (idx >= 0) { d->nodes[idx].ptr = buf + *pos; d->nodes[idx].len = blen; }
        *pos += blen;
        return idx;
    }
    if (tag >= 0x91 && tag <= 0x94) {
        int lbytes = tag - 0x90;
        if (*pos + (size_t)lbytes > len) return -1;
        size_t blen = (size_t)opack_read_le(buf + *pos, lbytes);
        *pos += (size_t)lbytes;
        if (*pos + blen > len) return -1;
        int idx = opack_alloc_node(d, OPACK_BYTES, 1);
        if (idx >= 0) { d->nodes[idx].ptr = buf + *pos; d->nodes[idx].len = blen; }
        *pos += blen;
        return idx;
    }
    if (tag >= 0xA0 && tag <= 0xC0) {
        int ref = tag - 0xA0;
        if (ref >= d->obj_count) return -1;
        int ridx = d->obj_refs[ref];
        int idx = opack_alloc_node(d, d->nodes[ridx].type, 0);
        if (idx < 0) return -1;
        d->nodes[idx] = d->nodes[ridx];
        d->nodes[idx].next_sibling = -1;
        d->nodes[idx].key_node = -1;
        return idx;
    }
    if (tag >= 0xC1 && tag <= 0xC4) {
        int lbytes = tag - 0xC0;
        if (*pos + (size_t)lbytes > len) return -1;
        size_t ref = (size_t)opack_read_le(buf + *pos, lbytes);
        *pos += (size_t)lbytes;
        if (ref >= (size_t)d->obj_count) return -1;
        int ridx = d->obj_refs[ref];
        int idx = opack_alloc_node(d, d->nodes[ridx].type, 0);
        if (idx < 0) return -1;
        d->nodes[idx] = d->nodes[ridx];
        d->nodes[idx].next_sibling = -1;
        d->nodes[idx].key_node = -1;
        return idx;
    }
    if (tag >= 0xD0 && tag <= 0xDF) {
        int idx = opack_alloc_node(d, OPACK_ARRAY, 1);
        if (idx < 0) return -1;
        int n = (tag == 0xDF) ? -1 : (tag - 0xD0);
        int tail = -1;
        for (int i = 0; n < 0 || i < n; i++) {
            if (n < 0 && *pos < len && buf[*pos] == 0x03) { (*pos)++; break; }
            int ch = opack_parse_val(d, buf, len, pos, depth + 1);
            if (ch < 0) return -1;
            if (tail < 0) d->nodes[idx].first_child = ch;
            else d->nodes[tail].next_sibling = ch;
            tail = ch;
        }
        return idx;
    }
    if (tag >= 0xE0 && tag <= 0xEF) {
        int idx = opack_alloc_node(d, OPACK_DICT, 1);
        if (idx < 0) return -1;
        int n = (tag == 0xEF) ? -1 : (tag - 0xE0);
        int tail = -1;
        for (int i = 0; n < 0 || i < n; i++) {
            if (n < 0 && *pos < len && buf[*pos] == 0x03) { (*pos)++; break; }
            int kn = opack_parse_val(d, buf, len, pos, depth + 1);
            int vn = opack_parse_val(d, buf, len, pos, depth + 1);
            if (kn < 0 || vn < 0) return -1;
            d->nodes[vn].key_node = kn;
            if (tail < 0) d->nodes[idx].first_child = vn;
            else d->nodes[tail].next_sibling = vn;
            tail = vn;
        }
        return idx;
    }
    return -1;
}

static int opack_parse(opack_doc_t *d, const uint8_t *buf, size_t len) {
    d->count = 0;
    d->obj_count = 0;
    size_t pos = 0;
    return opack_parse_val(d, buf, len, &pos, 0);
}

static const opack_node_t *opack_dict_get(const opack_doc_t *d, int dict_idx, const char *key) {
    if (dict_idx < 0 || dict_idx >= d->count || d->nodes[dict_idx].type != OPACK_DICT) return NULL;
    size_t klen = strlen(key);
    for (int ch = d->nodes[dict_idx].first_child; ch >= 0; ch = d->nodes[ch].next_sibling) {
        int kn = d->nodes[ch].key_node;
        if (kn >= 0 && d->nodes[kn].type == OPACK_STR &&
            d->nodes[kn].len == klen && memcmp(d->nodes[kn].ptr, key, klen) == 0) {
            return &d->nodes[ch];
        }
    }
    return NULL;
}

static int opack_dict_get_idx(const opack_doc_t *d, int dict_idx, const char *key) {
    const opack_node_t *n = opack_dict_get(d, dict_idx, key);
    return n ? (int)(n - d->nodes) : -1;
}

/* =========================================================================
 * mDNS Discovery for _companion-link._tcp.local.
 * ========================================================================= */
#ifndef ATV_MDNS_PORT
#define ATV_MDNS_PORT 5353
#endif
#ifndef ATV_MDNS_ADDR
#define ATV_MDNS_ADDR "224.0.0.251"
#endif

static uint16_t mdns_u16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static int mdns_read_name(const uint8_t *pkt, size_t pkt_len, size_t *pos, char *out, size_t out_sz) {
    size_t cur = *pos, end_pos = 0, o = 0;
    int jumped = 0, steps = 0;
    if (out && out_sz) out[0] = '\0';
    while (cur < pkt_len && steps++ < 64) {
        uint8_t c = pkt[cur];
        if (c == 0) {
            cur++;
            if (!jumped) end_pos = cur;
            *pos = end_pos;
            if (out && out_sz) out[o] = '\0';
            return 0;
        }
        if ((c & 0xC0) == 0xC0) {
            if (cur + 1 >= pkt_len) return -1;
            if (!jumped) end_pos = cur + 2;
            jumped = 1;
            cur = ((size_t)(c & 0x3F) << 8) | pkt[cur + 1];
            continue;
        }
        if (c > 63 || cur + 1 + c > pkt_len) return -1;
        if (out && out_sz) {
            if (o && o + 1 < out_sz) out[o++] = '.';
            size_t cp = (o + c < out_sz) ? c : (out_sz > o + 1 ? out_sz - o - 1 : 0);
            if (cp) { memcpy(out + o, pkt + cur + 1, cp); o += cp; }
        }
        cur += 1 + c;
    }
    return -1;
}

/* Parse a DNS/mDNS response packet for _companion-link._tcp.local. SRV + A records
 * matching target_ip (if non-zero) or target_host (case-insensitive, with or without .local).
 * Returns Companion TCP port (> 0) or 0 if no match in this packet. */
/* src_is_target: the reply came from the Apple TV's own address. Then a lone Companion SRV is
 * accepted without a matching A record, which a direct unicast reply may leave out. */
static int atv_mdns_parse_reply(const uint8_t *pkt, size_t len,
                                uint32_t target_ip_nbo, const char *target_host, int src_is_target) {
    if (len < 12) return 0;
    uint16_t qd = mdns_u16(pkt + 4);
    uint16_t an = mdns_u16(pkt + 6);
    uint16_t ns = mdns_u16(pkt + 8);
    uint16_t ar = mdns_u16(pkt + 10);
    size_t pos = 12;

    for (uint16_t i = 0; i < qd; i++) {
        if (mdns_read_name(pkt, len, &pos, NULL, 0) != 0 || pos + 4 > len) return 0;
        pos += 4;
    }

    struct { char svc[128]; char target[128]; uint16_t port; } srvs[8];
    int nsrv = 0;
    struct { char host[128]; uint32_t ip; } addrs[16];
    int naddr = 0;

    uint32_t total = (uint32_t)an + ns + ar;
    if (total > 64) total = 64;
    for (uint32_t i = 0; i < total; i++) {
        char name[128];
        if (mdns_read_name(pkt, len, &pos, name, sizeof(name)) != 0 || pos + 10 > len) break;
        uint16_t rtype = mdns_u16(pkt + pos);
        uint16_t rdlen = mdns_u16(pkt + pos + 8);
        pos += 10;
        if (pos + rdlen > len) break;
        size_t rdstart = pos;

        if (rtype == 33 && rdlen >= 6 && nsrv < 8) { /* SRV */
            if (strstr(name, "_companion-link._tcp") != NULL) {
                uint16_t port = mdns_u16(pkt + rdstart + 4);
                size_t tp = rdstart + 6;
                char tgt[128];
                if (mdns_read_name(pkt, len, &tp, tgt, sizeof(tgt)) == 0 && port > 0) {
                    snprintf(srvs[nsrv].svc, sizeof(srvs[nsrv].svc), "%s", name);
                    snprintf(srvs[nsrv].target, sizeof(srvs[nsrv].target), "%s", tgt);
                    srvs[nsrv].port = port;
                    nsrv++;
                }
            }
        } else if (rtype == 1 && rdlen == 4 && naddr < 16) { /* A */
            uint32_t ip;
            memcpy(&ip, pkt + rdstart, 4);
            snprintf(addrs[naddr].host, sizeof(addrs[naddr].host), "%s", name);
            addrs[naddr].ip = ip;
            naddr++;
        }
        pos = rdstart + rdlen;
    }

    for (int i = 0; i < nsrv; i++) {
        if (target_host && target_host[0] && plg_streq(srvs[i].target, target_host)) {
            return srvs[i].port;
        }
        for (int j = 0; j < naddr; j++) {
            if (plg_streq(srvs[i].target, addrs[j].host) &&
                target_ip_nbo && addrs[j].ip == target_ip_nbo) {
                return srvs[i].port;
            }
        }
    }
    /* A responder can also answer for other devices (Bonjour Sleep Proxy): only a single SRV is
     * known to be the sender's own */
    if (src_is_target && nsrv == 1) return srvs[0].port;
    return 0;
}

static int atv_mdns_discover_port(const char *host, int timeout_ms, int max_retries, int log_errors, const char* log_prefix) {
    struct in_addr addr;
    uint32_t target_ip = (plg_resolve_ipv4(host, &addr) == 0) ? addr.s_addr : 0;
    const char *mdns_ip = getenv("ATV_MDNS_ADDR");
    if (!mdns_ip || !mdns_ip[0]) mdns_ip = ATV_MDNS_ADDR;
    const char *mdns_port_env = getenv("ATV_MDNS_PORT");
    int mdns_port = (mdns_port_env && mdns_port_env[0]) ? atoi(mdns_port_env) : ATV_MDNS_PORT;

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)mdns_port);
    if (inet_pton(AF_INET, mdns_ip, &dst.sin_addr) != 1) {
        close(fd);
        return 0;
    }

    uint32_t raw_mdns_ip = ntohl(dst.sin_addr.s_addr);
    int mdns_ip_is_multicast = (raw_mdns_ip >= 0xe0000000U && raw_mdns_ip <= 0xefffffffU);
    int require_multicast_mdns_answer = mdns_ip_is_multicast;
    
    if (require_multicast_mdns_answer) {
        int multicast_setup_failed = 0;

        do {
            int reuse = 1;
            if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0
#if SO_REUSEPORT
                || setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse)) != 0
#endif
            )
            {
                if (log_errors)
                    printf("[d] %s: setsockopt(SO_REUSEADDR/PORT) failed for mDNS multicast: %s\n", log_prefix, strerror(errno));

                multicast_setup_failed = 1;
                break;
            }

            struct sockaddr_in local;
            memset(&local, 0, sizeof(local));
            local.sin_family = AF_INET;
            local.sin_port = htons((uint16_t)mdns_port);
            local.sin_addr.s_addr = htonl(INADDR_ANY);

            if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0)
            {
                if (log_errors)
                    printf("[d] %s: bind() failed for mDNS port %d: %s\n", log_prefix, mdns_port, strerror(errno));
                multicast_setup_failed = 1;
                break;
            }

            struct ip_mreq mreq;
            memset(&mreq, 0, sizeof(mreq));
            mreq.imr_multiaddr = dst.sin_addr;
            mreq.imr_interface.s_addr = htonl(INADDR_ANY);

            if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0)
            {
                if (log_errors)
                    printf("[d] %s: setsockopt(IP_ADD_MEMBERSHIP) failed for mDNS multicast: %s\n", log_prefix, strerror(errno));
                multicast_setup_failed = 1;
                break;
            }

            // Required by RFC 6762 Section 6.3: "The TTL of multicast DNS messages MUST be set to 255."
            unsigned char ttl = 255;
            if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) != 0)
            {
                if (log_errors)
                    printf("[d] %s: setsockopt(IP_MULTICAST_TTL) failed for mDNS multicast: %s\n", log_prefix, strerror(errno));
                multicast_setup_failed = 1;
                break;
            }
        } while (0);

        if (multicast_setup_failed) {
            // fallback to local ephemeral port for unicast mDNS queries if multicast setup fails
            close(fd);
            fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (fd < 0) return 0;

            require_multicast_mdns_answer = 0;
        }
    }

    /* Standard DNS PTR query for _companion-link._tcp.local. */
    uint8_t query[] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        15, '_', 'c', 'o', 'm', 'p', 'a', 'n', 'i', 'o', 'n', '-', 'l', 'i', 'n', 'k',
        4, '_', 't', 'c', 'p',
        5, 'l', 'o', 'c', 'a', 'l', 0,
        0x00, 0x0C, 0x00, 0x01
    };
    uint8_t uquery[sizeof(query)];
    memcpy(uquery, query, sizeof(query));
    uquery[sizeof(uquery) - 2] |= 0x80; /* set the QU bit for unicast mDNS */

    if (!require_multicast_mdns_answer) query[sizeof(query) - 2] |= 0x80; /* set the QU bit for unicast mDNS */

    /* Some Apple TVs ignore IPv4 multicast on 224.0.0.251 but answer a direct unicast query
     * sent to host:5353 from an ephemeral port. Keep multicast for cross-VLAN discovery. */
    int ufd = -1;
    struct sockaddr_in udst;
    memset(&udst, 0, sizeof(udst));
    if (mdns_ip_is_multicast && target_ip != 0) {
        ufd = socket(AF_INET, SOCK_DGRAM, 0);
        if (ufd >= 0) {
            udst.sin_family = AF_INET;
            udst.sin_port = htons((uint16_t)mdns_port);
            udst.sin_addr.s_addr = target_ip;
        }
    }

    if (max_retries < 0) max_retries = 0;
    if (timeout_ms <= 0) timeout_ms = 1200; /* default timeout */
    int found_port = 0;

    for (int attempt = 0; attempt <= max_retries && found_port == 0; attempt++) {
        sendto(fd, query, sizeof(query), 0, (struct sockaddr *)&dst, sizeof(dst));
        if (ufd >= 0 && (attempt > 0 || max_retries == 0)) {
            sendto(ufd, uquery, sizeof(uquery), 0, (struct sockaddr *)&udst, sizeof(udst));
        }

        uint64_t deadline = plg_mono_ms() + (uint64_t)(timeout_ms);
        timeout_ms += timeout_ms/2; /* exponential backoff for retries */
   
        while (plg_mono_ms() < deadline) {
            uint64_t rem = deadline - plg_mono_ms();
            struct pollfd pfds[2];
            nfds_t nfds = 0;
            pfds[nfds++] = (struct pollfd){.fd = fd, .events = POLLIN};
            if (ufd >= 0) pfds[nfds++] = (struct pollfd){.fd = ufd, .events = POLLIN};
            int pr = poll(pfds, nfds, (int)(rem > 250 ? 250 : rem));
            if (pr <= 0) continue;
            for (nfds_t i = 0; i < nfds && found_port == 0; i++) {
                if (!(pfds[i].revents & POLLIN)) continue;
                uint8_t rx[1500];
                struct sockaddr_in src;
                socklen_t srclen = sizeof(src);
                memset(&src, 0, sizeof(src));
                ssize_t n = recvfrom(pfds[i].fd, rx, sizeof(rx), 0, (struct sockaddr *)&src, &srclen);
                if (n > 12) {
                    int src_is_target = target_ip != 0 && srclen >= sizeof(src) &&
                                        src.sin_family == AF_INET && src.sin_addr.s_addr == target_ip;
                    found_port = atv_mdns_parse_reply(rx, (size_t)n, target_ip, host, src_is_target);
                }
            }
            if (found_port > 0) break;
        }
    }
    if (ufd >= 0) close(ufd);
    close(fd);
    return found_port;
}
#endif
