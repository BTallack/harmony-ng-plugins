/* Unit self-check for yamaha-musiccast JSON parsing, UDP events, idle state, zone normalization, and input mapping. */
#include <assert.h>
#define YAMAHA_MUSICCAST_TEST
#include "yamaha_musiccast.c"

int main(void) {
    char z[16];
    normalize_zone(NULL, z);
    assert(strcmp(z, "main") == 0);
    normalize_zone("2", z);
    assert(strcmp(z, "zone2") == 0);
    normalize_zone("zone3", z);
    assert(strcmp(z, "zone3") == 0);
    normalize_zone("4", z);
    assert(strcmp(z, "zone4") == 0);

    yxc_dev_t d;
    memset(&d, 0, sizeof(d));
    strcpy(d.zone, "main");
    d.power = -1;
    d.muted = -1;
    d.volume = -1;
    d.max_volume = DEFAULT_MAX_VOL;
    d.report_state = 1;
    d.n_inputs = 1;
    strcpy(d.inputs[0].name, "Apple [TV]");
    strcpy(d.inputs[0].command, "InputHDMI2");

    const char *st = "{\"response_code\":0,\"power\":\"on\",\"volume\":80,\"mute\":false,\"max_volume\":161,\"input\":\"hdmi2\"}";
    assert(apply_status_json(&d, st) == 1);
    assert(d.power == 1 && d.volume == 80 && d.max_volume == 161 && d.muted == 0);
    assert(strcmp(d.input_name, "Apple [TV]") == 0);

    const char *ev = "{\"main\":{\"volume\":95,\"mute\":true,\"status_updated\":true},\"netusb\":{\"play_info_updated\":true}}";
    int flags = apply_udp_event(&d, ev);
    assert(flags == 3);
    assert(d.volume == 95 && d.muted == 1);

    apply_playinfo_json(&d, "{\"response_code\":0,\"input\":\"spotify\",\"playback\":\"play\"}");
    assert(strcmp(d.playing, "playing") == 0);
    apply_playinfo_json(&d, "{\"response_code\":0,\"input\":\"spotify\",\"playback\":\"pause\"}");
    assert(strcmp(d.playing, "paused") == 0);
    /* stop MUST map to "idle" per Hub device_state.c */
    apply_playinfo_json(&d, "{\"response_code\":0,\"input\":\"spotify\",\"playback\":\"stop\"}");
    assert(strcmp(d.playing, "idle") == 0);

    printf("[+] yamaha-musiccast self-check passed\n");
    return 0;
}
