// SPDX-License-Identifier: MIT
// Copyright (c) 2025-2026 Slick Quant
// https://github.com/SlickQuant/slick-socket

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/stream_traits.hpp>
#include <boost/beast/http.hpp>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace coinbase::tests {

/// A self-signed P-256 certificate for 127.0.0.1, made once per process.
struct test_certificate {
    std::string cert_pem;
    std::string key_pem;

    static const test_certificate& loopback() {
        static const test_certificate made = make();
        return made;
    }

private:
    struct openssl_free {
        void operator()(EVP_PKEY *p) const noexcept { EVP_PKEY_free(p); }
        void operator()(X509 *p) const noexcept { X509_free(p); }
        void operator()(X509_EXTENSION *p) const noexcept { X509_EXTENSION_free(p); }
        void operator()(BIO *p) const noexcept { BIO_free(p); }
    };
    template <typename T>
    using owned = std::unique_ptr<T, openssl_free>;

    static std::string pem(const std::function<int(BIO *)> &write) {
        owned<BIO> bio{BIO_new(BIO_s_mem())};
        BUF_MEM *mem = nullptr;
        if (!bio || !write(bio.get()) || BIO_get_mem_ptr(bio.get(), &mem) <= 0) {
            throw std::runtime_error("failed to write test certificate");
        }
        return std::string(mem->data, mem->length);
    }

    static test_certificate make() {
        owned<EVP_PKEY> key{EVP_EC_gen("P-256")};
        owned<X509> cert{X509_new()};
        if (!key || !cert) {
            throw std::runtime_error("failed to allocate test certificate");
        }
        X509_set_version(cert.get(), 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
        X509_gmtime_adj(X509_getm_notAfter(cert.get()), 24 * 3600);
        X509_set_pubkey(cert.get(), key.get());
        auto *name = X509_get_subject_name(cert.get());
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char *>("coinbase-advanced-cpp test"), -1, -1, 0);
        X509_set_issuer_name(cert.get(), name);

        X509V3_CTX v3;
        X509V3_set_ctx_nodb(&v3);
        X509V3_set_ctx(&v3, cert.get(), cert.get(), nullptr, nullptr, 0);
        owned<X509_EXTENSION> san{X509V3_EXT_conf_nid(nullptr, &v3, NID_subject_alt_name, "IP:127.0.0.1")};
        if (!san || !X509_add_ext(cert.get(), san.get(), -1) || !X509_sign(cert.get(), key.get(), EVP_sha256())) {
            throw std::runtime_error("failed to build test certificate");
        }
        return {pem([&](BIO *bio) { return PEM_write_bio_X509(bio, cert.get()); }),
                pem([&](BIO *bio) {
                    return PEM_write_bio_PrivateKey(bio, key.get(), nullptr, nullptr, 0, nullptr, nullptr);
                })};
    }
};

/// A loopback HTTP/1.1 server for offline tests of the REST path. Connections are served
/// concurrently on one thread until the client closes them, so connection reuse shows up as
/// the number of connections accepted. With scheme::https it serves test_certificate::loopback().
class http_test_server {
public:
    enum class scheme { http, https };

    struct request {
        std::string method;
        std::string target;
        std::string body;
        uint32_t connection = 0;    ///< 1-based, in accept order
    };

    struct reply {
        unsigned status = 200;
        std::string body = "{}";
        std::vector<std::pair<std::string, std::string>> headers;
        std::chrono::milliseconds delay{0};
        /// Close the socket after replying without announcing it, as a server does to a
        /// keep-alive connection that sat idle too long.
        bool drop_after = false;
        /// Close the socket instead of replying, so the client gets no response at all.
        bool hang_up = false;
        /// Bytes written as the whole response, followed by a close. For responses Beast would
        /// not produce, such as one with no header fields.
        std::string raw;
    };

    using handler = std::function<reply(const request &)>;

    explicit http_test_server(handler on_request = {}, scheme served = scheme::http)
        : handler_(on_request ? std::move(on_request) : [](const request &) { return reply{}; })
        , acceptor_(io_, {boost::asio::ip::address_v4::loopback(), 0})
    {
        if (served == scheme::https) {
            const auto &cert = test_certificate::loopback();
            tls_.emplace(boost::asio::ssl::context::tls_server);
            tls_->use_certificate_chain(boost::asio::buffer(cert.cert_pem));
            tls_->use_private_key(boost::asio::buffer(cert.key_pem), boost::asio::ssl::context::pem);
        }
        boost::asio::co_spawn(io_, accept_loop(), boost::asio::detached);
        thread_ = std::thread([this] { io_.run(); });
    }

    ~http_test_server() {
        io_.stop();
        thread_.join();
    }

    http_test_server(const http_test_server &) = delete;
    http_test_server& operator=(const http_test_server &) = delete;

    std::string base_url() const {
        return (tls_ ? "https://127.0.0.1:" : "http://127.0.0.1:") +
               std::to_string(acceptor_.local_endpoint().port());
    }

    uint32_t connections() const { return connections_.load(); }

    /// HTTPS only: how long a new connection waits before its TLS handshake.
    void set_handshake_delay(std::chrono::milliseconds delay) { handshake_delay_ms_ = delay.count(); }

    std::vector<request> requests() const {
        std::lock_guard lock(mutex_);
        return requests_;
    }

private:
    using tcp = boost::asio::ip::tcp;

    static boost::asio::awaitable<void> pause(std::chrono::milliseconds delay) {
        if (delay.count() > 0) {
            boost::asio::steady_timer timer(co_await boost::asio::this_coro::executor, delay);
            co_await timer.async_wait(boost::asio::as_tuple(boost::asio::use_awaitable));
        }
    }

    boost::asio::awaitable<void> accept_loop() {
        for (;;) {
            auto accepted = co_await acceptor_.async_accept(
                boost::asio::as_tuple(boost::asio::use_awaitable));
            if (std::get<0>(accepted)) {
                co_return;
            }
            const uint32_t connection = ++connections_;
            if (tls_) {
                boost::asio::co_spawn(io_, serve_tls(std::move(std::get<1>(accepted)), connection),
                                      boost::asio::detached);
            }
            else {
                boost::asio::co_spawn(io_, serve(std::move(std::get<1>(accepted)), connection),
                                      boost::asio::detached);
            }
        }
    }

    boost::asio::awaitable<void> serve_tls(tcp::socket socket, uint32_t connection) {
        boost::asio::ssl::stream<tcp::socket> stream(std::move(socket), *tls_);
        co_await pause(std::chrono::milliseconds(handshake_delay_ms_.load()));
        const auto shook = co_await stream.async_handshake(boost::asio::ssl::stream_base::server,
                                                           boost::asio::as_tuple(boost::asio::use_awaitable));
        if (std::get<0>(shook)) {
            co_return;
        }
        co_await serve(std::move(stream), connection);
    }

    template <typename Stream>
    boost::asio::awaitable<void> serve(Stream stream, uint32_t connection) {
        namespace http = boost::beast::http;
        const auto as_tuple = boost::asio::as_tuple(boost::asio::use_awaitable);
        auto &socket = boost::beast::get_lowest_layer(stream);

        boost::beast::flat_buffer buffer;
        for (;;) {
            http::request<http::string_body> req;
            const auto read = co_await http::async_read(stream, buffer, req, as_tuple);
            if (std::get<0>(read)) {
                co_return;
            }

            request seen{std::string(req.method_string()), std::string(req.target()), req.body(), connection};
            {
                std::lock_guard lock(mutex_);
                requests_.push_back(seen);
            }

            reply answer = handler_(seen);
            if (!answer.raw.empty()) {
                co_await boost::asio::async_write(stream, boost::asio::buffer(answer.raw), as_tuple);
            }
            if (answer.hang_up || !answer.raw.empty()) {
                boost::system::error_code ignored;
                socket.shutdown(tcp::socket::shutdown_both, ignored);
                socket.close(ignored);
                co_return;
            }
            co_await pause(answer.delay);

            http::response<http::string_body> res{static_cast<http::status>(answer.status), 11};
            for (const auto &[name, value] : answer.headers) {
                res.set(name, value);
            }
            res.body() = std::move(answer.body);
            res.keep_alive(req.keep_alive());
            res.prepare_payload();

            const auto written = co_await http::async_write(stream, res, as_tuple);
            if (std::get<0>(written) || answer.drop_after || !req.keep_alive()) {
                boost::system::error_code ignored;
                socket.shutdown(tcp::socket::shutdown_both, ignored);
                socket.close(ignored);
                co_return;
            }
        }
    }

    handler handler_;
    boost::asio::io_context io_;
    tcp::acceptor acceptor_;
    std::optional<boost::asio::ssl::context> tls_;
    std::thread thread_;
    std::atomic<uint32_t> connections_{0};
    std::atomic<int64_t> handshake_delay_ms_{0};
    mutable std::mutex mutex_;
    std::vector<request> requests_;
};

}   // namespace coinbase::tests
