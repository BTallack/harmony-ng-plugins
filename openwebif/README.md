# OpenWebif for Enigma2

Choose Enigma2 (OpenWebif) in Device Studio. Enter the receiver IPv4 and HTTP port (typically 80). For anonymous access leave both credentials blank. Otherwise supply both username and password. HTTP Basic sends credentials without encryption. Use only on a trusted network. Protect device exports and backups. HTTPS and session tokens are unsupported.

Start with Info and Exit. Keep existing IR mappings until you have tested your keymap. Arrows, channel and volume accept repeats. PowerOn wakes from regular standby, PowerOff enters standby and PowerToggle switches between the two. Deep standby disables network access. No polling, persistent state or inbound network listener.

Tested for basic operation on a Vu+ Zero 4K with OpenATV 7.6 and Harmony-NG 3.1.2 without authentication. Authentication tested with a mock receiver only. Other keymaps may differ.

From this directory run python3 generate.py after editing the command list to refresh commands.inc and manifest.json. Run the repository build and host tests from the root. The host test also runs standalone on Linux:

    gcc -Wall -Werror -I../common openwebif.c -o /tmp/openwebif-test
    python3 test.py /tmp/openwebif-test
