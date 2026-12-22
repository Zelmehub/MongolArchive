/*
 * ============================================================================
 * MongolArchive — High-Performance C++17 Engine (WebAssembly + Optional API)
 * ============================================================================
 *
 * 1) BUILD FOR WEBASSEMBLY (GitHub Pages client-side engine):
 *    emcc engine.cpp -O3 -s WASM=1 \
 *      -s EXPORTED_RUNTIME_METHODS='["ccall","cwrap","UTF8ToString","stringToUTF8"]' \
 *      -o engine.js
 *
 *    Place the generated `engine.js` and `engine.wasm` alongside `index.html`
 *    in your GitHub Pages repository. If omitted, `index.html` automatically
 *    falls back to equivalent JavaScript implementations.
 *
 * 2) BUILD OPTIONAL NATIVE REST API SERVER (cpp-httplib + sqlite3):
 *    Ensure `httplib.h` (https://github.com/yhirose/cpp-httplib) is in your
 *    include path and SQLite3 dev headers are installed, then run:
 *    g++ -std=c++17 -O3 -DENABLE_SERVER engine.cpp -lsqlite3 -lpthread -o mongolarchive_server
 *
 *    Run: ./mongolarchive_server
 *    API listens at: http://localhost:8080/api
 * ============================================================================
 */

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#define MA_KEEPALIVE EMSCRIPTEN_KEEPALIVE
#else
#define MA_KEEPALIVE
#endif

// ----------------------------------------------------------------------------
// Minimal Self-Contained JSON Value / Parser / Serializer (UTF-8 Safe)
// ----------------------------------------------------------------------------
namespace ma_json {

struct Value {
    enum Type { Null, Bool, Number, String, Array, Object };
    Type type = Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::vector<Value> arr;
    std::map<std::string, Value> obj;

    Value() = default;
    static Value make_null() { return Value(); }
    static Value make_bool(bool v) { Value x; x.type = Bool; x.b = v; return x; }
    static Value make_number(double v) { Value x; x.type = Number; x.n = v; return x; }
    static Value make_string(std::string v) { Value x; x.type = String; x.s = std::move(v); return x; }
    static Value make_array() { Value x; x.type = Array; return x; }
    static Value make_object() { Value x; x.type = Object; return x; }

    bool has(const std::string& k) const {
        return type == Object && obj.find(k) != obj.end();
    }
    const Value& get(const std::string& k) const {
        static const Value kNull;
        if (type != Object) return kNull;
        auto it = obj.find(k);
        return it == obj.end() ? kNull : it->second;
    }
    std::string get_str(const std::string& k, const std::string& def = "") const {
        const auto& v = get(k);
        return v.type == String ? v.s : def;
    }
    double get_num(const std::string& k, double def = 0.0) const {
        const auto& v = get(k);
        return v.type == Number ? v.n : def;
    }
    int64_t get_int(const std::string& k, int64_t def = 0) const {
        const auto& v = get(k);
        if (v.type == Number) return static_cast<int64_t>(std::llround(v.n));
        if (v.type == String && !v.s.empty()) {
            char* end = nullptr;
            long long parsed = std::strtoll(v.s.c_str(), &end, 10);
            if (end != v.s.c_str()) return static_cast<int64_t>(parsed);
        }
        return def;
    }
    bool get_bool(const std::string& k, bool def = false) const {
        const auto& v = get(k);
        return v.type == Bool ? v.b : def;
    }
};

inline void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

class Parser {
public:
    explicit Parser(const std::string& input) : src_(input), pos_(0) {}

    bool parse(Value& out) {
        skip_ws();
        if (!parse_value(out)) return false;
        skip_ws();
        return true;
    }

private:
    const std::string& src_;
    size_t pos_;

    void skip_ws() {
        while (pos_ < src_.size()) {
            char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos_;
            else break;
        }
    }

    bool parse_value(Value& out) {
        skip_ws();
        if (pos_ >= src_.size()) return false;
        char c = src_[pos_];
        if (c == '{') return parse_object(out);
        if (c == '[') return parse_array(out);
        if (c == '"') {
            out.type = Value::String;
            return parse_string(out.s);
        }
        if (c == 't' && src_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out = Value::make_bool(true);
            return true;
        }
        if (c == 'f' && src_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out = Value::make_bool(false);
            return true;
        }
        if (c == 'n' && src_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out = Value::make_null();
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out);
        return false;
    }

    bool parse_hex4(uint32_t& val) {
        if (pos_ + 4 > src_.size()) return false;
        val = 0;
        for (int i = 0; i < 4; ++i) {
            char c = src_[pos_++];
            val <<= 4;
            if (c >= '0' && c <= '9') val |= (c - '0');
            else if (c >= 'a' && c <= 'f') val |= (c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') val |= (c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool parse_string(std::string& out) {
        out.clear();
        if (pos_ >= src_.size() || src_[pos_] != '"') return false;
        ++pos_;
        while (pos_ < src_.size()) {
            char c = src_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= src_.size()) return false;
                char esc = src_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= src_.size() &&
                            src_[pos_] == '\\' && src_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!parse_hex4(low)) return false;
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_number(Value& out) {
        const char* start = src_.c_str() + pos_;
        char* end = nullptr;
        double val = std::strtod(start, &end);
        if (end == start) return false;
        pos_ = static_cast<size_t>(end - src_.c_str());
        out = Value::make_number(val);
        return true;
    }

    bool parse_array(Value& out) {
        out = Value::make_array();
        ++pos_;
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (pos_ < src_.size()) {
            Value elem;
            if (!parse_value(elem)) return false;
            out.arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= src_.size()) return false;
            if (src_[pos_] == ',') { ++pos_; continue; }
            if (src_[pos_] == ']') { ++pos_; return true; }
            return false;
        }
        return false;
    }

    bool parse_object(Value& out) {
        out = Value::make_object();
        ++pos_;
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < src_.size()) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (pos_ >= src_.size() || src_[pos_] != ':') return false;
            ++pos_;
            Value val;
            if (!parse_value(val)) return false;
            out.obj[std::move(key)] = std::move(val);
            skip_ws();
            if (pos_ >= src_.size()) return false;
            if (src_[pos_] == ',') { ++pos_; continue; }
            if (src_[pos_] == '}') { ++pos_; return true; }
            return false;
        }
        return false;
    }
};

inline std::string escape_str(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    static const char hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(hex[(c >> 4) & 0xF]);
                    out.push_back(hex[c & 0xF]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

inline std::string stringify(const Value& v) {
    std::ostringstream os;
    switch (v.type) {
        case Value::Null:
            os << "null";
            break;
        case Value::Bool:
            os << (v.b ? "true" : "false");
            break;
        case Value::Number: {
            if (std::isfinite(v.n) && std::floor(v.n) == v.n && std::abs(v.n) < 1e15) {
                os << static_cast<int64_t>(v.n);
            } else {
                os << v.n;
            }
            break;
        }
        case Value::String:
            os << '"' << escape_str(v.s) << '"';
            break;
        case Value::Array:
            os << '[';
            for (size_t i = 0; i < v.arr.size(); ++i) {
                if (i) os << ',';
                os << stringify(v.arr[i]);
            }
            os << ']';
            break;
        case Value::Object: {
            os << '{';
            bool first = true;
            for (const auto& kv : v.obj) {
                if (!first) os << ',';
                first = false;
                os << '"' << escape_str(kv.first) << "\":" << stringify(kv.second);
            }
            os << '}';
            break;
        }
    }
    return os.str();
}

} // namespace ma_json

// ----------------------------------------------------------------------------
// UTF-8 Utilities & Mongolian Cyrillic Processing
// ----------------------------------------------------------------------------
namespace ma_text {

inline std::vector<uint32_t> utf8_to_u32(const std::string& s) {
    std::vector<uint32_t> cps;
    cps.reserve(s.size());
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            cps.push_back(c);
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            uint32_t cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3F);
            cps.push_back(cp);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            uint32_t cp = ((c & 0x0F) << 12) |
                          ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
                          (static_cast<unsigned char>(s[i + 2]) & 0x3F);
            cps.push_back(cp);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            uint32_t cp = ((c & 0x07) << 18) |
                          ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
                          ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
                          (static_cast<unsigned char>(s[i + 3]) & 0x3F);
            cps.push_back(cp);
            i += 4;
        } else {
            i += 1;
        }
    }
    return cps;
}

inline uint32_t to_lower_cp(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 32; // А-Я -> а-я
    if (cp == 0x0401) return 0x0451;                  // Ё -> ё
    if (cp == 0x04E8) return 0x04E9;                  // Ө -> ө
    if (cp == 0x04AE) return 0x04AF;                  // Ү -> ү
    return cp;
}

inline std::vector<uint32_t> lower_u32(const std::string& s) {
    auto cps = utf8_to_u32(s);
    for (auto& cp : cps) cp = to_lower_cp(cp);
    return cps;
}

inline std::string u32_to_utf8(const std::vector<uint32_t>& cps) {
    std::string out;
    out.reserve(cps.size() * 2);
    for (uint32_t cp : cps) ma_json::append_utf8(out, cp);
    return out;
}

inline bool is_word_cp(uint32_t cp) {
    if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) return true;
    if (cp >= 0x0430 && cp <= 0x044F) return true; // а-я
    if (cp == 0x0451 || cp == 0x04E9 || cp == 0x04AF) return true; // ё, ө, ү
    return false;
}

inline std::string strip_html(const std::string& html) {
    std::string out;
    out.reserve(html.size());
    bool in_tag = false;
    for (char c : html) {
        if (c == '<') { in_tag = true; out.push_back(' '); }
        else if (c == '>') { in_tag = false; }
        else if (!in_tag) { out.push_back(c); }
    }
    return out;
}

inline std::vector<std::vector<uint32_t>> tokenize(const std::vector<uint32_t>& cps) {
    std::vector<std::vector<uint32_t>> tokens;
    std::vector<uint32_t> cur;
    for (uint32_t cp : cps) {
        if (is_word_cp(cp)) {
            cur.push_back(cp);
        } else if (!cur.empty()) {
            tokens.push_back(std::move(cur));
            cur.clear();
        }
    }
    if (!cur.empty()) tokens.push_back(std::move(cur));
    return tokens;
}

inline int levenshtein(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    const size_t n = a.size();
    const size_t m = b.size();
    if (n == 0) return static_cast<int>(m);
    if (m == 0) return static_cast<int>(n);
    if (n > 64 || m > 64) return 999;

    std::vector<int> prev(m + 1), cur(m + 1);
    for (size_t j = 0; j <= m; ++j) prev[j] = static_cast<int>(j);
    for (size_t i = 1; i <= n; ++i) {
        cur[0] = static_cast<int>(i);
        for (size_t j = 1; j <= m; ++j) {
            int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            cur[j] = std::min({ prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost });
        }
        std::swap(prev, cur);
    }
    return prev[m];
}

inline bool contains_seq(const std::vector<uint32_t>& hay, const std::vector<uint32_t>& needle) {
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    return std::search(hay.begin(), hay.end(), needle.begin(), needle.end()) != hay.end();
}

// Mongolian Cyrillic -> Latin Slug Transliteration
inline std::string slugify_impl(const std::string& title) {
    static const std::unordered_map<uint32_t, const char*> kMap = {
        {0x0430, "a"},  {0x0431, "b"},  {0x0432, "v"},  {0x0433, "g"},
        {0x0434, "d"},  {0x0435, "ye"}, {0x0451, "yo"}, {0x0436, "j"},
        {0x0437, "z"},  {0x0438, "i"},  {0x0439, "i"},  {0x043A, "k"},
        {0x043B, "l"},  {0x043C, "m"},  {0x043D, "n"},  {0x043E, "o"},
        {0x04E9, "o"},  {0x043F, "p"},  {0x0440, "r"},  {0x0441, "s"},
        {0x0442, "t"},  {0x0443, "u"},  {0x04AF, "u"},  {0x0444, "f"},
        {0x0445, "kh"}, {0x0446, "ts"}, {0x0447, "ch"}, {0x0448, "sh"},
        {0x0449, "shch"},{0x044A, ""},  {0x044B, "y"},  {0x044C, ""},
        {0x044D, "e"},  {0x044E, "yu"}, {0x044F, "ya"}
    };

    auto cps = lower_u32(title);
    std::string raw;
    raw.reserve(cps.size() * 2);

    for (uint32_t cp : cps) {
        if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            raw.push_back(static_cast<char>(cp));
        } else {
            auto it = kMap.find(cp);
            if (it != kMap.end()) {
                raw += it->second;
            } else {
                raw.push_back('-');
            }
        }
    }

    // Collapse multiple dashes and trim edges
    std::string slug;
    slug.reserve(raw.size());
    bool prev_dash = true;
    for (char c : raw) {
        if (c == '-') {
            if (!prev_dash) {
                slug.push_back('-');
                prev_dash = true;
            }
        } else {
            slug.push_back(c);
            prev_dash = false;
        }
    }
    if (!slug.empty() && slug.back() == '-') slug.pop_back();
    return slug.empty() ? "niitlel" : slug;
}

inline std::string search_impl(const std::string& articles_json, const std::string& query_str) {
    ma_json::Value root;
    ma_json::Parser parser(articles_json);
    if (!parser.parse(root) || root.type != ma_json::Value::Array) {
        return "[]";
    }

    auto q_lower = lower_u32(query_str);
    auto q_tokens = tokenize(q_lower);
    if (q_tokens.empty()) {
        return "[]";
    }

    struct Hit {
        std::string id;
        double score;
    };
    std::vector<Hit> hits;

    for (const auto& item : root.arr) {
        if (item.type != ma_json::Value::Object) continue;
        std::string id = item.get_str("id");
        std::string title = item.get_str("title");
        std::string era = item.get_str("era");
        std::string body = strip_html(item.get_str("body"));

        auto t_low = lower_u32(title);
        auto e_low = lower_u32(era);
        auto b_low = lower_u32(body);

        auto t_toks = tokenize(t_low);
        auto e_toks = tokenize(e_low);
        auto b_toks = tokenize(b_low);

        double score = 0.0;

        // Full query phrase match bonuses
        if (contains_seq(t_low, q_lower)) score += 60.0;
        if (contains_seq(e_low, q_lower)) score += 25.0;
        if (contains_seq(b_low, q_lower)) score += 15.0;

        // Per-token exact + fuzzy Levenshtein scoring
        for (const auto& qt : q_tokens) {
            if (qt.empty()) continue;
            bool matched = false;
            int max_dist = (qt.size() <= 3) ? 1 : (qt.size() <= 6 ? 2 : 3);

            if (contains_seq(t_low, qt)) {
                score += 24.0;
                matched = true;
            } else {
                int best = 999;
                for (const auto& wt : t_toks) best = std::min(best, levenshtein(qt, wt));
                if (best <= max_dist) {
                    score += 16.0 / (1.0 + best);
                    matched = true;
                }
            }

            if (contains_seq(e_low, qt)) {
                score += 10.0;
                matched = true;
            } else if (!matched) {
                int best = 999;
                for (const auto& wt : e_toks) best = std::min(best, levenshtein(qt, wt));
                if (best <= max_dist) {
                    score += 7.0 / (1.0 + best);
                    matched = true;
                }
            }

            if (contains_seq(b_low, qt)) {
                score += 6.0;
                matched = true;
            } else if (!matched) {
                int best = 999;
                for (const auto& wt : b_toks) {
                    if (std::abs(static_cast<int>(wt.size()) - static_cast<int>(qt.size())) > max_dist) continue;
                    best = std::min(best, levenshtein(qt, wt));
                    if (best == 1) break;
                }
                if (best <= max_dist) {
                    score += 4.0 / (1.0 + best);
                }
            }
        }

        if (score > 0.0) {
            hits.push_back({ id, score });
        }
    }

    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        if (std::abs(a.score - b.score) > 1e-6) return a.score > b.score;
        return a.id < b.id;
    });

    ma_json::Value out = ma_json::Value::make_array();
    for (const auto& h : hits) {
        ma_json::Value obj = ma_json::Value::make_object();
        obj.obj["id"] = ma_json::Value::make_string(h.id);
        obj.obj["score"] = ma_json::Value::make_number(std::round(h.score * 100.0) / 100.0);
        out.arr.push_back(std::move(obj));
    }
    return ma_json::stringify(out);
}

inline std::string sort_timeline_impl(const std::string& articles_json) {
    ma_json::Value root;
    ma_json::Parser parser(articles_json);
    if (!parser.parse(root) || root.type != ma_json::Value::Array) {
        return "[]";
    }

    struct Entry {
        std::string id;
        std::string title;
        int64_t year;
    };
    std::vector<Entry> entries;

    for (const auto& item : root.arr) {
        if (item.type != ma_json::Value::Object || !item.has("year")) continue;
        const auto& yv = item.get("year");
        if (yv.type == ma_json::Value::Null) continue;
        if (yv.type == ma_json::Value::String && yv.s.empty()) continue;

        int64_t yr = item.get_int("year", 0);
        entries.push_back({ item.get_str("id"), item.get_str("title"), yr });
    }

    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        if (a.year != b.year) return a.year < b.year; // e.g., -209 < 1206
        return a.title < b.title;
    });

    ma_json::Value out = ma_json::Value::make_array();
    for (const auto& e : entries) {
        ma_json::Value obj = ma_json::Value::make_object();
        obj.obj["id"] = ma_json::Value::make_string(e.id);
        obj.obj["year"] = ma_json::Value::make_number(static_cast<double>(e.year));
        out.arr.push_back(std::move(obj));
    }
    return ma_json::stringify(out);
}

} // namespace ma_text

// ----------------------------------------------------------------------------
// C++ WebAssembly Exported API
// ----------------------------------------------------------------------------
extern "C" {

static std::string g_wasm_slug_result;
static std::string g_wasm_search_result;
static std::string g_wasm_timeline_result;

MA_KEEPALIVE const char* wasm_slugify(const char* title) {
    g_wasm_slug_result = ma_text::slugify_impl(title ? title : "");
    return g_wasm_slug_result.c_str();
}

MA_KEEPALIVE const char* wasm_search(const char* articles_json, const char* query) {
    g_wasm_search_result = ma_text::search_impl(
        articles_json ? articles_json : "[]",
        query ? query : ""
    );
    return g_wasm_search_result.c_str();
}

MA_KEEPALIVE const char* wasm_sort_timeline(const char* articles_json) {
    g_wasm_timeline_result = ma_text::sort_timeline_impl(
        articles_json ? articles_json : "[]"
    );
    return g_wasm_timeline_result.c_str();
}

} // extern "C"

// ----------------------------------------------------------------------------
// Optional Native C++ REST API Server (SQLite3 + cpp-httplib)
// ----------------------------------------------------------------------------
#ifdef ENABLE_SERVER
#include <iostream>
#include <mutex>
#include <sqlite3.h>
#include "httplib.h"

namespace ma_server {

static const char* kAdminEmail = "zelmetuvshin@gmail.com";
// SHA-256 hash of admin password (no plaintext password stored in source)
static const char* kAdminPasswordHash = "8d4c35981fd5b3e257fa66001491417c48aa55463194db73aed7f3b9667d6a41";

class Database {
public:
    sqlite3* db = nullptr;
    std::mutex mu;

    bool open(const std::string& path) {
        if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) return false;
        const char* schema = R"(
            CREATE TABLE IF NOT EXISTS articles (
                id TEXT PRIMARY KEY,
                slug TEXT UNIQUE,
                title TEXT,
                era TEXT,
                year INTEGER,
                author TEXT,
                updated_at TEXT,
                infobox_image TEXT,
                infobox_caption TEXT,
                vertical_script TEXT,
                kv_json TEXT,
                prev_id TEXT,
                next_id TEXT,
                body TEXT,
                refs TEXT
            );
            CREATE TABLE IF NOT EXISTS eras (
                id TEXT PRIMARY KEY,
                name TEXT,
                sort_order INTEGER DEFAULT 0
            );
            CREATE TABLE IF NOT EXISTS map_pins (
                id TEXT PRIMARY KEY,
                title TEXT,
                lat REAL,
                lng REAL,
                image TEXT,
                summary TEXT,
                article_slug TEXT
            );
            CREATE TABLE IF NOT EXISTS channels (
                id TEXT PRIMARY KEY,
                name TEXT,
                description TEXT,
                locked INTEGER DEFAULT 0
            );
            CREATE TABLE IF NOT EXISTS messages (
                id TEXT PRIMARY KEY,
                channel_id TEXT,
                user_id TEXT,
                username TEXT,
                role TEXT,
                color TEXT,
                text TEXT,
                created_at TEXT
            );
            CREATE TABLE IF NOT EXISTS users (
                id TEXT PRIMARY KEY,
                username TEXT,
                email TEXT UNIQUE,
                password_hash TEXT,
                role TEXT DEFAULT 'Гишүүн',
                color TEXT DEFAULT '#3366cc',
                bio TEXT DEFAULT '',
                muted INTEGER DEFAULT 0,
                banned INTEGER DEFAULT 0
            );
        )";
        char* err = nullptr;
        int rc = sqlite3_exec(db, schema, nullptr, nullptr, &err);
        if (err) sqlite3_free(err);
        return rc == SQLITE_OK;
    }

    ~Database() {
        if (db) sqlite3_close(db);
    }

    static std::string col_text(sqlite3_stmt* st, int idx) {
        const unsigned char* t = sqlite3_column_text(st, idx);
        return t ? reinterpret_cast<const char*>(t) : "";
    }

    ma_json::Value fetch_table(const char* sql, int mode) {
        ma_json::Value arr = ma_json::Value::make_array();
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return arr;
        while (sqlite3_step(st) == SQLITE_ROW) {
            ma_json::Value obj = ma_json::Value::make_object();
            if (mode == 1) { // articles
                obj.obj["id"] = ma_json::Value::make_string(col_text(st, 0));
                obj.obj["slug"] = ma_json::Value::make_string(col_text(st, 1));
                obj.obj["title"] = ma_json::Value::make_string(col_text(st, 2));
                obj.obj["era"] = ma_json::Value::make_string(col_text(st, 3));
                if (sqlite3_column_type(st, 4) == SQLITE_NULL) obj.obj["year"] = ma_json::Value::make_null();
                else obj.obj["year"] = ma_json::Value::make_number(sqlite3_column_int64(st, 4));
                obj.obj["author"] = ma_json::Value::make_string(col_text(st, 5));
                obj.obj["updatedAt"] = ma_json::Value::make_string(col_text(st, 6));
                obj.obj["infoboxImage"] = ma_json::Value::make_string(col_text(st, 7));
                obj.obj["infoboxCaption"] = ma_json::Value::make_string(col_text(st, 8));
                obj.obj["verticalScript"] = ma_json::Value::make_string(col_text(st, 9));
                ma_json::Value kv;
                ma_json::Parser kp(col_text(st, 10));
                if (kp.parse(kv) && kv.type == ma_json::Value::Array) obj.obj["kvRows"] = kv;
                else obj.obj["kvRows"] = ma_json::Value::make_array();
                obj.obj["prevId"] = ma_json::Value::make_string(col_text(st, 11));
                obj.obj["nextId"] = ma_json::Value::make_string(col_text(st, 12));
                obj.obj["body"] = ma_json::Value::make_string(col_text(st, 13));
                obj.obj["references"] = ma_json::Value::make_string(col_text(st, 14));
            } else if (mode == 2) { // eras
                obj.obj["id"] = ma_json::Value::make_string(col_text(st, 0));
                obj.obj["name"] = ma_json::Value::make_string(col_text(st, 1));
                obj.obj["order"] = ma_json::Value::make_number(sqlite3_column_int(st, 2));
            } else if (mode == 3) { // pins
                obj.obj["id"] = ma_json::Value::make_string(col_text(st, 0));
                obj.obj["title"] = ma_json::Value::make_string(col_text(st, 1));
                obj.obj["lat"] = ma_json::Value::make_number(sqlite3_column_double(st, 2));
                obj.obj["lng"] = ma_json::Value::make_number(sqlite3_column_double(st, 3));
                obj.obj["image"] = ma_json::Value::make_string(col_text(st, 4));
                obj.obj["summary"] = ma_json::Value::make_string(col_text(st, 5));
                obj.obj["articleSlug"] = ma_json::Value::make_string(col_text(st, 6));
            } else if (mode == 4) { // channels
                obj.obj["id"] = ma_json::Value::make_string(col_text(st, 0));
                obj.obj["name"] = ma_json::Value::make_string(col_text(st, 1));
                obj.obj["description"] = ma_json::Value::make_string(col_text(st, 2));
                obj.obj["locked"] = ma_json::Value::make_bool(sqlite3_column_int(st, 3) != 0);
            } else if (mode == 5) { // messages
                obj.obj["id"] = ma_json::Value::make_string(col_text(st, 0));
                obj.obj["channelId"] = ma_json::Value::make_string(col_text(st, 1));
                obj.obj["userId"] = ma_json::Value::make_string(col_text(st, 2));
                obj.obj["username"] = ma_json::Value::make_string(col_text(st, 3));
                obj.obj["role"] = ma_json::Value::make_string(col_text(st, 4));
                obj.obj["color"] = ma_json::Value::make_string(col_text(st, 5));
                obj.obj["text"] = ma_json::Value::make_string(col_text(st, 6));
                obj.obj["createdAt"] = ma_json::Value::make_string(col_text(st, 7));
            } else if (mode == 6) { // users (omit password_hash from public payload)
                obj.obj["id"] = ma_json::Value::make_string(col_text(st, 0));
                obj.obj["username"] = ma_json::Value::make_string(col_text(st, 1));
                obj.obj["email"] = ma_json::Value::make_string(col_text(st, 2));
                obj.obj["role"] = ma_json::Value::make_string(col_text(st, 3));
                obj.obj["color"] = ma_json::Value::make_string(col_text(st, 4));
                obj.obj["bio"] = ma_json::Value::make_string(col_text(st, 5));
                obj.obj["muted"] = ma_json::Value::make_bool(sqlite3_column_int(st, 6) != 0);
                obj.obj["banned"] = ma_json::Value::make_bool(sqlite3_column_int(st, 7) != 0);
            }
            arr.arr.push_back(std::move(obj));
        }
        sqlite3_finalize(st);
        return arr;
    }

    ma_json::Value bootstrap() {
        ma_json::Value root = ma_json::Value::make_object();
        root.obj["articles"] = fetch_table("SELECT id,slug,title,era,year,author,updated_at,infobox_image,infobox_caption,vertical_script,kv_json,prev_id,next_id,body,refs FROM articles", 1);
        root.obj["eras"] = fetch_table("SELECT id,name,sort_order FROM eras ORDER BY sort_order ASC, name ASC", 2);
        root.obj["pins"] = fetch_table("SELECT id,title,lat,lng,image,summary,article_slug FROM map_pins", 3);
        root.obj["channels"] = fetch_table("SELECT id,name,description,locked FROM channels", 4);
        root.obj["messages"] = fetch_table("SELECT id,channel_id,user_id,username,role,color,text,created_at FROM messages ORDER BY created_at ASC", 5);
        root.obj["users"] = fetch_table("SELECT id,username,email,role,color,bio,muted,banned FROM users", 6);
        return root;
    }
};

inline void add_cors(httplib::Response& res) {
    res.set_header("Access-Control-Allow-Origin", "*");
    res.set_header("Access-Control-Allow-Methods", "GET, POST, PUT, DELETE, OPTIONS");
    res.set_header("Access-Control-Allow-Headers", "Content-Type, Authorization");
}

} // namespace ma_server

int main() {
    ma_server::Database database;
    if (!database.open("mongolarchive.db")) {
        std::cerr << "Failed to open SQLite database mongolarchive.db\n";
        return 1;
    }

    httplib::Server svr;
    svr.Options(R"(/api/.*)", [](const httplib::Request&, httplib::Response& res) {
        ma_server::add_cors(res);
        res.status = 204;
    });

    svr.Get("/api/health", [](const httplib::Request&, httplib::Response& res) {
        ma_server::add_cors(res);
        res.set_content(R"({"status":"ok","engine":"cpp-sqlite3"})", "application/json");
    });

    svr.Get("/api/bootstrap", [&](const httplib::Request&, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        res.set_content(ma_json::stringify(database.bootstrap()), "application/json");
    });

    svr.Get("/api/search", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        std::string q = req.get_param_value("q");
        auto arts = ma_json::stringify(database.fetch_table(
            "SELECT id,slug,title,era,year,author,updated_at,infobox_image,infobox_caption,vertical_script,kv_json,prev_id,next_id,body,refs FROM articles", 1));
        res.set_content(ma_text::search_impl(arts, q), "application/json");
    });

    svr.Get("/api/timeline", [&](const httplib::Request&, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        auto arts = ma_json::stringify(database.fetch_table(
            "SELECT id,slug,title,era,year,author,updated_at,infobox_image,infobox_caption,vertical_script,kv_json,prev_id,next_id,body,refs FROM articles", 1));
        res.set_content(ma_text::sort_timeline_impl(arts), "application/json");
    });

    svr.Post("/api/articles", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        ma_json::Value v;
        if (!ma_json::Parser(req.body).parse(v)) { res.status = 400; return; }
        sqlite3_stmt* st = nullptr;
        const char* sql = "INSERT OR REPLACE INTO articles (id,slug,title,era,year,author,updated_at,infobox_image,infobox_caption,vertical_script,kv_json,prev_id,next_id,body,refs) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
        sqlite3_prepare_v2(database.db, sql, -1, &st, nullptr);
        std::string kv_str = v.has("kvRows") ? ma_json::stringify(v.get("kvRows")) : "[]";
        sqlite3_bind_text(st, 1, v.get_str("id").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, v.get_str("slug").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, v.get_str("title").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, v.get_str("era").c_str(), -1, SQLITE_TRANSIENT);
        if (!v.has("year") || v.get("year").type == ma_json::Value::Null) sqlite3_bind_null(st, 5);
        else sqlite3_bind_int64(st, 5, v.get_int("year"));
        sqlite3_bind_text(st, 6, v.get_str("author").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, v.get_str("updatedAt").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 8, v.get_str("infoboxImage").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 9, v.get_str("infoboxCaption").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 10, v.get_str("verticalScript").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 11, kv_str.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 12, v.get_str("prevId").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 13, v.get_str("nextId").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 14, v.get_str("body").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 15, v.get_str("references").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Delete(R"(/api/articles/([^/]+))", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "DELETE FROM articles WHERE id = ?", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, req.matches[1].str().c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Post("/api/eras", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        ma_json::Value v;
        if (!ma_json::Parser(req.body).parse(v)) { res.status = 400; return; }
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "INSERT OR REPLACE INTO eras (id,name,sort_order) VALUES (?,?,?)", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, v.get_str("id").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, v.get_str("name").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 3, static_cast<int>(v.get_int("order", 0)));
        sqlite3_step(st);
        sqlite3_finalize(st);
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Delete(R"(/api/eras/([^/]+))", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "DELETE FROM eras WHERE id = ?", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, req.matches[1].str().c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Post("/api/pins", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        ma_json::Value v;
        if (!ma_json::Parser(req.body).parse(v)) { res.status = 400; return; }
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "INSERT OR REPLACE INTO map_pins (id,title,lat,lng,image,summary,article_slug) VALUES (?,?,?,?,?,?,?)", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, v.get_str("id").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, v.get_str("title").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(st, 3, v.get_num("lat"));
        sqlite3_bind_double(st, 4, v.get_num("lng"));
        sqlite3_bind_text(st, 5, v.get_str("image").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 6, v.get_str("summary").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, v.get_str("articleSlug").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Delete(R"(/api/pins/([^/]+))", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "DELETE FROM map_pins WHERE id = ?", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, req.matches[1].str().c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Post("/api/channels", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        ma_json::Value v;
        if (!ma_json::Parser(req.body).parse(v)) { res.status = 400; return; }
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "INSERT OR REPLACE INTO channels (id,name,description,locked) VALUES (?,?,?,?)", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, v.get_str("id").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, v.get_str("name").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, v.get_str("description").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 4, v.get_bool("locked") ? 1 : 0);
        sqlite3_step(st);
        sqlite3_finalize(st);
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Delete(R"(/api/channels/([^/]+))", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "DELETE FROM channels WHERE id = ?", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, req.matches[1].str().c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
        sqlite3_prepare_v2(database.db, "DELETE FROM messages WHERE channel_id = ?", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, req.matches[1].str().c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Post("/api/messages", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        ma_json::Value v;
        if (!ma_json::Parser(req.body).parse(v)) { res.status = 400; return; }
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "INSERT OR REPLACE INTO messages (id,channel_id,user_id,username,role,color,text,created_at) VALUES (?,?,?,?,?,?,?,?)", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, v.get_str("id").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, v.get_str("channelId").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, v.get_str("userId").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, v.get_str("username").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 5, v.get_str("role").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 6, v.get_str("color").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, v.get_str("text").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 8, v.get_str("createdAt").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Delete(R"(/api/messages/([^/]+))", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "DELETE FROM messages WHERE id = ?", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, req.matches[1].str().c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Post("/api/users/register", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        ma_json::Value v;
        if (!ma_json::Parser(req.body).parse(v)) { res.status = 400; return; }
        std::string email = v.get_str("email");
        std::string pw_hash = v.get_str("passwordHash");
        std::string role = (email == ma_server::kAdminEmail && pw_hash == ma_server::kAdminPasswordHash) ? "Админ" : "Гишүүн";
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "INSERT OR REPLACE INTO users (id,username,email,password_hash,role,color,bio,muted,banned) VALUES (?,?,?,?,?,?,?,?,?)", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, v.get_str("id").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, v.get_str("username").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, email.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, pw_hash.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 5, role.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 6, v.get_str("color", "#3366cc").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, v.get_str("bio", "").c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 8, v.get_bool("muted") ? 1 : 0);
        sqlite3_bind_int(st, 9, v.get_bool("banned") ? 1 : 0);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) {
            res.status = 409;
            res.set_content(R"({"error":"email_exists"})", "application/json");
            return;
        }
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr.Post("/api/users/login", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        ma_json::Value v;
        if (!ma_json::Parser(req.body).parse(v)) { res.status = 400; return; }
        std::string email = v.get_str("email");
        std::string pw_hash = v.get_str("passwordHash");

        if (email == ma_server::kAdminEmail && pw_hash == ma_server::kAdminPasswordHash) {
            ma_json::Value admin = ma_json::Value::make_object();
            admin.obj["id"] = ma_json::Value::make_string("admin-root");
            admin.obj["username"] = ma_json::Value::make_string("Админ");
            admin.obj["email"] = ma_json::Value::make_string(email);
            admin.obj["role"] = ma_json::Value::make_string("Админ");
            admin.obj["color"] = ma_json::Value::make_string("#9b1c1c");
            admin.obj["bio"] = ma_json::Value::make_string("MongolArchive ерөнхий удирдагч");
            res.set_content(ma_json::stringify(admin), "application/json");
            return;
        }

        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(database.db, "SELECT id,username,email,role,color,bio,muted,banned FROM users WHERE email = ? AND password_hash = ?", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, email.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, pw_hash.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            ma_json::Value u = ma_json::Value::make_object();
            u.obj["id"] = ma_json::Value::make_string(ma_server::Database::col_text(st, 0));
            u.obj["username"] = ma_json::Value::make_string(ma_server::Database::col_text(st, 1));
            u.obj["email"] = ma_json::Value::make_string(ma_server::Database::col_text(st, 2));
            u.obj["role"] = ma_json::Value::make_string(ma_server::Database::col_text(st, 3));
            u.obj["color"] = ma_json::Value::make_string(ma_server::Database::col_text(st, 4));
            u.obj["bio"] = ma_json::Value::make_string(ma_server::Database::col_text(st, 5));
            u.obj["muted"] = ma_json::Value::make_bool(sqlite3_column_int(st, 6) != 0);
            u.obj["banned"] = ma_json::Value::make_bool(sqlite3_column_int(st, 7) != 0);
            sqlite3_finalize(st);
            res.set_content(ma_json::stringify(u), "application/json");
            return;
        }
        sqlite3_finalize(st);
        res.status = 401;
        res.set_content(R"({"error":"invalid_credentials"})", "application/json");
    });

    svr.Get("/api/backup/export", [&](const httplib::Request&, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(database.mu);
        ma_server::add_cors(res);
        res.set_content(ma_json::stringify(database.bootstrap()), "application/json");
    });

    std::cout << "MongolArchive C++ SQLite3 API running on http://localhost:8080/api\n";
    svr.listen("0.0.0.0", 8080);
    return 0;
}
#endif