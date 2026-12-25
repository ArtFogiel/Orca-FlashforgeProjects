#ifndef slic3r_GUI_FilamentTracker_hpp_
#define slic3r_GUI_FilamentTracker_hpp_

#include <ctime>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <boost/filesystem/path.hpp>

namespace Slic3r { namespace GUI {

// A roll of filament. All strings are UTF-8, weights are grams of filament without the empty spool.
struct FilamentRoll
{
    int         id { 0 };
    std::string name;            // empty: unnamed, forgotten once used up
    std::string material;
    std::string color;           // #RRGGBB
    double      remaining { 0 };
    double      capacity { 0 };  // the most it ever held, for judging how full it is
};

// What a printer reports at one moment, reduced to what matters here.
struct FilamentPrinterState
{
    struct Slot
    {
        int         id { 0 };
        bool        loaded { false };
        std::string material;
        std::string color;
    };
    std::string       serial;
    std::string       name;
    std::string       status;
    std::string       file;
    std::string       job_id;
    double            progress { 0 }; // 0 to 1
    std::vector<Slot> slots;
};

struct FilamentEvent
{
    enum class Type {
        RollLoaded,      // filament was put into `slot`: ask which roll it is
        RollEmpty,       // the roll in `slot` ran out
        ConfirmRolls,    // first contact in this session, rolls may have been swapped meanwhile
        AssumedFinished, // a print ended while nobody watched, its full weight was deducted
        UnknownPrint     // a print ended whose weight is not known
    };
    Type        type;
    std::string serial;
    std::string printer;
    int         slot { 0 };
    std::string text; // roll or file name, if there is one
};

// Keeps account of the filament rolls. Knows nothing about windows or the network, and must be
// used from one thread only.
class FilamentTracker
{
public:
    using Usage = std::map<int, double>; // slot -> grams

    struct Slot
    {
        bool        loaded { false };
        int         roll { 0 };      // 0: not tracked
        int         last_roll { 0 }; // what was in there before, a likely answer when it comes back
        std::string material;
        std::string color;
    };
    struct Job
    {
        std::string file;
        std::string job_id;
        Usage       usage;
        double      charged { 0 };  // share of `usage` already deducted
        bool        known { true }; // false: usage is not known
    };
    struct SentFile
    {
        std::string file;
        Usage       usage;
        std::time_t print_requested { 0 }; // 0: only uploaded, or already started
    };
    struct Printer
    {
        std::string           name;
        std::map<int, Slot>   slots;
        std::vector<SentFile> files; // oldest first
        bool                  has_job { false };
        Job                   job;
    };
    struct Shortage
    {
        int          slot;
        double       needed;
        FilamentRoll roll;
    };

    // Everything is kept in `file`. A damaged file is set aside, not overwritten.
    void load(const boost::filesystem::path &file);
    bool save();

    // Digests a report of a printer. Returns what the user should hear about.
    std::vector<FilamentEvent> update(const FilamentPrinterState &state, std::time_t now);

    // Remembers how much a file takes from each slot. `print`: it is about to be printed.
    void set_file_usage(const std::string &serial, const std::string &file, const Usage &usage, bool print, std::time_t now);
    // Rolls that hold less than the given usage. Slots without a tracked roll are not reported.
    std::vector<Shortage> shortages(const std::string &serial, const Usage &usage) const;

    const std::map<int, FilamentRoll>    &rolls() const { return m_rolls; }
    const std::map<std::string, Printer> &printers() const { return m_printers; }
    const FilamentRoll                   *find_roll(int id) const;
    // Where the roll is. False: in no printer.
    bool                                  locate(int roll, std::string &serial, int &slot) const;

    int  add_roll(FilamentRoll roll);
    bool update_roll(const FilamentRoll &roll);
    void remove_roll(int id);
    // roll 0: whatever is in the slot is not tracked.
    void assign(const std::string &serial, int slot, int roll);

    // Reduces a file name to what the printer and Flash Studio agree on.
    static std::string normalize_file(const std::string &file);

private:
    void charge(Printer &printer, double progress);
    void finish_job(Printer &printer, bool completed);
    void unload(Slot &slot, bool empty);
    void forget_if_empty(int roll);

    boost::filesystem::path          m_file;
    int                              m_next_id { 1 };
    std::map<int, FilamentRoll>      m_rolls;
    std::map<std::string, Printer>   m_printers;
    // Not stored:
    std::set<std::string>                           m_seen;    // printers heard of in this session
    std::map<std::string, std::map<int, int>>       m_pending; // slot changes awaiting a second report
    bool                                            m_dirty { false };
    double                                          m_saved_charge { 0 };
};

}} // namespace Slic3r::GUI

#endif
