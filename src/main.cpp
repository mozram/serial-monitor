#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QIcon>
#include <QPalette>
#include <cstdio>
#include <cstring>
#ifdef Q_OS_LINUX
#include <cerrno>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "MainWindow.h"

#ifdef Q_OS_LINUX
static bool isPtyPath(const char *path) {
    constexpr char prefix[] = "/dev/pts/";
    if (std::strncmp(path, prefix, sizeof(prefix) - 1) != 0) return false;
    const char *number = path + sizeof(prefix) - 1;
    if (*number == '\0') return false;
    for (const char *ch = number; *ch != '\0'; ++ch) {
        if (*ch < '0' || *ch > '9') return false;
    }
    return true;
}

static int setSpyAlias(const char *target) {
    constexpr const char *alias = "/dev/ttySpy0";
    if (!isPtyPath(target)) {
        std::fprintf(stderr, "Invalid PTY path for spy alias.\n");
        return 2;
    }

    struct stat status {};
    if (::lstat(alias, &status) == 0) {
        if (!S_ISLNK(status.st_mode)) {
            std::fprintf(stderr, "%s exists and is not a symbolic link.\n", alias);
            return 1;
        }

        char oldTarget[256];
        const ssize_t length = ::readlink(alias, oldTarget, sizeof(oldTarget) - 1);
        if (length < 0) {
            std::fprintf(stderr, "Could not inspect %s: %s\n", alias, std::strerror(errno));
            return 1;
        }
        oldTarget[length] = '\0';
        if (std::strcmp(oldTarget, target) == 0) return 0;
        if (!isPtyPath(oldTarget) || ::access(oldTarget, F_OK) == 0) {
            std::fprintf(stderr, "%s is already assigned to another device.\n", alias);
            return 1;
        }
        if (::unlink(alias) != 0) {
            std::fprintf(stderr, "Could not replace %s: %s\n", alias, std::strerror(errno));
            return 1;
        }
    } else if (errno != ENOENT) {
        std::fprintf(stderr, "Could not inspect %s: %s\n", alias, std::strerror(errno));
        return 1;
    }

    if (::symlink(target, alias) != 0) {
        std::fprintf(stderr, "Could not create %s: %s\n", alias, std::strerror(errno));
        return 1;
    }
    return 0;
}

static int removeSpyAlias(const char *expectedTarget) {
    constexpr const char *alias = "/dev/ttySpy0";
    if (!isPtyPath(expectedTarget)) {
        std::fprintf(stderr, "Invalid PTY path for spy alias.\n");
        return 2;
    }

    struct stat status {};
    if (::lstat(alias, &status) != 0) return errno == ENOENT ? 0 : 1;
    if (!S_ISLNK(status.st_mode)) return 0;

    char currentTarget[256];
    const ssize_t length = ::readlink(alias, currentTarget, sizeof(currentTarget) - 1);
    if (length < 0) return 1;
    currentTarget[length] = '\0';
    if (std::strcmp(currentTarget, expectedTarget) != 0) return 0;
    if (::unlink(alias) != 0) {
        std::fprintf(stderr, "Could not remove %s: %s\n", alias, std::strerror(errno));
        return 1;
    }
    return 0;
}
#endif

int main(int argc, char *argv[]) {
#ifdef Q_OS_LINUX
    if (argc == 3 && std::strcmp(argv[1], "--set-spy-alias") == 0) {
        return setSpyAlias(argv[2]);
    }
    if (argc == 3 && std::strcmp(argv[1], "--remove-spy-alias") == 0) {
        return removeSpyAlias(argv[2]);
    }
#endif

    QApplication app(argc, argv);
    const QPalette desktopPalette = app.palette();
    // Native styles can ignore custom palettes; Fusion keeps both themes consistent.
    app.setStyle("Fusion");
    app.setPalette(desktopPalette);
    app.setWindowIcon(QIcon(":/assets/icon2.png"));

    QCommandLineParser parser;
    parser.setApplicationDescription("Serial terminal with Python decoder plugins.");
    parser.addHelpOption();
    const QCommandLineOption portOption(
        QStringList() << "p" << "port",
        "Connect directly to a serial device without adding it to the detected-port list.",
        "device");
    parser.addOption(portOption);
    parser.process(app);

    MainWindow w;
    w.show();
    if (parser.isSet(portOption)) {
        w.connectToPort(parser.value(portOption));
    }
    return app.exec();
}
