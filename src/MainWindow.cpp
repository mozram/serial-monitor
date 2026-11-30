#include "MainWindow.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QGroupBox>
#include <QSerialPortInfo>
#include <QMessageBox>
#include <QFileDialog>
#include <QStandardPaths>
#include <QStatusBar>
#include <QScrollBar>
#include <QTextBlockFormat>
#include <QTextBlock>
#include <QTextCharFormat>
#include <QTextCursor>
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
#include <array>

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
}

MainWindow::~MainWindow() {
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
    QHBoxLayout *connLayout = new QHBoxLayout(connGroup);

    m_portCombo = new QComboBox(this);
    m_portCombo->setToolTip("Select the serial port to connect to.");
    connect(m_portCombo, QOverload<int>::of(&QComboBox::activated), this,
            [this](int) { m_commandLinePort.clear(); });
    QPushButton *refreshBtn = new QPushButton("Refresh", this);
    refreshBtn->setToolTip("Refresh the list of available serial ports.");
    connect(refreshBtn, &QPushButton::clicked, this, &MainWindow::refreshPorts);

    m_baudCombo = new QComboBox(this);
    m_baudCombo->addItems({"9600", "19200", "38400", "57600", "115200", "230400", "460800", "921600"});
    m_baudCombo->setCurrentText("115200");
    m_baudCombo->setToolTip("Select the baud rate used by the serial connection.");

    m_connectBtn = new QPushButton("Connect", this);
    m_connectBtn->setToolTip("Open or close the serial connection.");
    connect(m_connectBtn, &QPushButton::clicked, this, &MainWindow::toggleConnection);

    QLabel *portLabel = new QLabel("Port:", this);
    portLabel->setToolTip("Serial device used for communication.");
    connLayout->addWidget(portLabel);
    connLayout->addWidget(m_portCombo);
    connLayout->addWidget(refreshBtn);
    QLabel *baudLabel = new QLabel("Baud:", this);
    baudLabel->setToolTip("Number of data symbols transmitted per second.");
    connLayout->addWidget(baudLabel);
    connLayout->addWidget(m_baudCombo);
    connLayout->addStretch();
    connLayout->addWidget(m_connectBtn);
    mainLayout->addWidget(connGroup);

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
    m_sendInput->setInsertPolicy(QComboBox::NoInsert);
    m_sendInput->lineEdit()->setPlaceholderText("Enter text to send... (or hex: FF AA 00 for hex mode)");
    m_sendInput->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_sendInput->setToolTip("Enter data to send. Enter FF AA 00 in Hex mode.");

    // Load history
    QFile historyFile("history.txt");
    if (historyFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QTextStream in(&historyFile);
        while (!in.atEnd()) {
            QString line = in.readLine();
            if (!line.isEmpty()) {
                m_sendInput->addItem(line);
            }
        }
        historyFile.close();
    }
    m_sendInput->setCurrentText(""); // Clear current text

    m_sendBtn = new QPushButton("Send", this);
    m_sendBtn->setEnabled(false);
    m_sendBtn->setToolTip("Send the entered data over the serial connection.");
    m_newlineCheck = new QCheckBox("Add Newline", this);
    m_newlineCheck->setChecked(true);
    m_newlineCheck->setToolTip("Append a newline character in Text mode.");

    sendInputLayout->addWidget(m_sendInput);
    sendInputLayout->addWidget(m_newlineCheck);
    sendInputLayout->addWidget(m_sendBtn);
    sendGroupLayout->addLayout(sendInputLayout);
    mainLayout->addWidget(sendGroup);

    connect(m_sendBtn, &QPushButton::clicked, this, &MainWindow::sendData);
    connect(m_sendInput->lineEdit(), &QLineEdit::returnPressed, this, &MainWindow::sendData);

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
}

void MainWindow::refreshPorts() {
    m_portCombo->clear();
    for (const QSerialPortInfo &info : QSerialPortInfo::availablePorts()) {
        QString name = info.portName();
        if (name.startsWith("ttyS")) continue;

        QString desc = info.description();
        QString item = name;
        if (!desc.isEmpty()) item += " - " + desc;
        m_portCombo->addItem(item, name);
    }
}

void MainWindow::toggleConnection() {
    if (m_isConnected) {
        QMetaObject::invokeMethod(m_worker, "disconnectPort");
    } else {
        const QString port = m_commandLinePort.isEmpty()
            ? m_portCombo->currentData().toString()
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
    m_isConnected = connected;
    m_connectBtn->setText(connected ? "Disconnect" : "Connect");
    updateConnectionButtonStyle();
    m_sendBtn->setEnabled(connected);
    statusBar()->showMessage(msg);
    logEvent("INFO", msg.toUtf8());
}

void MainWindow::handleDataReceived(const QByteArray &data) {
    if (data.isEmpty()) return;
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
        if (m_newlineCheck->isChecked()) data.append('\n');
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

    QFile historyFile("history.txt");
    if (historyFile.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
        QTextStream out(&historyFile);
        for (int i = 0; i < m_sendInput->count(); ++i) {
            out << m_sendInput->itemText(i) << "\n";
        }
        historyFile.close();
    }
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
