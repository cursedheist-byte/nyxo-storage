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

// A phone number without a Telegram account puts TDLib into
// authorizationStateWaitRegistration, where the only way forward is a
// firstName/lastName payload. The GUI used to offer no input at all for that
// state, so a new user could never finish signing in.
TEST(AuthState, RegistrationIsASubmittablePrompt) {
    AuthStateMachine m;
    m.applyObservedState(AuthState::WaitRegistration);
    EXPECT_EQ(m.prompt(), AuthPrompt::Registration);
    // It must be treated as a step that collects input, not a passive
    // "wait for something" screen.
    EXPECT_NE(m.prompt(), AuthPrompt::None);

    const auto ok = m.submitRegistration("Ada", "Lovelace");
    EXPECT_TRUE(ok.accepted) << ok.error;

    // TDLib is authoritative and will move on by itself; a second submit
    // before it answers must be refused rather than sent twice.
    EXPECT_FALSE(m.submitRegistration("Ada", "Lovelace").accepted);

    m.applyObservedState(AuthState::WaitCode);
    EXPECT_EQ(m.prompt(), AuthPrompt::Code);
}

TEST(AuthState, RegistrationRequiresFirstName) {
    AuthStateMachine m;
    m.applyObservedState(AuthState::WaitRegistration);
    EXPECT_FALSE(m.submitRegistration("", "").accepted);
    // A last name is optional on Telegram, a first name is not.
    EXPECT_TRUE(m.submitRegistration("Ada", "").accepted);
}

// Submitting a step in the wrong state must be refused, so a stale dialog can
// never send a registration for an account that already exists.
TEST(AuthState, RegistrationRefusedOutsideRegistrationState) {
    AuthStateMachine m;
    m.applyObservedState(AuthState::WaitCode);
    EXPECT_FALSE(m.submitRegistration("Ada", "Lovelace").accepted);
    EXPECT_FALSE(m.submitEmailCode("12345").accepted);
    m.applyObservedState(AuthState::WaitEmailCode);
    EXPECT_TRUE(m.submitEmailCode("12345").accepted);
}
