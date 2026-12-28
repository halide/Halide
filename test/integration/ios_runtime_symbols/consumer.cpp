#include "HalideRuntime.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

namespace {

void check(bool condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "%s\n", message);
        exit(1);
    }
}

int token;
int symbol_calls = 0;
int library_calls = 0;
int library_symbol_calls = 0;

void *get_symbol(const char *name) {
    check(strcmp(name, "custom_symbol") == 0, "Unexpected custom symbol lookup");
    ++symbol_calls;
    return &token;
}

void *load_library(const char *name) {
    check(strcmp(name, "custom_library") == 0, "Unexpected custom library load");
    ++library_calls;
    return &token;
}

void *get_library_symbol(void *library, const char *name) {
    check(library == &token && strcmp(name, "custom_symbol") == 0,
          "Unexpected custom library symbol lookup");
    ++library_symbol_calls;
    return &token;
}

}  // namespace

int main() {
    // Taking and using these addresses reproduces a runtime dispatch-table
    // consumer without any kernel requiring dynamic symbol lookup.
    const struct {
        halide_get_symbol_t get_symbol;
        halide_load_library_t load_library;
        halide_get_library_symbol_t get_library_symbol;
    } defaults = {
        halide_default_get_symbol,
        halide_default_load_library,
        halide_default_get_library_symbol,
    };

    void *library = defaults.load_library(nullptr);
    void *symbol = defaults.get_symbol("malloc");
    check(library && symbol, "Default load/lookup failed");
    check(defaults.get_library_symbol(library, "malloc") == symbol, "Handle lookup failed");
    check(defaults.get_library_symbol(nullptr, "malloc") == symbol, "Null-handle lookup failed");
    const char *missing = "__halide_ios_runtime_missing_symbol_7e6430";
    check(!defaults.get_symbol(missing), "Missing global symbol should return null");
    check(!defaults.get_library_symbol(library, missing), "Missing handle symbol should return null");
    check(!defaults.get_library_symbol(nullptr, missing), "Missing null-handle symbol should return null");
    check(!defaults.load_library("/__halide_ios_runtime_missing_library_7e6430.dylib"),
          "Missing library should return null");

    void *dispatch_library = halide_load_library(nullptr);
    check(dispatch_library && halide_get_symbol("malloc") == symbol, "Default dispatch failed");
    check(halide_get_library_symbol(dispatch_library, "malloc") == symbol, "Handle dispatch failed");
    check(halide_get_library_symbol(nullptr, "malloc") == symbol, "Null-handle dispatch failed");

    auto old_symbol = halide_set_custom_get_symbol(get_symbol);
    auto old_library = halide_set_custom_load_library(load_library);
    auto old_library_symbol = halide_set_custom_get_library_symbol(get_library_symbol);
    check(old_symbol == defaults.get_symbol &&
              old_library == defaults.load_library &&
              old_library_symbol == defaults.get_library_symbol,
          "Initial handlers should be the defaults");
    check(halide_get_symbol("custom_symbol") == &token, "Custom symbol dispatch failed");
    check(halide_load_library("custom_library") == &token, "Custom library dispatch failed");
    check(halide_get_library_symbol(&token, "custom_symbol") == &token, "Custom handle dispatch failed");
    check(defaults.get_symbol("malloc") == symbol &&
              defaults.get_library_symbol(nullptr, "malloc") == symbol,
          "Custom handlers must not replace the default implementations");
    check(symbol_calls == 1 && library_calls == 1 && library_symbol_calls == 1,
          "Unexpected custom handler call counts");
    check(halide_set_custom_get_symbol(old_symbol) == get_symbol, "Symbol handler restoration failed");
    check(halide_set_custom_load_library(old_library) == load_library, "Library handler restoration failed");
    check(halide_set_custom_get_library_symbol(old_library_symbol) == get_library_symbol,
          "Library symbol handler restoration failed");
    check(halide_get_symbol("malloc") == symbol &&
              halide_get_library_symbol(nullptr, "malloc") == symbol,
          "Restored symbol dispatch failed");
    void *restored_library = halide_load_library(nullptr);
    check(restored_library != nullptr, "Restored library dispatch failed");

    check(dlclose(restored_library) == 0, "Closing restored library failed");
    check(dlclose(dispatch_library) == 0, "Closing dispatch library failed");
    check(dlclose(library) == 0, "Closing default library failed");
    printf("Success!\n");
    return 0;
}
