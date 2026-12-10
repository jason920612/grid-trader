@echo off
chcp 65001 >nul
cd /d "%~dp0"
echo ========================================================
echo   GridTrader 永豐美股寬網格工作站
echo   電腦網址：http://127.0.0.1:8000 （預設僅監聽本機迴路，避免區網無 mTLS 曝險）
echo ========================================================
echo.
"%~dp0backend\.venv\Scripts\python.exe" -m uvicorn backend.main:app --host 127.0.0.1 --port 8000
pause
