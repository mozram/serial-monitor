#include "MainWindow.h"
#include <QDebug>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProcess>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTimer>
#ifdef Q_OS_LINUX
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <stdlib.h>
#include <termios.h>
#include <unistd.h>
#endif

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
