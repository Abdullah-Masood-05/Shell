#include "AppController.h"

#include "Dwm.h"
#include "ConfigUpdate.h"
#include "MenuLanguage.h"
#include "MenuWriter.h"
#include "OpenWithModel.h"
#include "Registry.h"
#include "Text.h"
#include "Tr.h"

#include "nss/ConfigStore.h"
#include "nss/OverridesWriter.h"

#include <nlohmann/json.hpp>

#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using text::narrow;
using text::widen;

namespace {

slint::SharedString ss(const std::string &s) { return slint::SharedString(std::string_view(s)); }

// The window's preferred size in app.slint, in logical pixels. A first launch on a
// smaller screen is clamped to the work area (fitDefaultWindowPlacement).
constexpr int kDefaultWindowWidth = 1200;
constexpr int kDefaultWindowHeight = 820;

bool fileExists(const std::string &utf8)
{
    std::error_code ec;
    return !utf8.empty() && fs::is_regular_file(fs::path(widen(utf8)), ec);
}

// The Windows UAC shield as a Slint image (stock icon, so it matches the OS).
slint::Image shieldIcon()
{
    SHSTOCKICONINFO sii{ sizeof sii };
    if (FAILED(SHGetStockIconInfo(SIID_SHIELD, SHGSI_ICON | SHGSI_LARGEICON, &sii)) || !sii.hIcon)
        return {};
    slint::Image image;
    ICONINFO ii{};
    if (GetIconInfo(sii.hIcon, &ii)) {
        BITMAP bm{};
        if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof bm, &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
            const int w = bm.bmWidth, h = bm.bmHeight;
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = -h; // top-down
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            std::vector<uint8_t> bgra(size_t(w) * h * 4);
            HDC dc = GetDC(nullptr);
            int lines = GetDIBits(dc, ii.hbmColor, 0, UINT(h), bgra.data(), &bi, DIB_RGB_COLORS);
            ReleaseDC(nullptr, dc);
            if (lines == h) {
                slint::SharedPixelBuffer<slint::Rgba8Pixel> buf{ uint32_t(w), uint32_t(h) };
                auto *px = buf.begin();
                for (size_t i = 0; i < size_t(w) * h; ++i)
                    px[i] = { bgra[i * 4 + 2], bgra[i * 4 + 1], bgra[i * 4 + 0], bgra[i * 4 + 3] };
                image = slint::Image(buf);
            }
        }
        if (ii.hbmColor)
            DeleteObject(ii.hbmColor);
        if (ii.hbmMask)
            DeleteObject(ii.hbmMask);
    }
    DestroyIcon(sii.hIcon);
    return image;
}

std::string describeFailure(const CliResult &r)
{
    if (!r.started)
        return narrow(r.error);
    if (r.timedOut)
        return nsp::tr("shell.exe did not finish in time and was stopped.");
    auto j = nlohmann::json::parse(r.output, nullptr, false);
    if (j.is_object()) {
        for (const char *key : { "error", "message" }) {
            auto it = j.find(key);
            if (it != j.end() && it->is_string())
                return it->get<std::string>();
        }
    }
    std::string out = r.output;
    while (!out.empty() && isspace(uint8_t(out.back())))
        out.pop_back();
    if (!out.empty() && out.size() < 300 && out.front() != '{')
        return out;
    return nsp::trf("shell.exe exited with code {}.", long(r.exitCode));
}

StatusInfo toInfo(const ShellStatus &s)
{
    StatusInfo i{};
    i.loaded = true;
    i.version = ss(s.version);
    i.elevated = s.elevated;
    i.install_dir = ss(s.installDir);
    auto dll = s.activeDll();
    i.active_dll = ss(dll);
    i.active_dll_exists = fileExists(dll);
    i.reg_mode = ss(s.regMode);
    i.machine_registered = s.machineRegistered;
    i.user_registered = s.userRegistered;
    i.win11_applicable = s.win11Applicable;
    i.classic_menu = s.classicMenu;
    i.config_path = ss(s.configPath);
    i.config_source = ss(s.configSource);
    i.config_exists = s.configExists;
    i.user_config_dir = ss(s.userConfigDir);

    if (s.regMode == "user")
        i.reg_text = nsp::tr("Registered for you");
    else if (s.regMode == "machine")
        i.reg_text = nsp::tr("Registered for all users");
    else if (s.regMode == "both")
        i.reg_text = nsp::tr("Registered for you and for all users");
    else
        i.reg_text = nsp::tr("Not registered");

    const std::string &treatAs = s.userTreatAs != "absent" ? s.userTreatAs : s.machineTreatAs;
    if (!s.win11Applicable)
        i.win11_text = nsp::tr("Not applicable on this Windows version");
    else if (s.classicMenu)
        i.win11_text = treatAs == "foreign" ? nsp::tr("Classic menu (set by another app)") : nsp::tr("Classic menu (set by Shell)");
    else
        i.win11_text = nsp::tr("Windows 11 menu; Shell is under \"Show more options\"");

    if (s.configSource == "appdata")
        i.source_text = nsp::tr("Personal (%APPDATA%)");
    else if (s.configSource == "registry")
        i.source_text = nsp::tr("Custom path (registry)");
    else if (s.configSource == "install")
        i.source_text = nsp::tr("Shared (install folder)");
    else
        i.source_text = nsp::tr("Unknown");

    if (!s.conflictDlls().empty()) {
        i.health_kind = "error";
        i.health_title = nsp::tr("Two copies of Shell are registered");
        i.health_detail = nsp::tr("Explorer can load the other copy, and then Shell's menu doesn't appear.");
        i.pill_text = nsp::tr("Needs attention");
    } else if (s.regMode == "none") {
        i.health_kind = "error";
        i.health_title = nsp::tr("Shell is not enabled");
        i.health_detail = nsp::tr("The context menu isn't registered for you or for all users.");
        i.pill_text = nsp::tr("Not enabled");
    } else if (!i.active_dll_exists) {
        i.health_kind = "error";
        i.health_title = nsp::tr("shell.dll is missing");
        i.health_detail = nsp::tr("The registered DLL file can't be found. Register again to fix it.");
        i.pill_text = nsp::tr("Needs attention");
    } else if (!s.configExists) {
        i.health_kind = "error";
        i.health_title = nsp::tr("The config file is missing");
        i.health_detail = nsp::tr("Shell can't build its menu without shell.nss.");
        i.pill_text = nsp::tr("Needs attention");
    } else if (s.win11Applicable && s.classicMenu && treatAs == "foreign") {
        i.health_kind = "warning";
        i.health_title = nsp::tr("Shell is active");
        i.health_detail = nsp::tr("Another app set the Windows 11 classic-menu switch.");
        i.pill_text = nsp::tr("Shell is active");
    } else {
        i.health_kind = "ok";
        i.health_title = nsp::tr("Shell is active");
        i.health_detail = s.regMode == "user"    ? nsp::tr("Your context menu is powered by Nilesoft Shell.")
                          : s.regMode == "both" ? nsp::tr("Active for you and for every user on this PC.")
                                                : nsp::tr("Active for every user on this PC.");
        i.pill_text = nsp::tr("Shell is active");
    }
    return i;
}

std::vector<Issue> issuesFor(const ShellStatus &s, bool dllExists)
{
    std::vector<Issue> out;
    for (const auto &i : statusIssues(s, dllExists))
        out.push_back(Issue{ ss(i.kind), ss(i.title), ss(i.message), ss(i.action), ss(i.actionLabel) });
    return out;
}

// shell.exe in the install folder `-status` reports, else the one this app found.
ShellCli installCli(const ShellStatus *s, const ShellCli &fallback)
{
    if (s && !s->installDir.empty()) {
        auto exe = fs::path(widen(s->installDir)) / L"shell.exe";
        std::error_code ec;
        if (fs::is_regular_file(exe, ec))
            return ShellCli(exe);
    }
    return fallback;
}

} // namespace

AppController::AppController(slint::ComponentHandle<AppWindow> ui, AppOptions options)
    : ui_(std::move(ui)), options_(options), cli_(ShellCli::locate())
{
    const auto &state = ui_->global<AppState>();
    state.set_app_version(SETTINGS_VERSION);
    state.set_cli_available(cli_.available());
    state.set_theme_mode(int(registry::app::get(L"Theme").value_or(0) % 3));
    state.set_classic_menu_option(registry::app::get(L"ClassicMenu").value_or(1) != 0);
    state.set_shield_icon(shieldIcon());
    state.set_page(options_.startPage);
    // What's New: a dot on its sidebar entry after an update, until the page is opened.
    // A first run (no stored version and no saved window) has nothing to catch up on.
    {
        const std::wstring current = widen(SETTINGS_VERSION);
        const auto seen = registry::app::getString(L"WhatsNewSeen");
        if (!seen && !registry::app::loadPlacement())
            registry::app::setString(L"WhatsNewSeen", current);
        else
            state.set_whats_new_unseen(!seen || *seen != current);
        state.on_mark_whats_new_seen([this] {
            const auto &st = ui_->global<AppState>();
            if (st.get_whats_new_unseen()) {
                st.set_whats_new_unseen(false);
                registry::app::setString(L"WhatsNewSeen", widen(SETTINGS_VERSION));
            }
        });
    }
    // The language first: the controllers created after this one start translated.
    languageSetting_ = !options_.language.empty() ? options_.language
                                                  : narrow(registry::app::getString(L"Language").value_or(L""));
    if (languageSetting_ == "auto")
        languageSetting_.clear();
    // Started again by the update helper: the language the app was showing when it
    // closed for the update, so it comes back in it. Auto is resolved again from
    // Windows otherwise, and the elevated helper's way back (Explorer just restarted
    // by the installer, or another account's elevation) may not see the same settings.
    // The saved setting is unchanged; Preferences still shows it.
    applyLanguage(languageSetting_, options_.language.empty() ? options_.shownLanguage : std::string());
    nsp::onLanguageChanged([this] {
        // Push the text computed here again; a toast in the old language just goes.
        const auto &st = ui_->global<AppState>();
        st.set_toast_shown(false);
        if (status_) {
            auto info = toInfo(*status_);
            st.set_status(info);
            st.set_issues(std::make_shared<slint::VectorModel<Issue>>(issuesFor(*status_, info.active_dll_exists)));
        } else if (!cli_.available()) {
            refresh(false);
        }
    });
    bindCallbacks();
    applyTheme();
    if (!options_.testPo.empty())
        loadTestTranslation(options_.testPo, false);
}

void AppController::applyLanguage(const std::string &setting, const std::string &shown)
{
    std::string code = nsp::resolveSetting(setting);
    if (_stricmp(shown.c_str(), "en") == 0)
        code.clear();
    else
        for (const auto &l : nsp::languages())
            if (_stricmp(shown.c_str(), l.code) == 0)
                code = l.code;
    // Always: Slint picks a language from the system locale on its own when the window
    // is created, and "" brings it back to English.
    slint::select_bundled_translation(code);
    const bool wasTest = nsp::testActive();
    nsp::setLanguage(code); // ends a translator preview
    if (wasTest) {
        testFile_.clear();
        ui_->global<AppState>().set_translation_test_active(false);
        slint::update_all_translations();
    }
    pushLanguageOptions();
}

void AppController::pickTestTranslation()
{
    IFileOpenDialog *dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))))
        return;
    DWORD flags = 0;
    dlg->GetOptions(&flags);
    dlg->SetOptions(flags | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
    const std::wstring title = widen(nsp::tr("Test a translation file"));
    const std::wstring poName = widen(nsp::tr("Translation files"));
    const std::wstring allFiles = widen(nsp::tr("All files"));
    dlg->SetTitle(title.c_str());
    COMDLG_FILTERSPEC filters[] = { { poName.c_str(), L"*.po;*.pot" }, { allFiles.c_str(), L"*.*" } };
    dlg->SetFileTypes(UINT(std::size(filters)), filters);
    if (!testFile_.empty()) {
        IShellItem *folder = nullptr;
        const std::wstring dir = fs::path(testFile_).parent_path().wstring();
        if (SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dlg->SetFolder(folder);
            folder->Release();
        }
    }
    std::wstring picked;
    if (SUCCEEDED(dlg->Show(hwnd_))) {
        IShellItem *result = nullptr;
        if (SUCCEEDED(dlg->GetResult(&result))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                picked = path;
                CoTaskMemFree(path);
            }
            result->Release();
        }
    }
    dlg->Release();
    if (!picked.empty())
        loadTestTranslation(picked, false);
}

bool AppController::loadTestTranslation(const std::wstring &file, bool reload)
{
    nsp::TestStats stats;
    std::string error;
    if (!nsp::loadTestFile(fs::path(file), stats, error)) {
        showToast("error", reload ? nsp::tr("The translation file can't be reloaded") : nsp::tr("The translation file can't be used"),
                  error);
        return false;
    }
    testFile_ = file;
    // Slint in English, so whatever the file doesn't translate falls back to English
    // (src/TrPreviewHook.h), and every @tr() is evaluated again.
    slint::select_bundled_translation("");
    slint::update_all_translations();

    std::string summary = nsp::trf("{} of {} strings translated", stats.translated, stats.total);
    if (stats.missing > 0)
        summary += "  ·  " + nsp::trn("{n} missing", "{n} missing", (long long)stats.missing);
    if (stats.fuzzy > 0)
        summary += "  ·  " + nsp::trn("{n} fuzzy, not shown", "{n} fuzzy, not shown", (long long)stats.fuzzy);
    if (stats.unknown > 0)
        summary += "  ·  " + nsp::trn("{n} not in this version of the app", "{n} not in this version of the app",
                                      (long long)stats.unknown);
    const auto &state = ui_->global<AppState>();
    state.set_translation_test_file(ss(narrow(fs::path(file).filename().wstring())));
    state.set_translation_test_summary(ss(summary));
    state.set_translation_test_active(true);
    pushLanguageOptions();
    if (reload)
        showToast("ok", nsp::tr("Translation file reloaded"), summary);
    return true;
}

void AppController::stopTestTranslation()
{
    if (!nsp::testActive())
        return;
    applyLanguage(languageSetting_);
}

void AppController::setLanguage(int index)
{
    const auto langs = nsp::languages();
    std::string setting;
    if (index == 1)
        setting = "en";
    else if (index >= 2 && size_t(index - 2) < langs.size())
        setting = langs[size_t(index - 2)].code;
    languageSetting_ = setting;
    registry::app::setString(L"Language", widen(setting));
    applyLanguage(setting);
    syncMenuLanguage();
}

// The right-click menu follows the Language setting (imports/settings-app-lang.nss, see
// MenuLanguage.h). Only the personal config is written, as with the other pages. The
// translator preview never comes here: it doesn't change the setting.
void AppController::syncMenuLanguage()
{
    if (!status_ || !config_update::isPersonal(status_->configSource, status_->configExists) || status_->configPath.empty())
        return;
    const fs::path root = fs::path(widen(status_->configPath)).lexically_normal();
    worker_.post([this, root, setting = languageSetting_] {
        auto result = menulang::apply(root, setting);
        if (!result.ok)
            slint::invoke_from_event_loop([this, error = result.error] {
                showToast("error", nsp::tr("The menu's language wasn't changed"), error);
            });
    });
}

// A font that has the glyphs of a language's own name, whatever the UI language: the
// English UI's Segoe UI Variable has no CJK glyphs, so the name would show as boxes.
static const char *languageNameFont(const char *code)
{
    if (_strnicmp(code, "zh-TW", 5) == 0 || _strnicmp(code, "zh-HK", 5) == 0 || _strnicmp(code, "zh-Hant", 7) == 0)
        return "Microsoft JhengHei UI";
    if (_strnicmp(code, "zh", 2) == 0)
        return "Microsoft YaHei UI";
    if (_strnicmp(code, "ja", 2) == 0)
        return "Yu Gothic UI";
    if (_strnicmp(code, "ko", 2) == 0)
        return "Malgun Gothic";
    return "Segoe UI";
}

void AppController::pushLanguageOptions()
{
    const auto &state = ui_->global<AppState>();
    const auto langs = nsp::languages();
    std::vector<slint::SharedString> options{ nsp::trc("Language", "Auto"), "English" };
    std::vector<slint::SharedString> fonts{ "", "" }; // Auto and English: the window's font
    int index = languageSetting_ == "en" ? 1 : 0;
    for (size_t i = 0; i < langs.size(); ++i) {
        options.emplace_back(langs[i].nativeName);
        fonts.emplace_back(languageNameFont(langs[i].code));
        if (_stricmp(languageSetting_.c_str(), langs[i].code) == 0)
            index = int(i) + 2;
    }
    state.set_language_options(std::make_shared<slint::VectorModel<slint::SharedString>>(options));
    state.set_language_option_fonts(std::make_shared<slint::VectorModel<slint::SharedString>>(fonts));
    state.set_language_index(index);
    std::string autoName = "English";
    const std::string windows = nsp::resolveSetting("");
    for (const auto &l : langs)
        if (windows == l.code)
            autoName = l.nativeName;
    state.set_language_auto_name(ss(autoName));
}

AppController::~AppController() = default;

void AppController::bindCallbacks()
{
    const auto &state = ui_->global<AppState>();
    state.on_refresh([this] { refresh(false); });
    state.on_action([this](slint::SharedString id) { runAction(std::string(id.data(), id.size())); });
    state.on_set_theme([this](int mode) { setTheme(mode); });
    state.on_set_language([this](int index) { setLanguage(index); });
    state.on_test_translation([this] { pickTestTranslation(); });
    state.on_reload_translation([this] {
        if (!testFile_.empty())
            loadTestTranslation(testFile_, true);
    });
    state.on_stop_translation([this] { stopTestTranslation(); });
    state.on_open_url([](slint::SharedString url) {
        auto w = widen(std::string_view(url.data(), url.size()));
        if (w.rfind(L"https://", 0) == 0)
            ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    });
    state.on_open_path([this](slint::SharedString path) { openPath(std::string(path.data(), path.size())); });
    // Clear log: empties shell.log (the path Home already shows) and the list under it.
    state.on_clear_log([this] {
        const auto &st = ui_->global<AppState>();
        std::string path(st.get_log_path());
        if (path.empty())
            return;
        std::ofstream out(fs::path(widen(path)), std::ios::binary | std::ios::trunc);
        if (!out)
            return;
        // shell.dll appends UTF-16LE and writes the BOM only when it creates the file.
        out.write("\xFF\xFE", 2);
        out.close();
        st.set_diagnostics(std::make_shared<slint::VectorModel<Diagnostic>>(std::vector<Diagnostic>{}));
    });
    state.on_reset_window_placement([this] { resetWindowPlacement(); });
    // The first-run dialog's callbacks are in OnboardingController.
    state.on_dismiss_toast([this] {
        toastTimer_.stop();
        ui_->global<AppState>().set_toast_shown(false);
    });
}

void AppController::attachWindow(HWND hwnd)
{
    hwnd_ = hwnd;
    dwm::applyIcon(hwnd_);
    dwm::applyTitleBar(hwnd_, lastDark_);
    // Follow Windows' app mode while "System" is selected. The app's accent is its own
    // blue (ui/theme/tokens.slint), so the Windows accent doesn't matter here.
    themePoll_.start(slint::TimerMode::Repeated, 2s, [this] {
        bool dark = !registry::appsUseLightTheme();
        int mode = ui_->global<AppState>().get_theme_mode();
        bool effective = mode == 2 || (mode == 0 && dark);
        if (effective != lastDark_)
            applyTheme();
    });
}

void AppController::start() { refresh(false); }

void AppController::applyTheme()
{
    const auto &state = ui_->global<AppState>();
    int mode = state.get_theme_mode();
    bool dark = mode == 2 || (mode == 0 && !registry::appsUseLightTheme());
    lastDark_ = dark;
    ui_->invoke_apply_theme(dark);
    dwm::applyTitleBar(hwnd_, dark);
}

void AppController::setTheme(int mode)
{
    mode = std::clamp(mode, 0, 2);
    ui_->global<AppState>().set_theme_mode(mode);
    registry::app::set(L"Theme", DWORD(mode));
    applyTheme();
}

void AppController::setBusy(bool busy, const std::string &label)
{
    busy_ = busy;
    const auto &state = ui_->global<AppState>();
    state.set_busy(busy);
    state.set_busy_label(ss(label));
}

void AppController::showToast(const std::string &kind, const std::string &title, const std::string &body)
{
    const auto &state = ui_->global<AppState>();
    state.set_toast_kind(ss(kind));
    state.set_toast_title(ss(title));
    state.set_toast_text(ss(body));
    state.set_toast_shown(true);
    toastTimer_.start(slint::TimerMode::SingleShot, kind == "error" ? 9s : 5s,
                      [this] { ui_->global<AppState>().set_toast_shown(false); });
}

AppController::Snapshot AppController::collect() const
{
    Snapshot snap;
    CliResult r;
    if (!options_.statusFile.empty()) {
        // --status-json <file> (development): Home shows this instead of `shell.exe -status`.
        r.started = true;
        r.exitCode = 0;
        std::ifstream in(options_.statusFile, std::ios::binary);
        r.output.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    } else {
        r = cli_.run({ L"-status" }, 10000);
    }
    if (!r.started || r.timedOut) {
        snap.error = describeFailure(r);
        return snap;
    }
    std::string err;
    snap.status = parseStatus(r.output, err);
    if (!snap.status) {
        snap.error = r.exitCode != 0 ? describeFailure(r) : err;
        return snap;
    }
    auto dll = snap.status->activeDll();
    if (!dll.empty()) {
        auto log = logreader::logPathFor(fs::path(widen(snap.status->activeLog())), fs::path(widen(dll)));
        std::error_code ec;
        if (fs::is_regular_file(log, ec)) {
            snap.logPath = narrow(log.wstring());
            snap.log = logreader::readTail(log);
        }
    }
    return snap;
}

void AppController::refresh(bool quiet)
{
    if (busy_)
        return;
    if (!cli_.available()) {
        const auto &state = ui_->global<AppState>();
        std::vector<Issue> issues{ Issue{ "error", nsp::tr("shell.exe was not found"),
                                          nsp::tr("Install Nilesoft Shell, or put NilesoftShellPro.exe next to shell.exe."), "", "" } };
        state.set_issues(std::make_shared<slint::VectorModel<Issue>>(issues));
        StatusInfo info{};
        info.health_kind = "error";
        info.health_title = nsp::tr("Nilesoft Shell was not found");
        info.health_detail = nsp::tr("NilesoftShellPro.exe looks for shell.exe next to itself and next to the registered shell.dll.");
        info.pill_text = nsp::tr("Not found");
        info.loaded = true;
        state.set_status(info);
        return;
    }
    setBusy(true, nsp::tr("Checking status…"));
    worker_.post([this, quiet] {
        auto snap = collect();
        slint::invoke_from_event_loop([this, quiet, snap = std::move(snap)]() mutable {
            setBusy(false);
            applySnapshot(std::move(snap), quiet);
        });
    });
}

void AppController::applySnapshot(Snapshot snap, bool quiet)
{
    const auto &state = ui_->global<AppState>();
    if (!snap.status) {
        std::vector<Issue> issues{ Issue{ "error", nsp::tr("Couldn't read the Shell status"), ss(snap.error), "refresh", nsp::tr("Try again") } };
        state.set_issues(std::make_shared<slint::VectorModel<Issue>>(issues));
        if (!quiet)
            showToast("error", nsp::tr("Couldn't read the Shell status"), snap.error);
        return;
    }
    status_ = snap.status;
    auto info = toInfo(*status_);
    state.set_status(info);
    state.set_issues(std::make_shared<slint::VectorModel<Issue>>(issuesFor(*status_, info.active_dll_exists)));

    std::vector<Diagnostic> diags;
    diags.reserve(snap.log.size());
    for (const auto &e : snap.log)
        diags.push_back(Diagnostic{ ss(e.level), ss(e.time), ss(e.message), ss(e.file), e.line, e.column });
    state.set_diagnostics(std::make_shared<slint::VectorModel<Diagnostic>>(diags));
    state.set_log_path(ss(snap.logPath));

    if (firstStatus_) {
        firstStatus_ = false;
        // The menu's language file and the saved setting can disagree (an update, a
        // config put back). --lang is for this run only and must not change the file.
        if (options_.language.empty())
            syncMenuLanguage();
        // A custom config path in the registry is the user's own config too.
        bool ownConfig = status_->configSource == "appdata" || status_->configSource == "registry";
        bool needsSetup = !ownConfig || status_->regMode == "none";
        bool dismissed = registry::app::get(L"OnboardingDismissed").value_or(0) != 0;
        if (options_.onboardingStep >= 0) {
            state.set_onboarding_step(std::clamp(options_.onboardingStep, 0, 2));
            state.set_onboarding_shown(true);
        } else if (needsSetup && !dismissed && !options_.noOnboarding) {
            state.set_onboarding_step(0);
            state.set_onboarding_shown(true);
        }
    }
}

void AppController::runAction(const std::string &id)
{
    if (busy_)
        return;
    if (id == "refresh") {
        refresh(false);
        return;
    }
    if (id == "config-reset") {
        resetConfig();
        return;
    }
    if (id == "open-config-folder") {
        std::string target = status_ ? status_->configPath : std::string{};
        if (target.empty() && status_)
            target = status_->userConfigDir;
        worker_.post([target] {
            fs::path p(widen(target));
            std::error_code ec;
            if (fs::is_regular_file(p, ec)) {
                // Open the folder with the file selected.
                if (PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(p.c_str())) {
                    SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
                    ILFree(pidl);
                    return;
                }
            }
            auto dir = fs::is_directory(p, ec) ? p : p.parent_path();
            ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        });
        return;
    }

    struct Spec
    {
        std::string label;
        std::vector<std::wstring> args;
        bool elevated = false;
        DWORD timeout = 30000;
        std::string done;
        std::string hint;
        bool restartAfter = false; // then `shell.exe -restart`
    };
    const bool treat = status_ && status_->win11Applicable &&
                       ui_->global<AppState>().get_classic_menu_option();
    Spec spec;
    if (id == "restart")
        spec = { nsp::tr("Restarting Explorer…"), { L"-restart" }, false, 45000, nsp::tr("Explorer restarted"), "" };
    else if (id == "register-user") {
        spec = { nsp::tr("Registering for you…"), { L"-register", L"-user" }, false, 30000, nsp::tr("Shell is enabled for you"),
                 nsp::tr("Restart Explorer to load it everywhere.") };
        if (treat)
            spec.args.push_back(L"-treat");
    } else if (id == "unregister-user")
        spec = { nsp::tr("Unregistering…"), { L"-unregister", L"-user" }, false, 30000, nsp::tr("Shell is disabled for you"),
                 nsp::tr("Restart Explorer to unload it.") };
    else if (id == "config-init")
        spec = { nsp::tr("Creating your config…"), { L"-config:init" }, false, 30000, nsp::tr("Personal config created"),
                 nsp::tr("Shell now reads it from %APPDATA%\\Nilesoft\\Shell.") };
    else if (id == "register-machine") {
        spec = { nsp::tr("Waiting for administrator approval…"), { L"-register" }, true, 120000,
                 nsp::tr("Registered for all users"), nsp::tr("Restart Explorer to load it.") };
        if (treat)
            spec.args.push_back(L"-treat");
    } else if (id == "unregister-machine")
        spec = { nsp::tr("Waiting for administrator approval…"), { L"-unregister" }, true, 120000,
                 nsp::tr("Unregistered for all users"), nsp::tr("Restart Explorer to unload it.") };
    else if (id == "fix-conflicts") {
        // Register this copy for all users again, which takes the CLSIDs back from the
        // other copy, then restart Explorer so it drops the old dll.
        spec = { nsp::tr("Waiting for administrator approval…"), { L"-register" }, true, 120000,
                 nsp::tr("Only this copy is registered now"), nsp::tr("Explorer was restarted."), true };
        if (treat)
            spec.args.push_back(L"-treat");
    } else
        return;

    setBusy(true, spec.label);
    const auto &state = ui_->global<AppState>();
    state.set_action_id(ss(id));
    state.set_action_error("");
    HWND owner = hwnd_;
    // The fix runs the shell.exe of the install folder -status reports.
    ShellCli cli = id == "fix-conflicts" ? installCli(status_ ? &*status_ : nullptr, cli_) : cli_;
    worker_.post([this, spec, owner, cli, id] {
        CliResult r = spec.elevated ? cli.runElevated(spec.args, owner, spec.timeout) : cli.run(spec.args, spec.timeout);
        std::string failure = r.ok() ? std::string{} : describeFailure(r);
        bool cancelled = r.cancelled;
        if (failure.empty() && spec.restartAfter) {
            slint::invoke_from_event_loop([this] { setBusy(true, nsp::tr("Restarting Explorer…")); });
            auto restart = cli.run({ L"-restart" }, 45000);
            if (!restart.ok())
                failure = nsp::trf("Registered, but Explorer didn't restart: {}", describeFailure(restart));
        }
        auto snap = collect();
        // The other copy can still be there (it re-registers itself, or the core is older).
        if (failure.empty() && id == "fix-conflicts" && snap.status) {
            auto others = snap.status->conflictDlls();
            if (!others.empty())
                failure = nsp::trf("Another copy is still registered: {}. Uninstall it from Settings > Apps, then try again.",
                                   others[0]);
        }
        slint::invoke_from_event_loop([this, spec, failure, cancelled, snap = std::move(snap)]() mutable {
            setBusy(false);
            const auto &st = ui_->global<AppState>();
            if (cancelled) {
                st.set_action_error(nsp::tr("The administrator prompt was cancelled. Nothing was changed."));
                showToast("info", nsp::tr("Cancelled"), failure);
            } else if (failure.empty()) {
                showToast("ok", spec.done, spec.hint);
            } else {
                st.set_action_error(ss(failure));
                showToast("error", nsp::tr("That didn't work"), failure);
            }
            bool configChanged = failure.empty() && !cancelled && st.get_action_id() == "config-init";
            applySnapshot(std::move(snap), true);
            if (configChanged)
                for (auto &fn : configChanged_)
                    fn();
        });
    });
}

void AppController::resetConfig()
{
    // shell.exe -config:reset works on the personal folder in %APPDATA%, so only that
    // config can be reset from here (Preferences says why the button is off otherwise).
    if (busy_ || !status_ || status_->configSource != "appdata" || !cli_.available())
        return;
    const fs::path root = fs::path(widen(status_->configPath)).lexically_normal();
    const bool exists = status_->configExists;
    setBusy(true, nsp::tr("Putting the default files back…"));
    const auto &state = ui_->global<AppState>();
    state.set_action_id("config-reset");
    state.set_action_error("");
    state.set_reset_done(false);
    worker_.post([this, root, exists, cli = cli_] {
        std::string failure;
        // Your files first, as a snapshot Backups can restore.
        if (exists) {
            nss::ConfigStore store(root);
            std::string error;
            if (!store.snapshot(nsp::mark("Before reset to defaults"), &error)) // stored in English, shown with nsp::tr
                failure = nsp::trf("Your current files couldn't be saved in Backups, so nothing was reset: {}", error);
        }
        if (failure.empty()) {
            // Copies the files of the install folder over the personal ones (shell.exe
            // keeps its own copy in a backup-<time> folder there too).
            auto r = cli.run({ L"-config:reset" }, 60000);
            if (!r.ok())
                failure = describeFailure(r);
        }
        if (failure.empty()) {
            // The files this app writes: the default shell.nss doesn't import them, and a
            // later save would bring their old settings back. They are in the snapshot.
            for (std::string_view rel : { nss::OverridesWriter::relativePath, menus::MenuWriter::relativePath,
                                          openwith::kRelativePath, menulang::kRelativePath }) {
                std::error_code ec;
                fs::remove(root.parent_path() / fs::path(widen(std::string(rel))).make_preferred(), ec);
            }
        }
        auto snap = collect();
        slint::invoke_from_event_loop([this, failure, snap = std::move(snap)]() mutable {
            setBusy(false);
            const auto &st = ui_->global<AppState>();
            if (failure.empty()) {
                st.set_reset_done(true);
                showToast("ok", nsp::tr("The default files are back"), nsp::tr("Your previous files are saved in Backups."));
            } else {
                st.set_action_error(ss(failure));
                showToast("error", nsp::tr("The reset didn't work"), failure);
            }
            applySnapshot(std::move(snap), true);
            // Pages read the files again (as after a new personal config).
            if (failure.empty()) {
                for (auto &fn : configChanged_)
                    fn();
                // The default shell.nss doesn't import the menu language file; the Language
                // setting is a preference of the app, so the menu gets it again.
                syncMenuLanguage();
            }
        });
    });
}

void AppController::openPath(const std::string &path)
{
    if (path.empty())
        return;
    auto w = widen(path);
    worker_.post([w] {
        auto rc = INT_PTR(ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
        if (rc == SE_ERR_NOASSOC || rc == SE_ERR_ASSOCINCOMPLETE) {
            // .nss and .log may have no handler; fall back to Notepad.
            auto quoted = ShellCli::quote(w);
            ShellExecuteW(nullptr, L"open", L"notepad.exe", quoted.c_str(), nullptr, SW_SHOWNORMAL);
        }
    });
}

void AppController::saveWindowPlacement()
{
    const auto &win = ui_->window();
    registry::app::Placement p;
    p.maximized = win.is_maximized();
    auto pos = win.position();
    auto size = win.size();
    p.x = pos.x;
    p.y = pos.y;
    p.width = int(size.width);
    p.height = int(size.height);
    bool minimized = hwnd_ && IsIconic(hwnd_);
    registry::app::savePlacement(p, p.maximized || minimized);
}

void AppController::resetWindowPlacement()
{
    if (applyDefaultWindowPlacement(false)) {
        // Persist the same client-area values Slint reads on the next start.
        RECT client{}, windowRect{};
        if (GetClientRect(hwnd_, &client) && GetWindowRect(hwnd_, &windowRect)) {
            registry::app::Placement placement;
            placement.x = windowRect.left;
            placement.y = windowRect.top;
            placement.width = client.right - client.left;
            placement.height = client.bottom - client.top;
            registry::app::savePlacement(placement, false);
        }
    }
}

void AppController::fitDefaultWindowPlacement()
{
    applyDefaultWindowPlacement(true);
}

// Centers the window at the default size on its monitor, smaller if the work area is.
// With onlyIfTooLarge (a first launch that has no saved placement), a window Windows
// already fit keeps its position; only one that spills over is moved and shrunk.
bool AppController::applyDefaultWindowPlacement(bool onlyIfTooLarge)
{
    if (!hwnd_)
        return false;

    if (IsIconic(hwnd_) || IsZoomed(hwnd_)) {
        if (onlyIfTooLarge)
            return false;
        ShowWindow(hwnd_, SW_RESTORE);
    }

    MONITORINFO monitor{ sizeof monitor };
    const HMONITOR current = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(current, &monitor))
        return false;

    // Use logical defaults converted to this monitor's DPI, then keep the complete
    // window inside the work area. This also makes the control useful on smaller or
    // scaled displays without ever changing a saved layout by itself.
    const UINT dpi = GetDpiForWindow(hwnd_);
    const auto scaled = [dpi](int value) { return MulDiv(value, int(dpi), 96); };
    const int margin = scaled(24);
    const int workWidth = monitor.rcWork.right - monitor.rcWork.left;
    const int workHeight = monitor.rcWork.bottom - monitor.rcWork.top;
    const int maxWidth = workWidth - 2 * margin;
    const int maxHeight = workHeight - 2 * margin;

    if (onlyIfTooLarge) {
        RECT now{};
        if (!GetWindowRect(hwnd_, &now))
            return false;
        if (now.right - now.left <= maxWidth && now.bottom - now.top <= maxHeight)
            return false; // the default already fits this screen
    }

    RECT windowFrame{ 0, 0, scaled(kDefaultWindowWidth), scaled(kDefaultWindowHeight) };
    const auto style = GetWindowLongPtrW(hwnd_, GWL_STYLE);
    const auto exStyle = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    AdjustWindowRectExForDpi(&windowFrame, DWORD(style), FALSE, DWORD(exStyle), dpi);

    int width = std::min(int(windowFrame.right - windowFrame.left), maxWidth);
    int height = std::min(int(windowFrame.bottom - windowFrame.top), maxHeight);
    width = std::max(width, 1);
    height = std::max(height, 1);
    const int x = monitor.rcWork.left + (workWidth - width) / 2;
    const int y = monitor.rcWork.top + (workHeight - height) / 2;

    return SetWindowPos(hwnd_, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
}
