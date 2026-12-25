#ifndef slic3r_GUI_ProjectTabs_hpp_
#define slic3r_GUI_ProjectTabs_hpp_

#include <memory>
#include <string>
#include <vector>

#include <boost/filesystem/path.hpp>
#include <wx/panel.h>
#include <wx/string.h>

class wxMenu;

namespace Slic3r { namespace GUI {

// Everything needed to put a project back on the plater after another project has used it.
// Plater::park_project() fills it in, Plater::resume_project() consumes it.
struct ParkedProject
{
    enum class Kind {
        Project,   // editable project, stored in `snapshot`
        Gcode,     // plain G-code preview, reloaded from `filename`
        GcodeThreeMf // sliced .gcode.3mf, reloaded from `filename`
    };

    Kind                    kind { Kind::Project };
    boost::filesystem::path snapshot;          // 3mf holding objects, plates and all settings
    wxString                name;              // title without extension
    wxString                filename;          // where the user saved it, empty when never saved
    bool                    dirty { false };   // unsaved changes at the time of parking
    int                     plate { 0 };
    size_t                  object_count { 0 };
};

struct ProjectTab
{
    int           id { 0 };
    ParkedProject project;
    bool          parked { false };            // false: lives on the plater, or is still blank
    // Physical printer this project is meant for. Empty serial: not assigned.
    std::string   printer_serial;
    wxString      printer_name;
    // Name of the printer profile, shown while no physical printer is assigned.
    wxString      printer_profile;
};

// Strip of project tabs below the title bar. Only one project is on the plater at a time; the
// others are parked on disk. All of them share the process, hence one FlashForge login session.
class ProjectTabBar : public wxPanel
{
public:
    explicit ProjectTabBar(wxWindow *parent);
    ~ProjectTabBar() override;

    // Creates an empty project in a new tab.
    void new_tab();
    // Opens a project file, asking for it, in a new tab. Reuses the current tab when it is blank.
    void open_in_new_tab();
    void activate(size_t idx);
    void activate_next(bool backwards);
    void close_tab(size_t idx);

    // Title or modified state of the project on the plater has changed.
    void refresh_active();
    void rescale();

    // Offers to save every parked project with unsaved changes. False: the user cancelled.
    bool confirm_close_parked();
    // The closing was cancelled after all: changes the user declined to save count as unsaved again.
    void close_cancelled();
    // The application is really closing: drop the parked files.
    void discard_all();
    // Brings back projects that were parked when a previous session crashed.
    void recover_orphans();

    // Physical printer of the current project, empty if none.
    std::string active_printer_serial() const;
    // Explains why the assigned printer cannot be used right now. Empty: it can, or none is assigned.
    wxString active_printer_problem() const;

private:
    struct Session;
    struct TabRects { wxRect tab, close, printer; };

    static Session &session();

    ProjectTab             &active();
    const ProjectTab       &active() const;
    bool                    can_leave_current();
    bool                    park_active();
    bool                    resume_active();
    bool                    switch_to(size_t idx);
    void                    remove_files(const ProjectTab &tab);
    void                    save_index(bool include_active = false);
    void                    assign_printer(size_t idx, const std::string &serial, const wxString &name, unsigned short pid);
    void                    show_printer_menu(size_t idx, const wxPoint &pos);
    void                    show_tab_menu(size_t idx, const wxPoint &pos);
    void                    fill_printer_menu(wxMenu &menu, size_t idx);

    void                    layout_tabs(std::vector<TabRects> &tabs, wxRect &plus) const;
    wxRect                  rolls_rect() const;
    int                     hit_tab(const wxPoint &pos) const;
    wxString                tab_title(size_t idx) const;
    wxString                tab_printer(size_t idx) const;

    void on_paint(wxPaintEvent &evt);
    void on_left_down(wxMouseEvent &evt);
    void on_right_down(wxMouseEvent &evt);
    void on_middle_down(wxMouseEvent &evt);
    void on_motion(wxMouseEvent &evt);
    void on_leave(wxMouseEvent &evt);

    wxPoint m_mouse { -1, -1 };
    int     m_tooltip_tab { -1 };
    bool    m_busy { false };
    std::vector<int> m_declined;               // ids of tabs whose changes the user gave up while closing
};

}} // namespace Slic3r::GUI

#endif
