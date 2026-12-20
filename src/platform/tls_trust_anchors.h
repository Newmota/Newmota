/*
  tls_trust_anchors.h - shared outbound TLS trust anchors

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file tls_trust_anchors.h
 * @brief Provides the compact, immutable trust store for CA-validated sessions.
 */
#pragma once

extern "C" {
#include "bearssl.h"
}
#include <cstddef>

namespace newmota::platform {
/** @brief Returns the static CA trust anchors and their count. */
[[nodiscard]] const br_x509_trust_anchor* tls_trust_anchors(std::size_t& count);
} // namespace newmota::platform
