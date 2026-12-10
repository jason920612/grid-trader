// GridTrader route C - Phase 2 curated TW flagship stock & ETF offline seed (~85 symbols; expanded to ~2,000+ live via TWSE/TPEx OpenAPI).
#include "market/feeds/screener_catalog.hpp"

#include <array>

namespace gt::feeds {
namespace {

struct TwSeed {
    const char* sym;
    const char* name;
    const char* sector;
    const char* asset_type;
    const char* exchange;
};

constexpr TwSeed kTwSeed[] = {
    // 熱門台股大盤、高股息、主題與債券 ETF
    {"0050", "元大台灣50", "ETF", "etf", "TWSE"},
    {"006208", "富邦台50", "ETF", "etf", "TWSE"},
    {"0056", "元大高股息", "ETF", "etf", "TWSE"},
    {"00878", "國泰永續高股息", "ETF", "etf", "TWSE"},
    {"00919", "群益台灣精選高息", "ETF", "etf", "TWSE"},
    {"00929", "復華台灣科技優息", "ETF", "etf", "TWSE"},
    {"00713", "元大台灣高息低波", "ETF", "etf", "TWSE"},
    {"00940", "元大台灣價值高息", "ETF", "etf", "TWSE"},
    {"00915", "凱基優選高股息30", "ETF", "etf", "TWSE"},
    {"00918", "大華優利高填息30", "ETF", "etf", "TWSE"},
    {"00881", "國泰台灣5G+", "ETF", "etf", "TWSE"},
    {"00891", "中信關鍵半導體", "ETF", "etf", "TWSE"},
    {"00900", "富邦特選高股息30", "ETF", "etf", "TWSE"},
    {"00757", "統一FANG+", "ETF", "etf", "TWSE"},
    {"00662", "富邦NASDAQ", "ETF", "etf", "TWSE"},
    {"00646", "元大S&P500", "ETF", "etf", "TWSE"},
    {"00830", "國泰費城半導體", "ETF", "etf", "TWSE"},
    {"00679B", "元大美債20年", "債券ETF", "etf", "TPEX"},
    {"00687B", "國泰20年美債", "債券ETF", "etf", "TPEX"},
    {"00937B", "群益ESG投等債20+", "債券ETF", "etf", "TPEX"},
    {"00720B", "元大投資級公司債", "債券ETF", "etf", "TPEX"},

    // 半導體業
    {"2330", "台積電", "半導體業", "stock", "TWSE"},
    {"2454", "聯發科", "半導體業", "stock", "TWSE"},
    {"3711", "日月光投控", "半導體業", "stock", "TWSE"},
    {"2303", "聯電", "半導體業", "stock", "TWSE"},
    {"3034", "聯詠", "半導體業", "stock", "TWSE"},
    {"2379", "瑞昱", "半導體業", "stock", "TWSE"},
    {"3661", "世芯-KY", "半導體業", "stock", "TWSE"},
    {"3443", "創意", "半導體業", "stock", "TWSE"},
    {"6415", "矽力*-KY", "半導體業", "stock", "TWSE"},
    {"5274", "信驊", "半導體業", "stock", "TPEX"},
    {"3529", "力旺", "半導體業", "stock", "TPEX"},
    {"5347", "世界", "半導體業", "stock", "TPEX"},
    {"6488", "環球晶", "半導體業", "stock", "TPEX"},
    {"2408", "南亞科", "半導體業", "stock", "TWSE"},
    {"2449", "京元電子", "半導體業", "stock", "TWSE"},
    {"3131", "弘塑", "半導體業", "stock", "TPEX"},

    // 電腦及週邊、AI 伺服器、電子零組件、其他電子
    {"2317", "鴻海", "其他電子業", "stock", "TWSE"},
    {"2382", "廣達", "電腦及週邊設備業", "stock", "TWSE"},
    {"2308", "台達電", "電子零組件業", "stock", "TWSE"},
    {"3231", "緯創", "電腦及週邊設備業", "stock", "TWSE"},
    {"6669", "緯穎", "電腦及週邊設備業", "stock", "TWSE"},
    {"2357", "華碩", "電腦及週邊設備業", "stock", "TWSE"},
    {"2376", "技嘉", "電腦及週邊設備業", "stock", "TWSE"},
    {"2356", "英業達", "電腦及週邊設備業", "stock", "TWSE"},
    {"2301", "光寶科", "電腦及週邊設備業", "stock", "TWSE"},
    {"2345", "智邦", "通信網路業", "stock", "TWSE"},
    {"3017", "奇鋐", "電腦及週邊設備業", "stock", "TWSE"},
    {"3324", "雙鴻", "電子零組件業", "stock", "TPEX"},
    {"2383", "台光電", "電子零組件業", "stock", "TWSE"},
    {"2327", "國巨", "電子零組件業", "stock", "TWSE"},
    {"3037", "欣興", "電子零組件業", "stock", "TWSE"},
    {"2368", "金像電", "電子零組件業", "stock", "TWSE"},
    {"2395", "研華", "電腦及週邊設備業", "stock", "TWSE"},
    {"3008", "大立光", "光電業", "stock", "TWSE"},
    {"2412", "中華電", "通信網路業", "stock", "TWSE"},
    {"3045", "台灣大", "通信網路業", "stock", "TWSE"},
    {"4904", "遠傳", "通信網路業", "stock", "TWSE"},

    // 金融保險業
    {"2881", "富邦金", "金融保險業", "stock", "TWSE"},
    {"2882", "國泰金", "金融保險業", "stock", "TWSE"},
    {"2891", "中信金", "金融保險業", "stock", "TWSE"},
    {"2886", "兆豐金", "金融保險業", "stock", "TWSE"},
    {"2884", "玉山金", "金融保險業", "stock", "TWSE"},
    {"2892", "第一金", "金融保險業", "stock", "TWSE"},
    {"2885", "元大金", "金融保險業", "stock", "TWSE"},
    {"2880", "華南金", "金融保險業", "stock", "TWSE"},
    {"5880", "合庫金", "金融保險業", "stock", "TWSE"},
    {"2890", "永豐金", "金融保險業", "stock", "TWSE"},
    {"2883", "凱基金", "金融保險業", "stock", "TWSE"},
    {"2887", "台新金", "金融保險業", "stock", "TWSE"},
    {"5871", "中租-KY", "其他", "stock", "TWSE"},
    {"5876", "上海商銀", "金融保險業", "stock", "TWSE"},

    // 航運、重電、傳產與生技
    {"2603", "長榮", "航運業", "stock", "TWSE"},
    {"2609", "陽明", "航運業", "stock", "TWSE"},
    {"2615", "萬海", "航運業", "stock", "TWSE"},
    {"2618", "長榮航", "航運業", "stock", "TWSE"},
    {"2610", "華航", "航運業", "stock", "TWSE"},
    {"1519", "華城", "電機機械", "stock", "TWSE"},
    {"1513", "中興電", "電機機械", "stock", "TWSE"},
    {"1503", "士電", "電機機械", "stock", "TWSE"},
    {"1504", "東元", "電機機械", "stock", "TWSE"},
    {"1216", "統一", "食品工業", "stock", "TWSE"},
    {"2912", "統一超", "貿易百貨", "stock", "TWSE"},
    {"2002", "中鋼", "鋼鐵工業", "stock", "TWSE"},
    {"1301", "台塑", "塑膠工業", "stock", "TWSE"},
    {"1303", "南亞", "塑膠工業", "stock", "TWSE"},
    {"1101", "台泥", "水泥工業", "stock", "TWSE"},
    {"2207", "和泰車", "汽車工業", "stock", "TWSE"},
    {"6446", "藥華藥", "生技醫療業", "stock", "TWSE"},
    {"6472", "保瑞", "生技醫療業", "stock", "TWSE"},
};

}  // namespace

std::vector<storage::ScreenerStock> builtin_tw_screener_seed() {
    std::vector<storage::ScreenerStock> out;
    out.reserve(std::size(kTwSeed));
    for (const auto& s : kTwSeed) {
        storage::ScreenerStock r;
        r.market = core::Market::TW;
        r.symbol = s.sym;
        r.name = s.name;
        r.sector = s.sector;
        r.asset_type = s.asset_type;
        r.exchange = s.exchange;
        out.push_back(std::move(r));
    }
    return out;
}

}  // namespace gt::feeds
