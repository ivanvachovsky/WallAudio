#pragma once
#undef malloc
#undef calloc
#include <stdlib.h>
#include <stddef.h>
void *ww_ext_malloc(size_t n);
void *ww_ext_calloc(size_t a, size_t b);
#define malloc ww_ext_malloc
#define calloc ww_ext_calloc
