# GridTrader Route C（C++20 後端）正式切換與回滾操作手冊

本目錄提供**零破壞、一鍵切換、失敗自動回滾**的生產部署套件，完全不修改原有 Python 後端（`/home/trader/grid-trader/backend/`）與前端檔案，僅在獨立目錄 `/home/trader/grid-trader-cpp/` 部署 C++20 執行檔與極薄 Shioaji 側車環境，共用同一份 `/home/trader/grid-trader/data/` SQLite 與加密憑證檔。

> **重要安全提醒**：請務必在**非盤中時段**切換（建議平日台北時間 `14:30–21:00` 或週末）。`cutover_to_cpp.sh` 預設會主動檢查台股（08:25–13:35 CST）與美股（09:25–16:05 ET）正規開盤時段並拒絕盤中誤切；如需緊急回滾，`rollback_to_python.sh` 任何時段皆可立即執行。

---

## 1. 目錄結構（VPS `your-vps.example.com`）

- 原有系統（**完全不更動**）：`/home/trader/grid-trader/`
  - SQLite 與加密金鑰：`/home/trader/grid-trader/data/`（側車日誌目錄 `data/logs/` 由 C++20 與切換腳本自動建立為 `0700`）
  - 前端靜態檔：`/home/trader/grid-trader/frontend/dist/`
  - 原 Python 服務：`gridtrader.service`
- 新增 C++20 目錄：`/home/trader/grid-trader-cpp/`
  - `gridtrader_cpp`（由 `backend_cpp/dist/linux-x86_64/gridtrader_cpp` 上傳，`chmod +x`）
  - `broker_sidecar/sidecar.py`（由 `grid-trader/broker_sidecar/sidecar.py` 上傳）
  - `sidecar_venv/`（僅安裝 `shioaji==1.8.0` 之極薄 venv，不影響原 `backend/.venv`）
  - `deploy/`（本目錄所有腳本與 `gridtrader-cpp.service`）
- 切換前自動備份：`/home/trader/grid-trader-backups/pre-cpp-YYYYMMDD-HHMMSS/`（權限 `0700`，含全部 `*.db`/`*.sqlite3` 線上一致性備份 + `PRAGMA integrity_check` + `0600` 加密金鑰檔）

---

## 2. 一次性環境準備（不影響現行 Python `:8000`）

將以下檔案上傳至 VPS `/home/trader/grid-trader-cpp/`：
- `backend_cpp/dist/linux-x86_64/gridtrader_cpp` -> `/home/trader/grid-trader-cpp/gridtrader_cpp`
- `broker_sidecar/sidecar.py` -> `/home/trader/grid-trader-cpp/broker_sidecar/sidecar.py`
- `backend_cpp/deploy/*` -> `/home/trader/grid-trader-cpp/deploy/`

接著在 VPS 執行：

```bash
chmod +x /home/trader/grid-trader-cpp/gridtrader_cpp \
         /home/trader/grid-trader-cpp/deploy/*.sh \
         /home/trader/grid-trader-cpp/deploy/backup_data.py

# 建立極薄 Shioaji 1.8.0 側車虛擬環境（不含 FastAPI/uvicorn/httpx）
/home/trader/grid-trader-cpp/deploy/setup_sidecar_venv.sh

# 切換前預檢（唯讀，含外部 DB 佔用掃描，完全不停止現行 Python 服務）
/home/trader/grid-trader-cpp/deploy/cutover_to_cpp.sh --dry-run
```

---

## 3. 一鍵切換至 C++20（預設事件驅動 `--eval-mode event`）

```bash
/home/trader/grid-trader-cpp/deploy/cutover_to_cpp.sh
```

若想先以 10 秒輪詢模式觀察，可改執行：

```bash
/home/trader/grid-trader-cpp/deploy/cutover_to_cpp.sh --eval-mode poll10s
```

`cutover_to_cpp.sh` 執行流程：
1. **唯讀預檢與前置準備**：驗證執行檔 GLIBC 相容性、嚴格核對 `shioaji==1.8.0`（演練測試可傳 `--skip-shioaji-check`）、`sidecar.py` 語法、`frontend/dist/index.html`、`data/`、掃描是否有外部行程佔用 DB（如 `--readonly` 檢視器）、檢查非盤中時段，並預先建立備份根目錄與 `data/logs/`（`0700`）。
2. **啟動失敗自動回滾保護並安全停止 Python**：註冊 `EXIT/INT/TERM/HUP` 自動回滾保護後停止 `gridtrader.service`，確認 `:8000` 埠與 `data/*.db` 檔案句柄完全釋放（超時即自動復原 Python）。
3. **原子備份**：透過 Python 內建 SQLite Online Backup API 備份全部 `*.db`/`*.sqlite3` 並驗證 `PRAGMA integrity_check == ok`，加密金鑰檔以 `0600` 權限備份至 `0700` 目錄。
4. **安裝並啟動 `gridtrader-cpp.service`**：unit 設定 `Conflicts=gridtrader.service` + `After=gridtrader.service`（避免平行互搶）、`RestartPreventExitStatus=2`（允許暫態鎖衝突自動重試）、`StartLimitIntervalSec=300` / `StartLimitBurst=10`、`MemoryMax=768M`（含 C++ 主程式與雙側車）與 `KillMode=mixed`。
5. **自動驗收與自動回滾**：驗證 `GET /api/health`（`status == "ok"` 且 `watchdog_alive == true`）、SPA 首頁與 2 秒穩定度；**任何錯誤、超時或中斷訊號皆會自動停掉 C++20、輸出日誌並立刻復原 Python `gridtrader.service`**。

---

## 4. 一鍵回滾至 Python（隨時可用，不限盤中）

```bash
/home/trader/grid-trader-cpp/deploy/rollback_to_python.sh
```

- 停止 C++20 前先掃描是否有外部行程佔用 `data/`，避免無謂停機。
- 預設**保留最新 SQLite 資料庫**（C++20 與 Python 100% 雙向相容，保留切換後的所有成交與委託紀錄）。
- 若明確需要倒回切換前快照，可加上 `--restore-backup /home/trader/grid-trader-backups/pre-cpp-YYYYMMDD-HHMMSS`（腳本會先以 `--best-effort` 保存一份 `pre-rollback-*` 快照，即使現有 DB 損毀也能順利還原健康備份，且自動維持 `data/` 原有 uid/gid 權限）。

---

## 5. 切換後監控指令

```bash
# 檢查服務狀態與記憶體用量（C++ 主程式 ~13 MB + 雙 Shioaji 側車）
systemctl status gridtrader-cpp.service --no-pager
ps -eo pid,ppid,rss,vsz,cmd | grep -E "gridtrader_cpp|sidecar\.py" | grep -v grep

# 即時結構化 JSON 日誌
journalctl -u gridtrader-cpp.service -f

# 健康檢查（免驗證）
curl -s http://127.0.0.1:8000/api/health
```
