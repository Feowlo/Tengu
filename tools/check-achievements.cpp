// SPDX-License-Identifier: GPL-3.0-or-later
// The other half of tools/check-achievements.py: runs headless/achievements from a list of commands (stdin, one a
// line, its parts separated by tabs) and prints what came of them.
#include "../headless/achievements/achievements.h"
#include "../headless/achievements/saves.h"

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

using namespace Eden::Achievements;

namespace {
std::vector<std::string> Parts(const std::string& line) {
    std::vector<std::string> parts;
    std::stringstream stream(line);
    for (std::string part; std::getline(stream, part, '\t');) parts.push_back(part);
    parts.resize(12);
    return parts;
}
std::vector<std::uint8_t> Bytes(const std::string& hex) {
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) bytes.push_back(static_cast<std::uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    return bytes;
}
std::span<const std::uint8_t> Span(const std::string& text) { return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}; }
void Nap(double seconds) { std::this_thread::sleep_for(std::chrono::duration<double>(seconds)); }

// The running game's memory: the bytes there are, and the 64 KiB pieces that are asleep.
struct Guest {
    std::mutex mutex;
    std::map<std::uint64_t, std::uint8_t> bytes;
    std::set<std::uint64_t> asleep;
    int looks = 0; // told apart by the pause between them
    std::chrono::steady_clock::time_point last;
    MemoryRead Read(std::uint64_t at, void* to, std::size_t count, bool wake) {
        std::lock_guard lock(mutex);
        const auto now = std::chrono::steady_clock::now();
        if (now - last > std::chrono::microseconds(1500)) ++looks;
        last = now;
        for (std::size_t i = 0; i < count; ++i) {
            const auto byte = bytes.find(at + i);
            if (byte == bytes.end()) return MemoryRead::none;
            if (asleep.contains((at + i) >> 16)) {
                if (!wake) return MemoryRead::asleep;
                asleep.erase((at + i) >> 16);
            }
            static_cast<std::uint8_t*>(to)[i] = byte->second;
        }
        return MemoryRead::ok;
    }
} guest;
std::atomic<bool> cheats{false};
bool share = false, modified = false;
} // namespace

int main() {
    Times() = {0.03, 0.2, 0.03, 0.05, 600};
    Places places;
    std::uint64_t title = 0;
    std::string user;
    for (std::string line; std::getline(std::cin, line);) {
        const auto p = Parts(line);
        if (p[0] == "places") {
            places = {p[1], p[2], p[3], p[4], p[5], p[6], p[7]};
        } else if (p[0] == "cheats") {
            cheats = p[1] == "1";
        } else if (p[0] == "share") { // what is seen being earned is noted for the server; with mods
            share = true, modified = p[1] == "modified";
        } else if (p[0] == "pace") {
            Times() = {std::stod(p[1]), std::stod(p[2]), std::stod(p[3]), std::stod(p[4]), std::stod(p[5])};
        } else if (p[0] == "packwork") {
            Times().pack_work = std::stod(p[1]);
        } else if (p[0] == "mempace") {
            Pace& pace = Times();
            pace.memory = std::stod(p[1]), pace.play = std::stod(p[2]), pace.wake = std::stod(p[3]);
        } else if (p[0] == "poke") { // address, bytes; no bytes: nothing is mapped there
            std::lock_guard lock(guest.mutex);
            const std::uint64_t at = std::strtoull(p[1].c_str(), nullptr, 16);
            const auto bytes = Bytes(p[2]);
            for (std::size_t i = 0; i < bytes.size(); ++i) guest.bytes[at + i] = bytes[i];
            if (bytes.empty()) guest.bytes.erase(at);
        } else if (p[0] == "sleep") {
            std::lock_guard lock(guest.mutex);
            guest.asleep.insert(std::strtoull(p[1].c_str(), nullptr, 16) >> 16);
        } else if (p[0] == "forget") {
            std::lock_guard lock(guest.mutex);
            guest.bytes.clear();
            guest.asleep.clear();
            guest.looks = 0;
        } else if (p[0] == "looks") { // until there were so many more looks at it, or none any more
            const int until = [&] { std::lock_guard lock(guest.mutex); return guest.looks; }() + std::stoi(p[1]);
            const auto enough = [&] {
                std::lock_guard lock(guest.mutex);
                return guest.looks >= until || (guest.looks > 2 && std::chrono::steady_clock::now() - guest.last > std::chrono::milliseconds(150));
            };
            for (int i = 0; i < 5000 && !enough(); ++i) Nap(0.001);
        } else if (p[0] == "stop") {
            StopMemory();
        } else if (p[0] == "begin") { // user, title, save root, seconds, sessions, game folder, build, "memory", a version's save
            Start start;
            start.places = places;
            start.user = user = p[1];
            start.title = title = std::strtoull(p[2].c_str(), nullptr, 16);
            start.save_root = p[3];
            start.save_suffix = p[9];
            start.app_version = "test";
            start.game_version = "1";
            start.cheats_on = [] { return cheats.load(); };
            start.share = share, start.modified = modified;
            start.played_seconds = p[4].empty() ? 0 : std::stoull(p[4]);
            start.played_sessions = p[5].empty() ? 0 : static_cast<std::uint32_t>(std::stoul(p[5]));
            start.build_id = p[7].empty() ? "0011223344556677" : p[7];
            if (p[8] == "memory")
                start.memory = {0x10000000, 0x20000000, 0x30000000,
                                [](std::uint64_t at, void* to, std::size_t bytes, bool wake) { return guest.Read(at, to, bytes, wake); }};
            if (!p[6].empty())
                start.game_file = [folder = p[6]](const std::string& path, GameFile& out) {
                    auto file = std::make_shared<std::ifstream>(folder + "/" + path, std::ios::binary | std::ios::ate);
                    if (!*file) return false;
                    out.size = static_cast<std::uint64_t>(file->tellg());
                    out.read = [file](std::uint64_t at, void* to, std::size_t bytes) {
                        file->clear();
                        file->seekg(static_cast<std::streamoff>(at));
                        return static_cast<bool>(file->read(static_cast<char*>(to), static_cast<std::streamsize>(bytes)));
                    };
                    return true;
                };
            Begin(std::move(start));
        } else if (p[0] == "commit") {
            SaveCommitted(p[1]);
        } else if (p[0] == "report") { // event, MessagePack in hex, title (the game's when empty)
            const auto data = Bytes(p[2]);
            Report(p[3].empty() ? title : std::strtoull(p[3].c_str(), nullptr, 16), Span(p[1]), data);
        } else if (p[0] == "wait") {
            Nap(std::stod(p[1]));
        } else if (p[0] == "copy") { // a new save in the game's way: written whole over the old one
            std::ifstream from(p[1], std::ios::binary);
            std::ofstream(p[2], std::ios::binary | std::ios::trunc) << from.rdbuf();
        } else if (p[0] == "storm") { // seconds, folder, file, a: the save is rewritten and committed from three threads
            std::atomic<bool> stop{false};
            std::vector<std::thread> threads;
            for (int t = 0; t < 3; ++t)
                threads.emplace_back([&, t] {
                    std::ifstream from(p[4], std::ios::binary);
                    std::stringstream whole;
                    whole << from.rdbuf();
                    const std::string text = whole.str();
                    for (int i = 0; !stop.load(); ++i) {
                        if (t == 0) std::ofstream(p[2] + "/" + p[3], std::ios::binary | std::ios::trunc) << text.substr(0, i % 2 ? text.size() : text.size() / 2);
                        SaveCommitted(p[2]);
                        Report(title, Span("storm_event"), Bytes("81a14e01"));
                        Event event;
                        (void)TakeEvent(event);
                        (void)Load(places, user, title);
                        Nap(0.002);
                    }
                });
            Nap(std::stod(p[1]));
            stop = true;
            for (auto& thread : threads) thread.join();
        } else if (p[0] == "events") {
            for (Event event; TakeEvent(event);)
                std::printf("event\t%s\t%s\t%d\t%s\t%s\n", p[1].c_str(), event.kind == Event::Kind::found ? "found" : "unlocked", event.count,
                            event.item.id.c_str(), event.item.name.c_str());
        } else if (p[0] == "list") {
            const auto began = std::chrono::steady_clock::now();
            const List list = Load(places, p[2].empty() ? user : p[2], p[3].empty() ? title : std::strtoull(p[3].c_str(), nullptr, 16), p[4]);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
            std::printf("list\t%s\t%s\t%zu\t%d\t%d\t%d\t%.3f\n", p[1].c_str(), list.name.c_str(), list.items.size(), list.earned, list.points,
                        list.max_points, ms);
            for (const auto& [name, g] : {std::pair{"confirmed", &list.confirmed}, {"unconfirmed", &list.unconfirmed}})
                std::printf("group\t%s\t%s\t%d\t%d\t%d\t%d\t%d\n", p[1].c_str(), name, g->count, g->earned, g->points, g->max_points, list.after_cheats);
            for (const Item& item : list.items)
                std::printf("item\t%s\t%s\t%d\t%d\t%.10g\t%.10g\t%d\t%s\t%s\t%s\t%s\t%d\t%s\t%lld\n", p[1].c_str(), item.id.c_str(), item.earned, item.existing,
                            item.value, item.target, item.has_progress, item.origin.c_str(), item.tier.c_str(), item.why_not.c_str(),
                            item.confirmed ? "confirmed" : "unconfirmed", item.after_cheats, item.rule.c_str(), static_cast<long long>(item.time));
        } else if (p[0] == "away") { // name, save root, a version's save, "stop": the app starts, no game runs
            const std::atomic<bool> stop{p[4] == "stop"};
            const int changed = LookAwayAtAll(places, p[2], "test", [&](std::uint64_t) {
                return p[3].empty() ? std::vector<std::string>{} : std::vector<std::string>{p[3]};
            }, stop, [] {});
            std::printf("away\t%s\t%d\n", p[1].c_str(), changed);
        } else if (p[0] == "saves") {
            for (const SaveState& save : SaveStates(places.state, p[2]))
                std::printf("save\t%s\t%016" PRIX64 "\t%s\n", p[1].c_str(), save.title, save.suffix.c_str());
        } else if (p[0] == "end") {
            End();
        } else {
            std::fprintf(stderr, "unknown command: %s\n", line.c_str());
            return 2;
        }
    }
    End();
    return 0;
}
