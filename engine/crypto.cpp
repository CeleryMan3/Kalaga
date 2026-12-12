#include "crypto.hpp"

#include "monocypher.h"

#include <cstring>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <sys/random.h>
#endif

namespace mp {

bool random_bytes(void* out, size_t n) {
#ifdef _WIN32
    return BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    auto* p = static_cast<uint8_t*>(out);
    while (n) {
        ssize_t k = getrandom(p, n, 0);
        if (k <= 0) return false;
        p += k; n -= static_cast<size_t>(k);
    }
    return true;
#endif
}

void x25519_public(uint8_t pub[32], const uint8_t secret[32]) { crypto_x25519_public_key(pub, secret); }

bool derive_key(uint8_t key[32], const uint8_t my_secret[32], const uint8_t their_pub[32], const uint8_t client_pub[32],
                const uint8_t server_pub[32], std::string_view password) {
    uint8_t shared[32];
    crypto_x25519(shared, my_secret, their_pub);
    static const uint8_t zero[32] = {};
    if (crypto_verify32(shared, zero) == 0) return false; // a low-order point: the peer chose the "secret"
    static const char label[] = "vicemp session v2";
    crypto_blake2b_ctx ctx;
    crypto_blake2b_init(&ctx, 32);
    crypto_blake2b_update(&ctx, reinterpret_cast<const uint8_t*>(label), sizeof label);
    crypto_blake2b_update(&ctx, shared, 32);
    crypto_blake2b_update(&ctx, client_pub, 32);
    crypto_blake2b_update(&ctx, server_pub, 32);
    crypto_blake2b_update(&ctx, reinterpret_cast<const uint8_t*>(password.data()), password.size());
    crypto_blake2b_final(&ctx, key);
    crypto_wipe(shared, sizeof shared);
    return true;
}

namespace {
void make_nonce(uint8_t nonce[24], uint64_t ctr, bool from_server) {
    std::memset(nonce, 0, 24);
    for (int i = 0; i < 8; ++i) nonce[i] = static_cast<uint8_t>(ctr >> (8 * i));
    nonce[8] = from_server ? 1 : 0; // the two directions never share a nonce
}
} // namespace

size_t seal(Session& s, bool from_server, const uint8_t* plain, size_t n, size_t prefix, uint8_t* out, size_t cap) {
    if (n < prefix || n + kSealOverhead > cap) return 0;
    uint64_t ctr = ++s.send_ctr;
    std::memcpy(out, plain, prefix);
    for (int i = 0; i < 8; ++i) out[prefix + static_cast<size_t>(i)] = static_cast<uint8_t>(ctr >> (8 * i));
    uint8_t nonce[24];
    make_nonce(nonce, ctr, from_server);
    size_t body = n - prefix;
    crypto_aead_lock(out + prefix + 8, out + prefix + 8 + body, s.key, nonce, out, prefix + 8, plain + prefix, body);
    return n + kSealOverhead;
}

size_t open(Session& s, bool from_server, const uint8_t* pkt, size_t n, size_t prefix, uint8_t* out, size_t cap) {
    if (n < prefix + kSealOverhead || n - kSealOverhead > cap) return 0;
    uint64_t ctr = 0;
    for (int i = 0; i < 8; ++i) ctr |= static_cast<uint64_t>(pkt[prefix + static_cast<size_t>(i)]) << (8 * i);
    if (ctr == 0) return 0;
    uint64_t behind = 0;
    if (ctr <= s.recv_max) {
        behind = s.recv_max - ctr;
        if (behind >= 64 || ((s.recv_mask >> behind) & 1)) return 0; // too old, or seen before
    }
    uint8_t nonce[24];
    make_nonce(nonce, ctr, from_server);
    size_t body = n - prefix - kSealOverhead;
    if (crypto_aead_unlock(out + prefix, pkt + prefix + 8 + body, s.key, nonce, pkt, prefix + 8, pkt + prefix + 8, body) != 0) return 0;
    std::memcpy(out, pkt, prefix);
    if (ctr > s.recv_max) {
        uint64_t shift = ctr - s.recv_max;
        s.recv_mask = shift >= 64 ? 0 : s.recv_mask << shift;
        s.recv_mask |= 1;
        s.recv_max = ctr;
    } else {
        s.recv_mask |= 1ull << behind;
    }
    return prefix + body;
}

void id_public(uint8_t pub[32], const uint8_t seed[32]) {
    uint8_t sk[64], s[32];
    std::memcpy(s, seed, 32);
    crypto_eddsa_key_pair(sk, pub, s);
    crypto_wipe(sk, sizeof sk);
}
void id_sign(uint8_t sig[64], const uint8_t seed[32], const uint8_t* msg, size_t n) {
    uint8_t sk[64], pub[32], s[32];
    std::memcpy(s, seed, 32);
    crypto_eddsa_key_pair(sk, pub, s);
    crypto_eddsa_sign(sig, sk, msg, n);
    crypto_wipe(sk, sizeof sk);
}
bool id_check(const uint8_t sig[64], const uint8_t pub[32], const uint8_t* msg, size_t n) { return crypto_eddsa_check(sig, pub, msg, n) == 0; }

bool same_key(const Session& a, const Session& b) { return crypto_verify32(a.key, b.key) == 0; }

std::string to_hex(const uint8_t* b, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[b[i] >> 4]; s += d[b[i] & 15]; }
    return s;
}

bool from_hex(std::string_view s, uint8_t* out, size_t n) {
    if (s.size() != n * 2) return false;
    auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (size_t i = 0; i < n; ++i) {
        int hi = v(s[2 * i]), lo = v(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>(hi * 16 + lo);
    }
    return true;
}

uint64_t keyed_hash64(const uint8_t key[32], const void* data, size_t n) {
    uint8_t h[8];
    crypto_blake2b_keyed(h, sizeof h, key, 32, static_cast<const uint8_t*>(data), n);
    uint64_t out;
    std::memcpy(&out, h, 8);
    return out;
}

} // namespace mp
