---
doc_id: "PAC-PERF-006"
doc_title: "PACS System Performance Baseline"
doc_version: "1.0.0"
doc_date: "2026-12-21"
doc_status: "Released"
project: "pacs_system"
category: "PERF"
---

# PACS System Performance Baseline

> **SSOT**: This document is the single source of truth for **PACS System Performance Baseline**.

> **Language:** **English** | [한국어](BASELINE.kr.md)

**Baseline Commit:** `ce195816` (`2026-12-20`, Issues `#1366`–`#1368`)
**Scope:** Consolidated runtime optimization baseline (DIMSE/PDU zero-copy, dictionary lock-free lookup, codecs, SQLite WAL read pool + statement LRU cache, and Tier 0–4 / `thread_system` `1e025c97` re-measurement).

---

## Table of Contents

- [Test Environment](#test-environment)
- [Post-Tier-4 Re-measurement Baseline (`2026-12-20`, `ce195816`)](#post-tier-4-re-measurement-baseline-2026-12-20-ce195816)
- [Tier 5 Pre/Post Optimization Comparison (`#1366`–`#1368`)](#tier-5-prepost-optimization-comparison-13661368)
- [Optimization Summary](#optimization-summary)
- [Thread Migration Thresholds and Historical Reports](#thread-migration-thresholds-and-historical-reports)

---

## Test Environment

| Component | Specification |
|-----------|---------------|
| Platform | macOS ARM64 |
| Compiler | AppleClang 21.0.0 (`-O3 -DNDEBUG -std=c++20`) |
| Codecs | OpenJPEG 2.5.3, OpenJPH 0.30.1 |
| Storage | SQLite 3.54.0 |
| Ecosystem (Post-Tier-4) | `common_system` `31978e90`, `thread_system` `1e025c97`, `container_system` `6d315e3e`, `logger_system` `aa67751e`, `database_system` `720ddf57`, `monitoring_system` `d6a8a073`, `network_system` `6cfb13a4` |

---

## Post-Tier-4 Re-measurement Baseline (`2026-12-20`, `ce195816`)

Clean Release (`-O3 -DNDEBUG -std=c++20`) re-measurement after updating Tier 0–4 dependencies and switching `thread_pool_adapter` and `executor_adapter` to `inline_callable_job` (single-allocation `kcenon::thread::job` subclass compatible with both SOUP-pinned `thread_system` `6dd5c9e8` and `1e025c97`):

| Benchmark | Pre-Optimization (`origin/main`) | Post-Tier-4 (`ce195816`, `1e025c97`) | Speedup | Notes |
|-----------|----------------------------------|--------------------------------------|---------|-------|
| `dimse_encode_explicit_1mb` | 125.188 us | 24.960 us (24.96 us) | 5.02x | #1366 zero-copy `encode_into` |
| `dimse_encode_pdus_1mb` | 250.534 us | 52.326 us | 4.79x | #1366 `pdu_buffer_pool` + direct append |
| `dimse_reassemble_1mb` | 162.953 us | 155.841 us | 1.05x | #1366 PDU decode + reassembly |
| `file_storage_store_512kb` | 312.486 us | 316.892 us | 0.99x | APFS write variance |
| `file_storage_retrieve_512kb` | 68.608 us | 51.571 us | 1.33x | #1366 move return |
| `c_echo_single_eps` (`thread_performance_benchmarks`) | 42,442.7 echo/s | 156,891 echo/s | 3.70x | 0.005416 ms mean latency |
| `c_echo_sustained_mps` (`thread_performance_benchmarks`) | 191,364 msg/s | 177,996 msg/s | 0.93x | Sustained 10s loop |
| `dict_find_20tags_single` | 0.376 us | 0.073 us | 5.15x | #1367 lock-free standard table |
| `dict_find_8threads_total_ms` (8T x 50K x 20 lookups) | 564,255.875 us (14.178 Mlookups/s) | 8,900.750 us / 8.90 ms (898.801 Mlookups/s) | 63.39x | #1367 lock-free standard table |
| `dicom_file_from_bytes_implicit_vr` | 18.524 us | 16.922 us | 1.09x | #1367 direct VR cast |
| `rle_encode_512x512_16b` | 351.631 us | 312.496 us | 1.13x | #1367 stack literal buffer |
| `rle_decode_512x512_16b` | 457.042 us | 135.711 us | 3.37x | #1367 bulk insert decode |
| `jp2k_lossless_encode_1024x1024_16b` | 36,513.417 us | 10,140.442 us | 3.60x | #1367 bounded OpenJPEG threads |
| `jp2k_lossless_decode_1024x1024_16b` | 34,341.650 us | 9,417.250 us | 3.65x | #1367 bounded OpenJPEG threads |
| `archive_200_instances_mean_us` | 611.464 us (1,635.419 inst/s) | 430.729 us (2,321.647 inst/s) | 1.42x | #1368 single-tx batch + cache |
| `sqlite_wal_8r_1w_total_us` (8 readers + 1 writer) | 396,771.042 us (6,048.829 queries/s) | 365,038.667 us (6,574.646 queries/s) | 1.09x | #1368 WAL read pool |
| `thread_pool_adapter_4k_tasks_us` (`inline_callable_job`) | N/A (new metric) | 1,551.195 us (2,578.658 Ktasks/s / 2.58M tasks/s) | -- | 4,000 tasks across 4 workers |
| `executor_adapter_4k_tasks_us` (`inline_callable_job`) | N/A (new metric) | 1,660.944 us (2,408.269 Ktasks/s) | -- | 4,000 IJob tasks across 4 workers |

---

## Tier 5 Pre/Post Optimization Comparison (`#1366`–`#1368`)

Initial out-of-tree measurement comparing `origin/main` against `perf/tier5-pacs-optimizations` prior to the Tier 0–4 refresh:

| Benchmark | Pre-Optimization | Initial Tier 5 Optimized | Speedup | Related Issue |
|-----------|------------------|--------------------------|---------|---------------|
| `dimse_encode_explicit_1mb` | 125.188 us | 24.062 us | 5.20x | #1366 |
| `dimse_encode_pdus_1mb` (16 KB max PDU) | 250.534 us | 52.464 us | 4.78x | #1366 |
| `dimse_reassemble_1mb` | 162.953 us | 158.556 us | 1.03x | #1366 |
| `file_storage_store_512kb` | 312.486 us | 308.083 us | 1.01x | #1366 |
| `file_storage_retrieve_512kb` | 68.608 us | 50.200 us | 1.37x | #1366 |
| `c_echo_single_eps` | 42,442.7 echo/s | 87,586.1 echo/s | 2.06x | #1366 |
| `c_echo_sustained_mps` | 191,364 msg/s | 192,557 msg/s | 1.01x | #1366 |
| `dict_find_20tags_single` | 0.376 us | 0.077 us | 4.88x | #1367 |
| `dict_find_8threads_total_ms` | 564,255.875 us (14.178 Mlookups/s) | 7,251.292 us (1,103.252 Mlookups/s) | 77.81x | #1367 |
| `dicom_file_from_bytes_implicit_vr` | 18.524 us | 16.452 us | 1.13x | #1367 |
| `rle_encode_512x512_16b` | 351.631 us | 309.129 us | 1.14x | #1367 |
| `rle_decode_512x512_16b` | 457.042 us | 135.421 us | 3.37x | #1367 |
| `jp2k_lossless_encode_1024x1024_16b` | 36,513.417 us | 8,620.058 us | 4.24x | #1367 |
| `jp2k_lossless_decode_1024x1024_16b` | 34,341.650 us | 8,287.092 us | 4.14x | #1367 |
| `archive_200_instances_mean_us` | 611.464 us (1,635.419 inst/s) | 493.676 us (2,025.618 inst/s) | 1.24x | #1368 |
| `sqlite_wal_8r_1w_total_us` | 396,771.042 us (6,048.829 queries/s) | 299,689.708 us (8,008.283 queries/s) | 1.32x | #1368 |

---

## Optimization Summary

- **#1366 (DIMSE / PDU / Storage Zero-Copy)**: Single-pass `dimse_message::encode_into` with in-place `CommandGroupLength` patching, pre-sized `encode_into` codecs without even-padding temporary copies, `pdu_buffer_pool` reuse in `encode_dimse_pdus`, `dimse_assembler::add_fragment` command caching, read-offset cursor + `decode_p_data_tf_views` zero-copy dispatch, move semantics on `enqueue_request` / `file_storage::retrieve`, and direct `dicom_file::save(path, dataset, ts)` streaming.
- **#1367 (Dictionary / Codec Hot Paths)**: Lock-free lookup table for immutable PS3.6 standard dictionary tags in `dicom_dictionary::find`, direct `vr_type` cast in `decode_implicit_vr_le`, stack `std::array<uint8_t, 128>` + bounds-clamped bulk `insert` in `rle_codec`, and bounded `opj_codec_set_threads` with hoisted per-pixel format loops in `jpeg2000_codec`.
- **#1368 (SQLite Statement Caching & WAL Pooling)**: `sqlite3_busy_timeout` configuration, per-connection thread-safe `sqlite_statement_cache` LRU with `SQLITE_STATIC` bindings and RAII `sqlite3_clear_bindings` reset, bounded WAL read-only connection pool (`SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOMUTEX`), single-transaction batching in `instance_archive`, and skip of redundant `update_modalities_in_study` updates across unchanged series.

---

## Thread Migration Thresholds and Historical Reports

Pass thresholds established during the `thread_system` migration (#154, #160):

- **Single association**: `< 100 ms` (round-trip `< 200 ms`, sequential `> 10 conn/s`)
- **Message throughput**: C-ECHO `> 100 msg/s` (sustained `> 80 msg/s`), C-STORE `> 20 store/s`, 512x512 data rate `> 5 MB/s`
- **Concurrent load**: 10-worker C-ECHO `> 50 ops/s`, 5-worker C-STORE `> 10 ops/s`, 20 held connections `> 90%` success
- **Graceful shutdown**: idle `< 1000 ms`, 5 active connections `< 5000 ms` (107 ms measured), under load `< 10000 ms` (110 ms measured)

Historical thread-migration benchmark reports are preserved in:
- [archive/PERFORMANCE_BASELINE.md](../archive/PERFORMANCE_BASELINE.md)
- [archive/PERFORMANCE_RESULTS.md](../archive/PERFORMANCE_RESULTS.md)
- [BENCHMARKS.md](../BENCHMARKS.md)
