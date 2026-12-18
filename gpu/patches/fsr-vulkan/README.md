# Local changes to gpu/third_party/fsr-vulkan

The vendored tree at `gpu/third_party/fsr-vulkan` is upstream FireBurn/FSR-Vulkan (`c64f093`)
with these changes already applied (no submodule, no build step applies them). The patches are
kept as the diff against upstream for review and for the next vendor update:

- `0001-...`: `EXMBO_FSR4_PROFILE` (GPU time per FSR 4 pass) and `EXMBO_FSR4_STATS` (driver
  statistics of each pass) in the FSR 4 v07 provider.
- `0002-...`: `#include <mutex>` in the FFX Vulkan backend; libc++ (the Windows MSYS2 CLANG64
  build) does not include it transitively.
- `0003-...`: the rest of the standard includes the FFX 1.1.4 SDK relies on being pulled in
  transitively by libstdc++ but not by libc++ / MinGW: `<cstdlib>` for `_countof`, `<wchar.h>`
  for `swprintf_s`, `<cmath>` for `log2` and `<new>` for placement new.
- `0004-...`: never allocate protected memory. Newer RADV (Mesa 26) exposes memory types with
  `VK_MEMORY_PROPERTY_PROTECTED_BIT`; the memory type searches took the first match, so FSR's
  images were bound to protected memory and the upscaler wrote garbage (its portable API smoke
  test failed with `VUID-vkBindImageMemory-None-01902`). Found with Diablo III's FSR 3 on a
  Radeon 760M, 2026-11-12.
