// SPDX-License-Identifier: GPL-3.0-or-later
// The rumble a game sends, through Eden's controller to the player's: every side and player gets its own, with the
// frequencies, and a stop reaches all that shakes. (What the controller plays of it: devices_check.cpp.)
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include "common/input.h"
#include "common/param_package.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/resources/npad/npad_types.h"
#include "hid_core/resources/npad/npad_vibration.h"
#include "hid_core/resources/vibration/gc_vibration_device.h"
#include "hid_core/resources/vibration/n64_vibration_device.h"
#include "hid_core/resources/vibration/vibration_device.h"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "rumble_path_check.cpp:%d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

namespace {
using Common::Input::VibrationSide, Common::Input::VibrationStatus;
using namespace Core::HID;
// What the player's controller holds, per port and side, as headless/pad.cpp sorts it.
VibrationStatus held[10][2];
int sent = 0;

struct Output final : Common::Input::OutputDevice {
    int port, pad;
    Output(int port_, int pad_) : port{port_}, pad{pad_} {}
    Common::Input::DriverResult SetVibration(const VibrationStatus& value) override {
        ++sent;
        const bool both = value.side == VibrationSide::Both;
        if (both || pad != 2) held[port][0] = value;
        if (both || pad == 2) held[port][1] = value;
        return Common::Input::DriverResult::Success;
    }
    bool IsVibrationEnabled() override { return true; }
    bool IsVibrationStreamed() override { return true; }
};
struct Factory final : Common::Input::Factory<Common::Input::OutputDevice> {
    std::unique_ptr<Common::Input::OutputDevice> Create(const Common::ParamPackage& params) override {
        return std::make_unique<Output>(params.Get("port", 0), params.Get("pad", 0));
    }
};
bool Still(int port) {
    for (const auto& side : held[port])
        if (side.low_amplitude != 0 || side.high_amplitude != 0) return false;
    return true;
}
bool Is(const VibrationStatus& have, const VibrationValue& want, float strength) {
    return have.low_amplitude == want.low_amplitude * strength && have.high_amplitude == want.high_amplitude * strength &&
           have.low_frequency == want.low_frequency && have.high_frequency == want.high_frequency;
}
} // namespace

int main() {
    Common::Input::RegisterOutputFactory("virtual_gamepad", std::make_shared<Factory>());
    auto& players = Settings::values.players.GetValue();
    for (auto& player : players) { player.vibration_enabled = true; player.vibration_strength = 100; }
    players[1].vibration_strength = 50;
    EmulatedController one{NpadIdType::Player1}, two{NpadIdType::Player2};
    one.ReloadFromSettings();
    two.ReloadFromSettings();

    Service::HID::NpadVibration volume;
    CHECK(volume.BeginPermitVibrationSession(1).IsSuccess()); // (full volume without the system settings' service)
    Service::HID::IAbstractedPad first{}, second{};
    first.xcd_handle = &one; second.xcd_handle = &two;
    first.internal_flags.is_connected.Assign(true);
    second.internal_flags.is_connected.Assign(true);
    Service::HID::NpadVibrationDevice left, right, left2;
    CHECK(left.Mount(first, DeviceIndex::Left, &volume).IsSuccess());
    CHECK(right.Mount(first, DeviceIndex::Right, &volume).IsSuccess());
    CHECK(left2.Mount(second, DeviceIndex::Left, &volume).IsSuccess());
    const VibrationValue a{0.25f, 150.0f, 0.5f, 410.0f}, b{0.75f, 95.0f, 0.125f, 330.0f};
    CHECK(left.SendVibrationValue(a).IsError()); // not activated yet
    for (auto* device : {&left, &right, &left2}) (void)device->Activate();

    CHECK(left.SendVibrationValue(a).IsSuccess() && right.SendVibrationValue(b).IsSuccess());
    CHECK(Is(held[0][0], a, 1.0f) && Is(held[0][1], b, 1.0f) && Still(1));
    CHECK(left2.SendVibrationValue(b).IsSuccess());
    CHECK(Is(held[1][0], b, 0.5f) && held[1][1].low_amplitude == 0 && Is(held[0][0], a, 1.0f));
    const int before = sent;
    CHECK(left.SendVibrationValue(a).IsSuccess() && sent == before); // a repeat is not sent again
    // A frequency alone is a change.
    CHECK(left.SendVibrationValue({0.25f, 151.0f, 0.5f, 410.0f}).IsSuccess() && held[0][0].low_frequency == 151.0f);

    // Only the right side shakes: a stop for both sides is no repeat of the left one's zero, and the same value sent
    // to the right side after it is none either.
    CHECK(left.SendVibrationValue(DEFAULT_VIBRATION_VALUE).IsSuccess() && !Still(0));
    one.SetVibration(false);
    CHECK(Still(0));
    CHECK(right.SendVibrationValue(b).IsSuccess() && Is(held[0][1], b, 1.0f));
    CHECK(right.SendVibrationValue(DEFAULT_VIBRATION_VALUE).IsSuccess() && Still(0));

    // Controllers with one motor: on, asked, off.
    Service::HID::NpadN64VibrationDevice n64;
    Service::HID::NpadGcVibrationDevice gc;
    CHECK(n64.Mount(first, &volume).IsSuccess() && gc.Mount(first, 0, &volume).IsSuccess());
    (void)n64.Activate();
    (void)gc.Activate();
    CHECK(n64.SendValueInBool(true).IsSuccess());
    CHECK(held[0][0].low_amplitude == 1.0f && held[0][1].low_amplitude == 1.0f);
    CHECK(n64.SendValueInBool(false).IsSuccess() && Still(0));
    CHECK(gc.SendVibrationGcErmCommand(VibrationGcErmCommand::Start).IsSuccess() && !Still(0));
    VibrationGcErmCommand now{};
    CHECK(gc.GetActualVibrationGcErmCommand(now).IsSuccess() && now == VibrationGcErmCommand::Start);
    CHECK(gc.SendVibrationGcErmCommand(VibrationGcErmCommand::StopHard).IsSuccess() && Still(0));
    CHECK(gc.GetActualVibrationGcErmCommand(now).IsSuccess() && now == VibrationGcErmCommand::Stop);

    // A controller that goes takes its rumble along.
    CHECK(left2.SendVibrationValue(a).IsSuccess() && !Still(1));
    CHECK(left2.Unmount().IsSuccess() && Still(1));
    std::puts("Rumble: sides, players, strength, frequency, stops, controllers with one motor PASS");
}
