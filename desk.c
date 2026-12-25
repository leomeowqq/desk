/* See LICENSE file for copyright and license details.
 *
 * desk - widgets on the Wayland desktop. A widget is what a command
 * prints, in a dark box under the windows, as big as the text. The
 * widgets are the lines of ~/.config/desk/widgets. `desk edit` puts them
 * over everything to drag them around, with guides that pull them to the
 * edges and the middle of the screen, like in an image editor.
 * Font, colours, sizes: config.h.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <cairo.h>
#include <pango/pangocairo.h>
#include <wayland-client.h>
#include <wayland-cursor.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include "config.h"

#define LEN(a)  (sizeof(a) / sizeof((a)[0]))
#define MAXW    64
#define MAXOUT  16
#define MAXOUTB (256 * 1024) /* what a command may print */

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
	bool configured, dirty, waiting;
	void (*paint)(void *owner, cairo_t *cr, int w, int h);
	void *owner;
} Surf;

typedef struct {
	struct wl_output *wo;
	uint32_t gid;
	char name[64];
	int scale;
	Surf edit;
} Output;

typedef struct {
	int line;                /* its line in the file */
	char name[64], output[64];
	char *cmd;
	unsigned anchor;         /* the edges it keeps to; none on an axis = the middle */
	int mx, my;              /* how far from those edges */
	int every;               /* run again after so many seconds; 0 = once */
	char *text;              /* what it printed, without the colour codes */
	PangoAttrList *attrs;    /* the colours */
	int w, h;                /* the box */
	pid_t pid;
	int fd;
	char *out;
	size_t outlen;
	time_t next;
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

static PangoFontDescription *fdesc, *ldesc;
static cairo_t *mcr; /* for measuring */

/* edit mode */
static bool editing;
static Output *pout;      /* the output the pointer is on */
static double px, py;
static uint32_t pserial;
static Widget *sel;
static bool dragging;
static double offx, offy;
static int dragx, dragy, snapx = -1, snapy = -1;
static bool shift;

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

/* what a command printed -> text and colours (only "\e[...m" counts) */
static void
settext(Widget *w, const char *s, size_t n)
{
	char *t = xmalloc(n + 1);
	size_t o = 0, from = 0, i;
	long fg = -1;
	bool bold = false;
	PangoAttrList *al = pango_attr_list_new();

#define FLUSH() do { \
	if (o > from && fg >= 0) \
		addattr(al, pango_attr_foreground_new((fg >> 16 & 255) * 257, (fg >> 8 & 255) * 257, (fg & 255) * 257), from, o); \
	if (o > from && bold) \
		addattr(al, pango_attr_weight_new(PANGO_WEIGHT_BOLD), from, o); \
	from = o; \
} while (0)

	for (i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c == 0x1b) {
			if (i + 1 < n && s[i + 1] == '[') {
				size_t j = i + 2;
				int v[32], nv = 0, cur = 0;
				while (j < n && (s[j] < 0x40 || s[j] > 0x7e)) {
					if (s[j] >= '0' && s[j] <= '9') {
						cur = cur * 10 + (s[j] - '0');
					} else if (s[j] == ';' && nv < 31) {
						v[nv++] = cur;
						cur = 0;
					}
					j++;
				}
				if (j < n && s[j] == 'm') {
					v[nv++] = cur; /* "\e[m" is "\e[0m" */
					FLUSH();
					for (int k = 0; k < nv; k++) {
						int a = v[k];
						if (a == 0)
							fg = -1, bold = false;
						else if (a == 1)
							bold = true;
						else if (a == 22)
							bold = false;
						else if (a >= 30 && a <= 37)
							fg = ansi[a - 30];
						else if (a >= 90 && a <= 97)
							fg = ansi[a - 90 + 8];
						else if (a == 39)
							fg = -1;
						else if (a == 38 && k + 2 < nv && v[k + 1] == 5)
							fg = xterm256(v[k + 2] & 255), k += 2;
						else if (a == 38 && k + 4 < nv && v[k + 1] == 2)
							fg = (v[k + 2] & 255) << 16 | (v[k + 3] & 255) << 8 | (v[k + 4] & 255), k += 4;
						else if ((a == 48 && k + 1 < nv) && (v[k + 1] == 5 || v[k + 1] == 2))
							k += v[k + 1] == 5 ? 2 : 4; /* backgrounds: the box is the background */
					}
				}
				i = j;
			} else {
				i++; /* "\e" and one more */
			}
			continue;
		}
		if (c == '\r' || (c < 0x20 && c != '\n' && c != '\t') || c == 0x7f)
			continue;
		t[o++] = (char)c;
	}
	FLUSH();
#undef FLUSH
	while (o > 0 && (t[o - 1] == '\n' || t[o - 1] == ' '))
		o--;
	t[o] = 0;
	if (!g_utf8_validate(t, -1, NULL)) {
		char *ok = g_utf8_make_valid(t, -1);
		free(t);
		t = xstrdup(ok);
		g_free(ok);
		pango_attr_list_unref(al);
		al = pango_attr_list_new(); /* the places no longer match */
	}
	free(w->text);
	if (w->attrs)
		pango_attr_list_unref(w->attrs);
	w->text = t;
	w->attrs = al;
}

/* ---------------------------------------------------------------- text */

static PangoLayout *
layout(cairo_t *cr, const Widget *w)
{
	PangoLayout *l = pango_cairo_create_layout(cr);
	pango_layout_set_font_description(l, fdesc);
	pango_layout_set_text(l, w->text ? w->text : "", -1);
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
	setcol(cr, ink, 1);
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
	((Surf *)data)->waiting = false;
}

static const struct wl_callback_listener frame_listener = { .done = frame_done };

static void
draw(Surf *s)
{
	int bw = s->w * s->scale, bh = s->h * s->scale;
	Buf *b;
	cairo_t *cr;
	struct wl_callback *cb;

	if (!s->configured || s->waiting || s->w <= 0 || s->h <= 0 || !(b = getbuf(s->buf, bw, bh)))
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
	cb = wl_surface_frame(s->s);
	wl_callback_add_listener(cb, &frame_listener, s);
	s->waiting = true;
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
	if (s->ls)
		zwlr_layer_surface_v1_destroy(s->ls);
	if (s->s)
		wl_surface_destroy(s->s);
	buf_free(&s->buf[0]);
	buf_free(&s->buf[1]);
	s->ls = NULL;
	s->s = NULL;
	s->configured = s->dirty = s->waiting = false;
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

/* on the desktop as it is now: a new size, a new place, or just new text */
static void
show(Widget *w)
{
	if (editing || !w->text || !*w->text)
		return;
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

static void
run(Widget *w)
{
	int p[2], nul;
	if (w->pid || pipe2(p, O_CLOEXEC) < 0)
		return;
	if ((w->pid = fork()) < 0) {
		w->pid = 0;
		close(p[0]);
		close(p[1]);
		return;
	}
	if (w->pid == 0) {
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGCHLD, SIG_DFL);
		dup2(p[1], 1);
		if ((nul = open("/dev/null", O_RDWR)) >= 0) {
			dup2(nul, 0);
			dup2(nul, 2);
		}
		setenv("TERM", "xterm-256color", 1);
		setenv("COLORTERM", "truecolor", 1);
		execl("/bin/sh", "sh", "-c", w->cmd, (char *)NULL);
		_exit(127);
	}
	close(p[1]);
	w->fd = p[0];
	fcntl(w->fd, F_SETFL, O_NONBLOCK);
	w->outlen = 0;
}

/* the command's output: more of it, or the end */
static void
readout(Widget *w)
{
	char tmp[8192];
	ssize_t n;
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
	close(w->fd);
	w->fd = -1;
	w->pid = 0; /* SIGCHLD is ignored: no zombies */
	w->next = w->every > 0 ? time(NULL) + w->every : 0;
	settext(w, w->out ? w->out : "", w->outlen);
	measure(w);
	show(w);
}

static void
widget_free(Widget *w)
{
	surf_free(&w->surf);
	if (w->fd >= 0)
		close(w->fd);
	free(w->cmd);
	free(w->text);
	free(w->out);
	if (w->attrs)
		pango_attr_list_unref(w->attrs);
	memset(w, 0, sizeof *w);
	w->fd = -1;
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

/* the next word or "quoted string"; NULL at the end */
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
			if (*s == '\\' && s[1])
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
	char buf[4096], *t;
	const char *p = line;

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
	w->cmd = xstrdup(t);
	w->anchor = T | L;
	w->mx = w->my = gap;
	while ((t = word(&p, buf, sizeof buf))) {
		if (!strcmp(t, "on") && (t = word(&p, buf, sizeof buf))) {
			if (strlen(t) >= sizeof w->output) {
				snprintf(err, errsize, "the output name is too long");
				return false;
			}
			memcpy(w->output, t, strlen(t) + 1);
		} else if (!strcmp(t, "every") && (t = word(&p, buf, sizeof buf))) {
			w->every = atoi(t);
		} else if (!strcmp(t, "at") && (t = word(&p, buf, sizeof buf))) {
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
		} else {
			snprintf(err, errsize, "\"%s\" does not belong here", t);
			return false;
		}
	}
	return true;
}

static void
fmtline(const Widget *w, char *s, size_t size)
{
	char cmd[4096];
	size_t n = 0;
	int k;
	for (const char *c = w->cmd; *c && n + 2 < sizeof cmd; c++) {
		if (*c == '"' || *c == '\\')
			cmd[n++] = '\\';
		cmd[n++] = *c;
	}
	cmd[n] = 0;
	k = snprintf(s, size, "%s \"%s\"", w->name, cmd);
	if (*w->output && k >= 0 && (size_t)k < size)
		k += snprintf(s + k, size - k, " on %s", w->output);
	if (k >= 0 && (size_t)k < size)
		k += snprintf(s + k, size - k, " at %s %d,%d", anchorname(w->anchor), w->mx, w->my);
	if (w->every > 0 && k >= 0 && (size_t)k < size)
		snprintf(s + k, size - k, " every %d", w->every);
}

static const char example[] =
	"# One widget a line: NAME \"COMMAND\" [on OUTPUT] [at PLACE X,Y] [every SECONDS]\n"
	"# PLACE: top-left top top-right left center right bottom-left bottom bottom-right;\n"
	"# X,Y: how far from those edges. `desk edit` moves them with the mouse.\n"
	"fetch \"microfetch\" at top-left 40,40\n";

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
			w->fd = -1;
			err[0] = 0;
			if (parseline(line, w, err, sizeof err)) {
				w->line = nlines;
				w->next = 1; /* at once */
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
static void
save(void)
{
	char real[PATH_MAX], tmp[PATH_MAX + 8], buf[8192];
	FILE *f;
	int fd;

	for (int i = 0; i < nws; i++) {
		fmtline(&ws[i], buf, sizeof buf);
		free(lines[ws[i].line]);
		lines[ws[i].line] = xstrdup(buf);
	}
	/* a link (to a dotfiles repo) stays a link: write where it points */
	if (!realpath(cfgpath, real))
		snprintf(real, sizeof real, "%s", cfgpath);
	snprintf(tmp, sizeof tmp, "%s.tmp", real);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0 || !(f = fdopen(fd, "w"))) {
		fprintf(stderr, "desk: could not save %s: %s\n", real, strerror(errno));
		return;
	}
	for (int i = 0; i < nlines; i++)
		fprintf(f, "%s\n", lines[i]);
	if (fflush(f) != 0 || fsync(fd) != 0 || fclose(f) != 0 || rename(tmp, real) < 0) {
		fprintf(stderr, "desk: could not save %s: %s\n", real, strerror(errno));
		unlink(tmp);
	}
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

static void
paint_edit(void *owner, cairo_t *cr, int W, int H)
{
	Output *o = owner;
	int x, y;

	cairo_set_source_rgba(cr, 0, 0, 0, dim);
	cairo_paint(cr);
	for (int i = 0; i < nws; i++) {
		Widget *w = &ws[i];
		if (outof(w) != o || !w->text || !*w->text)
			continue;
		place_xy(w, W, H, &x, &y);
		drawbox(cr, w, x, y);
		setcol(cr, accent, w == sel ? 1 : 0.6);
		if (w == sel) {
			cairo_set_line_width(cr, 2);
			cairo_rectangle(cr, x - 3, y - 3, w->w + 6, w->h + 6);
			cairo_stroke(cr);
		}
		label(cr, w->name, x, y - 6, false);
	}
	if (dragging && sel && outof(sel) == o) {
		double gx[3] = { gap, W / 2.0, W - gap }, gy[3] = { gap, H / 2.0, H - gap };
		if (snapx >= 0)
			guide(cr, gx[snapx] + 0.5, 0, gx[snapx] + 0.5, H);
		if (snapy >= 0)
			guide(cr, 0, gy[snapy] + 0.5, W, gy[snapy] + 0.5);
	}
	setcol(cr, accent, 1);
	label(cr, "drag or Tab: choose, it snaps to the edges and the middle   1-9: place like the numpad"
	      "   arrows: 1 px, with Shift 10   Enter: save   Esc: cancel",
	      W / 2.0, H - 16, true);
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
	editing = false;
	dragging = false;
	sel = NULL;
	pout = NULL;
	for (int i = 0; i < nouts; i++)
		surf_free(&outs[i].edit);
	if (keep) {
		save();
		for (int i = 0; i < nws; i++)
			show(&ws[i]);
	} else {
		rebuild = true; /* back to what the file says */
	}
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
		dragx = (int)(px - offx);
		dragy = (int)(py - offy);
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
	(void)t;
	if (!editing || !pout || button != BTN_LEFT)
		return;
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		sel = NULL;
		for (int i = nws - 1; i >= 0; i--) {
			Widget *w = &ws[i];
			if (outof(w) != pout || !w->text || !*w->text)
				continue;
			place_xy(w, pout->edit.w, pout->edit.h, &x, &y);
			if (px >= x && px < x + w->w && py >= y && py < y + w->h) {
				sel = w;
				dragging = true;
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
	(void)d;
	(void)k;
	(void)f;
	(void)size;
	close(fd); /* only key codes are used: the same on every layout */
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

static void
k_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s)
{
	(void)d;
	(void)k;
	(void)serial;
	(void)s;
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

static void
k_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t t, uint32_t key, uint32_t state)
{
	static const int kp[] = { KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9 };
	Output *o;
	int x, y, step = shift ? 10 : 1;
	(void)d;
	(void)k;
	(void)serial;
	(void)t;
	if (!editing || state != WL_KEYBOARD_KEY_STATE_PRESSED)
		return;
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
		for (int i = 1; i <= nws; i++) {
			Widget *w = &ws[(from + i + nws) % nws];
			if (w->text && *w->text) {
				sel = w;
				break;
			}
		}
		redraw_edit();
		return;
	}
	if (key == KEY_TAB && !dragging && nws) {
		/* the next widget that shows something */
		int i = sel ? (int)(sel - ws) : -1;
		for (int n = 0; n < nws; n++) {
			i = (i + (shift ? nws - 1 : 1)) % nws;
			if (ws[i].text && *ws[i].text)
				break;
		}
		sel = &ws[i];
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
		setplace(sel, x, y, -1, -1, o->edit.w, o->edit.h);
	}
	redraw_edit();
}

static void
k_mods(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t g)
{
	(void)d;
	(void)k;
	(void)serial;
	(void)lat;
	(void)lock;
	(void)g;
	shift = dep & 1;
}

static void
k_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay)
{
	(void)d;
	(void)k;
	(void)rate;
	(void)delay;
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
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !kbd) {
		kbd = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(kbd, &kbd_listener, NULL);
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
	(void)d;
	(void)o;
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
		seat = wl_registry_bind(r, name, &wl_seat_interface, v < 3 ? v : 3);
		wl_seat_add_listener(seat, &seat_listener, NULL);
	} else if (!strcmp(iface, wl_output_interface.name) && nouts < MAXOUT) {
		Output *o = &outs[nouts++];
		memset(o, 0, sizeof *o);
		o->gid = name;
		o->scale = 1;
		o->wo = wl_registry_bind(r, name, &wl_output_interface, v < 4 ? v : 4);
		wl_output_add_listener(o->wo, &out_listener, o);
		if (started)
			rebuild = true; /* a screen was plugged in */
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
			surf_free(&ws[j].surf);
		}
		surf_free(&outs[i].edit);
		wl_output_release(outs[i].wo);
		memmove(&outs[i], &outs[i + 1], (size_t)(nouts - i - 1) * sizeof *outs);
		nouts--;
		rebuild = true;
		return;
	}
}

static const struct wl_registry_listener reg_listener = { .global = reg_global, .global_remove = reg_remove };

/* ---------------------------------------------------------------- main */

/* the running desk listens here: `desk edit`, `desk reload`, `desk quit` */
static void
sockname(struct sockaddr_un *a, socklen_t *len)
{
	memset(a, 0, sizeof *a);
	a->sun_family = AF_UNIX;
	*len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 +
		(size_t)snprintf(a->sun_path + 1, sizeof a->sun_path - 1, "desk-%d", (int)getuid()));
}

static int
tell(const char *what)
{
	struct sockaddr_un a;
	socklen_t len;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	sockname(&a, &len);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, len) < 0) {
		fprintf(stderr, "desk: not running\n");
		return 1;
	}
	if (write(fd, what, strlen(what)) < 0)
		return 1;
	close(fd);
	return 0;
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
	fputs("usage: desk [edit | reload | quit]\n", stderr);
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
		return tell(argv[1]);
	}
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

	for (;;) {
		struct pollfd pfd[3 + MAXW];
		int np = 3, timeout = -1;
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
				int ms = (int)(w->next - now) * 1000;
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
		for (int i = 0; i < nws; i++)
			if (ws[i].fd >= 0)
				pfd[np++] = (struct pollfd){ .fd = ws[i].fd, .events = POLLIN };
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
		if (pfd[2].revents & POLLIN) {
			int c;
			while ((c = accept4(lsock, NULL, NULL, SOCK_CLOEXEC)) >= 0) {
				char buf[32] = { 0 };
				struct pollfd cp = { .fd = c, .events = POLLIN };
				if (poll(&cp, 1, 500) > 0 && read(c, buf, sizeof buf - 1) > 0)
					command(buf);
				close(c);
			}
		}
		for (int i = 0; i < nws; i++)
			if (ws[i].fd >= 0) {
				for (int j = 3; j < np; j++)
					if (pfd[j].fd == ws[i].fd && pfd[j].revents)
						readout(&ws[i]);
			}
	}
}
