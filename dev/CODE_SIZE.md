# Where TinyCA's lines go

Measured on the working tree of 2026-11-25, after the structural pass described
at the end. Counts are **non-empty lines of `src/*.cpp` + `include/tinyca/*.h`**
— the code that becomes the binary:

| | non-empty | code | comment |
|---|---|---|---|
| `src/*.cpp` (21 files) | 5,620 | 4,686 | 934 |
| `include/tinyca/*.h` (23 files) | 1,463 | 839 | 624 |
| **total** | **7,083** | **5,525** | **1,558** |

Tests (4,009), the mock server (255) and the two vendored headers (29,479)
are not counted: none of them is TinyCA's own compiled code.

This file is in the development record rather than the project documentation
because every number in it is true of one commit and stale by the next. The
architecture it describes lives in `SPEC.md` §2–§3; this is only the question
"why is a project called tiny 5,500 lines?" answered with measurements.

**Correction to the previous version of this file** (written at commit
`2d575a4`): its totals were right — 6,964 non-empty, 5,510 code, 1,454 comment
— but two rows split them wrongly, reporting `src/*.cpp` as 4,399 code and the
headers as 1,111 code / 214 comment. Measured from the git objects, that commit
was `src` 4,735 code / 904 comment and headers 775 code / 550 comment. The
header figure was the one that mattered, because it understated how much of the
headers is explanation rather than declaration.

## By area

| Area | code | share | comment |
|---|---|---|---|
| Sessions and transcript | 891 | 16% | 329 |
| Protocols and wire codec | 711 | 13% | 231 |
| Safety: filter, executor, signals | 675 | 12% | 132 |
| Configuration | 633 | 11% | 160 |
| CLI and REPL wiring | 590 | 11% | 152 |
| Status bar and colour | 504 | 9% | 191 |
| Line editing | 504 | 9% | 109 |
| Agent loop | 498 | 9% | 148 |
| Skills | 282 | 5% | 74 |
| HTTP transport | 171 | 3% | 26 |
| String helpers | 66 | 1% | 6 |

**The agent is still the small part.** The loop that sends a request, parses one
action, runs it and feeds the result back is 9% of the project. The three
largest areas are all *operability*: remembering a session, speaking two wire
formats, and refusing to run the wrong command.

## By file, largest first

| File | code | comment | What it is |
|---|---|---|---|
| `src/main.cpp` | 590 | 152 | CLI wiring, the REPL loop, slash commands, terminal painting |
| `src/config.cpp` | 472 | 70 | INI + CLI parsing and validation, every key and flag as a table row |
| `src/agent.cpp` | 432 | 94 | The agent loop itself |
| `src/line_editor.cpp` | 406 | 48 | Key decoding, edit buffer, history, raw mode, redraw, TAB completion |
| `src/command_filter.cpp` | 290 | 47 | Whitelist/blacklist, quote-aware segmentation, metacharacter rule |
| `src/session_cli.cpp` | 274 | 102 | Which session a run belongs to, and reconciling what it recorded |
| `src/codec.cpp` | 256 | 62 | OpenAI request/response encoding, SSE folding, token usage |
| `src/skills.cpp` | 249 | 33 | Discovery, header parsing, the Tier 1 index |
| `src/status_bar.cpp` | 240 | 91 | Bottom bar: composition, width stages, scroll region |
| `src/executor.cpp` | 215 | 33 | `fork`/`execve`, timeout, output capture and caps |
| `src/resume.cpp` | 179 | 17 | Reading a transcript back into history and options |
| `src/session.cpp` | 174 | 43 | Session names, claiming, listing, renaming |
| `src/appearance.cpp` | 165 | 13 | `fg,bg,attr` → SGR, escape stripping |
| `src/logger.cpp` | 148 | 32 | Append-only JSONL transcript with two byte caps |
| `src/hermes_protocol.cpp` | 141 | 17 | Structured tool calls, plus the raw-text fallback |
| `src/http_transport.cpp` | 114 | 12 | POST and streaming POST over cpp-httplib |
| `src/think_filter.cpp` | 91 | 23 | `<think>` tags: extraction, and splitting a live stream |
| `src/fenced_protocol.cpp` | 72 | 35 | The default protocol: one ```bash block per turn |
| `src/control.cpp` | 67 | 5 | Signal thread, cancelling I/O and killing process groups |
| `src/ini_parser.cpp` | 56 | 4 | Sections, comments, trimming |
| `src/string_util.cpp` | 55 | 1 | split/trim/starts_with |
| `include/tinyca/*.h` (23 files) | 839 | 624 | Interfaces — 43% of those lines are the reasoning behind them |

## The 2026-11-25 structural pass

Four changes, each verified against the full suite and — for the CLI — against
15 recorded invocations of the previous binary, normalised for the session
timestamp and otherwise byte-identical.

**`main.cpp`: 1,022 → 590 code lines**, by moving two clusters that were never
CLI concerns:

- the `LineEditor` class (raw mode, redraw, TAB completion) joined the pure
  key decoding it belongs with, in `src/line_editor.cpp`;
- the session cluster (`resolve_session_file`, `attach_to_session`,
  `load_previous_run`, `restore_session_options`, `user_tasks_in`,
  `print_sessions`, `run_maintenance_command`, plus the `notice`/`ask_yes_no`
  and path helpers they share) became `src/session_cli.cpp`.

No line was deleted by either move. What changed is that "how does a session
get picked" is now answerable without reading ANSI painting.

**`config.cpp`: 528 → 472 code lines**, and one hazard removed. Adding a CLI
flag used to mean four edits that had to agree: a `long_opts` row, a
`has_`/value pair in `CliOverrides`, a `switch` case, and an apply site. There
is now one `kCliFlags` table carrying each flag's name, short letter, argument
and target member; `long_opts`, the short-option string, the parse and the
apply are all generated from it. Four flags stay explicit below the loop
because their effect is not a single assignment: `--config` (it decides which
file is read), `-p/--prompt` (it also forces oneshot mode), and the two
`--on-*-change` policies (their warning names the config value they fall back
to, which the generic message cannot do).

**`agent.cpp`: 524 → 432 code lines.** The `<think>`-tag handling — tag
extraction plus the stream splitter that holds back a partial tag across chunks
— moved to `src/think_filter.cpp`. `run_task` was left exactly as it is: its
182 lines are a sequence (budget → request → parse → guards → execute → label),
and splitting a sequence into six named pieces makes each piece shorter and the
whole harder to follow. The small overlap between the streaming and buffered
request paths folded into `Agent::request_failed`.

That fold changed one message for the better, which is worth naming because
nothing else in the pass changed behaviour: a **streamed** 4xx used to fall
through to "no content received from stream", and now reports
`HTTP 400: <body>` like the buffered path always did.

Net: 5,510 → 5,525 code lines. The pass was never about the count — it bought a
`main.cpp` that is 11% of the project instead of 19%, and a CLI where a new
flag is one row.

## What could actually shrink it

Honest list, with the cost of each:

- **Drop the hermes protocol** (141 + 17 lines, its share of `codec.cpp`, and
  the GBNF grammar file). Not the default, and a 1.5B model did worse with it.
  Keeping it is a bet on larger models being pointed at the same binary.
- **Drop the status bar and colour** (~700 lines with the headers). The honest
  biggest single cut, and exactly the part that made the last sessions' defects
  visible.
- **Drop named sessions, `--no-replay` or the reconciliation** (~890 lines with
  the transcript). Each removal makes a session harder to trust rather than the
  code easier to read.
- **Drop line editing** (~500 lines) and fall back to `getline`. Loses the
  arrow keys, the history and TAB completion; `readline` is not an approved
  dependency, so there is no cheaper way to keep them.

Nothing on that list is free, which is the point: the lines are not the agent
being big, they are the agent being **operable** — on one specific board,
against one specific class of weak model, without a dependency to hide behind.
