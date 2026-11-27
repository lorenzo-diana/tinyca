// BSD 3-Clause License — see LICENSE at the repository root.
//
// CLI entry point: argument/config loading, system prompt + skills assembly,
// wiring every component together, and the interactive REPL (SPEC.md §12)
// with line editing (§12.1), colored output (§15) and a status bar (§15.1).
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>

#include "tinyca/agent.h"
#include "tinyca/appearance.h"
#include "tinyca/codec.h"
#include "tinyca/command_filter.h"
#include "tinyca/config.h"
#include "tinyca/control.h"
#include "tinyca/executor.h"
#include "tinyca/fenced_protocol.h"
#include "tinyca/hermes_protocol.h"
#include "tinyca/http_transport.h"
#include "tinyca/line_editor.h"
#include "tinyca/logger.h"
#include "tinyca/resume.h"
#include "tinyca/session.h"
#include "tinyca/session_cli.h"
#include "tinyca/skills.h"
#include "tinyca/status_bar.h"
#include "tinyca/string_util.h"

#include "json.hpp"

namespace
{

using namespace tinyca;

std::string read_file_or_empty(const std::string &path, bool &found)
{
    std::ifstream f(path);
    found = f.is_open();
    if (!found)
        return std::string();
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// ---- terminal output (SPEC.md §15) ----
//
// Styling itself lives in appearance.{h,cpp}; what belongs here is only how a
// line is painted: the style goes at the START of every line and is reset at
// the end, so a background fills each line of a block instead of stopping at
// the first newline, and never leaks into whatever is printed next.

// Paints one line. With a background, ESC[K clears to the end of the line
// first, so the band spans the terminal width rather than just the text.
// Whether the next byte written to stdout would land at column 0. Only the
// streamed channels can leave the cursor mid-line, and a console message that
// lands there continues the model's sentence -- so this is tracked rather than
// guessed, and `\n` is emitted only when it is actually needed.
bool g_at_line_start = true;

void print_styled_line(const std::string &style, bool has_background, const std::string &line)
{
    g_at_line_start = true;
    if (style.empty())
    {
        std::cout << line << "\n";
        return;
    }
    std::cout << style << line << (has_background ? "\x1b[K" : "") << "\x1b[0m\n";
}

// `prefix` is applied to EVERY line, not just the first: a block indented only
// on its opening line reads as a quote that lost its shape.
void print_styled_block(const std::string &style, bool has_background, const std::string &text,
                        const std::string &prefix = std::string())
{
    for (const auto &line : split(text, '\n'))
        print_styled_line(style, has_background, prefix + line);
}

// Shows a command awaiting approval as a block of its own: why it is being
// asked, then every line of the command, then the question.
//
// Nothing is elided. A script that runs to forty lines is shown in forty
// lines, because the decision being asked for is about the whole thing, and a
// half-shown script is how you approve something you did not read. It is
// printed from the parsed command rather than from whatever the live stream
// happened to show, so streaming cannot affect it.
bool confirm_command(const Appearance &style, const std::string &reason, const std::string &command)
{
    print_styled_line(style.confirm, style.confirm_has_background, "  command awaiting your approval -- " + reason);
    print_styled_block(style.confirm, style.confirm_has_background, command, "  ");
    std::cout << style.confirm << "  run it? [y/N]" << (style.confirm.empty() ? "" : "\x1b[0m") << " " << std::flush;

    std::string response;
    if (!std::getline(std::cin, response))
        return false;
    return !response.empty() && (response[0] == 'y' || response[0] == 'Y');
}

void print_help()
{
    std::cout << "tinyca [options] [task]\n"
                 "  -c, --config <file>     default ./config/tinyca.ini\n"
                 "  -p, --prompt <task>     run one task and exit (sets agent.mode = oneshot)\n"
                 "  -m, --model <id>        override llm.model_id\n"
                 "  -u, --url <base_url>    override llm.base_url\n"
                 "      --protocol <p>      fenced | hermes\n"
                 "      --no-confirm        confirm_mode = never\n"
                 "      --dry-run           parse and print actions, execute nothing\n"
                 "  -v, --verbose           log_level = debug\n"
                 "      --work-dir <path>   override agent.work_dir for this run\n"
                 "      --session <name|file>  the session this run belongs to: a stored name,\n"
                 "                          or a transcript path. Created if new; its conversation\n"
                 "                          is replayed when it exists\n"
                 "      --no-replay         with --session <existing>: append to its transcript\n"
                 "                          but start the model fresh (cheap on a small context)\n"
                 "      --on-prompt-change <p>  ask | update | quit -- what attaching to an\n"
                 "                          existing session does when its system prompt is not\n"
                 "                          the current one\n"
                 "                          (default: agent.on_prompt_change, itself ask)\n"
                 "      --on-work-dir-change <p>  ask | continue | quit -- same, when the\n"
                 "                          session recorded a different work_dir\n"
                 "                          (default: agent.on_work_dir_change, itself ask)\n"
                 "      --list-sessions     list stored sessions and exit\n"
                 "      --rename-to <name>  with --session <old>: rename it and exit\n"
                 "      --version, --help\n"
                 "\n"
                 "Interactive commands: /reset /skills /sessions /rename <name> /history\n"
                 "                      /toggle_show_thinking /help /quit\n"
                 "  show_skill: <name>    print a skill's source and add it to the conversation\n"
                 "                        (needs skills.tier2_enabled)\n"
                 "  TAB completes slash commands, skill names after show_skill:, and\n"
                 "  session names after /rename.\n"
                 "\n"
                 "Line editing: left/right move, Home/fn+left/Ctrl+A start, End/fn+right/\n"
                 "  Ctrl+E end, up/down walk history (including the session's earlier\n"
                 "  tasks), Delete/Backspace erase, Ctrl+W kills the word before the\n"
                 "  cursor, Ctrl+U/Ctrl+K kill to start/end, Ctrl+D quits on an empty line.\n";
}

// skills.skill_checks is a comma-separated set (SPEC.md §7.1).
bool check_enabled(const Config &config, const std::string &which)
{
    for (const auto &token : split_trimmed(config.skills_skill_checks, ','))
        if (token == which)
            return true;
    return false;
}

// Reads the system prompt file and appends the skills index to it
// (SPEC.md §7). Discovery, the startup screen and the Tier 1/Tier 2 text all
// happen here, in this order, because each step depends on the previous one:
// a skill rejected by the screen must not be advertised, and the Tier 2
// trigger is only announced when it will actually be honoured.
std::string build_system_prompt(const Config &config, SkillRegistry &skills)
{
    bool found = false;
    std::string prompt = read_file_or_empty(config.agent_system_prompt_file, found);
    if (!found)
        std::cerr << "warning: system_prompt_file not found: " << config.agent_system_prompt_file
                  << " (using empty system prompt)\n";

    std::vector<std::string> skill_warnings;
    skills.discover(config.skills_skills_dir, skill_warnings);
    for (const auto &w : skill_warnings)
        std::cerr << "warning: " << w << "\n";

    // (iii) filter_at_startup (SPEC.md §7.1): screen every discovered skill's
    // body and drop the ones that invoke a program the operator's filter
    // forbids. Done before the index is rendered, so a rejected skill is never
    // advertised, and before the real CommandFilter is built from the
    // survivors, so it is never auto-allowed either.
    if (check_enabled(config, "filter_at_startup"))
    {
        CommandFilter screening_filter(CommandFilter::mode_from_string(config.tools_command_filter_mode),
                                       split(config.tools_whitelist, ','), split(config.tools_blacklist, ','),
                                       config.tools_allow_metacharacters, skills.auto_allow_tokens());
        std::vector<std::string> rejections;
        skills.validate_bodies(screening_filter, rejections);
        for (const auto &r : rejections)
            std::cerr << "warning: skill excluded (not advertised, not auto-allowed) -- " << r << "\n";
    }

    if (config.skills_tier1_enabled)
        prompt += "\n" + skills.render_tier1(static_cast<size_t>(config.skills_max_tier1_skills),
                                             split_trimmed(config.skills_tier1_exclude, ','));
    // Telling a model about a capability that is switched off is how you get it
    // emitted and then ignored.
    if (config.skills_tier2_enabled && !skills.skills().empty())
        prompt += "\nTo read a skill's source before using it, reply with exactly:\nshow_skill: <name>\n";

    return prompt;
}

// Picks up skills that appeared while the agent was working -- add_skill
// writing one, or anything else creating a file in skills_dir (SPEC.md §7.1).
// Screens each new skill when filter_on_create is enabled, makes the survivors
// runnable immediately, and returns one note per change for the caller to
// append to history.
//
// The system prompt is deliberately NOT rebuilt: history is append-only and
// rewriting the prefix would invalidate llama-server's KV cache (minutes on
// this hardware). The Tier 1 index picks the skill up at the next start, since
// the prompt is generated from a live scan every time TinyCA starts.
// Cost: one opendir+stat pass over skills_dir after every batch of commands,
// next to a turn that costs seconds of inference. Cheap enough to prefer over
// tracking directory state, which would have to be invalidated correctly to be
// worth anything.
void register_new_skills(const Config &config, const Appearance &style, CommandFilter &filter,
                         std::vector<std::string> &known_names, std::vector<std::string> &notes)
{
    SkillRegistry rescanned;
    std::vector<std::string> rescan_warnings;
    rescanned.discover(config.skills_skills_dir, rescan_warnings);

    for (const auto &found : rescanned.skills())
    {
        bool already_known = false;
        for (const auto &name : known_names)
            if (name == found.name)
                already_known = true;
        if (already_known)
            continue;
        known_names.push_back(found.name);

        if (check_enabled(config, "filter_on_create"))
        {
            // Screened on a copy: validate_bodies drops what it rejects, and
            // the scan above is the only one needed -- re-reading the
            // directory per new skill bought nothing.
            SkillRegistry screened = rescanned;
            std::vector<std::string> rejections;
            screened.validate_bodies(filter, rejections);

            std::string reason;
            for (const auto &r : rejections)
                if (r.compare(0, found.name.size() + 2, found.name + ": ") == 0)
                    reason = r;
            if (!reason.empty())
            {
                // Deleted, not merely hidden: the file is executable and its
                // path would otherwise stay invocable by name.
                std::remove(found.path.c_str());
                std::cerr << "warning: refused new skill -- " << reason << "\n";
                notes.push_back("The skill '" + found.name +
                                "' was rejected and deleted: it runs a program the command filter forbids. "
                                "Write a skill that only uses allowed commands.");
                continue;
            }
        }

        for (const auto &token : SkillRegistry::invocation_tokens(found))
            filter.add_auto_allowed(token);
        notes.push_back("New skill available now: " + found.name + " -- " + found.description +
                        "\n  usage: " + found.usage);
        notice(style, "new skill registered: " + found.name);
    }
}

// Programs that must be confirmed before every run (SPEC.md §8.1), from the
// two places that ask for it: tools.confirm_commands, and -- when
// skills.skill_checks enables confirm_on_create -- the skill that creates
// skills, whose effect outlives the command that made it.
std::vector<std::string> confirm_required_tokens(const Config &config, const SkillRegistry &skills)
{
    std::vector<std::string> tokens = split_trimmed(config.tools_confirm_commands, ',');
    if (!check_enabled(config, "confirm_on_create"))
        return tokens;

    const std::vector<std::string> add_skill_tokens = skills.invocation_tokens_for(config.skills_add_skill_name);
    if (add_skill_tokens.empty())
        std::cerr << "warning: skills.skill_checks has confirm_on_create but no skill named '"
                  << config.skills_add_skill_name << "' was discovered\n";
    tokens.insert(tokens.end(), add_skill_tokens.begin(), add_skill_tokens.end());
    return tokens;
}

// SPEC.md §7's Tier 2, user-initiated (what §12.1's `show_skill:` TAB
// completion implies): print a skill's source and append it to history as a
// `user` message, so the next task is answered by a model that has the source
// in context. No LLM call, no execution -- this is a local lookup.
void handle_show_skill(const std::string &line, const Config &config, const SkillRegistry &skills,
                       std::vector<Message> &history)
{
    const std::string prefix = "show_skill:";
    std::string name = trim(line.substr(prefix.size()));
    if (!config.skills_tier2_enabled)
    {
        std::cout << "Tier 2 skills are disabled; set skills.tier2_enabled = true to use show_skill:\n";
        return;
    }
    if (name.empty())
    {
        std::cout << "usage: show_skill: <name>\n";
        return;
    }
    std::string body;
    if (!skills.load_tier2(name, body))
    {
        std::cout << "no skill named '" << name << "'. Available:";
        for (const auto &s : skills.skills())
            std::cout << " " << s.name;
        std::cout << "\n";
        return;
    }
    std::cout << body << "\n";
    Message m;
    m.role = "user";
    m.content = "Source of skill '" + name + "':\n" + body;
    history.push_back(m);
    std::cout << "(added to the conversation history)\n";
}

// Handles one REPL slash command. Returns false if the REPL should exit.
// The name the SERVER reported for the model that answered, or empty if none
// of the replies carried one. Searched backwards because the latest reply is
// the authority: a server restarted mid-session can be serving something else.
std::string last_served_model(const std::vector<Message> &history)
{
    for (size_t i = history.size(); i-- > 0;)
        if (!history[i].served_model.empty())
            return history[i].served_model;
    return std::string();
}

// Tells the status bar what the conversation now occupies. The server's own
// count for the last turn is preferred; TinyCA's estimate stands in when the
// server reports none, flagged as an estimate rather than passed off as
// measured (a wrong number here reads exactly like a right one).
// `carried_over` is the traffic of turns that are NOT in `history`: with
// --no-replay the conversation is not restored, but the session's totals are
// still the session's. With a replay it is zero, because `history` already
// holds those turns and counting them twice would double the totals.
void report_tokens(StatusBar &bar, const Config &config, const std::vector<Message> &history,
                   const TokenTotals &carried_over)
{
    const TokenTotals live = token_totals(history);
    const long sent = carried_over.sent + live.sent;
    const long received = carried_over.received + live.received;
    // -1, not 0, until something has actually been measured: a reported zero
    // would look like a conversation that cost nothing.
    bar.set_traffic(sent > 0 ? sent : -1, received > 0 ? received : -1);

    for (size_t i = history.size(); i-- > 0;)
    {
        const Message &m = history[i];
        if (m.role != "assistant")
            continue;
        if (m.prompt_tokens >= 0 || m.completion_tokens >= 0)
        {
            const int used =
                (m.prompt_tokens < 0 ? 0 : m.prompt_tokens) + (m.completion_tokens < 0 ? 0 : m.completion_tokens);
            bar.set_tokens(used, false, config.llm_context_tokens);
            return;
        }
        break; // only the latest turn is asked; older ones describe older states
    }
    bar.set_tokens(static_cast<int>(estimate_context_tokens(history)), true, config.llm_context_tokens);
}

bool handle_slash_command(const std::string &cmd, std::vector<Message> &history, const Message &system_message,
                          const SkillRegistry &skills, bool &show_thinking, const Config &config,
                          std::string &session_name, Logger &logger)
{
    if (cmd == "/quit")
        return false;
    if (cmd == "/reset")
    {
        history.clear();
        history.push_back(system_message);
        std::cout << "history reset.\n";
    }
    else if (cmd == "/skills")
    {
        for (const auto &s : skills.skills())
            std::cout << "- " << s.name << ": " << s.description << "\n  usage: " << s.usage << "\n";
    }
    else if (cmd == "/history")
    {
        for (const auto &m : history)
            std::cout << "[" << m.role << "] " << m.content << "\n";
    }
    else if (cmd == "/toggle_show_thinking")
    {
        show_thinking = !show_thinking;
        std::cout << "show_thinking: " << (show_thinking ? "on" : "off") << "\n";
        // Recorded so the choice survives the session being reopened: an
        // operator who turned reasoning on did so for this session, and having
        // to redo it on every restart is what made the toggle feel temporary.
        logger.transcript("option_change", "{\"key\":\"agent.show_thinking\",\"value\":" +
                                               std::string(show_thinking ? "\"true\"" : "\"false\"") + "}");
    }
    else if (cmd == "/sessions")
    {
        const std::vector<SessionInfo> sessions = list_sessions(config.agent_sessions_dir);
        if (sessions.empty())
            std::cout << "no sessions in " << config.agent_sessions_dir << "\n";
        for (const auto &info : sessions)
            std::cout << (info.name == session_name ? "* " : "  ") << info.name << "  (" << info.tasks << " task(s), "
                      << info.bytes << " bytes)\n";
    }
    else if (starts_with(cmd, "/rename"))
    {
        // Renames the session being written right now: move the file, point
        // the logger at it, and record the move in the file itself so the
        // transcript still explains its own history (append-only, like
        // system_prompt_update and work_dir_update).
        const std::string new_name = trim(cmd.substr(std::string("/rename").size()));
        if (session_name.empty())
        {
            std::cout << "this run has no named session (agent.transcript_log_path was set explicitly)\n";
        }
        else if (new_name.empty())
        {
            std::cout << "usage: /rename <new-name>   (current: " << session_name << ")\n";
        }
        else
        {
            std::string rename_err;
            if (!rename_session(config.agent_sessions_dir, session_name, new_name, rename_err))
            {
                std::cout << "cannot rename: " << rename_err << "\n";
            }
            else
            {
                const std::string previous = session_name;
                session_name = new_name;
                logger.set_path(session_path(config.agent_sessions_dir, new_name));
                logger.transcript("session_rename", "{\"previous\":" + nlohmann::json(previous).dump() +
                                                        ",\"current\":" + nlohmann::json(new_name).dump() + "}");
                std::cout << "session renamed to " << new_name << "\n";
            }
        }
    }
    else if (cmd == "/help")
    {
        print_help();
    }
    else
    {
        std::cout << "unknown command: " << cmd << " (try /help)\n";
    }
    return true;
}

} // namespace

int main(int argc, char **argv)
{
    Config config;
    ConfigLoadResult load_result = load_config(argc, argv, config);
    std::vector<std::string> style_warnings;
    const Appearance style = resolve_appearance(config, isatty(STDOUT_FILENO) != 0, style_warnings);
    for (const auto &w : load_result.warnings)
        std::cerr << "warning: " << w << "\n";
    for (const auto &w : style_warnings)
        std::cerr << "warning: " << w << "\n";
    if (config.cli_help_requested)
    {
        print_help();
        return 0;
    }
    if (config.cli_version_requested)
    {
        std::cout << "tinyca 0.1.0\n";
        return 0;
    }
    if (!load_result.ok)
    {
        std::cerr << "fatal: " << load_result.fatal_error << "\n";
        return 1;
    }

    // Commands that act on the session store and exit, before any of the
    // agent's own setup happens.
    const int maintenance_status = run_maintenance_command(config, style);
    if (maintenance_status >= 0)
        return maintenance_status;

    mkdir_p(config.agent_work_dir);

    // Which file is this session? (SPEC.md §12.3)
    mkdir_p(config.agent_sessions_dir);
    std::string session_name;
    bool continued_existing_session = false;
    if (!resolve_session_file(config, style, session_name, continued_existing_session))
        return 1;

    size_t slash = config.agent_transcript_log_path.find_last_of('/');
    if (slash != std::string::npos)
        mkdir_p(config.agent_transcript_log_path.substr(0, slash));

    // Assembled from the prompt file plus a live scan of skills_dir, so it
    // always describes exactly the skills that are runnable in this session.
    SkillRegistry skills;
    const std::string system_prompt = build_system_prompt(config, skills);

    std::string grammar_text;
    if (config.protocol_enable_grammar)
    {
        bool grammar_found = false;
        grammar_text = read_file_or_empty(config.protocol_grammar_file, grammar_found);
        if (!grammar_found)
        {
            std::cerr << "fatal: protocol.enable_grammar=true but grammar_file not found: "
                      << config.protocol_grammar_file << "\n";
            return 1;
        }
    }

    std::unique_ptr<IProtocol> protocol;
    if (config.protocol_tool_protocol == "hermes")
        protocol.reset(new HermesProtocol(grammar_text));
    else
        protocol.reset(new FencedProtocol());

    OpenAIChatCodec codec;
    HttpTransport transport(config.llm_base_url, config.llm_connect_timeout_s, config.llm_request_timeout_s);
    Executor executor(config.agent_work_dir, config.tools_bash_timeout_s, config.tools_output_head_lines,
                      config.tools_output_tail_lines, config.tools_output_max_bytes);
    // Skills are invoked by bare filename (SPEC.md §7); their directory has to
    // be on the child's PATH for that to work from inside work_dir.
    const std::string skills_dir_abs = absolute_or_same(config.skills_skills_dir);
    executor.set_path_prepend(skills_dir_abs);
    // add_skill needs to know where to write; it runs with cwd = work_dir.
    executor.set_env("TINYCA_SKILLS_DIR", skills_dir_abs);

    std::vector<std::string> auto_allowed = skills.auto_allow_tokens();
    CommandFilter filter(CommandFilter::mode_from_string(config.tools_command_filter_mode),
                         split(config.tools_whitelist, ','), split(config.tools_blacklist, ','),
                         config.tools_allow_metacharacters, auto_allowed);

    const std::vector<std::string> confirm_tokens = confirm_required_tokens(config, skills);
    if (!confirm_tokens.empty())
        filter.set_confirm_required(confirm_tokens);

    Logger logger(config.agent_transcript_log_path, config.agent_transcript_max_bytes,
                  config.agent_transcript_max_bytes_per_run, Logger::level_from_string(config.agent_log_level));

    // Absolute, because the point is to compare it across invocations started
    // from different working directories (SPEC.md §12.2). The entry itself is
    // written below, after any resume reconciliation -- a resume the user
    // declines must leave the transcript byte-identical.
    const std::string work_dir_abs = absolute_or_same(config.agent_work_dir);

    logger.set_console_styles(style.warning, style.error, style.notice);

    ControlThread control(&transport, &executor);
    control.start(); // first, before any other thread -- SPEC.md §9.1 / control.h

    Agent agent(transport, codec, *protocol, executor, filter, logger, control, config);
    if (config.skills_tier2_enabled)
        agent.set_tier2_source(&skills);

    // A skill created mid-session (SPEC.md §7.1). Re-scan, screen the new
    // ones if filter_on_create is enabled, make the survivors runnable right
    // away, and hand back one note per change for the Agent to append to
    // history. The system prompt is deliberately NOT rebuilt: rewriting it
    // would invalidate llama-server's KV prefix (minutes on this hardware),
    // and history is append-only. The Tier 1 index picks the skill up on the
    // next start.
    std::vector<std::string> known_skill_names;
    for (const auto &s : skills.skills())
        known_skill_names.push_back(s.name);

    agent.set_on_skills_may_have_changed(
        [&](std::vector<std::string> &notes) { register_new_skills(config, style, filter, known_skill_names, notes); });

    // Streamed text keeps the style OPEN for the whole channel instead of
    // wrapping every chunk: a three-character chunk wrapped in its own escape
    // pair turns a page of reasoning into unreadable noise in any capture, and
    // makes a background flicker. The style is re-opened whenever the channel
    // changes (reasoning <-> reply) and closed at the end of the turn.
    bool show_thinking = config.agent_show_thinking;
    std::string open_stream_style; // style currently left open on the stream

    // The bottom status bar (SPEC.md §15.1). Only ever enabled for the REPL
    // below: a oneshot run prints and exits, and reserving a terminal row for
    // a bar nobody has time to read would only disturb its output.
    StatusBar status_bar;
    status_bar.set_style(style);
    status_bar.set_thinking_shown(show_thinking);

    auto stream_in = [&](const std::string &style, const std::string &chunk) {
        if (style != open_stream_style)
        {
            if (!open_stream_style.empty())
                std::cout << "\x1b[0m";
            std::cout << style;
            open_stream_style = style;
        }
        std::cout << chunk << std::flush;
        if (!chunk.empty())
            g_at_line_start = (chunk[chunk.size() - 1] == '\n');
    };
    auto close_stream_style = [&]() {
        if (!open_stream_style.empty())
        {
            std::cout << "\x1b[0m" << std::flush;
            open_stream_style.clear();
        }
    };

    // A console message must never continue the model's line, nor wear the
    // model's colour. Both are the same fix: close the open style, then break
    // the line if the cursor is not already at column 0.
    logger.set_before_console_write([&]() {
        close_stream_style();
        if (!g_at_line_start)
        {
            std::cout << "\n" << std::flush;
            g_at_line_start = true;
        }
    });

    agent.set_on_assistant_text_chunk([&](const std::string &chunk) {
        status_bar.set_status(AgentStatus::ModelReplying);
        stream_in(style.assistant, chunk);
    });
    agent.set_on_think_chunk([&](const std::string &chunk) {
        // Reasoning arriving is the only evidence that this model reasons at
        // all -- the hook fires whether or not the text is being shown.
        status_bar.set_thinking_supported(Support::Yes);
        status_bar.set_status(AgentStatus::ModelReasoning);
        if (show_thinking)
            stream_in(style.think, chunk);
    });

    // SPEC.md §15 plus the operator's own colours: the command about to run and
    // what it printed are the agent ACTING, so they share a background band
    // that the model's own words never use.
    // Closing the stream style first keeps the model's colour from bleeding
    // into a block the AGENT is printing.
    agent.set_confirm_callback([&](const std::string &reason, const std::string &command) {
        close_stream_style();
        std::cout << "\n";
        status_bar.set_status(AgentStatus::AwaitingApproval);
        const bool approved = confirm_command(style, reason, command);
        status_bar.set_status(AgentStatus::WaitingForModel);
        return approved;
    });

    agent.set_on_action([&](const std::string &command) {
        status_bar.set_status(AgentStatus::RunningCommand);
        close_stream_style();
        std::cout << "\n";
        print_styled_block(style.action, style.action_has_background, "▶ " + command);
        std::cout << std::flush;
    });
    agent.set_on_tool_output([&](const std::string &output) {
        close_stream_style();
        // The command's own escape sequences are stripped from the screen copy
        // only: one stray reset inside a styled band would punch a hole in it
        // from there to the end. The transcript keeps the raw bytes.
        const std::string shown = style.tool_output_has_background ? strip_escapes(output) : output;
        print_styled_block(style.tool_output, style.tool_output_has_background, shown);
        std::cout << std::flush;
        status_bar.set_status(AgentStatus::WaitingForModel);
    });

    Message system_message;
    system_message.role = "system";
    system_message.content = system_prompt;

    std::vector<Message> history;
    history.push_back(system_message);

    if (continued_existing_session)
    {
        if (!attach_to_session(config, system_prompt, work_dir_abs, logger, history))
        {
            control.stop();
            return 1;
        }
        // Show what was restored, not just how many messages it was. A count
        // tells the user nothing about whether this is the session they meant,
        // and the conversation is already in the model's context -- it may as
        // well be in the user's.
        const std::string replay = render_restored_conversation(history, style);
        if (!replay.empty())
        {
            notice(style, "--- restored conversation ---");
            std::cout << replay << std::flush;
            g_at_line_start = true; // the replay always ends on a newline
            notice(style, "--- end of restored conversation; continuing it below ---");
        }
    }

    // Recorded every run, so a later --session can tell whether it is being
    // continued in the same place. Written here rather than at startup because
    // everything above can still decide to abort, and an aborted resume must
    // not touch the file.
    logger.transcript("session_start", "{\"work_dir\":" + nlohmann::json(work_dir_abs).dump() + "}");

    // If streaming was on, the final text was already shown live via
    // on_assistant_text_chunk_ -- printing `result` again would duplicate
    // it. Abort/control messages ("aborted: ...", "iteration limit
    // reached") are never streamed, so they always need printing here.
    auto print_final_result = [&](const std::string &result) {
        close_stream_style();
        std::cout << "\n"; // always separate from whatever was streamed live, if anything
        if (agent.last_result_was_streamed())
            return; // the model's answer was already shown as it arrived
        // "aborted: ..." is TinyCA explaining why it stopped; painting it with
        // the model's colour made it read as the model's own words.
        print_styled_block(agent.last_result_was_control() ? style.error : style.assistant, false, result);
    };

    // Traffic from turns the model will not see again: only --no-replay has
    // any, since a replayed conversation is already in `history`. Declared
    // here because run_turn below captures it, and filled in once the session
    // has been read.
    TokenTotals carried_over;

    // One place for "run a turn and keep the bar truthful". The served model
    // name is only known after a reply arrives, so it is read back from the
    // history the agent just appended to rather than guessed at startup.
    auto run_turn = [&](const std::string &task) {
        status_bar.set_status(AgentStatus::WaitingForModel);
        const std::string result = agent.run_task(history, task);
        const std::string served = last_served_model(history);
        status_bar.set_model(served);
        // A completed turn with no reasoning in it is the evidence that this
        // model does not reason; before that, "?" is the honest answer. A turn
        // that never reached the server is not evidence of anything.
        if (!served.empty() && status_bar.info().thinking_supported == Support::Unknown)
            status_bar.set_thinking_supported(Support::No);
        report_tokens(status_bar, config, history, carried_over);
        status_bar.set_status(AgentStatus::WaitingForInput);
        return result;
    };

    if (config.agent_mode == "oneshot")
    {
        if (config.cli_task_prompt.empty())
        {
            std::cerr << "fatal: mode=oneshot requires a task (-p/--prompt)\n";
            control.stop();
            return 1;
        }
        std::string result = agent.run_task(history, config.cli_task_prompt);
        print_final_result(result);
        control.stop();
        return 0;
    }

    // Interactive REPL.
    //
    // AUDIT NOTE: the cli_task_prompt branch below is currently unreachable.
    // -p/--prompt is the only thing that sets cli_task_prompt and it also
    // forces agent_mode = "oneshot" (src/config.cpp), which returns above.
    // It exists for SPEC.md §12's positional `[task]` argument -- "run this
    // one task, then stay interactive" -- which is not wired up: parse_cli
    // ignores non-option arguments.
    std::vector<std::string> skill_names;
    for (const auto &s : skills.skills())
        skill_names.push_back(s.name);
    std::vector<std::string> session_names;
    for (const auto &info : list_sessions(config.agent_sessions_dir))
        session_names.push_back(info.name);
    LineEditor editor(
        {"/reset", "/skills", "/sessions", "/rename", "/history", "/toggle_show_thinking", "/help", "/quit"},
        skill_names, session_names);

    // One read of the session's own transcript serves both: the lines it typed
    // and the options it changed.
    ResumedSession previous_run;
    std::string previous_err;
    if (load_previous_run(config, continued_existing_session, previous_run, previous_err))
    {
        editor.seed_history(user_tasks_in(previous_run.history));
        restore_session_options(previous_run, style, show_thinking);
        status_bar.set_thinking_shown(show_thinking);
        if (config.cli_no_replay)
            carried_over = token_totals(previous_run.history);
    }
    else
    {
        editor.seed_history(user_tasks_in(history));
        if (!previous_err.empty())
            std::cerr << "warning: " << previous_err << " -- starting with no stored history or options\n";
    }

    std::cout << "TinyCA ready. Type a task, or /help for commands.\n";
    status_bar.enable(config.appearance_status_bar && isatty(STDOUT_FILENO) != 0);
    report_tokens(status_bar, config, history, carried_over); // a restored conversation already cost something
    status_bar.set_status(AgentStatus::WaitingForInput);
    if (!config.cli_task_prompt.empty())
        print_final_result(run_turn(config.cli_task_prompt));

    while (true)
    {
        std::string line;
        if (!editor.read_line(style.user_input + "> " + (style.user_input.empty() ? "" : "\x1b[0m"), line))
            break; // EOF
        std::string trimmed = trim(line);
        if (trimmed.empty())
            continue;
        if (starts_with(trimmed, "/"))
        {
            const bool keep_going = handle_slash_command(trimmed, history, system_message, skills, show_thinking,
                                                         config, session_name, logger);
            status_bar.set_thinking_shown(show_thinking); // /toggle_show_thinking changes it
            if (!keep_going)
                break;
            continue;
        }
        if (starts_with(trimmed, "show_skill:"))
        {
            handle_show_skill(trimmed, config, skills, history);
            continue;
        }

        print_final_result(run_turn(trimmed));
    }

    status_bar.disable();
    control.stop();
    return 0;
}
