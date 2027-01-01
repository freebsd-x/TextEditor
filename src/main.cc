// TextEditor.xapp — a plain-text editor built on xkit's MultilineTextInputWidget,
// which provides the editing model (caret, selection, click/drag, double- and
// triple-click, soft word-wrap, pixel-column Up/Down, undo/redo, Tab and
// auto-indent) plus line numbers, unwrapped lines and colours. This app adds files
// (New, Open, Save, Save As, drag-and-drop), each in a tab, find and replace, go to
// line, zoom, and the line:column status.
//
// There is one text field. The tab shown has its text, caret and undo in it; the
// others keep theirs (Document::kept), and changing tabs swaps them.
//
// The app is sandboxed: it can't open a path. Open and Save As ask the user through
// the shell's picker and get back one descriptor (xkit/file_dialog.h); the document
// keeps it, so Save needs no further asking. A file named on the command line is
// opened before the sandbox starts. Whatever goes wrong is said on screen.

#include "korean_text.h"
#include "wide_text.h"

#include "xkit/translator.h"
#include "xkit/line_ends.h"
#include "xkit/widget.h"
#include "xkit/app_settings.h"
#include "xkit/kept_aside.h"
#include "xkit/application.h"
#include "xkit/file_dialog.h"
#include "xkit/dialog.h"
#include "xkit/syntax.h"
#include "xkit/print.h"
#include "xkit/open_files.h"
#include "shared/logger.h"
#include "shared/letter_case.h"
#include <algorithm>
#include <cctype>
#include <functional>
#include <string>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <chrono>
#include <memory>
#include <utility>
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
    bool        korean = false;    // the file is in the older Korean encoding, and stays so
    bool        dos = false;       // its lines end as Windows ends them, and stay so
    widetext::Order wide = widetext::Order::None;   // or in UTF-16, with its bytes in this order
    // What's on the disk (for a new one: nothing), to know it again after Undo.
    std::size_t saved_size = 0, saved_hash = std::hash<std::string>{}("");
    void isSaved(const std::string& t) { saved_size = t.size(); saved_hash = std::hash<std::string>{}(t); edited = false; }
    [[nodiscard]] bool differs(const std::string& t) const { return t.size() != saved_size || std::hash<std::string>{}(t) != saved_hash; }
    // The file as this editor left it (or found it): another program may write to it, or put
    // a new one in its place, and then `fd` is the old one, which nobody can open any more.
    struct stat left{};
    bool        left_known = false;
    void leave() { left_known = fd && ::fstat(fd.get(), &left) == 0; }
    enum class OnDisk { Same, Changed, Gone };
    [[nodiscard]] OnDisk onDisk() const {
        struct stat now{};
        if (!left_known || ::fstat(fd.get(), &now) != 0) return OnDisk::Same;
        if (now.st_nlink == 0) return OnDisk::Gone;
        return now.st_size != left.st_size || now.st_mtim.tv_sec != left.st_mtim.tv_sec || now.st_mtim.tv_nsec != left.st_mtim.tv_nsec
                   ? OnDisk::Changed : OnDisk::Same;
    }
    // What the file says, of what was read from it.
    [[nodiscard]] std::string textOf(std::string file) {
        auto text = widetext::read(file);
        wide = text ? widetext::orderOf(file) : widetext::Order::None;
        korean = false;
        if (!text) korean = (text = koreantext::read(file)).has_value();
        if (text) file = std::move(*text);
        dos = fbx::xkit::takeDosEnds(file);
        return file;
    }
    bool        told_gone = false;
    bool        dropped = false;   // "Don't Save", while the window is closing
    Aside       aside;             // its copy, while it isn't saved
    std::string lost_name, lost_place;   // brought back from one: what it was called, and where that was
    [[nodiscard]] std::string encoding() const {
        return std::string(korean ? "k" : "") + (dos ? "d" : "") + (wide == widetext::Order::None ? "" : "w" + std::to_string(static_cast<int>(wide)));
    }
    void lost(const Unsaved& u) {
        lost_name = u.name, lost_place = u.place;
        korean = u.note.find('k') != std::string::npos;
        dos = u.note.find('d') != std::string::npos;
        for (const auto o : {widetext::Order::Little, widetext::Order::Big}) if (u.note.find("w" + std::to_string(static_cast<int>(o))) != std::string::npos) wide = o;
        saved_size = std::string::npos;          // (nothing is the saved one)
        edited = true;
    }
    // Where Save As begins: there, with its name.
    [[nodiscard]] std::string suggested() const { return lost_name.empty() ? dirName(path) : lost_place + "/" + "/" + lost_name; }
    syntax::Language language = syntax::Language::None;
    MultilineTextInputWidget::Session kept;   // while another tab shows
    [[nodiscard]] std::string name() const {
        if (!path.empty()) return baseName(path);
        return lost_name.empty() ? fbx::xkit::tr("Untitled") : fbx::xkit::trf("{0} (recovered)", {lost_name});
    }
};
using DocumentPtr = std::shared_ptr<Document>;
struct Tabs {
    std::vector<DocumentPtr> docs;
    std::size_t active = 0;
    [[nodiscard]] const DocumentPtr& current() const { return docs[active]; }
    [[nodiscard]] std::size_t indexOf(const DocumentPtr& d) const {   // docs.size(): closed since
        return static_cast<std::size_t>(std::find(docs.begin(), docs.end(), d) - docs.begin());
    }
};

// A name cut short (between characters) if it's longer than that. The window's title
// has all of it.
std::string shortened(std::string n, std::size_t most) {
    if (n.size() > most) {
        std::size_t e = most;
        while (e > 0 && (static_cast<unsigned char>(n[e]) & 0xC0) == 0x80) --e;
        n = n.substr(0, e) + "…";
    }
    return n;
}
std::string tabTitle(const Document& d) { return (d.edited ? "* " : "") + shortened(d.name(), 24); }

// Find, case-insensitive unless asked: both texts are given through this. (As long as they were.)
std::string cased(const std::string& s, bool match_case) { return match_case ? s : lowerCase(s); }
bool matchAt(const std::string& t, std::size_t i, const std::string& q) { return t.compare(i, q.size(), q) == 0; }
// The next match at or after `from` (wrapping round), or the last one before it.
std::size_t findFrom(const std::string& t, const std::string& q, std::size_t from, bool forward) {
    if (q.empty() || q.size() > t.size()) return std::string::npos;
    const std::size_t last = t.size() - q.size();
    from = std::min(from, last + 1);
    if (forward) {
        for (std::size_t i = from; i <= last; ++i) if (matchAt(t, i, q)) return i;
        for (std::size_t i = 0; i < from && i <= last; ++i) if (matchAt(t, i, q)) return i;
    } else {
        for (std::size_t i = from; i-- > 0;) if (i <= last && matchAt(t, i, q)) return i;
        for (std::size_t i = last + 1; i-- > from;) if (matchAt(t, i, q)) return i;
    }
    return std::string::npos;
}
std::size_t countMatches(const std::string& t, const std::string& q) {
    if (q.empty()) return 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i + q.size() <= t.size();)
        if (matchAt(t, i, q)) { ++n; i += q.size(); } else ++i;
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
    auto b = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(fbx::xkit::tr(label), textSize(TextRole::Body)), std::move(on));
    b->setPadding(8);
    return b;
}
}  // namespace

int main(int argc, char* argv[]) {
    Logger::init("texteditor");
    koreantext::prepare();
    LOG_INFO("Starting Text Editor...");

    // Parse --open <path> (sent by xshell via file association).
    const std::vector<std::string> initial_files = fbx::xkit::OpenFilesNow::from(argc, argv).files;

    auto editor = std::make_shared<MultilineTextInputWidget>();
    editor->setFontSize(kBaseFont);
    editor->setPlaceholder(fbx::xkit::tr("Type here…"));
    editor->setAutofocus(true);
    editor->setTabText("    ");
    editor->setAutoIndent(true);
    editor->setLineNumbers(true);

    auto tabs = std::make_shared<Tabs>();
    tabs->docs.push_back(std::make_shared<Document>());
    auto tab_strip = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{});
    auto show_tab = std::make_shared<std::function<void(std::size_t)>>();
    auto close_tab = std::make_shared<std::function<void(std::size_t)>>();

    auto name_label = std::make_shared<TextWidget>(fbx::xkit::tr("Untitled"), textSize(TextRole::Body));
    name_label->setFlexGrow(1.0f);
    auto status = std::make_shared<TextWidget>("", textSize(TextRole::Body));

    auto say = [status](const std::string& text, bool bad = false) {
        status->setText(fbx::xkit::tr(text));
        status->setColor(bad ? ThemeRole::Danger : ThemeRole::Success);
    };
    // The current name, and the tabs (one bar each, so that many wrap onto more rows).
    auto show_name = [tabs, name_label, tab_strip, show_tab, close_tab]() {
        const Document& doc = *tabs->current();
        std::string n = doc.name();
        if (!doc.path.empty() && !doc.writable) n += " " + fbx::xkit::tr("(read-only)");
        name_label->setText((doc.edited ? "* " : "") + shortened(doc.name(), 32) + (!doc.path.empty() && !doc.writable ? " " + fbx::xkit::tr("(read-only)") : ""));
        XApplication::setTitle((doc.edited ? "* " : "") + n + " — " + fbx::xkit::tr("Text Editor"));
        std::vector<std::shared_ptr<Widget>> bars;
        for (std::size_t i = 0; i < tabs->docs.size(); ++i)
            bars.push_back(std::make_shared<TabBarWidget>(std::vector<std::string>{tabTitle(*tabs->docs[i])},
                i == tabs->active ? 0 : -1, [show_tab, i](int) { (*show_tab)(i); }, [close_tab, i](int) { (*close_tab)(i); }));
        tab_strip->clearChildren();
        auto row = std::make_shared<WrapRowWidget>(std::move(bars));
        row->setCentred(false);
        tab_strip->addChild(row);
    };

    // ── Status bar: where the caret is, the size, the zoom ───────────────────
    auto where_label = std::make_shared<TextWidget>(fbx::xkit::trf("Ln {0}, Col {1}", {"1", "1"}), textSize(TextRole::Body));
    where_label->setFlexGrow(1.0f);
    where_label->setColor(ThemeRole::TextSecondary);
    auto size_label = std::make_shared<TextWidget>("", textSize(TextRole::Body));
    size_label->setColor(ThemeRole::TextSecondary);
    auto language_label = std::make_shared<TextWidget>(fbx::xkit::tr("Plain text"), textSize(TextRole::Body));
    language_label->setColor(ThemeRole::TextSecondary);
    auto show_where = [editor, where_label, size_label]() {
        const auto& t = editor->text();
        // (Told of a change before the selection follows it: typed over, deleted, or another
        // tab's shorter text, the old one can end past the text.)
        auto c = editor->caret();
        c.cursor = std::min(c.cursor, t.size());
        c.anchor = std::min(c.anchor, t.size());
        auto [line, col] = lineCol(t, c.cursor);
        std::string s = fbx::xkit::trf("Ln {0}, Col {1}", {std::to_string(line), std::to_string(col)});
        if (c.anchor != c.cursor) {
            const auto b = std::min(c.anchor, c.cursor), e = std::max(c.anchor, c.cursor);
            std::size_t chars = 0;
            for (std::size_t k = b; k < e; ++k) if ((static_cast<unsigned char>(t[k]) & 0xC0) != 0x80) ++chars;
            s += "  (" + fbx::xkit::trf("{0} selected", {std::to_string(chars)}) + ")";
        }
        where_label->setText(s);
        const int zoom = static_cast<int>(std::lround(editor->fontSize() / kBaseFont * 100.0f));
        size_label->setText(fbx::xkit::trf("{0} lines", {std::to_string(lineCount(t))}) + "   " + std::to_string(zoom) + "%");
    };
    editor->setOnCaret([show_where](MultilineTextInputWidget::Caret) { show_where(); });
    editor->setOnChanged([tabs, show_name, say, show_where](const std::string& text) {
        show_where();
        tabs->current()->aside.touch();
        const bool differs = tabs->current()->differs(text);
        if (tabs->current()->edited == differs) return;
        tabs->current()->edited = differs;
        show_name();
        say("");
    });
    auto zoom = [editor, show_where](int step) {
        float fs = step == 0 ? kBaseFont : editor->fontSize() + static_cast<float>(step);
        editor->setFontSize(std::clamp(fs, 8.0f, 48.0f));
        AppSettings::save("font-size", std::to_string(std::lround(editor->fontSize())));
        show_where();
    };

    // The colours for a document, by its name (or its first line).
    auto set_language = [tabs, editor, language_label](const DocumentPtr& d, const std::string& text) {
        const auto was = d->language;
        d->language = syntax::languageOf(d->path.empty() ? d->lost_name : d->path, text);
        if (d != tabs->current()) return;
        language_label->setText(fbx::xkit::tr(syntax::nameOf(d->language)));
        if (d->language == was && (d->language == syntax::Language::None) == !editor->highlighter()) return;
        if (d->language == syntax::Language::None) { editor->setHighlighter(nullptr); return; }
        editor->setHighlighter([l = d->language](uint32_t state, std::string_view line, std::vector<TextSpan>& out) {
            return syntax::colour(l, state, line, out);
        });
    };
    // What a document holds, shown or not.
    auto text_of = [tabs, editor](const DocumentPtr& d) -> const std::string& {
        return d == tabs->current() ? editor->text() : d->kept.edit.text;
    };
    auto refresh_tab = [tabs, editor, show_name, show_where, say, set_language]() {
        const auto& d = tabs->current();
        // (Another tab's colours may be on: the language alone doesn't say.)
        editor->setHighlighter(nullptr);
        d->language = syntax::Language::None;
        set_language(d, editor->text());
        show_name();
        show_where();
        say(d->path.empty() || d->writable ? "" : "Read-only: Save As keeps your changes elsewhere");
        editor->focus();
    };
    *show_tab = [tabs, editor, refresh_tab](std::size_t i) {
        if (i >= tabs->docs.size()) return;
        if (i != tabs->active) {
            const DocumentPtr was = tabs->current(), next = tabs->docs[i];
            was->kept = editor->swapSession(std::move(next->kept));
            next->kept = {};
            tabs->active = i;
            refresh_tab();
        } else {
            editor->focus();
        }
    };
    // A document in a tab of its own, after the others.
    auto add_tab = [tabs, show_tab](DocumentPtr d) {
        tabs->docs.push_back(std::move(d));
        (*show_tab)(tabs->docs.size() - 1);
    };
    // Take a descriptor as a document, reading what it holds: in a new tab, in the
    // empty one the window starts with, or over the same file if it's open already.
    auto adopt = [tabs, editor, add_tab, show_tab, refresh_tab, text_of, say](UniqueFd fd, const std::string& path) {
        const int flags = ::fcntl(fd.get(), F_GETFL);
        std::string content;
        struct stat before{};          // (before it's read: a change meanwhile is one)
        const bool known = ::fstat(fd.get(), &before) == 0;
        if (flags < 0 || !readAll(fd.get(), content)) {
            say(fbx::xkit::trf("Couldn't open {0}: {1}", {baseName(path), std::strerror(errno)}), true);
            return false;
        }
        DocumentPtr into;
        for (std::size_t i = 0; i < tabs->docs.size(); ++i)
            if (tabs->docs[i]->path == path) {
                (*show_tab)(i);
                into = tabs->docs[i];
                if (into->edited) { say("Already open here, with changes that aren't saved"); return true; }
            }
        if (const auto& c = tabs->current(); !into && c->path.empty() && !c->edited && text_of(c).empty()) into = c;
        const bool fresh = !into;
        if (fresh) into = std::make_shared<Document>();
        into->fd = std::move(fd);
        into->left = before;
        into->left_known = known;
        into->told_gone = false;
        into->path = path;
        into->writable = (flags & O_ACCMODE) != O_RDONLY;
        MultilineTextInputWidget::Session s;
        content = into->textOf(std::move(content));
        into->isSaved(content);
        s.edit.text = std::move(content);
        if (fresh) {
            into->kept = std::move(s);
            add_tab(into);
        } else {
            (void)editor->swapSession(std::move(s));
            refresh_tab();
        }
        if (into->korean) say(fbx::xkit::trf("{0} is in the older Korean encoding (EUC-KR), and is saved in it", {into->name()}));
        return true;
    };

    // What other programs wrote meanwhile: a file that's open and not edited here shows what's
    // in it now. An edited one stays the person's: saving it asks. Of one that was replaced
    // there's only the old one here (the sandbox can't open the new): that's said.
    auto keep_up = [tabs, editor, text_of, set_language, show_name, show_where, say, last = std::make_shared<std::chrono::steady_clock::time_point>()]() {
        const auto now = std::chrono::steady_clock::now();
        if (now - *last < std::chrono::milliseconds(1500) || XApplication::getPointerCapture()) return;
        *last = now;
        for (const DocumentPtr& d : tabs->docs) {
            const auto is = d->edited ? Document::OnDisk::Same : d->onDisk();
            const bool shows = d == tabs->current();
            if (is == Document::OnDisk::Gone && shows && !std::exchange(d->told_gone, true))
                say(fbx::xkit::trf("{0} was replaced or deleted", {d->name()}));
            if (is != Document::OnDisk::Changed) continue;
            struct stat before{}, after{};
            std::string text;
            if (::fstat(d->fd.get(), &before) != 0) continue;
            // (Many empty a file, then write it: once it's been left alone for a moment.)
            const auto wrote = std::chrono::seconds(before.st_mtim.tv_sec) + std::chrono::nanoseconds(before.st_mtim.tv_nsec);
            if (std::chrono::abs(std::chrono::system_clock::now().time_since_epoch() - wrote) < std::chrono::milliseconds(300)) continue;
            if (!readAll(d->fd.get(), text) || ::fstat(d->fd.get(), &after) != 0 || after.st_size != before.st_size ||
                after.st_mtim.tv_sec != before.st_mtim.tv_sec || after.st_mtim.tv_nsec != before.st_mtim.tv_nsec) continue;
            text = d->textOf(std::move(text));
            if (d->differs(text)) {
                auto it = shows ? editor->swapSession({}) : std::move(d->kept);
                if (d->differs(it.edit.text)) {               // half a syllable was being typed: an edit
                    d->edited = true;
                } else {
                    const std::string was = std::exchange(it.edit.text, text);
                    const auto same = [&](std::size_t at) {   // the same line, and as far along it
                        at = std::min(at, was.size());
                        const std::size_t start = at ? was.rfind('\n', at - 1) + 1 : 0;   // (none: npos + 1)
                        std::size_t to = 0;
                        for (auto line = std::count(was.begin(), was.begin() + static_cast<std::ptrdiff_t>(start), '\n'); line > 0; --line) {
                            const std::size_t end = text.find('\n', to);
                            if (end == std::string::npos) return text.size();
                            to = end + 1;
                        }
                        std::size_t put = std::min({to + (at - start), text.find('\n', to), text.size()});
                        while (put > to && put < text.size() && (static_cast<unsigned char>(text[put]) & 0xC0) == 0x80) --put;
                        return put;
                    };
                    it.edit.cursor = same(it.edit.cursor), it.edit.anchor = same(it.edit.anchor);
                    d->isSaved(text);
                }
                if (shows) (void)editor->swapSession(std::move(it));
                else d->kept = std::move(it);
                show_name();
                if (d->edited) continue;
                set_language(d, text);
                if (shows) show_where(), say(fbx::xkit::trf("{0} was changed by another program", {d->name()}));
            }
            d->left = before;
        }
    };

    auto write_doc = [text_of, show_name, set_language, say](const DocumentPtr& d) {
        std::string bytes = d->dos ? fbx::xkit::withDosEnds(text_of(d)) : text_of(d);
        if (d->korean) {
            auto same = koreantext::written(bytes);
            if (!same) {                                       // (typed since it was asked: nothing's written)
                say(fbx::xkit::trf("Couldn't save {0}: {1}", {d->name(), std::strerror(EILSEQ)}), true);
                return false;
            }
            bytes = std::move(*same);
        } else if (d->wide != widetext::Order::None) {
            auto same = widetext::written(bytes, d->wide);
            if (!same) {
                say(fbx::xkit::trf("Couldn't save {0}: {1}", {d->name(), std::strerror(EILSEQ)}), true);
                return false;
            }
            bytes = std::move(*same);
        }
        const bool written = writeAll(d->fd.get(), bytes);
        const int why = errno;
        d->leave();
        d->told_gone = false;
        if (written) {
            d->isSaved(text_of(d));
            set_language(d, text_of(d));
            show_name();
            say("Saved");
            LOG_INFO("Saved '{}'", d->path);
            return true;
        }
        say(fbx::xkit::trf("Couldn't save {0}: {1}", {d->name(), std::strerror(why)}), true);
        // Part of it may be on the disk: no text is the saved one now.
        d->saved_size = std::string::npos;
        d->edited = true;
        show_name();
        return false;
    };
    using Then = std::function<void()>;
    // A file in the older Korean encoding, and something typed that it hasn't: asked first.
    auto if_it_holds = [text_of](const DocumentPtr& d, const Then& go) {
        if (!d->korean || koreantext::written(text_of(d))) return go();
        Dialog::show(fbx::xkit::trf("{0} can't hold everything you typed", {d->name()}),
                     "It's in the older Korean encoding (EUC-KR), which lacks some of these characters. Saved as UTF-8 it keeps them all, but older programs may not read it.", {
            {"Cancel", nullptr},
            {"Save as UTF-8", [d, go]() { d->korean = false; go(); }, true},
        });
    };

    auto open_doc = [adopt, say](const std::string& dir) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        XFileDialog::pickToOpen(*bus, fbx::xkit::tr("Open"), dir, [adopt, say](XFileDialog::Picked p) {
            if (p.cancelled) return;
            if (!p.fd) { say(fbx::xkit::trf("Couldn't open that file: {0}", {p.error}), true); return; }
            (void)adopt(std::move(p.fd), p.path);
        });
    };
    auto new_doc = [add_tab]() { add_tab(std::make_shared<Document>()); };
    // Each takes what to do once the text is saved (closing the tab, say). The tab
    // shown may have changed by the time the picker answers: it's `d` that's saved.
    auto pick_and_save = [tabs, write_doc, say](const DocumentPtr& d, const Then& then) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        XFileDialog::pickToSave(*bus, "Save As", d->suggested(), [tabs, d, write_doc, say, then](XFileDialog::Picked p) {
            if (p.cancelled || tabs->indexOf(d) == tabs->docs.size()) return;
            if (!p.fd) { say(fbx::xkit::trf("Couldn't save there: {0}", {p.error}), true); return; }
            for (const auto& other : tabs->docs)
                if (other != d && other->path == p.path) {
                    say(baseName(p.path) + " is open in another tab: close it first", true);
                    return;
                }
            d->fd = std::move(p.fd);
            d->path = p.path;
            d->lost_name.clear(), d->lost_place.clear();
            d->writable = true;
            if (write_doc(d) && then) then();
        });
    };
    auto save_as = [pick_and_save, if_it_holds](const DocumentPtr& d, Then then = nullptr) {
        if_it_holds(d, [pick_and_save, d, then]() { pick_and_save(d, then); });
    };
    auto save = [write_doc, save_as, if_it_holds](const DocumentPtr& d, Then then = nullptr) {
        if (!d->fd || !d->writable) return save_as(d, then);
        const auto write = [write_doc, if_it_holds, d, then]() {
            if_it_holds(d, [write_doc, d, then]() { if (write_doc(d) && then) then(); });
        };
        const auto elsewhere = [save_as, d, then]() { save_as(d, then); };
        switch (d->onDisk()) {
            case Document::OnDisk::Same: return write();
            case Document::OnDisk::Changed:
                Dialog::show(fbx::xkit::trf("{0} was changed by another program", {d->name()}), "Saving puts your text in place of what's in the file now.", {
                    {"Save anyway", write},
                    {"Save As", elsewhere},
                    {"Cancel", nullptr, true},
                });
                return;
            case Document::OnDisk::Gone:
                Dialog::show(fbx::xkit::trf("{0} was replaced or deleted", {d->name()}), "The file you opened isn't there any more. Save your text as a new file, or choose the same name to replace what's there now.", {
                    {"Cancel", nullptr},
                    {"Save As", elsewhere, true},
                });
                return;
        }
    };
    // Before what would lose d's changes: show it, and ask.
    auto ask_first = [tabs, show_tab, save](const DocumentPtr& d, Then dropped, Then saved) {
        (*show_tab)(tabs->indexOf(d));
        Dialog::show(fbx::xkit::trf("Save changes to {0}?", {d->name()}), "Your changes are lost if you don't save them.", {
            {"Don't Save", std::move(dropped)},
            {"Cancel", nullptr},
            {"Save", [save, d, saved]() { save(d, saved); }, true},
        });
    };
    // What isn't saved is kept aside, for the next time if this one ends without asking.
    auto aside = std::make_shared<KeptAside>();
    (void)aside->open("com.freebsdx.texteditor");
    auto keep_aside = [tabs, text_of, aside](bool all) {
        for (const DocumentPtr& d : tabs->docs) {
            if (!d->edited) {
                aside->drop(d->aside);
            } else if (all ? d->aside.due : d->aside.isDue()) {
                (void)aside->keep(d->aside, d->path.empty() ? Unsaved{d->lost_name, d->lost_place, d->encoding(), text_of(d)}
                                                            : Unsaved{baseName(d->path), dirName(d->path), d->encoding(), text_of(d)});
            }
        }
        aside->settle();
    };
    // Closing the last tab leaves an empty one.
    *close_tab = [tabs, editor, show_tab, refresh_tab, show_name, ask_first, aside](std::size_t i) {
        if (i >= tabs->docs.size()) return;
        const DocumentPtr d = tabs->docs[i];
        auto remove = [tabs, d, editor, show_tab, refresh_tab, show_name, aside]() {
            const std::size_t at = tabs->indexOf(d);
            if (at == tabs->docs.size()) return;
            if (tabs->docs.size() == 1) tabs->docs.push_back(std::make_shared<Document>());
            if (at == tabs->active) (*show_tab)(at + 1 < tabs->docs.size() ? at + 1 : at - 1);
            aside->drop(d->aside);
            tabs->docs.erase(tabs->docs.begin() + static_cast<std::ptrdiff_t>(at));
            if (tabs->active > at) --tabs->active;
            show_name();
        };
        if (d->edited) ask_first(d, remove, remove);
        else remove();
    };

    // Closing the window asks about each tab with unsaved changes, one after another;
    // Cancel at any of them keeps the window and every tab.
    auto close_next = std::make_shared<std::function<void()>>();
    auto closed = std::make_shared<bool>(false);
    *close_next = [tabs, ask_first, closed, weak = std::weak_ptr(close_next)]() {
        auto next = weak.lock();
        for (const auto& d : tabs->docs) {
            if (!d->edited || d->dropped) continue;
            ask_first(d, [d, next]() { d->dropped = true; (*next)(); }, [next]() { (*next)(); });
            return;
        }
        *closed = true;
        XApplication::closeWindow();
    };
    XApplication::setOnEnding([tabs, keep_aside, closed, aside]() {
        if (!*closed) return keep_aside(true);
        for (const auto& d : tabs->docs) aside->drop(d->aside);   // (each was asked about)
    });
    XApplication::setOnCloseRequest([tabs, close_next]() {
        for (const auto& d : tabs->docs) d->dropped = false;
        (*close_next)();
    });

    // ── Find and replace bar (Ctrl+F, Ctrl+H), go-to-line bar (Ctrl+G) ───────
    auto find_input = std::make_shared<TextInputWidget>();
    find_input->setPadding(8);
    find_input->setBorderRadius(radius::control);
    find_input->setBackgroundColor(ThemeRole::Background);   // a field, set into the bar
    find_input->setPlaceholder(fbx::xkit::tr("Find"));
    find_input->setFontSize(textSize(TextRole::Body));
    find_input->setFixedSize(220, 0);
    find_input->setAutofocus(true);   // when the bar comes up (focus() reaches it once it's there)
    auto replace_input = std::make_shared<TextInputWidget>();
    replace_input->setPadding(8);
    replace_input->setBorderRadius(radius::control);
    replace_input->setBackgroundColor(ThemeRole::Background);   // a field, set into the bar
    replace_input->setPlaceholder(fbx::xkit::tr("Replace with"));
    replace_input->setFontSize(textSize(TextRole::Body));
    replace_input->setFixedSize(220, 0);
    auto found_label = std::make_shared<TextWidget>("", textSize(TextRole::Body));
    found_label->setColor(ThemeRole::TextSecondary);
    auto match_case = std::make_shared<bool>(false);

    // Select the next (or previous) match from the caret; say how many there are.
    auto find = [editor, find_input, found_label, match_case](bool forward, bool from_selection_start) {
        const std::string q = cased(find_input->text(), *match_case);
        if (q.empty()) { found_label->setText(""); return false; }
        const auto c = editor->caret();
        const std::size_t b = std::min(c.anchor, c.cursor), e = std::max(c.anchor, c.cursor);
        const std::size_t from = forward ? (from_selection_start ? b : e) : b;
        const std::string t = cased(editor->text(), *match_case);
        const std::size_t at = findFrom(t, q, from, forward);
        if (at == std::string::npos) {
            found_label->setText(fbx::xkit::tr("Not found"));
            found_label->setColor(ThemeRole::Danger);
            return false;
        }
        editor->select(at, at + q.size());
        found_label->setText(fbx::xkit::trf("{0} found", {std::to_string(countMatches(t, q))}));
        found_label->setColor(ThemeRole::TextSecondary);
        return true;
    };
    find_input->setOnChanged([find](const std::string&) { (void)find(true, true); });
    find_input->setOnSubmit([find](const std::string&) { (void)find(true, false); });
    // Replace the selected match, then select the next one.
    auto replace_one = [editor, find_input, replace_input, match_case, find]() {
        const auto& q = find_input->text();
        const auto c = editor->caret();
        const std::size_t b = std::min(c.anchor, c.cursor), e = std::max(c.anchor, c.cursor);
        if (!q.empty() && e - b == q.size() && cased(editor->text().substr(b, e - b), *match_case) == cased(q, *match_case))
            editor->replaceRange(b, e, replace_input->text());
        (void)find(true, false);
    };
    auto replace_all = [editor, find_input, replace_input, match_case, found_label]() {
        const std::string q = cased(find_input->text(), *match_case);
        if (q.empty()) return;
        const std::string& t = editor->text();
        const std::string low = cased(t, *match_case);
        std::string out;
        std::size_t n = 0, i = 0;
        while (i < t.size()) {
            if (matchAt(low, i, q)) { out += replace_input->text(); i += q.size(); ++n; }
            else out += t[i++];
        }
        if (n == 0) { found_label->setText(fbx::xkit::tr("Not found")); return; }
        editor->replaceRange(0, t.size(), out);   // one edit: one undo puts it all back
        found_label->setText(fbx::xkit::trf("Replaced {0}", {std::to_string(n)}));
    };
    replace_input->setOnSubmit([replace_one](const std::string&) { replace_one(); });

    auto case_btn = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>("Aa", textSize(TextRole::Body)), nullptr);
    case_btn->setPadding(8);
    case_btn->setOnPressed([match_case, case_btn, find]() {
        *match_case = !*match_case;
        case_btn->setBackgroundColor(*match_case ? ThemeRole::AccentFill : ThemeRole::SurfaceRaised);
        (void)find(true, true);
    });
    case_btn->setBackgroundColor(ThemeRole::SurfaceRaised);

    auto find_bar = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{});
    auto replace_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        replace_input, std::make_shared<Spacer>(6, 1),
        button("Replace", replace_one), std::make_shared<Spacer>(4, 1),
        button("All", replace_all)});
    replace_row->setCrossAxisAlignment(CrossAxisAlignment::Center);

    auto goto_input = std::make_shared<TextInputWidget>();
    goto_input->setPadding(8);
    goto_input->setBorderRadius(radius::control);
    goto_input->setBackgroundColor(ThemeRole::Background);   // a field, set into the bar
    goto_input->setPlaceholder(fbx::xkit::tr("Line"));
    goto_input->setFontSize(textSize(TextRole::Body));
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
        std::make_shared<TextWidget>(fbx::xkit::tr("Go to line"), textSize(TextRole::Body)), std::make_shared<Spacer>(6, 1),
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
    find_bar->setBackgroundColor(ThemeRole::Surface);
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

    auto print = [editor, tabs]() {
        const std::string name = tabs->current()->name();
        Print::document(name, {}, [name, text = editor->text()](const Print::Job& job, std::string& error) {
            return textPdf(name, text, job.paper, job.range, true, error);
        });
    };

    // ── Toolbar ───────────────────────────────────────────────────────────────
    auto toolbar = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        name_label,
        std::make_shared<Spacer>(8, 1),
        status,
        std::make_shared<Spacer>(8, 1),
        button("New", new_doc),
        std::make_shared<Spacer>(4, 1),
        button("Open", [open_doc, tabs]() { open_doc(dirName(tabs->current()->path)); }),
        std::make_shared<Spacer>(4, 1),
        button("Save", [save, tabs]() { save(tabs->current()); }),
        std::make_shared<Spacer>(4, 1),
        button("Save As", [save_as, tabs]() { save_as(tabs->current()); }),
        std::make_shared<Spacer>(4, 1),
        button("Print", print),
        std::make_shared<Spacer>(4, 1),
        button("Find", [open_bar]() { open_bar(Bar::Find); })
    });
    toolbar->setBackgroundColor(ThemeRole::Surface);
    toolbar->setPadding(8);
    toolbar->setCrossAxisAlignment(CrossAxisAlignment::Center);

    // What the view does, each a switch that says how it is.
    // Remembered under `name`, for the next time.
    auto view_switches = std::make_shared<std::vector<std::pair<std::string, std::function<void(bool)>>>>();
    auto view_switch = [view_switches](const std::string& name, const std::string& what, bool on, std::function<void(bool)> set) {
        auto label = std::make_shared<TextWidget>(fbx::xkit::tr(what) + ": " + fbx::xkit::tr(on ? "on" : "off"), textSize(TextRole::Body));
        label->setColor(ThemeRole::TextSecondary);
        auto now = std::make_shared<bool>(on);
        auto turn = [label, what, set, now](bool to) {
            *now = to;
            label->setText(fbx::xkit::tr(what) + ": " + fbx::xkit::tr(to ? "on" : "off"));
            set(to);
        };
        view_switches->push_back({name, turn});
        auto b = std::make_shared<ButtonWidget>(label, [name, turn, now]() {
            turn(!*now);
            AppSettings::save(name, *now ? "1" : "0");
        });
        b->setFixedSize(0, 22);
        return b;
    };
    auto status_bar = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        where_label, language_label,
        view_switch("line-numbers", "Line numbers", true, [editor](bool on) { editor->setLineNumbers(on); editor->focus(); }),
        view_switch("word-wrap", "Word wrap", true, [editor](bool on) { editor->setWrap(on); editor->focus(); }),
        size_label});
    status_bar->setGap(10);
    status_bar->setCrossAxisAlignment(CrossAxisAlignment::Center);
    status_bar->setBackgroundColor(ThemeRole::Surface);
    status_bar->setPadding(6);

    // ── Editor area ───────────────────────────────────────────────────────────
    auto scroll = std::make_shared<ScrollViewWidget>(editor);
    scroll->setFlexGrow(1.0f);
    scroll->setFills(true);

    auto layout = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{
        toolbar,
        tab_strip,
        bar_slot,
        std::make_shared<Spacer>(1, 2),
        scroll,
        status_bar
    });
    layout->setBackgroundColor(ThemeRole::Background);
    show_where();

    return XApplication::Run(layout, "/tmp/freebsdx.sock", false, false,
        [print, keep_up, keep_aside, aside, add_tab, tabs, initial_files, adopt, say, save, save_as, open_doc, new_doc, open_bar, close_bars,
         bar_open, find, zoom, show_name, show_tab, close_tab, editor, show_where, view_switches](XBusClient&) {
            show_name();
            // The view as it was left.
            for (const auto& [name, turn] : *view_switches)
                AppSettings::load(name, [turn](const std::string& v) { turn(v != "0"); });
            AppSettings::load("font-size", [editor, show_where](const std::string& v) {
                const int size = std::atoi(v.c_str());
                if (size < 8 || size > 48) return;
                editor->setFontSize(static_cast<float>(size));
                show_where();
            });

            // What an editor that's gone hadn't saved: each in a tab of its own, not saved still.
            // (Only its text: the file it was isn't opened by a name read from here.)
            auto lost = aside->take([](const Unsaved&) { return true; });
            for (auto& l : lost) {
                auto d = std::make_shared<Document>();
                d->lost(l.unsaved);
                d->aside = std::move(l.aside);
                d->kept.edit.text = std::move(l.unsaved.text);
                add_tab(d);
            }
            if (!lost.empty() && tabs->docs.front()->path.empty() && !tabs->docs.front()->edited) {
                tabs->docs.erase(tabs->docs.begin());    // (the empty one it begins with)
                --tabs->active;
                show_name();
            }

            // This runs before the sandbox starts, the one moment a path can be opened.
            std::string failed;
            for (const std::string& file : initial_files) {
                int fd = ::open(file.c_str(), O_RDWR | O_CLOEXEC);
                if (fd < 0 && (errno == EACCES || errno == EROFS || errno == EPERM))
                    fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
                if (fd < 0)
                    failed = fbx::xkit::trf("Couldn't open {0}: {1}", {baseName(file), std::strerror(errno)});
                else if (adopt(UniqueFd(fd), file))
                    LOG_INFO("Opened file: {}", file);
            }
            if (!failed.empty()) say(failed, true);
            if (!lost.empty()) say("Text that wasn't saved the last time is back. Save it to keep it.");

            // Shortcuts, handled before the focused field so it doesn't swallow them
            // (evdev keycodes; modifiers bit 2 = Ctrl, 1 = Shift).
            XApplication::setOnFrame([keep_up, keep_aside, tabs, open_now = std::make_shared<fbx::xkit::OpenFilesNow>()]() {
                keep_up(), keep_aside(false);
                std::vector<std::string> files;
                for (const DocumentPtr& d : tabs->docs) files.push_back(d->path);
                // (The one in front once more, last: opened again, it's shown.)
                if (tabs->active + 1 != files.size()) files.push_back(tabs->current()->path);
                open_now->say(files);
            });
            XApplication::setOnShortcut(
                [print, tabs, save, save_as, open_doc, new_doc, open_bar, close_bars, bar_open, find, zoom, show_tab, close_tab](const InputMessage& e) -> bool {
                    if (e.type_ != InputEventType::KeyPress || e.value_b_ == 0) return false;
                    if (Print::isShortcut(static_cast<int>(e.type_), e.value_a_, e.value_b_, static_cast<int>(e.modifiers_))) {
                        print();
                        return true;
                    }
                    const bool ctrl = e.modifiers_ & 2, shift = e.modifiers_ & 1;
                    const int kc = e.value_a_;
                    if (kc == 1 && *bar_open) { (*close_bars)(); return true; }        // Esc
                    if (kc == 61 && !ctrl) { (void)find(!shift, false); return true; }             // F3, Shift+F3
                    if (!ctrl) return false;
                    switch (kc) {
                        case 31: shift ? save_as(tabs->current()) : save(tabs->current()); return true;                           // S
                        case 24: open_doc(dirName(tabs->current()->path)); return true;             // O
                        case 49: case 20: new_doc(); return true;                                   // N, T
                        case 17: (*close_tab)(tabs->active); return true;                           // W
                        case 15: case 109: case 104: {                                              // Tab, Page Down / Up
                            const bool back = kc == 104 || (kc == 15 && shift);
                            const std::size_t n = tabs->docs.size();
                            (*show_tab)((tabs->active + (back ? n - 1 : 1)) % n);
                            return true;
                        }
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
                [open_doc, adopt](float /*x*/, float /*y*/, const std::string& data) {
                    std::string p = data;
                    if (p.starts_with("file://")) p = p.substr(7);
                    while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' '))
                        p.pop_back();
                    if (p.empty()) return;
                    if (UniqueFd fd = XApplication::takeDroppedFile()) (void)adopt(std::move(fd), p);
                    else open_doc(dirName(p));
                });
        });
}
