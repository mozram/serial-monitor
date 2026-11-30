#include "MainWindow.h"
#include <QDebug>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QSerialPortInfo>
#include <QSettings>
#include <QStatusBar>
#include <QToolButton>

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

void MainWindow::handleError(const QString &error) {
    QMessageBox::critical(this, "Error", error);
}
