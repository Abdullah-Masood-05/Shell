// Tests for the Context Menus and Menu Builder logic (no UI): MenuModel,
// MenuWriter and ConfigRules. The last cases run the real shell.exe from
// src/bin against a per-user config seeded with `shell.exe -silent
// -config:init` under a temporary %APPDATA%.

#include "doctest.h"

#include "ConfigRules.h"
#include "MenuModel.h"
#include "MenuWriter.h"
#include "Tr.h"
#include "WindowsTitles.h"

#include "nss/ConfigStore.h"
#include "nss/NssDocument.h"
#include "nss/Text.h"

#include <windows.h>

#include <atomic>
#include <fstream>
#include <map>
#include <optional>

namespace fs = std::filesystem;

namespace {

fs::path binDir() { return fs::path(SETTINGS_SOURCE_BIN).lexically_normal(); }
fs::path shellExe() { return binDir() / L"shell.exe"; }

std::string readAll(const fs::path &p)
{
    std::string s;
    nss::readFile(p, s);
    return s;
}

struct TempDir
{
    fs::path path;
    TempDir()
    {
        static std::atomic<int> n{ 0 };
        path = fs::temp_directory_path() /
               (L"settings-menus-tests-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++n));
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

fs::path seedConfig(const fs::path &appData)
{
    SetEnvironmentVariableW(L"APPDATA", appData.c_str());
    std::wstring cmd = L"\"" + shellExe().wstring() + L"\" -silent -config:init";
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    REQUIRE(CreateProcessW(shellExe().c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                           nullptr, &si, &pi));
    WaitForSingleObject(pi.hProcess, 30000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    auto root = appData / L"Nilesoft" / L"Shell" / L"shell.nss";
    REQUIRE(fs::is_regular_file(root));
    return root;
}

bool haveShell() { return fs::is_regular_file(shellExe()) && fs::is_regular_file(binDir() / L"shell.dll"); }

// A tree that uses every field the builder edits.
menus::Tree sampleTree()
{
    using namespace menus;
    Node tools = makeNode(Kind::Menu);
    tools.title = "Tools";
    tools.image = "\\uE0F3";
    setLocation(tools, Location::Extensions, ".txt .MD");
    tools.mode = "multiple";

    Node notepad = makeNode(Kind::Item);
    notepad.title = "Open in &Notepad";
    notepad.cmd = "notepad.exe";
    notepad.args = "\"@sel.path\"";
    notepad.keys = "Ctrl+E";
    notepad.tip = "Opens the file";
    notepad.sep = "after";

    Node more = makeNode(Kind::Menu);
    more.title = "More";
    Node dns = makeNode(Kind::Item);
    dns.title = "Flush DNS";
    dns.cmd = "cmd.exe";
    dns.args = "/c ipconfig /flushdns";
    dns.admin = true;
    dns.window = "hidden";
    more.children.push_back(dns);

    tools.children = { notepad, makeNode(Kind::Separator), more };

    Node hi = makeNode(Kind::Item);
    hi.title = "Say \"hi\"";
    hi.where = "sel.count > 1";
    hi.cmd = "msg";
    hi.args = "* it's me";
    return { tools, hi };
}

const char *kGolden =
    "// Nilesoft Shell Pro keeps this file. You can edit it; the app keeps your changes.\r\n"
    "// Edit these menus on the Menu Builder page of Nilesoft Shell Pro.\r\n"
    "\r\n"
    "menu(title=\"Tools\" image=\\uE0F3 type='file' find='.txt|.md' mode=\"multiple\")\r\n"
    "{\r\n"
    "\titem(title=\"Open in &Notepad\" cmd='notepad.exe' args='\"@sel.path\"' keys=\"Ctrl+E\" tip=\"Opens the file\" sep=\"after\")\r\n"
    "\tseparator\r\n"
    "\tmenu(title=\"More\")\r\n"
    "\t{\r\n"
    "\t\titem(title=\"Flush DNS\" cmd='cmd.exe' args='/c ipconfig /flushdns' admin window=hidden)\r\n"
    "\t}\r\n"
    "}\r\n"
    "\r\n"
    "item(title=\"Say \\\"hi\\\"\" where=sel.count > 1 cmd='msg' args=`* it's me`)\r\n";

} // namespace

TEST_CASE("menu writer: golden output")
{
    auto text = menus::MenuWriter::generate(sampleTree());
    CHECK(text == kGolden);
    // Deterministic, and LF when asked.
    CHECK(menus::MenuWriter::generate(sampleTree()) == text);
    auto lf = menus::MenuWriter::generate(sampleTree(), nss::Eol::LF);
    CHECK(lf.find('\r') == std::string::npos);

    // An empty tree is just the header.
    CHECK(menus::MenuWriter::generate({}) ==
          "// Nilesoft Shell Pro keeps this file. You can edit it; the app keeps your changes.\r\n"
          "// Edit these menus on the Menu Builder page of Nilesoft Shell Pro.\r\n");

    // Quoting: interpolated strings fall back from '...' to `...` to "...".
    CHECK(menus::MenuWriter::interpolatedString("a b") == "'a b'");
    CHECK(menus::MenuWriter::interpolatedString("it's") == "`it's`");
    CHECK(menus::MenuWriter::interpolatedString("it's `x`") == "\"it's `x`\"");
}

TEST_CASE("menu writer: arguments that look like an email address")
{
    using menus::MenuWriter;
    CHECK(MenuWriter::looksLikeEmail("test.test@test.com"));
    CHECK(MenuWriter::looksLikeEmail("--to name@mail.com"));
    CHECK(MenuWriter::looksLikeEmail("a_b%c+d-e@x9"));
    // A doubled @ is the escape for a plain one; a leading @ or one before a space or ( is an expression.
    CHECK_FALSE(MenuWriter::looksLikeEmail("name@@mail.com"));
    CHECK_FALSE(MenuWriter::looksLikeEmail("@sel.path"));
    CHECK_FALSE(MenuWriter::looksLikeEmail("\"@sel.path\" --x=@sel.name"));
    CHECK_FALSE(MenuWriter::looksLikeEmail("a @(sel.path)"));
    CHECK_FALSE(MenuWriter::looksLikeEmail("a@ b"));
    CHECK_FALSE(MenuWriter::looksLikeEmail("a@"));
    CHECK_FALSE(MenuWriter::looksLikeEmail("@"));
    CHECK_FALSE(MenuWriter::looksLikeEmail(""));
}

TEST_CASE("menu model: round trip parse -> tree -> generate")
{
    auto tree = sampleTree();
    auto parsed = menus::parse(menus::MenuWriter::generate(tree));
    CHECK(parsed.warnings.empty());
    CHECK(parsed.tree == tree);
    CHECK(menus::MenuWriter::generate(parsed.tree) == kGolden);

    // A hand-written file: aliases, enum names and expressions. Whatever the
    // builder doesn't edit is kept verbatim, and a second round trip is stable.
    const char *hand = "menu(title='Dev' type=\"dir|back\" mode=mode.single sep=sep.bottom image=icon.code vis=key.shift())\n"
                       "{\n"
                       "  item(title=loc.open cmd=\"code.exe\" arg='\"@sel.path\"' window=window.hidden admin=true)\n"
                       "  sep\n"
                       "}\n"
                       "modify(find='x' vis=vis.remove)\n";
    auto p1 = menus::parse(hand);
    REQUIRE(p1.tree.size() == 1);
    CHECK(p1.warnings.size() == 1); // the modify rule
    const auto &dev = p1.tree[0];
    CHECK(dev.title == "Dev");
    CHECK(dev.type == "dir|back");
    CHECK(dev.mode == "single");
    CHECK(dev.sep == "after");
    CHECK(dev.image == "icon.code");
    REQUIRE(dev.extra.size() == 1);
    CHECK(dev.extra[0].name == "vis");
    CHECK(dev.extra[0].value == "key.shift()");
    REQUIRE(dev.children.size() == 2);
    const auto &open = dev.children[0];
    CHECK(open.title.empty());
    REQUIRE(open.extra.size() == 1);
    CHECK(open.extra[0].value == "loc.open");
    CHECK(open.cmd == "code.exe");
    CHECK(open.args == "\"@sel.path\"");
    CHECK(open.window == "hidden");
    CHECK(open.admin);
    CHECK(dev.children[1].kind == menus::Kind::Separator);
    CHECK(menus::locationOf(dev) == menus::Location::Custom);

    auto g1 = menus::MenuWriter::generate(p1.tree);
    CHECK(g1.find("item(cmd='code.exe' args='\"@sel.path\"' admin window=hidden title=loc.open)") != std::string::npos);
    auto p2 = menus::parse(g1);
    CHECK(p2.tree == p1.tree);
    CHECK(menus::MenuWriter::generate(p2.tree) == g1);
}

TEST_CASE("menu model: locations")
{
    using namespace menus;
    Node n = makeNode(Kind::Item);
    CHECK(locationOf(n) == Location::Everywhere);
    setLocation(n, Location::Folders);
    CHECK(n.type == "dir");
    CHECK(locationOf(n) == Location::Folders);
    setLocation(n, Location::Extensions, "txt, .LOG *.md");
    CHECK(n.type == "file");
    CHECK(n.find == ".txt|.log|.md");
    CHECK(locationOf(n) == Location::Extensions);
    CHECK(findToExtensions(n.find) == ".txt .log .md");
    n.where = "sel.count > 1";
    CHECK(locationOf(n) == Location::Custom);
    setLocation(n, Location::Everywhere);
    CHECK(n.type.empty());
    CHECK(n.find.empty());
    CHECK(n.where.empty());
}

TEST_CASE("menu model: tree edits")
{
    using namespace menus;
    Tree t;
    auto a = add(t, {}, makeNode(Kind::Item));       // [item]
    REQUIRE(a);
    CHECK(*a == Path{ 0 });
    auto m = add(t, {}, makeNode(Kind::Menu));       // [item, menu]
    CHECK(*m == Path{ 1 });
    auto c = add(t, *m, makeNode(Kind::Item));       // into the menu
    CHECK(*c == Path{ 1, 0 });
    auto s = add(t, *c, makeNode(Kind::Separator));  // after the child
    CHECK(*s == Path{ 1, 1 });
    CHECK(flatten(t).size() == 4);
    CHECK(flatten(t)[3].depth == 1);

    CHECK(!moveUp(t, { 0 }));
    CHECK(!moveDown(t, { 1 }));
    auto up = moveUp(t, { 1, 1 });
    CHECK(*up == Path{ 1, 0 });
    CHECK(t[1].children[0].kind == Kind::Separator);

    // Outdent the item out of the menu, then indent it back in.
    auto out = outdent(t, { 1, 1 });
    REQUIRE(out);
    CHECK(*out == Path{ 2 });
    CHECK(t.size() == 3);
    auto in = indent(t, { 2 });
    REQUIRE(in);
    CHECK(*in == Path{ 1, 1 });
    CHECK(!indent(t, { 1 }));  // the previous sibling is an item

    auto d = duplicate(t, { 1 });
    CHECK(*d == Path{ 2 });
    CHECK(t[2] == t[1]);
    auto r = remove(t, { 2 });
    CHECK(*r == Path{ 1 });     // the previous sibling
    r = remove(t, { 1, 0 });
    CHECK(*r == Path{ 1, 0 });  // the next sibling took its place
    r = remove(t, { 1, 0 });
    CHECK(*r == Path{ 1 });     // nothing left: the parent
    CHECK(t[1].children.empty());
    CHECK(rowOf(t, { 1 }) == 1);
}

TEST_CASE("menu writer: the import is added once")
{
    auto root = nss::NssDocument::fromText("import 'imports/theme.nss'\r\n");
    CHECK(menus::MenuWriter::ensureImported(root));
    CHECK(root.text() == "import 'imports/theme.nss'\r\nimport 'imports/settings-app-menus.nss'\r\n");
    CHECK(!menus::MenuWriter::ensureImported(root));
    CHECK(root.text() == "import 'imports/theme.nss'\r\nimport 'imports/settings-app-menus.nss'\r\n");

    // Turned off on the Context Menus page: left off.
    auto off = nss::NssDocument::fromText("// import 'imports/settings-app-menus.nss'\r\n");
    CHECK(menus::MenuWriter::findImport(off) == 0);
    CHECK(!menus::MenuWriter::ensureImported(off));

    // No line break at the end of the file.
    auto bare = nss::NssDocument::fromText("settings{}");
    CHECK(menus::MenuWriter::ensureImported(bare));
    CHECK(bare.text() == "settings{}\r\nimport 'imports/settings-app-menus.nss'");
}

TEST_CASE("context menus: module toggles give exact text")
{
    const std::string text = "import 'imports/theme.nss'\r\n"
                             "import 'imports/images.nss'\r\n"
                             "import lang 'imports/lang/en.nss'\r\n"
                             "\timport 'imports/goto.nss' // jump\r\n"
                             "// import 'imports/develop.nss'\r\n"
                             "import 'imports/settings-app.nss'\r\n";
    auto doc = nss::NssDocument::fromText(text);
    auto mods = rules::listModules(doc);
    REQUIRE(mods.size() == 4); // not the lang import, not settings-app.nss
    CHECK(mods[0].title == "Theme");
    CHECK(mods[1].locked);     // images.nss
    CHECK(mods[2].name == "goto");
    CHECK(mods[2].title == "Go to");
    CHECK(mods[2].enabled);
    CHECK(mods[3].name == "develop");
    CHECK(!mods[3].enabled);

    CHECK(rules::setModuleEnabled(doc, mods[2].importIndex, false));
    CHECK(rules::setModuleEnabled(doc, mods[3].importIndex, true));
    CHECK(doc.text() == "import 'imports/theme.nss'\r\n"
                        "import 'imports/images.nss'\r\n"
                        "import lang 'imports/lang/en.nss'\r\n"
                        "\t// import 'imports/goto.nss' // jump\r\n"
                        "import 'imports/develop.nss'\r\n"
                        "import 'imports/settings-app.nss'\r\n");
    mods = rules::listModules(doc);
    CHECK(!mods[2].enabled);
    CHECK(mods[3].enabled);
    CHECK(rules::setModuleEnabled(doc, mods[2].importIndex, true));
    CHECK(rules::setModuleEnabled(doc, mods[3].importIndex, false));
    CHECK(doc.text() == text);
}

TEST_CASE("context menus: rule toggles give exact text")
{
    const std::string text = "// Remove items by identifiers\r\n"
                             "modify(mode=mode.multiple\r\n"
                             "\twhere=this.id(id.restore_previous_versions,id.cast_to_device)\r\n"
                             "\tvis=vis.remove)\r\n"
                             "\r\n"
                             "  modify(find=\"unpin*\" pos=\"bottom\" menu=\"Pin/Unpin\")\r\n"
                             "modify(where=sel.count > 2 && this.id==id.copy title='x') modify(find='y' vis=hidden)\r\n";
    auto doc = nss::NssDocument::fromText(text);
    auto list = rules::listRules(doc);
    REQUIRE(list.size() == 4);

    CHECK(list[0].summary == "Hides \xE2\x80\x9CRestore previous versions\xE2\x80\x9D and \xE2\x80\x9C" "Cast to device\xE2\x80\x9D "
                             "when one or more items are selected");
    CHECK(list[0].lineCount == 3);
    CHECK(list[0].toggleable);
    CHECK(!list[0].complex);

    CHECK(list[1].summary == "Moves items whose name matches \xE2\x80\x9Cunpin*\xE2\x80\x9D to the bottom of \xE2\x80\x9CPin/Unpin\xE2\x80\x9D");

    CHECK(list[2].complex);          // sel.count > 2 isn't an item test
    CHECK(!list[2].toggleable);      // shares its line
    CHECK(!list[3].toggleable);

    // Off: every line gets "// " after the first line's indentation.
    CHECK(rules::setRuleEnabled(doc, list[0], false));
    CHECK(rules::setRuleEnabled(doc, list[1], false));
    CHECK(doc.text() == "// Remove items by identifiers\r\n"
                        "// modify(mode=mode.multiple\r\n"
                        "// \twhere=this.id(id.restore_previous_versions,id.cast_to_device)\r\n"
                        "// \tvis=vis.remove)\r\n"
                        "\r\n"
                        "  // modify(find=\"unpin*\" pos=\"bottom\" menu=\"Pin/Unpin\")\r\n"
                        "modify(where=sel.count > 2 && this.id==id.copy title='x') modify(find='y' vis=hidden)\r\n");

    // Still listed, as off, with the same summary.
    auto offList = rules::listRules(doc);
    REQUIRE(offList.size() == 4);
    CHECK(!offList[0].enabled);
    CHECK(offList[0].summary == list[0].summary);
    CHECK(offList[0].lineCount == 3);
    CHECK(!offList[1].enabled);
    CHECK(!rules::setRuleEnabled(doc, offList[2], false)); // not toggleable

    // On again: byte-for-byte the original.
    CHECK(rules::setRuleEnabled(doc, offList[0], true));
    CHECK(rules::setRuleEnabled(doc, rules::listRules(doc)[1], true));
    CHECK(doc.text() == text);
}

TEST_CASE("context menus: the shipped modify.nss")
{
    auto bytes = readAll(binDir() / L"imports" / L"modify.nss");
    if (bytes.empty()) {
        MESSAGE("src/bin/imports/modify.nss not found; skipped");
        return;
    }
    auto doc = nss::NssDocument::fromBytes(bytes);
    REQUIRE(doc);
    auto original = doc->text();
    auto list = rules::listRules(*doc);
    CHECK(list.size() == 8);
    for (const auto &r : list) {
        CHECK(r.enabled);
        CHECK(r.toggleable);
        CHECK(!r.complex);
        CHECK(!r.summary.empty());
    }
    // Every rule off, then on again, gives back the original text.
    for (size_t i = 0; i < list.size(); ++i)
        CHECK(rules::setRuleEnabled(*doc, rules::listRules(*doc)[i], false));
    for (const auto &r : rules::listRules(*doc))
        CHECK(!r.enabled);
    CHECK(rules::listRules(*doc).size() == 8);
    for (size_t i = 0; i < list.size(); ++i)
        CHECK(rules::setRuleEnabled(*doc, rules::listRules(*doc)[i], true));
    CHECK(doc->text() == original);
}

namespace {

std::vector<std::string> summaries(std::string_view text, const rules::Names &names = {})
{
    auto doc = nss::NssDocument::fromText(std::string(text));
    std::vector<std::string> out;
    for (const auto &r : rules::listRules(doc, names))
        out.push_back(r.summary);
    return out;
}

std::string q(std::string_view s) { return "\xE2\x80\x9C" + std::string(s) + "\xE2\x80\x9D"; }

// Titles as a Chinese Windows would give them; pin_to_start_menu is Windows 7 only.
rules::Names chineseNames()
{
    rules::Names n;
    n.locEnglish = { { "file_manage", "File manage" }, { "pin_unpin", "Pin/Unpin" }, { "develop", "&Develop" } };
    n.loc = { { "file_manage", "文件管理" }, { "pin_unpin", "固定/取消固定" }, { "develop", "开发" } };
    n.windows = [](std::string_view name) -> std::optional<std::string> {
        static const std::map<std::string, std::string, std::less<>> titles = {
            { "copy_as_path", "复制为路径" }, { "more_options", "更多选项" }, { "terminal", "终端" },
            { "pin_to_start", "固定到开始屏幕" }, { "pin_to_start_menu", "" },
        };
        auto it = titles.find(name);
        if (it == titles.end())
            return std::nullopt;
        return it->second;
    };
    return n;
}

struct EnglishAfter
{
    ~EnglishAfter() { nsp::setLanguage(""); }
};

} // namespace

TEST_CASE("context menus: rule summaries are sentences")
{
    auto s = summaries(
        "modify(type=\"recyclebin\" where=window.is_desktop and this.id==id.empty_recycle_bin pos=1 sep)\r\n"
        "modify(type=\"dir.back|drive.back\" where=this.id==id.customize_this_folder pos=1 sep=\"top\" menu=loc.file_manage)\r\n"
        "remove(find=\"x|y\")\r\n"
        "modify(where=this.id==id.copy title=\"Copy it\" image=icon.copy)\r\n"
        "modify(where=this.id(id.cut,id.copy) vis=disable sep=\"both\" keys=\"Ctrl+X\")\r\n"
        "modify(where=this.id(id.a,id.b,id.c,id.d,id.e,id.f,id.g) pos=pos.top menu=title.more_options)\r\n"
        "modify(type=\"file|drive|back\" mode=\"none\" vis=hidden)\r\n"
        "remove(find='\"Open Git Bash here\"')\r\n");
    REQUIRE(s.size() == 8);
    CHECK(s[0] == "Moves " + q("Empty recycle bin") + " to position 2 in the menu and adds a separator above it, "
                  "for the Recycle Bin on the desktop");
    CHECK(s[1] == "Moves " + q("Customize this folder") + " into " + q("File manage") +
                      " at position 2 and adds a separator above it, for folder backgrounds or drive backgrounds");
    CHECK(s[2] == "Removes items whose name matches " + q("x") + " or " + q("y"));
    CHECK(s[3] == "Renames " + q("Copy") + " to " + q("Copy it") + " and changes its icon");
    CHECK(s[4] == "Disables " + q("Cut") + " and " + q("Copy") + ", adds separators above and below them and shows shortcut keys");
    CHECK(s[5] == "Moves " + q("A") + ", " + q("B") + ", " + q("C") + ", " + q("D") + " and 3 more to the top of " +
                      q("More options"));
    CHECK(s[6] == "Hides every item when nothing is selected, for files or drives or backgrounds");
    CHECK(s[7] == "Removes " + q("Open Git Bash here")); // an exact title, as the Open with page writes it
}

TEST_CASE("context menus: menu and item names from language files and Windows")
{
    auto n = chineseNames();
    auto s = summaries("modify(where=this.id==id.copy_as_path menu=loc.file_manage)\r\n"
                       "modify(find=\"copy\" menu=\"file manage\")\r\n"
                       "modify(find=\"dev\" menu='Develop')\r\n"
                       "modify(find=\"x\" menu=title.more_options)\r\n"
                       "modify(find=\"x\" menu=\"More options\")\r\n"
                       "modify(find=\"x\" menu=\"Terminal\")\r\n"
                       "modify(find=\"x\" menu=\"Something else\")\r\n"
                       "modify(find=\"x\" menu=loc.unknown_key)\r\n"
                       "modify(where=this.id(id.pin_to_start,id.pin_to_start_menu,id.open_with) pos=\"top\" menu=loc.pin_unpin)\r\n",
                       n);
    REQUIRE(s.size() == 9);
    auto into = [](std::string_view what, std::string_view menu) { return "Moves " + std::string(what) + " into " + q(menu); };
    CHECK(s[0] == into(q("复制为路径"), "文件管理"));
    CHECK(s[1] == into("items whose name matches " + q("copy"), "文件管理")); // a literal, through en.nss
    CHECK(s[2] == into("items whose name matches " + q("dev"), "开发"));       // "&Develop" in en.nss
    CHECK(s[3] == into("items whose name matches " + q("x"), "更多选项"));
    CHECK(s[4] == into("items whose name matches " + q("x"), "更多选项"));    // a literal of a Windows title
    CHECK(s[5] == into("items whose name matches " + q("x"), "终端"));
    CHECK(s[6] == into("items whose name matches " + q("x"), "Something else"));
    CHECK(s[7] == into("items whose name matches " + q("x"), "Unknown key"));
    // Windows 7's item is left out; an id Windows' table doesn't have reads as English.
    CHECK(s[8] == "Moves " + q("固定到开始屏幕") + " and " + q("Open with") + " to the top of " + q("固定/取消固定"));

    // Without names: readable English from the config itself.
    auto plain = summaries("modify(where=this.id==id.copy_as_path menu=loc.file_manage)\r\n");
    CHECK(plain[0] == into(q("Copy as path"), "File manage"));
}

TEST_CASE("context menus: language files")
{
    auto dir = binDir() / L"imports" / L"lang";
    if (!fs::exists(dir / L"zh-CN.nss")) {
        MESSAGE("src/bin/imports/lang not found; skipped");
        return;
    }
    auto en = rules::langNames({ dir }, "");
    CHECK(en.loc["file_manage"] == "File manage");
    CHECK(en.locEnglish["develop"] == "&Develop");
    auto cn = rules::langNames({ fs::path(L"Z:\\nowhere"), dir }, "zh-CN");
    CHECK(cn.loc["file_manage"] == "文件管理");
    CHECK(cn.loc["pin_unpin"] == "固定/取消固定");
    CHECK(cn.locEnglish["file_manage"] == "File manage");
    auto tw = rules::langNames({ dir }, "zh-TW");
    CHECK(tw.loc["file_manage"] == "檔案管理");
    auto none = rules::langNames({ dir }, "xx-YY"); // no such file: English
    CHECK(none.loc["file_manage"] == "File manage");
}

TEST_CASE("context menus: the shipped modify.nss in Chinese")
{
    auto bytes = readAll(binDir() / L"imports" / L"modify.nss");
    auto dir = binDir() / L"imports" / L"lang";
    if (bytes.empty() || !fs::exists(dir / L"zh-CN.nss")) {
        MESSAGE("src/bin/imports not found; skipped");
        return;
    }
    EnglishAfter english;
    REQUIRE(nsp::setLanguage("zh-CN"));
    auto n = rules::langNames({ dir }, "zh-CN");
    n.windows = [](std::string_view name) -> std::optional<std::string> {
        if (name == "pin_to_start_menu" || name == "unpin_from_start_menu")
            return std::string();
        if (auto e = wintitles::englishTitle(name))
            return std::string(nsp::tr(e));
        return std::nullopt;
    };
    auto doc = nss::NssDocument::fromBytes(bytes);
    REQUIRE(doc);
    auto list = rules::listRules(*doc, n);
    REQUIRE(list.size() == 8);
    CHECK(list[0].summary == "选中一个或多个项目时，隐藏“还原以前的版本”和“播放到设备”");
    CHECK(list[1].summary == "在桌面上右键单击回收站时，将“清空回收站”移到菜单的第 2 项，并在上方添加分隔线");
    CHECK(list[2].summary == "将“从“开始”屏幕取消固定”、“从任务栏取消固定”和“从快速访问取消固定”移到“固定/取消固定”菜单底部");
    CHECK(list[4].summary == "将“复制为路径”移到“文件管理”菜单");
    CHECK(list[5].summary == "右键单击文件夹背景或驱动器背景时，将“自定义此文件夹”移到“文件管理”菜单的第 2 项，并在上方添加分隔线");
    CHECK(list[6].summary == "将“open in terminal”、“open linux shell here”和“在此处打开 PowerShell 窗口”移到“终端”菜单底部");
    CHECK(list[7].summary == "选中一个或多个项目时，将“发送到”、“共享”、“创建快捷方式”、“设置为桌面背景”及另外 9 项移到“更多选项”菜单的第 2 项");
    for (const auto &r : list)
        for (const char *word : { "Drive", "Move", "file manage", "Terminal", "More options", "Pin/Unpin" })
            CHECK_MESSAGE(r.summary.find(word) == std::string::npos, r.summary);
}

TEST_CASE("context menus: Windows item titles")
{
    CHECK(wintitles::stripAccelerators("Copy &as path") == "Copy as path");
    CHECK(wintitles::stripAccelerators("复制为路径(&A)") == "复制为路径");
    CHECK(wintitles::stripAccelerators("格式化(&A)...") == "格式化");
    CHECK(wintitles::stripAccelerators("Fo&rmat...") == "Format");
    CHECK(wintitles::stripAccelerators("Tom && Jerry") == "Tom & Jerry");
    CHECK(wintitles::stripAccelerators("Properties\tAlt+Enter") == "Properties");
    CHECK(std::string(wintitles::englishTitle("Copy_As_Path")) == "Copy as path");
    CHECK(wintitles::englishTitle("no_such_item") == nullptr);
    CHECK(!wintitles::systemTitle("no_such_item"));
    CHECK(wintitles::systemTitle("pin_to_start_menu") == std::string()); // Windows 7 only
    // Read from shell32.dll as shell.dll does: some title, without accelerators.
    auto copy = wintitles::systemTitle("copy_as_path");
    REQUIRE(copy);
    CHECK(!copy->empty());
    CHECK(copy->find('&') == std::string::npos);
    auto more = wintitles::systemTitle("more_options");
    CHECK((more && !more->empty()));

    // An English app on an English Windows names items as Windows does.
    auto langs = nsp::windowsLanguages();
    if (!langs.empty() && langs[0].rfind("en", 0) == 0) {
        CHECK(wintitles::displayTitle("copy_as_path") == copy);
        EnglishAfter english;
        REQUIRE(nsp::setLanguage("zh-TW"));
        CHECK(wintitles::displayTitle("copy_as_path") == std::string("複製為路徑"));
    }
}

TEST_CASE("menus: generated file and toggles pass shell.exe -config:check (real shell.exe)")
{
    if (!haveShell()) {
        MESSAGE("shell.exe/shell.dll not in src/bin; skipped");
        return;
    }
    TempDir app;
    auto root = seedConfig(app.path);
    auto rootDir = root.parent_path();
    auto check = nss::makeShellCheckValidator(shellExe());
    REQUIRE(check(root).ok);

    // 1. The Menu Builder save: the generated file plus the import, through
    //    ConfigStore with the validator and a snapshot.
    auto rootDoc = nss::NssDocument::load(root);
    REQUIRE(rootDoc);
    CHECK(menus::MenuWriter::ensureImported(*rootDoc));
    nss::ConfigStore store(root);
    nss::SaveOptions options;
    options.reason = "Menu Builder: test";
    options.validator = check;
    auto menusPath = rootDir / L"imports" / L"settings-app-menus.nss";
    auto saved = store.save({ { menusPath, menus::MenuWriter::generate(sampleTree()), nss::defaultFormat() },
                              { root, rootDoc->text(), rootDoc->format() } },
                            options);
    REQUIRE_MESSAGE(saved.ok, (saved.error + " " + saved.check.message));
    CHECK(!saved.snapshotId.empty());
    CHECK(check(root).ok);
    auto back = nss::NssDocument::load(menusPath);
    REQUIRE(back);
    CHECK(back->format().bom);
    CHECK(menus::parse(*back).tree == sampleTree());
    // A second save of the root adds nothing.
    rootDoc = nss::NssDocument::load(root);
    CHECK(!menus::MenuWriter::ensureImported(*rootDoc));

    // 2. A broken menus file is refused and nothing is written.
    auto broken = menus::MenuWriter::generate(sampleTree()) + "item(title='x' where=)\r\n";
    auto refused = store.save({ { menusPath, broken, nss::defaultFormat() } }, options);
    CHECK(!refused.ok);
    CHECK(menus::parse(*nss::NssDocument::load(menusPath)).tree == sampleTree());

    // 3. Context Menus: turn every module that can be turned off and every
    //    rule off; the config still passes, and turning them on restores it.
    rootDoc = nss::NssDocument::load(root);
    auto rootBefore = rootDoc->text();
    for (const auto &m : rules::listModules(*rootDoc))
        if (!m.locked && m.name != "theme")
            CHECK(rules::setModuleEnabled(*rootDoc, m.importIndex, false));
    auto modifyPath = rootDir / L"imports" / L"modify.nss";
    auto modifyDoc = nss::NssDocument::load(modifyPath);
    REQUIRE(modifyDoc);
    auto modifyBefore = modifyDoc->text();
    for (size_t i = 0; i < rules::listRules(*modifyDoc).size(); ++i)
        CHECK(rules::setRuleEnabled(*modifyDoc, rules::listRules(*modifyDoc)[i], false));
    options.reason = "Context Menus: test";
    auto off = store.save({ { modifyPath, modifyDoc->text(), modifyDoc->format() },
                            { root, rootDoc->text(), rootDoc->format() } },
                          options);
    REQUIRE_MESSAGE(off.ok, (off.error + " " + off.check.message));
    rootDoc = nss::NssDocument::load(root);
    for (const auto &m : rules::listModules(*rootDoc))
        if (!m.locked && m.name != "theme")
            CHECK(!m.enabled);
    for (const auto &m : rules::listModules(*rootDoc))
        if (!m.enabled)
            CHECK(rules::setModuleEnabled(*rootDoc, m.importIndex, true));
    CHECK(rootDoc->text() == rootBefore);
}

TEST_CASE("menu builder: hand edit survives an app save")
{
    using namespace menus;
    // The builder wrote the file (LF here, so the edits below read plainly).
    auto text = MenuWriter::generate(sampleTree(), nss::Eol::LF);

    // The user edits it in the Config Editor: comments (one on its own line,
    // one at the end of an item's line), statements the builder doesn't know
    // (at the top and inside a menu), a property it doesn't know, and a value
    // it knows (the title "Say \"hi\"" -> "Say hello").
    auto replace = [&](const std::string &from, const std::string &to) {
        auto at = text.find(from);
        REQUIRE(at != std::string::npos);
        text.replace(at, from.size(), to);
    };
    replace("menu(title=\"Tools\"", "// my tools\nmenu(title=\"Tools\"");
    replace("\t\titem(title=\"Flush DNS\"", "\t\t$dns = 'ipconfig'\n\t\titem(title=\"Flush DNS\"");
    replace("sep=\"after\")\n", "sep=\"after\" vis=key.shift()) // only with Shift\n");
    replace("item(title=\"Say \\\"hi\\\"\"", "item(title=\"Say hello\"");
    text += "\nmodify(find='Share' vis=vis.remove)\n// the end\n";
    REQUIRE(nss::NssDocument::fromText(text).diagnostics().empty());

    // The page reads it and the user adds an item, then saves.
    auto parsed = parse(nss::NssDocument::fromText(text));
    REQUIRE(parsed.tree.size() == 2);
    CHECK(parsed.tree[1].title == "Say hello"); // the known value, read back
    REQUIRE(add(parsed.tree, { 1 }, makeNode(Kind::Item)));
    auto saved = MenuWriter::generate(parsed.tree, nss::Eol::LF, parsed.tail);

    CHECK(saved.rfind(std::string(MenuWriter::header), 0) == 0);
    CHECK(saved.find("\n// my tools\nmenu(title=\"Tools\"") != std::string::npos);
    CHECK(saved.find("\t\t$dns = 'ipconfig'\n\t\titem(title=\"Flush DNS\"") != std::string::npos);
    CHECK(saved.find(" vis=key.shift()) // only with Shift\n") != std::string::npos);
    CHECK(saved.find("item(title=\"Say hello\"") != std::string::npos);
    CHECK(saved.find("item(title=\"New item\")") != std::string::npos);
    CHECK(saved.find("\nmodify(find='Share' vis=vis.remove)\n// the end\n") != std::string::npos);
    CHECK(nss::NssDocument::fromText(saved).diagnostics().empty());

    // Stable: reading and writing it again changes nothing.
    auto again = parse(nss::NssDocument::fromText(saved));
    CHECK(MenuWriter::generate(again.tree, nss::Eol::LF, again.tail) == saved);

    // Deleting the entry under a kept statement keeps the statement.
    auto tree = again.tree;
    tree[0].children[2].children[0].before = "$x = 1";
    REQUIRE(remove(tree, { 0, 2, 0 }));
    CHECK(tree[0].children[2].tail.find("$x = 1") != std::string::npos);
    // A copy doesn't repeat it.
    REQUIRE(duplicate(tree, { 0 }));
    CHECK(tree[1].before.empty());
    CHECK(tree[1].children[2].tail.empty());

    // An older file's header is still recognized (not kept as the user's own text).
    auto old = "// generated by Nilesoft Shell Pro, do not edit by hand\r\n" + MenuWriter::generate(sampleTree()).substr(MenuWriter::header.size() + 2);
    auto fromOld = parse(old);
    CHECK(fromOld.tree == sampleTree());
    CHECK(fromOld.tail.empty());
    CHECK(MenuWriter::generate(fromOld.tree, nss::Eol::CRLF, fromOld.tail) == kGolden);
}

TEST_CASE("menu builder: a hand edit that doesn't parse is left alone")
{
    auto text = menus::MenuWriter::generate(sampleTree());
    text += "item(title='broken'\r\n";
    auto doc = nss::NssDocument::fromText(text);
    REQUIRE_FALSE(doc.diagnostics().empty());
    auto problem = menus::handEditProblem(doc, "settings-app-menus.nss");
    CHECK(problem.find("settings-app-menus.nss") != std::string::npos);
    CHECK(problem.find("Config Editor") != std::string::npos);
    CHECK(menus::handEditProblem(nss::NssDocument::fromText(menus::MenuWriter::generate(sampleTree())), "x").empty());
}

TEST_CASE("menu builder: a new entry starts with a title in the UI language")
{
    using namespace menus;
    EnglishAfter english;
    CHECK(makeNode(Kind::Menu).title == "New menu");
    CHECK(makeNode(Kind::Item).title == "New item");
    CHECK(makeNode(Kind::Separator).title.empty());
    REQUIRE(nsp::setLanguage("zh-CN"));
    CHECK(makeNode(Kind::Menu).title == "新菜单");
    CHECK(makeNode(Kind::Item).title == "新菜单项");
    REQUIRE(nsp::setLanguage("es"));
    CHECK(makeNode(Kind::Menu).title == "Nuevo menú");
    CHECK(makeNode(Kind::Item).title == "Nuevo elemento");

    // Titles already in the file stay as they are, whatever the language.
    auto parsed = parse(nss::NssDocument::fromText("item(title=\"New item\" cmd=\"notepad.exe\")\n"));
    REQUIRE(parsed.tree.size() == 1);
    CHECK(parsed.tree[0].title == "New item");
}