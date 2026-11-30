#include "MainWindow.h"
#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QDebug>
#include <QFile>
#include <QFileDialog>
#include <QMessageBox>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScrollBar>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTextBlock>
#include <QTextBlockFormat>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextStream>
#include <QTextOption>
#include <QVector>

namespace {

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
