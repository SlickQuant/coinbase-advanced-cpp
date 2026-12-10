// SPDX-License-Identifier: MIT
// Copyright (c) 2025-2026 Slick Quant
// https://github.com/SlickQuant/slick-socket

#pragma once

#include <cstdint>

namespace coinbase {

// Keep-alive connection reuse for the REST clients. A request takes an idle pooled connection, or
// goes out on a one-off connection when every pooled one is busy, so no request waits for a slot.
// Socket I/O and TLS run on slick-net's I/O thread, and response hand-off and request deadlines on
// one thread of this library's own, so a busy caller cannot hold them up. JSON parsing stays on the
// calling thread.
struct connection_policy {
    // Pooled connections per client, at most 64. 0 opens a new connection for every request.
    uint32_t keep_alive_connections = 8;
    // A connection idle this long is replaced before its next request, so an order is never sent
    // on one the server may already have closed. 0 never replaces one.
    uint32_t idle_refresh_ms = 60'000;
    // Deadline for one call, a GET's resend included: connect, TLS handshake, send and the whole
    // response. Must be positive.
    uint32_t request_timeout_ms = 30'000;
};

namespace detail {
class session_pool;
}

}   // end namespace coinbase
