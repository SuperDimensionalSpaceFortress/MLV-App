/* src/mlv/llrawproc/darkframe.c for pipeline_tests: see engine_test_seams.h. Its open of the nested clip and its frees go to
 * test_look_assist_fixture_scene.cpp too, which looks at what that clip still holds when its teardown ends. */
#include "engine_test_seams.h"
void engineFreeForTest(void * memory);
#define free engineFreeForTest
#define openMlvClip engineOpenNestedClipForTest
#include "../../src/mlv/llrawproc/darkframe.c"
