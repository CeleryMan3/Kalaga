#!/usr/bin/env python3
"""Makes the zip a friend needs to join your server from another PC.

  tools/friend_pack.py --server ADDRESS:PORT --name THEIR_NAME [--server-key KEY] [--password WORD] [--out FILE]
                       [--server-bin FILE]

ADDRESS is how the friend reaches your server: your address on the same network, or the outside
address `mp-server --open-port` prints (that opens a port on your router while the server runs:
your choice, this tool does not do it). KEY is the `server key` line mp-server prints; with it the
friend's game takes no other server for yours. In the zip: vicemp.dll, a vicemp.ini and a page
of instructions. Your own vicemp.id (who you are to the server) is never put in, nor anything of
the game. It is made only if the DLL and the server you run (--server-bin, or the newest
build*/mp-server) speak the same protocol and are both built from the sources here. With --password the zip holds the password: give it only to the friend.
"""
import argparse, pathlib, re, sys, zipfile

from plugin_stamp import server_stamp, stamp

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


def read_mark(path, what, how):
    mark = re.search(what.encode() + rb"-build protocol=(\d{3}) source=([0-9a-z]+)\0", path.read_bytes())
    if not mark:
        fail(f"{path} does not say what protocol it speaks (an old build, or not {what}): build it again ({how})")
    return int(mark[1]), mark[2].decode()


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("--server", required=True)
    a.add_argument("--name", required=True)
    a.add_argument("--server-key", default="")
    a.add_argument("--password", default="")
    a.add_argument("--dll", type=pathlib.Path, default=ROOT / "native/out/vicemp.dll")
    a.add_argument("--server-bin", type=pathlib.Path, help="the mp-server you run (default: the newest in build*/)")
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
    # engine/messages.hpp: valid_password. What passes here reaches the friend's game byte for byte.
    word = o.password.encode("utf-8", "surrogateescape")
    if len(word) > 128 or word != word.strip(b" \t") or any(c < 32 or c == 127 for c in word):
        fail("a password is 1 to 128 bytes without control characters, and no space or tab at either end")
    if not o.dll.is_file():
        fail(f"no {o.dll}: build it first (native/build.sh)")
    # What the two files themselves say they are. The same number is not enough: both must be of the
    # sources here, so that they are of each other's.
    server_bin = o.server_bin or max(ROOT.glob("build*/mp-server"), key=lambda p: p.stat().st_mtime, default=None)
    if not server_bin or not server_bin.is_file():
        fail(f"no {server_bin or 'mp-server in ' + str(ROOT) + '/build*'}: build the server first, or name the one you run with --server-bin")
    protocol, source = read_mark(o.dll, "vicemp", "native/build.sh")
    served, server_source = read_mark(server_bin, "mp-server", "cmake --build")
    if protocol != served:
        fail(f"{o.dll} speaks protocol {protocol}, {server_bin} {served}: build both again")
    if source != stamp():
        fail(f"{o.dll} was built from other sources than those here: run native/build.sh")
    if server_source != server_stamp():
        fail(f"{server_bin} was built from other sources than those here: build it again (cmake --build)")
    ini = f"enabled=1\nserver={o.server}\nname={o.name}\npassword={o.password}\nserver_key={o.server_key}\ntrace=0\n"
    o.out.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(o.out, "w", zipfile.ZIP_DEFLATED) as z:
        z.write(o.dll, "vicemp.dll")
        z.writestr("vicemp.ini", ini.encode("utf-8", "surrogateescape"))
        z.writestr("READ ME.txt", TEXT.format(server=o.server, protocol=protocol).replace("\n", "\r\n"))
    print(f"{o.out}: protocol {protocol}, for {o.name} to join {o.server} ({server_bin})" + (" (holds the password)" if o.password else ""))


main()
