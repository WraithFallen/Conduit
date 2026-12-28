@echo off
rem Offline tests of the parts that need no game (test_tools.cpp). Builds into %TEMP%.
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set OUT=%TEMP%\conduit-tests
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /std:c++20 /EHsc /O2 /W4 /DNOMINMAX /I "%~dp0..\src" "%~dp0test_tools.cpp" /Fo"%OUT%\\" /Fe"%OUT%\test_tools.exe" || exit /b 1
"%OUT%\test_tools.exe"
