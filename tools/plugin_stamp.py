#!/usr/bin/env python3
"""Prints a short hash of the sources vicemp.dll is built from. native/build.sh puts it into the DLL;
tools/friend_pack.py compares, so a DLL of other sources is not given away as this one."""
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


if __name__ == "__main__":
    print(stamp())
