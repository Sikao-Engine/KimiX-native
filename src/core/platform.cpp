#include <core/kimix_core.h> // umbrella first: it fixes the winsock2.h order
#include <core/clock.h>
#include <core/memory.h>
#include <core/platform.h>
#include <core/stl/string.h>
#include <core/stl/filesystem.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream> // std::cerr (previously provided by core/pch.h)
#include <iomanip>  // std::setw (backtrace printing)

static_assert(sizeof(void *) == 8 && sizeof(int) == 4 && sizeof(char) == 1,
              "illegal pointer and integer sizes.");

#ifdef KIMIX_PLATFORM_WINDOWS

#ifndef UNICODE
#define UNICODE 1
#endif
#ifndef NOMINMAX
#define NOMINMAX 1
#endif

#include <windows.h>
#include <atomic>
#include <bit>
#include <csignal>
#include <intrin.h>
#include <thread>
#pragma comment(lib, "dbghelp.lib")
#include <DbgHelp.h>

#ifdef KIMIX_DISABLE_WIN_MESSAGE_BOX
#include <crtdbg.h>
#include <stdlib.h>
#endif

namespace kimix {

void *aligned_alloc(size_t alignment, size_t size) noexcept {
    return _aligned_malloc(size, alignment);
}

void aligned_free(void *p) noexcept {
    _aligned_free(p);
}

#ifdef KIMIX_DISABLE_WIN_MESSAGE_BOX
// Disable-message-box design (ported from LuisaCompute's platform.cpp): a
// static initializer that redirects CRT asserts/runtime errors and Win32
// critical-error dialogs to stderr, so headless runs (tests, CI, agent
// subprocesses) never hang on a hidden pop-up message box. Enabled via the
// kimix_disable_win_message_box xmake option (default on), which defines
// KIMIX_DISABLE_WIN_MESSAGE_BOX on the kimix-core target.
struct DisableMessageBoxInit {
    DisableMessageBoxInit() noexcept {
#ifndef NDEBUG
        _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
        _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
        _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
        _set_error_mode(_OUT_TO_STDERR);
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    }
} disable_message_box;
#endif

size_t pagesize() noexcept {
    static thread_local auto page_size = [] {
        SYSTEM_INFO info;
        GetSystemInfo(&info);
        return static_cast<size_t>(info.dwPageSize);
    }();
    return page_size;
}

// Win32 last error helper
namespace detail {
[[nodiscard]] kimix::string win32_last_error_message() {
    void *buffer = nullptr;
    auto err_code = GetLastError();
    FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err_code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        (LPSTR)&buffer, 0, nullptr);
    auto value = static_cast<char *>(buffer);
    kimix::string err_msg{value};
    LocalFree(buffer);
    return err_msg;
}
} // namespace detail

void *dynamic_module_load(const kimix::filesystem::path &path) noexcept {
    // Never path.string(): it converts wide->ACP with error checking and
    // throws std::system_error on unrepresentable characters, which
    // terminates in this exception-free build. to_string() degrades lossily.
    auto path_string = to_string(path);
    auto module = LoadLibraryA(path_string.c_str());
    if (module == nullptr) [[unlikely]] {
        std::fprintf(stderr, "[kimix][warning] Failed to load dynamic module '%s', reason: %s (%s:%d)\n",
                     path_string.c_str(), detail::win32_last_error_message().c_str(), __FILE__, __LINE__);
    }
    return module;
}

void dynamic_module_destroy(void *handle) noexcept {
    if (handle != nullptr) { FreeLibrary(reinterpret_cast<HMODULE>(handle)); }
}

void *dynamic_module_find_symbol(void *handle, const char *name) noexcept {
    auto symbol = GetProcAddress(reinterpret_cast<HMODULE>(handle), name);
    if (symbol == nullptr) [[unlikely]] {
        std::fprintf(stderr, "[kimix][warning] Failed to load symbol '%s'.\n", name);
    }
    return reinterpret_cast<void *>(symbol);
}

kimix::string dynamic_module_name(kimix::string_view name) noexcept {
    kimix::string s{name};
    s.append(".dll");
    return s;
}

namespace platform {

// ANSI code page (CP_ACP) conversion primitives. See the contract documented
// in core/platform.h. These never allocate: the caller owns the buffers,
// which is what makes them safe to export across module boundaries even where
// each module links its own mimalloc instance.
size_t narrow_to_wide_acp(string_view text, wchar_t *dst, size_t capacity) noexcept {
    if (text.size() > static_cast<size_t>(INT_MAX) || capacity > static_cast<size_t>(INT_MAX)) {
        return 0u;
    }
    const int len = static_cast<int>(text.size());
    // Query (dst == nullptr): returns the required wchar_t count, 0 for
    // empty input or bytes the ANSI code page cannot represent
    // (MB_ERR_INVALID_CHARS). Fill: writes up to `capacity` wchar_t. Whether
    // the count includes the null terminator varies between Windows builds
    // (documented as included; observed as excluded), so callers size the
    // buffer with the query result and strip trailing nulls instead of
    // trusting it.
    return static_cast<size_t>(::MultiByteToWideChar(
        CP_ACP, MB_ERR_INVALID_CHARS, text.data(), len, dst, static_cast<int>(capacity)));
}

size_t wide_to_narrow_acp(wstring_view text, char *dst, size_t capacity, bool strict) noexcept {
    if (text.size() > static_cast<size_t>(INT_MAX) || capacity > static_cast<size_t>(INT_MAX)) {
        return 0u;
    }
    const DWORD flags = strict ? (WC_ERR_INVALID_CHARS | WC_NO_BEST_FIT_CHARS) : 0u;
    return static_cast<size_t>(::WideCharToMultiByte(
        CP_ACP, flags, text.data(), static_cast<int>(text.size()),
        dst, static_cast<int>(capacity), nullptr, nullptr));
}

struct ConcurrentFileReader {
    static constexpr uint32_t kMaxSlots = 64u;
    static constexpr size_t kMaxSingleReadBytes = size_t{1u} << 30u; // 1 GiB (DWORD-safe)

    // Slot 0 is always the primary handle (owned iff `owned_primary == true`).
    // Slots 1..slot_count-1 are lazily cloned via ReOpenFile on first concurrent
    // checkout and are always owned by this reader.
    HANDLE slots[kMaxSlots];
    bool reopen_failed[kMaxSlots];
    uint32_t slot_count{1u};
    uint64_t valid_mask{1ull};
    DWORD reopen_flags{0u}; // ONLY FILE_FLAG_* bits (NEVER FILE_ATTRIBUTE_*!)
    bool owned_primary{false};

    // Bit i == 1 means slot i is currently leased exclusively by one thread.
    // Because slot i is owned exclusively while bit i is set, lazy ReOpenFile
    // initialization of `slots[i]` / `reopen_failed[i]` requires NO mutex!
    std::atomic<uint64_t> busy_mask{0u};
};

namespace src_core_platform_concurrent_file_reader {

[[nodiscard]] DWORD hint_flag(ConcurrentFileReadHint hint) noexcept {
    switch (hint) {
        case ConcurrentFileReadHint::Sequential:
            return FILE_FLAG_SEQUENTIAL_SCAN;
        case ConcurrentFileReadHint::Random:
            return FILE_FLAG_RANDOM_ACCESS;
        case ConcurrentFileReadHint::Default:
        default:
            return 0u;
    }
}

[[nodiscard]] uint32_t resolve_slot_count(uint32_t max_concurrency) noexcept {
    if (max_concurrency != 0u) {
        return std::clamp<uint32_t>(max_concurrency, 1u, ConcurrentFileReader::kMaxSlots);
    }
    auto hw = std::thread::hardware_concurrency();
    if (hw == 0u) { hw = 8u; }
    return std::clamp<uint32_t>(hw, 4u, 16u);
}

[[nodiscard]] ConcurrentFileReader *allocate_reader(
    HANDLE primary, bool owned, DWORD reopen_flags, uint32_t max_concurrency) noexcept {
    auto *r = static_cast<ConcurrentFileReader *>(kimix::allocate(sizeof(ConcurrentFileReader)));
    if (r == nullptr) { return nullptr; }
    ::new (r) ConcurrentFileReader{};
    for (uint32_t i = 0u; i < ConcurrentFileReader::kMaxSlots; ++i) {
        r->slots[i] = INVALID_HANDLE_VALUE;
        r->reopen_failed[i] = false;
    }
    r->slots[0] = primary;
    r->owned_primary = owned;
    r->reopen_flags = reopen_flags;
    r->slot_count = resolve_slot_count(max_concurrency);
    r->valid_mask = (r->slot_count >= 64u)
                        ? ~uint64_t{0u}
                        : ((uint64_t{1u} << r->slot_count) - 1ull);
    r->busy_mask.store(0u, std::memory_order_relaxed);
    return r;
}

[[nodiscard]] uint32_t acquire_slot(ConcurrentFileReader &r) noexcept {
    uint64_t mask = r.busy_mask.load(std::memory_order_relaxed);
    for (;;) {
        const uint64_t free_bits = (~mask) & r.valid_mask;
        if (free_bits == 0u) {
            return ConcurrentFileReader::kMaxSlots; // all slots busy -> fallback to slot 0
        }
        const uint32_t bit = static_cast<uint32_t>(std::countr_zero(free_bits));
        const uint64_t desired = mask | (uint64_t{1u} << bit);
        if (r.busy_mask.compare_exchange_weak(
                mask, desired,
                std::memory_order_acquire, std::memory_order_relaxed)) {
            return bit;
        }
    }
}

struct SlotRelease {
    ConcurrentFileReader *reader;
    uint32_t slot_idx;
    ~SlotRelease() noexcept {
        if (reader != nullptr && slot_idx < ConcurrentFileReader::kMaxSlots) {
            reader->busy_mask.fetch_and(
                ~(uint64_t{1u} << slot_idx), std::memory_order_release);
        }
    }
};

} // namespace src_core_platform_concurrent_file_reader

bool prefers_concurrent_positional_read() noexcept {
    static const bool preferred = []() noexcept {
        char value[8]{};
        auto length = ::GetEnvironmentVariableA(
            "KIMIX_WIN_CONCURRENT_FILE_READ", value,
            static_cast<DWORD>(sizeof(value)));
        if (length == 0u) { return true; }
        return !(length == 1u && value[0] == '0');
    }();
    return preferred;
}

bool concurrent_file_reader_read(
    ConcurrentFileReader *reader,
    uint64_t offset,
    void *dst,
    size_t size,
    uint32_t *out_native_error) noexcept {
    if (reader == nullptr) {
        if (out_native_error != nullptr) {
            *out_native_error = static_cast<uint32_t>(ERROR_INVALID_HANDLE);
        }
        return false;
    }
    if (size == 0u) { return true; }
    if (dst == nullptr || offset > UINT64_MAX - size) {
        if (out_native_error != nullptr) {
            *out_native_error = static_cast<uint32_t>(ERROR_INVALID_PARAMETER);
        }
        return false;
    }

    const uint32_t slot_idx = src_core_platform_concurrent_file_reader::acquire_slot(*reader);
    src_core_platform_concurrent_file_reader::SlotRelease release{reader, slot_idx};

    HANDLE h = reader->slots[0];
    if (slot_idx < ConcurrentFileReader::kMaxSlots) {
        if (slot_idx > 0u &&
            reader->slots[slot_idx] == INVALID_HANDLE_VALUE &&
            !reader->reopen_failed[slot_idx]) {
            HANDLE cloned = ::ReOpenFile(
                reader->slots[0], GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                reader->reopen_flags);
            if (cloned == INVALID_HANDLE_VALUE &&
                ::GetLastError() == ERROR_SHARING_VIOLATION) {
                // Borrowed handle may have been opened with FILE_SHARE_READ only.
                cloned = ::ReOpenFile(
                    reader->slots[0], GENERIC_READ, FILE_SHARE_READ, reader->reopen_flags);
            }
            if (cloned != INVALID_HANDLE_VALUE) {
                reader->slots[slot_idx] = cloned;
            } else {
                reader->reopen_failed[slot_idx] = true;
            }
        }
        if (reader->slots[slot_idx] != INVALID_HANDLE_VALUE) {
            h = reader->slots[slot_idx];
        }
    }

    auto *cursor = static_cast<std::byte *>(dst);
    size_t consumed = 0u;
    while (consumed < size) {
        const uint64_t pos = offset + consumed;
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(pos & 0xffffffffull);
        ov.OffsetHigh = static_cast<DWORD>(pos >> 32u);
        const auto chunk = static_cast<DWORD>(
            std::min<size_t>(size - consumed, ConcurrentFileReader::kMaxSingleReadBytes));
        DWORD got = 0u;
        if (::ReadFile(h, cursor + consumed, chunk, &got, &ov) == FALSE) {
            if (out_native_error != nullptr) {
                *out_native_error = static_cast<uint32_t>(::GetLastError());
            }
            return false;
        }
        if (got == 0u) {
            if (out_native_error != nullptr) {
                *out_native_error = static_cast<uint32_t>(ERROR_HANDLE_EOF);
            }
            return false;
        }
        consumed += static_cast<size_t>(got);
    }
    return true;
}

ConcurrentFileReader *concurrent_file_reader_open_wide(
    const wchar_t *path_wide,
    ConcurrentFileReadHint hint,
    uint32_t max_concurrency,
    uint64_t *out_size_bytes) noexcept {
    if (path_wide == nullptr || path_wide[0] == L'\0') { return nullptr; }
    const DWORD flags = FILE_ATTRIBUTE_NORMAL | src_core_platform_concurrent_file_reader::hint_flag(hint);
    HANDLE handle = ::CreateFileW(
        path_wide, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, flags, nullptr);
    if (handle == INVALID_HANDLE_VALUE) { return nullptr; }
    LARGE_INTEGER size{};
    if (::GetFileSizeEx(handle, &size) == FALSE || size.QuadPart < 0) {
        ::CloseHandle(handle);
        return nullptr;
    }
    // ReOpenFile accepts ONLY FILE_FLAG_* bits (never FILE_ATTRIBUTE_*).
    auto *reader = src_core_platform_concurrent_file_reader::allocate_reader(
        handle, true, src_core_platform_concurrent_file_reader::hint_flag(hint), max_concurrency);
    if (reader == nullptr) {
        ::CloseHandle(handle);
        return nullptr;
    }
    if (out_size_bytes != nullptr) {
        *out_size_bytes = static_cast<uint64_t>(size.QuadPart);
    }
    return reader;
}

ConcurrentFileReader *concurrent_file_reader_open(
    string_view path_utf8,
    ConcurrentFileReadHint hint,
    uint32_t max_concurrency,
    uint64_t *out_size_bytes) noexcept {
    if (path_utf8.empty() || path_utf8.size() > static_cast<size_t>(INT_MAX)) {
        return nullptr;
    }
    if (std::memchr(path_utf8.data(), '\0', path_utf8.size()) != nullptr) {
        return nullptr;
    }
    const int len = static_cast<int>(path_utf8.size());
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, path_utf8.data(), len, nullptr, 0);
    if (needed <= 0) { return nullptr; }
    if (needed > INT_MAX - 1) { return nullptr; }
    wchar_t stack_buffer[512];
    wchar_t *wide = stack_buffer;
    constexpr int stack_capacity = static_cast<int>(sizeof(stack_buffer) / sizeof(stack_buffer[0]));
    const bool heap_allocated = needed >= stack_capacity;
    kimix::wstring heap_wide;
    if (heap_allocated) {
        heap_wide.resize(static_cast<size_t>(needed) + 1u);
        wide = heap_wide.data();
    }
    const int written = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, path_utf8.data(), len, wide, needed);
    if (written <= 0) { return nullptr; }
    wide[written] = L'\0';
    return concurrent_file_reader_open_wide(wide, hint, max_concurrency, out_size_bytes);
}

ConcurrentFileReader *concurrent_file_reader_open_narrow(
    string_view path_narrow,
    ConcurrentFileReadHint hint,
    uint32_t max_concurrency,
    uint64_t *out_size_bytes) noexcept {
    if (path_narrow.empty()) { return nullptr; }
    if (std::memchr(path_narrow.data(), '\0', path_narrow.size()) != nullptr) {
        return nullptr;
    }
    // Preserve fopen()'s ANSI code page (CP_ACP) path semantics without
    // allocating across module boundaries: measure with the exported primitive,
    // fill a stack buffer or a local heap buffer, then open wide.
    const auto needed = narrow_to_wide_acp(path_narrow, nullptr, 0u);
    if (needed == 0u) { return nullptr; }
    constexpr size_t stack_capacity = 512u;
    wchar_t stack_buffer[stack_capacity];
    kimix::wstring heap_wide;
    wchar_t *wide = stack_buffer;
    const bool heap_allocated = needed >= stack_capacity;
    if (heap_allocated) {
        if (needed > static_cast<size_t>(INT_MAX) - 1u) { return nullptr; }
        heap_wide.resize(needed + 1u);
        wide = heap_wide.data();
    }
    const auto capacity = heap_allocated ? needed + 1u : stack_capacity;
    const auto written = narrow_to_wide_acp(path_narrow, wide, capacity);
    if (written == 0u) { return nullptr; }
    // narrow_to_wide_acp()'s returned count may or may not include the
    // terminator depending on the Windows build; the buffer always has room
    // for `needed` wchar_t (plus one when heap allocated), so terminate safely.
    const auto terminator = std::min<size_t>(written, capacity - 1u);
    wide[terminator] = L'\0';
    return concurrent_file_reader_open_wide(wide, hint, max_concurrency, out_size_bytes);
}

ConcurrentFileReader *concurrent_file_reader_from_native_handle(
    void *native_handle,
    ConcurrentFileReadHint hint,
    uint32_t max_concurrency) noexcept {
    if (native_handle == nullptr ||
        reinterpret_cast<HANDLE>(native_handle) == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    return src_core_platform_concurrent_file_reader::allocate_reader(
        reinterpret_cast<HANDLE>(native_handle), false,
        src_core_platform_concurrent_file_reader::hint_flag(hint), max_concurrency);
}

void concurrent_file_reader_destroy(ConcurrentFileReader *reader) noexcept {
    if (reader == nullptr) { return; }
    for (uint32_t i = 1u; i < reader->slot_count && i < ConcurrentFileReader::kMaxSlots; ++i) {
        if (reader->slots[i] != INVALID_HANDLE_VALUE) {
            ::CloseHandle(reader->slots[i]);
        }
    }
    if (reader->owned_primary && reader->slots[0] != INVALID_HANDLE_VALUE) {
        ::CloseHandle(reader->slots[0]);
    }
    reader->~ConcurrentFileReader();
    kimix::deallocate(reader);
}

void *concurrent_file_reader_native_handle(const ConcurrentFileReader *reader) noexcept {
    if (reader == nullptr) { return nullptr; }
    return reader->slots[0];
}

}// namespace platform

kimix::string cpu_name() noexcept {
    int32_t brand[12];
    __cpuid(&brand[0], static_cast<int>(0x80000002u));
    __cpuid(&brand[4], static_cast<int>(0x80000003u));
    __cpuid(&brand[8], static_cast<int>(0x80000004u));
    return reinterpret_cast<const char *>(brand);
}

kimix::string current_executable_path() noexcept {
    constexpr auto max_path_length = 4096;
    wchar_t path[max_path_length] = {};
    auto nchar = GetModuleFileNameW(nullptr, path, max_path_length);
    if (nchar == 0 || (nchar == max_path_length && GetLastError() == ERROR_INSUFFICIENT_BUFFER)) {
        std::fprintf(stderr, "[kimix][error] Failed to get current executable path. (%s:%d)\n", __FILE__, __LINE__);
        return {};
    }
    // Convert wide -> narrow through CP_ACP, lossily replacing characters the
    // code page cannot represent (the same semantics LoadLibraryA/fopen apply
    // to narrow strings later). A plain wchar_t->char truncation would turn
    // them into garbage bytes that path_from_narrow() then rejects.
    const int len = static_cast<int>(nchar);
    const int needed = WideCharToMultiByte(CP_ACP, 0, path, len, nullptr, 0,
                                           nullptr, nullptr);
    if (needed <= 0) { return {}; }
    kimix::string result(static_cast<size_t>(needed), '\0');
    if (WideCharToMultiByte(CP_ACP, 0, path, len, result.data(), needed,
                            nullptr, nullptr) != needed) {
        return {};
    }
    return result;
}

kimix::vector<TraceItem> backtrace() {
    void *stack[100];
    auto process = GetCurrentProcess();
    static bool sym_initialized = false;
    if (!sym_initialized) {
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        sym_initialized = SymInitialize(process, nullptr, TRUE);
    }
    auto frame_count = CaptureStackBackTrace(0, 100, stack, nullptr);

    struct Symbol : SYMBOL_INFO {
        char name_storage[1023];
    } symbol{};
    symbol.MaxNameLen = 1024;
    symbol.SizeOfStruct = sizeof(SYMBOL_INFO);
    IMAGEHLP_MODULE64 module{};
    module.SizeOfStruct = sizeof(IMAGEHLP_MODULE64);
    kimix::vector<TraceItem> trace;
    trace.reserve(frame_count - 1u);
    for (auto i = 1u; i < frame_count; i++) {
        auto address = reinterpret_cast<uint64_t>(stack[i]);
        auto displacement = 0ull;
        if (SymFromAddr(process, address, &displacement, &symbol)) {
            TraceItem item{};
            if (SymGetModuleInfo64(process, symbol.ModBase, &module)) {
                item.module = module.ModuleName;
            } else {
                item.module = "???";
            }
            item.symbol = symbol.Name;
            item.address = address;
            item.offset = displacement;
            trace.emplace_back(std::move(item));
        } else {
            std::cerr << kimix::format("Failed to get stacktrace at 0x{:012}: {}\n", address, detail::win32_last_error_message());
        }
    }
    return trace;
}

namespace platform_detail {

void print_stack_trace() {
    auto trace = backtrace();
    std::cerr << "----- Stack Trace (" << trace.size() << " frames) -----\n";
    for (size_t i = 0; i < trace.size(); ++i) {
        std::cerr << "  [" << std::setw(2) << i << "] ";
        if (!trace[i].symbol.empty()) {
            std::cerr << trace[i].symbol;
        } else {
            std::cerr << "0x" << std::hex << trace[i].address << std::dec;
        }
        if (!trace[i].module.empty() && trace[i].module != "???") {
            std::cerr << "  at " << trace[i].module << "+0x" << std::hex << trace[i].offset << std::dec;
        }
        std::cerr << "\n";
    }
    std::cerr << "----- End Stack Trace -----\n";
}

LONG WINAPI UnhandledExceptionFilter(EXCEPTION_POINTERS * /*exc*/) {
    std::cerr << "!!! Unhandled structured exception !!!\n";
    print_stack_trace();
    ExitProcess(1);
    return EXCEPTION_EXECUTE_HANDLER;
}

void OnTerminate() {
    std::cerr << "!!! std::terminate called (uncaught exception) !!!\n";
    print_stack_trace();
    ExitProcess(1);
}

void OnSigAbort(int) {
    std::cerr << "!!! SIGABRT / std::abort() called !!!\n";
    print_stack_trace();
    _exit(3);
}

struct StackTracerInit {
    StackTracerInit() noexcept {
        SetUnhandledExceptionFilter(UnhandledExceptionFilter);
        std::set_terminate(OnTerminate);
        std::signal(SIGABRT, OnSigAbort);
    }
} stack_tracer_init;

}// namespace platform_detail


char env_separator() noexcept {
    return ';';
}

} // namespace kimix
#else
// Unix implementation (ported from LuisaCompute's src/core/platform.cpp):
// backtrace() via ::backtrace + ::backtrace_symbols, with the same crash
// reporting (unhandled exception / SIGABRT) the Windows side registers.
#include <unistd.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <cxxabi.h>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
namespace kimix {

void *aligned_alloc(size_t alignment, size_t size) noexcept {
    return ::aligned_alloc(alignment, size);
}
void aligned_free(void *p) noexcept { free(p); }

size_t pagesize() noexcept {
    static thread_local auto page_size = sysconf(_SC_PAGESIZE);
    return static_cast<size_t>(page_size);
}

void *dynamic_module_load(const kimix::filesystem::path &path) noexcept {
    auto p = path.string();
    return dlopen(p.c_str(), RTLD_LAZY);
}

void dynamic_module_destroy(void *handle) noexcept {
    if (handle) dlclose(handle);
}

void *dynamic_module_find_symbol(void *handle, const char *name) noexcept {
    return dlsym(handle, name);
}

kimix::string dynamic_module_name(kimix::string_view name) noexcept {
    kimix::string s{"lib"};
    s.append(name).append(".so");
    return s;
}

kimix::string cpu_name() noexcept {
    return "Unknown CPU";
}

kimix::string current_executable_path() noexcept {
    char buf[4096] = {};
    auto len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) return kimix::string(buf, static_cast<size_t>(len));
    return "";
}

namespace src_core_platform {
// Demangle a mangled C++ symbol (no-op when the name is not mangled).
kimix::string demangle(const char *name) noexcept {
    auto status = 0;
    auto *buffer = abi::__cxa_demangle(name, nullptr, nullptr, &status);
    kimix::string demangled{buffer == nullptr ? name : buffer};
    free(buffer);
    return demangled;
}

// Parse a hexadecimal string_view without throwing (std::stoull would throw
// std::invalid_argument / std::out_of_range, which terminates in this
// exception-free build - and backtrace() must stay usable from crash paths).
uint64_t parse_hex(kimix::string_view text) noexcept {
    uint64_t value = 0;
    for (const char c : text) {
        const int digit =
            (c >= '0' && c <= '9')   ? c - '0' :
            (c >= 'a' && c <= 'f')   ? c - 'a' + 10 :
            (c >= 'A' && c <= 'F')   ? c - 'A' + 10 : -1;
        if (digit < 0) {
            break;
        }
        value = value * 16 + static_cast<uint64_t>(digit);
    }
    return value;
}
} // namespace src_core_platform
using namespace src_core_platform;

kimix::vector<TraceItem> backtrace() {
    void *trace[100u];
    auto count = ::backtrace(trace, 100);
    if (count <= 0) {
        return {};
    }
    auto *info = ::backtrace_symbols(trace, count);
    if (info == nullptr) {
        return {};
    }
    kimix::vector<TraceItem> trace_info;
    trace_info.reserve(static_cast<size_t>(count) - 1u);
    for (auto i = 1 /* skip the backtrace() frame itself */; i < count; i++) {
        TraceItem item{};
        const kimix::string_view raw_item{info[i]};
        if (raw_item.empty()) {
            continue;
        }
#ifdef __APPLE__
        // macOS format: "<idx> <module> <address> <symbol> + <offset>".
        std::istringstream iss{std::string(raw_item)};
        auto index = 0;
        char plus = '+';
        iss >> index >> item.module >> std::hex >> item.address >> item.symbol >>
            plus >> std::dec >> item.offset;
        item.symbol = demangle(item.symbol.c_str());
#else
        // Linux/glibc format: "binary_name(function_name+offset) [address]".
        const auto right_bracket = raw_item.rfind(']');
        const auto left_bracket = raw_item.rfind("[0x");
        if (right_bracket == kimix::string_view::npos ||
            left_bracket == kimix::string_view::npos ||
            right_bracket < left_bracket + 3) {
            free(info);
            return trace_info;
        }
        const auto address =
            raw_item.substr(left_bracket + 3, right_bracket - left_bracket - 3);
        item.address = parse_hex(address);
        const auto raw_prefix = raw_item.substr(0, left_bracket);
        const auto right_parenthesis = raw_prefix.rfind(')');
        const auto left_parenthesis = raw_prefix.rfind('(');
        if (right_parenthesis == kimix::string_view::npos ||
            left_parenthesis == kimix::string_view::npos ||
            right_parenthesis < left_parenthesis) {
            continue;
        }
        item.module = kimix::string(raw_prefix.substr(0, left_parenthesis));
        auto symbol_name =
            raw_prefix.substr(left_parenthesis + 1,
                              right_parenthesis - left_parenthesis - 1);
        const auto plus = symbol_name.rfind('+');
        if (plus != kimix::string_view::npos) {
            item.offset = parse_hex(symbol_name.substr(plus + 1));
            symbol_name = symbol_name.substr(0, plus);
        }
        item.symbol = demangle(kimix::string(symbol_name).c_str());
#endif
        trace_info.emplace_back(std::move(item));
    }
    free(info);
    return trace_info;
}

namespace platform_detail {

void print_stack_trace() {
    auto trace = backtrace();
    std::cerr << "----- Stack Trace (" << trace.size() << " frames) -----\n";
    for (size_t i = 0; i < trace.size(); ++i) {
        std::cerr << "  [" << std::setw(2) << i << "] ";
        if (!trace[i].symbol.empty()) {
            std::cerr << trace[i].symbol;
        } else {
            std::cerr << "0x" << std::hex << trace[i].address << std::dec;
        }
        if (!trace[i].module.empty() && trace[i].module != "???") {
            std::cerr << "  at " << trace[i].module << "+0x" << std::hex
                      << trace[i].offset << std::dec;
        }
        std::cerr << "\n";
    }
    std::cerr << "----- End Stack Trace -----\n";
    std::cerr.flush();
}

void OnTerminate() {
    std::cerr << "!!! std::terminate called (uncaught exception) !!!\n";
    print_stack_trace();
    _exit(1);
}

void OnSigAbort(int) {
    std::cerr << "!!! SIGABRT / std::abort() called !!!\n";
    print_stack_trace();
    _exit(3);
}

struct StackTracerInit {
    StackTracerInit() noexcept {
        std::set_terminate(OnTerminate);
        std::signal(SIGABRT, OnSigAbort);
    }
} stack_tracer_init;

} // namespace platform_detail

namespace platform {

struct ConcurrentFileReader {
    static constexpr size_t kMaxSingleReadBytes = size_t{1u} << 30u;
    int fd{-1};
    bool owned{false};
};

namespace src_core_platform_concurrent_file_reader {

[[nodiscard]] int open_read_flags() noexcept {
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    return flags;
}

void apply_fadvise_hint(int fd, ConcurrentFileReadHint hint) noexcept {
#if defined(__linux__)
    int advice = POSIX_FADV_NORMAL;
    switch (hint) {
        case ConcurrentFileReadHint::Sequential: advice = POSIX_FADV_SEQUENTIAL; break;
        case ConcurrentFileReadHint::Random: advice = POSIX_FADV_RANDOM; break;
        case ConcurrentFileReadHint::Default:
        default: break;
    }
    static_cast<void>(::posix_fadvise(fd, 0, 0, advice));
#else
    static_cast<void>(fd);
    static_cast<void>(hint);
#endif
}

} // namespace src_core_platform_concurrent_file_reader

bool prefers_concurrent_positional_read() noexcept {
    return false;
}

bool concurrent_file_reader_read(
    ConcurrentFileReader *reader,
    uint64_t offset,
    void *dst,
    size_t size,
    uint32_t *out_native_error) noexcept {
    if (reader == nullptr || reader->fd < 0) {
        if (out_native_error != nullptr) {
            *out_native_error = static_cast<uint32_t>(EBADF);
        }
        return false;
    }
    if (size == 0u) { return true; }
    if (dst == nullptr ||
        offset > UINT64_MAX - size ||
        offset + size > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
        if (out_native_error != nullptr) {
            *out_native_error = static_cast<uint32_t>(EINVAL);
        }
        return false;
    }
    auto *cursor = static_cast<std::byte *>(dst);
    size_t consumed = 0u;
    while (consumed < size) {
        const auto chunk = std::min<size_t>(
            size - consumed, ConcurrentFileReader::kMaxSingleReadBytes);
        const auto n = ::pread(
            reader->fd, cursor + consumed, chunk,
            static_cast<off_t>(offset + consumed));
        if (n < 0) {
            if (errno == EINTR) { continue; }
            if (out_native_error != nullptr) {
                *out_native_error = static_cast<uint32_t>(errno);
            }
            return false;
        }
        if (n == 0) {
            if (out_native_error != nullptr) { *out_native_error = 0u; }
            return false;
        }
        consumed += static_cast<size_t>(n);
    }
    return true;
}

ConcurrentFileReader *concurrent_file_reader_open(
    string_view path_utf8,
    ConcurrentFileReadHint hint,
    uint32_t max_concurrency,
    uint64_t *out_size_bytes) noexcept {
    if (path_utf8.empty() ||
        std::memchr(path_utf8.data(), '\0', path_utf8.size()) != nullptr) {
        return nullptr;
    }
    kimix::string path{path_utf8};
    const int fd = ::open(
        path.c_str(), src_core_platform_concurrent_file_reader::open_read_flags());
    if (fd < 0) { return nullptr; }
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size < 0) {
        ::close(fd);
        return nullptr;
    }
    static_cast<void>(max_concurrency);
    src_core_platform_concurrent_file_reader::apply_fadvise_hint(fd, hint);
    auto *reader = static_cast<ConcurrentFileReader *>(kimix::allocate(sizeof(ConcurrentFileReader)));
    if (reader == nullptr) {
        ::close(fd);
        return nullptr;
    }
    ::new (reader) ConcurrentFileReader{};
    reader->fd = fd;
    reader->owned = true;
    if (out_size_bytes != nullptr) {
        *out_size_bytes = static_cast<uint64_t>(st.st_size);
    }
    return reader;
}

ConcurrentFileReader *concurrent_file_reader_open_narrow(
    string_view path_narrow,
    ConcurrentFileReadHint hint,
    uint32_t max_concurrency,
    uint64_t *out_size_bytes) noexcept {
    // POSIX paths are plain byte strings. Reject embedded NULs here instead of
    // letting open(path.c_str()) silently open a truncated prefix.
    if (path_narrow.empty() ||
        std::memchr(path_narrow.data(), '\0', path_narrow.size()) != nullptr) {
        return nullptr;
    }
    return concurrent_file_reader_open(
        path_narrow, hint, max_concurrency, out_size_bytes);
}

ConcurrentFileReader *concurrent_file_reader_from_native_handle(
    void *native_handle,
    ConcurrentFileReadHint hint,
    uint32_t max_concurrency) noexcept {
    static_cast<void>(max_concurrency);
    if (native_handle == nullptr) { return nullptr; }
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(native_handle));
    if (fd < 0) { return nullptr; }
    src_core_platform_concurrent_file_reader::apply_fadvise_hint(fd, hint);
    auto *reader = static_cast<ConcurrentFileReader *>(kimix::allocate(sizeof(ConcurrentFileReader)));
    if (reader == nullptr) { return nullptr; }
    ::new (reader) ConcurrentFileReader{};
    reader->fd = fd;
    reader->owned = false;
    return reader;
}

void concurrent_file_reader_destroy(ConcurrentFileReader *reader) noexcept {
    if (reader == nullptr) { return; }
    if (reader->owned && reader->fd >= 0) { ::close(reader->fd); }
    reader->~ConcurrentFileReader();
    kimix::deallocate(reader);
}

void *concurrent_file_reader_native_handle(const ConcurrentFileReader *reader) noexcept {
    if (reader == nullptr || reader->fd < 0) { return nullptr; }
    return reinterpret_cast<void *>(static_cast<intptr_t>(reader->fd));
}

} // namespace platform

char env_separator() noexcept { return ':'; }

} // namespace kimix
#endif
