// BSD 3-Clause License — see LICENSE at the repository root.
#include "tinyca/config.h"

#include <getopt.h>

#include <map>
#include <stdexcept>

#include "tinyca/ini_parser.h"
#include "tinyca/string_util.h"

namespace tinyca
{

namespace
{

bool parse_bool(const std::string &raw, bool &out)
{
    std::string v = to_lower(trim(raw));
    if (v == "true" || v == "1")
    {
        out = true;
        return true;
    }
    if (v == "false" || v == "0")
    {
        out = false;
        return true;
    }
    return false;
}

// std::stoi/stol/stod differ only in name, so the "whole string consumed,
// otherwise reject" logic is shared through one trait rather than written
// out three times.
template <typename T> struct NumParse;
template <> struct NumParse<int>
{
    static int call(const std::string &s, size_t *pos)
    {
        return std::stoi(s, pos);
    }
};
template <> struct NumParse<long>
{
    static long call(const std::string &s, size_t *pos)
    {
        return std::stol(s, pos);
    }
};
template <> struct NumParse<double>
{
    static double call(const std::string &s, size_t *pos)
    {
        return std::stod(s, pos);
    }
};

// A trailing-garbage value ("512abc") is rejected rather than silently
// accepted as 512 -- a typo in the INI file should surface as a warning.
template <typename T> bool parse_number(const std::string &raw, T &out)
{
    const std::string s = trim(raw);
    try
    {
        size_t pos = 0;
        T v = NumParse<T>::call(s, &pos);
        if (pos != s.size())
            return false;
        out = v;
        return true;
    }
    catch (const std::exception &)
    {
        return false;
    }
}

bool is_one_of(const std::string &v, const std::vector<std::string> &choices)
{
    for (const auto &c : choices)
        if (v == c)
            return true;
    return false;
}

// SPEC.md §4's key list, as data: one row per `section.key`, grouped by the
// field type it writes. These tables are the only place a config key name
// appears -- adding a key means adding one row, not touching any parsing
// logic. Keys are addressed as "section.key" exactly as IniParser emits them.
template <typename T> struct KeyRow
{
    const char *key;
    T Config::*field;
};

struct EnumRow
{
    const char *key;
    std::string Config::*field;
    const char *choices; // comma-separated, validated against the raw value
};

const KeyRow<std::string> kStringKeys[] = {
    {"llm.base_url", &Config::llm_base_url},
    {"llm.api_path", &Config::llm_api_path},
    {"llm.model_id", &Config::llm_model_id},
    {"llm.api_key", &Config::llm_api_key},
    {"protocol.grammar_file", &Config::protocol_grammar_file},
    {"protocol.stop_sequences", &Config::protocol_stop_sequences},
    {"agent.system_prompt_file", &Config::agent_system_prompt_file},
    {"agent.work_dir", &Config::agent_work_dir},
    {"agent.transcript_log_path", &Config::agent_transcript_log_path},
    {"agent.sessions_dir", &Config::agent_sessions_dir},
    {"appearance.user_input", &Config::appearance_user_input},
    {"appearance.think", &Config::appearance_think},
    {"appearance.assistant", &Config::appearance_assistant},
    {"appearance.action", &Config::appearance_action},
    {"appearance.tool_output", &Config::appearance_tool_output},
    {"appearance.confirm", &Config::appearance_confirm},
    {"appearance.warning", &Config::appearance_warning},
    {"appearance.error", &Config::appearance_error},
    {"appearance.notice", &Config::appearance_notice},
    {"appearance.status", &Config::appearance_status},
    {"appearance.status_yes", &Config::appearance_status_yes},
    {"appearance.status_no", &Config::appearance_status_no},
    {"tools.whitelist", &Config::tools_whitelist},
    {"tools.blacklist", &Config::tools_blacklist},
    {"tools.confirm_commands", &Config::tools_confirm_commands},
    {"skills.skills_dir", &Config::skills_skills_dir},
    {"skills.skill_checks", &Config::skills_skill_checks},
    {"skills.add_skill_name", &Config::skills_add_skill_name},
    {"skills.tier1_exclude", &Config::skills_tier1_exclude},
};

const EnumRow kEnumKeys[] = {
    {"protocol.tool_protocol", &Config::protocol_tool_protocol, "fenced,hermes"},
    {"agent.log_level", &Config::agent_log_level, "error,warn,info,debug"},
    {"agent.mode", &Config::agent_mode, "interactive,oneshot"},
    {"agent.color_output", &Config::agent_color_output, "auto,always,never"},
    {"agent.on_prompt_change", &Config::agent_on_prompt_change, "ask,update,quit"},
    {"agent.on_work_dir_change", &Config::agent_on_work_dir_change, "ask,continue,quit"},
    {"tools.command_filter_mode", &Config::tools_command_filter_mode, "whitelist,blacklist,none"},
    {"tools.on_blocked_command", &Config::tools_on_blocked_command, "ask,deny"},
    {"tools.confirm_mode", &Config::tools_confirm_mode, "always,never"},
};

const KeyRow<bool> kBoolKeys[] = {
    {"llm.stream", &Config::llm_stream},
    {"protocol.enable_grammar", &Config::protocol_enable_grammar},
    {"protocol.strip_think", &Config::protocol_strip_think},
    {"protocol.strip_think_from_history", &Config::protocol_strip_think_from_history},
    {"tools.allow_metacharacters", &Config::tools_allow_metacharacters},
    {"agent.show_thinking", &Config::agent_show_thinking},
    {"appearance.status_bar", &Config::appearance_status_bar},
    {"skills.tier1_enabled", &Config::skills_tier1_enabled},
    {"skills.tier2_enabled", &Config::skills_tier2_enabled},
};

const KeyRow<int> kIntKeys[] = {
    {"llm.request_timeout_s", &Config::llm_request_timeout_s},
    {"llm.connect_timeout_s", &Config::llm_connect_timeout_s},
    {"llm.max_tokens", &Config::llm_max_tokens},
    {"llm.context_tokens", &Config::llm_context_tokens},
    {"agent.max_iterations", &Config::agent_max_iterations},
    {"agent.repetition_threshold", &Config::agent_repetition_threshold},
    {"tools.bash_timeout_s", &Config::tools_bash_timeout_s},
    {"tools.output_head_lines", &Config::tools_output_head_lines},
    {"tools.output_tail_lines", &Config::tools_output_tail_lines},
    {"tools.output_max_bytes", &Config::tools_output_max_bytes},
    {"skills.max_tier1_skills", &Config::skills_max_tier1_skills},
};

const KeyRow<long> kLongKeys[] = {
    {"agent.transcript_max_bytes", &Config::agent_transcript_max_bytes},
    {"agent.transcript_max_bytes_per_run", &Config::agent_transcript_max_bytes_per_run},
};

const KeyRow<double> kDoubleKeys[] = {
    {"llm.temperature", &Config::llm_temperature},
    {"llm.top_p", &Config::llm_top_p},
};

template <typename T, size_t N> const KeyRow<T> *find_row(const KeyRow<T> (&rows)[N], const std::string &key)
{
    for (size_t i = 0; i < N; ++i)
        if (key == rows[i].key)
            return &rows[i];
    return nullptr;
}

// Applies one `section.key = value` pair. Returns false on a *known* key with
// an unusable value (`err` set, caller keeps the default); sets `known` to
// false for a key in no table, which the caller reports separately as an
// unknown-key warning. A missing or bad key is never fatal (dev/PROMPT.md "Style").
bool apply_key(Config &out, const std::string &key, const std::string &value, std::string &err, bool &known)
{
    known = true;

    if (const KeyRow<std::string> *row = find_row(kStringKeys, key))
    {
        out.*(row->field) = value;
        return true;
    }
    for (const auto &row : kEnumKeys)
    {
        if (key != row.key)
            continue;
        if (!is_one_of(value, split(row.choices, ',')))
        {
            err = "invalid value '" + value + "'";
            return false;
        }
        out.*(row.field) = value;
        return true;
    }
    if (const KeyRow<bool> *row = find_row(kBoolKeys, key))
    {
        if (!parse_bool(value, out.*(row->field)))
        {
            err = "invalid boolean '" + value + "'";
            return false;
        }
        return true;
    }
    if (const KeyRow<int> *row = find_row(kIntKeys, key))
    {
        if (!parse_number(value, out.*(row->field)))
        {
            err = "invalid integer '" + value + "'";
            return false;
        }
        return true;
    }
    if (const KeyRow<long> *row = find_row(kLongKeys, key))
    {
        if (!parse_number(value, out.*(row->field)))
        {
            err = "invalid integer '" + value + "'";
            return false;
        }
        return true;
    }
    if (const KeyRow<double> *row = find_row(kDoubleKeys, key))
    {
        if (!parse_number(value, out.*(row->field)))
        {
            err = "invalid number '" + value + "'";
            return false;
        }
        return true;
    }

    known = false;
    return false;
}

// What the command line asked for: the flag's long name mapped to its value
// (empty for a flag that takes no argument), plus the positional task.
//
// A map rather than a field per flag: with a field each, every new flag had to
// be added in FOUR places that must agree -- the long_opts row, a has_/value
// pair here, a switch case, and the apply below. The table in kCliFlags is now
// the single list, and three of those four places read it.
struct CliOverrides
{
    std::map<std::string, std::string> given;
    std::string positional_task;

    bool has(const char *name) const
    {
        return given.find(name) != given.end();
    }
    const std::string &value(const char *name) const
    {
        static const std::string kEmpty;
        std::map<std::string, std::string>::const_iterator at = given.find(name);
        return at == given.end() ? kEmpty : at->second;
    }
};

// One row per flag. `str_target`/`bool_target` is where a value lands; exactly
// one is set, or neither for the four flags whose effect is not a single
// assignment (see load_config). `literal` makes a no-argument flag assign a
// fixed string; `choices` validates an argument the same way the INI tables do.
struct CliFlag
{
    const char *name; // long form, without "--"
    char letter;      // short form, 0 when there is none
    bool takes_argument;
    std::string Config::*str_target;
    bool Config::*bool_target;
    const char *literal; // with str_target and !takes_argument
    const char *choices; // comma-separated; empty = anything
};

const CliFlag kCliFlags[] = {
    // name                short  arg    string target                     bool target                    literal
    // choices
    {"config", 'c', true, nullptr, nullptr, nullptr, ""},
    {"prompt", 'p', true, nullptr, nullptr, nullptr, ""},
    {"on-prompt-change", 0, true, nullptr, nullptr, nullptr, "ask,update,quit"},
    {"on-work-dir-change", 0, true, nullptr, nullptr, nullptr, "ask,continue,quit"},
    {"model", 'm', true, &Config::llm_model_id, nullptr, nullptr, ""},
    {"url", 'u', true, &Config::llm_base_url, nullptr, nullptr, ""},
    {"protocol", 0, true, &Config::protocol_tool_protocol, nullptr, nullptr, "fenced,hermes"},
    {"work-dir", 0, true, &Config::agent_work_dir, nullptr, nullptr, ""},
    {"session", 0, true, &Config::cli_session_name, nullptr, nullptr, ""},
    {"rename-to", 0, true, &Config::cli_rename_to, nullptr, nullptr, ""},
    {"no-confirm", 0, false, &Config::tools_confirm_mode, nullptr, "never", ""},
    {"verbose", 'v', false, &Config::agent_log_level, nullptr, "debug", ""},
    {"dry-run", 0, false, nullptr, &Config::cli_dry_run, nullptr, ""},
    {"version", 0, false, nullptr, &Config::cli_version_requested, nullptr, ""},
    {"help", 0, false, nullptr, &Config::cli_help_requested, nullptr, ""},
    {"no-replay", 0, false, nullptr, &Config::cli_no_replay, nullptr, ""},
    {"list-sessions", 0, false, nullptr, &Config::cli_list_sessions, nullptr, ""},
};

const size_t kCliFlagCount = sizeof(kCliFlags) / sizeof(kCliFlags[0]);

CliOverrides parse_cli(int argc, char **argv, std::vector<std::string> &warnings)
{
    CliOverrides o;

    // long_opts and the short-option string are BUILT from kCliFlags, so a new
    // flag is one table row rather than four edits that have to agree. The
    // option value is the row's index offset past the ASCII range, which is
    // what maps getopt's answer back to the row.
    std::vector<struct option> long_opts;
    std::string short_opts;
    for (size_t i = 0; i < kCliFlagCount; ++i)
    {
        struct option entry;
        entry.name = kCliFlags[i].name;
        entry.has_arg = kCliFlags[i].takes_argument ? required_argument : no_argument;
        entry.flag = nullptr;
        entry.val = static_cast<int>(i) + 256;
        long_opts.push_back(entry);
        if (kCliFlags[i].letter != 0)
        {
            short_opts += kCliFlags[i].letter;
            if (kCliFlags[i].takes_argument)
                short_opts += ':';
        }
    }
    struct option terminator;
    terminator.name = nullptr;
    terminator.has_arg = 0;
    terminator.flag = nullptr;
    terminator.val = 0;
    long_opts.push_back(terminator);

    optind = 1; // reset getopt's global state -- load_config may be called repeatedly in tests
    opterr = 0;
    int c;
    while ((c = getopt_long(argc, argv, short_opts.c_str(), &long_opts[0], nullptr)) != -1)
    {
        const CliFlag *flag = nullptr;
        if (c >= 256 && static_cast<size_t>(c - 256) < kCliFlagCount)
        {
            flag = &kCliFlags[c - 256];
        }
        else
        {
            for (size_t i = 0; i < kCliFlagCount; ++i)
                if (kCliFlags[i].letter != 0 && kCliFlags[i].letter == c)
                    flag = &kCliFlags[i];
        }
        if (flag == nullptr)
        {
            warnings.push_back(std::string("unrecognized CLI option near index ") + std::to_string(optind));
            continue;
        }
        o.given[flag->name] = flag->takes_argument ? std::string(optarg) : std::string();
    }

    // SPEC.md §12's positional [task]: everything left after the options is
    // joined with single spaces into one task string. -p/--prompt wins (and
    // implies oneshot); a bare positional task leaves `mode` as configured,
    // i.e. "run this, then stay interactive".
    if (!o.has("prompt") && optind < argc)
    {
        std::string task;
        for (int i = optind; i < argc; ++i)
        {
            if (!task.empty())
                task += " ";
            task += argv[i];
        }
        o.positional_task = task; // empty stays empty: nothing was given
    }
    return o;
}

} // namespace

ConfigLoadResult load_config(int argc, char **argv, Config &out)
{
    ConfigLoadResult result;

    std::vector<std::string> cli_warnings;
    CliOverrides cli = parse_cli(argc, argv, cli_warnings);
    for (const auto &w : cli_warnings)
        result.warnings.push_back(w);

    // Applied before the INI is read, because it says WHICH file to read.
    if (cli.has("config"))
        out.cli_config_path = cli.value("config");

    std::map<std::string, std::string> kv;
    bool file_found = false;
    std::vector<std::string> ini_warnings;
    IniParser::parse_file(out.cli_config_path, kv, ini_warnings, file_found);
    for (const auto &w : ini_warnings)
        result.warnings.push_back(w);
    if (!file_found)
        result.warnings.push_back("config file not found: " + out.cli_config_path + " -- using built-in defaults");

    for (const auto &entry : kv)
    {
        std::string err;
        bool known = true;
        if (apply_key(out, entry.first, entry.second, err, known))
            continue;
        if (known)
            result.warnings.push_back("config key '" + entry.first + "': " + err + " -- keeping default");
        else
            result.warnings.push_back("unknown config key: " + entry.first);
    }

    // Whether the transcript path was chosen deliberately. A session name
    // (or the generated default) only decides the path when it was not
    // (SPEC.md §12.3), so existing configs and tests keep their own file.
    out.cli_transcript_path_explicit = kv.find("agent.transcript_log_path") != kv.end();

    // CLI overrides last -- CLI > file > default. The table carries where each
    // flag's value lands, so this loop is the whole apply step for every flag
    // whose effect IS an assignment; the four that do more follow it.
    for (size_t i = 0; i < kCliFlagCount; ++i)
    {
        const CliFlag &flag = kCliFlags[i];
        if (!cli.has(flag.name) || (flag.str_target == nullptr && flag.bool_target == nullptr))
            continue;
        if (flag.bool_target != nullptr)
        {
            out.*(flag.bool_target) = true;
            continue;
        }
        if (!flag.takes_argument)
        {
            out.*(flag.str_target) = flag.literal;
            continue;
        }
        const std::string &given = cli.value(flag.name);
        const std::vector<std::string> choices = split(flag.choices, ',');
        if (flag.choices[0] == '\0' || is_one_of(given, choices))
            out.*(flag.str_target) = given;
        else
            result.warnings.push_back(std::string("--") + flag.name + ": invalid value '" + given + "'");
    }

    // The four whose effect is not a single assignment.
    //
    // -p/--prompt also forces oneshot mode; a bare positional task
    // deliberately does not (SPEC.md §12's "[task]" means "run this, then stay
    // interactive").
    if (cli.has("prompt"))
    {
        out.cli_task_prompt = cli.value("prompt");
        out.agent_mode = "oneshot";
    }
    else if (!cli.positional_task.empty())
    {
        out.cli_task_prompt = cli.positional_task;
    }
    // The two session policies name the value they fall back to, which the
    // generic message cannot do -- and that value is the one a reader needs in
    // order to know what the run will actually do.
    if (cli.has("on-work-dir-change"))
    {
        const std::string &given = cli.value("on-work-dir-change");
        if (is_one_of(given, {"ask", "continue", "quit"}))
            out.cli_on_work_dir_change = given;
        else
            result.warnings.push_back(
                "--on-work-dir-change: invalid value '" + given +
                "' (ask|continue|quit); falling back to agent.on_work_dir_change = " + out.agent_on_work_dir_change);
    }
    if (cli.has("on-prompt-change"))
    {
        const std::string &given = cli.value("on-prompt-change");
        if (is_one_of(given, {"ask", "update", "quit"}))
            out.cli_on_prompt_change = given;
        else
            result.warnings.push_back(
                "--on-prompt-change: invalid value '" + given +
                "' (ask|update|quit); falling back to agent.on_prompt_change = " + out.agent_on_prompt_change);
    }

    // Both policies, and --no-replay, only mean anything when attaching to an
    // EXISTING session. Accepted and then silently discarded reads as if the
    // run had honoured them.
    if (out.cli_session_name.empty())
    {
        if (cli.has("on-prompt-change"))
            result.warnings.push_back("--on-prompt-change has no effect without --session; ignoring it");
        if (cli.has("on-work-dir-change"))
            result.warnings.push_back("--on-work-dir-change has no effect without --session; ignoring it");
        if (cli.has("no-replay"))
            result.warnings.push_back("--no-replay has no effect without --session; ignoring it");
    }

    // skills.skill_checks is a set, not an enum, so it is validated here
    // rather than by the enum table: an unknown token is dropped with a
    // warning instead of silently disabling a safeguard the operator asked
    // for (SPEC.md §7.1).
    {
        std::vector<std::string> kept;
        for (const auto &token : split_trimmed(out.skills_skill_checks, ','))
            if (token == "none" || token == "filter_on_create" || token == "confirm_on_create" ||
                token == "filter_at_startup")
                kept.push_back(token);
            else
                result.warnings.push_back("skills.skill_checks: unknown value '" + token + "' ignored");
        std::string normalized;
        for (const auto &token : kept)
            normalized += (normalized.empty() ? "" : ",") + token;
        out.skills_skill_checks = normalized;
    }

    // A cap has to fit at least one entry plus the cutoff marker (~131 bytes)
    // or the transcript comes out empty: the first entry already overflows and
    // the marker that would explain it does not fit either. Warn loudly rather
    // than let a plausible-looking small number silently disable diagnostics.
    const long kMinUsefulTranscriptBytes = 256;
    if (out.agent_transcript_max_bytes > 0 && out.agent_transcript_max_bytes < kMinUsefulTranscriptBytes)
        result.warnings.push_back("agent.transcript_max_bytes=" + std::to_string(out.agent_transcript_max_bytes) +
                                  " is below the " + std::to_string(kMinUsefulTranscriptBytes) +
                                  " bytes needed for one entry plus the cutoff marker: the transcript may stay empty");
    if (out.agent_transcript_max_bytes_per_run > 0 &&
        out.agent_transcript_max_bytes_per_run < kMinUsefulTranscriptBytes)
        result.warnings.push_back(
            "agent.transcript_max_bytes_per_run=" + std::to_string(out.agent_transcript_max_bytes_per_run) +
            " is below the " + std::to_string(kMinUsefulTranscriptBytes) +
            " bytes needed for one entry plus the cutoff marker: this run may log nothing");

    // SPEC.md §9.2: the per-run cap lives inside the total-file cap, so a
    // per-run value larger than the total is incoherent -- clamp it down and
    // say so rather than letting one cap silently shadow the other. Only
    // meaningful when both are enabled (0 = unlimited on either).
    if (out.agent_transcript_max_bytes > 0 && out.agent_transcript_max_bytes_per_run > out.agent_transcript_max_bytes)
    {
        result.warnings.push_back("agent.transcript_max_bytes_per_run (" +
                                  std::to_string(out.agent_transcript_max_bytes_per_run) +
                                  ") exceeds agent.transcript_max_bytes (" +
                                  std::to_string(out.agent_transcript_max_bytes) + "): clamping it to the total cap");
        out.agent_transcript_max_bytes_per_run = out.agent_transcript_max_bytes;
    }

    // SPEC.md §6.3: fenced + grammar -> warn and ignore (grammar has no effect).
    if (out.protocol_enable_grammar && out.protocol_tool_protocol == "fenced")
    {
        result.warnings.push_back(
            "protocol.enable_grammar=true with tool_protocol=fenced: grammar is ignored (SPEC.md §6.3)");
        out.protocol_enable_grammar = false;
    }

    // SPEC.md §6.3: grammar constrains output to a tool call, which forbids a
    // preceding <think> block -- fatal, not a warning.
    if (out.protocol_enable_grammar && !out.protocol_strip_think)
    {
        result.ok = false;
        result.fatal_error = "protocol.enable_grammar=true requires protocol.strip_think=true (SPEC.md §6.3)";
        return result;
    }

    // SPEC.md §6.3 / §4.1: grammar is only honoured on the native /completion
    // endpoint -- auto-override rather than ask the user to get this right.
    if (out.protocol_enable_grammar)
    {
        result.warnings.push_back("protocol.enable_grammar=true: overriding llm.api_path to "
                                  "/completion (SPEC.md §6.3)");
        out.llm_api_path = "/completion";
    }

    return result;
}

} // namespace tinyca
