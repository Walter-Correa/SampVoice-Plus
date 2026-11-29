#include "diag/FreezeWatchdog.hpp"

#include <svplus/common/Logger.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>

namespace svplus::client::diag {
namespace {

constexpr std::uint64_t kPollIntervalMs  = 250;
constexpr std::uint64_t kNotRespondingMs = 3000;
constexpr std::uint64_t kWarnMs          = 5000;
constexpr std::uint64_t kErrorMs         = 30000;
constexpr std::size_t   kStackBytes      = 4096; // stack copied for the call stack scan
constexpr std::size_t   kMaxStackFrames  = 10;

std::atomic<std::uint64_t> g_frameCount{0};
std::atomic<HWND>          g_gameWindow{nullptr};
std::atomic<DWORD>         g_gameThreadId{0};
std::atomic<bool>          g_responding{true};

// Watchdog thread only.
struct WatchState {
    std::uint64_t lastPollMs{0};
    std::uint64_t lastSeenFrame{0};
    std::uint64_t stalledMs{0};
    int           stage{0}; // 0 = running, 1 = warned, 2 = error logged
    HANDLE        thread{nullptr}; // kept open for the life of the process
    bool          threadOpenTried{false};
};
WatchState    g_watch{};
std::uint32_t g_stackCopy[kStackBytes / 4]{};

struct ThreadSample {
    bool           ok{false};
    std::uintptr_t ip{0};
    std::size_t    stackWords{0};
};

std::size_t copyMemorySafe(const void* src, void* dst, std::size_t bytes) noexcept {
    __try {
        std::memcpy(dst, src, bytes);
        return bytes;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

ThreadSample sampleGameThread(HANDLE thread) noexcept {
    ThreadSample sample{};
#if defined(_M_IX86)
    if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
        return sample;
    }
    // While the game thread is suspended nothing here may take a lock it could be holding (heap,
    // loader, logger): only the register context, a memory query and a plain copy.
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL;
    if (GetThreadContext(thread, &ctx) != FALSE) {
        sample.ok = true;
        sample.ip = ctx.Eip;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(ctx.Esp)), &mbi, sizeof(mbi)) ==
                sizeof(mbi) &&
            mbi.State == MEM_COMMIT) {
            const std::uintptr_t regionEnd = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            const std::uintptr_t esp = ctx.Esp;
            const std::size_t available = regionEnd > esp ? static_cast<std::size_t>(regionEnd - esp) : 0u;
            const std::size_t bytes = (std::min)(available, kStackBytes) & ~std::size_t{3};
            sample.stackWords =
                copyMemorySafe(reinterpret_cast<const void*>(esp), g_stackCopy, bytes) / sizeof(std::uint32_t);
        }
    }
    ResumeThread(thread);
#else
    (void)thread;
#endif
    return sample;
}

bool isExecutableImageAddress(std::uintptr_t addr) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) != sizeof(mbi)) {
        return false;
    }
    constexpr DWORD kExecutable =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return mbi.State == MEM_COMMIT && mbi.Type == MEM_IMAGE && (mbi.Protect & kExecutable) != 0u;
}

/// True when the bytes right before `addr` end with a CALL (so `addr` is a plausible return address).
bool followsCallInstruction(std::uintptr_t addr) noexcept {
    std::uint8_t b[8]{};
    if (addr < 0x10008u || copyMemorySafe(reinterpret_cast<const void*>(addr - 8u), b, sizeof(b)) != sizeof(b)) {
        return false;
    }
    const auto back = [&b](int n) noexcept -> std::uint8_t { return b[8 - n]; }; // byte at addr - n
    if (back(5) == 0xE8u) return true;                                             // call rel32
    if (back(2) == 0xFFu && (back(1) & 0xF8u) == 0xD0u) return true;               // call reg
    if (back(2) == 0xFFu && (back(1) & 0xF8u) == 0x10u && (back(1) & 7u) != 4u && (back(1) & 7u) != 5u) {
        return true;                                                               // call [reg]
    }
    if (back(6) == 0xFFu && back(5) == 0x15u) return true;                         // call [disp32]
    if (back(3) == 0xFFu && back(2) == 0x14u) return true;                         // call [sib]
    if (back(7) == 0xFFu && back(6) == 0x14u) return true;                         // call [sib + disp32]
    if (back(3) == 0xFFu && (back(2) & 0xF8u) == 0x50u && (back(2) & 7u) != 4u) return true; // [reg+disp8]
    if (back(4) == 0xFFu && back(3) == 0x54u) return true;                         // call [sib + disp8]
    if (back(6) == 0xFFu && (back(5) & 0xF8u) == 0x90u && (back(5) & 7u) != 4u) return true; // [reg+disp32]
    if (back(7) == 0xFFu && back(6) == 0x94u) return true;                         // call [sib + disp32]
    return false;
}

std::string formatCodeAddress(std::uintptr_t addr) {
    char buf[200]{};
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &mod) &&
        mod != nullptr) {
        wchar_t path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(mod, path, MAX_PATH);
        if (len > 0u && len < MAX_PATH) {
            const wchar_t* base = path;
            for (const wchar_t* p = path; *p != L'\0'; ++p) {
                if (*p == L'\\' || *p == L'/') {
                    base = p + 1;
                }
            }
            char name[MAX_PATH * 3]{};
            if (WideCharToMultiByte(CP_UTF8, 0, base, -1, name, static_cast<int>(sizeof(name)), nullptr, nullptr) > 0) {
                std::snprintf(buf, sizeof(buf), "%s+0x%X", name,
                              static_cast<unsigned>(addr - reinterpret_cast<std::uintptr_t>(mod)));
                return buf;
            }
        }
    }
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(addr));
    return buf;
}

std::string describeSample(const ThreadSample& sample) {
    if (!sample.ok) {
        return "game thread position unavailable";
    }
    std::string out = "game thread at " + formatCodeAddress(sample.ip);
    std::string stack;
    std::size_t frames = 0;
    std::uintptr_t previous = 0;
    for (std::size_t i = 0; i < sample.stackWords && frames < kMaxStackFrames; ++i) {
        const std::uintptr_t value = g_stackCopy[i];
        if (value < 0x10000u || value == previous || !isExecutableImageAddress(value) ||
            !followsCallInstruction(value)) {
            continue;
        }
        if (!stack.empty()) {
            stack += ", ";
        }
        stack += formatCodeAddress(value);
        previous = value;
        ++frames;
    }
    if (!stack.empty()) {
        out += "; call stack (approximate): " + stack;
    }
    return out;
}

} // namespace

void noteGameFrame(HWND gameWindow) noexcept {
    g_frameCount.fetch_add(1u, std::memory_order_relaxed);
    if (gameWindow != nullptr) {
        g_gameWindow.store(gameWindow, std::memory_order_relaxed);
    }
    if (g_gameThreadId.load(std::memory_order_relaxed) == 0u) {
        g_gameThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
    }
}

bool isGameResponding() noexcept {
    return g_responding.load(std::memory_order_acquire);
}

void pollFreezeWatchdog() noexcept {
    auto& w = g_watch;
    const std::uint64_t now = GetTickCount64();
    if (w.lastPollMs != 0u && (now - w.lastPollMs) < kPollIntervalMs) {
        return;
    }
    const std::uint64_t elapsed = (w.lastPollMs == 0u) ? 0u : (std::min<std::uint64_t>)(now - w.lastPollMs, 1000u);
    w.lastPollMs = now;

    const std::uint64_t frames = g_frameCount.load(std::memory_order_relaxed);
    if (frames == 0u) {
        return; // nothing drawn yet: the game is still starting
    }
    if (frames != w.lastSeenFrame) {
        if (w.stage > 0) {
            SVPLUS_LOG_INF_CAT("core", "Game responding again after %.1f s",
                               static_cast<double>(w.stalledMs) / 1000.0);
        }
        w.lastSeenFrame = frames;
        w.stalledMs     = 0u;
        w.stage         = 0;
        g_responding.store(true, std::memory_order_release);
        return;
    }

    // GTA stops drawing whenever it is not in front, so only time spent in front counts, plus time
    // Windows already flags the window as not responding (a frozen window may lose the front to the
    // system's "not responding" ghost window).
    const HWND hwnd = g_gameWindow.load(std::memory_order_relaxed);
    const bool counted = hwnd != nullptr && IsIconic(hwnd) == FALSE &&
                         (GetForegroundWindow() == hwnd || IsHungAppWindow(hwnd) != FALSE);
    if (!counted) {
        return;
    }
    w.stalledMs += elapsed;
    if (w.stalledMs >= kNotRespondingMs) {
        g_responding.store(false, std::memory_order_release);
    }
    const int stage = (w.stalledMs >= kErrorMs) ? 2 : ((w.stalledMs >= kWarnMs) ? 1 : 0);
    if (stage <= w.stage) {
        return;
    }
    w.stage = stage;

    if (!w.threadOpenTried) {
        w.threadOpenTried = true;
        const DWORD tid = g_gameThreadId.load(std::memory_order_relaxed);
        if (tid != 0u) {
            w.thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
        }
    }
    const ThreadSample sample = (w.thread != nullptr) ? sampleGameThread(w.thread) : ThreadSample{};
    try {
        const std::string where = describeSample(sample);
        const unsigned long long seconds = w.stalledMs / 1000u;
        if (stage == 1) {
            SVPLUS_LOG_WRN_CAT("core", "Game not responding for %llu s (no frame drawn while in front); %s",
                               seconds, where.c_str());
        } else {
            SVPLUS_LOG_ERR_CAT("core", "Game frozen for %llu s (no frame drawn while in front); %s",
                               seconds, where.c_str());
        }
    } catch (...) {
    }
}

} // namespace svplus::client::diag
