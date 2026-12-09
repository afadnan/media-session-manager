
#include "state/ConnectionStateMachine.hpp"

#include <algorithm>
#include <utility>

namespace msm {

// ============================================================
// Construction
// ============================================================

ConnectionStateMachine::ConnectionStateMachine(
    std::size_t maxHistorySize
)
    : maxHistorySize_(maxHistorySize) {
}

// ============================================================
// Transition Validation
// ============================================================

bool ConnectionStateMachine::isLegalTransition(
    ConnectionState current,
    ConnectionState next
) {
    if (current == next) {
        return false;
    }

    switch (current) {

        case ConnectionState::DISCONNECTED:
            return next == ConnectionState::CONNECTING;

        case ConnectionState::CONNECTING:
            return
                next == ConnectionState::CONNECTED ||
                next == ConnectionState::DISCONNECTED ||
                next == ConnectionState::RECONNECTING;

        case ConnectionState::CONNECTED:
            return
                next == ConnectionState::STREAMING ||
                next == ConnectionState::RECONNECTING ||
                next == ConnectionState::DISCONNECTED;

        case ConnectionState::STREAMING:
            return
                next == ConnectionState::CONNECTED ||
                next == ConnectionState::RECONNECTING ||
                next == ConnectionState::DISCONNECTED;

        case ConnectionState::RECONNECTING:
            return
                next == ConnectionState::CONNECTED ||
                next == ConnectionState::DISCONNECTED;
    }

    return false;
}

// ============================================================
// History Management
// ============================================================

void ConnectionStateMachine::appendHistory(
    const ConnectionTransition& transition
) {
    if (maxHistorySize_ == 0) {
        return;
    }

    history_.push_back(transition);

    if (history_.size() > maxHistorySize_) {
        history_.erase(
            history_.begin(),
            history_.begin() +
                static_cast<std::vector<ConnectionTransition>::difference_type>(
                    history_.size() - maxHistorySize_
                )
        );
    }
}

// ============================================================
// State Transition
// ============================================================

bool ConnectionStateMachine::transitionTo(
    ConnectionState newState,
    const std::string& reason
) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!isLegalTransition(state_, newState)) {
        return false;
    }

    ConnectionTransition transition;

    transition.previousState = state_;
    transition.newState = newState;
    transition.reason = reason;
    transition.timestamp = SteadyClock::now();

    state_ = newState;

    appendHistory(transition);

    return true;
}

// ============================================================
// Current State
// ============================================================

ConnectionState ConnectionStateMachine::currentState() const {
    std::lock_guard<std::mutex> lock(mutex_);

    return state_;
}

// ============================================================
// Transition Query
// ============================================================

bool ConnectionStateMachine::canTransitionTo(
    ConnectionState newState
) const {
    std::lock_guard<std::mutex> lock(mutex_);

    return isLegalTransition(state_, newState);
}

// ============================================================
// Connection Status
// ============================================================

bool ConnectionStateMachine::isConnected() const {
    std::lock_guard<std::mutex> lock(mutex_);

    return
        state_ == ConnectionState::CONNECTED ||
        state_ == ConnectionState::STREAMING;
}

bool ConnectionStateMachine::isStreaming() const {
    std::lock_guard<std::mutex> lock(mutex_);

    return state_ == ConnectionState::STREAMING;
}

// ============================================================
// History Snapshot
// ============================================================

std::vector<ConnectionTransition>
ConnectionStateMachine::history() const {
    std::lock_guard<std::mutex> lock(mutex_);

    return history_;
}

// ============================================================
// Clear History
// ============================================================

void ConnectionStateMachine::clearHistory() {
    std::lock_guard<std::mutex> lock(mutex_);

    history_.clear();
}

// ============================================================
// Explicit Reset
// ============================================================

void ConnectionStateMachine::reset(
    const std::string& reason
) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (state_ == ConnectionState::DISCONNECTED) {
        return;
    }

    ConnectionTransition transition;

    transition.previousState = state_;
    transition.newState = ConnectionState::DISCONNECTED;
    transition.reason = reason;
    transition.timestamp = SteadyClock::now();

    state_ = ConnectionState::DISCONNECTED;

    appendHistory(transition);
}

} // namespace msm
