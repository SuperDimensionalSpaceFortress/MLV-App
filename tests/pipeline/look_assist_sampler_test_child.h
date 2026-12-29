#ifndef LOOK_ASSIST_SAMPLER_TEST_CHILD_H
#define LOOK_ASSIST_SAMPLER_TEST_CHILD_H

/* PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: test_look_assist_sampler_process.cpp starts this test executable as the sampler
 * child. main() asks here before it creates an application: the exit code when this process is such a child, else -1. */
int lookAssistSamplerTestChild(int argc, char **argv);

#endif // LOOK_ASSIST_SAMPLER_TEST_CHILD_H
