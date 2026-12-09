
#pragma once

#include "protocol/SessionEvents.hpp"

#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

namespace msm {

class ConnectionStateMachine final {
public:

    // ========================================================
    // Construction
    // ========================================================

    explicit ConnectionStateMachine(
        std::size_t maxHistorySize = 100
    );

    ~ConnectionStateMachine() = default;

    ConnectionStateMachine(
        const ConnectionStateMachine&
    ) = delete;

    ConnectionStateMachine& operator=(
        const ConnectionStateMachine&
    ) = delete;

    // ========================================================
    // State Management
    // ========================================================

    /*
     * Attempts a state transition.
     *
     * Returns:
     *   true  - transition accepted
     *   false - transition rejected
     *
     * The current state remains unchanged on rejection.
     */
    bool transitionTo(
        ConnectionState newState,
        const std::string& reason
    );

    /*
     * Returns the current connection state.
     */
    ConnectionState currentState() const;

    /*
     * Checks whether a transition is legal without
     * modifying the state machine.
     */
    bool canTransitionTo(
        ConnectionState newState
    ) const;

    /*
     * Returns whether the device is connected sufficiently
     * for transport-level media control.
     */
    bool isConnected() const;

    /*
     * Returns whether the transport is actively streaming.
     */
    bool isStreaming() const;

    /*
     * Returns a snapshot of transition history.
     */
    std::vector<ConnectionTransition> history() const;

    /*
     * Clears transition history without changing state.
     */
    void clearHistory();

    /*
     * Resets the state machine to DISCONNECTED.
     *
     * Reset is intentionally explicit and records a transition.
     */
    void reset(const std::string& reason);

private:

    // ========================================================
    // Internal State
    // ========================================================

    static bool isLegalTransition(
        ConnectionState current,
        ConnectionState next
    );

    void appendHistory(
        const ConnectionTransition& transition
    );

    mutable std::mutex mutex_;

    ConnectionState state_{
        ConnectionState::DISCONNECTED
    };

    std::vector<ConnectionTransition> history_;

    const std::size_t maxHistorySize_;
};

} // namespace msm
