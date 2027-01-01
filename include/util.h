#ifndef UTIL_H
#define UTIL_H

#include <stdio.h>

#define ARR_LEN(x)      (sizeof (x) / sizeof (x)[0])

const char *base_path(const char *path);
#endif
