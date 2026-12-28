/* Host self-check of the eISCP framing and message parser, the state and input mapping and
 * the devices.json reader:
 *   gcc -Wall -Werror -Wno-unused-function -Icommon onkyo-eiscp/test_onkyo_eiscp.c -o /tmp/t && /tmp/t
 */
#include <assert.h>
#define main onkyo_main
#include "onkyo_eiscp.c"
#undef main

static size_t packet_msg(const char *msg, char *out, size_t out_sz) {
    const char *data = msg;
    size_t dn = strlen(data);
    assert(dn + 16 <= out_sz);
    memcpy(out, "ISCP", 4);
    out[4] = 0; out[5] = 0; out[6] = 0; out[7] = 16;
    out[8] = (char)((dn >> 24) & 0xff);
    out[9] = (char)((dn >> 16) & 0xff);
    out[10] = (char)((dn >> 8) & 0xff);
    out[11] = (char)(dn & 0xff);
    out[12] = 1; out[13] = 0; out[14] = 0; out[15] = 0;
    memcpy(out + 16, data, dn);
    return dn + 16;
}

static void test_packets(void) {
    char pkt[128];
    size_t n = eiscp_packet(pkt, sizeof(pkt), "PWR01");
    const unsigned char expect[] = {'I','S','C','P',0,0,0,16, 0,0,0,8, 1,0,0,0, '!','1','P','W','R','0','1','\r'};
    assert(n == sizeof(expect) && memcmp(pkt, expect, sizeof(expect)) == 0);
    n = eiscp_packet(pkt, sizeof(pkt), "MVL2A");
    assert(n == 24 && pkt[11] == 8 && memcmp(pkt + 16, "!1MVL2A\r", 8) == 0);
    n = eiscp_packet(pkt, sizeof(pkt), "SLIQSTN");
    assert(n == 26 && pkt[11] == 10 && memcmp(pkt + 16, "!1SLIQSTN\r", 10) == 0);
    assert(raw_eiscp_ok("LMD0B"));
    assert(!raw_eiscp_ok("LM"));
    assert(!raw_eiscp_ok("LMD\rX"));
    printf("  PASS eISCP packets\n");
}

static void test_parser_and_state(void) {
    onkyo_dev_t d;
    memset(&d, 0, sizeof(d));
    d.sock = 42; /* not used: these messages send nothing; a failed send would close it */
    d.port = DEFAULT_PORT;
    dev_reset_state(&d);
    char buf[512];
    char m[128];
    size_t len = 0;

    /* merged: a reply followed by a message padded to 64 bytes with NULs */
    size_t ml = packet_msg("!1PWR01\x1a\r\n", m, sizeof(m));
    memcpy(buf + len, m, ml); len += ml;
    {
        char big[16 + 64];
        memset(big, 0, sizeof(big));
        memcpy(big, "ISCP", 4);
        big[7] = 16;
        big[11] = 64;
        big[12] = 1;
        memcpy(big + 16, "!1AMT01\x1a\r\n", 10);
        memcpy(buf + len, big, sizeof(big)); len += sizeof(big);
    }
    /* split packets */
    ml = packet_msg("!1MVL38\x1a\r\n", m, sizeof(m));
    memcpy(buf + len, m, ml); len += ml;
    ml = packet_msg("!1SLI02\x1a\r\n", m, sizeof(m));
    memcpy(buf + len, m, ml); len += ml;

    for (size_t i = 0; i < len; i += 7) {
        size_t chunk = len - i < 7 ? len - i : 7;
        memcpy(d.rx + d.rx_len, buf + i, chunk);
        d.rx_len += chunk;
        process_rx(&d);
    }
    assert(d.power == 1 && d.muted == 1 && d.volume == 56 && d.selector == 2);
    assert(d.rx_len == 0);

    /* a message with a leading noise byte is resynchronised */
    memcpy(d.rx, "xx", 2);
    d.rx_len = 2;
    memcpy(d.rx + d.rx_len, m, ml);
    d.rx_len += ml;
    process_rx(&d);
    assert(d.selector == 2 && d.rx_len == 0);

    /* last fragment arrives later */
    ml = packet_msg("!1PWR00\x1a\r\n", m, sizeof(m));
    memcpy(d.rx, m, 10);
    d.rx_len = 10;
    process_rx(&d);
    assert(d.power == 1);
    memcpy(d.rx + d.rx_len, m + 10, ml - 10);
    d.rx_len += ml - 10;
    process_rx(&d);
    assert(d.power == 0);

    /* state messages */
    assert(strcmp(power_toggle_msg(1), "PWR00") == 0);
    assert(strcmp(power_toggle_msg(0), "PWR01") == 0);
    assert(power_toggle_msg(-1) == NULL);
    apply_message(&d, "MVLN/A");
    assert(d.volume == -1);
    apply_message(&d, "PWRN/A");
    assert(d.power == -1);
    apply_message(&d, "SLI2B");
    assert(d.selector == 0x2b);
    apply_message(&d, "SLIN/A");
    assert(d.selector == -1);
    printf("  PASS eISCP stream parser and state\n");
}

/* a packet of the largest size eISCP allows (data padded with NULs) */
static size_t packet_padded(const char *msg, char *out) {
    memset(out, 0, 16 + 1024);
    memcpy(out, "ISCP", 4);
    out[7] = 16;
    out[10] = 4; /* 1024 */
    out[12] = 1;
    memcpy(out + 16, msg, strlen(msg));
    return 16 + 1024;
}

/* a read that would overflow d->rx keeps the packets in it, whole or split */
static void test_rx_full_buffer(void) {
    onkyo_dev_t d;
    memset(&d, 0, sizeof(d));
    d.sock = 42; /* not used: these messages send nothing */
    d.port = DEFAULT_PORT;
    dev_reset_state(&d);
    static char stream[4096];
    size_t len = packet_padded("!1MVL20\x1a\r\n", stream);
    len += packet_msg("!1PWR01\x1a\r\n", stream + len, sizeof(stream) - len);
    size_t c_at = len;
    len += packet_padded("!1AMT01\x1a\r\n", stream + len);
    /* 1030 bytes of the first packet waiting, then a 1024-byte read: 2054 bytes > RX_BUF */
    memcpy(d.rx, stream, 1030);
    d.rx_len = 1030;
    dev_rx_feed(&d, stream + 1030, 1024);
    assert(d.volume == 0x20 && d.power == 1 && d.muted == -1);
    assert(d.rx_len == 1030 + 1024 - c_at && memcmp(d.rx, "ISCP", 4) == 0);
    dev_rx_feed(&d, stream + 1030 + 1024, len - 1030 - 1024);
    assert(d.muted == 1 && d.rx_len == 0);
    /* noise that is no packet at all is dropped, and what follows still parses */
    static char noise[3000];
    memset(noise, 'z', sizeof(noise));
    dev_rx_feed(&d, noise, sizeof(noise));
    assert(d.rx_len <= 3);
    char m[64];
    size_t ml = packet_msg("!1SLI02\x1a\r\n", m, sizeof(m));
    dev_rx_feed(&d, m, ml);
    assert(d.selector == 2 && d.rx_len == 0);
    printf("  PASS packets kept when a read fills the receive buffer\n");
}

static void test_volume_scale(void) {
    onkyo_dev_t d;
    memset(&d, 0, sizeof(d));
    d.sock = -1;
    dev_reset_state(&d);
    /* 1 dB-step models: MVL 00-64, Volume 0-100 sent as is */
    apply_message(&d, "MVL50");
    assert(d.volume == 0x50 && dev_volume_scale(&d) == 100);
    assert(volume_to_mvl(&d, 42) == 42 && volume_to_mvl(&d, 100) == 100 && volume_to_mvl(&d, 150) == 100);
    /* 0.5 dB-step models: a value above 100 switches to 0-200, kept after a reconnect */
    apply_message(&d, "MVL90");
    assert(d.volume == 144 && dev_volume_scale(&d) == 200);
    assert(volume_to_mvl(&d, 50) == 100 && volume_to_mvl(&d, 100) == 200);
    apply_message(&d, "MVLC8");
    assert(d.volume == 200);
    dev_reset_state(&d);
    apply_message(&d, "MVL20");
    assert(d.volume == 0x20 && dev_volume_scale(&d) == 200);
    /* above C8 is out of range: logged and read as the top */
    apply_message(&d, "MVLFF");
    assert(d.volume == 200);
    /* configured before any value above 100 is seen */
    memset(&d, 0, sizeof(d));
    d.volume_scale_cfg = parse_volume_scale(200);
    assert(dev_volume_scale(&d) == 200 && volume_to_mvl(&d, 25) == 50);
    assert(parse_volume_scale(100) == 100 && parse_volume_scale(0) == 0 && parse_volume_scale(-5) == 0);

    /* reported as 0-1 on the receiver's own scale */
    memset(&d, 0, sizeof(d));
    d.volume = 0x38;
    assert(volume_milli(&d) == 560);
    d.volume = 0x90;
    d.volume_max_seen = 0x90;
    assert(volume_milli(&d) == 720);
    d.volume = 85;
    assert(volume_milli(&d) == 425);
    printf("  PASS volume scale 0-100 and 0-200 (0.5 dB steps)\n");
}

/* the next eISCP message the plugin sent on sv (one packet), "" if none */
static void sent_msg(int fd, char *out, size_t out_sz) {
    unsigned char h[16];
    char data[128];
    out[0] = '\0';
    if (recv(fd, h, sizeof(h), MSG_DONTWAIT) != (ssize_t)sizeof(h)) return;
    size_t dn = ((size_t)h[8] << 24) | ((size_t)h[9] << 16) | ((size_t)h[10] << 8) | h[11];
    assert(dn >= 3 && dn <= sizeof(data) && recv(fd, data, dn, MSG_DONTWAIT) == (ssize_t)dn);
    size_t len = dn - 3; /* "!1" and "\r" */
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, data + 2, len);
    out[len] = '\0';
}

static void test_power_toggle(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    onkyo_dev_t d;
    memset(&d, 0, sizeof(d));
    d.sock = sv[0];
    dev_reset_state(&d);
    char got[64];

    /* the answer to the question asked for a PowerToggle turns the receiver the other way */
    toggle_arm(&d);
    apply_message(&d, "PWR01");
    sent_msg(sv[1], got, sizeof(got));
    assert(strcmp(got, "PWR00") == 0 && !d.toggle_until_ms);

    /* N/A ends the wait: a later notification does not toggle */
    dev_reset_state(&d);
    toggle_arm(&d);
    apply_message(&d, "PWRN/A");
    assert(d.power == -1 && !d.toggle_until_ms);
    apply_message(&d, "PWR00");
    sent_msg(sv[1], got, sizeof(got));
    assert(got[0] == '\0' && d.power == 0);

    /* no answer in time: a much later poll answer or notification does not toggle */
    dev_reset_state(&d);
    toggle_arm(&d);
    d.toggle_until_ms = plg_mono_ms() - 1;
    apply_message(&d, "PWR01");
    sent_msg(sv[1], got, sizeof(got));
    assert(got[0] == '\0' && d.power == 1 && !d.toggle_until_ms);

    /* toggles before the answer: an even number turns nothing, an odd number turns it once,
     * and the question is asked once */
    dev_reset_state(&d);
    assert(dev_power_toggle(&d) == 0 && dev_power_toggle(&d) == 0 && d.toggles == 2);
    sent_msg(sv[1], got, sizeof(got));
    assert(strcmp(got, "PWRQSTN") == 0);
    sent_msg(sv[1], got, sizeof(got));
    assert(got[0] == '\0');
    apply_message(&d, "PWR01");
    sent_msg(sv[1], got, sizeof(got));
    assert(got[0] == '\0' && d.power == 1 && !d.toggles);
    dev_reset_state(&d);
    for (int i = 0; i < 3; i++) assert(dev_power_toggle(&d) == 0);
    sent_msg(sv[1], got, sizeof(got));
    assert(strcmp(got, "PWRQSTN") == 0);
    apply_message(&d, "PWR01");
    sent_msg(sv[1], got, sizeof(got));
    assert(strcmp(got, "PWR00") == 0 && d.power == 0);

    close(sv[0]);
    close(sv[1]);
    printf("  PASS PowerToggle with an unknown power state\n");
}

static void test_power_toggle_known(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    onkyo_dev_t d;
    memset(&d, 0, sizeof(d));
    d.sock = sv[0];
    dev_reset_state(&d);
    char got[64];

    /* a PWR sent sets the power at once: two quick toggles turn it off and back on */
    d.power = 1;
    assert(dev_power_toggle(&d) == 0 && d.power == 0);
    sent_msg(sv[1], got, sizeof(got));
    assert(strcmp(got, "PWR00") == 0);
    assert(dev_power_toggle(&d) == 0 && d.power == 1);
    sent_msg(sv[1], got, sizeof(got));
    assert(strcmp(got, "PWR01") == 0);
    /* the answers to the first one, still on their way, do not undo it... */
    apply_message(&d, "PWR00");
    assert(d.power == 1 && d.power_seen == 0);
    apply_message(&d, "PWR01");
    assert(d.power == 1);
    /* ...and the last answer is the state when the hold ends */
    dev_settle_power(&d, d.power_hold_until_ms);
    assert(d.power == 1 && !d.power_hold_until_ms);
    /* a receiver that did not turn: its answer wins when the hold ends */
    snprintf(d.signal, sizeof(d.signal), "PCM 2.0");
    assert(dev_send(&d, "PWR00") == 0 && d.power == 0 && !d.signal[0]);
    sent_msg(sv[1], got, sizeof(got));
    apply_message(&d, "PWR01");
    assert(d.power == 0);
    dev_settle_power(&d, d.power_hold_until_ms - 1);
    assert(d.power == 0);
    dev_settle_power(&d, d.power_hold_until_ms);
    assert(d.power == 1);
    /* after the hold, answers apply at once */
    apply_message(&d, "PWR00");
    assert(d.power == 0);
    /* a discrete PWR overtakes a PowerToggle waiting for the power state */
    d.power = -1;
    assert(dev_power_toggle(&d) == 0 && d.toggle_until_ms);
    sent_msg(sv[1], got, sizeof(got));
    assert(strcmp(got, "PWRQSTN") == 0);
    assert(dev_send(&d, "PWR01") == 0 && !d.toggle_until_ms && !d.toggles);
    sent_msg(sv[1], got, sizeof(got));
    d.power_hold_until_ms = 0;
    apply_message(&d, "PWR01");
    sent_msg(sv[1], got, sizeof(got));
    assert(got[0] == '\0' && d.power == 1);

    close(sv[0]);
    close(sv[1]);
    printf("  PASS PowerToggle with a known power state\n");
}

static void test_inputs(void) {
    onkyo_dev_t d;
    memset(&d, 0, sizeof(d));
    char name[64];
    /* no configured list: the canonical eISCP name */
    assert(input_name_for(&d, 0x02, name, sizeof(name)) == 0 && strcmp(name, "Game") == 0);
    assert(input_name_for(&d, 0x23, name, sizeof(name)) == 0 && strcmp(name, "TV/CD") == 0);
    assert(input_name_for(&d, 0x7f, name, sizeof(name)) == -1);

    /* configured names as the stock migration writes them, or user labels */
    snprintf(d.inputs[0], 64, "BD/DVD");
    snprintf(d.inputs[1], 64, "Game");
    snprintf(d.inputs[2], 64, "TV/CD");
    snprintf(d.inputs[3], 64, "Tuner");
    d.ninputs = 4;
    assert(input_name_for(&d, 0x10, name, sizeof(name)) == 0 && strcmp(name, "BD/DVD") == 0);
    assert(input_name_for(&d, 0x02, name, sizeof(name)) == 0 && strcmp(name, "Game") == 0);
    assert(input_name_for(&d, 0x23, name, sizeof(name)) == 0 && strcmp(name, "TV/CD") == 0);
    assert(input_name_for(&d, 0x24, name, sizeof(name)) == 0 && strcmp(name, "Tuner") == 0);
    assert(input_name_for(&d, 0x2b, name, sizeof(name)) == -1);

    /* newer models: TV is SLI 0x12 and CD is SLI 0x23; a list with both reports each one */
    snprintf(d.inputs[0], 64, "TV");
    snprintf(d.inputs[1], 64, "CD");
    d.ninputs = 2;
    assert(input_name_for(&d, 0x12, name, sizeof(name)) == 0 && strcmp(name, "TV") == 0);
    assert(input_name_for(&d, 0x23, name, sizeof(name)) == 0 && strcmp(name, "CD") == 0);
    /* older models (SLI 0x23 labelled TV/CD) with only "TV" in the list still match it */
    d.ninputs = 1;
    assert(input_name_for(&d, 0x23, name, sizeof(name)) == 0 && strcmp(name, "TV") == 0);
    printf("  PASS input name mapping\n");
}

/* a description as the receiver sends it, longer than the receive buffer */
static size_t nri_packet(const char *selectors, char *out, size_t out_sz) {
    static char xml[9000];
    int n = snprintf(xml, sizeof(xml), "!1NRI<?xml version=\"1.0\" encoding=\"utf-8\"?><response status=\"ok\"><selectorlist>%s</selectorlist>", selectors);
    while (n < 8000) n += snprintf(xml + n, sizeof(xml) - (size_t)n, "<control id=\"Bass %d\" value=\"1\" />", n);
    snprintf(xml + n, sizeof(xml) - (size_t)n, "</response>\x1a\r\n");
    return packet_msg(xml, out, out_sz);
}

static void test_receiver_names(void) {
    static onkyo_dev_t d;
    static char buf[20000];
    char name[64];
    const char *sel =
        "<selector id=\"11\" value=\"1\" name=\"Apple TV\" zone=\"07\" iconid=\"11\" />"
        "<selector id=\"2b\" value=\"1\" name=\" R&amp;B &quot;x&quot; \" />"
        "<selector id=\"23\" value=\"1\" name=\"\xc3\x89t\xc3\xa9\" />"
        "<selector id=\"02\" value=\"1\" name=\"  \" />"               /* empty */
        "<selector id=\"01\" value=\"1\" name=\"bad \xff\" />"        /* not UTF-8 */
        "<selector id=\"05\" value=\"1\" name=\"0123456789012345678901234567890123456789012345678901234567890123\" />"
        "<selector id=\"80\" value=\"1\" name=\"Source\" />"
        "<selector value=\"1\" name=\"no id\" /><selector id=\"zz\" name=\"bad id\" />";
    size_t n = nri_packet(sel, buf, sizeof(buf));
    n += packet_msg("!1SLI11\x1a\r\n", buf + n, sizeof(buf) - n);
    /* whole, and cut into pieces of every size: the message behind it is not lost */
    for (size_t step = 1; step <= n; step = step < 20 ? step + 1 : step * 3) {
        memset(&d, 0, sizeof(d));
        d.sock = 42;
        dev_reset_state(&d);
        for (size_t i = 0; i < n; i += step) dev_rx_feed(&d, buf + i, n - i < step ? n - i : step);
        assert(d.nnames == 3 && d.selector == 0x11 && d.rx_len == 0 && !d.nri_left);
    }
    assert(input_name_for(&d, 0x11, name, sizeof(name)) == 0 && strcmp(name, "Apple TV") == 0);
    assert(input_name_for(&d, 0x2b, name, sizeof(name)) == 0 && strcmp(name, "R&B \"x\"") == 0);
    assert(input_name_for(&d, 0x23, name, sizeof(name)) == 0 && strcmp(name, "\xc3\x89t\xc3\xa9") == 0);
    assert(input_name_for(&d, 0x02, name, sizeof(name)) == 0 && strcmp(name, "Game") == 0);
    assert(input_name_for(&d, 0x01, name, sizeof(name)) == 0 && strcmp(name, "CBL/SAT") == 0);
    assert(input_name_for(&d, 0x05, name, sizeof(name)) == 0 && strcmp(name, "PC") == 0);

    /* with a list: the entry whose command selects the input, else one with the receiver's name */
    snprintf(d.inputs[0], 64, "Movies");
    d.input_sel[0] = 0x11 + 1;
    snprintf(d.inputs[1], 64, "\xc3\x89t\xc3\xa9");
    snprintf(d.inputs[2], 64, "TV"); /* its command selects SLI 12: no TV/CD (23) */
    d.input_sel[2] = 0x12 + 1;
    d.ninputs = 3;
    assert(input_name_for(&d, 0x11, name, sizeof(name)) == 0 && strcmp(name, "Movies") == 0);
    assert(input_name_for(&d, 0x23, name, sizeof(name)) == 0 && strcmp(name, "\xc3\x89t\xc3\xa9") == 0);
    assert(input_name_for(&d, 0x2b, name, sizeof(name)) == -1);
    d.nnames = 0;
    assert(input_name_for(&d, 0x23, name, sizeof(name)) == -1);

    /* a renamed input counts; one that never ends is given up, what follows is read */
    s_report_dirty = 0;
    n = nri_packet("<selector id=\"11\" name=\"Den\" />", buf, sizeof(buf));
    dev_rx_feed(&d, buf, n);
    assert(d.nnames == 1 && strcmp(d.names[0].name, "Den") == 0 && s_report_dirty);
    dev_rx_feed(&d, buf, n / 2);
    assert(d.nri_left);
    d.nri_until_ms = 1;
    n = packet_msg("!1SLI02\x1a\r\n", buf, sizeof(buf));
    dev_rx_feed(&d, buf, n);
    assert(!d.nri_left && d.selector == 2);

    assert(text_ok("") && text_ok("a \xe2\x82\xac \xf0\x9f\x8e\xb5") && !text_ok("\xc3") && !text_ok("\xc0\xaf") &&
           !text_ok("\xe0\x80\xaf") && !text_ok("\xed\xa0\x80") && !text_ok("\xf4\x90\x80\x80") && !text_ok("\x80") &&
           !text_ok("\xc2\x85") && !text_ok("a\tb") && !text_ok("\x7f"));
    printf("  PASS the receiver's own input names\n");
}

static void test_devices_json(void) {
    const char *json =
        "{\n"
        "\t\"version\": 1,\n"
        "\t\"devices\": [\n"
        "\t\t{\"id\": \"1\", \"name\": \"TV\", \"plugin\": \"samsung-tv\", \"config\": {\"host\": \"10.0.0.5\", \"port\": 8002}},\n"
        "\t\t{\"id\": \"5\", \"name\": \"Onkyo TX-NR609\", \"plugin\": \"onkyo-eiscp\", \"type\": \"plugin:onkyo-eiscp\", \"stateSource\": \"plugin\",\n"
        "\t\t \"config\": {\"host\": \"192.0.2.10\", \"port\": 60128},\n"
        "\t\t \"inputs\": [{\"name\": \"Game\", \"command\": \"InputGame\"}, {\"name\": \"TV/CD\", \"command\": \"InputTv/Cd\"}],\n"
        "\t\t \"commands\": [{\"name\": \"PowerOn\", \"keyCode\": \"PLUGIN:onkyo-eiscp:PowerOn\", \"range\": [0, 100]}]},\n"
        "\t\t{\"id\": \"6\", \"name\": \"Old\", \"type\": \"plugin:onkyo-eiscp\", \"stateSource\": \"probe\", \"config\": {\"host\": \"recv.local\", \"port\": \"60129\"}},\n"
        "\t\t{\"id\": 7, \"plugin\": \"onkyo-eiscp\", \"config\": {\"host\": \"192.0.2.11\"}}\n"
        "\t]\n"
        "}\n";
    onkyo_dev_t out[MAX_DEVS];
    int n = 0;
    assert(parse_devices_json(json, out, MAX_DEVS, &n) == 0);
    assert(n == 3);
    assert(strcmp(out[0].device_id, "5") == 0 && strcmp(out[0].host, "192.0.2.10") == 0);
    assert(out[0].port == 60128 && out[0].ninputs == 2);
    assert(strcmp(out[0].inputs[0], "Game") == 0 && strcmp(out[0].inputs[1], "TV/CD") == 0);
    assert(out[0].input_sel[0] == 0x02 + 1 && out[0].input_sel[1] == 0x23 + 1);
    assert(strcmp(out[1].device_id, "6") == 0 && strcmp(out[1].host, "recv.local") == 0 && out[1].port == 60129);
    assert(strcmp(out[2].device_id, "7") == 0 && out[2].port == 60128 && out[2].ninputs == 0);
    assert(out[0].sock == -1 && out[0].power == -1);
    /* only "stateSource": "plugin" has its state reported */
    assert(out[0].state_plugin && !out[1].state_plugin && !out[2].state_plugin);

    /* devices.json holds every Hub device: a null field anywhere must not drop the receivers */
    const char *nulls =
        "{\"devices\": [\n"
        " {\"id\": \"1\", \"name\": \"TV\", \"plugin\": null, \"type\": null, \"config\": null, \"inputs\": null},\n"
        " {\"id\": null, \"plugin\": \"samsung-tv\", \"config\": {\"host\": null, \"port\": null}},\n"
        " {\"id\": \"5\", \"plugin\": \"onkyo-eiscp\", \"type\": null, \"config\": {\"host\": \"192.0.2.10\", \"port\": null},\n"
        "  \"inputs\": [{\"name\": null, \"command\": \"InputGame\"}, null, {\"name\": \"TV/CD\"}]},\n"
        " {\"id\": \"8\", \"plugin\": \"onkyo-eiscp\", \"config\": null, \"inputs\": null}\n"
        "]}";
    assert(parse_devices_json(nulls, out, MAX_DEVS, &n) == 0);
    assert(n == 2);
    assert(strcmp(out[0].device_id, "5") == 0 && strcmp(out[0].host, "192.0.2.10") == 0);
    assert(out[0].port == DEFAULT_PORT && out[0].ninputs == 1 && strcmp(out[0].inputs[0], "TV/CD") == 0);
    assert(strcmp(out[1].device_id, "8") == 0 && out[1].host[0] == '\0' && out[1].ninputs == 0);

    /* a command that selects no input, or is no name: the entry counts by its name alone */
    assert(parse_devices_json("{\"devices\": [{\"id\": \"5\", \"plugin\": \"onkyo-eiscp\", \"inputs\": ["
                              "{\"name\": \"A\", \"command\": \"Setup\"}, {\"command\": {\"x\": [1]}, \"name\": \"B\"},"
                              "{\"name\": \"C\", \"command\": null}, {\"command\": \"InputNet\", \"name\": \"D\"}]}]}",
                              out, MAX_DEVS, &n) == 0);
    assert(n == 1 && out[0].ninputs == 4 && !out[0].input_sel[0] && !out[0].input_sel[1] && !out[0].input_sel[2] &&
           out[0].input_sel[3] == 0x2b + 1);

    /* null only as a whole token: "nullx" is no null, and malformed */
    jcur jn = {"null}"};
    assert(j_null(&jn) == 1 && *jn.p == '}');
    jn.p = "null";
    assert(j_null(&jn) == 1 && !*jn.p);
    jn.p = "nullx";
    assert(j_null(&jn) == 0 && *jn.p == 'n');
    assert(parse_devices_json("{\"devices\": [{\"id\": \"5\", \"plugin\": \"onkyo-eiscp\", \"config\": nullx}]}",
                              out, MAX_DEVS, &n) != 0);
    assert(parse_devices_json("{\"devices\": [{\"id\": \"5\", \"plugin\": \"onkyo-eiscp\", \"inputs\": [nullx]}]}",
                              out, MAX_DEVS, &n) != 0);
    assert(parse_devices_json("not json", out, MAX_DEVS, &n) != 0);
    assert(parse_devices_json("{\"devices\": [{\"id\": \"1\", \"plugin\": \"onkyo-eiscp\", \"config\": {\"host\": \"a\"}}", out, MAX_DEVS, &n) != 0);
    printf("  PASS devices.json reader\n");
}

/* MAX_DEVS receivers with the longest texts, each character escaped, still give a whole report */
static void test_full_report(void) {
    s_ndevs = 0;
    for (int i = 0; i < MAX_DEVS; i++) {
        onkyo_dev_t *d = dev_add();
        assert(d);
        memset(d->device_id, '"', sizeof(d->device_id) - 1);
        d->device_id[sizeof(d->device_id) - 1] = '\0';
        d->state_plugin = 1;
        d->sock = 0; /* taken as connected: build_states only reads it */
        d->power = -1; /* "unknown", the longest */
        d->volume_scale_cfg = parse_volume_scale(200);
        d->volume = 199;
        d->muted = 0;
        d->selector = 0x10;
        d->nnames = 1;
        d->names[0].code = 0x10;
        memset(d->names[0].name, '"', sizeof(d->names[0].name) - 1);
        d->names[0].name[sizeof(d->names[0].name) - 1] = '\0';
        memset(d->signal, '"', sizeof(d->signal) - 1);
        memset(d->mode, '\\', sizeof(d->mode) - 1);
        d->signal[sizeof(d->signal) - 1] = d->mode[sizeof(d->mode) - 1] = '\0';
    }
    char states[STATES_SIZE];
    assert(build_states(states, sizeof(states)) == MAX_DEVS);
    size_t n = strlen(states);
    assert(n < sizeof(states) - 1 && strcmp(states + n - 3, "\"}]") == 0);
    /* and it fits the datagram: with a smaller buffer plg_state_send() gives -1 */
    assert(plg_state_send(-1, ID, UINT64_MAX, UINT64_MAX, states) == 0);
    for (int i = 0; i < s_ndevs; i++) s_devs[i].sock = -1;
    s_ndevs = 0;
    printf("  PASS full report, %zu bytes\n", n);
}

/* volumeText is the number on the display: MVL counts halves on a 0.5 dB-step receiver */
static void test_volume_text(void) {
    static const struct { int scale, volume; const char *want; } t[] = {
        {200, 91, "\"volumeText\":\"45.5\""}, {200, 90, "\"volumeText\":\"45\""},
        {200, 0, "\"volumeText\":\"0\""}, {100, 45, "\"volumeText\":\"45\""},
    };
    s_ndevs = 0;
    onkyo_dev_t *d = dev_add();
    snprintf(d->device_id, sizeof(d->device_id), "5");
    d->state_plugin = 1;
    d->sock = 0; /* taken as connected: build_states only reads it */
    d->power = 1;
    char states[512];
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        d->volume_scale_cfg = parse_volume_scale(t[i].scale);
        d->volume = t[i].volume;
        assert(build_states(states, sizeof(states)) == 1);
        assert(strstr(states, t[i].want));
    }
    d->sock = -1;
    s_ndevs = 0;
    printf("  PASS number on the display\n");
}

/* a report holds only the receivers whose state source is the plugin */
static void test_state_source(void) {
    s_ndevs = 0;
    onkyo_dev_t *a = dev_add(), *b = dev_add(), *c = dev_add();
    snprintf(a->device_id, sizeof(a->device_id), "5");
    a->state_plugin = 1;
    snprintf(b->device_id, sizeof(b->device_id), "6");      /* stateSource probe, or none */
    snprintf(c->device_id, sizeof(c->device_id), "7");
    c->state_plugin = 1;
    char states[512];
    assert(build_states(states, sizeof(states)) == 2);
    assert(strcmp(states, "[{\"device\":\"5\",\"available\":false,\"power\":\"unknown\"},"
                          "{\"device\":\"7\",\"available\":false,\"power\":\"unknown\"}]") == 0);
    a->state_plugin = c->state_plugin = 0;
    assert(build_states(states, sizeof(states)) == 0 && strcmp(states, "[]") == 0);
    /* nothing to report: no datagram (fd -1 would fail), and nothing left to send */
    s_report_dirty = 1;
    send_state_report(-1, plg_mono_ms());
    assert(!s_report_dirty && s_seq == 0);
    s_ndevs = 0;
    printf("  PASS state reported only for stateSource plugin\n");
}

static void test_upsert(void) {
    s_ndevs = 0;
    /* a command with neither a device id nor a host takes no slot */
    assert(dev_upsert("", "", 0) == NULL && s_ndevs == 0);
    assert(dev_upsert(NULL, NULL, 60129) == NULL && s_ndevs == 0);
    onkyo_dev_t *d = dev_upsert("5", "192.0.2.10", 0);
    assert(d && s_ndevs == 1 && d->port == DEFAULT_PORT);
    assert(dev_upsert("5", "", 0) == d && dev_upsert("", "192.0.2.10", 0) == d && s_ndevs == 1);
    s_ndevs = 0;
    printf("  PASS device lookup from commands\n");
}

/* devices.json in a temporary file, read with load_devices_file() */
static void load_json_file(const char *path, const char *json) {
    FILE *fp = fopen(path, "wb");
    assert(fp && fputs(json, fp) >= 0 && fclose(fp) == 0);
    setenv("HARMONY_DEVICES_FILE", path, 1);
    load_devices_file();
}

static void test_file_host_wins(void) {
    char path[] = "/tmp/onkyo_test_devices_XXXXXX";
    int tfd = mkstemp(path);
    assert(tfd >= 0);
    close(tfd);
    s_ndevs = 0;
    load_json_file(path, "{\"devices\": [{\"id\": \"5\", \"plugin\": \"onkyo-eiscp\","
                         " \"config\": {\"host\": \"192.0.2.10\", \"port\": 60128}}]}");
    assert(s_ndevs == 1 && s_devs[0].from_file && strcmp(s_devs[0].host, "192.0.2.10") == 0);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    s_devs[0].sock = sv[0]; /* "connected" */
    /* a command with the receiver's host name: same device, file address and connection kept */
    onkyo_dev_t *d = dev_upsert("5", "receiver.lan", 0);
    assert(d == &s_devs[0] && d->from_file && strcmp(d->host, "192.0.2.10") == 0 && d->sock == sv[0]);
    /* so the next reload sees no change and does not reconnect */
    s_file_read = 0; /* parse it again, as after a change elsewhere in the file */
    load_devices_file();
    assert(s_ndevs == 1 && s_devs[0].sock == sv[0] && strcmp(s_devs[0].host, "192.0.2.10") == 0);
    dev_close(&s_devs[0], 0);
    close(sv[1]);
    s_ndevs = 0;
    unsetenv("HARMONY_DEVICES_FILE");
    unlink(path);
    printf("  PASS devices.json address wins over a command's spelling\n");
}

/* learned IR codes make devices.json large: a 3 MiB file still gives its receivers */
static void test_large_devices_file(void) {
    char path[] = "/tmp/onkyo_test_devices_XXXXXX";
    int tfd = mkstemp(path);
    assert(tfd >= 0);
    close(tfd);
    size_t pad = 3 * 1024 * 1024;
    char *json = malloc(pad + 512);
    assert(json);
    int n = snprintf(json, 512, "{\"devices\": [{\"id\": \"1\", \"plugin\": \"ir\", \"pronto\": \"");
    memset(json + n, 'A', pad);
    snprintf(json + n + pad, 512, "\"}, {\"id\": \"5\", \"plugin\": \"onkyo-eiscp\","
             " \"config\": {\"host\": \"192.0.2.10\"}}]}");
    s_ndevs = 0;
    s_file_read = 0;
    load_json_file(path, json);
    free(json);
    assert(s_ndevs == 1 && strcmp(s_devs[0].device_id, "5") == 0 && strcmp(s_devs[0].host, "192.0.2.10") == 0);
    assert(s_file_read && !s_file_problem[0]);
    /* unchanged: not parsed again (a device added since stays) */
    onkyo_dev_t *extra = dev_upsert("9", "192.0.2.11", 0);
    assert(extra && s_ndevs == 2);
    load_devices_file();
    assert(s_ndevs == 2);
    /* a file that cannot be read is logged once and keeps the devices */
    setenv("HARMONY_DEVICES_FILE", "/nonexistent/devices.json", 1);
    load_devices_file();
    assert(s_ndevs == 2 && strstr(s_file_problem, "/nonexistent/devices.json"));
    s_ndevs = 0;
    s_file_read = 0;
    unsetenv("HARMONY_DEVICES_FILE");
    unlink(path);
    printf("  PASS large devices.json, unchanged file, unreadable file\n");
}

/* fill the socket until it takes nothing more: a receiver that stopped reading */
static void fill_socket(int fd) {
    char junk[4096];
    memset(junk, 'x', sizeof(junk));
    while (send(fd, junk, sizeof(junk), MSG_DONTWAIT) > 0) {}
    assert(errno == EAGAIN || errno == EWOULDBLOCK);
}

/* read what the peer has, up to and including the last "ISCP" packet; returns its message */
static void drain_last_msg(int fd, char *out, size_t out_sz) {
    static char all[1 << 20];
    size_t len = 0;
    ssize_t n;
    while ((n = recv(fd, all + len, sizeof(all) - len, MSG_DONTWAIT)) > 0) len += (size_t)n;
    out[0] = '\0';
    for (size_t i = len; i-- > 0;) {
        if (i + 16 < len && memcmp(all + i, "ISCP", 4) == 0) {
            size_t dn = (size_t)(unsigned char)all[i + 11];
            assert(i + 16 + dn == len && dn >= 3 && dn - 3 < out_sz);
            memcpy(out, all + i + 18, dn - 3);
            out[dn - 3] = '\0';
            return;
        }
    }
}

static void test_send_never_blocks(void) {
    int sv[2];
    char got[64];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    s_ndevs = 0;
    s_last_reload_ms = plg_mono_ms(); /* tick_devices: no devices.json read */
    onkyo_dev_t *d = dev_add();
    snprintf(d->host, sizeof(d->host), "192.0.2.10");
    d->sock = sv[0];
    dev_reset_state(d);

    /* a receiver that does not read: the packet waits, the call returns at once */
    fill_socket(sv[0]);
    uint64_t t0 = plg_mono_ms();
    assert(dev_send(d, "MVLUP") == 0 && d->sock == sv[0] && d->tx_len == 24);
    assert(dev_send(d, "AMT01") == 0 && d->tx_len == 48);
    assert(plg_mono_ms() - t0 < 100);
    /* it reads again: the waiting packets go out in order once the socket is writable */
    drain_last_msg(sv[1], got, sizeof(got));
    assert(dev_flush_tx(d) == 0 && d->tx_len == 0);
    drain_last_msg(sv[1], got, sizeof(got));
    assert(strcmp(got, "AMT01") == 0);
    assert(dev_send(d, "SLI02") == 0 && d->tx_len == 0);
    drain_last_msg(sv[1], got, sizeof(got));
    assert(strcmp(got, "SLI02") == 0);

    /* more waiting than the buffer holds: dropped, not blocked */
    fill_socket(sv[0]);
    int i = 0;
    while (dev_send(d, "MVLUP") == 0) i++;
    assert(i == TX_BUF / 24 && d->sock == -1 && d->tx_len == 0);

    /* nothing taken for SEND_STALL_MS: tick_devices drops it */
    close(sv[1]);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    d->sock = sv[0];
    d->last_rx_ms = d->last_poll_ms = plg_mono_ms();
    fill_socket(sv[0]);
    assert(dev_send(d, "MVLUP") == 0 && d->tx_len == 24);
    tick_devices();
    assert(d->sock == sv[0]);
    d->tx_since_ms = plg_mono_ms() - SEND_STALL_MS;
    tick_devices();
    assert(d->sock == -1 && d->tx_len == 0);
    close(sv[1]);
    s_ndevs = 0;
    printf("  PASS sends never block on a receiver that stopped reading\n");
}

/* a burst of datagrams from the Hub is read in one go, up to HUB_DRAIN_MAX */
static void test_drain_hub(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    for (int i = 0; i < 5; i++) assert(send(sv[1], "{}", 2, 0) == 2);
    assert(drain_hub(sv[0]) == 5 && drain_hub(sv[0]) == 0);
    for (int i = 0; i < HUB_DRAIN_MAX + 6; i++) assert(send(sv[1], "{}", 2, 0) == 2);
    assert(drain_hub(sv[0]) == HUB_DRAIN_MAX && drain_hub(sv[0]) == 6);
    close(sv[0]);
    close(sv[1]);
    printf("  PASS every waiting Hub datagram read\n");
}

static void test_connect_backoff(void) {
    assert(connect_backoff_ms(0) == 3000 && connect_backoff_ms(1) == 3000);
    assert(connect_backoff_ms(2) == 6000 && connect_backoff_ms(3) == 12000 && connect_backoff_ms(5) == 48000);
    assert(connect_backoff_ms(6) == 60000 && connect_backoff_ms(1000) == 60000);
    /* a refused or failed connection is counted; a command waiting for it is refused, and a
     * repeat or a command beyond the queue does not wait */
    s_ndevs = 0;
    onkyo_dev_t *d = dev_add();
    snprintf(d->host, sizeof(d->host), "-not a host"); /* refused before any lookup */
    plg_msg_t m;
    memset(&m, 0, sizeof(m));
    snprintf(m.command, sizeof(m.command), "PowerOn");
    assert(dev_ready_for_command(d, -1, &m) == 0);
    assert(!d->connecting && d->connect_fails == 1 && d->npending == 0);
    m.is_repeat = 1;
    assert(dev_ready_for_command(d, -1, &m) == 0 && d->npending == 0 && d->connect_fails == 1);
    s_ndevs = 0;
    printf("  PASS connection retry backoff and waiting commands\n");
}

static void test_signal(void) {
    static const struct { const char *arg, *want, *mode; } t[] = {
        {"HDMI 4,Dolby D+,48 kHz,5.1 ch,Dolby D+,5.1 ch,", "Dolby D+ 5.1", "Dolby D+"},
        {"OPTICAL 1, PCM ,48 kHz,2.0 ch,Stereo,2.1 ch,", "PCM 2.0", "Stereo"},
        {"Analog,,,,TV Logic,5.1 ch,", "Analog", "TV Logic"},
        {"HDMI 1,DTS-HD MSTR,96 kHz,,Straight", "DTS-HD MSTR", "Straight"},
        {"N/A", "", ""}, {"", "", ""}, {",,,", "", ""}, {"HDMI 1,N/A,,N/A,N/A", "HDMI 1", ""},
        {"HDMI 1,\xc3\xa8,48 kHz,2.0 ch", "HDMI 1", ""},
        {"HDMI 1,a name that is far too long to be a format,,", "HDMI 1", ""},
        {"HDMI 1,DTS-HD Master Audio,96 kHz,7.1 ch,Theater-Dimensional Wide", "DTS-HD Master A 7.1", "Theater-Dimensional Wid"},
        {"HDMI 1,DTS-HD Master Audio,96 kHz,,Straight", "DTS-HD Master Audio", "Straight"},
        {"HDMI 1,PC\tM,48 kHz,2.0 ch,St\x01reo", "HDMI 1", ""},
    };
    char out[24], mode[24];
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        parse_audio_info(t[i].arg, out, mode);
        if (strcmp(out, t[i].want) != 0) printf("  '%s' gives '%s'\n", t[i].arg, out);
        assert(strcmp(out, t[i].want) == 0 && strcmp(mode, t[i].mode) == 0);
    }
    onkyo_dev_t d;
    memset(&d, 0, sizeof(d));
    dev_reset_state(&d);
    s_report_dirty = 0;
    apply_message(&d, "IFAHDMI 4,Dolby D+,48 kHz,5.1 ch,Dolby D+,5.1 ch,");
    assert(strcmp(d.signal, "Dolby D+ 5.1") == 0 && s_report_dirty && !d.ask_signal_ms);
    s_report_dirty = 0;
    apply_message(&d, "IFAHDMI 4,Dolby D+,48 kHz,5.1 ch,Dolby D+,2.1 ch,");
    assert(!s_report_dirty);
    apply_message(&d, "IFAHDMI 4,Dolby D+,48 kHz,5.1 ch,Stereo,2.1 ch,");
    assert(s_report_dirty && strcmp(d.mode, "Stereo") == 0);
    apply_message(&d, "SLI23");
    assert(d.ask_signal_ms != 0);
    d.ask_signal_ms = 0;
    apply_message(&d, "LMD0B");
    assert(d.ask_signal_ms != 0);
    /* turned off: nothing is asked, and a new format is no reason for a report */
    apply_message(&d, "PWR00");
    assert(d.power == 0 && d.ask_signal_ms == 0 && !d.signal[0] && !d.mode[0]);
    s_report_dirty = 0;
    apply_message(&d, "SLI10");
    assert(d.ask_signal_ms == 0);
    s_report_dirty = 0;
    apply_message(&d, "IFAOPTICAL 1,PCM,48 kHz,2.0 ch,Stereo,2.1 ch,");
    assert(!s_report_dirty && !d.signal[0] && !d.mode[0]);
    /* the report at power-on tells nothing old */
    apply_message(&d, "PWR01");
    assert(d.ask_signal_ms != 0 && !d.signal[0] && !d.mode[0]);
    /* turned on by a command: asked when the hold ends, also when the answer agreed with it */
    d.ask_signal_ms = 0;
    d.power = d.power_seen = 1;
    d.power_hold_until_ms = 5000;
    dev_settle_power(&d, 4999);
    assert(d.ask_signal_ms == 0);
    dev_settle_power(&d, 5000);
    assert(d.ask_signal_ms == 5000 + SIGNAL_SETTLE_MS);
    apply_message(&d, "IFAOPTICAL 1,PCM,48 kHz,2.0 ch,Stereo,2.1 ch,");
    assert(strcmp(d.signal, "PCM 2.0") == 0);
    d.power_seen = 0;
    d.power_hold_until_ms = 6000;
    dev_settle_power(&d, 6000);
    assert(d.power == 0 && d.ask_signal_ms == 0 && !d.signal[0] && !d.mode[0]);
    printf("  PASS incoming signal\n");
}

static void test_events(void) {
    s_ndevs = 2;
    memset(s_devs, 0, sizeof(s_devs));
    for (int i = 0; i < 2; i++) s_devs[i].sock = s_devs[i].cfd = -1;
    strcpy(s_devs[0].device_id, "3");
    strcpy(s_devs[1].device_id, "4");
    s_devs[1].sock = 1000; /* connected, never used here */
    handle_datagram(-1, "{\"event\": \"command_sent\", \"data\": {\"device\": \"7\", \"command\": \"PowerOn\", \"power\": \"on\"}}");
    assert(!s_devs[0].eager_until_ms && !s_devs[1].event_ask_ms); /* of no device here */
    handle_datagram(-1, "{\"event\": \"command_sent\", \"data\": {\"device\": \"7\", \"command\": \"Info\", \"linkedTo\": [\"3\", \"4\"]}}");
    assert(!s_devs[0].eager_until_ms && !s_devs[1].event_ask_ms); /* a linked device: its power only */
    handle_datagram(-1, "{\"event\": \"command_sent\", \"data\": {\"device\": \"3\", \"command\": \"PowerOff\", \"power\": \"off\"}}");
    assert(!s_devs[0].eager_until_ms); /* going off: nothing to wait for */
    handle_datagram(-1, "{\"event\": \"command_sent\", \"data\": {\"device\": \"7\", \"command\": \"PowerOn\", \"power\": \"on\", \"linkedTo\": [\"3\", \"4\"]}}");
    assert(s_devs[0].eager_until_ms && !s_devs[0].event_ask_ms); /* not connected: retried soon */
    assert(s_devs[1].event_ask_ms && s_devs[1].event_still_ms > s_devs[1].event_ask_ms);
    s_devs[1].event_ask_ms = s_devs[1].event_still_ms = 0;
    handle_datagram(-1, "{\"event\": \"command_sent\", \"data\": {\"device\": \"4\", \"command\": \"VolumeUp\"}}");
    assert(!s_devs[1].event_ask_ms); /* the receiver tells it itself */
    handle_datagram(-1, "{\"event\": \"command_sent\", \"data\": {\"device\": \"4\", \"command\": \"InputGame\", \"input\": \"Game\"}}");
    assert(s_devs[1].event_ask_ms);
    s_last_reload_ms = 5;
    handle_datagram(-1, "{\"event\": \"config_changed\", \"data\": {\"files\": [\"activities\"]}}");
    assert(s_last_reload_ms == 5);
    handle_datagram(-1, "{\"event\": \"config_changed\", \"data\": {\"files\": [\"devices\"]}}");
    assert(s_last_reload_ms == 0);
    s_ndevs = 0;
    memset(s_devs, 0, sizeof(s_devs));
    printf("  PASS events of the Hub\n");
}

int main(void) {
    printf("[*] onkyo_eiscp unit tests\n");
    test_upsert();
    test_file_host_wins();
    test_connect_backoff();
    test_events();
    test_send_never_blocks();
    test_drain_hub();
    test_large_devices_file();
    test_packets();
    test_parser_and_state();
    test_rx_full_buffer();
    test_volume_scale();
    test_power_toggle();
    test_power_toggle_known();
    test_inputs();
    test_receiver_names();
    test_signal();
    test_volume_text();
    test_full_report();
    test_devices_json();
    test_state_source();
    printf("[+] onkyo_eiscp unit tests passed\n");
    return 0;
}
