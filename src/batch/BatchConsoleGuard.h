#ifndef BATCHCONSOLEGUARD_H
#define BATCHCONSOLEGUARD_H

/* BATCH-LOGGER-STDERR-READER-GONE-1: a batch export outlives its console readers.
 *
 * When stdout or stderr of a batch run is a pipe, its last reader can close (POSIX: SIGPIPE ends the process at the next
 * write) or stay open and not read (the next write waits for ever, with whatever lock the writing thread holds). Every
 * writer of the process shares the descriptor: BatchLogger, Qt's message handler, printf and fprintf(stderr) in the engine.
 * So the repair sits under the descriptor, not at the call sites:
 *
 *   any writer -> descriptor 1 or 2 -> private local pipe -> drainer thread -> bounded FIFO -> writer thread -> the reader
 *
 * The drainer never touches the reader's pipe, so a write to descriptor 1 or 2 always ends. Only the writer thread touches
 * it; that thread alone has SIGPIPE blocked. No signal disposition, no other thread's mask and no flag of the inherited
 * pipe is changed. Files, terminals and the null device are left exactly as they are.
 *
 * One exception, macOS only: there a write to a pipe without a reader signals the process, not the writing thread, so the
 * thread's mask does not help. The reader's pipe gets F_SETNOSIGPIPE and keeps it: the flag belongs to everyone who
 * inherited the pipe, and another batch run may still be writing to it when this one ends.
 *
 * A stream that cannot be delivered is retired once: no further write to its reader is started, the process goes on, and
 * takeTraces() gives one line that says so. A write that was already decided on is given up too. On Windows that has a limit:
 * nothing makes the decision and WriteFile one step, so when a reader that took nothing comes back just then, one last write
 * (one line, or 4096 bytes of a longer one) can still reach it. It is never more than that one. unconfirmed_bytes counts the
 * bytes of a write that was under way when its stream was given up and that never said what the reader took. A write that
 * Windows cancels never does: it reports no bytes, also when the reader had taken some.
 *
 * A line reaches the reader whole, but not always in one write: the drainer can read its start before the rest was written.
 * Another process that writes to the same pipe can then get its own text in between.
 *
 * When the local pipe or a thread cannot be made, the stream goes to the null device and is retired the same way, stdout too:
 * the run is worth more than its console. When it is memory that runs out while a stream is set up, its record can be missing.
 * Used by BatchLogger only; no Qt here, so the unit also builds alone. */

#include <cstddef>
#include <string>
#include <vector>

namespace batch_console_guard {

/* Bytes kept for a reader that is behind. A healthy reader never comes near it. */
constexpr std::size_t kFifoBytes = 262144;
/* How long the drainer may wait for room in a full FIFO without the reader taking kRoomRefillBytes. After that the stream
 * is retired. So a slow reader that goes on reading only slows the writers down, as it always did, and one that takes a
 * byte now and then cannot hold the export's threads. */
constexpr int kRoomWaitMs = 250;
constexpr std::size_t kRoomRefillBytes = 16384;
/* All waiting at the end of the run, both streams and every settle() together. kMarkerMs of it are kept for the drainers to say
 * that they have seen everything; one settle() may use four fifths of the rest for the readers, so a healthy reader still gets
 * what is written after a stuck one used its share, and the last one all of it. */
constexpr int kFinalDrainMs = 500;
constexpr int kMarkerMs = 50;
/* Extra wait, per stream, for a writer thread that was told to give up a blocked write. On Windows it can be twice this, about
 * 200 ms: once until the thread says that it is done or is ended from here, and once until the system says that it is gone. */
constexpr int kWriterAbortMs = 100;

enum class Stream { Stdout, Stderr };

/* Puts the local pipe under stdout and stderr where they are pipes (one shared pipe when both are the same one, so their
 * order is kept). Call before the first output and before threads start. A second call without uninstall() does nothing. */
void install();
bool installed();

/* Linux, before any library is initialised (main.cpp): a shared library can write before main() runs, Qt Multimedia does when a
 * sound library is missing. Puts a file in memory under stdout and stderr where they are pipes (one for both when they are the
 * same pipe), which takes any amount without a reader, and install() passes on what is in it. Where no such file can be made
 * the stream goes to the null device, and install() retires it as a failed setup. System calls only: no C++ library, no
 * threads. */
void holdEarlyOutput();

/* Flushes stdio and waits, within kFinalDrainMs for the whole run, until the readers have what was written. A stream that
 * is not through by then is retired (backpressure). Always returns. `last`: what was written is the last that matters, so it
 * may use all the time that is left. */
void settle( bool last = false );

/* True when a write to the stream cannot wait for a reader: the stream is guarded and was not retired, or it is a file on a disk.
 * A terminal is neither: nobody guards it, and a write to it waits when it is not read. */
bool neverWaits( Stream stream );

struct Trace
{
    Stream stream;
    std::string line; /* ends with a newline; ASCII, no path and no user text */
};
/* The record of every stream that failed and was not reported yet: each stream once per run. */
std::vector<Trace> takeTraces();

/* settle(), then no more writes to the readers. Descriptors 1 and 2 stay on the local pipe and stay drained, so output
 * from static destructors can neither block nor raise SIGPIPE. For the end of the process. */
void finish();

/* finish(), then descriptors 1 and 2 are the original ones again and both threads are gone. For a second run in one
 * process. Write nothing to a copy of the guarded descriptors afterwards. */
void uninstall();

/* True for a file on a disk, the only kind that keeps what is written to it: not a pipe, a terminal or the null device. */
bool isRegularFile( int fd );

/* Keeps a descriptor this process made for itself out of its child processes. */
void makePrivate( int fd );

/* Test seams. */
struct Stats
{
    unsigned long long attempts = 0;  /* writes to the reader that were started */
    unsigned long long delivered = 0; /* bytes the reader's pipe took */
    bool writerAbandoned = false;     /* the writer thread did not end within its bound */
};
Stats statsForTest( Stream stream );
/* Replaces the write to the reader. Returns the bytes taken, 0 for "no room now", -1 reader gone, -2 another error, or
 * kWriteCancelled: it was given up, and nobody knows what was taken. */
constexpr long kWriteCancelled = -3;
typedef long ( *DestinationWriteFn )( Stream stream, const char *data, std::size_t size );
void setDestinationWriteForTest( DestinationWriteFn fn );
void failSetupForTest( bool fail );

} // namespace batch_console_guard

#endif // BATCHCONSOLEGUARD_H
