#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The multiplayer code (Eglantine/src/network, headless/multiplayer*), offline: packets and the log; with --room a real
room server and members over loopback, the proxy sockets and the port's room controller.
CPM_SOURCE_CACHE names the build's package folder (fmt, boost, enet, zstd, httplib, nlohmann_json)."""
import argparse
import os
from pathlib import Path
import subprocess
import socket
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "Eglantine/src"
ROOM_SOURCES = [CORE / name for name in (
    "network/network.cpp", "network/packet.cpp", "network/room.cpp", "network/room_member.cpp", "network/verify_user.cpp",
    "core/internal_network/network.cpp", "core/internal_network/network_interface.cpp", "core/internal_network/socket_proxy.cpp",
    "core/internal_network/local_redirect.cpp", "core/hle/service/sockets/sockets_translate.cpp",
    "core/hle/service/ldn/lan_discovery.cpp",
    "core/hle/service/ldn/direct_lan.cpp", "core/hle/service/ldn/lan_protocol.cpp",
    "common/settings.cpp", "common/settings_common.cpp", "common/thread.cpp", "common/string_util.cpp", "common/error.cpp",
    "common/zstd_compression.cpp", "common/random.cpp", "common/fs/path_util.cpp")]
NO_LOG = """#include <cstdlib>
#include "common/assert.h"
#include "common/logging.h"
namespace Common::Log {
void FmtLogMessageImpl(Class, Level, const char*, unsigned, const char*, fmt::string_view, const fmt::format_args&) {}
void Initialize() {}
}
void AssertFailSoftImpl() { std::abort(); }
void AssertFatalImpl() { std::abort(); }
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--room", action="store_true", help="the room as well (some 30 sources of the core)")
    args = parser.parse_args()
    compiler = os.environ.get("CXX", "clang++-18")
    packages = Path(os.environ["CPM_SOURCE_CACHE"])
    package = lambda name, inside: next(iter(sorted(packages.glob(f"{name}/*/{inside}"))))
    folders = [package("fmt", "include"), package("zstd", "lib"), package("enet", "include"), package("nlohmann_json", "include"),
               *sorted(packages.glob("httplib/*")), *sorted(packages.glob("boost/*/libs/*/include"))]
    flags = ["-std=c++20", "-g1", "-O1", "-w", "-pthread", "-DFMT_HEADER_ONLY", "-DARCHITECTURE_x86_64=1", "-I", str(ROOT / "headless"),
             "-I", str(ROOT), "-I", str(CORE), *(a for folder in folders for a in ("-isystem", str(folder)))]
    libraries = [f"-l:{name}" for name in ("libzstd.so.1", "libssl.so.3", "libcrypto.so.3")]
    root = ROOT
    with tempfile.TemporaryDirectory(prefix="eden-multiplayer-") as directory:
        output = Path(directory)
        executable = output / "packets-check"
        subprocess.run([compiler, *flags, "-fsanitize=address,undefined", str(ROOT / "headless/multiplayer_packets_check.cpp"),
                        str(CORE / "network/packet.cpp"), libraries[0], "-o", str(executable)], check=True)
        subprocess.run([str(executable)], check=True)
        logging_source = output / "logging-check.cpp"
        logging_source.write_text('''#include "multiplayer_logging.h"
int main() {
    using namespace Eden::Multiplayer;
    Debug("hidden initially");
    Eden::Report("multiplayer", "ordinary error");
    SetDetailedLogging(true);
    Debug("enabled detail");
    SetDetailedLogging(false);
    Debug("hidden after toggle");
}
''')
        logging_check = output / "logging-check"
        subprocess.run([compiler, "-std=c++20", "-I", str(root / "headless"),
                        str(logging_source), "-o", str(logging_check)], check=True)
        logged = subprocess.run([str(logging_check)], capture_output=True, text=True, check=True)
        assert logged.stderr == ("[Tengu] multiplayer: ordinary error\n"
                                 "[Tengu] multiplayer debug: enabled detail\n")
        if args.room:
            (output / "log.cpp").write_text(NO_LOG)
            objects = []
            for unit in [ROOT / "headless/multiplayer_room_check.cpp", ROOT / "headless/multiplayer.cpp", output / "log.cpp", *ROOM_SOURCES]:
                objects.append(str(output / f"{len(objects)}.o"))
                subprocess.run([compiler, *flags, "-ffunction-sections", "-fdata-sections", "-c", str(unit), "-o", objects[-1]], check=True)
            for unit in sorted(packages.glob("enet/*/*.c")):
                objects.append(str(output / f"{len(objects)}.o"))
                subprocess.run(["clang-18", "-O1", "-w", "-DHAS_SOCKLEN_T", "-DHAS_FCNTL", "-DHAS_POLL", "-DHAS_INET_PTON", "-DHAS_INET_NTOP",
                                "-DHAS_MSGHDR_FLAGS", "-DHAS_GETADDRINFO", "-DHAS_GETNAMEINFO", "-I", str(package("enet", "include")),
                                "-c", str(unit), "-o", objects[-1]], check=True)
            executable = output / "room-check"
            subprocess.run([compiler, "-fuse-ld=lld-18", "-Wl,--gc-sections", "-Wl,--wrap=enet_address_set_host", "-pthread", *objects,
                            *libraries, "-o", str(executable)], check=True)
            environment = dict(os.environ, XDG_DATA_HOME=str(output), XDG_CONFIG_HOME=str(output))
            for detailed in (False, True):
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
                    probe.bind(("127.0.0.1", 0))
                    port = probe.getsockname()[1]
                run = subprocess.run([str(executable), str(port), *(["debug"] if detailed else [])],
                                     capture_output=True, text=True, timeout=40, env=environment)
                if run.returncode:
                    print(run.stdout, run.stderr)
                    run.check_returncode()
                assert ("multiplayer debug:" in run.stderr) == detailed
                assert ("Transport: rtt_ms=" in run.stderr) == detailed
                assert ("Hostname lookup result=0 usable_ipv4=1" in run.stderr) == detailed
                assert "Incorrect password. Enter the room password again; it is case-sensitive." in run.stderr
                assert not any(value in run.stderr for value in ("secret", "PlayerOne", "localhost", "127.0.0.1"))
            print("Multiplayer logs: default off, live toggle, normal errors, transport details and privacy: PASS")
            print("Real room: password rejection, retry, two members, LDN broadcast, proxy routing, loss: PASS")
            print("Proxy socket: queue limits, unbound, truncation, partial reads, recovery: PASS")
            print("Proxy ownership: real-room delivery, shared references, concurrent destruction, close wakeup: PASS")
            print("Room controller: hostname, validation, retry, members, leave, loss, cancellation: PASS")
            print("LDN: virtual IP/subnet without a host adapter, create, peer scan/connect, sync and destroy: PASS")
            print("Room rejection: duplicate nickname, full room, wire protocol mismatch and successful retry: PASS")
            print("Room send budgets: packet/byte/count limits and stalled ENet peer: PASS")
    print("Multiplayer packet round-trip, truncation, allocation bounds and overflow: PASS")


if __name__ == "__main__":
    main()
