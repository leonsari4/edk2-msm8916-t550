@echo off
rem build-tools.cmd info|setup - builds the user-mode tools for ARM64 (run from windows-drivers)
setlocal
call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x64_arm64 >nul || exit /b 1
if not exist out mkdir out
set CF=/nologo /O2 /W3 /MT /GS /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS
set ADMIN=/MANIFEST:EMBED "/MANIFESTUAC:level='requireAdministrator' uiAccess='false'"
set CC6="/MANIFESTDEPENDENCY:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'"

if /i "%1"=="info" (
  cl %CF% tools\t550info.c /Fo:out\ /Fe:out\t550info.exe /link /SUBSYSTEM:WINDOWS %ADMIN% %CC6% || exit /b 1
  exit /b 0
)
if /i "%1"=="setup" (
  rc /nologo /fo out\files.res tools\files.rc || exit /b 1
  cl %CF% /Itools tools\setup.c out\files.res /Fo:out\ /Fe:out\T550-Drivers-Setup.exe /link /SUBSYSTEM:WINDOWS %ADMIN% %CC6% || exit /b 1
  exit /b 0
)
echo usage: build-tools.cmd info^|setup
exit /b 1
