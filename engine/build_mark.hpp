// What a binary is, for tools/friend_pack.py to read out of the file itself:
//   <what>-build protocol=019 source=<hash of the sources it was built from>
#pragma once
#include "messages.hpp"

namespace mp {

template <size_t W, size_t S> struct BuildMark {
    char text[W + 26] = {}; // runs on into `source`, which ends the line with its 0
    char source[S] = {};
    constexpr BuildMark(const char (&what)[W], const char (&hash)[S]) {
        size_t n = 0;
        for (size_t i = 0; i + 1 < W; ++i) text[n++] = what[i];
        for (const char* s = "-build protocol="; *s; ++s) text[n++] = *s;
        text[n++] = static_cast<char>('0' + kProtocol / 100);
        text[n++] = static_cast<char>('0' + kProtocol / 10 % 10);
        text[n++] = static_cast<char>('0' + kProtocol % 10);
        for (const char* s = " source="; *s; ++s) text[n++] = *s;
        for (size_t i = 0; i < S; ++i) source[i] = hash[i];
    }
};

} // namespace mp
