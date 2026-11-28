// BSD 3-Clause License — see LICENSE at the repository root.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "tinyca/codec.h"
#include "tinyca/command_filter.h"
#include "tinyca/config.h"
#include "tinyca/control.h"
#include "tinyca/executor.h"
#include "tinyca/logger.h"
#include "tinyca/message.h"
#include "tinyca/protocol.h"
#include "tinyca/skills.h"
#include "tinyca/transport.h"

namespace tinyca
{

// The agent loop (SPEC.md §9). Owns none of its dependencies -- all injected
// by reference, so tests can swap in a mock transport (mockllm) without
// touching this class, and the real CLI (D6.5) owns construction/lifetime.
// Cumulative traffic for a conversation, counting every token ONCE.
//
// The wire does not work that way: each request resends the whole history, so
// summing `prompt_tokens` would count the first turn's tokens again on every
// later turn. What is actually new in turn N's prompt is whatever was added
// since turn N-1 was sent and answered:
//
//     new input(N) = prompt(N) - (prompt(N-1) + completion(N-1))
//
// For the first turn that is the whole prompt (system prompt + the task).
// Received needs no such correction: a completion is generated once.
//
// Turns the server reported no counts for contribute nothing -- an estimate
// here would be indistinguishable from a measurement, and these are totals
// someone may quote.
struct TokenTotals
{
    long sent = 0;     // distinct input tokens ever sent
    long received = 0; // tokens the model generated
};

TokenTotals token_totals(const std::vector<Message> &history);

// A tokenizer-free estimate of what `history` occupies: bytes/4, which errs
// high for code -- the safe direction for a budget check. Exposed because the
// status bar needs the same number when the server reports none, and two
// estimates of one quantity drift apart (SPEC.md §9).
long estimate_context_tokens(const std::vector<Message> &history);

class Agent
{
  public:
    Agent(ITransport &transport, ICodec &codec, IProtocol &protocol, Executor &executor, CommandFilter &filter,
          Logger &logger, ControlThread &control, const Config &config);

    // Interactive confirmation hook (confirm_mode=always, on_blocked_command=
    // ask). Not required: if never set, every confirmation defaults to
    // "deny" -- the safe choice for headless/oneshot use with no terminal.
    // Asked before running a command that needs the user's approval. Takes
    // the REASON it is being asked ("'python3' is in tools.confirm_commands")
    // and the command itself, separately: the host formats them, so the full
    // command can be shown as its own block rather than inlined into a
    // sentence, where a long script is easy to mistake for truncated output.
    void set_confirm_callback(std::function<bool(const std::string &reason, const std::string &command)> cb);

    // Streaming UI hooks (SPEC.md §9.3/§15): called with each new text delta
    // as it arrives. Optional; a CLI not interested in live output can leave
    // these unset.
    void set_on_assistant_text_chunk(std::function<void(const std::string &)> cb);
    void set_on_think_chunk(std::function<void(const std::string &)> cb);

    // Runs one task to completion or abort, mutating `history` in place
    // (append-only -- SPEC.md §9), so a REPL can keep passing the same
    // vector across tasks within one session. Returns the final assistant
    // text on normal completion, or a human-readable "aborted: ..." /
    // "iteration limit reached" / "interrupted by user" string otherwise.
    std::string run_task(std::vector<Message> &history, const std::string &user_task);

    // True if the most recent run_task() returned text that was already
    // shown live via on_assistant_text_chunk_ (i.e. normal completion with
    // streaming on) -- lets a CLI avoid printing the final text a second
    // time. False for abort/control messages, which are never streamed.
    // Fires with the exact command string immediately before it is handed to
    // the Executor -- the pre-execution hook SPEC.md §15's bold-yellow
    // "requested action" line needs. Not called for actions the filter or the
    // user blocked, or in --dry-run, since nothing runs in those cases.
    // Enables SPEC.md §7's Tier 2 trigger: when the model emits
    // "show_skill: <name>" on a line by itself, that skill's source is
    // appended to history as a user message and nothing is executed that
    // turn. Inert unless skills.tier2_enabled is on and a registry is set.
    void set_tier2_source(const SkillRegistry *registry);

    // Called after a turn's actions have run, so the host can notice skills
    // the agent just created and report them. Anything the callback pushes
    // into `notes` is appended to history as a `user` message -- the only
    // append-only way to tell the model about a new capability, since the
    // system prompt (and llama-server's KV prefix with it) must not be
    // rewritten mid-session.
    void set_on_skills_may_have_changed(std::function<void(std::vector<std::string> &notes)> cb);

    void set_on_action(std::function<void(const std::string &)> cb);

    // Fires with a finished command's (already truncated) output, so a UI can
    // show what the model will see. Without it, command output reaches only
    // the transcript and interactive use is blind.
    void set_on_tool_output(std::function<void(const std::string &)> cb);

    // True when the string run_task() returned is TinyCA's own ("aborted:
    // ...", "iteration limit reached", "interrupted by user") rather than the
    // model's answer. The two must not look alike: an abort painted in the
    // model's colour reads as something the model said.
    bool last_result_was_control() const
    {
        return last_result_was_control_;
    }

    bool last_result_was_streamed() const
    {
        return last_result_was_streamed_;
    }

  private:
    std::vector<std::pair<std::string, std::string>> request_headers() const;
    // True when the response is unusable, with `err` set: the transport never
    // connected, or the server answered 4xx/5xx. Shared so both request paths
    // word the same failure the same way.
    static bool request_failed(const HttpResponse &resp, std::string &err);

    // Set once a reply carries reasoning. From then on no stop sequences are
    // sent, because the server matches them against the reasoning and the
    // answer as ONE stream of generated text (SPEC.md §6.1): a fence-based
    // stop therefore fires inside the model's own thinking, which drafts the
    // very block it is about to emit. Measured against
    // Qwen3-30B-A3B-Thinking: with TinyCA's stop sequences the reply came
    // back with 4,141 characters of reasoning and EMPTY content; without
    // them, the same prompt produced the fenced command.
    bool reasoning_seen_ = false;
    bool run_blocking_request(const std::string &request_body, Message &out, std::string &err);
    bool run_streaming_request(const std::string &request_body, Message &out, std::string &err);
    std::vector<ToolResult> run_actions(const std::vector<Action> &actions);

    ITransport &transport_;
    ICodec &codec_;
    IProtocol &protocol_;
    Executor &executor_;
    CommandFilter &filter_;
    Logger &logger_;
    ControlThread &control_;
    const Config &config_;

    std::function<bool(const std::string &, const std::string &)> confirm_callback_;
    std::function<void(const std::string &)> on_assistant_text_chunk_;
    std::function<void(const std::string &)> on_think_chunk_;
    const SkillRegistry *tier2_registry_ = nullptr;
    std::function<void(std::vector<std::string> &)> on_skills_may_have_changed_;
    std::function<void(const std::string &)> on_action_;
    std::function<void(const std::string &)> on_tool_output_;
    bool last_result_was_streamed_ = false;
    // Empty-turn retries used in the current task (SPEC.md §9). Reset per
    // run_task, so one bad turn does not poison a whole session.
    int empty_turn_retries_ = 0;
    bool served_model_reported_ = false;
    bool last_result_was_control_ = false;
};

} // namespace tinyca
