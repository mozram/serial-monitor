#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QPlainTextEdit>
#include <QByteArray>
#include <QTextFormat>
#include <QResizeEvent>
#include <QTextCursor>
#include <QComboBox>
#include <QPushButton>
#include <QRadioButton>
#include <QCheckBox>
#include <QSpinBox>
#include <QTimer>
#include <QThread>
#include <QHash>
#include <QList>
#include <QQueue>
#include <QColor>
#include <optional>
#include "SerialWorker.h"
#include "PluginManager.h"

class QLabel;
class QLineEdit;
class QToolButton;
class QProcess;
class QSocketNotifier;

struct LogEntry {
    QString type; // RX, TX, INFO
    QByteArray data;
    bool streaming = false;
    QString decodedText;
    QString decodedDecoder;
    bool decodedTextAvailable = false;
    bool lineOpenAfter = false;
};

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow(QWidget *parent = nullptr);
    ~MainWindow();
    void connectToPort(const QString &portName);

protected:
    void resizeEvent(QResizeEvent *event) override;

private slots:
    void refreshPorts();
    void toggleConnection();
    void handleDataReceived(const QByteArray &data);
    void handleError(const QString &error);
    void updateConnectionStatus(bool connected, const QString &msg);
    void sendData();
    void flushReceiveBuffer();
    void flushLiveRenderBuffer();
    void rebuildTerminal();
    void rebuildTerminalChunk();
    void loadOlderHistoryPage();
    void exportLogs();
    void clearTerminal();

private:
    friend class ThemeTest;

    static constexpr int EntryTypeProperty = QTextFormat::UserProperty;
    static constexpr int AnsiColorProperty = QTextFormat::UserProperty + 1;
    static constexpr int AnsiDimProperty = QTextFormat::UserProperty + 2;
    static constexpr int AnsiBoldProperty = QTextFormat::UserProperty + 3;

    struct PendingRenderEntry {
        LogEntry entry;
        qsizetype historyIndex = -1;
        quint64 requestId = 0;
        bool scroll = true;
        bool hexMode = false;
        bool decoderRequired = false;
        bool streamingDecoder = false;
        bool cacheDecoderResult = false;
        QString decoderName;
        std::optional<QString> decodedText;
    };

    struct SendPreset {
        QString name;
        QString payload;
        bool hexMode = false;
        QByteArray lineEnding;
    };

    struct ConnectionProfile {
        QString name;
        QString port;
        int baudRate = 115200;
        bool spyMode = false;
    };

    void initUi();
    void applyTheme();
    void updateConnectionButtonStyle();
    void updateSpyModeUi();
    void updateConnectionProfileControls();
    void setSearchBarVisible(bool visible);
    void updateSearchResults(bool selectFirst);
    void navigateSearchResults(int direction);
    void updateSearchHighlights(bool revealCurrent);
    QString selectedPort() const;
    void loadSendHistory();
    void saveSendHistory();
    void populateLineEndings(QComboBox *combo);
    void loadSendPresets();
    void saveSendPresets();
    void rebuildSendPresetsMenu();
    void loadSendPreset(int index);
    void saveCurrentSendPreset();
    void manageSendPresets();
    void loadConnectionProfiles();
    void saveConnectionProfiles();
    void restoreLastConnectionProfile();
    void applyConnectionProfile(int index);
    void saveCurrentConnectionProfile();
    void deleteCurrentConnectionProfile();
    bool createSpyPty(QString &error);
    void requestSpyTtyAlias(const QString &ptyPath);
    void requestSpyTtyAliasRemoval(const QString &ptyPath);
    void closeSpyPty();
    void readSpyPty();
    void drainSpyPtyOutput();
    void forwardToSpyPty(const QByteArray &data);
    QColor terminalTextColor(const QString &entryType, int ansiColor = -1,
                             bool dim = false) const;
    void logEvent(const QString &type, const QByteArray &data, bool streaming = false);
    void enqueueRenderEntry(const LogEntry &entry, qsizetype historyIndex,
                            bool scroll = true);
    void flushPendingRenderEntries();
    void handleDecodedEntry(quint64 generation, quint64 requestId,
                           const QString &decodedText);
    void finishRebuildIfReady();
    void renderEntry(const PendingRenderEntry &pending);
    void requestPortConnection(const QString &portName);
    QString formatEntryText(const LogEntry &entry, bool hexMode,
                            const QString &decoderName, const QString &decodedText,
                            bool &lineOpen) const;
    bool lineOpenAfterEntry(const LogEntry &entry, bool hexMode,
                            const QString &decoderName, const QString &decodedText,
                            bool lineOpen) const;
    qsizetype historyPageStart(qsizetype endIndex, int screenMultiplier = 3) const;
    void loadRecentHistoryPage(qsizetype endIndex);
    void ensureScrollableHistoryIfNeeded();
    void layoutInsertedBlocks(int startPosition, int endPosition);
    void insertHistoryText(QTextCursor &cursor, const QString &text,
                           const QString &entryType);

    // UI Components
    QComboBox *m_portCombo, *m_baudCombo, *m_dataBitsCombo, *m_stopBitsCombo, *m_parityCombo;
    QPushButton *m_connectBtn, *m_sendBtn;
    QPushButton *m_saveProfileBtn, *m_deleteProfileBtn;
    QPushButton *m_searchToggleBtn;
    QPlainTextEdit *m_terminalDisplay;
    QCheckBox *m_hexCheck;
    QCheckBox *m_hysteresisEnabledCheck;
    QRadioButton *m_sendTextRadio, *m_sendHexRadio;
    QSpinBox *m_hysteresisSpin;
    QComboBox *m_decoderCombo;
    QComboBox *m_sendInput;
    QComboBox *m_lineEndingCombo;
    QComboBox *m_connectionProfileCombo;
    QComboBox *m_themeCombo;
    QToolButton *m_sendPresetsBtn;
    QWidget *m_searchBar;
    QLineEdit *m_searchInput;
    QCheckBox *m_searchCaseSensitiveCheck, *m_searchExactMatchCheck;
    QLabel *m_searchStatus;
    QCheckBox *m_spyModeCheck;
    QLabel *m_spyPortLabel;
    QLineEdit *m_spyPortDisplay;
    QSocketNotifier *m_spyReadNotifier = nullptr;
    QSocketNotifier *m_spyWriteNotifier = nullptr;
    QProcess *m_spyAliasProcess = nullptr;

    // Backend
    QThread *m_serialThread;
    SerialWorker *m_worker;
    QThread *m_decoderThread = nullptr;
    QObject *m_decoderWorker = nullptr;
    QList<LogEntry> m_logEntries;
    QQueue<PendingRenderEntry> m_pendingRenderEntries;
    QByteArray m_receiveBuffer;
    QByteArray m_liveRenderBuffer;
    QTimer *m_receiveTimer;
    QTimer *m_liveRenderTimer;
    QTimer *m_rebuildTimer;
    QTimer *m_searchRefreshTimer = nullptr;
    QList<qsizetype> m_liveEntriesDuringRebuild;
    QHash<QString, QHash<QByteArray, QString>> m_decoderCache;
    QList<SendPreset> m_sendPresets;
    QList<ConnectionProfile> m_connectionProfiles;
    QList<QTextCursor> m_searchMatches;
    qsizetype m_displayStartIndex = 0;
    qsizetype m_displayEndIndex = 0;
    qsizetype m_lastProcessedHistoryEnd = 0;
    qsizetype m_rebuildEntryCount = 0;
    qsizetype m_rebuildIndex = 0;
    QString m_commandLinePort;
    quint64 m_decoderGeneration = 0;
    quint64 m_nextDecodeRequestId = 0;
    quint64 m_inFlightDecodeId = 0;
    bool m_rebuilding = false;
    bool m_rebuildSubmissionComplete = false;
    bool m_decoderRequestInFlight = false;
    bool m_rebuildLineOpen = false;
    bool m_loadingHistoryPage = false;
    bool m_terminalLineOpen = false;
    bool m_isConnected = false;
    bool m_enableSpyAlias = true;
    bool m_destroying = false;
    bool m_spyAliasActive = false;
    int m_spyPtyMaster = -1;
    int m_spyPtySlave = -1;
    int m_currentSearchMatch = -1;
    QString m_spyPtyPath;
    QByteArray m_spyPtyOutput;
    qsizetype m_spyPtyOutputOffset = 0;
};

#endif // MAINWINDOW_H
