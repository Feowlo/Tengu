// SPDX-License-Identifier: GPL-3.0-or-later
// A downloaded archive read from its start to its end: zip, 7z, rar and rar5 (third_party/
// libarchive; no UnRAR code). What kind it is comes from its content, never its name. The
// archive is untrusted: nothing here writes a file.
#pragma once
#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace Eden::ModArchive {

enum class Problem {
    none,
    damaged,     // not an archive, or cut short, or a wrong checksum
    encrypted,   // it asks for a password
    multi_part,  // one part of an archive in several
    unsupported, // packed in a way the reader does not have
};

struct Entry {
    std::string name; // as the archive has it: not yet safe to use
    std::uint64_t size = 0;
    bool folder = false;
    bool link = false; // a link, or anything else that is not a plain file or a folder
};

// A RAR's own header says it is a volume of a set.
inline bool RarVolume(const std::string& path) {
    unsigned char head[64]{};
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    const std::size_t read = std::fread(head, 1, sizeof(head), file);
    std::fclose(file);
    if (read < 16 || std::memcmp(head, "Rar!\x1a\x07", 6) != 0) return false;
    if (head[6] == 0) // RAR 4: the main header's flags
        return head[9] == 0x73 && (head[10] & 0x01) != 0;
    // RAR 5: CRC32, then size, type, header flags, (extra size,) archive flags, as varints.
    std::size_t at = 12;
    const auto number = [&] {
        std::uint64_t value = 0;
        for (int shift = 0; at < read && shift < 63; shift += 7) {
            const unsigned char byte = head[at++];
            value |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
            if (!(byte & 0x80)) break;
        }
        return value;
    };
    (void)number(); // the header's size
    if (number() != 1) return false; // not the main header (an encrypted one: told when read)
    const std::uint64_t flags = number();
    if (flags & 1) (void)number();
    return (number() & 1) != 0;
}

class Reader {
public:
    explicit Reader(const std::string& path) {
        // Several volumes of one rar, one to a line, in their order; or the one file.
        std::vector<std::string> volumes;
        for (std::size_t from = 0; from <= path.size();) {
            const std::size_t end = std::min(path.find('\n', from), path.size());
            if (end > from) volumes.push_back(path.substr(from, end - from));
            from = end + 1;
        }
        if (volumes.empty() || (volumes.size() == 1 && RarVolume(volumes[0]))) {
            problem_ = volumes.empty() ? Problem::damaged : Problem::multi_part;
            return;
        }
        std::vector<const char*> names;
        for (const std::string& volume : volumes) names.push_back(volume.c_str());
        names.push_back(nullptr);
        archive_ = archive_read_new();
        if (!archive_) {
            problem_ = Problem::damaged;
            return;
        }
        (void)archive_read_support_format_zip_seekable(archive_);
        (void)archive_read_support_format_7zip(archive_);
        (void)archive_read_support_format_rar(archive_);
        (void)archive_read_support_format_rar5(archive_);
        if (archive_read_open_filenames(archive_, names.data(), 1u << 16) != ARCHIVE_OK) Failed();
    }
    ~Reader() {
        if (archive_) archive_read_free(archive_);
    }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    Problem problem() const { return problem_; }

    // false at the end, and when something is wrong (problem()).
    bool Next(Entry* entry) {
        if (problem_ != Problem::none) return false;
        struct archive_entry* found = nullptr;
        const int result = archive_read_next_header(archive_, &found);
        if (result == ARCHIVE_EOF) {
            if (archive_read_has_encrypted_entries(archive_) > 0) problem_ = Problem::encrypted;
            return false;
        }
        if (result < ARCHIVE_WARN) {
            Failed();
            return false;
        }
        if (archive_entry_is_encrypted(found) > 0) {
            problem_ = Problem::encrypted;
            return false;
        }
        const char* name = archive_entry_pathname_utf8(found);
        if (!name) name = archive_entry_pathname(found);
        const auto kind = archive_entry_filetype(found);
        *entry = {};
        entry->name = name ? name : "";
        entry->folder = kind == AE_IFDIR;
        entry->link = (kind != AE_IFREG && kind != AE_IFDIR) || archive_entry_hardlink(found) != nullptr ||
                      archive_entry_symlink(found) != nullptr;
        // A file whose length is not said cannot be bounded before it is written.
        if (!entry->folder && !entry->link) {
            if (!archive_entry_size_is_set(found) || archive_entry_size(found) < 0) {
                problem_ = Problem::unsupported;
                return false;
            }
            entry->size = static_cast<std::uint64_t>(archive_entry_size(found));
        }
        left_ = entry->size;
        return true;
    }

    // The bytes of the entry Next gave, in order. false: the sink refused, or the archive is wrong
    // (problem()). Never more than the entry's size reaches the sink.
    bool Read(const std::function<bool(const void*, std::size_t)>& sink) {
        if (problem_ != Problem::none) return false;
        std::uint64_t at = 0;
        const std::uint64_t size = left_;
        for (;;) {
            const void* data = nullptr;
            std::size_t length = 0;
            la_int64_t offset = 0;
            const int result = archive_read_data_block(archive_, &data, &length, &offset);
            if (result == ARCHIVE_EOF) break;
            // (a wrong checksum is a warning to libarchive)
            if (result != ARCHIVE_OK) {
                Failed();
                return false;
            }
            if (offset < 0 || static_cast<std::uint64_t>(offset) < at || static_cast<std::uint64_t>(offset) > size ||
                length > size - static_cast<std::uint64_t>(offset)) {
                problem_ = Problem::damaged;
                return false;
            }
            for (; at < static_cast<std::uint64_t>(offset);) { // a hole: zeros
                static constexpr char kZeros[4096]{};
                const std::size_t step = static_cast<std::size_t>(
                    std::min<std::uint64_t>(sizeof(kZeros), static_cast<std::uint64_t>(offset) - at));
                if (!sink(kZeros, step)) return false;
                at += step;
            }
            if (length != 0 && !sink(data, length)) return false;
            at += length;
        }
        if (at != size) {
            problem_ = Problem::damaged;
            return false;
        }
        return true;
    }

private:
    void Failed() {
        const char* said = archive_ ? archive_error_string(archive_) : nullptr;
        const std::string_view text = said ? said : "";
        const auto has = [&](const char* word) { return text.find(word) != std::string_view::npos; };
        if (has("ncrypt") || has("assphrase")) problem_ = Problem::encrypted;
        else if (has("ultivolume") || has("ulti-volume") || has("olume")) problem_ = Problem::multi_part;
        else if (has("nsupported") || has("not supported")) problem_ = Problem::unsupported;
        else problem_ = Problem::damaged;
    }

    struct archive* archive_ = nullptr;
    Problem problem_ = Problem::none;
    std::uint64_t left_ = 0;
};

} // namespace Eden::ModArchive
