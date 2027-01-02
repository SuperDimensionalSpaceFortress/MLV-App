#ifndef TESTS_COMMON_RUN_RECEIPT_H
#define TESTS_COMMON_RUN_RECEIPT_H

// CI-SELF-HOSTED-CONSOLE-AND-CURSOR-ROWS-1: a small file beside the output of console_tests that says which test was entered last
// and how the run ended, for a parent that reads it after the process is gone (tools/testing/console-run-receipt.ps1).
//
// Off unless MLVAPP_TEST_RUN_RECEIPT names a file; off, nothing here writes, prints or flushes. The file holds two lines of kLineSize
// bytes, each a JSON object padded with spaces: the progress line, rewritten in place before each test and at each phase, and behind
// it the terminal line, written once. A process that is killed writes no terminal line: its absence is all that this file can say.
//
// The file has to be new: an existing one (a golden, a hash file, an older receipt) is never written. When a progress line cannot be
// written, the file is emptied and the receipt ends, so that it never names an older test as the last one.

#include "minitest.h"

#include <QString>

#include <cstddef>
#include <string>

namespace run_receipt {

const char kPathVariable[] = "MLVAPP_TEST_RUN_RECEIPT";
const char kIdVariable[] = "MLVAPP_TEST_RUN_RECEIPT_ID";
const std::size_t kLineSize = 1024;

// Make it the first object in main(): its destructor writes the terminal line, after every later object is gone.
class Writer : public minitest::RunObserver
{
public:
    Writer() = default;
    ~Writer() override;
    Writer(const Writer &) = delete;
    Writer & operator=(const Writer &) = delete;

    // Takes both variables out of the environment, so that no child of a test can write this file, and opens the file.
    void start_from_environment();
    bool on() const { return m_file >= 0; }
    // Whether this path is the receipt itself: nothing else may be written there.
    bool owns(const QString & path) const;

    void entered(const minitest::TestCase & test) override;
    void failed(const minitest::TestCase & test) override;
    void phase(const char * name);
    void golden_matched();
    // How main() is about to end. Returns the code, so that it can stand in the return statement.
    int ends(const char * reason, int exit_code, const std::string & detail = std::string());

private:
    static void on_exit();
    static void on_terminate();
    void write_progress();
    void give_up(long keep_lines);
    void close();
    void write_terminal(const char * reason, const int * exit_code, const std::string & detail);

    int m_file = -1; // a descriptor: nothing waits in a buffer
    QString m_path;
    std::string m_id;
    std::string m_phase = "startup";
    std::string m_last_test;
    std::string m_first_failed;
    std::string m_golden = "not_reached";
    int m_entered = 0;
    int m_failed = 0;
    bool m_terminal = false;
    const char * m_reason = nullptr;
    int m_exit_code = 0;
    std::string m_detail;
};

} // namespace run_receipt

#endif
