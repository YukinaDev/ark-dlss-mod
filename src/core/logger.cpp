#include "core/logger.h"

#include <Windows.h>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <vector>

namespace ArkDLSS::Log {

namespace {
std::mutex g_logMutex;
std::ofstream g_logFile;
std::wstring g_logPath;

void WriteMessage(const char* level, const char* fmt, va_list args) {
    va_list argsCopy;
    va_copy(argsCopy, args);
    const int needed = std::vsnprintf(nullptr, 0, fmt, argsCopy);
    va_end(argsCopy);

    if (needed < 0) {
        return;
    }

    std::vector<char> body(static_cast<size_t>(needed) + 1);
    std::vsnprintf(body.data(), body.size(), fmt, args);

    SYSTEMTIME st{};
    GetLocalTime(&st);

    char header[64]{};
    std::snprintf(
        header,
        sizeof(header),
        "[%02u:%02u:%02u.%03u] [%s] ",
        st.wHour,
        st.wMinute,
        st.wSecond,
        st.wMilliseconds,
        level
    );

    std::string line;
    line.reserve(sizeof(header) + body.size() + 2);
    line.append(header);
    line.append(body.data(), static_cast<size_t>(needed));
    line.push_back('\n');

    const bool isImportant = (level[0] == 'W' || level[0] == 'E');

    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile.is_open()) {
        g_logFile.write(line.data(), static_cast<std::streamsize>(line.size()));
        if (isImportant) {
            g_logFile.flush();
        }
    }
    if (isImportant && IsDebuggerPresent()) {
        OutputDebugStringA(line.c_str());
    }
}
} // namespace

void Init(const std::wstring& logFilePath) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile.is_open()) {
        g_logFile.close();
    }
    g_logPath = logFilePath;
    g_logFile.open(g_logPath, std::ios::out | std::ios::trunc | std::ios::binary);
}

void Shutdown() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile.is_open()) {
        g_logFile.flush();
        g_logFile.close();
    }
}

void Info(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteMessage("INFO", fmt, args);
    va_end(args);
}

void Warn(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteMessage("WARN", fmt, args);
    va_end(args);
}

void Error(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteMessage("ERROR", fmt, args);
    va_end(args);
}

std::wstring GetLogFilePath() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    return g_logPath;
}

} // namespace ArkDLSS::Log
