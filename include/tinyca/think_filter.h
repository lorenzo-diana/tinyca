// BSD 3-Clause License — see LICENSE at the repository root.
#pragma once

#include <functional>
#include <string>

#include "tinyca/message.h"

namespace tinyca
{

// Separating a model's reasoning from its answer when the reasoning arrives as
// <think> tags inside the text, rather than in its own `reasoning_content`
// field (SPEC.md §9's "Thinking" step). Qwen2.5-Coder inlines the tags;
// reasoning models served through --jinja use the separate field, which needs
// none of this.
//
// Lives in its own translation unit because it is a self-contained text
// transform with its own tests, and the agent loop is easier to read without a
// tag parser in the middle of it.

// Moves every <think>...</think> block out of a fully-assembled message's
// content into its reasoning field. An unterminated block is treated as
// reasoning through to the end of the text rather than risk feeding half a tag
// into the protocol parser. ALL blocks are extracted, not just the first: a
// model that emits two must not leave the second in the text the parser sees.
void extract_think(Message &msg);

// Splits a LIVE token stream into assistant-text and think-text channels for
// display (SPEC.md §15's /toggle_show_thinking), independent of the canonical
// accumulation in Message::content, which always gets the raw text. This is a
// side channel, not a second source of truth.
//
// The hard part is a tag split across chunks: a chunk ending in "<th" must not
// be emitted as text, because the next chunk may complete the tag. Such a
// prefix is held back until it either completes or is proven not to be a tag,
// which is why flush() exists -- at end of stream, a held-back prefix was just
// text after all (measured: "the answer is 42 <th" lost its last four bytes
// from the display before flush() was added).
class ThinkStreamSplitter
{
  public:
    ThinkStreamSplitter(std::function<void(const std::string &)> on_text,
                        std::function<void(const std::string &)> on_think);

    void feed(const std::string &chunk);
    void flush();

  private:
    // Drains whatever the buffer can be sure about, holding back only a
    // possible partial tag.
    void process();

    std::function<void(const std::string &)> on_text_;
    std::function<void(const std::string &)> on_think_;
    std::string buffer_;
    bool in_think_ = false;
};

} // namespace tinyca
