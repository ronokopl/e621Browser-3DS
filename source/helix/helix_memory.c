// helix_malloc/helix_free for the 3DS build (the upstream version is C++).
#include <stdlib.h>
#include "utils/helix_memory.h"
void *helix_malloc(int size) { return calloc(1, size); }
void helix_free(void *ptr) { free(ptr); }
