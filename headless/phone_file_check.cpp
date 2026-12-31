// Host check of a file sent from the player's phone (eglantineps5/phone_file.cpp), run by tools/check-phone-file.sh.
// First what must be refused, through PhoneFile::Answer; then the real page's script sends a file over the network
// (tools/phone-page.js takes the browser's part).
// SPDX-License-Identifier: GPL-3.0-or-later
#undef NDEBUG
#include "eglantineps5/phone_file.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>

using namespace Eden;

namespace {
constexpr std::uint32_t kPhone = 0x0A000017, kOther = 0x0A000018, kFar = 0x08080808;

std::string Bytes(const std::string& hex) {
    std::string out;
    for (std::size_t i = 0; i < hex.size(); i += 2) out += static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16));
    return out;
}
// What the phone's page sends of a few words (as phone_cipher.h says).
std::string Sealed(const std::string& key, const std::string& text) {
    using ArtServer::HmacSha256;
    const std::string number(32, '7'), own = HmacSha256(key, "text");
    std::string mixed;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const std::string block = Bytes(HmacSha256(own, number + ":" + std::to_string(i / 32)));
        const unsigned char byte = static_cast<unsigned char>(text[i] ^ block[i % 32]);
        mixed += ArtServer::Hex(&byte, 1);
    }
    return number + HmacSha256(HmacSha256(key, "seal"), number + mixed) + mixed;
}
std::string Read(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
} // namespace

int main(int argc, char** argv) {
    assert(argc == 4); // log, a folder, the file the phone sends
    assert(std::freopen(argv[1], "w", stderr) != nullptr);
    const std::string folder = argv[2], sent = Read(argv[3]);

    // ChaCha20 and its seal against numbers made by another program (node's crypto): key 0123.., id 07.., part 3.
    {
        const PhoneCipher::Parts parts("0123456789abcdef0123456789abcdef", std::string(32, '7'));
        std::string part = Bytes(KNOWN_PART);
        std::string changed = part, other = part;
        changed[2] = static_cast<char>(changed[2] ^ 1);
        assert(!parts.Open(3, &changed) && !parts.Open(4, &other));
        assert(parts.Open(3, &part) && part == "a part of a file, longer than one block of sixty-four bytes: yes, it is");
        std::string none = "short";
        assert(!parts.Open(0, &none));
    }

    PhoneFile phone;
    assert(phone.Get().url.empty());
    PhoneFile::Want want;
    want.mod = "A <mod>";
    want.site = "Example";
    want.page = "https://www.example.com/mods/1?tab=files&file_id=2";
    want.file = "mod-1.zip";
    want.size = sent.size();
    want.path = folder + "/refused.archive";
    want.room = [](std::uint64_t) { return true; };
    assert(phone.Open(want, "", 0));
    const std::string url = phone.Get().url, base = url.substr(0, url.find('/', 7)), key = url.substr(url.find('#') + 1),
                      path = url.substr(base.size(), 33);
    const auto ask = [&](const char* method, const std::string& more, const std::string& body = {}, std::uint32_t from = kPhone,
                         const std::string& origin = "same", const std::string& token = {}) {
        PageRequest request;
        request.method = method;
        request.path = (token.empty() ? path : token) + more;
        request.host = base.substr(7);
        request.origin = origin == "same" ? base : origin;
        request.from = from;
        request.body = body;
        request.length = body.size();
        return phone.Answer(request);
    };
    const auto begin = [&](const std::string& id, std::uint64_t size, const std::string& name, const std::string& with) {
        return ask("POST", "/begin", Sealed(with, id + "\n" + std::to_string(size) + "\n" + name)).code;
    };
    // A wrong address, an address on the internet, another site's page.
    assert(ask("GET", "", {}, kPhone, "same", "/" + std::string(32, 'a')).code == 404 && ask("GET", "", {}, kFar).code == 403);
    for (const char* origin : {"", "null", "https://www.example.com"}) assert(ask("POST", "/begin", "x", kPhone, origin).code == 403);
    // The page; the first phone keeps it for itself.
    const PageReply page = ask("GET", "");
    assert(page.code == 200 && page.body.find("A &lt;mod&gt;") != std::string::npos && page.body.find("file_id=2") != std::string::npos);
    assert(page.body.find(key) == std::string::npos); // (the key is only in the code)
    // Asked for archives only: asked for any file, a phone offers its photos and its camera first.
    assert(page.body.find("accept=\".zip,.7z,.rar,") != std::string::npos && page.body.find("image/") == std::string::npos);
    assert(ask("GET", "", {}, kOther).code == 403 && ask("POST", "/begin", "x", kOther).code == 403);
    // Without the key, with another, another file, not an archive, nothing.
    const std::string id(32, 'a');
    assert(ask("POST", "/begin", "x").code == 400 && begin(id, sent.size(), "mod-1.zip", std::string(32, 'b')) == 400);
    assert(begin(id, sent.size() + 1, "mod-1.zip", key) == 422 && begin(id, sent.size(), "mod-1.exe", key) == 422);
    assert(begin("short", sent.size(), "mod-1.zip", key) == 400);
    assert(ask("POST", "/part/0", "x").code == 409); // not begun
    // Begun: parts that are not from the phone, or not the next, change nothing.
    assert(begin(id, sent.size(), "mod-1.zip", key) == 200);
    assert(ask("POST", "/part/0", std::string(100, 'x')).code == 400 && ask("POST", "/part/1", std::string(100, 'x')).code == 409);
    assert(ask("POST", "/part/0", std::string(phone.MostBytes() + 1, 'x')).code == 413 && ask("POST", "/part/-1", "x").code == 404);
    assert(phone.Get().received == 0 && !phone.Get().done);
    phone.Close();
    assert(phone.Get().url.empty() && ask("GET", "").code == 403);

    // The real page over the network, from this machine.
    want.path = folder + "/came.archive";
    assert(phone.Open(want, "", 0));
    assert(phone.Get().url != url);
    const auto start = std::chrono::steady_clock::now();
    const std::string command = std::string("'") + NODE + "' '" + PAGE_SCRIPT + "' '" + phone.Get().url + "' '" + argv[3] + "'";
    assert(std::system(command.c_str()) == 0);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    assert(phone.Get().done && phone.Get().problem.empty() && phone.Get().received == sent.size());
    phone.Close();
    assert(Read(want.path) == sent);
    assert(Read(argv[1]).find(key) == std::string::npos);
    std::printf("phone file: ok, %.1f MB in %.2f s\n", static_cast<double>(sent.size()) / 1e6, seconds);
    return 0;
}
