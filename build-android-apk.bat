@echo off
setlocal
cd /d "%~dp0frontend"

echo [1/3] Building React + Vite frontend...
call npm run build
if errorlevel 1 exit /b 1

echo [2/3] Syncing web assets to Capacitor Android project...
call npx cap sync android
if errorlevel 1 exit /b 1

echo [3/3] Compiling Android APK (assembleDebug)...
set "ANDROID_HOME=%LOCALAPPDATA%\Android\Sdk"
set "ANDROID_SDK_ROOT=%LOCALAPPDATA%\Android\Sdk"
cd /d "%~dp0frontend\android"
call gradlew.bat assembleDebug --no-daemon
if errorlevel 1 exit /b 1

copy /Y "app\build\outputs\apk\debug\app-debug.apk" "%~dp0GridTrader-Android.apk" >nul
echo.
echo ============================================================
echo   Build complete! APK path:
echo   %~dp0GridTrader-Android.apk
echo ============================================================
pause
