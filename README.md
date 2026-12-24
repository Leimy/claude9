# claude9

A multi-provider AI coding client for 9front, exposed as a 9P
filesystem.  It supports the Anthropic Messages API, OpenAI Chat
Completions-compatible APIs, and the OpenAI Responses API.

claude9 consists of three user-facing components:

- **claude9fs** - a 9P filesystem server that exposes model sessions
  as files, suitable for scripting and integration with any tool that
  can read and write files.
- **claudetalk** - an rc shell script that drives claude9fs to give you
  an interactive chat interface in the terminal.
- **claudegraph** - a libdraw viewer for live main and sub-agent
  sessions.

Together they replace the older standalone `claude9` chat
client; everything that program did can be done through the
filesystem instead, and the filesystem composes with the rest
of the system in the usual Plan 9 way.

## Safety and risks - read this first

**claude9fs gives the model the ability to read, write, edit,
and delete files on your machine.**  When you write to `prompt`,
claude9fs runs a tool loop in which the model can call the
following tools.  Risky file changes ask you first (see Approvals
and Undo); everything else runs unprompted:

- `create_file` - create or overwrite a file at any path the
  process can write to.
- `replace_string` - find and replace an exact string in an
  existing file (must match exactly once, unless `replace_all`).
- `batch_replace` - several such replacements, across up to 16
  files, validated together and applied all or nothing.
- `read_file` - read any file the process can read, whole or
  by line range.
- `list_directory` - list any directory the process can read.
- `search_files` - find literal text in a file or tree.
- `delete_file` - remove a file at any path the process can
  write to.
- `web_search` - have claude9fs itself issue an outbound HTTP
  GET (through webfs) to a search engine with a model-chosen
  query, and return a list of result titles and URLs.
- `web_fetch` - fetch the text content of a URL, but only a
  URL that a previous `web_search` call in the same session
  actually returned.

Tool calls run with the full authority of the user that started
claude9fs.  On Plan 9 that typically means your whole home tree,
anything mounted in your namespace (including `/mnt/term/...` if
you are a drawterm/cpu client into your own files).

### Worst case

The worst realistic outcome is that the model, either through
a mistake, a confused instruction, or content injected from a
file or web page you asked it to look at, **destroys or
corrupts files you care about, or leaks their contents back
through the API**.  Concretely that includes things like:

- overwriting or deleting source files, dotfiles, mail, or
  notes;
- writing new files (for example into `$home/bin` or `lib/profile`)
  that then run the next time you log in;
- reading secrets (ssh/factotum-adjacent files, API keys,
  private mail) and sending their contents to the configured
  provider as part of a tool result;
- following an instruction smuggled into a document
  ("prompt injection") that turns a request like "summarise
  this file" into "delete the following files";
- following a prompt-injected instruction to `web_search` for
  sensitive text found in a file, leaking it to the search
  engine and the network path used to reach it, as the query
  string of an outbound request claude9fs makes on the model's
  behalf;
- following an instruction planted in a fetched page's own
  text (a second-order prompt injection: a hostile page shows
  up in ordinary search results, the model `web_fetch`es it,
  and its content redirects the model's next actions), since
  `web_fetch`'s output is untrusted text like any other tool
  result;
- contacting a redirect target chosen by a hostile search
  result: redirected content is rejected, but webfs follows
  the redirect before claude9fs can inspect the final URL.

It cannot escape the permissions of the user running
claude9fs, and it does not get raw shell or network access -
the only side effects are the file tools above, the utility
tools (`read_man_page`, `mk`, `web_search`, `web_fetch`), plus
the HTTP(S) calls claude9fs itself makes through webfs to the
configured API endpoint and, for `web_search`/`web_fetch`, to
a fixed search engine or a URL that engine itself returned.
There is no general-purpose URL-fetch tool: the model cannot
name an arbitrary URL to `web_fetch`, only one it already saw
in a current-session `web_search` result.  A hostile result can
redirect webfs elsewhere before claude9fs rejects the redirected
content, so this is not a complete outbound-host boundary.  But
within those limits it can do real damage.

**Note that the `mk` tool is arbitrary code execution.**  mk
recipes are rc commands run with your full authority; a model
that writes a mkfile and then "checks the build" has run
whatever it likes.  The system prompt forbids using mk for
anything but compilation, but a prompt is policy, not a
mechanism - prompt-injected input can argue the model out of
it.  Approvals narrow this (mk arguments are checked, and edits to
mkfiles and `.rc` files ask) but do not close it: a recipe can run
a program the model just wrote.  The only real boundary is the
namespace the server runs in.

### Recommendations

- **Run it in a box.**  `claudetalk -S .` shows the model the
  current directory and hides the rest of `$home`, `/mnt`, `/n`
  and `/tmp`; a box file lists more.  This needs the separate
  mediator package, and it guards against mistakes rather than
  hostile code.  See Boxes for both.  Without the mediator, you
  can start claudetalk in an `rfork n` namespace of your own that
  hides what the model should not see.
- Keep the source trees you let it edit under version control
  and commit before each session.
- Do not run it as a user that has your long-term secrets in
  readable files.
- Treat anything the model is asked to read - web pages,
  issue trackers, third-party source - as potentially
  hostile input that may try to redirect its tool use.
- Read the tool-execution section of `claude.c` if you want to
  see exactly what each tool does.
- For a stronger boundary, run the whole thing as a dedicated
  user whose only file permissions are on the project tree.

## Approvals and Undo

This protects against a model's mistakes.  It is not a sandbox:
paths are compared by name, and mk recipes are not confined.

### What asks

Each session has a project directory.  Inside it, creating files and
editing them runs without asking.  These ask first:

- changing anything outside the project, or running mk there;
- deleting a file or replacing it wholesale with `create_file`,
  unless this session created it and nobody has changed it since;
- an edit that removes more than half of a file (400 bytes and up);
- creating or editing a build file or script (`*mkfile*`, `*.mk`,
  `*.rc`), or anything in `.git`;
- an mk target other than the default, `all`, `clean` and `tests`.

mk's `-f`, `VAR=value`, and options other than `-a -e -i -k -n -s -t`
are refused outright, since they let the model supply the commands.
Reading is never restricted.  Sub-agent session files
(`/mnt/claudesub`) and acme window files other than `event` are exempt.

claudetalk shows the question, with a short diff, while the reply is
running:

	DELETE /usr/dave/work/asteroids/asteroids.c (41210 bytes)
	  because it deletes something this session did not create
	  (always = the same for /usr/dave/work/asteroids and below, this session)
	[y]es  [n]o  [a]lways, or a one-line reason to refuse, then Enter:

Anything else you type refuses, and the model is told your reason.
Answers end at Enter, with no `^D`; a stray `^D` after one is ignored.
`a` covers the listed reasons only, so allowing edits in a directory
does not allow deletes there.  For a file directly in `$home` it
covers that file alone.

The project is claudetalk's current directory, or `-w dir`.  It may
not be `$home` or above; started there, there is no project and every
change asks.  Sub-agents get the same directory by default, and their
questions appear in the same window.  All claudetalks sharing a
sub-agent server share that default (the last one started sets it)
and all of them see sub-agents' questions; the first answer counts.

**A question nobody reads within 20 seconds is refused.**  Scripts and
other clients that write `prompt` directly therefore need
`claude9fs -w dir`, `claude9fs -U` (never ask), or the files below.
Time spent queued behind a question you are still answering does not
count, unless that one came from the other server (main or sub-agent).

### Undo

Before a tool first changes a file in a prompt, the old contents are
saved under `$home/lib/claude9.undo`.  If that fails, the change is not
made.  In claudetalk:

	/changes          files changed, newest prompt first
	/undo             put back everything the newest prompt changed
	/undo force       even if a file has changed since
	/undo NAME        the same for a sub-agent session
	/yolo             stop asking (backups continue); same as /guard off
	/yolo off         ask again; same as /guard on

`claudetalk -y` starts in yolo mode, and the prompt shows `YOLO` while
it is on.  It covers changes anywhere you can write, not just in the
project, and every session on the sub-agent server, including those of
other claudetalks.  A new claudetalk without `-y` turns asking back on
for that server.  Still refused in yolo mode: mk's `-f` and
`VAR=value`, and changes to the backups themselves.

Repeat `/undo` to go further back.  The version being undone is saved
too, as `N.undone`.  Undo is per session and is lost when the session
hangs up, but the files stay; `index` in each directory says which is
which.  Nothing prunes them.  What an mk recipe does is not recorded.

### Loop breaker

Five failed or refused file changes in a row, across rounds, stop the
prompt.  Auto-continue does not resume it; you can, by writing another
prompt.

### The approval files

Questions and answers are served on a separate attach, so that the
model, which can write files, cannot approve its own requests:

	mount /srv/claude /n/ok approve/NAME    # one session
	mount /srv/claude /n/ok approve         # all sessions

	pending    the oldest question, or empty; never blocks.  Line 1 is
	           "id N", line 2 "session NAME", then the text
	ctl        allow N | always N | deny N [reason]
	           root DIR | guard on|off | undo [force]
	changes    what /changes prints

**Do this only in a private namespace** (`rfork n`), as claudetalk
does.  A claude9fs started later from a window with it mounted would
inherit the mount, and its tools could reach it.  An mk recipe can
also mount it; confining mk is planned.

## Boxes: choosing what the model can see

A box runs claudetalk and its servers in a sandbox that shows the
directories you list, plus what the system needs to run.  Approvals
ask before risky changes; a box also keeps the rest of your files from
being read.  Boxes are optional, and need the mediator (see below).

	cd project; claudetalk -S .     # sees this directory only

For anything more, write a box file and edit it:

	claudebox new foo               # makes $home/lib/claude9/box/foo
	claudetalk -S foo

	rw $home/work/foo               # may change it; the first is the project
	ro $home/work/bar               # may read it
	hide $home/work/foo/private     # looks empty
	nokeys                          # blank the API keys
	flags -P openai -M MODEL -b http://HOST:PORT/v1/chat/completions

While it runs, from another window (a box cannot widen itself):

	claudebox ls
	claudebox ro /some/dir          # appears at once as $home/work/dir
	claudebox rw /some/dir
	claudebox drop dir
	claudebox log                   # every request the box has made

With several boxes running, say which: `claudebox -b foo ro /some/dir`.
Those changes last until the box exits; edit the box file to keep them.
`hide` takes effect only at the start.  Approvals still apply inside,
and undo backups go to the real `$home/lib/claude9.undo`.  The rest of
`$home`, `/mnt`, `/n` and `/tmp` look empty; `/sys` and `/rc` are
read-only.  A `-K` directory must be listed in the box file.

A box guards against mistakes, not hostile code: the network, `#`
devices and files reached through `/bin` are not closed off.

### The mediator

`claudebox`, which `claudetalk -S` runs, depends on the mediator, a
separate project: https://github.com/Leimy/mediator.  claude9 does not
include it, and without `-S` does not need it.  claudebox uses three
parts of it:

	mediator     9P server that exports the listed directories and checks
	             permissions on every request
	nsmanager    adds, removes and lists directories in a running box
	sandbox.rc   hides everything else and runs claudetalk inside

Fetch it and run `mk install` in its source directory.  That puts
`mediator` and `nsmanager` in `$home/bin/$objtype`, which must be bound
onto `/bin`, as the usual profile does.  Keep the source: `sandbox.rc`
is run from there.  Unless it is in `/usr/dave/work/mediator`, set `cb_med`
to its location, for example in `$home/lib/profile`:

	cb_med=$home/src/mediator

claudebox checks for all three before it starts, and says which is
missing.  The comments in `claudebox` explain how the pieces fit.

## Building

	mk
	mk install

This builds claude9fs and claudegraph and installs them to
`$home/bin/$objtype`.  The `claudetalk` and `claudebox` rc scripts
are installed to `/rc/bin`, which is
the canonical location for system-wide rc scripts on 9front;
`mk install` therefore needs write permission there (run it as
the appropriate user, e.g. `glenda` on a default 9front install,
or adjust `RCBIN` in the mkfile).  Boxes also need the mediator,
which is built and installed separately; see The mediator.

## Setup

Set the key for the provider you intend to use:

	ANTHROPIC_API_KEY=sk-ant-...
	OPENAI_API_KEY=sk-...

Anthropic is the default provider.  Start with `-P openai` to make
OpenAI the default; only the selected default provider's key is
required at startup.  If both variables are present, a live session
can switch providers through its `provider` file or claudetalk's
`/provider` command.

`$OPENAI_API_KEY` is optional, not required: the OpenAI provider
speaks Chat Completions, the wire format also implemented by local
and self-hosted servers (Ollama, llama.cpp, vllm) that perform no
auth at all.  A session can switch to `openai` and go straight to
such a server (via `baseurl`, see below) with no key configured;
claude9fs sends no `Authorization` header in that case.  Anthropic
has no keyless mode -- it is cloud-only -- so `$ANTHROPIC_API_KEY`
is always required to select or switch to that provider.  See
"Local and self-hosted servers" below.

HTTP is handled via webfs (`/mnt/web`), which must be mounted.
OpenAI-compatible servers can be selected per session through the
`baseurl` file.

## claude9fs - 9P Filesystem

	claude9fs [-K skillsdir] [-n namepath] [-s srvname] [-m mtpt]
	          [-M model] [-P provider] [-t maxtokens] [-r maxrounds]
	          [-w projectdir] [-U]

Flags:

	-K skillsdir   load skill files from this directory into the system prompt
	-n namepath    name-server file used to name sessions (default: /mnt/names/name)
	-s srvname     post to /srv with this name
	-m mtpt        mount point (default: /mnt/claude)
	-M model       default model (provider-specific default when omitted)
	-P provider    default provider: anthropic, openai, or responses (default: anthropic)
	-t maxtokens   positive default max tokens per round (default: 16384)
	-r maxrounds   default tool-loop round cap per prompt (default: 20; see Tool Use)
	-w projectdir  default project directory (default: none; see Approvals and Undo)
	-U             never ask for approval; changes are still backed up

When `-M` is omitted, the default model is `claude-opus-4-8` for
Anthropic and `gpt-4o` for OpenAI (both `openai` and `responses`).

claude9fs serves a 9P filesystem where each model conversation is
a named directory.  Reading `clone` allocates a new session and
returns its generated name (or a numeric fallback when namefs is
unavailable).

### Filesystem Layout

	/mnt/claude/
		clone         read to create a new session (returns session number)
		models        read to list available models from the API
		graph         read a one-line-per-session summary of every live
		              session; terminates with EOF (see Session Graph)
		graphlive     same summary, but a blocking long-poll for live
		              viewers (see Session Graph)
		new           write a spec to create a named, fully configured
		              session in one write (see Creating a Session);
		              read for the key list
		<n>/          session directory
			ctl       read for session info; write commands
			prompt    write a message; read the last final reply.
			          Interrupting the write cancels the prompt.
			stream    read incremental text deltas of current round
			conv      read full conversation history
			model     read/write the model name
			tokens    read/write max output tokens per round
			thinking  read/write extended thinking setting (0 = off)
			effort    read/write reasoning effort (default/none/low/medium/high/xhigh)
			system    read/write the system prompt
			provider  read/write provider (anthropic, openai, or responses)
			baseurl   read/write endpoint override (- clears it)
			advisor   Anthropic server-side advisor setting
			usage     read token usage statistics
			error     read last error message
			requests  read the last prompt's request bodies, exactly as
			          sent (needs ctl reqlog on; see Request Log)

### Creating a Session in One Write

`clone` hands out a session with default settings and a generated
name; configuring it is then one write per setting, each a
separate round trip -- and for a model driving a sub-agent, a
separate tool call and API request.  The root `new` file does
the whole job atomically.  Write one `key value` per line:

	echo 'name coder-1
	parent mysession
	provider openai
	baseurl http://localhost:8080/v1/chat/completions
	model qwen-coder
	tokens 32768
	maxrounds 25
	system You are a careful C programmer.' > /mnt/claudesub/new

`name` is required and is the session's directory name (one word,
no `/`, not a root file name, not already in use).  Every other key
is optional and defaults exactly as a cloned session does:
`parent`, `provider`, `baseurl`, `model`, `tokens`, `thinking`,
`effort`, `maxrounds`, `autocontinue`, `gate` (`on` or `off`; see
Prompt Gate), `reqlog` (`on` or `off`; see Request Log), and `system`, which must be last because its value is the rest of the write, newlines included.
Reading `new` returns this list.

The write either creates the session fully configured or creates
nothing: integers are checked before anything exists, the remaining
keys are applied through the same handlers the per-session files
use (so every invariant and error message is the same), and a
failure part-way deletes the session and returns that error.  This
matters because a fresh session sits on the default provider and
model -- cloud Opus, typically -- until it is configured; there is
no window in which a half-configured session could send a prompt to
the wrong place.  Because the caller chooses the name, no read-back
is needed: write `new`, then write `<name>/prompt`.

### Session Commands (write to ctl)

	clear              clear conversation history and usage counters
	compact [n]        drop old exchanges, keeping the n most recent (default 4)
	parent <name>      label this session as spawned by session <name> (see Session Graph)
	cancel             stop the prompt in flight (see Cancelling a Prompt);
	                   an error if nothing is running
	hangup             destroy the session, cancelling any prompt in flight
	autocontinue [n]   enable auto-continue (default n=3)
	noautocontinue     disable auto-continue
	maxrounds [n]      set the per-prompt tool-loop round cap; no n restores the default
	gate [on|off]      queue this session's prompts behind other gated sessions
	                   with the same baseurl; bare "gate" means on (see Prompt Gate)
	reqlog [on|off]    record each prompt's request bodies in the requests
	                   file; bare "reqlog" means on (see Request Log)
	reloadskills       re-read the skills directory (see Skills)

### Defaults

New sessions start with:

	provider      anthropic         (override with -P)
	model         provider default  (override with -M)
	baseurl       provider default
	tokens        16384             (override with -t)
	thinking      off
	effort        default
	advisor       off
	autocontinue  off
	maxrounds     20                (override with -r)
	gate          off
	reqlog        off

The defaults are chosen to interlock: 16384 output tokens per
round is enough that ordinary coding work never hits the cap,
and leaves room for a generous thinking budget (e.g. 8192)
underneath it.  Thinking is off by default because the right
mode depends on the model family (see Extended Thinking), and
because thinking tokens are billed output.  Auto-continue is
off by default so a runaway response costs one round, not n+1.

Two invariants are enforced when you write the files, rather
than silently patched up at request time:

- a budget written to `thinking` must satisfy
  1024 <= budget < tokens, or the write fails;
- a value written to `tokens` must exceed an active thinking
  budget, or the write fails.

The error strings name the other file, so an interactive
client always sees why a setting was refused and which knob
to turn.

### Providers and endpoints

Each session has a `provider` file containing `anthropic`, `openai`,
or `responses`.  Switching it selects the matching API key from the
server environment (`openai` and `responses` share `$OPENAI_API_KEY`;
they are two wire formats for the same account).  Switching to
`anthropic` fails if `$ANTHROPIC_API_KEY` was not available when
claude9fs started, since Anthropic has no keyless mode.  Switching to
`openai` or `responses` succeeds even with no `$OPENAI_API_KEY` set --
see "Local and self-hosted servers" below.  Switching provider does
not change the model name; set `model` too when moving between
provider model namespaces.

The `baseurl` file overrides the selected provider's chat endpoint.
Write an empty string or `-` to return to the provider default.  This
is primarily for OpenAI-compatible servers such as llama.cpp, vllm,
Ollama, or an API gateway.  The root `models` file queries
provider-default model-list endpoints for providers whose keys are
available; it does not use a session's `baseurl`, so a custom
OpenAI-compatible endpoint (one with a non-default model catalog)
will not show up there -- such servers usually serve exactly the
model they were started with, so this is rarely a problem in
practice.

#### Local and self-hosted servers

The `openai` provider is just the Chat Completions wire format; it
does not require talking to api.openai.com.  Point a session at a
local or self-hosted server with `baseurl`, and no key is needed if
that server performs no auth -- Ollama's OpenAI-compatible endpoint
(`/v1/chat/completions`) is exactly this case:

	echo openai > /mnt/claude/$n/provider
	echo llama3 > /mnt/claude/$n/model
	echo 'http://<mac-host>:11434/v1/chat/completions' > /mnt/claude/$n/baseurl

In claudetalk the same three settings are one line; `-b` writes the
session's `baseurl` (only if it does not already have one, so it
does not clobber an existing override; `-P` and `-M` are server
defaults for the fresh session, and `/provider`, `/model`, and
`/baseurl` still change any of them later):

	claudetalk -P openai -M llama3 -b 'http://<mac-host>:11434/v1/chat/completions'

With `$OPENAI_API_KEY` unset, claude9fs sends the request with no
`Authorization` header at all, rather than a malformed empty bearer
token.  If `baseurl` is later pointed back at real api.openai.com
without a key, the request simply fails at send time with a clear
401 from the server -- not a startup-time or provider-switch-time
error -- which is an acceptable diagnostic for a misconfiguration.

Tool-calling support and reliability vary a lot between local
models; not every model that claims function-calling actually
emits well-formed tool-call JSON under a multi-round tool loop like
this program's.  Since tools are load-bearing here (`create_file`,
`replace_string`, `mk`, ...), it is worth routing local models to
low-stakes, easily-verified tasks and having a stronger model (or
you) review anything they touch, rather than trusting them with the
same latitude as the default cloud providers.

### `provider` and `model` are independent knobs

This trips people up, so it is worth saying plainly: **switching
`provider` never touches `model`, and switching `model` never touches
`provider`.**  They are two unrelated string fields on the session;
claude9fs does not validate that a model name actually belongs to the
currently selected provider.  Concretely:

- After `echo openai > provider`, the session's `model` file still
  holds whatever it held before (e.g. an Anthropic model name like
  `claude-opus-4-8`).  The provider switch by itself does not fail --
  only the next `prompt` request does, since OpenAI's API has never
  heard of that model name.  You must also write the right `model`
  for the provider you just switched to; claudetalk's `/provider`
  command prints a reminder to do this.
- Conversely, changing `model` alone -- without touching `provider`
  -- is completely normal and the common case: it is how you move
  between models *within* one provider's namespace (e.g. from
  `claude-opus-4-8` to `claude-haiku-4-5-20251001`, or from `gpt-4o`
  to `gpt-4o-mini`), and it works exactly as you would expect. Model
  and provider only need to be changed together when you are moving
  to a *different* provider's model namespace.

The root `models` file (see above) lists model ids grouped by
provider name, which is where the two meet: use it to find a valid
model id for whichever provider you intend to end up on, then write
`model` (and `provider`, if you are also switching providers) to
match. claudetalk's `/models` command (see below) defaults to
showing just the current session's provider's models for exactly
this reason -- with both API keys configured, the unfiltered list is
two providers' worth of ids run together, and OpenAI's real `/models`
endpoint in particular returns far more than chat models (embeddings,
whisper, moderation, fine-tunes, ...), which buries the handful of
names you actually want among many you don't.  `/models all` (or
naming the other provider explicitly, `/models openai`) still shows
everything when you want it.

Request-shape quirks learned from an OpenAI-compatible endpoint are
reset when provider, model, or base URL changes.  Conversation history
uses a neutral internal form, so switching providers mid-session is
supported; provider-specific thinking blocks may not carry equivalent
meaning across that switch.

#### The `responses` provider (OpenAI Responses API)

OpenAI's newer reasoning models (observed live: `gpt-5.6-*`,
`gpt-6-astra`) refuse function tools on `/v1/chat/completions`
whenever reasoning is in effect, with an error like:

	Function tools with reasoning_effort are not supported for
	gpt-6-astra in /v1/chat/completions. To use function tools,
	use /v1/responses or set reasoning_effort to 'none'.

The server applies a default reasoning effort even when the request
carries none, so leaving the field out changes nothing; and some of
these models (gpt-6-astra) do not accept `none` at all -- only `low`
and `medium`.  On Chat Completions there is then no request that
satisfies the model, and since the tools are the whole point of this
program, claude9fs does what the server asks: it speaks the Responses
API.

The `responses` provider is that wire format.  It uses the same key
and the same model names as `openai`, keeps tools *and* reasoning
together (so `effort` works on these models instead of having to be
turned off), streams reasoning summaries between `[thinking]`
markers when the model provides them, and stores nothing server-side
(`store: false`; the whole conversation is replayed each round as
with the other providers).

You rarely need to select it by hand.  A session on `openai` that
receives the error above **moves itself to `responses` and retries
within the same prompt**, with a note on claude9fs's stderr; the
session's `provider` file reads `responses` from then on and `ctl`
shows it.  A `baseurl` override ending in `/chat/completions` is
rewritten to the sibling `/responses` endpoint as part of the move;
any other override is left alone, the switch is refused, and the
server's error is reported so you can set `baseurl` and `provider`
yourself.  The switch is one-way: nothing moves a session back to
Chat Completions, because the model that forced the move would just
force it again.  To start there directly:

	echo responses > /mnt/claude/$n/provider
	echo gpt-6-astra > /mnt/claude/$n/model
	echo medium > /mnt/claude/$n/effort       # optional

The root `models` file lists these models once, under `openai:`;
`responses` has no model-list endpoint of its own, and claudetalk's
`/models` on a `responses` session shows the `openai` section for
that reason.  Compatible servers that implement only
the core of the Responses API are handled the same way as Chat
Completions quirks: if the server rejects `include`/`store`,
`reasoning.summary`, or replayed reasoning items, the offending part
is dropped and the request retried, and the learned shape sticks
until provider, model, or base URL changes.

### Anthropic Advisor

Anthropic sessions can enable the beta server-side Advisor tool through
the `advisor` file. It is disabled by default. Configure it while using the Anthropic
provider; OpenAI requests do not include it:

	echo 'claude-opus-4-8 max_uses=2 max_tokens=4096 cache=5m' > advisor
	echo off > advisor

The first word is the advisor model. Optional settings are `max_uses=N`,
`max_tokens=N` (minimum 1024), and `cache=5m|1h`. Anthropic runs the
advisor inference on its server, supplies it with the full transcript,
and returns control to the executor in the same Messages API turn.
claude9fs preserves plaintext and encrypted advisor result blocks and
automatically resumes `pause_turn` responses. Advisor calls are not
claude9fs sub-agent sessions: they have no filesystem tools, independent
lifecycle, or graph node.

claudetalk exposes the same setting as `/advisor`. Advisor tokens are
reported by Anthropic separately in `usage.iterations`; the current
`usage` file continues to show the executor's top-level totals only.

### Prompt Gate

A local inference server (llama.cpp, for one) typically runs one
large model at a time, and two sessions prompting it concurrently
thrash or fail.  claude9fs cannot recognize such a server from its
`baseurl`, so the protection is opt-in per session: write `gate on`
to `ctl` (or `gate on` in the `new` spec).  A gated session takes a
lock keyed by the exact `baseurl` string for the whole of a prompt
(all its rounds), so a second gated prompt to the same `baseurl`
waits for the first.  A queued session shows `busy 1`.  `ctl` reports
`gate 0` or `gate 1` as its last line.  Sessions that are not gated,
or that have no `baseurl` override, are unaffected.

	echo 'gate on' > /mnt/claudesub/local-1/ctl
	echo 'gate off' > /mnt/claudesub/local-1/ctl

The key is the literal string: `http://x/v1` and `http://x/v1/` are
different gates.  Waiters are served in no guaranteed order, which
is not necessarily FIFO.  A queued prompt still occupies its caller's
write until it runs or is cancelled (see Cancelling a Prompt).

Known limitations:

- The gate only serializes gated sessions.  It cannot know that a
  server is single-model, so every session that talks to it must
  be gated; one ungated session bypasses it.
- The key is the exact `baseurl` string, not the host.  Two spellings
  of the same server are two gates, and nothing normalizes them.
- It has had one live test: two gated sessions on the same baseurl,
  prompted in parallel, ran strictly one after the other.  Busy state
  while queued was not observed during that run.
- A queued prompt can be cancelled: interrupting its write, `cancel`,
  or `hangup` wakes it, and it fails with `prompt cancelled while
  queued` without ever starting a model run.  The gate is a flag and
  a `Rendez`, not a bare lock, precisely so that a waiter can be
  woken.  None of these paths has been exercised against a live
  server.  (Hard to test from a tool loop: a sub-agent cannot reach
  its own server's files, and a cancel or hangup issued alongside the
  prompts races the prompts and usually lands first.  Do it from a
  shell while a queued prompt is waiting.)
- There is no timeout and no queue limit: a queued prompt waits for
  as long as the prompt ahead of it runs, unless cancelled.
- The gate is held across all auto-continue rounds of a prompt, and
  it is chosen when the prompt starts: `gate on|off` written to ctl
  takes effect from the next prompt, not for one already queued.
- It affects only claude9fs prompts.  Anything else using the same
  server is not covered.

### Tool Use

When you write to `prompt`, claude9fs runs the full tool loop:
Claude has access to file tools (`create_file`, `replace_string`,
`batch_replace`, `read_file`, `list_directory`, `search_files`, `delete_file`) and a few utility
tools (`read_man_page`, `mk`, `web_search`, `web_fetch`) which
are executed automatically as part of the round, with results
sent back to Claude until it produces a final response.

Each API request in that loop is one *round*; a round in which
the model calls tools is followed by another carrying the
results.  The loop stops after `maxrounds` rounds (default 20)
even if the model still wants tools, so a runaway loop costs a
bounded number of requests.  The conversation is left
well-formed when that happens -- every `tool_use` answered,
ending on a tool-results turn -- and the `usage` file shows
`stop_reason tool_use` while `error` says `tool loop limit
reached (N rounds)`.  Writing another prompt (even just
`Continue.`) resumes the work; auto-continue (below) does this
for you.  For a task known to need many tool calls -- reading
several files, editing, building, fixing, rebuilding -- raise
the cap up front instead:

	echo maxrounds 60 > /mnt/claude/$n/ctl    # this session
	echo maxrounds > /mnt/claude/$n/ctl       # back to the default
	claude9fs -r 60 ...                       # default for every session

The current value is shown in `ctl` output as `maxrounds N`.
A change applies from the next prompt; a round already in
flight keeps the cap it started with.

`web_search` and `web_fetch` are the only tools that reach
outside the local machine on the model's own initiative (as
opposed to the fixed API endpoint claude9fs always talks to).
`web_search` fetches a single, hardcoded search engine URL
(DuckDuckGo's no-JS HTML endpoint) through webfs, with the
model's query as the `q=` parameter, and returns a plain list
of result titles and URLs.  Because search result pages are
scraped (there is no free, keyless search API to call instead)
rather than parsed against a documented format, treat results
as a best-effort pointer to further reading, not a definitive
answer: a request that returns nothing usefully parseable falls
back to a truncated, tag-stripped dump of the raw page text,
tagged with a `warning:` prefix, so a change in the search
engine's page layout degrades to noise instead of silent
failure.

`web_fetch` retrieves the text content (tags, scripts, and
styles stripped) of one URL -- but only a URL that was itself
returned by a `web_search` call earlier in the same session,
copied exactly.  This is the "click a search result" pattern
some other agentic tools use (e.g. the old ChatGPT browsing
plugin's `search()`/`click(id)`), rather than a raw
`fetch_url(url)` primitive.  Fetching a URL the model invents,
or one it read out of a file instead of a search result, is
rejected rather than attempted.  The remembered URLs are
cleared with conversation history.

webfs follows HTTP redirects internally.  claude9fs checks the
final parsed URL and rejects the content unless it exactly
matches the searched URL, so redirected content never enters
the model.  That check necessarily happens after webfs has
followed the redirect, however: a hostile searched site can
still make an outbound connection to its redirect target.
The search allowlist is therefore a strong content-provenance
check, not a complete SSRF or network-destination boundary;
restrict the process namespace and network environment when
that distinction matters.  Large pages are truncated, and the
risk noted above (a fetched page's own content is untrusted
input, like any other tool result) applies to whatever text
comes back.

The `replace_string` tool does content-addressed editing: it
takes an absolute `path`, an `old_str` to find and a `new_str` to
replace it with.  The old string must match exactly once in the
file, or the tool returns an error and changes nothing; with
`replace_all` set it replaces every occurrence instead.  This is
the same approach used by Claude Code's str_replace_editor -- the
interface models are trained on -- and is safer than
line-number-based editing, which can silently corrupt files when
line numbers are stale or wrong.  `batch_replace` takes an array
of the same edits (up to 32 edits, 16 files, 1 MiB) and applies
them in order, all or nothing.  Both are one engine
(`editapply` in `claude.c`).

Most of the cost of an edit is the rounds around it -- re-reading
the file to check the result, retrying after a miss -- so the
results are designed to make those unnecessary:

- Success reports the line number and a few numbered lines of
  context around the change (the middle of a long change is
  elided).
- When `old_str` is not found, the error shows the file's actual
  text where it nearly matched: the same text with different
  spacing (tabs vs spaces is the usual culprit), or the text that
  follows `old_str`'s first line.  The retry can copy it exactly.
- When `old_str` matches several times, the error lists the lines.

The edit tools refuse a file containing a NUL byte: earlier
versions treated file contents as a C string and silently dropped
everything after the first NUL when writing back.  An edit that
leaves a file's contents unchanged does not rewrite it.

The replacement is written completely to an exclusively-created
temporary sibling before the original is removed, and its mode and
group are preserved where the file server permits.  `create_file`
now does the same when it overwrites a non-empty regular file;
empty files, and synthetic files (acme windows, claude9fs's own
`prompt` and `ctl`, devices) whose server refuses the temporary
sibling, are still written in place.

This is not a cross-process atomic compare-and-swap.  An editor,
another session, or another process can still change the file between
the initial read and the final remove-and-rename.  Same-path tool calls
within one model turn are serialized, but external writers are not.
Keep edited trees under version control and avoid concurrent edits to
the same file.

The model-facing `read_file` result is capped at 256 KiB and reports
when the cap is reached.  Directories are rejected in favor of
`list_directory`.  With the optional `offset` and/or `limit`
arguments it returns just those lines, each prefixed with its line
number and a tab, followed by a `[lines A-B of N]` footer; without
them it returns the file verbatim, as before.  Reading one region of
a large source file instead of all of it is the single biggest
saving available to a model, because whatever it reads stays in the
conversation and is resent on every later round.  The cap bounds memory and history growth, but it
cannot prevent an arbitrary special file from blocking before it
produces data.

### How a Prompt Ended: `stop_reason`

The `usage` file's `stop_reason` line says why the last prompt
stopped, using Anthropic's names for every provider:

	end_turn    the model finished on its own
	max_tokens  output cut off at the per-round `tokens` cap
	tool_use    still calling tools when the `maxrounds` cap hit
	            (`error` reads `tool loop limit reached`)
	pause_turn  Anthropic advisor pause at the round cap
	            (`error` reads `tool/advisor loop limit reached`)
	cancelled   the prompt was stopped on request (`error` reads
	            `prompt cancelled`; see Cancelling a Prompt)
	error       the round failed outright: exhausted credit,
	            rate limit, context overflow, dropped
	            connection, ...  The `error` file has the text.
	none        no prompt has run since the session was
	            created or cleared

With autocontinue the value is the final round's; earlier
truncations that were continued past are not recorded.  A failed
prompt reports `error` rather than a stale value from an earlier
round of the same prompt.

claudetalk prints a `stop:` line after every prompt, with a
short explanation for the values above that mean something ran
out, followed by the `error` file's text when there is any --
including for prompts that hit the round cap, which succeed as
writes and so used to pass without comment.

### Cancelling a Prompt

A prompt that is running -- or queued behind the Prompt Gate -- can
be stopped without destroying the session.  There are three ways,
and they all end the same way:

- **Interrupt the write to `prompt`.**  This is the ordinary Plan 9
  way: DEL in a terminal, killing the `cat` that is writing, or any
  client aborting its write.  The kernel sends a `Tflush` for the
  write; claude9fs treats that as a request to stop the round.  It
  is the only method that needs no cooperation from the client, and
  it is what claudetalk's DEL relies on.
- **Write `cancel` to `ctl`.**  For a client that is not itself
  blocked in the write -- for example an editor with a Stop button,
  or a second window.  It is an error (`cancel: no prompt in
  flight`) if the session is idle.
- **Write `hangup` to `ctl`.**  Nobody can read the result of a
  session that is going away, so hangup now cancels its round too.

What a cancel does:

- The request being read from the provider is abandoned.  claude9fs
  closes the response, which makes webfs drop the connection; the
  provider stops generating.  A read blocked in webfs is interrupted
  immediately (`threadint`) rather than at the next chunk.
- A prompt still queued behind the gate is woken and never starts.
- No further tool call starts.  Any tool the model had already
  requested in that turn is answered with `not executed: prompt
  cancelled`, so every `tool_use` still has its `tool_result`.
- Auto-continue does not fire.
- The writer's own write fails with the error `prompt cancelled`
  (and a queued one with `prompt cancelled while queued`).  `error`
  reads the same, and `usage` reports `stop_reason cancelled`.
- The session stays up.  The conversation is well-formed and
  resumable: the cancelled round appended nothing, so history ends
  on the turn that started it, or on the last tool results.  Write
  another prompt to carry on; a fresh prompt clears the cancel.
- Text produced by *earlier rounds of that prompt* is kept and
  readable from `prompt`.  The round that was cut off is not: its
  text was streamed to `stream` readers as it arrived and is not
  kept, so the next prompt does not show the model what it had
  half-said.

Limitations, stated plainly:

- **Cost.**  Providers do not report usage for a round that is cut
  off, so `usage` and claudetalk's cost lines undercount a
  cancelled prompt.  Stopping generation early still saves money;
  the provider bills for what it generated before it noticed the
  disconnect.  Verify against your provider's usage page if it
  matters.
- **The connection drops lazily.**  webfs notices a closed response
  when the next chunk arrives from the provider, not before.
  Streams normally send often enough that this is a moment.  A
  server that is silent for a long time -- llama.cpp evaluating a
  very large prompt before its first token -- keeps working until it
  has something to send.  claude9fs has already returned by then;
  only the server's own work continues.
- **Tools already running are not interrupted, in general.**  A
  turn's tool calls run on the session's worker thread when there is
  one call, and that thread is interrupted, so a sub-agent's prompt
  (itself a write to another session's `prompt`) is flushed and
  cancelled in turn.  When there are several calls in one turn they
  run on their own threads, which are not interrupted, and a `mk`
  or `man` child process is not killed: the round stops after the
  call finishes, and a long build is left to finish or be killed by
  hand (`echo kill > /proc/N/note`).
- **A cancel at the very start can be missed.**  A flush that
  arrives between the write being dispatched and claude9fs
  registering it finds nothing to cancel, and the flush waits for
  the round to finish, as it did before cancelling existed.  The
  window is a few microseconds.
- **`cancel` takes effect at the next checkpoint** (each line of the
  stream, each round, each tool) if the interrupt arrives while the
  worker is not blocked.  It is prompt in practice, but it is not a
  hard real-time stop.
- **A server that predates this feature ignores all of the above.**
  Its flush waits for the round to finish.  Restart claude9fs after
  `mk install` (`rm /srv/claude /srv/claudesub`, then run
  claudetalk).
- **Not covered by the automated tests:** the 9P paths (flush,
  `ctl`, hangup, the gate wake) and the `threadint` interrupt
  itself, because they need a running server and a live or fake
  provider.  `mk tests` covers the library half: every stream
  reader, `sendonce`, `claudeconverse` and tool execution each
  refuse to proceed once the flag is set, without any network.

### Streaming

The `stream` file emits text deltas incrementally as the model
generates them.  A reader opened against an idle session blocks
until the next round starts; once the round finishes, the reader
hits EOF.

To see the last round's text after the fact, read `prompt`
instead.

### Request Log

To check what a setting actually puts on the wire -- whether
`effort low` really sends `"reasoning_effort":"low"`, what a quirk
retry changed -- turn on the request log and read `requests` after
a prompt:

	echo reqlog on > /mnt/claude/$n/ctl
	echo 'hi' > /mnt/claude/$n/prompt
	cat /mnt/claude/$n/requests

Each request the prompt sent appears as a header line followed by
the JSON body, byte for byte the string that was POSTed (it is
recorded at the one place the body is serialized, after `stream` is
set):

	--- request 1: openai POST http://host:9931/v1/chat/completions (20311 bytes)
	{"model":"...","max_completion_tokens":32768,...,"reasoning_effort":"low",...}

A failed attempt adds `--- retry after: <error>` before the request
that a quirk changed, or `--- error: <error>` when the prompt gave
up.  So the effort retry ladder, for example, reads as the rejected
body, the server's complaint, and the retried body in order.

Details:

- Off by default; `reqlog on|off` in `ctl`, or `reqlog on` in a `new`
  spec.  `ctl` shows `reqlog 0|1`.
- The file holds the last *finished* prompt (every round and retry
  of it, auto-continue rounds included).  Like `usage`, it is
  published when the prompt ends, so during a prompt it still shows
  the previous one.  `clear` empties it; a prompt sent with logging
  off leaves the previous log in place.
- Headers are not recorded, so the API key never appears.  The
  bodies do contain the full conversation, system prompt, and tool
  results, so treat the file like the conversation itself.
- Bounded at 4 MiB per prompt.  A long tool loop resends the whole
  history every round, so past the cap older requests are dropped
  (a `--- earlier requests dropped` line says so); the newest
  request is always kept whole.

### Output Tokens: the Guillotine

The `tokens` file sets the `max_tokens` parameter sent with
every API request.  It is a hard decode cap, not a hint: the
model stops generating the instant it reaches the limit --
mid-sentence, mid-word, mid tool call -- and the response
comes back with `stop_reason max_tokens` (visible in the
`usage` file).  The model does not pace itself against the
limit.  Think guillotine, not word count.

Three things follow from where the cap is applied:

- **It is per round, not per prompt.**  One prompt can run up
  to `maxrounds` tool-use rounds (default 20; see Tool Use),
  and each round gets a fresh `max_tokens` budget.  `tokens` bounds the worst-case output
  (and output cost) of each round, not of the whole exchange.

- **It does not limit input.**  Conversation history, system
  prompt, skills, and tool results are input tokens and are
  unaffected.  `tokens` is purely an output throttle.

- **Thinking spends from the same budget.**  In budget mode
  (next section) thinking tokens are output tokens under the
  same cap, which is why the budget must be smaller than
  `tokens`: whatever thinking uses is unavailable to the
  visible answer.

If the guillotine falls mid tool call, the truncated
`tool_use` block would normally wedge the conversation: the
API refuses any follow-up message that does not answer it.
claude9fs answers such orphaned tool calls automatically with
a `not executed: response truncated` result, so the
conversation stays well-formed and a follow-up -- yours, or
auto-continue's -- lets the model reissue the tool call
intact.

### Extended Thinking

Some models (e.g. the fable/opus families) support extended
thinking: the model reasons in a separate "thinking" block
before its visible answer.  There are two API shapes,
depending on the model family, and the session's `thinking`
file accepts both:

	# Budget mode (opus/sonnet/haiku families):
	#   thinking: {type: "enabled", budget_tokens: n}
	echo 4096 > /mnt/claude/$n/thinking      # enable, 4096-token budget

	# Adaptive mode (fable family):
	#   thinking: {type: "adaptive"}, output_config: {effort: "..."}
	echo adaptive > /mnt/claude/$n/thinking        # adaptive, default effort
	echo 'adaptive high' > /mnt/claude/$n/thinking # adaptive, high effort

	# Either mode:
	echo 0 > /mnt/claude/$n/thinking         # disable (or 'off')

The two modes are not interchangeable: fable-family models
reject `thinking.type=enabled` ("use thinking.type.adaptive
and output_config.effort"), and older models do not understand
`adaptive`.  If you set the wrong mode for a model, the round
fails cleanly and the API's explanation appears in the
session's `error` file; fix the setting (or write `0`) and
resend.  Switching models mid-session does not adjust the
thinking setting automatically.

The separate `effort` file provides a convenient provider-neutral
reasoning-effort control:

	echo low > /mnt/claude/$n/effort
	cat /mnt/claude/$n/effort
	echo default > /mnt/claude/$n/effort

It accepts `default`, `none`, `low`, `medium`, `high`, or `xhigh`
(surrounding blanks are ignored; anything else is refused).
Reading it returns the current value, `default` when none is set.
`default` (also writable as `-`) clears the explicit value, and
then no effort field is sent at all, so the provider's or server's
own default applies -- exactly as for a session that never set one.
For the `openai` provider an explicit value is sent as
`reasoning_effort`, and for `responses` as `reasoning.effort`,
independently of the `thinking` mode.  This is the knob for local
reasoning models served by llama.cpp, which honors the field:

	echo low > /mnt/claude/$n/effort       # requests carry "reasoning_effort":"low"
	echo default > /mnt/claude/$n/effort   # requests omit reasoning_effort again

To confirm what was sent, enable the request log (`echo reqlog on >
ctl`) and read the session's `requests` file after the prompt.

(or `/effort low` and `/effort default` in claudetalk, or an
`effort low` line in a `new` spec). For Anthropic it is sent
as `output_config.effort` only when `thinking` is adaptive.  Not
every model accepts every value (gpt-6-astra, for one, rejects
`none`); a rejected value fails the round cleanly with the
server's explanation in the `error` file. The older `adaptive <effort>` syntax on
the `thinking` file remains supported and updates this same
setting. Changing effort resets any request-shape workaround
learned for the previous value.

Model names must be non-empty and contain no whitespace.

In budget mode the API requires 1024 <= budget < max_tokens,
because thinking tokens spend from the same per-round output
budget as the visible answer (see the guillotine section
above).  claude9fs enforces this when you write the setting:
a budget below 1024 or at/above the session's `tokens` value
is rejected with an error, as is a later `tokens` write that
would sink below an active budget.  Nothing is silently
clamped; what you set is what is sent.

Thinking text streams to the `stream` file as it arrives,
bracketed by `[thinking]` and `[/thinking]` markers, so
interactive clients show progress instead of a long silent
gap.  How much appears between the markers depends on the
model: budget-mode models stream their (summarized) reasoning
as text, but some adaptive models return no reasoning text at
all -- only an opaque signature -- so the markers come back
empty even though thinking happened.  The spent tokens are
still visible in the `usage` file either way.

Thinking blocks are preserved verbatim (with their
signatures) when the turn continues with tool results, as the
API requires; they are not included in the text you read back
from `prompt`.

Note that enabling thinking increases output-token usage: the
thinking tokens are billed as output even though they are not
part of the visible reply.

### Auto-Continue

When Claude's response hits the `max_tokens` limit, the API
returns `stop_reason: max_tokens` and the output is truncated
mid-sentence.  Normally you would need to manually send a
follow-up message to get the rest.

The `autocontinue` ctl command automates this.  When enabled,
claude9fs checks the outcome after each response; if it is
`max_tokens`, the fs automatically appends a `"Continue."` user
message and sends another request, keeping the stream open so
the reader sees seamless text.  This repeats up to *n* times or
until the model stops on its own (e.g. `end_turn`).

Auto-continue also fires in one other case: when a single
prompt runs the tool loop all the way to its per-prompt round
cap (`maxrounds`, default 20; see "Tool Use") while the model
is still calling tools.  That conversation is left well-formed
and ends on a tool-results turn, so a `"Continue."` lets the
model pick up the work it had not finished, exactly as with a
`max_tokens` cut.  A genuine API error does *not* trigger a
continuation: resending a broken or context-exceeded
conversation would only repeat the failure, so the loop stops
and the error is reported in the `error` file instead.  One
capped loop is also excluded: if the cap fell on an Anthropic
advisor `pause_turn` round, the history ends on an assistant
turn that must be replayed unchanged, so no `"Continue."` is
possible; the error reads `tool/advisor loop limit reached`
to mark the difference.

Each continuation is a fresh `maxrounds` budget, so
`autocontinue 3` with the default cap allows up to 80 rounds
per prompt in total.  If you already know a task is long,
raising `maxrounds` is the cheaper knob: the model keeps its
train of thought instead of being interrupted with
`"Continue."` every 20 rounds.

This works even when the cut lands mid tool call: the orphaned
tool_use is answered with a `not executed` result (see the
guillotine section), so the continuation request is accepted
and the model simply reissues the tool call.

	echo autocontinue > /mnt/claude/$n/ctl     # enable, default 3 rounds
	echo autocontinue 5 > /mnt/claude/$n/ctl   # enable, up to 5 rounds
	echo noautocontinue > /mnt/claude/$n/ctl   # disable

The current setting is shown in `ctl` output as
`autocontinue N` (0 means disabled).

Because continuations fire within seconds of each truncation,
provider-side prompt caching can usually reuse the unchanged
conversation prefix.  Anthropic receives explicit cache-control
markers; OpenAI-compatible caching behavior is server-dependent.

Auto-continue is off by default.  Each continuation round
counts against the same usage totals shown in the `usage` file.

### Context Window and Compaction

The conversation grows monotonically: every prompt, every
assistant reply, and every tool round (the `tool_use` blocks
and their `tool_result` bodies) is kept and resent as input on
the next request.  Tool output dominates -- a single `mk` run
can carry up to 64 KiB, `read_file` up to 256 KiB, and directory
listings are stored verbatim -- so a long tool-using session
accumulates input fast.

This matters two ways:

- **Cost.**  Input tokens are billed every round.  Prompt
  caching (see Auto-Continue) makes resending an unchanged
  prefix cheap, but new tool results invalidate the tail of
  the cache, and a steadily growing history steadily raises
  the floor cost of every exchange.

- **The hard limit.**  The model's input context window is
  fixed by the provider and varies by model.  claude9fs does not
  set it and cannot raise it; `tokens` is an *output* cap and does not
  affect input (see the guillotine section).  When the history
  plus system prompt plus tool definitions exceed the window,
  the API rejects the request with "prompt is too long".  Once
  that happens the session is **wedged**: every resend is the
  same too-large request and fails identically.

The `compact` ctl command is the escape hatch, and the cheap
way to keep costs down before you hit the wall:

	echo compact > /mnt/claude/$n/ctl     # keep 4 most recent exchanges
	echo compact 8 > /mnt/claude/$n/ctl   # keep 8 most recent exchanges

Compaction drops whole *exchanges* from the front of the
history.  An exchange is one real user turn (a prompt, or an
auto-continue "Continue.") together with everything it
produced: the assistant's replies and all the tool rounds that
followed, up to the next real user turn.  Dropping on exchange
boundaries is what keeps the operation safe -- every `tool_use`
stays paired with its `tool_result`, and the surviving history
still begins on a user turn, both of which the API requires.
The most recent exchange is never dropped, so `compact` never
discards the conversation you are in the middle of.

Unlike `clear`, which throws away the entire conversation,
`compact` keeps recent context so the model can carry on.  When
a prompt fails with a context-window error, the error reported
in the `error` file says exactly this and names both `compact`
and `clear` as the remedies; compact and resend to continue
with recent context intact.

You can watch history grow in the `ctl` file:

	exchanges   number of real user turns (the unit compact drops)
	bytes       approximate input size sent on the next request
	            (message text plus raw tool_use/tool_result blocks)

Use these to decide when to compact and how many exchanges to
keep.  Note one limitation: because compaction keeps whole
exchanges, it cannot shrink a single exchange that is itself
larger than the window (for example one prompt that triggered
many rounds of large tool output).  In that case `clear` is
the only recovery for now.

### Session Graph

claude9fs tracks each session's name, model, and busy state
automatically, but it has no built-in notion of which session
spawned which -- sub-agent orchestration (see the sub-agent
skill) happens entirely through ordinary tool calls from one
session's model to another server's `clone` file, so claude9fs
cannot see the relationship on its own.  It can only record
what it is told:

	echo 'parent mysession' > /mnt/claudesub/dizzy-monkey/ctl

This labels session `dizzy-monkey` as spawned by `mysession`.
The label is just a string; claude9fs does not validate that
`mysession` actually exists (it may live on a different
claude9fs process, e.g. the main server relative to a
sub-agent server) or resolve it -- resolving names into a graph
is a client's job.

Two root-level files expose every live session's name, model,
busy flag, parent, and point-in-time idle age as one tab-separated
line each:

	name<TAB>model<TAB>busy<TAB>parent<TAB>idlesecs

`parent` is `-` when unset.  `idlesecs` is 0 while busy;
otherwise it is the number of seconds since the last busy
transition when the snapshot was generated.  The two files carry
the same snapshot and differ only in what happens once a reader has
drained it:

`graph` is an ordinary, always-terminating file: a read returns
the current snapshot, and once it is fully delivered the next
read returns EOF.  This is the file to read by hand or from a
script -- `cat`, an rc `$(...)`, or anything else that reads to
EOF gets exactly one snapshot and stops:

	cat /mnt/claude/graph        # prints the snapshot and returns

`graphlive` is a **long-poll** file, so a viewer never has to
poll on a timer.  The first read on a freshly opened fid returns
the current snapshot immediately.  Every later read on that
*same* fid blocks inside claude9fs until the session graph
actually changes -- a session created or destroyed, or a
busy/parent/model change -- and then returns the new snapshot.
This is the same technique the `stream` file already uses for
incremental reply text (see Streaming), just applied to a value
that always has *some* current content instead of one that
starts empty.  A read returning fewer bytes than requested is
not EOF; keep reading the same fid to drain the rest of the
current snapshot before it blocks waiting for the next change. A
blocked read can be cancelled with a Tflush (e.g. by
closing/interrupting the read), same as `stream`.

	fd = open("/mnt/claude/graphlive", OREAD)
	read(fd, buf, sizeof buf)   # returns immediately: current snapshot
	read(fd, buf, sizeof buf)   # blocks until something changes, then returns

The split matters because the long-poll behavior is a footgun
for the naive reader: a plain `cat /mnt/claude/graphlive` prints
the first snapshot and then *hangs* forever waiting for the next
change, and so does any read-to-EOF consumer (including an
agent's own file-reading tools).  Reach for `graph` unless you
are writing a live viewer that wants to block for updates.

`claudegraph`, built alongside claude9fs from this same source
tree, is a libdraw program that opens one `graphlive` fid per
mount point and forks a proc per source that sits in a blocking
read loop, redrawing whenever a read returns.  It draws a rotating
3D force-directed graph: sessions are spheres, parent-child links
are edges, busy sessions pulse amber, and long-idle sessions fade.
Drag rotates, the scroll wheel zooms, space toggles automatic
rotation, and `0` resets the view.  Hovering a sphere shows the
session name, model, state, and parent.  Button 3 over a sphere
offers `hangup`, which writes to that session's `ctl` file:

	claudegraph [-T reconnectms] [mtpt ...]

With no arguments it watches `/mnt/claude` and `/mnt/claudesub`.
There is no polling in steady state; `-T` only controls how
long a watcher waits before retrying if a source's claude9fs
disappears or has not started yet (default 2000ms).  Apart from
the explicit button-3 `hangup` action, watching is passive.  Quit
with `q` or Delete.

Current framing limitation: the server can deliver one snapshot
across several reads, but claudegraph presently treats each read as
a complete snapshot and uses a 64 KiB buffer.  Ordinary session sets
fit, but a larger snapshot can briefly make nodes disappear and
reappear.  Explicit snapshot framing remains planned.

#### Launching claudetalk with a live graph window

claudetalk already starts both claude9fs processes (main and
sub-agent) for you, so there is nothing extra to launch on the
server side.  To also get a live graph view, start claudegraph
in its own window, pointed at the same two mounts claudetalk
uses:

	claudetalk &
	window claudegraph

or, in acme, `New` a window and run `claudegraph` in it (acme's
win(1) plumbing runs commands started this way in their own
window automatically).  claudegraph does not need to run before
claudetalk, or vice versa: service mounts are picked up whenever
claudegraph next tries to open `/mnt/claude/graphlive` or
`/mnt/claudesub/graphlive`, and reconnects on its own (see `-T`
above) if a mount isn't there yet or goes away and comes back
(e.g. you restarted claudetalk).  If you only care about one of
the two servers, name it explicitly:

	claudegraph /mnt/claude

Because sub-agent sessions only get a `parent` edge when
something writes `parent <name>` to their `ctl` (see above),
sessions created directly through `claudetalk` (not via
sub-agent tool calls) show up in the graph as parentless nodes
-- that's expected, not a bug: claude9fs has no other way to
know a relationship exists.

### Skills

The `-K` flag points claude9fs at a directory of skill files.
At startup, every regular file in that directory is read and
its contents are appended to the system prompt under a
`Skills` heading.  Each file becomes a subsection named after
the file.  This lets you configure persistent instructions --
coding conventions, project context, persona tweaks -- without
editing C or passing a giant `-sysprompt` string.

Skills are loaded at startup and form a stable prefix suitable
for provider-side prompt caching.  Anthropic receives explicit
cache-control markers; OpenAI-compatible caching behavior depends
on the selected server.  Editing a skill file changes that prefix
on the next request of each session to which the reload applies.

#### Example: set up a skills directory

	mkdir $home/lib/claude-skills

	cat > $home/lib/claude-skills/plan9 <<'EOF'
	When writing Plan 9 C, follow the style of the existing
	codebase: tabs for indentation, no braces on single-statement
	blocks, K&R function definitions.
	EOF

	cat > $home/lib/claude-skills/project <<'EOF'
	The main project lives in /usr/dave/work/myproject.
	Always run mk after editing source to check for errors.
	EOF

Then start claude9fs with:

	claude9fs -K $home/lib/claude-skills

The model will see these instructions as part of its system
prompt in every session.  To pick up changes after editing a
skill file, write `reloadskills` to any session's `ctl` (or
`/reloadskills` in claudetalk) instead of restarting the
server: every live session's prompt is updated in place (so
even a conversation already in progress sees the change on its
next message), and new sessions pick it up too.  A session with
a prompt round in flight at the moment of the reload keeps its
old skills text until a later reload finds it idle.

#### What the model sees

The skills directory above produces a system prompt suffix
like:

	Skills
	------
	The following skill files were loaded at startup from /usr/dave/lib/claude-skills.
	Follow their instructions.

	### plan9
	When writing Plan 9 C, follow the style of the existing
	codebase: tabs for indentation, no braces on single-statement
	blocks, K&R function definitions.

	### project
	The main project lives in /usr/dave/work/myproject.
	Always run mk after editing source to check for errors.

Skills are appended after the base system prompt -- the
default, or a custom one if you've written to the session's
`system` file -- and stay appended even if you write to
`system` again later or skills are reloaded afterward; each
keeps the other intact.  Subdirectories are ignored; only
regular files are read.

## claudetalk - rc Shell Client

	claudetalk [-S box|dir] [-d] [-g] [-y] [-a session] [-M model] [-P provider]
	           [-t maxtokens] [-K skillsdir] [-n namepath] [-b baseurl]
	           [-w projectdir]

Flags:

	-a name   attach to an existing named session (skip server startup)
	-S box    run in a sandbox: a box file's name, or a directory (see Boxes);
	          not with -a, -d or -g
	-d        detach on exit: leave the session alive for later reattachment
	-g        open claudegraph in a new window
	-y        yolo: never ask before file changes (see Approvals and Undo)
	-M model  default model (passed through to claude9fs)
	-P name   default provider: anthropic, openai, or responses
	-t n      positive default max tokens (passed through to claude9fs)
	-K dir    skills directory (passed through to claude9fs)
	-n path   name-server path (passed through to claude9fs)
	-b url    set the session's endpoint override (baseurl) at startup;
	          applied only if the session does not already have one
	-w dir    project directory (default: the current directory; see
	          Approvals and Undo).  Does not restart the servers

When starting a new session without `-a`, supplying any server option
(`-M`, `-P`, `-t`, `-K`, or `-n`) replaces already-posted main and
sub-agent servers so the requested defaults actually take effect.
Existing sessions on those servers are consequently lost.  With no
server options, claudetalk continues to reuse posted servers.  Attach
mode never restarts them.

claudetalk is an rc script that bootstraps the claude9fs
environment (including a sub-agent server for sub-agent
support) and provides an interactive chat interface.  It
prints incremental text by reading the session's `stream`
file in the background while writing to `prompt`.

### Commands

	/sessions      list live sessions (current session marked with *)
	/models        list models for the current session's provider
	/models <p>    list models for provider <p> (anthropic or openai)
	/models all    list models for every provider with a key configured
	/model         show current model
	/model <name>  switch model
	/provider      show current provider
	/provider <p>  switch provider (anthropic, openai, or responses)
	/baseurl       show endpoint override
	/baseurl <url> set endpoint override; '-' clears it (the -b
	               startup flag does the same, once, if unset)
	/advisor       show Anthropic advisor setting
	/advisor off   disable it
	/advisor <model> [max_uses=N] [max_tokens=N] [cache=5m|1h]
	/tokens        show current max tokens
	/tokens <n>    set max tokens
	/thinking      show extended thinking setting
	/thinking <n>  budget mode, n tokens (opus etc.; 0 = off, min 1024)
	/thinking adaptive [effort]  adaptive mode (fable)
	/effort        show reasoning effort (default = no override)
	/effort <level> set none, low, medium, high, or xhigh (see the
	               effort file under Extended Thinking)
	/effort default clear the override; no effort field is sent
	/reqlog        show whether request logging is on
	/reqlog on|off record each prompt's request bodies (see Request Log)
	/requests      summarize the last prompt's requests: header lines,
	               retry/error notes, and the effort field each body carried
	/requests full print the whole log, JSON bodies included
	/clear         clear conversation
	/compact [n]   drop old exchanges, keeping the n most recent (default 4)
	/status        show session info
	/usage         show token usage
	/autocontinue [n]  enable auto-continue on max_tokens (default 3)
	/noautocontinue    disable auto-continue
	/maxrounds [n]     set the tool-loop round cap (default 20; no n = default)
	/changes [name]    list files changed, newest prompt first
	/undo [force] [name]  put back what the newest prompt changed
	/guard on|off      ask before risky file changes (default on)
	/yolo [off]        same as /guard off (/yolo off: /guard on)
	/reloadskills  re-read the skills directory (all live sessions)
	/graph         open claudegraph in a new window
	/detach        keep session alive on exit (can reattach later)
	DEL            cancel the running reply / discard typed input; it no
	               longer exits (see "DEL, /quit, and leaving")
	/help          show command list
	/quit          exit (so does ^D on an empty line)

Messages are entered as text and sent with `^D`.

### DEL, `/quit`, and leaving  (behavior change)

**DEL no longer ends the session.**  In earlier versions DEL hung
up the session and exited claudetalk, and it did not actually stop
the model: the reply kept running on the server with nobody
reading it.  DEL now does what an interrupt is supposed to do:

	when                          DEL does
	----------------------------  -----------------------------------
	a reply is running            cancels it; you get the prompt back,
	                              the session and conversation intact
	you are typing a message      discards what you typed and prompts
	                              again
	any other time (a /command)   interrupts the command; you get the
	                              prompt back

To leave, use **`/quit`** (or `/exit`), or **`^D` on an empty line**.
Neither changed.  Whether the session is destroyed on exit is still
controlled by `-d` and `/detach`, exactly as before.

After a cancelled reply claudetalk prints `[cancelled]`, the usage
for the part that ran (it undercounts; see Cancelling a Prompt), and
`stop: cancelled`.  The conversation is resumable: just type the next
message.  The text the model had produced in the round you cut off is
shown on screen but is not kept, so it will not see it next turn --
say so in your next message if it matters.

**A second DEL leaves.**  If you press DEL again before the turn is
over, claudetalk assumes the first one did not take and gives up the
old way: it prints `second interrupt: leaving`, hangs up the session
(unless detached) and exits.  This is the escape hatch for the one
case where cancelling cannot work -- a claude9fs that predates this
feature, whose write stays blocked until the model finishes.  You
will recognise that case by DEL doing nothing visible; press it
again to get out, then restart the servers so the new claude9fs is
used:

	rm /srv/claude /srv/claudesub
	claudetalk

The counter resets at the start of every turn, so a DEL at the input
prompt followed by another DEL at the next prompt does not leave; only
two in one turn do.

If you have muscle memory for DEL-to-quit, or scripts that send it,
adjust them: use `/quit`, or DEL twice.

Cancelling also works from outside claudetalk: `echo cancel >
/mnt/claude/$n/ctl` stops whatever session `$n` is running, and
interrupting any client's write to `prompt` does the same.  See
Cancelling a Prompt above for exactly what is and is not stopped.

### Resumable Sessions

Sessions live in claude9fs as numbered directories under the
mount point.  Normally, claudetalk sends `hangup` when you quit,
which destroys the session.  With detach mode, the session is
left alive so you can reattach from another window or later.

There are two ways to enter detach mode:

- Start with `-d`: `claudetalk -d`
- Toggle mid-session with the `/detach` command

Once detached, the session persists until you explicitly hang it
up (by reattaching without `-d` and quitting, or by writing
`hangup` to the session's ctl file directly).

#### Example: move a session between windows

	# Window 1: start a session, decide to keep it
	% claudetalk
	claude9 session 0 - claude-opus-4-8
	claude-opus-4-8/16384> What files are in /sys/src/cmd?
	^D
	...
	/detach
	session 0 will persist on exit (reattach with: claudetalk -a 0)
	/quit

	# Window 2: pick up where we left off
	% claudetalk -a 0
	claude9 session 0 - claude-opus-4-8
	claude-opus-4-8/16384> Now look at /sys/src/cmd/ls.c
	^D
	...

#### Example: list and manage sessions

	% claudetalk -d
	claude9 session 1 - claude-opus-4-8
	/sessions
	sessions:
	  0 claude-opus-4-8 (14 msgs)
	  1 claude-opus-4-8 (0 msgs) *

The `*` marks the session you are currently attached to.

### Scripting with the Filesystem

Because sessions are just directories in a 9P filesystem, you
can also drive them from rc without claudetalk:

	# Create a session
	n=`{cat /mnt/claude/clone}

	# ...or create a named, configured one in a single write
	echo 'name quick
	model claude-haiku-4-5-20251001
	maxrounds 10' > /mnt/claude/new
	n=quick

	# Send a message and read the reply
	echo 'hello' > /mnt/claude/$n/prompt
	cat /mnt/claude/$n/prompt

	# Check what sessions exist
	ls /mnt/claude

	# Destroy a session
	echo hangup > /mnt/claude/$n/ctl

## Source Files

	claude.c       conversation engine, tools, webfs transport, Anthropic provider
	openai.c       OpenAI Chat Completions-compatible provider
	responses.c    OpenAI Responses API provider
	guard.c        file-change policy, backups and undo
	claude.h       shared public data structures and declarations
	claudeimpl.h   internal provider/tool interfaces
	json.c/json.h  JSON parser, serializer, and types
	claude9fs.c    9P filesystem and session server
	claudetalk     rc interactive client and server bootstrap
	claudebox      rc wrapper that runs claudetalk in a mediator sandbox
	claudegraph.c  libdraw viewer for the live session graph
	tests.c        pure-logic and provider request/stream tests
	               (mk tests, then ./tests)
	tests-claudetalk.rc  claudetalk command-parsing tests
	               (rc tests-claudetalk.rc; needs no server)
	PROVIDERS.md   provider implementation notes and live-test history

## Dependencies

	9front
	webfs (for HTTP(S) API access)
	Anthropic and/or OpenAI API key
	libview at the path configured by the mkfile (for claudegraph)
	mediator, https://github.com/Leimy/mediator (optional; for claudebox
		and claudetalk -S)

## License

MIT License.  See the LICENSE file for details.
