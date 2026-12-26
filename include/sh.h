#ifndef SH_H_
#define SH_H_

#include <stdbool.h>

typedef enum {
	SH_FILE,
	SH_FUNCTION,
	SH_TEXT,
} sh_mode_t;

bool is_function(const char *name);
void load_rc(void);
/* runs a file, function or commands with sh, then takes over its environment, directory,
 * aliases and functions */
int run_sh(sh_mode_t mode, char *name, char **args);
/* same in a forked child: replaces the process and keeps nothing */
void exec_sh(sh_mode_t mode, char *name, char **args);

#endif
