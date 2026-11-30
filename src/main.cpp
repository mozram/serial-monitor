#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QIcon>
#include <QPalette>
#include "MainWindow.h"

int main(int argc, char *argv[]) {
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
