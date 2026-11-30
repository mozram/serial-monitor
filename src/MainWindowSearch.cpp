#include "MainWindow.h"
#include <QColor>
#include <QLabel>
#include <QLineEdit>
#include <QTextCharFormat>
#include <QTextDocument>
#include <QTextEdit>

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
