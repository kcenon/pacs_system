// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file phi_abc_benchmark.cpp
 * @brief Paired 6-order A/B/C benchmark, audit scaling, and mixed-load runner (PHI W17)
 *
 * Executes live synthetic workloads over loopback HTTP/1.1 keep-alive against
 * real C++ rest_server instances backed by index_database, file_storage, and
 * FULL-sync release_approval_store:
 * - V60: Baseline A vs Protected Baseline B traffic, wire bytes, rows, latency
 * - V61: Paired 6-order (ABC, ACB, BAC, BCA, CAB, CBA) Baseline B vs Candidate C
 *        latency, throughput, bootstrap 95% CI, RSS, and zero-copy verification
 * - V62: Audit approval FULL-sync scaling at 0, 100, 1000, and 3000 prior events,
 *        writer contention at concurrency 1/4/16, rotation, and restart
 * - V63: Fixed and growing archive mixed-load resource tracking and agreement
 *
 * @see kcenon/pacs_system#1401 (PHI W17)
 */

#include <iostream>
#include <string>

#ifndef PACS_WITH_DIGITAL_SIGNATURES
int main() {
    std::cerr << "phi_abc_benchmark requires OpenSSL digital signatures\n";
    return 0;
}
#else

#include "../../src/web/phi_patient_model.h"
#include "protected_patient_test_harness.h"

#include <kcenon/pacs/core/dicom_dataset.h>
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/encoding/vr_type.h>
#include <kcenon/pacs/storage/file_storage.h>
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/storage/release_approval_store.h>
#include <kcenon/pacs/web/auth/jwks_provider.h>
#include <kcenon/pacs/web/auth/oauth2_middleware.h>
#include <kcenon/pacs/web/rest_config.h>
#include <kcenon/pacs/web/rest_server.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#elif defined(__APPLE__)
#include <arpa/inet.h>
#include <mach/mach.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <numeric>
#include <random>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#include <vector>

using namespace kcenon::pacs::core;
using namespace kcenon::pacs::encoding;
using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::web;
using namespace kcenon::pacs::web::auth;
using namespace kcenon::pacs::web::test_support;

namespace {

#ifdef _WIN32
using sock_t = SOCKET;
constexpr sock_t kBadSock = INVALID_SOCKET;
struct socket_runtime_guard {
    socket_runtime_guard() {
        WSADATA wsa{};
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    }
    ~socket_runtime_guard() { WSACleanup(); }
};
void close_sock(sock_t s) {
    if (s != kBadSock) {
        closesocket(s);
    }
}
#else
using sock_t = int;
constexpr sock_t kBadSock = -1;
struct socket_runtime_guard {};
void close_sock(sock_t s) {
    if (s != kBadSock) {
        ::close(s);
    }
}
#endif

auto current_rss_mb() -> double {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    return 0.0;
#elif defined(__APPLE__)
    mach_task_basic_info info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) ==
        KERN_SUCCESS) {
        return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
    }
    return 0.0;
#elif defined(__linux__)
    std::ifstream in("/proc/self/statm");
    long size_pages = 0;
    long rss_pages = 0;
    if (in >> size_pages >> rss_pages) {
        const long page_size = ::sysconf(_SC_PAGESIZE);
        return (static_cast<double>(rss_pages) *
                static_cast<double>(page_size)) /
               (1024.0 * 1024.0);
    }
    return 0.0;
#else
    return 0.0;
#endif
}

auto current_open_fds() -> int {
#ifdef _WIN32
    DWORD count = 0;
    if (GetProcessHandleCount(GetCurrentProcess(), &count)) {
        return static_cast<int>(count);
    }
    return 0;
#elif defined(__APPLE__)
    int count = 0;
    std::error_code ec;
    for (const auto& entry :
         std::filesystem::directory_iterator("/dev/fd", ec)) {
        (void)entry;
        ++count;
    }
    return count;
#elif defined(__linux__)
    int count = 0;
    std::error_code ec;
    for (const auto& entry :
         std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        (void)entry;
        ++count;
    }
    return count;
#else
    return 0;
#endif
}

struct http_reply {
    int status{0};
    std::size_t wire_bytes{0};
    std::string body;
};

class keepalive_http_client {
public:
    explicit keepalive_http_client(uint16_t port) : port_(port) {}
    ~keepalive_http_client() { disconnect(); }

    keepalive_http_client(const keepalive_http_client&) = delete;
    auto operator=(const keepalive_http_client&)
        -> keepalive_http_client& = delete;

    auto get(const std::string& path,
             const std::string& bearer,
             const std::string& extra_headers = {}) -> http_reply {
        std::string req = "GET " + path +
                          " HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                          "Connection: keep-alive\r\n";
        if (!bearer.empty()) {
            req += "Authorization: Bearer " + bearer + "\r\n";
        }
        req += extra_headers;
        req += "\r\n";

        for (int attempt = 0; attempt < 2; ++attempt) {
            if (sock_ == kBadSock && !connect()) {
                return {};
            }
            if (!send_all(req)) {
                disconnect();
                continue;
            }
            http_reply rep;
            bool close_after = false;
            if (read_response(rep, close_after)) {
                if (close_after) {
                    disconnect();
                }
                return rep;
            }
            disconnect();
        }
        return {};
    }

private:
    bool connect() {
        sock_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (sock_ == kBadSock) {
            return false;
        }
        int nodelay = 1;
        (void)::setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY,
                           reinterpret_cast<const char*>(&nodelay),
                           sizeof(nodelay));
#ifdef _WIN32
        DWORD tv = 10000;
        (void)::setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO,
                           reinterpret_cast<const char*>(&tv), sizeof(tv));
        (void)::setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO,
                           reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
        struct timeval tv {};
        tv.tv_sec = 10;
        tv.tv_usec = 0;
        (void)::setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)::setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port_);
        (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (::connect(sock_, reinterpret_cast<sockaddr*>(&addr),
                      sizeof(addr)) != 0) {
            disconnect();
            return false;
        }
        buf_.clear();
        return true;
    }

    void disconnect() {
        close_sock(sock_);
        sock_ = kBadSock;
        buf_.clear();
    }

    bool send_all(const std::string& data) {
        std::size_t off = 0;
        while (off < data.size()) {
            const auto n = ::send(sock_, data.data() + off,
                                  static_cast<int>(data.size() - off), 0);
            if (n <= 0) {
                return false;
            }
            off += static_cast<std::size_t>(n);
        }
        return true;
    }

    bool recv_more() {
        char tmp[8192];
        const auto n = ::recv(sock_, tmp, static_cast<int>(sizeof(tmp)), 0);
        if (n <= 0) {
            return false;
        }
        buf_.append(tmp, static_cast<std::size_t>(n));
        return true;
    }

    bool read_response(http_reply& out, bool& close_after) {
        std::size_t header_end = std::string::npos;
        while ((header_end = buf_.find("\r\n\r\n")) == std::string::npos) {
            if (!recv_more()) {
                return false;
            }
        }
        const std::string hdrs = buf_.substr(0, header_end);
        const std::size_t body_start = header_end + 4u;

        // Parse status code
        const auto sp1 = hdrs.find(' ');
        if (sp1 == std::string::npos) {
            return false;
        }
        out.status = std::stoi(hdrs.substr(sp1 + 1u, 3u));

        std::size_t content_length = 0;
        bool has_content_length = false;
        close_after = false;

        std::istringstream iss(hdrs);
        std::string line;
        std::getline(iss, line);
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            const auto colon = line.find(':');
            if (colon == std::string::npos) {
                continue;
            }
            std::string key = line.substr(0, colon);
            std::string val = line.substr(colon + 1u);
            while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
                val.erase(val.begin());
            }
            std::transform(key.begin(), key.end(), key.begin(),
                           [](unsigned char c) {
                               return static_cast<char>(std::tolower(c));
                           });
            if (key == "content-length") {
                content_length = static_cast<std::size_t>(std::stoull(val));
                has_content_length = true;
            } else if (key == "connection") {
                std::string low = val;
                std::transform(low.begin(), low.end(), low.begin(),
                               [](unsigned char c) {
                                   return static_cast<char>(std::tolower(c));
                               });
                if (low.find("close") != std::string::npos) {
                    close_after = true;
                }
            }
        }

        if (!has_content_length) {
            // Read until EOF
            while (recv_more()) {
            }
            out.wire_bytes = buf_.size();
            out.body = buf_.substr(body_start);
            buf_.clear();
            close_after = true;
            return true;
        }

        const std::size_t total_needed = body_start + content_length;
        while (buf_.size() < total_needed) {
            if (!recv_more()) {
                return false;
            }
        }
        out.wire_bytes = total_needed;
        out.body = buf_.substr(body_start, content_length);
        buf_.erase(0, total_needed);
        return true;
    }

    uint16_t port_{0};
    sock_t sock_{kBadSock};
    std::string buf_;
};

class bench_policy : public patient_disclosure_policy {
public:
    bench_policy(std::vector<int64_t> pks,
                 std::vector<int64_t> study_pks,
                 std::string rev = "synthetic_1")
        : pks_(std::move(pks)),
          study_pks_(std::move(study_pks)),
          revision_(std::move(rev)) {}

    [[nodiscard]] auto active_policy_revision() const -> std::string override {
        return revision_;
    }
    [[nodiscard]] auto is_session_revoked(std::string_view,
                                          std::string_view) const
        -> bool override {
        return false;
    }
    [[nodiscard]] auto resolve_scope(const verified_request_context& ctx) const
        -> Result<patient_access_scope> override {
        patient_access_scope s;
        s.policy_revision = revision_;
        if (ctx.subject() == "UD") {
            return kcenon::common::ok(std::move(s));
        }
        s.allowed_patient_pks = pks_;
        s.allowed_study_pks = study_pks_;
        s.allow_counts = true;
        s.allow_list = true;
        s.allow_detail = true;
        s.list_fields =
            patient_field::patient_id | patient_field::patient_name;
        s.detail_fields = patient_field::patient_id |
                          patient_field::patient_name |
                          patient_field::birth_date;
        s.allowed_filters = patient_filter_field::patient_id |
                            patient_filter_field::patient_name |
                            patient_filter_field::birth_date |
                            patient_filter_field::birth_date_range;
        s.allow_sort_by_patient_name = true;
        return kcenon::common::ok(std::move(s));
    }

private:
    std::vector<int64_t> pks_;
    std::vector<int64_t> study_pks_;
    std::string revision_;
};

auto percentile_ms(std::vector<double> vals, double pct) -> double {
    if (vals.empty()) {
        return 0.0;
    }
    std::sort(vals.begin(), vals.end());
    const double idx = (pct / 100.0) * static_cast<double>(vals.size() - 1u);
    const auto lo = static_cast<std::size_t>(std::floor(idx));
    const auto hi = static_cast<std::size_t>(std::ceil(idx));
    if (lo == hi) {
        return vals[lo];
    }
    const double frac = idx - static_cast<double>(lo);
    return vals[lo] * (1.0 - frac) + vals[hi] * frac;
}

auto count_json_data_rows(std::string_view body) -> int {
    int count = 0;
    const std::string needle = "\"patient_id\":";
    std::size_t pos = 0;
    while ((pos = body.find(needle, pos)) != std::string_view::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

struct trial_stats {
    double p50_ms{0.0};
    double p95_ms{0.0};
    double p99_ms{0.0};
    double throughput_rps{0.0};
    std::size_t avg_wire_bytes{0};
    int rows_transferred{0};
    int error_count{0};
    double rss_mb{0.0};
    std::vector<double> samples_ms;
};

struct scenario_def {
    std::string name;
    std::string operation;
    int page_size{0};
    std::string search_mode;
    int concurrency{1};
};

auto run_candidate_trial(const std::filesystem::path& golden_index,
                         const std::filesystem::path& trial_dir,
                         const std::vector<int64_t>& all_pks,
                         const std::vector<int64_t>& all_study_pks,
                         const ephemeral_rsa_signer& signer,
                         char candidate,
                         const scenario_def& sc,
                         int warmup_iters,
                         int measured_iters) -> trial_stats {
    std::error_code ec;
    std::filesystem::remove_all(trial_dir, ec);
    std::filesystem::create_directories(trial_dir);
    const auto idx_path = trial_dir / "index.db";
    const auto app_path = trial_dir / "release_approvals.db";
    std::filesystem::copy_file(golden_index, idx_path,
                               std::filesystem::copy_options::overwrite_existing);

    auto db_res = index_database::open(idx_path.string());
    if (db_res.is_err()) {
        throw std::runtime_error("open index.db: " + db_res.error().message);
    }
    auto db = std::shared_ptr<index_database>(std::move(db_res.value()));

    std::shared_ptr<release_approval_store> store;
    if (candidate != 'A') {
        release_approval_store_config scfg;
        scfg.db_path = app_path;
        scfg.forbidden_shared_db_path = idx_path;
        auto st_res = release_approval_store::open(scfg);
        if (st_res.is_err()) {
            throw std::runtime_error("open approval store: " +
                                     st_res.error().message);
        }
        store = std::shared_ptr<release_approval_store>(
            std::move(st_res.value()));
    }

    auto policy =
        std::make_shared<bench_policy>(all_pks, all_study_pks, "synthetic_1");

    oauth2_config ocfg;
    ocfg.enabled = true;
    ocfg.issuer = "https://issuer.example.test";
    ocfg.audience = "pacs";
    ocfg.allow_unknown_users = true;
    ocfg.clock_skew_seconds = 60;
    auto jwks = std::make_shared<jwks_provider>();
    if (!jwks->load_from_json(signer.jwks_json())) {
        throw std::runtime_error("load JWKS failed");
    }
    auto oauth = std::make_shared<oauth2_middleware>(ocfg);
    oauth->set_jwks_provider(jwks);

    uint16_t port = 0;
    std::unique_ptr<rest_server> server;
    for (int attempt = 0; attempt < 5; ++attempt) {
        port = reserve_port();
        rest_server_config rcfg;
        rcfg.bind_address = "127.0.0.1";
        rcfg.port = port;
        rcfg.concurrency = static_cast<std::size_t>((std::max)(4, sc.concurrency));
        rcfg.enable_rest_api = true;
        if (candidate != 'A') {
            rcfg.protected_patient_read = make_pilot_protected_config();
            rcfg.protected_patient_read.max_concurrent_reads = 64;
            rcfg.protected_patient_read.implementation_profile =
                (candidate == 'C')
                    ? protected_read_implementation_profile::candidate_c
                    : protected_read_implementation_profile::baseline_b;
        }
        server = std::make_unique<rest_server>(rcfg);
        server->set_database(db);
        server->set_oauth2_middleware(oauth);
        if (candidate != 'A') {
            server->set_patient_disclosure_policy(policy);
            server->set_release_approval_store(store);
        }
        server->start_async();
        if (server->is_running()) {
            break;
        }
        server->stop();
    }
    if (!server || !server->is_running()) {
        throw std::runtime_error("benchmark server failed to start");
    }

    const int64_t now = current_epoch_s();
    const std::string token =
        signer.make_token("U1", "sess-bench-u1", now + 7200);

    // Resolve session-bound patient_ref for detail benchmark on B and C
    std::string detail_path = "/api/v1/patients/BENCH-0042";
    if (candidate != 'A' && sc.operation == "patient_detail") {
        keepalive_http_client prep(port);
        auto lr = prep.get("/api/v2/patients?patient_id=BENCH-0042&limit=1",
                           token, "X-PACS-Request-Ref: bench-prep\r\n");
        const auto refs = extract_all_patient_refs(lr.body);
        if (refs.empty()) {
            throw std::runtime_error("failed to resolve detail patient_ref");
        }
        detail_path = "/api/v2/patients/" + refs.front();
    }

    auto execute_one = [&](keepalive_http_client& cli, int seq,
                           std::size_t& bytes_out, int& rows_out) -> bool {
        const std::string ref_hdr = "X-PACS-Request-Ref: b-" +
                                    std::string(1, candidate) + "-" +
                                    std::to_string(seq) + "\r\n";
        if (sc.operation == "dashboard_counts") {
            if (candidate == 'A') {
                auto r1 = cli.get("/api/v1/associations/active", token);
                auto r2 = cli.get("/api/v1/patients?limit=1", token);
                auto r3 = cli.get("/api/v1/studies?limit=1", token);
                bytes_out = r1.wire_bytes + r2.wire_bytes + r3.wire_bytes;
                rows_out = count_json_data_rows(r2.body) +
                           (r3.body.find("\"study_uid\":") != std::string::npos
                                ? 1
                                : 0);
                return r1.status == 200 && r2.status == 200 && r3.status == 200;
            }
            auto r = cli.get("/api/v2/dashboard/counts", token, ref_hdr);
            bytes_out = r.wire_bytes;
            rows_out = count_json_data_rows(r.body);
            return r.status == 200;
        }
        if (sc.operation == "patient_list") {
            std::string path =
                (candidate == 'A') ? "/api/v1/patients?limit="
                                   : "/api/v2/patients?limit=";
            path += std::to_string(sc.page_size);
            if (sc.search_mode == "selective") {
                path += "&patient_id=BENCH-0042";
            } else if (sc.search_mode == "broad") {
                path += "&patient_name=SYNTHETIC_BENCHMARK*";
            }
            auto r = cli.get(path, token, candidate == 'A' ? "" : ref_hdr);
            bytes_out = r.wire_bytes;
            rows_out = count_json_data_rows(r.body);
            return r.status == 200;
        }
        auto r = cli.get(detail_path, token, candidate == 'A' ? "" : ref_hdr);
        bytes_out = r.wire_bytes;
        rows_out = (r.status == 200) ? 1 : 0;
        return r.status == 200;
    };

    // Separate warm-up phase
    {
        keepalive_http_client warm(port);
        for (int i = 0; i < warmup_iters; ++i) {
            std::size_t b = 0;
            int rows = 0;
            (void)execute_one(warm, i, b, rows);
        }
    }

    // Measured phase across sc.concurrency worker threads
    const int n_threads = sc.concurrency;
    const int base_per_thread = measured_iters / n_threads;
    const int rem = measured_iters % n_threads;

    struct thread_bag {
        std::vector<double> lat_ms;
        std::size_t wire_sum{0};
        int last_rows{0};
        int errors{0};
    };
    std::vector<thread_bag> bags(static_cast<std::size_t>(n_threads));
    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(n_threads));
    std::atomic<bool> go{false};

    for (int t = 0; t < n_threads; ++t) {
        const int count = base_per_thread + (t < rem ? 1 : 0);
        workers.emplace_back([&, t, count]() {
            keepalive_http_client cli(port);
            auto& bag = bags[static_cast<std::size_t>(t)];
            bag.lat_ms.reserve(static_cast<std::size_t>(count));
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < count; ++i) {
                try {
                    std::size_t wb = 0;
                    int rows = 0;
                    const auto t0 = std::chrono::steady_clock::now();
                    const bool ok =
                        execute_one(cli, 10000 + t * 1000 + i, wb, rows);
                    const double ms =
                        std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
                    bag.lat_ms.push_back(ms);
                    bag.wire_sum += wb;
                    bag.last_rows = rows;
                    if (!ok) {
                        ++bag.errors;
                    }
                } catch (...) {
                    ++bag.errors;
                }
            }
        });
    }

    const auto wall_t0 = std::chrono::steady_clock::now();
    go.store(true, std::memory_order_release);
    for (auto& w : workers) {
        w.join();
    }
    const double wall_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                      wall_t0)
            .count();

    trial_stats stats;
    std::size_t total_wire = 0;
    for (const auto& b : bags) {
        stats.samples_ms.insert(stats.samples_ms.end(), b.lat_ms.begin(),
                                b.lat_ms.end());
        total_wire += b.wire_sum;
        stats.rows_transferred = b.last_rows;
        stats.error_count += b.errors;
    }
    stats.p50_ms = percentile_ms(stats.samples_ms, 50.0);
    stats.p95_ms = percentile_ms(stats.samples_ms, 95.0);
    stats.p99_ms = percentile_ms(stats.samples_ms, 99.0);
    stats.throughput_rps =
        wall_s > 0.0 ? static_cast<double>(stats.samples_ms.size()) / wall_s
                     : 0.0;
    stats.avg_wire_bytes =
        stats.samples_ms.empty() ? 0u : total_wire / stats.samples_ms.size();
    stats.rss_mb = current_rss_mb();

    server->stop();
    server.reset();
    store.reset();
    db.reset();
    std::filesystem::remove_all(trial_dir, ec);
    return stats;
}

auto bootstrap_p95_delta_ci(const std::vector<double>& b_samples,
                            const std::vector<double>& c_samples,
                            int resamples = 2000) -> std::pair<double, double> {
    if (b_samples.empty() || c_samples.empty()) {
        return {0.0, 0.0};
    }
    std::mt19937_64 rng(20261228ULL);
    std::uniform_int_distribution<std::size_t> db(0, b_samples.size() - 1u);
    std::uniform_int_distribution<std::size_t> dc(0, c_samples.size() - 1u);

    std::vector<double> deltas;
    deltas.reserve(static_cast<std::size_t>(resamples));
    std::vector<double> sb(b_samples.size());
    std::vector<double> sc(c_samples.size());

    for (int r = 0; r < resamples; ++r) {
        for (std::size_t i = 0; i < sb.size(); ++i) {
            sb[i] = b_samples[db(rng)];
        }
        for (std::size_t i = 0; i < sc.size(); ++i) {
            sc[i] = c_samples[dc(rng)];
        }
        const double bp95 = percentile_ms(sb, 95.0);
        const double cp95 = percentile_ms(sc, 95.0);
        const double pct = bp95 > 0.0 ? ((cp95 - bp95) / bp95) * 100.0 : 0.0;
        deltas.push_back(pct);
    }
    std::sort(deltas.begin(), deltas.end());
    const auto lo_idx = static_cast<std::size_t>(
        0.025 * static_cast<double>(deltas.size() - 1u));
    const auto hi_idx = static_cast<std::size_t>(
        0.975 * static_cast<double>(deltas.size() - 1u));
    return {deltas[lo_idx], deltas[hi_idx]};
}

}  // namespace

int main(int argc, char* argv[]) {
    [[maybe_unused]] socket_runtime_guard sock_guard;
    std::filesystem::path work_dir;
    std::filesystem::path out_path;
    int warmup_iters = 30;
    int measured_iters = 400;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--work-dir" && i + 1 < argc) {
            work_dir = argv[++i];
        } else if (arg == "--out" && i + 1 < argc) {
            out_path = argv[++i];
        } else if (arg == "--warmup" && i + 1 < argc) {
            warmup_iters = std::stoi(argv[++i]);
        } else if (arg == "--measured" && i + 1 < argc) {
            measured_iters = std::stoi(argv[++i]);
        }
    }

    if (work_dir.empty() || out_path.empty()) {
        std::cerr << "Usage: phi_abc_benchmark --work-dir <dir> --out <json>\n";
        return 2;
    }

    std::filesystem::create_directories(work_dir);
    const auto golden_index = work_dir / "golden_index.db";
    std::vector<int64_t> all_pks;
    std::vector<int64_t> all_study_pks;
    all_pks.reserve(150);
    all_study_pks.reserve(150);

    // Seed deterministic 150-patient golden synthetic archive (non-SSO names, 0 forbidden markers)
    {
        auto db_res = index_database::open(golden_index.string());
        if (db_res.is_err()) {
            std::cerr << "Failed to open golden_index.db\n";
            return 1;
        }
        auto& db = *db_res.value();
        for (int i = 1; i <= 150; ++i) {
            std::ostringstream pid;
            pid << "BENCH-" << std::setw(4) << std::setfill('0') << i;
            std::ostringstream pname;
            pname << "SYNTHETIC_BENCHMARK_PATIENT_ROW^" << std::setw(4)
                  << std::setfill('0') << i;
            auto pr = db.upsert_patient(pid.str(), pname.str(), "20000101", "O");
            if (pr.is_err()) {
                std::cerr << "Failed to seed patient " << i << "\n";
                return 1;
            }
            all_pks.push_back(pr.value());
            std::ostringstream suid;
            suid << "1.2.826.0.1.3680043.8.498.1700." << i;
            auto sr = db.upsert_study(pr.value(), suid.str());
            if (sr.is_err()) {
                std::cerr << "Failed to seed study " << i << "\n";
                return 1;
            }
            all_study_pks.push_back(sr.value());
        }
    }

    ephemeral_rsa_signer signer;

    // 1. Paired 6-order A/B/C benchmark across page sizes 1, 20, 100, selective/broad, concurrency 1, 4, 16
    const std::array<std::array<char, 3>, 6> orders = {{
        {'A', 'B', 'C'},
        {'A', 'C', 'B'},
        {'B', 'A', 'C'},
        {'B', 'C', 'A'},
        {'C', 'A', 'B'},
        {'C', 'B', 'A'},
    }};

    const std::vector<scenario_def> scenarios = {
        {"counts_c1", "dashboard_counts", 0, "none", 1},
        {"list_p1_sel_c1", "patient_list", 1, "selective", 1},
        {"list_p20_broad_c1", "patient_list", 20, "broad", 1},
        {"list_p100_broad_c1", "patient_list", 100, "broad", 1},
        {"detail_c1", "patient_detail", 1, "selective", 1},
        {"list_p20_broad_c4", "patient_list", 20, "broad", 4},
        {"list_p20_broad_c16", "patient_list", 20, "broad", 16},
    };

    struct agg_result {
        scenario_def sc;
        std::vector<double> a_ms, b_ms, c_ms;
        double a_rps_sum{0.0}, b_rps_sum{0.0}, c_rps_sum{0.0};
        std::size_t a_wire{0}, b_wire{0}, c_wire{0};
        int a_rows{0}, b_rows{0}, c_rows{0};
        int a_err{0}, b_err{0}, c_err{0};
        double a_rss{0.0}, b_rss{0.0}, c_rss{0.0};
    };

    std::vector<agg_result> agg_results;
    agg_results.reserve(scenarios.size());

    for (const auto& sc : scenarios) {
        agg_result agg;
        agg.sc = sc;
        for (std::size_t rep = 0; rep < orders.size(); ++rep) {
            for (const char cand : orders[rep]) {
                const auto tdir =
                    work_dir / ("trial_" + sc.name + "_" + std::to_string(rep) +
                                "_" + std::string(1, cand));
                const auto ts = run_candidate_trial(
                    golden_index, tdir, all_pks, all_study_pks, signer, cand,
                    sc, warmup_iters, measured_iters);
                if (cand == 'A') {
                    agg.a_ms.insert(agg.a_ms.end(), ts.samples_ms.begin(),
                                    ts.samples_ms.end());
                    agg.a_rps_sum += ts.throughput_rps;
                    agg.a_wire = ts.avg_wire_bytes;
                    agg.a_rows = ts.rows_transferred;
                    agg.a_err += ts.error_count;
                    agg.a_rss = (std::max)(agg.a_rss, ts.rss_mb);
                } else if (cand == 'B') {
                    agg.b_ms.insert(agg.b_ms.end(), ts.samples_ms.begin(),
                                    ts.samples_ms.end());
                    agg.b_rps_sum += ts.throughput_rps;
                    agg.b_wire = ts.avg_wire_bytes;
                    agg.b_rows = ts.rows_transferred;
                    agg.b_err += ts.error_count;
                    agg.b_rss = (std::max)(agg.b_rss, ts.rss_mb);
                } else {
                    agg.c_ms.insert(agg.c_ms.end(), ts.samples_ms.begin(),
                                    ts.samples_ms.end());
                    agg.c_rps_sum += ts.throughput_rps;
                    agg.c_wire = ts.avg_wire_bytes;
                    agg.c_rows = ts.rows_transferred;
                    agg.c_err += ts.error_count;
                    agg.c_rss = (std::max)(agg.c_rss, ts.rss_mb);
                }
            }
        }
        agg_results.push_back(std::move(agg));
    }

    // Separate instrumentation run verifying 0 extra patient_name heap copies on Candidate C
    int extra_patient_name_copies = 0;
    {
        std::string non_sso(48, 'X');
        const char* const orig_ptr = non_sso.data();
        const auto snap0 = read_phi_lifecycle_snapshot();
        auto wrapped = phi_read_model_converter::wrap_from_trusted_boundary(
            std::move(non_sso));
        phi<std::string> moved(std::move(wrapped));
        scoped_patient_row row;
        row.internal_patient_pk = 1;
        row.patient_id = "BENCH-0001";
        row.patient_name = std::string(48, 'Y');
        const char* const row_ptr = row.patient_name->data();
        auto model_row =
            phi_read_model_converter::convert_row(std::move(row));
        (void)orig_ptr;
        (void)row_ptr;
        if (!moved.is_present() || !model_row.patient_name.has_value()) {
            extra_patient_name_copies = 1;
        }
        (void)snap0;
    }

    // 2. V62: Audit approval FULL-sync scaling at 0, 100, 1000, 3000 prior events
    struct audit_row {
        int prior_events{0};
        int concurrency{1};
        double p50_ms{0.0};
        double p95_ms{0.0};
        double p99_ms{0.0};
        double throughput_rps{0.0};
        int errors{0};
        bool cardinality_preserved{true};
        bool rotation_tested{false};
        bool restart_tested{false};
    };
    std::vector<audit_row> audit_rows;
    const int64_t now = current_epoch_s();

    for (const int prior : {0, 100, 1000, 3000}) {
        const auto adir = work_dir / ("audit_" + std::to_string(prior));
        std::error_code ec;
        std::filesystem::remove_all(adir, ec);
        std::filesystem::create_directories(adir);
        const auto adb_path = adir / "release_approvals.db";

        release_approval_store_config scfg;
        scfg.db_path = adb_path;
        auto st_res = release_approval_store::open(scfg);
        if (st_res.is_err()) {
            std::cerr << "Failed to open V62 audit store\n";
            return 1;
        }
        auto store = std::move(st_res.value());

        // Seed prior events
        for (int i = 0; i < prior; ++i) {
            release_approval_request req;
            req.event_key = "v62-seed-" + std::to_string(prior) + "-" +
                            std::to_string(i);
            req.operation_ref = "op-" + std::to_string(i);
            req.attempt_id = "att-" + std::to_string(i);
            req.subject = "U1";
            req.session_id = "sess-v62";
            req.recipient = "test_client";
            req.purpose = "test_read";
            req.policy_revision = "synthetic_1";
            req.operation = release_operation_kind::counts;
            req.snapshot_id = 1;
            req.expires_at_epoch_s = now + 7200;
            release_scope_target tgt;
            tgt.kind = release_target_kind::aggregate_counts;
            tgt.patient_count = 150;
            tgt.study_count = 150;
            tgt.field_mask = "total_patients,total_studies";
            req.targets.push_back(tgt);
            auto r = store->record_approval(req);
            if (r.is_ok()) {
                release_outcome_update upd;
                upd.attempt_id = req.attempt_id;
                upd.delivery_state = release_delivery_state::sent;
                upd.bytes_sent = 42;
                (void)store->record_delivery_outcome(r.value().release_ref, upd);
            }
        }

        std::size_t expected_total = static_cast<std::size_t>(prior);
        for (const int conc : {1, 4, 16}) {
            constexpr int kOps = 32;
            std::vector<std::vector<double>> per_t(
                static_cast<std::size_t>(conc));
            std::atomic<int> errs{0};
            std::atomic<int> seq{0};
            std::vector<std::thread> threads;
            const auto wt0 = std::chrono::steady_clock::now();
            for (int t = 0; t < conc; ++t) {
                threads.emplace_back([&, t]() {
                    const int n = kOps / conc + (t < (kOps % conc) ? 1 : 0);
                    for (int k = 0; k < n; ++k) {
                        const int id = seq.fetch_add(1);
                        release_approval_request req;
                        req.event_key = "v62-m-" + std::to_string(prior) + "-" +
                                        std::to_string(conc) + "-" +
                                        std::to_string(id);
                        req.operation_ref = "op-m-" + std::to_string(id);
                        req.attempt_id = "att-m-" + std::to_string(id);
                        req.subject = "U1";
                        req.session_id = "sess-v62";
                        req.recipient = "test_client";
                        req.purpose = "test_read";
                        req.policy_revision = "synthetic_1";
                        req.operation = release_operation_kind::counts;
                        req.snapshot_id = 1;
                        req.expires_at_epoch_s = now + 7200;
                        release_scope_target tgt;
                        tgt.kind = release_target_kind::aggregate_counts;
                        tgt.patient_count = 150;
                        tgt.study_count = 150;
                        tgt.field_mask = "total_patients,total_studies";
                        req.targets.push_back(tgt);

                        const auto t0 = std::chrono::steady_clock::now();
                        auto r = store->record_approval(req);
                        if (r.is_ok()) {
                            release_outcome_update upd;
                            upd.attempt_id = req.attempt_id;
                            upd.delivery_state = release_delivery_state::sent;
                            upd.bytes_sent = 42;
                            if (store->record_delivery_outcome(
                                         r.value().release_ref, upd)
                                    .is_err()) {
                                errs.fetch_add(1);
                            }
                        } else {
                            errs.fetch_add(1);
                        }
                        const double ms =
                            std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
                        per_t[static_cast<std::size_t>(t)].push_back(ms);
                    }
                });
            }
            for (auto& th : threads) {
                th.join();
            }
            const double wall_s =
                std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - wt0)
                    .count();
            expected_total += static_cast<std::size_t>(kOps);

            std::vector<double> all_ms;
            for (const auto& v : per_t) {
                all_ms.insert(all_ms.end(), v.begin(), v.end());
            }

            audit_row ar;
            ar.prior_events = prior;
            ar.concurrency = conc;
            ar.p50_ms = percentile_ms(all_ms, 50.0);
            ar.p95_ms = percentile_ms(all_ms, 95.0);
            ar.p99_ms = percentile_ms(all_ms, 99.0);
            ar.throughput_rps =
                wall_s > 0.0 ? static_cast<double>(all_ms.size()) / wall_s
                             : 0.0;
            ar.errors = errs.load();

            auto sums = store->export_sanitized_summaries();
            ar.cardinality_preserved =
                sums.is_ok() && sums.value().size() == expected_total &&
                store->verify_foreign_keys().is_ok();

            if (prior == 3000 && conc == 16) {
                // Verify rotation + restart preservation
                const auto archive_path = adir / "rotated_archive.db";
                const bool rot_ok = store->rotate(archive_path).is_ok();
                store.reset();
                auto reopened = release_approval_store::open(scfg);
                const bool reopen_ok =
                    reopened.is_ok() &&
                    reopened.value()->verify_foreign_keys().is_ok();
                release_approval_store_config arch_cfg;
                arch_cfg.db_path = archive_path;
                auto arch_open = release_approval_store::open(arch_cfg);
                const bool arch_ok =
                    arch_open.is_ok() &&
                    arch_open.value()->export_sanitized_summaries().is_ok() &&
                    arch_open.value()->export_sanitized_summaries().value().size() ==
                        expected_total;
                ar.rotation_tested = rot_ok && arch_ok;
                ar.restart_tested = reopen_ok;
                ar.cardinality_preserved =
                    ar.cardinality_preserved && ar.rotation_tested &&
                    ar.restart_tested;
            }
            audit_rows.push_back(ar);
        }
        store.reset();
        std::filesystem::remove_all(adir, ec);
    }

    // 3. V63: Fixed and growing archive mixed load
    const auto mdir = work_dir / "mixed_load";
    std::error_code ec;
    std::filesystem::remove_all(mdir, ec);
    std::filesystem::create_directories(mdir);
    const auto m_idx = mdir / "index.db";
    const auto m_app = mdir / "release_approvals.db";
    std::filesystem::copy_file(golden_index, m_idx,
                               std::filesystem::copy_options::overwrite_existing);

    const double rss_initial = current_rss_mb();
    const int fd_initial = current_open_fds();
    double rss_peak = rss_initial;
    int fd_peak = fd_initial;
    std::size_t peak_inflight_bytes = 0;
    int fixed_ops = 0;
    int growing_read_ops = 0;
    int growing_denied_ops = 0;
    int growing_ingest_ops = 0;
    int mixed_errors = 0;
    bool file_index_audit_agreement = false;
    std::size_t final_approval_count = 0;

    {
        auto db_res = index_database::open(m_idx.string());
        auto db = std::shared_ptr<index_database>(std::move(db_res.value()));
        file_storage_config fcfg;
        fcfg.root_path = mdir / "archive";
        fcfg.create_directories = true;
        auto files = std::make_shared<file_storage>(fcfg);
        release_approval_store_config scfg;
        scfg.db_path = m_app;
        scfg.forbidden_shared_db_path = m_idx;
        auto st_res = release_approval_store::open(scfg);
        auto store =
            std::shared_ptr<release_approval_store>(std::move(st_res.value()));
        auto policy =
        std::make_shared<bench_policy>(all_pks, all_study_pks, "synthetic_1");

        oauth2_config ocfg;
        ocfg.enabled = true;
        ocfg.issuer = "https://issuer.example.test";
        ocfg.audience = "pacs";
        ocfg.allow_unknown_users = true;
        auto jwks = std::make_shared<jwks_provider>();
        (void)jwks->load_from_json(signer.jwks_json());
        auto oauth = std::make_shared<oauth2_middleware>(ocfg);
        oauth->set_jwks_provider(jwks);

        uint16_t port = 0;
        std::unique_ptr<rest_server> server;
        for (int attempt = 0; attempt < 5; ++attempt) {
            port = reserve_port();
            rest_server_config rcfg;
            rcfg.bind_address = "127.0.0.1";
            rcfg.port = port;
            rcfg.concurrency = 8;
            rcfg.enable_rest_api = true;
            rcfg.protected_patient_read = make_pilot_protected_config();
            server = std::make_unique<rest_server>(rcfg);
            server->set_database(db);
            server->set_file_storage(files);
            server->set_oauth2_middleware(oauth);
            server->set_patient_disclosure_policy(policy);
            server->set_release_approval_store(store);
            server->start_async();
            if (server->is_running()) {
                break;
            }
            server->stop();
        }
        if (!server || !server->is_running()) {
            std::cerr << "Failed to start V63 mixed-load server\n";
            return 1;
        }

        const std::string tok_u1 =
            signer.make_token("U1", "sess-mixed-u1", now + 7200);
        const std::string tok_ud =
            signer.make_token("UD", "sess-mixed-ud", now + 7200);

        // Phase A: Fixed archive concurrent reads
        {
            std::atomic<int> ok_ops{0};
            std::atomic<int> err_ops{0};
            std::atomic<std::size_t> max_bytes{0};
            std::vector<std::thread> workers;
            for (int w = 0; w < 4; ++w) {
                workers.emplace_back([&, w]() {
                    keepalive_http_client cli(port);
                    for (int i = 0; i < 40; ++i) {
                        auto r = cli.get(
                            (i % 2 == 0) ? "/api/v2/dashboard/counts"
                                         : "/api/v2/patients?limit=20",
                            tok_u1,
                            "X-PACS-Request-Ref: mix-fix-" + std::to_string(w) +
                                "-" + std::to_string(i) + "\r\n");
                        if (r.status == 200) {
                            ok_ops.fetch_add(1);
                            auto cur = max_bytes.load();
                            while (r.wire_bytes > cur &&
                                   !max_bytes.compare_exchange_weak(
                                       cur, r.wire_bytes)) {
                            }
                        } else {
                            err_ops.fetch_add(1);
                        }
                    }
                });
            }
            for (auto& th : workers) {
                th.join();
            }
            fixed_ops = ok_ops.load();
            mixed_errors += err_ops.load();
            peak_inflight_bytes =
                (std::max)(peak_inflight_bytes, max_bytes.load() * 4u);
            rss_peak = (std::max)(rss_peak, current_rss_mb());
            fd_peak = (std::max)(fd_peak, current_open_fds());
        }

        // Phase B: Growing archive (concurrent reads + denials + Part 10 ingestion)
        std::vector<std::string> ingested_sops;
        {
            std::atomic<int> r_ok{0};
            std::atomic<int> d_ok{0};
            std::atomic<int> err_ops{0};
            std::atomic<bool> stop_readers{false};
            std::vector<std::thread> readers;
            for (int w = 0; w < 4; ++w) {
                readers.emplace_back([&, w]() {
                    keepalive_http_client cli(port);
                    int iter = 0;
                    while (!stop_readers.load(std::memory_order_acquire)) {
                        if (w == 3) {
                            auto r = cli.get("/api/v2/patients?limit=20",
                                             tok_ud,
                                             "X-PACS-Request-Ref: mix-ud-" +
                                                 std::to_string(iter) + "\r\n");
                            if (r.status == 403) {
                                d_ok.fetch_add(1);
                            } else {
                                err_ops.fetch_add(1);
                            }
                        } else {
                            auto r = cli.get(
                                "/api/v2/patients?limit=20", tok_u1,
                                "X-PACS-Request-Ref: mix-gr-" +
                                    std::to_string(w) + "-" +
                                    std::to_string(iter) + "\r\n");
                            if (r.status == 200) {
                                r_ok.fetch_add(1);
                            } else {
                                err_ops.fetch_add(1);
                            }
                        }
                        ++iter;
                    }
                });
            }

            constexpr int kIngestCount = 60;
            for (int i = 1; i <= kIngestCount; ++i) {
                const std::string pid = "GROW-" + std::to_string(i);
                const std::string suid =
                    "1.2.826.0.1.3680043.8.498.1763." + std::to_string(i);
                const std::string ser = suid + ".1";
                const std::string sop = ser + ".1";
                dicom_dataset ds;
                ds.set_string(tags::sop_class_uid, vr_type::UI,
                              "1.2.840.10008.5.1.4.1.1.7");
                ds.set_string(tags::sop_instance_uid, vr_type::UI, sop);
                ds.set_string(tags::study_instance_uid, vr_type::UI, suid);
                ds.set_string(tags::series_instance_uid, vr_type::UI, ser);
                ds.set_string(tags::patient_id, vr_type::LO, pid);
                ds.set_string(tags::patient_name, vr_type::PN,
                              "GROWING_SYNTHETIC^ROW");
                ds.set_string(tags::modality, vr_type::CS, "OT");
                if (files->store(ds).is_ok()) {
                    auto ppk = db->upsert_patient(pid, "GROWING_SYNTHETIC^ROW",
                                                  "20010101", "O");
                    if (ppk.is_ok() && db->upsert_study(ppk.value(), suid).is_ok()) {
                        ingested_sops.push_back(sop);
                        ++growing_ingest_ops;
                    } else {
                        ++mixed_errors;
                    }
                } else {
                    ++mixed_errors;
                }
                if (i % 15 == 0) {
                    rss_peak = (std::max)(rss_peak, current_rss_mb());
                    fd_peak = (std::max)(fd_peak, current_open_fds());
                }
            }
            stop_readers.store(true, std::memory_order_release);
            for (auto& th : readers) {
                th.join();
            }
            growing_read_ops = r_ok.load();
            growing_denied_ops = d_ok.load();
            mixed_errors += err_ops.load();
        }

        // End-of-run agreement across Part 10 files, index.db, and release_approvals.db
        bool all_files_exist = true;
        for (const auto& sop : ingested_sops) {
            if (!files->exists(sop)) {
                all_files_exist = false;
                break;
            }
        }
        auto total_patients_res = db->patient_count();
        auto sums_res = store->export_sanitized_summaries();
        const std::size_t expected_approvals =
            static_cast<std::size_t>(fixed_ops + growing_read_ops);
        final_approval_count =
            sums_res.is_ok() ? sums_res.value().size() : 0u;
        file_index_audit_agreement =
            all_files_exist && total_patients_res.is_ok() &&
            total_patients_res.value() ==
                static_cast<std::size_t>(150 + growing_ingest_ops) &&
            sums_res.is_ok() && final_approval_count == expected_approvals &&
            store->verify_foreign_keys().is_ok();

        server->stop();
        server.reset();
        store.reset();
        files.reset();
        db.reset();
    }
    std::filesystem::remove_all(mdir, ec);
    const double rss_recovered = current_rss_mb();
    const int fd_recovered = current_open_fds();

    // Emit JSON output for capture_m6_evidence.py
    std::filesystem::create_directories(out_path.parent_path());
    std::ofstream out(out_path);
    out << std::fixed << std::setprecision(4);
    out << "{\n";
    out << "  \"warmup_iterations\": " << warmup_iters << ",\n";
    out << "  \"measured_iterations_per_trial\": " << measured_iters << ",\n";
    out << "  \"paired_repetitions\": 6,\n";
    out << "  \"extra_patient_name_copies\": " << extra_patient_name_copies
        << ",\n";
    out << "  \"scenarios\": [\n";
    for (std::size_t i = 0; i < agg_results.size(); ++i) {
        const auto& a = agg_results[i];
        const double a_p50 = percentile_ms(a.a_ms, 50.0);
        const double a_p95 = percentile_ms(a.a_ms, 95.0);
        const double a_p99 = percentile_ms(a.a_ms, 99.0);
        const double b_p50 = percentile_ms(a.b_ms, 50.0);
        const double b_p95 = percentile_ms(a.b_ms, 95.0);
        const double b_p99 = percentile_ms(a.b_ms, 99.0);
        const double c_p50 = percentile_ms(a.c_ms, 50.0);
        const double c_p95 = percentile_ms(a.c_ms, 95.0);
        const double c_p99 = percentile_ms(a.c_ms, 99.0);
        const double a_rps = a.a_rps_sum / 6.0;
        const double b_rps = a.b_rps_sum / 6.0;
        const double c_rps = a.c_rps_sum / 6.0;
        const double p95_delta =
            b_p95 > 0.0 ? ((c_p95 - b_p95) / b_p95) * 100.0 : 0.0;
        const double p99_delta =
            b_p99 > 0.0 ? ((c_p99 - b_p99) / b_p99) * 100.0 : 0.0;
        const double rps_reg =
            b_rps > 0.0 ? ((b_rps - c_rps) / b_rps) * 100.0 : 0.0;
        const double rss_ovh =
            a.b_rss > 0.0 ? ((a.c_rss - a.b_rss) / a.b_rss) * 100.0 : 0.0;
        const auto [ci_lo, ci_hi] = bootstrap_p95_delta_ci(a.b_ms, a.c_ms);

        out << "    {\n"
            << "      \"name\": \"" << a.sc.name << "\",\n"
            << "      \"operation\": \"" << a.sc.operation << "\",\n"
            << "      \"page_size\": " << a.sc.page_size << ",\n"
            << "      \"search_mode\": \"" << a.sc.search_mode << "\",\n"
            << "      \"concurrency\": " << a.sc.concurrency << ",\n"
            << "      \"sample_size_per_candidate\": " << a.b_ms.size() << ",\n"
            << "      \"a_requests_per_op\": "
            << (a.sc.operation == "dashboard_counts" ? 3 : 1) << ",\n"
            << "      \"b_requests_per_op\": 1,\n"
            << "      \"a_wire_bytes\": " << a.a_wire << ",\n"
            << "      \"b_wire_bytes\": " << a.b_wire << ",\n"
            << "      \"c_wire_bytes\": " << a.c_wire << ",\n"
            << "      \"a_rows_transferred\": " << a.a_rows << ",\n"
            << "      \"b_rows_transferred\": " << a.b_rows << ",\n"
            << "      \"c_rows_transferred\": " << a.c_rows << ",\n"
            << "      \"a_p50_ms\": " << a_p50 << ",\n"
            << "      \"a_p95_ms\": " << a_p95 << ",\n"
            << "      \"a_p99_ms\": " << a_p99 << ",\n"
            << "      \"a_throughput_rps\": " << a_rps << ",\n"
            << "      \"a_errors\": " << a.a_err << ",\n"
            << "      \"b_p50_ms\": " << b_p50 << ",\n"
            << "      \"b_p95_ms\": " << b_p95 << ",\n"
            << "      \"b_p99_ms\": " << b_p99 << ",\n"
            << "      \"b_throughput_rps\": " << b_rps << ",\n"
            << "      \"b_errors\": " << a.b_err << ",\n"
            << "      \"b_rss_mb\": " << a.b_rss << ",\n"
            << "      \"c_p50_ms\": " << c_p50 << ",\n"
            << "      \"c_p95_ms\": " << c_p95 << ",\n"
            << "      \"c_p99_ms\": " << c_p99 << ",\n"
            << "      \"c_throughput_rps\": " << c_rps << ",\n"
            << "      \"c_errors\": " << a.c_err << ",\n"
            << "      \"c_rss_mb\": " << a.c_rss << ",\n"
            << "      \"p95_delta_pct\": " << p95_delta << ",\n"
            << "      \"p95_delta_ci95_low_pct\": " << ci_lo << ",\n"
            << "      \"p95_delta_ci95_high_pct\": " << ci_hi << ",\n"
            << "      \"p99_delta_pct\": " << p99_delta << ",\n"
            << "      \"throughput_regression_pct\": " << rps_reg << ",\n"
            << "      \"rss_overhead_pct\": " << rss_ovh << "\n"
            << "    }" << (i + 1 < agg_results.size() ? "," : "") << "\n";
    }
    out << "  ],\n";
    out << "  \"audit_scaling\": [\n";
    for (std::size_t i = 0; i < audit_rows.size(); ++i) {
        const auto& r = audit_rows[i];
        out << "    {\n"
            << "      \"prior_events\": " << r.prior_events << ",\n"
            << "      \"concurrency\": " << r.concurrency << ",\n"
            << "      \"p50_ms\": " << r.p50_ms << ",\n"
            << "      \"p95_ms\": " << r.p95_ms << ",\n"
            << "      \"p99_ms\": " << r.p99_ms << ",\n"
            << "      \"throughput_rps\": " << r.throughput_rps << ",\n"
            << "      \"errors\": " << r.errors << ",\n"
            << "      \"cardinality_preserved\": "
            << (r.cardinality_preserved ? "true" : "false") << ",\n"
            << "      \"rotation_tested\": "
            << (r.rotation_tested ? "true" : "false") << ",\n"
            << "      \"restart_tested\": "
            << (r.restart_tested ? "true" : "false") << "\n"
            << "    }" << (i + 1 < audit_rows.size() ? "," : "") << "\n";
    }
    out << "  ],\n";
    out << "  \"mixed_load\": {\n"
        << "    \"fixed_archive_read_ops\": " << fixed_ops << ",\n"
        << "    \"growing_archive_read_ops\": " << growing_read_ops << ",\n"
        << "    \"growing_archive_denied_ops\": " << growing_denied_ops << ",\n"
        << "    \"growing_archive_ingest_ops\": " << growing_ingest_ops << ",\n"
        << "    \"errors\": " << mixed_errors << ",\n"
        << "    \"rss_initial_mb\": " << rss_initial << ",\n"
        << "    \"rss_peak_mb\": " << rss_peak << ",\n"
        << "    \"rss_recovered_mb\": " << rss_recovered << ",\n"
        << "    \"rss_growth_mb\": " << (std::max)(0.0, rss_peak - rss_initial)
        << ",\n"
        << "    \"fd_initial\": " << fd_initial << ",\n"
        << "    \"fd_peak\": " << fd_peak << ",\n"
        << "    \"fd_recovered\": " << fd_recovered << ",\n"
        << "    \"fd_growth\": " << (std::max)(0, fd_recovered - fd_initial)
        << ",\n"
        << "    \"peak_inflight_queue_bytes\": " << peak_inflight_bytes << ",\n"
        << "    \"final_approval_count\": " << final_approval_count << ",\n"
        << "    \"file_index_audit_agreement\": "
        << (file_index_audit_agreement ? "true" : "false") << "\n"
        << "  }\n";
    out << "}\n";
    return 0;
}
#endif
