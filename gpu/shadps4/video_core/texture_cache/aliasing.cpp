// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <optional>

#include "video_core/texture_cache/aliasing.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {

std::optional<Extent3D> GetAliasCopyExtent(const ImageInfo& src, const ImageInfo& dst) {
    const bool same_layout =
        src.guest_address == dst.guest_address && src.num_bits == dst.num_bits &&
        src.num_samples == dst.num_samples && !src.props.is_depth && !dst.props.is_depth &&
        src.props.is_block == dst.props.is_block && src.props.is_pow2 == dst.props.is_pow2 &&
        src.type == dst.type && src.pitch == dst.pitch && src.tile_mode == dst.tile_mode &&
        src.array_mode == dst.array_mode && src.bank_swizzle == dst.bank_swizzle &&
        src.alt_tile == dst.alt_tile;
    if (!same_layout) {
        return std::nullopt;
    }

    if (src.pixel_format == dst.pixel_format && src.resources.levels == 1 &&
        dst.resources.levels == 1 && src.resources.layers >= dst.resources.layers &&
        src.size.width >= dst.size.width && src.size.height >= dst.size.height &&
        src.size.depth >= dst.size.depth) {
        return dst.size;
    }

    const bool can_copy_intersection = !src.props.is_block && src.resources.levels == 1 &&
                                       dst.resources.levels == 1 && src.resources.layers == 1 &&
                                       dst.resources.layers == 1 && src.size.depth == 1 &&
                                       dst.size.depth == 1 && src.size.width == dst.size.width &&
                                       IsVulkanFormatCompatible(src.pixel_format, dst.pixel_format);
    if (!can_copy_intersection) {
        return std::nullopt;
    }

    return Extent3D{
        .width = src.size.width,
        .height = std::min(src.size.height, dst.size.height),
        .depth = 1,
    };
}

bool IsSameImagePoolReuse(const ImageInfo& request, const ImageInfo& cached) {
    // The caller has already handled a different block layout, a depth/stencil overlap, a block
    // view of an uncompressed image, 3D expansion, a cached image that covers the request, and an
    // expansion into more resources. What is left at this address is a request that needs more
    // guest bytes without being an ordered superset of the cached resources. With the same block
    // size, extent, pitch, tiling and format, a larger guest footprint at a non-superset split
    // means the footprint is now split differently between levels and layers (padding is already
    // part of guest_size). That is a level <-> layer pool reuse, not a view and not an ordered
    // expansion.
    const u32 request_block_bits = request.num_bits * request.guest_samples;
    const u32 cached_block_bits = cached.num_bits * cached.guest_samples;
    return request.guest_address == cached.guest_address &&
           request.pixel_format == cached.pixel_format &&
           request.type == cached.type && request.size == cached.size &&
           request.pitch == cached.pitch && request.tile_mode == cached.tile_mode &&
           request.BlockDim() == cached.BlockDim() &&
           request_block_bits == cached_block_bits &&
           request.guest_size > cached.guest_size &&
           !(request.resources > cached.resources);
}

} // namespace VideoCore
