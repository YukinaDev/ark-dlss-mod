#pragma once

#include <string>

namespace ArkDLSS::Log {

void Init(const std::wstring& logFilePath);
void Shutdown();

void Info(const char* fmt, ...);
void Warn(const char* fmt, ...);
void Error(const char* fmt, ...);

std::wstring GetLogFilePath();

} // namespace ArkDLSS::Log
