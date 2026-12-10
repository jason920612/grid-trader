"""Curated US Bipartisan Consensus Industry Themes for Self-Made Custom ETFs."""

from __future__ import annotations

from typing import Any

# Reference offline fallback quotes for theme constituents (used ONLY in Paper/offline fallback;
# non-paper broker modes strictly require fresh tradable live quotes from Shioaji / Yahoo!).
ETF_CONSTITUENT_FALLBACK_QUOTES: dict[str, dict[str, Any]] = {
    # Theme 1: AI Semiconductors & CHIPS Act
    "NVDA": {"name_zh": "NVIDIA 輝達", "price": 138.50, "high_52w": 153.13, "low_52w": 86.62},
    "AVGO": {"name_zh": "Broadcom 博通", "price": 176.20, "high_52w": 251.88, "low_52w": 128.50},
    "TSM": {"name_zh": "台積電 ADR", "price": 192.40, "high_52w": 226.40, "low_52w": 134.25},
    "AMAT": {"name_zh": "Applied Materials 應材", "price": 178.60, "high_52w": 255.89, "low_52w": 158.90},
    "TXN": {"name_zh": "Texas Instruments 德儀", "price": 194.30, "high_52w": 220.39, "low_52w": 158.12},
    # Theme 2: US Defense & Aerospace Modernization (NDAA)
    "RTX": {"name_zh": "RTX 雷神航太", "price": 124.80, "high_52w": 136.17, "low_52w": 89.20},
    "LMT": {"name_zh": "Lockheed Martin 洛克希德", "price": 488.50, "high_52w": 618.95, "low_52w": 418.88},
    "GD": {"name_zh": "General Dynamics 通用動力", "price": 274.20, "high_52w": 316.90, "low_52w": 245.10},
    "NOC": {"name_zh": "Northrop Grumman 諾格", "price": 476.40, "high_52w": 555.57, "low_52w": 424.50},
    "LHX": {"name_zh": "L3Harris 國防通訊", "price": 222.60, "high_52w": 265.74, "low_52w": 193.20},
    # Theme 3: US Power Grid, Nuclear & AI Energy Infrastructure
    "ETN": {"name_zh": "Eaton 伊頓電力", "price": 332.40, "high_52w": 379.99, "low_52w": 238.15},
    "GEV": {"name_zh": "GE Vernova 奇異能源", "price": 342.10, "high_52w": 447.50, "low_52w": 140.00},
    "CEG": {"name_zh": "Constellation 美國核電", "price": 258.70, "high_52w": 352.00, "low_52w": 155.60},
    "PWR": {"name_zh": "Quanta Services 電網工程", "price": 318.90, "high_52w": 365.88, "low_52w": 227.10},
    "NEE": {"name_zh": "NextEra Energy 電力公用", "price": 74.60, "high_52w": 86.10, "low_52w": 55.60},
    # Theme 4: National Cybersecurity & Zero-Trust Cloud Defense
    "PANW": {"name_zh": "Palo Alto 網安龍頭", "price": 192.80, "high_52w": 208.39, "low_52w": 130.04},
    "CRWD": {"name_zh": "CrowdStrike 端點防禦", "price": 356.40, "high_52w": 455.59, "low_52w": 200.81},
    "FTNT": {"name_zh": "Fortinet 企業防火牆", "price": 98.50, "high_52w": 114.82, "low_52w": 54.57},
    "ZS": {"name_zh": "Zscaler 零信任雲安", "price": 204.20, "high_52w": 259.61, "low_52w": 153.45},
    "NET": {"name_zh": "Cloudflare 邊緣安全", "price": 118.40, "high_52w": 177.37, "low_52w": 66.24},
    # Theme 5: US Domestic Infrastructure & Manufacturing Reshoring (IIJA)
    "CAT": {"name_zh": "Caterpillar 開拓重工", "price": 382.50, "high_52w": 418.50, "low_52w": 307.05},
    "HON": {"name_zh": "Honeywell 漢威工業自動化", "price": 224.10, "high_52w": 242.77, "low_52w": 189.20},
    "DE": {"name_zh": "Deere 強鹿智慧機具", "price": 438.20, "high_52w": 515.05, "low_52w": 340.26},
    "VMC": {"name_zh": "Vulcan Materials 基建建材", "price": 268.40, "high_52w": 298.31, "low_52w": 215.10},
    "NUE": {"name_zh": "Nucor 美國低碳鋼廠", "price": 142.30, "high_52w": 203.00, "low_52w": 112.40},
    # Theme 6: US Biopharma Supply Chain & Healthcare Innovation
    "ABBV": {"name_zh": "AbbVie 艾伯維製藥", "price": 184.60, "high_52w": 216.66, "low_52w": 153.58},
    "JNJ": {"name_zh": "Johnson & Johnson 嬌生", "price": 156.20, "high_52w": 169.99, "low_52w": 140.68},
    "MRK": {"name_zh": "Merck 默沙東腫瘤藥", "price": 99.40, "high_52w": 134.63, "low_52w": 84.10},
    "DHR": {"name_zh": "Danaher 生技製程設備", "price": 236.80, "high_52w": 281.70, "low_52w": 195.40},
    "AMGN": {"name_zh": "Amgen 安進生技", "price": 284.50, "high_52w": 346.85, "low_52w": 253.30},
    # Theme 7: US AI Infrastructure High-Margin Cash Cows
    "GOOGL": {"name_zh": "Alphabet (Google)", "price": 287.75, "high_52w": 315.00, "low_52w": 165.00},
    "AMZN": {"name_zh": "Amazon 亞馬遜", "price": 255.26, "high_52w": 270.00, "low_52w": 175.00},
    "ANET": {"name_zh": "Arista 網路", "price": 191.20, "high_52w": 210.00, "low_52w": 95.00},
    "KLAC": {"name_zh": "KLA 科磊", "price": 140.18, "high_52w": 165.00, "low_52w": 90.00},
    "APH": {"name_zh": "Amphenol 安費諾", "price": 76.15, "high_52w": 85.00, "low_52w": 55.00},
}


BIPARTISAN_ETF_THEMES: list[dict[str, Any]] = [
    {
        "id": "bipartisan_chips",
        "suggested_ticker": "USCHIPS",
        "name": "美國半導體與 AI 算力自主 ETF",
        "category_badge": "CHIPS 法案共識",
        "bipartisan_thesis": (
            "美國兩黨在《晶片與科學法案 (CHIPS Act)》與 AI 算力國家安全具高度共識，"
            "長期以稅賦抵減與補助扶植本土先進製程、AI 晶片設計與設備供應鏈。"
        ),
        "recommended_min_budget_usd": 2000.0,
        "constituents": [
            {"symbol": "NVDA", "name_zh": "NVIDIA 輝達", "role": "AI GPU 算力核心", "target_weight_pct": 25.0},
            {"symbol": "AVGO", "name_zh": "Broadcom 博通", "role": "客製化 ASIC／高速網通", "target_weight_pct": 25.0},
            {"symbol": "TSM", "name_zh": "台積電 ADR", "role": "亞利桑那先進製程代工", "target_weight_pct": 20.0},
            {"symbol": "AMAT", "name_zh": "Applied Materials 應材", "role": "美國半導體設備龍頭", "target_weight_pct": 15.0},
            {"symbol": "TXN", "name_zh": "Texas Instruments 德儀", "role": "美國本土類比／工控晶片", "target_weight_pct": 15.0},
        ],
    },
    {
        "id": "bipartisan_defense",
        "suggested_ticker": "USDEF",
        "name": "美國國防航太與軍工現代化 ETF",
        "category_badge": "NDAA 國防預算共識",
        "bipartisan_thesis": (
            "年度《國防授權法 (NDAA)》逾六十年跨黨派壓倒性通過；美軍彈藥回補、防空飛彈、"
            "太空衛星與無人系統升級具長期高能見度政府訂單。"
        ),
        "recommended_min_budget_usd": 4000.0,
        "constituents": [
            {"symbol": "RTX", "name_zh": "RTX 雷神航太", "role": "防空飛彈與航太引擎", "target_weight_pct": 25.0},
            {"symbol": "LMT", "name_zh": "Lockheed Martin 洛克希德", "role": "F-35 與國防主承包商", "target_weight_pct": 25.0},
            {"symbol": "GD", "name_zh": "General Dynamics 通用動力", "role": "核潛艦與國防系統", "target_weight_pct": 20.0},
            {"symbol": "NOC", "name_zh": "Northrop Grumman 諾格", "role": "太空防禦與戰略轟炸機", "target_weight_pct": 15.0},
            {"symbol": "LHX", "name_zh": "L3Harris 國防通訊", "role": "戰術通訊與電戰感測", "target_weight_pct": 15.0},
        ],
    },
    {
        "id": "bipartisan_power_grid",
        "suggested_ticker": "USGRID",
        "name": "美國電網升級與核能 AI 電力 ETF",
        "category_badge": "電網＋核能兩黨共識",
        "bipartisan_thesis": (
            "結合《兩黨基建法 (IIJA)》電網現代化與兩黨高票通過的《ADVANCE 核能法案》，"
            "加上 AI 資料中心用電爆發，電力設備、輸電工程與核能發電成為跨黨派剛需。"
        ),
        "recommended_min_budget_usd": 3000.0,
        "constituents": [
            {"symbol": "ETN", "name_zh": "Eaton 伊頓電力", "role": "變壓器與資料中心配電", "target_weight_pct": 25.0},
            {"symbol": "GEV", "name_zh": "GE Vernova 奇異能源", "role": "燃氣渦輪與高壓電網", "target_weight_pct": 25.0},
            {"symbol": "CEG", "name_zh": "Constellation 美國核電", "role": "美國最大無碳核電商", "target_weight_pct": 20.0},
            {"symbol": "PWR", "name_zh": "Quanta Services 電網工程", "role": "美國高壓輸電網施工龍頭", "target_weight_pct": 15.0},
            {"symbol": "NEE", "name_zh": "NextEra Energy 電力公用", "role": "最大電力與儲能公用事業", "target_weight_pct": 15.0},
        ],
    },
    {
        "id": "bipartisan_cyber",
        "suggested_ticker": "USCYB",
        "name": "美國國家級資安與零信任防禦 ETF",
        "category_badge": "CISA 國安資安共識",
        "bipartisan_thesis": (
            "關鍵基礎設施防駭、聯邦政府零信任架構升級與防範國家級網攻為美國兩黨少數完全無歧見領域，"
            "企業與公部門資安預算具備高度抗景氣循環特性。"
        ),
        "recommended_min_budget_usd": 3000.0,
        "constituents": [
            {"symbol": "PANW", "name_zh": "Palo Alto 網安龍頭", "role": "平台化企業與雲端安全", "target_weight_pct": 25.0},
            {"symbol": "CRWD", "name_zh": "CrowdStrike 端點防禦", "role": "AI 端點威脅即時偵測", "target_weight_pct": 25.0},
            {"symbol": "FTNT", "name_zh": "Fortinet 企業防火牆", "role": "高效能網路安全設備", "target_weight_pct": 20.0},
            {"symbol": "ZS", "name_zh": "Zscaler 零信任雲安", "role": "聯邦認證零信任存取", "target_weight_pct": 15.0},
            {"symbol": "NET", "name_zh": "Cloudflare 邊緣安全", "role": "全球邊緣網路與 DDoS 防護", "target_weight_pct": 15.0},
        ],
    },
    {
        "id": "bipartisan_infra",
        "suggested_ticker": "USINFRA",
        "name": "美國本土基建與製造業回流 ETF",
        "category_badge": "IIJA 基建＋製造回流",
        "bipartisan_thesis": (
            "美國老舊橋梁道路翻修、工業自動化與關鍵製造供應鏈回流受兩黨共同推動，"
            "本土重工機具、建材骨料、自動化系統與電爐鋼廠直接受惠長期資本支出。"
        ),
        "recommended_min_budget_usd": 3000.0,
        "constituents": [
            {"symbol": "CAT", "name_zh": "Caterpillar 開拓重工", "role": "基建與能源重型機械", "target_weight_pct": 25.0},
            {"symbol": "HON", "name_zh": "Honeywell 漢威自動化", "role": "工業自動化與航太控制", "target_weight_pct": 20.0},
            {"symbol": "DE", "name_zh": "Deere 強鹿智慧機具", "role": "精準農業與建築工程設備", "target_weight_pct": 20.0},
            {"symbol": "VMC", "name_zh": "Vulcan Materials 建材", "role": "美國最大基建骨料供應商", "target_weight_pct": 20.0},
            {"symbol": "NUE", "name_zh": "Nucor 美國低碳鋼廠", "role": "美國最大本土電爐鋼鐵", "target_weight_pct": 15.0},
        ],
    },
    {
        "id": "bipartisan_health_bio",
        "suggested_ticker": "USBIO",
        "name": "美國生技醫藥與供應鏈自主 ETF",
        "category_badge": "醫藥自主＋高齡剛需",
        "bipartisan_thesis": (
            "美國跨黨派支持《生物安全法案 (BIOSECURE)》強化本土生技研發與製藥供應鏈安全，"
            "結合人口高齡化與新藥研發剛需，兼顧防禦性現金流與成長動能。"
        ),
        "recommended_min_budget_usd": 2500.0,
        "constituents": [
            {"symbol": "ABBV", "name_zh": "AbbVie 艾伯維製藥", "role": "免疫學與創新新藥龍頭", "target_weight_pct": 25.0},
            {"symbol": "JNJ", "name_zh": "Johnson & Johnson 嬌生", "role": "醫療器材與生物製藥", "target_weight_pct": 20.0},
            {"symbol": "MRK", "name_zh": "Merck 默沙東", "role": "腫瘤免疫療法全球領先", "target_weight_pct": 20.0},
            {"symbol": "DHR", "name_zh": "Danaher 生技製程", "role": "美國生技設備與精準診斷", "target_weight_pct": 20.0},
            {"symbol": "AMGN", "name_zh": "Amgen 安進生技", "role": "美國大型生技製藥先驅", "target_weight_pct": 15.0},
        ],
    },
    {
        "id": "us_ai_infra_cashcow",
        "suggested_ticker": "USAII",
        "name": "美國 AI 基礎設施高毛利現金牛 ETF",
        "category_badge": "AI 基建現金牛",
        "bipartisan_thesis": (
            "嚴選高毛利、強自由現金流且極低政府依賴之全球商業 AI 基礎設施龍頭，"
            "以穩定本業獲利自給自足擴張 AI 算力、雲端、高速網通、先進製程檢測與機櫃互連第二成長曲線"
            "（單次約 $2,000 USD 即可一次買齊全籃）。"
        ),
        "recommended_min_budget_usd": 2000.0,
        "constituents": [
            {"symbol": "AVGO", "name_zh": "Broadcom 博通", "role": "客製 AI ASIC／高速網通／VMware 訂閱", "target_weight_pct": 18.0},
            {"symbol": "GOOGL", "name_zh": "Alphabet (Google)", "role": "搜尋廣告現金牛＋AI 雲與 TPU", "target_weight_pct": 17.0},
            {"symbol": "NVDA", "name_zh": "NVIDIA 輝達", "role": "AI GPU／NVLink 網路與機器人平台", "target_weight_pct": 16.0},
            {"symbol": "AMZN", "name_zh": "Amazon 亞馬遜", "role": "AWS 雲端＋廣告現金牛與自研晶片", "target_weight_pct": 15.0},
            {"symbol": "ANET", "name_zh": "Arista 網路", "role": "零負債 AI 資料中心高速乙太網交換器", "target_weight_pct": 12.0},
            {"symbol": "KLAC", "name_zh": "KLA 科磊", "role": "半導體先進製程與 CoWoS 檢測龍頭", "target_weight_pct": 11.0},
            {"symbol": "APH", "name_zh": "Amphenol 安費諾", "role": "AI 機櫃高速銅纜／光互連與連接器", "target_weight_pct": 11.0},
        ],
    },
]

BIPARTISAN_THEMES_BY_ID: dict[str, dict[str, Any]] = {t["id"]: t for t in BIPARTISAN_ETF_THEMES}

# ---------- Taiwan Stock (TWSE / TPEx) Custom Thematic ETF Templates ----------

TW_ETF_CONSTITUENT_FALLBACK_QUOTES: dict[str, dict[str, Any]] = {
    # TW Theme 1: AI 半導體與先進封裝供應鏈
    "2330": {"name_zh": "台積電", "price": 1050.0, "high_52w": 1160.0, "low_52w": 780.0},
    "2454": {"name_zh": "聯發科", "price": 1380.0, "high_52w": 1550.0, "low_52w": 1050.0},
    "3711": {"name_zh": "日月光投控", "price": 165.0, "high_52w": 185.0, "low_52w": 130.0},
    "3034": {"name_zh": "聯詠", "price": 520.0, "high_52w": 635.0, "low_52w": 450.0},
    "2379": {"name_zh": "瑞昱", "price": 530.0, "high_52w": 590.0, "low_52w": 440.0},
    # TW Theme 2: AI 伺服器、散熱與資料中心電力
    "2317": {"name_zh": "鴻海", "price": 198.0, "high_52w": 234.5, "low_52w": 145.0},
    "2382": {"name_zh": "廣達", "price": 292.0, "high_52w": 345.0, "low_52w": 230.0},
    "2308": {"name_zh": "台達電", "price": 410.0, "high_52w": 440.0, "low_52w": 315.0},
    "3231": {"name_zh": "緯創", "price": 112.0, "high_52w": 132.0, "low_52w": 92.0},
    "2345": {"name_zh": "智邦", "price": 680.0, "high_52w": 760.0, "low_52w": 460.0},
    # TW Theme 3: 台股高股息現金流核心籃子
    "0056": {"name_zh": "元大高股息", "price": 37.50, "high_52w": 42.50, "low_52w": 33.50},
    "00878": {"name_zh": "國泰永續高股息", "price": 22.80, "high_52w": 24.50, "low_52w": 20.50},
    "00919": {"name_zh": "群益台灣精選高息", "price": 23.60, "high_52w": 27.00, "low_52w": 21.50},
    "00713": {"name_zh": "元大台灣高息低波", "price": 55.20, "high_52w": 59.00, "low_52w": 50.50},
    # TW Theme 4: 台灣權值金融與電信防禦現金流
    "2412": {"name_zh": "中華電", "price": 124.5, "high_52w": 129.0, "low_52w": 118.0},
    "2881": {"name_zh": "富邦金", "price": 91.5, "high_52w": 96.0, "low_52w": 68.0},
    "2882": {"name_zh": "國泰金", "price": 67.5, "high_52w": 72.0, "low_52w": 48.0},
    "2886": {"name_zh": "兆豐金", "price": 40.2, "high_52w": 43.0, "low_52w": 36.5},
    "2891": {"name_zh": "中信金", "price": 38.5, "high_52w": 41.5, "low_52w": 30.0},
    # TW Theme 5: 台灣 AI 基礎設施高毛利現金牛
    "2360": {"name_zh": "致茂", "price": 1135.0, "high_52w": 1250.0, "low_52w": 320.0},
    "2059": {"name_zh": "川湖", "price": 6455.0, "high_52w": 6800.0, "low_52w": 1400.0},
    "2383": {"name_zh": "台光電", "price": 4045.0, "high_52w": 4300.0, "low_52w": 520.0},
    "3017": {"name_zh": "奇鋐", "price": 2595.0, "high_52w": 2800.0, "low_52w": 580.0},
    "3533": {"name_zh": "嘉澤", "price": 1520.0, "high_52w": 1800.0, "low_52w": 1100.0},
}

TW_ETF_THEMES: list[dict[str, Any]] = [
    {
        "id": "tw_ai_semi",
        "suggested_ticker": "TWSEMI",
        "name": "台灣 AI 半導體與先進封裝 ETF",
        "category_badge": "台股半導體核心",
        "bipartisan_thesis": (
            "聚焦台灣最具全球護城河之先進晶圓代工、AI 晶片設計與 CoWoS 先進封測龍頭，"
            "全籃子支援盤中零股（1~999 股）與整股透明對應，直接掌握全球 AI 算力硬體紅利。"
        ),
        "recommended_min_budget_usd": 50000.0,
        "constituents": [
            {"symbol": "2330", "name_zh": "台積電", "role": "全球先進製程與 CoWoS 龍頭", "target_weight_pct": 35.0},
            {"symbol": "2454", "name_zh": "聯發科", "role": "邊緣 AI 與雲端 ASIC 設計", "target_weight_pct": 25.0},
            {"symbol": "3711", "name_zh": "日月光投控", "role": "先進封裝與測試龍頭", "target_weight_pct": 15.0},
            {"symbol": "3034", "name_zh": "聯詠", "role": "顯示驅動與高速介面 IC", "target_weight_pct": 12.5},
            {"symbol": "2379", "name_zh": "瑞昱", "role": "高速網通與 Wi-Fi 7 晶片", "target_weight_pct": 12.5},
        ],
    },
    {
        "id": "tw_ai_server_power",
        "suggested_ticker": "TWAISRV",
        "name": "台灣 AI 伺服器與資料中心電源 ETF",
        "category_badge": "AI 機櫃＋電力散熱",
        "bipartisan_thesis": (
            "涵蓋 NVIDIA GB200/GB300 伺服器組裝主力、資料中心高瓦數電源管理與高速交換器核心廠商，"
            "直接受惠美系四大雲端巨頭（CSP）資本支出擴張周期。"
        ),
        "recommended_min_budget_usd": 50000.0,
        "constituents": [
            {"symbol": "2317", "name_zh": "鴻海", "role": "AI 伺服器機櫃組裝龍頭", "target_weight_pct": 25.0},
            {"symbol": "2382", "name_zh": "廣達", "role": "雲端 AI 伺服器主力", "target_weight_pct": 25.0},
            {"symbol": "2308", "name_zh": "台達電", "role": "資料中心電源與液冷散熱", "target_weight_pct": 20.0},
            {"symbol": "3231", "name_zh": "緯創", "role": "GPU 基板與伺服器供應商", "target_weight_pct": 15.0},
            {"symbol": "2345", "name_zh": "智邦", "role": "800G 高速 AI 網通交換器", "target_weight_pct": 15.0},
        ],
    },
    {
        "id": "tw_high_dividend",
        "suggested_ticker": "TWDIV",
        "name": "台股高股息月月配核心組合 ETF",
        "category_badge": "高股息＋低波動",
        "bipartisan_thesis": (
            "組合四檔台股人氣季配息 ETF，錯開配息月份打造穩健現金流，同時兼具低波動防禦因子"
            "（ETF 賣出證交稅僅 0.1%，且支援盤中零股低消 NT$1 小額滾存）。"
        ),
        "recommended_min_budget_usd": 30000.0,
        "constituents": [
            {"symbol": "0056", "name_zh": "元大高股息", "role": "預測殖利率精選", "target_weight_pct": 25.0},
            {"symbol": "00878", "name_zh": "國泰永續高股息", "role": "ESG 穩健配息核心", "target_weight_pct": 25.0},
            {"symbol": "00919", "name_zh": "群益台灣精選高息", "role": "高殖利率動能配置", "target_weight_pct": 25.0},
            {"symbol": "00713", "name_zh": "元大台灣高息低波", "role": "低波動抗跌防禦因子", "target_weight_pct": 25.0},
        ],
    },
    {
        "id": "tw_defensive_fin",
        "suggested_ticker": "TWFIN",
        "name": "台灣權值金融與電信防禦 ETF",
        "category_badge": "金控＋電信穩健配息",
        "bipartisan_thesis": (
            "以台灣龍頭電信與大型金控為主體，兼具抗通膨定價權、高股利配發與低波動特性，"
            "適合作為科技部位之外的防禦性資產平衡配置。"
        ),
        "recommended_min_budget_usd": 40000.0,
        "constituents": [
            {"symbol": "2412", "name_zh": "中華電", "role": "電信龍頭防禦定海神針", "target_weight_pct": 25.0},
            {"symbol": "2881", "name_zh": "富邦金", "role": "壽險＋銀行獲利龍頭", "target_weight_pct": 20.0},
            {"symbol": "2882", "name_zh": "國泰金", "role": "大型壽險與資產管理", "target_weight_pct": 20.0},
            {"symbol": "2886", "name_zh": "兆豐金", "role": "官股外匯銀行龍頭", "target_weight_pct": 20.0},
            {"symbol": "2891", "name_zh": "中信金", "role": "消金與財富管理龍頭", "target_weight_pct": 15.0},
        ],
    },
    {
        "id": "tw_ai_infra_cashcow",
        "suggested_ticker": "TWAII",
        "name": "台灣 AI 基礎設施高毛利現金牛 ETF",
        "category_badge": "高毛利 AI 基建",
        "bipartisan_thesis": (
            "避開低毛利組裝代工，嚴選毛利率 32%~86%、本業現金流充沛且 100% 面向全球商業客戶之台股 AI 基礎設施核心龍頭，"
            "涵蓋先進代工封裝、高壓供電、液冷散熱、晶片測試、機櫃滑軌、高階銅箔基板與高速連接器。"
        ),
        "recommended_min_budget_usd": 55000.0,
        "constituents": [
            {"symbol": "2330", "name_zh": "台積電", "role": "先進晶圓代工與 CoWoS／矽光子", "target_weight_pct": 22.0},
            {"symbol": "2308", "name_zh": "台達電", "role": "AI 資料中心 HVDC 供電與液冷整櫃", "target_weight_pct": 18.0},
            {"symbol": "2360", "name_zh": "致茂", "role": "高毛利量測儀器與 AI 晶片系統測試", "target_weight_pct": 14.0},
            {"symbol": "2059", "name_zh": "川湖", "role": "AI 高負重與液冷機櫃專利滑軌", "target_weight_pct": 13.0},
            {"symbol": "2383", "name_zh": "台光電", "role": "AI 伺服器 M7~M9 高階無鹵素 CCL", "target_weight_pct": 12.0},
            {"symbol": "3017", "name_zh": "奇鋐", "role": "AI 伺服器液冷板與 CDU 液冷整組", "target_weight_pct": 11.0},
            {"symbol": "3533", "name_zh": "嘉澤", "role": "AI 高速 CPU 插槽與液冷快接頭", "target_weight_pct": 10.0},
        ],
    },
]

TW_ETF_THEMES_BY_ID: dict[str, dict[str, Any]] = {t["id"]: t for t in TW_ETF_THEMES}
