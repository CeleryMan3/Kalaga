// The saved world: what a server keeps from one run to the next, in one text file.
//   mpworld 2                (1: the same without the last line)
//   player NAME x y z heading health seconds last_seen
//   var KEY VALUE            (a world variable: every client is told)
//   store KEY VALUE          (a script's own data; both escaped)
//   end N                    (N: how many lines came before it; a file without it was cut short)
// Written to a temporary file, put on disk and renamed, so a crash mid-write leaves the old file whole.
#pragma once
#include "types.hpp"

#include <cerrno>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <fcntl.h>
#include <unistd.h>

namespace mp {

struct SavedPlayer {
    Vec3 pos;
    float heading = 0;
    int health = 100;
    double seconds = 0;     // played in all
    uint64_t last_seen = 0; // unix time
    std::string owner;      // the key (hex) of the player this name's record belongs to; empty: whoever uses the name
};

struct World {
    std::map<std::string, SavedPlayer> players; // by name
    std::map<std::string, std::string> vars;
    std::map<std::string, std::string> store;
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

    // None: there is no file yet. Unreadable: there is one and it cannot be opened. NotOurs:
    // it is some other file. Cut: ours, but it ends before its last line (what could be read
    // is loaded and the file as it was is copied to PATH.cut before anything overwrites it).
    enum class Load { Ok, None, Unreadable, NotOurs, Cut };
    Load load(const std::string& path) {
        FILE* f = std::fopen(path.c_str(), "r");
        if (!f) return errno == ENOENT ? Load::None : Load::Unreadable;
        char line[4096];
        bool first = true, ok = true, ended = false;
        int version = 0;
        long lines = 0;
        for (;;) {
            std::string s; // a whole line, however long
            while (std::fgets(line, sizeof line, f)) { s += line; if (s.back() == '\n' || s.size() > (1u << 20)) break; }
            if (s.empty()) break;
            if (s.back() != '\n') break; // a line that was never finished is not read (a cut file: half a name, half a key)
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            if (first) { first = false; if (s.rfind("mpworld ", 0) != 0) { ok = false; break; } version = std::atoi(s.c_str() + 8); ++lines; continue; }
            if (s.rfind("end ", 0) == 0) { ended = std::atol(s.c_str() + 4) == lines; break; }
            ++lines;
            auto sp = s.find(' ');
            if (sp == std::string::npos) continue;
            std::string kind = s.substr(0, sp), rest = s.substr(sp + 1);
            auto sp2 = rest.find(' ');
            std::string key = rest.substr(0, sp2), val = sp2 == std::string::npos ? std::string{} : rest.substr(sp2 + 1);
            if (kind == "player") {
                SavedPlayer p;
                unsigned long long seen = 0;
                char owner[65] = "";
                if (std::sscanf(val.c_str(), "%f %f %f %f %d %lf %llu %64[0-9a-f]", &p.pos.x, &p.pos.y, &p.pos.z, &p.heading, &p.health, &p.seconds, &seen, owner) >= 7 && p.pos.finite() && players.size() < kMaxPlayers && !key.empty() && key.size() <= 20) {
                    p.last_seen = seen;
                    if (std::strlen(owner) == 64) p.owner = owner;
                    players[key] = p;
                }
            } else if (kind == "var") { if (vars.size() < 64) vars[key] = val; }
            else if (kind == "store" && store.size() < kMaxStore) store[unescape(key)] = unescape(val);
        }
        std::fclose(f);
        if (!ok || first) return first && ok ? Load::Cut : Load::NotOurs; // (an empty file: a write that never got going)
        if (version < 2 || ended) return Load::Ok;
        // Keep the damaged file: the next save replaces PATH.
        if (FILE* in = std::fopen(path.c_str(), "rb")) {
            if (FILE* out = std::fopen((path + ".cut").c_str(), "wb")) {
                for (size_t n; (n = std::fread(line, 1, sizeof line, in)) > 0;) std::fwrite(line, 1, n, out);
                std::fclose(out);
            }
            std::fclose(in);
        }
        return Load::Cut;
    }

    bool save(const std::string& path) const {
        std::string tmp = path + ".tmp";
        FILE* f = std::fopen(tmp.c_str(), "w");
        if (!f) return false;
        std::fputs("mpworld 2\n", f);
        for (const auto& [name, p] : players)
            std::fprintf(f, "player %s %.3f %.3f %.3f %.4f %d %.1f %llu%s%s\n", name.c_str(), static_cast<double>(p.pos.x), static_cast<double>(p.pos.y), static_cast<double>(p.pos.z),
                         static_cast<double>(p.heading), p.health, p.seconds, static_cast<unsigned long long>(p.last_seen), p.owner.empty() ? "" : " ", p.owner.c_str());
        for (const auto& [k, v] : vars) std::fprintf(f, "var %s %s\n", k.c_str(), v.c_str());
        for (const auto& [k, v] : store) std::fprintf(f, "store %s %s\n", escape(k).c_str(), escape(v).c_str());
        std::fprintf(f, "end %zu\n", 1 + players.size() + vars.size() + store.size());
        bool ok = std::fflush(f) == 0 && !std::ferror(f);
        ok = ok && ::fsync(fileno(f)) == 0; // on the disk before it takes the old file's name
        ok = std::fclose(f) == 0 && ok;
        if (!ok) { std::remove(tmp.c_str()); return false; }
        if (std::rename(tmp.c_str(), path.c_str()) != 0) return false;
        // The new name on the disk too: without this a power cut can bring the old file back.
        const size_t slash = path.find_last_of('/');
        const std::string dir = slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
        const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0) { ::fsync(fd); ::close(fd); }
        return true;
    }
};

} // namespace mp
