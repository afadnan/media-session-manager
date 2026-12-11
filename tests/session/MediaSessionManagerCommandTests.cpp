
#include "session/MediaSessionManager.hpp"
#include "transport/ITransport.hpp"

#include <chrono>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

using namespace std::chrono_literals;

namespace {

int passed = 0;
int failed = 0;

void check(bool condition, const std::string& description) {
    if (condition) {
        ++passed;
        std::cout << "[PASS] " << description << '\n';
    } else {
        ++failed;
        std::cerr << "[FAIL] " << description << '\n';
    }
}

struct CallbackCapture {
    mutable std::mutex mutex;
    std::condition_variable condition;
    int count{0};
    std::optional<msm::CommandResult> result;

    void record(const msm::CommandResult& value) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++count;
            result = value;
        }
        condition.notify_all();
    }

    bool waitForCount(int expected, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex);
        return condition.wait_for(lock, timeout, [&] {
            return count >= expected;
        });
    }

    int getCount() const {
        std::lock_guard<std::mutex> lock(mutex);
        return count;
    }

    std::optional<msm::CommandResult> getResult() const {
        std::lock_guard<std::mutex> lock(mutex);
        return result;
    }
};

std::optional<msm::MediaSessionInfo> waitForSession(
    msm::MediaSessionManager& manager,
    const msm::DeviceId& deviceId,
    std::chrono::milliseconds timeout
) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    while (std::chrono::steady_clock::now() < deadline) {
        auto session = manager.getSessionForDevice(deviceId);

        if (session.has_value()) {
            return session;
        }

        std::this_thread::sleep_for(2ms);
    }

    return std::nullopt;
}

struct CommandEnvironment {
    std::unique_ptr<msm::MediaSessionManager> manager;
    msm::IMockTransport* mockTransport{nullptr};

    const msm::DeviceId deviceId{"command-test-device"};
    std::optional<msm::MediaSessionInfo> session;

    explicit CommandEnvironment(msm::MockTransportConfig config) {
        auto transport = msm::createMockTransport(config);
        mockTransport = transport.get();

        manager = std::make_unique<msm::MediaSessionManager>(
            std::move(transport)
        );

        const auto startResult = manager->start();

        check(
            startResult == msm::ErrorCode::NONE,
            "Manager starts successfully"
        );

        if (startResult != msm::ErrorCode::NONE) {
            return;
        }

        check(
            manager->pairDevice(deviceId) == msm::ErrorCode::NONE,
            "Mock device pairs successfully"
        );

        check(
            manager->connectDevice(deviceId) == msm::ErrorCode::NONE,
            "Mock device connection is requested successfully"
        );

        session = waitForSession(*manager, deviceId, 2s);

        check(
            session.has_value(),
            "Connected device receives a media session"
        );
    }

    bool ready() const {
        return manager != nullptr &&
               manager->isRunning() &&
               session.has_value();
    }

    msm::MediaCommand makeCommand(
        msm::CommandId commandId,
        std::chrono::milliseconds timeout = 5s
    ) const {
        msm::MediaCommand command;
        command.commandId = commandId;
        command.sessionId = session->sessionId;
        command.deviceId = deviceId;
        command.type = msm::CommandType::PLAY;
        command.timeout = timeout;
        return command;
    }

    ~CommandEnvironment() {
        if (manager) {
            manager->stop();
        }
    }
};

msm::MediaSessionManagerCallbacks makeManagerCallbacks(
    CallbackCapture& capture
) {
    msm::MediaSessionManagerCallbacks callbacks;

    callbacks.onCommandCompleted =
        [&capture](const msm::CommandResult& result) {
            capture.record(result);
        };

    return callbacks;
}

bool hasResult(
    const CallbackCapture& capture,
    msm::CommandId commandId,
    msm::CommandStatus status,
    msm::ErrorCode errorCode
) {
    const auto result = capture.getResult();

    return result.has_value() &&
           result->commandId == commandId &&
           result->status == status &&
           result->errorCode == errorCode;
}

// ------------------------------------------------------------
// Manual acknowledgement
// ------------------------------------------------------------

void testManualAcknowledgement() {
    std::cout << "\n========== MANUAL COMMAND ACKNOWLEDGEMENT ==========\n";

    msm::MockTransportConfig config;
    config.eventLatency = 1ms;
    config.automaticCommandAcknowledgment = false;

    CommandEnvironment env(config);

    if (!env.ready()) {
        return;
    }

    CallbackCapture commandCapture;
    CallbackCapture managerCapture;

    auto callbacks = makeManagerCallbacks(managerCapture);

    // Replace the manager callbacks with the completion observer.
    env.manager->stop();
    check(
        env.manager->start(callbacks) == msm::ErrorCode::NONE,
        "Manager restarts with completion callback"
    );

    // Re-establish the device/session after restart.
    check(
        env.manager->pairDevice(env.deviceId) == msm::ErrorCode::NONE,
        "Device pairs after manager restart"
    );

    check(
        env.manager->connectDevice(env.deviceId) == msm::ErrorCode::NONE,
        "Device connection is requested after manager restart"
    );

    env.session = waitForSession(*env.manager, env.deviceId, 2s);

    check(
        env.session.has_value(),
        "Session is recreated after manager restart"
    );

    if (!env.session.has_value()) {
        return;
    }

    constexpr msm::CommandId commandId = 2001;
    const auto command = env.makeCommand(commandId);

    const auto sendResult = env.manager->sendCommand(
        command,
        [&commandCapture](const msm::CommandResult& result) {
            commandCapture.record(result);
        }
    );

    check(
        sendResult == msm::ErrorCode::NONE,
        "Manual-acknowledgement command is submitted"
    );

    check(
        env.manager->pendingCommandCount() == 1,
        "Command remains pending before acknowledgement"
    );

    check(
        env.mockTransport->acknowledgeCommand(
            commandId,
            msm::CommandStatus::ACKNOWLEDGED,
            "Test command acknowledged"
        ) == msm::ErrorCode::NONE,
        "Mock transport acknowledges the command"
    );

    check(
        commandCapture.waitForCount(1, 2s),
        "Individual callback receives acknowledgement"
    );

    check(
        managerCapture.waitForCount(1, 2s),
        "Manager callback receives acknowledgement"
    );

    check(
        hasResult(
            commandCapture,
            commandId,
            msm::CommandStatus::ACKNOWLEDGED,
            msm::ErrorCode::NONE
        ),
        "Individual callback receives ACKNOWLEDGED result"
    );

    check(
        hasResult(
            managerCapture,
            commandId,
            msm::CommandStatus::ACKNOWLEDGED,
            msm::ErrorCode::NONE
        ),
        "Manager callback receives ACKNOWLEDGED result"
    );

    check(
        env.manager->pendingCommandCount() == 0,
        "Acknowledged command is removed from manager pending registry"
    );

    check(
        commandCapture.getCount() == 1 &&
        managerCapture.getCount() == 1,
        "Both completion callbacks execute exactly once"
    );
}

// ------------------------------------------------------------
// Rejected command
// ------------------------------------------------------------

void testRejectedCommand() {
    std::cout << "\n========== REJECTED COMMAND ==========\n";

    msm::MockTransportConfig config;
    config.eventLatency = 1ms;
    config.automaticCommandAcknowledgment = false;

    CommandEnvironment env(config);

    if (!env.ready()) {
        return;
    }

    CallbackCapture commandCapture;
    CallbackCapture managerCapture;

    constexpr msm::CommandId commandId = 2002;
    const auto command = env.makeCommand(commandId);

    const auto sendResult = env.manager->sendCommand(
        command,
        [&commandCapture](const msm::CommandResult& result) {
            commandCapture.record(result);
        }
    );

    check(
        sendResult == msm::ErrorCode::NONE,
        "Command submission succeeds before rejection"
    );

    check(
        env.mockTransport->acknowledgeCommand(
            commandId,
            msm::CommandStatus::REJECTED,
            "Device rejected command"
        ) == msm::ErrorCode::NONE,
        "Mock transport reports command rejection"
    );

    // The manager callback was not installed at start in this test.
    check(
        commandCapture.waitForCount(1, 2s),
        "Individual callback receives rejection"
    );

    check(
        hasResult(
            commandCapture,
            commandId,
            msm::CommandStatus::REJECTED,
            msm::ErrorCode::COMMAND_REJECTED
        ),
        "Rejected command maps to COMMAND_REJECTED"
    );

    check(
        env.manager->pendingCommandCount() == 0,
        "Rejected command is removed from pending registry"
    );

    (void)managerCapture;
}

// ------------------------------------------------------------
// Explicit cancellation
// ------------------------------------------------------------

void testExplicitCancellation() {
    std::cout << "\n========== EXPLICIT COMMAND CANCELLATION ==========\n";

    msm::MockTransportConfig config;
    config.eventLatency = 1ms;
    config.automaticCommandAcknowledgment = false;

    CommandEnvironment env(config);

    if (!env.ready()) {
        return;
    }

    CallbackCapture commandCapture;
    CallbackCapture managerCapture;

    env.manager->stop();

    check(
        env.manager->start(makeManagerCallbacks(managerCapture)) ==
            msm::ErrorCode::NONE,
        "Manager starts with completion callback"
    );

    check(
        env.manager->pairDevice(env.deviceId) == msm::ErrorCode::NONE,
        "Device pairs after restart"
    );

    check(
        env.manager->connectDevice(env.deviceId) == msm::ErrorCode::NONE,
        "Device connection is requested after restart"
    );

    env.session = waitForSession(*env.manager, env.deviceId, 2s);

    if (!env.session.has_value()) {
        check(false, "Session is available for cancellation test");
        return;
    }

    constexpr msm::CommandId commandId = 2003;
    const auto command = env.makeCommand(commandId);

    check(
        env.manager->sendCommand(
            command,
            [&commandCapture](const msm::CommandResult& result) {
                commandCapture.record(result);
            }
        ) == msm::ErrorCode::NONE,
        "Command submission succeeds"
    );

    check(
        env.manager->cancelCommand(commandId) == msm::ErrorCode::NONE,
        "Manager explicitly cancels pending command"
    );

    check(
        commandCapture.waitForCount(1, 2s),
        "Individual callback receives cancellation"
    );

    check(
        managerCapture.waitForCount(1, 2s),
        "Manager callback receives cancellation"
    );

    check(
        hasResult(
            commandCapture,
            commandId,
            msm::CommandStatus::CANCELLED,
            msm::ErrorCode::COMMAND_CANCELLED
        ),
        "Individual callback receives CANCELLED result"
    );

    check(
        hasResult(
            managerCapture,
            commandId,
            msm::CommandStatus::CANCELLED,
            msm::ErrorCode::COMMAND_CANCELLED
        ),
        "Manager callback receives CANCELLED result"
    );

    check(
        env.manager->pendingCommandCount() == 0,
        "Cancelled command is removed from manager pending registry"
    );

    check(
        env.mockTransport->acknowledgeCommand(
            commandId,
            msm::CommandStatus::ACKNOWLEDGED,
            "Late acknowledgement"
        ) == msm::ErrorCode::NONE,
        "Late transport acknowledgement is safely accepted by mock"
    );

    std::this_thread::sleep_for(20ms);

    check(
        commandCapture.getCount() == 1 &&
        managerCapture.getCount() == 1,
        "Late acknowledgement does not invoke completion callbacks twice"
    );
}

// ------------------------------------------------------------
// Timeout
// ------------------------------------------------------------

void testCommandTimeout() {
    std::cout << "\n========== COMMAND TIMEOUT ==========\n";

    msm::MockTransportConfig config;
    config.eventLatency = 1ms;
    config.automaticCommandAcknowledgment = false;

    CommandEnvironment env(config);

    if (!env.ready()) {
        return;
    }

    CallbackCapture commandCapture;
    CallbackCapture managerCapture;

    env.manager->stop();

    check(
        env.manager->start(makeManagerCallbacks(managerCapture)) ==
            msm::ErrorCode::NONE,
        "Manager starts with completion callback"
    );

    check(
        env.manager->pairDevice(env.deviceId) == msm::ErrorCode::NONE,
        "Device pairs after restart"
    );

    check(
        env.manager->connectDevice(env.deviceId) == msm::ErrorCode::NONE,
        "Device connection is requested after restart"
    );

    env.session = waitForSession(*env.manager, env.deviceId, 2s);

    if (!env.session.has_value()) {
        check(false, "Session is available for timeout test");
        return;
    }

    constexpr msm::CommandId commandId = 2004;
    const auto command = env.makeCommand(commandId, 50ms);

    check(
        env.manager->sendCommand(
            command,
            [&commandCapture](const msm::CommandResult& result) {
                commandCapture.record(result);
            }
        ) == msm::ErrorCode::NONE,
        "Short-timeout command submission succeeds"
    );

    check(
        commandCapture.waitForCount(1, 2s),
        "Command timer completes expired command"
    );

    check(
        managerCapture.waitForCount(1, 2s),
        "Manager callback receives timeout"
    );

    check(
        hasResult(
            commandCapture,
            commandId,
            msm::CommandStatus::TIMED_OUT,
            msm::ErrorCode::COMMAND_TIMEOUT
        ),
        "Individual callback receives TIMED_OUT result"
    );

    check(
        hasResult(
            managerCapture,
            commandId,
            msm::CommandStatus::TIMED_OUT,
            msm::ErrorCode::COMMAND_TIMEOUT
        ),
        "Manager callback receives COMMAND_TIMEOUT"
    );

    check(
        env.manager->pendingCommandCount() == 0,
        "Timed-out command is removed from manager pending registry"
    );

    check(
        env.mockTransport->acknowledgeCommand(
            commandId,
            msm::CommandStatus::ACKNOWLEDGED,
            "Late acknowledgement after timeout"
        ) == msm::ErrorCode::NONE,
        "Mock transport can deliver a late acknowledgement after timeout"
    );

    std::this_thread::sleep_for(20ms);

    check(
        commandCapture.getCount() == 1 &&
        managerCapture.getCount() == 1,
        "Late acknowledgement after timeout does not complete twice"
    );
}

// ------------------------------------------------------------
// Duplicate command ID
// ------------------------------------------------------------

void testDuplicateCommandId() {
    std::cout << "\n========== DUPLICATE COMMAND ID ==========\n";

    msm::MockTransportConfig config;
    config.eventLatency = 1ms;
    config.automaticCommandAcknowledgment = false;

    CommandEnvironment env(config);

    if (!env.ready()) {
        return;
    }

    CallbackCapture firstCapture;
    CallbackCapture duplicateCapture;

    constexpr msm::CommandId commandId = 2005;

    const auto firstCommand = env.makeCommand(commandId);
    const auto duplicateCommand = env.makeCommand(commandId);

    check(
        env.manager->sendCommand(
            firstCommand,
            [&firstCapture](const msm::CommandResult& result) {
                firstCapture.record(result);
            }
        ) == msm::ErrorCode::NONE,
        "First command with ID is accepted"
    );

    check(
        env.manager->sendCommand(
            duplicateCommand,
            [&duplicateCapture](const msm::CommandResult& result) {
                duplicateCapture.record(result);
            }
        ) == msm::ErrorCode::SESSION_CONFLICT,
        "Duplicate pending command ID is rejected"
    );

    check(
        env.manager->pendingCommandCount() == 1,
        "Original command remains pending after duplicate rejection"
    );

    check(
        duplicateCapture.getCount() == 0,
        "Rejected duplicate does not invoke its completion callback"
    );

    check(
        env.manager->cancelCommand(commandId) == msm::ErrorCode::NONE,
        "Original command can still be cancelled"
    );

    check(
        firstCapture.waitForCount(1, 2s),
        "Original command receives its cancellation callback"
    );

    check(
        firstCapture.getCount() == 1,
        "Original command completes exactly once"
    );
}

// ------------------------------------------------------------
// Invalid command arguments
// ------------------------------------------------------------

void testInvalidCommandArguments() {
    std::cout << "\n========== INVALID COMMAND ARGUMENTS ==========\n";

    msm::MockTransportConfig config;
    config.eventLatency = 1ms;
    config.automaticCommandAcknowledgment = false;

    CommandEnvironment env(config);

    if (!env.ready()) {
        return;
    }

    CallbackCapture capture;

    auto zeroId = env.makeCommand(0);

    check(
        env.manager->sendCommand(
            zeroId,
            [&capture](const msm::CommandResult& result) {
                capture.record(result);
            }
        ) == msm::ErrorCode::INVALID_ARGUMENT,
        "Zero command ID is rejected"
    );

    auto emptySession = env.makeCommand(2006);
    emptySession.sessionId.clear();

    check(
        env.manager->sendCommand(emptySession) ==
            msm::ErrorCode::INVALID_ARGUMENT,
        "Empty session ID is rejected"
    );

    auto emptyDevice = env.makeCommand(2007);
    emptyDevice.deviceId.clear();

    check(
        env.manager->sendCommand(emptyDevice) ==
            msm::ErrorCode::INVALID_ARGUMENT,
        "Empty device ID is rejected"
    );

    auto invalidTimeout = env.makeCommand(2008, 0ms);

    check(
        env.manager->sendCommand(invalidTimeout) ==
            msm::ErrorCode::INVALID_ARGUMENT,
        "Non-positive command timeout is rejected"
    );

    check(
        env.manager->pendingCommandCount() == 0,
        "Invalid commands are never registered as pending"
    );

    check(
        capture.getCount() == 0,
        "Invalid command submissions do not invoke completion callback"
    );
}

// ------------------------------------------------------------
// Stop cancels pending command exactly once
// ------------------------------------------------------------

void testStopCancelsPendingCommandExactlyOnce() {
    std::cout << "\n========== STOP CANCELS PENDING COMMAND ==========\n";

    msm::MockTransportConfig transportConfig;
    transportConfig.eventLatency = 1ms;
    transportConfig.commandLatency = 50ms;
    transportConfig.automaticCommandAcknowledgment = false;

    CommandEnvironment env(transportConfig);

    if (!env.ready()) {
        return;
    }

    CallbackCapture commandCapture;
    CallbackCapture managerCapture;

    env.manager->stop();

    check(
        env.manager->start(makeManagerCallbacks(managerCapture)) ==
            msm::ErrorCode::NONE,
        "Manager restarts with completion callback"
    );

    check(
        env.manager->pairDevice(env.deviceId) == msm::ErrorCode::NONE,
        "Device pairs after manager restart"
    );

    check(
        env.manager->connectDevice(env.deviceId) == msm::ErrorCode::NONE,
        "Device connection is requested after manager restart"
    );

    env.session = waitForSession(*env.manager, env.deviceId, 2s);

    if (!env.session.has_value()) {
        check(false, "Session is available for shutdown test");
        return;
    }

    constexpr msm::CommandId commandId = 1001;
    const auto command = env.makeCommand(commandId, 10s);

    check(
        env.manager->sendCommand(
            command,
            [&commandCapture](const msm::CommandResult& result) {
                commandCapture.record(result);
            }
        ) == msm::ErrorCode::NONE,
        "Command submission succeeds"
    );

    check(
        env.manager->pendingCommandCount() == 1,
        "Command is registered as pending"
    );

    env.manager->stop();

    check(
        !env.manager->isRunning(),
        "Manager stops successfully"
    );

    check(
        env.manager->pendingCommandCount() == 0,
        "Pending command map is empty after shutdown"
    );

    check(
        commandCapture.getCount() == 1,
        "Individual command callback is invoked exactly once"
    );

    check(
        managerCapture.getCount() == 1,
        "Manager completion callback is invoked exactly once"
    );

    check(
        hasResult(
            commandCapture,
            commandId,
            msm::CommandStatus::CANCELLED,
            msm::ErrorCode::COMMAND_CANCELLED
        ),
        "Individual callback receives shutdown cancellation"
    );

    check(
        hasResult(
            managerCapture,
            commandId,
            msm::CommandStatus::CANCELLED,
            msm::ErrorCode::COMMAND_CANCELLED
        ),
        "Manager callback receives shutdown cancellation"
    );

    env.manager->stop();

    check(
        env.manager->pendingCommandCount() == 0,
        "Repeated stop does not restore pending commands"
    );

    check(
        commandCapture.getCount() == 1 &&
        managerCapture.getCount() == 1,
        "Repeated stop does not invoke completion callbacks again"
    );
}

} // namespace

int main() {
    testManualAcknowledgement();
    testRejectedCommand();
    testExplicitCancellation();
    testCommandTimeout();
    testDuplicateCommandId();
    testInvalidCommandArguments();
    testStopCancelsPendingCommandExactlyOnce();

    std::cout << "\n========================================\n";
    std::cout << "Passed: " << passed << '\n';
    std::cout << "Failed: " << failed << '\n';
    std::cout << "========================================\n";

    return failed == 0 ? 0 : 1;
}
