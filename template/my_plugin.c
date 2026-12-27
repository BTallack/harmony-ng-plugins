/* Template of a Harmony-NG plugin: copy this folder, rename it and ID, replace send_key().
 *
 * What the Hub sends: one JSON datagram per key event on the socket (argv[1]), with the
 * device's config fields. A remote button gives press, repeat(s) and release; the web UI and
 * MQTT give tap. This template shows the three kinds of command a plugin has:
 *   - one-shot (power, launch, text): act on tap or press only (plg_once);
 *   - repeating (volume, arrows): act on press and on each repeat;
 *   - held on the device (a key down until release): see samsung-tv for the hold deadline.
 * And a pairing (manifest "pairing"), answered with plg_status(), and an event of the Hub
 * (manifest "events"): what happens on the Hub without this plugin. Here: the device was switched
 * on by infrared, so it is asked for a short time until it answers, and its MAC is learned.
 *
 * Rules of the Hub (docs/PLUGINS.md in harmony-ng): stay in the foreground, one poll() loop,
 * keep the receive loop short (bounded network timeouts), state that must survive an update in
 * plg_data_dir(). */
#include "plugin.h"
#include "events.h"
#include "wol.h"

#define ID "my-plugin"
#define HTTP_MS 1500
#ifndef BURST_MS
#define BURST_MS 15000 /* after an event, for so long at most */
#endif
#define BURST_STEP_MS 500

static const char *s_data;
/* The device of the last command, so nothing is known until one came. A real plugin reads its devices
 * from GET /api/inventory at its start (common/hub_devices.h) and after a config_changed with
 * plg_json_has(buf, "files", "devices"). */
static char s_device[64], s_host[64];
static int s_port;
static uint64_t s_burst_end, s_burst_next; /* 0: no burst; when to ask the device again */

/* The device's API: here one HTTP POST per key (http://<host>:<port>/key/<name>) */
static int send_key(const char *host, int port, const char *key) {
    char path[300];
    snprintf(path, sizeof(path), "/key/%s", key);
    int code = plg_http(host, port, "POST", path, "", "", NULL, 0, HTTP_MS);
    if (code != 200) printf("[-] " ID ": %s answered %d to %s\n", host, code, path);
    else wol_learn(s_data, host); /* the device answers: remember its MAC for PowerOn */
    return code == 200 ? 0 : -1;
}

static int repeats(const char *cmd) {
    return plg_streq(cmd, "VolumeUp") || plg_streq(cmd, "VolumeDown") || plg_streq(cmd, "Up") ||
           plg_streq(cmd, "Down") || plg_streq(cmd, "Left") || plg_streq(cmd, "Right");
}

/* {"event": "command_sent", "data": {"device": "3", "command": "PowerOn", "power": "on", ...}}: a
 * command left the Hub without this plugin, for its device or for one the user linked to it (a TV that
 * wakes its soundbar): then "linkedTo" is the list of the plugin's devices. Never answer an event with
 * a command. */
static void on_event(const char *name, const char *buf) {
    char device[64], power[8];
    if (strcmp(name, "command_sent") != 0) return;
    plg_json_str(buf, "device", device, sizeof(device));
    if (!s_device[0] || (strcmp(device, s_device) != 0 && !plg_json_has(buf, "linkedTo", s_device))) return;
    plg_json_str(buf, "power", power, sizeof(power));
    if (strcmp(power, "on") != 0) return;
    s_burst_next = plg_mono_ms() + BURST_STEP_MS;
    s_burst_end = plg_mono_ms() + BURST_MS; /* a new one starts it again */
}

static void burst_step(void) {
    if (plg_mono_ms() >= s_burst_end) s_burst_end = 0;
    else if (plg_http(s_host, s_port, "GET", "/", "", NULL, NULL, 0, BURST_STEP_MS) > 0) {
        printf("[+] " ID ": %s is on\n", s_host);
        wol_learn(s_data, s_host);
        s_burst_end = 0;
    }
    s_burst_next = plg_mono_ms() + BURST_STEP_MS;
}

static void handle(const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) { /* first: an event is never a command */
        on_event(event, buf);
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    int port = (int)plg_json_int(buf, "port", 8080);

    if (plg_streq(m.action, "start_pair")) {
        /* the manifest's pairing button: check the device, report what was found */
        int ok = plg_http(m.host, port, "GET", "/", "", NULL, NULL, 0, HTTP_MS) > 0;
        plg_status(ID, ok, "start_pair", ok ? "done" : "error", ok ? "Device found" : "No answer from the device", "");
        return;
    }
    if (m.stale || !m.command[0] || !m.host[0]) return;
    snprintf(s_device, sizeof(s_device), "%s", m.device_id);
    snprintf(s_host, sizeof(s_host), "%s", m.host);
    s_port = port;

    if (plg_streq(m.command, "PowerOn")) {
        if (!plg_once(&m)) return;
        char mac[32];
        plg_json_str(buf, "mac", mac, sizeof(mac));
        if (send_key(m.host, port, "PowerOn") != 0) wol_wake(s_data, m.host, mac, "", 0);
        return;
    }
    if (m.is_release || (m.is_repeat && !repeats(m.command))) return;
    send_key(m.host, port, m.command);
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_data = plg_data_dir(ID);
    if (!plg_event_on("command_sent")) printf("[*] " ID ": this Hub sends no events\n"); /* here a plugin polls more often */
    char buf[4096]; /* the size of the largest event */
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        int wait = !s_burst_end ? 1000 : s_burst_next > now ? (int)(s_burst_next - now) : 0; /* until the next timer */
        int r = plg_recv(fd, buf, sizeof(buf), wait);
        if (r < 0) break;
        if (r > 0) handle(buf);
        /* by the clock, not only when nothing came: a held key keeps the socket busy */
        if (s_burst_end && plg_mono_ms() >= s_burst_next) burst_step();
    }
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
