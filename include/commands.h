#ifndef COMMANDS_H_
#define COMMANDS_H_

#include <stdbool.h>

#define SYNTAX_ERROR -2 // execute_line could not parse the line

int num_builtins(void);
bool is_builtin(char *command);
int launch(char **args, int fd, int options);
int execute_line(const char *line);

extern char *builtin_cmds[];
extern int last_exit_code;

#endif
