/* Sky Q (DE/UK) local protocol: REST status on port 9006, remote keys on TCP port 49160.
 * Plain POSIX, no Harmony-NG dependency (testable on its own). Taken from pyskyqremote
 * (RogerSelwyn/skyq_remote: const.py COMMANDS, classes/deviceaccess.py send_command).
 * Reentrant: no static buffers. Every wait is bounded by timeout_ms in total. */
#ifndef SKYQ_PROTOCOL_H
#define SKYQ_PROTOCOL_H

#define SKYQ_REMOTE_PORT 49160
#define SKYQ_REST_PORT 9006

typedef enum { SKYQ_ABORTED = -2, SKYQ_OFFLINE = -1, SKYQ_STANDBY = 0, SKYQ_ON = 1 } skyq_power_t;

/* Key code of a command name (Harmony or pyskyqremote spelling, case ignored), -1 unknown */
int skyq_key_code(const char *name);

/* port in 1..65535 */
int skyq_port_ok(int port);

/* The remote port's handshake only, no key: 0 when the box is ready for keys, -1 otherwise */
int skyq_probe_remote(const char *host, int port, int timeout_ms);

/* One key press (key-down and key-up frame) after the box's handshake. 0 ok, -1 error. */
int skyq_send_key(const char *host, int port, int code, int timeout_ms);

/* GET /as/system/information, field "activeStandby": ON (false), STANDBY (true), OFFLINE */
skyq_power_t skyq_power_state(const char *host, int port, int timeout_ms);

/* The same, given up as SKYQ_ABORTED as soon as abort_fd (>= 0) is readable: a background check
 * that must not hold back the caller's own input */
skyq_power_t skyq_power_state_ex(const char *host, int port, int timeout_ms, int abort_fd);

/* "on", "off" or "offline" */
const char *skyq_power_name(skyq_power_t s);

#endif
