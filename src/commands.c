#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "90s.h"
#include "alias.h"
#include "commands.h"
#include "history.h"
#include "jobs.h"
#include "parser.h"
#include "runlog.h"
#include "sh.h"

int last_exit_code;
static bool forked; // in a child, builtins change nothing in the shell
static bool alone;	// no && or ; around the command

int cd(char **args);
int help(char **args);
int quit(char **args);
int history(char **args);
int export(char **args);
int source(char **args);
int j(char **args);

char *builtin_cmds[] = {
	"cd", "help", "exit", "history", "export",	 "source", "j",
	"bg", "jobs", "fg",	  "runlog",	 "histgrep", "cdhist",
	"disown",
};

int (*builtin_func[])(char **) = {
	&cd, &help, &quit, &history, &export,	&source, &j,
	&bg, &jobs, &fg,   &runlog,	 &histgrep, &cdhist,
	&disown,
};

char *gethome(void)
{
	char *home = getenv("HOME");

	if (home == NULL) {
		fprintf(stderr, "Error: HOME environment variable not set.\n");
		exit(EXIT_FAILURE);
	}
	return home;
}

int num_builtins(void) { return sizeof(builtin_cmds) / sizeof(char *); }

bool is_builtin(char *command)
{
	for (int i = 0; i < num_builtins(); i++) {
		if (strcmp(command, builtin_cmds[i]) == 0)
			return true;
	}
	return false;
}

/*
 * autojump (based on cdhist)
 */
int j(char **args) { return cdhist(args); }

/* paths from / . or .. can only mean one place, do not search for them */
static bool is_fixed_path(const char *s)
{
	if (*s == '-')
		return true;
	if (*s == '.')
		s += s[1] == '.' ? 2 : 1;
	return *s == '/' || *s == '\0';
}

static bool cd_cdpath(const char *name)
{
	const char *p = getenv("CDPATH");
	char path[PATH_MAX];

	while (p && *p) {
		int len = strcspn(p, ":");

		if (len > 0 &&
			snprintf(path, sizeof(path), "%.*s/%s", len, p, name) <
				(int)sizeof(path) &&
			chdir(path) == 0)
			return true;
		p += len;
		p += *p == ':';
	}
	return false;
}

static bool cd_visited(char **words)
{
	size_t len = strlen(words[0]);
	char *path;
	bool ok;

	while (len > 1 && words[0][len - 1] == '/')
		words[0][--len] = '\0';
	path = cdhist_find(words);
	ok = path && chdir(path) == 0;
	free(path);
	return ok;
}

/*
 * Tries the path as it is, then CDPATH, then visited directories like j. Only
 * a cd that is alone guesses from visited ones: "cd build && rm -rf *" has to
 * stop if there is no build here.
 */
int cd(char **args)
{
	const char *target = args[1] ? args[1] : gethome();
	bool many = args[1] && args[2], searched = false;
	char cwd[PATH_MAX];

	if (many || chdir(target) != 0) {
		int err = many ? ENOENT : errno;

		if ((err == ENOENT || err == ENOTDIR) && args[1] &&
			!is_fixed_path(target))
			searched =
				(!many && cd_cdpath(target)) || (alone && cd_visited(&args[1]));
		if (!searched) {
			fprintf(stderr, "90s: cd: %s: %s\n", target, strerror(err));
			return -1;
		}
	}
	if (getcwd(cwd, sizeof(cwd))) {
		cdhist_append(cwd);
		if (searched)
			puts(cwd);
	}
	return 1;
}

/*
 * Show help menu
 */
int help(char **args)
{
	(void)args;
	printf("90s %s\n", VERSION);
	printf("Built in commands:\n");
	for (int i = 0; i < num_builtins(); i++)
		printf("  %s\n", builtin_cmds[i]);
	printf("Use 'man' to read manual of programs\n");
	printf("Licensed under GPL v3\n");
	return 1;
}

int quit(char **args)
{
	(void)args;
	/* Exit prompt loop */
	return 0;
}

int history(char **args)
{
	(void)args;
	char **hist = get_all_history(true);

	for (int i = 0; hist[i] != NULL; ++i) {
		printf("%s\n", hist[i]);
		free(hist[i]);
	}
	free(hist);
	return 1;
}

int export(char **args)
{
	args++;
	while (*args != NULL) {
		char *eq = strchr(*args, '=');
		if (eq != NULL && eq != *args) {
			*eq = '\0';
			char *variable = *args;
			char *value = eq + 1;
			if (setenv(variable, value, 1) != 0) {
				fprintf(stderr, "90s: Error setting environment variable\n");
				return -1;
			}
		} else {
			fprintf(stderr, "90s: Syntax error when setting environment "
							"variable\nUse \"export VARIABLE=VALUE\"\n");
			return -1;
		}
		args++;
	}
	return 1;
}

int source(char **args)
{
	char path[PATH_MAX];

	if (args[1] == NULL) {
		fprintf(stderr, "90s: not enough arguments\n");
		return -1;
	}
	if (realpath(args[1], path) == NULL) {
		fprintf(stderr, "90s: no such file or directory '%s'\n", args[1]);
		return -1;
	}
	if (forked)
		exec_sh(SH_FILE, path, &args[2]);
	return run_sh(SH_FILE, path, &args[2]);
}

static int run_builtin(char **args)
{
	for (int i = 0; i < num_builtins(); i++) {
		if (strcmp(args[0], builtin_cmds[i]) == 0)
			return builtin_func[i](args);
	}
	return 1;
}

static int redirect_fd(const char *path, int flags, int target)
{
	int fd = open(path, flags, 0666);

	if (fd == -1) {
		fprintf(stderr, "90s: %s: %s\n", path, strerror(errno));
		return -1;
	}
	if (fd != target) {
		dup2(fd, target);
		close(fd);
	}
	return 0;
}

static int apply_redirects(const command_t *c)
{
	for (int i = 0; i < c->nredirs; i++) {
		const redir_t *r = &c->redirs[i];
		int flags = O_WRONLY | O_CREAT;

		switch (r->kind) {
		case REDIR_IN:
			if (redirect_fd(r->path, O_RDONLY, r->fd) == -1)
				return -1;
			break;
		case REDIR_OUT:
		case REDIR_APPEND:
			flags |= r->kind == REDIR_APPEND ? O_APPEND : O_TRUNC;
			if (redirect_fd(r->path, flags, r->fd) == -1)
				return -1;
			break;
		case REDIR_DUP:
			if (dup2(r->src_fd, r->fd) == -1) {
				fprintf(stderr, "90s: %d: %s\n", r->src_fd, strerror(errno));
				return -1;
			}
			break;
		}
	}
	return 0;
}

static char **colorize(char **argv, int argc)
{
	static char *names[] = {"ls", "diff", "grep"};
	bool match = false;

	for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
		if (strcmp(argv[0], names[i]) == 0)
			match = true;
	}
	if (!match)
		return argv;

	char **out = memalloc(sizeof(char *) * (argc + 2));
	out[0] = argv[0];
	out[1] = "--color=auto";
	memcpy(&out[2], &argv[1], sizeof(char *) * argc);
	return out;
}

static void exec_command(command_t *c)
{
	signal(SIGINT, SIG_DFL);
	signal(SIGQUIT, SIG_DFL);
	signal(SIGTSTP, SIG_DFL);
	signal(SIGTTIN, SIG_DFL);
	signal(SIGTTOU, SIG_DFL);

	if (apply_redirects(c) == -1)
		_exit(1);

	forked = true;
	if (is_function(c->argv[0]))
		exec_sh(SH_FUNCTION, c->argv[0], &c->argv[1]);
	if (is_builtin(c->argv[0])) {
		int rc = run_builtin(c->argv);
		fflush(stdout);
		_exit(rc < 0 ? 1 : 0);
	}

	char **argv = colorize(c->argv, c->argc);
	execvp(argv[0], argv);
	if (errno == ENOENT)
		fprintf(stderr, "90s: command not found: %s\n", argv[0]);
	else
		fprintf(stderr, "90s: %s: %s\n", argv[0], strerror(errno));
	_exit(127);
}

static char *command_text(const pipeline_t *pl)
{
	size_t len = 1;
	char *out;

	for (int i = 0; i < pl->count; i++) {
		for (int k = 0; k < pl->cmds[i].argc; k++)
			len += strlen(pl->cmds[i].argv[k]) + 1;
		len += 3;
	}
	out = memalloc(len);
	out[0] = '\0';
	for (int i = 0; i < pl->count; i++) {
		if (i > 0)
			strcat(out, " | ");
		for (int k = 0; k < pl->cmds[i].argc; k++) {
			if (k > 0)
				strcat(out, " ");
			strcat(out, pl->cmds[i].argv[k]);
		}
	}
	return out;
}

int run_pipeline(pipeline_t *pl)
{
	int n = pl->count;

	if (n == 0)
		return 1;

	expand_pipeline(pl, last_exit_code);
	for (int i = 0; i < n; i++) {
		if (pl->cmds[i].argc > 0)
			continue;
		if (n > 1) {
			fputs("90s: empty command after expansion\n", stderr);
			last_exit_code = 1;
		} else {
			last_exit_code = 0;
		}
		return 1;
	}

	command_t *first = &pl->cmds[0];
	bool here = n == 1 && !pl->background && !command_has_redirect(first);
	if (here && is_function(first->argv[0]))
		return run_sh(SH_FUNCTION, first->argv[0], &first->argv[1]);
	if (here && is_builtin(first->argv[0])) {
		int rc;

		last_exit_code = 0;
		rc = run_builtin(first->argv);
		if (rc < 0)
			last_exit_code = 1;
		return rc;
	}

	char *text = command_text(pl);
	job_t *j = job_new(text);
	int started = 0;
	int in = STDIN_FILENO;

	free(text);
	if (!j) {
		fputs("90s: too many jobs\n", stderr);
		last_exit_code = 1;
		return 1;
	}
	last_exit_code = 1;

	fflush(NULL);
	change_terminal_attribute(0);

	for (int i = 0; i < n; i++) {
		int fds[2] = {-1, -1};

		if (i < n - 1 && pipe(fds) == -1) {
			perror("90s");
			break;
		}

		pid_t pid = fork();
		if (pid < 0) {
			perror("90s");
			if (fds[0] != -1) {
				close(fds[0]);
				close(fds[1]);
			}
			break;
		}
		if (pid == 0) {
			job_child_setup(j, !pl->background);
			if (in != STDIN_FILENO) {
				dup2(in, STDIN_FILENO);
				close(in);
			}
			if (fds[1] != -1) {
				dup2(fds[1], STDOUT_FILENO);
				close(fds[0]);
				close(fds[1]);
			}
			exec_command(&pl->cmds[i]);
		}

		job_add_proc(j, pid);
		started++;
		if (in != STDIN_FILENO)
			close(in);
		if (fds[1] != -1) {
			close(fds[1]);
			in = fds[0];
		}
	}
	if (in != STDIN_FILENO)
		close(in);

	if (started == 0) {
		job_discard(j);
		change_terminal_attribute(1);
		return 1;
	}
	if (pl->background) {
		job_background(j);
		last_exit_code = 0;
		change_terminal_attribute(1);
	} else {
		job_foreground(j, false);
	}
	return 1;
}

static int run_list(list_t *l)
{
	int status = 1;

	alone = l->count == 1;
	for (int i = 0; i < l->count; i++) {
		sep_t prev = i > 0 ? l->seps[i - 1] : SEP_SEQ;

		if ((prev == SEP_AND && last_exit_code != 0) ||
			(prev == SEP_OR && last_exit_code == 0))
			continue;
		status = run_pipeline(&l->pipes[i]);
		if (status == 0)
			break;
	}
	return status;
}

static bool is_split_char(const char *line, const char *p)
{
	if (*p == '|' || *p == ';' || *p == '\n')
		return true;
	if (*p == '&')
		return p[1] != '>' && (p == line || (p[-1] != '>' && p[-1] != '<'));
	return false;
}

static void append(char **out, size_t *len, const char *s, size_t n)
{
	*out = memrealloc(*out, *len + n + 1);
	memcpy(*out + *len, s, n);
	*len += n;
	(*out)[*len] = '\0';
}

static char *expand_aliases(const char *line)
{
	char *out = memalloc(1);
	size_t out_len = 0;
	const char *seg = line;
	bool in_single = false, in_double = false;

	out[0] = '\0';
	for (const char *p = line;; p++) {
		if (*p == '\\' && !in_single && p[1]) {
			p++;
			continue;
		}
		if (*p == '\'' && !in_double)
			in_single = !in_single;
		else if (*p == '"' && !in_single)
			in_double = !in_double;
		if (*p != '\0' && (in_single || in_double || !is_split_char(line, p)))
			continue;

		const char *start = seg;
		while (start < p && isspace((unsigned char)*start))
			start++;
		append(&out, &out_len, seg, start - seg);
		if (p > start) {
			size_t len = p - start;
			char *piece = memalloc(len + 1);
			char *expanded;

			memcpy(piece, start, len);
			piece[len] = '\0';
			expanded = expand_segment(piece);
			free(piece);
			append(&out, &out_len, expanded, strlen(expanded));
			free(expanded);
		}
		if (*p == '\0')
			break;
		append(&out, &out_len, p, 1);
		seg = p + 1;
	}
	return out;
}

int execute_line(const char *line)
{
	list_t l;
	char *expanded = expand_aliases(line);
	int status = 1;

	if (needs_sh(expanded)) {
		char *args[] = {NULL};

		status = run_sh(SH_TEXT, expanded, args);
	} else if (parse_list(expanded, &l) == 0) {
		status = run_list(&l);
		free_list(&l);
	} else {
		status = SYNTAX_ERROR;
		last_exit_code = 2;
	}
	free(expanded);
	return status;
}
