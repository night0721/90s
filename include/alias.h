#ifndef ALIAS_H
#define ALIAS_H

#include <stdbool.h>

void set_alias(const char *name, const char *value);
bool is_alias(const char *name);
char *expand_segment(const char *segment);

#endif
