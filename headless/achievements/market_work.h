// SPDX-License-Identifier: GPL-3.0-or-later
// The numbers the marketplace asks for (the marketplace server (not in this repository) has the same for the page): the small piece of work that a request
// which changes something carries, a pack's edit code, and what is sent in its place.
#pragma once
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>

#include "../update_check/self_update_sha256.h"

namespace Eden::Achievements::Market {

using Digest = std::array<unsigned char, 32>;

inline Digest Sha256(std::string_view text) {
    self_update_sha256 hash;
    self_update_sha256_start(&hash);
    self_update_sha256_add(&hash, text.data(), text.size());
    Digest digest;
    self_update_sha256_finish(&hash, digest.data());
    return digest;
}
inline std::string HexOf(const Digest& digest) {
    char text[65];
    self_update_sha256_hex(digest.data(), text);
    return text;
}

enum class Work { publish, change, report };
inline constexpr struct {
    const char* name;
    int bits; // how many zeros SHA-256("tengu-market <name>\n<SHA-256 of the text>\n<number>") begins with
} kWork[] = {{"publish", 19}, {"change", 19}, {"report", 17}};

// The number, as text; "": stopped. Half a second or so on the console.
inline std::string DoWork(Work what, std::string_view text, const std::function<bool()>& go_on) {
    const auto& work = kWork[static_cast<std::size_t>(what)];
    self_update_sha256 begun;
    self_update_sha256_start(&begun);
    const std::string head = std::string("tengu-market ") + work.name + "\n" + HexOf(Sha256(text)) + "\n";
    self_update_sha256_add(&begun, head.data(), head.size());
    for (std::uint32_t number = 0; number < 1'000'000'000; ++number) {
        if (number % 4096 == 0 && !go_on()) return {};
        char digits[12];
        const int length = std::snprintf(digits, sizeof(digits), "%u", number);
        self_update_sha256 hash = begun;
        self_update_sha256_add(&hash, digits, static_cast<std::size_t>(length));
        Digest digest;
        self_update_sha256_finish(&hash, digest.data());
        const std::uint32_t start = std::uint32_t{digest[0]} << 24 | std::uint32_t{digest[1]} << 16 | std::uint32_t{digest[2]} << 8 | digest[3];
        if (std::countl_zero(start) >= work.bits) return digits;
    }
    return {};
}

// ---- a pack's edit code: 100 random bits, made anew for each pack, so that two packs have nothing in common ----

inline constexpr std::string_view kLetters = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"; // no I, L, O and U

// "K7Q2-...", 20 letters; "": the system gave nothing random.
inline std::string NewEditCode() {
    std::array<unsigned char, 20> bytes;
    std::FILE* const file = std::fopen("/dev/urandom", "rb");
    const bool ok = file && std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size();
    if (file) std::fclose(file);
    std::string code;
    for (std::size_t i = 0; ok && i < bytes.size(); ++i) {
        if (i != 0 && i % 4 == 0) code += '-';
        code += kLetters[bytes[i] & 31];
    }
    return code;
}
// As it was meant, however it was typed; "": it is none.
inline std::string EditCode(std::string_view typed) {
    std::string code;
    for (char c : typed) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        if (c == '-' || c == ' ') continue;
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        if (kLetters.find(c) == std::string_view::npos) return {};
        code += c;
    }
    return code.size() == 20 ? code : std::string{};
}

// What is sent in place of the code: PBKDF2-HMAC-SHA-256, one block. Slow to make, so that the server need not be.
inline std::string EditKey(std::string_view typed) {
    const std::string code = EditCode(typed);
    self_update_sha256 inner, outer;
    unsigned char pad[64];
    for (const auto& [hash, with] : {std::pair{&inner, 0x36}, std::pair{&outer, 0x5c}}) {
        std::memset(pad, with, sizeof(pad));
        for (std::size_t i = 0; i < code.size(); ++i) pad[i] ^= static_cast<unsigned char>(code[i]);
        self_update_sha256_start(hash);
        self_update_sha256_add(hash, pad, sizeof(pad));
    }
    const auto hmac = [&](const void* data, std::size_t size) {
        Digest digest;
        self_update_sha256 hash = inner;
        self_update_sha256_add(&hash, data, size);
        self_update_sha256_finish(&hash, digest.data());
        hash = outer;
        self_update_sha256_add(&hash, digest.data(), digest.size());
        self_update_sha256_finish(&hash, digest.data());
        return digest;
    };
    static constexpr std::string_view salt{"tengu-market edit 1\0\0\0\1", 23};
    Digest last = hmac(salt.data(), salt.size()), sum = last;
    for (int i = 1; i < 100000; ++i) {
        last = hmac(last.data(), last.size());
        for (std::size_t j = 0; j < sum.size(); ++j) sum[j] ^= last[j];
    }
    return HexOf(sum);
}

} // namespace Eden::Achievements::Market
