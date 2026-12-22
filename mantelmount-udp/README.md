# MantelMount MM860 (UDP)

Moves a MantelMount MM860 over the local network with the mount's own UDP protocol (port 81, ASCII, CR-terminated).

| Command | Sent | Notes |
|---|---|---|
| `Home` | `MMR0` | recall Home |
| `M1`..`M9` | `MMR1`..`MMR9` | recall a saved position |
| `Stop` | `MMJ0` | stop moving |
| `SaveM1`..`SaveM9` | `MMS1`..`MMS9` | save the current position |
| `JogUp/Down/Left/Right` (or `Direction*`) | `MMJ2/4/3/1` | moves while the key is held; stops on release, or when no repeat arrives within 1.5 times the longest gap seen between the events of this jog (at least 600 ms, at most 1.5 s) |

Because of that deadline, if the release event is lost the motor can keep running for up to 1.5 s.

`MMQ` (status) is never accepted as a command. It is only sent by the **Check** button (the pairing step), which asks the mount for its status and reports its firmware.
Device config: `host` (mount IP) and `port` (default 81). Nothing is written to flash.

Test: `gcc -I <harmony-ng-plugins>/common mantelmount_udp.c -o /tmp/mm && python3 test_fake_mount.py /tmp/mm /tmp/work`
