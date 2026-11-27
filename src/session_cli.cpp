// BSD 3-Clause License — see LICENSE at the repository root.
#include "tinyca/session_cli.h"

#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <iostream>

#include "tinyca/session.h"
#include "tinyca/string_util.h"

#include "json.hpp"

namespace tinyca
{

void mkdir_p(const std::string &path)
{
    if (path.empty() || path == "." || path == "/" || path == "./")
        return;
    size_t pos = path.find_last_of('/');
    if (pos != std::string::npos && pos > 0)
        mkdir_p(path.substr(0, pos));
    mkdir(path.c_str(), 0755); // ignore EEXIST and friends
}

// Absolute form of `path`, or `path` unchanged if it cannot be resolved (the
// directory may not exist yet). Used for the skills directory, which has to be
// absolute to be useful on the child's PATH: commands run with cwd = work_dir,
// so a relative "./skills" would resolve inside the work directory.
std::string absolute_or_same(const std::string &path)
{
    char buf[PATH_MAX];
    if (realpath(path.c_str(), buf) != nullptr)
        return std::string(buf);
    return path;
}

bool file_exists(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// TinyCA's own informational lines ("new session: ...", "restored 4 messages").
// Not warnings, not the model: their own style, on stderr, so piping the
// agent's answer somewhere does not carry the chatter with it.
void notice(const Appearance &style, const std::string &text)
{
    const char *reset = style.notice.empty() ? "" : "\x1b[0m";
    std::cerr << style.notice << text << reset << "\n";
}

// A plain yes/no question, for decisions that are not about a command.
bool ask_yes_no(const std::string &question)
{
    std::cout << "\n" << question << " [y/N] " << std::flush;
    std::string response;
    if (!std::getline(std::cin, response))
        return false;
    return !response.empty() && (response[0] == 'y' || response[0] == 'Y');
}

// Replays a recorded session into `history`, reconciling what has changed since
// it was written (SPEC.md §12.2). Returns false when the user declines, in
// which case nothing was written and the caller must exit.
//
// Reconciliation is transactional: every difference is decided BEFORE anything
// is recorded, so an attach declined at any point leaves the transcript
// byte-identical.
bool attach_to_session(const Config &config, const std::string &system_prompt, const std::string &work_dir_abs,
                       Logger &logger, std::vector<Message> &history)
{
    const bool replay = !config.cli_no_replay;
    ResumedSession session;
    std::string load_err;
    if (!load_session(config.agent_transcript_log_path, session, load_err))
    {
        std::cerr << "warning: --session: " << load_err << " -- starting a fresh session\n";
    }
    else
    {
        // Reconciliation is transactional: every difference is decided
        // BEFORE anything is written, so an attach the user declines at
        // any point leaves the transcript byte-identical. Two things can
        // differ, and both are asked about before either is recorded.

        // 1. The system prompt. It is regenerated every startup (skills
        // are scanned live), so a stored session may have run with a
        // different one. Adopting it silently would change the agent's
        // instructions behind the user's back; ignoring the difference
        // would replay history against a prompt that no longer describes
        // the available skills.
        // Only when the conversation is replayed: with --no-replay the stored
        // prompt is never sent again, so a difference changes nothing.
        const bool prompt_differs =
            replay && session.found_system_prompt && session.stored_system_prompt != system_prompt;
        bool adopt_prompt = false;
        if (prompt_differs)
        {
            // CLI first, then the config file, which defaults to "ask".
            // "ask" needs no isatty special case: with nobody to answer, the
            // question reads EOF, which counts as "no" and aborts -- the same
            // outcome the old TTY-dependent default produced, without the
            // default depending on how the run was invoked.
            std::string policy =
                config.cli_on_prompt_change.empty() ? config.agent_on_prompt_change : config.cli_on_prompt_change;

            std::cerr << "The system prompt has changed since this session was recorded: "
                      << describe_prompt_difference(session.stored_system_prompt, system_prompt) << "\n";
            if (policy == "ask")
            {
                std::cout << "Update the session to the new system prompt? The whole conversation is then\n"
                             "re-sent to the model on the next request, which reprocesses the full prompt\n"
                             "(minutes on slow hardware). Answering no quits and leaves the transcript\n"
                             "untouched.\n";
                policy = ask_yes_no("Update the system prompt and continue?") ? "update" : "quit";
            }
            if (policy == "quit")
            {
                std::cerr << "aborted: the transcript was not modified. Re-run with "
                             "--on-prompt-change update to adopt the new prompt.\n";
                return false;
            }
            adopt_prompt = true;
        }
        else if (!session.found_system_prompt)
        {
            std::cerr << "warning: --session: the transcript records no system prompt (older format?) -- "
                         "continuing with the current one\n";
        }

        // 2. The work directory. Continuing a session elsewhere is sometimes
        // exactly what you want, but doing it silently means every relative
        // path in its history ("sort.c", "./sort_test") now refers to
        // something else -- and the session's own record of where it belongs
        // changes with no entry saying so.
        //
        // Checked in BOTH modes, unlike the prompt: with --no-replay the
        // history is not sent to the model, but the transcript is still this
        // session's record, and moving it is still a move. Skipping the check
        // there is exactly how the old --session door moved a session that the
        // replaying door would have refused to move.
        const bool work_dir_differs = session.found_work_dir && session.stored_work_dir != work_dir_abs;
        bool adopt_work_dir = false;
        if (work_dir_differs)
        {
            std::string wd_policy =
                config.cli_on_work_dir_change.empty() ? config.agent_on_work_dir_change : config.cli_on_work_dir_change;

            std::cerr << "This session last ran with work_dir:\n  " << session.stored_work_dir
                      << "\nbut this run would use:\n  " << work_dir_abs << "\n";
            if (wd_policy == "ask")
            {
                std::cout << (replay ? "Continuing here is fine, but file paths in the restored history refer\n"
                                       "to the old directory. "
                                     : "Continuing here is fine, but this session's own record says it belongs\n"
                                       "in the old directory. ")
                          << "Answering no quits, so you can restart from there\n"
                             "or with agent.work_dir = "
                          << session.stored_work_dir << " (or --work-dir).\n";
                wd_policy =
                    ask_yes_no("Continue in the current directory and update the session?") ? "continue" : "quit";
            }
            if (wd_policy == "quit")
            {
                std::cerr << "aborted: the transcript was not modified. Re-run with "
                             "--on-work-dir-change continue to move the session here.\n";
                return false;
            }
            adopt_work_dir = true;
        }
        else if (!session.found_work_dir)
        {
            std::cerr << "warning: --session: the transcript records no work_dir (older format?) -- "
                         "continuing with "
                      << work_dir_abs << "\n";
        }

        // Both decisions are in and both were "proceed" -- commit them.
        // Recorded as new entries rather than by rewriting the file: the
        // transcript is append-only, and what it must describe is what was
        // actually sent and where it ran, from here on.
        if (adopt_prompt)
        {
            logger.transcript("system_prompt_update",
                              "{\"reason\":\"attached session adopted the current system prompt\",\"prompt\":" +
                                  nlohmann::json(system_prompt).dump() + "}");
            std::cerr << "system prompt updated; the next request re-sends the whole session\n";
        }
        if (adopt_work_dir)
        {
            logger.transcript("work_dir_update",
                              "{\"reason\":\"attached session moved to the current work directory\",\"work_dir\":" +
                                  nlohmann::json(work_dir_abs).dump() +
                                  ",\"previous\":" + nlohmann::json(session.stored_work_dir).dump() + "}");
            std::cerr << "work_dir updated to " << work_dir_abs << "\n";
        }

        // (b): with --no-replay the conversation is NOT restored, but the
        // work_dir decision above still applies and is still recorded. Before
        // this, the no-replay door moved a session's recorded directory by
        // simply logging a new session_start, with no question and no
        // work_dir_update -- a move that the replaying door would have refused.
        if (!replay)
        {
            std::cerr << "not replaying " << session.history.size() << " message(s): the model starts fresh\n";
            return true;
        }
        for (const auto &m : session.history)
            history.push_back(m);
        std::cerr << "restored " << session.history.size() << " message(s) from " << config.agent_transcript_log_path
                  << "\n";
    }
    return true;
}

// One session listing, used by --list-sessions and by the REPL's /sessions.
// `current` is marked with "*"; pass an empty string when there is no current
// session to mark (a session name is never empty, so nothing matches).
void print_sessions(const std::string &sessions_dir, const std::string &current)
{
    const std::vector<SessionInfo> sessions = list_sessions(sessions_dir);
    if (sessions.empty())
    {
        std::cout << "no sessions in " << sessions_dir << "\n";
        return;
    }
    std::cout << "sessions in " << sessions_dir << " (newest first):\n";
    for (const auto &info : sessions)
    {
        char when[32] = {0};
        const time_t t = static_cast<time_t>(info.mtime_unix);
        struct tm local;
        if (localtime_r(&t, &local) != nullptr)
            strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &local);
        std::cout << (info.name == current ? "* " : "  ") << info.name << "\n      " << when << "  " << info.tasks
                  << " task(s), " << info.entries << " entries, " << info.bytes << " bytes\n";
    }
}

// --list-sessions and --session <old> --rename-to <new> act on the session
// store and exit; neither needs a model, a work directory or a filter. Returns
// the process exit code, or -1 for "this run is not a maintenance command,
// carry on".
int run_maintenance_command(const Config &config, const Appearance &style)
{
    if (!config.cli_rename_to.empty())
    {
        if (config.cli_session_name.empty())
        {
            std::cerr << "fatal: --rename-to needs --session <name> to say which session to rename\n";
            return 1;
        }
        std::string rename_err;
        if (!rename_session(config.agent_sessions_dir, config.cli_session_name, config.cli_rename_to, rename_err))
        {
            std::cerr << "fatal: --rename-to: " << rename_err << "\n";
            return 1;
        }
        notice(style, "renamed session '" + config.cli_session_name + "' to '" + config.cli_rename_to + "'");
        return 0;
    }

    if (config.cli_list_sessions)
    {
        print_sessions(config.agent_sessions_dir, std::string());
        return 0;
    }

    return -1;
}

// Decides which transcript this run writes to, what the session is called, and
// whether it already existed. In precedence order:
//   --session <name|path>  that session: a bare name lives in sessions_dir,
//                          anything else is taken as a transcript path.
//                          Created if new, attached to if it exists.
//   an explicit agent.transcript_log_path
//   otherwise              a new session named YYYY-MM-DD_hh-mm-ss_<work dir>
// Every session therefore has a name, including the ones nobody named.
//
// There is deliberately ONE door. An earlier design had --session pick the log
// file and --resume replay the conversation, which meant two flags for one
// question and a --session that silently did not restore what its name
// promised. Attaching now replays by default; --no-replay is the exception.
//
// Returns false on an unusable name or a path that does not exist, both fatal.
bool resolve_session_file(Config &config, const Appearance &style, std::string &session_name, bool &continued_existing)
{
    continued_existing = false;
    if (!config.cli_session_name.empty())
    {
        const std::string &asked = config.cli_session_name;
        const bool is_name = valid_session_name(asked);

        if (is_name && session_exists(config.agent_sessions_dir, asked))
        {
            session_name = asked;
            config.agent_transcript_log_path = session_path(config.agent_sessions_dir, session_name);
            continued_existing = true;
        }
        else if (!is_name && file_exists(asked))
        {
            // A transcript path rather than a stored name: the session keeps
            // being written where it already lives, so one file stays the
            // complete record of it.
            session_name = asked;
            config.agent_transcript_log_path = asked;
            continued_existing = true;
        }
        else if (!is_name)
        {
            // Not a usable name, and not a readable file either. Carrying on
            // would start a session logging to a file named after the typo,
            // invisible to --list-sessions.
            std::cerr << "fatal: --session: '" << asked
                      << "' is neither a stored session name (letters, digits, '_', '-', '.' only) nor a readable "
                         "transcript file. Use --list-sessions to see what is there.\n";
            return false;
        }
        else
        {
            session_name = asked;
            config.agent_transcript_log_path = session_path(config.agent_sessions_dir, session_name);
        }

        if (!continued_existing)
            notice(style, "new session: " + session_name);
        else if (config.cli_no_replay)
            notice(style, "continuing session: " + session_name +
                              " (--no-replay: its transcript is appended to, but the model starts fresh)");
        else
            notice(style, "continuing session: " + session_name);
        return true;
    }
    if (!config.cli_transcript_path_explicit)
    {
        // Unnamed: name it after the moment and the work directory, keeping
        // the name unique -- two sessions started in the same second in the
        // same place must not share one transcript.
        session_name =
            unique_session_name(config.agent_sessions_dir, default_session_name(absolute_or_same(config.agent_work_dir),
                                                                                static_cast<long>(time(nullptr))));
        config.agent_transcript_log_path = session_path(config.agent_sessions_dir, session_name);
        notice(style, "new session: " + session_name);
    }
    return true;
}

// The lines a session had typed into it, for the REPL's up arrow. Only role
// "user" qualifies: tool output is role "tool", and the system prompt is not
// something anyone typed.
std::vector<std::string> user_tasks_in(const std::vector<Message> &messages)
{
    std::vector<std::string> tasks;
    for (size_t i = 0; i < messages.size(); ++i)
        if (messages[i].role == "user")
            tasks.push_back(messages[i].content);
    return tasks;
}

// What an earlier run of this session left behind, read from its transcript:
// the lines it typed and the options it changed. Loaded for BOTH ways of
// coming back to a session: with its conversation replayed, and with
// --no-replay, which keeps the transcript but starts the model fresh. The lines
// were typed into this session either way.
//
// Returns false when there is nothing to read: a brand-new session, or an
// unreadable transcript (reported in `err`, never fatal).
bool load_previous_run(const Config &config, bool continued_existing_session, ResumedSession &out, std::string &err)
{
    if (!continued_existing_session)
        return false;
    return load_session(config.agent_transcript_log_path, out, err);
}

// Re-applies the options that session recorded. Precedence is deliberate: a
// value changed inside the session wins over the config file, because it is
// the more recent and more specific statement of intent -- the config says how
// sessions START, the transcript says how THIS one was left. Reported on
// screen, so a setting that is not the configured one is never a surprise.
void restore_session_options(const ResumedSession &previous, const Appearance &style, bool &show_thinking)
{
    bool stored = show_thinking;
    std::string err;
    if (resumed_bool_option(previous, "agent.show_thinking", stored, err) && stored != show_thinking)
    {
        show_thinking = stored;
        notice(style, std::string("restored from this session: show_thinking = ") + (stored ? "on" : "off"));
    }
    if (!err.empty())
        std::cerr << "warning: " << err << " -- keeping show_thinking = " << (show_thinking ? "on" : "off") << "\n";

    // Forward compatibility: a transcript written by a later version can name
    // options this one does not know. Saying so beats ignoring it in silence.
    for (std::map<std::string, std::string>::const_iterator it = previous.options.begin(); it != previous.options.end();
         ++it)
        if (it->first != "agent.show_thinking")
            notice(style, "this session recorded an option this build does not know: " + it->first);
}

} // namespace tinyca
