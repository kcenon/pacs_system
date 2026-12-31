// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file prefetch_endpoints.h
 * @brief Prefetch management REST API endpoints
 *
 * Provides REST endpoints for prefetch rule CRUD, prior-study prefetch
 * execution, patient/study prefetch triggers, and statistics.
 *
 * @see Issue #1323 - Workflow and Prefetch Management REST Integration
 */

#pragma once

#include <memory>

namespace kcenon::pacs::web {

struct rest_server_context;

namespace endpoints {

// Internal registration function implemented in prefetch_endpoints.cpp
// Called from rest_server.cpp

} // namespace endpoints

} // namespace kcenon::pacs::web
