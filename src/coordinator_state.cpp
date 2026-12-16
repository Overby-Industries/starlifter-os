// Saving and loading a Coordinator's whole state.
//
// The format is a run of space-separated fields, in a fixed order, with a
// version line first. Every field is an exact copy of what the coordinator
// holds: integers as decimal, doubles as the 64 bits that make them up (so
// nothing is lost to rounding, whatever the locale), strings with their
// length in front (so they may hold spaces, newlines or anything else), and
// a task as the OTF-1 that carries it. Nothing in here formats or parses a
// timestamp: every time is the integer the coordinator holds.

#include <cstring>
#include <limits>
#include <string>

#include "starlifter/coordinator.hpp"

namespace starlifter {

namespace {

// Version 2 added when each task finished and the retired tasks. Version 1
// is still read: it came from a coordinator that never retired anything.
constexpr const char* kStateFormat = "starlifter-coordinator-state 2";
constexpr const char* kStateFormatV1 = "starlifter-coordinator-state 1";

class Writer {
public:
    void integer(long long value) { out_ += std::to_string(value) + ' '; }
    void unsignedInteger(unsigned long long value) { out_ += std::to_string(value) + ' '; }
    void flag(bool value) { out_ += value ? "1 " : "0 "; }
    void real(double value) {
        unsigned long long bits = 0;
        static_assert(sizeof bits == sizeof value, "a double is 64 bits");
        std::memcpy(&bits, &value, sizeof bits);
        unsignedInteger(bits);
    }
    void text(const std::string& value) {
        out_ += std::to_string(value.size()) + ':' + value + ' ';
    }
    template <typename E>
    void enumerated(E value) { integer(static_cast<long long>(value)); }
    void optionalReal(const std::optional<double>& value) {
        flag(value.has_value());
        if (value) real(*value);
    }
    void newline() {
        if (!out_.empty() && out_.back() == ' ') out_.back() = '\n';
    }

    std::string out_;
};

class Reader {
public:
    explicit Reader(const std::string& in) : in_(in) {}

    bool failed() const { return !error_.empty(); }
    const std::string& error() const { return error_; }
    bool atEnd() const { return pos_ == in_.size(); }

    long long integer(const char* what, long long low = std::numeric_limits<long long>::min(),
                      long long high = std::numeric_limits<long long>::max()) {
        const std::string token = next(what);
        if (failed()) return 0;
        std::size_t used = 0;
        long long value = 0;
        try {
            value = std::stoll(token, &used);
        } catch (...) {
            used = 0;
        }
        if (used != token.size() || token.empty() || value < low || value > high) {
            fail(std::string(what) + " is not a number in range");
            return 0;
        }
        return value;
    }

    unsigned long long unsignedInteger(const char* what) {
        const std::string token = next(what);
        if (failed()) return 0;
        std::size_t used = 0;
        unsigned long long value = 0;
        try {
            value = std::stoull(token, &used);
        } catch (...) {
            used = 0;
        }
        if (used != token.size() || token.empty() || token[0] == '-') {
            fail(std::string(what) + " is not a number");
            return 0;
        }
        return value;
    }

    bool flag(const char* what) { return integer(what, 0, 1) == 1; }

    double real(const char* what) {
        const unsigned long long bits = unsignedInteger(what);
        double value = 0.0;
        std::memcpy(&value, &bits, sizeof value);
        return value;
    }

    std::optional<double> optionalReal(const char* what) {
        if (!flag(what)) return std::nullopt;
        return real(what);
    }

    std::size_t count(const char* what) {
        // No list in a coordinator is longer than the text describing it.
        return static_cast<std::size_t>(integer(what, 0, static_cast<long long>(in_.size())));
    }

    template <typename E>
    E enumerated(const char* what, int values) {
        return static_cast<E>(integer(what, 0, values - 1));
    }

    std::string text(const char* what) {
        if (failed()) return {};
        const std::size_t colon = in_.find(':', pos_);
        if (colon == std::string::npos || colon == pos_ || colon - pos_ > 12) {
            fail(std::string(what) + " has no length");
            return {};
        }
        for (std::size_t i = pos_; i < colon; ++i) {
            if (in_[i] < '0' || in_[i] > '9') {
                fail(std::string(what) + " has no length");
                return {};
            }
        }
        const std::size_t length = std::stoull(in_.substr(pos_, colon - pos_));
        const std::size_t start = colon + 1;
        if (length > in_.size() - start || start + length >= in_.size() ||
            !isSeparator(in_[start + length])) {
            fail(std::string(what) + " is cut short");
            return {};
        }
        pos_ = start + length + 1;
        return in_.substr(start, length);
    }

    void fail(const std::string& why) {
        if (error_.empty()) error_ = why + " (at byte " + std::to_string(pos_) + ")";
    }

private:
    static bool isSeparator(char c) { return c == ' ' || c == '\n'; }

    std::string next(const char* what) {
        if (failed()) return {};
        std::size_t end = pos_;
        while (end < in_.size() && !isSeparator(in_[end])) ++end;
        if (end == pos_ || end == in_.size()) {
            fail(std::string("the state ends before ") + what);
            return {};
        }
        std::string token = in_.substr(pos_, end - pos_);
        pos_ = end + 1;
        return token;
    }

    const std::string& in_;
    std::size_t pos_ = 0;
    std::string error_;
};

void writeLocation(Writer& w, const Location& location) {
    w.enumerated(location.zone);
    w.optionalReal(location.altitudeKm);
    w.optionalReal(location.inclinationDeg);
}

Location readLocation(Reader& r) {
    Location location;
    location.zone = r.enumerated<Zone>("a zone", 7);
    location.altitudeKm = r.optionalReal("an altitude");
    location.inclinationDeg = r.optionalReal("an inclination");
    return location;
}

void writeActions(Writer& w, const std::vector<TaskAction>& actions) {
    w.unsignedInteger(actions.size());
    for (TaskAction action : actions) w.enumerated(action);
}

std::vector<TaskAction> readActions(Reader& r) {
    std::vector<TaskAction> actions(r.count("a number of capabilities"));
    for (TaskAction& action : actions) action = r.enumerated<TaskAction>("a capability", 6);
    return actions;
}

void writeStrings(Writer& w, const std::vector<std::string>& values) {
    w.unsignedInteger(values.size());
    for (const std::string& value : values) w.text(value);
}

std::vector<std::string> readStrings(Reader& r, const char* what) {
    std::vector<std::string> values(r.count(what));
    for (std::string& value : values) value = r.text(what);
    return values;
}

// A task travels as OTF-1, in an assignment addressed to the coordinator
// itself, exactly as the journal's submit records carry one. If OTF-1's Task
// gains a field, the state keeps it without a change here.
std::string encodeTask(const std::string& coordinatorId, const Task& task) {
    AssignmentPacket wrapper;
    wrapper.source = {coordinatorId, Role::Coordinator};
    wrapper.destination = coordinatorId;
    wrapper.task = task;
    return encode(wrapper);
}

bool decodeTask(const std::string& text, Task& out) {
    Packet packet;
    if (!decode(text, packet)) return false;
    const AssignmentPacket* wrapper = std::get_if<AssignmentPacket>(&packet);
    if (wrapper == nullptr) return false;
    out = wrapper->task;
    return true;
}

}  // namespace

std::string Coordinator::saveState() const {
    Writer w;
    w.out_ = std::string(kStateFormat) + '\n';

    w.unsignedInteger(seq_);
    w.flag(lastHeartbeatAt_.has_value());
    w.integer(lastHeartbeatAt_.value_or(0));
    w.newline();

    w.unsignedInteger(nodes_.size());
    w.newline();
    for (const auto& entry : nodes_) {
        const NodeRecord& node = entry.second;
        const NodeView& view = node.view;
        w.text(view.id);
        w.enumerated(view.type);
        w.enumerated(view.mode);
        w.enumerated(view.link);
        w.text(view.phase);
        writeLocation(w, view.location);
        writeActions(w, view.capabilities);
        w.enumerated(view.contact);
        w.integer(view.lastHeardAt);
        w.integer(view.linkDelayMs);
        w.text(view.assignedTaskId);
        w.integer(node.latest.timestamp);
        w.unsignedInteger(node.latest.seq);
        w.flag(node.reportsActiveTask);
        w.flag(node.awaitingStatus);
        w.integer(node.lastOfferedAt);
        w.newline();
    }

    w.unsignedInteger(tasks_.size());
    w.newline();
    for (const TaskRecord& task : tasks_) {
        w.text(encodeTask(config_.id, task.task));
        w.enumerated(task.phase);
        w.text(task.nodeId);
        w.integer(task.acceptBy);
        w.integer(task.attempts);
        writeStrings(w, task.excluded);
        w.integer(task.finishedAt);
        w.newline();
    }

    writeStrings(w, feed_);
    w.newline();
    writeStrings(w, std::vector<std::string>(recordedEvents_.begin(), recordedEvents_.end()));
    w.newline();
    writeStrings(w, std::vector<std::string>(conflicts_.begin(), conflicts_.end()));
    w.newline();

    w.real(processedKg_);
    w.real(odciKg_);
    w.unsignedInteger(malformed_);
    w.unsignedInteger(stale_);
    w.unsignedInteger(ignored_);
    w.newline();

    writeStrings(w, std::vector<std::string>(retired_.begin(), retired_.end()));
    w.integer(retiredCompleted_);
    w.integer(retiredFailed_);
    w.newline();
    return w.out_;
}

bool Coordinator::loadState(const std::string& text, std::string* error) {
    const auto refuse = [&](const std::string& why) {
        if (error != nullptr) *error = why;
        return false;
    };
    const auto startsWith = [&](const char* format) {
        const std::string header = std::string(format) + '\n';
        return text.compare(0, header.size(), header) == 0;
    };
    int version = 0;
    if (startsWith(kStateFormat)) version = 2;
    else if (startsWith(kStateFormatV1)) version = 1;
    else return refuse("not a coordinator state this version saved");
    const std::string body = text.substr(text.find('\n') + 1);
    Reader r(body);

    // Build the new state to one side, so a failure leaves this one as it was.
    Coordinator loaded(config_);
    loaded.seq_ = r.unsignedInteger("the sequence number");
    const bool heartbeat = r.flag("whether a heartbeat was sent");
    const TimeMs lastHeartbeat = r.integer("the last heartbeat");
    if (heartbeat) loaded.lastHeartbeatAt_ = lastHeartbeat;

    const std::size_t nodes = r.count("the number of nodes");
    for (std::size_t i = 0; i < nodes && !r.failed(); ++i) {
        NodeRecord node;
        NodeView& view = node.view;
        view.id = r.text("a node id");
        view.type = r.enumerated<NodeType>("a node type", 4);
        view.mode = r.enumerated<Mode>("a mode", 3);
        view.link = r.enumerated<LinkView>("a link view", 2);
        view.phase = r.text("a phase");
        view.location = readLocation(r);
        view.capabilities = readActions(r);
        view.contact = r.enumerated<Contact>("a contact state", 2);
        view.lastHeardAt = r.integer("when a node was last heard");
        view.linkDelayMs = r.integer("a link delay");
        view.assignedTaskId = r.text("an assigned task");
        node.latest.timestamp = r.integer("a node's latest timestamp");
        node.latest.seq = r.unsignedInteger("a node's latest sequence number");
        node.reportsActiveTask = r.flag("whether a node reports a task");
        node.awaitingStatus = r.flag("whether a node is awaited");
        node.lastOfferedAt = r.integer("when a node was last offered work");
        if (!r.failed() && !loaded.nodes_.emplace(view.id, node).second) {
            r.fail("node " + view.id + " appears twice");
        }
    }

    const std::size_t tasks = r.count("the number of tasks");
    for (std::size_t i = 0; i < tasks && !r.failed(); ++i) {
        TaskRecord task;
        if (!decodeTask(r.text("a task"), task.task) && !r.failed()) {
            r.fail("a task that is not OTF-1");
        }
        // Stored phases are never InDoubt: that is worked out when asked.
        task.phase = r.enumerated<TaskPhase>("a task phase", 6);
        if (task.phase == TaskPhase::InDoubt) r.fail("a stored task in doubt");
        task.nodeId = r.text("a task's node");
        task.acceptBy = r.integer("an offer deadline");
        task.attempts = static_cast<int>(r.integer("a number of attempts", 0, 1 << 30));
        task.excluded = readStrings(r, "an excluded node");
        if (version >= 2) task.finishedAt = r.integer("when a task finished");
        if (!r.failed() && !loaded.taskIndex_.emplace(task.task.id, loaded.tasks_.size()).second) {
            r.fail("task " + task.task.id + " appears twice");
        }
        loaded.tasks_.push_back(std::move(task));
    }

    loaded.feed_ = readStrings(r, "an event");
    for (std::string& event : readStrings(r, "a recorded event")) {
        loaded.recordedEvents_.insert(std::move(event));
    }
    for (std::string& conflict : readStrings(r, "a conflict")) {
        loaded.conflicts_.insert(std::move(conflict));
    }

    loaded.processedKg_ = r.real("the mass processed");
    loaded.odciKg_ = r.real("the ODCI mass");
    loaded.malformed_ = r.unsignedInteger("the malformed count");
    loaded.stale_ = r.unsignedInteger("the stale count");
    loaded.ignored_ = r.unsignedInteger("the ignored count");

    if (version >= 2) {
        for (std::string& id : readStrings(r, "a retired task")) {
            if (!r.failed() && loaded.taskIndex_.count(id) != 0) {
                r.fail("task " + id + " is both retired and kept");
            }
            loaded.retired_.insert(std::move(id));
        }
        loaded.retiredCompleted_ =
            static_cast<int>(r.integer("the retired completed count", 0, 1 << 30));
        loaded.retiredFailed_ = static_cast<int>(r.integer("the retired failed count", 0, 1 << 30));
        if (!r.failed() && static_cast<std::size_t>(loaded.retiredCompleted_) +
                                   static_cast<std::size_t>(loaded.retiredFailed_) !=
                               loaded.retired_.size()) {
            r.fail("retired counts that do not match the retired tasks");
        }
    }

    if (r.failed()) return refuse(r.error());
    if (!r.atEnd()) return refuse("there is more after the end of the state");
    *this = std::move(loaded);
    return true;
}

}  // namespace starlifter
