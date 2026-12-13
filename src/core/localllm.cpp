#include "localllm.h"

#include "mediadecoder.h"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QStandardPaths>
#include <QTcpServer>
#include <QThread>
#include <QTimer>

namespace LocalLlm {

const QList<LocalLlmModel>& models()
{
    static const QList<LocalLlmModel> list = {
        {QStringLiteral("qwen2.5-3b"), QObject::tr("Qwen2.5 3B（快速，约 2.0 GB，推荐）"),
         QStringLiteral("qwen2.5-3b-instruct-q4_k_m.gguf"),
         QStringLiteral("https://huggingface.co/Qwen/Qwen2.5-3B-Instruct-GGUF/resolve/main/qwen2.5-3b-instruct-q4_k_m.gguf"),
         2104932768LL},
        {QStringLiteral("qwen2.5-7b"), QObject::tr("Qwen2.5 7B（高质量，约 4.4 GB）"),
         QStringLiteral("Qwen2.5-7B-Instruct-Q4_K_M.gguf"),
         QStringLiteral("https://huggingface.co/bartowski/Qwen2.5-7B-Instruct-GGUF/resolve/main/Qwen2.5-7B-Instruct-Q4_K_M.gguf"),
         4683074240LL},
    };
    return list;
}

LocalLlmModel find(const QString& id)
{
    for (const LocalLlmModel& m : models()) {
        if (m.id == id)
            return m;
    }
    return models().first();
}

QString defaultModelId()
{
    return models().first().id;
}

QString modelsDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/models/llm");
}

QString modelPath(const QString& id)
{
    return modelsDir() + QLatin1Char('/') + find(id).fileName;
}

bool isDownloaded(const QString& id)
{
    return QFileInfo(modelPath(id)).size() > 100 * 1024 * 1024; // 至少 100 MB
}

QString findServerExecutable()
{
    return MediaDecoder::findTool(QStringLiteral("llama-server"));
}

} // namespace LocalLlm

LocalLlmDownloader::LocalLlmDownloader(QObject* parent)
    : QObject(parent)
    , m_nam(new QNetworkAccessManager(this))
{
}

void LocalLlmDownloader::download(const QString& id)
{
    if (isBusy())
        return;
    m_canceled = false;
    if (LocalLlm::isDownloaded(id)) {
        emit finished(true, QString());
        return;
    }
    const LocalLlmModel m = LocalLlm::find(id);
    const QString target = LocalLlm::modelPath(id);
    QDir().mkpath(LocalLlm::modelsDir());
    const QString partPath = target + QStringLiteral(".part");
    m_file.setFileName(partPath);
    m_resumeOffset = QFileInfo::exists(partPath) ? QFileInfo(partPath).size() : 0;
    m_opened = false;
    m_timer.start();

    QNetworkRequest req{QUrl(m.url)};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setTransferTimeout(60000);
    if (m_resumeOffset > 0)
        req.setRawHeader("Range", "bytes=" + QByteArray::number(m_resumeOffset) + "-");
    m_reply = m_nam->get(req);

    auto writeFailed = std::make_shared<bool>(false);
    auto writeErr = std::make_shared<QString>();
    auto ensureOpened = [this, writeFailed, writeErr]() -> bool {
        if (m_opened)
            return true;
        const int status = m_reply ? m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        if (status == 206 && m_resumeOffset > 0) {
            m_opened = m_file.open(QIODevice::WriteOnly | QIODevice::Append);
        } else {
            m_resumeOffset = 0;
            m_opened = m_file.open(QIODevice::WriteOnly | QIODevice::Truncate);
        }
        if (!m_opened) {
            *writeFailed = true;
            *writeErr = m_file.errorString();
        }
        return m_opened;
    };

    connect(m_reply, &QNetworkReply::readyRead, this, [this, ensureOpened, writeFailed, writeErr] {
        const int status = m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status >= 400)
            return;
        if (!ensureOpened()) {
            m_reply->abort();
            return;
        }
        const QByteArray chunk = m_reply->readAll();
        if (!chunk.isEmpty() && m_file.write(chunk) != chunk.size()) {
            *writeFailed = true;
            *writeErr = m_file.errorString();
            m_reply->abort();
        }
    });
    connect(m_reply, &QNetworkReply::downloadProgress, this, [this](qint64 received, qint64 total) {
        const int status = m_reply ? m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        const qint64 base = (status == 206) ? m_resumeOffset : 0;
        const double secs = m_timer.elapsed() / 1000.0;
        emit progress(base + received, total > 0 ? base + total : 0, secs > 0 ? received / secs : 0);
    });
    connect(m_reply, &QNetworkReply::finished, this, [this, target, partPath, ensureOpened, writeFailed, writeErr] {
        QNetworkReply* reply = m_reply;
        m_reply = nullptr;
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (!m_canceled && !*writeFailed && reply->error() == QNetworkReply::NoError && status < 400) {
            const QByteArray tail = reply->readAll();
            if (!ensureOpened() || (!tail.isEmpty() && m_file.write(tail) != tail.size())) {
                *writeFailed = true;
                *writeErr = m_file.errorString();
            }
        }
        if (m_file.isOpen())
            m_file.close();
        if (!m_canceled && !*writeFailed && reply->error() == QNetworkReply::NoError && status < 400) {
            QFile::remove(target);
            if (!m_file.rename(target)) {
                emit finished(false, tr("无法保存模型文件：%1").arg(target));
                return;
            }
            emit finished(true, QString());
            return;
        }
        if (status == 416)
            QFile::remove(partPath);
        const QString err = m_canceled ? QString()
                                       : (*writeFailed ? tr("写入磁盘失败：%1").arg(*writeErr)
                                                       : tr("本地翻译模型下载失败：%1").arg(reply->errorString()));
        emit finished(false, err);
    });
}

void LocalLlmDownloader::cancel()
{
    if (m_reply) {
        m_canceled = true;
        m_reply->abort();
    }
}

LocalLlmServer& LocalLlmServer::instance()
{
    static LocalLlmServer srv;
    return srv;
}

LocalLlmServer::~LocalLlmServer()
{
    stop();
    if (m_procThread) {
        m_procThread->quit();
        m_procThread->wait(3000);
        m_procThread.reset();
    }
}

void LocalLlmServer::ensureThreadLocked()
{
    if (!m_procThread) {
        m_procThread = std::make_unique<QThread>();
        m_procThread->setObjectName(QStringLiteral("LocalLlmServerProc"));
        m_procThread->start();
    }
}

void LocalLlmServer::stopProcessLocked()
{
    if (!m_proc)
        return;
    QProcess* raw = m_proc.release();
    auto doStop = [raw] {
        if (raw->state() != QProcess::NotRunning) {
            raw->terminate();
            if (!raw->waitForFinished(3000)) {
                raw->kill();
                raw->waitForFinished(2000);
            }
        }
        delete raw;
    };
    if (m_procThread && m_procThread->isRunning() && QThread::currentThread() != m_procThread.get())
        QMetaObject::invokeMethod(raw, doStop, Qt::BlockingQueuedConnection);
    else
        doStop();
}

void LocalLlmServer::stop()
{
    QMutexLocker lock(&m_mutex);
    stopProcessLocked();
    m_loadedModel.clear();
    m_port = 0;
}

bool LocalLlmServer::checkHealth(QNetworkAccessManager* nam, int port)
{
    QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1/health").arg(port)));
    req.setTransferTimeout(1500);
    std::unique_ptr<QNetworkReply> reply(nam->get(req));
    QEventLoop loop;
    QObject::connect(reply.get(), &QNetworkReply::finished, &loop, &QEventLoop::quit);
    if (!reply->isFinished())
        loop.exec();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    return status == 200;
}

bool LocalLlmServer::ensureRunning(const QString& modelPath, int parallel, QString* baseUrl, QString* error,
                                   const std::atomic_bool* cancel)
{
    QMutexLocker lock(&m_mutex);
    QNetworkAccessManager nam;
    auto isProcRunning = [&] {
        if (!m_proc)
            return false;
        bool running = false;
        if (m_procThread && m_procThread->isRunning() && QThread::currentThread() != m_procThread.get()) {
            QMetaObject::invokeMethod(
                m_proc.get(), [&] { running = m_proc->state() == QProcess::Running; }, Qt::BlockingQueuedConnection);
        } else {
            running = m_proc->state() == QProcess::Running;
        }
        return running;
    };
    if (isProcRunning() && m_loadedModel == modelPath && m_port > 0 && checkHealth(&nam, m_port)) {
        *baseUrl = QStringLiteral("http://127.0.0.1:%1/v1").arg(m_port);
        return true;
    }

    stopProcessLocked();
    m_loadedModel.clear();
    m_port = 0;

    const QString exe = LocalLlm::findServerExecutable();
    if (exe.isEmpty()) {
        *error = QObject::tr("未找到 llama-server：macOS 请运行 brew install llama.cpp，Windows 请将 llama-server.exe 放到程序旁边");
        return false;
    }
    if (!QFileInfo::exists(modelPath)) {
        *error = QObject::tr("本地翻译模型尚未下载，请在设置中点击下载");
        return false;
    }

    // 申请一个空闲本地端口
    QTcpServer probe;
    if (!probe.listen(QHostAddress::LocalHost, 0)) {
        *error = QObject::tr("无法分配本地端口：%1").arg(probe.errorString());
        return false;
    }
    const int port = probe.serverPort();
    probe.close();

    // 将 llama-server 日志重定向到文件，避免 stdout/stderr 管道写满导致推理死锁
    const QString logDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    QDir().mkpath(logDir);
    const QString logPath = logDir + QStringLiteral("/llama-server.log");
    QFile::remove(logPath);

    const int slotsCount = qBound(1, parallel, 4);
    const QStringList args{
        QStringLiteral("-m"), modelPath,
        QStringLiteral("--host"), QStringLiteral("127.0.0.1"),
        QStringLiteral("--port"), QString::number(port),
        QStringLiteral("-ngl"), QStringLiteral("99"),
        QStringLiteral("-c"), QString::number(4096 * slotsCount),
        QStringLiteral("-np"), QString::number(slotsCount),
    };

    ensureThreadLocked();
    QProcess* rawProc = nullptr;
    QString startErr;
    bool started = false;
    // 在专用常驻线程里创建并启动 QProcess，避免临时工作线程销毁后跨线程操作 QProcess
    QObject anchor;
    anchor.moveToThread(m_procThread.get());
    QMetaObject::invokeMethod(
        &anchor,
        [&] {
            rawProc = new QProcess;
            rawProc->setProcessChannelMode(QProcess::MergedChannels);
            rawProc->setStandardOutputFile(logPath);
            rawProc->start(exe, args);
            started = rawProc->waitForStarted(5000);
            if (!started) {
                startErr = rawProc->errorString();
                delete rawProc;
                rawProc = nullptr;
            }
        },
        Qt::BlockingQueuedConnection);
    if (!started) {
        *error = QObject::tr("启动 llama-server 失败：%1").arg(startErr);
        return false;
    }
    m_proc.reset(rawProc);

    auto readLogTail = [&] {
        QFile f(logPath);
        if (!f.open(QIODevice::ReadOnly))
            return QString();
        if (f.size() > 1024)
            f.seek(f.size() - 1024);
        return QString::fromUtf8(f.readAll().right(300)).trimmed();
    };

    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 120000) {
        if (cancel && cancel->load()) {
            stopProcessLocked();
            *error = QObject::tr("已取消启动本地翻译服务");
            return false;
        }
        if (!isProcRunning()) {
            stopProcessLocked();
            *error = QObject::tr("llama-server 启动后退出：%1").arg(readLogTail());
            return false;
        }
        if (checkHealth(&nam, port)) {
            m_loadedModel = modelPath;
            m_port = port;
            *baseUrl = QStringLiteral("http://127.0.0.1:%1/v1").arg(port);
            return true;
        }
        QThread::msleep(200);
    }

    stopProcessLocked();
    *error = QObject::tr("等待本地翻译模型加载超时");
    return false;
}
