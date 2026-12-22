#pragma once

// NyxoAuthDialog — Telegram sign-in, driven by the real TDLib auth state.
//
// The dialog shows exactly the field TDLib is currently asking for (phone
// number, login code, or two-step password) and submits it through
// ApplicationController. It never guesses the next step: it polls the real
// authState and only advances when TDLib does.

#include <QDialog>
#include <QTimer>
#include <string>

class QLabel;
class QLineEdit;
class QPushButton;
class QWidget;

namespace nyxo {

class ApplicationController;

class NyxoAuthDialog : public QDialog {
    Q_OBJECT

public:
    explicit NyxoAuthDialog(ApplicationController& controller, QWidget* parent = nullptr);
    ~NyxoAuthDialog() override;

private slots:
    void refresh();
    void onSubmit();
    void onResend();

private:
    void showInput(int authState, const QString& title, const QString& hint);
    void showError(const QString& message);

    ApplicationController& controller_;

    QLabel* titleLabel = nullptr;
    QLabel* hintLabel = nullptr;
    QLabel* errorLabel = nullptr;
    QLineEdit* input = nullptr;
    // Second field, used only for the registration step (first + last name).
    QLineEdit* input2 = nullptr;
    QPushButton* submitButton = nullptr;
    QPushButton* resendButton = nullptr;
    QPushButton* cancelButton = nullptr;

    // Auth step the current form is collecting for (AuthState enum value).
    int pendingStep_ = 0;
    QTimer pollTimer_;
};

}  // namespace nyxo
