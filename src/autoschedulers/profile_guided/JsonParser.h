#ifndef HALIDE_PROFILE_GUIDED_JSON_PARSER_H
#define HALIDE_PROFILE_GUIDED_JSON_PARSER_H

#include "HalidePlugin.h"

#include <cstdint>
#include <map>
#include <string>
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_JSON_PARSER_H
