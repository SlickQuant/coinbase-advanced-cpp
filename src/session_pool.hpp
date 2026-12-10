// SPDX-License-Identifier: MIT
// Copyright (c) 2025-2026 Slick Quant
// https://github.com/SlickQuant/slick-socket

#pragma once

// Internal - the REST transport. Every request of both clients goes out through a session_pool:
// keep-alive slick-net HttpSessions to one origin, claimed lock-free.

#include <coinbase/connection.hpp>
#include <slick/net/http.hpp>
#include <boost/asio/awaitable.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace slick::net {
class HttpSession;
}

namespace coinbase::detail {

using Http = slick::net::Http;
using http_headers = std::vector<std::pair<std::string, std::string>>;

enum class http_method { get, post, put, del };

constexpr std::string_view method_name(http_method method) noexcept {
    switch (method) {
        case http_method::post: return "POST";
        case http_method::put:  return "PUT";
        case http_method::del:  return "DELETE";
        case http_method::get:  break;
    }
    return "GET";
}

// A request ready to go on the wire. An empty url marks one the builder refused to make (bad
// arguments); the drivers turn that into the fallback result without touching the network.
struct request {
    http_method method = http_method::get;
    std::string url;
    std::string body;
    http_headers headers;
};

// Keep-alive sessions to the origin of one base URL. A request claims an idle session by setting
// its bit in one atomic mask (a CAS, no lock) and has it to itself until the lease releases it.
// When every session is busy the request goes out on a one-off session instead of waiting.
class session_pool {
public:
    // Never throws for a bad URL: the refusal is logged once here and every request then fails with
    // it, as the clients have always reported an unusable endpoint.
    session_pool(std::string_view base_url, const connection_policy &policy);
    ~session_pool();
    session_pool(const session_pool &) = delete;
    session_pool& operator=(const session_pool &) = delete;

    // Throws std::invalid_argument on a zero request_timeout_ms.
    static std::shared_ptr<session_pool> make(std::string_view base_url, const connection_policy &policy);

    const std::string& origin() const noexcept { return origin_; }
    // Why no request can be sent, empty when they can.
    const std::string& refused() const noexcept { return refused_; }

    // Sends req, whose url must start with origin(), within request_timeout_ms from the call. A GET
    // that got no response before that deadline is sent once more at once - most likely its
    // connection was closed while idle. Anything else may have reached Coinbase (an order, say), so
    // it is never resent. Consumes req.body and req.headers.
    static Http::Response send(const std::shared_ptr<session_pool> &pool, request &req);
    // Same, suspending the caller instead of blocking. The caller must keep req alive until done.
    static boost::asio::awaitable<Http::Response> co_send(std::shared_ptr<session_pool> pool, request &req);

private:
    using clock = std::chrono::steady_clock;
    struct slot;
    class lease;

    static lease acquire(const std::shared_ptr<session_pool> &pool, std::string &refused);
    static lease try_acquire(const std::shared_ptr<session_pool> &pool);
    std::shared_ptr<slick::net::HttpSession> try_open(std::string &refused) const;
    void renew_if_stale(slot &s);
    void release(uint32_t index) noexcept;

    static Http::Response request_once(const std::shared_ptr<session_pool> &pool, clock::time_point deadline,
                                       std::string method, std::string target, std::string body,
                                       http_headers headers);
    static boost::asio::awaitable<Http::Response> co_request_once(std::shared_ptr<session_pool> pool,
                                                                  clock::time_point deadline, std::string method,
                                                                  std::string target, std::string body,
                                                                  http_headers headers);

    std::string origin_;        // scheme://host[:port]
    std::string refused_;
    uint64_t idle_refresh_ns_;
    uint32_t timeout_ms_;
    uint32_t size_;
    uint64_t all_mask_;
    std::unique_ptr<slot[]> slots_;
    std::atomic<uint64_t> busy_{0};
};

}   // end namespace coinbase::detail
