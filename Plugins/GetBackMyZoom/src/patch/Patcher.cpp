#include "Patcher.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>

namespace Gbmz {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kIdleWait = std::chrono::milliseconds(200);
constexpr auto kOpenRetry = std::chrono::seconds(5);
constexpr auto kVerifyEvery = std::chrono::seconds(2);
constexpr size_t kRecentLines = 40;

bool Writable(PatchState s) {
    return s == PatchState::Off || s == PatchState::On || s == PatchState::Failed || s == PatchState::Reverted;
}

} // namespace

const char* PatchStateLabel(PatchState state) {
    switch (state) {
        case PatchState::Unknown:        return Key("patch_state_waiting");
        case PatchState::NotFound:       return Key("patch_state_not_found");
        case PatchState::Ambiguous:      return Key("patch_state_not_unique");
        case PatchState::AlreadyChanged: return Key("patch_state_already_changed");
        case PatchState::Invalid:        return Key("patch_state_unsafe");
        case PatchState::Off:            return Key("patch_state_off");
        case PatchState::On:             return Key("patch_state_active");
        case PatchState::Failed:         return Key("patch_state_failed");
        case PatchState::Reverted:       return Key("patch_state_undone_by_game");
    }
    return "?";
}

const char* SessionStateLabel(SessionState state) {
    switch (state) {
        case SessionState::Stopped:     return Key("session_stopped");
        case SessionState::NotAttached: return Key("session_no_game");
        case SessionState::Opening:     return Key("session_connecting");
        case SessionState::Scanning:    return Key("session_scanning");
        case SessionState::Ready:       return Key("session_ready");
        case SessionState::OpenFailed:  return Key("session_no_access");
        case SessionState::ScanFailed:  return Key("session_scan_failed");
        case SessionState::Crashed:     return Key("session_stopped_error");
    }
    return "?";
}

void Patcher::Start(const std::filesystem::path& journalFile) {
    if (m_thread.joinable()) return;
    m_journalFile = journalFile;
    m_stop.store(false);
    m_failed.store(false);
    m_rt = {};
    m_journal = {};
    m_leftBehind.clear();
    m_leftInGame = 0;
    m_scanned = false;
    m_nextOpen = {};
    m_lastOpenError.Clear();
    m_lastOpenErrorPid = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_dirty = true;
        m_rescan = false;
    }
    {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        m_status = {};
    }
    SetSession(SessionState::NotAttached, Key("message_waiting"));
    m_thread = std::thread(&Patcher::ThreadEntry, this);
}

void Patcher::Stop() {
    if (!m_thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop.store(true);
    }
    m_cv.notify_all();
    m_thread.join();   // the worker undoes its changes on the way out, whatever ended it
    m_leftInGame = m_journal.entries.size();
    for (const Journal& record : m_leftBehind) m_leftInGame += record.entries.size();
    SetSession(SessionState::Stopped,
               m_leftInGame == 0 ? LocText(Key("message_disabled"))
                                 : LocText(Key("message_disabled_left"), {{"count", std::to_string(m_leftInGame)}}));
}

void Patcher::Request(const PatcherRequest& request) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_request == request) return;
        m_request = request;
        m_dirty = true;
    }
    m_cv.notify_one();
}

void Patcher::Rescan() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_rescan = true;
        m_dirty = true;
    }
    m_cv.notify_one();
}

PatcherStatus Patcher::Status() const {
    std::lock_guard<std::mutex> lock(m_statusMutex);
    return m_status;
}

std::vector<std::string> Patcher::DrainLog() {
    std::lock_guard<std::mutex> lock(m_statusMutex);
    std::vector<std::string> out;
    out.swap(m_logOut);
    return out;
}

// The thread's body: SEH outside, C++ exceptions inside, and the changes are undone on
// every way out.

bool Patcher::SehRun(void (*fn)(Patcher*), Patcher* self) {
    __try {
        fn(self);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void Patcher::LoopEntry(Patcher* self) {
    try {
        self->Loop();
    } catch (const std::exception& e) {
        self->Log(std::string("Internal error: ") + e.what());
        self->m_failed.store(true);
    } catch (...) {
        self->Log("Internal error.");
        self->m_failed.store(true);
    }
}

void Patcher::FinishEntry(Patcher* self) {
    try {
        self->RestoreAll();
        self->UndoLeftBehind();
    } catch (...) {
    }
}

void Patcher::ThreadEntry(Patcher* self) {
    const bool clean = SehRun(&Patcher::LoopEntry, self) && !self->m_failed.load();
    SehRun(&Patcher::FinishEntry, self);
    self->m_proc.Close();
    if (!clean) {
        self->SetSession(SessionState::Crashed, Key("message_crashed"));
        self->Log("Patcher stopped after an internal error");
    }
}

void Patcher::Loop() {
    while (!m_stop.load()) {
        PatcherRequest req;
        bool rescan = false;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait_for(lock, kIdleWait, [&] { return m_stop.load() || m_dirty; });
            if (m_stop.load()) break;
            m_dirty = false;
            req = m_request;
            rescan = m_rescan;
            m_rescan = false;
        }
        Tick(req, rescan);
    }
}

void Patcher::Tick(const PatcherRequest& req, bool rescan) {
    const auto now = Clock::now();

    if (m_proc.IsOpen()) {
        if (!m_proc.IsAlive()) {
            Log("The game process exited; nothing to undo.");
            CloseSession(true);
        } else if (req.pid != m_proc.Pid() || req.imageBase != m_proc.Layout().base) {
            Log(req.pid ? "The game process changed; undoing changes in the old one."
                        : "The game was detached; undoing every change.");
            RestoreAll();
            CloseSession(false);
        }
    }

    if (!m_proc.IsOpen()) {
        if (req.pid == 0 || req.imageBase == 0) {
            if (m_session != SessionState::NotAttached) SetSession(SessionState::NotAttached, Key("message_waiting"));
            return;
        }
        if (now < m_nextOpen && !rescan) return;
        if (!OpenSession(req)) {
            m_nextOpen = now + kOpenRetry;
            return;
        }
        rescan = false;   // OpenSession scanned already
    } else if (rescan) {
        Log("Scanning again on request.");
        RestoreAll();
        Scan();
    }

    if (m_stop.load() || !m_scanned) return;
    Reconcile(req);
    if (now >= m_nextVerify) {
        Verify();
        m_nextVerify = now + kVerifyEvery;
    }
}

bool Patcher::OpenSession(const PatcherRequest& req) {
    SetSession(SessionState::Opening, Key("message_connecting"));
    LocText error;
    if (!m_proc.Open(req.pid, req.imageBase, error)) {
        SetSession(SessionState::OpenFailed, error);
        // Retried every few seconds: logged once per game process and text.
        if (req.pid != m_lastOpenErrorPid || error != m_lastOpenError) {
            Log(English(error));
            m_lastOpenError = error;
            m_lastOpenErrorPid = req.pid;
        }
        return false;
    }
    m_lastOpenError.Clear();
    m_lastOpenErrorPid = 0;
    const ImageLayout& L = m_proc.Layout();
    m_journal = {};
    m_journal.pid = m_proc.Pid();
    m_journal.imageBase = L.base;
    m_journal.timeDateStamp = L.timeDateStamp;
    m_journal.sizeOfImage = L.sizeOfImage;
    {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        m_status.pid = m_proc.Pid();
        m_status.imageStamp = L.timeDateStamp;
    }
    Log("Connected to the game (process " + std::to_string(m_proc.Pid()) + ").");
    RecoverFromJournal();
    Scan();
    return true;
}

void Patcher::CloseSession(bool processGone) {
    if (processGone) Journal::Remove(m_journalFile);
    else if (!m_journal.entries.empty()) m_leftBehind.push_back(std::move(m_journal));   // the file keeps it too
    m_proc.Close();
    m_scanned = false;
    m_rt = {};
    m_journal = {};
    m_nextOpen = {};
    {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        m_status.pid = 0;
        m_status.imageStamp = 0;
    }
    SetSession(SessionState::NotAttached, Key("message_waiting"));
}

// Undoes the changes of sessions that could not: the record on disk and those this
// worker left behind.
void Patcher::RecoverFromJournal() {
    std::vector<Journal> records;
    records.swap(m_leftBehind);
    const auto known = [&](const Journal& j) {
        return std::any_of(records.begin(), records.end(), [&](const Journal& r) {
            return r.SameProcess(j.pid, j.imageBase, j.timeDateStamp, j.sizeOfImage);
        });
    };
    if (auto old = Journal::Load(m_journalFile); old && !known(*old)) records.push_back(std::move(*old));
    if (records.empty()) return;
    const ImageLayout& L = m_proc.Layout();
    for (Journal& record : records) {
        if (record.SameProcess(m_proc.Pid(), L.base, L.timeDateStamp, L.sizeOfImage)) {
            m_journal.entries = record.entries;   // ours to undo from here on, whatever happens below
            const std::vector<Leftover> left = UndoRecord(m_proc, record);
            m_journal.entries.clear();
            for (const Leftover& l : left) {
                m_journal.entries.push_back(l.entry);
                Adopt(l);
            }
            continue;
        }
        record = UndoElsewhere(std::move(record));
        if (!record.entries.empty()) m_leftBehind.push_back(std::move(record));
    }
    SaveJournal();   // the file holds one process, this one; it goes when nothing is left here
}

// The record of a game process this session is not connected to. It may still run
// with our changes in it (a second client, a detached game), so they are undone
// there; a process that is gone, or whose number another program has by now, needs
// nothing. Returns the record with what is still changed.
Journal Patcher::UndoElsewhere(Journal record) {
    std::vector<Leftover> left;
    GameProcess game;
    LocText error;
    if (game.Open(record.pid, static_cast<uintptr_t>(record.imageBase), error)) {
        const ImageLayout& L = game.Layout();
        if (record.SameProcess(game.Pid(), L.base, L.timeDateStamp, L.sizeOfImage)) {
            Log("Game process " + std::to_string(record.pid) + " still runs with changes of this plugin.");
            left = UndoRecord(game, record);
            if (!left.empty())
                Log(std::to_string(left.size()) + " change(s) stay in game process " + std::to_string(record.pid) +
                    " until it is restarted.");
        }
    }
    record.entries.clear();
    for (Leftover& l : left) record.entries.push_back(std::move(l.entry));
    return record;
}

// The last occasion for what closed sessions left behind. The file keeps what is
// still changed then, unless it holds this session's own record.
void Patcher::UndoLeftBehind() {
    if (m_leftBehind.empty()) return;
    std::vector<Journal> records;
    records.swap(m_leftBehind);
    for (Journal& record : records) {
        record = UndoElsewhere(std::move(record));
        if (!record.entries.empty()) m_leftBehind.push_back(std::move(record));
    }
    if (!m_journal.entries.empty()) return;
    if (m_leftBehind.empty()) Journal::Remove(m_journalFile);
    else m_leftBehind.back().Save(m_journalFile);
}

// Puts the original bytes of `record` back in `proc`; returns what is still changed.
std::vector<Patcher::Leftover> Patcher::UndoRecord(const GameProcess& proc, const Journal& record) {
    std::vector<Leftover> left;
    const ImageLayout& L = proc.Layout();
    for (JournalEntry e : record.entries) {
        const uintptr_t addr = L.base + e.rva;
        LocText error = Key("detail_memory_unreadable");
        std::vector<uint8_t> current(e.original.size());
        if (proc.Read(addr, current.data(), current.size())) {
            if (current == e.original) continue;
            if (!e.patched.empty() && current != e.patched) {
                Log("Left " + e.id + " alone: the bytes are not the ones this plugin wrote.");
                left.push_back({std::move(e), Key("detail_changed_by_other")});
                continue;
            }
            const ImageSection* sec = L.SectionOf(addr, current.size());
            std::vector<uint8_t> found;
            const WriteOutcome outcome =
                proc.Replace(addr, current, e.original, sec && sec->Executable(), found, error);
            if (outcome == WriteOutcome::Done) {
                Log("Undid " + e.id + " left over from an earlier session.");
                continue;
            }
            if (outcome == WriteOutcome::Partly && !e.patched.empty()) e.patched = found;
        }
        Log("Could not undo " + e.id + " from an earlier session: " + English(error));
        left.push_back({std::move(e), std::move(error)});
    }
    return left;
}

// Takes a change of an earlier session over as this session's own: its original
// bytes are known, so the feature's box, a new scan and Stop can still undo it.
void Patcher::Adopt(const Leftover& left) {
    for (size_t i = 0; i < kPatchCount; ++i) {
        Runtime& rt = m_rt[i];
        if (left.entry.id != Definitions()[i].id || rt.active) continue;
        rt.active = true;
        rt.target = m_proc.Layout().base + left.entry.rva;
        rt.original = left.entry.original;
        rt.written = left.entry.patched;
        if (Definitions()[i].kind == PatchKind::Value && rt.original.size() == sizeof(rt.gameValue))
            std::memcpy(&rt.gameValue, rt.original.data(), sizeof(rt.gameValue));
        rt.state = PatchState::Failed;
        rt.latched = true;
        rt.detail = left.why;
        return;
    }
}

void Patcher::Scan() {
    m_scanned = false;
    for (auto& rt : m_rt) {
        // A change that could not be undone keeps what it knows: the scan would take
        // the changed bytes for the game's own, and the original would be lost.
        if (rt.active) continue;
        const bool want = rt.lastWant;
        rt = {};
        rt.lastWant = want;
    }
    SetSession(SessionState::Scanning, Key("message_reading"));
    std::vector<ScanRegion> regions;
    if (!m_proc.ReadExecutableSections(regions, m_stop)) {
        if (m_stop.load()) return;
        SetSession(SessionState::ScanFailed, Key("message_read_failed"));
        Log("Scan failed: no readable code.");
        return;
    }
    for (size_t i = 0; i < kPatchCount && !m_stop.load(); ++i)
        if (!m_rt[i].active) ScanOne(i, regions);
    m_scanned = true;
    m_nextVerify = Clock::now() + kVerifyEvery;

    int found = 0;
    for (const auto& rt : m_rt) found += rt.active || rt.state == PatchState::Off ? 1 : 0;
    SetSession(SessionState::Ready, found == static_cast<int>(kPatchCount) ? Key("message_all_found")
                                                                           : Key("message_some_missing"));
    Log("Scan done: " + std::to_string(found) + " of " + std::to_string(kPatchCount) + " features found.");
}

void Patcher::ScanOne(size_t i, const std::vector<ScanRegion>& regions) {
    const PatchDef& def = Definitions()[i];
    Runtime& rt = m_rt[i];
    const auto pattern = Pattern::Parse(def.pattern);
    const char* invalid = ValidateDefinition(def);
    if (!pattern || invalid[0] != '\0') {
        rt.state = PatchState::Invalid;
        // The reason stays English: only a broken definition shows it, and the tests check
        // every one.
        rt.detail = LocText(Key("detail_definition_invalid"), {{"reason", invalid}});
        return;
    }
    const MatchResult m = FindMatches(*pattern, regions, 2);
    rt.matches = m.count;
    if (m.count == 0) {
        const auto patched = PatchedPattern(def);
        if (patched && FindMatches(*patched, regions, 2).count == 1) {
            rt.state = PatchState::AlreadyChanged;
            rt.detail = Key("detail_already_changed");
        } else {
            rt.state = PatchState::NotFound;
            rt.detail = Key("detail_not_found");
        }
        Log(std::string(def.id) + ": " + English(PatchStateLabel(rt.state)));
        return;
    }
    if (m.count > 1) {
        rt.state = PatchState::Ambiguous;
        rt.detail = Key("detail_not_unique");
        Log(std::string(def.id) + ": pattern is not unique; left alone.");
        return;
    }

    const ScanRegion& region = regions[m.region];
    const ImageLayout& L = m_proc.Layout();
    const size_t at = m.offset + static_cast<size_t>(def.targetOffset);

    if (def.kind == PatchKind::Code) {
        const size_t n = def.patch.size();
        const uintptr_t target = m.address + static_cast<uintptr_t>(def.targetOffset);
        const ImageSection* sec = L.SectionOf(target, n);
        if (!region.RangeReadable(at, n) || !sec || !sec->Executable()) {
            rt.state = PatchState::Invalid;
            rt.detail = Key("detail_safety_check");
            return;
        }
        rt.target = target;
        rt.original.assign(region.data.begin() + static_cast<ptrdiff_t>(at),
                           region.data.begin() + static_cast<ptrdiff_t>(at + n));
        rt.state = PatchState::Off;
        return;
    }

    // Value: `target` is the constant the instruction reads, not the instruction.
    const size_t dispAt = at + static_cast<size_t>(def.ripDispOffset);
    if (!region.RangeReadable(dispAt, 4)) {
        rt.state = PatchState::Invalid;
        rt.detail = Key("detail_instruction_unreadable");
        return;
    }
    int32_t disp = 0;
    std::memcpy(&disp, region.data.data() + dispAt, 4);
    const uintptr_t instr = m.address + static_cast<uintptr_t>(def.targetOffset);
    const uintptr_t constant = ResolveRipTarget(instr, def.ripInstrLen, disp);
    const ImageSection* sec = L.SectionOf(constant, 4);
    float value = 0.f;
    std::vector<uint8_t> bytes(4);
    if ((constant & 3) != 0 || !sec || sec->Executable() || !sec->Readable() ||
        !m_proc.Read(constant, bytes.data(), 4)) {
        rt.state = PatchState::Invalid;
        rt.detail = Key("detail_constant_misplaced");
        return;
    }
    std::memcpy(&value, bytes.data(), 4);
    if (!std::isfinite(value) || std::fabs(value) > 1e9f) {
        rt.state = PatchState::Invalid;
        rt.detail = Key("detail_constant_not_sensible");
        return;
    }
    rt.target = constant;
    rt.original = std::move(bytes);
    rt.gameValue = value;
    rt.state = PatchState::Off;
}

void Patcher::Reconcile(const PatcherRequest& req) {
    bool changed = false;
    for (size_t i = 0; i < kPatchCount; ++i) {
        Runtime& rt = m_rt[i];
        const PatchDef& def = Definitions()[i];
        const bool want = req.want[i];
        if (want != rt.lastWant) {
            rt.lastWant = want;
            rt.latched = false;
            if (rt.state == PatchState::Failed || rt.state == PatchState::Reverted) {
                rt.state = rt.active ? PatchState::On : PatchState::Off;
                rt.detail.Clear();
                changed = true;
            }
        }
        if (!Writable(rt.state) || rt.latched) continue;

        if (def.kind == PatchKind::Code) {
            if (want && !rt.active) {
                Apply(i, def.patch);
                changed = true;
            } else if (!want && rt.active) {
                Undo(i, false);
                changed = true;
            }
        } else {
            const float v = std::clamp(req.lightValue, def.valueMin, def.valueMax);
            if (want && (!rt.active || v != rt.applied)) {
                std::vector<uint8_t> bytes(4);
                std::memcpy(bytes.data(), &v, 4);
                if (Apply(i, bytes)) rt.applied = v;
                changed = true;
            } else if (!want && rt.active) {
                Undo(i, false);
                changed = true;
            }
        }
    }
    if (changed) Publish();
}

bool Patcher::Apply(size_t i, const std::vector<uint8_t>& bytes) {
    Runtime& rt = m_rt[i];
    const PatchDef& def = Definitions()[i];
    std::vector<uint8_t> current(rt.original.size());
    if (bytes.size() != rt.original.size() || !m_proc.Read(rt.target, current.data(), current.size())) {
        Fail(i, Key("detail_memory_unreadable"));
        return false;
    }
    if (rt.active ? !rt.Ours(current) : current != rt.original) {
        Fail(i, Key("detail_changed_since_scan"));
        return false;
    }
    if (!rt.active) {
        JournalPut(i, def.kind == PatchKind::Code ? bytes : std::vector<uint8_t>{});
        if (!SaveJournal()) {
            JournalDrop(i);
            Fail(i, Key("detail_journal_unsaved"));
            return false;
        }
    }
    LocText error;
    std::vector<uint8_t> found;
    const WriteOutcome outcome =
        m_proc.Replace(rt.target, current, bytes, def.kind == PatchKind::Code, found, error);
    if (outcome != WriteOutcome::Done) {
        // Our bytes are, or may be, in the game: the change stays ours to undo.
        if (outcome == WriteOutcome::Partly) {
            KeepWritten(i, found);
        } else if (outcome == WriteOutcome::Unknown) {
            KeepWritten(i, def.kind == PatchKind::Code ? bytes : std::vector<uint8_t>{});
        } else if (!rt.active) {
            JournalDrop(i);
            SaveJournal();
        }
        Fail(i, error);
        return false;
    }
    const bool first = !rt.active;
    rt.active = true;
    rt.written = bytes;
    rt.state = PatchState::On;
    rt.detail.Clear();
    if (first) Log(std::string(def.id) + " switched on.");
    return true;
}

bool Patcher::Undo(size_t i, bool force) {
    Runtime& rt = m_rt[i];
    const PatchDef& def = Definitions()[i];
    if (!rt.active) return true;
    if (rt.latched && !force) return false;
    std::vector<uint8_t> current(rt.original.size());
    if (!m_proc.Read(rt.target, current.data(), current.size())) {
        Fail(i, Key("detail_memory_unreadable"));
        return false;
    }
    if (current != rt.original) {
        if (!rt.Ours(current)) {
            Fail(i, Key("detail_changed_by_other"));
            return false;
        }
        LocText error;
        std::vector<uint8_t> found;
        const WriteOutcome outcome =
            m_proc.Replace(rt.target, current, rt.original, def.kind == PatchKind::Code, found, error);
        if (outcome != WriteOutcome::Done) {
            if (outcome == WriteOutcome::Partly) KeepWritten(i, found);   // the next try knows them for ours
            Fail(i, error);
            return false;
        }
    }
    rt.active = false;
    rt.written.clear();
    rt.applied = 0.f;
    if (rt.state == PatchState::On) rt.state = PatchState::Off;
    JournalDrop(i);
    SaveJournal();
    Log(std::string(def.id) + " switched off.");
    return true;
}

void Patcher::Verify() {
    bool changed = false;
    for (size_t i = 0; i < kPatchCount; ++i) {
        Runtime& rt = m_rt[i];
        if (!rt.active || rt.latched) continue;
        std::vector<uint8_t> current(rt.original.size());
        if (!m_proc.Read(rt.target, current.data(), current.size()) || current == rt.written) continue;
        if (current == rt.original) {
            rt.active = false;
            rt.written.clear();
            rt.state = PatchState::Reverted;
            rt.latched = true;   // never fight the game over it
            rt.detail = Key("detail_undone_by_game");
            JournalDrop(i);
            SaveJournal();
            Log(std::string(Definitions()[i].id) + " was undone by the game.");
        } else if (!rt.Ours(current)) {
            Fail(i, Key("detail_changed_by_other"));
        } else {
            continue;
        }
        changed = true;
    }
    if (changed) Publish();
}

void Patcher::RestoreAll() {
    if (!m_proc.IsOpen()) return;
    if (m_proc.IsAlive()) {
        for (size_t i = 0; i < kPatchCount; ++i)
            if (m_rt[i].active) Undo(i, true);
    }
    // A game that has exited, also just now, needs nothing undone.
    if (!m_proc.IsAlive()) m_journal.entries.clear();
    if (m_journal.entries.empty()) Journal::Remove(m_journalFile);
    Publish();
}

void Patcher::Fail(size_t i, LocText why) {
    Runtime& rt = m_rt[i];
    rt.state = PatchState::Failed;
    rt.latched = true;
    rt.detail = std::move(why);
    Log(std::string(Definitions()[i].id) + ": " + English(rt.detail));
}

bool Patcher::SaveJournal() { return m_journal.Save(m_journalFile); }

// A write or an undo left these bytes of ours in the game: remembered here and in the
// record, so a later undo does not take them for somebody else's.
void Patcher::KeepWritten(size_t i, const std::vector<uint8_t>& bytes) {
    Runtime& rt = m_rt[i];
    rt.active = true;
    rt.written = bytes;
    JournalPut(i, Definitions()[i].kind == PatchKind::Code ? bytes : std::vector<uint8_t>{});
    SaveJournal();
}

void Patcher::JournalPut(size_t i, const std::vector<uint8_t>& patched) {
    JournalDrop(i);
    JournalEntry e;
    e.id = Definitions()[i].id;
    e.rva = static_cast<uint32_t>(m_rt[i].target - m_proc.Layout().base);
    e.original = m_rt[i].original;
    e.patched = patched;
    m_journal.entries.push_back(std::move(e));
}

void Patcher::JournalDrop(size_t i) {
    const std::string id = Definitions()[i].id;
    auto& v = m_journal.entries;
    v.erase(std::remove_if(v.begin(), v.end(), [&](const JournalEntry& e) { return e.id == id; }), v.end());
}

void Patcher::SetSession(SessionState state, LocText message) {
    m_session = state;
    m_sessionMessage = std::move(message);
    Publish();
}

void Patcher::Publish() {
    {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        m_status.session = m_session;
        m_status.message = m_sessionMessage;
        const uintptr_t base = m_proc.IsOpen() ? m_proc.Layout().base : 0;
        for (size_t i = 0; i < kPatchCount; ++i) {
            const Runtime& rt = m_rt[i];
            PatchStatus& s = m_status.patches[i];
            s.state = rt.state;
            s.matches = rt.matches;
            s.rva = (rt.target && base && rt.target >= base) ? static_cast<uint32_t>(rt.target - base) : 0;
            s.originalHex = rt.original.empty() ? std::string() : ToHex(rt.original.data(), rt.original.size());
            s.hasGameValue = Definitions()[i].kind == PatchKind::Value && rt.original.size() == 4;
            s.gameValue = rt.gameValue;
            s.detail = rt.detail;
        }
    }
    m_revision.fetch_add(1, std::memory_order_release);
}

void Patcher::Log(std::string line) {
    {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        m_status.recent.push_back(line);
        while (m_status.recent.size() > kRecentLines) m_status.recent.pop_front();
        m_logOut.push_back("[GetBackMyZoom] " + line);
        if (m_logOut.size() > 200) m_logOut.erase(m_logOut.begin());
    }
    m_revision.fetch_add(1, std::memory_order_release);
}

} // namespace Gbmz
