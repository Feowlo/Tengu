// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Comes ahead of every C file of the NVN direct library (CMakeLists.txt): their variables of
// static storage (file scope and function scope, the front end's and the replay's alike: some
// two thousand, most of them upstream's) go to sections of their own, so nvn_direct_reset
// (nvn_reset.c) returns every one of them to its initial value when a game stops. Constant and
// thread-local variables stay where the compiler puts them. ELF builds need nothing here: the
// linker collects them (nvn_direct.ld), whatever the compiler. The PS5's link (EglantinePS5) has a
// linker script of its own that nvn_direct.ld cannot add to (CMakeLists.txt), so the compiler
// names the sections there as well.

#pragma once

#if defined(_WIN32)
// COFF: the linker sorts "<name>$<suffix>" by suffix into one section <name>, between the
// markers of nvn_reset.c ($a and $z).
#pragma clang section bss = "nvnb$m" data = "nvnd$m"
#elif defined(__PROSPERO__)
// ELF: sections named as nvn_direct.ld names them, which the linker bounds with the symbols
// nvn_reset.c reads (__start_nvn_direct_data, __stop_nvn_direct_bss, ...: its own for any section
// whose name is a C identifier). A variable with a section attribute of its own keeps that section
// (the tables, and what is kept for the process's life: nvn_reset.c, plat_ps5.c), and so do the
// control variables of the build's emulated thread-local storage, which the compiler makes later.
#pragma clang section bss = "nvn_direct_bss" data = "nvn_direct_data"
#endif
