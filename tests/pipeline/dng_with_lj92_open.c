/* src/dng/dng.c for pipeline_tests: its calls of lj92_open go to a function in test_look_assist_fixture_scene.cpp, which does
 * the real call unless a row on that thread asks for the decoder's own failure to get memory. */
#include <stdint.h>
#define lj92_open engineLj92OpenForTest
#include "../../src/dng/dng.c"
