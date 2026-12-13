#!/usr/bin/env python3
"""tools/friend_pack.py against what the plugin reads: every password it takes is the same one in
the friend's game. Usage: tests/friend_pack.py MP_TESTS  (its --ini-password prints, in hex, the
password the plugin's own reader finds in a file). The DLL and the server are stand-ins that only
carry their marks."""
import pathlib, subprocess, sys, tempfile, zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "tools"))
from plugin_stamp import server_stamp, stamp
import re

protocol = int(re.search(r"kProtocol\s*=\s*(\d+)", (ROOT / "engine/messages.hpp").read_text())[1])
GOOD = [b"x", b"two words", b"#hash", b"a=b", b"=", "שלום".encode(), b"\xff\xfe", b"p" * 128, b"a\\b\"c'd"]
BAD = [b"seven77 ", b" x", b"x\t", b"a\nb", b"a\rb", b"a\x1ab", b"p" * 129, b"p" * 300]
bad = 0


def check(ok, what):
    global bad
    if not ok:
        bad += 1
        print("FAILED", what)


with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d)

    def mark(name, what, n, source):
        (d / name).write_bytes(b"..%s-build protocol=%03d source=%s\0.." % (what, n, source.encode()))
        return d / name

    dll, server = mark("dll", b"vicemp", protocol, stamp()), mark("server", b"mp-server", protocol, server_stamp())

    def pack(word=b"", dll=dll, server=server):
        out = d / "f.zip"
        out.unlink(missing_ok=True)
        r = subprocess.run([sys.executable, "-B", ROOT / "tools/friend_pack.py", "--server", "10.0.0.1:30120", "--name", "F", "--dll", dll,
                            "--server-bin", server, "--out", out, "--password", word], capture_output=True)
        return out if r.returncode == 0 and out.exists() else None

    for word in GOOD:
        out = pack(word)
        check(out, f"{word[:20]!r} is refused")
        if out:
            (d / "ini").write_bytes(zipfile.ZipFile(out).read("vicemp.ini"))
            read = subprocess.run([sys.argv[1], "--ini-password", d / "ini"], capture_output=True, text=True).stdout.strip()
            check(read == word.hex(), f"{word[:20]!r} is read as {read[:60]}")
    for word in BAD:
        check(pack(word) is None, f"{word[:20]!r} is taken")
    check(pack(dll=mark("old", b"vicemp", protocol - 1, stamp())) is None, "a DLL of the protocol before is taken")
    check(pack(server=mark("olds", b"mp-server", protocol - 1, server_stamp())) is None, "a server of the protocol before is taken")
    check(pack(server=mark("other", b"mp-server", protocol, "0" * 16)) is None, "a server of other sources is taken")
    check(pack(server=mark("none", b"nothing", protocol, server_stamp())) is None, "a file without a mark is taken")
print("friend_pack:", "all passed" if not bad else f"{bad} failed")
sys.exit(bool(bad))
