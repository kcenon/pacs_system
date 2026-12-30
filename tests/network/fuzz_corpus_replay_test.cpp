// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

#include <catch2/catch_test_macros.hpp>

#include <kcenon/pacs/core/dicom_file.h>
#include <kcenon/pacs/encoding/compression/rle_codec.h>
#include <kcenon/pacs/encoding/explicit_vr_codec.h>
#include <kcenon/pacs/encoding/implicit_vr_codec.h>
#include <kcenon/pacs/encoding/transfer_syntax.h>
#include <kcenon/pacs/network/dimse/dimse_message.h>
#include <kcenon/pacs/network/pdu_decoder.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace {

[[nodiscard]] auto find_seed_corpus_dir() -> std::filesystem::path {
#ifdef PACS_FUZZ_SEED_CORPUS_DIR
    std::filesystem::path configured{PACS_FUZZ_SEED_CORPUS_DIR};
    if (std::filesystem::is_directory(configured)) {
        return configured;
    }
#endif
    for (const auto& candidate : {
             std::filesystem::path{"fuzz/seed_corpus"},
             std::filesystem::path{"../fuzz/seed_corpus"},
             std::filesystem::path{"../../fuzz/seed_corpus"},
         }) {
        if (std::filesystem::is_directory(candidate)) {
            return candidate;
        }
    }
    return {};
}

[[nodiscard]] auto read_bytes(const std::filesystem::path& path)
    -> std::vector<uint8_t> {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.good());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void replay_dicom_file_target(std::span<const uint8_t> data) {
    auto result = kcenon::pacs::core::dicom_file::from_bytes(data);
    if (result.is_ok()) {
        auto& file = result.value();
        (void)file.dataset();
        (void)file.transfer_syntax();
        (void)file.meta_information();
    }
}

void replay_implicit_vr_target(std::span<const uint8_t> data) {
    auto result = kcenon::pacs::encoding::implicit_vr_codec::decode(data);
    if (result.is_ok()) {
        const auto& dataset = result.value();
        (void)dataset.size();
        for (const auto& [tag, element] : dataset) {
            (void)tag;
            (void)element.vr();
            (void)element.length();
        }
    }
}

void replay_explicit_vr_target(std::span<const uint8_t> data) {
    auto result = kcenon::pacs::encoding::explicit_vr_codec::decode(data);
    if (result.is_ok()) {
        const auto& dataset = result.value();
        (void)dataset.size();
        for (const auto& [tag, element] : dataset) {
            (void)tag;
            (void)element.vr();
            (void)element.length();
        }
    }
}

void replay_pdu_decoder_target(std::span<const uint8_t> data) {
    auto result = kcenon::pacs::network::pdu_decoder::decode(data);
    if (result.is_ok()) {
        std::visit([](const auto& pdu_val) { (void)pdu_val; }, result.value());
    }
    (void)kcenon::pacs::network::pdu_decoder::pdu_length(data);
    (void)kcenon::pacs::network::pdu_decoder::peek_pdu_type(data);
}

void replay_rle_codec_target(std::span<const uint8_t> data) {
    using namespace kcenon::pacs::encoding::compression;
    image_params params;
    params.width = 8;
    params.height = 8;
    params.bits_allocated = 8;
    params.bits_stored = 8;
    params.high_bit = 7;
    params.samples_per_pixel = 1;
    params.planar_configuration = 0;
    params.pixel_representation = 0;
    params.photometric = photometric_interpretation::monochrome2;
    params.number_of_frames = 1;

    rle_codec codec;
    auto result = codec.decode(data, params);
    if (result.is_ok()) {
        const auto& output = result.value();
        (void)output.data.size();
        (void)output.output_params.width;
    }
}

void replay_dimse_message_target(std::span<const uint8_t> data) {
    using namespace kcenon::pacs::encoding;
    using namespace kcenon::pacs::network::dimse;

    if (data.size() < 2) {
        auto res = dimse_message::decode(
            data, {}, transfer_syntax::implicit_vr_little_endian);
        (void)res;
        return;
    }

    const bool use_explicit = (data[0] & 0x01) != 0;
    const size_t payload_size = data.size() - 1;
    const size_t cmd_len =
        (static_cast<size_t>(data[0] >> 1) * payload_size) / 127;

    const std::span<const uint8_t> command_data(data.data() + 1, cmd_len);
    const std::span<const uint8_t> dataset_data(data.data() + 1 + cmd_len,
                                                payload_size - cmd_len);
    const auto& ts = use_explicit
                         ? transfer_syntax::explicit_vr_little_endian
                         : transfer_syntax::implicit_vr_little_endian;

    auto result = dimse_message::decode(command_data, dataset_data, ts);
    if (result.is_ok()) {
        const auto& msg = result.value();
        (void)msg.command();
        (void)msg.message_id();
        (void)msg.has_dataset();
    }
}

}  // namespace

TEST_CASE("fuzz seed corpus replays safely across all parser entrypoints",
          "[network][fuzz][corpus]") {
    const auto corpus_dir = find_seed_corpus_dir();
    REQUIRE_FALSE(corpus_dir.empty());

    std::vector<std::filesystem::path> seed_files;
    for (const auto& entry : std::filesystem::directory_iterator(corpus_dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".bin") {
            seed_files.push_back(entry.path());
        }
    }
    std::sort(seed_files.begin(), seed_files.end());
    REQUIRE(seed_files.size() >= 16);

    std::unordered_map<std::string, std::vector<uint8_t>> seeds;
    for (const auto& path : seed_files) {
        auto bytes = read_bytes(path);
        replay_dicom_file_target(bytes);
        replay_implicit_vr_target(bytes);
        replay_explicit_vr_target(bytes);
        replay_pdu_decoder_target(bytes);
        replay_rle_codec_target(bytes);
        replay_dimse_message_target(bytes);
        seeds.emplace(path.filename().string(), std::move(bytes));
    }

    // Verify expected behavior on positive and negative canonical seeds.
    REQUIRE(seeds.contains("dicom_file_minimal.bin"));
    CHECK(kcenon::pacs::core::dicom_file::from_bytes(seeds["dicom_file_minimal.bin"])
              .is_err());

    REQUIRE(seeds.contains("explicit_vr_element.bin"));
    CHECK(kcenon::pacs::encoding::explicit_vr_codec::decode(
              seeds["explicit_vr_element.bin"])
              .is_ok());

    REQUIRE(seeds.contains("implicit_vr_element.bin"));
    CHECK(kcenon::pacs::encoding::implicit_vr_codec::decode(
              seeds["implicit_vr_element.bin"])
              .is_ok());

    REQUIRE(seeds.contains("pdu_associate_rq.bin"));
    CHECK(kcenon::pacs::network::pdu_decoder::decode(
              seeds["pdu_associate_rq.bin"])
              .is_ok());

    REQUIRE(seeds.contains("pdu_assoc_rq_zero_pc_item.bin"));
    CHECK(kcenon::pacs::network::pdu_decoder::decode(
              seeds["pdu_assoc_rq_zero_pc_item.bin"])
              .is_err());

    REQUIRE(seeds.contains("empty.bin"));
    CHECK(kcenon::pacs::core::dicom_file::from_bytes(seeds["empty.bin"]).is_err());
    CHECK(kcenon::pacs::network::pdu_decoder::decode(seeds["empty.bin"]).is_err());
}
