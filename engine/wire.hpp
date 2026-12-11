// Explicit little-endian serialization with bounds checks. No struct is ever memcpy'd to the wire.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace mp {

class Writer {
public:
    Writer(uint8_t* buf, size_t cap) : b_(buf), cap_(cap) {}
    void u8(uint8_t v) { if (room(1)) b_[n_++] = v; }
    void u16(uint16_t v) { le(v, 2); }
    void u32(uint32_t v) { le(v, 4); }
    void u64(uint64_t v) { le(v, 8); }
    void i16(int16_t v) { le(static_cast<uint16_t>(v), 2); }
    void i24(int32_t v) { le(static_cast<uint32_t>(v) & 0xFFFFFFu, 3); }
    void f32(float v) { uint32_t u; std::memcpy(&u, &v, 4); le(u, 4); }
    void str(std::string_view s) {
        if (s.size() > 255) { ok_ = false; return; }
        u8(static_cast<uint8_t>(s.size()));
        if (!s.empty() && room(s.size())) { std::memcpy(b_ + n_, s.data(), s.size()); n_ += s.size(); }
    }
    void bytes(const uint8_t* p, size_t k) { if (room(k)) { std::memcpy(b_ + n_, p, k); n_ += k; } }
    bool ok() const { return ok_; }
    size_t size() const { return ok_ ? n_ : 0; }
    size_t left() const { return cap_ - n_; }
    // Overwrite one byte already written (used for the record count).
    void patch_u8(size_t at, uint8_t v) { if (at < n_) b_[at] = v; }

private:
    bool room(size_t k) { if (n_ + k > cap_) ok_ = false; return ok_; }
    void le(uint64_t v, size_t k) {
        if (!room(k)) return;
        for (size_t i = 0; i < k; ++i) b_[n_++] = static_cast<uint8_t>(v >> (8 * i));
    }
    uint8_t* b_; size_t cap_; size_t n_ = 0; bool ok_ = true;
};

class Reader {
public:
    Reader(const uint8_t* buf, size_t len) : b_(buf), len_(len) {}
    uint8_t u8() { return static_cast<uint8_t>(le(1)); }
    uint16_t u16() { return static_cast<uint16_t>(le(2)); }
    uint32_t u32() { return static_cast<uint32_t>(le(4)); }
    uint64_t u64() { return le(8); }
    int16_t i16() { return static_cast<int16_t>(u16()); }
    int32_t i24() { uint32_t v = static_cast<uint32_t>(le(3)); if (v & 0x800000u) v |= 0xFF000000u; return static_cast<int32_t>(v); }
    float f32() { uint32_t u = u32(); float v; std::memcpy(&v, &u, 4); return v; }
    std::string str(size_t max) { return std::string(str_view(max)); }
    std::string_view str_view(size_t max) {
        size_t k = u8();
        if (k > max || n_ + k > len_) { ok_ = false; return {}; }
        if (!ok_ || k == 0) return {};
        std::string_view s(reinterpret_cast<const char*>(b_ + n_), k);
        n_ += k;
        return s;
    }
    void bytes(uint8_t* p, size_t k) {
        if (n_ + k > len_) { ok_ = false; std::memset(p, 0, k); return; }
        std::memcpy(p, b_ + n_, k);
        n_ += k;
    }
    bool ok() const { return ok_; }
    size_t left() const { return len_ - n_; }

private:
    uint64_t le(size_t k) {
        if (n_ + k > len_) { ok_ = false; return 0; }
        uint64_t v = 0;
        for (size_t i = 0; i < k; ++i) v |= static_cast<uint64_t>(b_[n_++]) << (8 * i);
        return v;
    }
    const uint8_t* b_; size_t len_; size_t n_ = 0; bool ok_ = true;
};

} // namespace mp
