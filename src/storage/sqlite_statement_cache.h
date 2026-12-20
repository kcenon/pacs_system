// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file sqlite_statement_cache.h
 * @brief Internal SQLite prepared-statement LRU cache and WAL read-only pool
 */

#pragma once

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kcenon::pacs::storage::detail {

/**
 * @brief Thread-safe per-connection LRU cache of prepared sqlite3_stmt handles.
 *
 * Statements are checked out exclusively for execution via an RAII guard that
 * resets and clears bindings on destruction before returning the statement to
 * the cache. All cached statements must be finalized via finalize_all() prior
 * to closing the underlying sqlite3 handle.
 */
class sqlite_statement_cache {
    struct cache_slot {
        std::string sql;
        std::vector<sqlite3_stmt*> idle;
        bool alive{true};
    };

    using slot_list = std::list<std::shared_ptr<cache_slot>>;

    struct string_view_hash {
        using is_transparent = void;
        [[nodiscard]] auto operator()(std::string_view sv) const noexcept
            -> std::size_t {
            return std::hash<std::string_view>{}(sv);
        }
    };

    struct cache_state {
        sqlite3* db{nullptr};
        std::size_t max_entries{64};
        bool closed{false};
        std::size_t hits{0};
        std::size_t misses{0};
        mutable std::mutex mutex;
        slot_list lru;
        std::unordered_map<std::string_view, slot_list::iterator,
                           string_view_hash, std::equal_to<>>
            map;

        void finalize_all_locked() noexcept {
            closed = true;
            for (const auto& slot : lru) {
                slot->alive = false;
                for (sqlite3_stmt* stmt : slot->idle) {
                    if (stmt != nullptr) {
                        sqlite3_finalize(stmt);
                    }
                }
                slot->idle.clear();
            }
            map.clear();
            lru.clear();
        }
    };

public:
    class cached_statement {
    public:
        cached_statement() noexcept = default;
        cached_statement(std::shared_ptr<cache_state> state,
                         std::shared_ptr<cache_slot> slot,
                         sqlite3_stmt* stmt) noexcept
            : state_(std::move(state)),
              slot_(std::move(slot)),
              stmt_(stmt) {}

        ~cached_statement() { reset_and_release(); }

        cached_statement(const cached_statement&) = delete;
        auto operator=(const cached_statement&) -> cached_statement& = delete;

        cached_statement(cached_statement&& other) noexcept
            : state_(std::move(other.state_)),
              slot_(std::move(other.slot_)),
              stmt_(other.stmt_) {
            other.stmt_ = nullptr;
        }

        auto operator=(cached_statement&& other) noexcept -> cached_statement& {
            if (this != &other) {
                reset_and_release();
                state_ = std::move(other.state_);
                slot_ = std::move(other.slot_);
                stmt_ = other.stmt_;
                other.stmt_ = nullptr;
            }
            return *this;
        }

        [[nodiscard]] auto get() const noexcept -> sqlite3_stmt* {
            return stmt_;
        }

        [[nodiscard]] explicit operator bool() const noexcept {
            return stmt_ != nullptr;
        }

        auto bind_int(int index, int value) noexcept -> int {
            return sqlite3_bind_int(stmt_, index, value);
        }

        auto bind_int64(int index, int64_t value) noexcept -> int {
            return sqlite3_bind_int64(stmt_, index, value);
        }

        auto bind_null(int index) noexcept -> int {
            return sqlite3_bind_null(stmt_, index);
        }

        auto bind_opt_int(int index, std::optional<int> value) noexcept -> int {
            return value.has_value()
                       ? sqlite3_bind_int(stmt_, index, *value)
                       : sqlite3_bind_null(stmt_, index);
        }

        /// Caller must ensure @p text backing storage outlives this guard.
        auto bind_text_static(int index, std::string_view text) noexcept -> int {
            return sqlite3_bind_text(stmt_, index,
                                     text.empty() ? "" : text.data(),
                                     static_cast<int>(text.size()),
                                     SQLITE_STATIC);
        }

        auto bind_text_transient(int index, std::string_view text) noexcept -> int {
            return sqlite3_bind_text(stmt_, index,
                                     text.empty() ? "" : text.data(),
                                     static_cast<int>(text.size()),
                                     SQLITE_TRANSIENT);
        }

    private:
        void reset_and_release() noexcept {
            if (stmt_ == nullptr) {
                return;
            }
            sqlite3_stmt* s = stmt_;
            stmt_ = nullptr;
            sqlite3_clear_bindings(s);
            const int reset_rc = sqlite3_reset(s);
            if (reset_rc == SQLITE_OK && state_ && slot_) {
                std::lock_guard<std::mutex> lock(state_->mutex);
                if (!state_->closed && slot_->alive && state_->max_entries > 0) {
                    slot_->idle.push_back(s);
                    state_.reset();
                    slot_.reset();
                    return;
                }
            }
            sqlite3_finalize(s);
            state_.reset();
            slot_.reset();
        }

        std::shared_ptr<cache_state> state_;
        std::shared_ptr<cache_slot> slot_;
        sqlite3_stmt* stmt_{nullptr};
    };

    explicit sqlite_statement_cache(sqlite3* db = nullptr,
                                    std::size_t max_entries = 64)
        : state_(std::make_shared<cache_state>()) {
        state_->db = db;
        state_->max_entries = max_entries;
        state_->closed = (db == nullptr);
    }

    ~sqlite_statement_cache() { finalize_all(); }

    sqlite_statement_cache(const sqlite_statement_cache&) = delete;
    auto operator=(const sqlite_statement_cache&)
        -> sqlite_statement_cache& = delete;

    void reset_handle(sqlite3* db) noexcept {
        if (!state_) {
            return;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->finalize_all_locked();
        state_->db = db;
        state_->closed = (db == nullptr);
        state_->hits = 0;
        state_->misses = 0;
    }

    void finalize_all() noexcept {
        if (!state_) {
            return;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->finalize_all_locked();
    }

    [[nodiscard]] auto acquire(std::string_view sql)
        -> std::pair<cached_statement, int> {
        sqlite3* db_handle = nullptr;
        std::shared_ptr<cache_slot> hit_slot;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->closed || state_->db == nullptr) {
                return {cached_statement{}, SQLITE_MISUSE};
            }
            if (auto it = state_->map.find(sql); it != state_->map.end()) {
                ++state_->hits;
                state_->lru.splice(state_->lru.begin(), state_->lru, it->second);
                auto slot = *it->second;
                if (!slot->idle.empty()) {
                    sqlite3_stmt* stmt = slot->idle.back();
                    slot->idle.pop_back();
                    return {cached_statement{state_, std::move(slot), stmt},
                            SQLITE_OK};
                }
                hit_slot = std::move(slot);
            } else {
                ++state_->misses;
            }
            db_handle = state_->db;
        }

        sqlite3_stmt* stmt = nullptr;
        const int rc = sqlite3_prepare_v2(
            db_handle, sql.data(), static_cast<int>(sql.size()), &stmt, nullptr);
        if (rc != SQLITE_OK) {
            if (stmt != nullptr) {
                sqlite3_finalize(stmt);
            }
            return {cached_statement{}, rc};
        }

        if (hit_slot) {
            return {cached_statement{state_, std::move(hit_slot), stmt},
                    SQLITE_OK};
        }

        auto new_slot = std::make_shared<cache_slot>();
        new_slot->sql = std::string(sql);
        new_slot->idle.reserve(2);

        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->closed || state_->max_entries == 0) {
                new_slot->alive = false;
                return {cached_statement{state_, std::move(new_slot), stmt},
                        SQLITE_OK};
            }
            if (auto it = state_->map.find(sql); it != state_->map.end()) {
                state_->lru.splice(state_->lru.begin(), state_->lru, it->second);
                return {cached_statement{state_, *it->second, stmt}, SQLITE_OK};
            }
            if (state_->lru.size() >= state_->max_entries) {
                auto& victim = state_->lru.back();
                state_->map.erase(victim->sql);
                victim->alive = false;
                for (sqlite3_stmt* s : victim->idle) {
                    if (s != nullptr) {
                        sqlite3_finalize(s);
                    }
                }
                victim->idle.clear();
                state_->lru.pop_back();
            }
            state_->lru.push_front(new_slot);
            state_->map.emplace(new_slot->sql, state_->lru.begin());
        }

        return {cached_statement{state_, std::move(new_slot), stmt}, SQLITE_OK};
    }

    [[nodiscard]] auto size() const noexcept -> std::size_t {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->lru.size();
    }

    [[nodiscard]] auto hits() const noexcept -> std::size_t {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->hits;
    }

    [[nodiscard]] auto misses() const noexcept -> std::size_t {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->misses;
    }

private:
    std::shared_ptr<cache_state> state_;
};

/**
 * @brief Pool of WAL read-only SQLite connections with per-connection statement caches.
 */
class sqlite_read_pool {
public:
    struct leased_connection {
        std::unique_lock<std::mutex> lock;
        sqlite3* db{nullptr};
        sqlite_statement_cache* cache{nullptr};
    };

    sqlite_read_pool() = default;
    ~sqlite_read_pool() { close_all(); }

    sqlite_read_pool(const sqlite_read_pool&) = delete;
    auto operator=(const sqlite_read_pool&) -> sqlite_read_pool& = delete;

    auto open(std::string_view db_path,
              std::size_t pool_size,
              int busy_timeout_ms,
              std::size_t cache_size_mb,
              bool mmap_enabled,
              std::size_t mmap_size) -> bool {
        close_all();

        if (db_path.empty() || db_path == ":memory:" ||
            db_path.find("mode=memory") != std::string_view::npos ||
            pool_size == 0) {
            return false;
        }

        const std::string path_str(db_path);
        const std::size_t per_conn_cache_kb =
            (cache_size_mb > 0 ? (std::min)(cache_size_mb, std::size_t{16}) : 4) * 1024;
        const std::string cache_pragma =
            "PRAGMA cache_size = -" + std::to_string(per_conn_cache_kb) + ";";
        const std::string mmap_pragma =
            "PRAGMA mmap_size = " + std::to_string(mmap_size) + ";";

        std::vector<std::unique_ptr<slot>> new_slots;
        new_slots.reserve(pool_size);

        for (std::size_t i = 0; i < pool_size; ++i) {
            sqlite3* ro_db = nullptr;
            const int rc = sqlite3_open_v2(
                path_str.c_str(), &ro_db,
                SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOMUTEX,
                nullptr);
            if (rc != SQLITE_OK || ro_db == nullptr) {
                if (ro_db != nullptr) {
                    sqlite3_close(ro_db);
                }
                for (auto& s : new_slots) {
                    s->cache.finalize_all();
                    if (s->db != nullptr) {
                        sqlite3_close(s->db);
                    }
                }
                return false;
            }

            if (busy_timeout_ms > 0) {
                (void)sqlite3_busy_timeout(ro_db, busy_timeout_ms);
            }
            (void)sqlite3_exec(ro_db, "PRAGMA query_only = ON;", nullptr, nullptr, nullptr);
            (void)sqlite3_exec(ro_db, cache_pragma.c_str(), nullptr, nullptr, nullptr);
            if (mmap_enabled && mmap_size > 0) {
                (void)sqlite3_exec(ro_db, mmap_pragma.c_str(), nullptr, nullptr, nullptr);
            }

            auto s = std::make_unique<slot>();
            s->db = ro_db;
            s->cache.reset_handle(ro_db);
            new_slots.push_back(std::move(s));
        }

        slots_ = std::move(new_slots);
        closed_.store(false, std::memory_order_release);
        return true;
    }

    void close_all() noexcept {
        closed_.store(true, std::memory_order_release);
        for (auto& s : slots_) {
            std::lock_guard<std::mutex> lock(s->mutex);
            s->cache.finalize_all();
            if (s->db != nullptr) {
                sqlite3_close(s->db);
                s->db = nullptr;
            }
        }
        slots_.clear();
    }

    [[nodiscard]] auto acquire() -> std::optional<leased_connection> {
        if (closed_.load(std::memory_order_acquire) || slots_.empty()) {
            return std::nullopt;
        }
        const std::size_t n = slots_.size();
        const std::size_t start =
            next_slot_.fetch_add(1, std::memory_order_relaxed) % n;

        for (std::size_t i = 0; i < n; ++i) {
            auto& s = *slots_[(start + i) % n];
            std::unique_lock<std::mutex> lock(s.mutex, std::try_to_lock);
            if (lock.owns_lock() && s.db != nullptr) {
                return leased_connection{std::move(lock), s.db, &s.cache};
            }
        }

        auto& s = *slots_[start];
        std::unique_lock<std::mutex> lock(s.mutex);
        if (closed_.load(std::memory_order_acquire) || s.db == nullptr) {
            return std::nullopt;
        }
        return leased_connection{std::move(lock), s.db, &s.cache};
    }

    [[nodiscard]] auto size() const noexcept -> std::size_t {
        return slots_.size();
    }

private:
    struct slot {
        std::mutex mutex;
        sqlite3* db{nullptr};
        sqlite_statement_cache cache;
    };

    std::vector<std::unique_ptr<slot>> slots_;
    std::atomic<std::size_t> next_slot_{0};
    std::atomic<bool> closed_{true};
};

/**
 * @brief Execution context providing writer statement cache and WAL read pool.
 */
struct sqlite_access_context {
    struct read_handle {
        std::optional<sqlite_read_pool::leased_connection> pooled;
        sqlite3* db{nullptr};
        sqlite_statement_cache* cache{nullptr};
    };

    sqlite3* writer_db{nullptr};
    sqlite_statement_cache* writer_cache{nullptr};
    sqlite_read_pool* read_pool{nullptr};
    const std::atomic<bool>* in_tx{nullptr};
    std::mutex* tx_mutex{nullptr};
    const std::thread::id* tx_thread{nullptr};

    [[nodiscard]] auto in_transaction_on_this_thread() const noexcept -> bool {
        if (in_tx == nullptr || !in_tx->load(std::memory_order_acquire)) {
            return false;
        }
        if (tx_mutex == nullptr || tx_thread == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(*tx_mutex);
        return *tx_thread == std::this_thread::get_id();
    }

    [[nodiscard]] auto acquire_reader() const -> read_handle {
        if (!in_transaction_on_this_thread() && read_pool != nullptr) {
            if (auto leased = read_pool->acquire(); leased.has_value()) {
                auto* ro_db = leased->db;
                auto* ro_cache = leased->cache;
                return read_handle{std::move(leased), ro_db, ro_cache};
            }
        }
        return read_handle{std::nullopt, writer_db, writer_cache};
    }
};

/**
 * @brief Extract non-null UTF-8 text column from prepared statement.
 */
[[nodiscard]] inline auto column_text(sqlite3_stmt* stmt, int col)
    -> std::string {
    const auto* text =
        reinterpret_cast<const char*>(sqlite3_column_text(stmt, col));
    return text != nullptr ? std::string(text) : std::string{};
}

/**
 * @brief Parse SQLite UTC datetime string ('YYYY-MM-DD HH:MM:SS').
 */
[[nodiscard]] inline auto parse_utc_datetime(const char* str)
    -> std::chrono::system_clock::time_point {
    if (str == nullptr || *str == '\0') {
        return {};
    }
    std::tm tm{};
    if (std::sscanf(str, "%d-%d-%d %d:%d:%d", &tm.tm_year, &tm.tm_mon,
                    &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) {
        return {};
    }
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
#ifdef _WIN32
    const auto time = _mkgmtime(&tm);
#else
    const auto time = timegm(&tm);
#endif
    return std::chrono::system_clock::from_time_t(time);
}

}  // namespace kcenon::pacs::storage::detail
