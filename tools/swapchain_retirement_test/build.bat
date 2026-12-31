@echo off
setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0prepare.ps1"
if errorlevel 1 exit /b 1
cl /nologo /std:c++17 /EHsc /W4 /WX /I"%~dp0build" "%~dp0swapchain_retirement_test.cpp" /Fo"%~dp0build\swapchain_retirement_test.obj" /Fe"%~dp0build\swapchain_retirement_test.exe" ole32.lib advapi32.lib avrt.lib
if errorlevel 1 exit /b 1
"%~dp0build\swapchain_retirement_test.exe"
exit /b %ERRORLEVEL%
