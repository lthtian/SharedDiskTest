#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <sstream>
#include <string_view>
#include <type_traits>
#include <windows.h>

namespace logging {

// The OS closes the file at process exit, including when server workers are still active.
inline HANDLE file = INVALID_HANDLE_VALUE;
inline SRWLOCK lock = SRWLOCK_INIT;
inline bool console = false;
inline bool enabled = false;
inline bool traceEnabled = false;
inline bool summaryEnabled = false;

inline std::string utf8(std::wstring_view value) {
    const auto size = static_cast<int>(value.size());
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, value.data(), size, nullptr, 0, nullptr, nullptr);
    std::string result(bytes, '\0');
    if (bytes) WideCharToMultiByte(CP_UTF8, 0, value.data(), size, result.data(), bytes, nullptr, nullptr);
    return result;
}

class Line {
public:
    Line(const char* module, bool error, bool active) noexcept : error(error) {
        if (!active) return;
        try {
            SYSTEMTIME now{};
            GetLocalTime(&now);
            char time[32]{};
            std::snprintf(time, sizeof(time), "%04hu-%02hu-%02hu %02hu:%02hu:%02hu.%03hu",
                          now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
            message.emplace();
            *message << '[' << time << "] [" << module << "] ";
        } catch (...) { message.reset(); }
    }

    template<class T>
    Line(const char* module, bool error, bool active, const T& first) noexcept : Line(module, error, active) {
        *this >> first;
    }

    Line(const Line&) = delete;
    Line& operator=(const Line&) = delete;

    template<class T> Line& operator>>(const T& value) noexcept {
        if (!message) return *this;
        try {
            if constexpr (std::is_convertible_v<const T&, std::wstring_view>) *message << utf8(value);
            else *message << value;
        } catch (...) { message.reset(); }
        return *this;
    }

    ~Line() noexcept {
        if (!message) return;
        try {
            *message << '\n';
            const auto text = message->str();
            AcquireSRWLockExclusive(&lock);
            if (file != INVALID_HANDLE_VALUE) {
                DWORD written;
                WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
            }
            if (console) {
                FILE* output = error ? stderr : stdout;
                std::fwrite(text.data(), 1, text.size(), output);
                std::fflush(output);
            }
            ReleaseSRWLockExclusive(&lock);
        } catch (...) {} // Log failures must not interrupt disk I/O or cleanup.
    }

private:
    bool error;
    std::optional<std::ostringstream> message;
};

struct Module {
    const char* name;

    template<class T> Line operator>>(const T& value) const noexcept {
        return Line(name, false, enabled, value);
    }
    Line trace() const noexcept { return Line(name, false, traceEnabled); }
    Line error() const noexcept { return Line(name, true, enabled); }
};

struct IoDetails {
    uint64_t baseBytes = 0;
    uint64_t writebackBytes = 0;
    uint64_t restoreBytes = 0;  // 读取还原点增量的字节，包含其缓存命中。
    uint64_t headerBytes = 0;
    uint64_t cacheHitBytes = 0; // 基础卷与私有回写中，由服务端内存满足的读取字节。
    uint64_t overwrittenBytes = 0;
    uint64_t indexMerges = 0;
    uint64_t localBytes = 0; // 客户机本地回写满足的字节数。
};

class IoSummary {
public:
    explicit IoSummary(const std::string& exportName, const std::string* peer = nullptr, unsigned port = 0) noexcept
        : exportName(exportName), peer(peer), port(port) {
        if (summaryEnabled) {
            timer = CreateThreadpoolTimer(onTimer, this, nullptr);
            if (!timer) {
                const DWORD error = GetLastError();
                module().error() >> "cannot start I/O summary timer win32_error=" >> error;
            }
        }
    }
    IoSummary(const IoSummary&) = delete;
    IoSummary& operator=(const IoSummary&) = delete;
    ~IoSummary() { finish(); }

    void record(std::string_view message, uint32_t bytes, const IoDetails& details) noexcept {
        if (!timer) return;
        const auto word = message.substr(0, message.find_first_of(" \t\r\n"));
        for (size_t i = 0; i < words.size(); ++i) {
            if (word != words[i]) continue;

            AcquireSRWLockExclusive(&pendingLock);
            auto& stats = pending[i];
            ++stats.requests;
            stats.bytes += bytes;
            stats.details.baseBytes += details.baseBytes;
            stats.details.writebackBytes += details.writebackBytes;
            stats.details.restoreBytes += details.restoreBytes;
            stats.details.headerBytes += details.headerBytes;
            stats.details.cacheHitBytes += details.cacheHitBytes;
            stats.details.overwrittenBytes += details.overwrittenBytes;
            stats.details.indexMerges += details.indexMerges;
            stats.details.localBytes += details.localBytes;
            if (!armed) {
                ULARGE_INTEGER due{};
                due.QuadPart = static_cast<ULONGLONG>(-10'000'000LL); // Relative time, in 100 ns units.
                FILETIME when{due.LowPart, due.HighPart};
                windowStart = GetTickCount64();
                armed = true;
                SetThreadpoolTimer(timer, &when, 0, 0);
            }
            ReleaseSRWLockExclusive(&pendingLock);
            return;
        }
    }

    void finish() noexcept {
        if (!timer) return;
        SetThreadpoolTimer(timer, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(timer, TRUE);
        CloseThreadpoolTimer(timer);
        timer = nullptr;
        emit();
    }

private:
    struct Totals {
        uint64_t requests = 0;
        uint64_t bytes = 0;
        IoDetails details;
    };

    static void CALLBACK onTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) noexcept {
        static_cast<IoSummary*>(context)->emit();
    }

    void emit() noexcept {
        AcquireSRWLockExclusive(&pendingLock);
        const auto snapshot = pending;
        const auto elapsed = GetTickCount64() - windowStart;
        pending = {};
        armed = false;
        ReleaseSRWLockExclusive(&pendingLock);

        for (size_t i = 0; i < words.size(); ++i) {
            const auto& stats = snapshot[i];
            if (!stats.requests) continue;
            auto line = module() >> words[i];
            if (peer) line >> " ip=" >> *peer >> " peer_port=" >> port;
            line >> " export=" >> exportName >> " window_ms=" >> elapsed
                 >> " requests=" >> stats.requests >> " bytes=" >> stats.bytes;
            if (!peer) {
                line >> " local_bytes=" >> stats.details.localBytes
                     >> " remote_bytes=" >> (stats.bytes - stats.details.localBytes);
            } else if (words[i] == "READ") {
                line >> " base_bytes=" >> stats.details.baseBytes
                     >> " restore_bytes=" >> stats.details.restoreBytes
                     >> " writeback_bytes=" >> stats.details.writebackBytes >> " header_bytes=" >> stats.details.headerBytes
                     >> " cache_hit_bytes=" >> stats.details.cacheHitBytes;
            } else {
                line >> " new_bytes=" >> (stats.bytes - stats.details.overwrittenBytes)
                     >> " overwrite_bytes=" >> stats.details.overwrittenBytes >> " index_merges=" >> stats.details.indexMerges;
            }
        }
    }

    Module module() const noexcept { return {peer ? "Server.IO" : "Client.IO"}; }
    static constexpr std::array<std::string_view, 2> words{"READ", "WRITE"};
    const std::string& exportName; // 挂盘或会话持有，寿命覆盖定时器。
    const std::string* peer;       // 服务端汇总关联的客户机 IP，客户端本地汇总为空。
    unsigned port;                 // 服务端记录的对端端口。
    SRWLOCK pendingLock = SRWLOCK_INIT;
    std::array<Totals, words.size()> pending{};
    PTP_TIMER timer = nullptr;
    ULONGLONG windowStart = 0;
    bool armed = false;
};

inline bool initialize(const wchar_t* logName, bool service = false, bool summarizeIo = false) noexcept {
    console = !service;
    enabled = true;
    wchar_t trace[2]{};
    const auto traceLength = GetEnvironmentVariableW(L"SHAREDDISKTEST_LOG_IO", trace, 2);
    const bool off = traceLength == 1 && trace[0] == L'0';
    traceEnabled = !off && (!summarizeIo || (traceLength == 1 && trace[0] == L'1'));
    summaryEnabled = !off && summarizeIo && !traceEnabled;

    constexpr Module LOG{"Logger"};
    const wchar_t* variable = service ? L"ProgramData" : L"APPDATA";
    try {
        const DWORD capacity = GetEnvironmentVariableW(variable, nullptr, 0);
        std::wstring path(capacity, L'\0');
        const DWORD length = GetEnvironmentVariableW(variable, path.data(), capacity);
        if (length && length < capacity) {
            path.resize(length);
            path += L"\\SharedDiskTest";
            CreateDirectoryW(path.c_str(), nullptr);
            path += L'\\';
            path += logName;
            file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                LOG >> "file=" >> path >> " io_detail=" >> (traceEnabled ? "on" : "off")
                    >> " io_summary=" >> (summaryEnabled ? "on" : "off");
                return true;
            }
            const DWORD error = GetLastError();
            LOG.error() >> "cannot open log file path=" >> path >> " win32_error=" >> error;
            return false;
        }
    } catch (...) {}
    LOG.error() >> "cannot initialize log directory variable=" >> variable;
    return false;
}

}
