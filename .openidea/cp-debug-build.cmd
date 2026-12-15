@echo off
setlocal
taskkill /F /IM main.exe >nul 2>&1
if not exist .openidea\cp-debug-io.o (
    clang++ -std=c++17 -O2 -c .openidea\cp-debug-io.cpp -o .openidea\cp-debug-io.o || exit /b %errorlevel%
)
if not exist .openidea\stdc++_dbg.pch (
    clang++ -std=c++17 -O0 -g -gdwarf-4 -Dmhnd01s -w -I. -fpch-instantiate-templates -x c++-header bits/stdc++.h -o .openidea\stdc++_dbg.pch || exit /b %errorlevel%
)
clang++ -std=c++17 -O0 -g -gdwarf-4 -Dmhnd01s -w -I. -include-pch .openidea\stdc++_dbg.pch -Xclang -fno-validate-pch -fuse-ld=lld main.cpp .openidea\cp-debug-io.o -o .openidea\main.exe
exit /b %errorlevel%
