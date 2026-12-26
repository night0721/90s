#ifndef PARSER_H
#define PARSER_H

#include <stdbool.h>

#define VAR_OPEN '\x01'
#define VAR_QOPEN '\x04'
#define VAR_CLOSE '\x02'
#define QUOTE_MARK '\x05'

typedef enum {
	REDIR_IN,
	REDIR_OUT,
	REDIR_APPEND,
	REDIR_DUP,
} redir_kind_t;

/* applied left to right, so "2>&1 >f" and ">f 2>&1" differ like in other shells */
typedef struct {
	redir_kind_t kind;
	int fd;
	int src_fd;
	char *path;
} redir_t;

typedef struct {
	char **argv;
	int argc;
	int argv_cap;
	redir_t *redirs;
	int nredirs;
	int redirs_cap;
} command_t;

typedef struct {
	command_t *cmds;
	int count;
	int cmds_cap;
	bool background;
} pipeline_t;

typedef enum {
	SEP_END,
	SEP_SEQ,
	SEP_AND,
	SEP_OR,
} sep_t;

/* seps[i] joins pipes[i] to pipes[i + 1] */
typedef struct {
	pipeline_t *pipes;
	sep_t *seps;
	int count;
} list_t;

/* cuts the next command off *text, freed by the caller; NULL when none is left */
char *next_command(const char **text);
/* line has shell grammar that is not parsed here: $(), if, loops, functions... */
bool needs_sh(const char *line);
/* returns 0 on success (count may be 0 for empty line), -1 on syntax error */
int parse_list(const char *line, list_t *l);
void free_list(list_t *l);
/* run-time expansion of $VAR, ${VAR}, $?, $$ markers and globs left by the parser */
void expand_pipeline(pipeline_t *pl, int status);
void free_pipeline(pipeline_t *pl);
bool command_has_redirect(const command_t *c);

#endif
