// GridTrader route C - M4-C2 request plumbing shared by every route module (backend/main.py + FastAPI semantics):
//
//   HttpError        FastAPI HTTPException: {"detail": <string | list>} + optional headers (e.g. X-Order-Outcome).
//   Validation       FastAPI RequestValidationError -> 422 {"detail": [Pydantic v2 error dicts]} with the Pydantic
//                    type / loc / msg / input / ctx of every failing field (all errors collected, like Pydantic).
//   BodyModel        a Pydantic model body in lax mode: float fields take ints / floats / numeric strings, int fields
//                    take ints / integral floats / digit strings, bool fields take true/false, 0/1 and Pydantic's
//                    string spellings, str fields take strings only; absent -> the model default; JSON null only for
//                    Optional fields; unknown keys are ignored (StrictModel has no extra="forbid").  Numbers are
//                    converted to exact fixed point (the codec float boundary) and checked against the models.py
//                    Field bounds compared exactly like Python (decimal literals, never a float in this layer).
//   query / keys     FastAPI query parsing (bool / int with bounds), _require_idempotency_key (428 / 400) and the
//                    X-Idempotency-Key format check of resolve-review.
#pragma once

#include "api/http_server.hpp"
#include "core/fixed.hpp"
#include "storage/codec_common.hpp"

#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace gt::api {

using Json = nlohmann::ordered_json;

class HttpError : public std::runtime_error {
public:
    HttpError(int status, const std::string& detail, std::vector<Header> headers = {});
    HttpError(int status, Json detail, std::vector<Header> headers);
    [[nodiscard]] int status() const noexcept { return status_; }
    [[nodiscard]] const Json& detail() const noexcept { return detail_; }
    [[nodiscard]] HttpResponse response() const;

private:
    int status_;
    Json detail_;
    std::vector<Header> headers_;
};

class Validation {
public:
    void add(std::string_view type, Json loc, std::string msg, Json input, Json ctx = Json());
    [[nodiscard]] bool ok() const noexcept { return errors_.empty(); }
    [[nodiscard]] const Json& errors() const noexcept { return errors_; }
    void check() const;  // throws HttpError(422) when any error was collected

private:
    Json errors_ = Json::array();
};

// models.py Field(gt / ge / lt / le) as written there ("100", "0.1", "5.0"); empty = no bound.
struct NumBounds {
    std::string_view gt;
    std::string_view ge;
    std::string_view lt;
    std::string_view le;
};

// Parses the request body as JSON.  Empty body -> nullopt (the caller decides whether that is "missing").  A syntax
// error throws HttpError(422, json_invalid).
std::optional<Json> parse_json_body(const HttpRequest& req);
// A required Pydantic model body: missing / non-object bodies are 422 (missing / model_attributes_type).
Json require_object_body(const HttpRequest& req);

class BodyModel {
public:
    BodyModel(const Json& body, Validation& v);
    [[nodiscard]] const Json* raw(const char* key) const;
    [[nodiscard]] bool present(const char* key) const { return raw(key) != nullptr; }

    std::string str(const char* key, std::optional<std::string> def = std::nullopt,
                    std::optional<std::size_t> max_len = std::nullopt);
    std::optional<std::string> opt_str(const char* key, std::optional<std::size_t> max_len = std::nullopt);
    bool boolean(const char* key, std::optional<bool> def = std::nullopt);
    std::optional<bool> opt_bool(const char* key);
    std::int64_t integer(const char* key, std::optional<std::int64_t> def, const NumBounds& b = {});
    std::optional<std::int64_t> opt_int(const char* key, const NumBounds& b = {});
    std::optional<std::int64_t> opt_strict_int(const char* key, const NumBounds& b = {});
    // Literal["A", "B", ...]
    std::string literal(const char* key, std::initializer_list<std::string_view> options,
                        std::optional<std::string> def = std::nullopt);
    std::optional<std::string> opt_literal(const char* key, std::initializer_list<std::string_view> options);

    template <class D>
    D dec(const char* key, std::optional<D> def, const NumBounds& b = {}) {
        const auto raw_v = number_raw(key, D::kDecimals, b, !def.has_value(), false);
        if (!raw_v) return def.value_or(D{});
        return D::from_raw(*raw_v);
    }
    template <class D>
    std::optional<D> opt_dec(const char* key, const NumBounds& b = {}) {
        const auto raw_v = number_raw(key, D::kDecimals, b, false, true);
        if (!raw_v) return std::nullopt;
        return D::from_raw(*raw_v);
    }
    // list[float] (default when absent; `optional` = Optional[list[float]] accepting null).
    template <class D>
    std::optional<std::vector<D>> dec_list(const char* key, std::optional<std::vector<D>> def, bool optional = false) {
        const auto raws = number_list(key, D::kDecimals, optional);
        if (!raws) return def;
        std::vector<D> out;
        out.reserve(raws->size());
        for (const auto r : *raws) out.push_back(D::from_raw(r));
        return out;
    }

    // @model_validator / @field_validator ValueError: {"type":"value_error","msg":"Value error, ..."}.
    void model_error(const std::string& msg);
    void field_error(const char* key, const std::string& msg);
    [[nodiscard]] Validation& validation() noexcept { return v_; }
    [[nodiscard]] const Json& body() const noexcept { return body_; }

private:
    Json loc(const char* key) const;
    std::optional<std::int64_t> number_raw(const char* key, int decimals, const NumBounds& b, bool required, bool optional);
    std::optional<std::vector<std::int64_t>> number_list(const char* key, int decimals, bool optional);
    bool check_bounds(const Json& value, const Json& loc, const NumBounds& b);
    const Json& body_;
    Validation& v_;
};

// FastAPI query parameters (loc ["query", name]).
bool query_bool(const HttpRequest& req, const char* name, bool def);
std::int64_t query_int(const HttpRequest& req, const char* name, std::int64_t def, const NumBounds& b = {});
std::optional<std::string> query_str(const HttpRequest& req, const char* name);

// main.py _require_idempotency_key: header first, then the body field; blank -> 428, malformed -> 400.
std::string require_idempotency_key(const HttpRequest& req, const std::optional<std::string>& body_key);
// resolve-review mark_cancelled: optional key, but a malformed one is still 400.
std::optional<std::string> optional_idempotency_key(const HttpRequest& req, const std::optional<std::string>& body_key);

// Python str(exc) -> {"detail": ...} helpers.
[[noreturn]] void bad_request(const std::string& detail);
[[noreturn]] void not_found(const std::string& detail);

}  // namespace gt::api
