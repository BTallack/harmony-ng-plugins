/* PS5 Remote Play session state machine (HTTP init/ctrl + Takion UDP + DualSense feedback).
 *
 * Protocol specification attributed to:
 * - reactor (https://gitlab.com/psreactor/core, AGPL-3.0)
 * - chiaki / chiaki-ng (https://github.com/streetpea/chiaki-ng, AGPL-3.0)
 * Independent C implementation on BearSSL (libbearssl.so.0); no upstream code copied. */
#ifndef PS5_SESSION_H
#define PS5_SESSION_H

#include "ps5_regist.h"

#define PS5_TAKION_VERSION          12
#define PS5_TAKION_A_RWND           0x19000U
#define PS5_TAKION_OUT_STREAMS      0x64U
#define PS5_TAKION_IN_STREAMS       0x64U

#define PS5_PKT_CONTROL             0x00U
#define PS5_PKT_FEEDBACK_HISTORY    0x01U
#define PS5_PKT_VIDEO               0x02U
#define PS5_PKT_AUDIO               0x03U
#define PS5_PKT_CONGESTION          0x05U
#define PS5_PKT_FEEDBACK_STATE      0x06U

#define PS5_CHUNK_DATA              0x00U
#define PS5_CHUNK_INIT              0x01U
#define PS5_CHUNK_INIT_ACK          0x02U
#define PS5_CHUNK_DATA_ACK          0x03U
#define PS5_CHUNK_COOKIE            0x0aU
#define PS5_CHUNK_COOKIE_ACK        0x0bU

#define PS5_CTRL_LOGIN_PIN_REQ      0x0004U
#define PS5_CTRL_LOGIN              0x0005U
#define PS5_CTRL_KEYBOARD_ENABLE    0x000dU
#define PS5_CTRL_DUALSENSE_B        0x0011U
#define PS5_CTRL_DUALSENSE_A        0x0013U
#define PS5_CTRL_GO_HOME            0x0014U
#define PS5_CTRL_KEYBOARD_OPEN      0x0021U
#define PS5_CTRL_KEYBOARD_CLOSE     0x0022U
#define PS5_CTRL_KEYBOARD_TEXT      0x0023U
#define PS5_CTRL_KEYBOARD_ACCEPT    0x0024U
#define PS5_CTRL_KEYBOARD_FEAT      0x0020U
#define PS5_CTRL_SESSION_ID         0x0033U
#define PS5_CTRL_MIC_TOGGLE         0x0036U
#define PS5_CTRL_GOTO_BED           0x0050U
#define PS5_CTRL_HEARTBEAT_REQ      0x00feU
#define PS5_CTRL_HEARTBEAT_RESP     0x01feU
#define PS5_CTRL_DISPLAY_DEVICES    0x0910U
#define PS5_CTRL_LOGIN_PIN_RESP     0x8004U

#define PS5_HIST_MAX_EVENTS         8
#define PS5_HEARTBEAT_INTERVAL_MS   1000ULL
#define PS5_FEEDBACK_INTERVAL_MS    200ULL

typedef enum {
    PS5_SESS_CLOSED = 0,
    PS5_SESS_WAIT_CTRL,
    PS5_SESS_TK_INIT,
    PS5_SESS_TK_COOKIE,
    PS5_SESS_TK_BIG,
    PS5_SESS_TK_STREAMINFO,
    PS5_SESS_CONNECTED,
    PS5_SESS_ERROR
} ps5_sess_state_t;

typedef struct {
    uint8_t bytes[3];
    uint8_t len;
} ps5_hist_ev_t;

typedef struct {
    char host[128];
    int sess_port;
    int stream_port;
    ps5_creds_t creds;

    int ctrl_fd;
    int udp_fd;
    ps5_sess_state_t state;
    char last_err[256];

    ps5_rpcrypt_t rc;
    uint64_t ctrl_ctr_local;
    uint64_t ctrl_ctr_remote;
    uint8_t ctrl_rx[8192];
    size_t ctrl_rx_len;

    char session_id[80];
    int have_session_id;
    int login_pin_requested;
    int login_pin_failed;
    int login_ok;
    int keyboard_open;
    int post_sid_sent;

    uint32_t tag_local;
    uint32_t tag_remote;
    uint32_t seq_local;
    uint32_t seq_remote;
    uint8_t cookie[32];
    uint8_t ecdh_priv[32];
    uint8_t ecdh_pub[65];
    uint8_t ecdh_secret[32];
    uint8_t handshake_key[16];
    ps5_gkcrypt_t gk_local;
    ps5_gkcrypt_t gk_remote;
    int gk_ready;
    uint64_t key_pos_local;

    uint32_t buttons;
    uint16_t state_seq;
    uint16_t hist_seq;
    ps5_hist_ev_t hist_ring[PS5_HIST_MAX_EVENTS];
    size_t hist_ring_count;
    uint8_t hist_last_pkt[48];
    size_t hist_last_len;
    uint8_t hist_last_count;
    uint16_t hist_last_seq;
    uint64_t hist_last_sent_ms;
    int hist_tail_idx;

    uint64_t state_enter_ms;
    uint64_t next_retry_ms;
    int retry_count;
    uint64_t next_hb_ms;
    uint64_t next_fb_ms;
    uint64_t next_cg_ms;
    uint32_t av_rx_count;
    uint64_t last_rx_ms;
    uint64_t last_cmd_ms;
} ps5_session_t;

PLG_FN void ps5_session_init(ps5_session_t *s) {
    memset(s, 0, sizeof(*s));
    s->ctrl_fd = -1;
    s->udp_fd = -1;
    s->state = PS5_SESS_CLOSED;
}

PLG_FN const char *ps5_sess_state_name(ps5_sess_state_t st) {
    switch (st) {
        case PS5_SESS_CLOSED:        return "CLOSED";
        case PS5_SESS_WAIT_CTRL:     return "WAIT_CTRL";
        case PS5_SESS_TK_INIT:       return "TK_INIT";
        case PS5_SESS_TK_COOKIE:     return "TK_COOKIE";
        case PS5_SESS_TK_BIG:        return "TK_BIG";
        case PS5_SESS_TK_STREAMINFO: return "TK_STREAMINFO";
        case PS5_SESS_CONNECTED:     return "CONNECTED";
        case PS5_SESS_ERROR:         return "ERROR";
        default:                     return "UNKNOWN";
    }
}

PLG_FN void ps5_session_set_err(ps5_session_t *s, const char *msg) {
    if (s->state == PS5_SESS_ERROR) return;
    snprintf(s->last_err, sizeof(s->last_err), "%s", msg ? msg : "Session error");
    s->state = PS5_SESS_ERROR;
}

/* =========================================================================
 * Ctrl Channel Helpers (TCP 9295, AES-128-CFB with incrementing counters)
 * ========================================================================= */
PLG_FN int ps5_ctrl_send_msg(ps5_session_t *s, uint16_t type, const uint8_t *payload, size_t len) {
    if (s->ctrl_fd < 0 || len > 4096) return -1;
    uint8_t frame[8 + 4096];
    ps5_put_u32_be(frame, (uint32_t)len);
    ps5_put_u16_be(frame + 4, type);
    ps5_put_u16_be(frame + 6, 0);
    if (len > 0 && payload) {
        ps5_rpcrypt_crypt(&s->rc, s->ctrl_ctr_local++, payload, frame + 8, len, 1);
    }
    return plg_send_all(s->ctrl_fd, frame, 8 + len);
}

PLG_FN int ps5_ctrl_encrypt_hdr_b64(ps5_session_t *s, const uint8_t *plain, size_t len,
                                    char *b64_out, size_t b64_sz) {
    uint8_t enc[64];
    if (len > sizeof(enc)) return -1;
    ps5_rpcrypt_crypt(&s->rc, s->ctrl_ctr_local++, plain, enc, len, 1);
    return plg_base64(enc, len, b64_out, b64_sz) ? 0 : -1;
}

PLG_FN void ps5_ctrl_send_post_session_id(ps5_session_t *s) {
    if (s->post_sid_sent) return;
    s->post_sid_sent = 1;

    static const uint8_t ds_a[3] = {0x00, 0x40, 0x00};
    static const uint8_t ds_b[16] = {
        0xa0, 0xab, 0x51, 0xbd, 0xd1, 0x7e, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00
    };
    static const uint8_t kb_en[16] = {0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x05, 0xae};
    static const uint8_t kb_feat[1] = {0x01};
    static const uint8_t mic[4] = {0x00, 0x01, 0x00, 89};
    static const uint8_t disp[4] = {0x00, 0x00, 0x00, 0x00};

    (void)ps5_ctrl_send_msg(s, PS5_CTRL_DUALSENSE_A, ds_a, sizeof(ds_a));
    (void)ps5_ctrl_send_msg(s, PS5_CTRL_DUALSENSE_B, ds_b, sizeof(ds_b));
    (void)ps5_ctrl_send_msg(s, PS5_CTRL_KEYBOARD_ENABLE, kb_en, sizeof(kb_en));
    (void)ps5_ctrl_send_msg(s, PS5_CTRL_KEYBOARD_FEAT, kb_feat, sizeof(kb_feat));
    (void)ps5_ctrl_send_msg(s, PS5_CTRL_MIC_TOGGLE, mic, sizeof(mic));
    (void)ps5_ctrl_send_msg(s, PS5_CTRL_MIC_TOGGLE, mic, sizeof(mic));
    (void)ps5_ctrl_send_msg(s, PS5_CTRL_DISPLAY_DEVICES, disp, sizeof(disp));
}

/* =========================================================================
 * Takion UDP Packet Senders & KeyPos Management
 * ========================================================================= */
PLG_FN int ps5_tk_advance_key_pos(ps5_session_t *s, size_t data_size, uint64_t *out_pos) {
    /* Align key_pos step matching chiaki-ng (data_size += data_size % 16). */
    data_size += data_size % 16;
    if (!s->gk_ready) {
        *out_pos = 0;
        return 0;
    }
    if (UINT64_MAX - s->key_pos_local < data_size) return -1;
    *out_pos = s->key_pos_local;
    s->key_pos_local += data_size;
    return 0;
}

PLG_FN int ps5_tk_send_raw(ps5_session_t *s, const uint8_t *buf, size_t len) {
    if (s->udp_fd < 0) return -1;
    ssize_t n = send(s->udp_fd, buf, len, 0);
    return (n == (ssize_t)len) ? 0 : -1;
}

PLG_FN int ps5_tk_mac_and_send_ctrl(ps5_session_t *s, uint8_t *pkt, size_t len, uint64_t key_pos) {
    if (s->gk_ready) {
        /* For CONTROL packets, zero gmac [5..8] and key_pos [9..12] while computing GMAC,
         * then restore key_pos and write gmac. */
        memset(pkt + 5, 0, 8);
        uint8_t tag[4];
        ps5_gkcrypt_gmac(&s->gk_local, key_pos, pkt, len, tag);
        memcpy(pkt + 5, tag, 4);
        ps5_put_u32_be(pkt + 9, (uint32_t)key_pos);
    }
    return ps5_tk_send_raw(s, pkt, len);
}

PLG_FN int ps5_tk_send_init(ps5_session_t *s) {
    uint8_t pkt[33];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = PS5_PKT_CONTROL;
    ps5_put_u32_be(pkt + 1, s->tag_remote);
    pkt[13] = PS5_CHUNK_INIT;
    pkt[14] = 0;
    ps5_put_u16_be(pkt + 15, 0x14);
    ps5_put_u32_be(pkt + 17, s->tag_local);
    ps5_put_u32_be(pkt + 21, PS5_TAKION_A_RWND);
    ps5_put_u16_be(pkt + 25, PS5_TAKION_OUT_STREAMS);
    ps5_put_u16_be(pkt + 27, PS5_TAKION_IN_STREAMS);
    ps5_put_u32_be(pkt + 29, s->seq_local);
    return ps5_tk_send_raw(s, pkt, sizeof(pkt));
}

PLG_FN int ps5_tk_send_cookie(ps5_session_t *s) {
    uint8_t pkt[17 + 32];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = PS5_PKT_CONTROL;
    ps5_put_u32_be(pkt + 1, s->tag_remote);
    pkt[13] = PS5_CHUNK_COOKIE;
    pkt[14] = 0;
    ps5_put_u16_be(pkt + 15, 4 + 32);
    memcpy(pkt + 17, s->cookie, 32);
    return ps5_tk_send_raw(s, pkt, sizeof(pkt));
}

PLG_FN int ps5_tk_send_data_ack(ps5_session_t *s, uint32_t ack_seq) {
    uint8_t pkt[17 + 12];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = PS5_PKT_CONTROL;
    ps5_put_u32_be(pkt + 1, s->tag_remote);
    pkt[13] = PS5_CHUNK_DATA_ACK;
    pkt[14] = 0;
    ps5_put_u16_be(pkt + 15, 4 + 12);
    ps5_put_u32_be(pkt + 17, ack_seq);
    ps5_put_u32_be(pkt + 21, PS5_TAKION_A_RWND);
    uint64_t key_pos = 0;
    if (s->gk_ready && ps5_tk_advance_key_pos(s, sizeof(pkt), &key_pos) != 0) return -1;
    return ps5_tk_mac_and_send_ctrl(s, pkt, sizeof(pkt), key_pos);
}

PLG_FN int ps5_tk_send_congestion(ps5_session_t *s, uint16_t received, uint16_t lost) {
    if (!s->gk_ready || s->state != PS5_SESS_CONNECTED) return -1;
    uint8_t pkt[15];
    uint64_t key_pos = 0;
    if (ps5_tk_advance_key_pos(s, sizeof(pkt), &key_pos) != 0) return -1;
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = PS5_PKT_CONGESTION;
    ps5_put_u16_be(pkt + 3, received);
    ps5_put_u16_be(pkt + 5, lost);
    uint8_t tag[4];
    ps5_gkcrypt_gmac(&s->gk_local, key_pos, pkt, sizeof(pkt), tag);
    memcpy(pkt + 7, tag, 4);
    ps5_put_u32_be(pkt + 11, (uint32_t)key_pos);
    return ps5_tk_send_raw(s, pkt, sizeof(pkt));
}

PLG_FN int ps5_tk_send_message_data(ps5_session_t *s, uint16_t channel, const uint8_t *pb, size_t pb_len) {
    if (pb_len > 1440) return -1;
    uint64_t key_pos = 0;
    if (ps5_tk_advance_key_pos(s, pb_len, &key_pos) != 0) return -1;

    uint8_t pkt[26 + 1440];
    memset(pkt, 0, 26);
    pkt[0] = PS5_PKT_CONTROL;
    ps5_put_u32_be(pkt + 1, s->tag_remote);
    ps5_put_u32_be(pkt + 9, (uint32_t)key_pos);
    pkt[13] = PS5_CHUNK_DATA;
    pkt[14] = 1;
    ps5_put_u16_be(pkt + 15, (uint16_t)(4 + 9 + pb_len));
    ps5_put_u32_be(pkt + 17, s->seq_local++);
    ps5_put_u16_be(pkt + 21, channel);
    if (pb_len > 0 && pb) memcpy(pkt + 26, pb, pb_len);
    return ps5_tk_mac_and_send_ctrl(s, pkt, 26 + pb_len, key_pos);
}

PLG_FN int ps5_tk_send_big(ps5_session_t *s) {
    if (plg_random(s->handshake_key, sizeof(s->handshake_key)) != 0) {
        memset(s->handshake_key, 0x55, sizeof(s->handshake_key));
    }
    if (ps5_ecdh_keygen(s->ecdh_priv, s->ecdh_pub) != 0) return -1;

    uint8_t ecdh_sig[32];
    ps5_hmac_sha256(s->handshake_key, sizeof(s->handshake_key), s->ecdh_pub, sizeof(s->ecdh_pub), ecdh_sig);

    char hk_b64[32];
    plg_base64(s->handshake_key, sizeof(s->handshake_key), hk_b64, sizeof(hk_b64));

    char json[1024];
    int jlen = snprintf(json, sizeof(json),
                        "{\"sessionId\":\"sessionId4321\","
                        "\"streamResolutions\":[{\"resolution\":{\"width\":640,\"height\":360},\"maxFps\":30,\"score\":10}],"
                        "\"network\":{\"bwKbpsSent\":2000,\"bwLoss\":0.001000,\"mtu\":1454,\"rtt\":1,\"ports\":[53,2053]},"
                        "\"slotId\":1,"
                        "\"appSpecification\":{\"minFps\":30,\"minBandwidth\":0,\"extTitleId\":\"ps3\",\"version\":1,"
                        "\"timeLimit\":1,\"startTimeout\":100,\"afkTimeout\":100,\"afkTimeoutDisconnect\":100},"
                        "\"konan\":{\"ps3AccessToken\":\"accessToken\",\"ps3RefreshToken\":\"refreshToken\"},"
                        "\"requestGameSpecification\":{\"model\":\"bravia_tv\",\"platform\":\"android\","
                        "\"audioChannels\":\"5.1\",\"language\":\"sp\",\"acceptButton\":\"X\","
                        "\"connectedControllers\":[\"xinput\",\"ds3\",\"ds4\"],\"yuvCoefficient\":\"bt601\","
                        "\"videoEncoderProfile\":\"hw4.1\",\"audioEncoderProfile\":\"audio1\","
                        "\"adaptiveStreamMode\": \"resize\"},"
                        "\"userProfile\":{\"onlineId\":\"psnId\",\"npId\":\"npId\",\"region\":\"US\",\"languagesUsed\":[\"en\",\"jp\"]},"
                        "\"videoCodec\":\"avc\",\"dynamicRange\":\"SDR\",\"handshakeKey\":\"%s\"}",
                        hk_b64);
    if (jlen <= 0 || (size_t)jlen + 1 >= sizeof(json)) return -1;
    size_t plain_len = (size_t)jlen + 1; /* include trailing NUL */

    uint8_t ks[1024];
    memset(ks, 0, plain_len);
    ps5_rpcrypt_crypt(&s->rc, 0, ks, ks, plain_len, 1);
    for (size_t i = 0; i < plain_len; i++) ks[i] ^= (uint8_t)json[i];

    char ls_b64[1440];
    if (!plg_base64(ks, plain_len, ls_b64, sizeof(ls_b64))) return -1;

    uint8_t big_pb[1400];
    ps5_pb_enc_t bp = { big_pb, 0, sizeof(big_pb), 0 };
    static const uint8_t zero4[4] = {0, 0, 0, 0};
    pb_put_u32(&bp, 1, PS5_TAKION_VERSION);
    pb_put_str(&bp, 2, s->session_id);
    pb_put_str(&bp, 3, ls_b64);
    pb_put_bytes(&bp, 4, zero4, sizeof(zero4));
    pb_put_bytes(&bp, 5, s->ecdh_pub, sizeof(s->ecdh_pub));
    pb_put_bytes(&bp, 6, ecdh_sig, sizeof(ecdh_sig));
    if (bp.err) return -1;

    uint8_t tk_pb[1600];
    ps5_pb_enc_t tp = { tk_pb, 0, sizeof(tk_pb), 0 };
    pb_put_u32(&tp, 1, TK_MSG_BIG);
    pb_put_bytes(&tp, 2, big_pb, bp.len);
    if (tp.err) return -1;

    /* Send BIG unfragmented up to the advertised mtu=1454 (max sid_len=79 -> 1436 bytes). */
    printf("[*] %s: Takion sending BIG (len=%zu, sid_len=%zu)\n",
           PS5_PLUGIN_ID, tp.len + 26, strlen(s->session_id));
    if (tp.len + 26 <= 1454) {
        return ps5_tk_send_message_data(s, 1, tk_pb, tp.len);
    }
    size_t first_chunk = 1400 - 26;
    uint8_t pkt[1400];
    memset(pkt, 0, 26);
    pkt[0] = PS5_PKT_CONTROL;
    ps5_put_u32_be(pkt + 1, s->tag_remote);
    pkt[13] = PS5_CHUNK_DATA;
    pkt[14] = 0x02; /* non-final begin fragment */
    ps5_put_u16_be(pkt + 15, (uint16_t)(4 + 9 + first_chunk));
    ps5_put_u32_be(pkt + 17, s->seq_local++);
    ps5_put_u16_be(pkt + 21, 1);
    memcpy(pkt + 26, tk_pb, first_chunk);
    if (ps5_tk_send_raw(s, pkt, 26 + first_chunk) != 0) return -1;

    size_t rem = tp.len - first_chunk;
    memset(pkt, 0, 26);
    pkt[0] = PS5_PKT_CONTROL;
    ps5_put_u32_be(pkt + 1, s->tag_remote);
    pkt[13] = PS5_CHUNK_DATA;
    pkt[14] = 0x01; /* final end fragment */
    ps5_put_u16_be(pkt + 15, (uint16_t)(4 + 9 + rem));
    ps5_put_u32_be(pkt + 17, s->seq_local++);
    ps5_put_u16_be(pkt + 21, 1);
    memcpy(pkt + 26, tk_pb + first_chunk, rem);
    return ps5_tk_send_raw(s, pkt, 26 + rem);
}

PLG_FN int ps5_tk_send_streaminfo_ack(ps5_session_t *s) {
    uint8_t tk_pb[8];
    ps5_pb_enc_t tp = { tk_pb, 0, sizeof(tk_pb), 0 };
    pb_put_u32(&tp, 1, TK_MSG_STREAMINFOACK);
    if (tp.err) return -1;
    return ps5_tk_send_message_data(s, 9, tk_pb, tp.len);
}

PLG_FN int ps5_tk_send_controller_conn(ps5_session_t *s) {
    uint8_t cc_pb[16];
    ps5_pb_enc_t cp = { cc_pb, 0, sizeof(cc_pb), 0 };
    pb_put_u32(&cp, 2, 1); /* connected = true */
    pb_put_u32(&cp, 3, 6); /* ControllerType = DUALSENSE */
    if (cp.err) return -1;

    uint8_t tk_pb[32];
    ps5_pb_enc_t tp = { tk_pb, 0, sizeof(tk_pb), 0 };
    pb_put_u32(&tp, 1, TK_MSG_CONTROLLERCONNECTION);
    pb_put_bytes(&tp, 22, cc_pb, cp.len);
    if (tp.err) return -1;
    return ps5_tk_send_message_data(s, 1, tk_pb, tp.len);
}

PLG_FN int ps5_tk_send_heartbeat(ps5_session_t *s) {
    uint8_t tk_pb[8];
    ps5_pb_enc_t tp = { tk_pb, 0, sizeof(tk_pb), 0 };
    pb_put_u32(&tp, 1, TK_MSG_HEARTBEAT);
    if (tp.err) return -1;
    return ps5_tk_send_message_data(s, 1, tk_pb, tp.len);
}

PLG_FN int ps5_tk_send_disconnect(ps5_session_t *s) {
    uint8_t dp_pb[32];
    ps5_pb_enc_t dp = { dp_pb, 0, sizeof(dp_pb), 0 };
    pb_put_str(&dp, 1, "Client Disconnecting");
    if (dp.err) return -1;

    uint8_t tk_pb[48];
    ps5_pb_enc_t tp = { tk_pb, 0, sizeof(tk_pb), 0 };
    pb_put_u32(&tp, 1, TK_MSG_DISCONNECT);
    pb_put_bytes(&tp, 10, dp_pb, dp.len);
    if (tp.err) return -1;
    return ps5_tk_send_message_data(s, 1, tk_pb, tp.len);
}

PLG_FN int ps5_tk_send_feedback_packet(ps5_session_t *s, uint8_t *buf, size_t buf_sz) {
    if (!s->gk_ready || buf_sz < 0x0c) return -1;
    size_t payload_sz = buf_sz - 0x0c;
    uint64_t key_pos = 0;
    if (ps5_tk_advance_key_pos(s, payload_sz + 16, &key_pos) != 0) return -1;

    ps5_gkcrypt_crypt(&s->gk_local, key_pos + 16, buf + 0x0c, payload_sz);
    ps5_put_u32_be(buf + 4, (uint32_t)key_pos);
    memset(buf + 8, 0, 4);
    ps5_gkcrypt_gmac(&s->gk_local, key_pos, buf, buf_sz, buf + 8);
    return ps5_tk_send_raw(s, buf, buf_sz);
}

PLG_FN int ps5_tk_send_feedback_state(ps5_session_t *s) {
    if (s->state != PS5_SESS_CONNECTED) return -1;
    uint8_t buf[0x0c + 28];
    buf[0] = PS5_PKT_FEEDBACK_STATE;
    ps5_put_u16_be(buf + 1, s->state_seq++);
    buf[3] = 0;
    memset(buf + 4, 0, 8);
    ps5_format_feedback_state_v12(buf + 0x0c);
    s->next_fb_ms = plg_mono_ms() + PS5_FEEDBACK_INTERVAL_MS;
    return ps5_tk_send_feedback_packet(s, buf, sizeof(buf));
}

PLG_FN int ps5_tk_send_history_packet(ps5_session_t *s, uint16_t seq_num, uint8_t count,
                                      const uint8_t *payload, size_t payload_sz) {
    if (s->state != PS5_SESS_CONNECTED || payload_sz > 32) return -1;
    uint8_t buf[0x0c + 32];
    buf[0] = PS5_PKT_FEEDBACK_HISTORY;
    ps5_put_u16_be(buf + 1, seq_num);
    buf[3] = count ? (uint8_t)(count - 1) : 0;
    memset(buf + 4, 0, 8);
    memcpy(buf + 0x0c, payload, payload_sz);
    return ps5_tk_send_feedback_packet(s, buf, 0x0c + payload_sz);
}

/* =========================================================================
 * Session Lifecycle, Pumping & User Actions
 * ========================================================================= */
PLG_FN void ps5_session_close(ps5_session_t *s) {
    if (s->state == PS5_SESS_CONNECTED && s->gk_ready) {
        (void)ps5_tk_send_disconnect(s);
    }
    if (s->ctrl_fd >= 0) { close(s->ctrl_fd); s->ctrl_fd = -1; }
    if (s->udp_fd >= 0) { close(s->udp_fd); s->udp_fd = -1; }
    s->state = PS5_SESS_CLOSED;
    s->gk_ready = 0;
    s->have_session_id = 0;
    s->buttons = 0;
    s->hist_last_len = 0;
}

PLG_FN int ps5_session_open(ps5_session_t *s, const char *host, int sess_port, int stream_port,
                            const ps5_creds_t *creds, int timeout_ms, char *err, size_t err_sz) {
    ps5_session_close(s);
    ps5_session_init(s);

    if (!creds || !creds->valid) {
        snprintf(err, err_sz, "PS5 credentials not paired or incomplete");
        return -1;
    }
    snprintf(s->host, sizeof(s->host), "%s", host);
    s->sess_port = sess_port;
    s->stream_port = stream_port;
    s->creds = *creds;

    /* 1. HTTP GET /sie/ps5/rp/sess/init */
    int fd = plg_tcp_connect(host, sess_port, timeout_ms < 2500 ? timeout_ms : 2500);
    if (fd < 0) {
        snprintf(err, err_sz, "Cannot connect to PS5 Remote Play port %d (is PS5 awake?)", sess_port);
        return -1;
    }

    char rk_hex[36];
    ps5_hex_encode((const uint8_t *)creds->regist_key, strlen(creds->regist_key), rk_hex);

    char req[768];
    int rlen = snprintf(req, sizeof(req),
                        "GET /sie/ps5/rp/sess/init HTTP/1.1\r\n"
                        "Host: %s:%d\r\n"
                        "User-Agent: remoteplay Windows\r\n"
                        "Connection: close\r\n"
                        "Content-Length: 0\r\n"
                        "RP-Registkey: %s\r\n"
                        "Rp-Version: 1.0\r\n\r\n",
                        host, sess_port, rk_hex);
    if (rlen <= 0 || plg_send_all(fd, req, (size_t)rlen) != 0) {
        close(fd);
        snprintf(err, err_sz, "Failed sending session init request");
        return -1;
    }

    uint8_t resp[2048];
    int status = 0;
    size_t hdr_end = 0, body_len = 0;
    if (ps5_http_read_response(fd, resp, sizeof(resp), timeout_ms, &status, &hdr_end, &body_len) < 0) {
        close(fd);
        snprintf(err, err_sz, "Timed out reading session init response");
        return -1;
    }
    close(fd);
    if (hdr_end < sizeof(resp)) resp[hdr_end - 1] = '\0';

    if (status != 200) {
        char reason[32] = "";
        ps5_http_header((const char *)resp, "RP-Application-Reason", reason, sizeof(reason));
        if (!ps5_map_app_reason(reason, err, err_sz)) {
            snprintf(err, err_sz, "PS5 refused session init (HTTP %d)", status);
        }
        return -1;
    }

    char nonce_b64[48] = "";
    uint8_t nonce[16];
    ps5_http_header((const char *)resp, "RP-Nonce", nonce_b64, sizeof(nonce_b64));
    if (!nonce_b64[0] || ps5_base64_decode(nonce_b64, nonce, sizeof(nonce)) != 16) {
        snprintf(err, err_sz, "Missing or invalid RP-Nonce in session init response");
        return -1;
    }
    ps5_rpcrypt_init_auth(&s->rc, nonce, creds->morning);
    /* Match chiaki-ng: PS4/PS5 ctrl listener needs a brief settle beat after /sess/init. */
    usleep(10000);

    /* 2. HTTP GET /sie/ps5/rp/sess/ctrl (kept open for binary control stream) */
    s->ctrl_ctr_local = 0;
    s->ctrl_ctr_remote = 0;

    uint8_t auth_plain[16];
    memset(auth_plain, 0, sizeof(auth_plain));
    memcpy(auth_plain, creds->regist_key, strlen(creds->regist_key));

    uint8_t did_plain[32] = {0x00, 0x18, 0x00, 0x00, 0x00, 0x07, 0x00, 0x40, 0x00, 0x80};
    if (plg_random(did_plain + 10, 16) != 0) memset(did_plain + 10, 0x33, 16);

    static const uint8_t os_plain[10] = {'W','i','n','1','0','.','0','.','0',0};
    static const uint8_t br_plain[4]  = {0, 0, 0, 0};
    static const uint8_t st_plain[4]  = {1, 0, 0, 0};

    char auth_b64[40], did_b64[64], os_b64[32], br_b64[16], st_b64[16];
    if (ps5_ctrl_encrypt_hdr_b64(s, auth_plain, sizeof(auth_plain), auth_b64, sizeof(auth_b64)) != 0 ||
        ps5_ctrl_encrypt_hdr_b64(s, did_plain, sizeof(did_plain), did_b64, sizeof(did_b64)) != 0 ||
        ps5_ctrl_encrypt_hdr_b64(s, os_plain, sizeof(os_plain), os_b64, sizeof(os_b64)) != 0 ||
        ps5_ctrl_encrypt_hdr_b64(s, br_plain, sizeof(br_plain), br_b64, sizeof(br_b64)) != 0 ||
        ps5_ctrl_encrypt_hdr_b64(s, st_plain, sizeof(st_plain), st_b64, sizeof(st_b64)) != 0) {
        snprintf(err, err_sz, "Failed encrypting ctrl headers");
        return -1;
    }

    int clen = snprintf(req, sizeof(req),
                        "GET /sie/ps5/rp/sess/ctrl HTTP/1.1\r\n"
                        "Host: %s:%d\r\n"
                        "User-Agent: remoteplay Windows\r\n"
                        "Connection: keep-alive\r\n"
                        "Content-Length: 0\r\n"
                        "RP-Auth: %s\r\n"
                        "RP-Version: 1.0\r\n"
                        "RP-Did: %s\r\n"
                        "RP-ControllerType: 3\r\n"
                        "RP-ClientType: 11\r\n"
                        "RP-OSType: %s\r\n"
                        "RP-ConPath: 1\r\n"
                        "RP-PadProcNo: 3\r\n"
                        "RP-StartBitrate: %s\r\n"
                        "RP-StreamingType: %s\r\n\r\n",
                        host, sess_port, auth_b64, did_b64, os_b64, br_b64, st_b64);
    if (clen <= 0 || (size_t)clen >= sizeof(req)) {
        snprintf(err, err_sz, "Internal ctrl request overflow");
        return -1;
    }

    int cfd = -1;
    size_t used = 0, chdr_end = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        int cto = (attempt == 0 && timeout_ms > 1000) ? 1000 : timeout_ms;
        cfd = plg_tcp_connect(host, sess_port, cto < 2500 ? cto : 2500);
        if (cfd < 0) {
            snprintf(err, err_sz, "Cannot connect PS5 ctrl channel on port %d", sess_port);
            return -1;
        }
        if (plg_send_all(cfd, req, (size_t)clen) != 0) {
            close(cfd);
            snprintf(err, err_sz, "Failed sending ctrl request");
            return -1;
        }

        /* Read only HTTP headers of /ctrl; any trailing binary frames stay in ctrl_rx. */
        used = 0;
        chdr_end = 0;
        uint64_t deadline = plg_mono_ms() + (uint64_t)cto;
        int eof_or_err = 0;
        while (used + 1 < sizeof(s->ctrl_rx)) {
            int64_t rem = (int64_t)(deadline - plg_mono_ms());
            if (rem <= 0) break;
            struct pollfd pfd = { .fd = cfd, .events = POLLIN };
            int pr = poll(&pfd, 1, (int)(rem > 400 ? 400 : rem));
            if (pr < 0) { if (errno == EINTR) continue; eof_or_err = 1; break; }
            if (pr == 0) continue;
            ssize_t n = recv(cfd, s->ctrl_rx + used, sizeof(s->ctrl_rx) - 1 - used, 0);
            if (n <= 0) { eof_or_err = 1; break; }
            used += (size_t)n;
            s->ctrl_rx[used] = '\0';
            char *sep = strstr((char *)s->ctrl_rx, "\r\n\r\n");
            if (sep) {
                chdr_end = (size_t)(sep - (char *)s->ctrl_rx) + 4;
                break;
            }
        }
        if (chdr_end > 0) break;
        close(cfd);
        cfd = -1;
        if (eof_or_err && attempt == 1) break;
    }
    if (chdr_end == 0 || cfd < 0) {
        snprintf(err, err_sz, "Timed out reading ctrl HTTP response");
        return -1;
    }

    int cstat = 0;
    if (strncmp((const char *)s->ctrl_rx, "HTTP/", 5) == 0) {
        const char *sp = strchr((const char *)s->ctrl_rx, ' ');
        if (sp) cstat = (int)strtol(sp + 1, NULL, 10);
    }
    s->ctrl_rx[chdr_end - 1] = '\0';
    if (cstat != 200) {
        char reason[32] = "";
        ps5_http_header((const char *)s->ctrl_rx, "RP-Application-Reason", reason, sizeof(reason));
        close(cfd);
        if (!ps5_map_app_reason(reason, err, err_sz)) {
            snprintf(err, err_sz, "PS5 rejected ctrl stream (HTTP %d)", cstat);
        }
        return -1;
    }

    char srv_type_b64[48] = "";
    uint8_t srv_type_enc[16], srv_type_dec[16];
    ps5_http_header((const char *)s->ctrl_rx, "RP-Server-Type", srv_type_b64, sizeof(srv_type_b64));
    if (srv_type_b64[0]) {
        int st_dec_len = ps5_base64_decode(srv_type_b64, srv_type_enc, sizeof(srv_type_enc));
        if (st_dec_len == 16) {
            ps5_rpcrypt_crypt(&s->rc, s->ctrl_ctr_remote++, srv_type_enc, srv_type_dec, sizeof(srv_type_dec), 0);
        } else {
            printf("[*] %s: unexpected RP-Server-Type decoded len=%d\n", PS5_PLUGIN_ID, st_dec_len);
        }
    }

    /* Shift any pre-buffered ctrl frames left */
    size_t trailing = used - chdr_end;
    if (trailing > 0) memmove(s->ctrl_rx, s->ctrl_rx + chdr_end, trailing);
    s->ctrl_rx_len = trailing;
    s->ctrl_fd = cfd;

    /* 3. Connected UDP socket for Takion (port 9296) */
    struct in_addr addr;
    if (plg_resolve_ipv4(host, &addr) != 0) {
        ps5_session_close(s);
        snprintf(err, err_sz, "Cannot resolve PS5 host %s", host);
        return -1;
    }
    int ufd = socket(AF_INET, SOCK_DGRAM, 0);
    if (ufd < 0) {
        ps5_session_close(s);
        snprintf(err, err_sz, "Cannot create UDP socket");
        return -1;
    }
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)stream_port);
    sin.sin_addr = addr;
    if (connect(ufd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
        close(ufd);
        ps5_session_close(s);
        snprintf(err, err_sz, "Cannot connect UDP socket for Takion");
        return -1;
    }
    s->udp_fd = ufd;

    if (plg_random(&s->tag_local, sizeof(s->tag_local)) != 0 || s->tag_local == 0) {
        s->tag_local = 0x13572468U;
    }
    s->seq_local = s->tag_local;
    s->state = PS5_SESS_WAIT_CTRL;
    s->state_enter_ms = plg_mono_ms();
    s->last_rx_ms = s->state_enter_ms;
    s->last_cmd_ms = s->state_enter_ms;
    return 0;
}

PLG_FN void ps5_session_handle_ctrl_frame(ps5_session_t *s, uint16_t type, uint8_t *payload, size_t len) {
    if (type == PS5_CTRL_HEARTBEAT_REQ) {
        (void)ps5_ctrl_send_msg(s, PS5_CTRL_HEARTBEAT_RESP, NULL, 0);
    } else if (type == PS5_CTRL_SESSION_ID) {
        if (len > 1) {
            size_t slen = len - 1;
            if (slen >= sizeof(s->session_id)) slen = sizeof(s->session_id) - 1;
            memcpy(s->session_id, payload + 1, slen);
            s->session_id[slen] = '\0';
            s->have_session_id = 1;
            printf("[*] %s: ctrl SESSION_ID received (len=%zu)\n", PS5_PLUGIN_ID, slen);
            ps5_ctrl_send_post_session_id(s);
        } else {
            printf("[-] %s: ctrl SESSION_ID empty (len=%zu)\n", PS5_PLUGIN_ID, len);
        }
    } else if (type == PS5_CTRL_LOGIN_PIN_REQ) {
        s->login_pin_requested = 1;
        if (!ps5_valid_login_pin(s->creds.login_pin)) {
            ps5_session_set_err(s, "PS5 requires 4-digit console login_pin (configure in plugin settings)");
            return;
        }
        (void)ps5_ctrl_send_msg(s, PS5_CTRL_LOGIN_PIN_RESP, (const uint8_t *)s->creds.login_pin, 4);
    } else if (type == PS5_CTRL_LOGIN) {
        if (len >= 1 && payload[0] != 0) {
            s->login_pin_failed = 1;
            ps5_session_set_err(s, "PS5 rejected console login_pin");
            return;
        }
        s->login_ok = 1;
    } else if (type == PS5_CTRL_KEYBOARD_OPEN) {
        s->keyboard_open = 1;
    } else if (type == PS5_CTRL_KEYBOARD_CLOSE) {
        s->keyboard_open = 0;
    } else if (s->state == PS5_SESS_WAIT_CTRL) {
        printf("[*] %s: ctrl frame type=0x%04x len=%zu (state=WAIT_CTRL)\n", PS5_PLUGIN_ID, type, len);
    }
}

PLG_FN void ps5_session_handle_tk_data(ps5_session_t *s, const uint8_t *pb, size_t pb_len) {
    ps5_tk_parsed_t msg;
    if (ps5_tk_decode(pb, pb_len, &msg) != 0) {
        if (s->state != PS5_SESS_CONNECTED) {
            printf("[-] %s: failed decoding Takion message (state=%s, len=%zu)\n",
                   PS5_PLUGIN_ID, ps5_sess_state_name(s->state), pb_len);
        }
        return;
    }

    if (msg.type == TK_MSG_BANG && s->state == PS5_SESS_TK_BIG) {
        if (!msg.version_accepted || !msg.encrypted_key_accepted || msg.ecdh_pub_len < 65 || msg.ecdh_sig_len != 32) {
            ps5_session_set_err(s, "PS5 rejected Takion BIG handshake");
            return;
        }
        uint8_t exp_sig[32];
        ps5_hmac_sha256(s->handshake_key, sizeof(s->handshake_key), msg.ecdh_pub, msg.ecdh_pub_len, exp_sig);
        if (ps5_ct_memcmp(exp_sig, msg.ecdh_sig, 32) != 0) {
            ps5_session_set_err(s, "BANG ECDH signature mismatch");
            return;
        }
        if (ps5_ecdh_shared(s->ecdh_priv, msg.ecdh_pub, msg.ecdh_pub_len, s->ecdh_secret) != 0) {
            ps5_session_set_err(s, "BANG ECDH shared secret derivation failed");
            return;
        }
        ps5_gkcrypt_init(&s->gk_local, 2, s->handshake_key, s->ecdh_secret);
        ps5_gkcrypt_init(&s->gk_remote, 3, s->handshake_key, s->ecdh_secret);
        s->gk_ready = 1;
        s->key_pos_local = 0;
        s->state = PS5_SESS_TK_STREAMINFO;
        s->state_enter_ms = plg_mono_ms();
        printf("[*] %s: Takion BANG accepted, waiting for STREAMINFO\n", PS5_PLUGIN_ID);
    } else if (msg.type == TK_MSG_STREAMINFO && s->state == PS5_SESS_TK_STREAMINFO) {
        (void)ps5_tk_send_streaminfo_ack(s);
        (void)ps5_tk_send_controller_conn(s);
        uint64_t now = plg_mono_ms();
        s->state = PS5_SESS_CONNECTED;
        s->next_hb_ms = now + PS5_HEARTBEAT_INTERVAL_MS;
        s->next_fb_ms = now + 20;
        s->next_cg_ms = now + PS5_FEEDBACK_INTERVAL_MS;
        s->av_rx_count = 0;
    } else if (msg.type == TK_MSG_DISCONNECT) {
        char ebuf[192];
        snprintf(ebuf, sizeof(ebuf), "PS5 disconnected session: %s",
                 msg.disconnect_reason[0] ? msg.disconnect_reason : "remote disconnect");
        ps5_session_set_err(s, ebuf);
    } else if (s->state != PS5_SESS_CONNECTED) {
        printf("[*] %s: ignoring Takion msg type=%u in state=%s (len=%zu)\n",
               PS5_PLUGIN_ID, msg.type, ps5_sess_state_name(s->state), pb_len);
    }
}

PLG_FN void ps5_session_handle_udp(ps5_session_t *s, uint8_t *pkt, size_t len) {
    if (len < 1) return;
    uint8_t ptype = pkt[0] & 0x0f;
    if (ptype == PS5_PKT_VIDEO || ptype == PS5_PKT_AUDIO) {
        s->av_rx_count++;
        return;
    }
    if (len < 17 || ptype != PS5_PKT_CONTROL) return;

    if (s->gk_ready) {
        uint8_t got_mac[4], exp_mac[4];
        memcpy(got_mac, pkt + 5, 4);
        uint32_t kpos = ps5_get_u32_be(pkt + 9);
        memset(pkt + 5, 0, 8);
        ps5_gkcrypt_gmac(&s->gk_remote, kpos, pkt, len, exp_mac);
        if (ps5_ct_memcmp(got_mac, exp_mac, 4) != 0) {
            if (s->state != PS5_SESS_CONNECTED) {
                printf("[-] %s: Takion UDP GMAC mismatch (state=%s, len=%zu, kpos=%u)\n",
                       PS5_PLUGIN_ID, ps5_sess_state_name(s->state), len, kpos);
            }
            return;
        }
    }

    uint8_t chunk = pkt[13];
    uint16_t chunk_sz = ps5_get_u16_be(pkt + 15);
    if (chunk_sz < 4 || (size_t)(13 + chunk_sz) > len) return;
    const uint8_t *cbody = pkt + 17;
    size_t clen = chunk_sz - 4;

    if (chunk == PS5_CHUNK_INIT_ACK && s->state == PS5_SESS_TK_INIT && clen >= 0x10 + 32) {
        uint32_t tr = ps5_get_u32_be(cbody);
        if (tr == 0) return;
        s->tag_remote = tr;
        s->seq_remote = tr;
        memcpy(s->cookie, cbody + 0x10, 32);
        s->state = PS5_SESS_TK_COOKIE;
        s->state_enter_ms = plg_mono_ms();
        s->retry_count = 0;
        s->next_retry_ms = s->state_enter_ms + 1500;
        printf("[*] %s: Takion INIT_ACK received, sending COOKIE\n", PS5_PLUGIN_ID);
        (void)ps5_tk_send_cookie(s);
    } else if (chunk == PS5_CHUNK_COOKIE_ACK && s->state == PS5_SESS_TK_COOKIE) {
        s->state = PS5_SESS_TK_BIG;
        s->state_enter_ms = plg_mono_ms();
        printf("[*] %s: Takion COOKIE_ACK received, starting BIG handshake\n", PS5_PLUGIN_ID);
        if (ps5_tk_send_big(s) != 0) {
            ps5_session_set_err(s, "Failed sending Takion BIG handshake");
        }
    } else if (chunk == PS5_CHUNK_DATA && clen >= 9) {
        uint32_t rseq = ps5_get_u32_be(cbody);
        uint8_t dtype = cbody[8];
        s->seq_remote = rseq;
        if (dtype == 0 && clen > 9) {
            ps5_session_handle_tk_data(s, cbody + 9, clen - 9);
        } else if (dtype != 0 && s->state != PS5_SESS_CONNECTED) {
            printf("[*] %s: skipping Takion DATA dtype=%u (state=%s, clen=%zu)\n",
                   PS5_PLUGIN_ID, dtype, ps5_sess_state_name(s->state), clen);
        }
        (void)ps5_tk_send_data_ack(s, rseq);
    }
}

PLG_FN void ps5_session_pump_ctrl_frames(ps5_session_t *s) {
    while (s->ctrl_rx_len >= 8) {
        uint32_t plen = ps5_get_u32_be(s->ctrl_rx);
        uint16_t mtype = ps5_get_u16_be(s->ctrl_rx + 4);
        if (plen > 4096) {
            ps5_session_set_err(s, "Malformed ctrl frame from PS5");
            return;
        }
        if (s->ctrl_rx_len < 8 + (size_t)plen) break;
        uint8_t dec[4096];
        if (plen > 0) {
            ps5_rpcrypt_crypt(&s->rc, s->ctrl_ctr_remote++, s->ctrl_rx + 8, dec, plen, 0);
        }
        size_t consumed = 8 + (size_t)plen;
        size_t rem = s->ctrl_rx_len - consumed;
        if (rem > 0) memmove(s->ctrl_rx, s->ctrl_rx + consumed, rem);
        s->ctrl_rx_len = rem;
        ps5_session_handle_ctrl_frame(s, mtype, dec, plen);
        if (s->state == PS5_SESS_ERROR) return;
    }
}

/* Non-blocking step: drains readable ctrl/udp sockets and fires due timers. */
PLG_FN void ps5_session_pump(ps5_session_t *s) {
    if (s->state == PS5_SESS_CLOSED || s->state == PS5_SESS_ERROR) return;

    if (s->ctrl_rx_len > 0) {
        ps5_session_pump_ctrl_frames(s);
        if (s->state == PS5_SESS_ERROR || s->state == PS5_SESS_CLOSED) return;
    }

    if (s->ctrl_fd >= 0) {
        for (int iter = 0; iter < 8; iter++) {
            ssize_t n = recv(s->ctrl_fd, s->ctrl_rx + s->ctrl_rx_len,
                             sizeof(s->ctrl_rx) - s->ctrl_rx_len, MSG_DONTWAIT);
            if (n > 0) {
                s->ctrl_rx_len += (size_t)n;
                s->last_rx_ms = plg_mono_ms();
                ps5_session_pump_ctrl_frames(s);
                if (s->state == PS5_SESS_ERROR || s->ctrl_rx_len >= sizeof(s->ctrl_rx)) break;
            } else {
                if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    ps5_session_set_err(s, "PS5 ctrl connection closed");
                }
                break;
            }
        }
    }
    if (s->state != PS5_SESS_ERROR && s->udp_fd >= 0) {
        uint8_t udp_buf[2048];
        for (int iter = 0; iter < 128; iter++) {
            ssize_t n = recv(s->udp_fd, udp_buf, sizeof(udp_buf), MSG_DONTWAIT);
            if (n <= 0) break;
            s->last_rx_ms = plg_mono_ms();
            ps5_session_handle_udp(s, udp_buf, (size_t)n);
            if (s->state == PS5_SESS_ERROR) break;
        }
    }

    if (s->state == PS5_SESS_ERROR || s->state == PS5_SESS_CLOSED) return;
    uint64_t now = plg_mono_ms();

    /* Transition WAIT_CTRL -> TK_INIT once session_id arrived & PIN check isn't pending */
    if (s->state == PS5_SESS_WAIT_CTRL && s->have_session_id &&
        (!s->login_pin_requested || s->login_ok)) {
        s->state = PS5_SESS_TK_INIT;
        s->state_enter_ms = now;
        s->retry_count = 0;
        s->next_retry_ms = now + 1500;
        (void)ps5_tk_send_init(s);
    }

    if (s->state == PS5_SESS_TK_INIT && now >= s->next_retry_ms) {
        if (++s->retry_count >= 3) {
            ps5_session_set_err(s, "Takion UDP handshake timed out waiting for INIT_ACK");
            return;
        }
        s->next_retry_ms = now + 1500;
        (void)ps5_tk_send_init(s);
    } else if (s->state == PS5_SESS_TK_COOKIE && now >= s->next_retry_ms) {
        if (++s->retry_count >= 3) {
            ps5_session_set_err(s, "Takion UDP handshake timed out waiting for COOKIE_ACK");
            return;
        }
        s->next_retry_ms = now + 1500;
        (void)ps5_tk_send_cookie(s);
    } else if ((s->state == PS5_SESS_WAIT_CTRL || s->state == PS5_SESS_TK_BIG ||
                s->state == PS5_SESS_TK_STREAMINFO) && now - s->state_enter_ms > 5000) {
        char ebuf[192];
        if (s->state == PS5_SESS_WAIT_CTRL) {
            snprintf(ebuf, sizeof(ebuf),
                     "PS5 Remote Play handshake timed out in WAIT_CTRL (session_id=%d, pin_req=%d, login_ok=%d)",
                     s->have_session_id, s->login_pin_requested, s->login_ok);
        } else if (s->state == PS5_SESS_TK_BIG) {
            snprintf(ebuf, sizeof(ebuf),
                     "PS5 Remote Play handshake timed out in TK_BIG waiting for BANG");
        } else {
            snprintf(ebuf, sizeof(ebuf),
                     "PS5 Remote Play handshake timed out in TK_STREAMINFO waiting for STREAMINFO");
        }
        ps5_session_set_err(s, ebuf);
        return;
    }

    if (s->state == PS5_SESS_CONNECTED) {
        if (now >= s->next_hb_ms) {
            (void)ps5_tk_send_heartbeat(s);
            s->next_hb_ms = now + PS5_HEARTBEAT_INTERVAL_MS;
        }
        if (now >= s->next_fb_ms) {
            (void)ps5_tk_send_feedback_state(s);
        }
        if (now >= s->next_cg_ms) {
            uint16_t rec = s->av_rx_count > 0xffffU ? 0xffffU : (uint16_t)s->av_rx_count;
            s->av_rx_count = 0;
            (void)ps5_tk_send_congestion(s, rec, 0);
            s->next_cg_ms = now + PS5_FEEDBACK_INTERVAL_MS;
        }
        static const uint64_t tail_ms[4] = {20, 50, 100, 200};
        if (s->hist_last_len > 0 && s->hist_tail_idx < 4 &&
            now >= s->hist_last_sent_ms + tail_ms[s->hist_tail_idx]) {
            s->hist_tail_idx++;
            (void)ps5_tk_send_history_packet(s, s->hist_last_seq, s->hist_last_count,
                                             s->hist_last_pkt, s->hist_last_len);
        }
    }
}

PLG_FN int ps5_session_next_timeout_ms(const ps5_session_t *s) {
    if (s->state == PS5_SESS_CLOSED || s->state == PS5_SESS_ERROR) return -1;
    uint64_t now = plg_mono_ms();
    uint64_t soonest = now + 500;
    if (s->state == PS5_SESS_WAIT_CTRL || s->state == PS5_SESS_TK_BIG || s->state == PS5_SESS_TK_STREAMINFO) {
        uint64_t t = s->state_enter_ms + 5050;
        if (t < soonest) soonest = t;
    }
    if (s->state == PS5_SESS_TK_INIT || s->state == PS5_SESS_TK_COOKIE) {
        if (s->next_retry_ms < soonest) soonest = s->next_retry_ms;
    }
    if (s->state == PS5_SESS_CONNECTED) {
        if (s->next_hb_ms < soonest) soonest = s->next_hb_ms;
        if (s->next_fb_ms < soonest) soonest = s->next_fb_ms;
        if (s->next_cg_ms < soonest) soonest = s->next_cg_ms;
        static const uint64_t tail_ms[4] = {20, 50, 100, 200};
        if (s->hist_last_len > 0 && s->hist_tail_idx < 4) {
            uint64_t t = s->hist_last_sent_ms + tail_ms[s->hist_tail_idx];
            if (t < soonest) soonest = t;
        }
    }
    return soonest > now ? (int)(soonest - now) : 0;
}

PLG_FN int ps5_session_wait_connected(ps5_session_t *s, int timeout_ms, char *err, size_t err_sz) {
    uint64_t deadline = plg_mono_ms() + (uint64_t)timeout_ms;
    while (s->state != PS5_SESS_CONNECTED && s->state != PS5_SESS_ERROR && s->state != PS5_SESS_CLOSED) {
        ps5_session_pump(s);
        if (s->state == PS5_SESS_CONNECTED || s->state == PS5_SESS_ERROR || s->state == PS5_SESS_CLOSED) break;
        int64_t rem = (int64_t)(deadline - plg_mono_ms());
        if (rem <= 0) {
            ps5_session_set_err(s, "Timed out completing Remote Play stream handshake");
            break;
        }
        int wt = ps5_session_next_timeout_ms(s);
        if (wt < 0 || wt > rem) wt = (int)rem;
        if (wt > 50) wt = 50;
        struct pollfd pfds[2];
        int nfds = 0;
        if (s->ctrl_fd >= 0) pfds[nfds++] = (struct pollfd){ .fd = s->ctrl_fd, .events = POLLIN };
        if (s->udp_fd >= 0)  pfds[nfds++] = (struct pollfd){ .fd = s->udp_fd,  .events = POLLIN };
        if (nfds > 0) (void)poll(pfds, (nfds_t)nfds, wt);
    }
    if (s->state == PS5_SESS_CONNECTED) return 0;
    snprintf(err, err_sz, "%s", s->last_err[0] ? s->last_err : "Session closed");
    ps5_session_close(s);
    return -1;
}

PLG_FN int ps5_session_set_button(ps5_session_t *s, uint32_t btn_mask, int pressed) {
    if (s->state != PS5_SESS_CONNECTED) return -1;
    uint8_t ev_bytes[3];
    size_t ev_len = ps5_encode_history_event(btn_mask, pressed, ev_bytes);
    if (ev_len == 0) return -1;

    if (pressed) s->buttons |= btn_mask;
    else s->buttons &= ~btn_mask;
    s->last_cmd_ms = plg_mono_ms();

    /* Sony Remote Play expects newest event first at offset 0 of FeedbackHistory. */
    size_t keep = s->hist_ring_count < PS5_HIST_MAX_EVENTS ? s->hist_ring_count : PS5_HIST_MAX_EVENTS - 1;
    if (keep > 0) memmove(&s->hist_ring[1], &s->hist_ring[0], sizeof(ps5_hist_ev_t) * keep);
    memcpy(s->hist_ring[0].bytes, ev_bytes, ev_len);
    s->hist_ring[0].len = (uint8_t)ev_len;
    s->hist_ring_count = keep + 1;

    size_t plen = 0;
    for (size_t i = 0; i < s->hist_ring_count && plen + s->hist_ring[i].len <= sizeof(s->hist_last_pkt); i++) {
        memcpy(s->hist_last_pkt + plen, s->hist_ring[i].bytes, s->hist_ring[i].len);
        plen += s->hist_ring[i].len;
    }
    s->hist_last_len = plen;
    s->hist_last_count = (uint8_t)s->hist_ring_count;
    s->hist_last_seq = s->hist_seq++;
    s->hist_last_sent_ms = s->last_cmd_ms;
    s->hist_tail_idx = 0;

    return ps5_tk_send_history_packet(s, s->hist_last_seq, s->hist_last_count,
                                       s->hist_last_pkt, s->hist_last_len);
}

PLG_FN int ps5_session_go_home(ps5_session_t *s) {
    if (s->ctrl_fd < 0) return -1;
    static const uint8_t payload[16] = {0x00, 0xff};
    s->last_cmd_ms = plg_mono_ms();
    return ps5_ctrl_send_msg(s, PS5_CTRL_GO_HOME, payload, sizeof(payload));
}

PLG_FN int ps5_session_goto_bed(ps5_session_t *s) {
    if (s->ctrl_fd < 0) return -1;
    s->last_cmd_ms = plg_mono_ms();
    return ps5_ctrl_send_msg(s, PS5_CTRL_GOTO_BED, NULL, 0);
}

PLG_FN int ps5_session_send_text(ps5_session_t *s, const char *text, int accept) {
    if (s->ctrl_fd < 0 || !text) return -1;
    size_t len = strlen(text);
    if (len > 512) len = 512;
    s->last_cmd_ms = plg_mono_ms();
    if (ps5_ctrl_send_msg(s, PS5_CTRL_KEYBOARD_TEXT, (const uint8_t *)text, len) != 0) return -1;
    if (accept) return ps5_ctrl_send_msg(s, PS5_CTRL_KEYBOARD_ACCEPT, NULL, 0);
    return 0;
}

#endif
