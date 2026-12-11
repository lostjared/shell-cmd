/**
 * @file cmd.cpp
 * @brief shell-cmd v1.4.0 Recursively find files matching a regex and execute a shell command for each match.
 * @details Walks a directory tree using std::filesystem, applies metadata filters (size, time,
 *          permissions, ownership, type), substitutes placeholders in a command template, and
 *          executes the resulting command for every matched entry. Supports parallel execution,
 *          exclude patterns (regex or glob via @c -i / @c --glob-exclude), confirm mode,
 *          stop-on-error, list-all mode (@c -l / @c --list-all) which collects all matched
 *          paths and runs the command once with @c %%0 expanded to the full list, and expression
 *          filters (@c -f / @c --expr) which allow combining @c glob(), @c regex(), and
 *          @c regex_match() predicates with boolean operators @c and, @c or, and @c not.
 * @see https://lostsidedead.biz
 * @par License
 * MIT
 */

#include "argx.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <grp.h>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <print>
#include <pwd.h>
#include <regex>
#include <signal.h>
#include <span>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

extern char **environ;

/**
 * @brief Check whether to use color output on the given file descriptor.
 * @details Respects the NO_COLOR environment variable convention (https://no-color.org/).
 * @param fd File descriptor to check (1 = stdout, 2 = stderr).
 * @return true if the fd is a terminal and NO_COLOR is not set.
 */
static bool use_color(int fd) {
    if (std::getenv("NO_COLOR") != nullptr)
        return false;
    return isatty(fd) != 0;
}

/**
 * @brief Print a colored error message to stderr.
 * @details Prefixes the message with "Error: " (bold red when color is enabled).
 * @param msg The error message to print.
 */
static void print_error(const std::string &msg) {
    if (use_color(2))
        std::println(std::cerr, "\x1b[1;31mError:\x1b[0m {}", msg);
    else
        std::println(std::cerr, "Error: {}", msg);
}

/// @brief Comparison operator for size and time filters.
enum class CmpOp {
    EQ,
    LT,
    GT
};

/// @brief Holds a parsed size filter with comparison operator and byte threshold.
struct SizeFilter {
    bool active = false;  ///< Whether this filter is enabled.
    CmpOp op = CmpOp::EQ; ///< Comparison direction (equal, less-than, greater-than).
    uintmax_t bytes = 0;  ///< Size threshold in bytes.
};

/// @brief Holds a parsed modification-time filter with comparison operator and day count.
struct TimeFilter {
    bool active = false;  ///< Whether this filter is enabled.
    CmpOp op = CmpOp::EQ; ///< Comparison direction.
    int days = 0;         ///< Age threshold in days.
};

enum class RegExMode {
    REGEX_SEARCH = 1,
    REGEX_MATCH
};

enum class CaseMode {
    SENSITIVE,
    INSENSITIVE,
    SMART
};

/// @brief Aggregates all runtime options parsed from the command line.
struct Options {
    bool dry_run = false;                     ///< Print commands without executing.
    std::string output_path;                  ///< Save expanded commands to this script.
    bool verbose = false;                     ///< Print commands to stdout before executing.
    bool hidden = false;                      ///< Include hidden (dot) files/directories.
    int max_depth = -1;                       ///< Max recursion depth (-1 = unlimited).
    SizeFilter size_filter;                   ///< Optional size filter.
    TimeFilter mtime_filter;                  ///< Optional modification-time filter.
    std::optional<mode_t> perm_filter;        ///< Parsed octal permissions.
    std::string user_filter;                  ///< Owner username filter.
    std::string group_filter;                 ///< Group name filter.
    char type_filter = 0;                     ///< Type filter: 'f' file, 'd' directory, 'l' symlink.
    std::string exclude_pattern;              ///< Regex (or glob, see glob_exclude) pattern to exclude files/dirs.
    bool stop_on_error = false;               ///< Halt on first command failure.
    bool confirm = false;                     ///< Prompt for confirmation before each command.
    int jobs = 1;                             ///< Number of parallel jobs (1 = sequential).
    std::string shell = "/bin/bash";          ///< Shell to use for command execution.
    std::string shell_name = "bash";          ///< Shell argv[0] name.
    bool collect_all = false;                 ///< If true (via -l/--list-all), collect all matched file paths and run one command with a combined argument list.
    RegExMode mode = RegExMode::REGEX_SEARCH; ///< RegEx mode
    bool glob = false;                        ///< If true, treat search pattern as a glob instead of regex.
    bool glob_exclude = false;                ///< If true (via -i/--glob-exclude), treat exclude pattern as a glob instead of regex.
    std::string expr_str;                     ///< Expression filter string from --expr.
    CaseMode case_mode = CaseMode::SENSITIVE;
    bool fixed_strings = false;                 ///< Treat the positional pattern as literal text.
    bool print_files = false;                   ///< Print paths without invoking a shell.
    bool null_separator = false;                ///< Terminate printed paths with a NUL byte.
    std::optional<std::string> content_pattern; ///< Regex matched against each line of a file.
    bool line_number = false;                   ///< List a record for each matching line.
    bool sort_matches = false;                  ///< Sort results by path and line number.
    std::optional<size_t> take;                 ///< Maximum number of selected matches.
    size_t range_start = 0;                     ///< Number of matches to skip.
    std::optional<size_t> range_length;         ///< Number of matches in the requested range.
};

static Options opts; ///< Global runtime options.

/// @brief Tracks execution statistics printed in the summary.
struct Stats {
    int files_matched = 0;      ///< Number of entries that matched all filters.
    int commands_run = 0;       ///< Number of commands executed (or printed in dry-run).
    int commands_failed = 0;    ///< Number of commands that returned non-zero.
    bool search_failed = false; ///< Whether an input path or file could not be searched.
};

static Stats stats;                           ///< Global execution statistics.
static std::vector<pid_t> child_pids;         ///< PIDs of outstanding child processes (parallel mode).
static bool stop_requested = false;           ///< Set to true when stop-on-error triggers.
static volatile sig_atomic_t interrupted = 0; ///< Set to 1 by SIGINT handler (Ctrl+C).

/**
 * @brief Signal handler for SIGINT (Ctrl+C).
 * @details Sets the interrupted flag so the main loop exits cleanly.
 */
static void sigint_handler(int /*sig*/) {
    interrupted = 1;
}

std::string glob_to_regex(const std::string &glob);
bool matches_filters(const fs::directory_entry &entry);
bool proc_cmd(const std::string &cmd, std::span<const std::string> text,
              std::istream &confirmation_input, std::ostream *script,
              std::optional<size_t> match_index,
              std::string_view quoted_paths = {});
void wait_for_slot();
void wait_all();
std::string replace_string(std::string orig, const std::string &with, const std::string &rep);

/**
 * @brief Convert a glob pattern to an equivalent regex string.
 * @details Escapes regex-special characters and translates glob wildcards:
 *          '*' and '?' use a character class that also matches newlines.
 *          Bracket classes are passed through with '!' or '^' mapped to '^',
 *          and all other special characters are escaped with a backslash.
 *          The result is anchored with '^' and '$'.
 *
 *          Used by @c --glob to convert the search pattern to regex, and by
 *          @c --glob-exclude (@c -i) to convert the exclude pattern to regex.
 * @param glob The glob pattern string, e.g. "*.cpp", "test?", "[!a-z]*".
 * @return The equivalent anchored regex string.
 */
std::string glob_to_regex(const std::string &glob) {
    std::string result;
    result += '^';

    bool in_class = false;

    for (size_t i = 0; i < glob.size(); ++i) {
        char c = glob[i];

        if (in_class) {
            if (c == ']') {
                in_class = false;
                result += ']';
            } else if (c == '\\') {
                result += "\\\\";
            } else {
                result += c;
            }
            continue;
        }

        switch (c) {
        case '*':
            result += R"([\s\S]*)";
            break;
        case '?':
            result += R"([\s\S])";
            break;
        case '[':
            in_class = true;
            result += '[';
            if (i + 1 < glob.size() && (glob[i + 1] == '!' || glob[i + 1] == '^')) {
                result += '^';
                ++i;
            }
            break;
        case '.':
        case '\\':
        case '+':
        case '^':
        case '$':
        case '|':
        case '(':
        case ')':
        case '{':
        case '}':
            result += '\\';
            result += c;
            break;
        default:
            result += c;
            break;
        }
    }

    if (in_class)
        result += '\\';

    result += '$';
    return result;
}

static std::string literal_to_regex(std::string_view pattern) {
    constexpr std::string_view special = R"(\.^$|()[]{}*+?)";
    std::string result;
    for (char c : pattern) {
        if (special.contains(c))
            result += '\\';
        result += c;
    }
    return result;
}

static std::regex_constants::syntax_option_type regex_flags(std::string_view pattern) {
    auto flags = std::regex::ECMAScript;
    if (opts.case_mode == CaseMode::INSENSITIVE ||
        (opts.case_mode == CaseMode::SMART &&
         pattern.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == std::string_view::npos))
        flags |= std::regex::icase;
    return flags;
}

static bool regex_matches(const std::string &text, const std::regex &pattern) {
    if (opts.mode == RegExMode::REGEX_MATCH)
        return std::regex_match(text, pattern);
    return std::regex_search(text, pattern);
}

// --- Expression filter (--expr) ------------------------------------------------

/// @brief Node types for the expression filter AST.
enum class ExprType {
    GLOB,
    REGEX_SEARCH,
    REGEX_MATCH,
    AND,
    OR,
    NOT
};

/// @brief AST node for expression-based file matching.
struct ExprNode {
    ExprType type;
    std::regex compiled;             ///< Pre-compiled regex (leaf nodes only).
    std::unique_ptr<ExprNode> left;  ///< Left child (AND/OR) or sole child (NOT).
    std::unique_ptr<ExprNode> right; ///< Right child (AND/OR only).

    /// @brief Evaluate this expression node against a file path.
    bool evaluate(const std::string &path) const {
        switch (type) {
        case ExprType::GLOB:
            return std::regex_search(path, compiled);
        case ExprType::REGEX_SEARCH:
            return std::regex_search(path, compiled);
        case ExprType::REGEX_MATCH:
            return std::regex_match(path, compiled);
        case ExprType::AND:
            return left->evaluate(path) && right->evaluate(path);
        case ExprType::OR:
            return left->evaluate(path) || right->evaluate(path);
        case ExprType::NOT:
            return !left->evaluate(path);
        }
        return false;
    }
};

/// @brief Token produced by the expression tokenizer.
struct ExprToken {
    enum Type {
        IDENT,
        STRING,
        LPAREN,
        RPAREN,
        END
    } type;
    std::string value;
};

/// @brief Tokenizer for expression filter strings.
class ExprTokenizer {
    const std::string &src;
    size_t pos = 0;
    void skip_ws() {
        while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos])))
            ++pos;
    }

  public:
    explicit ExprTokenizer(const std::string &s) : src(s) {}
    ExprToken next() {
        skip_ws();
        if (pos >= src.size())
            return {ExprToken::END, ""};
        char c = src[pos];
        if (c == '(') {
            ++pos;
            return {ExprToken::LPAREN, "("};
        }
        if (c == ')') {
            ++pos;
            return {ExprToken::RPAREN, ")"};
        }
        if (c == '"' || c == '\'') {
            char q = c;
            ++pos;
            std::string val;
            while (pos < src.size() && src[pos] != q) {
                if (src[pos] == '\\' && pos + 1 < src.size()) {
                    ++pos;
                    val += src[pos];
                } else {
                    val += src[pos];
                }
                ++pos;
            }
            if (pos < src.size())
                ++pos;
            return {ExprToken::STRING, val};
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            std::string val;
            while (pos < src.size() &&
                   (std::isalnum(static_cast<unsigned char>(src[pos])) || src[pos] == '_'))
                val += src[pos++];
            return {ExprToken::IDENT, val};
        }
        throw std::runtime_error(
            std::format("unexpected character '{}' in expression at position {}", c, pos));
    }
};

/// @brief Recursive-descent parser for expression filter strings.
///
/// Grammar:
///   expr     := or_expr
///   or_expr  := and_expr ("or" and_expr)*
///   and_expr := not_expr ("and" not_expr)*
///   not_expr := "not" not_expr | primary
///   primary  := function "(" STRING ")" | "(" expr ")"
///   function := "glob" | "regex" | "regex_search" | "regex_match"
class ExprParser {
    ExprTokenizer tok;
    ExprToken cur;
    void advance() { cur = tok.next(); }
    void expect(ExprToken::Type t, const std::string &desc) {
        if (cur.type != t)
            throw std::runtime_error(std::format(
                "expected {} in expression, got '{}'", desc,
                cur.value.empty() ? "end" : cur.value));
        advance();
    }
    std::unique_ptr<ExprNode> parse_primary() {
        if (cur.type == ExprToken::LPAREN) {
            advance();
            auto node = parse_or();
            expect(ExprToken::RPAREN, "')'");
            return node;
        }
        if (cur.type != ExprToken::IDENT)
            throw std::runtime_error(std::format(
                "unexpected token '{}' in expression",
                cur.value.empty() ? "end" : cur.value));
        std::string name = cur.value;
        ExprType ft;
        if (name == "glob")
            ft = ExprType::GLOB;
        else if (name == "regex" || name == "regex_search")
            ft = ExprType::REGEX_SEARCH;
        else if (name == "regex_match")
            ft = ExprType::REGEX_MATCH;
        else
            throw std::runtime_error(
                std::format("unknown function '{}' in expression", name));
        advance();
        expect(ExprToken::LPAREN, "'(' after function name");
        if (cur.type != ExprToken::STRING)
            throw std::runtime_error(
                "expected quoted string as function argument");
        std::string pattern = cur.value;
        advance();
        expect(ExprToken::RPAREN, "')'");
        auto node = std::make_unique<ExprNode>();
        node->type = ft;
        node->compiled = std::regex(
            ft == ExprType::GLOB ? glob_to_regex(pattern) : pattern,
            regex_flags(pattern));
        return node;
    }
    std::unique_ptr<ExprNode> parse_not() {
        if (cur.type == ExprToken::IDENT && cur.value == "not") {
            advance();
            auto child = parse_not();
            auto node = std::make_unique<ExprNode>();
            node->type = ExprType::NOT;
            node->left = std::move(child);
            return node;
        }
        return parse_primary();
    }
    std::unique_ptr<ExprNode> parse_and() {
        auto left = parse_not();
        while (cur.type == ExprToken::IDENT && cur.value == "and") {
            advance();
            auto right = parse_not();
            auto node = std::make_unique<ExprNode>();
            node->type = ExprType::AND;
            node->left = std::move(left);
            node->right = std::move(right);
            left = std::move(node);
        }
        return left;
    }
    std::unique_ptr<ExprNode> parse_or() {
        auto left = parse_and();
        while (cur.type == ExprToken::IDENT && cur.value == "or") {
            advance();
            auto right = parse_and();
            auto node = std::make_unique<ExprNode>();
            node->type = ExprType::OR;
            node->left = std::move(left);
            node->right = std::move(right);
            left = std::move(node);
        }
        return left;
    }

  public:
    explicit ExprParser(const std::string &s) : tok(s) {}
    std::unique_ptr<ExprNode> parse() {
        advance();
        auto root = parse_or();
        if (cur.type != ExprToken::END)
            throw std::runtime_error(
                "unexpected content after expression");
        return root;
    }
};

struct PathMatcher {
    std::optional<std::regex> include;
    std::optional<std::regex> exclude;
    std::unique_ptr<ExprNode> expression;
    std::optional<std::regex> content;

    bool matches(const std::string &path) const {
        if (expression)
            return expression->evaluate(path);
        return !include || regex_matches(path, *include);
    }
};

template <typename Integer>
static Integer parse_integer(std::string_view value, std::string_view option, int base = 10) {
    Integer result{};
    if (!value.empty()) {
        const auto end = value.data() + value.size();
        const auto [ptr, ec] = std::from_chars(value.data(), end, result, base);
        if (ec == std::errc{} && ptr == end)
            return result;
    }
    throw std::invalid_argument(std::format("invalid value '{}' for {}", value, option));
}

static int parse_signed_integer(std::string_view value, std::string_view option) {
    if (value.starts_with('+') && !value.substr(1).starts_with('-'))
        value.remove_prefix(1);
    return parse_integer<int>(value, option);
}

static CmpOp parse_comparison(std::string_view &value) {
    if (value.starts_with('+')) {
        value.remove_prefix(1);
        return CmpOp::GT;
    }
    if (value.starts_with('-')) {
        value.remove_prefix(1);
        return CmpOp::LT;
    }
    return CmpOp::EQ;
}

static uintmax_t size_multiplier(char suffix) {
    switch (suffix) {
    case 'k':
    case 'K':
        return 1024;
    case 'm':
    case 'M':
        return 1024 * 1024;
    case 'g':
    case 'G':
        return 1024ULL * 1024 * 1024;
    default:
        return 0;
    }
}

// argx already handles signed numbers. Size literals can also end in K, M, or G.
static bool accepts_negative_size(const std::string &value) {
    std::string_view size = value;
    return size.size() > 2 && size.starts_with('-') && size_multiplier(size.back()) &&
           size.substr(1, size.size() - 2).find_first_not_of("0123456789") == std::string_view::npos;
}

static bool accepts_empty_filter(const std::string &value) {
    return value.empty();
}

/**
 * @brief Parse a size filter string into a SizeFilter.
 * @param value Filter string, e.g. "+10M", "-1K", "4096".
 *          Prefix '+' means greater-than, '-' means less-than, no prefix means exact.
 *          Suffix K/M/G multiplies by 1024/1048576/1073741824.
 * @return A populated SizeFilter with active=true.
 */
static SizeFilter parse_size_filter(std::string_view value) {
    auto op = parse_comparison(value);
    uintmax_t multiplier = 1;
    if (!value.empty()) {
        if (auto scale = size_multiplier(value.back())) {
            multiplier = scale;
            value.remove_suffix(1);
        }
    }
    auto size = parse_integer<uintmax_t>(value, "--size");
    if (size > std::numeric_limits<uintmax_t>::max() / multiplier)
        throw std::out_of_range("value for --size is out of range");
    return {true, op, size * multiplier};
}

/**
 * @brief Parse a time filter string into a TimeFilter.
 * @param value Filter string, e.g. "+7", "-1", "3".
 *          Prefix '+' means older-than, '-' means newer-than, no prefix means exact.
 * @return A populated TimeFilter with active=true.
 */
static TimeFilter parse_time_filter(std::string_view value) {
    auto op = parse_comparison(value);
    auto days = parse_integer<unsigned int>(value, "--mtime");
    if (!std::in_range<int>(days))
        throw std::out_of_range("value for --mtime is out of range");
    return {true, op, static_cast<int>(days)};
}

/**
 * @brief Test a directory entry against all active metadata filters.
 * @param entry The filesystem directory entry to check.
 * @return true if the entry passes all active filters, false otherwise.
 */
bool matches_filters(const fs::directory_entry &entry) {
    std::error_code ec;

    // Type filter
    if (opts.type_filter != 0) {
        switch (opts.type_filter) {
        case 'f':
            if (!entry.is_regular_file(ec))
                return false;
            break;
        case 'd':
            if (!entry.is_directory(ec))
                return false;
            break;
        case 'l':
            if (!entry.is_symlink(ec))
                return false;
            break;
        }
    }

    // Size filter (only meaningful for regular files)
    if (opts.size_filter.active) {
        if (!entry.is_regular_file(ec))
            return false;
        auto sz = entry.file_size(ec);
        if (ec)
            return false;
        switch (opts.size_filter.op) {
        case CmpOp::GT:
            if (sz <= opts.size_filter.bytes)
                return false;
            break;
        case CmpOp::LT:
            if (sz >= opts.size_filter.bytes)
                return false;
            break;
        case CmpOp::EQ:
            if (sz != opts.size_filter.bytes)
                return false;
            break;
        }
    }

    // Modification time filter
    if (opts.mtime_filter.active) {
        auto ftime = entry.last_write_time(ec);
        if (ec)
            return false;
        auto sctp = std::chrono::clock_cast<std::chrono::system_clock>(ftime);
        auto now = std::chrono::system_clock::now();
        auto age = std::chrono::duration_cast<std::chrono::hours>(now - sctp).count() / 24;
        switch (opts.mtime_filter.op) {
        case CmpOp::GT:
            if (age <= opts.mtime_filter.days)
                return false;
            break;
        case CmpOp::LT:
            if (age >= opts.mtime_filter.days)
                return false;
            break;
        case CmpOp::EQ:
            if (age != opts.mtime_filter.days)
                return false;
            break;
        }
    }

    // Permission filter (octal comparison)
    if (opts.perm_filter) {
        struct stat st;
        if (stat(entry.path().c_str(), &st) != 0)
            return false;
        auto mode = st.st_mode & 07777;
        if (mode != *opts.perm_filter)
            return false;
    }

    // User filter
    if (!opts.user_filter.empty()) {
        struct stat st;
        if (stat(entry.path().c_str(), &st) != 0)
            return false;
        struct passwd *pw = getpwuid(st.st_uid);
        if (!pw || opts.user_filter != pw->pw_name)
            return false;
    }

    // Group filter
    if (!opts.group_filter.empty()) {
        struct stat st;
        if (stat(entry.path().c_str(), &st) != 0)
            return false;
        struct group *gr = getgrgid(st.st_gid);
        if (!gr || opts.group_filter != gr->gr_name)
            return false;
    }

    return true;
}

/**
 * @brief Replace all occurrences of a substring within a string.
 * @param orig The original string.
 * @param with The substring to search for.
 * @param rep  The replacement text.
 * @return A new string with all occurrences replaced.
 */
std::string replace_string(std::string orig, const std::string &with, const std::string &rep) {
    size_t pos = 0;
    while ((pos = orig.find(with, pos)) != std::string::npos) {
        orig.replace(pos, with.length(), rep);
        pos += rep.length();
    }
    return orig;
}

/// Search an eligible regular file, stopping after its first match in per-file modes.
template <typename Visitor>
static bool search_content(const fs::directory_entry &entry, const std::string &fullpath,
                           const std::regex &pattern, const Visitor &visit) {
    std::error_code ec;
    if (!entry.is_regular_file(ec))
        return true;

    std::ifstream file(entry.path(), std::ios::binary);
    if (!file) {
        print_error(std::format("could not open file for content search: {}", fullpath));
        stats.search_failed = true;
        return true;
    }

    size_t line_number = 0;
    bool matched = false;
    std::string line;
    while (!interrupted && std::getline(file, line)) {
        ++line_number;
        if (line.ends_with('\r'))
            line.pop_back();
        if (!std::regex_search(line, pattern))
            continue;
        if (!matched) {
            ++stats.files_matched;
            matched = true;
        }
        if (!visit(fullpath, line_number, std::string_view(line)))
            return false;
        if (!opts.line_number)
            return true;
    }
    if (interrupted)
        return false;
    if (file.bad() || !file.eof()) {
        print_error(std::format("could not read file for content search: {}", fullpath));
        stats.search_failed = true;
    }
    return true;
}

static bool include_name(const fs::directory_entry &entry, const PathMatcher &matcher) {
    const auto name = entry.path().filename().string();
    return (opts.hidden || !name.starts_with('.')) &&
           (!matcher.exclude || !regex_matches(name, *matcher.exclude));
}

template <typename Visitor>
static bool visit_entry(const fs::directory_entry &entry, const PathMatcher &matcher,
                        const Visitor &visit, bool is_directory) {
    std::error_code ec;
    const bool candidate = is_directory ? opts.type_filter == 'd'
                                        : entry.is_regular_file(ec) || entry.is_symlink(ec);
    if (!candidate)
        return true;

    const auto fullpath = entry.path().string();
    if (!matcher.matches(fullpath) || !matches_filters(entry))
        return true;
    if (matcher.content)
        return search_content(entry, fullpath, *matcher.content, visit);

    ++stats.files_matched;
    return visit(fullpath, 0, std::string_view{});
}

/// Walk the tree depth-first and visit each entry that passes all filters.
template <typename Visitor>
static bool walk_matches(const fs::path &path, const PathMatcher &matcher, const Visitor &visit, int depth = 0) {
    if (stop_requested || interrupted)
        return false;
    if (opts.max_depth >= 0 && depth > opts.max_depth)
        return true;

    std::error_code read_error;
    fs::directory_iterator dir(path, fs::directory_options::skip_permission_denied, read_error);
    const fs::directory_iterator end;
    for (; dir != end; dir.increment(read_error)) {
        if (stop_requested || interrupted)
            return false;
        const auto &entry = *dir;
        if (!include_name(entry, matcher))
            continue;

        std::error_code ec;
        bool is_directory = entry.is_directory(ec);
        if (!visit_entry(entry, matcher, visit, is_directory))
            return false;

        if (is_directory && !walk_matches(entry.path(), matcher, visit, depth + 1))
            return false;
    }
    if (read_error) {
        print_error(std::format("could not read directory {}: {}", path.string(), read_error.message()));
        stats.search_failed = true;
    }
    return true;
}

/// Search stdin directories as roots and check stdin files directly.
template <typename Visitor>
static void visit_stdin_paths(std::span<const std::string> paths, const PathMatcher &matcher,
                              const Visitor &visit) {
    for (const auto &path : paths) {
        if (stop_requested || interrupted)
            return;
        try {
            fs::directory_entry entry(path);
            if (!fs::exists(entry.symlink_status())) {
                print_error(std::format("stdin path does not exist: {}", path));
                stats.search_failed = true;
                continue;
            }

            std::error_code ec;
            if (entry.is_directory(ec)) {
                if (!walk_matches(path, matcher, visit))
                    return;
            } else if (include_name(entry, matcher) && !visit_entry(entry, matcher, visit, false)) {
                return;
            }
        } catch (const fs::filesystem_error &e) {
            print_error(e.what());
            stats.search_failed = true;
        }
    }
}

static bool print_match(const std::string &path, size_t line_number, std::string_view line) {
    std::cout << path;
    if (opts.line_number) {
        std::cout << ':' << line_number << ':';
        if (opts.null_separator) {
            // Preserve NUL as a record delimiter while keeping escapes reversible.
            constexpr std::string_view special{"\\\0", 2};
            for (auto pos = line.find_first_of(special); pos != std::string_view::npos;
                 pos = line.find_first_of(special)) {
                std::cout << line.substr(0, pos) << (line[pos] == '\0' ? "\\0" : "\\\\");
                line.remove_prefix(pos + 1);
            }
        }
        std::cout << line;
    }
    std::cout << (opts.null_separator ? '\0' : '\n');
    return std::cout.good();
}

static int wait_for_child(pid_t pid) {
    int status;
    while (waitpid(pid, &status, 0) == -1) {
        if (errno != EINTR)
            return -1;
    }
    if ((WIFSIGNALED(status) && WTERMSIG(status) == SIGINT) ||
        (WIFEXITED(status) && WEXITSTATUS(status) == 130))
        interrupted = 1;
    return status;
}

/**
 * @brief Execute a shell command using fork/exec with proper signal handling.
 * @details Blocks SIGCHLD and ignores SIGINT/SIGQUIT in the parent process
 *          to prevent interrupted batch operations. Restores all signal masks
 *          after the child exits.
 * @param command The shell command string to execute via the configured shell.
 * @return The child's exit status from waitpid, or -1 on fork failure.
 */
int System(const std::string &command) {
    sigset_t bmask, omask;
    struct sigaction sa_ignore, sa_oquit, sa_origint, sa_default;
    pid_t id;
    int status, serrno;

    if (command.empty())
        return System(":") == 0;

    sigemptyset(&bmask);
    sigaddset(&bmask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &bmask, &omask);
    sa_ignore.sa_handler = SIG_IGN;
    sa_ignore.sa_flags = 0;
    sigemptyset(&sa_ignore.sa_mask);
    // Use our sigint_handler instead of SIG_IGN so Ctrl+C is recorded
    struct sigaction sa_int;
    sa_int.sa_handler = sigint_handler;
    sa_int.sa_flags = 0;
    sigemptyset(&sa_int.sa_mask);
    sigaction(SIGINT, &sa_int, &sa_origint);
    sigaction(SIGQUIT, &sa_ignore, &sa_oquit);

    switch ((id = fork())) {
    case -1:
        status = -1;
        break;
    case 0:
        sa_default.sa_handler = SIG_DFL;
        sa_default.sa_flags = 0;
        sigemptyset(&sa_default.sa_mask);
        if (sa_origint.sa_handler != SIG_IGN)
            sigaction(SIGINT, &sa_default, NULL);
        if (sa_oquit.sa_handler != SIG_IGN)
            sigaction(SIGQUIT, &sa_default, NULL);

        execl(opts.shell.c_str(), opts.shell_name.c_str(), "-c", command.c_str(), static_cast<char *>(nullptr));
        _exit(127);
        break;
    default:
        status = wait_for_child(id);
        break;
    }
    serrno = errno;
    sigprocmask(SIG_SETMASK, &omask, NULL);
    sigaction(SIGINT, &sa_origint, NULL);
    sigaction(SIGQUIT, &sa_oquit, NULL);
    errno = serrno;
    return status;
}

/**
 * @brief Block until a parallel execution slot is available.
 * @details Waits for any outstanding child process to finish, updates stats,
 *          and sets stop_requested if stop-on-error is enabled and a child failed.
 */
void wait_for_slot() {
    while (static_cast<int>(child_pids.size()) >= opts.jobs) {
        int status;
        pid_t pid = waitpid(-1, &status, 0);
        if (pid > 0) {
            std::erase(child_pids, pid);
            stats.commands_run++;
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                stats.commands_failed++;
                if (opts.stop_on_error)
                    stop_requested = true;
            }
        }
    }
}

/**
 * @brief Wait for all outstanding child processes to finish.
 * @details Called at the end of execution in parallel mode to drain the process pool.
 */
void wait_all() {
    while (!child_pids.empty()) {
        int status;
        pid_t pid = waitpid(-1, &status, 0);
        if (pid > 0) {
            std::erase(child_pids, pid);
            stats.commands_run++;
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                stats.commands_failed++;
        }
    }
}

static std::string shell_quote(const std::string &value) {
    return "'" + replace_string(value, "'", "'\\''") + "'";
}

static std::string shell_path_list(std::span<const std::string> paths) {
    std::string list;
    for (const auto &path : paths) {
        if (!list.empty())
            list += ' ';
        list += shell_quote(path);
    }
    return list;
}

static void begin_script(std::ostream &script, bool exec_argv, bool paths_from_stdin) {
    script << "#!/bin/bash\n"
           << "cd -- " << shell_quote(fs::current_path().string()) << " || exit 1\n";
    if (paths_from_stdin)
        script << "exec </dev/null\n";

    script << "failed=0\n"
           << "stop_on_error=" << opts.stop_on_error << "\n"
           << "run_child() (\n";
    if (exec_argv) {
        script << "    exec -- \"$@\"\n";
    } else {
        const auto shell = fs::absolute(opts.shell);
        script << "    exec -a " << shell_quote(opts.shell_name) << " -- "
               << shell_quote(shell.string()) << " -c \"$1\"\n";
    }
    script << ")\n";

    if (opts.jobs > 1 && !opts.collect_all) {
        script << "jobs_limit=" << opts.jobs << "\n"
               << R"(pids=()
exec {saved_stdin}<&0
run() {
    if (( ${#pids[@]} >= jobs_limit )); then
        wait "${pids[0]}" || failed=1
        pids=("${pids[@]:1}")
    fi
    if (( stop_on_error && failed )); then
        return
    fi
    run_child "$@" <&"$saved_stdin" {saved_stdin}<&- &
    pids+=("$!")
}
)";
    } else {
        script << R"(run() {
    local status=0
    run_child "$@" || status=$?
    if (( status == 130 )); then
        exit 130
    fi
    if (( status != 0 )); then
        failed=1
        if (( stop_on_error )); then
            exit 1
        fi
    fi
}
)";
    }
    script << '\n';
}

static int save_script(std::ostringstream &script) {
    if (interrupted)
        return 130;
    if (stats.search_failed)
        return EXIT_FAILURE;
    if (opts.jobs > 1 && !opts.collect_all) {
        script << R"(
for pid in "${pids[@]}"; do
    wait "$pid" || failed=1
done
)";
    }
    script << "\nexit \"$failed\"\n";
    if (!script)
        throw std::runtime_error("could not generate the command script");

    std::ofstream output(opts.output_path, std::ios::binary | std::ios::noreplace);
    if (!output)
        throw std::runtime_error(std::format("could not create new script {}", opts.output_path));
    output << script.view();
    output.close();
    if (!output || interrupted) {
        std::error_code error;
        fs::remove(opts.output_path, error);
        if (!output)
            throw std::runtime_error(std::format("could not write script {}", opts.output_path));
        return 130;
    }
    return EXIT_SUCCESS;
}

static bool run_command(const std::string &display, std::istream &confirmation_input,
                        std::ostream *script, std::span<std::string> argv = {});

/**
 * @brief Substitute placeholders in a command template and execute the result.
 * @details
 *   - Default mode (one invocation per match): %0=basename, %1=full path, %2+ extra args.
 *   - --list-all mode (-l): %0 expands to a list of individually shell-quoted paths.
 *   - Supports confirm mode, dry-run, parallel forking, and stop-on-error.
 * @param cmd  The command template string.
 * @param text Span of strings: text[0] is the matched file path, text[1+] are extras.
 * @param confirmation_input Stream used to read confirmation replies.
 * @param script Stream used to save commands when exporting a script.
 * @param match_index Zero-based index of the selected match in per-match mode.
 * @param quoted_paths Shell-quoted argument list for --list-all.
 * @return true to continue processing, false to stop (stop-on-error triggered).
 */
bool proc_cmd(const std::string &cmd, std::span<const std::string> text,
              std::istream &confirmation_input, std::ostream *script,
              std::optional<size_t> match_index, std::string_view quoted_paths) {
    if (!quoted_paths.empty()) {
        std::string expanded;
        size_t start = 0;
        for (;;) {
            const auto next = cmd.find("%0", start);
            auto part = cmd.substr(start, next == std::string::npos ? next : next - start);
            // Expand extra arguments only in the template so placeholders in paths stay literal.
            for (size_t i = 0; i < text.size(); ++i) {
                const auto placeholder = std::format("%{}", i + 1);
                const auto &argument = text[i];
                const auto replacement = argument.contains(' ') ? std::format("\"{}\"", argument) : argument;
                part = replace_string(std::move(part), placeholder, replacement);
            }
            expanded += part;
            if (next == std::string::npos)
                return run_command(expanded, confirmation_input, script);
            expanded += quoted_paths;
            start = next + 2;
        }
    }

    std::string r = cmd;
    if (match_index) {
        const auto number = std::to_string(*match_index);
        size_t pos = 0;
        while ((pos = r.find("%c", pos)) != std::string::npos) {
            if (pos > 0 && r[pos - 1] == '%') {
                r.erase(pos - 1, 1); // Preserve an escaped %%c as literal %c.
                ++pos;
            } else {
                r.replace(pos, 2, number);
                pos += number.size();
            }
        }
    }
    if (!text.empty()) {
        const auto fpath = fs::path(text[0]);
        r = replace_string(r, "%0", fpath.filename().string());
        r = replace_string(r, "%b", fpath.stem().string());
        r = replace_string(r, "%e", fpath.extension().string());
        for (size_t i = 0; i < text.size(); ++i) {
            auto placeholder = std::format("%{}", i + 1);
            if (i == 0 && text[i].find(' ') != std::string::npos)
                r = replace_string(r, placeholder, std::format("\"{}\"", text[i]));
            else
                r = replace_string(r, placeholder, std::string{text[i]});
        }
    }

    return run_command(r, confirmation_input, script);
}

/// Display, confirm, and run a shell command or an explicit argument vector.
static bool run_command(const std::string &display, std::istream &confirmation_input,
                        std::ostream *script, std::span<std::string> argv) {
    if (script) {
        *script << "run";
        if (argv.empty())
            *script << ' ' << shell_quote(display);
        for (const auto &argument : argv)
            *script << ' ' << shell_quote(argument);
        *script << '\n';
        return true;
    }
    const bool parallel = opts.jobs > 1 && !opts.collect_all;
    if (parallel && !opts.dry_run) {
        wait_for_slot();
        if (stop_requested || interrupted)
            return false;
    }

    if (opts.confirm) {
        while (true) {
            if (interrupted)
                return false;
            if (!confirmation_input)
                return true;
            if (use_color(1))
                std::cout << std::format("\x1b[1;33mExecute:\x1b[0m {} ? \x1b[1m[y/N]\x1b[0m ", display);
            else
                std::cout << std::format("Execute: {} ? [y/N] ", display);
            std::cout.flush();

            std::string answer;
            if (!std::getline(confirmation_input, answer) || answer.empty() || answer == "n" || answer == "N")
                return !interrupted;
            if (interrupted)
                return false;
            if (answer == "y" || answer == "Y")
                break;
        }
    }

    if (opts.verbose || opts.dry_run) {
        if (!opts.verbose && use_color(1))
            std::cout << std::format("\x1b[36m{}\x1b[0m\n", display);
        else
            std::cout << display << '\n';
        std::cout.flush();
    }

    if (opts.dry_run) {
        stats.commands_run++;
        return true;
    }

    int ret = -1;
    if (!argv.empty()) {
        std::vector<char *> arguments;
        arguments.reserve(argv.size() + 1);
        for (auto &argument : argv)
            arguments.push_back(argument.data());
        arguments.push_back(nullptr);

        pid_t pid;
        const int error = posix_spawnp(&pid, arguments.front(), nullptr, nullptr, arguments.data(), environ);
        if (error != 0) {
            print_error(std::format("could not execute {}: {}", argv.front(),
                                    std::error_code(error, std::generic_category()).message()));
        } else if (parallel) {
            child_pids.push_back(pid);
            return true;
        } else {
            ret = wait_for_child(pid);
        }
    } else if (parallel) {
        const pid_t pid = fork();
        if (pid == 0) {
            execl(opts.shell.c_str(), opts.shell_name.c_str(), "-c", display.c_str(), static_cast<char *>(nullptr));
            _exit(127);
        } else if (pid > 0) {
            child_pids.push_back(pid);
        } else {
            perror("fork");
            stats.commands_failed++;
            return !opts.stop_on_error;
        }
        return true;
    } else {
        ret = System(display);
    }

    stats.commands_run++;
    if (interrupted)
        return false;
    if (ret != 0) {
        stats.commands_failed++;
        if (opts.stop_on_error) {
            if (ret >= 0 && WIFEXITED(ret))
                print_error(std::format("command failed (exit {}), stopping.", WEXITSTATUS(ret)));
            else
                print_error("command failed, stopping.");
            stop_requested = true;
            return false;
        }
    }
    return true;
}

static bool proc_argv(const std::string &program, std::span<const std::string> arguments,
                      std::string_view path, std::span<const std::string> files,
                      std::istream &confirmation_input, std::ostream *script,
                      std::optional<size_t> match_index) {
    const fs::path matched_path(path);
    const std::string filename = matched_path.filename().string();
    const std::string stem = matched_path.stem().string();
    const std::string extension = matched_path.extension().string();
    const std::string number = match_index ? std::to_string(*match_index) : "";
    std::vector<std::string> argv{program};
    for (const auto &argument : arguments) {
        if (opts.collect_all && argument == "%0") {
            argv.insert(argv.end(), files.begin(), files.end());
            continue;
        }
        std::string expanded;
        for (size_t i = 0; i < argument.size(); ++i) {
            if (argument[i] == '%' && i + 1 < argument.size()) {
                const char placeholder = argument[i + 1];
                if (placeholder == '%') {
                    expanded += '%';
                    ++i;
                    continue;
                }
                if (match_index) {
                    switch (placeholder) {
                    case '0':
                        expanded += filename;
                        break;
                    case '1':
                        expanded += path;
                        break;
                    case 'b':
                        expanded += stem;
                        break;
                    case 'e':
                        expanded += extension;
                        break;
                    case 'c':
                        expanded += number;
                        break;
                    default:
                        expanded += '%';
                        continue;
                    }
                    ++i;
                    continue;
                }
            }
            expanded += argument[i];
        }
        argv.push_back(std::move(expanded));
    }

    std::string display;
    if (!script && (opts.confirm || opts.verbose || opts.dry_run)) {
        for (const auto &argument : argv) {
            if (!display.empty())
                display += ' ';
            if (opts.confirm || opts.verbose)
                display += shell_quote(argument);
            else
                display += std::format("{:?}", argument);
        }
    }
    return run_command(display, confirmation_input, script, argv);
}

/**
 * @brief Print usage information to stdout.
 * @param prog The program name (argv[0]).
 */
void print_help(const char *prog) {
    bool co = use_color(1);
    std::string b = co ? "\x1b[1m" : "";
    std::string bw = co ? "\x1b[1;37m" : "";
    std::string by = co ? "\x1b[1;33m" : "";
    std::string g = co ? "\x1b[32m" : "";
    std::string r = co ? "\x1b[0m" : "";
    std::cout
        << b << "usage:" << r << " " << bw << prog << r << " [options] [--exec-cmd] [directory ...] \"command %1 [%2 %3..]\" pattern [extra_args..]\n"
        << "       " << bw << prog << r << " --files [options] [directory ...] [pattern]\n"
        << "       " << bw << prog << r << " --exec-argv [options] [directory ...] -- program pattern [args...]\n\n"
        << bw << "Recursively find matching paths and list them or run a command for each." << r << "\n\n"
        << "Pass existing directories first, or omit them to read paths from stdin, one per line.\n"
        << "Use -- after the directories to mark where the command or pattern begins.\n"
        << "A leading -- retains the single-directory syntax.\n\n"
        << by << "placeholders:" << r << "\n"
        << "  " << g << "%0" << r << "          filename only (no path, per-match mode)\n"
        << "  " << g << "%1" << r << "          full path to matched file\n"
        << "  " << g << "%2+" << r << "         extra arguments from command line\n"
        << "  " << g << "%b" << r << "          basename without extension\n"
        << "  " << g << "%e" << r << "          file extension (including dot)\n"
        << "  " << g << "%c" << r << "          zero-based index of the selected match (per-match mode)\n\n"
        << "  (with -l/--list-all) use %0 unquoted to pass each matched path as a separate argument\n\n"
        << by << "options:" << r << "\n"
        << "  " << g << "-z, --regex-match" << r << "   Use regex_match instead of search\n"
        << "  " << g << "-b, --glob" << r << "          Treat pattern as a glob (*, ?) instead of regex\n"
        << "  " << g << "-F, --fixed-strings" << r << " Treat the positional pattern as literal text\n"
        << "  " << g << "--ignore-case" << r << "      Ignore case in path and content patterns\n"
        << "  " << g << "--smart-case" << r << "       Ignore case in each pattern with no ASCII uppercase letters\n"
        << "                     The last case option wins if both are supplied\n"
        << "  " << g << "--files" << r << "            Print matching paths without running a command\n"
        << "                     Omit the pattern to list all paths that pass the filters\n"
        << "                     An empty result is successful. Incompatible with --list-all\n"
        << "  " << g << "--contains REGEX" << r << "   Keep files with a line matching the content regex\n"
        << "  " << g << "--exec-cmd" << r << "         Explicitly select command mode (the default)\n"
        << "                     Incompatible with --files and --line-number\n"
        << "  " << g << "--exec-argv" << r << "        Run a program with separate arguments and no shell\n"
        << "                     Use %0, %1, %b, %e, %c, and %% in arguments\n"
        << "                     With --list-all, a standalone %0 expands to one argument per path\n"
        << "  " << g << "--stdin" << r << "            Read newline-delimited paths from stdin and omit directories\n"
        << "  " << g << "--stdin0" << r << "           Read NUL-delimited paths from stdin and omit directories\n"
        << "  " << g << "--sort" << r << "             Sort matches by path, then line number\n"
        << "  " << g << "--take N" << r << "           Use at most the first N matches in the selected range\n"
        << "  " << g << "--range START,STOP" << r << " Use zero-based match indexes from START up to but excluding STOP\n"
        << "  " << g << "--line-number" << r << "      With --contains, print path:line:text (1-based)\n"
        << "                     Implies --files\n"
        << "  " << g << "-0, --null" << r << "          With --files, terminate each record with NUL instead of newline\n"
        << "                     In line text, escape NUL as \\0 and backslash as \\\\\n"
        << "  " << g << "-print0, --print0" << r << "   Print matching paths with NUL delimiters (same as --files -0)\n"
        << "  " << g << "-n, --dry-run" << r << "       dry-run, print commands without executing\n"
        << "  " << g << "--output FILE" << r << "      save expanded commands to a new Bash script without running them\n"
        << "  " << g << "-v, --verbose" << r << "       print each expanded command to stdout before running\n"
        << "  " << g << "-a, --all" << r << "           include hidden files/directories\n"
        << "  " << g << "-l, --list-all" << r << "      run one command with %0=all matches if any match\n"
        << "  " << g << "-d, --depth N" << r << "       max recursion depth (0 = current dir only)\n"
        << "  " << g << "-s, --size SIZE" << r << "     filter by size: +10M (>10MB), -1K (<1KB),\n"
        << "                      4096 (exactly 4096 bytes). Suffixes: K, M, G\n"
        << "  " << g << "-m, --mtime DAYS" << r << "    filter by modification time: +7 (older than 7 days),\n"
        << "                      -1 (modified within last day), 3 (exactly 3 days)\n"
        << "  " << g << "-p, --perm MODE" << r << "     filter by permissions (octal), e.g. 755\n"
        << "  " << g << "-u, --user USER" << r << "     filter by owner username\n"
        << "  " << g << "-g, --group GROUP" << r << "   filter by group name\n"
        << "  " << g << "-t, --type TYPE" << r << "     filter by type: f (file), d (directory), l (symlink)\n"
        << "  " << g << "-x, --exclude REGEX" << r << " exclude files/directories matching REGEX\n"
        << "  " << g << "-i, --glob-exclude" << r << "  treat exclude pattern as a glob instead of regex\n"
        << "  " << g << "-f, --expr EXPR" << r << "     filter expression: glob(), regex(), regex_match(),\n"
        << "                      combined with and/or/not and parentheses. Replaces pattern\n"
        << "  " << g << "-e, --stop-on-error" << r << " stop on first command failure\n"
        << "  " << g << "-c, --confirm" << r << "       show each command and ask [y/N] before running\n"
        << "  " << g << "-j, --jobs N" << r << "        run N commands in parallel (default: 1)\n"
        << "  " << g << "-w, --shell SHELL" << r << "   shell to use for execution (default: /bin/bash)\n"
        << "  " << g << "-h, --help" << r << "          show this help\n"
        << "  " << g << "--" << r << "                 treat all remaining arguments as positional\n\n"
        << "Option values can be separate or attached, for example -d1 and --depth=1.\n"
        << "Short flags can be grouped, for example -a0 with --files.\n\n"
        << "example: " << prog << " --files --smart-case . '\\.cpp$'\n"
        << "         " << prog << " --contains 'TODO|FIXME' --exec-cmd . \"cat %1\" '\\.cpp$'\n"
        << "         " << prog << " --contains 'TODO|FIXME' --line-number . '\\.cpp$'\n"
        << "         " << prog << " --files -0 --glob . '*.cpp' | xargs -0 -r wc -l --\n";
}

/**
 * @brief Program entry point.
 * @details Parses command-line arguments via argx, configures options, validates
 *          positional arguments and placeholder consistency, runs directory traversal,
 *          waits for parallel children, and prints a summary.
 * @param argc Argument count.
 * @param argv Argument vector.
 * @return EXIT_SUCCESS on success, EXIT_FAILURE if any command failed or input was invalid.
 */
int main(int argc, char **argv) {
    // Install SIGINT handler for clean Ctrl+C exit
    struct sigaction sa_int;
    sa_int.sa_handler = sigint_handler;
    sa_int.sa_flags = 0;
    sigemptyset(&sa_int.sa_mask);
    sigaction(SIGINT, &sa_int, nullptr);

    enum LongOption {
        IGNORE_CASE = 256,
        SMART_CASE,
        FILES,
        EXEC_CMD,
        EXEC_ARGV,
        CONTAINS,
        LINE_NUMBER,
        STDIN_PATHS,
        STDIN0_PATHS,
        SORT,
        TAKE,
        RANGE,
        OUTPUT,
        PRINT0
    };

    // Normalize the find-style spelling while preserving positional arguments after --.
    std::vector<char *> parser_argv(argv, argv + argc);
    char print0_option[] = "--print0";
    for (auto &argument : std::span(parser_argv).subspan(1)) {
        const std::string_view token(argument);
        if (token == "--")
            break;
        if (token == "-print0")
            argument = print0_option;
    }
    arg::Argz parser(argc, parser_argv.data());
    parser.addFlag('n', "dry-run mode")
        .addFlag('n', "dry-run", "dry-run mode")
        .addFlag('v', "verbose output")
        .addFlag('v', "verbose", "verbose output")
        .addFlag('a', "include hidden files")
        .addFlag('a', "all", "include hidden files")
        .addFlagValue('d', "max depth")
        .addFlagValue('d', "depth", "max depth")
        .addFlagValue('s', "size filter", accepts_negative_size)
        .addFlagValue('s', "size", "size filter", accepts_negative_size)
        .addFlagValue('m', "modification time filter")
        .addFlagValue('m', "mtime", "modification time filter")
        .addFlagValue('p', "permission filter", accepts_empty_filter)
        .addFlagValue('p', "perm", "permission filter", accepts_empty_filter)
        .addFlagValue('u', "user filter", accepts_empty_filter)
        .addFlagValue('u', "user", "user filter", accepts_empty_filter)
        .addFlagValue('g', "group filter", accepts_empty_filter)
        .addFlagValue('g', "group", "group filter", accepts_empty_filter)
        .addFlagValue('t', "type filter")
        .addFlagValue('t', "type", "type filter")
        .addFlagValue('x', "exclude pattern", accepts_empty_filter)
        .addFlagValue('x', "exclude", "exclude pattern", accepts_empty_filter)
        .addFlag('e', "stop on error")
        .addFlag('e', "stop-on-error", "stop on error")
        .addFlag('c', "confirm mode")
        .addFlag('c', "confirm", "confirm mode")
        .addFlagValue('j', "parallel jobs")
        .addFlagValue('j', "jobs", "parallel jobs")
        .addFlagValue('w', "shell path")
        .addFlagValue('w', "shell", "shell path")
        .addFlag('l', "list all matches")
        .addFlag('l', "list-all", "list all matches")
        .addFlag('h', "show help")
        .addFlag('h', "help", "show help")
        .addFlag('z', "regex match mode")
        .addFlag('z', "regex-match", "Regex mode match")
        .addFlag('b', "glob mode")
        .addFlag('b', "glob", "glob mode")
        .addFlag('i', "glob exclude mode")
        .addFlag('i', "glob-exclude", "glob exclude mode")
        .addFlagValue('f', "filter expression", accepts_empty_filter)
        .addFlagValue('f', "expr", "filter expression", accepts_empty_filter)
        .addFlag('F', "literal pattern")
        .addFlag('F', "fixed-strings", "literal pattern")
        .addFlag(IGNORE_CASE, "ignore-case", "case-insensitive patterns")
        .addFlag(SMART_CASE, "smart-case", "case sensitivity based on each pattern")
        .addFlag(FILES, "files", "print matching paths")
        .addFlag(PRINT0, "print0", "print NUL-terminated matching paths")
        .addFlag(EXEC_CMD, "exec-cmd", "run a command on matching paths")
        .addFlag(EXEC_ARGV, "exec-argv", "run a program without a shell")
        .addFlag(STDIN_PATHS, "stdin", "read newline-delimited paths from stdin")
        .addFlag(STDIN0_PATHS, "stdin0", "read NUL-delimited paths from stdin")
        .addFlag(SORT, "sort", "sort matches by path and line number")
        .addFlagValue(TAKE, "take", "maximum number of matches to use")
        .addFlagValue(RANGE, "range", "zero-based match range START,STOP")
        .addFlagValue(OUTPUT, "output", "save commands to a new Bash script")
        .addFlagValue(CONTAINS, "contains", "content regex", accepts_empty_filter)
        .addFlag(LINE_NUMBER, "line-number", "print matching lines with line numbers")
        .addFlag('0', "NUL-terminate paths")
        .addFlag('0', "null", "NUL-terminate paths");

    std::vector<std::string> positional;
    std::optional<size_t> option_boundary;
    bool exec_cmd = false;
    bool exec_argv = false;
    bool stdin_paths_requested = false;
    bool stdin_null = false;

    try {
        arg::Argument option;
        while (parser >> option) {
            switch (parser.flag) {
            case 'n':
                opts.dry_run = true;
                break;
            case 'v':
                opts.verbose = true;
                break;
            case 'a':
                opts.hidden = true;
                break;
            case 'd':
                opts.max_depth = parse_signed_integer(option.arg_value, "--depth");
                break;
            case 's':
                opts.size_filter = parse_size_filter(option.arg_value);
                break;
            case 'm':
                opts.mtime_filter = parse_time_filter(option.arg_value);
                break;
            case 'p':
                if (option.arg_value.empty())
                    opts.perm_filter.reset();
                else
                    opts.perm_filter = parse_integer<mode_t>(option.arg_value, "--perm", 8);
                break;
            case 'u':
                opts.user_filter = option.arg_value;
                break;
            case 'g':
                opts.group_filter = option.arg_value;
                break;
            case 't':
                if (option.arg_value == "f" || option.arg_value == "d" || option.arg_value == "l") {
                    opts.type_filter = option.arg_value[0];
                } else {
                    print_error(std::format("invalid type '{}'. Use f (file), d (directory), or l (symlink).", option.arg_value));
                    return EXIT_FAILURE;
                }
                break;
            case 'x':
                opts.exclude_pattern = option.arg_value;
                break;
            case 'e':
                opts.stop_on_error = true;
                break;
            case 'c':
                opts.confirm = true;
                break;
            case 'j':
                opts.jobs = parse_signed_integer(option.arg_value, "--jobs");
                if (opts.jobs < 1)
                    opts.jobs = 1;
                break;
            case 'w': {
                opts.shell = option.arg_value;
                auto slash = opts.shell.rfind('/');
                opts.shell_name = (slash != std::string::npos) ? opts.shell.substr(slash + 1) : opts.shell;
                break;
            }
            case 'l':
                opts.collect_all = true;
                break;
            case 'h':
                print_help(argv[0]);
                return 0;
            case 'z':
                opts.mode = RegExMode::REGEX_MATCH;
                break;
            case 'b':
                opts.glob = true;
                break;
            case 'i':
                opts.glob_exclude = true;
                break;
            case 'f':
                opts.expr_str = option.arg_value;
                break;
            case 'F':
                opts.fixed_strings = true;
                break;
            case IGNORE_CASE:
                opts.case_mode = CaseMode::INSENSITIVE;
                break;
            case SMART_CASE:
                opts.case_mode = CaseMode::SMART;
                break;
            case FILES:
                opts.print_files = true;
                break;
            case EXEC_CMD:
                exec_cmd = true;
                break;
            case EXEC_ARGV:
                exec_argv = true;
                break;
            case STDIN_PATHS:
                stdin_paths_requested = true;
                break;
            case STDIN0_PATHS:
                stdin_null = true;
                break;
            case SORT:
                opts.sort_matches = true;
                break;
            case TAKE:
                opts.take = parse_integer<size_t>(option.arg_value, "--take");
                break;
            case OUTPUT:
                opts.output_path = option.arg_value;
                break;
            case RANGE: {
                const std::string_view bounds = option.arg_value;
                const auto comma = bounds.find(',');
                if (comma == std::string_view::npos)
                    throw std::invalid_argument("--range requires START,STOP");
                const auto start = parse_integer<size_t>(bounds.substr(0, comma), "--range");
                const auto stop = parse_integer<size_t>(bounds.substr(comma + 1), "--range");
                if (stop < start)
                    throw std::invalid_argument("--range requires STOP to be at least START");
                opts.range_start = start;
                opts.range_length = stop - start;
                break;
            }
            case CONTAINS:
                opts.content_pattern = option.arg_value;
                break;
            case LINE_NUMBER:
                opts.line_number = true;
                break;
            case '0':
                opts.null_separator = true;
                break;
            case PRINT0:
                opts.print_files = true;
                opts.null_separator = true;
                break;
            case '-':
                if (parser.options_ended() && !option_boundary)
                    option_boundary = positional.size();
                positional.push_back(option.arg_value);
                break;
            }
        }
        if (parser.options_ended() && !option_boundary)
            option_boundary = positional.size();
    } catch (const arg::ArgException<> &e) {
        print_error(e.text());
        return EXIT_FAILURE;
    } catch (const std::logic_error &e) {
        print_error(e.what());
        return EXIT_FAILURE;
    }

    if (exec_cmd && (opts.print_files || opts.line_number)) {
        print_error("--exec-cmd cannot be combined with --files or --line-number.");
        return EXIT_FAILURE;
    }
    if (exec_argv && (exec_cmd || opts.print_files || opts.line_number)) {
        print_error("--exec-argv cannot be combined with --exec-cmd, --files, or --line-number.");
        return EXIT_FAILURE;
    }
    if (stdin_paths_requested && stdin_null) {
        print_error("--stdin and --stdin0 cannot be combined.");
        return EXIT_FAILURE;
    }
    if (opts.line_number) {
        if (!opts.content_pattern) {
            print_error("--line-number requires --contains.");
            return EXIT_FAILURE;
        }
        opts.print_files = true;
    }
    if (opts.null_separator && !opts.print_files) {
        print_error("--null requires --files.");
        return EXIT_FAILURE;
    }
    if (!opts.output_path.empty() && opts.print_files) {
        print_error("--output requires command mode.");
        return EXIT_FAILURE;
    }
    if (opts.fixed_strings && (opts.glob || !opts.expr_str.empty())) {
        print_error("--fixed-strings cannot be combined with --glob or --expr.");
        return EXIT_FAILURE;
    }

    struct stat stdin_stat{};
    const bool redirected_stdin = fstat(STDIN_FILENO, &stdin_stat) == 0 &&
                                  (S_ISFIFO(stdin_stat.st_mode) || S_ISREG(stdin_stat.st_mode) || S_ISSOCK(stdin_stat.st_mode));
    const bool explicit_file_mode_directory = opts.print_files && !positional.empty() &&
                                              (positional.size() > 1 || !opts.expr_str.empty());
    std::error_code ec;
    const bool paths_from_stdin = stdin_paths_requested || stdin_null ||
                                  (redirected_stdin && !explicit_file_mode_directory &&
                                   (positional.empty() || !fs::is_directory(positional.front(), ec)));
    const size_t pattern_count = opts.expr_str.empty() ? 1 : 0;
    size_t directory_count = paths_from_stdin ? 0 : 1;
    if (!paths_from_stdin) {
        // Keep the required command and pattern slots available. In listing mode the pattern is optional.
        const size_t required_tail = opts.print_files ? 0 : 1 + pattern_count;
        const size_t directory_limit = option_boundary.value_or(
            positional.size() - std::min(positional.size(), required_tail));
        while (directory_count < directory_limit && fs::is_directory(positional[directory_count], ec))
            ++directory_count;
    }

    if (opts.print_files) {
        if (opts.collect_all) {
            print_error("--files cannot be combined with --list-all.");
            return EXIT_FAILURE;
        }
        if (positional.size() < directory_count || positional.size() > directory_count + pattern_count) {
            print_error("--files requires directories or paths from stdin and accepts one optional pattern or --expr.");
            return EXIT_FAILURE;
        }
    } else if (positional.size() < directory_count + 1 + pattern_count) {
        print_error(opts.expr_str.empty()
                        ? "search directories or paths from stdin, a command, and a pattern are required."
                        : "search directories or paths from stdin and a command are required with --expr.");
        print_help(argv[0]);
        return EXIT_FAILURE;
    }

    try {
        const size_t pattern_index = directory_count + (opts.print_files ? 0 : 1);
        PathMatcher matcher;
        if (!opts.expr_str.empty()) {
            matcher.expression = ExprParser(opts.expr_str).parse();
        } else if (positional.size() > pattern_index) {
            const auto &pattern = positional[pattern_index];
            std::string regex = pattern;
            if (opts.glob)
                regex = glob_to_regex(pattern);
            else if (opts.fixed_strings)
                regex = literal_to_regex(pattern);
            matcher.include.emplace(regex, regex_flags(pattern));
        }
        if (!opts.exclude_pattern.empty()) {
            const auto &pattern = opts.exclude_pattern;
            matcher.exclude.emplace(opts.glob_exclude ? glob_to_regex(pattern) : pattern,
                                    regex_flags(pattern));
        }
        if (opts.content_pattern) {
            try {
                matcher.content.emplace(*opts.content_pattern, regex_flags(*opts.content_pattern));
            } catch (const std::regex_error &e) {
                print_error(std::format("invalid --contains regex: {}", e.what()));
                return EXIT_FAILURE;
            }
        }

        std::vector<std::string> stdin_paths;
        if (paths_from_stdin) {
            std::string path;
            while (!interrupted && std::getline(std::cin, path, stdin_null ? '\0' : '\n')) {
                if (path.find('\0') != std::string::npos)
                    throw std::runtime_error("NUL byte in newline-delimited input. Use --stdin0 for NUL-delimited paths.");
                if (!path.empty())
                    stdin_paths.push_back(path);
            }
            if (interrupted)
                return 130;
            if (std::cin.bad() || !std::cin.eof())
                throw std::runtime_error("could not read paths from stdin.");
        }

        const auto find_matches = [&](const auto &visit) {
            if (paths_from_stdin) {
                visit_stdin_paths(stdin_paths, matcher, visit);
                return;
            }
            for (const auto &directory : std::span(positional).first(directory_count)) {
                if (!walk_matches(directory, matcher, visit))
                    return;
            }
        };
        const auto visit_matches = [&](const auto &visit) {
            constexpr auto unlimited = std::numeric_limits<size_t>::max();
            size_t remaining = std::min(opts.take.value_or(unlimited), opts.range_length.value_or(unlimited));
            if (remaining == 0)
                return;

            size_t skip = opts.range_start;
            const auto select_match = [&](const std::string &path, size_t line_number, std::string_view text) {
                if (skip > 0) {
                    --skip;
                    return true;
                }
                --remaining;
                return visit(path, line_number, text) && remaining > 0;
            };
            if (!opts.sort_matches) {
                find_matches(select_match);
                return;
            }
            struct Match {
                std::string path;
                size_t line_number;
                std::string text;
            };
            std::vector<Match> matches;
            find_matches([&](const std::string &path, size_t line_number, std::string_view text) {
                matches.push_back({path, line_number, std::string(text)});
                return true;
            });
            if (interrupted)
                return;
            std::ranges::sort(matches, [](const Match &left, const Match &right) {
                return std::tie(left.path, left.line_number) < std::tie(right.path, right.line_number);
            });
            for (const auto &match : matches) {
                if (interrupted || !select_match(match.path, match.line_number, match.text))
                    break;
            }
        };

        if (opts.print_files) {
            visit_matches(print_match);
            if (interrupted)
                return 130;
            if (!std::cout.flush()) {
                print_error("could not write search results.");
                return EXIT_FAILURE;
            }
            return stats.search_failed ? EXIT_FAILURE : EXIT_SUCCESS;
        }

        const auto &input = positional[directory_count];
        const auto command_arguments = std::span<const std::string>(positional).subspan(pattern_index + pattern_count);
        size_t index = (opts.collect_all) ? 1 : 2;
        std::vector<std::string> args;
        if (!opts.collect_all)
            args.push_back("filename");
        if (!exec_argv) {
            for (const auto &argument : command_arguments) {
                if (!input.contains(std::format("%{}", index))) {
                    print_error(std::format("command has no placeholder %{} for extra argument \"{}\"", index, argument));
                    return EXIT_FAILURE;
                }
                args.push_back(argument);
                ++index;
            }
        }
        std::ostringstream script;
        std::ostream *script_output = opts.output_path.empty() ? nullptr : &script;
        if (script_output)
            begin_script(script, exec_argv, paths_from_stdin);
        std::ifstream terminal;
        const auto confirmation_stream = [&]() -> std::istream & {
            if (script_output || !opts.confirm || !paths_from_stdin)
                return std::cin;
            if (!terminal.is_open()) {
                terminal.open("/dev/tty");
                if (!terminal)
                    throw std::runtime_error("--confirm requires a terminal when reading paths from stdin.");
            }
            return terminal;
        };

        if (opts.collect_all) {
            std::vector<std::string> files;
            visit_matches([&files](const std::string &fullpath, size_t, std::string_view) {
                files.push_back(fullpath);
                return true;
            });
            if (interrupted)
                return 130;
            if (files.empty()) {
                if (script_output)
                    return save_script(script);
                return stats.search_failed ? EXIT_FAILURE : EXIT_SUCCESS;
            }
            auto &confirmation_input = confirmation_stream();
            if (exec_argv) {
                proc_argv(input, command_arguments, {}, files, confirmation_input, script_output, std::nullopt);
                if (script_output)
                    return save_script(script);
                if (interrupted)
                    return 130;
                return stats.search_failed || stats.commands_failed > 0 ? EXIT_FAILURE : EXIT_SUCCESS;
            }
            const bool completed = proc_cmd(input, args, confirmation_input, script_output,
                                            std::nullopt, shell_path_list(files));
            if (script_output)
                return save_script(script);
            if (interrupted)
                return 130;
            if (completed)
                return stats.search_failed || stats.commands_failed > 0 ? EXIT_FAILURE : EXIT_SUCCESS;
            std::cerr << "List all command failed.\n";
            return EXIT_FAILURE;
        }

        size_t next_match_index = 0;
        visit_matches([&](const std::string &fullpath, size_t, std::string_view) {
            const auto match_index = next_match_index++;
            auto &confirmation_input = confirmation_stream();
            if (exec_argv)
                return proc_argv(input, command_arguments, fullpath, {}, confirmation_input, script_output, match_index);
            args[0] = fullpath;
            return proc_cmd(input, args, confirmation_input, script_output, match_index);
        });
        if (script_output)
            return save_script(script);
        if (opts.jobs > 1)
            wait_all();

        if (interrupted) {
            // Kill outstanding child processes
            for (pid_t pid : child_pids)
                kill(pid, SIGTERM);
            for (pid_t pid : child_pids)
                waitpid(pid, nullptr, 0);
            child_pids.clear();
            std::cerr << "\nInterrupted.\n";
            if (opts.verbose || opts.dry_run || stats.commands_failed > 0 || stats.commands_run > 0) {
                if (use_color(2)) {
                    std::cerr << std::format("\x1b[1mSummary:\x1b[0m \x1b[1;32m{}\x1b[0m matched, \x1b[1;33m{}\x1b[0m run, {}{}\x1b[0m failed\n",
                                             stats.files_matched, stats.commands_run,
                                             stats.commands_failed > 0 ? "\x1b[1;31m" : "\x1b[1;32m",
                                             stats.commands_failed);
                } else {
                    std::cerr << std::format("Summary: {} matched, {} run, {} failed\n",
                                             stats.files_matched, stats.commands_run, stats.commands_failed);
                }
            }
            return 130;
        }

        if (opts.verbose || opts.dry_run || stats.commands_failed > 0) {
            if (use_color(2)) {
                std::cerr << std::format("\n\x1b[1mSummary:\x1b[0m \x1b[1;32m{}\x1b[0m matched, \x1b[1;33m{}\x1b[0m run, {}{}\x1b[0m failed\n",
                                         stats.files_matched, stats.commands_run,
                                         stats.commands_failed > 0 ? "\x1b[1;31m" : "\x1b[1;32m",
                                         stats.commands_failed);
            } else {
                std::cerr << std::format("\nSummary: {} matched, {} run, {} failed\n",
                                         stats.files_matched, stats.commands_run, stats.commands_failed);
            }
        }
    } catch (const std::exception &e) {
        print_error(e.what());
        return EXIT_FAILURE;
    }

    return stats.commands_failed > 0 || stats.search_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
