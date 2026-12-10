# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [2.2.0] - 2026-12-09

REST requests reuse keep-alive connections through slick-net's `HttpSession`, instead of a new TCP and TLS handshake per request.

### Added
- Keep-alive connections for every REST call on both clients. Each client pools up to 8 connections, claimed lock-free. When all are busy a request goes out on a one-off connection instead of queueing. A connection idle for 60 s is replaced before reuse. `set_connection_policy(connection_policy)` sets the pool size (0 opens a connection per request), the idle refresh and the request timeout, and `connections()` returns it. Copies of a client share its pool. The product warm-up runs on the client's own connection, and the static `initialize_products()` sends its three requests over one connection.

### Changed
- `slick-net` v4.3.1 is now required (was v4.1.1), in the build and in the installed package config. 4.3.0 crashes on every `HttpSession` request when GCC builds it. slick-net 4.3 raises its floors to `slick-stream-buffer-multiplexer` v2.2.1, `slick-queue` v2.5.0 and `slick-stream-buffer` v2.1.1
- The `slick-queue` a source build declares ahead of `slick-net` is v2.5.0 (was v2.3.0), and tests build against `slick-logger` v2.4.1 (was v2.2.1), so all three pin the same queue
- The request timeout, 30 s by default, now covers the whole call, a GET's resend included. Before, each step (resolve, connect, handshake, write, read) had its own 30 s. Deadlines and response hand-off run on a thread of the library's own, so an awaitable's deadline holds while the caller's event loop is busy, and a blocking call made on slick-net's callback thread still gets its response
- A GET that gets no response, most likely on a connection the server closed, is resent once, at once, if its timeout has time left. POST, PUT and DELETE are never resent, since an order may have reached Coinbase
- A request that gets no response logs why (timeout, closed connection), and `create_order` puts that reason in `error_response.message`
- Responses up to 16 MiB are accepted (was Beast's 8 MB default)
- A base URL the transport cannot use (unsupported scheme, a query or fragment, no host) is logged once when the client is built. Its requests fail as before, without throwing

## [2.1.1] - 2026-10-17

Tracks the slick-net v4.1.1 release.

### Changed
- `slick-net` v4.1.1 is now required (was v4.1.0), in the build's `find_package()` / FetchContent pin and in the installed package config (`find_dependency(slick-net 4.1.1 CONFIG)`). slick-net v4.1.1 changes no code of its own: it raises its `slick-stream-buffer-multiplexer` floor to v2.2.0, whose `slick-stream-buffer` v2.1.0 and `slick-queue` v2.3.0 floors are unchanged. That multiplexer can also take `slick::queue<uint8_t>` producers (`add_queue_producer()`), and a producer registration that throws no longer leaves a half-registered producer behind. Record and shared-memory formats are unchanged

### Fixed
- A queue producer that code outside this library registered inside a client's producer id range went undetected. It shares the id namespace with `stream_buffer` producers, but `get_producer_buffer()` returns `nullptr` for it, so `isProducerOffsetAvailable()` reported the offset available while the constructor then threw `std::invalid_argument` from the multiplexer's `add_producer()` - breaking the guarantee that the two always agree. A queue producer is now treated like any other foreign producer: the offset is unavailable, and the constructor throws before registering anything. This could only arise with `slick-stream-buffer-multiplexer` v2.2.0 or later, which this release requires

## [2.1.0] - 2026-10-10

Tracks the slick-net v4.1.0 release. No code in this library changed; the behaviour change below arrives through the raised dependency floor.

### Changed
- `slick-net` v4.1.0 is now required (was v4.0.0), in the build's `find_package()` / FetchContent pin and in the installed package config (`find_dependency(slick-net 4.1.0 CONFIG)`), so a consumer that resolves an installed slick-net 4.0.x now fails at configure time. slick-net v4.1.0 in turn requires `slick-stream-buffer-multiplexer` v2.1.0, `slick-stream-buffer` v2.1.0 and `slick-queue` v2.3.0
- **Behaviour change (POSIX), inherited from those releases:** a shared-memory segment is no longer unlinked on destruction, not even by the instance that created it. This only concerns a `WebSocketClient` that was given a `mux_shm_name`, `md_read_buffer_shm_name` or `user_read_buffer_shm_name`, or that shares a named `slick::stream_buffer_multiplexer`: its segments now stay in `/dev/shm` after exit, and the next run attaches to them instead of starting fresh - the shared record queue still holds the old records, and a creator passing different buffer sizes throws. Previously a producer that exited first unlinked the names while a reader was still attached, so a restarted producer silently created fresh segments and the two never met again. Call `slick::stream_buffer_multiplexer::remove(name)` for every name at startup to start clean, or at shutdown once no peer will attach again. Clients on local memory - the default - and Windows are unaffected, and the shared-memory formats did not change
- Tests build against `slick-logger` v2.2.1 (was v2.2.0), and the `slick-queue` a source build declares ahead of `slick-net` is v2.3.0 (was v2.1.0). Both are test-only. slick-net v4.1.0 and slick-logger v2.2.1 now pin the same `slick-queue`, so the two no longer disagree about it
- Each dependency floor is defined once in the CMake build and used by `find_package()`, the FetchContent tag and - for `slick-net` - the installed package's `find_dependency()`, so the build and the installed package can no longer require different versions

## [2.0.1] - 2026-10-06

### Changed
- Tests build against `slick-logger` v2.2.0, up from v1.0.9. This is a test-only dependency, but it raises the `slick-queue` version a source build needs - see the pin below

### Fixed
- Orders on futures contracts were rejected locally with `No product metadata for <product> at <endpoint>`. The product cache was filled from an unfiltered product query, which lists only spot products, so no futures contract was ever cached - the venue needs an explicit `product_type=FUTURE` plus one query per `contract_expiry_type`. `initialize_products()` now caches expiring and perpetual futures alongside spot, which makes the warmup three requests per endpoint instead of one. An empty futures list is not treated as a failure, since futures can be unavailable for a region or account. The gap predates 2.0.0, but until a cache miss became a local rejection such an order still went out, priced against a zero increment and accepted by the venue whenever whole units happened to be a valid multiple of the real increment
- `Product::new_at` held the year instead of a timestamp. It is an ISO-8601 string, but it was the one timestamp field in `Product` parsed with `INT_FROM_JSON`, whose `std::stoi` stops at the first non-digit - so `new_at` came back as `2023` for every spot product. It now uses `TIMESTAMP_FROM_JSON` like every other timestamp field, which changes the value callers read from that field. Nothing was logged before, because `std::stoi` succeeded on the leading digits
- A field that is present but null no longer logs the whole JSON document at ERROR, once per object parsed. `TIMESTAMP_FROM_JSON`, `NANOSECONDS_FROM_JSON`, `DOUBLE_FROM_JSON`, `INT_FROM_JSON` and `ENUM_FROM_JSON` guarded on `contains()` but not on null, so the helper threw and its catch logged; `VARIABLE_FROM_JSON` and `STRUCT_FROM_JSON` already guarded this way. A null field now leaves the member at its default and parses the rest of the object. This became visible once futures contracts were cached, since the venue nulls `new_at` on them
- A source build with none of the slick packages already installed failed to compile the tests. `slick-net` pulls `slick-stream-buffer-multiplexer` v2.0.0, which pins `slick-queue` v2.0.0, while `slick-logger` v2.2.0 needs the 3-argument queue constructor added in `slick-queue` v2.1.0. FetchContent resolves a name to its first declaration, so the older queue won and `slick-logger`’s headers failed to instantiate against it. The build now declares `slick-queue` v2.1.0 before `slick-net` is made available; v2.1.0 keeps the one- and two-argument constructors the multiplexer uses, so both dependencies are satisfied. Builds that resolve the slick packages through an installed package manager were unaffected, which is why this surfaced only in CI
- The v2.0.0 release declared `VERSION 1.0.1` in its CMake project, so its installed package config reported `PACKAGE_VERSION "1.0.1"`. Under `COMPATIBILITY SameMajorVersion` that made `find_package(coinbase-advanced-cpp 2.0.0)` fail against the 2.0.0 release, while a 1.x request wrongly succeeded and pulled in a release full of breaking changes. The project version now matches the release it ships in
- `<coinbase/websocket.hpp>` now includes `<slick/queue.hpp>` instead of the deprecated `<slick/queue.h>`, so building against the library header no longer emits a deprecation warning. slick-net v4.0.0 ships both headers, so the minimum slick-net version is unchanged

## [2.0.0] - 2026-09-22

### Added
- `CoinbaseRestClient::initialize_products(base_url)` — fetches and caches an endpoint's product metadata, once per endpoint. Every client constructor calls it for its own endpoint and `set_base_url()` calls it again for the new one, so the first successful call performs one blocking request and later calls are free. A fetch that comes back empty caches nothing and returns `false`, so a transient failure is retried by the next call
- `CoinbaseRestClient::find_product(base_url, product_id)` and `CoinbaseAwaitableRestClient::find_product(base_url, product_id)` — product lookup that reports a missing product as `nullptr` instead of throwing
- `CoinbaseRestClient::product(base_url, product_id)` and `CoinbaseAwaitableRestClient::product(base_url, product_id)` — the same lookup against an explicit endpoint, for code that holds a base url rather than a client
- Tests covering the per-endpoint product cache, awaitable-client argument lifetimes, query-parameter encoding, and WebSocket producer-offset ownership

### Changed
- **BREAKING:** Upgraded `slick-net` from v3.1.0 to v4.0.0, in both the build and the installed package config (`find_dependency(slick-net 4.0.0 CONFIG)`)
- **BREAKING:** `product(product_id)` is no longer static on either client. It is now a const member that resolves against that client's own endpoint, and the static form takes the endpoint first, as `product(base_url, product_id)`. `client.product("BTC-USD")` is unchanged, but class-qualified calls such as `CoinbaseRestClient::product("BTC-USD")` no longer compile
- **BREAKING:** `product()` now throws `std::out_of_range` when the endpoint does not list the product, instead of returning a default-constructed `Product` whose zero increment silently rounded formatted prices to whole units. Call `find_product()` where a missing product is expected
- **BREAKING:** `FillQueryParams::end_sequeence_timestamp` renamed to `end_sequence_timestamp`
- **BREAKING:** An order whose price has to be formatted against an increment is now rejected locally while its endpoint has no products, with the product named in `error_response.message`, instead of being sent with a price rounded off a zero increment. Orders that need no increment, such as a plain market order, are unaffected
- **BREAKING:** A `WebSocketClient` now claims the whole producer id range `[producer_offset, producer_offset + _PRODUCER_TYPE_COUNT_)` whether or not both urls are configured, so a market-data-only client also owns the user-data ids at its offset
- **BREAKING:** Producer ids registered by anything other than a `WebSocketClient` are never reused: the constructor throws `std::invalid_argument` and `isProducerOffsetAvailable()` reports the offset unavailable, rather than making the new client a second writer on a single-producer buffer
- Product metadata is cached per endpoint and shared by both clients, so a client pointed at a sandbox, a mock or a replay server never reads production's metadata, and vice versa
- Each REST endpoint is now defined once as an I/O-free request builder and response parser shared by the blocking and awaitable clients; `CoinbaseAwaitableRestClient` no longer holds an internal `CoinbaseRestClient`, and its destructor, copy and move operations are defaulted
- Tests that need API credentials are skipped when none are configured, so CI still runs the public-endpoint tests (server time, public products, market-data WebSocket channels)

### Fixed
- `CoinbaseAwaitableRestClient` is now genuinely non-blocking. Every coroutine previously `co_return`ed the result of a blocking `CoinbaseRestClient` call, running the whole HTTP round trip on the awaiting executor and stalling timers and unrelated coroutines sharing that event loop; it now suspends on slick-net's `Http::async_*` overloads for the whole exchange
- Dangling arguments in the awaitable client's deferred operations. No method is a coroutine any more: each signs and builds its request before returning, so the awaitable it hands back owns everything the exchange needs, and views, temporaries and defaulted query objects need not outlive the call — an operation can be held and `co_spawn`ed later. Built inside a coroutine body, none of that ran until the first resumption, by which point those arguments were gone
- Product metadata was bound to whichever endpoint constructed the first client, through a process-wide `std::once_flag`, so a second client on a different base url read the first endpoint's products. A fetch that came back empty also latched the cache as initialized, leaving that endpoint permanently without products
- `OrderQueryParams::start_date` was sent as `start_time=`, so the venue ignored the requested start date
- `FillQueryParams` sent its end-of-range filter under the misspelled name `end_sequeence_timestamp=`, which the venue ignored
- `UserThreadWebsocketCallbacks` now skips records shorter than `MESSAGE_HEADER_SIZE`. Anything can publish to a producer id on a shared or external multiplexer, so such a record is not one `dispatchData()` wrote: reading the client id and the type tag out of it ran past the record, and the error payload length underflowed into a ~4 GB `std::string`
- A `WebSocketClient` could reuse a producer buffer owned by unrelated code, silently becoming its second writer
- An md-only and a user-only client could both be constructed at the same `producer_offset` that `isProducerOffsetAvailable()` reported as unavailable. The claim path and the availability check now decide through one shared range scan, so "is this offset free?" and "may I have this offset?" can never answer differently

## [1.0.1] - 2026-08-22

### Added
- `WebSocketClient::isProducerOffsetAvailable(mux, producer_offset)` — non-blocking check that a client can be constructed at a `producer_offset`, so re-creating a client never needs a blocking wait or an exception-driven retry loop
- `WebSocketClient::clientId()` — a process-wide unique ID that is never reused, carried by every control record so records from a destroyed client cannot be confused with records from a new client allocated at the same address

### Fixed
- Re-creating a `WebSocketClient` with the same `producer_offset` on an external `slick::stream_buffer_multiplexer` after the previous client was closed and destroyed no longer throws `std::invalid_argument: producer_id N already registered`; the already registered producer buffers are reused instead (a warning is logged when the requested buffer geometry differs from the registered one)
- Producer IDs are now owned for the lifetime of the client that registers them, so only a destroyed client's producers can be reused; constructing a second client at a `producer_offset` that overlaps a live client throws `std::invalid_argument` instead of interleaving two WebSockets into one producer buffer, and one whose previous session is still closing throws `std::runtime_error`
- A `WebSocketClient` destroyed while `UserThreadWebsocketCallbacks` still had its records queued no longer dispatches them to callbacks with a dangling `WebSocketClient*`; `~WebSocketClient()` now clears the client from the callbacks' routing tables and the leftover records are dropped
- `~WebSocketClient()` no longer releases a producer ID while the WebSocket session that owns it can still be writing to the buffer. `detach()`/`close()` only start an asynchronous teardown, so re-creating a still-connected client at the same `producer_offset` could previously hand a buffer to a new session while the old slick-net read loop was still writing to it — two writers on one single-producer buffer. The destructor never blocks: IDs whose buffers are still held are parked and reclaimed by the next construction (or `isProducerOffsetAvailable()` call) that finds them free
- A `WebSocketClient` constructor that throws now releases the producer IDs it claimed and cleans up its data handler, so the `producer_offset` remains usable

### Changed
- Control records now carry the 64-bit client ID instead of the client pointer; `MESSAGE_HEADER_SIZE` is unchanged on 64-bit platforms but is no longer tied to the pointer width
- Simplified the installed CMake package config to use `find_dependency(...)` for `nlohmann_json`, OpenSSL, `jwt-cpp`, and `slick-net 3.0.0` instead of trying to fetch slick-net from the installed config
- Documented logging configuration through slick-net's logging hooks, including level filtering, cleanup, and an optional `slick-logger` bridge
- Updated tests to configure slick-net logging directly instead of using the removed Coinbase logging wrapper

### Deprecated
- Deprecated the `include/coinbase/logging.hpp` compatibility wrapper; consumers should include `<slick/net/logging.hpp>` and call `slick::net::set_log_handler()` / `slick::net::clear_log_handler()` directly

## [1.0.0] - 2026-06-19

### Added
- Five runnable examples (`examples/`): `market_data_ws_callbacks` and `market_data_user_thread_callbacks` for one or more symbols; `multi_websockets_ws_callbacks` and `multi_websockets_user_thread_callbacks` demonstrating two symbols (BTC-USD + ETH-USD, one symbol per WebSocket) sharing a `stream_buffer_multiplexer` via `producer_offset`; `multi_websockets_ws_callbacks_reader` demonstrating cross-process IPC by attaching to the named shared-memory mux and producer buffers written by `multi_websockets_ws_callbacks` — raw JSON is logged on a second process with no extra network connection
- `BUILD_COINBASE_ADVANCED_EXAMPLES` CMake option to build examples
- Second `WebSocketClient` constructor accepting an external `slick::stream_buffer_multiplexer`, enabling multiple clients to share one multiplexer
- `producer_offset` parameter on both `WebSocketClient` constructors to assign non-overlapping producer ID ranges per client
- Buffer-sizing parameters on `WebSocketClient` constructors: `md_read_buffer_size`, `md_record_size`, `user_read_buffer_size`, `user_record_size`, `write_buffer_size` (all with sensible defaults)
- Shared-memory name parameters (`md_read_buffer_shm_name`, `user_read_buffer_shm_name`) for zero-copy IPC via named shared memory
- `WebSocketClient::marketDataUrl()`, `userDataUrl()`, and `streamBufferMultiplexer()` accessors
- `ProducerType` enum (`MD_DATA`, `USER_DATA`, `MD_CTRL`, `USER_CTRL`) for typed producer-buffer routing

### Changed
- **BREAKING:** Upgraded `slick-net` from v2.1.0 to v3.0.0; `slick-stream-buffer-multiplexer` and `slick-dynamic-buffer` are bundled in slick-net v3.0.0
- **BREAKING:** `UserThreadWebsocketCallbacks` constructor no longer accepts a `queue_size` parameter; buffer sizing is now controlled via `WebSocketClient` constructor arguments
- **BREAKING:** `WebSocketClient::logData()` no longer accepts a `data_queue_size` parameter
- **BREAKING:** `WebSocketChannel::__COUNT__` renamed to `_CHANNEL_COUNT_`
- `UserThreadWebsocketCallbacks` now uses `slick::stream_buffer_multiplexer` instead of `SlickQueue<char>` for inter-thread data delivery — zero-copy, lock-free, and multiplexed across multiple clients
- `WebSocketClient` WebSocket objects are now created at construction time (not lazily on first `subscribe()`)
- `dispatchData()` now routes to dedicated per-`ProducerType` producer buffers; raw market/user data is written directly by slick-net's websocket layer, eliminating an extra copy
- Data logger reads from the shared multiplexer using producer IDs rather than a separate queue
- `WebSocketClient` is now explicitly non-copyable and non-movable
- `reset_callbacks()` replaced with `detach()` in destructor (slick-net v3.0.0 API change)
- `MessageType::MARKET_DATA` and `MessageType::USER_DATA` removed; data routing is now handled by producer type rather than a message type header

## [0.3.0] - 2026-06-08

### Added
- taker_fee_rate and maker_fee_rate in REST api.
- Portfolios endpoints: `list_portfolios`, `create_portfolio`, `get_portfolio_breakdown`, `move_portfolio_funds`, `edit_portfolio`, `delete_portfolio`
- Convert endpoints: `create_convert_quote`, `get_convert_trade`, `commit_convert_trade`
- Payment Methods endpoints: `list_payment_methods`, `get_payment_method`
- Data API endpoint: `get_api_key_permissions`
- Futures (CFM) endpoints: `get_futures_balance_summary`, `list_futures_positions`, `get_futures_position`, `schedule_futures_sweep`, `list_futures_sweeps`, `cancel_pending_futures_sweep`, `get_intraday_margin_setting`, `get_current_margin_window`, `set_intraday_margin_setting`
- Perpetuals (INTX) endpoints: `allocate_portfolio`, `get_perps_portfolio_summary`, `list_perps_positions`, `get_perps_position`, `get_perps_portfolio_balances`, `opt_in_or_out_multi_asset_collateral`
- Async mirrors of all the above in `CoinbaseAwaitableRestClient`, plus new data model headers (`portfolio.hpp`, `convert.hpp`, `payment_method.hpp`, `key_permissions.hpp`, `futures.hpp`, `perpetuals.hpp`) and `Amount` type in `common.hpp`

### Changed
- Change log file opening mode to append for data logging
- Upgraded slick-net dependency from v2.0.0 to v2.1.0
- Changed `market_data_websocket_` and `user_data_websocket_` members from `shared_ptr` to `unique_ptr`
- Refactored WebSocketClient destructor to call `reset_callbacks()` before closing sockets, eliminating busy-wait polling loops on disconnect
- Removed atomic `pending_md_socket_close_` and `pending_user_socket_close_` counters
- `stop()` no longer resets websocket pointers; connection state is preserved for reconnect
- Disconnect callbacks no longer reset websocket pointers
- `subscribe()` now checks socket status to reopen a disconnected (but existing) connection instead of only creating on null
- Heartbeat subscription is now sent immediately after `open()` on user data socket creation

### Fixed
- `unsubscribe()` now holds a reference to the `unique_ptr` instead of copying it
- `double_from_json` now handles fields the API returns as raw JSON numbers (not just stringified numbers), fixing parsing of `PortfolioPosition.allocation`/`available_to_trade_fiat`

## [0.2.2] - 2026-03-05

### Changed
- Enhance ISO 8601 parsing with microsecond and nanosecond support
- Convert all timestamp to nanoseconds

### Added
- timestamp parsing tests

## [0.2.1] - 2026-02-19

### Changed
- **BREAKING:** Renamed WebSocket channel `HEARTBEAT` to `HEARTBEATS` to match Coinbase API specification
- Improved JSON parsing macros to check for field existence before parsing (`TIMESTAMP_FROM_JSON`, `NANOSECONDS_FROM_JSON`, `DOUBLE_FROM_JSON`, `INT_FROM_JSON`)
- Enhanced error logging to combine context and error messages for better debugging

### Fixed
- Fixed Order JSON parsing to handle optional fields (`edit_history`, `creation_time`, `current_pending_replace`, `attached_order_configuration`)
- Fixed Order parsing to support both `creation_time` and `created_time` field names
- Fixed WebSocket error handling to properly process and dispatch error messages instead of throwing exceptions
- Fixed user event processing to use correct JSON path for order updates (`event.at("orders")` instead of `j.at("orders")`)
- Fixed sequence number checks to handle messages without `sequence_num` field
- Improved null-safety in JSON parsing throughout order and websocket modules

## [0.2.0] - 2026-02-19

### Added
- Comprehensive unit tests for CoinbaseAwaitableRestClient coroutine-based API
- Tests for all async REST endpoints including accounts, products, orders, fills, and market data
- Concurrent operations test demonstrating proper async usage

### Changed
- **BREAKING:** Converted from header-only to static library for significantly faster downstream builds (5-10x improvement)
- Changed precompiled headers from INTERFACE to PRIVATE (only affects library compilation, not downstream consumers)
- Simplified dependency management - OpenSSL and slick-net are now bundled in the static library
- Fixed CoinbaseAwaitableRestClient to use proper Boost.Asio coroutines with `co_return`
- Changed return type from `std::awaitable` to `asio::awaitable` (Boost.Asio)

### Migration Guide
Projects using this library must rebuild and reinstall. No source code changes are required in consuming projects, but you must:
1. Rebuild coinbase-advanced-cpp as a static library
2. Reinstall to your package manager or install prefix
3. Rebuild your project (you will see significant compilation speedup)

## [0.1.2] - 2026-02-03

### Added
- Cross-platform support for `get_env` utility function (Unix/macOS/Windows)

### Fixed
- Fix macro definitions to use correct field access syntax
- Replace `std::chrono::parse` with cross-platform manual parsing in `to_milliseconds` and `to_nanoseconds` for macOS compatibility
- Use UTC-aware time conversion (`timegm`/`_mkgmtime`) instead of local time (`mktime`) for ISO 8601 timestamp parsing
- Replace `std::format` with chrono formatters with `strftime` for GCC 14 compatibility in `timestamp_to_string`
- Fix `std::string_view` to `std::string` conversion in `logData` for `fstream::open` compatibility
- Fix linker error by making `empty_msg` static member variable `inline constexpr`

### Removed
- Unused `reconnectMarketData` and `reconnectUserData` methods from WebSocket class
- `level2_book.hpp` header file (functionality integrated elsewhere)

## [0.1.1] - 2026-02-01

### Added
- DataHandler class to process Coinbase market and user data
- Unit test for UserThreadWebsocketCallbacks multiple client support
- IsMarketDataConnected and IsUserDataConnected methods
- WebSocket connection lifecycle callbacks for market/user data
- WebSocketClient stop method for explicit shutdown
- WebSocket test for repeated connect/disconnect cycles
- Test for repeated connect/disconnect scenarios to validate stability

### Changed
- Try to find dependent slick components using `find_package` before falling back to `FetchContent`
- Changed header files from .h to .hpp
- Decoupled UserThreadWebsocketCallbacks from WebSocketeClient to support multiple WebSocketClient
- Create market data and user data websocket when url is set
- UserThreadWebsocketCallbacks now drains multiple queued messages per tick for higher throughput
- Updated slick-net to v1.2.3 and report version when found
- Added stricter warning and release optimization flags for MSVC and non-MSVC builds
- WebSocketCallbacks now receive WebSocketClient pointers on all events, and error callbacks take rvalue strings
- WebSocketClient now initializes sockets on subscribe and dispatches connect/disconnect events through the data queue
- UserThreadWebsocketCallbacks now track per-client sequence numbers and active client sets
- Refactored REST API tests to improve order handling and logging
- Added `order_` member variable to store order details for reuse in tests
- Enhanced error logging for order creation, modification, and cancellation
- Adjusted order quantities for better precision in tests
- Refactored WebSocket tests to include connection and disconnection tracking

### Fixed
- Various WebSocket unit tests not waiting for snapshot
- Fixed duplicated Candle definition
- WebSocket logger now writes correct payload offsets and labels user data correctly
- Sequence-number checks now accept first message even if the sequence does not start at 0
- Level2 book compile issues and trade timestamp handling
- Trades JSON parsing (pass-by-reference)
- Empty API secret handling in PEM formatting
- PriceBookResponse parsing when pricebook is missing
- Order status string typo and size_ratio field name
- Missing default return in FCM trading session state parsing
- WebSocket teardown now waits briefly for disconnect callbacks and clears per-client sequence state
- REST API tests now clean up created orders on failures and log API errors for debugging
- Build warnings across multiple files

## [0.1.0] - 2026-01-13 

### Added
- Data logger implementation for tracking application activity
- Comprehensive unit tests for REST API endpoints
- Comprehensive unit tests for WebSocket functionality
- Support for multiple order types including market, limit, stop limit, bracket, and TWAP orders
- Async/Await support using C++ coroutines for REST operations
- Documentation in README.md with usage examples
- SPDX header in header files
- CHANGELOG.md
- GitHub release workflow

### Changed
- Separated market data and user data handling functions for better organization
- Fixed level2 message side parsing to correctly handle order book updates
- Inlined dispatchData and processData functions for improved performance
- Refactored WebSocket callbacks to support thread-safe user data handling
- Updated slick-queue to v1.2.2
- Updated slick-net to v1.2.2
- Renamed repository from coinbase_advanced_cpp to coinbase-advanced-cpp (hyphenated naming follows recommended convention)
- License years

### Fixed
- Level2 message side parsing issue that was causing incorrect order book updates
- Various minor bugs in WebSocket message processing

## [0.1.0-candidate] - 2025-11-29

### Added
- Initial implementation of Coinbase Advanced API C++ SDK
- REST API client with support for accounts, orders, products, trades, and market data
- WebSocket client with support for level2, ticker, market trades, and user data channels
- Complete implementation of Coinbase Advanced API endpoints
- JWT authentication support using jwt-cpp library
- Type safety with full C++ type definitions for all API responses
- Modern C++ features including C++20, RAII, smart pointers, and modern C++ best practices
- Thread-safe design for multi-threaded applications
