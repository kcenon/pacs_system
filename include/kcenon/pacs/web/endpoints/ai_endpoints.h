// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file ai_endpoints.h
 * @brief AI inference and result management REST API endpoints
 *
 * Provides REST endpoints for submitting AI inference requests, receiving
 * async completion callbacks, and querying persisted SR/SEG/PR results.
 *
 * @see Issue #1323 - AI Connector and Result Handler REST Integration
 */

#pragma once

#include <memory>

namespace kcenon::pacs::web {

struct rest_server_context;

namespace endpoints {

// Internal registration function implemented in ai_endpoints.cpp
// Called from rest_server.cpp

} // namespace endpoints

} // namespace kcenon::pacs::web
