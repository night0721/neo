#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <wchar.h>

#define BLOCK_SIZE (1 << 20)
#define FRAME_MS 50 /* Time between redraws while input is loading */
#define MAX_QUERY 128
#define MAX_SCORE (MAX_QUERY * 90)
#define MIN_SCORE -32768
#define TAB_WIDTH 8

#define RESET  "\033[0m"
#define RED    "\033[38;2;243;139;168m"
#define GREEN  "\033[38;2;116;199;236m"
#define WHITE  "\033[37m"
#define ORANGE "\033[38;2;250;179;135m"

typedef struct {
	int idx, score;
} match_t;

struct {
	char **lines;
	match_t *matches; /* In input order */
	int *order; /* Line numbers of the matches, best first */
	char query[MAX_QUERY];
	char matched[MAX_QUERY]; /* The query that matches belongs to */
	int nlines, nmatches, nscanned, qlen, sel, rows, cols, tty_fd;
	int cur; /* Where in the query to type */
	int loading, redraw;
	struct termios orig;
} e = { .tty_fd = -1 };

unsigned char lower[256];
volatile sig_atomic_t resized, suspended, quit;

void write_all(const char *s, size_t n)
{
	while (n > 0) {
		ssize_t w = write(e.tty_fd, s, n);
		if (w < 0) {
			if (errno == EINTR) continue;
			return;
		}
		s += w;
		n -= w;
	}
}

void enter_screen()
{
	const char seq[] = "\033[?1049h";
	struct termios raw = e.orig;
	raw.c_lflag &= ~(ECHO | ICANON);
	tcsetattr(e.tty_fd, TCSAFLUSH, &raw);
	write_all(seq, sizeof(seq) - 1);
	e.redraw = 1;
}

void leave_screen()
{
	/* Erase first, for terminals without an alternate screen */
	const char seq[] = RESET "\033[H\033[J\033[?25h\033[?7h\033[?1049l";
	write_all(seq, sizeof(seq) - 1);
	tcsetattr(e.tty_fd, TCSAFLUSH, &e.orig);
}

void on_signal(int sig)
{
	if (sig == SIGWINCH) resized = 1;
	else if (sig == SIGTSTP) suspended = 1;
	else quit = 1;
}

void *xrealloc(void *p, size_t size)
{
	p = realloc(p, size);
	if (!p) {
		leave_screen();
		fputs("neo: out of memory\n", stderr);
		exit(1);
	}
	return p;
}

long long now_ms()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

void get_size()
{
	struct winsize ws = {0};
	ioctl(e.tty_fd, TIOCGWINSZ, &ws);
	e.rows = ws.ws_row ? ws.ws_row : 24;
	e.cols = ws.ws_col ? ws.ws_col : 80;
}

void add_line(char *line)
{
	static size_t cap;
	if ((size_t)e.nlines == cap) {
		cap = cap ? cap * 2 : 1024;
		e.lines = xrealloc(e.lines, cap * sizeof(*e.lines));
		e.matches = xrealloc(e.matches, cap * sizeof(*e.matches));
		e.order = xrealloc(e.order, cap * sizeof(*e.order));
	}
	e.lines[e.nlines++] = line;
}

/*
 * Do one read from stdin and add the lines it completes. They are not copied
 * but point into the block, so a block with lines in it has to stay in place
 */
void load()
{
	static char *block;
	static size_t size, len, start; /* start of the unfinished last line */

	if (len == size) {
		size_t part = len - start;
		size = part * 2 > BLOCK_SIZE ? part * 2 : BLOCK_SIZE;
		if (start == 0) {
			block = xrealloc(block, size + 1);
		} else {
			char *next = xrealloc(NULL, size + 1);
			memcpy(next, block + start, part);
			block = next;
			start = 0;
			len = part;
		}
	}

	ssize_t r = read(STDIN_FILENO, block + len, size - len);
	if (r < 0 && (errno == EINTR || errno == EAGAIN)) return;
	if (r <= 0) {
		block[len] = 0;
		if (len > start) add_line(block + start);
		e.loading = 0;
		return;
	}

	char *p = block + len, *nl;
	len += r;
	while ((nl = memchr(p, '\n', block + len - p))) {
		*nl = 0;
		add_line(block + start);
		p = nl + 1;
		start = p - block;
	}
}

/*
 * Length of the CSI escape sequence (e.g. a colour) at s, 0 if there is none
 */
int esc_len(const char *s)
{
	int i = 2;
	if (s[0] != '\033' || s[1] != '[') return 0;
	while (s[i] >= 0x20 && s[i] <= 0x3f) i++;
	return (s[i] >= 0x40 && s[i] <= 0x7e) ? i + 1 : 0;
}

/*
 * Fuzzy match n in h. Returns 0 if it doesn't match, otherwise sets score and,
 * unless pos is NULL, the position of each matched byte
 */
int fzy_score(const char *n, const char *h, int *score, long *pos)
{
	long hi, s = 0, first = 0, last_hi = -1;
	int ni = 0, esc;
	unsigned char c, want = lower[(unsigned char)n[0]];

	for (hi = 0; want && (c = h[hi]); hi++) {
		if (c == '\033' && (esc = esc_len(h + hi))) {
			hi += esc - 1;
			continue;
		}
		if (lower[c] != want) continue;

		s += 10;
		if (hi == 0 || strchr("/._- ", h[hi-1])) s += 30;
		if (last_hi == -1) first = hi;
		else if (hi == last_hi + 1) s += 50;
		else s -= (hi - last_hi) * 2;
		if (pos) pos[ni] = hi;
		last_hi = hi;
		want = lower[(unsigned char)n[++ni]];
	}
	if (want) return 0;
	s -= first;
	*score = s < MIN_SCORE ? MIN_SCORE : s;
	return 1;
}

/*
 * Counting sort, which leaves equal scores in input order
 */
void sort_matches()
{
	static int count[MAX_SCORE - MIN_SCORE + 1];
	int total = 0;
	memset(count, 0, sizeof(count));
	for (int i = 0; i < e.nmatches; i++) count[MAX_SCORE - e.matches[i].score]++;
	for (int i = 0; i <= MAX_SCORE - MIN_SCORE; i++) {
		int n = count[i];
		count[i] = total;
		total += n;
	}
	for (int i = 0; i < e.nmatches; i++)
		e.order[count[MAX_SCORE - e.matches[i].score]++] = e.matches[i].idx;
}

/*
 * Bring the matches up to date with the query. Lines that arrived since the
 * last time are only looked at if the query changed or new_lines is set
 */
void update(int new_lines)
{
	int score, selected = -1;
	if (strcmp(e.query, e.matched)) {
		int n = 0;
		if (strncmp(e.query, e.matched, strlen(e.matched)) == 0) {
			/* Only added to: what didn't match before won't match now */
			for (int i = 0; i < e.nmatches; i++) {
				int idx = e.matches[i].idx;
				if (fzy_score(e.query, e.lines[idx], &score, NULL))
					e.matches[n++] = (match_t){ idx, score };
			}
		} else {
			e.nscanned = 0;
		}
		e.nmatches = n;
		strcpy(e.matched, e.query);
	} else {
		if (!new_lines || e.nscanned == e.nlines) return;
		/* Don't let better matches move a selection made by the user */
		if (e.sel > 0) selected = e.order[e.sel];
	}

	for (; e.nscanned < e.nlines; e.nscanned++) {
		if (fzy_score(e.query, e.lines[e.nscanned], &score, NULL))
			e.matches[e.nmatches++] = (match_t){ e.nscanned, score };
	}
	sort_matches();
	if (selected != -1) while (e.order[e.sel] != selected) e.sel++;
}

/*
 * Print s using at most width columns, highlighting the bytes listed in pos
 */
void put_text(FILE *f, const char *s, int width, const long *pos, int npos)
{
	long i = 0;
	int col = 0, pi = 0, coloured = 0;
	if (width < 0) width = 0;
	while (s[i]) {
		int n = esc_len(s + i);
		if (n) {
			/* Keep colours, drop sequences that would move the cursor */
			if (s[i + n - 1] == 'm') {
				fwrite(s + i, 1, n, f);
				coloured = 1;
			}
			i += n;
			continue;
		}

		wchar_t wc;
		mbstate_t st = {0};
		const char *out = s + i;
		int outlen, w;
		size_t r = mbrtowc(&wc, s + i, strnlen(s + i, MB_CUR_MAX), &st);
		if (r == (size_t)-1 || r == (size_t)-2) {
			n = 1;
			w = -1;
		} else {
			n = r;
			w = wcwidth(wc);
		}
		outlen = n;
		if (s[i] == '\t') {
			out = "        ";
			outlen = w = TAB_WIDTH - col % TAB_WIDTH;
			if (w > width - col) outlen = w = width - col;
		} else if (s[i] == '\r') {
			outlen = w = 0;
		} else if (w < 0) {
			/* Invalid or unprintable */
			out = "?";
			outlen = w = 1;
		}
		if (col + w > width) break;

		int hl = 0;
		while (pi < npos && pos[pi] < i + n) {
			hl = 1;
			pi++;
		}
		if (hl) fputs(ORANGE, f);
		fwrite(out, 1, outlen, f);
		if (hl) fputs(RESET, f);
		col += w;
		i += n;
		if (col >= width && s[i] != '\033') break;
	}
	if (coloured) fputs(RESET, f);
}

void draw()
{
	static char *shown;
	static size_t nshown;
	char *buf = NULL;
	size_t n = 0;
	int vis_rows = e.rows - 2; /* 1 for query, 1 for padding/status */
	int start = 0;
	FILE *f = open_memstream(&buf, &n);
	if (!f) return;

	/* Simple scrolling: keep selection in view */
	if (e.sel >= vis_rows) start = e.sel - vis_rows + 1;

	/* Clear and draw prompt, up to the cursor first to save its position */
	char head[MAX_QUERY];
	memcpy(head, e.query, e.cur);
	head[e.cur] = 0;
	fputs("\033[H\033[J\033[?7l\033[?25l" GREEN ">" RESET " ", f);
	put_text(f, head, e.cols - 3, NULL, 0);
	fputs("\0337\r\033[2C", f);
	put_text(f, e.query, e.cols - 3, NULL, 0);
	fputs("\r\n", f);

	for (int i = start; i < start + vis_rows && i < e.nmatches; i++) {
		char *line = e.lines[e.order[i]];
		long pos[MAX_QUERY];
		int score;
		fzy_score(e.matched, line, &score, pos);
		fputs((i == e.sel) ? RED ">" RESET " " : "  ", f);
		put_text(f, line, e.cols - 2, pos, strlen(e.matched));
		fputs("\r\n", f);
	}
	/* Put the cursor back in the query */
	fputs("\0338\033[?25h", f);
	fclose(f);

	/* Most redraws while loading change nothing on the screen */
	if (e.redraw || n != nshown || memcmp(buf, shown, n)) write_all(buf, n);
	e.redraw = 0;
	free(shown);
	shown = buf;
	nshown = n;
}

/*
 * Start of the UTF-8 character before or after position i in the query
 */
int prev_char(int i)
{
	if (i > 0) i--;
	while (i > 0 && (e.query[i] & 0xc0) == 0x80) i--;
	return i;
}

int next_char(int i)
{
	if (i < e.qlen) i++;
	while (i < e.qlen && (e.query[i] & 0xc0) == 0x80) i++;
	return i;
}

/*
 * Returns 1 when the user has made a choice
 */
int handle_key(char c)
{
	static int esc; /* Bytes seen of an escape sequence */
	if (esc == 1) {
		esc = 2;
	} else if (esc == 2) {
		/* Skip parameters, like the ones sent when ctrl is held */
		if (c >= 0x20 && c <= 0x3f) return 0;
		esc = 0;
		update(0);
		if (c == 'A') { if (e.sel > 0) e.sel--; }
		else if (c == 'B') { if (e.sel < e.nmatches - 1) e.sel++; }
		else if (c == 'C') e.cur = next_char(e.cur);
		else if (c == 'D') e.cur = prev_char(e.cur);
	} else if (c == 27) {
		esc = 1;
	} else if (c == 127 || c == 8) {
		int to = prev_char(e.cur);
		memmove(e.query + to, e.query + e.cur, e.qlen - e.cur + 1);
		e.qlen -= e.cur - to;
		e.cur = to;
		e.sel = 0;
	} else if (c == '\r' || c == '\n') {
		/* Choose from what is on the screen, if there is anything */
		update(e.nmatches == 0);
		return e.nmatches > 0 || !e.loading;
	} else if (((c & 0x80) || isprint((unsigned char)c)) && e.qlen < MAX_QUERY - 1) {
		memmove(e.query + e.cur + 1, e.query + e.cur, e.qlen - e.cur + 1);
		e.query[e.cur++] = c;
		e.qlen++;
		e.sel = 0;
	}
	return 0;
}

int main()
{
	setlocale(LC_CTYPE, "");
	if (MB_CUR_MAX == 1) setlocale(LC_CTYPE, "C.UTF-8");
	for (int i = 0; i < 256; i++) lower[i] = tolower(i);

	/* Lines typed on the terminal have to be complete before it is taken over */
	e.loading = fcntl(STDIN_FILENO, F_GETFD) != -1;
	while (e.loading && isatty(STDIN_FILENO)) load();

	e.tty_fd = open("/dev/tty", O_RDWR);
	if (e.tty_fd < 0) {
		perror("neo: /dev/tty");
		return 1;
	}
	tcgetattr(e.tty_fd, &e.orig);

	/* Signals only arrive during pselect(), so they can't be missed */
	const int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGTSTP, SIGWINCH };
	struct sigaction sa = {0};
	sigset_t blocked, unblocked;
	sa.sa_handler = on_signal;
	sigemptyset(&blocked);
	for (int i = 0; i < 5; i++) {
		sigaddset(&blocked, sigs[i]);
		sigaction(sigs[i], &sa, NULL);
	}
	sigprocmask(SIG_BLOCK, &blocked, &unblocked);

	enter_screen();
	get_size();
	draw();

	long long drawn = now_ms(), due = 0; /* When to redraw, -1 for never */
	for (;;) {
		fd_set fds;
		struct timespec wait = {0};
		if (due > now_ms()) wait.tv_nsec = (due - now_ms()) * 1000000;
		FD_ZERO(&fds);
		FD_SET(e.tty_fd, &fds);
		if (e.loading) FD_SET(STDIN_FILENO, &fds);
		if (pselect(e.tty_fd + 1, &fds, NULL, NULL, due < 0 ? NULL : &wait, &unblocked) < 0) {
			if (errno != EINTR) break;
			FD_ZERO(&fds);
		}

		if (quit) {
			leave_screen();
			return 1;
		}
		if (suspended) {
			suspended = 0;
			leave_screen();
			raise(SIGSTOP);
			enter_screen();
			resized = 1;
		}
		if (resized) {
			resized = 0;
			get_size();
			e.redraw = 1;
			due = 0;
		}

		/* Take all pending keys before doing the work for them */
		if (FD_ISSET(e.tty_fd, &fds)) {
			char c;
			if (read(e.tty_fd, &c, 1) != 1) break;
			if (handle_key(c)) {
				leave_screen();
				if (e.nmatches > 0) puts(e.lines[e.order[e.sel]]);
				return 0;
			}
			due = 0;
			continue;
		}
		if (FD_ISSET(STDIN_FILENO, &fds)) {
			load();
			if (!e.loading) due = 0;
			else if (due < 0) due = drawn + FRAME_MS;
		}
		if (due >= 0 && now_ms() >= due) {
			update(1);
			draw();
			drawn = now_ms();
			due = -1;
		}
	}
	leave_screen();
	return 0;
}
