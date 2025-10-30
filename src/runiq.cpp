// MIT License
// runiq 0.1.0 — regex-aware uniq for streams
// Build: g++ -std=c++20 -O2 -o runiq src/runiq.cpp
//        (or use the CMakeLists provided in this project)
// Created by Araray Velho

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <optional>
#include <queue>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

static void die(const std::string& msg, int code=2) {
    std::cerr << "runiq: error: " << msg << "\n";
    std::exit(code);
}
static void warn(const std::string& msg) { std::cerr << "runiq: warning: " << msg << "\n"; }

// -------------------------------
// Options & CLI
// -------------------------------

/** Key selection strategy.
 *  - Match   : use regex match (group 0 or group N via --group)
 *  - Line    : use entire line as key (still only applied to matched lines)
 *  - GroupN  : use capture group specified inside --key group:N
 */
enum class KeyMode { Match, Line, GroupN };

struct Options {
    // Selection / matching
    std::string match_regex;  ///< empty => apply to all lines
    bool ignore_case = false;
    bool invert_match = false;
    bool only_matched = false;

    // Dedupe modes
    bool consecutive = true;  ///< default like uniq
    bool global = false;
    size_t window = 0;        ///< sliding window for global mode; 0 => unbounded

    // Output filtering
    bool count = false;             ///< consecutive mode only
    bool print_duplicates = false;  ///< like uniq -d

    // Key selection
    KeyMode key_mode = KeyMode::Match;
    int group_index = 0;            ///< kept for back-compat; applies when key_mode==Match
    int key_group_index = 0;        ///< used when key_mode==GroupN

    // Diagnostics
    bool debug_keys = false;

    // Files (empty => stdin)
    std::vector<std::string> files;
};

static void print_version() { std::cout << "runiq 0.1.0\n"; }

static void print_help() {
    std::cout <<
R"(runiq — regex-aware uniq for streams

Usage:
  runiq [options] [--] [file ...]

Selection:
  -m, --match REGEX          Regex that selects which lines are subject to dedupe.
  -i, --ignore-case          Case-insensitive regex & key comparison.
  -v, --invert-match         Apply dedupe to lines that do NOT match REGEX.
  -o, --only-matched         Only print lines that are subject to dedupe (drop others).

Dedupe scope:
  -C, --consecutive          Collapse consecutive duplicates (uniq-like). [Default]
  -G, --global               Suppress duplicates across the entire stream.
  -w, --window N             In --global mode, treat duplicates within the last N unique keys.

What is a "duplicate"?
  -K, --key {match|line|group:N}
        match    → use entire regex match (group 0). With -g/--group, use that capture group. [Default]
        line     → use the entire line as the key (still only for selected lines).
        group:N  → use capture group N (0..N) as the key.
  -g, --group N              (Back-compat) Capture group for --key match. Ignored if --key group:M is used.

Output shaping:
  -c, --count                (Consecutive mode) prefix groups with counts.
  -d, --print-duplicates     Print only duplicate groups/lines.

Diagnostics:
  --debug-keys               Print "KEY<TAB>LINE" to stderr for every subject line.

Other:
  -h, --help                 Show help.
  -V, --version              Show version.
  --                         End of options.

Examples:
  # Global dedupe of PatternA/PatternB noise by full line:
  runiq -m '^\[(PatternA|PatternB)\]\s' -K line -G < in.log > out.log

  # Use capture group 1 as key:
  runiq -m 'Loading something from:\s+(.*\.ext)$' -K group:1 -G < in.log
)";
}

// Minimal argv parser; avoids external deps.
static Options parse_args(int argc, char** argv) {
    Options opt;
    bool end_of_options = false;
    bool key_explicit = false;
    bool group_explicit = false;

    auto parse_key = [&](const std::string& spec) {
        if (spec == "match") { opt.key_mode = KeyMode::Match; return; }
        if (spec == "line")  { opt.key_mode = KeyMode::Line;  return; }
        if (spec.rfind("group:", 0) == 0) {
            std::string n = spec.substr(6);
            if (n.empty()) die("--key group:N requires N");
            try {
                int k = std::stoi(n);
                if (k < 0) die("--key group:N requires N >= 0");
                opt.key_mode = KeyMode::GroupN;
                opt.key_group_index = k;
                return;
            } catch (...) {
                die("invalid --key value: " + spec);
            }
        }
        die("invalid --key value: " + spec);
    };

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* name){ if (i+1 >= argc) die(std::string("missing value for ")+name); };

        if (!end_of_options && a == "--") { end_of_options = true; continue; }
        if (!end_of_options && (a == "-h" || a == "--help")) { print_help(); std::exit(0); }
        if (!end_of_options && (a == "-V" || a == "--version")) { print_version(); std::exit(0); }

        if (!end_of_options && (a == "-m" || a == "--match")) { need(a.c_str()); opt.match_regex = argv[++i]; continue; }
        if (!end_of_options && (a == "-i" || a == "--ignore-case")) { opt.ignore_case = true; continue; }
        if (!end_of_options && (a == "-v" || a == "--invert-match")) { opt.invert_match = true; continue; }
        if (!end_of_options && (a == "-o" || a == "--only-matched")) { opt.only_matched = true; continue; }

        if (!end_of_options && (a == "-C" || a == "--consecutive")) { opt.consecutive = true; opt.global = false; continue; }
        if (!end_of_options && (a == "-G" || a == "--global")) { opt.global = true; opt.consecutive = false; continue; }
        if (!end_of_options && (a == "-w" || a == "--window")) { need(a.c_str()); long long v = std::stoll(argv[++i]); if (v <= 0) die("--window must be > 0"); opt.window = static_cast<size_t>(v); continue; }

        if (!end_of_options && (a == "-K" || a == "--key")) { need(a.c_str()); parse_key(argv[++i]); key_explicit = true; continue; }
        if (!end_of_options && (a == "-g" || a == "--group")) { need(a.c_str()); opt.group_index = std::stoi(argv[++i]); if (opt.group_index < 0) die("--group must be >= 0"); group_explicit = true; continue; }

        if (!end_of_options && (a == "-c" || a == "--count")) { opt.count = true; continue; }
        if (!end_of_options && (a == "-d" || a == "--print-duplicates")) { opt.print_duplicates = true; continue; }
        if (!end_of_options && (a == "--debug-keys")) { opt.debug_keys = true; continue; }

        if (!end_of_options && !a.empty() && a[0] == '-') die(std::string("unknown option: ")+a);
        opt.files.emplace_back(a);
    }

    if (opt.global && opt.count) {
        warn("--count ignored in --global mode (not supported in v1.1)");
        opt.count = false;
    }
    if (group_explicit && key_explicit && opt.key_mode != KeyMode::Match) {
        warn("--group ignored because --key is not 'match'");
    }
    return opt;
}

// -------------------------------
// Regex matcher
// -------------------------------

struct RegexMatcher {
    std::optional<std::regex> re;
    std::regex_constants::syntax_option_type flags{ std::regex_constants::ECMAScript };

    explicit RegexMatcher(const Options& opt) {
        if (opt.ignore_case) flags = flags | std::regex_constants::icase;
        if (!opt.match_regex.empty()) {
            try { re.emplace(opt.match_regex, flags); }
            catch (const std::regex_error& e) { die(std::string("invalid regex: ")+e.what()); }
        }
    }

    struct Result {
        bool subject = false;      ///< true if this line is *subject* to dedupe
        std::string key;           ///< dedupe key (valid only if subject==true)
    };

    Result evaluate(std::string_view line_sv,
                    const Options& opt) const {
        std::string line(line_sv); // we need a C-string for std::regex_search
        if (!re.has_value()) {
            // No regex: either everything is subject, or nothing if invert
            if (opt.invert_match) return { false, {} };
            // Key selection without regex:
            if (opt.key_mode == KeyMode::Line) return { true, line };
            // For Match or GroupN with no regex, fallback to entire line
            return { true, line };
        }

        std::cmatch m;
        bool ok = std::regex_search(line.c_str(), m, *re);
        if (opt.invert_match) ok = !ok;
        if (!ok) return { false, {} };

        switch (opt.key_mode) {
            case KeyMode::Line:
                return { true, line };
            case KeyMode::Match: {
                int gi = opt.group_index;
                if (gi < 0) gi = 0;
                if (gi < static_cast<int>(m.size())) return { true, m.str(gi) };
                // out-of-range -> fallback to whole match
                return { true, m.str(0) };
            }
            case KeyMode::GroupN: {
                int gi = opt.key_group_index;
                if (gi < static_cast<int>(m.size())) return { true, m.str(gi) };
                // out-of-range -> fallback to whole match
                return { true, m.str(0) };
            }
        }
        return { true, line }; // unreachable; keeps compiler happy
    }
};

// -------------------------------
// I/O helpers
// -------------------------------

static bool read_line(std::istream& in, std::string& out) {
    out.clear();
    if (!std::getline(in, out)) return false;
    return true; // no trailing '\n' in 'out'
}

struct SlidingWindowSet {
    size_t capacity{0};
    std::unordered_set<std::string> set;
    std::queue<std::string> fifo;

    explicit SlidingWindowSet(size_t cap) : capacity(cap) {}

    bool contains(const std::string& k) const { return set.find(k) != set.end(); }

    void insert(const std::string& k) {
        if (capacity == 0) { set.insert(k); return; }
        if (set.insert(k).second) {
            fifo.push(k);
            if (set.size() > capacity) {
                const auto& victim = fifo.front();
                set.erase(victim);
                fifo.pop();
            }
        }
    }
};

// -------------------------------
// Engines
// -------------------------------

static void maybe_debug(const Options& opt, const std::string& key, const std::string& line) {
    if (opt.debug_keys) std::cerr << key << '\t' << line << '\n';
}

static void process_consecutive(std::istream& in, std::ostream& out, const Options& opt, const RegexMatcher& rm) {
    std::string line;
    bool have_group = false;
    std::string last_key;
    std::string last_line;
    size_t count = 0;

    auto flush = [&]() {
        if (!have_group) return;
        if (opt.print_duplicates) {
            if (count >= 2) {
                if (opt.count) out << count << '\t' << last_line << '\n';
                else           out << last_line << '\n';
            }
        } else {
            if (opt.count) out << count << '\t' << last_line << '\n';
            else           out << last_line << '\n';
        }
        have_group = false; count = 0; last_key.clear(); last_line.clear();
    };

    while (read_line(in, line)) {
        auto result = rm.evaluate(line, opt);
        if (!result.subject) {
            flush();
            if (!opt.only_matched) out << line << '\n';
            continue;
        }
        maybe_debug(opt, result.key, line);

        if (!have_group) {
            have_group = true; last_key = result.key; last_line = line; count = 1; continue;
        }
        if (result.key == last_key) {
            ++count; // keep first representative
        } else {
            flush();
            have_group = true; last_key = result.key; last_line = line; count = 1;
        }
    }
    flush();
}

static void process_global(std::istream& in, std::ostream& out, const Options& opt, const RegexMatcher& rm) {
    SlidingWindowSet seen(opt.window);
    std::string line;

    while (read_line(in, line)) {
        auto result = rm.evaluate(line, opt);
        if (!result.subject) {
            if (!opt.only_matched) out << line << '\n';
            continue;
        }
        maybe_debug(opt, result.key, line);

        const bool already = seen.contains(result.key);
        if (opt.print_duplicates) {
            if (already) out << line << '\n';
            else seen.insert(result.key);
        } else {
            if (!already) { out << line << '\n'; seen.insert(result.key); }
            // else: suppress duplicate
        }
    }
}

static int process_file(const std::string& path, const Options& opt, const RegexMatcher& rm) {
    std::ifstream f(path, std::ios::in);
    if (!f.is_open()) { warn(std::string("cannot open '") + path + "': " + std::strerror(errno)); return 1; }
    if (opt.global) process_global(f, std::cout, opt, rm);
    else            process_consecutive(f, std::cout, opt, rm);
    return 0;
}

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);
    Options opt = parse_args(argc, argv);
    RegexMatcher rm(opt);

    if (opt.files.empty()) {
        if (opt.global) process_global(std::cin, std::cout, opt, rm);
        else            process_consecutive(std::cin, std::cout, opt, rm);
        return 0;
    }

    int rc = 0;
    for (const auto& p : opt.files) rc |= process_file(p, opt, rm);
    return rc;
}
