// TextEditor.xapp — a plain-text editor built on xkit's MultilineTextInputWidget,
// which provides the full editing model (cursor, selection, click/drag, double- and
// triple-click, soft word-wrap, pixel-column Up/Down, and undo/redo). This app just
// wraps it with file open/save and drag-and-drop.

#include "xkit/widget.h"
#include "xkit/application.h"
#include "shared/logger.h"
#include <string>
#include <fstream>
#include <iterator>
#include <cstring>
#include <memory>
#include <vector>

using namespace fbx::xkit;
using namespace fbx::shared;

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
    // Typing on launch goes into the document, not the File: path field (with
    // nothing focused, the first field on screen took the keys).
    editor->setAutofocus(true);

    auto filename = std::make_shared<std::string>();

    auto filename_input = std::make_shared<TextInputWidget>();
    filename_input->setPlaceholder("path");
    filename_input->setFontSize(13.0f);
    filename_input->setFlexGrow(1.0f);
    filename_input->setFixedSize(0.0f, 28.0f);

    auto load_file = [editor, filename](const std::string& path) -> bool {
        std::ifstream f(path);
        if (!f) { LOG_WARN("Text Editor: cannot open '{}'", path); return false; }
        std::string content((std::istreambuf_iterator<char>(f)), {});
        editor->setText(content);
        *filename = path;
        return true;
    };
    auto save_file = [editor, filename]() {
        if (filename->empty()) return;
        std::ofstream f(*filename);
        if (f) { f << editor->text(); LOG_INFO("Saved '{}'", *filename); }
    };

    // ── Toolbar ───────────────────────────────────────────────────────────────
    auto open_btn = std::make_shared<ButtonWidget>(
        std::make_shared<TextWidget>("Open", 13.0f),
        [filename_input, load_file]() {
            const std::string& p = filename_input->text();
            if (!p.empty()) load_file(p);
        });
    auto save_btn = std::make_shared<ButtonWidget>(
        std::make_shared<TextWidget>("Save", 13.0f),
        [filename_input, filename, save_file]() {
            const std::string& p = filename_input->text();
            if (!p.empty()) *filename = p;
            save_file();
        });

    auto file_label = std::make_shared<TextWidget>("File:", 13.0f);
    file_label->setColor({0.7f, 0.7f, 0.7f, 1.0f});

    auto toolbar = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        file_label,
        std::make_shared<Spacer>(8, 1),
        filename_input,
        std::make_shared<Spacer>(8, 1),
        open_btn,
        std::make_shared<Spacer>(4, 1),
        save_btn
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
        [editor, filename, filename_input, initial_file, load_file, save_file](XBusClient&) {
            XApplication::setTitle("Text Editor");
            if (!initial_file.empty() && load_file(initial_file)) {
                filename_input->setText(initial_file);
                LOG_INFO("Opened file: {}", initial_file);
            }

            // Ctrl+S saves — handled globally so the focused editor doesn't swallow
            // it. (evdev keycode 31 = 'S'; modifiers bit 2 = Ctrl.)
            XApplication::setOnShortcut(
                [filename, filename_input, save_file](const InputMessage& e) -> bool {
                    if ((e.modifiers_ & 2) && e.value_a_ == 31) {
                        const std::string& p = filename_input->text();
                        if (!p.empty()) *filename = p;
                        save_file();
                        return true;
                    }
                    return false;
                });

            // Accept file drops from other apps (e.g. Files). The payload is a
            // file:// URI or a bare path.
            XApplication::setOnDrop("text/uri-list",
                [filename_input, load_file](float /*x*/, float /*y*/, const std::string& data) {
                    std::string p = data;
                    if (p.starts_with("file://")) p = p.substr(7);
                    while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' '))
                        p.pop_back();
                    if (!p.empty() && load_file(p)) filename_input->setText(p);
                });
        });
}
