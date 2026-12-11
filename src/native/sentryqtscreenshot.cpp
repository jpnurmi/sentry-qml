#include <QtCore/qcoreapplication.h>
#include <QtCore/qfile.h>
#include <QtCore/qmetaobject.h>
#include <QtCore/qthread.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qpixmap.h>
#include <QtGui/qscreen.h>

#include <cstdint>
#include <memory>

namespace {

QString pathToString(const char *path)
{
    if (!path) {
        return {};
    }

#if defined(Q_OS_WIN)
    return QString::fromUtf8(path);
#else
    return QFile::decodeName(path);
#endif
}

QGuiApplication *ensureGuiApplication(std::unique_ptr<QGuiApplication> *ownedApplication)
{
    QCoreApplication *application = QCoreApplication::instance();
    if (auto *guiApplication = qobject_cast<QGuiApplication *>(application)) {
        return guiApplication;
    }

    if (application) {
        return nullptr;
    }

    static int argc = 1;
    static char appName[] = "sentry-screenshot";
    static char *argv[] = {appName, nullptr};
    ownedApplication->reset(new QGuiApplication(argc, argv));
    return ownedApplication->get();
}

bool grabPrimaryScreen(const QString &path)
{
    QScreen *screen = QGuiApplication::primaryScreen();
    if (!screen) {
        return false;
    }

    const QPixmap screenshot = screen->grabWindow(0);
    if (screenshot.isNull()) {
        return false;
    }

    return screenshot.save(path, "PNG");
}

} // namespace

extern "C" int sentry_screenshot_capture(const char *path, uint32_t)
{
    const QString screenshotPath = pathToString(path);
    if (screenshotPath.isEmpty()) {
        return 1;
    }

    std::unique_ptr<QGuiApplication> ownedApplication;
    QGuiApplication *application = ensureGuiApplication(&ownedApplication);
    if (!application) {
        return 1;
    }

    if (QThread::currentThread() == application->thread()) {
        return grabPrimaryScreen(screenshotPath) ? 0 : 1;
    }

    bool captured = false;
    const bool invoked = QMetaObject::invokeMethod(application,
                                                   [&captured, &screenshotPath]
                                                   {
                                                       captured = grabPrimaryScreen(screenshotPath);
                                                   },
                                                   Qt::BlockingQueuedConnection);
    return invoked && captured ? 0 : 1;
}
