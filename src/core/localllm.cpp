#include "localllm.h"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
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
#ifdef Q_OS_WIN
    const QString exeName = QStringLiteral("llama-server.exe");
#else
    const QString exeName = QStringLiteral("llama-server");
#endif
    // 1. 程序同目录（打包发布时优先用自带的）
    if (QCoreApplication::instance()) {
        const QString bundled = QCoreApplication::applicationDirPath() + QLatin1Char('/') + exeName;
        if (QFileInfo(bundled).isExecutable())
            return bundled;
    }
    // 2. 系统 PATH
    if (const QString found = QStandardPaths::findExecutable(QStringLiteral("llama-server")); !found.isEmpty())
        return found;
#ifdef Q_OS_MACOS
    // 3. macOS .app 进程默认 PATH 不一定包含 Homebrew
    for (const char* p : {"/opt/homebrew/bin/llama-server", "/usr/local/bin/llama-server"}) {
        if (QFileInfo(QString::fromLatin1(p)).isExecutable())
            return QString::fromLatin1(p);
    }
#endif
    return {};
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
    if (m_resumeOffset > 0)
        req.setRawHeader("Range", "bytes=" + QByteArray::number(m_resumeOffset) + "-");
    m_reply = m_nam->get(req);

    auto ensureOpened = [this]() -> bool {
        if (m_opened)
            return true;
        const int status = m_reply ? m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        if (status == 206 && m_resumeOffset > 0) {
            m_opened = m_file.open(QIODevice::WriteOnly | QIODevice::Append);
        } else {
            m_resumeOffset = 0;
            m_opened = m_file.open(QIODevice::WriteOnly | QIODevice::Truncate);
        }
        return m_opened;
    };

    connect(m_reply, &QNetworkReply::readyRead, this, [this, ensureOpened] {
        const int status = m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status >= 400)
            return;
        if (ensureOpened())
            m_file.write(m_reply->readAll());
    });
    connect(m_reply, &QNetworkReply::downloadProgress, this, [this](qint64 received, qint64 total) {
        const int status = m_reply ? m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        const qint64 base = (status == 206) ? m_resumeOffset : 0;
        const double secs = m_timer.elapsed() / 1000.0;
        emit progress(base + received, total > 0 ? base + total : 0, secs > 0 ? received / secs : 0);
    });
    connect(m_reply, &QNetworkReply::finished, this, [this, target, partPath, ensureOpened] {
        QNetworkReply* reply = m_reply;
        m_reply = nullptr;
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (!m_canceled && reply->error() == QNetworkReply::NoError && status < 400) {
            if (ensureOpened())
                m_file.write(reply->readAll());
            m_file.close();
            QFile::remove(target);
            if (!m_file.rename(target)) {
                emit finished(false, tr("无法保存模型文件：%1").arg(target));
                return;
            }
            emit finished(true, QString());
            return;
        }
        if (m_file.isOpen())
            m_file.close();
        if (status == 416)
            QFile::remove(partPath);
        emit finished(false, m_canceled ? QString() : tr("本地翻译模型下载失败：%1").arg(reply->errorString()));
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
}

void LocalLlmServer::stop()
{
    QMutexLocker lock(&m_mutex);
    if (m_proc) {
        if (m_proc->state() != QProcess::NotRunning) {
            m_proc->terminate();
            if (!m_proc->waitForFinished(3000)) {
                m_proc->kill();
                m_proc->waitForFinished(2000);
            }
        }
        m_proc.reset();
    }
    m_loadedModel.clear();
    m_port = 0;
}

bool LocalLlmServer::checkHealth(int port) const
{
    QNetworkAccessManager nam;
    QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1/health").arg(port)));
    req.setTransferTimeout(1500);
    QNetworkReply* reply = nam.get(req);
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    if (!reply->isFinished())
        loop.exec();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    reply->deleteLater();
    return status == 200;
}

bool LocalLlmServer::ensureRunning(const QString& modelPath, int parallel, QString* baseUrl, QString* error,
                                   const std::atomic_bool* cancel)
{
    QMutexLocker lock(&m_mutex);
    if (m_proc && m_proc->state() == QProcess::Running && m_loadedModel == modelPath && m_port > 0 && checkHealth(m_port)) {
        *baseUrl = QStringLiteral("http://127.0.0.1:%1/v1").arg(m_port);
        return true;
    }

    if (m_proc) {
        if (m_proc->state() != QProcess::NotRunning) {
            m_proc->terminate();
            if (!m_proc->waitForFinished(3000))
                m_proc->kill();
        }
        m_proc.reset();
    }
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

    auto proc = std::make_unique<QProcess>();
    proc->setProcessChannelMode(QProcess::MergedChannels);
    const int slotsCount = qBound(1, parallel, 4);
    const QStringList args{
        QStringLiteral("-m"), modelPath,
        QStringLiteral("--host"), QStringLiteral("127.0.0.1"),
        QStringLiteral("--port"), QString::number(port),
        QStringLiteral("-ngl"), QStringLiteral("99"),
        QStringLiteral("-c"), QString::number(4096 * slotsCount),
        QStringLiteral("-np"), QString::number(slotsCount),
    };
    proc->start(exe, args);
    if (!proc->waitForStarted(5000)) {
        *error = QObject::tr("启动 llama-server 失败：%1").arg(proc->errorString());
        return false;
    }

    QByteArray logBuf;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 120000) {
        if (cancel && cancel->load()) {
            proc->terminate();
            proc->waitForFinished(2000);
            *error = QObject::tr("已取消启动本地翻译服务");
            return false;
        }
        if (proc->waitForReadyRead(100))
            logBuf += proc->readAll();
        if (proc->state() == QProcess::NotRunning) {
            logBuf += proc->readAll();
            *error = QObject::tr("llama-server 启动后退出：%1").arg(QString::fromUtf8(logBuf.right(300)).trimmed());
            return false;
        }
        if (checkHealth(port)) {
            m_proc = std::move(proc);
            m_loadedModel = modelPath;
            m_port = port;
            *baseUrl = QStringLiteral("http://127.0.0.1:%1/v1").arg(port);
            return true;
        }
        QThread::msleep(200);
    }

    proc->terminate();
    proc->waitForFinished(2000);
    *error = QObject::tr("等待本地翻译模型加载超时");
    return false;
}
