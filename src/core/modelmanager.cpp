#include "modelmanager.h"

#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <memory>

namespace {

const QString kWhisperBase = QStringLiteral("https://huggingface.co/ggerganov/whisper.cpp/resolve/main/");
const QString kKotobaBase = QStringLiteral("https://huggingface.co/kotoba-tech/kotoba-whisper-v2.0-ggml/resolve/main/");
const QString kVadFileName = QStringLiteral("ggml-silero-v6.2.0.bin");
const QString kVadUrl = QStringLiteral("https://huggingface.co/ggml-org/whisper-vad/resolve/main/ggml-silero-v6.2.0.bin");

} // namespace

ModelManager::ModelManager(QObject* parent)
    : QObject(parent)
    , m_nam(new QNetworkAccessManager(this))
{
}

const QList<ModelInfo>& ModelManager::models()
{
    static const QList<ModelInfo> list = {
        {QStringLiteral("large-v3-turbo"), tr("高精度（large-v3-turbo，推荐）"),
         tr("综合最稳：日英混杂、歌词、综艺与精确词级时间轴首选（约 1.6 GB）"),
         QStringLiteral("ggml-large-v3-turbo.bin"), kWhisperBase + QStringLiteral("ggml-large-v3-turbo.bin"), 1624555275},
        {QStringLiteral("large-v3-turbo-q8_0"), tr("高精度轻量（large-v3-turbo Q8）"),
         tr("与 large-v3-turbo 精度几乎一致，体积与内存占用减半（约 874 MB）"),
         QStringLiteral("ggml-large-v3-turbo-q8_0.bin"), kWhisperBase + QStringLiteral("ggml-large-v3-turbo-q8_0.bin"), 874188075},
        {QStringLiteral("kotoba-v2.0"), tr("日语专精（kotoba-whisper-v2.0）"),
         tr("日语专用微调：纯日语访谈、日剧、播客的汉字与口语更地道（约 1.5 GB）"),
         QStringLiteral("ggml-kotoba-whisper-v2.0.bin"), kKotobaBase + QStringLiteral("ggml-kotoba-whisper-v2.0.bin"), 1519521155},
        {QStringLiteral("kotoba-v2.0-q5_0"), tr("日语专精轻量（kotoba-whisper-v2.0 Q5）"),
         tr("日语专用轻量版：纯日语高准确率，下载更快、显存占用更低（约 538 MB）"),
         QStringLiteral("ggml-kotoba-whisper-v2.0-q5_0.bin"), kKotobaBase + QStringLiteral("ggml-kotoba-whisper-v2.0-q5_0.bin"), 537819875},
        {QStringLiteral("medium"), tr("均衡（medium）"),
         tr("经典均衡模型：速度与精度折中，适合中低配设备（约 1.5 GB）"),
         QStringLiteral("ggml-medium.bin"), kWhisperBase + QStringLiteral("ggml-medium.bin"), 1533763059},
        {QStringLiteral("small"), tr("快速（small）"),
         tr("极速轻量：仅约 488 MB，适合低配设备或快速预览草稿"),
         QStringLiteral("ggml-small.bin"), kWhisperBase + QStringLiteral("ggml-small.bin"), 487601967},
    };
    return list;
}

QString ModelManager::defaultModelId()
{
    return models().first().id;
}

ModelInfo ModelManager::find(const QString& id)
{
    for (const ModelInfo& m : models()) {
        if (m.id == id)
            return m;
    }
    return models().first();
}

QString ModelManager::modelsDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/models");
}

QString ModelManager::modelPath(const QString& id)
{
    return modelsDir() + QLatin1Char('/') + find(id).fileName;
}

bool ModelManager::isDownloaded(const QString& id)
{
    return QFileInfo(modelPath(id)).size() > 1024 * 1024;
}

QString ModelManager::vadModelPath()
{
    return modelsDir() + QLatin1Char('/') + kVadFileName;
}

bool ModelManager::isVadDownloaded()
{
    return QFileInfo(vadModelPath()).size() > 100 * 1024;
}

bool ModelManager::ensureVadModelSync(QString* error, const std::atomic_bool* cancel)
{
    if (isVadDownloaded())
        return true;
    const QString target = vadModelPath();
    QDir().mkpath(modelsDir());
    QNetworkAccessManager nam;
    QNetworkRequest req{QUrl(kVadUrl)};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setTransferTimeout(20000);
    std::unique_ptr<QNetworkReply> reply(nam.get(req));
    QEventLoop loop;
    QObject::connect(reply.get(), &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
        if (cancel && cancel->load())
            reply->abort();
    });
    poll.start(200);
    if (!reply->isFinished())
        loop.exec();
    if (cancel && cancel->load())
        return false;
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (reply->error() != QNetworkReply::NoError || status >= 400) {
        if (error)
            *error = reply->errorString();
        return false;
    }
    const QByteArray data = reply->readAll();
    if (data.size() < 100 * 1024) {
        if (error)
            *error = tr("VAD 模型文件不完整");
        return false;
    }
    QSaveFile f(target);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size() || !f.commit()) {
        if (error)
            *error = f.errorString();
        return false;
    }
    return true;
}

void ModelManager::download(const QString& id)
{
    if (isBusy())
        return;
    m_canceled = false;
    if (isDownloaded(id)) {
        emit finished(true, QString());
        return;
    }
    const QUrl url(find(id).url);
    const QString target = modelPath(id);
    QDir().mkpath(modelsDir());
    const QString partPath = target + QStringLiteral(".part");
    m_file.setFileName(partPath);
    m_resumeOffset = QFileInfo::exists(partPath) ? QFileInfo(partPath).size() : 0;
    m_opened = false;
    m_timer.start();

    QNetworkRequest req(url);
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
        // 416 说明本地 .part 已过期或越界，删掉以便下次重下；取消或网络中断则保留 .part 支持续传
        if (status == 416)
            QFile::remove(partPath);
        const QString err = m_canceled ? QString()
                                       : (*writeFailed ? tr("写入磁盘失败：%1").arg(*writeErr)
                                                       : tr("模型下载失败：%1").arg(reply->errorString()));
        emit finished(false, err);
    });
}

void ModelManager::cancel()
{
    if (m_reply) {
        m_canceled = true;
        m_reply->abort();
    }
}
