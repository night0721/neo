#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <signal.h>
#include <wchar.h>

#define MAX_LINES 100000
#define MAX_LEN 4096
#define MAX_QUERY 128
#define TAB_WIDTH 8

#define RESET  "\033[0m"
#define RED    "\033[38;2;243;139;168m"
#define GREEN  "\033[38;2;116;199;236m"
#define WHITE  "\033[37m"
#define ORANGE "\033[38;2;250;179;135m"

typedef struct {
	int idx, score, pos[MAX_QUERY];
} match_t;

struct {
	char **lines;
	match_t *matches;
	char query[MAX_QUERY];
	int nlines, nmatches, qlen, sel, rows, cols, tty_fd;
	struct termios orig;
} e;

volatile sig_atomic_t resized;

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

void cleanup(int sig)
{
	(void)sig;
	const char seq[] = RESET "\033[?25h\033[?7h\033[2J\033[H";
	write_all(seq, sizeof(seq) - 1);
	tcsetattr(e.tty_fd, TCSAFLUSH, &e.orig);
	if (sig == 0) {
		return;
	}
	exit(sig ? 1 : 0);
}

void on_resize(int sig)
{
	(void)sig;
	resized = 1;
}

void get_size()
{
	struct winsize ws = {0};
	ioctl(e.tty_fd, TIOCGWINSZ, &ws);
	e.rows = ws.ws_row ? ws.ws_row : 24;
	e.cols = ws.ws_col ? ws.ws_col : 80;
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
 * Fuzzy match scoring function
 */
int fzy_score(const char *n, const char *h, int *pos)
{
	int ni = 0, hi = 0, score = 0, last_hi = -1;
	int nlen = strlen(n), hlen = strlen(h);
	while (ni < nlen && hi < hlen) {
		int esc = esc_len(h + hi);
		if (esc) {
			hi += esc;
			continue;
		}
		if (tolower((unsigned char)h[hi]) == tolower((unsigned char)n[ni])) {
			int s = 10;
			if (hi == 0 || strchr("/._- ", h[hi-1])) s += 30;
			if (last_hi != -1 && hi == last_hi + 1) s += 50;
			else if (last_hi != -1) s -= (hi - last_hi) * 2;
			score += s;
			pos[ni] = hi;
			last_hi = hi;
			ni++;
		}
		hi++;
	}
	if (ni == nlen && nlen > 0) return score - pos[0];
	return -1000000;
}

int cmp_match(const void *a, const void *b)
{
	return ((match_t *)b)->score - ((match_t *)a)->score;
}

void update()
{
	e.nmatches = 0;
	for (int i = 0; i < e.nlines; i++) {
		int p[MAX_QUERY], s = (e.qlen == 0) ? 0 : fzy_score(e.query, e.lines[i], p);
		if (s > -1000000) {
			e.matches[e.nmatches].idx = i;
			e.matches[e.nmatches].score = s;
			if (e.qlen > 0) memcpy(e.matches[e.nmatches].pos, p, sizeof(int) * e.qlen);
			e.nmatches++;
		}
	}
	if (e.qlen > 0) qsort(e.matches, e.nmatches, sizeof(match_t), cmp_match);
}

/*
 * Print s using at most width columns, highlighting the bytes listed in pos
 */
void put_text(FILE *f, const char *s, int width, const int *pos, int npos)
{
	int col = 0, pi = 0, i = 0, len = strlen(s), coloured = 0;
	while (i < len) {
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
		size_t r = mbrtowc(&wc, s + i, len - i, &st);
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
	char *buf = NULL;
	size_t n = 0;
	int vis_rows = e.rows - 2; /* 1 for query, 1 for padding/status */
	int start = 0;
	FILE *f = open_memstream(&buf, &n);
	if (!f) return;

	/* Simple scrolling: keep selection in view */
	if (e.sel >= vis_rows) start = e.sel - vis_rows + 1;

	/* Clear and draw prompt, saving the cursor position at its end */
	fputs("\033[H\033[J\033[?7l\033[?25l" GREEN ">" RESET " ", f);
	put_text(f, e.query, e.cols - 3, NULL, 0);
	fputs("\0337\r\n", f);

	for (int i = start; i < start + vis_rows && i < e.nmatches; i++) {
		match_t *m = &e.matches[i];
		fputs((i == e.sel) ? RED ">" RESET " " : "  ", f);
		put_text(f, e.lines[m->idx], e.cols - 2, m->pos, e.qlen);
		fputs("\r\n", f);
	}
	/* Put the cursor back at the end of the query */
	fputs("\0338\033[?25h", f);
	if (fclose(f) == 0) write_all(buf, n);
	free(buf);
}

int main()
{
	char line[MAX_LEN];
	setlocale(LC_CTYPE, "");
	if (MB_CUR_MAX == 1) setlocale(LC_CTYPE, "C.UTF-8");

	e.lines = malloc(sizeof(char *) * MAX_LINES);
	while (e.nlines < MAX_LINES && fgets(line, sizeof(line), stdin)) {
		line[strcspn(line, "\n")] = 0;
		e.lines[e.nlines++] = strdup(line);
	}

	e.tty_fd = open("/dev/tty", O_RDWR);
	tcgetattr(e.tty_fd, &e.orig);
	struct termios raw = e.orig;
	raw.c_lflag &= ~(ECHO | ICANON);
	tcsetattr(e.tty_fd, TCSAFLUSH, &raw);

	get_size();
	e.matches = malloc(sizeof(match_t) * e.nlines);

	signal(SIGINT, cleanup);
	/* No SA_RESTART, so that a resize interrupts read() */
	struct sigaction sa = {0};
	sa.sa_handler = on_resize;
	sigaction(SIGWINCH, &sa, NULL);
	update(); draw();

	char c;
	for (;;) {
		ssize_t r = read(e.tty_fd, &c, 1);
		if (resized) {
			resized = 0;
			get_size();
			draw();
		}
		if (r < 0 && errno == EINTR) continue;
		if (r != 1) break;
		if (c == 27) {
			char seq[2];
			if (read(e.tty_fd, seq, 2) < 2) continue;
			if (seq[1] == 'A') { if (e.sel > 0) e.sel--; }
			else if (seq[1] == 'B') { if (e.sel < e.nmatches - 1) e.sel++; }
		} else if (c == 127 || c == 8) {
			/* Remove a whole UTF-8 character, not just its last byte */
			while (e.qlen > 0 && (e.query[e.qlen - 1] & 0xc0) == 0x80) e.qlen--;
			if (e.qlen > 0) e.qlen--;
			e.query[e.qlen] = 0;
			e.sel = 0; update();
		} else if (c == '\r' || c == '\n') {
			char *res = (e.nmatches > 0) ? strdup(e.lines[e.matches[e.sel].idx]) : NULL;
			cleanup(0);
			if (res) printf("%s\n", res);
			return 0;
		} else if (((c & 0x80) || isprint((unsigned char)c)) && e.qlen < MAX_QUERY - 1) {
			e.query[e.qlen++] = c;
			e.query[e.qlen] = 0;
			e.sel = 0; update();
		}
		draw();
	}
	cleanup(0);
	return 0;
}
