#pragma once

// A coordinator that survives a restart.
//
// Coordinator keeps its state in memory. On its own, a coordinator that
// restarts relearns the fleet from the next round of status packets but has
// forgotten every task it issued: the nodes still working on them are then
// "working on a task this coordinator never issued", which is a conflict, and
// the queue is gone.
//
// The fix leans on a property the coordinator already has: it is
// deterministic. It reads no clock and draws no random numbers; everything it
// does follows from three inputs -- the tasks submitted to it, the packets
// handed to it, and the instants at which it is ticked. So JournaledCoordinator
// writes each input down BEFORE acting on it, and a restarted coordinator
// replays the journal and arrives at exactly the state it was in, down to the
// sequence number of its next packet and the deadline of every open offer.
//
// Write-ahead is what makes a crash at any instant harmless. Consider the two
// places one can fall:
//
//   * After an input is journaled but before its result was sent. The
//     replayed coordinator believes it sent offers that never left. To the
//     fleet that is a lost packet, and the protocol already recovers a lost
//     offer without a timer: the node's next status after acceptBy does not
//     list the task, so it returns to the queue.
//   * After a packet arrived but before it was journaled. That packet is
//     lost, which is also an ordinary event. A status is a snapshot and the
//     next one supersedes it; a node keeps reporting a finished task until it
//     is settled.
//
// What is never possible is the reverse: acting on something that is not on
// record. If the journal refuses a write, the input is not acted on and is
// counted under unrecorded().
//
// The journal format, one record after another, each:
//
//     <kind> <now> <length>\n<payload>\n
//
// kind is begin, snapshot, submit, receive or tick. A begin record opens the
// journal and holds the coordinator's configuration, because the same inputs
// under a different configuration are a different history. A snapshot, if
// there is one, comes straight after it and holds the coordinator's whole
// state (Coordinator::saveState()); the records after it are replayed on
// top. A submit's payload is the task as OTF-1, carried in an assignment
// packet addressed to the coordinator itself, so this repository still has
// no codec of its own. A receive's payload is the packet exactly as it
// arrived, valid or not, since a malformed packet is counted too. A tick has
// no payload. The length prefix lets a payload hold any bytes, and lets a
// record cut short by a crash be told from one that is damaged.
//
// Compaction keeps the journal short. Every input adds a record, so left
// alone a journal, and the time a restart takes, would grow without limit.
// Once enough records have built up, the coordinator replaces the whole
// journal with two records: begin, and a snapshot of its state as it stands.
// The store swaps the new journal in as one step (FileJournal writes it
// beside the old one and renames it over), so a crash during compaction
// leaves either the old journal or the new one, never part of either. A
// snapshot loads into exactly the coordinator that saved it, so a restart
// from a compacted journal gives the same coordinator as one from the full
// history.
//
// What still grows is the state itself: every task ever submitted, the
// public feed of completed-work events, and the record of which events have
// been seen, which keeps a re-sent event from being counted twice. It grows
// with the work done, not with every status and tick, and a snapshot keeps
// it whole.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "starlifter/coordinator.hpp"
#include "starlifter/wire.hpp"

namespace starlifter {

// Where a journal is kept.
class JournalStore {
public:
    virtual ~JournalStore() = default;

    // Add one record to the end, durably. False if it could not be.
    virtual bool append(const std::string& record) = 0;

    // The whole journal as written so far. A store that has never been
    // written to reads as empty.
    virtual bool read(std::string& out) = 0;

    // Keep only the first `length` bytes: drops a record a crash cut short,
    // or, with 0, starts the journal again from nothing.
    virtual bool truncate(std::size_t length) = 0;

    // Replace the whole journal with `bytes`, as one step: afterwards it
    // holds either what it held before or `bytes`, even across a crash.
    virtual bool replace(const std::string& bytes) = 0;
};

// A journal held in memory. For tests and the simulator.
class MemoryJournal : public JournalStore {
public:
    bool append(const std::string& record) override;
    bool read(std::string& out) override;
    bool truncate(std::size_t length) override;
    bool replace(const std::string& bytes) override;

    const std::string& bytes() const { return bytes_; }

    // Make the next appends fail, to test what happens when the disk does.
    bool refuseWrites = false;

private:
    std::string bytes_;
};

// A journal kept in a file. Each append is flushed and synced to the device
// before it returns, so a record that append() reported written survives a
// power cut. replace() writes the new journal to path + ".compacting",
// syncs it, and renames it over the old one.
class FileJournal : public JournalStore {
public:
    explicit FileJournal(std::string path);
    ~FileJournal() override;
    FileJournal(const FileJournal&) = delete;
    FileJournal& operator=(const FileJournal&) = delete;

    bool append(const std::string& record) override;
    bool read(std::string& out) override;
    bool truncate(std::size_t length) override;
    bool replace(const std::string& bytes) override;

    const std::string& path() const { return path_; }
    const std::string& error() const { return error_; }  // the last failure

private:
    void close();

    std::string path_;
    std::string error_;
    void* file_ = nullptr;  // std::FILE*, kept out of the header
};

// One record, decoded.
struct JournalRecord {
    enum class Kind { Begin, Submit, Receive, Tick, Snapshot };
    Kind kind = Kind::Tick;
    TimeMs now = 0;
    std::string payload;
};

const char* toString(JournalRecord::Kind kind);

std::string encodeRecord(const JournalRecord& record);

// What reading a journal found.
struct JournalReading {
    bool ok = false;
    std::string error;               // when !ok: what is wrong, and where
    std::vector<JournalRecord> records;
    std::size_t intactBytes = 0;     // length of the run of whole records at the start
    bool tornTail = false;           // after them, a last record cut short
};

// Split journal bytes into records. A last record that stops short -- the
// mark a crash leaves -- is reported as a torn tail and is not an error. A
// record that is complete but malformed, anywhere, is an error: that is
// damage, not an interrupted write, and replaying past it would rebuild a
// history that never happened.
JournalReading readJournal(const std::string& bytes);

// What restoring a coordinator from its journal did.
struct JournalReplay {
    bool ok = false;
    std::string error;             // when !ok: why nothing was restored
    std::size_t records = 0;       // inputs replayed, not counting begin
    std::size_t submits = 0;
    std::size_t receives = 0;
    std::size_t ticks = 0;
    bool fromSnapshot = false;     // it started from a snapshot, then replayed the rest
    bool droppedTornTail = false;  // a record cut short was cut off the store
};

struct JournalOptions {
    // Compact once this many records have been written since the journal was
    // last compacted (or begun). 0 never compacts. Compaction runs at the end
    // of a tick, after the tick's work is done.
    std::size_t compactAfterRecords = 1000;
};

class JournaledCoordinator {
public:
    // A coordinator with nothing behind it. The journal is opened by the
    // first input. `store` must outlive this object; it should be empty.
    JournaledCoordinator(CoordinatorConfig config, JournalStore& store,
                         JournalOptions options = {});

    // Rebuild a coordinator from what `store` holds and carry on writing to
    // it. An empty store gives a fresh coordinator. Nothing is restored, and
    // the store is left as it was, if the journal is damaged or was written
    // under a different configuration.
    static std::optional<JournaledCoordinator> restore(CoordinatorConfig config,
                                                       JournalStore& store,
                                                       JournalReplay* report = nullptr,
                                                       JournalOptions options = {});

    // The same three inputs as Coordinator's, each journaled first.
    // submit() also takes the time, which the journal records.
    bool submit(const Task& task, TimeMs now);
    void receive(const std::string& packet, TimeMs now);
    std::vector<Outgoing> tick(TimeMs now);

    // Everything else is read from the coordinator itself.
    const Coordinator& coordinator() const { return coordinator_; }

    // Inputs not acted on because the journal would not take them.
    std::uint64_t unrecorded() const { return unrecorded_; }

    // Replace the journal with begin and a snapshot of the coordinator as it
    // stands. Done automatically as JournalOptions says; callable at any
    // time. If the store cannot replace the journal, the old one stays and
    // keeps being appended to, which is still correct, only longer.
    bool compact(TimeMs now);

    std::uint64_t compactions() const { return compactions_; }
    std::uint64_t compactionFailures() const { return compactionFailures_; }
    std::size_t recordsSinceCompaction() const { return recordsSinceCompaction_; }

private:
    bool record(JournalRecord::Kind kind, TimeMs now, const std::string& payload);

    CoordinatorConfig config_;
    Coordinator coordinator_;
    JournalStore* store_;
    JournalOptions options_;
    bool opened_ = false;  // the begin record is written
    std::uint64_t unrecorded_ = 0;
    std::size_t recordsSinceCompaction_ = 0;
    std::uint64_t compactions_ = 0;
    std::uint64_t compactionFailures_ = 0;
};

// The configuration as the begin record holds it. Exposed for tests.
std::string describeConfig(const CoordinatorConfig& config);

}  // namespace starlifter
