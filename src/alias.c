#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

// Expand command if possible, alwayas malloc a new string so need to free
char *expand_segment(const char *segment)
{
	const char *start = segment;
	while (*start == ' ' || *start == '\t')
		start++;
	const char *end = start;
	while (*end && *end != ' ' && *end != '\t')
		end++;

	int word_len = end - start;

	for (int i = 0; i < alias_count; i++) {
		if ((int)strlen(aliases[i].name) == word_len &&
			strncmp(start, aliases[i].name, word_len) == 0) {
			// Swap
			char *new_seg = malloc(strlen(aliases[i].value) + strlen(end) + 1);
			if (!new_seg) {
				perror("90s: malloc");
				exit(EXIT_FAILURE);
			}
			sprintf(new_seg, "%s%s", aliases[i].value, end);
			return new_seg;
		}
	}

	// no hit, return strdup
	return strdup(segment);
}
