#include "MainWindow.h"

#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QLibraryInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QSettings>
#include <QStandardPaths>
#include <QTimer>
#include <QTranslator>
#include <cstdio>
#include <cstdlib>

namespace {
QFile applicationLog;
QMutex applicationLogMutex;
QElapsedTimer applicationLogFlushTimer;

void writeApplicationLog(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    Q_UNUSED(context);
    const char *level = "INFO";
    switch (type) {
    case QtDebugMsg: level = "DEBUG"; break;
    case QtInfoMsg: level = "INFO"; break;
    case QtWarningMsg: level = "WARN"; break;
    case QtCriticalMsg: level = "CRITICAL"; break;
    case QtFatalMsg: level = "FATAL"; break;
    }
    const QByteArray line = QStringLiteral("%1 [%2] %3\n")
        .arg(QDateTime::currentDateTime().toString(Qt::ISODateWithMs),
             QString::fromLatin1(level), message).toUtf8();
    QMutexLocker lock(&applicationLogMutex);
    if (applicationLog.isOpen()) {
        if (applicationLog.size() + line.size() > 5 * 1024 * 1024) {
            applicationLog.close();
            const QString previous = applicationLog.fileName() + QStringLiteral(".1");
            QFile::remove(previous);
            QFile::rename(applicationLog.fileName(), previous);
            applicationLog.open(QIODevice::WriteOnly | QIODevice::Append);
        }
        applicationLog.write(line);
        const bool urgent = (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg);
        if (urgent || !applicationLogFlushTimer.isValid() || applicationLogFlushTimer.elapsed() >= 500) {
            applicationLog.flush();
            applicationLogFlushTimer.restart();
        }
    }
    if (stderr) std::fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stderr);
    if (type == QtFatalMsg) std::abort();
}
}

/**
 * @brief 程序入口。
 * @param argc 参数个数。
 * @param argv 参数数组。
 * @return 应用退出码。
 */
static void initAppUiResources()
{
    Q_INIT_RESOURCE(ui_assets);
}

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    initAppUiResources();
    QCoreApplication::setOrganizationName(QStringLiteral("WDDAQ"));
#ifdef SCOPE_EDITION_LOCAL
    QCoreApplication::setApplicationName(QStringLiteral("WDScopeLocalV4"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0"));
    QGuiApplication::setApplicationDisplayName(QStringLiteral("加固型存储示波器（本机直连版）"));
    const QString logFileName = QStringLiteral("ScopeLocal.log");
    const MainWindow::Edition edition = MainWindow::Edition::LocalPcie;
#else
    QCoreApplication::setApplicationName(QStringLiteral("WD6522ScopeV4"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0"));
    QGuiApplication::setApplicationDisplayName(QStringLiteral("加固型分布式存储示波器"));
    const QString logFileName = QStringLiteral("LAN-upper.log");
    const MainWindow::Edition edition = MainWindow::Edition::Network;
#endif
    app.setWindowIcon(QIcon(QStringLiteral(":/ui/app.ico")));

    QTranslator qtTranslator;
    const QString appTransDir = QCoreApplication::applicationDirPath() + QStringLiteral("/translations");
    if (qtTranslator.load(QStringLiteral("qt_zh_CN"), appTransDir) ||
        qtTranslator.load(QStringLiteral("qt_zh_CN"), QLibraryInfo::location(QLibraryInfo::TranslationsPath))) {
        app.installTranslator(&qtTranslator);
    }
    const QString logDirectory = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    QDir().mkpath(logDirectory);
    applicationLog.setFileName(QDir(logDirectory).filePath(logFileName));
    applicationLog.open(QIODevice::WriteOnly | QIODevice::Append);
    qInstallMessageHandler(writeApplicationLog);
    qInfo().noquote() << QStringLiteral("Log file: %1").arg(applicationLog.fileName());

    // 解析命令行参数：支持 --local / --network 切换默认接入模式，以及直接传入 .tdms/.csv/.json/记录目录路径
    QString startupOpenPath;
    const QStringList cliArgs = QCoreApplication::arguments();
    for (int i = 1; i < cliArgs.size(); ++i) {
        const QString arg = cliArgs.at(i).trimmed();
        if (arg.isEmpty()) continue;
        if (arg == QLatin1String("--local") || arg == QLatin1String("-local")) {
            QSettings().setValue(QStringLiteral("device/accessMode"), QStringLiteral("local"));
        } else if (arg == QLatin1String("--network") || arg == QLatin1String("-network")) {
            QSettings().setValue(QStringLiteral("device/accessMode"), QStringLiteral("network"));
        } else if (!arg.startsWith(QLatin1Char('-')) && startupOpenPath.isEmpty() && QFileInfo::exists(arg)) {
            startupOpenPath = arg;
        }
    }

    // 应用硬朗工业仪表深色主题。
    MainWindow::applyIndustrialTheme(app);
    MainWindow w(nullptr, edition);
    w.resize(1600, 900);
    w.show();
    if (!startupOpenPath.isEmpty()) {
        QTimer::singleShot(0, &w, [&w, startupOpenPath]() {
            w.openDroppedOrCliPath(startupOpenPath);
        });
    }

    return app.exec();
}
