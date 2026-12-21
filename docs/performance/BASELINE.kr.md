---
doc_id: "PAC-PERF-007"
doc_title: "PACS System 성능 기준선"
doc_version: "1.0.0"
doc_date: "2026-12-21"
doc_status: "Released"
project: "pacs_system"
category: "PERF"
---

# PACS System 성능 기준선

> **SSOT**: This document is the single source of truth for **PACS System 성능 기준선**.

> **언어:** [English](BASELINE.md) | **한국어**

**기준 커밋:** `ce195816` (`2026-12-20`, 이슈 `#1366`–`#1368`)
**범위:** 통합 런타임 최적화 기준선 (DIMSE/PDU 제로카피, 딕셔너리 락프리 조회, 코덱, SQLite WAL 읽기 풀 + Prepared Statement LRU 캐시, Tier 0–4 / `thread_system` `1e025c97` 재측정 결과).

---

## 목차

- [테스트 환경](#테스트-환경)
- [Post-Tier-4 재측정 기준선 (`2026-12-20`, `ce195816`)](#post-tier-4-재측정-기준선-2026-12-20-ce195816)
- [Tier 5 최적화 전후 비교 (`#1366`–`#1368`)](#tier-5-최적화-전후-비교-13661368)
- [최적화 요약](#최적화-요약)
- [스레드 마이그레이션 임계값 및 과거 보고서](#스레드-마이그레이션-임계값-및-과거-보고서)

---

## 테스트 환경

| 항목 | 사양 |
|------|------|
| 플랫폼 | macOS ARM64 |
| 컴파일러 | AppleClang 21.0.0 (`-O3 -DNDEBUG -std=c++20`) |
| 코덱 | OpenJPEG 2.5.3, OpenJPH 0.30.1 |
| 스토리지 | SQLite 3.54.0 |
| 에코시스템 (Post-Tier-4) | `common_system` `31978e90`, `thread_system` `1e025c97`, `container_system` `6d315e3e`, `logger_system` `aa67751e`, `database_system` `720ddf57`, `monitoring_system` `d6a8a073`, `network_system` `6cfb13a4` |

---

## Post-Tier-4 재측정 기준선 (`2026-12-20`, `ce195816`)

Tier 0–4 의존성을 업데이트하고 `thread_pool_adapter` 및 `executor_adapter`를 `inline_callable_job`(SOUP 고정 `thread_system` `6dd5c9e8`과 `1e025c97` 모두와 호환되는 단일 할당 `kcenon::thread::job` 서브클래스)으로 전환한 후 Clean Release(`-O3 -DNDEBUG -std=c++20`)에서 재측정한 결과입니다:

| 벤치마크 | 최적화 이전 (`origin/main`) | Post-Tier-4 (`ce195816`, `1e025c97`) | 속도 향상 | 비고 |
|----------|----------------------------|--------------------------------------|-----------|------|
| `dimse_encode_explicit_1mb` | 125.188 us | 24.960 us (24.96 us) | 5.02x | #1366 제로카피 `encode_into` |
| `dimse_encode_pdus_1mb` | 250.534 us | 52.326 us | 4.79x | #1366 `pdu_buffer_pool` + 직접 추가 |
| `dimse_reassemble_1mb` | 162.953 us | 155.841 us | 1.05x | #1366 PDU 디코딩 + 재조립 |
| `file_storage_store_512kb` | 312.486 us | 316.892 us | 0.99x | APFS 쓰기 편차 |
| `file_storage_retrieve_512kb` | 68.608 us | 51.571 us | 1.33x | #1366 이동 반환 |
| `c_echo_single_eps` (`thread_performance_benchmarks`) | 42,442.7 echo/s | 156,891 echo/s | 3.70x | 평균 지연시간 0.005416 ms |
| `c_echo_sustained_mps` (`thread_performance_benchmarks`) | 191,364 msg/s | 177,996 msg/s | 0.93x | 10초 지속 루프 |
| `dict_find_20tags_single` | 0.376 us | 0.073 us | 5.15x | #1367 락프리 표준 테이블 |
| `dict_find_8threads_total_ms` (8스레드 x 50K x 20 조회) | 564,255.875 us (14.178 Mlookups/s) | 8,900.750 us / 8.90 ms (898.801 Mlookups/s) | 63.39x | #1367 락프리 표준 테이블 |
| `dicom_file_from_bytes_implicit_vr` | 18.524 us | 16.922 us | 1.09x | #1367 직접 VR 캐스트 |
| `rle_encode_512x512_16b` | 351.631 us | 312.496 us | 1.13x | #1367 스택 리터럴 버퍼 |
| `rle_decode_512x512_16b` | 457.042 us | 135.711 us | 3.37x | #1367 일괄 삽입 디코딩 |
| `jp2k_lossless_encode_1024x1024_16b` | 36,513.417 us | 10,140.442 us | 3.60x | #1367 OpenJPEG 스레드 제한 |
| `jp2k_lossless_decode_1024x1024_16b` | 34,341.650 us | 9,417.250 us | 3.65x | #1367 OpenJPEG 스레드 제한 |
| `archive_200_instances_mean_us` | 611.464 us (1,635.419 inst/s) | 430.729 us (2,321.647 inst/s) | 1.42x | #1368 단일 트랜잭션 배치 + 캐시 |
| `sqlite_wal_8r_1w_total_us` (읽기 8 + 쓰기 1) | 396,771.042 us (6,048.829 queries/s) | 365,038.667 us (6,574.646 queries/s) | 1.09x | #1368 WAL 읽기 풀 |
| `thread_pool_adapter_4k_tasks_us` (`inline_callable_job`) | N/A (신규 지표) | 1,551.195 us (2,578.658 Ktasks/s / 2.58M tasks/s) | -- | 4개 워커에서 4,000 작업 |
| `executor_adapter_4k_tasks_us` (`inline_callable_job`) | N/A (신규 지표) | 1,660.944 us (2,408.269 Ktasks/s) | -- | 4개 워커에서 4,000 IJob 작업 |

---

## Tier 5 최적화 전후 비교 (`#1366`–`#1368`)

Tier 0–4 갱신 이전에 `origin/main`과 `perf/tier5-pacs-optimizations`를 비교한 초기 측정 결과입니다:

| 벤치마크 | 최적화 이전 | 초기 Tier 5 최적화 | 속도 향상 | 관련 이슈 |
|----------|------------|-------------------|-----------|-----------|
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

## 최적화 요약

- **#1366 (DIMSE / PDU / 스토리지 제로카피)**: 제자리 `CommandGroupLength` 패치를 사용하는 단일 패스 `dimse_message::encode_into`, 짝수 패딩 임시 복사 없는 사전 크기 지정 `encode_into` 코덱, `encode_dimse_pdus`의 `pdu_buffer_pool` 재사용, `dimse_assembler::add_fragment` 명령 캐싱, 읽기 오프셋 커서 및 `decode_p_data_tf_views` 제로카피 디스패치, `enqueue_request` / `file_storage::retrieve` 이동 시맨틱스, 직접 `dicom_file::save(path, dataset, ts)` 스트리밍.
- **#1367 (딕셔너리 / 코덱 핫 패스)**: `dicom_dictionary::find`에서 불변 PS3.6 표준 딕셔너리 태그용 락프리 조회 테이블, `decode_implicit_vr_le`의 직접 `vr_type` 캐스트, `rle_codec`의 스택 `std::array<uint8_t, 128>` 및 경계 클램프 벌크 `insert`, `jpeg2000_codec`의 `opj_codec_set_threads` 제한 및 픽셀 포맷 루프 호이스팅.
- **#1368 (SQLite 문 캐싱 및 WAL 풀링)**: `sqlite3_busy_timeout` 설정, `SQLITE_STATIC` 바인딩 및 RAII `sqlite3_clear_bindings` 리셋을 갖춘 연결별 스레드 안전 `sqlite_statement_cache` LRU, 제한된 WAL 읽기 전용 연결 풀(`SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOMUTEX`), `instance_archive`의 단일 트랜잭션 배치 처리, 변경 없는 시리즈의 중복 `update_modalities_in_study` 생략.

---

## 스레드 마이그레이션 임계값 및 과거 보고서

`thread_system` 마이그레이션(#154, #160)에서 수립한 통과 임계값입니다:

- **단일 association**: `< 100 ms` (왕복 `< 200 ms`, 순차 연결 `> 10 conn/s`)
- **메시지 처리량**: C-ECHO `> 100 msg/s` (지속 `> 80 msg/s`), C-STORE `> 20 store/s`, 512x512 데이터 전송률 `> 5 MB/s`
- **동시 부하**: 10워커 C-ECHO `> 50 ops/s`, 5워커 C-STORE `> 10 ops/s`, 20개 유지 연결 `> 90%` 성공률
- **정상 종료**: 유휴 `< 1000 ms`, 활성 연결 5개 `< 5000 ms` (실측 107 ms), 부하 중 `< 10000 ms` (실측 110 ms)

과거 스레드 마이그레이션 벤치마크 보고서는 아카이브에 보존되어 있습니다:
- [archive/PERFORMANCE_BASELINE.md](../archive/PERFORMANCE_BASELINE.md)
- [archive/PERFORMANCE_RESULTS.md](../archive/PERFORMANCE_RESULTS.md)
- [BENCHMARKS.kr.md](../BENCHMARKS.kr.md)
