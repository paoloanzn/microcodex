// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/conversations/jsonl-file.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "libmicrocodex/concat.h"
#include "libmicrocodex/instructions/skills.h"
#include "libmicrocodex/io.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/size-policy.h"
#include "libmicrocodex/turns/response-item.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// A turn that was compacted while it ran is longer than a context window.
constexpr std::size_t maximum_record_bytes = std::size_t{64} * 1024 * 1024;

std::expected<ConversationMetadata, std::string> parseMetadata(const std::string_view line) {
    json::Reader record(line);
    const std::string type = record.string("type");
    const std::uint64_t version = record.number("version");
    ConversationMetadata metadata{
        .version = static_cast<std::uint32_t>(version),
        .id = record.string("id"),
        .created_at = record.string("created_at"),
        .working_directory = record.string("working_directory"),
        .model = record.string("model"),
        .sub_agent = json::valueAt(line, {"sub_agent"}) == "true",
    };
    record.require(type == "conversation", "Conversation file does not begin with metadata");
    if (!record.failed() && version != 1) {
        return std::unexpected("Unsupported conversation file version " + std::to_string(version));
    }
    return record.finish(std::move(metadata));
}

std::expected<SavedTurn, std::string> parseTurn(const std::string_view line) {
    json::Reader record(line);
    const std::uint64_t number = record.number("number");
    std::string id = record.string("id");
    const std::vector<std::string_view> items = record.array("items");
    SavedTurn turn{
        .number = number,
        .id = std::move(id),
        .items = {items.begin(), items.end()},
        .snapshot = record.optionalString("snapshot").value_or(std::string{}),
    };
    record.require(!items.empty(), "Saved turn contains no response items");
    return record.finish(std::move(turn));
}

std::expected<CompactionCheckpoint, std::string> parseCheckpoint(const std::string_view line) {
    json::Reader record(line);
    CompactionCheckpoint checkpoint{
        .generation = record.number("generation"),
        .through_turn = record.number("through_turn"),
        .keep_from_turn = record.number("keep_from_turn"),
        .skip_items = record.optionalNumber("skip_items").value_or(0),
        .items = {},
    };
    // Before the server compacted the context, a checkpoint was a summary.
    if (const auto summary = record.optionalString("summary")) {
        checkpoint.items.push_back(summaryItem(*summary));
    } else {
        for (const std::string_view item : record.array("items")) checkpoint.items.emplace_back(item);
    }
    record.require(checkpoint.keep_from_turn != 0 && checkpoint.keep_from_turn <= checkpoint.through_turn + 1,
                   "Compaction checkpoint has an invalid retained turn");
    return record.finish(std::move(checkpoint));
}

std::expected<std::string, std::string> parseModelRecord(const std::string_view line) {
    json::Reader record(line);
    std::string model = record.string("model");
    record.require(!model.empty(), "Model record has an empty model");
    return record.finish(std::move(model));
}

std::string metadataRecord(const ConversationMetadata& metadata) {
    std::string record;
    json::append(record, R"({"type":"conversation","version":$,"id":$,"created_at":$,"working_directory":$,"model":$)",
                 metadata.version, metadata.id, metadata.created_at, metadata.working_directory, metadata.model);
    record += metadata.sub_agent ? R"(,"sub_agent":true})" : "}";
    return record;
}

// Appends the elements and the end of a record's last member, an array.
std::string finishRecord(std::string record, const std::span<const std::string> items) {
    for (const std::string& item : items) {
        record += item;
        record += ',';
    }
    record.back() = ']';
    record += '}';
    return record;
}

std::string turnRecord(const std::uint64_t number, const std::string_view id, const std::span<const std::string> items,
                       const std::string_view snapshot) {
    std::string record;
    json::append(record, R"({"type":"turn","number":$,"id":$,"snapshot":$,"items":[)", number, id,
                 json::OmitIfEmpty{snapshot});
    return finishRecord(std::move(record), items);
}

std::string checkpointRecord(const CompactionCheckpoint& checkpoint) {
    std::string record;
    json::append(record,
                 R"({"type":"checkpoint","generation":$,"through_turn":$,"keep_from_turn":$,"skip_items":$,"items":[)",
                 checkpoint.generation, checkpoint.through_turn, checkpoint.keep_from_turn, checkpoint.skip_items);
    return finishRecord(std::move(record), checkpoint.items);
}

std::expected<std::string, std::string> readRecord(const std::filesystem::path& path, const RecordSpan span) {
    const io::File file(path.string());
    if (!file) return std::unexpected(concat({"Could not open conversation '", path.native(), "'"}));
    std::optional<std::string> line = file.readAt(span.offset, static_cast<std::size_t>(span.length));
    if (!line) return std::unexpected(concat({"Could not read conversation '", path.native(), "'"}));
    if (line->size() != span.length) return std::unexpected("Conversation ended while reading a saved turn");
    if (line->ends_with('\n')) line->pop_back();
    return std::move(*line);
}

// What resume() has learned from the records read so far.
struct ResumeScan {
    std::optional<ConversationMetadata> metadata;
    // Turn n is turns[n - 1].
    std::vector<RecordSpan> turns;
    // Checkpoints still in effect, oldest first. Only where they are is kept;
    // resume() reads the items of the last one.
    struct Checkpoint {
        std::uint64_t through_turn;
        RecordSpan span;
    };
    std::vector<Checkpoint> checkpoints;
    std::uint64_t last_generation = 0;

    // Validates one complete record and folds it into the scan.
    std::expected<void, std::string> add(const std::string_view line, const RecordSpan span) {
        if (line.size() > maximum_record_bytes) return std::unexpected("Conversation record exceeds the size limit");
        const auto type = json::requiredJsonString(line, "type");
        if (!type) {
            return std::unexpected(
                concat({"Invalid conversation record at byte ", std::to_string(span.offset), ": ", type.error()}));
        }
        if (!metadata) {
            TRY(parsed, parseMetadata(line));
            metadata = std::move(parsed);
            return {};
        }
        if (*type == "conversation") return std::unexpected("Conversation contains more than one metadata record");
        if (*type == "turn") return addTurn(line, span);
        if (*type == "checkpoint") return addCheckpoint(line, span);
        if (*type == "rewind") return addRewind(line);
        if (*type == "model") {
            TRY(model, parseModelRecord(line));
            metadata->model = std::move(model);
            return {};
        }
        return std::unexpected(concat({"Unknown conversation record type '", *type, "'"}));
    }

    // The newest checkpoint a rewind has not dropped, read back from the file.
    [[nodiscard]] std::expected<std::optional<CompactionCheckpoint>, std::string> activeCheckpoint(
        const std::filesystem::path& path) const {
        if (checkpoints.empty()) return std::nullopt;
        TRY(record, readRecord(path, checkpoints.back().span));
        return parseCheckpoint(record);
    }

    std::expected<void, std::string> addTurn(const std::string_view line, const RecordSpan span) {
        TRY(turn, parseTurn(line));
        if (turn.number != turns.size() + 1) return std::unexpected("Conversation turn numbers are not consecutive");
        turns.push_back(span);
        return {};
    }

    std::expected<void, std::string> addCheckpoint(const std::string_view line, const RecordSpan span) {
        TRY(checkpoint, parseCheckpoint(line));
        // Generations keep growing across rewinds, so a window ID is never
        // reused. A turn saves only its last checkpoint, which leaves gaps.
        if (checkpoint.through_turn != turns.size() || checkpoint.generation <= last_generation) {
            return std::unexpected("Compaction checkpoints are inconsistent");
        }
        last_generation = checkpoint.generation;
        checkpoints.push_back({.through_turn = checkpoint.through_turn, .span = span});
        return {};
    }

    // A checkpoint that covers a dropped turn no longer applies.
    std::expected<void, std::string> addRewind(const std::string_view line) {
        json::Reader record(line);
        const std::uint64_t to_turn = record.number("to_turn");
        record.require(to_turn <= turns.size(), "Rewind record names a turn that was never saved");
        if (record.failed()) return record.error();
        turns.resize(static_cast<std::size_t>(to_turn));
        while (!checkpoints.empty() && checkpoints.back().through_turn > to_turn) checkpoints.pop_back();
        return {};
    }
};

}  // namespace

std::expected<std::filesystem::path, std::string> conversationDirectory() {
    const std::filesystem::path home = codexHomeDirectory();
    if (home.empty()) return std::unexpected("Neither CODEX_HOME nor HOME is set");
    return home / "conversations";
}

std::expected<std::filesystem::path, std::string> conversationPath(const std::string_view id) {
    if (id.empty() || id.contains('/') || id == "." || id == "..") {
        return std::unexpected("Invalid conversation ID");
    }
    TRY(directory, conversationDirectory());
    std::filesystem::path filename(id);
    if (filename.extension() != ".jsonl") filename += ".jsonl";
    std::filesystem::path path = directory / filename;
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        return std::unexpected(concat({"Conversation '", id, "' was not found"}));
    }
    return path;
}

std::expected<ConversationFile, std::string> ConversationFile::create(const std::filesystem::path& directory,
                                                                      const ConversationMetadata& metadata) {
    if (metadata.id.empty() || metadata.created_at.empty() || metadata.working_directory.empty() ||
        metadata.model.empty()) {
        return std::unexpected("Conversation metadata is incomplete");
    }

    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
        return std::unexpected("Could not create conversation directory: " + error.message());
    }
    std::filesystem::permissions(directory, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace,
                                 error);
    if (error) {
        return std::unexpected("Could not protect conversation directory: " + error.message());
    }

    ConversationFile file(directory / (metadata.id + ".jsonl"));
    file.output_ = io::File(file.path_.string(), O_WRONLY | O_CREAT | O_EXCL | O_APPEND, 0600);
    if (!file.output_) return std::unexpected(io::systemError("Could not create conversation"));
    TRY_VOID(file.appendRecord(metadataRecord(metadata)));
    return file;
}

std::expected<ConversationFile, std::string> ConversationFile::open(const std::filesystem::path& path) {
    TRY(file, openReadOnly(path));
    file.output_ = io::File(path.string(), O_WRONLY | O_APPEND);
    if (!file.output_) return std::unexpected(io::systemError("Could not open conversation for append"));
    return std::move(file);
}

std::expected<ConversationFile, std::string> ConversationFile::openReadOnly(const std::filesystem::path& path) {
    std::error_code error;
    ConversationFile file(path);
    file.file_size_ = std::filesystem::file_size(path, error);
    if (error) {
        return std::unexpected(concat({"Could not inspect conversation '", path.native(), "': ", error.message()}));
    }
    return file;
}

std::expected<ConversationFile, std::string> ConversationFile::fork(const std::filesystem::path& directory,
                                                                    const ConversationMetadata& metadata,
                                                                    const ConversationFile& source) {
    const io::File reader(source.path_.string());
    // The metadata line holds a few short fields, so it ends in the first chunk.
    const std::optional<std::string> head = reader ? reader.readAt(0, std::size_t{64} * 1024) : std::nullopt;
    const std::size_t metadata_end = head ? head->find('\n') : std::string::npos;
    if (metadata_end == std::string::npos) {
        return std::unexpected(concat({"Could not read conversation '", source.path_.native(), "'"}));
    }
    TRY(file, create(directory, metadata));

    // resume() removed any unterminated tail of the source, so its records
    // end where the file ends.
    const std::optional<std::uint64_t> bytes = io::copyTo(file.output_.get(), reader, metadata_end + 1);
    if (!bytes || ::fsync(file.output_.get()) != 0) {
        const std::string error = io::systemError("Could not fork conversation");
        std::error_code ignored;
        std::filesystem::remove(file.path_, ignored);
        return std::unexpected(error);
    }
    // The turns sit where they did in the source, after a metadata record of
    // another length.
    const std::uint64_t start = file.file_size_;
    file.file_size_ += *bytes;
    file.turns_ = source.turns_;
    for (RecordSpan& turn : file.turns_) turn.offset = turn.offset - (metadata_end + 1) + start;
    return std::move(file);
}

std::expected<void, std::string> ConversationFile::appendRecord(const std::string_view record) {
    if (!output_) return std::unexpected("Conversation is not open for writing");
    if (record.empty() || record.size() > maximum_record_bytes) {
        return std::unexpected("Conversation record has an invalid size");
    }
    const char* failed = nullptr;
    if (!io::writeAll(output_.get(), record) || !io::writeAll(output_.get(), "\n")) {
        failed = "Could not write conversation";
    } else if (::fsync(output_.get()) != 0) {
        failed = "Could not sync conversation";
    }
    if (failed != nullptr) {
        // A failed record is never allowed to become part of a later resume.
        // Best-effort truncation restores the last known durable boundary.
        const std::string error = io::systemError(failed);
        [[maybe_unused]] const int truncated = ::ftruncate(output_.get(), static_cast<off_t>(file_size_));
        output_ = io::File();
        return std::unexpected(error);
    }
    file_size_ += record.size() + 1;
    return {};
}

std::expected<void, std::string> ConversationFile::appendTurn(const std::uint64_t number, const std::string_view id,
                                                              const std::span<const std::string> items,
                                                              const std::string_view snapshot) {
    if (number == 0 || id.empty() || items.empty()) return std::unexpected("Cannot save an incomplete turn");
    if (number != turns_.size() + 1) return std::unexpected("Conversation turns must be saved in order");
    const std::uint64_t offset = file_size_;
    TRY_VOID(appendRecord(turnRecord(number, id, items, snapshot)));
    turns_.push_back({.offset = offset, .length = file_size_ - offset});
    // Without its checkpoint the turn is still complete, so this cannot fail it.
    if (!running_checkpoint_.empty()) [[maybe_unused]]
        const auto saved = appendRecord(running_checkpoint_);
    dropRunningTurn();
    return {};
}

namespace {

// The copy of a turn in progress. No file when a process still runs the turn.
io::File openRunningTurn(const std::string& conversation, const int flags) {
    io::File file(conversation + ".turn", flags, 0600);
    if (file && ::flock(file.get(), LOCK_EX | LOCK_NB) != 0) return {};
    return file;
}

}  // namespace

void ConversationFile::keepRunningTurn(const std::uint64_t number, const std::string_view id,
                                       const std::span<const std::string> compacted,
                                       const std::span<const std::string> items, const std::string_view snapshot) {
    if (!running_turn_) {
        running_turn_ = openRunningTurn(path_.native(), O_WRONLY | O_CREAT | O_APPEND);
        kept_items_ = 0;
        if (!running_turn_ || ::ftruncate(running_turn_.get(), 0) != 0) return;
    }
    std::size_t end = 0;
    for (const std::span<const std::string> part : {compacted, items}) {
        const std::size_t begin = end;
        end += part.size();
        if (kept_items_ < begin || kept_items_ >= end) continue;
        // After a failed write the next line continues a broken one, and
        // recoverRunningTurn() stops there.
        const std::string record = turnRecord(number, id, part.subspan(kept_items_ - begin), snapshot);
        if (keepRunningRecord(record)) kept_items_ = end;
    }
}

bool ConversationFile::keepRunningRecord(const std::string_view record) const {
    return running_turn_ && io::writeAll(running_turn_.get(), record) && io::writeAll(running_turn_.get(), "\n") &&
           ::fsync(running_turn_.get()) == 0;
}

void ConversationFile::dropRunningTurn() {
    running_checkpoint_.clear();
    if (!running_turn_) return;
    ::unlink((path_.native() + ".turn").c_str());
    running_turn_ = io::File();
}

std::expected<bool, std::string> ConversationFile::recoverRunningTurn() {
    running_turn_ = openRunningTurn(path_.native(), O_RDONLY);
    io::LineReader records(io::File::borrow(running_turn_.get()));
    SavedTurn turn{};
    // The whole turn must fit in one record, with room for the last item.
    std::size_t size = 1024;
    for (std::string line; records.getline(line);) {
        size += line.size();
        if (size > maximum_record_bytes) break;
        if (json::stringAt(line, {"type"}) == "checkpoint") {
            running_checkpoint_ = std::move(line);
            continue;
        }
        auto part = parseTurn(line);
        // The copy of a turn that was saved after all has an older number.
        if (!part || part->number != turns_.size() + 1) break;
        for (std::string& item : part->items) turn.items.push_back(std::move(item));
        turn.number = part->number;
        turn.id = std::move(part->id);
        turn.snapshot = std::move(part->snapshot);
    }
    const bool found = !turn.items.empty();
    if (found) {
        // The checkpoint may cover an item that was not copied.
        const auto checkpoint = parseCheckpoint(running_checkpoint_);
        if (!checkpoint || checkpoint->skip_items > turn.items.size()) running_checkpoint_.clear();
        turn.items.push_back(turnAbortedItem("MicroCodex stopped before the turn ended"));
        TRY_VOID(appendTurn(turn.number, turn.id, turn.items, turn.snapshot));
    }
    dropRunningTurn();
    return found;
}

std::expected<void, std::string> ConversationFile::appendCheckpoint(const CompactionCheckpoint& checkpoint) {
    std::string record = checkpointRecord(checkpoint);
    if (checkpoint.through_turn == turns_.size()) return appendRecord(record);
    [[maybe_unused]] const bool kept = keepRunningRecord(record);
    running_checkpoint_ = std::move(record);
    return {};
}

std::expected<void, std::string> ConversationFile::appendRewind(const std::uint64_t to_turn) {
    if (to_turn >= turns_.size()) return std::unexpected("Cannot rewind to a turn that is not saved");
    TRY_VOID(appendRecord(json::object(R"({"type":"rewind","to_turn":$})", to_turn)));
    turns_.resize(static_cast<std::size_t>(to_turn));
    return {};
}

std::expected<void, std::string> ConversationFile::appendModel(const std::string_view model) {
    if (model.empty()) return std::unexpected("Cannot save an empty model");
    return appendRecord(json::object(R"({"type":"model","model":$})", model));
}

// An unterminated final line is a write interrupted by a crash. A writable
// resume removes it; read-only history simply ignores it.
std::expected<void, std::string> ConversationFile::removeUnterminatedTail(const std::uint64_t record_offset) {
    if (!output_) return {};
    if (::ftruncate(output_.get(), static_cast<off_t>(record_offset)) != 0) {
        return std::unexpected(io::systemError("Could not repair conversation tail"));
    }
    if (::fsync(output_.get()) != 0) {
        return std::unexpected(io::systemError("Could not sync repaired conversation"));
    }
    file_size_ = record_offset;
    return {};
}

std::expected<ResumedConversation, std::string> ConversationFile::resume() {
    io::LineReader input(path_.string());
    if (!input) return std::unexpected(concat({"Could not read conversation '", path_.native(), "'"}));

    ResumeScan scan;
    std::uint64_t offset = 0;
    for (std::string line; input.getline(line);) {
        const RecordSpan span{.offset = offset, .length = line.size() + 1};
        if (span.offset + span.length > file_size_) {
            TRY_VOID(removeUnterminatedTail(span.offset));
            break;
        }
        TRY_VOID(scan.add(line, span));
        offset += span.length;
    }
    if (!scan.metadata) return std::unexpected("Conversation file is empty");
    turns_ = std::move(scan.turns);
    if (output_) {
        TRY(recovered, recoverRunningTurn());
        if (recovered) return resume();
    }
    TRY(checkpoint, scan.activeCheckpoint(path_));

    ResumedConversation resumed;
    resumed.metadata = std::move(*scan.metadata);
    resumed.compaction_generation = scan.last_generation;
    resumed.next_turn_number = turns_.size() + 1;
    std::uint64_t first_turn = 1;
    if (checkpoint) {
        resumed.input_items = std::move(checkpoint->items);
        resumed.head = resumed.input_items.size();
        resumed.skipped_items = checkpoint->skip_items;
        first_turn = checkpoint->keep_from_turn;
    }

    for (std::uint64_t number = first_turn; number <= turns_.size(); ++number) {
        TRY(turn, readTurn(turns_[number - 1]));
        // Earlier versions saved an interrupted turn without these outputs.
        answerSkippedCalls(turn.items);
        std::size_t index = number == first_turn ? resumed.skipped_items : 0;
        if (index > turn.items.size()) return std::unexpected("Compaction checkpoint covers more than its turn");
        for (; index < turn.items.size(); ++index) resumed.input_items.push_back(std::move(turn.items[index]));
        resumed.completed_turns.push_back({.number = number, .end = resumed.input_items.size()});
    }
    return resumed;
}

std::expected<SavedTurn, std::string> ConversationFile::readTurn(const RecordSpan span) const {
    TRY(record, readRecord(path_, span));
    if (json::stringAt(record, {"type"}) != "turn") {
        return std::unexpected("Conversation turn index points to an invalid record");
    }
    return parseTurn(record);
}

std::expected<std::vector<SavedTurn>, std::string> ConversationFile::readTurnsBefore(
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): a turn index and a byte budget; callers name both.
    const std::size_t cursor, const std::size_t maximum_bytes) const {
    if (maximum_bytes == 0) return std::vector<SavedTurn>{};
    const std::size_t end = std::min(cursor, turns_.size());
    std::size_t begin = end;
    std::uint64_t bytes = 0;
    while (begin > 0) {
        const std::uint64_t next = turns_[begin - 1].length;
        if (bytes != 0 && (bytes >= maximum_bytes || next > maximum_bytes - bytes)) break;
        bytes += next;
        --begin;
    }

    std::vector<SavedTurn> turns;
    turns.reserve(end - begin);
    for (std::size_t index = begin; index < end; ++index) {
        TRY(turn, readTurn(turns_[index]));
        turns.push_back(std::move(turn));
    }
    return turns;
}

namespace {

// The start of the message that began the first turn, from the records after
// the metadata, or nothing when there is no turn.
std::string firstMessage(io::LineReader& records) {
    constexpr std::size_t maximum_bytes = 512;
    for (std::string line; records.getline(line);) {
        const auto turn = parseTurn(line);
        if (!turn) continue;
        const std::optional<ResponseMessage> message = responseMessage(turn->items.front()).value_or(std::nullopt);
        return message ? message->text.substr(0, maximum_bytes) : std::string{};
    }
    return {};
}

}  // namespace

std::expected<ConversationList, std::string> listConversations(const bool recent) {
    TRY(directory, conversationDirectory());
    ConversationList conversations;
    std::error_code error;
    if (!std::filesystem::exists(directory, error)) {
        if (error) {
            return std::unexpected("Could not inspect conversation directory: " + error.message());
        }
        return conversations;
    }

    const std::filesystem::path working_directory = std::filesystem::current_path(error);
    for (std::filesystem::directory_iterator entries(directory, error), end; !error && entries != end;
         entries.increment(error)) {
        if (!entries->is_regular_file() || entries->path().extension() != ".jsonl") {
            continue;
        }
        io::LineReader records(entries->path().string());
        std::string line;
        records.getline(line);
        auto metadata = parseMetadata(line);
        if (!metadata) continue;
        std::string key = metadata->created_at;
        std::string message;
        struct stat info {};
        if (recent) {
            if (metadata->sub_agent || metadata->working_directory != working_directory) continue;
            message = firstMessage(records);
            if (message.empty()) {
                io::LineReader running(openRunningTurn(entries->path().native(), O_RDONLY));
                message = firstMessage(running);
            }
            if (message.empty() || ::stat(entries->path().c_str(), &info) != 0) continue;
            // Every time from 2001 to 2286 has 10 digits, so the text sorts like the number.
            key = std::to_string(info.st_mtime);
        }
        conversations.emplace(std::move(key), ConversationSummary{.metadata = std::move(*metadata),
                                                                  .last_used = info.st_mtime,
                                                                  .message = std::move(message)});
    }
    if (error) {
        return std::unexpected("Could not list conversations: " + error.message());
    }
    return conversations;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
