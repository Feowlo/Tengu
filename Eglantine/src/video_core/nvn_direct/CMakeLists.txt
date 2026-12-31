# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# NVN direct renderer: Banana Native's NVN front end and Vulkan replay (MIT, bananative/) as a
# C library, built the way their x86-64 Linux port builds them (__ANDROID__
# selects their Vulkan replay; the Android headers they include come from bananative/shim).
# Linux x86-64, and Windows x86-64 with clang-cl (the code is GNU C: cl.exe does not take it), where
# plat_windows.c and the headers in bananative/shim/win32 stand in for the POSIX calls.
# EglantinePS5 (PS5_NATIVE, the console's FreeBSD-like C library): plat_ps5.c in the place of
# plat_android.c, and bananative/shim/ps5/posix.h ahead of every C file for the Linux calls the
# rest of the code makes.

set(BN ${CMAKE_CURRENT_SOURCE_DIR}/bananative/dm)

add_library(nvn_direct STATIC
    gen/nvn_dispatch.inc
    gen_dispatch.py
    nvn_direct.h
    nvn_direct_state.h
    nvn_dispatch.c
    nvn_direct_front.h
    nvn_direct_nvrm.h
    nvn_direct_host.c
    nvn_direct_log.cpp
    nvn_present.c
    nvn_recompile.c
    nvn_spirv_pack.h
    nvn_reset.c
    nvn_shutdown.c
    nvn_tracking.c
    nvn_window.c
    ${BN}/gfx/nvn/hle_nvn.c
    ${BN}/gfx/nvn/nvn_hostseg.c
    ${BN}/gfx/nvn/nvn_capture.c
    ${BN}/gfx/nvn/nvn_tex.c
    ${BN}/gfx/tex/nvn_deswizzle.c
    ${BN}/gfx/nvn/nvn_dpool.inc
    ${BN}/gfx/vk_android/vka_bufupd.inc
    ${BN}/gfx/vk_android/vka_drawtex.inc
    ${BN}/gfx/vk_android/vka_maskclear.inc
    ${BN}/gfx/vk_android/vka_pso_cs.inc
    ${BN}/gfx/vk_android/vka_pso_csfast.inc
    ${BN}/gfx/vk_android/vka_pso_csstore.inc
    ${BN}/gfx/vk_android/vka_pso_csref.inc
    ${BN}/gfx/vk_android/vka_cs_ref.h
    ${BN}/gfx/vk_android/vka_calm.h
    nvn_recompile_ctx.inc
    nvn_recompile_c0.inc
    nvn_recompile_asks.inc
    nvn_recompile_ref.inc
    nvn_recompile_prepare.inc
    nvn_recompile_speclibs.inc
    ${BN}/gfx/vk_android/vka_stall_guest.h
    nvn_recompile_big2.inc
    nvn_recompile_met.inc
    ${BN}/gfx/vk_android/tex/tex_format.inc
    ${BN}/gfx/vk_android/tex/tex_table.inc
    ${BN}/gfx/vk_android/tex/tex_sparse.inc
    ${BN}/gfx/vk_android/tex/tex_guest.inc
    ${BN}/gfx/vk_android/tex/tex_astc.inc
    ${BN}/gfx/vk_android/tex/tex_zero.inc
    ${BN}/gfx/vk_android/tex/tex_pick.inc
    ${BN}/gfx/vk_android/tex/tex_upload.inc
    ${BN}/gfx/vk_android/tex/tex_budget.inc
    ${BN}/gfx/vk_android/tex/tex_mixed.inc
    ${BN}/gfx/vk_android/tex/tex_release.inc
    ${BN}/gfx/vk_android/tex/tex_tables.inc
    ${BN}/gfx/vk_android/tex/tex_lookup.inc
    ${BN}/gfx/vk_android/tex/tex_wait.inc
    ${BN}/gfx/vk_android/tex/tex_ahead.inc
    ${BN}/gfx/vk_android/vka_bind.c
    ${BN}/gfx/vk_android/vka_capture.c
    ${BN}/gfx/vk_android/vka_ctl.c
    ${BN}/gfx/vk_android/vka_dev.c
    ${BN}/gfx/vk_android/vka_dlss.c
    ${BN}/gfx/vk_android/vka_dlss_spv.h
    ${BN}/gfx/vk_android/vka_draw.c
    ${BN}/gfx/vk_android/vka_draw_i1.c
    ${BN}/gfx/vk_android/vka_draw_i2.c
    ${BN}/gfx/vk_android/vka_draw_i3.c
    ${BN}/gfx/vk_android/vka_draw_i4.c
    ${BN}/gfx/vk_android/vka_lockprof.c
    ${BN}/gfx/vk_android/vka_enc.c
    ${BN}/gfx/vk_android/vka_exec.c
    ${BN}/gfx/vk_android/vka_fps.c
    ${BN}/gfx/vk_android/vka_gprof.c
    ${BN}/gfx/vk_android/vka_imgmem.c
    ${BN}/gfx/vk_android/vka_indx_spv.h
    ${BN}/gfx/vk_android/vka_mem.c
    ${BN}/gfx/vk_android/vka_nanscan.c
    ${BN}/gfx/vk_android/vka_passdump.c
    ${BN}/gfx/vk_android/vka_perf.c
    ${BN}/gfx/vk_android/vka_pso.c
    ${BN}/gfx/vk_android/vka_selftest.c
    ${BN}/gfx/vk_android/vka_shader.c
    ${BN}/gfx/vk_android/vka_shlib.c
    ${BN}/gfx/vk_android/vka_sparse.c
    ${BN}/gfx/vk_android/vka_spvpatch.c
    ${BN}/gfx/vk_android/vka_tex.c
    ${BN}/gfx/vk_android/vka_worker.c
    ${BN}/host/plat/plat_portable.c
)
if (WIN32)
    target_sources(nvn_direct PRIVATE ${BN}/host/plat/plat_windows.c)
elseif (PS5_NATIVE)
    target_sources(nvn_direct PRIVATE ${BN}/host/plat/plat_ps5.c bananative/shim/ps5/posix.h)
else()
    target_sources(nvn_direct PRIVATE ${BN}/host/plat/plat_android.c)
endif()

# The recompiler translations' stamp (nvn_recompile.c, recompile_stamp.cmake): the shader
# recompiler, its NVN2 entry and the code that feeds it
set(RC_ROOT ${CMAKE_SOURCE_DIR}/src)
file(GLOB_RECURSE RC_STAMP_SOURCES CONFIGURE_DEPENDS RELATIVE ${RC_ROOT}
    ${RC_ROOT}/shader_recompiler/*.cpp ${RC_ROOT}/shader_recompiler/*.h ${RC_ROOT}/shader_recompiler/*.inc)
list(SORT RC_STAMP_SOURCES)
list(APPEND RC_STAMP_SOURCES video_core/renderer_vulkan/vk_nvn_direct_shaders.cpp video_core/renderer_vulkan/vk_nvn_direct_shaders.h
    video_core/nvn_direct/nvn_recompile.c video_core/nvn_direct/nvn_recompile_c0.inc video_core/nvn_direct/nvn_direct.h)
list(JOIN RC_STAMP_SOURCES "\n" RC_STAMP_LIST)
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/recompile_stamp_sources.txt CONTENT "${RC_STAMP_LIST}\n")
list(TRANSFORM RC_STAMP_SOURCES PREPEND ${RC_ROOT}/ OUTPUT_VARIABLE RC_STAMP_DEPENDS)
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/nvn_recompile_stamp.h
    COMMAND ${CMAKE_COMMAND} -DROOT=${RC_ROOT} -DLIST=${CMAKE_CURRENT_BINARY_DIR}/recompile_stamp_sources.txt
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/nvn_recompile_stamp.h -P ${CMAKE_CURRENT_SOURCE_DIR}/recompile_stamp.cmake
    DEPENDS ${RC_STAMP_DEPENDS} ${CMAKE_CURRENT_SOURCE_DIR}/recompile_stamp.cmake ${CMAKE_CURRENT_BINARY_DIR}/recompile_stamp_sources.txt
    COMMENT "NVN direct: recompiler translations' stamp")
target_sources(nvn_direct PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/nvn_recompile_stamp.h)

target_include_directories(nvn_direct PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    $<$<AND:$<BOOL:${WIN32}>,$<COMPILE_LANGUAGE:C>>:${CMAKE_CURRENT_SOURCE_DIR}/bananative/shim/win32>
    ${HOST_SHADERS_INCLUDE}
    bananative/shim
    gen
    .
    bananative/gen
    ${BN}/gfx/nvn/include
    ${BN}/gfx/nvn
    ${BN}/host
)
if (PS5_NATIVE)
    # The C files only: libc++'s headers take __ANDROID__ for Bionic (nvn_direct_log.cpp)
    target_compile_definitions(nvn_direct PRIVATE $<$<COMPILE_LANGUAGE:C>:__ANDROID__> $<$<COMPILE_LANGUAGE:C>:_GNU_SOURCE>)
    # (one word: CMake keeps a repeated option once, and "-include" is nvn_direct_state.h's below)
    target_compile_options(nvn_direct PRIVATE $<$<COMPILE_LANGUAGE:C>:--include=${CMAKE_CURRENT_SOURCE_DIR}/bananative/shim/ps5/posix.h>)
else()
    target_compile_definitions(nvn_direct PRIVATE __ANDROID__ _GNU_SOURCE)
endif()
# Every C file's static variables in the sections nvn_direct_reset returns to their initial values:
# on ELF the linker collects them (nvn_direct.ld, in every binary that links the library), on COFF
# the compiler (nvn_direct_state.h; MSVC's form below). The PS5's link has a layout of its own
# (ps5-pie.ld), whose .data and .bss take the library's sections before nvn_direct.ld's statements
# see them (lld matches an INSERT script's sections after the main script's): there the compiler
# names the sections too (nvn_direct_state.h), and the linker bounds them itself (__start_ / __stop_)
if (NOT WIN32 AND NOT PS5_NATIVE)
    target_link_options(nvn_direct INTERFACE "LINKER:-T,${CMAKE_CURRENT_SOURCE_DIR}/nvn_direct.ld")
    set_property(TARGET nvn_direct APPEND PROPERTY INTERFACE_LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/nvn_direct.ld)
endif()
if (PS5_NATIVE)
    # What the code declares weak and nothing defines here (vka.h's host hooks: vka_upload_hook,
    # vka_upload_claim, vka_astc_transcode; plat_ps5.c's bounds of a table without entries) is
    # null, as in a Linux executable. lld 21 makes such symbols dynamic imports of a position-
    # independent executable unless told otherwise, and the console's modules export none of
    # them (the packaging refuses the image). Older lld versions leave them out already
    # (tools/link-headless-native.sh, --no-dynamic-linker) and only warn about the word.
    target_link_options(nvn_direct INTERFACE "LINKER:-z,nodynamic-undefined-weak")
endif()
if (NOT WIN32)
    # LTO objects reach the linker as its own partitions, not as members of libnvn_direct.a, so
    # nvn_direct.ld would collect nothing (ENABLE_LTO)
    target_compile_options(nvn_direct PRIVATE -fno-lto)
endif()
if (NOT MSVC)
    target_compile_options(nvn_direct PRIVATE $<$<COMPILE_LANGUAGE:C>:-include ${CMAKE_CURRENT_SOURCE_DIR}/nvn_direct_state.h>)
endif()
# Upstream's code is kept as it is: its warnings are not Lichii's to fix.
target_compile_options(nvn_direct PRIVATE -w)
target_compile_definitions(nvn_direct INTERFACE LICHII_NVN_DIRECT)
# The shading-rate attachment's shader (vka_draw.c)
add_dependencies(nvn_direct host_shaders)
target_link_libraries(nvn_direct PUBLIC Vulkan::Headers PRIVATE common zstd::zstd ZLIB::ZLIB)
if (MSVC)
    # clang-cl knows GNU C only as gnu17 (its /std:c17 has no typeof), and the POSIX additions to the C
    # library's headers (shim/win32/posix.h) come ahead of every file
    target_compile_options(nvn_direct PRIVATE $<$<COMPILE_LANGUAGE:C>:/clang:-std=gnu17>
        $<$<COMPILE_LANGUAGE:C>:/FI${CMAKE_CURRENT_SOURCE_DIR}/bananative/shim/win32/posix.h>
        $<$<COMPILE_LANGUAGE:C>:/FI${CMAKE_CURRENT_SOURCE_DIR}/nvn_direct_state.h>)
    target_compile_definitions(nvn_direct PRIVATE _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
    target_link_libraries(nvn_direct PRIVATE synchronization)
else()
    set_target_properties(nvn_direct PROPERTIES C_STANDARD 17 C_EXTENSIONS ON)
    target_link_libraries(nvn_direct PRIVATE Threads::Threads ${CMAKE_DL_LIBS} m)
endif()
