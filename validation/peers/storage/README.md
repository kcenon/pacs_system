# Containerized Cloud Storage Validation Peers (#1324 Phase 1)

This directory provides pinned, local S3-compatible and Azure Blob emulators together with an independent stdlib-only verifier (`cloud_probe.py`) for validating real `PACS_WITH_AWS_SDK=ON` and `PACS_WITH_AZURE_SDK=ON` builds with `PACS_USE_MOCK_S3=OFF` and `PACS_USE_MOCK_AZURE=OFF`.

## Pinned Emulator Images

| Peer | Image | Protocol Role | Why Chosen |
|---|---|---|---|
| `s3-peer` | `versity/versitygw:v1.12.0` | Path-style HTTP S3 API (POSIX + sidecar metadata) | Multi-arch (`amd64`/`arm64`), open-source, no external auth token (`minio/minio` public Docker Hub tags were removed; LocalStack requires `LOCALSTACK_AUTH_TOKEN`) |
| `azure-peer` | `mcr.microsoft.com/azure-storage/azurite:3.38.0` | Azure Blob REST API (`x-ms-version` up to `2026-10-06`) | Official Microsoft emulator, strict mode, compatible with `azure-storage-blobs-cpp` `12.18.0` (`2026-06-06`) |

All services bind exclusively to `127.0.0.1` and store data in named Docker volumes.

## Local Execution

```bash
# 1. Start pinned emulators
docker compose -f validation/peers/storage/compose.yaml up -d --wait

# 2. Configure and build with real SDKs (Mock OFF)
cmake -B build-cloud -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DPACS_WITH_AWS_SDK=ON \
  -DPACS_WITH_AZURE_SDK=ON \
  -DPACS_USE_MOCK_S3=OFF \
  -DPACS_USE_MOCK_AZURE=OFF \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build build-cloud --target storage_tests cloud_storage_sdk_tests --parallel

# 3. Verify real SDK linkage, peer qualification, roundtrips, negative cases, and independent hashes
python3 validation/peers/storage/cloud_probe.py \
  --binary build-cloud/bin/cloud_storage_sdk_tests \
  --evidence-out build-cloud/cloud-sdk-evidence.json \
  --junit-out build-cloud/cloud-sdk-junit.xml

# 4. Tear down emulators
docker compose -f validation/peers/storage/compose.yaml down -v
```

## Negative Configure-Time Verification

`PACS_WITH_AWS_SDK=ON` (`PACS_USE_MOCK_S3=OFF`) and `PACS_WITH_AZURE_SDK=ON` (`PACS_USE_MOCK_AZURE=OFF`) never fall back to in-memory mocks. Configure fails immediately when a requested SDK is missing or when a mock option is enabled in `Release` builds:

```bash
cmake -B /tmp/neg-aws -DPACS_WITH_AWS_SDK=ON -DPACS_USE_MOCK_S3=OFF -DCMAKE_DISABLE_FIND_PACKAGE_AWSSDK=TRUE
cmake -B /tmp/neg-az  -DPACS_WITH_AZURE_SDK=ON -DPACS_USE_MOCK_AZURE=OFF -DCMAKE_DISABLE_FIND_PACKAGE_azure-storage-blobs-cpp=TRUE
cmake -B /tmp/neg-ms3 -DCMAKE_BUILD_TYPE=Release -DPACS_USE_MOCK_S3=ON
cmake -B /tmp/neg-maz -DCMAKE_BUILD_TYPE=Release -DPACS_USE_MOCK_AZURE=ON
```

## Emulator vs. Real Provider Contract Differences (Phase 2 External Blockers)

Passing Phase 1 emulator checks proves real AWS SDK / Azure SDK compilation, linkage, wire signing, multipart / block staging, error propagation, and object byte/metadata parity. The following real-provider behaviors remain outside emulator scope and keep Phase 2 blocked on real cloud accounts in issue `#1324`:

| Cloud Area | Phase 1 Emulator Coverage (`versitygw` / `azurite`) | Real AWS S3 / Azure Blob Behavior Not Tested |
|---|---|---|
| AWS Authentication & Identity | Static IAM access/secret keys (`SigV4` HTTP) | IAM roles, STS temporary session tokens, IRSA/IMDSv2 credential refresh |
| AWS Encryption & Access Control | `ServerSideEncryption: AES256` request acceptance | Bucket policies, KMS CMK (`SSE-KMS`), `SSE-C`, VPC endpoint / TLS public CA chain |
| AWS Lifecycle & Durability | POSIX + sidecar multipart upload/abort (`>5 MiB`), list, delete | S3 lifecycle expiration/transitions, Glacier/Deep Archive restore delays, cross-region replication, S3 Express / virtual-host DNS routing |
| Azure Authentication & Transport | `SharedKey` HMAC-SHA256 connection string + `BlobEndpoint` | Microsoft Entra ID / OAuth2 bearer tokens, Managed Identity, time-bounded SAS tokens |
| Azure Tiers & Data Protection | Container CRUD, `StageBlock`/`CommitBlockList`, `Hot`/`Cool` tier metadata | Asynchronous `Archive` tier rehydration (`High`/`Standard` priority), immutable WORM legal holds, soft-delete recovery, sovereign cloud DNS suffixes |
