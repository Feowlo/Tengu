// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 - Files behind public Mega links: the links, the questions to Mega's API and what it
// answers, and the decryption. No network in here (eglantineps5/browser_download.cpp asks).
// Copyright (C) 2026 BlackBearReloaded
//
// A public link carries the key of its file in the part behind '#', which no server ever gets; Mega
// only has the encrypted file, and the player's own program decrypts it. Written for this project,
// from the protocol as Mega publishes it: the developer documentation (mega.nz/doc) and the
// cryptography in its Security White Paper, with the public source of the MEGA SDK
// (github.com/meganz/sdk, BSD-2-Clause) as the reference for the "ssl" and "/from-to" details. No
// code of it is included.
//
// The key is never logged, never put in an error, and wiped when a link goes away.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Eden::Mega {

using Key = std::array<std::uint8_t, 16>;
using FileKey = std::array<std::uint8_t, 32>; // the AES key xor the rest; then nonce (8), checksum (8)

struct Link {
    enum class Kind : std::uint8_t { none, file, folder, broken };
    Kind kind = Kind::none; // broken: Mega's, but without its key or not whole
    std::string id;         // of the file, or of the shared folder
    FileKey file_key{};
    Key folder_key{};
    std::string node;       // the file or folder inside the shared folder the link points at
    Link() = default;
    Link(const Link&) = default;
    Link& operator=(const Link&) = default;
    ~Link();
};

// mega.nz/file/<id>#<key>, mega.nz/#!<id>!<key>, mega.nz/folder/<id>#<key> with /file/<node> or
// /folder/<node> behind it, mega.nz/#F!<id>!<key> with !<node> or ?<node>. Kind::none: not Mega's.
Link Parse(const std::string& url);
bool IsMega(const std::string& url);

struct File {
    std::string node; // "" for a file link's own file
    std::string name;
    std::uint64_t size = 0;
    FileKey key{};
};

// The API's address for a question, without anything secret: the key is never sent.
std::string ApiUrl(const Link& link, std::uint32_t sequence);
std::string AskFile(const Link& link, const std::string& node); // where the file is, for a while
std::string AskFolder();

struct Answer {
    int error = 0;             // Mega's own number (negative), 0 for none; 1: not understood
    std::string url;           // where the encrypted file is
    std::uint64_t size = 0;
    std::string name;          // decrypted
    long wait = 0;             // seconds until the transfer limit ends, when it says so
};
Answer ReadFile(const std::string& body, const FileKey& key);
// The files of a shared folder, in it and below; only below `link.node`, or that one file.
int ReadFolder(const std::string& body, const Link& link, std::vector<File>* files);

// What a number of the API means, for the screen. "" for 0.
enum class Trouble : std::uint8_t { none, again, limit, gone, blocked, key, not_understood };
Trouble Meaning(int error);

// The file's bytes decrypted in order, with the checksum over them.
class Decryptor {
public:
    explicit Decryptor(const FileKey& key);
    ~Decryptor();
    Decryptor(const Decryptor&) = delete;
    Decryptor& operator=(const Decryptor&) = delete;
    // In place, any amount at a time.
    bool Feed(std::uint8_t* data, std::size_t size);
    // Where a later run may go on: the last border between two of the checksum's pieces, with the
    // checksum up to it.
    std::uint64_t border() const { return border_; }
    std::string mark() const; // 32 hex digits
    bool GoOn(std::uint64_t border, const std::string& mark);
    // After the last byte: whether the checksum is the key's.
    bool Whole();

private:
    void EndPiece();
    struct Ciphers;
    Ciphers* ciphers_;
    FileKey key_;
    std::uint64_t at_ = 0;
    std::uint64_t border_ = 0;
    std::uint64_t piece_end_ = 0;
    std::uint64_t pieces_ = 0;
    Key piece_{};              // the checksum of the piece so far
    Key all_{};                // of all pieces before border_
    std::uint8_t rest_[16]{};  // a block not whole yet
    std::size_t rest_size_ = 0;
    bool broken_ = false;
};

// Where the piece after `border` ends; pieces grow from 128 KB to 1 MB. 0 when `border` is none.
std::uint64_t NextBorder(std::uint64_t border, std::uint64_t* pieces);

} // namespace Eden::Mega
