// SPDX-License-Identifier: GPL-3.0-or-later
// A file from the player's phone: a mod of a site that wants a sign-in is downloaded there, where the player is signed
// in already, and sent on to the console. Nobody signs in on the PS5.
//
// While it is waited for, the launcher's small server (art_upload.h) has one page: the site's page of the chosen file to
// open, and a field for the downloaded file. Its address cannot be guessed, is made anew each time and is gone with the
// page. The first phone that opens it is the only one that may use it, and only from the home network.
//
// The page is plain http, so the file goes in parts that are encrypted and sealed with a key that only the code on the
// TV holds (phone_cipher.h). What the phone says of the file comes first: when the site told its size, another file is
// refused before anything is sent. The parts are taken in order, straight into the file.
#pragma once
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "art_upload.h"
#include "phone_cipher.h"

namespace Eden {

class PhoneFile final : public PageSite {
public:
    static constexpr std::size_t kPart = 4u << 20;
    struct Want {
        std::string mod, site, page; // the mod's name, the site's name, the address to download it from
        std::string file;            // the file's name there; "": not known
        std::uint64_t size = 0;      // its bytes; 0: not known
        std::uint64_t most = 2ull << 30;
        std::string path;            // where it goes
        std::function<bool(std::uint64_t)> room{};
    };
    struct Status {
        std::string url;     // for the code; "" while nothing is served
        std::string problem; // it ended: why, translated
        std::uint64_t received = 0, total = 0;
        bool done = false;
    };

    PhoneFile() = default;
    ~PhoneFile() override { Close(); }
    // Opens the page and waits until it is there. helper, loader_port: PictureUpload::SetHelper.
    bool Open(Want want, const std::string& helper, int loader_port);
    void Close();
    Status Get() const;

    // The server's (public for the check).
    std::size_t MostBytes() const override { return kPart + PhoneCipher::kPartSeal; }
    bool Secret() const override { return false; }
    PageReply Answer(const PageRequest& request) override;
    void Tick() override {}

private:
    PageReply Begin(const std::string& sent);                  // lock held
    PageReply Take(std::uint32_t number, std::string sent); // lock held
    std::string Page() const;
    std::string Base() const;

    PictureUpload server_;
    mutable std::mutex lock_;
    Want want_;
    std::string token_, key_, id_;
    std::uint32_t phone_ = 0, next_ = 0;
    std::uint64_t received_ = 0, total_ = 0;
    std::unique_ptr<PhoneCipher::Parts> parts_;
    std::FILE* out_ = nullptr;
    bool done_ = false;
    std::string problem_;
};

} // namespace Eden
