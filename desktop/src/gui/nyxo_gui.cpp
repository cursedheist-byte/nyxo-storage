// nyxo_gui.cpp — NYXO STORAGE Qt 6 desktop application (entry point + window).
//
// Consumer application: install, open, connect Telegram, and use the drive.
// Every status shown here is read from ApplicationController, which drives the
// same encrypted engine and TDLib session the CLI uses. Nothing is simulated.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "nyxo_gui.h"
#include "application_controller.h"
#include "nyxo_auth_window.h"

#include "nyxo/app/prerequisite_gate.h"

#include <windows.h>

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QAbstractButton>
#include <QCoreApplication>
#include <QEventLoop>
#include <QScrollArea>
#include <QScrollBar>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QMenu>
#include <QSystemTrayIcon>
#include <QStyle>
#include <QWidget>

#include <algorithm>
#include <cstdio>
#include <string_view>
#include <string>

#include "nyxo/telegram/auth.h"
#include "nyxo/telegram/backend.h"
#include "nyxo/version.h"

namespace nyxo {

namespace {

const QString kAppStyle = QStringLiteral(R"(
    QMainWindow, QWidget { background: #000000; color: #f5f5f7;
        font-family: "Segoe UI Variable", "Segoe UI", "Inter", Arial, sans-serif;
        font-size: 13px; }
    QTabWidget::pane { border: none; background: transparent; }
    QTabBar { background: transparent; }
    QTabBar::tab { background: transparent; color: #98989d; padding: 10px 20px;
        border: none; font-size: 13px; font-weight: 500; margin-right: 4px; }
    QTabBar::tab:hover { color: #f5f5f7; }
    QTabBar::tab:selected { color: #ffffff; font-weight: 600;
        border-bottom: 2px solid #ffffff; }
    QGroupBox { border: 1px solid #2c2c2e; border-radius: 16px; margin-top: 26px;
        padding: 26px 22px 22px 22px; background: #1c1c1e; font-weight: 600;
        color: #f5f5f7; }
    QGroupBox::title { subcontrol-origin: margin; left: 20px; padding: 0 8px;
        color: #98989d; font-size: 11px; font-weight: 600;
        text-transform: uppercase; letter-spacing: 0.8px; }
    QLabel { color: #e5e5ea; background: transparent; }
    QLabel#hero { font-size: 40px; font-weight: 700; color: #ffffff;
        letter-spacing: -1px; }
    QLabel#metric { font-size: 24px; font-weight: 600; color: #ffffff;
        letter-spacing: -0.5px; }
    QLabel#hint { color: #98989d; font-weight: 400; }
    QLabel#badge { border-radius: 11px; padding: 6px 14px; font-weight: 600;
        font-size: 12px; background: #2c2c2e; color: #98989d; }
    QLabel#badge[ok="true"] { background: #f5f5f7; color: #0a0a0c; }
    QPushButton { background: #2c2c2e; color: #f5f5f7; border: 1px solid #3a3a3c;
        border-radius: 11px; padding: 10px 20px; font-weight: 600; font-size: 13px; }
    QPushButton:hover { background: #3a3a3c; }
    QPushButton:pressed { background: #48484a; }
    QPushButton:disabled { color: #636366; background: #1c1c1e; border-color: #2c2c2e; }
    QPushButton#primary { background: #f5f5f7; border-color: #f5f5f7; color: #0a0a0c; }
    QPushButton#primary:hover { background: #ffffff; border-color: #ffffff; }
    QPushButton#primary:disabled { background: #48484a; border-color: #48484a; color: #98989d; }
    QTableWidget { background: #1c1c1e; border: 1px solid #2c2c2e; border-radius: 12px;
        gridline-color: transparent; selection-background-color: #2c2c2e;
        alternate-background-color: #161618; color: #e5e5ea; }
    QTableWidget::item { padding: 8px; border-bottom: 1px solid #2c2c2e; }
    QHeaderView::section { background: transparent; color: #98989d; border: none;
        border-bottom: 1px solid #2c2c2e; padding: 10px 8px; font-weight: 600;
        font-size: 11px; text-transform: uppercase; letter-spacing: 0.6px; }
    QLineEdit, QSpinBox, QComboBox { background: #2c2c2e; border: 1px solid #3a3a3c;
        border-radius: 10px; padding: 9px 12px; color: #f5f5f7; }
    QLineEdit:focus, QSpinBox:focus, QComboBox:focus { border-color: #f5f5f7; }
    QCheckBox { color: #e5e5ea; spacing: 10px; font-weight: 500; }
    QCheckBox::indicator { width: 20px; height: 20px; border-radius: 6px;
        border: 1px solid #48484a; background: #2c2c2e; }
    QCheckBox::indicator:checked { background: #f5f5f7; border-color: #f5f5f7; }
    QProgressBar { background: #2c2c2e; border: none; border-radius: 6px;
        height: 8px; text-align: center; color: transparent; }
    QProgressBar::chunk { background: #f5f5f7; border-radius: 6px; }
    QScrollArea { border: none; background: transparent; }
    QScrollArea > QWidget > QWidget { background: transparent; }
    QScrollBar:vertical { background: transparent; width: 10px; margin: 0; }
    QScrollBar::handle:vertical { background: #48484a; border-radius: 5px;
        min-height: 30px; }
    QScrollBar::handle:vertical:hover { background: #636366; }
    QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
)");

QString bytes(std::uint64_t v) {
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
    double d = static_cast<double>(v);
    int u = 0;
    while (d >= 1024.0 && u < 5) {
        d /= 1024.0;
        ++u;
    }
    return QString::fromStdString(std::format("{:.2f} {}", d, units[u]));
}

QString connectionText(int state) {
    using namespace nyxo::telegram;
    switch (static_cast<ConnectionState>(state)) {
        case ConnectionState::Ready: return "Connected";
        case ConnectionState::Connecting: return "Connecting";
        case ConnectionState::Updating: return "Updating";
        case ConnectionState::WaitingForNetwork: return "Waiting for network";
        case ConnectionState::Disconnected: return "Disconnected";
    }
    return "Unknown";
}

// Wraps a tab page in a scroll area.
//
// Without this, Qt squeezes every group box on the page into the fixed tab
// height; once the natural height exceeds it, the extra rows are drawn outside
// their allotted rectangle and the text looks cut off at the top and bottom.
// The scroll area lets the page keep its natural height instead.
QScrollArea* scrollable(QWidget* content) {
    auto* area = new QScrollArea(content->parentWidget());
    area->setWidget(content);
    area->setWidgetResizable(true);
    area->setFrameShape(QFrame::NoFrame);
    area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    return area;
}

}  // namespace

// ---------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------
NyxoApplication::NyxoApplication(ApplicationController& controller, QWidget* parent)
    : QMainWindow(parent), controller_(controller) {
    setWindowTitle(QStringLiteral("NYXO STORAGE"));
    resize(1080, 760);
    setMinimumSize(900, 620);
    setStyleSheet(kAppStyle);

    setCentralWidget(new QWidget(this));
    auto* outer = new QVBoxLayout(centralWidget());
    outer->setContentsMargins(28, 24, 28, 24);
    outer->setSpacing(16);

    auto* header = new QHBoxLayout;
    auto* title = new QLabel(QStringLiteral("NYXO STORAGE"), this);
    QFont titleFont = title->font();
    titleFont.setPointSizeF(19.0);
    titleFont.setBold(true);
    title->setFont(titleFont);
    header->addWidget(title);
    header->addStretch();
    problemLabel = new QLabel(this);
    problemLabel->setObjectName("hint");
    problemLabel->setWordWrap(true);
    problemLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    header->addWidget(problemLabel, 1);
    outer->addLayout(header);

    auto* tabs = new QTabWidget(this);
    buildDashboardPage(tabs);
    buildTransfersPage(tabs);
    buildSettingsPage(tabs);
    outer->addWidget(tabs, 1);

    // A tray icon is what makes "close the window" different from "quit". The
    // drive keeps running while the window is hidden, so the user needs a way
    // back in and a deliberate way out.
    if (QSystemTrayIcon::isSystemTrayAvailable()) {
        trayMenu_ = new QMenu(this);
        QAction* showAction = trayMenu_->addAction(QStringLiteral("Open NYXO STORAGE"));
        connect(showAction, &QAction::triggered, this, [this] {
            show();
            setWindowState((windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
            raise();
            activateWindow();
        });
        trayMenu_->addSeparator();
        QAction* quitAction = trayMenu_->addAction(QStringLiteral("Quit and unmount"));
        connect(quitAction, &QAction::triggered, this, &NyxoApplication::onQuitRequested);

        trayIcon_ = new QSystemTrayIcon(windowIcon().isNull()
                                            ? style()->standardIcon(QStyle::SP_DriveHDIcon)
                                            : windowIcon(),
                                        this);
        trayIcon_->setToolTip(QStringLiteral("NYXO STORAGE - drive stays mounted"));
        trayIcon_->setContextMenu(trayMenu_);
        connect(trayIcon_, &QSystemTrayIcon::activated, this, &NyxoApplication::onTrayActivated);
        trayIcon_->show();
    }

    connect(&pollTimer_, &QTimer::timeout, this, &NyxoApplication::refresh);
    pollTimer_.setInterval(1000);
    pollTimer_.start();
    refresh();
}

void NyxoApplication::onTrayActivated(int reason) {
    if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) {
        show();
        setWindowState((windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
        raise();
        activateWindow();
        refresh();
    }
}

void NyxoApplication::onQuitRequested() {
    quitting_ = true;
    if (trayIcon_) trayIcon_->hide();
    // Unmount explicitly: this is the one action that is meant to take the
    // drive away, and it should do so cleanly rather than by process death.
    controller_.unmountDrive();
    pollTimer_.stop();
    QCoreApplication::quit();
}

NyxoApplication::~NyxoApplication() {
    pollTimer_.stop();
    if (vaultWorker_.joinable()) vaultWorker_.join();
}

void NyxoApplication::closeEvent(QCloseEvent* event) {
    // Closing the window must not take the drive away. The whole point of an
    // always-available storage volume is that it behaves like C: - closing a
    // management window cannot unmount it. The process therefore stays
    // resident (hidden) and keeps the WinFsp volume mounted; the tray icon or
    // `nyxo ctl` can still reach it, and re-opening the window reattaches to
    // the same mount. Only an explicit quit (tray -> Quit, or terminating the
    // process) unmounts.
    if (quitting_) {
        pollTimer_.stop();
        QMainWindow::closeEvent(event);
        return;
    }
    event->ignore();
    hide();
    if (trayIcon_ && trayIcon_->isVisible()) {
        trayIcon_->showMessage(
            QStringLiteral("NYXO STORAGE"),
            QStringLiteral("Still running in the background - your %1 drive stays mounted.")
                .arg(QString::fromStdString(controller_.snapshot().driveLetter)),
            QSystemTrayIcon::Information, 2500);
    } else {
        // No tray available: keep the volume but give the user no ghost window.
        QMainWindow::closeEvent(event);
    }
}

// ---------------------------------------------------------------------------
// Dashboard
// ---------------------------------------------------------------------------
void NyxoApplication::buildDashboardPage(QTabWidget* tabs) {
    auto* page = new QWidget(tabs);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(2, 18, 2, 22);
    layout->setSpacing(18);

    auto* badges = new QHBoxLayout;
    telegramBadge = new QLabel(QStringLiteral("Telegram"), page);
    telegramBadge->setObjectName("badge");
    driveBadge = new QLabel(QStringLiteral("N:"), page);
    driveBadge->setObjectName("badge");
    badges->addWidget(telegramBadge);
    badges->addWidget(driveBadge);
    badges->addStretch();
    layout->addLayout(badges);

    // Connection actions.
    auto* actions = new QGroupBox(QStringLiteral("Telegram account"), page);
    auto* actionRow = new QHBoxLayout(actions);
    accountLabel = new QLabel(QStringLiteral("Not signed in"), actions);
    accountLabel->setObjectName("hint");
    actionRow->addWidget(accountLabel);
    actionRow->addStretch();
    connectButton = new QPushButton(QStringLiteral("Connect Telegram"), actions);
    connectButton->setObjectName("primary");
    connect(connectButton, &QPushButton::clicked, this, &NyxoApplication::onConnectTelegram);
    disconnectButton = new QPushButton(QStringLiteral("Sign out"), actions);
    connect(disconnectButton, &QPushButton::clicked, this, &NyxoApplication::onDisconnectTelegram);
    actionRow->addWidget(disconnectButton);
    actionRow->addWidget(connectButton);
    layout->addWidget(actions);

    // Drive.
    auto* driveGroup = new QGroupBox(QStringLiteral("Drive"), page);
    auto* driveLayout = new QHBoxLayout(driveGroup);
    auto* driveInfo = new QVBoxLayout;
    auto* letter = new QLabel(QStringLiteral("N:"), driveGroup);
    letter->setObjectName("hero");
    virtualCapacity = new QLabel(driveGroup);
    virtualCapacity->setObjectName("hint");
    driveInfo->addWidget(letter);
    driveInfo->addWidget(virtualCapacity);
    driveLayout->addLayout(driveInfo);
    driveLayout->addStretch();
    mountButton = new QPushButton(QStringLiteral("Mount drive"), driveGroup);
    mountButton->setObjectName("primary");
    connect(mountButton, &QPushButton::clicked, this, &NyxoApplication::onMountDrive);
    unmountButton = new QPushButton(QStringLiteral("Unmount"), driveGroup);
    connect(unmountButton, &QPushButton::clicked, this, &NyxoApplication::onUnmountDrive);
    driveLayout->addWidget(unmountButton);
    driveLayout->addWidget(mountButton);
    layout->addWidget(driveGroup);

    // Storage metrics.
    auto* metrics = new QGroupBox(QStringLiteral("Storage"), page);
    auto* grid = new QGridLayout(metrics);
    grid->setHorizontalSpacing(36);
    grid->setVerticalSpacing(6);
    const char* labels[] = {"Synced", "Pending upload", "RAM cache", "Queued segments"};
    QLabel** values[] = {&syncedValue, &pendingValue, &cacheValue, &queueValue};
    for (int i = 0; i < 4; ++i) {
        auto* name = new QLabel(QString::fromLatin1(labels[i]), metrics);
        name->setObjectName("hint");
        auto* value = new QLabel(QStringLiteral("—"), metrics);
        value->setObjectName("metric");
        *values[i] = value;
        grid->addWidget(name, 0, i);
        grid->addWidget(value, 1, i);
    }
    layout->addWidget(metrics);

    // Activity.
    auto* activityGroup = new QGroupBox(QStringLiteral("Stored files"), page);
    auto* activityLayout = new QVBoxLayout(activityGroup);
    activityTable = new QTableWidget(0, 4, activityGroup);
    activityTable->setHorizontalHeaderLabels(
        {QStringLiteral("Name"), QStringLiteral("Direction"),
         QStringLiteral("State"), QStringLiteral("Size")});
    activityTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    activityTable->verticalHeader()->setVisible(false);
    activityTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    activityTable->setSelectionMode(QAbstractItemView::NoSelection);
    activityTable->setMinimumHeight(230);
    activityLayout->addWidget(activityTable);
    layout->addWidget(activityGroup, 1);

    tabs->addTab(scrollable(page), QStringLiteral("Dashboard"));
}

// ---------------------------------------------------------------------------
// Transfers
// ---------------------------------------------------------------------------
void NyxoApplication::buildTransfersPage(QTabWidget* tabs) {
    auto* page = new QWidget(tabs);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(2, 18, 2, 22);
    layout->setSpacing(16);

    transferSummary = new QLabel(QStringLiteral("No transfers in progress"), page);
    transferSummary->setObjectName("hint");
    layout->addWidget(transferSummary);

    transfersTable = new QTableWidget(0, 4, page);
    transfersTable->setHorizontalHeaderLabels(
        {QStringLiteral("Name"), QStringLiteral("State"),
         QStringLiteral("Uploaded"), QStringLiteral("Size")});
    transfersTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    transfersTable->verticalHeader()->setVisible(false);
    transfersTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    transfersTable->setSelectionMode(QAbstractItemView::NoSelection);
    transfersTable->setMinimumHeight(330);
    layout->addWidget(transfersTable, 1);

    auto* row = new QHBoxLayout;
    row->addStretch();
    cancelAllButton = new QPushButton(QStringLiteral("Cancel all active work"), page);
    connect(cancelAllButton, &QPushButton::clicked, this, &NyxoApplication::onCancelAll);
    row->addWidget(cancelAllButton);
    layout->addLayout(row);

    tabs->addTab(scrollable(page), QStringLiteral("Transfers"));
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------
void NyxoApplication::buildSettingsPage(QTabWidget* tabs) {
    auto* page = new QWidget(tabs);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(2, 18, 2, 22);
    layout->setSpacing(16);

    auto* engineGroup = new QGroupBox(QStringLiteral("Storage engine"), page);
    auto* form = new QFormLayout(engineGroup);
    ramCacheSpin = new QSpinBox(engineGroup);
    ramCacheSpin->setRange(8, 4096);
    ramCacheSpin->setSuffix(QStringLiteral(" MiB"));
    form->addRow(QStringLiteral("RAM read cache"), ramCacheSpin);

    concurrencySpin = new QSpinBox(engineGroup);
    concurrencySpin->setRange(1, 8);
    form->addRow(QStringLiteral("Parallel uploads"), concurrencySpin);
    layout->addWidget(engineGroup);

    auto* driveGroup = new QGroupBox(QStringLiteral("Drive letter"), page);
    auto* driveForm = new QFormLayout(driveGroup);
    driveLetterCombo = new QComboBox(driveGroup);
    for (const char* letter : {"N:", "O:", "P:", "Q:", "R:"}) {
        driveLetterCombo->addItem(QString::fromLatin1(letter));
    }
    driveForm->addRow(QStringLiteral("Mount as"), driveLetterCombo);
    layout->addWidget(driveGroup);

    auto* startupGroup = new QGroupBox(QStringLiteral("Startup"), page);
    auto* startupLayout = new QVBoxLayout(startupGroup);
    autoMountCheck = new QCheckBox(
        QStringLiteral("Mount the drive automatically when I sign in to Windows"), startupGroup);
    auto* startupHint = new QLabel(
        QStringLiteral("The drive is mounted during sign-in, before you open the app, so its "
                       "contents are already there. Runs as your own user: no administrator "
                       "prompt."),
        startupGroup);
    startupHint->setObjectName("hint");
    startupHint->setWordWrap(true);
    startupLayout->addWidget(autoMountCheck);
    startupLayout->addWidget(startupHint);
    connect(autoMountCheck, &QCheckBox::toggled, this, &NyxoApplication::onAutoStartToggled);
    layout->addWidget(startupGroup);

    auto* recoveryGroup = new QGroupBox(QStringLiteral("Failed uploads"), page);
    auto* recoveryLayout = new QHBoxLayout(recoveryGroup);
    failedLabel = new QLabel(QStringLiteral("No failed uploads"), recoveryGroup);
    failedLabel->setObjectName("hint");
    recoveryLayout->addWidget(failedLabel, 1);
    auto* retry = new QPushButton(QStringLiteral("Retry failed uploads"), recoveryGroup);
    connect(retry, &QPushButton::clicked, this, &NyxoApplication::onRetryFailed);
    recoveryLayout->addWidget(retry);
    layout->addWidget(recoveryGroup);

    // Encrypted index vault: makes this account's files restorable on another
    // PC (Windows<->Windows) or after a fresh install. The snapshot is sealed
    // with the account master key; the master key itself is wrapped with a key
    // derived from this passphrase (PBKDF2-HMAC-SHA256, 300 000 rounds) before
    // it is uploaded to Telegram Saved Messages. The passphrase stays in memory
    // for this session only and is never written to disk.
    auto* vaultGroup = new QGroupBox(QStringLiteral("Encrypted vault backup"), page);
    auto* vaultLayout = new QVBoxLayout(vaultGroup);
    vaultLayout->setSpacing(10);
    auto* vaultHint = new QLabel(
        QStringLiteral("Back up this account's encrypted file index to Telegram so it can be "
                       "restored on another Windows PC or a fresh install. The passphrase is "
                       "kept in memory for this session only and is never stored or sent."),
        vaultGroup);
    vaultHint->setObjectName("hint");
    vaultHint->setWordWrap(true);
    vaultLayout->addWidget(vaultHint);

    vaultStateLabel = new QLabel(QStringLiteral("Passphrase: not set"), vaultGroup);
    vaultStateLabel->setObjectName("hint");
    vaultStateLabel->setWordWrap(true);
    vaultLayout->addWidget(vaultStateLabel);

    auto* vaultPassRow = new QHBoxLayout;
    vaultPassphraseEdit = new QLineEdit(vaultGroup);
    vaultPassphraseEdit->setEchoMode(QLineEdit::Password);
    vaultPassphraseEdit->setPlaceholderText(QStringLiteral("Vault passphrase (8+ characters)"));
    vaultPassphraseEdit->setMinimumWidth(220);
    vaultPassRow->addWidget(vaultPassphraseEdit, 1);
    vaultPassphraseSetButton = new QPushButton(QStringLiteral("Set passphrase"), vaultGroup);
    connect(vaultPassphraseSetButton, &QPushButton::clicked, this,
            &NyxoApplication::onVaultPassphraseSet);
    vaultPassRow->addWidget(vaultPassphraseSetButton);
    vaultLayout->addLayout(vaultPassRow);

    auto* vaultActionRow = new QHBoxLayout;
    vaultPassphraseClearButton = new QPushButton(QStringLiteral("Forget passphrase"), vaultGroup);
    connect(vaultPassphraseClearButton, &QPushButton::clicked, this,
            &NyxoApplication::onVaultPassphraseClear);
    vaultActionRow->addWidget(vaultPassphraseClearButton);
    vaultActionRow->addStretch();
    vaultBackupButton = new QPushButton(QStringLiteral("Back up now"), vaultGroup);
    vaultBackupButton->setObjectName("primary");
    connect(vaultBackupButton, &QPushButton::clicked, this, &NyxoApplication::onVaultBackupNow);
    vaultActionRow->addWidget(vaultBackupButton);
    vaultRestoreButton = new QPushButton(QStringLiteral("Restore from Telegram"), vaultGroup);
    connect(vaultRestoreButton, &QPushButton::clicked, this, &NyxoApplication::onVaultRestore);
    vaultActionRow->addWidget(vaultRestoreButton);
    vaultLayout->addLayout(vaultActionRow);

    vaultAutoCheck = new QCheckBox(
        QStringLiteral("Automatically back up changes while the passphrase is set"), vaultGroup);
    vaultAutoCheck->setChecked(false);
    vaultLayout->addWidget(vaultAutoCheck);

    vaultStatusLabel = new QLabel(QStringLiteral("No vault action this session."), vaultGroup);
    vaultStatusLabel->setObjectName("hint");
    vaultStatusLabel->setWordWrap(true);
    vaultLayout->addWidget(vaultStatusLabel);
    layout->addWidget(vaultGroup);

    auto* aboutGroup = new QGroupBox(QStringLiteral("Data location"), page);
    auto* aboutLayout = new QVBoxLayout(aboutGroup);
    dataRootLabel = new QLabel(QString::fromStdString(controller_.dataRoot().string()), aboutGroup);
    dataRootLabel->setObjectName("hint");
    dataRootLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    dataRootLabel->setWordWrap(true);
    aboutLayout->addWidget(dataRootLabel);
    layout->addWidget(aboutGroup);

    auto* row = new QHBoxLayout;
    row->addStretch();
    auto* restore = new QPushButton(QStringLiteral("Restore defaults"), page);
    connect(restore, &QPushButton::clicked, this, &NyxoApplication::onRestoreSettings);
    auto* apply = new QPushButton(QStringLiteral("Apply"), page);
    apply->setObjectName("primary");
    connect(apply, &QPushButton::clicked, this, &NyxoApplication::onApplySettings);
    row->addWidget(restore);
    row->addWidget(apply);
    layout->addLayout(row);
    layout->addStretch();

    tabs->addTab(scrollable(page), QStringLiteral("Settings"));

    // Seed from current controller values.
    const app::UserSettings settings = controller_.settings();
    ramCacheSpin->setValue(static_cast<int>(controller_.ramCacheBytes() / (1024ull * 1024ull)));
    concurrencySpin->setValue(static_cast<int>(controller_.uploadConcurrency()));
    autoMountCheck->setChecked(settings.autoMount);
    if (const int index = driveLetterCombo->findText(QString::fromStdString(settings.driveLetter));
        index >= 0) {
        driveLetterCombo->setCurrentIndex(index);
    }
}

// ---------------------------------------------------------------------------
// Refresh
// ---------------------------------------------------------------------------
void NyxoApplication::updateBadge(QLabel* label, const QString& text, bool ok) {
    // Monochrome by design: an "on" badge is solid black, everything else is a
    // soft grey pill. No colour coding, no accent hue. Re-polishing restyles
    // the widget, so only do it when the text or state actually changed; the
    // old code churned the style on every 1 s poll.
    if (label->text() == text && label->property("ok").toBool() == ok) return;
    label->setText(text);
    label->setProperty("ok", ok);
    label->style()->unpolish(label);
    label->style()->polish(label);
}

void NyxoApplication::refresh() {
    const StatusSnapshot s = controller_.snapshot();

    // Telegram badge. A ready network connection is not a signed-in account,
    // so the badge reports authorization first and connection second.
    const bool networkReady = s.telegramConnection ==
        static_cast<int>(telegram::ConnectionState::Ready);
    const bool signedIn = s.authState == static_cast<int>(telegram::AuthState::Ready);
    if (signedIn) {
        updateBadge(telegramBadge, QStringLiteral("Telegram \u00b7 Signed in"), true);
    } else if (networkReady) {
        updateBadge(telegramBadge, QStringLiteral("Telegram \u00b7 Not signed in"), false);
    } else {
        updateBadge(telegramBadge,
                    QStringLiteral("Telegram \u00b7 ") + connectionText(s.telegramConnection),
                    false);
    }
    // Drive badge.
    updateBadge(driveBadge,
                QStringLiteral("%1 · %2").arg(QString::fromStdString(s.driveLetter),
                                             s.driveMounted ? "Mounted" : "Unmounted"),
                s.driveMounted);

    // Account.
    if (signedIn) {
        accountLabel->setText(s.accountName.empty()
                                  ? QStringLiteral("Signed in to Telegram")
                                  : QString::fromStdString(s.accountName));
        connectButton->setVisible(false);
        disconnectButton->setVisible(true);
    } else {
        accountLabel->setText(QStringLiteral("Not signed in"));
        connectButton->setVisible(true);
        disconnectButton->setVisible(false);
    }

    // Problems, worded for a person.
    QStringList problems;
    if (!s.telegramError.empty()) {
        problems << QString::fromStdString(s.telegramError);
    }
    if (!s.winfspAvailable) {
        problems << QStringLiteral("The WinFsp filesystem driver is not installed, "
                                   "so a drive cannot be mounted yet.");
    }
    if (!s.engineError.empty()) {
        problems << QString::fromStdString(s.engineError);
    }
    problemLabel->setText(problems.join(QStringLiteral("\n")));

    // Metrics.
    syncedValue->setText(bytes(std::max(s.syncedBytes, s.metadataSyncedBytes)));
    pendingValue->setText(bytes(std::max(s.pendingBytes, s.metadataPendingBytes)));
    cacheValue->setText(bytes(s.cacheBytes));
    queueValue->setText(QString::number(s.queuedSegments));
    virtualCapacity->setText(QStringLiteral("1 PB virtual namespace · %1 active uploads")
                                 .arg(s.activeUploads));

    // Stored files. The controller caches the rows against the metadata
    // mutation version; only rebuild the cells when the contents really differ.
    const auto activity = controller_.recentActivity();
    std::string activitySig;
    for (const auto& r : activity) {
        activitySig += r.name;
        activitySig += '\x1f';
        activitySig += r.direction;
        activitySig += '\x1f';
        activitySig += r.state;
        activitySig += '\x1f';
        activitySig += std::to_string(r.bytes);
        activitySig += '\x1e';
    }
    if (activitySig != lastActivitySig_) {
        lastActivitySig_ = std::move(activitySig);
        activityTable->setRowCount(static_cast<int>(activity.size()));
        for (int i = 0; i < static_cast<int>(activity.size()); ++i) {
            const auto& r = activity[static_cast<std::size_t>(i)];
            activityTable->setItem(i, 0, new QTableWidgetItem(QString::fromStdString(r.name)));
            activityTable->setItem(i, 1, new QTableWidgetItem(QString::fromStdString(r.direction)));
            activityTable->setItem(i, 2, new QTableWidgetItem(QString::fromStdString(r.state)));
            activityTable->setItem(i, 3,
                new QTableWidgetItem(bytes(r.bytes)));
        }
    }

    // Transfers.
    const auto rows = controller_.transfers();
    std::string transfersSig;
    for (const auto& r : rows) {
        transfersSig += r.name;
        transfersSig += '\x1f';
        transfersSig += r.state;
        transfersSig += '\x1f';
        transfersSig += std::to_string(r.uploaded);
        transfersSig += '\x1f';
        transfersSig += std::to_string(r.size);
        transfersSig += '\x1e';
    }
    if (transfersSig != lastTransfersSig_) {
        lastTransfersSig_ = std::move(transfersSig);
        transfersTable->setRowCount(static_cast<int>(rows.size()));
        for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
            const auto& r = rows[static_cast<std::size_t>(i)];
            transfersTable->setItem(i, 0, new QTableWidgetItem(QString::fromStdString(r.name)));
            transfersTable->setItem(i, 1, new QTableWidgetItem(QString::fromStdString(r.state)));
            transfersTable->setItem(i, 2, new QTableWidgetItem(bytes(r.uploaded)));
            transfersTable->setItem(i, 3, new QTableWidgetItem(bytes(r.size)));
        }
    }
    transferSummary->setText(rows.empty()
        ? QStringLiteral("No transfers in progress")
        : QStringLiteral("%1 transfer(s) in progress").arg(rows.size()));
    cancelAllButton->setEnabled(!rows.empty());

    // Mounting needs a running storage engine and the WinFsp driver. It does
    // not need a live Telegram session: the volume serves the local metadata
    // and cache, and offline writes are queued. Requiring a sign-in here only
    // produced a disabled button with no explanation.
    const bool canMount = s.engineStarted && s.winfspAvailable;
    mountButton->setEnabled(canMount && !s.driveMounted);
    unmountButton->setEnabled(s.driveMounted);
    if (!s.winfspAvailable) {
        mountButton->setToolTip(
            QStringLiteral("The WinFsp filesystem driver is not installed, so a drive "
                           "cannot be mounted."));
    } else if (!s.engineStarted) {
        mountButton->setToolTip(
            s.engineError.empty()
                ? QStringLiteral("The storage engine is not running yet.")
                : QString::fromStdString(s.engineError));
    } else {
        mountButton->setToolTip(QString());
    }

    // Vault controls and optional automatic backup.
    const VaultStatus v = controller_.vaultStatus();
    vaultStateLabel->setText(v.passphraseSet
        ? QStringLiteral("Passphrase: set for this session (kept in memory only, not stored)")
        : QStringLiteral("Passphrase: not set"));
    const bool canTransfer = v.passphraseSet && v.accountId != 0 && !vaultBusy_;
    updateVaultControls(v.passphraseSet, canTransfer);
    if (!vaultBusy_) {
        vaultStatusLabel->setText(v.lastMessage.empty()
            ? QStringLiteral("No vault action this session.")
            : QString::fromStdString(v.lastMessage));
    }
    const bool autoBackup = vaultAutoCheck->isChecked();
    if (autoBackup && v.passphraseSet && v.accountId != 0 && !vaultBusy_) {
        if (s.metadataVersion != lastSeenMetadataVersion_) {
            lastSeenMetadataVersion_ = s.metadataVersion;
            metadataStableTicks_ = 0;
        } else if (metadataStableTicks_ < 1000) {
            ++metadataStableTicks_;
        }
        // Wait ~20 s of quiet after the last metadata change so a burst of
        // writes produces one snapshot instead of many uploads.
        if (s.metadataVersion > v.backedUpVersion &&
            s.metadataVersion != lastAutoBackupAttemptVersion_ &&
            metadataStableTicks_ >= 20) {
            lastAutoBackupAttemptVersion_ = s.metadataVersion;
            startVaultBackup(true);
        }
    } else {
        lastSeenMetadataVersion_ = s.metadataVersion;
        metadataStableTicks_ = 0;
    }
}

void NyxoApplication::updateVaultControls(bool passphraseSet, bool canTransfer) {
    if (vaultBackupButton) vaultBackupButton->setEnabled(canTransfer);
    if (vaultRestoreButton) vaultRestoreButton->setEnabled(canTransfer);
    if (vaultPassphraseClearButton) vaultPassphraseClearButton->setEnabled(passphraseSet && !vaultBusy_);
    if (vaultPassphraseSetButton) vaultPassphraseSetButton->setEnabled(!vaultBusy_);
    if (vaultPassphraseEdit) vaultPassphraseEdit->setEnabled(!vaultBusy_);
    if (vaultAutoCheck) vaultAutoCheck->setEnabled(passphraseSet && !vaultBusy_);
}

void NyxoApplication::applyVaultPassphraseField() {
    if (!vaultPassphraseEdit || vaultPassphraseEdit->text().isEmpty()) return;
    std::string error;
    if (!controller_.setVaultPassphrase(vaultPassphraseEdit->text().toStdString(), &error)) {
        QMessageBox::warning(this, QStringLiteral("Vault passphrase"),
                             QString::fromStdString(error));
        return;
    }
    vaultPassphraseEdit->clear();
}

void NyxoApplication::startVaultBackup(bool automatic) {
    if (vaultBusy_) return;
    if (vaultWorker_.joinable()) vaultWorker_.join();
    vaultBusy_ = true;
    updateVaultControls(true, false);
    vaultStatusLabel->setText(automatic
        ? QStringLiteral("Automatically backing up the encrypted index to Telegram...")
        : QStringLiteral("Backing up the encrypted index to Telegram..."));
    vaultWorker_ = std::thread([this, automatic] {
        std::string info;
        std::string error;
        const bool ok = controller_.backupVault(&info, &error);
        QMetaObject::invokeMethod(this, [this, ok, info, error, automatic] {
            vaultBusy_ = false;
            if (!ok && !automatic) {
                QMessageBox::warning(this, QStringLiteral("Vault backup"),
                                     QString::fromStdString(error));
            }
            refresh();
        }, Qt::QueuedConnection);
    });
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------
void NyxoApplication::onConnectTelegram() {
    NyxoAuthDialog dlg(controller_, this);
    dlg.exec();
    refresh();
}

void NyxoApplication::onDisconnectTelegram() {
    const auto answer = QMessageBox::question(
        this, QStringLiteral("Sign out"),
        QStringLiteral("Sign out of Telegram on this PC? Stored files stay in "
                       "your Telegram account."));
    if (answer != QMessageBox::Yes) return;
    std::string error;
    if (!controller_.logOutTelegram(&error)) {
        QMessageBox::warning(this, QStringLiteral("Sign out"),
                             QString::fromStdString(error));
    }
    refresh();
}

void NyxoApplication::onMountDrive() {
    const std::string letter = driveLetterCombo->currentText().toStdString();
    std::string error;
    if (!controller_.mountDrive(letter, &error)) {
        QMessageBox::information(this, QStringLiteral("Mount drive"),
                                 QString::fromStdString(error));
    }
    refresh();
}

void NyxoApplication::onUnmountDrive() {
    controller_.unmountDrive();
    refresh();
}

void NyxoApplication::onCancelAll() {
    std::string error;
    if (!controller_.cancelAllTransfers(&error)) {
        QMessageBox::warning(this, QStringLiteral("Cancel transfers"),
                             QString::fromStdString(error));
    }
    refresh();
}

void NyxoApplication::applySettingsToEngine() {
    controller_.setRamCacheBytes(
        static_cast<std::uint64_t>(ramCacheSpin->value()) * 1024ull * 1024ull);
    controller_.setUploadConcurrency(static_cast<std::size_t>(concurrencySpin->value()));
}

void NyxoApplication::onApplySettings() {
    applySettingsToEngine();

    // Persist the same values so they survive a restart (and are used by the
    // sign-in mount).
    app::UserSettings settings = controller_.settings();
    settings.ramCacheBytes =
        static_cast<std::uint64_t>(ramCacheSpin->value()) * 1024ull * 1024ull;
    settings.uploadConcurrency = static_cast<std::size_t>(concurrencySpin->value());
    settings.driveLetter = driveLetterCombo->currentText().toStdString();
    settings.autoMount = autoMountCheck->isChecked();
    std::string saveError;
    if (!controller_.saveSettings(settings, &saveError)) {
        QMessageBox::warning(this, QStringLiteral("Settings"), QString::fromStdString(saveError));
    }

    std::string error;
    if (!controller_.startEngine(&error)) {
        QMessageBox::warning(this, QStringLiteral("Settings"),
                             QStringLiteral("Saved. The engine will restart with "
                                            "these values on the next launch.\n\n")
                                 + QString::fromStdString(error));
    }
    refresh();
}

void NyxoApplication::onRestoreSettings() {
    ramCacheSpin->setValue(64);
    concurrencySpin->setValue(2);
    driveLetterCombo->setCurrentIndex(0);
    autoMountCheck->setChecked(false);
}

void NyxoApplication::onAutoStartToggled(bool enabled) {
    Q_UNUSED(enabled);
    // The two switches are one feature from the user's point of view: auto-mount
    // without the logon task can never happen, so keep them consistent.
    const bool wantAutoMount = autoMountCheck->isChecked();

    std::string error;
    if (!controller_.setStartWithWindows(wantAutoMount, &error)) {
        QMessageBox::warning(
            this, QStringLiteral("Startup"),
            QStringLiteral("Windows would not accept the sign-in entry.\n\n") +
                QString::fromStdString(error));
        autoMountCheck->setChecked(controller_.settings().autoMount);
        return;
    }

    app::UserSettings settings = controller_.settings();
    settings.autoMount = wantAutoMount;
    settings.ramCacheBytes =
        static_cast<std::uint64_t>(ramCacheSpin->value()) * 1024ull * 1024ull;
    settings.uploadConcurrency = static_cast<std::size_t>(concurrencySpin->value());
    settings.driveLetter = driveLetterCombo->currentText().toStdString();
    if (!controller_.saveSettings(settings, &error)) {
        QMessageBox::warning(this, QStringLiteral("Settings"),
                             QString::fromStdString(error));
    }
}

void NyxoApplication::onRetryFailed() {
    std::string error;
    const std::size_t requeued = controller_.retryFailedUploads(&error);
    if (requeued == 0) {
        QMessageBox::information(
            this, QStringLiteral("Failed uploads"),
            error.empty()
                ? QStringLiteral("Nothing to retry: no staged data is waiting to upload.")
                : QString::fromStdString(error));
    } else {
        QMessageBox::information(this, QStringLiteral("Failed uploads"),
                                 QStringLiteral("Re-queued %1 upload(s). The bytes were still "
                                                "staged locally, so nothing was lost.")
                                     .arg(requeued));
    }
    refresh();
}

// ---------------------------------------------------------------------------
// Encrypted vault actions
// ---------------------------------------------------------------------------
void NyxoApplication::onVaultPassphraseSet() {
    if (!vaultPassphraseEdit) return;
    const std::string passphrase = vaultPassphraseEdit->text().toStdString();
    std::string error;
    if (passphrase.size() < 8) {
        QMessageBox::information(this, QStringLiteral("Vault passphrase"),
                                 QStringLiteral("Use a vault passphrase with at least 8 characters. "
                                                "It protects the backup and is never stored."));
        return;
    }
    if (!controller_.setVaultPassphrase(passphrase, &error)) {
        QMessageBox::warning(this, QStringLiteral("Vault passphrase"),
                             QString::fromStdString(error));
        return;
    }
    vaultPassphraseEdit->clear();
    vaultStatusLabel->setText(
        QStringLiteral("Passphrase set for this session. Back up now, or enable automatic backup."));
    refresh();
}

void NyxoApplication::onVaultPassphraseClear() {
    controller_.clearVaultPassphrase();
    if (vaultPassphraseEdit) vaultPassphraseEdit->clear();
    vaultStatusLabel->setText(QStringLiteral("Vault passphrase forgotten."));
    refresh();
}

void NyxoApplication::onVaultBackupNow() {
    if (vaultBusy_) return;
    applyVaultPassphraseField();
    if (controller_.vaultStatus().passphraseSet) {
        lastAutoBackupAttemptVersion_ = 0;
        startVaultBackup(false);
    } else {
        refresh();
    }
}

void NyxoApplication::onVaultRestore() {
    if (vaultBusy_) return;
    applyVaultPassphraseField();
    if (!controller_.vaultStatus().passphraseSet) {
        refresh();
        return;
    }
    const auto answer = QMessageBox::question(
        this, QStringLiteral("Restore from Telegram"),
        QStringLiteral("Restore this account's encrypted file index from the latest Telegram "
                       "vault backup?\n\nExisting local files are kept; a file whose local "
                       "content differs from the backup is never overwritten."));
    if (answer != QMessageBox::Yes) return;
    vaultBusy_ = true;
    if (vaultWorker_.joinable()) vaultWorker_.join();
    updateVaultControls(true, false);
    vaultStatusLabel->setText(QStringLiteral("Downloading and opening the encrypted vault..."));
    vaultWorker_ = std::thread([this] {
        std::string info;
        std::string error;
        const bool ok = controller_.restoreVault(&info, &error);
        QMetaObject::invokeMethod(this, [this, ok, info, error] {
            vaultBusy_ = false;
            if (ok) {
                QMessageBox::information(this, QStringLiteral("Restore from Telegram"),
                                         QString::fromStdString(info));
            } else {
                QMessageBox::warning(this, QStringLiteral("Restore from Telegram"),
                                     QString::fromStdString(error));
            }
            lastSeenMetadataVersion_ = 0;
            metadataStableTicks_ = 0;
            refresh();
        }, Qt::QueuedConnection);
    });
}

// ---------------------------------------------------------------------------
// Layout audit
//
// The user reported text that was "not fully visible, covered by UI from up and
// down". Rather than trust a screenshot, measure it: for every visible widget,
// ask Qt how wide/tall its text actually wants to be and compare that to the
// space the layout granted. Then check sibling widgets for overlap. Both defects
// are reported by object name so the cause is obvious.
// ---------------------------------------------------------------------------
QStringList NyxoApplication::auditLayout() const {
    QStringList problems;

    auto* tabs = findChild<QTabWidget*>();
    if (tabs == nullptr) {
        problems << QStringLiteral("no tab widget found");
        return problems;
    }

    // Remember where the user was so the audit does not move their selection.
    const int originalIndex = tabs->currentIndex();

    for (int t = 0; t < tabs->count(); ++t) {
        const QString tabName = tabs->tabText(t);
        const QString prefix = QStringLiteral("[%1] ").arg(tabName);

        // Only audit the widgets of this tab, not the ones on other tabs. A tab
        // that has never been shown has never been laid out, so switch to it and
        // let Qt settle before measuring.
        tabs->setCurrentIndex(t);
        for (int settle = 0; settle < 4; ++settle) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        }
        QCoreApplication::sendPostedEvents();

        QWidget* page = tabs->widget(t);
        if (page == nullptr) continue;

        for (QWidget* w : page->findChildren<QWidget*>()) {
            if (w->isHidden() || !w->isVisibleTo(page)) continue;

            const QString name = w->objectName().isEmpty()
                ? QString::fromLatin1(w->metaObject()->className())
                : w->objectName();
            const QString label = prefix + name;

            // 1. Does the text fit in the widget's own box?
            if (auto* l = qobject_cast<QLabel*>(w); l != nullptr && !l->text().isEmpty() &&
                                                     !l->wordWrap()) {
                const int needed = l->fontMetrics().horizontalAdvance(l->text());
                if (needed > l->width() + 1) {
                    problems << QStringLiteral("%1: text needs %2px but label is %3px wide")
                                    .arg(label)
                                    .arg(needed)
                                    .arg(l->width());
                }
                const int neededH = l->fontMetrics().height();
                if (l->height() + 1 < neededH) {
                    problems << QStringLiteral("%1: text needs %2px but label is %3px tall")
                                    .arg(label)
                                    .arg(neededH)
                                    .arg(l->height());
                }
            }
            if (auto* b = qobject_cast<QAbstractButton*>(w); b != nullptr &&
                                                            !b->text().isEmpty()) {
                const int needed = b->fontMetrics().horizontalAdvance(b->text());
                if (needed > b->width()) {
                    problems << QStringLiteral("%1: button text needs %2px but is %3px wide")
                                    .arg(label)
                                    .arg(needed)
                                    .arg(b->width());
                }
            }
            if (auto* g = qobject_cast<QGroupBox*>(w); g != nullptr && !g->title().isEmpty()) {
                // The title is drawn inside the top margin of the frame, so the
                // margin must be tall enough for it and the left inset must be
                // wide enough to seed the caption.
                const int needed = g->fontMetrics().horizontalAdvance(g->title()) + 24;
                if (needed > g->width()) {
                    problems << QStringLiteral("%1: group title needs %2px but box is %3px wide")
                                    .arg(label)
                                    .arg(needed)
                                    .arg(g->width());
                }
            }

            // 2. Is the widget inside the area actually painted?
            //
            // A page inside a QScrollArea is deliberately taller than the
            // viewport, and Qt owns the viewport and scroll bars, so those are
            // skipped. What still matters is a widget sticking out of the
            // scrolled page horizontally, which is real clipping.
            QWidget* parent = w->parentWidget();
            const bool qtManaged = qobject_cast<QScrollBar*>(w) != nullptr ||
                (parent != nullptr && (QString::fromLatin1(parent->metaObject()->className())
                                           .startsWith(QStringLiteral("qt_scrollarea"))));
            if (parent != nullptr && !qtManaged &&
                qobject_cast<QScrollArea*>(parent) == nullptr) {
                const QRect outer = parent->rect();
                const QRect mine = w->geometry();
                if (mine.left() < outer.left() - 1 || mine.right() > outer.right() + 1) {
                    problems << QStringLiteral("%1: sticks out sideways (%2..%3 outside 0..%4)")
                                    .arg(label)
                                    .arg(mine.left())
                                    .arg(mine.right())
                                    .arg(outer.right());
                }
            }
        }

        // 3. Do sibling widgets overlap each other? Two controls sharing pixels
        // is exactly what makes one label cover another.
        QList<QWidget*> kids = page->findChildren<QWidget*>();
        for (int i = 0; i < kids.size(); ++i) {
            for (int j = i + 1; j < kids.size(); ++j) {
                QWidget* a = kids[i];
                QWidget* b = kids[j];
                if (a->parentWidget() != b->parentWidget()) continue;
                if (a->isHidden() || b->isHidden()) continue;
                const QRect ra = a->geometry();
                const QRect rb = b->geometry();
                if (ra.intersects(rb) && !ra.contains(rb) && !rb.contains(ra)) {
                    const QString an = a->objectName().isEmpty()
                        ? QString::fromLatin1(a->metaObject()->className())
                        : a->objectName();
                    const QString bn = b->objectName().isEmpty()
                        ? QString::fromLatin1(b->metaObject()->className())
                        : b->objectName();
                    problems << QStringLiteral("%1%2 overlaps %3 (%4,%5 %6x%7 vs %8,%9 %10x%11)")
                                    .arg(prefix, an, bn)
                                    .arg(ra.x())
                                    .arg(ra.y())
                                    .arg(ra.width())
                                    .arg(ra.height())
                                    .arg(rb.x())
                                    .arg(rb.y())
                                    .arg(rb.width())
                                    .arg(rb.height());
                }
            }
        }
    }

    tabs->setCurrentIndex(originalIndex);
    return problems;
}

}  // namespace nyxo

// Single-binary integration: nyxo.exe dispatches here (see src/app/main.cpp).
namespace nyxo::app {
int runGui(int argc, char** argv);
}

// The GUI is a Windows subsystem target (WinMain), so a plain main() is only
// kept for the standalone console build.
#ifndef NYXO_MONOLITH
int main(int argc, char** argv) { return nyxo::app::runGui(argc, argv); }
#endif

namespace nyxo::app {

int runGui(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);

    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("NYXO STORAGE"));
    app.setApplicationVersion(QString::fromStdString(
        std::string(nyxo::versionString())));
    app.setOrganizationName(QStringLiteral("NYXO"));

    // Before anything else: is this PC able to run the drive at all?
    //
    // A complete machine shows nothing here and continues straight into the
    // window. A machine missing the Visual C++ runtime or the WinFsp driver
    // gets one dialog that names what is absent and installs it, because the
    // alternative is a window whose Mount button fails forever with an error
    // the user cannot act on.
    //
    // Checked before controller.initialize() on purpose: initialization touches
    // TDLib and the key store, and reporting "cannot start" from those while
    // the real cause is a missing driver would send the user in the wrong
    // direction.
    // --prerequisite-preview renders the "missing" screen and exits, so the
    // screen a fresh PC sees can be reviewed on a machine that is complete.
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--prerequisite-preview") {
            const std::string shot = (i + 1 < argc) ? argv[i + 1] : std::string();
            return nyxo::app::runPrerequisiteGatePreview(shot) ? 0 : 1;
        }
    }

    if (!nyxo::app::runPrerequisiteGate()) {
        return 1;
    }

    nyxo::ApplicationController controller;
    std::string error;
    // A failed initialization used to be dropped on the floor, leaving a window
    // whose Mount button failed with an unexplained message. Say what happened
    // instead: a master key that cannot be opened, or a metadata store that
    // cannot be opened, is not something the user can guess.
    if (!controller.initialize(&error) && !error.empty()) {
        QMessageBox::critical(nullptr, QStringLiteral("NYXO STORAGE"),
                              QStringLiteral("The storage engine could not start.\n\n") +
                                  QString::fromStdString(error));
    }

    // Honour the saved "start with Windows / auto-mount" preference: opening the
    // app when the drive is not mounted yet should bring the drive up by itself,
    // the same way it appears without the app at sign-in. Failures are shown in
    // the status line rather than a modal, because a missing WinFsp driver is
    // already explained on the Dashboard.
    std::string mountError;
    if (!controller.driveMounted()) {
        controller.autoMountDrive(&mountError);
    }

    // Hiding the window (close button) must not end the process: the mount has
    // to survive the window, so the event loop keeps running with no visible
    // window until an explicit Quit from the tray.
    app.setQuitOnLastWindowClosed(false);

    nyxo::NyxoApplication window(controller);
    window.show();

    // Let the audit also run at the smallest size the window allows: that is
    // where text runs out of room first, and the default size would hide it.
    for (int i = 1, last = argc - 1; i <= last; ++i) {
        if (std::string_view(argv[i]) == "--layout-check-min") {
            window.resize(window.minimumSize());
        }
    }

    // `nyxo layout-check`: render every tab, measure it, print what does not
    // fit, and exit. This turns "text is cut off" into a failing check instead
    // of something the user has to notice.
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--layout-check") {
            // Geometry is not final immediately after show(): process the
            // pending layout events first, otherwise every measurement is taken
            // against the placeholder sizes Qt assigned before the first paint
            // and the report is meaningless.
            for (int settle = 0; settle < 8; ++settle) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            }
            QCoreApplication::sendPostedEvents();
            std::printf("window: %dx%d (minimum %dx%d)\n", window.width(), window.height(),
                        window.minimumWidth(), window.minimumHeight());
            const QStringList problems = window.auditLayout();
            if (problems.isEmpty()) {
                std::printf("LAYOUT OK: every label, button and group title fits its box\n");
            } else {
                std::printf("LAYOUT PROBLEMS (%d):\n", static_cast<int>(problems.size()));
                for (const QString& p : problems) {
                    std::printf("  %s\n", p.toUtf8().constData());
                }
            }
            controller.shutdown();
            return problems.isEmpty() ? 0 : 1;
        }
    }

    const int rc = app.exec();
    controller.shutdown();
    return rc;
}

}  // namespace nyxo::app
