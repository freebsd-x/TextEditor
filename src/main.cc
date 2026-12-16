// TextEditor.xapp — a plain-text editor built on xkit's MultilineTextInputWidget,
// which provides the editing model (caret, selection, click/drag, double- and
// triple-click, soft word-wrap, pixel-column Up/Down, undo/redo, Tab and
// auto-indent). This app adds files (New, Open, Save, Save As, drag-and-drop),
// find and replace, go to line, zoom, and the line:column status.
//
// The app is sandboxed: it can't open a path. Open and Save As ask the user through
// the shell's picker and get back one descriptor (xkit/file_dialog.h); the document
// keeps it, so Save needs no further asking. A file named on the command line is
// opened before the sandbox starts. Whatever goes wrong is said on screen.

#include "xkit/widget.h"
#include "xkit/application.h"
#include "xkit/file_dialog.h"
#include "xkit/dialog.h"
#include "shared/logger.h"
#include <algorithm>
#include <cctype>
#include <string>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <memory>
#include <vector>

using namespace fbx::xkit;
using namespace fbx::shared;
using fbx::xserver::UniqueFd;

// Reads a whole file through its descriptor; false (with errno) on failure.
static bool readAll(int fd, std::string& out) {
    constexpr size_t kLimit = 16 * 1024 * 1024;   // this editor holds it all in one widget
    out.clear();
    char buf[65536];
    for (off_t off = 0;;) {
        ssize_t n = ::pread(fd, buf, sizeof(buf), off);
        if (n < 0) { if (errno == EINTR) continue; return false; }
        if (n == 0) return true;
        out.append(buf, static_cast<size_t>(n));
        off += n;
        if (out.size() > kLimit) { errno = EFBIG; return false; }
    }
}

// Replaces a file's contents: the new text first, then the old tail goes, then it
// is on disk. Each step is checked — "Saved" must be true.
static bool writeAll(int fd, const std::string& text) {
    size_t off = 0;
    while (off < text.size()) {
        ssize_t n = ::pwrite(fd, text.data() + off, text.size() - off, static_cast<off_t>(off));
        if (n < 0) { if (errno == EINTR) continue; return false; }
        off += static_cast<size_t>(n);
    }
    return ::ftruncate(fd, static_cast<off_t>(text.size())) == 0 && ::fsync(fd) == 0;
}

static std::string baseName(const std::string& p) {
    auto slash = p.rfind('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}
static std::string dirName(const std::string& p) {
    auto slash = p.rfind('/');
    return slash == std::string::npos || slash == 0 ? std::string{} : p.substr(0, slash);
}

namespace {
struct Document {
    UniqueFd    fd;
    std::string path;
    bool        writable = false;
    bool        edited = false;
    bool        loading = false;   // setText from a file isn't an edit
};

// Find, case-insensitive unless asked (ASCII letters; other bytes as they are).
char fold(char c, bool match_case) {
    return match_case ? c : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}
bool matchAt(const std::string& t, std::size_t i, const std::string& q, bool match_case) {
    if (i + q.size() > t.size()) return false;
    for (std::size_t k = 0; k < q.size(); ++k)
        if (fold(t[i + k], match_case) != fold(q[k], match_case)) return false;
    return true;
}
// The next match at or after `from` (wrapping round), or the last one before it.
std::size_t findFrom(const std::string& t, const std::string& q, std::size_t from, bool forward, bool match_case) {
    if (q.empty() || q.size() > t.size()) return std::string::npos;
    const std::size_t last = t.size() - q.size();
    from = std::min(from, last + 1);
    if (forward) {
        for (std::size_t i = from; i <= last; ++i) if (matchAt(t, i, q, match_case)) return i;
        for (std::size_t i = 0; i < from && i <= last; ++i) if (matchAt(t, i, q, match_case)) return i;
    } else {
        for (std::size_t i = from; i-- > 0;) if (i <= last && matchAt(t, i, q, match_case)) return i;
        for (std::size_t i = last + 1; i-- > from;) if (matchAt(t, i, q, match_case)) return i;
    }
    return std::string::npos;
}
std::size_t countMatches(const std::string& t, const std::string& q, bool match_case) {
    if (q.empty()) return 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i + q.size() <= t.size();)
        if (matchAt(t, i, q, match_case)) { ++n; i += q.size(); } else ++i;
    return n;
}
// The 1-based line and column (in characters) of byte i.
std::pair<std::size_t, std::size_t> lineCol(const std::string& t, std::size_t i) {
    i = std::min(i, t.size());
    std::size_t line = 1, ls = 0;
    for (std::size_t k = 0; k < i; ++k) if (t[k] == '\n') { ++line; ls = k + 1; }
    std::size_t col = 1;
    for (std::size_t k = ls; k < i; ++k) if ((static_cast<unsigned char>(t[k]) & 0xC0) != 0x80) ++col;
    return {line, col};
}
// Where 1-based line n starts (the last line's start past the end).
std::size_t lineStart(const std::string& t, std::size_t n) {
    std::size_t at = 0;
    for (std::size_t line = 1; line < n; ++line) {
        const std::size_t nl = t.find('\n', at);
        if (nl == std::string::npos) break;
        at = nl + 1;
    }
    return at;
}
std::size_t lineCount(const std::string& t) {
    return 1 + static_cast<std::size_t>(std::count(t.begin(), t.end(), '\n'));
}

constexpr float kBaseFont = 13.0f;

std::shared_ptr<ButtonWidget> button(const std::string& label, std::function<void()> on) {
    auto b = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(label, 13.0f), std::move(on));
    b->setPadding(8);
    return b;
}
}  // namespace

int main(int argc, char* argv[]) {
    Logger::init("texteditor");
    LOG_INFO("Starting Text Editor...");

    // Parse --open <path> (sent by xshell via file association).
    std::string initial_file;
    for (int i = 1; i < argc - 1; ++i)
        if (std::strcmp(argv[i], "--open") == 0) { initial_file = argv[i + 1]; break; }

    auto editor = std::make_shared<MultilineTextInputWidget>();
    editor->setFontSize(kBaseFont);
    editor->setPlaceholder("Type here…");
    editor->setAutofocus(true);
    editor->setTabText("    ");
    editor->setAutoIndent(true);

    auto doc = std::make_shared<Document>();

    auto name_label = std::make_shared<TextWidget>("Untitled", 13.0f);
    name_label->setFlexGrow(1.0f);
    auto status = std::make_shared<TextWidget>("", 12.0f);

    auto say = [status](const std::string& text, bool bad = false) {
        status->setText(text);
        status->setColor(bad ? Color{0.95f, 0.45f, 0.35f, 1.0f} : Color{0.6f, 0.75f, 0.6f, 1.0f});
    };
    auto show_name = [doc, name_label]() {
        std::string n = doc->path.empty() ? "Untitled" : baseName(doc->path);
        if (!doc->path.empty() && !doc->writable) n += " (read-only)";
        name_label->setText((doc->edited ? "* " : "") + n);
        XApplication::setTitle((doc->edited ? "* " : "") + n + " — Text Editor");
    };

    // ── Status bar: where the caret is, the size, the zoom ───────────────────
    auto where_label = std::make_shared<TextWidget>("Ln 1, Col 1", 12.0f);
    where_label->setFlexGrow(1.0f);
    where_label->setColor({0.65f, 0.65f, 0.7f, 1.0f});
    auto size_label = std::make_shared<TextWidget>("", 12.0f);
    size_label->setColor({0.65f, 0.65f, 0.7f, 1.0f});
    auto show_where = [editor, where_label, size_label]() {
        const auto& t = editor->text();
        const auto c = editor->caret();
        auto [line, col] = lineCol(t, c.cursor);
        std::string s = "Ln " + std::to_string(line) + ", Col " + std::to_string(col);
        if (c.anchor != c.cursor) {
            const auto b = std::min(c.anchor, c.cursor), e = std::max(c.anchor, c.cursor);
            std::size_t chars = 0;
            for (std::size_t k = b; k < e; ++k) if ((static_cast<unsigned char>(t[k]) & 0xC0) != 0x80) ++chars;
            s += "  (" + std::to_string(chars) + " selected)";
        }
        where_label->setText(s);
        const int zoom = static_cast<int>(std::lround(editor->fontSize() / kBaseFont * 100.0f));
        size_label->setText(std::to_string(lineCount(t)) + " lines   " + std::to_string(zoom) + "%");
    };
    editor->setOnCaret([show_where](MultilineTextInputWidget::Caret) { show_where(); });
    editor->setOnChanged([doc, show_name, say, show_where](const std::string&) {
        show_where();
        if (doc->loading || doc->edited) return;
        doc->edited = true;
        show_name();
        say("");
    });
    auto zoom = [editor, show_where](int step) {
        float fs = step == 0 ? kBaseFont : editor->fontSize() + static_cast<float>(step);
        editor->setFontSize(std::clamp(fs, 8.0f, 48.0f));
        show_where();
    };

    // Take text as the document (a file's, or none for a new one).
    auto take = [doc, editor, show_name, say, show_where](const std::string& content) {
        doc->loading = true;
        editor->setText(content);
        editor->select(0, 0);
        doc->loading = false;
        doc->edited = false;
        show_name();
        say(doc->path.empty() || doc->writable ? "" : "Read-only: Save As keeps your changes elsewhere");
        show_where();
    };
    // Take a descriptor as the document, reading what it holds.
    auto adopt = [doc, take, say](UniqueFd fd, const std::string& path) {
        const int flags = ::fcntl(fd.get(), F_GETFL);
        std::string content;
        if (flags < 0 || !readAll(fd.get(), content)) {
            say("Couldn't open " + baseName(path) + ": " + std::strerror(errno), true);
            return false;
        }
        doc->fd = std::move(fd);
        doc->path = path;
        doc->writable = (flags & O_ACCMODE) != O_RDONLY;
        take(content);
        return true;
    };

    auto write_doc = [doc, editor, show_name, say]() {
        if (writeAll(doc->fd.get(), editor->text())) {
            doc->edited = false;
            show_name();
            say("Saved");
            LOG_INFO("Saved '{}'", doc->path);
            return true;
        }
        say("Couldn't save " + baseName(doc->path) + ": " + std::strerror(errno), true);
        return false;
    };
    using Then = std::function<void()>;

    // Before what would drop unsaved changes: ask first.
    auto unless_unsaved = [doc](std::function<void()> then) {
        if (!doc->edited) { then(); return; }
        const std::string n = doc->path.empty() ? "Untitled" : baseName(doc->path);
        Dialog::confirm("Discard changes?", n + " has changes that aren't saved.", "Discard", std::move(then));
    };

    auto open_picker = [adopt, say](const std::string& dir) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        XFileDialog::pickToOpen(*bus, "Open", dir, [adopt, say](XFileDialog::Picked p) {
            if (p.cancelled) return;
            if (!p.fd) { say("Couldn't open that file: " + p.error, true); return; }
            (void)adopt(std::move(p.fd), p.path);
        });
    };
    auto open_doc = [doc, unless_unsaved, open_picker](const std::string& dir) {
        unless_unsaved([open_picker, dir]() { open_picker(dir); });
    };
    auto new_doc = [doc, take, unless_unsaved]() {
        unless_unsaved([doc, take]() {
            doc->fd = UniqueFd();
            doc->path.clear();
            doc->writable = false;
            take("");
        });
    };
    // Each takes what to do once the text is saved (closing the window, say).
    auto save_as = [doc, write_doc, say](Then then = nullptr) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        XFileDialog::pickToSave(*bus, "Save As", dirName(doc->path), [doc, write_doc, say, then](XFileDialog::Picked p) {
            if (p.cancelled) return;
            if (!p.fd) { say("Couldn't save there: " + p.error, true); return; }
            doc->fd = std::move(p.fd);
            doc->path = p.path;
            doc->writable = true;
            if (write_doc() && then) then();
        });
    };
    auto save = [doc, write_doc, save_as](Then then = nullptr) {
        if (doc->fd && doc->writable) { if (write_doc() && then) then(); }
        else save_as(then);
    };

    // Closing the window with unsaved changes asks first.
    XApplication::setOnCloseRequest([doc, save]() {
        if (!doc->edited) { XApplication::closeWindow(); return; }
        const std::string n = doc->path.empty() ? "Untitled" : baseName(doc->path);
        Dialog::show("Save changes to " + n + "?", "Your changes are lost if you don't save them.", {
            {"Don't Save", []() { XApplication::closeWindow(); }},
            {"Cancel", nullptr},
            {"Save", [save]() { save([]() { XApplication::closeWindow(); }); }, true},
        });
    });

    // ── Find and replace bar (Ctrl+F, Ctrl+H), go-to-line bar (Ctrl+G) ───────
    auto find_input = std::make_shared<TextInputWidget>();
    find_input->setPlaceholder("Find");
    find_input->setFontSize(13.0f);
    find_input->setFixedSize(220, 0);
    find_input->setAutofocus(true);   // when the bar comes up (focus() reaches it once it's there)
    auto replace_input = std::make_shared<TextInputWidget>();
    replace_input->setPlaceholder("Replace with");
    replace_input->setFontSize(13.0f);
    replace_input->setFixedSize(220, 0);
    auto found_label = std::make_shared<TextWidget>("", 12.0f);
    found_label->setColor({0.65f, 0.65f, 0.7f, 1.0f});
    auto match_case = std::make_shared<bool>(false);

    // Select the next (or previous) match from the caret; say how many there are.
    auto find = [editor, find_input, found_label, match_case](bool forward, bool from_selection_start) {
        const auto& t = editor->text();
        const std::string& q = find_input->text();
        if (q.empty()) { found_label->setText(""); return false; }
        const auto c = editor->caret();
        const std::size_t b = std::min(c.anchor, c.cursor), e = std::max(c.anchor, c.cursor);
        const std::size_t from = forward ? (from_selection_start ? b : e) : b;
        const std::size_t at = findFrom(t, q, from, forward, *match_case);
        if (at == std::string::npos) {
            found_label->setText("Not found");
            found_label->setColor({0.95f, 0.45f, 0.35f, 1.0f});
            return false;
        }
        editor->select(at, at + q.size());
        found_label->setText(std::to_string(countMatches(t, q, *match_case)) + " found");
        found_label->setColor({0.65f, 0.65f, 0.7f, 1.0f});
        return true;
    };
    find_input->setOnChanged([find](const std::string&) { (void)find(true, true); });
    find_input->setOnSubmit([find](const std::string&) { (void)find(true, false); });
    // Replace the selected match, then select the next one.
    auto replace_one = [editor, find_input, replace_input, match_case, find]() {
        const auto& q = find_input->text();
        const auto c = editor->caret();
        const std::size_t b = std::min(c.anchor, c.cursor), e = std::max(c.anchor, c.cursor);
        if (!q.empty() && e - b == q.size() && matchAt(editor->text(), b, q, *match_case))
            editor->replaceRange(b, e, replace_input->text());
        (void)find(true, false);
    };
    auto replace_all = [editor, find_input, replace_input, match_case, found_label]() {
        const std::string q = find_input->text();
        if (q.empty()) return;
        const std::string& t = editor->text();
        std::string out;
        std::size_t n = 0, i = 0;
        while (i < t.size()) {
            if (matchAt(t, i, q, *match_case)) { out += replace_input->text(); i += q.size(); ++n; }
            else out += t[i++];
        }
        if (n == 0) { found_label->setText("Not found"); return; }
        editor->replaceRange(0, t.size(), out);   // one edit: one undo puts it all back
        found_label->setText("Replaced " + std::to_string(n));
    };
    replace_input->setOnSubmit([replace_one](const std::string&) { replace_one(); });

    auto case_btn = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>("Aa", 13.0f), nullptr);
    case_btn->setPadding(8);
    case_btn->setOnPressed([match_case, case_btn, find]() {
        *match_case = !*match_case;
        case_btn->setBackgroundColor(*match_case ? Color{0.25f, 0.4f, 0.7f, 1.0f} : Color{0.18f, 0.18f, 0.22f, 1.0f});
        (void)find(true, true);
    });
    case_btn->setBackgroundColor({0.18f, 0.18f, 0.22f, 1.0f});

    auto find_bar = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{});
    auto replace_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        replace_input, std::make_shared<Spacer>(6, 1),
        button("Replace", replace_one), std::make_shared<Spacer>(4, 1),
        button("All", replace_all)});
    replace_row->setCrossAxisAlignment(CrossAxisAlignment::Center);

    auto goto_input = std::make_shared<TextInputWidget>();
    goto_input->setPlaceholder("Line");
    goto_input->setFontSize(13.0f);
    goto_input->setFixedSize(120, 0);
    goto_input->setAutofocus(true);
    auto go_to = [editor, goto_input]() {
        const std::string& s = goto_input->text();
        std::size_t n = 0;
        for (char ch : s) if (ch >= '0' && ch <= '9') n = std::min<std::size_t>(n * 10 + (ch - '0'), 100000000);
        if (n == 0) return;
        const auto& t = editor->text();
        const std::size_t at = lineStart(t, std::min(n, lineCount(t)));
        editor->select(at, at);
        editor->focus();
    };
    goto_input->setOnSubmit([go_to](const std::string&) { go_to(); });
    auto goto_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        std::make_shared<TextWidget>("Go to line", 13.0f), std::make_shared<Spacer>(6, 1),
        goto_input, std::make_shared<Spacer>(6, 1), button("Go", go_to)});
    goto_row->setCrossAxisAlignment(CrossAxisAlignment::Center);

    auto find_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        find_input, std::make_shared<Spacer>(6, 1),
        button("‹", [find]() { (void)find(false, false); }), std::make_shared<Spacer>(4, 1),
        button("›", [find]() { (void)find(true, false); }), std::make_shared<Spacer>(4, 1),
        case_btn, std::make_shared<Spacer>(8, 1), found_label});
    find_row->setCrossAxisAlignment(CrossAxisAlignment::Center);

    // The bar's rows are put in and taken out (a hidden child would still take
    // its room in a flex layout).
    auto close_bars = std::make_shared<std::function<void()>>();
    auto bar_body = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{});
    bar_body->setFlexGrow(1.0f);
    find_bar->addChild(bar_body);
    find_bar->addChild(std::make_shared<Spacer>(8, 1));
    find_bar->addChild(button("×", [close_bars]() { (*close_bars)(); }));
    find_bar->setBackgroundColor({0.1f, 0.1f, 0.14f, 1.0f});
    find_bar->setPadding(8);
    auto bar_slot = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{});
    auto bar_open = std::make_shared<bool>(false);

    enum class Bar { Find, Replace, GoTo };
    auto open_bar = [find_bar, bar_body, bar_slot, bar_open, find_row, replace_row, goto_row, find_input, goto_input,
                     editor](Bar which) {
        bar_body->clearChildren();
        if (which == Bar::GoTo) {
            bar_body->addChild(goto_row);
        } else {
            bar_body->addChild(find_row);
            if (which == Bar::Replace) {
                bar_body->addChild(std::make_shared<Spacer>(1, 6));
                bar_body->addChild(replace_row);
            }
        }
        if (!*bar_open) { bar_slot->addChild(find_bar); *bar_open = true; }
        if (which == Bar::GoTo) { goto_input->setText(""); goto_input->focus(); return; }
        // The selection (one line of it) is what to find.
        const auto c = editor->caret();
        const std::size_t b = std::min(c.anchor, c.cursor), e = std::max(c.anchor, c.cursor);
        const std::string sel = editor->text().substr(b, e - b);
        if (!sel.empty() && sel.find('\n') == std::string::npos) find_input->setText(sel);
        find_input->focus();
        find_input->selectAll();
    };
    *close_bars = [bar_slot, bar_open, editor]() {
        bar_slot->clearChildren();
        *bar_open = false;
        editor->focus();
    };

    // ── Toolbar ───────────────────────────────────────────────────────────────
    auto toolbar = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        name_label,
        std::make_shared<Spacer>(8, 1),
        status,
        std::make_shared<Spacer>(8, 1),
        button("New", new_doc),
        std::make_shared<Spacer>(4, 1),
        button("Open", [open_doc, doc]() { open_doc(dirName(doc->path)); }),
        std::make_shared<Spacer>(4, 1),
        button("Save", [save]() { save(); }),
        std::make_shared<Spacer>(4, 1),
        button("Save As", [save_as]() { save_as(); }),
        std::make_shared<Spacer>(4, 1),
        button("Find", [open_bar]() { open_bar(Bar::Find); })
    });
    toolbar->setBackgroundColor({0.1f, 0.1f, 0.14f, 1.0f});
    toolbar->setPadding(8);
    toolbar->setCrossAxisAlignment(CrossAxisAlignment::Center);

    auto status_bar = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{where_label, size_label});
    status_bar->setBackgroundColor({0.1f, 0.1f, 0.14f, 1.0f});
    status_bar->setPadding(6);

    // ── Editor area ───────────────────────────────────────────────────────────
    auto scroll = std::make_shared<ScrollViewWidget>(editor);
    scroll->setFlexGrow(1.0f);

    auto layout = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{
        toolbar,
        bar_slot,
        std::make_shared<Spacer>(1, 2),
        scroll,
        status_bar
    });
    layout->setBackgroundColor({0.07f, 0.07f, 0.09f, 1.0f});
    show_where();

    return XApplication::Run(layout, "/tmp/freebsdx.sock", false, false,
        [doc, initial_file, adopt, say, save, save_as, open_doc, new_doc, open_bar, close_bars,
         bar_open, find, zoom, show_name, unless_unsaved](XBusClient&) {
            show_name();

            // This runs before the sandbox starts, the one moment a path can be opened.
            if (!initial_file.empty()) {
                int fd = ::open(initial_file.c_str(), O_RDWR | O_CLOEXEC);
                if (fd < 0 && (errno == EACCES || errno == EROFS || errno == EPERM))
                    fd = ::open(initial_file.c_str(), O_RDONLY | O_CLOEXEC);
                if (fd < 0)
                    say("Couldn't open " + baseName(initial_file) + ": " + std::strerror(errno), true);
                else if (adopt(UniqueFd(fd), initial_file))
                    LOG_INFO("Opened file: {}", initial_file);
            }

            // Shortcuts, handled before the focused field so it doesn't swallow them
            // (evdev keycodes; modifiers bit 2 = Ctrl, 1 = Shift).
            XApplication::setOnShortcut(
                [doc, save, save_as, open_doc, new_doc, open_bar, close_bars, bar_open, find, zoom](const InputMessage& e) -> bool {
                    if (e.type_ != InputEventType::KeyPress || e.value_b_ == 0) return false;
                    const bool ctrl = e.modifiers_ & 2, shift = e.modifiers_ & 1;
                    const int kc = e.value_a_;
                    if (kc == 1 && *bar_open) { (*close_bars)(); return true; }        // Esc
                    if (kc == 61 && !ctrl) { (void)find(!shift, false); return true; }             // F3, Shift+F3
                    if (!ctrl) return false;
                    switch (kc) {
                        case 31: shift ? save_as() : save(); return true;                           // S
                        case 24: open_doc(dirName(doc->path)); return true;                         // O
                        case 49: new_doc(); return true;                                            // N
                        case 33: open_bar(Bar::Find); return true;                                  // F
                        case 35: open_bar(Bar::Replace); return true;                               // H
                        case 34: open_bar(Bar::GoTo); return true;                                  // G
                        case 13: case 78: zoom(+1); return true;                                    // = / keypad +
                        case 12: case 74: zoom(-1); return true;                                    // - / keypad -
                        case 11: case 82: zoom(0); return true;                                     // 0
                        default: return false;
                    }
                });

            // A file dragged out of Files comes open. From elsewhere it's a name the
            // sandbox can't open, so the picker opens at its folder to confirm it.
            XApplication::setOnDrop("text/uri-list",
                [open_doc, adopt, unless_unsaved](float /*x*/, float /*y*/, const std::string& data) {
                    std::string p = data;
                    if (p.starts_with("file://")) p = p.substr(7);
                    while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' '))
                        p.pop_back();
                    if (p.empty()) return;
                    // (Shared: there may be a question about unsaved changes first.)
                    auto fd = std::make_shared<UniqueFd>(XApplication::takeDroppedFile());
                    if (*fd) unless_unsaved([adopt, fd, p]() { (void)adopt(std::move(*fd), p); });
                    else open_doc(dirName(p));
                });
        });
}
