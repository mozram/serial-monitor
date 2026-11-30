#include "MainWindow.h"
#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QColor>
#include <QPalette>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextFragment>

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
