// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file dicom_file.cpp
 * @brief Implementation of DICOM Part 10 file handling
 */

#include "kcenon/pacs/core/dicom_file.h"

#include "kcenon/pacs/core/dicom_dictionary.h"
#include "kcenon/pacs/core/encapsulated_pixel_data.h"
#include "kcenon/pacs/core/memory_mapped_file.h"
#include "kcenon/pacs/core/private_tag_registry.h"
#include "kcenon/pacs/encoding/compression/codec_factory.h"
#include "kcenon/pacs/encoding/byte_swap.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>

namespace kcenon::pacs::core {

namespace {

/// Undefined length marker (0xFFFFFFFF)
constexpr uint32_t kUndefinedLength = 0xFFFFFFFF;

/// Item tag (FFFE,E000)
constexpr uint16_t kItemTagGroup = 0xFFFE;
constexpr uint16_t kItemTagElement = 0xE000;

/// Item delimitation tag (FFFE,E00D)
constexpr uint16_t kItemDelimitationElement = 0xE00D;

/// Sequence delimitation tag (FFFE,E0DD)
constexpr uint16_t kSequenceDelimitationElement = 0xE0DD;

/**
 * @brief Read a 16-bit unsigned integer from little-endian bytes
 */
[[nodiscard]] auto read_uint16_le(std::span<const uint8_t> data) -> uint16_t {
    return static_cast<uint16_t>(data[0]) |
           (static_cast<uint16_t>(data[1]) << 8);
}

/**
 * @brief Read a 32-bit unsigned integer from little-endian bytes
 */
[[nodiscard]] auto read_uint32_le(std::span<const uint8_t> data) -> uint32_t {
    return static_cast<uint32_t>(data[0]) |
           (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) |
           (static_cast<uint32_t>(data[3]) << 24);
}

/**
 * @brief Read a 16-bit unsigned integer from big-endian bytes
 */
[[nodiscard]] auto read_uint16_be(std::span<const uint8_t> data) -> uint16_t {
    return static_cast<uint16_t>(data[1]) |
           (static_cast<uint16_t>(data[0]) << 8);
}

/**
 * @brief Read a 32-bit unsigned integer from big-endian bytes
 */
[[nodiscard]] auto read_uint32_be(std::span<const uint8_t> data) -> uint32_t {
    return static_cast<uint32_t>(data[3]) |
           (static_cast<uint32_t>(data[2]) << 8) |
           (static_cast<uint32_t>(data[1]) << 16) |
           (static_cast<uint32_t>(data[0]) << 24);
}

/**
 * @brief Write a 16-bit unsigned integer as little-endian bytes
 */
void write_uint16_le(std::vector<uint8_t>& buffer, uint16_t value) {
    buffer.push_back(static_cast<uint8_t>(value & 0xFF));
    buffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

/**
 * @brief Write a 32-bit unsigned integer as little-endian bytes
 */
void write_uint32_le(std::vector<uint8_t>& buffer, uint32_t value) {
    buffer.push_back(static_cast<uint8_t>(value & 0xFF));
    buffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    buffer.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
    buffer.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
}

/**
 * @brief Write a 16-bit unsigned integer as big-endian bytes
 */
void write_uint16_be(std::vector<uint8_t>& buffer, uint16_t value) {
    buffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    buffer.push_back(static_cast<uint8_t>(value & 0xFF));
}

/**
 * @brief Write a 32-bit unsigned integer as big-endian bytes
 */
void write_uint32_be(std::vector<uint8_t>& buffer, uint32_t value) {
    buffer.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
    buffer.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
    buffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    buffer.push_back(static_cast<uint8_t>(value & 0xFF));
}

/**
 * @brief Read file contents into a vector
 */
[[nodiscard]] auto read_file_contents(const std::filesystem::path& path)
    -> kcenon::pacs::Result<std::vector<uint8_t>> {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return kcenon::pacs::pacs_error<std::vector<uint8_t>>(
            kcenon::pacs::error_codes::file_not_found,
            "File not found: " + path.string());
    }

    const auto size = file.tellg();
    file.seekg(0, std::ios::beg);

    std::vector<uint8_t> buffer(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(buffer.data()),
                   static_cast<std::streamsize>(size))) {
        return kcenon::pacs::pacs_error<std::vector<uint8_t>>(
            kcenon::pacs::error_codes::file_read_error,
            "Failed to read file: " + path.string());
    }

    return kcenon::pacs::Result<std::vector<uint8_t>>::ok(std::move(buffer));
}

/**
 * @brief Measure the items of an encapsulated Pixel Data value
 * @param value Items, optionally followed by a Sequence Delimitation Item as
 *        the last 8 bytes
 * @return Byte length of the items without the delimiter, or std::nullopt if
 *         value is not a non-empty sequence of complete items
 */
[[nodiscard]] auto encapsulated_items_length(std::span<const uint8_t> value)
    -> std::optional<size_t> {
    const auto layout = inspect_encapsulated_pixel_data(value);
    return layout ? std::optional<size_t>{layout->items_size} : std::nullopt;
}

/**
 * @brief Check whether a fragment starts a JPEG or JPEG 2000 codestream
 *
 * JPEG and JPEG-LS start with SOI (FFD8) followed by a marker, JPEG 2000 and
 * HTJ2K with SOC (FF4F) followed by SIZ (FF51).
 */
[[nodiscard]] auto starts_codestream(std::span<const uint8_t> fragment) -> bool {
    if (fragment.size() < 4 || fragment[0] != 0xFF) {
        return false;
    }
    if (fragment[1] == 0xD8) {
        return fragment[2] == 0xFF;
    }
    return fragment[1] == 0x4F && fragment[2] == 0xFF && fragment[3] == 0x51;
}

/**
 * @brief Write the value of a sequence element (PS3.5 7.5)
 *
 * Writes an undefined length, one item per dataset, and a Sequence
 * Delimitation Item. Items have a defined length, as in the network codecs.
 * The caller has written the tag and, for explicit VR, the VR and the
 * reserved bytes.
 *
 * @param encode_item Encodes an item dataset with the VR encoding and byte
 *        order of the enclosing dataset
 */
template <typename EncodeItem>
void write_sequence(std::vector<uint8_t>& buffer,
                    const std::vector<dicom_dataset>& items, bool big_endian,
                    const EncodeItem& encode_item) {
    const auto write_u16 = big_endian ? write_uint16_be : write_uint16_le;
    const auto write_u32 = big_endian ? write_uint32_be : write_uint32_le;

    write_u32(buffer, kUndefinedLength);
    for (const auto& item : items) {
        const auto item_bytes = encode_item(item);
        write_u16(buffer, kItemTagGroup);
        write_u16(buffer, kItemTagElement);
        write_u32(buffer, static_cast<uint32_t>(item_bytes.size()));
        buffer.insert(buffer.end(), item_bytes.begin(), item_bytes.end());
    }
    write_u16(buffer, kItemTagGroup);
    write_u16(buffer, kSequenceDelimitationElement);
    write_u32(buffer, 0);
}

}  // namespace

// ============================================================================
// Construction
// ============================================================================

dicom_file::dicom_file(dicom_dataset meta_info, dicom_dataset main_dataset)
    : meta_info_(std::move(meta_info)), dataset_(std::move(main_dataset)) {
    if (transfer_syntax().is_encapsulated()) {
        if (const auto* pixel = dataset_.get(tags::pixel_data);
            pixel && pixel->vr() == encoding::vr_type::OB) {
            auto marked = dicom_element::from_encapsulated_pixel_data(pixel->raw_data());
            if (marked.is_ok()) dataset_.insert(std::move(marked.value()));
        }
    }
}

auto dicom_file::validate_pixel_data_representation(
    const dicom_dataset& dataset, const encoding::transfer_syntax& syntax)
    -> kcenon::pacs::VoidResult {
    if (!syntax.is_valid() || !syntax.is_supported()) {
        return kcenon::pacs::pacs_void_error(
            kcenon::pacs::error_codes::unsupported_transfer_syntax,
            "Unsupported storage transfer syntax: " + std::string(syntax.uid()));
    }
    const auto* pixel = dataset.get(tags::pixel_data);
    if (!pixel) return kcenon::pacs::ok();
    if (syntax.is_encapsulated()) {
        if (pixel->vr() != encoding::vr_type::OB || !inspect_encapsulated_pixel_data(pixel->raw_data())) {
            return kcenon::pacs::pacs_void_error(
                kcenon::pacs::error_codes::invalid_sequence,
                "Encapsulated transfer syntax requires OB Pixel Data with a BOT and fragments");
        }
    } else if (pixel->is_encapsulated_pixel_data()) {
        return kcenon::pacs::pacs_void_error(
            kcenon::pacs::error_codes::invalid_sequence,
            "Encapsulated Pixel Data cannot be written using a native transfer syntax");
    }
    return kcenon::pacs::ok();
}

// ============================================================================
// Static Factory Methods (Reading)
// ============================================================================

auto dicom_file::open(const std::filesystem::path& path)
    -> kcenon::pacs::Result<dicom_file> {
    // Try memory-mapped I/O first for better performance
    auto mmap_result = memory_mapped_file::open(path);
    if (mmap_result.is_ok()) {
        return from_bytes(mmap_result.value().as_span());
    }

    // Fall back to traditional file I/O
    auto contents = read_file_contents(path);
    if (contents.is_err()) {
        return kcenon::pacs::Result<dicom_file>::err(contents.error());
    }

    return from_bytes(contents.value());
}

auto dicom_file::from_bytes(std::span<const uint8_t> data)
    -> kcenon::pacs::Result<dicom_file> {
    // Minimum size: 128 (preamble) + 4 (DICM) + minimal meta info
    if (data.size() < kPreambleSize + 4) {
        return kcenon::pacs::pacs_error<dicom_file>(
            kcenon::pacs::error_codes::invalid_dicom_file,
            "File too small to be valid DICOM Part 10 file");
    }

    // Check for DICM prefix at offset 128
    const auto prefix = data.subspan(kPreambleSize, 4);
    if (std::memcmp(prefix.data(), kDicmPrefix, 4) != 0) {
        return kcenon::pacs::pacs_error<dicom_file>(
            kcenon::pacs::error_codes::missing_dicm_prefix,
            "Missing DICM prefix at offset 128");
    }

    // Parse File Meta Information (starts after preamble + DICM)
    const auto meta_start = data.subspan(kPreambleSize + 4);
    size_t meta_bytes_read = 0;

    auto meta_result = parse_meta_information(meta_start, meta_bytes_read);
    if (meta_result.is_err()) {
        return kcenon::pacs::Result<dicom_file>::err(meta_result.error());
    }

    // Extract Transfer Syntax from meta information
    const auto* ts_elem = meta_result.value().get(tags::transfer_syntax_uid);
    if (ts_elem == nullptr) {
        return kcenon::pacs::pacs_error<dicom_file>(
            kcenon::pacs::error_codes::missing_transfer_syntax,
            "Transfer Syntax UID not found in meta information");
    }

    auto ts_uid_result = ts_elem->as_string();
    if (ts_uid_result.is_err()) {
        return kcenon::pacs::pacs_error<dicom_file>(
            kcenon::pacs::error_codes::value_conversion_error,
            "Failed to read Transfer Syntax UID");
    }
    const auto ts_uid = ts_uid_result.value();
    encoding::transfer_syntax ts{ts_uid};

    if (!ts.is_valid()) {
        return kcenon::pacs::pacs_error<dicom_file>(
            kcenon::pacs::error_codes::unsupported_transfer_syntax,
            "Unsupported Transfer Syntax: " + ts_uid);
    }

    // Parse main dataset using appropriate decoder based on Transfer Syntax
    const auto dataset_start = meta_start.subspan(meta_bytes_read);
    size_t dataset_bytes_read = 0;

    auto dataset_result = decode_dataset(dataset_start, ts, dataset_bytes_read);
    if (dataset_result.is_ok()) {
        // The decoders stop at the first element that does not fit. Accepting that would
        // silently drop every later element. Zero padding after the last one is harmless.
        const auto rest = dataset_start.subspan((std::min)(dataset_bytes_read, dataset_start.size()));
        if (std::any_of(rest.begin(), rest.end(), [](uint8_t byte) { return byte != 0; })) {
            return kcenon::pacs::pacs_error<dicom_file>(
                kcenon::pacs::error_codes::insufficient_data,
                "Truncated or malformed dataset at offset " + std::to_string(dataset_bytes_read));
        }
    }
    if (dataset_result.is_err()) {
        return kcenon::pacs::Result<dicom_file>::err(dataset_result.error());
    }

    auto representation = validate_pixel_data_representation(dataset_result.value(),ts);
    if (representation.is_err()) return representation.error();
    const auto* pixel = dataset_result.value().get(tags::pixel_data);
    if (ts.is_encapsulated() && pixel && !pixel->is_encapsulated_pixel_data()) {
        return kcenon::pacs::pacs_error<dicom_file>(
            kcenon::pacs::error_codes::invalid_sequence,
            "Encapsulated transfer syntax requires undefined-length Pixel Data");
    }

    return kcenon::pacs::Result<dicom_file>::ok(
        dicom_file{std::move(meta_result.value()), std::move(dataset_result.value())});
}

// ============================================================================
// Static Factory Methods (Creation)
// ============================================================================

auto dicom_file::create(dicom_dataset dataset,
                        const encoding::transfer_syntax& ts)
    -> dicom_file {
    auto meta_info = generate_meta_information(dataset, ts);
    return dicom_file{std::move(meta_info), std::move(dataset)};
}

// ============================================================================
// Writing
// ============================================================================

auto dicom_file::save_serialized(const std::filesystem::path& path,
                                 const dicom_dataset& meta_info,
                                 const dicom_dataset& dataset,
                                 const encoding::transfer_syntax& ts)
    -> kcenon::pacs::VoidResult {
    if (validate_pixel_data_representation(dataset, ts).is_err()) {
        return kcenon::pacs::pacs_void_error(
            kcenon::pacs::error_codes::encode_error,
            "Cannot serialize DICOM file with malformed binary values, inconsistent Pixel Data or unsupported transfer syntax");
    }

    auto meta_bytes = encode_explicit_vr_le(meta_info);
    std::vector<uint8_t> dataset_bytes;
    try {
        dataset_bytes = encode_dataset(dataset, ts);
    } catch (const std::invalid_argument&) {
        return kcenon::pacs::pacs_void_error(
            kcenon::pacs::error_codes::encode_error,
            "Cannot serialize DICOM file with malformed binary values, inconsistent Pixel Data or unsupported transfer syntax");
    }

    std::array<char, 65536> io_buf;
    std::ofstream file;
    file.rdbuf()->pubsetbuf(io_buf.data(), static_cast<std::streamsize>(io_buf.size()));
    file.open(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        return kcenon::pacs::pacs_void_error(
            kcenon::pacs::error_codes::file_write_error,
            "Failed to open file for writing: " + path.string());
    }

    static constexpr std::array<char, kPreambleSize> kZeroPreamble{};
    file.write(kZeroPreamble.data(), static_cast<std::streamsize>(kZeroPreamble.size()));
    file.write(reinterpret_cast<const char*>(std::data(kDicmPrefix)),
               static_cast<std::streamsize>(std::size(kDicmPrefix)));
    if (!meta_bytes.empty()) {
        file.write(reinterpret_cast<const char*>(meta_bytes.data()),
                   static_cast<std::streamsize>(meta_bytes.size()));
    }
    if (!dataset_bytes.empty()) {
        file.write(reinterpret_cast<const char*>(dataset_bytes.data()),
                   static_cast<std::streamsize>(dataset_bytes.size()));
    }
    // A small object stays in the stream's buffer until the file is closed. Closing here, not in the
    // destructor, is what makes a write that fails then, as on a full disk, fail the save: it used to
    // report success for a file left empty.
    file.close();
    if (!file) {
        return kcenon::pacs::pacs_void_error(
            kcenon::pacs::error_codes::file_write_error,
            "Failed to write to file: " + path.string());
    }

    return kcenon::pacs::ok();
}

auto dicom_file::save(const std::filesystem::path& path) const
    -> kcenon::pacs::VoidResult {
    return save_serialized(path, meta_info_, dataset_, transfer_syntax());
}

auto dicom_file::save(const std::filesystem::path& path,
                      const dicom_dataset& dataset,
                      const encoding::transfer_syntax& ts)
    -> kcenon::pacs::VoidResult {
    auto meta_info = generate_meta_information(dataset, ts);
    return save_serialized(path, meta_info, dataset, ts);
}

auto dicom_file::to_bytes() const -> std::vector<uint8_t> {
    if (validate_pixel_data_representation(dataset_,transfer_syntax()).is_err()) {
        return {};
    }
    std::vector<uint8_t> result;

    // Reserve estimated size
    result.reserve(kPreambleSize + 4 + 512 + 65536);

    // Write 128-byte preamble (zeros)
    result.resize(kPreambleSize, 0);

    // Write DICM prefix
    result.insert(result.end(), std::begin(kDicmPrefix), std::end(kDicmPrefix));

    // Encode and write File Meta Information (always Explicit VR LE)
    auto meta_bytes = encode_explicit_vr_le(meta_info_);
    result.insert(result.end(), meta_bytes.begin(), meta_bytes.end());

    // Encode and write main dataset using appropriate Transfer Syntax
    auto ts = transfer_syntax();
    try {
        auto dataset_bytes = encode_dataset(dataset_, ts);
        result.insert(result.end(), dataset_bytes.begin(), dataset_bytes.end());
    } catch (const std::invalid_argument&) {
        // Preserve the vector-returning API's failure convention. save() turns
        // this into an encode_error and never opens/truncates the destination.
        return {};
    }

    return result;
}

// ============================================================================
// Accessors
// ============================================================================

auto dicom_file::meta_information() const noexcept -> const dicom_dataset& {
    return meta_info_;
}

auto dicom_file::meta_information() noexcept -> dicom_dataset& {
    return meta_info_;
}

auto dicom_file::dataset() const noexcept -> const dicom_dataset& {
    return dataset_;
}

auto dicom_file::dataset() noexcept -> dicom_dataset& {
    return dataset_;
}

// ============================================================================
// Convenience Accessors
// ============================================================================

auto dicom_file::transfer_syntax() const -> encoding::transfer_syntax {
    const auto ts_uid = meta_info_.get_string(tags::transfer_syntax_uid);
    return encoding::transfer_syntax{ts_uid};
}

auto dicom_file::sop_class_uid() const -> std::string {
    return dataset_.get_string(tags::sop_class_uid);
}

auto dicom_file::sop_instance_uid() const -> std::string {
    return dataset_.get_string(tags::sop_instance_uid);
}

// ============================================================================
// Private Helper Methods
// ============================================================================

auto dicom_file::parse_meta_information(std::span<const uint8_t> data,
                                        size_t& bytes_read)
    -> kcenon::pacs::Result<dicom_dataset> {
    // File Meta Information is always encoded as Explicit VR Little Endian
    // First, we need to find the group length to know how much to read

    dicom_dataset meta_info;
    size_t offset = 0;

    // Parse elements until we leave group 0x0002 or run out of data
    while (offset + 8 <= data.size()) {  // Minimum element size: 8 bytes
        // Read tag (4 bytes)
        const uint16_t group = read_uint16_le(data.subspan(offset, 2));
        const uint16_t element = read_uint16_le(data.subspan(offset + 2, 2));
        const dicom_tag tag{group, element};

        // Stop if we've left the meta information group
        if (group != 0x0002) {
            break;
        }

        // Read VR (2 bytes)
        if (offset + 6 > data.size()) {
            return kcenon::pacs::pacs_error<dicom_dataset>(
                kcenon::pacs::error_codes::decode_error,
                "Unexpected end of data while reading VR");
        }

        const char vr_chars[3] = {
            static_cast<char>(data[offset + 4]),
            static_cast<char>(data[offset + 5]),
            '\0'
        };
        const auto vr_opt = encoding::from_string(std::string_view(vr_chars, 2));
        if (!vr_opt) {
            return kcenon::pacs::pacs_error<dicom_dataset>(
                kcenon::pacs::error_codes::decode_error,
                "Invalid VR: " + std::string(vr_chars, 2));
        }
        const auto vr = *vr_opt;

        // Determine length field size based on VR
        uint32_t length = 0;
        size_t header_size = 0;

        if (encoding::has_explicit_32bit_length(vr)) {
            // VR + 2 reserved bytes + 4 byte length
            if (offset + 12 > data.size()) {
                return kcenon::pacs::pacs_error<dicom_dataset>(
                    kcenon::pacs::error_codes::decode_error,
                    "Unexpected end of data while reading length field");
            }
            length = read_uint32_le(data.subspan(offset + 8, 4));
            header_size = 12;
        } else {
            // VR + 2 byte length
            if (offset + 8 > data.size()) {
                return kcenon::pacs::pacs_error<dicom_dataset>(
                    kcenon::pacs::error_codes::decode_error,
                    "Unexpected end of data while reading length field");
            }
            length = read_uint16_le(data.subspan(offset + 6, 2));
            header_size = 8;
        }

        // Validate and read value
        if (offset + header_size + length > data.size()) {
            return kcenon::pacs::pacs_error<dicom_dataset>(
                kcenon::pacs::error_codes::decode_error,
                "Value length exceeds available data");
        }

        const auto value_data = data.subspan(offset + header_size, length);
        dicom_element elem{tag, vr, value_data};
        meta_info.insert(std::move(elem));

        offset += header_size + length;
    }

    bytes_read = offset;
    return kcenon::pacs::Result<dicom_dataset>::ok(std::move(meta_info));
}

auto dicom_file::generate_meta_information(const dicom_dataset& dataset,
                                           const encoding::transfer_syntax& ts)
    -> dicom_dataset {
    dicom_dataset meta_info;

    // (0002,0001) File Meta Information Version
    const uint8_t version_bytes[] = {0x00, 0x01};
    meta_info.insert(dicom_element{
        tags::file_meta_information_version,
        encoding::vr_type::OB,
        std::span<const uint8_t>(version_bytes, 2)
    });

    // (0002,0002) Media Storage SOP Class UID
    const auto sop_class = dataset.get_string(tags::sop_class_uid);
    meta_info.set_string(
        tags::media_storage_sop_class_uid,
        encoding::vr_type::UI,
        sop_class
    );

    // (0002,0003) Media Storage SOP Instance UID
    const auto sop_instance = dataset.get_string(tags::sop_instance_uid);
    meta_info.set_string(
        tags::media_storage_sop_instance_uid,
        encoding::vr_type::UI,
        sop_instance
    );

    // (0002,0010) Transfer Syntax UID
    meta_info.set_string(
        tags::transfer_syntax_uid,
        encoding::vr_type::UI,
        std::string(ts.uid())
    );

    // (0002,0012) Implementation Class UID
    meta_info.set_string(
        tags::implementation_class_uid,
        encoding::vr_type::UI,
        std::string(kImplementationClassUid)
    );

    // (0002,0013) Implementation Version Name
    meta_info.set_string(
        tags::implementation_version_name,
        encoding::vr_type::SH,
        std::string(kImplementationVersionName)
    );

    return meta_info;
}

auto dicom_file::encode_explicit_vr_le(const dicom_dataset& dataset,
                                       bool encapsulated_pixel_data)
    -> std::vector<uint8_t> {
    size_t estimated = 0;
    for (const auto& [tag, element] : dataset) {
        (void)tag;
        estimated += element.is_sequence() ? 128 : (element.raw_data().size() + 14);
    }
    std::vector<uint8_t> result;
    result.reserve(estimated > 65536 ? estimated : 65536);

    for (const auto& [tag, element] : dataset) {
        const auto& raw_data = element.raw_data();

        // Encapsulated Pixel Data: OB with undefined length, the items, and a
        // Sequence Delimitation Item (PS3.5 A.4)
        if (encapsulated_pixel_data && tag == tags::pixel_data) {
            if (const auto items_length = encapsulated_items_length(raw_data)) {
                write_uint16_le(result, tag.group());
                write_uint16_le(result, tag.element());
                result.push_back('O');
                result.push_back('B');
                result.push_back(0x00);
                result.push_back(0x00);
                write_uint32_le(result, kUndefinedLength);
                result.insert(result.end(), raw_data.begin(),
                              raw_data.begin() +
                                  static_cast<std::ptrdiff_t>(*items_length));
                write_uint16_le(result, kItemTagGroup);
                write_uint16_le(result, kSequenceDelimitationElement);
                write_uint32_le(result, 0);
                continue;
            }
        }

        // Write tag (4 bytes, little-endian)
        write_uint16_le(result, tag.group());
        write_uint16_le(result, tag.element());

        // Write VR (2 bytes)
        const auto vr_str = encoding::to_string(element.vr());
        result.push_back(static_cast<uint8_t>(vr_str[0]));
        result.push_back(static_cast<uint8_t>(vr_str[1]));

        // Sequence: 2 reserved bytes and its items. An SQ element that kept
        // a raw value (see decode_defined_length_sequence()) is written as is.
        if (element.is_sequence() && raw_data.empty()) {
            result.push_back(0x00);
            result.push_back(0x00);
            write_sequence(result, element.sequence_items(), false,
                           [encapsulated_pixel_data](const dicom_dataset& item) {
                               return encode_explicit_vr_le(item, encapsulated_pixel_data);
                           });
            continue;
        }

        const auto length = static_cast<uint32_t>(raw_data.size());

        if (encoding::has_explicit_32bit_length(element.vr())) {
            // 2 reserved bytes + 4 byte length
            result.push_back(0x00);
            result.push_back(0x00);
            write_uint32_le(result, length);
        } else {
            // 2 byte length
            write_uint16_le(result, static_cast<uint16_t>(length));
        }

        // Write value
        result.insert(result.end(), raw_data.begin(), raw_data.end());
    }

    return result;
}

auto dicom_file::decode_explicit_vr_le(std::span<const uint8_t> data,
                                       size_t& bytes_read)
    -> kcenon::pacs::Result<dicom_dataset> {
    dicom_dataset dataset;
    size_t offset = 0;

    while (offset + 8 <= data.size()) {  // Minimum element size
        // Read tag (4 bytes)
        const uint16_t group = read_uint16_le(data.subspan(offset, 2));
        const uint16_t element = read_uint16_le(data.subspan(offset + 2, 2));
        const dicom_tag tag{group, element};

        // Skip item delimiter tags
        if (group == 0xFFFE) {
            break;
        }

        // Read VR (2 bytes)
        if (offset + 6 > data.size()) {
            break;
        }

        const char vr_chars[3] = {
            static_cast<char>(data[offset + 4]),
            static_cast<char>(data[offset + 5]),
            '\0'
        };
        const auto vr_opt = encoding::from_string(std::string_view(vr_chars, 2));
        // Unknown VR: fallback to UN per PS3.5 §6.2.2 (uses 4-byte length)
        const auto vr = vr_opt.value_or(encoding::vr_type::UN);

        // Determine length field size
        uint32_t length = 0;
        size_t header_size = 0;

        if (encoding::has_explicit_32bit_length(vr)) {
            if (offset + 12 > data.size()) {
                break;
            }
            length = read_uint32_le(data.subspan(offset + 8, 4));
            header_size = 12;
        } else {
            if (offset + 8 > data.size()) {
                break;
            }
            length = read_uint16_le(data.subspan(offset + 6, 2));
            header_size = 8;
        }

        // Handle undefined length (0xFFFFFFFF)
        if (length == kUndefinedLength) {
            if (vr == encoding::vr_type::SQ || vr == encoding::vr_type::UN) {
                // PS3.5 6.2.2: the entire undefined UN value stays implicit LE,
                // independently of the surrounding Explicit VR byte order.
                const bool unknown_sequence = vr == encoding::vr_type::UN;
                size_t seq_bytes_read = 0;
                auto seq_result = parse_sequence_items(
                    data.subspan(offset + header_size),
                    seq_bytes_read, !unknown_sequence, false, true, unknown_sequence);

                if (seq_result.is_err()) return seq_result.error();
                if (seq_result.is_ok()) {
                    // Create sequence element with parsed items
                    dicom_element seq_elem{tag, encoding::vr_type::SQ};
                    for (auto& item : seq_result.value()) {
                        seq_elem.add_sequence_item(std::move(item));
                    }
                    dataset.insert(std::move(seq_elem));
                }
                offset += header_size + seq_bytes_read;
                continue;
            }
            else if (tag == tags::pixel_data) {
                const auto pixel_start = offset + header_size;
                const auto value = data.subspan(pixel_start);
                const auto layout = inspect_encapsulated_pixel_data(value, true, true);
                if (!layout || vr != encoding::vr_type::OB) {
                    return kcenon::pacs::pacs_error<dicom_dataset>(
                        kcenon::pacs::error_codes::invalid_sequence,
                        "Malformed encapsulated Pixel Data item stream");
                }
                auto pixel = dicom_element::from_encapsulated_pixel_data(value.first(layout->encoded_size));
                if (pixel.is_err()) return pixel.error();
                dataset.insert(std::move(pixel.value()));
                offset = pixel_start + layout->encoded_size;
                continue;
            }
            else {
                // Unknown undefined length element - try to find delimiter
                break;
            }
        }

        // Validate value bounds
        if (offset + header_size + length > data.size()) {
            break;
        }

        // Read value and create element
        const auto value_data = data.subspan(offset + header_size, length);
        if (vr == encoding::vr_type::SQ) {
            auto sequence = decode_defined_length_sequence(tag, value_data, true, false);
            if (sequence.is_err()) return sequence.error();
            dataset.insert(std::move(sequence.value()));
        } else {
            dicom_element elem{tag, vr, value_data};
            dataset.insert(std::move(elem));
        }

        offset += header_size + length;
    }

    bytes_read = offset;
    return kcenon::pacs::Result<dicom_dataset>::ok(std::move(dataset));
}

auto dicom_file::decode_implicit_vr_le(std::span<const uint8_t> data,
                                       size_t& bytes_read, bool strict, unsigned depth)
    -> kcenon::pacs::Result<dicom_dataset> {
    dicom_dataset dataset;
    size_t offset = 0;
    const auto& dict = dicom_dictionary::instance();

    while (offset + 8 <= data.size()) {
        // Read tag (4 bytes, little-endian)
        const uint16_t group = read_uint16_le(data.subspan(offset, 2));
        const uint16_t element = read_uint16_le(data.subspan(offset + 2, 2));
        const dicom_tag tag{group, element};

        // Check for item/sequence delimiters
        if (group == kItemTagGroup) {
            if (strict || element == kSequenceDelimitationElement ||
                element == kItemDelimitationElement) {
                break;
            }
        }

        // Read length (4 bytes in Implicit VR)
        if (offset + 8 > data.size()) {
            break;
        }
        uint32_t length = read_uint32_le(data.subspan(offset + 4, 4));

        // Look up VR from dictionary
        auto tag_info = dict.find(tag);
        encoding::vr_type vr = encoding::vr_type::UN;
        if (tag_info && tag_info->vr != 0) {
            vr = static_cast<encoding::vr_type>(tag_info->vr);
        }

        // For private data elements without dictionary entry, try creator-based lookup
        if (vr == encoding::vr_type::UN && tag.is_private_data()) {
            auto creator = dataset.get_private_creator(tag);
            if (creator) {
                auto block_num = tag.private_block_number();
                if (block_num) {
                    uint8_t elem_offset = static_cast<uint8_t>(
                        tag.element() & 0x00FF);
                    auto def = private_tag_registry::instance().find(
                        *creator, elem_offset);
                    if (def) {
                        vr = def->vr;
                    }
                }
            }
        }

        // Private Creator elements are always LO
        if (tag.is_private_creator()) {
            vr = encoding::vr_type::LO;
        }

        constexpr size_t kImplicitHeaderSize = 8;  // 4 bytes tag + 4 bytes length

        // Handle undefined length
        if (length == kUndefinedLength) {
            // Only a sequence or encapsulated Pixel Data has an undefined
            // length, so such an element that the dictionary does not know is
            // a sequence
            if (vr == encoding::vr_type::SQ || vr == encoding::vr_type::UN) {
                // Parse undefined length sequence
                size_t seq_bytes_read = 0;
                auto seq_result = parse_sequence_items(
                    data.subspan(offset + kImplicitHeaderSize),
                    seq_bytes_read, false, false, true, strict, depth);

                if (seq_result.is_err()) return seq_result.error();
                if (seq_result.is_ok()) {
                    // Create sequence element with parsed items
                    dicom_element seq_elem{tag, encoding::vr_type::SQ};
                    for (auto& item : seq_result.value()) {
                        seq_elem.add_sequence_item(std::move(item));
                    }
                    dataset.insert(std::move(seq_elem));
                }
                offset += kImplicitHeaderSize + seq_bytes_read;
                continue;
            }
            else if (tag == tags::pixel_data) {
                const auto pixel_start = offset + kImplicitHeaderSize;
                const auto value = data.subspan(pixel_start);
                const auto layout = inspect_encapsulated_pixel_data(value, true, true);
                if (!layout) {
                    return kcenon::pacs::pacs_error<dicom_dataset>(
                        kcenon::pacs::error_codes::invalid_sequence,
                        "Malformed encapsulated Pixel Data item stream");
                }
                auto pixel = dicom_element::from_encapsulated_pixel_data(value.first(layout->encoded_size));
                if (pixel.is_err()) return pixel.error();
                dataset.insert(std::move(pixel.value()));
                offset = pixel_start + layout->encoded_size;
                continue;
            }
            else {
                if (strict) {
                    return kcenon::pacs::pacs_error<dicom_dataset>(
                        kcenon::pacs::error_codes::invalid_sequence,
                        "Invalid undefined-length value in UN sequence item");
                }
                break;
            }
        }

        // Validate value bounds
        if (length > data.size() - offset - kImplicitHeaderSize) {
            if (strict) {
                return kcenon::pacs::pacs_error<dicom_dataset>(
                    kcenon::pacs::error_codes::insufficient_data,
                    "Truncated value in UN sequence item");
            }
            break;
        }
        if (strict && (length % 2 != 0 || length % encoding::vr_endian_value_alignment(vr) != 0)) {
            return kcenon::pacs::pacs_error<dicom_dataset>(
                kcenon::pacs::error_codes::invalid_length_encoding,
                "Incomplete or odd value in UN sequence item");
        }

        // Read value and create element
        const auto value_data = data.subspan(offset + kImplicitHeaderSize, length);
        if (vr == encoding::vr_type::SQ) {
            auto sequence = decode_defined_length_sequence(tag, value_data, false, false, strict, depth);
            if (sequence.is_err()) return sequence.error();
            dataset.insert(std::move(sequence.value()));
        } else {
            dicom_element elem{tag, vr, value_data};
            dataset.insert(std::move(elem));
        }

        offset += kImplicitHeaderSize + length;
    }

    if (strict && offset < data.size() && data.size() - offset < 8) {
        return kcenon::pacs::pacs_error<dicom_dataset>(
            kcenon::pacs::error_codes::insufficient_data,
            "Truncated element header in UN sequence item");
    }
    bytes_read = offset;
    return kcenon::pacs::Result<dicom_dataset>::ok(std::move(dataset));
}

auto dicom_file::decode_explicit_vr_be(std::span<const uint8_t> data,
                                       size_t& bytes_read)
    -> kcenon::pacs::Result<dicom_dataset> {
    dicom_dataset dataset;
    size_t offset = 0;

    while (offset + 8 <= data.size()) {
        // Read tag (4 bytes, big-endian)
        const uint16_t group = read_uint16_be(data.subspan(offset, 2));
        const uint16_t element = read_uint16_be(data.subspan(offset + 2, 2));
        const dicom_tag tag{group, element};

        // Check for item/sequence delimiters
        if (group == kItemTagGroup) {
            break;
        }

        // Read VR (2 bytes ASCII)
        if (offset + 6 > data.size()) {
            break;
        }

        const char vr_chars[3] = {
            static_cast<char>(data[offset + 4]),
            static_cast<char>(data[offset + 5]),
            '\0'
        };
        const auto vr_opt = encoding::from_string(std::string_view(vr_chars, 2));
        // Unknown VR: fallback to UN per PS3.5 §6.2.2 (uses 4-byte length)
        const auto vr = vr_opt.value_or(encoding::vr_type::UN);

        // Determine length field size
        uint32_t length = 0;
        size_t header_size = 0;

        if (encoding::has_explicit_32bit_length(vr)) {
            if (offset + 12 > data.size()) {
                return kcenon::pacs::pacs_error<dicom_dataset>(
                    kcenon::pacs::error_codes::insufficient_data,
                    "Truncated Big Endian extended value header");
            }
            // Skip 2 reserved bytes, then read 4-byte length (big-endian)
            length = read_uint32_be(data.subspan(offset + 8, 4));
            header_size = 12;
        } else {
            if (offset + 8 > data.size()) {
                break;
            }
            length = read_uint16_be(data.subspan(offset + 6, 2));
            header_size = 8;
        }

        // Handle undefined length
        if (length == kUndefinedLength) {
            if (vr == encoding::vr_type::SQ || vr == encoding::vr_type::UN) {
                // PS3.5 6.2.2: the entire undefined UN value stays implicit LE,
                // independently of the surrounding Explicit VR byte order.
                const bool unknown_sequence = vr == encoding::vr_type::UN;
                size_t seq_bytes_read = 0;
                auto seq_result = parse_sequence_items(
                    data.subspan(offset + header_size),
                    seq_bytes_read, !unknown_sequence, !unknown_sequence, true, unknown_sequence);

                if (seq_result.is_err()) return seq_result.error();
                if (seq_result.is_ok()) {
                    // Create sequence element with parsed items
                    dicom_element seq_elem{tag, encoding::vr_type::SQ};
                    for (auto& item : seq_result.value()) {
                        seq_elem.add_sequence_item(std::move(item));
                    }
                    dataset.insert(std::move(seq_elem));
                }
                offset += header_size + seq_bytes_read;
                continue;
            }
            else if (tag == tags::pixel_data) {
                const auto pixel_start = offset + header_size;
                const auto value = data.subspan(pixel_start);
                const auto layout = inspect_encapsulated_pixel_data(value, true, true);
                if (!layout || vr != encoding::vr_type::OB) {
                    return kcenon::pacs::pacs_error<dicom_dataset>(
                        kcenon::pacs::error_codes::invalid_sequence,
                        "Malformed encapsulated Pixel Data item stream");
                }
                auto pixel = dicom_element::from_encapsulated_pixel_data(value.first(layout->encoded_size));
                if (pixel.is_err()) return pixel.error();
                dataset.insert(std::move(pixel.value()));
                offset = pixel_start + layout->encoded_size;
                continue;
            }
            else {
                break;
            }
        }

        // Validate value bounds
        if (length > data.size() - offset - header_size) {
            return kcenon::pacs::pacs_error<dicom_dataset>(
                kcenon::pacs::error_codes::insufficient_data,
                "Truncated Big Endian value");
        }

        // Read value - need to swap bytes for numeric types
        const auto value_data = data.subspan(offset + header_size, length);
        if (vr == encoding::vr_type::SQ) {
            size_t sequence_bytes = 0;
            auto items = parse_sequence_items(value_data, sequence_bytes, true, true);
            if (items.is_err()) return items.error();
            if (sequence_bytes != value_data.size()) {
                return kcenon::pacs::pacs_error<dicom_dataset>(
                    kcenon::pacs::error_codes::invalid_sequence,
                    "Invalid defined-length Big Endian sequence");
            }
            dicom_element sequence{tag, vr};
            for (auto& item : items.value()) sequence.add_sequence_item(std::move(item));
            dataset.insert(std::move(sequence));
            offset += header_size + length;
            continue;
        }
        if (value_data.size() % encoding::vr_endian_value_alignment(vr) != 0) {
            return kcenon::pacs::pacs_error<dicom_dataset>(
                kcenon::pacs::error_codes::invalid_length_encoding,
                "Incomplete binary value in Big Endian dataset");
        }
        auto swapped_data = encoding::swap_vr_value_bytes(vr, value_data);

        dicom_element elem{tag, vr, std::span<const uint8_t>(swapped_data)};
        dataset.insert(std::move(elem));

        offset += header_size + length;
    }

    if (offset < data.size() && data.size() - offset < 8) {
        return kcenon::pacs::pacs_error<dicom_dataset>(
            kcenon::pacs::error_codes::insufficient_data,
            "Truncated Big Endian element header");
    }
    bytes_read = offset;
    return kcenon::pacs::Result<dicom_dataset>::ok(std::move(dataset));
}

auto dicom_file::encode_implicit_vr_le(const dicom_dataset& dataset)
    -> std::vector<uint8_t> {
    size_t estimated = 0;
    for (const auto& [tag, element] : dataset) {
        (void)tag;
        estimated += element.is_sequence() ? 128 : (element.raw_data().size() + 10);
    }
    std::vector<uint8_t> result;
    result.reserve(estimated > 65536 ? estimated : 65536);

    for (const auto& [tag, element] : dataset) {
        // Write tag (4 bytes, little-endian)
        write_uint16_le(result, tag.group());
        write_uint16_le(result, tag.element());

        const auto& raw_data = element.raw_data();

        // Sequence: its items (see encode_explicit_vr_le())
        if (element.is_sequence() && raw_data.empty()) {
            write_sequence(result, element.sequence_items(), false,
                           &encode_implicit_vr_le);
            continue;
        }

        // Write length (4 bytes in Implicit VR)
        write_uint32_le(result, static_cast<uint32_t>(raw_data.size()));

        // Write value
        result.insert(result.end(), raw_data.begin(), raw_data.end());
    }

    return result;
}

auto dicom_file::encode_explicit_vr_be(const dicom_dataset& dataset)
    -> std::vector<uint8_t> {
    size_t estimated = 0;
    for (const auto& [tag, element] : dataset) {
        (void)tag;
        estimated += element.is_sequence() ? 128 : (element.raw_data().size() + 14);
    }
    std::vector<uint8_t> result;
    result.reserve(estimated > 65536 ? estimated : 65536);

    for (const auto& [tag, element] : dataset) {
        // Write tag (4 bytes, big-endian)
        write_uint16_be(result, tag.group());
        write_uint16_be(result, tag.element());

        // Write VR (2 bytes ASCII)
        const auto vr_str = encoding::to_string(element.vr());
        result.push_back(static_cast<uint8_t>(vr_str[0]));
        result.push_back(static_cast<uint8_t>(vr_str[1]));

        const auto& raw_data = element.raw_data();

        // Sequence: 2 reserved bytes and its items (see encode_explicit_vr_le())
        if (element.is_sequence() && raw_data.empty()) {
            result.push_back(0x00);
            result.push_back(0x00);
            write_sequence(result, element.sequence_items(), true,
                           &encode_explicit_vr_be);
            continue;
        }

        const auto length = static_cast<uint32_t>(raw_data.size());

        if (encoding::has_explicit_32bit_length(element.vr())) {
            // 2 reserved bytes + 4 byte length (big-endian)
            result.push_back(0x00);
            result.push_back(0x00);
            write_uint32_be(result, length);
        } else {
            // 2 byte length (big-endian)
            write_uint16_be(result, static_cast<uint16_t>(length));
        }

        auto swapped_data = encoding::swap_vr_value_bytes(element.vr(), raw_data);
        result.insert(result.end(), swapped_data.begin(), swapped_data.end());
    }

    return result;
}

auto dicom_file::decode_dataset(std::span<const uint8_t> data,
                                const encoding::transfer_syntax& ts,
                                size_t& bytes_read)
    -> kcenon::pacs::Result<dicom_dataset> {

    // Route to appropriate decoder based on Transfer Syntax properties
    if (ts.vr_type() == encoding::vr_encoding::implicit) {
        // Implicit VR Little Endian (only implicit is always LE)
        return decode_implicit_vr_le(data, bytes_read);
    }

    if (ts.endianness() == encoding::byte_order::big_endian) {
        // Explicit VR Big Endian
        return decode_explicit_vr_be(data, bytes_read);
    }

    // Explicit VR Little Endian (default and compressed transfer syntaxes)
    // Note: For compressed TS, pixel data is handled specially but
    // other elements are still Explicit VR LE
    return decode_explicit_vr_le(data, bytes_read);
}

auto dicom_file::encode_dataset(const dicom_dataset& dataset,
                                const encoding::transfer_syntax& ts)
    -> std::vector<uint8_t> {

    // Route to appropriate encoder based on Transfer Syntax properties
    if (ts.vr_type() == encoding::vr_encoding::implicit) {
        return encode_implicit_vr_le(dataset);
    }

    if (ts.endianness() == encoding::byte_order::big_endian) {
        return encode_explicit_vr_be(dataset);
    }

    // Explicit VR Little Endian (default and encapsulated transfer syntaxes)
    return encode_explicit_vr_le(dataset, ts.is_encapsulated());
}

auto dicom_file::decode_defined_length_sequence(
    dicom_tag tag, std::span<const uint8_t> value,
    bool explicit_vr, bool big_endian, bool strict, unsigned depth)
    -> kcenon::pacs::Result<dicom_element> {
    size_t seq_bytes_read = 0;
    auto seq_result = parse_sequence_items(value, seq_bytes_read, explicit_vr,
                                           big_endian, false, strict, depth);
    const auto read_u16 = big_endian ? read_uint16_be : read_uint16_le;
    const bool starts_with_item = value.size() >= 4 &&
        read_u16(value.first(2)) == kItemTagGroup &&
        read_u16(value.subspan(2, 2)) == kItemTagElement;
    if (seq_result.is_err() && (strict || starts_with_item)) return seq_result.error();
    if (seq_result.is_err() || seq_bytes_read != value.size()) {
        // Not a sequence of items: keep the value as read
        return dicom_element{tag, encoding::vr_type::SQ, value};
    }

    dicom_element seq_elem{tag, encoding::vr_type::SQ};
    for (auto& item : seq_result.value()) {
        seq_elem.add_sequence_item(std::move(item));
    }
    return seq_elem;
}

auto dicom_file::parse_sequence_items(
    std::span<const uint8_t> data, size_t& bytes_read,
    bool explicit_vr, bool big_endian, bool undefined_length,
    bool strict, unsigned depth)
    -> kcenon::pacs::Result<std::vector<dicom_dataset>> {
    using sequence_result = kcenon::pacs::Result<std::vector<dicom_dataset>>;
    auto invalid = [](const char* message) -> sequence_result {
        return kcenon::pacs::pacs_error<std::vector<dicom_dataset>>(
            kcenon::pacs::error_codes::invalid_sequence, message);
    };
    if (strict && depth > 64) return invalid("UN sequence nesting limit exceeded");
    std::vector<dicom_dataset> items;
    size_t offset = 0;
    auto read_u16 = big_endian ? read_uint16_be : read_uint16_le;
    auto read_u32 = big_endian ? read_uint32_be : read_uint32_le;
    auto decode_item = [explicit_vr, big_endian, strict, depth](
                           std::span<const uint8_t> item_data, size_t& item_bytes_read) {
        return explicit_vr
            ? (big_endian ? decode_explicit_vr_be(item_data, item_bytes_read)
                          : decode_explicit_vr_le(item_data, item_bytes_read))
            : decode_implicit_vr_le(item_data, item_bytes_read, strict, depth + 1);
    };
    while (offset < data.size()) {
        if (data.size() - offset < 8) return invalid("Truncated sequence Item header or delimiter");
        const uint16_t group = read_u16(data.subspan(offset, 2));
        const uint16_t element = read_u16(data.subspan(offset + 2, 2));
        const uint32_t length = read_u32(data.subspan(offset + 4, 4));
        if (group == kItemTagGroup && element == kSequenceDelimitationElement) {
            if (!undefined_length || length != 0) return invalid("Invalid Sequence Delimitation Item");
            bytes_read = offset + 8;
            return items;
        }
        if (group != kItemTagGroup || element != kItemTagElement)
            return invalid("Expected Item tag in sequence");
        offset += 8;
        size_t item_bytes_read = 0;
        if (length == kUndefinedLength) {
            auto item = decode_item(data.subspan(offset), item_bytes_read);
            if (item.is_err()) return item.error();
            if (item_bytes_read > data.size() - offset) return invalid("Invalid sequence Item size");
            offset += item_bytes_read;
            if (data.size() - offset < 8 ||
                read_u16(data.subspan(offset, 2)) != kItemTagGroup ||
                read_u16(data.subspan(offset + 2, 2)) != kItemDelimitationElement ||
                read_u32(data.subspan(offset + 4, 4)) != 0)
                return invalid("Missing or invalid Item Delimitation Item");
            offset += 8;
            items.push_back(std::move(item.value()));
        } else {
            if (length > data.size() - offset) return invalid("Truncated sequence Item value");
            if (strict && length % 2 != 0) return invalid("Odd sequence Item length");
            auto item = decode_item(data.subspan(offset, length), item_bytes_read);
            if (item.is_err()) return item.error();
            if (item_bytes_read != length) return invalid("Incomplete defined-length sequence Item");
            offset += length;
            items.push_back(std::move(item.value()));
        }
    }
    if (undefined_length) return invalid("Missing Sequence Delimitation Item");
    bytes_read = offset;
    return items;
}

// ============================================================================
// Encapsulated Pixel Data
// ============================================================================

auto dicom_file::encapsulate_frames(
    const std::vector<std::vector<uint8_t>>& frames) -> std::vector<uint8_t> {
    // Offset of each fragment's Item Tag from the first fragment's Item Tag
    std::vector<uint32_t> offsets;
    offsets.reserve(frames.size());
    uint64_t position = 0;
    bool offsets_fit = true;
    for (const auto& frame : frames) {
        if (position > std::numeric_limits<uint32_t>::max()) {
            offsets_fit = false;
        }
        offsets.push_back(static_cast<uint32_t>(position));
        position += 8 + frame.size() + (frame.size() % 2);
    }

    std::vector<uint8_t> value;
    value.reserve(static_cast<size_t>(16 + offsets.size() * 4 + position));

    // Basic Offset Table item
    write_uint16_le(value, kItemTagGroup);
    write_uint16_le(value, kItemTagElement);
    if (offsets_fit) {
        write_uint32_le(value, static_cast<uint32_t>(offsets.size() * 4));
        for (const auto offset : offsets) {
            write_uint32_le(value, offset);
        }
    } else {
        write_uint32_le(value, 0);
    }

    // One fragment per frame, padded to even length
    for (const auto& frame : frames) {
        const auto padded_length =
            static_cast<uint32_t>(frame.size() + (frame.size() % 2));
        write_uint16_le(value, kItemTagGroup);
        write_uint16_le(value, kItemTagElement);
        write_uint32_le(value, padded_length);
        value.insert(value.end(), frame.begin(), frame.end());
        if (padded_length != frame.size()) {
            value.push_back(0x00);
        }
    }

    // Sequence Delimitation Item
    write_uint16_le(value, kItemTagGroup);
    write_uint16_le(value, kSequenceDelimitationElement);
    write_uint32_le(value, 0);

    return value;
}

auto dicom_file::encapsulated_frames(std::span<const uint8_t> value,
                                     uint32_t number_of_frames)
    -> kcenon::pacs::Result<std::vector<std::vector<uint8_t>>> {
    using frame_list = std::vector<std::vector<uint8_t>>;

    const auto items_length = encapsulated_items_length(value);
    if (!items_length) {
        return kcenon::pacs::pacs_error<frame_list>(
            kcenon::pacs::error_codes::invalid_sequence,
            "Pixel Data is not a sequence of items (PS3.5 A.4)");
    }
    if (number_of_frames == 0) {
        return kcenon::pacs::pacs_error<frame_list>(
            kcenon::pacs::error_codes::decode_error,
            "Number of Frames is 0");
    }

    // The first item is the Basic Offset Table
    const uint32_t table_length = read_uint32_le(value.subspan(4, 4));
    if (table_length % 4 != 0) {
        return kcenon::pacs::pacs_error<frame_list>(
            kcenon::pacs::error_codes::decode_error,
            "Basic Offset Table length " + std::to_string(table_length) +
                " is not a multiple of 4");
    }
    std::vector<uint32_t> offset_table;
    for (uint32_t i = 0; i < table_length / 4; ++i) {
        offset_table.push_back(read_uint32_le(value.subspan(8 + i * 4, 4)));
    }

    // Fragments, each with the offset of its Item Tag from the first one
    struct fragment {
        size_t offset;
        std::span<const uint8_t> data;
    };
    std::vector<fragment> fragments;
    const size_t first_fragment = 8 + static_cast<size_t>(table_length);
    for (size_t offset = first_fragment; offset < *items_length;) {
        const uint32_t length = read_uint32_le(value.subspan(offset + 4, 4));
        fragments.push_back({offset - first_fragment, value.subspan(offset + 8, length)});
        offset += 8 + length;
    }
    if (fragments.empty()) {
        return kcenon::pacs::pacs_error<frame_list>(
            kcenon::pacs::error_codes::decode_error,
            "Pixel Data has no fragments");
    }

    // Index of the first fragment of each frame
    std::vector<size_t> frame_starts;
    if (!offset_table.empty()) {
        if (offset_table.size() != number_of_frames) {
            return kcenon::pacs::pacs_error<frame_list>(
                kcenon::pacs::error_codes::decode_error,
                "Basic Offset Table has " + std::to_string(offset_table.size()) +
                    " entries for " + std::to_string(number_of_frames) + " frames");
        }
        for (const auto frame_offset : offset_table) {
            const auto it = std::find_if(
                fragments.begin(), fragments.end(),
                [frame_offset](const fragment& f) { return f.offset == frame_offset; });
            const auto index = static_cast<size_t>(it - fragments.begin());
            if (it == fragments.end() ||
                (frame_starts.empty() ? index != 0 : index <= frame_starts.back())) {
                return kcenon::pacs::pacs_error<frame_list>(
                    kcenon::pacs::error_codes::decode_error,
                    "Basic Offset Table entry " + std::to_string(frame_offset) +
                        " does not start a frame");
            }
            frame_starts.push_back(index);
        }
    } else if (number_of_frames == 1) {
        frame_starts.push_back(0);
    } else if (fragments.size() == number_of_frames) {
        for (size_t i = 0; i < fragments.size(); ++i) {
            frame_starts.push_back(i);
        }
    } else {
        for (size_t i = 0; i < fragments.size(); ++i) {
            if (starts_codestream(fragments[i].data)) {
                frame_starts.push_back(i);
            }
        }
        if (frame_starts.size() != number_of_frames || frame_starts.front() != 0) {
            return kcenon::pacs::pacs_error<frame_list>(
                kcenon::pacs::error_codes::decode_error,
                "Cannot assign " + std::to_string(fragments.size()) +
                    " fragments to " + std::to_string(number_of_frames) +
                    " frames without a Basic Offset Table");
        }
    }

    frame_list frames;
    frames.reserve(frame_starts.size());
    for (size_t i = 0; i < frame_starts.size(); ++i) {
        const size_t end =
            (i + 1 < frame_starts.size()) ? frame_starts[i + 1] : fragments.size();
        std::vector<uint8_t> frame;
        for (size_t f = frame_starts[i]; f < end; ++f) {
            frame.insert(frame.end(), fragments[f].data.begin(), fragments[f].data.end());
        }
        frames.push_back(std::move(frame));
    }

    return kcenon::pacs::Result<frame_list>::ok(std::move(frames));
}

}  // namespace kcenon::pacs::core
