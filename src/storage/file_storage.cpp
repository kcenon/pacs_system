// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file file_storage.cpp
 * @brief Implementation of filesystem-based DICOM storage
 */

#include <kcenon/pacs/storage/file_storage.h>

#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/encoding/transfer_syntax.h>
#include <kcenon/pacs/encoding/vr_type.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace kcenon::pacs::storage {

using kcenon::common::make_error;
using kcenon::common::ok;

namespace {

/// Error codes for file storage operations
constexpr int kMissingRequiredUid = -1;
constexpr int kDuplicateInstance = -2;
constexpr int kFileNotFound = -3;
constexpr int kFileReadError = -5;
constexpr int kIntegrityError = -7;

/// Check whether a filename is an interrupted store() temporary file:
/// "<name><extension>.tmp.<digits>"
[[nodiscard]] auto is_temporary_file(const std::filesystem::path& path,
                                       const std::string& extension) -> bool {
    const auto marker = extension + ".tmp.";
    const auto name = path.filename().string();
    const auto at = name.rfind(marker);
    if (at == std::string::npos) {
        return false;
    }
    const auto digits = name.substr(at + marker.size());
    return !digits.empty() &&
           std::all_of(digits.begin(), digits.end(), [](unsigned char c) {
               return c >= '0' && c <= '9';
           });
}

/// Generate a unique temporary filename
///
/// store() runs on concurrent association threads, so each thread owns its
/// engine (seeded once from std::random_device) instead of sharing one.
auto generate_temp_filename(const std::filesystem::path& base)
    -> std::filesystem::path {
    static thread_local std::mt19937 gen(std::random_device{}());
    static thread_local std::uniform_int_distribution<uint64_t> dist;

    auto temp_name = base.filename().string() + ".tmp." +
                     std::to_string(dist(gen));
    return base.parent_path() / temp_name;
}

/// Removes leftover temporary files written by interrupted store() calls.
void remove_leftover_temporaries(const std::filesystem::path& root,
                                 const std::string& extension) {
    std::vector<std::filesystem::path> leftovers;
    std::error_code ec;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
        std::error_code entry_error;
        if (!entry.is_regular_file(entry_error)) {
            continue;
        }
        if (is_temporary_file(entry.path(), extension)) {
            leftovers.push_back(entry.path());
        }
    }
    for (const auto& path : leftovers) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
}

/// Check if a UID consists only of dots or is empty (would escape root_path)
[[nodiscard]] auto has_valid_path_uid(std::string_view uid) -> bool {
    return !uid.empty() && uid.find_first_not_of('.') != std::string::npos;
}

}  // namespace

// ============================================================================
// Construction
// ============================================================================

file_storage::file_storage(const file_storage_config& config)
    : config_(config) {
    // Create root directory if configured
    if (config_.create_directories && !config_.root_path.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(config_.root_path, ec);
        // Ignore error - will be caught during store operations
    }

    // Remove temporary files left by an interrupted store(), without loading
    // every archived object path into memory at startup.
    std::error_code exists_ec;
    if (std::filesystem::exists(config_.root_path, exists_ec)) {
        remove_leftover_temporaries(config_.root_path, config_.file_extension);
    }
}

// ============================================================================
// storage_interface Implementation
// ============================================================================

auto file_storage::store(const core::dicom_dataset& dataset) -> VoidResult {
    auto syntax = native_store_syntax(dataset);
    if (syntax.is_err()) return syntax.error();
    return store(dataset, syntax.value());
}

auto file_storage::store(const core::dicom_dataset& dataset,
                         const encoding::transfer_syntax& syntax) -> VoidResult {
    auto validation = core::dicom_file::validate_pixel_data_representation(dataset, syntax);
    if (validation.is_err()) return validation;

    // Extract required UIDs
    auto study_uid = dataset.get_string(core::tags::study_instance_uid);
    auto series_uid = dataset.get_string(core::tags::series_instance_uid);
    auto sop_uid = dataset.get_string(core::tags::sop_instance_uid);

    if (study_uid.empty() || series_uid.empty() || sop_uid.empty()) {
        return make_error<std::monostate>(
            kMissingRequiredUid,
            "Missing required UID (Study, Series, or SOP Instance UID)",
            "file_storage");
    }
    // sanitize_uid() keeps dots, so a UID of nothing but dots would name a directory above the archive.
    for (const auto& uid : {study_uid, series_uid, sop_uid}) {
        if (uid.find_first_not_of('.') == std::string::npos) {
            return make_error<std::monostate>(
                kMissingRequiredUid,
                "A UID of only dots cannot name a file: " + uid,
                "file_storage");
        }
    }

    const auto file_path = expected_file_path(dataset);

    // Handle duplicate checking in O(1)/O(log N) without scanning the archive tree.
    std::optional<std::filesystem::path> existing_path;
    if (auto cached = cache_lookup(sop_uid)) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(*cached, ec)) {
            existing_path = *cached;
        } else {
            std::unique_lock lock(mutex_);
            cache_erase_locked(sop_uid);
        }
    }
    if (!existing_path) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(file_path, ec)) {
            existing_path = file_path;
        }
    }
    if (!existing_path) {
        std::function<std::optional<std::filesystem::path>(std::string_view)> resolver;
        {
            std::shared_lock lock(mutex_);
            resolver = config_.path_resolver;
        }
        if (resolver) {
            if (auto resolved = resolver(sop_uid)) {
                std::error_code ec;
                if (std::filesystem::is_regular_file(*resolved, ec)) {
                    existing_path = *resolved;
                }
            }
        }
    }

    std::filesystem::path replaced_path;
    if (existing_path) {
        switch (config_.duplicate) {
            case duplicate_policy::reject:
                return make_error<std::monostate>(
                    kDuplicateInstance,
                    "Instance already exists: " + sop_uid,
                    "file_storage");
            case duplicate_policy::ignore:
                return ok();
            case duplicate_policy::replace:
                // Continue to overwrite. The new copy may belong to another study, and so another path.
                replaced_path = *existing_path;
                break;
        }
    }

    // Create directories if needed
    if (config_.create_directories) {
        std::error_code ec;
        std::filesystem::create_directories(file_path.parent_path(), ec);
        if (ec) {
            return make_error<std::monostate>(
                error_codes::file_write_error,
                "Failed to create directory: " + ec.message(),
                "file_storage");
        }
    }

    // Serialize directly to temp file without copying the dataset
    auto temp_path = generate_temp_filename(file_path);
    auto save_result = core::dicom_file::save(temp_path, dataset, syntax);

    if (save_result.is_err()) {
        std::error_code ignored;
        std::filesystem::remove(temp_path, ignored);
        const int err_code = save_result.error().code;
        if (err_code == error_codes::encode_error ||
            err_code == error_codes::unsupported_transfer_syntax ||
            err_code == error_codes::invalid_sequence) {
            return save_result.error();
        }
        return make_error<std::monostate>(
            error_codes::file_write_error,
            "Failed to write DICOM file: " + save_result.error().message,
            "file_storage");
    }

    // Atomic rename
    std::error_code ec;
    std::filesystem::rename(temp_path, file_path, ec);
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(temp_path, ignored);
        return make_error<std::monostate>(
            error_codes::file_write_error,
            "Failed to rename temp file: " + ec.message(),
            "file_storage");
    }

    // Update bounded LRU path cache
    {
        std::unique_lock lock(mutex_);
        cache_insert_locked(sop_uid, file_path);
    }

    if (!replaced_path.empty() && replaced_path != file_path) {
        std::error_code ignored;
        std::filesystem::remove(replaced_path, ignored);
    }

    return ok();
}

auto file_storage::retrieve(std::string_view uid) -> Result<core::dicom_dataset> {
    auto file = retrieve_file(uid);
    if (file.is_err()) return file.error();
    return std::move(file.value().dataset());
}

auto file_storage::retrieve_file(std::string_view sop_instance_uid)
    -> Result<core::dicom_file> {
    auto resolved = resolve_path(sop_instance_uid);
    if (!resolved) {
        return make_error<core::dicom_file>(
            kFileNotFound,
            "Instance not found: " + std::string{sop_instance_uid},
            "file_storage");
    }

    // Read DICOM file
    auto open_result = core::dicom_file::open(*resolved);
    if (open_result.is_err()) {
        return make_error<core::dicom_file>(
            kFileReadError,
            "Failed to read DICOM file: " + open_result.error().message,
            "file_storage");
    }

    if (config_.max_index_entries > 0) {
        std::unique_lock lock(mutex_);
        cache_insert_locked(std::string{sop_instance_uid}, *resolved);
    }

    return std::move(open_result.value());
}

auto file_storage::remove(std::string_view sop_instance_uid) -> VoidResult {
    std::optional<std::filesystem::path> file_path;
    const std::string key{sop_instance_uid};

    {
        std::unique_lock lock(mutex_);
        if (auto it = index_.find(key); it != index_.end()) {
            file_path = it->second;
            cache_erase_locked(key);
        }
    }

    if (!file_path) {
        file_path = resolve_path(sop_instance_uid);
    } else {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(*file_path, ec)) {
            file_path = resolve_path(sop_instance_uid);
        }
    }

    if (!file_path) {
        // Not found is not an error for remove
        return ok();
    }

    // Delete the file
    std::error_code ec;
    std::filesystem::remove(*file_path, ec);
    // Ignore errors - file might have been deleted externally

    // Try to clean up empty parent directories
    auto parent = file_path->parent_path();
    while (!parent.empty() && parent != config_.root_path) {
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

    if (config_.max_index_entries > 0) {
        std::unique_lock lock(mutex_);
        cache_erase_locked(key);
    }

    return ok();
}

auto file_storage::exists(std::string_view sop_instance_uid) const -> bool {
    return resolve_path(sop_instance_uid).has_value();
}

auto file_storage::find(const core::dicom_dataset& query)
    -> Result<std::vector<core::dicom_dataset>> {
    std::vector<core::dicom_dataset> results;
    const auto paths_to_check = collect_all_dicom_files();

    for (const auto& path : paths_to_check) {
        auto open_result = core::dicom_file::open(path);
        if (open_result.is_err()) {
            continue;  // Skip files that can't be read
        }

        const auto& dataset = open_result.value().dataset();
        if (matches_query(dataset, query)) {
            results.push_back(dataset);
        }
    }

    return results;
}

auto file_storage::get_statistics() const -> storage_statistics {
    storage_statistics stats;

    std::set<std::string> studies;
    std::set<std::string> series;
    std::set<std::string> patients;

    const auto paths = collect_all_dicom_files();
    stats.total_instances = paths.size();

    for (const auto& path : paths) {
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        if (!ec) {
            stats.total_bytes += size;
        }

        // Read file to get study/series/patient info
        auto open_result = core::dicom_file::open(path);
        if (open_result.is_ok()) {
            const auto& ds = open_result.value().dataset();
            auto study_uid = ds.get_string(core::tags::study_instance_uid);
            auto series_uid = ds.get_string(core::tags::series_instance_uid);
            auto patient_id = ds.get_string(core::tags::patient_id);

            if (!study_uid.empty()) {
                studies.insert(study_uid);
            }
            if (!series_uid.empty()) {
                series.insert(series_uid);
            }
            if (!patient_id.empty()) {
                patients.insert(patient_id);
            }
        }
    }

    stats.studies_count = studies.size();
    stats.series_count = series.size();
    stats.patients_count = patients.size();

    return stats;
}

auto file_storage::verify_integrity() -> VoidResult {
    std::vector<std::pair<std::string, std::filesystem::path>> cached_entries;
    {
        std::shared_lock lock(mutex_);
        cached_entries.reserve(index_.size());
        for (const auto& [uid, path] : index_) {
            cached_entries.emplace_back(uid, path);
        }
    }

    std::vector<std::string> invalid_entries;
    std::unordered_set<std::string> verified_paths;
    verified_paths.reserve(cached_entries.size());

    for (const auto& [uid, path] : cached_entries) {
        verified_paths.insert(path.string());
        std::error_code ec;
        if (!std::filesystem::exists(path, ec) || ec) {
            invalid_entries.push_back(uid + " (file missing)");
            continue;
        }

        auto open_result = core::dicom_file::open(path);
        if (open_result.is_err()) {
            invalid_entries.push_back(uid + " (invalid DICOM)");
            continue;
        }

        auto file_uid =
            open_result.value().dataset().get_string(core::tags::sop_instance_uid);
        if (file_uid != uid) {
            invalid_entries.push_back(uid + " (UID mismatch)");
        }
    }

    for (const auto& path : collect_all_dicom_files()) {
        if (verified_paths.contains(path.string())) {
            continue;
        }

        auto open_result = core::dicom_file::open(path);
        if (open_result.is_err()) {
            invalid_entries.push_back(path.filename().string() + " (invalid DICOM)");
            continue;
        }

        auto file_uid =
            open_result.value().dataset().get_string(core::tags::sop_instance_uid);
        if (file_uid.empty()) {
            invalid_entries.push_back(path.filename().string() + " (missing SOP UID)");
        }
    }

    if (!invalid_entries.empty()) {
        std::string message = "Integrity check failed for " +
                              std::to_string(invalid_entries.size()) +
                              " entries";
        return make_error<std::monostate>(kIntegrityError, message,
                                          "file_storage");
    }

    return ok();
}

// ============================================================================
// File-specific Operations
// ============================================================================

auto file_storage::get_file_path(std::string_view sop_instance_uid) const
    -> std::filesystem::path {
    return resolve_path(sop_instance_uid).value_or(std::filesystem::path{});
}

auto file_storage::import_directory(const std::filesystem::path& source)
    -> VoidResult {
    std::error_code exists_ec;
    if (!std::filesystem::exists(source, exists_ec)) {
        return make_error<std::monostate>(
            kFileNotFound,
            "Source directory does not exist: " + source.string(),
            "file_storage");
    }

    std::error_code ec;
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(source, ec)) {
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec)) {
            continue;
        }

        // Try to open as DICOM file
        auto open_result = core::dicom_file::open(entry.path());
        if (open_result.is_err()) {
            continue;  // Not a DICOM file, skip
        }

        // Store the dataset
        auto store_result = store(open_result.value().dataset());
        if (store_result.is_err()) {
            // Log error but continue with other files
            // In production, this should be logged
        }
    }

    return ok();
}

auto file_storage::root_path() const -> const std::filesystem::path& {
    return config_.root_path;
}

auto file_storage::rebuild_index() -> VoidResult {
    std::unique_lock lock(mutex_);
    cache_clear_locked();

    if (config_.max_index_entries == 0) {
        return ok();
    }

    std::error_code exists_ec;
    if (!std::filesystem::exists(config_.root_path, exists_ec)) {
        return ok();
    }

    for (const auto& path : collect_all_dicom_files()) {
        if (index_.size() >= config_.max_index_entries) {
            break;
        }

        auto open_result = core::dicom_file::open(path);
        if (open_result.is_err()) {
            continue;
        }

        auto sop_uid =
            open_result.value().dataset().get_string(core::tags::sop_instance_uid);
        if (!sop_uid.empty()) {
            cache_insert_locked(sop_uid, path);
        }
    }

    return ok();
}

void file_storage::set_path_resolver(
    std::function<std::optional<std::filesystem::path>(std::string_view)> resolver) {
    std::unique_lock lock(mutex_);
    config_.path_resolver = std::move(resolver);
}

auto file_storage::expected_file_path(const core::dicom_dataset& dataset) const
    -> std::filesystem::path {
    auto study_uid = dataset.get_string(core::tags::study_instance_uid);
    auto series_uid = dataset.get_string(core::tags::series_instance_uid);
    auto sop_uid = dataset.get_string(core::tags::sop_instance_uid);

    if (!has_valid_path_uid(study_uid) || !has_valid_path_uid(series_uid) ||
        !has_valid_path_uid(sop_uid)) {
        return {};
    }

    switch (config_.naming) {
        case naming_scheme::uid_hierarchical:
            return build_path(study_uid, series_uid, sop_uid);
        case naming_scheme::date_hierarchical: {
            auto study_date = dataset.get_string(core::tags::study_date);
            if (study_date.empty()) {
                auto now = std::chrono::system_clock::now();
                auto time = std::chrono::system_clock::to_time_t(now);
                std::tm tm_buf{};
#ifdef _WIN32
                localtime_s(&tm_buf, &time);
#else
                localtime_r(&time, &tm_buf);
#endif
                char date_str[9];
                std::strftime(date_str, sizeof(date_str), "%Y%m%d", &tm_buf);
                study_date = date_str;
            }
            return build_date_path(study_date, study_uid, sop_uid);
        }
        case naming_scheme::flat:
            return config_.root_path /
                   (sanitize_uid(sop_uid) + config_.file_extension);
    }

    return {};
}

auto file_storage::index_cache_size() const -> std::size_t {
    std::shared_lock lock(mutex_);
    return index_.size();
}

// ============================================================================
// Internal Helper Methods
// ============================================================================

auto file_storage::build_path(std::string_view study_uid,
                              std::string_view series_uid,
                              std::string_view sop_uid) const
    -> std::filesystem::path {
    return config_.root_path / sanitize_uid(study_uid) /
           sanitize_uid(series_uid) /
           (sanitize_uid(sop_uid) + config_.file_extension);
}

auto file_storage::build_date_path(std::string_view study_date,
                                   std::string_view study_uid,
                                   std::string_view sop_uid) const
    -> std::filesystem::path {
    // Parse date YYYYMMDD
    std::string year = "unknown";
    std::string month = "01";
    std::string day = "01";

    if (study_date.length() >= 8) {
        year = std::string{study_date.substr(0, 4)};
        month = std::string{study_date.substr(4, 2)};
        day = std::string{study_date.substr(6, 2)};
    }

    return config_.root_path / year / month / day / sanitize_uid(study_uid) /
           (sanitize_uid(sop_uid) + config_.file_extension);
}

auto file_storage::cache_lookup(std::string_view sop_uid) const
    -> std::optional<std::filesystem::path> {
    if (config_.max_index_entries == 0) {
        return std::nullopt;
    }

    const std::string key{sop_uid};
    std::shared_lock lock(mutex_);
    auto it = index_.find(key);
    if (it == index_.end()) {
        return std::nullopt;
    }

    auto result = it->second;
    {
        std::lock_guard lru_lock(lru_mutex_);
        if (auto pos_it = lru_pos_.find(key); pos_it != lru_pos_.end()) {
            lru_order_.splice(lru_order_.begin(), lru_order_, pos_it->second);
        }
    }
    return result;
}

void file_storage::cache_insert_locked(const std::string& sop_uid,
                                       const std::filesystem::path& path) {
    if (config_.max_index_entries == 0) {
        return;
    }

    std::lock_guard lru_lock(lru_mutex_);
    if (auto it = index_.find(sop_uid); it != index_.end()) {
        it->second = path;
        if (auto pos_it = lru_pos_.find(sop_uid); pos_it != lru_pos_.end()) {
            lru_order_.splice(lru_order_.begin(), lru_order_, pos_it->second);
        } else {
            lru_order_.push_front(sop_uid);
            lru_pos_[sop_uid] = lru_order_.begin();
        }
    } else {
        index_.emplace(sop_uid, path);
        lru_order_.push_front(sop_uid);
        lru_pos_[sop_uid] = lru_order_.begin();
    }

    while (index_.size() > config_.max_index_entries && !lru_order_.empty()) {
        const std::string evicted = std::move(lru_order_.back());
        lru_order_.pop_back();
        lru_pos_.erase(evicted);
        index_.erase(evicted);
    }
}

void file_storage::cache_erase_locked(const std::string& sop_uid) {
    std::lock_guard lru_lock(lru_mutex_);
    if (auto pos_it = lru_pos_.find(sop_uid); pos_it != lru_pos_.end()) {
        lru_order_.erase(pos_it->second);
        lru_pos_.erase(pos_it);
    }
    index_.erase(sop_uid);
}

void file_storage::cache_clear_locked() {
    std::lock_guard lru_lock(lru_mutex_);
    lru_order_.clear();
    lru_pos_.clear();
    index_.clear();
}

auto file_storage::resolve_path(std::string_view sop_uid) const
    -> std::optional<std::filesystem::path> {
    if (!has_valid_path_uid(sop_uid)) {
        return std::nullopt;
    }

    if (auto cached = cache_lookup(sop_uid)) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(*cached, ec)) {
            return cached;
        }
    }

    if (config_.naming == naming_scheme::flat) {
        const auto flat_path = config_.root_path /
                               (sanitize_uid(sop_uid) + config_.file_extension);
        std::error_code ec;
        if (std::filesystem::is_regular_file(flat_path, ec)) {
            return flat_path;
        }
        return std::nullopt;
    }

    std::function<std::optional<std::filesystem::path>(std::string_view)> resolver;
    {
        std::shared_lock lock(mutex_);
        resolver = config_.path_resolver;
    }
    if (resolver) {
        if (auto resolved = resolver(sop_uid)) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(*resolved, ec)) {
                return resolved;
            }
        }
    }

    return find_on_disk(sop_uid);
}

auto file_storage::find_on_disk(std::string_view sop_uid) const
    -> std::optional<std::filesystem::path> {
    std::error_code exists_ec;
    if (!std::filesystem::exists(config_.root_path, exists_ec)) {
        return std::nullopt;
    }

    const auto expected_filename = sanitize_uid(sop_uid) + config_.file_extension;
    std::error_code ec;
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(config_.root_path, ec)) {
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec)) {
            continue;
        }
        if (entry.path().filename() == expected_filename) {
            return entry.path();
        }
    }

    return std::nullopt;
}

auto file_storage::collect_all_dicom_files() const
    -> std::vector<std::filesystem::path> {
    std::vector<std::filesystem::path> paths;
    std::error_code exists_ec;
    if (!std::filesystem::exists(config_.root_path, exists_ec)) {
        return paths;
    }

    std::error_code ec;
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(config_.root_path, ec)) {
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec)) {
            continue;
        }
        if (is_temporary_file(entry.path(), config_.file_extension)) {
            continue;
        }
        if (!config_.file_extension.empty() &&
            entry.path().extension() != config_.file_extension) {
            continue;
        }
        paths.push_back(entry.path());
    }

    return paths;
}

void file_storage::update_index(const std::string& sop_uid,
                                const std::filesystem::path& path) {
    std::unique_lock lock(mutex_);
    cache_insert_locked(sop_uid, path);
}

void file_storage::remove_from_index(const std::string& sop_uid) {
    std::unique_lock lock(mutex_);
    cache_erase_locked(sop_uid);
}

auto file_storage::matches_query(const core::dicom_dataset& dataset,
                                 const core::dicom_dataset& query) -> bool {
    // If query is empty, match all
    if (query.empty()) {
        return true;
    }

    // Check each query element
    for (const auto& [tag, element] : query) {
        auto query_value = element.as_string().unwrap_or("");
        if (query_value.empty()) {
            continue;  // Empty value acts as wildcard
        }

        auto dataset_value = dataset.get_string(tag);

        // Support basic wildcard matching (* and ?)
        if (query_value.find('*') != std::string::npos ||
            query_value.find('?') != std::string::npos) {
            // Convert to regex-like matching
            std::string pattern = query_value;
            // Escape regex special characters except * and ?
            std::string escaped;
            for (char c : pattern) {
                if (c == '*') {
                    escaped += ".*";
                } else if (c == '?') {
                    escaped += ".";
                } else if (c == '.' || c == '[' || c == ']' || c == '(' ||
                           c == ')' || c == '+' || c == '^' || c == '$' ||
                           c == '|' || c == '\\') {
                    escaped += '\\';
                    escaped += c;
                } else {
                    escaped += c;
                }
            }

            // Simple pattern matching (without full regex for performance)
            // For now, just check if pattern starts with or ends with value
            if (query_value.front() == '*' && query_value.back() == '*') {
                // Contains
                auto inner =
                    query_value.substr(1, query_value.length() - 2);
                if (dataset_value.find(inner) == std::string::npos) {
                    return false;
                }
            } else if (query_value.front() == '*') {
                // Ends with
                auto suffix = query_value.substr(1);
                if (dataset_value.length() < suffix.length() ||
                    dataset_value.substr(dataset_value.length() -
                                         suffix.length()) != suffix) {
                    return false;
                }
            } else if (query_value.back() == '*') {
                // Starts with
                auto prefix = query_value.substr(0, query_value.length() - 1);
                if (dataset_value.substr(0, prefix.length()) != prefix) {
                    return false;
                }
            }
        } else {
            // Exact match
            if (dataset_value != query_value) {
                return false;
            }
        }
    }

    return true;
}

auto file_storage::sanitize_uid(std::string_view uid) -> std::string {
    std::string result;
    result.reserve(uid.length());

    for (char c : uid) {
        // UIDs contain digits and dots, which are safe for filesystems
        // Replace any other characters with underscore
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '.') {
            result += c;
        } else {
            result += '_';
        }
    }

    return result;
}

}  // namespace kcenon::pacs::storage
