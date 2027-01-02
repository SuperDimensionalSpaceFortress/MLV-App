#ifndef BATCH_CONSOLE_TEST_CHILD_H
#define BATCH_CONSOLE_TEST_CHILD_H

#include <QString>

/* BATCH-LOGGER-STDERR-READER-GONE-1: test_batch_console_guard.cpp starts this test executable as a batch process whose
 * console reader is gone or stuck. main() asks here first: the exit code when this process is such a child, else -1. */
int batchConsoleTestChild(int argc, char **argv);

/* test_batch_runner_cli.cpp: one rendered export of its generated clip (48x40, 3 frames) into folder/out, with its own
 * encoder stand-in. One diagnostic line goes to stderr before the first frame, as engine code writes it. failedCall: the
 * 1-based AMaZE call that fails, 0 for none, -1 for an interrupt (SIGINT) before the first frame. An empty log path is a run without --log. Returns the batch exit code. */
int batchConsoleExport(const QString &folder, const QString &logPath, int failedCall, bool progressJson);

#endif // BATCH_CONSOLE_TEST_CHILD_H
