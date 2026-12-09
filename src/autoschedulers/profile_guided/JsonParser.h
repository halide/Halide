#ifndef HALIDE_PROFILE_GUIDED_JSON_PARSER_H
#define HALIDE_PROFILE_GUIDED_JSON_PARSER_H

#include "HalidePlugin.h"

#include <cstdint>
#include <map>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

enum class JsonType {
    Null,
    Bool,
    Number,
    String,
    Array,
    Object,
};

struct JsonValue {
    JsonType type = JsonType::Null;
    bool bool_val = false;
    double num_val = 0.0;
    int64_t int_val = 0;
    uint64_t uint_val = 0;
    bool has_int = false;
    bool has_uint = false;
    std::string str_val;
    std::vector<JsonValue> array_val;
    std::map<std::string, JsonValue> object_val;
};

class JsonParser {
    const std::string &src_;
    std::string context_label_;
    size_t pos_ = 0;
    int line_ = 1;
    int col_ = 1;

    static constexpr int kMaxDepth = 64;

    [[noreturn]] void fail(const std::string &msg) const;
    char peek() const;
    char advance();
    void skip_whitespace();
    bool consume(char expected);
    void expect(char expected, const char *context);
    uint32_t parse_hex4();
    static void append_utf8(std::string &out, uint32_t cp);
    std::string parse_raw_string();
    JsonValue parse_number();
    JsonValue parse_literal(const char *lit, JsonType type, bool bool_val);
    JsonValue parse_array(int depth);
    JsonValue parse_object(int depth);
    JsonValue parse_value(int depth);

public:
    explicit JsonParser(const std::string &src,
                        std::string context_label = "JSON");

    JsonValue parse_root();
    JsonValue parse_root_object();
};

const std::map<std::string, JsonValue> *json_find_object(
    const std::map<std::string, JsonValue> &parent,
    const char *key,
    const char *context_label = "JSON");

bool json_read_string(const std::map<std::string, JsonValue> &obj,
                      const char *section,
                      const char *key,
                      std::string *out,
                      const char *context_label = "JSON");

bool json_read_bool(const std::map<std::string, JsonValue> &obj,
                    const char *section,
                    const char *key,
                    bool *out,
                    const char *context_label = "JSON");

bool json_read_int(const std::map<std::string, JsonValue> &obj,
                   const char *section,
                   const char *key,
                   int min_val,
                   int *out,
                   const char *context_label = "JSON");

bool json_read_int64(const std::map<std::string, JsonValue> &obj,
                     const char *section,
                     const char *key,
                     int64_t min_val,
                     int64_t *out,
                     const char *context_label = "JSON");

bool json_read_uint64(const std::map<std::string, JsonValue> &obj,
                      const char *section,
                      const char *key,
                      uint64_t min_val,
                      uint64_t *out,
                      const char *context_label = "JSON");

bool json_read_positive_double(const std::map<std::string, JsonValue> &obj,
                               const char *section,
                               const char *key,
                               double *out,
                               const char *context_label = "JSON");

bool json_read_nonneg_double(const std::map<std::string, JsonValue> &obj,
                             const char *section,
                             const char *key,
                             double *out,
                             const char *context_label = "JSON");

std::string json_escape(const std::string &s);
std::string format_json_double(double value);

// Streaming JSON writer with two container layouts: `Multiline` puts each member on its own
// line indented by two spaces per level; `Inline` writes `{ "a": 1, "b": 2 }` / `[1, 2]` on
// one line. Containers nested in an inline container are inline too. Doubles use
// `format_json_double` (non-finite values become `null`); strings are escaped.
class JsonWriter {
public:
    enum class Layout {
        Multiline,
        Inline,
    };

    JsonWriter();

    JsonWriter &begin_object(Layout layout = Layout::Multiline);
    JsonWriter &end_object();
    JsonWriter &begin_array(Layout layout = Layout::Multiline);
    JsonWriter &end_array();

    // Starts an object member; follow with exactly one value or container.
    JsonWriter &key(const char *k);

    JsonWriter &value(const std::string &s);
    JsonWriter &value(const char *s);
    JsonWriter &value(bool b);
    JsonWriter &value(double d);
    template<typename T, typename std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>, int> = 0>
    JsonWriter &value(T v) {
        before_value();
        os_ << v;
        return *this;
    }

    template<typename T>
    JsonWriter &field(const char *k, const T &v) {
        return key(k).value(v);
    }

    JsonWriter &string_array(const char *k, const std::vector<std::string> &items);

    // The JSON text written so far.
    std::string str() const {
        return os_.str();
    }

private:
    struct Frame {
        bool is_object;
        bool is_inline;
        bool empty = true;
    };

    std::ostringstream os_;
    std::vector<Frame> stack_;
    bool after_key_ = false;

    void before_value();
    void newline_indent(size_t depth);
    JsonWriter &begin(bool is_object, Layout layout, char open);
    JsonWriter &end(char close);
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_JSON_PARSER_H
