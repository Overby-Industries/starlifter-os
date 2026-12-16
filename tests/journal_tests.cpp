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
                                   std::unique_ptr<JournalStore> journal = nullptr) {
    NodeSpec cutOff = reclaimer("A1");
    cutOff.link.outages = {{kT0 + 30 * kSecond, kT0 + 150 * kSecond}};
    auto fleet = std::make_unique<FleetSim>(CoordinatorConfig{}, kT0, kTick, std::move(journal));
    fleet->addNode(cutOff);
    fleet->addNode(reclaimer("A2"));
    fleet->addNode(reclaimer("A3", 40 * kSecond));
    for (int i = 1; i <= 5; ++i) fleet->submitAt(kT0, makeTask("T-" + std::to_string(i)));
    fleet->submitAt(kT0 + 3 * kMinute, makeTask("T-6"));
    fleet->safeModeAt(kT0 + 20 * kSecond, "A2");
    if (restartAt) fleet->restartCoordinatorAt(*restartAt, downFor, recovery);
    fleet->runUntil(kT0 + 15 * kMinute);
    return fleet;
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
        CHECK(replay.ticks > 1000);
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
}
