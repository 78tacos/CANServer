// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Joseph Ogle, Kunal Singh, and Deven Nasso

#include <gtest/gtest.h>
#include <string>
#include <vector>
#include <sstream>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>

#define CANSERVER_NO_MAIN
#include "../server.cpp"

namespace parser_test {

// Stand-in for interface discovery. Only the names these tests use are accepted.
bool isValidCanInterface(const std::string& iface) {
    return iface == "vcan0" || iface == "can0" || iface == "vcan1";
}

bool parseCansendPayload(const std::string& payload, int defaultPriority, std::string& command, std::string& canIdData, std::string& canBus, int& intervalMs, int& priority, std::string& errorMsg, int minIntervalMs = 0) {
    std::vector<std::string> parts;
    std::stringstream ss(payload);
    std::string part;
    while (std::getline(ss, part, '#')) {
        parts.push_back(trim(part));
    }

    if (parts.size() < 4) {
        errorMsg = "ERROR: Invalid CANSEND syntax. Usage: CANSEND#<id>#<payload>#<time_ms>#<bus> [priority 0-9]\n";
        return false;
    }

    std::string canId = parts[0];
    std::string canPayload = parts[1];
    std::string timeStr = parts[2];
    canBus = parts[3];

    if (canId.starts_with("0x") || canId.starts_with("0X")) {
        canId = canId.substr(2);
    }

    if (timeStr.ends_with("ms")) {
        timeStr = timeStr.substr(0, timeStr.size() - 2);
    }

    priority = defaultPriority;
    if (parts.size() >= 5 && !parts[4].empty()) {
        std::string priorityStr = trim(parts[4]);
        if (priorityStr.size() == 1 && priorityStr[0] >= '0' && priorityStr[0] <= '9') {
            priority = priorityStr[0] - '0';
        }
    }

    if (!isValidCanInterface(canBus)) {
        errorMsg = "ERROR: CAN interface '" + canBus + "' is not available. Use LIST_CAN_INTERFACES to see available interfaces.\n";
        return false;
    }

    try {
        intervalMs = std::stoi(timeStr);
    } catch (...) {
        errorMsg = "ERROR: Invalid time value\n";
        return false;
    }

    if (intervalMs < 0) {
        errorMsg = "ERROR: Time value must be non-negative\n";
        return false;
    }

    if (intervalMs < minIntervalMs) {
        errorMsg = "ERROR: Recurring interval must be at least " + std::to_string(minIntervalMs) + "ms\n";
        return false;
    }

    canIdData = canId + "#" + canPayload;
    command = "cansend " + canBus + " " + canIdData;
    return true;
}

} // namespace parser_test

using parser_test::parseCansendPayload;

// Test fixture for parseCansendPayload tests
class CansendParserTest : public ::testing::Test {
protected:
    std::string command, canIdData, canBus, errorMsg;
    int intervalMs, priority;
};

// Valid CANSEND parsing tests
TEST_F(CansendParserTest, BasicValidMessage) {
    ASSERT_TRUE(parseCansendPayload("123#deadbeef#1000#vcan0", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(command, "cansend vcan0 123#deadbeef");
    EXPECT_EQ(canIdData, "123#deadbeef");
    EXPECT_EQ(canBus, "vcan0");
    EXPECT_EQ(intervalMs, 1000);
    EXPECT_EQ(priority, 5);
}

TEST_F(CansendParserTest, MessageWithPriority) {
    ASSERT_TRUE(parseCansendPayload("456#abcdef#500#can0#7", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(command, "cansend can0 456#abcdef");
    EXPECT_EQ(canIdData, "456#abcdef");
    EXPECT_EQ(canBus, "can0");
    EXPECT_EQ(intervalMs, 500);
    EXPECT_EQ(priority, 7);
}

TEST_F(CansendParserTest, HexIdWithPrefix) {
    ASSERT_TRUE(parseCansendPayload("0x123#beef#1000#vcan0", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(command, "cansend vcan0 123#beef");
    EXPECT_EQ(canIdData, "123#beef");
    EXPECT_EQ(canBus, "vcan0");
    EXPECT_EQ(intervalMs, 1000);
    EXPECT_EQ(priority, 5);
}

TEST_F(CansendParserTest, TimeWithMsSuffix) {
    ASSERT_TRUE(parseCansendPayload("789#cafe#2000ms#vcan1", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(command, "cansend vcan1 789#cafe");
    EXPECT_EQ(canIdData, "789#cafe");
    EXPECT_EQ(canBus, "vcan1");
    EXPECT_EQ(intervalMs, 2000);
    EXPECT_EQ(priority, 5);
}

TEST_F(CansendParserTest, ExtraSpacesTrimmed) {
    ASSERT_TRUE(parseCansendPayload(" 789 # beef # 2000 # vcan1 # 3 ", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(command, "cansend vcan1 789#beef");
    EXPECT_EQ(canIdData, "789#beef");
    EXPECT_EQ(canBus, "vcan1");
    EXPECT_EQ(intervalMs, 2000);
    EXPECT_EQ(priority, 3);
}

// Invalid CANSEND parsing tests
TEST_F(CansendParserTest, TooFewParts) {
    ASSERT_FALSE(parseCansendPayload("123#deadbeef#1000", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_NE(errorMsg.find("Invalid CANSEND syntax"), std::string::npos);
}

TEST_F(CansendParserTest, InvalidTimeValue) {
    ASSERT_FALSE(parseCansendPayload("123#deadbeef#abc#vcan0", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_NE(errorMsg.find("Invalid time value"), std::string::npos);
}

TEST_F(CansendParserTest, NegativeTime) {
    ASSERT_FALSE(parseCansendPayload("123#deadbeef#-1000#vcan0", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_NE(errorMsg.find("Time value must be non-negative"), std::string::npos);
}

TEST_F(CansendParserTest, InvalidCanInterface) {
    ASSERT_FALSE(parseCansendPayload("123#deadbeef#1000#invalidbus", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_NE(errorMsg.find("CAN interface 'invalidbus' is not available"), std::string::npos);
}

TEST_F(CansendParserTest, InvalidPriorityDefaultsToDefault) {
    ASSERT_TRUE(parseCansendPayload("123#deadbeef#1000#vcan0#a", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(priority, 5);
}

TEST_F(CansendParserTest, PriorityOutOfRangeDefaultsToDefault) {
    ASSERT_TRUE(parseCansendPayload("123#deadbeef#1000#vcan0#10", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(priority, 5);
}

// Edge case tests
TEST_F(CansendParserTest, EmptyPayload) {
    ASSERT_FALSE(parseCansendPayload("", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
}

TEST_F(CansendParserTest, OnlyId) {
    ASSERT_FALSE(parseCansendPayload("123", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
}

TEST_F(CansendParserTest, ZeroTime) {
    ASSERT_TRUE(parseCansendPayload("123#deadbeef#0#vcan0", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(intervalMs, 0);
}

TEST_F(CansendParserTest, ZeroTimeRejectedForRecurring) {
    ASSERT_FALSE(parseCansendPayload("123#deadbeef#0#vcan0", 5, command, canIdData, canBus, intervalMs, priority, errorMsg, 1));
    EXPECT_NE(errorMsg.find("Recurring interval must be at least 1ms"), std::string::npos);
}

TEST_F(CansendParserTest, MinRecurringIntervalAccepted) {
    ASSERT_TRUE(parseCansendPayload("123#deadbeef#1#vcan0", 5, command, canIdData, canBus, intervalMs, priority, errorMsg, 1));
    EXPECT_EQ(intervalMs, 1);
}

TEST_F(CansendParserTest, UppercaseHexPrefix) {
    ASSERT_TRUE(parseCansendPayload("0X123#beef#1000#vcan0", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(canIdData, "123#beef");
}

TEST_F(CansendParserTest, PriorityZero) {
    ASSERT_TRUE(parseCansendPayload("123#deadbeef#1000#vcan0#0", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(priority, 0);
}

TEST_F(CansendParserTest, PriorityNine) {
    ASSERT_TRUE(parseCansendPayload("123#deadbeef#1000#vcan0#9", 5, command, canIdData, canBus, intervalMs, priority, errorMsg));
    EXPECT_EQ(priority, 9);
}

TEST(ThreadPoolTest, FullWorkerQueueDoesNotDropDueScheduledTasks) {
    ThreadPool pool(1, 2);
    std::promise<void> workerEntered;
    std::promise<void> releaseWorker;
    auto releaseFuture = releaseWorker.get_future().share();

    ASSERT_TRUE(pool.enqueue(5, [&workerEntered, releaseFuture]() {
        workerEntered.set_value();
        releaseFuture.wait();
    }));
    ASSERT_EQ(workerEntered.get_future().wait_for(std::chrono::seconds(2)), std::future_status::ready);

    // Fill the worker queue to its maxPendingTasks capacity (2).
    std::atomic<int> immediateRan{0};
    ASSERT_TRUE(pool.enqueue(5, [&immediateRan]() { immediateRan.fetch_add(1); }));
    ASSERT_TRUE(pool.enqueue(5, [&immediateRan]() { immediateRan.fetch_add(1); }));
    ASSERT_FALSE(pool.enqueue(5, []() {}));

    // Schedule a timed task that becomes due while the worker queue is completely full.
    std::promise<void> scheduledRan;
    auto scheduledFuture = scheduledRan.get_future();
    ASSERT_TRUE(pool.enqueue_after(std::chrono::milliseconds(10), 5, [&scheduledRan]() {
        scheduledRan.set_value();
    }));

    // Wait past the scheduled deadline while the worker queue stays full.
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    releaseWorker.set_value();

    ASSERT_EQ(scheduledFuture.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_EQ(immediateRan.load(), 2);
}

TEST(ThreadPoolTest, DestructionUnblocksTimerWaitingOnFullQueue) {
    std::promise<void> releaseWorker;
    auto releaseFuture = releaseWorker.get_future().share();
    std::thread unblocker;
    {
        ThreadPool pool(1, 1);
        std::promise<void> workerEntered;
        ASSERT_TRUE(pool.enqueue(5, [&workerEntered, releaseFuture]() {
            workerEntered.set_value();
            releaseFuture.wait();
        }));
        ASSERT_EQ(workerEntered.get_future().wait_for(std::chrono::seconds(2)), std::future_status::ready);

        // Fill the single worker queue slot and let a due timed task block waiting for space.
        ASSERT_TRUE(pool.enqueue(5, []() {}));
        ASSERT_TRUE(pool.enqueue_after(std::chrono::milliseconds(5), 5, []() {}));
        std::this_thread::sleep_for(std::chrono::milliseconds(40));

        // Release worker asynchronously right as destructor runs so shutdown completes cleanly.
        unblocker = std::thread([&releaseWorker]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            releaseWorker.set_value();
        });
    }
    if (unblocker.joinable()) {
        unblocker.join();
    }
    SUCCEED();
}

TEST(ClientSessionTest, InactiveTasksDoNotExhaustTaskLimitAndArePruned) {
    ClientSession session;
    constexpr size_t cap = 4;
    std::vector<std::shared_ptr<std::atomic<bool>>> flags;

    for (size_t i = 0; i < cap; ++i) {
        auto pause = std::make_shared<std::atomic<bool>>(false);
        auto active = std::make_shared<std::atomic<bool>>(true);
        std::vector<std::string> pruned;
        ASSERT_TRUE(session.reserveTaskSlot("task_" + std::to_string(i), pause, active, "detail", pruned, cap));
        EXPECT_TRUE(pruned.empty());
        flags.push_back(active);
    }

    // While all slots are active, reserving another task must fail.
    {
        auto pause = std::make_shared<std::atomic<bool>>(false);
        auto active = std::make_shared<std::atomic<bool>>(true);
        std::vector<std::string> pruned;
        EXPECT_FALSE(session.reserveTaskSlot("task_blocked", pause, active, "detail", pruned, cap));
        EXPECT_TRUE(pruned.empty());
    }

    // Mark two tasks inactive (e.g., completed single-shot or stopped recurring tasks).
    flags[0]->store(false);
    flags[2]->store(false);

    // Reserving a new task succeeds and prunes inactive entries so maps stay bounded.
    {
        auto pause = std::make_shared<std::atomic<bool>>(false);
        auto active = std::make_shared<std::atomic<bool>>(true);
        std::vector<std::string> pruned;
        ASSERT_TRUE(session.reserveTaskSlot("task_new", pause, active, "detail", pruned, cap));
        ASSERT_EQ(pruned.size(), 2u);
        EXPECT_EQ(session.taskActive.size(), 3u);
        EXPECT_EQ(session.taskPauses.size(), 3u);
        EXPECT_EQ(session.taskDetails.size(), 3u);
        EXPECT_EQ(session.taskActive.count("task_0"), 0u);
        EXPECT_EQ(session.taskActive.count("task_2"), 0u);
        EXPECT_EQ(session.taskActive.count("task_new"), 1u);
    }
}

TEST(CommandValidationTest, RejectsShellInjectionAndInvalidHex) {
    EXPECT_TRUE(isValidCanIdToken("123"));
    EXPECT_TRUE(isValidCanIdToken("1FFFFFFF"));
    EXPECT_FALSE(isValidCanIdToken("20000000"));
    EXPECT_FALSE(isValidCanIdToken("123XYZ"));
    EXPECT_FALSE(isValidCanIdToken("123;id"));
    EXPECT_FALSE(isValidCanIdToken(""));

    EXPECT_TRUE(isValidCanPayloadToken(""));
    EXPECT_TRUE(isValidCanPayloadToken("DEADBEEF"));
    EXPECT_TRUE(isValidCanPayloadToken("DE.AD-BE.EF"));
    EXPECT_TRUE(isValidCanPayloadToken("R"));
    EXPECT_TRUE(isValidCanPayloadToken("R4"));
    EXPECT_FALSE(isValidCanPayloadToken("ABC"));
    EXPECT_FALSE(isValidCanPayloadToken("AA;id>/tmp/x;"));
    EXPECT_FALSE(isValidCanPayloadToken("$(whoami)"));
    EXPECT_FALSE(isValidCanPayloadToken("AA\nid"));

    EXPECT_TRUE(isSafeCansendCommand("cansend vcan0 123#DEADBEEF"));
    EXPECT_TRUE(isSafeCansendCommand("cansend can0 1FFFFFFF#R8"));
    EXPECT_FALSE(isSafeCansendCommand("cansend vcan0 123#AA;id"));
    EXPECT_FALSE(isSafeCansendCommand("cansend vcan0 123#AA\necho pwned"));
    EXPECT_FALSE(isSafeCansendCommand("cansend vcan0;id 123#AA"));
    EXPECT_FALSE(isSafeCansendCommand("sh -c id vcan0 123#AA"));
    EXPECT_FALSE(isSafeCansendCommand("cansend vcan0 123#AA extra"));

    struct can_frame frame{};
    std::string err;
    EXPECT_TRUE(parseCanFrame("123#DEADBEEF", frame, err));
    EXPECT_FALSE(parseCanFrame("123XYZ#00", frame, err));
    EXPECT_FALSE(parseCanFrame("123#00;id", frame, err));
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}