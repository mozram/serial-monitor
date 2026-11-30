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

namespace {

constexpr int EntryTypeProperty = QTextFormat::UserProperty;
constexpr int AnsiColorProperty = QTextFormat::UserProperty + 1;
constexpr int AnsiDimProperty = QTextFormat::UserProperty + 2;
constexpr int AnsiBoldProperty = QTextFormat::UserProperty + 3;

struct StyledTextRun {
    QString text;
    int ansiColor = -1;
    bool dim = false;
    bool bold = false;
};

QString sendHistoryFilePath() {
    return QDir(QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation))
        .filePath("serial-monitor/history");
}

void populateLineEndings(QComboBox *combo) {
    combo->addItem("None", QByteArray());
    combo->addItem("LF", QByteArray("\n"));
    combo->addItem("CR", QByteArray("\r"));
    combo->addItem("CRLF", QByteArray("\r\n"));
}

QVector<StyledTextRun> parseAnsiSgr(const QString &text) {
    QVector<StyledTextRun> runs;
    QString runText;
    runText.reserve(text.size());
    int ansiColor = -1;
    bool dim = false;
    bool bold = false;

    const auto flushRun = [&]() {
        if (runText.isEmpty()) return;
        if (!runs.isEmpty() && runs.last().ansiColor == ansiColor
            && runs.last().dim == dim && runs.last().bold == bold) {
            runs.last().text.append(runText);
        } else {
            runs.append({runText, ansiColor, dim, bold});
        }

        runText.clear();
    };

    for (qsizetype i = 0; i < text.size();) {
        if (text[i] != QChar(0x1b) || i + 2 >= text.size() || text[i + 1] != '[') {
            runText.append(text[i++]);
            continue;
        }

        qsizetype end = i + 2;
        while (end < text.size()
               && (text[end].isDigit() || text[end] == ';')) {
            ++end;
        }
        if (end == text.size() || text[end] != 'm') {
            runText.append(text[i++]);
            continue;
        }

        flushRun();
        qsizetype paramStart = i + 2;
        for (qsizetype pos = paramStart; pos <= end; ++pos) {
            if (pos != end && text[pos] != ';') continue;
            int value = 0;
            for (qsizetype digit = paramStart; digit < pos; ++digit) {
                value = qMin(1000, value * 10 + text[digit].digitValue());
            }
            if (value == 0) {
                ansiColor = -1;
                dim = false;
                bold = false;
            } else if (value == 1) {
                bold = true;
            } else if (value == 2) {
                dim = true;
            } else if (value == 22) {
                dim = false;
                bold = false;
            } else if (value == 39) {
                ansiColor = -1;
            } else if (value >= 30 && value <= 37) {
                ansiColor = value - 30;
            } else if (value >= 90 && value <= 97) {
                ansiColor = value - 90 + 8;
            }
            paramStart = pos + 1;
        }
        i = end + 1;
    }

    flushRun();
    return runs;
}

} // namespace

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

QColor MainWindow::terminalTextColor(const QString &entryType, int ansiColor,
                                     bool dim) const {
    const bool dark = m_themeCombo->currentData().toString() == "dark";
    static const std::array<QColor, 16> darkAnsi = {
        QColor("#959ba4"), QColor("#e98787"), QColor("#84c995"), QColor("#e8ca78"),
        QColor("#83afe3"), QColor("#d09ad6"), QColor("#79c7ce"), QColor("#c5c9ce"),
        QColor("#8a9098"), QColor("#d67b7b"), QColor("#76b485"), QColor("#d1b66d"),
        QColor("#759bc8"), QColor("#b78abf"), QColor("#6aadb3"), QColor("#b2b6bb")
    };
    static const std::array<QColor, 16> darkDimAnsi = {
        QColor("#8a9098"), QColor("#d67b7b"), QColor("#76b485"), QColor("#d1b66d"),
        QColor("#759bc8"), QColor("#b78abf"), QColor("#6aadb3"), QColor("#b2b6bb"),
        QColor("#8a9098"), QColor("#cc7676"), QColor("#70aa7e"), QColor("#c9ae68"),
        QColor("#6f95c0"), QColor("#b184b8"), QColor("#64a6ac"), QColor("#aeb2b7")
    };
    static const std::array<QColor, 16> lightAnsi = {
        QColor("#555c65"), QColor("#a12e32"), QColor("#2c6e3d"), QColor("#775800"),
        QColor("#285d97"), QColor("#813c88"), QColor("#17676d"), QColor("#30343b"),
        QColor("#6c737c"), QColor("#b53a40"), QColor("#347d48"), QColor("#806100"),
        QColor("#356ca9"), QColor("#934b9a"), QColor("#1d7278"), QColor("#4a5058")
    };
    static const std::array<QColor, 16> lightDimAnsi = {
        QColor("#6c737c"), QColor("#b53a40"), QColor("#347d48"), QColor("#806100"),
        QColor("#356ca9"), QColor("#934b9a"), QColor("#1d7278"), QColor("#4a5058"),
        QColor("#6c737c"), QColor("#bd454b"), QColor("#38804a"), QColor("#896a0b"),
        QColor("#4076b1"), QColor("#9d55a4"), QColor("#287a80"), QColor("#565d66")
    };
    if (ansiColor >= 0 && ansiColor < 16) {
        if (dark) return (dim ? darkDimAnsi : darkAnsi)[ansiColor];
        return (dim ? lightDimAnsi : lightAnsi)[ansiColor];
    }
    if (entryType == "TX") return QColor(dark ? "#91b59b" : "#27623c");
    return m_terminalDisplay->palette().color(QPalette::Text);
}

void MainWindow::updateConnectionButtonStyle() {
    const bool dark = m_themeCombo->currentData().toString() == "dark";
    const QString background = m_isConnected
        ? (dark ? "#713b3b" : "#963d3d")
        : (dark ? "#365b43" : "#2e683e");
    m_connectBtn->setStyleSheet(
        QString("background-color: %1; color: %2; font-weight: bold;")
            .arg(background, dark ? "#dce3de" : "#f4f6f5"));
}

void MainWindow::applyTheme() {
    const bool dark = m_themeCombo->currentData().toString() == "dark";
    QPalette theme;
    theme.setColor(QPalette::Window, QColor(dark ? "#2d3136" : "#efefef"));
    theme.setColor(QPalette::WindowText, QColor(dark ? "#c5c9ce" : "#30343b"));
    theme.setColor(QPalette::Base, QColor(dark ? "#24272b" : "#fafafa"));
    theme.setColor(QPalette::AlternateBase, QColor(dark ? "#30353b" : "#e8ebee"));
    theme.setColor(QPalette::Text, theme.color(QPalette::WindowText));
    theme.setColor(QPalette::Button, theme.color(QPalette::Window));
    theme.setColor(QPalette::ButtonText, theme.color(QPalette::WindowText));
    theme.setColor(QPalette::ToolTipBase, theme.color(QPalette::Window));
    theme.setColor(QPalette::ToolTipText, theme.color(QPalette::WindowText));
    theme.setColor(QPalette::Highlight, QColor(dark ? "#425d78" : "#c2d8ed"));
    theme.setColor(QPalette::HighlightedText, QColor(dark ? "#e0e4e8" : "#202a34"));
    theme.setColor(QPalette::Link, QColor(dark ? "#94b9dc" : "#285c8c"));
    theme.setColor(QPalette::PlaceholderText, QColor(dark ? "#969ca4" : "#636972"));
    theme.setColor(QPalette::Light, QColor(dark ? "#454b53" : "#ffffff"));
    theme.setColor(QPalette::Midlight, QColor(dark ? "#383e45" : "#e3e6e9"));
    theme.setColor(QPalette::Mid, QColor(dark ? "#202327" : "#b7bdc4"));
    theme.setColor(QPalette::Dark, QColor(dark ? "#191b1e" : "#9299a2"));
    theme.setColor(QPalette::Shadow, QColor(dark ? "#141619" : "#6b727b"));
    for (QPalette::ColorRole role : {QPalette::WindowText, QPalette::Text,
                                    QPalette::ButtonText}) {
        theme.setColor(QPalette::Disabled, role, QColor(dark ? "#858b93" : "#767d86"));
    }
    QApplication::setPalette(theme);
    m_terminalDisplay->setPalette(theme);
    updateConnectionButtonStyle();

    // Recolour loaded text in place; rebuilding would reset streaming decoders.
    QList<QTextCursor> fragments;
    for (QTextBlock block = m_terminalDisplay->document()->begin();
         block.isValid(); block = block.next()) {
        for (auto it = block.begin(); !it.atEnd(); ++it) {
            const QTextFragment fragment = it.fragment();
            if (!fragment.isValid()) continue;
            QTextCursor cursor(m_terminalDisplay->document());
            cursor.setPosition(fragment.position());
            cursor.setPosition(fragment.position() + fragment.length(), QTextCursor::KeepAnchor);
            fragments.append(cursor);
        }
    }
    const int scrollPosition = m_terminalDisplay->verticalScrollBar()->value();
    const bool loadingHistory = m_loadingHistoryPage;
    m_loadingHistoryPage = true;
    QTextCursor editCursor(m_terminalDisplay->document());
    editCursor.beginEditBlock();
    for (QTextCursor &cursor : fragments) {
        QTextCharFormat format;
        const QTextCharFormat oldFormat = cursor.charFormat();
        format.setForeground(terminalTextColor(
        oldFormat.property(EntryTypeProperty).toString(),
        oldFormat.property(AnsiColorProperty).toInt(),
        oldFormat.property(AnsiDimProperty).toBool()));
        cursor.mergeCharFormat(format);
    }
    editCursor.endEditBlock();
    m_terminalDisplay->verticalScrollBar()->setValue(scrollPosition);
    m_loadingHistoryPage = loadingHistory;
    if (m_currentSearchMatch >= 0) updateSearchHighlights(false);
}

void MainWindow::refreshPorts() {
    const QString previousPort = m_commandLinePort.isEmpty()
        ? selectedPort() : m_commandLinePort;
    m_portCombo->clear();
    for (const QSerialPortInfo &info : QSerialPortInfo::availablePorts()) {
        QString name = info.portName();
        if (name.startsWith("ttyS")) continue;

        QString desc = info.description();
        QString item = name;
        if (!desc.isEmpty()) item += " - " + desc;
        m_portCombo->addItem(item, name);
    }

    if (previousPort.isEmpty()) return;
    int index = m_portCombo->findData(previousPort);
    if (index >= 0) {
        m_portCombo->setCurrentIndex(index);
    } else {
        m_portCombo->setEditText(previousPort);
    }
}

QString MainWindow::selectedPort() const {
    const QString text = m_portCombo->currentText().trimmed();
    const int index = m_portCombo->findText(text, Qt::MatchExactly);
    if (index >= 0) {
        const QString portName = m_portCombo->itemData(index).toString();
        if (!portName.isEmpty()) return portName;
    }
    return text;
}

void MainWindow::toggleConnection() {
    if (m_isConnected) {
        QMetaObject::invokeMethod(m_worker, "disconnectPort");
    } else {
        const QString port = m_commandLinePort.isEmpty()
            ? selectedPort()
            : m_commandLinePort;
        if (port.isEmpty()) {
            QMessageBox::warning(
                this, "Port Error",
                "Select a detected serial port or start the application with --port <device>.");
            return;
        }

        requestPortConnection(port);
    }
}

void MainWindow::connectToPort(const QString &portName) {
    if (portName.isEmpty()) {
        QMessageBox::warning(this, "Port Error", "The --port value cannot be empty.");
        return;
    }

    m_commandLinePort = portName;
    requestPortConnection(portName);
}

void MainWindow::requestPortConnection(const QString &portName) {
    const int baud = m_baudCombo->currentText().toInt();
    const bool queued = QMetaObject::invokeMethod(
        m_worker, "connectPort", Q_ARG(QString, portName), Q_ARG(int, baud),
        Q_ARG(int, 8), Q_ARG(int, 1), Q_ARG(int, 0));
    if (!queued) {
        qCritical() << "Failed to queue serial connection request for" << portName;
        statusBar()->showMessage("Failed to queue serial connection request.");
    }
}

void MainWindow::updateConnectionStatus(bool connected, const QString &msg) {
    if (!connected) closeSpyPty();
    m_isConnected = connected;
    updateConnectionProfileControls();
    if (connected && m_spyModeCheck->isChecked()) {
        QString error;
        if (!createSpyPty(error)) {
            qCritical() << "Failed to create spy-mode PTY:" << error;
            statusBar()->showMessage("Failed to create spy-mode PTY: " + error);
            QMetaObject::invokeMethod(m_worker, "disconnectPort");
        }
    }
    m_connectBtn->setText(connected ? "Disconnect" : "Connect");
    updateConnectionButtonStyle();
    updateSpyModeUi();
    if (!connected || !m_spyModeCheck->isChecked()) statusBar()->showMessage(msg);
    logEvent("INFO", msg.toUtf8());
}

void MainWindow::updateSpyModeUi() {
    const bool spyMode = m_spyModeCheck->isChecked();
    m_spyModeCheck->setEnabled(
#ifdef Q_OS_LINUX
        !m_isConnected
#else
        false
#endif
    );
    m_spyPortLabel->setVisible(spyMode && !m_spyPtyPath.isEmpty());
    m_spyPortDisplay->setVisible(spyMode && !m_spyPtyPath.isEmpty());
    const bool canSendManually = m_isConnected && !spyMode;
    m_sendBtn->setEnabled(canSendManually);
    m_sendInput->setEnabled(!spyMode);
    m_sendTextRadio->setEnabled(!spyMode);
    m_sendHexRadio->setEnabled(!spyMode);
    m_lineEndingCombo->setEnabled(!spyMode);
    m_sendPresetsBtn->setEnabled(!spyMode);
}

void MainWindow::loadSendHistory() {
    const QString filePath = sendHistoryFilePath();
    if (!QFile::exists(filePath)) return;

    QFile historyFile(filePath);
    if (!historyFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning() << "Failed to load send history:" << historyFile.errorString();
        statusBar()->showMessage("Could not load send history.", 5000);
        return;
    }

    QTextStream in(&historyFile);
    while (!in.atEnd()) {
        const QString line = in.readLine();
        if (!line.isEmpty()) m_sendInput->addItem(line);
    }
    if (in.status() != QTextStream::Ok) {
        qWarning() << "Failed to read send history:" << historyFile.errorString();
        statusBar()->showMessage("Could not read send history.", 5000);
    }

    while (m_sendInput->count() > 50) {
        m_sendInput->removeItem(m_sendInput->count() - 1);
    }
}

void MainWindow::saveSendHistory() {
    const QString filePath = sendHistoryFilePath();
    if (!QDir().mkpath(QFileInfo(filePath).path())) {
        qWarning() << "Failed to create send history directory:" << QFileInfo(filePath).path();
        statusBar()->showMessage("Could not create the send history directory.", 5000);
        return;
    }

    QSaveFile historyFile(filePath);
    if (!historyFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
        qWarning() << "Failed to save send history:" << historyFile.errorString();
        statusBar()->showMessage("Could not save send history.", 5000);
        return;
    }

    QTextStream out(&historyFile);
    for (int i = 0; i < m_sendInput->count(); ++i) {
        out << m_sendInput->itemText(i) << '\n';
    }
    out.flush();
    if (out.status() != QTextStream::Ok) {
        qWarning() << "Failed to write send history:" << historyFile.errorString();
        historyFile.cancelWriting();
        statusBar()->showMessage("Could not write send history.", 5000);
        return;
    }
    if (!historyFile.commit()) {
        qWarning() << "Failed to commit send history:" << historyFile.errorString();
        statusBar()->showMessage("Could not save send history.", 5000);
    }
}

void MainWindow::loadSendPresets() {
    m_sendPresets.clear();
    QSettings settings("SerialTerminal", "SerialTerminal");
    const int count = settings.beginReadArray("sendPresets");
    for (int i = 0; i < count; ++i) {
        settings.setArrayIndex(i);
        SendPreset preset;
        preset.name = settings.value("name").toString().trimmed();
        preset.payload = settings.value("payload").toString();
        preset.hexMode = settings.value("hexMode", false).toBool();
        preset.lineEnding = settings.value("lineEnding", QByteArray("\n")).toByteArray();
        if (preset.name.isEmpty() || preset.payload.isEmpty()) {
            qWarning() << "Ignoring invalid send preset at index" << i;
            continue;
        }
        m_sendPresets.append(preset);
    }
    settings.endArray();
    rebuildSendPresetsMenu();
}

void MainWindow::saveSendPresets() {
    QSettings settings("SerialTerminal", "SerialTerminal");
    settings.beginWriteArray("sendPresets", m_sendPresets.size());
    for (int i = 0; i < m_sendPresets.size(); ++i) {
        settings.setArrayIndex(i);
        const SendPreset &preset = m_sendPresets[i];
        settings.setValue("name", preset.name);
        settings.setValue("payload", preset.payload);
        settings.setValue("hexMode", preset.hexMode);
        settings.setValue("lineEnding", preset.lineEnding);
    }
    settings.endArray();
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        qWarning() << "Failed to save send presets:" << settings.status();
        statusBar()->showMessage("Could not save send presets.", 5000);
    }
}

void MainWindow::rebuildSendPresetsMenu() {
    QMenu *menu = m_sendPresetsBtn->menu();
    menu->clear();
    for (int i = 0; i < m_sendPresets.size(); ++i) {
        QAction *action = menu->addAction(m_sendPresets[i].name);
        connect(action, &QAction::triggered, this, [this, i]() {
            loadSendPreset(i);
        });
    }
    if (!m_sendPresets.isEmpty()) menu->addSeparator();
    menu->addAction("Save current as preset...", this, &MainWindow::saveCurrentSendPreset);
    menu->addAction("Manage presets...", this, &MainWindow::manageSendPresets);
}

void MainWindow::loadSendPreset(int index) {
    if (index < 0 || index >= m_sendPresets.size()) return;

    const SendPreset &preset = m_sendPresets[index];
    m_sendInput->setCurrentText(preset.payload);
    m_sendHexRadio->setChecked(preset.hexMode);
    m_sendTextRadio->setChecked(!preset.hexMode);
    const int lineEndingIndex = m_lineEndingCombo->findData(preset.lineEnding);
    m_lineEndingCombo->setCurrentIndex(lineEndingIndex >= 0
        ? lineEndingIndex : m_lineEndingCombo->findData(QByteArray()));
}

void MainWindow::saveCurrentSendPreset() {
    const QString payload = m_sendInput->currentText();
    if (payload.isEmpty()) {
        QMessageBox::warning(this, "Preset Error", "Enter data before saving a send preset.");
        return;
    }

    bool accepted = false;
    const QString name = QInputDialog::getText(
        this, "Save Send Preset", "Preset name:", QLineEdit::Normal, QString(), &accepted).trimmed();
    if (!accepted) return;
    if (name.isEmpty()) {
        QMessageBox::warning(this, "Preset Error", "A preset name is required.");
        return;
    }

    int existingIndex = -1;
    for (int i = 0; i < m_sendPresets.size(); ++i) {
        if (m_sendPresets[i].name.compare(name, Qt::CaseInsensitive) == 0) {
            existingIndex = i;
            break;
        }
    }
    if (existingIndex >= 0
        && QMessageBox::question(
               this, "Replace Preset", "A preset with this name already exists. Replace it?")
            != QMessageBox::Yes) {
        return;
    }

    const SendPreset preset{
        name,
        payload,
        m_sendHexRadio->isChecked(),
        m_lineEndingCombo->currentData().toByteArray()
    };
    if (existingIndex >= 0) {
        m_sendPresets[existingIndex] = preset;
    } else {
        m_sendPresets.append(preset);
    }
    saveSendPresets();
    rebuildSendPresetsMenu();
}

void MainWindow::manageSendPresets() {
    QDialog dialog(this);
    dialog.setWindowTitle("Manage Send Presets");
    dialog.resize(560, 360);

    QVBoxLayout *dialogLayout = new QVBoxLayout(&dialog);
    QHBoxLayout *contentLayout = new QHBoxLayout();
    QListWidget *presetList = new QListWidget(&dialog);
    QFormLayout *fieldsLayout = new QFormLayout();
    QLineEdit *nameEdit = new QLineEdit(&dialog);
    QLineEdit *payloadEdit = new QLineEdit(&dialog);
    QComboBox *modeCombo = new QComboBox(&dialog);
    modeCombo->addItem("Text", false);
    modeCombo->addItem("Hex", true);
    QComboBox *lineEndingCombo = new QComboBox(&dialog);
    populateLineEndings(lineEndingCombo);
    fieldsLayout->addRow("Name:", nameEdit);
    fieldsLayout->addRow("Payload:", payloadEdit);
    fieldsLayout->addRow("Mode:", modeCombo);
    fieldsLayout->addRow("Line ending:", lineEndingCombo);
    contentLayout->addWidget(presetList, 1);
    contentLayout->addLayout(fieldsLayout, 2);
    dialogLayout->addLayout(contentLayout);

    for (const SendPreset &preset : m_sendPresets) {
        presetList->addItem(preset.name);
    }

    QHBoxLayout *editButtonsLayout = new QHBoxLayout();
    QPushButton *newButton = new QPushButton("New", &dialog);
    QPushButton *saveButton = new QPushButton("Save preset", &dialog);
    QPushButton *deleteButton = new QPushButton("Delete", &dialog);
    editButtonsLayout->addWidget(newButton);
    editButtonsLayout->addWidget(saveButton);
    editButtonsLayout->addWidget(deleteButton);
    editButtonsLayout->addStretch();
    dialogLayout->addLayout(editButtonsLayout);

    QDialogButtonBox *dialogButtons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    dialogLayout->addWidget(dialogButtons);
    connect(dialogButtons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(dialogButtons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    QList<SendPreset> editedPresets = m_sendPresets;
    const auto populateFields = [&]() {
        const int row = presetList->currentRow();
        const bool hasSelection = row >= 0 && row < editedPresets.size();
        deleteButton->setEnabled(hasSelection);
        if (!hasSelection) {
            nameEdit->clear();
            payloadEdit->clear();
            modeCombo->setCurrentIndex(0);
            lineEndingCombo->setCurrentIndex(lineEndingCombo->findData(QByteArray("\n")));
            return;
        }

        const SendPreset &preset = editedPresets[row];
        nameEdit->setText(preset.name);
        payloadEdit->setText(preset.payload);
        modeCombo->setCurrentIndex(modeCombo->findData(preset.hexMode));
        int endingIndex = lineEndingCombo->findData(preset.lineEnding);
        if (endingIndex < 0) endingIndex = lineEndingCombo->findData(QByteArray());
        lineEndingCombo->setCurrentIndex(endingIndex);
    };
    connect(presetList, &QListWidget::currentRowChanged, &dialog,
            [&populateFields](int) { populateFields(); });

    connect(newButton, &QPushButton::clicked, &dialog, [presetList, &populateFields]() {
        presetList->setCurrentRow(-1);
        presetList->clearSelection();
        populateFields();
    });
    connect(saveButton, &QPushButton::clicked, &dialog, [this, &dialog, presetList,
            nameEdit, payloadEdit, modeCombo, lineEndingCombo, &editedPresets, &populateFields]() {
        const QString name = nameEdit->text().trimmed();
        if (name.isEmpty() || payloadEdit->text().isEmpty()) {
            QMessageBox::warning(&dialog, "Preset Error", "Name and payload are required.");
            return;
        }

        const int selectedRow = presetList->currentRow();
        for (int i = 0; i < editedPresets.size(); ++i) {
            if (i != selectedRow
                && editedPresets[i].name.compare(name, Qt::CaseInsensitive) == 0) {
                QMessageBox::warning(&dialog, "Preset Error", "Preset names must be unique.");
                return;
            }
        }

        const SendPreset preset{
            name,
            payloadEdit->text(),
            modeCombo->currentData().toBool(),
            lineEndingCombo->currentData().toByteArray()
        };
        int row = selectedRow;
        if (row >= 0 && row < editedPresets.size()) {
            editedPresets[row] = preset;
        } else {
            row = editedPresets.size();
            editedPresets.append(preset);
        }

        presetList->clear();
        for (const SendPreset &item : editedPresets) presetList->addItem(item.name);
        presetList->setCurrentRow(row);
        populateFields();
    });
    connect(deleteButton, &QPushButton::clicked, &dialog, [presetList, &editedPresets,
            &populateFields]() {
        const int row = presetList->currentRow();
        if (row < 0 || row >= editedPresets.size()) return;
        editedPresets.removeAt(row);
        delete presetList->takeItem(row);
        if (editedPresets.isEmpty()) {
            presetList->setCurrentRow(-1);
            populateFields();
        } else {
            presetList->setCurrentRow(qMin(row, editedPresets.size() - 1));
        }
    });

    if (!editedPresets.isEmpty()) presetList->setCurrentRow(0);
    else populateFields();

    if (dialog.exec() == QDialog::Accepted) {
        m_sendPresets = editedPresets;
        saveSendPresets();
        rebuildSendPresetsMenu();
    }
}

void MainWindow::loadConnectionProfiles() {
    m_connectionProfiles.clear();
    m_connectionProfileCombo->clear();
    m_connectionProfileCombo->addItem("Select profile", QString());

    QSettings settings("SerialTerminal", "SerialTerminal");
    const int count = settings.beginReadArray("connectionProfiles");
    for (int i = 0; i < count; ++i) {
        settings.setArrayIndex(i);
        ConnectionProfile profile;
        profile.name = settings.value("name").toString().trimmed();
        profile.port = settings.value("port").toString();
        profile.baudRate = settings.value("baudRate", 115200).toInt();
        profile.spyMode = settings.value("spyMode", false).toBool();
        if (profile.name.isEmpty() || profile.port.isEmpty() || profile.baudRate <= 0
            || m_baudCombo->findText(QString::number(profile.baudRate)) < 0) {
            qWarning() << "Ignoring invalid connection profile at index" << i;
            continue;
        }
        m_connectionProfiles.append(profile);
        m_connectionProfileCombo->addItem(profile.name, profile.name);
    }
    settings.endArray();
}

void MainWindow::saveConnectionProfiles() {
    QSettings settings("SerialTerminal", "SerialTerminal");
    settings.beginWriteArray("connectionProfiles", m_connectionProfiles.size());
    for (int i = 0; i < m_connectionProfiles.size(); ++i) {
        settings.setArrayIndex(i);
        const ConnectionProfile &profile = m_connectionProfiles[i];
        settings.setValue("name", profile.name);
        settings.setValue("port", profile.port);
        settings.setValue("baudRate", profile.baudRate);
        settings.setValue("spyMode", profile.spyMode);
    }
    settings.endArray();
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        qWarning() << "Failed to save connection profiles:" << settings.status();
        statusBar()->showMessage("Could not save connection profiles.", 5000);
    }
}

void MainWindow::restoreLastConnectionProfile() {
    QSettings settings("SerialTerminal", "SerialTerminal");
    const QString lastProfile = settings.value("connectionProfiles/lastSelected").toString();
    const int index = m_connectionProfileCombo->findData(lastProfile);
    if (index > 0) applyConnectionProfile(index);
}

void MainWindow::applyConnectionProfile(int index) {
    const int profileIndex = index - 1;
    if (m_isConnected || profileIndex < 0 || profileIndex >= m_connectionProfiles.size()) return;

    const ConnectionProfile &profile = m_connectionProfiles[profileIndex];
    int portIndex = m_portCombo->findData(profile.port);
    if (portIndex < 0) {
        m_portCombo->addItem(profile.port, profile.port);
        portIndex = m_portCombo->count() - 1;
    }
    m_portCombo->setCurrentIndex(portIndex);
    m_commandLinePort.clear();
    m_baudCombo->setCurrentText(QString::number(profile.baudRate));
    m_spyModeCheck->setChecked(profile.spyMode && m_spyModeCheck->isEnabled());
    m_connectionProfileCombo->setCurrentIndex(index);

    QSettings settings("SerialTerminal", "SerialTerminal");
    settings.setValue("connectionProfiles/lastSelected", profile.name);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        qWarning() << "Failed to save selected connection profile:" << settings.status();
        statusBar()->showMessage("Could not save the selected connection profile.", 5000);
    }
}

void MainWindow::saveCurrentConnectionProfile() {
    const QString port = m_commandLinePort.isEmpty()
        ? selectedPort()
        : m_commandLinePort;
    if (port.isEmpty()) {
        QMessageBox::warning(this, "Profile Error", "Select a port before saving a profile.");
        return;
    }

    const QString initialName = m_connectionProfileCombo->currentIndex() > 0
        ? m_connectionProfileCombo->currentText() : QString();
    bool accepted = false;
    const QString name = QInputDialog::getText(
        this, "Save Connection Profile", "Profile name:", QLineEdit::Normal,
        initialName, &accepted).trimmed();
    if (!accepted) return;
    if (name.isEmpty()) {
        QMessageBox::warning(this, "Profile Error", "A profile name is required.");
        return;
    }

    bool baudOk = false;
    const int baudRate = m_baudCombo->currentText().toInt(&baudOk);
    if (!baudOk || baudRate <= 0) {
        QMessageBox::warning(this, "Profile Error", "Select a valid baud rate.");
        return;
    }

    int existingIndex = -1;
    for (int i = 0; i < m_connectionProfiles.size(); ++i) {
        if (m_connectionProfiles[i].name.compare(name, Qt::CaseInsensitive) == 0) {
            existingIndex = i;
            break;
        }
    }
    if (existingIndex >= 0
        && QMessageBox::question(
               this, "Replace Profile", "A profile with this name already exists. Replace it?")
            != QMessageBox::Yes) {
        return;
    }

    const ConnectionProfile profile{
        name,
        port,
        baudRate,
        m_spyModeCheck->isChecked()
    };
    if (existingIndex >= 0) {
        m_connectionProfiles[existingIndex] = profile;
    } else {
        m_connectionProfiles.append(profile);
        existingIndex = m_connectionProfiles.size() - 1;
    }

    m_connectionProfileCombo->clear();
    m_connectionProfileCombo->addItem("Select profile", QString());
    for (const ConnectionProfile &item : m_connectionProfiles) {
        m_connectionProfileCombo->addItem(item.name, item.name);
    }
    m_connectionProfileCombo->setCurrentIndex(existingIndex + 1);
    saveConnectionProfiles();

    QSettings settings("SerialTerminal", "SerialTerminal");
    settings.setValue("connectionProfiles/lastSelected", profile.name);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        qWarning() << "Failed to save selected connection profile:" << settings.status();
        statusBar()->showMessage("Could not save the selected connection profile.", 5000);
    }
    updateConnectionProfileControls();
}

void MainWindow::deleteCurrentConnectionProfile() {
    const int index = m_connectionProfileCombo->currentIndex() - 1;
    if (index < 0 || index >= m_connectionProfiles.size()) return;

    const QString name = m_connectionProfiles[index].name;
    if (QMessageBox::question(
            this, "Delete Profile", QString("Delete the profile \"%1\"?").arg(name))
        != QMessageBox::Yes) {
        return;
    }

    m_connectionProfiles.removeAt(index);
    m_connectionProfileCombo->removeItem(index + 1);
    m_connectionProfileCombo->setCurrentIndex(0);
    saveConnectionProfiles();

    QSettings settings("SerialTerminal", "SerialTerminal");
    settings.remove("connectionProfiles/lastSelected");
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        qWarning() << "Failed to remove selected connection profile:" << settings.status();
        statusBar()->showMessage("Could not update connection profile settings.", 5000);
    }
    updateConnectionProfileControls();
}

void MainWindow::updateConnectionProfileControls() {
    const bool enabled = !m_isConnected;
    m_connectionProfileCombo->setEnabled(enabled);
    m_saveProfileBtn->setEnabled(enabled);
    m_deleteProfileBtn->setEnabled(enabled && m_connectionProfileCombo->currentIndex() > 0);
}

void MainWindow::setSearchBarVisible(bool visible) {
    m_searchBar->setVisible(visible);
    if (visible) {
        m_searchInput->setFocus();
        m_searchInput->selectAll();
        updateSearchResults(true);
        return;
    }

    m_searchRefreshTimer->stop();
    m_searchMatches.clear();
    m_currentSearchMatch = -1;
    m_searchStatus->clear();
    m_terminalDisplay->setExtraSelections({});
}

void MainWindow::updateSearchResults(bool selectFirst) {
    m_searchMatches.clear();
    const QString query = m_searchInput->text();
    if (query.isEmpty()) {
        m_currentSearchMatch = -1;
        m_searchStatus->clear();
        updateSearchHighlights(false);
        return;
    }

    QTextDocument::FindFlags flags;
    if (m_searchCaseSensitiveCheck->isChecked()) {
        flags |= QTextDocument::FindCaseSensitively;
    }
    if (m_searchExactMatchCheck->isChecked()) {
        flags |= QTextDocument::FindWholeWords;
    }

    QTextDocument *document = m_terminalDisplay->document();
    QTextCursor cursor(document);
    cursor.movePosition(QTextCursor::Start);
    while (true) {
        const QTextCursor match = document->find(query, cursor, flags);
        if (match.isNull()) break;
        m_searchMatches.append(match);
        cursor.setPosition(match.selectionEnd());
    }

    if (m_searchMatches.isEmpty()) {
        m_currentSearchMatch = -1;
        m_searchStatus->setText("No matches");
    } else {
        if (selectFirst || m_currentSearchMatch < 0) {
            m_currentSearchMatch = 0;
        } else {
            m_currentSearchMatch = qMin(m_currentSearchMatch, m_searchMatches.size() - 1);
        }
        m_searchStatus->setText(
            QString("%1 / %2").arg(m_currentSearchMatch + 1).arg(m_searchMatches.size()));
    }
    updateSearchHighlights(selectFirst);
}

void MainWindow::navigateSearchResults(int direction) {
    if (m_searchMatches.isEmpty()) {
        updateSearchResults(true);
        return;
    }

    m_currentSearchMatch = (m_currentSearchMatch + direction + m_searchMatches.size())
        % m_searchMatches.size();
    m_searchStatus->setText(
        QString("%1 / %2").arg(m_currentSearchMatch + 1).arg(m_searchMatches.size()));
    updateSearchHighlights(true);
}

void MainWindow::updateSearchHighlights(bool revealCurrent) {
    QList<QTextEdit::ExtraSelection> selections;
    const bool dark = m_themeCombo->currentData().toString() == "dark";
    for (int i = 0; i < m_searchMatches.size(); ++i) {
        QTextEdit::ExtraSelection selection;
        selection.cursor = m_searchMatches[i];
        QTextCharFormat format;
        const bool current = i == m_currentSearchMatch;
        format.setBackground(QColor(current
            ? (dark ? "#947523" : "#ffd54f")
            : (dark ? "#5b5129" : "#fff1a8")));
        format.setForeground(QColor(dark ? "#f4f1e8" : "#252525"));
        selection.format = format;
        selections.append(selection);
    }
    m_terminalDisplay->setExtraSelections(selections);

    if (revealCurrent && m_currentSearchMatch >= 0
        && m_currentSearchMatch < m_searchMatches.size()) {
        m_terminalDisplay->setTextCursor(m_searchMatches[m_currentSearchMatch]);
        m_terminalDisplay->ensureCursorVisible();
    }
}

bool MainWindow::createSpyPty(QString &error) {
#ifdef Q_OS_LINUX
    closeSpyPty();
    const int master = ::posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (master < 0) {
        error = QString::fromLocal8Bit(std::strerror(errno));
        return false;
    }
    if (::grantpt(master) != 0 || ::unlockpt(master) != 0) {
        error = QString::fromLocal8Bit(std::strerror(errno));
        ::close(master);
        return false;
    }

    char slavePath[256];
    const int pathResult = ::ptsname_r(master, slavePath, sizeof(slavePath));
    if (pathResult != 0) {
        error = QString::fromLocal8Bit(std::strerror(pathResult));
        ::close(master);
        return false;
    }

    const int slave = ::open(slavePath, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (slave < 0) {
        error = QString::fromLocal8Bit(std::strerror(errno));
        ::close(master);
        return false;
    }
    termios settings{};
    if (::tcgetattr(slave, &settings) != 0) {
        error = QString::fromLocal8Bit(std::strerror(errno));
        ::close(slave);
        ::close(master);
        return false;
    }
    ::cfmakeraw(&settings);
    if (::tcsetattr(slave, TCSANOW, &settings) != 0) {
        error = QString::fromLocal8Bit(std::strerror(errno));
        ::close(slave);
        ::close(master);
        return false;
    }

    m_spyPtyMaster = master;
    m_spyPtySlave = slave;
    m_spyPtyPath = QString::fromLocal8Bit(slavePath);
    m_spyReadNotifier = new QSocketNotifier(master, QSocketNotifier::Read, this);
    m_spyWriteNotifier = new QSocketNotifier(master, QSocketNotifier::Write, this);
    m_spyWriteNotifier->setEnabled(false);
    connect(m_spyReadNotifier, &QSocketNotifier::activated, this,
            [this](QSocketDescriptor, QSocketNotifier::Type) { readSpyPty(); });
    connect(m_spyWriteNotifier, &QSocketNotifier::activated, this,
            [this](QSocketDescriptor, QSocketNotifier::Type) { drainSpyPtyOutput(); });
    m_spyPortDisplay->setText(m_spyPtyPath);
    updateSpyModeUi();
    statusBar()->showMessage("Spy proxy ready. Connect the other app to " + m_spyPtyPath);
    logEvent("INFO", ("Spy proxy app port: " + m_spyPtyPath).toUtf8());
    if (m_enableSpyAlias) requestSpyTtyAlias(m_spyPtyPath);
    return true;
#else
    error = "Spy mode is only supported on Linux.";
    return false;
#endif
}

void MainWindow::requestSpyTtyAlias(const QString &ptyPath) {
#ifdef Q_OS_LINUX
    const QString pkexec = QStandardPaths::findExecutable("pkexec");
    const QString program = pkexec.isEmpty()
        ? QCoreApplication::applicationFilePath()
        : pkexec;
    if (pkexec.isEmpty() && ::geteuid() != 0) {
        qWarning() << "pkexec is unavailable; using the PTY path" << ptyPath;
        statusBar()->showMessage(
            "Could not create /dev/ttySpy0 (pkexec unavailable); use " + ptyPath);
        return;
    }

    auto *process = new QProcess(this);
    m_spyAliasProcess = process;
    const QStringList arguments = pkexec.isEmpty()
        ? QStringList{"--set-spy-alias", ptyPath}
        : QStringList{QCoreApplication::applicationFilePath(), "--set-spy-alias", ptyPath};
    connect(process, &QProcess::finished, this,
            [this, process, ptyPath](int exitCode, QProcess::ExitStatus exitStatus) {
                if (m_spyAliasProcess == process) m_spyAliasProcess = nullptr;
                const bool created = exitStatus == QProcess::NormalExit && exitCode == 0;
                if (created && m_spyPtyPath == ptyPath && m_spyPtyMaster >= 0) {
                    m_spyAliasActive = true;
                    m_spyPortDisplay->setText("/dev/ttySpy0");
                    statusBar()->showMessage(
                        "Spy proxy ready at /dev/ttySpy0 (PTY: " + ptyPath + ")");
                    logEvent("INFO", QStringLiteral("Spy PTY alias: /dev/ttySpy0").toUtf8());
                } else if (created) {
                    requestSpyTtyAliasRemoval(ptyPath);
                } else if (!created) {
                    const QString detail = QString::fromLocal8Bit(process->readAllStandardError()).trimmed();
                    qWarning() << "Could not create /dev/ttySpy0:"
                               << (detail.isEmpty() ? QString("authorization denied or alias unavailable")
                                                    : detail);
                    if (m_spyPtyPath == ptyPath) {
                        statusBar()->showMessage(
                            "Using " + ptyPath + "; /dev/ttySpy0 alias was not created.");
                    }
                }
                process->deleteLater();
            });
    connect(process, &QProcess::errorOccurred, this,
            [this, process, ptyPath](QProcess::ProcessError error) {
                if (error != QProcess::FailedToStart) return;
                if (m_spyAliasProcess == process) m_spyAliasProcess = nullptr;
                qWarning() << "Could not start privileged PTY alias helper:"
                           << process->errorString();
                if (m_spyPtyPath == ptyPath) {
                    statusBar()->showMessage(
                        "Using " + ptyPath + "; could not start /dev/ttySpy0 helper.");
                }
                process->deleteLater();
            });
    process->start(program, arguments);
#else
    Q_UNUSED(ptyPath);
#endif
}

void MainWindow::requestSpyTtyAliasRemoval(const QString &ptyPath) {
#ifdef Q_OS_LINUX
    const QString pkexec = QStandardPaths::findExecutable("pkexec");
    const QString program = pkexec.isEmpty()
        ? QCoreApplication::applicationFilePath()
        : pkexec;
    if (pkexec.isEmpty() && ::geteuid() != 0) {
        qCritical() << "Cannot remove /dev/ttySpy0 because pkexec is unavailable.";
        if (!m_destroying) {
            statusBar()->showMessage("Could not remove /dev/ttySpy0; remove the stale alias manually.");
        }
        return;
    }

    const QStringList arguments = pkexec.isEmpty()
        ? QStringList{"--remove-spy-alias", ptyPath}
        : QStringList{QCoreApplication::applicationFilePath(), "--remove-spy-alias", ptyPath};
    if (m_destroying) {
        qint64 processId = 0;
        if (!QProcess::startDetached(program, arguments, QString(), &processId)) {
            qCritical() << "Could not launch helper to remove /dev/ttySpy0.";
        }
        return;
    }

    auto *process = new QProcess(this);
    connect(process, &QProcess::finished, this,
            [this, process](int exitCode, QProcess::ExitStatus exitStatus) {
                if (exitStatus != QProcess::NormalExit || exitCode != 0) {
                    const QString detail =
                        QString::fromLocal8Bit(process->readAllStandardError()).trimmed();
                    qWarning() << "Could not remove /dev/ttySpy0:"
                               << (detail.isEmpty() ? QString("authorization denied")
                                                    : detail);
                    statusBar()->showMessage(
                        "Could not remove /dev/ttySpy0; remove the stale alias manually.");
                }
                process->deleteLater();
            });
    connect(process, &QProcess::errorOccurred, this,
            [this, process](QProcess::ProcessError error) {
                if (error != QProcess::FailedToStart) return;
                qCritical() << "Could not start helper to remove /dev/ttySpy0:"
                            << process->errorString();
                if (!m_destroying) {
                    statusBar()->showMessage("Could not start /dev/ttySpy0 cleanup helper.");
                }
                process->deleteLater();
            });
    process->start(program, arguments);
#else
    Q_UNUSED(ptyPath);
#endif
}

void MainWindow::closeSpyPty() {
#ifdef Q_OS_LINUX
    const QString ptyPath = m_spyPtyPath;
    if (m_spyAliasProcess && m_spyAliasProcess->state() != QProcess::NotRunning) {
        m_spyAliasProcess->terminate();
        if (!m_spyAliasProcess->waitForFinished(1000)) {
            m_spyAliasProcess->kill();
            m_spyAliasProcess->waitForFinished(1000);
        }
        m_spyAliasProcess = nullptr;
    }
    char aliasTarget[256];
    const ssize_t aliasLength =
        ::readlink("/dev/ttySpy0", aliasTarget, sizeof(aliasTarget) - 1);
    if (m_spyAliasActive
        || (aliasLength >= 0
            && QString::fromLocal8Bit(aliasTarget, aliasLength) == ptyPath)) {
        requestSpyTtyAliasRemoval(ptyPath);
    }
    m_spyAliasActive = false;
    delete m_spyReadNotifier;
    delete m_spyWriteNotifier;
    m_spyReadNotifier = nullptr;
    m_spyWriteNotifier = nullptr;
    if (m_spyPtySlave >= 0) ::close(m_spyPtySlave);
    if (m_spyPtyMaster >= 0) ::close(m_spyPtyMaster);
#endif
    m_spyPtySlave = -1;
    m_spyPtyMaster = -1;
    m_spyPtyPath.clear();
    m_spyPtyOutput.clear();
    m_spyPtyOutputOffset = 0;
    if (m_spyPortDisplay) m_spyPortDisplay->clear();
    if (m_spyPortLabel) m_spyPortLabel->hide();
    if (m_spyPortDisplay) m_spyPortDisplay->hide();
}

void MainWindow::readSpyPty() {
#ifdef Q_OS_LINUX
    char buffer[8192];
    while (m_spyPtyMaster >= 0) {
        const ssize_t count = ::read(m_spyPtyMaster, buffer, sizeof(buffer));
        if (count > 0) {
            const QByteArray data(buffer, static_cast<qsizetype>(count));
            const bool queued = QMetaObject::invokeMethod(
                m_worker, "writeData", Q_ARG(QByteArray, data));
            if (!queued) {
                qCritical() << "Failed to forward spy PTY data to the serial port.";
                statusBar()->showMessage("Failed to forward app data to the serial port.");
                break;
            }
            logEvent("TX", data);
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (count < 0) {
            const QString error = QString::fromLocal8Bit(std::strerror(errno));
            qCritical() << "Failed to read spy PTY:" << error;
            statusBar()->showMessage("Spy PTY read failed: " + error);
        }
        return;
    }
#endif
}

void MainWindow::forwardToSpyPty(const QByteArray &data) {
#ifdef Q_OS_LINUX
    constexpr qsizetype maxPendingBytes = 1024 * 1024;
    if (m_spyPtyOutputOffset > 0
        && (m_spyPtyOutputOffset > 65536
            || m_spyPtyOutputOffset * 2 > m_spyPtyOutput.size())) {
        m_spyPtyOutput.remove(0, m_spyPtyOutputOffset);
        m_spyPtyOutputOffset = 0;
    }
    if (data.size() > maxPendingBytes - (m_spyPtyOutput.size() - m_spyPtyOutputOffset)) {
        qCritical() << "Spy PTY output exceeded the 1 MiB pending-data limit.";
        statusBar()->showMessage("Spy PTY client is not keeping up; disconnecting to avoid lost data.");
        QMetaObject::invokeMethod(m_worker, "disconnectPort");
        return;
    }
    m_spyPtyOutput.append(data);
    drainSpyPtyOutput();
#else
    Q_UNUSED(data);
#endif
}

void MainWindow::drainSpyPtyOutput() {
#ifdef Q_OS_LINUX
    while (m_spyPtyMaster >= 0 && m_spyPtyOutputOffset < m_spyPtyOutput.size()) {
        const ssize_t count = ::write(
            m_spyPtyMaster,
            m_spyPtyOutput.constData() + m_spyPtyOutputOffset,
            static_cast<size_t>(m_spyPtyOutput.size() - m_spyPtyOutputOffset));
        if (count > 0) {
            m_spyPtyOutputOffset += count;
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            m_spyWriteNotifier->setEnabled(true);
            return;
        }
        const QString error = QString::fromLocal8Bit(std::strerror(errno));
        qCritical() << "Failed to write serial data to spy PTY:" << error;
        statusBar()->showMessage("Spy PTY write failed: " + error);
        QMetaObject::invokeMethod(m_worker, "disconnectPort");
        return;
    }
    m_spyPtyOutput.clear();
    m_spyPtyOutputOffset = 0;
    if (m_spyWriteNotifier) m_spyWriteNotifier->setEnabled(false);
#endif
}

void MainWindow::handleDataReceived(const QByteArray &data) {
    if (data.isEmpty()) return;
    if (m_spyPtyMaster >= 0) forwardToSpyPty(data);
    if (!m_hysteresisEnabledCheck->isChecked()) {
        m_liveRenderBuffer.append(data);
        if (!m_liveRenderTimer->isActive()) m_liveRenderTimer->start(16);
        return;
    }

    m_receiveBuffer.append(data);
    m_receiveTimer->start(m_hysteresisSpin->value());
}

void MainWindow::flushReceiveBuffer() {
    if (m_receiveBuffer.isEmpty()) return;
    logEvent("RX", m_receiveBuffer);
    m_receiveBuffer.clear();
}

void MainWindow::flushLiveRenderBuffer() {
    if (m_liveRenderBuffer.isEmpty()) return;
    logEvent("RX", m_liveRenderBuffer, true);
    m_liveRenderBuffer.clear();
}

void MainWindow::sendData() {
    QString text = m_sendInput->currentText();
    if (text.isEmpty()) return;

    QByteArray data;

    if (m_sendHexRadio->isChecked()) {
        QString clean = text.toUpper();
        clean.remove(QRegularExpression("[^0-9A-F]"));
        if (clean.length() % 2 != 0) {
            QMessageBox::warning(this, "Format Error", "Hex string must have an even number of characters.");
            return;
        }
        data = QByteArray::fromHex(clean.toUtf8());
        if (data.isEmpty()) {
            QMessageBox::warning(this, "Format Error", "Invalid hex format.");
            return;
        }
    } else {
        data = text.toUtf8();
        data.append(m_lineEndingCombo->currentData().toByteArray());
    }

    QMetaObject::invokeMethod(m_worker, "writeData", Q_ARG(QByteArray, data));
    logEvent("TX", data);

    // Update history
    int existingIndex = m_sendInput->findText(text);
    if (existingIndex != -1) {
        m_sendInput->removeItem(existingIndex);
    }
    m_sendInput->insertItem(0, text);
    m_sendInput->setCurrentText(text);
    
    while (m_sendInput->count() > 50) {
        m_sendInput->removeItem(m_sendInput->count() - 1);
    }

    saveSendHistory();
}

void MainWindow::logEvent(const QString &type, const QByteArray &data, bool streaming) {
    LogEntry entry = { type, data, streaming };
    const qsizetype historyIndex = m_logEntries.size();
    m_logEntries.append(entry);
    if (m_rebuilding) {
        m_liveEntriesDuringRebuild.append(historyIndex);
        return;
    }
    enqueueRenderEntry(entry, historyIndex);
}

void MainWindow::enqueueRenderEntry(const LogEntry &entry, qsizetype historyIndex,
                                    bool scroll) {
    PendingRenderEntry pending;
    pending.entry = entry;
    pending.historyIndex = historyIndex;
    pending.scroll = scroll;
    pending.hexMode = m_hexCheck->isChecked();
    pending.decoderName = m_decoderCombo->currentText();

    const bool streamingRx = entry.streaming && entry.type == "RX";
    if (entry.type != "INFO" && !pending.hexMode && pending.decoderName != "None") {
        pending.decoderRequired = true;
        pending.streamingDecoder = streamingRx;
        pending.cacheDecoderResult = !streamingRx;

        if (pending.cacheDecoderResult) {
            const auto decoderCache = m_decoderCache.constFind(pending.decoderName);
            if (decoderCache != m_decoderCache.cend()) {
                const auto cached = decoderCache->constFind(entry.data);
                if (cached != decoderCache->cend()) pending.decodedText = cached.value();
            }
        }
    }

    m_pendingRenderEntries.enqueue(pending);
    flushPendingRenderEntries();
}

void MainWindow::flushPendingRenderEntries() {
    while (!m_pendingRenderEntries.isEmpty()) {
        PendingRenderEntry &pending = m_pendingRenderEntries.head();
        if (pending.decoderRequired && !pending.decodedText.has_value()) {
            if (pending.cacheDecoderResult) {
                const auto decoderCache = m_decoderCache.constFind(pending.decoderName);
                if (decoderCache != m_decoderCache.cend()) {
                    const auto cached = decoderCache->constFind(pending.entry.data);
                    if (cached != decoderCache->cend()) {
                        pending.decodedText = cached.value();
                        continue;
                    }
                }
            }

            if (m_decoderRequestInFlight) return;

            pending.requestId = ++m_nextDecodeRequestId;
            m_decoderRequestInFlight = true;
            m_inFlightDecodeId = pending.requestId;

            const quint64 generation = m_decoderGeneration;
            const quint64 requestId = pending.requestId;
            const QString decoderName = pending.decoderName;
            const QByteArray data = pending.entry.data;
            const bool streaming = pending.streamingDecoder;
            const bool queued = QMetaObject::invokeMethod(
                m_decoderWorker,
                [this, generation, requestId, decoderName, data, streaming]() {
                    const QString decodedText = streaming
                        ? PluginManager::instance().decodeStream(decoderName, data)
                        : PluginManager::instance().decode(decoderName, data);
                    const bool resultQueued = QMetaObject::invokeMethod(
                        this,
                        [this, generation, requestId, decodedText]() {
                            handleDecodedEntry(generation, requestId, decodedText);
                        },
                        Qt::QueuedConnection);
                    if (!resultQueued) {
                        qCritical() << "Failed to return decoded serial data to the UI thread.";
                    }
                },
                Qt::QueuedConnection);

            if (!queued) {
                m_decoderRequestInFlight = false;
                m_inFlightDecodeId = 0;
                pending.cacheDecoderResult = false;
                pending.decodedText = QStringLiteral("[ERROR: failed to queue decoder request]");
                qCritical() << "Failed to queue serial data for decoder" << decoderName;
                continue;
            }
            return;
        }

        renderEntry(pending);
        m_pendingRenderEntries.dequeue();
    }

    finishRebuildIfReady();
}

void MainWindow::handleDecodedEntry(quint64 generation, quint64 requestId,
                                    const QString &decodedText) {
    if (generation != m_decoderGeneration) return;
    if (!m_decoderRequestInFlight || requestId != m_inFlightDecodeId) return;

    m_decoderRequestInFlight = false;
    m_inFlightDecodeId = 0;
    if (m_pendingRenderEntries.isEmpty()
        || m_pendingRenderEntries.head().requestId != requestId) {
        qCritical() << "Decoder response did not match the pending terminal entry.";
        if (!m_pendingRenderEntries.isEmpty()) {
            PendingRenderEntry &pending = m_pendingRenderEntries.head();
            if (pending.decoderRequired && !pending.decodedText.has_value()) {
                pending.cacheDecoderResult = false;
                pending.decodedText = QStringLiteral("[ERROR: decoder response mismatch]");
            }
        }
        flushPendingRenderEntries();
        return;
    }

    PendingRenderEntry &pending = m_pendingRenderEntries.head();
    pending.decodedText = decodedText;
    if (pending.historyIndex >= 0 && pending.historyIndex < m_logEntries.size()) {
        LogEntry &historyEntry = m_logEntries[pending.historyIndex];
        historyEntry.decodedText = decodedText;
        historyEntry.decodedDecoder = pending.decoderName;
        historyEntry.decodedTextAvailable = true;
    }
    if (pending.cacheDecoderResult) {
        QHash<QByteArray, QString> &cache = m_decoderCache[pending.decoderName];
        if (cache.size() >= 5000) cache.clear();
        cache.insert(pending.entry.data, decodedText);
    }

    flushPendingRenderEntries();
}

void MainWindow::finishRebuildIfReady() {
    if (!m_rebuilding || !m_rebuildSubmissionComplete
        || !m_pendingRenderEntries.isEmpty() || m_decoderRequestInFlight) {
        return;
    }

    m_rebuilding = false;
    m_rebuildSubmissionComplete = false;

    loadRecentHistoryPage(m_rebuildEntryCount);

    QList<qsizetype> liveEntries;
    liveEntries.swap(m_liveEntriesDuringRebuild);
    for (const qsizetype historyIndex : liveEntries) {
        if (historyIndex >= 0 && historyIndex < m_logEntries.size()) {
            enqueueRenderEntry(m_logEntries[historyIndex], historyIndex);
        }
    }

    m_terminalDisplay->verticalScrollBar()->setValue(
        m_terminalDisplay->verticalScrollBar()->maximum());
}

void MainWindow::renderEntry(const PendingRenderEntry &pending) {
    const LogEntry &entry = pending.entry;
    const qsizetype historyIndex = pending.historyIndex;
    const QString decodedText = pending.decodedText.value_or(QString());

    if (pending.decoderName != "None" && !pending.hexMode && entry.type != "INFO"
        && !pending.decodedText.has_value()) {
        qCritical() << "Missing decoder output for" << pending.decoderName;
        return;
    }

    if (historyIndex >= 0 && historyIndex < m_logEntries.size()
        && pending.decodedText.has_value()) {
        LogEntry &historyEntry = m_logEntries[historyIndex];
        historyEntry.decodedText = decodedText;
        historyEntry.decodedDecoder = pending.decoderName;
        historyEntry.decodedTextAvailable = true;
    }

    if (m_rebuilding) {
        m_rebuildLineOpen = lineOpenAfterEntry(
            entry, pending.hexMode, pending.decoderName, decodedText, m_rebuildLineOpen);
        if (historyIndex >= 0 && historyIndex < m_logEntries.size()) {
            m_logEntries[historyIndex].lineOpenAfter = m_rebuildLineOpen;
            m_lastProcessedHistoryEnd = qMax(m_lastProcessedHistoryEnd, historyIndex + 1);
        }
        return;
    }

    bool atBottom = false;
    QScrollBar *vBar = m_terminalDisplay->verticalScrollBar();
    atBottom = vBar->value() >= (vBar->maximum() - 10);

    if (historyIndex >= 0 && historyIndex < m_logEntries.size()) {
        const bool previousLineOpen = historyIndex == 0
            ? false
            : m_logEntries[historyIndex - 1].lineOpenAfter;
        m_logEntries[historyIndex].lineOpenAfter = lineOpenAfterEntry(
            entry, pending.hexMode, pending.decoderName, decodedText, previousLineOpen);
        m_lastProcessedHistoryEnd = qMax(m_lastProcessedHistoryEnd, historyIndex + 1);

        if (!m_loadingHistoryPage && historyIndex >= m_displayEndIndex) {
            if (!atBottom) return;
            if (historyIndex > m_displayEndIndex) {
                loadRecentHistoryPage(historyIndex + 1);
                return;
            }
        }
    }

    bool lineOpen = m_terminalLineOpen;
    const QString renderedText = formatEntryText(
        entry, pending.hexMode, pending.decoderName, decodedText, lineOpen);
    m_terminalLineOpen = lineOpen;

    if (historyIndex >= 0 && historyIndex < m_logEntries.size()) {
        m_logEntries[historyIndex].lineOpenAfter = lineOpen;
        if (historyIndex == m_displayEndIndex) ++m_displayEndIndex;
    }

    QTextCursor termCursor(m_terminalDisplay->document());
    termCursor.movePosition(QTextCursor::End);
    insertHistoryText(termCursor, renderedText, entry.type);

    if (pending.scroll && atBottom) {
        m_terminalDisplay->ensureCursorVisible();
        vBar->setValue(vBar->maximum());

        const qsizetype trimTargetStart = historyPageStart(m_displayEndIndex, 6);
        if (trimTargetStart > m_displayStartIndex) {
            loadRecentHistoryPage(m_displayEndIndex);
        }
    }
}

QString MainWindow::formatEntryText(const LogEntry &entry, bool hexMode,
                                    const QString &decoderName,
                                    const QString &decodedText,
                                    bool &lineOpen) const {
    const bool streamingRx = entry.streaming && entry.type == "RX";
    QString dataText;
    if (entry.type == "INFO") {
        dataText = QString::fromUtf8(entry.data);
    } else if (hexMode) {
        dataText = entry.data.toHex(' ').toUpper();
        if (streamingRx && lineOpen && !dataText.isEmpty()) dataText.prepend(' ');
    } else {
        if (decoderName != "None") {
            dataText = decodedText;
        } else {
            dataText = QString::fromUtf8(entry.data).replace("\r\n", "\n").replace('\r', '\n');
        }
    }
    if (streamingRx && dataText.isEmpty()) return {};
    if (!streamingRx && !dataText.endsWith('\n')) dataText.append('\n');
    const bool endsWithNewline = dataText.endsWith('\n');

    QStringList lines = dataText.split('\n');
    if (endsWithNewline) lines.removeLast();
    if (lines.isEmpty()) lines.append("");

    QString renderedText;
    for (int i = 0; i < lines.size(); ++i) {
        const bool continuesLine = streamingRx && i == 0 && lineOpen;
        if (!continuesLine && lineOpen) renderedText.append('\n');
        renderedText.append(lines[i]);

        const bool lineBreakAfter = i + 1 < lines.size() || endsWithNewline;
        if (lineBreakAfter) {
            renderedText.append('\n');
        }
        lineOpen = !lineBreakAfter;
    }

    return renderedText;
}

bool MainWindow::lineOpenAfterEntry(const LogEntry &entry, bool hexMode,
                                    const QString &decoderName,
                                    const QString &decodedText,
                                    bool lineOpen) const {
    if (!entry.streaming || entry.type != "RX") return false;
    if (entry.data.isEmpty()) return lineOpen;
    if (hexMode) return true;
    if (decoderName != "None") {
        return decodedText.isEmpty() ? lineOpen : !decodedText.endsWith('\n');
    }

    const char lastByte = entry.data.back();
    return lastByte != '\n' && lastByte != '\r';
}

qsizetype MainWindow::historyPageStart(qsizetype endIndex, int screenMultiplier) const {
    endIndex = qBound<qsizetype>(0, endIndex, m_logEntries.size());
    const int viewportHeight = qMax(100, m_terminalDisplay->viewport()->height());
    const int viewportWidth = qMax(200, m_terminalDisplay->viewport()->width());
    const int characterWidth = qMax(
        1, m_terminalDisplay->fontMetrics().horizontalAdvance(QLatin1Char('0')));
    const qsizetype visibleColumns = qMax<qsizetype>(20, viewportWidth / characterWidth);
    const qsizetype visibleRows = qMax<qsizetype>(1, viewportHeight / 13);
    const qsizetype targetRows = visibleRows * qMax(1, screenMultiplier);

    const bool hexMode = m_hexCheck->isChecked();
    const QString decoderName = m_decoderCombo->currentText();

    qsizetype visualRows = 0;
    qsizetype pendingLineChars = 0;
    bool hasPendingLine = false;

    const auto rowsForLength = [visibleColumns](qsizetype length) -> qsizetype {
        return qMax<qsizetype>(1, (length + visibleColumns - 1) / visibleColumns);
    };
    const auto flushPendingLine = [&]() {
        if (hasPendingLine) {
            visualRows += rowsForLength(pendingLineChars);
            pendingLineChars = 0;
            hasPendingLine = false;
        }
    };
    const auto currentTotalRows = [&]() -> qsizetype {
        return visualRows + (hasPendingLine ? rowsForLength(pendingLineChars) : 0);
    };
    const auto countQStringLines = [&](const QString &text, bool streaming) {
        if (streaming && text.isEmpty()) return;
        const qsizetype n = text.size();
        if (!streaming) {
            flushPendingLine();
            qsizetype segLen = 0;
            bool hadContent = false;
            for (qsizetype i = 0; i < n; ++i) {
                if (text[i] == QLatin1Char('\n')) {
                    visualRows += rowsForLength(segLen);
                    segLen = 0;
                    hadContent = true;
                } else {
                    ++segLen;
                }
            }
            if (segLen > 0 || !hadContent) {
                visualRows += rowsForLength(segLen);
            }
            return;
        }

        const qsizetype firstNewline = text.indexOf(QLatin1Char('\n'));
        if (firstNewline == -1) {
            pendingLineChars += n;
            hasPendingLine = true;
            return;
        }

        const qsizetype lastNewline = text.lastIndexOf(QLatin1Char('\n'));
        if (lastNewline + 1 < n) {
            pendingLineChars += n - (lastNewline + 1);
            hasPendingLine = true;
        }
        flushPendingLine();

        qsizetype segLen = 0;
        for (qsizetype i = firstNewline + 1; i <= lastNewline; ++i) {
            if (text[i] == QLatin1Char('\n')) {
                visualRows += rowsForLength(segLen);
                segLen = 0;
            } else {
                ++segLen;
            }
        }
        pendingLineChars = firstNewline;
        hasPendingLine = true;
    };

    qsizetype startIndex = endIndex;
    while (startIndex > 0 && currentTotalRows() < targetRows) {
        const LogEntry &entry = m_logEntries[--startIndex];
        const bool streamingRx = entry.streaming && entry.type == "RX";

        if (entry.type == "INFO") {
            countQStringLines(QString::fromUtf8(entry.data), false);
        } else if (hexMode) {
            if (streamingRx) {
                if (!entry.data.isEmpty()) {
                    pendingLineChars += entry.data.size() * 3;
                    hasPendingLine = true;
                }
            } else {
                flushPendingLine();
                const qsizetype hexChars = entry.data.isEmpty()
                    ? 0
                    : entry.data.size() * 3 - 1;
                visualRows += rowsForLength(hexChars);
            }
        } else if (decoderName != "None") {
            if (entry.decodedTextAvailable && entry.decodedDecoder == decoderName) {
                countQStringLines(entry.decodedText, streamingRx);
            } else if (!streamingRx) {
                flushPendingLine();
                visualRows += 1;
            }
        } else {
            const QByteArray &bytes = entry.data;
            const qsizetype n = bytes.size();
            if (!streamingRx) {
                flushPendingLine();
                qsizetype segLen = 0;
                bool hadBreak = false;
                for (qsizetype i = 0; i < n; ++i) {
                    const char ch = bytes[i];
                    if (ch == '\r' || ch == '\n') {
                        if (ch == '\r' && i + 1 < n && bytes[i + 1] == '\n') ++i;
                        visualRows += rowsForLength(segLen);
                        segLen = 0;
                        hadBreak = true;
                    } else if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) {
                        ++segLen;
                    }
                }
                if (segLen > 0 || !hadBreak) {
                    visualRows += rowsForLength(segLen);
                }
            } else if (n > 0) {
                qsizetype firstBreakEnd = -1;
                qsizetype firstSegLen = 0;
                qsizetype lastBreakEnd = -1;
                qsizetype lastSegLen = 0;

                for (qsizetype i = 0; i < n; ++i) {
                    const char ch = bytes[i];
                    if (ch == '\r' || ch == '\n') {
                        const qsizetype breakEnd = (ch == '\r' && i + 1 < n && bytes[i + 1] == '\n')
                            ? i + 2
                            : i + 1;
                        if (firstBreakEnd == -1) firstBreakEnd = breakEnd;
                        lastBreakEnd = breakEnd;
                        lastSegLen = 0;
                        i = breakEnd - 1;
                    } else if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) {
                        if (firstBreakEnd == -1) ++firstSegLen;
                        ++lastSegLen;
                    }
                }

                if (firstBreakEnd == -1) {
                    pendingLineChars += firstSegLen;
                    hasPendingLine = true;
                } else {
                    if (lastBreakEnd < n) {
                        pendingLineChars += lastSegLen;
                        hasPendingLine = true;
                    }
                    flushPendingLine();

                    qsizetype segLen = 0;
                    for (qsizetype i = firstBreakEnd; i < lastBreakEnd; ++i) {
                        const char ch = bytes[i];
                        if (ch == '\r' || ch == '\n') {
                            if (ch == '\r' && i + 1 < lastBreakEnd && bytes[i + 1] == '\n') ++i;
                            visualRows += rowsForLength(segLen);
                            segLen = 0;
                        } else if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) {
                            ++segLen;
                        }
                    }
                    pendingLineChars = firstSegLen;
                    hasPendingLine = true;
                }
            }
        }
    }

    return startIndex;
}

void MainWindow::loadRecentHistoryPage(qsizetype endIndex) {
    endIndex = qBound<qsizetype>(0, endIndex, m_logEntries.size());
    const qsizetype startIndex = historyPageStart(endIndex);
    const bool hexMode = m_hexCheck->isChecked();
    const QString decoderName = m_decoderCombo->currentText();

    if (!hexMode && decoderName != "None") {
        for (qsizetype historyIndex = startIndex; historyIndex < endIndex; ++historyIndex) {
            const LogEntry &entry = m_logEntries[historyIndex];
            if (entry.type != "INFO"
                && (!entry.decodedTextAvailable || entry.decodedDecoder != decoderName)) {
                qCritical() << "Missing cached decoder output for history entry"
                            << historyIndex << "and plugin" << decoderName;
                return;
            }
        }
    }

    m_loadingHistoryPage = true;
    m_terminalDisplay->clear();
    m_displayStartIndex = startIndex;
    m_displayEndIndex = endIndex;

    bool lineOpen = startIndex > 0
        ? m_logEntries[startIndex - 1].lineOpenAfter
        : false;

    QTextCursor cursor(m_terminalDisplay->document());
    cursor.beginEditBlock();
    cursor.movePosition(QTextCursor::End);
    for (qsizetype historyIndex = startIndex; historyIndex < endIndex; ++historyIndex) {
        const LogEntry &entry = m_logEntries[historyIndex];
        const QString decodedText = entry.decodedTextAvailable
                && entry.decodedDecoder == decoderName
            ? entry.decodedText
            : QString();
        const QString text = formatEntryText(entry, hexMode, decoderName, decodedText, lineOpen);
        insertHistoryText(cursor, text, entry.type);
        m_logEntries[historyIndex].lineOpenAfter = lineOpen;
    }
    cursor.endEditBlock();
    layoutInsertedBlocks(0, cursor.position());

    m_terminalLineOpen = lineOpen;
    m_lastProcessedHistoryEnd = qMax(m_lastProcessedHistoryEnd, endIndex);
    m_loadingHistoryPage = false;

    ensureScrollableHistoryIfNeeded();

    m_loadingHistoryPage = true;
    m_terminalDisplay->verticalScrollBar()->setValue(
        m_terminalDisplay->verticalScrollBar()->maximum());
    m_loadingHistoryPage = false;
}

void MainWindow::ensureScrollableHistoryIfNeeded() {
    if (m_rebuilding || m_loadingHistoryPage) return;
    QScrollBar *scrollBar = m_terminalDisplay->verticalScrollBar();
    while (m_displayStartIndex > 0 && scrollBar->maximum() <= scrollBar->minimum()) {
        const qsizetype beforeStart = m_displayStartIndex;
        loadOlderHistoryPage();
        if (m_displayStartIndex >= beforeStart) break;
    }
}

void MainWindow::layoutInsertedBlocks(int startPosition, int endPosition) {
    QAbstractTextDocumentLayout *layout = m_terminalDisplay->document()->documentLayout();
    if (!layout) return;

    QTextBlock block = m_terminalDisplay->document()->findBlock(startPosition);
    while (block.isValid() && block.position() <= endPosition) {
        layout->blockBoundingRect(block);
        block = block.next();
    }
}

void MainWindow::loadOlderHistoryPage() {
    if (m_displayStartIndex <= 0 || m_rebuilding || m_loadingHistoryPage) return;

    const qsizetype previousStart = m_displayStartIndex;
    const qsizetype pageStart = historyPageStart(previousStart);
    if (pageStart >= previousStart) return;

    const bool hexMode = m_hexCheck->isChecked();
    const QString decoderName = m_decoderCombo->currentText();
    if (!hexMode && decoderName != "None") {
        for (qsizetype i = pageStart; i < previousStart; ++i) {
            const LogEntry &entry = m_logEntries[i];
            if (entry.type != "INFO"
                && (!entry.decodedTextAvailable || entry.decodedDecoder != decoderName)) {
                qCritical() << "Missing cached decoder output for history entry"
                            << i << "and plugin" << decoderName;
                statusBar()->showMessage(
                    "Older history is not decoded yet; wait for decoding to finish.",
                    5000);
                return;
            }
        }
    }

    QScrollBar *scrollBar = m_terminalDisplay->verticalScrollBar();
    const int oldScrollValue = scrollBar->value();
    const int oldScrollMaximum = scrollBar->maximum();
    QTextCursor cursor(m_terminalDisplay->document());
    cursor.beginEditBlock();
    cursor.movePosition(QTextCursor::Start);
    bool lineOpen = pageStart > 0
        ? m_logEntries[pageStart - 1].lineOpenAfter
        : false;

    m_loadingHistoryPage = true;
    for (qsizetype i = pageStart; i < previousStart; ++i) {
        const LogEntry &entry = m_logEntries[i];
        const QString decodedText = entry.decodedTextAvailable
                && entry.decodedDecoder == decoderName
            ? entry.decodedText
            : QString();
        const QString text = formatEntryText(entry, hexMode, decoderName, decodedText, lineOpen);
        insertHistoryText(cursor, text, entry.type);
        m_logEntries[i].lineOpenAfter = lineOpen;
    }
    cursor.endEditBlock();
    layoutInsertedBlocks(0, cursor.position());

    m_displayStartIndex = pageStart;
    const int addedScrollRange = qMax(0, scrollBar->maximum() - oldScrollMaximum);
    scrollBar->setValue(qMin(oldScrollValue + addedScrollRange, scrollBar->maximum()));
    m_loadingHistoryPage = false;
}

void MainWindow::insertHistoryText(QTextCursor &cursor, const QString &text,
                                   const QString &entryType) {
    if (text.isEmpty()) return;

    QTextBlockFormat blockFormat;
    blockFormat.setLineHeight(13, 4);
    blockFormat.setTopMargin(0);
    blockFormat.setBottomMargin(0);

    const int startPosition = cursor.position();
    for (const StyledTextRun &run : parseAnsiSgr(text)) {
        QTextCharFormat format;
        format.setForeground(QBrush(terminalTextColor(entryType, run.ansiColor, run.dim)));
        format.setProperty(EntryTypeProperty, entryType);
        format.setProperty(AnsiColorProperty, run.ansiColor);
        format.setProperty(AnsiDimProperty, run.dim);
        format.setProperty(AnsiBoldProperty, run.bold);
        if (run.bold) format.setFontWeight(QFont::Bold);
        cursor.insertText(run.text, format);
    }
    const int endPosition = cursor.position();
    QTextBlock block = cursor.document()->findBlock(startPosition);
    while (block.isValid() && block.position() <= endPosition) {
        if (block.blockFormat() != blockFormat) {
            QTextCursor blockCursor(block);
            blockCursor.setBlockFormat(blockFormat);
        }
        block = block.next();
    }
    cursor.setPosition(endPosition);
}

void MainWindow::rebuildTerminal() {
    const QString currentDecoder = m_decoderCombo->currentText();
    const bool hexMode = m_hexCheck->isChecked();
    const bool decodeHistory = currentDecoder != "None" && !hexMode;

    ++m_decoderGeneration;
    m_decoderRequestInFlight = false;
    m_inFlightDecodeId = 0;
    m_pendingRenderEntries.clear();
    m_rebuildTimer->stop();
    m_rebuildIndex = 0;
    m_rebuildEntryCount = m_logEntries.size();
    m_liveEntriesDuringRebuild.clear();

    if (decodeHistory) {
        for (LogEntry &entry : m_logEntries) {
            entry.decodedText.clear();
            entry.decodedDecoder.clear();
            entry.decodedTextAvailable = false;
            entry.lineOpenAfter = false;
        }

        const bool queued = QMetaObject::invokeMethod(
            m_decoderWorker,
            [currentDecoder]() {
                PluginManager::instance().resetStream(currentDecoder);
            },
            Qt::QueuedConnection);
        if (!queued) qCritical() << "Failed to queue decoder stream reset for" << currentDecoder;

        m_rebuildLineOpen = false;
        m_lastProcessedHistoryEnd = 0;
        m_rebuilding = true;
        m_rebuildSubmissionComplete = false;
        m_rebuildTimer->start(1);
        return;
    }

    m_rebuilding = false;
    m_rebuildSubmissionComplete = false;
    m_decoderCache.clear();

    bool lineOpen = false;
    for (LogEntry &entry : m_logEntries) {
        entry.decodedText.clear();
        entry.decodedDecoder.clear();
        entry.decodedTextAvailable = false;
        lineOpen = lineOpenAfterEntry(entry, hexMode, currentDecoder, QString(), lineOpen);
        entry.lineOpenAfter = lineOpen;
    }
    m_lastProcessedHistoryEnd = m_logEntries.size();
    loadRecentHistoryPage(m_logEntries.size());
}

void MainWindow::rebuildTerminalChunk() {
    constexpr int entriesPerChunk = 20;
    int entriesRendered = 0;

    while (m_rebuildIndex < m_rebuildEntryCount
           && entriesRendered < entriesPerChunk) {
        enqueueRenderEntry(m_logEntries[m_rebuildIndex], m_rebuildIndex, false);
        ++m_rebuildIndex;
        ++entriesRendered;
    }

    if (m_rebuildIndex < m_rebuildEntryCount) {
        m_rebuildTimer->start(8);
        return;
    }

    m_rebuildSubmissionComplete = true;
    finishRebuildIfReady();
}

void MainWindow::clearTerminal() {
    m_logEntries.clear();
    m_decoderCache.clear();
    m_displayStartIndex = 0;
    m_displayEndIndex = 0;
    m_lastProcessedHistoryEnd = 0;
    rebuildTerminal();
}

void MainWindow::exportLogs() {
    const auto flushReceiveBuffers = [this]() {
        m_receiveTimer->stop();
        m_liveRenderTimer->stop();
        flushReceiveBuffer();
        flushLiveRenderBuffer();
    };
    const auto isReadyToExport = [this]() {
        return !m_rebuilding && !m_decoderRequestInFlight
            && m_pendingRenderEntries.isEmpty();
    };
    const auto showNotReadyMessage = [this]() {
        statusBar()->showMessage(
            "Decoder is still processing data. Wait for it to catch up, then export again.",
            5000);
    };

    flushReceiveBuffers();
    if (!isReadyToExport()) {
        showNotReadyMessage();
        return;
    }

    const QString path = QFileDialog::getSaveFileName(
        this, "Export Logs", QStandardPaths::writableLocation(QStandardPaths::HomeLocation),
        "Text Files (*.txt)");
    if (path.isEmpty()) return;

    flushReceiveBuffers();
    if (!isReadyToExport()) {
        showNotReadyMessage();
        return;
    }

    const bool hexMode = m_hexCheck->isChecked();
    const QString decoderName = m_decoderCombo->currentText();
    if (!hexMode && decoderName != "None") {
        for (qsizetype i = 0; i < m_logEntries.size(); ++i) {
            const LogEntry &entry = m_logEntries[i];
            if (entry.type != "INFO"
                && (!entry.decodedTextAvailable || entry.decodedDecoder != decoderName)) {
                qCritical() << "Missing cached decoder output for history entry"
                            << i << "and plugin" << decoderName;
                statusBar()->showMessage(
                    "Decoder output is not ready for the complete history.",
                    5000);
                return;
            }
        }
    }

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QMessageBox::warning(this, "Export Error", file.errorString());
        return;
    }

    QTextStream out(&file);
    out.setEncoding(QStringConverter::Utf8);
    bool lineOpen = false;
    for (const LogEntry &entry : m_logEntries) {
        const QString decodedText = entry.decodedTextAvailable
                && entry.decodedDecoder == decoderName
            ? entry.decodedText
            : QString();
        const QString formatted = formatEntryText(
            entry, hexMode, decoderName, decodedText, lineOpen);
        QString plainText;
        for (const StyledTextRun &run : parseAnsiSgr(formatted)) {
            plainText.append(run.text);
        }
        out << plainText;
        if (out.status() != QTextStream::Ok) break;
    }
    out.flush();
    if (out.status() != QTextStream::Ok) {
        const QString error = file.errorString();
        file.cancelWriting();
        QMessageBox::warning(this, "Export Error", error);
        return;
    }
    if (!file.commit()) {
        QMessageBox::warning(this, "Export Error", file.errorString());
    }
}

void MainWindow::handleError(const QString &error) {
    QMessageBox::critical(this, "Error", error);
}
