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
    argListStream << L"-jar \"" << jarFull << L"\"";
    if (!extraArgs.empty()) {
        argListStream << L"," << extraArgs;
    }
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
    hStatus = RegisterServiceCtrlHandler(L"RemoteClientService", ControlHandler);
    if (!hStatus) return;

    ServiceStatus.dwServiceType = SERVICE_WIN32;
    ServiceStatus.dwCurrentState = SERVICE_RUNNING;
    ServiceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP;
    SetServiceStatus(hStatus, &ServiceStatus);

    std::thread t([]() {
        // 请务必填写 javaw 的绝对路径（不要只写 java.exe）
        std::wstring javaExe = L"C:\\Program Files\\Java\\jdk-1.8\\bin\\java.exe";
        std::wstring jarPath = L"C:\\Users\\22674\\Desktop\\windows-lock-helper\\RemoteClient.jar";
        std::wstring extraArgs = L"";
        if (!LaunchJavaElevatedViaRunAs(javaExe, jarPath, extraArgs)) {
            Log(L"LaunchJavaElevatedViaRunAs returned false");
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
    SERVICE_TABLE_ENTRY ServiceTable[] =
    {
        { (LPWSTR)L"RemoteClientService", (LPSERVICE_MAIN_FUNCTION)ServiceMain },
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
