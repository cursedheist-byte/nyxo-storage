#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace nyxo::telegram {

// Mirrors the authorization states TDLib reports to the client. TDLib is the
// authority: the adapter feeds every observed state in through
// applyObservedState(), and this machine decides what the UI may ask for next.
enum class AuthState : std::uint8_t {
    Uninitialized = 0,
    WaitTdlibParameters,
    WaitPhoneNumber,
    WaitCode,
    WaitPassword,
    WaitRegistration,
    WaitOtherDeviceConfirmation,
    WaitEmailAddress,
    WaitEmailCode,
    Ready,
    Closing,
    Closed,
    Error,
};

std::string_view toString(AuthState state);

// What the UI must collect from the user in a given state.
enum class AuthPrompt : std::uint8_t {
    None = 0,
    PhoneNumber,
    Code,
    Password,
    Registration,
    OtherDevice,
    EmailAddress,
    EmailCode,
    InternalError,
};

AuthPrompt promptFor(AuthState state);
std::string_view toString(AuthPrompt prompt);

struct AuthOutcome {
    bool accepted = false;
    // Human-readable and safe to show or log: never contains the submitted
    // phone number, login code, password or email code.
    std::string error;
};

// Guards the login sequence. It does not talk to Telegram and holds no
// secrets: it only validates that an input is legal for the current state and
// well-formed, so a stale UI cannot submit a code after the account is already
// ready, or a password before Telegram asked for one.
class AuthStateMachine {
public:
    AuthStateMachine() = default;

    AuthState state() const noexcept { return state_; }
    AuthPrompt prompt() const noexcept { return promptFor(state_); }
    bool isReady() const noexcept { return state_ == AuthState::Ready; }
    std::string_view lastError() const noexcept { return lastError_; }

    // Applies a state reported by TDLib. TDLib is authoritative, so every
    // observed state is accepted; a change clears the duplicate-submission
    // guard and the last error.
    void applyObservedState(AuthState observed);

    AuthOutcome submitPhoneNumber(std::string_view phone);
    AuthOutcome submitCode(std::string_view code);
    AuthOutcome submitPassword(std::string_view password);
    AuthOutcome submitRegistration(std::string_view firstName, std::string_view lastName);
    AuthOutcome markOtherDeviceConfirmed();
    AuthOutcome submitEmail(std::string_view email);
    AuthOutcome submitEmailCode(std::string_view code);

    // Records a terminal failure (network, revoked session, API error).
    AuthOutcome fail(std::string reason);
    void reset();

    // Normalises to E.164 ("+<digits>") or returns an empty string when the
    // input is not a plausible international number.
    static std::string normalizePhone(std::string_view raw);
    // Telegram login codes are short digit strings; length varies by region and
    // delivery method, so accept 3-10 digits.
    static bool isValidCode(std::string_view code);
    static bool isValidEmail(std::string_view email);

private:
    AuthOutcome reject(std::string_view why);
    AuthOutcome accept();
    bool alreadySubmitted(std::string_view kind) const;
    void noteSubmission(std::string_view kind);

    AuthState state_ = AuthState::Uninitialized;
    std::string lastError_;
    std::string submittedKind_;  // guards double-submit until TDLib replies
};

}  // namespace nyxo::telegram
