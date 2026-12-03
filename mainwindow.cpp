#include "mainwindow.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QLabel>
#include <QPushButton>
#include <QComboBox>
#include <QCheckBox>
#include <QTextEdit>
#include <QGroupBox>
#include <QProgressBar>
#include <QLineEdit>
#include <QTabWidget>
#include <QFileDialog>
#include <QMessageBox>
#include <QFontDatabase>
#include <QScrollBar>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStatusBar>
#include <QSpinBox>
#include <QTimer>
#include <QTextCursor>
#include <QTextCharFormat>
#include <QColor>
#include <QStandardPaths>
#include <QCryptographicHash>

namespace {

// Espressif boards show up behind one of these USB-serial bridges (or the
// native USB-JTAG/serial peripheral). Anything else (Bluetooth, modems, ...)
// is ignored by auto-detection so it never triggers esptool.
bool isLikelyEspPort(const SimplePortInfo &port)
{
    if (port.hasVendorIdentifier) {
        switch (port.vendorIdentifier) {
        case 0x10C4: // Silicon Labs CP210x
        case 0x1A86: // WCH CH340/CH341/CH343
        case 0x0403: // FTDI
        case 0x067B: // Prolific PL2303
        case 0x303A: // Espressif native USB
            return true;
        default:
            break;
        }
    }
    const QString d = port.description.toLower();
    return d.contains("cp210") || d.contains("ch340") || d.contains("ch341") ||
           d.contains("ch343") || d.contains("ftdi") || d.contains("espressif") ||
           d.contains("jtag/serial");
}

// esptool prints one progress line per percentage step; collapse runs of them
// so each read chunk adds one log line instead of dozens.
QString collapseProgressLines(const QString &text)
{
    const QStringList lines = text.split('\n', Qt::SkipEmptyParts);
    QStringList out;
    bool prevProgress = false;
    for (const QString &line : lines) {
        const bool progress = line.startsWith("Writing at") && line.contains('%');
        if (progress && prevProgress) {
            out.last() = line;
        } else {
            out << line;
        }
        prevProgress = progress;
    }
    return out.join('\n');
}

} // namespace

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , isFlashing(false)
    , isSettingLoaded(false)
    , isEncryptionConfigured(false)
    , encryptionSetupInProgress(false)
    , isCheckingEncryption(false)
    , isFirstEncryptionCheck(true)
    , isEncryptionDetectionParsed(false)
    , chipInfoReceived(false)
    , flashSizeReceived(false)
    , commandQueueRunning(false)
    , keyBurnSkipped(false)
    , isBurningFuses(false)
    , dependenciesChecked(false)
    , isFlashMode(false)
    , flashingEncryptedImages(false)
    , handlingKeyBurned(false)
    , pendingEncryptionSuccessDialog(false)
    , fuseBurnIndex(0)
    , flashRetryCount(0)
    , encryptionStepIndex(0)
    , commandQueueIndex(0)
    , esptoolProcess(nullptr)
    , serialMonitor(nullptr)
    , settings(new QSettings("ESP32Tools", "Flasher", this))
    , encryptionCheckTimer(nullptr)
{
    setupUI();
    createConnections();
    setupAutoSave();
    loadSettings();

    encryptionCheckTimer = new QTimer(this);
    encryptionCheckTimer->setSingleShot(true);
    connect(encryptionCheckTimer, &QTimer::timeout, this, &MainWindow::checkEncryptionStatus);

    serialMonitor = new SerialMonitor(this);
    connect(serialMonitor, &SerialMonitor::portDetected,
            this, &MainWindow::onPortDetected);
    connect(serialMonitor, &SerialMonitor::portRemoved,
            this, &MainWindow::onPortRemoved);
    serialMonitor->start();

    updateStatus("Ready");
    appendLog("Application started. Waiting for ESP32...", "gray");
    updateFlashButton();

    // Clean up any temp leftovers from a previous crash
    QTimer::singleShot(0, this, [this]() {
        cleanupTempDirectory();
    });

    QTimer::singleShot(1000, this, &MainWindow::checkAndInstallDependencies);
}

MainWindow::~MainWindow()
{
    saveSettings();
    cleanupEncryptedFile();
    cleanupTempDirectory();

    if (encryptionCheckTimer) {
        encryptionCheckTimer->stop();
        delete encryptionCheckTimer;
        encryptionCheckTimer = nullptr;
    }

    if (serialMonitor) {
        serialMonitor->stop();
        serialMonitor->wait();
        delete serialMonitor;
        serialMonitor = nullptr;
    }

    if (esptoolProcess) {
        esptoolProcess->disconnect();
        if (esptoolProcess->state() == QProcess::Running) {
            esptoolProcess->terminate();
            esptoolProcess->waitForFinished(2000);
        }
        delete esptoolProcess;
        esptoolProcess = nullptr;
    }
}


void MainWindow::setupUI()
{
    setWindowTitle("ESP32 Flasher & Encryption Manager");
    setMinimumSize(920, 750);
    resize(950, 780);

    QWidget *centralWidget = new QWidget(this);
    setCentralWidget(centralWidget);

    QVBoxLayout *mainLayout = new QVBoxLayout(centralWidget);
    mainLayout->setSpacing(4);
    mainLayout->setContentsMargins(8, 8, 8, 8);

    mainTabs = new QTabWidget(this);
    mainLayout->addWidget(mainTabs);

    // ==================== Flash Tab ====================
    flashTab = new QWidget();
    mainTabs->addTab(flashTab, "Flash Firmware");

    QVBoxLayout *flashLayout = new QVBoxLayout(flashTab);
    flashLayout->setSpacing(4);
    flashLayout->setContentsMargins(6, 6, 6, 6);

    // ========== Port Selection with Refresh Button ==========
    QHBoxLayout *portLayout = new QHBoxLayout();
    portLayout->setSpacing(5);

    QLabel *portLabel = new QLabel("Port:");
    portLabel->setFixedWidth(35);
    portLayout->addWidget(portLabel);

    portComboBox = new QComboBox();
    portComboBox->setMinimumWidth(150);
    portLayout->addWidget(portComboBox);

    statusLabel = new QLabel("Ready");
    statusBar()->addWidget(statusLabel);

    QPushButton *checkDepsBtn = new QPushButton("🔍 Check Dependencies");
    checkDepsBtn->setFixedWidth(150);
    checkDepsBtn->setStyleSheet("QPushButton { background-color: #17a2b8; font-weight: bold; font-size: 10px; padding: 2px 8px; }");
    connect(checkDepsBtn, &QPushButton::clicked, this, &MainWindow::checkAndInstallDependencies);
    statusBar()->addPermanentWidget(checkDepsBtn);

    QPushButton *refreshBtn = new QPushButton("🔄 Refresh");
    refreshBtn->setFixedWidth(90);
    refreshBtn->setToolTip("Refresh port list and chip information");
    refreshBtn->setStyleSheet("QPushButton { background-color: #28a745; font-weight: bold; }");
    connect(refreshBtn, &QPushButton::clicked, this, &MainWindow::onRefreshPorts);
    portLayout->addWidget(refreshBtn);

    portLayout->addStretch();
    flashLayout->addLayout(portLayout);

    portStatusLabel = new QLabel("🔴 No ESP32 detected");
    portStatusLabel->setStyleSheet("font-weight: bold;");
    flashLayout->addWidget(portStatusLabel);

    // ========== Chip Info ==========
    chipInfoGroup = new QGroupBox("ESP32 Info");
    chipInfoGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 6px; padding-top: 8px; }");
    QGridLayout *chipInfoLayout = new QGridLayout(chipInfoGroup);
    chipInfoLayout->setSpacing(2);
    chipInfoLayout->setContentsMargins(6, 8, 6, 4);

    chipModelLabel = new QLabel("Model: --");
    chipRevisionLabel = new QLabel("Rev: --");
    chipCoresLabel = new QLabel("Cores: --");
    chipFeaturesLabel = new QLabel("Features: --");
    chipMacLabel = new QLabel("MAC: --");
    flashSizeLabel = new QLabel("Flash: --");
    encryptionStatusLabel = new QLabel("🔓 Encryption: Checking...");
    encryptionStatusLabel->setStyleSheet("color: #ffd43b; font-weight: bold;");

    chipInfoLayout->addWidget(chipModelLabel, 0, 0);
    chipInfoLayout->addWidget(chipRevisionLabel, 0, 1);
    chipInfoLayout->addWidget(chipCoresLabel, 0, 2);
    chipInfoLayout->addWidget(chipFeaturesLabel, 1, 0, 1, 2);
    chipInfoLayout->addWidget(chipMacLabel, 1, 2);
    chipInfoLayout->addWidget(flashSizeLabel, 2, 0);
    chipInfoLayout->addWidget(encryptionStatusLabel, 2, 1, 1, 2);

    flashLayout->addWidget(chipInfoGroup);

    // ========== Key Management ==========
    QGroupBox *keyGroup = new QGroupBox("Encryption Key");
    keyGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 6px; padding-top: 8px; }");
    QHBoxLayout *keyLayout = new QHBoxLayout(keyGroup);
    keyLayout->setSpacing(4);
    keyLayout->setContentsMargins(6, 8, 6, 4);

    generateKeyBtn = new QPushButton("Generate Key");
    generateKeyBtn->setFixedWidth(100);
    selectKeyBtn = new QPushButton("Select Key");
    selectKeyBtn->setFixedWidth(90);
    keyFileEdit = new QLineEdit();
    keyFileEdit->setReadOnly(true);
    keyFileEdit->setPlaceholderText("No key selected");
    keyFileEdit->setMaximumHeight(24);

    keyLayout->addWidget(generateKeyBtn);
    keyLayout->addWidget(selectKeyBtn);
    keyLayout->addWidget(keyFileEdit);

    flashLayout->addWidget(keyGroup);

    // ========== Flash Files Group ==========
    QGroupBox *filesGroup = new QGroupBox("Flash Files");
    filesGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 6px; padding-top: 8px; }");
    QGridLayout *filesLayout = new QGridLayout(filesGroup);
    filesLayout->setSpacing(3);
    filesLayout->setContentsMargins(6, 8, 6, 4);

    selectBootloaderBtn = new QPushButton("Bootloader");
    selectBootloaderBtn->setFixedWidth(90);
    bootloaderFileEdit = new QLineEdit();
    bootloaderFileEdit->setReadOnly(true);
    bootloaderFileEdit->setPlaceholderText("No bootloader");
    bootloaderFileEdit->setMaximumHeight(24);
    bootloaderOffsetSpin = new QSpinBox();
    bootloaderOffsetSpin->setRange(0, 0xFFFFFF);
    bootloaderOffsetSpin->setValue(0x1000);
    bootloaderOffsetSpin->setPrefix("0x");
    bootloaderOffsetSpin->setDisplayIntegerBase(16);
    bootloaderOffsetSpin->setMinimumWidth(100);
    bootloaderOffsetSpin->setMaximumWidth(120);
    bootloaderOffsetSpin->setMaximumHeight(24);

    filesLayout->addWidget(selectBootloaderBtn, 0, 0);
    filesLayout->addWidget(bootloaderFileEdit, 0, 1);
    filesLayout->addWidget(new QLabel("Offset:"), 0, 2);
    filesLayout->addWidget(bootloaderOffsetSpin, 0, 3);

    selectPartitionBtn = new QPushButton("Partition");
    selectPartitionBtn->setFixedWidth(90);
    partitionFileEdit = new QLineEdit();
    partitionFileEdit->setReadOnly(true);
    partitionFileEdit->setPlaceholderText("No partition");
    partitionFileEdit->setMaximumHeight(24);
    partitionOffsetSpin = new QSpinBox();
    partitionOffsetSpin->setRange(0, 0xFFFFFF);
    partitionOffsetSpin->setValue(0x8000);
    partitionOffsetSpin->setPrefix("0x");
    partitionOffsetSpin->setDisplayIntegerBase(16);
    partitionOffsetSpin->setMinimumWidth(100);
    partitionOffsetSpin->setMaximumWidth(120);
    partitionOffsetSpin->setMaximumHeight(24);

    filesLayout->addWidget(selectPartitionBtn, 1, 0);
    filesLayout->addWidget(partitionFileEdit, 1, 1);
    filesLayout->addWidget(new QLabel("Offset:"), 1, 2);
    filesLayout->addWidget(partitionOffsetSpin, 1, 3);

    selectFirmwareBtn = new QPushButton("Firmware");
    selectFirmwareBtn->setFixedWidth(90);
    firmwareFileEdit = new QLineEdit();
    firmwareFileEdit->setReadOnly(true);
    firmwareFileEdit->setPlaceholderText("No firmware");
    firmwareFileEdit->setMaximumHeight(24);
    firmwareOffsetSpin = new QSpinBox();
    firmwareOffsetSpin->setRange(0, 0xFFFFFF);
    firmwareOffsetSpin->setValue(0x10000);
    firmwareOffsetSpin->setPrefix("0x");
    firmwareOffsetSpin->setDisplayIntegerBase(16);
    firmwareOffsetSpin->setMinimumWidth(100);
    firmwareOffsetSpin->setMaximumWidth(120);
    firmwareOffsetSpin->setMaximumHeight(24);

    filesLayout->addWidget(selectFirmwareBtn, 2, 0);
    filesLayout->addWidget(firmwareFileEdit, 2, 1);
    filesLayout->addWidget(new QLabel("Offset:"), 2, 2);
    filesLayout->addWidget(firmwareOffsetSpin, 2, 3);

    flashLayout->addWidget(filesGroup);

    // ========== Baud Rate & Options ==========
    QHBoxLayout *settingsLayout = new QHBoxLayout();
    settingsLayout->setSpacing(8);

    QGroupBox *baudGroup = new QGroupBox("Baud Rate");
    baudGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 4px; padding-top: 6px; border: 1px solid #cccccc; border-radius: 4px; }");
    QHBoxLayout *baudLayout = new QHBoxLayout(baudGroup);
    baudLayout->setSpacing(3);
    baudLayout->setContentsMargins(4, 6, 4, 4);
    baudRateComboBox = new QComboBox();
    baudRateComboBox->setMinimumWidth(100);
    baudRateComboBox->setMaximumHeight(24);
    populateBaudRates();
    baudLayout->addWidget(baudRateComboBox);
    settingsLayout->addWidget(baudGroup);

    QGroupBox *optionsGroup = new QGroupBox("Options");
    optionsGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 4px; padding-top: 6px; border: 1px solid #cccccc; border-radius: 4px; }");
    QHBoxLayout *optionsLayout = new QHBoxLayout(optionsGroup);
    optionsLayout->setSpacing(8);
    optionsLayout->setContentsMargins(6, 6, 6, 4);

    encryptFlashCheckBox = new QCheckBox("Encrypt Firmware");
    encryptFlashCheckBox->setToolTip("Encrypt the firmware before flashing");

    compressCheckBox = new QCheckBox("Compress");
    compressCheckBox->setToolTip("Compress data during flashing");
    compressCheckBox->setChecked(true);

    batchSkipDialogsCheckBox = new QCheckBox("Skip setup dialogs in batch");
    batchSkipDialogsCheckBox->setToolTip(
        "Batch runs only: answer 'Yes' to the encryption setup, key-already-burned\n"
        "and setup-complete dialogs automatically. Setup still burns eFuses\n"
        "(IRREVERSIBLE) on every board that is not configured yet.\n"
        "Error dialogs still appear.");

    batchModeCheckBox = new QCheckBox("Batch mode");
    batchModeCheckBox->setToolTip(
        "Auto-program every newly detected ESP32 with the current settings.\n"
        "Each board is programmed once (by MAC address). Boards that need a\n"
        "confirmation (first-time encryption setup, security fuses) are never\n"
        "started automatically.");

    batchCounterLabel = new QLabel("Batch: 0 passed, 0 failed");
    batchResetBtn = new QPushButton("Reset batch");
    batchResetBtn->setToolTip("Clear pass/fail counts and the list of boards already programmed");
    batchResetBtn->setMaximumHeight(22);

    // The programmer's USB-serial port is always present, so a board is only
    // detected by talking to the chip. While batch mode is armed we poll it.
    batchPollTimer = new QTimer(this);
    batchPollTimer->setInterval(3000);
    connect(batchPollTimer, &QTimer::timeout, this, &MainWindow::probeBatchBoard);

    // Same idea outside batch mode: until a chip answers, keep probing the
    // selected port so a board plugged into the always-present adapter is found.
    chipPollTimer = new QTimer(this);
    chipPollTimer->setInterval(3000);
    connect(chipPollTimer, &QTimer::timeout, this, &MainWindow::pollForChip);

    optionsLayout->addWidget(encryptFlashCheckBox);
    optionsLayout->addWidget(compressCheckBox);
    optionsLayout->addWidget(batchModeCheckBox);
    optionsLayout->addWidget(batchSkipDialogsCheckBox);
    optionsLayout->addWidget(batchCounterLabel);
    optionsLayout->addWidget(batchResetBtn);
    optionsLayout->addStretch();

    settingsLayout->addWidget(optionsGroup);
    flashLayout->addLayout(settingsLayout);

    // ========== Action Buttons ==========
    QHBoxLayout *buttonLayout = new QHBoxLayout();
    buttonLayout->setSpacing(6);

    flashBtn = new QPushButton("🔥 Flash Firmware");
    flashBtn->setStyleSheet("QPushButton { font-weight: bold; font-size: 13px; }");
    flashBtn->setMinimumHeight(34);

    eraseFlashBtn = new QPushButton("🗑️ Erase Flash");
    eraseFlashBtn->setStyleSheet("QPushButton { background-color: #dc3545; font-weight: bold; }");
    eraseFlashBtn->setMinimumHeight(34);
    eraseFlashBtn->setEnabled(false);

    clearAllBtn = new QPushButton("📂 Clear All");
    clearAllBtn->setStyleSheet("QPushButton { font-weight: bold; }");
    clearAllBtn->setMinimumHeight(34);
    connect(clearAllBtn, &QPushButton::clicked, this, &MainWindow::onClearAll);

    buttonLayout->addWidget(flashBtn);
    buttonLayout->addWidget(eraseFlashBtn);
    buttonLayout->addWidget(clearAllBtn);
    flashLayout->addLayout(buttonLayout);

    // ========== Progress ==========
    progressBar = new QProgressBar();
    progressBar->setVisible(false);
    progressBar->setMaximumHeight(18);
    flashLayout->addWidget(progressBar);

    // ========== Log Output ==========
    QGroupBox *logGroup = new QGroupBox("Log Output");
    logGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 4px; padding-top: 6px; }");
    QVBoxLayout *logLayout = new QVBoxLayout(logGroup);
    logLayout->setSpacing(2);
    logLayout->setContentsMargins(4, 6, 4, 4);

    QHBoxLayout *logToolbar = new QHBoxLayout();
    logToolbar->setSpacing(4);

    QLabel *logLabel = new QLabel("Console Output");
    logLabel->setStyleSheet("font-weight: bold;");
    logToolbar->addWidget(logLabel);
    logToolbar->addStretch();

    QPushButton *clearLogBtn = new QPushButton("🗑️ Clear");
    clearLogBtn->setFixedWidth(70);
    clearLogBtn->setMinimumHeight(24);
    clearLogBtn->setStyleSheet("QPushButton { background-color: #6c757d; font-weight: bold; font-size: 10px; }");
    connect(clearLogBtn, &QPushButton::clicked, [this]() {
        logTextEdit->clear();
        appendLog("Console cleared", "gray");
    });
    logToolbar->addWidget(clearLogBtn);

    logLayout->addLayout(logToolbar);

    logTextEdit = new QTextEdit();
    logTextEdit->setReadOnly(true);
    logTextEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    logTextEdit->setStyleSheet("QTextEdit { background-color: #1e1e1e; color: #d4d4d4; }");
    logTextEdit->setMaximumHeight(180);
    // Bound the log so long batch sessions don't slow down the widget.
    logTextEdit->document()->setMaximumBlockCount(5000);
    logLayout->addWidget(logTextEdit);

    flashLayout->addWidget(logGroup);

    // ==================== Fuse Tab ====================
    fuseTab = new QWidget();
    mainTabs->addTab(fuseTab, "Security Fuses");

    QVBoxLayout *fuseLayout = new QVBoxLayout(fuseTab);
    fuseLayout->setSpacing(6);
    fuseLayout->setContentsMargins(10, 10, 10, 10);

    QGroupBox *statusGroup = new QGroupBox("Fuse Status");
    statusGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 8px; padding-top: 10px; }");
    QGridLayout *statusLayout = new QGridLayout(statusGroup);
    statusLayout->setSpacing(4);
    statusLayout->setContentsMargins(10, 12, 10, 8);

    int row = 0;
    statusLayout->addWidget(new QLabel("UART Download:"), row, 0);
    uartFuseStatus = new QLabel("Unknown");
    uartFuseStatus->setStyleSheet("font-weight: bold;");
    statusLayout->addWidget(uartFuseStatus, row, 1);
    row++;

    statusLayout->addWidget(new QLabel("JTAG:"), row, 0);
    jtagFuseStatus = new QLabel("Unknown");
    jtagFuseStatus->setStyleSheet("font-weight: bold;");
    statusLayout->addWidget(jtagFuseStatus, row, 1);
    row++;

    statusLayout->addWidget(new QLabel("DL Encrypt:"), row, 0);
    dlEncryptStatus = new QLabel("Unknown");
    dlEncryptStatus->setStyleSheet("font-weight: bold;");
    statusLayout->addWidget(dlEncryptStatus, row, 1);
    row++;

    statusLayout->addWidget(new QLabel("DL Decrypt:"), row, 0);
    dlDecryptStatus = new QLabel("Unknown");
    dlDecryptStatus->setStyleSheet("font-weight: bold;");
    statusLayout->addWidget(dlDecryptStatus, row, 1);
    row++;

    statusLayout->addWidget(new QLabel("Cache:"), row, 0);
    cacheStatus = new QLabel("Unknown");
    cacheStatus->setStyleSheet("font-weight: bold;");
    statusLayout->addWidget(cacheStatus, row, 1);
    row++;

    statusLayout->addWidget(new QLabel("Console Debug:"), row, 0);
    consoleDebugStatus = new QLabel("Unknown");
    consoleDebugStatus->setStyleSheet("font-weight: bold;");
    statusLayout->addWidget(consoleDebugStatus, row, 1);
    row++;

    statusLayout->addWidget(new QLabel("FLASH_CRYPT_CNT:"), row, 0);
    flashCryptCntStatus = new QLabel("Unknown");
    flashCryptCntStatus->setStyleSheet("font-weight: bold;");
    statusLayout->addWidget(flashCryptCntStatus, row, 1);
    row++;

    statusLayout->addWidget(new QLabel("FLASH_CRYPT_CONFIG:"), row, 0);
    flashCryptConfigStatus = new QLabel("Unknown");
    flashCryptConfigStatus->setStyleSheet("font-weight: bold;");
    statusLayout->addWidget(flashCryptConfigStatus, row, 1);
    row++;

    QHBoxLayout *statusBtnLayout = new QHBoxLayout();
    readFuseStatusBtn = new QPushButton("🔍 Read Fuse Status");
    readFuseStatusBtn->setMinimumHeight(30);
    connect(readFuseStatusBtn, &QPushButton::clicked, this, &MainWindow::onReadFuseStatus);
    statusBtnLayout->addWidget(readFuseStatusBtn);
    statusBtnLayout->addStretch();
    statusLayout->addLayout(statusBtnLayout, row, 0, 1, 2);

    fuseLayout->addWidget(statusGroup);

    fuseOptionsGroup = new QGroupBox("Burn Security Fuses (IRREVERSIBLE!)");
    fuseOptionsGroup->setStyleSheet("QGroupBox { font-weight: bold; color: #dc3545; margin-top: 8px; padding-top: 10px; }");
    QVBoxLayout *fuseOptionsLayout = new QVBoxLayout(fuseOptionsGroup);
    fuseOptionsLayout->setSpacing(4);
    fuseOptionsLayout->setContentsMargins(10, 12, 10, 8);

    QLabel *warningLabel = new QLabel("⚠️ WARNING: Burning any fuse is PERMANENT and CANNOT be undone!");
    warningLabel->setStyleSheet("color: #dc3545; font-weight: bold;");
    fuseOptionsLayout->addWidget(warningLabel);

    QGridLayout *fuseChecksLayout = new QGridLayout();
    fuseChecksLayout->setSpacing(4);
    fuseChecksLayout->setContentsMargins(0, 4, 0, 4);

    int frow = 0;
    uartDownloadDisCheckBox = new QCheckBox("Disable UART Download Mode");
    uartDownloadDisCheckBox->setToolTip("Disables UART download mode. ESP32 will not accept new firmware via serial.");
    fuseChecksLayout->addWidget(uartDownloadDisCheckBox, frow, 0);
    frow++;

    jtagDisableCheckBox = new QCheckBox("Disable JTAG");
    jtagDisableCheckBox->setToolTip("Disables JTAG debugging interface.");
    fuseChecksLayout->addWidget(jtagDisableCheckBox, frow, 0);
    frow++;

    disableDlEncryptCheckBox = new QCheckBox("Disable UART Flash Encryption");
    disableDlEncryptCheckBox->setToolTip("Disables flash encryption in UART bootloader.");
    fuseChecksLayout->addWidget(disableDlEncryptCheckBox, frow, 0);
    frow++;

    disableDlDecryptCheckBox = new QCheckBox("Disable UART Flash Decryption");
    disableDlDecryptCheckBox->setToolTip("Disables flash decryption in UART bootloader.");
    fuseChecksLayout->addWidget(disableDlDecryptCheckBox, frow, 0);
    frow++;

    disableCacheCheckBox = new QCheckBox("Disable Cache");
    disableCacheCheckBox->setToolTip("Disables cache memory.");
    fuseChecksLayout->addWidget(disableCacheCheckBox, frow, 0);
    frow++;

    consoleDebugDisableCheckBox = new QCheckBox("Disable Console Debug");
    consoleDebugDisableCheckBox->setToolTip("Disables ROM BASIC interpreter fallback.");
    fuseChecksLayout->addWidget(consoleDebugDisableCheckBox, frow, 0);
    frow++;

    fuseOptionsLayout->addLayout(fuseChecksLayout);

    QHBoxLayout *fuseBtnLayout = new QHBoxLayout();
    burnSecurityFusesBtn = new QPushButton("🔥 Burn Selected Fuses");
    burnSecurityFusesBtn->setStyleSheet("QPushButton { background-color: #dc3545; font-weight: bold; }");
    burnSecurityFusesBtn->setMinimumHeight(35);
    connect(burnSecurityFusesBtn, &QPushButton::clicked, this, &MainWindow::onBurnSecurityFuses);

    QPushButton *clearFuseChecksBtn = new QPushButton("Clear All");
    clearFuseChecksBtn->setStyleSheet("QPushButton { background-color: #6c757d; }");
    clearFuseChecksBtn->setMinimumHeight(35);
    connect(clearFuseChecksBtn, &QPushButton::clicked, [this]() {
        uartDownloadDisCheckBox->setChecked(false);
        jtagDisableCheckBox->setChecked(false);
        disableDlEncryptCheckBox->setChecked(false);
        disableDlDecryptCheckBox->setChecked(false);
        disableCacheCheckBox->setChecked(false);
        consoleDebugDisableCheckBox->setChecked(false);
        appendLog("All fuse selections cleared", "gray");
    });

    fuseBtnLayout->addWidget(burnSecurityFusesBtn);
    fuseBtnLayout->addWidget(clearFuseChecksBtn);
    fuseBtnLayout->addStretch();
    fuseOptionsLayout->addLayout(fuseBtnLayout);

    fuseLayout->addWidget(fuseOptionsGroup);

    QGroupBox *infoGroup = new QGroupBox("Fuse Information");
    infoGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 8px; padding-top: 10px; }");
    QVBoxLayout *infoLayout = new QVBoxLayout(infoGroup);
    infoLayout->setSpacing(4);
    infoLayout->setContentsMargins(10, 12, 10, 8);

    QTextEdit *infoText = new QTextEdit();
    infoText->setReadOnly(true);
    infoText->setHtml(R"(
        <p><b>Fuse Descriptions:</b></p>
        <p><b>Disable UART Download Mode:</b> Prevents flashing via UART. The chip will no longer accept new firmware over serial.</p>
        <p><b>Disable JTAG:</b> Disables the JTAG debugging interface, preventing external debugging.</p>
        <p><b>Disable UART Flash Encryption:</b> Disables encryption of flash writes in UART bootloader.</p>
        <p><b>Disable UART Flash Decryption:</b> Disables decryption of flash reads in UART bootloader.</p>
        <p><b>Disable Cache:</b> Disables cache memory, affecting performance.</p>
        <p><b>Disable Console Debug:</b> Disables ROM BASIC interpreter fallback.</p>
        <br>
        <p style='color: #dc3545;'><b>⚠️ ALL FUSE BURNS ARE PERMANENT AND IRREVERSIBLE!</b></p>
        <p style='color: #ffd43b;'>Once burned, these features cannot be re-enabled.</p>
    )");
    infoLayout->addWidget(infoText);

    fuseLayout->addWidget(infoGroup);

    // ==================== About Tab ====================
    aboutTab = new QWidget();
    mainTabs->addTab(aboutTab, "ℹ️ About");

    QVBoxLayout *aboutLayout = new QVBoxLayout(aboutTab);
    aboutLayout->setSpacing(12);
    aboutLayout->setContentsMargins(20, 20, 20, 20);

    QLabel *titleLabel = new QLabel("ESP32 Flasher & Encryption Manager");
    titleLabel->setStyleSheet("font-size: 20px; font-weight: bold; color: #4a90d9;");
    titleLabel->setAlignment(Qt::AlignCenter);
    aboutLayout->addWidget(titleLabel);

    QLabel *versionLabel = new QLabel("Version 1.1");
    versionLabel->setStyleSheet("font-size: 14px; color: #666;");
    versionLabel->setAlignment(Qt::AlignCenter);
    aboutLayout->addWidget(versionLabel);

    QFrame *line = new QFrame();
    line->setFrameShape(QFrame::HLine);
    line->setFrameShadow(QFrame::Sunken);
    aboutLayout->addWidget(line);

    QTextEdit *descText = new QTextEdit();
    descText->setReadOnly(true);
    descText->setHtml(R"(
        <p style='font-size: 12px; line-height: 1.6;'>
            <b>ESP32 Flasher & Encryption Manager</b> is a comprehensive tool for managing
            ESP32 devices with flash encryption support.
        </p>

        <p style='font-size: 12px; line-height: 1.6;'>
            <b>Features:</b><br>
            • Flash firmware with or without encryption<br>
            • Manage encryption keys (generate, select, burn)<br>
            • Burn security fuses (UART, JTAG, etc.)<br>
            • Hardware encryption support for already-encrypted chips<br>
            • Automatic key selection after generation<br>
            • Real-time chip information and encryption status<br>
            • Multi-file flashing (bootloader, partition, firmware)<br>
            • Configurable baud rate and flash settings<br>
            • Security fuse management<br>
            • Auto-retry on failed operations
        </p>
        <br>
        <p style='font-size: 12px; line-height: 1.6;'>
            <b>Technologies:</b><br>
            • Built with Qt 6.11.0<br>
            • Uses esptool.py, espefuse.py, espsecure.py<br>
            • Windows native serial port detection
        </p>
    )");
    descText->setMaximumHeight(250);
    descText->setStyleSheet("QTextEdit { background-color: #f8f9fa; border: none; }");
    aboutLayout->addWidget(descText);

    QGroupBox *authorGroup = new QGroupBox("Author Information");
    authorGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 8px; padding-top: 10px; }");
    QVBoxLayout *authorLayout = new QVBoxLayout(authorGroup);
    authorLayout->setSpacing(6);
    authorLayout->setContentsMargins(12, 12, 12, 12);

    QLabel *authorName = new QLabel("👤 Saviour Emmanuel Ekiko");
    authorName->setStyleSheet("font-size: 14px; font-weight: bold;");
    authorLayout->addWidget(authorName);

    QLabel *authorRole = new QLabel("Embedded Systems Developer & Software Engineer");
    authorRole->setStyleSheet("font-size: 12px; color: #555;");
    authorLayout->addWidget(authorRole);

    QLabel *authorGithub = new QLabel("<a href='https://www.github.com/savio-code' style='color: #555; text-decoration: none;'>🐙 https://www.github.com/savio-code</a>");
    authorGithub->setOpenExternalLinks(true);
    authorGithub->setTextFormat(Qt::RichText);
    authorGithub->setStyleSheet("font-size: 12px;");
    authorGithub->setToolTip("Open GitHub profile in browser");
    authorLayout->addWidget(authorGithub);

    aboutLayout->addWidget(authorGroup);

    QGroupBox *licenseGroup = new QGroupBox("License");
    licenseGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 8px; padding-top: 10px; }");
    QVBoxLayout *licenseLayout = new QVBoxLayout(licenseGroup);
    licenseLayout->setSpacing(6);
    licenseLayout->setContentsMargins(12, 12, 12, 12);

    QLabel *licenseText = new QLabel("This software is provided 'as is' without any warranty.\n"
                                     "Use at your own risk. The author assumes no liability for any\n"
                                     "damage or loss caused by the use of this software.");
    licenseText->setStyleSheet("font-size: 11px; color: #666;");
    licenseText->setWordWrap(true);
    licenseLayout->addWidget(licenseText);

    QLabel *licenseCopyright = new QLabel("© 2026 Saviour Ekiko. All rights reserved.");
    licenseCopyright->setStyleSheet("font-size: 11px; color: #888;");
    licenseCopyright->setAlignment(Qt::AlignCenter);
    licenseLayout->addWidget(licenseCopyright);

    aboutLayout->addWidget(licenseGroup);

    QGroupBox *creditsGroup = new QGroupBox("Credits");
    creditsGroup->setStyleSheet("QGroupBox { font-weight: bold; margin-top: 8px; padding-top: 10px; }");
    QVBoxLayout *creditsLayout = new QVBoxLayout(creditsGroup);
    creditsLayout->setSpacing(4);
    creditsLayout->setContentsMargins(12, 12, 12, 12);

    QLabel *creditsText = new QLabel(
        "• Espressif Systems for esptool.py, espefuse.py, and espsecure.py\n"
        "• Qt Framework for the GUI\n"
        "• PlatformIO community for testing and feedback"
        );
    creditsText->setStyleSheet("font-size: 11px; color: #555;");
    creditsText->setWordWrap(true);
    creditsLayout->addWidget(creditsText);

    aboutLayout->addWidget(creditsGroup);

    aboutLayout->addStretch();

    statusLabel = new QLabel("Ready");
    statusBar()->addWidget(statusLabel);

    setStyleSheet(R"(
        QGroupBox {
            font-weight: bold;
            border: 1px solid #cccccc;
            border-radius: 4px;
        }
        QGroupBox::title {
            subcontrol-origin: margin;
            left: 8px;
            padding: 0 4px 0 4px;
        }
        QPushButton {
            background-color: #4a90d9;
            color: white;
            border: none;
            padding: 5px 12px;
            border-radius: 3px;
            font-weight: bold;
        }
        QPushButton:hover {
            background-color: #357abd;
        }
        QPushButton:pressed {
            background-color: #2a5f8f;
        }
        QPushButton:disabled {
            background-color: #808080;
        }
        QLineEdit {
            padding: 3px 6px;
            border: 1px solid #cccccc;
            border-radius: 3px;
        }
        QComboBox {
            padding: 3px 6px;
            border: 1px solid #cccccc;
            border-radius: 3px;
        }
        QCheckBox {
            padding: 2px;
        }
        QSpinBox {
            padding: 3px 6px;
            border: 1px solid #cccccc;
            border-radius: 3px;
            min-width: 100px;
        }
        QTabWidget::pane {
            border: 1px solid #cccccc;
            border-radius: 4px;
        }
        QTabBar::tab {
            background-color: #f0f0f0;
            padding: 6px 14px;
            margin-right: 2px;
            border-top-left-radius: 3px;
            border-top-right-radius: 3px;
        }
        QTabBar::tab:selected {
            background-color: #4a90d9;
            color: white;
        }
        QLabel {
            font-size: 11px;
        }
    )");
}

void MainWindow::checkAndInstallDependencies()
{
    appendLog("========================================", "gray");
    appendLog("🔍 Checking Python and Espressif tools...", "gray");
    appendLog("========================================", "gray");

    QString python = getPythonPath();
    if (python.isEmpty()) {
        appendLog("❌ Python not found!", "red");
        appendLog("💡 Please install Python 3.8+ from:", "yellow");
        appendLog("   https://www.python.org/downloads/", "gray");
        appendLog("   Make sure to check 'Add Python to PATH' during installation.", "gray");
        QMessageBox::warning(this, "Python Not Found",
                             "Python is not installed or not in PATH.\n\n"
                             "Please install Python 3.8+ from:\n"
                             "https://www.python.org/downloads/\n\n"
                             "Make sure to check 'Add Python to PATH' during installation.");
        return;
    }
    appendLog("✅ Python found: " + python, "green");

    bool hasEsptool = checkModuleAvailable("esptool");
    bool hasEspsecure = checkModuleAvailable("espsecure");
    bool hasEspefuse = checkModuleAvailable("espefuse");

    if (!hasEsptool || !hasEspsecure || !hasEspefuse) {
        appendLog("❌ Missing required Espressif tools!", "red");
        if (!hasEsptool)   appendLog("   • esptool (missing)", "yellow");
        if (!hasEspsecure) appendLog("   • espsecure (missing)", "yellow");
        if (!hasEspefuse)  appendLog("   • espefuse (missing)", "yellow");
        appendLog("💡 Please install Espressif tools:", "yellow");
        appendLog("   pip install esptool", "gray");
        appendLog("   (esptool includes espsecure and espefuse)", "gray");

        QMessageBox::StandardButton reply = QMessageBox::question(
            this,
            "Missing Dependencies",
            "Espressif tools are not fully installed.\n\n"
            "This tool requires esptool, espsecure, and espefuse.\n\n"
            "Would you like to install them now?\n\n"
            "Command: pip install esptool",
            QMessageBox::Yes | QMessageBox::No
            );

        if (reply == QMessageBox::Yes) {
            installEspressifTools();
        }
        return;
    }
    appendLog("✅ esptool found", "green");
    appendLog("✅ espsecure found", "green");
    appendLog("✅ espefuse found", "green");

    dependenciesChecked = true;
    appendLog("========================================", "green");
    appendLog("✅ Dependency check complete", "green");
    appendLog("========================================", "gray");
}

void MainWindow::installEspressifTools()
{
    appendLog("📦 Installing esptool (includes espsecure and espefuse)...", "gray");
    appendLog("Running: pip install esptool", "gray");

    QString python = getPythonPath();
    if (python.isEmpty()) {
        appendLog("❌ Python not found!", "red");
        return;
    }

    QProcess *pipProcess = new QProcess(this);
    if (!pipProcess) {
        appendLog("❌ Failed to create process!", "red");
        return;
    }

    QStringList args;
    args << "-m" << "pip" << "install" << "esptool";

    connect(pipProcess, &QProcess::readyReadStandardOutput, [this, pipProcess]() {
        if (!pipProcess) return;
        QString output = pipProcess->readAllStandardOutput();
        if (!output.isEmpty()) {
            appendLog(output, "gray");
        }
    });

    connect(pipProcess, &QProcess::readyReadStandardError, [this, pipProcess]() {
        if (!pipProcess) return;
        QString error = pipProcess->readAllStandardError();
        if (!error.isEmpty()) {
            appendLog(error, "yellow");
        }
    });

    connect(pipProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            [this, pipProcess](int exitCode, QProcess::ExitStatus status) {
                if (!pipProcess) return;

                if (exitCode == 0 && status == QProcess::NormalExit) {
                    appendLog("✅ esptool installed successfully!", "green");
                    appendLog("   (Includes espsecure and espefuse)", "gray");
                    dependenciesChecked = true;

                    QMessageBox::information(this, "Installation Complete",
                                             "esptool has been installed successfully!\n\n"
                                             "This includes:\n"
                                             "• esptool.py\n"
                                             "• espsecure.py\n"
                                             "• espefuse.py\n\n"
                                             "You can now use the ESP32 Flasher.");

                    appendLog("🔄 Refreshing ports to detect ESP32...", "gray");
                    onRefreshPorts();

                } else {
                    appendLog("❌ Installation failed!", "red");
                    appendLog("💡 Please install manually:", "yellow");
                    appendLog("   pip install esptool", "gray");
                    QMessageBox::warning(this, "Installation Failed",
                                         "Failed to install esptool.\n\n"
                                         "Please install it manually:\n"
                                         "  pip install esptool\n\n"
                                         "(This includes espsecure and espefuse)");
                }
                pipProcess->deleteLater();
            });

    pipProcess->start(python, args);

    if (!pipProcess->waitForStarted(3000)) {
        appendLog("❌ Failed to start pip installation!", "red");
        appendLog("💡 Please install manually: pip install esptool", "yellow");
        pipProcess->deleteLater();
    }
}

void MainWindow::populateBaudRates()
{
    QList<int> baudRates = {
        115200, 230400, 460800, 921600,
        1500000, 2000000, 3000000, 4000000
    };

    for (int rate : baudRates) {
        baudRateComboBox->addItem(QString::number(rate), rate);
    }

    int defaultIndex = baudRateComboBox->findData(921600);
    if (defaultIndex >= 0) {
        baudRateComboBox->setCurrentIndex(defaultIndex);
    }
}

void MainWindow::createConnections()
{
    connect(generateKeyBtn, &QPushButton::clicked,
            this, &MainWindow::onGenerateKey);
    connect(selectKeyBtn, &QPushButton::clicked,
            this, &MainWindow::onSelectKey);
    connect(selectBootloaderBtn, &QPushButton::clicked,
            this, &MainWindow::onSelectBootloader);
    connect(selectPartitionBtn, &QPushButton::clicked,
            this, &MainWindow::onSelectPartition);
    connect(selectFirmwareBtn, &QPushButton::clicked,
            this, &MainWindow::onSelectFirmware);
    connect(flashBtn, &QPushButton::clicked,
            this, &MainWindow::onFlash);
    connect(eraseFlashBtn, &QPushButton::clicked,
            this, &MainWindow::onEraseFlash);
    connect(encryptFlashCheckBox, &QCheckBox::clicked,
            this, &MainWindow::onUpdateFlashButtonClicked);

    connect(bootloaderFileEdit, &QLineEdit::textChanged,
            this, &MainWindow::updateFlashButton);
    connect(partitionFileEdit, &QLineEdit::textChanged,
            this, &MainWindow::updateFlashButton);
    connect(firmwareFileEdit, &QLineEdit::textChanged,
            this, &MainWindow::updateFlashButton);
}

void MainWindow::setupAutoSave()
{
    connect(keyFileEdit, &QLineEdit::textChanged, this, &MainWindow::saveSettings);
    connect(bootloaderFileEdit, &QLineEdit::textChanged, this, &MainWindow::saveSettings);
    connect(partitionFileEdit, &QLineEdit::textChanged, this, &MainWindow::saveSettings);
    connect(firmwareFileEdit, &QLineEdit::textChanged, this, &MainWindow::saveSettings);

    connect(bootloaderOffsetSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::saveSettings);
    connect(partitionOffsetSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::saveSettings);
    connect(firmwareOffsetSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::saveSettings);

    connect(baudRateComboBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::saveSettings);

    connect(encryptFlashCheckBox, &QCheckBox::stateChanged, this, &MainWindow::saveSettings);
    connect(compressCheckBox, &QCheckBox::stateChanged, this, &MainWindow::saveSettings);
    connect(batchModeCheckBox, &QCheckBox::stateChanged, this, &MainWindow::saveSettings);
    connect(batchSkipDialogsCheckBox, &QCheckBox::stateChanged, this, &MainWindow::saveSettings);
    connect(batchSkipDialogsCheckBox, &QCheckBox::stateChanged, this, [this](int state) {
        if (!isSettingLoaded || state != Qt::Checked) return;   // only when the user ticks it
        const auto answer = QMessageBox::warning(
            this, "Skip setup dialogs in batch",
            "With this ticked, batch mode answers YES to the encryption setup and key-burned dialogs.\n\n"
            "Setup BURNS eFUSES on every board it sees that is not configured yet. "
            "This cannot be undone, and no further prompt will appear.\n\n"
            "Only tick this for boards that are meant to be set up. Continue?",
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            // Untick after this signal finishes, not inside it.
            QTimer::singleShot(0, this, [this]() { batchSkipDialogsCheckBox->setChecked(false); });
            appendLog("Skip setup dialogs: left off.", "gray");
        } else {
            appendLog("Skip setup dialogs ON: batch setup will run without prompts.", "yellow");
        }
    });
    connect(batchModeCheckBox, &QCheckBox::stateChanged, this, [this](int) {
        if (!isSettingLoaded) return;   // ignore the change made by loadSettings()
        updateBatchCounter();
        updateChipPolling();
        if (batchModeCheckBox->isChecked()) {
            appendLog("Batch mode ON: each ESP32 will be programmed when it is connected.", "green");
            batchLastMac.clear();
            batchPollTimer->start();
            probeBatchBoard();   // a board that is already connected starts now
        } else {
            batchPollTimer->stop();
            batchLastMac.clear();
            appendLog("Batch mode OFF.", "gray");
        }
    });
    connect(batchResetBtn, &QPushButton::clicked, this, [this]() {
        batchDoneMacs.clear();
        batchPassCount = 0;
        batchFailCount = 0;
        updateBatchCounter();
        appendLog("Batch counters reset", "gray");
    });
    connect(portComboBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::saveSettings);
}

void MainWindow::loadSettings()
{
    isSettingLoaded = false;

    selectedKeyPath = settings->value("keyPath", "").toString();
    selectedBootloaderPath = settings->value("bootloaderPath", "").toString();
    selectedPartitionPath = settings->value("partitionPath", "").toString();
    selectedFirmwarePath = settings->value("firmwarePath", "").toString();

    bootloaderOffsetSpin->setValue(settings->value("bootloaderOffset", 0x1000).toInt());
    partitionOffsetSpin->setValue(settings->value("partitionOffset", 0x8000).toInt());
    firmwareOffsetSpin->setValue(settings->value("firmwareOffset", 0x10000).toInt());

    int baudRate = settings->value("baudRate", 921600).toInt();
    int baudIndex = baudRateComboBox->findData(baudRate);
    if (baudIndex >= 0) {
        baudRateComboBox->setCurrentIndex(baudIndex);
    }

    encryptFlashCheckBox->setChecked(settings->value("encryptFlash", false).toBool());
    compressCheckBox->setChecked(settings->value("compress", true).toBool());
    batchModeCheckBox->setChecked(settings->value("batchMode", false).toBool());
    batchSkipDialogsCheckBox->setChecked(settings->value("batchSkipDialogs", false).toBool());

    QString lastPort = settings->value("lastPort", "").toString();
    int portIndex = portComboBox->findText(lastPort);
    if (portIndex >= 0) {
        portComboBox->setCurrentIndex(portIndex);
    }

    keyFileEdit->setText(selectedKeyPath);
    bootloaderFileEdit->setText(selectedBootloaderPath);
    partitionFileEdit->setText(selectedPartitionPath);
    firmwareFileEdit->setText(selectedFirmwarePath);

    isSettingLoaded = true;
    updateBatchCounter();
    if (batchModeCheckBox->isChecked()) {
        batchPollTimer->start();   // resume polling after restart; the first probe runs on the timer
    }
    appendLog("Settings loaded", "gray");
    updateFlashButton();
}

void MainWindow::saveSettings()
{
    if (!isSettingLoaded) {
        return;
    }

    settings->setValue("keyPath", selectedKeyPath);
    settings->setValue("bootloaderPath", selectedBootloaderPath);
    settings->setValue("partitionPath", selectedPartitionPath);
    settings->setValue("firmwarePath", selectedFirmwarePath);

    settings->setValue("bootloaderOffset", bootloaderOffsetSpin->value());
    settings->setValue("partitionOffset", partitionOffsetSpin->value());
    settings->setValue("firmwareOffset", firmwareOffsetSpin->value());

    settings->setValue("baudRate", baudRateComboBox->currentData().toInt());

    settings->setValue("encryptFlash", encryptFlashCheckBox->isChecked());
    settings->setValue("compress", compressCheckBox->isChecked());
    settings->setValue("batchMode", batchModeCheckBox->isChecked());
    settings->setValue("batchSkipDialogs", batchSkipDialogsCheckBox->isChecked());

    if (portComboBox->currentIndex() >= 0) {
        settings->setValue("lastPort", portComboBox->currentText());
    }

    settings->sync();
}

void MainWindow::updateFlashButton()
{
    if (!encryptionSetupInProgress && !isFlashing) {
        pendingEncryptionSteps.clear();
    }

    bool hasFiles = !selectedFirmwarePath.isEmpty() ||
                    !selectedBootloaderPath.isEmpty() ||
                    !selectedPartitionPath.isEmpty();

    bool portAvailable = portComboBox->count() > 0;

    bool keyValid = true;
    if (encryptFlashCheckBox->isChecked()) {
        keyValid = !selectedKeyPath.isEmpty() && QFile::exists(selectedKeyPath);
    }

    bool enabled = !isFlashing && hasFiles && portAvailable && keyValid;

    flashBtn->setEnabled(enabled);
}

void MainWindow::onUpdateFlashButtonClicked()
{
    bool keyValid = true;
    if (encryptFlashCheckBox->isChecked()) {
        keyValid = !selectedKeyPath.isEmpty() && QFile::exists(selectedKeyPath);
    }

    if(!keyValid) {
        encryptFlashCheckBox->setChecked(false);
        appendLog("❌ Error: Key File path is invalid!", "red");
        QMessageBox::warning(this, "Error", "Please select or generate a valid encryption key file!");
        return;
    }

    updateFlashButton();
}


QString MainWindow::formatOffset(quint32 offset)
{
    return QString("0x%1").arg(offset, 8, 16, QChar('0'));
}

void MainWindow::updateEncryptionStatusLabel(bool configured, const QString &details)
{
    Q_UNUSED(details);
    isEncryptionConfigured = configured;
    if (configured) {
        encryptionStatusLabel->setText("🔒 Encryption: Enabled ✓");
        encryptionStatusLabel->setStyleSheet("color: #51cf66; font-weight: bold;");
        eraseFlashBtn->setEnabled(true);
        eraseFlashBtn->setToolTip("Erase flash (encryption is permanent)");
    } else {
        encryptionStatusLabel->setText("🔓 Encryption: Disabled");
        encryptionStatusLabel->setStyleSheet("color: #ff6b6b; font-weight: bold;");
        eraseFlashBtn->setEnabled(true);
        eraseFlashBtn->setToolTip("Erase flash memory");
    }
}

void MainWindow::parseChipInfo(const QString &output)
{
    QRegularExpression chipRegex("Chip type:\\s*([A-Za-z0-9\\-]+)\\s*\\(revision\\s*([^)]+)\\)");
    QRegularExpressionMatch match = chipRegex.match(output);
    if (match.hasMatch()) {
        chipModelLabel->setText("Model:  " + match.captured(1));
        chipRevisionLabel->setText("Revision:  " + match.captured(2));
    }

    QRegularExpression featuresRegex("Features:\\s*([^\r\n]+)");
    match = featuresRegex.match(output);
    if (match.hasMatch()) {
        QString feats = match.captured(1).trimmed();
        chipFeaturesLabel->setText("Features:  " + feats);
        chipCoresLabel->setText(feats.contains("Dual Core") ? "Cores:  2" : "Cores:  1");
    }

    QRegularExpression macRegex("MAC:\\s*([0-9A-Fa-f:]+)");
    match = macRegex.match(output);
    if (match.hasMatch()) {
        chipMacLabel->setText("MAC Address:  " + match.captured(1).toUpper());
    }
}

void MainWindow::parseFlashSize(const QString &output)
{
    QRegularExpression flashRegex("Detected flash size:\\s*(\\S+)");
    QRegularExpressionMatch match = flashRegex.match(output);
    if (match.hasMatch()) {
        flashSizeLabel->setText("Flash Size: " + match.captured(1));
        flashSizeReceived = true;
        appendLog("✅ Flash size detected:  " + match.captured(1), "green");
        return;
    }

    QRegularExpression flashRegex2("Flash size:\\s*(\\S+)");
    match = flashRegex2.match(output);
    if (match.hasMatch()) {
        flashSizeLabel->setText("Flash Size: " + match.captured(1));
        flashSizeReceived = true;
        appendLog("✅ Flash size detected: " + match.captured(1), "green");
        return;
    }

    QRegularExpression flashRegex3("(\\d+)\\s*(MB|KB)");
    match = flashRegex3.match(output);
    if (match.hasMatch()) {
        flashSizeLabel->setText("Flash Size: " + match.captured(1) + match.captured(2));
        flashSizeReceived = true;
        appendLog("✅ Flash size detected: " + match.captured(1) + match.captured(2), "green");
    }
}

void MainWindow::parseEncryptionStatus(const QString &output)
{
    bool encryptionDetected = false;
    bool keyProgrammed = false;
    bool cryptCntSet = false;
    isEncryptionDetectionParsed = false;

    if (output.contains("BLOCK1 (BLOCK1)") &&
        output.contains("Flash encryption key")) {
        isEncryptionDetectionParsed = true;
        QRegularExpression keyRegex("BLOCK1.*?=\\s*([?a-fA-F0-9 ]+)");
        QRegularExpressionMatch match = keyRegex.match(output);
        if (match.hasMatch()) {
            QString keyData = match.captured(1).trimmed();
            if (keyData.contains("?") || !keyData.replace(" ", "").contains("00")) {
                keyProgrammed = true;
                appendLog("🔑 Encryption key is burned and read-protected", "green");
            }
        }
    }

    if (output.contains("FLASH_CRYPT_CNT")) {
        QRegularExpression cntRegex("FLASH_CRYPT_CNT.*?=\\s*(\\d+)");
        QRegularExpressionMatch match = cntRegex.match(output);
        if (match.hasMatch()) {
            int cnt = match.captured(1).toInt();
            if (cnt > 0) {
                cryptCntSet = true;
                encryptionDetected = true;
                appendLog("🔒 FLASH_CRYPT_CNT = " + QString::number(cnt) + " (encryption is ENABLED)", "green");
            } else {
                appendLog("🔓 FLASH_CRYPT_CNT = 0 (encryption is DISABLED)", "yellow");
                encryptionDetected = false;
            }
        }
    }

    if (encryptionDetected || cryptCntSet) {
        isEncryptionConfigured = true;
        isFirstEncryptionCheck = false;
        updateEncryptionStatusLabel(true);
        appendLog("🔒 Flash encryption is ENABLED on this device", "green");
        appendLog("⚠️ This encryption is PERMANENT and cannot be undone!", "red");
        eraseFlashBtn->setEnabled(true);
        eraseFlashBtn->setToolTip("Erase flash (encryption is permanent)");
        eraseFlashBtn->setText("🗑️ Erase Flash");
    } else {
        if(isEncryptionDetectionParsed)
        {
            isEncryptionConfigured = false;
            isFirstEncryptionCheck = false;
            updateEncryptionStatusLabel(false);
            appendLog("🔓 Flash encryption is DISABLED on this device", "yellow");
            if (keyProgrammed) {
                appendLog("ℹ️ Key is burned but encryption is NOT enabled (FLASH_CRYPT_CNT = 0)", "yellow");
                appendLog("ℹ️ To enable encryption, burn FLASH_CRYPT_CNT to 1", "yellow");
            } else {
                appendLog("ℹ️ Encryption can be configured if needed.", "gray");
            }
            eraseFlashBtn->setEnabled(true);
            eraseFlashBtn->setToolTip("Erase flash memory");
            eraseFlashBtn->setText("🗑️ Erase Flash");
        }
    }
}

void MainWindow::parseFuseStatus(const QString &output)
{
    if (output.contains("UART_DOWNLOAD_DIS")) {
        QRegularExpression regex("UART_DOWNLOAD_DIS.*?=\\s*(\\w+)");
        QRegularExpressionMatch match = regex.match(output);
        if (match.hasMatch()) {
            QString value = match.captured(1);
            if (value.contains("True") || value.contains("1")) {
                uartFuseStatus->setText("🔒 Disabled");
                uartFuseStatus->setStyleSheet("color: #dc3545; font-weight: bold;");
            } else {
                uartFuseStatus->setText("🔓 Enabled");
                uartFuseStatus->setStyleSheet("color: #51cf66; font-weight: bold;");
            }
        }
    }

    if (output.contains("JTAG_DISABLE")) {
        QRegularExpression regex("JTAG_DISABLE.*?=\\s*(\\w+)");
        QRegularExpressionMatch match = regex.match(output);
        if (match.hasMatch()) {
            QString value = match.captured(1);
            if (value.contains("True") || value.contains("1")) {
                jtagFuseStatus->setText("🔒 Disabled");
                jtagFuseStatus->setStyleSheet("color: #dc3545; font-weight: bold;");
            } else {
                jtagFuseStatus->setText("🔓 Enabled");
                jtagFuseStatus->setStyleSheet("color: #51cf66; font-weight: bold;");
            }
        }
    }

    if (output.contains("DISABLE_DL_ENCRYPT")) {
        QRegularExpression regex("DISABLE_DL_ENCRYPT.*?=\\s*(\\w+)");
        QRegularExpressionMatch match = regex.match(output);
        if (match.hasMatch()) {
            QString value = match.captured(1);
            if (value.contains("True") || value.contains("1")) {
                dlEncryptStatus->setText("🔒 Disabled");
                dlEncryptStatus->setStyleSheet("color: #dc3545; font-weight: bold;");
            } else {
                dlEncryptStatus->setText("🔓 Enabled");
                dlEncryptStatus->setStyleSheet("color: #51cf66; font-weight: bold;");
            }
        }
    }

    if (output.contains("DISABLE_DL_DECRYPT")) {
        QRegularExpression regex("DISABLE_DL_DECRYPT.*?=\\s*(\\w+)");
        QRegularExpressionMatch match = regex.match(output);
        if (match.hasMatch()) {
            QString value = match.captured(1);
            if (value.contains("True") || value.contains("1")) {
                dlDecryptStatus->setText("🔒 Disabled");
                dlDecryptStatus->setStyleSheet("color: #dc3545; font-weight: bold;");
            } else {
                dlDecryptStatus->setText("🔓 Enabled");
                dlDecryptStatus->setStyleSheet("color: #51cf66; font-weight: bold;");
            }
        }
    }

    if (output.contains("DIS_CACHE")) {
        QRegularExpression regex("DIS_CACHE.*?=\\s*(\\w+)");
        QRegularExpressionMatch match = regex.match(output);
        if (match.hasMatch()) {
            QString value = match.captured(1);
            if (value.contains("True") || value.contains("1")) {
                cacheStatus->setText("🔒 Disabled");
                cacheStatus->setStyleSheet("color: #dc3545; font-weight: bold;");
            } else {
                cacheStatus->setText("🔓 Enabled");
                cacheStatus->setStyleSheet("color: #51cf66; font-weight: bold;");
            }
        }
    }

    if (output.contains("CONSOLE_DEBUG_DISABLE")) {
        QRegularExpression regex("CONSOLE_DEBUG_DISABLE.*?=\\s*(\\w+)");
        QRegularExpressionMatch match = regex.match(output);
        if (match.hasMatch()) {
            QString value = match.captured(1);
            if (value.contains("True") || value.contains("1")) {
                consoleDebugStatus->setText("🔒 Disabled");
                consoleDebugStatus->setStyleSheet("color: #dc3545; font-weight: bold;");
            } else {
                consoleDebugStatus->setText("🔓 Enabled");
                consoleDebugStatus->setStyleSheet("color: #51cf66; font-weight: bold;");
            }
        }
    }

    if (output.contains("FLASH_CRYPT_CNT")) {
        QRegularExpression regex("FLASH_CRYPT_CNT.*?=\\s*(\\d+)");
        QRegularExpressionMatch match = regex.match(output);
        if (match.hasMatch()) {
            int cnt = match.captured(1).toInt();
            flashCryptCntStatus->setText(QString::number(cnt));
            if (cnt > 0) {
                flashCryptCntStatus->setStyleSheet("color: #dc3545; font-weight: bold;");
            } else {
                flashCryptCntStatus->setStyleSheet("color: #51cf66; font-weight: bold;");
            }
        }
    }

    if (output.contains("FLASH_CRYPT_CONFIG")) {
        QRegularExpression regex("FLASH_CRYPT_CONFIG.*?=\\s*(0x[0-9a-fA-F]+)");
        QRegularExpressionMatch match = regex.match(output);
        if (match.hasMatch()) {
            QString value = match.captured(1);
            flashCryptConfigStatus->setText(value);
            if (value != "0x0") {
                flashCryptConfigStatus->setStyleSheet("color: #dc3545; font-weight: bold;");
            } else {
                flashCryptConfigStatus->setStyleSheet("color: #51cf66; font-weight: bold;");
            }
        }
    }
}

void MainWindow::executeNextCommand()
{
    if (commandQueueIndex >= commandQueue.size()) {
        commandQueueRunning = false;
        commandQueueIndex = 0;
        commandQueue.clear();
        if (!chipQueueFailed) {
            onChipInfoReady();
        }
        return;
    }

    QString command = commandQueue[commandQueueIndex];
    commandQueueIndex++;

    if (command == "flash-id") {
        if (!portProbeActive) {
            appendLog("Reading chip information...", "gray");
        }
        QStringList args;
        args << "--port" << portComboBox->currentText();
        args << "flash-id";
        pendingModule = "esptool_flashid";
        pendingArgs = args;
        runModuleCommand("esptool", args);
    } else if (command == "summary") {
        appendLog("Checking flash encryption status...", "gray");

        if(isFlashMode)
        {
            pendingEncryptionSteps.clear();
            pendingEncryptionSteps << "pre_flash_check";
            isFlashMode = false;
        }

        QStringList args;
        args << "--port" << portComboBox->currentText();
        args << "summary";
        pendingModule = "espefuse_summary";
        pendingArgs = args;
        runModuleCommand("espefuse", args);
    }
}

void MainWindow::onGenerateKey()
{
    QString fileName = QFileDialog::getSaveFileName(
        this,
        "Save Encryption Key",
        QDir::homePath() + "/esp32_encryption_key.bin",
        "Binary Files (*.bin);;All Files (*)"
        );

    if (fileName.isEmpty()) {
        return;
    }

    // espsecure.py cannot reliably handle paths with spaces
    if (fileName.contains(' ')) {
        appendLog("❌ Key path contains spaces. Please pick a path without spaces.", "red");
        QMessageBox::warning(this, "Path Contains Spaces",
                             "The selected path contains spaces.\n\n"
                             "espsecure.py and espefuse.py cannot reliably handle\n"
                             "paths with spaces. Please choose a folder without\n"
                             "spaces (e.g., C:\\ESP32\\keys\\).");
        return;
    }

    QStringList args;
    args << "generate-flash-encryption-key" << fileName;

    pendingKeyPath = fileName;
    keyFileEdit->setText(fileName);
    appendLog(QString("Generating encryption key: %1").arg(fileName), "gray");
    appendLog("⏳ Please wait...", "gray");

    pendingModule = "espsecure";
    pendingArgs = args;
    runModuleCommand("espsecure", args);
}

void MainWindow::onSelectKey()
{
    QString fileName = QFileDialog::getOpenFileName(
        this,
        "Select Encryption Key",
        QDir::homePath(),
        "Binary Files (*.bin);;All Files (*)"
        );

    if (fileName.isEmpty()) {
        selectedKeyPath.clear();
        keyFileEdit->clear();
        appendLog("Key selection cleared", "gray");
        updateFlashButton();
        return;
    }

    selectedKeyPath = fileName;
    keyFileEdit->setText(fileName);
    appendLog(QString("Selected key: %1").arg(fileName), "green");

    if (fileName.contains(' ')) {
        // appendLog("ℹ️ Key path has spaces — a temp copy will be used when burning.", "yellow");
    }

    updateFlashButton();
}

void MainWindow::onSelectBootloader()
{
    QString fileName = QFileDialog::getOpenFileName(
        this,
        "Select Bootloader Binary",
        QDir::homePath(),
        "Binary Files (*.bin);;All Files (*)"
        );

    if (!fileName.isEmpty()) {
        selectedBootloaderPath = fileName;
        bootloaderFileEdit->setText(fileName);
        appendLog(QString("Selected bootloader: %1").arg(fileName), "green");
    } else {
        selectedBootloaderPath.clear();
        bootloaderFileEdit->clear();
        appendLog("Bootloader selection cleared", "gray");
    }
    updateFlashButton();
}

void MainWindow::onSelectPartition()
{
    QString fileName = QFileDialog::getOpenFileName(
        this,
        "Select Partition Table",
        QDir::homePath(),
        "Binary Files (*.bin);;All Files (*)"
        );

    if (!fileName.isEmpty()) {
        selectedPartitionPath = fileName;
        partitionFileEdit->setText(fileName);
        appendLog(QString("Selected partition table: %1").arg(fileName), "green");
    } else {
        selectedPartitionPath.clear();
        partitionFileEdit->clear();
        appendLog("Partition table selection cleared", "gray");
    }
    updateFlashButton();
}

void MainWindow::onSelectFirmware()
{
    QString fileName = QFileDialog::getOpenFileName(
        this,
        "Select Firmware Image",
        QDir::homePath(),
        "Binary Files (*.bin);;All Files (*)"
        );

    if (!fileName.isEmpty()) {
        selectedFirmwarePath = fileName;
        firmwareFileEdit->setText(fileName);
        appendLog(QString("Selected firmware: %1").arg(fileName), "green");
    } else {
        selectedFirmwarePath.clear();
        firmwareFileEdit->clear();
        appendLog("Firmware selection cleared", "gray");
    }
    updateFlashButton();
}

void MainWindow::onClearAll()
{
    selectedBootloaderPath.clear();
    bootloaderFileEdit->clear();
    selectedPartitionPath.clear();
    partitionFileEdit->clear();
    selectedFirmwarePath.clear();
    firmwareFileEdit->clear();
    selectedKeyPath.clear();
    keyFileEdit->clear();
    appendLog("All selections cleared", "gray");
    updateFlashButton();
}

void MainWindow::onRefreshPorts()
{
    if (isBusy()) {
        appendLog("ℹ️ Wait for the current operation to finish before refreshing.", "yellow");
        return;
    }

    appendLog("========================================", "gray");
    appendLog("🔄 Refreshing ports and chip information...", "gray");
    appendLog("========================================", "gray");

    chipModelLabel->setText("Model: --");
    chipRevisionLabel->setText("Revision: --");
    chipCoresLabel->setText("Cores: --");
    chipFeaturesLabel->setText("Features: --");
    chipMacLabel->setText("MAC Address: --");
    flashSizeLabel->setText("Flash Size: --");
    encryptionStatusLabel->setText("🔓 Encryption: Checking...");
    encryptionStatusLabel->setStyleSheet("color: #ffd43b; font-weight: bold;");
    chipInfoReceived = false;
    flashSizeReceived = false;
    appendLog("✅ Chip info reset", "gray");

    isEncryptionConfigured = false;
    isFirstEncryptionCheck = true;
    appendLog("✅ Encryption status reset to unknown - will re-check", "gray");

    commandQueue.clear();
    commandQueueIndex = 0;
    commandQueueRunning = false;
    appendLog("✅ Command queue cleared", "gray");

    portComboBox->clear();
    appendLog("✅ Port list cleared", "gray");

    if (serialMonitor) {
        serialMonitor->stop();
        serialMonitor->wait();
        appendLog("✅ Serial monitor stopped", "gray");
    }

    if (serialMonitor) {
        QList<SimplePortInfo> ports = serialMonitor->listPortsNow();
        appendLog(QString("🔍 Found %1 port(s)").arg(ports.size()), "gray");

        bool espFound = false;
        for (const SimplePortInfo &port : ports) {
            if (portComboBox->findText(port.portName) < 0) {
                portComboBox->addItem(port.portName);
            }

            if (isLikelyEspPort(port)) {
                espFound = true;
                appendLog(QString("✅ Found ESP32 on port %1 (%2)").arg(port.portName, port.description), "green");

                int index = portComboBox->findText(port.portName);
                if (index >= 0) {
                    portComboBox->setCurrentIndex(index);
                }

                onPortDetected(port);
                break;
            }
        }

        if (!espFound) {
            appendLog("ℹ️ No ESP32 found on any port", "yellow");
            portStatusLabel->setText("🔴 No ESP32 detected");
            portStatusLabel->setStyleSheet("font-weight: bold; color: red;");
        }
    }

    if (serialMonitor) {
        serialMonitor->start();
        appendLog("✅ Serial monitor restarted", "gray");
    }

    updateStatus("Refreshed");
    updateFlashButton();

    appendLog("========================================", "green");
    appendLog("✅ Refresh complete", "green");
    appendLog("========================================", "gray");
}

void MainWindow::onFlash()
{
    if (isFlashing || encryptionSetupInProgress || isBurningFuses) {
        return;
    }

    logTextEdit->clear();
    appendLog("========================================", "gray");
    appendLog("🚀 Starting Flash Operation", "gray");
    appendLog("========================================", "gray");

    isFlashing = false;
    isCheckingEncryption = false;

    if (portComboBox->currentIndex() < 0) {
        appendLog("❌ Error: No ESP32 device detected!", "red");
        QMessageBox::warning(this, "Error", "No ESP32 device detected!");
        return;
    }

    if (selectedFirmwarePath.isEmpty() &&
        selectedBootloaderPath.isEmpty() &&
        selectedPartitionPath.isEmpty()) {
        appendLog("❌ Error: Please select at least one file to flash!", "red");
        QMessageBox::warning(this, "Error",
                             "Please select at least one file to flash!");
        return;
    }

    if (encryptFlashCheckBox->isChecked()) {
        if (selectedKeyPath.isEmpty() || !QFile::exists(selectedKeyPath)) {
            appendLog("❌ Error: Please select a valid encryption key file!", "red");
            QMessageBox::warning(this, "Error",
                                 "Please select a valid encryption key file!");
            return;
        }
    }

    appendLog("🔍 Checking current encryption status...", "gray");

    isFlashMode = true;

    commandQueue.clear();
    commandQueue << "flash-id" << "summary";
    commandQueueIndex = 0;
    commandQueueRunning = true;

    executeNextCommand();
}

void MainWindow::performEncryptionSetup()
{
    appendLog("========================================", "yellow");
    appendLog("🔐 Starting Flash Encryption Setup (4 Steps)", "yellow");
    appendLog("⚠️ THIS IS IRREVERSIBLE!", "red");
    appendLog("========================================", "yellow");

    // espefuse burn-key cannot handle paths with spaces
    QString safeKeyPath = ensureNoSpacePath(selectedKeyPath);

    QStringList args;
    args << "--port" << portComboBox->currentText();
    args << "--do-not-confirm";
    args << "burn-key";
    args << "flash_encryption";
    args << safeKeyPath;

    appendLog("Step 1/4: Burning encryption key to eFuses...", "yellow");
    appendLog("Key file: " + selectedKeyPath, "gray");
    if (safeKeyPath != selectedKeyPath) {
        appendLog("ℹ️ Using temp copy for burn: " + safeKeyPath, "gray");
    }
    appendLog("⚠️ Using --do-not-confirm flag (operation is still irreversible!)", "yellow");
    updateStatus("Burning encryption key...");
    enableControls(false);
    isFlashing = true;
    encryptionSetupInProgress = true;
    encryptionStepIndex = 0;
    keyBurnSkipped = false;
    handlingKeyBurned = false;

    progressBar->setVisible(true);
    progressBar->setRange(0, 4);
    progressBar->setValue(1);

    pendingEncryptionSteps.clear();
    pendingEncryptionSteps << "burn_key" << "burn_config" << "burn_cnt" << "encrypt_firmware";

    pendingModule = "espefuse";
    pendingArgs = args;
    runModuleCommand("espefuse", args);
}

void MainWindow::handleEncryptionStepComplete()
{
    encryptionStepIndex++;

    if (encryptionStepIndex < pendingEncryptionSteps.size()) {
        appendLog("DEBUG: Next step: " + pendingEncryptionSteps[encryptionStepIndex], "gray");
    }

    if (encryptionStepIndex >= pendingEncryptionSteps.size()) {
        appendLog("✅ Flash encryption setup complete!", "green");
        appendLog("========================================", "yellow");
        isEncryptionConfigured = true;
        updateEncryptionStatusLabel(true);
        encryptionSetupInProgress = false;
        isFlashing = false;
        progressBar->setVisible(false);
        enableControls(true);

        cleanupEncryptedFile();
        cleanupTempDirectory();

        QMessageBox::information(this, "Encryption Setup Complete",
                                 "Flash encryption has been configured successfully!\n\n"
                                 "The encrypted firmware has been flashed.\n\n"
                                 "⚠️ IMPORTANT: Keep your key file safe!\n"
                                 "If you lose the key, the device will be permanently bricked.");
        return;
    }

    QString step = pendingEncryptionSteps[encryptionStepIndex];

    if (step == "burn_config") {
        QStringList args;
        args << "--port" << portComboBox->currentText();
        args << "--do-not-confirm";
        args << "burn-efuse";
        args << "FLASH_CRYPT_CONFIG";
        args << "0xF";

        appendLog("Step 2/4: Burning FLASH_CRYPT_CONFIG to 0xF...", "yellow");
        appendLog("⚠️ THIS IS IRREVERSIBLE!", "red");
        updateStatus("Configuring encryption...");
        progressBar->setValue(2);

        pendingModule = "espefuse";
        pendingArgs = args;
        runModuleCommand("espefuse", args);

    } else if (step == "burn_cnt") {
        QStringList args;
        args << "--port" << portComboBox->currentText();
        args << "--do-not-confirm";
        args << "burn-efuse";
        args << "FLASH_CRYPT_CNT";
        args << "1";

        appendLog("Step 3/4: Burning FLASH_CRYPT_CNT to 1 to enable encryption...", "yellow");
        appendLog("⚠️ THIS IS THE FINAL IRREVERSIBLE STEP!", "red");
        updateStatus("Enabling encryption...");
        progressBar->setValue(3);

        pendingModule = "espefuse";
        pendingArgs = args;
        runModuleCommand("espefuse", args);

    } else if (step == "encrypt_firmware") {
        appendLog("Step 4/4: Encrypting bootloader + partition + firmware (host-side)...", "yellow");
        updateStatus("Encrypting images...");
        progressBar->setValue(4);

        encryptFirmwareWithKey();
        return;

    } else if (step == "flash_encrypted") {
        appendLog("ℹ️ Legacy step 'flash_encrypted' reached — flashing directly.", "yellow");
        flashEncryptedFirmwareDirectly();
        return;
    }
}

QString MainWindow::getEncryptedFilePath(const QString &originalPath, const QString &suffix)
{
    QFileInfo fi(originalPath);
    return fi.absolutePath() + "/" + fi.baseName() + suffix + "." + fi.suffix();
}

QString MainWindow::ensureNoSpacePath(const QString &originalPath)
{
    if (originalPath.isEmpty() || !originalPath.contains(' ')) {
        return originalPath;
    }

    QString tempDir = QDir::tempPath() + "/esp32_flasher_tmp";
    QDir().mkpath(tempDir);

    QFileInfo fi(originalPath);
    QString safeName = fi.fileName();
    safeName.replace(' ', '_');
    QString tempPath = tempDir + "/" + safeName;

    if (QFile::exists(tempPath)) {
        QFile::remove(tempPath);
    }

    if (!QFile::copy(originalPath, tempPath)) {
        appendLog("⚠️ Failed to copy to temp path — falling back to original.", "yellow");
        return originalPath;
    }

    QFile::setPermissions(tempPath,
                          QFile::ReadOwner | QFile::WriteOwner | QFile::ReadUser | QFile::WriteUser);

    appendLog(QString("ℹ️ Path contained spaces. Using temp copy: %1").arg(tempPath), "gray");
    return tempPath;
}

void MainWindow::encryptFirmwareWithKey()
{
    encryptionFileQueue.clear();
    encryptionFileIndex = 0;

    if (!selectedBootloaderPath.isEmpty() && QFile::exists(selectedBootloaderPath)) {
        encryptionFileQueue.append(qMakePair(selectedBootloaderPath, quint32(bootloaderOffsetSpin->value())));
    }
    if (!selectedPartitionPath.isEmpty() && QFile::exists(selectedPartitionPath)) {
        encryptionFileQueue.append(qMakePair(selectedPartitionPath, quint32(partitionOffsetSpin->value())));
    }
    if (!selectedFirmwarePath.isEmpty() && QFile::exists(selectedFirmwarePath)) {
        encryptionFileQueue.append(qMakePair(selectedFirmwarePath, quint32(firmwareOffsetSpin->value())));
    }

    if (encryptionFileQueue.isEmpty()) {
        appendLog("❌ No files selected to encrypt!", "red");
        encryptionSetupInProgress = false;
        isFlashing = false;
        progressBar->setVisible(false);
        enableControls(true);
        return;
    }

    if (selectedKeyPath.isEmpty() || !QFile::exists(selectedKeyPath)) {
        appendLog("❌ No key file selected!", "red");
        encryptionSetupInProgress = false;
        isFlashing = false;
        progressBar->setVisible(false);
        enableControls(true);
        return;
    }

    appendLog("========================================", "yellow");
    appendLog("🔐 Host-side encryption of flash images", "yellow");
    appendLog(QString("Encrypting %1 file(s) with key: %2")
                  .arg(encryptionFileQueue.size())
                  .arg(QFileInfo(selectedKeyPath).fileName()), "gray");
    appendLog("========================================", "yellow");

    encryptedBootloaderPath.clear();
    encryptedPartitionPath.clear();
    encryptedFirmwarePath.clear();

    progressBar->setVisible(true);
    progressBar->setRange(0, encryptionFileQueue.size());
    progressBar->setValue(0);

    encryptNextFile();
}

void MainWindow::encryptNextFile()
{
    if (encryptionFileIndex >= encryptionFileQueue.size()) {
        appendLog("✅ All files encrypted successfully!", "green");
        appendLog("========================================", "green");
        appendLog("🔐 Flashing encrypted images...", "green");
        appendLog("========================================", "green");

        progressBar->setValue(encryptionFileQueue.size());

        QTimer::singleShot(300, this, [this]() {
            flashEncryptedFirmwareDirectly();
        });
        return;
    }

    QPair<QString, quint32> entry = encryptionFileQueue[encryptionFileIndex];
    QString sourcePath = entry.first;
    quint32 address = entry.second;
    QString targetPath = getEncryptedFilePath(sourcePath, "_encrypted");

    appendLog(QString("Encrypting (%1/%2): %3")
                  .arg(encryptionFileIndex + 1)
                  .arg(encryptionFileQueue.size())
                  .arg(QFileInfo(sourcePath).fileName()), "yellow");
    appendLog(QString("   Address: %1  →  Output: %2")
                  .arg(formatOffset(address), QFileInfo(targetPath).fileName()), "gray");

    // Same key + same image + same address always gives the same ciphertext,
    // so reuse it. This is what makes repeat flashing / batch runs fast.
    const QString cacheFinal = encryptedCacheFilePath(sourcePath, address);
    if (!cacheFinal.isEmpty() && QFile::exists(cacheFinal)) {
        appendLog(QString("♻️ Using cached encrypted image: %1").arg(QFileInfo(cacheFinal).fileName()), "green");
        acceptEncryptedOutput(sourcePath, cacheFinal);
        encryptionFileIndex++;
        progressBar->setValue(encryptionFileIndex);
        QTimer::singleShot(0, this, [this]() {
            encryptNextFile();
        });
        return;
    }

    // Guard against paths with spaces for espsecure too
    QString safeKeyPath = ensureNoSpacePath(selectedKeyPath);
    QString safeSourcePath = ensureNoSpacePath(sourcePath);

    QString safeTargetPath = targetPath;
    pendingEncryptCacheFinal.clear();
    if (!cacheFinal.isEmpty()) {
        // Write to a .partial file and rename on success, so an aborted run
        // never leaves a truncated image in the cache.
        QDir().mkpath(QFileInfo(cacheFinal).absolutePath());
        safeTargetPath = cacheFinal + ".partial";
        QFile::remove(safeTargetPath);
        pendingEncryptCacheFinal = cacheFinal;
    } else if (safeTargetPath.contains(' ')) {
        QFileInfo outFi(targetPath);
        QString tempDir = QDir::tempPath() + "/esp32_flasher_tmp";
        QDir().mkpath(tempDir);
        safeTargetPath = tempDir + "/" + outFi.fileName();
        safeTargetPath.replace(' ', '_');
    }

    QStringList args;
    args << "encrypt-flash-data";
    args << "--keyfile" << safeKeyPath;
    args << "--address" << QString::number(address);
    args << "--output" << safeTargetPath;
    args << safeSourcePath;

    pendingEncryptedOutputPath = safeTargetPath;
    pendingEncryptedSourcePath = sourcePath;   // keep original for identity mapping

    pendingModule = "espsecure_encrypt_file";
    pendingArgs = args;
    runModuleCommand("espsecure", args);
}

void MainWindow::acceptEncryptedOutput(const QString &sourcePath, const QString &outputPath)
{
    if (sourcePath == selectedBootloaderPath) {
        encryptedBootloaderPath = outputPath;
        appendLog("✅ Bootloader encrypted: " + QFileInfo(encryptedBootloaderPath).fileName(), "green");
    } else if (sourcePath == selectedPartitionPath) {
        encryptedPartitionPath = outputPath;
        appendLog("✅ Partition table encrypted: " + QFileInfo(encryptedPartitionPath).fileName(), "green");
    } else if (sourcePath == selectedFirmwarePath) {
        encryptedFirmwarePath = outputPath;
        appendLog("✅ Firmware encrypted: " + QFileInfo(encryptedFirmwarePath).fileName(), "green");
    } else {
        appendLog("⚠️ Encrypted output does not match any known source — assuming firmware.", "yellow");
        encryptedFirmwarePath = outputPath;
    }
}

// Cache lives in the per-user local data area. Returns empty (= caching off)
// if that path contains spaces, because espsecure arguments are not quoted.
QString MainWindow::encryptCacheDir() const
{
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    if (base.isEmpty() || base.contains(' ')) {
        return QString();
    }
    return base + "/esp32_flasher_encrypted";
}

// Cache key = SHA-256 over key file, address and image bytes. The key is only
// hashed, never stored, and the cached files are ciphertext.
QString MainWindow::encryptedCacheFilePath(const QString &sourcePath, quint32 address) const
{
    const QString dir = encryptCacheDir();
    if (dir.isEmpty() || selectedKeyPath.isEmpty()) {
        return QString();
    }

    QFile keyFile(selectedKeyPath);
    QFile srcFile(sourcePath);
    if (!keyFile.open(QIODevice::ReadOnly) || !srcFile.open(QIODevice::ReadOnly)) {
        return QString();
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayLiteral("esp32-flash-encrypt-cache-v1"));
    hash.addData(keyFile.readAll());
    hash.addData(QByteArray::number(qulonglong(address)));
    hash.addData(&srcFile);

    return dir + "/" + QString::fromLatin1(hash.result().toHex()) + ".bin";
}

// Batch runs with "Skip setup dialogs" ticked answer these questions automatically.
bool MainWindow::batchSkipsDialogs() const
{
    return batchRunActive && batchModeCheckBox->isChecked() && batchSkipDialogsCheckBox->isChecked();
}

// First-time encryption setup: asks (or auto-confirms in a skipping batch run), then runs it.
void MainWindow::askEncryptionSetup()
{
    bool proceed = batchSkipsDialogs();
    if (proceed) {
        appendLog("Batch: running first-time encryption setup (dialog skipped).", "yellow");
    } else {
        QMessageBox::StandardButton reply = QMessageBox::question(
            this,
            "Encryption Setup Required",
            "Flash encryption is not configured on this ESP32.\n\n"
            "The application will now perform a 4-step setup:\n"
            "1. Burn encryption key to eFuses (IRREVERSIBLE!)\n"
            "2. Burn FLASH_CRYPT_CONFIG to 0xF (IRREVERSIBLE!)\n"
            "3. Burn FLASH_CRYPT_CNT to 1 (IRREVERSIBLE!)\n"
            "4. Encrypt bootloader + partition + firmware on host,\n"
            "   then flash the encrypted images\n\n"
            "⚠️ WARNING: Steps 1-3 are a ONE-TIME operation!\n"
            "After burning, encryption is PERMANENT and cannot be undone.\n\n"
            "Keep your key file safe - losing it will brick the device!\n\n"
            "Do you want to proceed?",
            QMessageBox::Yes | QMessageBox::No
            );
        proceed = (reply == QMessageBox::Yes);
    }

    if (proceed) {
        performEncryptionSetup();
        return;
    }

    appendLog("Encryption setup declined.", "yellow");
    if (batchRunActive) {
        batchRunActive = false;
        appendLog("Batch board skipped.", "yellow");
        updateStatus("Batch: board skipped");
    }
}

void MainWindow::checkAndHandleKeyBurned()
{
    QMessageBox::StandardButton reply = batchSkipsDialogs() ? QMessageBox::Yes : QMessageBox::question(
        this,
        "Key Already Burned",
        "BLOCK1 is read-protected, which means a flash encryption key has already been burned.\n\n"
        "This is normal - the key is already in the eFuses.\n\n"
        "Do you want to skip key burning and proceed with encryption setup?\n"
        "This will:\n"
        "1. Burn FLASH_CRYPT_CONFIG to 0xF\n"
        "2. Burn FLASH_CRYPT_CNT to 1\n"
        "3. Encrypt your bootloader, partition table, and firmware (host-side)\n"
        "4. Flash the encrypted images\n\n"
        "⚠️ This is still IRREVERSIBLE!\n\n"
        "Proceed?",
        QMessageBox::Yes | QMessageBox::No
        );

    if (reply == QMessageBox::Yes) {
        keyBurnSkipped = true;
        pendingEncryptionSteps.removeAll("burn_key");
        encryptionStepIndex = -1;   // so ++ lands on index 0
        appendLog("DEBUG: After removing burn_key, steps remaining: " + pendingEncryptionSteps.join(", "), "gray");
        handleEncryptionStepComplete();
    } else {
        appendLog("Encryption setup cancelled by user.", "yellow");
        encryptionSetupInProgress = false;
        isFlashing = false;
        isCheckingEncryption = false;
        progressBar->setVisible(false);
        enableControls(true);
    }
}

void MainWindow::flashWithEncryption()
{
    appendLog("========================================", "green");
    appendLog("🔐 Flashing with Encryption", "green");
    appendLog("========================================", "green");

    if (isEncryptionConfigured) {
        appendLog("ℹ️ Encryption is configured. Encrypting images with key...", "gray");
        encryptFirmwareWithKey();
    } else {
        appendLog("ℹ️ First-time encryption setup. Running 4-step process...", "gray");
        performEncryptionSetup();
    }
}

void MainWindow::flashEncryptedFirmwareDirectly()
{
    appendLog("========================================", "green");
    appendLog("🔐 Flashing Encrypted Firmware", "green");
    appendLog("========================================", "green");

    // No separate reset: esptool's --before default-reset / --after hard-reset cover it.
    flashRetryCount = 0;

    QStringList args;
    args << "--chip" << "esp32";
    args << "--port" << portComboBox->currentText();
    args << "--baud" << QString::number(baudRateComboBox->currentData().toInt());
    args << "--before" << "default-reset";
    args << "--after" << "hard-reset";
    args << "write-flash";
    if (compressCheckBox->isChecked()) args << "-z";
    args << "--flash-mode" << getFlashMode();
    args << "--flash-freq" << getFlashFreq();
    args << "--flash-size" << getFlashSize();

    auto pickPath = [this](const QString &encryptedPath,
                           const QString &originalPath) -> QString {
        QString p = (!encryptedPath.isEmpty() && QFile::exists(encryptedPath))
        ? encryptedPath
        : originalPath;
        if (p.isEmpty()) return p;
        return ensureNoSpacePath(p);
    };

    if (!selectedBootloaderPath.isEmpty()) {
        QString flashPath = pickPath(encryptedBootloaderPath, selectedBootloaderPath);
        args << QString::number(bootloaderOffsetSpin->value());
        args << flashPath;
        appendLog(QString("Adding bootloader at %1: %2")
                      .arg(formatOffset(bootloaderOffsetSpin->value()),
                           QFileInfo(flashPath).fileName()),
                  encryptedBootloaderPath.isEmpty() ? "yellow" : "green");
    }

    if (!selectedPartitionPath.isEmpty()) {
        QString flashPath = pickPath(encryptedPartitionPath, selectedPartitionPath);
        args << QString::number(partitionOffsetSpin->value());
        args << flashPath;
        appendLog(QString("Adding partition table at %1: %2")
                      .arg(formatOffset(partitionOffsetSpin->value()),
                           QFileInfo(flashPath).fileName()),
                  encryptedPartitionPath.isEmpty() ? "yellow" : "green");
    }

    if (!selectedFirmwarePath.isEmpty()) {
        QString flashPath = pickPath(encryptedFirmwarePath, selectedFirmwarePath);
        args << QString::number(firmwareOffsetSpin->value());
        args << flashPath;
        appendLog(QString("Adding firmware at %1: %2")
                      .arg(formatOffset(firmwareOffsetSpin->value()),
                           QFileInfo(flashPath).fileName()),
                  encryptedFirmwarePath.isEmpty() ? "yellow" : "green");
    }

    appendLog(QString("Starting encrypted flash on port %1 at %2 baud...")
                  .arg(portComboBox->currentText())
                  .arg(baudRateComboBox->currentText()), "gray");
    appendLog(QString("Flash mode: %1, Freq: %2, Size: %3")
                  .arg(getFlashMode(), getFlashFreq(), getFlashSize()), "gray");
    updateStatus("Flashing with hardware encryption...");

    isFlashing = true;
    enableControls(false);

    progressBar->setVisible(true);
    progressBar->setRange(0, 0);

    flashingEncryptedImages = true;

    pendingModule = "esptool";
    pendingArgs = args;
    runModuleCommand("esptool", args);
}

QString MainWindow::getFlashMode()
{
    return "dio";
}

QString MainWindow::getFlashFreq()
{
    return "40m";
}

QString MainWindow::getFlashSize()
{
    if (flashSizeLabel->text().contains("8MB")) {
        return "8MB";
    } else if (flashSizeLabel->text().contains("16MB")) {
        return "16MB";
    } else if (flashSizeLabel->text().contains("4MB")) {
        return "4MB";
    } else if (flashSizeLabel->text().contains("2MB")) {
        return "2MB";
    }
    return "4MB";
}

void MainWindow::flashWithoutEncryption()
{
    appendLog("========================================", "gray");
    appendLog("📦 Flashing without Encryption", "gray");
    appendLog("========================================", "gray");

    // No separate reset: esptool's --before default-reset / --after hard-reset cover it.
    QStringList args;
    args << "--chip" << "esp32";
    args << "--port" << portComboBox->currentText();
    args << "--baud" << QString::number(baudRateComboBox->currentData().toInt());
    args << "--before" << "default-reset";
    args << "--after" << "hard-reset";
    args << "write-flash";
    if (compressCheckBox->isChecked()) args << "-z";
    args << "--flash-mode" << getFlashMode();
    args << "--flash-freq" << getFlashFreq();
    args << "--flash-size" << getFlashSize();

    if (!selectedBootloaderPath.isEmpty()) {
        QString p = ensureNoSpacePath(selectedBootloaderPath);
        args << QString::number(bootloaderOffsetSpin->value());
        args << p;
        appendLog(QString("Adding bootloader at offset %1: %2")
                      .arg(formatOffset(bootloaderOffsetSpin->value()),
                           QFileInfo(p).fileName()), "gray");
    }

    if (!selectedPartitionPath.isEmpty()) {
        QString p = ensureNoSpacePath(selectedPartitionPath);
        args << QString::number(partitionOffsetSpin->value());
        args << p;
        appendLog(QString("Adding partition table at offset %1: %2")
                      .arg(formatOffset(partitionOffsetSpin->value()),
                           QFileInfo(p).fileName()), "gray");
    }

    if (!selectedFirmwarePath.isEmpty()) {
        QString p = ensureNoSpacePath(selectedFirmwarePath);
        args << QString::number(firmwareOffsetSpin->value());
        args << p;
        appendLog(QString("Adding firmware at offset %1: %2")
                      .arg(formatOffset(firmwareOffsetSpin->value()),
                           QFileInfo(p).fileName()), "gray");
    }

    appendLog(QString("Starting flash on port %1 at %2 baud...")
                  .arg(portComboBox->currentText())
                  .arg(baudRateComboBox->currentText()));
    appendLog(QString("Flash mode: %1, Freq: %2, Size: %3")
                  .arg(getFlashMode(), getFlashFreq(), getFlashSize()), "gray");
    updateStatus("Flashing...");

    isFlashing = true;
    enableControls(false);

    progressBar->setVisible(true);
    progressBar->setRange(0, 0);

    flashingEncryptedImages = false;

    pendingModule = "esptool";
    pendingArgs = args;
    runModuleCommand("esptool", args);
}

void MainWindow::resetESP32()
{
    if (portComboBox->currentIndex() < 0) {
        appendLog("❌ No ESP32 device detected to reset!", "red");
        return;
    }

    appendLog(QString("🔄 Resetting ESP32 on port %1...").arg(portComboBox->currentText()), "gray");

    QStringList args;
    args << "--port" << portComboBox->currentText();
    args << "chip-id";

    QProcess *resetProcess = new QProcess(this);
    connect(resetProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            [resetProcess](int exitCode, QProcess::ExitStatus exitStatus) {
                Q_UNUSED(exitCode);
                Q_UNUSED(exitStatus);
                resetProcess->deleteLater();
            });

    QString python = getPythonPath();
    QStringList fullArgs;
    fullArgs << "-m" << "esptool" << args;

    resetProcess->start(python, fullArgs);
    resetProcess->waitForFinished(3000);
    appendLog("✅ Reset complete", "gray");
}

void MainWindow::onEraseFlash()
{
    if (isFlashing || encryptionSetupInProgress || isBurningFuses) {
        return;
    }

    logTextEdit->clear();
    appendLog("========================================", "gray");
    appendLog("🗑️ Starting Erase Flash Operation", "gray");
    appendLog("========================================", "gray");

    if (isEncryptionConfigured) {
        appendLog("⚠️ WARNING: Encryption is configured on this device!", "red");
        QMessageBox::warning(this, "Encryption is Permanent",
                             "Flash encryption is configured on this device.\n\n"
                             "⚠️ WARNING: The encryption eFuses have been burned.\n"
                             "This is PERMANENT and CANNOT be undone!\n\n"
                             "Erasing the flash will make the device UNBOOTABLE\n"
                             "until you flash encrypted firmware with the correct key.\n\n");
    }

    QString message = "This will erase the entire flash memory.\n\n";
    if (isEncryptionConfigured) {
        message += "⚠️ Encryption is ENABLED. After erasing, you MUST flash encrypted firmware with the correct key!";
    } else {
        message += "ℹ️ Encryption is NOT configured. This is safe to do.";
    }
    message += "\n\nDo you want to continue?";

    QMessageBox::StandardButton reply = QMessageBox::question(
        this,
        "Erase Flash",
        message,
        QMessageBox::Yes | QMessageBox::No
        );

    if (reply != QMessageBox::Yes) {
        appendLog("ℹ️ Erase operation cancelled by user.", "yellow");
        return;
    }

    if (portComboBox->currentIndex() < 0) {
        appendLog("❌ Error: No ESP32 device detected!", "red");
        QMessageBox::warning(this, "Error", "No ESP32 device detected!");
        return;
    }

    QStringList args;
    args << "--port" << portComboBox->currentText();
    args << "--baud" << QString::number(baudRateComboBox->currentData().toInt());
    args << "erase-flash";

    if (isEncryptionConfigured) {
        appendLog("🔑 Erasing encrypted flash...", "yellow");
        appendLog("⚠️ Device will be unbootable until encrypted firmware is flashed!", "red");
    } else {
        appendLog("🧹 Erasing flash memory...", "yellow");
        appendLog("ℹ️ Flash will be erased. You can flash new firmware.", "gray");
    }

    updateStatus("Erasing flash...");
    enableControls(false);
    isFlashing = true;
    progressBar->setVisible(true);
    progressBar->setRange(0, 0);

    flashingEncryptedImages = false;

    pendingModule = "esptool";
    pendingArgs = args;
    runModuleCommand("esptool", args);
}

void MainWindow::onReadFuseStatus()
{
    if (portComboBox->currentIndex() < 0) {
        QMessageBox::warning(this, "Error", "No ESP32 device detected!");
        return;
    }

    appendLog("Reading fuse status...", "gray");

    QStringList args;
    args << "--port" << portComboBox->currentText();
    args << "summary";

    pendingModule = "espefuse_status";
    pendingArgs = args;
    runModuleCommand("espefuse", args);
}

void MainWindow::onBurnSecurityFuses()
{
    if (portComboBox->currentIndex() < 0) {
        QMessageBox::warning(this, "Error", "No ESP32 device detected!");
        return;
    }

    if (isBurningFuses) {
        return;
    }

    if (!uartDownloadDisCheckBox->isChecked() &&
        !jtagDisableCheckBox->isChecked() &&
        !disableDlEncryptCheckBox->isChecked() &&
        !disableDlDecryptCheckBox->isChecked() &&
        !disableCacheCheckBox->isChecked() &&
        !consoleDebugDisableCheckBox->isChecked()) {
        QMessageBox::warning(this, "Error", "Please select at least one fuse to burn!");
        return;
    }

    QStringList fusesToBurn;
    if (uartDownloadDisCheckBox->isChecked()) fusesToBurn << "UART_DOWNLOAD_DIS";
    if (jtagDisableCheckBox->isChecked()) fusesToBurn << "JTAG_DISABLE";
    if (disableDlEncryptCheckBox->isChecked()) fusesToBurn << "DISABLE_DL_ENCRYPT";
    if (disableDlDecryptCheckBox->isChecked()) fusesToBurn << "DISABLE_DL_DECRYPT";
    if (disableCacheCheckBox->isChecked()) fusesToBurn << "DIS_CACHE";
    if (consoleDebugDisableCheckBox->isChecked()) fusesToBurn << "CONSOLE_DEBUG_DISABLE";

    QString fuseList = fusesToBurn.join("\n• ");
    QString message = "⚠️ DANGER: You are about to burn the following fuses:\n\n• " + fuseList +
                      "\n\nThis operation is PERMANENT and IRREVERSIBLE!\n\n" +
                      "After burning these fuses:\n" +
                      "• The features will be permanently disabled\n" +
                      "• The ESP32 will be permanently locked\n" +
                      "• These changes CANNOT be undone\n\n" +
                      "Are you absolutely sure you want to proceed?";

    QMessageBox::StandardButton reply = QMessageBox::question(
        this,
        "⚠️ Burn Fuses - IRREVERSIBLE!",
        message,
        QMessageBox::Yes | QMessageBox::No
        );

    if (reply != QMessageBox::Yes) {
        return;
    }

    QMessageBox::StandardButton reply2 = QMessageBox::question(
        this,
        "⚠️ FINAL CONFIRMATION - IRREVERSIBLE!",
        "This is your LAST CHANCE.\n\n"
        "Burning these fuses is PERMANENT and CANNOT BE UNDONE.\n\n"
        "The ESP32 will be permanently modified.\n\n"
        "Are you sure?",
        QMessageBox::Yes | QMessageBox::No
        );

    if (reply2 != QMessageBox::Yes) {
        return;
    }

    burnSecurityFuses();
}

void MainWindow::burnSecurityFuses()
{
    fuseBurnQueue.clear();
    if (uartDownloadDisCheckBox->isChecked()) fuseBurnQueue << "UART_DOWNLOAD_DIS";
    if (jtagDisableCheckBox->isChecked()) fuseBurnQueue << "JTAG_DISABLE";
    if (disableDlEncryptCheckBox->isChecked()) fuseBurnQueue << "DISABLE_DL_ENCRYPT";
    if (disableDlDecryptCheckBox->isChecked()) fuseBurnQueue << "DISABLE_DL_DECRYPT";
    if (disableCacheCheckBox->isChecked()) fuseBurnQueue << "DIS_CACHE";
    if (consoleDebugDisableCheckBox->isChecked()) fuseBurnQueue << "CONSOLE_DEBUG_DISABLE";

    fuseBurnIndex = 0;
    isBurningFuses = true;
    burnNextFuse();
}

void MainWindow::burnNextFuse()
{
    if (fuseBurnIndex >= fuseBurnQueue.size()) {
        appendLog("✅ All selected fuses burned successfully!", "green");
        isBurningFuses = false;
        fuseBurnQueue.clear();
        enableControls(true);
        onReadFuseStatus();
        return;
    }

    QString fuseName = fuseBurnQueue[fuseBurnIndex];
    fuseBurnIndex++;

    appendLog("========================================", "red");
    appendLog("🔥 Burning fuse: " + fuseName, "red");
    appendLog("⚠️ THIS IS IRREVERSIBLE!", "red");
    appendLog("========================================", "red");

    QStringList args;
    args << "--port" << portComboBox->currentText();
    args << "--do-not-confirm";
    args << "burn-efuse";
    args << fuseName;

    pendingModule = "espefuse";
    pendingArgs = args;
    runModuleCommand("espefuse", args);
}

void MainWindow::onPortDetected(const SimplePortInfo &port)
{
    QString portName = port.portName;
    QString description = port.description;

    // Non-ESP serial devices are listed but never probed with esptool.
    if (!isLikelyEspPort(port)) {
        if (portComboBox->findText(portName) < 0) {
            portComboBox->addItem(portName);
        }
        return;
    }

    // Never disturb a running operation: runModuleCommand() would kill it.
    if (isBusy()) {
        if (portComboBox->findText(portName) < 0) {
            portComboBox->addItem(portName);
        }
        appendLog(QString("ℹ️ %1 appeared while an operation is running. Press Refresh when it is idle.")
                      .arg(portName), "yellow");
        return;
    }

    QString vidPid = (port.hasVendorIdentifier && port.hasProductIdentifier)
                         ? QString("%1:%2")
                               .arg(port.vendorIdentifier, 4, 16, QChar('0'))
                               .arg(port.productIdentifier, 4, 16, QChar('0'))
                         : QString("unknown");

    commandQueue.clear();
    commandQueueIndex = 0;
    commandQueueRunning = false;
    chipQueueFailed = false;
    batchPendingStart = batchModeCheckBox->isChecked();

    int index = portComboBox->findText(portName);
    if (index < 0) {
        portComboBox->addItem(portName);
        portComboBox->setCurrentIndex(portComboBox->count() - 1);
    } else {
        portComboBox->setCurrentIndex(index);
    }

    currentPort = portName;
    portStatusLabel->setText(QString("🟢 ESP32 detected on %1 (%2)").arg(portName, description));
    portStatusLabel->setStyleSheet("font-weight: bold; color: green;");

    appendLog(QString("ESP32 detected: %1 (%2) VID:PID=%3")
                  .arg(portName, description, vidPid), "green");

    chipModelLabel->setText("Model: Reading...");
    chipRevisionLabel->setText("Revision: Reading...");
    chipCoresLabel->setText("Cores: Reading...");
    chipFeaturesLabel->setText("Features: Reading...");
    chipMacLabel->setText("MAC Address: Reading...");
    flashSizeLabel->setText("Flash Size: Reading...");
    encryptionStatusLabel->setText("🔓 Encryption: Checking...");
    encryptionStatusLabel->setStyleSheet("color: #ffd43b; font-weight: bold;");
    chipInfoReceived = false;
    flashSizeReceived = false;

    isEncryptionConfigured = false;
    isFirstEncryptionCheck = true;

    // Detection is the chip probe: flash-id decides whether a board answers,
    // and only then is the rest of the chip information (summary) read.
    probeFailureLogged = false;
    portProbeActive = true;
    chipPollTimer->stop();
    commandQueue.clear();
    commandQueue << "flash-id" << "summary";
    commandQueueIndex = 0;
    commandQueueRunning = true;

    executeNextCommand();

    updateFlashButton();
}

void MainWindow::onPortRemoved(const QString &portName)
{
    int index = portComboBox->findText(portName);
    if (index < 0) {
        return;   // never listed, nothing to do
    }
    portComboBox->removeItem(index);
    batchPendingStart = false;

    if (portComboBox->count() == 0) {
        portStatusLabel->setText("🔴 No ESP32 detected");
        portStatusLabel->setStyleSheet("font-weight: bold; color: red;");
        chipModelLabel->setText("Model: --");
        chipRevisionLabel->setText("Revision: --");
        chipCoresLabel->setText("Cores: --");
        chipFeaturesLabel->setText("Features: --");
        chipMacLabel->setText("MAC Address: --");
        flashSizeLabel->setText("Flash Size: --");
        encryptionStatusLabel->setText("🔓 Encryption: Disabled");
        encryptionStatusLabel->setStyleSheet("color: #ff6b6b; font-weight: bold;");
        chipInfoReceived = false;
        flashSizeReceived = false;
        // Don't touch a flash in progress; an idle/detection queue can be dropped.
        if (!isFlashing && !encryptionSetupInProgress && !isBurningFuses) {
            commandQueueRunning = false;
            commandQueue.clear();
            commandQueueIndex = 0;
        }
    }

    appendLog(QString("ESP32 disconnected: %1").arg(portName), "red");
    updateChipPolling();
    updateFlashButton();
}

void MainWindow::checkEncryptionStatus()
{
    // intentionally empty - encryption is checked via the command queue
}

QString MainWindow::sanitizeEspOutput(const QString &raw)
{
    QString out = raw;

    static const QRegularExpression ansiRegex(
        QStringLiteral("\\x1B\\[[0-9;?]*[ -/]*[@-~]"));
    out.remove(ansiRegex);

    out.replace(QRegularExpression(QStringLiteral("\\r(?!\\n)")),
                QStringLiteral("\n"));
    out.replace("\r\n", "\n");

    return out;
}

void MainWindow::onProcessOutput()
{
    if (!esptoolProcess) return;

    QByteArray data = esptoolProcess->readAllStandardOutput();
    QString chunk = sanitizeEspOutput(QString::fromUtf8(data));
    processOutputBuffer += chunk;

    if (pendingModule == "batch_probe") {
        return;   // probe output is parsed on exit, not logged
    }

    if (pendingModule == "esptool_flashid") {
        parseChipInfo(processOutputBuffer);
        parseFlashSize(processOutputBuffer);

        if (chipModelLabel->text() != "Model: Reading..." &&
            chipModelLabel->text() != "Model: --") {
            chipInfoReceived = true;
            appendLog("✅ Chip information received", "green");
        }
    }

    if (pendingModule == "espefuse_summary") {
        parseEncryptionStatus(processOutputBuffer);
        isCheckingEncryption = false;
        isFirstEncryptionCheck = false;
    }

    if (pendingModule == "espefuse_status") {
        parseFuseStatus(processOutputBuffer);
        parseEncryptionStatus(processOutputBuffer);
    }

    const bool quietProbe = portProbeActive && pendingModule == "esptool_flashid";
    if (!quietProbe && (pendingModule != "espefuse_summary" || isFirstEncryptionCheck)) {
        const QString collapsed = collapseProgressLines(chunk);
        if (!collapsed.isEmpty()) {
            appendLog(collapsed);
        }
    }
}

void MainWindow::onProcessError()
{
    if (!esptoolProcess) return;

    QByteArray data = esptoolProcess->readAllStandardError();
    QString error = sanitizeEspOutput(QString::fromUtf8(data));
    if (pendingModule == "batch_probe") {
        processOutputBuffer += error;   // keep it for the exit handler, but don't log every poll
        return;
    }
    if (portProbeActive && pendingModule == "esptool_flashid") {
        processOutputBuffer += error;   // an empty port is expected: the exit handler reports it once
        return;
    }
    appendLog("Error: " + error, "red");

    bool keyAlreadyBurned =
        error.contains("BLOCK1 is read-protected", Qt::CaseInsensitive) ||
        error.contains("already burned", Qt::CaseInsensitive) ||
        (error.contains("BLOCK1", Qt::CaseInsensitive) &&
         error.contains("read-protected", Qt::CaseInsensitive));

    if (keyAlreadyBurned) {
        if (encryptionSetupInProgress &&
            pendingModule == "espefuse" &&
            pendingArgs.contains("burn-key")) {
            if (!handlingKeyBurned) {
                handlingKeyBurned = true;
                appendLog("ℹ️ Key appears to be already burned in BLOCK1. Will handle after process exits.", "yellow");
            }
        } else {
            QMessageBox::information(this, "Key Already Burned",
                                     "BLOCK1 is read-protected, which means a flash encryption key has already been burned.\n\n"
                                     "This is normal if encryption is already configured or a key was previously burned.\n"
                                     "You can proceed with enabling encryption and flashing encrypted firmware.");
        }
        return;
    }

    if (error.contains("Deprecated", Qt::CaseInsensitive)) {
        return;
    }

    if (error.contains("Wrong flash encryption key", Qt::CaseInsensitive) ||
        error.contains("Flash encryption key mismatch", Qt::CaseInsensitive) ||
        error.contains("MAC mismatch", Qt::CaseInsensitive)) {
        QMessageBox::critical(this, "Wrong Encryption Key",
                              "esptool reported a flash encryption key mismatch.\n\n"
                              "The selected key does not match the key burned into this device's eFuses. "
                              "Select the correct key file and try again.");
    }
}

void MainWindow::updateProgress()
{
    // intentionally empty
}

void MainWindow::onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    bool success = (exitStatus == QProcess::NormalExit && exitCode == 0);

    if (pendingModule == "batch_probe") {
        handleBatchProbeResult(success);
        return;
    }

    bool wasEncryptionCheck = (pendingModule == "espefuse_summary");
    bool wasFuseStatus = (pendingModule == "espefuse_status");
    bool wasFlashId = (pendingModule == "esptool_flashid");
    bool wasErase = (pendingModule == "esptool" && pendingArgs.contains("erase-flash"));
    bool wasKeyBurn = (pendingModule == "espefuse" && pendingArgs.contains("burn-key"));
    bool wasKeyGen = (pendingModule == "espsecure" &&
                      (pendingArgs.contains("generate-flash-encryption-key") ||
                       pendingArgs.contains("generate_flash_encryption_key")));
    bool wasEncryptFile = (pendingModule == "espsecure_encrypt_file");

    bool wasFlashEncrypted = (pendingModule == "esptool" && flashingEncryptedImages);
    flashingEncryptedImages = false;

    bool wasNormalFlash = (pendingModule == "esptool" &&
                           !pendingArgs.contains("erase-flash") &&
                           !pendingArgs.contains("flash-id") &&
                           !wasFlashEncrypted &&
                           pendingArgs.contains("write-flash"));

    bool wasFuseBurn = (pendingModule == "espefuse" && pendingArgs.contains("burn-efuse") &&
                        (pendingArgs.contains("UART_DOWNLOAD_DIS") ||
                         pendingArgs.contains("JTAG_DISABLE") ||
                         pendingArgs.contains("DISABLE_DL_ENCRYPT") ||
                         pendingArgs.contains("DISABLE_DL_DECRYPT") ||
                         pendingArgs.contains("DIS_CACHE") ||
                         pendingArgs.contains("CONSOLE_DEBUG_DISABLE")));
    bool wasFailedFlash = (pendingModule == "esptool" && pendingArgs.contains("write-flash") && !success);

    bool wasPreFlashCheck = wasEncryptionCheck &&
                            pendingEncryptionSteps.contains("pre_flash_check");

    // ===== Pre-flash encryption check =====
    if (wasPreFlashCheck) {
        // The queue is finished here (flash path never reaches its end), so clear the flag.
        commandQueueRunning = false;
        // Manual flashes count toward the batch counters too (when batch mode is on).
        // Only the actual flash start counts; first-time setup does not.
        auto armBatchCount = [this]() {
            if (batchModeCheckBox->isChecked() && !batchRunActive) {
                batchRunActive = true;
                batchMac = currentBoardMac();
                if (batchMac.isEmpty()) batchMac = "unknown MAC";
            }
        };

        if (!encryptFlashCheckBox->isChecked()) {
            armBatchCount();
            flashWithoutEncryption();
            return;
        } else {
            pendingEncryptionSteps.removeAll("pre_flash_check");
            isFirstEncryptionCheck = false;

            if (isEncryptionConfigured) {
                appendLog("✅ Encryption is configured. Encrypting images then flashing.", "green");
                QTimer::singleShot(300, this, [this, armBatchCount]() {
                    armBatchCount();
                    flashWithEncryption();
                });
            } else {
                appendLog("ℹ️ Encryption is not configured. Showing setup warning...", "yellow");
                askEncryptionSetup();
            }

            return;
        }
    }

    // ===== Per-file host-side encryption =====
    if (wasEncryptFile) {
        if (success) {
            if (!pendingEncryptCacheFinal.isEmpty()) {
                QFile::remove(pendingEncryptCacheFinal);
                if (QFile::rename(pendingEncryptedOutputPath, pendingEncryptCacheFinal)) {
                    pendingEncryptedOutputPath = pendingEncryptCacheFinal;
                }
                pendingEncryptCacheFinal.clear();
            }
            acceptEncryptedOutput(pendingEncryptedSourcePath, pendingEncryptedOutputPath);

            encryptionFileIndex++;
            progressBar->setValue(encryptionFileIndex);

            QTimer::singleShot(200, this, [this]() {
                encryptNextFile();
            });
            return;
        } else {
            appendLog("❌ Failed to encrypt: " + QFileInfo(pendingEncryptedSourcePath).fileName(), "red");
            if (!pendingEncryptCacheFinal.isEmpty()) {
                QFile::remove(pendingEncryptedOutputPath);
                pendingEncryptCacheFinal.clear();
            }
            encryptionSetupInProgress = false;
            isFlashing = false;
            progressBar->setVisible(false);
            cleanupEncryptedFile();
            cleanupTempDirectory();
            enableControls(true);

            QMessageBox::critical(this, "Encryption Failed",
                                  "Failed to encrypt one of the selected images.\n\n"
                                  "Check that the key file is a valid 32-byte flash encryption key.");

            return;
        }
    }

    // ===== Failed flash with retry =====
    if (wasFailedFlash && flashRetryCount < MAX_FLASH_RETRIES) {
        flashRetryCount++;
        appendLog(QString("⚠️ Flash failed (attempt %1 of %3). Retrying in 2 seconds...")
                      .arg(flashRetryCount).arg(MAX_FLASH_RETRIES), "yellow");
        appendLog("💡 Make sure the port is not being used by another application (serial monitor, etc.)", "gray");


        QTimer::singleShot(2000, this, [this]() {
            if (isEncryptionConfigured) {
                flashEncryptedFirmwareDirectly();
            } else if (encryptFlashCheckBox->isChecked()) {
                flashWithEncryption();
            } else {
                flashWithoutEncryption();
            }
        });
        return;
    }

    // ===== Key generation =====
    if (wasKeyGen && success) {
        appendLog("✅ Key generated successfully!", "green");
        if (!pendingKeyPath.isEmpty() && QFile::exists(pendingKeyPath)) {
            selectedKeyPath = pendingKeyPath;
            keyFileEdit->setText(pendingKeyPath);
            appendLog("✅ Key ready to use: " + pendingKeyPath, "green");
            pendingKeyPath.clear();
            updateFlashButton();
        } else {
            appendLog("⚠️ Key file not found at: " + pendingKeyPath, "yellow");
            keyFileEdit->clear();
            selectedKeyPath.clear();
        }

        enableControls(true);
        return;
    }

    // ===== Encryption setup in progress =====
    if (encryptionSetupInProgress) {
        if (success) {
            if (wasFlashEncrypted) {
                appendLog("✅ Encrypted firmware flashed successfully!", "green");
                isEncryptionConfigured = true;
                isFirstEncryptionCheck = false;
                updateEncryptionStatusLabel(true);
                encryptionSetupInProgress = false;
                isFlashing = false;
                progressBar->setVisible(false);
                cleanupEncryptedFile();
                cleanupTempDirectory();
                flashRetryCount = 0;

                appendLog("🔄 Encryption setup complete!", "green");
                appendLog("⚠️ IMPORTANT: Keep your key file safe! You'll need it for future flashes.", "yellow");

                // A batch board that went through setup and flashed is a PASS.
                const bool silentSetup = batchSkipsDialogs();
                finishBatchBoard(true);

                pendingModule.clear();
                pendingArgs.clear();

                // Reset the chip first, then optionally burn fuses, THEN show success dialog.
                QTimer::singleShot(500, this, [this, silentSetup]() {
                    // esptool already hard-reset the chip after write-flash.
                    appendLog("✅ ESP32 should boot normally.", "green");

                    // Check if any security fuses were selected alongside encryption
                    bool anyFusesSelected =
                        uartDownloadDisCheckBox->isChecked() ||
                        jtagDisableCheckBox->isChecked() ||
                        disableDlEncryptCheckBox->isChecked() ||
                        disableDlDecryptCheckBox->isChecked() ||
                        disableCacheCheckBox->isChecked() ||
                        consoleDebugDisableCheckBox->isChecked();

                    if (anyFusesSelected) {
                        appendLog("========================================", "yellow");
                        appendLog("🔥 Proceeding to burn selected security fuses...", "yellow");
                        appendLog("========================================", "yellow");

                        // Mark that we should show the success dialog after fuse burning completes
                        pendingEncryptionSuccessDialog = true;

                        // burnSecurityFuses() will run its own pre-checks (it usually
                        // needs the user to confirm, but the confirmations already
                        // happened via the checkbox selection flow).
                        burnSecurityFuses();
                    } else {
                        // No fuses selected — show the dialog right away (unless skipped in batch)
                        if (silentSetup) {
                            appendLog("✅ Encryption setup complete (dialog skipped).", "green");
                        } else {
                            QMessageBox::information(this, "Encryption Setup Complete",
                                                     "Flash encryption has been configured successfully!\n\n"
                                                     "The encrypted bootloader, partition table and firmware\n"
                                                     "have been flashed.\n\n"
                                                     "⚠️ IMPORTANT: Keep your key file safe!\n"
                                                     "If you lose the key, the device will be permanently bricked.");
                        }

                        enableControls(true);
                    }
                });

                return;
            } else {
                QTimer::singleShot(300, this, [this]() {
                    handleEncryptionStepComplete();
                });
                return;
            }
        } else {
            if (wasKeyBurn) {
                handlingKeyBurned = false;
                if (!keyBurnSkipped) {
                    appendLog("❌ Key burning failed. Checking if key is already burned...", "yellow");
                    checkAndHandleKeyBurned();
                } else {
                    appendLog("❌ Encryption setup failed (key burn step)!", "red");
                    encryptionSetupInProgress = false;
                    isFlashing = false;
                    isCheckingEncryption = false;
                    progressBar->setVisible(false);
                    cleanupEncryptedFile();
                    cleanupTempDirectory();
                    flashRetryCount = 0;

                    QMessageBox::critical(this, "Encryption Setup Failed",
                                          "Failed to configure flash encryption.\n\n"
                                          "Check the log for details.");
                    enableControls(true);
                }
            } else if (wasEncryptFile) {
                appendLog("❌ Firmware encryption failed!", "red");
                encryptionSetupInProgress = false;
                isFlashing = false;
                progressBar->setVisible(false);
                cleanupEncryptedFile();
                cleanupTempDirectory();
                flashRetryCount = 0;

                QMessageBox::critical(this, "Encryption Failed",
                                      "Failed to encrypt firmware.\n\n"
                                      "Check that the key file is valid (32 bytes).");
                enableControls(true);
            } else if (wasFlashEncrypted) {
                appendLog("❌ Failed to flash encrypted firmware!", "red");
                encryptionSetupInProgress = false;
                isFlashing = false;
                progressBar->setVisible(false);
                cleanupEncryptedFile();
                cleanupTempDirectory();
                flashRetryCount = 0;

                QMessageBox::critical(this, "Flash Failed",
                                      "Failed to flash encrypted firmware.\n\n"
                                      "Check the connection and try again.");
                enableControls(true);
            } else {
                appendLog("❌ Encryption setup failed!", "red");
                encryptionSetupInProgress = false;
                isFlashing = false;
                isCheckingEncryption = false;
                progressBar->setVisible(false);
                cleanupEncryptedFile();
                cleanupTempDirectory();
                flashRetryCount = 0;

                QMessageBox::critical(this, "Encryption Setup Failed",
                                      "Failed to configure flash encryption.\n\n"
                                      "Check the log for details.\n"
                                      "Make sure:\n"
                                      "- ESP32 is properly connected\n"
                                      "- Key file is valid (32 bytes)");
                enableControls(true);
            }
        }
        return;
    }

    // ===== Fuse burning =====
    if (isBurningFuses && wasFuseBurn) {
        if (success) {
            QString fuseName = pendingArgs[pendingArgs.size() - 1];
            appendLog("✅ Fuse " + fuseName + " burned successfully!", "green");
            QTimer::singleShot(300, this, [this]() {
                burnNextFuse();
            });
        } else {
            appendLog("❌ Failed to burn fuse!", "red");
            isBurningFuses = false;
            fuseBurnQueue.clear();
            enableControls(true);
            flashRetryCount = 0;

            QMessageBox::critical(this, "Fuse Burn Failed",
                                  "Failed to burn the selected fuse.\n\n"
                                  "Check the log for details.");
        }
        return;
    }

    // ===== Regular operations completion =====
    progressBar->setVisible(false);
    isFlashing = false;
    pendingModule.clear();
    pendingArgs.clear();

    if (wasEncryptionCheck || wasFuseStatus) {
        isFirstEncryptionCheck = false;
    }

    if (!success && (wasFlashId || wasEncryptionCheck)) {
        chipQueueFailed = true;
    }

    // The flash-id of a presence probe decides whether a chip is there at all.
    const bool wasProbe = wasFlashId && portProbeActive;
    if (wasProbe) {
        portProbeActive = false;
        if (success) {
            probeFailureLogged = false;
            chipInfoReceived = true;   // a chip answered: stop probing, the info is shown
            portStatusLabel->setText(QString("🟢 ESP32 detected on %1").arg(portComboBox->currentText()));
            portStatusLabel->setStyleSheet("font-weight: bold; color: green;");
        } else {
            // Nothing answered: drop the rest of the queue (no summary), show it once, keep polling.
            commandQueue.clear();
            commandQueueIndex = 0;
            commandQueueRunning = false;
            chipQueueFailed = true;
            showNoChipDetected();
        }
        updateChipPolling();
    }

    if (success) {
        updateStatus("Completed Successfully");

        if (!wasEncryptionCheck && !wasFuseStatus) {
            appendLog("✅ Operation completed successfully!", "green");
        }

        if (wasErase) {
            appendLog("Flash erased successfully.", "green");
            if (isEncryptionConfigured) {
                appendLog("⚠️ Device is now unbootable. You must flash encrypted firmware with the correct key!", "red");
            } else {
                appendLog("ℹ️ Device is now blank. You can flash new firmware.", "green");
            }
        }

        if (wasNormalFlash || wasFlashEncrypted) {
            flashRetryCount = 0;

            if (isEncryptionConfigured) {
                appendLog("ℹ️ Flash completed.", "gray");

                if (wasFlashEncrypted) {
                    cleanupEncryptedFile();
                    cleanupTempDirectory();
                }

                QTimer::singleShot(500, this, [this]() {
                    if (uartDownloadDisCheckBox->isChecked() ||
                        jtagDisableCheckBox->isChecked() ||
                        disableDlEncryptCheckBox->isChecked() ||
                        disableDlDecryptCheckBox->isChecked() ||
                        disableCacheCheckBox->isChecked() ||
                        consoleDebugDisableCheckBox->isChecked()) {

                        burnSecurityFuses();
                    }
                });
            }
        }

        if (wasFuseStatus) {
            appendLog("✅ Fuse status updated", "gray");
            resetESP32();
        }

        eraseFlashBtn->setEnabled(true);
    } else if (!wasProbe) {   // a silent probe with no chip is reported by showNoChipDetected()
        updateStatus("Failed");
        if (!wasEncryptionCheck && !wasFuseStatus) {
            appendLog("❌ Operation failed with exit code: " + QString::number(exitCode), "red");
        }
        if (wasEncryptionCheck) {
            appendLog("Failed to read encryption status. Check connection.", "yellow");
        }
        if (wasFuseStatus) {
            appendLog("Failed to read fuse status. Check connection.", "yellow");
        }
    }

    if (wasNormalFlash || wasFlashEncrypted) {
        finishBatchBoard(success);   // no-op unless this flash was batch-started
    }

    if (commandQueueRunning && (wasFlashId || wasEncryptionCheck)) {
        QTimer::singleShot(500, this, &MainWindow::executeNextCommand);
    } else {
        enableControls(true);
    }
}

void MainWindow::appendLog(const QString &message, const QString &color)
{
    QString timestamp = QDateTime::currentDateTime().toString("hh:mm:ss");
    QString colorHex;

    if (color == "red") {
        colorHex = "#ff6b6b";
    } else if (color == "green") {
        colorHex = "#51cf66";
    } else if (color == "yellow") {
        colorHex = "#ffd43b";
    } else if (color == "gray") {
        colorHex = "#868e96";
    } else {
        colorHex = "#d4d4d4";
    }

    QTextCursor cursor = logTextEdit->textCursor();
    cursor.movePosition(QTextCursor::End);

    QString prefixHtml = QString("<span style='color: %1;'>[%2] </span>")
                             .arg(colorHex, timestamp.toHtmlEscaped());
    cursor.insertHtml(prefixHtml);

    QTextCharFormat fmt;
    fmt.setForeground(QColor(colorHex));
    cursor.setCharFormat(fmt);
    cursor.insertText(message);

    cursor.insertBlock();

    logTextEdit->setTextCursor(cursor);
    logTextEdit->verticalScrollBar()->setValue(
        logTextEdit->verticalScrollBar()->maximum()
        );
}

void MainWindow::runModuleCommand(const QString &module, const QStringList &args)
{
    if (esptoolProcess) {
        esptoolProcess->disconnect();
        if (esptoolProcess->state() == QProcess::Running) {
            esptoolProcess->terminate();
            if (!esptoolProcess->waitForFinished(2000)) {
                esptoolProcess->kill();
                esptoolProcess->waitForFinished(1000);
            }
        }

        esptoolProcess->deleteLater();
        esptoolProcess = nullptr;
    }

    processOutputBuffer.clear();

    esptoolProcess = new QProcess(this);
    connect(esptoolProcess, &QProcess::readyReadStandardOutput,
            this, &MainWindow::onProcessOutput);
    connect(esptoolProcess, &QProcess::readyReadStandardError,
            this, &MainWindow::onProcessError);
    connect(esptoolProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, &MainWindow::onProcessFinished);

    QString python = getPythonPath();
    if (python.isEmpty()) {
        appendLog("❌ Python not found!", "red");
        QMessageBox::critical(this, "Python Not Found",
                              "Python is not installed or not in PATH.\n\n"
                              "Please install Python 3.8+ from:\n"
                              "https://www.python.org/downloads/");
        enableControls(true);
        isFlashing = false;
        progressBar->setVisible(false);
        return;
    }

    QStringList fullArgs;
    fullArgs << "-m" << module << args;

    if (pendingModule != "batch_probe" &&
        (module != "espefuse" || !args.contains("summary") ||
         (pendingModule != "espefuse_summary" && pendingModule != "espefuse_status"))) {
        appendLog("Running: " + python + " " + fullArgs.join(" "), "gray");
    }

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    esptoolProcess->setProcessEnvironment(env);
    esptoolProcess->start(python, fullArgs);

    if (!esptoolProcess->waitForStarted(5000)) {
        QString errorMsg = "Failed to start python -m " + module + ".\n\n";
        errorMsg += "Make sure Python is on PATH and the module is installed:\n";
        errorMsg += "pip install " + module;

        appendLog(errorMsg, "red");
        QMessageBox::critical(this, "Error", errorMsg);
        enableControls(true);
        isFlashing = false;
        isCheckingEncryption = false;
        progressBar->setVisible(false);
    }
}

QString MainWindow::getPythonPath()
{
    // Probing spawns processes and blocks the UI, so do it once and remember the result.
    if (!cachedPythonPath.isEmpty()) {
        return cachedPythonPath;
    }

    QStringList pythonExecutables;
    pythonExecutables << "python3" << "python" << "py" << "python3.11" << "python3.10" << "python3.9";

    for (const QString &pyExe : pythonExecutables) {
        QProcess process;
        process.start(pyExe, QStringList() << "--version");
        if (process.waitForFinished(2000)) {
            QString output = process.readAllStandardOutput();
            if (output.contains("Python 3")) {
                cachedPythonPath = pyExe;
                return pyExe;
            }
        }
    }

    return QString();
}

bool MainWindow::checkPythonAvailable()
{
    return !getPythonPath().isEmpty();
}

bool MainWindow::checkModuleAvailable(const QString &module)
{
    QString python = getPythonPath();
    if (python.isEmpty()) {
        return false;
    }

    QProcess process;
    process.start(python, QStringList() << "-c" << QString("import %1").arg(module));
    process.waitForFinished(3000);

    return process.exitCode() == 0;
}

void MainWindow::updateStatus(const QString &status)
{
    statusLabel->setText(status);
}

bool MainWindow::isBusy() const
{
    return isFlashing || encryptionSetupInProgress || isBurningFuses || commandQueueRunning ||
           (esptoolProcess && esptoolProcess->state() != QProcess::NotRunning);
}

bool MainWindow::anyFuseSelected() const
{
    return uartDownloadDisCheckBox->isChecked() ||
           jtagDisableCheckBox->isChecked() ||
           disableDlEncryptCheckBox->isChecked() ||
           disableDlDecryptCheckBox->isChecked() ||
           disableCacheCheckBox->isChecked() ||
           consoleDebugDisableCheckBox->isChecked();
}

// Returns the MAC shown in the chip-info panel, or empty if it has not been read.
QString MainWindow::currentBoardMac() const
{
    const QString text = chipMacLabel->text();
    const int colon = text.indexOf(':');
    if (colon < 0) return QString();
    const QString mac = text.mid(colon + 1).trimmed().toUpper();
    static const QRegularExpression macRe(QStringLiteral("^([0-9A-F]{2}:){5}[0-9A-F]{2}$"));
    return macRe.match(mac).hasMatch() ? mac : QString();
}

void MainWindow::updateBatchCounter()
{
    const QString state = batchModeCheckBox->isChecked() ? "ON" : "OFF";
    batchCounterLabel->setText(QString("Batch %1: %2 passed, %3 failed")
                                   .arg(state).arg(batchPassCount).arg(batchFailCount));
}

// Timer tick while batch mode is armed: ask the chip whether it answers.
// Silent (no log spam) and skipped while anything else is running.
void MainWindow::probeBatchBoard()
{
    if (!batchModeCheckBox->isChecked() || isBusy() || batchRunActive ||
        portComboBox->currentIndex() < 0) {
        return;
    }

    QStringList args;
    args << "--port" << portComboBox->currentText() << "flash-id";
    pendingModule = "batch_probe";
    pendingArgs = args;
    runModuleCommand("esptool", args);
}

// A board answered (MAC read) or stopped answering (failed probe).
void MainWindow::handleBatchProbeResult(bool success)
{
    QString mac;
    if (success) {
        static const QRegularExpression macRe(QStringLiteral("MAC:\\s*([0-9A-Fa-f:]{17})"));
        const auto m = macRe.match(processOutputBuffer);
        if (m.hasMatch()) {
            mac = m.captured(1).toUpper();
        }
    }
    pendingModule.clear();
    pendingArgs.clear();

    if (mac.isEmpty()) {
        if (!batchLastMac.isEmpty()) {
            appendLog("Board removed. Waiting for the next ESP32...", "gray");
            updateStatus("Batch: waiting for ESP32");
        }
        batchLastMac.clear();
        return;
    }

    if (mac == batchLastMac) {
        return;   // same chip as last time: already handled (passed, failed or in progress)
    }

    batchLastMac = mac;
    appendLog("ESP32 detected, MAC " + mac, "gray");
    startBatchOnCurrentBoard();
}

// Outside batch mode: keep probing the selected port until a chip answers.
// The COM port stays open with the programmer attached, so only the chip itself says a board is there.
void MainWindow::updateChipPolling()
{
    const bool wantPolling = !batchModeCheckBox->isChecked() &&
                             !chipInfoReceived &&
                             portComboBox->currentIndex() >= 0;
    if (wantPolling) {
        if (!chipPollTimer->isActive()) {
            chipPollTimer->start();
        }
    } else {
        chipPollTimer->stop();
    }
}

// Timer tick: one silent flash-id probe. A successful probe shows the chip information.
void MainWindow::pollForChip()
{
    if (chipInfoReceived) {
        chipPollTimer->stop();
        return;
    }
    if (isBusy() || batchRunActive || batchModeCheckBox->isChecked() ||
        portComboBox->currentIndex() < 0) {
        return;
    }

    portProbeActive = true;
    commandQueue.clear();
    commandQueue << "flash-id" << "summary";
    commandQueueIndex = 0;
    commandQueueRunning = true;
    chipQueueFailed = false;
    executeNextCommand();
}

// A probe got no answer from the selected port. Explain once, clear the chip fields, keep polling.
void MainWindow::showNoChipDetected()
{
    const QString port = portComboBox->currentText();

    if (!probeFailureLogged) {
        probeFailureLogged = true;
        if (processOutputBuffer.contains("No module named", Qt::CaseInsensitive)) {
            appendLog("❌ esptool is not installed. Install it with: pip install esptool", "red");
        } else {
            appendLog(QString("No ESP32 answering on %1. Connect or power the board; it is detected automatically.")
                          .arg(port), "yellow");
        }
    }

    portStatusLabel->setText(QString("🟡 %1 open, no ESP32 answering").arg(port));
    portStatusLabel->setStyleSheet("font-weight: bold; color: #ffd43b;");
    chipModelLabel->setText("Model: --");
    chipRevisionLabel->setText("Revision: --");
    chipCoresLabel->setText("Cores: --");
    chipFeaturesLabel->setText("Features: --");
    chipMacLabel->setText("MAC Address: --");
    flashSizeLabel->setText("Flash Size: --");
    encryptionStatusLabel->setText("🔓 Encryption: --");
    encryptionStatusLabel->setStyleSheet("color: #ff6b6b; font-weight: bold;");
    chipInfoReceived = false;
    flashSizeReceived = false;
    updateStatus("Waiting for ESP32");
}

// Reads the chip on the port that is already selected and, in batch mode,
// starts programming it. Used when batch mode is switched on with a board connected.
void MainWindow::startBatchOnCurrentBoard()
{
    if (!batchModeCheckBox->isChecked()) {
        return;
    }
    if (portComboBox->currentIndex() < 0) {
        appendLog("Batch mode armed: connect an ESP32 (or press Refresh).", "yellow");
        updateStatus("Batch mode: waiting for an ESP32");
        return;
    }
    if (isBusy()) {
        appendLog("Batch mode armed: waiting for the current operation to finish.", "yellow");
        return;
    }

    appendLog("Batch: reading the connected board on " + portComboBox->currentText() + "...", "gray");
    updateStatus("Batch: reading board");
    commandQueue.clear();
    commandQueue << "flash-id" << "summary";
    commandQueueIndex = 0;
    commandQueueRunning = true;
    chipQueueFailed = false;
    batchPendingStart = true;
    executeNextCommand();
}

// Called once the chip-info queue (flash-id + summary) has completed for a port.
void MainWindow::onChipInfoReady()
{
    if (!batchPendingStart) {
        return;
    }
    batchPendingStart = false;
    if (!batchModeCheckBox->isChecked()) {
        return;   // batch was switched off while the chip was being read
    }
    tryStartBatchBoard();
}

void MainWindow::tryStartBatchBoard()
{
    const QString mac = currentBoardMac();
    if (mac.isEmpty()) {
        appendLog("⏸ Batch paused: could not read the MAC address. Check the connection.", "red");
        updateStatus("Batch paused: no MAC");
        return;
    }
    if (batchDoneMacs.contains(mac)) {
        appendLog("⏸ Board " + mac + " was already programmed in this batch. Swap to a new board.", "yellow");
        updateStatus("Batch: board already done - swap board");
        return;
    }

    const bool hasFiles = !selectedFirmwarePath.isEmpty() ||
                          !selectedBootloaderPath.isEmpty() ||
                          !selectedPartitionPath.isEmpty();
    if (!hasFiles) {
        appendLog("⏸ Batch paused: no firmware files selected.", "yellow");
        updateStatus("Batch paused: select files");
        return;
    }

    // Irreversible steps always need a person, so batch mode never starts them.
    if (anyFuseSelected()) {
        appendLog("⏸ Batch paused: security fuses are selected. Burn fuses manually.", "yellow");
        updateStatus("Batch paused: fuses need manual burn");
        return;
    }
    if (encryptFlashCheckBox->isChecked()) {
        if (selectedKeyPath.isEmpty() || !QFile::exists(selectedKeyPath)) {
            appendLog("⏸ Batch paused: select a valid encryption key file.", "yellow");
            updateStatus("Batch paused: no key");
            return;
        }
    }

    batchMac = mac;
    batchLastMac = mac;
    batchRunActive = true;
    appendLog("========================================", "gray");
    appendLog(QString("▶ Batch board #%1  MAC %2").arg(batchPassCount + batchFailCount + 1).arg(mac), "gray");
    updateStatus("Batch: programming " + mac);

    if (encryptFlashCheckBox->isChecked() && !isEncryptionConfigured) {
        // Same dialog as a manual flash (auto-confirmed only if "Skip setup dialogs" is ticked).
        askEncryptionSetup();
    } else if (encryptFlashCheckBox->isChecked()) {
        flashWithEncryption();
    } else {
        flashWithoutEncryption();
    }
}

void MainWindow::finishBatchBoard(bool success)
{
    if (!batchRunActive) {
        return;
    }
    batchRunActive = false;

    if (success) {
        if (batchMac != "unknown MAC") {
            batchDoneMacs.insert(batchMac);
        }
        ++batchPassCount;
        appendLog("✅ PASS: " + batchMac + " - remove board and connect the next one.", "green");
        updateStatus("Batch: PASS - swap board");
    } else {
        ++batchFailCount;
        appendLog("❌ FAIL: " + batchMac + " - fix the problem and reconnect the board.", "red");
        updateStatus("Batch: FAIL - swap board");
    }
    updateBatchCounter();
}

void MainWindow::enableControls(bool enable)
{
    // A batch flash that ends in an error path re-enables controls without the
    // normal completion code; count it as a failure here.
    if (enable && batchRunActive) {
        finishBatchBoard(false);
    }

    generateKeyBtn->setEnabled(enable);
    selectKeyBtn->setEnabled(enable);
    selectBootloaderBtn->setEnabled(enable);
    selectPartitionBtn->setEnabled(enable);
    selectFirmwareBtn->setEnabled(enable);
    burnSecurityFusesBtn->setEnabled(enable);
    readFuseStatusBtn->setEnabled(enable);

    updateFlashButton();

    encryptFlashCheckBox->setEnabled(enable);
    portComboBox->setEnabled(enable);
    bootloaderOffsetSpin->setEnabled(enable);
    partitionOffsetSpin->setEnabled(enable);
    firmwareOffsetSpin->setEnabled(enable);
    baudRateComboBox->setEnabled(enable);
    compressCheckBox->setEnabled(enable);

    uartDownloadDisCheckBox->setEnabled(enable);
    jtagDisableCheckBox->setEnabled(enable);
    disableDlEncryptCheckBox->setEnabled(enable);
    disableDlDecryptCheckBox->setEnabled(enable);
    disableCacheCheckBox->setEnabled(enable);
    consoleDebugDisableCheckBox->setEnabled(enable);
}

void MainWindow::cleanupEncryptedFile()
{
    const QString cacheDir = encryptCacheDir();
    auto removeIfExists = [this, &cacheDir](QString &path) {
        // Cached ciphertext is kept on purpose so the next flash can reuse it.
        const bool inCache = !cacheDir.isEmpty() && path.startsWith(cacheDir);
        if (!path.isEmpty() && !inCache && QFile::exists(path)) {
            QFile::setPermissions(path,
                                  QFile::ReadOwner | QFile::WriteOwner | QFile::ReadUser | QFile::WriteUser);
            if (QFile::remove(path)) {
                // appendLog("Cleaned up: " + QFileInfo(path).fileName(), "gray");
            }
        }
        path.clear();
    };

    removeIfExists(encryptedFirmwarePath);
    removeIfExists(encryptedBootloaderPath);
    removeIfExists(encryptedPartitionPath);
}

void MainWindow::cleanupTempDirectory()
{
    QString tempDir = QDir::tempPath() + "/esp32_flasher_tmp";
    QDir dir(tempDir);
    if (!dir.exists()) {
        return;
    }

    const QStringList entries = dir.entryList(QDir::Files | QDir::Hidden | QDir::System);
    int removed = 0;
    for (const QString &name : entries) {
        QString fullPath = dir.absoluteFilePath(name);
        QFile::setPermissions(fullPath,
                              QFile::ReadOwner | QFile::WriteOwner | QFile::ReadUser | QFile::WriteUser);
        if (QFile::remove(fullPath)) {
            removed++;
        } else {
            qWarning() << "Failed to remove temp file:" << fullPath;
        }
    }

    if (dir.rmdir(tempDir)) {
        if (removed > 0) {
            // appendLog(QString("🧹 Cleaned up %1 temp file(s)").arg(removed), "gray");
        }
    } else if (removed > 0) {
        // appendLog(QString("🧹 Removed %1 temp file(s); directory not empty").arg(removed), "gray");
    }
}