#include "core/log.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace logx {

static std::mutex g_mutex;
static FILE* g_file = nullptr;
static std::string g_path;
static auto g_start = std::chrono::steady_clock::now();

constexpr int kKeep = 30;

// the run number of prefix_NNN.log, 0 for another name
static int RunNumber(const fs::path& file, const std::string& prefix) {
    std::string name = file.filename().string();
    if (file.extension() != ".log" || name.size() <= prefix.size() + 1 || name.compare(0, prefix.size() + 1, prefix + "_"))
        return 0;
    return std::atoi(name.c_str() + prefix.size() + 1);
}

void Init(const std::string& dir, const std::string& prefix, bool append) {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (!kVerbose) {
        g_path = (fs::path(dir) / (prefix + ".log")).string();
        // the last runs' logs are kept: prefix.log moves to prefix.1.log, that to prefix.2.log, and so on (a run
        // started straight after another no longer loses the one before)
        if (!append && fs::exists(g_path, ec)) {
            constexpr int kKeepRelease = 5;
            auto old = [&](int i) { return (fs::path(dir) / (prefix + "." + std::to_string(i) + ".log")); };
            fs::remove(old(kKeepRelease), ec);
            for (int i = kKeepRelease - 1; i >= 1; i--) fs::rename(old(i), old(i + 1), ec);
            fs::rename(g_path, old(1), ec);
        }
        g_file = std::fopen(g_path.c_str(), append ? "a" : "w");
        return;
    }
    std::vector<std::pair<int, fs::path>> runs;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (int n = RunNumber(e.path(), prefix)) runs.emplace_back(n, e.path());
    std::sort(runs.begin(), runs.end());
    for (size_t i = 0; i + kKeep <= runs.size(); i++) fs::remove(runs[i].second, ec);
    char name[256];
    std::snprintf(name, sizeof(name), "%s_%03d.log", prefix.c_str(), runs.empty() ? 1 : runs.back().first + 1);
    g_path = (fs::path(dir) / name).string();
    g_file = std::fopen(g_path.c_str(), "w");
}

const std::string& Path() { return g_path; }

static std::string g_pending;          // lines queued for the writer (under g_mutex)
static bool g_urgent = false;          // a warning or error queued: write at once
static std::condition_variable g_cv;
static std::mutex g_io;                // the file and stderr: the writer's, and Flush's

// what is queued, taken and written in one go under g_io (the lines reach the file in order)
static void WriteOut() {
    std::lock_guard<std::mutex> lock(g_io);
    std::string out;
    {
        std::lock_guard<std::mutex> queue(g_mutex);
        out.swap(g_pending);
    }
    if (out.empty()) return;
    if (g_file) {
        std::fwrite(out.data(), 1, out.size(), g_file);
        std::fflush(g_file);
    }
    std::fwrite(out.data(), 1, out.size(), stderr);
}

// under g_mutex: the writer thread, started with the first line
static void StartWriter() {
    static bool started = false;
    if (started) return;
    started = true;
    std::thread([] {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(g_mutex);
                g_cv.wait_for(lock, std::chrono::milliseconds(25), [] { return g_urgent; });
                g_urgent = false;
            }
            WriteOut();
        }
    }).detach();
}

void Write(Level lv, const char* fmt, ...) {
    if (!kVerbose && lv < Level::Warn) return;
    char msg[4096];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    auto now_steady = std::chrono::steady_clock::now();
    double elapsed_ms = std::chrono::duration<double, std::milli>(now_steady - g_start).count();
    static const char* tags[] = {"DBG", "INF", "WRN", "ERR", "EVT"};
#ifdef _WIN32
    SYSTEMTIME st{};
    GetLocalTime(&st);
    unsigned long tid = GetCurrentThreadId();
    char ts[48];
    std::snprintf(ts, sizeof(ts), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
#else
    auto now_sys = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_sys.time_since_epoch()) % 1000;
    std::time_t tt = std::chrono::system_clock::to_time_t(now_sys);
    std::tm tm_val{};
    localtime_r(&tt, &tm_val);
    unsigned long tid = static_cast<unsigned long>(std::hash<std::thread::id>()(std::this_thread::get_id()) & 0xFFFF);
    char ts[48];
    std::snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d.%03lld",
                  tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                  tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec, static_cast<long long>(ms.count()));
#endif
    char line[4352];
    int n = std::snprintf(line, sizeof(line), "[%s] [+%010.3fms] [T:%05lu] [%s] %s\n",
                          ts, elapsed_ms, tid, tags[int(lv)], msg);
    n = (std::min)(n, int(sizeof(line)) - 1);
    static const bool sync = [] {
        const char* e = std::getenv("XBE_LOG_SYNC");
        return e && *e == '1';
    }();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!sync) StartWriter();
        g_pending.append(line, size_t(n));
        if (lv >= Level::Warn) g_urgent = true;
    }
    if (sync) return WriteOut();
    if (lv >= Level::Warn) g_cv.notify_one();
}

// what is queued, into the file and stderr now (exit, crash, relaunch)
void Flush() { WriteOut(); }

}  // namespace logx
