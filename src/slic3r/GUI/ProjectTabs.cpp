#include "ProjectTabs.hpp"

#include <algorithm>
#include <ctime>

#include <boost/filesystem.hpp>
#include <boost/interprocess/sync/file_lock.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/menu.h>

#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"

#include "FFUtils.hpp"
#include "FilamentRolls.hpp"
#include "FlashForge/MultiComMgr.hpp"
#include "GLCanvas3D.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Jobs/Worker.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "Plater.hpp"
#include "Tab.hpp"
#include "Widgets/StateColor.hpp"

namespace fs = boost::filesystem;

namespace Slic3r { namespace GUI {

static constexpr const char *INDEX_FILE = "index.json";
static constexpr const char *LOCK_FILE  = "session.lock";

// The tabs outlive the tab bar, because MainFrame is rebuilt when the interface is recreated.
struct ProjectTabBar::Session
{
    std::vector<ProjectTab>                         tabs;
    size_t                                          active { 0 };
    int                                             next_id { 1 };
    fs::path                                        dir;
    std::unique_ptr<boost::interprocess::file_lock> lock;

    static fs::path root() { return fs::path(data_dir()) / "project_tabs"; }

    // Created on first use, so that a user with a single project never gets one.
    const fs::path &ensure_dir()
    {
        if (dir.empty()) {
            const fs::path path = root() / (std::to_string(get_current_pid()) + "_" + std::to_string(std::time(nullptr)));
            fs::create_directories(path);
            const fs::path lock_path = path / LOCK_FILE;
            boost::nowide::ofstream(lock_path.string()).close();
            // The native path type is a wide string on Windows, which file_lock accepts as well.
            auto new_lock = std::make_unique<boost::interprocess::file_lock>(lock_path.c_str());
            new_lock->try_lock();
            lock = std::move(new_lock);
            dir  = path;
        }
        return dir;
    }

    fs::path tab_dir(const ProjectTab &tab) const { return dir / std::to_string(tab.id); }
};

namespace {

struct DeviceEntry
{
    std::string    serial;
    wxString       name;
    std::string    status;
    unsigned short pid { 0 };
    bool           lan { false };
};

// Connected printers. A printer reachable both ways is listed once, as in the send dialog.
std::vector<DeviceEntry> connected_devices()
{
    std::vector<DeviceEntry> out;
    for (com_id_t id : MultiComMgr::inst()->getReadyDevList()) {
        bool                  valid = false;
        const com_dev_data_t &data  = MultiComMgr::inst()->devData(id, &valid);
        if (!valid || data.devDetail == nullptr)
            continue;
        DeviceEntry dev;
        dev.lan  = data.connectMode == COM_CONNECT_LAN;
        dev.name = wxString::FromUTF8(data.devDetail->name);
        if (dev.lan) {
            dev.serial = data.lanDevInfo.serialNumber;
            dev.pid    = data.lanDevInfo.pid;
            dev.status = data.devDetail->status ? data.devDetail->status : "";
        } else {
            dev.serial = data.wanDevInfo.serialNumber;
            dev.pid    = data.devDetail->pid;
            dev.status = data.wanDevInfo.status;
        }
        if (dev.serial.empty())
            continue;
        auto same = std::find_if(out.begin(), out.end(), [&dev](const DeviceEntry &d) { return d.serial == dev.serial; });
        if (same == out.end())
            out.emplace_back(std::move(dev));
        else if (dev.lan)
            *same = std::move(dev);
    }
    std::sort(out.begin(), out.end(), [](const DeviceEntry &a, const DeviceEntry &b) { return a.name.CmpNoCase(b.name) < 0; });
    return out;
}

// Finds a visible printer profile for the given model, preferring the current nozzle variant.
std::string find_printer_preset(PresetBundle &bundle, const std::string &model_id)
{
    const std::string variant = bundle.printers.get_edited_preset().config.opt_string("printer_variant");
    std::string       fallback;
    for (const Preset &preset : bundle.printers.get_presets()) {
        if (!preset.is_visible || preset.is_default)
            continue;
        if (const_cast<Preset &>(preset).get_current_printer_type(&bundle) != model_id)
            continue;
        if (preset.config.opt_string("printer_variant") == variant)
            return preset.name;
        if (fallback.empty())
            fallback = preset.name;
    }
    return fallback;
}

wxString current_printer_profile()
{
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    return bundle ? from_u8(bundle->printers.get_selected_preset().name) : wxString();
}

// A project title is free text; keep only what every file system accepts.
std::string snapshot_file_name(const wxString &title)
{
    wxString name = title;
    for (const wxUniChar &c : wxString("\\/:*?\"<>|"))
        name.Replace(wxString(c), "_");
    name.Trim().Trim(false);
    if (name.empty())
        name = "project";
    return into_u8(name.Left(80)) + ".3mf";
}

} // namespace

ProjectTabBar::Session &ProjectTabBar::session()
{
    static Session s;
    return s;
}

ProjectTabBar::ProjectTabBar(wxWindow *parent) : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetFont(wxGetApp().normal_font());

    Session &s = session();
    if (s.tabs.empty()) {
        ProjectTab tab;
        tab.id           = s.next_id++;
        tab.project.name = _L("Untitled");
        s.tabs.emplace_back(std::move(tab));
    } else {
        // The interface was rebuilt, and the plater with it: the current tab starts over.
        active().project      = ParkedProject();
        active().project.name = _L("Untitled");
        active().parked       = false;
    }
    rescale();

    Bind(wxEVT_PAINT, &ProjectTabBar::on_paint, this);
    Bind(wxEVT_LEFT_DOWN, &ProjectTabBar::on_left_down, this);
    Bind(wxEVT_RIGHT_DOWN, &ProjectTabBar::on_right_down, this);
    Bind(wxEVT_MIDDLE_DOWN, &ProjectTabBar::on_middle_down, this);
    Bind(wxEVT_MOTION, &ProjectTabBar::on_motion, this);
    Bind(wxEVT_LEAVE_WINDOW, &ProjectTabBar::on_leave, this);
    Bind(wxEVT_SIZE, [this](wxSizeEvent &evt) { Refresh(); evt.Skip(); });
}

ProjectTabBar::~ProjectTabBar() = default;

void ProjectTabBar::rescale()
{
    SetMinSize(wxSize(-1, FromDIP(42)));
    Refresh();
}

ProjectTab       &ProjectTabBar::active()       { return session().tabs[session().active]; }
const ProjectTab &ProjectTabBar::active() const { return session().tabs[session().active]; }

std::string ProjectTabBar::active_printer_serial() const { return active().printer_serial; }

wxString ProjectTabBar::active_printer_problem() const
{
    const ProjectTab &tab = active();
    if (tab.printer_serial.empty())
        return {};

    const auto devices = connected_devices();
    const auto dev = std::find_if(devices.begin(), devices.end(), [&tab](const DeviceEntry &d) { return d.serial == tab.printer_serial; });
    if (dev == devices.end())
        return wxString::Format(_L("This project is assigned to \"%s\", which is not connected."), tab.printer_name);

    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle->printers.get_edited_preset().get_printer_type(bundle) != FFUtils::getPrinterModelId(dev->pid))
        return wxString::Format(_L("This project is assigned to \"%s\", but it is sliced for a different printer model."), tab.printer_name);
    if (dev->status != "ready")
        return wxString::Format(_L("This project is assigned to \"%s\", which is busy."), tab.printer_name);
    return {};
}

// Switching ------------------------------------------------------------------------------------

bool ProjectTabBar::can_leave_current()
{
    Plater *plater = wxGetApp().plater();
    if (m_busy || plater == nullptr || plater->is_loading_project())
        return false;
    if (!plater->get_ui_job_worker().is_idle()) {
        MessageDialog(wxGetApp().mainframe, _L("Please wait for the running operation to finish before switching projects."),
                      _L("Switch project"), wxOK | wxICON_INFORMATION).ShowModal();
        return false;
    }
    if (plater->get_view3D_canvas3D()->get_gizmos_manager().is_in_editing_mode(true))
        return false;
    if (plater->is_background_process_slicing() &&
        MessageDialog(wxGetApp().mainframe, _L("This project is still slicing. Switching projects stops it. Continue?"),
                      _L("Switch project"), wxYES_NO | wxICON_QUESTION).ShowModal() != wxID_YES)
        return false;
    return true;
}

bool ProjectTabBar::park_active()
{
    Session    &s   = session();
    ProjectTab &tab = active();
    try {
        s.ensure_dir();
        const fs::path dir = s.tab_dir(tab);
        fs::create_directories(dir);
        // Write next to the previous snapshot and replace it only once complete.
        ParkedProject parked;
        parked.snapshot = dir / ("new_" + std::to_string(std::time(nullptr))) / fs::path(into_path(from_u8(snapshot_file_name(wxGetApp().plater()->get_project_name()))));
        fs::create_directories(parked.snapshot.parent_path());
        if (!wxGetApp().plater()->park_project(parked)) {
            boost::system::error_code ec;
            fs::remove_all(parked.snapshot.parent_path(), ec);
            throw std::runtime_error("the project could not be written");
        }
        const fs::path previous = tab.parked ? tab.project.snapshot.parent_path() : fs::path();
        tab.project = std::move(parked);
        tab.parked  = true;
        if (!previous.empty() && previous != tab.project.snapshot.parent_path()) {
            boost::system::error_code ec;
            fs::remove_all(previous, ec);
        }
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "ProjectTabs: parking failed: " << ex.what();
        MessageDialog(wxGetApp().mainframe,
                      _L("The current project could not be set aside, so it stays open. Please check the free disk space."),
                      _L("Switch project"), wxOK | wxICON_WARNING).ShowModal();
        return false;
    }
    tab.printer_profile = current_printer_profile();
    save_index(true);
    return true;
}

bool ProjectTabBar::resume_active()
{
    ProjectTab &tab    = active();
    Plater     *plater = wxGetApp().plater();
    if (!tab.parked) {
        plater->start_blank_project();
        return true;
    }
    return plater->resume_project(tab.project);
}

bool ProjectTabBar::switch_to(size_t idx)
{
    Session &s = session();
    if (idx >= s.tabs.size() || idx == s.active || !can_leave_current())
        return false;

    m_busy = true;
    ScopeGuard busy_guard([this]() {
        m_busy = false;
        refresh_active();
    });
    wxBusyCursor wait;

    if (!park_active())
        return false;

    const size_t previous = s.active;
    s.active = idx;
    if (!resume_active()) {
        // The parked file is left alone, so the user can try again.
        BOOST_LOG_TRIVIAL(error) << "ProjectTabs: resuming failed: " << s.tabs[idx].project.snapshot.string();
        s.active = previous;
        const bool restored = resume_active();
        MessageDialog(wxGetApp().mainframe,
                      restored ? _L("The project could not be opened.") :
                                 wxString::Format(_L("The project could not be opened. A copy of your previous project is kept in:\n%s"),
                                                  from_path(s.tabs[previous].project.snapshot)),
                      _L("Switch project"), wxOK | wxICON_WARNING).ShowModal();
        return false;
    }
    // From here on the regular crash backup looks after the project on the plater.
    save_index();
    // The widget that had the focus may be gone or hidden, and shortcuts would go nowhere.
    wxGetApp().plater()->get_current_canvas3D()->force_set_focus();
    return true;
}

void ProjectTabBar::activate(size_t idx) { switch_to(idx); }

void ProjectTabBar::activate_next(bool backwards)
{
    const size_t n = session().tabs.size();
    if (n > 1)
        activate((session().active + (backwards ? n - 1 : 1)) % n);
}

void ProjectTabBar::new_tab()
{
    Session   &s = session();
    ProjectTab tab;
    tab.id           = s.next_id++;
    tab.project.name = _L("Untitled");
    s.tabs.emplace_back(std::move(tab));
    if (!switch_to(s.tabs.size() - 1)) {
        s.tabs.pop_back();
        Refresh();
    }
}

void ProjectTabBar::open_in_new_tab()
{
    wxString filename;
    wxGetApp().load_project(this, filename);
    if (filename.empty())
        return;

    Plater    *plater = wxGetApp().plater();
    const bool blank  = plater->model().objects.empty() && plater->get_project_filename().empty() && !plater->only_gcode_mode() &&
                       !plater->is_gcode_3mf();
    if (!blank) {
        const int previous = active().id;
        new_tab();
        if (active().id == previous)
            return;
    }
    plater->load_project(filename);
    refresh_active();
}

void ProjectTabBar::close_tab(size_t idx)
{
    Session &s = session();
    if (idx >= s.tabs.size() || m_busy)
        return;
    const int closing_id = s.tabs[idx].id;

    // A parked project without changes can go without being loaded.
    if (idx != s.active && !s.tabs[idx].project.dirty) {
        remove_files(s.tabs[idx]);
        s.tabs.erase(s.tabs.begin() + idx);
        if (idx < s.active)
            --s.active;
        save_index();
        Refresh();
        return;
    }

    // Otherwise it has to be on the plater, where it can be shown and saved.
    const int return_id = s.tabs[s.active].id;
    if (idx != s.active && !switch_to(idx))
        return;
    if (!can_leave_current())
        return;

    Plater *plater = wxGetApp().plater();
    auto    check  = [](bool saved) {
        return saved || wxGetApp().check_and_save_current_preset_changes(_L("Close project"), _L("Some presets are modified."));
    };
    if (plater->close_with_confirm(check) == wxID_CANCEL)
        return;

    m_busy = true;
    ScopeGuard busy_guard([this]() {
        m_busy = false;
        refresh_active();
    });

    remove_files(active());
    if (s.tabs.size() == 1) {
        // The last tab turns into a blank project.
        ProjectTab blank;
        blank.id           = s.next_id++;
        blank.project.name = _L("Untitled");
        s.tabs.front()     = std::move(blank);
        s.active           = 0;
        plater->start_blank_project();
        save_index();
        return;
    }

    s.tabs.erase(s.tabs.begin() + s.active);
    auto back = std::find_if(s.tabs.begin(), s.tabs.end(), [&](const ProjectTab &t) { return t.id == return_id && return_id != closing_id; });
    s.active  = back != s.tabs.end() ? size_t(back - s.tabs.begin()) : std::min(s.active, s.tabs.size() - 1);
    if (!resume_active()) {
        MessageDialog(wxGetApp().mainframe,
                      wxString::Format(_L("The project could not be opened. A copy of it is kept in:\n%s"), from_path(active().project.snapshot)),
                      _L("Switch project"), wxOK | wxICON_WARNING).ShowModal();
        // Do not let the blank plater overwrite the copy: give it a tab of its own.
        ProjectTab blank;
        blank.id           = s.next_id++;
        blank.project.name = _L("Untitled");
        s.tabs.emplace_back(std::move(blank));
        s.active = s.tabs.size() - 1;
        plater->start_blank_project();
    }
    save_index();
}

bool ProjectTabBar::confirm_close_parked()
{
    Session &s = session();
    m_declined.clear();
    for (size_t i = 0; i < s.tabs.size(); ++i) {
        if (i == s.active || !s.tabs[i].parked || !s.tabs[i].project.dirty)
            continue;
        if (!switch_to(i))
            return false;
        // Presets are handled by the caller, for the project that is active in the end.
        const int result = wxGetApp().plater()->close_with_confirm([](bool) { return true; });
        if (result == wxID_CANCEL)
            return false;
        // The project stays on the plater with all its content, in case the closing is cancelled later.
        if (result == wxID_NO)
            m_declined.push_back(s.tabs[i].id);
        refresh_active();
    }
    return true;
}

void ProjectTabBar::close_cancelled()
{
    Session &s = session();
    for (int id : m_declined)
        for (size_t i = 0; i < s.tabs.size(); ++i)
            if (s.tabs[i].id == id) {
                s.tabs[i].project.dirty = true;
                if (i == s.active)
                    wxGetApp().plater()->mark_unsaved();
            }
    m_declined.clear();
    save_index();
    Refresh();
}

void ProjectTabBar::discard_all()
{
    Session &s = session();
    s.lock.reset();
    if (!s.dir.empty()) {
        boost::system::error_code ec;
        fs::remove_all(s.dir, ec);
        s.dir.clear();
    }
}

void ProjectTabBar::remove_files(const ProjectTab &tab)
{
    if (session().dir.empty())
        return;
    boost::system::error_code ec;
    fs::remove_all(session().tab_dir(tab), ec);
}

// Crash recovery -------------------------------------------------------------------------------

void ProjectTabBar::save_index(bool include_active)
{
    Session &s = session();
    if (s.dir.empty())
        return;
    try {
        nlohmann::json tabs = nlohmann::json::array();
        for (size_t i = 0; i < s.tabs.size(); ++i) {
            const ProjectTab &tab = s.tabs[i];
            if (!tab.parked || (i == s.active && !include_active))
                continue;
            nlohmann::json j;
            j["id"]           = tab.id;
            j["kind"]         = int(tab.project.kind);
            j["snapshot"]     = into_u8(from_path(fs::relative(tab.project.snapshot, s.dir)));
            j["name"]         = into_u8(tab.project.name);
            j["filename"]     = into_u8(tab.project.filename);
            j["dirty"]        = tab.project.dirty;
            j["plate"]        = tab.project.plate;
            j["object_count"] = tab.project.object_count;
            j["serial"]       = tab.printer_serial;
            j["printer"]      = into_u8(tab.printer_name);
            j["profile"]      = into_u8(tab.printer_profile);
            tabs.push_back(std::move(j));
        }
        const fs::path          target = s.dir / INDEX_FILE;
        const fs::path          temp   = s.dir / "index.tmp";
        boost::nowide::ofstream out(temp.string());
        out << tabs.dump(1);
        out.close();
        if (out)
            fs::rename(temp, target);
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "ProjectTabs: writing the index failed: " << ex.what();
    }
}

void ProjectTabBar::recover_orphans()
{
    Session                  &s = session();
    boost::system::error_code ec;
    if (!fs::is_directory(Session::root(), ec))
        return;

    std::vector<fs::path> candidates;
    for (fs::directory_iterator it(Session::root(), ec), end; !ec && it != end; it.increment(ec))
        if (fs::is_directory(it->path()) && it->path() != s.dir)
            candidates.push_back(it->path());

    size_t recovered = 0;
    for (const fs::path &old : candidates) {
        try {
            const fs::path lock_path = old / LOCK_FILE;
            if (fs::exists(lock_path)) {
                boost::interprocess::file_lock lock(lock_path.c_str());
                if (!lock.try_lock())
                    continue; // another running instance owns it
                lock.unlock();
            }
            if (fs::exists(old / INDEX_FILE)) {
                boost::nowide::ifstream in((old / INDEX_FILE).string());
                const nlohmann::json    tabs = nlohmann::json::parse(in);
                for (const nlohmann::json &j : tabs) {
                    ProjectTab tab;
                    tab.id                   = s.next_id++;
                    tab.parked               = true;
                    tab.project.kind         = ParkedProject::Kind(j.at("kind").get<int>());
                    tab.project.name         = from_u8(j.at("name").get<std::string>());
                    tab.project.filename     = from_u8(j.at("filename").get<std::string>());
                    tab.project.dirty        = j.at("dirty").get<bool>();
                    tab.project.plate        = j.at("plate").get<int>();
                    tab.project.object_count = j.at("object_count").get<size_t>();
                    tab.printer_serial       = j.at("serial").get<std::string>();
                    tab.printer_name         = from_u8(j.at("printer").get<std::string>());
                    tab.printer_profile      = from_u8(j.at("profile").get<std::string>());

                    if (tab.project.kind == ParkedProject::Kind::Project) {
                        const fs::path from = old / into_path(from_u8(j.at("snapshot").get<std::string>()));
                        if (!fs::exists(from))
                            continue;
                        s.ensure_dir();
                        const fs::path to = s.tab_dir(tab) / "recovered" / from.filename();
                        fs::create_directories(to.parent_path());
                        fs::rename(from, to);
                        tab.project.snapshot = to;
                    } else if (!fs::exists(into_path(tab.project.filename)))
                        continue;
                    s.tabs.emplace_back(std::move(tab));
                    ++recovered;
                }
            }
            save_index();
            fs::remove_all(old, ec);
        } catch (const std::exception &ex) {
            // Keep the directory: its files may still be of use to the user.
            BOOST_LOG_TRIVIAL(error) << "ProjectTabs: recovering " << old.string() << " failed: " << ex.what();
        }
    }
    if (recovered > 0) {
        BOOST_LOG_TRIVIAL(info) << "ProjectTabs: recovered " << recovered << " project(s)";
        Refresh();
    }
}

// Printer assignment ---------------------------------------------------------------------------

void ProjectTabBar::assign_printer(size_t idx, const std::string &serial, const wxString &name, unsigned short pid)
{
    Session &s = session();
    if (idx >= s.tabs.size())
        return;
    if (serial.empty()) {
        s.tabs[idx].printer_serial.clear();
        s.tabs[idx].printer_name.clear();
        save_index();
        Refresh();
        return;
    }

    // The printer profile belongs to the project, which has to be on the plater to change it.
    if (idx != s.active && !switch_to(idx))
        return;

    PresetBundle     *bundle = wxGetApp().preset_bundle;
    const std::string model  = FFUtils::getPrinterModelId(pid);
    if (bundle->printers.get_edited_preset().get_printer_type(bundle) != model) {
        const std::string preset = find_printer_preset(*bundle, model);
        if (preset.empty()) {
            MessageDialog(wxGetApp().mainframe,
                          wxString::Format(_L("There is no printer profile for \"%s\" yet. Add its model to the printer list first."), name),
                          _L("Assign printer"), wxOK | wxICON_INFORMATION).ShowModal();
            return;
        }
        if (!wxGetApp().get_tab(Preset::TYPE_PRINTER)->select_preset(preset))
            return; // the user kept the modified profile
    }
    active().printer_serial = serial;
    active().printer_name   = name;
    save_index();
    refresh_active();
}

void ProjectTabBar::fill_printer_menu(wxMenu &menu, size_t idx)
{
    const ProjectTab &tab     = session().tabs[idx];
    const auto        devices = connected_devices();

    auto add = [&](const wxString &label, bool checked, const std::string &serial, const wxString &name, unsigned short pid) {
        wxMenuItem *item = menu.AppendCheckItem(wxID_ANY, label);
        item->Check(checked);
        menu.Bind(wxEVT_MENU, [this, idx, serial, name, pid](wxCommandEvent &) {
            CallAfter([this, idx, serial, name, pid]() { assign_printer(idx, serial, name, pid); });
        }, item->GetId());
    };

    add(_L("No fixed printer"), tab.printer_serial.empty(), "", "", 0);
    menu.AppendSeparator();
    bool listed = false;
    for (const DeviceEntry &dev : devices) {
        wxString label = dev.name + "  (" + from_u8(FFUtils::getPrinterName(dev.pid)) + ")";
        if (!dev.status.empty())
            label += "  -  " + from_u8(dev.status);
        label.Replace("&", "&&");
        listed |= dev.serial == tab.printer_serial;
        add(label, dev.serial == tab.printer_serial, dev.serial, dev.name, dev.pid);
    }
    if (!tab.printer_serial.empty() && !listed) {
        wxMenuItem *item = menu.AppendCheckItem(wxID_ANY, tab.printer_name + "  -  " + _L("not connected"));
        item->Check(true);
        item->Enable(false);
    } else if (devices.empty())
        menu.Append(wxID_ANY, _L("No printer connected"))->Enable(false);
}

void ProjectTabBar::show_printer_menu(size_t idx, const wxPoint &pos)
{
    wxMenu menu;
    fill_printer_menu(menu, idx);
    PopupMenu(&menu, pos);
}

void ProjectTabBar::show_tab_menu(size_t idx, const wxPoint &pos)
{
    wxMenu  menu;
    auto    add = [&menu, this](const wxString &label, std::function<void()> fn) {
        wxMenuItem *item = menu.Append(wxID_ANY, label);
        menu.Bind(wxEVT_MENU, [this, fn](wxCommandEvent &) { CallAfter(fn); }, item->GetId());
    };
    add(_L("New project"), [this]() { new_tab(); });
    add(_L("Open project in new tab") + "...", [this]() { open_in_new_tab(); });
    if (idx < session().tabs.size()) {
        menu.AppendSeparator();
        fill_printer_menu(menu, idx);
        menu.AppendSeparator();
        add(_L("Close"), [this, idx]() { close_tab(idx); });
    }
    PopupMenu(&menu, pos);
}

// Drawing and mouse ----------------------------------------------------------------------------

void ProjectTabBar::refresh_active()
{
    if (m_busy)
        return;
    const Plater *plater = wxGetApp().plater();
    if (plater == nullptr)
        return;
    ProjectTab &tab     = active();
    tab.project.name    = const_cast<Plater *>(plater)->get_project_name();
    tab.project.dirty   = plater->is_project_dirty();
    tab.printer_profile = current_printer_profile();
    Refresh();
}

wxString ProjectTabBar::tab_title(size_t idx) const
{
    const ParkedProject &project = session().tabs[idx].project;
    const wxString       name    = project.name.empty() ? _L("Untitled") : project.name;
    return project.dirty ? "*" + name : name;
}

wxString ProjectTabBar::tab_printer(size_t idx) const
{
    const ProjectTab &tab = session().tabs[idx];
    if (!tab.printer_serial.empty())
        return tab.printer_name;
    return tab.printer_profile.empty() ? _L("Choose printer") : tab.printer_profile;
}

void ProjectTabBar::layout_tabs(std::vector<TabRects> &tabs, wxRect &plus) const
{
    const int    h       = GetClientSize().y;
    const int    plus_w  = FromDIP(34);
    const int    n       = int(session().tabs.size());
    const int    avail   = rolls_rect().x - plus_w;
    const int    w       = std::max(FromDIP(60), std::min(FromDIP(220), avail / std::max(1, n)));
    const int    close_w = FromDIP(20);
    int          x       = 0;
    tabs.clear();
    for (int i = 0; i < n; ++i, x += w) {
        TabRects r;
        r.tab     = wxRect(x, 0, w, h);
        r.close   = wxRect(x + w - close_w - FromDIP(4), (h - close_w) / 2, close_w, close_w);
        r.printer = wxRect(x, h / 2, w - close_w - FromDIP(6), h - h / 2);
        tabs.push_back(r);
    }
    plus = wxRect(std::min(x, avail), 0, plus_w, h);
}

static wxString rolls_label()
{
    const size_t unread = FilamentRolls::inst().unread();
    return unread == 0 ? _L("Filament rolls") : _L("Filament rolls") + wxString::Format(" (%d)", int(unread));
}

wxRect ProjectTabBar::rolls_rect() const
{
    const int w = GetTextExtent(rolls_label()).x + FromDIP(28);
    return wxRect(GetClientSize().x - w, 0, w, GetClientSize().y);
}

int ProjectTabBar::hit_tab(const wxPoint &pos) const
{
    std::vector<TabRects> tabs;
    wxRect                plus;
    layout_tabs(tabs, plus);
    if (plus.Contains(pos) || rolls_rect().Contains(pos))
        return -1;
    for (size_t i = 0; i < tabs.size(); ++i)
        if (tabs[i].tab.Contains(pos))
            return int(i);
    return -1;
}

void ProjectTabBar::on_paint(wxPaintEvent &)
{
    wxAutoBufferedPaintDC dc(this);
    auto color = [](const char *hex) { return StateColor::darkModeColorFor(wxColour(hex)); };
    const wxColour bar = color("#F0F0F1"), front = color("#FFFFFF"), line = color("#CECECE"), text = color("#262E30"), faint = color("#6B6B6B");

    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(bar));
    dc.DrawRectangle(GetClientRect());

    std::vector<TabRects> tabs;
    wxRect                plus;
    layout_tabs(tabs, plus);
    const int pad = FromDIP(10);

    wxFont title_font = GetFont(), printer_font = GetFont();
    printer_font.SetPointSize(std::max(6, printer_font.GetPointSize() - 1));

    for (size_t i = 0; i < tabs.size(); ++i) {
        const TabRects &r         = tabs[i];
        const bool      is_active = i == session().active;
        if (is_active) {
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(front));
            dc.DrawRectangle(r.tab);
            dc.SetBrush(wxBrush(wxColour("#00A0E9")));
            dc.DrawRectangle(r.tab.x, 0, r.tab.width, FromDIP(2));
        }
        dc.SetPen(wxPen(line));
        dc.DrawLine(r.tab.GetRight(), FromDIP(6), r.tab.GetRight(), r.tab.height - FromDIP(6));

        const int text_w = r.close.x - r.tab.x - pad - FromDIP(2);
        dc.SetFont(title_font);
        dc.SetTextForeground(is_active ? text : faint);
        dc.DrawText(wxControl::Ellipsize(tab_title(i), dc, wxELLIPSIZE_END, text_w), r.tab.x + pad, r.tab.height / 2 - dc.GetCharHeight() + FromDIP(1));
        dc.SetFont(printer_font);
        dc.SetTextForeground(r.printer.Contains(m_mouse) ? text : faint);
        const wxString arrow = wxString::FromUTF8(" \xE2\x96\xBE");
        wxString       label = tab_printer(i);
        label.StartsWith("Flashforge ", &label);
        const wxString printer = wxControl::Ellipsize(label, dc, wxELLIPSIZE_END, text_w - dc.GetTextExtent(arrow).x) + arrow;
        dc.DrawText(printer, r.tab.x + pad, r.tab.height / 2 + FromDIP(1));

        wxRect c = r.close;
        c.Deflate(FromDIP(6));
        dc.SetPen(wxPen(r.close.Contains(m_mouse) ? text : faint, FromDIP(1)));
        dc.DrawLine(c.GetTopLeft(), c.GetBottomRight() + wxPoint(1, 1));
        dc.DrawLine(c.GetBottomLeft(), c.GetTopRight() + wxPoint(1, -1));
    }

    const wxPoint m(plus.x + plus.width / 2, plus.height / 2);
    const int     arm = FromDIP(5);
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(bar));
    dc.DrawRectangle(plus);
    dc.SetPen(wxPen(plus.Contains(m_mouse) ? text : faint, FromDIP(1)));
    dc.DrawLine(m.x - arm, m.y, m.x + arm + 1, m.y);
    dc.DrawLine(m.x, m.y - arm, m.x, m.y + arm + 1);
    const wxRect rolls = rolls_rect();
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(bar));
    dc.DrawRectangle(rolls);
    dc.SetFont(title_font);
    dc.SetTextForeground(FilamentRolls::inst().unread() > 0 ? wxColour("#D01B1B") : rolls.Contains(m_mouse) ? wxColour("#00A0E9") : text);
    dc.DrawLabel(rolls_label(), rolls, wxALIGN_CENTER);

    dc.SetPen(wxPen(line));
    dc.DrawLine(0, GetClientSize().y - 1, GetClientSize().x, GetClientSize().y - 1);
}

void ProjectTabBar::on_left_down(wxMouseEvent &evt)
{
    std::vector<TabRects> tabs;
    wxRect                plus;
    layout_tabs(tabs, plus);
    const wxPoint pos = evt.GetPosition();
    if (rolls_rect().Contains(pos)) {
        CallAfter([]() { FilamentRolls::inst().show_dialog(); });
        return;
    }
    if (plus.Contains(pos)) {
        CallAfter([this]() { new_tab(); });
        return;
    }
    const int idx = hit_tab(pos);
    if (idx < 0)
        return;
    if (tabs[idx].close.Contains(pos))
        CallAfter([this, idx]() { close_tab(size_t(idx)); });
    else if (size_t(idx) != session().active)
        CallAfter([this, idx]() { activate(size_t(idx)); });
    else if (tabs[idx].printer.Contains(pos))
        CallAfter([this, idx, menu_pos = tabs[idx].tab.GetBottomLeft()]() { show_printer_menu(size_t(idx), menu_pos); });
}

void ProjectTabBar::on_right_down(wxMouseEvent &evt)
{
    const int     idx = hit_tab(evt.GetPosition());
    const wxPoint pos = evt.GetPosition();
    CallAfter([this, idx, pos]() { show_tab_menu(idx < 0 ? session().tabs.size() : size_t(idx), pos); });
}

void ProjectTabBar::on_middle_down(wxMouseEvent &evt)
{
    const int idx = hit_tab(evt.GetPosition());
    if (idx >= 0)
        CallAfter([this, idx]() { close_tab(size_t(idx)); });
}

void ProjectTabBar::on_motion(wxMouseEvent &evt)
{
    m_mouse       = evt.GetPosition();
    const int idx = hit_tab(m_mouse);
    if (idx != m_tooltip_tab) {
        m_tooltip_tab = idx;
        SetToolTip(idx >= 0 ? tab_title(idx) + "\n" + tab_printer(idx) : wxString());
    }
    Refresh();
    evt.Skip();
}

void ProjectTabBar::on_leave(wxMouseEvent &evt)
{
    m_mouse       = wxPoint(-1, -1);
    m_tooltip_tab = -1;
    Refresh();
    evt.Skip();
}

}} // namespace Slic3r::GUI
