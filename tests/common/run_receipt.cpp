#include "run_receipt.h"

#include <QByteArray>
#include <QtGlobal>

#include <cstdlib>
#include <exception>
#include <iostream>

#ifdef Q_OS_WIN
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace run_receipt {

namespace {

// The one Writer that is on, for the two handlers, which get no argument.
Writer * g_active = nullptr;
std::terminate_handler g_previous_terminate = nullptr;

long process_id()
{
#ifdef Q_OS_WIN
    return static_cast<long>(GetCurrentProcessId());
#else
    return static_cast<long>(getpid());
#endif
}

// A JSON string of at most limit characters of the text, printable ASCII only.
std::string quoted(const std::string & text, std::size_t limit)
{
    std::string out = "\"";
    for (const char c : minitest::in_one_line(text.substr(0, limit))) {
        if (c == '"' || c == '\\') {
            out += '\\';
        }
        out += c;
    }
    return out + "\"";
}

// Everything printed so far leaves this process. False when a stream did not take it.
bool flush_output()
{
    std::cout.flush();
    std::cerr.flush();
    const bool out = std::fflush(stdout) == 0 && std::ferror(stdout) == 0;
    const bool err = std::fflush(stderr) == 0 && std::ferror(stderr) == 0;
    return out && err && std::cout.good() && std::cerr.good();
}

void write_line(std::FILE * file, long line, std::string text)
{
    text.resize(kLineSize - 1, ' ');
    text += '\n';
    if (std::fseek(file, line * static_cast<long>(kLineSize), SEEK_SET) == 0) {
        std::fwrite(text.data(), 1, text.size(), file);
        std::fflush(file);
    }
}

// A child of a test must not hold the file open after this process ended.
void keep_from_children(std::FILE * file)
{
#ifdef Q_OS_WIN
    SetHandleInformation(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file))), HANDLE_FLAG_INHERIT, 0);
#else
    fcntl(fileno(file), F_SETFD, FD_CLOEXEC);
#endif
}

} // namespace

void Writer::start_from_environment()
{
    const QByteArray path = qgetenv(kPathVariable);
    m_id = qgetenv(kIdVariable).toStdString();
    qunsetenv(kPathVariable);
    qunsetenv(kIdVariable);
    if (path.isEmpty() || on()) {
        return;
    }
    m_file = std::fopen(path.constData(), "wb");
    if (m_file == nullptr) {
        // The suite runs all the same; the parent refuses a run without a receipt.
        std::cerr << "[ERROR] the run receipt cannot be written: " << minitest::in_one_line(path.toStdString()) << std::endl;
        return;
    }
    keep_from_children(m_file);
    g_active = this;
    minitest::run_observer() = this;
    g_previous_terminate = std::set_terminate(&Writer::on_terminate);
    std::atexit(&Writer::on_exit);
    write_progress();
}

Writer::~Writer()
{
    if (!on()) {
        return;
    }
    if (m_reason != nullptr) {
        write_terminal(m_reason, &m_exit_code, m_detail);
    }
    minitest::run_observer() = nullptr;
    std::set_terminate(g_previous_terminate);
    g_active = nullptr;
    std::fclose(m_file);
    m_file = nullptr;
}

void Writer::entered(const minitest::TestCase & test)
{
    // Before the test runs: what the tests before it printed is out, and this one is on record.
    flush_output();
    m_phase = "test";
    m_last_test = std::string(test.suite) + "." + test.name;
    m_entered += 1;
    write_progress();
}

void Writer::failed(const minitest::TestCase & test)
{
    if (m_failed == 0) {
        m_first_failed = std::string(test.suite) + "." + test.name;
    }
    m_failed += 1;
}

void Writer::phase(const char * name)
{
    if (!on()) {
        return;
    }
    flush_output();
    m_phase = name;
    write_progress();
}

void Writer::golden_matched()
{
    m_golden = "matched";
}

int Writer::ends(const char * reason, int exit_code, const std::string & detail)
{
    if (on()) {
        m_reason = reason;
        m_exit_code = exit_code;
        m_detail = detail;
        phase("teardown");
    }
    return exit_code;
}

void Writer::write_progress()
{
    write_line(m_file, 0, "{\"schema\":\"console-run-progress.v1\",\"run\":" + quoted(m_id, 64) +
                              ",\"pid\":" + std::to_string(process_id()) + ",\"entered\":" + std::to_string(m_entered) +
                              ",\"phase\":" + quoted(m_phase, 32) + ",\"test\":" + quoted(m_last_test, 200) + "}");
}

void Writer::write_terminal(const char * reason, const int * exit_code, const std::string & detail)
{
    if (m_terminal) {
        return;
    }
    m_terminal = true;
    const std::string code = exit_code != nullptr ? std::to_string(*exit_code) : "null";
    std::cout << "[TERMINAL] reason=" << reason << " exit=" << code << " entered=" << m_entered << " failed=" << m_failed
              << " golden=" << m_golden << " last=" << m_last_test << "\n";
    const bool output_taken = flush_output();
    // The limits keep the line inside kLineSize also when every character of the detail has to be escaped.
    write_line(m_file, 1, "{\"schema\":\"console-run-terminal.v1\",\"run\":" + quoted(m_id, 64) +
                              ",\"pid\":" + std::to_string(process_id()) + ",\"reason\":" + quoted(reason, 32) +
                              ",\"exitCode\":" + code + ",\"phase\":" + quoted(m_phase, 32) +
                              ",\"entered\":" + std::to_string(m_entered) + ",\"failed\":" + std::to_string(m_failed) +
                              ",\"golden\":" + quoted(m_golden, 16) + ",\"outputTaken\":" + (output_taken ? "true" : "false") +
                              ",\"firstFailed\":" + quoted(m_first_failed, 200) + ",\"detail\":" + quoted(detail, 160) + "}");
}

// std::exit() somewhere below main(), as find_repo_root() does when it refuses. The code is not known here; the parent has it.
void Writer::on_exit()
{
    if (g_active != nullptr) {
        g_active->write_terminal("exit_called", nullptr, std::string());
    }
}

void Writer::on_terminate()
{
    if (g_active != nullptr) {
        std::string what = "no exception";
        if (const std::exception_ptr error = std::current_exception()) {
            try {
                std::rethrow_exception(error);
            } catch (const std::exception & known) {
                what = known.what();
            } catch (...) {
                what = "not a std::exception";
            }
        }
        g_active->write_terminal("unexpected_exception", nullptr, what);
    }
    if (g_previous_terminate != nullptr) {
        g_previous_terminate();
    }
    std::abort();
}

} // namespace run_receipt
