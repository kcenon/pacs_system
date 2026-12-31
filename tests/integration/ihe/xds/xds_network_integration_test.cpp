// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file xds_network_integration_test.cpp
 * @brief Live network + mTLS integration tests for IHE XDS.b actors and ATNA
 *        RFC 5425 TLS syslog emission (Issue #1325).
 *
 * Unlike the in-process mock suites (`xds_gazelle_roundtrip_test.cpp` and
 * `xds_atna_integration_test.cpp`), this binary uses ONLY public PACS headers
 * and performs real HTTPS/mTLS requests over libcurl plus real RFC 5425 TLS
 * syslog audit delivery to external peer processes started by
 * `validation/dcmtk/tests/ihe_xds_probe.py` or Docker Compose.
 *
 * Required environment variables:
 *   PACS_IHE_XDS_BASE_URL   Base HTTPS URL of the external XDS peer
 *   PACS_IHE_ATNA_HOST      Hostname/IP of the external ATNA TLS syslog peer
 *   PACS_IHE_ATNA_PORT      TCP TLS port of the external ATNA syslog peer
 *   PACS_IHE_REPO_UID       Repository Unique ID held by the external peer
 *   PACS_IHE_SOURCE_OID     Local Document Source OID for ATNA/XDS attribution
 *   PACS_IHE_CERT_DIR       Directory containing ca.crt, client.crt/.key,
 *                           signer.crt/.key, other-ca.crt,
 *                           untrusted-client.crt/.key
 *   PACS_IHE_FIXTURE_FILES  Semicolon-separated paths to synthetic DICOM files
 *   PACS_IHE_MANIFEST_OUT   Path where the executed case manifest JSON is saved
 */

#include <kcenon/pacs/core/dicom_dataset.h>
#include <kcenon/pacs/core/dicom_file.h>
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/encoding/transfer_syntax.h>
#include <kcenon/pacs/ihe/xds/document_consumer.h>
#include <kcenon/pacs/ihe/xds/document_source.h>
#include <kcenon/pacs/ihe/xds/errors.h>
#include <kcenon/pacs/ihe/xds/http_options.h>
#include <kcenon/pacs/ihe/xds/registry_query.h>
#include <kcenon/pacs/ihe/xds/submission_set.h>
#include <kcenon/pacs/security/atna_service_auditor.h>
#include <kcenon/pacs/security/atna_syslog_transport.h>
#include <kcenon/pacs/security/xds_audit_events.h>
#include <kcenon/pacs/services/sop_classes/sr_storage.h>
#include <kcenon/pacs/services/xds/imaging_document_consumer.h>
#include <kcenon/pacs/services/xds/imaging_document_source.h>

#include <catch2/catch_test_macros.hpp>

#include <openssl/evp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace xds = kcenon::pacs::ihe::xds;
namespace sxds = kcenon::pacs::services::xds;
namespace core = kcenon::pacs::core;
namespace enc = kcenon::pacs::encoding;
namespace sec = kcenon::pacs::security;

namespace {

struct audit_expectation {
    std::string transaction;
    std::string outcome;
    std::string patient_id;
    std::string object_id;
};

struct recorded_case {
    std::string case_key;
    std::string patient_id;
    std::string submission_set_unique_id;
    std::vector<std::string> document_unique_ids;
    std::vector<std::string> entry_uuids;
    std::vector<std::string> sha256_digests;
    std::vector<std::string> referenced_instance_uids;
    std::string query_filter_result_uid;
    std::vector<audit_expectation> expected_audits;
};

std::string require_env(const char* name) {
    const char* val = std::getenv(name);
    INFO("Required environment variable not set: " << name);
    REQUIRE(val != nullptr);
    REQUIRE(std::string(val).empty() == false);
    return std::string(val);
}

std::string read_text_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    INFO("Failed to open file: " << path.string());
    REQUIRE(ifs.is_open());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

std::vector<std::string> split_semicolon(const std::string& input) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= input.size()) {
        const auto pos = input.find(';', start);
        const auto item = (pos == std::string::npos)
                              ? input.substr(start)
                              : input.substr(start, pos - start);
        if (!item.empty()) {
            out.push_back(item);
        }
        if (pos == std::string::npos) {
            break;
        }
        start = pos + 1;
    }
    return out;
}

std::string sha256_hex(const std::vector<std::uint8_t>& bytes) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(
        EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) == 1);
    if (!bytes.empty()) {
        REQUIRE(EVP_DigestUpdate(ctx.get(), bytes.data(), bytes.size()) == 1);
    }
    REQUIRE(EVP_DigestFinal_ex(ctx.get(), digest, &digest_len) == 1);

    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < digest_len; ++i) {
        oss << std::setw(2) << static_cast<unsigned int>(digest[i]);
    }
    return oss.str();
}

std::string unique_suffix() {
    static std::atomic<std::uint64_t> counter{0};
    const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    return std::to_string(now) + "." + std::to_string(++counter);
}

std::string json_escape(const std::string& raw) {
    std::ostringstream oss;
    oss << '"';
    for (const char ch : raw) {
        switch (ch) {
            case '"':
                oss << "\\\"";
                break;
            case '\\':
                oss << "\\\\";
                break;
            case '\b':
                oss << "\\b";
                break;
            case '\f':
                oss << "\\f";
                break;
            case '\n':
                oss << "\\n";
                break;
            case '\r':
                oss << "\\r";
                break;
            case '\t':
                oss << "\\t";
                break;
            default:
                if (static_cast<unsigned char>(ch) < 0x20) {
                    oss << "\\u" << std::hex << std::setw(4)
                        << std::setfill('0')
                        << static_cast<unsigned int>(
                               static_cast<unsigned char>(ch));
                } else {
                    oss << ch;
                }
                break;
        }
    }
    oss << '"';
    return oss.str();
}

std::string json_string_array(const std::vector<std::string>& values) {
    std::ostringstream oss;
    oss << '[';
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            oss << ',';
        }
        oss << json_escape(values[i]);
    }
    oss << ']';
    return oss.str();
}

class manifest_recorder {
public:
    void record(recorded_case item) {
        cases_.push_back(std::move(item));
        flush();
    }

private:
    void flush() const {
        const std::filesystem::path out_path =
            require_env("PACS_IHE_MANIFEST_OUT");
        if (out_path.has_parent_path()) {
            std::filesystem::create_directories(out_path.parent_path());
        }
        std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
        REQUIRE(ofs.is_open());

        ofs << "{\n  \"cases\": {\n";
        for (std::size_t i = 0; i < cases_.size(); ++i) {
            const auto& c = cases_[i];
            if (i != 0) {
                ofs << ",\n";
            }
            ofs << "    " << json_escape(c.case_key) << ": {\n"
                << "      \"patient_id\": " << json_escape(c.patient_id)
                << ",\n"
                << "      \"submission_set_unique_id\": "
                << json_escape(c.submission_set_unique_id) << ",\n"
                << "      \"document_unique_ids\": "
                << json_string_array(c.document_unique_ids) << ",\n"
                << "      \"entry_uuids\": " << json_string_array(c.entry_uuids)
                << ",\n"
                << "      \"sha256_digests\": "
                << json_string_array(c.sha256_digests) << ",\n"
                << "      \"referenced_instance_uids\": "
                << json_string_array(c.referenced_instance_uids) << ",\n"
                << "      \"query_filter_result_uid\": "
                << json_escape(c.query_filter_result_uid) << ",\n"
                << "      \"expected_audits\": [\n";
            for (std::size_t j = 0; j < c.expected_audits.size(); ++j) {
                const auto& a = c.expected_audits[j];
                if (j != 0) {
                    ofs << ",\n";
                }
                ofs << "        {\"transaction\": "
                    << json_escape(a.transaction)
                    << ", \"outcome\": " << json_escape(a.outcome)
                    << ", \"patient_id\": " << json_escape(a.patient_id)
                    << ", \"object_id\": " << json_escape(a.object_id) << '}';
            }
            ofs << "\n      ]\n    }";
        }
        ofs << "\n  }\n}\n";
    }

    std::vector<recorded_case> cases_;
};

manifest_recorder& global_manifest() {
    static manifest_recorder recorder;
    return recorder;
}

struct network_env {
    std::string xds_base_url;
    std::string atna_host;
    std::uint16_t atna_port{0};
    std::string repo_uid;
    std::string source_oid;
    std::filesystem::path cert_dir;
    std::vector<std::filesystem::path> fixture_files;

    static network_env load() {
        network_env env;
        env.xds_base_url = require_env("PACS_IHE_XDS_BASE_URL");
        while (!env.xds_base_url.empty() && env.xds_base_url.back() == '/') {
            env.xds_base_url.pop_back();
        }
        env.atna_host = require_env("PACS_IHE_ATNA_HOST");
        const int port_val = std::stoi(require_env("PACS_IHE_ATNA_PORT"));
        REQUIRE(port_val > 0);
        REQUIRE(port_val <= 65535);
        env.atna_port = static_cast<std::uint16_t>(port_val);
        env.repo_uid = require_env("PACS_IHE_REPO_UID");
        env.source_oid = require_env("PACS_IHE_SOURCE_OID");
        env.cert_dir = require_env("PACS_IHE_CERT_DIR");

        for (const auto& p :
             split_semicolon(require_env("PACS_IHE_FIXTURE_FILES"))) {
            env.fixture_files.emplace_back(p);
        }
        REQUIRE_FALSE(env.fixture_files.empty());
        return env;
    }

    [[nodiscard]] xds::http_options make_http_options(
        const std::string& path, bool verify_peer = true,
        bool trusted_client = true,
        bool trusted_ca = true) const {
        xds::http_options opts;
        opts.endpoint = xds_base_url + path;
        opts.verify_peer = verify_peer;
        opts.verify_host = verify_peer;
        opts.ca_bundle_path =
            (cert_dir / (trusted_ca ? "ca.crt" : "other-ca.crt")).string();
        if (trusted_client) {
            opts.client_certificate_path = (cert_dir / "client.crt").string();
            opts.client_private_key_path = (cert_dir / "client.key").string();
        } else {
            opts.client_certificate_path =
                (cert_dir / "untrusted-client.crt").string();
            opts.client_private_key_path =
                (cert_dir / "untrusted-client.key").string();
        }
        return opts;
    }

    [[nodiscard]] xds::signing_material make_signing_material() const {
        xds::signing_material signing;
        signing.certificate_pem = read_text_file(cert_dir / "signer.crt");
        signing.private_key_pem = read_text_file(cert_dir / "signer.key");
        return signing;
    }

    [[nodiscard]] std::unique_ptr<sec::atna_service_auditor> make_auditor()
        const {
        sec::syslog_transport_config cfg;
        cfg.protocol = sec::syslog_transport_protocol::tls;
        cfg.host = atna_host;
        cfg.port = atna_port;
        cfg.hostname = "pacs-ihe-validation";
        cfg.app_name = "pacs-ihe-network-test";
        cfg.verify_server = true;
        cfg.ca_cert_path = (cert_dir / "ca.crt").string();
        cfg.client_cert_path = (cert_dir / "client.crt").string();
        cfg.client_key_path = (cert_dir / "client.key").string();
        return std::make_unique<sec::atna_service_auditor>(
            cfg, "PACS_IHE_NET");
    }
};

}  // namespace

TEST_CASE(
    "XDS-I.b KOS ITI-41 submit, ITI-18 query, ITI-43 MTOM retrieve, and "
    "external ATNA TLS audit round-trip",
    "[ihe][xds][network][ihe-network]") {
    const auto env = network_env::load();
    auto auditor = env.make_auditor();
    auto sink = sec::make_atna_xds_audit_sink(*auditor, env.source_oid);
    const auto signing = env.make_signing_material();
    const auto suffix = unique_suffix();

    std::vector<sxds::kos_instance_reference> kos_refs;
    std::vector<std::string> expected_instance_uids;
    core::dicom_dataset patient_ds;
    std::string study_uid;

    for (std::size_t i = 0; i < env.fixture_files.size(); ++i) {
        auto parsed = core::dicom_file::open(env.fixture_files[i]);
        INFO("Fixture path: " << env.fixture_files[i].string());
        REQUIRE(parsed.is_ok());
        const auto& ds = parsed.value().dataset();
        if (i == 0) {
            patient_ds = ds;
            study_uid = ds.get_string(core::tags::study_instance_uid);
        }
        const auto sop_inst = ds.get_string(core::tags::sop_instance_uid);
        kos_refs.push_back(sxds::kos_instance_reference{
            ds.get_string(core::tags::sop_class_uid), sop_inst,
            ds.get_string(core::tags::series_instance_uid),
            ds.get_string(core::tags::study_instance_uid)});
        expected_instance_uids.push_back(sop_inst);
    }
    REQUIRE_FALSE(study_uid.empty());

    sxds::imaging_document_source_config kos_src_cfg;
    kos_src_cfg.source_oid = env.source_oid;
    kos_src_cfg.assigning_authority_oid = "2.16.840.1.113883.3.99999.1325";
    sxds::imaging_document_source kos_source{kos_src_cfg};

    auto kos_res =
        kos_source.create_kos_document(study_uid, kos_refs, patient_ds);
    REQUIRE(kos_res.success);
    REQUIRE(kos_res.kos_dataset.has_value());
    REQUIRE(kos_res.reference_count == kos_refs.size());

    const auto doc_entry =
        kos_source.build_document_entry(kos_res.kos_dataset.value());
    auto kos_file = core::dicom_file::create(
        kos_res.kos_dataset.value(), enc::transfer_syntax::explicit_vr_little_endian);
    auto kos_bytes = kos_file.to_bytes();
    REQUIRE_FALSE(kos_bytes.empty());

    const std::string patient_cx =
        "IHE-NET-" + suffix + "^^^&2.16.840.1.113883.3.99999.1325&ISO";
    const std::string ss_uid = env.source_oid + ".100." + suffix;
    std::string padded_tail = suffix;
    padded_tail.erase(
        std::remove(padded_tail.begin(), padded_tail.end(), '.'),
        padded_tail.end());
    while (padded_tail.size() < 12) {
        padded_tail.insert(padded_tail.begin(), '0');
    }
    padded_tail = padded_tail.substr(padded_tail.size() - 12);

    xds::submission_set sub;
    sub.submission_set_unique_id = ss_uid;
    sub.entry_uuid = "urn:uuid:10000000-0000-4000-8000-" + padded_tail;
    sub.source_id = env.source_oid;
    sub.patient_id = patient_cx;
    sub.content_type_code = "IMG";
    sub.submission_time = "20260510120000";
    sub.author_institution = "PACS IHE Validation";
    sub.author_person = "^Doe^Jane";

    xds::xds_document doc;
    doc.entry_uuid = "urn:uuid:20000000-0000-4000-8000-" + padded_tail;
    doc.unique_id = env.source_oid + ".200." + suffix;
    doc.mime_type = doc_entry.mime_type;
    doc.title = "KOS Network Validation " + suffix;
    doc.class_code = doc_entry.class_code;
    doc.format_code =
        std::string(kcenon::pacs::services::sop_classes::
                        key_object_selection_document_storage_uid);
    doc.type_code = doc_entry.type_code;
    doc.language_code = "en-US";
    doc.creation_time = "20260510120000";
    doc.content = kos_bytes;
    sub.documents.push_back(doc);

    xds::document_source src(env.make_http_options("/iti41"), signing);
    src.set_audit_sink(sink);
    auto submit_res = src.submit(sub);
    INFO("ITI-41 error: "
         << (submit_res.is_err() ? submit_res.error().message : "none"));
    REQUIRE(submit_res.is_ok());
    CHECK(submit_res.value().submission_set_unique_id == ss_uid);

    xds::registry_query qry(env.make_http_options("/iti18"), signing);
    qry.set_audit_sink(sink);
    auto find_res = qry.find_documents(patient_cx);
    INFO("ITI-18 FindDocuments error: "
         << (find_res.is_err() ? find_res.error().message : "none"));
    REQUIRE(find_res.is_ok());
    REQUIRE(find_res.value().entries.size() == 1);

    const auto& meta = find_res.value().entries.front();
    CHECK(meta.entry_uuid == doc.entry_uuid);
    CHECK(meta.unique_id == doc.unique_id);
    CHECK(meta.patient_id == patient_cx);
    CHECK(meta.repository_unique_id == env.repo_uid);
    CHECK(meta.mime_type == doc.mime_type);
    CHECK(meta.title == doc.title);
    CHECK(meta.creation_time == doc.creation_time);
    CHECK(meta.class_code == doc.class_code);
    CHECK(meta.format_code == doc.format_code);
    CHECK(meta.type_code == doc.type_code);
    CHECK(meta.size_bytes == kos_bytes.size());
    const auto expected_hash = sha256_hex(kos_bytes);
    CHECK(meta.hash == expected_hash);

    auto get_res = qry.get_documents({doc.entry_uuid});
    INFO("ITI-18 GetDocuments error: "
         << (get_res.is_err() ? get_res.error().message : "none"));
    REQUIRE(get_res.is_ok());
    REQUIRE(get_res.value().entries.size() == 1);
    CHECK(get_res.value().entries.front().unique_id == doc.unique_id);

    xds::document_consumer cons(env.make_http_options("/iti43"), signing);
    cons.set_audit_sink(sink);
    auto ret_res = cons.retrieve(meta.unique_id, meta.repository_unique_id);
    INFO("ITI-43 retrieve error: "
         << (ret_res.is_err() ? ret_res.error().message : "none"));
    REQUIRE(ret_res.is_ok());
    CHECK(ret_res.value().document_unique_id == doc.unique_id);
    CHECK(ret_res.value().repository_unique_id == env.repo_uid);
    CHECK(ret_res.value().mime_type == doc.mime_type);
    CHECK(ret_res.value().content == kos_bytes);

    auto parsed_kos = core::dicom_file::from_bytes(ret_res.value().content);
    REQUIRE(parsed_kos.is_ok());

    sxds::imaging_document_consumer kos_consumer;
    auto extracted =
        kos_consumer.extract_references(parsed_kos.value().dataset());
    REQUIRE(extracted.success);
    REQUIRE(extracted.referenced_study_uids.size() == 1);
    CHECK(extracted.referenced_study_uids.front() == study_uid);
    CHECK(extracted.referenced_instance_uids.size() ==
          expected_instance_uids.size());
    for (const auto& uid : expected_instance_uids) {
        CHECK(std::find(extracted.referenced_instance_uids.begin(),
                        extracted.referenced_instance_uids.end(),
                        uid) != extracted.referenced_instance_uids.end());
    }

    CHECK(auditor->events_sent() == 4);
    CHECK(auditor->events_failed() == 0);

    recorded_case rec;
    rec.case_key = "kos-roundtrip";
    rec.patient_id = patient_cx;
    rec.submission_set_unique_id = ss_uid;
    rec.document_unique_ids = {doc.unique_id};
    rec.entry_uuids = {doc.entry_uuid};
    rec.sha256_digests = {expected_hash};
    rec.referenced_instance_uids = expected_instance_uids;
    rec.expected_audits = {
        {"ITI-41", "0", patient_cx, doc.unique_id},
        {"ITI-18", "0", patient_cx, ""},
        {"ITI-18", "0", "", doc.entry_uuid},
        {"ITI-43", "0", "", doc.unique_id},
    };
    global_manifest().record(std::move(rec));
}

TEST_CASE(
    "ITI-41 multi-document submission, ITI-18 creation-time filter, and "
    "ITI-43 inline base64 retrieval",
    "[ihe][xds][network][ihe-network]") {
    const auto env = network_env::load();
    auto auditor = env.make_auditor();
    auto sink = sec::make_atna_xds_audit_sink(*auditor, env.source_oid);
    const auto signing = env.make_signing_material();
    const auto suffix = unique_suffix();

    std::string padded = suffix;
    padded.erase(std::remove(padded.begin(), padded.end(), '.'), padded.end());
    while (padded.size() < 12) {
        padded.insert(padded.begin(), '0');
    }
    padded = padded.substr(padded.size() - 12);

    const std::string patient_cx =
        "IHE-MULTI-" + suffix + "^^^&2.16.840.1.113883.3.99999.1325&ISO";
    const std::string ss_uid = env.source_oid + ".300." + suffix;

    xds::submission_set sub;
    sub.submission_set_unique_id = ss_uid;
    sub.entry_uuid = "urn:uuid:30000000-0000-4000-8000-" + padded;
    sub.source_id = env.source_oid;
    sub.patient_id = patient_cx;
    sub.submission_time = "20260510120000";

    xds::xds_document doc1;
    doc1.entry_uuid = "urn:uuid:31000000-0000-4000-8000-" + padded;
    doc1.unique_id = env.source_oid + ".301." + suffix;
    doc1.mime_type = "text/plain";
    doc1.title = "Earlier Summary";
    doc1.class_code = "DOC";
    doc1.format_code = "urn:ihe:iti:xds-sd:text:2008";
    doc1.type_code = "11502-2";
    doc1.creation_time = "20260115100000";
    const std::string text1 = "Earlier clinical note payload " + suffix;
    doc1.content.assign(text1.begin(), text1.end());

    xds::xds_document doc2;
    doc2.entry_uuid = "urn:uuid:32000000-0000-4000-8000-" + padded;
    doc2.unique_id = env.source_oid + ".302." + suffix;
    doc2.mime_type = "application/octet-stream";
    doc2.title = "Later Binary Report";
    doc2.class_code = "IMG";
    doc2.format_code = "1.2.840.10008.5.1.4.1.1.88.59";
    doc2.type_code = "KOS";
    doc2.creation_time = "20260420153000";
    doc2.content = {0x44, 0x49, 0x43, 0x4D, 0x00, 0xFF, 0x10, 0x20};

    sub.documents.push_back(doc1);
    sub.documents.push_back(doc2);

    xds::document_source src(env.make_http_options("/iti41"), signing);
    src.set_audit_sink(sink);
    auto submit_res = src.submit(sub);
    REQUIRE(submit_res.is_ok());

    xds::registry_query qry(env.make_http_options("/iti18"), signing);
    qry.set_audit_sink(sink);
    xds::registry_query_options filter_opts;
    filter_opts.creation_time_from = "20260301000000";
    filter_opts.creation_time_to = "20260501000000";
    auto filtered = qry.find_documents(patient_cx, filter_opts);
    REQUIRE(filtered.is_ok());
    REQUIRE(filtered.value().entries.size() == 1);
    CHECK(filtered.value().entries.front().unique_id == doc2.unique_id);
    CHECK(filtered.value().entries.front().hash == sha256_hex(doc2.content));

    xds::document_consumer inline_cons(
        env.make_http_options("/iti43?mode=inline"), signing);
    inline_cons.set_audit_sink(sink);
    auto ret_inline =
        inline_cons.retrieve(doc1.unique_id, env.repo_uid);
    INFO("ITI-43 inline error: "
         << (ret_inline.is_err() ? ret_inline.error().message : "none"));
    REQUIRE(ret_inline.is_ok());
    CHECK(ret_inline.value().content == doc1.content);

    CHECK(auditor->events_sent() == 3);
    CHECK(auditor->events_failed() == 0);

    recorded_case rec;
    rec.case_key = "multi-doc-and-filter";
    rec.patient_id = patient_cx;
    rec.submission_set_unique_id = ss_uid;
    rec.document_unique_ids = {doc1.unique_id, doc2.unique_id};
    rec.entry_uuids = {doc1.entry_uuid, doc2.entry_uuid};
    rec.sha256_digests = {sha256_hex(doc1.content), sha256_hex(doc2.content)};
    rec.query_filter_result_uid = doc2.unique_id;
    rec.expected_audits = {
        {"ITI-41", "0", patient_cx, doc1.unique_id},
        {"ITI-18", "0", patient_cx, ""},
        {"ITI-43", "0", "", doc1.unique_id},
    };
    global_manifest().record(std::move(rec));
}

TEST_CASE(
    "ITI-18 FindDocuments returns empty set for unknown patient with success "
    "ATNA audit",
    "[ihe][xds][network][ihe-network]") {
    const auto env = network_env::load();
    auto auditor = env.make_auditor();
    auto sink = sec::make_atna_xds_audit_sink(*auditor, env.source_oid);
    const auto suffix = unique_suffix();
    const std::string unknown_patient =
        "NO-SUCH-PAT-" + suffix + "^^^&2.16.840.1.113883.3.99999.1325&ISO";

    xds::registry_query qry(env.make_http_options("/iti18"),
                            env.make_signing_material());
    qry.set_audit_sink(sink);
    auto res = qry.find_documents(unknown_patient);
    REQUIRE(res.is_ok());
    CHECK(res.value().entries.empty());
    CHECK(auditor->events_sent() == 1);
    CHECK(auditor->events_failed() == 0);

    recorded_case rec;
    rec.case_key = "unknown-patient";
    rec.patient_id = unknown_patient;
    rec.expected_audits = {{"ITI-18", "0", unknown_patient, ""}};
    global_manifest().record(std::move(rec));
}

TEST_CASE(
    "ITI-43 missing document returns not-found error and failure ATNA audit",
    "[ihe][xds][network][ihe-network]") {
    const auto env = network_env::load();
    auto auditor = env.make_auditor();
    auto sink = sec::make_atna_xds_audit_sink(*auditor, env.source_oid);
    const auto suffix = unique_suffix();
    const std::string missing_doc = env.source_oid + ".999." + suffix;

    xds::document_consumer cons(env.make_http_options("/iti43"),
                                env.make_signing_material());
    cons.set_audit_sink(sink);
    auto res = cons.retrieve(missing_doc, env.repo_uid);
    REQUIRE(res.is_err());
    CHECK(res.error().code ==
          static_cast<int>(
              xds::error_code::consumer_response_document_not_found));
    CHECK(auditor->events_sent() == 1);
    CHECK(auditor->events_failed() == 0);

    recorded_case rec;
    rec.case_key = "missing-document";
    rec.document_unique_ids = {missing_doc};
    rec.expected_audits = {{"ITI-43", "8", "", missing_doc}};
    global_manifest().record(std::move(rec));
}

TEST_CASE(
    "ITI-41 conflicting hash duplicate submission is rejected without "
    "corrupting registry state",
    "[ihe][xds][network][ihe-network]") {
    const auto env = network_env::load();
    auto auditor = env.make_auditor();
    auto sink = sec::make_atna_xds_audit_sink(*auditor, env.source_oid);
    const auto signing = env.make_signing_material();
    const auto suffix = unique_suffix();

    std::string padded = suffix;
    padded.erase(std::remove(padded.begin(), padded.end(), '.'), padded.end());
    while (padded.size() < 12) {
        padded.insert(padded.begin(), '0');
    }
    padded = padded.substr(padded.size() - 12);

    const std::string patient_cx =
        "IHE-DUP-" + suffix + "^^^&2.16.840.1.113883.3.99999.1325&ISO";
    const std::string doc_uid = env.source_oid + ".401." + suffix;
    const std::vector<std::uint8_t> original_bytes = {0x44, 0x49, 0x43, 0x4D,
                                                      0x11, 0x22, 0x33, 0x44};
    const std::vector<std::uint8_t> conflicting_bytes = {0x44, 0x49, 0x43, 0x4D,
                                                         0x99, 0x88, 0x77, 0x66};

    xds::submission_set first;
    first.submission_set_unique_id = env.source_oid + ".410." + suffix;
    first.entry_uuid = "urn:uuid:40000000-0000-4000-8000-" + padded;
    first.source_id = env.source_oid;
    first.patient_id = patient_cx;
    first.submission_time = "20260510120000";
    xds::xds_document doc1;
    doc1.entry_uuid = "urn:uuid:41000000-0000-4000-8000-" + padded;
    doc1.unique_id = doc_uid;
    doc1.mime_type = "application/dicom";
    doc1.content = original_bytes;
    first.documents.push_back(doc1);

    xds::document_source src(env.make_http_options("/iti41"), signing);
    src.set_audit_sink(sink);
    REQUIRE(src.submit(first).is_ok());

    xds::submission_set conflict = first;
    conflict.submission_set_unique_id = env.source_oid + ".411." + suffix;
    conflict.entry_uuid = "urn:uuid:42000000-0000-4000-8000-" + padded;
    conflict.documents[0].entry_uuid =
        "urn:uuid:43000000-0000-4000-8000-" + padded;
    conflict.documents[0].content = conflicting_bytes;

    auto conflict_res = src.submit(conflict);
    REQUIRE(conflict_res.is_err());
    CHECK(conflict_res.error().code ==
          static_cast<int>(xds::error_code::registry_failure_response));

    xds::document_consumer cons(env.make_http_options("/iti43"), signing);
    cons.set_audit_sink(sink);
    auto verify_res = cons.retrieve(doc_uid, env.repo_uid);
    REQUIRE(verify_res.is_ok());
    CHECK(verify_res.value().content == original_bytes);

    CHECK(auditor->events_sent() == 3);
    CHECK(auditor->events_failed() == 0);

    recorded_case rec;
    rec.case_key = "duplicate-conflict";
    rec.patient_id = patient_cx;
    rec.submission_set_unique_id = first.submission_set_unique_id;
    rec.document_unique_ids = {doc_uid};
    rec.entry_uuids = {doc1.entry_uuid};
    rec.sha256_digests = {sha256_hex(original_bytes)};
    rec.expected_audits = {
        {"ITI-41", "0", patient_cx, doc_uid},
        {"ITI-41", "8", patient_cx, doc_uid},
        {"ITI-43", "0", "", doc_uid},
    };
    global_manifest().record(std::move(rec));
}

TEST_CASE(
    "ITI-41 and ITI-18 SOAP Fault HTTP 500 responses fail cleanly with "
    "failure ATNA audit",
    "[ihe][xds][network][ihe-network]") {
    const auto env = network_env::load();
    auto auditor = env.make_auditor();
    auto sink = sec::make_atna_xds_audit_sink(*auditor, env.source_oid);
    const auto signing = env.make_signing_material();
    const auto suffix = unique_suffix();

    const std::string patient_cx =
        "IHE-FAULT-" + suffix + "^^^&2.16.840.1.113883.3.99999.1325&ISO";
    xds::submission_set sub;
    sub.submission_set_unique_id = env.source_oid + ".500." + suffix;
    sub.entry_uuid = "urn:uuid:50000000-0000-4000-8000-000000000001";
    sub.source_id = env.source_oid;
    sub.patient_id = patient_cx;
    sub.submission_time = "20260510120000";
    xds::xds_document d;
    d.entry_uuid = "urn:uuid:50000000-0000-4000-8000-000000000002";
    d.unique_id = env.source_oid + ".501." + suffix;
    d.mime_type = "application/dicom";
    d.content = {0x44, 0x49, 0x43, 0x4D};
    sub.documents.push_back(d);

    xds::document_source src(env.make_http_options("/iti41-fault"), signing);
    src.set_audit_sink(sink);
    auto submit_res = src.submit(sub);
    REQUIRE(submit_res.is_err());
    CHECK(submit_res.error().code ==
          static_cast<int>(xds::error_code::transport_http_error));

    xds::registry_query qry(env.make_http_options("/iti18-fault"), signing);
    qry.set_audit_sink(sink);
    auto qry_res = qry.find_documents(patient_cx);
    REQUIRE(qry_res.is_err());
    CHECK(qry_res.error().code ==
          static_cast<int>(xds::error_code::transport_http_error));

    CHECK(auditor->events_sent() == 2);
    CHECK(auditor->events_failed() == 0);

    recorded_case rec;
    rec.case_key = "soap-fault";
    rec.patient_id = patient_cx;
    rec.document_unique_ids = {d.unique_id};
    rec.expected_audits = {
        {"ITI-41", "8", patient_cx, d.unique_id},
        {"ITI-18", "8", patient_cx, ""},
    };
    global_manifest().record(std::move(rec));
}

TEST_CASE(
    "ITI-43 tampered signature, ITI-18 unsigned response, and malformed MTOM "
    "are rejected with failure ATNA audit",
    "[ihe][xds][network][ihe-network]") {
    const auto env = network_env::load();
    auto auditor = env.make_auditor();
    auto sink = sec::make_atna_xds_audit_sink(*auditor, env.source_oid);
    const auto signing = env.make_signing_material();
    const auto suffix = unique_suffix();

    const std::string doc_uid = env.source_oid + ".601." + suffix;
    const std::string patient_cx =
        "IHE-SIGERR-" + suffix + "^^^&2.16.840.1.113883.3.99999.1325&ISO";

    xds::document_consumer tampered_cons(
        env.make_http_options("/iti43-tampered"), signing);
    tampered_cons.set_audit_sink(sink);
    auto tampered_res = tampered_cons.retrieve(doc_uid, env.repo_uid);
    REQUIRE(tampered_res.is_err());
    CHECK(tampered_res.error().code ==
          static_cast<int>(
              xds::error_code::consumer_signature_verification_failed));

    xds::registry_query unsigned_qry(
        env.make_http_options("/iti18-unsigned"), signing);
    unsigned_qry.set_audit_sink(sink);
    auto unsigned_res = unsigned_qry.find_documents(patient_cx);
    REQUIRE(unsigned_res.is_err());
    CHECK(unsigned_res.error().code ==
          static_cast<int>(xds::error_code::registry_query_signature_missing));

    xds::document_consumer bad_mtom_cons(
        env.make_http_options("/iti43-bad-mtom"), signing);
    bad_mtom_cons.set_audit_sink(sink);
    auto bad_mtom_res = bad_mtom_cons.retrieve(doc_uid, env.repo_uid);
    REQUIRE(bad_mtom_res.is_err());
    CHECK(bad_mtom_res.error().code ==
          static_cast<int>(xds::error_code::consumer_response_mtom_malformed));

    CHECK(auditor->events_sent() == 3);
    CHECK(auditor->events_failed() == 0);

    recorded_case rec;
    rec.case_key = "signature-and-mtom-errors";
    rec.patient_id = patient_cx;
    rec.document_unique_ids = {doc_uid};
    rec.expected_audits = {
        {"ITI-43", "8", "", doc_uid},
        {"ITI-18", "8", patient_cx, ""},
        {"ITI-43", "8", "", doc_uid},
    };
    global_manifest().record(std::move(rec));
}

TEST_CASE(
    "mTLS rejects untrusted server CA and untrusted client certificate with "
    "transport TLS error and failure ATNA audit",
    "[ihe][xds][network][ihe-network]") {
    const auto env = network_env::load();
    auto auditor = env.make_auditor();
    auto sink = sec::make_atna_xds_audit_sink(*auditor, env.source_oid);
    const auto signing = env.make_signing_material();
    const auto suffix = unique_suffix();

    const std::string pat_ca =
        "IHE-TLSCA-" + suffix + "^^^&2.16.840.1.113883.3.99999.1325&ISO";
    const std::string pat_cli =
        "IHE-TLSCLI-" + suffix + "^^^&2.16.840.1.113883.3.99999.1325&ISO";

    xds::registry_query wrong_ca_qry(
        env.make_http_options("/iti18", /*verify_peer=*/true,
                              /*trusted_client=*/true,
                              /*trusted_ca=*/false),
        signing);
    wrong_ca_qry.set_audit_sink(sink);
    auto ca_res = wrong_ca_qry.find_documents(pat_ca);
    REQUIRE(ca_res.is_err());
    CHECK(ca_res.error().code ==
          static_cast<int>(xds::error_code::transport_tls_error));

    xds::registry_query bad_client_qry(
        env.make_http_options("/iti18", /*verify_peer=*/true,
                              /*trusted_client=*/false,
                              /*trusted_ca=*/true),
        signing);
    bad_client_qry.set_audit_sink(sink);
    auto cli_res = bad_client_qry.find_documents(pat_cli);
    REQUIRE(cli_res.is_err());
    CHECK((cli_res.error().code ==
               static_cast<int>(xds::error_code::transport_tls_error) ||
           cli_res.error().code ==
               static_cast<int>(xds::error_code::transport_curl_failed)));

    CHECK(auditor->events_sent() == 2);
    CHECK(auditor->events_failed() == 0);

    recorded_case rec;
    rec.case_key = "mtls-rejection";
    rec.patient_id = pat_ca;
    rec.expected_audits = {
        {"ITI-18", "8", pat_ca, ""},
        {"ITI-18", "8", pat_cli, ""},
    };
    global_manifest().record(std::move(rec));
}
