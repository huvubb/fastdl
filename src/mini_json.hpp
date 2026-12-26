#pragma once

#include <cctype>
#include <cstdint>
#include <iomanip>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace fastdl::json {

struct Value;
using Object = std::map<std::string, Value>;
using Array = std::vector<Value>;

struct Value {
    using Storage = std::variant<std::nullptr_t, bool, int64_t, double, std::string, Array, Object>;
    Storage data = nullptr;

    Value() = default;
    Value(std::nullptr_t) : data(nullptr) {}
    Value(bool b) : data(b) {}
    Value(int i) : data(static_cast<int64_t>(i)) {}
    Value(int64_t i) : data(i) {}
    Value(uint64_t u) : data(static_cast<int64_t>(u)) {}
    Value(double d) : data(d) {}
    Value(const char* s) : data(std::string(s)) {}
    Value(std::string s) : data(std::move(s)) {}
    Value(Array a) : data(std::move(a)) {}
    Value(Object o) : data(std::move(o)) {}

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(data); }
    bool is_bool() const { return std::holds_alternative<bool>(data); }
    bool is_int() const { return std::holds_alternative<int64_t>(data); }
    bool is_double() const { return std::holds_alternative<double>(data); }
    bool is_number() const { return is_int() || is_double(); }
    bool is_string() const { return std::holds_alternative<std::string>(data); }
    bool is_array() const { return std::holds_alternative<Array>(data); }
    bool is_object() const { return std::holds_alternative<Object>(data); }

    bool as_bool(bool def = false) const {
        if (auto p = std::get_if<bool>(&data)) return *p;
        if (auto p = std::get_if<int64_t>(&data)) return *p != 0;
        return def;
    }
    int64_t as_int(int64_t def = 0) const {
        if (auto p = std::get_if<int64_t>(&data)) return *p;
        if (auto p = std::get_if<double>(&data)) return static_cast<int64_t>(*p);
        return def;
    }
    double as_double(double def = 0.0) const {
        if (auto p = std::get_if<double>(&data)) return *p;
        if (auto p = std::get_if<int64_t>(&data)) return static_cast<double>(*p);
        return def;
    }
    std::string as_string(const std::string& def = "") const {
        if (auto p = std::get_if<std::string>(&data)) return *p;
        return def;
    }
    const Array& as_array() const {
        static const Array empty;
        if (auto p = std::get_if<Array>(&data)) return *p;
        return empty;
    }
    const Object& as_object() const {
        static const Object empty;
        if (auto p = std::get_if<Object>(&data)) return *p;
        return empty;
    }
    const Value* get(const std::string& key) const {
        auto p = std::get_if<Object>(&data);
        if (!p) return nullptr;
        auto it = p->find(key);
        return it == p->end() ? nullptr : &it->second;
    }
};

namespace detail {

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}

    Value parse() {
        skip_ws();
        Value v = parse_value();
        skip_ws();
        return v;
    }

private:
    const std::string& s_;
    size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    char peek() const { return pos_ < s_.size() ? s_[pos_] : '\0'; }
    char get() { return pos_ < s_.size() ? s_[pos_++] : '\0'; }

    Value parse_value() {
        skip_ws();
        char c = peek();
        if (c == '{') return parse_object();
        if (c == '[') return parse_array();
        if (c == '"') return Value(parse_string());
        if (c == 't') { expect("true"); return Value(true); }
        if (c == 'f') { expect("false"); return Value(false); }
        if (c == 'n') { expect("null"); return Value(nullptr); }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parse_number();
        throw std::runtime_error("JSON parse error");
    }

    void expect(const char* lit) {
        for (size_t i = 0; lit[i]; ++i) {
            if (get() != lit[i]) throw std::runtime_error("JSON literal error");
        }
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    uint32_t parse_hex4() {
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = get();
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (c - '0');
            else if (c >= 'a' && c <= 'f') v |= (c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (c - 'A' + 10);
            else throw std::runtime_error("JSON bad \\u escape");
        }
        return v;
    }

    std::string parse_string() {
        if (get() != '"') throw std::runtime_error("JSON expected '\"'");
        std::string out;
        while (pos_ < s_.size()) {
            char c = get();
            if (c == '"') return out;
            if (c == '\\') {
                char e = get();
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = parse_hex4();
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= s_.size() &&
                            s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t lo = parse_hex4();
                            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        throw std::runtime_error("JSON unterminated string");
    }

    Value parse_number() {
        size_t start = pos_;
        if (peek() == '-') ++pos_;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        bool is_float = false;
        if (peek() == '.') {
            is_float = true;
            ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (peek() == 'e' || peek() == 'E') {
            is_float = true;
            ++pos_;
            if (peek() == '+' || peek() == '-') ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        std::string sub = s_.substr(start, pos_ - start);
        if (is_float) return Value(std::stod(sub));
        try {
            return Value(static_cast<int64_t>(std::stoll(sub)));
        } catch (...) {
            return Value(std::stod(sub));
        }
    }

    Value parse_array() {
        get(); // '['
        Array arr;
        skip_ws();
        if (peek() == ']') { get(); return Value(std::move(arr)); }
        while (true) {
            arr.push_back(parse_value());
            skip_ws();
            if (peek() == ',') { get(); continue; }
            if (peek() == ']') { get(); break; }
            throw std::runtime_error("JSON expected ',' or ']'");
        }
        return Value(std::move(arr));
    }

    Value parse_object() {
        get(); // '{'
        Object obj;
        skip_ws();
        if (peek() == '}') { get(); return Value(std::move(obj)); }
        while (true) {
            skip_ws();
            std::string k = parse_string();
            skip_ws();
            if (get() != ':') throw std::runtime_error("JSON expected ':'");
            Value v = parse_value();
            obj[std::move(k)] = std::move(v);
            skip_ws();
            if (peek() == ',') { get(); continue; }
            if (peek() == '}') { get(); break; }
            throw std::runtime_error("JSON expected ',' or '}'");
        }
        return Value(std::move(obj));
    }
};

inline void escape_str(std::ostringstream& os, const std::string& s) {
    os << '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': os << "\\\""; break;
            case '\\': os << "\\\\"; break;
            case '\b': os << "\\b"; break;
            case '\f': os << "\\f"; break;
            case '\n': os << "\\n"; break;
            case '\r': os << "\\r"; break;
            case '\t': os << "\\t"; break;
            default:
                if (c < 0x20) {
                    os << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(c) << std::dec;
                } else {
                    os << static_cast<char>(c);
                }
        }
    }
    os << '"';
}

inline void dump_impl(std::ostringstream& os, const Value& v, int indent, int depth) {
    if (v.is_null()) {
        os << "null";
    } else if (v.is_bool()) {
        os << (v.as_bool() ? "true" : "false");
    } else if (v.is_int()) {
        os << v.as_int();
    } else if (v.is_double()) {
        os << std::setprecision(15) << v.as_double();
    } else if (v.is_string()) {
        escape_str(os, v.as_string());
    } else if (v.is_array()) {
        const auto& a = v.as_array();
        if (a.empty()) { os << "[]"; return; }
        os << '[';
        for (size_t i = 0; i < a.size(); ++i) {
            if (i) os << ',';
            if (indent > 0) os << '\n' << std::string((depth + 1) * indent, ' ');
            dump_impl(os, a[i], indent, depth + 1);
        }
        if (indent > 0) os << '\n' << std::string(depth * indent, ' ');
        os << ']';
    } else if (v.is_object()) {
        const auto& o = v.as_object();
        if (o.empty()) { os << "{}"; return; }
        os << '{';
        size_t i = 0;
        for (const auto& [k, val] : o) {
            if (i++) os << ',';
            if (indent > 0) os << '\n' << std::string((depth + 1) * indent, ' ');
            escape_str(os, k);
            os << (indent > 0 ? ": " : ":");
            dump_impl(os, val, indent, depth + 1);
        }
        if (indent > 0) os << '\n' << std::string(depth * indent, ' ');
        os << '}';
    }
}

} // namespace detail

inline Value parse(const std::string& s) {
    detail::Parser p(s);
    return p.parse();
}

inline std::string dump(const Value& v, int indent = 0) {
    std::ostringstream os;
    detail::dump_impl(os, v, indent, 0);
    return os.str();
}

} // namespace fastdl::json
