#!/usr/bin/env python3
"""Packs the logs of a playtest into one .tar.gz, with what is private taken out.

  tools/bundle_logs.py [--mods DIR] [--out FILE] [FILE ...]

DIR is the game's mods folder: vicemp.log, vicemp-trace.csv, vicemp.ini and ViceHook.log are
taken from it. FILEs are anything else that helps: the server's log, mp-bot's output and trace,
the launcher's log. The bundle stays on this machine: nothing is sent anywhere.

Taken out: passwords and keys, any run of 64 hex digits, IP addresses (the same one keeps the
same number, so two logs can still be matched; 127.0.0.1 stays), e-mail addresses, home
folders, this machine's name and its user's. Players' names and chat lines stay: look through
the files before giving them to anyone. vicemp.id is never read.
"""
import argparse, getpass, io, ipaddress, os, re, socket, sys, tarfile, time

MOST = 120_000_000  # bytes of one file; of a longer one the end is kept


class Cleaner:
    def __init__(self, user=None, host=None):
        self.addresses = {}
        self.words = [w for w in (user or getpass.getuser(), host or socket.gethostname()) if len(w) >= 3]

    def address(self, m):
        text = m.group(0)
        try:
            ip = ipaddress.ip_address(text)
        except ValueError:
            return text
        if ip.is_loopback or ip.is_unspecified or text == "1.0.2.1":  # (the game's version)
            return text
        return self.addresses.setdefault(str(ip), f"<address-{len(self.addresses) + 1}>")

    def clean(self, text):
        text = re.sub(r"(?im)^(\s*(?:password|server_key|identity|key)\s*=\s*).+$", r"\1<removed>", text)
        text = re.sub(r"(?i)(--(?:password|identity)[ =]+)(?:\"[^\"\n]*\"|'[^'\n]*'|\S+)", r"\1<removed>", text)
        text = re.sub(r"(?<![0-9A-Fa-f])[0-9A-Fa-f]{64}(?![0-9A-Fa-f])", "<key>", text)
        text = re.sub(r"[\w.+-]+@[\w-]+\.[\w.-]+", "<e-mail>", text)
        text = re.sub(r"(?i)((?:/home/|/Users/|[A-Z]:\\+Users\\+|/media/|/run/user/))[^/\\\s\"':,]+", r"\1<user>", text)
        text = re.sub(r"(?<![\w.])(?:\d{1,3}\.){3}\d{1,3}(?!\w|\.\d)", self.address, text)
        text = re.sub(r"(?<![\w:])(?:[0-9A-Fa-f]{0,4}:){2,7}[0-9A-Fa-f]{0,4}(?![\w:])", self.address, text)
        for w in self.words:
            text = re.sub(r"(?i)(?<![A-Za-z0-9])" + re.escape(w) + r"(?![A-Za-z0-9])", "<user>", text)
        return text


def read(path):
    size = os.path.getsize(path)
    with open(path, "rb") as f:
        if size > MOST:
            f.seek(size - MOST)
            f.readline()
        return f.read().decode("utf-8", "replace")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mods")
    ap.add_argument("--out", default=time.strftime("vicemp-logs-%Y%m%d-%H%M%S.tar.gz"))
    ap.add_argument("files", nargs="*")
    a = ap.parse_args()
    files = list(a.files)
    if a.mods:
        files += [p for p in (os.path.join(a.mods, n) for n in ("vicemp.log", "vicemp-trace.csv", "vicemp.ini", "ViceHook.log")) if os.path.isfile(p)]
    if not files:
        sys.exit("nothing to pack: give --mods DIR or files")
    for p in files:
        if not os.path.isfile(p):
            sys.exit(f"not a file: {p}")
        if os.path.basename(p) == "vicemp.id" or p.endswith(".key"):
            sys.exit(f"that is a secret key, not a log: {p}")
    cleaner, used = Cleaner(), set()
    with tarfile.open(a.out, "w:gz") as tar:
        for p in files:
            name = cleaner.clean(os.path.basename(p))
            while name in used:
                name = "again-" + name
            used.add(name)
            data = cleaner.clean(read(p)).encode()
            info = tarfile.TarInfo(name)
            info.size, info.mtime = len(data), int(os.path.getmtime(p))
            tar.addfile(info, io.BytesIO(data))
            print(f"  {name}  {len(data)} bytes")
    print(f"{a.out}: {len(files)} files, private things taken out. Players' names and chat are still in it.")


if __name__ == "__main__":
    main()
