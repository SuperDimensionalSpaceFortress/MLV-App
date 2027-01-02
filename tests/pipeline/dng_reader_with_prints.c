/* src/dng/dng_reader.c for pipeline_tests: see engine_test_seams.h. A row can also let the listing of a folder break off. */
#include "engine_test_seams.h"
#include <errno.h>
int engineListingFailsForTest(void);
#if defined(_WIN32)
#include <io.h>
static int findNextForTest(intptr_t listing, struct _finddata_t * entry)
{
    if(engineListingFailsForTest()) { errno = EINVAL; return -1; }
    return _findnext(listing, entry);
}
#undef _findnext
#define _findnext findNextForTest
#else
#include <dirent.h>
static struct dirent * readDirForTest(DIR * listing)
{
    if(engineListingFailsForTest()) { errno = EIO; return NULL; }
    return readdir(listing);
}
#undef readdir
#define readdir readDirForTest
#endif
#include "../../src/dng/dng_reader.c"
