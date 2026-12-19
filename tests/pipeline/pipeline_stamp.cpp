#define MLV_STR_HELPER(x) #x
#define MLV_STR(x) MLV_STR_HELPER(x)

#ifndef MLVAPP_BUILD_SHA
#  define MLVAPP_BUILD_SHA unknown
#endif
#ifndef MLVAPP_BUILD_DIRTY
#  define MLVAPP_BUILD_DIRTY 0
#endif

#if defined(__GNUC__) || defined(__clang__)
__attribute__((used))
#endif
extern const char kMlvAppBuildStamp[] =
    "MLVAPP_BUILDSTAMP_v1|sha=" MLV_STR(MLVAPP_BUILD_SHA) "|dirty=" MLV_STR(MLVAPP_BUILD_DIRTY);
