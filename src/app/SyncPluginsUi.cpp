// Ayarlar › Bağlantılar › Senkronizasyon eklentileri (docs/DEVELOPMENT.md 3.99): install a plugin (a .zip, or a folder's
// manifest.json on the desktop), and for each installed one its switch, its status (account, waiting and failed events,
// the last error) and its actions: settings (built from its settings_schema), sign in / out (out also clears its browser
// session, after a confirmation), "Kitaplığı al" (library.pull, with its progress and a stop), sync now, logs, retry the
// failed events, remove. The runner is app/SyncPlugins.
#include "app/AppContext.h"
#include "app/SettingsWidgets.h"
#include "app/SyncPlugins.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "plugins/SettingsForm.h"
#include "ui/Popups.h"
#include "ui/TextBox.h"
#include "ui/Window.h"

#ifdef _WIN32
#include <shobjidl.h>
#include <wrl/client.h>
#else
#include "ui/FileDialog.h"
#endif

#include <algorithm>
#include <charconv>
#include <ctime>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace st::app {

using ui::Button;
using ui::ButtonKind;

namespace {

namespace sp = syncplugins;
namespace fs = std::filesystem;
using nlohmann::json;

constexpr const char* kTag = "syncplugins";
constexpr size_t kLogLines = 60;

std::wstring wide(const std::string& s) { return toWide(s); }

// Plugins installed in this run and not turned on yet: their card says what to do next (a new plugin is installed
// turned off, so its settings can be looked at first).
std::set<std::string>& freshInstalls() {
    static std::set<std::string> ids;
    return ids;
}

// The first line of an error, cut to a row's width (a script's stack trace stays in the log).
std::wstring firstLine(const std::string& error, size_t max = 140) {
    const size_t from = error.find_first_not_of(" \t\r\n");
    if (from == std::string::npos) return {};
    std::string line = error.substr(from, error.find_first_of("\r\n", from) - from);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
    std::wstring w = wide(line);
    if (w.size() > max) w = w.substr(0, max - 1) + L"…";
    return w;
}

// The package to install: a .zip, or (desktop) a plugin folder's manifest.json.
std::optional<fs::path> pickPackage() {
    const std::wstring title = tr(L"Eklenti dosyasını seç"), kind = tr(L"Eklenti (ZIP, manifest.json)");
    std::optional<fs::path> file;
#ifndef _WIN32
    ui::filedialog::Options o;
    o.title = title;
    o.acceptLabel = tr(L"Yükle");
    o.filters = {{kind, {L"*.zip", L"manifest.json"}}, {tr(L"Tüm dosyalar"), {L"*"}}};
    auto files = ui::filedialog::open(ctx().window, o, false);
    if (!files.empty()) file = files.front();
#else
    using Microsoft::WRL::ComPtr;
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return file;
    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
    const std::wstring all = tr(L"Tüm dosyalar");
    const COMDLG_FILTERSPEC types[] = {{kind.c_str(), L"*.zip;manifest.json"}, {all.c_str(), L"*.*"}};
    dlg->SetFileTypes(2, types);
    dlg->SetTitle(title.c_str());
    dlg->SetOkButtonLabel(tr(L"Yükle"));
    if (dlg->Show(ctx().window ? ctx().window->hwnd() : nullptr) != S_OK) return file;
    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (SUCCEEDED(dlg->GetResult(&item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
        file = fs::path(path);
        CoTaskMemFree(path);
    }
#endif
    // A folder's manifest.json: the folder is the package.
    if (file && file->filename() == "manifest.json") file = file->parent_path();
    return file;
}

void installPicked() {
    const auto file = pickPackage();
    if (!file) return;
    sp::install(*file, [](std::string id, std::string error) {
        if (!error.empty()) {
            ST_LOG_WARN(kTag, "install: {}", error);
            toast(i18n::format(tr(L"Eklenti yüklenemedi: {}"), {wide(error)}), true);
            return;
        }
        const auto info = sp::get(id);
        const std::wstring name = info ? wide(info->installed.manifest.name) : wide(id);
        if (info && !info->installed.enabled) freshInstalls().insert(id);
        toast(i18n::format(tr(L"{} kapalı yüklendi: ayarlarına bak, eklentiyi aç ve «Giriş yap»a bas."), {name}));
    });
}

std::wstring statusText(const sp::Info& i) {
    std::vector<std::wstring> lines;
    if (i.busy == "sync") lines.push_back(tr(L"Senkronize ediliyor…"));
    else if (i.busy == "login") lines.push_back(tr(L"Giriş penceresi açık…"));
    else if (i.busy == "remove") lines.push_back(tr(L"Kaldırılıyor…"));
    else if (i.busy == "logout") lines.push_back(tr(L"Çıkış yapılıyor…"));
    else if (i.busy == "pull") {
        std::wstring line = tr(L"Kitaplık alınıyor…");
        if (!i.pull.progress.label.empty()) line += L" " + wide(i.pull.progress.label);
        if (i.pull.progress.total > 0)
            line += L" (" + std::to_wstring(i.pull.progress.done) + L"/" + std::to_wstring(i.pull.progress.total) + L")";
        else if (i.pull.pages > 0)
            line += L" · " + i18n::plural(L"{} sayfa", i.pull.pages);
        lines.push_back(std::move(line));
    }
    if (!i.installed.enabled) {
        lines.push_back(freshInstalls().count(i.installed.manifest.id)
                            ? tr(L"Kapalı yüklendi. Ayarlarını kontrol et, eklentiyi aç ve «Giriş yap»a bas.")
                            : tr(L"Kapalı"));
    } else if (i.status.known) {
        if (i.status.authenticated)
            lines.push_back(i.status.accountLabel.empty() ? tr(L"Giriş yapıldı")
                                                          : i18n::format(tr(L"Giriş yapıldı: {}"), {wide(i.status.accountLabel)}));
        else
            lines.push_back(tr(L"Giriş yapılmadı"));
        if (!i.status.message.empty()) lines.back() += L" · " + wide(i.status.message);
    }
    if (!i.missingSettings.empty()) {
        std::wstring keys;
        for (const auto& k : i.missingSettings) {
            const auto* s = i.installed.manifest.setting(k);
            if (!keys.empty()) keys += L", ";
            keys += wide(s && !s->label.empty() ? s->label : k);
        }
        lines.push_back(i18n::format(tr(L"Eksik ayarlar: {}"), {keys}));
    }
    const size_t waiting = i.counts.pending + i.counts.inFlight + i.counts.retryScheduled;
    std::wstring queue = waiting ? i18n::plural(L"{} olay gönderilmeyi bekliyor", static_cast<long long>(waiting))
                                 : tr(L"Gönderilecek olay yok");
    if (i.counts.deadLetter) queue += L" · " + i18n::plural(L"{} olay başarısız", static_cast<long long>(i.counts.deadLetter));
    lines.push_back(std::move(queue));
    // Only its first line: the whole message (a script's stack trace) is in Günlük.
    if (!i.lastError.empty()) lines.push_back(i18n::format(tr(L"Son hata: {}"), {firstLine(i.lastError)}));
    std::wstring out;
    for (auto& l : lines) {
        if (!out.empty()) out += L"\n";
        out += l;
    }
    return out;
}

std::wstring titleOf(const sp::Info& i) { return wide(i.installed.manifest.name) + L" " + wide(i.installed.manifest.version); }

// ---- Settings ---------------------------------------------------------------------------------------------------

// One field of the form: a copy of its setting (plugins::FormField) and its control.
struct Field {
    plugins::FormField form;
    ui::TextBox* box = nullptr;
    ui::Toggle* toggle = nullptr;
};

std::wstring jsonText(const json& v) {
    if (v.is_string()) return wide(v.get<std::string>());
    if (v.is_number_integer()) return std::to_wstring(v.get<long long>());
    if (v.is_number()) {
        std::string s = v.dump();
        return wide(s);
    }
    return {};
}

std::wstring labelOf(const plugins::Setting& s) { return wide(s.label.empty() ? s.key : s.label); }

void openSettings(const std::string& id) {
    const auto info = sp::get(id);
    if (!info) return;
    const auto& manifest = info->installed.manifest;
    json current;
    try {
        current = sp::store().settings(id, false);
    } catch (const std::exception& e) {
        toast(i18n::format(tr(L"Ayarlar okunamadı: {}"), {wide(e.what())}), true);
        return;
    }
    auto fields = std::make_shared<std::vector<Field>>();
    fields->reserve(manifest.settings.size());
    auto* d = ui::Dialog::open(ctx().window, i18n::format(tr(L"{} ayarları"), {wide(manifest.name)}),
                               manifest.settings.empty() ? tr(L"Bu eklentinin ayarı yok.") : std::wstring{}, 600);
    for (const auto& s : manifest.settings) {
        Field f;
        f.form.setting = s;   // a copy: `info` is gone by the time Kaydet runs
        const json v = current.contains(s.key) ? current[s.key] : json();
        std::wstring label = labelOf(s);
        if (s.required) label += L" *";
        auto* row = d->body()->add<SettingRow>(label, wide(s.description));
        if (s.type == "boolean") {
            f.toggle = row->control<ui::Toggle>(40.f);
            f.toggle->setOn(v.is_boolean() ? v.get<bool>() : (s.defaultValue.is_boolean() && s.defaultValue.get<bool>()), false);
        } else if (s.type == "select") {
            // Labels can be long (a plugin's own words): the control goes under the text, which wraps.
            row->setStacked(true);
            f.form.choice = v.is_string() ? v.get<std::string>() : (s.defaultValue.is_string() ? s.defaultValue.get<std::string>() : std::string{});
            auto* b = row->control<Button>(240.f, ButtonKind::Secondary, f.form.choice->empty() ? tr(L"Seç") : wide(*f.form.choice), "");
            b->setDropdown(true);
            const size_t index = fields->size();
            b->onClick = [b, fields, index] {
                Field& fld = (*fields)[index];
                std::vector<ui::MenuItem> items;
                for (const auto& o : fld.form.setting.options) {
                    ui::MenuItem it{wide(o), "", {}, [b, fields, index, o] {
                                        (*fields)[index].form.choice = o;
                                        b->setLabel(wide(o));
                                    }};
                    it.checked = fld.form.choice && *fld.form.choice == o;
                    items.push_back(std::move(it));
                }
                const gfx::Rect r = b->toWindow(b->rect());
                ui::Menu::open(ctx().window, {r.x, r.bottom() + 4}, std::move(items));
            };
        } else {
            row->setStacked(true);
            const bool secret = s.type == "secret";
            const bool wasSet = secret && v.is_string();
            // The default shows as the empty field's hint (an empty field saves "back to the default").
            f.box = row->control<ui::TextBox>(10000.f, ui::TextBox::Look::Field,
                                              wasSet ? tr(L"Kayıtlı; değiştirmek için yaz") : jsonText(s.defaultValue));
            if (secret) f.box->setMasked(true);
            else f.box->setText(jsonText(v));
        }
        fields->push_back(std::move(f));
    }
    if (manifest.settings.empty()) {
        d->addButton(tr(L"Kapat"), ButtonKind::Ghost, {});
        return;
    }
    d->addButton(tr(L"Vazgeç"), ButtonKind::Ghost, {});
    d->addButton(
        tr(L"Kaydet"), ButtonKind::Primary,
        [d, fields, id] {
            std::vector<plugins::FormField> form;
            form.reserve(fields->size());
            for (const Field& f : *fields) {
                plugins::FormField ff = f.form;
                if (f.toggle) ff.on = f.toggle->on();
                if (f.box) ff.text = toUtf8(f.box->text());
                form.push_back(std::move(ff));
            }
            const plugins::FormValues got = plugins::formValues(form);
            if (!got.badNumber.empty()) {
                for (const Field& f : *fields)
                    if (f.box && f.form.setting.key == got.badNumber) {
                        f.box->setError(true);
                        toast(i18n::format(tr(L"{} bir sayı olmalı."), {labelOf(f.form.setting)}), true);
                    }
                return;
            }
            try {
                sp::saveSettings(id, got.values);
            } catch (const std::exception& e) {
                toast(i18n::format(tr(L"Ayarlar kaydedilemedi: {}"), {wide(e.what())}), true);
                return;
            }
            d->close();
        },
        false);
}

// ---- Logs -------------------------------------------------------------------------------------------------------

std::wstring logText(const std::string& id) {
    const auto entries = sp::logs(id);
    if (entries.empty()) return tr(L"Henüz kayıt yok.");
    std::wstring out;
    const size_t from = entries.size() > kLogLines ? entries.size() - kLogLines : 0;
    for (size_t i = from; i < entries.size(); ++i) {
        const auto& e = entries[i];
        const std::time_t t = static_cast<std::time_t>(e.timeMs / 1000);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        char when[16];
        std::strftime(when, sizeof when, "%H:%M:%S", &tm);
        if (!out.empty()) out += L"\n";
        out += wide(when) + L"  " + wide(e.level) + L"  " + wide(e.text.substr(0, 300));
    }
    return out;
}

void openLogs(const std::string& id) {
    const auto info = sp::get(id);
    if (!info) return;
    auto* d = ui::Dialog::open(ctx().window, i18n::format(tr(L"{} günlüğü"), {wide(info->installed.manifest.name)}), logText(id), 640);
    d->addLeadingButton(tr(L"Temizle"), ButtonKind::Secondary, [id] { sp::clearLogs(id); });
    d->addButton(tr(L"Kapat"), ButtonKind::Ghost, {});
}

// ---- Rows -------------------------------------------------------------------------------------------------------

void confirmRemove(const std::string& id) {
    const auto info = sp::get(id);
    if (!info) return;
    ui::Dialog::confirm(ctx().window, i18n::format(tr(L"{} kaldırılsın mı?"), {wide(info->installed.manifest.name)}),
                        tr(L"Eklentinin dosyaları, ayarları, oturumu ve henüz gönderilmemiş olayları silinir. Kitaplığın "
                           L"değişmez."),
                        tr(L"Kaldır"), [id] { sp::remove(id); }, true);
}

void confirmLogout(const std::string& id) {
    const auto info = sp::get(id);
    if (!info) return;
    ui::Dialog::confirm(ctx().window, tr(L"Hesaptan çıkılsın ve tarayıcı oturumu temizlensin mi?"),
                        i18n::format(tr(L"{} hesabından çıkar; eklentinin çerezleri ve site verileri silinir. Bir dahaki "
                                        L"girişte giriş formu boş açılır. Kitaplığın değişmez."),
                                     {wide(info->installed.manifest.name)}),
                        tr(L"Çıkış yap"), [id] { sp::logout(id); }, true);
}

std::vector<ui::MenuItem> actions(const sp::Info& i) {
    const std::string id = i.installed.manifest.id;
    const bool idle = i.busy.empty();
    std::vector<ui::MenuItem> items;
    const bool on = i.installed.enabled;
    const bool signedIn = i.status.known && i.status.authenticated;
    if (i.canPull) {
        if (i.busy == "pull") {
            items.push_back({tr(L"Kitaplık alımını durdur"), "close", {}, [id] { sp::cancelPull(id); }});
        } else {
            ui::MenuItem pull{tr(L"Kitaplığı al"), "download", {}, [id] { sp::pullLibrary(id); }};
            pull.enabled = idle && on && signedIn && i.missingSettings.empty();
            if (!signedIn) pull.tooltip = tr(L"Önce giriş yap.");
            items.push_back(std::move(pull));
        }
    }
    items.push_back({tr(L"Ayarlar"), "settings", {}, [id] { openSettings(id); }});
    if (signedIn) {
        ui::MenuItem out{tr(L"Çıkış yap"), "logout", {}, [id] { confirmLogout(id); }};
        out.enabled = idle && on;
        items.push_back(std::move(out));
    } else {
        ui::MenuItem in{tr(L"Giriş yap"), "user", {}, [id] { sp::login(id); }};
        in.enabled = idle && on && i.missingSettings.empty();
        if (!on) in.tooltip = tr(L"Önce eklentiyi aç.");
        items.push_back(std::move(in));
    }
    ui::MenuItem now{tr(L"Şimdi senkronize et"), "refresh", {}, [id] { sp::syncNow(id); }};
    now.enabled = idle && on && i.missingSettings.empty();
    items.push_back(std::move(now));
    ui::MenuItem retry{tr(L"Başarısız olayları yeniden dene"), "refresh", {}, [id] {
                           const size_t n = sp::retryFailed(id);
                           toast(n ? i18n::plural(L"{} olay yeniden denenecek", static_cast<long long>(n))
                                   : tr(L"Yeniden denenecek olay yok"));
                       }};
    retry.enabled = i.counts.deadLetter > 0;
    items.push_back(std::move(retry));
    items.push_back({tr(L"Günlük"), "list", {}, [id] { openLogs(id); }});
    ui::MenuItem sep;
    sep.separator = true;
    items.push_back(std::move(sep));
    ui::MenuItem del{tr(L"Kaldır"), "trash", {}, [id] { confirmRemove(id); }};
    del.destructive = true;
    del.enabled = i.busy != "remove";
    items.push_back(std::move(del));
    return items;
}

// One plugin: its switch and its status, kept current.
class PluginRow : public SettingRow {
public:
    PluginRow(const sp::Info& info, const std::function<void()>& rebuild) : SettingRow(titleOf(info), statusText(info)), id_(info.installed.manifest.id) {
        auto* t = control<ui::Toggle>(40.f);
        t->setOn(info.installed.enabled, false);
        t->onChange = [id = id_, t](bool v) {
            const auto i = sp::get(id);
            if (v && i && !i->missingSettings.empty()) toast(tr(L"Göndermeden önce eksik ayarları doldur."));
            if (v) freshInstalls().erase(id);
            sp::setEnabled(id, v);
            (void)t;
        };
        toggle_ = t;
        sp::subscribe(life_.ref(), [this, rebuild] {
            const auto i = sp::get(id_);
            if (!i) return rebuild();   // removed
            setDescription(statusText(*i));
            if (toggle_->on() != i->installed.enabled) toggle_->setOn(i->installed.enabled);
        });
    }

private:
    std::string id_;
    ui::Toggle* toggle_ = nullptr;
    Lifetime life_;
};

// Signed out: "Giriş yap" beside "Yönet", so signing in is not hidden in the menu. Off, or with settings missing,
// the button says what to do first (and opens the settings for the latter).
bool showLogin(const sp::Info& i) { return !(i.status.known && i.status.authenticated); }

void loginOrExplain(const std::string& id) {
    const auto i = sp::get(id);
    if (!i || !i->busy.empty()) return;
    if (!i->installed.enabled) {
        toast(tr(L"Önce eklentiyi aç."));
        return;
    }
    if (!i->missingSettings.empty()) {
        toast(tr(L"Göndermeden önce eksik ayarları doldur."));
        openSettings(id);
        return;
    }
    sp::login(id);
}

// The actions row's control: signed out [Giriş yap] [Yönet ▾]; signed in [Kitaplığı al] [Çıkış yap] [Yönet ▾]
// (Kitaplığı al only with "library.pull"; [Durdur] while it runs). Beside the row's text (a desktop) they are one line
// ending on the row's right edge; under it (a phone) they start at the card's left edge and wrap onto more lines when
// they don't fit (360 dp: [Kitaplığı al] [Çıkış yap] / [Yönet ▾]).
class PluginButtons : public ui::Widget {
public:
    explicit PluginButtons(const std::string& id) {
        login_ = add<Button>(ButtonKind::Primary, tr(L"Giriş yap"), "user");
        login_->onClick = [id] { loginOrExplain(id); };
        pull_ = add<Button>(ButtonKind::Primary, tr(L"Kitaplığı al"), "download");
        pull_->onClick = [id] { sp::pullLibrary(id); };
        pull_->setTooltip(tr(L"Eklentideki beğenilerini ve çalma listelerini kitaplığına ekler. Bunlar geri gönderilmez."));
        stop_ = add<Button>(ButtonKind::Secondary, tr(L"Durdur"), "close");
        stop_->onClick = [id] { sp::cancelPull(id); };
        logout_ = add<Button>(ButtonKind::Secondary, tr(L"Çıkış yap"), "logout");
        logout_->onClick = [id] { confirmLogout(id); };
        manage_ = add<Button>(ButtonKind::Secondary, tr(L"Yönet"), "settings");
        manage_->setDropdown(true);
        manage_->onClick = [this, id] {
            const auto i = sp::get(id);
            if (!i) return;
            const gfx::Rect r = manage_->toWindow(manage_->rect());
            ui::Menu::open(ctx().window, {r.x, r.bottom() + 4}, actions(*i));
        };
    }
    void update(const sp::Info& i) {
        const bool signedIn = i.status.known && i.status.authenticated;
        const bool pulling = i.busy == "pull";
        const bool idle = i.busy.empty();
        login_->setEnabled(idle);
        pull_->setEnabled(idle && i.installed.enabled && i.missingSettings.empty());
        logout_->setEnabled(idle);
        bool changed = show(login_, !signedIn && !pulling);
        changed |= show(pull_, signedIn && i.canPull && !pulling);
        changed |= show(stop_, pulling);
        changed |= show(logout_, signedIn && !pulling);
        if (!changed) return;
        requestLayout();
        if (parent()) parent()->requestLayout();
    }
    // One line.
    float naturalWidth() {
        float w = 0;
        for (Button* b : visibleButtons()) w += (w > 0 ? kGap : 0) + widthOf(b);
        return w;
    }
    // At width `w` (SettingRow, stacked): as many lines as the buttons wrap to.
    float wrappedHeight(float w) {
        const int lines = static_cast<int>(flow(w).size());
        return lines * kLineH + std::max(0, lines - 1) * kGap;
    }
    void layout() override {
        const gfx::Rect r = rect();
        const auto lines = flow(r.w);
        if (lines.size() <= 1) {   // one line, ending on the right edge (beside the text, the rect is exactly as wide)
            float x = r.w;
            const auto bs = visibleButtons();
            for (auto it = bs.rbegin(); it != bs.rend(); ++it) {
                const float bw = std::min(r.w, widthOf(*it));
                x -= bw;
                (*it)->setRect({std::max(0.f, x), 0, bw, r.h});
                x -= kGap;
            }
            return;
        }
        float y = 0;
        for (const auto& line : lines) {   // wrapped: from the left edge
            float x = 0;
            for (Button* b : line) {
                const float bw = std::min(r.w, widthOf(b));
                b->setRect({x, y, bw, kLineH});
                x += bw + kGap;
            }
            y += kLineH + kGap;
        }
    }

private:
    static constexpr float kGap = 8;
    static constexpr float kLineH = 40;
    static bool show(Button* b, bool on) {
        if (b->visible() == on) return false;
        b->setVisible(on);
        return true;
    }
    // Left to right.
    std::vector<Button*> visibleButtons() {
        std::vector<Button*> out;
        for (Button* b : {login_, pull_, stop_, logout_, manage_})
            if (b->visible()) out.push_back(b);
        return out;
    }
    float widthOf(Button* b) { return b == manage_ ? manageW() : std::ceil(b->naturalWidth()); }
    // The buttons in lines no wider than `w` (a button wider than `w` alone on its line, cut to `w`).
    std::vector<std::vector<Button*>> flow(float w) {
        std::vector<std::vector<Button*>> lines;
        float x = 0;
        for (Button* b : visibleButtons()) {
            const float bw = widthOf(b);
            if (lines.empty() || (x > 0 && x + kGap + bw > w + 0.5f)) {
                lines.emplace_back();
                x = 0;
            }
            x += (x > 0 ? kGap : 0) + bw;
            lines.back().push_back(b);
        }
        return lines;
    }
    float manageW() { return std::max(gfx::metrics::phone() ? 120.f : 150.f, std::ceil(manage_->naturalWidth())); }
    Button* login_ = nullptr;
    Button* pull_ = nullptr;
    Button* stop_ = nullptr;
    Button* logout_ = nullptr;
    Button* manage_ = nullptr;
};

class ActionsRow : public SettingRow {
public:
    ActionsRow(const sp::Info& info, std::wstring about) : SettingRow(tr(L"Eklenti işlemleri"), std::move(about)), id_(info.installed.manifest.id) {
        buttons_ = control<PluginButtons>(150.f, id_);
        buttons_->update(info);
        sp::subscribe(life_.ref(), [this] {
            if (const auto i = sp::get(id_)) buttons_->update(*i);
        });
    }

private:
    std::string id_;
    PluginButtons* buttons_ = nullptr;
    Lifetime life_;
};

// The list changed (an install): the page is built again.
class ListWatch : public ui::Widget {
public:
    ListWatch(size_t count, const std::function<void()>& rebuild) {
        sp::subscribe(life_.ref(), [count, rebuild] {
            if (sp::list().size() != count) rebuild();
        });
    }
    float preferredHeight(float) override { return 0; }

private:
    Lifetime life_;
};

} // namespace

ui::Widget* buildSyncPluginRows(ui::Column* c, const std::function<void()>& rebuild) {
    auto* heading = settingsSubheading(c, tr(L"Senkronizasyon eklentileri"));
    const auto plugins = sp::list();
    c->add<ListWatch>(plugins.size(), rebuild);
    auto* row = c->add<SettingRow>(tr(L"Eklenti yükle"),
                                   tr(L"Bir eklenti, beğenilerindeki ve çalma listelerindeki değişiklikleri seçtiğin bir "
                                      L"hizmete gönderir. Eklentinin ZIP dosyasını seç; yeni eklenti kapalı yüklenir, "
                                      L"ayarlarına baktıktan sonra açarsın."));
    auto* install = row->control<Button>(150.f, ButtonKind::Secondary, tr(L"Eklenti yükle"), "plus");
    install->onClick = [] { installPicked(); };
    for (const auto& info : plugins) {
        c->add<PluginRow>(info, rebuild);
        const std::string id = info.installed.manifest.id;
        std::wstring about = wide(info.installed.manifest.description);
        if (about.empty()) about = wide(id);
        c->add<ActionsRow>(info, about);
    }
    return heading;
}

} // namespace st::app
