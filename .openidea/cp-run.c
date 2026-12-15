// Thin native Win32 client for instant CP Run (zero C++ runtime DLL overhead)
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <exdisp.h>
#include <shlobj.h>
#include <shldisp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t fnv1a_lower_path(const char* s) {
    uint64_t h = 14695981039346656037ULL;
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if (c == '/') c = '\\';
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

// Launch cp-daemon.exe via Explorer's IShellDispatch2::ShellExecute so that
// IDE Run Tab Job Objects (which terminate child processes on re-run) do not
// kill the warm daemon between consecutive CP Run invocations.
static int spawn_via_explorer(const char* exePath, const char* workDir) {
    int ok = 0;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    int needUninit = SUCCEEDED(hr);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return 0;

    IShellWindows* psw = NULL;
    hr = CoCreateInstance(&CLSID_ShellWindows, NULL, CLSCTX_LOCAL_SERVER,
                          &IID_IShellWindows, (void**)&psw);
    if (SUCCEEDED(hr) && psw) {
        VARIANT vEmpty;
        VariantInit(&vEmpty);
        long hwnd = 0;
        IDispatch* pdisp = NULL;
        hr = IShellWindows_FindWindowSW(psw, &vEmpty, &vEmpty, SWC_DESKTOP,
                                        &hwnd, SWFO_NEEDDISPATCH, &pdisp);
        if (SUCCEEDED(hr) && pdisp) {
            IServiceProvider* psp = NULL;
            hr = IDispatch_QueryInterface(pdisp, &IID_IServiceProvider, (void**)&psp);
            if (SUCCEEDED(hr) && psp) {
                IShellBrowser* psb = NULL;
                hr = IServiceProvider_QueryService(psp, &SID_STopLevelBrowser,
                                                   &IID_IShellBrowser, (void**)&psb);
                if (SUCCEEDED(hr) && psb) {
                    IShellView* psv = NULL;
                    hr = IShellBrowser_QueryActiveShellView(psb, &psv);
                    if (SUCCEEDED(hr) && psv) {
                        IDispatch* pdispView = NULL;
                        hr = IShellView_GetItemObject(psv, SVGIO_BACKGROUND,
                                                      &IID_IDispatch, (void**)&pdispView);
                        if (SUCCEEDED(hr) && pdispView) {
                            IShellFolderViewDual* psfv = NULL;
                            hr = IDispatch_QueryInterface(pdispView, &IID_IShellFolderViewDual,
                                                          (void**)&psfv);
                            if (SUCCEEDED(hr) && psfv) {
                                IDispatch* pdispApp = NULL;
                                hr = IShellFolderViewDual_get_Application(psfv, &pdispApp);
                                if (SUCCEEDED(hr) && pdispApp) {
                                    IShellDispatch2* psd2 = NULL;
                                    hr = IDispatch_QueryInterface(pdispApp, &IID_IShellDispatch2,
                                                                  (void**)&psd2);
                                    if (SUCCEEDED(hr) && psd2) {
                                        WCHAR wExe[MAX_PATH], wDir[MAX_PATH];
                                        MultiByteToWideChar(CP_ACP, 0, exePath, -1, wExe, MAX_PATH);
                                        MultiByteToWideChar(CP_ACP, 0, workDir, -1, wDir, MAX_PATH);

                                        BSTR bExe = SysAllocString(wExe);
                                        VARIANT vArgs, vDir, vOp, vShow;
                                        VariantInit(&vArgs);
                                        VariantInit(&vDir);
                                        VariantInit(&vOp);
                                        VariantInit(&vShow);

                                        vArgs.vt = VT_BSTR;
                                        vArgs.bstrVal = SysAllocString(L"");
                                        vDir.vt = VT_BSTR;
                                        vDir.bstrVal = SysAllocString(wDir);
                                        vOp.vt = VT_BSTR;
                                        vOp.bstrVal = SysAllocString(L"open");
                                        vShow.vt = VT_I4;
                                        vShow.lVal = SW_HIDE;

                                        hr = IShellDispatch2_ShellExecute(psd2, bExe, vArgs, vDir, vOp, vShow);
                                        if (SUCCEEDED(hr)) ok = 1;

                                        SysFreeString(bExe);
                                        VariantClear(&vArgs);
                                        VariantClear(&vDir);
                                        VariantClear(&vOp);
                                        IShellDispatch2_Release(psd2);
                                    }
                                    IDispatch_Release(pdispApp);
                                }
                                IShellFolderViewDual_Release(psfv);
                            }
                            IDispatch_Release(pdispView);
                        }
                        IShellView_Release(psv);
                    }
                    IShellBrowser_Release(psb);
                }
                IServiceProvider_Release(psp);
            }
            IDispatch_Release(pdisp);
        }
        IShellWindows_Release(psw);
    }

    if (needUninit) CoUninitialize();
    return ok;
}

static int spawn_daemon(const char* workDir) {
    char selfPath[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, selfPath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return 0;
    char* slash = strrchr(selfPath, '\\');
    if (!slash) return 0;
    strcpy(slash + 1, "cp-daemon.exe");

    // Prefer Explorer shell launch so IDE Run Tab Job Objects don't kill the daemon on re-run
    if (spawn_via_explorer(selfPath, workDir)) {
        return 1;
    }

    // Fallback: direct CreateProcessA
    STARTUPINFOA si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessA(
            selfPath, NULL, NULL, NULL, FALSE,
            DETACHED_PROCESS | CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB,
            NULL, workDir, &si, &pi)) {
        if (!CreateProcessA(
                selfPath, NULL, NULL, NULL, FALSE,
                DETACHED_PROCESS | CREATE_NO_WINDOW,
                NULL, workDir, &si, &pi)) {
            return 0;
        }
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return 1;
}

static HANDLE connect_pipe(const char* pipeName, const char* workDir, int allowSpawn) {
    int spawned = 0;
    DWORD deadline = GetTickCount() + 15000;

    for (;;) {
        HANDLE h = CreateFileA(
            pipeName,
            GENERIC_READ | GENERIC_WRITE,
            0,
            NULL,
            OPEN_EXISTING,
            0,
            NULL);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }

        DWORD err = GetLastError();
        if (err == ERROR_PIPE_BUSY) {
            WaitNamedPipeA(pipeName, 2000);
            continue;
        }

        if (err == ERROR_FILE_NOT_FOUND) {
            if (!allowSpawn) return INVALID_HANDLE_VALUE;
            if (!spawned) {
                spawned = 1;
                if (!spawn_daemon(workDir)) {
                    return INVALID_HANDLE_VALUE;
                }
            }
            if ((int32_t)(GetTickCount() - deadline) >= 0) {
                return INVALID_HANDLE_VALUE;
            }
            Sleep(15);
            continue;
        }

        return INVALID_HANDLE_VALUE;
    }
}

int main(int argc, char** argv) {
    const char* cmd = "RUN\n";
    int allowSpawn = 1;
    if (argc > 1) {
        if (strcmp(argv[1], "--exe") == 0) {
            cmd = "EXE\n";
        } else if (strcmp(argv[1], "--reset") == 0) {
            cmd = "RESET\n";
        } else if (strcmp(argv[1], "--stop") == 0) {
            cmd = "STOP\n";
            allowSpawn = 0;
        }
    }

    char cwd[MAX_PATH];
    if (!GetCurrentDirectoryA(MAX_PATH, cwd)) return 1;

    char pipeName[128];
    snprintf(pipeName, sizeof(pipeName), "\\\\.\\pipe\\icpc_cp_jit_%016llx",
             (unsigned long long)fnv1a_lower_path(cwd));

    HANDLE pipe = connect_pipe(pipeName, cwd, allowSpawn);
    if (pipe == INVALID_HANDLE_VALUE) {
        if (!allowSpawn) {
            const char* msg = "[CP Daemon] Not running.\n";
            DWORD w = 0;
            WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), msg, (DWORD)strlen(msg), &w, NULL);
            return 0;
        }
        const char* msg = "Error: failed to connect to cp-daemon.exe\n";
        DWORD w = 0;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), msg, (DWORD)strlen(msg), &w, NULL);
        return 1;
    }

    DWORD written = 0;
    WriteFile(pipe, cmd, (DWORD)strlen(cmd), &written, NULL);

    int32_t exitCode = 1;
    DWORD got = 0;
    char* ecPtr = (char*)&exitCode;
    while (got < sizeof(exitCode)) {
        DWORD n = 0;
        if (!ReadFile(pipe, ecPtr + got, (DWORD)(sizeof(exitCode) - got), &n, NULL) || n == 0) {
            CloseHandle(pipe);
            return 1;
        }
        got += n;
    }

    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    char buf[8192];
    DWORD n = 0;
    while (ReadFile(pipe, buf, sizeof(buf), &n, NULL) && n > 0) {
        DWORD w = 0;
        WriteFile(hOut, buf, n, &w, NULL);
    }

    CloseHandle(pipe);
    return (int)exitCode;
}
