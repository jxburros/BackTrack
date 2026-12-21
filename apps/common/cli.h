// Command-line helpers shared by the BackTrack apps' main.cpp: argument parsing, numbers,
// writing files, the CPU check, and the Windows double-click behaviour (open the page, keep
// the window).
#pragma once

#include "backtrack/common.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#define BACKTRACK_X86 1
#if defined(_MSC_VER)
#include <intrin.h>
#include <immintrin.h>
#else
#include <cpuid.h>
#endif
#endif

#ifdef _WIN32
#include <io.h>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

namespace backtrack::cli {

inline bool stderr_is_terminal() {
#ifdef _WIN32
    return _isatty(_fileno(stderr));
#else
    return isatty(fileno(stderr));
#endif
}

// True when Windows made a console just for us, as it does when the .exe is double-clicked:
// that window closes the moment we exit, so printing usage would only flash it.
inline bool started_by_double_click() {
#ifdef _WIN32
    DWORD ids[2];
    return GetConsoleProcessList(ids, 2) == 1;
#else
    return false;
#endif
}

inline void open_in_browser(const std::string & url) {
#ifdef _WIN32
    ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    (void)url;
#endif
}

struct Args {
    std::vector<std::string> positional;
    std::map<std::string, std::vector<std::string>> opts;
    std::vector<std::string> flags;

    bool flag(const std::string & f) const { return std::find(flags.begin(), flags.end(), f) != flags.end(); }
    std::string get(const std::string & k, const std::string & fallback = "") const {
        auto it = opts.find(k);
        return it == opts.end() ? fallback : it->second.back();
    }
    std::vector<std::string> all(const std::string & k) const {
        auto it = opts.find(k);
        return it == opts.end() ? std::vector<std::string>{} : it->second;
    }
};

// `flags` take no value; any other --option takes the next argument unless that is another
// option (then it is recorded as a flag, which the command reports as missing its value).
// With `options` (the app's options that take a value), any option in neither list is an
// error that names it, so a typo is not silently ignored.
inline Args parse_args(int argc, char ** argv, int first, const std::vector<std::string> & flags,
                       const std::vector<std::string> * options = nullptr) {
    static const std::map<std::string, std::string> kAlias = {{"-o", "--output"}, {"-h", "--help"}};
    auto known = [&](const std::string & name) {
        return !options || std::find(flags.begin(), flags.end(), name) != flags.end() ||
               std::find(options->begin(), options->end(), name) != options->end();
    };
    Args a;
    for (int i = first; i < argc; i++) {
        std::string s = argv[i];
        if (kAlias.count(s)) s = kAlias.at(s);
        if (s.rfind("--", 0) == 0 && s.size() > 2) {
            size_t eq = s.find('=');
            const std::string name = s.substr(0, eq);
            if (!known(name)) throw BadInput("unknown option " + name + " (see --help)");
            if (eq != std::string::npos) {
                a.opts[name].push_back(s.substr(eq + 1));
            } else if (std::find(flags.begin(), flags.end(), s) != flags.end()) {
                a.flags.push_back(s);
            } else if (i + 1 >= argc || std::string(argv[i + 1]).rfind("--", 0) == 0) {
                a.flags.push_back(s);  // no value: a flag (`models --json`), or an error the command reports
            } else {
                a.opts[s].push_back(argv[++i]);
            }
        } else if (options && s.size() > 1 && s[0] == '-' && !std::isdigit(static_cast<unsigned char>(s[1])) && s[1] != '.') {
            throw BadInput("unknown option " + s + " (see --help)");
        } else {
            a.positional.push_back(s);
        }
    }
    return a;
}

inline Args parse_args(int argc, char ** argv, int first, const std::vector<std::string> & flags,
                       const std::vector<std::string> & options) {
    return parse_args(argc, argv, first, flags, &options);
}

inline double to_number(const std::string & s, const std::string & what) {
    char * end = nullptr;
    double v = std::strtod(s.c_str(), &end);
    if (s.empty() || *end || !std::isfinite(v)) throw BadInput(what + " must be a number");
    return v;
}

// A whole number from lo to hi (ports, counts, sizes): no negatives cast to size_t.
inline long long to_count(const std::string & s, const std::string & what, long long lo, long long hi) {
    double v = to_number(s, what);
    if (v != std::floor(v) || v < double(lo) || v > double(hi))
        throw BadInput(what + " must be a whole number from " + std::to_string(lo) + " to " + std::to_string(hi));
    return static_cast<long long>(v);
}

inline void write_file(const std::string & path, const std::vector<uint8_t> & bytes) {
    std::ofstream f(path, std::ios::binary);
    if (!f) throw BadInput("cannot write " + path);
    f.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    if (!f) throw BadInput("cannot write " + path);
}

// x86 release builds run ggml's CPU kernels compiled for AVX2, FMA and F16C (and whatever
// else ggml was configured with); on an older CPU they would die with an illegal instruction.
// CMakeLists.txt defines BACKTRACK_NEEDS_<feature> for each instruction set the ggml CPU
// backend was built to require (none with GGML_NATIVE, which builds for the machine itself,
// or with GGML_BACKEND_DL, which picks a variant at run time). BackTrack's own code is not
// built with those flags, so this check runs anywhere. Returns the missing ones, "/"-joined.
inline std::string missing_cpu_features() {
    std::string missing;
#if defined(BACKTRACK_X86)
    auto need = [&missing](bool have, const char * name) {
        if (!have) missing += (missing.empty() ? "" : "/") + std::string(name);
    };
    unsigned r1[4] = {0, 0, 0, 0}, r7[4] = {0, 0, 0, 0};
    unsigned long long xcr0 = 0;
#if defined(_MSC_VER)
    int regs[4];
    __cpuid(regs, 0);
    const int max_leaf = regs[0];
    __cpuid(regs, 1);
    for (int i = 0; i < 4; i++) r1[i] = unsigned(regs[i]);
    if (max_leaf >= 7) {
        __cpuidex(regs, 7, 0);
        for (int i = 0; i < 4; i++) r7[i] = unsigned(regs[i]);
    }
    if (r1[2] & (1u << 27)) xcr0 = _xgetbv(0);
#else
    __get_cpuid(1, &r1[0], &r1[1], &r1[2], &r1[3]);
    __get_cpuid_count(7, 0, &r7[0], &r7[1], &r7[2], &r7[3]);
    if (r1[2] & (1u << 27)) {  // OSXSAVE: the OS saves the vector registers, and says which
        unsigned lo = 0, hi = 0;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        xcr0 = (static_cast<unsigned long long>(hi) << 32) | lo;
    }
    __builtin_cpu_init();
#endif
    const bool ymm = (xcr0 & 0x6) == 0x6, zmm = (xcr0 & 0xe6) == 0xe6;
    (void)ymm;
    (void)zmm;
#if defined(_MSC_VER)
    const bool sse42 = r1[2] & (1u << 20), avx = (r1[2] & (1u << 28)) && ymm, avx2 = (r7[1] & (1u << 5)) && ymm,
               fma = (r1[2] & (1u << 12)) && ymm, bmi2 = r7[1] & (1u << 8), avx512f = (r7[1] & (1u << 16)) && zmm;
#else
    const bool sse42 = __builtin_cpu_supports("sse4.2"), avx = __builtin_cpu_supports("avx"), avx2 = __builtin_cpu_supports("avx2"),
               fma = __builtin_cpu_supports("fma"), bmi2 = __builtin_cpu_supports("bmi2"), avx512f = __builtin_cpu_supports("avx512f");
#endif
    const bool f16c = (r1[2] & (1u << 29)) && ymm;  // no __builtin_cpu_supports name for it in every compiler
    (void)sse42; (void)avx; (void)avx2; (void)fma; (void)bmi2; (void)avx512f; (void)f16c; (void)need;
#if defined(BACKTRACK_NEEDS_SSE42)
    need(sse42, "SSE4.2");
#endif
#if defined(BACKTRACK_NEEDS_AVX)
    need(avx, "AVX");
#endif
#if defined(BACKTRACK_NEEDS_AVX2)
    need(avx2, "AVX2");
#endif
#if defined(BACKTRACK_NEEDS_FMA)
    need(fma, "FMA");
#endif
#if defined(BACKTRACK_NEEDS_F16C)
    need(f16c, "F16C");
#endif
#if defined(BACKTRACK_NEEDS_BMI2)
    need(bmi2, "BMI2");
#endif
#if defined(BACKTRACK_NEEDS_AVX512F)
    need(avx512f, "AVX-512F");
#endif
#endif
    return missing;
}

// Exits with a clear message instead of a crash on a CPU the build cannot run on.
inline void require_cpu_features() {
    const std::string missing = missing_cpu_features();
    if (missing.empty()) return;
    std::fprintf(stderr,
                 "error: this build needs a CPU with AVX2/FMA/F16C (this one lacks %s).\n"
                 "Build BackTrack from source on this machine instead (docs/building.md; the default build targets the CPU it runs on).\n",
                 missing.c_str());
    std::exit(1);
}

} // namespace backtrack::cli

#if defined(BACKTRACK_X86) && !defined(_MSC_VER) && (defined(__GNUC__) || defined(__clang__))
// Before any static initialiser (ggml's included) can run a vector instruction; main() calls
// require_cpu_features() again for compilers without constructor priorities.
__attribute__((constructor(101))) static void backtrack_cpu_check_early() { backtrack::cli::require_cpu_features(); }
#endif
