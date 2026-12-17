// GridTrader route C - M4-C2 request plumbing (see req_util.hpp).  Float-free: every number goes through the codec
// boundary (storage/codec_common) straight to fixed point.
#include "api/req_util.hpp"

#include "core/text.hpp"
#include "storage/idempotency.hpp"

namespace gt::api {
namespace {

namespace codec = storage::codec;

Json literal_json(std::string_view lit) {
    try {
        return codec::parse_json(lit);
    } catch (const codec::CodecError&) {
        return Json(std::string(lit));
    }
}

std::size_t code_points(std::string_view s) {
    std::size_t n = 0;
    for (const char c : s) {
        if ((static_cast<unsigned char>(c) & 0xC0U) != 0x80U) ++n;
    }
    return n;
}

std::string expected_literals(std::initializer_list<std::string_view> options) {
    std::vector<std::string> q;
    for (const auto o : options) q.push_back("'" + std::string(o) + "'");
    if (q.empty()) return "";
    if (q.size() == 1) return q[0];
    std::string out;
    for (std::size_t i = 0; i + 1 < q.size(); ++i) out += (i == 0 ? "" : ", ") + q[i];
    return out + " or " + q.back();
}

// Pydantic lax number input: a JSON number, or a string holding one.  nullopt = not a number at all.
std::optional<Json> lax_number(const Json& v) {
    if (v.is_boolean()) return std::nullopt;
    if (v.is_number()) return v;
    if (!v.is_string()) return std::nullopt;
    const std::string_view s = core::text::py_strip(v.get_ref<const std::string&>());
    if (s.empty()) return std::nullopt;
    try {
        Json j = codec::parse_json(s);
        if (j.is_number()) return j;
    } catch (const codec::CodecError&) {
    }
    return std::nullopt;
}

std::optional<bool> lax_bool(const Json& v) {
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_number_integer()) {
        const auto i = v.get<std::int64_t>();
        if (i == 0) return false;
        if (i == 1) return true;
        return std::nullopt;
    }
    if (v.is_string()) {
        const std::string s = core::text::ascii_lower(core::text::py_strip(v.get_ref<const std::string&>()));
        if (s == "true" || s == "1" || s == "yes" || s == "on" || s == "t" || s == "y") return true;
        if (s == "false" || s == "0" || s == "no" || s == "off" || s == "f" || s == "n") return false;
    }
    return std::nullopt;
}

}  // namespace

// ------------------------------------------------------------------------------------------------- HttpError
HttpError::HttpError(int status, const std::string& detail, std::vector<Header> headers)
    : std::runtime_error(detail), status_(status), detail_(detail), headers_(std::move(headers)) {}

HttpError::HttpError(int status, Json detail, std::vector<Header> headers)
    : std::runtime_error(detail.is_string() ? detail.get<std::string>() : std::string("validation error")),
      status_(status),
      detail_(std::move(detail)),
      headers_(std::move(headers)) {}

HttpResponse HttpError::response() const {
    const Json body = detail_.is_object() && detail_.contains("detail") ? detail_ : Json{{"detail", detail_}};
    HttpResponse r = HttpResponse::json(status_, body);
    for (const auto& h : headers_) r.set(h.name, h.value);
    return r;
}

// ------------------------------------------------------------------------------------------------ Validation
// main.py _safe_validation_exception_handler keeps ONLY type / loc / msg of every Pydantic error (no input / ctx:
// nothing echoed back, no inf / nan / secrets).  input / ctx are accepted for documentation and dropped.
void Validation::add(std::string_view type, Json loc, std::string msg, Json /*input*/, Json /*ctx*/) {
    Json e = Json::object();
    e["type"] = std::string(type);
    e["loc"] = std::move(loc);
    e["msg"] = std::move(msg);
    errors_.push_back(std::move(e));
}

void Validation::check() const {
    if (!errors_.empty()) throw HttpError(422, errors_, {});
}

// ---------------------------------------------------------------------------------------------------- bodies
std::optional<Json> parse_json_body(const HttpRequest& req) {
    if (core::text::py_strip(req.body).empty()) return std::nullopt;
    try {
        return codec::parse_json(req.body);
    } catch (const codec::CodecError&) {
        Validation v;
        Json ctx = Json::object();
        ctx["error"] = "Expecting value";
        v.add("json_invalid", Json::array({"body", 0}), "JSON decode error", Json::object(), std::move(ctx));
        v.check();
    }
    return std::nullopt;
}

Json require_object_body(const HttpRequest& req) {
    auto body = parse_json_body(req);
    Validation v;
    if (!body) {
        v.add("missing", Json::array({"body"}), "Field required", Json());
    } else if (!body->is_object()) {
        v.add("model_attributes_type", Json::array({"body"}),
              "Input should be a valid dictionary or object to extract fields from", *body);
    }
    v.check();
    return *body;
}

BodyModel::BodyModel(const Json& body, Validation& v) : body_(body), v_(v) {}

const Json* BodyModel::raw(const char* key) const {
    if (!body_.is_object()) return nullptr;
    const auto it = body_.find(key);
    return it == body_.end() ? nullptr : &*it;
}

Json BodyModel::loc(const char* key) const { return Json::array({"body", key}); }

void BodyModel::model_error(const std::string& msg) {
    Json ctx = Json::object();
    ctx["error"] = Json::object();
    v_.add("value_error", Json::array({"body"}), "Value error, " + msg, body_, std::move(ctx));
}

void BodyModel::field_error(const char* key, const std::string& msg) {
    Json ctx = Json::object();
    ctx["error"] = Json::object();
    const Json* r = raw(key);
    v_.add("value_error", loc(key), "Value error, " + msg, r ? *r : Json(), std::move(ctx));
}

std::string BodyModel::str(const char* key, std::optional<std::string> def, std::optional<std::size_t> max_len) {
    const Json* r = raw(key);
    if (r == nullptr) {
        if (!def) v_.add("missing", loc(key), "Field required", body_);
        return def.value_or("");
    }
    if (!r->is_string()) {
        v_.add("string_type", loc(key), "Input should be a valid string", *r);
        return def.value_or("");
    }
    const std::string& s = r->get_ref<const std::string&>();
    if (max_len && code_points(s) > *max_len) {
        Json ctx = Json::object();
        ctx["max_length"] = *max_len;
        v_.add("string_too_long", loc(key), "String should have at most " + std::to_string(*max_len) + " characters", *r,
               std::move(ctx));
    }
    return s;
}

std::optional<std::string> BodyModel::opt_str(const char* key, std::optional<std::size_t> max_len) {
    const Json* r = raw(key);
    if (r == nullptr || r->is_null()) return std::nullopt;
    return str(key, std::string(), max_len);
}

bool BodyModel::boolean(const char* key, std::optional<bool> def) {
    const Json* r = raw(key);
    if (r == nullptr) {
        if (!def) v_.add("missing", loc(key), "Field required", body_);
        return def.value_or(false);
    }
    const auto b = lax_bool(*r);
    if (!b) {
        if (r->is_string() || r->is_number()) {
            v_.add("bool_parsing", loc(key), "Input should be a valid boolean, unable to interpret input", *r);
        } else {
            v_.add("bool_type", loc(key), "Input should be a valid boolean", *r);
        }
        return def.value_or(false);
    }
    return *b;
}

std::optional<bool> BodyModel::opt_bool(const char* key) {
    const Json* r = raw(key);
    if (r == nullptr || r->is_null()) return std::nullopt;
    return boolean(key, false);
}

bool BodyModel::check_bounds(const Json& value, const Json& l, const NumBounds& b) {
    struct One {
        std::string_view lit;
        const char* type;
        const char* key;
        const char* text;
        bool (*pass)(int);
    };
    const One checks[] = {
        {b.gt, "greater_than", "gt", "greater than ", [](int c) { return c > 0; }},
        {b.ge, "greater_than_equal", "ge", "greater than or equal to ", [](int c) { return c >= 0; }},
        {b.lt, "less_than", "lt", "less than ", [](int c) { return c < 0; }},
        {b.le, "less_than_equal", "le", "less than or equal to ", [](int c) { return c <= 0; }},
    };
    for (const auto& c : checks) {
        if (c.lit.empty()) continue;
        if (!c.pass(codec::compare_number_literal(value, c.lit))) {
            Json ctx = Json::object();
            ctx[c.key] = literal_json(c.lit);
            v_.add(c.type, l, "Input should be " + std::string(c.text) + std::string(c.lit), value, std::move(ctx));
            return false;
        }
    }
    return true;
}

std::optional<std::int64_t> BodyModel::number_raw(const char* key, int decimals, const NumBounds& b, bool required,
                                                  bool optional) {
    const Json* r = raw(key);
    if (r == nullptr) {
        if (required) v_.add("missing", loc(key), "Field required", body_);
        return std::nullopt;
    }
    if (r->is_null() && optional) return std::nullopt;
    const auto num = lax_number(*r);
    if (!num) {
        if (r->is_string()) {
            v_.add("float_parsing", loc(key), "Input should be a valid number, unable to parse string as a number", *r);
        } else {
            v_.add("float_type", loc(key), "Input should be a valid number", *r);
        }
        return std::nullopt;
    }
    try {
        if (!check_bounds(*num, loc(key), b)) return std::nullopt;
        return codec::number_to_raw(*num, decimals, {}, key);
    } catch (const codec::CodecError&) {
        v_.add("finite_number", loc(key), "Input should be a finite number", *r);
        return std::nullopt;
    }
}

std::optional<std::vector<std::int64_t>> BodyModel::number_list(const char* key, int decimals, bool optional) {
    const Json* r = raw(key);
    if (r == nullptr) return std::nullopt;
    if (r->is_null() && optional) return std::nullopt;
    if (!r->is_array()) {
        v_.add("list_type", loc(key), "Input should be a valid list", *r);
        return std::nullopt;
    }
    std::vector<std::int64_t> out;
    bool ok = true;
    for (std::size_t i = 0; i < r->size(); ++i) {
        const Json& e = (*r)[i];
        Json l = loc(key);
        l.push_back(i);
        const auto num = lax_number(e);
        if (!num) {
            v_.add(e.is_string() ? "float_parsing" : "float_type", l,
                   e.is_string() ? "Input should be a valid number, unable to parse string as a number"
                                 : "Input should be a valid number",
                   e);
            ok = false;
            continue;
        }
        try {
            out.push_back(codec::number_to_raw(*num, decimals, {}, key));
        } catch (const codec::CodecError&) {
            v_.add("finite_number", l, "Input should be a finite number", e);
            ok = false;
        }
    }
    if (!ok) return std::nullopt;
    return out;
}

std::int64_t BodyModel::integer(const char* key, std::optional<std::int64_t> def, const NumBounds& b) {
    const Json* r = raw(key);
    if (r == nullptr) {
        if (!def) v_.add("missing", loc(key), "Field required", body_);
        return def.value_or(0);
    }
    const auto num = lax_number(*r);
    if (!num) {
        if (r->is_string()) {
            v_.add("int_parsing", loc(key), "Input should be a valid integer, unable to parse string as an integer", *r);
        } else {
            v_.add("int_type", loc(key), "Input should be a valid integer", *r);
        }
        return def.value_or(0);
    }
    if (codec::is_fractional_number(*num)) {
        v_.add("int_from_float", loc(key), "Input should be a valid integer, got a number with a fractional part", *r);
        return def.value_or(0);
    }
    try {
        if (!check_bounds(*num, loc(key), b)) return def.value_or(0);
        return codec::number_to_raw(*num, 0, {}, key);
    } catch (const codec::CodecError&) {
        v_.add("int_type", loc(key), "Input should be a valid integer", *r);
        return def.value_or(0);
    }
}

std::optional<std::int64_t> BodyModel::opt_strict_int(const char* key, const NumBounds& b) {
    const auto* value = raw(key);
    if (value == nullptr || value->is_null()) return std::nullopt;
    if (!value->is_number_integer() ||
        (value->is_number_unsigned() && value->get<std::uint64_t>() > static_cast<std::uint64_t>(INT64_MAX))) {
        v_.add("int_type", loc(key), "Input should be a valid integer", *value);
        return std::nullopt;
    }
    if (!check_bounds(*value, loc(key), b)) return std::nullopt;
    return value->get<std::int64_t>();
}

std::optional<std::int64_t> BodyModel::opt_int(const char* key, const NumBounds& b) {
    const Json* r = raw(key);
    if (r == nullptr || r->is_null()) return std::nullopt;
    const std::size_t before = v_.errors().size();
    const std::int64_t v = integer(key, 0, b);
    if (v_.errors().size() != before) return std::nullopt;
    return v;
}

std::string BodyModel::literal(const char* key, std::initializer_list<std::string_view> options, std::optional<std::string> def) {
    const Json* r = raw(key);
    if (r == nullptr) {
        if (!def) v_.add("missing", loc(key), "Field required", body_);
        return def.value_or("");
    }
    if (r->is_string()) {
        const std::string& s = r->get_ref<const std::string&>();
        for (const auto o : options) {
            if (s == o) return s;
        }
    }
    const std::string expected = expected_literals(options);
    Json ctx = Json::object();
    ctx["expected"] = expected;
    v_.add("literal_error", loc(key), "Input should be " + expected, *r, std::move(ctx));
    return def.value_or(options.size() > 0 ? std::string(*options.begin()) : std::string());
}

std::optional<std::string> BodyModel::opt_literal(const char* key, std::initializer_list<std::string_view> options) {
    const Json* r = raw(key);
    if (r == nullptr || r->is_null()) return std::nullopt;
    return literal(key, options, std::string(options.size() > 0 ? *options.begin() : std::string_view()));
}

// ------------------------------------------------------------------------------------------------------ query
bool query_bool(const HttpRequest& req, const char* name, bool def) {
    const auto v = req.query_param(name);
    if (!v) return def;
    const auto b = lax_bool(Json(*v));
    if (!b) {
        Validation val;
        val.add("bool_parsing", Json::array({"query", name}), "Input should be a valid boolean, unable to interpret input", *v);
        val.check();
    }
    return *b;
}

std::int64_t query_int(const HttpRequest& req, const char* name, std::int64_t def, const NumBounds& b) {
    const auto v = req.query_param(name);
    if (!v) return def;
    Json body = Json::object();
    body[name] = *v;
    Validation val;
    BodyModel m(body, val);
    const std::int64_t out = m.integer(name, def, b);
    if (!val.ok()) {
        Json errs = val.errors();
        for (auto& e : errs) e["loc"][0] = "query";
        throw HttpError(422, errs, {});
    }
    return out;
}

std::optional<std::string> query_str(const HttpRequest& req, const char* name) { return req.query_param(name); }

// ------------------------------------------------------------------------------------------- idempotency keys
namespace {

// (request.headers.get("X-Idempotency-Key") or body_key or "").strip()
std::string idem_candidate(const HttpRequest& req, const std::optional<std::string>& body_key) {
    const auto hdr = req.header("x-idempotency-key");
    if (hdr && !hdr->empty()) return std::string(core::text::py_strip(*hdr));
    if (body_key && !body_key->empty()) return std::string(core::text::py_strip(*body_key));
    return {};
}

}  // namespace

std::string require_idempotency_key(const HttpRequest& req, const std::optional<std::string>& body_key) {
    const std::string raw = idem_candidate(req, body_key);
    if (raw.empty()) {
        throw HttpError(428, "下單、建單、提領與人工補登成交必須攜帶 X-Idempotency-Key 防重複識別碼（請重新整理頁面載入最新前端）");
    }
    if (!storage::is_valid_idempotency_key(raw)) {
        throw HttpError(400, "無效的 X-Idempotency-Key 格式（須為 8–128 碼英數字或 . _ : -）");
    }
    return raw;
}

std::optional<std::string> optional_idempotency_key(const HttpRequest& req, const std::optional<std::string>& body_key) {
    const std::string raw = idem_candidate(req, body_key);
    if (raw.empty()) return std::nullopt;
    if (!storage::is_valid_idempotency_key(raw)) {
        throw HttpError(400, "無效的 X-Idempotency-Key 格式（須為 8–128 碼英數字或 . _ : -）");
    }
    return raw;
}

void bad_request(const std::string& detail) { throw HttpError(400, detail); }
void not_found(const std::string& detail) { throw HttpError(404, detail); }

}  // namespace gt::api
