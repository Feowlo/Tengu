// Tengu - What the launcher knows about the check of games and mods (file_checker.h, check.cpp).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>
#include <vector>

namespace pe::ui
{

// A mod or a file with something wrong. The texts are whole sentences, translated.
struct FileFault
{
    std::string key;    // names it
    std::string name;   // the mod, or the file
    std::string game;   // the mod's; empty: none known
    std::string what;   // what is wrong
    std::string effect; // what comes of it, and what helps when it cannot be fixed here
    bool fixable = false;
    bool tell = false;  // the player is to be asked about it
};
struct FileCheck
{
    bool offered = false;
    bool automatic = true;
    bool running = false;
    bool checked = false; // all of them, since the app was opened
    int percent = 0;
    std::vector<FileFault> faults;
    unsigned answered = 0; // counts fixes that ended; what the last one came to:
    std::string message;
    bool well = true;
};

// The launcher's side of it (part of Services). All cheap enough for every frame.
class FileCheckServices
{
  public:
    virtual ~FileCheckServices() = default;
    virtual unsigned file_check_revision() // another one: something in file_check() changed
    {
        return 0;
    }
    virtual FileCheck file_check()
    {
        return {};
    }
    virtual void check_files() {} // all of them, now
    virtual bool set_check_files(bool /*automatic*/)
    {
        return false;
    }
    // By key. The old file is not kept. Done a little later: `answered`.
    virtual void fix_files(const std::vector<std::string> & /*keys*/) {}
    // The player has seen them. never: they are not told again.
    virtual void told_files(const std::vector<std::string> & /*keys*/, bool /*never*/) {}
};

} // namespace pe::ui
