#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "90s.h"
#include "alias.h"
#include "commands.h"
#include "jobs.h"
#include "runlog.h"
#include "sh.h"

#define RC_FILE ".rc"
#define STATE_FD 9

/* names of the functions in RC_FILE, both name() and function name */
#define NAMES                                                                  \
	"\\command -p sed -n -e 's/^[[:space:]]*function[[:space:]]\\{1,\\}//' "   \
	"-e 't f' -e '/^[[:space:]]*[[:alnum:]_]\\{1,\\}[[:space:]]*()/!d' "       \
	"-e ':f' -e 's/^[[:space:]]*\\([[:alnum:]_]\\{1,\\}\\).*/\\1/p' ~/" RC_FILE

/* only bash can print functions, others have to read RC_FILE again; command
 * keeps errors in it from ending sh */
#define READ_RC "[ -r ~/" RC_FILE " ] && \\command . ~/" RC_FILE

/* writes the environment, aliases, function names and function bodies, each
 * ended by an empty string; backslashes keep aliases out of it */
#define SAVE                                                                   \
	"{ \\command -p env -0; \\printf '\\0'; \\alias; \\printf '\\0'; "         \
	"\\typeset -F || " NAMES "; \\printf '\\0'; "                              \
	"\\typeset -f || \\printf '%s\\n' '" READ_RC "'; \\printf '\\0'; } "       \
	"2>/dev/null >&9"

/* $1 is SAVE, $2 our functions, $3 the name, then its arguments. The trap is
 * for scripts that exit, but functions may replace it. */
#define BEGIN                                                                  \
	"_90s=$1; eval \"$2\"; _90n=$3; shift 3; trap 'eval \"$_90s\"' EXIT; "
#define END "; set -- $?; eval \"$_90s\"; _90s=:; exit $1"

static const char *scripts[] = {
	/* -a, or variables that are not exported would be lost */
	[SH_FILE] = BEGIN "set -a; . \"$_90n\"" END,
	[SH_FUNCTION] = BEGIN "\"$_90n\" \"$@\"" END,
	[SH_TEXT] = BEGIN "set -a; eval \"$_90n\"" END,
};

extern char **environ;

static char **names;
static int name_count;
static char *bodies;

bool is_function(const char *name)
{
	for (int i = 0; i < name_count; i++) {
		if (strcmp(names[i], name) == 0)
			return true;
	}
	return false;
}

static char *dup_len(const char *s, size_t n)
{
	char *p = memalloc(n + 1);

	memcpy(p, s, n);
	p[n] = '\0';
	return p;
}

/* length of the name when entry is a variable to share with sh, or 0 */
static size_t shared_name(const char *entry)
{
	static const char *skip[] = {"_", "PWD", "OLDPWD", "SHLVL", "_90s", "_90n"};
	size_t n = 0;

	while (isalnum((unsigned char)entry[n]) || entry[n] == '_')
		n++;
	if (entry[n] != '=')
		return 0;
	for (size_t i = 0; i < sizeof(skip) / sizeof(*skip); i++) {
		if (strlen(skip[i]) == n && strncmp(skip[i], entry, n) == 0)
			return 0;
	}
	return n;
}

static const char *find_env(const char *env, const char *name, size_t len)
{
	for (; *env; env += strlen(env) + 1) {
		if (strncmp(env, name, len) == 0 && env[len] == '=')
			return env + len + 1;
	}
	return NULL;
}

static void load_env(const char *env)
{
	char old[PATH_MAX], now[PATH_MAX];
	const char *pwd = find_env(env, "PWD", 3);

	for (int i = 0; environ[i];) {
		size_t len = shared_name(environ[i]);

		if (len == 0 || find_env(env, environ[i], len)) {
			i++;
			continue;
		}
		char *name = dup_len(environ[i], len);
		unsetenv(name);
		free(name);
	}
	for (const char *e = env; *e; e += strlen(e) + 1) {
		size_t len = shared_name(e);

		if (len == 0)
			continue;
		char *name = dup_len(e, len);
		setenv(name, e + len + 1, 1);
		free(name);
	}
	if (pwd && getcwd(old, sizeof(old)) && chdir(pwd) == 0 &&
		getcwd(now, sizeof(now)) && strcmp(old, now) != 0)
		cdhist_append(now);
}

/* lines of name='value', quoted for sh; dash quotes the name too */
static void load_aliases(char *p)
{
	while (*p) {
		char *name = p, *out = p, *value, quote = '\0';

		for (; *p && (quote || *p != '\n'); p++) {
			if (quote && *p == quote)
				quote = '\0';
			else if (!quote && (*p == '\'' || *p == '"'))
				quote = *p;
			else if (!quote && *p == '\\' && p[1])
				*out++ = *++p;
			else
				*out++ = *p;
		}
		if (*p)
			p++;
		*out = '\0';
		value = strchr(name, '=');
		if (value) {
			*value++ = '\0';
			set_alias(name, value);
		}
	}
}

static void load_functions(char *list, const char *text)
{
	static const char attr[] = "declare -f";
	size_t n = 0;

	for (int i = 0; i < name_count; i++)
		free(names[i]);
	name_count = 0;
	for (char *line = strtok(list, "\n"); line; line = strtok(NULL, "\n")) {
		const char *name = strrchr(line, ' ');

		names = memrealloc(names, sizeof(char *) * (name_count + 1));
		name = name ? name + 1 : line;
		names[name_count++] = dup_len(name, strlen(name));
	}

	/* "declare -fx name" would export them to every program */
	free(bodies);
	bodies = memalloc(strlen(text) + 1);
	while (*text) {
		size_t len = strcspn(text, "\n");

		len += text[len] == '\n';
		if (strncmp(text, attr, sizeof(attr) - 1) != 0) {
			memcpy(bodies + n, text, len);
			n += len;
		}
		text += len;
	}
	bodies[n] = '\0';
}

/* keeps nothing if sh was killed before it could write everything */
static void load_state(FILE *file)
{
	char *part[4], *buf, *p, *end;
	long size;

	if (fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) <= 0)
		return;
	rewind(file);
	buf = memalloc(size + 1);
	size = fread(buf, 1, size, file);
	buf[size] = '\0';
	end = buf + size;

	part[0] = p = buf;
	while (p < end && *p)
		p += strlen(p) + 1;
	for (int i = 1; i < 4; i++) {
		p = p < end ? memchr(p, '\0', end - p) : NULL;
		if (!p)
			break;
		part[i] = ++p;
	}
	if (*buf && p && p < end && memchr(p, '\0', end - p)) {
		load_env(part[0]);
		load_aliases(part[1]);
		load_functions(part[2], part[3]);
	}
	free(buf);
}

static void exec_script(sh_mode_t mode, char *name, char **args)
{
	static const int sigs[] = {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU};
	int n = 0;

	while (args[n])
		n++;
	char **argv = memalloc(sizeof(char *) * (n + 8));
	argv[0] = "sh";
	argv[1] = "-c";
	argv[2] = (char *)scripts[mode];
	argv[3] = "90s";
	argv[4] = SAVE;
	argv[5] = bodies ? bodies : "";
	argv[6] = name;
	memcpy(&argv[7], args, sizeof(char *) * (n + 1));

	for (size_t i = 0; i < sizeof(sigs) / sizeof(*sigs); i++)
		signal(sigs[i], SIG_DFL);
	execvp(argv[0], argv);
	fprintf(stderr, "90s: sh: %s\n", strerror(errno));
	_exit(127);
}

void exec_sh(sh_mode_t mode, char *name, char **args)
{
	close(STATE_FD);
	exec_script(mode, name, args);
}

int run_sh(sh_mode_t mode, char *name, char **args)
{
	FILE *state = tmpfile();
	job_t *j = state ? job_new(name) : NULL;
	pid_t pid;

	last_exit_code = 1;
	if (!j) {
		fputs(state ? "90s: too many jobs\n" : "90s: cannot create temporary file\n",
			  stderr);
		if (state)
			fclose(state);
		return -1;
	}
	fflush(NULL);
	change_terminal_attribute(0);
	pid = fork();
	if (pid == 0) {
		int fd = fileno(state);

		job_child_setup(j, true);
		if (fd != STATE_FD) {
			dup2(fd, STATE_FD);
			close(fd);
		}
		exec_script(mode, name, args);
	}
	if (pid < 0) {
		perror("90s");
		job_discard(j);
		change_terminal_attribute(1);
	} else {
		job_add_proc(j, pid);
		job_foreground(j, false);
		load_state(state);
	}
	fclose(state);
	return pid < 0 ? -1 : 1;
}

/* aliases and functions for the prompt */
void load_rc(void)
{
	const char *home = getenv("HOME");
	char path[PATH_MAX], *args[] = {NULL};

	if (!home)
		return;
	snprintf(path, sizeof(path), "%s/" RC_FILE, home);
	if (access(path, R_OK) != 0)
		return;
	run_sh(SH_FILE, path, args);
	last_exit_code = 0;
}
