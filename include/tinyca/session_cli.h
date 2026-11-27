// BSD 3-Clause License — see LICENSE at the repository root.
#pragma once

#include <string>
#include <vector>

#include "tinyca/appearance.h"
#include "tinyca/config.h"
#include "tinyca/logger.h"
#include "tinyca/message.h"
#include "tinyca/resume.h"

namespace tinyca
{

// Everything about deciding WHICH session a run belongs to, and reconciling
// what that session recorded with what this run is about to do (SPEC.md
// §12.2-§12.3). Separated from the CLI because it is a decision procedure with
// its own rules, not part of wiring the agent together: a reader asking "how
// does a session get picked" should not have to read ANSI painting to find out.
//
// These functions write to stderr/stdout and may ASK the user, so they belong
// to the interactive program rather than to session.h's pure name handling.

// TinyCA's own informational lines ("new session: ...", "restored 4 messages").
// On stderr, so a redirected stdout carrying the agent's answer does not carry
// the chatter with it.
void notice(const Appearance &style, const std::string &text);

// A plain yes/no question, for decisions that are not about a command. EOF
// counts as "no", which is what makes "ask" safe in an unattended run.
bool ask_yes_no(const std::string &question);

// Path helpers shared by the session logic and the CLI.
void mkdir_p(const std::string &path);
std::string absolute_or_same(const std::string &path);
bool file_exists(const std::string &path);

// Decides which transcript this run writes to, what the session is called, and
// whether it already existed. Returns false on an unusable name or a path that
// does not exist, both fatal.
bool resolve_session_file(Config &config, const Appearance &style, std::string &session_name, bool &continued_existing);

// Replays an existing session into `history` (unless --no-replay) after
// reconciling its stored system prompt and work_dir. Returns false when the
// user declines, in which case nothing was written and the caller must exit.
bool attach_to_session(const Config &config, const std::string &system_prompt, const std::string &work_dir_abs,
                       Logger &logger, std::vector<Message> &history);

// --list-sessions / --rename-to: both print and exit, so they are resolved
// before anything else starts. Returns the process exit code, or -1 when no
// maintenance command was asked for.
int run_maintenance_command(const Config &config, const Appearance &style);
void print_sessions(const std::string &sessions_dir, const std::string &current);

// What an earlier run of this session left behind, read from its transcript.
bool load_previous_run(const Config &config, bool continued_existing_session, ResumedSession &out, std::string &err);
std::vector<std::string> user_tasks_in(const std::vector<Message> &messages);
void restore_session_options(const ResumedSession &previous, const Appearance &style, bool &show_thinking);

} // namespace tinyca
