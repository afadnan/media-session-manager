
#include "transport/ITransport.hpp"

#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace msm {
namespace {

// ============================================================
// Internal Scheduler Types
// ============================================================

using Task = std::function<void()>;

using ScheduledTasks =
    std::multimap<MonotonicTimestamp, Task>;

// ============================================================
// Mock Transport
// ============================================================

class MockTransport final : public IMockTransport {
public:

    explicit MockTransport(MockTransportConfig config)
        : config_(std::move(config)) {

        // This implementation always represents a mock link.
        config_.type = TransportType::MOCK;
    }

    ~MockTransport() override {
        stop();
    }

    MockTransport(const MockTransport&) = delete;

    MockTransport& operator=(
        const MockTransport&
    ) = delete;

    // ========================================================
    // Lifecycle
    // ========================================================

    ErrorCode start(
        TransportCallbacks callbacks
    ) override {

        std::lock_guard<std::mutex> lifecycleLock(
            lifecycleMutex_
        );

        std::lock_guard<std::mutex> lock(mutex_);

        if (running_ || worker_.joinable()) {
            return ErrorCode::INVALID_STATE_TRANSITION;
        }

        if (config_.eventLatency.count() < 0 ||
            config_.commandLatency.count() < 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        callbacks_ = std::move(callbacks);

        stopping_ = false;
        running_ = true;

        try {

            worker_ = std::thread(
                &MockTransport::workerLoop,
                this
            );

        } catch (...) {

            running_ = false;
            stopping_ = false;

            callbacks_ = {};

            return ErrorCode::INTERNAL_ERROR;
        }

        return ErrorCode::NONE;
    }

    void stop() override {

        std::vector<CancelledCommand> cancelled;

        bool calledFromWorker = false;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            calledFromWorker =
                workerThreadId_ ==
                std::this_thread::get_id();

            if (calledFromWorker) {

                requestStopLocked(cancelled);

            }
        }

        // A worker callback may request shutdown.
        // It signals shutdown but must not join itself.
        if (calledFromWorker) {

            condition_.notify_all();

            completeCancelledCommands(
                cancelled,
                ErrorCode::COMMAND_CANCELLED,
                "Transport stopped from callback"
            );

            return;
        }

        std::unique_lock<std::mutex> lifecycleLock(
            lifecycleMutex_
        );

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_ && !worker_.joinable()) {
                return;
            }

            requestStopLocked(cancelled);
        }

        condition_.notify_all();

        if (worker_.joinable()) {
            worker_.join();
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            workerThreadId_ = std::thread::id{};

            stopping_ = false;

            callbacks_ = {};
        }

        // Allow callbacks to re-enter start/stop safely.
        lifecycleLock.unlock();

        completeCancelledCommands(
            cancelled,
            ErrorCode::COMMAND_CANCELLED,
            "Transport stopped"
        );
    }

    bool isRunning() const override {

        std::lock_guard<std::mutex> lock(mutex_);

        return running_;
    }

    // ========================================================
    // Pairing
    // ========================================================

    ErrorCode pairDevice(
        const DeviceId& deviceId
    ) override {

        if (deviceId.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            DeviceRecord& device = devices_[deviceId];

            if (device.paired) {
                return ErrorCode::NONE;
            }

            device.paired = true;
        }

        emitDeviceEvent(
            deviceId,
            DeviceEventType::PAIRED,
            "Device paired"
        );

        return ErrorCode::NONE;
    }

    ErrorCode unpairDevice(
        const DeviceId& deviceId
    ) override {

        if (deviceId.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        std::vector<CancelledCommand> cancelled;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            auto it = devices_.find(deviceId);

            if (it == devices_.end() ||
                !it->second.paired) {

                return ErrorCode::DEVICE_NOT_FOUND;
            }

            it->second.paired = false;
            it->second.connected = false;
            it->second.streaming = false;

            dropNextCommand_.erase(deviceId);

            collectPendingCommands(
                deviceId,
                cancelled
            );
        }

        completeCancelledCommands(
            cancelled,
            ErrorCode::COMMAND_CANCELLED,
            "Device unpaired"
        );

        emitDeviceEvent(
            deviceId,
            DeviceEventType::UNPAIRED,
            "Device unpaired"
        );

        return ErrorCode::NONE;
    }

    bool isPaired(
        const DeviceId& deviceId
    ) const override {

        std::lock_guard<std::mutex> lock(mutex_);

        const auto it = devices_.find(deviceId);

        return it != devices_.end() &&
               it->second.paired;
    }

    // ========================================================
    // Connection Management
    // ========================================================

    ErrorCode connect(
        const DeviceId& deviceId
    ) override {

        if (deviceId.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            auto it = devices_.find(deviceId);

            if (it == devices_.end() ||
                !it->second.paired) {

                return ErrorCode::DEVICE_NOT_FOUND;
            }

            if (it->second.connected) {
                return ErrorCode::NONE;
            }

            it->second.connected = true;
        }

        emitDeviceEvent(
            deviceId,
            DeviceEventType::CONNECTED,
            "Transport connection established"
        );

        return ErrorCode::NONE;
    }

    ErrorCode disconnect(
        const DeviceId& deviceId
    ) override {

        if (deviceId.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        std::vector<CancelledCommand> cancelled;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            auto it = devices_.find(deviceId);

            if (it == devices_.end() ||
                !it->second.connected) {

                return ErrorCode::DEVICE_NOT_CONNECTED;
            }

            it->second.connected = false;
            it->second.streaming = false;

            collectPendingCommands(
                deviceId,
                cancelled
            );
        }

        completeCancelledCommands(
            cancelled,
            ErrorCode::COMMAND_CANCELLED,
            "Device disconnected"
        );

        emitDeviceEvent(
            deviceId,
            DeviceEventType::DISCONNECTED,
            "Transport disconnected"
        );

        return ErrorCode::NONE;
    }

    bool isConnected(
        const DeviceId& deviceId
    ) const override {

        std::lock_guard<std::mutex> lock(mutex_);

        const auto it = devices_.find(deviceId);

        return it != devices_.end() &&
               it->second.connected;
    }

    // ========================================================
    // Media Streaming
    // ========================================================

    ErrorCode startStreaming(
        const DeviceId& deviceId
    ) override {

        if (deviceId.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            auto it = devices_.find(deviceId);

            if (it == devices_.end() ||
                !it->second.connected) {

                return ErrorCode::DEVICE_NOT_CONNECTED;
            }

            if (it->second.streaming) {
                return ErrorCode::NONE;
            }

            it->second.streaming = true;
        }

        emitDeviceEvent(
            deviceId,
            DeviceEventType::STREAM_STARTED,
            "Media stream started"
        );

        return ErrorCode::NONE;
    }

    ErrorCode stopStreaming(
        const DeviceId& deviceId
    ) override {

        if (deviceId.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            auto it = devices_.find(deviceId);

            if (it == devices_.end() ||
                !it->second.streaming) {

                return ErrorCode::INVALID_STATE_TRANSITION;
            }

            it->second.streaming = false;
        }

        emitDeviceEvent(
            deviceId,
            DeviceEventType::STREAM_STOPPED,
            "Media stream stopped"
        );

        return ErrorCode::NONE;
    }

    bool isStreaming(
        const DeviceId& deviceId
    ) const override {

        std::lock_guard<std::mutex> lock(mutex_);

        const auto it = devices_.find(deviceId);

        return it != devices_.end() &&
               it->second.streaming;
    }

    // ========================================================
    // Outgoing Media Commands
    // ========================================================

    ErrorCode sendCommand(
        const MediaCommand& command,
        CommandCallback callback
    ) override {

        if (command.commandId == 0 ||
            command.deviceId.empty() ||
            !callback) {

            return ErrorCode::INVALID_ARGUMENT;
        }

        if (command.timeout.count() <= 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        bool injectLinkDrop = false;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            auto deviceIt = devices_.find(
                command.deviceId
            );

            if (deviceIt == devices_.end() ||
                !deviceIt->second.connected) {

                return ErrorCode::DEVICE_NOT_CONNECTED;
            }

            if (pendingCommands_.count(
                    command.commandId
                ) != 0) {

                return ErrorCode::INVALID_ARGUMENT;
            }

            pendingCommands_.emplace(
                command.commandId,
                PendingCommand{
                    command.deviceId,
                    std::move(callback)
                }
            );

            auto dropIt = dropNextCommand_.find(
                command.deviceId
            );

            if (dropIt != dropNextCommand_.end()) {

                injectLinkDrop = true;

                dropNextCommand_.erase(dropIt);
            }
        }

        if (injectLinkDrop) {

            const auto dropDelay =
                config_.commandLatency / 2;

            const ErrorCode result = simulateLinkDrop(
                command.deviceId,
                dropDelay
            );

            if (result != ErrorCode::NONE) {

                handleLinkDrop(command.deviceId);
            }
        }

        if (config_.automaticCommandAcknowledgment) {

            const bool scheduled = schedule(
                config_.commandLatency,
                [this, commandId = command.commandId]() {

                    acknowledgeCommand(
                        commandId,
                        CommandStatus::ACKNOWLEDGED,
                        "Mock command acknowledged"
                    );
                }
            );

            if (!scheduled) {
                // Shutdown or cancellation may already have
                // resolved the command.
                return ErrorCode::NONE;
            }
        }

        return ErrorCode::NONE;
    }

    // ========================================================
    // Metadata Simulation
    // ========================================================

    ErrorCode simulateMetadata(
        const DeviceId& deviceId,
        const MediaMetadata& metadata,
        std::chrono::milliseconds delay
    ) override {

        if (deviceId.empty() || delay.count() < 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            auto it = devices_.find(deviceId);

            if (it == devices_.end() ||
                !it->second.connected) {

                return ErrorCode::DEVICE_NOT_CONNECTED;
            }

            if (!callbacks_.onMetadata) {
                return ErrorCode::NONE;
            }

            const auto callback = callbacks_.onMetadata;

            // Capture callback and payload by value.
            return scheduleLocked(
                delay,
                [callback, deviceId, metadata]() {
                    callback(deviceId, metadata);
                }
            )
                ? ErrorCode::NONE
                : ErrorCode::TRANSPORT_UNAVAILABLE;
        }
    }

    // ========================================================
    // Call / Audio Focus Simulation
    // ========================================================

    ErrorCode simulateInterruption(
        const InterruptionEvent& event,
        std::chrono::milliseconds delay
    ) override {

        if (delay.count() < 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            if (!callbacks_.onInterruption) {
                return ErrorCode::NONE;
            }

            const auto callback = callbacks_.onInterruption;

            return scheduleLocked(
                delay,
                [callback, event]() {
                    callback(event);
                }
            )
                ? ErrorCode::NONE
                : ErrorCode::TRANSPORT_UNAVAILABLE;
        }
    }

    // ========================================================
    // Link Failure Simulation
    // ========================================================

    ErrorCode simulateLinkDrop(
        const DeviceId& deviceId,
        std::chrono::milliseconds delay
    ) override {

        if (deviceId.empty() || delay.count() < 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            auto it = devices_.find(deviceId);

            if (it == devices_.end() ||
                !it->second.connected) {

                return ErrorCode::DEVICE_NOT_CONNECTED;
            }

            return scheduleLocked(
                delay,
                [this, deviceId]() {
                    handleLinkDrop(deviceId);
                }
            )
                ? ErrorCode::NONE
                : ErrorCode::TRANSPORT_UNAVAILABLE;
        }
    }

    // ========================================================
    // Reconnection Simulation
    // ========================================================

    ErrorCode simulateReconnect(
        const DeviceId& deviceId,
        std::chrono::milliseconds delay
    ) override {

        if (deviceId.empty() || delay.count() < 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return ErrorCode::TRANSPORT_UNAVAILABLE;
            }

            auto it = devices_.find(deviceId);

            if (it == devices_.end() ||
                !it->second.paired) {

                return ErrorCode::DEVICE_NOT_FOUND;
            }

            if (it->second.connected) {
                return ErrorCode::INVALID_STATE_TRANSITION;
            }

            return scheduleLocked(
                delay,
                [this, deviceId]() {
                    handleReconnect(deviceId);
                }
            )
                ? ErrorCode::NONE
                : ErrorCode::TRANSPORT_UNAVAILABLE;
        }
    }

    // ========================================================
    // Command Failure Injection
    // ========================================================

    ErrorCode dropLinkDuringNextCommand(
        const DeviceId& deviceId
    ) override {

        if (deviceId.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return ErrorCode::TRANSPORT_UNAVAILABLE;
        }

        auto it = devices_.find(deviceId);

        if (it == devices_.end() ||
            !it->second.connected) {

            return ErrorCode::DEVICE_NOT_CONNECTED;
        }

        dropNextCommand_[deviceId] = true;

        return ErrorCode::NONE;
    }

    // ========================================================
    // Manual Command Acknowledgment
    // ========================================================

    ErrorCode acknowledgeCommand(
        CommandId commandId,
        CommandStatus status,
        std::string message
    ) override {

        if (commandId == 0 ||
            status == CommandStatus::PENDING) {

            return ErrorCode::INVALID_ARGUMENT;
        }

        CommandCallback callback;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            auto it = pendingCommands_.find(commandId);

            if (it == pendingCommands_.end()) {
                return ErrorCode::COMMAND_CANCELLED;
            }

            callback = std::move(it->second.callback);

            pendingCommands_.erase(it);
        }

        ErrorCode error = ErrorCode::NONE;

        switch (status) {

            case CommandStatus::ACKNOWLEDGED:
                error = ErrorCode::NONE;
                break;

            case CommandStatus::REJECTED:
                error = ErrorCode::COMMAND_REJECTED;
                break;

            case CommandStatus::TIMED_OUT:
                error = ErrorCode::COMMAND_TIMEOUT;
                break;

            case CommandStatus::CANCELLED:
                error = ErrorCode::COMMAND_CANCELLED;
                break;

            case CommandStatus::FAILED:
                error = ErrorCode::TRANSPORT_ERROR;
                break;

            case CommandStatus::PENDING:
                return ErrorCode::INVALID_ARGUMENT;
        }

        CommandResult result;

        result.commandId = commandId;
        result.status = status;
        result.errorCode = error;
        result.message = std::move(message);
        result.completedAt = SteadyClock::now();

        // The command has already been removed from the
        // pending registry. Callback re-entry is safe.
        invokeCommandCallback(callback, result);

        return ErrorCode::NONE;
    }

    // ========================================================
    // Pending Command Inspection
    // ========================================================

    std::size_t pendingCommandCount() const override {

        std::lock_guard<std::mutex> lock(mutex_);

        return pendingCommands_.size();
    }

private:

    // ========================================================
    // Internal Device Record
    // ========================================================

    struct DeviceRecord {

        bool paired{false};

        bool connected{false};

        bool streaming{false};

    };

    // ========================================================
    // Pending Command
    // ========================================================

    struct PendingCommand {

        DeviceId deviceId;

        CommandCallback callback;

    };

    // ========================================================
    // Cancelled Command
    // ========================================================

    struct CancelledCommand {

        CommandId commandId{0};

        CommandCallback callback;

    };

    // ========================================================
    // Request Shutdown
    // ========================================================

    void requestStopLocked(
        std::vector<CancelledCommand>& cancelled
    ) {

        running_ = false;

        stopping_ = true;

        scheduledTasks_.clear();

        for (auto& entry : pendingCommands_) {

            cancelled.push_back(
                CancelledCommand{
                    entry.first,
                    std::move(entry.second.callback)
                }
            );
        }

        pendingCommands_.clear();
    }

    // ========================================================
    // Scheduler
    // ========================================================

    bool schedule(
        std::chrono::milliseconds delay,
        Task task
    ) {

        if (delay.count() < 0 || !task) {
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_ || stopping_) {
                return false;
            }

            scheduledTasks_.emplace(
                SteadyClock::now() + delay,
                std::move(task)
            );
        }

        condition_.notify_one();

        return true;
    }

    bool scheduleLocked(
        std::chrono::milliseconds delay,
        Task task
    ) {

        if (delay.count() < 0 ||
            !task ||
            !running_ ||
            stopping_) {

            return false;
        }

        scheduledTasks_.emplace(
            SteadyClock::now() + delay,
            std::move(task)
        );

        condition_.notify_one();

        return true;
    }

    // ========================================================
    // Worker Thread
    // ========================================================

    void workerLoop() {

        {
            std::lock_guard<std::mutex> lock(mutex_);

            workerThreadId_ = std::this_thread::get_id();
        }

        while (true) {

            Task task;

            {
                std::unique_lock<std::mutex> lock(mutex_);

                while (true) {

                    if (stopping_) {
                        return;
                    }

                    if (scheduledTasks_.empty()) {

                        condition_.wait(
                            lock,
                            [this]() {
                                return stopping_ ||
                                       !scheduledTasks_.empty();
                            }
                        );

                        continue;
                    }

                    auto it = scheduledTasks_.begin();

                    const auto deadline = it->first;

                    const auto now = SteadyClock::now();

                    if (now < deadline) {

                        condition_.wait_until(
                            lock,
                            deadline
                        );

                        // Re-evaluate the queue because another
                        // event may have been scheduled earlier.
                        continue;
                    }

                    task = std::move(it->second);

                    scheduledTasks_.erase(it);

                    break;
                }
            }

            // Never execute application callbacks under mutex_.
            try {

                task();

            } catch (...) {

                // Isolate application callback exceptions.
                // A callback failure must not terminate the
                // transport worker.
            }
        }
    }

    // ========================================================
    // Device Event Delivery
    // ========================================================

    void emitDeviceEvent(
        const DeviceId& deviceId,
        DeviceEventType type,
        const std::string& description
    ) {

        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_ ||
            !callbacks_.onDeviceEvent) {

            return;
        }

        DeviceEvent event;

        event.type = type;

        event.deviceId = deviceId;

        event.transport = config_.type;

        event.timestamp = SteadyClock::now();

        event.description = description;

        const auto callback = callbacks_.onDeviceEvent;

        scheduleLocked(
            config_.eventLatency,
            [callback, event]() {
                callback(event);
            }
        );
    }

    // ========================================================
    // Error Event Delivery
    // ========================================================

    void emitError(
        const DeviceId& deviceId,
        ErrorCode code,
        const std::string& message
    ) {

        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_ ||
            !callbacks_.onError) {

            return;
        }

        SessionError error;

        error.code = code;

        error.deviceId = deviceId;

        error.message = message;

        error.timestamp = SteadyClock::now();

        const auto callback = callbacks_.onError;

        scheduleLocked(
            config_.eventLatency,
            [callback, error]() {
                callback(error);
            }
        );
    }

    // ========================================================
    // Collect Pending Commands
    // ========================================================

    void collectPendingCommands(
        const DeviceId& deviceId,
        std::vector<CancelledCommand>& cancelled
    ) {

        auto it = pendingCommands_.begin();

        while (it != pendingCommands_.end()) {

            if (it->second.deviceId == deviceId) {

                cancelled.push_back(
                    CancelledCommand{
                        it->first,
                        std::move(it->second.callback)
                    }
                );

                it = pendingCommands_.erase(it);

            } else {

                ++it;
            }
        }
    }

    // ========================================================
    // Command Completion
    // ========================================================

    static void invokeCommandCallback(
        const CommandCallback& callback,
        const CommandResult& result
    ) noexcept {

        if (!callback) {
            return;
        }

        try {

            callback(result);

        } catch (...) {

            // Application callback exceptions must not
            // escape into transport internals.
        }
    }

    static void completeCancelledCommands(
        const std::vector<CancelledCommand>& commands,
        ErrorCode error,
        const std::string& message
    ) {

        for (const auto& command : commands) {

            CommandResult result;

            result.commandId = command.commandId;

            result.status = CommandStatus::CANCELLED;

            result.errorCode = error;

            result.message = message;

            result.completedAt = SteadyClock::now();

            invokeCommandCallback(
                command.callback,
                result
            );
        }
    }

    // ========================================================
    // Link Drop Handler
    // ========================================================

    void handleLinkDrop(
        const DeviceId& deviceId
    ) {

        std::vector<CancelledCommand> cancelled;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return;
            }

            auto it = devices_.find(deviceId);

            if (it == devices_.end() ||
                !it->second.connected) {

                return;
            }

            it->second.connected = false;

            it->second.streaming = false;

            collectPendingCommands(
                deviceId,
                cancelled
            );
        }

        completeCancelledCommands(
            cancelled,
            ErrorCode::LINK_LOST,
            "Transport link lost"
        );

        emitDeviceEvent(
            deviceId,
            DeviceEventType::LINK_LOST,
            "Simulated transport link failure"
        );
    }

    // ========================================================
    // Reconnection Handler
    // ========================================================

    void handleReconnect(
        const DeviceId& deviceId
    ) {

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!running_) {
                return;
            }

            auto it = devices_.find(deviceId);

            if (it == devices_.end() ||
                !it->second.paired) {

                return;
            }

            if (it->second.connected) {
                return;
            }

            it->second.connected = true;

            // Streaming is not automatically restored.
            // The session manager decides whether playback
            // should resume after reconnecting.
            it->second.streaming = false;
        }

        emitDeviceEvent(
            deviceId,
            DeviceEventType::RECONNECTED,
            "Transport link re-established"
        );
    }

    // ========================================================
    // Internal State
    // ========================================================

    MockTransportConfig config_;

    mutable std::mutex mutex_;

    // Serializes external start/stop lifecycle operations.
    std::mutex lifecycleMutex_;

    std::condition_variable condition_;

    bool running_{false};

    bool stopping_{false};

    std::thread worker_;

    std::thread::id workerThreadId_{};

    ScheduledTasks scheduledTasks_;

    TransportCallbacks callbacks_;

    std::unordered_map<
        DeviceId,
        DeviceRecord
    > devices_;

    std::unordered_map<
        CommandId,
        PendingCommand
    > pendingCommands_;

    std::unordered_map<
        DeviceId,
        bool
    > dropNextCommand_;
};

// ============================================================
// Factory
// ============================================================

} // namespace

std::unique_ptr<IMockTransport> createMockTransport(
    const MockTransportConfig& config
) {

    return std::make_unique<MockTransport>(config);
}

} // namespace msm
