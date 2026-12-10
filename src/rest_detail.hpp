// SPDX-License-Identifier: MIT
// Copyright (c) 2025-2026 Slick Quant
// https://github.com/SlickQuant/slick-socket

#pragma once

// Internal - one definition per REST endpoint, shared by the blocking CoinbaseRestClient and the
// coroutine-based CoinbaseAwaitableRestClient.
//
// Every endpoint is split into halves that perform no I/O: a request builder (url, JWT uri, body)
// and a response parser. The only thing each client adds is the transport - session_pool::send()
// for the blocking client, a co_await-ed session_pool::co_send() for the awaitable one, both on the
// client's keep-alive sessions - so a URL, a signature, a request body or a parse is never written
// twice, and the awaitable client never has to reach for a blocking call to reuse the synchronous one.

#include <coinbase/auth.hpp>
#include <coinbase/rest.hpp>
#include <coinbase/utils.hpp>
#include <nlohmann/json.hpp>
#include <slick/net/logging.hpp>
#include <boost/asio/awaitable.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "session_pool.hpp"

using json = nlohmann::json;

namespace coinbase::detail {

using pool_ptr = std::shared_ptr<session_pool>;

// `path` must not carry the query string - Coinbase signs the JWT over the path alone.
inline request signed_request(http_method method, std::string_view base_url, std::string_view domain,
                              std::string_view path, std::string_view query = {}, std::string body = {}) {
    request req{method, std::format("{}{}{}", base_url, path, query), std::move(body), {}};
    req.headers.emplace_back("Authorization",
        "Bearer " + generate_coinbase_jwt(std::format("{} {}{}", method_name(method), domain, path).c_str()));
    if (!req.body.empty()) {
        req.headers.emplace_back("Content-Type", "application/json");
    }
    return req;
}

inline request public_request(http_method method, std::string_view base_url, std::string_view path,
                              std::string_view query = {}) {
    return request{method, std::format("{}{}{}", base_url, path, query), {}, {}};
}

// The host (and any path) of base_url, as Coinbase expects it in a JWT uri claim.
inline std::string extract_domain(std::string_view base_url) {
    auto pos = base_url.find("://");
    if (pos == std::string_view::npos) {
        return std::string(base_url);
    }
    return std::string(base_url.substr(pos + 3));
}

// What to report for a failed request: why no response arrived, else the error body, else the
// status reason.
inline std::string_view error_text(const Http::Response &res) noexcept {
    if (!res.transport_error.empty()) {
        return res.transport_error;
    }
    if (!res.result_text.empty()) {
        return res.result_text;
    }
    return res.reason;
}

// Fetches and caches base_url's products through pool, once per endpoint. See
// CoinbaseRestClient::initialize_products().
bool initialize_products(const pool_ptr &pool, std::string_view base_url);

// ---------------------------------------------------------------------------
// Drivers
// ---------------------------------------------------------------------------
//
// Every driver takes the client's session pool first and its endpoint BY VALUE, and each
// run_async() overload is the only coroutine on the path. A C++20 coroutine copies its arguments into the frame the moment it is called, but it
// does not run a line of its body until it is first resumed, and an asio::awaitable is lazy - it is
// resumed by the co_await, or by the io_context after a co_spawn, which can be long after the call
// that produced it. Anything the body only reads once it starts must therefore be owned by the
// frame, not borrowed from the caller. Taking the endpoint by value moves the fully built, owned
// request in at call time, so the clients can build requests eagerly from borrowed string_views,
// temporaries and default arguments, and hand back an awaitable that outlives all of them. The
// pool is taken by value for the same reason: the awaitable keeps it alive after the client is
// gone or has replaced it.

// An endpoint whose successful response is one JSON document parsed into T. A failed request is
// logged and yields `fallback`, matching how the clients have always reported REST errors.
template <typename T>
struct endpoint {
    request req;
    const char *op = "";
    T (*parse)(const json &) = nullptr;
    T fallback = T{};
};

// An endpoint that reports nothing but the HTTP status; the body is never parsed.
struct status_endpoint {
    request req;
    const char *op = "";
};

// A cursor-paginated endpoint: pages are fetched until the server stops handing back a cursor.
// Every page is signed from this snapshot, so the url and the domain are owned copies rather than
// views into the client: a paginated awaitable keeps re-signing long after the call that built it,
// by which point the client may have been moved, re-pointed with set_base_url() or destroyed.
// `path` is always a string literal, and `Params` owns its strings, so the whole struct is
// self-contained. See run_async() below.
template <typename T, typename Params>
struct paged_endpoint {
    using item_type = T;

    std::string base_url;
    std::string domain;
    std::string_view path;
    const char *items_field = "";
    const char *op = "";
    bool stop_without_has_next = true;
    Params params{};

    request page(std::string_view cursor) const {
        Params paged = params;
        if (!cursor.empty()) {
            paged.cursor = std::string(cursor);
        }
        return signed_request(http_method::get, base_url, domain, path, paged());
    }
};

// Appends one page of items and reports whether another page is worth fetching.
template <typename T, typename Ep>
bool append_page(std::vector<T> &items, json &j, const Ep &ep, std::string &cursor) {
    auto page = j.find(ep.items_field);
    if (page != j.end() && page->is_array()) {
        items.insert(items.end(), std::make_move_iterator(page->begin()), std::make_move_iterator(page->end()));
    }
    if (ep.stop_without_has_next && !(j.contains("has_next") && j["has_next"].get<bool>())) {
        return false;
    }
    auto next = j.find("cursor");
    if (next == j.end() || !next->is_string()) {
        return false;
    }
    auto value = next->get<std::string_view>();
    if (value.empty()) {
        return false;
    }
    cursor.assign(value);
    return true;
}

template <typename T>
T run(const pool_ptr &pool, endpoint<T> ep) {
    if (ep.req.url.empty()) {
        return std::move(ep.fallback);
    }
    try {
        auto res = session_pool::send(pool, ep.req);
        if (res.is_ok()) {
            return ep.parse(json::parse(res.result_text));
        }
        LOG_ERROR("{} failed. url: {}, error: {}", ep.op, ep.req.url, error_text(res));
    }
    catch (const std::exception &e) {
        LOG_ERROR("{} failed. url: {}, error: {}", ep.op, ep.req.url, e.what());
    }
    return std::move(ep.fallback);
}

template <typename T>
boost::asio::awaitable<T> run_async(pool_ptr pool, endpoint<T> ep) {
    if (!ep.req.url.empty()) {
        try {
            auto res = co_await session_pool::co_send(pool, ep.req);
            if (res.is_ok()) {
                co_return ep.parse(json::parse(res.result_text));
            }
            LOG_ERROR("{} failed. url: {}, error: {}", ep.op, ep.req.url, error_text(res));
        }
        catch (const std::exception &e) {
            LOG_ERROR("{} failed. url: {}, error: {}", ep.op, ep.req.url, e.what());
        }
    }
    co_return std::move(ep.fallback);
}

inline bool run(const pool_ptr &pool, status_endpoint ep) {
    try {
        auto res = session_pool::send(pool, ep.req);
        if (res.is_ok()) {
            return true;
        }
        LOG_ERROR("{} failed. url: {}, error: {}", ep.op, ep.req.url, error_text(res));
    }
    catch (const std::exception &e) {
        LOG_ERROR("{} failed. url: {}, error: {}", ep.op, ep.req.url, e.what());
    }
    return false;
}

inline boost::asio::awaitable<bool> run_async(pool_ptr pool, status_endpoint ep) {
    try {
        auto res = co_await session_pool::co_send(pool, ep.req);
        if (res.is_ok()) {
            co_return true;
        }
        LOG_ERROR("{} failed. url: {}, error: {}", ep.op, ep.req.url, error_text(res));
    }
    catch (const std::exception &e) {
        LOG_ERROR("{} failed. url: {}, error: {}", ep.op, ep.req.url, e.what());
    }
    co_return false;
}

template <typename T, typename Params>
std::vector<T> run(const pool_ptr &pool, paged_endpoint<T, Params> ep) {
    std::vector<T> items;
    std::string cursor;
    for (;;) {
        auto req = ep.page(cursor);
        try {
            auto res = session_pool::send(pool, req);
            if (!res.is_ok()) {
                LOG_ERROR("{} failed. url: {}, error: {}", ep.op, req.url, error_text(res));
                break;
            }
            auto j = json::parse(res.result_text);
            if (!append_page(items, j, ep, cursor)) {
                break;
            }
        }
        catch (const std::exception &e) {
            LOG_ERROR("{} failed. url: {}, error: {}", ep.op, req.url, e.what());
            break;
        }
    }
    return items;
}

template <typename T, typename Params>
boost::asio::awaitable<std::vector<T>> run_async(pool_ptr pool, paged_endpoint<T, Params> ep) {
    std::vector<T> items;
    std::string cursor;
    for (;;) {
        auto req = ep.page(cursor);
        try {
            auto res = co_await session_pool::co_send(pool, req);
            if (!res.is_ok()) {
                LOG_ERROR("{} failed. url: {}, error: {}", ep.op, req.url, error_text(res));
                break;
            }
            auto j = json::parse(res.result_text);
            if (!append_page(items, j, ep, cursor)) {
                break;
            }
        }
        catch (const std::exception &e) {
            LOG_ERROR("{} failed. url: {}, error: {}", ep.op, req.url, e.what());
            break;
        }
    }
    co_return items;
}

}   // end namespace coinbase::detail
