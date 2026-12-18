// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file metadata_endpoints.h
 * @brief Metadata REST API endpoints
 *
 * Provides REST endpoints for selective metadata retrieval,
 * series navigation, and window/level presets.
 *
 * @see Issue #544 - Implement Selective Metadata & Navigation APIs
 * @copyright Copyright (c) 2025
 * @license MIT
 * @author kcenon
 * @since 1.0.0
 */

#pragma once

#include <memory>

namespace kcenon::pacs::storage {
class index_database;
}  // namespace kcenon::pacs::storage

namespace kcenon::pacs::web {

struct rest_server_context;
class metadata_service;

namespace endpoints {

// Internal function - implementation in cpp file
// Registers metadata endpoints with the Crow app
// Called from rest_server.cpp

}  // namespace endpoints

}  // namespace kcenon::pacs::web
