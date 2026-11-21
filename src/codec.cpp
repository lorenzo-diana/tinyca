// BSD 3-Clause License — see LICENSE at the repository root.
#include "tinyca/codec.h"

#include "json.hpp"

namespace tinyca
{

namespace
{

using nlohmann::json;

// Flattens history into one ChatML-tagged prompt string for the native
// /completion endpoint (SPEC.md §6.3) -- the one piece of model-specific
// knowledge this otherwise template-agnostic codec needs when grammar is on.
// An assistant turn whose tool call arrived as a structured `tool_calls`
// array (no textual content) is re-synthesized as Hermes `<tool_call>` text
// (SPEC.md §6.2) so replay looks the same as if the model had written it
// itself -- grammar is only ever paired with the hermes protocol (fenced+
// grammar is disabled at config load, SPEC.md §6.3).
std::string render_chatml_prompt(const std::vector<Message> &history)
{
    std::string prompt;
    for (const auto &msg : history)
    {
        std::string content = msg.content;
        if (content.empty() && !msg.tool_calls.empty())
        {
            for (const auto &tc : msg.tool_calls)
            {
                content +=
                    "<tool_call>\n{\"name\": \"" + tc.name + "\", \"arguments\": " + tc.arguments + "}\n</tool_call>";
            }
        }
        prompt += "<|im_start|>" + msg.role + "\n" + content + "<|im_end|>\n";
    }
    prompt += "<|im_start|>assistant\n";
    return prompt;
}

ToolCall tool_call_from_json(const json &tc)
{
    ToolCall call;
    call.id = tc.value("id", std::string());
    if (tc.contains("function"))
    {
        call.name = tc["function"].value("name", std::string());
        if (tc["function"].contains("arguments"))
        {
            const json &args = tc["function"]["arguments"];
            call.arguments = args.is_string() ? args.get<std::string>() : args.dump();
        }
    }
    return call;
}

// Token counts for the turn, from whichever shape the server speaks. Absent
// fields leave the existing values alone: a streamed reply gets its counts in
// the LAST chunk, so every earlier chunk must not clear what is not there yet.
//
// The shapes are tried in order of authority, and the first one that answers
// wins -- they do NOT all mean the same thing:
//
//  1. OpenAI's `usage`: prompt_tokens is the WHOLE prompt. Authoritative.
//  2. llama.cpp's `timings`: prompt_n counts only the tokens this request had
//     to EVALUATE, with the KV-cache hit reported separately as cache_n. On a
//     warm cache prompt_n is tiny -- measured against llama-server serving
//     Qwen3-4B: a 10-token prompt came back as {cache_n: 9, prompt_n: 1},
//     and a ~730-token conversation as prompt_tokens 16. Reading prompt_n as
//     the prompt size therefore under-reports the context in use by whatever
//     was cached, which is nearly all of it. prompt_n + cache_n is the prompt.
//  3. The native /completion shape's tokens_evaluated, which is prompt_n under
//     another name, so it gets the same cache_n treatment.
//
// AUDIT NOTE: this server sends NO `usage` on the streaming path (verified
// against llama-server/Qwen3-4B, 2026-11-21), so shape 2 is what actually
// answers in the default configuration -- the ordering above is not academic.
void read_token_usage(const json &j, Message &out)
{
    const json *timings = (j.contains("timings") && j["timings"].is_object()) ? &j["timings"] : nullptr;
    const int cached =
        (timings != nullptr && (*timings).contains("cache_n") && (*timings)["cache_n"].is_number_integer())
            ? (*timings)["cache_n"].get<int>()
            : 0;

    if (j.contains("usage") && j["usage"].is_object())
    {
        const json &u = j["usage"];
        if (u.contains("prompt_tokens") && u["prompt_tokens"].is_number_integer())
            out.prompt_tokens = u["prompt_tokens"].get<int>();
        if (u.contains("completion_tokens") && u["completion_tokens"].is_number_integer())
            out.completion_tokens = u["completion_tokens"].get<int>();
        if (out.prompt_tokens >= 0 && out.completion_tokens >= 0)
            return;
    }

    if (j.contains("tokens_evaluated") && j["tokens_evaluated"].is_number_integer())
        out.prompt_tokens = j["tokens_evaluated"].get<int>() + cached;
    if (j.contains("tokens_predicted") && j["tokens_predicted"].is_number_integer())
        out.completion_tokens = j["tokens_predicted"].get<int>();

    if (timings != nullptr)
    {
        const json &t = *timings;
        if (out.prompt_tokens < 0 && t.contains("prompt_n") && t["prompt_n"].is_number_integer())
            out.prompt_tokens = t["prompt_n"].get<int>() + cached;
        if (out.completion_tokens < 0 && t.contains("predicted_n") && t["predicted_n"].is_number_integer())
            out.completion_tokens = t["predicted_n"].get<int>();
    }
}

} // namespace

std::string OpenAIChatCodec::encode_request(const std::vector<Message> &history, const RequestOptions &options)
{
    json req;
    req["model"] = options.model_id;
    req["temperature"] = options.temperature;
    req["top_p"] = options.top_p;
    req["stream"] = options.stream;
    if (!options.stop_sequences.empty())
        req["stop"] = options.stop_sequences;

    if (options.use_native_completion)
    {
        req["prompt"] = render_chatml_prompt(history);
        req["n_predict"] = options.max_tokens;
        if (!options.grammar.empty())
            req["grammar"] = options.grammar;
        return req.dump();
    }

    req["max_tokens"] = options.max_tokens;
    json messages = json::array();
    for (const auto &msg : history)
    {
        json m;
        m["role"] = msg.role;
        if (!msg.tool_call_id.empty())
            m["tool_call_id"] = msg.tool_call_id;
        if (!msg.tool_calls.empty())
        {
            m["content"] = nullptr;
            json tcs = json::array();
            for (const auto &tc : msg.tool_calls)
            {
                json t;
                t["id"] = tc.id;
                t["type"] = "function";
                t["function"] = {{"name", tc.name}, {"arguments", tc.arguments}};
                tcs.push_back(t);
            }
            m["tool_calls"] = tcs;
        }
        else
        {
            m["content"] = msg.content;
        }
        messages.push_back(m);
    }
    req["messages"] = messages;

    if (!options.tools_json.empty())
    {
        try
        {
            req["tools"] = json::parse(options.tools_json);
        }
        catch (const std::exception &)
        {
            // Malformed tools_json from the protocol layer -- omit rather
            // than send a broken request; the protocol's own tests catch this.
        }
    }
    return req.dump();
}

bool OpenAIChatCodec::decode_response(const std::string &body, Message &out, std::string &err)
{
    json j;
    try
    {
        j = json::parse(body);
    }
    catch (const std::exception &e)
    {
        err = std::string("invalid JSON: ") + e.what();
        return false;
    }

    if (j.contains("choices") && j["choices"].is_array() && !j["choices"].empty())
    {
        out.served_model = j.value("model", std::string());
        const json &choice = j["choices"].front();
        json msg = choice.value("message", json::object());

        out.role = msg.value("role", std::string("assistant"));
        // A reasoning model served through --jinja returns its thinking in a
        // separate field, NOT as <think> tags inside content: measured on
        // llama-server + Qwen3-4B-Thinking, content was the final answer alone
        // and reasoning_content held 799 bytes of deliberation. Read it here;
        // the <think>-in-content path (Agent::extract_think) stays for servers
        // that inline the tags, which Qwen2.5-Coder does.
        out.reasoning = msg.value("reasoning_content", std::string());
        out.finish_reason.clear();
        if (choice.contains("finish_reason") && choice["finish_reason"].is_string())
            out.finish_reason = choice["finish_reason"].get<std::string>();
        out.content.clear();
        if (msg.contains("content") && !msg["content"].is_null())
            out.content = msg["content"].is_string() ? msg["content"].get<std::string>() : msg["content"].dump();

        out.tool_calls.clear();
        if (msg.contains("tool_calls") && msg["tool_calls"].is_array())
            for (const auto &tc : msg["tool_calls"])
                out.tool_calls.push_back(tool_call_from_json(tc));
        read_token_usage(j, out);
        return true;
    }

    if (j.contains("content"))
    {
        // Native /completion shape (SPEC.md §6.3): llama.cpp reports a
        // max-token cutoff as "stopped_limit": true rather than an OpenAI
        // finish_reason, so normalise it to the same vocabulary.
        out.role = "assistant";
        out.content = j["content"].is_string() ? j["content"].get<std::string>() : j["content"].dump();
        out.tool_calls.clear();
        out.finish_reason = j.value("stopped_limit", false) ? "length" : "stop";
        read_token_usage(j, out);
        return true;
    }

    if (j.contains("error"))
    {
        err = j["error"].is_string() ? j["error"].get<std::string>() : j["error"].dump();
        return false;
    }

    err = "unrecognized response shape (no choices[], no content, no error)";
    return false;
}

// Folds ONE SSE chunk into `accumulator`, which the caller carries across the
// whole stream -- the function is called once per chunk and never sees the
// response as a whole. Every field is therefore additive or last-wins, and the
// message is only complete when the stream ends (SPEC.md §9.3).
bool OpenAIChatCodec::decode_stream_chunk(const std::string &chunk_json, Message &accumulator, std::string &err)
{
    json j;
    try
    {
        j = json::parse(chunk_json);
    }
    catch (const std::exception &e)
    {
        err = std::string("invalid JSON chunk: ") + e.what();
        return false;
    }

    if (j.contains("choices") && j["choices"].is_array() && !j["choices"].empty())
    {
        if (accumulator.served_model.empty())
            accumulator.served_model = j.value("model", std::string());
        const json &choice = j["choices"].front();
        if (choice.contains("delta"))
        {
            const json &delta = choice["delta"];
            if (delta.contains("role") && delta["role"].is_string())
                accumulator.role = delta["role"].get<std::string>();
            // Streamed reasoning arrives in its own field, chunk by chunk --
            // 206 of 210 chunks in the measured run. Accumulated separately so
            // the caller can show it on the think channel as it arrives
            // without it ever entering `content`, which is what the protocol
            // parser and the replayed history see.
            if (delta.contains("reasoning_content") && delta["reasoning_content"].is_string())
                accumulator.reasoning += delta["reasoning_content"].get<std::string>();
            if (delta.contains("content") && delta["content"].is_string())
                accumulator.content += delta["content"].get<std::string>();
            if (delta.contains("tool_calls") && delta["tool_calls"].is_array())
            {
                for (const auto &d : delta["tool_calls"])
                {
                    size_t idx = static_cast<size_t>(d.value("index", 0));
                    // The index comes straight off the wire and sizes an
                    // allocation, so it is bounded: at 96 bytes per ToolCall,
                    // an index of 1e6 would claim ~92 MiB and 1e9 would exhaust
                    // a 4 GB board. No real turn has 64 parallel calls.
                    if (idx >= kMaxToolCallsPerTurn)
                    {
                        err = "tool_call index " + std::to_string(idx) + " exceeds the maximum of " +
                              std::to_string(kMaxToolCallsPerTurn);
                        return false;
                    }
                    if (accumulator.tool_calls.size() <= idx)
                        accumulator.tool_calls.resize(idx + 1);
                    // Each field is accumulated the way the wire delivers it,
                    // which is why `name` and `arguments` are APPENDED rather
                    // than assigned: a streamed tool call arrives as
                    // fragments, with the name split across chunks and the
                    // arguments JSON built up a few characters at a time. `id`
                    // is assigned, because it arrives whole in the first chunk
                    // of its call and is repeated verbatim if it arrives
                    // again. Reading `+=` here as a bug is the easy mistake.
                    ToolCall &call = accumulator.tool_calls[idx];
                    if (d.contains("id") && d["id"].is_string())
                        call.id = d["id"].get<std::string>();
                    if (d.contains("function"))
                    {
                        const json &f = d["function"];
                        if (f.contains("name") && f["name"].is_string())
                            call.name += f["name"].get<std::string>();
                        if (f.contains("arguments"))
                        {
                            const json &a = f["arguments"];
                            call.arguments += a.is_string() ? a.get<std::string>() : a.dump();
                        }
                    }
                }
            }
        }
        if (choice.contains("finish_reason") && choice["finish_reason"].is_string())
            accumulator.finish_reason = choice["finish_reason"].get<std::string>();
        if (accumulator.role.empty())
            accumulator.role = "assistant";
        read_token_usage(j, accumulator);
        return true;
    }

    if (j.contains("content"))
    {
        if (accumulator.role.empty())
            accumulator.role = "assistant";
        accumulator.content += j["content"].is_string() ? j["content"].get<std::string>() : j["content"].dump();
        if (j.value("stopped_limit", false))
            accumulator.finish_reason = "length";
        read_token_usage(j, accumulator);
        return true;
    }

    err = "unrecognized stream chunk shape";
    return false;
}

} // namespace tinyca
