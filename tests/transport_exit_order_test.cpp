// SPDX-License-Identifier: MIT
// Copyright (c) 2025-2026 Slick Quant
// https://github.com/SlickQuant/slick-socket

// Process-level check of the REST transport at exit. Another HttpSession starts slick-net first, and
// a request is still in flight when main() returns, so slick-net delivers its callback after the
// transport's own thread has stopped. The process must exit cleanly; a crash fails the test.

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include <slick/net/http_session.hpp>
#include "http_test_server.hpp"
#include "session_pool.hpp"

namespace {

using namespace std::chrono_literals;
using coinbase::tests::http_test_server;

// Answers the first request at once and holds the rest. Built after slick-net's runtime and before
// the transport's thread, it is torn down between the two: it then answers the held request, and
// slick-net hands that reply to a transport that has already stopped.
struct reply_at_exit {
    std::atomic<bool> release{false};
    std::atomic<int> answered{0};
    http_test_server server{[this](const http_test_server::request &) {
        if (answered++ > 0) {
            while (!release.load()) {
                std::this_thread::sleep_for(1ms);
            }
        }
        return http_test_server::reply{};
    }};

    static reply_at_exit& instance() {
        static reply_at_exit value;
        return value;
    }

    ~reply_at_exit() {
        release = true;
        std::this_thread::sleep_for(500ms);    // slick-net receives the reply and delivers it meanwhile
    }
};

coinbase::detail::request order(const std::string &url) {
    return {coinbase::detail::http_method::post, url + "/api/v3/brokerage/orders", "{}", {}};
}

}   // namespace

int main() {
    using coinbase::detail::session_pool;

    slick::net::HttpSession other("http://127.0.0.1:1");    // starts slick-net's runtime
    auto &exit_reply = reply_at_exit::instance();
    const auto url = exit_reply.server.base_url();
    auto pool = session_pool::make(url, {.keep_alive_connections = 1});

    // One full exchange first, so no code runs for the first time, making a static, while the process
    // exits: on MSVC that deadlocks on the CRT's exit lock.
    auto warm_up = order(url);
    if (!session_pool::send(pool, warm_up).is_ok()) {
        return 2;
    }

    // Held by the server until exit. This thread would wait out the 30 s timeout; the process ends first.
    std::thread([pool, url] {
        auto held = order(url);
        session_pool::send(pool, held);
    }).detach();
    while (exit_reply.server.requests().size() < 2) {
        std::this_thread::sleep_for(1ms);
    }
    return 0;
}
