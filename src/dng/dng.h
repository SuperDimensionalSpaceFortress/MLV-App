/*
 * Copyright (C) 2017 bouncyball
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the
 * Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 */

#ifndef _dng_h
#define _dng_h

#include <stdio.h>
#include <wchar.h>
#include <sys/types.h>
#include "../mlv/mlv_object.h"

#ifdef __cplusplus
extern "C" {
#endif

/* raw state definitions */
#define UNCOMPRESSED_RAW 0
#define COMPRESSED_RAW 1
#define UNCOMPRESSED_ORIG 2
#define COMPRESSED_ORIG 3

typedef struct
{
    int enabled;
    int black_level_enabled;
    int black_level;
    int white_level_enabled;
    int white_level;
    int baseline_exposure_enabled;
    int baseline_exposure_replace;  /* 1 = replace source BaselineExposure instead of adding to it */
    int32_t baseline_exposure[2];
    int as_shot_neutral_enabled;
    int32_t as_shot_neutral[6];
} dngExportOverrides_t;

/* dngObject struct consists of DNG header and image buffers and their sizes */
typedef struct
{
    double fps_float;               // User defined fps
    int32_t par[4];                 // User defined verical and horizontal stretch (AR)

    int raw_input_state;            // 0 - uncompressed, 1 - losless
    int raw_output_state;           // 0 - uncompressed, 1 - losless, 2 - pass uncompressed, 3 - pass losless

    size_t header_size;             // dng header size
    size_t image_size;              // raw image buffer size
    size_t image_capacity;          // allocated image buffer capacity in bytes
    size_t image_size_unpacked;     // bit unpacked working buffer size

    uint8_t * header_buf;           // pointer to header buffer
    uint16_t * image_buf;           // pointer to image buffer
    uint16_t * image_buf2;          // pointer to image buffer for temporary decompression
    uint16_t * image_buf_unpacked;  // pointer to bit packed image buffer
    dngExportOverrides_t overrides; // optional metadata defaults for export
    int defer_payload_compress;      // opt-in async writer compresses this payload
    int payload_compress_width;
    int payload_compress_height;
    uint32_t payload_compress_bpp;
    uint64_t payload_compress_input_bytes;

} dngObject_t;

typedef struct
{
    uint32_t frame_index;
    int raw_input_state;
    int raw_output_state;
    int compression_deferred;
    int compression_width;
    int compression_height;
    uint32_t compression_bpp;
    uint64_t compression_input_bytes;
    size_t header_size;
    size_t image_size;
    size_t image_capacity;
    uint8_t * header_buf;
    uint8_t * image_buf;
} dngFramePayload_t;

typedef struct dngPayloadWriter dngPayloadWriter_t;

/* routines to unpack, pack, decompress or compress raw data */
void dng_unpack_image_bits(uint16_t * input_buffer, uint16_t * output_buffer, int width, int height, uint32_t bpp);
void dng_pack_image_bits(uint16_t * input_buffer, uint16_t * output_buffer, int width, int height, uint32_t bpp, int big_endian);
int dng_compress_image(uint16_t * output_buffer, size_t output_buffer_capacity, uint16_t * input_buffer, size_t * output_buffer_size, int width, int height, uint32_t bpp);
int dng_lj92_output_capacity(int width, int height, size_t * output_capacity);
/* The analysis budget of this thread ended the work (mlv/analysis_io.h): no error of the file.
 * Returned by dng_decompress_image and by the functions of dng_reader.h. Work that failed by itself keeps its own code: these
 * functions also return 0, 1 and the LJ92_ERRORS of liblj92/lj92.h (0 to -5), so the value has to stay outside all of them. */
#define DNG_STOPPED (-100)
int dng_decompress_image(uint16_t * output_buffer, size_t output_buffer_capacity, uint16_t * input_buffer, size_t input_buffer_size, int width, int height, uint32_t bpp);

/* routines to initialize, save and free DNG exporting struct */
dngObject_t * initDngObject(mlvObject_t * mlv_data, int raw_state, double fps, int32_t par[4]);
void setDngExportOverrides(dngObject_t * dng_data, const dngExportOverrides_t * overrides);
dngFramePayload_t * buildDngFramePayload(mlvObject_t * mlv_data, dngObject_t * dng_data, uint32_t frame_index, const char *props_filename);
int writeDngFramePayload(dngFramePayload_t * payload, const char * dng_filename);
void freeDngFramePayload(dngFramePayload_t * payload);
dngPayloadWriter_t * createDngPayloadWriter(void);
int finishDngPayloadWriter(dngPayloadWriter_t * writer);
/* sol r7b A5: finishDngPayloadWriter, and *committed (when not NULL) is the number of queued frames that were
 * written and committed under their final name. A frame is counted exported only once it is committed. */
int finishDngPayloadWriterCounted(dngPayloadWriter_t * writer, size_t * committed);
int saveDngFrameViaAsyncPayloadWriter(dngPayloadWriter_t * writer, mlvObject_t * mlv_data, dngObject_t * dng_data, uint32_t frame_index, char * dng_filename, const char *props_filename);
int saveDngFrameViaPayload(mlvObject_t * mlv_data, dngObject_t * dng_data, uint32_t frame_index, char * dng_filename, const char *props_filename);
int saveDngFrame(mlvObject_t * mlv_data, dngObject_t * dng_data, uint32_t frame_index, char * dng_filename, const char *props_filename);

/* IN-APP-BATCH-PROCESSING-1 (sol r3 A1, r4b A5): every DNG is written to its own partial file,
 * <dng_filename>.<pid>-<n>.partial, created exclusively (never an existing file, never another writer's), and
 * moved over dng_filename by dngCommitPartial once it is complete and closed. dngOpenPartial returns NULL
 * when no partial file can be created; *partial_filename is malloc'd and freed by dngCommitPartial, which
 * returns 0 on success and deletes the partial file on failure (or when write_failed is not 0). */
FILE * dngOpenPartial(const char * dng_filename, char ** partial_filename);
/* sol r6 A3: the partial file name for one (pid, n), written into out (dngPartialFilenameBytes(dng_filename)
 * bytes is always enough). Returns 0 on success. */
size_t dngPartialFilenameBytes(const char * dng_filename);
int dngPartialFilenameFor(const char * dng_filename, unsigned long pid, unsigned long n, char * out, size_t out_bytes);
/* INAPP-BATCH-SPLIT-B-RUNNER-1 (r8b A5): dngPartialFilenameFor with the path separators given: the leaf starts after
 * the last character of `separators`. dngPartialFilenameFor passes "/\\" on Windows and "/" elsewhere, where a
 * backslash is an ordinary file-name byte. */
int dngPartialFilenameForRules(const char * dng_filename, unsigned long pid, unsigned long n, const char * separators,
                               char * out, size_t out_bytes);
/* INAPP-BATCH-SPLIT-B-RUNNER-1 F3: the \\?\ form of an absolute Windows path, as dngOpenPartial and dngCommitPartial
 * address the partial and the final on Windows ("\\?\" + a drive path, "\\?\UNC\server\share\..." for
 * "\\server\share\...", a \\?\ or \\.\ path unchanged). Returns 0, or 1 when out_chars is too small. */
int dngLongPathFromFullPathW(const wchar_t * full_path, wchar_t * out, size_t out_chars);
/* adversary b8c1326a A1: 1 when the process `pid` (a partial's .<pid>-<n>.partial token) may still be writing: this
 * process, a running process, or one that cannot be queried. 0 only for a pid known not to be running. */
int dngPartialWriterIsAlive(unsigned long pid);
/* adversary 86382f40 A3: the two answers dngPartialWriterIsAlive reads, as pure rules any host can test. Windows:
 * `opened` is whether OpenProcess gave a handle, `open_error` its GetLastError, `wait_result` WaitForSingleObject(h, 0).
 * Only ERROR_INVALID_PARAMETER (87, no such process) or a signalled handle (WAIT_OBJECT_0, it exited) is dead; any
 * other failure (ERROR_NO_SYSTEM_RESOURCES, WAIT_FAILED, ...) cannot see the writer and counts as alive. POSIX:
 * `kill_rc` and `kill_errno` of kill(pid, 0); only ESRCH (no such process) is dead. */
int dngPartialWriterAliveFromWin32Query(int opened, unsigned long open_error, unsigned long wait_result);
int dngPartialWriterAliveFromKill(int kill_rc, int kill_errno);
/* r7 (adversary c5d51302 A1/A2, supersedes 6689da93 A2's mode/group copy): a commit over an EXISTING final copies the
 * finished bytes into the final's own file, so it keeps its owner, group, mode and ACL; a new final is published by
 * moving the partial over the name. Every failure fails the frame (non-zero) and deletes the partial.
 * DNG-PUBLISH-RACE-HARDEN-1 r3 (adversary b8af20ff A2): one exception: a new final published by link() whose partial
 * name cannot then be removed (checked and retried) fails the frame, and the partial's name is left (it still names the
 * published final); r11: with DNG_COMMIT_PARTIAL_LEFT (r3 to r10: 1). r4: the partial's name is also left when another
 * process has taken it, and with DNG_COMMIT_PARTIAL_LEFT (below). A frame is only reported published when the final is
 * shown to be this file. r11 (Grok G11): DNG_COMMIT_TOKEN_FINAL_REMOVED and DNG_COMMIT_TOKEN_FINAL_LEFT (below). */
int dngCommitPartial(FILE * dngf, char * partial_filename, const char * dng_filename, int write_failed);
/* INAPP-BATCH-SPLIT-B-RUNNER-1 r8 (adversary dea6e562 A2): dngCommitPartial's typed refusal of an existing final that
 * has more than one name (a hard link): writing into its file would write under the other name too, so nothing is
 * written, the final and every other name keep their bytes, and the partial is deleted (errno EMLINK).
 * DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A3): also returned when a second name was added to the final's file
 * after the check right before its truncation (a gap no check can close); then the final's name is absent (nothing is
 * published, --resume exports the frame again) and the other name holds the complete new frame. */
#define DNG_COMMIT_FINAL_HAS_LINKS 2
/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): dngCommitPartial's typed refusal where the file system has neither
 * hard links nor an atomic no-replace rename, so a final could only be published by a rename that would replace a final
 * another writer published meanwhile. Nothing is published, the partial is deleted, errno ENOTSUP. When this happens
 * while an untouched existing final is put back, that final keeps its old bytes under this writer's tokened partial
 * name (never clobbered); a final this writer cannot open for writing is refused before it is moved (return 1). */
#define DNG_COMMIT_NO_ATOMIC_PUBLISH 3
/* DNG-PUBLISH-RACE-HARDEN-1 r4 (sol B3, adversary 2d3ca47a A3, 8b16bb02 A4): dngCommitPartial's typed failure that says
 * the partial file is left under its own name. Either its identity could not be read, so nothing is published and the
 * name is never removed blind (it may be another process's file by then), or the frame was written into an existing
 * final but the partial could not be removed afterwards. Errno EIO. r11 (Grok G11 sibling): also a new final published
 * by link() whose partial name could not be removed afterwards; the final holds the whole frame. */
#define DNG_COMMIT_PARTIAL_LEFT 4
/* DNG-PUBLISH-RACE-HARDEN-1 r11 (Grok G11): dngCommitPartial's typed failures for a new final published with the
 * per-writer token (POSIX, times not proven: dngPublishedFinalProofOutcome below) whose token could not be cut off
 * again, so the file under the final's name was (or, after a read-back that could not prove it, may have been) the
 * frame followed by 16 token bytes. Errno EIO for both; the frame and the run fail.
 * DNG_COMMIT_TOKEN_FINAL_REMOVED: the final's name was then removed while it named this file, so this file is not under
 * it (nothing is, unless another writer published its own final meanwhile); --resume exports the frame again. The
 * partial's name is left only where its own removal failed too, holding the same tokened bytes; --resume clears it.
 * DNG_COMMIT_TOKEN_FINAL_LEFT: the final's name could not be shown free of this tokened file; it may still hold the frame
 * followed by the 16 token bytes (the size is the frame's plus 16), and this code is the flag that says so. Only a
 * volume that refuses both the truncate and the removal of that one file leads here, or (r12, adversary 6f85d955 A1) a
 * flock that was granted for the partial before the token was written and is refused (or busy past its 3 s bound,
 * adversary f792e342 A2) afterwards: the token cut, the removal of a tokened final and the in-place rewrite of an
 * existing final run only under an exclusive flock of the file, so that none of them can cut or delete another writer's
 * in-place re-export of the same final; without one the tokened final is left as it is and flagged here. A volume that
 * grants no flock at all gets no token (dngPublishedFinalProofOutcome), and a re-export into an existing final there
 * leaves it untouched and fails the frame (1). --resume does NOT export it again
 * (it takes every file under a final's name as complete), so this failure is the signal (adversary 4a99a657 A2,
 * distinguished: a re-export would need the same truncate). Windows never returns either. */
#define DNG_COMMIT_TOKEN_FINAL_REMOVED 5
#define DNG_COMMIT_TOKEN_FINAL_LEFT 6
/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): the pure rule for publishing without a hard link, any host.
 * `noreplace_rc` and `noreplace_errno` are the atomic no-replace rename's answer (Linux renameat2 RENAME_NOREPLACE,
 * macOS renamex_np/renameatx_np RENAME_EXCL), `primitive_compiled` whether this build has one. Returns 0 published,
 * 1 the target exists, 2 another failure, 3 no atomic no-replace rename (none compiled, ENOSYS, EINVAL, ENOTSUP,
 * EOPNOTSUPP). */
int dngNoLinkPublishOutcome(int noreplace_rc, int noreplace_errno, int primitive_compiled);
/* DNG-PUBLISH-RACE-HARDEN-1 r5 (opus key3 B1): the pure rule for a POSIX final that was just published by link() or by a
 * no-replace rename, any host: 0 it is this writer's file, 2 it is not shown to be. Every argument is 1 yes, 0 no, -1
 * unknown: `number_same` the final has the held file's number, `bytes_same` its bytes equal the held file's,
 * `attrs_same` its link count, size, mode, owner and modification time equal the held file's (r7; r5 asked whether the
 * held file's link count rose), `source_same` the partial's name still has the held file's number (-1 after a rename,
 * which takes that name away). Some drives (sshfs, SMB with noserverino) give two names of one file two numbers, so a
 * different number alone never fails. r7 (adversary 2c37cbc5 A1): nor do equal bytes alone prove this file, since
 * another writer's frame has the same bytes: with a different number, only equal bytes AND equal attributes AND a
 * partial name not shown to be another file's are this file; unreadable bytes are never proof. r9 (HUB RULING
 * 2026-12-04T18:14:28Z, G5): the times in `attrs_same` are the modification AND change times, to the nanosecond where
 * the build reads them (dngFileTimesSame), so a file another process writes with this writer's bytes in the same second
 * is no longer taken for this file, after the link or after a no-replace rename (where `source_same` is -1). What
 * stays: a file another process makes equal in every one of these (bytes, link count, size, mode, owner, both times to
 * the volume's resolution) and puts under the partial's or the final's name in that moment, on a drive that numbers
 * each name or has no hard links; on a volume that keeps times coarsely (FAT: 2 s modification time; Linux vfat keeps the
 * change time as the creation time, 10 ms) that is a window of that size, not of a second. r10 (Grok G8): that window is
 * closed for a new final: where the held file's times are not proven for its volume (r12: no volume's are), the commit
 * writes a per-writer token into the partial and only a final that ends in it is this file
 * (dngPublishedFinalProofOutcome); the put-back of a final kept aside writes none and proves nothing but the number. */
int dngPublishedFinalOutcome(int number_same, int bytes_same, int attrs_same, int source_same);
/* DNG-PUBLISH-RACE-HARDEN-1 r9 (HUB RULING 2026-12-04T18:14:28Z, G5): the time part of `attrs_same` above, any host.
 * a_* are the held file's modification and change times (seconds and nanoseconds), b_* the final's; `nsec_known` is 1
 * when this build reads the nanoseconds (POSIX 2008 st_mtim/st_ctim, macOS st_mtimespec/st_ctimespec), 0 when only
 * seconds are known. Returns 1 when the times are equal, 0 when not. */
int dngFileTimesSame(long long a_mtime_sec, long long a_mtime_nsec, long long a_ctime_sec, long long a_ctime_nsec,
                     long long b_mtime_sec, long long b_mtime_nsec, long long b_ctime_sec, long long b_ctime_nsec,
                     int nsec_known);
/* DNG-PUBLISH-RACE-HARDEN-1 r10 (Grok G8): dngPublishedFinalOutcome with the per-writer proof, any host. Where the held
 * file's times are not proven, the POSIX publication writes a random token at the end of the
 * partial before the link or the no-replace rename, checks it on the final name, then truncates it off. `times_proven` is
 * that answer (r12, adversary f792e342 A1: the POSIX publication always passes 0. The r10 rule dngFileTimesProven, times
 * proven where neither nanosecond value is a whole millisecond, is removed: Linux stamps inode times from its coarse
 * clock, one value per tick of 1 to 10 ms with arbitrary nanoseconds, so two files written in one tick read equal times
 * that rule called proven, on any volume. The token is now written wherever the partial can be locked, and a volume
 * without flock proves a final by the held file's number only), `token_same` 1 the final ends in this writer's token, 0 it does not, -1 no token was written or it cannot
 * be read. A final without the token is never this file; with unproven times only one with the token (or the held file's
 * number) is. Otherwise as dngPublishedFinalOutcome. Returns 0 this writer's file, 2 not shown to be.
 * r11 (Grok G11): what a reader sees meanwhile. On such a volume the published final carries the token at its end from
 * the link or rename until the truncate right after the read-back of its name (one open, one fstat and one 16-byte read
 * later), so a scanner, sync client or player that opens the final in that moment reads the frame followed by 16 random
 * bytes. That is accepted because a DNG reader locates every IFD and strip by the offsets in its header, so trailing
 * bytes past the last strip are never read as image data (a byte-exact checksum taken in that moment differs, and is
 * the residual); and the alternative (no token) let another process's same-bytes file be reported as this writer's
 * frame (G8). A token that cannot be cut off is never
 * reported published: dngCommitPartial removes that final or flags it (DNG_COMMIT_TOKEN_FINAL_REMOVED / _LEFT). */
int dngPublishedFinalProofOutcome(int number_same, int bytes_same, int attrs_same, int source_same, int times_proven,
                                  int token_same);
/* DNG-PUBLISH-RACE-HARDEN-1 r16 (adversary 9b682a88 A2), any host: the waits of a retry loop that keeps a total budget
 * on a monotonic clock (the POSIX flock wait: 10 ms steps, 3 s; the Windows removal backoff: 2 ... 100 ms, 226 ms).
 * dngRetryWaitNs: the wait before the next try when `elapsed_ns` of the budget are spent: `step_ns` (at least 1), cut to
 * what is left, or -1 when nothing is left (no further try).
 * dngRetryWait: one such wait, measured from `started_ns` on `now_ns`; `*slept_ns` (0 before the first) adds up the
 * sleeps asked for and counts as the time spent whenever the clock reads less, so a clock that stands still or cannot be
 * read still ends the loop once the sleeps reach the budget. Sleeps on `sleep_ns` and returns 0, or -1 without sleeping.
 * dngRetryWithinBudget: tries `try_once` (1 done, 0 busy: again, -1 refused for good) until it answers 1 (returns 1),
 * -1 (returns 0), or the budget is spent (returns 0). Bound: no try starts later than the budget plus one late wake-up,
 * and the loop returns within the budget plus one try plus one late wake-up.
 * The budget bounds the WAITING, not the last try: every wait is followed by a try, the last wait included (a wait with
 * no try after it would be wasted time), so the last try starts as the budget runs out (on an exact clock at the budget
 * itself, as the r9 removal backoff's eighth try did at 226 ms), and after it no wait and no try start. */
long long dngRetryWaitNs(long long elapsed_ns, long long step_ns, long long budget_ns);
int dngRetryWait(long long started_ns, long long * slept_ns, long long step_ns, long long budget_ns,
                 long long (*now_ns)(void * ctx), void (*sleep_ns)(void * ctx, long long ns), void * ctx);
int dngRetryWithinBudget(int (*try_once)(void * ctx), long long step_ns, long long budget_ns,
                         long long (*now_ns)(void * ctx), void (*sleep_ns)(void * ctx, long long ns), void * ctx);
/* INAPP-BATCH-SPLIT-B-RUNNER-1 r7 (adversary c5d51302 A2), test-only: makes the next commits over an EXISTING final fail
 * at one step, so the fail-closed path can be shown on any host. 0 = off, 1 = opening the existing final fails,
 * 2 = a write into the existing final fails.
 * DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1/A3): 3 = the link count read right before the truncation is 2,
 * 4 = the link count read after the last write is 2, 5 = every no-clobber publication (a new final, or an untouched
 * final put back) answers that no atomic no-replace rename exists, 6 = the truncation takes effect and then reports
 * failure, 7 = the truncation reports failure without taking effect.
 * r1 (adversary 550fbb1f A1/A2), with a real second name supplied by the test's hook (below): 8 = the aside gets the
 * final's own name back after the write, 9 = the aside gets the name `<final>.seam-link` after the truncation and the
 * first write then fails, 10 = the truncation takes effect, reports failure, and the read after it sees a second name.
 * r1 (adversary 2a283ffb A2/A3): 11 = the first write fails, and the aside gets the final's name back after the names
 * are read, 12 = as 8, and the final's name then cannot be taken off the written file.
 * r2 (adversary d7fb14c2 A1/A2): 13 = as 11, and right after the aside name is removed another writer creates a new
 * file under that freed name (the hook is called with existing NULL). 14 = as 11, then another writer publishes its own
 * final under the final's name after the take-away found this file there, and creates a file under the aside name once
 * that final is put back (adversary 5d26a69f A1).
 * r3 (adversary b8af20ff A1/A2): 15 = as 11, and while the take-away holds the damaged file under the freed aside name,
 * before removing it, the aside gets the final's name back. 16 = as 11, and every checked removal of a name of the file
 * (the aside after a failed rewrite, a partial's name after a link() publication, the commit's partial cleanup) fails
 * without effect (EIO). r3 (adversary 7c02dc03 A1/A2): 17 = the first write fails, and before the cleanup removes the
 * aside another process puts its own file under that name; 18 = a new final is published by link(), and before the
 * partial's name is removed another process puts its own file under that name. At both the hook is called with
 * existing == new_name: it moves the writer's file away from that name and creates a new file under it.
 * r4 (sol, fable, opus on 2d3ca47a; adversary A2, A3), the same hook form: 19 = another process takes the closed
 * partial's name before the publication, 20 = the same right before the link or move, after every check of the name
 * (Windows: the move is by handle and still publishes this writer's file), 21 = the partial's identity cannot be read,
 * and when the write failed another process then takes its name, 22 = another process takes the aside name before it is
 * renamed over the final, 23 = another writer publishes its final first and another process then takes the closed
 * partial's name, 24 = another process takes the aside name right after the final was moved there. 25 = every checked
 * removal of a name of the file fails without effect (as 16, with no write failure).
 * r5 (opus key3 B1, fable B1 on 83a8c497): 26 = POSIX, a final published by link() reports a file number of its own (sshfs,
 * SMB noserverino), 27 = as 26 with the file swap of 20, 28 = the existing final's file number changes when its file is
 * emptied and written (a FAT driver that makes the number out of the start cluster).
 * r6: 29 = as 11, and the take-away's own move of the final's name onto the aside changes the file's number (a FAT or
 * exFAT volume that makes the number out of the directory slot). 30 = the first write fails, the aside is linked back to
 * the final's name before the names are counted again (the count is 2), and the final's name reports a number of its
 * own during the take-away (a drive that numbers each name, as sshfs or SMB noserverino).
 * Stages 29 and 30 are r6.
 * r7 (adversary 2c37cbc5 A1, A3): 31 = as 27, and the file another process puts under the partial's name has the
 * writer's own bytes (the test hook writes them). 32 = every checked removal of a name of the file calls the hook right
 * after the name was shown to be this file and before it is removed (existing == new_name, as 17 and 18).
 * r7 (A4): at 20 and 27 the final's name is left on the other file (never removed).
 * r9 (HUB RULING 2026-12-04T18:14:28Z, Windows only): 33 = as 11, and every checked removal of a name finds no
 * FileDispositionInfoEx (class 21, as on a FAT volume), so the older FileDispositionInfo is taken (G6). 34 = before
 * every checked removal of a name another process holds that name open without delete sharing for a moment (a scanner
 * or sync client; the hook is called with new_name NULL) (G7). 35 = as 33 with no write failure. 36 = as 35, and the
 * name cannot be moved out of the folder before the older call either, so it stays "delete pending" while another
 * handle is open (adversary bfd76849 A1).
 * r11 (Grok G11/G12, POSIX only): 37 = the held file's volume keeps coarse times (vfat or exFAT read by a Linux build):
 * a new final is published with the per-writer token (r12: as on every volume that grants flock), and the attribute compare reads
 * both files' times as one FAT step. 38 = as 37, the volume has no hard links (link() answers EPERM, so the no-replace
 * rename publishes), and right before it another process puts its own file under the partial's name (the hook form of
 * 20, with the bytes the test gives it). 39 = as 37, and the token cannot be cut off again (the truncate fails without
 * effect). 40 = as 39, and every checked removal of a name of the file fails without effect (as 25).
 * r11 (adversary 4a99a657 A1): 41 = as 37 with no hard links (as 38, without the swap), and right after the read-back
 * proves the renamed final, before the token is cut off, another writer re-exports that final in place (the hook is
 * called with new_name NULL; on POSIX it rewrites `existing` with the bytes the test gives it). r11 (A3): 42 = as 37
 * with no hard links, the renamed final reports a number of its own (as 26), every read-back open of a name fails
 * (EIO), so the renamed final cannot be proven, and the token
 * cannot be cut off (as 39).
 * r12 (adversary 6f85d955 A1): 43 = as 37, and the volume grants no flock (EOPNOTSUPP). 44 = as 37 (hard links), the
 * token cannot be cut off (as 39), and right before the tokened final's name is removed another writer re-exports that
 * final in place (as 41).
 * r13 (adversary 433136df A1, POSIX only): 45 = a checked removal of a name: after the pin is shown to be this file and
 * right before the name is moved onto the writer's private name, another process moves this file away and puts its own
 * file under the name (the hook form of 32). 46 = as 45, and the system has no atomic no-replace rename (the private
 * name is reserved O_EXCL and the rename replaces only that reservation). */
void dngSetReplaceFailureForTesting(int stage);
/* DNG-PUBLISH-RACE-HARDEN-1 r2, test-only: at stages 8, 9, 11 to 24, 27, 29 to 34, 38, 41, 44, 45 and 46 above the commit calls this hook with the
 * aside's path and the extra name, in the moment another process could add that name to the file (existing NULL: in the
 * moment another writer could create a new file named new_name). The writer itself never adds a name: the test's hook
 * does (in test code, which the product build never compiles). NULL (the default) = nothing is added, so the stage then
 * behaves as if no process acted. */
typedef void (*dngReplaceAddNameHook_t)(const char * existing, const char * new_name);
void dngSetReplaceAddNameHookForTesting(dngReplaceAddNameHook_t hook);
void freeDngObject(dngObject_t * dng_data);
void resetDngExportProfilerForTesting(void);

/* Test-only: how the async writer's debug hold (MLVAPP_CDNG_EXPORT_ASYNC_WRITER_DEBUG_HOLD_UNTIL_FULL_MS,
 * profiler-gated) ended. dngPayloadWriterDebugWaitHoldResult waits up to wait_ms for a PENDING hold
 * to end and returns its outcome (PENDING if wait_ms ran out, OFF if the hold is not armed). It waits
 * on the producer condition, so call it from the producer thread, before finishDngPayloadWriter. */
#define DNG_PAYLOAD_WRITER_DEBUG_HOLD_OFF 0
#define DNG_PAYLOAD_WRITER_DEBUG_HOLD_PENDING 1
#define DNG_PAYLOAD_WRITER_DEBUG_HOLD_FILLED 2
#define DNG_PAYLOAD_WRITER_DEBUG_HOLD_STOPPED 3
#define DNG_PAYLOAD_WRITER_DEBUG_HOLD_TIMED_OUT 4
int dngPayloadWriterDebugWaitHoldResult(dngPayloadWriter_t * writer, unsigned wait_ms);

#ifdef __cplusplus
}
#endif

#endif
