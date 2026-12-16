// A coordinator that restarts must come back as the coordinator it was.
//
// The strongest form of that claim is checkable: restart the coordinator
// between one simulator step and the next, and the run must be byte-for-byte
// the run in which it never stopped. Everything else here is about the ways
// a restart is less tidy than that -- downtime, a crash between deciding and
// sending, a write cut short, a damaged or mismatched journal, a disk that
// refuses writes.

// MSVC calls fopen and strerror deprecated; they are the portable C calls.
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "check.hpp"
#include "support.hpp"

#include <chrono>
#include <filesystem>
#include <memory>
#include <sstream>

#include "starlifter/journal.hpp"
#include "starlifter/sim.hpp"

using namespace support;
using starlifter::sim::FleetSim;
using starlifter::sim::NodeSpec;
using starlifter::sim::Recovery;

namespace {

constexpr TimeMs kTick = 500;

NodeSpec reclaimer(const std::string& id, TimeMs oneWayDelayMs = 500) {
    NodeSpec spec;
    spec.node.id = id;
    spec.node.type = NodeType::Reclaimer;
    spec.node.missionId = "orbital-demo-1";
    spec.pod.location.zone = Zone::LEO;
    spec.pod.capabilities = {TaskAction::Capture, TaskAction::Deorbit};
    spec.pod.taskDurationMs = kMinute;
    spec.link.oneWayDelayMs = oneWayDelayMs;
    return spec;
}

// Everything the coordinator will say about itself, in one string, so two
// coordinators can be compared whole.
std::string describe(const Coordinator& coordinator) {
    std::ostringstream out;
    for (const TaskView& task : coordinator.tasks()) {
        out << "task " << task.task.id << ' ' << toString(task.phase) << ' ' << task.nodeId << ' '
            << task.attempts << '\n';
    }
    for (const NodeView& node : coordinator.nodes()) {
        out << "node " << node.id << ' ' << toString(node.contact) << ' ' << toString(node.mode)
            << ' ' << toString(node.link) << ' ' << node.lastHeardAt << ' ' << node.linkDelayMs
            << ' ' << node.assignedTaskId << '\n';
    }
    const FleetSummary s = coordinator.summary();
    out << "summary " << s.events << ' ' << s.processedKg << ' ' << s.odciKg << ' '
        << s.malformedPackets << ' ' << s.stalePackets << ' ' << s.ignoredPackets << ' '
        << s.conflicts << '\n';
    for (const std::string& event : coordinator.feed()) out << "event " << event << '\n';
    for (const std::string& conflict : coordinator.conflicts()) out << "conflict " << conflict << '\n';
    return out.str();
}

// Three reclaimers, five tasks, an outage, a fault and a 40 s link: the
// fleet tests' eventful scenario, with a restart wherever one is asked for.
std::unique_ptr<FleetSim> eventful(std::optional<TimeMs> restartAt = std::nullopt,
                                   TimeMs downFor = 0, Recovery recovery = Recovery::FromJournal,
                                   std::unique_ptr<JournalStore> journal = nullptr,
                                   JournalOptions options = {}, TimeMs runFor = 15 * kMinute,
                                   CoordinatorConfig config = {}) {
    NodeSpec cutOff = reclaimer("A1");
    cutOff.link.outages = {{kT0 + 30 * kSecond, kT0 + 150 * kSecond}};
    auto fleet = std::make_unique<FleetSim>(config, kT0, kTick, std::move(journal), options);
    fleet->addNode(cutOff);
    fleet->addNode(reclaimer("A2"));
    fleet->addNode(reclaimer("A3", 40 * kSecond));
    for (int i = 1; i <= 5; ++i) fleet->submitAt(kT0, makeTask("T-" + std::to_string(i)));
    fleet->submitAt(kT0 + 3 * kMinute, makeTask("T-6"));
    fleet->safeModeAt(kT0 + 20 * kSecond, "A2");
    if (restartAt) fleet->restartCoordinatorAt(*restartAt, downFor, recovery);
    fleet->runUntil(kT0 + runFor);
    return fleet;
}

JournalOptions compactAfter(std::size_t records) {
    JournalOptions options;
    options.compactAfterRecords = records;
    return options;
}

std::size_t recordsFor(const Coordinator& coordinator, const std::string& taskId) {
    std::size_t count = 0;
    for (const EventPacket& event : only<EventPacket>(coordinator.feed())) {
        if (event.taskId && *event.taskId == taskId) ++count;
    }
    return count;
}

// A small journal written by hand: one node, one task offered and accepted.
std::string smallJournal() {
    MemoryJournal store;
    JournaledCoordinator coordinator({}, store);
    StatusPacket status;
    status.timestamp = kT0;
    status.source = {"A1", Role::Node};
    status.seq = 1;
    status.link = LinkView::Connected;
    status.capabilities = {TaskAction::Capture};
    coordinator.receive(encode(status), kT0);
    coordinator.submit(makeTask("T-1"), kT0);
    coordinator.tick(kT0);
    AckPacket ack;
    ack.timestamp = kT0 + kSecond;
    ack.source = {"A1", Role::Node};
    ack.destination = kCoordinator;
    ack.seq = 2;
    ack.taskId = "T-1";
    coordinator.receive(encode(ack), kT0 + kSecond);
    coordinator.receive("not a packet", kT0 + kSecond);
    coordinator.tick(kT0 + 2 * kSecond);
    return store.bytes();
}

// --------------------------------------------------------------------------

void test_an_instant_restart_changes_nothing() {
    TEST("a coordinator restarted from its journal carries on as if it had never stopped");

    const auto unbroken = eventful();
    CHECK(unbroken->wireLog().size() > 100);

    // Restart it at instants that fall in every part of the run: before the
    // first offer, with offers in flight, with work active, during the
    // outage, after a fault, and once everything has settled.
    for (TimeMs at : {kT0, kT0 + kSecond, kT0 + 1500, kT0 + 25 * kSecond, kT0 + 61 * kSecond,
                      kT0 + 2 * kMinute, kT0 + 181 * kSecond, kT0 + 10 * kMinute}) {
        const auto restarted = eventful(at);
        CHECK_EQ(restarted->restarts().size(), std::size_t(1));
        CHECK(restarted->restarts()[0].ok);
        CHECK(restarted->wireLog() == unbroken->wireLog());
        CHECK(describe(restarted->coordinator()) == describe(unbroken->coordinator()));
    }
}

void test_without_a_journal_a_restart_loses_the_tasks() {
    TEST("a coordinator restarted from nothing forgets its tasks, and its nodes' work is a conflict");

    // This is the behaviour the journal exists to remove, kept as a test so
    // the reason for it stays on record.
    const auto fleet = eventful(kT0 + 25 * kSecond, 0, Recovery::FromNothing);
    // Only T-6, submitted after the restart, is known. T-1 to T-5 are gone.
    CHECK_EQ(fleet->coordinator().tasks().size(), std::size_t(1));
    for (int i = 1; i <= 5; ++i) CHECK(!fleet->coordinator().task("T-" + std::to_string(i)));
    CHECK(!fleet->coordinator().conflicts().empty());
    bool neverIssued = false;
    for (const std::string& conflict : fleet->coordinator().conflicts()) {
        if (conflict.find("never issued") != std::string::npos) neverIssued = true;
    }
    CHECK(neverIssued);
}

void test_downtime_loses_nothing_and_duplicates_nothing() {
    TEST("a coordinator down for two minutes mid-task comes back and settles every task once");

    const auto fleet = eventful(kT0 + 70 * kSecond, 2 * kMinute);
    const Coordinator& coordinator = fleet->coordinator();
    CHECK_EQ(fleet->restarts().size(), std::size_t(1));
    CHECK(fleet->restarts()[0].receives > 0);
    CHECK(coordinator.conflicts().empty());

    // T-6 was submitted while it was down, and was taken once it was up.
    CHECK_EQ(coordinator.tasks().size(), std::size_t(6));
    const FleetSummary summary = coordinator.summary();
    CHECK_EQ(summary.completed, 6);
    CHECK_EQ(summary.inDoubt + summary.active + summary.offered + summary.queued + summary.failed, 0);
    for (int i = 1; i <= 6; ++i) CHECK_EQ(recordsFor(coordinator, "T-" + std::to_string(i)), std::size_t(1));
    for (const std::string& text : fleet->wireLog()) {
        Packet packet;
        CHECK(decode(text, packet));
    }
    // And it ends with the same work done as the run with no restart.
    const auto unbroken = eventful();
    CHECK_EQ(coordinator.summary().processedKg, unbroken->coordinator().summary().processedKg);
}

void test_a_crash_between_deciding_and_sending() {
    TEST("offers journaled but never sent are recovered as lost offers, without a timer");

    MemoryJournal store;
    JournaledCoordinator live({}, store);
    StatusPacket status;
    status.timestamp = kT0;
    status.source = {"A1", Role::Node};
    status.seq = 1;
    status.link = LinkView::Connected;
    status.capabilities = {TaskAction::Capture};
    live.receive(encode(status), kT0);
    live.submit(makeTask("T-1"), kT0);
    const auto lost = only<AssignmentPacket>(packetsOf(live.tick(kT0)));
    CHECK_EQ(lost.size(), std::size_t(1));
    // ...and the coordinator dies before the offer leaves.

    JournalReplay replay;
    auto restored = JournaledCoordinator::restore({}, store, &replay);
    CHECK(restored.has_value());
    if (!restored) return;
    CHECK_EQ(replay.submits, std::size_t(1));
    CHECK(restored->coordinator().task("T-1")->phase == TaskPhase::Offered);

    // The node never saw it. Its next status, sent after the offer expired,
    // does not list the task, and that is evidence enough.
    status.timestamp = lost[0].acceptBy + 2 * kSecond;
    status.seq = 2;
    restored->receive(encode(status), status.timestamp);
    CHECK(restored->coordinator().task("T-1")->phase == TaskPhase::Queued);

    const auto again = only<AssignmentPacket>(packetsOf(restored->tick(status.timestamp)));
    CHECK_EQ(again.size(), std::size_t(1));
    if (again.size() == 1) {
        CHECK_EQ(again[0].destination, std::string("A1"));
        CHECK(again[0].seq > lost[0].seq);  // its numbering carried on; nothing is reused
    }
}

void test_a_torn_last_record_is_dropped() {
    TEST("a journal cut short anywhere restores to its last whole record");

    const std::string whole = smallJournal();
    const JournalReading reading = readJournal(whole);
    CHECK(reading.ok);
    CHECK(!reading.tornTail);
    CHECK_EQ(reading.records.size(), std::size_t(7));

    // Cut it at every byte. Each cut must restore, to however many records
    // were whole, and must leave the store ready for the next record.
    std::size_t wrong = 0;
    for (std::size_t cut = 0; cut <= whole.size(); ++cut) {
        MemoryJournal store;
        store.append(whole.substr(0, cut));
        JournalReplay replay;
        auto restored = JournaledCoordinator::restore({}, store, &replay);
        const JournalReading prefix = readJournal(whole.substr(0, cut));
        const std::size_t wholeRecords = prefix.records.empty() ? 0 : prefix.records.size() - 1;
        if (!restored || !prefix.ok || replay.records != wholeRecords ||
            store.bytes().size() != prefix.intactBytes ||
            replay.droppedTornTail != (cut != prefix.intactBytes)) {
            ++wrong;
            continue;
        }
        restored->tick(kT0 + kMinute);
        const JournalReading after = readJournal(store.bytes());
        if (!after.ok || after.tornTail) ++wrong;
    }
    CHECK_EQ(wrong, std::size_t(0));
}

void test_damage_is_not_replayed() {
    TEST("a damaged journal is refused, and left as it is");

    const std::string whole = smallJournal();
    const std::size_t third = whole.find("submit");
    CHECK(third != std::string::npos);

    const auto refuses = [](const std::string& bytes) {
        MemoryJournal store;
        store.append(bytes);
        JournalReplay replay;
        const bool restored = JournaledCoordinator::restore({}, store, &replay).has_value();
        return !restored && !replay.ok && !replay.error.empty() && store.bytes() == bytes;
    };

    std::string kind = whole;
    kind.replace(third, 6, "sbumit");
    CHECK(refuses(kind));

    std::string length = whole;
    const std::size_t lengthAt = whole.find(' ', whole.find(' ', third) + 1) + 1;
    length[lengthAt] = length[lengthAt] == '9' ? '1' : static_cast<char>(length[lengthAt] + 1);
    CHECK(refuses(length));

    CHECK(refuses("tick 0 0\n" + whole));            // does not open with begin
    CHECK(refuses(whole + whole));                   // a second begin
    CHECK(refuses(whole + "tick 5 3\nabc\n"));       // a tick with a payload
    CHECK(refuses(whole + std::string(80, 'x')));    // too long to be a header being written
    CHECK(refuses(whole + "nonsense"));              // not a kind, even cut short

    // A submit that does not hold a task.
    const std::string bad = "{\"kind\":\"nope\"}";
    CHECK(refuses(whole + "submit 0 " + std::to_string(bad.size()) + "\n" + bad + "\n"));
}

void test_a_different_configuration_does_not_restore() {
    TEST("a journal written under one configuration is not replayed under another");

    MemoryJournal store;
    store.append(smallJournal());
    CoordinatorConfig other;
    other.maxAttempts = 5;
    JournalReplay replay;
    CHECK(!JournaledCoordinator::restore(other, store, &replay).has_value());
    CHECK(replay.error.find("maxAttempts") != std::string::npos);

    CoordinatorConfig renamed;
    renamed.id = "backup-coordinator";
    CHECK(!JournaledCoordinator::restore(renamed, store, &replay).has_value());
    CHECK(replay.error.find("backup-coordinator") != std::string::npos);

    CHECK(JournaledCoordinator::restore({}, store, &replay).has_value());
    CHECK(replay.ok);
}

void test_an_unwritable_journal_stops_the_coordinator() {
    TEST("an input the journal cannot take is not acted on");

    MemoryJournal store;
    JournaledCoordinator coordinator({}, store);
    StatusPacket status;
    status.timestamp = kT0;
    status.source = {"A1", Role::Node};
    status.seq = 1;
    status.link = LinkView::Connected;
    status.capabilities = {TaskAction::Capture};
    coordinator.receive(encode(status), kT0);
    CHECK(coordinator.submit(makeTask("T-1"), kT0));

    store.refuseWrites = true;
    CHECK(!coordinator.submit(makeTask("T-2"), kT0));
    CHECK(coordinator.tick(kT0).empty());  // no heartbeat, no offer
    coordinator.receive(encode(status), kT0 + kSecond);
    CHECK_EQ(coordinator.unrecorded(), std::uint64_t(3));
    CHECK(!coordinator.coordinator().task("T-2").has_value());
    CHECK(coordinator.coordinator().task("T-1")->phase == TaskPhase::Queued);

    // So what the journal holds is exactly what the coordinator did.
    store.refuseWrites = false;
    auto restored = JournaledCoordinator::restore({}, store);
    CHECK(restored.has_value());
    if (restored) CHECK(describe(restored->coordinator()) == describe(coordinator.coordinator()));

    // Once the journal takes writes again, it carries on.
    CHECK(!coordinator.tick(kT0 + kSecond).empty());
}

void test_a_journal_is_otf1_and_says_what_it_holds() {
    TEST("a submitted task is journaled as OTF-1, and a malformed packet is replayed as one");

    const JournalReading reading = readJournal(smallJournal());
    CHECK(reading.ok);
    CHECK(reading.records[0].kind == JournalRecord::Kind::Begin);
    CHECK_EQ(reading.records[0].payload, describeConfig({}));
    CHECK(reading.records[2].kind == JournalRecord::Kind::Submit);
    Packet packet;
    CHECK(decode(reading.records[2].payload, packet));
    const AssignmentPacket* wrapper = std::get_if<AssignmentPacket>(&packet);
    CHECK(wrapper != nullptr && wrapper->task.id == "T-1" && wrapper->destination == kCoordinator);
    CHECK(wrapper != nullptr && wrapper->task.target && wrapper->task.target->massKg == 5.2);

    MemoryJournal store;
    store.append(smallJournal());
    auto restored = JournaledCoordinator::restore({}, store);
    CHECK(restored.has_value());
    if (restored) {
        CHECK_EQ(restored->coordinator().summary().malformedPackets, std::uint64_t(1));
        CHECK(restored->coordinator().task("T-1")->phase == TaskPhase::Active);
    }
}

void test_a_file_journal_outlives_the_coordinator() {
    TEST("a journal kept in a file survives a restart, and anyone can rebuild from it");

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                       ("starlifter-journal-test-" + std::to_string(stamp) + ".journal");
    std::error_code ignored;
    std::filesystem::remove(path, ignored);

    // Each journal below is closed before the next one opens the file, as it
    // would be across a real restart (and as Windows needs).
    std::string expected;
    {
        const auto fleet = eventful(kT0 + 70 * kSecond, 30 * kSecond, Recovery::FromJournal,
                                    std::make_unique<FileJournal>(path.string()));
        CHECK(fleet->restarts().size() == 1 && fleet->restarts()[0].ok);
        CHECK(fleet->coordinator().conflicts().empty());
        CHECK_EQ(fleet->coordinator().summary().completed, 6);
        expected = describe(fleet->coordinator());
    }

    // A second reader, from the file alone, arrives at the same coordinator.
    JournalReplay replay;
    {
        FileJournal reader(path.string());
        auto rebuilt = JournaledCoordinator::restore({}, reader, &replay);
        CHECK(rebuilt.has_value());
        if (rebuilt) CHECK(describe(rebuilt->coordinator()) == expected);
        // The run's 1,800 ticks were compacted into a snapshot along the way.
        CHECK(replay.fromSnapshot);
        CHECK(replay.ticks < 1000);
    }

    // A crash mid-write leaves a record cut short. Restoring cuts it off the
    // file, and what follows is readable.
    {
        std::FILE* file = std::fopen(path.string().c_str(), "ab");
        CHECK(file != nullptr);
        if (file != nullptr) {
            std::fputs("receive 1739887500000 400\n{\"kind\":\"stat", file);
            std::fclose(file);
        }
    }
    {
        FileJournal again(path.string());
        auto afterCrash = JournaledCoordinator::restore({}, again, &replay);
        CHECK(afterCrash.has_value() && replay.droppedTornTail);
        if (afterCrash) {
            afterCrash->tick(kT0 + 16 * kMinute);
            std::string bytes;
            CHECK(again.read(bytes));
            const JournalReading reading = readJournal(bytes);
            CHECK(reading.ok && !reading.tornTail);
        }
    }

    // A file that does not exist yet is an empty journal.
    FileJournal fresh((path.string() + ".none"));
    CHECK(JournaledCoordinator::restore({}, fresh).has_value());

    std::filesystem::remove(path, ignored);
}

void test_a_compacted_journal_restores_the_same_coordinator() {
    TEST("a coordinator restarted from a compacted journal is the one the full history gives");

    JournalOptions never = compactAfter(0);
    const auto unbroken = eventful(std::nullopt, 0, Recovery::FromJournal, nullptr, never);

    // Compact after every record, after a handful, and after many. Restart
    // at instants across the run. Each run must still be the unbroken one.
    std::size_t wrong = 0;
    std::uint64_t compactions = 0;
    for (std::size_t every : {std::size_t(1), std::size_t(7), std::size_t(100), std::size_t(1000)}) {
        for (TimeMs at : {kT0 + 1500, kT0 + 61 * kSecond, kT0 + 181 * kSecond, kT0 + 10 * kMinute}) {
            const auto restarted = eventful(at, 0, Recovery::FromJournal, nullptr, compactAfter(every));
            if (restarted->wireLog() != unbroken->wireLog() ||
                describe(restarted->coordinator()) != describe(unbroken->coordinator()) ||
                restarted->restarts().size() != 1 || !restarted->restarts()[0].ok) {
                ++wrong;
            }
            compactions += restarted->journaledCoordinator().compactions();
        }
    }
    CHECK_EQ(wrong, std::size_t(0));
    CHECK(compactions > 100);

    // And with two minutes down, compacting all the while.
    const auto down = eventful(kT0 + 70 * kSecond, 2 * kMinute, Recovery::FromJournal, nullptr,
                               compactAfter(7));
    const auto downFull = eventful(kT0 + 70 * kSecond, 2 * kMinute, Recovery::FromJournal, nullptr,
                                   never);
    CHECK(down->restarts()[0].fromSnapshot);
    CHECK(!downFull->restarts()[0].fromSnapshot);
    CHECK(down->wireLog() == downFull->wireLog());
    CHECK(describe(down->coordinator()) == describe(downFull->coordinator()));
}

void test_the_journal_stays_short() {
    TEST("a compacted journal stays short however long the coordinator runs");

    JournalOptions never = compactAfter(0);
    std::size_t full30 = 0;
    std::size_t full120 = 0;
    std::size_t compacted30 = 0;
    std::size_t compacted120 = 0;
    {
        auto store = std::make_unique<MemoryJournal>();
        const MemoryJournal* journal = store.get();
        const auto fleet = eventful(std::nullopt, 0, Recovery::FromJournal, std::move(store), never,
                                    30 * kMinute);
        full30 = journal->bytes().size();
    }
    {
        auto store = std::make_unique<MemoryJournal>();
        const MemoryJournal* journal = store.get();
        const auto fleet = eventful(std::nullopt, 0, Recovery::FromJournal, std::move(store), never,
                                    120 * kMinute);
        full120 = journal->bytes().size();
    }
    {
        auto store = std::make_unique<MemoryJournal>();
        const MemoryJournal* journal = store.get();
        const auto fleet = eventful(std::nullopt, 0, Recovery::FromJournal, std::move(store), {},
                                    30 * kMinute);
        compacted30 = journal->bytes().size();
    }
    {
        auto store = std::make_unique<MemoryJournal>();
        const MemoryJournal* journal = store.get();
        const auto fleet = eventful(std::nullopt, 0, Recovery::FromJournal, std::move(store), {},
                                    120 * kMinute);
        compacted120 = journal->bytes().size();
        CHECK(fleet->journaledCoordinator().recordsSinceCompaction() < 1000);
    }
    // Uncompacted, four times the run is about four times the journal.
    CHECK(full120 > 3 * full30);
    // Compacted, it is bounded by the records between compactions, plus the
    // state, which here stops growing once the work is done.
    CHECK(compacted120 < full30);
    CHECK(compacted120 < 2 * compacted30 + 1);
    CHECK(compacted120 * 10 < full120);
}

void test_a_state_round_trips_exactly() {
    TEST("a coordinator's saved state loads back exactly, and damaged state is refused");

    const auto fleet = eventful(std::nullopt, 0, Recovery::FromJournal, nullptr, compactAfter(0),
                                4 * kMinute);
    const Coordinator& original = fleet->coordinator();
    const std::string saved = original.saveState();

    Coordinator loaded;
    std::string why;
    CHECK(loaded.loadState(saved, &why));
    CHECK_EQ(loaded.saveState(), saved);
    CHECK(describe(loaded) == describe(original));

    // From here on the two must behave identically.
    Coordinator copy = original;
    bool same = true;
    for (TimeMs t = fleet->now(); t < fleet->now() + 2 * kMinute; t += kTick) {
        if (packetsOf(loaded.tick(t)) != packetsOf(copy.tick(t))) same = false;
    }
    CHECK(same);

    // Cut short anywhere, or with a field changed to nonsense, it is refused
    // and the coordinator loading it is left as it was.
    Coordinator target;
    target.submit(makeTask("T-keep"));
    const std::string before = target.saveState();
    std::size_t accepted = 0;
    for (std::size_t cut = 0; cut < saved.size(); cut += 7) {
        if (target.loadState(saved.substr(0, cut))) ++accepted;
    }
    CHECK_EQ(accepted, std::size_t(0));
    CHECK_EQ(target.saveState(), before);
    CHECK(!target.loadState(saved + "extra\n", &why));
    const std::string body = saved.substr(saved.find('\n') + 1);
    CHECK(!target.loadState("starlifter-coordinator-state 3\n" + body, &why));
    std::string badEnum = saved;
    const std::size_t firstNode = badEnum.find('\n', badEnum.find('\n', badEnum.find('\n') + 1) + 1) + 1;
    const std::size_t typeAt = badEnum.find(' ', firstNode) + 1;  // the first node's type
    badEnum[typeAt] = '9';
    CHECK(!target.loadState(badEnum, &why));
    CHECK(why.find("node type") != std::string::npos);
    CHECK_EQ(target.saveState(), before);
}

void test_a_failed_compaction_keeps_the_old_journal() {
    TEST("a compaction that cannot be written leaves the old journal whole, and a half-written one is ignored");

    MemoryJournal store;
    JournaledCoordinator coordinator({}, store, compactAfter(0));
    coordinator.submit(makeTask("T-1"), kT0);
    for (int i = 0; i < 5; ++i) coordinator.tick(kT0 + i * kTick);
    const std::string before = store.bytes();

    store.refuseWrites = true;
    CHECK(!coordinator.compact(kT0 + 3 * kSecond));
    CHECK_EQ(coordinator.compactionFailures(), std::uint64_t(1));
    store.refuseWrites = false;
    CHECK(store.bytes() == before);
    auto restored = JournaledCoordinator::restore({}, store);
    CHECK(restored.has_value());
    if (restored) CHECK(describe(restored->coordinator()) == describe(coordinator.coordinator()));

    CHECK(coordinator.compact(kT0 + 3 * kSecond));
    const JournalReading reading = readJournal(store.bytes());
    CHECK(reading.ok && reading.records.size() == 2);
    CHECK(reading.records.size() == 2 && reading.records[1].kind == JournalRecord::Kind::Snapshot);

    // A file compaction that died before its rename leaves a .compacting
    // file beside the journal. The journal itself is untouched, and the next
    // compaction writes over the leftover.
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                       ("starlifter-compact-test-" + std::to_string(stamp) + ".journal");
    std::error_code ignored;
    {
        FileJournal file(path.string());
        JournaledCoordinator onDisk({}, file, compactAfter(0));
        onDisk.submit(makeTask("T-1"), kT0);
        onDisk.tick(kT0);
        std::FILE* leftover = std::fopen((path.string() + ".compacting").c_str(), "wb");
        CHECK(leftover != nullptr);
        if (leftover != nullptr) {
            std::fputs("begin 0 3\nhal", leftover);
            std::fclose(leftover);
        }
    }
    {
        FileJournal file(path.string());
        JournalReplay replay;
        auto again = JournaledCoordinator::restore({}, file, &replay, compactAfter(0));
        CHECK(again.has_value() && replay.submits == 1 && !replay.fromSnapshot);
        if (again) {
            CHECK(again->compact(kT0 + kSecond));
            CHECK(!std::filesystem::exists(path.string() + ".compacting"));
            again->tick(kT0 + 2 * kSecond);
        }
    }
    {
        FileJournal file(path.string());
        JournalReplay replay;
        auto third = JournaledCoordinator::restore({}, file, &replay);
        CHECK(third.has_value() && replay.fromSnapshot && replay.ticks == 1);
        if (third) CHECK(third->coordinator().task("T-1").has_value());
    }
    std::filesystem::remove(path, ignored);
    std::filesystem::remove(path.string() + ".compacting", ignored);
}

void test_a_snapshot_out_of_place_is_refused() {
    TEST("a snapshot is accepted only straight after begin, and only if it loads");

    MemoryJournal store;
    JournaledCoordinator coordinator({}, store, compactAfter(0));
    coordinator.submit(makeTask("T-1"), kT0);
    coordinator.tick(kT0);
    CHECK(coordinator.compact(kT0));
    const std::string compacted = store.bytes();
    const JournalReading reading = readJournal(compacted);
    CHECK(reading.ok && reading.records.size() == 2);
    if (!reading.ok || reading.records.size() != 2) return;

    const std::string begin = encodeRecord(reading.records[0]);
    const std::string snapshot = encodeRecord(reading.records[1]);
    const std::string tick = encodeRecord({JournalRecord::Kind::Tick, kT0 + kSecond, ""});

    const auto refuses = [](const std::string& bytes) {
        MemoryJournal damaged;
        damaged.append(bytes);
        JournalReplay replay;
        return !JournaledCoordinator::restore({}, damaged, &replay).has_value() && !replay.error.empty();
    };
    CHECK(!refuses(begin + snapshot + tick));
    CHECK(refuses(begin + tick + snapshot));
    CHECK(refuses(begin + snapshot + snapshot));
    // A restored coordinator keeps counting from where the journal stands:
    // the records it replayed count toward the next compaction.
    {
        MemoryJournal counted;
        {
            JournaledCoordinator first({}, counted, compactAfter(10));
            for (int i = 0; i < 6; ++i) first.tick(kT0 + i * kTick);
            CHECK_EQ(first.compactions(), std::uint64_t(0));
        }
        auto second = JournaledCoordinator::restore({}, counted, nullptr, compactAfter(10));
        CHECK(second.has_value());
        if (second) {
            CHECK_EQ(second->recordsSinceCompaction(), std::size_t(6));
            for (int i = 6; i < 9; ++i) second->tick(kT0 + i * kTick);
            CHECK_EQ(second->compactions(), std::uint64_t(0));
            second->tick(kT0 + 9 * kTick);
            CHECK_EQ(second->compactions(), std::uint64_t(1));
            CHECK_EQ(second->recordsSinceCompaction(), std::size_t(0));
        }
    }

    JournalRecord broken = reading.records[1];
    broken.payload = broken.payload.substr(0, broken.payload.size() / 2);
    CHECK(refuses(begin + encodeRecord(broken)));
}

CoordinatorConfig retireAfter(TimeMs after) {
    CoordinatorConfig config;
    config.retireFinishedAfterMs = after;
    return config;
}

void test_retiring_changes_nothing_on_the_wire() {
    TEST("retiring finished tasks changes nothing sent, and a restart retires them just the same");

    const JournalOptions never = compactAfter(0);
    const auto keeping = eventful(std::nullopt, 0, Recovery::FromJournal, nullptr, never,
                                  15 * kMinute, retireAfter(0));
    const auto retiring = eventful(std::nullopt, 0, Recovery::FromJournal, nullptr, never,
                                   15 * kMinute, retireAfter(kMinute));
    CHECK(retiring->wireLog() == keeping->wireLog());
    CHECK(retiring->coordinator().feed() == keeping->coordinator().feed());
    CHECK(retiring->coordinator().summary().retired > 0);
    CHECK_EQ(retiring->coordinator().summary().completed,
             keeping->coordinator().summary().completed);
    CHECK(retiring->coordinator().tasks().size() < keeping->coordinator().tasks().size());

    // Restarted at instants across the run, from a full journal or a compacted
    // one, it is the coordinator that never stopped: same packets, same state.
    std::size_t wrong = 0;
    for (std::size_t every : {std::size_t(0), std::size_t(7)}) {
        for (TimeMs at : {kT0 + 61 * kSecond, kT0 + 181 * kSecond, kT0 + 10 * kMinute}) {
            const auto restarted = eventful(at, 0, Recovery::FromJournal, nullptr,
                                            compactAfter(every), 15 * kMinute,
                                            retireAfter(kMinute));
            if (restarted->wireLog() != retiring->wireLog() ||
                restarted->coordinator().saveState() != retiring->coordinator().saveState()) {
                ++wrong;
            }
        }
    }
    CHECK_EQ(wrong, std::size_t(0));
}

void test_retiring_is_part_of_the_configuration() {
    TEST("a journal is refused under another retiring time; one from before retiring restores");

    MemoryJournal store;
    {
        JournaledCoordinator coordinator(retireAfter(kMinute), store);
        coordinator.submit(makeTask("T-1"), kT0);
    }
    JournalReplay replay;
    CHECK(!JournaledCoordinator::restore(retireAfter(2 * kMinute), store, &replay).has_value());
    CHECK(replay.error.find("retireFinishedAfterMs") != std::string::npos);
    CHECK(JournaledCoordinator::restore(retireAfter(kMinute), store).has_value());
    // Turning retiring off leaves this coordinator's description a line short.
    JournalReplay off;
    CHECK(!JournaledCoordinator::restore(retireAfter(0), store, &off).has_value());
    CHECK(off.error.find("retireFinishedAfterMs") != std::string::npos);

    // A journal written before retiring existed has no retiring line. Under
    // retireFinishedAfterMs = 0 it is the same configuration, so it restores.
    MemoryJournal old;
    {
        JournaledCoordinator coordinator(retireAfter(0), old);
        coordinator.submit(makeTask("T-1"), kT0);
    }
    CHECK(old.bytes().find("retireFinishedAfterMs") == std::string::npos);
    CHECK(JournaledCoordinator::restore(retireAfter(0), old).has_value());
    // The default retires after an hour, which that journal never did. Its
    // description is a line shorter, and the refusal still names the line.
    JournalReplay shorter;
    CHECK(!JournaledCoordinator::restore(CoordinatorConfig{}, old, &shorter).has_value());
    CHECK(shorter.error.find("retireFinishedAfterMs") != std::string::npos);
}

void test_a_long_run_keeps_only_unfinished_work() {
    TEST("over hours of steady work, the coordinator holds only recent and unfinished tasks");

    // One reclaimer, a new task every two minutes for four hours.
    const auto run = [](TimeMs retire) {
        auto fleet = std::make_unique<FleetSim>(retireAfter(retire), kT0, kTick);
        fleet->addNode(reclaimer("A1"));
        for (int i = 0; i < 120; ++i) {
            fleet->submitAt(kT0 + i * 2 * kMinute, makeTask("T-" + std::to_string(i)));
        }
        fleet->runUntil(kT0 + 4 * 60 * kMinute + 5 * kMinute);
        return fleet;
    };
    const auto keeping = run(0);
    const auto retiring = run(10 * kMinute);

    const FleetSummary kept = keeping->coordinator().summary();
    const FleetSummary let = retiring->coordinator().summary();
    CHECK_EQ(kept.completed, 120);
    CHECK_EQ(let.completed, 120);
    CHECK_EQ(keeping->coordinator().tasks().size(), std::size_t(120));
    CHECK(retiring->coordinator().tasks().size() <= 6);  // the last ten minutes' worth
    CHECK(retiring->wireLog() == keeping->wireLog());

    // What is left growing is the public record and one id per task.
    const std::size_t keptBytes = keeping->coordinator().saveState().size();
    const std::size_t letBytes = retiring->coordinator().saveState().size();
    std::size_t feedBytes = 0;
    for (const std::string& event : retiring->coordinator().feed()) feedBytes += event.size();
    CHECK(letBytes * 10 < keptBytes * 7);
    CHECK(letBytes < feedBytes + 120 * 40 + 4000);
}

}  // namespace

void runJournalTests() {
    std::printf("journal\n");
    test_an_instant_restart_changes_nothing();
    test_without_a_journal_a_restart_loses_the_tasks();
    test_downtime_loses_nothing_and_duplicates_nothing();
    test_a_crash_between_deciding_and_sending();
    test_a_torn_last_record_is_dropped();
    test_damage_is_not_replayed();
    test_a_different_configuration_does_not_restore();
    test_an_unwritable_journal_stops_the_coordinator();
    test_a_journal_is_otf1_and_says_what_it_holds();
    test_a_file_journal_outlives_the_coordinator();
    test_a_compacted_journal_restores_the_same_coordinator();
    test_the_journal_stays_short();
    test_a_state_round_trips_exactly();
    test_a_failed_compaction_keeps_the_old_journal();
    test_a_snapshot_out_of_place_is_refused();
    test_retiring_changes_nothing_on_the_wire();
    test_retiring_is_part_of_the_configuration();
    test_a_long_run_keeps_only_unfinished_work();
}
