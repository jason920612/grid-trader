// GridTrader route C - M4-C1 custom-ETF theme catalogs (see etf_themes.hpp).
#include "engine/etf/etf_themes.hpp"

#include "engine/bot_rules.hpp"
#include "engine/etf/etf_common.hpp"

#include <array>
#include <stdexcept>

namespace gt::engine::etf {
namespace {

// Literal rows parsed once into fixed point (the decimal text is the Python source verbatim).
struct QuoteRow {
    std::string_view symbol, name_zh, price, high, low;
};
struct ConstRow {
    std::string_view symbol, name_zh, role, weight;
};
struct ThemeRow {
    std::string_view id, ticker, name, badge, thesis, min_budget;
    std::vector<ConstRow> constituents;
};

constexpr std::array<QuoteRow, 35> kUsQuotes{{
    // Theme 1: AI Semiconductors & CHIPS Act
    {"NVDA", "NVIDIA 輝達", "138.50", "153.13", "86.62"},
    {"AVGO", "Broadcom 博通", "176.20", "251.88", "128.50"},
    {"TSM", "台積電 ADR", "192.40", "226.40", "134.25"},
    {"AMAT", "Applied Materials 應材", "178.60", "255.89", "158.90"},
    {"TXN", "Texas Instruments 德儀", "194.30", "220.39", "158.12"},
    // Theme 2: US Defense & Aerospace Modernization (NDAA)
    {"RTX", "RTX 雷神航太", "124.80", "136.17", "89.20"},
    {"LMT", "Lockheed Martin 洛克希德", "488.50", "618.95", "418.88"},
    {"GD", "General Dynamics 通用動力", "274.20", "316.90", "245.10"},
    {"NOC", "Northrop Grumman 諾格", "476.40", "555.57", "424.50"},
    {"LHX", "L3Harris 國防通訊", "222.60", "265.74", "193.20"},
    // Theme 3: US Power Grid, Nuclear & AI Energy Infrastructure
    {"ETN", "Eaton 伊頓電力", "332.40", "379.99", "238.15"},
    {"GEV", "GE Vernova 奇異能源", "342.10", "447.50", "140.00"},
    {"CEG", "Constellation 美國核電", "258.70", "352.00", "155.60"},
    {"PWR", "Quanta Services 電網工程", "318.90", "365.88", "227.10"},
    {"NEE", "NextEra Energy 電力公用", "74.60", "86.10", "55.60"},
    // Theme 4: National Cybersecurity & Zero-Trust Cloud Defense
    {"PANW", "Palo Alto 網安龍頭", "192.80", "208.39", "130.04"},
    {"CRWD", "CrowdStrike 端點防禦", "356.40", "455.59", "200.81"},
    {"FTNT", "Fortinet 企業防火牆", "98.50", "114.82", "54.57"},
    {"ZS", "Zscaler 零信任雲安", "204.20", "259.61", "153.45"},
    {"NET", "Cloudflare 邊緣安全", "118.40", "177.37", "66.24"},
    // Theme 5: US Domestic Infrastructure & Manufacturing Reshoring (IIJA)
    {"CAT", "Caterpillar 開拓重工", "382.50", "418.50", "307.05"},
    {"HON", "Honeywell 漢威工業自動化", "224.10", "242.77", "189.20"},
    {"DE", "Deere 強鹿智慧機具", "438.20", "515.05", "340.26"},
    {"VMC", "Vulcan Materials 基建建材", "268.40", "298.31", "215.10"},
    {"NUE", "Nucor 美國低碳鋼廠", "142.30", "203.00", "112.40"},
    // Theme 6: US Biopharma Supply Chain & Healthcare Innovation
    {"ABBV", "AbbVie 艾伯維製藥", "184.60", "216.66", "153.58"},
    {"JNJ", "Johnson & Johnson 嬌生", "156.20", "169.99", "140.68"},
    {"MRK", "Merck 默沙東腫瘤藥", "99.40", "134.63", "84.10"},
    {"DHR", "Danaher 生技製程設備", "236.80", "281.70", "195.40"},
    {"AMGN", "Amgen 安進生技", "284.50", "346.85", "253.30"},
    // Theme 7: US AI Infrastructure High-Margin Cash Cows
    {"GOOGL", "Alphabet (Google)", "287.75", "315.00", "165.00"},
    {"AMZN", "Amazon 亞馬遜", "255.26", "270.00", "175.00"},
    {"ANET", "Arista 網路", "191.20", "210.00", "95.00"},
    {"KLAC", "KLA 科磊", "140.18", "165.00", "90.00"},
    {"APH", "Amphenol 安費諾", "76.15", "85.00", "55.00"},
}};

constexpr std::array<QuoteRow, 24> kTwQuotes{{
    // TW Theme 1: AI 半導體與先進封裝供應鏈
    {"2330", "台積電", "1050.0", "1160.0", "780.0"},
    {"2454", "聯發科", "1380.0", "1550.0", "1050.0"},
    {"3711", "日月光投控", "165.0", "185.0", "130.0"},
    {"3034", "聯詠", "520.0", "635.0", "450.0"},
    {"2379", "瑞昱", "530.0", "590.0", "440.0"},
    // TW Theme 2: AI 伺服器、散熱與資料中心電力
    {"2317", "鴻海", "198.0", "234.5", "145.0"},
    {"2382", "廣達", "292.0", "345.0", "230.0"},
    {"2308", "台達電", "410.0", "440.0", "315.0"},
    {"3231", "緯創", "112.0", "132.0", "92.0"},
    {"2345", "智邦", "680.0", "760.0", "460.0"},
    // TW Theme 3: 台股高股息現金流核心籃子
    {"0056", "元大高股息", "37.50", "42.50", "33.50"},
    {"00878", "國泰永續高股息", "22.80", "24.50", "20.50"},
    {"00919", "群益台灣精選高息", "23.60", "27.00", "21.50"},
    {"00713", "元大台灣高息低波", "55.20", "59.00", "50.50"},
    // TW Theme 4: 台灣權值金融與電信防禦現金流
    {"2412", "中華電", "124.5", "129.0", "118.0"},
    {"2881", "富邦金", "91.5", "96.0", "68.0"},
    {"2882", "國泰金", "67.5", "72.0", "48.0"},
    {"2886", "兆豐金", "40.2", "43.0", "36.5"},
    {"2891", "中信金", "38.5", "41.5", "30.0"},
    // TW Theme 5: 台灣 AI 基礎設施高毛利現金牛
    {"2360", "致茂", "1135.0", "1250.0", "320.0"},
    {"2059", "川湖", "6455.0", "6800.0", "1400.0"},
    {"2383", "台光電", "4045.0", "4300.0", "520.0"},
    {"3017", "奇鋐", "2595.0", "2800.0", "580.0"},
    {"3533", "嘉澤", "1520.0", "1800.0", "1100.0"},
}};

std::vector<ThemeRow> us_rows() {
    return {
        {"bipartisan_chips", "USCHIPS", "美國半導體與 AI 算力自主 ETF", "CHIPS 法案共識",
         "美國兩黨在《晶片與科學法案 (CHIPS Act)》與 AI 算力國家安全具高度共識，"
         "長期以稅賦抵減與補助扶植本土先進製程、AI 晶片設計與設備供應鏈。",
         "2000.0",
         {{"NVDA", "NVIDIA 輝達", "AI GPU 算力核心", "25.0"},
          {"AVGO", "Broadcom 博通", "客製化 ASIC／高速網通", "25.0"},
          {"TSM", "台積電 ADR", "亞利桑那先進製程代工", "20.0"},
          {"AMAT", "Applied Materials 應材", "美國半導體設備龍頭", "15.0"},
          {"TXN", "Texas Instruments 德儀", "美國本土類比／工控晶片", "15.0"}}},
        {"bipartisan_defense", "USDEF", "美國國防航太與軍工現代化 ETF", "NDAA 國防預算共識",
         "年度《國防授權法 (NDAA)》逾六十年跨黨派壓倒性通過；美軍彈藥回補、防空飛彈、"
         "太空衛星與無人系統升級具長期高能見度政府訂單。",
         "4000.0",
         {{"RTX", "RTX 雷神航太", "防空飛彈與航太引擎", "25.0"},
          {"LMT", "Lockheed Martin 洛克希德", "F-35 與國防主承包商", "25.0"},
          {"GD", "General Dynamics 通用動力", "核潛艦與國防系統", "20.0"},
          {"NOC", "Northrop Grumman 諾格", "太空防禦與戰略轟炸機", "15.0"},
          {"LHX", "L3Harris 國防通訊", "戰術通訊與電戰感測", "15.0"}}},
        {"bipartisan_power_grid", "USGRID", "美國電網升級與核能 AI 電力 ETF", "電網＋核能兩黨共識",
         "結合《兩黨基建法 (IIJA)》電網現代化與兩黨高票通過的《ADVANCE 核能法案》，"
         "加上 AI 資料中心用電爆發，電力設備、輸電工程與核能發電成為跨黨派剛需。",
         "3000.0",
         {{"ETN", "Eaton 伊頓電力", "變壓器與資料中心配電", "25.0"},
          {"GEV", "GE Vernova 奇異能源", "燃氣渦輪與高壓電網", "25.0"},
          {"CEG", "Constellation 美國核電", "美國最大無碳核電商", "20.0"},
          {"PWR", "Quanta Services 電網工程", "美國高壓輸電網施工龍頭", "15.0"},
          {"NEE", "NextEra Energy 電力公用", "最大電力與儲能公用事業", "15.0"}}},
        {"bipartisan_cyber", "USCYB", "美國國家級資安與零信任防禦 ETF", "CISA 國安資安共識",
         "關鍵基礎設施防駭、聯邦政府零信任架構升級與防範國家級網攻為美國兩黨少數完全無歧見領域，"
         "企業與公部門資安預算具備高度抗景氣循環特性。",
         "3000.0",
         {{"PANW", "Palo Alto 網安龍頭", "平台化企業與雲端安全", "25.0"},
          {"CRWD", "CrowdStrike 端點防禦", "AI 端點威脅即時偵測", "25.0"},
          {"FTNT", "Fortinet 企業防火牆", "高效能網路安全設備", "20.0"},
          {"ZS", "Zscaler 零信任雲安", "聯邦認證零信任存取", "15.0"},
          {"NET", "Cloudflare 邊緣安全", "全球邊緣網路與 DDoS 防護", "15.0"}}},
        {"bipartisan_infra", "USINFRA", "美國本土基建與製造業回流 ETF", "IIJA 基建＋製造回流",
         "美國老舊橋梁道路翻修、工業自動化與關鍵製造供應鏈回流受兩黨共同推動，"
         "本土重工機具、建材骨料、自動化系統與電爐鋼廠直接受惠長期資本支出。",
         "3000.0",
         {{"CAT", "Caterpillar 開拓重工", "基建與能源重型機械", "25.0"},
          {"HON", "Honeywell 漢威自動化", "工業自動化與航太控制", "20.0"},
          {"DE", "Deere 強鹿智慧機具", "精準農業與建築工程設備", "20.0"},
          {"VMC", "Vulcan Materials 建材", "美國最大基建骨料供應商", "20.0"},
          {"NUE", "Nucor 美國低碳鋼廠", "美國最大本土電爐鋼鐵", "15.0"}}},
        {"bipartisan_health_bio", "USBIO", "美國生技醫藥與供應鏈自主 ETF", "醫藥自主＋高齡剛需",
         "美國跨黨派支持《生物安全法案 (BIOSECURE)》強化本土生技研發與製藥供應鏈安全，"
         "結合人口高齡化與新藥研發剛需，兼顧防禦性現金流與成長動能。",
         "2500.0",
         {{"ABBV", "AbbVie 艾伯維製藥", "免疫學與創新新藥龍頭", "25.0"},
          {"JNJ", "Johnson & Johnson 嬌生", "醫療器材與生物製藥", "20.0"},
          {"MRK", "Merck 默沙東", "腫瘤免疫療法全球領先", "20.0"},
          {"DHR", "Danaher 生技製程", "美國生技設備與精準診斷", "20.0"},
          {"AMGN", "Amgen 安進生技", "美國大型生技製藥先驅", "15.0"}}},
        {"us_ai_infra_cashcow", "USAII", "美國 AI 基礎設施高毛利現金牛 ETF", "AI 基建現金牛",
         "嚴選高毛利、強自由現金流且極低政府依賴之全球商業 AI 基礎設施龍頭，"
         "以穩定本業獲利自給自足擴張 AI 算力、雲端、高速網通、先進製程檢測與機櫃互連第二成長曲線"
         "（單次約 $2,000 USD 即可一次買齊全籃）。",
         "2000.0",
         {{"AVGO", "Broadcom 博通", "客製 AI ASIC／高速網通／VMware 訂閱", "18.0"},
          {"GOOGL", "Alphabet (Google)", "搜尋廣告現金牛＋AI 雲與 TPU", "17.0"},
          {"NVDA", "NVIDIA 輝達", "AI GPU／NVLink 網路與機器人平台", "16.0"},
          {"AMZN", "Amazon 亞馬遜", "AWS 雲端＋廣告現金牛與自研晶片", "15.0"},
          {"ANET", "Arista 網路", "零負債 AI 資料中心高速乙太網交換器", "12.0"},
          {"KLAC", "KLA 科磊", "半導體先進製程與 CoWoS 檢測龍頭", "11.0"},
          {"APH", "Amphenol 安費諾", "AI 機櫃高速銅纜／光互連與連接器", "11.0"}}},
    };
}

std::vector<ThemeRow> tw_rows() {
    return {
        {"tw_ai_semi", "TWSEMI", "台灣 AI 半導體與先進封裝 ETF", "台股半導體核心",
         "聚焦台灣最具全球護城河之先進晶圓代工、AI 晶片設計與 CoWoS 先進封測龍頭，"
         "全籃子支援盤中零股（1~999 股）與整股透明對應，直接掌握全球 AI 算力硬體紅利。",
         "50000.0",
         {{"2330", "台積電", "全球先進製程與 CoWoS 龍頭", "35.0"},
          {"2454", "聯發科", "邊緣 AI 與雲端 ASIC 設計", "25.0"},
          {"3711", "日月光投控", "先進封裝與測試龍頭", "15.0"},
          {"3034", "聯詠", "顯示驅動與高速介面 IC", "12.5"},
          {"2379", "瑞昱", "高速網通與 Wi-Fi 7 晶片", "12.5"}}},
        {"tw_ai_server_power", "TWAISRV", "台灣 AI 伺服器與資料中心電源 ETF", "AI 機櫃＋電力散熱",
         "涵蓋 NVIDIA GB200/GB300 伺服器組裝主力、資料中心高瓦數電源管理與高速交換器核心廠商，"
         "直接受惠美系四大雲端巨頭（CSP）資本支出擴張周期。",
         "50000.0",
         {{"2317", "鴻海", "AI 伺服器機櫃組裝龍頭", "25.0"},
          {"2382", "廣達", "雲端 AI 伺服器主力", "25.0"},
          {"2308", "台達電", "資料中心電源與液冷散熱", "20.0"},
          {"3231", "緯創", "GPU 基板與伺服器供應商", "15.0"},
          {"2345", "智邦", "800G 高速 AI 網通交換器", "15.0"}}},
        {"tw_high_dividend", "TWDIV", "台股高股息月月配核心組合 ETF", "高股息＋低波動",
         "組合四檔台股人氣季配息 ETF，錯開配息月份打造穩健現金流，同時兼具低波動防禦因子"
         "（ETF 賣出證交稅僅 0.1%，且支援盤中零股低消 NT$1 小額滾存）。",
         "30000.0",
         {{"0056", "元大高股息", "預測殖利率精選", "25.0"},
          {"00878", "國泰永續高股息", "ESG 穩健配息核心", "25.0"},
          {"00919", "群益台灣精選高息", "高殖利率動能配置", "25.0"},
          {"00713", "元大台灣高息低波", "低波動抗跌防禦因子", "25.0"}}},
        {"tw_defensive_fin", "TWFIN", "台灣權值金融與電信防禦 ETF", "金控＋電信穩健配息",
         "以台灣龍頭電信與大型金控為主體，兼具抗通膨定價權、高股利配發與低波動特性，"
         "適合作為科技部位之外的防禦性資產平衡配置。",
         "40000.0",
         {{"2412", "中華電", "電信龍頭防禦定海神針", "25.0"},
          {"2881", "富邦金", "壽險＋銀行獲利龍頭", "20.0"},
          {"2882", "國泰金", "大型壽險與資產管理", "20.0"},
          {"2886", "兆豐金", "官股外匯銀行龍頭", "20.0"},
          {"2891", "中信金", "消金與財富管理龍頭", "15.0"}}},
        {"tw_ai_infra_cashcow", "TWAII", "台灣 AI 基礎設施高毛利現金牛 ETF", "高毛利 AI 基建",
         "避開低毛利組裝代工，嚴選毛利率 32%~86%、本業現金流充沛且 100% 面向全球商業客戶之台股 AI 基礎設施核心龍頭，"
         "涵蓋先進代工封裝、高壓供電、液冷散熱、晶片測試、機櫃滑軌、高階銅箔基板與高速連接器。",
         "55000.0",
         {{"2330", "台積電", "先進晶圓代工與 CoWoS／矽光子", "22.0"},
          {"2308", "台達電", "AI 資料中心 HVDC 供電與液冷整櫃", "18.0"},
          {"2360", "致茂", "高毛利量測儀器與 AI 晶片系統測試", "14.0"},
          {"2059", "川湖", "AI 高負重與液冷機櫃專利滑軌", "13.0"},
          {"2383", "台光電", "AI 伺服器 M7~M9 高階無鹵素 CCL", "12.0"},
          {"3017", "奇鋐", "AI 伺服器液冷板與 CDU 液冷整組", "11.0"},
          {"3533", "嘉澤", "AI 高速 CPU 插槽與液冷快接頭", "10.0"}}},
    };
}

Px parse_px_or_throw(std::string_view s) {
    auto v = core::parse_px(s);
    if (!v) throw std::logic_error("etf_themes: bad price literal");
    return *v;
}

std::vector<EtfTheme> build(const std::vector<ThemeRow>& rows, core::Market m) {
    std::vector<EtfTheme> out;
    for (const auto& r : rows) {
        EtfTheme t;
        t.id = r.id;
        t.suggested_ticker = r.ticker;
        t.name = r.name;
        t.category_badge = r.badge;
        t.thesis = r.thesis;
        auto budget = core::parse_money(r.min_budget);
        if (!budget) throw std::logic_error("etf_themes: bad budget literal");
        t.recommended_min_budget = *budget;
        t.market = m;
        for (const auto& c : r.constituents) {
            auto w = core::parse_ratio(c.weight);
            if (!w) throw std::logic_error("etf_themes: bad weight literal");
            t.constituents.push_back({std::string(c.symbol), std::string(c.name_zh), std::string(c.role), *w});
        }
        out.push_back(std::move(t));
    }
    return out;
}

template <std::size_t N>
std::optional<FallbackQuote> find_quote(const std::array<QuoteRow, N>& table, std::string_view symbol) {
    for (const auto& r : table) {
        if (r.symbol == symbol) {
            return FallbackQuote{std::string(r.symbol), std::string(r.name_zh), parse_px_or_throw(r.price),
                                 parse_px_or_throw(r.high), parse_px_or_throw(r.low)};
        }
    }
    return std::nullopt;
}

}  // namespace

const std::vector<EtfTheme>& us_themes() {
    static const std::vector<EtfTheme> themes = build(us_rows(), core::Market::US);
    return themes;
}

const std::vector<EtfTheme>& tw_themes() {
    static const std::vector<EtfTheme> themes = build(tw_rows(), core::Market::TW);
    return themes;
}

const std::vector<EtfTheme>& themes_for(core::Market market) {
    return market == core::Market::TW ? tw_themes() : us_themes();
}

const EtfTheme* find_theme(std::string_view id) {
    for (const auto* list : {&tw_themes(), &us_themes()}) {
        for (const auto& t : *list) {
            if (t.id == id) return &t;
        }
    }
    return nullptr;
}

std::optional<FallbackQuote> us_fallback_quote(std::string_view symbol) { return find_quote(kUsQuotes, symbol); }

std::optional<FallbackQuote> fallback_quote(core::Market market, std::string_view symbol) {
    if (market == core::Market::TW) {
        if (auto q = find_quote(kTwQuotes, symbol)) return q;
    }
    return find_quote(kUsQuotes, symbol);
}

Json theme_json(const EtfTheme& theme) {
    Json j = Json::object();
    j["id"] = theme.id;
    j["suggested_ticker"] = theme.suggested_ticker;
    j["name"] = theme.name;
    j["category_badge"] = theme.category_badge;
    j["bipartisan_thesis"] = theme.thesis;
    j["recommended_min_budget_usd"] = money_json(theme.recommended_min_budget);
    Json cs = Json::array();
    for (const auto& c : theme.constituents) {
        Json r = Json::object();
        r["symbol"] = c.symbol;
        r["name_zh"] = c.name_zh;
        r["role"] = c.role;
        r["target_weight_pct"] = ratio_json(c.target_weight_pct);
        cs.push_back(std::move(r));
    }
    j["constituents"] = std::move(cs);
    return j;
}

Json themes_json(EngineContext& ctx) {
    const auto& catalog = themes_for(ctx.market());
    std::vector<std::string> syms;
    for (const auto& t : catalog) {
        for (const auto& c : t.constituents) syms.push_back(c.symbol);
    }
    const bool use_md_cache = ctx.profile().paper || !ctx.broker().is_healthy();
    try {
        ctx.broker().prefetch_quotes(syms);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "etf_theme_prefetch_failed", {{"error", std::string(e.what())}});
    }
    Json out = Json::array();
    for (const auto& t : catalog) {
        Json j = theme_json(t);
        j["market"] = std::string(core::to_string(ctx.market()));
        j["currency"] = std::string(ctx.profile().currency());
        // sum(w / 100 x change_pct): Ratio(percent) x Ratio(percent) / 100, rounded once to 2 dp
        WideAcc acc;
        Json rows = Json::array();
        std::size_t i = 0;
        for (const auto& c : t.constituents) {
            feeds::Quote q;
            if (use_md_cache && ctx.market_data() != nullptr) {
                q = ctx.market_data()->cached_or_fallback_quote(c.symbol);
            } else if (auto sq = safe_quote(ctx, c.symbol)) {
                q = *sq;
            } else {
                q.symbol = c.symbol;
                q.is_stale = true;
            }
            acc.add_product(c.target_weight_pct.raw(), q.change_pct.raw());
            Json r = j["constituents"][i++];
            r["current_price"] = px_json(q.price);
            r["change_pct"] = ratio_json(q.change_pct);
            r["is_stale"] = q.is_stale;
            rows.push_back(std::move(r));
        }
        // acc is in 1e-16 percent^2 units; / 100 -> percent at 1e-16; round to 2 dp (1e-2 = 1e14 units)
        const std::int64_t day_chg = acc.narrow(Ratio::kScale * 100 * 1'000'000, core::Round::HalfEven);
        j["day_change_pct"] = ratio_json(Ratio::from_raw(core::checked_mul(day_chg, 1'000'000)));
        j["constituents"] = std::move(rows);
        out.push_back(std::move(j));
    }
    return out;
}

}  // namespace gt::engine::etf
