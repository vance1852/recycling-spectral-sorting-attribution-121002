// sort_settle.cpp
//
// Re-runnable settlement assistant for the dual-lane spectral sorting bench.
//
// Inputs (all inert local lab fixtures; the tool never controls hardware):
//   - one or more bench lot recordings in the lab LOT/CALIB/CONVEYOR/TRIGGER format
//   - calibration_profiles.csv, board_windows.csv, archive.csv, next_lots.csv,
//     reacquire.csv (reference/configuration tables)
//   - detector.csv, batch_inventory.csv, external_receipts.csv (reconciliation)
//
// The tool only reads files given on the command line; it never changes them.
// Every exposure it admits is traced back to the exact source row that proves
// its timing, calibration window, role assignment and ledger entry.
//
// Evidence model
// --------------
// The bench recordings cover the runs at shift cycles 0..11. The combination
// tables (detector / inventory / receipts) continue the same shift timeline
// through cycles 12..21, where the next sorting requests sit. Each lane/cycle
// pair that any table can speak about therefore becomes an exposure record:
//   - BENCH   evidence: a real TRIGGER exists, with timing and calibrated mass
//   - TABLE   evidence: no trigger, but reconciliation windows cover the cycle
// A single read port can never extend the other lane's expired gear, so every
// calibration/role/receipt join is lane-local.
//
// Standard C++17, no third-party dependencies. Deterministic output.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

// --------------------------------------------------------------------------
// Utilities
// --------------------------------------------------------------------------

std::vector<std::string> splitCsvLine(const std::string& line) {
    std::vector<std::string> out;
    std::string value;
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (c == '"') {
            if (quoted && i + 1 < line.size() && line[i + 1] == '"') {
                value.push_back('"');
                ++i;
            } else {
                quoted = !quoted;
            }
        } else if (c == ',' && !quoted) {
            out.push_back(value);
            value.clear();
        } else if (c != '\r') {
            value.push_back(c);
        }
    }
    if (quoted) throw std::runtime_error("unfinished CSV field");
    out.push_back(value);
    return out;
}

struct CsvTable {
    std::string path;
    std::vector<std::string> header;
    std::vector<std::vector<std::string>> rows;
    std::vector<std::size_t> lineNo;
};

CsvTable readCsv(const std::string& path) {
    CsvTable t;
    t.path = path;
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open CSV: " + path);
    std::string line;
    if (!std::getline(in, line)) throw std::runtime_error("empty CSV: " + path);
    t.header = splitCsvLine(line);
    std::size_t no = 1;
    while (std::getline(in, line)) {
        ++no;
        if (line.empty() || line == "\r") continue;
        auto row = splitCsvLine(line);
        if (row.size() != t.header.size()) {
            std::ostringstream os;
            os << path << ':' << no << ": row width " << row.size()
               << " differs from header width " << t.header.size();
            throw std::runtime_error(os.str());
        }
        t.rows.push_back(std::move(row));
        t.lineNo.push_back(no);
    }
    if (t.rows.empty()) throw std::runtime_error("CSV contains no data rows: " + path);
    return t;
}

int toInt(const std::string& s, const char* what) {
    if (s.empty()) throw std::runtime_error(std::string("empty integer for ") + what);
    std::size_t used = 0;
    int v;
    try { v = std::stoi(s, &used); }
    catch (const std::exception&) {
        throw std::runtime_error(std::string("bad integer '") + s + "' for " + what);
    }
    if (used != s.size())
        throw std::runtime_error(std::string("bad integer '") + s + "' for " + what);
    return v;
}

long long toLL(const std::string& s, const char* what) {
    if (s.empty()) throw std::runtime_error(std::string("empty integer for ") + what);
    std::size_t used = 0;
    long long v;
    try { v = std::stoll(s, &used); }
    catch (const std::exception&) {
        throw std::runtime_error(std::string("bad integer '") + s + "' for " + what);
    }
    if (used != s.size())
        throw std::runtime_error(std::string("bad integer '") + s + "' for " + what);
    return v;
}

double toDouble(const std::string& s, const char* what) {
    if (s.empty()) throw std::runtime_error(std::string("empty number for ") + what);
    std::size_t used = 0;
    double v;
    try { v = std::stod(s, &used); }
    catch (const std::exception&) {
        throw std::runtime_error(std::string("bad number '") + s + "' for " + what);
    }
    if (used != s.size())
        throw std::runtime_error(std::string("bad number '") + s + "' for " + what);
    return v;
}

uint64_t fnv1a64(const std::string& bytes) {
    uint64_t h = 1469598103934665603ULL;
    for (char raw : bytes) {
        h ^= static_cast<unsigned char>(raw);
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t hashFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open for hashing: " + path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return fnv1a64(ss.str());
}

std::string hexHash(uint64_t h) {
    std::ostringstream os;
    os << std::hex << std::setw(16) << std::setfill('0') << h;
    return os.str();
}

// --------------------------------------------------------------------------
// Configuration tables
// --------------------------------------------------------------------------

struct Profile {
    std::string recordType;
    int id = 0, lane = 0, gainMilli = 0, offsetMg = 0;
    double energyKj = 0, cycleOverheadMs = 0, residualContaminationPct = 0;
    std::string notes, source, notesId; // notesId: string key for non-PROFILE rows
};

struct BoardWindow {
    int lane = 0, profile = 0, from = 0, until = 0;
    std::string board, band;
    bool allowPartial = false;
    std::string source;
};

struct ArchiveLog {
    std::string log;
    int holdUntil = 0, settledLane = 0, refStart = 0, refEnd = 0;
    long long initialMassMg = 0;
    std::string source;
};

struct NextLot {
    std::string lot;
    int windowStart = 0, windowEnd = 0;
    long long minValidSampleMg = 0;
    double capMixedFraction = 0, maxWh = 0;
    bool acceptSingleLane = false;
    std::string source;
};

struct ReacquireMode {
    std::string mode;
    int lane0Delay = 0, lane1Delay = 0, boardInstallCycles = 0;
    double wattHours = 0;
    int laneExposures = 0;
    bool changesExistingReference = false;
    std::string source;
};

struct DetectorWindow {
    int lane = 0, first = 0, last = 0;
    double mgMin = 0, mgMax = 0;
    int bandLowNm = 0, bandHighNm = 0;
    std::string source;
};

struct InventorySlot {
    std::string slot, source, board, lotRestriction;
    int enabledFrom = 0, enabledUntil = 0;
    double minMg = 0, maxMg = 0;
    std::string sourceRef;
};

struct Receipt {
    int channel = 0, earliestFrame = 0, latestFrame = 0;
    std::string creditKey, assignment;
    double massLow = 0, massHigh = 0;
    std::string source;
};

// --------------------------------------------------------------------------
// Bench lot recording
// --------------------------------------------------------------------------

struct BenchCalib {
    int lane = 0, profileId = 0, gainMilli = 0, offsetMg = 0;
    std::size_t lineNo = 0;
};

struct Trigger {
    int seq = 0, lane = 0, adc = 0, widthUs = 0, cycle = 0;
    std::size_t lineNo = 0;
};

struct LotFile {
    std::string path, lotId;
    std::map<int, BenchCalib> calib;
    int conveyorCounts = 0, exposureDelayUs = 0;
    bool hasConveyor = false;
    std::vector<Trigger> triggers;
    std::vector<std::string> warnings;
};

LotFile parseLot(const std::string& path) {
    LotFile lot;
    lot.path = path;
    lot.lotId = "unknown";
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open lot file: " + path);
    std::string line;
    std::size_t no = 0;
    while (std::getline(in, line)) {
        ++no;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::istringstream ss(line);
        std::string tag;
        if (!(ss >> tag)) continue;
        if (tag == "LOT") {
            std::string id;
            if (ss >> id) lot.lotId = id;
        } else if (tag == "CALIB") {
            int lane, profile, gain, offset;
            if (!(ss >> lane >> profile >> gain >> offset)) {
                lot.warnings.push_back("line " + std::to_string(no) +
                                       ": malformed CALIB ignored (bench tolerates)");
                continue;
            }
            if (!lot.calib.count(lane))
                lot.calib[lane] = BenchCalib{lane, profile, gain, offset, no};
            else
                lot.warnings.push_back("line " + std::to_string(no) +
                                       ": repeated CALIB for lane " +
                                       std::to_string(lane) + " ignored; first kept");
        } else if (tag == "CONVEYOR") {
            int counts, delay;
            if (ss >> counts >> delay) {
                lot.conveyorCounts = counts;
                lot.exposureDelayUs = delay;
                lot.hasConveyor = true;
            } else {
                lot.warnings.push_back("line " + std::to_string(no) +
                                       ": malformed CONVEYOR ignored");
            }
        } else if (tag == "TRIGGER") {
            int seq, lane, adc, width;
            if (!(ss >> seq >> lane >> adc >> width)) {
                lot.warnings.push_back("line " + std::to_string(no) +
                                       ": malformed TRIGGER kept flagged; bench would exit 2");
                continue;
            }
            int cycle = (seq < 0 || lane < 0 || lane > 1) ? -1
                        : (lane == 0 ? seq / 2 : (seq - 1) / 2);
            lot.triggers.push_back(Trigger{seq, lane, adc, width, cycle, no});
        } else {
            lot.warnings.push_back("line " + std::to_string(no) +
                                   ": unknown directive '" + tag + "' ignored (bench tolerates)");
        }
    }
    std::sort(lot.triggers.begin(), lot.triggers.end(),
              [](const Trigger& a, const Trigger& b) { return a.seq < b.seq; });
    return lot;
}

std::string benchTriggerError(const LotFile& lot) {
    for (const Trigger& t : lot.triggers)
        if (t.seq < 0 || t.lane < 0 || t.lane > 1 || t.adc < 0 ||
            t.widthUs < 0 || t.cycle < 0)
            return "invalid lab trigger at line " + std::to_string(t.lineNo);
    std::set<int> seen;
    for (const Trigger& t : lot.triggers) {
        if (seen.count(t.seq))
            return "invalid lab trigger: duplicate seq " + std::to_string(t.seq);
        seen.insert(t.seq);
    }
    int expect = 0;
    for (int s : seen) {
        if (s != expect)
            return "invalid lab trigger: gap before seq " + std::to_string(s);
        ++expect;
    }
    return "";
}

// --------------------------------------------------------------------------
// Derived evidence
// --------------------------------------------------------------------------

enum class Timing { UNKNOWN, FULL, PARTIAL, MISSING };
enum class Cover { NONE, PARTIAL, FULL };
enum class Origin { BENCH, TABLE };

const char* timingName(Timing t) {
    switch (t) {
        case Timing::FULL: return "FULL";
        case Timing::PARTIAL: return "PARTIAL";
        case Timing::MISSING: return "MISSING";
        default: return "UNKNOWN";
    }
}
const char* coverName(Cover c) {
    switch (c) {
        case Cover::FULL: return "FULL";
        case Cover::PARTIAL: return "PARTIAL";
        default: return "NONE";
    }
}

struct CalibHit { const BoardWindow* w; Cover cover; };
struct Interval { double lo = 0, hi = 0; };

struct Exposure {
    int lane = 0, cycle = 0;
    Origin origin = Origin::TABLE;
    int runId = -1;                       // bench run index; -1 for table timeline
    const Trigger* trig = nullptr;       // bench only
    const LotFile* lot = nullptr;        // bench only
    Timing timing = Timing::UNKNOWN;
    std::vector<CalibHit> calibHits;
    std::vector<const DetectorWindow*> detectorHits;
    const ArchiveLog* archiveLock = nullptr;
    std::vector<const InventorySlot*> roleHits;
    std::vector<const Receipt*> receiptHits;

    double calibratedMg = 0;             // bench: adc through run CALIB
    double scaledMg = 0;                 // bench: time-scaled if PARTIAL
    Interval massEnv;                    // table sample-role envelope (mg)
    bool hasMassEnv = false;
    Interval rereadEnv;                  // table reread-role envelope (mg)
    bool hasRereadEnv = false;

    bool roleSample = false, roleReread = false, roleReference = false;
    bool settleable = false;             // bench-run settlement rule
    bool strong = false;                 // fully proven sample evidence
    bool weak = false;                   // still-explainable partial evidence
    std::vector<std::string> blockReasons;
};

class Engine {
public:
    void loadProfiles(const std::string& p) {
        CsvTable t = readCsv(p);
        auto col = [&](const std::string& n) -> std::size_t {
            auto it = std::find(t.header.begin(), t.header.end(), n);
            if (it == t.header.end())
                throw std::runtime_error(p + ": missing column " + n);
            return static_cast<std::size_t>(it - t.header.begin());
        };
        std::size_t cType = col("record_type"), cId = col("id"), cLane = col("lane_id"),
            cGain = col("gain_milli"), cOff = col("offset_mg"),
            cEnergy = col("energy_kj"), cOv = col("cycle_overhead_ms"),
            cCont = col("residual_contamination_pct"), cNotes = col("notes");
        for (std::size_t i = 0; i < t.rows.size(); ++i) {
            const auto& r = t.rows[i];
            Profile pr;
            pr.recordType = r[cType];
            // PROFILE rows carry a numeric gear id; DISPOSITION / NEXT_BATCH_SLA
            // rows carry a string key in the same column - keep it verbatim.
            if (pr.recordType == "PROFILE")
                pr.id = toInt(r[cId], "id");
            else
                pr.notesId = r[cId];
            pr.lane = toInt(r[cLane], "lane_id");
            pr.gainMilli = toInt(r[cGain], "gain_milli");
            pr.offsetMg = toInt(r[cOff], "offset_mg");
            pr.energyKj = toDouble(r[cEnergy], "energy_kj");
            pr.cycleOverheadMs = toDouble(r[cOv], "cycle_overhead_ms");
            pr.residualContaminationPct = toDouble(r[cCont], "residual_contamination_pct");
            pr.notes = r[cNotes];
            pr.source = t.path + ":" + std::to_string(t.lineNo[i]);
            profiles_.push_back(std::move(pr));
        }
        sources_[p] = hashFile(p);
    }

    void loadBoardWindows(const std::string& p) {
        CsvTable t = readCsv(p);
        for (std::size_t i = 0; i < t.rows.size(); ++i) {
            const auto& r = t.rows[i];
            BoardWindow w;
            w.lane = toInt(r[0], "lane");
            w.profile = toInt(r[1], "profile");
            w.board = r[2];
            w.from = toInt(r[3], "counts_from");
            w.until = toInt(r[4], "counts_until");
            w.band = r[5];
            w.allowPartial = toInt(r[6], "allow_partial") != 0;
            w.source = t.path + ":" + std::to_string(t.lineNo[i]);
            boards_.push_back(std::move(w));
        }
        sources_[p] = hashFile(p);
    }

    void loadArchive(const std::string& p) {
        CsvTable t = readCsv(p);
        for (std::size_t i = 0; i < t.rows.size(); ++i) {
            const auto& r = t.rows[i];
            ArchiveLog a;
            a.log = r[0];
            a.holdUntil = toInt(r[1], "hold_until");
            a.settledLane = toInt(r[2], "settled_lane");
            a.refStart = toInt(r[3], "reference_start");
            a.refEnd = toInt(r[4], "reference_end");
            a.initialMassMg = toLL(r[5], "initial_mass_mg");
            a.source = t.path + ":" + std::to_string(t.lineNo[i]);
            archive_.push_back(std::move(a));
        }
        sources_[p] = hashFile(p);
    }

    void loadNextLots(const std::string& p) {
        CsvTable t = readCsv(p);
        for (std::size_t i = 0; i < t.rows.size(); ++i) {
            const auto& r = t.rows[i];
            NextLot n;
            n.lot = r[0];
            n.windowStart = toInt(r[1], "window_start");
            n.windowEnd = toInt(r[2], "window_end");
            n.minValidSampleMg = toLL(r[3], "min_valid_sample_mg");
            n.capMixedFraction = toDouble(r[4], "cap_mixed_fraction");
            n.maxWh = toDouble(r[5], "max_wh");
            n.acceptSingleLane = toInt(r[6], "accept_single_lane") != 0;
            n.source = t.path + ":" + std::to_string(t.lineNo[i]);
            nextLots_.push_back(std::move(n));
        }
        sources_[p] = hashFile(p);
    }

    void loadReacquire(const std::string& p) {
        CsvTable t = readCsv(p);
        for (std::size_t i = 0; i < t.rows.size(); ++i) {
            const auto& r = t.rows[i];
            ReacquireMode m;
            m.mode = r[0];
            m.lane0Delay = toInt(r[1], "lane_0_delay");
            m.lane1Delay = toInt(r[2], "lane_1_delay");
            m.boardInstallCycles = toInt(r[3], "board_install_cycles");
            m.wattHours = toDouble(r[4], "watt_hours");
            m.laneExposures = toInt(r[5], "lane_exposures");
            m.changesExistingReference = toInt(r[6], "changes_existing_reference") != 0;
            m.source = t.path + ":" + std::to_string(t.lineNo[i]);
            reacquire_.push_back(std::move(m));
        }
        sources_[p] = hashFile(p);
    }

    void loadDetector(const std::string& p) {
        CsvTable t = readCsv(p);
        for (std::size_t i = 0; i < t.rows.size(); ++i) {
            const auto& r = t.rows[i];
            DetectorWindow d;
            d.lane = toInt(r[0], "lane");
            d.first = toInt(r[1], "window_first");
            d.last = toInt(r[2], "window_last");
            d.mgMin = toDouble(r[3], "observed_mg_min");
            d.mgMax = toDouble(r[4], "observed_mg_max");
            d.bandLowNm = toInt(r[5], "band_low_nm");
            d.bandHighNm = toInt(r[6], "band_high_nm");
            d.source = t.path + ":" + std::to_string(t.lineNo[i]);
            detector_.push_back(std::move(d));
        }
        sources_[p] = hashFile(p);
    }

    void loadInventory(const std::string& p) {
        CsvTable t = readCsv(p);
        for (std::size_t i = 0; i < t.rows.size(); ++i) {
            const auto& r = t.rows[i];
            InventorySlot s;
            s.slot = r[0];
            s.source = r[1];
            s.board = r[2];
            s.enabledFrom = toInt(r[3], "enabled_from");
            s.enabledUntil = toInt(r[4], "enabled_until");
            s.minMg = toDouble(r[5], "min_mg");
            s.maxMg = toDouble(r[6], "max_mg");
            s.lotRestriction = r[7];
            s.sourceRef = t.path + ":" + std::to_string(t.lineNo[i]);
            inventory_.push_back(std::move(s));
        }
        sources_[p] = hashFile(p);
    }

    void loadReceipts(const std::string& p) {
        CsvTable t = readCsv(p);
        for (std::size_t i = 0; i < t.rows.size(); ++i) {
            const auto& r = t.rows[i];
            Receipt rc;
            rc.channel = toInt(r[0], "channel");
            rc.creditKey = r[1];
            rc.earliestFrame = toInt(r[2], "earliest_frame");
            rc.latestFrame = toInt(r[3], "latest_frame");
            rc.assignment = r[4];
            rc.massLow = toDouble(r[5], "mass_low");
            rc.massHigh = toDouble(r[6], "mass_high");
            rc.source = t.path + ":" + std::to_string(t.lineNo[i]);
            receipts_.push_back(std::move(rc));
        }
        sources_[p] = hashFile(p);
    }

    void addLot(const std::string& path) {
        LotFile lot = parseLot(path);
        sources_[path] = hashFile(path);
        lots_.push_back(std::move(lot));
    }

    const std::vector<LotFile>& lots() const { return lots_; }
    const std::map<std::string, uint64_t>& sources() const { return sources_; }

    void analyze() {
        buildUniverse();
        joinAll();
        decideEvidence();
        buildScopes();
    }

    void report(std::ostream& out) const {
        out << std::fixed << std::setprecision(3);
        out << "============================================================\n";
        out << " DUAL-LANE SORTING BENCH - SETTLEMENT EVIDENCE REPORT\n";
        out << "============================================================\n";
        out << "All masses in mg; energy in kJ/Wh. Deterministic output.\n\n";
        out << "## 1. INPUT MANIFEST (FNV-1a-64 content hashes)\n";
        for (const auto& kv : sources_)
            out << "  " << kv.first << "  fnv1a64=" << hexHash(kv.second) << '\n';
        out << '\n';
        reportBenchReplay(out);
        reportProfiles(out);
        reportCalibrationJoin(out);
        reportExposures(out);
        reportArchive(out);
        reportReceipts(out);
        reportInventoryRoles(out);
        reportNextLotEnvelopes(out);
        reportReacquirePlans(out);
        reportJointCommitment(out);
        reportPending(out);
        reportPortAdvice(out);
        reportRemainingQuota(out);
    }

private:
    std::vector<Profile> profiles_;
    std::vector<BoardWindow> boards_;
    std::vector<ArchiveLog> archive_;
    std::vector<NextLot> nextLots_;
    std::vector<ReacquireMode> reacquire_;
    std::vector<DetectorWindow> detector_;
    std::vector<InventorySlot> inventory_;
    std::vector<Receipt> receipts_;
    std::vector<LotFile> lots_;
    std::map<std::string, uint64_t> sources_;

    std::vector<Exposure> exposures_;
    // Table timeline key = lane*1000 + cycle. Bench runs are keyed separately
    // per run because two recordings legitimately reuse the same lane/cycles.
    std::map<int, std::size_t> index_;
    std::vector<std::map<int, std::size_t>> benchIndex_;
    std::vector<std::vector<std::size_t>> perLot_;

    struct LotScope {
        const NextLot* lot = nullptr;
        bool useReread = false;
        std::vector<std::size_t> candidates;
        std::vector<std::size_t> strong;
        std::vector<std::size_t> weak;
        std::vector<const Receipt*> acceptedReceipts;
        std::vector<const Receipt*> availableReceipts;
    };
    std::vector<LotScope> scopes_;

    const Profile* findProfile(int id, int lane) const {
        for (const auto& p : profiles_)
            if (p.id == id && p.lane == lane) return &p;
        return nullptr;
    }

    const Profile* benchProfile(const LotFile& lot, int lane) const {
        auto it = lot.calib.find(lane);
        return it == lot.calib.end() ? nullptr
                                     : findProfile(it->second.profileId, lane);
    }

    Exposure& ensureTable(int lane, int cycle) {
        int key = lane * 1000 + cycle;
        auto it = index_.find(key);
        if (it != index_.end()) return exposures_[it->second];
        Exposure e;
        e.lane = lane;
        e.cycle = cycle;
        exposures_.push_back(std::move(e));
        index_[key] = exposures_.size() - 1;
        return exposures_.back();
    }

    Exposure& ensureBench(int runId, int lane, int cycle) {
        if (static_cast<int>(benchIndex_.size()) <= runId)
            benchIndex_.resize(runId + 1);
        int key = lane * 1000 + cycle;
        auto it = benchIndex_[runId].find(key);
        if (it != benchIndex_[runId].end()) return exposures_[it->second];
        Exposure e;
        e.origin = Origin::BENCH;
        e.runId = runId;
        e.lane = lane;
        e.cycle = cycle;
        exposures_.push_back(std::move(e));
        benchIndex_[runId][key] = exposures_.size() - 1;
        return exposures_.back();
    }

    void buildUniverse() {
        // Bench triggers: each recording is its own run, never merged with
        // another recording even when lane/cycle numbers coincide.
        for (std::size_t li = 0; li < lots_.size(); ++li) {
            LotFile& lot = lots_[li];
            auto& idx = perLot_.emplace_back();
            for (Trigger& t : lot.triggers) {
                Exposure& e = ensureBench(static_cast<int>(li), t.lane, t.cycle);
                e.trig = &t;
                e.lot = &lot;
                idx.push_back(benchIndex_[li][t.lane * 1000 + t.cycle]);
                if (!lot.hasConveyor) {
                    e.timing = Timing::UNKNOWN;
                } else if (t.widthUs >= lot.exposureDelayUs) {
                    e.timing = Timing::FULL;
                } else if (t.widthUs > 0) {
                    e.timing = Timing::PARTIAL;
                } else {
                    e.timing = Timing::MISSING;
                }
                auto cit = lot.calib.find(t.lane);
                if (cit != lot.calib.end()) {
                    double g = cit->second.gainMilli / 1000.0;
                    e.calibratedMg = (g != 0.0)
                        ? (t.adc - static_cast<double>(cit->second.offsetMg)) / g : 0.0;
                    e.scaledMg = (e.timing == Timing::PARTIAL && lot.exposureDelayUs > 0)
                        ? e.calibratedMg * static_cast<double>(t.widthUs) /
                              static_cast<double>(lot.exposureDelayUs)
                        : e.calibratedMg;
                }
            }
        }
        // Table coverage: detector windows.
        for (const DetectorWindow& d : detector_)
            for (int c = d.first; c <= d.last; ++c) ensureTable(d.lane, c);
        // Table coverage: inventory role windows.
        for (const InventorySlot& s : inventory_)
            for (int c = s.enabledFrom; c <= s.enabledUntil; ++c)
                for (int lane = 0; lane < 2; ++lane) ensureTable(lane, c);
        // Table coverage: receipts.
        for (const Receipt& r : receipts_)
            for (int c = r.earliestFrame; c <= r.latestFrame; ++c)
                ensureTable(r.channel, c);
        // Table coverage: archive reference windows and next-lot windows.
        for (const ArchiveLog& a : archive_)
            for (int c = a.refStart; c <= a.refEnd; ++c)
                ensureTable(a.settledLane, c);
        for (const NextLot& n : nextLots_)
            for (int c = n.windowStart; c <= n.windowEnd; ++c)
                for (int lane = 0; lane < 2; ++lane) ensureTable(lane, c);

        // Deterministic ordering: bench runs first (in file order), then the
        // shared table timeline by lane/cycle.
        std::stable_sort(exposures_.begin(), exposures_.end(),
                  [](const Exposure& a, const Exposure& b) {
                      if (a.origin != b.origin) return a.origin == Origin::BENCH;
                      if (a.origin == Origin::BENCH)
                          return std::tie(a.runId, a.lane, a.cycle) <
                                 std::tie(b.runId, b.lane, b.cycle);
                      return std::tie(a.lane, a.cycle) < std::tie(b.lane, b.cycle);
                  });
        // Rebuild indices after the sort.
        index_.clear();
        for (auto& m : benchIndex_) m.clear();
        for (std::size_t i = 0; i < exposures_.size(); ++i) {
            const Exposure& e = exposures_[i];
            if (e.origin == Origin::BENCH)
                benchIndex_[e.runId][e.lane * 1000 + e.cycle] = i;
            else
                index_[e.lane * 1000 + e.cycle] = i;
        }
        for (auto& v : perLot_)
            for (auto& ei : v) {
                const Exposure& e = exposures_[ei];
                ei = benchIndex_[e.runId][e.lane * 1000 + e.cycle];
            }
    }

    void joinAll() {
        for (Exposure& e : exposures_) {
            if (e.origin == Origin::BENCH) {
                // Calibration: only windows matching this run's own CALIB
                // profile are admissible; every join is lane-local, so one
                // read port can never extend the other lane's expired gear.
                const Profile* active = benchProfile(*e.lot, e.lane);
                for (const BoardWindow& w : boards_) {
                    if (w.lane != e.lane || !active || w.profile != active->id) continue;
                    Cover c = Cover::NONE;
                    if (e.cycle >= w.from && e.cycle <= w.until) c = Cover::FULL;
                    else if (e.cycle == w.from - 1 || e.cycle == w.until + 1)
                        c = Cover::PARTIAL;
                    if (c != Cover::NONE) e.calibHits.push_back(CalibHit{&w, c});
                }
                for (const DetectorWindow& d : detector_)
                    if (d.lane == e.lane && e.cycle >= d.first && e.cycle <= d.last)
                        e.detectorHits.push_back(&d);
                for (const ArchiveLog& a : archive_)
                    if (a.settledLane == e.lane &&
                        e.cycle >= a.refStart && e.cycle <= a.refEnd) {
                        e.archiveLock = &a;
                        break;
                    }
                for (const InventorySlot& s : inventory_)
                    if (e.cycle >= s.enabledFrom && e.cycle <= s.enabledUntil)
                        e.roleHits.push_back(&s);
                for (const Receipt& r : receipts_)
                    if (r.channel == e.lane &&
                        e.cycle >= r.earliestFrame && e.cycle <= r.latestFrame)
                        e.receiptHits.push_back(&r);
            } else {
                for (const DetectorWindow& d : detector_)
                    if (d.lane == e.lane && e.cycle >= d.first && e.cycle <= d.last)
                        e.detectorHits.push_back(&d);
                for (const ArchiveLog& a : archive_)
                    if (a.settledLane == e.lane &&
                        e.cycle >= a.refStart && e.cycle <= a.refEnd) {
                        e.archiveLock = &a;
                        break;
                    }
                for (const InventorySlot& s : inventory_)
                    if (e.cycle >= s.enabledFrom && e.cycle <= s.enabledUntil)
                        e.roleHits.push_back(&s);
                for (const Receipt& r : receipts_)
                    if (r.channel == e.lane &&
                        e.cycle >= r.earliestFrame && e.cycle <= r.latestFrame)
                        e.receiptHits.push_back(&r);
            }
            for (const InventorySlot* s : e.roleHits) {
                if (s->source == "sample") e.roleSample = true;
                if (s->source == "reread") e.roleReread = true;
                if (s->source == "reference") e.roleReference = true;
            }
            buildMassEnvelope(e);
        }
    }

    // Intersection of every role/detector mass interval that covers the cycle.
    // Role intervals are collected separately so each next request can use the
    // role (sample vs reread) it is actually allowed to consume.
    void buildMassEnvelope(Exposure& e) {
        bool any = false;
        double lo = -1, hi = -1;
        auto widen = [&](double a, double b) {
            if (!any) { lo = a; hi = b; any = true; }
            else { lo = std::max(lo, a); hi = std::min(hi, b); }
        };
        for (const InventorySlot* s : e.roleHits)
            if (s->source == "sample") widen(s->minMg, s->maxMg);
        for (const DetectorWindow* d : e.detectorHits)
            widen(d->mgMin, d->mgMax);
        if (any && lo <= hi) { e.massEnv = Interval{lo, hi}; e.hasMassEnv = true; }

        bool rAny = false;
        double rLo = -1, rHi = -1;
        for (const InventorySlot* s : e.roleHits)
            if (s->source == "reread") {
                if (!rAny) { rLo = s->minMg; rHi = s->maxMg; rAny = true; }
                else { rLo = std::max(rLo, s->minMg); rHi = std::min(rHi, s->maxMg); }
            }
        for (const DetectorWindow* d : e.detectorHits) {
            if (!rAny) { rLo = d->mgMin; rHi = d->mgMax; rAny = true; }
            else { rLo = std::max(rLo, d->mgMin); rHi = std::min(rHi, d->mgMax); }
        }
        if (rAny && rLo <= rHi) { e.rereadEnv = Interval{rLo, rHi}; e.hasRereadEnv = true; }
    }

    bool hasFullCalib(const Exposure& e) const {
        for (const auto& h : e.calibHits) if (h.cover == Cover::FULL) return true;
        return false;
    }

    bool hasPartialCalibAllowed(const Exposure& e) const {
        for (const auto& h : e.calibHits)
            if (h.cover == Cover::PARTIAL && h.w->allowPartial) return true;
        return false;
    }

    bool detectorAgrees(const Exposure& e) const {
        if (e.detectorHits.empty()) return false;
        // The detector observes the physical frame, so the cross-check uses the
        // unscaled calibrated mass, never the time-scaled settlement figure.
        for (const DetectorWindow* d : e.detectorHits)
            if (e.calibratedMg >= d->mgMin && e.calibratedMg <= d->mgMax) return true;
        return false;
    }

    void decideEvidence() {
        for (Exposure& e : exposures_) {
            if (e.origin != Origin::BENCH) continue;
            // Rules for the bench-run material settlement.
            if (e.timing == Timing::MISSING)
                e.blockReasons.push_back("zero-width frame: missing, no aggregate correction allowed");
            if (e.timing == Timing::UNKNOWN)
                e.blockReasons.push_back("no CONVEYOR delay recorded for timing proof");
            if (e.calibHits.empty())
                e.blockReasons.push_back("no matching board window for the run's active profile");
            if (!hasFullCalib(e) && !hasPartialCalibAllowed(e))
                e.blockReasons.push_back("calibration gear expired or partial window disallowed");
            if (!detectorAgrees(e))
                e.blockReasons.push_back("calibrated mass outside every detector window range");
            if (e.archiveLock)
                e.blockReasons.push_back("inside archive reference range " + e.archiveLock->log +
                                         ": evidence-only, mass already booked");
            if (e.roleHits.empty())
                e.blockReasons.push_back("no inventory role window enables this cycle");
            if (!e.roleSample && (e.roleReference || e.roleReread))
                e.blockReasons.push_back("only reference/reread roles enabled: no sample mass");
            e.settleable = e.blockReasons.empty();

            // Role-agnostic evidence grades used by the request envelopes;
            // which role a request may consume is decided in buildScopes.
            bool detectorOk = detectorAgrees(e) && !e.archiveLock;
            if (e.timing == Timing::FULL && hasFullCalib(e) && detectorOk &&
                (e.roleSample || e.roleReread)) e.strong = true;
            if ((e.timing == Timing::PARTIAL || hasPartialCalibAllowed(e)) &&
                detectorOk && (e.roleSample || e.roleReread) &&
                e.timing != Timing::MISSING) e.weak = true;
        }
        // Table-only exposures: strong when a detector window plus an
        // intersecting mass envelope exists; weak when only role/receipt
        // windows cover the cycle or the evidence is otherwise partial.
        for (Exposure& e : exposures_) {
            if (e.origin == Origin::BENCH) continue;
            if (e.archiveLock) {
                e.blockReasons.push_back("inside archive reference range " +
                    e.archiveLock->log + ": evidence-only");
                continue;
            }
            bool hasRoleEnv = (e.hasMassEnv || e.hasRereadEnv);
            if (hasRoleEnv && !e.detectorHits.empty() &&
                (e.roleSample || e.roleReread))
                e.strong = true;
            else if (e.roleReread || e.roleReference || !e.receiptHits.empty())
                e.weak = true;
            if (!e.roleHits.empty() && !e.roleSample && !e.roleReread)
                e.blockReasons.push_back("only reference role at this cycle");
        }
    }

    bool lotAllowsSlot(const NextLot& n, const InventorySlot& s) const {
        return s.lotRestriction == "shared" || s.lotRestriction == n.lot;
    }

    void buildScopes() {
        for (const NextLot& n : nextLots_) {
            LotScope sc;
            sc.lot = &n;
            // next-P style requests are fed by sample (material) roles;
            // next-R style requests are fed by reread roles. Decide from the
            // restrictions actually present in the inventory table.
            bool sampleFed = false, rereadFed = false;
            for (const InventorySlot& s : inventory_) {
                if (s.lotRestriction != n.lot) continue;
                if (s.source == "sample") sampleFed = true;
                if (s.source == "reread") rereadFed = true;
            }
            sc.useReread = rereadFed && !sampleFed;
            std::set<std::string> acceptedKeys, availableKeys;
            for (std::size_t ei = 0; ei < exposures_.size(); ++ei) {
                Exposure& e = exposures_[ei];
                if (e.cycle < n.windowStart || e.cycle > n.windowEnd) continue;
                // Bench runs cover cycles 0..11; next-lot windows start later,
                // so only shared-table exposures can enter a next-lot scope.
                if (e.origin == Origin::BENCH) continue;
                bool roleAdmissible = false, roleOk = false;
                for (const InventorySlot* s : e.roleHits) {
                    if (!lotAllowsSlot(n, *s)) continue;
                    roleAdmissible = true;
                    if ((!sc.useReread && s->source == "sample") ||
                        (sc.useReread && s->source == "reread"))
                        roleOk = true;
                }
                if (!roleAdmissible && e.receiptHits.empty()) continue;
                sc.candidates.push_back(ei);
                if (roleOk && !e.archiveLock) {
                    if (e.strong) sc.strong.push_back(ei);
                    if (e.weak) sc.weak.push_back(ei);
                }
                for (const Receipt* r : e.receiptHits) {
                    if (r->assignment == "accepted") {
                        if (acceptedKeys.insert(r->creditKey).second)
                            sc.acceptedReceipts.push_back(r);
                    } else if (availableKeys.insert(r->creditKey).second) {
                        sc.availableReceipts.push_back(r);
                    }
                }
            }
            scopes_.push_back(std::move(sc));
        }
    }

    // ------------------------------------------------------------------
    // Reporting
    // ------------------------------------------------------------------

    struct RunTotals { std::size_t settleableCount = 0; double settleableMg = 0, pendingMg = 0; };

    RunTotals runTotals(std::size_t li) const {
        RunTotals rt;
        for (std::size_t ei : perLot_[li]) {
            const Exposure& e = exposures_[ei];
            if (e.settleable) {
                ++rt.settleableCount;
                rt.settleableMg += e.scaledMg;
            } else if (e.timing != Timing::MISSING && !e.archiveLock)
                rt.pendingMg += e.calibratedMg;
        }
        return rt;
    }

    void reportBenchReplay(std::ostream& out) const {
        out << "## 2. BENCH RUN REPLAY (original simulator evidence)\n";
        for (std::size_t li = 0; li < lots_.size(); ++li) {
            const LotFile& lot = lots_[li];
            std::string err = benchTriggerError(lot);
            long long rawSum = 0;
            std::map<int, int> passes;
            for (const Trigger& t : lot.triggers) { rawSum += t.adc; ++passes[t.lane]; }
            out << "  lot=" << lot.lotId << " file=" << lot.path << '\n';
            out << "    replay_contract="
                << (err.empty() ? "ACCEPTED(exit 0)" : ("REJECTED: " + err))
                << " triggers=" << lot.triggers.size()
                << " raw_terminal_total_mg=" << rawSum
                << " lane0_passes=" << passes[0] << " lane1_passes=" << passes[1] << '\n';
            out << "    conveyor: counts=" << lot.conveyorCounts
                << " exposure_delay_us=" << lot.exposureDelayUs
                << (lot.hasConveyor ? "" : " (ABSENT)") << '\n';
            for (const auto& kv : lot.calib) {
                const Profile* p = benchProfile(lot, kv.first);
                out << "    lane " << kv.first << " CALIB profile=" << kv.second.profileId
                    << " gain_milli=" << kv.second.gainMilli
                    << " offset_mg=" << kv.second.offsetMg
                    << " profile_table="
                    << (p ? p->recordType + "/" + p->notes : "UNKNOWN PROFILE")
                    << " @line" << kv.second.lineNo << '\n';
            }
            for (const auto& w : lot.warnings) out << "    warning: " << w << '\n';
            RunTotals rt = runTotals(li);
            out << "    => settleable_exposures=" << rt.settleableCount
                << " settleable_mass_mg=" << rt.settleableMg
                << " pending_mass_mg=" << rt.pendingMg
                << " (raw terminal total " << rawSum
                << " is NOT used to patch settlement)\n";
        }
        out << '\n';
    }

    void reportProfiles(std::ostream& out) const {
        out << "## 3. CALIBRATION PROFILES AND DISPOSITION GEARS\n";
        for (const Profile& p : profiles_)
            out << "  [" << p.recordType << "] "
                << (p.recordType == "PROFILE"
                        ? "id=" + std::to_string(p.id)
                        : "key=" + p.notesId)
                << " lane=" << p.lane
                << " gain_milli=" << p.gainMilli << " offset_mg=" << p.offsetMg
                << " energy_kj=" << p.energyKj << " overhead_ms=" << p.cycleOverheadMs
                << " contamination_pct=" << p.residualContaminationPct
                << "  // " << p.notes << "  (" << p.source << ")\n";
        out << '\n';
    }

    void reportCalibrationJoin(std::ostream& out) const {
        out << "## 4. EFFECTIVE CALIBRATION GEAR PER LANE (proven from board windows)\n";
        for (const LotFile& lot : lots_) {
            out << "  lot=" << lot.lotId << '\n';
            for (int lane = 0; lane < 2; ++lane) {
                const Profile* active = benchProfile(lot, lane);
                out << "    lane " << lane << " active_profile="
                    << (active ? std::to_string(active->id) : std::string("none")) << '\n';
                int lo = -1, hi = -1;
                for (const BoardWindow& w : boards_) {
                    if (w.lane != lane) continue;
                    bool matches = active && w.profile == active->id;
                    out << "      window board=" << w.board << " profile=" << w.profile
                        << " cycles=[" << w.from << ',' << w.until << "] band=" << w.band
                        << " allow_partial=" << w.allowPartial
                        << (matches ? "  MATCHES run gear -> admissible"
                                    : "  foreign gear -> cannot extend this lane")
                        << " (" << w.source << ")\n";
                    if (matches) {
                        if (lo < 0 || w.from < lo) lo = w.from;
                        if (w.until > hi) hi = w.until;
                    }
                }
                out << "      => evidenced effective range: "
                    << (lo < 0 ? "NONE - gear not proven on this run"
                               : "cycles [" + std::to_string(lo) + ',' +
                                 std::to_string(hi) + "]") << '\n';
            }
        }
        out << '\n';
    }

    void reportExposures(std::ostream& out) const {
        out << "## 5. PER-EXPOSURE AUDIT (each included exposure is fully traceable)\n";
        out << "  origin lane cycle timing calib_cover detector mass_env roles"
               " receipts archive strong/weak settleable reasons/sources\n";
        for (const Exposure& e : exposures_) {
            // Skip table placeholders with no evidence of any kind; they are
            // reported as pending ranges instead of empty audit rows.
            if (e.origin == Origin::TABLE && e.detectorHits.empty() &&
                e.roleHits.empty() && e.receiptHits.empty() && !e.archiveLock)
                continue;
            std::string covers;
            for (const auto& h : e.calibHits) {
                if (!covers.empty()) covers += '|';
                covers += h.w->board + ":" + std::to_string(h.w->profile) +
                          "/" + coverName(h.cover);
            }
            if (covers.empty()) covers = "-";
            std::string det;
            for (const DetectorWindow* d : e.detectorHits) {
                if (!det.empty()) det += '|';
                det += "[" + std::to_string(d->first) + '-' + std::to_string(d->last) + "]" +
                       std::to_string(d->mgMin) + ".." + std::to_string(d->mgMax);
            }
            if (det.empty()) det = "-";
            std::string roles;
            std::set<std::string> roleKeys;
            for (const InventorySlot* s : e.roleHits) {
                std::string key = s->source + "(" + s->lotRestriction + ")";
                if (roleKeys.insert(key).second) {
                    if (!roles.empty()) roles += '|';
                    roles += key;
                }
            }
            if (roles.empty()) roles = "-";
            std::string rcp;
            std::set<std::string> keys;
            for (const Receipt* r : e.receiptHits)
                if (keys.insert(r->creditKey).second) {
                    if (!rcp.empty()) rcp += '|';
                    rcp += r->creditKey + "/" + r->assignment;
                }
            if (rcp.empty()) rcp = "-";
            out << "  " << (e.origin == Origin::BENCH
                    ? "BENCH run=" + e.lot->lotId
                    : "TABLE")
                << ' ' << e.lane << ' ' << e.cycle << ' ' << timingName(e.timing)
                << ' ' << covers << ' ' << det << ' ';
            if (e.origin == Origin::BENCH)
                out << "cal=" << e.calibratedMg << "/scaled=" << e.scaledMg;
            else if (e.hasMassEnv)
                out << "env=[" << e.massEnv.lo << ".." << e.massEnv.hi << "]";
            else
                out << "env=-";
            out << ' ' << roles << ' ' << rcp << ' '
                << (e.archiveLock ? e.archiveLock->log : "-") << ' '
                << (e.strong ? "STRONG" : (e.weak ? "weak" : "-")) << ' '
                << (e.settleable ? "YES" : "no") << ' ';
            if (e.blockReasons.empty()) {
                out << "ok; distinct sources:";
                if (e.trig) out << " " << e.lot->path << ":" << e.trig->lineNo;
                std::set<std::string> seen;
                for (const auto& h : e.calibHits)
                    if (seen.insert(h.w->source).second) out << " " << h.w->source;
                for (const DetectorWindow* d : e.detectorHits)
                    if (seen.insert(d->source).second) out << " " << d->source;
                for (const InventorySlot* s : e.roleHits)
                    if (seen.insert(s->sourceRef).second) out << " " << s->sourceRef;
                for (const Receipt* r : e.receiptHits)
                    if (seen.insert(r->source).second) out << " " << r->source;
            } else {
                out << "blocked[";
                for (std::size_t k = 0; k < e.blockReasons.size(); ++k) {
                    if (k) out << "; ";
                    out << e.blockReasons[k];
                }
                out << "]";
            }
            out << '\n';
        }
        out << '\n';
    }

    void reportArchive(std::ostream& out) const {
        out << "## 6. ARCHIVE ACCOUNTS (already settled; re-evidence only)\n";
        for (const ArchiveLog& a : archive_) {
            std::size_t benchEvidence = 0, tableEvidence = 0;
            for (const Exposure& e : exposures_)
                if (e.archiveLock == &a) {
                    if (e.origin == Origin::BENCH) ++benchEvidence;
                    else ++tableEvidence;
                }
            out << "  " << a.log << " lane=" << a.settledLane
                << " hold_until_cycle=" << a.holdUntil
                << " reference_window=[" << a.refStart << ',' << a.refEnd << "]"
                << " booked_initial_mass_mg=" << a.initialMassMg
                << " bench_re_evidencing_exposures=" << benchEvidence
                << " table_re_evidencing=" << tableEvidence
                << " (mass never re-added) (" << a.source << ")\n";
        }
        out << '\n';
    }

    void reportReceipts(std::ostream& out) const {
        out << "## 7. EXTERNAL RECEIPTS (all windows checked; no nearest-time shortcut)\n";
        std::map<std::string, std::vector<const Receipt*>> byKey;
        for (const Receipt& r : receipts_) byKey[r.creditKey].push_back(&r);
        for (const auto& kv : byKey) {
            out << "  credit_key=" << kv.first << '\n';
            for (const Receipt* r : kv.second) {
                bool laneWindow = false, massObservable = false;
                // Search every bench run plus the shared table timeline; the
                // receipt is only compatible if a same-lane exposure in its
                // frame window can actually observe its mass range.
                auto consider = [&](const Exposure& e) {
                    if (e.lane != r->channel ||
                        e.cycle < r->earliestFrame || e.cycle > r->latestFrame) return;
                    laneWindow = true;
                    double m = e.origin == Origin::BENCH ? e.calibratedMg
                               : (e.hasMassEnv ? (e.massEnv.lo + e.massEnv.hi) / 2.0 : -1.0);
                    if (m >= 0 && m >= r->massLow && m <= r->massHigh)
                        massObservable = true;
                };
                for (const auto& m : benchIndex_) {
                    for (int c = r->earliestFrame; c <= r->latestFrame; ++c) {
                        auto it = m.find(r->channel * 1000 + c);
                        if (it != m.end()) consider(exposures_[it->second]);
                    }
                }
                for (int c = r->earliestFrame; c <= r->latestFrame; ++c) {
                    auto it = index_.find(r->channel * 1000 + c);
                    if (it != index_.end()) consider(exposures_[it->second]);
                }
                out << "    lane=" << r->channel
                    << " frames=[" << r->earliestFrame << ',' << r->latestFrame << "] "
                    << r->assignment << " mass=[" << r->massLow << ".." << r->massHigh
                    << "] lane_window_compatible=" << (laneWindow ? "yes" : "NO")
                    << " mass_observable=" << (massObservable ? "yes" : "NO")
                    << " (" << r->source << ")\n";
            }
        }
        out << '\n';
    }

    void reportInventoryRoles(std::ostream& out) const {
        out << "## 8. INVENTORY ROLE WINDOWS (same numeric readings stay distinct)\n";
        std::set<std::string> slots;
        for (const InventorySlot& s : inventory_) slots.insert(s.slot);
        for (const std::string& slot : slots) {
            out << "  slot " << slot << ":\n";
            for (const InventorySlot& s : inventory_)
                if (s.slot == slot)
                    out << "    " << s.source << " board=" << s.board
                        << " cycles=[" << s.enabledFrom << ',' << s.enabledUntil << "]"
                        << " mass=[" << s.minMg << ".." << s.maxMg << "]"
                        << " restriction=" << s.lotRestriction
                        << " (" << s.sourceRef << ")\n";
        }
        out << '\n';
    }

    struct EnvelopeResult {
        double consLow = 0, consHigh = 0, optLow = 0, optHigh = 0;
        double acceptedBooked = 0, availableLow = 0, availableHigh = 0;
        std::vector<std::size_t> divergence;
    };

    // Mass contributed by one table exposure under the request's role.
    Interval strongInterval(const Exposure& e, bool useReread) const {
        if (e.origin == Origin::BENCH) return Interval{e.scaledMg, e.scaledMg};
        if (useReread) {
            if (e.hasRereadEnv) return e.rereadEnv;
        } else if (e.hasMassEnv) {
            return e.massEnv;
        }
        return Interval{0, 0};
    }

    EnvelopeResult envelopeFor(const LotScope& sc,
                               const std::set<std::size_t>& consumed) const {
        EnvelopeResult r;
        for (std::size_t ei : sc.strong) {
            if (consumed.count(ei)) continue;
            Interval v = strongInterval(exposures_[ei], sc.useReread);
            r.consLow += v.lo; r.consHigh += v.hi;
            r.optLow += v.lo; r.optHigh += v.hi;
        }
        for (std::size_t ei : sc.weak) {
            if (consumed.count(ei)) continue;
            const Exposure& e = exposures_[ei];
            // Still-explainable ranges only enter the optimistic bound.
            if (e.origin == Origin::BENCH)
                r.optHigh += e.scaledMg;
            else {
                Interval v = strongInterval(e, sc.useReread);
                r.optHigh += v.hi;
            }
            r.divergence.push_back(ei);
        }
        for (const Receipt* rc : sc.acceptedReceipts) {
            r.acceptedBooked += rc->massLow;
            r.consLow += rc->massLow;
            r.consHigh += rc->massHigh;
            r.optLow += rc->massLow;
            r.optHigh += rc->massHigh;
        }
        for (const Receipt* rc : sc.availableReceipts) {
            r.availableLow += rc->massLow;
            r.availableHigh += rc->massHigh;
            r.optHigh += rc->massHigh;
        }
        return r;
    }

    bool contaminationOk(const Profile& p, const NextLot& n) const {
        return p.residualContaminationPct / 100.0 <= n.capMixedFraction + 1e-12;
    }

    void reportNextLotEnvelopes(std::ostream& out) const {
        out << "## 9. NEXT SORTING REQUESTS - EVIDENCED MASS ENVELOPES\n";
        for (const LotScope& sc : scopes_) {
            const NextLot& n = *sc.lot;
            EnvelopeResult r = envelopeFor(sc, {});
            out << "  lot=" << n.lot << " shift_window=[" << n.windowStart << ','
                << n.windowEnd << "] min_valid_sample_mg=" << n.minValidSampleMg
                << " mixed_cap=" << n.capMixedFraction << " energy_budget_wh="
                << n.maxWh << " accept_single_lane="
                << (n.acceptSingleLane ? "yes" : "no")
                << " fed_by=" << (sc.useReread ? "reread roles (next-R style)"
                                               : "sample roles (next-P style)")
                << " (" << n.source << ")\n";
            out << "    candidate_cycles=" << sc.candidates.size()
                << " fully_evidenced=" << sc.strong.size()
                << " still_explainable_partial=" << sc.weak.size() << '\n';
            out << "    booked_accepted_receipt_mg(low)=" << r.acceptedBooked
                << " available_receipt_span=[" << r.availableLow << ".."
                << r.availableHigh << "]\n";
            out << "    committable conservative=[" << r.consLow << ".." << r.consHigh
                << "] optimistic=[" << r.optLow << ".." << r.optHigh << "]\n";
            out << "    minimum_request_met: conservative="
                << (r.consHigh >= n.minValidSampleMg ? "yes" : "NO")
                << " optimistic=" << (r.optHigh >= n.minValidSampleMg ? "yes" : "NO") << '\n';
            if (!r.divergence.empty()) {
                out << "    observable ranges driving the spread:";
                for (std::size_t ei : r.divergence) {
                    const Exposure& e = exposures_[ei];
                    out << " L" << e.lane << ":C" << e.cycle;
                }
                out << '\n';
            }
            for (int lane = 0; lane < 2; ++lane)
                for (const LotFile& lot : lots_)
                    if (const Profile* p = benchProfile(lot, lane))
                        out << "    lane " << lane << " current gear profile=" << p->id
                            << " contamination=" << p->residualContaminationPct
                            << "% vs cap " << (n.capMixedFraction * 100.0) << "% -> "
                            << (contaminationOk(*p, n) ? "OK" : "FAILS (requires renew/recal gear)")
                            << '\n';
            // Alternative gears a renew could bring into the window.
            for (const Profile& p : profiles_) {
                if (p.recordType != "PROFILE") continue;
                bool current = false;
                for (const LotFile& lot : lots_)
                    if (const Profile* q = benchProfile(lot, p.lane))
                        if (q->id == p.id) current = true;
                if (!current && contaminationOk(p, n))
                    out << "    renew candidate gear profile=" << p.id << " lane="
                        << p.lane << " contamination=" << p.residualContaminationPct
                        << "% energy_kj=" << p.energyKj
                        << " fits the mix cap and widens this request\n";
            }
        }
        out << '\n';
    }

    // Per-lane evidence within a shift window: strong mass interval plus the
    // weak (still-explainable) optimistic mass.
    struct LaneEvidence {
        double strongLo = 0, strongHi = 0, weakHigh = 0;
        int strongCount = 0, weakCount = 0;
        bool gearProven = false;
        bool contaminationFails = false;
    };

    LaneEvidence laneEvidence(const LotScope& sc, int lane) const {
        LaneEvidence v;
        for (std::size_t ei : sc.strong) {
            const Exposure& e = exposures_[ei];
            if (e.lane != lane) continue;
            Interval iv = strongInterval(e, sc.useReread);
            v.strongLo += iv.lo; v.strongHi += iv.hi;
            ++v.strongCount;
        }
        for (std::size_t ei : sc.weak) {
            const Exposure& e = exposures_[ei];
            if (e.lane != lane) continue;
            Interval iv = strongInterval(e, sc.useReread);
            v.weakHigh += iv.hi;
            ++v.weakCount;
        }
        for (const LotFile& lot : lots_) {
            const Profile* p = benchProfile(lot, lane);
            if (!p) continue;
            if (!contaminationOk(*p, *sc.lot)) v.contaminationFails = true;
            for (const BoardWindow& w : boards_)
                if (w.lane == lane && w.profile == p->id && w.allowPartial)
                    v.gearProven = true;
        }
        return v;
    }

    void reportReacquirePlans(std::ostream& out) const {
        out << "## 10. CARRY vs RENEW - FEASIBLE SCOPE (energy/time/mix)\n";
        for (const LotScope& sc : scopes_) {
            const NextLot& n = *sc.lot;
            LaneEvidence le0 = laneEvidence(sc, 0);
            LaneEvidence le1 = laneEvidence(sc, 1);
            out << "  request=" << n.lot
                << " min_valid_sample_mg=" << n.minValidSampleMg
                << " mixed_cap=" << (n.capMixedFraction * 100.0) << "%"
                << " accept_single_lane=" << (n.acceptSingleLane ? "yes" : "no") << '\n';
            out << "    evidenced lane 0: strong=" << le0.strongCount
                << " mass=[" << le0.strongLo << ".." << le0.strongHi << "] weak="
                << le0.weakCount << " optimistic_extra=" << le0.weakHigh
                << " gear_proven=" << (le0.gearProven ? "yes" : "NO")
                << " mix_fails=" << (le0.contaminationFails ? "yes" : "no") << '\n';
            out << "    evidenced lane 1: strong=" << le1.strongCount
                << " mass=[" << le1.strongLo << ".." << le1.strongHi << "] weak="
                << le1.weakCount << " optimistic_extra=" << le1.weakHigh
                << " gear_proven=" << (le1.gearProven ? "yes" : "NO")
                << " mix_fails=" << (le1.contaminationFails ? "yes" : "no") << '\n';
            for (const ReacquireMode& m : reacquire_) {
                bool energyOk = m.wattHours <= n.maxWh + 1e-12;
                out << "    mode=" << m.mode << " wait_cycles(lane0=" << m.lane0Delay
                    << ",lane1=" << m.lane1Delay << ") board_install_cycles="
                    << m.boardInstallCycles << " budget_wh=" << m.wattHours
                    << " exposures=" << m.laneExposures << " changes_reference="
                    << (m.changesExistingReference ? "yes" : "no")
                    << " (" << m.source << ")\n";
                out << "      energy " << m.wattHours << " <= " << n.maxWh
                    << " Wh: " << (energyOk ? "OK" : "FAIL") << '\n';
                if (m.mode == "carry") {
                    // Only lanes with proven, mix-compliant gear may keep
                    // settling; the other lane waits for resampling.
                    bool l0 = le0.gearProven && !le0.contaminationFails;
                    bool l1 = le1.gearProven && !le1.contaminationFails;
                    double lo = (l0 ? le0.strongLo : 0) + (l1 ? le1.strongLo : 0);
                    double hi = (l0 ? le0.strongHi + le0.weakHigh : 0) +
                                (l1 ? le1.strongHi + le1.weakHigh : 0);
                    out << "      feasible lanes: lane0=" << (l0 ? "settling" : "waiting")
                        << " lane1=" << (l1 ? "settling" : "waiting") << '\n';
                    out << "      feasible mass scope: [" << lo << ".." << hi
                        << "] mg without replacing the reference\n";
                    if (!l0 && !l1)
                        out << "      no lane can carry; carry mode infeasible.\n";
                    else if (!(l0 && l1) && !n.acceptSingleLane)
                        out << "      only one lane viable and single-lane is FORBIDDEN"
                               " for this request: carry alone cannot meet it.\n";
                    out << "      minimum " << n.minValidSampleMg
                        << " mg reachable: " << (hi >= n.minValidSampleMg ? "yes" : "NO")
                        << '\n';
                } else {
                    // Renew re-approves both lanes, so the full evidenced width
                    // becomes committable after the install/clear window.
                    double lo = le0.strongLo + le1.strongLo;
                    double hi = le0.strongHi + le0.weakHigh +
                                le1.strongHi + le1.weakHigh;
                    out << "      both lanes re-approved after "
                        << m.boardInstallCycles << " install cycles + lane waits; full"
                           " evidenced width committable.\n";
                    out << "      feasible mass scope: [" << lo << ".." << hi
                        << "] mg; consumes the next " << m.laneExposures
                        << " exposures and the clear window.\n";
                    out << "      minimum " << n.minValidSampleMg
                        << " mg reachable on current evidence: "
                        << (hi >= n.minValidSampleMg ? "yes" : "NO - needs the new sampling")
                        << '\n';
                }
            }
        }
        out << '\n';
    }

    std::string idOf(std::size_t ei) const {
        const Exposure& e = exposures_[ei];
        return "L" + std::to_string(e.lane) + ":C" + std::to_string(e.cycle);
    }

    void reportJointCommitment(std::ostream& out) const {
        out << "## 11. JOINT COMMITMENT UNDER ONE OPTICAL-SAMPLE BUDGET\n";
        if (scopes_.size() < 2) { out << "  (needs two next-lot requests)\n\n"; return; }
        const LotScope& a = scopes_[0];
        const LotScope& b = scopes_[1];
        std::set<std::size_t> sharedStrong, sharedWeak;
        for (std::size_t x : a.strong)
            for (std::size_t y : b.strong)
                if (x == y) sharedStrong.insert(x);
        for (std::size_t x : a.weak)
            for (std::size_t y : b.weak)
                if (x == y) sharedWeak.insert(x);

        out << "  shared fully-evidenced exposures claimed by both requests:";
        for (std::size_t ei : sharedStrong) out << ' ' << idOf(ei);
        if (sharedStrong.empty()) out << " none";
        out << "\n  shared still-explainable (partial) ranges:";
        for (std::size_t ei : sharedWeak) out << ' ' << idOf(ei);
        if (sharedWeak.empty()) out << " none";
        out << '\n';

        // Allocation A: shared frames go to lot a -> a gets its full envelope,
        // b excludes the shared set. Allocation B is the mirror. The shared set
        // is one optical-sample budget and can never be counted by both lots.
        EnvelopeResult aFull = envelopeFor(a, {});
        EnvelopeResult bExcl = envelopeFor(b, sharedStrong);
        EnvelopeResult bFull = envelopeFor(b, {});
        EnvelopeResult aExcl = envelopeFor(a, sharedStrong);

        out << "  allocation A (shared -> " << a.lot->lot << "): " << a.lot->lot
            << "=[" << aFull.consLow << ".." << aFull.optHigh << "] " << b.lot->lot
            << "=[" << bExcl.consLow << ".." << bExcl.optHigh << "]\n";
        out << "  allocation B (shared -> " << b.lot->lot << "): " << a.lot->lot
            << "=[" << aExcl.consLow << ".." << aExcl.optHigh << "] " << b.lot->lot
            << "=[" << bFull.consLow << ".." << bFull.optHigh << "]\n";

        double jointLow = std::min(aFull.consLow + bExcl.consLow,
                                   aExcl.consLow + bFull.consLow);
        double jointHigh = std::max(aFull.optHigh + bExcl.optHigh,
                                    aExcl.optHigh + bFull.optHigh);
        out << "  jointly committable total span: [" << jointLow << ".." << jointHigh
            << "] mg (shared frames counted exactly once)\n";
        out << "  per-lot committable ranges across both allocations"
               " (conservative..optimistic):\n    "
            << a.lot->lot << ": [" << std::min(aFull.consLow, aExcl.consLow) << ".."
            << std::max(aFull.optHigh, aExcl.optHigh) << "]\n    " << b.lot->lot
            << ": [" << std::min(bFull.consLow, bExcl.consLow) << ".."
            << std::max(bFull.optHigh, bExcl.optHigh) << "]\n";
        out << "  observable exposure range causing the difference:";
        for (std::size_t ei : sharedStrong) out << ' ' << idOf(ei);
        for (std::size_t ei : sharedWeak) out << ' ' << idOf(ei);
        if (sharedStrong.empty() && sharedWeak.empty()) out << " none (no overlap)";
        out << "\n  the observable range above is what makes the two field orders"
               " differ: changing which on-site order (next-P vs next-R) is"
               " committed first flips those shared frames and therefore changes"
               " the jointly promised output. A new real sampling at those cycles"
               " is the only way to widen the joint answer without taking mass"
               " from either request.\n\n";
    }

    void reportPending(std::ostream& out) const {
        out << "## 12. PENDING EVIDENCE RANGES FOR THE NEXT REQUEST (queryable)\n";
        for (std::size_t li = 0; li < lots_.size(); ++li) {
            const LotFile& lot = lots_[li];
            out << "  lot=" << lot.lotId << '\n';
            for (int lane = 0; lane < 2; ++lane) {
                struct Range { int from, to; std::string reason; };
                std::vector<Range> ranges;
                int open = -1, last = -1;
                std::string openReason;
                for (std::size_t ei : perLot_[li]) {
                    const Exposure& e = exposures_[ei];
                    if (e.lane != lane) continue;
                    bool pending = !e.settleable && e.timing != Timing::MISSING &&
                                   !e.archiveLock;
                    std::string reason = pending ? e.blockReasons.front() : "";
                    if (pending && (open < 0 || reason != openReason)) {
                        if (open >= 0) ranges.push_back(Range{open, last, openReason});
                        open = e.cycle;
                        openReason = reason;
                    } else if (!pending && open >= 0) {
                        ranges.push_back(Range{open, last, openReason});
                        open = last = -1;
                        openReason.clear();
                    }
                    if (pending) last = e.cycle;
                }
                if (open >= 0) ranges.push_back(Range{open, last, openReason});
                // Also report missing frames explicitly.
                for (std::size_t ei : perLot_[li]) {
                    const Exposure& e = exposures_[ei];
                    if (e.lane == lane && e.timing == Timing::MISSING)
                        ranges.push_back(Range{e.cycle, e.cycle,
                                               "missing frame (no aggregate correction)"});
                }
                if (ranges.empty()) {
                    out << "    lane " << lane << ": no bench pending range\n";
                } else {
                    for (const Range& rng : ranges)
                        out << "    lane " << lane << " pending cycles [" << rng.from
                            << ".." << rng.to << "] reason: " << rng.reason << '\n';
                }
            }
        }
        int maxBenchCycle = -1;
        for (const auto& m : benchIndex_)
            for (const auto& kv : m)
                maxBenchCycle = std::max(maxBenchCycle, kv.first % 1000);
        for (const LotScope& sc : scopes_) {
            const NextLot& n = *sc.lot;
            int from = std::max(n.windowStart, maxBenchCycle + 1);
            int open = -1, last = -1;
            auto flush = [&](int to) {
                out << "  request " << n.lot << ": cycles [" << open << ".." << to
                    << "] have no optical sample - queryable pending range, needs a"
                       " future real sampling.\n";
            };
            for (int c = from; c <= n.windowEnd; ++c) {
                bool covered = false;
                for (int lane = 0; lane < 2 && !covered; ++lane) {
                    auto it = index_.find(lane * 1000 + c);
                    if (it != index_.end()) {
                        const Exposure& e = exposures_[it->second];
                        if (!e.detectorHits.empty() || !e.roleHits.empty() ||
                            !e.receiptHits.empty())
                            covered = true;
                    }
                }
                if (!covered) {
                    if (open < 0) open = c;
                    last = c;
                } else if (open >= 0) {
                    flush(last);
                    open = last = -1;
                }
            }
            if (open >= 0) flush(last);
        }
        out << '\n';
    }

    // Quota the next batch may still draw on: un-archived optical samples in
    // each request window that no accepted receipt has already booked, plus the
    // energy headroom left under the request's watt-hour ceiling.
    void reportRemainingQuota(std::ostream& out) const {
        out << "## 14. QUOTA STILL AVAILABLE TO THE NEXT BATCH\n";
        for (const LotScope& sc : scopes_) {
            const NextLot& n = *sc.lot;
            int freeStrong = 0, freeWeak = 0, booked = 0;
            int availableReceiptPositions = 0;
            double strongLo = 0, strongHi = 0, weakHigh = 0;
            std::set<std::string> bookedKeys, availableKeys;
            for (std::size_t ei : sc.candidates) {
                const Exposure& e = exposures_[ei];
                bool hasAccepted = false;
                for (const Receipt* r : e.receiptHits) {
                    if (r->assignment == "accepted") {
                        hasAccepted = true;
                        bookedKeys.insert(r->creditKey);
                    } else {
                        availableKeys.insert(r->creditKey);
                    }
                }
                if (!e.receiptHits.empty()) ++availableReceiptPositions;
                if (hasAccepted || e.archiveLock) { ++booked; continue; }
                bool roleOk = false;
                for (const InventorySlot* s : e.roleHits) {
                    if (!lotAllowsSlot(n, *s)) continue;
                    if ((!sc.useReread && s->source == "sample") ||
                        (sc.useReread && s->source == "reread"))
                        roleOk = true;
                }
                if (!roleOk) continue;
                Interval iv = strongInterval(e, sc.useReread);
                if (e.strong) {
                    ++freeStrong;
                    strongLo += iv.lo;
                    strongHi += iv.hi;
                } else if (e.weak) {
                    ++freeWeak;
                    weakHigh += iv.hi;
                }
            }
            double energyHeadroom = n.maxWh; // nothing spent inside this request yet
            out << "  request=" << n.lot << " window=[" << n.windowStart << ','
                << n.windowEnd << "]\n";
            out << "    unbooked fully-evidenced exposures=" << freeStrong
                << " still-explainable=" << freeWeak
                << " already-booked/archived positions=" << booked
                << " accepted_receipt_keys=" << bookedKeys.size()
                << " available_receipt_keys=" << availableKeys.size()
                << " (positions touching a receipt="
                << availableReceiptPositions << ")\n";
            out << "    remaining committable mass quota: conservative=["
                << strongLo << ".." << strongHi << "] mg; including weak ranges,"
                << " optimistic ceiling=" << (strongHi + weakHigh) << " mg\n";
            out << "    energy headroom under " << n.maxWh
                << " Wh ceiling: " << energyHeadroom
                << " Wh before any carry/renew spend\n";
        }
        // Bench-run quota: raw exposures that remain settleable after archive
        // locks, so the next request knows what the current run left behind.
        for (std::size_t li = 0; li < lots_.size(); ++li) {
            const LotFile& lot = lots_[li];
            RunTotals rt = runTotals(li);
            out << "  run " << lot.lotId << " leftover settleable mass="
                << rt.settleableMg << " mg over " << rt.settleableCount
                << " exposures; pending (not bookable yet)=" << rt.pendingMg
                << " mg; archive-booked mass is never re-added.\n";
        }
        out << '\n';
    }

    void reportPortAdvice(std::ostream& out) const {
        out << "## 13. NEXT REFERENCE-PLATE PORT ADVICE (which gap it closes)\n";
        for (std::size_t li = 0; li < lots_.size(); ++li) {
            const LotFile& lot = lots_[li];
            out << "  run " << lot.lotId << ":\n";
            for (int lane = 0; lane < 2; ++lane) {
                int gapFrom = -1, gapTo = -1;
                for (std::size_t ei : perLot_[li]) {
                    const Exposure& e = exposures_[ei];
                    if (e.lane != lane) continue;
                    if (!hasFullCalib(e)) {
                        if (gapFrom < 0) gapFrom = e.cycle;
                        gapTo = e.cycle;
                    }
                }
                if (gapFrom < 0)
                    out << "    lane " << lane
                        << ": gear fully evidenced across the run; no plate entry needed.\n";
                else
                    out << "    lane " << lane
                        << ": enter the next reference plate through the lane " << lane
                        << " read port to close the gear gap at cycles [" << gapFrom
                        << ".." << gapTo
                        << "]; the other read port cannot extend this expired gear.\n";
            }
        }
        out << '\n';
    }
};

void usage() {
    std::cerr <<
        "usage: sort_settle --profiles P.csv --boards B.csv --archive A.csv\n"
        "                   --next N.csv --reacquire R.csv --detector D.csv\n"
        "                   --inventory I.csv --receipts E.csv\n"
        "                   --lot run1.txt [--lot run2.txt ...] [--report out.txt]\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        Engine eng;
        std::vector<std::string> lots;
        std::map<std::string, std::string> single;
        const std::set<std::string> singleOpts = {
            "--profiles", "--boards", "--archive", "--next", "--reacquire",
            "--detector", "--inventory", "--receipts", "--report"};
        for (int i = 1; i < argc; ++i) {
            std::string o = argv[i];
            if (o == "--lot") {
                if (++i >= argc) throw std::runtime_error("--lot needs a path");
                lots.push_back(argv[i]);
            } else if (singleOpts.count(o)) {
                if (++i >= argc) throw std::runtime_error(o + " needs a path");
                single[o] = argv[i];
            } else {
                throw std::runtime_error("unknown or misplaced argument: " + o);
            }
        }
        auto need = [&](const std::string& k) -> std::string {
            auto it = single.find(k);
            if (it == single.end()) throw std::runtime_error("missing required option " + k);
            return it->second;
        };
        eng.loadProfiles(need("--profiles"));
        eng.loadBoardWindows(need("--boards"));
        eng.loadArchive(need("--archive"));
        eng.loadNextLots(need("--next"));
        eng.loadReacquire(need("--reacquire"));
        eng.loadDetector(need("--detector"));
        eng.loadInventory(need("--inventory"));
        eng.loadReceipts(need("--receipts"));
        if (lots.empty()) throw std::runtime_error("at least one --lot recording is required");
        for (const std::string& p : lots) eng.addLot(p);
        eng.analyze();

        std::ofstream fileOut;
        std::ostream* out = &std::cout;
        if (single.count("--report")) {
            fileOut.open(single["--report"]);
            if (!fileOut) throw std::runtime_error("cannot write report: " + single["--report"]);
            out = &fileOut;
        }
        eng.report(*out);        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "sort_settle: " << ex.what() << '\n';
        usage();
        return 2;
    }
}
