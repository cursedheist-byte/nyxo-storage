#include "nyxo/telegram/auth.h"

#include <algorithm>
#include <cctype>

namespace nyxo::telegram {

std::string_view toString(AuthState state) {
    switch (state) {
        case AuthState::Uninitialized: return "uninitialized";
        case AuthState::WaitTdlibParameters: return "wait_tdlib_parameters";
        case AuthState::WaitPhoneNumber: return "wait_phone_number";
        case AuthState::WaitCode: return "wait_code";
        case AuthState::WaitPassword: return "wait_password";
        case AuthState::WaitRegistration: return "wait_registration";
        case AuthState::WaitOtherDeviceConfirmation: return "wait_other_device_confirmation";
        case AuthState::WaitEmailAddress: return "wait_email_address";
        case AuthState::WaitEmailCode: return "wait_email_code";
        case AuthState::Ready: return "ready";
        case AuthState::Closing: return "closing";
        case AuthState::Closed: return "closed";
        case AuthState::Error: return "error";
    }
    return "unknown";
}

AuthPrompt promptFor(AuthState state) {
    switch (state) {
        case AuthState::WaitTdlibParameters: return AuthPrompt::None;  // app-level, not user input
        case AuthState::WaitPhoneNumber: return AuthPrompt::PhoneNumber;
        case AuthState::WaitCode: return AuthPrompt::Code;
        case AuthState::WaitPassword: return AuthPrompt::Password;
        case AuthState::WaitRegistration: return AuthPrompt::Registration;
        case AuthState::WaitOtherDeviceConfirmation: return AuthPrompt::OtherDevice;
        case AuthState::WaitEmailAddress: return AuthPrompt::EmailAddress;
        case AuthState::WaitEmailCode: return AuthPrompt::EmailCode;
        case AuthState::Error: return AuthPrompt::InternalError;
        case AuthState::Uninitialized:
        case AuthState::Ready:
        case AuthState::Closing:
        case AuthState::Closed:
            return AuthPrompt::None;
    }
    return AuthPrompt::None;
}

std::string_view toString(AuthPrompt prompt) {
    switch (prompt) {
        case AuthPrompt::None: return "none";
        case AuthPrompt::PhoneNumber: return "phone_number";
        case AuthPrompt::Code: return "code";
        case AuthPrompt::Password: return "password";
        case AuthPrompt::Registration: return "registration";
        case AuthPrompt::OtherDevice: return "other_device";
        case AuthPrompt::EmailAddress: return "email_address";
        case AuthPrompt::EmailCode: return "email_code";
        case AuthPrompt::InternalError: return "internal_error";
    }
    return "unknown";
}

void AuthStateMachine::applyObservedState(AuthState observed) {
    if (observed != state_) {
        submittedKind_.clear();
    }
    state_ = observed;
    if (observed != AuthState::Error) {
        lastError_.clear();
    }
}

AuthOutcome AuthStateMachine::reject(std::string_view why) {
    AuthOutcome out;
    out.accepted = false;
    out.error.assign(why);
    return out;
}

AuthOutcome AuthStateMachine::accept() {
    AuthOutcome out;
    out.accepted = true;
    return out;
}

bool AuthStateMachine::alreadySubmitted(std::string_view kind) const {
    return !submittedKind_.empty() && submittedKind_ == kind;
}

void AuthStateMachine::noteSubmission(std::string_view kind) { submittedKind_.assign(kind); }

std::string AuthStateMachine::normalizePhone(std::string_view raw) {
    std::string digits;
    digits.reserve(raw.size());

    for (char c : raw) {
        if (c >= '0' && c <= '9') {
            digits.push_back(c);
        } else if (c == '+') {
            if (!digits.empty()) return {};  // '+' is only legal as the prefix
        } else if (c == ' ' || c == '-' || c == '(' || c == ')' || c == '.' || c == '\t') {
            continue;
        } else {
            return {};
        }
    }

    // "00" is the international call prefix in most of the world.
    if (digits.size() >= 2 && digits[0] == '0' && digits[1] == '0') {
        digits.erase(0, 2);
    }
    if (digits.size() < 7 || digits.size() > 15) return {};

    std::string out;
    out.reserve(digits.size() + 1);
    out.push_back('+');
    out.append(digits);
    return out;
}

bool AuthStateMachine::isValidCode(std::string_view code) {
    std::size_t digits = 0;
    for (char c : code) {
        if (c == ' ' || c == '-') continue;
        if (c < '0' || c > '9') return false;
        ++digits;
    }
    return digits >= 3 && digits <= 10;
}

bool AuthStateMachine::isValidEmail(std::string_view email) {
    if (email.size() < 3 || email.size() > 254) return false;
    const auto at = email.find('@');
    if (at == std::string_view::npos || at == 0 || at + 1 >= email.size()) return false;
    if (email.find('@', at + 1) != std::string_view::npos) return false;
    const auto dot = email.rfind('.');
    if (dot == std::string_view::npos || dot < at + 2 || dot + 2 > email.size()) return false;
    return std::none_of(email.begin(), email.end(), [](unsigned char c) {
        return std::iscntrl(c) || std::isspace(c);
    });
}

AuthOutcome AuthStateMachine::submitPhoneNumber(std::string_view phone) {
    if (state_ != AuthState::WaitPhoneNumber) {
        return reject("a phone number is not expected in the current state");
    }
    if (alreadySubmitted("phone")) {
        return reject("phone number was already submitted; waiting for Telegram");
    }
    if (normalizePhone(phone).empty()) {
        return reject("enter a phone number in international format, e.g. +15550109999");
    }
    noteSubmission("phone");
    return accept();
}

AuthOutcome AuthStateMachine::submitCode(std::string_view code) {
    if (state_ != AuthState::WaitCode) {
        return reject("a login code is not expected in the current state");
    }
    if (alreadySubmitted("code")) {
        return reject("login code was already submitted; waiting for Telegram");
    }
    if (!isValidCode(code)) {
        return reject("the login code must be 3 to 10 digits");
    }
    noteSubmission("code");
    return accept();
}

AuthOutcome AuthStateMachine::submitPassword(std::string_view password) {
    if (state_ != AuthState::WaitPassword) {
        return reject("a two-step verification password is not expected in the current state");
    }
    if (alreadySubmitted("password")) {
        return reject("password was already submitted; waiting for Telegram");
    }
    if (password.empty()) {
        return reject("the two-step verification password is empty");
    }
    if (password.size() > 256) {
        return reject("the two-step verification password is too long");
    }
    noteSubmission("password");
    return accept();
}

AuthOutcome AuthStateMachine::submitRegistration(std::string_view firstName,
                                                 std::string_view lastName) {
    if (state_ != AuthState::WaitRegistration) {
        return reject("registration is not expected in the current state");
    }
    if (alreadySubmitted("registration")) {
        return reject("registration was already submitted; waiting for Telegram");
    }
    const bool firstOk = !firstName.empty() && firstName.size() <= 64;
    const bool lastOk = lastName.size() <= 64;
    if (!firstOk || !lastOk) {
        return reject("enter a first name (up to 64 characters)");
    }
    noteSubmission("registration");
    return accept();
}

AuthOutcome AuthStateMachine::markOtherDeviceConfirmed() {
    if (state_ != AuthState::WaitOtherDeviceConfirmation) {
        return reject("no device confirmation is pending");
    }
    return accept();
}

AuthOutcome AuthStateMachine::submitEmail(std::string_view email) {
    if (state_ != AuthState::WaitEmailAddress) {
        return reject("an email address is not expected in the current state");
    }
    if (!isValidEmail(email)) {
        return reject("enter a valid email address");
    }
    noteSubmission("email");
    return accept();
}

AuthOutcome AuthStateMachine::submitEmailCode(std::string_view code) {
    if (state_ != AuthState::WaitEmailCode) {
        return reject("an email code is not expected in the current state");
    }
    if (!isValidCode(code)) {
        return reject("the email code must be 3 to 10 digits");
    }
    noteSubmission("email_code");
    return accept();
}

AuthOutcome AuthStateMachine::fail(std::string reason) {
    lastError_ = reason.empty() ? "Telegram authorization failed" : std::move(reason);
    submittedKind_.clear();
    state_ = AuthState::Error;
    AuthOutcome out;
    out.accepted = false;
    out.error = lastError_;
    return out;
}

void AuthStateMachine::reset() {
    state_ = AuthState::Uninitialized;
    lastError_.clear();
    submittedKind_.clear();
}

}  // namespace nyxo::telegram
