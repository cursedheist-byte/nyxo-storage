#pragma once

// NyxoApplication — the NYXO STORAGE desktop application window.
//
// One window with three pages (Dashboard, Transfers, Settings), all fed from
// ApplicationController. There is no second process, no fake data, and no
// terminal interaction: every number shown is a real engine/metadata value.

#include <QMainWindow>
#include <QStringList>
#include <QTimer>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

class QLabel;
class QPushButton;
class QTabWidget;
class QTableWidget;
class QSpinBox;
class QComboBox;
class QProgressBar;
class QCheckBox;
class QLineEdit;
class QSystemTrayIcon;
class QMenu;

namespace nyxo {

class ApplicationController;

class NyxoApplication : public QMainWindow {
    Q_OBJECT

public:
    // controller must outlive this window.
    explicit NyxoApplication(ApplicationController& controller, QWidget* parent = nullptr);
    ~NyxoApplication() override;

protected:
    void closeEvent(QCloseEvent* event) override;

private slots:
    void refresh();
    void onConnectTelegram();
    void onDisconnectTelegram();
    void onMountDrive();
    void onUnmountDrive();
    void onCancelAll();
    void onApplySettings();
    void onRestoreSettings();
    void onAutoStartToggled(bool enabled);
    void onRetryFailed();
    void onTrayActivated(int reason);
    void onQuitRequested();
    void onVaultPassphraseSet();
    void onVaultPassphraseClear();
    void onVaultBackupNow();
    void onVaultRestore();

private:
    void buildDashboardPage(QTabWidget* tabs);
    void buildTransfersPage(QTabWidget* tabs);
    void buildSettingsPage(QTabWidget* tabs);
    void applySettingsToEngine();
    void updateBadge(QLabel* label, const QString& text, bool ok);
    void applyVaultPassphraseField();
    void startVaultBackup(bool automatic);
    void updateVaultControls(bool passphraseSet, bool canTransfer);

public:
    // Walks every tab and reports widgets whose text does not fit in the space
    // they were given, plus widgets that overlap each other. Used by the
    // --layout-check command so text clipping is caught by a machine instead of
    // by the user finding a label cut in half.
    QStringList auditLayout() const;

private:

    ApplicationController& controller_;

    // ---- dashboard ----
    QLabel* telegramBadge = nullptr;
    QLabel* driveBadge = nullptr;
    QLabel* accountLabel = nullptr;
    QLabel* problemLabel = nullptr;
    QLabel* syncedValue = nullptr;
    QLabel* pendingValue = nullptr;
    QLabel* cacheValue = nullptr;
    QLabel* queueValue = nullptr;
    QLabel* virtualCapacity = nullptr;
    QTableWidget* activityTable = nullptr;
    QPushButton* connectButton = nullptr;
    QPushButton* disconnectButton = nullptr;
    QPushButton* mountButton = nullptr;
    QPushButton* unmountButton = nullptr;

    // ---- transfers ----
    QTableWidget* transfersTable = nullptr;
    QLabel* transferSummary = nullptr;
    QPushButton* cancelAllButton = nullptr;

    // ---- settings ----
    QSpinBox* ramCacheSpin = nullptr;
    QSpinBox* concurrencySpin = nullptr;
    QComboBox* driveLetterCombo = nullptr;
    QCheckBox* autoMountCheck = nullptr;
    QLabel* dataRootLabel = nullptr;
    QLabel* failedLabel = nullptr;

    // ---- vault (Settings) ----
    QLineEdit* vaultPassphraseEdit = nullptr;
    QLabel* vaultStateLabel = nullptr;
    QLabel* vaultStatusLabel = nullptr;
    QPushButton* vaultPassphraseSetButton = nullptr;
    QPushButton* vaultPassphraseClearButton = nullptr;
    QPushButton* vaultBackupButton = nullptr;
    QPushButton* vaultRestoreButton = nullptr;
    QCheckBox* vaultAutoCheck = nullptr;
    std::thread vaultWorker_;
    bool vaultBusy_ = false;
    std::uint64_t lastSeenMetadataVersion_ = 0;
    std::uint64_t lastAutoBackupAttemptVersion_ = 0;
    int metadataStableTicks_ = 0;

    // Signatures of the last rows drawn in the two tables, so the 1 s poll
    // does not destroy and recreate identical cells.
    std::string lastActivitySig_;
    std::string lastTransfersSig_;

    QTimer pollTimer_;
    // Closing the window hides it and keeps the drive mounted; this tray icon is
    // the way back to the window and the only way to really quit (and unmount).
    QSystemTrayIcon* trayIcon_ = nullptr;
    QMenu* trayMenu_ = nullptr;
    bool quitting_ = false;
};

}  // namespace nyxo
