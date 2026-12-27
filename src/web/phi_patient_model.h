// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file phi_patient_model.h
 * @brief Private Candidate C move-only owning phi<std::string> web read model
 *
 * Internal header for pacs_web only (intentionally not installed under
 * include/). Implements the Salus-inspired move-only `phi<std::string>` type
 * for the internal `patient_name` field of Candidate C without modifying
 * `storage::patient_record`, database schemas, or DICOM layers.
 *
 * Design invariants:
 * - Zero extra heap copies on `patient_name` relative to Baseline B.
 * - Rejects borrowed storage (`std::string_view`, pointers, references).
 * - Deletes copies, implicit/explicit string conversions, raw getters,
 *   plaintext callbacks, stream insertion, JSON escape, and error-response
 *   formatting; leaves `std::formatter` disabled so `std::format`,
 *   `compat::format`, and `logger_adapter` reject `phi<std::string>` at
 *   compile time.
 * - Runtime checks enforce moved-from invalidation (zero disclosure on reuse)
 *   and single-use `release_permit` authorization inside
 *   `candidate_c_release_writer`.
 *
 * @see kcenon/pacs_system#1396 (PHI W10)
 * @see kcenon/pacs_system#1397 (PHI W11)
 */

#pragma once

#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/storage/scoped_patient_storage.h>
#include <kcenon/pacs/web/protected_patient_read.h>
#include <kcenon/pacs/web/rest_types.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace kcenon::pacs::web {

/**
 * @brief Concept restricting `phi<T>` strictly to owning, movable storage.
 *
 * Rejects references, pointers, arrays, cv-qualified types, and string views
 * at compile time so borrowed aliases cannot be wrapped as owned PHI.
 */
template <typename T>
concept phi_owning_storage =
    !std::is_reference_v<T> && !std::is_pointer_v<T> && !std::is_array_v<T> &&
    !std::is_const_v<T> && !std::is_volatile_v<T> &&
    !std::is_same_v<T, std::string_view> &&
    !std::is_same_v<T, std::wstring_view> &&
    !std::is_same_v<T, std::u8string_view> &&
    !std::is_same_v<T, std::u16string_view> &&
    !std::is_same_v<T, std::u32string_view> &&
    std::is_move_constructible_v<T> && std::is_move_assignable_v<T>;

/**
 * @brief Non-disclosing lifecycle telemetry for `phi<T>` ownership tests (V31).
 */
struct phi_lifecycle_snapshot {
    uint64_t constructed{0};
    uint64_t move_constructed{0};
    uint64_t move_assigned{0};
    uint64_t consumed_by_writer{0};
    uint64_t moved_from_rejections{0};
    uint64_t destroyed{0};
    int64_t active_instances{0};
};

namespace detail {

struct phi_lifecycle_counters {
    std::atomic<uint64_t> constructed{0};
    std::atomic<uint64_t> move_constructed{0};
    std::atomic<uint64_t> move_assigned{0};
    std::atomic<uint64_t> consumed_by_writer{0};
    std::atomic<uint64_t> moved_from_rejections{0};
    std::atomic<uint64_t> destroyed{0};
    std::atomic<int64_t> active_instances{0};

    static auto instance() noexcept -> phi_lifecycle_counters& {
        static phi_lifecycle_counters counters;
        return counters;
    }
};

template <typename T>
inline void scrub_owned_storage(T& value) noexcept {
    if constexpr (std::is_same_v<T, std::string>) {
        if (!value.empty()) {
            std::fill(value.begin(), value.end(), '\0');
            value.clear();
        }
    }
}

}  // namespace detail

/// Capture an atomic snapshot of `phi<T>` lifecycle counters (contains no PHI)
[[nodiscard]] inline auto read_phi_lifecycle_snapshot() noexcept
    -> phi_lifecycle_snapshot {
    const auto& c = detail::phi_lifecycle_counters::instance();
    return phi_lifecycle_snapshot{
        c.constructed.load(std::memory_order_relaxed),
        c.move_constructed.load(std::memory_order_relaxed),
        c.move_assigned.load(std::memory_order_relaxed),
        c.consumed_by_writer.load(std::memory_order_relaxed),
        c.moved_from_rejections.load(std::memory_order_relaxed),
        c.destroyed.load(std::memory_order_relaxed),
        c.active_instances.load(std::memory_order_relaxed),
    };
}

class phi_read_model_converter;
struct phi_reviewed_ops;
class candidate_c_release_writer;

/**
 * @brief Move-only owning wrapper for protected PHI values in Candidate C.
 *
 * Construction is restricted to trusted conversion boundaries via
 * `boundary_passkey`, and extraction for external output is restricted to
 * `candidate_c_release_writer` via `approved_writer_passkey`.
 */
template <phi_owning_storage T = std::string>
class phi {
public:
    /// Private passkey allowing trusted storage-to-web boundary construction
    class boundary_passkey {
        friend class phi_read_model_converter;
        friend struct phi_reviewed_ops;
        boundary_passkey() = default;
    };

    /// Private passkey restricting plaintext extraction to the approved writer
    class approved_writer_passkey {
        friend class candidate_c_release_writer;
        approved_writer_passkey() = default;
    };

    phi() = delete;
    phi(boundary_passkey, const T&) = delete;

    /// Construct by moving an owned value across the trusted boundary (0 copies)
    phi(boundary_passkey, T&& raw_value) noexcept(
        std::is_nothrow_move_constructible_v<T>)
        : value_(std::move(raw_value)), engaged_(true) {
        auto& c = detail::phi_lifecycle_counters::instance();
        c.constructed.fetch_add(1u, std::memory_order_relaxed);
        c.active_instances.fetch_add(1, std::memory_order_relaxed);
    }

    phi(const phi&) = delete;
    auto operator=(const phi&) -> phi& = delete;

    /// Move-construct while deterministically invalidating and scrubbing source
    phi(phi&& other) noexcept
        : value_(std::move(other.value_)), engaged_(other.engaged_) {
        detail::scrub_owned_storage(other.value_);
        other.engaged_ = false;
        auto& c = detail::phi_lifecycle_counters::instance();
        c.move_constructed.fetch_add(1u, std::memory_order_relaxed);
        c.active_instances.fetch_add(1, std::memory_order_relaxed);
    }

    /// Move-assign while scrubbing overwritten target and invalidating source
    auto operator=(phi&& other) noexcept -> phi& {
        if (this != &other) {
            detail::scrub_owned_storage(value_);
            value_ = std::move(other.value_);
            engaged_ = other.engaged_;
            detail::scrub_owned_storage(other.value_);
            other.engaged_ = false;
            detail::phi_lifecycle_counters::instance()
                .move_assigned.fetch_add(1u, std::memory_order_relaxed);
        }
        return *this;
    }

    /// Deterministically scrub and release owned storage on scope exit or error
    ~phi() noexcept {
        detail::scrub_owned_storage(value_);
        engaged_ = false;
        auto& c = detail::phi_lifecycle_counters::instance();
        c.destroyed.fetch_add(1u, std::memory_order_relaxed);
        c.active_instances.fetch_sub(1, std::memory_order_relaxed);
    }

    /// Non-disclosing validity predicate (never reveals length or characters)
    [[nodiscard]] auto is_present() const noexcept -> bool {
        return engaged_;
    }

    // Explicitly block implicit and explicit conversions to plaintext types
    explicit operator T() const = delete;
    explicit operator std::string_view() const = delete;
    explicit operator const char*() const = delete;

    // Explicitly block general getters, borrowed aliases, and callbacks
    auto value() const -> const T& = delete;
    auto get() const -> const T& = delete;
    auto str() const -> const T& = delete;
    auto data() const -> const char* = delete;
    auto c_str() const -> const char* = delete;
    template <typename Fn>
    void with_plaintext(Fn&&) const = delete;

    /// Consume the owned value strictly once inside `candidate_c_release_writer`
    [[nodiscard]] auto consume_for_output(approved_writer_passkey) &&
        -> Result<T> {
        if (!engaged_) {
            detail::phi_lifecycle_counters::instance()
                .moved_from_rejections.fetch_add(1u, std::memory_order_relaxed);
            return kcenon::common::make_error<T>(
                error_codes::phi_conflict,
                "Moved-from or invalidated phi value cannot be disclosed",
                "web");
        }
        engaged_ = false;
        T extracted = std::move(value_);
        detail::scrub_owned_storage(value_);
        detail::phi_lifecycle_counters::instance()
            .consumed_by_writer.fetch_add(1u, std::memory_order_relaxed);
        return kcenon::common::ok(std::move(extracted));
    }

private:
    friend struct phi_reviewed_ops;

    [[nodiscard]] auto take_for_reviewed_op() && -> Result<T> {
        if (!engaged_) {
            detail::phi_lifecycle_counters::instance()
                .moved_from_rejections.fetch_add(1u, std::memory_order_relaxed);
            return kcenon::common::make_error<T>(
                error_codes::phi_conflict,
                "Moved-from or invalidated phi value cannot be transformed",
                "web");
        }
        engaged_ = false;
        T extracted = std::move(value_);
        detail::scrub_owned_storage(value_);
        return kcenon::common::ok(std::move(extracted));
    }

    T value_;
    bool engaged_{false};
};

// Explicitly delete unapproved stream, JSON escape, and error-response sinks
template <typename CharT, typename Traits, phi_owning_storage T>
auto operator<<(std::basic_ostream<CharT, Traits>&, const phi<T>&)
    -> std::basic_ostream<CharT, Traits>& = delete;

template <phi_owning_storage T>
auto json_escape(const phi<T>&) -> std::string = delete;

template <phi_owning_storage T>
auto make_error_json(std::string_view, const phi<T>&) -> std::string = delete;

template <phi_owning_storage T>
auto make_error_json(const phi<T>&, std::string_view) -> std::string = delete;

template <phi_owning_storage T>
auto make_success_json(const phi<T>&) -> std::string = delete;

/**
 * @brief Reviewed operations on `phi<std::string>` keeping derived data wrapped.
 *
 * All operations consume an rvalue `phi<std::string>&&`, reject moved-from
 * values, and return `Result<phi<std::string>>` so derived values remain
 * protected by the same output boundary.
 */
struct phi_reviewed_ops {
    /// Trim trailing DICOM VR PN padding (' ' / '\0') in-place with 0 copies
    [[nodiscard]] static auto normalize_dicom_person_name(
        phi<std::string>&& input) -> Result<phi<std::string>> {
        auto taken = std::move(input).take_for_reviewed_op();
        if (taken.is_err()) {
            return kcenon::common::make_error<phi<std::string>>(taken.error());
        }
        std::string buf = std::move(taken.value());
        while (!buf.empty() && (buf.back() == ' ' || buf.back() == '\0')) {
            buf.pop_back();
        }
        return kcenon::common::ok(phi<std::string>(
            phi<std::string>::boundary_passkey{}, std::move(buf)));
    }

    /// Derive a masked preview while keeping the derived result wrapped in phi
    [[nodiscard]] static auto mask_to_family_initial(
        phi<std::string>&& input) -> Result<phi<std::string>> {
        auto taken = std::move(input).take_for_reviewed_op();
        if (taken.is_err()) {
            return kcenon::common::make_error<phi<std::string>>(taken.error());
        }
        std::string buf = std::move(taken.value());
        std::string derived;
        if (!buf.empty()) {
            // Preserve the leading UTF-8 codepoint safely before masking
            const auto lead = static_cast<unsigned char>(buf[0]);
            std::size_t cp_len = 1u;
            if ((lead & 0xE0u) == 0xC0u) {
                cp_len = 2u;
            } else if ((lead & 0xF0u) == 0xE0u) {
                cp_len = 3u;
            } else if ((lead & 0xF8u) == 0xF0u) {
                cp_len = 4u;
            }
            if (cp_len > buf.size()) {
                cp_len = buf.size();
            }
            derived.assign(buf.data(), cp_len);
        }
        derived.append("***");
        detail::scrub_owned_storage(buf);
        return kcenon::common::ok(phi<std::string>(
            phi<std::string>::boundary_passkey{}, std::move(derived)));
    }
};

/**
 * @brief Private Candidate C patient row changing ONLY `patient_name` to `phi`.
 */
struct phi_patient_row {
    int64_t internal_patient_pk{0};
    std::optional<std::string> patient_id;
    std::optional<phi<std::string>> patient_name;
    std::optional<std::string> birth_date;
    std::optional<std::string> sex;
};

/**
 * @brief Private Candidate C single-snapshot patient page result (move-only).
 */
struct phi_page_result {
    std::vector<phi_patient_row> rows;
    size_t total_matching{0};
    uint64_t snapshot_id{0};
    bool lock_released_on_return{false};

    phi_page_result() = default;
    phi_page_result(const phi_page_result&) = delete;
    auto operator=(const phi_page_result&) -> phi_page_result& = delete;
    phi_page_result(phi_page_result&&) noexcept = default;
    auto operator=(phi_page_result&&) noexcept -> phi_page_result& = default;
};

/**
 * @brief Private Candidate C single-snapshot patient detail result (move-only).
 */
struct phi_detail_result {
    std::optional<phi_patient_row> row;
    uint64_t snapshot_id{0};
    bool lock_released_on_return{false};
};

/**
 * @brief Trusted storage-to-web conversion boundary for Candidate C.
 *
 * Moves `scoped_patient_row::patient_name` directly into `phi<std::string>`
 * with zero extra heap copies and clears the source optional immediately so
 * raw plaintext never lingers outside the boundary.
 */
class phi_read_model_converter {
public:
    /// Wrap a raw owned string at the trusted boundary (rvalue only)
    [[nodiscard]] static auto wrap_from_trusted_boundary(
        std::string&& raw_name) noexcept -> phi<std::string> {
        return phi<std::string>(phi<std::string>::boundary_passkey{},
                                std::move(raw_name));
    }

    /// Move a single storage row into Candidate C's move-only read model
    [[nodiscard]] static auto convert_row(
        storage::scoped_patient_row&& raw) noexcept -> phi_patient_row {
        phi_patient_row out;
        out.internal_patient_pk = raw.internal_patient_pk;
        out.patient_id = std::move(raw.patient_id);
        if (raw.patient_name.has_value()) {
            out.patient_name.emplace(phi<std::string>::boundary_passkey{},
                                     std::move(*raw.patient_name));
            raw.patient_name.reset();
        }
        out.birth_date = std::move(raw.birth_date);
        out.sex = std::move(raw.sex);
        return out;
    }

    /// Move a single-snapshot page result into Candidate C's read model
    [[nodiscard]] static auto convert_page(
        storage::scoped_page_result&& raw_page) -> phi_page_result {
        phi_page_result out;
        out.total_matching = raw_page.total_matching;
        out.snapshot_id = raw_page.snapshot_id;
        out.lock_released_on_return = raw_page.lock_released_on_return;
        out.rows.reserve(raw_page.rows.size());
        for (auto& raw_row : raw_page.rows) {
            out.rows.push_back(convert_row(std::move(raw_row)));
        }
        raw_page.rows.clear();
        return out;
    }

    /// Move a single-snapshot detail result into Candidate C's read model
    [[nodiscard]] static auto convert_detail(
        storage::scoped_detail_result&& raw_detail) noexcept
        -> phi_detail_result {
        phi_detail_result out;
        out.snapshot_id = raw_detail.snapshot_id;
        out.lock_released_on_return = raw_detail.lock_released_on_return;
        if (raw_detail.row.has_value()) {
            out.row.emplace(convert_row(std::move(*raw_detail.row)));
            raw_detail.row.reset();
        }
        return out;
    }
};

/**
 * @brief Single restricted Candidate C writer consuming `release_permit` and `phi`.
 *
 * Enforces identical single-use permit, authority, expiry, snapshot freshness,
 * visibility, and scope-digest checks as `restricted_release_writer`, while
 * requiring `phi<std::string>` values to be moved in and consumed strictly
 * once through `approved_writer_passkey`.
 */
class candidate_c_release_writer {
public:
    [[nodiscard]] static auto write_page(
        release_permit&& permit,
        const verified_request_context& ctx,
        const storage::patient_access_scope& rechecked_scope,
        phi_page_result&& page,
        const std::vector<std::string>& row_refs,
        uint64_t minimum_valid_snapshot_id,
        std::size_t max_body_bytes,
        bool inject_serializer_failure = false,
        const char** out_first_consumed_name_data_ptr = nullptr)
        -> Result<restricted_release_writer::output_payload>;

    [[nodiscard]] static auto write_detail(
        release_permit&& permit,
        const verified_request_context& ctx,
        const storage::patient_access_scope& rechecked_scope,
        phi_detail_result&& detail,
        std::string_view patient_ref,
        uint64_t minimum_valid_snapshot_id,
        std::size_t max_body_bytes,
        bool inject_serializer_failure = false,
        const char** out_consumed_name_data_ptr = nullptr)
        -> Result<restricted_release_writer::output_payload>;
};

}  // namespace kcenon::pacs::web
