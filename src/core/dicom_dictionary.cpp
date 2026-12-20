// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file dicom_dictionary.cpp
 * @brief Implementation of dicom_dictionary class
 */

#include "kcenon/pacs/core/dicom_dictionary.h"
#include "kcenon/pacs/encoding/vr_type.h"

#include <algorithm>

namespace kcenon::pacs::core {

// Forward declaration - defined in standard_tags_data.cpp
extern auto get_standard_tags() -> std::span<const tag_info>;

auto dicom_dictionary::instance() -> dicom_dictionary& {
    static dicom_dictionary instance;
    return instance;
}

dicom_dictionary::dicom_dictionary() {
    initialize_standard_tags();
}

void dicom_dictionary::initialize_standard_tags() {
    const auto tags = get_standard_tags();

    standard_tag_map_.reserve(tags.size());
    standard_keyword_map_.reserve(tags.size());

    for (const auto& info : tags) {
        standard_tag_map_.emplace(info.tag, info);
        if (!info.keyword.empty()) {
            standard_keyword_map_.emplace(info.keyword, info.tag);
        }
    }

    standard_count_ = tags.size();
}

auto dicom_dictionary::find(dicom_tag tag) const -> std::optional<tag_info> {
    if (const auto it = standard_tag_map_.find(tag); it != standard_tag_map_.end()) {
        return it->second;
    }
    if (!tag.is_private() || !has_private_tags_.load(std::memory_order_acquire)) {
        return std::nullopt;
    }

    std::shared_lock lock(mutex_);
    if (const auto it = private_tag_map_.find(tag); it != private_tag_map_.end()) {
        return it->second;
    }
    return std::nullopt;
}

auto dicom_dictionary::find_by_keyword(std::string_view keyword) const
    -> std::optional<tag_info> {
    if (const auto it = standard_keyword_map_.find(keyword);
        it != standard_keyword_map_.end()) {
        if (const auto tag_it = standard_tag_map_.find(it->second);
            tag_it != standard_tag_map_.end()) {
            return tag_it->second;
        }
    }
    if (!has_private_tags_.load(std::memory_order_acquire)) {
        return std::nullopt;
    }

    std::shared_lock lock(mutex_);
    if (const auto it = private_keyword_map_.find(keyword);
        it != private_keyword_map_.end()) {
        if (const auto tag_it = private_tag_map_.find(it->second);
            tag_it != private_tag_map_.end()) {
            return tag_it->second;
        }
    }
    return std::nullopt;
}

auto dicom_dictionary::contains(dicom_tag tag) const -> bool {
    if (standard_tag_map_.contains(tag)) {
        return true;
    }
    if (!tag.is_private() || !has_private_tags_.load(std::memory_order_acquire)) {
        return false;
    }
    std::shared_lock lock(mutex_);
    return private_tag_map_.contains(tag);
}

auto dicom_dictionary::contains_keyword(std::string_view keyword) const -> bool {
    if (standard_keyword_map_.contains(keyword)) {
        return true;
    }
    if (!has_private_tags_.load(std::memory_order_acquire)) {
        return false;
    }
    std::shared_lock lock(mutex_);
    return private_keyword_map_.contains(keyword);
}

auto dicom_dictionary::validate_vm(dicom_tag tag, uint32_t count) const -> bool {
    const auto info = find(tag);
    if (!info) {
        return false;
    }
    return info->vm.is_valid(count);
}

auto dicom_dictionary::get_vr(dicom_tag tag) const -> uint16_t {
    const auto info = find(tag);
    if (!info) {
        return 0;
    }
    return info->vr;
}

auto dicom_dictionary::register_private_tag(const tag_info& info) -> bool {
    // Only allow private tags
    if (!info.tag.is_private()) {
        return false;
    }
    if (standard_tag_map_.contains(info.tag)) {
        return false;
    }

    std::unique_lock lock(mutex_);

    // Check if already exists
    if (private_tag_map_.contains(info.tag)) {
        return false;
    }

    private_tag_map_.emplace(info.tag, info);
    if (!info.keyword.empty()) {
        private_keyword_map_.emplace(info.keyword, info.tag);
    }
    has_private_tags_.store(true, std::memory_order_release);

    return true;
}

auto dicom_dictionary::size() const -> size_t {
    return standard_count_ + private_tag_count();
}

auto dicom_dictionary::standard_tag_count() const -> size_t {
    return standard_count_;
}

auto dicom_dictionary::private_tag_count() const -> size_t {
    if (!has_private_tags_.load(std::memory_order_acquire)) {
        return 0;
    }
    std::shared_lock lock(mutex_);
    return private_tag_map_.size();
}

auto dicom_dictionary::get_tags_in_group(uint16_t group) const
    -> std::vector<tag_info> {
    std::vector<tag_info> result;
    for (const auto& [tag, info] : standard_tag_map_) {
        if (tag.group() == group) {
            result.push_back(info);
        }
    }

    if ((group & 1u) != 0 && has_private_tags_.load(std::memory_order_acquire)) {
        std::shared_lock lock(mutex_);
        for (const auto& [tag, info] : private_tag_map_) {
            if (tag.group() == group) {
                result.push_back(info);
            }
        }
    }

    std::sort(result.begin(), result.end(),
              [](const auto& a, const auto& b) {
                  return a.tag < b.tag;
              });

    return result;
}

}  // namespace kcenon::pacs::core
