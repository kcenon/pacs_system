// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file instance_archive.cpp
 * @brief Keep one received object: its file and its index rows, or neither
 */

#include "kcenon/pacs/storage/instance_archive.h"

#include "kcenon/pacs/core/dicom_tag_constants.h"
#include "kcenon/pacs/core/result.h"
#include "kcenon/pacs/core/utf8_text.h"
#include "kcenon/pacs/storage/file_storage.h"
#include "kcenon/pacs/storage/index_database.h"
#include "kcenon/pacs/storage/instance_record.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace kcenon::pacs::storage {

namespace {

namespace tags = core::tags;

constexpr core::dicom_tag body_part_examined_tag{0x0018, 0x0015};
constexpr core::dicom_tag number_of_frames_tag{0x0028, 0x0008};

/// Finding a row and creating it are separate statements, so two writers would both create it.
[[nodiscard]] std::mutex& index_writer() {
    static std::mutex lock;
    return lock;
}

/// Offers of one SOP Instance run one at a time; unrelated ones rarely share a lock.
[[nodiscard]] std::mutex& lock_for(const std::string& sop_uid) {
    static std::array<std::mutex, 64> locks;
    return locks[std::hash<std::string>{}(sop_uid) % locks.size()];
}

/// The value of an IS or US attribute, whichever way the object encodes it.
[[nodiscard]] std::optional<int> number_of(const core::dicom_dataset& dataset, core::dicom_tag tag) {
    const auto text = dataset.get_string(tag);
    const auto first = text.find_first_not_of(' ');
    if (first == std::string::npos) {
        return std::nullopt;
    }
    int value = 0;
    const auto* end = text.data()+text.size();
    const auto start = text[first] == '+' ? first+1 : first;
    const auto parsed = std::from_chars(text.data()+start, end, value);
    return parsed.ec == std::errc{} ? std::optional<int>{value} : std::nullopt;
}

/// The index takes only the enumerated values of Patient's Sex; others are not worth losing an object over.
[[nodiscard]] std::string indexed_sex(std::string value) {
    return value == "M" || value == "F" || value == "O" ? value : std::string{};
}

/// A failure message when the index would refuse a row, or no way to find the object afterwards.
[[nodiscard]] std::optional<std::string> what_is_missing(const core::dicom_dataset& text) {
    if (text.get_string(tags::patient_id).empty()) {
        return "Patient ID is empty: no query could reach this object";
    }
    for (const auto& [tag, name] : {std::pair{tags::sop_class_uid, "SOP Class UID"},
                                    std::pair{tags::sop_instance_uid, "SOP Instance UID"},
                                    std::pair{tags::study_instance_uid, "Study Instance UID"},
                                    std::pair{tags::series_instance_uid, "Series Instance UID"}}) {
        const auto uid = text.get_string(tag);
        if (uid.empty()) {
            return std::string(name) + " is missing";
        }
        if (!is_valid_uid(uid)) {
            return std::string(name) + " is not a UID: " + uid;
        }
    }
    return std::nullopt;
}

struct index_error {
    int code{0};
    std::string message;
};

[[nodiscard]] auto is_resource_error(int code, std::string_view message) -> bool {
    // Non-resource validation/encoding/schema errors must stay distinct from
    // transient resource exhaustion so DIMSE callers do not retry invalid data.
    if (code == error_codes::encode_error ||
        code == error_codes::unsupported_transfer_syntax ||
        code == error_codes::invalid_sequence) {
        return false;
    }

    if (code == error_codes::file_write_error || code == -4 || code == -6 ||
        code == error_codes::database_open_error ||
        code == error_codes::database_connection_error ||
        code == error_codes::database_transaction_error) {
        return true;
    }

    // Positive SQLite base/extended codes for resource exhaustion or contention:
    // SQLITE_BUSY(5), SQLITE_LOCKED(6), SQLITE_NOMEM(7), SQLITE_READONLY(8),
    // SQLITE_IOERR(10), SQLITE_FULL(13), SQLITE_CANTOPEN(14).
    if (code > 0) {
        const int base = code & 0xFF;
        if (base == 5 || base == 6 || base == 7 || base == 8 ||
            base == 10 || base == 13 || base == 14) {
            return true;
        }
    }

    std::string lower;
    lower.reserve(message.size());
    for (unsigned char ch : message) {
        lower.push_back(static_cast<char>(std::tolower(ch)));
    }

    static constexpr std::array<std::string_view, 14> kResourcePatterns = {
        "database is locked",
        "table is locked",
        "database or disk is full",
        "disk full",
        "no space left",
        "disk i/o error",
        "out of memory",
        "unable to open",
        "readonly",
        "read-only",
        "failed to write",
        "failed to rename",
        "failed to create directory",
        "failed to open file for writing",
    };

    return std::any_of(kResourcePatterns.begin(), kResourcePatterns.end(),
                       [&](std::string_view pattern) {
                           return lower.find(pattern) != std::string::npos;
                       });
}

void remove_file_and_empty_parents(const std::filesystem::path& file_path,
                                   const std::filesystem::path& root_path) {
    if (file_path.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(file_path, ec);
    auto parent = file_path.parent_path();
    while (!parent.empty() && parent != root_path) {
        std::error_code dir_ec;
        if (std::filesystem::is_empty(parent, dir_ec) && !dir_ec) {
            if (!std::filesystem::remove(parent, dir_ec) || dir_ec) {
                break;
            }
            parent = parent.parent_path();
        } else {
            break;
        }
    }
}

void remove_unindexed_file(file_storage& files,
                           std::string_view sop_uid,
                           const std::filesystem::path& file_path) {
    if (files.max_index_entries() > 0) {
        (void)files.remove(sop_uid);
    }
    remove_file_and_empty_parents(file_path, files.root_path());
}

struct scoped_index_transaction {
    index_database& database;
    bool owns_transaction{false};

    explicit scoped_index_transaction(index_database& db) noexcept
        : database(db) {}

    ~scoped_index_transaction() {
        if (owns_transaction) {
            (void)database.rollback();
        }
    }

    [[nodiscard]] auto begin() -> std::optional<index_error> {
        if (database.in_transaction()) {
            return std::nullopt;
        }
        if (auto res = database.begin_transaction(); res.is_err()) {
            return index_error{res.error().code,
                               "begin transaction: " + res.error().message};
        }
        owns_transaction = true;
        return std::nullopt;
    }

    [[nodiscard]] auto commit() -> std::optional<index_error> {
        if (!owns_transaction) {
            return std::nullopt;
        }
        owns_transaction = false;
        if (auto res = database.commit(); res.is_err()) {
            return index_error{res.error().code,
                               "commit transaction: " + res.error().message};
        }
        return std::nullopt;
    }
};

[[nodiscard]] std::optional<index_error> index_rows(index_database& database, const core::dicom_dataset& text,
                                                    const std::filesystem::path& file_path, std::string_view syntax_uid) {
    scoped_index_transaction tx(database);
    if (auto err = tx.begin()) {
        return err;
    }
    auto patient = database.upsert_patient(text.get_string(tags::patient_id), text.get_string(tags::patient_name),
                                           text.get_string(tags::patient_birth_date), indexed_sex(text.get_string(tags::patient_sex)));
    if (patient.is_err()) {
        return index_error{patient.error().code, "patient row: " + patient.error().message};
    }
    auto study = database.upsert_study(patient.value(), text.get_string(tags::study_instance_uid), text.get_string(tags::study_id),
                                       text.get_string(tags::study_date), text.get_string(tags::study_time),
                                       text.get_string(tags::accession_number), text.get_string(tags::referring_physician_name),
                                       text.get_string(tags::study_description));
    if (study.is_err()) {
        return index_error{study.error().code, "study row: " + study.error().message};
    }
    auto series = database.upsert_series(study.value(), text.get_string(tags::series_instance_uid), text.get_string(tags::modality),
                                         number_of(text, tags::series_number), text.get_string(tags::series_description),
                                         text.get_string(body_part_examined_tag), text.get_string(tags::station_name));
    if (series.is_err()) {
        return index_error{series.error().code, "series row: " + series.error().message};
    }
    instance_record record;
    record.series_pk = series.value();
    record.sop_uid = text.get_string(tags::sop_instance_uid);
    record.sop_class_uid = text.get_string(tags::sop_class_uid);
    record.instance_number = number_of(text, tags::instance_number);
    record.transfer_syntax = std::string(syntax_uid);
    record.content_date = text.get_string(tags::content_date);
    record.content_time = text.get_string(tags::content_time);
    if (text.contains(tags::rows)) {
        record.rows = number_of(text, tags::rows);
        record.columns = number_of(text, tags::columns);
        record.bits_allocated = number_of(text, tags::bits_allocated);
        // Number of Frames is Type 1 only in multi-frame IODs, and every other image has one.
        record.number_of_frames = number_of(text, number_of_frames_tag).value_or(1);
    }
    record.file_path = file_path.string();
    std::error_code ignored;
    const auto size = std::filesystem::file_size(file_path, ignored);
    record.file_size = ignored ? 0 : static_cast<int64_t>(size);
    auto instance = database.upsert_instance(record);
    if (instance.is_err()) {
        return index_error{instance.error().code, "instance row: " + instance.error().message};
    }
    return tx.commit();
}

}  // namespace

auto is_valid_uid(std::string_view uid) noexcept -> bool {
    if (uid.empty() || uid.size() > 64 || uid.front() == '.' || uid.back() == '.') {
        return false;
    }
    char previous = '\0';
    for (const char c : uid) {
        if ((c < '0' || c > '9') && c != '.') {
            return false;
        }
        if (c == '.' && previous == '.') {
            return false;
        }
        previous = c;
    }
    return true;
}

auto archive_instance(file_storage& files, index_database& database, const core::dicom_dataset& dataset,
                      const encoding::transfer_syntax& syntax) -> archive_result {
    // The index holds UTF-8, whatever character set each object uses.
    const auto text = core::utf8_text_copy(dataset);
    if (const auto missing = what_is_missing(text)) {
        return {archive_status::rejected, *missing, {}};
    }
    const auto sop_uid = text.get_string(tags::sop_instance_uid);

    const std::scoped_lock lock(lock_for(sop_uid));
    // Held means filed and indexed. Use the SQLite index and the expected target path directly
    // so duplicate detection remains O(1)/O(log N) regardless of LRU cache capacity.
    const auto existing_record = database.find_instance(sop_uid);
    const auto expected_path = files.expected_file_path(dataset);

    std::error_code ec;
    const bool indexed_file_exists = existing_record.has_value() &&
                                     !existing_record->file_path.empty() &&
                                     std::filesystem::is_regular_file(existing_record->file_path, ec);
    const bool expected_file_exists = !expected_path.empty() &&
                                      std::filesystem::is_regular_file(expected_path, ec);

    const bool held = existing_record.has_value() && indexed_file_exists;
    if (!held && expected_file_exists) {
        // An unindexed file at the target path was left behind by a crash between rename and index.
        remove_file_and_empty_parents(expected_path, files.root_path());
    }
    if (held && files.duplicate_handling() == duplicate_policy::reject) {
        return {archive_status::duplicate_refused, "SOP Instance " + sop_uid + " is already held",
                std::filesystem::path(existing_record->file_path)};
    }
    if (held && files.duplicate_handling() == duplicate_policy::ignore) {
        return {archive_status::duplicate_ignored, "SOP Instance " + sop_uid + " is already held",
                std::filesystem::path(existing_record->file_path)};
    }

    if (auto written = files.store(dataset, syntax); written.is_err()) {
        const auto status = is_resource_error(written.error().code, written.error().message)
                                ? archive_status::out_of_resources
                                : archive_status::failed;
        return {status, written.error().message, {}};
    }

    std::filesystem::path file_path;
    if (files.max_index_entries() > 0) {
        file_path = files.get_file_path(sop_uid);
    } else if (!expected_path.empty() && std::filesystem::is_regular_file(expected_path, ec)) {
        file_path = expected_path;
    } else {
        file_path = files.get_file_path(sop_uid);
    }

    const auto problem = [&] {
        const std::scoped_lock writing(index_writer());
        return index_rows(database, text, file_path, syntax.uid());
    }();
    if (problem) {
        if (!held) {
            // Nobody could find it, and a later copy would be refused as a duplicate of it.
            remove_unindexed_file(files, sop_uid, file_path);
        }
        const auto status = is_resource_error(problem->code, problem->message)
                                ? archive_status::out_of_resources
                                : archive_status::failed;
        return {status, "Cannot index SOP Instance " + sop_uid + ": " + problem->message, {}};
    }

    if (held && files.duplicate_handling() == duplicate_policy::replace &&
        !existing_record->file_path.empty() &&
        existing_record->file_path != file_path.string()) {
        remove_file_and_empty_parents(existing_record->file_path, files.root_path());
    }

    return {archive_status::stored, {}, file_path};
}

}  // namespace kcenon::pacs::storage
