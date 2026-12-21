---
doc_id: "PAC-GUID-035"
doc_title: "SDS - Network V2 모듈"
doc_version: "2.1.0"
doc_date: "2026-12-21"
doc_status: "Released"
project: "pacs_system"
category: "GUID"
---

# SDS - Network V2 모듈

> **SSOT**: This document is the single source of truth for **SDS - Network V2 모듈**.

> **버전:** 2.1.0
> **상위 문서:** [SDS.kr.md](SDS.kr.md)
> **최종 수정일:** 2026-12-21
> **언어:** [English](SDS_NETWORK_V2.md) | **한국어**

---

## 목차

- [1. 개요](#1-개요)
- [2. PDU 버퍼 풀 (DES-NET-006)](#2-pdu-버퍼-풀-des-net-006)
- [3. Accept 워커 (DES-NET-007)](#3-accept-워커-des-net-007)
- [4. DICOM 서버 V2 (DES-NET-008)](#4-dicom-서버-v2-des-net-008)
- [5. Association 핸들러 V2 (DES-NET-009)](#5-association-핸들러-v2-des-net-009)
- [6. 컴포넌트 아키텍처 다이어그램](#6-컴포넌트-아키텍처-다이어그램)
- [7. 추적성](#7-추적성)

---

## 1. 개요

Network V2는 `kcenon::network::facade::tcp_facade` 기반의 Zero-Asio TCP/TLS 전송 계층 위에서 고성능 DICOM 서버와 세션 처리를 제공합니다.

- **Zero-Asio 전송 계층 (`tcp_facade`)**: `kcenon::network::facade::tcp_facade`의 `create_server()`(평문) 및 `detail::make_tls_server()` -> `create_server_secure()`(TLS)를 통해 `i_protocol_server`를 생성합니다.
- **무중단 TLS 인증서 교체 (`reload_tls`)**: `dicom_server_v2::reload_tls(const tls_config&)`는 `detail::reload_tls_server()` -> `i_protocol_server::reload_tls()`로 위임하여 활성 연결을 끊지 않고 락 밖에서 `SSL_CTX`를 생성한 뒤 원자적으로 교체합니다.
- **관심사 분리**: `dicom_association_handler`가 PDU 프레이밍(제로카피 `decode_p_data_tf_views`), 5상태 FSM, RBAC 검사, DIMSE 서비스 디스패치를 담당합니다.
- **메모리 풀링**: `pdu_buffer_pool`을 통해 버퍼/PDV/P-DATA-TF 재할당을 제거합니다.

### V1 대비 V2 개선 사항

| 항목 | V1 (`dicom_server`) | V2 (`dicom_server_v2`) |
|------|---------------------|------------------------|
| **전송 계층** | 수동 소켓 + `accept_worker` | `tcp_facade` -> `i_protocol_server` |
| **스레드 모델** | 연결당 스레드 모델 | 비동기 Zero-Asio I/O + 세션 콜백 |
| **버퍼 관리** | PDU별 할당 | `pdu_buffer_pool` 객체 풀 재사용 |
| **접근 제어** | 미지원 | `access_control_manager` 기반 RBAC |
| **TLS 지원** | 미지원 | TLS 1.2/1.3 (`create_server_secure()`) + 무중단 `reload_tls()` |

---

## 2. PDU 버퍼 풀 (DES-NET-006)

- **헤더/소스**: `include/kcenon/pacs/network/pdu_buffer_pool.h`, `src/network/pdu_buffer_pool.cpp`
- **기본 풀 크기**: `DEFAULT_BUFFER_POOL_SIZE = 256`, `DEFAULT_PDV_POOL_SIZE = 128`, `DEFAULT_PDATA_POOL_SIZE = 64`
- **통계**: `pdu_pool_statistics` (`total_acquisitions`, `pool_hits`, `pool_misses`, `total_releases`, `hit_ratio()`)

---

## 3. Accept 워커 (DES-NET-007)

- **헤더/소스**: `include/kcenon/pacs/network/detail/accept_worker.h`, `src/network/detail/accept_worker.cpp`
- `kcenon::thread::thread_base`를 상속하여 `stop_token` 기반 협력적 종료와 주기적 유지보수 콜백을 지원합니다.

---

## 4. DICOM 서버 V2 (DES-NET-008)

- **헤더/소스**: `include/kcenon/pacs/network/v2/dicom_server_v2.h`, `src/network/v2/dicom_server_v2.cpp`, `include/kcenon/pacs/network/tls_config.h`, `include/kcenon/pacs/network/detail/tls_server.h`, `src/network/detail/tls_server.cpp`

### 무중단 TLS 인증서 교체 흐름 (`reload_tls`)

1. `dicom_server_v2::reload_tls(const tls_config& new_tls)`가 서버 실행 상태, `tls.enabled`, 그리고 `new_tls.verify_peer == config_.tls.verify_peer` 불변성을 확인합니다(런타임 `verify_peer` 변경 거부).
2. `detail::reload_tls_server(*srv, new_tls)`가 디스크의 `cert_path`, `key_path`, `ca_path`를 검증하고 `kcenon::network::tls_policy_config`를 구성합니다.
3. `i_protocol_server::reload_tls(pol)`이 락 밖에서 새 `SSL_CTX`를 빌드하고 원자적으로 교체합니다. 기존 활성 DICOM 연결은 유지되며 이후 새 TLS 핸드셰이크부터 교체된 인증서를 제공합니다.

---

## 5. Association 핸들러 V2 (DES-NET-009)

- **헤더/소스**: `include/kcenon/pacs/network/v2/dicom_association_handler.h`, `src/network/v2/dicom_association_handler.cpp`
- **핸들러 상태**: `idle`, `awaiting_response`, `established`, `releasing`, `closed`
- **주요 기능**: 6바이트 PDU 헤더 프레이밍(최대 64 MB), `decode_p_data_tf_views` 기반 제로카피 PDU 처리, `access_control_manager` 기반 DIMSE 권한 검사, `scp_service` 디스패치.

---

## 6. 컴포넌트 아키텍처 다이어그램

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/diagrams/network-v2-components-dark.svg">
  <img src="assets/diagrams/network-v2-components.svg" alt="tcp_facade 및 reload_tls를 포함한 Network V2 컴포넌트 아키텍처">
</picture>

---

## 7. 추적성

| SDS ID | 설계 요소 | 헤더 파일 | 소스 파일 |
|--------|-----------|-----------|-----------|
| DES-NET-006 | `pdu_buffer_pool` | `include/kcenon/pacs/network/pdu_buffer_pool.h` | `src/network/pdu_buffer_pool.cpp` |
| DES-NET-007 | `accept_worker` | `include/kcenon/pacs/network/detail/accept_worker.h` | `src/network/detail/accept_worker.cpp` |
| DES-NET-008 | `dicom_server_v2` | `include/kcenon/pacs/network/v2/dicom_server_v2.h` | `src/network/v2/dicom_server_v2.cpp` |
| DES-NET-009 | `dicom_association_handler` | `include/kcenon/pacs/network/v2/dicom_association_handler.h` | `src/network/v2/dicom_association_handler.cpp` |
| DES-NET-010 | `tls_config` / `detail::tls_server` | `include/kcenon/pacs/network/tls_config.h`, `include/kcenon/pacs/network/detail/tls_server.h` | `src/network/detail/tls_server.cpp` |
