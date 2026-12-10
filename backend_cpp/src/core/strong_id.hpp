// GridTrader route C - strongly typed identifiers.
//
// Each id is a distinct type wrapping a std::string: construction is explicit, there is no implicit conversion
// to/from std::string and ids of different kinds can neither be compared nor assigned to each other (an OrderId
// can never be passed where a BotId is expected).  All support ==, <=> and std::hash.
#pragma once

#include <compare>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace gt::core {

template <class Tag>
class StrongId {
public:
    StrongId() = default;
    explicit StrongId(std::string value) : value_(std::move(value)) {}
    explicit StrongId(std::string_view value) : value_(value) {}
    explicit StrongId(const char* value) : value_(value) {}

    [[nodiscard]] const std::string& value() const noexcept { return value_; }
    [[nodiscard]] bool empty() const noexcept { return value_.empty(); }

    friend bool operator==(const StrongId&, const StrongId&) = default;
    friend std::strong_ordering operator<=>(const StrongId& a, const StrongId& b) noexcept {
        const int c = a.value_.compare(b.value_);
        return c < 0 ? std::strong_ordering::less
                     : (c > 0 ? std::strong_ordering::greater : std::strong_ordering::equal);
    }

private:
    std::string value_;
};

struct AccountIdTag;
struct BotIdTag;
struct OrderIdTag;
struct CompIdTag;
struct CustomEtfIdTag;
struct SymbolTag;

using AccountId = StrongId<AccountIdTag>;
using BotId = StrongId<BotIdTag>;
using OrderId = StrongId<OrderIdTag>;
using CompId = StrongId<CompIdTag>;
using CustomEtfId = StrongId<CustomEtfIdTag>;
using Symbol = StrongId<SymbolTag>;

}  // namespace gt::core

template <class Tag>
struct std::hash<gt::core::StrongId<Tag>> {
    std::size_t operator()(const gt::core::StrongId<Tag>& id) const noexcept {
        return std::hash<std::string>{}(id.value());
    }
};
