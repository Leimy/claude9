#include <u.h>
#include <libc.h>
#include <fcall.h>
#include <auth.h>
#include <bio.h>
#include <thread.h>
#include <9p.h>
#include "json.h"
#include "claude.h"

/*
 * Qid paths are QPATH(sid, type) = sid<<8 | type.  Root-level
 * files (Qclone..Qgraphlive) use their bare enum value as the
 * whole path, i.e. sid 0 -- and so do session 0's files.  The
 * two ranges stay disjoint only because every root type is
 * numerically below Qsess and every per-session type is Qsess
 * or above.  Keep it that way: add new root files between
 * Qgraphlive and Qsess, and new session files after Qsess, or
 * session 0's qids will collide with a root file's.
 */
enum {
	Qroot,
	Qclone,
	Qmodels,
	Qgraph,
	Qgraphlive,
	Qnew,
	Qsess,
	Qctl,
	Qprompt,
	Qconv,
	Qmodel,
	Qtokens,
	Qsystem,
	Qusage,
	Qerror,
	Qstream,
	Qthinking,
	Qeffort,
	Qprovider,
	Qbaseurl,
	Qadvisor,
	Qrequests,
	/*
	 * The approval tree, reached only by attaching with the
	 * name "approve" (see okread).  Every type from Qok on
	 * belongs to it, and its sid field is the session's id
	 * plus one, or 0 for all sessions.
	 */
	Qok,
	Qokpending,
	Qokctl,
	Qokchanges,
};

#define QPATH(sid, type)	((uvlong)(sid)<<8 | (type))
#define QSID(path)		((int)((path)>>8))
#define QTYPE(path)		((int)((path)&0xff))

typedef struct Gate Gate;
typedef struct Session Session;
struct Session {
	int id;
	char *name;
	char *parent;	/* optional: name of the session that spawned this one, for graph tracking */
	Conv *conv;
	char *lastreply;
	char *lasterror;
	char *lastreqs;	/* request log of the last prompt (ctl reqlog), or nil */
	Usage usage;
	int ref;	/* held by users outside the list; guarded by sessionlk */
	int unlinked;	/* removed from session list; guarded by sessionlk */
	QLock lk;
	int busy;	/* prompt round in flight; guarded by lk */
	long lastact;	/* time(0) of last busy transition; guarded by lk */
	/* streaming */
	QLock streamlk;
	Rendez streamrz;
	Sbuf stream;
	int streamdone;
	int streamgen;
	int closed;	/* session destroyed; guarded by streamlk */
	/* auto-continue on max_tokens or tool-loop round cap */
	int autocont;	/* max auto-continue rounds; 0 = disabled */
	int gated;	/* serialize prompts with other gated sessions on the same baseurl; guarded by lk */
	/*
	 * Cancellation (see cancellocked).  All guarded by lk, and
	 * valid only while busy: doprompt sets them when it marks the
	 * session busy and clears them when it finishes.
	 */
	Req *promptreq;	/* the prompt write in flight; lets a Tflush find its session's round */
	int wtid;	/* libthread id of the thread running that write, for threadint */
	Gate *waitgate;	/* gate this prompt may be queued on, or nil */
	Session *next;
};

typedef struct Faux Faux;
struct Faux {
	Session *clone;		/* Qclone: session allocated on first read */
	/* Qstream read cursor; see streamread */
	int streamoff;
	int streamgen;		/* -1 = not latched, >=0 = latched generation */
	int streamopengen;	/* s->streamgen at open time */
	int streamidle;		/* stream was idle (done) at open time */
	Req *curreq;		/* in-progress stream/graph read; guarded by streamlk/graphlk */
	int flushing;		/* curreq has been flushed; guarded by streamlk/graphlk */
	/* Qgraph long-poll state; see graphread */
	char *graphbuf;		/* snapshot currently being delivered, or nil */
	int graphlen;
	int graphoff;
	int graphgen;		/* -1 = never delivered; else generation graphbuf is from */
	int grapheof;		/* Qgraph only: EOF already returned on this fid */
};

static Srv clsrv;

static char *apikey;
static char *openaikey;	/* nil if $OPENAI_API_KEY not set */
static int defprov;	/* default provider for new sessions (-P; anthropic) */
static char *defmodel;	/* nil until -M or per-provider default applied */
static int defmaxtokens = 16384;
static int defmaxrounds = 0;	/* 0 = Defmaxrounds; -r overrides */
static char *defsysprompt = nil;
static char *skillsdir = nil;
static char *defskills = nil;
static char *namepath = "/mnt/names/name";

static Session *sessions;
static int nextsid;
static QLock sessionlk;

/*
 * Questions waiting for the user (see guardask).  asklk guards
 * the list, every field of its entries, and the two defaults,
 * and is a leaf lock.
 */
typedef struct Ask Ask;
struct Ask {
	int id;
	int sid;
	char *name;	/* session name */
	char *text;
	int seen;	/* some client has read it */
	int seenall;	/* ... one that reads every session's questions */
	int answer;	/* -1 until answered */
	char *reason;
	Ask *next;
};

enum {
	Asktimeout = 20,	/* seconds for a client to read a question */
};

static Ask *asks;
static int nextask = 1;
static QLock asklk;
static char *defroot;	/* project directory of new sessions, or nil */
static int defguardoff;

static int guardask(void*, char*, char**);
static char* undobase(void);

/*
 * Prompt gates.  A session with gated set takes the gate for its
 * baseurl for the whole of a prompt round (doprompt), so two gated
 * sessions aimed at the same server -- typically a local llama.cpp
 * that can run only one large model at a time -- queue instead of
 * thrashing it.  Gates are keyed by baseurl string, created on
 * first use and never freed (there are only a handful of urls).
 * gateslk guards only the list and is a leaf lock.
 *
 * The gate is a held flag plus a Rendez under lk, not a bare
 * QLock held for the whole round, because a queued prompt must be
 * cancellable.  A blocked qlock cannot be woken early: libc's
 * qlock retries its rendezvous when it is broken, so neither
 * threadint nor a flush gets a waiter out.  With rsleep the
 * waiter re-tests its session's cancel flag on every wakeup, and
 * cancellocked wakes the gate it is queued on.
 *
 * Lock order: Session.lk, then Gate.lk.  gateenter takes only
 * Gate.lk and reads the cancel flag without Session.lk, so the
 * two never nest the other way.
 */
struct Gate {
	char *url;
	QLock lk;
	Rendez rz;
	int held;	/* some prompt is running against this baseurl; guarded by lk */
	Gate *next;
};

static Gate *gates;
static QLock gateslk;

static Gate*
gateget(char *url)
{
	Gate *g;

	qlock(&gateslk);
	for(g = gates; g != nil; g = g->next)
		if(strcmp(g->url, url) == 0)
			break;
	if(g == nil){
		g = emallocz(sizeof *g, 1);
		g->url = estrdup(url);
		g->rz.l = &g->lk;
		g->next = gates;
		gates = g;
	}
	qunlock(&gateslk);
	return g;
}

/*
 * Wait for g to be free and take it.  Returns 1 with the gate
 * held, or 0 (gate not held) if s was cancelled while queued or
 * before it got here -- a cancelled prompt must not start a model
 * run, even if the gate happens to be free.
 */
static int
gateenter(Gate *g, Session *s)
{
	qlock(&g->lk);
	while(g->held && !s->conv->cancel)
		rsleep(&g->rz);
	if(s->conv->cancel){
		qunlock(&g->lk);
		return 0;
	}
	g->held = 1;
	qunlock(&g->lk);
	return 1;
}

static void
gateleave(Gate *g)
{
	qlock(&g->lk);
	g->held = 0;
	/* wake all: a woken waiter may be cancelled and decline the gate */
	rwakeupall(&g->rz);
	qunlock(&g->lk);
}

/*
 * Ask the prompt round in flight on s to stop.  Caller holds
 * s->lk.  Returns 1 if there was a round to cancel, 0 if s is
 * idle (an idle cancel must do nothing: the flag is cleared at the
 * start of each prompt, but a flag left set would still be seen by
 * anything reading it in between).
 *
 * Three things are needed, because a round can be in three
 * states.  The flag alone stops it at its next checkpoint
 * (stream readers test it every line, sendonce and
 * claudeconverse between rounds, exectool before each tool).  A
 * threadint on the worker breaks a read blocked in webfs so the
 * checkpoint is reached now instead of at the next chunk; note
 * that it only helps a thread that is blocked, and a stray one is
 * absorbed by whatever it next blocks on -- harmless while the
 * round is being torn down, which is why wtid is cleared under
 * lk before doprompt responds.  And a wake of the gate breaks a
 * prompt still queued.
 *
 * Tool worker threads (runtools, several calls in one turn) are
 * not interrupted; a single tool runs on the worker thread itself
 * and is.  A long mk is left to finish or be killed by hand.
 */
static int
cancellocked(Session *s)
{
	Gate *g;

	if(!s->busy)
		return 0;
	s->conv->cancel = 1;
	if(s->wtid != 0)
		threadint(s->wtid);
	g = s->waitgate;
	if(g != nil){
		qlock(&g->lk);
		rwakeupall(&g->rz);
		qunlock(&g->lk);
	}
	return 1;
}

/*
 * Cancel s's round; if only is non-nil, only when the round in
 * flight is that particular prompt write (a Tflush must not
 * cancel some other client's prompt).
 */
static int
cancelprompt(Session *s, Req *only)
{
	int n;

	n = 0;
	qlock(&s->lk);
	if(only == nil || s->promptreq == only)
		n = cancellocked(s);
	qunlock(&s->lk);
	return n;
}

/*
 * Serializes session allocation on clone reads.  The Qclone
 * path in fsread releases the srv loop around newsession()
 * (genname does blocking file I/O on namefs, and a hung name
 * server must not wedge all 9P traffic), so two concurrent
 * reads on the same clone fid could otherwise both see
 * fa->clone == nil and each allocate a session, leaking one
 * that nothing would ever hang up.  Held only around that
 * check-and-allocate; newsession takes sessionlk beneath it,
 * and nothing takes clonelk while holding any other lock.
 */
static QLock clonelk;

/*
 * graphgen increments whenever the session graph changes in a
 * way a viewer would care about: a session created or
 * destroyed, or a session's busy/parent/model changes.
 * graphread (Qgraph) blocks a reader until graphgen advances
 * past what it last saw, instead of making clients poll on a
 * timer.
 *
 * Always a leaf lock, like skillslk (see its comment): callers
 * elsewhere may be holding sessionlk and/or a session's s->lk
 * when they call bumpgraph, so bumpgraph must never block
 * waiting on those.  graphread enforces the other half of that
 * discipline itself: it always drops graphlk before calling
 * graphtext(), which takes sessionlk and each session's s->lk,
 * so graphlk is never held while waiting on them either.
 */
static QLock graphlk;
static Rendez graphrz;
static int graphgen;

static void
bumpgraph(void)
{
	qlock(&graphlk);
	graphgen++;
	rwakeupall(&graphrz);
	qunlock(&graphlk);
}

/*
 * Guards only the defskills pointer itself (read in newsession
 * and wrsystem, read-and-replaced in doreloadskills).  Kept
 * separate from sessionlk/Session.lk and always used as a leaf
 * lock (never held while waiting on another lock): wrsystem is
 * called with s->lk already held by its caller, and doreload-
 * skills takes sessionlk then each session's lk while walking
 * the list, so reusing either of those for defskills would put
 * sessionlk/s->lk on both sides of two different nesting orders
 * -- a deadlock waiting to happen.  Callers snapshot the string
 * (estrdup) while holding this lock and use the copy afterward,
 * rather than holding it across any other work.
 */
static QLock skillslk;

/*
 * Read all files from a skills directory and return a malloc'd
 * string containing a "Skills" section suitable for appending
 * to the system prompt.  Each file becomes a subsection with
 * its name as heading.  Returns nil if the directory can't be
 * opened or contains no readable files.
 */
static char*
readskills(char *dir)
{
	int dfd, fd, n, i, gotany, dlen;
	Dir *d;
	char *path, *data;
	Fmt f;

	if(dir == nil || dir[0] == '\0')
		return nil;

	dfd = open(dir, OREAD);
	if(dfd < 0)
		return nil;

	fmtstrinit(&f);
	fmtprint(&f,
		"\n\nSkills\n"
		"------\n"
		"The following skill files were loaded at startup from %s.\n"
		"Follow their instructions.\n\n", dir);

	gotany = 0;
	while((n = dirread(dfd, &d)) > 0){
		for(i = 0; i < n; i++){
			if(d[i].qid.type & QTDIR)
				continue;
			path = esmprint("%s/%s", dir, d[i].name);
			fd = open(path, OREAD);
			free(path);
			if(fd < 0)
				continue;
			data = readfile(fd);
			close(fd);
			if(data == nil || data[0] == '\0'){
				free(data);
				continue;
			}
			dlen = strlen(data);
			fmtprint(&f, "### %s\n%s", d[i].name, data);
			if(dlen > 0 && data[dlen-1] != '\n')
				fmtprint(&f, "\n");
			fmtprint(&f, "\n");
			free(data);
			gotany = 1;
		}
		free(d);
	}
	close(dfd);

	if(!gotany){
		free(fmtstrflush(&f));
		return nil;
	}
	return fmtstrflush(&f);
}

static void freesession(Session*);
static char* provkey(int);
static char newusage[];

/*
 * Strict decimal parser for control-file numeric settings
 * (token counts, thinking budgets, compaction/autocontinue
 * counts).  Unlike atoi, which accepts a bare numeric prefix
 * and silently ignores trailing garbage (so "1024garbage" or
 * "" both "succeed" as some number), this requires the whole
 * trimmed input to be a valid, in-range decimal integer and
 * fails otherwise, so a mistyped or truncated control write is
 * refused instead of silently doing something unintended (see
 * CODE-REVIEW.md finding #7).  Returns 1 and *np set on
 * success, 0 (leaving *np unspecified) on any parse failure.
 */
int
strictint(char *s, int *np)
{
	char *end;
	vlong n;

	if(s == nil)
		return 0;
	while(*s == ' ' || *s == '\t')
		s++;
	if(*s == '\0')
		return 0;
	/* vlong (64-bit), not long, so the int-range check below is meaningful */
	n = strtoll(s, &end, 10);
	while(*end == ' ' || *end == '\t')
		end++;
	if(*end != '\0' || end == s)
		return 0;
	if(n < -2147483647LL || n > 2147483647LL)
		return 0;
	*np = (int)n;
	return 1;
}

/*
 * Session lifetime: sessions live on the global list until a
 * hangup unlinks them (s->unlinked).  Any code that uses a
 * session outside sessionlk must hold a reference taken by
 * sessget/sessgetname and drop it with sessput.  The session
 * memory is freed only when it is unlinked and the last
 * reference is gone, so a hangup cannot pull the Session (or
 * its Conv) out from under an in-flight prompt round or a
 * blocked stream reader.
 */
static Session*
sessget(int id)
{
	Session *s;

	qlock(&sessionlk);
	for(s = sessions; s != nil; s = s->next)
		if(s->id == id)
			break;
	if(s != nil)
		s->ref++;
	qunlock(&sessionlk);
	return s;
}

static Session*
sessgetname(char *name)
{
	Session *s;

	qlock(&sessionlk);
	for(s = sessions; s != nil; s = s->next)
		if(strcmp(s->name, name) == 0)
			break;
	if(s != nil)
		s->ref++;
	qunlock(&sessionlk);
	return s;
}

static void
sessput(Session *s)
{
	int dofree;

	if(s == nil)
		return;
	qlock(&sessionlk);
	s->ref--;
	dofree = s->unlinked && s->ref == 0;
	qunlock(&sessionlk);
	if(dofree)
		freesession(s);
}

/*
 * Try to get a name from namefs.  Returns a malloc'd
 * string or nil if the name server is unavailable.
 */
static char*
genname(void)
{
	int fd, n;
	char buf[64];

	fd = open(namepath, OREAD);
	if(fd < 0)
		return nil;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if(n <= 0)
		return nil;
	buf[n] = '\0';
	while(n > 0 && (buf[n-1] == '\n' || buf[n-1] == ' '))
		buf[--n] = '\0';
	if(n == 0)
		return nil;
	return estrdup(buf);
}

/*
 * Create a session and link it onto the global list.
 * Returns with one reference held for the caller.
 *
 * want == nil (the clone file): the name comes from namefs,
 * or falls back to the integer id on collision or failure.
 * want != nil (the new file): the caller chose the name, and a
 * collision is an error -- returns nil having created nothing,
 * so the caller's later writes cannot land on somebody else's
 * session of that name.
 */
static Session*
newsession(char *want)
{
	Session *s, *dup;
	char *name, *skills, *base, *dir;
	char buf[32];

	qlock(&skillslk);
	skills = defskills != nil ? estrdup(defskills) : nil;
	qunlock(&skillslk);

	/*
	 * Try namefs for a goofy name; on collision or failure,
	 * fall back to the integer id.  Read it before taking
	 * sessionlk: genname blocks on file I/O, and a hung name
	 * server must not wedge the whole fs.
	 */
	name = want != nil ? estrdup(want) : genname();

	s = emallocz(sizeof *s, 1);
	qlock(&sessionlk);
	if(name != nil){
		for(dup = sessions; dup != nil; dup = dup->next)
			if(strcmp(dup->name, name) == 0)
				break;
		if(dup != nil){
			free(name);
			name = nil;
			if(want != nil){
				qunlock(&sessionlk);
				free(s);
				free(skills);
				return nil;
			}
		}
	}
	s->id = nextsid++;
	s->ref = 1;
	if(name == nil){
		snprint(buf, sizeof buf, "%d", s->id);
		name = estrdup(buf);
	}
	s->name = name;
	s->lastact = time(0);
	/*
	 * New sessions start on the default provider with its key
	 * (threadmain guarantees provkey(defprov) is set).  convnew
	 * itself defaults Conv.prov to anthropic, so it must be
	 * overridden when -P selected something else.
	 */
	s->conv = convnew(provkey(defprov), defmodel, defmaxtokens, defsysprompt, skills);
	s->conv->prov = defprov;
	s->conv->maxrounds = defmaxrounds;
	base = undobase();
	dir = esmprint("%ld.%d.%s", time(0), s->id, s->name);
	s->conv->guard = guardnew(base, dir, guardask, s);
	free(base);
	free(dir);
	qlock(&asklk);
	s->conv->guard->off = defguardoff;
	if(defroot != nil)
		guardroot(s->conv->guard, defroot);
	qunlock(&asklk);
	s->streamrz.l = &s->streamlk;
	s->streamdone = 1;
	s->next = sessions;
	sessions = s;
	qunlock(&sessionlk);
	free(skills);
	bumpgraph();
	return s;
}

static void
freesession(Session *s)
{
	if(s == nil)
		return;
	convfree(s->conv);
	free(s->lastreply);
	free(s->lasterror);
	free(s->lastreqs);
	free(s->name);
	free(s->parent);
	free(s->usage.stop_reason);
	free(s->stream.s);
	free(s);
}

/*
 * Unlink a session from the global list.  The memory is
 * reclaimed by sessput when the last reference drops.
 * Blocked stream readers are woken so they see EOF instead
 * of sleeping forever on a dead session.
 */
static void
delsession(int id)
{
	Session **pp, *s;
	int dofree;

	qlock(&sessionlk);
	for(pp = &sessions; *pp != nil; pp = &(*pp)->next){
		if((*pp)->id == id){
			s = *pp;
			*pp = s->next;
			s->next = nil;
			s->unlinked = 1;
			dofree = s->ref == 0;
			qunlock(&sessionlk);
			if(dofree){
				/* no users left; reclaim now */
				freesession(s);
				bumpgraph();
				return;
			}
			qlock(&s->streamlk);
			s->closed = 1;
			rwakeupall(&s->streamrz);
			qunlock(&s->streamlk);
			bumpgraph();
			return;
		}
	}
	qunlock(&sessionlk);
}

/*
 * Streaming helpers.  Text deltas from claudeconverse are
 * appended to s->stream; blocked readers on Qstream are woken
 * via s->streamrz.  All state guarded by s->streamlk.
 *
 * streamclear empties the buffer and bumps the generation;
 * done says whether the session is idle or a round is starting.
 */
static void
streamclear(Session *s, int done)
{
	qlock(&s->streamlk);
	s->stream.len = 0;
	if(s->stream.s != nil)
		s->stream.s[0] = '\0';
	s->streamdone = done;
	s->streamgen++;
	rwakeupall(&s->streamrz);
	qunlock(&s->streamlk);
}

static void
streamappend(Session *s, char *data, int n)
{
	qlock(&s->streamlk);
	sbappend(&s->stream, data, n);
	rwakeupall(&s->streamrz);
	qunlock(&s->streamlk);
}

static void
streamfinish(Session *s)
{
	qlock(&s->streamlk);
	s->streamdone = 1;
	rwakeupall(&s->streamrz);
	qunlock(&s->streamlk);
}

/*
 * Callback invoked by claudeconverse with each incremental
 * text chunk (either SSE text_delta text or an internal
 * "[running ...]" marker between tool rounds).
 */
static void
streamcb(char *chunk, void *aux)
{
	Session *s;
	s = aux;
	streamappend(s, chunk, strlen(chunk));
}

/* where sessions keep the old versions of files they change */
static char*
undobase(void)
{
	char *home, *s;

	home = getenv("home");
	s = esmprint("%s/lib/claude9.undo", home != nil ? home : "/tmp");
	free(home);
	return s;
}

/*
 * Is a client still busy with a question ahead of a?  It gets
 * only the oldest one, so it cannot have read a yet.  Called
 * with asklk held.
 */
static int
askbehind(Ask *a)
{
	Ask *b;

	for(b = asks; b != a; b = b->next)
		if(b->answer < 0 && (b->seenall || b->seen && b->sid == a->sid))
			return 1;
	return 0;
}

/*
 * Guard.ask: queue a question and wait for the answer.  Called
 * from a prompt's worker or one of its tool procs, never from
 * the srv loop, so sleeping here holds up only that prompt.  It
 * polls because it must also notice a cancel, and because a
 * question nobody reads has to fail instead of hanging: a
 * script driving the files directly has no one to ask.  Once a
 * client has read the question it waits as long as it takes, and
 * so do those queued behind it: their time starts when it is
 * answered.
 */
static int
guardask(void *aux, char *text, char **reasonp)
{
	Session *s;
	Ask *a, **pp;
	char *line, *nl;
	long t0;
	int r;

	s = aux;
	a = emallocz(sizeof *a, 1);
	a->sid = s->id;
	a->name = estrdup(s->name);
	a->text = estrdup(text);
	a->answer = -1;
	qlock(&asklk);
	a->id = nextask++;
	for(pp = &asks; *pp != nil; pp = &(*pp)->next)
		;
	*pp = a;
	qunlock(&asklk);

	nl = strchr(text, '\n');
	line = estrdup(text);
	if(nl != nil)
		line[nl - text] = '\0';
	streamappend(s, "\n[needs approval: ", strlen("\n[needs approval: "));
	streamappend(s, line, strlen(line));
	streamappend(s, "]\n", 2);
	free(line);

	t0 = time(0);
	for(;;){
		qlock(&asklk);
		if(a->answer >= 0)
			break;
		if(s->conv->cancel){
			a->answer = Askno;
			a->reason = estrdup(Cancelmsg);
			break;
		}
		if(askbehind(a))
			t0 = time(0);
		if(!a->seen && time(0) - t0 > Asktimeout){
			a->answer = Askno;
			a->reason = estrdup("no client is attached to approve it");
			break;
		}
		qunlock(&asklk);
		sleep(200);
	}
	for(pp = &asks; *pp != a; pp = &(*pp)->next)
		;
	*pp = a->next;
	r = a->answer;
	*reasonp = a->reason;
	qunlock(&asklk);
	free(a->name);
	free(a->text);
	free(a);
	return r;
}

/*
 * Session file table: maps file names to qid types, modes,
 * and I/O handlers.  rd returns the file's contents as a
 * malloc'd string; wr applies a write and returns nil or an
 * error string.  Both are called with s->lk held (and, for
 * wr, s->busy already checked).  Files with rd == nil
 * (stream) or that need to block or act outside the lock
 * (prompt and ctl writes) are special-cased in fsread and
 * fswrite.
 */
static char* rdctl(Session*);
static char* rdprompt(Session*);
static char* rdconv(Session*);
static char* rdmodel(Session*);
static char* rdtokens(Session*);
static char* rdthinking(Session*);
static char* rdeffort(Session*);
static char* rdsystem(Session*);
static char* rdusage(Session*);
static char* rderror(Session*);
static char* rdprovider(Session*);
static char* rdbaseurl(Session*);
static char* rdadvisor(Session*);
static char* rdrequests(Session*);
static char* wrmodel(Session*, char*);
static char* wrtokens(Session*, char*);
static char* wrthinking(Session*, char*);
static char* wreffort(Session*, char*);
static char* wrsystem(Session*, char*);
static char* wrprovider(Session*, char*);
static char* wrbaseurl(Session*, char*);
static char* wradvisor(Session*, char*);

static struct {
	char *name;
	int type;
	int mode;
	char* (*rd)(Session*);
	char* (*wr)(Session*, char*);
} sessfiles[] = {
	{ "ctl",	Qctl,		0666,	rdctl,		nil },
	{ "prompt",	Qprompt,	0666,	rdprompt,	nil },
	{ "conv",	Qconv,		0444,	rdconv,		nil },
	{ "model",	Qmodel,		0666,	rdmodel,	wrmodel },
	{ "tokens",	Qtokens,	0666,	rdtokens,	wrtokens },
	{ "system",	Qsystem,	0666,	rdsystem,	wrsystem },
	{ "usage",	Qusage,		0444,	rdusage,	nil },
	{ "error",	Qerror,		0444,	rderror,	nil },
	{ "stream",	Qstream,	0444,	nil,		nil },
	{ "thinking",	Qthinking,	0666,	rdthinking,	wrthinking },
	{ "effort",	Qeffort,	0666,	rdeffort,	wreffort },
	{ "provider",	Qprovider,	0666,	rdprovider,	wrprovider },
	{ "baseurl",	Qbaseurl,	0666,	rdbaseurl,	wrbaseurl },
	{ "advisor",	Qadvisor,	0666,	rdadvisor,	wradvisor },
	{ "requests",	Qrequests,	0444,	rdrequests,	nil },
};

/*
 * Root file table, likewise shared by walk, stat, and dirread.
 */
static struct {
	char *name;
	int type;
	int mode;
} rootfiles[] = {
	{ "clone",	Qclone,		0444 },
	{ "models",	Qmodels,	0444 },
	{ "graph",	Qgraph,		0444 },
	{ "graphlive",	Qgraphlive,	0444 },
	{ "new",	Qnew,		0666 },
};

static void
filldir(Dir *d, Qid qid, char *name, ulong mode)
{
	d->qid = qid;
	d->mode = mode;
	d->atime = d->mtime = time(0);
	d->length = 0;
	d->name = estrdup9p(name);
	d->uid = estrdup9p("claude");
	d->gid = estrdup9p("claude");
	d->muid = estrdup9p("");
}

static int
rootgen(int i, Dir *d, void *v)
{
	Session *s;
	int n;

	USED(v);
	if(i < nelem(rootfiles)){
		filldir(d, (Qid){rootfiles[i].type, 0, QTFILE},
			rootfiles[i].name, rootfiles[i].mode);
		return 0;
	}
	i -= nelem(rootfiles);
	qlock(&sessionlk);
	n = 0;
	for(s = sessions; s != nil; s = s->next){
		if(n == i){
			filldir(d, (Qid){QPATH(s->id, Qsess), 0, QTDIR},
				s->name, DMDIR|0555);
			qunlock(&sessionlk);
			return 0;
		}
		n++;
	}
	qunlock(&sessionlk);
	return -1;
}

static int
sessgen(int i, Dir *d, void *aux)
{
	int sid;
	Session *s;

	sid = (int)(uintptr)aux;
	s = sessget(sid);
	if(s == nil)
		return -1;
	sessput(s);
	if(i < 0 || i >= nelem(sessfiles))
		return -1;
	filldir(d, (Qid){QPATH(sid, sessfiles[i].type), 0, QTFILE},
		sessfiles[i].name, sessfiles[i].mode);
	return 0;
}

static char*
convtext(Conv *c)
{
	Msg *m;
	Fmt f;

	fmtstrinit(&f);
	for(m = c->msgs; m != nil; m = m->next)
		fmtprint(&f, "[%s]\n%s\n\n",
			m->role == Muser ? "user" : "assistant", m->text);
	return fmtstrflush(&f);
}

/*
 * One line per live session: name, model, busy flag, parent
 * (the name of whatever session's ctl wrote "parent <name>" to
 * this one, or "-" if none), and idle seconds (0 while busy;
 * otherwise seconds since the last busy transition, i.e. since
 * the last prompt round started or ended -- a freshly created
 * session counts from creation).  Tab-separated so a viewer can
 * enumerate the whole session graph with a single read instead
 * of walking the directory and opening each session's ctl file.
 * Parent is just a label recorded by convention (see the ctl
 * "parent" command) -- claude9fs does not itself create sessions
 * on another session's behalf, so it cannot know the relationship
 * except by being told.
 *
 * The idle field is a point-in-time value: it is NOT re-bumped
 * as time passes (that would defeat the graphlive long-poll).
 * A viewer that wants a live idle age should add its own clock
 * time elapsed since it read the snapshot, which is exactly
 * what claudegraph does when fading long-idle sessions.
 *
 * Never returns a truly empty (zero-length) string, even when
 * there are no live sessions at all: graphread's delivery test
 * is "fa->graphoff < fa->graphlen", which a zero-length update
 * fails even though it is real, meaningful data (the graph just
 * went to zero sessions).  Without this, that transition would
 * be silently swallowed -- graphread would fetch the empty text,
 * stamp fa->graphgen as current, and loop straight back into
 * rsleep(), so a blocked graphlive reader would never learn the
 * graph emptied out and would keep showing whatever it last saw
 * (see graphread's comment for the long version).  Padding with
 * a bare newline keeps graphlen >= 1 so the delivery test
 * succeeds and the response actually goes out; parsegraph() on
 * the client side already skips blank lines, so this still
 * parses back to zero sessions correctly.  A real fix has to
 * work this way rather than just letting the empty response
 * through as count 0: a 9P read returning 0 bytes is
 * indistinguishable from EOF, and claudegraph's watchproc()
 * treats n <= 0 as "source gone" and falls back to reconnect
 * polling instead of rendering zero sessions.
 */
static char*
graphtext(void)
{
	Session *s;
	Fmt f;
	long now;
	char *text;

	now = time(0);
	fmtstrinit(&f);
	qlock(&sessionlk);
	for(s = sessions; s != nil; s = s->next){
		qlock(&s->lk);
		fmtprint(&f, "%s\t%s\t%d\t%s\t%ld\n",
			s->name,
			s->conv->model,
			s->busy,
			s->parent != nil && s->parent[0] != '\0' ? s->parent : "-",
			s->busy ? 0L : now - s->lastact);
		qunlock(&s->lk);
	}
	qunlock(&sessionlk);
	text = fmtstrflush(&f);
	if(text != nil && text[0] == '\0'){
		free(text);
		text = estrdup("\n");
	}
	return text;
}

static char*
rdusage(Session *s)
{
	return esmprint(
		"input_tokens %d\n"
		"output_tokens %d\n"
		"total_tokens %d\n"
		"cache_creation_input_tokens %d\n"
		"cache_read_input_tokens %d\n"
		"stop_reason %s\n",
		s->usage.input_tokens,
		s->usage.output_tokens,
		s->usage.input_tokens + s->usage.output_tokens,
		s->usage.cache_creation_input_tokens,
		s->usage.cache_read_input_tokens,
		s->usage.stop_reason ? s->usage.stop_reason : "none");
}

/*
 * Format the session's thinking setting as text:
 *   "0"                  off
 *   "<n>"                budget mode, n tokens (opus etc.)
 *   "adaptive"           adaptive mode (fable)
 *   "adaptive <effort>"  adaptive mode with output effort
 * The same syntax is accepted by writes to the thinking file.
 */
static char*
thinkingtext(Conv *c)
{
	switch(c->thinkmode){
	case Thinkbudget:
		return esmprint("%d", c->thinking);
	case Thinkadaptive:
		if(c->effort != nil && c->effort[0] != '\0')
			return esmprint("adaptive %s", c->effort);
		return estrdup("adaptive");
	}
	return estrdup("0");
}

/*
 * Parse a write to the thinking file.
 *
 * Budget mode enforces the API's invariant up front:
 * 1024 <= budget < maxtokens.  Thinking tokens come out of
 * the same max_tokens output budget as the visible reply, so
 * a budget at or above maxtokens would leave no room for an
 * answer (and the API rejects it).  buildreq passes the value
 * through unchecked, so the invariant must hold here.
 */
static char*
wrthinking(Session *s, char *data)
{
	Conv *c;
	char *p;
	int n;

	c = s->conv;
	while(*data == ' ' || *data == '\t')
		data++;
	if(strcmp(data, "off") == 0 || strcmp(data, "0") == 0){
		c->thinkmode = Thinkoff;
		c->thinking = 0;
		free(c->effort);
		c->effort = nil;
		return nil;
	}
	if(strncmp(data, "adaptive", 8) == 0
	&& (data[8] == '\0' || data[8] == ' ' || data[8] == '\t')){
		p = data + 8;
		while(*p == ' ' || *p == '\t')
			p++;
		if(*p != '\0'){
			char *q;
			for(q = p; *q != '\0'; q++)
				if(*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
					return "adaptive effort must be one word";
		}
		c->thinkmode = Thinkadaptive;
		c->thinking = 0;
		free(c->effort);
		c->effort = *p != '\0' ? estrdup(p) : nil;
		return nil;
	}
	if(data[0] >= '0' && data[0] <= '9'){
		if(!strictint(data, &n))
			return "usage: 0 | off | <budget-tokens> | adaptive [effort]";
		if(n < 1024)
			return "thinking budget must be at least 1024 tokens";
		if(n >= c->maxtokens)
			return "thinking budget must be less than max tokens (see tokens file)";
		c->thinkmode = Thinkbudget;
		c->thinking = n;
		free(c->effort);
		c->effort = nil;
		return nil;
	}
	return "usage: 0 | off | <budget-tokens> | adaptive [effort]";
}

/*
 * Provider/model/base-URL request-shape quirks (Conv.oldmaxtok,
 * Conv.reasonquirk; see openaiquirk in openai.c) record what a
 * particular server+model combination is observed to want, not
 * anything about the conversation itself.  Reset them whenever
 * provider, model, or base URL changes, so a workaround learned
 * against one endpoint cannot leak into requests sent to a
 * different one afterward (CODE-REVIEW.md finding #6).
 */
static void
resetquirks(Conv *c)
{
	c->oldmaxtok = 0;
	c->nostreamopts = 0;
	c->reasonquirk = Reffort;
	c->respquirks = 0;
}

/*
 * Map a provider index to its API key.  Never returns nil (only
 * an empty string) so callers -- notably convnew's estrdup of
 * the result -- don't need a nil check: a provider whose env
 * var isn't set just gets "", which provneedskey below decides
 * whether to treat as an error.
 */
static char*
provkey(int prov)
{
	char *name;

	name = providername(prov);
	if(strcmp(name, "anthropic") == 0)
		return apikey != nil ? apikey : "";
	/* openai and responses: two wire formats, one account */
	if(strcmp(name, "openai") == 0 || strcmp(name, "responses") == 0)
		return openaikey != nil ? openaikey : "";
	return "";
}

/*
 * Whether a provider requires a key before use.  Anthropic is a
 * cloud-only service with no keyless mode, so a missing key is
 * always a configuration mistake worth catching immediately.
 * OpenAI-shaped (Chat Completions) requests, though, may target
 * a local or self-hosted server reached through webfs -- an
 * Ollama, llama.cpp, or vllm instance running on the Mac side of
 * this setup, typically addressed via a session's baseurl
 * override -- and such servers commonly perform no auth check
 * at all.  For openai, a missing key is not necessarily wrong:
 * if the assumption is mistaken (e.g. baseurl still points at
 * real api.openai.com), the request fails at send time with a
 * clear 401 from the server, which is an acceptable diagnostic.
 */
static int
provneedskey(int prov)
{
	return strcmp(providername(prov), "anthropic") == 0;
}

static char*
rdprovider(Session *s)
{
	return estrdup(providername(s->conv->prov));
}

static char*
wrprovider(Session *s, char *data)
{
	int prov;
	char *key;

	prov = providerlookup(data);
	if(prov < 0)
		return "unknown provider (anthropic, openai, or responses)";
	key = provkey(prov);
	if(provneedskey(prov) && key[0] == '\0')
		return "no API key for provider in environment";
	s->conv->prov = prov;
	free(s->conv->apikey);
	s->conv->apikey = estrdup(key);
	resetquirks(s->conv);
	bumpgraph();
	return nil;
}

static char*
rdbaseurl(Session *s)
{
	return estrdup(s->conv->baseurl != nil ? s->conv->baseurl : "");
}

static char*
wrbaseurl(Session *s, char *data)
{
	free(s->conv->baseurl);
	if(data[0] == '\0' || strcmp(data, "-") == 0)
		s->conv->baseurl = nil;
	else
		s->conv->baseurl = estrdup(data);
	resetquirks(s->conv);
	return nil;
}

static char*
rdadvisor(Session *s)
{
	Conv *c;
	Fmt f;

	c = s->conv;
	if(c->advisormodel == nil)
		return estrdup("off");
	fmtstrinit(&f);
	fmtprint(&f, "%s", c->advisormodel);
	if(c->advisormaxuses > 0)
		fmtprint(&f, " max_uses=%d", c->advisormaxuses);
	if(c->advisormaxtokens > 0)
		fmtprint(&f, " max_tokens=%d", c->advisormaxtokens);
	if(c->advisorcache != nil)
		fmtprint(&f, " cache=%s", c->advisorcache);
	return fmtstrflush(&f);
}

static char*
wradvisor(Session *s, char *data)
{
	Conv *c;
	char *buf, *p, *q, *model, *cache;
	int maxuses, maxtokens, n;

	c = s->conv;
	if(strcmp(providername(c->prov), "anthropic") != 0)
		return "advisor is available only with the anthropic provider";
	if(strcmp(data, "off") == 0 || strcmp(data, "0") == 0){
		free(c->advisormodel);
		c->advisormodel = nil;
		c->advisormaxuses = 0;
		c->advisormaxtokens = 0;
		free(c->advisorcache);
		c->advisorcache = nil;
		return nil;
	}
	buf = estrdup(data);
	p = buf;
	while(*p == ' ' || *p == '\t') p++;
	if(*p == '\0'){
		free(buf);
		return "advisor: expected off or a model name";
	}
	model = p;
	while(*p != '\0' && *p != ' ' && *p != '\t') p++;
	if(*p != '\0') *p++ = '\0';
	maxuses = maxtokens = 0;
	cache = nil;
	while(*p != '\0'){
		while(*p == ' ' || *p == '\t') p++;
		if(*p == '\0') break;
		q = p;
		while(*p != '\0' && *p != ' ' && *p != '\t') p++;
		if(*p != '\0') *p++ = '\0';
		if(strncmp(q, "max_uses=", 9) == 0){
			if(!strictint(q + 9, &n) || n <= 0){ free(buf); return "advisor: max_uses must be positive"; }
			maxuses = n;
		}else if(strncmp(q, "max_tokens=", 11) == 0){
			if(!strictint(q + 11, &n) || n < 1024){ free(buf); return "advisor: max_tokens must be at least 1024"; }
			maxtokens = n;
		}else if(strncmp(q, "cache=", 6) == 0){
			q += 6;
			if(strcmp(q, "5m") != 0 && strcmp(q, "1h") != 0){ free(buf); return "advisor: cache must be 5m or 1h"; }
			cache = q;
		}else{
			free(buf);
			return "advisor: options are max_uses=N max_tokens=N cache=5m|1h";
		}
	}
	free(c->advisormodel);
	c->advisormodel = estrdup(model);
	c->advisormaxuses = maxuses;
	c->advisormaxtokens = maxtokens;
	free(c->advisorcache);
	c->advisorcache = cache != nil ? estrdup(cache) : nil;
	free(buf);
	return nil;
}

static char*
rdctl(Session *s)
{
	char *think, *advisor, *text;
	Msg *m;
	long nmsg, nbytes;
	int nexch, guardoff;

	nmsg = 0;
	for(m = s->conv->msgs; m != nil; m = m->next)
		nmsg++;
	/*
	 * bytes is the approximate input size sent on the next
	 * request: every message's text plus its raw content
	 * array (tool_use/tool_result blocks, which dominate a
	 * long tool-using session).  exchanges is the number of
	 * real user turns -- the unit the compact ctl command
	 * drops.  Together they let a client see history growth
	 * and decide when (and how hard) to compact.
	 */
	nbytes = convinputbytes(s->conv);
	nexch = convnexchanges(s->conv);
	think = thinkingtext(s->conv);
	advisor = rdadvisor(s);
	qlock(&s->conv->guard->lk);
	guardoff = s->conv->guard->off;
	qunlock(&s->conv->guard->lk);
	text = esmprint(
		"name %s\n"
		"parent %s\n"
		"model %s\n"
		"tokens %d\n"
		"messages %ld\n"
		"exchanges %d\n"
		"bytes %ld\n"
		"busy %d\n"
		"autocontinue %d\n"
		"maxrounds %d\n"
		"thinking %s\n"
		"effort %s\n"
		"provider %s\n"
		"baseurl %s\n"
		"advisor %s\n"
		"gate %d\n"
		"reqlog %d\n"
		"guard %s\n",
		s->name,
		s->parent != nil && s->parent[0] != '\0' ? s->parent : "-",
		s->conv->model,
		s->conv->maxtokens,
		nmsg,
		nexch,
		nbytes,
		s->busy,
		s->autocont,
		s->conv->maxrounds > 0 ? s->conv->maxrounds : Defmaxrounds,
		think,
		s->conv->effort != nil ? s->conv->effort : "default",
		providername(s->conv->prov),
		s->conv->baseurl != nil ? s->conv->baseurl : "-",
		advisor,
		s->gated,
		s->conv->logreqs,
		guardoff ? "off" : "on");
	free(think);
	free(advisor);
	return text;
}

static char*
rdprompt(Session *s)
{
	return estrdup(s->lastreply ? s->lastreply : "");
}

static char*
rdconv(Session *s)
{
	return convtext(s->conv);
}

static char*
rdmodel(Session *s)
{
	return estrdup(s->conv->model);
}

static char*
rdtokens(Session *s)
{
	return esmprint("%d", s->conv->maxtokens);
}

static char*
rdthinking(Session *s)
{
	return thinkingtext(s->conv);
}

static char*
rdeffort(Session *s)
{
	return estrdup(s->conv->effort != nil ? s->conv->effort : "default");
}

/*
 * Explicit reasoning effort, independent of the thinking mode
 * (the same Conv.effort that "thinking adaptive <effort>"
 * sets).  "default" (or "-") clears it, so no effort field is
 * sent at all and the provider/server default applies --
 * exactly the behavior of a session that never set one.
 * Called with data trimmed of trailing newlines by fswrite;
 * surrounding blanks are trimmed here (data is our own copy).
 */
static char*
wreffort(Session *s, char *data)
{
	Conv *c;
	char *e;

	c = s->conv;
	while(*data == ' ' || *data == '\t')
		data++;
	e = data + strlen(data);
	while(e > data && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
		*--e = '\0';
	if(strcmp(data, "default") == 0 || strcmp(data, "-") == 0){
		free(c->effort);
		c->effort = nil;
		resetquirks(c);
		return nil;
	}
	if(!effortlevel(data))
		return "effort must be default, none, low, medium, high, or xhigh";
	/* Anthropic only emits effort while thinking is adaptive;
	 * OpenAI emits an explicit effort independently. */
	free(c->effort);
	c->effort = estrdup(data);
	resetquirks(c);
	return nil;
}

/*
 * The request log of the most recent finished prompt: every
 * request body sent, exactly as serialized, with retries and
 * errors between them (see reqbody in claude.c).  Published
 * when the prompt ends, like usage, so while a prompt is in
 * flight this still shows the previous one.
 */
static char*
rdrequests(Session *s)
{
	if(s->lastreqs != nil)
		return estrdup(s->lastreqs);
	if(!s->conv->logreqs)
		return estrdup("request logging is off; echo reqlog on > ctl, then send a prompt\n");
	return estrdup("");
}

static char*
rdsystem(Session *s)
{
	return estrdup(s->conv->sysprompt ? s->conv->sysprompt : "");
}

static char*
rderror(Session *s)
{
	return estrdup(s->lasterror ? s->lasterror : "");
}

static char*
wrmodel(Session *s, char *data)
{
	char *p;

	if(data == nil || data[0] == '\0')
		return "model name must not be empty";
	for(p = data; *p != '\0'; p++)
		if(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
			return "model name must not contain whitespace";
	free(s->conv->model);
	s->conv->model = estrdup(data);
	resetquirks(s->conv);
	bumpgraph();
	return nil;
}

static char*
wrtokens(Session *s, char *data)
{
	int n;

	if(!strictint(data, &n) || n <= 0)
		return "invalid token count";
	/* keep the thinking-budget invariant (see wrthinking) */
	if(s->conv->thinkmode == Thinkbudget && n <= s->conv->thinking)
		return "tokens must exceed thinking budget (see thinking file)";
	s->conv->maxtokens = n;
	return nil;
}

static char*
wrsystem(Session *s, char *data)
{
	char *skills;

	qlock(&skillslk);
	skills = defskills != nil ? estrdup(defskills) : nil;
	qunlock(&skillslk);
	convsetprompt(s->conv, data, skills);
	free(skills);
	return nil;
}

/*
 * Re-read the skills directory and apply the result to every
 * live session (each session's own base prompt is preserved;
 * only the skills suffix changes), then update defskills so
 * new sessions pick it up too.  Assumes skillsdir != nil --
 * handlectl checks that synchronously before scheduling a call
 * here, so the ctl write gets a proper error if claude9fs was
 * started without -K.
 *
 * A session with a prompt round in flight is left alone: its
 * conv is safe to touch (claudeconverse does not hold s->lk
 * during the round), but skipping it avoids racing a reply
 * that's using the old skills text mid-round, and "busy" is
 * already this codebase's convention for "don't touch this
 * session's settings right now" (see the busy checks in
 * fswrite).  It simply keeps the old skills text until a later
 * reload finds it idle.
 *
 * Called from fswrite with no session lock held (see the
 * Qctl/reloadskills handling below for why).
 */
static void
doreloadskills(void)
{
	char *new;
	Session *s;

	new = readskills(skillsdir);	/* nil is fine: means no skills */

	/*
	 * Apply to every live session first (each gets its own
	 * estrdup'd copy via convsetprompt; new itself is only
	 * read here, never stored), then publish to defskills for
	 * future sessions.  sessionlk/s->lk nesting here never
	 * involves skillslk, and the skillslk critical section
	 * below never involves sessionlk/s->lk -- see the comment
	 * on skillslk's declaration for why that separation matters.
	 */
	qlock(&sessionlk);
	for(s = sessions; s != nil; s = s->next){
		qlock(&s->lk);
		if(!s->busy)
			convsetprompt(s->conv, s->conv->basesys, new);
		qunlock(&s->lk);
	}
	qunlock(&sessionlk);

	qlock(&skillslk);
	free(defskills);
	defskills = new;
	qunlock(&skillslk);
}

/*
 * The approval tree.  "mount /srv/claude dir approve/NAME"
 * gives one session's, "approve" alone every session's:
 *
 *	pending		the oldest unanswered question, or empty.
 *			First line "id N", second "session NAME",
 *			the rest is the text to show.  Never blocks.
 *	ctl		allow N; always N; deny N [reason];
 *			guard on|off; root DIR ("-" for none);
 *			undo [force] (one session only)
 *	changes		what undo would take back, newest first
 *
 * With all sessions, root and guard also set the default for
 * sessions created later.
 *
 * It is a separate attach because the model writes files
 * itself: answers must not be reachable from the namespace the
 * tools run in.  The normal tree has no path to this one, and
 * claudetalk mounts it only in short-lived namespaces of its
 * own.  (An mk recipe could still mount it: mk is not confined.)
 */
static struct {
	char *name;
	int type;
	int mode;
} okfiles[] = {
	{ "pending",	Qokpending,	0444 },
	{ "ctl",	Qokctl,		0222 },
	{ "changes",	Qokchanges,	0444 },
};

static int
okgen(int i, Dir *d, void *aux)
{
	int sid;

	sid = (int)(uintptr)aux;
	if(i < 0 || i >= nelem(okfiles))
		return -1;
	filldir(d, (Qid){QPATH(sid, okfiles[i].type), 0, QTFILE},
		okfiles[i].name, okfiles[i].mode);
	return 0;
}

/* sid here is the qid's: session id plus one, 0 for all */
static char*
pendingtext(int sid)
{
	Ask *a;
	char *s;

	s = nil;
	qlock(&asklk);
	for(a = asks; a != nil; a = a->next)
		if(a->answer < 0 && (sid == 0 || a->sid == sid-1)){
			a->seen = 1;
			if(sid == 0)
				a->seenall = 1;
			s = esmprint("id %d\nsession %s\n%s", a->id, a->name, a->text);
			break;
		}
	qunlock(&asklk);
	return s != nil ? s : estrdup("");
}

static char*
changestext(int sid)
{
	Session *s;
	char *text;

	s = sid > 0 ? sessget(sid-1) : nil;
	if(s == nil)
		return estrdup("");
	text = guardchanges(s->conv->guard);
	sessput(s);
	return text;
}

static void
okread(Req *r, int type, int sid)
{
	Faux *fa;

	if(type == Qok){
		dirread9p(r, okgen, (void*)(uintptr)sid);
		respond(r, nil);
		return;
	}
	fa = r->fid->aux;
	/* one snapshot per open, so a long one reads back whole */
	if(fa->graphbuf == nil){
		if(type == Qokpending)
			fa->graphbuf = pendingtext(sid);
		else if(type == Qokchanges)
			fa->graphbuf = changestext(sid);
		else{
			respond(r, "permission denied");
			return;
		}
	}
	readstr(r, fa->graphbuf);
	respond(r, nil);
}

static char*
okanswer(int sid, int answer, char *arg)
{
	Ask *a;
	char *reason;
	int id;

	reason = strchr(arg, ' ');
	if(reason != nil)
		*reason++ = '\0';
	if(!strictint(arg, &id))
		return "expected a question id";
	qlock(&asklk);
	for(a = asks; a != nil; a = a->next)
		if(a->id == id && a->answer < 0 && (sid == 0 || a->sid == sid-1))
			break;
	if(a != nil){
		a->answer = answer;
		if(reason != nil)
			a->reason = estrdup(reason);
	}
	qunlock(&asklk);
	return a != nil ? nil : "no such question";
}

/* returns nil or a malloc'd error */
static char*
okctl(int sid, char *cmd)
{
	Session *s;
	char *arg, *err;
	int off;

	arg = strchr(cmd, ' ');
	if(arg != nil)
		*arg++ = '\0';
	else
		arg = "";
	err = nil;
	if(strcmp(cmd, "allow") == 0)
		err = okanswer(sid, Askyes, arg);
	else if(strcmp(cmd, "always") == 0)
		err = okanswer(sid, Askalways, arg);
	else if(strcmp(cmd, "deny") == 0)
		err = okanswer(sid, Askno, arg);
	else if(strcmp(cmd, "guard") == 0){
		if(strcmp(arg, "on") == 0)
			off = 0;
		else if(strcmp(arg, "off") == 0)
			off = 1;
		else
			return estrdup("guard: expected on or off");
		if(sid == 0){
			qlock(&asklk);
			defguardoff = off;
			qunlock(&asklk);
		}
		qlock(&sessionlk);
		for(s = sessions; s != nil; s = s->next)
			if(sid == 0 || s->id == sid-1){
				qlock(&s->conv->guard->lk);
				s->conv->guard->off = off;
				qunlock(&s->conv->guard->lk);
			}
		qunlock(&sessionlk);
	}else if(strcmp(cmd, "root") == 0){
		if(sid == 0){
			Guard *g;

			/* check it on a scratch guard before keeping it */
			g = guardnew("/tmp", "x", nil, nil);
			err = guardroot(g, arg);
			if(err == nil){
				qlock(&asklk);
				free(defroot);
				defroot = g->root != nil ? estrdup(g->root) : nil;
				qunlock(&asklk);
			}
			guardfree(g);
		}else if((s = sessget(sid-1)) != nil){
			err = guardroot(s->conv->guard, arg);
			sessput(s);
		}else
			err = "session gone";
	}else if(strcmp(cmd, "undo") == 0){
		if(arg[0] != '\0' && strcmp(arg, "force") != 0)
			return estrdup("undo: expected nothing or force");
		s = sid > 0 ? sessget(sid-1) : nil;
		if(s == nil)
			return estrdup("undo: attach to one session (approve/NAME)");
		/* holding lk keeps a prompt from starting under the undo */
		qlock(&s->lk);
		if(s->busy)
			err = estrdup("session busy");
		else
			err = guardundo(s->conv->guard, arg[0] != '\0');
		qunlock(&s->lk);
		sessput(s);
		return err;
	}else
		err = "unknown command";
	return err != nil ? estrdup(err) : nil;
}

static void
fsattach(Req *r)
{
	Session *s;
	char *a;

	a = r->ifcall.aname;
	if(a != nil && strncmp(a, "approve", 7) == 0
	&& (a[7] == '\0' || a[7] == '/')){
		r->fid->qid = (Qid){QPATH(0, Qok), 0, QTDIR};
		if(a[7] == '/'){
			s = sessgetname(a+8);
			if(s == nil){
				respond(r, "no such session");
				return;
			}
			r->fid->qid.path = QPATH(s->id+1, Qok);
			sessput(s);
		}
		r->ofcall.qid = r->fid->qid;
		respond(r, nil);
		return;
	}
	r->fid->qid = (Qid){Qroot, 0, QTDIR};
	r->ofcall.qid = r->fid->qid;
	respond(r, nil);
}

static char*
fswalk1(Fid *fid, char *name, Qid *qid)
{
	uvlong path;
	int type, i;
	Session *s;

	path = fid->qid.path;
	type = QTYPE(path);

	if(path == Qroot){
		for(i = 0; i < nelem(rootfiles); i++){
			if(strcmp(name, rootfiles[i].name) == 0){
				*qid = (Qid){rootfiles[i].type, 0, QTFILE};
				return nil;
			}
		}
		s = sessgetname(name);
		if(s == nil)
			return "not found";
		*qid = (Qid){QPATH(s->id, Qsess), 0, QTDIR};
		sessput(s);
		return nil;
	}
	if(type == Qok){
		for(i = 0; i < nelem(okfiles); i++)
			if(strcmp(name, okfiles[i].name) == 0){
				*qid = (Qid){QPATH(QSID(path), okfiles[i].type), 0, QTFILE};
				return nil;
			}
		return "not found";
	}
	if(type == Qsess){
		int sid;
		sid = QSID(path);
		s = sessget(sid);
		if(s == nil)
			return "session gone";
		sessput(s);
		for(i = 0; i < nelem(sessfiles); i++){
			if(strcmp(name, sessfiles[i].name) == 0){
				*qid = (Qid){QPATH(sid, sessfiles[i].type), 0, QTFILE};
				return nil;
			}
		}
		return "not found";
	}
	return "walk in non-directory";
}

static void
fsstat(Req *r)
{
	uvlong path;
	int type, sid, i;
	Session *s;

	path = r->fid->qid.path;
	type = QTYPE(path);
	sid = QSID(path);

	if(path == Qroot){
		filldir(&r->d, (Qid){Qroot, 0, QTDIR}, "/", DMDIR|0555);
		respond(r, nil);
		return;
	}
	if(type >= Qok){
		if(type == Qok)
			filldir(&r->d, r->fid->qid, "/", DMDIR|0555);
		else
			okgen(type - Qok - 1, &r->d, (void*)(uintptr)sid);
		respond(r, nil);
		return;
	}
	for(i = 0; i < nelem(rootfiles); i++){
		if(path == rootfiles[i].type){
			filldir(&r->d, r->fid->qid, rootfiles[i].name, rootfiles[i].mode);
			respond(r, nil);
			return;
		}
	}
	if(type == Qsess){
		s = sessget(sid);
		if(s == nil){
			respond(r, "session gone");
			return;
		}
		filldir(&r->d, r->fid->qid, s->name, DMDIR|0555);
		sessput(s);
		respond(r, nil);
		return;
	}

	/* session file -- look up in table */
	s = sessget(sid);
	if(s == nil){
		respond(r, "session gone");
		return;
	}
	sessput(s);
	for(i = 0; i < nelem(sessfiles); i++){
		if(sessfiles[i].type == type){
			filldir(&r->d, r->fid->qid,
				sessfiles[i].name, sessfiles[i].mode);
			respond(r, nil);
			return;
		}
	}
	respond(r, "unknown file");
}

/*
 * List models from every provider whose API key is available,
 * grouped under a "name:" header per provider.  A provider
 * whose fetch fails gets an error line instead of sinking the
 * whole read; a provider with no key is silently skipped.
 */
static void
modelstext(Req *r)
{
	Fmt f;
	char *buf, *key;
	int i, any;

	fmtstrinit(&f);
	any = 0;
	for(i = 0; i < providercount(); i++){
		/*
		 * responses shares openai's models; listing it too
		 * would print every id twice.
		 */
		if(!providerhasmodels(i))
			continue;
		key = provkey(i);
		if(key == nil || key[0] == '\0')
			continue;
		any = 1;
		buf = fetchmodels(i, key);
		if(buf == nil){
			fmtprint(&f, "%s: error fetching models: %r\n",
				providername(i));
			continue;
		}
		fmtprint(&f, "%s:\n%s", providername(i), buf);
		free(buf);
	}
	if(!any)
		fmtprint(&f, "no API keys available\n");
	buf = fmtstrflush(&f);
	readstr(r, buf);
	free(buf);
	respond(r, nil);
}

/*
 * Blocking read on Qstream.  Returns new bytes past fa->streamoff,
 * or EOF when the current round's stream is done, or blocks
 * waiting for data / end-of-round / start-of-next-round.
 *
 * A newly-opened fid whose session was idle at open time
 * blocks until the next round starts.  To see the last round's
 * text after the fact, read the prompt file instead.
 *
 * While blocked, the request is registered in fa->curreq so
 * fsflush can cancel it; a hangup of the session sets s->closed
 * and wakes us so we return EOF instead of sleeping forever.
 * (If a client somehow issues multiple concurrent reads on one
 * fid, only the latest is flushable; the others still wake and
 * terminate normally.)
 */
static void
streamread(Req *r, Session *s, Faux *fa)
{
	long avail, want;

	qlock(&s->streamlk);
	fa->curreq = r;
	fa->flushing = 0;
	/*
	 * On first read, latch to the current generation.
	 * If the session was idle at open time, wait for the
	 * next round to start first.
	 */
	if(fa->streamgen < 0){
		if(fa->streamidle){
			while(s->streamgen == fa->streamopengen
			   && s->streamdone && !s->closed && !fa->flushing)
				rsleep(&s->streamrz);
		}
		fa->streamgen = s->streamgen;
	}
	for(;;){
		if(fa->flushing){
			fa->curreq = nil;
			fa->flushing = 0;
			qunlock(&s->streamlk);
			respond(r, "interrupted");
			return;
		}
		/* session hung up, or fid's generation retired -- EOF */
		if(s->closed || fa->streamgen != s->streamgen){
			fa->curreq = nil;
			qunlock(&s->streamlk);
			r->ofcall.count = 0;
			respond(r, nil);
			return;
		}
		if(fa->streamoff < s->stream.len){
			avail = s->stream.len - fa->streamoff;
			want = r->ifcall.count;
			if(want > avail) want = avail;
			memmove(r->ofcall.data, s->stream.s + fa->streamoff, want);
			r->ofcall.count = want;
			fa->streamoff += want;
			fa->curreq = nil;
			qunlock(&s->streamlk);
			respond(r, nil);
			return;
		}
		if(s->streamdone){
			fa->curreq = nil;
			qunlock(&s->streamlk);
			r->ofcall.count = 0;
			respond(r, nil);
			return;
		}
		rsleep(&s->streamrz);
	}
}

/*
 * Two files expose the session graph, differing only in what
 * happens once a fid has delivered the whole current snapshot:
 *
 *   graph      A plain, always-terminating snapshot.  Reads
 *              hand back the current snapshot; once it is fully
 *              delivered, the next read returns EOF (count 0).
 *              Safe for any read-to-EOF consumer -- cat(1), a
 *              shell $(), an agent's read_file tool -- none of
 *              which would ever expect a read to block forever.
 *              This is the file to poke by hand or from a script.
 *
 *   graphlive  A blocking long-poll for a live viewer.  The
 *              first read returns the current snapshot; once it
 *              is fully delivered, the next read BLOCKS until
 *              the graph changes (a session created/destroyed,
 *              or a busy/parent/model change -- see bumpgraph's
 *              callers), then returns the new snapshot.  A
 *              viewer opens this once and sits in a plain read
 *              loop, redrawing whatever comes back, with no
 *              polling timer.  claudegraph uses this.
 *
 * In both cases each fid's notion of "current" is private and
 * independent of the requested offset, and a short read (fewer
 * bytes than asked for) is NOT EOF: if the client's buffer is
 * smaller than one snapshot, read again on the same fid to get
 * the rest of the snapshot before the fid either returns EOF
 * (graph) or blocks for the next change (graphlive).
 *
 * fa->graphgen/graphbuf/graphlen/graphoff are private per-fid
 * state guarded by graphlk, set up by fsopen and released by
 * fsdestroyfid.  graphread implements both files; the caller
 * passes live=1 for graphlive, live=0 for graph.  fa->grapheof
 * latches once a non-live fid has returned EOF, so a subsequent
 * read stays at EOF instead of re-fetching the same snapshot.
 *
 * The "is there more of the current snapshot to deliver" test
 * below is fa->graphoff < fa->graphlen, which depends on
 * graphtext() never handing back a zero-length string for a
 * real update -- see graphtext's comment.  A zero-length
 * snapshot (the graph going to zero sessions) would otherwise
 * be indistinguishable from "nothing fetched yet", and this
 * loop would fetch it, stamp fa->graphgen current, and go
 * straight back to sleep without ever responding.
 */
static void
graphread(Req *r, Faux *fa, int live)
{
	long avail, want;
	char *text;

	qlock(&graphlk);
	fa->curreq = r;
	fa->flushing = 0;
	for(;;){
		if(fa->flushing){
			fa->curreq = nil;
			fa->flushing = 0;
			qunlock(&graphlk);
			respond(r, "interrupted");
			return;
		}
		if(fa->graphbuf != nil && fa->graphoff < fa->graphlen)
			break;	/* more of the current snapshot to deliver */
		if(!live && fa->grapheof){
			/* already signalled EOF on this fid; stay there */
			fa->curreq = nil;
			qunlock(&graphlk);
			r->ofcall.count = 0;
			respond(r, nil);
			return;
		}
		if(fa->graphgen >= 0 && fa->graphgen == graphgen){
			if(!live){
				/*
				 * Snapshot fully delivered and nothing has
				 * changed: a plain file returns EOF rather
				 * than blocking, so read-to-EOF consumers
				 * terminate.  Latch it so re-reads stay at
				 * EOF instead of re-fetching the same text.
				 */
				fa->grapheof = 1;
				fa->curreq = nil;
				qunlock(&graphlk);
				r->ofcall.count = 0;
				respond(r, nil);
				return;
			}
			rsleep(&graphrz);	/* graphlive: wait for a change */
			continue;
		}
		/*
		 * First read ever on this fid (graphgen < 0), or the
		 * graph changed since our last snapshot: fetch a fresh
		 * one.  graphtext() takes sessionlk and per-session
		 * locks, so graphlk must not be held here -- see its
		 * declaration comment.
		 */
		qunlock(&graphlk);
		text = graphtext();
		qlock(&graphlk);
		free(fa->graphbuf);
		fa->graphbuf = text;
		fa->graphlen = strlen(text);
		fa->graphoff = 0;
		fa->graphgen = graphgen;
	}
	avail = fa->graphlen - fa->graphoff;
	want = r->ifcall.count;
	if(want > avail)
		want = avail;
	memmove(r->ofcall.data, fa->graphbuf + fa->graphoff, want);
	r->ofcall.count = want;
	fa->graphoff += want;
	fa->curreq = nil;
	qunlock(&graphlk);
	respond(r, nil);
}

/*
 * Tflush: if the flushed request is a stream or graph read
 * blocked in streamread/graphread, mark it and wake the
 * sleeper; it responds to the old request with "interrupted".
 * A prompt write is cancelled (cancelprompt); it responds to
 * itself shortly after, with "prompt cancelled".  For anything
 * else we just respond to the flush; lib9p delays the Rflush
 * until the old request's response is sent.
 *
 * A flush that arrives in the instant between the write being
 * dispatched and doprompt registering it (promptreq) finds
 * nothing to cancel and degrades to the old behavior: the Rflush
 * waits for the round to end.
 */
static void
fsflush(Req *r)
{
	Req *old;
	Faux *fa;
	Session *s;
	uvlong path;

	old = r->oldreq;
	if(old != nil && old->fid != nil){
		path = old->fid->qid.path;
		if(QTYPE(path) == Qstream){
			fa = old->fid->aux;
			s = sessget(QSID(path));
			if(s != nil && fa != nil){
				qlock(&s->streamlk);
				if(fa->curreq == old){
					fa->flushing = 1;
					rwakeupall(&s->streamrz);
				}
				qunlock(&s->streamlk);
			}
			sessput(s);
		} else if(path == Qgraph || path == Qgraphlive){
			fa = old->fid->aux;
			if(fa != nil){
				qlock(&graphlk);
				if(fa->curreq == old){
					fa->flushing = 1;
					rwakeupall(&graphrz);
				}
				qunlock(&graphlk);
			}
		} else if(QTYPE(path) == Qprompt && old->ifcall.type == Twrite){
			/*
			 * The client gave up on its prompt write (DEL in a
			 * terminal, a killed cat): that is a request to stop
			 * the round.  Cancelling it makes doprompt respond
			 * soon, which is also what releases the Rflush --
			 * lib9p holds it until the old request answers, so
			 * without this the interrupted writer would sit in
			 * its write until the model finished.
			 */
			s = sessget(QSID(path));
			if(s != nil){
				cancelprompt(s, old);
				sessput(s);
			}
		}
	}
	respond(r, nil);
}

/*
 * A fid is opened at most once (lib9p rejects a second Topen on
 * an already-open fid) and a walked fid starts with a nil aux,
 * so fa is always freshly allocated and zeroed here.  Only the
 * fields whose "unset" value is not zero need initializing:
 * both generation cursors use -1 as their sentinel, because 0
 * is a real generation (a fresh session's streamgen, or the
 * global graphgen before any change) and a zeroed cursor would
 * be mistaken for "already latched to / delivered generation 0".
 */
static void
fsopen(Req *r)
{
	Faux *fa;
	uvlong path;
	int type, sid;
	Session *s;

	fa = r->fid->aux;
	if(fa == nil){
		fa = emallocz(sizeof *fa, 1);
		r->fid->aux = fa;
	}

	path = r->fid->qid.path;
	type = QTYPE(path);
	sid = QSID(path);

	if(type == Qstream){
		fa->streamgen = -1;	/* not yet latched */
		s = sessget(sid);
		if(s != nil){
			qlock(&s->streamlk);
			fa->streamopengen = s->streamgen;
			fa->streamidle = s->streamdone;
			qunlock(&s->streamlk);
			sessput(s);
		}
	}else if(path == Qgraph || path == Qgraphlive)
		fa->graphgen = -1;	/* no snapshot delivered yet */
	respond(r, nil);
}

static void
fsread(Req *r)
{
	uvlong path;
	int type, sid, i;
	Session *s;
	char *text;
	Faux *fa;

	path = r->fid->qid.path;
	type = QTYPE(path);
	sid = QSID(path);

	fa = r->fid->aux;	/* always set by fsopen */

	if(type >= Qok){
		okread(r, type, sid);
		return;
	}

	if(path == Qroot){
		dirread9p(r, rootgen, nil);
		respond(r, nil);
		return;
	}

	if(path == Qclone){
		if(fa->clone == nil){
			/*
			 * newsession -> genname reads namefs, which can
			 * block indefinitely if the name server is hung,
			 * so don't hold the srv loop across it.  See
			 * clonelk's comment for why the allocation is
			 * locked and re-checked.
			 */
			srvrelease(&clsrv);
			qlock(&clonelk);
			if(fa->clone == nil)
				fa->clone = newsession(nil);
			qunlock(&clonelk);
			srvacquire(&clsrv);
		}
		s = fa->clone;
		readstr(r, s->name);
		respond(r, nil);
		return;
	}

	if(path == Qmodels){
		srvrelease(&clsrv);
		modelstext(r);
		srvacquire(&clsrv);
		return;
	}

	if(path == Qnew){
		readstr(r, newusage);
		respond(r, nil);
		return;
	}

	if(path == Qgraph || path == Qgraphlive){
		srvrelease(&clsrv);
		graphread(r, fa, path == Qgraphlive);
		srvacquire(&clsrv);
		return;
	}

	if(type == Qsess){
		dirread9p(r, sessgen, (void*)(uintptr)sid);
		respond(r, nil);
		return;
	}

	s = sessget(sid);
	if(s == nil){
		respond(r, "session gone");
		return;
	}

	if(type == Qstream){
		srvrelease(&clsrv);
		streamread(r, s, fa);
		srvacquire(&clsrv);
		sessput(s);
		return;
	}

	for(i = 0; i < nelem(sessfiles); i++)
		if(sessfiles[i].type == type && sessfiles[i].rd != nil)
			break;
	if(i == nelem(sessfiles)){
		respond(r, "bug in fsread");
		sessput(s);
		return;
	}
	qlock(&s->lk);
	text = sessfiles[i].rd(s);
	qunlock(&s->lk);
	readstr(r, text);
	free(text);
	respond(r, nil);
	sessput(s);
}

/*
 * Handle a ctl command.  Called with s->lk held.
 * Returns nil on success or an error string.
 *
 * hangupp/reloadp are out-parameters for the two commands whose
 * real work must happen with no session lock held: hangup acts
 * on the whole session (including freeing it), and reloadskills
 * acts on every session, including this one, which is already
 * locked by our caller (fswrite) -- relocking it here would
 * deadlock.  Both commands just flag the request and return;
 * fswrite does the actual work after unlocking.
 */
static char*
handlectl(Session *s, char *cmd, int *hangupp, int *reloadp)
{
	if(strcmp(cmd, "clear") == 0){
		if(s->busy)
			return "session busy";
		convclear(s->conv);
		free(s->lastreply);
		s->lastreply = nil;
		free(s->lasterror);
		s->lasterror = nil;
		free(s->lastreqs);
		s->lastreqs = nil;
		free(s->usage.stop_reason);
		memset(&s->usage, 0, sizeof s->usage);
		streamclear(s, 1);
	} else if(strncmp(cmd, "compact", 7) == 0
	&& (cmd[7] == '\0' || cmd[7] == ' ')){
		char *v;
		int keep;
		if(s->busy)
			return "session busy";
		v = cmd + 7;
		while(*v == ' ') v++;
		/*
		 * keep = number of most recent exchanges to retain.
		 * Default 4: enough recent context to keep working,
		 * while shedding the bulk of an old session (each
		 * exchange can carry tens of KB of stale tool output).
		 * The most recent exchange is never dropped.  The
		 * effect is visible in ctl's exchanges/bytes fields.
		 */
		if(*v == '\0')
			keep = 4;
		else if(!strictint(v, &keep))
			return "compact: invalid keep count";
		if(keep < 1)
			return "compact: keep count must be at least 1";
		convcompact(s->conv, keep);
	} else if(strncmp(cmd, "parent", 6) == 0
	&& (cmd[6] == '\0' || cmd[6] == ' ')){
		/*
		 * Record which session (by name) spawned this one, for
		 * a graph viewer to draw an edge.  This is purely a
		 * label the caller volunteers -- typically right after
		 * cloning a sub-agent session -- claude9fs has no other
		 * way to know the relationship.  "parent -" or "parent"
		 * with nothing after it clears the label.
		 */
		char *v;
		v = cmd + 6;
		while(*v == ' ') v++;
		free(s->parent);
		s->parent = (*v != '\0' && strcmp(v, "-") != 0) ? estrdup(v) : nil;
		bumpgraph();
	} else if(strncmp(cmd, "gate", 4) == 0
	&& (cmd[4] == '\0' || cmd[4] == ' ')){
		char *v;
		v = cmd + 4;
		while(*v == ' ') v++;
		if(*v == '\0' || strcmp(v, "on") == 0)
			s->gated = 1;
		else if(strcmp(v, "off") == 0)
			s->gated = 0;
		else
			return "gate: expected on or off";
	} else if(strncmp(cmd, "reqlog", 6) == 0
	&& (cmd[6] == '\0' || cmd[6] == ' ')){
		/*
		 * Record the request bodies of each prompt in the
		 * requests file (see rdrequests).  Takes effect from
		 * the next prompt; a round in flight keeps logging or
		 * not as it started (the worker only reads the flag).
		 */
		char *v;
		v = cmd + 6;
		while(*v == ' ') v++;
		if(*v == '\0' || strcmp(v, "on") == 0)
			s->conv->logreqs = 1;
		else if(strcmp(v, "off") == 0)
			s->conv->logreqs = 0;
		else
			return "reqlog: expected on or off";
	} else if(strcmp(cmd, "cancel") == 0){
		/*
		 * Stop the prompt in flight; the writer's own write
		 * then fails with "prompt cancelled".  For clients that
		 * are not blocked in that write (an acme Stop button);
		 * one that is gets the same effect from interrupting
		 * the write, via Tflush (see fsflush).
		 */
		if(!cancellocked(s))
			return "cancel: no prompt in flight";
	} else if(strcmp(cmd, "hangup") == 0){
		*hangupp = 1;
	} else if(strcmp(cmd, "reloadskills") == 0){
		if(skillsdir == nil)
			return "no skills directory configured (start claude9fs with -K)";
		*reloadp = 1;
	} else if(strncmp(cmd, "autocontinue", 12) == 0){
		char *v;
		int n;
		v = cmd + 12;
		while(*v == ' ') v++;
		if(*v == '\0')
			n = 3;	/* default: up to 3 rounds */
		else if(!strictint(v, &n))
			return "autocontinue: invalid count";
		if(n < 0) n = 0;
		s->autocont = n;
	} else if(strcmp(cmd, "noautocontinue") == 0){
		s->autocont = 0;
	} else if(strncmp(cmd, "maxrounds", 9) == 0
	&& (cmd[9] == '\0' || cmd[9] == ' ')){
		/*
		 * Per-prompt tool-loop round cap (claudeconverse's
		 * bound).  "maxrounds" alone restores the default.  A
		 * round in flight keeps the cap it started with; the
		 * new value applies from the next prompt.
		 */
		char *v;
		int n;
		v = cmd + 9;
		while(*v == ' ') v++;
		if(*v == '\0')
			n = 0;	/* Defmaxrounds */
		else if(!strictint(v, &n) || n < 1)
			return "maxrounds: count must be a positive integer";
		s->conv->maxrounds = n;
	} else
		return "unknown ctl command";
	return nil;
}

/*
 * The root "new" file: create a fully configured session in
 * one write, or create nothing.
 *
 * Wiring a sub-agent through clone is one read to learn the
 * name and then one write per setting -- seven or eight tool
 * rounds for a local-model session, each a full request from
 * the coordinating model, and the session sits on the default
 * (cloud) provider and model between them.  A half-applied
 * configuration therefore does not merely misbehave: it sends
 * the prompt to the wrong, expensive place.  This file makes
 * creation atomic from the caller's view: the spec is parsed
 * and its integers validated before any session exists, the
 * remaining settings are applied through the same wr and ctl
 * handlers the individual files use, and any failure deletes
 * the session and returns that handler's error.  The caller
 * chooses the name, so no read-back is needed to find the
 * session afterward.
 *
 * Spec format: one "key value" per line.  name is required;
 * everything else is optional and defaults exactly as a clone
 * does.  system, if present, must be last: its value is the
 * rest of the write, newlines included.  Reading the file
 * returns this key list.
 */
static char newusage[] =
	"write one 'key value' per line to create a session:\n"
	"  name NAME            required; no whitespace or '/', not in use\n"
	"  parent NAME          graph label (see ctl parent)\n"
	"  provider P           anthropic | openai | responses\n"
	"  baseurl URL          endpoint override, or - for the provider default\n"
	"  model ID\n"
	"  tokens N             max output tokens\n"
	"  thinking SPEC        0 | off | <budget> | adaptive [effort]\n"
	"  effort E             default | none | low | medium | high | xhigh\n"
	"  maxrounds N          tool-loop round cap per prompt\n"
	"  autocontinue N       auto 'Continue.' rounds; 0 = off\n"
	"  gate on|off          queue prompts behind other gated sessions on the same baseurl\n"
	"  reqlog on|off        record each prompt's request bodies in the requests file\n"
	"  system TEXT          must be last; TEXT runs to the end of the write\n"
	"On any error nothing is created.  Then write the session's prompt file.\n";

typedef struct Newspec Newspec;
struct Newspec {
	char *name, *parent, *provider, *baseurl, *model, *tokens,
	     *thinking, *effort, *system;
	int maxrounds;		/* 0 = default */
	int autocont;		/* -1 = not given */
	int gate;		/* -1 = not given */
	int reqlog;		/* -1 = not given */
};

static int
badname(char *name)
{
	char *p;
	int i;

	if(name == nil || name[0] == '\0')
		return 1;
	for(p = name; *p != '\0'; p++)
		if(*p == '/' || *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
			return 1;
	for(i = 0; i < nelem(rootfiles); i++)
		if(strcmp(name, rootfiles[i].name) == 0)
			return 1;
	return 0;
}

/*
 * Parse the spec in place (data is our own copy).  Values are
 * pointers into data; nothing is allocated.  Returns nil or a
 * static error string.
 */
static char*
parsenew(char *data, Newspec *sp)
{
	char *line, *next, *key, *val;
	int n;

	memset(sp, 0, sizeof *sp);
	sp->autocont = -1;
	sp->gate = -1;
	sp->reqlog = -1;
	for(line = data; line != nil; line = next){
		next = strchr(line, '\n');
		if(next != nil)
			*next++ = '\0';
		while(*line == ' ' || *line == '\t')
			line++;
		if(*line == '\0')
			continue;
		key = line;
		val = line;
		while(*val != '\0' && *val != ' ' && *val != '\t')
			val++;
		if(*val != '\0')
			*val++ = '\0';
		while(*val == ' ' || *val == '\t')
			val++;
		if(strcmp(key, "system") == 0){
			/* rest of the write, newlines restored */
			if(next != nil)
				next[-1] = '\n';
			sp->system = val;
			break;
		}
		if(strcmp(key, "name") == 0)
			sp->name = val;
		else if(strcmp(key, "parent") == 0)
			sp->parent = val;
		else if(strcmp(key, "provider") == 0)
			sp->provider = val;
		else if(strcmp(key, "baseurl") == 0)
			sp->baseurl = val;
		else if(strcmp(key, "model") == 0)
			sp->model = val;
		else if(strcmp(key, "tokens") == 0)
			sp->tokens = val;
		else if(strcmp(key, "thinking") == 0)
			sp->thinking = val;
		else if(strcmp(key, "effort") == 0)
			sp->effort = val;
		else if(strcmp(key, "maxrounds") == 0){
			if(!strictint(val, &n) || n < 1)
				return "maxrounds: count must be a positive integer";
			sp->maxrounds = n;
		}else if(strcmp(key, "autocontinue") == 0){
			if(!strictint(val, &n) || n < 0)
				return "autocontinue: invalid count";
			sp->autocont = n;
		}else if(strcmp(key, "gate") == 0){
			if(strcmp(val, "on") == 0)
				sp->gate = 1;
			else if(strcmp(val, "off") == 0)
				sp->gate = 0;
			else
				return "gate: expected on or off";
		}else if(strcmp(key, "reqlog") == 0){
			if(strcmp(val, "on") == 0)
				sp->reqlog = 1;
			else if(strcmp(val, "off") == 0)
				sp->reqlog = 0;
			else
				return "reqlog: expected on or off";
		}else
			return "new: unknown key (read the new file for the list)";
	}
	if(badname(sp->name))
		return "new: name is required and must be one word without '/'";
	return nil;
}

/*
 * Apply the spec to a fresh session.  Called with s->lk held.
 * Order matters in two places: provider before model (a model
 * write does not depend on it today, but provider resets the
 * request quirks), and tokens before thinking (wrthinking's
 * budget check reads maxtokens).
 */
static char*
applynew(Session *s, Newspec *sp)
{
	char *err;

	if(sp->provider != nil && (err = wrprovider(s, sp->provider)) != nil)
		return err;
	if(sp->baseurl != nil && (err = wrbaseurl(s, sp->baseurl)) != nil)
		return err;
	if(sp->model != nil && (err = wrmodel(s, sp->model)) != nil)
		return err;
	if(sp->tokens != nil && (err = wrtokens(s, sp->tokens)) != nil)
		return err;
	if(sp->thinking != nil && (err = wrthinking(s, sp->thinking)) != nil)
		return err;
	if(sp->effort != nil && (err = wreffort(s, sp->effort)) != nil)
		return err;
	if(sp->maxrounds != 0)
		s->conv->maxrounds = sp->maxrounds;
	if(sp->autocont >= 0)
		s->autocont = sp->autocont;
	if(sp->gate >= 0)
		s->gated = sp->gate;
	if(sp->reqlog >= 0)
		s->conv->logreqs = sp->reqlog;
	if(sp->parent != nil && sp->parent[0] != '\0' && strcmp(sp->parent, "-") != 0){
		free(s->parent);
		s->parent = estrdup(sp->parent);
	}
	if(sp->system != nil && (err = wrsystem(s, sp->system)) != nil)
		return err;
	return nil;
}

/*
 * Write to the root new file.  Takes ownership of data.  No
 * srvrelease: with a caller-chosen name newsession never
 * touches namefs, and nothing here blocks on the network.
 */
static void
donew(Req *r, char *data)
{
	Newspec sp;
	Session *s;
	char *err;
	int sid;

	err = parsenew(data, &sp);
	if(err != nil){
		free(data);
		respond(r, err);
		return;
	}
	s = newsession(sp.name);
	if(s == nil){
		free(data);
		respond(r, "new: session name already in use");
		return;
	}
	sid = s->id;
	qlock(&s->lk);
	err = applynew(s, &sp);
	qunlock(&s->lk);
	free(data);
	if(err != nil){
		/* leave no half-configured session behind */
		delsession(sid);
		sessput(s);
		respond(r, err);
		return;
	}
	bumpgraph();
	sessput(s);
	r->ofcall.count = r->ifcall.count;
	respond(r, nil);
}

/*
 * Run one prompt round (plus auto-continue rounds) for a
 * session.  Called from fswrite with the srv loop released
 * and a session reference held.  s->busy is set, so no other
 * prompt write, clear, or model/system/tokens change can
 * touch s->conv while claudeconverse is walking it.
 *
 * Round 0 answers the user's message; if a round was
 * guillotined by max_tokens, or hit the tool-loop round cap
 * while still calling tools, and auto-continue is enabled,
 * "Continue." is sent up to autocont more times.  The stream
 * stays open across continuations, so readers see seamless
 * text.  A genuinely failed round stops the loop: continuing a
 * broken round compounds the damage and hides the error.  The
 * tool-loop-limit case is not such a failure -- the
 * conversation is left well-formed and resumable -- so it is
 * treated like max_tokens (see the loop below).
 *
 * Token usage accumulates in a local Usage and is published
 * to s->usage under s->lk only when the round ends, so other
 * fids can read the usage file at any time without racing the
 * unlocked updates claudeconverse makes mid-round.  (Mid-round
 * reads see the previous round's totals.)
 */
static void
doprompt(Req *r, Session *s, char *data)
{
	char *reply, *err;
	int autocont, round, ok, skipped;
	Gate *gate;
	Usage u;
	Fmt f;

	qlock(&s->lk);
	if(s->busy){
		qunlock(&s->lk);
		free(data);
		respond(r, "session busy");
		return;
	}
	s->busy = 1;
	s->lastact = time(0);
	free(s->lasterror);
	s->lasterror = nil;
	convappend(s->conv, msgnew(Muser, data, nil));
	guardprompt(s->conv->guard);
	free(data);
	autocont = s->autocont;
	gate = nil;
	if(s->gated && s->conv->baseurl != nil)
		gate = gateget(s->conv->baseurl);
	/*
	 * Register for cancellation, in the same critical section
	 * that marks the session busy so a cancel can never see one
	 * without the other.  The flag is cleared here, not at the
	 * end of the previous prompt: only a cancel that arrives
	 * while busy counts.
	 */
	s->conv->cancel = 0;
	/*
	 * Start this prompt's request log empty.  Safe here: busy is
	 * set and no round is running, so nothing else touches it.
	 */
	free(s->conv->reqlog.s);
	memset(&s->conv->reqlog, 0, sizeof s->conv->reqlog);
	s->conv->nreqlog = 0;
	s->promptreq = r;
	s->wtid = threadid();
	s->waitgate = gate;
	qunlock(&s->lk);
	bumpgraph();

	memset(&u, 0, sizeof u);
	streamclear(s, 0);
	fmtstrinit(&f);
	ok = 0;
	err = nil;

	/*
	 * gated: wait our turn behind other gated sessions on this
	 * baseurl.  A cancel or hangup while queued wakes us and we
	 * decline the gate, so no model run is started (see gateenter).
	 * From here on, gate non-nil means "we hold it".
	 */
	skipped = 0;
	if(gate != nil && !gateenter(gate, s)){
		gate = nil;
		skipped = 1;
		err = estrdup(Cancelmsg " while queued");
	}

	for(round = 0; !skipped; round++){
		reply = claudeconverse(s->conv, &u, streamcb, s, &err);
		if(reply != nil){
			fmtprint(&f, "%s%s", round ? "\n" : "", reply);
			free(reply);
			ok = 1;
		}
		if(reply == nil || round >= autocont || s->conv->cancel)
			break;
		/*
		 * Decide whether to auto-continue.  Two cases are
		 * recoverable; everything else stops the loop.
		 *
		 * 1. max_tokens: the round was guillotined mid-output.
		 *    claudeconverse already answered any orphaned
		 *    tool_use with a "not executed" result, so the
		 *    conversation is well-formed and "Continue." picks
		 *    up where the cut fell.  err is nil here.
		 *
		 * 2. tool loop limit: the per-prompt round cap (ctl
		 *    maxrounds, default Defmaxrounds) was hit while the
		 *    model was still calling tools.  This sets err to
		 *    the recoverable "tool loop limit reached" string,
		 *    but leaves the conversation well-formed and ending
		 *    on a tool_results user turn.  (The "tool/advisor"
		 *    variant, emitted when the cap fell on an advisor
		 *    pause, is deliberately not matched: that history
		 *    ends on an assistant turn and cannot take a
		 *    "Continue.")
		 *    "Continue." (merged into that turn by buildreq)
		 *    lets the model resume.  Clear err so the
		 *    continuation round starts clean; if that round in
		 *    turn fails for real, its error is recorded then.
		 *
		 * A genuine API error (err set, not the tool-loop
		 * limit) must NOT be continued: resending a broken or
		 * wedged conversation just repeats the failure (this is
		 * how an earlier attempt turned one error into a loop of
		 * "request body is not valid JSON").
		 */
		if(err != nil){
			if(!toollimiterr(err))
				break;
			free(err);
			err = nil;
		}else if(u.stop_reason == nil
		|| strcmp(u.stop_reason, "max_tokens") != 0)
			break;
		qlock(&s->lk);
		convappend(s->conv, msgnew(Muser, "Continue.", nil));
		qunlock(&s->lk);
		free(u.stop_reason);
		u.stop_reason = nil;
	}

	if(gate != nil)
		gateleave(gate);

	streamfinish(s);
	reply = fmtstrflush(&f);

	/*
	 * Make the published stop_reason tell the truth about how
	 * the prompt ended.  A round that failed outright (API
	 * error such as an exhausted credit balance, HTTP failure,
	 * dropped connection, context overflow) never sets a stop
	 * reason of its own, so u.stop_reason is either nil (shown
	 * as "none") or STALE: the previous successful round's
	 * value, typically "tool_use", which reads as if the loop
	 * had merely been capped.  Report "error" instead; the
	 * details are in the error file.  The round-cap errors
	 * ("tool loop limit reached", "tool/advisor loop limit
	 * reached") are not failures: their stop_reason is the
	 * last round's real one (tool_use / pause_turn) and is
	 * left alone.
	 */
	if(cancelerr(err)){
		free(u.stop_reason);
		u.stop_reason = estrdup("cancelled");
	}else if(err != nil || !ok){
		if(err == nil || strstr(err, "loop limit reached") == nil){
			free(u.stop_reason);
			u.stop_reason = estrdup("error");
		}
	}

	qlock(&s->lk);
	s->busy = 0;
	/*
	 * Deregister before responding.  With wtid cleared under lk
	 * no later cancel can threadint this thread, so nothing can
	 * interrupt the blocking calls in respond() and lib9p's reply
	 * path.
	 */
	s->promptreq = nil;
	s->wtid = 0;
	s->waitgate = nil;
	s->lastact = time(0);
	bumpgraph();
	/*
	 * Publish the request log (ownership moves; the round is
	 * over, so the Conv's buffer is no longer being appended).
	 * With logging off nothing was recorded; keep whatever an
	 * earlier logged prompt left rather than blanking it.
	 */
	if(s->conv->logreqs || s->conv->reqlog.s != nil){
		free(s->lastreqs);
		s->lastreqs = s->conv->reqlog.s;
		memset(&s->conv->reqlog, 0, sizeof s->conv->reqlog);
	}
	free(s->usage.stop_reason);
	s->usage = u;	/* struct copy; stop_reason ownership moves */
	if(cancelerr(err)){
		/*
		 * Cancelled.  Not a failure and not a success: keep
		 * what earlier rounds of this prompt produced (readable
		 * from the prompt file; this round's partial text was
		 * only streamed), record the cancel in the error file,
		 * and fail the writer's write so it knows the answer is
		 * incomplete.  If nobody is waiting on the write any
		 * more (it was flushed) lib9p drops this response.
		 */
		free(s->lasterror);
		s->lasterror = err;	/* ownership moves */
		free(s->lastreply);
		s->lastreply = reply;	/* ownership moves */
		qunlock(&s->lk);
		respond(r, Cancelmsg);
		return;
	}
	if(!ok){
		char errbuf[512];
		if(err != nil)
			snprint(errbuf, sizeof errbuf, "%s", err);
		else
			rerrstr(errbuf, sizeof errbuf);
		/*
		 * An over-limit error wedges the session: the history
		 * is now too big for the model's context window, and
		 * every resend fails identically until it shrinks.
		 * Say so, and name the escape hatches, instead of
		 * leaving the user staring at a raw API string.
		 */
		if(overlimiterr(errbuf)){
			char *msg;
			msg = overlimitmsg(errbuf);
			snprint(errbuf, sizeof errbuf, "%s", msg);
			free(msg);
		}
		free(err);
		free(reply);
		s->lasterror = estrdup(errbuf);
		free(s->lastreply);
		s->lastreply = nil;
		qunlock(&s->lk);
		respond(r, errbuf);
		return;
	}

	/*
	 * Partial success: we got some text, but a later round
	 * failed (API error mid-tool-loop, round cap, dropped
	 * connection).  Keep the partial reply readable, but
	 * record the error so it is visible in the error file
	 * instead of silently passing off a truncated answer
	 * as complete.
	 */
	if(err != nil){
		/*
		 * A context overflow partway through a tool loop is the
		 * usual way sessions hit the limit (history grows each
		 * round), and lands here, not in the !ok branch above,
		 * because earlier rounds produced text.  Give the same
		 * advice; the session is just as wedged.
		 */
		if(overlimiterr(err)){
			s->lasterror = overlimitmsg(err);
			free(err);
		}else
			s->lasterror = err;	/* ownership moves */
	}

	free(s->lastreply);
	s->lastreply = reply;
	qunlock(&s->lk);
	r->ofcall.count = r->ifcall.count;
	respond(r, nil);
}

static void
fswrite(Req *r)
{
	uvlong path;
	int type, sid, hangup, reload, i;
	Session *s;
	char *data, *err;
	long count;

	path = r->fid->qid.path;
	type = QTYPE(path);
	sid = QSID(path);

	count = r->ifcall.count;
	data = emalloc(count + 1);
	memmove(data, r->ifcall.data, count);
	data[count] = '\0';
	while(count > 0 && (data[count-1] == '\n' || data[count-1] == '\r'))
		data[--count] = '\0';

	/*
	 * Root files share sid 0 with session 0 (see the qid
	 * comment at the top), so they must be recognized before
	 * any session lookup.  new is the only writable one.
	 */
	if(path < Qsess){
		if(path == Qnew)
			donew(r, data);
		else{
			free(data);
			respond(r, "permission denied");
		}
		return;
	}

	if(type >= Qok){
		if(type == Qokctl)
			err = okctl(sid, data);
		else
			err = estrdup("permission denied");
		free(data);
		if(err == nil)
			r->ofcall.count = r->ifcall.count;
		respond(r, err);
		free(err);
		return;
	}

	s = sessget(sid);
	if(s == nil){
		free(data);
		respond(r, "session gone");
		return;
	}

	switch(type){
	case Qprompt:
		if(count == 0){
			free(data);
			r->ofcall.count = r->ifcall.count;
			respond(r, nil);
			break;
		}
		srvrelease(&clsrv);
		doprompt(r, s, data);
		srvacquire(&clsrv);
		break;

	case Qctl:
		hangup = 0;
		reload = 0;
		qlock(&s->lk);
		err = handlectl(s, data, &hangup, &reload);
		qunlock(&s->lk);
		free(data);
		if(err != nil){
			respond(r, err);
			break;
		}
		if(hangup){
			/*
			 * Nobody can read the result of a session that is
			 * going away: stop its round rather than let it run
			 * to completion (or, if queued, start at all).
			 */
			cancelprompt(s, nil);
			delsession(sid);
		}
		if(reload)
			doreloadskills();
		r->ofcall.count = r->ifcall.count;
		respond(r, nil);
		break;

	default:
		/* settings files: dispatch through the table */
		for(i = 0; i < nelem(sessfiles); i++)
			if(sessfiles[i].type == type && sessfiles[i].wr != nil)
				break;
		if(i == nelem(sessfiles)){
			free(data);
			respond(r, "permission denied");
			break;
		}
		qlock(&s->lk);
		if(s->busy){
			qunlock(&s->lk);
			free(data);
			respond(r, "session busy");
			break;
		}
		err = sessfiles[i].wr(s, data);
		qunlock(&s->lk);
		free(data);
		if(err != nil){
			respond(r, err);
			break;
		}
		r->ofcall.count = r->ifcall.count;
		respond(r, nil);
		break;
	}
	sessput(s);
}

static void
fsdestroyfid(Fid *fid)
{
	Faux *fa;

	fa = fid->aux;
	if(fa != nil){
		/* drop the reference held by a clone fid */
		sessput(fa->clone);
		free(fa->graphbuf);
		free(fa);
		fid->aux = nil;
	}
}

static void
usage(void)
{
	fprint(2, "usage: %s [-K skillsdir] [-n namepath] [-s srvname] [-m mtpt] "
		"[-M model] [-P provider] [-t maxtokens] [-r maxrounds] "
		"[-w projectdir] [-U]\n", argv0);
	threadexitsall("usage");
}

void
threadmain(int argc, char **argv)
{
	char *srvname, *mtpt, *defprovname, *key, *arg;

	srvname = nil;
	mtpt = "/mnt/claude";
	defprovname = "anthropic";

	ARGBEGIN{
	case 'n':
		namepath = EARGF(usage());
		break;
	case 'K':
		skillsdir = EARGF(usage());
		break;
	case 's':
		srvname = EARGF(usage());
		break;
	case 'm':
		mtpt = EARGF(usage());
		break;
	case 'M':
		defmodel = EARGF(usage());
		break;
	case 'P':
		defprovname = EARGF(usage());
		break;
	case 't':
		arg = EARGF(usage());
		if(!strictint(arg, &defmaxtokens) || defmaxtokens <= 0)
			usage();
		break;
	case 'w':
		arg = EARGF(usage());
		arg = okctl(0, esmprint("root %s", arg));
		if(arg != nil){
			fprint(2, "%s: -w: %s\n", argv0, arg);
			threadexitsall("root");
		}
		break;
	case 'U':
		defguardoff = 1;
		break;
	case 'r':
		arg = EARGF(usage());
		if(!strictint(arg, &defmaxrounds) || defmaxrounds <= 0)
			usage();
		break;
	default:
		usage();
	}ARGEND

	if(argc != 0)
		usage();

	/*
	 * Keys: both env vars are read; only the DEFAULT provider's
	 * key is required.  Sessions can switch to any provider
	 * whose key is present (see wrprovider).  The default stays
	 * anthropic -- we are claude9fs, after all -- but -P openai
	 * with only $OPENAI_API_KEY set is a supported way to run.
	 */
	apikey = getenv("ANTHROPIC_API_KEY");
	openaikey = getenv("OPENAI_API_KEY");
	defprov = providerlookup(defprovname);
	if(defprov < 0){
		fprint(2, "unknown provider %s (anthropic, openai, or responses)\n", defprovname);
		threadexitsall("bad provider");
	}
	key = provkey(defprov);
	if(key[0] == '\0'){
		if(provneedskey(defprov)){
			fprint(2, "no API key for default provider %s: "
				"set $ANTHROPIC_API_KEY, or $OPENAI_API_KEY with -P openai\n",
				defprovname);
			threadexitsall("no api key");
		}
		/*
		 * openai with no key: fine for a keyless local/compat
		 * server (see provneedskey), but say so -- a forgotten
		 * $OPENAI_API_KEY aimed at real api.openai.com will
		 * only surface as a 401 on the first request otherwise.
		 */
		fprint(2, "warning: no $OPENAI_API_KEY set; requests will carry no "
			"Authorization header (fine for a keyless local/compat "
			"server; api.openai.com will reject them with 401)\n");
	}
	/*
	 * Default model follows the default provider unless -M
	 * overrides it: an anthropic model name sent to openai (or
	 * vice versa) fails every request out of the box.
	 */
	if(defmodel == nil){
		if(strcmp(providername(defprov), "openai") == 0
		|| strcmp(providername(defprov), "responses") == 0)
			defmodel = "gpt-4o";
		else
			defmodel = "claude-opus-4-8";
	}

	if(skillsdir != nil){
		defskills = readskills(skillsdir);
		if(defskills != nil)
			fprint(2, "loaded skills from %s\n", skillsdir);
	}

	graphrz.l = &graphlk;

	memset(&clsrv, 0, sizeof clsrv);
	clsrv.attach = fsattach;
	clsrv.walk1 = fswalk1;
	clsrv.open = fsopen;
	clsrv.stat = fsstat;
	clsrv.read = fsread;
	clsrv.write = fswrite;
	clsrv.flush = fsflush;
	clsrv.destroyfid = fsdestroyfid;
	threadpostmountsrv(&clsrv, srvname, mtpt, MREPL|MCREATE);
	threadexits(nil);
}
