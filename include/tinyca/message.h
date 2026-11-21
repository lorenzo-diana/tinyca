// BSD 3-Clause License — see LICENSE at the repository root.
#pragma once

#include <string>
#include <vector>

namespace tinyca
{

// arguments is the raw JSON object text, e.g. {"command":"ls"} -- parsed by
// whichever IProtocol owns the tool, not here.
struct ToolCall
{
    std::string id;
    std::string name;
    std::string arguments;
};

struct ToolResult
{
    std::string id;
    std::string name;
    std::string content;
    bool ok = true;
    // The command this result came from, and whether it actually ran. Both
    // exist so a protocol can label the result with its own command: an
    // unlabelled result does not read as the answer to the command the model
    // just emitted, and the model re-issues it instead of using it (measured
    // on Qwen2.5-Coder-1.5B -- see FencedProtocol::format_results). `command`
    // is empty for results that belong to no command (a truncated reply).
    std::string command;
    bool executed = false;
};

struct Message
{
    std::string role; // system | user | assistant | tool
    std::string content;
    std::string reasoning;            // extracted <think>...</think>; never resent when stripped
    std::vector<ToolCall> tool_calls; // assistant turns
    std::string tool_call_id;         // tool turns
    // Why generation stopped, verbatim from the server ("stop", "length",
    // "tool_calls", ...); the native /completion shape's "stopped_limit" is
    // normalised to "length". "length" means the reply was cut at max_tokens,
    // so anything parsed out of it is a fragment -- see Agent::run_task.
    std::string finish_reason;
    // The model the SERVER says it used. llm.model_id is only echoed to the
    // server and ignored by llama-server, so this is the only trustworthy
    // record of which weights produced a turn -- and the only way to notice
    // that an endpoint is serving something else entirely.
    std::string served_model;
    // Token counts for THIS turn, as reported by the server: the prompt it
    // processed and the reply it generated. -1 means the server said nothing,
    // which is the honest answer for a server that does not report usage --
    // TinyCA never estimates them, because a wrong number here reads exactly
    // like a right one.
    //
    // Three wire shapes carry them (see OpenAIChatCodec): OpenAI's `usage`
    // {prompt_tokens, completion_tokens}, llama.cpp's /completion
    // {tokens_evaluated, tokens_predicted}, and llama.cpp's `timings`
    // {prompt_n, predicted_n}.
    int prompt_tokens = -1;
    int completion_tokens = -1;
};

} // namespace tinyca
