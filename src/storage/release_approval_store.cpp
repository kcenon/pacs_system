// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file release_approval_store.cpp
 * @brief Implementation of dedicated FULL-sync PHI release approval store
 */

#include "kcenon/pacs/storage/release_approval_store.h"

#include <kcenon/pacs/compat/format.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <thread>

namespace kcenon::pacs::storage {
namespace {

using kcenon::common::make_error;
using kcenon::common::ok;
using namespace kcenon::pacs::error_codes;

[[nodiscard]] auto current_epoch_seconds() noexcept -> int64_t {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] auto column_text(sqlite3_stmt* stmt, int col) -> std::string {
    const auto* txt =
        reinterpret_cast<const char*>(sqlite3_column_text(stmt, col));
    return txt != nullptr ? std::string(txt) : std::string{};
}

[[nodiscard]] auto exec_sql(sqlite3* db, const char* sql) -> VoidResult {
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        const std::string msg =
            err != nullptr ? std::string(err)
                           : std::string(sqlite3_errmsg(db));
        sqlite3_free(err);
        return make_error<std::monostate>(rc, msg, "storage");
    }
    return ok();
}

[[nodiscard]] auto query_pragma_int(sqlite3* db, const char* pragma_sql)
    -> Result<int> {
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db, pragma_sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK || stmt == nullptr) {
        return make_error<int>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to prepare pragma: {}",
                                         sqlite3_errmsg(db)),
            "storage");
    }
    const int step_rc = sqlite3_step(stmt);
    int value = -1;
    if (step_rc == SQLITE_ROW) {
        value = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    if (step_rc != SQLITE_ROW) {
        return make_error<int>(
            database_query_error, "Pragma returned no row", "storage");
    }
    return ok(value);
}

[[nodiscard]] auto query_pragma_string(sqlite3* db, const char* pragma_sql)
    -> Result<std::string> {
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db, pragma_sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK || stmt == nullptr) {
        return make_error<std::string>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to prepare pragma: {}",
                                         sqlite3_errmsg(db)),
            "storage");
    }
    const int step_rc = sqlite3_step(stmt);
    std::string value;
    if (step_rc == SQLITE_ROW) {
        value = column_text(stmt, 0);
    }
    sqlite3_finalize(stmt);
    if (step_rc != SQLITE_ROW) {
        return make_error<std::string>(
            database_query_error, "Pragma returned no row", "storage");
    }
    for (char& ch : value) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return ok(std::move(value));
}

struct stmt_guard {
    sqlite3_stmt* stmt{nullptr};
    ~stmt_guard() {
        if (stmt != nullptr) {
            sqlite3_finalize(stmt);
        }
    }
    stmt_guard(const stmt_guard&) = delete;
    auto operator=(const stmt_guard&) -> stmt_guard& = delete;
    stmt_guard() = default;
};

struct immediate_tx_guard {
    sqlite3* db{nullptr};
    bool active{false};

    explicit immediate_tx_guard(sqlite3* handle) : db(handle) {}
    ~immediate_tx_guard() { rollback(); }

    immediate_tx_guard(const immediate_tx_guard&) = delete;
    auto operator=(const immediate_tx_guard&) -> immediate_tx_guard& = delete;

    [[nodiscard]] auto begin() -> VoidResult {
        auto r = exec_sql(db, "BEGIN IMMEDIATE;");
        if (r.is_ok()) {
            active = true;
        }
        return r;
    }

    [[nodiscard]] auto commit() -> VoidResult {
        if (!active) {
            return ok();
        }
        auto r = exec_sql(db, "COMMIT;");
        if (r.is_ok()) {
            active = false;
        }
        return r;
    }

    void rollback() noexcept {
        if (active && db != nullptr) {
            (void)sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
            active = false;
        }
    }
};

// Self-contained RFC 6234 SHA-256 implementation (no external crypto dependency)
class sha256_hasher {
public:
    void update(const uint8_t* data, size_t len) noexcept {
        for (size_t i = 0; i < len; ++i) {
            buffer_[buf_len_++] = data[i];
            if (buf_len_ == 64) {
                transform(buffer_.data());
                bit_len_ += 512;
                buf_len_ = 0;
            }
        }
    }

    void update(std::string_view sv) noexcept {
        update(reinterpret_cast<const uint8_t*>(sv.data()), sv.size());
    }

    [[nodiscard]] auto finalize_hex() -> std::string {
        const uint64_t total_bits = bit_len_ + static_cast<uint64_t>(buf_len_) * 8;
        buffer_[buf_len_++] = 0x80;
        if (buf_len_ > 56) {
            while (buf_len_ < 64) {
                buffer_[buf_len_++] = 0x00;
            }
            transform(buffer_.data());
            buf_len_ = 0;
        }
        while (buf_len_ < 56) {
            buffer_[buf_len_++] = 0x00;
        }
        for (int i = 7; i >= 0; --i) {
            buffer_[buf_len_++] =
                static_cast<uint8_t>((total_bits >> (i * 8)) & 0xFFu);
        }
        transform(buffer_.data());

        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (uint32_t word : state_) {
            for (int shift = 28; shift >= 0; shift -= 4) {
                out.push_back(kHex[(word >> shift) & 0x0Fu]);
            }
        }
        return out;
    }

private:
    static constexpr auto rotr(uint32_t x, uint32_t n) noexcept -> uint32_t {
        return (x >> n) | (x << (32u - n));
    }

    void transform(const uint8_t block[64]) noexcept {
        static constexpr std::array<uint32_t, 64> kK = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
            0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
            0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
            0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
            0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
            0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
            0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
            0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
            0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
            0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
            0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

        std::array<uint32_t, 64> w{};
        for (size_t i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (size_t i = 16; i < 64; ++i) {
            const uint32_t s0 =
                rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 =
                rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state_[0];
        uint32_t b = state_[1];
        uint32_t c = state_[2];
        uint32_t d = state_[3];
        uint32_t e = state_[4];
        uint32_t f = state_[5];
        uint32_t g = state_[6];
        uint32_t h = state_[7];

        for (size_t i = 0; i < 64; ++i) {
            const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = h + s1 + ch + kK[i] + w[i];
            const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = s0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
        state_[5] += f;
        state_[6] += g;
        state_[7] += h;
    }

    std::array<uint32_t, 8> state_{0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                                   0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                                   0x1f83d9abu, 0x5be0cd19u};
    std::array<uint8_t, 64> buffer_{};
    size_t buf_len_{0};
    uint64_t bit_len_{0};
};

[[nodiscard]] auto contains_forbidden_secret_marker(std::string_view sv)
    -> bool {
    return sv.find("Bearer ") != std::string_view::npos ||
           sv.find("bearer ") != std::string_view::npos;
}

[[nodiscard]] auto current_schema_version(sqlite3* db) -> Result<int> {
    if (auto r = exec_sql(
            db,
            "CREATE TABLE IF NOT EXISTS release_schema_migrations ("
            "  version INTEGER PRIMARY KEY,"
            "  description TEXT NOT NULL,"
            "  applied_at INTEGER NOT NULL"
            ");");
        r.is_err()) {
        return make_error<int>(
            database_migration_error, r.error().message, "storage");
    }

    stmt_guard stmt;
    const int rc = sqlite3_prepare_v2(
        db, "SELECT COALESCE(MAX(version), 0) FROM release_schema_migrations;",
        -1, &stmt.stmt, nullptr);
    if (rc != SQLITE_OK) {
        return make_error<int>(
            database_migration_error, sqlite3_errmsg(db), "storage");
    }
    const int step_rc = sqlite3_step(stmt.stmt);
    if (step_rc != SQLITE_ROW) {
        return make_error<int>(
            database_migration_error, "Failed to query schema version",
            "storage");
    }
    return ok(sqlite3_column_int(stmt.stmt, 0));
}

[[nodiscard]] auto run_migrations(
    sqlite3* db,
    int max_version,
    const std::shared_ptr<release_store_fault_injector>& fault_injector)
    -> Result<int> {
    auto ver_res = current_schema_version(db);
    if (ver_res.is_err()) {
        return ver_res;
    }
    int version = ver_res.value();

    if (version < 1 && max_version >= 1) {
        immediate_tx_guard tx(db);
        if (auto r = tx.begin(); r.is_err()) {
            return make_error<int>(
                database_migration_error, r.error().message, "storage");
        }

        static constexpr const char* kV1Sql = R"(
            CREATE TABLE IF NOT EXISTS release_approvals (
                approval_pk             INTEGER PRIMARY KEY AUTOINCREMENT,
                release_ref             TEXT NOT NULL UNIQUE,
                event_key               TEXT NOT NULL UNIQUE,
                operation_ref           TEXT NOT NULL,
                attempt_id              TEXT NOT NULL,
                subject                 TEXT NOT NULL,
                session_id              TEXT NOT NULL,
                recipient               TEXT NOT NULL,
                purpose                 TEXT NOT NULL,
                policy_revision         TEXT NOT NULL,
                operation_kind          TEXT NOT NULL
                    CHECK (operation_kind IN ('counts', 'list', 'detail')),
                snapshot_id             INTEGER NOT NULL,
                scope_digest            TEXT NOT NULL,
                created_at_epoch_s      INTEGER NOT NULL,
                expires_at_epoch_s      INTEGER NOT NULL,
                retention_until_epoch_s INTEGER NOT NULL,
                remote_receipt_state    TEXT NOT NULL DEFAULT 'not_required'
                    CHECK (remote_receipt_state IN
                           ('not_required', 'acknowledged', 'failed', 'timed_out'))
            );

            CREATE TABLE IF NOT EXISTS release_scopes (
                scope_pk        INTEGER PRIMARY KEY AUTOINCREMENT,
                approval_pk     INTEGER NOT NULL
                    REFERENCES release_approvals(approval_pk) ON DELETE CASCADE,
                target_ordinal  INTEGER NOT NULL,
                target_kind     TEXT NOT NULL
                    CHECK (target_kind IN ('aggregate_counts', 'patient_row', 'empty_page')),
                patient_pk      INTEGER,
                patient_count   INTEGER,
                study_count     INTEGER,
                field_mask      TEXT NOT NULL,
                UNIQUE (approval_pk, target_ordinal)
            );

            CREATE INDEX IF NOT EXISTS idx_release_approvals_retention
                ON release_approvals(retention_until_epoch_s);
            CREATE INDEX IF NOT EXISTS idx_release_scopes_approval
                ON release_scopes(approval_pk);
        )";
        if (auto r = exec_sql(db, kV1Sql); r.is_err()) {
            return make_error<int>(
                database_migration_error, r.error().message, "storage");
        }

        stmt_guard rec;
        if (sqlite3_prepare_v2(
                db,
                "INSERT INTO release_schema_migrations "
                "(version, description, applied_at) VALUES (1, ?, ?);",
                -1, &rec.stmt, nullptr) != SQLITE_OK) {
            return make_error<int>(
                database_migration_error, sqlite3_errmsg(db), "storage");
        }
        sqlite3_bind_text(
            rec.stmt, 1, "Create release_approvals and release_scopes", -1,
            SQLITE_STATIC);
        sqlite3_bind_int64(rec.stmt, 2, current_epoch_seconds());
        if (sqlite3_step(rec.stmt) != SQLITE_DONE) {
            return make_error<int>(
                database_migration_error, sqlite3_errmsg(db), "storage");
        }

        if (auto r = tx.commit(); r.is_err()) {
            return make_error<int>(
                database_migration_error, r.error().message, "storage");
        }
        version = 1;
    }

    if (version < 2 && max_version >= 2) {
        immediate_tx_guard tx(db);
        if (auto r = tx.begin(); r.is_err()) {
            return make_error<int>(
                database_migration_error, r.error().message, "storage");
        }

        static constexpr const char* kV2Sql = R"(
            CREATE TABLE IF NOT EXISTS release_outcomes (
                outcome_pk          INTEGER PRIMARY KEY AUTOINCREMENT,
                approval_pk         INTEGER NOT NULL
                    REFERENCES release_approvals(approval_pk) ON DELETE CASCADE,
                attempt_id          TEXT NOT NULL,
                delivery_state      TEXT NOT NULL
                    CHECK (delivery_state IN ('not_sent', 'partial', 'sent', 'unknown')),
                reconcile_required  INTEGER NOT NULL DEFAULT 0,
                bytes_sent          INTEGER NOT NULL DEFAULT 0,
                recorded_at_epoch_s INTEGER NOT NULL,
                outcome_note        TEXT NOT NULL DEFAULT ''
            );

            CREATE INDEX IF NOT EXISTS idx_release_outcomes_approval
                ON release_outcomes(approval_pk, recorded_at_epoch_s);
        )";
        if (auto r = exec_sql(db, kV2Sql); r.is_err()) {
            return make_error<int>(
                database_migration_error, r.error().message, "storage");
        }

        if (fault_injector &&
            fault_injector->hit(release_store_fault::migration_v2_interrupt)) {
            tx.rollback();
            return make_error<int>(
                database_migration_error,
                "Migration v2 interrupted before commit", "storage");
        }

        stmt_guard rec;
        if (sqlite3_prepare_v2(
                db,
                "INSERT INTO release_schema_migrations "
                "(version, description, applied_at) VALUES (2, ?, ?);",
                -1, &rec.stmt, nullptr) != SQLITE_OK) {
            return make_error<int>(
                database_migration_error, sqlite3_errmsg(db), "storage");
        }
        sqlite3_bind_text(rec.stmt, 1, "Add release_outcomes table", -1,
                          SQLITE_STATIC);
        sqlite3_bind_int64(rec.stmt, 2, current_epoch_seconds());
        if (sqlite3_step(rec.stmt) != SQLITE_DONE) {
            return make_error<int>(
                database_migration_error, sqlite3_errmsg(db), "storage");
        }

        if (auto r = tx.commit(); r.is_err()) {
            return make_error<int>(
                database_migration_error, r.error().message, "storage");
        }
        version = 2;
    }

    return ok(version);
}

[[nodiscard]] auto generate_release_ref(std::string_view event_key,
                                        uint64_t seq) -> std::string {
    sha256_hasher h;
    h.update("pacs-release-ref-v2|");
    h.update(event_key);
    h.update("|");
    h.update(std::to_string(seq));
    return "rel_" + h.finalize_hex().substr(0, 32);
}

}  // namespace

auto to_string(release_operation_kind kind) noexcept -> std::string_view {
    switch (kind) {
        case release_operation_kind::counts:
            return "counts";
        case release_operation_kind::list:
            return "list";
        case release_operation_kind::detail:
            return "detail";
    }
    return "counts";
}

auto to_string(release_target_kind kind) noexcept -> std::string_view {
    switch (kind) {
        case release_target_kind::aggregate_counts:
            return "aggregate_counts";
        case release_target_kind::patient_row:
            return "patient_row";
        case release_target_kind::empty_page:
            return "empty_page";
    }
    return "patient_row";
}

auto to_string(release_delivery_state state) noexcept -> std::string_view {
    switch (state) {
        case release_delivery_state::not_sent:
            return "not_sent";
        case release_delivery_state::partial:
            return "partial";
        case release_delivery_state::sent:
            return "sent";
        case release_delivery_state::unknown:
            return "unknown";
    }
    return "unknown";
}

void release_store_fault_injector::arm(release_store_fault fault,
                                       bool one_shot) noexcept {
    one_shot_.store(one_shot, std::memory_order_release);
    armed_fault_.store(static_cast<size_t>(fault), std::memory_order_release);
}

void release_store_fault_injector::clear() noexcept {
    armed_fault_.store(static_cast<size_t>(release_store_fault::none),
                       std::memory_order_release);
}

auto release_store_fault_injector::hit(release_store_fault fault) noexcept
    -> bool {
    const size_t target = static_cast<size_t>(fault);
    if (target == 0 || target >= static_cast<size_t>(release_store_fault::count)) {
        return false;
    }
    if (one_shot_.load(std::memory_order_acquire)) {
        size_t expected = target;
        if (armed_fault_.compare_exchange_strong(
                expected, static_cast<size_t>(release_store_fault::none),
                std::memory_order_acq_rel)) {
            hit_counts_[target].fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
        return false;
    }
    if (armed_fault_.load(std::memory_order_acquire) == target) {
        hit_counts_[target].fetch_add(1, std::memory_order_acq_rel);
        return true;
    }
    return false;
}

auto release_store_fault_injector::hit_count(
    release_store_fault fault) const noexcept -> size_t {
    const size_t idx = static_cast<size_t>(fault);
    if (idx >= static_cast<size_t>(release_store_fault::count)) {
        return 0;
    }
    return hit_counts_[idx].load(std::memory_order_acquire);
}

auto release_approval_store::compute_scope_digest(
    const release_approval_request& request) -> std::string {
    sha256_hasher h;
    h.update("v2|");
    h.update(request.subject);
    h.update("|");
    h.update(request.session_id);
    h.update("|");
    h.update(request.recipient);
    h.update("|");
    h.update(request.purpose);
    h.update("|");
    h.update(request.policy_revision);
    h.update("|");
    h.update(to_string(request.operation));
    h.update("|");
    h.update(std::to_string(request.snapshot_id));
    h.update("|n=");
    h.update(std::to_string(request.targets.size()));
    for (const auto& t : request.targets) {
        h.update("|t=");
        h.update(to_string(t.kind));
        h.update(",pk=");
        h.update(t.patient_pk.has_value() ? std::to_string(*t.patient_pk) : "-");
        h.update(",pc=");
        h.update(t.patient_count.has_value()
                     ? std::to_string(*t.patient_count)
                     : "-");
        h.update(",sc=");
        h.update(t.study_count.has_value() ? std::to_string(*t.study_count)
                                           : "-");
        h.update(",fm=");
        h.update(t.field_mask);
    }
    return h.finalize_hex();
}

auto release_approval_store::open(const release_approval_store_config& config)
    -> Result<std::unique_ptr<release_approval_store>> {
    if (config.fault_injector &&
        config.fault_injector->hit(release_store_fault::open_failure)) {
        return make_error<std::unique_ptr<release_approval_store>>(
            database_open_error, "Injected approval store open failure",
            "storage");
    }

    if (config.db_path.empty()) {
        return make_error<std::unique_ptr<release_approval_store>>(
            database_open_error,
            "release_approvals.db path must be explicitly configured",
            "storage");
    }
    const std::string path_str = config.db_path.string();
    if (path_str == ":memory:" ||
        path_str.find("mode=memory") != std::string::npos) {
        return make_error<std::unique_ptr<release_approval_store>>(
            database_open_error,
            "release_approvals.db must be file-backed for FULL sync durability",
            "storage");
    }

    if (!config.forbidden_shared_db_path.empty()) {
        std::error_code ec1;
        std::error_code ec2;
        const auto canon_target =
            std::filesystem::weakly_canonical(config.db_path, ec1);
        const auto canon_forbidden = std::filesystem::weakly_canonical(
            config.forbidden_shared_db_path, ec2);
        if (!ec1 && !ec2 && canon_target == canon_forbidden) {
            return make_error<std::unique_ptr<release_approval_store>>(
                database_open_error,
                "release_approvals.db must be physically isolated from index.db",
                "storage");
        }
    }

    const auto parent = config.db_path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        if (!std::filesystem::exists(parent, ec) ||
            !std::filesystem::is_directory(parent, ec)) {
            return make_error<std::unique_ptr<release_approval_store>>(
                database_open_error,
                "Parent directory for release_approvals.db does not exist",
                "storage");
        }
    }

    sqlite3* db = nullptr;
    const int open_rc = sqlite3_open_v2(
        path_str.c_str(), &db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        nullptr);
    if (open_rc != SQLITE_OK || db == nullptr) {
        const std::string msg =
            db != nullptr ? std::string(sqlite3_errmsg(db))
                          : std::string("Failed to open release_approvals.db");
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return make_error<std::unique_ptr<release_approval_store>>(
            database_open_error, msg, "storage");
    }

    if (config.busy_timeout_ms > 0) {
        (void)sqlite3_busy_timeout(db, config.busy_timeout_ms);
    }

    auto fail_close = [&](int code, const std::string& msg) {
        sqlite3_close(db);
        return make_error<std::unique_ptr<release_approval_store>>(
            code, msg, "storage");
    };

    if (auto r = exec_sql(db, "PRAGMA foreign_keys = ON;"); r.is_err()) {
        return fail_close(database_open_error, r.error().message);
    }
    auto fk_val = query_pragma_int(db, "PRAGMA foreign_keys;");
    if (fk_val.is_err() || fk_val.value() != 1) {
        return fail_close(database_open_error,
                          "Failed to verify PRAGMA foreign_keys == 1");
    }

    if (auto r = exec_sql(db, "PRAGMA journal_mode = WAL;"); r.is_err()) {
        return fail_close(database_open_error, r.error().message);
    }
    auto jm_val = query_pragma_string(db, "PRAGMA journal_mode;");
    if (jm_val.is_err() || jm_val.value() != "wal") {
        return fail_close(database_open_error,
                          "Failed to verify PRAGMA journal_mode == wal");
    }

    if (auto r = exec_sql(db, "PRAGMA synchronous = FULL;"); r.is_err()) {
        return fail_close(database_open_error, r.error().message);
    }
    auto sync_val = query_pragma_int(db, "PRAGMA synchronous;");
    if (sync_val.is_err() || sync_val.value() < 2) {
        return fail_close(database_open_error,
                          "Failed to verify PRAGMA synchronous == 2 (FULL)");
    }

    const int target_ver =
        (std::max)(1, (std::min)(config.max_schema_version, kLatestSchemaVersion));
    auto mig_res = run_migrations(db, target_ver, config.fault_injector);
    if (mig_res.is_err()) {
        return fail_close(mig_res.error().code, mig_res.error().message);
    }

    return ok(std::unique_ptr<release_approval_store>(
        new release_approval_store(db, config, sync_val.value(), jm_val.value(),
                                   true, mig_res.value())));
}

release_approval_store::release_approval_store(
    sqlite3* db,
    release_approval_store_config config,
    int sync_mode,
    std::string journal_mode,
    bool fk_enabled,
    int schema_ver)
    : db_(db),
      config_(std::move(config)),
      verified_sync_mode_(sync_mode),
      verified_journal_mode_(std::move(journal_mode)),
      verified_fk_(fk_enabled),
      schema_version_(schema_ver) {}

release_approval_store::~release_approval_store() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

auto release_approval_store::record_approval(
    const release_approval_request& request)
    -> Result<release_approval_receipt> {
    if (request.event_key.empty() || request.operation_ref.empty() ||
        request.attempt_id.empty() || request.subject.empty() ||
        request.session_id.empty() || request.recipient.empty() ||
        request.purpose.empty() || request.policy_revision.empty() ||
        request.targets.empty()) {
        return make_error<release_approval_receipt>(
            phi_invalid_parameter,
            "Release approval request missing required fields or target scope",
            "storage");
    }

    if (contains_forbidden_secret_marker(request.event_key) ||
        contains_forbidden_secret_marker(request.operation_ref) ||
        contains_forbidden_secret_marker(request.subject) ||
        contains_forbidden_secret_marker(request.session_id) ||
        contains_forbidden_secret_marker(request.recipient) ||
        contains_forbidden_secret_marker(request.purpose)) {
        return make_error<release_approval_receipt>(
            phi_invalid_parameter,
            "Release approval metadata must not contain raw bearer tokens",
            "storage");
    }

    const std::string digest = compute_scope_digest(request);
    const int64_t now_s =
        request.now_epoch_s > 0 ? request.now_epoch_s : current_epoch_seconds();
    const int64_t retention_until_s =
        now_s + static_cast<int64_t>(config_.retention_ttl.count());

    release_approval_receipt receipt;
    release_approval_summary summary_for_collector;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (db_ == nullptr) {
            return make_error<release_approval_receipt>(
                phi_approval_unavailable, "Approval store is closed",
                "storage");
        }

        immediate_tx_guard tx(db_);
        if (auto b = tx.begin(); b.is_err()) {
            return make_error<release_approval_receipt>(
                phi_approval_unavailable, b.error().message, "storage");
        }

        // Check event_key deduplication / conflict inside IMMEDIATE tx
        {
            stmt_guard find_stmt;
            const int prep = sqlite3_prepare_v2(
                db_,
                "SELECT approval_pk, release_ref, scope_digest, "
                "       remote_receipt_state, created_at_epoch_s, "
                "       expires_at_epoch_s, retention_until_epoch_s "
                "FROM release_approvals WHERE event_key = ?;",
                -1, &find_stmt.stmt, nullptr);
            if (prep != SQLITE_OK) {
                return make_error<release_approval_receipt>(
                    phi_approval_unavailable, sqlite3_errmsg(db_), "storage");
            }
            sqlite3_bind_text(find_stmt.stmt, 1, request.event_key.data(),
                              static_cast<int>(request.event_key.size()),
                              SQLITE_STATIC);

            const int step_rc = sqlite3_step(find_stmt.stmt);
            if (step_rc == SQLITE_ROW) {
                const int64_t existing_pk = sqlite3_column_int64(find_stmt.stmt, 0);
                const std::string existing_ref = column_text(find_stmt.stmt, 1);
                const std::string existing_digest =
                    column_text(find_stmt.stmt, 2);
                const std::string existing_remote =
                    column_text(find_stmt.stmt, 3);
                const int64_t existing_created =
                    sqlite3_column_int64(find_stmt.stmt, 4);
                const int64_t existing_expires =
                    sqlite3_column_int64(find_stmt.stmt, 5);
                const int64_t existing_retention =
                    sqlite3_column_int64(find_stmt.stmt, 6);

                if (existing_digest != digest) {
                    tx.rollback();
                    return make_error<release_approval_receipt>(
                        phi_conflict,
                        "Conflicting scope submitted for existing event_key",
                        "storage");
                }

                receipt.approval_pk = existing_pk;
                receipt.release_ref = existing_ref;
                receipt.event_key = request.event_key;
                receipt.scope_digest = existing_digest;
                receipt.deduplicated = true;

                summary_for_collector.approval_pk = existing_pk;
                summary_for_collector.release_ref = existing_ref;
                summary_for_collector.event_key = request.event_key;
                summary_for_collector.operation_ref = request.operation_ref;
                summary_for_collector.attempt_id = request.attempt_id;
                summary_for_collector.subject = request.subject;
                summary_for_collector.session_id = request.session_id;
                summary_for_collector.recipient = request.recipient;
                summary_for_collector.purpose = request.purpose;
                summary_for_collector.policy_revision = request.policy_revision;
                summary_for_collector.operation_kind =
                    std::string(to_string(request.operation));
                summary_for_collector.snapshot_id = request.snapshot_id;
                summary_for_collector.scope_digest = existing_digest;
                summary_for_collector.created_at_epoch_s = existing_created;
                summary_for_collector.expires_at_epoch_s = existing_expires;
                summary_for_collector.retention_until_epoch_s =
                    existing_retention;
                summary_for_collector.remote_receipt_state = existing_remote;
            } else if (step_rc != SQLITE_DONE) {
                return make_error<release_approval_receipt>(
                    phi_approval_unavailable, sqlite3_errmsg(db_), "storage");
            }
        }

        if (!receipt.deduplicated) {
            if (config_.fault_injector &&
                config_.fault_injector->hit(release_store_fault::short_write)) {
                tx.rollback();
                return make_error<release_approval_receipt>(
                    phi_approval_unavailable,
                    "Injected short write before approval commit", "storage");
            }
            if (config_.fault_injector &&
                config_.fault_injector->hit(release_store_fault::storage_full)) {
                tx.rollback();
                return make_error<release_approval_receipt>(
                    phi_approval_unavailable,
                    "Injected storage full (SQLITE_FULL) before approval commit",
                    "storage");
            }

            const std::string release_ref = generate_release_ref(
                request.event_key,
                ref_counter_.fetch_add(1, std::memory_order_relaxed));
            const std::string op_str(to_string(request.operation));
            const char* initial_remote =
                config_.require_remote_collector_receipt ? "acknowledged"
                                                         : "not_required";

            int64_t inserted_pk = 0;
            {
                stmt_guard ins;
                const int prep = sqlite3_prepare_v2(
                    db_,
                    "INSERT INTO release_approvals ("
                    "  release_ref, event_key, operation_ref, attempt_id, "
                    "  subject, session_id, recipient, purpose, "
                    "  policy_revision, operation_kind, snapshot_id, "
                    "  scope_digest, created_at_epoch_s, expires_at_epoch_s, "
                    "  retention_until_epoch_s, remote_receipt_state"
                    ") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
                    -1, &ins.stmt, nullptr);
                if (prep != SQLITE_OK) {
                    return make_error<release_approval_receipt>(
                        phi_approval_unavailable, sqlite3_errmsg(db_),
                        "storage");
                }
                sqlite3_bind_text(ins.stmt, 1, release_ref.data(),
                                  static_cast<int>(release_ref.size()),
                                  SQLITE_STATIC);
                sqlite3_bind_text(ins.stmt, 2, request.event_key.data(),
                                  static_cast<int>(request.event_key.size()),
                                  SQLITE_STATIC);
                sqlite3_bind_text(ins.stmt, 3, request.operation_ref.data(),
                                  static_cast<int>(request.operation_ref.size()),
                                  SQLITE_STATIC);
                sqlite3_bind_text(ins.stmt, 4, request.attempt_id.data(),
                                  static_cast<int>(request.attempt_id.size()),
                                  SQLITE_STATIC);
                sqlite3_bind_text(ins.stmt, 5, request.subject.data(),
                                  static_cast<int>(request.subject.size()),
                                  SQLITE_STATIC);
                sqlite3_bind_text(ins.stmt, 6, request.session_id.data(),
                                  static_cast<int>(request.session_id.size()),
                                  SQLITE_STATIC);
                sqlite3_bind_text(ins.stmt, 7, request.recipient.data(),
                                  static_cast<int>(request.recipient.size()),
                                  SQLITE_STATIC);
                sqlite3_bind_text(ins.stmt, 8, request.purpose.data(),
                                  static_cast<int>(request.purpose.size()),
                                  SQLITE_STATIC);
                sqlite3_bind_text(
                    ins.stmt, 9, request.policy_revision.data(),
                    static_cast<int>(request.policy_revision.size()),
                    SQLITE_STATIC);
                sqlite3_bind_text(ins.stmt, 10, op_str.data(),
                                  static_cast<int>(op_str.size()),
                                  SQLITE_STATIC);
                sqlite3_bind_int64(ins.stmt, 11,
                                   static_cast<int64_t>(request.snapshot_id));
                sqlite3_bind_text(ins.stmt, 12, digest.data(),
                                  static_cast<int>(digest.size()),
                                  SQLITE_STATIC);
                sqlite3_bind_int64(ins.stmt, 13, now_s);
                sqlite3_bind_int64(ins.stmt, 14, request.expires_at_epoch_s);
                sqlite3_bind_int64(ins.stmt, 15, retention_until_s);
                sqlite3_bind_text(ins.stmt, 16, initial_remote, -1,
                                  SQLITE_STATIC);

                if (sqlite3_step(ins.stmt) != SQLITE_DONE) {
                    return make_error<release_approval_receipt>(
                        phi_approval_unavailable, sqlite3_errmsg(db_),
                        "storage");
                }
                inserted_pk = sqlite3_last_insert_rowid(db_);
            }

            {
                stmt_guard scope_ins;
                const int prep = sqlite3_prepare_v2(
                    db_,
                    "INSERT INTO release_scopes ("
                    "  approval_pk, target_ordinal, target_kind, patient_pk, "
                    "  patient_count, study_count, field_mask"
                    ") VALUES (?, ?, ?, ?, ?, ?, ?);",
                    -1, &scope_ins.stmt, nullptr);
                if (prep != SQLITE_OK) {
                    return make_error<release_approval_receipt>(
                        phi_approval_unavailable, sqlite3_errmsg(db_),
                        "storage");
                }

                for (size_t i = 0; i < request.targets.size(); ++i) {
                    const auto& t = request.targets[i];
                    const std::string kind_str(to_string(t.kind));
                    sqlite3_reset(scope_ins.stmt);
                    sqlite3_clear_bindings(scope_ins.stmt);

                    sqlite3_bind_int64(scope_ins.stmt, 1, inserted_pk);
                    sqlite3_bind_int64(scope_ins.stmt, 2,
                                       static_cast<int64_t>(i));
                    sqlite3_bind_text(scope_ins.stmt, 3, kind_str.data(),
                                      static_cast<int>(kind_str.size()),
                                      SQLITE_STATIC);
                    if (t.patient_pk.has_value()) {
                        sqlite3_bind_int64(scope_ins.stmt, 4, *t.patient_pk);
                    } else {
                        sqlite3_bind_null(scope_ins.stmt, 4);
                    }
                    if (t.patient_count.has_value()) {
                        sqlite3_bind_int64(
                            scope_ins.stmt, 5,
                            static_cast<int64_t>(*t.patient_count));
                    } else {
                        sqlite3_bind_null(scope_ins.stmt, 5);
                    }
                    if (t.study_count.has_value()) {
                        sqlite3_bind_int64(
                            scope_ins.stmt, 6,
                            static_cast<int64_t>(*t.study_count));
                    } else {
                        sqlite3_bind_null(scope_ins.stmt, 6);
                    }
                    sqlite3_bind_text(scope_ins.stmt, 7, t.field_mask.data(),
                                      static_cast<int>(t.field_mask.size()),
                                      SQLITE_STATIC);

                    if (sqlite3_step(scope_ins.stmt) != SQLITE_DONE) {
                        return make_error<release_approval_receipt>(
                            phi_approval_unavailable, sqlite3_errmsg(db_),
                            "storage");
                    }
                }
            }

            if (config_.fault_injector &&
                config_.fault_injector->hit(
                    release_store_fault::commit_failure)) {
                tx.rollback();
                return make_error<release_approval_receipt>(
                    phi_approval_unavailable,
                    "Injected commit failure on approval transaction",
                    "storage");
            }
            if (config_.fault_injector &&
                config_.fault_injector->hit(release_store_fault::sync_failure)) {
                tx.rollback();
                return make_error<release_approval_receipt>(
                    phi_approval_unavailable,
                    "Injected FULL sync failure on approval commit", "storage");
            }

            if (auto c = tx.commit(); c.is_err()) {
                return make_error<release_approval_receipt>(
                    phi_approval_unavailable, c.error().message, "storage");
            }

            receipt.approval_pk = inserted_pk;
            receipt.release_ref = release_ref;
            receipt.event_key = request.event_key;
            receipt.scope_digest = digest;
            receipt.deduplicated = false;

            summary_for_collector.approval_pk = inserted_pk;
            summary_for_collector.release_ref = release_ref;
            summary_for_collector.event_key = request.event_key;
            summary_for_collector.operation_ref = request.operation_ref;
            summary_for_collector.attempt_id = request.attempt_id;
            summary_for_collector.subject = request.subject;
            summary_for_collector.session_id = request.session_id;
            summary_for_collector.recipient = request.recipient;
            summary_for_collector.purpose = request.purpose;
            summary_for_collector.policy_revision = request.policy_revision;
            summary_for_collector.operation_kind = op_str;
            summary_for_collector.snapshot_id = request.snapshot_id;
            summary_for_collector.scope_digest = digest;
            summary_for_collector.created_at_epoch_s = now_s;
            summary_for_collector.expires_at_epoch_s =
                request.expires_at_epoch_s;
            summary_for_collector.retention_until_epoch_s = retention_until_s;
            summary_for_collector.remote_receipt_state = initial_remote;

            if (config_.fault_injector &&
                config_.fault_injector->hit(
                    release_store_fault::ack_lost_after_commit)) {
                if (schema_version_ >= 2) {
                    stmt_guard out_stmt;
                    if (sqlite3_prepare_v2(
                            db_,
                            "INSERT INTO release_outcomes ("
                            "  approval_pk, attempt_id, delivery_state, "
                            "  reconcile_required, bytes_sent, "
                            "  recorded_at_epoch_s, outcome_note"
                            ") VALUES (?, ?, 'unknown', 1, 0, ?, "
                            "'ack_lost_after_commit');",
                            -1, &out_stmt.stmt, nullptr) == SQLITE_OK) {
                        sqlite3_bind_int64(out_stmt.stmt, 1, inserted_pk);
                        sqlite3_bind_text(
                            out_stmt.stmt, 2, request.attempt_id.data(),
                            static_cast<int>(request.attempt_id.size()),
                            SQLITE_STATIC);
                        sqlite3_bind_int64(out_stmt.stmt, 3, now_s);
                        (void)sqlite3_step(out_stmt.stmt);
                    }
                }
                return make_error<release_approval_receipt>(
                    phi_approval_unconfirmed,
                    "Approval commit acknowledgement lost; reconcile by event_key",
                    "storage");
            }
        } else {
            if (auto c = tx.commit(); c.is_err()) {
                return make_error<release_approval_receipt>(
                    phi_approval_unavailable, c.error().message, "storage");
            }
        }
    }

    if (config_.require_remote_collector_receipt) {
        auto mark_remote_state = [&](const char* state_str) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (db_ == nullptr) {
                return;
            }
            stmt_guard upd;
            if (sqlite3_prepare_v2(
                    db_,
                    "UPDATE release_approvals SET remote_receipt_state = ? "
                    "WHERE approval_pk = ?;",
                    -1, &upd.stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(upd.stmt, 1, state_str, -1, SQLITE_STATIC);
                sqlite3_bind_int64(upd.stmt, 2, receipt.approval_pk);
                (void)sqlite3_step(upd.stmt);
            }
        };

        if (config_.fault_injector &&
            config_.fault_injector->hit(release_store_fault::collector_delay)) {
            mark_remote_state("timed_out");
            return make_error<release_approval_receipt>(
                phi_approval_unconfirmed,
                "Remote audit collector receipt timed out", "storage");
        }
        if (!config_.remote_collector) {
            mark_remote_state("failed");
            return make_error<release_approval_receipt>(
                phi_approval_unavailable,
                "Remote audit collector is required but not configured",
                "storage");
        }

        const auto started = std::chrono::steady_clock::now();
        auto remote_res = config_.remote_collector(summary_for_collector);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
        if (remote_res.is_err()) {
            mark_remote_state("failed");
            return make_error<release_approval_receipt>(
                phi_approval_unavailable, remote_res.error().message,
                "storage");
        }
        if (elapsed > config_.collector_timeout) {
            mark_remote_state("timed_out");
            return make_error<release_approval_receipt>(
                phi_approval_unconfirmed,
                "Remote audit collector receipt exceeded timeout", "storage");
        }
        mark_remote_state("acknowledged");
    }

    return ok(std::move(receipt));
}

auto release_approval_store::record_delivery_outcome(
    std::string_view release_ref,
    const release_outcome_update& update) -> VoidResult {
    if (release_ref.empty() || update.attempt_id.empty()) {
        return make_error<std::monostate>(
            phi_invalid_parameter, "release_ref and attempt_id are required",
            "storage");
    }
    if (contains_forbidden_secret_marker(update.outcome_note)) {
        return make_error<std::monostate>(
            phi_invalid_parameter,
            "Outcome note must not contain raw bearer tokens", "storage");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return make_error<std::monostate>(
            phi_approval_unavailable, "Approval store is closed", "storage");
    }
    if (config_.fault_injector &&
        config_.fault_injector->hit(
            release_store_fault::outcome_write_failure)) {
        return make_error<std::monostate>(
            phi_approval_unconfirmed,
            "Injected outcome write failure before outcome persistence",
            "storage");
    }
    if (schema_version_ < 2) {
        return make_error<std::monostate>(
            database_migration_error,
            "release_outcomes table requires schema version >= 2", "storage");
    }

    int64_t approval_pk = 0;
    {
        stmt_guard find;
        if (sqlite3_prepare_v2(
                db_,
                "SELECT approval_pk FROM release_approvals WHERE release_ref = ?;",
                -1, &find.stmt, nullptr) != SQLITE_OK) {
            return make_error<std::monostate>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }
        sqlite3_bind_text(find.stmt, 1, release_ref.data(),
                          static_cast<int>(release_ref.size()), SQLITE_STATIC);
        const int rc = sqlite3_step(find.stmt);
        if (rc != SQLITE_ROW) {
            return make_error<std::monostate>(
                phi_not_found, "Unknown release_ref", "storage");
        }
        approval_pk = sqlite3_column_int64(find.stmt, 0);
    }

    const int64_t now_s =
        update.now_epoch_s > 0 ? update.now_epoch_s : current_epoch_seconds();
    const std::string state_str(to_string(update.delivery_state));

    immediate_tx_guard tx(db_);
    if (auto b = tx.begin(); b.is_err()) {
        return b;
    }

    {
        stmt_guard ins;
        if (sqlite3_prepare_v2(
                db_,
                "INSERT INTO release_outcomes ("
                "  approval_pk, attempt_id, delivery_state, "
                "  reconcile_required, bytes_sent, recorded_at_epoch_s, "
                "  outcome_note"
                ") VALUES (?, ?, ?, ?, ?, ?, ?);",
                -1, &ins.stmt, nullptr) != SQLITE_OK) {
            return make_error<std::monostate>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }
        sqlite3_bind_int64(ins.stmt, 1, approval_pk);
        sqlite3_bind_text(ins.stmt, 2, update.attempt_id.data(),
                          static_cast<int>(update.attempt_id.size()),
                          SQLITE_STATIC);
        sqlite3_bind_text(ins.stmt, 3, state_str.data(),
                          static_cast<int>(state_str.size()), SQLITE_STATIC);
        sqlite3_bind_int(ins.stmt, 4, update.reconcile_required ? 1 : 0);
        sqlite3_bind_int64(ins.stmt, 5,
                           static_cast<int64_t>(update.bytes_sent));
        sqlite3_bind_int64(ins.stmt, 6, now_s);
        sqlite3_bind_text(ins.stmt, 7, update.outcome_note.data(),
                          static_cast<int>(update.outcome_note.size()),
                          SQLITE_STATIC);
        if (sqlite3_step(ins.stmt) != SQLITE_DONE) {
            return make_error<std::monostate>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }
    }

    return tx.commit();
}

auto release_approval_store::query_summary_locked(
    std::string_view where_col, std::string_view value) const
    -> Result<std::optional<release_approval_summary>> {
    if (db_ == nullptr) {
        return make_error<std::optional<release_approval_summary>>(
            phi_approval_unavailable, "Approval store is closed", "storage");
    }

    const std::string sql = kcenon::pacs::compat::format(
        "SELECT approval_pk, release_ref, event_key, operation_ref, attempt_id, "
        "       subject, session_id, recipient, purpose, policy_revision, "
        "       operation_kind, snapshot_id, scope_digest, created_at_epoch_s, "
        "       expires_at_epoch_s, retention_until_epoch_s, remote_receipt_state "
        "FROM release_approvals WHERE {} = ?;",
        where_col);
    stmt_guard stmt;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt.stmt, nullptr) !=
        SQLITE_OK) {
        return make_error<std::optional<release_approval_summary>>(
            database_query_error, sqlite3_errmsg(db_), "storage");
    }
    sqlite3_bind_text(stmt.stmt, 1, value.data(),
                      static_cast<int>(value.size()), SQLITE_STATIC);

    const int rc = sqlite3_step(stmt.stmt);
    if (rc == SQLITE_DONE) {
        return ok(std::optional<release_approval_summary>{std::nullopt});
    }
    if (rc != SQLITE_ROW) {
        return make_error<std::optional<release_approval_summary>>(
            database_query_error, sqlite3_errmsg(db_), "storage");
    }

    release_approval_summary s;
    s.approval_pk = sqlite3_column_int64(stmt.stmt, 0);
    s.release_ref = column_text(stmt.stmt, 1);
    s.event_key = column_text(stmt.stmt, 2);
    s.operation_ref = column_text(stmt.stmt, 3);
    s.attempt_id = column_text(stmt.stmt, 4);
    s.subject = column_text(stmt.stmt, 5);
    s.session_id = column_text(stmt.stmt, 6);
    s.recipient = column_text(stmt.stmt, 7);
    s.purpose = column_text(stmt.stmt, 8);
    s.policy_revision = column_text(stmt.stmt, 9);
    s.operation_kind = column_text(stmt.stmt, 10);
    s.snapshot_id = static_cast<uint64_t>(sqlite3_column_int64(stmt.stmt, 11));
    s.scope_digest = column_text(stmt.stmt, 12);
    s.created_at_epoch_s = sqlite3_column_int64(stmt.stmt, 13);
    s.expires_at_epoch_s = sqlite3_column_int64(stmt.stmt, 14);
    s.retention_until_epoch_s = sqlite3_column_int64(stmt.stmt, 15);
    s.remote_receipt_state = column_text(stmt.stmt, 16);

    if (schema_version_ >= 2) {
        stmt_guard out;
        if (sqlite3_prepare_v2(
                db_,
                "SELECT delivery_state, reconcile_required "
                "FROM release_outcomes WHERE approval_pk = ? "
                "ORDER BY outcome_pk DESC LIMIT 1;",
                -1, &out.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(out.stmt, 1, s.approval_pk);
            if (sqlite3_step(out.stmt) == SQLITE_ROW) {
                s.latest_delivery_state = column_text(out.stmt, 0);
                s.reconcile_required = sqlite3_column_int(out.stmt, 1) != 0;
            }
        }
    }

    return ok(std::optional<release_approval_summary>{std::move(s)});
}

auto release_approval_store::reconcile_by_event_key(
    std::string_view event_key) const
    -> Result<std::optional<release_approval_summary>> {
    std::lock_guard<std::mutex> lock(mutex_);
    return query_summary_locked("event_key", event_key);
}

auto release_approval_store::list_unresolved_approvals() const
    -> Result<std::vector<release_approval_summary>> {
    auto all = export_sanitized_summaries();
    if (all.is_err()) {
        return all;
    }
    std::vector<release_approval_summary> unresolved;
    for (auto& item : all.value()) {
        if (item.reconcile_required || !item.latest_delivery_state.has_value() ||
            *item.latest_delivery_state == "partial" ||
            *item.latest_delivery_state == "unknown") {
            unresolved.push_back(std::move(item));
        }
    }
    return ok(std::move(unresolved));
}

auto release_approval_store::recover_unresolved_approvals(int64_t now_epoch_s)
    -> Result<size_t> {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return make_error<size_t>(
            phi_approval_unavailable, "Approval store is closed", "storage");
    }
    if (schema_version_ < 2) {
        return make_error<size_t>(
            database_migration_error,
            "release_outcomes table requires schema version >= 2", "storage");
    }

    const int64_t now_s =
        now_epoch_s > 0 ? now_epoch_s : current_epoch_seconds();

    immediate_tx_guard tx(db_);
    if (auto b = tx.begin(); b.is_err()) {
        return make_error<size_t>(
            b.error().code, b.error().message, b.error().module);
    }

    struct pending_row {
        int64_t approval_pk{0};
        std::string attempt_id;
    };
    std::vector<pending_row> missing_outcomes;
    {
        stmt_guard sel;
        if (sqlite3_prepare_v2(
                db_,
                "SELECT a.approval_pk, a.attempt_id "
                "FROM release_approvals a "
                "WHERE NOT EXISTS ("
                "  SELECT 1 FROM release_outcomes o "
                "  WHERE o.approval_pk = a.approval_pk"
                ") ORDER BY a.approval_pk ASC;",
                -1, &sel.stmt, nullptr) != SQLITE_OK) {
            return make_error<size_t>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(sel.stmt)) == SQLITE_ROW) {
            missing_outcomes.push_back(pending_row{
                sqlite3_column_int64(sel.stmt, 0), column_text(sel.stmt, 1)});
        }
        if (rc != SQLITE_DONE) {
            return make_error<size_t>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }
    }

    size_t recovered = 0;
    for (const auto& row : missing_outcomes) {
        stmt_guard ins;
        if (sqlite3_prepare_v2(
                db_,
                "INSERT INTO release_outcomes ("
                "  approval_pk, attempt_id, delivery_state, "
                "  reconcile_required, bytes_sent, recorded_at_epoch_s, "
                "  outcome_note"
                ") VALUES (?, ?, 'unknown', 1, 0, ?, "
                "'recovered_missing_outcome');",
                -1, &ins.stmt, nullptr) != SQLITE_OK) {
            return make_error<size_t>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }
        sqlite3_bind_int64(ins.stmt, 1, row.approval_pk);
        sqlite3_bind_text(ins.stmt, 2, row.attempt_id.data(),
                          static_cast<int>(row.attempt_id.size()),
                          SQLITE_STATIC);
        sqlite3_bind_int64(ins.stmt, 3, now_s);
        if (sqlite3_step(ins.stmt) != SQLITE_DONE) {
            return make_error<size_t>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }
        ++recovered;
    }

    if (auto c = tx.commit(); c.is_err()) {
        return make_error<size_t>(
            c.error().code, c.error().message, c.error().module);
    }
    return ok(recovered);
}

auto release_approval_store::reconstruct_scope(
    const audit_reviewer_context& reviewer,
    std::string_view release_ref,
    int64_t now_epoch_s) const -> Result<std::vector<release_scope_target>> {
    if (reviewer.reviewer_id.empty() || !reviewer.has_scope_review_permission) {
        return make_error<std::vector<release_scope_target>>(
            phi_access_denied,
            "Authorized audit reviewer permission required to reconstruct scope",
            "storage");
    }

    const int64_t now_s =
        now_epoch_s > 0 ? now_epoch_s : current_epoch_seconds();

    std::lock_guard<std::mutex> lock(mutex_);
    auto summary_res = query_summary_locked("release_ref", release_ref);
    if (summary_res.is_err()) {
        return make_error<std::vector<release_scope_target>>(
            summary_res.error().code, summary_res.error().message,
            summary_res.error().module);
    }
    if (!summary_res.value().has_value()) {
        return make_error<std::vector<release_scope_target>>(
            phi_not_found, "Release approval not found", "storage");
    }

    const auto& summary = *summary_res.value();
    if (now_s >= summary.retention_until_epoch_s) {
        return make_error<std::vector<release_scope_target>>(
            phi_retention_expired,
            "Release approval retention window has expired", "storage");
    }

    stmt_guard stmt;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT target_kind, patient_pk, patient_count, study_count, "
            "       field_mask "
            "FROM release_scopes WHERE approval_pk = ? "
            "ORDER BY target_ordinal ASC;",
            -1, &stmt.stmt, nullptr) != SQLITE_OK) {
        return make_error<std::vector<release_scope_target>>(
            database_query_error, sqlite3_errmsg(db_), "storage");
    }
    sqlite3_bind_int64(stmt.stmt, 1, summary.approval_pk);

    std::vector<release_scope_target> targets;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
        release_scope_target t;
        const std::string kind_str = column_text(stmt.stmt, 0);
        if (kind_str == "aggregate_counts") {
            t.kind = release_target_kind::aggregate_counts;
        } else if (kind_str == "empty_page") {
            t.kind = release_target_kind::empty_page;
        } else {
            t.kind = release_target_kind::patient_row;
        }
        if (sqlite3_column_type(stmt.stmt, 1) != SQLITE_NULL) {
            t.patient_pk = sqlite3_column_int64(stmt.stmt, 1);
        }
        if (sqlite3_column_type(stmt.stmt, 2) != SQLITE_NULL) {
            t.patient_count =
                static_cast<uint64_t>(sqlite3_column_int64(stmt.stmt, 2));
        }
        if (sqlite3_column_type(stmt.stmt, 3) != SQLITE_NULL) {
            t.study_count =
                static_cast<uint64_t>(sqlite3_column_int64(stmt.stmt, 3));
        }
        t.field_mask = column_text(stmt.stmt, 4);
        targets.push_back(std::move(t));
    }
    if (rc != SQLITE_DONE) {
        return make_error<std::vector<release_scope_target>>(
            database_query_error, sqlite3_errmsg(db_), "storage");
    }
    return ok(std::move(targets));
}

auto release_approval_store::purge_expired(int64_t now_epoch_s)
    -> Result<size_t> {
    const int64_t now_s =
        now_epoch_s > 0 ? now_epoch_s : current_epoch_seconds();

    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return make_error<size_t>(
            phi_approval_unavailable, "Approval store is closed", "storage");
    }

    immediate_tx_guard tx(db_);
    if (auto b = tx.begin(); b.is_err()) {
        return make_error<size_t>(
            b.error().code, b.error().message, b.error().module);
    }

    int deleted = 0;
    {
        stmt_guard del;
        if (sqlite3_prepare_v2(
                db_,
                "DELETE FROM release_approvals "
                "WHERE retention_until_epoch_s <= ?;",
                -1, &del.stmt, nullptr) != SQLITE_OK) {
            return make_error<size_t>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }
        sqlite3_bind_int64(del.stmt, 1, now_s);
        if (sqlite3_step(del.stmt) != SQLITE_DONE) {
            return make_error<size_t>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }
        deleted = sqlite3_changes(db_);
    }

    if (auto c = tx.commit(); c.is_err()) {
        return make_error<size_t>(
            c.error().code, c.error().message, c.error().module);
    }
    return ok(static_cast<size_t>(deleted));
}

auto release_approval_store::backup_to(
    const std::filesystem::path& backup_path) const -> VoidResult {
    if (backup_path.empty()) {
        return make_error<std::monostate>(
            phi_invalid_parameter, "Backup path must not be empty", "storage");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return make_error<std::monostate>(
            phi_approval_unavailable, "Approval store is closed", "storage");
    }

    sqlite3* dest = nullptr;
    const std::string dest_str = backup_path.string();
    if (sqlite3_open_v2(
            dest_str.c_str(), &dest,
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
            nullptr) != SQLITE_OK ||
        dest == nullptr) {
        const std::string msg =
            dest != nullptr ? std::string(sqlite3_errmsg(dest))
                            : std::string("Failed to open backup destination");
        if (dest != nullptr) {
            sqlite3_close(dest);
        }
        return make_error<std::monostate>(database_open_error, msg, "storage");
    }

    sqlite3_backup* backup = sqlite3_backup_init(dest, "main", db_, "main");
    if (backup == nullptr) {
        const std::string msg = sqlite3_errmsg(dest);
        sqlite3_close(dest);
        return make_error<std::monostate>(database_query_error, msg, "storage");
    }

    const int step_rc = sqlite3_backup_step(backup, -1);
    const int finish_rc = sqlite3_backup_finish(backup);
    sqlite3_close(dest);

    if (step_rc != SQLITE_DONE || finish_rc != SQLITE_OK) {
        return make_error<std::monostate>(
            database_query_error, "SQLite backup did not complete cleanly",
            "storage");
    }
    return ok();
}

auto release_approval_store::rotate(const std::filesystem::path& archive_path)
    -> VoidResult {
    if (auto b = backup_to(archive_path); b.is_err()) {
        return b;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return make_error<std::monostate>(
            phi_approval_unavailable, "Approval store is closed", "storage");
    }

    immediate_tx_guard tx(db_);
    if (auto b = tx.begin(); b.is_err()) {
        return b;
    }
    if (auto d = exec_sql(db_, "DELETE FROM release_approvals;"); d.is_err()) {
        return d;
    }
    if (auto c = tx.commit(); c.is_err()) {
        return c;
    }

    int log_frames = 0;
    int ckpt_frames = 0;
    const int ckpt_rc = sqlite3_wal_checkpoint_v2(
        db_, "main", SQLITE_CHECKPOINT_TRUNCATE, &log_frames, &ckpt_frames);
    if (ckpt_rc != SQLITE_OK) {
        return make_error<std::monostate>(
            database_transaction_error, sqlite3_errmsg(db_), "storage");
    }
    return ok();
}

auto release_approval_store::export_sanitized_summaries() const
    -> Result<std::vector<release_approval_summary>> {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return make_error<std::vector<release_approval_summary>>(
            phi_approval_unavailable, "Approval store is closed", "storage");
    }

    stmt_guard stmt;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT event_key FROM release_approvals ORDER BY approval_pk ASC;",
            -1, &stmt.stmt, nullptr) != SQLITE_OK) {
        return make_error<std::vector<release_approval_summary>>(
            database_query_error, sqlite3_errmsg(db_), "storage");
    }

    std::vector<std::string> keys;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
        keys.push_back(column_text(stmt.stmt, 0));
    }
    if (rc != SQLITE_DONE) {
        return make_error<std::vector<release_approval_summary>>(
            database_query_error, sqlite3_errmsg(db_), "storage");
    }

    std::vector<release_approval_summary> out;
    out.reserve(keys.size());
    for (const auto& k : keys) {
        auto s = query_summary_locked("event_key", k);
        if (s.is_err()) {
            return make_error<std::vector<release_approval_summary>>(
                s.error().code, s.error().message, s.error().module);
        }
        if (s.value().has_value()) {
            out.push_back(std::move(*s.value()));
        }
    }
    return ok(std::move(out));
}

auto release_approval_store::verify_foreign_keys() const -> VoidResult {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return make_error<std::monostate>(
            phi_approval_unavailable, "Approval store is closed", "storage");
    }

    stmt_guard stmt;
    if (sqlite3_prepare_v2(db_, "PRAGMA foreign_key_check;", -1, &stmt.stmt,
                           nullptr) != SQLITE_OK) {
        return make_error<std::monostate>(
            database_integrity_error, sqlite3_errmsg(db_), "storage");
    }
    const int rc = sqlite3_step(stmt.stmt);
    if (rc == SQLITE_ROW) {
        return make_error<std::monostate>(
            database_integrity_error,
            "Foreign key violation detected in release_approvals.db",
            "storage");
    }
    if (rc != SQLITE_DONE) {
        return make_error<std::monostate>(
            database_integrity_error, sqlite3_errmsg(db_), "storage");
    }
    return ok();
}

auto release_approval_store::verified_synchronous_mode() const noexcept -> int {
    return verified_sync_mode_;
}

auto release_approval_store::verified_journal_mode() const -> std::string {
    return verified_journal_mode_;
}

auto release_approval_store::verified_foreign_keys() const noexcept -> bool {
    return verified_fk_;
}

auto release_approval_store::schema_version() const noexcept -> int {
    return schema_version_;
}

auto release_approval_store::db_path() const noexcept
    -> const std::filesystem::path& {
    return config_.db_path;
}

}  // namespace kcenon::pacs::storage
