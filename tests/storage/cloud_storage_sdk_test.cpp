// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file cloud_storage_sdk_test.cpp
 * @brief Live emulator integration tests for s3_storage and azure_blob_storage
 *        using real AWS SDK and Azure SDK builds (PACS_USE_MOCK_* = OFF).
 */

#if !defined(PACS_WITH_AWS_SDK) && !defined(PACS_WITH_AZURE_SDK)
#error "cloud_storage_sdk_tests requires PACS_WITH_AWS_SDK or PACS_WITH_AZURE_SDK"
#endif

#if defined(PACS_USE_MOCK_S3)
#error "cloud_storage_sdk_tests must not compile with PACS_USE_MOCK_S3"
#endif

#if defined(PACS_USE_MOCK_AZURE)
#error "cloud_storage_sdk_tests must not compile with PACS_USE_MOCK_AZURE"
#endif

#include <kcenon/pacs/core/dicom_element.h>
#include <kcenon/pacs/core/dicom_file.h>
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/encoding/transfer_syntax.h>
#include <kcenon/pacs/encoding/vr_type.h>
#include <kcenon/pacs/storage/azure_blob_storage.h>
#include <kcenon/pacs/storage/s3_storage.h>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace kcenon::pacs;

auto getenv_or(const char *name, const char *fallback = "") -> std::string {
  if (const char *value = std::getenv(name); value != nullptr) {
    return value;
  }
  return fallback;
}

auto compute_sha256_hex(const std::vector<std::uint8_t> &input) -> std::string {
  static constexpr std::array<std::uint32_t, 64> kRoundConstants{
      0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
      0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
      0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
      0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
      0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
      0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
      0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
      0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
      0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
      0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
      0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
      0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
      0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

  auto rotr = [](std::uint32_t value, unsigned bits) -> std::uint32_t {
    return (value >> bits) | (value << (32U - bits));
  };

  std::array<std::uint32_t, 8> state{
      0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
      0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};

  std::vector<std::uint8_t> padded = input;
  const std::uint64_t bit_len = static_cast<std::uint64_t>(input.size()) * 8ULL;
  padded.push_back(0x80U);
  while ((padded.size() % 64U) != 56U) {
    padded.push_back(0x00U);
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    padded.push_back(static_cast<std::uint8_t>((bit_len >> shift) & 0xFFU));
  }

  for (std::size_t chunk = 0; chunk < padded.size(); chunk += 64U) {
    std::array<std::uint32_t, 64> w{};
    for (std::size_t i = 0; i < 16U; ++i) {
      const std::size_t base = chunk + i * 4U;
      w[i] = (static_cast<std::uint32_t>(padded[base]) << 24) |
             (static_cast<std::uint32_t>(padded[base + 1]) << 16) |
             (static_cast<std::uint32_t>(padded[base + 2]) << 8) |
             static_cast<std::uint32_t>(padded[base + 3]);
    }
    for (std::size_t i = 16U; i < 64U; ++i) {
      const std::uint32_t s0 =
          rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const std::uint32_t s1 =
          rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    auto a = state[0];
    auto b = state[1];
    auto c = state[2];
    auto d = state[3];
    auto e = state[4];
    auto f = state[5];
    auto g = state[6];
    auto h = state[7];

    for (std::size_t i = 0; i < 64U; ++i) {
      const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const std::uint32_t ch = (e & f) ^ ((~e) & g);
      const std::uint32_t temp1 = h + s1 + ch + kRoundConstants[i] + w[i];
      const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = s0 + maj;

      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }

  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (std::uint32_t word : state) {
    oss << std::setw(8) << word;
  }
  return oss.str();
}

void record_manifest(const std::string &backend, const std::string &key,
                     const std::string &sop_uid, std::size_t size_bytes,
                     const std::string &sha256, bool expected_present) {
  const std::string manifest_path = getenv_or("PACS_CLOUD_MANIFEST_PATH");
  if (manifest_path.empty()) {
    return;
  }

  static std::mutex manifest_mutex;
  std::lock_guard<std::mutex> lock(manifest_mutex);
  std::ofstream out(manifest_path, std::ios::app);
  REQUIRE(out.is_open());
  out << "{\"backend\":\"" << backend << "\",\"key\":\"" << key
      << "\",\"sop_uid\":\"" << sop_uid << "\",\"size_bytes\":" << size_bytes
      << ",\"sha256\":\"" << sha256 << "\",\"expected_present\":"
      << (expected_present ? "true" : "false") << "}\n";
}

auto make_dataset(const std::string &study_uid, const std::string &series_uid,
                  const std::string &sop_uid, const std::string &patient_id,
                  const std::string &patient_name,
                  std::size_t pixel_payload_bytes = 0) -> core::dicom_dataset {
  core::dicom_dataset ds;
  ds.set_string(core::tags::study_instance_uid, encoding::vr_type::UI,
                study_uid);
  ds.set_string(core::tags::series_instance_uid, encoding::vr_type::UI,
                series_uid);
  ds.set_string(core::tags::sop_instance_uid, encoding::vr_type::UI, sop_uid);
  ds.set_string(core::tags::sop_class_uid, encoding::vr_type::UI,
                "1.2.840.10008.5.1.4.1.1.2");
  ds.set_string(core::tags::patient_id, encoding::vr_type::LO, patient_id);
  ds.set_string(core::tags::patient_name, encoding::vr_type::PN, patient_name);
  ds.set_string(core::tags::modality, encoding::vr_type::CS, "CT");

  if (pixel_payload_bytes > 0) {
    // Ensure even byte length per DICOM Explicit VR OB rules.
    const std::size_t even_size =
        pixel_payload_bytes + (pixel_payload_bytes % 2U);
    std::vector<std::uint8_t> pixels(even_size);
    for (std::size_t i = 0; i < even_size; ++i) {
      pixels[i] = static_cast<std::uint8_t>((i * 131U + 17U) & 0xFFU);
    }
    ds.insert(core::dicom_element(core::tags::pixel_data,
                                  encoding::vr_type::OB, std::move(pixels)));
  }

  return ds;
}

auto expected_serialized_bytes(const core::dicom_dataset &ds)
    -> std::vector<std::uint8_t> {
  auto file = core::dicom_file::create(
      ds, encoding::transfer_syntax::explicit_vr_little_endian);
  auto bytes = file.to_bytes();
  REQUIRE(!bytes.empty());
  return bytes;
}

#if defined(PACS_WITH_AWS_SDK)
auto make_s3_config() -> storage::cloud_storage_config {
  storage::cloud_storage_config config;
  config.bucket_name = getenv_or("PACS_S3_BUCKET", "pacs-cloud-sdk-bucket");
  config.region = getenv_or("PACS_S3_REGION", "us-east-1");
  config.access_key_id = getenv_or("PACS_S3_ACCESS_KEY", "pacsaccesskey");
  config.secret_access_key = getenv_or("PACS_S3_SECRET_KEY", "pacssecretkey");
  config.endpoint_url = getenv_or("PACS_S3_ENDPOINT", "http://127.0.0.1:17070");
  config.connect_timeout_ms = 3000;
  config.request_timeout_ms = 30000;
  return config;
}
#endif

#if defined(PACS_WITH_AZURE_SDK)
auto make_azure_config() -> storage::azure_storage_config {
  storage::azure_storage_config config;
  config.container_name =
      getenv_or("PACS_AZURE_CONTAINER", "pacs-cloud-sdk-container");
  config.connection_string = getenv_or(
      "PACS_AZURE_CONNECTION_STRING",
      "DefaultEndpointsProtocol=http;AccountName=devstoreaccount1;"
      "AccountKey=Eby8vdM02xNOcqFlqUwJPLlmEtlCDXJ1OUzFT50uSRZ6IFsuFq2UVErCz4I"
      "6tq/K1SZFPTOtr/KBHBeksoGMGw==;");
  config.endpoint_url =
      getenv_or("PACS_AZURE_ENDPOINT", "http://127.0.0.1:10000/devstoreaccount1");
  config.max_retries = 1;
  config.retry_delay_ms = 100;
  config.connect_timeout_ms = 3000;
  config.request_timeout_ms = 30000;
  return config;
}
#endif

} // namespace

#if defined(PACS_WITH_AWS_SDK)

TEST_CASE("s3_storage real SDK: unreachable endpoint fails without mock fallback",
          "[cloud-sdk][s3][negative]") {
  auto config = make_s3_config();
  config.endpoint_url = "http://127.0.0.1:1";
  config.connect_timeout_ms = 1000;
  config.request_timeout_ms = 2000;

  storage::s3_storage s3{config};
  const auto ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.100",
                               "1.2.826.0.1.3680043.10.543.1324.100.1",
                               "1.2.826.0.1.3680043.10.543.1324.100.1.1",
                               "NEG001", "UNREACHABLE^S3");

  const auto res = s3.store(ds);
  REQUIRE(res.is_err());
  CHECK_FALSE(s3.exists("1.2.826.0.1.3680043.10.543.1324.100.1.1"));
}

TEST_CASE("s3_storage real SDK: invalid credentials and missing bucket fail",
          "[cloud-sdk][s3][negative]") {
  const auto ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.101",
                               "1.2.826.0.1.3680043.10.543.1324.101.1",
                               "1.2.826.0.1.3680043.10.543.1324.101.1.1",
                               "NEG002", "AUTHFAIL^S3");

  SECTION("wrong secret key rejected") {
    auto config = make_s3_config();
    config.secret_access_key = "wrong-secret-key-1324";
    storage::s3_storage s3{config};

    const auto res = s3.store(ds);
    REQUIRE(res.is_err());
  }

  SECTION("nonexistent bucket rejected") {
    auto config = make_s3_config();
    config.bucket_name = "pacs-does-not-exist-1324";
    storage::s3_storage s3{config};

    const auto res = s3.store(ds);
    REQUIRE(res.is_err());
  }
}

TEST_CASE("s3_storage real SDK: store, retrieve, find, remove, and rebuild_index",
          "[cloud-sdk][s3][positive]") {
  const auto config = make_s3_config();
  storage::s3_storage s3{config};
  REQUIRE(s3.is_connected());

  const std::string keep_sop = "1.2.826.0.1.3680043.10.543.1324.1.1.1";
  const std::string drop_sop = "1.2.826.0.1.3680043.10.543.1324.1.1.2";

  const auto keep_ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.1",
                                    "1.2.826.0.1.3680043.10.543.1324.1.1",
                                    keep_sop, "CLOUDS3_01", "S3^KEEP");
  const auto drop_ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.1",
                                    "1.2.826.0.1.3680043.10.543.1324.1.2",
                                    drop_sop, "CLOUDS3_02", "S3^DROP");

  const auto keep_bytes = expected_serialized_bytes(keep_ds);
  const auto keep_sha = compute_sha256_hex(keep_bytes);

  REQUIRE(s3.store(keep_ds).is_ok());
  REQUIRE(s3.store(drop_ds).is_ok());
  REQUIRE(s3.exists(keep_sop));
  REQUIRE(s3.exists(drop_sop));

  const auto retrieved = s3.retrieve_file(keep_sop);
  REQUIRE(retrieved.is_ok());
  CHECK(retrieved.value().dataset().get_string(core::tags::patient_id) ==
        "CLOUDS3_01");
  CHECK(retrieved.value().to_bytes() == keep_bytes);

  core::dicom_dataset query;
  query.set_string(core::tags::patient_id, encoding::vr_type::LO, "CLOUDS3_01");
  const auto matches = s3.find(query);
  REQUIRE(matches.is_ok());
  REQUIRE(matches.value().size() == 1);
  CHECK(matches.value()[0].get_string(core::tags::sop_instance_uid) == keep_sop);

  const std::string drop_key = s3.get_object_key(drop_sop);
  REQUIRE(!drop_key.empty());
  REQUIRE(s3.remove(drop_sop).is_ok());
  CHECK_FALSE(s3.exists(drop_sop));
  CHECK(s3.retrieve(drop_sop).is_err());

  storage::s3_storage rebuilt{config};
  CHECK_FALSE(rebuilt.exists(keep_sop));
  REQUIRE(rebuilt.rebuild_index().is_ok());
  CHECK(rebuilt.exists(keep_sop));
  CHECK_FALSE(rebuilt.exists(drop_sop));

  const std::string seed_sop = getenv_or("PACS_S3_SEED_SOP_UID");
  if (!seed_sop.empty()) {
    CHECK(rebuilt.exists(seed_sop));
    const auto seed_res = rebuilt.retrieve(seed_sop);
    REQUIRE(seed_res.is_ok());
    CHECK(seed_res.value().get_string(core::tags::patient_id) ==
          getenv_or("PACS_S3_SEED_PATIENT_ID", "SEED_S3"));
  }

  record_manifest("s3", s3.get_object_key(keep_sop), keep_sop,
                  keep_bytes.size(), keep_sha, true);
  record_manifest("s3", drop_key, drop_sop, 0, "", false);
}

TEST_CASE("s3_storage real SDK: multipart upload (>5 MiB), progress, and cancellation",
          "[cloud-sdk][s3][multipart]") {
  auto config = make_s3_config();
  constexpr std::size_t kPartSize = 5ULL * 1024ULL * 1024ULL;
  constexpr std::size_t kPixelBytes = (5ULL * 1024ULL * 1024ULL) + (512ULL * 1024ULL);
  config.multipart_threshold = kPartSize;
  config.part_size = kPartSize;

  storage::s3_storage s3{config};

  const std::string mp_sop = "1.2.826.0.1.3680043.10.543.1324.2.1.1";
  const auto mp_ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.2",
                                  "1.2.826.0.1.3680043.10.543.1324.2.1",
                                  mp_sop, "CLOUDS3_MP", "S3^MULTIPART",
                                  kPixelBytes);
  const auto mp_bytes = expected_serialized_bytes(mp_ds);
  const auto mp_sha = compute_sha256_hex(mp_bytes);

  std::vector<std::size_t> progress_bytes;
  auto store_res = s3.store_with_progress(
      mp_ds, [&](std::size_t transferred, std::size_t total) -> bool {
        CHECK(total == mp_bytes.size());
        progress_bytes.push_back(transferred);
        return true;
      });
  REQUIRE(store_res.is_ok());
  REQUIRE(progress_bytes.size() >= 3);
  CHECK(progress_bytes.front() == 0);
  CHECK(progress_bytes.back() == mp_bytes.size());

  const auto retrieved = s3.retrieve_file(mp_sop);
  REQUIRE(retrieved.is_ok());
  CHECK(retrieved.value().to_bytes() == mp_bytes);

  record_manifest("s3", s3.get_object_key(mp_sop), mp_sop, mp_bytes.size(),
                  mp_sha, true);

  const std::string cancel_sop = "1.2.826.0.1.3680043.10.543.1324.2.2.1";
  const auto cancel_ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.2",
                                      "1.2.826.0.1.3680043.10.543.1324.2.2",
                                      cancel_sop, "CLOUDS3_CAN", "S3^CANCEL",
                                      kPixelBytes);

  std::atomic<int> calls{0};
  const auto cancel_res = s3.store_with_progress(
      cancel_ds, [&](std::size_t transferred, std::size_t /*total*/) -> bool {
        const int n = ++calls;
        return transferred == 0 && n == 1;
      });
  REQUIRE(cancel_res.is_err());
  CHECK_FALSE(s3.exists(cancel_sop));

  const std::string cancel_key =
      "1.2.826.0.1.3680043.10.543.1324.2/"
      "1.2.826.0.1.3680043.10.543.1324.2.2/" +
      cancel_sop + ".dcm";
  record_manifest("s3", cancel_key, cancel_sop, 0, "", false);
}

TEST_CASE("s3_storage real SDK: verify_integrity detects out-of-band removal",
          "[cloud-sdk][s3][integrity]") {
  const auto config = make_s3_config();
  storage::s3_storage writer{config};
  storage::s3_storage external{config};

  const std::string integrity_sop = "1.2.826.0.1.3680043.10.543.1324.3.1.1";
  const auto ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.3",
                               "1.2.826.0.1.3680043.10.543.1324.3.1",
                               integrity_sop, "CLOUDS3_INT", "S3^INTEGRITY");

  REQUIRE(writer.store(ds).is_ok());
  const std::string obj_key = writer.get_object_key(integrity_sop);
  REQUIRE(!obj_key.empty());
  REQUIRE(writer.verify_integrity().is_ok());

  REQUIRE(external.rebuild_index().is_ok());
  REQUIRE(external.remove(integrity_sop).is_ok());

  const auto integrity_res = writer.verify_integrity();
  REQUIRE(integrity_res.is_err());

  record_manifest("s3", obj_key, integrity_sop, 0, "", false);
}

#endif // PACS_WITH_AWS_SDK

#if defined(PACS_WITH_AZURE_SDK)

TEST_CASE("azure_blob_storage real SDK: unreachable endpoint fails without mock fallback",
          "[cloud-sdk][azure][negative]") {
  auto config = make_azure_config();
  config.endpoint_url = "http://127.0.0.1:1/devstoreaccount1";
  config.max_retries = 0;
  config.retry_delay_ms = 50;

  storage::azure_blob_storage azure{config};
  const auto ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.200",
                               "1.2.826.0.1.3680043.10.543.1324.200.1",
                               "1.2.826.0.1.3680043.10.543.1324.200.1.1",
                               "NEG201", "UNREACHABLE^AZURE");

  const auto res = azure.store(ds);
  REQUIRE(res.is_err());
  CHECK_FALSE(azure.exists("1.2.826.0.1.3680043.10.543.1324.200.1.1"));
}

TEST_CASE("azure_blob_storage real SDK: invalid credentials and missing container fail",
          "[cloud-sdk][azure][negative]") {
  const auto ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.201",
                               "1.2.826.0.1.3680043.10.543.1324.201.1",
                               "1.2.826.0.1.3680043.10.543.1324.201.1.1",
                               "NEG202", "AUTHFAIL^AZURE");

  SECTION("wrong account key rejected") {
    auto config = make_azure_config();
    config.connection_string =
        "DefaultEndpointsProtocol=http;AccountName=devstoreaccount1;"
        "AccountKey=AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
        "AAAAAAAAAAAAAAAAAAAAAAAAA==";
    storage::azure_blob_storage azure{config};

    const auto res = azure.store(ds);
    REQUIRE(res.is_err());
  }

  SECTION("nonexistent container rejected") {
    auto config = make_azure_config();
    config.container_name = "pacs-does-not-exist-1324";
    storage::azure_blob_storage azure{config};

    const auto res = azure.store(ds);
    REQUIRE(res.is_err());
  }
}

TEST_CASE("azure_blob_storage real SDK: store, retrieve, find, tier, remove, and rebuild_index",
          "[cloud-sdk][azure][positive]") {
  const auto config = make_azure_config();
  storage::azure_blob_storage azure{config};
  REQUIRE(azure.is_connected());

  const std::string keep_sop = "1.2.826.0.1.3680043.10.543.1324.11.1.1";
  const std::string drop_sop = "1.2.826.0.1.3680043.10.543.1324.11.1.2";

  const auto keep_ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.11",
                                    "1.2.826.0.1.3680043.10.543.1324.11.1",
                                    keep_sop, "CLOUDAZ_01", "AZURE^KEEP");
  const auto drop_ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.11",
                                    "1.2.826.0.1.3680043.10.543.1324.11.2",
                                    drop_sop, "CLOUDAZ_02", "AZURE^DROP");

  const auto keep_bytes = expected_serialized_bytes(keep_ds);
  const auto keep_sha = compute_sha256_hex(keep_bytes);

  REQUIRE(azure.store(keep_ds).is_ok());
  REQUIRE(azure.store(drop_ds).is_ok());
  REQUIRE(azure.exists(keep_sop));
  REQUIRE(azure.exists(drop_sop));

  const auto retrieved = azure.retrieve_file(keep_sop);
  REQUIRE(retrieved.is_ok());
  CHECK(retrieved.value().dataset().get_string(core::tags::patient_id) ==
        "CLOUDAZ_01");
  CHECK(retrieved.value().to_bytes() == keep_bytes);

  REQUIRE(azure.set_access_tier(keep_sop, "Cool").is_ok());
  REQUIRE(azure.set_access_tier(keep_sop, "Hot").is_ok());

  core::dicom_dataset query;
  query.set_string(core::tags::patient_id, encoding::vr_type::LO, "CLOUDAZ_01");
  const auto matches = azure.find(query);
  REQUIRE(matches.is_ok());
  REQUIRE(matches.value().size() == 1);
  CHECK(matches.value()[0].get_string(core::tags::sop_instance_uid) == keep_sop);

  const std::string drop_key = azure.get_blob_name(drop_sop);
  REQUIRE(!drop_key.empty());
  REQUIRE(azure.remove(drop_sop).is_ok());
  CHECK_FALSE(azure.exists(drop_sop));
  CHECK(azure.retrieve(drop_sop).is_err());

  storage::azure_blob_storage rebuilt{config};
  CHECK_FALSE(rebuilt.exists(keep_sop));
  REQUIRE(rebuilt.rebuild_index().is_ok());
  CHECK(rebuilt.exists(keep_sop));
  CHECK_FALSE(rebuilt.exists(drop_sop));

  const std::string seed_sop = getenv_or("PACS_AZURE_SEED_SOP_UID");
  if (!seed_sop.empty()) {
    CHECK(rebuilt.exists(seed_sop));
    const auto seed_res = rebuilt.retrieve(seed_sop);
    REQUIRE(seed_res.is_ok());
    CHECK(seed_res.value().get_string(core::tags::patient_id) ==
          getenv_or("PACS_AZURE_SEED_PATIENT_ID", "SEED_AZ"));
  }

  record_manifest("azure", azure.get_blob_name(keep_sop), keep_sop,
                  keep_bytes.size(), keep_sha, true);
  record_manifest("azure", drop_key, drop_sop, 0, "", false);
}

TEST_CASE("azure_blob_storage real SDK: block blob staged upload, progress, and cancellation",
          "[cloud-sdk][azure][block]") {
  auto config = make_azure_config();
  constexpr std::size_t kBlockSize = 64ULL * 1024ULL;
  constexpr std::size_t kPixelBytes = 300ULL * 1024ULL;
  config.block_upload_threshold = kBlockSize;
  config.block_size = kBlockSize;

  storage::azure_blob_storage azure{config};

  const std::string block_sop = "1.2.826.0.1.3680043.10.543.1324.12.1.1";
  const auto block_ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.12",
                                     "1.2.826.0.1.3680043.10.543.1324.12.1",
                                     block_sop, "CLOUDAZ_BLK", "AZURE^BLOCKS",
                                     kPixelBytes);
  const auto block_bytes = expected_serialized_bytes(block_ds);
  const auto block_sha = compute_sha256_hex(block_bytes);

  std::vector<std::size_t> progress_bytes;
  auto store_res = azure.store_with_progress(
      block_ds, [&](std::size_t transferred, std::size_t total) -> bool {
        CHECK(total == block_bytes.size());
        progress_bytes.push_back(transferred);
        return true;
      });
  REQUIRE(store_res.is_ok());
  REQUIRE(progress_bytes.size() >= 6);
  CHECK(progress_bytes.front() == 0);
  CHECK(progress_bytes.back() == block_bytes.size());

  const auto retrieved = azure.retrieve_file(block_sop);
  REQUIRE(retrieved.is_ok());
  CHECK(retrieved.value().to_bytes() == block_bytes);

  record_manifest("azure", azure.get_blob_name(block_sop), block_sop,
                  block_bytes.size(), block_sha, true);

  const std::string cancel_sop = "1.2.826.0.1.3680043.10.543.1324.12.2.1";
  const auto cancel_ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.12",
                                      "1.2.826.0.1.3680043.10.543.1324.12.2",
                                      cancel_sop, "CLOUDAZ_CAN", "AZURE^CANCEL",
                                      kPixelBytes);

  std::atomic<int> calls{0};
  const auto cancel_res = azure.store_with_progress(
      cancel_ds, [&](std::size_t transferred, std::size_t /*total*/) -> bool {
        const int n = ++calls;
        return transferred == 0 && n == 1;
      });
  REQUIRE(cancel_res.is_err());
  CHECK_FALSE(azure.exists(cancel_sop));

  const std::string cancel_key =
      "1.2.826.0.1.3680043.10.543.1324.12/"
      "1.2.826.0.1.3680043.10.543.1324.12.2/" +
      cancel_sop + ".dcm";
  record_manifest("azure", cancel_key, cancel_sop, 0, "", false);
}

TEST_CASE("azure_blob_storage real SDK: verify_integrity detects out-of-band removal",
          "[cloud-sdk][azure][integrity]") {
  const auto config = make_azure_config();
  storage::azure_blob_storage writer{config};
  storage::azure_blob_storage external{config};

  const std::string integrity_sop = "1.2.826.0.1.3680043.10.543.1324.13.1.1";
  const auto ds = make_dataset("1.2.826.0.1.3680043.10.543.1324.13",
                               "1.2.826.0.1.3680043.10.543.1324.13.1",
                               integrity_sop, "CLOUDAZ_INT",
                               "AZURE^INTEGRITY");

  REQUIRE(writer.store(ds).is_ok());
  const std::string blob_key = writer.get_blob_name(integrity_sop);
  REQUIRE(!blob_key.empty());
  REQUIRE(writer.verify_integrity().is_ok());

  REQUIRE(external.rebuild_index().is_ok());
  REQUIRE(external.remove(integrity_sop).is_ok());

  const auto integrity_res = writer.verify_integrity();
  REQUIRE(integrity_res.is_err());

  record_manifest("azure", blob_key, integrity_sop, 0, "", false);
}

#endif // PACS_WITH_AZURE_SDK
