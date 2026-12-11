/* Merge stderr into the captured stdout before the child writes to either. */
#ifdef _WIN32
#include <io.h>
int merge_streams(void) { return _dup2(1, 2); }
#else
#include <unistd.h>
int merge_streams(void) { return dup2(1, 2); }
#endif
