---
doc_id: "PAC-PERF-003"
doc_title: "Performance Baseline for Thread Migration"
doc_version: "0.3.0"
doc_date: "2026-12-20"
doc_status: "Deprecated"
project: "pacs_system"
category: "PERF"
---

> **Deprecated / Archived**: Historical thread-migration baseline preserved for reference. Consolidated runtime baselines (`#1366`-`#1368`, `2026-12-20`) are maintained in [performance/BASELINE.md](../performance/BASELINE.md).

# Performance Baseline for Thread Migration

> **SSOT**: This document is the single source of truth for **Performance Baseline for Thread Migration**.

**Version:** 0.1.0.0
**Date:** 2024-12-04
**Related Issue:** #154 - Establish performance baseline benchmarks for thread migration

## Overview

This document defines the performance baseline for the PACS system before migrating from direct `std::thread` usage to `thread_system`. These measurements will be used to:

1. Verify migration success (< 5% performance overhead)
2. Identify performance regressions
3. Compare thread_system vs direct std::thread overhead
4. Justify architectural changes

## Benchmark Categories

### 1. Association Establishment Latency

Measures the time to establish DICOM associations.

| Metric | Baseline Target | Description |
|--------|-----------------|-------------|
| Single connection | < 100 ms | TCP + A-ASSOCIATE negotiation |
| Full round-trip | < 200 ms | Connect + Release |
| Connection + C-ECHO | < 150 ms | Connect + Single echo + Release |
| Sequential rate | > 10 conn/s | Rapid sequential connections |

### 2. Message Throughput

Measures message processing rate.

| Metric | Baseline Target | Description |
|--------|-----------------|-------------|
| C-ECHO (single conn) | > 100 msg/s | Verification messages |
| C-ECHO (sustained 10s) | > 80 msg/s | Sustained throughput |
| C-STORE (single conn) | > 20 store/s | Small images (64x64) |
| Data rate (512x512) | > 5 MB/s | Large image transfer |

### 3. Concurrent Load Handling

Measures multi-connection performance.

| Metric | Baseline Target | Description |
|--------|-----------------|-------------|
| Concurrent C-ECHO (10 workers) | > 50 ops/s aggregate | 95% success rate |
| Concurrent C-STORE (5 workers) | > 10 ops/s aggregate | 90% success rate |
| Scalability (1→16 workers) | > 0.9x base rate | No significant degradation |
| Connection saturation (20 held) | > 90% success | Hold + operate |

### 4. Shutdown Time

Measures graceful shutdown performance.

| Metric | Baseline Target | Description |
|--------|-----------------|-------------|
| Idle shutdown | < 1000 ms | No active connections |
| Warmup shutdown | < 2000 ms | After traffic |
| Active connections | < 5000 ms | With held connections |
| Under load | < 10000 ms | During active operations |
| Start-stop cycle | < 500 ms start, < 1000 ms stop | Repeated cycles |

## Running Benchmarks

### Quick Run

```bash
# Build with benchmarks enabled
cmake -B build -DPACS_BUILD_BENCHMARKS=ON -DPACS_BUILD_TESTS=ON
cmake --build build

# Run quick benchmarks (subset)
cmake --build build --target run_quick_benchmarks
```

### Full Run

```bash
# Run all benchmarks
cmake --build build --target run_full_benchmarks
```

### CI Integration

```bash
# Run with JUnit output
cmake --build build --target run_benchmarks_ci

# Results in: build/benchmark_results.xml
```

### Manual Execution

```bash
# Run specific benchmark categories
./build/bin/thread_performance_benchmarks "[benchmark][association]"
./build/bin/thread_performance_benchmarks "[benchmark][throughput]"
./build/bin/thread_performance_benchmarks "[benchmark][concurrent]"
./build/bin/thread_performance_benchmarks "[benchmark][shutdown]"

# Run with verbose output
./build/bin/thread_performance_benchmarks -s -d yes
```

## Baseline Results Template

After running benchmarks, record results in this format:

### Association Establishment

```
Platform: [e.g., macOS ARM64, Ubuntu x64]
Date: [YYYY-MM-DD]
Compiler: [e.g., Apple Clang 15.0, GCC 13.1]

Single connection:     [XX.X] ms (mean), [XX.X] ms (stddev)
Full round-trip:       [XX.X] ms (mean), [XX.X] ms (stddev)
Connect + C-ECHO:      [XX.X] ms (mean)
Sequential rate:       [XX.X] conn/s
```

### Message Throughput

```
C-ECHO throughput:     [XXX.X] msg/s (single connection)
C-ECHO sustained:      [XXX.X] msg/s (10-second test)
C-STORE throughput:    [XX.X] store/s (64x64 images)
Data rate (512x512):   [XX.X] MB/s
```

### Concurrent Load

```
10 workers C-ECHO:     [XXX.X] ops/s aggregate
5 workers C-STORE:     [XX.X] ops/s aggregate
Scalability factor:    [X.XX]x at 16 workers
```

### Shutdown Time

```
Idle shutdown:         [XXX] ms
With 5 connections:    [XXXX] ms
Under load:            [XXXX] ms
```

## Post-Migration Comparison

After thread_system migration (Phase 2-3), benchmarks were run on 2024-12-05.
Full results are documented in [PERFORMANCE_RESULTS.md](PERFORMANCE_RESULTS.md).

The baseline column holds the pass thresholds, not measurements from before the migration, so the
table reports pass or fail rather than a ratio.

| Metric | Baseline Target | After Migration | Status |
|--------|-----------------|-----------------|--------|
| Association latency | < 100 ms | 0.001 ms | ✅ Pass |
| C-ECHO throughput | > 100 msg/s | 89,964 msg/s | ✅ Pass |
| C-STORE throughput | > 20 store/s | 31,759 store/s | ✅ Pass |
| Concurrent operations | > 50 ops/s | 124 ops/s | ✅ Pass |
| Shutdown time (5 active connections) | < 5000 ms | 107 ms | ✅ Pass |
| Memory stability | No leaks | No leaks | ✅ Pass |

**Acceptance Criteria Verification:**
- [x] Performance overhead < 5% - **No regression detected**
- [x] No memory leaks - **Verified**
- [x] Graceful shutdown within 5 seconds - **107 ms with 5 active connections**

## Environment Requirements

### Hardware Recommendations

- CPU: Multi-core (4+ cores recommended for concurrent tests)
- RAM: 8GB+ (for concurrent load tests)
- Network: Localhost testing (no network latency)

### Software Requirements

- C++20 compatible compiler
- CMake 3.20+
- Catch2 v3.4.0+ (fetched automatically)

### Test Isolation

For consistent results:

1. Close unnecessary applications
2. Disable power management features
3. Run multiple iterations for statistical significance
4. Record system load during tests

## Benchmark Implementation Details

### File Structure

```
benchmarks/
└── thread_performance/
    ├── CMakeLists.txt
    ├── benchmark_common.hpp       # Common utilities
    ├── association_benchmark.cpp  # Connection latency tests
    ├── throughput_benchmark.cpp   # Message rate tests
    ├── concurrent_load_benchmark.cpp  # Multi-connection tests
    └── shutdown_benchmark.cpp     # Shutdown time tests
```

### Key Classes

- `benchmark_stats`: Statistics accumulator (mean, stddev, min, max)
- `high_resolution_timer`: Precise timing measurements
- `benchmark_server`: Configurable test server fixture

## Tier 5 Runtime Optimization Results (#1366, #1367, #1368)

Measured out-of-tree on macOS ARM64 (AppleClang 21.0.0, Release `-O3 -DNDEBUG -std=c++20`, OpenJPEG 2.5.3, OpenJPH 0.30.1, SQLite 3.54.0) comparing `origin/main` against branch `perf/tier5-pacs-optimizations`:

| Benchmark | Pre-Optimization (`origin/main`) | Optimized (`HEAD`) | Speedup | Related Issue |
|-----------|----------------------------------|--------------------|---------|---------------|
| `dimse_encode_explicit_1mb` | 125.188 us | 24.062 us | 5.20x | #1366 |
| `dimse_encode_pdus_1mb` (16 KB max PDU) | 250.534 us | 52.464 us | 4.78x | #1366 |
| `dimse_reassemble_1mb` | 162.953 us | 158.556 us | 1.03x | #1366 |
| `file_storage_store_512kb` | 312.486 us | 308.083 us | 1.01x | #1366 |
| `file_storage_retrieve_512kb` | 68.608 us | 50.200 us | 1.37x | #1366 |
| `c_echo_single_eps` (`thread_performance_benchmarks`) | 42,442.7 echo/s | 87,586.1 echo/s | 2.06x | #1366 |
| `c_echo_sustained_mps` (`thread_performance_benchmarks`) | 191,364 msg/s | 192,557 msg/s | 1.01x | #1366 |
| `dict_find_20tags_single` | 0.376 us | 0.077 us | 4.88x | #1367 |
| `dict_find_8threads_total_ms` (8T x 50K x 20 lookups) | 564,255.875 us (14.178 Mlookups/s) | 7,251.292 us (1,103.252 Mlookups/s) | 77.81x | #1367 |
| `dicom_file_from_bytes_implicit_vr` | 18.524 us | 16.452 us | 1.13x | #1367 |
| `rle_encode_512x512_16b` | 351.631 us | 309.129 us | 1.14x | #1367 |
| `rle_decode_512x512_16b` | 457.042 us | 135.421 us | 3.37x | #1367 |
| `jp2k_lossless_encode_1024x1024_16b` | 36,513.417 us | 8,620.058 us | 4.24x | #1367 |
| `jp2k_lossless_decode_1024x1024_16b` | 34,341.650 us | 8,287.092 us | 4.14x | #1367 |
| `archive_200_instances_mean_us` | 611.464 us (1,635.419 inst/s) | 493.676 us (2,025.618 inst/s) | 1.24x | #1368 |
| `sqlite_wal_8r_1w_total_us` (8 readers + 1 writer) | 396,771.042 us (6,048.829 queries/s) | 299,689.708 us (8,008.283 queries/s) | 1.32x | #1368 |

### Optimization Summary

- **#1366 (DIMSE / PDU / Storage Zero-Copy)**: Single-pass `dimse_message::encode_into` with in-place `CommandGroupLength` patching, pre-sized `encode_into` codecs without even-padding temporary copies, `pdu_buffer_pool` reuse in `encode_dimse_pdus`, `dimse_assembler::add_fragment` command caching, read-offset cursor + `decode_p_data_tf_views` zero-copy dispatch, move semantics on `enqueue_request` / `file_storage::retrieve`, and direct `dicom_file::save(path, dataset, ts)` streaming.
- **#1367 (Dictionary / Codec Hot Paths)**: Lock-free lookup table for immutable PS3.6 standard dictionary tags in `dicom_dictionary::find`, direct `vr_type` cast in `decode_implicit_vr_le`, stack `std::array<uint8_t, 128>` + bounds-clamped bulk `insert` in `rle_codec`, and bounded `opj_codec_set_threads` with hoisted per-pixel format loops in `jpeg2000_codec`.
- **#1368 (SQLite Statement Caching & WAL Pooling)**: `sqlite3_busy_timeout` configuration, per-connection thread-safe `sqlite_statement_cache` LRU with `SQLITE_STATIC` bindings and RAII `sqlite3_clear_bindings` reset, bounded WAL read-only connection pool (`SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOMUTEX`), single-transaction batching in `instance_archive`, and skip of redundant `update_modalities_in_study` updates across unchanged series.

### Post-Tier-4 / `thread_system` P0-P3 (`1e025c97`) Re-measurement

Clean Release (`-O3 -DNDEBUG -std=c++20`) re-measurement after updating all Tier 0-4 dependencies (`common_system` `31978e90`, `thread_system` `1e025c97`, `container_system` `6d315e3e`, `logger_system` `aa67751e`, `database_system` `720ddf57`, `monitoring_system` `d6a8a073`, `network_system` `6cfb13a4`) and switching `thread_pool_adapter` and `executor_adapter` to `inline_callable_job` (single-allocation `kcenon::thread::job` subclass compatible with both SOUP-pinned `thread_system` `6dd5c9e8` and `1e025c97`):

| Benchmark | Pre-Optimization (`origin/main`) | Post-Tier-4 (`HEAD`, `1e025c97`) | Speedup | Notes |
|-----------|----------------------------------|----------------------------------|---------|-------|
| `dimse_encode_explicit_1mb` | 125.188 us | 24.960 us | 5.02x | #1366 zero-copy `encode_into` |
| `dimse_encode_pdus_1mb` | 250.534 us | 52.326 us | 4.79x | #1366 `pdu_buffer_pool` + direct append |
| `dimse_reassemble_1mb` | 162.953 us | 155.841 us | 1.05x | #1366 PDU decode + reassembly |
| `file_storage_store_512kb` | 312.486 us | 316.892 us | 0.99x | APFS write variance |
| `file_storage_retrieve_512kb` | 68.608 us | 51.571 us | 1.33x | #1366 move return |
| `c_echo_single_eps` (`thread_performance_benchmarks`) | 42,442.7 echo/s | 156,891 echo/s | 3.70x | 0.005416 ms mean latency |
| `c_echo_sustained_mps` (`thread_performance_benchmarks`) | 191,364 msg/s | 177,996 msg/s | 0.93x | Sustained 10s loop |
| `dict_find_20tags_single` | 0.376 us | 0.073 us | 5.15x | #1367 lock-free standard table |
| `dict_find_8threads_total_ms` (8T x 50K x 20 lookups) | 564,255.875 us (14.178 Mlookups/s) | 8,900.750 us (898.801 Mlookups/s) | 63.39x | #1367 lock-free standard table |
| `dicom_file_from_bytes_implicit_vr` | 18.524 us | 16.922 us | 1.09x | #1367 direct VR cast |
| `rle_encode_512x512_16b` | 351.631 us | 312.496 us | 1.13x | #1367 stack literal buffer |
| `rle_decode_512x512_16b` | 457.042 us | 135.711 us | 3.37x | #1367 bulk insert decode |
| `jp2k_lossless_encode_1024x1024_16b` | 36,513.417 us | 10,140.442 us | 3.60x | #1367 bounded OpenJPEG threads |
| `jp2k_lossless_decode_1024x1024_16b` | 34,341.650 us | 9,417.250 us | 3.65x | #1367 bounded OpenJPEG threads |
| `archive_200_instances_mean_us` | 611.464 us (1,635.419 inst/s) | 430.729 us (2,321.647 inst/s) | 1.42x | #1368 single-tx batch + cache |
| `sqlite_wal_8r_1w_total_us` (8 readers + 1 writer) | 396,771.042 us (6,048.829 queries/s) | 365,038.667 us (6,574.646 queries/s) | 1.09x | #1368 WAL read pool |
| `thread_pool_adapter_4k_tasks_us` (`inline_callable_job`) | N/A (new metric) | 1,551.195 us (2,578.658 Ktasks/s) | -- | 4,000 tasks across 4 workers |
| `executor_adapter_4k_tasks_us` (`inline_callable_job`) | N/A (new metric) | 1,660.944 us (2,408.269 Ktasks/s) | -- | 4,000 IJob tasks across 4 workers |

## Related Issues

- #153 - Epic: Migrate from std::thread to thread_system/network_system
- #155 - Verify thread_system stability and jthread support
- #160 - Performance testing and optimization after thread migration
- #1366 - DIMSE, PDU framing, and storage serialization zero-copy optimizations
- #1367 - Dictionary lock-free lookup, RLE, and JPEG 2000 codec optimizations
- #1368 - SQLite prepared statement LRU cache, WAL read pool, and batch transactions

## Version History

| Version | Date | Changes |
|---------|------|---------|
| 1.0.0 | 2024-12-04 | Initial baseline document |
| 1.1.0 | 2024-12-05 | Added post-migration comparison results |
| 0.2.0 | 2026-12-20 | Added Tier 5 optimization results (#1366, #1367, #1368) |
| 0.3.0 | 2026-12-20 | Added post-Tier-4 and thread_system P0-P3 (1e025c97) re-measurement |

---

*This document is part of the thread_system migration project (Phase 1-3).*
