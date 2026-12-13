#include "burner.h"

#include "mediadecoder.h"

#include <QDir>
#include <QHash>
#include <QMutex>
#include <QRegularExpression>

Burner::Burner(QObject* parent)
    : QObject(parent)
{
    m_process.setProcessChannelMode(QProcess::MergedChannels);
    connect(&m_process, &QProcess::readyRead, this, [this] {
        const QByteArray chunk = m_process.readAll();
        m_log += chunk;
        if (m_log.size() > 8192)
            m_log = m_log.right(8192);
        static const QRegularExpression re(QStringLiteral("time=(\\d+):(\\d+):(\\d+(?:\\.\\d+)?)"));
        auto it = re.globalMatch(QString::fromUtf8(chunk));
        double t = -1;
        while (it.hasNext()) {
            const auto m = it.next();
            t = m.captured(1).toInt() * 3600 + m.captured(2).toInt() * 60 + m.captured(3).toDouble();
        }
        if (t >= 0 && m_duration > 0)
            emit progress(qMin(1.0, t / m_duration));
    });
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        if (err == QProcess::FailedToStart && !m_canceled)
            emit finished(false, tr("启动 ffmpeg 失败：%1").arg(m_process.errorString()));
    });
    connect(&m_process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        if (m_canceled) {
            emit finished(false, QString());
        } else if (status != QProcess::NormalExit || code != 0) {
            const QString log = QString::fromUtf8(m_log).trimmed();
            emit finished(false, tr("ffmpeg 烧录失败：%1").arg(log.section(QLatin1Char('\n'), -3)));
        } else {
            emit finished(true, QString());
        }
    });
}

Burner::~Burner()
{
    if (m_process.state() != QProcess::NotRunning) {
        m_canceled = true;
        m_process.kill();
        m_process.waitForFinished(2000);
    }
}

QString Burner::escapeFilterPath(const QString& path)
{
    QString p = QDir::fromNativeSeparators(path);
    p.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    p.replace(QLatin1Char(':'), QStringLiteral("\\:"));
    // FFmpeg 单引号字符串内不支持 \'，需用 '\'' 闭合重开
    p.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
    return p;
}

bool Burner::supportsHardSubtitles()
{
    const QString ffmpeg = MediaDecoder::findTool(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        return false;
    static QMutex cacheMutex;
    static QHash<QString, bool> cache;
    {
        QMutexLocker lock(&cacheMutex);
        const auto it = cache.constFind(ffmpeg);
        if (it != cache.cend())
            return *it;
    }
    QProcess p;
    p.start(ffmpeg, {QStringLiteral("-hide_banner"), QStringLiteral("-filters")});
    if (!p.waitForFinished(10000)) {
        p.kill();
        p.waitForFinished(2000);
        return false;
    }
    static const QRegularExpression re(QStringLiteral("\\ssubtitles\\s"));
    const bool ok = re.match(QString::fromUtf8(p.readAllStandardOutput())).hasMatch();
    QMutexLocker lock(&cacheMutex);
    cache.insert(ffmpeg, ok);
    return ok;
}

void Burner::run(const QStringList& args, double duration)
{
    if (m_process.state() != QProcess::NotRunning) {
        m_canceled = true;
        m_process.kill();
        m_process.waitForFinished(2000);
    }
    m_duration = duration;
    m_canceled = false;
    m_log.clear();
    const QString ffmpeg = MediaDecoder::findTool(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty()) {
        emit finished(false, tr("找不到 ffmpeg"));
        return;
    }
    m_process.start(ffmpeg, QStringList{QStringLiteral("-nostdin"), QStringLiteral("-y")} + args);
}

QStringList Burner::videoEncoderArgs(const QString& video)
{
    const QString ffmpeg = MediaDecoder::findTool(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        return {QStringLiteral("-c:v"), QStringLiteral("libx264"), QStringLiteral("-preset"), QStringLiteral("veryfast"),
                QStringLiteral("-crf"), QStringLiteral("20")};
#ifdef Q_OS_MACOS
    static QMutex encMutex;
    static QHash<QString, bool> vtCache;
    bool hasVt = false;
    {
        QMutexLocker lock(&encMutex);
        const auto it = vtCache.constFind(ffmpeg);
        if (it != vtCache.cend()) {
            hasVt = *it;
        } else {
            lock.unlock();
            QProcess p;
            p.start(ffmpeg, {QStringLiteral("-hide_banner"), QStringLiteral("-encoders")});
            if (!p.waitForFinished(10000)) {
                p.kill();
                p.waitForFinished(2000);
            } else {
                hasVt = QString::fromUtf8(p.readAllStandardOutput()).contains(QLatin1String(" h264_videotoolbox "));
            }
            QMutexLocker relock(&encMutex);
            vtCache.insert(ffmpeg, hasVt);
        }
    }
    // Apple 芯片的硬件编码：长视频重新编码快好几倍。码率跟原视频一致，画质基本不损失
    if (hasVt) {
        qint64 bitrate = 0;
        const QString ffprobe = MediaDecoder::findTool(QStringLiteral("ffprobe"));
        if (!ffprobe.isEmpty()) {
            QProcess probe;
            probe.start(ffprobe,
                        {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-select_streams"), QStringLiteral("v:0"),
                         QStringLiteral("-show_entries"), QStringLiteral("stream=bit_rate"), QStringLiteral("-of"),
                         QStringLiteral("csv=p=0"), video});
            if (!probe.waitForFinished(10000)) {
                probe.kill();
                probe.waitForFinished(2000);
            } else {
                bitrate = QString::fromUtf8(probe.readAllStandardOutput()).trimmed().toLongLong();
            }
        }
        if (bitrate <= 0)
            bitrate = 6000000;
        return {QStringLiteral("-c:v"), QStringLiteral("h264_videotoolbox"), QStringLiteral("-b:v"), QString::number(bitrate)};
    }
#else
    Q_UNUSED(video);
#endif
    return {QStringLiteral("-c:v"), QStringLiteral("libx264"), QStringLiteral("-preset"), QStringLiteral("veryfast"),
            QStringLiteral("-crf"), QStringLiteral("20")};
}

void Burner::start(const QString& video, const QString& assFile, const QString& output, double duration)
{
    run(QStringList{QStringLiteral("-i"), video, QStringLiteral("-vf"), QStringLiteral("subtitles='%1'").arg(escapeFilterPath(assFile))}
            + videoEncoderArgs(video) + QStringList{QStringLiteral("-c:a"), QStringLiteral("copy"), output},
        duration);
}

void Burner::startSoft(const QString& video, const QString& srtFile, const QString& output, double duration)
{
    run({QStringLiteral("-i"), video, QStringLiteral("-i"), srtFile, QStringLiteral("-map"), QStringLiteral("0:v"),
         QStringLiteral("-map"), QStringLiteral("0:a?"), QStringLiteral("-map"), QStringLiteral("1"), QStringLiteral("-c"),
         QStringLiteral("copy"), QStringLiteral("-c:s"), QStringLiteral("mov_text"), QStringLiteral("-metadata:s:s:0"),
         QStringLiteral("language=chi"), output},
        duration);
}

void Burner::startRemux(const QString& video, const QString& output, double duration)
{
    run({QStringLiteral("-i"), video, QStringLiteral("-map"), QStringLiteral("0:v:0"), QStringLiteral("-map"), QStringLiteral("0:a:0?"),
         QStringLiteral("-c"), QStringLiteral("copy"), QStringLiteral("-sn"), output},
        duration);
}

void Burner::cancel()
{
    if (m_process.state() != QProcess::NotRunning) {
        m_canceled = true;
        m_process.kill();
    }
}
