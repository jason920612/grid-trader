@echo off
chcp 65001 >nul
setlocal
cd /d "%~dp0"

echo ============================================================
echo   GridTrader 免 Tailscale 遠端 HTTPS 通道 - Cloudflare Tunnel
echo ============================================================
echo.
echo [安全檢查] 正在驗證 GridTrader 是否已啟用 8 碼以上強 PIN 碼鎖...
.\backend\.venv\Scripts\python.exe -c "import sys; from backend.database import Database; db = Database('data/grid_trader.db'); s = db.get_settings(); has_pin = bool((s.access_pin_hash or '').strip() or (s.access_pin or '').strip()); pin_len = int(db.get_config_kv('access_pin_len') or 0); sys.exit(0 if (has_pin and pin_len >= 8) else 1)"
if errorlevel 1 (
    echo.
    echo [拒絕啟動] 偵測到尚未設定存取 PIN 碼，或仍為舊版短 PIN（未滿 8 碼）！
    echo            為避免交易終端與券商控制介面暴露於公網遭暴力猜解，系統已拒絕啟動 Cloudflare Tunnel。
    echo            請先啟動本機 start.bat，於「設定」重新儲存 8 碼以上英數混合強 PIN 碼後再重試。
    echo            若使用固定自訂網域 Tunnel，請先設定環境變數 GRIDTRADER_ALLOWED_HOSTS=你的網域。
    echo.
    pause
    exit /b 1
)
echo [安全檢查] 已確認 8 碼以上強 PIN 碼鎖已啟用。
echo.

REM 1. 若 Port 8000 尚未啟動，自動在背景開啟 GridTrader 後端（僅綁定 127.0.0.1，並開啟 Cloudflare 來源 IP 信任）
netstat -ano | findstr ":8000 " | findstr "LISTENING" >nul
if not errorlevel 1 goto :SERVER_OK
echo [1/2] 正在背景啟動 GridTrader 後端伺服器 127.0.0.1:8000 (GRIDTRADER_TRUST_CF_HEADER=1)...
start "GridTrader Server" cmd /k "cd /d "%~dp0" && set GRIDTRADER_TRUST_CF_HEADER=1 && .\backend\.venv\Scripts\python.exe -m uvicorn backend.main:app --host 127.0.0.1 --port 8000"
timeout /t 3 /nobreak >nul
goto :FIND_CF

:SERVER_OK
echo [1/2] 偵測到 GridTrader 後端已在 Port 8000 運行中，正在檢查 Cloudflare 來源 IP 信任模式...
.\backend\.venv\Scripts\python.exe -c "import json, sys, urllib.request; op = urllib.request.build_opener(urllib.request.ProxyHandler({})); d = json.loads(op.open('http://127.0.0.1:8000/api/internal/tunnel-status', timeout=3).read().decode('utf-8')); sys.exit(0 if d.get('trust_cf_header') else 1)"
if errorlevel 1 (
    echo.
    echo [拒絕啟動] 偵測到目前 8000 埠的 GridTrader 服務尚未啟用 GRIDTRADER_TRUST_CF_HEADER=1（可能由本機 start.bat 啟動）！
    echo            在此狀態下開啟公網通道會使所有遠端用戶共用 127.0.0.1 限流額度，容易遭單一攻擊者連坐封鎖。
    echo            請先關閉現有的 GridTrader 伺服器視窗，再重新執行 start-public-tunnel.bat 啟動！
    echo.
    pause
    exit /b 1
)
echo [1/2] 已確認 8000 埠服務已啟用 Cloudflare 來源 IP 信任模式。

:FIND_CF
set "CF_EXE=cloudflared"
where cloudflared >nul 2>&1
if not errorlevel 1 goto :CHECK_TOKEN
if exist "C:\Program Files (x86)\cloudflared\cloudflared.exe" (
    set "CF_EXE=C:\Program Files (x86)\cloudflared\cloudflared.exe"
    goto :CHECK_TOKEN
)
if exist "C:\Program Files\cloudflared\cloudflared.exe" (
    set "CF_EXE=C:\Program Files\cloudflared\cloudflared.exe"
    goto :CHECK_TOKEN
)
echo [錯誤] 找不到 cloudflared，請先執行 winget install Cloudflare.cloudflared
pause
exit /b 1

:CHECK_TOKEN
set "CF_TOKEN="
if exist "%~dp0data\cloudflare_tunnel_token.txt" (
    set /p CF_TOKEN=<"%~dp0data\cloudflare_tunnel_token.txt"
)
if not "%CLOUDFLARED_TUNNEL_TOKEN%"=="" set "CF_TOKEN=%CLOUDFLARED_TUNNEL_TOKEN%"

if not "%CF_TOKEN%"=="" goto :RUN_NAMED

echo [2/2] 正在建立免費臨時 HTTPS 加密通道 trycloudflare.com ...
echo       啟動後請複製下方 https://xxxx.trycloudflare.com 貼到 Android App！
echo       若要升級為永久固定網址，可將 Cloudflare Tunnel Token 存至 data\cloudflare_tunnel_token.txt
echo.
"%CF_EXE%" tunnel --url http://127.0.0.1:8000
pause
exit /b 0

:RUN_NAMED
echo [2/2] 偵測到固定 Tunnel Token，正在啟動固定 HTTPS 網域通道...
"%CF_EXE%" tunnel run --token "%CF_TOKEN%"
pause
exit /b 0
