// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_candidate_c_test.cpp
 * @brief PHI W10 & W11 Candidate C (phi<std::string>) verification suites (V31-V36)
 *
 * Covers:
 * - kcenon/pacs_system#1396 (PHI W10):
 *   - V31: Ownership lifecycle, zero-copy move pointer identity, moved-from
 *          invalidation, approved transforms, approved writer output, and
 *          deterministic resource release on error and cancellation
 *   - V32: Type API compile-time guarantees (copies, conversions, borrowed
 *          storage, callbacks, arbitrary unwrapping, derived values) and
 *          explicit runtime C++ checks
 *   - V33: Handler isolation (no raw record, database, unguarded writer, or
 *          foreign permit access) and real authorized writer success
 * - kcenon/pacs_system#1397 (PHI W11):
 *   - V34: Eight paired B-control vs C-negative compile boundary traits +
 *          linked and executed approved C writer + legacy patient_record control
 *   - V35: Aliases, move-capturing lambdas, custom generic serializers,
 *          aggregates, and Result/vector/optional extraction boundaries
 *   - V36: Live HTTP side-by-side 64-vector W03 parity (Baseline B vs
 *          Candidate C), durable approval scope parity, and public
 *          patient_record header/consumer compatibility
 */

#include <catch2/catch_test_macros.hpp>

#include "../../src/web/phi_patient_model.h"

#include <kcenon/pacs/compat/format.h>
#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/integration/logger_adapter.h>
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/storage/patient_record.h>
#include <kcenon/pacs/storage/release_approval_store.h>
#include <kcenon/pacs/storage/scoped_patient_storage.h>
#include <kcenon/pacs/web/protected_patient_read.h>
#include <kcenon/pacs/web/rest_config.h>
#include <kcenon/pacs/web/rest_types.h>

#ifdef PACS_WITH_DIGITAL_SIGNATURES
#include "protected_patient_test_harness.h"
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::web;

namespace {

// ============================================================================
// C++20 Compile-Time Concept Probes for V32, V34, and V35
// ============================================================================

template <typename T>
concept can_copy_to_string = requires(const T& v) {
    std::string(v);
} || std::is_convertible_v<const T&, std::string>;

template <typename T>
concept can_borrow_string_view = requires(const T& v) {
    std::string_view(v);
} || std::is_convertible_v<const T&, std::string_view>;

template <typename T>
concept can_stream_insert = requires(std::ostringstream& oss, const T& v) {
    oss << v;
};

template <typename T>
concept can_std_format =
    std::is_default_constructible_v<std::formatter<std::remove_cvref_t<T>, char>>;

template <typename T>
concept can_logger_info =
    can_std_format<T> &&
    requires(const T& v) {
        kcenon::pacs::integration::logger_adapter::info("{}", v);
    };

template <typename T>
concept can_web_json_escape = requires(const T& v) {
    kcenon::pacs::web::json_escape(v);
};

template <typename T>
concept can_web_error_response = requires(const T& v) {
    kcenon::pacs::web::make_error_json("ERR", v);
};

template <typename T>
concept can_nested_extract_and_escape = requires(
    kcenon::pacs::Result<std::vector<std::optional<T>>>&& nested) {
    kcenon::pacs::web::json_escape(*nested.value()[0]);
};

template <typename T>
concept has_raw_getter_or_callback =
    requires(const T& v) { v.value(); } ||
    requires(const T& v) { v.get(); } ||
    requires(const T& v) { v.str(); } ||
    requires(const T& v) { v.data(); } ||
    requires(const T& v) { v.c_str(); } ||
    requires(const T& v) { v.with_plaintext([](std::string_view) {}); };

// Custom generic serializer helper for V35
template <typename T>
auto custom_generic_serializer(const T& v)
    -> decltype(kcenon::pacs::web::json_escape(v)) {
    return "{\"v\":\"" + kcenon::pacs::web::json_escape(v) + "\"}";
}

template <typename T>
concept can_custom_serialize = requires(const T& v) {
    custom_generic_serializer(v);
};

struct candidate_c_aggregate {
    int64_t pk{0};
    phi<std::string> name;
};

// Compile-time assertions enforced across GCC, Clang, AppleClang, and MSVC
static_assert(!std::is_default_constructible_v<phi<std::string>>);
static_assert(!std::is_copy_constructible_v<phi<std::string>>);
static_assert(!std::is_copy_assignable_v<phi<std::string>>);
static_assert(std::is_move_constructible_v<phi<std::string>>);
static_assert(std::is_move_assignable_v<phi<std::string>>);
static_assert(!std::is_copy_constructible_v<phi_patient_row>);
static_assert(std::is_move_constructible_v<phi_patient_row>);
static_assert(!std::is_copy_constructible_v<phi_page_result>);
static_assert(std::is_move_constructible_v<phi_page_result>);
static_assert(!std::is_copy_constructible_v<phi_detail_result>);
static_assert(std::is_move_constructible_v<phi_detail_result>);
static_assert(!std::is_copy_constructible_v<candidate_c_aggregate>);
static_assert(std::is_move_constructible_v<candidate_c_aggregate>);

// Borrowed storage concept rejections
static_assert(phi_owning_storage<std::string>);
static_assert(!phi_owning_storage<std::string_view>);
static_assert(!phi_owning_storage<std::wstring_view>);
static_assert(!phi_owning_storage<const char*>);
static_assert(!phi_owning_storage<char*>);
static_assert(!phi_owning_storage<std::string&>);
static_assert(!phi_owning_storage<const std::string&>);
static_assert(!phi_owning_storage<const std::string>);
static_assert(!phi_owning_storage<char[16]>);

// Unwrapping / callback / direct construction rejections
static_assert(!has_raw_getter_or_callback<phi<std::string>>);
static_assert(!std::is_constructible_v<phi<std::string>, std::string>);
static_assert(!std::is_constructible_v<phi<std::string>, std::string&&>);
static_assert(!std::is_convertible_v<phi<std::string>, const char*>);

// All 8 paired output-boundary traits: TRUE on Baseline B std::string, FALSE on Candidate C phi<std::string>
static_assert(can_copy_to_string<std::string>);
static_assert(!can_copy_to_string<phi<std::string>>);

static_assert(can_borrow_string_view<std::string>);
static_assert(!can_borrow_string_view<phi<std::string>>);

static_assert(can_stream_insert<std::string>);
static_assert(!can_stream_insert<phi<std::string>>);

static_assert(can_std_format<std::string>);
static_assert(!can_std_format<phi<std::string>>);

static_assert(can_logger_info<std::string>);
static_assert(!can_logger_info<phi<std::string>>);

static_assert(can_web_json_escape<std::string>);
static_assert(!can_web_json_escape<phi<std::string>>);

static_assert(can_web_error_response<std::string>);
static_assert(!can_web_error_response<phi<std::string>>);

static_assert(can_nested_extract_and_escape<std::string>);
static_assert(!can_nested_extract_and_escape<phi<std::string>>);

static_assert(can_custom_serialize<std::string>);
static_assert(!can_custom_serialize<phi<std::string>>);

// Derived operations stay wrapped in phi<std::string>
static_assert(std::is_same_v<
              decltype(phi_reviewed_ops::normalize_dicom_person_name(
                  std::declval<phi<std::string>&&>())),
              kcenon::pacs::Result<phi<std::string>>>);
static_assert(std::is_same_v<
              decltype(phi_reviewed_ops::mask_to_family_initial(
                  std::declval<phi<std::string>&&>())),
              kcenon::pacs::Result<phi<std::string>>>);

// Type alias and aggregate member preserve identical restrictions
using protected_patient_name_alias = phi<std::string>;
static_assert(!can_copy_to_string<protected_patient_name_alias>);
static_assert(!can_web_json_escape<protected_patient_name_alias>);
static_assert(!can_stream_insert<decltype(candidate_c_aggregate::name)>);
static_assert(!can_web_json_escape<decltype(candidate_c_aggregate::name)>);

// Legacy public patient_record::patient_name stays untouched std::string
static_assert(std::is_same_v<decltype(patient_record::patient_name), std::string>);
static_assert(std::is_copy_constructible_v<patient_record>);

auto make_local_temp_dir(const std::string& prefix) -> std::filesystem::path {
    static std::atomic<uint64_t> seq{1};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() /
               (prefix + "_" + std::to_string(now) + "_" +
                std::to_string(seq.fetch_add(1)));
    std::filesystem::create_directories(dir);
    return dir;
}

struct scoped_temp_dir {
    std::filesystem::path path;
    explicit scoped_temp_dir(const std::string& prefix)
        : path(make_local_temp_dir(prefix)) {}
    ~scoped_temp_dir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

auto now_epoch_s() -> int64_t {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

class simple_unit_policy : public patient_disclosure_policy {
public:
    explicit simple_unit_policy(std::vector<int64_t> allowed_pks = {1})
        : allowed_pks_(std::move(allowed_pks)) {}

    [[nodiscard]] auto active_policy_revision() const -> std::string override {
        return "synthetic_1";
    }

    [[nodiscard]] auto resolve_scope(const verified_request_context& ctx) const
        -> kcenon::pacs::Result<patient_access_scope> override {
        patient_access_scope scope;
        scope.policy_revision = "synthetic_1";
        scope.allow_counts = true;
        scope.allow_list = true;
        scope.allow_detail = true;
        scope.allowed_patient_pks = allowed_pks_;
        scope.allow_all_studies = true;
        if (ctx.subject() == "U2") {
            scope.list_fields = static_cast<patient_field_mask>(
                patient_field::patient_id);
            scope.detail_fields = static_cast<patient_field_mask>(
                patient_field::patient_id);
        } else {
            scope.list_fields =
                patient_field::patient_id | patient_field::patient_name;
            scope.detail_fields = patient_field::patient_id |
                                  patient_field::patient_name |
                                  patient_field::birth_date;
        }
        scope.allowed_filters = patient_filter_field::patient_id |
                                patient_filter_field::patient_name;
        scope.allow_sort_by_patient_name = true;
        return kcenon::common::ok(std::move(scope));
    }

private:
    std::vector<int64_t> allowed_pks_;
};

struct unit_writer_fixture {
    scoped_temp_dir dir;
    std::shared_ptr<index_database> db;
    std::shared_ptr<scoped_patient_storage> storage;
    std::shared_ptr<release_store_fault_injector> faults;
    std::shared_ptr<release_approval_store> store;
    std::shared_ptr<simple_unit_policy> policy;
    std::shared_ptr<std::atomic<bool>> stopped;
    protected_patient_read_config cfg;
    std::unique_ptr<protected_patient_read_service> service;
    int64_t p1_pk{0};

    explicit unit_writer_fixture(const std::string& prefix)
        : dir(prefix),
          faults(std::make_shared<release_store_fault_injector>()),
          stopped(std::make_shared<std::atomic<bool>>(false)) {
        auto db_res = index_database::open((dir.path / "index.db").string());
        REQUIRE(db_res.is_ok());
        db = std::shared_ptr<index_database>(std::move(db_res.value()));
        auto p1 = db->upsert_patient("TEST-001", "SAMPLE^A", "20000101", "O");
        REQUIRE(p1.is_ok());
        p1_pk = p1.value();
        storage = std::make_shared<scoped_patient_storage>(*db);

        release_approval_store_config scfg;
        scfg.db_path = dir.path / "release_approvals.db";
        scfg.forbidden_shared_db_path = dir.path / "index.db";
        scfg.fault_injector = faults;
        auto st_res = release_approval_store::open(scfg);
        REQUIRE(st_res.is_ok());
        store = std::shared_ptr<release_approval_store>(
            std::move(st_res.value()));

        policy = std::make_shared<simple_unit_policy>(std::vector<int64_t>{p1_pk});

        cfg.enabled = true;
        cfg.allow_external_disclosure = true;
        cfg.close_legacy_patient_routes = true;
        cfg.required_policy_revision = "synthetic_1";
        cfg.required_purpose = "test_read";
        cfg.required_recipient = "test_client";
        cfg.required_organization = "org-pilot";
        cfg.implementation_profile =
            protected_read_implementation_profile::candidate_c;

        service = std::make_unique<protected_patient_read_service>(
            cfg, storage, policy, store, stopped);
    }

    [[nodiscard]] auto verify_ctx(const std::string& sub,
                                  const std::string& sid,
                                  int64_t exp_offset_s = 3600) const
        -> verified_request_bundle {
        verified_request_verifier verifier(cfg, policy, stopped);
        request_verification_input input;
        auth::jwt_claims claims;
        claims.sub = sub;
        claims.jti = sid;
        claims.exp = now_epoch_s() + exp_offset_s;
        claims.org = "org-pilot";
        claims.purpose = "test_read";
        claims.recipient = "test_client";
        claims.policy_revision = "synthetic_1";
        claims.scopes = {"pacs.read"};
        input.authenticated_claims = claims;
        auto v = verifier.verify(input);
        REQUIRE(std::holds_alternative<verified_request_bundle>(v));
        return std::move(std::get<verified_request_bundle>(v));
    }

    [[nodiscard]] auto approve_detail(
        const verified_request_context& ctx,
        const patient_access_scope& scope,
        int64_t patient_pk,
        uint64_t snapshot_id,
        const std::string& ev_key) -> release_permit {
        release_approval_request req;
        req.event_key = ev_key;
        req.operation_ref = std::string(ctx.request_ref());
        req.attempt_id = "att-" + ev_key;
        req.subject = std::string(ctx.subject());
        req.session_id = std::string(ctx.session_id());
        req.recipient = std::string(ctx.recipient());
        req.purpose = std::string(ctx.purpose());
        req.policy_revision = std::string(ctx.policy_revision());
        req.operation = release_operation_kind::detail;
        req.snapshot_id = snapshot_id;
        req.expires_at_epoch_s = ctx.expires_at_epoch_s();
        release_scope_target tgt;
        tgt.kind = release_target_kind::patient_row;
        tgt.patient_pk = patient_pk;
        tgt.field_mask =
            canonical_field_mask_string(scope.detail_fields, true);
        req.targets.push_back(std::move(tgt));

        auto rec = store->record_approval(req);
        REQUIRE(rec.is_ok());
        return service->make_permit_for_test(rec.value(), req);
    }
};

}  // namespace

// ============================================================================
// W10 V31: Ownership lifecycle, zero-copy move, invalidation, transforms, release
// ============================================================================

TEST_CASE(
    "W10 V31: phi<std::string> ownership, zero-copy move, invalidation, "
    "transforms, and deterministic release",
    "[phi][w10][v31]") {
    const auto before = read_phi_lifecycle_snapshot();
    unit_writer_fixture fx("phi_w10_v31");
    auto bundle = fx.verify_ctx("U1", "sess-v31");

    {
        // Non-SSO synthetic string (> 64 bytes) to prove zero extra heap copies
        std::string raw_name =
            "SYNTHETIC_NON_SSO_PATIENT_NAME_BUFFER_ZERO_COPY_CHECK_0123456789^ALPHA   ";
        const char* const initial_heap_ptr = raw_name.data();

        scoped_detail_result raw_detail;
        raw_detail.snapshot_id = 42u;
        raw_detail.lock_released_on_return = true;
        scoped_patient_row raw_row;
        raw_row.internal_patient_pk = fx.p1_pk;
        raw_row.patient_id = "TEST-001";
        raw_row.patient_name = std::move(raw_name);
        raw_row.birth_date = "20000101";
        raw_detail.row.emplace(std::move(raw_row));

        REQUIRE(raw_detail.row->patient_name->data() == initial_heap_ptr);

        // Trusted boundary conversion moves patient_name without allocating
        phi_detail_result c_detail =
            phi_read_model_converter::convert_detail(std::move(raw_detail));
        REQUIRE_FALSE(raw_detail.row.has_value());
        REQUIRE(c_detail.row.has_value());
        REQUIRE(c_detail.row->patient_name.has_value());
        CHECK(c_detail.row->patient_name->is_present());

        // Move construction invalidates moved-from instance
        phi<std::string> moved_once(std::move(*c_detail.row->patient_name));
        CHECK_FALSE(c_detail.row->patient_name->is_present());
        CHECK(moved_once.is_present());

        // Move assignment invalidates moved-from instance
        phi<std::string> moved_twice =
            phi_read_model_converter::wrap_from_trusted_boundary(
                std::string("DISCARDED^TEMP"));
        moved_twice = std::move(moved_once);
        CHECK_FALSE(moved_once.is_present());
        CHECK(moved_twice.is_present());

        // Self-move assignment preserves validity safely
        auto* self_ptr = &moved_twice;
        *self_ptr = std::move(moved_twice);
        CHECK(moved_twice.is_present());

        // Approved in-place transform keeps derived value wrapped and preserves buffer
        auto normalized_res =
            phi_reviewed_ops::normalize_dicom_person_name(std::move(moved_twice));
        REQUIRE(normalized_res.is_ok());
        CHECK_FALSE(moved_twice.is_present());
        CHECK(normalized_res.value().is_present());

        // Attempting transforms or writer output on moved-from value fails closed (0 disclosure)
        const auto rej_before =
            read_phi_lifecycle_snapshot().moved_from_rejections;
        auto bad_norm =
            phi_reviewed_ops::normalize_dicom_person_name(std::move(moved_once));
        CHECK(bad_norm.is_err());
        CHECK(bad_norm.error().code == kcenon::pacs::error_codes::phi_conflict);

        auto bad_mask =
            phi_reviewed_ops::mask_to_family_initial(std::move(moved_twice));
        CHECK(bad_mask.is_err());
        CHECK(bad_mask.error().code == kcenon::pacs::error_codes::phi_conflict);

        // Writer also rejects moved-from phi without emitting any bytes
        {
            phi_detail_result moved_from_detail;
            moved_from_detail.snapshot_id = 42u;
            moved_from_detail.lock_released_on_return = true;
            phi_patient_row r;
            r.internal_patient_pk = fx.p1_pk;
            r.patient_id = "TEST-001";
            r.patient_name.emplace(std::move(moved_once));  // still invalidated
            r.birth_date = "20000101";
            moved_from_detail.row.emplace(std::move(r));

            auto p_rej = fx.approve_detail(bundle.context, bundle.scope,
                                           fx.p1_pk, 42u, "ev-v31-moved-from");
            auto w_rej = candidate_c_release_writer::write_detail(
                std::move(p_rej), bundle.context, bundle.scope,
                std::move(moved_from_detail), "pref_v31_moved", 0u, 1024u);
            CHECK(w_rej.is_err());
            CHECK(w_rej.error().code == kcenon::pacs::error_codes::phi_conflict);
        }
        CHECK(read_phi_lifecycle_snapshot().moved_from_rejections >=
              rej_before + 3u);

        // Approved writer consumes normalized phi with exact same heap pointer (0 extra copies!)
        c_detail.row->patient_name.emplace(std::move(normalized_res.value()));
        const char* consumed_heap_ptr = nullptr;
        auto permit = fx.approve_detail(bundle.context, bundle.scope, fx.p1_pk,
                                        42u, "ev-v31-zerocopy");
        auto written = candidate_c_release_writer::write_detail(
            std::move(permit), bundle.context, bundle.scope,
            std::move(c_detail), "pref_v31_ok", 0u, 4096u, false,
            &consumed_heap_ptr);
        REQUIRE(written.is_ok());
        REQUIRE(consumed_heap_ptr == initial_heap_ptr);
        CHECK(written.value().json_body.find(
                  "SYNTHETIC_NON_SSO_PATIENT_NAME_BUFFER_ZERO_COPY_CHECK_0123456789^ALPHA\"") !=
              std::string::npos);

        // Approved UTF-8 safe masking transform keeps derived value wrapped in phi
        auto masked_res = phi_reviewed_ops::mask_to_family_initial(
            phi_read_model_converter::wrap_from_trusted_boundary(
                std::string("\xED\x95\xA9\xEC\x84\xB1^\xEC\x8B\x9C\xED\x97\x98")));
        REQUIRE(masked_res.is_ok());
        phi_detail_result mask_detail;
        mask_detail.snapshot_id = 43u;
        mask_detail.lock_released_on_return = true;
        phi_patient_row mr;
        mr.internal_patient_pk = fx.p1_pk;
        mr.patient_id = "TEST-001";
        mr.patient_name.emplace(std::move(masked_res.value()));
        mr.birth_date = "20000101";
        mask_detail.row.emplace(std::move(mr));
        auto mask_permit = fx.approve_detail(
            bundle.context, bundle.scope, fx.p1_pk, 43u, "ev-v31-masked");
        auto mask_out = candidate_c_release_writer::write_detail(
            std::move(mask_permit), bundle.context, bundle.scope,
            std::move(mask_detail), "pref_v31_mask", 0u, 4096u);
        REQUIRE(mask_out.is_ok());
        CHECK(mask_out.value().json_body.find("\xED\x95\xA9***") !=
              std::string::npos);

        // Deterministic resource release on approval failure, serializer fault, and cancellation
        fx.faults->arm(release_store_fault::commit_failure, true);
        auto err_approval =
            fx.service->handle_list(bundle.context, "/api/v2/patients", 128u);
        CHECK(err_approval.status_code == 503);

        fx.service->arm_transport_fault(
            protected_transport_fault::serializer_failed_after_approval, true);
        auto err_ser =
            fx.service->handle_list(bundle.context, "/api/v2/patients", 128u);
        CHECK(err_ser.status_code == 500);

        fx.stopped->store(true, std::memory_order_release);
        auto err_stop =
            fx.service->handle_list(bundle.context, "/api/v2/patients", 128u);
        CHECK(err_stop.status_code == 503);
        fx.stopped->store(false, std::memory_order_release);
    }

    const auto after = read_phi_lifecycle_snapshot();
    CHECK(after.active_instances == before.active_instances);
    CHECK(after.constructed > before.constructed);
    CHECK(after.move_constructed > before.move_constructed);
    CHECK(after.consumed_by_writer >= before.consumed_by_writer + 2u);
    CHECK(after.destroyed - before.destroyed ==
          (after.constructed - before.constructed) +
              (after.move_constructed - before.move_constructed));
}

// ============================================================================
// W10 V32: Type API compile-time guarantees & C++ runtime check boundaries
// ============================================================================

TEST_CASE(
    "W10 V32: phi<T> rejects copies, conversions, borrowed storage, callbacks, "
    "and arbitrary unwrapping while documenting runtime C++ checks",
    "[phi][w10][v32]") {
    // Compile-time checks verified above via static_assert; assert again at runtime
    CHECK_FALSE(std::is_copy_constructible_v<phi<std::string>>);
    CHECK_FALSE(std::is_copy_assignable_v<phi<std::string>>);
    CHECK_FALSE(can_copy_to_string<phi<std::string>>);
    CHECK_FALSE(can_borrow_string_view<phi<std::string>>);
    CHECK_FALSE(phi_owning_storage<std::string_view>);
    CHECK_FALSE(phi_owning_storage<const char*>);
    CHECK_FALSE(phi_owning_storage<std::string&>);
    CHECK_FALSE(has_raw_getter_or_callback<phi<std::string>>);

    // Runtime C++ guarantee #1: moved-from use is rejected dynamically (no disclosure)
    auto original = phi_read_model_converter::wrap_from_trusted_boundary(
        std::string("SYNTHETIC^RUNTIME"));
    auto target = std::move(original);
    CHECK_FALSE(original.is_present());
    CHECK(target.is_present());
    auto moved_from_res =
        phi_reviewed_ops::normalize_dicom_person_name(std::move(original));
    CHECK(moved_from_res.is_err());

    // Runtime C++ guarantee #2: single-use release_permit rejects second consumption
    unit_writer_fixture fx("phi_w10_v32");
    auto bundle = fx.verify_ctx("U1", "sess-v32");
    auto permit = fx.approve_detail(bundle.context, bundle.scope, fx.p1_pk, 7u,
                                    "ev-v32-single-use");
    auto make_det = [&]() {
        phi_detail_result d;
        d.snapshot_id = 7u;
        d.lock_released_on_return = true;
        phi_patient_row r;
        r.internal_patient_pk = fx.p1_pk;
        r.patient_id = "TEST-001";
        r.patient_name.emplace(
            phi_read_model_converter::wrap_from_trusted_boundary(
                std::string("SYNTHETIC^SINGLE")));
        r.birth_date = "20000101";
        d.row.emplace(std::move(r));
        return d;
    };

    auto first = candidate_c_release_writer::write_detail(
        std::move(permit), bundle.context, bundle.scope, make_det(),
        "pref_v32_1", 0u, 4096u);
    REQUIRE(first.is_ok());
    CHECK(permit.is_consumed());

    auto second = candidate_c_release_writer::write_detail(
        std::move(permit), bundle.context, bundle.scope, make_det(),
        "pref_v32_1", 0u, 4096u);
    CHECK(second.is_err());
    CHECK(second.error().code == kcenon::pacs::error_codes::phi_conflict);
}

// ============================================================================
// W10 V33: Ordinary handler isolation & foreign permit rejection vs real writer
// ============================================================================

TEST_CASE(
    "W10 V33: ordinary handlers cannot reach raw records, DB, unguarded "
    "writers, or another request's permit while authorized writer succeeds",
    "[phi][w10][v33]") {
    unit_writer_fixture fx("phi_w10_v33");
    auto bundle_u1 = fx.verify_ctx("U1", "sess-v33-a");
    auto bundle_u1_other_sess = fx.verify_ctx("U1", "sess-v33-b");
    auto bundle_u2 = fx.verify_ctx("U2", "sess-v33-u2");

    auto make_det = [&](int64_t pk, uint64_t snap) {
        phi_detail_result d;
        d.snapshot_id = snap;
        d.lock_released_on_return = true;
        phi_patient_row r;
        r.internal_patient_pk = pk;
        r.patient_id = "TEST-001";
        r.patient_name.emplace(
            phi_read_model_converter::wrap_from_trusted_boundary(
                std::string("SYNTHETIC^BOUNDARY")));
        r.birth_date = "20000101";
        d.row.emplace(std::move(r));
        return d;
    };

    // Another session's permit cannot authorize this request
    auto foreign_sess_permit = fx.approve_detail(
        bundle_u1_other_sess.context, bundle_u1_other_sess.scope, fx.p1_pk,
        10u, "ev-v33-foreign-sess");
    auto r_foreign_sess = candidate_c_release_writer::write_detail(
        std::move(foreign_sess_permit), bundle_u1.context, bundle_u1.scope,
        make_det(fx.p1_pk, 10u), "pref_v33", 0u, 4096u);
    CHECK(r_foreign_sess.is_err());
    CHECK(r_foreign_sess.error().code ==
          kcenon::pacs::error_codes::phi_access_denied);

    // Another principal's permit cannot authorize this request
    auto foreign_sub_permit = fx.approve_detail(
        bundle_u2.context, bundle_u2.scope, fx.p1_pk, 10u, "ev-v33-foreign-sub");
    auto r_foreign_sub = candidate_c_release_writer::write_detail(
        std::move(foreign_sub_permit), bundle_u1.context, bundle_u1.scope,
        make_det(fx.p1_pk, 10u), "pref_v33", 0u, 4096u);
    CHECK(r_foreign_sub.is_err());
    CHECK(r_foreign_sub.error().code ==
          kcenon::pacs::error_codes::phi_access_denied);

    // Wrong operation kind (counts permit used on detail) is rejected
    release_approval_request counts_req;
    counts_req.event_key = "ev-v33-wrong-op";
    counts_req.operation_ref = std::string(bundle_u1.context.request_ref());
    counts_req.attempt_id = "att-v33-wrong-op";
    counts_req.subject = std::string(bundle_u1.context.subject());
    counts_req.session_id = std::string(bundle_u1.context.session_id());
    counts_req.recipient = std::string(bundle_u1.context.recipient());
    counts_req.purpose = std::string(bundle_u1.context.purpose());
    counts_req.policy_revision = std::string(bundle_u1.context.policy_revision());
    counts_req.operation = release_operation_kind::counts;
    counts_req.snapshot_id = 10u;
    counts_req.expires_at_epoch_s = bundle_u1.context.expires_at_epoch_s();
    release_scope_target ct;
    ct.kind = release_target_kind::aggregate_counts;
    ct.patient_count = 1u;
    ct.study_count = 0u;
    ct.field_mask = "total_patients,total_studies";
    counts_req.targets.push_back(std::move(ct));
    auto counts_rec = fx.store->record_approval(counts_req);
    REQUIRE(counts_rec.is_ok());
    auto wrong_op_permit =
        fx.service->make_permit_for_test(counts_rec.value(), counts_req);
    auto r_wrong_op = candidate_c_release_writer::write_detail(
        std::move(wrong_op_permit), bundle_u1.context, bundle_u1.scope,
        make_det(fx.p1_pk, 10u), "pref_v33", 0u, 4096u);
    CHECK(r_wrong_op.is_err());
    CHECK(r_wrong_op.error().code ==
          kcenon::pacs::error_codes::phi_access_denied);

    // Real authorized writer bound to the matching request & approval succeeds
    const std::string ref = fx.service->issue_patient_ref(
        bundle_u1.context, fx.p1_pk);
    auto live_ok = fx.service->handle_detail(
        bundle_u1.context, ref, "/api/v2/patients/" + ref, 128u);
    CHECK(live_ok.status_code == 200);
    REQUIRE(live_ok.release_ref.has_value());
    CHECK_FALSE(live_ok.release_ref->empty());
    CHECK(live_ok.body.find("\"patient_id\":\"TEST-001\"") != std::string::npos);
    CHECK(live_ok.body.find("\"patient_name\":\"SAMPLE^A\"") !=
          std::string::npos);

    // Principal without patient_name field permission (U2) never discloses patient_name
    const std::string u2_ref = fx.service->issue_patient_ref(
        bundle_u2.context, fx.p1_pk);
    auto u2_ok = fx.service->handle_detail(
        bundle_u2.context, u2_ref, "/api/v2/patients/" + u2_ref, 128u);
    CHECK(u2_ok.status_code == 200);
    CHECK(u2_ok.body.find("\"patient_id\":\"TEST-001\"") != std::string::npos);
    CHECK(u2_ok.body.find("patient_name") == std::string::npos);
    CHECK(u2_ok.body.find("SAMPLE^A") == std::string::npos);
}

// ============================================================================
// W11 V34: Eight paired controls vs C rejections + linked approved writer
// ============================================================================

TEST_CASE(
    "W11 V34: eight output sinks compile on B controls, reject Candidate C "
    "phi<std::string>, and approved C writer links and executes",
    "[phi][w11][v34]") {
    // Execute all 8 Baseline B plain-field controls (including legacy patient_record)
    patient_record legacy;
    legacy.patient_id = "CTRL-001";
    legacy.patient_name = "CTRL^NAME";
    CHECK(legacy.is_valid());

    scoped_patient_row b_row;
    b_row.internal_patient_pk = 1;
    b_row.patient_id = "CTRL-001";
    b_row.patient_name = "CTRL^NAME";

    // 1. std::string copy
    std::string c1 = *b_row.patient_name;
    CHECK(c1 == "CTRL^NAME");
    // 2. std::string_view borrow
    std::string_view c2(*b_row.patient_name);
    CHECK(c2 == "CTRL^NAME");
    // 3. std::ostream <<
    std::ostringstream c3;
    c3 << *b_row.patient_name;
    CHECK(c3.str() == "CTRL^NAME");
    // 4. std::format / compat::format
    auto c4 = kcenon::pacs::compat::format("{}", *b_row.patient_name);
    CHECK(c4 == "CTRL^NAME");
    // 5. logger_adapter formatted overload compiles & links (guarded so test logs stay quiet)
    if (false) {
        kcenon::pacs::integration::logger_adapter::info("{}", *b_row.patient_name);
    }
    // 6. web::json_escape
    auto c6 = json_escape(*b_row.patient_name);
    CHECK(c6 == "CTRL^NAME");
    // 7. web::make_error_json
    auto c7 = make_error_json("CTRL_ERR", *b_row.patient_name);
    CHECK(c7.find("CTRL^NAME") != std::string::npos);
    // 8. Nested extraction (Result<vector<optional<string>>>) -> json_escape
    std::vector<std::optional<std::string>> b_vec;
    b_vec.push_back(*b_row.patient_name);
    auto b_nested =
        kcenon::pacs::Result<std::vector<std::optional<std::string>>>::ok(
            std::move(b_vec));
    CHECK(json_escape(*b_nested.value()[0]) == "CTRL^NAME");

    // Verify all 8 C-negative traits are false while all 8 B-control traits are true
    const bool b_all_true =
        can_copy_to_string<std::string> &&
        can_borrow_string_view<std::string> &&
        can_stream_insert<std::string> &&
        can_std_format<std::string> &&
        can_logger_info<std::string> &&
        can_web_json_escape<std::string> &&
        can_web_error_response<std::string> &&
        can_nested_extract_and_escape<std::string>;
    const bool c_all_rejected =
        !can_copy_to_string<phi<std::string>> &&
        !can_borrow_string_view<phi<std::string>> &&
        !can_stream_insert<phi<std::string>> &&
        !can_std_format<phi<std::string>> &&
        !can_logger_info<phi<std::string>> &&
        !can_web_json_escape<phi<std::string>> &&
        !can_web_error_response<phi<std::string>> &&
        !can_nested_extract_and_escape<phi<std::string>>;
    CHECK(b_all_true);
    CHECK(c_all_rejected);

    // Linked and executed approved Candidate C writer succeeds
    unit_writer_fixture fx("phi_w11_v34");
    auto bundle = fx.verify_ctx("U1", "sess-v34");
    auto permit = fx.approve_detail(bundle.context, bundle.scope, fx.p1_pk, 1u,
                                    "ev-v34-approved");
    phi_detail_result c_det;
    c_det.snapshot_id = 1u;
    c_det.lock_released_on_return = true;
    c_det.row.emplace(phi_read_model_converter::convert_row(std::move(b_row)));
    c_det.row->internal_patient_pk = fx.p1_pk;
    auto out = candidate_c_release_writer::write_detail(
        std::move(permit), bundle.context, bundle.scope, std::move(c_det),
        "pref_v34", 0u, 4096u);
    REQUIRE(out.is_ok());
    CHECK(out.value().json_body.find("\"patient_name\":\"CTRL^NAME\"") !=
          std::string::npos);
}

// ============================================================================
// W11 V35: Aliases, lambdas, custom serializers, aggregates, nested containers
// ============================================================================

TEST_CASE(
    "W11 V35: aliases, lambdas, custom serializers, aggregates, and nested "
    "Result/vector/optional distinguish container construction from output sinks",
    "[phi][w11][v35]") {
    unit_writer_fixture fx("phi_w11_v35");
    auto bundle = fx.verify_ctx("U1", "sess-v35");

    // Non-SSO synthetic payload verifying zero extra copies across every container layer
    std::string raw_name =
        "SYNTHETIC_NESTED_CONTAINER_ZERO_COPY_BOUNDARY_PROOF_0123456789^BETA";
    const char* const original_ptr = raw_name.data();

    // 1. Type alias move construction
    protected_patient_name_alias aliased =
        phi_read_model_converter::wrap_from_trusted_boundary(std::move(raw_name));
    CHECK(aliased.is_present());

    // 2. std::optional<phi<std::string>> move construction & extraction
    std::optional<phi<std::string>> opt_name;
    opt_name.emplace(std::move(aliased));
    CHECK_FALSE(aliased.is_present());
    REQUIRE(opt_name.has_value());

    // 3. std::vector<std::optional<phi<std::string>>> move construction
    std::vector<std::optional<phi<std::string>>> vec_names;
    vec_names.reserve(1u);
    vec_names.push_back(std::move(opt_name));

    // 4. Result<std::vector<std::optional<phi<std::string>>>> move construction
    auto res_nested =
        kcenon::pacs::Result<std::vector<std::optional<phi<std::string>>>>::ok(
            std::move(vec_names));
    REQUIRE(res_nested.is_ok());

    // 5. Extract from Result -> vector -> optional -> move-capturing lambda
    auto move_lambda =
        [captured = std::move(*res_nested.value()[0])]() mutable
        -> phi<std::string> { return std::move(captured); };
    auto from_lambda = move_lambda();
    CHECK(from_lambda.is_present());

    // 6. Move into custom aggregate struct
    candidate_c_aggregate agg{fx.p1_pk, std::move(from_lambda)};
    CHECK_FALSE(from_lambda.is_present());
    CHECK(agg.name.is_present());

    // 7. Custom generic serializer works on std::string control, rejected on phi<std::string>
    CHECK(custom_generic_serializer(std::string("CTRL")) ==
          R"({"v":"CTRL"})");
    CHECK_FALSE(can_custom_serialize<decltype(agg.name)>);
    CHECK_FALSE(can_custom_serialize<protected_patient_name_alias>);

    // 8. Final approved writer sink succeeds with exact same heap buffer (0 copies!)
    phi_detail_result det;
    det.snapshot_id = 99u;
    det.lock_released_on_return = true;
    phi_patient_row row;
    row.internal_patient_pk = agg.pk;
    row.patient_id = "TEST-001";
    row.patient_name.emplace(std::move(agg.name));
    row.birth_date = "20000101";
    det.row.emplace(std::move(row));
    CHECK_FALSE(agg.name.is_present());

    const char* writer_ptr = nullptr;
    auto permit = fx.approve_detail(bundle.context, bundle.scope, fx.p1_pk,
                                    99u, "ev-v35-nested");
    auto out = candidate_c_release_writer::write_detail(
        std::move(permit), bundle.context, bundle.scope, std::move(det),
        "pref_v35", 0u, 4096u, false, &writer_ptr);
    REQUIRE(out.is_ok());
    REQUIRE(writer_ptr == original_ptr);
    CHECK(out.value().json_body.find(
              "SYNTHETIC_NESTED_CONTAINER_ZERO_COPY_BOUNDARY_PROOF_0123456789^BETA") !=
          std::string::npos);
}

// ============================================================================
// W11 V36: Live Baseline B vs Candidate C 64-vector HTTP + Audit Scope Parity
// ============================================================================

#ifdef PACS_WITH_DIGITAL_SIGNATURES
namespace {

using namespace kcenon::pacs::web::test_support;

struct parity_vector_record {
    std::string id;
    int status{0};
    std::string normalized_body;
    std::string contract_version;
    std::string cache_control;
    bool has_release_ref{false};
    std::string request_ref;
    std::string audit_signature;

    auto operator==(const parity_vector_record&) const -> bool = default;
};

struct parity_live_env {
    std::filesystem::path dir;
    std::shared_ptr<index_database> db;
    w03_fixture_ids ids;
    std::shared_ptr<release_store_fault_injector> faults;
    std::shared_ptr<release_approval_store> store;
    std::shared_ptr<w03_test_policy> policy;
    ephemeral_rsa_signer signer;
    std::shared_ptr<auth::oauth2_middleware> oauth;
    std::unique_ptr<rest_server> server;
    uint16_t port{0};

    parity_live_env(const std::string& prefix,
                    protected_read_implementation_profile profile)
        : dir(make_local_temp_dir(prefix)) {
        auto db_res = index_database::open((dir / "index.db").string());
        if (db_res.is_err()) {
            throw std::runtime_error(db_res.error().message);
        }
        db = std::shared_ptr<index_database>(std::move(db_res.value()));
        ids = seed_w03_fixture(*db);

        faults = std::make_shared<release_store_fault_injector>();
        release_approval_store_config scfg;
        scfg.db_path = dir / "release_approvals.db";
        scfg.forbidden_shared_db_path = dir / "index.db";
        scfg.fault_injector = faults;
        auto st_res = release_approval_store::open(scfg);
        if (st_res.is_err()) {
            throw std::runtime_error(st_res.error().message);
        }
        store = std::shared_ptr<release_approval_store>(
            std::move(st_res.value()));

        policy = std::make_shared<w03_test_policy>(ids, "synthetic_1");

        auth::oauth2_config ocfg;
        ocfg.enabled = true;
        ocfg.issuer = "https://issuer.example.test";
        ocfg.audience = "pacs";
        ocfg.allow_unknown_users = true;
        ocfg.clock_skew_seconds = 60;
        auto jwks = std::make_shared<auth::jwks_provider>();
        REQUIRE(jwks->load_from_json(signer.jwks_json()));
        oauth = std::make_shared<auth::oauth2_middleware>(ocfg);
        oauth->set_jwks_provider(jwks);

        port = reserve_port();
        rest_server_config cfg;
        cfg.bind_address = "127.0.0.1";
        cfg.port = port;
        cfg.concurrency = 2;
        cfg.enable_cors = true;
        cfg.cors_allowed_origins = "https://viewer.example.test";
        cfg.enable_rest_api = true;
        cfg.protected_patient_read = make_pilot_protected_config();
        cfg.protected_patient_read.implementation_profile = profile;

        server = std::make_unique<rest_server>(cfg);
        server->set_database(db);
        server->set_oauth2_middleware(oauth);
        server->set_patient_disclosure_policy(policy);
        server->set_release_approval_store(store);
        server->start_async();
        REQUIRE(server->is_running());
    }

    ~parity_live_env() {
        if (server) {
            server->stop();
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    [[nodiscard]] auto make_verified_ctx_for_ref(const std::string& sub,
                                                 const std::string& sid,
                                                 int64_t exp_s) const
        -> verified_request_context {
        auto cfg = make_pilot_protected_config();
        verified_request_verifier verifier(cfg, policy);
        request_verification_input input;
        auth::jwt_claims claims;
        claims.sub = sub;
        claims.jti = sid;
        claims.exp = exp_s;
        claims.org = "org-pilot";
        claims.purpose = "test_read";
        claims.recipient = "test_client";
        claims.policy_revision = "synthetic_1";
        claims.scopes = {"pacs.read"};
        input.authenticated_claims = claims;
        auto v = verifier.verify(input);
        REQUIRE(std::holds_alternative<verified_request_bundle>(v));
        return std::move(std::get<verified_request_bundle>(v).context);
    }
};

auto normalize_patient_refs(std::string body) -> std::string {
    std::map<std::string, std::string> token_map;
    std::size_t pos = 0u;
    const std::string needle = "\"patient_ref\":\"";
    while ((pos = body.find(needle, pos)) != std::string::npos) {
        const std::size_t start = pos + needle.size();
        const std::size_t end = body.find('"', start);
        if (end == std::string::npos) {
            // Truncated response inside per-session HMAC patient_ref (T056)
            if (body.compare(start, 5u, "pref_") == 0) {
                const std::string suffix_len =
                    std::to_string(body.size() - start);
                body.replace(start, body.size() - start,
                             "PREF_TRUNC_" + suffix_len);
            }
            break;
        }
        const std::string tok = body.substr(start, end - start);
        auto it = token_map.find(tok);
        if (it == token_map.end()) {
            const std::string placeholder =
                "PREF_NORM_" + std::to_string(token_map.size());
            it = token_map.emplace(tok, placeholder).first;
        }
        body.replace(start, end - start, it->second);
        pos = start + it->second.size() + 1u;
    }
    return body;
}

auto summarize_audit_record(const release_approval_store& store,
                            const std::string& release_ref) -> std::string {
    if (release_ref.empty()) {
        return "NONE";
    }
    auto summaries = store.export_sanitized_summaries();
    if (summaries.is_err()) {
        return "ERR_SUMMARY";
    }
    const release_approval_summary* matched = nullptr;
    for (const auto& s : summaries.value()) {
        if (s.release_ref == release_ref) {
            matched = &s;
            break;
        }
    }
    if (matched == nullptr) {
        return "MISSING";
    }
    audit_reviewer_context reviewer{"parity-auditor", true};
    auto scopes = store.reconstruct_scope(reviewer, release_ref);
    if (scopes.is_err()) {
        return "ERR_SCOPE";
    }
    std::ostringstream oss;
    oss << matched->operation_kind << "|" << matched->subject << "|"
        << matched->recipient << "|" << matched->purpose << "|"
        << matched->policy_revision << "|"
        << matched->latest_delivery_state.value_or("none") << "|"
        << (matched->reconcile_required ? 1 : 0) << "|";
    for (const auto& t : scopes.value()) {
        oss << static_cast<int>(t.kind) << ":" << t.patient_pk.value_or(-1)
            << ":" << t.patient_count.value_or(0) << ":"
            << t.study_count.value_or(0) << ":" << t.field_mask << ";";
    }
    return oss.str();
}

auto replay_64_w03_vectors(protected_read_implementation_profile profile)
    -> std::vector<parity_vector_record> {
    const std::string prefix =
        profile == protected_read_implementation_profile::baseline_b
            ? "phi_w11_v36_b"
            : "phi_w11_v36_c";
    parity_live_env env(prefix, profile);

    const int64_t now = current_epoch_s();
    const std::string tok_u1 = env.signer.make_token("U1", "sess-u1", now + 3600);
    const std::string tok_u2 = env.signer.make_token("U2", "sess-u2", now + 3600);
    const std::string tok_u0 = env.signer.make_token("U0", "sess-u0", now + 3600);
    const std::string tok_ud = env.signer.make_token("UD", "sess-ud", now + 3600);
    const std::string tok_ua = env.signer.make_token("UA", "sess-ua", now + 3600);

    std::vector<parity_vector_record> out;
    out.reserve(64u);

    auto record = [&](const std::string& id,
                      const parsed_http_response& r) -> const parsed_http_response& {
        const std::string rel = r.header("x-pacs-release-ref");
        parity_vector_record item;
        item.id = id;
        item.status = r.status;
        item.normalized_body = normalize_patient_refs(r.body);
        item.contract_version = r.header("x-pacs-contract-version");
        item.cache_control = r.header("cache-control");
        item.has_release_ref = !rel.empty();
        item.request_ref = r.header("x-pacs-request-ref");
        item.audit_signature = summarize_audit_record(*env.store, rel);
        out.push_back(std::move(item));
        return r;
    };

    auto get = [&](const std::string& id, const std::string& path,
                   const std::string& tok,
                   const std::string& extra = {}) -> parsed_http_response {
        auto r = http_request(env.port, "GET", path, tok,
                              "X-PACS-Request-Ref: " + id + "\r\n" + extra);
        record(id, r);
        return r;
    };

    // T001-T005: U1
    (void)get("T001", "/api/v2/dashboard/counts", tok_u1);
    auto t002 = get("T002", "/api/v2/patients", tok_u1);
    const auto u1_refs = extract_all_patient_refs(t002.body);
    REQUIRE(u1_refs.size() == 2u);
    (void)get("T003", "/api/v2/patients/" + u1_refs[0], tok_u1);
    auto ctx_u1 = env.make_verified_ctx_for_ref("U1", "sess-u1", now + 3600);
    const std::string u1_p2_ref =
        env.server->issue_protected_patient_ref(ctx_u1, env.ids.p2);
    (void)get("T004", "/api/v2/patients/" + u1_p2_ref, tok_u1);
    (void)get("T005", "/api/v2/patients/" + u1_refs[1], tok_u1);

    // T006-T010: U2
    (void)get("T006", "/api/v2/dashboard/counts", tok_u2);
    auto t007 = get("T007", "/api/v2/patients", tok_u2);
    const auto u2_refs = extract_all_patient_refs(t007.body);
    REQUIRE(u2_refs.size() == 2u);
    auto ctx_u2 = env.make_verified_ctx_for_ref("U2", "sess-u2", now + 3600);
    const std::string u2_p1_ref =
        env.server->issue_protected_patient_ref(ctx_u2, env.ids.p1);
    (void)get("T008", "/api/v2/patients/" + u2_p1_ref, tok_u2);
    (void)get("T009", "/api/v2/patients/" + u2_refs[0], tok_u2);
    (void)get("T010", "/api/v2/patients/" + u2_refs[1], tok_u2);

    // T011-T015: U0
    (void)get("T011", "/api/v2/dashboard/counts", tok_u0);
    (void)get("T012", "/api/v2/patients", tok_u0);
    auto ctx_u0 = env.make_verified_ctx_for_ref("U0", "sess-u0", now + 3600);
    (void)get("T013",
              "/api/v2/patients/" +
                  env.server->issue_protected_patient_ref(ctx_u0, env.ids.p1),
              tok_u0);
    (void)get("T014",
              "/api/v2/patients/" +
                  env.server->issue_protected_patient_ref(ctx_u0, env.ids.p2),
              tok_u0);
    (void)get("T015",
              "/api/v2/patients/" +
                  env.server->issue_protected_patient_ref(ctx_u0, env.ids.p3),
              tok_u0);

    // T016-T020: UD
    (void)get("T016", "/api/v2/dashboard/counts", tok_ud);
    (void)get("T017", "/api/v2/patients", tok_ud);
    (void)get("T018", "/api/v2/patients/pref_ud_1", tok_ud);
    (void)get("T019", "/api/v2/patients/pref_ud_2", tok_ud);
    (void)get("T020", "/api/v2/patients/pref_ud_3", tok_ud);

    // T021-T025: UA
    (void)get("T021", "/api/v2/dashboard/counts", tok_ua);
    auto t022 = get("T022", "/api/v2/patients", tok_ua);
    const auto ua_refs = extract_all_patient_refs(t022.body);
    REQUIRE(ua_refs.size() == 3u);
    (void)get("T023", "/api/v2/patients/" + ua_refs[0], tok_ua);
    (void)get("T024", "/api/v2/patients/" + ua_refs[1], tok_ua);
    (void)get("T025", "/api/v2/patients/" + ua_refs[2], tok_ua);

    // T026-T031: pagination & filters
    (void)get("T026", "/api/v2/patients?limit=1&offset=0", tok_u1);
    (void)get("T027", "/api/v2/patients?limit=1&offset=1", tok_u1);
    (void)get("T028", "/api/v2/patients?limit=20&offset=2", tok_u1);
    (void)get("T029", "/api/v2/patients?patient_name=SAMPLE*", tok_u1);
    (void)get("T030", "/api/v2/patients?patient_id=TEST-002", tok_u1);
    (void)get("T031", "/api/v2/patients?patient_id=TEST-003", tok_u2);

    // T032-T039: parameter & filter/sort rejections
    (void)get("T032", "/api/v2/patients?limit=0", tok_u1);
    (void)get("T033", "/api/v2/patients?limit=101", tok_u1);
    (void)get("T034", "/api/v2/patients?limit=many", tok_u1);
    (void)get("T035", "/api/v2/patients?offset=-1", tok_u1);
    (void)get("T036", "/api/v2/patients?offset=18446744073709551616", tok_u1);
    (void)get("T037", "/api/v2/patients?limit=10&limit=20", tok_u1);
    (void)get("T038", "/api/v2/patients?patient_name=SAMPLE*", tok_u2);
    (void)get("T039", "/api/v2/patients?sort_by=patient_name", tok_u2);

    // T040-T043: reference failure modes
    (void)get("T040", "/api/v2/patients/" + u2_refs[1], tok_u1);
    (void)get("T041", "/api/v2/patients/pref_deadbeef00000000", tok_u1);
    const std::string expired_ref =
        env.server->issue_protected_patient_ref(ctx_u1, env.ids.p3, now - 60);
    (void)get("T042", "/api/v2/patients/" + expired_ref, tok_u1);
    auto temp_p = env.db->upsert_patient("TEST-DEL", "SAMPLE^DEL", "19990101", "O");
    REQUIRE(temp_p.is_ok());
    const std::string del_ref =
        env.server->issue_protected_patient_ref(ctx_u1, temp_p.value());
    REQUIRE(env.db->delete_patient("TEST-DEL").is_ok());
    (void)get("T043", "/api/v2/patients/" + del_ref, tok_u1);

    // T044-T048: auth / expiry / purpose / recipient / policy unavailable
    (void)get("T044", "/api/v2/dashboard/counts", "");
    (void)get("T045", "/api/v2/dashboard/counts",
              env.signer.make_token("U1", "sess-exp", now - 3600));
    (void)get("T046", "/api/v2/dashboard/counts",
              env.signer.make_token("U1", "sess-bp", now + 3600, "pacs.read",
                                    "export"));
    (void)get("T047", "/api/v2/dashboard/counts",
              env.signer.make_token("U1", "sess-br", now + 3600, "pacs.read",
                                    "test_read", "rogue"));
    env.policy->set_unavailable(true);
    (void)get("T048", "/api/v2/dashboard/counts", tok_u1);
    env.policy->set_unavailable(false);

    // T049-T054: durable approval fault modes across counts, list, detail
    env.faults->arm(release_store_fault::commit_failure, true);
    (void)get("T049", "/api/v2/dashboard/counts", tok_u1);
    env.faults->arm(release_store_fault::ack_lost_after_commit, true);
    (void)get("T050", "/api/v2/dashboard/counts", tok_u1);

    env.faults->arm(release_store_fault::commit_failure, true);
    (void)get("T051", "/api/v2/patients", tok_u1);
    env.faults->arm(release_store_fault::ack_lost_after_commit, true);
    (void)get("T052", "/api/v2/patients", tok_u1);

    env.faults->arm(release_store_fault::commit_failure, true);
    (void)get("T053", "/api/v2/patients/" + u1_refs[0], tok_u1);
    env.faults->arm(release_store_fault::ack_lost_after_commit, true);
    (void)get("T054", "/api/v2/patients/" + u1_refs[0], tok_u1);

    // T055-T057: serializer & transport interruption after approval
    env.server->arm_protected_transport_fault(
        protected_transport_fault::serializer_failed_after_approval, true);
    (void)get("T055", "/api/v2/patients/" + u1_refs[0], tok_u1);

    env.server->arm_protected_transport_fault(
        protected_transport_fault::interrupt_after_first_bytes, true);
    (void)get("T056", "/api/v2/patients/" + u1_refs[0], tok_u1);

    env.server->arm_protected_transport_fault(
        protected_transport_fault::connection_lost_before_final_record, true);
    (void)get("T057", "/api/v2/patients/" + u1_refs[0], tok_u1);

    // T058-T064: capabilities, HEAD, OPTIONS/CORS, legacy & QIDO closure, emergency stop
    (void)get("T058", "/api/v2/capabilities", tok_u1);
    auto t059 = http_request(env.port, "HEAD",
                             "/api/v2/patients/" + u1_refs[0], tok_u1,
                             "X-PACS-Request-Ref: T059\r\n");
    record("T059", t059);
    auto t060 = http_request(
        env.port, "OPTIONS", "/api/v2/patients", {},
        "Origin: https://viewer.example.test\r\nX-PACS-Request-Ref: T060\r\n");
    record("T060", t060);
    (void)get("T061", "/api/v1/patients", tok_u1);
    (void)get("T062", "/dicomweb/studies", tok_u1);
    (void)get("T063", "/wado?requestType=WADO", tok_u1);

    env.server->stop_protected_reads();
    (void)get("T064", "/api/v2/patients", tok_u1);

    return out;
}

}  // namespace

TEST_CASE(
    "W11 V36: Baseline B and Candidate C achieve 64-vector HTTP, refusal, "
    "audit scope, and public patient_record parity",
    "[phi][w11][v36]") {
    // Baseline B remains default when not explicitly opting into Candidate C
    protected_patient_read_config default_cfg;
    CHECK(default_cfg.implementation_profile ==
          protected_read_implementation_profile::baseline_b);

    const auto results_b =
        replay_64_w03_vectors(protected_read_implementation_profile::baseline_b);
    const auto results_c =
        replay_64_w03_vectors(protected_read_implementation_profile::candidate_c);

    REQUIRE(results_b.size() == 64u);
    REQUIRE(results_c.size() == 64u);

    for (std::size_t i = 0; i < results_b.size(); ++i) {
        INFO("Vector " << results_b[i].id);
        CHECK(results_c[i].id == results_b[i].id);
        CHECK(results_c[i].status == results_b[i].status);
        CHECK(results_c[i].normalized_body == results_b[i].normalized_body);
        CHECK(results_c[i].contract_version == results_b[i].contract_version);
        CHECK(results_c[i].cache_control == results_b[i].cache_control);
        CHECK(results_c[i].has_release_ref == results_b[i].has_release_ref);
        CHECK(results_c[i].request_ref == results_b[i].request_ref);
        CHECK(results_c[i].audit_signature == results_b[i].audit_signature);
    }

    // Verify public patient_record consumer compatibility on index_database
    scoped_temp_dir dir("phi_w11_v36_compat");
    auto db_res = index_database::open((dir.path / "index.db").string());
    REQUIRE(db_res.is_ok());
    auto pk_res =
        db_res.value()->upsert_patient("COMPAT-001", "COMPAT^PUBLIC", "19900101", "O");
    REQUIRE(pk_res.is_ok());
    auto rec_opt = db_res.value()->find_patient("COMPAT-001");
    REQUIRE(rec_opt.has_value());
    patient_record copy_rec = *rec_opt;
    CHECK(copy_rec.patient_id == "COMPAT-001");
    CHECK(copy_rec.patient_name == "COMPAT^PUBLIC");
    CHECK(copy_rec.is_valid());
}
#endif
