// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 - Files behind public Mega links; see mega.h.
// Copyright (C) 2026 BlackBearReloaded
#include "mega.h"

#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <algorithm>
#include <cstring>
#include <map>

namespace Eden::Mega {
namespace {

using Json = nlohmann::json;

constexpr std::size_t kMostName = 255;
constexpr std::size_t kMostFiles = 2000;

// Base64 with '-' and '_' and no '=' (the older ',' and "+/" are taken as well). false for others.
bool Decode64(const std::string& text, std::vector<std::uint8_t>* out) {
    std::uint32_t bits = 0;
    int have = 0;
    out->clear();
    for (const char c : text) {
        int value;
        if (c >= 'A' && c <= 'Z') value = c - 'A';
        else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
        else if (c >= '0' && c <= '9') value = c - '0' + 52;
        else if (c == '-' || c == '+') value = 62;
        else if (c == '_' || c == '/' || c == ',') value = 63;
        else return false;
        bits = bits << 6 | static_cast<std::uint32_t>(value);
        have += 6;
        if (have >= 8) {
            have -= 8;
            out->push_back(static_cast<std::uint8_t>(bits >> have));
        }
    }
    return have < 6;
}

template <std::size_t N>
bool DecodeKey(const std::string& text, std::array<std::uint8_t, N>* key) {
    std::vector<std::uint8_t> bytes;
    const bool good = Decode64(text, &bytes) && bytes.size() == N;
    if (good) std::copy(bytes.begin(), bytes.end(), key->begin());
    if (!bytes.empty()) OPENSSL_cleanse(bytes.data(), bytes.size());
    return good;
}

bool IsHandle(const std::string& text) {
    return text.size() == 8 && std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
    });
}

Key AesKey(const FileKey& key) {
    Key out;
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = key[i] ^ key[i + 16];
    return out;
}

// One run of AES-128 without padding: `size` is a multiple of 16.
bool Aes(const EVP_CIPHER* cipher, const Key& key, bool encrypt, const std::uint8_t* in, std::uint8_t* out, std::size_t size) {
    static const std::uint8_t zero[16] = {};
    EVP_CIPHER_CTX* context = EVP_CIPHER_CTX_new();
    int made = 0;
    const bool good = context && EVP_CipherInit_ex(context, cipher, nullptr, key.data(), zero, encrypt ? 1 : 0) == 1 &&
                      EVP_CIPHER_CTX_set_padding(context, 0) == 1 &&
                      EVP_CipherUpdate(context, out, &made, in, static_cast<int>(size)) == 1 &&
                      made == static_cast<int>(size);
    EVP_CIPHER_CTX_free(context);
    return good;
}

// The name in a file's encrypted attributes: "MEGA{"n":"..."}", zeros behind. "" for a wrong key.
std::string NameOf(const std::string& attributes, const Key& key) {
    std::vector<std::uint8_t> bytes;
    if (!Decode64(attributes, &bytes) || bytes.empty() || bytes.size() % 16 != 0 || bytes.size() > 65536) return {};
    std::vector<std::uint8_t> plain(bytes.size());
    if (!Aes(EVP_aes_128_cbc(), key, false, bytes.data(), plain.data(), bytes.size())) return {};
    std::string text(plain.begin(), plain.end());
    if (text.compare(0, 5, "MEGA{") != 0) return {};
    const std::size_t end = text.find('\0');
    const Json json = Json::parse(text.substr(4, end == std::string::npos ? end : end - 4), nullptr, false);
    if (!json.is_object() || !json.contains("n") || !json["n"].is_string()) return {};
    const std::string name = json["n"].get<std::string>();
    return name.size() <= kMostName ? name : std::string{};
}

// The API answers a list with one answer in it, or a number alone when it refuses.
Json First(const std::string& body, int* error) {
    Json json = Json::parse(body, nullptr, false);
    if (json.is_array() && !json.empty()) json = Json(json[0]);
    if (json.is_number_integer()) {
        *error = json.get<int>();
        if (*error >= 0) *error = 1;
        return {};
    }
    *error = json.is_object() ? 0 : 1;
    if (*error == 0 && json.contains("e") && json["e"].is_number_integer() && json["e"].get<int>() < 0)
        *error = json["e"].get<int>();
    return json;
}

std::string Text(const Json& json, const char* key) {
    const auto at = json.find(key);
    return at != json.end() && at->is_string() ? at->get<std::string>() : std::string{};
}

std::uint64_t Number(const Json& json, const char* key) {
    const auto at = json.find(key);
    return at != json.end() && at->is_number_unsigned() ? at->get<std::uint64_t>() : 0;
}

} // namespace

Link::~Link() {
    OPENSSL_cleanse(file_key.data(), file_key.size());
    OPENSSL_cleanse(folder_key.data(), folder_key.size());
}

bool IsMega(const std::string& url) { return Parse(url).kind != Link::Kind::none; }

Link Parse(const std::string& url) {
    Link link;
    std::size_t at = 0;
    if (url.compare(0, 8, "https://") == 0) at = 8;
    else if (url.compare(0, 7, "http://") == 0) at = 7;
    if (url.compare(at, 4, "www.") == 0) at += 4;
    const std::size_t slash = url.find_first_of("/#?", at);
    const std::string host = url.substr(at, slash == std::string::npos ? slash : slash - at);
    if (host != "mega.nz" && host != "mega.co.nz" && host != "mega.io" && host != "mega.app") return link;
    link.kind = Link::Kind::broken;
    if (slash == std::string::npos) return link;
    std::string rest = url.substr(slash);
    std::string id, key, node;
    bool folder = false;
    const std::size_t hash = rest.find('#');
    if (hash == std::string::npos) return link;
    const std::string path = rest.substr(0, hash);
    const std::string secret = rest.substr(hash + 1);
    if (secret.compare(0, 1, "!") == 0 || secret.compare(0, 2, "F!") == 0) {
        folder = secret[0] == 'F';
        const std::size_t first = folder ? 2 : 1;
        const std::size_t second = secret.find('!', first);
        if (second == std::string::npos) return link;
        id = secret.substr(first, second - first);
        const std::size_t end = secret.find_first_of("!?", second + 1);
        key = secret.substr(second + 1, end == std::string::npos ? end : end - second - 1);
        if (end != std::string::npos) node = secret.substr(end + 1);
    } else {
        if (path.compare(0, 6, "/file/") == 0) id = path.substr(6);
        else if (path.compare(0, 8, "/folder/") == 0) {
            folder = true;
            id = path.substr(8);
        } else return link;
        const std::size_t end = secret.find('/');
        key = secret.substr(0, end);
        if (end != std::string::npos) {
            const std::string inside = secret.substr(end);
            if (inside.compare(0, 6, "/file/") == 0) node = inside.substr(6);
            else if (inside.compare(0, 8, "/folder/") == 0) node = inside.substr(8);
            else return link;
        }
        while (!id.empty() && id.back() == '/') id.pop_back();
    }
    if (!IsHandle(id) || (!node.empty() && !(folder && IsHandle(node)))) return link;
    if (folder ? !DecodeKey(key, &link.folder_key) : !DecodeKey(key, &link.file_key)) return link;
    link.id = id;
    link.node = node;
    link.kind = folder ? Link::Kind::folder : Link::Kind::file;
    return link;
}

std::string ApiUrl(const Link& link, std::uint32_t sequence) {
    return "https://g.api.mega.co.nz/cs?id=" + std::to_string(sequence) +
           (link.kind == Link::Kind::folder ? "&n=" + link.id : std::string{});
}

std::string AskFile(const Link& link, const std::string& node) {
    // "ssl":2 asks for an https address, which this app insists on.
    Json question = {{"a", "g"}, {"g", 1}, {"ssl", 2}};
    if (link.kind == Link::Kind::folder) question["n"] = node;
    else question["p"] = link.id;
    return Json::array({question}).dump();
}

std::string AskFolder() { return Json::array({Json{{"a", "f"}, {"c", 1}, {"r", 1}, {"ca", 1}}}).dump(); }

Answer ReadFile(const std::string& body, const FileKey& key) {
    Answer answer;
    const Json json = First(body, &answer.error);
    if (!json.is_object()) return answer;
    answer.wait = static_cast<long>(std::min<std::uint64_t>(Number(json, "tl"), 7 * 86400));
    if (answer.error != 0) return answer;
    answer.url = Text(json, "g");
    if (const auto g = json.find("g"); g != json.end() && g->is_array() && !g->empty() && (*g)[0].is_string())
        answer.url = (*g)[0].get<std::string>();
    answer.size = Number(json, "s");
    answer.name = NameOf(Text(json, "at"), AesKey(key));
    if (answer.name.empty() && !Text(json, "at").empty()) answer.error = -14; // the key opens nothing
    else if (answer.url.empty() || answer.name.empty()) answer.error = 1;
    return answer;
}

int ReadFolder(const std::string& body, const Link& link, std::vector<File>* files) {
    int error = 0;
    files->clear();
    const Json json = First(body, &error);
    if (error != 0) return error;
    const auto nodes = json.find("f");
    if (nodes == json.end() || !nodes->is_array()) return 1;
    std::map<std::string, std::string> parents;
    for (const Json& node : *nodes)
        if (node.is_object()) parents[Text(node, "h")] = Text(node, "p");
    const auto below = [&](std::string handle) {
        if (link.node.empty()) return true;
        for (int depth = 0; depth < 64 && !handle.empty(); ++depth) {
            if (handle == link.node) return true;
            const auto parent = parents.find(handle);
            handle = parent == parents.end() ? std::string{} : parent->second;
        }
        return false;
    };
    bool locked = false;
    for (const Json& node : *nodes) {
        if (!node.is_object() || !node.contains("t") || node["t"] != 0 || files->size() >= kMostFiles) continue;
        File file;
        file.node = Text(node, "h");
        file.size = Number(node, "s");
        if (!IsHandle(file.node) || !below(file.node)) continue;
        // "<whose key>:<the file's key>", several with '/' between: the one this link's key opens.
        const std::string keys = Text(node, "k");
        for (std::size_t from = 0; from < keys.size() && file.name.empty();) {
            const std::size_t end = std::min(keys.find('/', from), keys.size());
            const std::size_t colon = keys.find(':', from);
            FileKey sealed;
            if (colon != std::string::npos && colon < end && DecodeKey(keys.substr(colon + 1, end - colon - 1), &sealed) &&
                Aes(EVP_aes_128_ecb(), link.folder_key, false, sealed.data(), file.key.data(), sealed.size()))
                file.name = NameOf(Text(node, "a"), AesKey(file.key));
            from = end + 1;
        }
        if (file.name.empty()) locked = true;
        else files->push_back(file);
    }
    return files->empty() && locked ? -14 : 0;
}

Trouble Meaning(int error) {
    switch (error) {
    case 0: return Trouble::none;
    case -1: case -3: case -4: case -6: case -18: case -19: return Trouble::again;
    case -17: case -24: return Trouble::limit;
    case -8: case -9: case -11: return Trouble::gone;
    case -16: return Trouble::blocked;
    case -14: return Trouble::key;
    default: return Trouble::not_understood;
    }
}

std::uint64_t NextBorder(std::uint64_t border, std::uint64_t* pieces) {
    constexpr std::uint64_t kStep = 128 * 1024;
    std::uint64_t at = 0;
    for (std::uint64_t i = 1; i <= 8; ++i) {
        if (at == border) {
            *pieces = i;
            return at + i * kStep;
        }
        at += i * kStep;
    }
    if (border < at || (border - at) % (8 * kStep) != 0) return 0;
    *pieces = 9;
    return border + 8 * kStep;
}

struct Decryptor::Ciphers {
    EVP_CIPHER_CTX* stream = EVP_CIPHER_CTX_new();
    EVP_CIPHER_CTX* sum = EVP_CIPHER_CTX_new();
    ~Ciphers() {
        EVP_CIPHER_CTX_free(stream);
        EVP_CIPHER_CTX_free(sum);
    }
};

Decryptor::Decryptor(const FileKey& key) : ciphers_(new Ciphers), key_(key) { (void)GoOn(0, std::string(32, '0')); }

Decryptor::~Decryptor() {
    delete ciphers_;
    OPENSSL_cleanse(key_.data(), key_.size());
}

std::string Decryptor::mark() const {
    static const char* const digits = "0123456789abcdef";
    std::string text;
    for (const std::uint8_t byte : all_) {
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}

bool Decryptor::GoOn(std::uint64_t border, const std::string& mark) {
    piece_end_ = NextBorder(border, &pieces_);
    broken_ = piece_end_ == 0 || mark.size() != 32 || !ciphers_->stream || !ciphers_->sum;
    if (broken_) return false;
    for (std::size_t i = 0; i < all_.size(); ++i) {
        const auto digit = [&](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
        const int high = digit(mark[2 * i]), low = digit(mark[2 * i + 1]);
        if (high < 0 || low < 0) {
            broken_ = true;
            return false;
        }
        all_[i] = static_cast<std::uint8_t>(high << 4 | low);
    }
    at_ = border_ = border;
    rest_size_ = 0;
    // The counter: the file's nonce, then the number of the 16-byte block, the big end first.
    Key key = AesKey(key_);
    std::uint8_t counter[16];
    std::memcpy(counter, key_.data() + 16, 8);
    for (int i = 0; i < 8; ++i) counter[8 + i] = static_cast<std::uint8_t>((border / 16) >> (56 - 8 * i));
    // A piece's checksum is AES-CBC's last block, begun with the nonce twice.
    std::uint8_t twice[16];
    std::memcpy(twice, key_.data() + 16, 8);
    std::memcpy(twice + 8, key_.data() + 16, 8);
    broken_ = EVP_EncryptInit_ex(ciphers_->stream, EVP_aes_128_ctr(), nullptr, key.data(), counter) != 1 ||
              EVP_EncryptInit_ex(ciphers_->sum, EVP_aes_128_cbc(), nullptr, key.data(), twice) != 1 ||
              EVP_CIPHER_CTX_set_padding(ciphers_->sum, 0) != 1;
    std::memcpy(piece_.data(), twice, sizeof(twice));
    OPENSSL_cleanse(key.data(), key.size());
    return !broken_;
}

bool Decryptor::Feed(std::uint8_t* data, std::size_t size) {
    std::uint8_t scratch[4096];
    int made = 0;
    while (size > 0 && !broken_) {
        const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>({size, piece_end_ - at_, 1u << 20}));
        if (EVP_EncryptUpdate(ciphers_->stream, data, &made, data, static_cast<int>(now)) != 1 ||
            made != static_cast<int>(now)) {
            broken_ = true;
            break;
        }
        for (std::size_t from = 0; from < now && !broken_;) {
            const std::uint8_t* blocks = data + from;
            std::size_t take = std::min((now - from) / 16 * 16, sizeof(scratch));
            if (rest_size_ > 0 || take == 0) {
                const std::size_t more = std::min<std::size_t>(16 - rest_size_, now - from);
                std::memcpy(rest_ + rest_size_, data + from, more);
                rest_size_ += more;
                from += more;
                if (rest_size_ < 16) break;
                rest_size_ = 0;
                blocks = rest_;
                take = 16;
            } else {
                from += take;
            }
            broken_ = EVP_EncryptUpdate(ciphers_->sum, scratch, &made, blocks, static_cast<int>(take)) != 1 ||
                      made != static_cast<int>(take);
            if (!broken_) std::memcpy(piece_.data(), scratch + take - 16, 16);
        }
        at_ += now;
        data += now;
        size -= now;
        if (at_ == piece_end_) EndPiece();
    }
    return !broken_;
}

// The piece's checksum joins the one of all before it, and the next piece begins.
void Decryptor::EndPiece() {
    Key key = AesKey(key_);
    int made = 0;
    if (rest_size_ > 0 && !broken_) { // the file's end: zeros behind
        std::uint8_t last[16];
        std::memset(rest_ + rest_size_, 0, 16 - rest_size_);
        broken_ = EVP_EncryptUpdate(ciphers_->sum, last, &made, rest_, 16) != 1 || made != 16;
        std::memcpy(piece_.data(), last, 16);
        rest_size_ = 0;
    }
    Key mixed;
    for (std::size_t i = 0; i < mixed.size(); ++i) mixed[i] = all_[i] ^ piece_[i];
    broken_ = broken_ || !Aes(EVP_aes_128_ecb(), key, true, mixed.data(), all_.data(), mixed.size());
    border_ = at_;
    std::uint8_t twice[16];
    std::memcpy(twice, key_.data() + 16, 8);
    std::memcpy(twice + 8, key_.data() + 16, 8);
    broken_ = broken_ || EVP_EncryptInit_ex(ciphers_->sum, nullptr, nullptr, nullptr, twice) != 1;
    std::memcpy(piece_.data(), twice, 16);
    if (at_ == piece_end_) piece_end_ = NextBorder(border_, &pieces_);
    OPENSSL_cleanse(key.data(), key.size());
}

bool Decryptor::Whole() {
    if (at_ != border_) EndPiece();
    std::uint8_t sum[8];
    for (std::size_t i = 0; i < 4; ++i) {
        sum[i] = all_[i] ^ all_[i + 4];
        sum[i + 4] = all_[i + 8] ^ all_[i + 12];
    }
    return !broken_ && CRYPTO_memcmp(sum, key_.data() + 24, 8) == 0;
}

} // namespace Eden::Mega
