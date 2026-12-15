// Resident JIT compiler daemon for ultra-fast Competitive Programming runs (< 0.15s)
// Uses a warm clang-repl process with bits/stdc++.h preloaded, plus a fast clang -cc1 + ld.lld fallback.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr const char* CLANG_REPL = "C:/msys64/ucrt64/bin/clang-repl.exe";
constexpr const char* CLANG_EXE  = "C:/msys64/ucrt64/bin/clang++.exe";
constexpr const char* LLD_EXE    = "C:/msys64/ucrt64/bin/ld.lld.exe";
constexpr DWORD IDLE_TIMEOUT_MS  = 60 * 60 * 1000; // 60 minutes
constexpr int MAX_RUNS_PER_WORKER = 60;

double now_ms() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000.0 / freq.QuadPart;
}

uint64_t fnv1a(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if (c == '/') c = '\\';
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string get_pipe_name(const std::string& cwd) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "\\\\.\\pipe\\icpc_cp_jit_%016llx",
                  static_cast<unsigned long long>(fnv1a(cwd)));
    return buf;
}

std::string format_time_hms() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return buf;
}

uint64_t get_file_mtime(const char* path) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &data)) return 0;
    return (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
           data.ftLastWriteTime.dwLowDateTime;
}

std::string read_file_all(const std::string& path, bool& ok) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { ok = false; return {}; }
    ok = true;
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool is_ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool is_ident_char(char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

// Strip comments and string/char literals for reliable token scanning
std::string strip_comments_and_strings(const std::string& src) {
    std::string out;
    out.reserve(src.size());
    size_t n = src.size();
    for (size_t i = 0; i < n; ) {
        if (i + 1 < n && src[i] == '/' && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') ++i;
            out.push_back(' ');
        } else if (i + 1 < n && src[i] == '/' && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) ++i;
            if (i + 1 < n) i += 2;
            out.push_back(' ');
        } else if (src[i] == '"' || src[i] == '\'') {
            char q = src[i++];
            out.push_back(' ');
            while (i < n && src[i] != q) {
                if (src[i] == '\\' && i + 1 < n) i += 2;
                else ++i;
            }
            if (i < n) ++i;
        } else {
            out.push_back(src[i++]);
        }
    }
    return out;
}

bool contains_ident(const std::string& stripped, const std::set<std::string>& targets) {
    size_t n = stripped.size();
    for (size_t i = 0; i < n; ) {
        if (is_ident_start(stripped[i])) {
            size_t j = i + 1;
            while (j < n && is_ident_char(stripped[j])) ++j;
            std::string tok = stripped.substr(i, j - i);
            if (targets.count(tok)) return true;
            i = j;
        } else {
            ++i;
        }
    }
    return false;
}

struct PreparedCode {
    bool useFallback = false;
    std::string wrappedSource;
};

PreparedCode prepare_jit_code(const std::string& src, const std::string& nsName) {
    PreparedCode res;
    std::string stripped = strip_comments_and_strings(src);

    // Constructs that either touch C stdio handles (which clang-repl uses),
    // throw/catch C++ exceptions (Win64 JIT lacks SEH unwind tables),
    // terminate the process, or cannot live inside a namespace.
    static const std::set<std::string> fallbackTokens = {
        "freopen", "scanf", "printf", "vprintf", "vscanf",
        "getchar", "putchar", "gets", "puts", "fgets", "fputs",
        "fread", "fwrite", "stdin", "stdout",
        "getchar_unlocked", "_getchar_nolock", "putchar_unlocked",
        "exit", "_Exit", "quick_exit", "abort",
        "extern", "asm", "__asm", "__asm__",
        "try", "catch", "throw"
    };
    if (contains_ident(stripped, fallbackTokens)) {
        res.useFallback = true;
        return res;
    }

    // Check for explicit `namespace std` (not `using namespace std`)
    {
        size_t pos = 0;
        while ((pos = stripped.find("namespace", pos)) != std::string::npos) {
            bool leftOk = (pos == 0 || !is_ident_char(stripped[pos - 1]));
            bool rightOk = (pos + 9 < stripped.size() && !is_ident_char(stripped[pos + 9]));
            if (leftOk && rightOk) {
                // Check previous token isn't "using"
                size_t p = pos;
                while (p > 0 && std::isspace(static_cast<unsigned char>(stripped[p - 1]))) --p;
                bool isUsing = (p >= 5 && stripped.compare(p - 5, 5, "using") == 0 &&
                                (p == 5 || !is_ident_char(stripped[p - 6])));
                if (!isUsing) {
                    size_t q = pos + 9;
                    while (q < stripped.size() && std::isspace(static_cast<unsigned char>(stripped[q]))) ++q;
                    if (stripped.compare(q, 3, "std") == 0 &&
                        (q + 3 >= stripped.size() || !is_ident_char(stripped[q + 3]))) {
                        res.useFallback = true;
                        return res;
                    }
                }
            }
            pos += 9;
        }
    }

    // Check if there is a `main` function at all
    if (!contains_ident(stripped, {"main"})) {
        res.useFallback = true;
        return res;
    }

    std::vector<std::string> topIncludes;
    std::set<std::string> userMacros;
    std::ostringstream body;

    std::istringstream iss(src);
    std::string line;
    int ifDepth = 0;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string t = trim(line);

        if (!t.empty() && t[0] == '#') {
            std::string rest = trim(t.substr(1));
            if (rest.rfind("if", 0) == 0) {
                ++ifDepth;
            } else if (rest.rfind("endif", 0) == 0) {
                if (ifDepth > 0) --ifDepth;
            } else if (rest.rfind("include", 0) == 0) {
                std::string inc = trim(rest.substr(7));
                if (inc == "\"bits/stdc++.h\"" || inc == "<bits/stdc++.h>") {
                    // Already preloaded in clang-repl; emit blank line to preserve line numbers
                    body << "\n";
                    continue;
                }
                if (ifDepth > 0) {
                    // Conditional include - safer to compile normally
                    res.useFallback = true;
                    return res;
                }
                topIncludes.push_back(line);
                body << "\n";
                continue;
            } else if (rest.rfind("define", 0) == 0) {
                std::string after = trim(rest.substr(6));
                size_t k = 0;
                while (k < after.size() && is_ident_char(after[k])) ++k;
                if (k > 0) {
                    std::string m = after.substr(0, k);
                    if (m != "mhnd01s" && m != "main") {
                        userMacros.insert(m);
                    }
                }
            }
        }
        body << line << "\n";
    }

    std::ostringstream out;
    for (const auto& inc : topIncludes) {
        out << inc << "\n";
    }
    out << "namespace " << nsName << " {\n";
    out << "#define main __cp_entry_main\n";
    out << "#line 1 \"main.cpp\"\n";
    out << body.str();
    out << "#undef main\n";
    for (const auto& m : userMacros) {
        out << "#undef " << m << "\n";
    }
    out << "#undef ONLINE_JUDGE\n";
    out << "#undef print\n";
    out << "#define print(...) cout<<\"[\"<<#__VA_ARGS__<<\"]:\",debug_out(__VA_ARGS__)\n";
    out << "}\n";

    res.wrappedSource = out.str();
    return res;
}

// Run a subprocess synchronously, capturing combined stdout/stderr if requested,
// or redirecting stdin/stdout to files.
int run_process_capture(const std::string& cmd, std::string* capturedOut,
                        const char* inFile = nullptr, const char* outFile = nullptr) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE hIn = INVALID_HANDLE_VALUE;
    HANDLE hOut = INVALID_HANDLE_VALUE;
    HANDLE capR = INVALID_HANDLE_VALUE;
    HANDLE capW = INVALID_HANDLE_VALUE;

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;

    if (inFile && outFile) {
        hIn = CreateFileA(inFile, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        hOut = CreateFileA(outFile, GENERIC_WRITE, FILE_SHARE_READ, &sa,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        si.hStdInput = hIn;
        si.hStdOutput = hOut;
        if (capturedOut) {
            CreatePipe(&capR, &capW, &sa, 0);
            SetHandleInformation(capR, HANDLE_FLAG_INHERIT, 0);
            si.hStdError = capW;
        } else {
            si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        }
    } else if (capturedOut) {
        CreatePipe(&capR, &capW, &sa, 0);
        SetHandleInformation(capR, HANDLE_FLAG_INHERIT, 0);
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = capW;
        si.hStdError = capW;
    }

    std::string mutableCmd = cmd;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        if (capturedOut) *capturedOut += "Failed to launch process.\n";
        if (hIn != INVALID_HANDLE_VALUE) CloseHandle(hIn);
        if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);
        if (capR != INVALID_HANDLE_VALUE) CloseHandle(capR);
        if (capW != INVALID_HANDLE_VALUE) CloseHandle(capW);
        return -1;
    }

    if (capW != INVALID_HANDLE_VALUE) CloseHandle(capW);
    if (hIn != INVALID_HANDLE_VALUE) CloseHandle(hIn);
    if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);

    if (capR != INVALID_HANDLE_VALUE && capturedOut) {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(capR, buf, sizeof(buf), &n, nullptr) && n > 0) {
            capturedOut->append(buf, n);
        }
        CloseHandle(capR);
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD rc = 0;
    GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return static_cast<int>(rc);
}

// Fast fallback: direct clang++ -cc1 (with PCH) + direct ld.lld + direct main.exe
int run_fast_exe_fallback(std::string& outMsg, double tStart) {
    // Ensure .openidea/stdc++.pch exists and is newer than bits/stdc++.h
    uint64_t hdrTime = get_file_mtime("bits/stdc++.h");
    uint64_t pchTime = get_file_mtime(".openidea/stdc++.pch");
    if (pchTime == 0 || (hdrTime != 0 && pchTime < hdrTime)) {
        std::string pchOut;
        std::string pchCmd =
            std::string("\"") + CLANG_EXE +
            "\" -std=c++17 -O0 -Dmhnd01s -w -I. -fpch-instantiate-templates "
            "-x c++-header bits/stdc++.h -o .openidea/stdc++.pch";
        int rc = run_process_capture(pchCmd, &pchOut);
        if (rc != 0) {
            outMsg += pchOut;
            return rc;
        }
    }

    std::string cc1Cmd =
        std::string("\"") + CLANG_EXE + "\" -cc1 -triple x86_64-w64-windows-gnu -emit-obj "
        "-disable-free -clear-ast-before-backend -disable-llvm-verifier -discard-value-names "
        "-main-file-name main.cpp "
        "-mrelocation-model pic -pic-level 2 -mframe-pointer=none "
        "-fmath-errno -ffp-contract=on -fno-rounding-math -mconstructor-aliases "
        "-mms-bitfields -funwind-tables=2 -fno-sized-deallocation -fno-use-init-array "
        "-target-cpu x86-64 -tune-cpu generic "
        "-resource-dir C:/msys64/ucrt64/lib/clang/20 "
        "-include-pch .openidea/stdc++.pch "
        "-D mhnd01s -I . "
        "-internal-isystem C:/msys64/ucrt64/include/c++/15.2.0 "
        "-internal-isystem C:/msys64/ucrt64/include/c++/15.2.0/x86_64-w64-mingw32 "
        "-internal-isystem C:/msys64/ucrt64/include/c++/15.2.0/backward "
        "-internal-isystem C:/msys64/ucrt64/lib/clang/20/include "
        "-internal-isystem C:/msys64/ucrt64/include "
        "-O0 -w -std=c++17 -fdeprecated-macro -ferror-limit 19 "
        "-femulated-tls -fno-use-cxa-atexit -fgnuc-version=4.2.1 "
        "-fskip-odr-check-in-gmf -fcxx-exceptions -fexceptions -exception-model=seh "
        "-fno-validate-pch -o .openidea/main.o -x c++ main.cpp";

    std::string buildOut;
    int rc = run_process_capture(cc1Cmd, &buildOut);
    if (rc != 0) {
        outMsg += buildOut;
        return rc;
    }

    std::string lldCmd =
        std::string("\"") + LLD_EXE + "\" -m i386pep -Bdynamic -o .openidea/main.exe "
        "C:/msys64/ucrt64/lib/crt2.o "
        "C:/msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/15.2.0/crtbegin.o "
        "-LC:/msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/15.2.0 "
        "-LC:/msys64/ucrt64/lib .openidea/main.o "
        "-lstdc++ -lmingw32 -lgcc_s -lgcc -lmoldname -lmingwex -lmsvcrt -lpthread -lkernel32 "
        "C:/msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/15.2.0/crtend.o";

    rc = run_process_capture(lldCmd, &buildOut);
    if (rc != 0) {
        outMsg += buildOut;
        return rc;
    }

    std::string runErr;
    rc = run_process_capture(".openidea\\main.exe", &runErr, "in", "out");
    if (!runErr.empty()) outMsg += runErr;

    double elapsed = now_ms() - tStart;
    char line[160];
    if (rc == 0) {
        std::snprintf(line, sizeof(line), "[OK %s | %.0f ms (exe)] main.cpp < in > out\n",
                      format_time_hms().c_str(), elapsed);
    } else {
        std::snprintf(line, sizeof(line), "[RE %s | %.0f ms (exe)] Exit code: %d\n",
                      format_time_hms().c_str(), elapsed, rc);
    }
    outMsg += line;
    return rc;
}

class JitWorker {
public:
    ~JitWorker() { shutdown(); }

    bool ensure_ready() {
        uint64_t hdrMtime = get_file_mtime("bits/stdc++.h");
        if (alive() && hdrMtime == loadedHdrMtime_ && runCount_ < MAX_RUNS_PER_WORKER) {
            return true;
        }
        return restart();
    }

    bool alive() const {
        if (!hProc_) return false;
        return WaitForSingleObject(hProc_, 0) == WAIT_TIMEOUT;
    }

    void shutdown() {
        if (hInW_) {
            const char* q = "%quit\n";
            DWORD w = 0;
            WriteFile(hInW_, q, 6, &w, nullptr);
            CloseHandle(hInW_);
            hInW_ = nullptr;
        }
        if (hProc_) {
            if (WaitForSingleObject(hProc_, 300) == WAIT_TIMEOUT) {
                TerminateProcess(hProc_, 0);
                WaitForSingleObject(hProc_, 500);
            }
            CloseHandle(hProc_);
            hProc_ = nullptr;
        }
        if (hOutR_) { CloseHandle(hOutR_); hOutR_ = nullptr; }
        if (hErrR_) { CloseHandle(hErrR_); hErrR_ = nullptr; }
        if (errThread_.joinable()) errThread_.join();
        runCount_ = 0;
    }

    void kill_immediately() {
        if (hProc_) {
            TerminateProcess(hProc_, 1);
            WaitForSingleObject(hProc_, 500);
            CloseHandle(hProc_);
            hProc_ = nullptr;
        }
        if (hInW_) { CloseHandle(hInW_); hInW_ = nullptr; }
        if (hOutR_) { CloseHandle(hOutR_); hOutR_ = nullptr; }
        if (hErrR_) { CloseHandle(hErrR_); hErrR_ = nullptr; }
        if (errThread_.joinable()) errThread_.join();
        runCount_ = 0;
    }

    bool restart() {
        shutdown();

        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE inR = nullptr, outW = nullptr, errW = nullptr;
        if (!CreatePipe(&inR, &hInW_, &sa, 0) ||
            !CreatePipe(&hOutR_, &outW, &sa, 0) ||
            !CreatePipe(&hErrR_, &errW, &sa, 0)) {
            return false;
        }
        SetHandleInformation(hInW_, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(hOutR_, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(hErrR_, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = inR;
        si.hStdOutput = outW;
        si.hStdError = errW;

        std::string cmd =
            std::string("\"") + CLANG_REPL +
            "\" --Xcc=-std=c++17 --Xcc=-Dmhnd01s --Xcc=-w --Xcc=-I.";

        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(inR);
        CloseHandle(outW);
        CloseHandle(errW);
        if (!ok) {
            shutdown();
            return false;
        }
        hProc_ = pi.hProcess;
        CloseHandle(pi.hThread);

        {
            std::lock_guard<std::mutex> lk(errMu_);
            errBuf_.clear();
        }
        HANDLE errReadHandle = hErrR_;
        errThread_ = std::thread([this, errReadHandle] {
            char buf[4096];
            DWORD n = 0;
            while (ReadFile(errReadHandle, buf, sizeof(buf), &n, nullptr) && n > 0) {
                std::lock_guard<std::mutex> lk(errMu_);
                errBuf_.append(buf, n);
            }
        });

        loadedHdrMtime_ = get_file_mtime("bits/stdc++.h");

        // Write warmup helper header once so clang-repl parses it in a single clean #include
        const char* warmPath = ".openidea/jit_warmup.hpp";
        {
            std::ofstream wf(warmPath);
            wf << "#include \"bits/stdc++.h\"\n"
               << "inline int __cp_call_main(int (*f)()) { return f(); }\n"
               << "inline int __cp_call_main(long long (*f)()) { return (int)f(); }\n"
               << "inline int __cp_call_main(int (*f)(int, char**)) { static char a[] = \"main.exe\"; static char* v[] = {a, nullptr}; return f(1, v); }\n"
               << "inline int __cp_call_main(long long (*f)(long long, char**)) { static char a[] = \"main.exe\"; static char* v[] = {a, nullptr}; return (int)f(1, v); }\n"
               << "template <typename F>\n"
               << "void __cp_exec_run(F fn, const char* inPath, const char* outPath, const char* sentinel) {\n"
               << "    std::ifstream __fi(inPath);\n"
               << "    std::ofstream __fo(outPath);\n"
               << "    auto* __ib = std::cin.rdbuf(__fi.rdbuf());\n"
               << "    auto* __ob = std::cout.rdbuf(__fo.rdbuf());\n"
               << "    auto* __old_tie = std::cin.tie(nullptr);\n"
               << "    std::cin.clear(); std::cout.clear();\n"
               << "    std::cin.exceptions(std::ios::goodbit);\n"
               << "    int __rc = __cp_call_main(fn);\n"
               << "    std::cout.flush(); std::cerr.flush();\n"
               << "    std::cin.exceptions(std::ios::goodbit);\n"
               << "    std::cin.tie(__old_tie);\n"
               << "    std::cin.rdbuf(__ib); std::cout.rdbuf(__ob);\n"
               << "    std::cin.clear(); std::cout.clear();\n"
               << "    std::cout << sentinel << \" \" << __rc << std::endl;\n"
               << "}\n"
               << "inline void __cp_prewarm() {\n"
               << "    std::vector<int> a{2, 1}; std::sort(a.begin(), a.end());\n"
               << "    std::vector<long long> b{2, 1}; std::sort(b.begin(), b.end());\n"
               << "    std::string s = to_string(a) + to_string(b);\n"
               << "    (void)s;\n"
               << "}\n";
        }

        std::string warmCmd =
            "#include \".openidea/jit_warmup.hpp\"\n"
            "std::ios::sync_with_stdio(false);\n"
            "__cp_prewarm();\n"
            "std::cout << \"__CP_WARM_READY__\" << std::endl;\n";

        if (!send_raw(warmCmd)) {
            shutdown();
            return false;
        }
        std::string out;
        bool found = read_until_sentinel("__CP_WARM_READY__", out, nullptr);
        DeleteFileA(warmPath);
        if (!found) {
            shutdown();
            return false;
        }
        clear_err();
        runCount_ = 0;
        return true;
    }

    int run_jit(const PreparedCode& prep, const std::string& ns, uint64_t id,
                HANDLE clientPipe, std::string& outMsg,
                double tStart, bool& needBackgroundRestart) {
        needBackgroundRestart = false;

        if (!ensure_ready()) {
            return run_fast_exe_fallback(outMsg, tStart);
        }

        std::string wrapPath = ".openidea/jit_tmp_" + std::to_string(id) + ".hpp";
        {
            std::ofstream wf(wrapPath, std::ios::binary);
            if (!wf) {
                outMsg += "Failed to write temporary wrapper file.\n";
                return 1;
            }
            wf.write(prep.wrappedSource.data(), static_cast<std::streamsize>(prep.wrappedSource.size()));
        }

        clear_err();
        std::string parsedSent = "__CP_PARSED_" + std::to_string(id) + "__";
        std::string step1 =
            "#include \"" + wrapPath + "\"\n"
            "std::cout << \"" + parsedSent + "\" << std::endl;\n";

        if (!send_raw(step1)) {
            DeleteFileA(wrapPath.c_str());
            needBackgroundRestart = true;
            return run_fast_exe_fallback(outMsg, tStart);
        }

        std::string out1;
        bool parsedOk = read_until_sentinel(parsedSent, out1, clientPipe);
        DeleteFileA(wrapPath.c_str());

        // Allow stderr pipe thread a moment to flush any diagnostics
        Sleep(2);
        std::string compileErr = take_err();

        if (!parsedOk) {
            // clang-repl died or client disconnected
            if (!compileErr.empty()) outMsg += clean_diagnostics(compileErr);
            needBackgroundRestart = true;
            DWORD ec = 1;
            if (hProc_) GetExitCodeProcess(hProc_, &ec);
            kill_immediately();
            char line[160];
            std::snprintf(line, sizeof(line), "[CE %s | %.0f ms] Compilation aborted.\n",
                          format_time_hms().c_str(), now_ms() - tStart);
            outMsg += line;
            return ec ? static_cast<int>(ec) : 1;
        }

        if (compileErr.find("error:") != std::string::npos ||
            compileErr.find("fatal error:") != std::string::npos) {
            outMsg += clean_diagnostics(compileErr);
            char line[160];
            std::snprintf(line, sizeof(line), "[CE %s | %.0f ms] Compilation failed.\n",
                          format_time_hms().c_str(), now_ms() - tStart);
            outMsg += line;
            return 1;
        }

        // Step 2: Execute __cp_entry_main with in/out redirection
        std::string doneSent = "__CP_DONE_" + std::to_string(id) + "__";
        std::string step2 =
            "__cp_exec_run(" + ns + "::__cp_entry_main, \"in\", \"out\", \"" + doneSent + "\");\n";

        if (!send_raw(step2)) {
            needBackgroundRestart = true;
            outMsg += "[RE] Failed to invoke main.\n";
            return 1;
        }

        std::string out2;
        bool doneOk = read_until_sentinel(doneSent, out2, clientPipe);
        Sleep(2);
        std::string runErr = take_err();

        if (!doneOk) {
            // Either client disconnected (Stop button) or runtime crash (segfault / exception / assert)
            DWORD ec = 1;
            if (hProc_ && WaitForSingleObject(hProc_, 100) == WAIT_OBJECT_0) {
                GetExitCodeProcess(hProc_, &ec);
            } else {
                // Likely user clicked Stop (client pipe broken)
                kill_immediately();
                needBackgroundRestart = true;
                return -1;
            }
            kill_immediately();
            needBackgroundRestart = true;

            if (!runErr.empty()) outMsg += clean_runtime_err(runErr);
            char line[160];
            std::snprintf(line, sizeof(line), "[RE %s | %.0f ms] Exit code: %ld (0x%lX)\n",
                          format_time_hms().c_str(), now_ms() - tStart,
                          static_cast<long>(ec), static_cast<unsigned long>(ec));
            outMsg += line;
            return ec ? static_cast<int>(ec) : 1;
        }

        // Extract exit code printed right after sentinel
        int rc = 0;
        size_t pos = out2.find(doneSent);
        if (pos != std::string::npos) {
            const char* p = out2.c_str() + pos + doneSent.size();
            while (*p == ' ') ++p;
            rc = std::atoi(p);
        }

        if (!runErr.empty()) {
            // Show user cerr output (if any)
            outMsg += runErr;
        }

        ++runCount_;
        if (runCount_ >= MAX_RUNS_PER_WORKER) {
            needBackgroundRestart = true;
        }

        double elapsed = now_ms() - tStart;
        char line[160];
        if (rc == 0) {
            std::snprintf(line, sizeof(line), "[OK %s | %.0f ms] main.cpp < in > out\n",
                          format_time_hms().c_str(), elapsed);
        } else {
            std::snprintf(line, sizeof(line), "[RE %s | %.0f ms] Exit code: %d\n",
                          format_time_hms().c_str(), elapsed, rc);
        }
        outMsg += line;
        return rc;
    }

private:
    bool send_raw(const std::string& s) {
        if (!hInW_) return false;
        DWORD total = 0;
        while (total < s.size()) {
            DWORD w = 0;
            if (!WriteFile(hInW_, s.data() + total, static_cast<DWORD>(s.size() - total), &w, nullptr)) {
                return false;
            }
            total += w;
        }
        return true;
    }

    // Reads hOutR_ until `sentinel` plus its trailing newline appear,
    // while watching clientPipe so Stop/Ctrl+C immediately aborts infinite loops.
    bool read_until_sentinel(const std::string& sentinel, std::string& outBuf, HANDLE clientPipe) {
        std::atomic<bool> finished{false};
        std::thread watchdog;
        if (clientPipe != nullptr && clientPipe != INVALID_HANDLE_VALUE) {
            watchdog = std::thread([this, clientPipe, &finished] {
                while (!finished.load(std::memory_order_relaxed)) {
                    DWORD avail = 0;
                    if (!PeekNamedPipe(clientPipe, nullptr, 0, nullptr, &avail, nullptr)) {
                        DWORD err = GetLastError();
                        if (err == ERROR_BROKEN_PIPE || err == ERROR_NO_DATA) {
                            if (hProc_) TerminateProcess(hProc_, 1);
                            break;
                        }
                    }
                    Sleep(25);
                }
            });
        }

        char buf[4096];
        DWORD n = 0;
        bool found = false;
        while (ReadFile(hOutR_, buf, sizeof(buf), &n, nullptr) && n > 0) {
            outBuf.append(buf, n);
            size_t pos = outBuf.find(sentinel);
            if (pos != std::string::npos) {
                if (outBuf.find('\n', pos) != std::string::npos) {
                    found = true;
                    break;
                }
            }
        }

        finished.store(true, std::memory_order_relaxed);
        if (watchdog.joinable()) watchdog.join();
        return found;
    }

    void clear_err() {
        std::lock_guard<std::mutex> lk(errMu_);
        errBuf_.clear();
    }

    std::string take_err() {
        std::lock_guard<std::mutex> lk(errMu_);
        std::string s = std::move(errBuf_);
        errBuf_.clear();
        return s;
    }

    static std::string clean_diagnostics(const std::string& raw) {
        std::istringstream iss(raw);
        std::ostringstream oss;
        std::string line;
        while (std::getline(iss, line)) {
            if (line.find("In file included from <<< inputs >>>") != std::string::npos) continue;
            if (line.find("In file included from input_line_") != std::string::npos) continue;
            if (line.find("In file included from .openidea/jit_tmp_") != std::string::npos) continue;
            if (line == "error: Parsing failed." || line == "error: Parsing failed.\r") continue;
            oss << line << "\n";
        }
        return oss.str();
    }

    static std::string clean_runtime_err(const std::string& raw) {
        // Keep useful terminate/assert lines, trim noisy LLVM DLL stack frames
        std::istringstream iss(raw);
        std::ostringstream oss;
        std::string line;
        int frames = 0;
        while (std::getline(iss, line)) {
            if (line.rfind("0x0000", 0) == 0) {
                if (++frames > 2) continue;
            }
            oss << line << "\n";
        }
        return oss.str();
    }

    HANDLE hProc_ = nullptr;
    HANDLE hInW_  = nullptr;
    HANDLE hOutR_ = nullptr;
    HANDLE hErrR_ = nullptr;
    std::thread errThread_;
    std::mutex errMu_;
    std::string errBuf_;
    uint64_t loadedHdrMtime_ = 0;
    int runCount_ = 0;
};

bool write_overlapped(HANDLE pipe, const void* data, DWORD len, HANDLE ev) {
    const char* p = static_cast<const char*>(data);
    DWORD sent = 0;
    while (sent < len) {
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ResetEvent(ev);
        DWORD chunk = std::min<DWORD>(len - sent, 65536);
        DWORD w = 0;
        if (!WriteFile(pipe, p + sent, chunk, &w, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) return false;
            if (!GetOverlappedResult(pipe, &ov, &w, TRUE)) return false;
        }
        if (w == 0) return false;
        sent += w;
    }
    return true;
}

void send_response(HANDLE pipe, int32_t exitCode, const std::string& body, HANDLE ev) {
    if (!write_overlapped(pipe, &exitCode, sizeof(exitCode), ev)) return;
    if (!body.empty()) {
        write_overlapped(pipe, body.data(), static_cast<DWORD>(body.size()), ev);
    }
    FlushFileBuffers(pipe);
}

} // namespace

int main() {
    char cwdBuf[MAX_PATH];
    GetCurrentDirectoryA(MAX_PATH, cwdBuf);
    std::string cwd(cwdBuf);
    std::string pipeName = get_pipe_name(cwd);

    // Ensure single daemon instance per workspace using a named mutex
    std::string mutexName = "Local\\icpc_cp_jit_mu_" + std::to_string(fnv1a(cwd));
    HANDLE hMutex = CreateMutexA(nullptr, TRUE, mutexName.c_str());
    if (!hMutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    JitWorker worker;
    std::mutex workerMu;
    std::atomic<uint64_t> runSeq{0};
    std::atomic<bool> running{true};

    // Start warming up clang-repl immediately in the background while pipe starts listening
    std::thread prewarm([&] {
        std::lock_guard<std::mutex> lk(workerMu);
        worker.ensure_ready();
    });

    OVERLAPPED ov{};
    ov.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);

    while (running.load()) {
        HANDLE pipe = CreateNamedPipeA(
            pipeName.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1, 65536, 4096, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) break;

        ResetEvent(ov.hEvent);
        BOOL connected = ConnectNamedPipe(pipe, &ov);
        if (!connected) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                DWORD waitRes = WaitForSingleObject(ov.hEvent, IDLE_TIMEOUT_MS);
                if (waitRes == WAIT_TIMEOUT) {
                    CancelIo(pipe);
                    CloseHandle(pipe);
                    break;
                }
            } else if (err != ERROR_PIPE_CONNECTED) {
                CloseHandle(pipe);
                continue;
            }
        }

        // Read client command synchronously via overlapped wait (short timeout)
        char reqBuf[256] = {};
        DWORD reqRead = 0;
        ResetEvent(ov.hEvent);
        if (!ReadFile(pipe, reqBuf, sizeof(reqBuf) - 1, &reqRead, &ov)) {
            if (GetLastError() == ERROR_IO_PENDING) {
                if (WaitForSingleObject(ov.hEvent, 2000) == WAIT_OBJECT_0) {
                    GetOverlappedResult(pipe, &ov, &reqRead, FALSE);
                }
            }
        }
        std::string cmd = trim(std::string(reqBuf, reqRead));

        if (cmd == "STOP") {
            send_response(pipe, 0, "[CP Daemon] Stopped.\n", ov.hEvent);
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            running.store(false);
            break;
        }

        if (cmd == "RESET") {
            std::lock_guard<std::mutex> lk(workerMu);
            worker.restart();
            send_response(pipe, 0, "[CP Daemon] Reset complete.\n", ov.hEvent);
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            continue;
        }

        double tStart = now_ms();
        std::string resp;
        int rc = 0;
        bool needBgRestart = false;

        if (cmd == "EXE") {
            rc = run_fast_exe_fallback(resp, tStart);
        } else {
            bool readOk = false;
            std::string src = read_file_all("main.cpp", readOk);
            if (!readOk) {
                resp = "Error: could not read main.cpp\n";
                rc = 1;
            } else {
                uint64_t id = ++runSeq;
                std::string ns = "__cp_run_" + std::to_string(id);
                PreparedCode prep = prepare_jit_code(src, ns);
                if (prep.useFallback) {
                    rc = run_fast_exe_fallback(resp, tStart);
                } else {
                    std::lock_guard<std::mutex> lk(workerMu);
                    rc = worker.run_jit(prep, ns, id, pipe, resp, tStart, needBgRestart);
                }
            }
        }

        send_response(pipe, rc, resp, ov.hEvent);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);

        // Recycle/respawn clang-repl in background AFTER client has already finished!
        if (needBgRestart) {
            std::thread([&worker, &workerMu] {
                std::lock_guard<std::mutex> lk(workerMu);
                worker.restart();
            }).detach();
        }
    }

    if (prewarm.joinable()) prewarm.join();
    {
        std::lock_guard<std::mutex> lk(workerMu);
        worker.shutdown();
    }
    CloseHandle(ov.hEvent);
    CloseHandle(hMutex);
    return 0;
}
