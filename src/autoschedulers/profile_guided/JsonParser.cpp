#include "JsonParser.h"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Formats `<section>.<key>` for diagnostic messages, or `<key>` when `section` is empty.
std::string qualify_field(const char *section, const char *key) {
    if (section && section[0] != '\0') {
        return std::string(section) + "." + key;
    }
    return key;
}

constexpr bool is_utf16_high_surrogate(uint32_t cp) {
    return cp >= 0xD800U && cp <= 0xDBFFU;
}

constexpr bool is_utf16_low_surrogate(uint32_t cp) {
    return cp >= 0xDC00U && cp <= 0xDFFFU;
}

// Combines a validated UTF-16 high/low surrogate pair into its supplementary Unicode scalar value.
constexpr uint32_t decode_utf16_surrogate_pair(uint32_t high, uint32_t low) {
    return 0x10000U + (((high - 0xD800U) << 10) | (low - 0xDC00U));
}

// Parses `token` as a locale-independent finite IEEE-754 double into `*out`; returns false on overflow/malformed input.
bool parse_finite_double_token(const std::string &token, double *out) {
    std::istringstream iss(token);
    iss.imbue(std::locale::classic());
    double d = 0.0;
    iss >> d;
    if (iss.fail() || !iss.eof() || !std::isfinite(d)) {
        return false;
    }
    *out = d;
    return true;
}

// Populates exact `uint_val` / `int_val` fields on `*val` when `token` is an integer literal within 64-bit bounds.
void populate_exact_integer_fields(const std::string &token, bool negative, JsonValue *val) {
    std::istringstream iss(token);
    iss.imbue(std::locale::classic());
    if (negative) {
        int64_t s = 0;
        iss >> s;
        if (!iss.fail() && iss.eof()) {
            val->int_val = s;
            val->has_int = true;
        }
        return;
    }

    uint64_t u = 0;
    iss >> u;
    if (!iss.fail() && iss.eof()) {
        val->uint_val = u;
        val->has_uint = true;
        if (u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            val->int_val = static_cast<int64_t>(u);
            val->has_int = true;
        }
    }
}

}  // namespace

JsonParser::JsonParser(const std::string &src, std::string context_label)
    : src_(src), context_label_(std::move(context_label)) {
    if (src_.size() >= 3 &&
        static_cast<unsigned char>(src_[0]) == 0xEFU &&
        static_cast<unsigned char>(src_[1]) == 0xBBU &&
        static_cast<unsigned char>(src_[2]) == 0xBFU) {
        pos_ = 3;
    }
}

[[noreturn]] void JsonParser::fail(const std::string &msg) const {
    user_error << "ProfileGuided: malformed " << context_label_ << " at line "
               << line_ << ", column " << col_ << ": " << msg << "\n";
    std::abort();
}

char JsonParser::peek() const {
    return pos_ < src_.size() ? src_[pos_] : '\0';
}

char JsonParser::advance() {
    if (pos_ >= src_.size()) {
        fail("unexpected end of input");
    }
    char ch = src_[pos_++];
    if (ch == '\n') {
        ++line_;
        col_ = 1;
    } else {
        ++col_;
    }
    return ch;
}

void JsonParser::skip_whitespace() {
    while (pos_ < src_.size()) {
        char ch = src_[pos_];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            advance();
        } else {
            break;
        }
    }
}

bool JsonParser::consume(char expected) {
    skip_whitespace();
    if (pos_ < src_.size() && src_[pos_] == expected) {
        advance();
        return true;
    }
    return false;
}

void JsonParser::expect(char expected, const char *context) {
    if (!consume(expected)) {
        std::ostringstream oss;
        oss << "expected '" << expected << "' " << context;
        fail(oss.str());
    }
}

uint32_t JsonParser::parse_hex4() {
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        if (pos_ >= src_.size()) {
            fail("unterminated \\uXXXX escape in string");
        }
        char ch = advance();
        value <<= 4;
        if (ch >= '0' && ch <= '9') {
            value |= static_cast<uint32_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            value |= static_cast<uint32_t>(10 + (ch - 'a'));
        } else if (ch >= 'A' && ch <= 'F') {
            value |= static_cast<uint32_t>(10 + (ch - 'A'));
        } else {
            fail("invalid hex digit in \\uXXXX escape");
        }
    }
    return value;
}

// Encodes Unicode scalar value `cp` as 1-4 UTF-8 bytes and appends them to `out`.
void JsonParser::append_utf8(std::string &out, uint32_t cp) {
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

// Consumes a double-quoted JSON string literal at `pos_` and returns its unescaped UTF-8 contents.
std::string JsonParser::parse_raw_string() {
    if (peek() != '"') {
        fail("expected string literal");
    }
    advance();

    std::string out;
    while (pos_ < src_.size()) {
        char ch = advance();
        if (ch == '"') {
            return out;
        }
        if (static_cast<unsigned char>(ch) < 0x20U) {
            fail("unescaped control character in string literal");
        }
        if (ch != '\\') {
            out.push_back(ch);
            continue;
        }

        if (pos_ >= src_.size()) {
            fail("unterminated escape sequence in string literal");
        }
        char esc = advance();
        switch (esc) {
        case '"':
        case '\\':
        case '/':
            out.push_back(esc);
            break;
        case 'b':
            out.push_back('\b');
            break;
        case 'f':
            out.push_back('\f');
            break;
        case 'n':
            out.push_back('\n');
            break;
        case 'r':
            out.push_back('\r');
            break;
        case 't':
            out.push_back('\t');
            break;
        case 'u': {
            uint32_t cp = parse_hex4();
            if (is_utf16_low_surrogate(cp)) {
                fail("unpaired UTF-16 low surrogate in string literal");
            }
            if (is_utf16_high_surrogate(cp)) {
                if (pos_ + 1 >= src_.size() || src_[pos_] != '\\' || src_[pos_ + 1] != 'u') {
                    fail("unpaired UTF-16 high surrogate in string literal");
                }
                advance();
                advance();
                const uint32_t low = parse_hex4();
                if (!is_utf16_low_surrogate(low)) {
                    fail("invalid UTF-16 low surrogate in string literal");
                }
                cp = decode_utf16_surrogate_pair(cp, low);
            }
            append_utf8(out, cp);
            break;
        }
        default:
            fail("invalid escape sequence in string literal");
        }
    }
    fail("unterminated string literal");
}

// Consumes an RFC 8259 JSON number at `pos_`, populating `num_val` and exact 64-bit integer representations when applicable.
JsonValue JsonParser::parse_number() {
    const size_t start = pos_;
    const bool negative = (peek() == '-');
    if (negative) {
        advance();
    }

    if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(peek()))) {
        fail("expected digit in numeric literal");
    }
    if (peek() == '0') {
        advance();
        if (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(peek()))) {
            fail("leading zeros are not allowed in JSON numbers");
        }
    } else {
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(peek()))) {
            advance();
        }
    }

    bool is_float_syntax = false;
    if (pos_ < src_.size() && peek() == '.') {
        is_float_syntax = true;
        advance();
        if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(peek()))) {
            fail("expected digit after decimal point");
        }
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(peek()))) {
            advance();
        }
    }

    if (pos_ < src_.size() && (peek() == 'e' || peek() == 'E')) {
        is_float_syntax = true;
        advance();
        if (pos_ < src_.size() && (peek() == '+' || peek() == '-')) {
            advance();
        }
        if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(peek()))) {
            fail("expected digit in exponent");
        }
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(peek()))) {
            advance();
        }
    }

    const std::string token = src_.substr(start, pos_ - start);
    JsonValue val;
    val.type = JsonType::Number;

    if (!parse_finite_double_token(token, &val.num_val)) {
        fail("numeric literal out of range: " + token);
    }
    if (!is_float_syntax) {
        populate_exact_integer_fields(token, negative, &val);
    }
    return val;
}

JsonValue JsonParser::parse_literal(const char *lit, JsonType type, bool bool_val) {
    for (const char *p = lit; *p != '\0'; ++p) {
        if (pos_ >= src_.size() || peek() != *p) {
            fail(std::string("invalid token (expected '") + lit + "')");
        }
        advance();
    }
    if (pos_ < src_.size()) {
        unsigned char next = static_cast<unsigned char>(peek());
        if (std::isalnum(next) || next == '_') {
            fail(std::string("unexpected trailing characters after '") + lit + "'");
        }
    }
    JsonValue v;
    v.type = type;
    v.bool_val = bool_val;
    return v;
}

JsonValue JsonParser::parse_array(int depth) {
    if (depth > kMaxDepth) {
        fail("maximum JSON nesting depth exceeded");
    }
    advance();
    JsonValue arr;
    arr.type = JsonType::Array;
    if (consume(']')) {
        return arr;
    }
    while (true) {
        arr.array_val.push_back(parse_value(depth + 1));
        if (consume(']')) {
            break;
        }
        expect(',', "between array elements");
    }
    return arr;
}

JsonValue JsonParser::parse_object(int depth) {
    if (depth > kMaxDepth) {
        fail("maximum JSON nesting depth exceeded");
    }
    advance();
    JsonValue obj;
    obj.type = JsonType::Object;
    if (consume('}')) {
        return obj;
    }
    while (true) {
        skip_whitespace();
        if (peek() != '"') {
            fail("expected quoted object key");
        }
        std::string key = parse_raw_string();
        expect(':', "after object key");
        obj.object_val[key] = parse_value(depth + 1);
        if (consume('}')) {
            break;
        }
        expect(',', "between object members");
    }
    return obj;
}

JsonValue JsonParser::parse_value(int depth) {
    skip_whitespace();
    if (pos_ >= src_.size()) {
        fail("unexpected end of input");
    }
    char ch = peek();
    switch (ch) {
    case '{':
        return parse_object(depth);
    case '[':
        return parse_array(depth);
    case '"': {
        JsonValue v;
        v.type = JsonType::String;
        v.str_val = parse_raw_string();
        return v;
    }
    case 't':
        return parse_literal("true", JsonType::Bool, true);
    case 'f':
        return parse_literal("false", JsonType::Bool, false);
    case 'n':
        return parse_literal("null", JsonType::Null, false);
    default:
        if (ch == '-' || std::isdigit(static_cast<unsigned char>(ch))) {
            return parse_number();
        }
        fail(std::string("unexpected character '") + ch + "'");
    }
}

JsonValue JsonParser::parse_root() {
    skip_whitespace();
    user_assert(pos_ < src_.size())
        << "ProfileGuided: " << context_label_ << " input is empty\n";
    JsonValue root = parse_value(0);
    skip_whitespace();
    if (pos_ != src_.size()) {
        fail("unexpected trailing content after root JSON value");
    }
    return root;
}

JsonValue JsonParser::parse_root_object() {
    JsonValue root = parse_root();
    user_assert(root.type == JsonType::Object)
        << "ProfileGuided: " << context_label_ << " root must be an object\n";
    return root;
}

const std::map<std::string, JsonValue> *json_find_object(
    const std::map<std::string, JsonValue> &parent,
    const char *key,
    const char *context_label) {
    auto it = parent.find(key);
    if (it == parent.end()) {
        return nullptr;
    }
    user_assert(it->second.type == JsonType::Object)
        << "ProfileGuided: " << context_label << " field '" << key << "' must be a JSON object\n";
    return &it->second.object_val;
}

bool json_read_string(const std::map<std::string, JsonValue> &obj,
                      const char *section,
                      const char *key,
                      std::string *out,
                      const char *context_label) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    user_assert(it->second.type == JsonType::String && !it->second.str_val.empty())
        << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
        << "' must be a non-empty string\n";
    *out = it->second.str_val;
    return true;
}

bool json_read_bool(const std::map<std::string, JsonValue> &obj,
                    const char *section,
                    const char *key,
                    bool *out,
                    const char *context_label) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    user_assert(it->second.type == JsonType::Bool)
        << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
        << "' must be a boolean\n";
    *out = it->second.bool_val;
    return true;
}

bool json_read_int(const std::map<std::string, JsonValue> &obj,
                   const char *section,
                   const char *key,
                   int min_val,
                   int *out,
                   const char *context_label) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    const JsonValue &v = it->second;
    user_assert(v.type == JsonType::Number)
        << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
        << "' must be an integer\n";

    int64_t parsed = 0;
    if (v.has_int) {
        parsed = v.int_val;
    } else {
        double d = v.num_val;
        user_assert(std::isfinite(d) && std::floor(d) == d &&
                    d >= static_cast<double>(std::numeric_limits<int>::min()) &&
                    d <= static_cast<double>(std::numeric_limits<int>::max()))
            << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
            << "' must be an exact integer within 32-bit range\n";
        parsed = static_cast<int64_t>(d);
    }

    user_assert(parsed >= static_cast<int64_t>(min_val) &&
                parsed <= static_cast<int64_t>(std::numeric_limits<int>::max()))
        << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
        << "' must be >= " << min_val << " (got " << parsed << ")\n";
    *out = static_cast<int>(parsed);
    return true;
}

bool json_read_int64(const std::map<std::string, JsonValue> &obj,
                     const char *section,
                     const char *key,
                     int64_t min_val,
                     int64_t *out,
                     const char *context_label) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    const JsonValue &v = it->second;
    user_assert(v.type == JsonType::Number)
        << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
        << "' must be an integer\n";

    int64_t parsed = 0;
    if (v.has_int) {
        parsed = v.int_val;
    } else {
        const double d = v.num_val;
        constexpr double kMaxExactDouble = 9007199254740992.0;  // 2^53
        user_assert(std::isfinite(d) && std::floor(d) == d && std::abs(d) <= kMaxExactDouble)
            << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
            << "' must be an exact integer within 64-bit range\n";
        parsed = static_cast<int64_t>(d);
    }
    user_assert(parsed >= min_val)
        << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
        << "' must be >= " << min_val << " (got " << parsed << ")\n";
    *out = parsed;
    return true;
}

bool json_read_uint64(const std::map<std::string, JsonValue> &obj,
                      const char *section,
                      const char *key,
                      uint64_t min_val,
                      uint64_t *out,
                      const char *context_label) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    const JsonValue &v = it->second;
    user_assert(v.type == JsonType::Number)
        << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
        << "' must be a non-negative integer\n";

    uint64_t parsed = 0;
    if (v.has_uint) {
        parsed = v.uint_val;
    } else if (v.has_int) {
        user_assert(v.int_val >= 0)
            << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
            << "' must be >= " << min_val << " (got " << v.int_val << ")\n";
        parsed = static_cast<uint64_t>(v.int_val);
    } else {
        double d = v.num_val;
        constexpr double kMaxExactDouble = 9007199254740992.0;  // 2^53
        user_assert(std::isfinite(d) && d >= 0.0 && d <= kMaxExactDouble && std::floor(d) == d)
            << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
            << "' must be an exact non-negative integer\n";
        parsed = static_cast<uint64_t>(d);
    }

    user_assert(parsed >= min_val)
        << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
        << "' must be >= " << min_val << " (got " << parsed << ")\n";
    *out = parsed;
    return true;
}

bool json_read_positive_double(const std::map<std::string, JsonValue> &obj,
                               const char *section,
                               const char *key,
                               double *out,
                               const char *context_label) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    const JsonValue &v = it->second;
    user_assert(v.type == JsonType::Number && std::isfinite(v.num_val) && v.num_val > 0.0)
        << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
        << "' must be a finite number > 0\n";
    *out = v.num_val;
    return true;
}

bool json_read_nonneg_double(const std::map<std::string, JsonValue> &obj,
                             const char *section,
                             const char *key,
                             double *out,
                             const char *context_label) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    const JsonValue &v = it->second;
    user_assert(v.type == JsonType::Number && std::isfinite(v.num_val) && v.num_val >= 0.0)
        << "ProfileGuided: " << context_label << " field '" << qualify_field(section, key)
        << "' must be a finite number >= 0\n";
    *out = v.num_val;
    return true;
}

std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (unsigned char ch : s) {
        switch (ch) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (ch < 0x20U) {
                std::ostringstream esc;
                esc << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                    << static_cast<unsigned int>(ch);
                out += esc.str();
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    return out;
}

std::string format_json_double(double value) {
    if (!std::isfinite(value)) {
        return "0.0";
    }
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(15) << value;
    std::string s = oss.str();
    if (s.find('.') == std::string::npos &&
        s.find('e') == std::string::npos &&
        s.find('E') == std::string::npos) {
        s += ".0";
    }
    return s;
}

JsonWriter::JsonWriter() {
    os_.imbue(std::locale::classic());
}

void JsonWriter::newline_indent(size_t depth) {
    os_ << '\n'
        << std::string(2 * depth, ' ');
}

void JsonWriter::before_value() {
    if (after_key_) {
        after_key_ = false;
        return;
    }
    if (stack_.empty()) {
        return;
    }
    Frame &f = stack_.back();
    internal_assert(!f.is_object) << "JsonWriter: object member written without a key\n";
    if (f.is_inline) {
        os_ << (f.empty ? "" : ", ");
    } else {
        os_ << (f.empty ? "" : ",");
        newline_indent(stack_.size());
    }
    f.empty = false;
}

JsonWriter &JsonWriter::key(const char *k) {
    internal_assert(!stack_.empty() && stack_.back().is_object && !after_key_)
        << "JsonWriter: key '" << k << "' outside an object\n";
    Frame &f = stack_.back();
    if (f.is_inline) {
        os_ << (f.empty ? " " : ", ");
    } else {
        os_ << (f.empty ? "" : ",");
        newline_indent(stack_.size());
    }
    f.empty = false;
    os_ << "\"" << json_escape(k) << "\": ";
    after_key_ = true;
    return *this;
}

JsonWriter &JsonWriter::begin(bool is_object, Layout layout, char open) {
    before_value();
    const bool parent_inline = !stack_.empty() && stack_.back().is_inline;
    stack_.push_back(Frame{is_object, parent_inline || layout == Layout::Inline});
    os_ << open;
    return *this;
}

JsonWriter &JsonWriter::end(char close) {
    internal_assert(!stack_.empty() && !after_key_) << "JsonWriter: unbalanced '" << close << "'\n";
    const Frame f = stack_.back();
    stack_.pop_back();
    if (!f.empty) {
        if (!f.is_inline) {
            newline_indent(stack_.size());
        } else if (f.is_object) {
            os_ << " ";
        }
    }
    os_ << close;
    return *this;
}

JsonWriter &JsonWriter::begin_object(Layout layout) {
    return begin(/*is_object=*/true, layout, '{');
}

JsonWriter &JsonWriter::end_object() {
    internal_assert(!stack_.empty() && stack_.back().is_object) << "JsonWriter: end_object outside an object\n";
    return end('}');
}

JsonWriter &JsonWriter::begin_array(Layout layout) {
    return begin(/*is_object=*/false, layout, '[');
}

JsonWriter &JsonWriter::end_array() {
    internal_assert(!stack_.empty() && !stack_.back().is_object) << "JsonWriter: end_array outside an array\n";
    return end(']');
}

JsonWriter &JsonWriter::value(const std::string &s) {
    before_value();
    os_ << "\"" << json_escape(s) << "\"";
    return *this;
}

JsonWriter &JsonWriter::value(const char *s) {
    return value(std::string(s));
}

JsonWriter &JsonWriter::value(bool b) {
    before_value();
    os_ << (b ? "true" : "false");
    return *this;
}

JsonWriter &JsonWriter::value(double d) {
    before_value();
    os_ << (std::isfinite(d) ? format_json_double(d) : "null");
    return *this;
}

JsonWriter &JsonWriter::string_array(const char *k, const std::vector<std::string> &items) {
    key(k).begin_array(Layout::Inline);
    for (const std::string &item : items) {
        value(item);
    }
    return end_array();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
