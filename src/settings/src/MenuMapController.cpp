#include "MenuMapController.h"

#include "EditorSession.h"
#include "MapRules.h"
#include "Tr.h"

#include "nss/ConfigStore.h"
#include "nss/Literal.h"
#include "nss/Text.h"

#include "../../shared/ConfigUpgrade.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <memory>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using menumap::Node;
using menumap::Origin;

namespace {

// The page shows titles from shell.exe and your files: never text the UI would stop on.
slint::SharedString ss(std::string_view s) { return slint::SharedString(nss::validUtf8(s)); }
std::string str(const slint::SharedString &s) { return std::string(s.data(), s.size()); }

// The list's groups: 0 your items in this menu, 1 Windows' and programs' items,
// 2 what this menu leaves out, 3 the menu as it shows (0 and 1 together), 4 what is
// switched off in it (`count` of them).
std::string groupTitle(int group, size_t count = 0)
{
    return group == 0   ? nsp::tr("Your Shell items")
           : group == 1 ? nsp::tr("Windows and other programs")
           : group == 3 ? nsp::tr("In this menu")
           : group == 4 ? nsp::trf("Hidden ({})", count)
                        : nsp::tr("Not in this menu");
}

// What a row calls an item: its title, else what the sample's selection makes of a title
// that depends on it, else (for a menu) its first items, else a plain note.
std::string nodeTitle(const Node &n)
{
    if (n.kind == "separator")
        return {};
    if (!n.title.empty())
        return n.title;
    if (n.ownerDrawn)
        return nsp::tr("(drawn by its program)");
    if (!n.titleSample.empty())
        return n.titleSample;
    if (n.kind == "menu") {
        bool more = false;
        auto titles = menumap::childTitles(n, 3, &more);
        if (!titles.empty()) {
            std::string joined;
            for (const auto &t : titles)
                joined += (joined.empty() ? "" : ", ") + nss::clip(t, 22, 20);
            return nsp::trf("Menu with: {}", joined + (more ? "..." : ""));
        }
        return nsp::tr("(menu with no title)");
    }
    return n.state == "dynamic" ? nsp::tr("(title changes with the selection)") : nsp::tr("(no title)");
}

constexpr int kEditorPage = 6; // Pages.editor in ui/types.slint
constexpr int kMenusPage = 4;  // Pages.menus
constexpr int kMapPage = 10;   // Pages.menumap
// The group of your items that aren't in this menu: closed until opened (expanded_).
constexpr const char *kOutGroup = "x";
// The menu as it shows, your items and Windows' together (a shell.exe that gives the order).
constexpr const char *kMenuGroup = "m";
// What is switched off in it (a shell.exe that gives the order): closed until opened.
constexpr const char *kHiddenGroup = "h";

// Contexts, in the order of the page's switcher.
constexpr const char *kContexts[] = { "file", "folder", "back", "desktop", "drive", "thispc", "taskbar" };
constexpr const char *kContextLabels[] = { nsp::mark("File"),    nsp::mark("Folder"), nsp::mark("Background"),
                                           nsp::mark("Desktop"), nsp::mark("Drive"),   nsp::mark("This PC"), nsp::mark("Taskbar") };
// Sample files for the File context.
// The .exe and .lnk ones get "Troubleshoot compatibility" and "Run as administrator".
constexpr const wchar_t *kSampleExt[] = { L".txt", L".png", L".exe", L".lnk", L".zip", L".pdf", L".mp3" };
constexpr const char *kSampleLabels[] = { nsp::mark("Text file (.txt)"),   nsp::mark("Image (.png)"),
                                          nsp::mark("Application (.exe)"), nsp::mark("Shortcut (.lnk)"),
                                          nsp::mark("Archive (.zip)"),     nsp::mark("PDF (.pdf)"),
                                          nsp::mark("Music (.mp3)") };

// A shortcut to `target`, as Explorer makes one. False when it can't be written.
bool writeShortcut(const fs::path &link, const fs::path &target)
{
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok = false;
    IShellLinkW *sl = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) {
        sl->SetPath(target.c_str());
        sl->SetWorkingDirectory(target.parent_path().c_str());
        IPersistFile *pf = nullptr;
        if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf)))) {
            ok = SUCCEEDED(pf->Save(link.c_str(), TRUE));
            pf->Release();
        }
        sl->Release();
    }
    if (SUCCEEDED(init))
        CoUninitialize();
    return ok;
}

// The node view's geometry, in logical pixels (ui/pages/menu-map.slint draws the
// panels this wide).
constexpr float kPanelWidth = 248;
constexpr float kColumnGap = 64;
constexpr float kHeader = 34;
constexpr float kRow = 28;
constexpr float kPanelPad = 8;
constexpr float kPanelGap = 20;
constexpr float kMargin = 16;

bool isUnder(const fs::path &child, const fs::path &parent)
{
    auto c = nss::pathKey(child), p = nss::pathKey(parent);
    if (p.empty())
        return false;
    if (p.back() != '\\')
        p += '\\';
    return c.rfind(p, 0) == 0;
}

std::string lower(std::string s)
{
    for (auto &c : s)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return s;
}

// %TEMP%\NilesoftShellPro\menu-map: the sample file and folder whose menus are read.
fs::path sampleDir()
{
    wchar_t buf[MAX_PATH + 1]{};
    DWORD n = GetTempPathW(MAX_PATH, buf);
    fs::path dir = n ? fs::path(std::wstring(buf, n)) : fs::temp_directory_path();
    return dir / L"NilesoftShellPro" / L"menu-map";
}

// The path a context's menu is read for: an empty sample file of the chosen type,
// a sample folder, or the system drive. Empty for the desktop, This PC and the taskbar.
fs::path prepareSample(int context, int sample)
{
    std::error_code ec;
    auto dir = sampleDir();
    const std::string ctx = kContexts[context];
    if (ctx == "file") {
        fs::create_directories(dir, ec);
        auto file = dir / (std::wstring(L"Sample") + kSampleExt[sample]);
        if (std::wstring(kSampleExt[sample]) == L".lnk") {
            // A real shortcut, to the sample program next to it: an empty .lnk
            // file is a broken one, with only a few of the items.
            auto exe = dir / L"Sample.exe";
            if (!fs::exists(exe, ec))
                std::ofstream(exe, std::ios::binary).flush();
            if (fs::file_size(file, ec) == 0 || ec)
                writeShortcut(file, exe);
            return file;
        }
        if (!fs::exists(file, ec)) {
            std::ofstream out(file, std::ios::binary);
            if (std::wstring(kSampleExt[sample]) == L".zip") {
                // An empty archive (end of central directory only), so it opens as one.
                const char eocd[22] = { 'P', 'K', 5, 6 };
                out.write(eocd, sizeof eocd);
            }
        }
        return file;
    }
    if (ctx == "folder" || ctx == "back") {
        auto folder = dir / L"Sample folder";
        fs::create_directories(folder, ec);
        return folder;
    }
    if (ctx == "drive") {
        wchar_t drive[MAX_PATH]{};
        if (!GetEnvironmentVariableW(L"SystemDrive", drive, MAX_PATH))
            wcscpy_s(drive, L"C:");
        return fs::path(std::wstring(drive) + L"\\");
    }
    return {};
}

std::vector<std::string> readLines(const fs::path &file)
{
    std::vector<std::string> lines;
    auto doc = nss::NssDocument::load(file);
    if (!doc)
        return lines;
    std::string_view text = doc->text();
    size_t at = 0;
    while (at <= text.size()) {
        auto end = text.find('\n', at);
        auto line = text.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        lines.emplace_back(line);
        if (end == std::string_view::npos)
            break;
        at = end + 1;
    }
    return lines;
}

std::optional<nss::NssDocument> loadDecls(const fs::path &file, std::string *error)
{
    auto doc = nss::NssDocument::load(file, {}, error);
    if (doc && !doc->diagnostics().empty()) {
        // A file imported inside menu{}: its declarations parse as a menu body.
        nss::ParseContext menu;
        menu.mode = nss::ParseMode::Menu;
        if (auto alt = nss::NssDocument::load(file, menu, nullptr); alt && alt->diagnostics().empty())
            return alt;
    }
    return doc;
}

std::string fmt(float v)
{
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1f", double(v));
    return buf;
}

} // namespace

MenuMapController::MenuMapController(slint::ComponentHandle<AppWindow> ui, SaveService &save)
    : ui_(std::move(ui)), save_(save), shellExe_(ShellCli::locate())
{
    bindCallbacks();
    nsp::onLanguageChanged([this] { push(); });
    // Pending changes (this page's, or a Discard in the footer): the switches follow.
    save_.onChanged([this] { push(); });
    // A save went through or the config was replaced: read the map again.
    save_.onConfig([this] {
        stale_ = true;
        if (ui_->global<AppState>().get_page() == kMapPage) {
            // A change saved from this page: the rows stay where they are until Refresh.
            keepPins_ = true;
            activated();
        }
    });
}

MenuMapController::~MenuMapController() = default;

void MenuMapController::setDevOptions(DevOptions options)
{
    dev_ = std::move(options);
    devPending_ = true;
    context_ = std::clamp(dev_.context, 0, int(std::size(kContexts)) - 1);
    view_ = dev_.view == 1 ? 1 : 0;
    if (dev_.sample >= 0 && dev_.sample < int(std::size(kSampleExt)))
        sample_ = dev_.sample;
    stale_ = true;
}

void MenuMapController::bindCallbacks()
{
    const auto &st = ui_->global<MenuMapState>();
    st.on_activated([this] { activated(); });
    st.on_set_context([this](int i) {
        if (i < 0 || i >= int(std::size(kContexts)) || i == context_)
            return;
        context_ = i;
        load();
    });
    st.on_set_sample([this](int i) {
        if (i < 0 || i >= int(std::size(kSampleExt)) || i == sample_)
            return;
        sample_ = i;
        load();
    });
    st.on_set_view([this](int v) {
        view_ = v == 1 ? 1 : 0;
        ui_->global<MenuMapState>().set_view(view_);
        push();
    });
    st.on_refresh([this] { load(); });
    st.on_select([this](int key) { select(key); });
    st.on_toggle_expand([this](int key) { toggleExpand(key); });
    st.on_expand_all([this](bool on) { expandAll(on); });
    st.on_toggle([this](int key, bool on) { toggle(key, on); });
    st.on_rename([this](slint::SharedString t) { rename(str(t)); });
    st.on_reset_title([this] { resetTitle(); });
    st.on_set_icon([this](slint::SharedString t) { setIcon(str(t)); });
    st.on_remove_icon([this] { setIcon("null"); });
    st.on_reset_icon([this] { resetIcon(); });
    st.on_browse_icon([this] { return ss(browseIcon()); });
    st.on_move_to([this](int i) { moveTo(i); });
    st.on_reset_menu([this] { resetMenu(); });
    st.on_place([this](int i) { place(i); });
    st.on_reset_position([this] { resetPosition(); });
    st.on_reorder([this](int key, bool up) { reorder(key, up); });
    st.on_add_unlisted([this](slint::SharedString t) { addUnlisted(str(t)); });
    st.on_show_unlisted([this] {
        selected_ = -1;
        selectedKey_.clear();
        push();
    });
    st.on_edit_code([this] { editCode(); });
    st.on_edit_edited([this](slint::SharedString t, int cursor, int beforeAnchor, int beforeCursor) {
        auto r = editDoc_.input(str(t), size_t(std::max(0, cursor)), codeui::selection(beforeAnchor, beforeCursor));
        editChanged(r);
        return codeui::toSlint(r);
    });
    st.on_edit_command([this](slint::SharedString name, int anchor, int cursor) {
        auto r = codeui::command(editDoc_, str(name), anchor, cursor, false);
        editChanged(r);
        return codeui::toSlint(r);
    });
    st.on_edit_find([this](slint::SharedString q, int anchor, int cursor, bool backwards, bool incremental) {
        return codeui::find(editDoc_, str(q), anchor, cursor, backwards, incremental);
    });
    st.on_edit_selected_text([this](int anchor, int cursor) { return ss(codeui::findSeed(editDoc_, anchor, cursor)); });
    st.on_edit_save([this] { editSave(); });
    st.on_edit_cancel([this] { editCancel(); });
    st.on_open_in_editor([this] {
        if (selected_ >= 0 && entries_[size_t(selected_)].node)
            openInEditor(nss::narrow(entries_[size_t(selected_)].node->file.wstring()),
                         entries_[size_t(selected_)].node->line);
    });
    st.on_open_rule([this] {
        auto d = ui_->global<MenuMapState>().get_detail();
        if (!d.rule_path.empty())
            openInEditor(str(d.rule_path), d.rule_line);
    });
    st.on_open_context_menus([this] { ui_->global<AppState>().set_page(kMenusPage); });
    st.on_create_user_config([this] { ui_->global<AppState>().invoke_action("config-init"); });
}

void MenuMapController::toast(const std::string &kind, const std::string &title, const std::string &text)
{
    const auto &app = ui_->global<AppState>();
    app.set_toast_kind(ss(kind));
    app.set_toast_title(ss(title));
    app.set_toast_text(ss(text));
    app.set_toast_shown(true);
    toastTimer_.start(slint::TimerMode::SingleShot, kind == "error" ? 9s : 5s,
                      [this] { ui_->global<AppState>().set_toast_shown(false); });
}

void MenuMapController::activated()
{
    auto status = ui_->global<AppState>().get_status();
    if (!status.loaded)
        return; // AppController fills it in shortly; the page asks again on refresh
    fs::path root = status.config_exists ? fs::path(nss::widen(str(status.config_path))).lexically_normal() : fs::path();
    bool shared = str(status.config_source) == "install" || (!root.empty() && editor::isProtectedPath(root));
    if (root != root_ || shared != shared_) {
        root_ = root;
        shared_ = shared;
        stale_ = true;
    }
    ui_->global<MenuMapState>().set_shared_config(shared_);
    if (stale_ || !haveTree_)
        load();
    else
        push();
}

void MenuMapController::load()
{
    const auto &st = ui_->global<MenuMapState>();
    stale_ = false;
    if (root_.empty()) {
        st.set_error(ss(nsp::tr("The config file doesn't exist. Create a personal config from Home first.")));
        st.set_loaded(true);
        return;
    }
    if (shellExe_.empty()) {
        st.set_error(ss(nsp::tr("shell.exe was not found next to NilesoftShellPro.exe or the registered shell.dll.")));
        st.set_loaded(true);
        return;
    }
    auto gen = ++gen_;
    const bool keep = std::exchange(keepPins_, false);
    st.set_loading(true);
    worker_.post([this, gen, keep, root = root_, exe = shellExe_, context = context_, sample = sample_] {
        auto samplePath = prepareSample(context, sample);
        std::vector<std::wstring> args{ L"-config:tree", root.wstring(),
                                        L"-context:" + nss::widen(kContexts[context]) };
        if (!samplePath.empty())
            args.push_back(L"-sample:" + samplePath.wstring());
        auto r = ShellCli(exe).run(args, 30000);
        std::string error;
        std::optional<menumap::Tree> tree;
        if (!r.started)
            error = nss::narrow(r.error);
        else if (r.timedOut)
            error = nsp::tr("shell.exe took too long to read the menu and was stopped.");
        else {
            std::string why;
            tree = menumap::parseTree(r.output, &why);
            if (!tree)
                error = nsp::trf("shell.exe gave no menu ({}). It may be older than this app.", why);
        }
        auto lines = readLines(root.parent_path() / fs::path(nss::widen(maprules::relativePath)));
        slint::invoke_from_event_loop([this, gen, keep, tree = std::move(tree), error, lines = std::move(lines)]() mutable {
            if (gen != gen_)
                return;
            const auto &st = ui_->global<MenuMapState>();
            st.set_loading(false);
            st.set_loaded(true);
            st.set_error(ss(error));
            if (!tree) {
                haveTree_ = false;
                tree_ = {};
                entries_.clear();
                selected_ = -1;
                push();
                return;
            }
            tree_ = std::move(*tree);
            haveTree_ = true;
            // Reloaded after a change made here: each item keeps its group.
            pin_ = keep ? disp_ : std::map<std::string, int>{};
            if (tree_.systemError.empty())
                menumap::addUnlisted(tree_, typed_[context_]);
            mapLines_ = std::move(lines);
            overrides_.clear();
            own_.clear();
            ownDocs_.clear();
            for (const auto &line : mapLines_)
                if (auto o = overrides::parse(line))
                    overrides_.push_back(std::move(*o));
            buildEntries();
            if (devPending_) {
                devPending_ = false;
                if (dev_.expandAll) {
                    collapsed_.clear();
                    for (const auto &e : entries_)
                        if (e.node && e.node->kind == "menu" && !e.kids.empty())
                            expanded_.insert(e.key);
                }
                for (size_t i = 0; i < entries_.size() && !dev_.select.empty(); ++i)
                    if (entries_[i].node && entries_[i].node->title == dev_.select) {
                        selected_ = int(i);
                        selectedKey_ = entries_[i].key;
                        // Its submenus open, so the node view shows where it is.
                        for (int p = entries_[i].parent; p >= 0; p = entries_[size_t(p)].parent)
                            expanded_.insert(entries_[size_t(p)].key);
                        break;
                    }
                // The Move to list open: its focus first, then Enter, as a keyboard
                // user would (screenshots only).
                if ((dev_.openMove || dev_.openPlace) && selected_ >= 0)
                    slint::Timer::single_shot(std::chrono::milliseconds(400), [this] {
                        const auto &st = ui_->global<MenuMapState>();
                        if (dev_.openPlace)
                            st.set_dev_focus_place(st.get_dev_focus_place() + 1);
                        else
                            st.set_dev_focus_move(st.get_dev_focus_move() + 1);
                        slint::Timer::single_shot(std::chrono::milliseconds(150), [this] {
                            ui_->window().dispatch_key_press_event(slint::SharedString(u8"\n"));
                            ui_->window().dispatch_key_release_event(slint::SharedString(u8"\n"));
                        });
                    });
            }
            push();
        });
    });
}

void MenuMapController::buildEntries()
{
    entries_.clear();
    targets_.clear();
    selected_ = -1;
    disp_.clear();
    if (auto list = menumap::buildMenuList(tree_, pin_)) {
        entries_ = std::move(list->entries);
        disp_ = std::move(list->placed);
        // Where "Move to" can send an item: the menus of the menu as it shows.
        for (size_t i = 0; i < entries_.size(); ++i) {
            const auto &e = entries_[i];
            if (!e.node || (e.group != 0 && e.group != 1) || e.menuPath.empty() || (e.node->origin != Origin::Shell && e.node->name.empty()))
                continue;
            std::string label = e.node->origin == Origin::Shell ? menumap::stripAccelerators(e.menuPath)
                                                                : nsp::trf("{} (Windows)", e.node->title);
            targets_.push_back(MoveTarget{ label, e.menuPath, int(i) });
        }
    } else
        buildLegacy();
    // Keep the selection across a reload when the item is still there.
    for (size_t i = 0; i < entries_.size(); ++i)
        if (!selectedKey_.empty() && entries_[i].key == selectedKey_)
            selected_ = int(i);
    // After a move: the menus it is in open, so it stays in view.
    if (reveal_ && selected_ >= 0) {
        for (int p = entries_[size_t(selected_)].parent; p >= 0; p = entries_[size_t(p)].parent)
            if (entries_[size_t(p)].node || entries_[size_t(p)].key == kOutGroup || entries_[size_t(p)].key == kHiddenGroup)
                expanded_.insert(entries_[size_t(p)].key);
            else
                collapsed_.erase(entries_[size_t(p)].key);
    }
    reveal_ = false;
}

int MenuMapController::addGroup(int group, const char *key)
{
    Entry h;
    h.group = group;
    h.key = key;
    entries_.push_back(h);
    return int(entries_.size()) - 1;
}

std::string MenuMapController::uniqueShellKey(const Node &n) const
{
    const auto base = shellKey(n.file, n.line, n.column);
    auto key = base;
    auto taken = [&](const std::string &k) {
        return std::any_of(entries_.begin(), entries_.end(), [&](const Entry &x) { return x.key == k; });
    };
    for (int k = 2; taken(key); ++k)
        key = base + "#" + std::to_string(k);
    return key;
}

void MenuMapController::buildLegacy()
{
    // An older shell.exe: your items, then Windows', then the ones this menu leaves out
    // (menumap::notInMenu), with the items inside them.
    std::vector<const Node *> out;
    std::function<void(const Node &, size_t, int, int, const std::string &, const std::string &)> addNode;
    std::function<void(const std::vector<Node> &, int, int, const std::string &, const std::string &)> add =
        [&](const std::vector<Node> &list, int parent, int depth, const std::string &prefix, const std::string &menuPath) {
            for (size_t i = 0; i < list.size(); ++i)
                addNode(list[i], i, parent, depth, prefix, menuPath);
        };
    // `i`: its index in the list it comes from (part of a Windows item's key).
    addNode = [&](const Node &n, size_t i, int parent, int depth, const std::string &prefix, const std::string &menuPath) {
        const int parentGroup = entries_[size_t(parent)].group;
        if (parentGroup != 2 && menumap::notInMenu(n)) {
            if (n.kind != "separator" && std::find(out.begin(), out.end(), &n) == out.end())
                out.push_back(&n);
            return;
        }
        Entry e;
        e.node = &n;
        e.group = parentGroup == 2 ? 2 : n.origin == Origin::Shell ? 0 : 1;
        e.depth = depth;
        e.parent = parent;
        if (n.origin == Origin::System)
            e.key = prefix + "/" + std::to_string(i) + ":" + lower(n.name);
        else
            e.key = uniqueShellKey(n); // its declaration: the same wherever menu= and pos= put it
        if (n.kind == "menu") {
            if (n.origin == Origin::System)
                e.menuPath = n.path.empty() ? lower(n.name) : n.path + "/" + lower(n.name);
            else if (n.state == "text") {
                e.menuPath = menuPath.empty() ? n.rawTitle : menuPath + "/" + n.rawTitle;
                e.steps = entries_[size_t(parent)].steps;
                e.steps.push_back(menumap::MenuStep{ n.rawTitle, n.titleSource });
            }
        }
        int idx = int(entries_.size());
        entries_.push_back(e);
        entries_[size_t(parent)].kids.push_back(idx);
        if (!e.menuPath.empty() && e.group != 2 && (n.origin == Origin::Shell || !n.name.empty())) {
            std::string label = n.origin == Origin::Shell ? menumap::stripAccelerators(e.menuPath)
                                                          : nsp::trf("{} (Windows)", n.title);
            targets_.push_back(MoveTarget{ label, e.menuPath, idx });
        }
        add(n.children, idx, depth + 1, e.key, e.menuPath);
    };
    add(tree_.shell, addGroup(0, "s"), 1, "s", {});
    add(tree_.system, addGroup(1, "w"), 1, "w", {});
    int outGroup = addGroup(2, kOutGroup);
    for (size_t i = 0; i < out.size(); ++i)
        addNode(*out[i], i, outGroup, 1, kOutGroup, {});
}

std::string MenuMapController::shellKey(const fs::path &file, int line, int column)
{
    return menumap::shellKey(file, line, column);
}

const MenuMapController::OwnInfo &MenuMapController::ownInfo(const Node &n) const
{
    auto k = shellKey(n.file, n.line, n.column);
    if (auto it = own_.find(k); it != own_.end())
        return it->second;
    OwnInfo info;
    if (n.origin == Origin::Shell && n.line > 0 && writable(n.file) && overrides::isShipped(fileLabel(n.file))) {
        auto path = nss::pathKey(n.file);
        auto doc = ownDocs_.find(path);
        if (doc == ownDocs_.end())
            doc = ownDocs_.emplace(path, loadDecls(n.file, nullptr)).first;
        if (doc->second)
            if (const auto *d = menumap::findDeclaration(*doc->second, size_t(n.line), size_t(n.column))) {
                info.key = overrides::keyOf(*doc->second, fileLabel(n.file), *d);
                info.legacyHidden = menumap::shellItemHidden(*doc->second, size_t(n.line), size_t(n.column));
            }
    }
    return own_.emplace(k, std::move(info)).first->second;
}

std::optional<std::string> MenuMapController::overrideProp(const overrides::Key &key, std::string_view name) const
{
    for (auto it = overrides_.rbegin(); it != overrides_.rend(); ++it)
        if (it->key == key)
            if (const auto *v = it->find(name))
                return *v;
    return std::nullopt;
}

bool MenuMapController::canMoveOwn(const Node &n) const
{
    // Not one that isn't in this menu: there is no place in it to give it.
    return n.origin == Origin::Shell && n.kind != "separator" && writable(n.file) && n.line > 0 && !n.menuDynamic &&
           !menumap::notInMenu(n);
}

std::string MenuMapController::shippedNote(const fs::path &file) const
{
    if (!overrides::isShipped(fileLabel(file)))
        return {};
    return nsp::trf("{} came with Shell. What you change here is kept in imports/settings-app-map.nss, so updates still replace the file and keep your changes. Edit code changes the file itself: updates then keep your copy and offer to compare it with the new one.",
                    fileLabel(file));
}

std::vector<menumap::Sibling> MenuMapController::siblingsOf(const Entry &e, size_t *index) const
{
    std::vector<menumap::Sibling> out;
    if (e.parent < 0)
        return out;
    for (int k : entries_[size_t(e.parent)].kids) {
        const auto &ke = entries_[size_t(k)];
        if (&ke == &e && index)
            *index = out.size();
        menumap::Sibling s;
        if (const auto *n = ke.node) {
            // Hidden (vis=, a rule, or switched off here), sent to another menu, or
            // renamed: as the menu will be once the changes here are saved. Shown
            // only sometimes or disabled still counts as shown: it is in the menu
            // at least some of the time.
            const bool windows = n->origin != Origin::Shell;
            s = menumap::siblingOf(*n, e.node, stateOf(ke).shown, windows ? ruleValue(*n, "menu", n->moved) : std::string(),
                                   windows ? ruleValue(*n, "title", n->renamed) : std::string());
        }
        out.push_back(std::move(s));
    }
    return out;
}

std::string MenuMapController::ruleValue(const Node &n, const char *prop, const std::string &saved) const
{
    const auto &pending = save_.pending();
    // A rule made here and waiting to be saved: modify(<props> <prop>="...").
    for (const auto &[text, change] : pending.rules())
        if (change.add)
            if (auto v = menumap::ruleProp(n, text, prop))
                return *v;
    if (saved.empty())
        return saved;
    // Every rule that gives it is one made here, waiting to be taken out.
    const std::string w = prop;
    size_t giving = 0;
    for (int i : n.rules)
        if (i >= 0 && i < int(tree_.rules.size())) {
            const auto &r = tree_.rules[size_t(i)];
            giving += w == "menu" ? !r.menu.empty() : !r.title.empty();
        }
    auto lines = mapLinesOf(n.rules, prop);
    if (lines.empty() || lines.size() < giving)
        return saved;
    for (const auto &line : lines)
        if (const auto *c = pending.findRule(line); !c || c->add)
            return saved;
    return {};
}

menumap::Reorder MenuMapController::reorderOf(const Entry &e, bool up) const
{
    if (e.node && e.node->origin != Origin::Shell) {
        // Windows' and programs' items: pos= in a rule, never a move in a file.
        if (!canPlaceWindows(e))
            return {};
        size_t index = 0;
        auto siblings = siblingsOf(e, &index);
        auto plan = menumap::planReorder(siblings, index, up);
        plan.text = false;
        plan.possible = !plan.pos.empty();
        return plan;
    }
    // Only where the menu has it: a place next to what isn't in this menu isn't one.
    if (!e.node || !canMoveOwn(*e.node) || e.group == 2 || e.group == 4)
        return {};
    size_t index = 0;
    auto siblings = siblingsOf(e, &index);
    auto plan = menumap::planReorder(siblings, index, up);
    if (ownInfo(*e.node).key) {
        // In a file that came with Shell the declarations stay where they are: pos= only.
        plan.text = false;
        plan.possible = !plan.pos.empty();
    }
    return plan;
}

bool MenuMapController::canPlaceWindows(const Entry &e) const
{
    if (!e.node || e.node->origin == Origin::Shell || e.node->kind == "separator" || shared_ || e.group != 1 || e.movedIn ||
        !e.node->path.empty() || e.node->unlisted || e.parent < 0 || entries_[size_t(e.parent)].group != 3)
        return false;
    return !menumap::matchProps(*e.node).empty();
}

void MenuMapController::setWindowsPos(const Node &n, const std::string &value, const std::string &label)
{
    // The rule reaches this menu alone (type=): the same item placed in another menu keeps its own
    // place there (#37). A menu without a type (none today) keeps the rule for every menu.
    const auto type = menumap::contextType(kContexts[context_]);
    const auto props = menumap::matchProps(n);
    // Putting it back in Windows' order (no value) also takes out a rule older versions wrote for
    // every menu, which reaches this one.
    const auto goes = [&](std::string_view line) {
        return menumap::replacesPosLine(props, line, type) ||
               (value.empty() && menumap::ownPosLineType(props, line) == std::optional<std::string>(""));
    };
    std::vector<std::string> drop;
    for (const auto &[text, change] : save_.pending().rules())
        if (change.add && goes(text))
            drop.push_back(text);
    for (const auto &text : drop)
        stageRule(text, false, label);
    // Only this menu's rules this app wrote come out. A hand-written rule that also gives it a pos=
    // stays, and so does the rule of another menu (or one older versions wrote for every menu: this
    // menu's new rule comes after it and wins here). The new rule goes at the end of the map file,
    // so it is the last one and wins.
    for (const auto &line : mapLinesOf(n.rules, "pos"))
        if (goes(line))
            stageRule(line, false, label);
    if (!value.empty())
        if (auto rule = menumap::posRule(n, value, type); !rule.empty())
            stageRule(rule, true, label);
}

std::string MenuMapController::positionOf(const Node &n) const
{
    if (const auto &own = ownInfo(n); own.key)
        if (auto v = overrideProp(*own.key, "pos"))
            return *v;
    if (auto doc = loadDecls(n.file, nullptr))
        if (auto v = menumap::shellItemProp(*doc, size_t(n.line), size_t(n.column), "pos"))
            return *v;
    return {};
}

std::string MenuMapController::fileLabel(const fs::path &file) const
{
    if (file.empty())
        return {};
    auto dir = root_.parent_path();
    if (isUnder(file, dir))
        return nss::narrow(file.lexically_relative(dir).generic_wstring());
    return nss::narrow(file.filename().wstring());
}

bool MenuMapController::writable(const fs::path &file) const
{
    return !shared_ && !file.empty() && isUnder(file, root_.parent_path()) && !editor::isProtectedPath(file);
}

std::vector<std::string> MenuMapController::mapLinesOf(const std::vector<int> &indexes, const char *what) const
{
    std::vector<std::string> out;
    const std::string w = what;
    for (int i : indexes) {
        if (i < 0 || i >= int(tree_.rules.size()))
            continue;
        const auto &r = tree_.rules[size_t(i)];
        if (!menumap::isMapFile(r.file) || r.line < 1 || r.line > int(mapLines_.size()))
            continue;
        std::string line(nss::trim(mapLines_[size_t(r.line - 1)]));
        bool match = w == "vis"     ? r.vis == "hidden"
                     : w == "title" ? !r.title.empty()
                     : w == "menu"  ? !r.menu.empty()
                     : w == "pos"   ? r.hasPos
                     : w == "image" ? menumap::ruleImage(line).has_value()
                                    : true;
        if (match)
            out.push_back(std::move(line));
    }
    return out;
}

bool MenuMapController::inHiddenMenu(int entry) const
{
    for (int p = entry; p >= 0; p = entries_[size_t(p)].parent)
        if (entries_[size_t(p)].node && !stateOf(entries_[size_t(p)]).shown)
            return true;
    return false;
}

bool MenuMapController::groupOpen(const Entry &e) const
{
    // What this menu leaves out or has switched off: closed until opened, as they aren't the menu.
    return e.key == kOutGroup || e.key == kHiddenGroup ? expanded_.count(e.key) > 0 : !collapsed_.count(e.key);
}

MenuMapController::ItemState MenuMapController::stateOf(const Entry &e) const
{
    ItemState s;
    if (!e.node || e.node->kind == "separator")
        return s;
    const auto &n = *e.node;
    const auto &pending = save_.pending();
    if (n.origin == Origin::Shell) {
        s.shown = n.vis != "hidden";
        if (const auto &own = ownInfo(n); own.key)
            // A line in settings-app-map.nss hides it or can: whatever its own vis= is,
            // the line's wins, and taking the line out gives it back.
            s.canToggle = n.vis != "hidden" || overrideProp(*own.key, "vis").has_value() || own.legacyHidden;
        else
            s.canToggle = writable(n.file) && n.line > 0 && (n.vis.empty() || n.vis == "hidden" || n.vis == "enabled");
        if (shared_)
            s.note = nsp::tr("The shared config is read-only here.");
        else if (!writable(n.file))
            s.note = nsp::tr("This file is read-only here.");
        else if (!s.canToggle)
            s.note = nsp::tr("It has its own vis= setting; change it with Edit code.");
        return s;
    }

    // Windows' items: rules.
    std::vector<int> hiding;
    for (int i : n.rules)
        if (i >= 0 && i < int(tree_.rules.size()) && tree_.rules[size_t(i)].vis == "hidden")
            hiding.push_back(i);
    s.mapLines = mapLinesOf(hiding, "vis");
    bool hiddenElsewhere = s.mapLines.size() < hiding.size();
    if (n.hidden) {
        bool allPending = !s.mapLines.empty();
        for (const auto &line : s.mapLines) {
            const auto *c = pending.findRule(line);
            allPending &= c && !c->add;
        }
        s.shown = !hiddenElsewhere && allPending;
        s.changed = allPending;
        s.canToggle = !hiddenElsewhere && !s.mapLines.empty() && !shared_;
        if (hiddenElsewhere)
            s.note = nsp::tr("A rule in your config hides it. Turn that rule off on the Context Menus page.");
    } else {
        auto rule = menumap::hideRule(n);
        const auto *c = rule.empty() ? nullptr : pending.findRule(rule);
        s.shown = !(c && c->add);
        s.changed = c != nullptr;
        s.canToggle = !rule.empty() && !shared_;
        if (rule.empty())
            s.note = nsp::tr("Its title changes with the selection, so a rule can't name it. Use the Config Editor.");
    }
    if (shared_)
        s.note = nsp::tr("The shared config is read-only here.");
    // Renames and moves waiting to be saved.
    auto props = menumap::matchProps(n);
    if (!props.empty())
        for (const auto &[text, change] : pending.rules())
            if (text.find(props) != std::string::npos)
                s.changed = true;
    return s;
}

std::string MenuMapController::statusOf(const Entry &e, std::string *kind) const
{
    kind->clear();
    if (!e.node)
        return {};
    const auto &n = *e.node;
    if (n.origin == Origin::Shell) {
        if (menumap::notInMenu(n)) {
            *kind = "hidden";
            // Inside a menu of this group: that menu's row says it.
            if (n.showsWhy == "menu" && e.depth > 1)
                return {};
            return n.showsSample ? std::string(nsp::tr("Only for some files or folders")) : std::string(nsp::tr("Not in this menu"));
        }
        if (n.vis == "hidden") {
            *kind = "hidden";
            return e.from.empty() ? std::string(nsp::tr("Hidden")) : nsp::trf("Hidden in {}", e.from);
        }
        if (n.relocated) {
            *kind = "moved";
            return n.movedFrom.empty() ? std::string(nsp::tr("Moved from the main menu"))
                                       : nsp::trf("Moved from {}", menumap::stripAccelerators(n.movedFrom));
        }
        if (!n.menu.empty()) {
            *kind = "maybe";
            if (e.group == 2)
                return nsp::trf("Moved to {}, which isn't in this menu", menumap::stripAccelerators(n.menu));
            return nsp::trf("Moved to {}", n.menu == "/" ? std::string(nsp::tr("the main menu")) : menumap::stripAccelerators(n.menu));
        }
        if (n.vis == "disabled") {
            *kind = "maybe";
            return nsp::tr("Disabled");
        }
        if (menumap::showsSometimes(n)) {
            *kind = "maybe";
            return nsp::tr("Shows only sometimes");
        }
        return {};
    }
    if (n.unlisted && e.group == 2) {
        *kind = "hidden";
        return nsp::tr("Not found in this menu (added by its title)");
    }
    if (n.hidden) {
        *kind = "hidden";
        return e.from.empty() ? std::string(nsp::tr("Hidden")) : nsp::trf("Hidden in {}", e.from);
    }
    if (e.movedIn) {
        *kind = "moved";
        return nsp::trf("Moved from {}", e.from.empty() ? std::string(nsp::tr("the main menu")) : e.from);
    }
    if (!n.moved.empty()) {
        *kind = "moved";
        if (e.group == 2 && !menumap::isRootPath(n.moved))
            return nsp::trf("Moved to {}, which isn't in this menu", menumap::stripAccelerators(n.moved));
        if (menumap::isRootPath(n.moved))
            return n.path.empty() ? std::string(nsp::tr("Kept in the main menu")) : std::string(nsp::tr("Moved to the main menu"));
        return nsp::trf("Moved to {}", menumap::stripAccelerators(n.moved));
    }
    if (!n.renamed.empty()) {
        *kind = "renamed";
        return nsp::trf("Renamed to {}", n.renamed);
    }
    if (!n.pos.empty() && n.pos != "auto" && e.group == 1) {
        *kind = "moved";
        return nsp::tr("Placed by a rule");
    }
    if (n.maybeHidden) {
        *kind = "maybe";
        return nsp::tr("May be hidden");
    }
    if (!n.maybe.empty()) {
        *kind = "maybe";
        return nsp::tr("A rule may change it");
    }
    return {};
}

std::string MenuMapController::originLabel(const Entry &e) const
{
    if (!e.node)
        return {};
    const auto &n = *e.node;
    if (n.origin == Origin::Shell)
        return n.line > 0 ? nsp::trf("{}:{}", fileLabel(n.file), n.line) : fileLabel(n.file);
    if (n.unlisted)
        return nsp::tr("Typed by title");
    if (n.kind == "separator")
        return {};
    if (n.source == "windows")
        return nsp::tr("Windows");
    if (n.source == "program")
        return n.program.empty() ? std::string(nsp::tr("A program")) : n.program;
    return nsp::tr("Unknown");
}

void MenuMapController::push()
{
    const auto &st = ui_->global<MenuMapState>();
    std::vector<slint::SharedString> contexts, samples;
    for (auto label : kContextLabels)
        contexts.push_back(ss(nsp::tr(label)));
    for (auto label : kSampleLabels)
        samples.push_back(ss(nsp::tr(label)));
    st.set_contexts(std::make_shared<slint::VectorModel<slint::SharedString>>(contexts));
    st.set_samples(std::make_shared<slint::VectorModel<slint::SharedString>>(samples));
    st.set_context(context_);
    st.set_sample(sample_);
    st.set_view(view_);

    std::vector<slint::SharedString> errors;
    for (const auto &e : tree_.errors)
        errors.push_back(ss(e));
    st.set_config_errors(std::make_shared<slint::VectorModel<slint::SharedString>>(errors));

    std::string notice;
    if (haveTree_ && tree_.ok) {
        if (tree_.systemError == "taskbar")
            notice = nsp::tr("Windows builds the taskbar's menu itself, so only Shell's items are listed here.");
        else if (!tree_.systemError.empty())
            notice = nsp::trf("Windows' items couldn't be read: {}", tree_.systemError);
    }
    st.set_notice(ss(notice));

    // Items the map can't list: a note, and a field to name one by its title.
    const bool canAdd = haveTree_ && tree_.ok && tree_.systemError.empty() && !shared_;
    st.set_can_add_unlisted(canAdd);
    std::string unlisted;
    if (canAdd) {
        unlisted = nsp::tr("Some programs add their items only inside File Explorer, so they aren't listed here. Type the item's title as the menu shows it to hide, rename or move it.");
        if (!tree_.quietPrograms.empty()) {
            std::string names;
            for (const auto &p : tree_.quietPrograms)
                names += (names.empty() ? "" : ", ") + p;
            unlisted += "\n" + nsp::trf("Added nothing here: {}.", names);
        }
    }
    st.set_unlisted_note(ss(unlisted));

    // What this menu has: your items in it (also those that show only sometimes),
    // and apart from them the ones it leaves out.
    size_t shellCount = 0, systemCount = 0, outCount = 0;
    for (const auto &e : entries_)
        if (e.node && e.node->kind != "separator" && !e.dropped)
            (e.group == 0 ? shellCount : e.group == 1 ? systemCount : outCount)++;
    std::string summary;
    const auto isMerged = std::any_of(entries_.begin(), entries_.end(), [](const Entry &e) { return e.group == 3; });
    if (haveTree_ && isMerged) {
        // The rows at the top level of each group: what the menu has, what is switched
        // off, what it leaves out.
        size_t inMenu = 0, hidden = 0, notIn = 0;
        for (const auto &e : entries_) {
            if (e.node)
                continue;
            size_t n = 0;
            for (int k : e.kids)
                n += entries_[size_t(k)].node && entries_[size_t(k)].node->kind != "separator";
            (e.group == 3 ? inMenu : e.group == 4 ? hidden : notIn) += n;
        }
        summary = nsp::trf("{} · {} · {}", nsp::trn("{n} in this menu", "{n} in this menu", (long long)inMenu),
                           nsp::trn("{n} hidden", "{n} hidden", (long long)hidden),
                           nsp::trn("{n} not in this menu", "{n} not in this menu", (long long)notIn));
    } else if (haveTree_) {
        summary = nsp::trf("{} · {}", nsp::trn("{n} of your items", "{n} of your items", (long long)shellCount),
                           nsp::trn("{n} from Windows and programs", "{n} from Windows and programs", (long long)systemCount));
        if (outCount)
            summary = nsp::trf("{} · {}", summary, nsp::trn("{n} not in this menu", "{n} not in this menu", (long long)outCount));
    }
    st.set_summary(ss(summary));

    pushRows();
    pushPanels();
    pushDetail();
}

namespace {

MapRow makeRow(int key, int depth, std::string kind, std::string title)
{
    MapRow r{};
    r.key = key;
    r.depth = depth;
    r.kind = ss(kind);
    r.title = ss(title);
    r.shown = true;
    return r;
}

} // namespace

void MenuMapController::pushRows()
{
    std::vector<MapRow> rows;
    auto rowFor = [&](int idx, int depth) {
        const auto &e = entries_[size_t(idx)];
        if (!e.node) {
            auto r = makeRow(idx, 0, "group", groupTitle(e.group, e.kids.size()));
            r.expandable = !e.kids.empty();
            r.expanded = groupOpen(e);
            r.origin_label = ss(nsp::trn("{n} item", "{n} items", (long long)e.kids.size()));
            r.selected = false;
            return r;
        }
        const auto &n = *e.node;
        auto r = makeRow(idx, depth, n.kind, nodeTitle(n));
        r.origin = ss(n.origin == Origin::Shell ? std::string("shell") : n.source);
        r.origin_label = ss(originLabel(e));
        std::string kind;
        r.status = ss(statusOf(e, &kind));
        r.status_kind = ss(kind);
        r.expandable = n.kind == "menu" && !n.children.empty();
        r.expanded = expanded_.count(e.key) > 0;
        auto s = stateOf(e);
        r.shown = s.shown;
        r.can_toggle = s.canToggle && n.kind != "separator";
        r.changed = s.changed;
        r.dim = !s.shown || e.group == 2 || (n.origin == Origin::Shell && !n.menu.empty() && !n.relocated);
        r.selected = idx == selected_;
        if (r.selected && !shared_) {
            r.can_up = reorderOf(e, true).possible;
            r.can_down = reorderOf(e, false).possible;
        }
        return r;
    };
    std::function<void(int, int)> add = [&](int idx, int depth) {
        rows.push_back(rowFor(idx, depth));
        const auto &e = entries_[size_t(idx)];
        bool open = !e.node ? groupOpen(e) : expanded_.count(e.key) > 0;
        if (open)
            for (int k : e.kids)
                add(k, depth + 1);
    };
    for (size_t i = 0; i < entries_.size(); ++i)
        if (!entries_[i].node && ((entries_[i].group != 2 && entries_[i].group != 4) || !entries_[i].kids.empty()))
            add(int(i), 0);
    ui_->global<MenuMapState>().set_rows(std::make_shared<slint::VectorModel<MapRow>>(rows));
}

void MenuMapController::pushPanels()
{
    const auto &st = ui_->global<MenuMapState>();
    std::vector<MapPanel> panels;
    std::vector<float> nextY;
    std::string links;
    float maxX = 0, maxY = 0;

    std::function<float(int, size_t, float)> place = [&](int idx, size_t col, float wantY) -> float {
        if (nextY.size() <= col)
            nextY.resize(col + 1, kMargin);
        const auto &e = entries_[size_t(idx)];
        float x = kMargin + float(col) * (kPanelWidth + kColumnGap);
        float y = std::max(nextY[col], wantY);
        float h = kHeader + float(e.kids.size()) * kRow + kPanelPad;
        nextY[col] = y + h + kPanelGap;
        maxX = std::max(maxX, x + kPanelWidth);
        maxY = std::max(maxY, y + h);

        MapPanel p{};
        p.key = idx;
        p.title = ss(!e.node ? groupTitle(e.group, e.kids.size()) : nodeTitle(*e.node));
        p.origin = ss(!e.node ? std::string() : e.node->origin == Origin::Shell ? std::string("shell") : e.node->source);
        p.x = x;
        p.y = y;
        p.height = h;
        auto rows = std::make_shared<slint::VectorModel<MapRow>>();
        for (size_t j = 0; j < e.kids.size(); ++j) {
            int k = e.kids[j];
            const auto &ke = entries_[size_t(k)];
            const auto &n = *ke.node;
            auto r = makeRow(k, 0, n.kind, nodeTitle(n));
            r.origin = ss(n.origin == Origin::Shell ? std::string("shell") : n.source);
            r.origin_label = ss(originLabel(ke));
            std::string kind;
            r.status = ss(statusOf(ke, &kind));
            r.status_kind = ss(kind);
            r.expandable = n.kind == "menu" && !n.children.empty();
            r.expanded = expanded_.count(ke.key) > 0;
            auto s = stateOf(ke);
            r.shown = s.shown;
            r.can_toggle = s.canToggle && n.kind != "separator";
            r.changed = s.changed;
            r.dim = !s.shown;
            r.selected = k == selected_;
            rows->push_back(r);
        }
        p.rows = rows;
        size_t at = panels.size();
        panels.push_back(p);
        (void)at;

        // Open submenus go in the next column, next to the item that opens them.
        for (size_t j = 0; j < e.kids.size(); ++j) {
            int k = e.kids[j];
            const auto &ke = entries_[size_t(k)];
            if (!ke.node || ke.node->kind != "menu" || ke.kids.empty() || !expanded_.count(ke.key))
                continue;
            float rowY = y + kHeader + float(j) * kRow + kRow / 2;
            float cy = place(k, col + 1, rowY - kHeader / 2);
            float x1 = x + kPanelWidth, x2 = x + kPanelWidth + kColumnGap, y2 = cy + kHeader / 2;
            links += "M " + fmt(x1) + " " + fmt(rowY) + " C " + fmt(x1 + kColumnGap / 2) + " " + fmt(rowY) + " " +
                     fmt(x2 - kColumnGap / 2) + " " + fmt(y2) + " " + fmt(x2) + " " + fmt(y2) + " ";
        }
        return y;
    };
    // The menu as it is: the items it leaves out are only in the list view.
    for (size_t i = 0; i < entries_.size(); ++i)
        if (!entries_[i].node && entries_[i].group != 2 && entries_[i].group != 4)
            place(int(i), 0, 0);

    st.set_panels(std::make_shared<slint::VectorModel<MapPanel>>(panels));
    st.set_links(ss(links.empty() ? std::string("M 0 0") : links));
    st.set_canvas_width(maxX + kMargin);
    st.set_canvas_height(maxY + kMargin);
}

void MenuMapController::pushDetail()
{
    const auto &st = ui_->global<MenuMapState>();
    MapDetail d{};
    d.key = -1;
    if (selected_ < 0 || selected_ >= int(entries_.size()) || !entries_[size_t(selected_)].node) {
        st.set_detail(d);
        return;
    }
    const auto &e = entries_[size_t(selected_)];
    const auto &n = *e.node;
    auto s = stateOf(e);
    d.key = selected_;
    d.title = ss(nodeTitle(n));
    d.kind_label = ss(n.kind == "menu" ? nsp::tr("Submenu") : n.kind == "separator" ? nsp::tr("Separator") : nsp::tr("Item"));
    d.origin = ss(n.origin == Origin::Shell ? std::string("shell") : n.source);
    d.shown = s.shown;
    d.can_toggle = s.canToggle && n.kind != "separator";

    std::string status, ruleLabel, rulePath;
    int ruleLine = 0;
    auto noteRule = [&](const menumap::Rule &r) {
        if (rulePath.empty()) {
            rulePath = nss::narrow(r.file.wstring());
            ruleLine = r.line;
            ruleLabel = nsp::trf("{}, line {}", fileLabel(r.file), r.line);
        }
    };

    if (n.origin == Origin::Shell) {
        d.origin_text = ss(nsp::tr("From your config"));
        d.file_label = ss(nsp::trf("{}, line {}", fileLabel(n.file), n.line));
        d.file_path = ss(nss::narrow(n.file.wstring()));
        d.line = n.line;
        if (!n.titleSource.empty())
            d.facts = ss(nsp::trf("Title from {}", n.titleSource));
        std::optional<std::string> menuProp, posProp, imageProp;
        if (auto doc = loadDecls(n.file, nullptr)) {
            d.conditions = ss(menumap::conditionText(*doc, size_t(n.line), size_t(n.column)));
            menuProp = menumap::shellItemProp(*doc, size_t(n.line), size_t(n.column), "menu");
            posProp = menumap::shellItemProp(*doc, size_t(n.line), size_t(n.column), "pos");
            imageProp = menumap::shellItemProp(*doc, size_t(n.line), size_t(n.column), "image");
        }
        // A file that came with Shell: what this page changed is in settings-app-map.nss.
        const auto &own = ownInfo(n);
        std::optional<std::string> ovVis, ovTitle, ovMenu, ovPos, ovImage;
        if (own.key) {
            ovVis = overrideProp(*own.key, "vis");
            ovTitle = overrideProp(*own.key, "title");
            ovMenu = overrideProp(*own.key, "menu");
            ovPos = overrideProp(*own.key, "pos");
            ovImage = overrideProp(*own.key, "image");
            if (ovImage)
                imageProp = ovImage;
        }
        auto line = [&](const std::string &s) { status += (status.empty() ? "" : "\n") + s; };
        // Whether this menu has it, as shell.exe worked it out for the sample.
        if (menumap::notInMenu(n)) {
            line(n.showsWhy == "find"   ? std::string(nsp::tr("Not in this menu: its find= leaves it out."))
                 : n.showsWhy == "vis"  ? std::string(nsp::tr("Not in this menu: its vis= hides it here."))
                 : n.showsWhy == "menu" ? std::string(nsp::tr("Not in this menu: the menu it is in isn't here."))
                 : n.showsWhy == "empty" ? std::string(nsp::tr("Not in this menu: none of its items show here, and Shell leaves out an empty menu."))
                                        : std::string(nsp::tr("Not in this menu: its where= leaves it out.")));
            if (n.showsSample)
                line(nsp::tr("That depends on the name or place of the file or folder, so it may show for others."));
        } else if (n.shows == "maybe")
            line(n.showsWhy == "menu"    ? std::string(nsp::tr("It is in a menu that shows only sometimes."))
                 : n.showsWhy == "empty" ? std::string(nsp::tr("Its items show only sometimes, and Shell leaves out an empty menu."))
                                      : std::string(nsp::tr("Shows only sometimes: it depends on something known only when the menu opens, such as a key or the window.")));
        if (n.vis == "hidden")
            line(ovVis ? std::string(nsp::tr("Hidden here. The change is kept in imports/settings-app-map.nss."))
                       : std::string(nsp::tr("Hidden by vis= in its own line.")));
        if (ovTitle)
            line(nsp::tr("Renamed here. The change is kept in imports/settings-app-map.nss."));
        if (n.relocated && ovMenu)
            line(nsp::trf("Moved here from {}. The change is kept in imports/settings-app-map.nss.",
                          n.movedFrom.empty() ? std::string(nsp::tr("the main menu")) : menumap::stripAccelerators(n.movedFrom)));
        else if (n.relocated)
            line(nsp::trf("Moved here from {} by menu= in its own line.",
                          n.movedFrom.empty() ? std::string(nsp::tr("the main menu")) : menumap::stripAccelerators(n.movedFrom)));
        else if (!n.menu.empty())
            line(nsp::trf("Its menu= names {}, which isn't in this menu, so it doesn't show here.",
                          n.menu == "/" ? std::string(nsp::tr("the main menu")) : menumap::stripAccelerators(n.menu)));
        else if (n.menuDynamic)
            line(nsp::tr("Its menu= depends on the selection, so the map shows it where it is written."));
        if (ovPos)
            line(nsp::trf("Placed by pos={}, kept in imports/settings-app-map.nss.", *ovPos));
        else if (posProp && !posProp->empty())
            line(nsp::trf("Placed by pos={} in its own line.", *posProp));
        d.can_rename = writable(n.file) && n.kind != "separator";
        d.rename_value = ss(n.title);
        d.rename_hint = ss(n.title.empty() ? n.titleSample : std::string());
        d.can_icon = d.can_rename && n.line > 0;
        d.icon_value = ss(imageProp && *imageProp != "null" ? menumap::imageText(*imageProp) : std::string());
        d.can_remove_icon = imageProp.has_value() && *imageProp != "null";
        d.can_reset_title = ovTitle.has_value() && !shared_;
        d.can_reset_icon = ovImage.has_value() && !shared_;

        // Move to: the main menu and Shell's menus, but not its own menu, itself or
        // the menus inside it.
        ownTargets_.clear();
        positions_.clear();
        const bool canMove = canMoveOwn(n) && !shared_ && e.group != 2 && e.group != 4;
        if (canMove) {
            std::string here = e.parent >= 0 ? entries_[size_t(e.parent)].key : std::string();
            auto writtenIn = lower(menumap::stripAccelerators(n.movedFrom));
            auto add = [&](const std::string &label, const std::vector<menumap::MenuStep> &steps, const std::string &path) {
                // Its own menu, where it is written: taking menu= out puts it there.
                bool home = lower(menumap::stripAccelerators(path)) == writtenIn;
                ownTargets_.push_back(Choice{ label, home ? std::string() : menumap::menuValue(steps) });
            };
            // Always first, as for Windows' items: for an item written in the main
            // menu it only takes menu= out.
            add(nsp::tr("Main menu"), {}, "");
            for (size_t i = 0; i < entries_.size(); ++i) {
                const auto &t = entries_[i];
                if (!t.node || t.group != 0 || t.node->kind != "menu" || t.steps.empty() || entries_[i].key == here)
                    continue;
                if (menumap::canMoveInto(entries_, int(i), selected_) && !inHiddenMenu(int(i)))
                    add(menumap::stripAccelerators(t.menuPath), t.steps, t.menuPath);
            }
            // Its place in the menu it is in.
            positions_.push_back(Choice{ nsp::tr("At the top"), nss::quoteString("top") });
            size_t index = 0;
            auto siblings = siblingsOf(e, &index);
            auto places = menumap::placesNextTo(siblings, index);
            // An item with pos=indexof() declared after this one isn't in the menu yet when this one
            // is placed, so it can't be named. Giving this one the same pos= puts it right before that
            // item: items with the same indexof() stay in the order they are declared.
            for (size_t i = 0; i < siblings.size(); ++i) {
                if (!siblings[i].laterInOrder || !siblings[i].shown || i == index)
                    continue;
                const auto &other = *entries_[size_t(entries_[size_t(e.parent)].kids[i])].node;
                auto expr = positionOf(other);
                if (expr.rfind("indexof(", 0) != 0)
                    continue;
                places.push_back(menumap::Place{ menumap::stripAccelerators(other.rawTitle), false, expr, i });
            }
            std::stable_sort(places.begin(), places.end(),
                             [](const menumap::Place &a, const menumap::Place &b) { return a.sibling < b.sibling; });
            for (const auto &p : places)
                positions_.push_back(Choice{ p.after ? nsp::trf("After {}", p.title) : nsp::trf("Before {}", p.title), p.pos });
            positions_.push_back(Choice{ nsp::tr("At the bottom"), nss::quoteString("bottom") });
            d.can_up = reorderOf(e, true).possible;
            d.can_down = reorderOf(e, false).possible;
        }
        d.can_move = canMove && !ownTargets_.empty();
        d.can_reset_menu = canMove && (own.key ? ovMenu.has_value() : menuProp.has_value());
        d.can_place = canMove;
        d.can_reset_position = canMove && (own.key ? ovPos.has_value() : posProp.has_value());
        if (!canMove && n.kind != "separator" && n.line > 0)
            d.move_note = ss(shared_ ? std::string(nsp::tr("The shared config is read-only here."))
                             : menumap::notInMenu(n) || e.group == 2
                                 ? std::string(nsp::tr("It isn't in this menu, so it has no place here. Open the tab where it shows to move it."))
                             : e.group == 4 ? std::string(nsp::tr("It is switched off, so it has no place in this menu. Turn it on and refresh to place it."))
                             : n.menuDynamic ? std::string(nsp::tr("Its menu= depends on the selection; change it with Edit code."))
                                             : std::string(nsp::tr("This file is read-only here.")));
        if (canMove)
            d.edit_note = ss(shippedNote(n.file));
        d.can_edit_code = writable(n.file) && n.line > 0;
        d.can_open = n.line > 0;
        d.toggle_note = ss(!s.canToggle ? s.note
                           : own.key ? nsp::trf("Turning it off adds a line to imports/settings-app-map.nss, so {} stays as it came with Shell and updates keep your change. Saved right away, with a snapshot first.",
                                                fileLabel(n.file))
                                     : std::string(nsp::tr("Turning it off adds vis=vis.remove to its line. Saved right away, with a snapshot first.")));
    } else {
        if (n.unlisted)
            d.origin_text = ss(nsp::tr("Not in the menu read here. Rules made here name it by its title, so they work wherever the menu has it."));
        else if (n.source == "windows")
            d.origin_text = ss(nsp::tr("Added by Windows"));
        else if (n.source == "program")
            d.origin_text = ss(nsp::trf("Added by {}", n.program.empty() ? std::string(nsp::tr("a program")) : n.program));
        else if (n.kind != "separator")
            d.origin_text = ss(nsp::tr("Added by Windows or an installed app; Shell couldn't tell which."));
        std::string detail = n.module;
        if (!n.handler.empty())
            detail += (detail.empty() ? "" : "\n") + n.handler;
        d.origin_detail = ss(detail);
        std::string facts;
        if (!n.id.empty())
            facts = "id." + n.id;
        if (!n.verb.empty())
            facts += (facts.empty() ? "" : "  ·  ") + nsp::trf("verb {}", n.verb);
        if (!n.path.empty())
            facts += (facts.empty() ? "" : "  ·  ") + nsp::trf("in {}", n.path);
        d.facts = ss(facts);

        if (n.unlisted && e.group == 2)
            status = nsp::tr("Not found in this menu (added by its title).");
        else if (e.movedIn)
            status = nsp::trf("Moved here from {}.", e.from.empty() ? std::string(nsp::tr("the main menu")) : e.from);
        else if (e.group == 2 && !n.moved.empty() && !menumap::isRootPath(n.moved))
            status = nsp::trf("Moved to {}, which isn't in this menu, so it doesn't show.", menumap::stripAccelerators(n.moved));
        for (int i : n.rules) {
            if (i < 0 || i >= int(tree_.rules.size()))
                continue;
            const auto &r = tree_.rules[size_t(i)];
            auto where = menumap::isMapFile(r.file) ? std::string(nsp::tr("a rule made here"))
                                                     : nsp::trf("{}, line {}", fileLabel(r.file), r.line);
            std::string what;
            if (r.vis == "hidden")
                what = nsp::trf("Hidden by {}.", where);
            else if (menumap::isRootPath(r.menu) && !r.menuDynamic)
                what = n.path.empty() ? nsp::trf("Kept in the main menu by {}, so later rules don't move it.", where)
                                      : nsp::trf("Moved to the main menu by {}.", where);
            else if (!r.menu.empty())
                what = nsp::trf("Moved to {} by {}.", menumap::stripAccelerators(r.menu), where);
            else if (!r.title.empty())
                what = nsp::trf("Renamed to {} by {}.", r.title, where);
            else if (r.hasPos)
                what = nsp::trf("Placed by {}.", where);
            else
                what = nsp::trf("Changed by {}.", where);
            status += (status.empty() ? "" : "\n") + what;
            if (!menumap::isMapFile(r.file))
                noteRule(r);
        }
        for (int i : n.maybe) {
            if (i < 0 || i >= int(tree_.rules.size()))
                continue;
            const auto &r = tree_.rules[size_t(i)];
            status += (status.empty() ? "" : "\n") +
                      nsp::trf("{}, line {} may change it, depending on what is selected.", fileLabel(r.file), r.line);
            noteRule(r);
        }
        bool named = !menumap::matchProps(n).empty() && !shared_;
        d.can_rename = named && n.kind != "separator";
        d.rename_value = ss(n.renamed.empty() ? n.title : n.renamed);
        d.can_reset_title = !mapLinesOf(n.rules, "title").empty() && !shared_;
        // Icon: the rule made here that sets it, saved or waiting to be saved.
        d.can_icon = d.can_rename;
        if (d.can_icon) {
            std::optional<std::string> image;
            bool own = false; // a rule made here sets it
            for (const auto &line : mapLinesOf(n.rules, "image")) {
                const auto *c = save_.pending().findRule(line);
                if (!(c && !c->add)) {
                    image = menumap::ruleImage(line);
                    own = true;
                }
            }
            const auto props = menumap::matchProps(n);
            for (const auto &[text, change] : save_.pending().rules())
                if (change.add && text.rfind("modify(" + props + " image=", 0) == 0) {
                    image = menumap::ruleImage(text);
                    own = true;
                }
            d.icon_value = ss(image && *image != "null" ? menumap::imageText(*image) : std::string());
            d.can_remove_icon = !(image && *image == "null");
            d.can_reset_icon = own;
        }
        // Move to: the main menu first ("/": out of a submenu, or back from a move
        // a rule in another file makes), then Shell's menus and Windows' submenus.
        // Place in this menu: pos= in a rule, among the items the menu has.
        positions_.clear();
        if (canPlaceWindows(e)) {
            positions_.push_back(Choice{ nsp::tr("At the top"), nss::quoteString("top") });
            size_t index = 0;
            auto siblings = siblingsOf(e, &index);
            for (const auto &p : menumap::placesNextTo(siblings, index))
                positions_.push_back(Choice{ p.after ? nsp::trf("After {}", p.title) : nsp::trf("Before {}", p.title), p.pos });
            positions_.push_back(Choice{ nsp::tr("At the bottom"), nss::quoteString("bottom") });
            d.can_place = true;
            d.can_up = reorderOf(e, true).possible;
            d.can_down = reorderOf(e, false).possible;
            for (const auto &line : mapLinesOf(n.rules, "pos"))
                if (menumap::isOwnPosLine(menumap::matchProps(n), line))
                    d.can_reset_position = true;
        }
        sysTargets_.clear();
        sysTargets_.push_back(MoveTarget{ nsp::tr("Main menu"), "/" });
        // Not a menu that is hidden or inside one: an item moved there vanishes.
        // Not itself or a menu inside it either, and only menus this tab's menu has.
        for (const auto &t : targets_) {
            if (menumap::canMoveInto(entries_, t.entry, selected_) && !inHiddenMenu(t.entry))
                sysTargets_.push_back(t);
        }
        d.can_move = named && n.kind != "separator";
        d.can_reset_menu = !mapLinesOf(n.rules, "menu").empty() && !shared_;
        if (!named && n.kind != "separator")
            d.move_note = ss(shared_ ? std::string(nsp::tr("The shared config is read-only here."))
                                     : std::string(nsp::tr("Its title changes with the selection, so a rule can't name it. Use the Config Editor.")));
        if (s.canToggle)
            d.toggle_note = ss(s.shown ? std::string(nsp::tr("Turning it off adds a rule that removes it from the menu. Save to apply."))
                                       : std::string(nsp::tr("Hidden by a rule made here. Turning it on removes that rule.")));
        else
            d.toggle_note = ss(s.note);
    }
    // The lists "Move to" and "Place" show for this item.
    std::vector<slint::SharedString> targets, positions;
    if (n.origin == Origin::Shell) {
        for (const auto &t : ownTargets_)
            targets.push_back(ss(menumap::elideMiddle(t.label)));
        for (const auto &p : positions_)
            positions.push_back(ss(menumap::elideMiddle(p.label)));
    } else {
        for (const auto &t : sysTargets_)
            targets.push_back(ss(menumap::elideMiddle(t.label)));
        for (const auto &p : positions_)
            positions.push_back(ss(menumap::elideMiddle(p.label)));
    }
    st.set_move_targets(std::make_shared<slint::VectorModel<slint::SharedString>>(targets));
    st.set_positions(std::make_shared<slint::VectorModel<slint::SharedString>>(positions));

    d.status = ss(status);
    d.rule_label = ss(ruleLabel);
    d.rule_path = ss(rulePath);
    d.rule_line = ruleLine;
    if (s.changed)
        d.pending = ss(n.hidden || !s.shown ? (s.shown ? std::string(nsp::tr("Shown again once you save."))
                                                       : std::string(nsp::tr("Hidden once you save.")))
                                            : std::string(nsp::tr("Changes once you save.")));
    st.set_detail(d);
}

void MenuMapController::select(int key)
{
    if (key < 0 || key >= int(entries_.size()) || !entries_[size_t(key)].node)
        return;
    selected_ = key;
    selectedKey_ = entries_[size_t(key)].key;
    const auto &st = ui_->global<MenuMapState>();
    st.set_detail_serial(st.get_detail_serial() + 1);
    push();
}

void MenuMapController::toggleExpand(int key)
{
    if (key < 0 || key >= int(entries_.size()))
        return;
    const auto &e = entries_[size_t(key)];
    if (!e.node && e.key != kOutGroup && e.key != kHiddenGroup) {
        if (!collapsed_.erase(e.key))
            collapsed_.insert(e.key);
    } else if (!expanded_.erase(e.key))
        expanded_.insert(e.key);
    push();
}

void MenuMapController::expandAll(bool on)
{
    if (!on) {
        expanded_.clear();
    } else {
        collapsed_.clear();
        for (const auto &e : entries_)
            if (e.node && e.node->kind == "menu" && !e.kids.empty())
                expanded_.insert(e.key);
    }
    push();
}

void MenuMapController::stageRule(const std::string &text, bool add, const std::string &label)
{
    save_.edit([&](PendingChanges &p) {
        if (add)
            p.addRule(text, label);
        else
            p.removeRule(text, label);
    });
}

void MenuMapController::toggle(int key, bool on)
{
    if (key < 0 || key >= int(entries_.size()) || !entries_[size_t(key)].node || save_.saving())
        return;
    const auto &e = entries_[size_t(key)];
    const auto &n = *e.node;
    auto s = stateOf(e);
    if (!s.canToggle || on == s.shown)
        return;

    if (n.origin == Origin::Shell) {
        const std::string reason = (on ? "Menu map: show " : "Menu map: hide ") + n.title;
        const auto &own = ownInfo(n);
        // Hidden by the vis=vis.remove older versions of this page put on its line, and
        // no override line hides it: showing it takes that out of its line.
        if (own.key && !(on && own.legacyHidden && !overrideProp(*own.key, "vis"))) {
            if (on && own.legacyHidden) {
                // Both: the line goes and its own line loses vis=vis.remove, in one save.
                auto doc = loadDecls(n.file, nullptr);
                std::string error;
                if (!doc || !menumap::setShellItemHidden(*doc, size_t(n.line), size_t(n.column), false, &error)) {
                    toast("error", nsp::tr("Not changed"), error);
                    return;
                }
                auto plan = overrides::planMapWrite(root_, [&](maprules::Rules &lines, std::string &) {
                    overrides::set(lines, *own.key, "vis", std::nullopt);
                    return true;
                });
                if (!plan.ok) {
                    toast("error", nsp::tr("Not changed"), plan.error);
                    return;
                }
                plan.writes.insert(plan.writes.begin(), nss::FileWrite{ n.file, doc->text(), doc->format() });
                commitWrites(std::move(plan.writes), reason, {});
                return;
            }
            saveOverride(n, reason, *own.key, "vis", on ? std::nullopt : std::optional<std::string>("vis.remove"));
            return;
        }
        saveShellEdit(n, reason, [&n, on](nss::NssDocument &doc, std::string &error) {
            return menumap::setShellItemHidden(doc, size_t(n.line), size_t(n.column), !on, &error);
        });
        return;
    }
    const std::string label = (on ? "show " : "hide ") + n.title;
    if (n.hidden) {
        // Hidden by rules made here: remove them (or put them back).
        for (const auto &line : s.mapLines)
            stageRule(line, !on, label);
    } else {
        stageRule(menumap::hideRule(n), !on, label);
    }
}

void MenuMapController::rename(const std::string &title)
{
    if (selected_ < 0 || !entries_[size_t(selected_)].node || save_.saving())
        return;
    const auto &n = *entries_[size_t(selected_)].node;
    auto t = std::string(nss::trim(title));
    if (t.empty())
        return;
    if (n.origin == Origin::Shell) {
        if (t == n.title)
            return;
        if (const auto &own = ownInfo(n); own.key) {
            // Back to the title it is written with: the line's title= goes.
            std::string_view written = own.key->item;
            const bool original = written.size() >= 2 && (written.front() == '\'' || written.front() == '"') &&
                                  written.back() == written.front() && written.substr(1, written.size() - 2) == t;
            saveOverride(n, "Menu map: rename " + n.title + " to " + t, *own.key, "title",
                         original ? std::nullopt : std::optional<std::string>(nss::quoteString(t)));
            return;
        }
        saveShellEdit(n, "Menu map: rename " + n.title + " to " + t, [&n, t](nss::NssDocument &doc, std::string &error) {
            return menumap::setShellItemTitle(doc, size_t(n.line), size_t(n.column), t, &error);
        });
        return;
    }
    const std::string label = "rename " + n.title;
    // Pending renames of this item give way to the new one.
    auto props = menumap::matchProps(n);
    std::vector<std::string> drop;
    for (const auto &[text, change] : save_.pending().rules())
        if (change.add && text.rfind("modify(" + props + " title=", 0) == 0)
            drop.push_back(text);
    for (const auto &text : drop)
        stageRule(text, false, label);
    for (const auto &line : mapLinesOf(n.rules, "title"))
        stageRule(line, false, label);
    if (t != n.title)
        stageRule(menumap::renameRule(n, t), true, label + " to " + t);
}

void MenuMapController::resetTitle()
{
    if (selected_ < 0 || !entries_[size_t(selected_)].node)
        return;
    const auto &n = *entries_[size_t(selected_)].node;
    if (n.origin == Origin::Shell) {
        if (const auto &own = ownInfo(n); own.key && !save_.saving() && !ui_->global<MenuMapState>().get_busy())
            saveOverride(n, "Menu map: original title for " + n.title, *own.key, "title", std::nullopt);
        return;
    }
    for (const auto &line : mapLinesOf(n.rules, "title"))
        stageRule(line, false, "original title for " + n.title);
}

void MenuMapController::dropIconRules(const Node &n, const std::string &label)
{
    auto props = menumap::matchProps(n);
    std::vector<std::string> drop;
    for (const auto &[text, change] : save_.pending().rules())
        if (change.add && text.rfind("modify(" + props + " image=", 0) == 0)
            drop.push_back(text);
    for (const auto &text : drop)
        stageRule(text, false, label);
    for (const auto &line : mapLinesOf(n.rules, "image"))
        stageRule(line, false, label);
}

void MenuMapController::setIcon(const std::string &typed)
{
    if (selected_ < 0 || !entries_[size_t(selected_)].node || save_.saving())
        return;
    const auto &n = *entries_[size_t(selected_)].node;
    if (n.kind == "separator")
        return;
    const bool none = nss::trim(typed).empty() || nss::trim(typed) == "null";
    const std::string value = none ? std::string("null") : menumap::imageValue(typed);
    if (value.empty())
        return;
    if (n.origin == Origin::Shell) {
        if (ui_->global<MenuMapState>().get_busy())
            return;
        if (const auto &own = ownInfo(n); own.key) {
            // image=null on the line: no icon, whatever its own line has.
            saveOverride(n, (none ? "Menu map: remove the icon of " : "Menu map: change the icon of ") + n.title, *own.key,
                         "image", value);
            return;
        }
        // No image= is no icon: "Remove icon" takes the property out.
        saveShellEdit(n, (none ? "Menu map: remove the icon of " : "Menu map: change the icon of ") + n.title,
                      [&n, value, none](nss::NssDocument &doc, std::string &error) {
                          return menumap::setShellItemProp(doc, size_t(n.line), size_t(n.column), "image",
                                                           none ? std::string() : value, &error);
                      });
        return;
    }
    auto rule = menumap::imageRule(n, value);
    if (rule.empty())
        return;
    const std::string label = (none ? "remove the icon of " : "change the icon of ") + n.title;
    dropIconRules(n, label);
    stageRule(rule, true, label);
}

void MenuMapController::resetIcon()
{
    if (selected_ < 0 || !entries_[size_t(selected_)].node || save_.saving())
        return;
    const auto &n = *entries_[size_t(selected_)].node;
    if (n.origin != Origin::Shell)
        dropIconRules(n, "original icon for " + n.title);
    else if (const auto &own = ownInfo(n); own.key && !ui_->global<MenuMapState>().get_busy())
        saveOverride(n, "Menu map: original icon for " + n.title, *own.key, "image", std::nullopt);
}

std::string MenuMapController::browseIcon()
{
    IFileOpenDialog *dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))))
        return {};
    DWORD flags = 0;
    dlg->GetOptions(&flags);
    dlg->SetOptions(flags | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_NODEREFERENCELINKS);
    const std::wstring title = nss::widen(nsp::tr("Choose an icon"));
    const std::wstring images = nss::widen(nsp::tr("Icons, images and programs"));
    const std::wstring allFiles = nss::widen(nsp::tr("All files"));
    dlg->SetTitle(title.c_str());
    COMDLG_FILTERSPEC filters[] = {
        { images.c_str(), L"*.ico;*.png;*.svg;*.bmp;*.jpg;*.jpeg;*.gif;*.exe;*.dll;*.lnk" },
        { allFiles.c_str(), L"*.*" },
    };
    dlg->SetFileTypes(UINT(std::size(filters)), filters);
    std::string picked;
    if (SUCCEEDED(dlg->Show(ui_->window().win32_hwnd()))) {
        IShellItem *result = nullptr;
        if (SUCCEEDED(dlg->GetResult(&result))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                picked = nss::narrow(path);
                CoTaskMemFree(path);
            }
            result->Release();
        }
    }
    dlg->Release();
    // A program or a DLL holds icons: ",0" is its first one, and the number can be changed.
    auto ext = lower(nss::narrow(fs::path(nss::widen(picked)).extension().wstring()));
    if (ext == ".exe" || ext == ".dll")
        picked += ",0";
    return picked;
}

namespace {

// pos= that names an item of the menu it leaves: it means nothing in another one.
bool relativePos(const std::string &pos) { return pos.rfind("before:", 0) == 0 || pos.rfind("after:", 0) == 0; }

} // namespace

void MenuMapController::moveTo(int index)
{
    if (selected_ < 0 || !entries_[size_t(selected_)].node || index < 0 || save_.saving())
        return;
    const auto &n = *entries_[size_t(selected_)].node;
    if (n.origin == Origin::Shell) {
        if (index >= int(ownTargets_.size()) || !canMoveOwn(n) || ui_->global<MenuMapState>().get_busy())
            return;
        const auto target = ownTargets_[size_t(index)];
        const bool dropPos = relativePos(n.pos);
        reveal_ = true;
        if (const auto &own = ownInfo(n); own.key) {
            // Its own menu ("" from the list): the line's menu= goes.
            saveOverride(n, "Menu map: move " + n.title + " to " + target.label, *own.key, "menu",
                         target.value.empty() ? std::nullopt : std::optional<std::string>(target.value),
                         dropPos ? "pos" : "", std::nullopt);
            return;
        }
        saveShellEdit(n, "Menu map: move " + n.title + " to " + target.label,
                      [&n, target, dropPos](nss::NssDocument &doc, std::string &error) {
                          if (!menumap::setShellItemProp(doc, size_t(n.line), size_t(n.column), "menu", target.value, &error))
                              return false;
                          return !dropPos || menumap::setShellItemProp(doc, size_t(n.line), size_t(n.column), "pos", "", &error);
                      });
        return;
    }
    if (index >= int(sysTargets_.size()) || menumap::matchProps(n).empty())
        return;
    const auto target = sysTargets_[size_t(index)];
    const bool toMain = target.path == "/";
    const std::string label = "move " + n.title + " to " + (toMain ? std::string("the main menu") : menumap::stripAccelerators(target.path));
    auto props = menumap::matchProps(n);
    std::vector<std::string> drop;
    for (const auto &[text, change] : save_.pending().rules())
        if (change.add && text.rfind("modify(" + props + " menu=", 0) == 0)
            drop.push_back(text);
    for (const auto &text : drop)
        stageRule(text, false, label);
    for (const auto &line : mapLinesOf(n.rules, "menu"))
        stageRule(line, false, label);
    // In the main menu and no rule moves it: taking out the rules made here (and
    // the pending ones) is all it needs. When a rule moves it, menu="/" here keeps
    // it in the main menu even against a later file such as modify.nss (shell.dll
    // leaves an item menu='/' put in the main menu there).
    if (toMain && n.path.empty() && n.moved.empty())
        return;
    stageRule(menumap::moveRule(n, target.path), true, label);
}

void MenuMapController::resetMenu()
{
    if (selected_ < 0 || !entries_[size_t(selected_)].node)
        return;
    const auto &n = *entries_[size_t(selected_)].node;
    if (n.origin == Origin::Shell) {
        if (!canMoveOwn(n) || save_.saving() || ui_->global<MenuMapState>().get_busy())
            return;
        const bool dropPos = relativePos(n.pos);
        reveal_ = true;
        if (const auto &own = ownInfo(n); own.key) {
            saveOverride(n, "Menu map: put " + n.title + " back", *own.key, "menu", std::nullopt, dropPos ? "pos" : "",
                         std::nullopt);
            return;
        }
        saveShellEdit(n, "Menu map: put " + n.title + " back", [&n, dropPos](nss::NssDocument &doc, std::string &error) {
            if (!menumap::setShellItemProp(doc, size_t(n.line), size_t(n.column), "menu", "", &error))
                return false;
            return !dropPos || menumap::setShellItemProp(doc, size_t(n.line), size_t(n.column), "pos", "", &error);
        });
        return;
    }
    for (const auto &line : mapLinesOf(n.rules, "menu"))
        stageRule(line, false, "put " + n.title + " back");
}

void MenuMapController::addUnlisted(const std::string &title)
{
    if (!haveTree_ || !tree_.ok || !tree_.systemError.empty() || shared_)
        return;
    auto name = menumap::itemName(title);
    if (name.empty())
        return;
    // Listed already (in the main menu, or added before): select that one.
    auto find = [&]() -> int {
        for (size_t i = 0; i < entries_.size(); ++i)
            if (entries_[i].node && entries_[i].node->origin == Origin::System &&
                ((entries_[i].group == 1 && entries_[i].depth == 1) || entries_[i].node->unlisted) &&
                lower(entries_[i].node->name) == lower(name))
                return int(i);
        return -1;
    };
    if (find() < 0) {
        auto &typed = typed_[context_];
        typed.push_back(name);
        menumap::addUnlisted(tree_, { name });
        buildEntries();
    }
    if (int i = find(); i >= 0) {
        selected_ = i;
        selectedKey_ = entries_[size_t(i)].key;
        collapsed_.erase("w");
        collapsed_.erase(kMenuGroup);
        if (entries_[size_t(i)].group == 2)
            expanded_.insert(kOutGroup);
        const auto &st = ui_->global<MenuMapState>();
        st.set_detail_serial(st.get_detail_serial() + 1);
    }
    push();
}

void MenuMapController::place(int index)
{
    if (selected_ < 0 || !entries_[size_t(selected_)].node || index < 0 || index >= int(positions_.size()) || save_.saving() ||
        ui_->global<MenuMapState>().get_busy())
        return;
    const auto &n = *entries_[size_t(selected_)].node;
    if (n.origin != Origin::Shell) {
        if (canPlaceWindows(entries_[size_t(selected_)]))
            setWindowsPos(n, positions_[size_t(index)].value, "place " + n.title + " " + positions_[size_t(index)].label);
        return;
    }
    if (!canMoveOwn(n))
        return;
    const auto choice = positions_[size_t(index)];
    reveal_ = true;
    if (const auto &own = ownInfo(n); own.key) {
        saveOverride(n, "Menu map: place " + n.title + " " + choice.label, *own.key, "pos",
                     choice.value.empty() ? std::nullopt : std::optional<std::string>(choice.value));
        return;
    }
    saveShellEdit(n, "Menu map: place " + n.title + " " + choice.label, [&n, choice](nss::NssDocument &doc, std::string &error) {
        return menumap::setShellItemProp(doc, size_t(n.line), size_t(n.column), "pos", choice.value, &error);
    });
}

void MenuMapController::resetPosition()
{
    if (selected_ < 0 || !entries_[size_t(selected_)].node || save_.saving() || ui_->global<MenuMapState>().get_busy())
        return;
    const auto &n = *entries_[size_t(selected_)].node;
    if (n.origin != Origin::Shell) {
        if (canPlaceWindows(entries_[size_t(selected_)]))
            setWindowsPos(n, std::string(), "put " + n.title + " in Windows' order");
        return;
    }
    if (!canMoveOwn(n))
        return;
    reveal_ = true;
    if (const auto &own = ownInfo(n); own.key) {
        saveOverride(n, "Menu map: put " + n.title + " in its written order", *own.key, "pos", std::nullopt);
        return;
    }
    saveShellEdit(n, "Menu map: put " + n.title + " in its written order", [&n](nss::NssDocument &doc, std::string &error) {
        return menumap::setShellItemProp(doc, size_t(n.line), size_t(n.column), "pos", "", &error);
    });
}

void MenuMapController::reorder(int key, bool up)
{
    if (key < 0 || key >= int(entries_.size()) || !entries_[size_t(key)].node || save_.saving() ||
        ui_->global<MenuMapState>().get_busy() || shared_)
        return;
    const auto &e = entries_[size_t(key)];
    const auto &n = *e.node;
    auto plan = reorderOf(e, up);
    if (!plan.possible)
        return;
    size_t index = 0;
    auto siblings = siblingsOf(e, &index);
    menumap::Sibling anchor = plan.text ? siblings[plan.anchor] : menumap::Sibling{};
    if (key != selected_) {
        selected_ = key;
        selectedKey_ = e.key;
    }
    if (n.origin != Origin::Shell) {
        setWindowsPos(n, plan.pos, std::string("move ") + n.title + (up ? " up" : " down"));
        return;
    }
    reveal_ = true;
    if (const auto &own = ownInfo(n); own.key) {
        // A file that came with Shell keeps its order: pos= on the line (reorderOf()).
        saveOverride(n, std::string("Menu map: move ") + n.title + (up ? " up" : " down"), *own.key, "pos", plan.pos);
        return;
    }
    std::string *select = &pendingSelect_;
    saveShellEdit(n, std::string("Menu map: move ") + n.title + (up ? " up" : " down"),
                  [&n, plan, anchor, select](nss::NssDocument &doc, std::string &error) {
                      if (plan.text) {
                          // Its declaration moves past the other one; it keeps its column.
                          size_t line = 0;
                          std::string why;
                          if (menumap::moveDeclaration(doc, size_t(n.line), size_t(n.column), size_t(anchor.line),
                                                       size_t(anchor.column), plan.after, &why, &line)) {
                              *select = shellKey(n.file, int(line), n.column);
                              return true;
                          }
                          if (plan.pos.empty()) {
                              error = why;
                              return false;
                          }
                      }
                      return menumap::setShellItemProp(doc, size_t(n.line), size_t(n.column), "pos", plan.pos, &error);
                  });
}

void MenuMapController::saveOverride(const Node &n, const std::string &reason, const overrides::Key &key,
                                     std::string_view name, const std::optional<std::string> &value, std::string_view name2,
                                     const std::optional<std::string> &value2)
{
    if (!writable(n.file) || shellExe_.empty() || save_.saving() || ui_->global<MenuMapState>().get_busy())
        return;
    auto plan = overrides::planMapWrite(root_, [&](maprules::Rules &lines, std::string &) {
        overrides::set(lines, key, name, value);
        if (!name2.empty())
            overrides::set(lines, key, name2, value2);
        return true;
    });
    if (!plan.ok) {
        reveal_ = false;
        toast("error", nsp::tr("Not saved"), plan.error);
        return;
    }
    if (plan.writes.empty()) {
        reveal_ = false;
        return;
    }
    commitWrites(std::move(plan.writes), reason, {});
}

void MenuMapController::saveShellEdit(const Node &n, const std::string &reason,
                                      const std::function<bool(nss::NssDocument &, std::string &)> &edit)
{
    if (!writable(n.file) || shellExe_.empty())
        return;
    auto doc = loadDecls(n.file, nullptr);
    std::string error;
    if (!doc) {
        toast("error", nsp::tr("Not saved"), nsp::trf("{} couldn't be read.", fileLabel(n.file)));
        return;
    }
    auto before = doc->text();
    pendingSelect_.clear();
    if (!edit(*doc, error)) {
        reveal_ = false;
        toast("error", nsp::tr("Not changed"), error);
        return;
    }
    std::string select = std::exchange(pendingSelect_, {});
    if (doc->text() == before)
        return;
    commitWrites({ nss::FileWrite{ n.file, doc->text(), doc->format() } }, reason, select);
}

void MenuMapController::commitWrites(std::vector<nss::FileWrite> writes, const std::string &reason, const std::string &select)
{
    ui_->global<MenuMapState>().set_busy(true);
    worker_.post([this, writes = std::move(writes), reason, root = root_, exe = shellExe_, select] {
        nss::ConfigStore store(root);
        nss::SaveOptions options;
        options.reason = reason;
        options.validator = nss::makeShellCheckValidator(exe);
        auto result = store.save(writes, options);
        slint::invoke_from_event_loop([this, result = std::move(result), root, select] {
            ui_->global<MenuMapState>().set_busy(false);
            if (result.ok) {
                if (!select.empty())
                    selectedKey_ = select;
                toast("ok", nsp::tr("Saved"), result.snapshotId.empty() ? std::string(nsp::tr("No changes were needed."))
                                                                         : nsp::trf("Snapshot {} was taken first.", result.snapshotId));
                save_.reloadConfig(); // the pages that read the config, this one too
                return;
            }
            std::string detail = result.error;
            if (!result.check.ok && !result.check.message.empty()) {
                auto outcome = editor::parseCheck(result.check.message, {}, root.parent_path());
                for (const auto &i : outcome.issues)
                    if (i.error) {
                        detail = i.message;
                        break;
                    }
                toast("error", nsp::tr("Not saved: the config would fail to load"), detail);
                return;
            }
            toast("error", nsp::tr("Couldn't save"), detail);
        });
    });
}

void MenuMapController::editCode()
{
    if (selected_ < 0 || !entries_[size_t(selected_)].node)
        return;
    const auto &n = *entries_[size_t(selected_)].node;
    if (n.origin != Origin::Shell || !writable(n.file) || n.line <= 0)
        return;
    std::string error;
    auto doc = loadDecls(n.file, &error);
    auto block = doc ? menumap::findBlock(*doc, size_t(n.line), size_t(n.column)) : std::nullopt;
    if (!block) {
        toast("error", nsp::tr("Couldn't open the code"), doc ? nsp::trf("{} has no declaration on line {}.", fileLabel(n.file), n.line)
                                                               : error);
        return;
    }
    editFile_ = n.file;
    editLine_ = size_t(n.line);
    editColumn_ = size_t(n.column);
    editOriginal_ = block->text;
    editDoc_.reset(code::normalizeNewlines(block->text));
    const auto &st = ui_->global<MenuMapState>();
    st.set_edit_title(ss(n.title.empty() ? std::string(nsp::tr("(no title)")) : n.title));
    st.set_edit_file_label(ss(nsp::trf("{}, line {}", fileLabel(n.file), n.line)));
    st.set_edit_text(ss(editDoc_.display()));
    editRows_.update(hl::highlight(editDoc_.text(), editDoc_.tabWidth(), &editDoc_.glyphs()));
    st.set_edit_lines(editRows_.model());
    st.set_edit_error("");
    st.set_edit_dirty(false);
    st.set_editing(true);
}

// An edit or a command in the code box (see CodeDocument.h).
void MenuMapController::editChanged(const code::Result &r)
{
    const auto &st = ui_->global<MenuMapState>();
    if (r.display)
        st.set_edit_text(ss(editDoc_.display()));
    if (!r.edited)
        return;
    editRows_.update(hl::highlight(editDoc_.text(), editDoc_.tabWidth(), &editDoc_.glyphs()));
    st.set_edit_dirty(editDoc_.text() != code::normalizeNewlines(editOriginal_));
    st.set_edit_error("");
}

void MenuMapController::editCancel()
{
    ui_->global<MenuMapState>().set_editing(false);
    editFile_.clear();
}

void MenuMapController::editSave()
{
    const auto &st = ui_->global<MenuMapState>();
    if (editFile_.empty() || st.get_busy())
        return;
    // Back to the file's own line ends.
    const bool crlf = editOriginal_.find("\r\n") != std::string::npos;
    const std::string editText = editor::fromEditorText(editDoc_.text(), crlf ? nss::Eol::CRLF : nss::Eol::LF);
    if (editText == editOriginal_) {
        editCancel();
        return;
    }
    std::string error;
    auto doc = loadDecls(editFile_, &error);
    auto block = doc ? menumap::findBlock(*doc, editLine_, editColumn_) : std::nullopt;
    if (!block || block->text != editOriginal_) {
        st.set_edit_error(ss(nsp::tr("The file changed since this code was opened. Cancel, then open it again.")));
        return;
    }
    if (!menumap::replaceBlock(*doc, *block, editText, &error)) {
        st.set_edit_error(ss(nsp::trf("Not saved: {}", error)));
        return;
    }
    st.set_busy(true);
    auto title = str(st.get_edit_title());
    worker_.post([this, write = nss::FileWrite{ editFile_, doc->text(), doc->format() }, title, root = root_, exe = shellExe_] {
        nss::ConfigStore store(root);
        nss::SaveOptions options;
        options.reason = "Menu map: edit the code of " + title;
        options.validator = nss::makeShellCheckValidator(exe);
        auto result = store.save({ write }, options);
        slint::invoke_from_event_loop([this, result = std::move(result), root] {
            const auto &st = ui_->global<MenuMapState>();
            st.set_busy(false);
            if (result.ok) {
                editCancel();
                toast("ok", nsp::tr("Saved"), result.snapshotId.empty() ? std::string(nsp::tr("No changes were needed."))
                                                                         : nsp::trf("Snapshot {} was taken first.", result.snapshotId));
                save_.reloadConfig();
                return;
            }
            std::string detail = result.error;
            if (!result.check.ok && !result.check.message.empty()) {
                auto outcome = editor::parseCheck(result.check.message, {}, root.parent_path());
                for (const auto &i : outcome.issues)
                    if (i.error) {
                        detail = i.message;
                        if (i.line > 0)
                            detail = nsp::trf("line {}: {}", i.line, i.message);
                        break;
                    }
                st.set_edit_error(ss(nsp::trf("Not saved: the config would fail to load. {}", detail)));
                return;
            }
            st.set_edit_error(ss(nsp::trf("Couldn't save: {}", detail)));
        });
    });
}

void MenuMapController::openInEditor(const std::string &path, int line)
{
    if (path.empty())
        return;
    ui_->global<AppState>().set_page(kEditorPage);
    jumpTimer_.start(slint::TimerMode::SingleShot, 150ms, [this, path, line] {
        ui_->global<EditorState>().invoke_open_at(ss(path), line);
    });
}
