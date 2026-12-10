// Golden-vector test support (see golden_support.hpp).
#include "golden_support.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>

#ifndef GT_GOLDEN_DIR
#error "GT_GOLDEN_DIR must point at backend_cpp/tests/golden"
#endif

namespace gt::golden {

std::atomic<std::int64_t> Stats::vectors{0};
std::atomic<std::int64_t> Stats::known_differences{0};

namespace {
std::filesystem::path golden_dir() {
    const std::string utf8 = GT_GOLDEN_DIR;  // UTF-8 (the repository path contains CJK characters)
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}
}  // namespace

const Json& load(std::string_view file_name) {
    static std::mutex mutex;
    static std::map<std::string, Json, std::less<>> cache;
    const std::lock_guard<std::mutex> lock(mutex);
    if (const auto it = cache.find(file_name); it != cache.end()) return it->second;
    const auto path = golden_dir() / std::string(file_name);
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open golden file " + std::string(file_name));
    std::ostringstream ss;
    ss << in.rdbuf();
    return cache.emplace(std::string(file_name), Json::parse(ss.str())).first->second;
}

std::string str(const Json& v) { return v.get<std::string>(); }
std::int64_t i64(const Json& v) { return v.get<std::int64_t>(); }
bool flag(const Json& v) { return v.get<bool>(); }

core::Px px(const Json& v) { return core::parse_px(str(v)).value(); }
core::Money money(const Json& v) { return core::parse_money(str(v)).value(); }
core::Ratio ratio(const Json& v) { return core::parse_ratio(str(v)).value(); }
std::optional<core::Px> opt_px(const Json& v) {
    if (v.is_null()) return std::nullopt;
    return px(v);
}
core::CivilDate date(const Json& v) { return core::parse_iso_date(str(v)).value(); }
core::Action action(const Json& v) { return str(v) == "BUY" ? core::Action::Buy : core::Action::Sell; }

}  // namespace gt::golden
