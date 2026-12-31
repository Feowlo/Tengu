// Host check of the JSON settings store (settings_store.h) and its migration from the earlier
// text files. Build: c++ -std=c++20 -I<nlohmann include> preferences_check.cpp && ./a.out
#include "game_name.h"
#include "preferences.h"
#include "video_presets.h"
#include "game_rates.h"
#include "game_reports_settings.h"
#include <cassert>
#include <fstream>
#include <filesystem>
#include <initializer_list>
#include <utility>
#include <unistd.h>

static std::string Read(const std::string& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), {}};
}

// A game's name as the Library shows it (game_name.h).
static void CheckGameNames() {
    assert(Eden::UsableName("Sky Shepherds") && Eden::UsableName("\xe3\x82\xb2\xe3\x83\xbc\xe3\x83\xa0"));
    // Not names: nothing, blanks, a question mark, a private-use character, bytes that are not text.
    assert(Eden::Initials("SSoF", "Sky Shepherds of Fallow") && Eden::Initials("S.S.F", "Sky Shepherd's Fallow"));
    assert(!Eden::Initials("Sky", "Sky Shepherds of Fallow") && !Eden::Initials("SS", "Sky Shepherds") && !Eden::Initials("SSF", "Sky Shepherds of Fallow"));
    assert(!Eden::UsableName("") && !Eden::UsableName("  ") && !Eden::UsableName("?") && !Eden::UsableName("\xef\xa3\xbf"));
    assert(!Eden::UsableName("\x83\x51\x81\x5b\x83\x80") && !Eden::UsableName("Ember \xff Knights") &&
           !Eden::UsableName("\xc0\xaf") && !Eden::UsableName("\xed\xa0\x80") && !Eden::UsableName("\xe2\x85"));
    assert(!Eden::UsableName("\xef\xbf\xbd") && !Eden::UsableName("\xe3\x80\x80"));
    // Look-alike characters become the plain letters: a sequel's Roman numeral, full-width Latin.
    assert(Eden::PlainName("EMBER KNIGHTS \xe2\x85\xa1") == "EMBER KNIGHTS II");
    assert(Eden::PlainName("Part \xe2\x85\xab, \xe2\x85\xb3") == "Part XII, iv");
    assert(Eden::PlainName("\xef\xbc\xa1\xef\xbd\x82\xef\xbc\x91\xe3\x80\x80\xef\xbc\x81") == "Ab1 !");
    assert(Eden::PlainName("  Moss & Lantern\xe2\x84\xa2 ") == "Moss & Lantern\xe2\x84\xa2");
    assert(Eden::PlainName("\xe3\x82\xb2\xe3\x83\xbc\xe3\x83\xa0") == "\xe3\x82\xb2\xe3\x83\xbc\xe3\x83\xa0");
    assert(Eden::PlainName("\x83\x51") == "\x83\x51");  // not text: left as it is
    std::puts("Game names: text or not, and look-alike characters as plain letters PASS");
}

// The video presets, their recommendation and the session's measurement (video_presets.h).
static void CheckVideoPresets(const std::string& directory) {
    namespace P = Eden::VideoPresets;
    // The table: Low is a new install's values; every preset is different; Custom is no preset.
    assert(P::Match(P::Of(Eden::Preferences{})) == 0);
    for (int i = 0; i < P::kCount; ++i) assert(P::Match(P::kValues[i]) == i);
    P::Values custom = P::kValues[2];
    custom.anisotropy = 0;
    assert(P::Match(custom) == -1);
    // Each preset draws more than the one before it.
    for (int i = 1; i < P::kCount; ++i)
        assert(Eden::ResolutionScale(P::kValues[i].resolution) > Eden::ResolutionScale(P::kValues[i - 1].resolution));
    assert(std::string(Eden::kResolutionKeys[P::kValues[1].resolution]) == "1.5x" &&
           std::string(Eden::kResolutionKeys[P::kValues[2].resolution]) == "2x");

    // The rule: the share at 1x over the measured scale, times the preset's scale, under 70%.
    P::Measurement m;
    assert(!m.Usable() && P::RecommendFromMeasurement(m) == -1);
    m.resolution = Eden::kNativeResolution;
    m.fps = 60;
    m.seconds = 30;
    m.gpu_share = 0.20;
    assert(P::RecommendFromMeasurement(m) == 3);   // Ultra (3x): 60%
    m.gpu_share = 0.25;
    assert(P::RecommendFromMeasurement(m) == 2);   // Ultra would be 75%; High (2x): 50%
    m.gpu_share = 0.30;
    assert(P::RecommendFromMeasurement(m) == 2);   // High: 60%
    m.gpu_share = 0.40;
    assert(P::RecommendFromMeasurement(m) == 1);   // Balanced: 60%; High would be 80%
    m.gpu_share = 0.50;
    assert(P::RecommendFromMeasurement(m) == 0);   // Balanced would be 75%
    m.gpu_share = 0.95;
    assert(P::RecommendFromMeasurement(m) == 0);   // Low whatever it costs
    // Measured at 2x: 50% there is 25% at 1x, so High stays.
    m.resolution = 5;
    m.gpu_share = 0.50;
    assert(P::RecommendFromMeasurement(m) == 2);
    // Memory: 2x from 1x needs 768 MiB more for its targets and 1 GiB to spare.
    m.resolution = Eden::kNativeResolution;
    m.gpu_share = 0.30;
    m.min_free = 1536ull << 20;
    assert(P::RecommendFromMeasurement(m) == 1);   // 1.5x needs 320 MiB + 1 GiB: fits
    m.min_free = 1200ull << 20;
    assert(P::RecommendFromMeasurement(m) == 0);
    m.min_free = 4096ull << 20;
    assert(P::RecommendFromMeasurement(m) == 2);
    // Too short a measurement says nothing.
    m.seconds = 5;
    assert(P::RecommendFromMeasurement(m) == -1);
    m.seconds = 30;
    // The tested table goes first; a game without it uses its measurement.
    assert(P::Recommend(0x0400486024DEC000ull, m).preset == 0 &&
           P::Recommend(0x0400486024DEC000ull, m).source == P::Source::tested);
    assert(P::Recommend(0x0100000000010000ull, m).preset == 2 &&
           P::Recommend(0x0100000000010000ull, m).source == P::Source::measured);
    assert(P::Recommend(0x0100000000010000ull, P::Measurement{}).source == P::Source::none);

    // The measurements file: kept by title, read back, capped at kMaxGames (the oldest go).
    const std::string file = directory + "/video-measurements.json";
    m.gpu_ms = 5.25;
    assert(P::SaveMeasurement(0x0100000000010000ull, m, 1000, file));
    const P::Measurement back = P::LoadMeasurement(0x0100000000010000ull, file);
    assert(back.Usable() && back.resolution == m.resolution && back.gpu_share == 0.3 && back.min_free == m.min_free &&
           back.seconds == 30 && back.fps == 60);
    assert(!P::LoadMeasurement(0x0100000000030000ull, file).Usable());
    assert(!P::SaveMeasurement(0x0100000000030000ull, P::Measurement{}, 1001, file));
    for (uint64_t i = 0; i < P::kMaxGames + 5; ++i)
        assert(P::SaveMeasurement(0x0100000100000000ull + (i << 16), m, 2000 + static_cast<long long>(i), file));
    assert(!P::LoadMeasurement(0x0100000000010000ull, file).Usable());  // the oldest, gone
    assert(P::LoadMeasurement(0x0100000100000000ull + ((P::kMaxGames + 4) << 16), file).Usable());
    std::ofstream(file) << "{ not json";
    assert(!P::LoadMeasurement(0x0100000000010000ull, file).Usable());
    assert(P::SaveMeasurement(0x0100000000010000ull, m, 3000, file) &&
           P::LoadMeasurement(0x0100000000010000ull, file).Usable());

    // The meter: the free memory all session, the GPU in one window after the first minutes.
    P::SessionMeter meter;
    double t = 0;
    unsigned long long busy = 0, frames = 0;
    for (; t < P::SessionMeter::kSettleSeconds - 5; t += 1.0, frames += 60)
        meter.Tick(t, busy, false, frames, (3ull << 30) - static_cast<unsigned long long>(t) * (1 << 20), 2);
    assert(!meter.WantsGpuTime(t - 1.0) && !meter.Finish().Usable());
    for (; t < P::SessionMeter::kSettleSeconds + P::SessionMeter::kWindowSeconds + 3; t += 1.0, frames += 60) {
        if (meter.WantsGpuTime(t)) busy += 250000000;  // a quarter of each second
        meter.Tick(t, busy, meter.WantsGpuTime(t), frames, 4ull << 30, 2);
    }
    const P::Measurement session = meter.Finish();
    assert(session.Usable() && session.resolution == 2 && session.seconds == 30);
    assert(session.gpu_share > 0.24 && session.gpu_share < 0.26 && session.fps > 59 && session.fps < 61);
    assert(session.gpu_ms > 4.1 && session.gpu_ms < 4.2);
    assert(session.min_free < (3ull << 30) && session.min_free > (3ull << 30) - (90ull << 20));
    assert(!meter.WantsGpuTime(t));  // measured: the timestamps can stop
}

int main() {
    CheckGameNames();
    char directory[] = "/tmp/eden-settings-XXXXXX";
    assert(mkdtemp(directory));
    const std::string file = std::string(directory) + "/eglantineps5.json";

    // Defaults with no file.
    assert(Eden::LoadPreferences(file).volume == 100);
    assert(Eden::LoadPreferences(file).backend == Eden::GraphicsBackend::Vulkan);
    assert(Eden::LoadPreferences(file).hud);

    // Preferences round trip and validation.
    assert(Eden::SavePreferences({false, 40, true, true, Eden::GraphicsBackend::OpenGL}, file));
    auto saved = Eden::LoadPreferences(file);
    assert(!saved.hud && saved.volume == 40 && saved.mute && saved.detailed_logging &&
           saved.backend == Eden::GraphicsBackend::OpenGL);
    assert(!saved.immediate_logs);
    saved.immediate_logs = true;
    assert(Eden::SavePreferences(saved, file) && Eden::LoadPreferences(file).immediate_logs);
    // Logs (Settings > Diagnostics > Logs): off unless turned on.
    assert(!Eden::Preferences{}.logs && !saved.logs);
    saved.logs = true;
    assert(Eden::SavePreferences(saved, file) && Eden::LoadPreferences(file).logs);
    assert(Read(file).find("\"logs\": true") != std::string::npos);
    saved.logs = false;
    assert(Eden::SavePreferences(saved, file) && !Eden::LoadPreferences(file).logs);
    assert(!Eden::SavePreferences({true, 101, false, false}, file));
    assert(Eden::LoadPreferences(file).volume == 40);
    assert(Read(file).find("\"renderer\": \"opengl\"") != std::string::npos);

    // The FPS overlay's look: what it showed before there was a choice, with the free memory, at
    // 1x in the top left corner; saved by key, with values out of range refused.
    assert(saved.hud_fields == int(Eden::kHudFieldDefault) && saved.hud_size == 0 && saved.hud_corner == 0);
    {
        auto look = saved;
        look.hud_fields = int(Eden::kHudFieldFps | Eden::kHudFieldCpu | Eden::kHudFieldGpu);
        look.hud_size = 2;
        look.hud_corner = 3;
        assert(Eden::SavePreferences(look, file));
        const auto back = Eden::LoadPreferences(file);
        assert(back.hud_fields == look.hud_fields && back.hud_size == 2 && back.hud_corner == 3);
        assert(Read(file).find("\"fps_overlay_corner\": \"bottom_right\"") != std::string::npos);
        assert(Read(file).find("\"fps_overlay_size\": \"large\"") != std::string::npos);
        using Change = void (*)(Eden::Preferences&);
        for (const Change bad : {Change{[](Eden::Preferences& p) { p.hud_fields = 0x1000; }},
                                 Change{[](Eden::Preferences& p) { p.hud_fields = -1; }},
                                 Change{[](Eden::Preferences& p) { p.hud_size = 3; }},
                                 Change{[](Eden::Preferences& p) { p.hud_corner = 4; }}}) {
            auto wrong = look;
            bad(wrong);
            assert(!Eden::SavePreferences(wrong, file));
        }
        // A file edited by hand: unknown values read as the defaults. No fields at all is allowed.
        auto document = Eden::Settings::Load(file);
        document["video"]["fps_overlay_fields"] = 4096;
        document["video"]["fps_overlay_size"] = "huge";
        document["video"]["fps_overlay_corner"] = 2;
        assert(Eden::Settings::Write(document, file));
        const auto edited = Eden::LoadPreferences(file);
        assert(edited.hud_fields == int(Eden::kHudFieldDefault) && edited.hud_size == 0 && edited.hud_corner == 0);
        // A file from before the heat fields shows them once; switched off they stay off.
        document["video"]["fps_overlay_fields"] = 0xcf;
        document["video"].erase("fps_overlay_heat");
        assert(Eden::Settings::Write(document, file));
        auto older = Eden::LoadPreferences(file);
        assert(older.hud_fields == (0xcf | (Eden::kHeatByDefault ? int(Eden::kHudFieldHeat) : 0)));
        older.hud_fields = 0xcf;
        assert(Eden::SavePreferences(older, file) && Eden::LoadPreferences(file).hud_fields == 0xcf);
        look.hud_fields = 0;
        assert(Eden::SavePreferences(look, file) && Eden::LoadPreferences(file).hud_fields == 0);
        assert(Eden::SavePreferences(saved, file));
    }

    Eden::Multiplayer::Connection room{"127.0.0.1", 24872, "PlayerOne", "saved-room-password"};
    assert(Eden::SaveRoomConnection(room, file));
    const auto stored_room = Eden::LoadRoomConnection(file);
    assert(stored_room.host == room.host && stored_room.port == room.port && stored_room.nickname == room.nickname);
    assert(stored_room.password == room.password);
    room.password.assign(129, 'x');
    assert(!Eden::SaveRoomConnection(room, file));
    assert(Eden::LoadRoomConnection(file).password == stored_room.password);
    room.password.clear();
    assert(Eden::SaveRoomConnection(room, file));
    assert(Eden::LoadRoomConnection(file).password.empty());
    assert(Eden::LoadPreferences(file).volume == 40);

    // Language: English (US) by default, saved by code, invalid values rejected or ignored.
    assert(saved.language == 0);
    saved.language = 13;
    assert(Eden::SavePreferences(saved, file));
    assert(Eden::LoadPreferences(file).language == 13 && std::string(Eden::kLanguageLabels[13]) == "Japanese");
    assert(Read(file).find("\"language\": \"ja\"") != std::string::npos);
    saved.language = int(std::size(Eden::kLanguageKeys));
    assert(!Eden::SavePreferences(saved, file));
    const std::string unknown_language = std::string(directory) + "/unknown-language.json";
    std::ofstream(unknown_language) << R"({"system": {"language": "xx"}})";
    assert(Eden::LoadPreferences(unknown_language).language == 0);

    // Last and recent games.
    assert(Eden::SaveLastGame("Sample Quest [id].nsp", file));
    assert(Eden::LoadLastGame(file) == "Sample Quest [id].nsp");
    for (const char* invalid : {"../escape.nsp", "game.zip", "a/b.nsp"}) assert(!Eden::SaveLastGame(invalid, file));
    assert(Eden::LoadLastGame(file) == "Sample Quest [id].nsp");
    assert(Eden::SaveRecentGame("Sample Quest.nsp", file));
    assert(Eden::SaveRecentGame("Demo Racer.xci", file));
    assert(Eden::SaveRecentGame("Sample Quest.nsp", file));
    assert((Eden::LoadRecentGames(file) == std::vector<std::string>{"Sample Quest.nsp", "Demo Racer.xci"}));
    for (int i = 0; i < 5; ++i) assert(Eden::SaveRecentGame("Game" + std::to_string(i) + ".nsp", file));
    assert((Eden::LoadRecentGames(file) == std::vector<std::string>{"Game4.nsp", "Game3.nsp", "Game2.nsp", "Game1.nsp"}));

    // Console mode per title.
    constexpr uint64_t racer = 0x0100000000010000, quest = 0x0100000000030000;
    assert(Eden::LoadGameDocked(racer, file) && Eden::LoadGameDocked(quest, file));
    assert(Eden::SaveGameDocked(racer, false, file));
    assert(!Eden::LoadGameDocked(racer, file) && Eden::LoadGameDocked(quest, file));
    assert(!Eden::SaveGameDocked(0, true, file));
    assert(Read(file).find("\"0100000000010000\"") != std::string::npos);

    // Resolution and upscaling filter (Settings > Video).
    auto video = Eden::LoadPreferences(file);
    assert(video.resolution == Eden::kNativeResolution && video.upscaling_filter == 0);
    video.resolution = 1;
    video.upscaling_filter = 1;
    assert(Eden::SavePreferences(video, file));
    video = Eden::LoadPreferences(file);
    assert(video.resolution == 1 && video.upscaling_filter == 1 && video.volume == 40);
    assert(Read(file).find("\"resolution\": \"0.75x\"") != std::string::npos);
    assert(Read(file).find("\"upscaling_filter\": \"fsr\"") != std::string::npos);
    // AMD FSR 3.1 (Settings > Video) is on by default and is saved when turned off.
    assert(video.amd_fsr31);
    video.amd_fsr31 = false;
    assert(Eden::SavePreferences(video, file) && !Eden::LoadPreferences(file).amd_fsr31);
    assert(Read(file).find("\"amd_fsr31\": false") != std::string::npos);
    video.amd_fsr31 = true;
    assert(Eden::SavePreferences(video, file) && Eden::LoadPreferences(file).amd_fsr31);
    // The largest scale is 4x; nothing beyond the list is saved.
    video.resolution = 7;
    assert(Eden::SavePreferences(video, file) && Eden::LoadPreferences(file).resolution == 7);
    assert(Read(file).find("\"resolution\": \"4x\"") != std::string::npos);
    // 1.25x (Eden's Res5_4X) is kept by its key, between 1x and 1.5x; Eden scales it by 5 / 4.
    video.resolution = 3;
    assert(Eden::SavePreferences(video, file) && Eden::LoadPreferences(file).resolution == 3);
    assert(Read(file).find("\"resolution\": \"1.25x\"") != std::string::npos);
    assert(Eden::ResolutionScale(3) == 1.25 && Eden::ResolutionScale(Eden::kNativeResolution) == 1.0 &&
           Eden::ResolutionScale(1) == 0.75 && Eden::ResolutionScale(7) == 4.0);
    // A value saved before 1.25x was there means what it meant: "1.5x" is still 1.5x.
    {
        std::ofstream(file + ".old") << R"({"video": {"resolution": "1.5x"}})";
        assert(Eden::ResolutionScale(Eden::LoadPreferences(file + ".old").resolution) == 1.5);
        std::filesystem::remove(file + ".old");
    }
    video.resolution = int(std::size(Eden::kResolutionKeys));
    assert(!Eden::SavePreferences(video, file));
    video.resolution = 1;
    assert(Eden::SavePreferences(video, file));

    // Refresh rate (Settings > Video): 60 Hz unless 120 Hz is chosen; other values are refused or
    // read as 60 Hz.
    video = Eden::LoadPreferences(file);
    assert(video.refresh == 0 && Eden::kRefreshHz[video.refresh] == 60);
    video.refresh = 1;
    assert(Eden::SavePreferences(video, file));
    assert(Eden::LoadPreferences(file).refresh == 1 && Eden::kRefreshHz[1] == 120);
    assert(Read(file).find("\"refresh_rate\": \"120\"") != std::string::npos);
    video.refresh = 2;
    assert(!Eden::SavePreferences(video, file));
    const std::string unknown_refresh = std::string(directory) + "/unknown-refresh.json";
    std::ofstream(unknown_refresh) << R"({"video": {"refresh_rate": "144"}})";
    assert(Eden::LoadPreferences(unknown_refresh).refresh == 0);

    // Output resolution (Settings > Video): 1080p unless another size is chosen; other values are
    // refused or read as 1080p.
    video = Eden::LoadPreferences(file);
    assert(video.output == 0 && Eden::kOutputWidth[video.output] == 1920 && Eden::kOutputHeight[video.output] == 1080);
    video.output = 2;
    assert(Eden::SavePreferences(video, file));
    video = Eden::LoadPreferences(file);
    assert(video.output == 2 && Eden::kOutputWidth[2] == 3840 && Eden::kOutputHeight[2] == 2160 && video.refresh == 1);
    assert(Read(file).find("\"output_resolution\": \"2160p\"") != std::string::npos);
    video.output = 3;
    assert(!Eden::SavePreferences(video, file));
    const std::string unknown_output = std::string(directory) + "/unknown-output.json";
    std::ofstream(unknown_output) << R"({"video": {"output_resolution": "720p"}})";
    assert(Eden::LoadPreferences(unknown_output).output == 0);

    // Frame generation (Settings > Video): off by default, with MihawkGen (it needs nothing from the
    // user), and a switch, so the file holds a boolean. Vulkan only, but the setting itself is
    // stored like any other.
    video = Eden::LoadPreferences(file);
    assert(!video.frame_gen && video.frame_gen_type == Eden::kFrameGenTypeMihawk &&
           Eden::kFrameGenTypeKeys[video.frame_gen_type] == std::string("mihawk"));
    assert(!Eden::LoadPreferences(std::string(directory) + "/no-such-settings.json").frame_gen);
    assert(Read(file).find("\"frame_gen_default\": \"mihawk\"") != std::string::npos);
    video.frame_gen = false;
    assert(Eden::SavePreferences(video, file) && !Eden::LoadPreferences(file).frame_gen);
    assert(Read(file).find("\"frame_gen\": false") != std::string::npos);
    video.frame_gen = true;
    assert(Eden::SavePreferences(video, file) && Eden::LoadPreferences(file).frame_gen);
    // A file from before MihawkGen was the default (no frame_gen_default mark) gets it once, off as it was;
    // a Lossless Scaling choice in such a file is kept.
    const std::string before_mihawk = std::string(directory) + "/before-mihawk.json";
    std::ofstream(before_mihawk) << R"({"video": {"frame_gen": false, "frame_gen_type": "fsr3"}})";
    assert(!Eden::LoadPreferences(before_mihawk).frame_gen &&
           Eden::LoadPreferences(before_mihawk).frame_gen_type == Eden::kFrameGenTypeMihawk);
    std::ofstream(before_mihawk) << R"({"video": {"frame_gen": false, "frame_gen_type": "lsfg"}})";
    assert(!Eden::LoadPreferences(before_mihawk).frame_gen &&
           Eden::LoadPreferences(before_mihawk).frame_gen_type == 1);
    std::ofstream(before_mihawk) << R"({"video": {"frame_gen": false, "frame_gen_type": "fsr3", "frame_gen_default": "mihawk"}})";
    assert(!Eden::LoadPreferences(before_mihawk).frame_gen &&
           Eden::LoadPreferences(before_mihawk).frame_gen_type == 0);
    // The frame generation type: AMD FSR 3, Lossless Scaling and MihawkGen keep their indexes.
    video.frame_gen_type = 0;
    assert(Eden::SavePreferences(video, file) && Eden::LoadPreferences(file).frame_gen_type == 0);
    assert(Read(file).find("\"frame_gen_type\": \"fsr3\"") != std::string::npos);
    video.frame_gen_type = 1;
    assert(Eden::SavePreferences(video, file) && Eden::LoadPreferences(file).frame_gen_type == 1);
    assert(Read(file).find("\"frame_gen_type\": \"lsfg\"") != std::string::npos);
    video.frame_gen_type = 3;
    assert(!Eden::SavePreferences(video, file));
    video.frame_gen_type = 0;
    assert(Eden::SavePreferences(video, file));
    assert(std::string(Eden::kUpscalingFilterKeys[1]) == "fsr" && std::string(Eden::kUpscalingFilterKeys[4]) == "fsr3");
    video.upscaling_filter = 4;
    assert(Eden::SavePreferences(video, file) && Eden::LoadPreferences(file).upscaling_filter == 4);
    assert(Read(file).find("\"upscaling_filter\": \"fsr3\"") != std::string::npos);
    video.upscaling_filter = 1;
    assert(Eden::SavePreferences(video, file));
    // The target rate is stored as its key, and "60" is the default (settings_store.h).
    assert(video.frame_gen_target == 0);
    assert(Read(file).find("\"frame_gen_target\": \"60\"") != std::string::npos);
    video.frame_gen_target = 2;      // "120"
    assert(Eden::SavePreferences(video, file));
    assert(Eden::LoadPreferences(file).frame_gen_target == 2);
    assert(Read(file).find("\"frame_gen_target\": \"120\"") != std::string::npos);
    assert(Eden::kFrameGenTargetHz[Eden::LoadPreferences(file).frame_gen_target] == 120);
    video.frame_gen_target = 0;
    assert(Eden::SavePreferences(video, file));

    // Vibration (Settings > Controls): on unless turned off.
    auto controls = Eden::LoadPreferences(file);
    assert(controls.vibration);
    controls.vibration = false;
    assert(Eden::SavePreferences(controls, file));
    assert(!Eden::LoadPreferences(file).vibration);
    assert(Read(file).find("\"vibration\": false") != std::string::npos);
    // Its strength: 100% unless lowered, in steps of 25%. A value between the steps reads as the
    // step below it, one out of range as the nearest end, one that is no number as the default
    // (100%); saving refuses anything but a step.
    assert(controls.vibration_strength == 100);
    controls.vibration_strength = 75;
    assert(Eden::SavePreferences(controls, file));
    assert(Eden::LoadPreferences(file).vibration_strength == 75);
    assert(Read(file).find("\"vibration_strength\": 75") != std::string::npos);
    for (const int refused : {0, 10, 60, 125}) {
        auto wrong = controls;
        wrong.vibration_strength = refused;
        assert(!Eden::SavePreferences(wrong, file));
    }
    assert(Eden::LoadPreferences(file).vibration_strength == 75);
    for (const auto& [stored, read] : std::initializer_list<std::pair<const char*, int>>{
             {"60", 50}, {"10", 25}, {"400", 100}, {"-5", 25}, {"\"loud\"", 100}}) {
        auto document = Eden::Settings::LoadWhole(file);
        document["controls"]["vibration_strength"] = Eden::Settings::Json::parse(stored);
        { std::ofstream(file) << document.dump(); }
        assert(Eden::LoadPreferences(file).vibration_strength == read);
    }
    controls.vibration_strength = 100;
    assert(Eden::SavePreferences(controls, file));
    // The rumble as the game sends it, unless the stronger feel is chosen; an unknown one reads as
    // the default and is not saved.
    assert(controls.rumble_feel == 0);
    controls.rumble_feel = 1;
    assert(Eden::SavePreferences(controls, file));
    assert(Eden::LoadPreferences(file).rumble_feel == 1);
    assert(Read(file).find("\"rumble_feel\": \"stronger\"") != std::string::npos);
    controls.rumble_feel = 2;
    assert(!Eden::SavePreferences(controls, file));
    {
        auto document = Eden::Settings::LoadWhole(file);
        document["controls"]["rumble_feel"] = "loud";
        std::ofstream(file) << document.dump();
    }
    assert(Eden::LoadPreferences(file).rumble_feel == 0);
    controls.rumble_feel = 0;
    assert(Eden::SavePreferences(controls, file));
    // The achievements page: a game's saves apart, until the player groups them, and then until they are ungrouped.
    assert(!controls.achievement_groups);
    for (const bool grouped : {true, false}) {
        controls.achievement_groups = grouped;
        assert(Eden::SavePreferences(controls, file) && Eden::LoadPreferences(file).achievement_groups == grouped);
    }
    // The menu's own rumble: normal unless chosen otherwise, whatever the games' vibration is.
    assert(controls.menu_rumble == 2 && !controls.vibration);
    for (const auto& [chosen, stored] : std::initializer_list<std::pair<int, const char*>>{
             {0, "off"}, {1, "light"}, {3, "strong"}, {2, "normal"}}) {
        controls.menu_rumble = chosen;
        assert(Eden::SavePreferences(controls, file));
        const auto saved = Eden::LoadPreferences(file);
        assert(saved.menu_rumble == chosen && !saved.vibration && saved.vibration_strength == 100);
        assert(Read(file).find(std::string("\"menu_rumble\": \"") + stored + '"') != std::string::npos);
    }
    for (const int refused : {-1, 4}) {
        auto wrong = controls;
        wrong.menu_rumble = refused;
        assert(!Eden::SavePreferences(wrong, file));
    }
    {
        auto document = Eden::Settings::LoadWhole(file);
        document["controls"]["menu_rumble"] = "loud";
        std::ofstream(file) << document.dump();
    }
    assert(Eden::LoadPreferences(file).menu_rumble == 2);
    assert(Eden::SavePreferences(controls, file));

    // The launcher's look (Settings > Accessibility): all off unless turned on.
    auto look = Eden::LoadPreferences(file);
    assert(!look.large_text && !look.high_contrast && !look.reduce_motion);
    look.large_text = look.reduce_motion = true;
    assert(Eden::SavePreferences(look, file));
    look = Eden::LoadPreferences(file);
    assert(look.large_text && !look.high_contrast && look.reduce_motion && !look.vibration);
    assert(Read(file).find("\"reduce_motion\": true") != std::string::npos);

    // The launcher's theme (Settings > Appearance): Slate with its own accent unless
    // another is chosen; an id that is not one is not written, and not read.
    auto theme = Eden::LoadPreferences(file);
    assert(theme.theme == "slate" && theme.accent.empty());
    // A theme that is gone is kept as it was read, with the accent chosen and everything else.
    theme.theme = "canopy";
    theme.accent = "gold";
    assert(Eden::SavePreferences(theme, file));
    theme = Eden::LoadPreferences(file);
    assert(theme.theme == "canopy" && theme.accent == "gold" && theme.large_text);
    theme.theme = "slate";
    theme.accent = "ice";
    assert(Eden::SavePreferences(theme, file));
    theme = Eden::LoadPreferences(file);
    assert(theme.theme == "slate" && theme.accent == "ice" && theme.large_text);
    assert(Read(file).find("\"theme\": \"slate\"") != std::string::npos);
    auto odd_theme = theme;
    odd_theme.theme = "../Slate";
    assert(!Eden::SavePreferences(odd_theme, file));
    odd_theme.theme.clear();
    assert(!Eden::SavePreferences(odd_theme, file));
    assert(Eden::LoadPreferences(file).theme == "slate");
    theme.theme = Eden::kDefaultLauncherTheme;
    theme.accent.clear();
    assert(Eden::SavePreferences(theme, file));

    // The launcher's focus motion (Settings > Accessibility > Focus motion): "" (the default
    // style) until one is chosen; an id that is not one is not written.
    auto moving = Eden::LoadPreferences(file);
    assert(moving.focus_motion.empty());
    moving.focus_motion = "lift";
    assert(Eden::SavePreferences(moving, file));
    assert(Eden::LoadPreferences(file).focus_motion == "lift");
    assert(Read(file).find("\"focus_motion\": \"lift\"") != std::string::npos);
    moving.focus_motion = "Lift!";
    assert(!Eden::SavePreferences(moving, file));
    moving.focus_motion.clear();
    assert(Eden::SavePreferences(moving, file));

    // The launcher's sound set (Settings > Audio > Interface sounds): "" (Soft) until one is
    // chosen; an id that is not one is not written.
    auto sounding = Eden::LoadPreferences(file);
    assert(sounding.interface_sounds.empty());
    sounding.interface_sounds = "soft";
    assert(Eden::SavePreferences(sounding, file));
    assert(Eden::LoadPreferences(file).interface_sounds == "soft");
    assert(Read(file).find("\"interface_sounds\": \"soft\"") != std::string::npos);
    // Home's pictures, squares or the wide one: not chosen until the player does, then kept by key; what is no key is not chosen.
    assert(sounding.home_pictures == -1);
    assert(Read(file).find("\"home_pictures\": \"\"") != std::string::npos);
    for (const auto& [value, key] : std::initializer_list<std::pair<int, const char*>>{{0, "square"}, {1, "wide"}, {-1, ""}}) {
        sounding.home_pictures = value;
        assert(Eden::SavePreferences(sounding, file));
        assert(Eden::LoadPreferences(file).home_pictures == value);
        assert(Read(file).find("\"home_pictures\": \"" + std::string{key} + "\"") != std::string::npos);
    }
    {
        auto document = Eden::Settings::LoadWhole(file);
        document["launcher"]["home_pictures"] = "round";
        document["launcher"]["games_row_top"] = false; // (an earlier version's: read without error)
        { std::ofstream(file) << document.dump(); }
        assert(Eden::LoadPreferences(file).home_pictures == -1);
    }
    // The side of the game's name on Home: the character's colour until the player takes the letters'; what is no key is the default.
    assert(sounding.home_name_side == 0);
    for (const auto& [value, key] : std::initializer_list<std::pair<int, const char*>>{{1, "letters"}, {0, "character"}}) {
        sounding.home_name_side = value;
        assert(Eden::SavePreferences(sounding, file));
        assert(Eden::LoadPreferences(file).home_name_side == value);
        assert(Read(file).find("\"home_name_side\": \"" + std::string{key} + "\"") != std::string::npos);
    }
    {
        auto document = Eden::Settings::LoadWhole(file);
        document["launcher"]["home_name_side"] = "ink";
        { std::ofstream(file) << document.dump(); }
        assert(Eden::LoadPreferences(file).home_name_side == 0);
    }
    // Nobody stands on Home until a character is named; a path is not a name.
    assert(sounding.home_figure.empty());
    sounding.home_figure = "street";
    assert(Eden::SavePreferences(sounding, file));
    assert(Eden::LoadPreferences(file).home_figure == "street");
    sounding.home_figure = "../street";
    assert(!Eden::SavePreferences(sounding, file));
    sounding.home_figure.clear();
    // The last square of Home's row: there until taken away.
    assert(sounding.home_last_game && sounding.art_questions);
    sounding.art_questions = false;
    sounding.home_last_game = false;
    assert(Eden::SavePreferences(sounding, file));
    assert(!Eden::LoadPreferences(file).art_questions && !Eden::LoadPreferences(file).home_last_game && Eden::LoadPreferences(file).home_look_figure);
    sounding.home_last_game = sounding.art_questions = true;
    // The focus glint: the ring and the light until changed, kept by key; an earlier build's switch
    // reads as the ring and the light (on) or off.
    assert(sounding.focus_glint == 0);
    sounding.focus_glint = 1;
    assert(Eden::SavePreferences(sounding, file));
    assert(Eden::LoadPreferences(file).focus_glint == 1);
    assert(Read(file).find("\"focus_glint\": \"ring\"") != std::string::npos);
    sounding.focus_glint = 0;
    for (const auto& [stored, read] : std::initializer_list<std::pair<const char*, int>>{
             {"false", 2}, {"true", 0}, {"\"off\"", 2}, {"\"Ring!\"", 0}}) {
        auto document = Eden::Settings::LoadWhole(file);
        document["launcher"]["focus_glint"] = Eden::Settings::Json::parse(stored);
        { std::ofstream(file) << document.dump(); }
        assert(Eden::LoadPreferences(file).focus_glint == read);
    }
    // The launcher's look: Classic until another is chosen, each kept by its id; one of another
    // build is kept (the launcher shows Classic for it), what is no id is not.
    assert(sounding.surfaces.empty());
    for (const char* look : {"ink", "one-stroke", "lively"}) {
        sounding.surfaces = look;
        assert(Eden::SavePreferences(sounding, file));
        assert(Eden::LoadPreferences(file).surfaces == look);
    }
    sounding.surfaces = "One stroke";
    assert(!Eden::SavePreferences(sounding, file));
    sounding.surfaces.clear();
    assert(Eden::SavePreferences(sounding, file));
    assert(Eden::LoadPreferences(file).surfaces.empty());
    // Darker colors: off until it is switched on, and kept.
    assert(!sounding.darker_colors);
    sounding.darker_colors = true;
    assert(Eden::SavePreferences(sounding, file));
    assert(Eden::LoadPreferences(file).darker_colors);
    sounding.darker_colors = false;
    assert(Eden::SavePreferences(sounding, file));
    assert(!Eden::LoadPreferences(file).darker_colors);
    sounding.interface_sounds = "Soft!";
    assert(!Eden::SavePreferences(sounding, file));
    sounding.interface_sounds.clear();
    assert(Eden::SavePreferences(sounding, file));

    // The launcher's music (Settings > Audio): both the defaults (""), at 60, until changed; an id
    // that is not one, or a volume out of range, is not written.
    auto music = Eden::LoadPreferences(file);
    assert(music.menu_music.empty() && music.home_music.empty() && music.music_volume == 60);
    music.menu_music = "cylinders+hi-tech-settings";
    music.home_music = "ps5-setup";
    music.music_volume = 30;
    assert(Eden::SavePreferences(music, file));
    const auto heard = Eden::LoadPreferences(file);
    assert(heard.menu_music == "cylinders+hi-tech-settings" && heard.home_music == "ps5-setup" && heard.music_volume == 30);
    assert(Read(file).find("\"home_music\": \"ps5-setup\"") != std::string::npos);
    music.home_music = "rainbows";
    assert(!Eden::SavePreferences(music, file));
    music.home_music = "file";
    music.menu_music = "rainbows";
    assert(!Eden::SavePreferences(music, file));
    // Home and menu music: all three pieces are ""; one or two of them by id, in the list's
    // order; the other choices as before; silence "none". Anything else reads as the default and is
    // not written.
    static_assert(Eden::kMusicPieces == 3);
    assert(Eden::MusicId(Eden::kHomeMusicKeys, 7, 0).empty() && Eden::MusicId(Eden::kMenuMusicKeys, 7, 0).empty());
    assert(Eden::MusicId(Eden::kHomeMusicKeys, 5, 0) == "happy-dance+hi-tech-smile");
    assert(Eden::MusicId(Eden::kMenuMusicKeys, 5, 0) == "cylinders+hi-tech-settings");
    assert(Eden::MusicId(Eden::kHomeMusicKeys, 0, 0) == "none" && Eden::MusicId(Eden::kMenuMusicKeys, 0, 0) == "none");
    assert(Eden::MusicId(Eden::kHomeMusicKeys, 0, 5) == "file" && Eden::MusicId(Eden::kMenuMusicKeys, 0, 3) == "ps5");
    const auto check = [&](const char* at, const auto& keys, std::initializer_list<const char*> kept,
                           std::initializer_list<const char*> refused, auto member) {
        const auto read = [&](const Eden::Settings::Json& stored) {
            auto document = Eden::Settings::LoadWhole(file);
            document["audio"][at] = stored;
            { std::ofstream(file) << document.dump(); }
            return Eden::LoadPreferences(file).*member;
        };
        for (const char* id : kept) {
            int pieces = -1, choice = -1;
            assert(Eden::ParseMusic(keys, id, pieces, choice) && Eden::MusicId(keys, pieces, choice) == id);
            assert(read(id) == id);
        }
        for (const char* stored : refused)
            assert(read(Eden::Settings::Json::parse(stored)).empty());
    };
    check("home_music", Eden::kHomeMusicKeys,
          {"", "happy-dance", "rhythm-garden", "hi-tech-smile", "happy-dance+rhythm-garden",
           "happy-dance+hi-tech-smile", "rhythm-garden+hi-tech-smile", "ps5", "ps5-setup", "file", "none"},
          {"\"rhythm-garden+happy-dance\"", "\"happy-dance+happy-dance\"",
           "\"happy-dance+rhythm-garden+hi-tech-smile\"", "\"happy-dance+\"", "\"happy-dance+ps5\"", "\"none+ps5\"",
           "\"cylinders\"", "\"rainbows\"", "7", "true", "false", "[\"none\"]"},
          &Eden::Preferences::home_music);
    check("menu_music", Eden::kMenuMusicKeys,
          {"", "cylinders", "up-in-the-sky", "hi-tech-settings", "cylinders+up-in-the-sky",
           "cylinders+hi-tech-settings", "up-in-the-sky+hi-tech-settings", "ps5", "none"},
          {"\"up-in-the-sky+cylinders\"", "\"cylinders+cylinders\"",
           "\"cylinders+up-in-the-sky+hi-tech-settings\"", "\"cylinders+none\"", "\"happy-dance\"",
           "\"ps5-setup\"", "3", "null", "[false]"},
          &Eden::Preferences::menu_music);
    // Menu music was a switch: off reads as "none", on as the default.
    for (const auto& [stored, read] : {std::pair<bool, const char*>{false, "none"}, {true, ""}}) {
        auto document = Eden::Settings::LoadWhole(file);
        document["audio"]["menu_music"] = stored;
        { std::ofstream(file) << document.dump(); }
        assert(Eden::LoadPreferences(file).menu_music == read);
    }
    music.home_music = "rhythm-garden+happy-dance";
    assert(!Eden::SavePreferences(music, file));
    music.home_music = "file";
    music.menu_music = "none";
    music.music_volume = 101;
    assert(!Eden::SavePreferences(music, file));
    // Sound output: automatic until chosen, kept by its key.
    music.music_volume = 30;
    assert(heard.sound_output == 0);
    music.sound_output = 2;
    assert(Eden::SavePreferences(music, file));
    assert(Eden::LoadPreferences(file).sound_output == 2);
    assert(Read(file).find("\"sound_output\": \"surround\"") != std::string::npos);
    music.sound_output = 3;
    assert(!Eden::SavePreferences(music, file));
    music = Eden::Preferences{};
    sounding.menu_music = music.menu_music;
    sounding.home_music = music.home_music;
    sounding.music_volume = music.music_volume;
    sounding.sound_output = music.sound_output;
    assert(Eden::SavePreferences(sounding, file));

    // The setup guide's steps shown (pe/ui/setup.cpp): kept by id, in order, without repeats; an
    // id that is not one is not written. A file the launcher has saved is no new install.
    auto guided = Eden::LoadPreferences(file);
    assert(!guided.new_install);
    assert(guided.introduced.empty());
    guided.introduced = {"background-art", "video-preset"};
    assert(Eden::SavePreferences(guided, file));
    assert((Eden::LoadPreferences(file).introduced == std::vector<std::string>{"background-art", "video-preset"}));
    assert(Eden::LoadPreferences(file).shown_choices.empty());
    guided.shown_choices = {{"video-preset", {"low", "balanced"}}};
    assert(Eden::SavePreferences(guided, file));
    assert((Eden::LoadPreferences(file).shown_choices.at("video-preset") == std::vector<std::string>{"low", "balanced"}));
    guided.shown_choices = {{"video-preset", {"Low!"}}};
    assert(!Eden::SavePreferences(guided, file));
    guided.shown_choices.clear();
    assert(Read(file).find("\"introduced\"") != std::string::npos);
    guided.introduced.push_back("Logs!");
    assert(!Eden::SavePreferences(guided, file));
    guided.introduced.pop_back();
    assert(Eden::SavePreferences(guided, file));
    {
        const std::string fresh = file + ".fresh";
        std::remove(fresh.c_str());
        assert(Eden::LoadPreferences(fresh).new_install);
        assert(Eden::LoadPreferences(fresh).introduced.empty());
    }

    // Renderer, resolution and filter per title (Library > Game settings); -1 = Settings default.
    auto game = Eden::LoadGameSettings(racer, file);
    assert(game.renderer == -1 && game.resolution == -1 && game.upscaling_filter == -1);
    assert(Eden::SaveGameSettings(racer, {0, 4, 3}, file));
    game = Eden::LoadGameSettings(racer, file);
    assert(game.renderer == 0 && game.resolution == 4 && game.upscaling_filter == 3);
    assert(!Eden::LoadGameDocked(racer, file));  // the title's console mode stays
    assert(Eden::LoadGameSettings(quest, file).renderer == -1);
    assert(Eden::SaveGameSettings(racer, {-1, 4, -1}, file));
    game = Eden::LoadGameSettings(racer, file);
    assert(game.renderer == -1 && game.resolution == 4 && game.upscaling_filter == -1);
    assert(!Eden::SaveGameSettings(0, {}, file) && !Eden::SaveGameSettings(racer, {2, -1, -1}, file));
    // The same for the refresh rate.
    assert(game.refresh == -1);
    assert(Eden::SaveGameSettings(racer, {-1, 4, -1, 1}, file));
    game = Eden::LoadGameSettings(racer, file);
    assert(game.refresh == 1 && game.resolution == 4 && Eden::LoadGameSettings(quest, file).refresh == -1);
    assert(Eden::SaveGameSettings(racer, {-1, 4, -1, -1}, file) && Eden::LoadGameSettings(racer, file).refresh == -1);
    assert(!Eden::SaveGameSettings(racer, {-1, -1, -1, 2}, file));
    // The same for frame generation (Library > Triangle > Video): a game's own choice, on top of
    // Settings', reaching the session through PreferencesFor. SaveGameSettings replaces the whole
    // record, so this reads it back, changes one field and saves it again, as the launcher does --
    // a partial initializer here would drop the title's other settings.
    assert(Eden::LoadGameSettings(racer, file).frame_gen == -1);
    game = Eden::LoadGameSettings(racer, file);
    game.frame_gen = 1;
    assert(Eden::SaveGameSettings(racer, game, file));
    game = Eden::LoadGameSettings(racer, file);
    assert(game.frame_gen == 1 && game.resolution == 4 &&
           Eden::LoadGameSettings(quest, file).frame_gen == -1);
    assert(Eden::PreferencesFor(racer, file).frame_gen);
    assert(Eden::PreferencesFor(quest, file).frame_gen == Eden::LoadPreferences(file).frame_gen);
    game.frame_gen = -1;
    assert(Eden::SaveGameSettings(racer, game, file) &&
           Eden::LoadGameSettings(racer, file).frame_gen == -1);
    game.frame_gen = 2;
    assert(!Eden::SaveGameSettings(racer, game, file));
    // A game's own anti-aliasing and texture filtering (what its video preset sets with the
    // resolution and the filter), on top of Settings' through PreferencesFor.
    game = Eden::LoadGameSettings(racer, file);
    assert(game.anti_aliasing == -1 && game.anisotropy == -1);
    game.anti_aliasing = 2;
    game.anisotropy = 4;
    assert(Eden::SaveGameSettings(racer, game, file));
    assert(Eden::LoadGameSettings(racer, file).anti_aliasing == 2 && Eden::LoadGameSettings(racer, file).anisotropy == 4);
    assert(Read(file).find("\"anti_aliasing\": \"smaa\"") != std::string::npos);
    assert(Eden::PreferencesFor(racer, file).anti_aliasing == 2 && Eden::PreferencesFor(racer, file).anisotropy == 4);
    assert(Eden::PreferencesFor(quest, file).anisotropy == Eden::LoadPreferences(file).anisotropy);
    game.anisotropy = 5;
    assert(!Eden::SaveGameSettings(racer, game, file));
    game.anti_aliasing = game.anisotropy = -1;
    assert(Eden::SaveGameSettings(racer, game, file) && Eden::LoadGameSettings(racer, file).anti_aliasing == -1);
    // A game's own "off" wins over Settings' default "on".
    game.frame_gen = 0;
    assert(Eden::SaveGameSettings(racer, game, file) && !Eden::PreferencesFor(racer, file).frame_gen &&
           Eden::PreferencesFor(quest, file).frame_gen);
    game.frame_gen = -1;
    assert(Eden::SaveGameSettings(racer, game, file));

    // A game's own frame generation type, on top of Settings' (-1 follows Settings).
    assert(Eden::LoadGameSettings(racer, file).frame_gen_type == -1);
    assert(Eden::PreferencesFor(racer, file).frame_gen_type == 0);
    game = Eden::LoadGameSettings(racer, file);
    game.frame_gen_type = 1;
    assert(Eden::SaveGameSettings(racer, game, file));
    assert(Eden::LoadGameSettings(racer, file).frame_gen_type == 1);
    assert(Eden::PreferencesFor(racer, file).frame_gen_type == 1 && Eden::PreferencesFor(quest, file).frame_gen_type == 0);
    game.frame_gen_type = 2;
    assert(Eden::SaveGameSettings(racer, game, file) && Eden::PreferencesFor(racer, file).frame_gen_type == 2);
    game.frame_gen_type = 3;
    assert(!Eden::SaveGameSettings(racer, game, file));
    game.frame_gen_type = -1;
    assert(Eden::SaveGameSettings(racer, game, file) && Eden::LoadGameSettings(racer, file).frame_gen_type == -1);

    // A game's own target rate rides along the same path, and an index outside the
    // table is refused the way the boolean above is.
    assert(Eden::LoadGameSettings(racer, file).frame_gen_target == -1);
    assert(!Eden::PreferencesFor(racer, file).frame_gen_target);
    game = Eden::LoadGameSettings(racer, file);
    game.frame_gen_target = 2;      // "120"
    assert(Eden::SaveGameSettings(racer, game, file));
    game = Eden::LoadGameSettings(racer, file);
    assert(game.frame_gen_target == 2);
    assert(Read(file).find("\"frame_gen_target\": \"120\"") != std::string::npos);
    assert(Eden::kFrameGenTargetHz[Eden::PreferencesFor(racer, file).frame_gen_target] == 120);
    // A game that makes 60 by itself gets no frames at 60 Hz, whatever is chosen; at 120 Hz it does. Never more than the output shows.
    using Eden::PlanFrameGen;
    static_assert(!PlanFrameGen(true, 60, 59.9, 60).on && !PlanFrameGen(true, 60, 59.9, 120).on && !PlanFrameGen(true, 120, 59.9, 60).on);
    static_assert(PlanFrameGen(true, 120, 59.9, 120).on && PlanFrameGen(true, 60, 30, 60).on && PlanFrameGen(true, 60, 0, 60).on);
    static_assert(PlanFrameGen(true, 120, 30, 60).hz == 60 && PlanFrameGen(true, 90, 30, 120).hz == 90 && !PlanFrameGen(false, 120, 30, 120).on);
    {
        // Reports name what the player changed, not what the app itself sets for a game.
        using Eden::GameReports::ChangedSettings;
        const std::string own = std::string(directory) + "/changed.json";
        constexpr std::uint64_t second = 0x0400000000001000ull;
        assert(ChangedSettings(racer, own).empty() && ChangedSettings(second, own).empty());
        Eden::PerformanceSettings speed = Eden::LoadPerformance(racer, own);
        speed.fast_gpu = speed.unsafe_dma = true, speed.reactive_flushing = false;
        assert(Eden::SavePerformance(racer, speed, own));
        assert((ChangedSettings(racer, own) == std::vector<std::string>{"fast_gpu", "fast_dma", "flushing_off"}));
        speed = Eden::LoadPerformance(second, own);
        assert(speed.fast_gpu && Eden::SavePerformance(second, speed, own) && ChangedSettings(second, own).empty());
        Eden::GameSettings sharp = Eden::LoadGameSettings(second, own);
        sharp.resolution = Eden::kNativeResolution + 1, sharp.refresh = 1;
        assert(Eden::SaveGameSettings(second, sharp, own));
        assert((ChangedSettings(second, own) == std::vector<std::string>{"resolution", "hz120"}));
    }
    {
        // The rate a game runs at: over the whole session, without its first minute and without the time it stood still.
        Eden::GameRates::Meter meter;
        double t = 0;
        unsigned long long frames = 0;
        for (; t < 60; t += 1, frames += 20) meter.Tick(t, frames);
        assert(meter.Rate() == 0);
        for (; t < 200; t += 1, frames += 60) meter.Tick(t, frames);
        for (; t < 300; t += 1) meter.Tick(t, frames);
        assert(meter.Rate() > 58 && meter.Rate() < 61);
        const std::string rates = std::string(directory) + "/game-rates.json";
        assert(Eden::GameRates::Load(racer, rates) == 0 && Eden::GameRates::Save(racer, 59.94, rates));
        assert(Eden::GameRates::Load(racer, rates) > 59 && Eden::GameRates::Load(racer + 0x1000, rates) == 0);
        assert(!Eden::GameRates::Note(racer, 57.0, rates) && Eden::GameRates::Load(racer, rates) > 59 && !Eden::GameRates::Note(racer, 0, rates));
        assert(Eden::GameRates::Note(racer, 30.0, rates) && Eden::GameRates::Load(racer, rates) == 30.0);
    }
    assert(Eden::LoadGameSettings(quest, file).frame_gen_target == -1);
    game.frame_gen_target = -1;
    assert(Eden::SaveGameSettings(racer, game, file) &&
           Eden::LoadGameSettings(racer, file).frame_gen_target == -1);
    game.frame_gen_target = 6;  // one past the last target
    assert(!Eden::SaveGameSettings(racer, game, file));
    game.frame_gen_target = -1;
    assert(Eden::SaveGameSettings(racer, game, file));

    // Performance ("performance", and one per title): the block list and the trade-offs off
    // unless chosen, except asynchronous shaders, which are on (a new shader pops in instead of
    // freezing the game). A title's own values go before the general ones, one value at a time.
    auto speed = Eden::LoadPerformance(racer, file);
    assert(!speed.block_list && speed.async_shaders && !speed.fast_gpu && !speed.unsafe_cpu && !speed.unsafe_dma);
    assert(Eden::SavePerformance(0, {true, true, false, false, false}, file));  // title 0: general
    speed = Eden::LoadPerformance(racer, file);
    assert(speed.block_list && speed.async_shaders && !speed.fast_gpu);
    assert(Read(file).find("\"async_shaders\": true") != std::string::npos);
    assert(Eden::SavePerformance(racer, {false, false, true, true, true}, file));
    speed = Eden::LoadPerformance(racer, file);
    assert(!speed.block_list && !speed.async_shaders && speed.fast_gpu && speed.unsafe_cpu && speed.unsafe_dma);
    speed = Eden::LoadPerformance(quest, file);  // another title keeps the general values
    assert(speed.block_list && speed.async_shaders && !speed.fast_gpu && !speed.unsafe_cpu && !speed.unsafe_dma);
    assert(Eden::LoadPerformance(0, file).async_shaders);
    assert(Eden::LoadPerformance(0x0400486024DEC000ULL, file).unsafe_cpu);  // An adventure game's own default
    assert(Eden::LoadGameSettings(racer, file).resolution == 4);  // the title's other settings stay
    // A file written by hand: a title names one value, the rest are the general ones; a value of
    // the wrong type reads as if it were absent.
    const std::string by_hand = std::string(directory) + "/performance.json";
    std::ofstream(by_hand) << R"({"performance": {"fast_gpu": true, "unsafe_cpu": "yes"},
        "games": {"0100000000010000": {"performance": {"block_list": true}}}})";
    speed = Eden::LoadPerformance(racer, by_hand);
    assert(speed.block_list && speed.fast_gpu && !speed.unsafe_cpu && speed.async_shaders);
    assert(!Eden::LoadPerformance(quest, by_hand).block_list);
    // Reactive flushing is on and skipping the CPU's invalidation off unless chosen; both are
    // saved with the rest and a title can have its own.
    speed = Eden::LoadPerformance(quest, by_hand);
    assert(speed.reactive_flushing && !speed.skip_invalidation);
    speed.reactive_flushing = false;
    speed.skip_invalidation = true;
    assert(Eden::SavePerformance(0, speed, by_hand));
    speed = Eden::LoadPerformance(quest, by_hand);
    assert(!speed.reactive_flushing && speed.skip_invalidation && speed.fast_gpu);
    assert(Read(by_hand).find("\"reactive_flushing\": false") != std::string::npos);
    assert(Read(by_hand).find("\"skip_invalidation\": true") != std::string::npos);
    std::ofstream(by_hand) << R"({"performance": {"skip_invalidation": true},
        "games": {"0100000000010000": {"performance": {"skip_invalidation": false, "reactive_flushing": false}}}})";
    speed = Eden::LoadPerformance(racer, by_hand);
    assert(!speed.skip_invalidation && !speed.reactive_flushing);
    assert(Eden::LoadPerformance(quest, by_hand).skip_invalidation && Eden::LoadPerformance(quest, by_hand).reactive_flushing);
    // The GPU clock ("gpu_clock", settings file only): nothing set leaves the core's default, except
    // for a racing game, which gets fixed; a general value is for every game, a title's own
    // goes before it, a value that is not one of the four reads as absent, and saving the
    // performance switches keeps it.
    assert(Eden::LoadGpuClock(racer, by_hand).empty() && Eden::LoadGpuClock(0, by_hand).empty());
    assert(Eden::LoadGpuClock(Eden::kFixedClockGame, by_hand) == "fixed");
    std::ofstream(by_hand) << R"({"performance": {"gpu_clock": "normal"},
        "games": {"0100000000010000": {"performance": {"gpu_clock": "overclock", "block_list": true}},
                  "0100000000030000": {"performance": {"gpu_clock": "faster"}}}})";
    assert(Eden::LoadGpuClock(racer, by_hand) == "overclock" && Eden::LoadGpuClock(quest, by_hand) == "normal");
    assert(Eden::LoadGpuClock(Eden::kFixedClockGame, by_hand) == "normal");
    speed = Eden::LoadPerformance(racer, by_hand);
    assert(Eden::SavePerformance(racer, speed, by_hand) && Eden::SavePerformance(0, Eden::LoadPerformance(0, by_hand), by_hand));
    assert(Eden::LoadGpuClock(racer, by_hand) == "overclock" && Eden::LoadGpuClock(quest, by_hand) == "normal");
    assert(Eden::LoadPerformance(racer, by_hand).block_list);
    // The swap store ("swap_file", settings file only, for every game): on unless the file says
    // false, and saving the performance switches keeps what it says.
    assert(Eden::LoadSwapFile(by_hand));
    std::ofstream(by_hand) << R"({"performance": {"swap_file": false, "fast_gpu": true}})";
    assert(!Eden::LoadSwapFile(by_hand));
    assert(Eden::SavePerformance(0, Eden::LoadPerformance(0, by_hand), by_hand));
    assert(!Eden::LoadSwapFile(by_hand) && Eden::LoadPerformance(0, by_hand).fast_gpu);
    std::ofstream(by_hand) << R"({"performance": {"swap_file": "no"}})";
    assert(Eden::LoadSwapFile(by_hand));

    // Button mapping (button_mapping.h): the usual one, a changed one, and one the file names
    // badly. Choosing a button another game button has swaps the two.
    {
        auto prefs = Eden::LoadPreferences(file);
        assert(prefs.mapping == Eden::kDefaultMapping);
        prefs.mapping = Eden::Assign(prefs.mapping, Eden::game_a, Eden::pad_cross);
        assert(prefs.mapping[Eden::game_a] == Eden::pad_cross && prefs.mapping[Eden::game_b] == Eden::pad_circle);
        assert(Eden::ValidMapping(prefs.mapping) && Eden::Assign(prefs.mapping, Eden::game_a, Eden::pad_cross) == prefs.mapping);
        assert(Eden::SavePreferences(prefs, file));
        assert(Eden::LoadPreferences(file).mapping == prefs.mapping);
        assert(Read(file).find("\"mapping\": {") != std::string::npos &&
               Read(file).find("\"a\": \"cross\"") != std::string::npos &&
               Read(file).find("\"x\":") == std::string::npos);  // only what differs is written
        auto twice = prefs;
        twice.mapping[Eden::game_x] = twice.mapping[Eden::game_y];
        assert(!Eden::ValidMapping(twice.mapping) && !Eden::SavePreferences(twice, file));
        prefs.mapping = Eden::kDefaultMapping;
        assert(Eden::SavePreferences(prefs, file) && Read(file).find("\"mapping\"") == std::string::npos);
        const std::string by_hand = std::string(directory) + "/mapping.json";
        std::ofstream(by_hand) << R"({"controls": {"mapping": {"a": "cross", "b": "cross"}}})";
        assert(Eden::LoadPreferences(by_hand).mapping == Eden::kDefaultMapping);  // Cross twice
        std::ofstream(by_hand) << R"({"controls": {"mapping": {"a": "cross", "b": "circle", "zl": "touchpad", "minus": "l2"}}})";
        const auto read = Eden::LoadPreferences(by_hand).mapping;
        assert(read[Eden::game_a] == Eden::pad_cross && read[Eden::game_zl] == Eden::pad_touchpad &&
               read[Eden::game_minus] == Eden::pad_l2 && read[Eden::game_x] == Eden::pad_triangle);
        std::ofstream(by_hand) << R"({"controls": {"mapping": {"a": "share"}}})";
        assert(Eden::LoadPreferences(by_hand).mapping == Eden::kDefaultMapping);  // no such button
    }

    // A game's own settings over Settings: video, audio, controls, language and Performance,
    // each one on its own, and back to Settings.
    {
        Eden::GameSettings game = Eden::LoadGameSettings(quest, file);
        game.hud = 0;
        game.volume = 40;
        game.mute = 1;
        game.vibration = 0;
        game.language = 13;
        game.controller = 3;  // left small controller
        game.own_mapping = true;
        game.mapping = Eden::Assign(Eden::kDefaultMapping, Eden::game_a, Eden::pad_triangle);
        game.performance[2] = 1;  // fast GPU
        assert(Eden::SaveGameSettings(quest, game, file));
        const auto back = Eden::LoadGameSettings(quest, file);
        assert(back.controller == 3 && Eden::PreferencesFor(quest, file).controller == 3 &&
               Eden::PreferencesFor(racer, file).controller == -1 && Eden::LoadPreferences(file).controller == -1);
        assert(back.hud == 0 && back.volume == 40 && back.mute == 1 && back.vibration == 0 && back.language == 13 &&
               back.own_mapping && back.mapping == game.mapping && back.performance[2] == 1 &&
               back.performance[0] == -1 && back.rng_seed == -1);
        const auto general = Eden::LoadPreferences(file);
        const auto mine = Eden::PreferencesFor(quest, file);
        assert(!mine.hud && mine.volume == 40 && mine.mute && !mine.vibration && mine.language == 13 &&
               mine.mapping == game.mapping && mine.resolution == general.resolution);
        assert(Eden::LoadPerformance(quest, file).fast_gpu);
        const auto theirs = Eden::PreferencesFor(racer, file);
        assert(theirs.volume == general.volume && theirs.mapping == general.mapping && theirs.language == general.language);
        assert(Eden::PreferencesFor(0, file).volume == general.volume);
        auto wrong = game;
        wrong.volume = 101;
        assert(!Eden::SaveGameSettings(quest, wrong, file));
        wrong = game;
        wrong.rng_seed = 0xffffffffLL + 1;
        assert(!Eden::SaveGameSettings(quest, wrong, file));
        game.rng_seed = 0;
        assert(Eden::SaveGameSettings(quest, game, file));
        assert(Eden::LoadGameSettings(quest, file).rng_seed == 0);
        game.rng_seed = -1;
        // A typed seed: digits only, within 32 bits.
        assert(Eden::RngSeedFromText("0") == 0 && Eden::RngSeedFromText("1234") == 1234 &&
               Eden::RngSeedFromText("007") == 7 && Eden::RngSeedFromText("4294967295") == 0xffffffffLL);
        assert(Eden::RngSeedFromText("") == -1 && Eden::RngSeedFromText("4294967296") == -1 &&
               Eden::RngSeedFromText("99999999999") == -1 && Eden::RngSeedFromText("-1") == -1 &&
               Eden::RngSeedFromText("+5") == -1 && Eden::RngSeedFromText("12a") == -1 &&
               Eden::RngSeedFromText(" 12") == -1 && Eden::RngSeedFromText("1.5") == -1);
        // Every seed a text can name is one the settings take.
        game.rng_seed = Eden::RngSeedFromText("4294967295");
        assert(Eden::SaveGameSettings(quest, game, file) &&
               Eden::LoadGameSettings(quest, file).rng_seed == 0xffffffffLL);
        game.rng_seed = -1;
        assert(Eden::SaveGameSettings(quest, game, file) && Eden::LoadGameSettings(quest, file).rng_seed == -1);
        wrong = game;
        wrong.mute = 2;
        assert(!Eden::SaveGameSettings(quest, wrong, file));
        wrong = game;
        wrong.mapping[Eden::game_b] = wrong.mapping[Eden::game_a];
        assert(!Eden::SaveGameSettings(quest, wrong, file));
        assert(Eden::SaveGameSettings(quest, Eden::GameSettings{}, file));
        const auto plain = Eden::LoadGameSettings(quest, file);
        assert(plain.hud < 0 && plain.volume < 0 && plain.language < 0 && !plain.own_mapping &&
               plain.performance[2] < 0 && Eden::PreferencesFor(quest, file).volume == general.volume);
    }

    // Game files folder.
    assert(Eden::LoadSavedAssetsDir(file).empty());
    assert(Eden::SaveAssetsDir("/mnt/ext1/eden", file));
    assert(Eden::LoadSavedAssetsDir(file) == "/mnt/ext1/eden");
    assert(!Eden::SaveAssetsDir("relative/path", file) && !Eden::SaveAssetsDir("/a/../b", file));

    // Everything saved so far survives in one document.
    assert(Eden::LoadPreferences(file).volume == 40 && Eden::LoadLastGame(file) == "Sample Quest [id].nsp");

    // A damaged file reads as the copy of the app's last start (settings_store.h, LoadWhole).
    std::filesystem::copy_file(file, file + ".bak", std::filesystem::copy_options::overwrite_existing);
    { std::ofstream out(file); out << "{ not json"; }
    assert(Eden::LoadPreferences(file).volume == 40 && Eden::LoadLastGame(file) == "Sample Quest [id].nsp");
    // Without a copy it reads as defaults and is replaced by the next save.
    std::filesystem::remove(file + ".bak");
    assert(Eden::LoadPreferences(file).volume == 100 && Eden::LoadLastGame(file).empty());
    assert(Eden::SaveLastGame("Game.XCI", file) && Eden::LoadLastGame(file) == "Game.XCI");

    // Migration from the text files of earlier versions, once, leaving them in place.
    char legacy[] = "/tmp/eden-legacy-XXXXXX";
    assert(mkdtemp(legacy));
    const std::string folder = legacy, migrated = folder + "/eglantineps5.json";
    { std::ofstream(folder + "/settings.txt") << "2 0 70 0 1 0\n"; }
    { std::ofstream(folder + "/last-game.txt") << "Demo Racer [0100000000010000].nsp"; }
    { std::ofstream(folder + "/recent-games.txt") << "Demo Racer [0100000000010000].nsp\nTest Platformer.nsp\n"; }
    { std::ofstream(folder + "/assets-dir.txt") << "/mnt/ext1/eden\n"; }
    { std::ofstream(folder + "/game-0100000000030000-mode.txt") << "1 handheld\n"; }
    const auto old = Eden::LoadPreferences(migrated);
    assert(!old.hud && old.volume == 70 && !old.mute && old.detailed_logging &&
           old.backend == Eden::GraphicsBackend::OpenGL);
    assert(std::filesystem::exists(migrated));
    assert(Eden::LoadLastGame(migrated) == "Demo Racer [0100000000010000].nsp");
    assert((Eden::LoadRecentGames(migrated) == std::vector<std::string>{"Demo Racer [0100000000010000].nsp", "Test Platformer.nsp"}));
    assert(Eden::LoadSavedAssetsDir(migrated) == "/mnt/ext1/eden");
    assert(!Eden::LoadGameDocked(quest, migrated) && Eden::LoadGameDocked(racer, migrated));
    assert(std::filesystem::exists(folder + "/settings.txt"));

    CheckVideoPresets(directory);
    // The update channel is the console's (Settings > Updates), Beta until chosen.
    {
        const std::string app_file = std::string(directory) + "/app-wide.json";
        auto app = Eden::Settings::LoadAppWide(app_file);
        assert(app.update_channel == UPDATE_CHECK_DEFAULT_CHANNEL && app.update_channel == UPDATE_CHANNEL_BETA);
        app.update_channel = UPDATE_CHANNEL_STABLE;
        assert(Eden::Settings::SaveAppWide(app, app_file));
        assert(Eden::Settings::LoadAppWide(app_file).update_channel == UPDATE_CHANNEL_STABLE);
        app.update_channel = UPDATE_CHANNEL_BETA;
        assert(Eden::Settings::SaveAppWide(app, app_file));
        assert(Eden::Settings::LoadAppWide(app_file).update_channel == UPDATE_CHANNEL_BETA);
    }
    std::filesystem::remove_all(directory);
    std::filesystem::remove_all(legacy);
    std::puts("settings store: all checks passed");
}
