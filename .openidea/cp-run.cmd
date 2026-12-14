@echo off
g++ -std=c++17 -O0 -pipe -w -Dmhnd01s -g0 -fuse-ld=lld -I. -o .openidea\main.exe main.cpp
if errorlevel 1 exit /b %errorlevel%
.openidea\main.exe < in > out
set "rc=%errorlevel%"
if "%rc%"=="0" (
    echo [OK %TIME:~0,8%] main.cpp ^< in ^> out
) else (
    echo [RE %TIME:~0,8%] Exit code: %rc%
)
exit /b %rc%
