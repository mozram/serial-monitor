#include "MainWindow.h"
#include <QApplication>
#include <QDir>
#include <QLineEdit>
#include <QLabel>
#include <QMenu>
#include <QScrollBar>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QToolButton>
#include <QTest>
#include <QTextBlock>
#include <QFile>
#include <cmath>
#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#endif

class ThemeTest : public QObject {
    Q_OBJECT

private:
    QTemporaryDir m_settingsDir;
    QString m_originalDirectory;

    static double contrast(const QColor &foreground, const QColor &background) {
        const auto luminance = [](const QColor &color) {
            const auto linear = [](double channel) {
                return channel <= 0.04045 ? channel / 12.92
                    : std::pow((channel + 0.055) / 1.055, 2.4);
            };
            return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF())
                + 0.0722 * linear(color.blueF());
        };
        const double a = luminance(foreground);
        const double b = luminance(background);
        return (qMax(a, b) + 0.05) / (qMin(a, b) + 0.05);
    }

    static void verifyTextColours(QPlainTextEdit *terminal, bool dark) {
        bool sawRx = false;
        bool sawTx = false;
        for (QTextBlock block = terminal->document()->begin();
             block.isValid(); block = block.next()) {
            for (auto it = block.begin(); !it.atEnd(); ++it) {
                const QTextFragment fragment = it.fragment();
                if (!fragment.isValid()) continue;
                const QTextCharFormat format = fragment.charFormat();
                const QString type = format.property(QTextFormat::UserProperty).toString();
                const QColor color = format.foreground().color();
                const double ratio = contrast(color, terminal->palette().color(QPalette::Base));
                QVERIFY2(ratio >= 4.5, qPrintable(
                    QString("Terminal %1 text %2 on %3 has contrast %4; expected at least 4.5.")
                        .arg(type, color.name(), terminal->palette().color(QPalette::Base).name())
                        .arg(ratio)));
                if (dark) QVERIFY2(ratio < 12.0, "Dark terminal text must avoid excessive contrast.");
                if (type == "TX") {
                    sawTx = true;
                    QVERIFY(color.green() > color.red());
                    QVERIFY(color != terminal->palette().color(QPalette::Text));
                } else {
                    sawRx |= type == "RX";
                    QCOMPARE(color, terminal->palette().color(QPalette::Text));
                }
            }
        }
        QVERIFY(sawRx);
        QVERIFY(sawTx);
    }

private slots:
    void initTestCase() {
        QVERIFY(m_settingsDir.isValid());
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settingsDir.path());
        QStandardPaths::setTestModeEnabled(true);
        m_originalDirectory = QDir::currentPath();
        QVERIFY(QDir::setCurrent(m_settingsDir.path()));
        QApplication::setStyle("Fusion");
    }

    void cleanupTestCase() {
        QVERIFY(QDir::setCurrent(m_originalDirectory));
    }

    void firstLaunchUsesDesktopPalette() {
        for (const QString &mode : {QString("dark"), QString("light")}) {
            QSettings settings("SerialTerminal", "SerialTerminal");
            settings.remove("appearance/theme");
            settings.sync();
            QPalette desktopPalette = QApplication::palette();
            desktopPalette.setColor(QPalette::Window, mode == "dark" ? Qt::black : Qt::white);
            QApplication::setPalette(desktopPalette);
            MainWindow window;
            auto *theme = window.findChild<QComboBox *>("themeCombo");
            QVERIFY(theme);
            QCOMPARE(theme->currentData().toString(), mode);
        }
    }

    void switchingPreservesOutputAndReadingPosition() {
        MainWindow window;
        window.show();
        QCoreApplication::processEvents();
        auto *theme = window.findChild<QComboBox *>("themeCombo");
        auto *terminal = window.findChild<QPlainTextEdit *>();
        QVERIFY(theme);
        QVERIFY(terminal);
        theme->setCurrentIndex(theme->findData("light"));

        QByteArray received;
        for (int i = 0; i < 150; ++i) received += "received-marker\n";
        QVERIFY(QMetaObject::invokeMethod(&window, "handleDataReceived",
                                          Q_ARG(QByteArray, received)));
        QVERIFY(QMetaObject::invokeMethod(&window, "flushLiveRenderBuffer"));
        QComboBox *sendInput = nullptr;
        for (QComboBox *combo : window.findChildren<QComboBox *>()) {
            if (combo->isEditable()) sendInput = combo;
        }
        QVERIFY(sendInput);
        sendInput->setCurrentText("sent-marker");
        QVERIFY(QMetaObject::invokeMethod(&window, "sendData"));
        QCoreApplication::processEvents();

        QScrollBar *scrollBar = terminal->verticalScrollBar();
        QVERIFY(scrollBar->maximum() > 10);
        scrollBar->setValue(scrollBar->maximum() / 2);
        QTextCursor selection(terminal->document());
        selection.setPosition(2);
        selection.setPosition(8, QTextCursor::KeepAnchor);
        terminal->setTextCursor(selection);
        QCoreApplication::processEvents();
        const int scrollPosition = scrollBar->value();
        const QString text = terminal->toPlainText();

        for (const QString &mode : {QString("dark"), QString("light")}) {
            theme->setCurrentIndex(theme->findData(mode));
            QCoreApplication::processEvents();
            QCOMPARE(terminal->toPlainText(), text);
            QCOMPARE(scrollBar->value(), scrollPosition);
            QCOMPARE(terminal->textCursor().position(), selection.position());
            QCOMPARE(terminal->textCursor().anchor(), selection.anchor());
            verifyTextColours(terminal, mode == "dark");
        }

        theme->setCurrentIndex(theme->findData("dark"));
        scrollBar->setValue(scrollBar->maximum());
        QVERIFY(QMetaObject::invokeMethod(&window, "handleDataReceived",
                                          Q_ARG(QByteArray, QByteArray("new-received-marker\n"))));
        QVERIFY(QMetaObject::invokeMethod(&window, "flushLiveRenderBuffer"));
        QVERIFY(terminal->toPlainText().contains("new-received-marker"));
        verifyTextColours(terminal, true);

        for (QCheckBox *check : window.findChildren<QCheckBox *>()) {
            if (check->text() == "Hex") check->setChecked(true);
        }
        QCoreApplication::processEvents();
        QVERIFY(terminal->toPlainText().contains("6E 65 77"));
        verifyTextColours(terminal, true);
    }

    void sendHistoryPersistsInCache() {
        const QString historyPath = QDir(
            QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation))
            .filePath("serial-monitor/history");
        QFile::remove(historyPath);

        {
            MainWindow window;
            auto *sendInput = window.findChild<QComboBox *>("sendInputCombo");
            QVERIFY(sendInput);
            sendInput->setCurrentText("cached-send-marker");
            QVERIFY(QMetaObject::invokeMethod(&window, "sendData"));
            QCOMPARE(sendInput->itemText(0), QString("cached-send-marker"));
        }

        QFile historyFile(historyPath);
        QVERIFY(historyFile.open(QIODevice::ReadOnly | QIODevice::Text));
        QCOMPARE(QString::fromUtf8(historyFile.readAll()), QString("cached-send-marker\n"));
        historyFile.close();

        MainWindow restored;
        auto *sendInput = restored.findChild<QComboBox *>("sendInputCombo");
        QVERIFY(sendInput);
        QCOMPARE(sendInput->itemText(0), QString("cached-send-marker"));
    }

    void textLineEndingsAreAppliedAndHexRemainsExact() {
        MainWindow window;
        auto *sendInput = window.findChild<QComboBox *>("sendInputCombo");
        auto *lineEnding = window.findChild<QComboBox *>("lineEndingCombo");
        QVERIFY(sendInput);
        QVERIFY(lineEnding);

        const QList<QPair<QByteArray, QByteArray>> cases = {
            {QByteArray(), QByteArray("payload")},
            {QByteArray("\n"), QByteArray("payload\n")},
            {QByteArray("\r"), QByteArray("payload\r")},
            {QByteArray("\r\n"), QByteArray("payload\r\n")}
        };
        for (const auto &testCase : cases) {
            lineEnding->setCurrentIndex(lineEnding->findData(testCase.first));
            sendInput->setCurrentText("payload");
            QVERIFY(QMetaObject::invokeMethod(&window, "sendData"));
            QCOMPARE(window.m_logEntries.last().data, testCase.second);
        }

        window.m_sendHexRadio->setChecked(true);
        lineEnding->setCurrentIndex(lineEnding->findData(QByteArray("\r\n")));
        sendInput->setCurrentText("41");
        QVERIFY(QMetaObject::invokeMethod(&window, "sendData"));
        QCOMPARE(window.m_logEntries.last().data, QByteArray::fromHex("41"));
    }

    void selectingSendPresetLoadsWithoutTransmitting() {
        QSettings settings("SerialTerminal", "SerialTerminal");
        settings.remove("sendPresets");
        settings.sync();

        {
            MainWindow saver;
            saver.m_sendPresets.append(
                {"Hex command", "DE AD", true, QByteArray("\r\n")});
            saver.saveSendPresets();
        }

        MainWindow window;
        auto *sendInput = window.findChild<QComboBox *>("sendInputCombo");
        auto *lineEnding = window.findChild<QComboBox *>("lineEndingCombo");
        auto *presetsButton = window.findChild<QToolButton *>("sendPresetsButton");
        QVERIFY(sendInput);
        QVERIFY(lineEnding);
        QVERIFY(presetsButton);
        QVERIFY(presetsButton->menu());
        QCOMPARE(presetsButton->menu()->actions().first()->text(), QString("Hex command"));

        presetsButton->menu()->actions().first()->trigger();
        QCOMPARE(sendInput->currentText(), QString("DE AD"));
        QVERIFY(window.m_sendHexRadio->isChecked());
        QCOMPARE(lineEnding->currentData().toByteArray(), QByteArray("\r\n"));
        QVERIFY(window.m_logEntries.isEmpty());

        settings.remove("sendPresets");
        settings.sync();
    }

    void connectionProfileRestoresSettingsWithoutConnecting() {
        QSettings settings("SerialTerminal", "SerialTerminal");
        settings.remove("connectionProfiles");
        settings.sync();

        {
            MainWindow saver;
            saver.m_connectionProfiles.append({"Bench", "TESTPORT", 57600, false});
            saver.saveConnectionProfiles();
        }

        settings.setValue("connectionProfiles/lastSelected", "Bench");
        settings.sync();
        QCOMPARE(settings.status(), QSettings::NoError);

        MainWindow window;
        auto *port = window.findChild<QComboBox *>("portCombo");
        auto *baud = window.findChild<QComboBox *>("baudCombo");
        auto *profile = window.findChild<QComboBox *>("connectionProfileCombo");
        auto *deleteProfileButton = window.findChild<QPushButton *>("deleteProfileButton");
        QVERIFY(port);
        QVERIFY(baud);
        QVERIFY(profile);
        QVERIFY(deleteProfileButton);
        QCOMPARE(port->currentData().toString(), QString("TESTPORT"));
        QCOMPARE(baud->currentText(), QString("57600"));
        QCOMPARE(profile->currentText(), QString("Bench"));
        QVERIFY(deleteProfileButton->isEnabled());
        QVERIFY(!window.m_isConnected);

        settings.remove("connectionProfiles");
        settings.sync();
    }

    void portComboSupportsManualAndDetectedPorts() {
        MainWindow window;
        auto *port = window.findChild<QComboBox *>("portCombo");
        QVERIFY(port);
        QVERIFY(port->isEditable());

        port->addItem("Detected test port - virtual", "TESTPORT");
        port->setCurrentIndex(port->findData("TESTPORT"));
        QCOMPARE(window.selectedPort(), QString("TESTPORT"));

        port->setEditText("COM42");
        QCOMPARE(window.selectedPort(), QString("COM42"));
        window.refreshPorts();
        QCOMPARE(port->currentText(), QString("COM42"));
        QCOMPARE(window.selectedPort(), QString("COM42"));
    }

    void currentViewSearchSupportsCaseAndWholeWordOptions() {
        MainWindow window;
        auto *terminal = window.m_terminalDisplay;
        auto *toggleButton = window.findChild<QPushButton *>("searchToggleButton");
        auto *searchBar = window.findChild<QWidget *>("terminalSearchBar");
        auto *searchInput = window.findChild<QLineEdit *>("terminalSearchInput");
        auto *caseSensitive = window.findChild<QCheckBox *>("searchCaseSensitive");
        auto *exactMatch = window.findChild<QCheckBox *>("searchExactMatch");
        auto *status = window.findChild<QLabel *>("searchStatus");
        auto *nextButton = window.findChild<QPushButton *>("searchNextButton");
        QVERIFY(toggleButton);
        QVERIFY(searchBar);
        QVERIFY(searchInput);
        QVERIFY(caseSensitive);
        QVERIFY(exactMatch);
        QVERIFY(status);
        QVERIFY(nextButton);
        QVERIFY(searchBar->isHidden());
        terminal->setPlainText("Device deviceX DEVICE\n");

        toggleButton->click();
        QVERIFY(!searchBar->isHidden());
        searchInput->setText("device");
        QCOMPARE(window.m_searchMatches.size(), 3);
        QCOMPARE(status->text(), QString("1 / 3"));

        nextButton->click();
        QCOMPARE(status->text(), QString("2 / 3"));
        QCOMPARE(terminal->textCursor().selectionStart(), 7);
        QCOMPARE(terminal->textCursor().selectedText(), QString("device"));

        exactMatch->setChecked(true);
        QCOMPARE(window.m_searchMatches.size(), 2);
        caseSensitive->setChecked(true);
        QCOMPARE(window.m_searchMatches.size(), 0);
        QCOMPARE(status->text(), QString("No matches"));
        exactMatch->setChecked(false);
        QCOMPARE(window.m_searchMatches.size(), 1);
        QCOMPARE(terminal->textCursor().selectionStart(), 7);

        toggleButton->click();
        QVERIFY(searchBar->isHidden());
        QVERIFY(window.m_searchMatches.isEmpty());
    }

    void ansiColorsRenderAsThemeAwareTextRuns() {
        MainWindow window;
        auto *theme = window.findChild<QComboBox *>("themeCombo");
        auto *terminal = window.findChild<QPlainTextEdit *>();
        QVERIFY(theme);
        QVERIFY(terminal);
        theme->setCurrentIndex(theme->findData("dark"));

        QTextCursor cursor(terminal->document());
        window.insertHistoryText(
            cursor,
            QString::fromUtf8("\x1b[91mred\x1b[0m plain \x1b[2;96mdim cyan\x1b[0m\n"),
            "RX");
        QCOMPARE(terminal->toPlainText(), QString("red plain dim cyan\n"));

        const auto colorAt = [terminal](int position) {
            QTextCursor cursor(terminal->document());
            cursor.setPosition(position);
            return cursor.charFormat();
        };
        const QTextCharFormat red = colorAt(0);
        const QTextCharFormat plain = colorAt(4);
        const QTextCharFormat dimCyan = colorAt(11);
        QCOMPARE(red.property(QTextFormat::UserProperty + 1).toInt(), 9);
        QCOMPARE(plain.property(QTextFormat::UserProperty + 1).toInt(), -1);
        QCOMPARE(dimCyan.property(QTextFormat::UserProperty + 1).toInt(), 14);
        QVERIFY(dimCyan.property(QTextFormat::UserProperty + 2).toBool());
        QVERIFY(red.foreground().color() != plain.foreground().color());

        const QColor darkRed = red.foreground().color();
        for (const QString &mode : {QString("dark"), QString("light")}) {
            theme->setCurrentIndex(theme->findData(mode));
            const QTextCharFormat themedRed = colorAt(0);
            QCOMPARE(themedRed.property(QTextFormat::UserProperty + 1).toInt(), 9);
            QVERIFY(themedRed.foreground().color() != plain.foreground().color());
            if (mode == "light") {
                QVERIFY(themedRed.foreground().color() != darkRed);
            }
            for (int ansiColor = 0; ansiColor < 16; ++ansiColor) {
                for (bool dim : {false, true}) {
                    const QColor color = window.terminalTextColor("RX", ansiColor, dim);
                    QVERIFY2(contrast(color, terminal->palette().color(QPalette::Base)) >= 4.5,
                             qPrintable(QString("ANSI color %1 lacks contrast in %2 mode.")
                                            .arg(ansiColor).arg(mode)));
                }
            }
        }
        QCOMPARE(terminal->toPlainText(), QString("red plain dim cyan\n"));
    }

    void spyPtyForwardsTrafficBothWays() {
#ifdef Q_OS_LINUX
        const int physicalMaster = ::posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
        QVERIFY(physicalMaster >= 0);
        QVERIFY(::grantpt(physicalMaster) == 0);
        QVERIFY(::unlockpt(physicalMaster) == 0);
        char physicalPath[256];
        QVERIFY(::ptsname_r(physicalMaster, physicalPath, sizeof(physicalPath)) == 0);

        const int physicalSlave = ::open(physicalPath, O_RDWR | O_NOCTTY | O_NONBLOCK);
        QVERIFY(physicalSlave >= 0);
        termios settings{};
        QVERIFY(::tcgetattr(physicalSlave, &settings) == 0);
        ::cfmakeraw(&settings);
        QVERIFY(::tcsetattr(physicalSlave, TCSANOW, &settings) == 0);
        ::close(physicalSlave);

        {
            MainWindow window;
            window.m_enableSpyAlias = false;
            auto *spyMode = window.findChild<QCheckBox *>("spyModeCheck");
            auto *portDisplay = window.findChild<QLineEdit *>("spyPortDisplay");
            QVERIFY(spyMode);
            QVERIFY(portDisplay);
            spyMode->setChecked(true);
            window.requestPortConnection(QString::fromLocal8Bit(physicalPath));
            QTRY_VERIFY_WITH_TIMEOUT(window.m_isConnected && window.m_spyPtyMaster >= 0, 2000);

            const int appPort = ::open(
                portDisplay->text().toLocal8Bit().constData(),
                O_RDWR | O_NOCTTY | O_NONBLOCK);
            QVERIFY(appPort >= 0);
            const auto collect = [](int fd, QByteArray &output) {
                char buffer[64];
                ssize_t count = 0;
                while ((count = ::read(fd, buffer, sizeof(buffer))) > 0) {
                    output.append(buffer, static_cast<qsizetype>(count));
                }
                return output.size();
            };

            const QByteArray appData("app-to-device");
            QCOMPARE(::write(appPort, appData.constData(), appData.size()), appData.size());
            QByteArray receivedByDevice;
            QTRY_VERIFY_WITH_TIMEOUT(
                collect(physicalMaster, receivedByDevice) >= appData.size(), 2000);
            QCOMPARE(receivedByDevice, appData);

            const QByteArray deviceData("device-to-app");
            QCOMPARE(::write(physicalMaster, deviceData.constData(), deviceData.size()),
                     deviceData.size());
            QByteArray receivedByApp;
            QTRY_VERIFY_WITH_TIMEOUT(
                collect(appPort, receivedByApp) >= deviceData.size(), 2000);
            QCOMPARE(receivedByApp, deviceData);
            ::close(appPort);
        }
        ::close(physicalMaster);
#endif
    }

    void preferenceSurvivesWindowRecreation() {
        {
            MainWindow window;
            auto *theme = window.findChild<QComboBox *>("themeCombo");
            QVERIFY(theme);
            theme->setCurrentIndex(theme->findData("light"));
            theme->setCurrentIndex(theme->findData("dark"));
        }
        MainWindow restored;
        auto *theme = restored.findChild<QComboBox *>("themeCombo");
        QVERIFY(theme);
        QCOMPARE(theme->currentData().toString(), QString("dark"));
        auto *terminal = restored.findChild<QPlainTextEdit *>();
        QVERIFY(terminal);
        QVERIFY(terminal->palette().color(QPalette::Base).lightness() < 128);
    }
};

QTEST_MAIN(ThemeTest)
#include "ThemeTest.moc"
