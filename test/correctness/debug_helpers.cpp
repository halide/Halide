#include "Halide.h"

#include <cstdlib>
#include <iomanip>
#include <sstream>

using namespace Halide;
using namespace Halide::Internal;

namespace {
void set_env(const char *name, const char *val) {
#ifdef _WIN32
    _putenv_s(name, val);
#else
    setenv(name, val, /*overwrite*/ 1);
#endif
}

void write_from_fn(std::ostream &os) {
    os << "from-fn";
}

int void_fn_calls = 0;
void count_void_fn() {
    ++void_fn_calls;
}

std::ostream &custom_manip(std::ostream &os) {
    return os << "[manip]";
}

std::ios &custom_ios_manip(std::ios &s) {
    s.fill('0');
    return s;
}

struct NonVoidCallable {
    mutable int calls = 0;
    int operator()(std::ostream &) const {
        ++calls;
        return 1;
    }
    int operator()() const {
        ++calls;
        return 2;
    }
};

std::ostream &operator<<(std::ostream &os, const NonVoidCallable &) {
    return os << "streamed-callable";
}
}  // namespace

int main(int argc, char **argv) {
    set_env("HL_DEBUG_CODEGEN", "0;tag:parallel-schedule");
    internal_assert(!consume_jit_execution_debug());

    // debug_stream_sink() looks up where a DebugStream's contents will
    // really end up
    {
        std::ostringstream unrelated;
        internal_assert(debug_stream_sink(unrelated) == DebugStreamSink::None);
        internal_assert(debug_stream_sink(std::cout) == DebugStreamSink::None);
        internal_assert(debug_stream_sink(std::cerr) == DebugStreamSink::None);

        // With HL_DEBUG_CODEGEN_LOG_FILE unset, debug() output defaults to
        // stderr, so a fresh DebugStream should report that
        DebugStream stream;
        std::ostream &os = stream.stream();
        internal_assert(&os != &std::cerr);
        internal_assert(debug_stream_sink(os) == DebugStreamSink::Cerr);
    }

    {
        Var x("x"), y("y"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        Func gpu("gpu");
        gpu(x, y) = x + y;
        std::ostringstream messages;
        auto *old_buffer = std::cerr.rdbuf(messages.rdbuf());
        gpu.gpu_tile(x, y, xo, yo, xi, yi, 8, 8);
        gpu.gpu_blocks(xo, yo).gpu_threads(xi, yi);
        std::cerr.rdbuf(old_buffer);
        internal_assert(messages.str().find("Scheduling parallel loop: ") == std::string::npos);
        internal_assert(!consume_jit_execution_debug());

        Func cpu("cpu");
        cpu(x, y) = x + y;
        old_buffer = std::cerr.rdbuf(messages.rdbuf());
        cpu.parallel(y, 4);
        std::cerr.rdbuf(old_buffer);
        internal_assert(messages.str().find("Scheduling parallel loop: y") != std::string::npos);
        internal_assert(consume_jit_execution_debug());
        internal_assert(!consume_jit_execution_debug());
        cpu.parallel(x);
        internal_assert(!consume_jit_execution_debug());
    }

    // End-to-end: IRPrinter must actually emit ANSI color codes when writing
    // into a DebugStream, both directly and through a DebugStreamProxy
    // callback. HL_COLORS is read fresh on every IRPrinter construction
    // (unlike HL_DEBUG_CODEGEN_LOG_FILE, which is cached process-wide), so
    // setting it here takes effect immediately without needing a child process.
    {
        set_env("HL_COLORS", "1");
        Var x;
        {
            DebugStream stream;
            stream.stream() << (x + 1);
            std::string printed = stream.str();
            stream.str("");  // Discard before the destructor flushes to stderr.
            internal_assert(printed.find('\033') != std::string::npos)
                << "expected ANSI color codes in: " << printed;
        }
        {
            DebugStream stream;
            stream.proxy() << [&](std::ostream &os) {
                internal_assert(debug_stream_sink(os) == DebugStreamSink::Cerr);
                os << (x + 1);
            };
            std::string printed = stream.str();
            stream.str("");
            internal_assert(printed.find('\033') != std::string::npos)
                << "expected ANSI color codes via DebugStreamProxy callback in: " << printed;
        }
        set_env("HL_COLORS", "0");
    }

    // DebugStreamProxy: void(std::ostream&) and void() callbacks, chaining,
    // stream manipulators, null-pointer-constant literals, and non-void
    // streamable callables.
    {
        // void(std::ostream&) lambda + trailing chaining
        {
            DebugStream stream;
            stream.proxy() << [&](std::ostream &os) {
                internal_assert(debug_stream_sink(os) == DebugStreamSink::Cerr);
                os << "a=" << 1;
            } << " b=" << 2;
            std::string out = stream.str();
            stream.str("");
            internal_assert(out == "a=1 b=2") << "got: " << out;
        }

        // Mutable, generic, and function-pointer void(std::ostream&) callbacks
        {
            DebugStream stream;
            int n = 41;
            stream.proxy() << [n](std::ostream &os) mutable { os << ++n; };
            stream.proxy() << [&](auto &os) { os << ","; };
            stream.proxy() << write_from_fn;
            std::string out = stream.str();
            stream.str("");
            internal_assert(out == "42,from-fn") << "got: " << out;
        }

        // void() callbacks (lambda and function pointer)
        {
            DebugStream stream;
            int calls = 0;
            void_fn_calls = 0;
            stream.proxy() << [&] { ++calls; };
            stream.proxy() << count_void_fn;
            internal_assert(calls == 1);
            internal_assert(void_fn_calls == 1);
            internal_assert(stream.str().empty());
            stream.proxy() << [&] { ++calls; } << "after";
            std::string out = stream.str();
            stream.str("");
            internal_assert(calls == 2);
            internal_assert(out == "after") << "got: " << out;
        }

        // Standard and custom stream manipulators as first operand, plus 0
        {
            DebugStream stream;
            stream.proxy() << std::hex << 255 << std::dec << " " << 10;
            stream.proxy() << std::endl;
            stream.proxy() << std::flush;
            stream.proxy() << std::boolalpha << true << std::noboolalpha << " ";
            stream.proxy() << std::setw(4) << 7 << " ";
            stream.proxy() << custom_ios_manip << std::setw(3) << 7 << " ";
            stream.proxy() << std::fixed << std::setprecision(1) << 1.5 << " ";
            stream.proxy() << custom_manip << " ";
            stream.proxy() << 0;
            std::string out = stream.str();
            stream.str("");
            internal_assert(out == "ff 10\ntrue    7 007 1.5 [manip] 0") << "got: " << out;
        }

        // Non-void callables must stream via operator<<, not be invoked.
        {
            DebugStream stream;
            NonVoidCallable callable;
            stream.proxy() << callable;
            std::string out = stream.str();
            stream.str("");
            internal_assert(callable.calls == 0);
            internal_assert(out == "streamed-callable") << "got: " << out;
        }

        // End-to-end debug() macro: active callbacks run, inactive ones do not.
        {
            std::ostringstream messages;
            auto *old_buffer = std::cerr.rdbuf(messages.rdbuf());
            int active_void_calls = 0;
            int inactive_calls = 0;
            debug(0) << [&](std::ostream &os) {
                os << "active-callback";
            } << "!";
            debug(0) << [&] { ++active_void_calls; };
            debug(1) << [&](std::ostream &os) {
                ++inactive_calls;
                os << "should-not-print";
            };
            debug(1) << [&] { ++inactive_calls; };
            std::cerr.rdbuf(old_buffer);
            internal_assert(active_void_calls == 1);
            internal_assert(inactive_calls == 0);
            internal_assert(messages.str() == "active-callback!")
                << "got: " << messages.str();
        }
    }

    // A bare verbosity matches purely on level, at any location.
    internal_assert(debug_spec_accepts("2", 0, "", "any.cpp", "any", 1));
    internal_assert(debug_spec_accepts("2", 2, "", "any.cpp", "any", 1));
    internal_assert(!debug_spec_accepts("2", 3, "", "any.cpp", "any", 1));

    // Filenames are matched as suffixes, subject to the verbosity bound.
    internal_assert(debug_spec_accepts("4,CodeGen_LLVM.cpp", 4, "", "src/CodeGen_LLVM.cpp", "f", 10));
    internal_assert(!debug_spec_accepts("4,CodeGen_LLVM.cpp", 4, "", "src/Simplify.cpp", "f", 10));
    internal_assert(!debug_spec_accepts("4,CodeGen_LLVM.cpp", 5, "", "src/CodeGen_LLVM.cpp", "f", 10));

    // Line ranges are inclusive on both ends.
    internal_assert(debug_spec_accepts("3,Simplify.cpp:100-180", 3, "", "src/Simplify.cpp", "f", 100));
    internal_assert(debug_spec_accepts("3,Simplify.cpp:100-180", 3, "", "src/Simplify.cpp", "f", 180));
    internal_assert(!debug_spec_accepts("3,Simplify.cpp:100-180", 3, "", "src/Simplify.cpp", "f", 99));
    internal_assert(!debug_spec_accepts("3,Simplify.cpp:100-180", 3, "", "src/Simplify.cpp", "f", 181));

    // A single line means low == high.
    internal_assert(debug_spec_accepts("3,Simplify.cpp:100", 3, "", "src/Simplify.cpp", "f", 100));
    internal_assert(!debug_spec_accepts("3,Simplify.cpp:100", 3, "", "src/Simplify.cpp", "f", 101));

    // Functions are also matched as suffixes.
    internal_assert(debug_spec_accepts("2@visit", 2, "", "any.cpp", "visit", 1));
    internal_assert(debug_spec_accepts("2@visit", 2, "", "any.cpp", "IRVisitor::visit", 1));
    internal_assert(!debug_spec_accepts("2@visit", 2, "", "any.cpp", "mutate", 1));

    // File, line, and function qualifiers combine (all must hold).
    internal_assert(debug_spec_accepts("3,Simplify.cpp:100-180@visit", 3, "", "Simplify.cpp", "visit", 150));
    internal_assert(!debug_spec_accepts("3,Simplify.cpp:100-180@visit", 3, "", "Simplify.cpp", "mutate", 150));

    // Rules separated by ';' are OR-ed together.
    internal_assert(debug_spec_accepts("1;4,CodeGen_LLVM.cpp@compile", 1, "", "whatever.cpp", "g", 5));
    internal_assert(debug_spec_accepts("1;4,CodeGen_LLVM.cpp@compile", 4, "", "CodeGen_LLVM.cpp", "compile", 5));
    internal_assert(!debug_spec_accepts("1;4,CodeGen_LLVM.cpp@compile", 4, "", "CodeGen_LLVM.cpp", "other", 5));

    // An empty spec behaves like verbosity 0: only debug(0) prints.
    internal_assert(debug_spec_accepts("", 0, "", "any.cpp", "f", 1));
    internal_assert(!debug_spec_accepts("", 1, "", "any.cpp", "f", 1));

    // A malformed rule is skipped (and warns on stderr); with no valid rules,
    // nothing matches. A valid rule alongside it still takes effect.
    internal_assert(!debug_spec_accepts("garbage", 0, "", "any.cpp", "f", 1));
    internal_assert(debug_spec_accepts("2;garbage", 2, "", "any.cpp", "f", 1));

    // A tag rule matches a call site with the same tag, at any verbosity,
    // regardless of file/function/line.
    internal_assert(debug_spec_accepts("tag:counterexample", 1, "counterexample", "any.cpp", "any", 1));
    internal_assert(debug_spec_accepts("tag:counterexample", 100, "counterexample", "other.cpp", "other", 999));

    // A tag rule does not match a different (or absent/untagged) tag.
    internal_assert(!debug_spec_accepts("tag:counterexample", 1, "non-monotonic", "any.cpp", "any", 1));
    internal_assert(!debug_spec_accepts("tag:counterexample", 1, "", "any.cpp", "any", 1));

    // An ordinary verbosity/file rule still matches a tagged call site: the
    // tag is irrelevant to non-tag rules.
    internal_assert(debug_spec_accepts("1,Simplify.cpp", 1, "counterexample", "src/Simplify.cpp", "can_prove", 448));

    // `tag:` with no name is malformed (skipped; matches nothing).
    internal_assert(!debug_spec_accepts("tag:", 1, "", "any.cpp", "f", 1));
    internal_assert(!debug_spec_accepts("tag:", 1, "counterexample", "any.cpp", "f", 1));

    // Tag rules OR correctly alongside other rules when ';'-separated.
    internal_assert(debug_spec_accepts("1;tag:counterexample", 5, "counterexample", "any.cpp", "f", 1));
    internal_assert(debug_spec_accepts("1;tag:counterexample", 1, "", "any.cpp", "f", 1));
    internal_assert(!debug_spec_accepts("1;tag:counterexample", 5, "", "any.cpp", "f", 1));

    // A comma-separated tag:a,b,c list matches any of its names, at any
    // verbosity, and rejects names outside the list.
    internal_assert(debug_spec_accepts("tag:counterexample,non-monotonic", 1, "counterexample", "any.cpp", "f", 1));
    internal_assert(debug_spec_accepts("tag:counterexample,non-monotonic", 100, "non-monotonic", "any.cpp", "f", 1));
    internal_assert(!debug_spec_accepts("tag:counterexample,non-monotonic", 1, "other", "any.cpp", "f", 1));
    internal_assert(!debug_spec_accepts("tag:counterexample,non-monotonic", 1, "", "any.cpp", "f", 1));

    // Empty entries within a comma-separated tag list are simply skipped,
    // consistent with how ';'-separated rules tolerate empty entries.
    internal_assert(debug_spec_accepts("tag:counterexample,,non-monotonic", 1, "non-monotonic", "any.cpp", "f", 1));

    // A tag list that reduces to no names at all is malformed.
    internal_assert(!debug_spec_accepts("tag:,", 1, "", "any.cpp", "f", 1));

    printf("Success!\n");
    return 0;
}
