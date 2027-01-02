#ifndef MLV_APP_MINITEST_H
#define MLV_APP_MINITEST_H

#include <algorithm>
#include <exception>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace minitest {

struct Failure : public std::exception {
    explicit Failure(std::string message_in) : message(std::move(message_in)) {}
    const char * what() const noexcept override { return message.c_str(); }
    std::string message;
};

struct Skip : public std::exception {
    explicit Skip(std::string message_in) : message(std::move(message_in)) {}
    const char * what() const noexcept override { return message.c_str(); }
    std::string message;
};

struct TestCase {
    const char * suite;
    const char * name;
    void (*fn)();
};

inline std::vector<TestCase> & registry()
{
    static std::vector<TestCase> cases;
    return cases;
}

inline int & assertion_count()
{
    static int count = 0;
    return count;
}

inline int & skip_count()
{
    static int count = 0;
    return count;
}

inline std::string & active_filter()
{
    static std::string value;
    return value;
}

inline void set_filter(const std::string & value)
{
    active_filter() = value;
}

inline void note_assertion()
{
    assertion_count() += 1;
}

struct Registrar {
    Registrar(const char * suite, const char * name, void (*fn)())
    {
        registry().push_back({suite, name, fn});
    }
};

template <typename T>
std::string stringify(const T & value)
{
    std::ostringstream stream;
    stream << value;
    return stream.str();
}

[[noreturn]] inline void fail(const char * file,
                              int line,
                              const std::string & expression,
                              const std::string & details = std::string())
{
    std::ostringstream stream;
    stream << file << ":" << line << ": assertion failed: " << expression;
    if (!details.empty()) {
        stream << " (" << details << ")";
    }
    throw Failure(stream.str());
}

[[noreturn]] inline void skip(const char * file,
                              int line,
                              const std::string & reason)
{
    std::ostringstream stream;
    stream << file << ":" << line << ": skipped: " << reason;
    throw Skip(stream.str());
}

struct ParsedTestFilter {
    std::vector<std::string> include;
    std::vector<std::string> exclude;
};

inline std::vector<std::string> split_filter_patterns(const std::string & value)
{
    std::vector<std::string> patterns;
    std::size_t start = 0;
    while (start <= value.size()) {
        const std::size_t end = value.find(':', start);
        const std::string pattern =
            value.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!pattern.empty()) {
            patterns.push_back(pattern);
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return patterns;
}

// The one reading of a filter: names or prefixes (A.*) joined with colons, then from the first dash on the ones to leave out. Only a
// filter that starts with the dash and names something to leave out means every other test. A filter that names nothing selects
// nothing: an empty one, ":", "-", ":-A.B". So does one that starts with --: that is the next option, taken for a filter that is
// missing.
inline ParsedTestFilter parse_test_filter(const std::string & value)
{
    ParsedTestFilter filter;
    if (value.compare(0, 2, "--") == 0) {
        return filter;
    }
    const std::size_t dash = value.find('-');
    filter.include = split_filter_patterns(value.substr(0, dash));
    if (dash != std::string::npos) {
        filter.exclude = split_filter_patterns(value.substr(dash + 1));
    }
    if (dash == 0 && !filter.exclude.empty()) {
        filter.include.push_back("*");
    }
    return filter;
}

inline bool pattern_matches_test_name(const std::string & test_name,
                                      const std::string & pattern)
{
    if (pattern == "*") {
        return true;
    }
    const bool suffix_wildcard =
        !pattern.empty() && pattern[pattern.size() - 1] == '*';
    if (!suffix_wildcard) {
        return test_name == pattern;
    }

    const std::string prefix = pattern.substr(0, pattern.size() - 1);
    bool matches = test_name.compare(0, prefix.size(), prefix) == 0;
    if (!matches && !prefix.empty() && prefix[prefix.size() - 1] == '_') {
        std::string dotted_prefix = prefix;
        dotted_prefix[dotted_prefix.size() - 1] = '.';
        matches = test_name.compare(0, dotted_prefix.size(), dotted_prefix) == 0;
    }
    return matches;
}

inline bool test_matches_filter(const TestCase & test,
                                const ParsedTestFilter & filter)
{
    const std::string test_name =
        std::string(test.suite) + "." + std::string(test.name);
    const bool included =
        std::any_of(filter.include.begin(),
                    filter.include.end(),
                    [&](const std::string & pattern) {
                        return pattern_matches_test_name(test_name, pattern);
                    });
    if (!included) {
        return false;
    }
    return std::none_of(filter.exclude.begin(),
                        filter.exclude.end(),
                        [&](const std::string & pattern) {
                            return pattern_matches_test_name(test_name, pattern);
                        });
}

inline std::vector<TestCase> tests_selected_by(const ParsedTestFilter & filter)
{
    std::vector<TestCase> selected;
    for (const TestCase & test : registry()) {
        if (test_matches_filter(test, filter)) {
            selected.push_back(test);
        }
    }
    return selected;
}

inline void keep_in_registry(const ParsedTestFilter & filter)
{
    registry() = tests_selected_by(filter);
}

// A filter that names something to leave out, or holds two names or more before the dash, keeps in the registry the tests it selects,
// which can be all of them; one name or prefix with nothing named behind a dash, also with a stray colon or dash, leaves the registry
// as it is. tests= in the summary is the size of the registry after this.
// A filter that names nothing changes nothing here: an empty value stands for a run without a filter, and check_selection refuses
// every such filter that the caller gave.
inline void apply_filter(const std::string & value)
{
    const ParsedTestFilter filter = parse_test_filter(value);
    if (filter.include.empty()) {
        return;
    }
    if (filter.exclude.empty() && filter.include.size() == 1) {
        set_filter(filter.include.front());
    } else {
        keep_in_registry(filter);
    }
}

// Whether the filter set with set_filter() selects this test; without one every test is selected.
inline bool is_selected(const TestCase & test)
{
    return active_filter().empty() ||
        pattern_matches_test_name(std::string(test.suite) + "." + std::string(test.name), active_filter());
}

inline int selected_count()
{
    return static_cast<int>(std::count_if(registry().begin(), registry().end(), is_selected));
}

// The number of an --expect-selected value, or 0 when it is not a whole number above 0 (up to nine digits).
inline int parse_expected_selected(const std::string & value)
{
    const bool digits = !value.empty() && value.size() <= 9 &&
        value.find_first_not_of("0123456789") == std::string::npos;
    return digits ? std::stoi(value) : 0;
}

const int kSelectedNoTestExitCode = 7;
const int kExpectSelectedExitCode = 8;

// The selection options of a command line: every value given, because a later one must not hide a wrong one.
struct SelectionOptions {
    std::vector<std::string> filters;
    std::vector<std::string> expected;
    std::vector<std::string> filters_without_a_test;
    // The last filter counts.
    std::string filter() const { return filters.empty() ? std::string() : filters.back(); }
};

// Takes argv[*index] when it is a selection option, and for a --gtest_filter without = the next argument too. An option without its
// value is its own value, which check_selection refuses. Call before apply_filter: each filter is tried here on the whole registry.
// Call after the Qt application is made: a selection that is the value of a Qt option is none. Qt takes its options out of argv, so the
// next argument need not be the one the caller put there: --expect-selected has its number behind the = only.
inline bool take_selection_option(int argc, const char * const * argv, int * index, SelectionOptions * options)
{
    const std::string argument = argv[*index];
    const auto take = [&](const std::string & name, std::vector<std::string> & values) {
        const bool has_value = argument.compare(0, name.size() + 1, name + "=") == 0;
        if (!has_value && argument != name) {
            return false;
        }
        values.push_back(has_value ? argument.substr(name.size() + 1) : name);
        return true;
    };
    if (take("--expect-selected", options->expected)) {
        return true;
    }
    if (!take("--gtest_filter", options->filters)) {
        return false;
    }
    if (argument == "--gtest_filter" && *index + 1 < argc) {
        options->filters.back() = argv[++*index];
    }
    if (tests_selected_by(parse_test_filter(options->filter())).empty()) {
        options->filters_without_a_test.push_back(options->filter());
    }
    return true;
}

// The text with a space in place of every byte outside printable ASCII (0x20 to 0x7E), so that it is one line also for a reader that
// splits at more than CR and LF, as str.splitlines() of Python does. A character outside ASCII leaves one space for each of its bytes.
inline std::string in_one_line(std::string text)
{
    std::replace_if(text.begin(), text.end(), [](unsigned char byte) { return byte < 0x20 || byte > 0x7e; }, ' ');
    return text;
}

// Every value given, by itself. Returns 0 when each is right, else the exit code, with one line on stderr that says why.
inline int check_selection_values(const SelectionOptions & options)
{
    for (const std::string & value : options.expected) {
        if (parse_expected_selected(value) == 0) {
            std::cerr << "[ERROR] write --expect-selected=<number>, a whole number above 0, not: " << in_one_line(value) << "\n";
            return kExpectSelectedExitCode;
        }
    }
    if (!options.filters_without_a_test.empty()) {
        std::cerr << "[ERROR] filter selected no test: " << in_one_line(options.filters_without_a_test.front()) << "\n";
        return kSelectedNoTestExitCode;
    }
    return 0;
}

// Call after the filter is applied and before any test runs. Returns 0 when the run may start, else as check_selection_values.
inline int check_selection(const SelectionOptions & options)
{
    const int wrong_value = check_selection_values(options);
    if (wrong_value != 0) {
        return wrong_value;
    }
    const std::string filter = options.filter();
    const int selected = selected_count();
    for (const std::string & value : options.expected) {
        if (parse_expected_selected(value) != selected) {
            std::cerr << "[ERROR] --expect-selected " << value << ", but " << selected << " selected "
                      << (filter.empty() ? "without a filter" : "by the filter: " + in_one_line(filter)) << "\n";
            return kExpectSelectedExitCode;
        }
    }
    return 0;
}

// Told by run_all() which test it enters, before the test runs, and which one failed. None is set unless a program sets one.
class RunObserver {
public:
    virtual ~RunObserver() = default;
    virtual void entered(const TestCase & test) = 0;
    virtual void failed(const TestCase & test) = 0;
};

inline RunObserver *& run_observer()
{
    static RunObserver * observer = nullptr;
    return observer;
}

// Tools read this line: new fields go at the end. tests= is the size of the registry, not the number of tests that ran.
inline void print_summary(int selected, int failed)
{
    std::cout << "[SUMMARY] tests=" << registry().size()
              << " assertions=" << assertion_count()
              << " skipped=" << skip_count()
              << " failed=" << failed
              << " selected=" << selected
              << " executed=" << selected - skip_count() << "\n";
}

inline int run_all()
{
    int selected = 0;
    int failed = 0;
    for (const TestCase & test : registry()) {
        if (!is_selected(test)) {
            continue;
        }
        selected += 1;
        const int failed_before = failed;
        if (run_observer() != nullptr) {
            run_observer()->entered(test);
        }
        try {
            test.fn();
            std::cout << "[PASS] " << test.suite << "." << test.name << "\n";
        } catch (const Skip & skip_error) {
            skip_count() += 1;
            std::cout << "[SKIP] " << test.suite << "." << test.name
                      << " - " << skip_error.what() << "\n";
        } catch (const Failure & failure) {
            failed += 1;
            std::cerr << "[FAIL] " << test.suite << "." << test.name
                      << " - " << failure.what() << "\n";
        } catch (const std::exception & error) {
            failed += 1;
            std::cerr << "[FAIL] " << test.suite << "." << test.name
                      << " - unexpected exception: " << error.what() << "\n";
        } catch (...) {
            failed += 1;
            std::cerr << "[FAIL] " << test.suite << "." << test.name
                      << " - unknown exception\n";
        }
        if (failed != failed_before && run_observer() != nullptr) {
            run_observer()->failed(test);
        }
    }

    print_summary(selected, failed);
    return failed;
}

} // namespace minitest

#define TEST(SUITE, NAME) \
    static void SUITE##_##NAME(); \
    static ::minitest::Registrar registrar_##SUITE##_##NAME(#SUITE, #NAME, &SUITE##_##NAME); \
    static void SUITE##_##NAME()

#define ASSERT_TRUE(EXPR) \
    do { \
        ::minitest::note_assertion(); \
        if (!(EXPR)) { \
            ::minitest::fail(__FILE__, __LINE__, #EXPR); \
        } \
    } while (0)

#define ASSERT_FALSE(EXPR) ASSERT_TRUE(!(EXPR))

#define ASSERT_EQ(EXPECTED, ACTUAL) \
    do { \
        ::minitest::note_assertion(); \
        const auto & expected_value = (EXPECTED); \
        const auto & actual_value = (ACTUAL); \
        if (!(expected_value == actual_value)) { \
            ::minitest::fail(__FILE__, __LINE__, #ACTUAL " == " #EXPECTED, \
                std::string("expected=") + ::minitest::stringify(expected_value) + \
                ", actual=" + ::minitest::stringify(actual_value)); \
        } \
    } while (0)

#define ASSERT_NE(EXPECTED, ACTUAL) \
    do { \
        ::minitest::note_assertion(); \
        const auto & expected_value = (EXPECTED); \
        const auto & actual_value = (ACTUAL); \
        if (expected_value == actual_value) { \
            ::minitest::fail(__FILE__, __LINE__, #ACTUAL " != " #EXPECTED, \
                std::string("both=") + ::minitest::stringify(actual_value)); \
        } \
    } while (0)

#define ASSERT_NEAR(EXPECTED, ACTUAL, EPSILON) \
    do { \
        ::minitest::note_assertion(); \
        const auto expected_value = (EXPECTED); \
        const auto actual_value = (ACTUAL); \
        const auto epsilon_value = (EPSILON); \
        if (!((actual_value >= (expected_value - epsilon_value)) && (actual_value <= (expected_value + epsilon_value)))) { \
            ::minitest::fail(__FILE__, __LINE__, #ACTUAL " ~= " #EXPECTED, \
                std::string("expected=") + ::minitest::stringify(expected_value) + \
                ", actual=" + ::minitest::stringify(actual_value) + \
                ", epsilon=" + ::minitest::stringify(epsilon_value)); \
        } \
    } while (0)

#define SKIP_TEST(REASON) \
    do { \
        ::minitest::skip(__FILE__, __LINE__, (REASON)); \
    } while (0)

#endif
