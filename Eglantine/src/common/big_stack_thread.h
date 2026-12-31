// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <thread>

#if !defined(_WIN32)
#include <pthread.h>
#endif

namespace Common {

/// (EglantinePS5, boot time) Starts fn on a detached thread whose stack is at least stack_bytes: the
/// PS5's default thread stack is small (dma_pusher.cpp, update_notice.cpp), too small for a driver's
/// shader compiler. Returns false, without running fn, when no thread could start (the caller then
/// does the work itself). fn must not throw; callers wait for the work through their own future,
/// fulfilled as fn's last step (the thread touches nothing of theirs after that).
inline bool StartDetachedThread(std::function<void()> fn, std::size_t stack_bytes = std::size_t{2} << 20) {
#if defined(_WIN32)
    (void)stack_bytes;
    try {
        std::thread(std::move(fn)).detach();
        return true;
    } catch (...) {
        return false;
    }
#else
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0) {
        return false;
    }
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attributes, stack_bytes);
    auto job = std::make_unique<std::function<void()>>(std::move(fn));
    void* (*const entry)(void*) = [](void* arg) -> void* {
        const std::unique_ptr<std::function<void()>> own{static_cast<std::function<void()>*>(arg)};
        (*own)();
        return nullptr;
    };
    pthread_t thread;
    const int result = pthread_create(&thread, &attributes, entry, job.get());
    pthread_attr_destroy(&attributes);
    if (result != 0) {
        return false;
    }
    job.release(); // (the thread's now)
    return true;
#endif
}

} // namespace Common
