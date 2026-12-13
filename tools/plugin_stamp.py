#!/usr/bin/env python3
"""Prints a short hash of the sources vicemp.dll is built from. native/build.sh puts it into the DLL;
tools/friend_pack.py compares, so a DLL of other sources is not given away as this one.
server_stamp() is the same for mp-server, whose hash CMakeLists.txt makes."""
import hashlib, pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent


def stamp(root=ROOT):
    files = [root / "engine/client_core.cpp", root / "engine/crypto.cpp", root / "native/hook.cpp", root / "native/plugin.cpp"]
    files += [p for p in (root / "engine").glob("*.hpp") if p.name != "server.hpp"]
    files += [*(root / "native").glob("*.hpp"), *(root / "native").glob("*.inc")]
    h = hashlib.sha256()
    for p in sorted(files):
        h.update(p.relative_to(root).as_posix().encode() + b"\0" + p.read_bytes() + b"\0")
    return h.hexdigest()[:16]


def server_stamp(root=ROOT):
    files = [*(root / "engine").glob("*.cpp"), *(root / "engine").glob("*.hpp"), root / "apps/server_main.cpp"]
    lines = sorted(f"{p.relative_to(root).as_posix()} {hashlib.sha256(p.read_bytes()).hexdigest()}\n" for p in files)
    return hashlib.sha256("".join(lines).encode()).hexdigest()[:16]


if __name__ == "__main__":
    print(stamp())
