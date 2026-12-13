#pragma once

#include "application/project_controller.h"

#include <limits>

namespace cadcontour {

class ProjectStateTestAccess {
public:
    static void setDataset(ProjectState &state, ImportedDataset data) { state.dataset_ = std::move(data); }
    static void setRevision(ProjectState &state, std::uint64_t value) { state.inputRevision_ = value; }
    static void setWorkingRevision(ProjectState &state, std::uint64_t value) { state.workingRevision_ = value; }
    static void setBuildRevision(ProjectState &state, std::uint64_t value) { state.buildRevision_ = value; }
    static void changeRoughInputs(ProjectState &state) { ++state.workingRevision_; }
};

class ProjectControllerTestAccess {
public:
    static void setDataset(ProjectController &controller, ImportedDataset data)
    { ProjectStateTestAccess::setDataset(controller.session_->state, std::move(data)); }
    // Domain/Undo/verification fixture only. Production creates sessions through import.
    static CommandResult newProject(ProjectController &controller)
    {
        const auto entry = controller.checkEntry();
        if (entry.outcome == CommandOutcome::Rejected)
            return entry;
        if (controller.lastIdentity_ == std::numeric_limits<std::uint64_t>::max())
            return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::IdentityExhausted);
        auto candidate = std::make_unique<ProjectController::ProjectSession>(
            ProjectState(controller.lastIdentity_ + 1));
        controller.executing_ = true;
        controller.invalidateOperation();
        controller.verification_.reset();
        controller.previousVerification_.reset();
        controller.session_.swap(candidate);
        ++controller.lastIdentity_;
        ++controller.contextEpoch_;
        emit controller.stateChanged();
        controller.finishCommand();
        return CommandResult::applied();
    }
    static void setRevision(ProjectController &controller, std::uint64_t value)
    {
        ProjectStateTestAccess::setRevision(controller.session_->state, value);
    }
    static void setLastIdentity(ProjectController &controller, std::uint64_t value)
    {
        controller.lastIdentity_ = value;
    }
    static void setWorkingRevision(ProjectController &controller, std::uint64_t value)
    { ProjectStateTestAccess::setWorkingRevision(controller.session_->state, value); }
    static void setBuildRevision(ProjectController &controller, std::uint64_t value)
    { ProjectStateTestAccess::setBuildRevision(controller.session_->state, value); }
    static void changeRoughInputs(ProjectController &controller)
    { ProjectStateTestAccess::changeRoughInputs(controller.session_->state); }
    static void changePreciseInputs(ProjectController &controller)
    { ++controller.session_->preciseRevision; }
    static void beginPrecise(ProjectController &controller, std::shared_ptr<const void> data = {},
                             std::shared_ptr<const void> history = {})
    {
        struct TestPrecise final : ProjectController::PreciseStageState {
            std::shared_ptr<const void> data;
            std::shared_ptr<const void> history;
        };
        auto precise = std::make_unique<TestPrecise>();
        precise->data = std::move(data);
        precise->history = std::move(history);
        controller.session_->precise = std::move(precise);
        changePreciseInputs(controller);
    }
    static bool preciseStarted(const ProjectController &controller)
    { return controller.preciseStarted(); }
    static int count(const ProjectController &controller) { return controller.session_ ? controller.session_->history.count() : 0; }
    static int index(const ProjectController &controller) { return controller.session_ ? controller.session_->history.index() : 0; }
};

} // namespace cadcontour
