// SPDX-License-Identifier: MIT
// Copyright (c) 2025-2026 Slick Quant
// https://github.com/SlickQuant/slick-socket

#include <atomic>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <coinbase/rest.hpp>
#include "rest_endpoints.hpp"

namespace coinbase {

namespace {

// Lets the product map be probed with a string_view, so a lookup on the order-building path
// costs no allocation.
struct string_hash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};

using product_map = std::unordered_map<std::string, Product, string_hash, std::equal_to<>>;

// One endpoint's products. The cache is keyed by endpoint because increments are a property of
// the endpoint that served them: a client pointed at a sandbox or a mock must not be priced off
// production's metadata, or the other way round.
//
// Nodes are immutable once published and are never freed, so a reader holds nothing and
// synchronizes with nothing - it loads the head pointer and walks the list. That keeps the
// lookup on the order-building path lock-free and wait-free; what it costs is one small node
// retained per endpoint that ever initialized, a handful over a process lifetime.
struct endpoint_products {
    std::string base_url;
    product_map products;
    const endpoint_products *next = nullptr;
};

std::atomic<const endpoint_products*> published_products{nullptr};

const endpoint_products* find_endpoint(const endpoint_products *head, std::string_view base_url) {
    for (const auto *node = head; node != nullptr; node = node->next) {
        if (node->base_url == base_url) {
            return node;
        }
    }
    return nullptr;
}

}   // namespace

CoinbaseRestClient::CoinbaseRestClient(std::string base_url)
    : base_url_(std::move(base_url))
    , domain_(detail::extract_domain(base_url_))
    , pool_(detail::session_pool::make(base_url_, connection_))
{
    detail::initialize_products(pool_, base_url_);
}

const Product* CoinbaseRestClient::find_product(std::string_view base_url, std::string_view product_id) {
    const auto *endpoint = find_endpoint(published_products.load(std::memory_order_acquire), base_url);
    if (endpoint == nullptr) {
        return nullptr;
    }
    auto it = endpoint->products.find(product_id);
    return it == endpoint->products.end() ? nullptr : &it->second;
}

const Product& CoinbaseRestClient::product(std::string_view base_url, std::string_view product_id) {
    const auto *prod = find_product(base_url, product_id);
    if (prod == nullptr) {
        throw std::out_of_range(std::format("unknown product {} at {}", product_id, base_url));
    }
    return *prod;
}

const Product& CoinbaseRestClient::product(std::string_view product_id) const {
    return product(base_url_, product_id);
}

bool CoinbaseRestClient::initialize_products(std::string_view base_url) {
    if (find_endpoint(published_products.load(std::memory_order_acquire), base_url) != nullptr) {
        return true;
    }
    // No client here to lend its sessions: one keep-alive session carries the three requests.
    connection_policy policy;
    policy.keep_alive_connections = 1;
    return detail::initialize_products(detail::session_pool::make(base_url, policy), base_url);
}

bool detail::initialize_products(const pool_ptr &pool, std::string_view base_url) {
    auto *head = published_products.load(std::memory_order_acquire);
    if (find_endpoint(head, base_url) != nullptr) {
        return true;
    }

    // run() reports a failed request as an empty list, so an empty result is a failure to cache -
    // a live endpoint always lists products. Publishing it would bind the endpoint to a transient
    // error forever; leaving it unpublished means the next client, or the next explicit call,
    // retries.
    auto products = run(pool, list_public_products(base_url, {}));
    if (products.empty()) {
        LOG_ERROR("initialize_products failed. no products returned by {}", base_url);
        return false;
    }

    // An unfiltered query lists only spot products: futures need an explicit product_type,
    // and expiring and perpetual contracts need one query each. An order on a product that is
    // not cached is rejected locally, so leaving these out made every futures order
    // unplaceable. Futures can be legitimately unavailable (region, entitlements), so an empty
    // futures list is not a failure - only the spot list above decides whether the endpoint
    // gets cached at all.
    for (auto expiry_type : {ContractExpiryType::EXPIRING, ContractExpiryType::PERPETUAL}) {
        ProductQueryParams futures_params;
        futures_params.product_type = ProductType::FUTURE;
        futures_params.contract_expiry_type = expiry_type;
        auto futures = run(pool, list_public_products(base_url, futures_params));
        for (auto &prod : futures) {
            products.emplace_back(std::move(prod));
        }
    }

    auto node = std::make_unique<endpoint_products>();
    node->base_url = std::string(base_url);
    node->products.reserve(products.size());
    for (auto &prod : products) {
        node->products.emplace(prod.product_id, std::move(prod));
    }

    // Two clients built concurrently on one endpoint can both get here and both fetch; the loser
    // drops its node and uses the winner's. One redundant request in a rare race is the price of
    // never blocking a reader.
    for (;;) {
        if (find_endpoint(head, base_url) != nullptr) {
            return true;
        }
        node->next = head;
        if (published_products.compare_exchange_weak(head, node.get(),
                                                     std::memory_order_release,
                                                     std::memory_order_acquire)) {
            node.release();   // immortal: readers walk the list without holding a reference
            return true;
        }
    }
}

void CoinbaseRestClient::set_base_url(std::string_view url) {
    auto pool = detail::session_pool::make(url, connection_);
    base_url_ = std::string(url);
    domain_ = detail::extract_domain(base_url_);
    pool_ = std::move(pool);
    detail::initialize_products(pool_, base_url_);
}

void CoinbaseRestClient::set_connection_policy(const connection_policy &policy) {
    pool_ = detail::session_pool::make(base_url_, policy);
    connection_ = policy;
}

uint64_t CoinbaseRestClient::get_server_time() const {
    return detail::run(pool_, detail::get_server_time(base_url_));
}

std::vector<Account> CoinbaseRestClient::list_accounts(const AccountQueryParams &params) const {
    return detail::run(pool_, detail::list_accounts(base_url_, domain_, params));
}

Account CoinbaseRestClient::get_account(std::string_view account_uuid) const {
    return detail::run(pool_, detail::get_account(base_url_, domain_, account_uuid));
}

std::vector<Product> CoinbaseRestClient::list_products(const ProductQueryParams &params) const {
    return detail::run(pool_, detail::list_products(base_url_, domain_, params));
}

Product CoinbaseRestClient::get_product(std::string_view prod_id, bool get_tradability_status) const {
    return detail::run(pool_, detail::get_product(base_url_, domain_, prod_id, get_tradability_status));
}

std::vector<Product> CoinbaseRestClient::list_public_products(const ProductQueryParams &params) const {
    return detail::run(pool_, detail::list_public_products(base_url_, params));
}

Product CoinbaseRestClient::get_public_product(std::string_view prod_id) const {
    return detail::run(pool_, detail::get_public_product(base_url_, prod_id));
}

std::vector<Order> CoinbaseRestClient::list_orders(const OrderQueryParams &query) const {
    return detail::run(pool_, detail::list_orders(base_url_, domain_, query));
}

Order CoinbaseRestClient::get_order(std::string_view order_id) const {
    return detail::run(pool_, detail::get_order(base_url_, domain_, order_id));
}

std::vector<Fill> CoinbaseRestClient::list_fills(const FillQueryParams &params) const {
    return detail::run(pool_, detail::list_fills(base_url_, domain_, params));
}

double CoinbaseRestClient::get_taker_fee_rate() const {
    return detail::run(pool_, detail::get_taker_fee_rate(base_url_, domain_));
}

double CoinbaseRestClient::get_maker_fee_rate() const {
    return detail::run(pool_, detail::get_maker_fee_rate(base_url_, domain_));
}

std::vector<PriceBook> CoinbaseRestClient::get_best_bid_ask(const std::vector<std::string> &product_ids) const {
    return detail::run(pool_, detail::get_best_bid_ask(base_url_, domain_, product_ids));
}

PriceBookResponse CoinbaseRestClient::get_product_book(const PriceBookQueryParams &params) const {
    return detail::run(pool_, detail::get_product_book(base_url_, domain_, params));
}

MarketTrades CoinbaseRestClient::get_market_trades(std::string_view product_id, const MarketTradesQueryParams &params) const {
    return detail::run(pool_, detail::get_market_trades(base_url_, domain_, product_id, params));
}

std::vector<Candle> CoinbaseRestClient::get_product_candles(std::string_view product_id, const ProductCandlesQueryParams &params) const {
    return detail::run(pool_, detail::get_product_candles(base_url_, domain_, product_id, params));
}

CreateOrderResponse CoinbaseRestClient::create_order(
    std::string &&client_order_id,
    std::string &&product_id,
    Side side,
    OrderType order_type,
    TimeInForce time_in_force,
    double size,
    double limit_price,
    bool post_only,
    bool size_in_quote,
    std::optional<double> stop_price,
    std::optional<double> take_profit_price,
    std::optional<uint64_t> end_time,
    std::optional<uint64_t> twap_start_time,
    std::optional<SorPreference> &&sor_preference,
    std::optional<double> &&leverage,
    std::optional<MarginType> &&margin_type,
    std::optional<json> &&attached_order_configuration,
    std::optional<PredictionMetadata> &&prediction_metadata
) const {
    return detail::run(pool_, detail::make_create_order(base_url_, domain_,
        std::move(client_order_id), std::move(product_id), side, order_type, time_in_force, size,
        limit_price, post_only, size_in_quote, stop_price, take_profit_price, end_time, twap_start_time,
        std::move(sor_preference), std::move(leverage), std::move(margin_type),
        std::move(attached_order_configuration), std::move(prediction_metadata)));
}

ModifyOrderResponse CoinbaseRestClient::modify_order(
    std::string order_id,
    std::string product_id,
    double price,
    double size,
    std::optional<double> stop_price,
    std::optional<double> take_profit_price,
    std::optional<bool> cancel_attached_order
) const {
    return detail::run(pool_, detail::make_modify_order(base_url_, domain_, std::move(order_id), product_id,
                                                 price, size, stop_price, take_profit_price,
                                                 cancel_attached_order));
}

std::vector<CancelOrderResponse> CoinbaseRestClient::cancel_orders(const std::vector<std::string_view> &order_ids) const {
    return detail::run(pool_, detail::make_cancel_orders(base_url_, domain_, order_ids));
}

std::vector<Portfolio> CoinbaseRestClient::list_portfolios(std::optional<PortfolioType> portfolio_type) const {
    return detail::run(pool_, detail::list_portfolios(base_url_, domain_, portfolio_type));
}

Portfolio CoinbaseRestClient::create_portfolio(std::string_view name) const {
    return detail::run(pool_, detail::create_portfolio(base_url_, domain_, name));
}

PortfolioBreakdown CoinbaseRestClient::get_portfolio_breakdown(std::string_view portfolio_uuid, std::optional<std::string_view> currency) const {
    return detail::run(pool_, detail::get_portfolio_breakdown(base_url_, domain_, portfolio_uuid, currency));
}

MovePortfolioFundsResult CoinbaseRestClient::move_portfolio_funds(double value, std::string_view currency, std::string_view source_portfolio_uuid, std::string_view target_portfolio_uuid) const {
    return detail::run(pool_, detail::move_portfolio_funds(base_url_, domain_, value, currency, source_portfolio_uuid, target_portfolio_uuid));
}

Portfolio CoinbaseRestClient::edit_portfolio(std::string_view portfolio_uuid, std::string_view name) const {
    return detail::run(pool_, detail::edit_portfolio(base_url_, domain_, portfolio_uuid, name));
}

bool CoinbaseRestClient::delete_portfolio(std::string_view portfolio_uuid) const {
    return detail::run(pool_, detail::delete_portfolio(base_url_, domain_, portfolio_uuid));
}

ConvertTrade CoinbaseRestClient::create_convert_quote(std::string_view from_account, std::string_view to_account, double amount) const {
    return detail::run(pool_, detail::create_convert_quote(base_url_, domain_, from_account, to_account, amount));
}

ConvertTrade CoinbaseRestClient::get_convert_trade(std::string_view trade_id, std::string_view from_account, std::string_view to_account) const {
    return detail::run(pool_, detail::get_convert_trade(base_url_, domain_, trade_id, from_account, to_account));
}

ConvertTrade CoinbaseRestClient::commit_convert_trade(std::string_view trade_id, std::string_view from_account, std::string_view to_account) const {
    return detail::run(pool_, detail::commit_convert_trade(base_url_, domain_, trade_id, from_account, to_account));
}

std::vector<PaymentMethod> CoinbaseRestClient::list_payment_methods() const {
    return detail::run(pool_, detail::list_payment_methods(base_url_, domain_));
}

PaymentMethod CoinbaseRestClient::get_payment_method(std::string_view payment_method_id) const {
    return detail::run(pool_, detail::get_payment_method(base_url_, domain_, payment_method_id));
}

ApiKeyPermissions CoinbaseRestClient::get_api_key_permissions() const {
    return detail::run(pool_, detail::get_api_key_permissions(base_url_, domain_));
}

FCMBalanceSummary CoinbaseRestClient::get_futures_balance_summary() const {
    return detail::run(pool_, detail::get_futures_balance_summary(base_url_, domain_));
}

std::vector<FCMPosition> CoinbaseRestClient::list_futures_positions() const {
    return detail::run(pool_, detail::list_futures_positions(base_url_, domain_));
}

FCMPosition CoinbaseRestClient::get_futures_position(std::string_view product_id) const {
    return detail::run(pool_, detail::get_futures_position(base_url_, domain_, product_id));
}

bool CoinbaseRestClient::schedule_futures_sweep(double usd_amount) const {
    return detail::run(pool_, detail::schedule_futures_sweep(base_url_, domain_, usd_amount));
}

std::vector<FCMSweep> CoinbaseRestClient::list_futures_sweeps() const {
    return detail::run(pool_, detail::list_futures_sweeps(base_url_, domain_));
}

bool CoinbaseRestClient::cancel_pending_futures_sweep() const {
    return detail::run(pool_, detail::cancel_pending_futures_sweep(base_url_, domain_));
}

std::string CoinbaseRestClient::get_intraday_margin_setting() const {
    return detail::run(pool_, detail::get_intraday_margin_setting(base_url_, domain_));
}

CurrentMarginWindow CoinbaseRestClient::get_current_margin_window(std::string_view margin_profile_type) const {
    return detail::run(pool_, detail::get_current_margin_window(base_url_, domain_, margin_profile_type));
}

bool CoinbaseRestClient::set_intraday_margin_setting(std::string_view setting) const {
    return detail::run(pool_, detail::set_intraday_margin_setting(base_url_, domain_, setting));
}

bool CoinbaseRestClient::allocate_portfolio(std::string_view portfolio_uuid, std::string_view symbol, double amount, std::string_view currency) const {
    return detail::run(pool_, detail::allocate_portfolio(base_url_, domain_, portfolio_uuid, symbol, amount, currency));
}

PerpsPortfolioSummaryResponse CoinbaseRestClient::get_perps_portfolio_summary(std::string_view portfolio_uuid) const {
    return detail::run(pool_, detail::get_perps_portfolio_summary(base_url_, domain_, portfolio_uuid));
}

PerpsPositionsResponse CoinbaseRestClient::list_perps_positions(std::string_view portfolio_uuid) const {
    return detail::run(pool_, detail::list_perps_positions(base_url_, domain_, portfolio_uuid));
}

PerpsPosition CoinbaseRestClient::get_perps_position(std::string_view portfolio_uuid, std::string_view symbol) const {
    return detail::run(pool_, detail::get_perps_position(base_url_, domain_, portfolio_uuid, symbol));
}

std::vector<PerpsPortfolioBalance> CoinbaseRestClient::get_perps_portfolio_balances(std::string_view portfolio_uuid) const {
    return detail::run(pool_, detail::get_perps_portfolio_balances(base_url_, domain_, portfolio_uuid));
}

bool CoinbaseRestClient::opt_in_or_out_multi_asset_collateral(std::string_view portfolio_uuid, bool enabled) const {
    return detail::run(pool_, detail::opt_in_or_out_multi_asset_collateral(base_url_, domain_, portfolio_uuid, enabled));
}

}   // end namespace coinbase
