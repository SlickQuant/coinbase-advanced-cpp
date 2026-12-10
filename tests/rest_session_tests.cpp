// SPDX-License-Identifier: MIT
// Copyright (c) 2025-2026 Slick Quant
// https://github.com/SlickQuant/slick-socket

// Offline tests of the keep-alive REST transport, against a loopback server that answers like
// Coinbase for server time and the product catalogue.

#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <latch>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/use_future.hpp>

#include <coinbase/rest.hpp>
#include <coinbase/rest_awaitable.hpp>
#include <slick/net/http_session.hpp>
#include <slick/net/tls.hpp>
#include "http_test_server.hpp"
#include "rest_endpoints.hpp"
#include "session_pool.hpp"

namespace coinbase::tests {

namespace {

namespace asio = boost::asio;
using namespace std::chrono_literals;
using reply = http_test_server::reply;

constexpr std::string_view time_path = "/api/v3/brokerage/time";
constexpr uint64_t server_millis = 1765152000000ull;
constexpr auto slow_delay = 400ms;

constexpr const char *time_body =
    R"({"iso":"2026-12-08T00:00:00Z","epochSeconds":"1765152000","epochMillis":"1765152000000"})";
constexpr const char *products_body =
    R"({"products":[{"product_id":"BTC-USD","quote_increment":"0.01","base_increment":"0.00000001",)"
    R"("watched":false,"is_disabled":false,"new":false,"cancel_only":false,"limit_only":false,)"
    R"("post_only":false,"trading_disabled":false,"auction_mode":false,"view_only":false}],"num_products":1})";

// slick-net checks every peer against its shared TLS context, so it has to trust the loopback
// certificate before an HTTPS test connects.
void trust_loopback_certificate() {
    static const bool trusted = [] {
        slick::net::tls_context().add_certificate_authority(asio::buffer(test_certificate::loopback().cert_pem));
        return true;
    }();
    (void)trusted;
}

// A loopback Coinbase: server time and a one-product catalogue, so a client's product warm-up
// succeeds. The switches change how later requests are answered.
struct fake_coinbase {
    // Close the connection after each reply without announcing it, as a server does to a
    // keep-alive connection it timed out.
    std::atomic<bool> drop{false};
    // Delay for every reply but the product catalogue, so a client's warm-up is not slowed.
    std::atomic<int> reply_delay_ms{0};

    http_test_server server;

    explicit fake_coinbase(http_test_server::scheme served = http_test_server::scheme::http)
        : server([this](const http_test_server::request &req) { return answer(req); }, served) {
        if (served == http_test_server::scheme::https) {
            trust_loopback_certificate();
        }
    }

    std::string base_url() const { return server.base_url(); }

    size_t time_requests() const {
        const auto seen = server.requests();
        return static_cast<size_t>(std::count_if(seen.begin(), seen.end(),
            [](const http_test_server::request &r) { return r.target.ends_with(time_path); }));
    }

private:
    reply answer(const http_test_server::request &req) const {
        reply r;
        r.drop_after = drop.load();
        if (req.target.find("/market/products") != std::string::npos) {
            r.body = products_body;
            return r;
        }
        r.delay = std::chrono::milliseconds(reply_delay_ms.load());
        if (req.target.ends_with(time_path)) {
            r.body = time_body;
        }
        return r;
    }
};

// Drives an awaitable to completion on a private io_context and returns its result.
template <typename Awaitable>
auto run_awaitable(Awaitable &&awaitable) {
    asio::io_context io;
    auto future = asio::co_spawn(io, std::forward<Awaitable>(awaitable), asio::use_future);
    io.run();
    return future.get();
}

// A POST straight through the transport. Order endpoints need JWT credentials, so the no-resend
// rule for anything but a GET is tested here instead.
detail::request order_request(const std::string &base_url) {
    return {detail::http_method::post, base_url + "/api/v3/brokerage/orders", R"({"n":1})",
            {{"Content-Type", "application/json"}}};
}

detail::Http::Response post_order(const std::shared_ptr<detail::session_pool> &pool, const std::string &base_url) {
    auto req = order_request(base_url);
    return detail::session_pool::send(pool, req);
}

asio::awaitable<detail::Http::Response> co_post_order(std::shared_ptr<detail::session_pool> pool,
                                                      std::string base_url) {
    auto req = order_request(base_url);
    co_return co_await detail::session_pool::co_send(std::move(pool), req);
}

}   // namespace

TEST(RestSession, SequentialRequestsShareOneConnection) {
    fake_coinbase cb;
    CoinbaseRestClient client(cb.base_url());

    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(client.get_server_time(), server_millis);
    }
    // The product warm-up ran on the same connection.
    EXPECT_NE(CoinbaseRestClient::find_product(cb.base_url(), "BTC-USD"), nullptr);
    EXPECT_EQ(cb.server.connections(), 1u);
    EXPECT_EQ(cb.time_requests(), 3u);
}

TEST(RestSession, StaticProductWarmupSharesOneConnection) {
    fake_coinbase cb;
    // A path no other test uses, so the endpoint is not cached yet.
    const auto base_url = cb.base_url() + "/static-warmup";

    ASSERT_TRUE(CoinbaseRestClient::initialize_products(base_url));
    EXPECT_NE(CoinbaseRestClient::find_product(base_url, "BTC-USD"), nullptr);
    EXPECT_EQ(cb.server.requests().size(), 3u);     // spot, expiring and perpetual futures
    EXPECT_EQ(cb.server.connections(), 1u);
}

TEST(RestSession, BaseUrlPathPrefixReachesTheServer) {
    fake_coinbase cb;
    CoinbaseRestClient client(cb.base_url() + "/proxy");

    EXPECT_EQ(client.get_server_time(), server_millis);
    const auto seen = cb.server.requests();
    ASSERT_FALSE(seen.empty());
    for (const auto &req : seen) {
        EXPECT_TRUE(req.target.starts_with("/proxy/api/v3/brokerage/")) << req.target;
    }
    EXPECT_EQ(seen.back().target, "/proxy/api/v3/brokerage/time");
    EXPECT_EQ(cb.server.connections(), 1u);
}

TEST(RestSession, ZeroConnectionsOpensOnePerRequest) {
    fake_coinbase cb;
    CoinbaseRestClient client(cb.base_url());
    client.set_connection_policy({.keep_alive_connections = 0});
    const auto before = cb.server.connections();

    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(client.get_server_time(), server_millis);
    }
    EXPECT_EQ(cb.server.connections() - before, 3u);
}

// Requests never queue behind a busy connection: the overflow goes out on one-off connections, in
// parallel with the pooled ones.
TEST(RestSession, BusyPoolSendsTheOverflowOnOneOffConnections) {
    fake_coinbase cb;
    CoinbaseRestClient client(cb.base_url());
    client.set_connection_policy({.keep_alive_connections = 2});
    cb.reply_delay_ms = static_cast<int>(slow_delay.count());
    const auto before = cb.server.connections();

    constexpr int callers = 4;
    std::latch start(callers);
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < callers; ++i) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            if (client.get_server_time() != server_millis) {
                ++failures;
            }
        });
    }
    for (auto &t : threads) {
        t.join();
    }
    const auto elapsed = std::chrono::steady_clock::now() - begin;

    EXPECT_EQ(failures.load(), 0);
    // Queued two deep behind the pooled connections, they would take two delays.
    EXPECT_LT(elapsed, 2 * slow_delay);
    EXPECT_EQ(cb.server.connections() - before, static_cast<uint32_t>(callers));

    // The pooled connections stayed open and are reused.
    EXPECT_EQ(client.get_server_time(), server_millis);
    EXPECT_EQ(cb.server.connections() - before, static_cast<uint32_t>(callers));
}

// The server closes the connection after each reply. Past the refresh time the next order goes
// out on a new connection rather than the dead one, so it does not fail.
TEST(RestSession, IdleConnectionIsReplacedBeforeItsNextRequest) {
    fake_coinbase cb;
    cb.drop = true;
    auto pool = detail::session_pool::make(cb.base_url(), {.keep_alive_connections = 1, .idle_refresh_ms = 100});

    EXPECT_TRUE(post_order(pool, cb.base_url()).is_ok());
    std::this_thread::sleep_for(250ms);
    const auto res = post_order(pool, cb.base_url());

    EXPECT_TRUE(res.is_ok()) << res.transport_error;
    EXPECT_EQ(cb.server.connections(), 2u);
    EXPECT_EQ(cb.server.requests().size(), 2u);
}

// Without the refresh, an order sent on a connection the server already closed gets no response.
// It may have reached the server, so it must fail rather than go out twice.
TEST(RestSession, PostWithNoResponseFailsAndIsNotResent) {
    fake_coinbase cb;
    cb.drop = true;
    auto pool = detail::session_pool::make(cb.base_url(), {.keep_alive_connections = 1, .idle_refresh_ms = 0});

    EXPECT_TRUE(post_order(pool, cb.base_url()).is_ok());
    std::this_thread::sleep_for(100ms);     // let the close reach the client
    const auto res = post_order(pool, cb.base_url());

    EXPECT_FALSE(res.is_ok());
    EXPECT_EQ(res.result_code, 0u);
    EXPECT_FALSE(res.transport_error.empty());
    EXPECT_EQ(cb.server.connections(), 1u);
    EXPECT_EQ(cb.server.requests().size(), 1u);

    // The session reconnects for the next request.
    EXPECT_TRUE(post_order(pool, cb.base_url()).is_ok());
    EXPECT_EQ(cb.server.connections(), 2u);
}

// A GET is safe to resend, and the resend goes out at once.
TEST(RestSession, GetWithNoResponseIsResentAtOnce) {
    fake_coinbase cb;
    CoinbaseRestClient client(cb.base_url());
    client.set_connection_policy({.keep_alive_connections = 1, .idle_refresh_ms = 0});

    cb.drop = true;
    EXPECT_EQ(client.get_server_time(), server_millis);
    cb.drop = false;
    std::this_thread::sleep_for(100ms);     // let the close reach the client
    const auto before = cb.server.connections();

    EXPECT_EQ(client.get_server_time(), server_millis);
    EXPECT_EQ(cb.server.connections() - before, 1u);
    EXPECT_EQ(cb.time_requests(), 2u);
}

TEST(RestSession, AwaitableGetWithNoResponseIsResentAtOnce) {
    fake_coinbase cb;
    CoinbaseAwaitableRestClient client(cb.base_url());
    client.set_connection_policy({.keep_alive_connections = 1, .idle_refresh_ms = 0});

    cb.drop = true;
    EXPECT_EQ(run_awaitable(client.get_server_time()), server_millis);
    cb.drop = false;
    std::this_thread::sleep_for(100ms);

    EXPECT_EQ(run_awaitable(client.get_server_time()), server_millis);
    EXPECT_EQ(cb.time_requests(), 2u);
}

// HttpSession leaves the body empty when no response arrived, so an order failure is reported
// with the transport error instead of an empty message.
TEST(RestSession, OrderWithNoResponseReportsTheTransportError) {
    detail::Http::Response res;
    res.transport_error = "HTTP request timed out";

    const auto rsp = detail::parse_create_order(res, "cid-1");

    EXPECT_FALSE(rsp.success);
    EXPECT_NE(rsp.error_response.message.find("HTTP request timed out"), std::string::npos);
    EXPECT_NE(rsp.error_response.message.find("cid-1"), std::string::npos);
}

TEST(RestSession, RequestTimeoutApplies) {
    fake_coinbase cb;
    for (const uint32_t pooled : {1u, 0u}) {
        SCOPED_TRACE("pooled=" + std::to_string(pooled));
        CoinbaseRestClient client(cb.base_url());
        client.set_connection_policy({.keep_alive_connections = pooled, .request_timeout_ms = 200});
        cb.reply_delay_ms = 3000;
        const auto sent = cb.time_requests();

        const auto begin = std::chrono::steady_clock::now();
        EXPECT_EQ(client.get_server_time(), 0u);
        EXPECT_LT(std::chrono::steady_clock::now() - begin, 1000ms);
        // The timeout covers the whole call, so a GET that used it up is not resent.
        EXPECT_EQ(cb.time_requests() - sent, 1u);
        cb.reply_delay_ms = 0;
    }
}

// HttpSession times connecting and the exchange separately, each against the full timeout. A slow
// TLS handshake then a slow response, each within the timeout but not both, must still fail at the
// one deadline. The session closed there is replaced, so the next request succeeds.
TEST(RestSession, OneDeadlineCoversHandshakeAndResponse) {
    fake_coinbase cb(http_test_server::scheme::https);
    constexpr auto timeout = 500ms;
    constexpr auto step = 350ms;
    const auto expect_timeout = [&](auto &&send) {
        cb.server.set_handshake_delay(step);
        cb.reply_delay_ms = static_cast<int>(step.count());
        const auto begin = std::chrono::steady_clock::now();
        const detail::Http::Response res = send();
        const auto elapsed = std::chrono::steady_clock::now() - begin;
        EXPECT_EQ(res.transport_error, "HTTP request timed out");
        EXPECT_GE(elapsed, timeout - 50ms);
        EXPECT_LT(elapsed, 2 * step);
    };

    for (const uint32_t pooled : {1u, 0u}) {
        SCOPED_TRACE("pooled=" + std::to_string(pooled));
        auto pool = detail::session_pool::make(
            cb.base_url(), {.keep_alive_connections = pooled, .request_timeout_ms = static_cast<uint32_t>(timeout.count())});

        expect_timeout([&] { return post_order(pool, cb.base_url()); });
        expect_timeout([&] { return run_awaitable(co_post_order(pool, cb.base_url())); });

        cb.server.set_handshake_delay(0ms);
        cb.reply_delay_ms = 0;
        const auto res = post_order(pool, cb.base_url());
        EXPECT_TRUE(res.is_ok()) << res.transport_error;
    }
}

// The deadline runs on the transport's own thread. A caller whose event loop is busy past it gets a
// timeout, not the response that came after it, and the request is ended at the deadline. The slow
// handshake keeps HttpSession's own timeout, counted from the write, from firing first.
TEST(RestSession, AwaitableDeadlineHoldsWhileTheCallerIsBusy) {
    fake_coinbase cb(http_test_server::scheme::https);
    auto pool = detail::session_pool::make(cb.base_url(), {.keep_alive_connections = 1, .request_timeout_ms = 500});
    cb.server.set_handshake_delay(200ms);
    cb.reply_delay_ms = 400;

    asio::io_context io;
    auto reply = asio::co_spawn(io, co_post_order(pool, cb.base_url()), asio::use_future);
    // Runs right after the request goes out, and holds the loop until well past the reply.
    asio::post(io, [] { std::this_thread::sleep_for(1000ms); });
    io.run();

    const auto res = reply.get();
    EXPECT_EQ(res.transport_error, "HTTP request timed out");
    EXPECT_EQ(cb.server.requests().size(), 1u);
}

// A blocking call made on slick-net's callback thread, as from an HttpSession::async_request
// callback, gets its response at once: completions run on the transport's own thread.
TEST(RestSession, BlockingCallOnSlickNetCallbackThreadCompletes) {
    fake_coinbase cb;
    CoinbaseRestClient client(cb.base_url());
    client.set_connection_policy({.request_timeout_ms = 3000});
    slick::net::HttpSession other(cb.base_url());

    std::promise<uint64_t> inner;
    auto time = inner.get_future();
    const auto begin = std::chrono::steady_clock::now();
    other.async_request("GET", std::string(time_path), {}, {},
                        [&](slick::net::Http::Response) { inner.set_value(client.get_server_time()); });

    EXPECT_EQ(time.get(), server_millis);
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 1000ms);
}

TEST(RestSession, AwaitableRequestsShareOneConnection) {
    fake_coinbase cb;
    CoinbaseAwaitableRestClient client(cb.base_url());

    const auto both = run_awaitable([](const CoinbaseAwaitableRestClient &c) -> asio::awaitable<uint64_t> {
        const auto first = co_await c.get_server_time();
        const auto second = co_await c.get_server_time();
        co_return first == second ? first : 0;
    }(client));
    EXPECT_EQ(both, server_millis);
    EXPECT_EQ(cb.server.connections(), 1u);
}

// An awaitable owns the pool it was made with, so it still completes when its client has since
// replaced that pool, or is gone altogether.
TEST(RestSession, AwaitableOutlivesItsClientAndPool) {
    fake_coinbase cb;
    cb.reply_delay_ms = 100;

    auto client = std::make_unique<CoinbaseAwaitableRestClient>(cb.base_url());
    auto on_replaced_pool = client->get_server_time();
    client->set_connection_policy({.keep_alive_connections = 2});
    EXPECT_EQ(run_awaitable(std::move(on_replaced_pool)), server_millis);

    auto orphaned = client->get_server_time();
    client.reset();
    EXPECT_EQ(run_awaitable(std::move(orphaned)), server_millis);
}

TEST(RestSession, ZeroTimeoutIsRefusedAndLeavesTheClientAsItWas) {
    fake_coinbase cb;
    CoinbaseRestClient client(cb.base_url());
    client.set_connection_policy({.keep_alive_connections = 3});

    EXPECT_THROW(client.set_connection_policy({.request_timeout_ms = 0}), std::invalid_argument);
    EXPECT_EQ(client.connections().keep_alive_connections, 3u);
    EXPECT_EQ(client.connections().request_timeout_ms, connection_policy{}.request_timeout_ms);
    EXPECT_EQ(client.get_server_time(), server_millis);

    CoinbaseAwaitableRestClient awaitable(cb.base_url());
    EXPECT_THROW(awaitable.set_connection_policy({.request_timeout_ms = 0}), std::invalid_argument);
    EXPECT_EQ(run_awaitable(awaitable.get_server_time()), server_millis);
}

// An unusable base URL does not throw: every request fails and returns its fallback, as an
// unreachable endpoint always has.
TEST(RestSession, UnusableBaseUrlFailsEveryRequestWithoutThrowing) {
    for (const char *url : {"http://127.0.0.1:1/?x=1", "ftp://127.0.0.1:1", "http://"}) {
        SCOPED_TRACE(url);
        EXPECT_FALSE(detail::session_pool::make(url, {})->refused().empty());

        std::unique_ptr<CoinbaseRestClient> client;
        ASSERT_NO_THROW(client = std::make_unique<CoinbaseRestClient>(url));
        EXPECT_EQ(client->get_server_time(), 0u);
        EXPECT_TRUE(client->list_public_products().empty());
    }
}

}   // namespace coinbase::tests
