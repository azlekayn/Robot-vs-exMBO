# RENAME-PLAN: SANCTUARY_* -> EXMBO_*

Every entry point (C/C++, the Rust port, the Rust launcher, Python and the shell) applies the
same rules. An empty `EXMBO_*` value is unset. `SANCTUARY_*` is the legacy spelling of the same
suffix; the legacy name stays in the environment for wrappers and plugins.

| Class | Rule |
| --- | --- |
| plain | A non-empty `EXMBO_*` wins; otherwise a non-empty `SANCTUARY_*`; empty is unset. |
| restrictive switch (off wins) | `LAN`: off when either spelling is `0`; otherwise the new value, then legacy; unset keeps the caller's default (LAN is on). |
| restrictive switch (default on) | `UPNP`: off when the saved setting or either spelling is `0`; otherwise on. An unset env pair has no opinion, so the setting (default on) decides. |
| exclusive security path | One spelling only. Both non-empty and different is refused and logged (the start aborts); empty is unset; equal values are accepted. |

The implementations are `src/env_compat.c` (fixed name list, never iterating `environ` while
calling `setenv`), `crates/port-core/src/env.rs` (constants, `get`, `get_exclusive`),
`launcher-rust/src/core/env_compat.rs` (`apply`, `resolve_map`), `scripts/env_compat.py`,
`scripts/env_compat.sh`, and `scripts/port_api.py`.

## Variables

This table is exactly the generated C/C++ list in `src/env_compat_names.h`. The launcher,
Python and shell apply the same classes to their own names. Three security paths are not read by
the C runtime but keep the exclusive rule:

| Variable (not in the C list) | Class | Rule |
| --- | --- | --- |
| `EXMBO_SECRET_DIR` | exclusive security path | One spelling only: both non-empty and different is refused (logged, start aborted); empty is unset; equal values are accepted. |
| `EXMBO_ROOM_CODE` | exclusive security path | One spelling only: both non-empty and different is refused (logged, start aborted); empty is unset; equal values are accepted. |
| `EXMBO_ROOM_CODES_FILE` | exclusive security path | One spelling only: both non-empty and different is refused (logged, start aborted); empty is unset; equal values are accepted. |

| Variable | Class | Rule |
| --- | --- | --- |
| `EXMBO_ADDCONT_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_ALLOWED_RESOLUTIONS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_AMD_PATHS_OFF` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_ANISOTROPY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_APP0_LOWER` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_ASYNC_DOWNLOAD` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_ASYNC_FENCES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_ASYNC_SHADERS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_AUDIO` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_AUDIO_DUMP` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_AUDIO_STATS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_AUDIO_TRACE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_BACKGROUND_WARMUP` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_BACKGROUND_WINDOW` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_BUFFER_STATS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CAMERA_FREEZE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CAMERA_TRACE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CAPTURE_BYTES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CAPTURE_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CAPTURE_DISPLAY_PASSES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CAPTURE_DOWNLOAD` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CAPTURE_FULL` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CAPTURE_PS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CAPTURE_TRIGGER` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CLIENT_VERSION` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CONFIG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_COPY_GPU_BUFFERS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_COPY_MERGE_KB` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_COPY_THREADS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_CPU_CHECK` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DATA_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DCB_STATS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DEBUGGABLE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DEBUG_MOTION` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DEFERRED_READBACK` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DEV` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DIAG_ADDR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DIAG_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DIAG_IMAGES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DIRECT_MEMORY_ACCESS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DISABLED_OPTIMIZATIONS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DLSS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DMEM_MB` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DMEM_TRACE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DRAW_PIPE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DUMP_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DUMP_FRAMES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DUMP_SHADERS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DUMP_TRIGGER` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_DYNRES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_ENGINE_FPS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_EXTRA_RESOLUTIONS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FAULT_WAIT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FAULT_WINDOW` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FEEDBACK_COPY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FG_SHOT_GENERATED` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FILE_TRACE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FPS_LIMIT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FPS_LOG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FRAMES_AHEAD` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FRAME_CAPTURE_KEY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FRAME_DUMP_COUNT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FRAME_DUMP_TRIGGER` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FRAME_GENERATION` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FRAME_RATE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FRAME_STATS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FSR1` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FSR411_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FSR4_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FSR4_OPT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FSR4_PROFILE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FSR4_STATS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FSR_SHARPNESS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FSR_VIEWPORT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FULLSCREEN` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_FULL_BARRIERS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GAME_ENV` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GAME_ENV_TSS_SLOT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GAME_SERVICE_HOST` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GC_BUDGET_MB` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GLYPHS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GLYPH_ATLAS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GPU_CLOCK` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GPU_ID` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GPU_LOG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GPU_PROFILE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GPU_USER_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GTAO` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GTAO_TRACE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_GUEST_MXCSR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_HDR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_HOT_PAGES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_HTTP` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_HTTP_BODY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_HTTP_DELAY_MS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_HTTP_ENV` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_HTTP_INTERNET` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_HTTP_STATUS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_IME_TEXT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_INTERNAL_HEIGHT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_INTERNAL_WIDTH` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_INTERP_INT_FIX` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_IO_STATS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_ISA_REWRITE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_JITTER` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_KEY_MAP` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_LAN` | restrictive switch (off wins) | Off when either spelling is `0`. Otherwise the non-empty new value, then the legacy value; unset keeps the caller's default (on for LAN). |
| `EXMBO_LANGUAGE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_LAN_IP` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_LAN_PEERS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_LIGHTING_TEST` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MEM_DEBUG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MENU_HIDE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MENU_HOOKS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MODS_DIR` | exclusive security path | One spelling only: both non-empty and different is refused (logged, start aborted); empty is unset; equal values are accepted. |
| `EXMBO_MOD_TRACE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MOTION_SELECT_LOG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MOUSE_AIM_SENSITIVITY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MOUSE_AIM_STYLE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MOUSE_CLICK` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MOUSE_FREE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MOUSE_LOCK` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MOUSE_PROMPT_DISTANCE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MSAA_RESOLVE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MSAA_UNCOMPRESSED` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_MUTE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NEO` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NET_DIAGNOSTICS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NET_DIAG_QUEUE_BYTES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NET_DIAG_QUEUE_LINES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NET_DIAG_STALL_MS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NET_MODULE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NET_TRACE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NGS2_DUMP_VAG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NGS2_LOG_SKIPPED` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NGS2_SKIP_UNKNOWN` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NO_MSAA` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NP` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NP_ACCOUNT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NP_COUNTRY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NP_LANGUAGE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_NULL_GPU` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_OBJECT_MOTION` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_OBJECT_MOTION_ALL` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_OCCLUSION` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_OCCLUSION_FORCE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_OCCLUSION_TRACE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_ONLINE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_OPEN_MENU_AFTER` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_OUTPUT_RES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PAD_FILE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PAD_MAP` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PAD_PROFILES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PAD_RECORD` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PAD_REPLAY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PARALLEL_WARMUP` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PARTIAL_HEIGHT_VIEWS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PASS_LOG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PATCH_SHADERS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PERF_DIAG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PERM_LOG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PIPELINE_BINARIES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PIPELINE_BINARY_ISOLATED` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PIPELINE_CACHE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PIPELINE_CAPTURE_ONLY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PIPE_SPIN_US` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PIPE_VERIFY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PLAYER_NAME` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PLUGINS_DIR` | exclusive security path | One spelling only: both non-empty and different is refused (logged, start aborted); empty is unset; equal values are accepted. |
| `EXMBO_PREP_WORKERS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PRESENCE_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PRESENT_DUMP_COUNT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PRESENT_DUMP_TRIGGER` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PRESENT_MODE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PRESENT_THREAD` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PRESET_FILE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PROFILE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_PROFILE_CHOICE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_RCAS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_REACTIVE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_REACTIVE_MAX` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_REACTIVE_SCALE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_REACTIVE_THRESHOLD` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_READBACKS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_READBACK_LINEAR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_RECORDER_SPIN_US` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_RECORDER_TRACE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_RECORD_THREADS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_RED_ZONE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_RED_ZONE_AUDIT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_RENDER_RES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_RESTART_COMMAND` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SCENE_DEBUG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SCENE_STENCIL_BITS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SCREENSHOT_EVERY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SHADNET_NPID` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SHADNET_PASSWORD` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SHADNET_SERVER` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SHADNET_TOKEN` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SHADNET_WEBAPI` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SKIP_PS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SQUARE_PASS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_STAGING_KEEP_MB` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_STALE_READBACK` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_STALL_MS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_STREAM_MEMORY` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_STRICT_HANDLES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_SUBMITDONE_IDLE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TAA_DIAGNOSTICS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TEXTURE_HELPER` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TOGGLE_FILE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TRACE_CALLS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TRACE_DUMP` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TRACE_IMPORTS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TRACE_LIMIT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TRACE_POINTS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TRACE_SEMA` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TROPHY_LIST` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TROPHY_TEST` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TSC_SCALE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_TUS_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_UE4_SETRES` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_UFFD` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_UI_TRIGGER_VS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_UPNP` | restrictive switch (default on) | Off when the setting or either spelling is `0`; otherwise on. An unset pair leaves the saved setting (default on) in charge. |
| `EXMBO_UPSCALER` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_UPSCALE_BEFORE_CS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_UPSCALE_PRESET` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_USER_DIR` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_USER_NAME` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_VBLANK_HZ` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_VIBRATION` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_VIDEO_OUT_SIZE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_VIRTUAL_PAD` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_VK_MARKERS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_VK_RECORD_THREAD` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_VK_VALIDATION` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_VK_VALIDATION_SYNC` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_VOLUME` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_VSYNC` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_WARN_META_TEXTURE` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_WAVE_STATS` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_WINDOW_ICON` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_WORK_RETIRED` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_WRITE_LOG` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |
| `EXMBO_ZERO_RESIDENT` | plain | `EXMBO_*` non-empty wins; else a non-empty `SANCTUARY_*`; an empty `EXMBO_*` is unset. |

## Migrations

The same rules are in `scripts/migrate.py`, `launcher-rust/src/core/migrate.rs` and
`scripts/env_compat.sh` (`exmbo_migrate_dir`):

| What | Where | Rule |
| --- | --- | --- |
| `sanctuary.ini` / `gow3.ini` -> `exmbo.ini` | `run.py`, launcher `prepare` | Atomic temp + rename; refuses a symlinked old or new file; the old file is copied, never moved. |
| `SanctuaryPort-data` / `Robot-vs-exMBO-data` -> `exmbo-data` | AppRun, play.sh | Atomic temp + rename; missing files merge without overwriting; the old folder stays. |
| `{local}/sanctuaryport` -> `{local}/exmbo` | RecompLauncher: launcher `prepare`, Windows `run.py`; POSIX AppRun | Same atomic/no-follow copy; old folder stays. `recomplauncher.json` lists only the new place. |
| plugin folder (`usr/share/sanctuary/plugins` -> `usr/share/exmbo/plugins`) | `install-on-deck.sh` | Any symlink in the old tree is refused; only regular files/folders are copied. |
| legacy install root (`SanctuaryPort` -> the new root) | `install-on-deck.sh` | Atomic copy, any symlink refused; symlinked destination components are refused during install/rollback. |
| migrated `settings.json` / `gvnet/room-codes` | `scripts/migrate.py`, launcher `migrate` | Written 0600 (owner-only DACL on Windows). The source passes the same owner/mode check as the legacy room-code read: 0640/0650/0750 may be tightened, while any world access or group/world write is left behind with a rotate warning (so a 0644 room code is refused, as patch 12 requires). A group-readable `settings.json` is tightened and loses its server command fields. |
