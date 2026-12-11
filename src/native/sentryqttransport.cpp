extern "C" {
#include <include/sentry.h>
}

#include "sentryqttransport_p.h"

#include <QtCore/qbytearray.h>
#include <QtCore/qcoreapplication.h>
#include <QtCore/qeventloop.h>
#include <QtCore/qfile.h>
#include <QtCore/qiodevice.h>
#include <QtCore/qmetaobject.h>
#include <QtCore/qmutex.h>
#include <QtCore/qobject.h>
#include <QtCore/qstring.h>
#include <QtCore/qthread.h>
#include <QtCore/qurl.h>
#include <QtNetwork/qnetworkaccessmanager.h>
#include <QtNetwork/qnetworkreply.h>
#include <QtNetwork/qnetworkrequest.h>
#if defined(SENTRY_QML_CRASH_DAEMON) && defined(QT_GUI_LIB)
#include <QtGui/qguiapplication.h>
#endif

#include <limits>
#include <memory>
#include <new>

namespace {

constexpr int RequestTimeoutMs = 15000;

#if defined(SENTRY_QML_CRASH_DAEMON)
void ensureCrashDaemonApplication()
{
    if (QCoreApplication::instance()) {
        return;
    }

    static int argc = 1;
    static char applicationName[] = "sentry-crash";
    static char *argv[] = {applicationName, nullptr};
#if defined(QT_GUI_LIB)
    static const auto application = std::make_unique<QGuiApplication>(argc, argv);
#else
    static const auto application = std::make_unique<QCoreApplication>(argc, argv);
#endif
}
#endif

class SentryQtNetworkContext
{
public:
    explicit SentryQtNetworkContext(QNetworkAccessManager *manager)
        : m_manager(manager)
    {
        if (m_manager && !m_manager->moveToThread(QThread::currentThread())) {
            m_manager = nullptr;
        }
    }

    ~SentryQtNetworkContext()
    {
        if (m_manager) {
            m_manager->moveToThread(nullptr);
        }
    }

    QNetworkAccessManager *manager() const { return m_manager; }

private:
    QNetworkAccessManager *m_manager;
};

class SentryQtBodyFile : public QIODevice
{
public:
    QString fileName() const { return m_file.fileName(); }
    void setFileName(const QString &fileName) { m_file.setFileName(fileName); }

    void setRange(qint64 offset, qint64 size)
    {
        m_offset = offset;
        m_size = size;
    }

    bool open(OpenMode mode) override
    {
        return m_file.open(mode) && m_file.seek(m_offset) && QIODevice::open(mode | QIODevice::Unbuffered);
    }

    qint64 size() const override { return m_size; }

    bool seek(qint64 pos) override { return QIODevice::seek(pos) && m_file.seek(m_offset + pos); }

protected:
    qint64 readData(char *data, qint64 maxSize) override { return m_file.read(data, qMin(maxSize, m_size - pos())); }
    qint64 writeData(const char *, qint64) override { return -1; }

private:
    QFile m_file;
    qint64 m_offset = 0;
    qint64 m_size = 0;
};

class SentryQtHttpClient
{
public:
    explicit SentryQtHttpClient(QQmlNetworkAccessManagerFactory *factory)
    {
        if (QCoreApplication::instance()) {
            m_manager.reset(factory ? factory->create(nullptr) : new QNetworkAccessManager);
            if (m_manager && !m_manager->moveToThread(nullptr)) {
                m_manager.reset();
            }
        }
    }

    int send(sentry_http_request_t *httpRequest, sentry_http_response_t *httpResponse)
    {
        SentryQtNetworkContext context(m_manager.get());
        QNetworkAccessManager *manager = context.manager();
        if (!manager || QCoreApplication::closingDown()) {
            return 0;
        }

        const char *url = sentry_http_request_get_url(httpRequest);
        const char *method = sentry_http_request_get_method(httpRequest);
        if (!url || !method) {
            return 0;
        }

        QNetworkRequest request(QUrl(QString::fromUtf8(url)));
        const size_t headerCount = sentry_http_request_get_header_count(httpRequest);
        for (size_t i = 0; i < headerCount; ++i) {
            const char *key = nullptr;
            const char *value = nullptr;
            if (sentry_http_request_get_header(httpRequest, i, &key, &value)) {
                request.setRawHeader(QByteArray(key), QByteArray(value));
            }
        }
        request.setTransferTimeout(RequestTimeoutMs);

        QNetworkReply *reply = nullptr;
        SentryQtBodyFile bodyFile;
        size_t bodyLength = 0;
        const char *body = sentry_http_request_get_body(httpRequest, &bodyLength);
        if (body) {
            if (bodyLength > static_cast<size_t>(std::numeric_limits<qsizetype>::max())) {
                return 0;
            }
            reply = manager->sendCustomRequest(request, QByteArray(method),
                QByteArray(body, static_cast<qsizetype>(bodyLength)));
        } else {
#ifdef Q_OS_WIN
            const wchar_t *bodyPath = sentry_http_request_get_body_file_pathw(httpRequest, &bodyLength);
            if (bodyPath) {
                bodyFile.setFileName(QString::fromWCharArray(bodyPath));
            }
#else
            const char *bodyPath = sentry_http_request_get_body_file_path(httpRequest, &bodyLength);
            if (bodyPath) {
                bodyFile.setFileName(QString::fromUtf8(bodyPath));
            }
#endif
            if (!bodyFile.fileName().isEmpty()) {
                const size_t bodyOffset = sentry_http_request_get_body_file_offset(httpRequest);
                if (bodyOffset > static_cast<size_t>(std::numeric_limits<qint64>::max())
                    || bodyLength > static_cast<size_t>(std::numeric_limits<qint64>::max())) {
                    return 0;
                }
                bodyFile.setRange(static_cast<qint64>(bodyOffset), static_cast<qint64>(bodyLength));
                if (!bodyFile.open(QIODevice::ReadOnly)) {
                    return 0;
                }
                reply = manager->sendCustomRequest(request, QByteArray(method), &bodyFile);
            } else {
                reply = manager->sendCustomRequest(request, QByteArray(method), QByteArray());
            }

        }

        return finishRequest(reply, httpResponse);
    }

    void shutdown()
    {
        QMutexLocker locker(&m_replyMutex);
        m_shutdown = true;
        if (m_reply) {
            QMetaObject::invokeMethod(m_reply, &QNetworkReply::abort, Qt::QueuedConnection);
        }
    }

private:
    int finishRequest(QNetworkReply *reply, sentry_http_response_t *httpResponse)
    {
        if (!reply) {
            return 0;
        }

        {
            QMutexLocker locker(&m_replyMutex);
            m_reply = reply;
            if (m_shutdown) {
                reply->abort();
            }
        }

        if (!reply->isFinished()) {
            QEventLoop loop;
            QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
            loop.exec();
        }

        const QVariant statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
        if (statusCode.isValid()) {
            sentry_http_response_set_status_code(httpResponse, statusCode.toInt());
        }
        const auto responseHeaders = reply->rawHeaderPairs();
        for (const auto &header : responseHeaders) {
            sentry_http_response_set_header(httpResponse, header.first.constData(), header.second.constData());
        }

        {
            QMutexLocker locker(&m_replyMutex);
            m_reply = nullptr;
            delete reply;
        }

        return statusCode.isValid() ? 1 : 0;
    }

    std::unique_ptr<QNetworkAccessManager> m_manager;
    QMutex m_replyMutex;
    QNetworkReply *m_reply = nullptr;
    bool m_shutdown = false;
};

sentry_http_client_t *createClient(void *factoryData)
{
#if defined(SENTRY_QML_CRASH_DAEMON)
    ensureCrashDaemonApplication();
#endif
    return new (std::nothrow) SentryQtHttpClient(static_cast<QQmlNetworkAccessManagerFactory *>(factoryData));
}

int sendRequest(sentry_http_client_t *client, sentry_http_request_t *request,
    sentry_http_response_t *response)
{
    return static_cast<SentryQtHttpClient *>(client)->send(request, response);
}

void shutdownClient(sentry_http_client_t *client)
{
    static_cast<SentryQtHttpClient *>(client)->shutdown();
}

void freeClient(sentry_http_client_t *client)
{
    delete static_cast<SentryQtHttpClient *>(client);
}

} // namespace

sentry_transport_t *sentryQtTransportNew(QQmlNetworkAccessManagerFactory *factory)
{
    sentry_transport_t *transport = sentry_http_transport_new(createClient, factory, sendRequest, freeClient);
    if (transport) {
        sentry_http_transport_set_client_shutdown_func(transport, shutdownClient);
    }
    return transport;
}

extern "C" sentry_transport_t *sentry_transport_new_default(void)
{
    return sentryQtTransportNew(nullptr);
}
