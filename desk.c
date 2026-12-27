/* See LICENSE file for copyright and license details.
 *
 * desk - widgets on the Wayland desktop. A widget is what a command
 * prints, in a dark box under the windows, as big as the text. The
 * widgets are the lines of ~/.config/desk/widgets. `desk edit` puts them
 * over everything to drag them around, with guides that pull them to the
 * edges and the middle of the screen, like in an image editor; there
 * widgets are also added, changed and deleted.
 * Font, colours, sizes: config.h.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <cairo.h>
#include <pango/pangocairo.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include "config.h"

#define LEN(a)  (sizeof(a) / sizeof((a)[0]))
#define MAXW    64
#define MAXOUT  16
#define MAXOUTB (256 * 1024) /* what a command may print */
#define ERRLINES 3           /* the end of what a command complains about */
#define ERRCOLS 80
#define MAXCMD  4096         /* a command, with its end */
#define MAXROWS 300          /* a growing screen */
#define MAXCOLS 400
#define WIDE    0xffffffffu  /* a cell that is the right half of a wide character */

enum {
	T = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP,
	B = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
	L = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT,
	R = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
};

static const struct { const char *name; unsigned a; } anchors[] = {
	{ "top-left", T | L },    { "top", T },       { "top-right", T | R },
	{ "left", L },            { "center", 0 },    { "right", R },
	{ "bottom-left", B | L }, { "bottom", B },    { "bottom-right", B | R },
};

typedef struct {
	struct wl_buffer *wb;
	cairo_surface_t *cs;
	void *data;
	size_t size;
	int w, h;
	bool busy;
} Buf;

/* a layer surface: a widget, or the edit layer of one output */
typedef struct {
	struct wl_surface *s;
	struct zwlr_layer_surface_v1 *ls;
	Buf buf[2];
	int w, h, scale;
	bool configured, dirty;
	struct wl_callback *frame; /* drawn, and not shown yet */
	void (*paint)(void *owner, cairo_t *cr, int w, int h);
	void *owner;
} Surf;

typedef struct {
	struct wl_output *wo;
	uint32_t gid;
	char name[64];
	int scale;
	bool known;              /* its name has come */
	Surf edit;
} Output;

typedef struct {
	uint32_t ch;             /* a code point; 0 = nothing there */
	int32_t fg, bg;          /* 0xRRGGBB; -1 = the box's own */
	bool bold, rev;
} Cell;

typedef struct {
	Cell *c;
	int rows, cols;
	bool fixed;              /* a terminal of a set size; else it grows */
	int y, x, sy, sx;        /* the cursor and the saved one */
	int top, bot;            /* the rows that scroll */
	Cell pen;                /* how what comes next looks */
	uint32_t last;           /* the last character, for "repeat it" */
	bool lines;              /* letters are line drawing now: lqqk is a corner of a box */
	char part[64];           /* an escape or a character cut by the end of a read */
	size_t npart;
} Term;

typedef struct {
	int line;                /* its line in the file */
	char name[64], output[64];
	char *cmd;
	unsigned anchor;         /* the edges it keeps to; none on an axis = the middle */
	int mx, my;              /* how far from those edges */
	int every;               /* run again after so many seconds; 0 = once */
	int tcols, trows;        /* `term`: runs in a terminal this big; 0 = a command that ends */
	Term term;               /* what it printed, as a terminal shows it */
	bool changed;            /* a `term` one drew something */
	char *text;              /* the screen as text, and its colours */
	PangoAttrList *attrs;    /* the colours */
	int w, h;                /* the box */
	pid_t pid;
	int fd;
	char *out;
	size_t outlen;
	int efd[2];              /* its stderr: a pipe that stays from run to run; -1 = none yet */
	char err[1024];          /* the end of it */
	size_t errlen;
	time_t next;             /* when to run it; 1 = now, 0 = not again */
	bool again;              /* `desk run` came while it was running */
	Output *on;
	Surf surf;
} Widget;

static struct wl_display *dpy;
static struct wl_registry *reg;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *layer;
static struct wl_seat *seat;
static struct wl_pointer *ptr;
static struct wl_keyboard *kbd;
static struct wl_cursor_theme *ctheme;
static struct wl_surface *csurf;

static Output outs[MAXOUT];
static int nouts;
static bool started, rebuild;

static Widget ws[MAXW];
static int nws;
static char **lines;
static int nlines;
static char cfgpath[PATH_MAX];
static struct stat seen; /* the file as it was read or written last */

static PangoFontDescription *fdesc, *ldesc;
static cairo_t *mcr; /* for measuring */

/* edit mode */
static bool editing;
static Output *pout;      /* the output the pointer is on */
static double px, py;
static uint32_t pserial;
static Widget *sel;
static bool dragging, moved; /* moved: it is a drag, not a click */
static double offx, offy;
static int dragx, dragy, snapx = -1, snapy = -1;
static bool shift, ctrl;
static int rep_fd = -1, rep_rate = 25, rep_delay = 600; /* a held key, as the compositor says */
static uint32_t rep_key;
static uint32_t lastclick;
static Widget *lastw;

static char note[PATH_MAX + 200]; /* instead of the keys: why it was not saved */

/* typing a command: n a new widget, e (or a double click) the chosen one */
static bool typing;
static Widget *target;    /* NULL: a new one */
static Output *tout;      /* where a new one goes */
static int field;         /* 0 the command, 1 every how many seconds, 2 the terminal size */
static char ibuf[3][MAXCMD];

static struct xkb_context *xctx;
static struct xkb_keymap *xkm;
static struct xkb_state *xst;

/* ---------------------------------------------------------------- util */

static void
die(const char *fmt, ...)
{
	va_list ap;
	fputs("desk: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

static void *
xmalloc(size_t n)
{
	void *p = malloc(n ? n : 1);
	if (!p)
		die("out of memory");
	return p;
}

static char *
xstrdup(const char *s)
{
	char *p = strdup(s);
	if (!p)
		die("out of memory");
	return p;
}

static void
setcol(cairo_t *cr, unsigned c, double a)
{
	cairo_set_source_rgba(cr, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0, a);
}

/* ------------------------------------------------------------- colours */

static unsigned
xterm256(int n)
{
	static const int lv[] = { 0, 95, 135, 175, 215, 255 };
	if (n < 16)
		return ansi[n];
	if (n < 232) {
		n -= 16;
		return (unsigned)lv[n / 36] << 16 | (unsigned)lv[n / 6 % 6] << 8 | (unsigned)lv[n % 6];
	}
	n = 8 + (n - 232) * 10;
	return (unsigned)n << 16 | (unsigned)n << 8 | (unsigned)n;
}

static void
addattr(PangoAttrList *al, PangoAttribute *a, size_t from, size_t to)
{
	a->start_index = from;
	a->end_index = to;
	pango_attr_list_insert(al, a);
}

/* ------------------------------------------------------------ terminal */

/* A command's output is played onto a screen of cells, like in a
 * terminal: colours, the cursor moving about (pfetch, fastfetch put their
 * text next to the logo that way), clearing. A command that ends draws on
 * a screen that grows as it needs; a `term` widget runs in a terminal of
 * its own size and keeps redrawing it (tty-clock). */

static void
term_free(Term *t)
{
	free(t->c);
	memset(t, 0, sizeof *t);
}

static void
term_reset(Term *t, int rows, int cols, bool fixed)
{
	term_free(t);
	t->fixed = fixed;
	t->pen = (Cell){ .fg = -1, .bg = -1 };
	if (fixed) {
		t->rows = rows;
		t->cols = cols;
		t->c = xmalloc((size_t)rows * (size_t)cols * sizeof *t->c);
		for (int i = 0; i < rows * cols; i++)
			t->c[i] = (Cell){ .fg = -1, .bg = -1 };
	}
	t->bot = rows - 1;
}

/* the cell at y, x; a growing screen grows to it; NULL: off the screen */
static Cell *
cell(Term *t, int y, int x)
{
	if (y < 0 || x < 0)
		return NULL;
	if (t->fixed)
		return y < t->rows && x < t->cols ? &t->c[y * t->cols + x] : NULL;
	if (y >= MAXROWS || x >= MAXCOLS)
		return NULL;
	if (y >= t->rows || x >= t->cols) {
		int rows = y >= t->rows ? y + 16 : t->rows, cols = x >= t->cols ? x + 32 : t->cols;
		Cell *c;
		rows = rows > MAXROWS ? MAXROWS : rows;
		cols = cols > MAXCOLS ? MAXCOLS : cols;
		c = xmalloc((size_t)rows * (size_t)cols * sizeof *c);
		for (int i = 0; i < rows * cols; i++)
			c[i] = (Cell){ .fg = -1, .bg = -1 };
		for (int r = 0; r < t->rows; r++)
			memcpy(&c[r * cols], &t->c[r * t->cols], (size_t)t->cols * sizeof *c);
		free(t->c);
		t->c = c;
		t->rows = rows;
		t->cols = cols;
	}
	return &t->c[y * t->cols + x];
}

static void
erase(Term *t, int y, int x0, int x1)
{
	Cell blank = { .fg = -1, .bg = t->pen.bg };
	if (!t->fixed)
		x1 = x1 < t->cols ? x1 : t->cols;
	for (int x = x0 < 0 ? 0 : x0; x < x1; x++) {
		Cell *c = t->fixed || y < t->rows ? cell(t, y, x) : NULL;
		if (c)
			*c = blank;
	}
}

/* rows top..bot one up (n > 0) or down (n < 0); a fixed screen only */
static void
scroll(Term *t, int top, int bot, int n)
{
	for (; n > 0; n--) {
		memmove(&t->c[top * t->cols], &t->c[(top + 1) * t->cols], (size_t)(bot - top) * (size_t)t->cols * sizeof *t->c);
		erase(t, bot, 0, t->cols);
	}
	for (; n < 0; n++) {
		memmove(&t->c[(top + 1) * t->cols], &t->c[top * t->cols], (size_t)(bot - top) * (size_t)t->cols * sizeof *t->c);
		erase(t, top, 0, t->cols);
	}
}

static void
newline(Term *t)
{
	if (t->fixed && t->y == t->bot)
		scroll(t, t->top, t->bot, 1);
	else
		t->y++;
}

static void
put(Term *t, uint32_t ch)
{
	static const uint16_t drawing[] = { /* ` to ~ */
		0x25c6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0x00b0, 0x00b1,
		0x2424, 0x240b, 0x2518, 0x2510, 0x250c, 0x2514, 0x253c, 0x23ba,
		0x23bb, 0x2500, 0x23bc, 0x23bd, 0x251c, 0x2524, 0x2534, 0x252c,
		0x2502, 0x2264, 0x2265, 0x03c0, 0x2260, 0x00a3, 0x00b7,
	};
	int wide;
	Cell *c;
	if (t->lines && ch >= '`' && ch <= '~')
		ch = drawing[ch - '`'];
	wide = g_unichar_iswide(ch) ? 2 : 1;
	if (g_unichar_iszerowidth(ch))
		return;
	t->last = ch;
	if (t->fixed && t->x + wide > t->cols) {
		t->x = 0;
		newline(t);
	}
	if ((c = cell(t, t->y, t->x))) {
		*c = t->pen;
		c->ch = ch;
	}
	if (wide == 2 && (c = cell(t, t->y, t->x + 1))) {
		*c = t->pen;
		c->ch = WIDE; /* the right half of the one before */
	}
	t->x += wide;
}

static int32_t
sgrcolor(const int *v, int nv, int *k)
{
	if (*k + 2 < nv && v[*k + 1] == 5) {
		*k += 2;
		return (int32_t)xterm256(v[*k] & 255);
	}
	if (*k + 4 < nv && v[*k + 1] == 2) {
		*k += 4;
		return (v[*k - 2] & 255) << 16 | (v[*k - 1] & 255) << 8 | (v[*k] & 255);
	}
	return -1;
}

static void
sgr(Term *t, const int *v, int nv)
{
	Cell *p = &t->pen;
	for (int k = 0; k < nv; k++) {
		int a = v[k];
		if (a == 0)
			*p = (Cell){ .fg = -1, .bg = -1 };
		else if (a == 1)
			p->bold = true;
		else if (a == 22)
			p->bold = false;
		else if (a == 7)
			p->rev = true;
		else if (a == 27)
			p->rev = false;
		else if (a >= 30 && a <= 37)
			p->fg = (int32_t)ansi[a - 30];
		else if (a >= 90 && a <= 97)
			p->fg = (int32_t)ansi[a - 90 + 8];
		else if (a == 39)
			p->fg = -1;
		else if (a == 38)
			p->fg = sgrcolor(v, nv, &k);
		else if (a >= 40 && a <= 47)
			p->bg = (int32_t)ansi[a - 40];
		else if (a >= 100 && a <= 107)
			p->bg = (int32_t)ansi[a - 100 + 8];
		else if (a == 49)
			p->bg = -1;
		else if (a == 48)
			p->bg = sgrcolor(v, nv, &k);
	}
}

static void
csi(Term *t, char priv, const int *v, int nv, char f)
{
	int a = nv > 0 ? v[0] : 0, n = a > 0 ? a : 1, last = t->fixed ? t->rows - 1 : MAXROWS - 1;
	switch (f) {
	case 'm': sgr(t, v, nv > 0 ? nv : 1); return;
	case 'b': /* the last character again; return: the cursor may wait past the end of the row */
		for (n = n < MAXCOLS ? n : MAXCOLS; t->last && n > 0; n--)
			put(t, t->last);
		return;
	case 'A': t->y -= n; break;
	case 'B': case 'e': t->y += n; break;
	case 'C': case 'a': t->x += n; break;
	case 'D': t->x -= n; break;
	case 'E': t->y += n; t->x = 0; break;
	case 'F': t->y -= n; t->x = 0; break;
	case 'G': case '`': t->x = n - 1; break;
	case 'd': t->y = n - 1; break;
	case 'H': case 'f': t->y = n - 1; t->x = (nv > 1 && v[1] > 0 ? v[1] : 1) - 1; break;
	case 'J':
		if (a == 0)
			erase(t, t->y, t->x, t->fixed ? t->cols : MAXCOLS);
		for (int y = a == 0 ? t->y + 1 : 0; y < t->rows && (a != 1 || y < t->y); y++)
			erase(t, y, 0, t->cols);
		if (a == 1)
			erase(t, t->y, 0, t->x + 1);
		break;
	case 'K':
		erase(t, t->y, a == 0 ? t->x : 0, a == 1 ? t->x + 1 : t->fixed ? t->cols : MAXCOLS);
		break;
	case 'X': erase(t, t->y, t->x, t->x + n); break;
	case 'P': case '@':
		if (t->fixed && t->y < t->rows && t->x < t->cols) {
			Cell *row = &t->c[t->y * t->cols];
			int m = n < t->cols - t->x ? n : t->cols - t->x;
			if (f == 'P') {
				memmove(row + t->x, row + t->x + m, (size_t)(t->cols - t->x - m) * sizeof *row);
				erase(t, t->y, t->cols - m, t->cols);
			} else {
				memmove(row + t->x + m, row + t->x, (size_t)(t->cols - t->x - m) * sizeof *row);
				erase(t, t->y, t->x, t->x + m);
			}
		}
		break;
	case 'L': case 'M':
		if (t->fixed && t->y >= t->top && t->y <= t->bot)
			scroll(t, t->y, t->bot, f == 'L' ? -n : n);
		break;
	case 'S': if (t->fixed) scroll(t, t->top, t->bot, n); break;
	case 'T': if (t->fixed) scroll(t, t->top, t->bot, -n); break;
	case 'r':
		if (t->fixed) {
			t->top = a > 0 ? a - 1 : 0;
			t->bot = nv > 1 && v[1] > 0 && v[1] <= t->rows ? v[1] - 1 : t->rows - 1;
			if (t->top >= t->bot)
				t->top = 0, t->bot = t->rows - 1;
			t->y = t->x = 0;
		}
		break;
	case 's': t->sy = t->y; t->sx = t->x; break;
	case 'u': t->y = t->sy; t->x = t->sx; break;
	case 'h':
		if (priv == '?' && (a == 1049 || a == 47 || a == 1047)) { /* the other screen: a clean one */
			for (int y = 0; y < t->rows; y++)
				erase(t, y, 0, t->cols);
			t->y = t->x = 0;
		}
		break;
	}
	t->y = t->y < 0 ? 0 : t->y > last ? last : t->y;
	t->x = t->x < 0 ? 0 : t->fixed && t->x >= t->cols ? t->cols - 1 : t->x;
}

/* a:b:c -> what sgr() knows: a colour (38:2::R:G:B, 38:5:N) as if it had
 * semicolons and no colour space, of others (4:3, a wavy line) only a */
static int
subparams(int *v, int from, int nv)
{
	if (nv - from < 2)
		return nv;
	if (v[from] != 38 && v[from] != 48)
		return from + 1;
	if (v[from + 1] == 2 && nv - from >= 6) {
		memmove(&v[from + 2], &v[from + 3], 3 * sizeof *v);
		return from + 5;
	}
	return nv;
}

/* bytes onto the screen; an escape or a character cut by the end of
 * them waits in t->part for the next ones */
static void
feed(Term *t, const char *in, size_t n)
{
	char *buf = xmalloc(t->npart + n);
	const unsigned char *s = (const unsigned char *)buf;
	size_t len = t->npart + n, i = 0;

	memcpy(buf, t->part, t->npart);
	memcpy(buf + t->npart, in, n);
	t->npart = 0;
	while (i < len) {
		unsigned char c = s[i];
		size_t start = i;
		if (c == 0x1b) {
			if (i + 1 >= len)
				goto cut;
			c = s[i + 1];
			if (c == '[') {
				int v[32] = { 0 }, nv = 0, cur = 0, group = 0; /* group: where a:b:c began */
				bool any = false;
				char priv = 0;
				size_t j = i + 2;
				for (; j < len && (s[j] < 0x40 || s[j] > 0x7e); j++) {
					if (s[j] >= '0' && s[j] <= '9')
						cur = cur < 1000 ? cur * 10 + (s[j] - '0') : 9999, any = true;
					else if ((s[j] == ';' || s[j] == ':') && nv < 31) {
						v[nv++] = cur, cur = 0, any = true;
						if (s[j] == ';')
							group = nv = subparams(v, group, nv);
					}
					else if (s[j] == '?' || s[j] == '>' || s[j] == '=')
						priv = (char)s[j];
				}
				if (j >= len)
					goto cut;
				if (any && nv < 32) {
					v[nv++] = cur;
					nv = subparams(v, group, nv);
				}
				csi(t, priv, v, nv, (char)s[j]);
				i = j + 1;
			} else if (c == ']' || c == 'P' || c == '_') { /* a title and such: up to BEL or ESC \ */
				size_t j = i + 2;
				while (j < len && s[j] != 7 && !(s[j] == 0x1b && j + 1 < len && s[j + 1] == '\\'))
					j++;
				if (j >= len)
					goto cut;
				i = j + (s[j] == 7 ? 1 : 2);
			} else if (c == '(' || c == ')' || c == '*' || c == '+' || c == '#' || c == '%') {
				if (i + 2 >= len)
					goto cut;
				if (c == '(')
					t->lines = s[i + 2] == '0';
				i += 3;
			} else {
				if (c == '7')
					t->sy = t->y, t->sx = t->x;
				else if (c == '8')
					t->y = t->sy, t->x = t->sx;
				else if (c == 'M' && t->fixed && t->y == t->top)
					scroll(t, t->top, t->bot, -1);
				else if (c == 'M' && t->y > 0)
					t->y--;
				else if (c == 'D')
					newline(t);
				else if (c == 'E')
					newline(t), t->x = 0;
				else if (c == 'c')
					term_reset(t, t->rows, t->cols, t->fixed);
				i += 2;
			}
			continue;
		}
		if (c < 0x20 || c == 0x7f) {
			if (c == '\n') {
				newline(t);
				if (!t->fixed) /* from a pipe: no terminal makes "\n" into "\r\n" */
					t->x = 0;
			} else if (c == '\r') {
				t->x = 0;
			} else if (c == '\b' && t->x > 0) {
				t->x--;
			} else if (c == '\t') {
				t->x = (t->x / 8 + 1) * 8;
				if (t->fixed && t->x >= t->cols)
					t->x = t->cols - 1;
			}
			i++;
			continue;
		}
		{
			int k = c < 0x80 ? 1 : c >> 5 == 6 ? 2 : c >> 4 == 14 ? 3 : c >> 3 == 30 ? 4 : 0;
			int have = 1; /* a cut one ends where the next begins */
			gunichar ch;
			while (have < k && i + (size_t)have < len && (s[i + (size_t)have] & 0xc0) == 0x80)
				have++;
			if (have < k && i + (size_t)have == len)
				goto cut;
			if (have != k) {
				put(t, 0xfffd);
				i += (size_t)have;
				continue;
			}
			ch = g_utf8_get_char_validated((const char *)s + i, k);
			put(t, ch == (gunichar)-1 || ch == (gunichar)-2 ? 0xfffd : ch);
			i += (size_t)k;
		}
		continue;
cut:
		if (len - start <= sizeof t->part) {
			memcpy(t->part, s + start, len - start);
			t->npart = len - start;
		}
		break;
	}
	free(buf);
}

/* the screen -> text and colours for pango. A growing screen loses its
 * empty end of every row and its empty rows at the bottom; a fixed one
 * stays as big as it is, so the box does not change its size. */
static void
term_text(Term *t, char **text, PangoAttrList **attrs)
{
	GString *g = g_string_new(NULL);
	PangoAttrList *al = pango_attr_list_new();
	int rows = t->rows;

	if (!t->fixed) {
		while (rows > 0) {
			bool empty = true;
			for (int x = 0; x < t->cols; x++)
				if (t->c[(rows - 1) * t->cols + x].ch > ' ' || t->c[(rows - 1) * t->cols + x].bg >= 0)
					empty = false;
			if (!empty)
				break;
			rows--;
		}
	}
	for (int y = 0; y < rows; y++) {
		Cell *row = &t->c[y * t->cols];
		int end = t->cols;
		if (!t->fixed)
			while (end > 0 && row[end - 1].ch <= ' ' && row[end - 1].bg < 0)
				end--;
		for (int x = 0; x < end;) {
			Cell *c = &row[x];
			int32_t fg = c->rev ? (c->bg >= 0 ? c->bg : (int32_t)box) : c->fg;
			int32_t bg = c->rev ? (c->fg >= 0 ? c->fg : (int32_t)ink) : c->bg;
			bool bold = c->bold, rev = c->rev;
			size_t from = g->len;
			/* a run of cells that look the same */
			for (; x < end && row[x].fg == c->fg && row[x].bg == c->bg && row[x].bold == bold && row[x].rev == rev; x++)
				if (row[x].ch != WIDE)
					g_string_append_unichar(g, row[x].ch ? row[x].ch : ' ');
			if (fg >= 0)
				addattr(al, pango_attr_foreground_new((fg >> 16 & 255) * 257, (fg >> 8 & 255) * 257, (fg & 255) * 257), from, g->len);
			if (bg >= 0)
				addattr(al, pango_attr_background_new((bg >> 16 & 255) * 257, (bg >> 8 & 255) * 257, (bg & 255) * 257), from, g->len);
			if (bold)
				addattr(al, pango_attr_weight_new(PANGO_WEIGHT_BOLD), from, g->len);
		}
		if (y + 1 < rows)
			g_string_append_c(g, '\n');
	}
	*text = xstrdup(g->str);
	*attrs = al;
	g_string_free(g, TRUE);
}

/* the screen as the widget shows it */
static void
settext(Widget *w)
{
	free(w->text);
	if (w->attrs)
		pango_attr_list_unref(w->attrs);
	term_text(&w->term, &w->text, &w->attrs);
}

/* what a command that has ended printed, all at once */
static void
setoutput(Widget *w, const char *s, size_t n)
{
	term_reset(&w->term, 0, 0, false);
	feed(&w->term, s, n);
	settext(w);
}

/* no output, but complaints: their last lines, dim, after the name */
static void
seterror(Widget *w)
{
	GString *g = g_string_new(w->name);
	char *from, *nl;

	setoutput(w, w->err, w->errlen);
	from = w->text + strlen(w->text);
	for (int n = 0; from > w->text && (from[-1] != '\n' || ++n < ERRLINES); from--)
		;
	g_string_append(g, ": ");
	for (; *from; from = nl + (*nl != 0)) {
		glong n;
		nl = from + strcspn(from, "\n");
		n = g_utf8_strlen(from, nl - from);
		g_string_append_len(g, from, g_utf8_offset_to_pointer(from, n < ERRCOLS ? n : ERRCOLS) - from);
		if (n > ERRCOLS)
			g_string_append(g, "\u2026");
		if (*nl)
			g_string_append_c(g, '\n');
	}
	if (*w->text) { /* not only spaces */
		unsigned c = ansi[8];
		free(w->text);
		w->text = xstrdup(g->str);
		pango_attr_list_unref(w->attrs);
		w->attrs = pango_attr_list_new();
		addattr(w->attrs, pango_attr_foreground_new((c >> 16 & 255) * 257, (c >> 8 & 255) * 257, (c & 255) * 257), 0, g->len);
	}
	g_string_free(g, TRUE);
}

/* ---------------------------------------------------------------- text */

/* nothing to show: no box on the desktop, only its name in edit mode */
static bool
blank(const Widget *w)
{
	return !w->text || !*w->text;
}

static PangoLayout *
layout(cairo_t *cr, const Widget *w)
{
	PangoLayout *l = pango_cairo_create_layout(cr);
	pango_layout_set_font_description(l, fdesc);
	pango_layout_set_text(l, blank(w) ? w->name : w->text, -1);
	pango_layout_set_attributes(l, w->attrs);
	return l;
}

static void
measure(Widget *w)
{
	PangoLayout *l = layout(mcr, w);
	int tw, th;
	pango_layout_get_pixel_size(l, &tw, &th);
	g_object_unref(l);
	w->w = tw + 2 * pad;
	w->h = th + 2 * pad;
}

static void
drawbox(cairo_t *cr, const Widget *w, double x, double y)
{
	PangoLayout *l;
	setcol(cr, box, 1);
	cairo_rectangle(cr, x, y, w->w, w->h);
	cairo_fill(cr);
	if (edge != box) {
		setcol(cr, edge, 1);
		cairo_set_line_width(cr, 1);
		cairo_rectangle(cr, x + 0.5, y + 0.5, w->w - 1, w->h - 1);
		cairo_stroke(cr);
	}
	l = layout(cr, w);
	setcol(cr, blank(w) ? ansi[8] : ink, 1);
	cairo_move_to(cr, x + pad, y + pad);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
}

static void
label(cairo_t *cr, const char *s, double x, double y, bool center)
{
	PangoLayout *l = pango_cairo_create_layout(cr);
	int tw, th;
	pango_layout_set_font_description(l, ldesc);
	pango_layout_set_text(l, s, -1);
	pango_layout_get_pixel_size(l, &tw, &th);
	cairo_move_to(cr, center ? x - tw / 2.0 : x, y - th);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
}

/* -------------------------------------------------------------- buffers */

static void
buf_release(void *data, struct wl_buffer *wb)
{
	(void)wb;
	((Buf *)data)->busy = false;
}

static const struct wl_buffer_listener buf_listener = { .release = buf_release };

static void
buf_free(Buf *b)
{
	if (!b->wb)
		return;
	cairo_surface_destroy(b->cs);
	wl_buffer_destroy(b->wb);
	munmap(b->data, b->size);
	memset(b, 0, sizeof *b);
}

static Buf *
getbuf(Buf *bufs, int w, int h)
{
	for (int i = 0; i < 2; i++) {
		Buf *b = &bufs[i];
		struct wl_shm_pool *pool;
		int fd, stride = w * 4;
		if (b->busy)
			continue;
		if (b->wb && (b->w != w || b->h != h))
			buf_free(b);
		if (b->wb)
			return b;
		b->size = (size_t)stride * h;
		if ((fd = memfd_create("desk", MFD_CLOEXEC)) < 0 || ftruncate(fd, b->size) < 0)
			die("shm: %s", strerror(errno));
		b->data = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (b->data == MAP_FAILED)
			die("mmap: %s", strerror(errno));
		pool = wl_shm_create_pool(shm, fd, b->size);
		b->wb = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
		wl_shm_pool_destroy(pool);
		close(fd);
		b->w = w;
		b->h = h;
		b->cs = cairo_image_surface_create_for_data(b->data, CAIRO_FORMAT_ARGB32, w, h, stride);
		wl_buffer_add_listener(b->wb, &buf_listener, b);
		return b;
	}
	return NULL;
}

/* -------------------------------------------------------------- surfaces */

static void
frame_done(void *data, struct wl_callback *cb, uint32_t t)
{
	(void)t;
	wl_callback_destroy(cb);
	((Surf *)data)->frame = NULL;
}

static const struct wl_callback_listener frame_listener = { .done = frame_done };

static void
draw(Surf *s)
{
	int bw = s->w * s->scale, bh = s->h * s->scale;
	Buf *b;
	cairo_t *cr;

	if (!s->configured || s->frame || s->w <= 0 || s->h <= 0 || !(b = getbuf(s->buf, bw, bh)))
		return;
	cr = cairo_create(b->cs);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	cairo_scale(cr, s->scale, s->scale);
	s->paint(s->owner, cr, s->w, s->h);
	cairo_destroy(cr);
	cairo_surface_flush(b->cs);
	wl_surface_set_buffer_scale(s->s, s->scale);
	wl_surface_attach(s->s, b->wb, 0, 0);
	wl_surface_damage_buffer(s->s, 0, 0, bw, bh);
	s->frame = wl_surface_frame(s->s);
	wl_callback_add_listener(s->frame, &frame_listener, s);
	wl_surface_commit(s->s);
	b->busy = true;
	s->dirty = false;
}

static void
ls_configure(void *data, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	Surf *s = data;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if (w)
		s->w = (int)w;
	if (h)
		s->h = (int)h;
	s->configured = true;
	s->dirty = true;
}

static void surf_free(Surf *s);

static void
ls_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
	(void)ls;
	surf_free(data);
	rebuild = true;
}

static const struct zwlr_layer_surface_v1_listener ls_listener = {
	.configure = ls_configure,
	.closed = ls_closed,
};

static void
surf_new(Surf *s, Output *o, uint32_t lay, const char *ns, int w, int h, unsigned anchor)
{
	struct wl_region *none;
	s->s = wl_compositor_create_surface(comp);
	s->ls = zwlr_layer_shell_v1_get_layer_surface(layer, s->s, o ? o->wo : NULL, lay, ns);
	s->scale = o && o->scale > 0 ? o->scale : 1;
	s->w = w;
	s->h = h;
	zwlr_layer_surface_v1_add_listener(s->ls, &ls_listener, s);
	zwlr_layer_surface_v1_set_size(s->ls, (uint32_t)w, (uint32_t)h);
	zwlr_layer_surface_v1_set_anchor(s->ls, anchor);
	if (lay == ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM) {
		/* clicks go through to the desktop */
		none = wl_compositor_create_region(comp);
		wl_surface_set_input_region(s->s, none);
		wl_region_destroy(none);
	}
	wl_surface_commit(s->s);
}

static void
surf_free(Surf *s)
{
	if (s->frame)
		wl_callback_destroy(s->frame);
	if (s->ls)
		zwlr_layer_surface_v1_destroy(s->ls);
	if (s->s)
		wl_surface_destroy(s->s);
	buf_free(&s->buf[0]);
	buf_free(&s->buf[1]);
	s->frame = NULL;
	s->ls = NULL;
	s->s = NULL;
	s->configured = s->dirty = false;
}

/* ------------------------------------------------------------- widgets */

static void
paint_widget(void *owner, cairo_t *cr, int w, int h)
{
	(void)w;
	(void)h;
	drawbox(cr, owner, 0, 0);
}

static void
margins(Widget *w)
{
	zwlr_layer_surface_v1_set_margin(w->surf.ls,
		w->anchor & T ? w->my : 0, w->anchor & R ? w->mx : 0,
		w->anchor & B ? w->my : 0, w->anchor & L ? w->mx : 0);
}

/* on the desktop as it is now: a new size, a new place, or just new text;
 * nothing to say, no box */
static void
show(Widget *w)
{
	if (editing || !nouts)
		return;
	if (blank(w)) {
		surf_free(&w->surf);
		return;
	}
	if (!w->surf.s) {
		w->surf.paint = paint_widget;
		w->surf.owner = w;
		surf_new(&w->surf, w->on, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, "desk", w->w, w->h, w->anchor);
		margins(w);
		wl_surface_commit(w->surf.s);
		return;
	}
	if (w->surf.w != w->w || w->surf.h != w->h) {
		zwlr_layer_surface_v1_set_size(w->surf.ls, (uint32_t)w->w, (uint32_t)w->h);
		wl_surface_commit(w->surf.s); /* the configure that follows draws */
		return;
	}
	w->surf.dirty = true;
}

/* in a terminal of its own (`term`): it keeps drawing, the widget follows */
static void
runterm(Widget *w)
{
	struct winsize ws = { .ws_row = (unsigned short)w->trows, .ws_col = (unsigned short)w->tcols };
	int fd;
	if ((w->pid = forkpty(&fd, NULL, NULL, &ws)) < 0) {
		w->pid = 0;
		return;
	}
	if (w->pid == 0) {
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGCHLD, SIG_DFL);
		setenv("TERM", "xterm-256color", 1);
		setenv("COLORTERM", "truecolor", 1);
		execl("/bin/sh", "sh", "-c", w->cmd, (char *)NULL);
		_exit(127);
	}
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	fcntl(fd, F_SETFL, O_NONBLOCK);
	w->fd = fd;
	term_reset(&w->term, w->trows, w->tcols, true);
}

/* what the command complains about: the end of it is kept */
static void
readerr(Widget *w)
{
	char tmp[4096];
	ssize_t n;
	/* not for ever: it may complain faster than this reads */
	for (int i = 0; i < 32 && (n = read(w->efd[0], tmp, sizeof tmp)) > 0; i++) {
		size_t len = (size_t)n, keep = w->errlen, max = sizeof w->err;
		if (len > max)
			len = max;
		if (keep > max - len)
			keep = max - len;
		memmove(w->err, w->err + w->errlen - keep, keep);
		memcpy(w->err + keep, tmp + (size_t)n - len, len);
		w->errlen = keep + len;
	}
}

static void
run(Widget *w)
{
	int p[2], nul;
	if (w->pid)
		return;
	if (w->tcols > 0) {
		runterm(w);
		return;
	}
	if (pipe2(p, O_CLOEXEC) < 0)
		return;
	if (w->efd[0] < 0 && pipe2(w->efd, O_CLOEXEC) == 0)
		fcntl(w->efd[0], F_SETFL, O_NONBLOCK);
	if (w->efd[0] >= 0)
		readerr(w); /* left from the run before */
	w->errlen = 0;
	if ((w->pid = fork()) < 0) {
		w->pid = 0;
		close(p[0]);
		close(p[1]);
		return;
	}
	if (w->pid == 0) {
		sigset_t none;
		setpgid(0, 0); /* a group of its own: a | b stops as one */
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGCHLD, SIG_DFL);
		dup2(p[1], 1);
		if ((nul = open("/dev/null", O_RDWR)) >= 0) {
			dup2(nul, 0);
			dup2(w->efd[1] >= 0 ? w->efd[1] : nul, 2);
		}
		setenv("TERM", "xterm-256color", 1);
		setenv("COLORTERM", "truecolor", 1);
		execl("/bin/sh", "sh", "-c", w->cmd, (char *)NULL);
		_exit(127);
	}
	setpgid(w->pid, w->pid); /* here too: whichever comes first */
	close(p[1]);
	w->fd = p[0];
	fcntl(w->fd, F_SETFL, O_NONBLOCK);
	w->outlen = 0;
}

/* its command has ended: when is the next time */
static void
ended(Widget *w)
{
	close(w->fd);
	w->fd = -1;
	w->pid = 0; /* SIGCHLD is ignored: no zombies */
	w->next = w->again ? 1 : w->every > 0 ? time(NULL) + w->every : 0;
	w->again = false;
}

/* the command's output: more of it, or the end */
static void
readout(Widget *w)
{
	char tmp[8192];
	ssize_t n;
	if (w->tcols > 0) {
		while ((n = read(w->fd, tmp, sizeof tmp)) > 0) {
			feed(&w->term, tmp, (size_t)n);
			w->changed = true;
		}
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			return;
		/* it has ended (EIO from a terminal): the last screen stays */
		ended(w);
		return;
	}
	while ((n = read(w->fd, tmp, sizeof tmp)) > 0) {
		if (w->outlen + (size_t)n > MAXOUTB)
			n = (ssize_t)(MAXOUTB - w->outlen);
		w->out = realloc(w->out, w->outlen + (size_t)n + 1);
		if (!w->out)
			die("out of memory");
		memcpy(w->out + w->outlen, tmp, (size_t)n);
		w->outlen += (size_t)n;
		if (w->outlen >= MAXOUTB)
			break;
	}
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	ended(w);
	setoutput(w, w->out ? w->out : "", w->outlen);
	if (w->efd[0] >= 0)
		readerr(w);
	if (blank(w))
		seterror(w);
	measure(w);
	show(w);
	if (editing)
		for (int i = 0; i < nouts; i++)
			outs[i].edit.dirty = true;
}

/* stop its command, with everything the command started */
static void
stop(Widget *w)
{
	if (w->fd >= 0)
		close(w->fd); /* a `term` one gets SIGHUP from its terminal */
	if (w->pid > 0)
		kill(-w->pid, SIGTERM);
	w->fd = -1;
	w->pid = 0;
	w->again = false;
}

static void
stopall(void)
{
	for (int i = 0; i < nws; i++)
		stop(&ws[i]);
}

static void
widget_free(Widget *w)
{
	surf_free(&w->surf);
	stop(w);
	for (int i = 0; i < 2; i++)
		if (w->efd[i] >= 0)
			close(w->efd[i]);
	term_free(&w->term);
	free(w->cmd);
	free(w->text);
	free(w->out);
	if (w->attrs)
		pango_attr_list_unref(w->attrs);
	memset(w, 0, sizeof *w);
	w->fd = w->efd[0] = w->efd[1] = -1;
}

/* ---------------------------------------------------------------- file */

static const char *
anchorname(unsigned a)
{
	for (size_t i = 0; i < LEN(anchors); i++)
		if (anchors[i].a == a)
			return anchors[i].name;
	return "top-left";
}

/* the next word or "quoted string" (\" and \\ in it are " and \, any other
 * \ is itself); NULL at the end */
static char *
word(const char **p, char *buf, size_t size)
{
	const char *s = *p;
	size_t n = 0;
	while (*s == ' ' || *s == '\t')
		s++;
	if (!*s || *s == '\n')
		return NULL;
	if (*s == '"') {
		for (s++; *s && *s != '"'; s++) {
			if (*s == '\\' && (s[1] == '"' || s[1] == '\\'))
				s++;
			if (n + 1 < size)
				buf[n++] = *s;
		}
		if (*s == '"')
			s++;
	} else {
		for (; *s && *s != ' ' && *s != '\t' && *s != '\n'; s++)
			if (n + 1 < size)
				buf[n++] = *s;
	}
	buf[n] = 0;
	*p = s;
	return buf;
}

static bool
parseline(const char *line, Widget *w, char *err, size_t errsize)
{
	static const char *const keys[] = { "on", "every", "term", "at" };
	char buf[MAXCMD], *t;
	const char *p = line, *key;

	if (!word(&p, buf, sizeof buf))
		return false;
	if (strlen(buf) >= sizeof w->name) {
		snprintf(err, errsize, "the name is too long");
		return false;
	}
	memcpy(w->name, buf, strlen(buf) + 1);
	if (!(t = word(&p, buf, sizeof buf))) {
		snprintf(err, errsize, "no command after the name");
		return false;
	}
	if (strlen(t) == sizeof buf - 1) {
		snprintf(err, errsize, "the command is too long");
		return false;
	}
	w->cmd = xstrdup(t);
	w->anchor = T | L;
	w->mx = w->my = gap;
	while ((t = word(&p, buf, sizeof buf))) {
		key = NULL;
		for (size_t i = 0; i < LEN(keys); i++)
			if (!strcmp(t, keys[i]))
				key = keys[i];
		if (!key) {
			snprintf(err, errsize, "\"%s\" does not belong here", t);
			return false;
		}
		if (!(t = word(&p, buf, sizeof buf))) {
			snprintf(err, errsize, "nothing after \"%s\"", key);
			return false;
		}
		if (!strcmp(key, "on")) {
			if (strlen(t) >= sizeof w->output) {
				snprintf(err, errsize, "the output name is too long");
				return false;
			}
			memcpy(w->output, t, strlen(t) + 1);
		} else if (!strcmp(key, "every")) {
			w->every = atoi(t);
		} else if (!strcmp(key, "term")) {
			if (sscanf(t, "%dx%d", &w->tcols, &w->trows) != 2 || w->tcols < 1 || w->trows < 1 ||
			    w->tcols > MAXCOLS || w->trows > MAXROWS) {
				snprintf(err, errsize, "term: COLUMNSxROWS, like 40x10");
				return false;
			}
		} else { /* at */
			size_t i;
			for (i = 0; i < LEN(anchors) && strcmp(anchors[i].name, t); i++)
				;
			if (i == LEN(anchors)) {
				snprintf(err, errsize, "\"%s\": not a place (top-left, top, ... bottom-right)", t);
				return false;
			}
			w->anchor = anchors[i].a;
			w->mx = w->my = 0;
			{
				const char *q = p;
				if (word(&q, buf, sizeof buf) && sscanf(buf, "%d,%d", &w->mx, &w->my) == 2)
					p = q;
			}
		}
	}
	return true;
}

/* what word() reads back as s */
static void
quote(char *q, size_t size, const char *s)
{
	size_t n = 0;
	q[n++] = '"';
	for (; *s && n + 3 < size; s++) {
		if (*s == '"' || *s == '\\')
			q[n++] = '\\';
		q[n++] = *s;
	}
	q[n++] = '"';
	q[n] = 0;
}

static void
fmtline(const Widget *w, char *s, size_t size)
{
	char cmd[2 * MAXCMD + 3], name[2 * sizeof w->name + 3], output[2 * sizeof w->output + 3];
	int k;
	quote(cmd, sizeof cmd, w->cmd);
	quote(name, sizeof name, w->name);
	quote(output, sizeof output, w->output);
	/* quotes only where a plain word would not do */
	k = snprintf(s, size, "%s %s", !*w->name || *w->name == '#' || strpbrk(w->name, " \t\"") ? name : w->name, cmd);
	if (*w->output && k >= 0 && (size_t)k < size)
		k += snprintf(s + k, size - k, " on %s", strpbrk(w->output, " \t\"") ? output : w->output);
	if (k >= 0 && (size_t)k < size)
		k += snprintf(s + k, size - k, " at %s %d,%d", anchorname(w->anchor), w->mx, w->my);
	if (w->every > 0 && k >= 0 && (size_t)k < size)
		k += snprintf(s + k, size - k, " every %d", w->every);
	if (w->tcols > 0 && k >= 0 && (size_t)k < size)
		snprintf(s + k, size - k, " term %dx%d", w->tcols, w->trows);
}

static const char example[] =
	"# One widget a line: NAME \"COMMAND\" [on OUTPUT] [at PLACE X,Y] [every SECONDS]\n"
	"# PLACE: top-left top top-right left center right bottom-left bottom bottom-right;\n"
	"# X,Y: how far from those edges. `desk edit` moves them with the mouse.\n"
	"fetch \"microfetch\" at top-left 40,40\n";

/* somebody else has written the file since */
static bool
filechanged(void)
{
	struct stat st;
	return stat(cfgpath, &st) == 0 && (st.st_dev != seen.st_dev || st.st_ino != seen.st_ino ||
		st.st_size != seen.st_size || st.st_mtim.tv_sec != seen.st_mtim.tv_sec ||
		st.st_mtim.tv_nsec != seen.st_mtim.tv_nsec);
}

static void
load(void)
{
	FILE *f;
	char *line = NULL, err[256];
	size_t cap = 0;
	ssize_t n;

	for (int i = 0; i < nlines; i++)
		free(lines[i]);
	free(lines);
	lines = NULL;
	nlines = 0;
	for (int i = 0; i < nws; i++)
		widget_free(&ws[i]);
	nws = 0;

	if (!(f = fopen(cfgpath, "r"))) {
		char dir[PATH_MAX], *sl;
		snprintf(dir, sizeof dir, "%s", cfgpath);
		if ((sl = strrchr(dir, '/'))) {
			*sl = 0;
			mkdir(dir, 0755);
		}
		if ((f = fopen(cfgpath, "w"))) {
			fputs(example, f);
			fclose(f);
		}
		if (!(f = fopen(cfgpath, "r")))
			return;
	}
	fstat(fileno(f), &seen);
	while ((n = getline(&line, &cap, f)) >= 0) {
		Widget *w = &ws[nws];
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
			line[--n] = 0;
		lines = realloc(lines, (size_t)(nlines + 1) * sizeof *lines);
		if (!lines)
			die("out of memory");
		lines[nlines] = xstrdup(line);
		if (line[strspn(line, " \t")] != '#' && nws < MAXW) {
			memset(w, 0, sizeof *w);
			w->fd = w->efd[0] = w->efd[1] = -1;
			err[0] = 0;
			if (parseline(line, w, err, sizeof err)) {
				w->line = nlines;
				w->next = 1; /* at once */
				measure(w);
				nws++;
			} else {
				if (*err)
					fprintf(stderr, "desk: %s:%d: %s\n", cfgpath, nlines + 1, err);
				free(w->cmd);
				w->cmd = NULL;
			}
		}
		nlines++;
	}
	free(line);
	fclose(f);

	for (int i = 0; i < nws; i++) {
		ws[i].on = NULL;
		for (int j = 0; j < nouts; j++)
			if (*ws[i].output && !strcmp(ws[i].output, outs[j].name))
				ws[i].on = &outs[j];
	}
}

/* the places back into the file; other lines stay as they are */
static bool
save(void)
{
	char real[PATH_MAX], tmp[PATH_MAX + 8], bak[PATH_MAX + 8], buf[2 * MAXCMD + 500];
	struct stat st;
	FILE *f;
	int fd;

	for (int i = 0; i < nws; i++) {
		fmtline(&ws[i], buf, sizeof buf);
		if (ws[i].line < 0) { /* a new one: at the end */
			lines = realloc(lines, (size_t)(nlines + 1) * sizeof *lines);
			if (!lines)
				die("out of memory");
			lines[nlines] = NULL;
			ws[i].line = nlines++;
		}
		free(lines[ws[i].line]);
		lines[ws[i].line] = xstrdup(buf);
	}
	/* a link (to a dotfiles repo) stays a link: write where it points */
	if (!realpath(cfgpath, real))
		snprintf(real, sizeof real, "%s", cfgpath);
	snprintf(tmp, sizeof tmp, "%s.tmp", real);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0 || !(f = fdopen(fd, "w"))) {
		snprintf(note, sizeof note, "could not save %s: %s    esc cancel", real, strerror(errno));
		return false;
	}
	for (int i = 0; i < nlines; i++)
		if (lines[i]) /* NULL: a deleted widget */
			fprintf(f, "%s\n", lines[i]);
	if (fflush(f) != 0 || fsync(fd) != 0 || fstat(fd, &st) < 0 || fclose(f) != 0)
		goto fail;
	if (filechanged()) { /* while it was being edited here: keep that one too */
		snprintf(bak, sizeof bak, "%s.bak", real);
		if (rename(real, bak) < 0)
			goto fail;
		fprintf(stderr, "desk: %s was changed meanwhile, that version is now %s\n", real, bak);
	}
	if (rename(tmp, real) < 0)
		goto fail;
	seen = st;
	return true;
fail:
	snprintf(note, sizeof note, "could not save %s: %s    esc cancel", real, strerror(errno));
	unlink(tmp);
	return false;
}

/* ----------------------------------------------------------- edit mode */

static Output *
outof(const Widget *w)
{
	return w->on ? w->on : nouts ? &outs[0] : NULL;
}

static void
place_xy(const Widget *w, int W, int H, int *x, int *y)
{
	if (dragging && w == sel) {
		*x = dragx;
		*y = dragy;
		return;
	}
	*x = w->anchor & L ? w->mx : w->anchor & R ? W - w->w - w->mx : (W - w->w) / 2;
	*y = w->anchor & T ? w->my : w->anchor & B ? H - w->h - w->my : (H - w->h) / 2;
}

/* a place on the screen -> the edges it keeps to; sx, sy: the guide it
 * snapped to (0 start, 1 middle, 2 end, -1 none) */
static void
setplace(Widget *w, int x, int y, int sx, int sy, int W, int H)
{
	unsigned a = 0;
	if (sx == 1)
		w->mx = 0;
	else if (sx == 0 || (sx < 0 && x + w->w / 2 <= W / 2))
		a |= L, w->mx = x;
	else
		a |= R, w->mx = W - x - w->w;
	if (sy == 1)
		w->my = 0;
	else if (sy == 0 || (sy < 0 && y + w->h / 2 <= H / 2))
		a |= T, w->my = y;
	else
		a |= B, w->my = H - y - w->h;
	w->anchor = a;
}

static int
pull(int *v, int size, int full)
{
	int at[3] = { gap, (full - size) / 2, full - size - gap };
	for (int i = 0; i < 3; i++)
		if (abs(*v - at[i]) <= snap) {
			*v = at[i];
			return i;
		}
	return -1;
}

static void
guide(cairo_t *cr, double x0, double y0, double x1, double y1)
{
	double d[] = { 6, 4 };
	setcol(cr, accent, 0.9);
	cairo_set_line_width(cr, 1);
	cairo_set_dash(cr, d, 2, 0);
	cairo_move_to(cr, x0, y0);
	cairo_line_to(cr, x1, y1);
	cairo_stroke(cr);
	cairo_set_dash(cr, NULL, 0, 0);
}

/* a line of text in a box at the bottom, in the middle: the command
 * being typed (wide, the widget font) or the keys (small) */
static void
bar(cairo_t *cr, int W, int H, const char *s, bool wide)
{
	PangoLayout *l = pango_cairo_create_layout(cr);
	int tw, th, bw, bh, px = wide ? pad : pad * 3 / 4, py = wide ? pad : pad / 2;
	double x, y;
	pango_layout_set_font_description(l, wide ? fdesc : ldesc);
	pango_layout_set_text(l, s, -1);
	pango_layout_get_pixel_size(l, &tw, &th);
	bw = tw + 2 * px;
	if (wide && bw < W / 2)
		bw = W / 2;
	bh = th + 2 * py;
	x = (W - bw) / 2.0;
	y = H - bh - (wide ? gap : 16);
	setcol(cr, box, 1);
	cairo_rectangle(cr, x, y, bw, bh);
	cairo_fill(cr);
	setcol(cr, edge != box ? edge : accent, 1);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, x + 0.5, y + 0.5, bw - 1, bh - 1);
	cairo_stroke(cr);
	setcol(cr, wide ? ink : accent, 1);
	cairo_move_to(cr, x + px, y + py);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
}

static void
paint_edit(void *owner, cairo_t *cr, int W, int H)
{
	Output *o = owner;
	int x, y;

	cairo_set_source_rgba(cr, 0, 0, 0, dim);
	cairo_paint(cr);
	for (int i = 0; i < nws; i++) {
		Widget *w = &ws[i];
		if (outof(w) != o)
			continue;
		place_xy(w, W, H, &x, &y);
		drawbox(cr, w, x, y);
		setcol(cr, accent, w == sel ? 1 : 0.6);
		if (w == sel) {
			cairo_set_line_width(cr, 2);
			cairo_rectangle(cr, x - 3, y - 3, w->w + 6, w->h + 6);
			cairo_stroke(cr);
		}
		if (!blank(w))
			label(cr, w->name, x, y - 6, false);
	}
	if (dragging && sel && outof(sel) == o) {
		double gx[3] = { gap, W / 2.0, W - gap }, gy[3] = { gap, H / 2.0, H - gap };
		if (snapx >= 0)
			guide(cr, gx[snapx] + 0.5, 0, gx[snapx] + 0.5, H);
		if (snapy >= 0)
			guide(cr, 0, gy[snapy] + 0.5, W, gy[snapy] + 0.5);
	}
	if (typing && o == tout) {
		char s[3 * MAXCMD + 100];
		snprintf(s, sizeof s, "command  %s%s     every  %s%s     term  %s%s", ibuf[0], field == 0 ? "\u258f" : "",
		         ibuf[1], field == 1 ? "\u258f" : "", ibuf[2], field == 2 ? "\u258f" : "");
		bar(cr, W, H, s, true);
	} else if (!typing) {
		bar(cr, W, H, *note ? note : "n new    e edit    del delete    1-9 place    enter save    esc cancel", false);
	}
}

static void
redraw_edit(void)
{
	for (int i = 0; i < nouts; i++)
		outs[i].edit.dirty = true;
}

static void
enter_edit(void)
{
	if (editing || !nouts)
		return;
	if (filechanged())
		load(); /* or saving would undo what was changed there */
	editing = true;
	for (int i = 0; i < nws; i++)
		surf_free(&ws[i].surf);
	for (int i = 0; i < nouts; i++) {
		Surf *s = &outs[i].edit;
		s->paint = paint_edit;
		s->owner = &outs[i];
		surf_new(s, &outs[i], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "desk-edit", 0, 0, T | B | L | R);
		zwlr_layer_surface_v1_set_keyboard_interactivity(s->ls,
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
		wl_surface_commit(s->s);
	}
}

static void
leave_edit(bool keep)
{
	if (!editing)
		return;
	if (keep && !save()) { /* stay: nothing is lost yet */
		fprintf(stderr, "desk: %s\n", note);
		redraw_edit();
		return;
	}
	editing = false;
	*note = 0;
	dragging = false;
	typing = false;
	sel = lastw = NULL;
	pout = NULL;
	for (int i = 0; i < nouts; i++)
		surf_free(&outs[i].edit);
	if (keep) {
		for (int i = 0; i < nws; i++)
			show(&ws[i]);
	} else {
		rebuild = true; /* back to what the file says */
	}
}

/* a name from the command: "fortune -s | cowsay" -> fortune, fortune-2... */
static void
makename(Widget *w)
{
	char base[48];
	size_t n = 0;
	const char *c = w->cmd + strspn(w->cmd, " \t"), *end = c + strcspn(c, " \t|;&");
	for (const char *s = c; s < end; s++)
		if (*s == '/')
			c = s + 1;
	for (; c < end && n + 1 < sizeof base; c++)
		if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '-')
			base[n++] = *c;
	base[n] = 0;
	if (!n || base[0] == '-' || (base[0] >= '0' && base[0] <= '9'))
		snprintf(base, sizeof base, "widget");
	snprintf(w->name, sizeof w->name, "%s", base);
	for (int k = 2;; k++) {
		bool taken = false;
		for (int i = 0; i < nws; i++)
			if (&ws[i] != w && !strcmp(ws[i].name, w->name))
				taken = true;
		if (!taken)
			return;
		snprintf(w->name, sizeof w->name, "%.40s-%d", base, k);
	}
}

static void
start_typing(Widget *w)
{
	typing = true;
	target = w;
	field = 0;
	tout = w ? outof(w) : pout ? pout : outof(&(Widget){ 0 });
	snprintf(ibuf[0], sizeof ibuf[0], "%s", w ? w->cmd : "");
	if (w && w->every > 0)
		snprintf(ibuf[1], sizeof ibuf[1], "%d", w->every);
	else
		ibuf[1][0] = 0;
	if (w && w->tcols > 0)
		snprintf(ibuf[2], sizeof ibuf[2], "%dx%d", w->tcols, w->trows);
	else
		ibuf[2][0] = 0;
	dragging = false;
	redraw_edit();
}

static void
done_typing(void)
{
	Widget *w = target;
	typing = false;
	if (!ibuf[0][0])
		return;
	if (!w) {
		if (nws == MAXW || !tout)
			return;
		w = &ws[nws++];
		memset(w, 0, sizeof *w);
		w->fd = w->efd[0] = w->efd[1] = -1;
		w->line = -1;
		w->on = tout;
		snprintf(w->output, sizeof w->output, "%s", tout->name);
		w->cmd = xstrdup(ibuf[0]);
		makename(w);
		setoutput(w, "\u2026", strlen("\u2026")); /* until it has printed something */
		measure(w);
		sel = w;
	} else {
		/* the old run stops, the new one starts */
		stop(w);
		free(w->cmd);
		w->cmd = xstrdup(ibuf[0]);
	}
	w->every = atoi(ibuf[1]);
	if (sscanf(ibuf[2], "%dx%d", &w->tcols, &w->trows) != 2 || w->tcols < 1 || w->trows < 1 ||
	    w->tcols > MAXCOLS || w->trows > MAXROWS)
		w->tcols = w->trows = 0;
	w->next = 1; /* run it now */
}

static void
remove_widget(Widget *w)
{
	if (w->line >= 0) {
		free(lines[w->line]);
		lines[w->line] = NULL;
	}
	widget_free(w);
	memmove(w, w + 1, (size_t)(ws + nws - w - 1) * sizeof *w);
	nws--;
	sel = lastw = NULL;
	dragging = false;
}

/* ------------------------------------------------------------- pointer */

static void
cursor(const char *name)
{
	struct wl_cursor *c;
	struct wl_cursor_image *img;
	if (!ptr || !pserial)
		return;
	if (!ctheme) {
		const char *sz = getenv("XCURSOR_SIZE");
		ctheme = wl_cursor_theme_load(getenv("XCURSOR_THEME"), sz && atoi(sz) > 0 ? atoi(sz) : 24, shm);
	}
	if (!ctheme || (!(c = wl_cursor_theme_get_cursor(ctheme, name)) &&
	                !(c = wl_cursor_theme_get_cursor(ctheme, "left_ptr"))))
		return;
	img = c->images[0];
	if (!csurf)
		csurf = wl_compositor_create_surface(comp);
	wl_pointer_set_cursor(ptr, pserial, csurf, (int)img->hotspot_x, (int)img->hotspot_y);
	wl_surface_attach(csurf, wl_cursor_image_get_buffer(img), 0, 0);
	wl_surface_damage(csurf, 0, 0, (int)img->width, (int)img->height);
	wl_surface_commit(csurf);
}

static void
p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{
	(void)d;
	(void)p;
	pserial = serial;
	pout = NULL;
	for (int i = 0; i < nouts; i++)
		if (outs[i].edit.s == s)
			pout = &outs[i];
	px = wl_fixed_to_double(x);
	py = wl_fixed_to_double(y);
	cursor("default");
}

static void
p_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
	(void)d;
	(void)p;
	(void)serial;
	(void)s;
	pout = NULL;
}

static void
p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
	(void)d;
	(void)p;
	(void)t;
	px = wl_fixed_to_double(x);
	py = wl_fixed_to_double(y);
	if (dragging && sel && pout) {
		int W = pout->edit.w, H = pout->edit.h;
		int x = (int)(px - offx), y = (int)(py - offy);
		if (!moved && abs(x - dragx) < 4 && abs(y - dragy) < 4)
			return;
		moved = true;
		dragx = x;
		dragy = y;
		dragx = dragx < 0 ? 0 : dragx > W - sel->w ? W - sel->w : dragx;
		dragy = dragy < 0 ? 0 : dragy > H - sel->h ? H - sel->h : dragy;
		snapx = pull(&dragx, sel->w, W);
		snapy = pull(&dragy, sel->h, H);
		pout->edit.dirty = true;
	}
}

static void
p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t button, uint32_t state)
{
	int x, y;
	(void)d;
	(void)p;
	(void)serial;
	if (!editing || !pout || button != BTN_LEFT || typing)
		return;
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		sel = NULL;
		for (int i = nws - 1; i >= 0; i--) {
			Widget *w = &ws[i];
			if (outof(w) != pout)
				continue;
			place_xy(w, pout->edit.w, pout->edit.h, &x, &y);
			if (px >= x && px < x + w->w && py >= y && py < y + w->h) {
				if (w == lastw && t - lastclick < 400) {
					start_typing(w);
					sel = w;
					return;
				}
				lastw = w;
				lastclick = t;
				sel = w;
				dragging = true;
				moved = false;
				dragx = x;
				dragy = y;
				offx = px - x;
				offy = py - y;
				snapx = snapy = -1;
				cursor("grabbing");
				break;
			}
		}
	} else if (dragging) {
		dragging = false;
		if (moved)
			setplace(sel, dragx, dragy, snapx, snapy, pout->edit.w, pout->edit.h);
		cursor("default");
	}
	redraw_edit();
}

static void
p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v)
{
	(void)d;
	(void)p;
	(void)t;
	(void)a;
	(void)v;
}

static const struct wl_pointer_listener ptr_listener = {
	.enter = p_enter,
	.leave = p_leave,
	.motion = p_motion,
	.button = p_button,
	.axis = p_axis,
};

/* ------------------------------------------------------------ keyboard */

static void
k_keymap(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t size)
{
	char *map;
	(void)d;
	(void)k;
	if (f != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 ||
	    (map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0)) == MAP_FAILED) {
		close(fd);
		return;
	}
	close(fd);
	if (xst)
		xkb_state_unref(xst);
	if (xkm)
		xkb_keymap_unref(xkm);
	xkm = xkb_keymap_new_from_string(xctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	xst = xkm ? xkb_state_new(xkm) : NULL;
}

static void
k_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys)
{
	(void)d;
	(void)k;
	(void)serial;
	(void)s;
	(void)keys;
}

static void repeat(uint32_t key);

static void
k_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s)
{
	(void)d;
	(void)k;
	(void)serial;
	(void)s;
	repeat(0);
}

/* 1-9 like the numpad: 7 top-left ... 5 the middle ... 3 bottom-right */
static void
numpad(Widget *w, int n)
{
	static const unsigned col[] = { L, 0, R }, row[] = { B, 0, T };
	n--;
	w->anchor = col[n % 3] | row[n / 3];
	w->mx = w->anchor & (L | R) ? gap : 0;
	w->my = w->anchor & (T | B) ? gap : 0;
}

/* a key while typing: text in the current field, Tab to the other one */
static void
type_key(uint32_t key)
{
	char *b = ibuf[field], u[16];
	size_t n = strlen(b);
	if (key == KEY_ESC) {
		typing = false;
	} else if (key == KEY_ENTER || key == KEY_KPENTER) {
		done_typing();
	} else if (key == KEY_TAB) {
		field = (field + (shift ? 2 : 1)) % 3;
	} else if (key == KEY_BACKSPACE || (ctrl && key == KEY_U)) {
		if (ctrl)
			n = 0;
		else
			while (n > 0 && ((unsigned char)b[--n] & 0xc0) == 0x80)
				;
		b[n] = 0;
	} else if (!ctrl && xst && xkb_state_key_get_utf8(xst, key + 8, u, sizeof u) > 0 &&
	           (unsigned char)u[0] >= 0x20 && u[0] != 0x7f) {
		if (field == 1 && (u[0] < '0' || u[0] > '9' || u[1]))
			return; /* seconds: digits only */
		if (field == 2 && (((u[0] < '0' || u[0] > '9') && u[0] != 'x') || u[1]))
			return; /* COLUMNSxROWS */
		if (n + strlen(u) < sizeof ibuf[0])
			memcpy(b + n, u, strlen(u) + 1);
	}
}

static void
press(uint32_t key)
{
	static const int kp[] = { KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9 };
	Output *o;
	int x, y, step = shift ? 10 : 1;
	if (!editing)
		return;
	*note = 0;
	if (typing) {
		type_key(key);
		redraw_edit();
		return;
	}
	if (key == KEY_N && !dragging) {
		start_typing(NULL);
		return;
	}
	if (key == KEY_E && sel && !dragging) {
		start_typing(sel);
		return;
	}
	if ((key == KEY_DELETE || key == KEY_BACKSPACE) && sel && !dragging) {
		remove_widget(sel);
		redraw_edit();
		return;
	}
	if (key == KEY_ESC) {
		leave_edit(false);
		return;
	}
	if (key == KEY_ENTER || key == KEY_KPENTER) {
		leave_edit(true);
		return;
	}
	if (key == KEY_TAB && !dragging) {
		/* the next widget, for the keys without a mouse */
		int from = sel ? (int)(sel - ws) : -1;
		if (nws)
			sel = &ws[(from + 1) % nws];
		redraw_edit();
		return;
	}
	if (!sel || dragging || !(o = outof(sel)))
		return;
	if (key >= KEY_1 && key <= KEY_9)
		numpad(sel, (int)(key - KEY_1) + 1);
	for (int i = 0; i < 9; i++)
		if ((int)key == kp[i])
			numpad(sel, i + 1);
	if (key == KEY_LEFT || key == KEY_RIGHT || key == KEY_UP || key == KEY_DOWN) {
		place_xy(sel, o->edit.w, o->edit.h, &x, &y);
		x += key == KEY_LEFT ? -step : key == KEY_RIGHT ? step : 0;
		y += key == KEY_UP ? -step : key == KEY_DOWN ? step : 0;
		/* what is in the middle stays there when it moves the other way */
		setplace(sel, x, y, sel->anchor & (L | R) || key == KEY_LEFT || key == KEY_RIGHT ? -1 : 1,
		         sel->anchor & (T | B) || key == KEY_UP || key == KEY_DOWN ? -1 : 1, o->edit.w, o->edit.h);
	}
	redraw_edit();
}

static void
k_mods(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t g)
{
	(void)d;
	(void)k;
	(void)serial;
	if (xst)
		xkb_state_update_mask(xst, dep, lat, lock, 0, 0, g);
	shift = dep & 1;
	ctrl = xst && xkb_state_mod_name_is_active(xst, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
}

static void
repeat(uint32_t key)
{
	struct itimerspec t = { 0 };
	rep_key = key;
	if (key && rep_rate > 0) {
		t.it_value.tv_sec = rep_delay / 1000;
		t.it_value.tv_nsec = rep_delay % 1000 * 1000000L + 1; /* 0 would mean never */
		t.it_interval.tv_sec = 1 / rep_rate;
		t.it_interval.tv_nsec = 1000000000L / rep_rate % 1000000000L;
	}
	if (rep_fd >= 0)
		timerfd_settime(rep_fd, 0, &t, NULL);
}

static void
k_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t t, uint32_t key, uint32_t state)
{
	(void)d;
	(void)k;
	(void)serial;
	(void)t;
	if (state != WL_KEYBOARD_KEY_STATE_PRESSED) {
		if (key == rep_key)
			repeat(0);
		return;
	}
	press(key);
	/* held down: letters and Backspace while typing, arrows while moving */
	if (editing && key != KEY_ESC && key != KEY_ENTER && key != KEY_KPENTER && key != KEY_TAB &&
	    (typing || key == KEY_LEFT || key == KEY_RIGHT || key == KEY_UP || key == KEY_DOWN))
		repeat(key);
	else
		repeat(0);
}

static void
k_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay)
{
	(void)d;
	(void)k;
	rep_rate = rate;
	rep_delay = delay;
}

static const struct wl_keyboard_listener kbd_listener = {
	.keymap = k_keymap,
	.enter = k_enter,
	.leave = k_leave,
	.key = k_key,
	.modifiers = k_mods,
	.repeat_info = k_repeat,
};

/* ------------------------------------------------------------- wayland */

static void
seat_caps(void *d, struct wl_seat *s, uint32_t caps)
{
	(void)d;
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ptr) {
		ptr = wl_seat_get_pointer(s);
		wl_pointer_add_listener(ptr, &ptr_listener, NULL);
	} else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && ptr) { /* unplugged; it may come back */
		wl_pointer_release(ptr);
		ptr = NULL;
		pout = NULL;
		dragging = false;
		redraw_edit();
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !kbd) {
		kbd = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(kbd, &kbd_listener, NULL);
	} else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && kbd) {
		wl_keyboard_release(kbd);
		kbd = NULL;
		shift = ctrl = false;
		repeat(0);
	}
}

static void
seat_name(void *d, struct wl_seat *s, const char *n)
{
	(void)d;
	(void)s;
	(void)n;
}

static const struct wl_seat_listener seat_listener = { .capabilities = seat_caps, .name = seat_name };

static void
o_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp,
           const char *make, const char *model, int32_t tr)
{
	(void)d, (void)o, (void)x, (void)y, (void)pw, (void)ph, (void)sp, (void)make, (void)model, (void)tr;
}

static void
o_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r)
{
	(void)d, (void)o, (void)f, (void)w, (void)h, (void)r;
}

static void
o_done(void *d, struct wl_output *o)
{
	Output *out = d;
	(void)o;
	if (started && !out->known)
		rebuild = true; /* a screen was plugged in, and its name is here */
	out->known = true;
}

static void
o_scale(void *d, struct wl_output *o, int32_t f)
{
	(void)o;
	((Output *)d)->scale = f;
}

static void
o_name(void *d, struct wl_output *o, const char *n)
{
	(void)o;
	snprintf(((Output *)d)->name, sizeof ((Output *)d)->name, "%s", n);
}

static void
o_desc(void *d, struct wl_output *o, const char *s)
{
	(void)d;
	(void)o;
	(void)s;
}

static const struct wl_output_listener out_listener = {
	.geometry = o_geometry,
	.mode = o_mode,
	.done = o_done,
	.scale = o_scale,
	.name = o_name,
	.description = o_desc,
};

static void
reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v)
{
	(void)d;
	if (!strcmp(iface, wl_compositor_interface.name)) {
		comp = wl_registry_bind(r, name, &wl_compositor_interface, v < 4 ? v : 4);
	} else if (!strcmp(iface, wl_shm_interface.name)) {
		shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	} else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
		layer = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, v < 4 ? v : 4);
	} else if (!strcmp(iface, wl_seat_interface.name) && !seat) {
		seat = wl_registry_bind(r, name, &wl_seat_interface, v < 4 ? v : 4);
		wl_seat_add_listener(seat, &seat_listener, NULL);
	} else if (!strcmp(iface, wl_output_interface.name) && nouts < MAXOUT) {
		Output *o = &outs[nouts++];
		memset(o, 0, sizeof *o);
		o->gid = name;
		o->scale = 1;
		o->wo = wl_registry_bind(r, name, &wl_output_interface, v < 4 ? v : 4);
		wl_output_add_listener(o->wo, &out_listener, o);
	}
}

static void
reg_remove(void *d, struct wl_registry *r, uint32_t name)
{
	(void)d;
	(void)r;
	for (int i = 0; i < nouts; i++) {
		if (outs[i].gid != name)
			continue;
		for (int j = 0; j < nws; j++) {
			if (ws[j].on == &outs[i])
				ws[j].on = NULL;
			else if (ws[j].on > &outs[i])
				ws[j].on--;
			surf_free(&ws[j].surf);
		}
		for (int j = 0; j < nouts; j++)
			surf_free(&outs[j].edit);
		wl_output_release(outs[i].wo);
		memmove(&outs[i], &outs[i + 1], (size_t)(nouts - i - 1) * sizeof *outs);
		nouts--;
		for (int j = i; j < nouts; j++) /* they have moved */
			wl_output_set_user_data(outs[j].wo, &outs[j]);
		rebuild = true;
		return;
	}
}

static const struct wl_registry_listener reg_listener = { .global = reg_global, .global_remove = reg_remove };

/* ---------------------------------------------------------------- main */

/* the running desk listens here: `desk edit`, `desk run NAME`... */
static void
sockname(struct sockaddr_un *a, socklen_t *len)
{
	memset(a, 0, sizeof *a);
	a->sun_family = AF_UNIX;
	*len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 +
		(size_t)snprintf(a->sun_path + 1, sizeof a->sun_path - 1, "desk-%d", (int)getuid()));
}

static int
tell(const char *what, const char *name)
{
	struct sockaddr_un a;
	socklen_t len;
	char buf[128];
	ssize_t n;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	sockname(&a, &len);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, len) < 0) {
		fprintf(stderr, "desk: not running\n");
		return 1;
	}
	snprintf(buf, sizeof buf, name ? "%s %s" : "%s", what, name);
	if (write(fd, buf, strlen(buf)) < 0)
		return 1;
	if (name) { /* was there such a widget? */
		n = read(fd, buf, sizeof buf);
		if (n < 2 || memcmp(buf, "ok", 2)) {
			fprintf(stderr, n > 0 ? "desk: no widget \"%s\"\n" : "desk: no answer about \"%s\"\n", name);
			return 1;
		}
	}
	close(fd);
	return 0;
}

/* `desk run NAME`: now, or once more after the run that is going on; a
 * `term` program that is still drawing is left alone */
static bool
runnow(const char *name)
{
	bool found = false;
	for (int i = 0; i < nws; i++) {
		if (strcmp(ws[i].name, name))
			continue;
		found = true;
		if (!ws[i].pid)
			ws[i].next = 1;
		else if (!ws[i].tcols)
			ws[i].again = true;
	}
	return found;
}

static void
command(const char *c)
{
	if (!strncmp(c, "edit", 4))
		editing ? leave_edit(true) : enter_edit();
	else if (!strncmp(c, "reload", 6))
		rebuild = true;
	else if (!strncmp(c, "quit", 4))
		exit(0);
}

static void
usage(void)
{
	fputs("usage: desk [edit | run NAME | reload | quit]\n", stderr);
	exit(1);
}

int
main(int argc, char *argv[])
{
	struct sockaddr_un a;
	socklen_t alen;
	sigset_t mask;
	struct sigaction sa = { .sa_handler = SIG_IGN, .sa_flags = SA_NOCLDWAIT };
	int lsock, sfd;
	const char *cfg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	cairo_surface_t *one;

	if (argc == 2) {
		if (strcmp(argv[1], "edit") && strcmp(argv[1], "reload") && strcmp(argv[1], "quit"))
			usage();
		return tell(argv[1], NULL);
	}
	if (argc == 3 && !strcmp(argv[1], "run"))
		return tell(argv[1], argv[2]);
	if (argc > 2)
		usage();

	if (cfg && *cfg)
		snprintf(cfgpath, sizeof cfgpath, "%s/desk/widgets", cfg);
	else if (home)
		snprintf(cfgpath, sizeof cfgpath, "%s/.config/desk/widgets", home);
	else
		die("no $HOME");

	sockname(&a, &alen);
	if ((lsock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) < 0 ||
	    bind(lsock, (struct sockaddr *)&a, alen) < 0 || listen(lsock, 4) < 0)
		die(errno == EADDRINUSE ? "already running" : "socket: %s", strerror(errno));

	sigaction(SIGCHLD, &sa, NULL);
	sigemptyset(&mask);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGTERM);
	sigaddset(&mask, SIGUSR1);
	sigaddset(&mask, SIGUSR2);
	sigprocmask(SIG_BLOCK, &mask, NULL);
	if ((sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK)) < 0)
		die("signalfd: %s", strerror(errno));

	rep_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	if (!(xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS)))
		die("xkbcommon");
	if (!(dpy = wl_display_connect(NULL)))
		die("no Wayland display");
	reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(dpy);
	wl_display_roundtrip(dpy); /* the names of the outputs */
	if (!comp || !shm || !layer)
		die("the compositor has no wlr-layer-shell");
	started = true;

	fdesc = pango_font_description_from_string(font);
	ldesc = pango_font_description_from_string(label_font);
	one = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	mcr = cairo_create(one);
	load();
	atexit(stopall);

	for (;;) {
		struct pollfd pfd[4 + 2 * MAXW];
		int np = 4, timeout = -1;
		time_t now = time(NULL);

		if (rebuild) {
			rebuild = false;
			leave_edit(false);
			rebuild = false;
			load();
		}
		for (int i = 0; i < nws; i++) {
			Widget *w = &ws[i];
			if (!w->pid && w->next && w->next <= now)
				run(w);
			if (!w->pid && w->next) {
				time_t left = w->next - now;
				int ms = left > 86400 ? 86400000 : (int)left * 1000; /* days: look again tomorrow */
				if (timeout < 0 || ms < timeout)
					timeout = ms < 0 ? 0 : ms;
			}
		}
		for (int i = 0; i < nws; i++)
			if (ws[i].surf.dirty)
				draw(&ws[i].surf);
		for (int i = 0; i < nouts; i++)
			if (outs[i].edit.dirty)
				draw(&outs[i].edit);

		while (wl_display_prepare_read(dpy) != 0)
			wl_display_dispatch_pending(dpy);
		wl_display_flush(dpy);
		pfd[0] = (struct pollfd){ .fd = wl_display_get_fd(dpy), .events = POLLIN };
		pfd[1] = (struct pollfd){ .fd = sfd, .events = POLLIN };
		pfd[2] = (struct pollfd){ .fd = lsock, .events = POLLIN };
		pfd[3] = (struct pollfd){ .fd = rep_fd, .events = POLLIN };
		for (int i = 0; i < nws; i++)
			if (ws[i].fd >= 0)
				pfd[np++] = (struct pollfd){ .fd = ws[i].fd, .events = POLLIN };
		for (int i = 0; i < nws; i++)
			if (ws[i].efd[0] >= 0)
				pfd[np++] = (struct pollfd){ .fd = ws[i].efd[0], .events = POLLIN };
		/* a surface waits for its frame: look again soon */
		for (int i = 0; i < nouts; i++)
			if (outs[i].edit.dirty && (timeout < 0 || timeout > 16))
				timeout = 16;
		if (poll(pfd, (nfds_t)np, timeout) < 0 && errno != EINTR) {
			wl_display_cancel_read(dpy);
			die("poll: %s", strerror(errno));
		}
		if (pfd[0].revents & POLLIN) {
			if (wl_display_read_events(dpy) < 0)
				die("lost the Wayland display");
		} else {
			wl_display_cancel_read(dpy);
		}
		if (pfd[0].revents & (POLLERR | POLLHUP))
			die("lost the Wayland display");
		wl_display_dispatch_pending(dpy);

		if (pfd[1].revents & POLLIN) {
			struct signalfd_siginfo si;
			while (read(sfd, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo == SIGUSR1)
					rebuild = true;
				else if (si.ssi_signo == SIGUSR2)
					command("edit");
				else
					return 0;
			}
		}
		if (pfd[3].revents & POLLIN) {
			uint64_t n;
			if (read(rep_fd, &n, sizeof n) == sizeof n && rep_key)
				while (n-- > 0 && rep_key)
					press(rep_key);
			if (!editing)
				repeat(0);
		}
		if (pfd[2].revents & POLLIN) {
			int c;
			/* after a reload the rest waits for the new widgets */
			while (!rebuild && (c = accept4(lsock, NULL, NULL, SOCK_CLOEXEC)) >= 0) {
				char buf[128] = { 0 };
				struct pollfd cp = { .fd = c, .events = POLLIN };
				struct ucred who;
				socklen_t wlen = sizeof who;
				/* only from the same user */
				if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &who, &wlen) == 0 && who.uid == getuid() &&
				    poll(&cp, 1, 500) > 0 && read(c, buf, sizeof buf - 1) > 0) {
					if (!strncmp(buf, "run ", 4))
						send(c, runnow(buf + 4) ? "ok" : "no", 2, MSG_NOSIGNAL);
					else
						command(buf);
				}
				close(c);
			}
		}
		for (int i = 0; i < nws; i++)
			if (ws[i].efd[0] >= 0)
				readerr(&ws[i]);
		for (int i = 0; i < nws; i++)
			if (ws[i].fd >= 0) {
				for (int j = 4; j < np; j++)
					if (pfd[j].fd == ws[i].fd && pfd[j].revents)
						readout(&ws[i]);
			}
		/* `term` widgets that drew something: show the new screen */
		for (int i = 0; i < nws; i++) {
			Widget *w = &ws[i];
			if (!w->changed)
				continue;
			w->changed = false;
			settext(w);
			measure(w);
			show(w);
			if (editing)
				redraw_edit();
		}
	}
}
