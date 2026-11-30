#include "MainWindow.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QDir>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QInputDialog>
#include <QLabel>
#include <QGroupBox>
#include <QListWidget>
#include <QSerialPortInfo>
#include <QMessageBox>
#include <QFileDialog>
#include <QMenu>
#include <QStandardPaths>
#include <QStatusBar>
#include <QScrollBar>
#include <QTextBlockFormat>
#include <QTextBlock>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextEdit>
#include <QTextOption>
#include <QBrush>
#include <QColor>
#include <QAbstractTextDocumentLayout>
#include <QLineEdit>
#include <QPalette>
#include <QRegularExpression>
#include <QFile>
#include <QSaveFile>
#include <QTextStream>
#include <QStringConverter>
#include <QDebug>
#include <QApplication>
#include <QSettings>
#include <QToolButton>
#include <QProcess>
#include <QSocketNotifier>
#include <array>
#ifdef Q_OS_LINUX
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <stdlib.h>
#include <termios.h>
#include <unistd.h>
#endif

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent) {
    initUi();

    m_receiveTimer = new QTimer(this);
    m_receiveTimer->setSingleShot(true);
    connect(m_receiveTimer, &QTimer::timeout, this, &MainWindow::flushReceiveBuffer);

    m_liveRenderTimer = new QTimer(this);
    m_liveRenderTimer->setSingleShot(true);
    connect(m_liveRenderTimer, &QTimer::timeout, this, &MainWindow::flushLiveRenderBuffer);

    m_rebuildTimer = new QTimer(this);
    m_rebuildTimer->setSingleShot(true);
    connect(m_rebuildTimer, &QTimer::timeout, this, &MainWindow::rebuildTerminalChunk);

    connect(m_hysteresisEnabledCheck, &QCheckBox::toggled, this, [this](bool enabled) {
        m_hysteresisSpin->setEnabled(enabled);
        m_receiveTimer->stop();
        m_liveRenderTimer->stop();
        flushReceiveBuffer();
        flushLiveRenderBuffer();
        rebuildTerminal();
    });

    m_serialThread = new QThread(this);
    m_worker = new SerialWorker();
    m_worker->moveToThread(m_serialThread);

    connect(m_serialThread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(this, &MainWindow::destroyed, m_serialThread, &QThread::quit);

    connect(m_worker, &SerialWorker::dataReceived, this, &MainWindow::handleDataReceived);
    connect(m_worker, &SerialWorker::errorOccurred, this, &MainWindow::handleError);
    connect(m_worker, &SerialWorker::connectionStatusChanged, this, &MainWindow::updateConnectionStatus);

    m_decoderThread = new QThread(this);
    m_decoderWorker = new QObject();
    m_decoderWorker->moveToThread(m_decoderThread);
    connect(m_decoderThread, &QThread::finished, m_decoderWorker, &QObject::deleteLater);
    m_decoderThread->start();

    m_serialThread->start();
    refreshPorts();
    restoreLastConnectionProfile();
}

MainWindow::~MainWindow() {
    m_destroying = true;
    closeSpyPty();
    m_serialThread->quit();
    m_serialThread->wait();
    m_decoderThread->quit();
    m_decoderThread->wait();
}

void MainWindow::resizeEvent(QResizeEvent *event) {
    QMainWindow::resizeEvent(event);
    QTimer::singleShot(0, this, &MainWindow::ensureScrollableHistoryIfNeeded);
}

void MainWindow::initUi() {
    QWidget *central = new QWidget(this);
    setCentralWidget(central);
    QVBoxLayout *mainLayout = new QVBoxLayout(central);

    // Connection Group
    QGroupBox *connGroup = new QGroupBox("Connection Settings", this);
    connGroup->setToolTip("Configure the serial port and connection speed.");
    QVBoxLayout *connGroupLayout = new QVBoxLayout(connGroup);
    QHBoxLayout *connLayout = new QHBoxLayout();

    m_portCombo = new QComboBox(this);
    m_portCombo->setObjectName("portCombo");
    m_portCombo->setEditable(true);
    m_portCombo->setInsertPolicy(QComboBox::NoInsert);
    m_portCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_portCombo->setMinimumWidth(220);
    m_portCombo->lineEdit()->setPlaceholderText("Select or enter a serial port...");
    m_portCombo->setToolTip("Select a detected serial port or enter a device path manually.");
    connect(m_portCombo, QOverload<int>::of(&QComboBox::activated), this,
            [this](int) { m_commandLinePort.clear(); });
    connect(m_portCombo->lineEdit(), &QLineEdit::textEdited, this,
            [this](const QString &) { m_commandLinePort.clear(); });
    QPushButton *refreshBtn = new QPushButton("Refresh", this);
    refreshBtn->setToolTip("Refresh the list of available serial ports.");
    connect(refreshBtn, &QPushButton::clicked, this, &MainWindow::refreshPorts);

    m_baudCombo = new QComboBox(this);
    m_baudCombo->setObjectName("baudCombo");
    m_baudCombo->addItems({"9600", "19200", "38400", "57600", "115200", "230400", "460800", "921600"});
    m_baudCombo->setCurrentText("115200");
    m_baudCombo->setToolTip("Select the baud rate used by the serial connection.");

    m_spyModeCheck = new QCheckBox("Spy mode", this);
    m_spyModeCheck->setObjectName("spyModeCheck");
    m_spyModeCheck->setToolTip(
        "Proxy the selected serial port through a virtual PTY so another app can connect "
        "while this window displays traffic in both directions.");
#ifndef Q_OS_LINUX
    m_spyModeCheck->setEnabled(false);
    m_spyModeCheck->setToolTip("Spy mode is currently available on Linux only.");
#endif
    m_spyPortLabel = new QLabel("App port:", this);
    m_spyPortDisplay = new QLineEdit(this);
    m_spyPortDisplay->setObjectName("spyPortDisplay");
    m_spyPortDisplay->setReadOnly(true);
    m_spyPortDisplay->setToolTip("Configure the other application to use this virtual serial port.");
    m_spyPortDisplay->setMaximumWidth(150);
    m_spyPortLabel->setBuddy(m_spyPortDisplay);
    m_spyPortLabel->hide();
    m_spyPortDisplay->hide();

    m_connectBtn = new QPushButton("Connect", this);
    m_connectBtn->setToolTip("Open or close the serial connection.");
    connect(m_connectBtn, &QPushButton::clicked, this, &MainWindow::toggleConnection);

    QLabel *portLabel = new QLabel("Port:", this);
    portLabel->setToolTip("Serial device used for communication.");
    connLayout->addWidget(portLabel);
    connLayout->addWidget(m_portCombo, 1);
    connLayout->addWidget(refreshBtn);
    QLabel *baudLabel = new QLabel("Baud:", this);
    baudLabel->setToolTip("Number of data symbols transmitted per second.");
    connLayout->addWidget(baudLabel);
    connLayout->addWidget(m_baudCombo);
    connLayout->addWidget(m_spyModeCheck);
    connLayout->addWidget(m_spyPortLabel);
    connLayout->addWidget(m_spyPortDisplay);
    connLayout->addWidget(m_connectBtn);

    QHBoxLayout *profileLayout = new QHBoxLayout();
    QLabel *profileLabel = new QLabel("Profile:", this);
    m_connectionProfileCombo = new QComboBox(this);
    m_connectionProfileCombo->setObjectName("connectionProfileCombo");
    m_connectionProfileCombo->addItem("Select profile", QString());
    m_connectionProfileCombo->setToolTip("Load a saved serial connection profile.");
    m_connectionProfileCombo->setMinimumWidth(140);
    m_saveProfileBtn = new QPushButton("Save Profile", this);
    m_saveProfileBtn->setObjectName("saveProfileButton");
    m_saveProfileBtn->setToolTip("Save the current port, baud rate, and Spy mode as a profile.");
    m_deleteProfileBtn = new QPushButton("Delete Profile", this);
    m_deleteProfileBtn->setObjectName("deleteProfileButton");
    m_deleteProfileBtn->setToolTip("Delete the selected connection profile.");
    profileLayout->addWidget(profileLabel);
    profileLayout->addWidget(m_connectionProfileCombo);
    profileLayout->addWidget(m_saveProfileBtn);
    profileLayout->addWidget(m_deleteProfileBtn);
    profileLayout->addStretch();

    connGroupLayout->addLayout(connLayout);
    connGroupLayout->addLayout(profileLayout);
    mainLayout->addWidget(connGroup);

    connect(m_connectionProfileCombo, QOverload<int>::of(&QComboBox::activated),
            this, &MainWindow::applyConnectionProfile);
    connect(m_connectionProfileCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) { updateConnectionProfileControls(); });
    connect(m_saveProfileBtn, &QPushButton::clicked,
            this, &MainWindow::saveCurrentConnectionProfile);
    connect(m_deleteProfileBtn, &QPushButton::clicked,
            this, &MainWindow::deleteCurrentConnectionProfile);

    // Terminal Options
    QHBoxLayout *optLayout = new QHBoxLayout();
    m_hexCheck = new QCheckBox("Hex", this);
    m_hexCheck->setToolTip("Display received and sent data in hexadecimal.");

    m_hysteresisEnabledCheck = new QCheckBox("Enable", this);
    m_hysteresisEnabledCheck->setChecked(false);
    m_hysteresisEnabledCheck->setToolTip(
        "Group incoming serial chunks received within the same delay.");
    m_hysteresisSpin = new QSpinBox(this);
    m_hysteresisSpin->setRange(0, 5000);
    m_hysteresisSpin->setValue(20);
    m_hysteresisSpin->setSuffix(" ms");
    m_hysteresisSpin->setToolTip(
        "Maximum quiet period in milliseconds before buffered receive data is displayed.");

    const QString hysteresisHelpText =
        "Groups incoming serial chunks into one receive entry after no data arrives "
        "for the selected delay. Disable it to display each received chunk immediately.";
    QLabel *hysteresisLabel = new QLabel("Hysteresis:", this);
    hysteresisLabel->setAccessibleName("About Hysteresis");
    hysteresisLabel->setToolTip(hysteresisHelpText);

    optLayout->addWidget(m_hexCheck);
    optLayout->addSpacing(20);
    optLayout->addWidget(hysteresisLabel);
    optLayout->addWidget(m_hysteresisEnabledCheck);
    optLayout->addWidget(m_hysteresisSpin);
    optLayout->addSpacing(20);
    QLabel *decoderLabel = new QLabel("Decoder:", this);
    decoderLabel->setToolTip(
        "Apply a Python plugin to decode received data in the terminal.");
    optLayout->addWidget(decoderLabel);
    m_decoderCombo = new QComboBox(this);
    m_decoderCombo->addItem("None");
    m_decoderCombo->addItems(PluginManager::instance().pluginNames());
    m_decoderCombo->setToolTip(
        "Select None or a Python decoder plugin from the plugins folder.");
    optLayout->addWidget(m_decoderCombo);
    m_searchToggleBtn = new QPushButton("Search", this);
    m_searchToggleBtn->setObjectName("searchToggleButton");
    m_searchToggleBtn->setCheckable(true);
    m_searchToggleBtn->setToolTip("Show or hide search for the current terminal view.");
    optLayout->addWidget(m_searchToggleBtn);
    optLayout->addStretch();
    QLabel *themeLabel = new QLabel("Theme:", this);
    m_themeCombo = new QComboBox(this);
    m_themeCombo->setObjectName("themeCombo");
    m_themeCombo->addItem("Light", "light");
    m_themeCombo->addItem("Dark", "dark");
    m_themeCombo->setToolTip("Switch between light and dark mode. Your choice is saved.");
    themeLabel->setBuddy(m_themeCombo);
    optLayout->addWidget(themeLabel);
    optLayout->addWidget(m_themeCombo);
    mainLayout->addLayout(optLayout);

    m_searchBar = new QWidget(this);
    m_searchBar->setObjectName("terminalSearchBar");
    QHBoxLayout *searchLayout = new QHBoxLayout(m_searchBar);
    searchLayout->setContentsMargins(0, 0, 0, 0);
    m_searchInput = new QLineEdit(m_searchBar);
    m_searchInput->setObjectName("terminalSearchInput");
    m_searchInput->setPlaceholderText("Find in current output...");
    m_searchCaseSensitiveCheck = new QCheckBox("Match case", m_searchBar);
    m_searchCaseSensitiveCheck->setObjectName("searchCaseSensitive");
    m_searchCaseSensitiveCheck->setToolTip("Make the search case-sensitive.");
    m_searchExactMatchCheck = new QCheckBox("Exact match", m_searchBar);
    m_searchExactMatchCheck->setObjectName("searchExactMatch");
    m_searchExactMatchCheck->setToolTip("Match whole words instead of partial words.");
    m_searchStatus = new QLabel(m_searchBar);
    m_searchStatus->setObjectName("searchStatus");
    QPushButton *previousSearchBtn = new QPushButton("Previous", m_searchBar);
    previousSearchBtn->setObjectName("searchPreviousButton");
    QPushButton *nextSearchBtn = new QPushButton("Next", m_searchBar);
    nextSearchBtn->setObjectName("searchNextButton");
    QPushButton *closeSearchBtn = new QPushButton("Close", m_searchBar);
    closeSearchBtn->setObjectName("searchCloseButton");
    searchLayout->addWidget(m_searchInput, 1);
    searchLayout->addWidget(m_searchCaseSensitiveCheck);
    searchLayout->addWidget(m_searchExactMatchCheck);
    searchLayout->addWidget(m_searchStatus);
    searchLayout->addWidget(previousSearchBtn);
    searchLayout->addWidget(nextSearchBtn);
    searchLayout->addWidget(closeSearchBtn);
    m_searchBar->hide();
    mainLayout->addWidget(m_searchBar);

    connect(m_searchToggleBtn, &QPushButton::toggled,
            this, &MainWindow::setSearchBarVisible);
    connect(m_searchInput, &QLineEdit::textChanged, this, [this](const QString &) {
        updateSearchResults(true);
    });
    connect(m_searchCaseSensitiveCheck, &QCheckBox::toggled,
            this, [this](bool) { updateSearchResults(true); });
    connect(m_searchExactMatchCheck, &QCheckBox::toggled,
            this, [this](bool) { updateSearchResults(true); });
    connect(m_searchInput, &QLineEdit::returnPressed,
            this, [this]() { navigateSearchResults(1); });
    connect(previousSearchBtn, &QPushButton::clicked,
            this, [this]() { navigateSearchResults(-1); });
    connect(nextSearchBtn, &QPushButton::clicked,
            this, [this]() { navigateSearchResults(1); });
    connect(closeSearchBtn, &QPushButton::clicked, this, [this]() {
        m_searchToggleBtn->setChecked(false);
        m_terminalDisplay->setFocus();
    });
    
    connect(m_decoderCombo, QOverload<int>::of(&QComboBox::activated), this, [this](int) {
        m_decoderCombo->hidePopup();
        m_decoderCombo->clearFocus();
        QTimer::singleShot(0, this, [this]() {
            m_decoderCombo->hidePopup();
            rebuildTerminal();
        });
    });

    connect(m_hexCheck, &QCheckBox::toggled, this, &MainWindow::rebuildTerminal);

    // Terminal Display
    QFont monoFont("Monospace", 9);
    monoFont.setStyleHint(QFont::Monospace);
    monoFont.setFixedPitch(true);

    m_terminalDisplay = new QPlainTextEdit(this);
    m_terminalDisplay->setReadOnly(true);
    m_terminalDisplay->setToolTip("Received serial data and sent data.");
    m_terminalDisplay->setFont(monoFont);
    m_terminalDisplay->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    m_terminalDisplay->setWordWrapMode(QTextOption::WrapAnywhere);
    m_terminalDisplay->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_terminalDisplay->setFrameStyle(QFrame::NoFrame);
    m_terminalDisplay->document()->setDocumentMargin(0);
    m_terminalDisplay->viewport()->setContentsMargins(0, 0, 0, 0);
    m_terminalDisplay->document()->setMaximumBlockCount(0);
    connect(m_terminalDisplay->verticalScrollBar(), &QScrollBar::valueChanged,
            this, [this](int value) {
                const QScrollBar *scrollBar = m_terminalDisplay->verticalScrollBar();
                if (m_loadingHistoryPage || m_rebuilding) return;
                if (value <= scrollBar->minimum() + 1) {
                    loadOlderHistoryPage();
                } else if (value >= scrollBar->maximum() - 1
                           && m_displayEndIndex < m_lastProcessedHistoryEnd) {
                    loadRecentHistoryPage(m_lastProcessedHistoryEnd);
                }
            });

    m_searchRefreshTimer = new QTimer(this);
    m_searchRefreshTimer->setSingleShot(true);
    m_searchRefreshTimer->setInterval(150);
    connect(m_searchRefreshTimer, &QTimer::timeout,
            this, [this]() { updateSearchResults(false); });
    connect(m_terminalDisplay, &QPlainTextEdit::textChanged, this, [this]() {
        if (!m_searchBar->isHidden() && !m_searchInput->text().isEmpty()) {
            m_searchRefreshTimer->start();
        }
    });

    mainLayout->addWidget(m_terminalDisplay);

    // Send Data
    QGroupBox *sendGroup = new QGroupBox("Send Data", this);
    sendGroup->setToolTip("Send text or hexadecimal bytes over the serial connection.");
    QVBoxLayout *sendGroupLayout = new QVBoxLayout(sendGroup);

    QHBoxLayout *sendModeLayout = new QHBoxLayout();
    m_sendTextRadio = new QRadioButton("Text", this);
    m_sendHexRadio = new QRadioButton("Hex", this);
    m_sendTextRadio->setChecked(true);
    m_sendTextRadio->setToolTip("Send the input as UTF-8 text.");
    m_sendHexRadio->setToolTip("Send the input as hexadecimal bytes.");
    QLabel *sendModeLabel = new QLabel("Send Mode:", this);
    sendModeLabel->setToolTip("Choose whether the send input is text or hexadecimal.");
    sendModeLayout->addWidget(sendModeLabel);
    sendModeLayout->addWidget(m_sendTextRadio);
    sendModeLayout->addWidget(m_sendHexRadio);
    sendModeLayout->addStretch();
    sendGroupLayout->addLayout(sendModeLayout);

    QHBoxLayout *sendInputLayout = new QHBoxLayout();
    m_sendInput = new QComboBox(this);
    m_sendInput->setEditable(true);
    m_sendInput->setObjectName("sendInputCombo");
    m_sendInput->setInsertPolicy(QComboBox::NoInsert);
    m_sendInput->lineEdit()->setPlaceholderText("Enter text to send... (or hex: FF AA 00 for hex mode)");
    m_sendInput->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_sendInput->setToolTip("Enter data to send. Enter FF AA 00 in Hex mode.");

    loadSendHistory();
    m_sendInput->setCurrentText(""); // Clear current text

    m_sendBtn = new QPushButton("Send", this);
    m_sendBtn->setEnabled(false);
    m_sendBtn->setToolTip("Send the entered data over the serial connection.");
    QLabel *lineEndingLabel = new QLabel("Ending:", this);
    m_lineEndingCombo = new QComboBox(this);
    m_lineEndingCombo->setObjectName("lineEndingCombo");
    populateLineEndings(m_lineEndingCombo);
    m_lineEndingCombo->setCurrentIndex(m_lineEndingCombo->findData(QByteArray("\n")));
    m_lineEndingCombo->setToolTip("Append this line ending to Text sends. Hex sends are unchanged.");
    m_lineEndingCombo->setMaximumWidth(90);

    m_sendPresetsBtn = new QToolButton(this);
    m_sendPresetsBtn->setObjectName("sendPresetsButton");
    m_sendPresetsBtn->setText("Presets");
    m_sendPresetsBtn->setToolTip("Load or manage named send presets.");
    m_sendPresetsBtn->setPopupMode(QToolButton::InstantPopup);
    m_sendPresetsBtn->setMenu(new QMenu(m_sendPresetsBtn));

    sendInputLayout->addWidget(m_sendInput, 1);
    sendInputLayout->addWidget(lineEndingLabel);
    sendInputLayout->addWidget(m_lineEndingCombo);
    sendInputLayout->addWidget(m_sendPresetsBtn);
    sendInputLayout->addWidget(m_sendBtn);
    sendGroupLayout->addLayout(sendInputLayout);
    mainLayout->addWidget(sendGroup);

    loadSendPresets();
    loadConnectionProfiles();
    updateConnectionProfileControls();

    connect(m_sendBtn, &QPushButton::clicked, this, &MainWindow::sendData);
    connect(m_sendInput->lineEdit(), &QLineEdit::returnPressed, this, &MainWindow::sendData);
    connect(m_spyModeCheck, &QCheckBox::toggled, this, &MainWindow::updateSpyModeUi);
    updateSpyModeUi();

    // Action Buttons
    QHBoxLayout *actLayout = new QHBoxLayout();
    QPushButton *clearBtn = new QPushButton("Clear Terminal", this);
    QPushButton *exportBtn = new QPushButton("Export to File", this);
    clearBtn->setToolTip("Clear the terminal display and receive history.");
    exportBtn->setToolTip("Save the terminal display to a text file.");
    connect(clearBtn, &QPushButton::clicked, this, &MainWindow::clearTerminal);
    connect(exportBtn, &QPushButton::clicked, this, &MainWindow::exportLogs);
    actLayout->addWidget(clearBtn);
    actLayout->addWidget(exportBtn);
    mainLayout->addLayout(actLayout);

    setWindowTitle("Serial Terminal");
    resize(900, 700);

    QSettings settings("SerialTerminal", "SerialTerminal");
    const QString defaultTheme = palette().color(QPalette::Window).lightness() < 128
        ? "dark" : "light";
    const QString savedTheme = settings.value("appearance/theme", defaultTheme).toString();
    const int themeIndex = m_themeCombo->findData(savedTheme);
    if (themeIndex < 0) qWarning() << "Invalid saved theme:" << savedTheme;
    m_themeCombo->setCurrentIndex(themeIndex >= 0
        ? themeIndex : m_themeCombo->findData(defaultTheme));
    applyTheme();
    connect(m_themeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) {
                applyTheme();
                QSettings settings("SerialTerminal", "SerialTerminal");
                settings.setValue("appearance/theme", m_themeCombo->currentData());
                settings.sync();
                if (settings.status() != QSettings::NoError) {
                    qWarning() << "Failed to save theme preference:" << settings.status();
                    statusBar()->showMessage("Could not save the theme preference.");
                }
            });
}
