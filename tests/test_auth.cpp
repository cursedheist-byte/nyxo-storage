#include <gtest/gtest.h>

#include "nyxo/telegram/auth.h"

using nyxo::telegram::AuthPrompt;
using nyxo::telegram::AuthState;
using nyxo::telegram::AuthStateMachine;

TEST(AuthState, StartsUninitialized) {
    AuthStateMachine m;
    EXPECT_EQ(m.state(), AuthState::Uninitialized);
    EXPECT_EQ(m.prompt(), AuthPrompt::None);
    EXPECT_FALSE(m.isReady());
}

TEST(AuthState, PromptsFollowTdlibState) {
    AuthStateMachine m;
    m.applyObservedState(AuthState::WaitTdlibParameters);
    EXPECT_EQ(m.prompt(), AuthPrompt::None);  // app-level, not user input

    m.applyObservedState(AuthState::WaitPhoneNumber);
    EXPECT_EQ(m.prompt(), AuthPrompt::PhoneNumber);

    m.applyObservedState(AuthState::WaitCode);
    EXPECT_EQ(m.prompt(), AuthPrompt::Code);

    m.applyObservedState(AuthState::WaitPassword);
    EXPECT_EQ(m.prompt(), AuthPrompt::Password);

    m.applyObservedState(AuthState::Ready);
    EXPECT_EQ(m.prompt(), AuthPrompt::None);
    EXPECT_TRUE(m.isReady());
}

TEST(AuthState, PhoneNormalisation) {
    EXPECT_EQ(AuthStateMachine::normalizePhone("+1 (555) 010-9999"), "+15550109999");
    EXPECT_EQ(AuthStateMachine::normalizePhone("00 44 20 7946 0000"), "+442079460000");
    EXPECT_EQ(AuthStateMachine::normalizePhone("15550109999"), "+15550109999");
    EXPECT_EQ(AuthStateMachine::normalizePhone("+1.555.010.9999"), "+15550109999");

    EXPECT_TRUE(AuthStateMachine::normalizePhone("12345").empty());       // too short
    EXPECT_TRUE(AuthStateMachine::normalizePhone("1234567890123456").empty());  // too long
    EXPECT_TRUE(AuthStateMachine::normalizePhone("+1+5550109999").empty());
    EXPECT_TRUE(AuthStateMachine::normalizePhone("call me").empty());
    EXPECT_TRUE(AuthStateMachine::normalizePhone("").empty());
}

TEST(AuthState, RejectsInputInWrongState) {
    AuthStateMachine m;
    EXPECT_FALSE(m.submitPhoneNumber("+15550109999").accepted);
    EXPECT_FALSE(m.submitCode("12345").accepted);

    m.applyObservedState(AuthState::WaitPhoneNumber);
    EXPECT_FALSE(m.submitCode("12345").accepted);
    EXPECT_FALSE(m.submitPassword("hunter2").accepted);
}

TEST(AuthState, RejectsMalformedPhone) {
    AuthStateMachine m;
    m.applyObservedState(AuthState::WaitPhoneNumber);
    const auto out = m.submitPhoneNumber("nope");
    EXPECT_FALSE(out.accepted);
    EXPECT_FALSE(out.error.empty());
    // The rejected input must never be echoed back.
    EXPECT_EQ(out.error.find("nope"), std::string::npos);
}

TEST(AuthState, BlocksDuplicateSubmissionUntilTdlibReplies) {
    AuthStateMachine m;
    m.applyObservedState(AuthState::WaitPhoneNumber);
    EXPECT_TRUE(m.submitPhoneNumber("+15550109999").accepted);
    EXPECT_FALSE(m.submitPhoneNumber("+15550109999").accepted);

    // TDLib replying with a new state clears the guard.
    m.applyObservedState(AuthState::WaitCode);
    EXPECT_TRUE(m.submitCode("12345").accepted);
    EXPECT_FALSE(m.submitCode("12345").accepted);
}

TEST(AuthState, FullHappyPathWithTwoStepPassword) {
    AuthStateMachine m;
    m.applyObservedState(AuthState::WaitTdlibParameters);
    m.applyObservedState(AuthState::WaitPhoneNumber);
    ASSERT_TRUE(m.submitPhoneNumber("+15550109999").accepted);

    m.applyObservedState(AuthState::WaitCode);
    ASSERT_TRUE(m.submitCode("12345").accepted);

    m.applyObservedState(AuthState::WaitPassword);
    ASSERT_TRUE(m.submitPassword("correct horse battery staple").accepted);

    m.applyObservedState(AuthState::Ready);
    EXPECT_TRUE(m.isReady());
    EXPECT_FALSE(m.submitCode("12345").accepted);
}

TEST(AuthState, CodeAndEmailValidation) {
    EXPECT_TRUE(AuthStateMachine::isValidCode("12345"));
    EXPECT_TRUE(AuthStateMachine::isValidCode("123"));
    EXPECT_FALSE(AuthStateMachine::isValidCode("12"));
    EXPECT_FALSE(AuthStateMachine::isValidCode("12345678901"));
    EXPECT_FALSE(AuthStateMachine::isValidCode("12a45"));

    EXPECT_TRUE(AuthStateMachine::isValidEmail("user@example.com"));
    EXPECT_FALSE(AuthStateMachine::isValidEmail("user@"));
    EXPECT_FALSE(AuthStateMachine::isValidEmail("@example.com"));
    EXPECT_FALSE(AuthStateMachine::isValidEmail("user@example"));
    EXPECT_FALSE(AuthStateMachine::isValidEmail("user @example.com"));
}

TEST(AuthState, FailureAndReset) {
    AuthStateMachine m;
    m.applyObservedState(AuthState::WaitCode);
    const auto out = m.fail("network unreachable");
    EXPECT_FALSE(out.accepted);
    EXPECT_EQ(m.state(), AuthState::Error);
    EXPECT_EQ(m.prompt(), AuthPrompt::InternalError);
    EXPECT_EQ(m.lastError(), "network unreachable");

    m.reset();
    EXPECT_EQ(m.state(), AuthState::Uninitialized);
    EXPECT_TRUE(m.lastError().empty());
}
