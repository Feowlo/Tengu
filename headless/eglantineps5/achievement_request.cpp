// SPDX-License-Identifier: GPL-3.0-or-later
#include "achievement_request.h"

#include <ctime>
#include <pthread.h>
#include <sched.h>
#include <utility>

#include "../app_signature.h"
#include "app_secret.h"
#include "remote/http.h"

namespace Eden {
static_assert(Achievements::Sharing::kCanSend == (sizeof(EDEN_APP_SECRET) > 1));

static Achievements::Sharing::Answer Once(const AchievementRequest& how, const std::string& url, const std::string* post, const std::atomic<bool>& stop) {
    struct Transfer {
        std::string body;
        std::size_t most;
        const std::atomic<bool>* stop;
    } transfer{{}, how.most, &stop};
    remote_http_request request{};
    request.url = url.c_str();
    request.timeout_ms = how.timeout_ms;
    request.https_only = 1;
    request.no_redirect = how.no_redirect ? 1 : 0;
    if (post) {
        request.method = "POST";
        request.body = post->data();
        request.body_size = post->size();
        request.content_type = how.content_type;
    }
    if (!how.authorization.empty()) request.authorization = how.authorization.c_str();
    request.user = &transfer;
    request.sink = [](void* user, const void* data, size_t size) -> int {
        auto* self = static_cast<Transfer*>(user);
        if (self->body.size() + size > self->most) return 0;
        self->body.append(static_cast<const char*>(data), size);
        return 1;
    };
    request.stop = [](void* user) -> int { return static_cast<Transfer*>(user)->stop->load() ? 1 : 0; };
    remote_http_result result{};
    if (remote_http_run(&request, &result) != 0) return {0, result.retry_after, {}};
    return {result.status, result.retry_after, std::move(transfer.body)};
}

Achievements::Sharing::Answer Ask(const AchievementRequest& how, const std::string& url, const std::string* post, const std::atomic<bool>& stop) {
    if (!post || !AppSignature::Wanted(url)) return Once(how, url, post, stop);
    if (!Achievements::Sharing::kCanSend) return {}; // (nobody asks: Client::can_send)
    return AppSignature::Send(EDEN_APP_SECRET, url, *post, std::time(nullptr), [&](std::string authorization) {
        AchievementRequest with = how;
        with.authorization = std::move(authorization);
        return Once(with, url, post, stop);
    });
}

void RunBelowAll() {
#if defined(PS5_NATIVE)
    int policy = 0;
    sched_param param{};
    if (pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
        param.sched_priority = 767;
        pthread_setschedparam(pthread_self(), policy, &param);
    }
#endif
}

} // namespace Eden
