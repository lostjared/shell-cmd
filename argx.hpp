
/**
 * @file argx.hpp
 * @brief Lightweight, header-only, template command-line argument parser.
 *
 * Supports both short options (@c -x) and long options (@c --name), with or
 * without values, for any string type that satisfies the StringType concept
 * (typically @c std::string or @c std::wstring).
 *
 * Typical usage:
 * @code
 * arg::Argz<std::string> parser(argc, argv);
 * constexpr int input = 'i';
 * parser.addFlagValue(input, "Input file")
 *       .addFlagValue(input, "input", "Input file");
 * arg::Argument<std::string> arg;
 * int code;
 * while ((code = parser.proc(arg)) != -1) { ... }
 * @endcode
 */

#ifndef ARGX_HPP
#define ARGX_HPP

#include <algorithm>
#include <compare>
#include <concepts>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <ranges>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace arg {
    /**
     * @concept StringType
     * @brief Models a string-like class with indexing, concatenation, length, and value_type.
     *
     * Both @c std::string and @c std::wstring satisfy this concept.
     * @tparam T The type to constrain.
     */
    template <typename T>
    concept StringType = std::is_class_v<T> && requires(T type) {
        type.length();
        type[0];
        type += type;
        type = type;
        typename T::value_type;
        typename T::size_type;
        { type.length() } -> std::same_as<typename T::size_type>;
        { type[0] } -> std::same_as<typename T::value_type &>;
        { type += T{} } -> std::same_as<T &>;
        { type = T{} } -> std::same_as<T &>;
    };

    /** @brief Discriminator for option kind used inside Argument. */
    enum class ArgType {
        ARG_SINGLE,
        ARG_SINGLE_VALUE,
        ARG_DOUBLE,
        ARG_DOUBLE_VALUE,
        ARG_NONE
    };

    /**
     * @struct Argument
     * @brief Describes a single parsed argument entry returned by Argz::proc().
     * @tparam String String type satisfying StringType.
     *
     * After a successful call to Argz::proc() the member @c arg_letter holds the
     * matched option code (or zero for positional arguments) and @c arg_value holds
     * any associated value string.
     */
    template <StringType String = std::string>
    struct Argument {
        String arg_name;                                        ///< Long option name (e.g. @c "output").
        int arg_letter;                                         ///< Short option code (e.g. @c 'o') or unique integer for long-only options.
        String arg_value;                                       ///< Value string supplied after the option, if any.
        ArgType arg_type;                                       ///< Which @c ArgType variant this argument represents.
        String desc;                                            ///< Human-readable description used in help output.
        bool (*accept_special_value)(const String &) = nullptr; ///< Accept additional empty or dash-prefixed values.
        ~Argument() = default;
        Argument() : arg_name{}, arg_letter{}, arg_value{}, arg_type{}, desc{} {}
        Argument(const Argument &) = default;
        Argument &operator=(const Argument &) = default;
        auto operator<=>(const Argument<String> &a) const { return (arg_letter <=> a.arg_letter); }
        bool operator==(const Argument<String> &a) const { return arg_letter == a.arg_letter; }
    };

    /**
     * @struct ArgumentData
     * @brief Holds the raw @c argv strings converted to the target @c String type.
     * @tparam String String type satisfying StringType.
     */
    template <StringType String = std::string>
    struct ArgumentData {
        std::vector<String> args; ///< Converted argv entries (argv[1] … argv[argc-1]).
        int argc = 0;             ///< Original argc value.
        ~ArgumentData() = default;
        ArgumentData() = default;
        ArgumentData(const ArgumentData<String> &a) : args{a.args}, argc{a.argc} {}
        ArgumentData &operator=(const ArgumentData<String> &a) {
            if (this == &a) {
                return *this;
            }
            args = a.args;
            argc = a.argc;
            return *this;
        }
        ArgumentData(ArgumentData<String> &&a) : args{std::move(a.args)}, argc{a.argc} {}
        ArgumentData<String> &operator=(ArgumentData<String> &&a) {
            if (this == &a) {
                return *this;
            }
            args = std::move(a.args);
            argc = a.argc;
            return *this;
        }
    };

    /**
     * @class ArgException
     * @brief Exception thrown by Argz::proc() on unrecognised or malformed options.
     * @tparam String String type satisfying StringType.
     */
    template <StringType String = std::string>
    class ArgException {
      public:
        ArgException() = default;
        ArgException(const String &s) : value{s} {}
        String text() const { return value; }

      private:
        String value;
    };

    /**
     * @class Argz
     * @brief Template command-line argument parser.
     * @tparam String String type satisfying StringType (usually @c std::string or @c std::wstring).
     *
     * Options are registered with addFlag() and addFlagValue() before parsing.
     * Extract arguments with operator>>() or call proc() directly.
     */
    template <StringType String = std::string>
    class Argz {
      public:
        int flag = 0; ///< Result of the most recent extraction with operator>>.

        ~Argz() = default;
        Argz() = default;

        /**
         * @brief Construct and immediately ingest argv.
         * @param argc Argument count from main().
         * @param argv Argument vector from main().
         */
        Argz(int argc, char **argv) { initArgs(argc, argv); }
        Argz(const Argz<String> &a) : flag{a.flag}, arg_data{a.arg_data}, arg_info{a.arg_info}, long_arg_info{a.long_arg_info}, index{a.index}, cindex{a.cindex}, end_of_options{a.end_of_options} {}

        Argz<String> &operator=(const Argz<String> &a) {
            if (this == &a) {
                return *this;
            }
            arg_data = a.arg_data;
            arg_info = a.arg_info;
            long_arg_info = a.long_arg_info;
            flag = a.flag;
            index = a.index;
            cindex = a.cindex;
            end_of_options = a.end_of_options;
            return *this;
        }

        Argz(Argz<String> &&a) : flag{a.flag}, arg_data{std::move(a.arg_data)}, arg_info{std::move(a.arg_info)}, long_arg_info{std::move(a.long_arg_info)}, index{a.index}, cindex{a.cindex}, end_of_options{a.end_of_options} {}

        Argz<String> &operator=(Argz<String> &&a) {
            if (this == &a) {
                return *this;
            }
            arg_data = std::move(a.arg_data);
            arg_info = std::move(a.arg_info);
            long_arg_info = std::move(a.long_arg_info);
            flag = a.flag;
            index = a.index;
            cindex = a.cindex;
            end_of_options = a.end_of_options;
            return *this;
        }

        /**
         * @brief Ingest argc/argv, converting to the target String type.
         * @param argc Argument count.
         * @param argv Argument vector.
         * @return Reference to @c *this for method chaining.
         */
        Argz<String> &initArgs(int argc, char **argv) {
            ArgumentData<String> data;
            data.argc = argc;
            if (argc > 1) {
                data.args.reserve(static_cast<size_t>(argc - 1));
            }
            if constexpr (std::is_same<typename String::value_type, char>::value) {
                for (int i = 1; i < argc; ++i) {
                    const char *a = (argv != nullptr) ? argv[i] : nullptr;
                    data.args.emplace_back(a != nullptr ? a : "");
                }
            }
            if constexpr (std::is_same<typename String::value_type, wchar_t>::value) {
                for (int i = 1; i < argc; ++i) {
                    const char *a = (argv != nullptr) ? argv[i] : nullptr;
                    String converted;
                    if (a != nullptr) {
                        for (size_t z = 0; a[z] != 0; ++z) {
                            converted += static_cast<typename String::value_type>(a[z]);
                        }
                    }
                    data.args.push_back(std::move(converted));
                }
            }
            arg_data = std::move(data);
            reset();
            return *this;
        }

        /** @brief Reset the parse cursor and extraction status. */
        void reset() {
            flag = 0;
            index = 0;
            cindex = 1;
            end_of_options = false;
        }

        /**
         * @brief Register a flag-only short option (e.g. @c -v, @c -h).
         * @param c           Short option character code.
         * @param description Help text.
         * @return Reference to @c *this for chaining.
         */
        Argz<String> &addFlag(const int &c, const String &description) {
            Argument<String> a{};
            a.arg_letter = c;
            a.arg_type = ArgType::ARG_SINGLE;
            a.desc = description;
            arg_info[c] = a;
            return *this;
        }

        /**
         * @brief Register a short option that requires a value argument (e.g. @c -o file).
         * @param c           Short option character code.
         * @param description Help text.
         * @param accept_special_value Optional predicate for additional empty or dash-prefixed values.
         * @return Reference to @c *this for chaining.
         */
        Argz<String> &addFlagValue(const int &c, const String &description,
                                   bool (*accept_special_value)(const String &) = nullptr) {
            Argument<String> a{};
            a.arg_letter = c;
            a.arg_type = ArgType::ARG_SINGLE_VALUE;
            a.desc = description;
            a.accept_special_value = accept_special_value;
            arg_info[c] = a;
            return *this;
        }

        /**
         * @brief Register a flag-only long option (e.g. @c --verbose).
         * @param code        Integer code unique among long options. May match a short option code.
         * @param value       Long option name string (without @c --).
         * @param description Help text.
         * @return Reference to @c *this for chaining.
         */
        Argz<String> &addFlag(const int &code, const String &value, const String &description) {
            Argument<String> a{};
            a.arg_letter = code;
            a.arg_type = ArgType::ARG_DOUBLE;
            a.desc = description;
            a.arg_name = value;
            long_arg_info[code] = a;
            return *this;
        }

        /**
         * @brief Register a long option that requires a value argument (e.g. @c --output file).
         * @param code        Integer code unique among long options. May match a short option code.
         * @param value       Long option name string.
         * @param description Help text.
         * @param accept_special_value Optional predicate for additional empty or dash-prefixed values.
         * @return Reference to @c *this for chaining.
         */
        Argz<String> &addFlagValue(const int &code, const String &value, const String &description,
                                   bool (*accept_special_value)(const String &) = nullptr) {
            Argument<String> a{};
            a.arg_letter = code;
            a.arg_type = ArgType::ARG_DOUBLE_VALUE;
            a.desc = description;
            a.arg_name = value;
            a.accept_special_value = accept_special_value;
            long_arg_info[code] = a;
            return *this;
        }

        /**
         * @brief Look up the integer code registered for a long option name.
         * @param value Long option name (without @c --).
         * @return The registered code, or @c -1 if not found.
         */
        int lookUpCode(const String &value) const {
            for (const auto &i : long_arg_info) {
                if (i.second.arg_name == value) {
                    return i.second.arg_letter;
                }
            }
            return -1;
        }

        /** @return True until an extraction reaches the end of the arguments. */
        operator bool() const noexcept { return flag != -1; }

        /** @brief Parse the next argument with proc() and store its result in flag. */
        Argz<String> &operator>>(Argument<String> &a) {
            flag = proc(a);
            return *this;
        }

        /**
         * @brief Advance the cursor and parse the next argument.
         * @param a Output: filled with the matched option details.
         * @return The option code on success; @c '-' for a positional argument; @c -1 when exhausted.
         * @throws ArgException<String> On unrecognised options or missing values.
         *         The output argument and cursor remain unchanged on these errors.
         */
        int proc(Argument<String> &a) {
            using Char = typename String::value_type;
            while (index < static_cast<int>(arg_data.args.size())) {
                const String &token = arg_data.args[index];
                if (!end_of_options && token == String(2, static_cast<Char>('-'))) {
                    end_of_options = true;
                    ++index;
                    continue;
                }
                if (end_of_options || token.size() < 2 || token[0] != static_cast<Char>('-')) {
                    a = Argument<String>{};
                    a.arg_type = ArgType::ARG_NONE;
                    a.arg_name = a.arg_value = token;
                    ++index;
                    return '-';
                }
                if (token[1] == static_cast<Char>('-')) {
                    const auto eq = token.find(static_cast<Char>('='), 2);
                    const String name = token.substr(2, eq == String::npos ? String::npos : eq - 2);
                    const int code = lookUpCode(name);
                    if (code == -1) {
                        throwUnknownOption(token);
                    }
                    const auto &option = long_arg_info.at(code);
                    if (option.arg_type == ArgType::ARG_DOUBLE && eq != String::npos) {
                        throwInvalidValue();
                    }
                    Argument<String> parsed = option;
                    parsed.arg_name = name;
                    int consumed = 1;
                    if (option.arg_type == ArgType::ARG_DOUBLE_VALUE) {
                        if (eq != String::npos) {
                            parsed.arg_value = token.substr(eq + 1);
                            if (parsed.arg_value.empty() && !acceptsSpecialValue(option, parsed.arg_value))
                                throwMissingValue();
                        } else {
                            parsed.arg_value = nextValue(option);
                            consumed = 2;
                        }
                    }
                    a = parsed;
                    index += consumed;
                    return code;
                }
                const int code = static_cast<int>(token[cindex]);
                const auto it = arg_info.find(code);
                if (it == arg_info.end() || (it->second.arg_type != ArgType::ARG_SINGLE && it->second.arg_type != ArgType::ARG_SINGLE_VALUE)) {
                    throwUnknownOption(token);
                }
                Argument<String> parsed = it->second;
                parsed.arg_name = String(1, token[cindex]);
                int consumed = 0;
                int next_cindex = cindex + 1;
                if (parsed.arg_type == ArgType::ARG_SINGLE_VALUE) {
                    if (next_cindex < static_cast<int>(token.size())) {
                        parsed.arg_value = token.substr(next_cindex);
                        consumed = 1;
                    } else {
                        parsed.arg_value = nextValue(parsed);
                        consumed = 2;
                    }
                    next_cindex = 1;
                } else if (next_cindex >= static_cast<int>(token.size())) {
                    next_cindex = 1;
                    consumed = 1;
                }
                a = parsed;
                index += consumed;
                cindex = next_cindex;
                return code;
            }
            return -1;
        }

        /**
         * @brief Print all registered options to any ostream-like object.
         * @tparam T Output stream type (e.g. @c std::ostream, @c std::wostream).
         * @param cout Destination stream.
         */
        template <typename T>
        void help(T &cout) {
            using char_type = typename std::decay<decltype(*std::declval<T>().rdbuf())>::type::char_type;
            const bool use_color = supportsColor(cout);
            auto write_ansi = [&](const char *seq) {
                if (!use_color) {
                    return;
                }
                if constexpr (std::is_same_v<char_type, char>) {
                    cout << seq;
                } else if constexpr (std::is_same_v<char_type, wchar_t>) {
                    for (const char *p = seq; *p != '\0'; ++p) {
                        cout << static_cast<char_type>(*p);
                    }
                }
            };
            auto write_padding = [&](size_t count) {
                for (size_t i = 0; i < count; ++i) {
                    cout << static_cast<char_type>(' ');
                }
            };
            struct HelpRow {
                String token;
                String desc;
                bool is_short;
            };
            std::vector<Argument<String>> v;
            std::vector<Argument<String>> v2;
            for (const auto &i : arg_info) {
                if (i.second.arg_type == ArgType::ARG_SINGLE || i.second.arg_type == ArgType::ARG_SINGLE_VALUE)
                    v.push_back(i.second);
            }
            for (const auto &i : long_arg_info) {
                v2.push_back(i.second);
            }
            std::ranges::sort(v);
            std::ranges::sort(v2);
            std::vector<HelpRow> rows;
            rows.reserve(v.size() + v2.size());
            for (const auto &a : v) {
                String token;
                token += static_cast<char_type>('-');
                token += static_cast<char_type>(a.arg_letter);
                rows.push_back(HelpRow{std::move(token), a.desc, true});
            }
            for (const auto &a : v2) {
                String token;
                token += static_cast<char_type>('-');
                token += static_cast<char_type>('-');
                token += a.arg_name;
                rows.push_back(HelpRow{std::move(token), a.desc, false});
            }
            size_t token_width = 0;
            for (const auto &row : rows) {
                token_width = std::max(token_width, static_cast<size_t>(row.token.length()));
            }
            const size_t desc_column = token_width + 2;
            for (const auto &row : rows) {
                write_ansi(row.is_short ? "\x1b[1;36m" : "\x1b[1;35m");
                cout << row.token;
                write_ansi("\x1b[0m");
                if (desc_column > row.token.length()) {
                    write_padding(desc_column - row.token.length());
                } else {
                    write_padding(2);
                }
                write_ansi("\x1b[90m");
                cout << row.desc;
                write_ansi("\x1b[0m");
                cout << static_cast<char_type>('\n');
            }
        }
        /** @return Number of argv entries consumed so far. */
        size_t count() const { return static_cast<size_t>(index); }

        /** @return Whether the end-of-options marker has been consumed. */
        bool options_ended() const { return end_of_options; }

      protected:
        ArgumentData<String> arg_data;
        std::unordered_map<int, Argument<String>> arg_info;

      private:
        std::unordered_map<int, Argument<String>> long_arg_info;

        template <typename Stream>
        static bool supportsColor(const Stream &stream) {
            if constexpr (std::is_same_v<Stream, std::ostream>) {
                if (&stream != &std::cout) {
                    return false;
                }
#if defined(_WIN32)
                return _isatty(_fileno(stdout));
#else
                return isatty(fileno(stdout));
#endif
            } else if constexpr (std::is_same_v<Stream, std::wostream>) {
                if (&stream != &std::wcout) {
                    return false;
                }
#if defined(_WIN32)
                return _isatty(_fileno(stdout));
#else
                return isatty(fileno(stdout));
#endif
            } else {
                return false;
            }
        }

        [[noreturn]] void throwUnknownOption(const String &token) const {
            if constexpr (std::is_same<typename String::value_type, char>::value) {
                String value = "Error argument: ";
                value += token;
                value += " switch not found";
                throw ArgException<String>(value);
            }
            if constexpr (std::is_same<typename String::value_type, wchar_t>::value) {
                String value = L"Error argument: ";
                value += token;
                value += L" switch not found";
                throw ArgException<String>(value);
            }
        }

        bool isSignedNumericToken(const String &s) const {
            if (s.empty()) {
                return false;
            }

            const auto ch_minus = static_cast<typename String::value_type>('-');
            const auto ch_plus = static_cast<typename String::value_type>('+');
            const auto ch_dot = static_cast<typename String::value_type>('.');
            const auto ch_e = static_cast<typename String::value_type>('e');
            const auto ch_E = static_cast<typename String::value_type>('E');
            const auto ch_0 = static_cast<typename String::value_type>('0');
            const auto ch_9 = static_cast<typename String::value_type>('9');

            size_t i = 0;
            if (s[i] == ch_minus || s[i] == ch_plus) {
                ++i;
            }
            if (i >= s.length()) {
                return false;
            }

            bool has_digit = false;
            bool has_dot = false;
            for (; i < s.length(); ++i) {
                const auto ch = s[i];
                if (ch >= ch_0 && ch <= ch_9) {
                    has_digit = true;
                    continue;
                }
                if (ch == ch_dot && !has_dot) {
                    has_dot = true;
                    continue;
                }
                if ((ch == ch_e || ch == ch_E) && has_digit) {
                    size_t j = i + 1;
                    if (j < s.length() && (s[j] == ch_minus || s[j] == ch_plus)) {
                        ++j;
                    }
                    if (j >= s.length()) {
                        return false;
                    }
                    bool exp_digit = false;
                    for (; j < s.length(); ++j) {
                        if (s[j] >= ch_0 && s[j] <= ch_9) {
                            exp_digit = true;
                        } else {
                            return false;
                        }
                    }
                    return exp_digit;
                }
                return false;
            }
            return has_digit;
        }

        static bool acceptsSpecialValue(const Argument<String> &option, const String &value) {
            return option.accept_special_value && option.accept_special_value(value);
        }

        String nextValue(const Argument<String> &option) const {
            if (index + 1 >= static_cast<int>(arg_data.args.size()))
                throwMissingValue();
            const String &value = arg_data.args[index + 1];
            if ((value.empty() || (value[0] == static_cast<typename String::value_type>('-') &&
                                   !isSignedNumericToken(value))) &&
                !acceptsSpecialValue(option, value)) {
                throwMissingValue();
            }
            return value;
        }

        [[noreturn]] static void throwMissingValue() {
            if constexpr (std::is_same_v<typename String::value_type, char>)
                throw ArgException<String>("Expected Value");
            else
                throw ArgException<String>(L"Expected Value");
        }

        [[noreturn]] static void throwInvalidValue() {
            if constexpr (std::is_same_v<typename String::value_type, char>)
                throw ArgException<String>("Option does not take a value");
            else
                throw ArgException<String>(L"Option does not take a value");
        }

        int index = 0, cindex = 1;
        bool end_of_options = false;
    };
} // namespace arg

#endif
