// The saved world: what a server keeps from one run to the next, in one text file.
//   mpworld 3                (the version; a file of a newer one is not touched)
//   player NAME x y z heading health seconds last_seen OWNER WORLD [x y z heading]
//                            (OWNER: a key, or -; WORLD: which world that place is in; when it
//                            is not 0, the last place in world 0 follows, if there was one)
//   var KEY VALUE            (a world variable: every client is told)
//   store KEY VALUE          (a script's own data; both escaped)
//   end N                    (N: how many lines came before it; a file without it was cut short)
// Version 2 had no OWNER - and no WORLD; version 1 no last line either. Both are read, and the
// file as it was is kept as PATH.v2 (PATH.v1) before the first write over it.
// Written to a temporary file, put on disk and renamed, so a crash mid-write leaves the old file whole.
#pragma once
#include "types.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mp {

struct SavedPlayer {
    Vec3 pos;
    float heading = 0;
    uint8_t world = 0;      // the one `pos` is in
    bool has_home = false;  // its last place in world 0 is known (in world 0 that is `pos`)
    Vec3 home;
    float home_heading = 0;
    int health = 100;
    double seconds = 0;     // played in all
    uint64_t last_seen = 0; // unix time
    std::string owner;      // the key (hex) of the player this name's record belongs to; empty: whoever uses the name
};

struct World {
    std::map<std::string, SavedPlayer> players; // by name
    std::map<std::string, std::string> vars;
    std::map<std::string, std::string> store;
    static constexpr int kVersion = 3;
    int file_version = 0; // of the file it was read from (0: none)
    static constexpr size_t kMaxPlayers = 10000, kMaxStore = 4096, kMaxStoreValue = 4096, kMaxStoreKey = 64;

    static std::string escape(const std::string& s) {
        std::string o;
        for (unsigned char c : s) {
            if (c == '\\') o += "\\\\";
            else if (c <= 32 || c >= 127) { char b[8]; std::snprintf(b, sizeof b, "\\x%02X", c); o += b; }
            else o += static_cast<char>(c);
        }
        return o;
    }
    static std::string unescape(const std::string& s) {
        std::string o;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] != '\\' || i + 1 >= s.size()) { o += s[i]; continue; }
            if (s[i + 1] == '\\') { o += '\\'; ++i; }
            else if (s[i + 1] == 'x' && i + 3 < s.size()) { o += static_cast<char>(std::strtoul(s.substr(i + 2, 2).c_str(), nullptr, 16)); i += 3; }
            else o += s[i];
        }
        return o;
    }

    // Drops the records seen longest ago until `most` are left.
    void keep_newest(size_t most) {
        if (players.size() <= most) return;
        std::vector<std::pair<uint64_t, std::string>> by_age;
        by_age.reserve(players.size());
        for (const auto& [name, p] : players) by_age.emplace_back(p.last_seen, name);
        const auto cut = by_age.begin() + static_cast<long>(players.size() - most);
        std::nth_element(by_age.begin(), cut, by_age.end());
        for (auto i = by_age.begin(); i != cut; ++i) players.erase(i->second);
    }

    // The whole file, as it is. False: it could not be read to its end.
    static bool read_file(const std::string& path, std::string& out) {
        out.clear();
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        char b[65536];
        for (size_t n; (n = std::fread(b, 1, sizeof b, f)) > 0;) out.append(b, n);
        const bool ok = !std::ferror(f);
        return std::fclose(f) == 0 && ok;
    }
    static void sync_dir(const std::string& path) {
        const size_t slash = path.find_last_of('/');
        const std::string dir = slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
        const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0) { ::fsync(fd); ::close(fd); }
    }
    // A copy of PATH beside it, on the disk and read back to be sure: PATH + `tail`, or with
    // .2, .3 ... after it when another copy has that name (none is ever written over; one that
    // is the same already will do). Where it is, or "" when it could not be made.
    static std::string copy_aside(const std::string& path, const std::string& tail) {
        std::string all, have;
        if (!read_file(path, all)) return {};
        for (int n = 1; n < 1000; ++n) {
            const std::string to = path + tail + (n > 1 ? "." + std::to_string(n) : "");
            const int fd = ::open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (fd < 0) {
                if (errno != EEXIST) return {};
                if (read_file(to, have) && have == all) return to;
                continue;
            }
            size_t done = 0;
            while (done < all.size()) {
                const ssize_t k = ::write(fd, all.data() + done, all.size() - done);
                if (k < 0 && errno == EINTR) continue;
                if (k <= 0) break;
                done += static_cast<size_t>(k);
            }
            bool ok = done == all.size() && ::fsync(fd) == 0;
            ok = ::close(fd) == 0 && ok;
            if (ok && read_file(to, have) && have == all) { sync_dir(to); return to; }
            ::unlink(to.c_str()); // half a copy is worse than none: it would be taken for one
            return {};
        }
        return {};
    }

    // None: there is no file yet. Unreadable: there is one and it cannot be read. NotOurs: it
    // is some other file. Newer: a later version of this server wrote it, and may have put in
    // it what this one would lose. Cut: ours, but it ends before its last line: what could be
    // read is loaded (the caller keeps a copy of the file before anything is written over it).
    enum class Load { Ok, None, Unreadable, NotOurs, Cut, Newer };
    Load load(const std::string& path) {
        FILE* f = std::fopen(path.c_str(), "r");
        if (!f) return errno == ENOENT ? Load::None : Load::Unreadable;
        char line[4096];
        bool first = true, ok = true, ended = false, newer = false;
        int version = 0;
        long lines = 0;
        for (;;) {
            std::string s; // a whole line, however long
            while (std::fgets(line, sizeof line, f)) { s += line; if (s.back() == '\n' || s.size() > (1u << 20)) break; }
            if (s.empty()) break;
            if (s.back() != '\n') break; // a line that was never finished is not read (a cut file: half a name, half a key)
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            if (first) {
                first = false;
                if (s.rfind("mpworld ", 0) != 0) { ok = false; break; }
                const long v = std::strtol(s.c_str() + 8, nullptr, 10);
                if (v < 1) { ok = false; break; }
                if (v > kVersion) { newer = true; break; }
                version = static_cast<int>(v); ++lines;
                continue;
            }
            if (s.rfind("end ", 0) == 0) { ended = std::atol(s.c_str() + 4) == lines; break; }
            ++lines;
            auto sp = s.find(' ');
            if (sp == std::string::npos) continue;
            std::string kind = s.substr(0, sp), rest = s.substr(sp + 1);
            auto sp2 = rest.find(' ');
            std::string key = rest.substr(0, sp2), val = sp2 == std::string::npos ? std::string{} : rest.substr(sp2 + 1);
            if (kind == "player") {
                SavedPlayer p;
                if (!key.empty() && key.size() <= 20 && read_player(val, version, p)) {
                    players[key] = p;
                    if (players.size() >= 2 * kMaxPlayers) keep_newest(kMaxPlayers);
                }
            } else if (kind == "var") { if (vars.size() < 64) vars[key] = val; }
            else if (kind == "store" && store.size() < kMaxStore) store[unescape(key)] = unescape(val);
        }
        const bool broke = std::ferror(f) != 0;
        std::fclose(f);
        if (broke) return Load::Unreadable;
        if (newer) return Load::Newer;
        if (!ok) return Load::NotOurs;
        if (first) return Load::Cut; // an empty file: a write that never got going
        keep_newest(kMaxPlayers);
        file_version = version;
        return version < 2 || ended ? Load::Ok : Load::Cut;
    }

    static bool read_player(const std::string& val, int version, SavedPlayer& p) {
        unsigned long long seen = 0;
        char owner[66] = "";
        int used = 0, in_world = 0;
        if (std::sscanf(val.c_str(), "%f %f %f %f %d %lf %llu%n", &p.pos.x, &p.pos.y, &p.pos.z, &p.heading, &p.health, &p.seconds, &seen, &used) < 7 || !p.pos.finite() || !std::isfinite(p.heading)) return false;
        p.last_seen = seen;
        const char* rest = val.c_str() + used;
        const int got = std::sscanf(rest, "%65s%n", owner, &used);
        if (got >= 1 && std::strlen(owner) == 64 && std::strspn(owner, "0123456789abcdef") == 64) p.owner = owner;
        if (version < 3) { p.has_home = true; p.home = p.pos; p.home_heading = p.heading; return true; }
        if (got < 1) return false;
        Vec3 h; float hh = 0;
        const int more = std::sscanf(rest + used, "%d %f %f %f %f", &in_world, &h.x, &h.y, &h.z, &hh);
        if (more < 1 || in_world < 0 || in_world > 255) return false;
        p.world = static_cast<uint8_t>(in_world);
        if (p.world == 0) { p.has_home = true; p.home = p.pos; p.home_heading = p.heading; }
        else if (more == 5 && h.finite() && std::isfinite(hh)) { p.has_home = true; p.home = h; p.home_heading = hh; }
        return true;
    }

    bool save(const std::string& path) const {
        std::string tmp = path + ".tmp";
        FILE* f = std::fopen(tmp.c_str(), "w");
        if (!f) return false;
        std::fprintf(f, "mpworld %d\n", kVersion);
        for (const auto& [name, p] : players) {
            std::fprintf(f, "player %s %.3f %.3f %.3f %.4f %d %.1f %llu %s %d", name.c_str(), static_cast<double>(p.pos.x), static_cast<double>(p.pos.y), static_cast<double>(p.pos.z),
                         static_cast<double>(p.heading), p.health, p.seconds, static_cast<unsigned long long>(p.last_seen), p.owner.empty() ? "-" : p.owner.c_str(), p.world);
            if (p.world && p.has_home) std::fprintf(f, " %.3f %.3f %.3f %.4f", static_cast<double>(p.home.x), static_cast<double>(p.home.y), static_cast<double>(p.home.z), static_cast<double>(p.home_heading));
            std::fputc('\n', f);
        }
        for (const auto& [k, v] : vars) std::fprintf(f, "var %s %s\n", k.c_str(), v.c_str());
        for (const auto& [k, v] : store) std::fprintf(f, "store %s %s\n", escape(k).c_str(), escape(v).c_str());
        std::fprintf(f, "end %zu\n", 1 + players.size() + vars.size() + store.size());
        bool ok = std::fflush(f) == 0 && !std::ferror(f);
        ok = ok && ::fsync(fileno(f)) == 0; // on the disk before it takes the old file's name
        ok = std::fclose(f) == 0 && ok;
        if (!ok) { std::remove(tmp.c_str()); return false; }
        if (std::rename(tmp.c_str(), path.c_str()) != 0) return false;
        sync_dir(path); // the new name on the disk too: without this a power cut can bring the old file back
        return true;
    }
};

} // namespace mp
