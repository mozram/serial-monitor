@echo off
if not exist "build" mkdir "build"
cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
if %ERRORLEVEL% neq 0 exit /b %ERRORLEVEL%
cmake --build . --config Release
if %ERRORLEVEL% neq 0 exit /b %ERRORLEVEL%
echo Build Successful!
pause
