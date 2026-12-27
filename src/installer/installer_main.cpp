#include "installer/payload_format.h"
#include "installer/resource.h"

#include <Windows.h>
#include <commctrl.h>
#include <compressapi.h>
#include <dxgi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <winhttp.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='amd64' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

constexpr const wchar_t* kBundledVersion = L"v1.0.1";
constexpr const wchar_t* kGithubOwner    = L"YukinaDev";
constexpr const wchar_t* kGithubRepo     = L"ark-dlss-mod";
constexpr const wchar_t* kPayloadAsset   = L"ArkDLSS_Payload.lzms";
constexpr const wchar_t* kUserAgent      = L"ArkDLSSInstaller/1.0.1";

constexpr UINT WM_APP_PROGRESS = WM_APP + 1;
constexpr UINT WM_APP_DONE     = WM_APP + 2;

enum ControlId : int {
    IDC_EDIT_PATH       = 1001,
    IDC_BTN_BROWSE      = 1002,
    IDC_LBL_ARK_STATUS  = 1003,
    IDC_LBL_GPU_STATUS  = 1004,
    IDC_LBL_HAGS_STATUS = 1005,
    IDC_LBL_PROC_STATUS = 1006,
    IDC_BTN_HAGS        = 1007,
    IDC_BTN_REFRESH     = 1008,
    IDC_CHK_AUTO_UPDATE = 1009,
    IDC_PROGRESS        = 1010,
    IDC_LBL_PROGRESS    = 1011,
    IDC_BTN_INSTALL     = 1012,
    IDC_BTN_UNINSTALL   = 1013,
    IDC_BTN_CLOSE       = 1014,
};

struct WorkerResult {
    bool isInstall = true;
    bool ok = false;
    bool accessDenied = false;
    std::wstring message;
};

struct GpuInfo {
    bool isNvidia = false;
    bool supportsFG = false;
    bool supportsMultiFG = false;
    bool hasLuid = false;
    LUID adapterLuid{};
    std::wstring summary;
};

HWND g_hwnd = nullptr;
HWND g_editPath = nullptr;
HWND g_btnBrowse = nullptr;
HWND g_lblArk = nullptr;
HWND g_lblGpu = nullptr;
HWND g_lblHags = nullptr;
HWND g_lblProc = nullptr;
HWND g_btnHags = nullptr;
HWND g_btnRefresh = nullptr;
HWND g_chkAutoUpdate = nullptr;
HWND g_progress = nullptr;
HWND g_lblProgress = nullptr;
HWND g_btnInstall = nullptr;
HWND g_btnUninstall = nullptr;
HWND g_btnClose = nullptr;

HFONT g_fontTitle = nullptr;
HFONT g_fontSub = nullptr;
HFONT g_fontUi = nullptr;
HFONT g_fontBold = nullptr;
HBRUSH g_bgBrush = nullptr;

std::atomic<bool> g_busy{ false };

bool g_statusArkOk = false;
bool g_statusGpuOk = false;
bool g_statusHagsOk = false;
bool g_statusProcOk = true;

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

void PostProgressText(int pct, const std::wstring& text) {
    if (!g_hwnd) return;
    PostMessageW(g_hwnd, WM_APP_PROGRESS, static_cast<WPARAM>(pct),
        reinterpret_cast<LPARAM>(new std::wstring(text)));
}

// ---------- SemVer & GitHub Releases Auto-Updater (WinHTTP) ----------

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;
};

SemVer ParseSemVer(const std::wstring& tag) {
    SemVer v{};
    size_t pos = 0;
    if (!tag.empty() && (tag[0] == L'v' || tag[0] == L'V')) {
        pos = 1;
    }
    const std::wstring core = tag.substr(pos);
    swscanf_s(core.c_str(), L"%d.%d.%d", &v.major, &v.minor, &v.patch);
    return v;
}

int CompareSemVer(const std::wstring& a, const std::wstring& b) {
    const SemVer va = ParseSemVer(a);
    const SemVer vb = ParseSemVer(b);
    if (va.major != vb.major) return (va.major > vb.major) ? 1 : -1;
    if (va.minor != vb.minor) return (va.minor > vb.minor) ? 1 : -1;
    if (va.patch != vb.patch) return (va.patch > vb.patch) ? 1 : -1;
    return 0;
}

std::string ExtractJsonStringValue(const std::string& json, const std::string& key, size_t startPos = 0) {
    const std::string pattern = "\"" + key + "\"";
    const size_t keyPos = json.find(pattern, startPos);
    if (keyPos == std::string::npos) return {};
    const size_t colonPos = json.find(':', keyPos + pattern.size());
    if (colonPos == std::string::npos) return {};
    const size_t q1 = json.find('"', colonPos + 1);
    if (q1 == std::string::npos) return {};
    const size_t q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos) return {};
    return json.substr(q1 + 1, q2 - q1 - 1);
}

bool ParseLatestReleaseJson(const std::string& json, std::wstring& outTag, std::wstring& outAssetUrl) {
    outTag.clear();
    outAssetUrl.clear();

    const std::string tagUtf8 = ExtractJsonStringValue(json, "tag_name");
    if (tagUtf8.empty()) return false;
    outTag = Utf8ToWide(tagUtf8);

    const std::string assetName = WideToUtf8(kPayloadAsset);
    const std::string nameNeedle = "\"name\":\"" + assetName + "\"";
    const std::string nameNeedleSp = "\"name\": \"" + assetName + "\"";
    size_t pos = json.find(nameNeedle);
    if (pos == std::string::npos) {
        pos = json.find(nameNeedleSp);
    }
    if (pos == std::string::npos) {
        pos = json.find(assetName);
    }
    if (pos != std::string::npos) {
        const std::string urlUtf8 = ExtractJsonStringValue(json, "browser_download_url", pos);
        if (!urlUtf8.empty()) {
            outAssetUrl = Utf8ToWide(urlUtf8);
        }
    }
    return true;
}

bool HttpGetString(const wchar_t* host, const wchar_t* path, std::string& outBody) {
    outBody.clear();
    HINTERNET hSession = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    WinHttpSetTimeouts(hSession, 5000, 5000, 10000, 10000);

    HINTERNET hConnect = WinHttpConnect(hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    const wchar_t* acceptTypes[] = { L"application/vnd.github+json", nullptr };
    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect, L"GET", path, nullptr, WINHTTP_NO_REFERER, acceptTypes, WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    bool ok = false;
    if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX) &&
            statusCode == 200) {
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
                const size_t prev = outBody.size();
                outBody.resize(prev + avail);
                DWORD read = 0;
                if (!WinHttpReadData(hRequest, outBody.data() + prev, avail, &read)) {
                    outBody.clear();
                    break;
                }
                outBody.resize(prev + read);
                if (outBody.size() > (2u * 1024u * 1024u)) {
                    outBody.clear();
                    break;
                }
            }
            ok = !outBody.empty();
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

bool HttpDownloadToMemory(const std::wstring& fullUrl, std::vector<uint8_t>& outBytes, bool postProgress) {
    outBytes.clear();

    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[2048]{};
    parts.lpszHostName = hostBuf;
    parts.dwHostNameLength = _countof(hostBuf);
    parts.lpszUrlPath = pathBuf;
    parts.dwUrlPathLength = _countof(pathBuf);

    if (!WinHttpCrackUrl(fullUrl.c_str(), static_cast<DWORD>(fullUrl.size()), 0, &parts)) {
        return false;
    }

    HINTERNET hSession = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    WinHttpSetTimeouts(hSession, 8000, 8000, 20000, 60000);

    HINTERNET hConnect = WinHttpConnect(hSession, hostBuf, parts.nPort, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    const DWORD flags = (parts.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect, L"GET", pathBuf, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    bool ok = false;
    if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX) &&
            statusCode == 200) {
            DWORD contentLen = 0;
            DWORD lenSize = sizeof(contentLen);
            WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &contentLen, &lenSize, WINHTTP_NO_HEADER_INDEX);

            if (contentLen > 0) {
                outBytes.reserve(contentLen);
            }

            DWORD avail = 0;
            int lastReportedPct = -1;
            while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
                const size_t prev = outBytes.size();
                outBytes.resize(prev + avail);
                DWORD read = 0;
                if (!WinHttpReadData(hRequest, outBytes.data() + prev, avail, &read)) {
                    outBytes.clear();
                    break;
                }
                outBytes.resize(prev + read);
                if (outBytes.size() > (256u * 1024u * 1024u)) {
                    outBytes.clear();
                    break;
                }
                if (postProgress && contentLen > 0) {
                    const int dlPct = static_cast<int>((static_cast<uint64_t>(outBytes.size()) * 60ull) / contentLen);
                    const int totalPct = 10 + (dlPct > 60 ? 60 : dlPct);
                    if (totalPct != lastReportedPct) {
                        lastReportedPct = totalPct;
                        const double curMB = static_cast<double>(outBytes.size()) / (1024.0 * 1024.0);
                        const double totMB = static_cast<double>(contentLen) / (1024.0 * 1024.0);
                        wchar_t msg[128]{};
                        swprintf_s(msg, L"Downloading update payload... %.1f / %.1f MB", curMB, totMB);
                        PostProgressText(totalPct, msg);
                    }
                }
            }
            ok = !outBytes.empty() && (contentLen == 0 || outBytes.size() == contentLen);
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

bool CheckGithubLatestRelease(std::wstring& outTag, std::wstring& outAssetUrl) {
    const std::wstring apiPath = std::wstring(L"/repos/") + kGithubOwner + L"/" + kGithubRepo + L"/releases/latest";
    std::string json;
    if (!HttpGetString(L"api.github.com", apiPath.c_str(), json)) {
        return false;
    }
    return ParseLatestReleaseJson(json, outTag, outAssetUrl);
}

// ---------- System Checks ----------

std::wstring ReadRegistryString(HKEY root, const wchar_t* subKey, const wchar_t* valueName) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return {};
    }
    DWORD type = 0;
    DWORD bytes = 0;
    std::wstring result;
    if (RegQueryValueExW(hKey, valueName, nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && bytes >= sizeof(wchar_t)) {
        result.resize(bytes / sizeof(wchar_t));
        if (RegQueryValueExW(hKey, valueName, nullptr, &type,
                reinterpret_cast<LPBYTE>(result.data()), &bytes) == ERROR_SUCCESS) {
            while (!result.empty() && result.back() == L'\0') {
                result.pop_back();
            }
        } else {
            result.clear();
        }
    }
    RegCloseKey(hKey);
    return result;
}

bool IsHagsEnabled(const GpuInfo& gpu) {
    // Primary check: query live kernel WDDM 2.7 caps via gdi32.dll (works on Win11 default-ON where
    // HwSchMode is absent from HKLM\...\GraphicsDrivers)
    if (gpu.hasLuid) {
        struct LocalOpenAdapterFromLuid {
            LUID AdapterLuid;
            UINT hAdapter;
        };
        struct LocalQueryAdapterInfo {
            UINT hAdapter;
            UINT Type;
            void* pPrivateDriverData;
            UINT PrivateDriverDataSize;
        };
        struct LocalCloseAdapter {
            UINT hAdapter;
        };
        using OpenAdapterFn = LONG(APIENTRY*)(LocalOpenAdapterFromLuid*);
        using QueryAdapterFn = LONG(APIENTRY*)(const LocalQueryAdapterInfo*);
        using CloseAdapterFn = LONG(APIENTRY*)(const LocalCloseAdapter*);
        constexpr UINT kKmtQaiTypeWddm27Caps = 70;

        HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
        if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
        if (gdi) {
            auto openFn = reinterpret_cast<OpenAdapterFn>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"));
            auto queryFn = reinterpret_cast<QueryAdapterFn>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo"));
            auto closeFn = reinterpret_cast<CloseAdapterFn>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
            if (openFn && queryFn && closeFn) {
                LocalOpenAdapterFromLuid openData{};
                openData.AdapterLuid = gpu.adapterLuid;
                if (openFn(&openData) == 0 && openData.hAdapter != 0) {
                    UINT capsValue = 0;
                    LocalQueryAdapterInfo qData{};
                    qData.hAdapter = openData.hAdapter;
                    qData.Type = kKmtQaiTypeWddm27Caps;
                    qData.pPrivateDriverData = &capsValue;
                    qData.PrivateDriverDataSize = sizeof(capsValue);
                    const LONG status = queryFn(&qData);

                    LocalCloseAdapter closeData{};
                    closeData.hAdapter = openData.hAdapter;
                    closeFn(&closeData);

                    if (status == 0) {
                        return (capsValue & 0x2u) != 0;
                    }
                }
            }
        }
    }

    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
            L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD value = 0;
    DWORD size = sizeof(value);
    DWORD type = 0;
    const LONG rc = RegQueryValueExW(hKey, L"HwSchMode", nullptr, &type, reinterpret_cast<LPBYTE>(&value), &size);
    RegCloseKey(hKey);
    return (rc == ERROR_SUCCESS && type == REG_DWORD && value == 2);
}

bool IsArkClientRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool running = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            // Exact client match only - NEVER touch ShooterGameServer.exe
            if (_wcsicmp(pe.szExeFile, L"ShooterGame.exe") == 0) {
                running = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return running;
}

std::wstring NormalizeArkWin64Dir(const std::wstring& input) {
    if (input.empty()) return {};
    std::error_code ec;
    std::filesystem::path p(input);
    if (std::filesystem::is_regular_file(p, ec)) {
        p = p.parent_path();
    }

    const std::filesystem::path candidates[] = {
        p,
        p / L"ShooterGame" / L"Binaries" / L"Win64",
        p / L"Binaries" / L"Win64",
        p / L"Win64",
    };
    for (const auto& c : candidates) {
        if (std::filesystem::exists(c / L"ShooterGame.exe", ec)) {
            return c.lexically_normal().wstring();
        }
    }
    return p.lexically_normal().wstring();
}

void ParseLibraryFoldersVdf(const std::filesystem::path& vdfPath, std::vector<std::wstring>& outRoots) {
    std::ifstream ifs(vdfPath, std::ios::binary);
    if (!ifs.is_open()) return;

    std::string line;
    while (std::getline(ifs, line)) {
        const size_t keyPos = line.find("\"path\"");
        if (keyPos == std::string::npos) continue;
        const size_t valStartQuote = line.find('"', keyPos + 6);
        if (valStartQuote == std::string::npos) continue;
        const size_t valEndQuote = line.find('"', valStartQuote + 1);
        if (valEndQuote == std::string::npos || valEndQuote <= valStartQuote + 1) continue;

        std::string raw = line.substr(valStartQuote + 1, valEndQuote - valStartQuote - 1);
        std::string unescaped;
        unescaped.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\\') {
                unescaped.push_back('\\');
                ++i;
            } else {
                unescaped.push_back(raw[i]);
            }
        }
        if (!unescaped.empty()) {
            outRoots.push_back(Utf8ToWide(unescaped));
        }
    }
}

std::wstring DetectArkWin64Dir() {
    std::vector<std::wstring> roots;
    auto pushUnique = [&roots](const std::wstring& r) {
        if (r.empty()) return;
        for (const auto& existing : roots) {
            if (_wcsicmp(existing.c_str(), r.c_str()) == 0) return;
        }
        roots.push_back(r);
    };

    pushUnique(ReadRegistryString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"));
    pushUnique(ReadRegistryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath"));

    const wchar_t* fallbacks[] = {
        L"C:\\Program Files (x86)\\Steam",
        L"D:\\Steam",
        L"D:\\SteamLibrary",
        L"E:\\Steam",
        L"E:\\SteamLibrary",
    };
    for (const wchar_t* fb : fallbacks) {
        pushUnique(fb);
    }

    const size_t baseCount = roots.size();
    for (size_t i = 0; i < baseCount; ++i) {
        std::vector<std::wstring> found;
        ParseLibraryFoldersVdf(std::filesystem::path(roots[i]) / L"steamapps" / L"libraryfolders.vdf", found);
        for (const auto& f : found) {
            pushUnique(f);
        }
    }

    std::error_code ec;
    for (const auto& root : roots) {
        const auto win64 = std::filesystem::path(root) / L"steamapps" / L"common" / L"ARK" / L"ShooterGame" / L"Binaries" / L"Win64";
        if (std::filesystem::exists(win64 / L"ShooterGame.exe", ec)) {
            return win64.lexically_normal().wstring();
        }
    }
    return {};
}

GpuInfo DetectGpuInfo() {
    GpuInfo info{};
    info.summary = L"Unknown GPU";

    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory) {
        return info;
    }

    IDXGIAdapter1* adapter = nullptr;
    std::wstring bestName;
    UINT bestVendor = 0;
    LUID bestLuid{};
    bool bestHasLuid = false;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            if (desc.VendorId == 0x10DE) {
                bestVendor = desc.VendorId;
                bestName = desc.Description;
                bestLuid = desc.AdapterLuid;
                bestHasLuid = true;
                adapter->Release();
                break;
            }
            if (bestName.empty()) {
                bestVendor = desc.VendorId;
                bestName = desc.Description;
                bestLuid = desc.AdapterLuid;
                bestHasLuid = true;
            }
        }
        adapter->Release();
    }
    factory->Release();

    info.hasLuid = bestHasLuid;
    info.adapterLuid = bestLuid;

    if (bestVendor == 0x10DE) {
        info.isNvidia = true;
        if (bestName.find(L"RTX 50") != std::wstring::npos || bestName.find(L"RTX PRO") != std::wstring::npos) {
            info.supportsFG = true;
            info.supportsMultiFG = true;
            info.summary = bestName + L" (DLSS + Reflex + Multi-FG)";
        } else if (bestName.find(L"RTX 40") != std::wstring::npos) {
            info.supportsFG = true;
            info.summary = bestName + L" (DLSS + Reflex + 2x FG)";
        } else if (bestName.find(L"RTX 30") != std::wstring::npos || bestName.find(L"RTX 20") != std::wstring::npos) {
            info.summary = bestName + L" (DLSS + Reflex only; no FG)";
        } else {
            info.summary = bestName + L" (NVIDIA GPU detected)";
        }
    } else if (!bestName.empty()) {
        info.summary = bestName + L" (Warning: NVIDIA RTX required)";
    }
    return info;
}

std::wstring ReadInstalledVersion(const std::filesystem::path& win64) {
    std::ifstream ifs(win64 / L"ark_dlss_sl" / L"version.txt");
    if (!ifs.is_open()) return {};
    std::string line;
    std::getline(ifs, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
        line.pop_back();
    }
    return Utf8ToWide(line);
}

// ---------- Payload Extraction ----------

bool ExtractLzmsBuffer(
    const void* rawPtr,
    size_t rawSize,
    const std::filesystem::path& targetWin64,
    const std::wstring& versionTag,
    bool postProgress,
    int basePct,
    int spanPct,
    bool& outAccessDenied,
    std::wstring& outError
) {
    outAccessDenied = false;
    if (!rawPtr || rawSize < sizeof(ArkDLSS::Payload::LzmsPayloadHeader)) {
        outError = L"Mod payload is empty or corrupted.";
        return false;
    }

    const auto* lh = static_cast<const ArkDLSS::Payload::LzmsPayloadHeader*>(rawPtr);
    if (lh->magic != ArkDLSS::Payload::kLzmsHeaderMagic || lh->uncompressedSize == 0) {
        outError = L"Invalid LZMS payload header.";
        return false;
    }

    const auto* cmpData = static_cast<const uint8_t*>(rawPtr) + sizeof(ArkDLSS::Payload::LzmsPayloadHeader);
    const SIZE_T cmpSize = static_cast<SIZE_T>(rawSize - sizeof(ArkDLSS::Payload::LzmsPayloadHeader));

    DECOMPRESSOR_HANDLE decomp = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &decomp)) {
        outError = L"Failed to initialize Windows LZMS decompressor (error " + std::to_wstring(GetLastError()) + L").";
        return false;
    }

    std::vector<uint8_t> archive(static_cast<size_t>(lh->uncompressedSize));
    SIZE_T outSize = 0;
    const BOOL okDecomp = Decompress(decomp, cmpData, cmpSize, archive.data(), archive.size(), &outSize);
    const DWORD decompErr = GetLastError();
    CloseDecompressor(decomp);
    if (!okDecomp || outSize != archive.size()) {
        outError = L"Failed to decompress mod payload (error " + std::to_wstring(decompErr) + L").";
        return false;
    }

    if (archive.size() < sizeof(ArkDLSS::Payload::ArchiveHeader)) {
        outError = L"Invalid archive header inside payload.";
        return false;
    }

    ArkDLSS::Payload::ArchiveHeader ah{};
    std::memcpy(&ah, archive.data(), sizeof(ah));
    if (ah.magic != ArkDLSS::Payload::kArchiveMagic || ah.fileCount == 0) {
        outError = L"Corrupted archive magic in payload.";
        return false;
    }

    // Back up pre-existing non-mod xinput1_3.dll once if present
    const auto existingProxy = targetWin64 / L"xinput1_3.dll";
    const auto slDir = targetWin64 / L"ark_dlss_sl";
    const auto backupProxy = targetWin64 / L"xinput1_3.dll.bak";
    std::error_code ec;
    if (std::filesystem::exists(existingProxy, ec) &&
        !std::filesystem::exists(slDir, ec) &&
        !std::filesystem::exists(backupProxy, ec)) {
        std::filesystem::copy_file(existingProxy, backupProxy, ec);
    }

    size_t offset = sizeof(ah);
    for (uint32_t i = 0; i < ah.fileCount; ++i) {
        if (offset + sizeof(uint32_t) > archive.size()) {
            outError = L"Truncated payload record header.";
            return false;
        }
        uint32_t pathLen = 0;
        std::memcpy(&pathLen, archive.data() + offset, sizeof(pathLen));
        offset += sizeof(pathLen);

        if (offset + pathLen + sizeof(uint64_t) > archive.size()) {
            outError = L"Truncated payload record path.";
            return false;
        }
        std::string relUtf8(reinterpret_cast<const char*>(archive.data() + offset), pathLen);
        offset += pathLen;

        uint64_t dataLen = 0;
        std::memcpy(&dataLen, archive.data() + offset, sizeof(dataLen));
        offset += sizeof(dataLen);

        if (offset + dataLen > archive.size()) {
            outError = L"Truncated payload file data.";
            return false;
        }

        const std::filesystem::path dstPath = targetWin64 / Utf8ToWide(relUtf8);
        std::filesystem::create_directories(dstPath.parent_path(), ec);
        if (ec) {
            outAccessDenied = (ec.value() == ERROR_ACCESS_DENIED);
            outError = L"Failed to create directory: " + dstPath.parent_path().wstring();
            return false;
        }

        HANDLE hFile = CreateFileW(
            dstPath.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        if (hFile == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            outAccessDenied = (err == ERROR_ACCESS_DENIED);
            outError = L"Failed to write file: " + dstPath.filename().wstring() +
                       L" (error " + std::to_wstring(err) + L").";
            return false;
        }

        const uint8_t* ptr = archive.data() + offset;
        uint64_t remaining = dataLen;
        while (remaining > 0) {
            const DWORD chunk = static_cast<DWORD>(remaining > (16ull * 1024ull * 1024ull)
                ? (16ull * 1024ull * 1024ull)
                : remaining);
            DWORD written = 0;
            if (!WriteFile(hFile, ptr, chunk, &written, nullptr) || written != chunk) {
                const DWORD err = GetLastError();
                CloseHandle(hFile);
                outAccessDenied = (err == ERROR_ACCESS_DENIED);
                outError = L"Write failed for file: " + dstPath.filename().wstring() +
                           L" (error " + std::to_wstring(err) + L").";
                return false;
            }
            ptr += written;
            remaining -= written;
        }
        CloseHandle(hFile);
        offset += static_cast<size_t>(dataLen);

        if (postProgress) {
            const int pct = basePct + static_cast<int>(((i + 1) * spanPct) / ah.fileCount);
            PostProgressText(pct, L"Extracting " + Utf8ToWide(relUtf8) + L"...");
        }
    }

    // Write installed version marker (never overwrites user's ark_dlss.ini)
    const auto verPath = targetWin64 / L"ark_dlss_sl" / L"version.txt";
    std::ofstream vfs(verPath, std::ios::binary | std::ios::trunc);
    if (vfs.is_open()) {
        const std::string verUtf8 = WideToUtf8(versionTag);
        vfs.write(verUtf8.data(), static_cast<std::streamsize>(verUtf8.size()));
    }
    return true;
}

bool ExtractEmbeddedPayload(
    const std::filesystem::path& targetWin64,
    bool postProgress,
    int basePct,
    int spanPct,
    bool& outAccessDenied,
    std::wstring& outError
) {
    HMODULE self = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(self, MAKEINTRESOURCEW(IDR_MOD_PAYLOAD), RT_RCDATA);
    if (!res) {
        outError = L"Embedded mod payload resource not found.";
        return false;
    }

    const DWORD resSize = SizeofResource(self, res);
    HGLOBAL loaded = LoadResource(self, res);
    const void* rawPtr = loaded ? LockResource(loaded) : nullptr;
    return ExtractLzmsBuffer(rawPtr, resSize, targetWin64, kBundledVersion,
        postProgress, basePct, spanPct, outAccessDenied, outError);
}

// ---------- UI Helpers ----------

std::wstring GetEditPathText() {
    const int len = GetWindowTextLengthW(g_editPath);
    if (len <= 0) return {};
    std::wstring text(static_cast<size_t>(len), L'\0');
    GetWindowTextW(g_editPath, text.data(), len + 1);
    return text;
}

void UpdateSystemChecks() {
    const std::wstring rawPath = GetEditPathText();
    const std::wstring win64 = NormalizeArkWin64Dir(rawPath);
    std::error_code ec;
    const bool hasExe = !win64.empty() && std::filesystem::exists(std::filesystem::path(win64) / L"ShooterGame.exe", ec);
    const bool isInstalled = hasExe &&
        std::filesystem::exists(std::filesystem::path(win64) / L"xinput1_3.dll", ec) &&
        std::filesystem::exists(std::filesystem::path(win64) / L"ark_dlss_sl" / L"sl.interposer.dll", ec);

    g_statusArkOk = hasExe;
    if (hasExe) {
        if (isInstalled) {
            const std::wstring ver = ReadInstalledVersion(win64);
            if (!ver.empty()) {
                SetWindowTextW(g_lblArk, (L"ARK Client:     Found (Installed: " + ver + L" - ready to update or uninstall)").c_str());
            } else {
                SetWindowTextW(g_lblArk, L"ARK Client:     Found (Mod already installed - ready to update or uninstall)");
            }
        } else {
            SetWindowTextW(g_lblArk, L"ARK Client:     Found (Ready to install)");
        }
    } else {
        SetWindowTextW(g_lblArk, L"ARK Client:     ShooterGame.exe not found - click Browse...");
    }

    const GpuInfo gpu = DetectGpuInfo();
    g_statusGpuOk = gpu.isNvidia;
    SetWindowTextW(g_lblGpu, (L"GPU:            " + gpu.summary).c_str());

    const bool hags = IsHagsEnabled(gpu);
    g_statusHagsOk = hags;
    if (hags) {
        SetWindowTextW(g_lblHags, L"Windows HAGS:   Enabled (Required for Frame Generation)");
    } else {
        SetWindowTextW(g_lblHags, L"Windows HAGS:   Disabled (Enable in Graphics Settings for Frame Gen)");
    }
    EnableWindow(g_btnHags, !hags);

    const bool running = IsArkClientRunning();
    g_statusProcOk = !running;
    if (running) {
        SetWindowTextW(g_lblProc, L"Game Process:   ShooterGame.exe is running - close game before installing!");
    } else {
        SetWindowTextW(g_lblProc, L"Game Process:   Ready (ShooterGame.exe is not running)");
    }

    const bool busy = g_busy.load(std::memory_order_acquire);
    EnableWindow(g_btnInstall, !busy && hasExe && !running);
    EnableWindow(g_btnUninstall, !busy && hasExe && isInstalled && !running);
    EnableWindow(g_btnBrowse, !busy);
    EnableWindow(g_btnRefresh, !busy);
    EnableWindow(g_btnClose, !busy);
    EnableWindow(g_chkAutoUpdate, !busy);
}

void BrowseForArkFolder() {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))) || !dialog) {
        return;
    }

    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    }
    dialog->SetTitle(L"Select ARK Installation Folder (or Win64 folder)");

    if (SUCCEEDED(dialog->Show(g_hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item)) && item) {
            PWSTR pszPath = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                const std::wstring normalized = NormalizeArkWin64Dir(pszPath);
                SetWindowTextW(g_editPath, normalized.c_str());
                CoTaskMemFree(pszPath);
            }
            item->Release();
        }
    }
    dialog->Release();
    UpdateSystemChecks();
}

void SetControlsBusy(bool busy) {
    g_busy.store(busy, std::memory_order_release);
    EnableWindow(g_btnInstall, !busy);
    EnableWindow(g_btnUninstall, !busy);
    EnableWindow(g_btnBrowse, !busy);
    EnableWindow(g_btnRefresh, !busy);
    EnableWindow(g_btnClose, !busy);
    EnableWindow(g_chkAutoUpdate, !busy);
}

void StartInstall() {
    const std::wstring win64 = NormalizeArkWin64Dir(GetEditPathText());
    SetWindowTextW(g_editPath, win64.c_str());

    std::error_code ec;
    if (win64.empty() || !std::filesystem::exists(std::filesystem::path(win64) / L"ShooterGame.exe", ec)) {
        MessageBoxW(g_hwnd, L"ShooterGame.exe was not found in the selected folder.", L"Invalid Directory", MB_ICONWARNING | MB_OK);
        UpdateSystemChecks();
        return;
    }
    if (IsArkClientRunning()) {
        MessageBoxW(g_hwnd, L"Please close ARK (ShooterGame.exe) before installing or updating the mod.", L"Game Is Running", MB_ICONWARNING | MB_OK);
        UpdateSystemChecks();
        return;
    }

    const bool checkOnline = (SendMessageW(g_chkAutoUpdate, BM_GETCHECK, 0, 0) == BST_CHECKED);
    SetControlsBusy(true);
    SendMessageW(g_progress, PBM_SETPOS, 2, 0);
    SetWindowTextW(g_lblProgress, checkOnline
        ? L"Checking GitHub for the latest release..."
        : L"Preparing bundled offline installation...");

    std::thread([win64, checkOnline]() {
        auto* res = new WorkerResult();
        res->isInstall = true;
        std::wstring err;

        bool usedOnlineUpdate = false;
        bool onlineCheckedOk = false;
        std::wstring installedVer = kBundledVersion;

        if (checkOnline) {
            std::wstring remoteTag;
            std::wstring assetUrl;
            PostProgressText(5, L"Checking GitHub for the latest release...");
            if (CheckGithubLatestRelease(remoteTag, assetUrl)) {
                onlineCheckedOk = true;
                if (CompareSemVer(remoteTag, kBundledVersion) > 0 && !assetUrl.empty()) {
                    PostProgressText(10, L"New version found (" + remoteTag + L"). Downloading...");
                    std::vector<uint8_t> downloaded;
                    if (HttpDownloadToMemory(assetUrl, downloaded, true)) {
                        PostProgressText(70, L"Installing " + remoteTag + L"...");
                        if (ExtractLzmsBuffer(downloaded.data(), downloaded.size(), win64, remoteTag,
                                true, 70, 30, res->accessDenied, err)) {
                            usedOnlineUpdate = true;
                            installedVer = remoteTag;
                            res->ok = true;
                            res->message = L"Updated to " + remoteTag + L" from GitHub successfully!";
                        } else {
                            res->ok = false;
                            res->message = err;
                            PostMessageW(g_hwnd, WM_APP_DONE, 0, reinterpret_cast<LPARAM>(res));
                            return;
                        }
                    } else {
                        PostProgressText(12, L"Download failed; falling back to bundled " + std::wstring(kBundledVersion) + L"...");
                    }
                }
            }
        }

        if (!usedOnlineUpdate) {
            PostProgressText(12, L"Extracting bundled " + std::wstring(kBundledVersion) + L"...");
            if (ExtractEmbeddedPayload(win64, true, 12, 88, res->accessDenied, err)) {
                res->ok = true;
                if (checkOnline && onlineCheckedOk) {
                    res->message = L"Installed " + installedVer + L" (already the latest release on GitHub).";
                } else if (checkOnline) {
                    res->message = L"Installed bundled " + installedVer + L" (offline or GitHub unreachable).";
                } else {
                    res->message = L"Installed bundled " + installedVer + L" successfully!";
                }
            } else {
                res->ok = false;
                res->message = err;
            }
        }

        PostMessageW(g_hwnd, WM_APP_DONE, 0, reinterpret_cast<LPARAM>(res));
    }).detach();
}

void StartUninstall() {
    const std::wstring win64 = NormalizeArkWin64Dir(GetEditPathText());
    if (win64.empty()) return;

    if (IsArkClientRunning()) {
        MessageBoxW(g_hwnd, L"Please close ARK (ShooterGame.exe) before uninstalling the mod.", L"Game Is Running", MB_ICONWARNING | MB_OK);
        UpdateSystemChecks();
        return;
    }

    const int confirm = MessageBoxW(
        g_hwnd,
        L"Remove the ARK Upscaler & Frame Generation mod files from this installation?\n\n"
        L"This removes xinput1_3.dll, ark_dlss_sl\\, ark_dlss.ini, and ark_dlss.log.",
        L"Confirm Uninstall",
        MB_ICONQUESTION | MB_YESNO
    );
    if (confirm != IDYES) return;

    SetControlsBusy(true);
    SendMessageW(g_progress, PBM_SETPOS, 20, 0);
    SetWindowTextW(g_lblProgress, L"Removing mod files...");

    std::thread([win64]() {
        auto* res = new WorkerResult();
        res->isInstall = false;
        std::error_code ec;
        const std::filesystem::path dir(win64);

        auto tryRemove = [&](const std::filesystem::path& p, bool isDir) {
            ec.clear();
            if (!std::filesystem::exists(p, ec)) return true;
            if (isDir) {
                std::filesystem::remove_all(p, ec);
            } else {
                std::filesystem::remove(p, ec);
            }
            if (ec) {
                res->accessDenied = (ec.value() == ERROR_ACCESS_DENIED);
                res->message = L"Failed to remove: " + p.filename().wstring();
                return false;
            }
            return true;
        };

        bool ok = true;
        ok &= tryRemove(dir / L"xinput1_3.dll", false);
        ok &= tryRemove(dir / L"ark_dlss_sl", true);
        ok &= tryRemove(dir / L"ark_dlss.ini", false);
        ok &= tryRemove(dir / L"ark_dlss.log", false);

        const auto backup = dir / L"xinput1_3.dll.bak";
        if (ok && std::filesystem::exists(backup, ec)) {
            std::filesystem::rename(backup, dir / L"xinput1_3.dll", ec);
        }

        res->ok = ok;
        if (ok) {
            res->message = L"Mod uninstalled cleanly. Your game is back to original.";
        }
        PostMessageW(g_hwnd, WM_APP_DONE, 0, reinterpret_cast<LPARAM>(res));
    }).detach();
}

void ApplyFont(HWND ctrl, HFONT font) {
    SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        g_bgBrush = CreateSolidBrush(GetSysColor(COLOR_WINDOW));
        g_fontTitle = CreateFontW(-20, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        g_fontSub = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        g_fontUi = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        g_fontBold = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

        HWND title = CreateWindowW(L"STATIC", L"ARK Upscaler & Frame Generation Installer",
            WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 20, 14, 525, 26, hWnd, nullptr, nullptr, nullptr);
        ApplyFont(title, g_fontTitle);

        const std::wstring subText = std::wstring(L"DLSS Super Resolution, NVIDIA Reflex & Frame Generation  |  Bundled ") + kBundledVersion;
        HWND sub = CreateWindowW(L"STATIC", subText.c_str(),
            WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 20, 42, 525, 18, hWnd, nullptr, nullptr, nullptr);
        ApplyFont(sub, g_fontSub);

        HWND grpPath = CreateWindowW(L"BUTTON", L"ARK Installation Directory",
            WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 18, 68, 528, 66, hWnd, nullptr, nullptr, nullptr);
        ApplyFont(grpPath, g_fontBold);

        g_editPath = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 30, 94, 412, 24, hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_EDIT_PATH)), nullptr, nullptr);
        ApplyFont(g_editPath, g_fontUi);

        g_btnBrowse = CreateWindowW(L"BUTTON", L"Browse...",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 448, 93, 86, 26, hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_BTN_BROWSE)), nullptr, nullptr);
        ApplyFont(g_btnBrowse, g_fontUi);

        HWND grpCheck = CreateWindowW(L"BUTTON", L"System Check",
            WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 18, 144, 528, 134, hWnd, nullptr, nullptr, nullptr);
        ApplyFont(grpCheck, g_fontBold);

        g_lblArk = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
            30, 168, 504, 18, hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LBL_ARK_STATUS)), nullptr, nullptr);
        g_lblGpu = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
            30, 190, 504, 18, hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LBL_GPU_STATUS)), nullptr, nullptr);
        g_lblHags = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
            30, 212, 504, 18, hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LBL_HAGS_STATUS)), nullptr, nullptr);
        g_lblProc = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
            30, 234, 504, 18, hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LBL_PROC_STATUS)), nullptr, nullptr);
        ApplyFont(g_lblArk, g_fontUi);
        ApplyFont(g_lblGpu, g_fontUi);
        ApplyFont(g_lblHags, g_fontUi);
        ApplyFont(g_lblProc, g_fontUi);

        g_btnHags = CreateWindowW(L"BUTTON", L"Open Graphics Settings",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 30, 250, 162, 22, hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_BTN_HAGS)), nullptr, nullptr);
        ApplyFont(g_btnHags, g_fontUi);

        g_btnRefresh = CreateWindowW(L"BUTTON", L"Refresh",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 454, 250, 80, 22, hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_BTN_REFRESH)), nullptr, nullptr);
        ApplyFont(g_btnRefresh, g_fontUi);

        g_chkAutoUpdate = CreateWindowW(L"BUTTON",
            L"Check GitHub for newer release before installing",
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 18, 286, 420, 20, hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CHK_AUTO_UPDATE)), nullptr, nullptr);
        ApplyFont(g_chkAutoUpdate, g_fontUi);
        SendMessageW(g_chkAutoUpdate, BM_SETCHECK, BST_CHECKED, 0);

        g_progress = CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
            WS_CHILD | WS_VISIBLE | PBS_SMOOTH, 18, 312, 528, 20, hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PROGRESS)), nullptr, nullptr);
        SendMessageW(g_progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));

        g_lblProgress = CreateWindowW(L"STATIC", L"Ready.",
            WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX, 18, 336, 528, 18, hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LBL_PROGRESS)), nullptr, nullptr);
        ApplyFont(g_lblProgress, g_fontUi);

        HWND note = CreateWindowW(L"STATIC",
            L"Note: Launch ARK with -NoBattlEye (Unofficial / Singleplayer only).\n"
            L"Press F9 in-game to toggle the overlay menu.",
            WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX, 18, 358, 528, 32, hWnd, nullptr, nullptr, nullptr);
        ApplyFont(note, g_fontSub);

        g_btnInstall = CreateWindowW(L"BUTTON", L"Install / Update",
            WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 18, 398, 150, 32, hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_BTN_INSTALL)), nullptr, nullptr);
        g_btnUninstall = CreateWindowW(L"BUTTON", L"Uninstall",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 178, 398, 110, 32, hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_BTN_UNINSTALL)), nullptr, nullptr);
        g_btnClose = CreateWindowW(L"BUTTON", L"Close",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 446, 398, 100, 32, hWnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_BTN_CLOSE)), nullptr, nullptr);
        ApplyFont(g_btnInstall, g_fontBold);
        ApplyFont(g_btnUninstall, g_fontUi);
        ApplyFont(g_btnClose, g_fontUi);

        const std::wstring detected = DetectArkWin64Dir();
        if (!detected.empty()) {
            SetWindowTextW(g_editPath, detected.c_str());
        }
        UpdateSystemChecks();
        return 0;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        HWND ctrl = reinterpret_cast<HWND>(lParam);
        SetBkMode(hdc, TRANSPARENT);
        if (ctrl == g_lblArk) {
            SetTextColor(hdc, g_statusArkOk ? RGB(20, 125, 60) : RGB(180, 40, 40));
        } else if (ctrl == g_lblGpu) {
            SetTextColor(hdc, g_statusGpuOk ? RGB(20, 125, 60) : RGB(180, 95, 20));
        } else if (ctrl == g_lblHags) {
            SetTextColor(hdc, g_statusHagsOk ? RGB(20, 125, 60) : RGB(180, 95, 20));
        } else if (ctrl == g_lblProc) {
            SetTextColor(hdc, g_statusProcOk ? RGB(20, 125, 60) : RGB(180, 40, 40));
        } else {
            SetTextColor(hdc, GetSysColor(COLOR_WINDOWTEXT));
        }
        return reinterpret_cast<LRESULT>(g_bgBrush);
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_BTN_BROWSE:    BrowseForArkFolder(); break;
        case IDC_BTN_REFRESH:   UpdateSystemChecks(); break;
        case IDC_BTN_HAGS:
            ShellExecuteW(hWnd, L"open", L"ms-settings:display-advancedgraphics", nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case IDC_BTN_INSTALL:   StartInstall(); break;
        case IDC_BTN_UNINSTALL: StartUninstall(); break;
        case IDC_BTN_CLOSE:     PostMessageW(hWnd, WM_CLOSE, 0, 0); break;
        default: break;
        }
        return 0;

    case WM_APP_PROGRESS: {
        SendMessageW(g_progress, PBM_SETPOS, wParam, 0);
        auto* txt = reinterpret_cast<std::wstring*>(lParam);
        if (txt) {
            SetWindowTextW(g_lblProgress, txt->c_str());
            delete txt;
        }
        return 0;
    }

    case WM_APP_DONE: {
        auto* res = reinterpret_cast<WorkerResult*>(lParam);
        g_busy.store(false, std::memory_order_release);
        if (res) {
            SendMessageW(g_progress, PBM_SETPOS, res->ok ? 100 : 0, 0);
            SetWindowTextW(g_lblProgress, res->message.c_str());
            if (res->ok) {
                MessageBoxW(hWnd, res->message.c_str(),
                    res->isInstall ? L"Install Complete" : L"Uninstall Complete",
                    MB_ICONINFORMATION | MB_OK);
            } else {
                std::wstring errMsg = res->message;
                if (res->accessDenied) {
                    errMsg += L"\n\nAccess was denied. Try right-clicking the installer and selecting 'Run as administrator'.";
                }
                MessageBoxW(hWnd, errMsg.c_str(), L"Error", MB_ICONERROR | MB_OK);
            }
            delete res;
        }
        UpdateSystemChecks();
        return 0;
    }

    case WM_CLOSE:
        if (g_busy.load(std::memory_order_acquire)) {
            return 0;
        }
        DestroyWindow(hWnd);
        return 0;

    case WM_DESTROY:
        if (g_fontTitle) DeleteObject(g_fontTitle);
        if (g_fontSub) DeleteObject(g_fontSub);
        if (g_fontUi) DeleteObject(g_fontUi);
        if (g_fontBold) DeleteObject(g_fontBold);
        if (g_bgBrush) DeleteObject(g_bgBrush);
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    // Hidden headless self-test switches for automated verification
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        if (argc == 3 && wcscmp(argv[1], L"--verify-extract") == 0) {
            bool denied = false;
            std::wstring err;
            const bool ok = ExtractEmbeddedPayload(argv[2], false, 0, 100, denied, err);
            LocalFree(argv);
            return ok ? 0 : 1;
        }
        if (argc == 2 && wcscmp(argv[1], L"--verify-hags") == 0) {
            const GpuInfo gpu = DetectGpuInfo();
            const bool hags = IsHagsEnabled(gpu);
            LocalFree(argv);
            return hags ? 0 : 2;
        }
        if (argc == 2 && wcscmp(argv[1], L"--verify-online-check") == 0) {
            std::wstring tag;
            std::wstring url;
            const bool ok = CheckGithubLatestRelease(tag, url) && !tag.empty() && !url.empty();
            LocalFree(argv);
            return ok ? 0 : 3;
        }
        LocalFree(argv);
    }

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"ArkDLSSInstallerWindow";
    RegisterClassExW(&wc);

    const int winW = 580;
    const int winH = 486;
    const int posX = (GetSystemMetrics(SM_CXSCREEN) - winW) / 2;
    const int posY = (GetSystemMetrics(SM_CYSCREEN) - winH) / 2;

    g_hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"ARK Upscaler & Frame Generation Installer",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        posX, posY, winW, winH,
        nullptr, nullptr, hInstance, nullptr
    );
    if (!g_hwnd) {
        CoUninitialize();
        return 1;
    }

    ShowWindow(g_hwnd, nCmdShow);
    UpdateWindow(g_hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    return 0;
}
