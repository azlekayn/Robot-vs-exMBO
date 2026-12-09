// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>

#include "video_core/texture_cache/types.h"

namespace VideoCore {

struct ImageInfo;

[[nodiscard]] std::optional<Extent3D> GetAliasCopyExtent(const ImageInfo& src,
                                                         const ImageInfo& dst);

/// True when an equal-address request and cached image agree on every field that selects the
/// image layout (format, type, extent, pitch, tiling and block granularity) but the request has
/// a larger guest footprint and its mip/level split is not an ordered superset of the cached
/// one. Such a pair is guest pool reuse with a different resource split (for example a 32x32
/// BC3 texture with 5 levels replaced at the same address by a 6-layer array with 1 level): the
/// cached image cannot serve the request as a view and is not an ordered expansion of it.
/// Padding differences (is_pow2) are already reflected in guest_size, so they are compared
/// through it.
[[nodiscard]] bool IsSameImagePoolReuse(const ImageInfo& request, const ImageInfo& cached);

} // namespace VideoCore
