/* Host self-check: key names, app links, and the generated client key and certificate.
 * Build BearSSL for the host once, then:
 *   gcc -I<bearssl>/inc android-tv/test_android_tv.c <host-libbearssl.a> -o /tmp/t && /tmp/t /tmp/atv_id
 * With a directory argument it writes key.der and cert.der there for an openssl check.
 */
#include <assert.h>
#define main atv_main
#include "android_tv.c"
#undef main

static void check_link(const char *in, const char *want) {
    char out[384];
    assert(resolve_app_link(in, out, sizeof(out)) == 0);
    if (strcmp(out, want) != 0) {
        fprintf(stderr, "link '%s' -> '%s', want '%s'\n", in, out, want);
        assert(0);
    }
}

int main(int argc, char **argv) {
    assert(map_google_tv_keycode("HDMI 1") == KEYCODE_TV_INPUT_HDMI_1);
    assert(map_google_tv_keycode("hdmi_4") == KEYCODE_TV_INPUT_HDMI_4);
    assert(map_google_tv_keycode("VolumeMute") == KEYCODE_VOLUME_MUTE);
    assert(map_google_tv_keycode("PowerOn") == KEYCODE_WAKEUP);
    assert(map_google_tv_keycode("PowerOff") == KEYCODE_SLEEP);
    assert(map_google_tv_keycode("PowerToggle") == KEYCODE_POWER);
    assert(map_google_tv_keycode("LastChannel") == KEYCODE_LAST_CHANNEL);
    assert(map_google_tv_keycode("Rev") == KEYCODE_MEDIA_REWIND);
    assert(map_google_tv_keycode("Assist") == KEYCODE_ASSIST);
    assert(map_google_tv_keycode("KEY_HOME") == KEYCODE_HOME);
    assert(map_google_tv_keycode("5") == KEYCODE_5);
    assert(map_google_tv_keycode("keycode:85") == 85);
    assert(map_google_tv_keycode("3D") == KEYCODE_UNKNOWN);
    assert(map_google_tv_keycode("AudioTrack") == 222);
    assert(map_google_tv_keycode("Button 4") == 191);

    check_link("netflix", "https://www.netflix.com/title");
    check_link("com.netflix.ninja", "https://www.netflix.com/title");
    check_link("youtube", "https://www.youtube.com");
    check_link("primevideo", "https://app.primevideo.com");
    check_link("Disney+", "https://www.disneyplus.com");
    check_link("com.plexapp.android", "plex://");
    check_link("kodi", "market://launch?id=org.xbmc.kodi");
    check_link("com.example.app", "market://launch?id=com.example.app");
    check_link("android-app://org.xbmc.kodi", "market://launch?id=org.xbmc.kodi");
    check_link("youtube", "https://www.youtube.com");
    check_link("https://www.netflix.com/title/80057281", "https://www.netflix.com/title/80057281");
    check_link("market://launch?id=com.x.y", "market://launch?id=com.x.y");

    /* Datagram fields: commas, escapes and nested config inside values */
    char v[256];
    const char *dg = "{\"command\":\"app:https://x.tv/a?b=1,2&c=\\\"q\\\"\\/\\u00e9\",\"action\":\"tap\","
                     "\"ts\":12345,\"config\":{\"host\":\"10.0.0.5\"}}";
    extract_json_str(dg, "command", v, sizeof(v));
    assert(strcmp(v, "app:https://x.tv/a?b=1,2&c=\"q\"/\xc3\xa9") == 0);
    extract_json_str(dg, "ts", v, sizeof(v));
    assert(strcmp(v, "12345") == 0);
    extract_json_str(dg, "host", v, sizeof(v));
    assert(strcmp(v, "10.0.0.5") == 0);
    extract_json_str(dg, "pin", v, sizeof(v));
    assert(v[0] == '\0');

    /* The power in the TV's messages (RemoteStart, field 40: tag c2 02) */
    {
        static const struct { const char *msg; int len, want; } m[] = {
            { "\xc2\x02\x02\x08\x01", 5, 1 },
            { "\xc2\x02\x02\x08\x00", 5, 0 },
            { "\xc2\x02\x00", 3, 0 },                                /* false is left out: standby */
            { "\xc2\x02\x03\x08\x80\x01", 6, 1 },                    /* a longer number */
            { "\x42\x02\x08\x07\xc2\x02\x02\x08\x01", 9, 1 },        /* after another field */
            { "\xc2\x02\x02\x08\x01\xc2\x02\x00", 8, 0 },            /* the last one counts */
            { "\xc2\x02\x07\x12\x01x\x1d\x00\x00\x00", 10, -1 },     /* cut inside a field of it */
            { "\xc2\x02\x0a\x12\x01x\x1d\x00\x00\x00\x00\x08\x01", 13, 1 }, /* fields not known to us */
            { "\x42\x02\x08\x07", 4, -1 },                           /* a ping */
            { "\xc0\x02\x01", 3, -1 },                               /* field 40 as a number */
            { "\xa2\x01\x05\xc2\x02\x02\x08\x01", 8, -1 },           /* those bytes inside another field */
            { "", 0, -1 },
            { "\xc2", 1, -1 },                                       /* cut short, anywhere */
            { "\xc2\x02", 2, -1 },
            { "\xc2\x02\x02", 3, -1 },
            { "\xc2\x02\x02\x08", 4, -1 },
            { "\xc2\x02\x01\x08", 4, -1 },
            { "\xc2\x02\x02\x08\x81", 5, -1 },
            { "\xc2\x02\x02\x08\x01\x42", 6, -1 },                   /* what follows is cut */
            { "\xc2\x02\xff\xff\xff\xff\xff\xff\xff\xff\xff\x01\x08\x01", 14, -1 }, /* length past the end */
            { "\xc2\x02\x02\x08\x01\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\x01", 17, -1 }, /* endless number */
            { "\xc3\x02\x02\x08\x01", 5, -1 },                       /* wire type 3 */
        };
        for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
            /* a copy of the exact size: a read past the end shows under a memory checker */
            unsigned char *c = malloc((size_t)m[i].len + 1);
            memcpy(c + 1, m[i].msg, (size_t)m[i].len);
            int got = parse_remote_start(c + 1, (size_t)m[i].len);
            if (got != m[i].want) {
                fprintf(stderr, "power message %u: %d, want %d\n", (unsigned)i, got, m[i].want);
                assert(0);
            }
            free(c);
        }
    }

    /* Client identity: the certificate parses, holds the generated key and is self-signed */
    assert(generate_identity() == 0);
    br_x509_decoder_context dec;
    br_x509_decoder_init(&dec, 0, 0);
    br_x509_decoder_push(&dec, s_cert, s_cert_len);
    assert(br_x509_decoder_last_error(&dec) == 0);
    const br_x509_pkey *pk = br_x509_decoder_get_pkey(&dec);
    assert(pk && pk->key_type == BR_KEYTYPE_RSA && pk->key.rsa.nlen == ATV_KEY_BITS / 8);
    br_skey_decoder_context skd;
    br_skey_decoder_init(&skd);
    br_skey_decoder_push(&skd, s_key, s_key_len);
    assert(br_skey_decoder_last_error(&skd) == 0 && br_skey_decoder_key_type(&skd) == BR_KEYTYPE_RSA);
    const br_rsa_private_key *sk = br_skey_decoder_get_rsa(&skd);
    unsigned char msg[32] = { 1, 2, 3 }, sig[ATV_KEY_BITS / 8], out[32];
    assert(br_rsa_i31_pkcs1_sign(BR_HASH_OID_SHA256, msg, 32, sk, sig));
    br_rsa_public_key cpk = { (unsigned char *)pk->key.rsa.n, pk->key.rsa.nlen,
                              (unsigned char *)pk->key.rsa.e, pk->key.rsa.elen };
    assert(br_rsa_i31_pkcs1_vrfy(sig, sizeof(sig), BR_HASH_OID_SHA256, 32, &cpk, out));
    assert(memcmp(out, msg, 32) == 0);
    if (argc > 1) {
        char path[256];
        snprintf(path, sizeof(path), "%s/key.der", argv[1]);
        assert(write_blob(path, s_key, s_key_len, 0600) == 0);
        snprintf(path, sizeof(path), "%s/cert.der", argv[1]);
        assert(write_blob(path, s_cert, s_cert_len, 0644) == 0);
    }

    /* The control session is watched by TCP: keepalive and a user timeout on its socket */
    int tfd = socket(AF_INET, SOCK_STREAM, 0);
    assert(tfd >= 0);
    assert(set_liveness_opts(tfd) == 0);
    int opt = 0;
    unsigned int uv = 0;
    socklen_t vl = sizeof(opt);
    assert(getsockopt(tfd, SOL_SOCKET, SO_KEEPALIVE, &opt, &vl) == 0 && opt == 1);
    assert(getsockopt(tfd, IPPROTO_TCP, TCP_KEEPIDLE, &opt, &vl) == 0 && opt == ATV_KEEPIDLE_S);
    assert(getsockopt(tfd, IPPROTO_TCP, TCP_KEEPINTVL, &opt, &vl) == 0 && opt == ATV_KEEPINTVL_S);
    assert(getsockopt(tfd, IPPROTO_TCP, TCP_KEEPCNT, &opt, &vl) == 0 && opt == ATV_KEEPCNT);
    vl = sizeof(uv);
    assert(getsockopt(tfd, IPPROTO_TCP, TCP_USER_TIMEOUT, &uv, &vl) == 0 && uv == ATV_USER_TIMEOUT_MS);
    close(tfd);

    /* A key-up the TV's TCP did not acknowledge is owed again when the session fails: a
     * loopback pair whose reader stops, so the writer's bytes stay unacknowledged */
    {
        int ls = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t al = sizeof(a);
        int small = 4096;
        assert(ls >= 0 && setsockopt(ls, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)) == 0);
        assert(bind(ls, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(ls, 1) == 0);
        assert(getsockname(ls, (struct sockaddr *)&a, &al) == 0);
        int c = socket(AF_INET, SOCK_STREAM, 0);
        assert(c >= 0 && connect(c, (struct sockaddr *)&a, sizeof(a)) == 0);
        int peer = accept(ls, NULL, NULL);
        assert(peer >= 0);
        fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) | O_NONBLOCK);
        unsigned char junk[4096];
        memset(junk, 'k', sizeof(junk));
        uint64_t total = 0;
        for (;;) {
            ssize_t w = send(c, junk, sizeof(junk), MSG_NOSIGNAL);
            if (w <= 0) break;
            total += (uint64_t)w;
        }
        int unacked = 0;
        assert(ioctl(c, TIOCOUTQ, &unacked) == 0 && unacked > 0);
        s_ctl.fd = c;
        s_ctl_tx = total;

        /* the key-up was the last write: not acknowledged, owed again */
        memset(&s_down, 0, sizeof(s_down));
        s_up_sent.keycode = KEYCODE_DPAD_RIGHT;
        snprintf(s_up_sent.host, sizeof(s_up_sent.host), "tv");
        s_up_sent.tx_end = total;
        ctl_check_up_lost();
        assert(s_down.keycode == KEYCODE_DPAD_RIGHT && strcmp(s_down.host, "tv") == 0 && s_down.owed_ms != 0);
        assert(s_up_sent.keycode == 0);

        /* the key-up was the first write, all the unacknowledged bytes came after it */
        memset(&s_down, 0, sizeof(s_down));
        s_up_sent.keycode = KEYCODE_DPAD_RIGHT;
        s_up_sent.tx_end = 0;
        ctl_check_up_lost();
        assert(s_down.keycode == 0);

        /* another key is down now: it stays the one tracked */
        memset(&s_down, 0, sizeof(s_down));
        s_down.keycode = KEYCODE_DPAD_LEFT;
        snprintf(s_down.host, sizeof(s_down.host), "tv");
        s_up_sent.keycode = KEYCODE_DPAD_RIGHT;
        s_up_sent.tx_end = total;
        ctl_check_up_lost();
        assert(s_down.keycode == KEYCODE_DPAD_LEFT && s_down.owed_ms == 0);

        /* everything acknowledged (the reader drained it): nothing owed */
        fcntl(peer, F_SETFL, fcntl(peer, F_GETFL, 0) | O_NONBLOCK);
        for (int i = 0; i < 2000 && (ioctl(c, TIOCOUTQ, &unacked) != 0 || unacked > 0); i++) {
            while (recv(peer, junk, sizeof(junk), 0) > 0) {}
            usleep(1000);
        }
        assert(unacked == 0);
        memset(&s_down, 0, sizeof(s_down));
        s_up_sent.keycode = KEYCODE_DPAD_RIGHT;
        s_up_sent.tx_end = total;
        ctl_check_up_lost();
        assert(s_down.keycode == 0);

        s_ctl.fd = -1;
        close(c);
        close(peer);
        close(ls);
    }

    printf("android_tv self-check OK\n");
    return 0;
}
