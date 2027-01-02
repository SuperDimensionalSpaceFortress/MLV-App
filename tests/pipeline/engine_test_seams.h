/* LOOK-ASSIST-THUMBNAIL-SHUTDOWN-BOUNDED-WAIT-1: for pipeline_tests only. A *_with_prints.c file includes this and then one
 * engine source verbatim, so nothing in src/ is changed. Each print, each opened and closed file, each fread and each mutex
 * made and destroyed in that source goes to a function in test_look_assist_fixture_scene.cpp, which does the real call and
 * counts it while a row on that thread asks for it. Not seen: a directory listing (_findfirst, opendir) and memory, but for
 * what darkframe_with_prints.c adds. STDOUT_SILENT takes the prints out of the other engine sources; the app has them.
 * The system headers come first so that the renames below do not reach their declarations. */
#ifndef ENGINE_TEST_SEAMS_H
#define ENGINE_TEST_SEAMS_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>

int videoMlvPrintForTest(const char * format, ...);
int engineVPrintForTest(const char * format, va_list args);
FILE * engineOpenForTest(const char * path, const char * mode);
int engineCloseForTest(FILE * file);
size_t engineReadForTest(void * dst, size_t size, size_t count, FILE * file);
int engineMutexInitForTest(pthread_mutex_t * mutex, const pthread_mutexattr_t * attributes);
int engineMutexDestroyForTest(pthread_mutex_t * mutex);

#undef STDOUT_SILENT
#undef printf
#undef vprintf
#undef fopen
#undef fclose
#undef fread
#undef pthread_mutex_init
#undef pthread_mutex_destroy
#define printf videoMlvPrintForTest
#define vprintf engineVPrintForTest
#define fopen engineOpenForTest
#define fclose engineCloseForTest
#define fread engineReadForTest
#define pthread_mutex_init engineMutexInitForTest
#define pthread_mutex_destroy engineMutexDestroyForTest

#endif
