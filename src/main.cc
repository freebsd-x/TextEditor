// TextEditor.xapp — a plain-text editor built on xkit's MultilineTextInputWidget,
// which provides the full editing model (cursor, selection, click/drag, double- and
// triple-click, soft word-wrap, pixel-column Up/Down, and undo/redo). This app just
// wraps it with file open/save and drag-and-drop.
//
// The app is sandboxed: it can't open a path. Open and Save As ask the user through
// the shell's picker and get back one descriptor (xkit/file_dialog.h); the document
// keeps it, so Save needs no further asking. A file named on the command line is
// opened before the sandbox starts. Whatever goes wrong is said on screen.

#include "xkit/widget.h"
#include "xkit/application.h"
#include "xkit/file_dialog.h"
#include "shared/logger.h"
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
}  // namespace

int main(int argc, char* argv[]) {
    Logger::init("texteditor");
    LOG_INFO("Starting Text Editor...");

    // Parse --open <path> (sent by xshell via file association).
    std::string initial_file;
    for (int i = 1; i < argc - 1; ++i)
        if (std::strcmp(argv[i], "--open") == 0) { initial_file = argv[i + 1]; break; }

    // The editor is now just xkit's multi-line text field.
    auto editor = std::make_shared<MultilineTextInputWidget>();
    editor->setFontSize(13.0f);
    editor->setPlaceholder("Type here…");
    editor->setAutofocus(true);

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
    };
    editor->setOnChanged([doc, show_name, say](const std::string&) {
        if (doc->loading || doc->edited) return;
        doc->edited = true;
        show_name();
        say("");
    });

    // Take a descriptor as the document, reading what it holds.
    auto adopt = [doc, editor, show_name, say](UniqueFd fd, const std::string& path) {
        const int flags = ::fcntl(fd.get(), F_GETFL);
        std::string content;
        if (flags < 0 || !readAll(fd.get(), content)) {
            say("Couldn't open " + baseName(path) + ": " + std::strerror(errno), true);
            return false;
        }
        doc->fd = std::move(fd);
        doc->path = path;
        doc->writable = (flags & O_ACCMODE) != O_RDONLY;
        doc->loading = true;
        editor->setText(content);
        doc->loading = false;
        doc->edited = false;
        show_name();
        say(doc->writable ? "" : "Read-only: Save As keeps your changes elsewhere");
        return true;
    };

    auto write_doc = [doc, editor, show_name, say]() {
        if (writeAll(doc->fd.get(), editor->text())) {
            doc->edited = false;
            show_name();
            say("Saved");
            LOG_INFO("Saved '{}'", doc->path);
        } else {
            say("Couldn't save " + baseName(doc->path) + ": " + std::strerror(errno), true);
        }
    };

    auto open_picker = [doc, adopt, say](const std::string& dir) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        XFileDialog::pickToOpen(*bus, "Open", dir, [adopt, say](XFileDialog::Picked p) {
            if (p.cancelled) return;
            if (!p.fd) { say("Couldn't open that file: " + p.error, true); return; }
            (void)adopt(std::move(p.fd), p.path);
        });
    };
    auto save_as = [doc, write_doc, say]() {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        XFileDialog::pickToSave(*bus, "Save As", dirName(doc->path), [doc, write_doc, say](XFileDialog::Picked p) {
            if (p.cancelled) return;
            if (!p.fd) { say("Couldn't save there: " + p.error, true); return; }
            doc->fd = std::move(p.fd);
            doc->path = p.path;
            doc->writable = true;
            write_doc();
        });
    };
    auto save = [doc, write_doc, save_as]() {
        if (doc->fd && doc->writable) write_doc();
        else save_as();
    };

    // ── Toolbar ───────────────────────────────────────────────────────────────
    auto open_btn = std::make_shared<ButtonWidget>(
        std::make_shared<TextWidget>("Open", 13.0f), [open_picker, doc]() { open_picker(dirName(doc->path)); });
    auto save_btn = std::make_shared<ButtonWidget>(
        std::make_shared<TextWidget>("Save", 13.0f), save);
    auto save_as_btn = std::make_shared<ButtonWidget>(
        std::make_shared<TextWidget>("Save As", 13.0f), save_as);

    for (const auto& b : {open_btn, save_btn, save_as_btn}) b->setPadding(8);

    auto toolbar = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        name_label,
        std::make_shared<Spacer>(8, 1),
        status,
        std::make_shared<Spacer>(8, 1),
        open_btn,
        std::make_shared<Spacer>(4, 1),
        save_btn,
        std::make_shared<Spacer>(4, 1),
        save_as_btn
    });
    toolbar->setBackgroundColor({0.1f, 0.1f, 0.14f, 1.0f});
    toolbar->setPadding(8);
    toolbar->setCrossAxisAlignment(CrossAxisAlignment::Center);

    // ── Editor area ───────────────────────────────────────────────────────────
    auto scroll = std::make_shared<ScrollViewWidget>(editor);
    scroll->setFlexGrow(1.0f);

    auto layout = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{
        toolbar,
        std::make_shared<Spacer>(1, 2),
        scroll
    });
    layout->setBackgroundColor({0.07f, 0.07f, 0.09f, 1.0f});

    return XApplication::Run(layout, "/tmp/freebsdx.sock", false, false,
        [doc, initial_file, adopt, say, save, save_as, open_picker](XBusClient&) {
            XApplication::setTitle("Text Editor");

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

            // Ctrl+S / Ctrl+Shift+S / Ctrl+O — handled globally so the focused editor
            // doesn't swallow them. (evdev keycodes; modifiers bit 2 = Ctrl, 1 = Shift.)
            XApplication::setOnShortcut(
                [doc, save, save_as, open_picker](const InputMessage& e) -> bool {
                    if (e.type_ != InputEventType::KeyPress || e.value_b_ == 0 || !(e.modifiers_ & 2)) return false;
                    if (e.value_a_ == 31) { (e.modifiers_ & 1) ? save_as() : save(); return true; }
                    if (e.value_a_ == 24) { open_picker(dirName(doc->path)); return true; }
                    return false;
                });

            // A drop names a file the sandbox can't open by name, so the picker
            // opens at its folder and the user confirms it.
            XApplication::setOnDrop("text/uri-list",
                [open_picker](float /*x*/, float /*y*/, const std::string& data) {
                    std::string p = data;
                    if (p.starts_with("file://")) p = p.substr(7);
                    while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' '))
                        p.pop_back();
                    if (!p.empty()) open_picker(dirName(p));
                });
        });
}
