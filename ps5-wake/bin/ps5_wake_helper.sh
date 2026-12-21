#!/bin/sh
# Cold wake of a PlayStation over Bluetooth: spoofs the paired controller BD_ADDR,
# pages the console from that address, then restores the adapter BD_ADDR.
# Usage: ps5_wake_helper.sh <host_mac> <controller_mac>

HOST_MAC="$1"
CTRL_MAC="$2"
LOCK=/tmp/hub_btstack.lock
SPOOF_PSR=/tmp/ps5_spoof.psr

is_mac() {
    echo "$1" | grep -q '^[0-9A-Fa-f][0-9A-Fa-f]\(:[0-9A-Fa-f][0-9A-Fa-f]\)\{5\}$'
}
if ! is_mac "$HOST_MAC" || ! is_mac "$CTRL_MAC"; then
    echo "[-] ps5-wake: usage: $0 <host_mac> <controller_mac>" >&2
    exit 1
fi

PSR_BASE="/tmp/pskeys.psr"
[ -f "$PSR_BASE" ] || PSR_BASE="/lib/firmware/csr8811-a08.psr"
[ -f "$PSR_BASE" ] || PSR_BASE="/lib/firmware/csr8811-a06.psr"
if [ "$(uname -s)" != "Linux" ] && [ ! -f "$PSR_BASE" ]; then
    echo "[-] ps5-wake: no CSR8811 PS key file, wake skipped" >&2
    exit 1
fi

# One radio task at a time. The lock is created only when absent (noclobber), and while it
# exists the init.sh supervisor does not restart hub_btstack.
if ! ( set -C; : > "$LOCK" ) 2>/dev/null; then
    echo "[-] ps5-wake: radio busy ($LOCK exists), wake skipped" >&2
    exit 1
fi

# Non-default HCI adapter path (Linux USB CSR dongle, e.g. hci1 via BT_HCI_DEV or
# /data/harmony/bt_hci_dev.conf): leave hci0 / stock Harmony Hub CSR8811 path untouched.
# Precedence: /data/harmony/bt_hci_dev.conf wins over BT_HCI_DEV (per harmony-ng-linux#2).
HCI_DEV="hci0"
case "${BT_HCI_DEV:-}" in
    hci[0-9]|hci1[0-5]) HCI_DEV="$BT_HCI_DEV" ;;
    [0-9]|1[0-5]) HCI_DEV="hci$BT_HCI_DEV" ;;
    "") ;;
    *) echo "[!] ps5-wake: ignoring invalid BT_HCI_DEV '$BT_HCI_DEV', using hci0" >&2 ;;
esac
if [ -s /data/harmony/bt_hci_dev.conf ]; then
    _v=$(tr -d " \t\r\n" < /data/harmony/bt_hci_dev.conf)
    case "$_v" in
        hci[0-9]|hci1[0-5]) HCI_DEV="$_v" ;;
        [0-9]|1[0-5]) HCI_DEV="hci$_v" ;;
        *) echo "[!] ps5-wake: ignoring invalid bt_hci_dev.conf '$_v', keeping $HCI_DEV" >&2 ;;
    esac
fi

if [ "$(uname -s)" = "Linux" ] && { [ "$HCI_DEV" != "hci0" ] || [ ! -f "$PSR_BASE" ]; }; then
    BT_WAS_ACTIVE=0
    cleanup_usb() {
        rm -f "$LOCK"
        if [ "$BT_WAS_ACTIVE" = 1 ] && command -v systemctl >/dev/null 2>&1; then
            systemctl start hub_btstack.service >/dev/null 2>&1 || true
        fi
    }
    trap cleanup_usb EXIT
    trap 'exit 1' INT TERM HUP

    if ! command -v python3 >/dev/null 2>&1; then
        echo "[-] ps5-wake: python3 not found, USB CSR wake skipped" >&2
        exit 1
    fi

    DEV_ID="${HCI_DEV#hci}"

    if command -v systemctl >/dev/null 2>&1; then
        if systemctl is-active --quiet hub_btstack.service 2>/dev/null; then
            BT_WAS_ACTIVE=1
        fi
        systemctl stop hub_btstack.service >/dev/null 2>&1 || true
    fi
    killall -9 hub_btstack 2>/dev/null || true
    sleep 1

    python3 - "$DEV_ID" "$HOST_MAC" "$CTRL_MAC" << "PY"
import ctypes, fcntl, signal, socket, struct, sys, time

for _sig in (signal.SIGTERM, signal.SIGHUP):
    signal.signal(_sig, lambda *_: sys.exit(1))

dev_id = int(sys.argv[1])
host = bytes(int(x, 16) for x in sys.argv[2].split(":"))
ctrl = bytes(int(x, 16) for x in sys.argv[3].split(":"))

AF_BLUETOOTH = 31
BTPROTO_HCI = 1
HCI_CHANNEL_USER = 1
HCIDEVDOWN = 0x400448ca
libc = ctypes.CDLL("libc.so.6", use_errno=True)

def open_hci(wait_s=8.0):
    end = time.time() + wait_s
    last = None
    while time.time() < end:
        s = socket.socket(AF_BLUETOOTH, socket.SOCK_RAW, BTPROTO_HCI)
        try:
            fcntl.ioctl(s.fileno(), HCIDEVDOWN, dev_id)
            addr = struct.pack("<HHH", AF_BLUETOOTH, dev_id, HCI_CHANNEL_USER)
            if libc.bind(s.fileno(), addr, len(addr)) != 0:
                err = ctypes.get_errno()
                raise OSError(err, f"bind errno={err}")
            s.settimeout(2.0)
            return s
        except OSError as e:
            last = e
            s.close()
            time.sleep(0.25)
    raise last

def send_cmd(s, ogf, ocf, params=b""):
    opcode = (ogf << 10) | ocf
    s.send(struct.pack("<BHB", 0x01, opcode, len(params)) + params)
    return opcode

def wait_evt(s, evts, timeout=3.0, opcode=None):
    end = time.time() + timeout
    while True:
        rem = end - time.time()
        if rem <= 0:
            return None
        s.settimeout(rem)
        try:
            d = s.recv(512)
        except socket.timeout:
            return None
        if len(d) >= 3 and d[0] == 0x04 and d[1] in evts:
            if d[1] == 0x0E and opcode is not None:
                if len(d) < 6 or struct.unpack_from("<H", d, 4)[0] != opcode:
                    continue
            return d

def read_bd_addr(s):
    op = send_cmd(s, 0x04, 0x0009)
    ev = wait_evt(s, {0x0E}, 2.0, opcode=op)
    if ev and len(ev) >= 13 and ev[6] == 0:
        return ev[7:13][::-1]
    return None

def bccmd_set_bdaddr(s, a):
    p = bytes([
        0xC2, 0x02, 0x00, 0x0C, 0x00, 0x11, 0x47, 0x03, 0x70,
        0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x08, 0x00,
        a[3], 0x00, a[5], a[4], a[2], 0x00, a[1], a[0]
    ])
    send_cmd(s, 0x3F, 0x0000, p)
    end = time.time() + 1.5
    while True:
        rem = end - time.time()
        if rem <= 0:
            print("[-] ps5-wake: no BCCMD response to PSKEY_BDADDR", file=sys.stderr)
            return False
        ev = wait_evt(s, {0xFF}, rem)
        if not ev:
            print("[-] ps5-wake: no BCCMD response to PSKEY_BDADDR", file=sys.stderr)
            return False
        if len(ev) >= 4 and ev[3] == 0xC2:
            if len(ev) < 14:
                print(f"[-] ps5-wake: truncated BCCMD response len={len(ev)}", file=sys.stderr)
                return False
            st = struct.unpack_from("<H", ev, 12)[0]
            if st != 0:
                print(f"[-] ps5-wake: BCCMD PSKEY_BDADDR failed status=0x{st:04x}", file=sys.stderr)
                return False
            return True

def bccmd_warm_reset(s):
    p = bytes([
        0xC2, 0x02, 0x00, 0x09, 0x00, 0x12, 0x47, 0x02, 0x40,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    ])
    send_cmd(s, 0x3F, 0x0000, p)

rc = 1
spoofed = False
s = open_hci()
orig = read_bd_addr(s)
if orig is None:
    print("[-] ps5-wake: could not read original BD_ADDR, wake skipped", file=sys.stderr)
    s.close()
    sys.exit(1)
try:
    if bccmd_set_bdaddr(s, ctrl):
        spoofed = True
        bccmd_warm_reset(s)
        s.close()
        s = None
        time.sleep(1.0)
        s = open_hci(wait_s=8.0)
        op = send_cmd(s, 0x03, 0x0003)  # HCI Reset
        wait_evt(s, {0x0E}, 2.0, opcode=op)
        if read_bd_addr(s) != ctrl:
            print("[-] ps5-wake: CSR warm reset did not activate controller_mac", file=sys.stderr)
        else:
            params = host[::-1] + struct.pack("<HBBHB", 0xCC18, 0x02, 0x00, 0x0000, 0x01)
            send_cmd(s, 0x01, 0x0005, params)
            ev = wait_evt(s, {0x03}, 10.0)
            if ev and len(ev) >= 6:
                st = ev[3]
                handle = struct.unpack_from("<H", ev, 4)[0]
                print(f"[*] ps5-wake: page complete status=0x{st:02x} handle=0x{handle:04x}")
                if st == 0x00:
                    send_cmd(s, 0x01, 0x0006, struct.pack("<HB", handle, 0x13))
                    time.sleep(0.3)
                    rc = 0
            elif ev:
                print(f"[-] ps5-wake: truncated Connection Complete len={len(ev)}", file=sys.stderr)
            else:
                print("[-] ps5-wake: page timeout", file=sys.stderr)
finally:
    for _sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(_sig, signal.SIG_IGN)
    if spoofed:
        try:
            if s is None:
                s = open_hci(wait_s=8.0)
            if not bccmd_set_bdaddr(s, orig):
                print("[!] ps5-wake: restore PSKEY_BDADDR returned error", file=sys.stderr)
            bccmd_warm_reset(s)
            s.close()
            s = None
            time.sleep(1.0)
            s2 = open_hci(wait_s=8.0)
            try:
                op = send_cmd(s2, 0x03, 0x0003)  # HCI Reset
                wait_evt(s2, {0x0E}, 2.0, opcode=op)
                if read_bd_addr(s2) != orig:
                    print("[!] ps5-wake: restored BD_ADDR verification failed", file=sys.stderr)
            finally:
                s2.close()
        except Exception as e:
            print(f"[!] ps5-wake: restore failed: {e}", file=sys.stderr)
    if s is not None:
        try:
            s.close()
        except Exception:
            pass
sys.exit(rc)
PY
    exit $?
fi

RADIO_TAKEN=0

# Load a PS key file and restart the CSR8811 with it. The keys go over HCI (bccmd -t hci, about
# 0.3 s) while hci0 is attached; the chip's warm reset ends that BCSP link, so hciattach starts
# a new one (it returns once hci0 is up). bccmd over the bare UART after killing hciattach
# (BCSP, 3-5 s) failed often on Linux 6.18 and left the chip unreachable until a reboot; it
# stays only for a radio with no hci0.
reload() {
    if /usr/sbin/hciconfig hci0 >/dev/null 2>&1; then
        /usr/sbin/hciconfig hci0 up 2>/dev/null || true
        /usr/sbin/bccmd -t hci -d hci0 psload -r "$1" >/dev/null || return 1
        killall -9 hciattach 2>/dev/null
        sleep 1
    else
        killall -9 hciattach 2>/dev/null
        sleep 1
        /usr/sbin/bccmd -t bcsp -d /dev/ttyS0 -b 115200 psload -r "$1" >/dev/null || return 1
    fi
    /usr/sbin/hciattach ttyS0 bcsp >/dev/null 2>&1
    /usr/sbin/hciconfig hci0 up 2>/dev/null
    /usr/sbin/hciconfig hci0 sspmode 1 2>/dev/null
}

# Runs on every exit once the lock is held: a step that failed used to leave hub_btstack
# stopped, the spoofed address on air and the supervisor paused until a reboot
cleanup() {
    if [ "$RADIO_TAKEN" = 1 ]; then
        reload "$PSR_BASE" || echo "[!] ps5-wake: restoring the Hub BD_ADDR failed" >&2
    fi
    rm -f "$SPOOF_PSR" "$LOCK"
    # The supervisor starts hub_btstack again now that the lock is gone
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# CSR PSKey &0x0001 mapping: m[3], m[4]m[5], m[2], m[0]m[1]
PSR_VAL=$(echo "$CTRL_MAC" | tr 'A-Z' 'a-z' | sed 's/\([0-9a-f]\{2\}\):\([0-9a-f]\{2\}\):\([0-9a-f]\{2\}\):\([0-9a-f]\{2\}\):\([0-9a-f]\{2\}\):\([0-9a-f]\{2\}\)/0x\4 0x\5\6 0x\3 0x\1\2/')
grep -v '&0x0001' "$PSR_BASE" > "$SPOOF_PSR"
echo "&0x0001 = $PSR_VAL" >> "$SPOOF_PSR"

# Stop hub_btstack (its HCI reset would abort the page)
RADIO_TAKEN=1
killall -9 hub_btstack 2>/dev/null

# Restart the CSR8811 with the controller's BD_ADDR
if ! reload "$SPOOF_PSR"; then
    echo "[-] ps5-wake: loading the controller BD_ADDR failed" >&2
    exit 1
fi

# Page the console with R2 page scan and role switch
BIN_DIR=$(cd "$(dirname "$0")" && pwd)
"$BIN_DIR/ps5_page" "$HOST_MAC" 2 10
RC=$?
echo "[*] ps5-wake: ps5_page exited with $RC"
sleep 1
exit "$RC"
