# MantelMount MM860 (UDP)

Moves a MantelMount MM860 over the local network with the mount's own UDP protocol (port 81, ASCII, CR-terminated).

| Command | Sent | Notes |
|---|---|---|
| `Home` | `MMR0` | recall Home |
| `M1`..`M9` | `MMR1`..`MMR9` | recall a saved position |
| `Stop` | `MMJ0` | stop moving |
| `SaveM1`..`SaveM9` | `MMS1`..`MMS9` | save the current position |
| `JogUp/Down/Left/Right` (or `Direction*`) | `MMJ2/4/3/1` | moves while the key is held; stops on release or after 600 ms without a repeat |

`MMQ` (status) is never accepted as a command; the plugin has no pairing step.
Device config: `host` (mount IP) and `port` (default 81). Nothing is written to flash.

Test: `gcc -I <harmony-ng-plugins>/common mantelmount_udp.c -o /tmp/mm && python3 test_fake_mount.py /tmp/mm /tmp/work`
