#include "MainWindow.h"
#include <QDebug>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTextStream>
#include <QToolButton>
#include <QVBoxLayout>

namespace {

QString sendHistoryFilePath() {
    return QDir(QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation))
        .filePath("serial-monitor/history");
}

} // namespace

void MainWindow::populateLineEndings(QComboBox *combo) {
    combo->addItem("None", QByteArray());
    combo->addItem("LF", QByteArray("\n"));
    combo->addItem("CR", QByteArray("\r"));
    combo->addItem("CRLF", QByteArray("\r\n"));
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
