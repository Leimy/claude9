#include <u.h>
#include <libc.h>
#include "claude.h"

/*
 * What the model's tools may do to files without asking, and
 * how to take it back.
 *
 * Every tool that changes a file calls guardcreate, guardedit
 * or guarddelete before touching it, and guarddone after.
 * The first call applies the policy (asking the user through
 * Guard.ask when the policy says to) and then saves the old
 * contents; if either fails the tool must change nothing and
 * return the error to the model.  mk goes through guardmk,
 * which is policy only: nothing records what a recipe does.
 *
 * This is protection against mistakes, not a sandbox.  Paths
 * are compared by name after cleanname, so a bind can alias
 * around it, and an mk recipe runs with the user's authority.
 *
 * Locking: g->lk guards every field that changes.  It is
 * never held while asking, since that waits for a human.
 */

/* reasons to ask; a grant ("always") is a set of these for a directory */
enum {
	Goutside	= 1<<0,
	Gbuild		= 1<<1,
	Gdelete		= 1<<2,
	Goverwrite	= 1<<3,
	Gshrink		= 1<<4,
	Ggit		= 1<<5,
	Gtarget		= 1<<6,

	Shrinkmin	= 400,	/* smaller files may shrink freely */
	Difflines	= 30,	/* lines shown per side of a diff */
	Diffwidth	= 200,	/* bytes shown per line */
	Statmax		= 1024*1024,	/* larger old files are not read for the question */
};

static struct {
	int bit;
	char *why;
} whys[] = {
	{ Goutside,	"it is outside the project directory" },
	{ Gbuild,	"it is a build file or script, whose commands run as you" },
	{ Gdelete,	"it deletes something this session did not create" },
	{ Goverwrite,	"it replaces an existing file wholesale" },
	{ Gshrink,	"it removes more than half of the file" },
	{ Ggit,		"it is inside .git" },
	{ Gtarget,	"that is not a plain build target" },
};

/* true if path is dir or below it; both must be clean */
static int
under(char *dir, char *path)
{
	int n;

	if(strcmp(dir, "/") == 0)
		return path[0] == '/';
	n = strlen(dir);
	return strncmp(dir, path, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

/* clean absolute form of path; caller frees */
static char*
abspath(char *path)
{
	char wd[1024], *p;

	if(path == nil || path[0] == '\0')
		path = ".";
	if(path[0] == '/' || path[0] == '#')
		p = esmprint("%s", path);
	else{
		if(getwd(wd, sizeof wd) == nil)
			strcpy(wd, "/");
		p = esmprint("%s/%s", wd, path);
	}
	return cleanname(p);
}

static char*
parentdir(char *path)
{
	char *s, *p;

	s = estrdup(path);
	p = strrchr(s, '/');
	if(p == s)
		s[1] = '\0';
	else if(p != nil)
		*p = '\0';
	return s;
}

/* true if dir is $home or something above it */
static int
coverhome(char *dir)
{
	char *home;
	int r;

	home = getenv("home");
	if(home == nil)
		return strcmp(dir, "/") == 0;
	r = under(dir, home);
	free(home);
	return r;
}

/*
 * Control files the model is meant to write: sub-agent sessions
 * (which have guards of their own) and acme windows.  Acme's
 * event files are left out, since writing one runs commands.
 */
static int
exempt(char *path)
{
	static char *acme[] = {
		"ctl", "body", "tag", "addr", "data", "xdata", "errors",
	};
	char *p;
	int i;

	if(under("/mnt/claudesub", path))
		return 1;
	if(!under("/mnt/acme", path))
		return 0;
	p = strrchr(path, '/') + 1;
	for(i = 0; i < nelem(acme); i++)
		if(strcmp(p, acme[i]) == 0)
			return 1;
	return 0;
}

/* names that are services or devices: no contents to save or restore */
static int
synthetic(char *path)
{
	static char *dir[] = {
		"/dev", "/env", "/fd", "/mnt", "/net", "/net.alt", "/proc", "/srv",
	};
	int i;

	if(path[0] == '#')
		return 1;
	if(under("/mnt/term", path))
		return 0;	/* a drawterm client's real files */
	for(i = 0; i < nelem(dir); i++)
		if(under(dir[i], path))
			return 1;
	return 0;
}

static int
buildfile(char *path)
{
	char *p;
	int n;

	p = strrchr(path, '/');
	p = p != nil ? p+1 : path;
	if(strstr(p, "mkfile") != nil)
		return 1;
	n = strlen(p);
	return n > 3 && (strcmp(p+n-3, ".mk") == 0 || strcmp(p+n-3, ".rc") == 0);
}

static int
ingit(char *path)
{
	int n;

	if(strstr(path, "/.git/") != nil)
		return 1;
	n = strlen(path);
	return n >= 5 && strcmp(path+n-5, "/.git") == 0;
}

/*
 * The question is shown on the user's terminal and its text
 * comes from the model, so nothing in it may move the cursor
 * or, in a path, start a new line.
 */
static char*
scrub(char *s, int nl)
{
	char *p;

	for(p = s; *p != '\0'; p++)
		if((uchar)*p < ' ' && *p != '\t' && (*p != '\n' || !nl) || *p == 0x7f)
			*p = '?';
	return s;
}

static long
countlines(char *s)
{
	long n;

	n = 0;
	for(; *s != '\0'; s++)
		if(*s == '\n' || s[1] == '\0')
			n++;
	return n;
}

static char*
nextline(char *s)
{
	char *p;

	p = strchr(s, '\n');
	return p != nil ? p+1 : s + strlen(s);
}

static void
showlines(Fmt *f, char *mark, char *s, char *e)
{
	char buf[Diffwidth+1], *p;
	int i, n;

	for(i = 0; s < e; s = p){
		p = nextline(s);
		if(i++ == Difflines){
			fmtprint(f, "    %s ... %ld bytes more\n", mark, (long)(e - s));
			return;
		}
		n = p - s;
		if(n > 0 && s[n-1] == '\n')
			n--;
		if(n > Diffwidth)
			n = Diffwidth;
		memmove(buf, s, n);
		buf[n] = '\0';
		fmtprint(f, "    %s %s\n", mark, buf);
	}
}

/* the changed region: everything between the common head and tail */
static void
shortdiff(Fmt *f, char *old, char *new)
{
	char *o, *n, *oe, *ne, *op, *np;
	long ln;

	ln = 1;
	for(o = old, n = new; *o != '\0' && *n != '\0'; o = op, n = np){
		op = nextline(o);
		np = nextline(n);
		if(op - o != np - n || memcmp(o, n, op - o) != 0)
			break;
		ln++;
	}
	oe = o + strlen(o);
	ne = n + strlen(n);
	while(oe > o && ne > n){
		for(op = oe-1; op > o && op[-1] != '\n'; op--)
			;
		for(np = ne-1; np > n && np[-1] != '\n'; np--)
			;
		if(oe - op != ne - np || memcmp(op, np, oe - op) != 0)
			break;
		oe = op;
		ne = np;
	}
	fmtprint(f, "  line %ld:\n", ln);
	showlines(f, "-", o, oe);
	showlines(f, "+", n, ne);
}

/*
 * Ask about the reasons in bits that no grant covers.  what is
 * the headline, detail (may be nil) follows it, and gdir is the
 * directory an "always" answer would cover.  Returns nil to
 * proceed or the error for the model.
 */
static char*
approve(Guard *g, int bits, char *gdir, char *path, char *what, char *detail)
{
	Fmt f;
	Grant *gr;
	char *text, *reason, *err, *shown;
	int i, exact, r;

	qlock(&g->lk);
	if(g->off)
		bits = 0;
	for(gr = g->grants; gr != nil; gr = gr->next)
		if(gr->exact ? strcmp(gr->dir, path) == 0 : under(gr->dir, path))
			bits &= ~gr->bits;
	qunlock(&g->lk);
	if(bits == 0)
		return nil;

	/* never let one keystroke open up all of $home */
	exact = coverhome(gdir);
	fmtstrinit(&f);
	fmtprint(&f, "%s\n", what);
	for(i = 0; i < nelem(whys); i++)
		if(bits & whys[i].bit)
			fmtprint(&f, "  because %s\n", whys[i].why);
	if(detail != nil)
		fmtprint(&f, "%s", detail);
	shown = scrub(estrdup(exact ? path : gdir), 0);
	fmtprint(&f, "  (always = the same for %s%s, this session)\n",
		shown, exact ? " only" : " and below");
	free(shown);
	text = scrub(fmtstrflush(&f), 1);

	reason = nil;
	r = g->ask != nil ? g->ask(g->aux, text, &reason) : Askno;
	free(text);
	if(r == Askno){
		err = esmprint("error: not done: the user did not approve this%s%s.  "
			"Do not try to get the same effect another way; "
			"do something else or ask the user.",
			reason != nil && reason[0] != '\0' ? ": " : "",
			reason != nil ? reason : "");
		free(reason);
		return err;
	}
	free(reason);
	if(r == Askalways){
		gr = emallocz(sizeof *gr, 1);
		gr->bits = bits;
		gr->dir = estrdup(exact ? path : gdir);
		gr->exact = exact;
		qlock(&g->lk);
		gr->next = g->grants;
		g->grants = gr;
		qunlock(&g->lk);
	}
	return nil;
}

/* reasons that depend only on the name */
static int
pathbits(Guard *g, char *path)
{
	int bits;

	bits = 0;
	qlock(&g->lk);
	if(g->root == nil || !under(g->root, path))
		bits |= Goutside;
	qunlock(&g->lk);
	if(buildfile(path))
		bits |= Gbuild;
	if(ingit(path))
		bits |= Ggit;
	return bits;
}

/* record what path looks like now, to notice later changes */
static void
stamp(Ckpt *e)
{
	Dir *d;

	d = dirstat(e->path);
	e->exists = d != nil;
	if(d != nil){
		e->qid = d->qid;
		e->length = d->length;
		free(d);
	}
}

/* is path still as the last tool left it? */
static int
current(Ckpt *e)
{
	Dir *d;
	int r;

	d = dirstat(e->path);
	if(d == nil)
		return !e->exists;
	r = e->exists && d->qid.path == e->qid.path
		&& d->qid.vers == e->qid.vers && d->length == e->length;
	free(d);
	return r;
}

/* did this session create path, with nobody else changing it since? */
static int
ours(Guard *g, char *path)
{
	Ckpt *e;
	int r, first;

	r = 0;
	first = 1;
	qlock(&g->lk);
	for(e = g->ckpts; e != nil; e = e->next){
		if(!e->touched || strcmp(e->path, path) != 0)
			continue;
		if(first && !current(e))
			break;
		first = 0;
		if(!e->existed){
			r = 1;
			break;
		}
	}
	qunlock(&g->lk);
	return r;
}

static int
copyfile(char *from, char *to, ulong perm)
{
	enum { Bufsize = 8192 };
	char *buf;
	long n;
	int in, out;

	in = open(from, OREAD);
	if(in < 0)
		return -1;
	out = create(to, OWRITE, perm);
	if(out < 0){
		close(in);
		return -1;
	}
	/* not on the stack: thread stacks are small */
	buf = emalloc(Bufsize);
	while((n = read(in, buf, Bufsize)) > 0)
		if(write(out, buf, n) != n){
			n = -1;
			break;
		}
	free(buf);
	close(in);
	if(close(out) < 0)
		n = -1;
	return n < 0 ? -1 : 0;
}

static int
mkdirs(char *path)
{
	char *s, *p;
	Dir *d;
	int fd;

	s = estrdup(path);
	for(p = s+1;; p++){
		if(*p != '/' && *p != '\0')
			continue;
		if(*p == '\0' || p[1] != '\0'){
			char c;

			c = *p;
			*p = '\0';
			d = dirstat(s);
			if(d == nil){
				fd = create(s, OREAD, DMDIR|0700);
				if(fd < 0){
					free(s);
					return -1;
				}
				close(fd);
			}
			free(d);
			*p = c;
			if(c == '\0')
				break;
		}
	}
	free(s);
	return 0;
}

/*
 * Save path's contents before its first change in this prompt.
 * Failing to save is an error for the tool: a change that
 * cannot be undone is not made.
 */
static char*
checkpoint(Guard *g, char *path)
{
	Ckpt *e;
	Dir *d;
	char *index, *err;
	int fd;

	if(synthetic(path))
		return nil;
	qlock(&g->lk);
	for(e = g->ckpts; e != nil && e->group == g->group; e = e->next)
		if(strcmp(e->path, path) == 0){
			qunlock(&g->lk);
			return nil;
		}
	e = emallocz(sizeof *e, 1);
	e->group = g->group;
	e->path = estrdup(path);
	if(mkdirs(g->dir) < 0){
		err = esmprint("error: cannot make backup directory %s: %r; nothing changed", g->dir);
		goto Err;
	}
	d = dirstat(path);
	if(d != nil){
		e->existed = d->qid.type & QTDIR ? 2 : 1;
		e->mode = d->mode & 0777;
		if(e->existed == 1 && d->length > 0){
			e->file = esmprint("%s/%d", g->dir, g->seq);
			if(copyfile(path, e->file, 0600) < 0){
				err = esmprint("error: cannot back up %s: %r; nothing changed", path);
				free(d);
				goto Err;
			}
		}
		free(d);
	}
	/* for a human picking through the directory after the server is gone */
	index = esmprint("%s/index", g->dir);
	fd = open(index, OWRITE);
	if(fd < 0)
		fd = create(index, OWRITE, 0600);
	if(fd >= 0){
		seek(fd, 0, 2);
		fprint(fd, "%d prompt %d %s %s\n", g->seq, g->group,
			e->existed == 0 ? "absent" : e->existed == 2 ? "directory"
			: e->file != nil ? "saved" : "empty", path);
		close(fd);
	}
	free(index);
	g->seq++;
	e->next = g->ckpts;
	g->ckpts = e;
	qunlock(&g->lk);
	return nil;
Err:
	qunlock(&g->lk);
	free(e->path);
	free(e->file);
	free(e);
	return err;
}

/* the common tail of the three file checks; frees path, what, detail */
static char*
settle(Guard *g, int bits, char *path, char *what, char *detail)
{
	char *err, *dir;

	if(under(g->base, path))
		err = esmprint("error: not done: %s holds the user's backups", g->base);
	else{
		dir = parentdir(path);
		err = approve(g, bits, dir, path, what, detail);
		free(dir);
		if(err == nil)
			err = checkpoint(g, path);
	}
	free(path);
	free(what);
	free(detail);
	return err;
}

static char*
headline(char *verb, char *path, char *extra)
{
	char *p, *s;

	p = scrub(estrdup(path), 0);
	s = esmprint("%s %s%s", verb, p, extra);
	free(p);
	return s;
}

/* before create_file writes data to path */
char*
guardcreate(Guard *g, char *path, char *data)
{
	Dir *d;
	Fmt f;
	char *old, *what, extra[128];
	int bits, fd;

	if(g == nil)
		return nil;
	path = abspath(path);
	if(exempt(path)){
		free(path);
		return nil;
	}
	bits = pathbits(g, path);
	old = nil;
	d = dirstat(path);
	if(d != nil && (d->qid.type & QTDIR) == 0 && d->length > 0){
		if(!ours(g, path))
			bits |= Goverwrite;
		if(d->length <= Statmax && !synthetic(path)
		&& (fd = open(path, OREAD)) >= 0){
			old = readfile(fd);
			close(fd);
		}
		if(old != nil)
			snprint(extra, sizeof extra, " (%ld lines -> %ld lines)",
				countlines(old), countlines(data));
		else
			snprint(extra, sizeof extra, " (%lld bytes -> %ld bytes)",
				d->length, (long)strlen(data));
		what = headline("OVERWRITE", path, extra);
	}else
		what = headline(d != nil ? "WRITE" : "CREATE", path, "");
	free(d);
	fmtstrinit(&f);
	shortdiff(&f, old != nil ? old : "", data);
	free(old);
	return settle(g, bits, path, what, fmtstrflush(&f));
}

/* before an edit tool turns old (the whole file) into new */
char*
guardedit(Guard *g, char *path, char *old, char *new)
{
	Fmt f;
	long n;
	int bits;

	if(g == nil)
		return nil;
	path = abspath(path);
	if(exempt(path)){
		free(path);
		return nil;
	}
	bits = pathbits(g, path);
	n = strlen(old);
	if(n >= Shrinkmin && strlen(new) < n/2 && !ours(g, path))
		bits |= Gshrink;
	fmtstrinit(&f);
	shortdiff(&f, old, new);
	return settle(g, bits, path, headline("EDIT", path, ""), fmtstrflush(&f));
}

/* before delete_file removes path */
char*
guarddelete(Guard *g, char *path)
{
	Dir *d;
	char extra[64];
	int bits;

	if(g == nil)
		return nil;
	path = abspath(path);
	d = dirstat(path);
	if(d == nil){
		free(path);
		return nil;	/* let remove report it */
	}
	bits = pathbits(g, path);
	if(!ours(g, path))
		bits |= Gdelete;
	if(d->qid.type & QTDIR)
		snprint(extra, sizeof extra, " (directory)");
	else
		snprint(extra, sizeof extra, " (%lld bytes)", d->length);
	free(d);
	return settle(g, bits, path, headline("DELETE", path, extra), nil);
}

/*
 * Before mk runs.  Options that name another mkfile and
 * variable assignments (CC=anything) would let the model supply
 * the commands, so those are refused outright.
 */
char*
guardmk(Guard *g, char *dir, char *args)
{
	static char *flags[] = { "-a", "-e", "-i", "-k", "-n", "-s", "-t" };
	static char *plain[] = { "all", "clean", "tests" };
	char *buf, *tok[64], *what, *extra, *err;
	int i, j, n, bits;

	if(g == nil)
		return nil;
	bits = 0;
	buf = estrdup(args != nil ? args : "");
	/* split exactly as toolmk does: no quoting, or -f could hide in quotes */
	n = getfields(buf, tok, nelem(tok), 1, " \t\n");
	for(i = 0; i < n; i++){
		if(strchr(tok[i], '=') != nil || tok[i][0] == '-'){
			for(j = 0; j < nelem(flags); j++)
				if(strcmp(tok[i], flags[j]) == 0)
					break;
			if(j == nelem(flags)){
				err = esmprint("error: mk not run: argument '%s' is not "
					"allowed.  Use target names and -a -e -i -k -n -s -t only.",
					tok[i]);
				free(buf);
				return err;
			}
			continue;
		}
		for(j = 0; j < nelem(plain); j++)
			if(strcmp(tok[i], plain[j]) == 0)
				break;
		if(j == nelem(plain))
			bits |= Gtarget;
	}
	free(buf);
	dir = abspath(dir);
	qlock(&g->lk);
	if(g->root == nil || !under(g->root, dir))
		bits |= Goutside;
	qunlock(&g->lk);
	extra = esmprint(" in %s", dir);
	what = headline("RUN mk", args != nil ? args : "", extra);
	err = approve(g, bits, dir, dir, what, nil);
	free(extra);
	free(what);
	free(dir);
	return err;
}

/* after a tool has changed path (or tried to) */
void
guarddone(Guard *g, char *path)
{
	Ckpt *e;

	if(g == nil)
		return;
	path = abspath(path);
	qlock(&g->lk);
	for(e = g->ckpts; e != nil && e->group == g->group; e = e->next)
		if(strcmp(e->path, path) == 0){
			e->touched = 1;
			stamp(e);
			break;
		}
	qunlock(&g->lk);
	free(path);
}

/* a new prompt: the unit undo works in */
void
guardprompt(Guard *g)
{
	if(g == nil)
		return;
	qlock(&g->lk);
	g->group++;
	qunlock(&g->lk);
}

/*
 * Set the directory the model may work in; nil or "-" clears
 * it.  Returns nil or a static error string.
 */
char*
guardroot(Guard *g, char *dir)
{
	Dir *d;
	int isdir;

	if(dir != nil && (dir[0] == '\0' || strcmp(dir, "-") == 0))
		dir = nil;
	if(dir != nil){
		if(dir[0] != '/')
			return "project directory must be an absolute path";
		dir = abspath(dir);
		d = dirstat(dir);
		isdir = d != nil && (d->qid.type & QTDIR);
		free(d);
		if(!isdir || coverhome(dir)){
			free(dir);
			return isdir ? "project directory must not contain all of $home"
				: "project directory does not exist";
		}
	}
	qlock(&g->lk);
	free(g->root);
	g->root = dir;
	qunlock(&g->lk);
	return nil;
}

static void
ckptfree(Ckpt *e)
{
	free(e->path);
	free(e->file);
	free(e);
}

/* one line per file changed, newest prompt first; caller frees */
char*
guardchanges(Guard *g)
{
	Fmt f;
	Ckpt *e;

	fmtstrinit(&f);
	qlock(&g->lk);
	for(e = g->ckpts; e != nil; e = e->next){
		if(!e->touched)
			continue;
		fmtprint(&f, "prompt %d: %s %s", e->group,
			!e->existed ? "created" : !e->exists ? "deleted" : "changed",
			e->path);
		if(e->file != nil)
			fmtprint(&f, " (was %s)", e->file);
		fmtprint(&f, "\n");
	}
	qunlock(&g->lk);
	return fmtstrflush(&f);
}

/* put one file back; the version being replaced is saved beside the backup */
static int
restore(Guard *g, Ckpt *e)
{
	Dir *d, nd;
	char *save;
	int fd, r;

	d = dirstat(e->path);
	if(d != nil && (d->qid.type & QTDIR) == 0 && d->length > 0){
		save = esmprint("%s/%d.undone", g->dir, g->seq++);
		r = copyfile(e->path, save, 0600);
		free(save);
		if(r < 0){
			free(d);
			return -1;
		}
	}
	r = 0;
	if(e->existed == 0){
		if(d != nil)
			r = remove(e->path);
	}else if(e->existed == 2){
		if(d == nil){
			fd = create(e->path, OREAD, DMDIR|e->mode);
			r = fd;
			if(fd >= 0)
				close(fd);
		}
	}else{
		r = copyfile(e->file != nil ? e->file : "/dev/null", e->path, e->mode);
		if(r >= 0){
			nulldir(&nd);
			nd.mode = e->mode;
			dirwstat(e->path, &nd);	/* best effort */
		}
	}
	free(d);
	return r < 0 ? -1 : 0;
}

/*
 * Undo every file change of the most recent prompt that made
 * any.  Refuses, changing nothing, if a file was changed by
 * someone else since, unless force is set.  Returns nil or an
 * error; caller frees.
 */
char*
guardundo(Guard *g, int force)
{
	Ckpt *e, *o;
	char *err;
	int group;

	err = nil;
	qlock(&g->lk);
	while((e = g->ckpts) != nil && !e->touched){
		g->ckpts = e->next;
		ckptfree(e);
	}
	if(e == nil){
		qunlock(&g->lk);
		return estrdup("nothing to undo");
	}
	group = e->group;
	if(!force)
		for(; e != nil && e->group == group; e = e->next)
			if(e->touched && !current(e)){
				err = esmprint("%s has changed since; nothing undone "
					"(use force to undo anyway)", e->path);
				qunlock(&g->lk);
				return err;
			}
	while((e = g->ckpts) != nil && e->group == group){
		if(e->touched){
			if(restore(g, e) < 0){
				err = esmprint("restore %s: %r; stopped there", e->path);
				break;
			}
			/* the older prompts' record of this file must match again */
			for(o = e->next; o != nil; o = o->next)
				if(o->touched && strcmp(o->path, e->path) == 0){
					stamp(o);
					break;
				}
		}
		g->ckpts = e->next;
		ckptfree(e);
	}
	qunlock(&g->lk);
	return err;
}

/*
 * base holds every session's backups; name is this session's
 * directory in it, made when first needed.
 */
Guard*
guardnew(char *base, char *name, int (*ask)(void*, char*, char**), void *aux)
{
	Guard *g;

	g = emallocz(sizeof *g, 1);
	g->base = abspath(base);
	g->dir = esmprint("%s/%s", g->base, name);
	g->ask = ask;
	g->aux = aux;
	g->group = 1;
	return g;
}

/* the backups themselves stay on disk */
void
guardfree(Guard *g)
{
	Ckpt *e;
	Grant *gr;

	if(g == nil)
		return;
	while((e = g->ckpts) != nil){
		g->ckpts = e->next;
		ckptfree(e);
	}
	while((gr = g->grants) != nil){
		g->grants = gr->next;
		free(gr->dir);
		free(gr);
	}
	free(g->root);
	free(g->base);
	free(g->dir);
	free(g);
}
