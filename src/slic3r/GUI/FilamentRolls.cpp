#include "FilamentRolls.hpp"

#include <algorithm>
#include <ctime>

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>

#include <wx/button.h>
#include <wx/choice.h>
#include <wx/clrpicker.h>
#include <wx/dcmemory.h>
#include <wx/dialog.h>
#include <wx/radiobut.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/statbmp.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Utils.hpp"

#include "FFUtils.hpp"
#include "FlashForge/MultiComMgr.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "NotificationManager.hpp"
#include "PartPlate.hpp"
#include "Plater.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/Label.hpp"

namespace Slic3r { namespace GUI {

namespace {

wxString grams(double g) { return wxString::Format("%d g", int(g + 0.5)); }

wxColour roll_colour(const std::string &color)
{
    wxColour c(from_u8(color));
    return c.IsOk() ? c : wxColour(200, 200, 200);
}

wxStaticBitmap *make_swatch(wxWindow *parent, const std::string &color)
{
    const int  size = parent->FromDIP(18);
    wxBitmap   bmp(size, size);
    wxMemoryDC dc(bmp);
    dc.SetBackground(wxBrush(parent->GetBackgroundColour()));
    dc.Clear();
    dc.SetPen(wxPen(wxColour(150, 150, 150)));
    dc.SetBrush(wxBrush(roll_colour(color)));
    dc.DrawRoundedRectangle(0, 0, size, size, parent->FromDIP(3));
    dc.SelectObject(wxNullBitmap);
    return new wxStaticBitmap(parent, wxID_ANY, bmp);
}

Button *make_button(wxWindow *parent, const wxString &label, bool primary, std::function<void()> fn)
{
    auto *button = new Button(parent, label);
    button->SetStyle(primary ? ButtonStyle::Confirm : ButtonStyle::Regular, ButtonType::Window);
    button->Bind(wxEVT_BUTTON, [fn](wxCommandEvent &) { fn(); });
    return button;
}

wxStaticText *make_text(wxWindow *parent, const wxString &label, const wxFont &font = Label::Body_13)
{
    // Names are free text: no mnemonics.
    wxString text = label;
    text.Replace("&", "&&");
    auto *ctrl = new wxStaticText(parent, wxID_ANY, text);
    ctrl->SetFont(font);
    return ctrl;
}

// Asks for a roll. Three uses: filament was loaded or a slot is to be changed (choice between a new
// roll and the known ones), a new roll for the shelf, and editing a roll.
class RollDialog : public wxDialog
{
public:
    // `rolls`: offered as known rolls, `preselect` among them (0: a new roll).
    RollDialog(wxWindow *parent, const wxString &title, const wxString &headline, const FilamentRoll &roll,
               const std::vector<FilamentRoll> &rolls, int preselect, const wxString &cancel)
        : wxDialog(parent, wxID_ANY, title), m_new(roll), m_rolls(rolls)
    {
        SetFont(wxGetApp().normal_font());
        SetBackgroundColour(*wxWHITE);
        auto *top = new wxBoxSizer(wxVERTICAL);
        const int gap = FromDIP(10);
        if (!headline.empty())
            top->Add(make_text(this, headline, Label::Head_14), 0, wxLEFT | wxRIGHT | wxTOP, 2 * gap);

        auto *grid = new wxFlexGridSizer(2, gap, gap);
        grid->AddGrowableCol(1, 1);
        auto add_row = [&](const wxString &label, wxWindow *ctrl) {
            grid->Add(make_text(this, label), 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(ctrl, 1, wxEXPAND);
        };
        if (!m_rolls.empty()) {
            wxArrayString items;
            items.Add(_L("New roll"));
            for (const FilamentRoll &r : m_rolls)
                items.Add(FilamentRolls::roll_title(r) + "  -  " + grams(r.remaining));
            m_choice = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, items);
            m_choice->SetSelection(0);
            for (size_t i = 0; i < m_rolls.size(); ++i)
                if (m_rolls[i].id == preselect)
                    m_choice->SetSelection(int(i) + 1);
            m_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) { show_roll(); });
            add_row(_L("Roll"), m_choice);
        }
        m_grams = new wxSpinCtrl(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 0, 20000, 1000);
        add_row(_L("Filament left (g)"), m_grams);
        auto *quick = new wxBoxSizer(wxHORIZONTAL);
        for (int g : { 1000, 750, 500, 250 })
            quick->Add(make_button(this, grams(g), false, [this, g]() { m_grams->SetValue(g); }), 0, wxRIGHT, FromDIP(6));
        grid->AddSpacer(0);
        grid->Add(quick);
        m_name = new wxTextCtrl(this, wxID_ANY);
        m_name->SetMaxLength(60);
        m_name->SetHint(_L("Optional"));
        add_row(_L("Name"), m_name);
        m_material = new wxTextCtrl(this, wxID_ANY);
        m_material->SetMaxLength(30);
        add_row(_L("Material"), m_material);
        m_color = new wxColourPickerCtrl(this, wxID_ANY);
        add_row(_L("Color"), m_color);
        top->Add(grid, 0, wxEXPAND | wxALL, 2 * gap);

        auto *hint = make_text(this, _L("Weigh without the empty spool. Unnamed rolls are forgotten once they are empty."), Label::Body_12);
        hint->SetForegroundColour(wxColour(107, 107, 107));
        top->Add(hint, 0, wxLEFT | wxRIGHT, 2 * gap);

        auto *buttons = new wxBoxSizer(wxHORIZONTAL);
        buttons->AddStretchSpacer();
        buttons->Add(make_button(this, cancel, false, [this]() { EndModal(wxID_CANCEL); }), 0, wxRIGHT, gap);
        buttons->Add(make_button(this, _L("Save"), true, [this]() { EndModal(wxID_OK); }));
        top->Add(buttons, 0, wxEXPAND | wxALL, 2 * gap);

        show_roll();
        SetSizerAndFit(top);
        SetMinSize(wxSize(FromDIP(420), -1));
        Fit();
        CentreOnParent();
        wxGetApp().UpdateDlgDarkUI(this);
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &evt) {
            if (evt.GetKeyCode() == WXK_ESCAPE)
                EndModal(wxID_CANCEL);
            else if (evt.GetKeyCode() == WXK_RETURN || evt.GetKeyCode() == WXK_NUMPAD_ENTER)
                EndModal(wxID_OK);
            else
                evt.Skip();
        });
        m_grams->SetFocus();
        m_grams->SetSelection(-1, -1);
    }

    // The roll as entered. id 0: a new one.
    FilamentRoll roll() const
    {
        FilamentRoll r = selected();
        // The field shows whole grams; keep the fraction unless the user changed the number.
        if (m_grams->GetValue() != int(r.remaining + 0.5) || r.id == 0)
            r.remaining = m_grams->GetValue();
        r.name      = into_u8(m_name->GetValue().Trim().Trim(false));
        r.material  = into_u8(m_material->GetValue().Trim().Trim(false));
        r.color     = into_u8(m_color->GetColour().GetAsString(wxC2S_HTML_SYNTAX));
        return r;
    }

private:
    const FilamentRoll &selected() const
    {
        const int i = m_choice ? m_choice->GetSelection() : 0;
        return i > 0 ? m_rolls[size_t(i) - 1] : m_new;
    }
    void show_roll()
    {
        const FilamentRoll &r = selected();
        m_grams->SetValue(int(r.remaining + 0.5));
        m_name->ChangeValue(from_u8(r.name));
        m_material->ChangeValue(from_u8(r.material));
        m_color->SetColour(roll_colour(r.color));
    }

    FilamentRoll              m_new;
    std::vector<FilamentRoll> m_rolls;
    wxChoice                 *m_choice { nullptr };
    wxSpinCtrl               *m_grams;
    wxTextCtrl               *m_name;
    wxTextCtrl               *m_material;
    wxColourPickerCtrl       *m_color;
};

// Lets the user say what is in a slot. False: cancelled.
bool ask_for_slot(wxWindow *parent, const wxString &title, const std::string &serial, int slot_id, const wxString &cancel)
{
    FilamentTracker &tracker = FilamentRolls::inst().tracker();
    const auto       printer = tracker.printers().find(serial);
    if (printer == tracker.printers().end() || printer->second.slots.count(slot_id) == 0)
        return false;
    const FilamentTracker::Slot slot = printer->second.slots.at(slot_id);

    FilamentRoll fresh;
    fresh.remaining = 1000;
    fresh.material  = slot.material;
    fresh.color     = slot.color;

    // Rolls of the same material first; those in another slot are not available.
    std::vector<FilamentRoll> rolls;
    for (const auto &[id, r] : tracker.rolls()) {
        std::string in_printer;
        int         in_slot = 0;
        if (!tracker.locate(id, in_printer, in_slot) || (in_printer == serial && in_slot == slot_id))
            rolls.push_back(r);
    }
    std::stable_sort(rolls.begin(), rolls.end(), [&slot](const FilamentRoll &a, const FilamentRoll &b) {
        return (a.material == slot.material) > (b.material == slot.material);
    });

    const wxString headline = wxString::Format(_L("%s, slot %d"), FilamentRolls::printer_title(serial, printer->second), slot_id) +
                              (slot.material.empty() ? wxString() : ": " + from_u8(slot.material));
    RollDialog dlg(parent, title, headline, fresh, rolls, slot.roll != 0 ? slot.roll : slot.last_roll, cancel);
    if (dlg.ShowModal() != wxID_OK)
        return false;
    FilamentRoll roll = dlg.roll();
    if (roll.id == 0)
        roll.id = tracker.add_roll(roll);
    else
        tracker.update_roll(roll);
    tracker.assign(serial, slot_id, roll.id);
    FilamentRolls::inst().changed();
    return true;
}

} // namespace

// Overview -------------------------------------------------------------------------------------

class FilamentRollsDialog : public wxDialog
{
public:
    explicit FilamentRollsDialog(wxWindow *parent)
        : wxDialog(parent, wxID_ANY, _L("Filament rolls"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    {
        SetFont(wxGetApp().normal_font());
        SetBackgroundColour(*wxWHITE);
        auto *top = new wxBoxSizer(wxVERTICAL);
        m_list = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL);
        m_list->SetBackgroundColour(*wxWHITE);
        m_list->SetScrollRate(0, FromDIP(10));
        m_list->SetSizer(new wxBoxSizer(wxVERTICAL));
        top->Add(m_list, 1, wxEXPAND | wxALL, FromDIP(16));
        auto *buttons = new wxBoxSizer(wxHORIZONTAL);
        buttons->Add(make_button(this, _L("Add roll"), false, [this]() { edit(0); }));
        buttons->AddStretchSpacer();
        buttons->Add(make_button(this, _L("Close"), true, [this]() { Close(); }));
        top->Add(buttons, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(16));
        SetSizer(top);
        SetMinSize(wxSize(FromDIP(520), FromDIP(320)));
        SetSize(wxSize(FromDIP(640), FromDIP(520)));
        fill();
        CentreOnParent();
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent &) { Destroy(); });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &evt) {
            if (evt.GetKeyCode() == WXK_ESCAPE)
                Close();
            else
                evt.Skip();
        });
    }
    ~FilamentRollsDialog() override
    {
        // Whoever closes the overview has seen the messages.
        FilamentRolls::inst().m_dialog = nullptr;
        FilamentRolls::inst().m_notices.clear();
        FilamentRolls::refresh_button();
    }

    // Rebuilds the list, but only if something visible has changed: it is called with every report
    // of a printer.
    void refresh()
    {
        const wxString now = describe();
        if (now != m_shown)
            // Not from within the click handler of a button that is about to go.
            CallAfter([this]() { fill(); });
    }

private:
    wxString describe() const
    {
        FilamentTracker &tracker = FilamentRolls::inst().tracker();
        wxString         text;
        for (const wxString &notice : FilamentRolls::inst().m_notices)
            text << notice << "|";
        for (const auto &[serial, p] : tracker.printers()) {
            text << from_u8(p.name) << "|";
            for (const auto &[id, s] : p.slots)
                text << id << s.loaded << s.roll << from_u8(s.material + s.color) << "|";
        }
        for (const auto &[id, r] : tracker.rolls())
            text << id << from_u8(r.name + r.material + r.color) << int(r.remaining + 0.5) << "|";
        return text;
    }

    void fill()
    {
        FilamentTracker &tracker = FilamentRolls::inst().tracker();
        m_shown = describe();
        const int scroll = m_list->GetScrollPos(wxVERTICAL);
        m_list->Freeze();
        wxSizer *sizer = m_list->GetSizer();
        sizer->Clear(true);
        const int gap = FromDIP(8);

        auto row = [&](const std::string &color, const wxString &title, const wxString &amount, bool low) {
            auto *line = new wxBoxSizer(wxHORIZONTAL);
            line->Add(make_swatch(m_list, color), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
            auto *name = make_text(m_list, title);
            name->SetWindowStyleFlag(name->GetWindowStyleFlag() | wxST_ELLIPSIZE_END);
            line->Add(name, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
            auto *grams_left = make_text(m_list, amount);
            if (low)
                grams_left->SetForegroundColour(wxColour(208, 27, 27));
            line->Add(grams_left, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
            sizer->Add(line, 0, wxEXPAND | wxBOTTOM, gap);
            return line;
        };
        auto amount = [](const FilamentRoll &r) { return grams(r.remaining); };
        auto is_low = [](const FilamentRoll &r) { return r.remaining < 100.; };

        for (const wxString &notice : FilamentRolls::inst().m_notices) {
            auto *text = make_text(m_list, notice);
            text->SetForegroundColour(wxColour(208, 27, 27));
            text->Wrap(m_list->GetClientSize().x - gap);
            sizer->Add(text, 0, wxBOTTOM, gap);
        }
        sizer->Add(make_text(m_list, _L("In your printers"), Label::Head_14), 0, wxBOTTOM, gap);
        bool any = false;
        for (const auto &[serial, p] : tracker.printers()) {
            if (p.slots.empty())
                continue;
            any = true;
            sizer->Add(make_text(m_list, FilamentRolls::printer_title(serial, p), Label::Head_13), 0, wxTOP | wxBOTTOM, gap / 2);
            for (const auto &[id, slot] : p.slots) {
                const FilamentRoll *roll  = tracker.find_roll(slot.roll);
                wxString            title = wxString::Format(_L("Slot %d"), id) + ":  ";
                if (roll)
                    title += FilamentRolls::roll_title(*roll);
                else if (slot.loaded)
                    title += (slot.material.empty() ? _L("Filament") : from_u8(slot.material)) + ", " + _L("not tracked");
                else
                    title += _L("empty");
                wxBoxSizer *line = row(roll ? roll->color : slot.loaded ? slot.color : "#FFFFFF", title,
                                       roll ? amount(*roll) : wxString(), roll && is_low(*roll));
                if (slot.loaded || roll) {
                    const std::string s = serial;
                    const int         n = id;
                    line->Add(make_button(m_list, roll ? _L("Change") : _L("Set roll"), false, [this, s, n]() {
                        ask_for_slot(this, _L("Roll in this slot"), s, n, _L("Cancel"));
                    }), 0, wxALIGN_CENTER_VERTICAL);
                    if (roll)
                        line->Add(make_button(m_list, _L("Unassign"), false, [s, n]() {
                            FilamentRolls::inst().tracker().assign(s, n, 0);
                            FilamentRolls::inst().changed();
                        }), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, gap);
                }
            }
        }
        if (!any)
            sizer->Add(make_text(m_list, _L("Your printers appear here once they are connected.")), 0, wxBOTTOM, gap);

        sizer->Add(make_text(m_list, _L("All rolls"), Label::Head_14), 0, wxTOP | wxBOTTOM, gap);
        for (const auto &[id, r] : tracker.rolls()) {
            wxString    title = FilamentRolls::roll_title(r);
            std::string serial;
            int         slot = 0;
            if (tracker.locate(id, serial, slot))
                title += "  (" + wxString::Format(_L("%s, slot %d"), FilamentRolls::printer_title(serial, tracker.printers().at(serial)), slot) + ")";
            wxBoxSizer *line = row(r.color, title, amount(r), is_low(r));
            const int   n    = id;
            line->Add(make_button(m_list, _L("Edit"), false, [this, n]() { edit(n); }), 0, wxALIGN_CENTER_VERTICAL);
            line->Add(make_button(m_list, _L("Delete"), false, [this, n]() { remove(n); }), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, gap);
        }
        if (tracker.rolls().empty())
            sizer->Add(make_text(m_list, _L("No rolls yet. You are asked when you load one, or use \"Add roll\".")));

        m_list->FitInside();
        m_list->Layout();
        m_list->Scroll(0, scroll);
        wxGetApp().UpdateDlgDarkUI(this);
        m_list->Thaw();
    }

    // id 0: a new roll.
    void edit(int id)
    {
        FilamentTracker    &tracker = FilamentRolls::inst().tracker();
        const FilamentRoll *known   = tracker.find_roll(id);
        FilamentRoll        roll;
        roll.remaining = 1000;
        roll.material  = "PLA";
        roll.color     = "#FFFFFF";
        if (known)
            roll = *known;
        RollDialog dlg(this, known ? _L("Edit roll") : _L("Add roll"), "", roll, {}, 0, _L("Cancel"));
        if (dlg.ShowModal() != wxID_OK)
            return;
        // A running print goes on deducting while the dialog is open. Leave its number alone unless
        // the user entered another one.
        FilamentRoll        entered = dlg.roll();
        const FilamentRoll *current = tracker.find_roll(id);
        if (known && current && entered.remaining == roll.remaining)
            entered.remaining = current->remaining;
        if (!current || !tracker.update_roll(entered))
            tracker.add_roll(entered);
        FilamentRolls::inst().changed();
    }

    void remove(int id)
    {
        FilamentTracker    &tracker = FilamentRolls::inst().tracker();
        const FilamentRoll *roll    = tracker.find_roll(id);
        if (!roll || MessageDialog(this, wxString::Format(_L("Delete \"%s\"?"), FilamentRolls::roll_title(*roll)), _L("Filament rolls"),
                                   wxYES_NO | wxICON_QUESTION).ShowModal() != wxID_YES)
            return;
        tracker.remove_roll(id);
        FilamentRolls::inst().changed();
    }

    wxScrolledWindow *m_list;
    wxString          m_shown;
};

// Controller -----------------------------------------------------------------------------------

FilamentRolls &FilamentRolls::inst()
{
    // Never destroyed: the printers' event sources may outlive any static object.
    static FilamentRolls *rolls = new FilamentRolls();
    return *rolls;
}

FilamentRolls::FilamentRolls() : m_timer(this) { Bind(wxEVT_TIMER, &FilamentRolls::on_timer, this); }

void FilamentRolls::start()
{
    if (m_started)
        return;
    m_started = true;
    m_tracker.load(boost::filesystem::path(data_dir()) / "filament_rolls.json");
    MultiComMgr::inst()->Bind(COM_CONNECTION_READY_EVENT, &FilamentRolls::on_ready, this);
    MultiComMgr::inst()->Bind(COM_DEV_DETAIL_UPDATE_EVENT, &FilamentRolls::on_detail, this);
}

void FilamentRolls::changed()
{
    m_tracker.save();
    if (m_dialog)
        m_dialog->refresh();
}

void FilamentRolls::show_dialog()
{
    if (m_dialog == nullptr)
        m_dialog = new FilamentRollsDialog(wxGetApp().mainframe);
    m_dialog->Show();
    m_dialog->Raise();
}

wxString FilamentRolls::roll_title(const FilamentRoll &roll)
{
    const wxString material = from_u8(roll.material);
    if (roll.name.empty())
        return material.empty() ? _L("Unnamed roll") : wxString::Format(_L("Unnamed %s"), material);
    return material.empty() ? from_u8(roll.name) : from_u8(roll.name) + " (" + material + ")";
}

wxString FilamentRolls::printer_title(const std::string &serial, const FilamentTracker::Printer &printer)
{
    return from_u8(printer.name.empty() ? serial : printer.name);
}

std::string FilamentRolls::serial_of(com_id_t id)
{
    bool                  valid = false;
    const com_dev_data_t &data  = MultiComMgr::inst()->devData(id, &valid);
    if (!valid)
        return {};
    return data.connectMode == COM_CONNECT_LAN ? std::string(data.lanDevInfo.serialNumber) : data.wanDevInfo.serialNumber;
}

void FilamentRolls::on_ready(ComConnectionReadyEvent &evt)
{
    evt.Skip();
    digest(evt.id);
}

void FilamentRolls::on_detail(ComDevDetailUpdateEvent &evt)
{
    evt.Skip();
    digest(evt.id);
}

void FilamentRolls::digest(com_id_t id)
{
    // The event may be older than the data, so look at the data itself.
    bool                  valid = false;
    const com_dev_data_t &data  = MultiComMgr::inst()->devData(id, &valid);
    if (!valid || data.devDetail == nullptr)
        return;
    const fnet_dev_detail_t &detail = *data.devDetail;
    auto                     str    = [](const char *s) { return std::string(s ? s : ""); };

    FilamentPrinterState state;
    state.serial = serial_of(id);
    if (data.connectMode == COM_CONNECT_WAN) {
        if (!is_wan_device_online(data))
            return;
        // A printer connected both ways reports twice, at different times. The network one is quicker.
        for (com_id_t other : MultiComMgr::inst()->getReadyDevList()) {
            const com_dev_data_t &d = MultiComMgr::inst()->devData(other);
            if (other != id && d.connectMode == COM_CONNECT_LAN && serial_of(other) == state.serial)
                return;
        }
    }
    state.name     = str(detail.name);
    state.status   = str(detail.status);
    state.file     = str(detail.printFileName);
    state.job_id   = str(detail.jobId);
    state.progress = detail.printProgress;
    if (detail.matlStationInfo.slotInfos != nullptr && detail.matlStationInfo.slotCnt > 0) {
        for (int i = 0; i < detail.matlStationInfo.slotCnt; ++i) {
            const fnet_matl_slot_info_t &slot = detail.matlStationInfo.slotInfos[i];
            state.slots.push_back({ slot.slotId, slot.hasFilament == 1, str(slot.materialName), str(slot.materialColor) });
        }
    } else if (detail.nozzleCnt <= 1) {
        // A single spool, counted as slot 1.
        const std::string material = str(detail.indepMatlInfo.materialName);
        state.slots.push_back({ 1, detail.hasRightFilament == 1, material.empty() ? str(detail.rightFilamentType) : material,
                                str(detail.indepMatlInfo.materialColor) });
    }

    for (const FilamentEvent &e : m_tracker.update(state, std::time(nullptr))) {
        const wxString printer = from_u8(e.printer);
        const wxString text    = from_u8(e.text);
        switch (e.type) {
        case FilamentEvent::Type::RollLoaded:
            m_questions.push_back(e);
            break;
        case FilamentEvent::Type::RollEmpty:
            notify(wxString::Format(_L("%s, slot %d: the filament roll is empty."), printer, e.slot), true);
            break;
        case FilamentEvent::Type::ConfirmRolls:
            notify(wxString::Format(_L("Are the same filament rolls still in %s?"), printer), false);
            break;
        case FilamentEvent::Type::AssumedFinished:
            notify(wxString::Format(_L("%s: \"%s\" ended while Flash Studio was closed. Its full weight was deducted from the rolls."), printer, text), false);
            break;
        case FilamentEvent::Type::UnknownPrint:
            notify(wxString::Format(_L("%s: the weight of \"%s\" is not known. Please correct the rolls it used."), printer, text), true);
            break;
        }
    }
    if (!m_questions.empty() && !m_timer.IsRunning())
        m_timer.Start(1000);
    if (m_dialog)
        m_dialog->refresh();
}

void FilamentRolls::refresh_button()
{
    MainFrame *frame = wxGetApp().mainframe;
    if (frame != nullptr && !wxGetApp().is_closing() && frame->project_tabs() != nullptr)
        frame->project_tabs()->Refresh();
}

void FilamentRolls::notify(const wxString &text, bool warning)
{
    // The notification is only visible in the 3D view and fades, the overview keeps the text.
    if (std::find(m_notices.begin(), m_notices.end(), text) == m_notices.end())
        m_notices.push_back(text);
    if (m_notices.size() > 5)
        m_notices.erase(m_notices.begin());
    refresh_button();
    Plater *plater = wxGetApp().plater();
    if (plater == nullptr)
        return;
    plater->get_notification_manager()->push_notification(
        NotificationType::CustomNotification,
        warning ? NotificationManager::NotificationLevel::WarningNotificationLevel : NotificationManager::NotificationLevel::RegularNotificationLevel,
        into_u8(text), into_u8(_L("Filament rolls")), [](wxEvtHandler *) {
            wxGetApp().CallAfter([]() { FilamentRolls::inst().show_dialog(); });
            return false;
        });
}

void FilamentRolls::on_timer(wxTimerEvent &)
{
    if (m_questions.empty()) {
        m_timer.Stop();
        return;
    }
    // Wait until no other dialog is open and the user is not busy in another program.
    MainFrame *frame = wxGetApp().mainframe;
    if (m_asking || frame == nullptr || !frame->IsShown() || !frame->IsEnabled() || wxGetApp().is_closing() || !wxTheApp->IsActive() ||
        wxGetMouseState().LeftIsDown())
        return;
    const FilamentEvent question = m_questions.front();
    m_questions.pop_front();

    // Still in there, and not answered in the overview meanwhile?
    const auto printer = m_tracker.printers().find(question.serial);
    if (printer == m_tracker.printers().end())
        return;
    const auto slot = printer->second.slots.find(question.slot);
    if (slot == printer->second.slots.end() || !slot->second.loaded || slot->second.roll != 0)
        return;
    m_asking = true;
    ScopeGuard asking([this]() { m_asking = false; });
    ask_for_slot(m_dialog ? static_cast<wxWindow *>(m_dialog) : frame, _L("Filament loaded"), question.serial, question.slot, _L("Don't track"));
}

// Sending --------------------------------------------------------------------------------------

static FilamentTracker::Usage usage_by_slot(const std::map<int, double> &by_tool, bool use_station, const std::vector<com_material_mapping_t> &mappings)
{
    FilamentTracker::Usage usage;
    for (const auto &[tool, g] : by_tool) {
        int slot = 1; // the only spool
        if (use_station) {
            const auto m = std::find_if(mappings.begin(), mappings.end(), [t = tool](const com_material_mapping_t &map) { return map.toolId == t; });
            if (m == mappings.end())
                continue;
            slot = m->slotId;
        }
        if (g > 0.)
            usage[slot] += g;
    }
    return usage;
}

FilamentTracker::Usage FilamentRolls::plate_usage(PartPlate &plate, bool use_station, const std::vector<com_material_mapping_t> &mappings)
{
    PlateData data;
    data.parse_filament_info(plate.get_slice_result());
    // A sliced file that was opened has its weights in the plate.
    if (data.slice_filaments_info.empty())
        data.slice_filaments_info = plate.get_slice_filaments_info();
    std::map<int, double> by_tool;
    for (const FilamentInfo &info : data.slice_filaments_info)
        by_tool[info.id] += info.used_g;
    return usage_by_slot(by_tool, use_station, mappings);
}

FilamentTracker::Usage FilamentRolls::file_usage(const com_gcode_data_t &file, bool use_station, const std::vector<com_material_mapping_t> &mappings)
{
    std::map<int, double> by_tool;
    for (const com_gcode_tool_data_t &tool : file.gcodeToolDatas)
        by_tool[tool.toolId] += tool.filemanetWeight;
    if (by_tool.empty() && !use_station)
        by_tool[0] = file.totalFilamentWeight;
    return usage_by_slot(by_tool, use_station, mappings);
}

bool FilamentRolls::confirm_enough(wxWindow *parent, const com_id_list_t &printers, const FilamentTracker::Usage &usage)
{
    wxString lines;
    for (com_id_t id : printers) {
        const std::string serial = serial_of(id);
        for (const FilamentTracker::Shortage &s : m_tracker.shortages(serial, usage))
            lines += "\n" + wxString::Format(_L("%s, slot %d: %s has %s left, the print needs %s."),
                                             printer_title(serial, m_tracker.printers().at(serial)), s.slot, roll_title(s.roll),
                                             grams(s.roll.remaining), grams(s.needed));
    }
    if (lines.empty())
        return true;
    return MessageDialog(parent, _L("There may not be enough filament:") + "\n" + lines + "\n\n" + _L("Print anyway?"), _L("Filament rolls"),
                         wxYES_NO | wxICON_WARNING).ShowModal() == wxID_YES;
}

void FilamentRolls::file_sent(const com_id_list_t &printers, const std::string &file, const FilamentTracker::Usage &usage, bool print)
{
    if (usage.empty())
        return;
    for (com_id_t id : printers) {
        const std::string serial = serial_of(id);
        if (!serial.empty())
            m_tracker.set_file_usage(serial, file, usage, print, std::time(nullptr));
    }
    m_tracker.save();
}

}} // namespace Slic3r::GUI
