// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file sync_endpoints.h
 * @brief Synchronization management REST API endpoints
 *
 * Provides REST endpoints for sync configuration CRUD, manual sync triggers,
 * local-vs-remote comparison, and conflict inspection.
 *
 * @see Issue #1323 - Workflow and Sync Management REST Integration
 */

#pragma once

#include <memory>

namespace kcenon::pacs::web {

struct rest_server_context;

namespace endpoints {

// Internal registration function implemented in sync_endpoints.cpp
// Called from rest_server.cpp

} // namespace endpoints

} // namespace kcenon::pacs::web
