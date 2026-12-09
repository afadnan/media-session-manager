
#pragma once

#include "protocol/SessionEvents.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace msm {

// ============================================================
// Transport Event Callbacks
// ============================================================

struct TransportCallbacks {

    std::function<void(const DeviceEvent&)>
        onDeviceEvent;

    std::function<void(
        const DeviceId&,
        const MediaMetadata&
    )> onMetadata;

    std::function<void(const InterruptionEvent&)>
        onInterruption;

    std::function<void(const SessionError&)>
        onError;
};

// ============================================================
// Command Completion Callback
// ============================================================

using CommandCallback =
    std::function<void(const CommandResult&)>;

// ============================================================
// Base Transport Configuration
// ============================================================

struct TransportConfig {

    TransportType type{TransportType::MOCK};

};

// ============================================================
// Abstract Transport Interface
// ============================================================

class ITransport {
public:

    ITransport() = default;

    virtual ~ITransport() = default;

    ITransport(const ITransport&) = delete;

    ITransport& operator=(
        const ITransport&
    ) = delete;

    // --------------------------------------------------------
    // Lifecycle
    // --------------------------------------------------------

    virtual ErrorCode start(
        TransportCallbacks callbacks
    ) = 0;

    virtual void stop() = 0;

    virtual bool isRunning() const = 0;

    // --------------------------------------------------------
    // Pairing
    // --------------------------------------------------------

    virtual ErrorCode pairDevice(
        const DeviceId& deviceId
    ) = 0;

    virtual ErrorCode unpairDevice(
        const DeviceId& deviceId
    ) = 0;

    virtual bool isPaired(
        const DeviceId& deviceId
    ) const = 0;

    // --------------------------------------------------------
    // Connection
    // --------------------------------------------------------

    virtual ErrorCode connect(
        const DeviceId& deviceId
    ) = 0;

    virtual ErrorCode disconnect(
        const DeviceId& deviceId
    ) = 0;

    virtual bool isConnected(
        const DeviceId& deviceId
    ) const = 0;

    // --------------------------------------------------------
    // Media Streaming
    // --------------------------------------------------------

    virtual ErrorCode startStreaming(
        const DeviceId& deviceId
    ) = 0;

    virtual ErrorCode stopStreaming(
        const DeviceId& deviceId
    ) = 0;

    virtual bool isStreaming(
        const DeviceId& deviceId
    ) const = 0;

    // --------------------------------------------------------
    // Media Commands
    // --------------------------------------------------------

    /*
     * ErrorCode::NONE means the transport accepted the command.
     *
     * The callback reports the eventual completion.
     *
     * A non-NONE return means the command was not accepted,
     * and the callback will not be invoked.
     */
    virtual ErrorCode sendCommand(
        const MediaCommand& command,
        CommandCallback callback
    ) = 0;

};

// ============================================================
// Mock Transport Configuration
// ============================================================

struct MockTransportConfig : TransportConfig {

    std::chrono::milliseconds eventLatency{20};

    std::chrono::milliseconds commandLatency{50};

    bool automaticCommandAcknowledgment{true};

};

// ============================================================
// Mock Transport Simulation Interface
// ============================================================

class IMockTransport : public ITransport {
public:

    ~IMockTransport() override = default;

    // --------------------------------------------------------
    // Metadata Simulation
    // --------------------------------------------------------

    virtual ErrorCode simulateMetadata(
        const DeviceId& deviceId,
        const MediaMetadata& metadata,
        std::chrono::milliseconds delay =
            std::chrono::milliseconds{0}
    ) = 0;

    // --------------------------------------------------------
    // Call / Audio Focus Simulation
    // --------------------------------------------------------

    virtual ErrorCode simulateInterruption(
        const InterruptionEvent& event,
        std::chrono::milliseconds delay =
            std::chrono::milliseconds{0}
    ) = 0;

    // --------------------------------------------------------
    // Link Failure Simulation
    // --------------------------------------------------------

    virtual ErrorCode simulateLinkDrop(
        const DeviceId& deviceId,
        std::chrono::milliseconds delay =
            std::chrono::milliseconds{0}
    ) = 0;

    // --------------------------------------------------------
    // Reconnection Simulation
    // --------------------------------------------------------

    virtual ErrorCode simulateReconnect(
        const DeviceId& deviceId,
        std::chrono::milliseconds delay =
            std::chrono::milliseconds{0}
    ) = 0;

    // --------------------------------------------------------
    // Command Failure Injection
    // --------------------------------------------------------

    virtual ErrorCode dropLinkDuringNextCommand(
        const DeviceId& deviceId
    ) = 0;

    // --------------------------------------------------------
    // Manual Command Acknowledgment
    // --------------------------------------------------------

    virtual ErrorCode acknowledgeCommand(
        CommandId commandId,
        CommandStatus status,
        std::string message = {}
    ) = 0;

    // --------------------------------------------------------
    // Pending Command Inspection
    // --------------------------------------------------------

    virtual std::size_t pendingCommandCount() const = 0;

};

// ============================================================
// Mock Transport Factory
// ============================================================

std::unique_ptr<IMockTransport> createMockTransport(
    const MockTransportConfig& config = {}
);

} // namespace msm
