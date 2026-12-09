// SPDX-License-Identifier: GPL-2.0-or-later
// Copy extents between images that share guest memory (texture_cache/aliasing.h); adapted from
// cuesta4/shadPS4 (eltutz) tests/test_aliasing.cpp. No game, Vulkan device or window required.
#include <cassert>
#include <cstdio>

#include "video_core/amdgpu/resource.h"
#include "video_core/texture_cache/aliasing.h"
#include "video_core/texture_cache/image_info.h"

using namespace VideoCore;

static ImageInfo Make(Extent3D size, vk::Format format = vk::Format::eR8G8B8A8Unorm) {
    ImageInfo info{};
    info.guest_address = 0x100000;
    info.num_bits = 32;
    info.pixel_format = format;
    info.type = AmdGpu::ImageType::Color2D;
    info.pitch = size.width;
    info.size = size;
    return info;
}

// The issue #2 guest image: 32x32 BC3, 128-bit 4x4 blocks, thin-tiled, pitch 32. Between the
// cached image and the request only the split between mip levels and array layers (and with it
// the guest footprint) differs; the crash pair also differs in is_pow2.
static ImageInfo MakePooledBc3(u32 levels, u32 layers, u32 guest_size) {
    ImageInfo info = Make({32, 32, 1}, vk::Format::eBc3UnormBlock);
    info.props.is_block = true;
    info.num_bits = 128;
    info.pitch = 32;
    info.tile_mode = AmdGpu::TileMode::Thin1DThin;
    info.resources.levels = levels;
    info.resources.layers = layers;
    info.guest_size = guest_size;
    return info;
}

int main() {
    // Same format: the smaller image is fully covered by the larger one.
    {
        const ImageInfo src = Make({1920, 1088, 1}), dst = Make({1920, 1080, 1});
        assert(GetAliasCopyExtent(src, dst) == dst.size);
        assert(GetAliasCopyExtent(dst, src) == dst.size);
    }
    // Compatible views of other formats: the common rows.
    {
        const ImageInfo src = Make({1920, 1088, 1}, vk::Format::eR8G8B8A8Uint);
        const ImageInfo dst = Make({1920, 1080, 1}, vk::Format::eR8G8B8A8Unorm);
        const Extent3D rows{1920, 1080, 1};
        assert(GetAliasCopyExtent(src, dst) == rows);
        assert(GetAliasCopyExtent(dst, src) == rows);
    }
    // Other memory layouts never alias.
    {
        const ImageInfo src = Make({1920, 1088, 1});
        ImageInfo dst = Make({1920, 1080, 1});
        dst.guest_address += 0x1000;
        assert(!GetAliasCopyExtent(src, dst));
        dst = Make({1920, 1080, 1});
        ++dst.pitch;
        assert(!GetAliasCopyExtent(src, dst));
        dst = Make({1920, 1080, 1});
        dst.props.is_depth = true;
        assert(!GetAliasCopyExtent(src, dst));
    }
    // Incompatible intersections.
    {
        const ImageInfo src = Make({1920, 1088, 1}, vk::Format::eR8G8B8A8Uint);
        ImageInfo dst = Make({1280, 1080, 1}, vk::Format::eR8G8B8A8Unorm);
        assert(!GetAliasCopyExtent(src, dst));
        dst = Make({1920, 1080, 1}, vk::Format::eR16G16B16A16Sfloat);
        assert(!GetAliasCopyExtent(src, dst));
        dst = Make({1920, 1080, 1}, vk::Format::eR8G8B8A8Unorm);
        dst.resources.levels = 2;
        assert(!GetAliasCopyExtent(src, dst));
    }
    // Guest pool reuse of an equal-address image (issue #2): a 32x32 BC3 texture with 5 mip
    // levels is replaced at the same address by a 6-layer array with 1 level. The footprint grew,
    // but neither image can serve as the other's view or expanded parent, so the cache may drop
    // the stale image and allocate the new layout.
    {
        ImageInfo cached = MakePooledBc3(5, 1, 0x1400);
        cached.props.is_pow2 = true; // the crash log's old image; the request is not pow2
        const ImageInfo request = MakePooledBc3(1, 6, 0x1800);
        assert(IsSameImagePoolReuse(request, cached));
        // The reverse is a smaller footprint, not a reuse.
        assert(!IsSameImagePoolReuse(cached, request));
        // Same resources and a bigger footprint: the case the branch covered before.
        assert(IsSameImagePoolReuse(MakePooledBc3(1, 1, 0x2000),
                                    MakePooledBc3(1, 1, 0x1000)));
        // An equal or smaller footprint is a view/covered case, never a pool reuse.
        assert(!IsSameImagePoolReuse(MakePooledBc3(5, 1, 0x1400), cached));
        assert(!IsSameImagePoolReuse(MakePooledBc3(1, 1, 0x1000), cached));
    }
    // Every field the predicate compares must still match.
    {
        const ImageInfo cached = MakePooledBc3(5, 1, 0x1400);
        ImageInfo request = MakePooledBc3(1, 6, 0x1800);
        request.pixel_format = vk::Format::eBc1RgbaUnormBlock;
        request.num_bits = 64;
        assert(!IsSameImagePoolReuse(request, cached));
        request = MakePooledBc3(1, 6, 0x1800);
        request.type = AmdGpu::ImageType::Color1D;
        assert(!IsSameImagePoolReuse(request, cached));
        request = MakePooledBc3(1, 6, 0x1800);
        request.tile_mode = AmdGpu::TileMode::DisplayLinearAligned;
        assert(!IsSameImagePoolReuse(request, cached));
        request = MakePooledBc3(1, 6, 0x1800);
        ++request.pitch;
        assert(!IsSameImagePoolReuse(request, cached));
        request = MakePooledBc3(1, 6, 0x1800);
        request.guest_samples = 4;
        assert(!IsSameImagePoolReuse(request, cached));
        request = MakePooledBc3(1, 6, 0x1800);
        request.size.width = 64;
        assert(!IsSameImagePoolReuse(request, cached));
        request = MakePooledBc3(1, 6, 0x1800);
        request.guest_address += 0x1000;
        assert(!IsSameImagePoolReuse(request, cached));
        // Resources that are an ordered superset take the expansion path instead.
        request = MakePooledBc3(6, 6, 0x4000);
        assert(!IsSameImagePoolReuse(request, cached));
    }
    std::puts("aliasing-test: OK");
    return 0;
}
