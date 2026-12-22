// nyxo_auth_window.cpp — Telegram sign-in dialog.
//
// The dialog is a thin view over the real TDLib authorization state machine.
// It asks for exactly one thing at a time and submits it through
// ApplicationController; the next screen appears only when TDLib advances.

#include "nyxo_auth_window.h"
#include "application_controller.h"

#include <QDialogButtonBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include "nyxo/telegram/auth.h"

namespace nyxo {

namespace {

QString promptText(telegram::AuthState state) {
    using namespace nyxo::telegram;
    switch (promptFor(state)) {
        case AuthPrompt::PhoneNumber: return QStringLiteral("Phone number");
        case AuthPrompt::Code: return QStringLiteral("Login code");
        case AuthPrompt::Password: return QStringLiteral("Two-step password");
        case AuthPrompt::Registration: return QStringLiteral("Create account");
        case AuthPrompt::OtherDevice: return QStringLiteral("Confirm on another device");
        case AuthPrompt::EmailAddress: return QStringLiteral("Recovery email");
        case AuthPrompt::EmailCode: return QStringLiteral("Email code");
        case AuthPrompt::InternalError: return QStringLiteral("Error");
        case AuthPrompt::None: return QStringLiteral("Connecting");
    }
    return QStringLiteral("Connecting");
}

QString promptHint(telegram::AuthState state) {
    using namespace nyxo::telegram;
    switch (promptFor(state)) {
        case AuthPrompt::PhoneNumber:
            return QStringLiteral("Enter your phone number in international format, "
                                  "for example +15551234567.");
        case AuthPrompt::Code:
            return QStringLiteral("Enter the code Telegram sent you.");
        case AuthPrompt::Password:
            return QStringLiteral("Enter your two-step verification password.");
        case AuthPrompt::OtherDevice:
            return QStringLiteral("Confirm this sign-in from your Telegram app on "
                                  "another device, then wait.");
        case AuthPrompt::EmailAddress:
            return QStringLiteral("Enter the recovery email for this account.");
        case AuthPrompt::EmailCode:
            return QStringLiteral("Enter the code Telegram emailed you.");
        case AuthPrompt::Registration:
            return QStringLiteral("This number has no Telegram account yet. Enter your "
                                  "first name, then your last name, to create one.");
        case AuthPrompt::InternalError:
            return QStringLiteral("Telegram reported a problem. Close and retry.");
        case AuthPrompt::None:
            return QStringLiteral("Connecting to Telegram…");
    }
    return QStringLiteral("Connecting to Telegram…");
}

bool needsTextEntry(telegram::AuthState state) {
    using namespace nyxo::telegram;
    switch (promptFor(state)) {
        case AuthPrompt::PhoneNumber:
        case AuthPrompt::Code:
        case AuthPrompt::Password:
        case AuthPrompt::EmailAddress:
        case AuthPrompt::EmailCode:
        case AuthPrompt::Registration:
            return true;
        default:
            return false;
    }
}

// What the single-input box should say it wants, per step.
QString defaultPlaceholder(telegram::AuthState state) {
    using namespace nyxo::telegram;
    switch (promptFor(state)) {
        case AuthPrompt::PhoneNumber: return QStringLiteral("+15551234567");
        case AuthPrompt::Code: return QStringLiteral("12345");
        case AuthPrompt::Password: return QStringLiteral("Password");
        case AuthPrompt::EmailAddress: return QStringLiteral("you@example.com");
        case AuthPrompt::EmailCode: return QStringLiteral("12345");
        case AuthPrompt::Registration:
        case AuthPrompt::OtherDevice:
        case AuthPrompt::InternalError:
        case AuthPrompt::None:
            return QString();
    }
    return QString();
}

bool isPasswordField(telegram::AuthState state) {
    return promptFor(state) == telegram::AuthPrompt::Password ||
           promptFor(state) == telegram::AuthPrompt::EmailCode;
}

}  // namespace

NyxoAuthDialog::NyxoAuthDialog(ApplicationController& controller, QWidget* parent)
    : QDialog(parent), controller_(controller) {
    setWindowTitle(QStringLiteral("Connect Telegram"));
    setMinimumWidth(460);
    // Same black language as the main window: near-black surface, white type, a
    // single high-contrast primary action, nothing decorative.
    setStyleSheet(QStringLiteral(R"(
        QDialog, QWidget { background: #000000; color: #f5f5f7;
            font-family: "Segoe UI Variable", "Segoe UI", "Inter", Arial, sans-serif;
            font-size: 13px; }
        QLabel { color: #e5e5ea; background: transparent; }
        QLabel#hint { color: #98989d; }
        QLineEdit { background: #2c2c2e; border: 1px solid #3a3a3c; border-radius: 11px;
            padding: 11px 13px; color: #f5f5f7; font-size: 14px; }
        QLineEdit:focus { border-color: #f5f5f7; }
        QPushButton { background: #2c2c2e; color: #f5f5f7; border: 1px solid #3a3a3c;
            border-radius: 11px; padding: 10px 20px; font-weight: 600; }
        QPushButton:hover { background: #3a3a3c; }
        QPushButton:disabled { color: #636366; }
        QPushButton#primary { background: #f5f5f7; border-color: #f5f5f7; color: #0a0a0c; }
        QPushButton#primary:hover { background: #ffffff; }
        QPushButton#primary:disabled { background: #48484a; border-color: #48484a; color: #98989d; }
    )"));

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(26, 24, 26, 22);
    layout->setSpacing(12);

    titleLabel = new QLabel(QStringLiteral("Connecting"), this);
    QFont titleFont = titleLabel->font();
    titleFont.setPointSizeF(16.0);
    titleFont.setBold(true);
    titleLabel->setFont(titleFont);
    layout->addWidget(titleLabel);

    hintLabel = new QLabel(this);
    hintLabel->setObjectName("hint");
    hintLabel->setWordWrap(true);
    layout->addWidget(hintLabel);

    input = new QLineEdit(this);
    input->setPlaceholderText(QStringLiteral("+15551234567"));
    layout->addWidget(input);

    input2 = new QLineEdit(this);
    input2->setPlaceholderText(QStringLiteral("Last name (optional)"));
    input2->setVisible(false);
    layout->addWidget(input2);

    errorLabel = new QLabel(this);
    errorLabel->setWordWrap(true);
    errorLabel->setStyleSheet(QStringLiteral("color: #ff6961; font-weight: 500;"));
    layout->addWidget(errorLabel);

    auto* buttons = new QHBoxLayout;
    resendButton = new QPushButton(QStringLiteral("Resend code"), this);
    resendButton->setVisible(false);
    buttons->addWidget(resendButton);

    cancelButton = new QPushButton(QStringLiteral("Cancel"), this);
    buttons->addWidget(cancelButton);

    submitButton = new QPushButton(QStringLiteral("Continue"), this);
    submitButton->setObjectName("primary");
    submitButton->setDefault(true);
    buttons->addWidget(submitButton);
    layout->addLayout(buttons);

    connect(submitButton, &QPushButton::clicked, this, &NyxoAuthDialog::onSubmit);
    connect(cancelButton, &QPushButton::clicked, this, &QDialog::reject);
    connect(resendButton, &QPushButton::clicked, this, &NyxoAuthDialog::onResend);
    connect(input, &QLineEdit::returnPressed, this, &NyxoAuthDialog::onSubmit);
    connect(input2, &QLineEdit::returnPressed, this, &NyxoAuthDialog::onSubmit);

    connect(&pollTimer_, &QTimer::timeout, this, &NyxoAuthDialog::refresh);
    pollTimer_.setInterval(500);
    pollTimer_.start();

    pendingStep_ = -1;
    refresh();
}

NyxoAuthDialog::~NyxoAuthDialog() {
    pollTimer_.stop();
}

void NyxoAuthDialog::refresh() {
    const StatusSnapshot snap = controller_.snapshot();
    const auto state = static_cast<telegram::AuthState>(snap.authState);

    if (state == telegram::AuthState::Ready) {
        // Only finish once the account is actually authorized.
        pollTimer_.stop();
        accept();
        return;
    }

    if (state == telegram::AuthState::Closed ||
        state == telegram::AuthState::Closing ||
        state == telegram::AuthState::Error) {
        showError(QString::fromStdString(
            snap.telegramError.empty() ? "Telegram is unavailable." : snap.telegramError));
        return;
    }

    if (static_cast<int>(state) != pendingStep_) {
        pendingStep_ = static_cast<int>(state);
        errorLabel->clear();
        input->clear();
        const bool entry = needsTextEntry(state);
        const bool registration =
            promptFor(state) == telegram::AuthPrompt::Registration;
        input->setVisible(entry);
        input->setEchoMode(isPasswordField(state) ? QLineEdit::Password : QLineEdit::Normal);
        // TDLib's registerUser takes a first and a last name, so the
        // registration step needs a second box; every other step needs one.
        input2->setVisible(registration);
        input2->clear();
        if (entry) {
            input->setPlaceholderText(registration ? QStringLiteral("First name")
                                                  : defaultPlaceholder(state));
        }
        submitButton->setVisible(entry);
        resendButton->setVisible(promptFor(state) == telegram::AuthPrompt::Code);
    }

    titleLabel->setText(promptText(state));
    if (hintLabel->text() != promptHint(state)) hintLabel->setText(promptHint(state));
}

void NyxoAuthDialog::onSubmit() {
    const auto state = static_cast<telegram::AuthState>(pendingStep_);
    const std::string text = input->text().toStdString();
    if (text.empty()) {
        errorLabel->setText(QStringLiteral("Enter a value to continue."));
        return;
    }

    std::string error;
    bool ok = false;
    switch (promptFor(state)) {
        case telegram::AuthPrompt::PhoneNumber:
            ok = controller_.submitPhoneNumber(text, &error);
            break;
        case telegram::AuthPrompt::Code:
            ok = controller_.submitCode(text, &error);
            break;
        case telegram::AuthPrompt::Password:
            ok = controller_.submitPassword(text, &error);
            break;
        case telegram::AuthPrompt::EmailCode:
            // checkAuthenticationCode is for phone codes only; Telegram's
            // emailed code needs checkAuthenticationEmailCode.
            ok = controller_.submitEmailCode(text, &error);
            break;
        case telegram::AuthPrompt::EmailAddress:
            ok = controller_.submitEmail(text, &error);
            break;
        case telegram::AuthPrompt::Registration:
            // A brand-new number: TDLib stages a firstName/lastName payload
            // instead of a code. Without this the "Create account" screen had
            // no way to submit and a new user could never finish signing in.
            ok = controller_.registerUser(text, input2->text().toStdString(), &error);
            break;
        default:
            error = "This step cannot be submitted from here.";
            break;
    }

    if (!ok) {
        showError(QString::fromStdString(
            error.empty() ? "Telegram rejected that value." : error));
        return;
    }
    input->clear();
    input2->clear();
    errorLabel->clear();
    // The poll timer advances the UI when TDLib reports the next state.
}

void NyxoAuthDialog::onResend() {
    std::string error;
    // This used to call submitCode("") -- a checkAuthenticationCode with an
    // empty code, which Telegram rejects outright -- and then unconditionally
    // print "Requested a new code", so the button never sent a code and always
    // claimed success.
    if (!controller_.resendCode(&error)) {
        showError(QString::fromStdString(
            error.empty() ? "Telegram could not resend the code." : error));
        return;
    }
    errorLabel->setStyleSheet(QString());  // back to the muted hint colour
    errorLabel->setText(QStringLiteral("A new code has been requested from Telegram."));
}

void NyxoAuthDialog::showError(const QString& message) {
    errorLabel->setText(message);
}

}  // namespace nyxo
