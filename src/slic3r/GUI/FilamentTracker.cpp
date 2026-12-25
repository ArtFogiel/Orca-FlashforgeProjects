#include "FilamentTracker.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

namespace fs = boost::filesystem;
using nlohmann::json;

namespace Slic3r { namespace GUI {

// A roll that runs out rarely does so at exactly 0 g by our account. When filament vanishes in the
// middle of a print, a roll with at most this much left is taken to be empty, not unloaded.
static constexpr double EMPTY_TOLERANCE_G     = 50.;
static constexpr double EMPTY_TOLERANCE_SHARE = 0.15;
// Less than this is not worth keeping an unnamed roll for.
static constexpr double WORTHLESS_G = 1.;
static constexpr size_t MAX_FILES   = 100;
// How long after sending a file a print under an unfamiliar name is taken to be that file.
static constexpr std::time_t REQUEST_VALID_S = 30 * 60;

static bool is_printing(const std::string &s) { return s == "printing" || s == "pausing" || s == "pause"; }
static bool is_cancelling(const std::string &s) { return s == "canceling" || s == "cancel"; }

void FilamentTracker::load(const fs::path &file)
{
    m_file = file;
    m_rolls.clear();
    m_printers.clear();
    m_next_id = 1;

    boost::system::error_code ec;
    if (!fs::exists(file, ec))
        return;
    try {
        boost::nowide::ifstream in(file.string());
        const json              root = json::parse(in);

        std::map<int, FilamentRoll>    rolls;
        std::map<std::string, Printer> printers;
        int                            next_id = 1;
        for (const json &j : root.at("rolls")) {
            FilamentRoll r;
            r.id        = j.at("id").get<int>();
            r.name      = j.value("name", "");
            r.material  = j.value("material", "");
            r.color     = j.value("color", "");
            r.remaining = j.at("remaining").get<double>();
            r.capacity  = j.value("capacity", r.remaining);
            next_id     = std::max(next_id, r.id + 1);
            rolls.emplace(r.id, r);
        }
        auto usage_from = [](const json &j) {
            Usage usage;
            for (const json &u : j)
                usage[u.at("slot").get<int>()] = u.at("g").get<double>();
            return usage;
        };
        for (const json &j : root.at("printers")) {
            Printer p;
            p.name = j.value("name", "");
            for (const json &s : j.at("slots")) {
                Slot slot;
                slot.loaded    = s.at("loaded").get<bool>();
                slot.roll      = s.value("roll", 0);
                slot.last_roll = s.value("last_roll", 0);
                slot.material  = s.value("material", "");
                slot.color     = s.value("color", "");
                if (rolls.count(slot.roll) == 0)
                    slot.roll = 0;
                p.slots.emplace(s.at("id").get<int>(), slot);
            }
            for (const json &f : j.at("files"))
                p.files.push_back({ f.at("file").get<std::string>(), usage_from(f.at("usage")), f.value("print_requested", std::time_t(0)) });
            if (j.contains("job")) {
                const json &b   = j.at("job");
                p.has_job       = true;
                p.job.file      = b.at("file").get<std::string>();
                p.job.job_id    = b.value("job_id", "");
                p.job.usage     = usage_from(b.at("usage"));
                p.job.charged   = b.at("charged").get<double>();
                p.job.known     = b.value("known", true);
            }
            printers.emplace(j.at("serial").get<std::string>(), std::move(p));
        }
        m_rolls    = std::move(rolls);
        m_printers = std::move(printers);
        m_next_id  = std::max(next_id, root.value("next_id", 1));
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "FilamentTracker: " << file.string() << " cannot be read: " << ex.what();
        fs::path aside = file;
        aside += ".damaged";
        fs::rename(file, aside, ec);
    }
}

bool FilamentTracker::save()
{
    m_dirty = false;
    if (m_file.empty())
        return false;
    try {
        auto usage_to = [](const Usage &usage) {
            json j = json::array();
            for (const auto &[slot, g] : usage)
                j.push_back({ { "slot", slot }, { "g", g } });
            return j;
        };
        json root;
        root["version"]  = 1;
        root["next_id"]  = m_next_id;
        root["rolls"]    = json::array();
        root["printers"] = json::array();
        for (const auto &[id, r] : m_rolls)
            root["rolls"].push_back({ { "id", id }, { "name", r.name }, { "material", r.material }, { "color", r.color },
                                      { "remaining", r.remaining }, { "capacity", r.capacity } });
        for (const auto &[serial, p] : m_printers) {
            json j = { { "serial", serial }, { "name", p.name }, { "slots", json::array() }, { "files", json::array() } };
            for (const auto &[id, s] : p.slots)
                j["slots"].push_back({ { "id", id }, { "loaded", s.loaded }, { "roll", s.roll }, { "last_roll", s.last_roll },
                                       { "material", s.material }, { "color", s.color } });
            for (const SentFile &f : p.files)
                j["files"].push_back({ { "file", f.file }, { "usage", usage_to(f.usage) }, { "print_requested", f.print_requested } });
            if (p.has_job)
                j["job"] = { { "file", p.job.file }, { "job_id", p.job.job_id }, { "usage", usage_to(p.job.usage) },
                             { "charged", p.job.charged }, { "known", p.job.known } };
            root["printers"].push_back(std::move(j));
        }
        // Printers may report names that are not valid UTF-8, which must not stop the saving.
        const std::string text = root.dump(1, ' ', false, json::error_handler_t::replace);

        fs::path temp = m_file;
        temp += ".tmp";
        boost::nowide::ofstream out(temp.string());
        out << text;
        out.close();
        if (!out)
            throw std::runtime_error("writing failed");
        fs::rename(temp, m_file);
        return true;
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "FilamentTracker: saving failed: " << ex.what();
        return false;
    }
}

std::string FilamentTracker::normalize_file(const std::string &file)
{
    std::string name = file.substr(file.find_last_of("/\\") + 1);
    // ASCII only, the rest of UTF-8 passes unchanged.
    for (char &c : name)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    for (bool again = true; again;) {
        again = false;
        for (const char *ext : { ".3mf", ".gcode", ".gx", ".g" }) {
            const std::string e(ext);
            if (name.size() > e.size() && name.compare(name.size() - e.size(), e.size(), e) == 0) {
                name.resize(name.size() - e.size());
                again = true;
            }
        }
    }
    return name;
}

const FilamentRoll *FilamentTracker::find_roll(int id) const
{
    const auto it = m_rolls.find(id);
    return it == m_rolls.end() ? nullptr : &it->second;
}

bool FilamentTracker::locate(int roll, std::string &serial, int &slot) const
{
    for (const auto &[s, p] : m_printers)
        for (const auto &[id, sl] : p.slots)
            if (roll != 0 && sl.roll == roll) {
                serial = s;
                slot   = id;
                return true;
            }
    return false;
}

int FilamentTracker::add_roll(FilamentRoll roll)
{
    roll.id        = m_next_id++;
    roll.remaining = std::max(0., roll.remaining);
    roll.capacity  = std::max(roll.capacity, roll.remaining);
    m_rolls[roll.id] = roll;
    m_dirty = true;
    return roll.id;
}

bool FilamentTracker::update_roll(const FilamentRoll &roll)
{
    const auto it = m_rolls.find(roll.id);
    if (it == m_rolls.end())
        return false;
    it->second           = roll;
    it->second.remaining = std::max(0., roll.remaining);
    it->second.capacity  = std::max(roll.capacity, it->second.remaining);
    m_dirty              = true;
    return true;
}

void FilamentTracker::remove_roll(int id)
{
    m_rolls.erase(id);
    for (auto &[serial, p] : m_printers)
        for (auto &[slot_id, slot] : p.slots) {
            if (slot.roll == id)
                slot.roll = 0;
            if (slot.last_roll == id)
                slot.last_roll = 0;
        }
    m_dirty = true;
}

void FilamentTracker::assign(const std::string &serial, int slot, int roll)
{
    if (roll != 0) {
        if (m_rolls.count(roll) == 0)
            return;
        // A roll is in one place only.
        for (auto &[s, p] : m_printers)
            for (auto &[id, sl] : p.slots)
                if (sl.roll == roll)
                    sl.roll = 0;
    }
    Slot &target = m_printers[serial].slots[slot];
    if (target.roll != 0 && target.roll != roll)
        target.last_roll = target.roll;
    target.roll = roll;
    m_dirty     = true;
}

void FilamentTracker::set_file_usage(const std::string &serial, const std::string &file, const Usage &usage, bool print, std::time_t now)
{
    Printer          &p   = m_printers[serial];
    const std::string key = normalize_file(file);
    p.files.erase(std::remove_if(p.files.begin(), p.files.end(), [&key](const SentFile &f) { return f.file == key; }), p.files.end());
    if (print)
        // Only the latest request counts.
        for (SentFile &f : p.files)
            f.print_requested = 0;
    p.files.push_back({ key, usage, print ? now : 0 });
    if (p.files.size() > MAX_FILES)
        p.files.erase(p.files.begin());
    m_dirty = true;
}

std::vector<FilamentTracker::Shortage> FilamentTracker::shortages(const std::string &serial, const Usage &usage) const
{
    std::vector<Shortage> out;
    const auto            it = m_printers.find(serial);
    if (it == m_printers.end())
        return out;
    for (const auto &[slot, needed] : usage) {
        const auto s = it->second.slots.find(slot);
        if (s == it->second.slots.end())
            continue;
        const FilamentRoll *roll = find_roll(s->second.roll);
        if (roll != nullptr && roll->remaining < needed)
            out.push_back({ slot, needed, *roll });
    }
    return out;
}

// Deducts up to the given progress from the rolls that are in the slots right now, which also gets
// a roll right that was swapped in the middle of a print.
void FilamentTracker::charge(Printer &printer, double progress)
{
    progress = std::min(1., std::max(0., progress));
    Job &job = printer.job;
    if (!job.known || progress <= job.charged)
        return;
    const double share = progress - job.charged;
    for (const auto &[slot_id, grams] : job.usage) {
        const auto slot = printer.slots.find(slot_id);
        if (slot == printer.slots.end())
            continue;
        const auto roll = m_rolls.find(slot->second.roll);
        if (roll != m_rolls.end())
            roll->second.remaining = std::max(0., roll->second.remaining - share * grams);
    }
    job.charged = progress;
}

void FilamentTracker::finish_job(Printer &printer, bool completed)
{
    if (completed)
        charge(printer, 1.);
    printer.has_job = false;
    printer.job     = Job();
    m_dirty         = true;
}

void FilamentTracker::forget_if_empty(int id)
{
    const auto it = m_rolls.find(id);
    if (it != m_rolls.end() && it->second.name.empty() && it->second.remaining < WORTHLESS_G)
        remove_roll(id);
}

void FilamentTracker::unload(Slot &slot, bool empty)
{
    const int id   = slot.roll;
    slot.loaded    = false;
    slot.roll      = 0;
    slot.last_roll = empty ? 0 : id;
    m_dirty        = true;
    if (id == 0)
        return;
    if (empty)
        m_rolls[id].remaining = 0;
    forget_if_empty(id);
}

std::vector<FilamentEvent> FilamentTracker::update(const FilamentPrinterState &state, std::time_t now)
{
    std::vector<FilamentEvent> events;
    // An offline printer reports nothing meaningful.
    if (state.serial.empty() || state.status.empty() || state.status == "offline")
        return events;

    Printer   &p     = m_printers[state.serial];
    const bool first = m_seen.insert(state.serial).second;
    if (p.name != state.name) {
        p.name  = state.name;
        m_dirty = true;
    }
    auto emit = [&](FilamentEvent::Type type, int slot, const std::string &text) {
        events.push_back({ type, state.serial, state.name, slot, text });
    };

    // The print ------------------------------------------------------------------------------
    const std::string file = normalize_file(state.file);
    if (p.has_job) {
        Job       &job = p.job;
        const bool other_job = is_printing(state.status) &&
                               ((!job.job_id.empty() && !state.job_id.empty() && job.job_id != state.job_id) ||
                                (!file.empty() && !job.file.empty() && file != job.file) ||
                                // Same file started over.
                                (job.charged > 0.9 && state.progress < job.charged - 0.5));
        if (other_job) {
            // The end was missed. Watched prints that were far from finished must have been stopped.
            const bool completed = first || job.charged > 0.9;
            if (job.known && first)
                emit(FilamentEvent::Type::AssumedFinished, 0, job.file);
            finish_job(p, completed);
        } else if (is_printing(state.status)) {
            // Up to here the progress may be the one of the previous print.
            charge(p, state.progress);
            if (job.job_id.empty() && !state.job_id.empty())
                job.job_id = state.job_id;
        } else if (state.status == "completed") {
            if (!job.known)
                emit(FilamentEvent::Type::UnknownPrint, 0, job.file);
            finish_job(p, true);
        } else if (is_cancelling(state.status)) {
            if (state.progress < 1.)
                charge(p, state.progress);
            if (state.status == "cancel")
                finish_job(p, false);
        } else if (state.status == "ready") {
            if (!job.known)
                emit(FilamentEvent::Type::UnknownPrint, 0, job.file);
            else if (first)
                emit(FilamentEvent::Type::AssumedFinished, 0, job.file);
            finish_job(p, first || job.charged > 0.9);
        }
        // Anything else (heating, error, busy) may still go on.
    }
    if (!p.has_job && is_printing(state.status)) {
        auto sent = std::find_if(p.files.begin(), p.files.end(), [&file](const SentFile &f) { return !file.empty() && f.file == file; });
        if (sent == p.files.end())
            // The printer may have renamed it.
            sent = std::find_if(p.files.begin(), p.files.end(), [now](const SentFile &f) {
                return f.print_requested != 0 && now - f.print_requested < REQUEST_VALID_S;
            });
        p.has_job    = true;
        p.job        = Job();
        p.job.file   = file;
        p.job.job_id = state.job_id;
        p.job.known  = sent != p.files.end();
        if (p.job.known) {
            p.job.usage           = sent->usage;
            sent->print_requested = 0;
            // Right after the start some reports still carry the 100 % of the previous print.
            if (state.progress < 0.99)
                charge(p, state.progress);
        }
        m_dirty        = true;
        m_saved_charge = p.job.charged;
    }

    // The slots ------------------------------------------------------------------------------
    std::map<int, int> &pending   = m_pending[state.serial];
    bool                has_rolls = false;
    for (const FilamentPrinterState::Slot &now_slot : state.slots) {
        const auto it = p.slots.find(now_slot.id);
        if (it == p.slots.end()) {
            // Never seen before: do not ask about what has been in there all along.
            Slot s;
            s.loaded   = now_slot.loaded;
            s.material = now_slot.material;
            s.color    = now_slot.color;
            p.slots.emplace(now_slot.id, s);
            m_dirty = true;
            continue;
        }
        Slot &slot = it->second;
        if (slot.loaded != now_slot.loaded) {
            // Sensors flicker while filament is moving. Wait for a second report, unless the change
            // happened while nobody was watching.
            if (!first && ++pending[now_slot.id] < 2)
                continue;
            pending.erase(now_slot.id);
            if (now_slot.loaded) {
                slot.loaded = true;
                m_dirty     = true;
                emit(FilamentEvent::Type::RollLoaded, now_slot.id, "");
            } else {
                const FilamentRoll *roll  = find_roll(slot.roll);
                const bool          used  = p.has_job && (!p.job.known || p.job.usage.count(now_slot.id) != 0);
                const bool          empty = roll != nullptr &&
                                   ((used && roll->remaining <= std::max(EMPTY_TOLERANCE_G, EMPTY_TOLERANCE_SHARE * roll->capacity)) ||
                                    roll->remaining < WORTHLESS_G);
                if (empty)
                    emit(FilamentEvent::Type::RollEmpty, now_slot.id, roll->name);
                unload(slot, empty);
            }
        } else {
            pending.erase(now_slot.id);
            // Another material than last time: the roll was swapped while nobody was watching.
            if (first && slot.loaded && slot.roll != 0 &&
                (slot.material != now_slot.material || slot.color != now_slot.color)) {
                unload(slot, false);
                slot.loaded = true;
                emit(FilamentEvent::Type::RollLoaded, now_slot.id, "");
            }
        }
        if (slot.material != now_slot.material || slot.color != now_slot.color) {
            slot.material = now_slot.material;
            slot.color    = now_slot.color;
            m_dirty       = true;
        }
        has_rolls |= slot.roll != 0;
    }
    if (first && has_rolls && std::none_of(events.begin(), events.end(), [](const FilamentEvent &e) { return e.type == FilamentEvent::Type::RollLoaded; }))
        emit(FilamentEvent::Type::ConfirmRolls, 0, "");

    // Progress arrives every few seconds, the file does not need to be written that often.
    if (p.has_job && std::abs(p.job.charged - m_saved_charge) >= 0.01)
        m_dirty = true;
    if (m_dirty) {
        if (p.has_job)
            m_saved_charge = p.job.charged;
        save();
    }
    return events;
}

}} // namespace Slic3r::GUI
