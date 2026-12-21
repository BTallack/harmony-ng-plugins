/* Unit self-check for denon-avr parsing, IAC stripping, zones, and input mapping. */
#include <assert.h>
#define DENON_AVR_TEST
#include "denon_avr.c"

int main(void) {
    /* Volume parsing (2-digit and 3-digit half-dB) */
    assert(parse_vol_digits("45") == 450);
    assert(parse_vol_digits("455") == 455);
    assert(parse_vol_digits("00") == 0);
    assert(parse_vol_digits("98") == 980);
    assert(parse_vol_digits("985") == 985);
    assert(parse_vol_digits("UP") == -1);
    assert(parse_vol_digits("4") == -1);

    /* Main Zone Telnet state + IAC stripping + split chunk */
    denon_dev_t d;
    memset(&d, 0, sizeof(d));
    d.zone = 1;
    d.power = -1;
    d.muted = -1;
    d.vol_tenths = -1;
    d.max_vol_tenths = DEFAULT_MAX_VOL_TENTHS;
    d.n_inputs = 2;
    strcpy(d.inputs[0].name, "Cable Box");
    strcpy(d.inputs[0].command, "InputCable");
    strcpy(d.inputs[1].name, "Blu-ray");
    strcpy(d.inputs[1].command, "InputBluRay");

    const unsigned char chunk1[] = { 0xFF, 0xFB, 0x01, 'P', 'W', 'O', 'N', '\r', 'Z', 'M' };
    const unsigned char chunk2[] = { 'O', 'N', '\r', 'M', 'V', 'M', 'A', 'X', ' ', '8', '0', '\r',
                                     'M', 'V', '4', '5', '5', '\r', 'M', 'U', 'O', 'N', '\r',
                                     'S', 'I', 'S', 'A', 'T', '/', 'C', 'B', 'L', '\r', '\n' };
    dev_rx_feed(&d, chunk1, sizeof(chunk1));
    dev_rx_feed(&d, chunk2, sizeof(chunk2));
    assert(d.available == 1);
    assert(d.power == 1);
    assert(d.max_vol_tenths == 800);
    assert(d.vol_tenths == 455);
    assert(d.muted == 1);
    assert(strcmp(d.input_code, "SAT/CBL") == 0);
    assert(strcmp(d.input_name, "Cable Box") == 0);

    /* ZMOFF turns Zone 1 off even when PWON was seen earlier */
    dev_rx_feed(&d, (const unsigned char *)"ZMOFF\r", 6);
    assert(d.power == 0);

    /* Zone 2 messages */
    denon_dev_t z2;
    memset(&z2, 0, sizeof(z2));
    z2.zone = 2;
    z2.power = -1;
    z2.muted = -1;
    z2.vol_tenths = -1;
    z2.max_vol_tenths = DEFAULT_MAX_VOL_TENTHS;
    dev_rx_feed(&z2, (const unsigned char *)"Z2ON\rZ2325\rZ2MUOFF\rZ2BD\rZ2QUICK1\r", 34);
    assert(z2.power == 1);
    assert(z2.vol_tenths == 325);
    assert(z2.muted == 0);
    assert(strcmp(z2.input_code, "BD") == 0);
    assert(strcmp(z2.input_name, "InputBluRay") == 0);

    /* Volume clamping command builder */
    char cmd[64];
    assert(build_ascii_command(1, 800, "Volume", 99, cmd, sizeof(cmd)) == 0);
    assert(strcmp(cmd, "MV80") == 0);
    assert(build_ascii_command(2, 980, "InputCable", 0, cmd, sizeof(cmd)) == 0);
    assert(strcmp(cmd, "Z2SAT/CBL") == 0);

    /* HTTP XML parsing */
    const char *xml = "<item><ZonePower><value>ON</value></ZonePower><MasterVolume><value>-34.5</value></MasterVolume>"
                      "<Mute><value>off</value></Mute><InputFuncSelect><value>BD</value></InputFuncSelect></item>";
    apply_http_xml(&d, xml);
    assert(d.power == 1 && d.vol_tenths == 455 && d.muted == 0 && strcmp(d.input_name, "Blu-ray") == 0);

    printf("[+] denon-avr self-check passed\n");
    return 0;
}
