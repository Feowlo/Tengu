// SPDX-License-Identifier: GPL-3.0-or-later
// Another emulator's keys and firmware, copied once when the setup guide was told to (its folder has the same
// keys/ and firmware/ as this app's game files folder). Only what is missing here: nothing is ever replaced. The
// other folder is only read. The guide writes the folder down; the next start copies, before the keys are read.
// A copy that fails half-way leaves nothing behind.
#pragma once
#include <algorithm>
#include <filesystem>
#include <string>
#include <system_error>

#include "save_copy.h"

namespace Eden::FilesCopy {
namespace fs = std::filesystem;

inline bool HasKeys(const fs::path& folder) {
    std::error_code error;
    const auto size = fs::file_size(folder / "keys/prod.keys", error);
    return !error && size != 0;
}
inline bool HasFirmware(const fs::path& folder) {
    std::error_code error;
    for (fs::directory_iterator at{folder / "firmware", error}, end; !error && at != end; at.increment(error))
        if (at->path().extension() == ".nca") return true;
    return false;
}

struct Offer {
    bool keys = false, firmware = false; // there, and missing here
    bool Any() const { return keys || firmware; }
};
inline Offer Look(const fs::path& from, const fs::path& own) {
    return {HasKeys(from) && !HasKeys(own), HasFirmware(from) && !HasFirmware(own)};
}

struct Result {
    Offer copied;
    std::string error; // why something was not; empty: it worked
};

// The files of `from` whose names end in `extension` go to `to`, those of the same name there stay.
inline std::error_code Take(const fs::path& from, const fs::path& to, const char* extension) {
    const fs::path beside = to.string() + ".copying";
    std::error_code error, ignored;
    fs::remove_all(beside, ignored);
    fs::create_directories(beside, error);
    if (!error) fs::create_directories(to, error);
    if (!error)
        for (fs::directory_iterator at{from, error}, end; !error && at != end;) {
            std::error_code one;
            if (at->path().extension() == extension) fs::copy(at->path(), beside / at->path().filename(), fs::copy_options::recursive, one);
            if (one) {
                error = one;
                break;
            }
            at.increment(error);
        }
    // Whole: now they take their places.
    if (!error)
        for (fs::directory_iterator at{beside, error}, end; !error && at != end;) {
            const fs::path target = to / at->path().filename();
            std::error_code one;
            // (An empty file of that name is none: prod.keys made by hand and never filled.)
            if (fs::is_regular_file(target, one) && fs::file_size(target, one) == 0) fs::remove(target, one);
            one.clear();
            if (!fs::exists(target, one)) fs::rename(at->path(), target, one);
            if (one) {
                error = one;
                break;
            }
            at.increment(error);
        }
    fs::remove_all(beside, ignored);
    return error;
}

inline Result Copy(const fs::path& from, const fs::path& own) {
    Result result;
    const Offer offer = Look(from, own);
    if (!offer.Any()) return {{}, "nothing there that is missing here"};
    // (The firmware first: the keys are what makes the app look for it.)
    if (offer.firmware) {
        if (const std::error_code error = Take(from / "firmware", own / "firmware", ".nca"); error) result.error = "firmware: " + error.message();
        else result.copied.firmware = true;
    }
    if (offer.keys) {
        if (const std::error_code error = Take(from / "keys", own / "keys", ".keys"); error)
            result.error += (result.error.empty() ? "keys: " : "; keys: ") + error.message();
        else result.copied.keys = true;
    }
    return result;
}

// At the start: what the guide asked for, once, whatever comes of it.
inline bool Run(const std::string& request, const fs::path& own, Result* result, std::string* folder) {
    *folder = SaveCopy::Asked(request);
    if (folder->empty()) return false;
    SaveCopy::Forget(request);
    *result = Copy(*folder, own);
    return true;
}
} // namespace Eden::FilesCopy
