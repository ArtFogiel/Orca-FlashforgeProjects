#ifndef slic3r_GUI_FilamentRolls_hpp_
#define slic3r_GUI_FilamentRolls_hpp_

#include <deque>
#include <vector>

#include <wx/event.h>
#include <wx/string.h>
#include <wx/timer.h>

#include "FilamentTracker.hpp"
#include "FlashForge/MultiComDef.hpp"

class wxWindow;

namespace Slic3r { namespace GUI {

class FilamentRollsDialog;
class PartPlate;
struct ComConnectionReadyEvent;
struct ComDevDetailUpdateEvent;

// Connects the filament account to the printers and to the user: feeds it with what the printers
// report, asks about new rolls and shows the overview.
class FilamentRolls : public wxEvtHandler
{
public:
    static FilamentRolls &inst();

    // Starts listening to the printers. Further calls do nothing.
    void start();
    void show_dialog();
    FilamentTracker &tracker() { return m_tracker; }
    // Messages the user has not seen in the overview yet.
    size_t unread() const { return m_notices.size(); }
    // Saves and refreshes the overview.
    void changed();

    // Grams per slot that a print takes, from the weight per tool of the sliced plate.
    static FilamentTracker::Usage plate_usage(PartPlate &plate, bool use_station, const std::vector<com_material_mapping_t> &mappings);
    static FilamentTracker::Usage file_usage(const com_gcode_data_t &file, bool use_station, const std::vector<com_material_mapping_t> &mappings);

    // False: a roll is too short and the user does not want to print.
    bool confirm_enough(wxWindow *parent, const com_id_list_t &printers, const FilamentTracker::Usage &usage);
    void file_sent(const com_id_list_t &printers, const std::string &file, const FilamentTracker::Usage &usage, bool print);

    static wxString roll_title(const FilamentRoll &roll);
    static wxString printer_title(const std::string &serial, const FilamentTracker::Printer &printer);

private:
    FilamentRolls();

    void on_ready(ComConnectionReadyEvent &evt);
    void on_detail(ComDevDetailUpdateEvent &evt);
    void on_timer(wxTimerEvent &evt);
    void digest(com_id_t id);
    void notify(const wxString &text, bool warning);
    static std::string serial_of(com_id_t id);
    static void refresh_button();

    friend class FilamentRollsDialog;

    FilamentTracker           m_tracker;
    std::vector<wxString>     m_notices;
    std::deque<FilamentEvent> m_questions; // rolls to ask about, one at a time
    wxTimer                   m_timer;
    FilamentRollsDialog      *m_dialog { nullptr };
    bool                      m_started { false };
    bool                      m_asking { false };
};

}} // namespace Slic3r::GUI

#endif
