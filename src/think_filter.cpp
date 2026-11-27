// BSD 3-Clause License — see LICENSE at the repository root.
#include "tinyca/think_filter.h"

namespace tinyca
{

// Moves a <think>...</think> block out of a fully-assembled message's
// content into its reasoning field (SPEC.md §9's "Thinking" step). An
// unterminated <think> block is treated as reasoning through to the end of
// the text rather than risk feeding half a tag into the protocol parser.
// Every block is extracted, not just the first, and their contents are
// concatenated into `reasoning` -- a model that emits two <think> blocks must
// not leave the second one in the text handed to the protocol parser.
void extract_think(Message &msg)
{
    const size_t open_len = 7;  // strlen("<think>")
    const size_t close_len = 8; // strlen("</think>")
    while (true)
    {
        size_t start = msg.content.find("<think>");
        if (start == std::string::npos)
            return;
        size_t end = msg.content.find("</think>", start);
        if (end == std::string::npos)
        {
            // Unterminated: everything after the tag is reasoning. Stops here
            // rather than risk feeding half a tag to the protocol parser.
            msg.reasoning += msg.content.substr(start + open_len);
            msg.content = msg.content.substr(0, start);
            return;
        }
        msg.reasoning += msg.content.substr(start + open_len, end - (start + open_len));
        msg.content = msg.content.substr(0, start) + msg.content.substr(end + close_len);
    }
}

// Splits a live token stream into assistant-text and think-text channels
// for UI purposes (SPEC.md §15's /toggle_show_thinking), independent of the
// canonical accumulation in Message::content (which always gets the raw,
// untouched text -- this is a side channel, not a different source of truth).

ThinkStreamSplitter::ThinkStreamSplitter(std::function<void(const std::string &)> on_text,
                                         std::function<void(const std::string &)> on_think)
    : on_text_(std::move(on_text)), on_think_(std::move(on_think))
{
}

void ThinkStreamSplitter::feed(const std::string &delta)
{
    buffer_ += delta;
    process();
}

// Emits whatever is still held back, at end of stream. process() keeps a
// partial tag in the buffer in case the next chunk completes it; once
// there is no next chunk, holding it back would silently drop it.
void ThinkStreamSplitter::flush()
{
    if (buffer_.empty())
        return;
    const auto &sink = in_think_ ? on_think_ : on_text_;
    if (sink)
        sink(buffer_);
    buffer_.clear();
}

// How much of `s` can be emitted now without risking that a tag got
// split across two SSE chunks: if `s` ends with any proper prefix of
// `tag` (longest first), that prefix is held back in the buffer until
// the next chunk either completes the tag or proves it was literal text.
// Holds back at most tag.size()-1 bytes, so a stalled stream can leave
// up to 7 characters unshown until the next chunk or end of stream.
size_t safe_emit_length(const std::string &s, const std::string &tag)
{
    size_t max_hold = std::min(s.size(), tag.size() - 1);
    for (size_t hold = max_hold; hold > 0; --hold)
        if (tag.compare(0, hold, s, s.size() - hold, hold) == 0)
            return s.size() - hold;
    return s.size();
}

void ThinkStreamSplitter::process()
{
    while (true)
    {
        const std::string &open_tag = "<think>";
        const std::string &close_tag = "</think>";
        if (!in_think_)
        {
            size_t pos = buffer_.find(open_tag);
            if (pos == std::string::npos)
            {
                size_t safe_len = safe_emit_length(buffer_, open_tag);
                if (safe_len > 0 && on_text_)
                    on_text_(buffer_.substr(0, safe_len));
                buffer_.erase(0, safe_len);
                return;
            }
            if (pos > 0 && on_text_)
                on_text_(buffer_.substr(0, pos));
            buffer_.erase(0, pos + open_tag.size());
            in_think_ = true;
        }
        else
        {
            size_t pos = buffer_.find(close_tag);
            if (pos == std::string::npos)
            {
                size_t safe_len = safe_emit_length(buffer_, close_tag);
                if (safe_len > 0 && on_think_)
                    on_think_(buffer_.substr(0, safe_len));
                buffer_.erase(0, safe_len);
                return;
            }
            if (pos > 0 && on_think_)
                on_think_(buffer_.substr(0, pos));
            buffer_.erase(0, pos + close_tag.size());
            in_think_ = false;
        }
    }
}

} // namespace tinyca
