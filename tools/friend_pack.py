#!/usr/bin/env python3
"""Makes the zip a friend needs to join your server from another PC.

  tools/friend_pack.py --server ADDRESS:PORT --name THEIR_NAME [--server-key KEY] [--password WORD] [--out FILE]

ADDRESS is how the friend reaches your server: your address on the same network, or the outside
address `mp-server --open-port` prints (that opens a port on your router while the server runs:
your choice, this tool does not do it). KEY is the `server key` line mp-server prints; with it the
friend's game takes no other server for yours. In the zip: vicemp.dll, a vicemp.ini and a page
of instructions. Your own vicemp.id (who you are to the server) is never put in, nor anything of
the game. With --password the zip holds the password: give it only to the friend.
"""
import argparse, pathlib, re, sys, zipfile

from plugin_stamp import stamp

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEXT = """Joining {server} (protocol {protocol})

1. You need the same build of the game as the server's other players (Xbox Series 1.0.2.1),
   already starting under larp on your PC. Nothing of the game is in this zip.
2. Put vicemp.dll and vicemp.ini into the `mods` folder of the game's larp folder
   (beside `bin`; make the folder if there is none).
3. Start the game and load into the world. In the corner it says whether it is connected;
   the same, with reasons, is in mods/vicemp.log.
4. T opens the chat.

It does not connect: is the server running, and is its UDP port open to you? "Another version"
means one of the two has an older vicemp: ask for a new zip.
To switch it off: enabled=0 in vicemp.ini, and start the game again.
If something looks wrong: trace=1 in vicemp.ini, play it again, then send vicemp.log and
vicemp-trace.csv (vicemp.id is your own key: never send it to anyone).
"""


def fail(why):
    sys.exit("friend_pack: " + why)


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("--server", required=True)
    a.add_argument("--name", required=True)
    a.add_argument("--server-key", default="")
    a.add_argument("--password", default="")
    a.add_argument("--dll", type=pathlib.Path, default=ROOT / "native/out/vicemp.dll")
    a.add_argument("--out", type=pathlib.Path, default=ROOT / "run/vicemp-friend.zip")
    o = a.parse_args()
    port = re.fullmatch(r"(?:\[[0-9a-fA-F:]+\]|[A-Za-z0-9.-]+):(\d{1,5})", o.server)
    if not port or not 1 <= int(port[1]) <= 65535:
        fail("--server is ADDRESS:PORT, e.g. 192.168.1.20:30120 (IPv6 in [ ])")
    if re.match(r"(127\.|localhost|0\.0\.0\.0|\[::1?\])", o.server):
        fail(f"{o.server} is this PC itself: a friend's game would look for the server on its own PC")
    if not re.fullmatch(r"[A-Za-z0-9_.-]{1,20}", o.name):
        fail("--name is 1-20 of A-Z a-z 0-9 _ . -")
    if o.server_key and not re.fullmatch(r"[0-9a-fA-F]{64}", o.server_key):
        fail("--server-key is the 64 digits of mp-server's `server key` line")
    if re.search(r"[\r\n]", o.password):
        fail("the password must be one line")
    if not o.dll.is_file():
        fail(f"no {o.dll}: build it first (native/build.sh)")
    # What the DLL itself says it is: it must speak the protocol of the server built from this tree, and be built from it.
    mark = re.search(rb"vicemp-build protocol=(\d{3}) source=([0-9a-z]+)\0", o.dll.read_bytes())
    if not mark:
        fail(f"{o.dll} does not say what protocol it speaks (built before protocol 17, or not vicemp): run native/build.sh")
    protocol, source = int(mark[1]), mark[2].decode()
    server = int(re.search(r"kProtocol\s*=\s*(\d+)", (ROOT / "engine/messages.hpp").read_text())[1])
    if protocol != server:
        fail(f"{o.dll} speaks protocol {protocol}, the server here {server}: run native/build.sh")
    if source != stamp():
        fail(f"{o.dll} was built from other sources than those here: run native/build.sh")
    ini = f"enabled=1\nserver={o.server}\nname={o.name}\npassword={o.password}\nserver_key={o.server_key}\ntrace=0\n"
    o.out.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(o.out, "w", zipfile.ZIP_DEFLATED) as z:
        z.write(o.dll, "vicemp.dll")
        z.writestr("vicemp.ini", ini)
        z.writestr("READ ME.txt", TEXT.format(server=o.server, protocol=protocol).replace("\n", "\r\n"))
    print(f"{o.out}: protocol {protocol}, for {o.name} to join {o.server}" + (" (holds the password)" if o.password else ""))


main()
