// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file implicit_vr_codec.cpp
 * @brief Implementation of Implicit VR Little Endian encoder/decoder
 */

#include "kcenon/pacs/encoding/implicit_vr_codec.h"

#include <kcenon/pacs/core/dicom_dictionary.h>
#include <kcenon/pacs/encoding/vr_info.h>

#include <cstring>

namespace kcenon::pacs::encoding {

namespace {

// ============================================================================
// Byte Order Utilities (Little Endian)
// ============================================================================

constexpr uint16_t read_le16(const uint8_t* data) {
    return static_cast<uint16_t>(data[0]) |
           (static_cast<uint16_t>(data[1]) << 8);
}

constexpr uint32_t read_le32(const uint8_t* data) {
    return static_cast<uint32_t>(data[0]) |
           (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) |
           (static_cast<uint32_t>(data[3]) << 24);
}

void write_le16(std::vector<uint8_t>& buffer, uint16_t value) {
    buffer.push_back(static_cast<uint8_t>(value & 0xFF));
    buffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

void write_le32(std::vector<uint8_t>& buffer, uint32_t value) {
    buffer.push_back(static_cast<uint8_t>(value & 0xFF));
    buffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    buffer.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
    buffer.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
}

// ============================================================================
// DICOM Special Tags
// ============================================================================

constexpr uint16_t ITEM_GROUP = 0xFFFE;
constexpr uint16_t ITEM_TAG_ELEMENT = 0xE000;       // Item
constexpr uint16_t ITEM_DELIM_ELEMENT = 0xE00D;     // Item Delimitation Item
constexpr uint16_t SEQ_DELIM_ELEMENT = 0xE0DD;      // Sequence Delimitation Item

constexpr uint32_t UNDEFINED_LENGTH = 0xFFFFFFFF;

constexpr bool is_sequence_delimiter(core::dicom_tag tag) {
    return tag.group() == ITEM_GROUP && tag.element() == SEQ_DELIM_ELEMENT;
}

constexpr bool is_item_delimiter(core::dicom_tag tag) {
    return tag.group() == ITEM_GROUP && tag.element() == ITEM_DELIM_ELEMENT;
}

constexpr bool is_item_tag(core::dicom_tag tag) {
    return tag.group() == ITEM_GROUP && tag.element() == ITEM_TAG_ELEMENT;
}

}  // namespace

// ============================================================================
// Error Helpers
// ============================================================================

namespace {

template <typename T>
kcenon::pacs::Result<T> make_codec_error(int code, const std::string& message) {
    return kcenon::pacs::pacs_error<T>(code, message);
}

}  // namespace

// ============================================================================
// Dataset Encoding
// ============================================================================

std::vector<uint8_t> implicit_vr_codec::encode(
    const core::dicom_dataset& dataset) {
    size_t estimated = 0;
    for (const auto& [tag, element] : dataset) {
        (void)tag;
        estimated += element.is_sequence() ? 128 : (element.raw_data().size() + 10);
    }

    std::vector<uint8_t> buffer;
    buffer.reserve(estimated > 4096 ? estimated : 4096);
    encode_into(buffer, dataset);
    return buffer;
}

void implicit_vr_codec::encode_into(std::vector<uint8_t>& buffer,
                                    const core::dicom_dataset& dataset) {
    for (const auto& [tag, element] : dataset) {
        (void)tag;
        encode_element_into(buffer, element);
    }
}

std::vector<uint8_t> implicit_vr_codec::encode_element(
    const core::dicom_element& element) {
    std::vector<uint8_t> buffer;
    buffer.reserve(element.is_sequence() ? 128 : (element.raw_data().size() + 10));
    encode_element_into(buffer, element);
    return buffer;
}

void implicit_vr_codec::encode_element_into(
    std::vector<uint8_t>& buffer,
    const core::dicom_element& element) {
    // Write tag (4 bytes: group + element, little-endian)
    write_le16(buffer, element.tag().group());
    write_le16(buffer, element.tag().element());

    // Handle sequences specially
    if (element.is_sequence()) {
        encode_sequence(buffer, element);
        return;
    }

    // Write length (4 bytes, little-endian), padding to even length without intermediate copy
    const auto data = element.raw_data();
    const size_t pad = data.size() & 1u;
    write_le32(buffer, static_cast<uint32_t>(data.size() + pad));

    buffer.insert(buffer.end(), data.begin(), data.end());
    if (pad != 0) {
        buffer.push_back(static_cast<uint8_t>(get_vr_info(element.vr()).padding_char));
    }
}

void implicit_vr_codec::encode_sequence(std::vector<uint8_t>& buffer,
                                         const core::dicom_element& element) {
    // Write undefined length for sequence
    write_le32(buffer, UNDEFINED_LENGTH);

    // Encode each sequence item
    const auto& items = element.sequence_items();
    for (const auto& item : items) {
        encode_sequence_item(buffer, item);
    }

    // Write sequence delimitation item
    write_le16(buffer, ITEM_GROUP);
    write_le16(buffer, SEQ_DELIM_ELEMENT);
    write_le32(buffer, 0);  // Length is always 0 for delimiter
}

void implicit_vr_codec::encode_sequence_item(std::vector<uint8_t>& buffer,
                                              const core::dicom_dataset& item) {
    // Write Item tag
    write_le16(buffer, ITEM_GROUP);
    write_le16(buffer, ITEM_TAG_ELEMENT);

    // Reserve placeholder for 4-byte item length and append directly
    const size_t length_pos = buffer.size();
    write_le32(buffer, 0);

    encode_into(buffer, item);

    const uint32_t item_length = static_cast<uint32_t>(buffer.size() - (length_pos + 4));
    buffer[length_pos] = static_cast<uint8_t>(item_length & 0xFF);
    buffer[length_pos + 1] = static_cast<uint8_t>((item_length >> 8) & 0xFF);
    buffer[length_pos + 2] = static_cast<uint8_t>((item_length >> 16) & 0xFF);
    buffer[length_pos + 3] = static_cast<uint8_t>((item_length >> 24) & 0xFF);
}

// ============================================================================
// Dataset Decoding
// ============================================================================

implicit_vr_codec::result<core::dicom_dataset> implicit_vr_codec::decode(
    std::span<const uint8_t> data) {
    core::dicom_dataset dataset;

    while (!data.empty()) {
        // Peek at tag to check for sequence delimiters
        if (data.size() >= 4) {
            uint16_t group = read_le16(data.data());
            uint16_t elem = read_le16(data.data() + 2);
            core::dicom_tag tag{group, elem};

            // Stop at sequence delimiter
            if (is_sequence_delimiter(tag)) {
                break;
            }
            // Stop at item delimiter
            if (is_item_delimiter(tag)) {
                break;
            }
        }

        auto result = decode_element(data);
        if (!result.is_ok()) {
            return kcenon::pacs::pacs_error<core::dicom_dataset>(
                result.error().code,
                result.error().message);
        }

        dataset.insert(std::move(result.value()));
    }

    return dataset;
}

implicit_vr_codec::result<core::dicom_element> implicit_vr_codec::decode_element(
    std::span<const uint8_t>& data) {
    // Need at least 8 bytes: tag (4) + length (4)
    if (data.size() < 8) {
        return make_codec_error<core::dicom_element>(
            kcenon::pacs::error_codes::insufficient_data,
            "Insufficient data to decode element");
    }

    // Read tag
    uint16_t group = read_le16(data.data());
    uint16_t elem = read_le16(data.data() + 2);
    core::dicom_tag tag{group, elem};

    // Read length
    uint32_t length = read_le32(data.data() + 4);
    data = data.subspan(8);

    // Look up VR from dictionary
    auto& dict = core::dicom_dictionary::instance();
    auto tag_info = dict.find(tag);

    vr_type vr = vr_type::UN;  // Default to Unknown if not found
    if (tag_info) {
        vr = static_cast<vr_type>(tag_info->vr);
    }

    // Special handling for sequence delimiter tags
    if (tag.group() == ITEM_GROUP) {
        // These are structure tags, not data elements
        // Return a placeholder element (caller handles these)
        return core::dicom_element(tag, vr_type::UN);
    }

    // Handle undefined length (sequences and encapsulated data)
    if (length == UNDEFINED_LENGTH) {
        return decode_undefined_length(tag, vr, data);
    }

    // Check if we have enough data
    if (data.size() < length) {
        return make_codec_error<core::dicom_element>(
            kcenon::pacs::error_codes::insufficient_data,
            "Insufficient data for element value");
    }

    // Read value
    auto value_data = data.subspan(0, length);
    data = data.subspan(length);

    // Defined-length SQ values contain the same item stream as undefined-
    // length sequences, bounded by the value length instead of a delimiter.
    // DIMSE peers such as DCMTK use this representation for MWL responses.
    if (vr == vr_type::SQ) {
        core::dicom_element sequence{tag, vr_type::SQ};
        while (!value_data.empty()) {
            auto item = decode_sequence_item(value_data);
            if (item.is_err()) {
                return item.error();
            }
            sequence.sequence_items().push_back(std::move(item.value()));
        }
        return sequence;
    }

    return core::dicom_element(tag, vr, value_data);
}

implicit_vr_codec::result<core::dicom_element> implicit_vr_codec::decode_undefined_length(
    core::dicom_tag tag, vr_type vr,
    std::span<const uint8_t>& data) {
    // If this is a sequence (SQ), decode sequence items. In Implicit VR only a sequence can
    // have an undefined length, so a tag the dictionary does not know is one as well (PS3.5 7.5).
    if (vr == vr_type::SQ || vr == vr_type::UN) {
        core::dicom_element seq_element(tag, vr_type::SQ);

        while (!data.empty()) {
            // Check for sequence delimitation
            if (data.size() < 8) {
                return make_codec_error<core::dicom_element>(
                    kcenon::pacs::error_codes::insufficient_data,
                    "Insufficient data for sequence delimiter");
            }

            uint16_t item_group = read_le16(data.data());
            uint16_t item_elem = read_le16(data.data() + 2);
            core::dicom_tag item_tag{item_group, item_elem};

            // Check for sequence delimitation item
            if (is_sequence_delimiter(item_tag)) {
                // Skip the delimiter (8 bytes: tag + length)
                data = data.subspan(8);
                break;
            }

            // Must be an Item tag
            if (!is_item_tag(item_tag)) {
                return make_codec_error<core::dicom_element>(
                    kcenon::pacs::error_codes::invalid_sequence,
                    "Expected Item tag in sequence");
            }

            // Decode the sequence item
            auto item_result = decode_sequence_item(data);
            if (!item_result.is_ok()) {
                return make_codec_error<core::dicom_element>(
                    item_result.error().code,
                    item_result.error().message);
            }

            seq_element.sequence_items().push_back(std::move(item_result.value()));
        }

        return seq_element;
    }

    // For other undefined-length elements (like encapsulated pixel data),
    // read until we find a sequence delimitation item
    std::vector<uint8_t> accumulated_data;

    while (!data.empty()) {
        if (data.size() < 8) {
            return make_codec_error<core::dicom_element>(
                kcenon::pacs::error_codes::insufficient_data,
                "Insufficient data for encapsulated data");
        }

        uint16_t item_group = read_le16(data.data());
        uint16_t item_elem = read_le16(data.data() + 2);
        core::dicom_tag item_tag{item_group, item_elem};

        // Check for sequence delimitation item
        if (is_sequence_delimiter(item_tag)) {
            data = data.subspan(8);
            break;
        }

        // For encapsulated data, read item tag + length + data
        if (is_item_tag(item_tag)) {
            uint32_t item_length = read_le32(data.data() + 4);
            data = data.subspan(8);

            if (item_length != UNDEFINED_LENGTH && data.size() >= item_length) {
                accumulated_data.insert(accumulated_data.end(),
                                        data.begin(), data.begin() + item_length);
                data = data.subspan(item_length);
            }
        } else {
            return make_codec_error<core::dicom_element>(
                kcenon::pacs::error_codes::invalid_sequence,
                "Invalid tag in encapsulated data");
        }
    }

    return core::dicom_element(tag, vr, accumulated_data);
}

implicit_vr_codec::result<core::dicom_dataset> implicit_vr_codec::decode_sequence_item(
    std::span<const uint8_t>& data) {
    // Read Item tag and length
    if (data.size() < 8) {
        return make_codec_error<core::dicom_dataset>(
            kcenon::pacs::error_codes::insufficient_data,
            "Insufficient data for sequence item");
    }

    uint16_t group = read_le16(data.data());
    uint16_t elem = read_le16(data.data() + 2);
    core::dicom_tag tag{group, elem};

    if (!is_item_tag(tag)) {
        return make_codec_error<core::dicom_dataset>(
            kcenon::pacs::error_codes::invalid_sequence,
            "Expected Item tag for sequence item");
    }

    uint32_t item_length = read_le32(data.data() + 4);
    data = data.subspan(8);

    if (item_length == UNDEFINED_LENGTH) {
        // Decode until Item Delimitation Item
        core::dicom_dataset item;

        while (!data.empty()) {
            if (data.size() < 8) {
                return make_codec_error<core::dicom_dataset>(
                    kcenon::pacs::error_codes::insufficient_data,
                    "Insufficient data for item delimiter check");
            }

            uint16_t elem_group = read_le16(data.data());
            uint16_t elem_elem = read_le16(data.data() + 2);
            core::dicom_tag elem_tag{elem_group, elem_elem};

            if (is_item_delimiter(elem_tag)) {
                // Skip delimiter
                data = data.subspan(8);
                return item;
            }

            auto elem_result = decode_element(data);
            if (!elem_result.is_ok()) {
                return make_codec_error<core::dicom_dataset>(
                    elem_result.error().code,
                    elem_result.error().message);
            }

            item.insert(std::move(elem_result.value()));
        }

        return make_codec_error<core::dicom_dataset>(
            kcenon::pacs::error_codes::invalid_sequence,
            "Missing Item Delimitation Item");
    }

    // Explicit item length
    if (data.size() < item_length) {
        return make_codec_error<core::dicom_dataset>(
            kcenon::pacs::error_codes::insufficient_data,
            "Insufficient data for item content");
    }

    auto item_data = data.subspan(0, item_length);
    data = data.subspan(item_length);

    return decode(item_data);
}

}  // namespace kcenon::pacs::encoding
