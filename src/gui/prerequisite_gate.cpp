// prerequisite_gate.cpp — the "is this PC ready?" step shown before the app.
//
// The user's request was exact: check the machine first; if everything needed
// is installed, show nothing and start normally; if not, say precisely what is
// missing and offer one Install button that puts it there automatically.
//
// So this file deliberately has no "skip"/"later" escape hatch competing with
// the main action, and it is only ever built when something is missing. A
// complete machine pays one registry read and never sees a window.

#include "nyxo/app/prerequisite_gate.h"

#include "nyxo/app/prerequisites.h"

#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QProgressDialog>
#include <QPushButton>
#include <QStringList>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace nyxo::app {
namespace {

QString statusText(const Prerequisite& p) {
    switch (p.state) {
    case PrerequisiteState::Satisfied:
        return QStringLiteral("Installed");
    case PrerequisiteState::Outdated:
        return QStringLiteral("Needs an update");
    case PrerequisiteState::Missing:
        return QStringLiteral("Missing");
    case PrerequisiteState::Unknown:
        return QStringLiteral("Could not check");
    }
    return QStringLiteral("Unknown");
}

// Black background and white text, matching the main window. This dialog is
// shown before the main window exists, so it cannot inherit that stylesheet.
const char* kGateStyle = R"(
    QDialog { background: #000000; }
    QLabel { color: #e5e5ea; background: transparent; }
    QLabel#hero { font-size: 22px; font-weight: 700; color: #ffffff; }
    QLabel#metric { font-size: 15px; font-weight: 600; color: #ffffff; }
    QLabel#hint { color: #98989d; font-weight: 400; }
    QPushButton { background: #2c2c2e; color: #f5f5f7; border: 1px solid #3a3a3c;
        border-radius: 11px; padding: 10px 20px; font-weight: 600; font-size: 13px; }
    QPushButton:hover { background: #3a3a3c; }
    QPushButton:pressed { background: #48484a; }
    QPushButton:disabled { color: #636366; background: #1c1c1e; border-color: #2c2c2e; }
    QPushButton:default { background: #f5f5f7; border-color: #f5f5f7; color: #0a0a0c; }
    QProgressBar { background: #2c2c2e; border: none; border-radius: 6px;
        height: 8px; text-align: center; color: transparent; }
    QProgressBar::chunk { background: #f5f5f7; border-radius: 6px; }
)";

// The setup screen. Deliberately a class local to this file: it needs no
// signals of its own (QDialog already provides accept/reject and the connects
// are lambdas), so it needs no moc step and no public header.
class GateDialog : public QDialog {
public:
    explicit GateDialog(std::vector<Prerequisite> needed, QWidget* parent = nullptr)
        : QDialog(parent), needed_(std::move(needed)) {
        setWindowTitle(QStringLiteral("NYXO STORAGE"));
        setMinimumWidth(560);
        setStyleSheet(QString::fromLatin1(kGateStyle));

        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(28, 26, 28, 24);
        layout->setSpacing(14);

        auto* heading = new QLabel(
            QStringLiteral("Setup needed before NYXO STORAGE can run"), this);
        heading->setObjectName(QStringLiteral("hero"));
        heading->setWordWrap(true);
        layout->addWidget(heading);

        auto* intro = new QLabel(
            QStringLiteral("This PC is missing software the drive depends on. "
                           "Your data and settings are untouched."),
            this);
        intro->setObjectName(QStringLiteral("hint"));
        intro->setWordWrap(true);
        layout->addWidget(intro);

        // One block per requirement so the reason is never implied: each item
        // names the package, its state, and the exact consequence in plain
        // words for someone who does not know what a runtime or a driver is.
        for (const auto& p : needed_) {
            auto* box = new QWidget(this);
            auto* boxLayout = new QVBoxLayout(box);
            boxLayout->setContentsMargins(0, 6, 0, 6);
            boxLayout->setSpacing(2);

            auto* title = new QLabel(
                QString::fromStdString(p.name) + QStringLiteral(" — ") + statusText(p), box);
            title->setObjectName(QStringLiteral("metric"));
            boxLayout->addWidget(title);

            auto* why = new QLabel(QString::fromStdString(p.consequence), box);
            why->setWordWrap(true);
            boxLayout->addWidget(why);

            if (!p.detail.empty()) {
                auto* detail = new QLabel(QString::fromStdString(p.detail), box);
                detail->setObjectName(QStringLiteral("hint"));
                detail->setWordWrap(true);
                boxLayout->addWidget(detail);
            }
            layout->addWidget(box);
        }

        auto* note = new QLabel(
            QStringLiteral("Windows will ask for administrator permission while the missing "
                           "packages are installed. Each installer runs silently."),
            this);
        note->setObjectName(QStringLiteral("hint"));
        note->setWordWrap(true);
        layout->addWidget(note);

        status_ = new QLabel(this);
        status_->setObjectName(QStringLiteral("hint"));
        status_->setWordWrap(true);
        status_->hide();
        layout->addWidget(status_);

        auto* buttons = new QDialogButtonBox(this);
        auto* quit = buttons->addButton(QStringLiteral("Quit"), QDialogButtonBox::RejectRole);
        auto* install = buttons->addButton(QStringLiteral("Install and continue"),
                                           QDialogButtonBox::AcceptRole);
        install->setDefault(true);
        layout->addWidget(buttons);
        connect(quit, &QPushButton::clicked, this, &QDialog::reject);
        connect(install, &QPushButton::clicked, this, [this] { installMissingPackages(); });
    }

private:
    // Runs the installer on a worker thread and drives a progress dialog from a
    // timer on this (the UI) thread. The worker owns no QObject, so there is
    // nothing that can be destroyed while it is still running.
    void installMissingPackages() {
        for (auto* button : findChildren<QPushButton*>()) button->setEnabled(false);
        status_->show();
        status_->setText(QStringLiteral("Starting..."));

        auto* progress = new QProgressDialog(QStringLiteral("Preparing..."), QString(), 0, 0, this);
        progress->setWindowTitle(QStringLiteral("NYXO STORAGE"));
        progress->setWindowModality(Qt::ApplicationModal);
        progress->setMinimumDuration(0);
        progress->setAutoClose(false);
        progress->setAutoReset(false);
        progress->show();

        std::thread worker([this] {
            result_ = installMissing(needed_, [this](const InstallProgress& step) {
                // One QString assignment from the worker; the poller reads it
                // for display only, so a lock around it would buy nothing.
                step_ = QString::fromStdString(step.step);
            });
            finished_ = true;
        });

        auto* timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this, progress, timer] {
            if (!finished_) {
                if (!step_.isEmpty()) progress->setLabelText(step_);
                return;
            }
            timer->stop();
            progress->close();
            if (worker_.joinable()) worker_.join();

            for (auto* button : findChildren<QPushButton*>()) button->setEnabled(true);
            if (result_.elevatedDeclined) {
                status_->setText(QStringLiteral(
                    "The administrator prompt was cancelled, so nothing was installed. "
                    "Choose \"Install and continue\" again when you are ready."));
                return;
            }
            if (!result_.ok) {
                QStringList lines;
                for (const auto& failure : result_.failed) {
                    lines << QString::fromStdString(failure);
                }
                status_->setText(QStringLiteral("Could not install everything:\n") +
                                 lines.join(QStringLiteral("\n")));
                // Re-detect so the list above shows the new truth, and let the
                // user retry: a transient network failure is not a dead end.
                needed_ = detectPrerequisites();
                return;
            }
            accept();
        });
        timer->start(120);
        worker_ = std::move(worker);
    }

    std::vector<Prerequisite> needed_;
    QLabel* status_ = nullptr;
    InstallResult result_;
    std::atomic<bool> finished_{false};
    QString step_;
    std::thread worker_;
};

}  // namespace

bool prerequisitesReady(std::vector<Prerequisite>* details) {
    auto found = detectPrerequisites();
    const bool ok = allSatisfied(found);
    if (details != nullptr) *details = std::move(found);
    return ok;
}

bool runPrerequisiteGate() {
    std::vector<Prerequisite> needed;
    if (prerequisitesReady(&needed)) return true;

    // At most a few attempts: each one means "installed, but detection still
    // disagrees", which is worth showing once more with fresh facts. A loop
    // without a bound would trap the user in a dialog they cannot leave.
    std::vector<Prerequisite> current = std::move(needed);
    for (int attempt = 0; attempt < 3; ++attempt) {
        GateDialog dialog(current);
        if (dialog.exec() != QDialog::Accepted) return false;
        // Trust the machine, not the installer's exit code: only continue when
        // detection now agrees everything is present.
        std::vector<Prerequisite> after;
        if (prerequisitesReady(&after)) return true;
        current = std::move(after);
    }
    return false;
}

bool runPrerequisiteGatePreview(const std::string& screenshotPath) {
    // Force the "something is missing" appearance so the dialog can be
    // inspected on a complete machine. Without this the only way to see the
    // screen a fresh PC shows would be to break a working installation.
    auto forced = detectPrerequisites();
    for (auto& p : forced) {
        p.state = PrerequisiteState::Missing;
        p.detail = "Not installed on this machine.";
    }
    GateDialog dialog(forced);
    dialog.show();
    QApplication::processEvents();
    QApplication::processEvents();

    bool ok = true;
    if (!screenshotPath.empty()) {
        ok = dialog.grab().save(QString::fromStdString(screenshotPath));
    }

    // Print what the dialog actually displays, and whether any text is being
    // cut off. A screenshot alone cannot be checked by a machine, and the point
    // of this switch is that the "missing" screen is verifiable without
    // breaking a working installation.
    std::printf("PREREQUISITE PREVIEW %dx%d\n", dialog.width(), dialog.height());
    bool clipped = false;
    for (auto* label : dialog.findChildren<QLabel*>()) {
        const QString text = label->text();
        if (text.isEmpty()) continue;
        // Word-wrapped labels report a height that fits their wrapped text;
        // a label whose real height is under its wrapped minimum is clipping.
        const int needed = label->heightForWidth(label->width()) > 0
                               ? label->heightForWidth(label->width())
                               : label->sizeHint().height();
        if (label->wordWrap() && label->height() + 1 < needed) clipped = true;
        std::printf("  [%-7s] %s\n", label->objectName().toUtf8().constData(),
                    text.toUtf8().constData());
    }
    bool hasInstall = false;
    for (auto* button : dialog.findChildren<QPushButton*>()) {
        std::printf("  [button ] %s\n", button->text().toUtf8().constData());
        if (button->text().contains(QStringLiteral("Install"))) hasInstall = true;
    }
    std::printf("PREREQUISITE PREVIEW %s: install button %s, text %s\n",
                ok ? "rendered" : "NOT rendered", hasInstall ? "present" : "MISSING",
                clipped ? "CLIPPED" : "fits");
    dialog.close();
    return ok && hasInstall && !clipped;
}

}  // namespace nyxo::app
