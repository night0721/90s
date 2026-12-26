#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alias.h"

typedef struct {
	char *name;
	char *value;
} alias_t;

static alias_t *aliases = NULL;
static int alias_count = 0;
static int alias_capacity = 0;

void set_alias(const char *name, const char *value)
{
	int i;

	for (i = 0; i < alias_count; i++) {
		if (strcmp(aliases[i].name, name) == 0) {
			free(aliases[i].value);
			aliases[i].value = strdup(value);
			return;
		}
	}
	if (alias_count >= alias_capacity) {
		alias_capacity += 10;
		aliases = realloc(aliases, sizeof(alias_t) * alias_capacity);
		if (!aliases) {
			perror("90s: realloc");
			exit(EXIT_FAILURE);
		}
	}
	aliases[alias_count].name = strdup(name);
	aliases[alias_count].value = strdup(value);
	alias_count++;
}

static int find_alias(const char *name, size_t len)
{
	for (int i = 0; i < alias_count; i++) {
		if (strlen(aliases[i].name) == len &&
			strncmp(name, aliases[i].name, len) == 0)
			return i;
	}
	return -1;
}

bool is_alias(const char *name)
{
	return find_alias(name, strlen(name)) != -1;
}

// Expand command if possible, always malloc a new string so need to free
char *expand_segment(const char *segment)
{
	char *line = strdup(segment);
	bool *used = calloc(alias_count + 1, sizeof(bool));

	if (!line || !used) {
		perror("90s: malloc");
		exit(EXIT_FAILURE);
	}
	// an alias can start with another one, but not with itself
	for (;;) {
		const char *start = line + strspn(line, " \t");
		size_t len = strcspn(start, " \t");
		int i = find_alias(start, len);

		if (i == -1 || used[i])
			break;
		used[i] = true;

		char *next = malloc(strlen(aliases[i].value) + strlen(start + len) + 1);
		if (!next) {
			perror("90s: malloc");
			exit(EXIT_FAILURE);
		}
		sprintf(next, "%s%s", aliases[i].value, start + len);
		free(line);
		line = next;
	}
	free(used);
	return line;
}
