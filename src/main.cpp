#include "cli.h"
#include "ui/mainwindow.h"

#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QIcon>
#include <QMessageBox>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QTimer>
#include <cstring>

#ifdef Q_OS_MACOS
namespace {

// 新版 macOS 上 Qt 取不到系统的提示图标，对话框里显示一个空白占位图标；
// 系统自己的提示框显示的是程序图标，这里照做
class MessageBoxIcon : public QObject {
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        // Polish：在原生提示框（NSAlert）创建之前，图标会随选项一起传过去
        if (event->type() == QEvent::Polish) {
            auto* box = qobject_cast<QMessageBox*>(watched);
            if (box && box->icon() != QMessageBox::NoIcon)
                box->setIconPixmap(QApplication::windowIcon().pixmap(64, 64));
        }
        return false;
    }
};

} // namespace
#endif

int main(int argc, char** argv)
{
    // QSettings、模型目录（AppDataLocation）都依赖这几个名字，必须在任何读取之前设置
    QCoreApplication::setOrganizationName(QStringLiteral("KotoSub"));
    QCoreApplication::setOrganizationDomain(QStringLiteral("wangchaozhi.github.io"));
    QCoreApplication::setApplicationName(QStringLiteral("KotoSub"));
    QCoreApplication::setApplicationVersion(QStringLiteral(APP_VERSION));

    // 从旧名 Jimaku 平滑迁移本地数据目录（已下载的识别模型、本地词典、历史进度，无需重新下载）
    {
        const QString curData = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        const QString oldData = QString(curData).replace(QStringLiteral("KotoSub"), QStringLiteral("Jimaku"));
        if (oldData != curData && QDir(oldData).exists() && !QDir(curData).exists()) {
            QDir().mkpath(QFileInfo(curData).absolutePath());
            QDir().rename(oldData, curData);
        }
    }

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--cli") == 0)
            return runCli(argc, argv);
    }

    QApplication app(argc, argv);
    QApplication::setApplicationDisplayName(QStringLiteral("KotoSub"));
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/resources/icons/kotosub-256.png")));
#ifdef Q_OS_MACOS
    app.installEventFilter(new MessageBoxIcon(&app));
#endif
    const QStringList args = QApplication::arguments();
    const bool startMinimized = args.contains(QStringLiteral("--minimized")) && QSystemTrayIcon::isSystemTrayAvailable();
    if (QSystemTrayIcon::isSystemTrayAvailable())
        app.setQuitOnLastWindowClosed(false);
    MainWindow w;
    if (!startMinimized)
        w.show();
    // Jimaku 视频.mp4：启动后直接开始处理
    if (args.size() > 1 && QFileInfo(args.last()).isFile())
        QTimer::singleShot(0, &w, [&w, path = args.last()] { w.openFile(QFileInfo(path).absoluteFilePath()); });
    return QApplication::exec();
}
