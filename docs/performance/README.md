---
doc_id: "PAC-GUID-033"
doc_title: "PACS System Performance Documentation"
doc_version: "1.0.0"
doc_date: "2026-04-04"
doc_status: "Released"
project: "pacs_system"
category: "GUID"
---

# PACS System Performance Documentation

> **SSOT**: This document is the single source of truth for **PACS System Performance Documentation**.

This directory contains performance-related documentation for PACS System.

## Documents

### Benchmarks

- [BENCHMARKS.md](../BENCHMARKS.md) - Benchmark suites, targets, recorded results with environment and date, and how to run them
- [BENCHMARKS.kr.md](../BENCHMARKS.kr.md) - Korean version

### Performance Baselines & Reports

- [BASELINE.md](BASELINE.md) - Consolidated 2026-12-20 (`#1366`–`#1368`, `ce195816`) performance baseline (English)
- [BASELINE.kr.md](BASELINE.kr.md) - Consolidated 2026-12-20 (`#1366`–`#1368`, `ce195816`) performance baseline (Korean)
- [archive/PERFORMANCE_BASELINE.md](../archive/PERFORMANCE_BASELINE.md) - Historical thread migration baseline targets (archived)
- [archive/PERFORMANCE_RESULTS.md](../archive/PERFORMANCE_RESULTS.md) - Historical thread migration test results (archived)

## Running Performance Tests

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPACS_BUILD_BENCHMARKS=ON
cmake --build build
cmake --build build --target run_full_benchmarks
```

See [BENCHMARKS.md](../BENCHMARKS.md#running-benchmarks) for the individual suites and targets.
