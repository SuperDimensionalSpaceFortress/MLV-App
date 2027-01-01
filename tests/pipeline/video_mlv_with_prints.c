/* LOOK-ASSIST-THUMBNAIL-SHUTDOWN-BOUNDED-WAIT-1: src/mlv/video_mlv.c for pipeline_tests only, compiled verbatim with the
 * prints that STDOUT_SILENT takes out (the app has them). Each printf goes to videoMlvPrintForTest
 * (test_look_assist_fixture_scene.cpp), which drops the line unless a row on that thread collects them. Nothing in src/ is
 * changed for this; stdio.h comes first so that the rename below does not reach its declaration. */
#include <stdio.h>
int videoMlvPrintForTest(const char * format, ...);
#undef STDOUT_SILENT
#define printf videoMlvPrintForTest
#include "../../src/mlv/video_mlv.c"
