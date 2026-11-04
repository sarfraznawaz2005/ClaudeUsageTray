@echo off
rem Builds ClaudeUsageTray.exe with MinGW-w64 gcc.
cd /d "%~dp0"
gcc -std=gnu11 -O2 -Wall -Wextra mkicon.c -o mkicon.exe -lm || exit /b 1
"%~dp0mkicon.exe" app.ico || exit /b 1
windres app.rc -O coff -o app.res || exit /b 1
gcc -std=gnu11 -O2 -Wall -Wextra -municode -mwindows main.c app.res -o ClaudeUsageTray.exe -lwinhttp -lgdi32 -lshell32 -luser32 -ladvapi32 -lm || exit /b 1
echo Built ClaudeUsageTray.exe
