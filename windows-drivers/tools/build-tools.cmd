@echo off
rem build-tools.cmd info|setup - builds the user-mode tools for ARM64 (run from windows-drivers)
rem rc runs inside tools\ so that t550.ico, version.h and the generated files.rc are found there
setlocal
call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x64_arm64 >nul || exit /b 1
if not exist out mkdir out
set CF=/nologo /O2 /W3 /MT /GS /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS
set ADMIN=/MANIFEST:EMBED "/MANIFESTUAC:level='requireAdministrator' uiAccess='false'"
set CC6="/MANIFESTDEPENDENCY:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'"

if /i "%1"=="info" (
  pushd tools
  rc /nologo /fo ..\out\t550info.res t550info.rc
  if errorlevel 1 ( popd & exit /b 1 )
  popd
  cl %CF% tools\t550info.c out\t550info.res /Fo:out\ /Fe:out\t550info.exe /link /SUBSYSTEM:WINDOWS %ADMIN% %CC6% || exit /b 1
  exit /b 0
)
if /i "%1"=="setup" (
  pushd tools
  rc /nologo /fo ..\out\setup.res setup.rc
  if errorlevel 1 ( popd & exit /b 1 )
  popd
  cl %CF% /Itools tools\setup.c out\setup.res /Fo:out\ /Fe:out\T550-Drivers-Setup.exe /link /SUBSYSTEM:WINDOWS %ADMIN% %CC6% || exit /b 1
  exit /b 0
)
echo usage: build-tools.cmd info^|setup
exit /b 1
