// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace VideoCore {

/// sanctuary (rc14, X-33 missing floor): what the stale readback mode may serve.
/// Stale mode answers a CPU read of a page with a pending copy from the copy the GPU published
/// last instead of waiting (one frame late: the setting's documented behaviour). That previous
/// copy only exists once one has been published for the range, so the first copy of a range is
/// published before the guest passes the fence that queued it. A range whose copy was never
/// published is therefore never served, and a range served from a previous copy is never empty.
struct ReadbackServePolicy {
    /// Must a copy pushed now be published before the guest may read its range?
    [[nodiscard]] static constexpr bool MustPublishFirst(bool stale_mode,
                                                        bool previously_published) noexcept {
        return stale_mode && !previously_published;
    }
    /// May a CPU read be answered from the previous copy without waiting for the GPU?
    [[nodiscard]] static constexpr bool MayServePrevious(bool stale_mode,
                                                         bool previously_published) noexcept {
        return stale_mode && previously_published;
    }
};

/// sanctuary (rc14, frame time): priming a first copy costs the batch *one* GPU wait, not one wait
/// per copy - ProcessDownloadImages waits once for the last tick of every first copy it queued, so
/// a frame that recreates many readback ranges (table thrash: more live ranges than
/// ReadbackPublished holds, or a copy size that changes on every creation) still pays one drain.
/// There is therefore no budget: every first copy of every batch is primed. A per-batch budget was
/// tried (16, 6ed018b6) and had to be removed: in stale mode a page with a pending copy is only
/// write-watched, so a CPU read of a copy past the budget neither faults nor waits - it is served
/// the bytes that were in guest memory before the bake, exactly the X-33 class this priming
/// exists to prevent (READBACK-REVIEW-6ed018b6.md, R3-3). Keeping such a copy "waited for at the
/// read" would need a read watcher, i.e. the pre-rc14 cost on the frame that must not have it.
struct ReadbackPrimePolicy {
    /// EXMBO_READBACK_PRIME=0 disables priming entirely (default: on). Unset is on.
    [[nodiscard]] static constexpr bool PrimingEnabled(const char* value) noexcept {
        return !(value && value[0] == '0');
    }
    /// Publish this first copy before the fence? Every first copy is, while priming is on.
    [[nodiscard]] static constexpr bool MayPrime(bool priming_enabled,
                                                 bool must_publish_first) noexcept {
        return priming_enabled && must_publish_first;
    }
};

/// sanctuary (rc14): an image that is about to be dropped while its newest contents exist only
/// in VRAM has to be written back to guest memory first; the next upload at that address
/// otherwise reads the older bytes (missing textures, the issue-#2 pool-overlap class). Mirrors
/// the GC eviction rule: only an image the GPU modified whose bytes no CPU write invalidated,
/// and only a linear layout. A tiled image is therefore *not* written back: a buffer image copy
/// hands back the host image's tiled texels, and untiling them needs the TileManager detile pass
/// (a staging buffer plus two GPU passes), which the GC eviction path does not have either - it
/// keeps such an image instead of evicting it (`texture_cache.cpp`, "This is a workaround for
/// now. We can't handle non-linear image downloads"). The alias/pool path cannot keep the image
/// (it frees the address for a new layout), so its contents are the one residual rc14 leaves;
/// every freed image says so on the battle-start burst line ("not written back (tiled ...)").
struct ImageFreePolicy {
    [[nodiscard]] static constexpr bool MustDownload(bool gpu_modified, bool cpu_dirty,
                                                     bool tiled) noexcept {
        return gpu_modified && !cpu_dirty && !tiled;
    }
};

} // namespace VideoCore
