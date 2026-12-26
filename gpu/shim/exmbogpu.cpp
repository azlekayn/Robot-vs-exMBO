#include "sanctuary_write_log.h"
// sanctuary: glue between the C loader and the vendored shadPS4 video core.
#include "sanctuary_overlay.h"
#include "sanctuary_exit.h"
#include "sanctuary_net_diag.h"
#include "sanctuary_png.h"
#include "sanctuary_settings.h"
#include "sanctuary_copy.h"
#ifndef _WIN32
#include <sys/resource.h>
#endif
#include "sanctuary_toggles.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <boost/asio/io_context.hpp>
#include "common/polyfill_thread.h"
#include "video_core/renderdoc.h"
#include <cstring>
#include <mutex>
#include <string>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <vector>
#include <SDL3/SDL.h>
#include "../exmbogpu.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/libs.h"
#include "core/memory.h"
#include "core/signals.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/movie_bars.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

extern "C" {
// runtime_memory.c
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
int runtime_memory_write_backing(uintptr_t address, const void* data, uint64_t size);
uint64_t runtime_memory_clamp(uintptr_t address, uint64_t size);
int runtime_memory_region(uintptr_t address, uintptr_t* start, uintptr_t* end, int* mapped);
void runtime_memory_gpu_protect(uintptr_t address, uint64_t size, int read, int write);
typedef void (*RuntimeGpuRange)(uintptr_t address, uint64_t size);
// runtime_kernel.c: one clock for guest and GPU timestamps
uint64_t runtime_process_time_us(void);
uint64_t runtime_process_time_counter(void);
uint64_t runtime_tsc_frequency(void);
uint64_t runtime_read_tsc(void);
int32_t* runtime_errno(void);
void runtime_memory_set_gpu_hooks(RuntimeGpuRange map, RuntimeGpuRange unmap, RuntimeGpuRange invalidate);
// runtime.c: exit counters (and the ISA site report), as on the guest's own exit
void runtime_report(void);
}

Frontend::WindowSDL* g_window = nullptr;

namespace Libraries::GnmDriver { void RegisterLib(Core::Loader::SymbolsResolver* sym); }
namespace Libraries::AvPlayer { void RegisterLib(Core::Loader::SymbolsResolver* sym); }
namespace Libraries::VideoOut { void RegisterLib(Core::Loader::SymbolsResolver* sym); }
namespace Libraries::Kernel { void RegisterEventQueue(Core::Loader::SymbolsResolver* sym); }

namespace {
struct Symbol {
    std::string nid, library, module;
    u64 address;
};
std::vector<Symbol> g_symbols;
u32 g_sdk_version;
} // namespace

namespace Core::Loader {
void SymbolsResolver::AddSymbol(const char* nid, const char* library, const char* module, SymbolType,
                                u64 address) {
    g_symbols.push_back({nid, library, module, address});
}
} // namespace Core::Loader

// ElfInfo's fields are private to Core::Emulator; the port fills them here.
namespace Core {
class Emulator {
public:
    static void FillElfInfo(const SanctuaryGpuConfig& config) {
        auto& info = Common::ElfInfo::Instance();
        info.initialized = true;
        info.game_serial = config.serial ? config.serial : "UNKNOWN";
        info.title = config.title ? config.title : "";
        info.sdk_ver = config.sdk_version;
        info.psf_attributes.raw = config.psf_attributes;
    }
};

void MemoryManager::SetRasterizer(Vulkan::Rasterizer* rasterizer_) {
    rasterizer = rasterizer_;
    // Existing guest mappings are replayed by the runtime when hooks are installed.
    runtime_memory_set_gpu_hooks(
        [](uintptr_t address, uint64_t size) {
            auto* r = Memory::Instance()->GetRasterizer();
            r->RegisterMemory(address, size);
            r->MapMemory(address, size);
        },
        [](uintptr_t address, uint64_t size) { Memory::Instance()->GetRasterizer()->UnmapMemory(address, size); },
        [](uintptr_t address, uint64_t size) {
            Memory::Instance()->GetRasterizer()->InvalidateMemory(address, size);
        });
}
void MemoryManager::InvalidateMemory(VAddr address, u64 size) {
    if (rasterizer) rasterizer->InvalidateMemory(address, size);
}
u64 MemoryManager::ClampRangeSize(VAddr virtual_addr, u64 size) {
    return runtime_memory_clamp(virtual_addr, size);
}
static void CopySparseSerial(VAddr source, u8* dest, u64 size) {
    while (size) {
        uintptr_t start = 0, end = 0;
        int mapped = 0;
        if (!runtime_memory_region(source, &start, &end, &mapped)) {
            end = source + size;
        }
        const u64 n = std::min<u64>(size, end - source);
        if (mapped) std::memcpy(dest, reinterpret_cast<const void*>(source), n);
        else std::memset(dest, 0, n);
        source += n; dest += n; size -= n;
    }
}
void MemoryManager::CopySparseMemory(VAddr source, u8* dest, u64 size) {
    // sanctuary: large uploads (streaming) are split across the copy threads.
    constexpr u64 Chunk = 512 * 1024;
    if (size < 4 * Chunk || !SanctuaryCopy::Enabled()) {
        return CopySparseSerial(source, dest, size);
    }
    SanctuaryCopy::ParallelFor((size + Chunk - 1) / Chunk, [&](std::size_t i) {
        const u64 offset = i * Chunk;
        CopySparseSerial(source + offset, dest + offset, std::min(Chunk, size - offset));
    });
}
bool MemoryManager::TryWriteBacking(void* address, const void* data, u64 size) {
    SanctuaryWriteLog::Note(reinterpret_cast<uintptr_t>(address), data, size, SanctuaryWriteLog::Backing);
    const bool written = runtime_memory_write_backing(reinterpret_cast<uintptr_t>(address), data, size) != 0;
    // The write skipped page tracking: textures over it must reload (#138).
    // ponytail: fence and label writes (<= 8 bytes) never hold texels, so they are left out;
    // every one would send all texture bindings through the locked path.
    if (written && rasterizer && size > 8) {
        rasterizer->GetTextureCache().NoteBackingWrite(reinterpret_cast<VAddr>(address), size);
    }
    return written;
}
void AddressSpace::Protect(VAddr virtual_addr, u64 size, MemoryPermission perms) {
    SanctuaryStats::Timer timer{SanctuaryStats::t_protect};
    const u64 pages = (size + 4095) / 4096;
    SanctuaryStats::protect_calls.fetch_add(1, std::memory_order_relaxed);
    SanctuaryStats::protect_pages.fetch_add(pages, std::memory_order_relaxed);
    if (!True(perms & MemoryPermission::Write)) {
        SanctuaryStats::protect_revoke_calls.fetch_add(1, std::memory_order_relaxed);
        SanctuaryStats::protect_revoke_pages.fetch_add(pages, std::memory_order_relaxed);
    }
    runtime_memory_gpu_protect(virtual_addr, size, True(perms & MemoryPermission::Read),
                               True(perms & MemoryPermission::Write));
}
boost::icl::interval_set<VAddr> AddressSpace::GetUsableRegions() {
    boost::icl::interval_set<VAddr> set;
    set += boost::icl::interval<VAddr>::right_open(0x10'0000'0000ULL, 0xfc'0000'0000ULL);
    return set;
}
} // namespace Core

// Kernel services the vendored libraries call directly.
namespace Libraries::Kernel {
u64 PS4_SYSV_ABI sceKernelGetTscFrequency() { return runtime_tsc_frequency(); }
u64 PS4_SYSV_ABI sceKernelReadTsc() { return runtime_read_tsc(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTime() { return runtime_process_time_us(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounter() { return runtime_process_time_counter(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounterFrequency() { return 1'000'000'000; }
s32 PS4_SYSV_ABI sceKernelIsNeoMode() { return 0; } // base PS4
s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver) {
    if (!ver) return ORBIS_KERNEL_ERROR_EINVAL;
    *ver = s32(g_sdk_version);
    return ORBIS_OK;
}
s32 PS4_SYSV_ABI sceKernelUsleep(u32 microseconds) {
    std::this_thread::sleep_for(std::chrono::microseconds(microseconds));
    return ORBIS_OK;
}
} // namespace Libraries::Kernel

namespace {
// SDL video must be driven from one thread: the window lives on its own host thread.
std::thread g_window_thread;
std::mutex g_window_mutex;
std::condition_variable g_window_cv;
bool g_window_ready;
} // namespace

u32 SanctuaryDisplayRefreshHz() {
    static const u32 hz = [] {
        const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
        const u32 rate = mode && mode->refresh_rate > 0 ? u32(mode->refresh_rate + 0.5f) : 60;
        std::printf("GPU: vblank follows the display refresh rate, %u Hz\n", rate);
        return std::max<u32>(rate, 60);
    }();
    return hz;
}

#ifdef EXMBO_PGO_GENERATE
extern "C" void __gcov_dump(void);
extern "C" void __gcov_reset(void);
// Instrumented build (EXMBO_PGO=generate): the game often ends through _exit (watchdog, guest
// exit), which skips the profile write at exit. Write every 30 s and reset: the files sum the
// intervals.
static void StartProfileWriter() {
    std::thread([] {
        Common::SetCurrentThreadName("sanctuary:pgo");
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            __gcov_dump();
            __gcov_reset();
            std::printf("PGO: profile written\n");
        }
    }).detach();
}
#endif

extern "C" int exmbogpu_init(const SanctuaryGpuConfig* config) {
    SanctuarySettings::Load();
#ifdef EXMBO_PGO_GENERATE
    StartProfileWriter();
#endif
    g_sdk_version = config->sdk_version;
#ifdef _WIN32
    if (config->user_dir && !std::getenv("EXMBO_GPU_USER_DIR")) _putenv_s("EXMBO_GPU_USER_DIR", config->user_dir);
#else
    if (config->user_dir) setenv("EXMBO_GPU_USER_DIR", config->user_dir, 0);
#endif
    Core::Emulator::FillElfInfo(*config);
    const std::string title = config->title ? config->title : "Robot vs exMBO";
    const s32 width = config->width, height = config->height;
    g_window_thread = std::thread([title, width, height] {
        Common::SetCurrentThreadName("sanctuary:window");
        auto* window = new Frontend::WindowSDL(width, height, title.c_str());
        {
            std::scoped_lock lock{g_window_mutex};
            g_window = window;
            g_window_ready = true;
        }
        g_window_cv.notify_all();
        while (window->PollEvents()) {
            SDL_Delay(2);
        }
        LOG_INFO(Frontend, "Window closed by user");
        // Nothing below may keep the closed game around: 4 s for the plugins (a limit the loader
        // only asks them to keep) and 4 s for the rest.
        SanctuaryExit::Deadline(8000, 0);
        // Let SaveServ send the last save before the process goes.
        SanctuaryOverlay::PluginsShutdown(4000);
        // This exit runs no exit handlers, so the diagnostics file is closed here: its writer
        // drains and the final session_end record is written.
        sanctuary_net_diag_shutdown();
        runtime_report();
        std::fflush(stdout);
        SanctuaryExit::Now(0);
    });
    g_window_thread.detach();
    {
        std::unique_lock lock{g_window_mutex};
        g_window_cv.wait(lock, [] { return g_window_ready; });
    }
    Core::Loader::SymbolsResolver resolver;
    // GnmDriver creates the presenter that the VideoOut present thread uses.
    Libraries::GnmDriver::RegisterLib(&resolver);
    Libraries::VideoOut::RegisterLib(&resolver);
    return 0;
}

namespace Libraries::Kernel { void StartKernelService(); }
extern "C" void exmbogpu_register_kernel(void) {
    Libraries::Kernel::StartKernelService();
    Core::Loader::SymbolsResolver resolver;
    Libraries::Kernel::RegisterEventQueue(&resolver);
    Libraries::AvPlayer::RegisterLib(&resolver);
}

extern "C" uintptr_t exmbogpu_resolve(const char* scoped_nid) {
    const char* hash = std::strchr(scoped_nid, '#');
    const size_t length = hash ? size_t(hash - scoped_nid) : std::strlen(scoped_nid);
    for (const auto& symbol : g_symbols) {
        if (symbol.nid.size() == length && !std::memcmp(symbol.nid.data(), scoped_nid, length)) {
            return uintptr_t(symbol.address);
        }
    }
    return 0;
}

extern "C" int exmbogpu_handle_fault(void* ucontext, void* address) {
    return Core::Signals::Instance()->DispatchAccessViolation(ucontext, address) ? 1 : 0;
}

extern "C" unsigned exmbogpu_symbol_count(void) {
    return unsigned(g_symbols.size());
}

// Kernel service thread: runs boost::asio timers for equeue timer events.
namespace Libraries::Kernel {
boost::asio::io_context io_context;
static std::mutex m_asio_req;
static std::condition_variable_any cv_asio_req;
static std::atomic<u32> asio_requests;
static std::jthread service_thread;

void KernelSignalRequest() {
    std::unique_lock lock{m_asio_req};
    ++asio_requests;
    cv_asio_req.notify_one();
}

static void KernelServiceThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("sanctuary:kernel_service");
    while (!stoken.stop_requested()) {
        {
            std::unique_lock lock{m_asio_req};
            cv_asio_req.wait(lock, stoken, [] { return asio_requests != 0; });
        }
        if (stoken.stop_requested()) break;
        io_context.run();
        io_context.restart();
        asio_requests = 0;
    }
}

void StartKernelService() {
    service_thread = std::jthread{KernelServiceThread};
}

int* PS4_SYSV_ABI __Error() {
    return runtime_errno();
}
} // namespace Libraries::Kernel

// RenderDoc capture hooks: not used by the port. Screenshots (F12) are taken by the presenter:
// the game's frame without the overlay.
namespace VideoCore {
namespace {
std::atomic<u32> screenshot_requests{0};
}
void LoadRenderDoc() {}
void StartCapture() {}
void EndCapture() {}
void TriggerCapture() {}
void SetOutputDir(const std::filesystem::path&, const std::string&) {}
bool IsRenderDocLoaded() { return false; }
void RequestScreenshot(ScreenshotRequest request) {
    if (request != ScreenshotRequest::None) {
        screenshot_requests.fetch_add(1, std::memory_order_relaxed);
    }
}
u32 ConsumeGameOnlyScreenshotRequests() {
    // Development: EXMBO_SCREENSHOT_EVERY=N also saves a game-only screenshot every N seconds
    // (the window need not have focus, unlike F12). Called once per presented frame.
    static const std::chrono::seconds every{[] {
        const char* env = std::getenv("EXMBO_SCREENSHOT_EVERY");
        return env ? std::atoi(env) : 0;
    }()};
    static auto next = std::chrono::steady_clock::now() + every;
    u32 timed = 0;
    if (every.count() > 0 && std::chrono::steady_clock::now() >= next) {
        next += every;
        timed = 1;
    }
    return screenshot_requests.exchange(0, std::memory_order_acq_rel) + timed;
}
u32 ConsumeWithOverlaysScreenshotRequests() { return 0; }
ScreenshotRequests ConsumeScreenshotRequests() {
    return {.game_only_count = ConsumeGameOnlyScreenshotRequests(), .with_overlays_count = 0};
}
} // namespace VideoCore

extern "C" int exmbogpu_vibration_percent(void) {
    return SanctuarySettings::Get().vibration.load(std::memory_order_relaxed);
}

extern "C" void exmbogpu_movie_picture(void) {
    Vulkan::MovieBars::Cutscenes().NotePicture(Vulkan::MovieBars::NowMs());
}

extern "C" void exmbogpu_note_battle_start(void) {
    if (auto* rasterizer = Core::Memory::Instance()->GetRasterizer()) {
        rasterizer->GetTextureCache().NoteBattleStart();
    }
}

extern "C" void exmbogpu_request_screenshot(void) {
    VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::GameOnly);
}

extern "C" void exmbogpu_notice(const char* utf8) {
    SanctuaryOverlay::ShowNotice(utf8, 5000);
}

extern "C" int exmbogpu_mouse_prompt_distance(void) {
    return SanctuarySettings::Get().mouse_prompt_distance.load(std::memory_order_relaxed);
}

extern "C" int exmbogpu_mouse_aim_style(void) {
    return SanctuarySettings::Get().mouse_aim_style.load(std::memory_order_relaxed);
}

extern "C" int exmbogpu_mouse_aim_sensitivity(void) {
    return SanctuarySettings::Get().mouse_aim_sensitivity.load(std::memory_order_relaxed);
}

extern "C" int exmbogpu_mouse_click(void) {
    if (!SanctuarySettings::Get().mouse_click.load(std::memory_order_relaxed)) return 0;
    return Frontend::MouseClickReady() ? 1 : -1;
}

extern "C" void exmbogpu_mouse_pause_key(void) {
    Frontend::ToggleMousePause();
}

extern "C" void exmbogpu_menu_pointer(int on) {
    Frontend::SetMenuPointer(on != 0);
}

extern "C" int exmbogpu_overlay_captures_input(void) {
    return SanctuaryOverlay::CapturesInput() ? 1 : 0;
}

extern "C" int exmbogpu_text_input_begin(const char* initial, const char* prompt) {
    if (!g_window) return 0;
    g_window->BeginTextInput(initial ? initial : "", prompt ? prompt : "Text");
    return 1;
}

extern "C" int exmbogpu_choice_begin(const char* title, const char* const* items, const char* const* images,
                                    int count, int focus, int wait_release) {
    if (!g_window || count <= 0) return 0;
    // Pictures are decoded here, on the game's thread, before the list is shown.
    std::vector<SanctuaryPng::Image> pictures(count);
    for (int i = 0; images && i < count; ++i) {
        if (images[i] && !SanctuaryPng::LoadRgba(images[i], pictures[i])) {
            LOG_WARNING(Lib_SaveDataDialog, "save list: no picture from {}", images[i]);
        }
    }
    SanctuaryOverlay::BeginChoice(title ? title : "", std::vector<std::string>(items, items + count),
                             std::move(pictures), focus, wait_release != 0);
    return 1;
}

extern "C" int exmbogpu_choice_poll(void) {
    return SanctuaryOverlay::PollChoice();
}

extern "C" void exmbogpu_choice_set_owner(uint32_t joystick_id) {
    SanctuaryOverlay::SetChoiceOwner(joystick_id);
}

extern "C" void exmbogpu_choice_end(void) {
    SanctuaryOverlay::EndChoice();
}

extern "C" void exmbogpu_text_input_set_owner(uint32_t joystick_id) {
    if (g_window) g_window->SetTextInputOwner(joystick_id);
}

extern "C" int exmbogpu_png_decode(const void* png, uint64_t size, void* out, uint64_t out_size, uint32_t pitch,
                                  uint32_t* width, uint32_t* height) {
    SanctuaryPng::Image image;
    if (!SanctuaryPng::DecodeRgba(static_cast<const unsigned char*>(png), size, image)) return 0;
    const uint64_t row = uint64_t(image.width) * 4;
    if (pitch < row || uint64_t(pitch) * (image.height - 1) + row > out_size) return 0;
    for (int y = 0; y < image.height; ++y) {
        std::memcpy(static_cast<unsigned char*>(out) + uint64_t(pitch) * y, image.rgba.data() + row * y, row);
    }
    *width = uint32_t(image.width);
    *height = uint32_t(image.height);
    return 1;
}

extern "C" int exmbogpu_text_input_poll(char* out, uint64_t size) {
    if (!g_window) return 2;
    std::string text;
    const int state = g_window->PollTextInput(text);
    if (size) {
        const size_t n = std::min<size_t>(text.size(), size - 1);
        std::memcpy(out, text.data(), n);
        out[n] = 0;
    }
    return state;
}
