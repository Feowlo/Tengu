// SPDX-License-Identifier: GPL-3.0-or-later
// HMAC-SHA256 as hex, with nothing else of the app: for what is signed (art_server.h, app_signature.h) and for the phone's
// text (eglantineps5/phone_cipher.h).
#pragma once
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>

#include "update_check/self_update_sha256.h"

namespace Eden::ArtServer {
inline std::string Hex(const unsigned char* bytes, std::size_t size) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string text;
    for (std::size_t i = 0; i < size; ++i) {
        text += kDigits[bytes[i] >> 4];
        text += kDigits[bytes[i] & 15];
    }
    return text;
}

inline std::string HmacSha256(std::string_view secret, std::string_view message) {
    unsigned char key[64]{}, digest[32];
    self_update_sha256 hash;
    if (secret.size() > sizeof(key)) {
        self_update_sha256_start(&hash);
        self_update_sha256_add(&hash, secret.data(), secret.size());
        self_update_sha256_finish(&hash, key);
    } else {
        std::memcpy(key, secret.data(), secret.size());
    }
    const auto pass = [&](unsigned char pad, const void* data, std::size_t size) {
        unsigned char block[64];
        for (std::size_t i = 0; i < sizeof(block); ++i) block[i] = key[i] ^ pad;
        self_update_sha256_start(&hash);
        self_update_sha256_add(&hash, block, sizeof(block));
        self_update_sha256_add(&hash, data, size);
        self_update_sha256_finish(&hash, digest);
    };
    pass(0x36, message.data(), message.size());
    unsigned char inner[32];
    std::memcpy(inner, digest, sizeof(inner));
    pass(0x5c, inner, sizeof(inner));
    return Hex(digest, sizeof(digest));
}
} // namespace Eden::ArtServer
