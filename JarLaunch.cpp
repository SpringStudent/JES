// LauncherRunAs_fixed.cpp
#include <windows.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <iostream>
#include <thread>
#include <string>
#include <vector>
#include <sstream>
#include <fstream>

#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "userenv.lib")

std::wstring g_javaPath;
std::wstring g_jarPath;
std::wstring g_robotPort;
std::wstring g_configFile;

void Log(const std::wstring& s) {
    std::wofstream f(L"C:\\Users\\Public\\LauncherRunAs.log", std::ios::app);
    if (f.is_open()) {
        SYSTEMTIME st; GetLocalTime(&st);
        f << st.wYear << L"-" << st.wMonth << L"-" << st.wDay << L" "
            << st.wHour << L":" << st.wMinute << L":" << st.wSecond << L" - "
            << s << std::endl;
    }
}

BOOL EnablePrivilege(HANDLE hToken, LPCTSTR lpszPrivilege)
{
    TOKEN_PRIVILEGES tp;
    LUID luid;
    if (!LookupPrivilegeValue(NULL, lpszPrivilege, &luid)) return FALSE;
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    return AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), NULL, NULL);
}

static bool FileExistsW(const std::wstring& p) {
    DWORD attr = GetFileAttributesW(p.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

// 从环境变量 JAVA_HOME 获取
static std::wstring GetFromJavaHomeEnv() {
    wchar_t buf[MAX_PATH] = { 0 };
    DWORD n = GetEnvironmentVariableW(L"JAVA_HOME", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring base = buf;
        if (base.back() != L'\\') base.push_back(L'\\');
        std::wstring cand = base + L"bin\\javaw.exe";
        if (FileExistsW(cand)) return cand;
    }
    return L"";
}

// 从注册表 JavaSoft 查找（尝试 64-bit registry，再 32-bit）
static std::wstring GetFromRegistryJavaSoft() {
    const std::wstring keyJRE = L"SOFTWARE\\JavaSoft\\Java Runtime Environment";
    const std::wstring keyJDK = L"SOFTWARE\\JavaSoft\\Java Development Kit";

    auto tryReadJavaHome = [&](const std::wstring& baseKey, REGSAM wowFlag) -> std::wstring {
        HKEY hKey = NULL;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, baseKey.c_str(), 0, KEY_READ | wowFlag, &hKey) != ERROR_SUCCESS) return L"";
        wchar_t curVer[256] = { 0 };
        DWORD cb = sizeof(curVer);
        if (RegQueryValueExW(hKey, L"CurrentVersion", NULL, NULL, (LPBYTE)curVer, &cb) == ERROR_SUCCESS) {
            RegCloseKey(hKey);
            std::wstring ver = curVer;
            std::wstring subKey = baseKey + L"\\" + ver;
            HKEY hk2 = NULL;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subKey.c_str(), 0, KEY_READ | wowFlag, &hk2) == ERROR_SUCCESS) {
                wchar_t javaHome[MAX_PATH] = { 0 }; DWORD cb2 = sizeof(javaHome);
                if (RegQueryValueExW(hk2, L"JavaHome", NULL, NULL, (LPBYTE)javaHome, &cb2) == ERROR_SUCCESS) {
                    RegCloseKey(hk2);
                    std::wstring cand = std::wstring(javaHome);
                    if (!cand.empty() && cand.back() != L'\\') cand.push_back(L'\\');
                    cand += L"bin\\javaw.exe";
                    if (FileExistsW(cand)) return cand;
                }
                else {
                    RegCloseKey(hk2);
                }
            }
        }
        else {
            RegCloseKey(hKey);
        }
        return L"";
    };

    // 先尝试 64-bit view
    std::wstring r = tryReadJavaHome(keyJRE, KEY_WOW64_64KEY);
    if (!r.empty()) return r;
    r = tryReadJavaHome(keyJDK, KEY_WOW64_64KEY);
    if (!r.empty()) return r;

    // 再尝试 32-bit view (如果 64-bit 失败)
    r = tryReadJavaHome(keyJRE, KEY_WOW64_32KEY);
    if (!r.empty()) return r;
    r = tryReadJavaHome(keyJDK, KEY_WOW64_32KEY);
    if (!r.empty()) return r;

    return L"";
}

// 从 PATH 中搜索 javaw.exe
static std::wstring GetFromPathSearch() {
    wchar_t buf[MAX_PATH] = { 0 };
    DWORD r = SearchPathW(NULL, L"javaw.exe", NULL, MAX_PATH, buf, NULL);
    if (r > 0 && r < MAX_PATH) {
        if (FileExistsW(buf)) return std::wstring(buf);
    }
    return L"";
}

// 在 Program Files 下枚举常见 Java 安装目录
static std::wstring SearchProgramFilesForJavaw() {
    wchar_t pf[MAX_PATH] = { 0 }, pf86[MAX_PATH] = { 0 };
    GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
    GetEnvironmentVariableW(L"ProgramFiles(x86)", pf86, MAX_PATH);

    std::vector<std::wstring> roots;
    if (pf[0]) roots.push_back(pf);
    if (pf86[0]) roots.push_back(pf86);

    for (auto& root : roots) {
        std::wstring javaRoot = root + L"\\Java";
        // Try pattern Java\*\bin\javaw.exe
        WIN32_FIND_DATAW fd;
        std::wstring pattern = javaRoot + L"\\*";
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                    wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
                    std::wstring cand = javaRoot + L"\\" + fd.cFileName + L"\\bin\\javaw.exe";
                    if (FileExistsW(cand)) {
                        FindClose(h);
                        return cand;
                    }
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    return L"";
}


// 主入口：按优先级尝试
std::wstring FindJavaw() {
    // 1. JAVA_HOME env
    std::wstring p = GetFromJavaHomeEnv();
    if (!p.empty()) return p;

    // 2. registry JavaSoft
    p = GetFromRegistryJavaSoft();
    if (!p.empty()) return p;

    // 3. PATH search
    p = GetFromPathSearch();
    if (!p.empty()) return p;

    // 4. Program Files\Java\* search
    p = SearchProgramFilesForJavaw();
    if (!p.empty()) return p;

    // not found
    return L"";
}

// Helper: quote for cmdline building
static std::wstring Quote(const std::wstring& s) {
    if (s.find(L' ') == std::wstring::npos) return s;
    return L"\"" + s + L"\"";
}

bool LaunchJavaElevatedViaRunAs(const std::wstring& javaExeFull, const std::wstring& jarFull, const std::wstring& extraArgs)
{
    // 1) check session
    DWORD dwSessionId = WTSGetActiveConsoleSessionId();
    std::wcout << L"Active session: " << dwSessionId << std::endl;
    Log(L"Active session: " + std::to_wstring(dwSessionId));
    if (dwSessionId == 0xFFFFFFFF) {
        Log(L"No active console session");
        return false;
    }

    // 2) get user token
    HANDLE hUserToken = NULL;
    if (!WTSQueryUserToken(dwSessionId, &hUserToken)) {
        DWORD e = GetLastError();
        Log(L"WTSQueryUserToken failed: " + std::to_wstring(e));
        std::wcerr << L"WTSQueryUserToken failed: " << e << std::endl;
        return false;
    }

    // 3) duplicate to primary token
    HANDLE hPrimaryToken = NULL;
    if (!DuplicateTokenEx(hUserToken, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenPrimary, &hPrimaryToken)) {
        DWORD e = GetLastError();
        Log(L"DuplicateTokenEx failed: " + std::to_wstring(e));
        std::wcerr << L"DuplicateTokenEx failed: " << e << std::endl;
        CloseHandle(hUserToken);
        return false;
    }

    EnablePrivilege(hPrimaryToken, SE_ASSIGNPRIMARYTOKEN_NAME);
    EnablePrivilege(hPrimaryToken, SE_INCREASE_QUOTA_NAME);

    // 4) build PowerShell Start-Process command carefully to avoid quoting issues.
    // We will use: Start-Process -FilePath 'C:\path\javaw.exe' -ArgumentList '-jar','"C:\path\RemoteClient.jar"','<extra>' -Verb RunAs
    // This avoids nested quoting problems.
    std::wostringstream argListStream;
    argListStream << L"-jar " << extraArgs << L" \"" << jarFull << L"\"";

    std::wstring psCommand = L"Start-Process -FilePath '" + javaExeFull + L"' " + L"'" + argListStream.str() + L"' -Verb RunAs";
    // 5) full powershell.exe command line
    std::wstring powershellPath = L"C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
    std::wstring fullCmd = Quote(powershellPath) + L" -NoProfile -WindowStyle Hidden -Command \"" + psCommand + L"\"";

    Log(L"PS command: " + psCommand);
    Log(L"Full cmd: " + fullCmd);

    // 6) create environment block for the user (recommended)
    LPVOID envBlock = NULL;
    if (!CreateEnvironmentBlock(&envBlock, hPrimaryToken, FALSE)) {
        Log(L"CreateEnvironmentBlock failed: " + std::to_wstring(GetLastError()));
        // not fatal, continue without env
        envBlock = NULL;
    }

    // 7) setup STARTUPINFO with desktop
    STARTUPINFO si = { 0 };
    si.cb = sizeof(si);
    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");

    PROCESS_INFORMATION pi = { 0 };

    // CreateProcessAsUser needs writable buffer
    std::vector<wchar_t> cmdBuf(fullCmd.begin(), fullCmd.end());
    cmdBuf.push_back(0);

    BOOL ok = CreateProcessAsUserW(
        hPrimaryToken,
        NULL,
        cmdBuf.data(),
        NULL,
        NULL,
        FALSE,
        CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_CONSOLE,
        envBlock,
        NULL,
        &si,
        &pi
    );

    if (!ok) {
        DWORD e = GetLastError();
        Log(L"CreateProcessAsUserW failed: " + std::to_wstring(e));
        std::wcerr << L"CreateProcessAsUserW failed: " << e << std::endl;
        if (envBlock) DestroyEnvironmentBlock(envBlock);
        CloseHandle(hUserToken);
        CloseHandle(hPrimaryToken);
        return false;
    }

    Log(L"Started powershell (for elevation) PID=" + std::to_wstring(pi.dwProcessId));
    // optional: don't wait for it - it will spawn the elevated java and exit
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (envBlock) DestroyEnvironmentBlock(envBlock);
    CloseHandle(hUserToken);
    CloseHandle(hPrimaryToken);
    return true;
}

// =========== service skeleton (简化) ===========
SERVICE_STATUS ServiceStatus;
SERVICE_STATUS_HANDLE hStatus;

void ControlHandler(DWORD request)
{
    switch (request)
    {
    case SERVICE_CONTROL_STOP:
        ServiceStatus.dwCurrentState = SERVICE_STOPPED;
        SetServiceStatus(hStatus, &ServiceStatus);
        break;
    default:
        break;
    }
}

void ServiceMain(DWORD argc, LPTSTR* argv)
{
    hStatus = RegisterServiceCtrlHandler(L"RemoteClientExe", ControlHandler);
    if (!hStatus) return;

    ServiceStatus.dwServiceType = SERVICE_WIN32;
    ServiceStatus.dwCurrentState = SERVICE_RUNNING;
    ServiceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP;
    SetServiceStatus(hStatus, &ServiceStatus);


    std::thread t([=]() {
        std::wstring javaExe = g_javaPath.empty() ? FindJavaw() : g_javaPath;
        std::wstring extraArgs = L"-DrobotPort=" + g_robotPort;
        if (!g_configFile.empty()) {
            extraArgs += L" -DconfigFile=" + g_configFile;
        }
        // 服务开机自启时用户可能尚未登录，WTSQueryUserToken 会失败；登录后需自动重试拉起客户端
        while (ServiceStatus.dwCurrentState == SERVICE_RUNNING) {
            if (LaunchJavaElevatedViaRunAs(javaExe, g_jarPath, extraArgs)) {
                Log(L"RemoteClient launch requested");
                break;
            }
            Log(L"LaunchJavaElevatedViaRunAs failed, retry in 5s");
            for (int i = 0; i < 50 && ServiceStatus.dwCurrentState == SERVICE_RUNNING; ++i) {
                Sleep(100);
            }
        }
    });
    t.detach();

    while (ServiceStatus.dwCurrentState == SERVICE_RUNNING)
    {
        Sleep(2000);
    }
}

int wmain(int argc, wchar_t* argv[])
{  

    for (int i = 0; i < argc; ++i)
    {
        std::wstring arg = argv[i];
        if (arg.rfind(L"--javaPath=", 0) == 0) g_javaPath = arg.substr(11);
        else if (arg.rfind(L"--jarPath=", 0) == 0) g_jarPath = arg.substr(10);
        else if (arg.rfind(L"--robotPort=", 0) == 0) g_robotPort = arg.substr(12);
        else if (arg.rfind(L"--configFile=", 0) == 0) g_configFile = arg.substr(13);
    }

    Log(L"wmain parsed: javaPath=" + g_javaPath);
    Log(L"wmain parsed: jarPath=" + g_jarPath);
    Log(L"wmain parsed: robotPort=" + g_robotPort);


    SERVICE_TABLE_ENTRY ServiceTable[] =
    {
        { (LPWSTR)L"RemoteClientExe", (LPSERVICE_MAIN_FUNCTION)ServiceMain },
        { NULL, NULL }
    };
    if (!StartServiceCtrlDispatcher(ServiceTable))
    {
        Log(L"StartServiceCtrlDispatcher failed: " + std::to_wstring(GetLastError()));
        std::wcerr << L"StartServiceCtrlDispatcher failed: " << GetLastError() << std::endl;
        return 1;
    }
    return 0;
}
