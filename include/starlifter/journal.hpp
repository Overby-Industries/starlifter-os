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
// kind is begin, submit, receive or tick. A begin record opens the journal
// and holds the coordinator's configuration, because the same inputs under a
// different configuration are a different history. A submit's payload is the
// task as OTF-1, carried in an assignment packet addressed to the coordinator
// itself, so this repository still has no codec of its own. A receive's
// payload is the packet exactly as it arrived, valid or not, since a
// malformed packet is counted too. A tick has no payload. The length prefix
// lets a payload hold any bytes, and lets a record cut short by a crash be
// told from one that is damaged.
//
// Not built: compaction. A journal grows with every packet the coordinator
// hears, and replay time grows with it.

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
};

// A journal held in memory. For tests and the simulator.
class MemoryJournal : public JournalStore {
public:
    bool append(const std::string& record) override;
    bool read(std::string& out) override;
    bool truncate(std::size_t length) override;

    const std::string& bytes() const { return bytes_; }

    // Make the next appends fail, to test what happens when the disk does.
    bool refuseWrites = false;

private:
    std::string bytes_;
};

// A journal kept in a file. Each append is flushed and synced to the device
// before it returns, so a record that append() reported written survives a
// power cut.
class FileJournal : public JournalStore {
public:
    explicit FileJournal(std::string path);
    ~FileJournal() override;
    FileJournal(const FileJournal&) = delete;
    FileJournal& operator=(const FileJournal&) = delete;

    bool append(const std::string& record) override;
    bool read(std::string& out) override;
    bool truncate(std::size_t length) override;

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
    enum class Kind { Begin, Submit, Receive, Tick };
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
    bool droppedTornTail = false;  // a record cut short was cut off the store
};

class JournaledCoordinator {
public:
    // A coordinator with nothing behind it. The journal is opened by the
    // first input. `store` must outlive this object; it should be empty.
    JournaledCoordinator(CoordinatorConfig config, JournalStore& store);

    // Rebuild a coordinator from what `store` holds and carry on writing to
    // it. An empty store gives a fresh coordinator. Nothing is restored, and
    // the store is left as it was, if the journal is damaged or was written
    // under a different configuration.
    static std::optional<JournaledCoordinator> restore(CoordinatorConfig config,
                                                       JournalStore& store,
                                                       JournalReplay* report = nullptr);

    // The same three inputs as Coordinator's, each journaled first.
    // submit() also takes the time, which the journal records.
    bool submit(const Task& task, TimeMs now);
    void receive(const std::string& packet, TimeMs now);
    std::vector<Outgoing> tick(TimeMs now);

    // Everything else is read from the coordinator itself.
    const Coordinator& coordinator() const { return coordinator_; }

    // Inputs not acted on because the journal would not take them.
    std::uint64_t unrecorded() const { return unrecorded_; }

private:
    bool record(JournalRecord::Kind kind, TimeMs now, const std::string& payload);

    CoordinatorConfig config_;
    Coordinator coordinator_;
    JournalStore* store_;
    bool opened_ = false;  // the begin record is written
    std::uint64_t unrecorded_ = 0;
};

// The configuration as the begin record holds it. Exposed for tests.
std::string describeConfig(const CoordinatorConfig& config);

}  // namespace starlifter
