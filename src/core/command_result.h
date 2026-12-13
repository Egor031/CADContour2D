#pragma once

#include "density_map_id.h"

#include <optional>

namespace cadcontour {

enum class CommandOutcome { Applied, NoChange, Rejected, ConfirmationRequired };
enum class CommandError { InvalidValue, NoProject, UnsafeState, Busy, ResourceUnavailable };
enum class ErrorDetail { CellMustBeFiniteAndPositive, RevisionExhausted,
                         IdentityExhausted, HistoryExhausted, ReentrantCommand,
                         WrongThread, ShuttingDown, OperationIdExhausted,
                         ImportRequired, ReplacementNotConfirmed, ContextEpochExhausted, OutOfMemory,
                         DatasetUnavailable, UnknownDensityMap, PreciseResetRequestStale };

enum class DensitySelectionAction { Select, Undo, Redo };

struct PreciseResetRequest {
    std::array<std::byte, 16> token;
    DensitySelectionAction action;
    std::optional<DensityMapId> target;
    bool operator==(const PreciseResetRequest &) const = default;
};

struct CommandFailure {
    CommandError category;
    std::optional<ErrorDetail> detail;
    std::optional<double> attemptedValue;
};

struct CommandResult {
    CommandOutcome outcome;
    std::optional<CommandFailure> failure;
    std::optional<PreciseResetRequest> confirmation = {};

    static CommandResult applied() { return {CommandOutcome::Applied, std::nullopt}; }
    static CommandResult noChange() { return {CommandOutcome::NoChange, std::nullopt}; }
    static CommandResult confirmationRequired(PreciseResetRequest request)
    { return {CommandOutcome::ConfirmationRequired, std::nullopt, request}; }
    static CommandResult rejected(CommandError category,
                                  std::optional<ErrorDetail> detail = std::nullopt,
                                  std::optional<double> value = std::nullopt)
    {
        return {CommandOutcome::Rejected, CommandFailure{category, detail, value}};
    }
};

} // namespace cadcontour
