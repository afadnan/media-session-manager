
#pragma once

#include "protocol/SessionEvents.hpp"
#include "transport/ITransport.hpp"
#include <cstddef>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace msm {

// ============================================================
// Manager Configuration
// ============================================================

struct MediaSessionManagerConfig {

    ArbitrationPolicy arbitrationPolicy{
        ArbitrationPolicy::NEWEST_ACTIVE_STREAM
    };

    std::size_t maxTransitionHistory{100};

    bool automaticReconnection{true};

    std::size_t maxReconnectAttempts{5};

    std::chrono::milliseconds initialReconnectDelay{250};

    std::chrono::milliseconds maxReconnectDelay{5000};

};

// ============================================================
// Manager Event Callbacks
// ============================================================

struct MediaSessionManagerCallbacks {

    // Called when session information changes.
    std::function<void(const MediaSessionInfo&)>
        onSessionUpdated;

    // Called when a device changes connection state.
    std::function<void(
        const DeviceId&,
        const ConnectionTransition&
    )> onConnectionStateChanged;

    // Called when a media command completes.
    std::function<void(const CommandResult&)>
        onCommandCompleted;

    // Called when an interruption occurs.
    std::function<void(const InterruptionEvent&)>
        onInterruption;

    // Called when an error occurs.
    std::function<void(const SessionError&)>
        onError;

    // Called when the active session changes.
    std::function<void(
        const std::optional<SessionId>&
    )> onActiveSessionChanged;

};

// ============================================================
// Device Information Snapshot
// ============================================================

struct ManagedDeviceInfo {

    DeviceId deviceId;

    TransportType transport{TransportType::MOCK};

    ConnectionState connectionState{
        ConnectionState::DISCONNECTED
    };

    bool isPaired{false};

    bool isConnected{false};

    bool isStreaming{false};

    std::optional<SessionId> sessionId;

};

// ============================================================
// Media Session Manager
// ============================================================

class MediaSessionManager final {
public:

    // --------------------------------------------------------
    // Construction
    // --------------------------------------------------------

    explicit MediaSessionManager(
        std::unique_ptr<ITransport> transport,
        const MediaSessionManagerConfig& config = {}
    );

    ~MediaSessionManager();

    MediaSessionManager(
        const MediaSessionManager&
    ) = delete;

    MediaSessionManager& operator=(
        const MediaSessionManager&
    ) = delete;

    MediaSessionManager(
        MediaSessionManager&&
    ) = delete;

    MediaSessionManager& operator=(
        MediaSessionManager&&
    ) = delete;

    // --------------------------------------------------------
    // Lifecycle
    // --------------------------------------------------------

    ErrorCode start(
        MediaSessionManagerCallbacks callbacks = {}
    );

    void stop();

    bool isRunning() const;

    // --------------------------------------------------------
    // Device Pairing
    // --------------------------------------------------------

    ErrorCode pairDevice(
        const DeviceId& deviceId
    );

    ErrorCode unpairDevice(
        const DeviceId& deviceId
    );

    // --------------------------------------------------------
    // Device Connection
    // --------------------------------------------------------

    ErrorCode connectDevice(
        const DeviceId& deviceId
    );

    ErrorCode disconnectDevice(
        const DeviceId& deviceId
    );

    // --------------------------------------------------------
    // Media Streaming
    // --------------------------------------------------------

    ErrorCode startStreaming(
        const DeviceId& deviceId
    );

    ErrorCode stopStreaming(
        const DeviceId& deviceId
    );

    // --------------------------------------------------------
    // Device Information
    // --------------------------------------------------------

    std::optional<ManagedDeviceInfo> getDeviceInfo(
        const DeviceId& deviceId
    ) const;

    std::vector<ManagedDeviceInfo> getDevices() const;

    // --------------------------------------------------------
    // Session Information
    // --------------------------------------------------------

    std::optional<MediaSessionInfo> getSession(
        const SessionId& sessionId
    ) const;

    std::optional<MediaSessionInfo> getSessionForDevice(
        const DeviceId& deviceId
    ) const;

    std::vector<MediaSessionInfo> getSessions() const;

    // --------------------------------------------------------
    // Active Session Management
    // --------------------------------------------------------

    ErrorCode selectActiveSession(
        const SessionId& sessionId
    );

    std::optional<SessionId> getActiveSession() const;

    ErrorCode setArbitrationPolicy(
        ArbitrationPolicy policy
    );

    // --------------------------------------------------------
    // Media Commands
    // --------------------------------------------------------

    /*
     * commandId, sessionId, and deviceId must be valid.
     *
     * ErrorCode::NONE means the command was accepted.
     *
     * Completion is reported through:
     *   1. The supplied callback.
     *   2. The manager's onCommandCompleted callback.
     *
     * The manager enforces command.timeout independently
     * of transport acknowledgement.
     */

    ErrorCode sendCommand(
        MediaCommand command,
        CommandCallback callback = {}
    );

    ErrorCode cancelCommand(
        CommandId commandId
    );

    std::size_t pendingCommandCount() const;

    // --------------------------------------------------------
    // Connection History
    // --------------------------------------------------------

    std::vector<ConnectionTransition> getConnectionHistory(
        const DeviceId& deviceId
    ) const;

private:

    // Implementation is hidden to keep synchronization,
    // timers, and transport internals out of the public API.

    class Impl;

    std::unique_ptr<Impl> impl_;

};

} // namespace msm
