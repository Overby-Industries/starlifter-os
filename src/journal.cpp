// MSVC calls fopen and strerror deprecated; they are the portable C calls.
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "starlifter/journal.hpp"

#include <cerrno>
#include <cstdio>
#include <iterator>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace starlifter {

namespace {

constexpr const char* kFormat = "starlifter-coordinator-journal 1";

// A header line is short. If this many bytes pass without a newline, what
// is there is not a header being written, it is damage.
constexpr std::size_t kLongestHeader = 64;

// In the order of JournalRecord::Kind.
constexpr const char* kKinds[] = {"begin", "submit", "receive", "tick", "snapshot"};
constexpr int kKindCount = static_cast<int>(std::size(kKinds));

bool kindFrom(const std::string& text, JournalRecord::Kind& out) {
    for (int i = 0; i < kKindCount; ++i) {
        if (text == kKinds[i]) {
            out = static_cast<JournalRecord::Kind>(i);
            return true;
        }
    }
    return false;
}

bool isPrefixOfAKind(const std::string& text) {
    for (const char* kind : kKinds) {
        if (std::strncmp(kind, text.c_str(), text.size()) == 0 && text.size() <= std::strlen(kind)) {
            return true;
        }
    }
    return false;
}

bool isDigit(char c) { return c >= '0' && c <= '9'; }

// Reading a header line is a small state machine: the kind, a space, the
// time (which may be negative), a space, the payload length, a newline.
enum class HeaderState { Kind, TimeSign, TimeDigits, LengthStart, LengthDigits };

enum class HeaderResult { Complete, CutShort, Damaged };

struct Header {
    JournalRecord::Kind kind = JournalRecord::Kind::Tick;
    TimeMs now = 0;
    std::size_t length = 0;
    std::size_t size = 0;  // bytes the header line takes, newline included
};

HeaderResult readHeader(const std::string& bytes, std::size_t at, Header& out, std::string& why) {
    HeaderState state = HeaderState::Kind;
    std::string kind;
    bool negative = false;
    std::uint64_t magnitude = 0;
    int timeDigits = 0;
    std::uint64_t length = 0;
    int lengthDigits = 0;

    for (std::size_t i = at; i < bytes.size(); ++i) {
        if (i - at >= kLongestHeader) {
            why = "a record header longer than any record header";
            return HeaderResult::Damaged;
        }
        const char c = bytes[i];
        switch (state) {
            case HeaderState::Kind:
                if (c == ' ') {
                    if (!kindFrom(kind, out.kind)) {
                        why = "an unknown record kind \"" + kind + "\"";
                        return HeaderResult::Damaged;
                    }
                    state = HeaderState::TimeSign;
                } else {
                    kind += c;
                    if (!isPrefixOfAKind(kind)) {
                        why = "a record that does not start with a record kind";
                        return HeaderResult::Damaged;
                    }
                }
                break;
            case HeaderState::TimeSign:
                state = HeaderState::TimeDigits;
                if (c == '-') {
                    negative = true;
                    break;
                }
                [[fallthrough]];
            case HeaderState::TimeDigits:
                if (c == ' ' && timeDigits > 0) {
                    state = HeaderState::LengthStart;
                } else if (isDigit(c) && timeDigits < 18) {
                    magnitude = magnitude * 10 + static_cast<std::uint64_t>(c - '0');
                    ++timeDigits;
                } else {
                    why = "a record time that is not a number of milliseconds";
                    return HeaderResult::Damaged;
                }
                break;
            case HeaderState::LengthStart:
            case HeaderState::LengthDigits:
                if (c == '\n' && lengthDigits > 0) {
                    const TimeMs value = static_cast<TimeMs>(magnitude);
                    out.now = negative ? -value : value;
                    out.length = static_cast<std::size_t>(length);
                    out.size = i - at + 1;
                    return HeaderResult::Complete;
                }
                if (isDigit(c) && lengthDigits < 12) {
                    length = length * 10 + static_cast<std::uint64_t>(c - '0');
                    ++lengthDigits;
                    state = HeaderState::LengthDigits;
                } else {
                    why = "a record length that is not a number";
                    return HeaderResult::Damaged;
                }
                break;
        }
    }
    return HeaderResult::CutShort;
}

std::string encodeSubmit(const CoordinatorConfig& config, const Task& task, TimeMs now) {
    AssignmentPacket wrapper;
    wrapper.timestamp = now;
    wrapper.source = {config.id, Role::Coordinator};
    wrapper.destination = config.id;
    wrapper.task = task;
    wrapper.acceptBy = now;
    return encode(wrapper);
}

// The first line in which two descriptions differ, for an error message.
std::string firstDifference(const std::string& expected, const std::string& found) {
    std::size_t a = 0;
    std::size_t b = 0;
    while (a < expected.size() || b < found.size()) {
        // One description can run out of lines before the other does; past
        // its end it reads as an empty line.
        const std::size_t aStart = std::min(a, expected.size());
        const std::size_t bStart = std::min(b, found.size());
        const std::size_t aEnd = std::min(expected.find('\n', aStart), expected.size());
        const std::size_t bEnd = std::min(found.find('\n', bStart), found.size());
        const std::string lineA = expected.substr(aStart, aEnd - aStart);
        const std::string lineB = found.substr(bStart, bEnd - bStart);
        if (lineA != lineB) {
            return "the journal has \"" + lineB + "\", this coordinator has \"" + lineA + "\"";
        }
        a = aEnd + 1;
        b = bEnd + 1;
    }
    return "they differ";
}

}  // namespace

// --------------------------------------------------------------------------
// Records

const char* toString(JournalRecord::Kind kind) { return kKinds[static_cast<int>(kind)]; }

std::string encodeRecord(const JournalRecord& record) {
    std::string out = toString(record.kind);
    out += ' ';
    out += std::to_string(record.now);
    out += ' ';
    out += std::to_string(record.payload.size());
    out += '\n';
    out += record.payload;
    out += '\n';
    return out;
}

JournalReading readJournal(const std::string& bytes) {
    JournalReading reading;
    std::size_t at = 0;
    while (at < bytes.size()) {
        const std::string where = "record " + std::to_string(reading.records.size() + 1) +
                                  " (byte " + std::to_string(at) + ")";
        Header header;
        std::string why;
        const HeaderResult result = readHeader(bytes, at, header, why);
        if (result == HeaderResult::Damaged) {
            reading.error = where + ": " + why;
            return reading;
        }
        if (result == HeaderResult::CutShort ||
            bytes.size() - at - header.size < header.length + 1) {
            reading.tornTail = true;
            break;
        }
        const std::size_t payloadAt = at + header.size;
        if (bytes[payloadAt + header.length] != '\n') {
            reading.error = where + ": its payload is not the length its header says";
            return reading;
        }
        const bool first = reading.records.empty();
        if (first != (header.kind == JournalRecord::Kind::Begin)) {
            reading.error = where + (first ? ": a journal must open with a begin record"
                                           : ": a second begin record");
            return reading;
        }
        if (header.kind == JournalRecord::Kind::Tick && header.length != 0) {
            reading.error = where + ": a tick record with a payload";
            return reading;
        }
        if (header.kind == JournalRecord::Kind::Snapshot && reading.records.size() != 1) {
            reading.error = where + ": a snapshot anywhere but straight after begin";
            return reading;
        }
        reading.records.push_back({header.kind, header.now, bytes.substr(payloadAt, header.length)});
        at = payloadAt + header.length + 1;
        reading.intactBytes = at;
    }
    reading.ok = true;
    return reading;
}

std::string describeConfig(const CoordinatorConfig& config) {
    std::string out = kFormat;
    out += "\nid " + config.id;
    out += "\nheartbeatIntervalMs " + std::to_string(config.heartbeatIntervalMs);
    out += "\nnodeTimeoutMs " + std::to_string(config.nodeTimeoutMs);
    out += "\nacceptWindowMs " + std::to_string(config.acceptWindowMs);
    out += "\nclockSkewMarginMs " + std::to_string(config.clockSkewMarginMs);
    out += "\nmaxAttempts " + std::to_string(config.maxAttempts);
    // Written only when tasks are retired, so a journal from before
    // retirement existed still restores, under retireFinishedAfterMs = 0.
    if (config.retireFinishedAfterMs != 0) {
        out += "\nretireFinishedAfterMs " + std::to_string(config.retireFinishedAfterMs);
    }
    return out;
}

// --------------------------------------------------------------------------
// Stores

bool MemoryJournal::append(const std::string& record) {
    if (refuseWrites) return false;
    bytes_ += record;
    return true;
}

bool MemoryJournal::read(std::string& out) {
    out = bytes_;
    return true;
}

bool MemoryJournal::truncate(std::size_t length) {
    if (length < bytes_.size()) bytes_.resize(length);
    return true;
}

bool MemoryJournal::replace(const std::string& bytes) {
    if (refuseWrites) return false;
    bytes_ = bytes;
    return true;
}

FileJournal::FileJournal(std::string path) : path_(std::move(path)) {}

FileJournal::~FileJournal() { close(); }

void FileJournal::close() {
    if (file_ != nullptr) {
        std::fclose(static_cast<std::FILE*>(file_));
        file_ = nullptr;
    }
}

bool FileJournal::append(const std::string& record) {
    if (file_ == nullptr) {
        file_ = std::fopen(path_.c_str(), "ab");
        if (file_ == nullptr) {
            error_ = "cannot open " + path_ + " to append: " + std::strerror(errno);
            return false;
        }
    }
    std::FILE* file = static_cast<std::FILE*>(file_);
    if (std::fwrite(record.data(), 1, record.size(), file) != record.size() ||
        std::fflush(file) != 0) {
        error_ = "cannot write to " + path_ + ": " + std::strerror(errno);
        close();
        return false;
    }
    // Flushing hands the bytes to the operating system. Syncing is what puts
    // them on the device, and a record is not written until it is there.
#ifdef _WIN32
    const int synced = _commit(_fileno(file));
#else
    const int synced = fsync(fileno(file));
#endif
    if (synced != 0) {
        error_ = "cannot sync " + path_ + ": " + std::strerror(errno);
        close();
        return false;
    }
    return true;
}

bool FileJournal::read(std::string& out) {
    out.clear();
    std::error_code missing;
    if (!std::filesystem::exists(path_, missing)) return true;  // never written to
    std::FILE* file = std::fopen(path_.c_str(), "rb");
    if (file == nullptr) {
        error_ = "cannot open " + path_ + " to read: " + std::strerror(errno);
        return false;
    }
    char buf[65536];
    std::size_t got = 0;
    while ((got = std::fread(buf, 1, sizeof buf, file)) > 0) out.append(buf, got);
    const bool failed = std::ferror(file) != 0;
    std::fclose(file);
    if (failed) {
        error_ = "cannot read " + path_;
        return false;
    }
    return true;
}

bool FileJournal::truncate(std::size_t length) {
    close();
    std::error_code error;
    if (!std::filesystem::exists(path_, error)) return length == 0;
    std::filesystem::resize_file(path_, length, error);
    if (error) {
        error_ = "cannot truncate " + path_ + ": " + error.message();
        return false;
    }
    return true;
}

namespace {

bool syncFile(std::FILE* file) {
#ifdef _WIN32
    return _commit(_fileno(file)) == 0;
#else
    return fsync(fileno(file)) == 0;
#endif
}

// On POSIX a rename is only durable once the directory holding it is synced.
void syncDirectoryOf(const std::string& path) {
#ifndef _WIN32
    std::string directory = std::filesystem::path(path).parent_path().string();
    if (directory.empty()) directory = ".";
    const int fd = ::open(directory.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
#else
    (void)path;
#endif
}

}  // namespace

bool FileJournal::replace(const std::string& bytes) {
    const std::string temporary = path_ + ".compacting";
    std::FILE* file = std::fopen(temporary.c_str(), "wb");
    if (file == nullptr) {
        error_ = "cannot open " + temporary + ": " + std::strerror(errno);
        return false;
    }
    const bool written = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size() &&
                         std::fflush(file) == 0 && syncFile(file);
    const int writeErrno = errno;
    std::fclose(file);
    std::error_code ignored;
    if (!written) {
        error_ = "cannot write " + temporary + ": " + std::strerror(writeErrno);
        std::filesystem::remove(temporary, ignored);
        return false;
    }
    close();  // the next append opens the new file
    std::error_code error;
    std::filesystem::rename(temporary, path_, error);
    if (error) {
        error_ = "cannot rename " + temporary + " over " + path_ + ": " + error.message();
        std::filesystem::remove(temporary, ignored);
        return false;
    }
    syncDirectoryOf(path_);
    return true;
}

// --------------------------------------------------------------------------
// The coordinator

JournaledCoordinator::JournaledCoordinator(CoordinatorConfig config, JournalStore& store,
                                           JournalOptions options)
    : config_(config), coordinator_(std::move(config)), store_(&store), options_(options) {}

bool JournaledCoordinator::record(JournalRecord::Kind kind, TimeMs now, const std::string& payload) {
    if (!opened_) {
        if (!store_->append(encodeRecord({JournalRecord::Kind::Begin, now, describeConfig(config_)}))) {
            ++unrecorded_;
            return false;
        }
        opened_ = true;
    }
    if (!store_->append(encodeRecord({kind, now, payload}))) {
        ++unrecorded_;
        return false;
    }
    ++recordsSinceCompaction_;
    return true;
}

bool JournaledCoordinator::compact(TimeMs now) {
    if (!opened_) return true;  // nothing written yet: nothing to shorten
    const std::string compacted =
        encodeRecord({JournalRecord::Kind::Begin, now, describeConfig(config_)}) +
        encodeRecord({JournalRecord::Kind::Snapshot, now, coordinator_.saveState()});
    // Count from here either way: a store that cannot compact now is asked
    // again after as many records more, not on every tick.
    recordsSinceCompaction_ = 0;
    if (!store_->replace(compacted)) {
        ++compactionFailures_;
        return false;
    }
    ++compactions_;
    return true;
}

bool JournaledCoordinator::submit(const Task& task, TimeMs now) {
    if (!record(JournalRecord::Kind::Submit, now, encodeSubmit(config_, task, now))) return false;
    return coordinator_.submit(task);
}

void JournaledCoordinator::receive(const std::string& packet, TimeMs now) {
    // Not on record, not acted on: to the fleet, a packet lost on the way.
    if (!record(JournalRecord::Kind::Receive, now, packet)) return;
    coordinator_.receive(packet, now);
}

std::vector<Outgoing> JournaledCoordinator::tick(TimeMs now) {
    // A tick that cannot be recorded is not taken. The coordinator stands
    // still -- sends nothing, marks no one lost -- rather than act on a
    // history that a restart would not reproduce.
    if (!record(JournalRecord::Kind::Tick, now, "")) return {};
    std::vector<Outgoing> out = coordinator_.tick(now);
    if (options_.compactAfterRecords > 0 && recordsSinceCompaction_ >= options_.compactAfterRecords) {
        compact(now);
    }
    return out;
}

std::optional<JournaledCoordinator> JournaledCoordinator::restore(CoordinatorConfig config,
                                                                  JournalStore& store,
                                                                  JournalReplay* report,
                                                                  JournalOptions options) {
    JournalReplay local;
    JournalReplay& replay = report != nullptr ? *report : local;
    replay = {};

    std::string bytes;
    if (!store.read(bytes)) {
        replay.error = "the journal could not be read";
        return std::nullopt;
    }
    const JournalReading reading = readJournal(bytes);
    if (!reading.ok) {
        replay.error = reading.error;
        return std::nullopt;
    }

    JournaledCoordinator restored(config, store, options);
    if (!reading.records.empty()) {
        const std::string expected = describeConfig(config);
        if (reading.records.front().payload != expected) {
            replay.error = "the journal was written under a different configuration: " +
                           firstDifference(expected, reading.records.front().payload);
            return std::nullopt;
        }
        restored.opened_ = true;
    }

    for (std::size_t i = 1; i < reading.records.size(); ++i) {
        const JournalRecord& record = reading.records[i];
        switch (record.kind) {
            case JournalRecord::Kind::Begin: break;  // readJournal allows only the first
            case JournalRecord::Kind::Snapshot: {    // and this only second
                std::string why;
                if (!restored.coordinator_.loadState(record.payload, &why)) {
                    replay.error = "record 2: a snapshot that does not load: " + why;
                    return std::nullopt;
                }
                replay.fromSnapshot = true;
                break;
            }
            case JournalRecord::Kind::Submit: {
                Packet packet;
                std::string why;
                const AssignmentPacket* wrapper = nullptr;
                if (decode(record.payload, packet, &why)) wrapper = std::get_if<AssignmentPacket>(&packet);
                if (wrapper == nullptr) {
                    replay.error = "record " + std::to_string(i + 1) +
                                   ": a submit that does not hold a task" +
                                   (why.empty() ? std::string() : " (" + why + ")");
                    return std::nullopt;
                }
                restored.coordinator_.submit(wrapper->task);
                ++replay.submits;
                break;
            }
            case JournalRecord::Kind::Receive:
                restored.coordinator_.receive(record.payload, record.now);
                ++replay.receives;
                break;
            case JournalRecord::Kind::Tick:
                // What this tick sent went out before the restart, or was lost
                // with it. Either way it is not sent again.
                restored.coordinator_.tick(record.now);
                ++replay.ticks;
                break;
        }
    }
    replay.records = replay.submits + replay.receives + replay.ticks;
    restored.recordsSinceCompaction_ = replay.records;

    if (reading.tornTail) {
        // A record the crash cut short was never acted on. Cut it off, so the
        // next record follows the last whole one.
        if (!store.truncate(reading.intactBytes)) {
            replay.error = "the journal ends in a record cut short, and it could not be cut off";
            return std::nullopt;
        }
        replay.droppedTornTail = true;
    }
    replay.ok = true;
    return restored;
}

}  // namespace starlifter
