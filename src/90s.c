#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <locale.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#include "alias.h"
#include "commands.h"
#include "constants.h"
#include "git.h"
#include "history.h"
#include "jobs.h"
#include "parser.h"
#include "runlog.h"
#include "sh.h"

extern char *builtin_cmds[];
extern int last_exit_code;

void *memalloc(size_t size)
{
	void *ptr = malloc(size);
	if (!ptr) {
		fputs("90s: Error allocating memory\n", stderr);
		exit(EXIT_FAILURE);
	}
	return ptr;
}

void *memrealloc(void *old, size_t size)
{
	void *ptr = realloc(old, size);
	if (!ptr) {
		fputs("90s: Error allocating memory\n", stderr);
		exit(EXIT_FAILURE);
	}
	return ptr;
}

int get_terminal_width(void)
{
	struct winsize ws;
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0)
		return 80; // fallback
	return ws.ws_col;
}

void change_terminal_attribute(int option)
{
	static struct termios oldt, newt;
	static bool saved;

	if (option) {
		if (!saved) {
			tcgetattr(STDIN_FILENO, &oldt);
			saved = true;
		}
		newt = oldt;
		// Allows getchar without pressing enter
		newt.c_lflag &= ~(ICANON | ECHO | ISIG);
		// Set settings to stdin
		tcsetattr(STDIN_FILENO, TCSANOW, &newt);
	} else if (saved) {
		// Restore to old settings
		tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
	}
}

static char *dup_str(const char *s)
{
	size_t n = strlen(s) + 1;
	char *p = memalloc(n);

	memcpy(p, s, n);
	return p;
}

void free_paths(char **paths)
{
	if (!paths)
		return;
	for (int i = 0; paths[i] != NULL; i++)
		free(paths[i]);
	free(paths);
}

char **setup_path_variable(void)
{
	char *envpath = getenv("PATH");
	if (envpath == NULL) {
		fprintf(stderr, "90s: PATH environment variable is missing\n");
		exit(EXIT_FAILURE);
	}
	int path_count = 1;
	for (const char *c = envpath; *c != '\0'; c++) {
		if (*c == ':')
			path_count++;
	}
	char **paths = memalloc(sizeof(char *) * (path_count + 1));
	const char *start = envpath;
	int counter = 0;
	for (const char *c = envpath; ; c++) {
		if (*c == ':' || *c == '\0') {
			size_t len = c - start;
			if (len == 0) {
				paths[counter++] = dup_str(".");
			} else {
				char *dir = memalloc(len + 1);
				memcpy(dir, start, len);
				dir[len] = '\0';
				paths[counter++] = dir;
			}
			if (*c == '\0')
				break;
			start = c + 1;
		}
	}
	paths[counter] = NULL;
	return paths;
}

char **refresh_path_variable(char **old_paths)
{
	static char *cached_path = NULL;
	const char *envpath = getenv("PATH");

	if (!envpath)
		envpath = "";
	if (cached_path && strcmp(cached_path, envpath) == 0)
		return old_paths;

	free(cached_path);
	cached_path = dup_str(envpath);
	free_paths(old_paths);
	return setup_path_variable();
}

typedef struct {
	char **slot;
	size_t cap;
	size_t count;
	char *path;
	char **dirs;
	struct timespec *mtimes;
	int ndirs;
} cmd_cache_t;

static cmd_cache_t cache;

static unsigned long hash_str(const char *s)
{
	unsigned long h = 5381;

	for (; *s; s++)
		h = h * 33 + (unsigned char)*s;
	return h;
}

static void cache_put(char *name)
{
	size_t i = hash_str(name) & (cache.cap - 1);

	while (cache.slot[i]) {
		if (strcmp(cache.slot[i], name) == 0) {
			free(name);
			return;
		}
		i = (i + 1) & (cache.cap - 1);
	}
	cache.slot[i] = name;
	cache.count++;
}

static void cache_grow(void)
{
	char **old = cache.slot;
	size_t old_cap = cache.cap;

	cache.cap *= 2;
	cache.slot = memalloc(sizeof(char *) * cache.cap);
	memset(cache.slot, 0, sizeof(char *) * cache.cap);
	cache.count = 0;
	for (size_t i = 0; i < old_cap; i++) {
		if (old[i])
			cache_put(old[i]);
	}
	free(old);
}

static void cache_clear(void)
{
	for (size_t i = 0; i < cache.cap; i++)
		free(cache.slot[i]);
	free(cache.slot);
	for (int i = 0; i < cache.ndirs; i++)
		free(cache.dirs[i]);
	free(cache.dirs);
	free(cache.mtimes);
	free(cache.path);
	memset(&cache, 0, sizeof(cache));
}

static void cache_build(const char *path)
{
	int max_dirs = 1;

	cache_clear();
	if (!path)
		return;
	for (const char *c = path; *c; c++) {
		if (*c == ':')
			max_dirs++;
	}
	cache.path = dup_str(path);
	cache.dirs = memalloc(sizeof(char *) * max_dirs);
	cache.mtimes = memalloc(sizeof(struct timespec) * max_dirs);
	cache.cap = 1024;
	cache.slot = memalloc(sizeof(char *) * cache.cap);
	memset(cache.slot, 0, sizeof(char *) * cache.cap);

	const char *start = path;
	for (const char *c = path; ; c++) {
		if (*c == ':' || *c == '\0') {
			size_t len = c - start;
			const char *tok;
			char dir_buf[PATH_MAX];

			if (len == 0) {
				tok = ".";
			} else {
				if (len >= sizeof(dir_buf))
					len = sizeof(dir_buf) - 1;
				memcpy(dir_buf, start, len);
				dir_buf[len] = '\0';
				tok = dir_buf;
			}

			struct stat st;
			struct dirent *e;
			int idx = cache.ndirs++;
			DIR *d;

			cache.dirs[idx] = dup_str(tok);
			memset(&cache.mtimes[idx], 0, sizeof(struct timespec));
			if (stat(tok, &st) == 0)
				cache.mtimes[idx] = st.st_mtim;
			d = opendir(tok);
			if (d) {
				while ((e = readdir(d)) != NULL) {
					char full[PATH_MAX];

					if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
						continue;
					snprintf(full, sizeof(full), "%s/%s", tok, e->d_name);
					if (stat(full, &st) != 0 || !S_ISREG(st.st_mode) ||
						access(full, X_OK) != 0)
						continue;
					if (cache.count * 2 >= cache.cap)
						cache_grow();
					cache_put(dup_str(e->d_name));
				}
				closedir(d);
			}

			if (*c == '\0')
				break;
			start = c + 1;
		}
	}
}

/* rebuilds only when $PATH changed or one of its directories was modified */
static void cmd_cache_refresh(void)
{
	const char *path = getenv("PATH");
	bool stale = false;

	if (!path)
		path = "";
	if (!cache.path || strcmp(cache.path, path) != 0)
		stale = true;
	for (int i = 0; !stale && i < cache.ndirs; i++) {
		struct stat st;

		if (stat(cache.dirs[i], &st) != 0) {
			stale = cache.mtimes[i].tv_sec != 0 || cache.mtimes[i].tv_nsec != 0;
		} else {
			stale = st.st_mtim.tv_sec != cache.mtimes[i].tv_sec ||
					st.st_mtim.tv_nsec != cache.mtimes[i].tv_nsec;
		}
	}
	if (stale)
		cache_build(path);
}

bool find_command(char **paths, char *command)
{
	struct stat st;
	size_t i;

	(void)paths;
	if (command[0] == '\0')
		return false;
	if (is_alias(command) || is_function(command) || is_builtin(command))
		return true;
	if (strchr(command, '/'))
		return stat(command, &st) == 0 && S_ISREG(st.st_mode) &&
			   access(command, X_OK) == 0;
	if (!cache.slot)
		cmd_cache_refresh();
	i = hash_str(command) & (cache.cap - 1);
	while (cache.slot[i]) {
		if (strcmp(cache.slot[i], command) == 0)
			return true;
		i = (i + 1) & (cache.cap - 1);
	}
	return false;
}

static int utf8_seq_len(unsigned char lead)
{
	if (lead >= 0xF0 && lead <= 0xF4)
		return 4;
	if (lead >= 0xE0 && lead <= 0xEF)
		return 3;
	if (lead >= 0xC2 && lead <= 0xDF)
		return 2;
	return 1;
}

static size_t utf8_decode(const char *s, size_t n, unsigned *cp)
{
	unsigned char c = s[0];
	size_t len = utf8_seq_len(c);
	unsigned v;

	if (len == 1) {
		*cp = c < 0x80 ? c : 0xFFFD;
		return 1;
	}
	if (len > n) {
		*cp = 0xFFFD;
		return 1;
	}
	v = c & (0xFF >> (len + 1));
	for (size_t i = 1; i < len; i++) {
		if (((unsigned char)s[i] & 0xC0) != 0x80) {
			*cp = 0xFFFD;
			return 1;
		}
		v = (v << 6) | ((unsigned char)s[i] & 0x3F);
	}
	*cp = v;
	return len;
}

static int cp_width(unsigned cp)
{
	int w;

	if (cp < 0x80)
		return cp >= 32 && cp != 127;
	w = wcwidth((wchar_t)cp);
	return w < 0 ? 0 : w;
}

static int display_width(const char *s, size_t n)
{
	int w = 0;
	size_t i = 0;

	while (i < n) {
		unsigned cp;

		i += utf8_decode(s + i, n - i, &cp);
		w += cp_width(cp);
	}
	return w;
}

static int prev_char(const char *buf, int pos)
{
	if (pos <= 0)
		return 0;
	pos--;
	while (pos > 0 && ((unsigned char)buf[pos] & 0xC0) == 0x80)
		pos--;
	return pos;
}

static int next_char(const char *buf, int pos, int len)
{
	if (pos >= len)
		return len;
	pos++;
	while (pos < len && ((unsigned char)buf[pos] & 0xC0) == 0x80)
		pos++;
	return pos;
}

int prompt_visible_length(const char *str)
{
	int len = 0;
	int in_esc = 0;
	size_t i = 0, n;

	if (!str)
		return 0;

	n = strlen(str);
	while (i < n) {
		unsigned cp;

		if (str[i] == '\033') {
			in_esc = 1;
			i++;
		} else if (in_esc) {
			if (isalpha((unsigned char)str[i]))
				in_esc = 0;
			i++;
		} else {
			i += utf8_decode(str + i, n - i, &cp);
			len += cp_width(cp);
		}
	}

	return len;
}

void highlight(const char *buffer, char **paths)
{
	size_t cmd_len = strcspn(buffer, " \t\n");

	char cmd[cmd_len + 1];
	memcpy(cmd, buffer, cmd_len);
	cmd[cmd_len] = '\0';
	bool valid = find_command(paths, cmd);

	/* green if valid, red if invalid */
	const char *cmd_color = valid ? "\x1b[32m" : "\x1b[31m";

	/* Print the colored command, then switch to white for args */
	printf("%s%s\x1b[37m", cmd_color, cmd);

	/* Walk the rest token by token, underline each one that has existing path
	 */
	const char *p = buffer + cmd_len;
	while (*p) {
		if (*p == ' ' || *p == '\t' || *p == '\n') {
			putchar(*p);
			p++;
			continue;
		}

		/* Find end of token (next whitespace) */
		const char *start = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\n')
			p++;
		int tok_len = (int)(p - start);

		bool exists = false;
		if (tok_len > 0 && tok_len < PATH_MAX) {
			char tok[PATH_MAX];
			memcpy(tok, start, tok_len);
			tok[tok_len] = '\0';

			const char *check_path = tok;
			char expanded[PATH_MAX];

			if (tok[0] == '~') {
				char *home = getenv("HOME");
				if (home) {
					snprintf(expanded, sizeof(expanded), "%s%s", home, tok + 1);
					check_path = expanded;
				}
			}

			if (access(check_path, F_OK) == 0)
				exists = true;
		}

		if (exists)
			printf("\033[1m\033[4m%.*s\033[22m\033[24m", tok_len, start);
		else
			printf("%.*s", tok_len, start);
	}

	printf("\x1b[m");
	fflush(stdout);
}

typedef struct {
	int rows;
	int cursor_row;
} view_t;

/* moves row and col past s; col == width means the terminal did not wrap yet */
static void advance(const char *s, size_t n, int width, int *row, int *col)
{
	size_t i = 0;

	while (i < n) {
		unsigned cp;

		i += utf8_decode(s + i, n - i, &cp);
		if (cp == '\n') {
			(*row)++;
			*col = 0;
		} else if (cp == '\t') {
			int stop = (*col / 8 + 1) * 8;

			if (*col < width)
				*col = stop < width ? stop : width - 1;
		} else {
			if (*col + cp_width(cp) > width) {
				(*row)++;
				*col = 0;
			}
			*col += cp_width(cp);
		}
	}
}

void render(const char *prompt, const char *buffer, int cursor_pos,
			const char *ghost, view_t *view, char **paths)
{
	int width = get_terminal_width();
	// strip ANSI for counting
	int prompt_visible = prompt_visible_length(prompt);
	int target_row = prompt_visible / width;
	int target_col = prompt_visible % width;
	size_t ghost_len = 0;

	if (target_row > 0 && target_col == 0) {
		target_row--;
		target_col = width;
	}
	advance(buffer, cursor_pos, width, &target_row, &target_col);

	int end_row = target_row, end_col = target_col;
	const char *rest = buffer + cursor_pos;

	advance(rest, strlen(rest), width, &end_row, &end_col);
	bool full = end_col == width;
	if (full) {
		end_row++;
		end_col = 0;
	}
	if (target_col == width) {
		if (*rest == '\n') {
			target_col--;
		} else {
			target_row++;
			target_col = 0;
		}
	}

	if (ghost) {
		int avail = width - 1 - end_col, w = 0;
		size_t glen = strlen(ghost);

		while (ghost_len < glen) {
			unsigned cp;
			size_t l = utf8_decode(ghost + ghost_len, glen - ghost_len, &cp);

			if (w + cp_width(cp) > avail)
				break;
			w += cp_width(cp);
			ghost_len += l;
		}
	}

	if (view->cursor_row > 0)
		printf("\033[%dA", view->cursor_row); // move up
	printf("\r\033[J");

	// Print prompt + highlighted buffer
	printf("%s", prompt);
	highlight(buffer, paths);
	if (ghost_len > 0)
		printf("\033[90m%.*s\033[m", (int)ghost_len, ghost);
	else if (full)
		printf(" \r");

	printf("\r");
	if (end_row > target_row)
		printf("\033[%dA", end_row - target_row); // move up
	if (target_col > 0)
		printf("\033[%dC", target_col); // move right
	fflush(stdout);

	view->rows = end_row + 1;
	view->cursor_row = target_row;
}

static int str_cmp_qsort(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static bool has_prefix(const char *str, const char *prefix)
{
	return strncmp(str, prefix, strlen(prefix)) == 0;
}

static void free_str_array(char **arr, int count)
{
	for (int i = 0; i < count; i++)
		free(arr[i]);
	free(arr);
}

static void push_match(char ***matches, int *count, int *cap, const char *str)
{
	if (*count >= *cap) {
		*cap *= 2;
		*matches = memrealloc(*matches, sizeof(char *) * *cap);
	}
	char *dup = strdup(str);
	if (!dup) {
		fputs("90s: Error allocating memory\n", stderr);
		exit(EXIT_FAILURE);
	}
	(*matches)[(*count)++] = dup;
}

static void dedup_matches(char **matches, int *count)
{
	if (*count < 2)
		return;
	qsort(matches, *count, sizeof(char *), str_cmp_qsort);
	int out = 1;
	for (int i = 1; i < *count; i++) {
		if (strcmp(matches[i], matches[out - 1]) == 0)
			free(matches[i]);
		else
			matches[out++] = matches[i];
	}
	*count = out;
}

static char **complete_command(char **paths, const char *prefix, int *count)
{
	int cap = 64, n = 0;
	char **matches = memalloc(sizeof(char *) * cap);

	for (int i = 0; i < num_builtins(); i++) {
		if (has_prefix(builtin_cmds[i], prefix))
			push_match(&matches, &n, &cap, builtin_cmds[i]);
	}

	(void)paths;
	cmd_cache_refresh();
	for (size_t i = 0; i < cache.cap; i++) {
		if (cache.slot[i] && has_prefix(cache.slot[i], prefix))
			push_match(&matches, &n, &cap, cache.slot[i]);
	}

	dedup_matches(matches, &n);
	*count = n;
	return matches;
}

static bool is_dir_or_program(const char *dir, const char *name)
{
	char path[PATH_MAX];
	struct stat st;

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path) ||
		stat(path, &st) != 0)
		return false;
	return S_ISDIR(st.st_mode) ||
		   (S_ISREG(st.st_mode) && access(path, X_OK) == 0);
}

/* is_cmd leaves out files that cannot be run */
static char **complete_path(const char *token, bool is_cmd, int *count,
							char *out_dir, char *out_base)
{
	const char *slash = strrchr(token, '/');
	char dir[PATH_MAX], base[PATH_MAX];

	if (slash) {
		size_t dir_len = slash - token + 1;
		memcpy(dir, token, dir_len);
		dir[dir_len] = '\0';
		snprintf(base, sizeof(base), "%s", slash + 1);
	} else {
		dir[0] = '\0';
		snprintf(base, sizeof(base), "%s", token);
	}
	strcpy(out_dir, dir);
	strcpy(out_base, base);

	char open_dir[PATH_MAX];
	if (dir[0] == '~') {
		char *home = getenv("HOME");
		snprintf(open_dir, sizeof(open_dir), "%s%s", home ? home : "", dir + 1);
	} else {
		snprintf(open_dir, sizeof(open_dir), "%s", dir[0] ? dir : ".");
	}

	DIR *d = opendir(open_dir);
	if (!d) {
		*count = 0;
		return memalloc(sizeof(char *));
	}

	int cap = 64, n = 0;
	char **matches = memalloc(sizeof(char *) * cap);
	struct dirent *entry;

	while ((entry = readdir(d)) != NULL) {
		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
			continue;
		if (base[0] == '\0' && entry->d_name[0] == '.')
			continue;
		if (!has_prefix(entry->d_name, base))
			continue;
		if (is_cmd && !is_dir_or_program(open_dir, entry->d_name))
			continue;
		push_match(&matches, &n, &cap, entry->d_name);
	}
	closedir(d);

	dedup_matches(matches, &n);
	*count = n;
	return matches;
}

static int longest_common_prefix(char **strs, int count, char *out,
								 int out_size)
{
	if (count == 0) {
		out[0] = '\0';
		return 0;
	}
	int len = strlen(strs[0]);
	for (int i = 1; i < count; i++) {
		int j = 0;
		while (j < len && strs[i][j] == strs[0][j])
			j++;
		len = j;
	}
	if (len >= out_size)
		len = out_size - 1;
	memcpy(out, strs[0], len);
	out[len] = '\0';
	return len;
}

static void print_matches(char **matches, int count)
{
	int width = get_terminal_width();
	int maxlen = 0;
	for (int i = 0; i < count; i++) {
		int l = display_width(matches[i], strlen(matches[i]));
		if (l > maxlen)
			maxlen = l;
	}
	int colwidth = maxlen + 2;
	int cols = width / colwidth;
	if (cols < 1)
		cols = 1;

	printf("\n");
	for (int i = 0; i < count; i++) {
		printf("%s%*s", matches[i],
			   colwidth - display_width(matches[i], strlen(matches[i])), "");
		if ((i + 1) % cols == 0)
			printf("\n");
	}
	if (count % cols != 0)
		printf("\n");
}

static int find_token_start(const char *buffer, int position)
{
	int i = position;
	while (i > 0 && !isspace((unsigned char)buffer[i - 1]))
		i--;
	return i;
}

static bool is_first_token(const char *buffer, int token_start)
{
	int i = token_start;
	while (i > 0 && (buffer[i - 1] == ' ' || buffer[i - 1] == '\t'))
		i--;
	return i == 0 || buffer[i - 1] == '\n';
}

static char *insert_at(char *buffer, size_t *bufsize, int *position,
					   const char *text, int len)
{
	size_t cur_len = strlen(buffer);
	size_t need = cur_len + len + 1;
	if (need >= *bufsize) {
		*bufsize = need + RL_BUFSIZE;
		buffer = memrealloc(buffer, *bufsize);
	}
	memmove(&buffer[*position + len], &buffer[*position],
			cur_len - *position + 1);
	memcpy(&buffer[*position], text, len);
	*position += len;
	return buffer;
}

enum {
	KEY_NONE,
	KEY_UP,
	KEY_DOWN,
	KEY_RIGHT,
	KEY_LEFT,
	KEY_PASTE,
	KEY_NEWLINE,
	KEY_HOME,
	KEY_END,
	KEY_DELETE,
	KEY_WORD_LEFT,
	KEY_WORD_RIGHT,
};

static int read_escape(void)
{
	char params[16];
	int n = 0, c = getchar();

	if (c == 'b')
		return KEY_WORD_LEFT;
	if (c == 'f')
		return KEY_WORD_RIGHT;
	/* alt+enter, terminals send it for shift+enter too */
	if (c == '\n' || c == '\r')
		return KEY_NEWLINE;
	if (c == 'O') {
		c = getchar();
		return c == 'H' ? KEY_HOME : c == 'F' ? KEY_END : KEY_NONE;
	}

	if (c != '[')
		return KEY_NONE;
	while ((c = getchar()) != EOF) {
		if (c >= 0x40 && c <= 0x7E)
			break;
		if (n < (int)sizeof(params) - 1)
			params[n++] = c;
	}
	params[n] = '\0';

	switch (c) {
	case 'A':
		return KEY_UP;
	case 'B':
		return KEY_DOWN;
	case 'C':
		return strstr(params, ";5") || strstr(params, ";3") ? KEY_WORD_RIGHT
															: KEY_RIGHT;
	case 'D':
		return strstr(params, ";5") || strstr(params, ";3") ? KEY_WORD_LEFT
															: KEY_LEFT;
	case 'H':
		return KEY_HOME;
	case 'F':
		return KEY_END;
	case '~':
		if (strcmp(params, "200") == 0)
			return KEY_PASTE;
		if (strcmp(params, "1") == 0 || strcmp(params, "7") == 0)
			return KEY_HOME;
		if (strcmp(params, "4") == 0 || strcmp(params, "8") == 0)
			return KEY_END;
		if (strcmp(params, "3") == 0)
			return KEY_DELETE;
		break;
	}
	return KEY_NONE;
}

static int word_left(const char *buf, int pos)
{
	while (pos > 0 && isspace((unsigned char)buf[pos - 1]))
		pos--;
	while (pos > 0 && !isspace((unsigned char)buf[pos - 1]))
		pos--;
	return pos;
}

static int word_right(const char *buf, int pos, int len)
{
	while (pos < len && isspace((unsigned char)buf[pos]))
		pos++;
	while (pos < len && !isspace((unsigned char)buf[pos]))
		pos++;
	return pos;
}

/* terminals send newlines as \r; the last ones are cut so Enter runs the paste */
static void clean_paste(char *text)
{
	size_t n = 0;

	for (const char *p = text; *p; p++) {
		unsigned char c = *p;

		if (c == '\r') {
			if (p[1] == '\n')
				continue;
			c = '\n';
		}
		if ((c >= 32 && c != 127) || c == '\n' || c == '\t')
			text[n++] = c;
	}
	while (n > 0 && text[n - 1] == '\n')
		n--;
	text[n] = '\0';
}

static char *read_paste(void)
{
	static const char end[] = "\033[201~";
	size_t cap = 256, n = 0, elen = sizeof(end) - 1;
	char *raw = memalloc(cap);
	int c;

	while ((c = getchar()) != EOF) {
		if (n + 2 > cap) {
			cap *= 2;
			raw = memrealloc(raw, cap);
		}
		raw[n++] = c;
		if (n >= elen && memcmp(raw + n - elen, end, elen) == 0) {
			n -= elen;
			break;
		}
	}
	raw[n] = '\0';
	clean_paste(raw);
	return raw;
}

static char *set_buffer(char *buffer, size_t *bufsize, const char *text)
{
	size_t len = strlen(text);

	if (len + 1 >= *bufsize) {
		*bufsize = len + 1 + RL_BUFSIZE;
		buffer = memrealloc(buffer, *bufsize);
	}
	memcpy(buffer, text, len + 1);
	return buffer;
}

static char *accept_suggestion(char *buffer, size_t *bufsize, int *position,
							   const char *sugg, bool one_word)
{
	const char *tail = sugg + *position;
	int n = one_word ? word_right(tail, 0, strlen(tail)) : (int)strlen(tail);

	return insert_at(buffer, bufsize, position, tail, n);
}

char *readline(char **paths, const char *prompt)
{
	size_t bufsize = RL_BUFSIZE;
	int position = 0;
	char *buffer = memalloc(bufsize);
	buffer[0] = '\0';

	view_t view = {1, 0};
	const char *sugg = NULL;
	char cwd[PATH_MAX];
	bool tab_repeat = false;
	char last_tab_token[PATH_MAX] = "";

	cmd_cache_refresh();
	suggest_refresh();
	if (!getcwd(cwd, sizeof(cwd)))
		cwd[0] = '\0';
	fputs("\033[?2004h", stdout);
	printf("%s", prompt);
	fflush(stdout);

	while (1) {
		int c = getchar();
		int buf_len = strlen(buffer);
		bool can_accept =
			sugg && position == buf_len && strncmp(sugg, buffer, buf_len) == 0;

		if (c != '\t')
			tab_repeat = false;

		switch (c) {
		case EOF:
			exit(EXIT_SUCCESS);

		case '\n':
			/* a text taller than the screen would show twice */
			if (sugg || position != buf_len)
				render(prompt, buffer, buf_len, NULL, &view, paths);
			printf("\n");
			view.rows = 1;
			view.cursor_row = 0;

			if (strstr(buffer, "!!") != NULL) {
				char *last_command = read_command(1);
				if (last_command != NULL) {
					char *pos = strstr(buffer, "!!");
					char tmp[1024];
					snprintf(tmp, sizeof(tmp), "%.*s%s%s", (int)(pos - buffer),
							 buffer, last_command, pos + 2);
					buffer = memrealloc(buffer, strlen(tmp) + 1);
					strcpy(buffer, tmp);
					bufsize = strlen(buffer) + 1;
					position = strlen(buffer);
					break;
				}
			}
			fputs("\033[?2004l", stdout);
			return buffer;

		case 1: /* Ctrl+A */
			position = 0;
			break;

		case 5: /* Ctrl+E */
			if (can_accept)
				buffer =
					accept_suggestion(buffer, &bufsize, &position, sugg, false);
			else
				position = buf_len;
			break;

		case 11: /* Ctrl+K */
			buffer[position] = '\0';
			break;

		case 21: /* Ctrl+U */
			memmove(buffer, &buffer[position], buf_len - position + 1);
			position = 0;
			break;

		case 23: /* Ctrl+W */ {
			int start = word_left(buffer, position);
			memmove(&buffer[start], &buffer[position], buf_len - position + 1);
			position = start;
			break;
		}

		case 3:
			if (sugg || position != buf_len)
				render(prompt, buffer, buf_len, NULL, &view, paths);
			fputs("\033[?2004l", stdout);
			printf("^C\n");
			buffer[0] = '\0';
			return buffer;

		case 127:
			if (position > 0) {
				int start = prev_char(buffer, position);

				memmove(&buffer[start], &buffer[position],
						buf_len - position + 1);
				position = start;
			}
			break;

		case '\t': {
			int token_start = find_token_start(buffer, position);
			int token_len = position - token_start;
			if (token_len >= PATH_MAX)
				break;
			char token[PATH_MAX];
			memcpy(token, buffer + token_start, token_len);
			token[token_len] = '\0';

			bool is_cmd = is_first_token(buffer, token_start);
			/* a command with a slash is a path, it is not looked up in PATH */
			bool in_path = is_cmd && !strchr(token, '/');
			char dirpart[PATH_MAX] = "", basepart[PATH_MAX] = "";
			int count = 0;
			char **matches = in_path ? complete_command(paths, token, &count)
									 : complete_path(token, is_cmd, &count,
													 dirpart, basepart);

			if (count == 0) {
				free_str_array(matches, count);
				break;
			}

			const char *typed = in_path ? token : basepart;
			char next_token[PATH_MAX];

			snprintf(next_token, sizeof(next_token), "%s", token);
			if (count == 1) {
				const char *remainder = matches[0] + strlen(typed);
				buffer = insert_at(buffer, &bufsize, &position, remainder,
								   strlen(remainder));

				char suffix = ' ';
				if (!in_path) {
					char full[PATH_MAX];
					if (dirpart[0] == '~') {
						char *home = getenv("HOME");
						snprintf(full, sizeof(full), "%s%s%s", home ? home : "",
								 dirpart + 1, matches[0]);
					} else {
						snprintf(full, sizeof(full), "%s%s", dirpart,
								 matches[0]);
					}
					struct stat st;
					if (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
						suffix = '/';
				}
				buffer = insert_at(buffer, &bufsize, &position, &suffix, 1);
				tab_repeat = false;
			} else {
				char lcp[PATH_MAX];
				longest_common_prefix(matches, count, lcp, sizeof(lcp));

				if (strlen(lcp) > strlen(typed)) {
					const char *remainder = lcp + strlen(typed);
					buffer = insert_at(buffer, &bufsize, &position, remainder,
									   strlen(remainder));
					snprintf(next_token, sizeof(next_token), "%s%s", token,
							 remainder);
					tab_repeat = true;
				} else if (tab_repeat && strcmp(last_tab_token, token) == 0) {
					if (view.rows - 1 - view.cursor_row > 0)
						printf("\033[%dB",
							   view.rows - 1 - view.cursor_row); // move down
					print_matches(matches, count);
					view.rows = 1;
					view.cursor_row = 0;
				} else {
					tab_repeat = true;
				}
			}

			snprintf(last_tab_token, sizeof(last_tab_token), "%s", next_token);
			free_str_array(matches, count);
			break;
		}

		case 18: {
			char *sel = histgrep_pick();

			if (sel) {
				size_t len = strlen(sel);

				if (len + 1 >= bufsize) {
					bufsize = len + 1 + RL_BUFSIZE;
					buffer = memrealloc(buffer, bufsize);
				}
				memcpy(buffer, sel, len + 1);
				position = len;
				free(sel);
			}
			break;
		}

		case 27:
			switch (read_escape()) {
			case KEY_UP: {
				char *hist = read_command(1);

				if (hist) {
					buffer = set_buffer(buffer, &bufsize, hist);
					position = strlen(buffer);
				}
				break;
			}
			case KEY_DOWN: {
				char *hist = read_command(0);

				if (hist) {
					buffer = set_buffer(buffer, &bufsize, hist);
					position = strlen(buffer);
				} else {
					buffer[0] = '\0';
					position = 0;
				}
				break;
			}
			case KEY_RIGHT:
				if (can_accept)
					buffer = accept_suggestion(buffer, &bufsize, &position,
											   sugg, false);
				else
					position = next_char(buffer, position, buf_len);
				break;
			case KEY_LEFT:
				position = prev_char(buffer, position);
				break;
			case KEY_PASTE: {
				char *text = read_paste();

				buffer =
					insert_at(buffer, &bufsize, &position, text, strlen(text));
				free(text);
				break;
			}
			case KEY_NEWLINE:
				buffer = insert_at(buffer, &bufsize, &position, "\n", 1);
				break;
			case KEY_HOME:
				position = 0;
				break;
			case KEY_END:
				if (can_accept)
					buffer = accept_suggestion(buffer, &bufsize, &position,
											   sugg, false);
				else
					position = buf_len;
				break;
			case KEY_DELETE:
				if (position < buf_len) {
					int end = next_char(buffer, position, buf_len);

					memmove(&buffer[position], &buffer[end], buf_len - end + 1);
				}
				break;
			case KEY_WORD_LEFT:
				position = word_left(buffer, position);
				break;
			case KEY_WORD_RIGHT:
				if (can_accept)
					buffer = accept_suggestion(buffer, &bufsize, &position,
											   sugg, true);
				else
					position = word_right(buffer, position, buf_len);
				break;
			}
			break;

		default:
			if (c > 31 && c < 127) {
				if (position == buf_len) {
					buffer[position] = c;
					buffer[position + 1] = '\0';
				} else {
					memmove(&buffer[position + 1], &buffer[position],
							buf_len - position + 1);
					buffer[position] = c;
				}
				position++;
			} else if (c >= 0xC2 && c <= 0xF4) {
				char seq[4];
				int len = utf8_seq_len(c), k;

				seq[0] = c;
				for (k = 1; k < len; k++) {
					int d = getchar();

					if (d == EOF)
						exit(EXIT_SUCCESS);
					if ((d & 0xC0) != 0x80) {
						ungetc(d, stdin);
						break;
					}
					seq[k] = d;
				}
				if (k == len)
					buffer = insert_at(buffer, &bufsize, &position, seq, len);
			}
		}

		buf_len = strlen(buffer);
		sugg = (position == buf_len && buf_len > 0) ? suggest_for(buffer, cwd)
													: NULL;
		render(prompt, buffer, position, sugg ? sugg + buf_len : NULL, &view,
			   paths);

		if ((strlen(buffer) + 1) >= bufsize) {
			bufsize += RL_BUFSIZE;
			buffer = memrealloc(buffer, bufsize);
		}
	}
}

void command_loop(char **paths)
{
	char *line;
	int status = 1;

	while (status) {
		paths = refresh_path_variable(paths);
		reap_children();
		time_t t = time(NULL);
		struct tm *current_time = localtime(&t);
		char timestr[256];
		if (strftime(timestr, sizeof(timestr), "[%H:%M:%S]", current_time) == 0)
			return;
		char cwd[PATH_MAX];
		if (getcwd(cwd, PATH_MAX) == NULL)
			return;
		char *home = getenv("HOME");

		int i = 0, j = 0;
		if (home && home[0] != '\0') {
			size_t home_len = strlen(home);
			if (strncmp(cwd, home, home_len) == 0 &&
				(cwd[home_len] == '/' || cwd[home_len] == '\0')) {
				cwd[j++] = '~';
				i += home_len;
			}
		}
		while (cwd[i] != '\0')
			cwd[j++] = cwd[i++];
		cwd[j] = '\0';

		/* Blue time string, pink time, teal arrow */
		char *git_info = get_git_info();
		const char *git_pre = git_info ? "\033[31m[" : "";
		const char *git_post = git_info ? "]" : "";
		const char *prompt_fmt = "\033[34m%s \033[35m[%s] %s%s%s \033[36m> ";
		int prompt_size = snprintf(NULL, 0, prompt_fmt, timestr, cwd, git_pre,
								   git_info ? git_info : "", git_post) +
						  1;
		char *prompt = memalloc(prompt_size);
		snprintf(prompt, prompt_size, prompt_fmt, timestr, cwd, git_pre,
				 git_info ? git_info : "", git_post);
		free(git_info);

		cmd_count = 0;
		line = readline(paths, prompt);
		free(prompt);
		if (line == NULL) {
			printf("\n");
			continue;
		}

		const char *p = line, *start = line;
		char *cmd;

		while (status && status != SYNTAX_ERROR &&
			   (cmd = next_command(&p)) != NULL) {
			struct timespec t0, t1;

			/* only sh knows where an if or a loop ends, give it the rest */
			if (needs_sh(cmd)) {
				free(cmd);
				cmd = dup_str(start + strspn(start, "\n"));
				p += strlen(p);
			}
			start = p;
			if (getcwd(cwd, sizeof(cwd)) == NULL)
				cwd[0] = '\0';
			save_command_history(cmd);
			clock_gettime(CLOCK_MONOTONIC, &t0);
			status = execute_line(cmd);
			clock_gettime(CLOCK_MONOTONIC, &t1);
			runlog_append(cmd,
						  (t1.tv_sec - t0.tv_sec) * 1000 +
							  (t1.tv_nsec - t0.tv_nsec) / 1000000,
						  last_exit_code, cwd);
			free(cmd);
		}
		free(line);
	}
	/* not the caller's to free, refresh_path_variable replaces it */
	free_paths(paths);
}

void quit_sig(int sig)
{
	(void)sig;
	exit(EXIT_SUCCESS);
}

void cleanup_terminal(void)
{
	change_terminal_attribute(0);
	printf("\033[?2004l\033[?25h\n"); // show cursor
	fflush(stdout);
}

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	if (!setlocale(LC_CTYPE, "") || MB_CUR_MAX == 1)
		setlocale(LC_CTYPE, "C.UTF-8");
	// setup
	atexit(cleanup_terminal);
	signal(SIGINT, SIG_IGN);
	signal(SIGQUIT, SIG_IGN);
	signal(SIGTERM, quit_sig);
	jobs_init();
	check_history_file();
	load_rc();
	char **paths = setup_path_variable();
	change_terminal_attribute(1);

	command_loop(paths);

	// cleanup
	cache_clear();
	return EXIT_SUCCESS;
}
