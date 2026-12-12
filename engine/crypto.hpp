// Packet encryption. The primitives are Monocypher's (X25519, BLAKE2b, XChaCha20-Poly1305);
// nothing here invents a cipher. A sealed datagram is
//   [prefix, in clear][counter u64][ciphertext][mac 16]
// where the prefix (the 4-byte header, and for Connect the key-exchange fields) and the
// counter are authenticated but not hidden. The counter is the nonce and the replay guard.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace mp {

constexpr size_t kSealOverhead = 8 + 16;

struct Session {
    uint8_t key[32] = {};
    uint64_t send_ctr = 0;
    uint64_t recv_max = 0, recv_mask = 0; // the newest counter seen and the 64 before it
};

bool random_bytes(void* out, size_t n);
// A keyed 64-bit tag (BLAKE2b): without the key it can be neither made nor undone.
uint64_t keyed_hash64(const uint8_t key[32], const void* data, size_t n);
void x25519_public(uint8_t pub[32], const uint8_t secret[32]);
// A player's own key (Ed25519): its public half is who the player is to a server's saved
// world; a signature made with the secret half proves it. `seed` is the 32 secret bytes.
void id_public(uint8_t pub[32], const uint8_t seed[32]);
void id_sign(uint8_t sig[64], const uint8_t seed[32], const uint8_t* msg, size_t n);
bool id_check(const uint8_t sig[64], const uint8_t pub[32], const uint8_t* msg, size_t n);
// The session key both sides reach: X25519, then a hash that binds both public keys and
// the server's password (empty: none). A wrong password gives a different key, so the
// first sealed packet fails its check. False for a degenerate public key.
bool derive_key(uint8_t key[32], const uint8_t my_secret[32], const uint8_t their_pub[32], const uint8_t client_pub[32],
                const uint8_t server_pub[32], std::string_view password);
// `plain` is a whole message of `n` bytes whose first `prefix` bytes stay readable.
// Returns the sealed size, 0 if it does not fit.
size_t seal(Session& s, bool from_server, const uint8_t* plain, size_t n, size_t prefix, uint8_t* out, size_t cap);
// The reverse: returns the size of the plain message written to `out`, 0 if the packet
// is forged, damaged, replayed or too old.
size_t open(Session& s, bool from_server, const uint8_t* pkt, size_t n, size_t prefix, uint8_t* out, size_t cap);
bool same_key(const Session& a, const Session& b);

std::string to_hex(const uint8_t* b, size_t n);
bool from_hex(std::string_view s, uint8_t* out, size_t n);

} // namespace mp
