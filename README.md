# GridTrader · 永豐美／台股網格自動化交易工作站（C++20 + React）

仿 Pionex 操作體驗的跨市場（美股複委託 + 台股）網格交易與自組 ETF 自動化工作站，包含 **C++20 固定小數點撮合與帳本核心 (`backend_cpp`)**、**雙永豐 Shioaji Sidecar (`broker_sidecar`)**、**Python 參考對照引擎 (`backend`)** 與 **React + Vite + Capacitor Android 前端 (`frontend`)**。

## 核心架構

- **C++20 事件驅動引擎 (`backend_cpp`)**：零二進位浮點數（純固定小數點 `Money`/`Px`/`Ratio`/`Shares`）、每帳號獨立 `asio::strand` 序列化、SQLite 原子帳本與冪等重放、防違約現金閘門、開盤補償跨日佇列、主動券商 API 對帳自癒。
- **策略與功能**：
  - 寬網格分批抄底＋階梯停利抽水、核心分批加碼、Pionex 風格普通網格（含等差／等比、量化 AI 歷史參數建議、盤中移動網格上移、套利利潤提取）。
  - 自組 ETF 籃子建構、權重再平衡、自組 ETF 網格機器人。
  - 手動現股下單、分批止盈止損保護單、即時盤口訂閱與 TradingView K 線畫線工作區。
- **外部存取安全（雙道防線）**：
  1. **Nginx 私有 CA 雙向憑證（mTLS, `ssl_verify_client on`）**：後端僅綁定 `127.0.0.1:8000`，外網須持有私有 CA 簽發客戶端憑證才能通過 TLS 握手。
  2. **PIN 碼驗證（`X-Access-Pin` + 一次性 WebSocket `?ticket=`）**：通過 mTLS 後仍須驗證存取 PIN，並透過短期單次票券訂閱 `/ws` 即時報價與盤口推播。

## 本機開發與驗證

- **前端建置**：
  ```bash
  cd frontend
  npm install
  npm run build
  ```
- **C++20 建置與測試**：
  ```bash
  cd backend_cpp
  cmake --preset win-msvc   # 或 linux-release
  cmake --build --preset win-msvc
  ctest --preset win-msvc -L gate --output-on-failure
  ```
- **API 契約比對（C++20 vs Python）**：
  ```bash
  python backend_cpp/tools/parity/api_diff.py --cpp-bin backend_cpp/build/win-msvc/gridtrader_cpp.exe
  ```

## Android mTLS 本機設定（不納入版控）

在 `frontend/android/local.properties`（已由 `.gitignore` 排除）設定：

```properties
gridtrader.vps.host=<your-vps-host>
gridtrader.vps.url=https://<your-vps-host>/
gridtrader.mtls.p12.pass=<your-client-cert-password>
```

並將私有 CA 與客戶端憑證放於本機 `frontend/android/app/src/main/res/raw/`（同樣已排除於版控外），再執行 `build-android-apk.bat`。
