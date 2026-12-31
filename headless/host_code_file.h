// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// (EglantinePS5) The app's own code, read from its program file: in memory it is execute-only on the console,
// and a fault handler that has to know an instruction (window_redo.h) reads it here. eboot.bin is a signed but
// plain container (SELF) around the program (tools/package-headless-native.sh; `ps5-native-tool self --inspect`:
// "container: signed, plaintext"), so the code lies in it as it was linked. That the file is this program's is
// checked against .eh_frame_hdr, which is readable in memory and holds every function's address.
#include <fcntl.h>
#include <unistd.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace Eden {

struct HostCodeFile {
    int fd = -1;
    std::uint64_t text = 0, size = 0; // the code in memory
    std::uint64_t offset = 0;         // and in the file

    // Up to `bytes` bytes of the code at `address`; how many. From a signal handler too.
    std::size_t Read(std::uint64_t address, void* out, std::size_t bytes) const noexcept {
        if (fd < 0 || address < text || address - text >= size) return 0;
        if (bytes > size - (address - text)) bytes = size - (address - text);
        const auto got = pread(fd, out, bytes, static_cast<off_t>(offset + (address - text)));
        return got > 0 ? static_cast<std::size_t>(got) : 0;
    }

    // Opens the program file at `path` for the code at [text_begin, text_end), checked with the unwind table at
    // [table, table_end), all in memory. Null: done; else why not.
    const char* Open(const char* path, const std::uint8_t* text_begin, const std::uint8_t* text_end,
                     const std::uint8_t* table, const std::uint8_t* table_end) noexcept {
        if (!text_begin || text_end <= text_begin || !table || table_end <= table) return "no bounds of the code";
        const int file = open(path, O_RDONLY | O_CLOEXEC);
        if (file < 0) return "the file does not open";
        const char* const why = Find(file, text_begin, text_end, table, table_end);
        if (why) close(file);
        else fd = file;
        return why;
    }

private:
    static bool At(int file, std::uint64_t at, void* out, std::size_t bytes) noexcept {
        return pread(file, out, bytes, static_cast<off_t>(at)) == static_cast<ssize_t>(bytes);
    }
    const char* Find(int file, const std::uint8_t* text_begin, const std::uint8_t* text_end, const std::uint8_t* table,
                     const std::uint8_t* table_end) noexcept {
        struct Entry { std::uint64_t flags, offset, file_size, memory_size; };
        struct Header { std::uint32_t type, flags; std::uint64_t offset, address, physical, file_size, memory_size, align; };
        constexpr unsigned Most = 32;
        std::uint8_t start[32];
        if (!At(file, 0, start, sizeof(start))) return "the file does not read";
        // The container's segments (none for a plain ELF): each names the program header it holds.
        Entry entries[Most];
        unsigned count = 0;
        std::uint64_t elf = 0;
        if (std::memcmp(start, "\x7f" "ELF", 4) != 0) {
            std::uint16_t held;
            std::memcpy(&held, start + 0x18, 2);
            if (held == 0 || held > Most || !At(file, 0x20, entries, held * sizeof(Entry))) return "not a program file";
            count = held;
            elf = 0x20 + count * sizeof(Entry);
        }
        std::uint8_t ident[0x40];
        if (!At(file, elf, ident, sizeof(ident)) || std::memcmp(ident, "\x7f" "ELF", 4) != 0) return "no program in the file";
        std::uint64_t headers_at;
        std::uint16_t headers;
        std::memcpy(&headers_at, ident + 0x20, 8);
        std::memcpy(&headers, ident + 0x38, 2);
        Header header[Most];
        if (headers == 0 || headers > Most || !At(file, elf + headers_at, header, headers * sizeof(Header))) return "no program headers";
        // Where a program address lies in the file; 0: nowhere.
        const auto place = [&](std::uint64_t address, std::uint64_t bytes) -> std::uint64_t {
            for (unsigned i = 0; i < headers; ++i) {
                const Header& h = header[i];
                if (h.type != 1 || address < h.address || address - h.address > h.file_size || bytes > h.file_size - (address - h.address)) continue;
                if (count == 0) return h.offset + (address - h.address);
                for (unsigned e = 0; e < count; ++e) // (0x800: a segment's content, not its digests)
                    if ((entries[e].flags & 0x800) && (entries[e].flags >> 20 & 0xFFF) == i && entries[e].file_size == h.file_size)
                        return entries[e].offset + (address - h.address);
            }
            return 0;
        };
        // The code opens the executable segment (tools/unwind.ld, ps5-pie.ld).
        std::uint64_t code_address = 0;
        bool found = false;
        for (unsigned i = 0; i < headers && !found; ++i)
            if (header[i].type == 1 && (header[i].flags & 1)) code_address = header[i].address, found = true;
        const std::uint64_t code_bytes = static_cast<std::uint64_t>(text_end - text_begin);
        const std::uint64_t code_at = found ? place(code_address, code_bytes) : 0;
        if (code_at == 0) return "the code is not in the file";
        const std::uint64_t table_bytes = static_cast<std::uint64_t>(table_end - table);
        const std::uint64_t table_at = place(code_address + static_cast<std::uint64_t>(table - text_begin), table_bytes);
        if (table_at == 0) return "the unwind table is not in the file";
        // The table's start (its size in entries), middle and end.
        std::uint8_t part[4096];
        const std::uint64_t bytes = table_bytes < sizeof(part) ? table_bytes : sizeof(part);
        for (const std::uint64_t from : {std::uint64_t{0}, (table_bytes - bytes) / 2, table_bytes - bytes})
            if (!At(file, table_at + from, part, bytes) || std::memcmp(part, table + from, bytes) != 0) return "another build's file";
        text = reinterpret_cast<std::uint64_t>(text_begin);
        size = code_bytes;
        offset = code_at;
        return nullptr;
    }
};

} // namespace Eden
