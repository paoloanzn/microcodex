// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/files_and_output.h"

namespace microcodex {

struct TurnBoundary {
    std::uint64_t number;
    std::size_t end;
};

struct ConversationMetadata {
    std::uint32_t version = 1;
    std::string id;
    std::string created_at;
    std::string working_directory;
    std::string model;
    // The conversation of a sub-agent, which the user did not start.
    bool sub_agent = false;
};

struct SavedTurn {
    std::uint64_t number;
    std::string id;
    std::vector<std::string> items;
    // The workspace snapshot taken before the turn started, or empty.
    std::string snapshot;
};

struct ResumedConversation {
    // `model` is the newest model record's, or the metadata record's.
    ConversationMetadata metadata;
    std::vector<std::string> input_items;
    std::vector<TurnBoundary> completed_turns;
    // The items at the start that stand for compacted ones, and how many items
    // of the first turn after them they cover.
    std::size_t head = 0;
    std::uint64_t skipped_items = 0;
    std::uint64_t compaction_generation = 0;
    std::uint64_t next_turn_number = 1;
};

struct ConversationSummary {
    ConversationMetadata metadata;
    std::time_t last_used;
    // The start of the first message. Only read for a recent list.
    std::string message;
};

// Ordered by the time each key holds. An ordered container takes far less code
// than sorting: the executable has no other sort.
using ConversationList = std::multimap<std::string, ConversationSummary, std::greater<>>;

// `items` stand for every turn before keep_from_turn and for the first
// skip_items items of that turn.
struct CompactionCheckpoint {
    std::uint64_t generation;
    // The newest turn when the checkpoint was made.
    std::uint64_t through_turn;
    std::uint64_t keep_from_turn;
    std::uint64_t skip_items;
    std::vector<std::string> items;
};

// Where one record sits in the conversation file, including its newline.
struct RecordSpan {
    std::uint64_t offset;
    std::uint64_t length;
};

std::expected<std::filesystem::path, std::string> conversationDirectory();
// The file of the saved conversation `id`, with or without ".jsonl".
std::expected<std::filesystem::path, std::string> conversationPath(std::string_view id);
// Every saved conversation, newest first. With `recent`, only those the user
// started in the working directory and sent a message in, last used first.
std::expected<ConversationList, std::string> listConversations(bool recent);

// ConversationFile is the sole durable representation of a conversation.
// It stores terminal turns (completed or explicitly interrupted), compaction
// checkpoints and model changes. Failed turns that are rolled back are not
// saved.
class ConversationFile {
public:
    static std::expected<ConversationFile, std::string> create(const std::filesystem::path& directory,
                                                               const ConversationMetadata& metadata);

    static std::expected<ConversationFile, std::string> open(const std::filesystem::path& path);

    static std::expected<ConversationFile, std::string> openReadOnly(const std::filesystem::path& path);

    // Creates a conversation that starts as a copy of `source`: every record
    // after the metadata is copied, so its turns are the same. `source` must
    // have been resumed and is not changed.
    static std::expected<ConversationFile, std::string> fork(const std::filesystem::path& directory,
                                                             const ConversationMetadata& metadata,
                                                             const ConversationFile& source);

    std::expected<ResumedConversation, std::string> resume();

    // `snapshot` is the workspace snapshot taken before the turn, or empty.
    std::expected<void, std::string> appendTurn(std::uint64_t number, std::string_view id,
                                                std::span<const std::string> items, std::string_view snapshot = {});

    // Saves the running turn's items so far beside the conversation file, in
    // "<file>.turn", so that a crash does not lose them: the next writable
    // resume() saves them as an interrupted turn. The whole turn is `compacted`
    // and then `items`, of which only the new items are written. Like a
    // snapshot, a failed copy never fails the turn. appendTurn() and
    // dropRunningTurn() delete the copy.
    void keepRunningTurn(std::uint64_t number, std::string_view id, std::span<const std::string> compacted,
                         std::span<const std::string> items, std::string_view snapshot);
    void dropRunningTurn();

    // A checkpoint of the running turn is kept with that turn's copy, and
    // appendTurn() saves the last one after the turn.
    std::expected<void, std::string> appendCheckpoint(const CompactionCheckpoint& checkpoint);

    // Records that only turns 1..to_turn remain. Later turns stay in the
    // file but resume() skips them, so the next turn is to_turn + 1.
    std::expected<void, std::string> appendRewind(std::uint64_t to_turn);

    // Records that the following turns use `model`. resume() reports the
    // newest one as the metadata's model.
    std::expected<void, std::string> appendModel(std::string_view model);

    [[nodiscard]] std::expected<std::vector<SavedTurn>, std::string> readTurnsBefore(std::size_t cursor,
                                                                                     std::size_t maximum_bytes) const;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    [[nodiscard]] std::size_t turnCount() const { return turns_.size(); }

private:
    explicit ConversationFile(std::filesystem::path path) : path_(std::move(path)) {}

    std::expected<void, std::string> appendRecord(std::string_view record);
    [[nodiscard]] bool keepRunningRecord(std::string_view record) const;
    // Returns whether there was a turn to save.
    std::expected<bool, std::string> recoverRunningTurn();
    std::expected<void, std::string> removeUnterminatedTail(std::uint64_t record_offset);
    [[nodiscard]] std::expected<SavedTurn, std::string> readTurn(RecordSpan span) const;

    std::filesystem::path path_;
    // Open for appending, or no file when the conversation is read-only.
    io::File output_;
    std::uint64_t file_size_ = 0;
    // The copy of the running turn and how many items it has. The file is
    // locked, which tells other processes that the turn is still running.
    io::File running_turn_;
    std::size_t kept_items_ = 0;
    std::string running_checkpoint_;
    // Where turn n is saved: turns_[n - 1].
    std::vector<RecordSpan> turns_;
};

}  // namespace microcodex
