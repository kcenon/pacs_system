---
doc_id: "PAC-PROJ-009"
doc_title: "패키지 상태 - PACS System"
doc_version: "1.0.0"
doc_date: "2026-09-24"
doc_status: "Accepted"
project: "pacs_system"
category: "PROJ"
---

# 패키지 상태

> **Language:** [English](PACKAGE_STATE.md) | **한국어**

이 문서는 `pacs_system`의 게시 패키지 상태, 저장소의 패키지 메타데이터와 캐노니컬 vcpkg 레지스트리의
관계, 그리고 그 상태를 검증하는 방법을 기록합니다. 결정과 증거는
[#1175](https://github.com/kcenon/pacs_system/issues/1175)에서 추적합니다.

## 결정

| 항목 | 상태 |
|------|------|
| 최신 게시 패키지 | **0.1.0** — 태그 `v0.1.0`, GitHub 릴리스 `v0.1.0` |
| 캐노니컬 vcpkg 포트 | `kcenon-pacs-system` 0.1.0, port-version 11 |
| 캐노니컬 레지스트리 | [kcenon/vcpkg-registry](https://github.com/kcenon/vcpkg-registry) `40632164c62b2256579a27eda228c48b057cbee9` |
| v0.1.0 아카이브 SHA512 | `0db1f80c979f726efc6db5836e626d717297e6e4ead74005973d655ab63e67d093ed89afa402579d53e823a7c1bf5ac350ee199faf2f5b5e2cb70976ed4c282a` |
| v1.0 | 미출시 API 계약 마일스톤입니다. v1.0.0 태그·GitHub 릴리스·레지스트리 버전은 없습니다. 준비 상태는 [#1095](https://github.com/kcenon/pacs_system/issues/1095), 의존성 릴리스 게이트는 [#1164](https://github.com/kcenon/pacs_system/issues/1164)에서 관리합니다. |

실제 릴리스를 준비하기 전까지 저장소의 모든 버전 출처는 0.1.0을 유지합니다:
`CMakeLists.txt`의 `project(... VERSION)`, `Doxyfile`의 `PROJECT_NUMBER`, 루트 `vcpkg.json`의
`version-semver`, 그리고 `vcpkg-ports/kcenon-pacs-system/vcpkg.json`. 다음 명령으로 함께 확인합니다:

```bash
python3 scripts/verify_release_version.py 0.1.0
```

릴리스 워크플로도 태그를 만들기 전에 `version` 입력값으로 같은 검증기를 실행합니다.

## 로컬 오버레이 포트

`vcpkg-ports/kcenon-pacs-system/`은 캐노니컬 레지스트리 포트(`vcpkg.json`, `portfile.cmake`, `usage`)와
바이트 단위로 동일한 사본입니다. 캐노니컬 포트를 먼저 변경한 뒤 여기로 복사하세요.

알려진 캐노니컬 결함: 포트의 `usage` 안내문은 `pacs_system::*` 타겟을 나열하지만, 0.1.0 패키지는
`kcenon::pacs::<component>` 타겟을 export하고 헤더를 `include/pacs/` 아래에 설치합니다.
`pacs_system::*` 이름은 계획된 v1.0 계약에 속합니다. 오버레이는 레지스트리가
[kcenon/vcpkg-registry#104](https://github.com/kcenon/vcpkg-registry/issues/104)에서 정정될 때까지
캐노니컬 안내문을 그대로 유지합니다.

## vcpkg 기능

게시된 포트(`vcpkg-ports/kcenon-pacs-system/vcpkg.json`)는 다음 기능을 제공하며, 모두 기본값은 꺼져 있습니다.

```bash
vcpkg install kcenon-pacs-system[feature1,feature2,...]
```

| 기능 | 기본값 | 설명 | 추가 의존성 | 사전 요구사항 |
|---------|:-------:|-------------|----------|---------------|
| aws | off | 클라우드 기반 PACS 스토리지를 위한 AWS S3 통합 | aws-sdk-cpp (S3) | -- |
| azure | off | 클라우드 기반 PACS 스토리지를 위한 Azure Blob 스토리지 통합 | azure-storage-blobs-cpp | -- |
| codecs | off | 이미지 압축 코덱 (JPEG, JPEG 2000, HTJ2K, JPEG-LS, PNG) | libjpeg-turbo, openjpeg, charls, openjph, libpng | -- |
| rest-api | off | Crow HTTP 프레임워크를 통한 DICOMweb REST API | crow | -- |
| ssl | off | 보안 DICOM association을 위한 TLS/SSL 지원 | openssl | -- |
| storage | off | SQLite3 기반 PACS 스토리지 및 인덱싱 | sqlite3 | -- |
| testing | off | 단위 테스트 및 벤치마크 | gtest, benchmark | -- |

기능 선택 예:

- **최소 설치**: `vcpkg install kcenon-pacs-system`
- **TLS를 포함한 프로덕션**: `vcpkg install kcenon-pacs-system[storage,ssl]`
- **전체 영상 파이프라인**: `vcpkg install kcenon-pacs-system[storage,codecs,ssl,rest-api]`
- **클라우드 배포 (AWS)**: `vcpkg install kcenon-pacs-system[storage,codecs,ssl,aws,rest-api]`

## CMake 타겟 (계획된 v1.0 계약)

계획된 v1.0 계약(#1158)은 0.1.0의 `kcenon::pacs::<component>` 이름을 정규 타겟 `pacs_system::pacs_system`으로
대체합니다. 이 타겟은 필수 및 빌드된 모든 선택적 하위 컴포넌트를 끌어오는 집계 INTERFACE 타겟이므로,
일반적인 소비자에게는 단일 `target_link_libraries` 호출로 충분합니다. 아직 어떤 게시 패키지에도 포함되지
않았으며, 현재 트리의 [소스 설치](#소스-설치)본은 이 타겟을 제공하지만 패키지 버전은 0.1.0으로 보고하므로, v1.0.0이
출시되기 전까지는 `find_package(pacs_system 0.1 REQUIRED)`로 요청하세요. 출시 이후 다운스트림 프로젝트는
다음과 같이 의존합니다:

```cmake
find_package(pacs_system 1.0 REQUIRED)

add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE pacs_system::pacs_system)
```

세밀한 제어가 필요하면 개별 컴포넌트를 링크하세요:

| 컴포넌트 | 타겟 | 제공 기능 |
|-----------|--------|----------|
| Core | `pacs_system::core` | 태그, 데이터셋, Part 10 파일 I/O |
| Encoding | `pacs_system::encoding` | VR 타입, 전송 구문, 코덱 |
| Network | `pacs_system::network` | PDU, association, DIMSE |
| Client | `pacs_system::client` | 작업/라우팅/동기/프리페치 관리자 |
| Services | `pacs_system::services` | SCP/SCU 구현 |
| Security | `pacs_system::security` | RBAC, 익명화, 서명, TLS |
| Storage | `pacs_system::storage` | 파일 스토리지, SQLite, S3/Azure (선택) |
| AI | `pacs_system::ai` | AI 서비스 커넥터 (선택) |
| Monitoring | `pacs_system::monitoring` | 헬스 체크, 메트릭 (선택) |
| Workflow | `pacs_system::workflow` | 자동 프리페치, 스케줄링 (선택) |
| Web | `pacs_system::web` | REST API, DICOMweb (선택) |
| Integration | `pacs_system::integration` | 에코시스템 어댑터 (선택) |

레거시 표기 `kcenon::pacs_system`은 하위 호환성을 위한 별칭으로 유지되지만, 새 코드는
`pacs_system::pacs_system`을 사용해야 합니다.

## 소스 설치

현재 트리를 `find_package(pacs_system)`로 소비하는 지원 경로는 소스 설치입니다
([#1241](https://github.com/kcenon/pacs_system/issues/1241)). 각 생태계 의존성을 하나의 prefix에
독립적으로 설치하고 그 prefix를 대상으로 pacs_system을 빌드하므로, pacs_system export에 나오는 모든 타겟은
설치된 패키지가 정의합니다. `scripts/check-source-install.sh`가 아래 단계를 실행하고, `Source Install`
워크플로(`.github/workflows/source-install.yml`)는 `.github/actions/checkout-kcenon-deps`에 고정된 의존성
SHA로 Ubuntu 24.04에서 이 스크립트를 실행합니다.

1. **서드파티 패키지.** 설치된 의존성 config는 `asio`(고정된 pre-Zero-Asio `network_system` `093691d9` 및 Crow REST API; 업스트림 `network_system` v1.0.0은 Zero-Asio이며 #1164에서 핀 전환 예정), `simdutf`(thread_system),
   `unofficial-sqlite3`(database_system)에 대해 `find_dependency`를 호출합니다. 이 이름은 vcpkg의
   `asio`, `simdutf`, `sqlite3` 포트가 설치하는 패키지 이름입니다. `tests/source_install/vcpkg.json`은
   이들을 생태계가 사용하는 버전으로 고정합니다:

   ```bash
   vcpkg install --x-manifest-root=tests/source_install --x-install-root=<vcpkg_installed>
   ```

   아래 단계는 이 패키지들을 `CMAKE_PREFIX_PATH`로 찾습니다. vcpkg의 toolchain 파일로 구성하지
   마세요. 그러면 각 의존성의 `vcpkg.json`에 대해 manifest 모드가 실행되어, 설치하려는 소스 대신
   레지스트리 포트를 가져옵니다. 나머지 사전 요구사항은 시스템 패키지입니다: C++20 컴파일러,
   CMake 3.20 이상, OpenSSL, zlib, LZ4, ICU, 그리고 JPEG 코덱용 libjpeg-turbo.
2. **생태계 의존성.** common_system, thread_system, container_system, logger_system,
   monitoring_system, network_system, database_system을 pacs_system 체크아웃과 그 상위 디렉터리 밖에
   나란히 체크아웃합니다. `cmake/dependencies.cmake`는 `<NAME>_ROOT`, `../<name>`, `./<name>`에서 찾은
   체크아웃을 설치된 패키지 대신 빌드하기 때문입니다. 각 의존성을 이 순서대로 같은 prefix에 테스트와
   샘플을 끄고 설치합니다(의존성별 옵션은 스크립트에 있습니다). monitoring_system과 database_system은
   선택 사항입니다.

   ```bash
   cmake -S <deps>/<name> -B build/<name> -DCMAKE_BUILD_TYPE=Release \
         -DCMAKE_INSTALL_PREFIX=<prefix> "-DCMAKE_PREFIX_PATH=<prefix>;<vcpkg_installed>/<triplet>"
   cmake --build build/<name> --parallel
   cmake --install build/<name>
   ```

3. **pacs_system.** 저장소 루트를 같은 prefix를 대상으로 구성하고 그 prefix에 설치합니다:

   ```bash
   cmake -S . -B build/pacs_system -DCMAKE_BUILD_TYPE=Release \
         -DCMAKE_INSTALL_PREFIX=<prefix> "-DCMAKE_PREFIX_PATH=<prefix>;<vcpkg_installed>/<triplet>" \
         -DPACS_BUILD_TESTS=OFF -DPACS_BUILD_EXAMPLES=OFF
   cmake --build build/pacs_system --parallel
   cmake --install build/pacs_system
   ```

4. **소비자.** 소비 프로젝트를 같은 `CMAKE_PREFIX_PATH`로 구성합니다. 기준 소비자는
   `tests/cmake_consumer`입니다.

설치된 export는 의존성 패키지가 정의하는 타겟 이름에 링크합니다:

| 의존성 | pacs_system export가 링크하는 타겟 |
|--------|------------------------------------|
| common_system | `kcenon::common_system` |
| container_system | `ContainerSystem::container` (container_system config가 생성) |
| thread_system | `thread_system::thread_base` (thread_system config가 생성하는 별칭) |
| logger_system | `logger_system::logger` |
| network_system | `network_system::network_system` |
| monitoring_system | `monitoring_system::monitoring_system` |
| database_system | `database_system::database_system`, `database_system::integrated_database` |

`pacs_system-config.cmake`는 export를 불러오기 전에 이 패키지마다 `find_dependency`를 호출합니다.

CI용으로 고정된 의존성 SHA의 제약은 다음과 같습니다(고정값 이동은 #1164가 소유합니다):

| 의존성 | 고정 SHA의 제약 | 처리 | 상위 저장소 수정 |
|--------|-----------------|------|------------------|
| network_system `093691d9` | `messaging_session.h` 등 설치된 공개 헤더가 설치되지 않는 `src/internal/` 헤더를 포함 | 스크립트가 `kcenon-network-system` 레지스트리 포트와 같은 방식으로 `src/internal/` 헤더를 `<prefix>/include/internal/`에, `network-core/include/`를 `<prefix>/include/`에 복사하며, 설치된 헤더가 더 이상 필요로 하지 않으면 이 단계를 건너뜀 | [network_system#945](https://github.com/kcenon/network_system/pull/945), [#949](https://github.com/kcenon/network_system/pull/949), [#1177](https://github.com/kcenon/network_system/pull/1177) |
| network_system `093691d9` | `tcp_socket`이 앞선 소켓 쓰기의 완료를 기다리지 않고 다음 쓰기를 시작하므로, 느리게 읽는 수신 측에 PDU가 섞여 전달됨(`docs/SOUP.md`의 SOUP-006) | 체크아웃 액션이 고정 클론에 `patches/network_system/0001-serialize-tcp-socket-writes.patch`를 적용하므로 CI, 소스 설치 검사, 릴리스는 쓰기를 대기열로 처리하는 빌드를 사용함. `kcenon-network-system` 레지스트리 포트에는 이 패치가 없음 | 보고하지 않음 |
| database_system `593a18a7` | `integrated_database`를 빌드하지만 설치도 export도 하지 않음 | pacs_system은 `database_system::integrated_database`가 없는 database_system 패키지를 무시하고(구성 경고) vcpkg 경로와 마찬가지로 database_system 통합 없이 빌드 | [database_system#611](https://github.com/kcenon/database_system/pull/611) |

**형제 디렉터리 빌드는 설치 경로가 아닙니다.** CI는 의존성을 pacs_system 옆에 체크아웃하고 하위
디렉터리로 추가해 빌드합니다. 이 빌드는 개발과 테스트용입니다. 이 빌드에서 common_system,
thread_system, network_system은 패키지 config를 설치하지 않고, database_system과 monitoring_system은
targets 파일 없이 config만 설치하므로, 이 빌드로 만든 설치본은 `find_package(pacs_system)`를 충족할 수
없습니다. 설치 경로로 만들려면 해당 저장소들을 변경해야 하므로, 위의 독립 설치를 사용하세요.

## 루트 매니페스트와 오버레이 의존성 집합

루트 `vcpkg.json`은 현재 소스 트리를, 오버레이는 게시된 `v0.1.0` 아카이브를 빌드합니다. 기본(core)
의존성 집합은 일치합니다: common, container, logger, network, thread 생태계 포트, ICU,
`libjpeg-turbo >= 3.0.2`. 나머지 차이는 의도된 것입니다:

| 차이 | 루트 `vcpkg.json` | 오버레이 포트 | 이유 |
|------|-------------------|---------------|------|
| `vcpkg-cmake`, `vcpkg-cmake-config` | 없음 | host 의존성 | portfile 빌드에서만 필요 |
| `overrides` | 서드파티 정확 고정 | 없음 | vcpkg는 포트의 `overrides`를 무시하며, 루트 고정값은 version-drift 검사에 사용 |
| `rest-api` 기능의 Crow 하한 | `>= 1.3.2` | `>= 1.2.1` | 오버레이는 캐노니컬 포트를 따르고, 루트 빌드는 Crow 1.3.2로 고정 |
| `codecs` 기능의 OpenJPH 하한 | `>= 0.30.1` | `>= 0.21.0` | 루트와 FetchContent는 할당기 및 범용 디코더 정렬 문제가 수정된 0.30.1을 사용하며, 레지스트리 포트 리비전은 0 |
| `pugixml`, `curl[openssl]` | core 의존성 | 없음 | IHE XDS.b 액터(#1128-#1131)는 현재 소스 트리에만 있고 `v0.1.0`에는 없음 |
| `testing` 기능 | `benchmark`만 (Catch2는 FetchContent) | `gtest` + `benchmark` | 오버레이는 `v0.1.0` 테스트 구성을 위한 캐노니컬 포트를 따름 |
| `KCENON_WITH_*` 옵션 | 해당 없음 | 레거시 `PACS_WITH_*`만 | `v0.1.0`은 캐노니컬 옵션 shim보다 이전 버전 |

기본 루트 빌드는 게시된 레지스트리 포트를 해석하며, 이 포트들은 레거시 패키지 이름(`ContainerSystem`,
`NetworkSystem`, `LoggerSystem`)을 설치합니다. `cmake/dependencies.cmake`는 현재 이름
(`container_system`/`network_system`/`logger_system`) 다음으로 이 이름들을 허용하고, export 브리지는 실제로
찾은 패키지에 링크하며, 설치된 `pacs_system-config.cmake`도 같은 레거시 이름을 허용합니다. 선택한
레지스트리 baseline에 대해 아래 검증 절차를 실행하세요. 설치된 패키지의 consumer 및 Windows 검증은
#1266과 #1327에서 추적합니다.

## 의존성 출처

`dependency-manifest.json`은 현재 FetchContent 고정값(SQLite `sqlite-amalgamation-3450300` / 3.45.3,
OpenJPH 0.30.1, Crow v1.3.2, ASIO `asio-1-30-2`)과 두 가지 생태계 SHA 집합을 기록합니다:

- `internal_ecosystem[].version`: CI가 `.github/actions/checkout-kcenon-deps`로 실제 체크아웃하는 SHA이며
  `docs/SOUP.md`에도 기록됩니다. `scripts/check_manifest_drift.py`가 세 곳의 일치를 유지합니다.
- `internal_ecosystem_provenance.validated_source_tuple`:
  [common_system coherence 실행 35861689435](https://github.com/kcenon/common_system/actions/runs/35861689435)에서
  검증된 튜플입니다:

| 저장소 | 소스 SHA |
|--------|----------|
| common_system | `180a8155a96d9ef2794151b59e3fedff529c20d0` |
| thread_system | `ec5fdf3351e1bddd852f8ae4f51501a1d8dac4f1` |
| container_system | `605a0afd76ad78de97fc28ff6d416d5d08430b78` |
| logger_system | `02eafd95640bc24799a36ed043c3e6a16c688832` |
| network_system | `47cf31923ad2c883a96577fb52c7261ec191980f` |
| monitoring_system | `e8c4b2e333f9766511120a9cab063f73c7b970bb` |
| database_system | `0c0ad764a2c80ae3be5757b72f12299a1a2a7fd7` |

이 Git SHA는 모두 빌드 출처(provenance) 고정값이며 게시된 버전 제약이 아닙니다. CI 체크아웃 고정값을
검증된 튜플로 옮기는 일과 SHA를 게시된 v1.x 제약으로 대체하는 일은 #1164가 소유하며, Tier 0-4 의존성이
모두 v1.0을 출시한 뒤에야 진행됩니다.

## 검증

1. vcpkg를 루트 builtin baseline(`33f8517b96502c15c69b22512bbd7797195f24fc`)으로 고정합니다.
   이 커밋에는 Crow 1.3.2와 OpenJPH 0.30.1이 있습니다.
   `python3 scripts/check_vcpkg_overrides.py --vcpkg-root <checkout>`은 이 커밋의 버전 데이터베이스를
   사용하여 모든 override와 포트 리비전을 오프라인으로 검사합니다. 먼저 해당 커밋을 가져와야 합니다.
   필수 SOUP Version Drift Detection 작업에서 이 검사와 거부 사례 테스트를 실행합니다.
   버전 존재 여부와 기능 빌드 성공은 별개입니다. 루트 매니페스트에서
   `vcpkg install --x-feature=codecs --x-feature=rest-api`를 실행한 뒤
   `PACS_FETCH_OPENJPH=OFF`, `PACS_FETCH_CROW=OFF`, `PACS_REQUIRE_CODECS=ON`으로 빌드하세요. 더 오래된
   vcpkg 체크아웃에는 해당 baseline이 선택하는 포트 버전이 없습니다.
2. 새 캐시로 오버레이를 통해 설치합니다: `VCPKG_BINARY_SOURCES=clear`, 비어 있는 `VCPKG_DOWNLOADS`와
   `X_VCPKG_REGISTRIES_CACHE`, 그리고 `overlay-ports`가 `vcpkg-ports/`를 가리키면서
   `kcenon-pacs-system`에 의존하는 consumer 매니페스트를 사용합니다. vcpkg는 포트 SHA512로 아카이브를 검증합니다.
3. `-DVCPKG_MANIFEST_INSTALL=OFF`로 해당 설치 트리에 대해 외부 consumer를 빌드합니다.
   `find_package(pacs_system 0.1 CONFIG REQUIRED)`와 `kcenon::pacs::core`를 사용하고,
   `pacs_system_DIR`이 설치 트리 안을 가리키는지 확인합니다.
4. 저장소 루트에서 `cmake --preset vcpkg`와 `cmake --build --preset vcpkg`를 실행합니다.
5. 그 빌드를 설치(`cmake --install build/vcpkg --prefix <prefix>`)하고, 이를 대상으로
   `tests/cmake_consumer`를 구성·빌드·실행합니다.
