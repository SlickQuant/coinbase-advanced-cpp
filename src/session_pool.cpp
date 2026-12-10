// SPDX-License-Identifier: MIT
// Copyright (c) 2025-2026 Slick Quant
// https://github.com/SlickQuant/slick-socket

#include "session_pool.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <future>
#include <optional>
#include <stdexcept>
#include <thread>

#include <boost/asio/append.hpp>
#include <boost/asio/associated_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <slick/net/http_session.hpp>
#include <slick/net/logging.hpp>

namespace coinbase::detail {

namespace {

namespace asio = boost::asio;
using HttpSession = slick::net::HttpSession;
using clock = std::chrono::steady_clock;

constexpr const char *timed_out = "HTTP request timed out";    // HttpSession's own wording

// The busy mask is one 64-bit word.
constexpr uint32_t max_pool_size = 64;

uint64_t steady_now_ns() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// The scheme://host[:port] part of `scheme://host[:port][/path]`. False when there is no host, or
// a query or fragment that cannot sit in front of a request path.
bool split_origin(std::string_view url, std::string &origin) {
    if (url.find_first_of("?#") != std::string_view::npos) {
        return false;
    }
    const size_t scheme_end = url.find("://");
    const size_t host_begin = scheme_end == std::string_view::npos ? 0 : scheme_end + 3;
    const size_t host_end = std::min(url.find('/', host_begin), url.size());
    if (host_end == host_begin) {
        return false;
    }
    origin.assign(url.substr(0, host_end));
    return true;
}

// HttpSession sets transport_error, leaving the status 0, exactly when no response arrived. A GET
// is then resent if its deadline has not passed.
bool resend(const Http::Response &response, clock::time_point deadline) noexcept {
    return !response.transport_error.empty() && clock::now() < deadline;
}

// The response for a request that got none.
Http::Response no_response(std::string why) {
    Http::Response response;
    response.transport_error = std::move(why);
    return response;
}

// The transport's own thread. Response callbacks and request deadlines run here, so neither waits on
// a caller: not on a busy event loop, nor on a thread blocked in a call. Nothing else runs here.
//
// Exit order: it starts on first use, always with an HttpSession in hand, so after slick-net's runtime
// whoever made the first session. It therefore stops first, and its handlers, which close sessions,
// never run once slick-net's runtime is gone. Its io_context outlives both: slick-net may still deliver
// a callback after this thread has stopped, which is queued and dropped with the process.
class transport_runtime {
public:
    static asio::io_context::executor_type executor() {
        static transport_runtime runtime;
        return runtime.io_.get_executor();
    }

    ~transport_runtime() {
        work_.reset();
        io_.stop();
        thread_.join();
    }

private:
    asio::io_context &io_ = *new asio::io_context(1);     // never destroyed, see above
    asio::executor_work_guard<asio::io_context::executor_type> work_{io_.get_executor()};
    std::thread thread_{[this] { io_.run(); }};
};

// A response counts only if it came before the deadline.
std::optional<Http::Response> in_time(Http::Response response, clock::time_point deadline) {
    if (clock::now() < deadline) {
        return response;
    }
    return std::nullopt;
}

// HttpSession gives connecting and the exchange each the full timeout, so a slow TLS handshake then a
// slow response could take twice as long. The two waits below hold a request to one deadline.

// The session's response, or nothing if none came by the deadline. The caller's thread keeps the
// deadline itself.
std::optional<Http::Response> request_by(HttpSession &session, clock::time_point deadline, std::string method,
                                         std::string target, std::string body, http_headers headers) {
    auto reply = std::make_shared<std::promise<std::optional<Http::Response>>>();
    auto future = reply->get_future();
    session.async_request(std::move(method), std::move(target), std::move(body), std::move(headers),
                          [reply, deadline](Http::Response response) {
                              reply->set_value(in_time(std::move(response), deadline));
                          },
                          transport_runtime::executor());
    if (future.wait_until(deadline) != std::future_status::ready) {
        return std::nullopt;
    }
    return future.get();
}

// A request's deadline timer and response callback, the first of which completes the caller. Both
// run on the transport thread, so they never race and need no lock.
template <typename Handler>
struct pending_reply {
    Handler handler;
    std::shared_ptr<HttpSession> session;   // alive until the deadline has closed it, whatever the caller does
    clock::time_point deadline;
    asio::steady_timer timer;
    bool settled = false;

    pending_reply(Handler h, std::shared_ptr<HttpSession> s, clock::time_point d)
        : handler(std::move(h)), session(std::move(s)), deadline(d), timer(transport_runtime::executor(), d) {}

    void settle(std::optional<Http::Response> reply) {
        settled = true;
        timer.cancel();
        if (!reply) {
            session->close();   // ends the request at its deadline, however busy the caller is
        }
        const auto executor = asio::get_associated_executor(handler);
        asio::post(executor, asio::append(std::move(handler), std::move(reply)));
    }
};

asio::awaitable<std::optional<Http::Response>> co_request_by(std::shared_ptr<HttpSession> session,
                                                             clock::time_point deadline, std::string method,
                                                             std::string target, std::string body,
                                                             http_headers headers) {
    return asio::async_initiate<decltype(asio::use_awaitable), void(std::optional<Http::Response>)>(
        [deadline](auto handler, std::shared_ptr<HttpSession> session, std::string method, std::string target,
                   std::string body, http_headers headers) {
            auto state = std::make_shared<pending_reply<decltype(handler)>>(std::move(handler), session, deadline);
            // Armed on the transport thread ahead of the response, which is queued there after it.
            asio::post(transport_runtime::executor(), [state] {
                if (!state->settled) {
                    state->timer.async_wait([state](const boost::system::error_code &ec) {
                        if (!ec && !state->settled) {
                            state->settle(std::nullopt);
                        }
                    });
                }
            });
            session->async_request(std::move(method), std::move(target), std::move(body), std::move(headers),
                                   [state](Http::Response response) {
                                       if (!state->settled) {
                                           state->settle(in_time(std::move(response), state->deadline));
                                       }
                                   },
                                   transport_runtime::executor());
        },
        asio::use_awaitable, std::move(session), std::move(method), std::move(target), std::move(body),
        std::move(headers));
}

}   // namespace

struct session_pool::slot {
    std::shared_ptr<HttpSession> session;
    uint64_t last_used_ns = 0;      // 0 until a request on this session returns
    bool closed = false;            // closed at a request deadline, so replaced before its next use
};

// Holds a claimed slot, and the pool with it, until destroyed. Or a session for one request only.
class session_pool::lease {
public:
    lease() noexcept = default;
    lease(std::shared_ptr<session_pool> pool, uint32_t index) noexcept
        : pool_(std::move(pool)), index_(index) {}
    explicit lease(std::shared_ptr<HttpSession> own) noexcept : own_(std::move(own)) {}
    lease(lease &&other) noexcept = default;
    lease& operator=(lease &&) = delete;
    ~lease() {
        if (pool_) {
            pool_->release(index_);
        }
    }

    explicit operator bool() const noexcept { return pool_ || own_; }
    const std::shared_ptr<HttpSession>& session() const noexcept {
        return own_ ? own_ : pool_->slots_[index_].session;
    }

    // The response, or a timeout when none came by the deadline. Closing the session then ends the
    // request still on it, so nothing more is sent or read for it.
    Http::Response finish(std::optional<Http::Response> reply) {
        if (reply) {
            return std::move(*reply);
        }
        session()->close();
        if (pool_) {
            pool_->slots_[index_].closed = true;
        }
        return no_response(timed_out);
    }

private:
    std::shared_ptr<session_pool> pool_;
    uint32_t index_ = 0;
    std::shared_ptr<HttpSession> own_;
};

session_pool::session_pool(std::string_view base_url, const connection_policy &policy)
    : idle_refresh_ns_(static_cast<uint64_t>(policy.idle_refresh_ms) * 1'000'000ull)
    , timeout_ms_(policy.request_timeout_ms)
    , size_(std::min(policy.keep_alive_connections, max_pool_size))
    , all_mask_(size_ == 64 ? ~0ull : (1ull << size_) - 1)
{
    if (!split_origin(base_url, origin_)) {
        refused_ = "base URL must be scheme://host[:port][/path] with no query or fragment";
    }
    else {
        // Built now rather than on first use: the first session starts slick-net's I/O runtime, a
        // function-local static, which then outlives the owning client even when that client is a
        // static itself. With no pooled sessions, a throwaway one still lets HttpSession refuse the
        // origin here, once, rather than on every request.
        auto first = try_open(refused_);
        if (first && size_ > 0) {
            slots_ = std::make_unique<slot[]>(size_);
            slots_[0].session = std::move(first);
            for (uint32_t i = 1; i < size_; ++i) {
                slots_[i].session = try_open(refused_);
            }
        }
    }
    if (!refused_.empty()) {
        LOG_ERROR("coinbase REST client cannot send requests to {}: {}", base_url, refused_);
        size_ = 0;
        all_mask_ = 0;
        slots_.reset();
    }
}

session_pool::~session_pool() = default;

std::shared_ptr<session_pool> session_pool::make(std::string_view base_url, const connection_policy &policy) {
    if (policy.request_timeout_ms == 0) {
        throw std::invalid_argument("coinbase connection_policy::request_timeout_ms must be positive");
    }
    return std::make_shared<session_pool>(base_url, policy);
}

std::shared_ptr<HttpSession> session_pool::try_open(std::string &refused) const {
    try {
        HttpSession::Options options;
        options.timeout = std::chrono::milliseconds(timeout_ms_);
        return std::make_shared<HttpSession>(origin_, std::move(options));
    }
    catch (const std::exception &e) {
        refused = e.what();
        return nullptr;
    }
}

session_pool::lease session_pool::try_acquire(const std::shared_ptr<session_pool> &pool) {
    session_pool &p = *pool;
    uint64_t busy = p.busy_.load(std::memory_order_relaxed);
    for (;;) {
        const uint64_t idle = ~busy & p.all_mask_;
        if (idle == 0) {
            return {};
        }
        // Lowest first: slot 0 takes most of the traffic, so it is the likeliest to be warm.
        const uint64_t bit = idle & (~idle + 1);
        if (p.busy_.compare_exchange_weak(busy, busy | bit, std::memory_order_acquire,
                                          std::memory_order_relaxed)) {
            const auto index = static_cast<uint32_t>(std::countr_zero(bit));
            lease claimed(pool, index);
            p.renew_if_stale(p.slots_[index]);
            return claimed;
        }
    }
}

session_pool::lease session_pool::acquire(const std::shared_ptr<session_pool> &pool, std::string &refused) {
    if (auto pooled = try_acquire(pool)) {
        return pooled;
    }
    // Keep-alive is off or every pooled session is busy: a session for this request only, so a
    // failure is reported exactly as on a pooled one.
    if (auto own = pool->try_open(refused)) {
        return lease(std::move(own));
    }
    return {};
}

// Replaces a session closed at a deadline, or one idle past the refresh time: the server may have
// closed an idle connection without the session noticing, and a request sent on it would fail with
// nothing to say whether it got through. If a new session is refused, the old one stays, and an
// idle one reconnects after a failure.
void session_pool::renew_if_stale(slot &s) {
    if (!s.closed && (idle_refresh_ns_ == 0 || s.last_used_ns == 0 ||
                      steady_now_ns() - s.last_used_ns < idle_refresh_ns_)) {
        return;
    }
    std::string refused;
    if (auto fresh = try_open(refused)) {
        s.session = std::move(fresh);   // the old one closes its connection on destruction
        s.last_used_ns = 0;
        s.closed = false;
    }
    else {
        LOG_WARN("coinbase REST client kept {} connection to {}: {}", s.closed ? "a closed" : "an idle", origin_,
                 refused);
    }
}

void session_pool::release(uint32_t index) noexcept {
    slots_[index].last_used_ns = steady_now_ns();
    busy_.fetch_and(~(1ull << index), std::memory_order_release);
}

Http::Response session_pool::request_once(const std::shared_ptr<session_pool> &pool, clock::time_point deadline,
                                          std::string method, std::string target, std::string body,
                                          http_headers headers) {
    std::string refused;
    auto lease = acquire(pool, refused);
    if (!lease) {
        return no_response(std::move(refused));
    }
    return lease.finish(request_by(*lease.session(), deadline, std::move(method), std::move(target), std::move(body),
                                   std::move(headers)));
}

boost::asio::awaitable<Http::Response> session_pool::co_request_once(std::shared_ptr<session_pool> pool,
                                                                     clock::time_point deadline, std::string method,
                                                                     std::string target, std::string body,
                                                                     http_headers headers) {
    // The lease holds the pool across the suspension, so replacing a client's pool meanwhile is safe.
    std::string refused;
    auto lease = acquire(pool, refused);
    if (!lease) {
        co_return no_response(std::move(refused));
    }
    co_return lease.finish(co_await co_request_by(lease.session(), deadline, std::move(method), std::move(target),
                                                  std::move(body), std::move(headers)));
}

namespace {

// The request target for req, or a reason it cannot be sent.
bool to_target(const session_pool &pool, const request &req, std::string &target, std::string &why) {
    if (!pool.refused().empty()) {
        why = pool.refused();
        return false;
    }
    const std::string &origin = pool.origin();
    if (req.url.size() <= origin.size() || req.url.compare(0, origin.size(), origin) != 0) {
        why = "request URL " + req.url + " is not on " + origin;
        return false;
    }
    target.assign(req.url, origin.size());
    return true;
}

void log_resend(const request &req, const Http::Response &response) {
    LOG_WARN("{} {} got no response: {}. Resending", method_name(req.method), req.url, response.transport_error);
}

}   // namespace

Http::Response session_pool::send(const std::shared_ptr<session_pool> &pool, request &req) {
    std::string target;
    std::string why;
    if (!to_target(*pool, req, target, why)) {
        return no_response(std::move(why));
    }
    const auto deadline = clock::now() + std::chrono::milliseconds(pool->timeout_ms_);
    std::string method(method_name(req.method));
    if (req.method == http_method::get) {
        auto response = request_once(pool, deadline, method, target, {}, req.headers);
        if (!resend(response, deadline)) {
            return response;
        }
        log_resend(req, response);
    }
    return request_once(pool, deadline, std::move(method), std::move(target), std::move(req.body),
                        std::move(req.headers));
}

boost::asio::awaitable<Http::Response> session_pool::co_send(std::shared_ptr<session_pool> pool, request &req) {
    std::string target;
    std::string why;
    if (!to_target(*pool, req, target, why)) {
        co_return no_response(std::move(why));
    }
    const auto deadline = clock::now() + std::chrono::milliseconds(pool->timeout_ms_);
    std::string method(method_name(req.method));
    if (req.method == http_method::get) {
        auto response = co_await co_request_once(pool, deadline, method, target, {}, req.headers);
        if (!resend(response, deadline)) {
            co_return response;
        }
        log_resend(req, response);
    }
    co_return co_await co_request_once(std::move(pool), deadline, std::move(method), std::move(target),
                                       std::move(req.body), std::move(req.headers));
}

}   // end namespace coinbase::detail
