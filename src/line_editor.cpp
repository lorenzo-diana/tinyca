// BSD 3-Clause License — see LICENSE at the repository root.
#include "tinyca/line_editor.h"

#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <iostream>

#include "tinyca/appearance.h"
#include "tinyca/string_util.h"

namespace tinyca
{

bool KeyDecoder::feed(char byte, KeyEvent &out)
{
    out = KeyEvent();

    switch (state_)
    {
    case State::Ground:
        if (byte == '\x1b')
        {
            state_ = State::Escape;
            params_.clear();
            return false;
        }
        if (byte == '\r' || byte == '\n')
        {
            out.key = Key::Enter;
            return true;
        }
        if (byte == 127 || byte == 8)
        {
            out.key = Key::Backspace;
            return true;
        }
        if (byte == '\t')
        {
            out.key = Key::Tab;
            return true;
        }
        if (byte == 1) // Ctrl+A
        {
            out.key = Key::Home;
            return true;
        }
        if (byte == 5) // Ctrl+E
        {
            out.key = Key::End;
            return true;
        }
        if (byte == 21) // Ctrl+U
        {
            out.key = Key::KillToStart;
            return true;
        }
        if (byte == 23) // Ctrl+W
        {
            out.key = Key::KillWordBack;
            return true;
        }
        if (byte == 11) // Ctrl+K
        {
            out.key = Key::KillToEnd;
            return true;
        }
        if (byte == 4) // Ctrl+D
        {
            out.key = Key::Eof;
            return true;
        }
        if (byte >= 32 && byte < 127)
        {
            out.key = Key::Char;
            out.ch = byte;
            return true;
        }
        return false; // other control bytes are ignored outright

    case State::Escape:
        if (byte == '[' || byte == 'O') // CSI, or the SS3 form some terminals use
        {
            state_ = State::Bracket;
            return false;
        }
        // ESC followed by anything else: drop both, rather than letting the
        // next byte act as a command the user did not type.
        state_ = State::Ground;
        return false;

    case State::Bracket:
        // Parameter bytes: digits and the ';' separator that joins them.
        // Accepting ';' is not cosmetic -- a modified arrow is ESC[1;5C
        // (Ctrl+Right) or ESC[1;2D (Shift+Left), and treating ';' as the final
        // byte ended the sequence early and left "5C" / "2D" to be typed into
        // the line as ordinary characters.
        if ((byte >= '0' && byte <= '9') || byte == ';')
        {
            params_ += byte;
            return false;
        }
        state_ = State::Ground;
        switch (byte)
        {
        // A modifier does not change what the key means here: Ctrl+Right
        // moves right. Word-wise movement is not implemented, and moving by
        // one is a better answer than refusing the key.
        case 'A':
            out.key = Key::Up;
            return true;
        case 'B':
            out.key = Key::Down;
            return true;
        case 'C':
            out.key = Key::Right;
            return true;
        case 'D':
            out.key = Key::Left;
            return true;
        case 'H':
            out.key = Key::Home;
            return true;
        case 'F':
            out.key = Key::End;
            return true;
        case '~': {
            // The numeric forms: 1/7 Home, 4/8 End, 3 Delete. fn+Home and
            // fn+End produce these on keyboards without dedicated keys.
            //
            // Only the FIRST parameter identifies the key; anything after the
            // ';' is a modifier (Ctrl+Delete is ESC[3;5~), and comparing the
            // whole parameter string made every modified form Unknown.
            const std::string key_param = params_.substr(0, params_.find(';'));
            if (key_param == "1" || key_param == "7")
                out.key = Key::Home;
            else if (key_param == "4" || key_param == "8")
                out.key = Key::End;
            else if (key_param == "3")
                out.key = Key::Delete;
            else
                out.key = Key::Unknown;
            return true;
        }
        default:
            out.key = Key::Unknown;
            return true;
        }
    }
    return false;
}

void EditBuffer::insert(char c)
{
    text.insert(text.begin() + static_cast<long>(cursor), c);
    ++cursor;
}

void EditBuffer::backspace()
{
    if (cursor == 0)
        return;
    text.erase(cursor - 1, 1);
    --cursor;
}

void EditBuffer::erase_at()
{
    if (cursor >= text.size())
        return;
    text.erase(cursor, 1);
}

void EditBuffer::move_left()
{
    if (cursor > 0)
        --cursor;
}

void EditBuffer::move_right()
{
    if (cursor < text.size())
        ++cursor;
}

void EditBuffer::move_home()
{
    cursor = 0;
}

void EditBuffer::move_end()
{
    cursor = text.size();
}

void EditBuffer::kill_to_start()
{
    text.erase(0, cursor);
    cursor = 0;
}

void EditBuffer::kill_to_end()
{
    text.erase(cursor);
}

void EditBuffer::kill_word_back()
{
    // bash's Ctrl+W: skip any spaces immediately before the cursor, then
    // delete back to the space before the word. Skipping the spaces first is
    // what makes it useful at the end of "make -j4 " -- without it the first
    // press would only eat the trailing space.
    size_t start = cursor;
    while (start > 0 && text[start - 1] == ' ')
        --start;
    while (start > 0 && text[start - 1] != ' ')
        --start;
    text.erase(start, cursor - start);
    cursor = start;
}

void EditBuffer::set(const std::string &value)
{
    text = value;
    cursor = text.size();
}

void EditBuffer::clear()
{
    text.clear();
    cursor = 0;
}

void InputHistory::add(const std::string &line)
{
    reset_position();
    if (line.empty())
        return;
    // AUDIT NOTE: lines typed at the prompt cannot contain control bytes (the
    // decoder only accepts 32..126 as text), but seeded history comes from a
    // transcript file, which is not necessarily one TinyCA wrote. Recalling
    // such a line echoes it to the terminal, so a stray escape sequence would
    // be executed by it -- the check belongs here, where both sources meet.
    for (size_t i = 0; i < line.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(line[i]);
        if (c < 32 || c == 127)
            return;
    }
    if (!entries_.empty() && entries_.back() == line)
        return;
    entries_.push_back(line);
    position_ = entries_.size();
}

bool InputHistory::previous(EditBuffer &buffer)
{
    if (entries_.empty() || position_ == 0)
        return false;
    if (position_ == entries_.size())
    {
        // Stepping off the line being typed: keep it, so Down comes back to it.
        draft_ = buffer.text;
        draft_valid_ = true;
    }
    --position_;
    buffer.set(entries_[position_]);
    return true;
}

bool InputHistory::next(EditBuffer &buffer)
{
    if (position_ >= entries_.size())
        return false;
    ++position_;
    if (position_ == entries_.size())
    {
        buffer.set(draft_valid_ ? draft_ : std::string());
        return true;
    }
    buffer.set(entries_[position_]);
    return true;
}

void InputHistory::reset_position()
{
    position_ = entries_.size();
    draft_.clear();
    draft_valid_ = false;
}

LineEditor::LineEditor(std::vector<std::string> commands, std::vector<std::string> skill_names,
                       std::vector<std::string> session_names)
    : commands_(std::move(commands)), skill_names_(std::move(skill_names)), session_names_(std::move(session_names))
{
}

// Pre-loads lines the user typed in an earlier run of this session, so
// that after attaching to a session the up arrow walks the conversation that was
// restored instead of starting empty -- the restored history is on screen
// and in the model's context, so not having it under the arrow keys was
// the odd one out.
void LineEditor::seed_history(const std::vector<std::string> &lines)
{
    for (size_t i = 0; i < lines.size(); ++i)
        history_.add(lines[i]);
}

// Returns false on EOF (Ctrl+D on an empty line, or closed stdin).
//
// Raw mode is entered and restored inside this call, so the terminal is
// only ever raw while a line is being typed. There is no cancel key:
// SIGINT is blocked in every thread (ControlThread::start) and consumed by
// sigwait, so Ctrl+C typed at this prompt aborts no task -- it is the
// control thread's, and there is no task in flight while we are here.
bool LineEditor::read_line(const std::string &prompt, std::string &out)
{
    if (isatty(STDIN_FILENO) == 0)
    {
        std::cout << prompt;
        return static_cast<bool>(std::getline(std::cin, out));
    }

    termios orig;
    tcgetattr(STDIN_FILENO, &orig);
    termios raw = orig;
    raw.c_lflag &= ~(static_cast<unsigned long>(ICANON) | static_cast<unsigned long>(ECHO));
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);

    EditBuffer buffer;
    KeyDecoder decoder;
    view_start_ = 0; // a new line starts at its beginning, however the last one scrolled
    const size_t prompt_width = display_width(prompt);
    redraw(prompt, prompt_width, buffer);

    bool eof = false;
    while (true)
    {
        char c = 0;
        const ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n <= 0)
        {
            eof = true;
            break;
        }

        KeyEvent key;
        if (!decoder.feed(c, key))
            continue; // mid escape sequence

        if (key.key == Key::Enter)
        {
            std::cout << "\n";
            break;
        }
        if (key.key == Key::Eof && buffer.text.empty())
        {
            eof = true;
            break;
        }
        if (key.key == Key::Tab)
        {
            complete_in_place(prompt, prompt_width, buffer);
            continue;
        }
        if (!apply(key, buffer))
            continue; // nothing moved, nothing to redraw

        redraw(prompt, prompt_width, buffer);
    }

    tcsetattr(STDIN_FILENO, TCSANOW, &orig);
    out = buffer.text;
    history_.add(out);
    return !eof;
}

// Applies one key. Returns whether the line or the cursor moved, i.e.
// whether a redraw is needed.
bool LineEditor::apply(const KeyEvent &key, EditBuffer &buffer)
{
    switch (key.key)
    {
    case Key::Char:
        buffer.insert(key.ch);
        return true;
    case Key::Backspace:
        buffer.backspace();
        return true;
    case Key::Delete:
        buffer.erase_at();
        return true;
    case Key::Left:
        buffer.move_left();
        return true;
    case Key::Right:
        buffer.move_right();
        return true;
    case Key::Home:
        buffer.move_home();
        return true;
    case Key::End:
        buffer.move_end();
        return true;
    case Key::KillToStart:
        buffer.kill_to_start();
        return true;
    case Key::KillToEnd:
        buffer.kill_to_end();
        return true;
    case Key::KillWordBack:
        buffer.kill_word_back();
        return true;
    case Key::Up:
        return history_.previous(buffer);
    case Key::Down:
        return history_.next(buffer);
    default:
        return false;
    }
}

// Repaints the line: carriage return, prompt, text, erase to end of line,
// then place the cursor. Erasing matters -- after a backspace or a shorter
// history entry the old tail would otherwise stay on screen. The cursor
// column counts the prompt's VISIBLE width, so its colour codes do not
// push the cursor to the right.
// How wide the terminal is, for the one decision that needs it. Its own
// ioctl rather than a shared helper: the status bar asks for rows AND columns
// at draw time for a different purpose, and coupling the editor to the status
// bar for three lines of syscall would be the worse trade. 80 is the
// conventional answer when the terminal will not say.
size_t terminal_columns()
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
        return static_cast<size_t>(ws.ws_col);
    return 80;
}

void LineEditor::redraw(const std::string &prompt, size_t prompt_width, const EditBuffer &buffer)
{
    // One column is left unused: writing into the last one makes many
    // terminals wrap immediately, which is the very thing this avoids.
    const size_t columns = terminal_columns();
    const size_t room = columns > prompt_width + 1 ? columns - prompt_width - 1 : 1;

    const LineView view = visible_line(buffer.text.size(), buffer.cursor, room, view_start_);
    view_start_ = view.start;

    std::cout << "\r" << prompt << buffer.text.substr(view.start, view.length) << "\x1b[K\r";
    const size_t column = prompt_width + (buffer.cursor - view.start);
    if (column > 0)
        std::cout << "\x1b[" << column << "C";
    std::cout << std::flush;
}

void LineEditor::complete_in_place(const std::string &prompt, size_t prompt_width, EditBuffer &buffer)
{
    // Completion applies to the text before the cursor -- what is being
    // typed -- and leaves anything after it alone.
    const std::string typed = buffer.text.substr(0, buffer.cursor);
    const std::vector<std::string> matches = complete(typed);
    if (matches.size() == 1)
    {
        const std::string suffix = matches[0].substr(typed.size());
        for (size_t i = 0; i < suffix.size(); ++i)
            buffer.insert(suffix[i]);
    }
    else if (matches.size() > 1)
    {
        std::cout << "\n";
        for (const auto &m : matches)
            std::cout << m << "  ";
        std::cout << "\n";
    }
    redraw(prompt, prompt_width, buffer);
}

std::vector<std::string> LineEditor::complete(const std::string &line) const
{
    std::vector<std::string> candidates;
    const std::string rename_prefix = "/rename ";
    if (starts_with(line, rename_prefix))
    {
        const std::string typed = line.substr(rename_prefix.size());
        for (const auto &name : session_names_)
            if (starts_with(name, typed))
                candidates.push_back(rename_prefix + name);
        return candidates;
    }
    if (starts_with(line, "/"))
    {
        for (const auto &cmd : commands_)
            if (starts_with(cmd, line))
                candidates.push_back(cmd);
    }
    else if (starts_with(line, "show_skill:"))
    {
        const std::string prefix = "show_skill:";
        const std::string typed = line.substr(prefix.size());
        for (const auto &s : skill_names_)
            if (starts_with(s, typed))
                candidates.push_back(prefix + s);
    }
    return candidates;
}

LineView visible_line(size_t text_length, size_t cursor, size_t room, size_t previous_start)
{
    LineView view;
    if (room == 0)
        return view;

    view.start = previous_start > text_length ? 0 : previous_start;
    // Scroll only as far as it must: the cursor leaving one edge pulls the
    // window by exactly what is needed, so typing in the middle of a long line
    // does not make the text slide under the cursor.
    if (cursor < view.start)
        view.start = cursor;
    else if (cursor >= view.start + room)
        view.start = cursor - room + 1;

    view.length = text_length - view.start;
    if (view.length > room)
        view.length = room;
    return view;
}

size_t display_width(const std::string &text)
{
    return strip_escapes(text).size();
}

} // namespace tinyca
