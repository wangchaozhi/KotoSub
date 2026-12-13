#include "updatechecker.h"

#include "core/version.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSettings>

namespace {

const char* kLatestRelease = "https://api.github.com/repos/wangchaozhi/KotoSub/releases/latest";

} // namespace

UpdateChecker::UpdateChecker(QObject* parent)
    : QObject(parent)
    , m_nam(new QNetworkAccessManager(this))
{
}

void UpdateChecker::check(bool quiet)
{
    if (m_checking)
        return;
    QSettings settings;
    const QDateTime last = settings.value(QStringLiteral("update/lastCheck")).toDateTime();
    if (quiet && last.isValid() && last.secsTo(QDateTime::currentDateTime()) < 24 * 3600)
        return;
    m_checking = true;

    QNetworkRequest req(QUrl(QString::fromLatin1(kLatestRelease)));
    req.setRawHeader("Accept", "application/vnd.github+json");
    req.setRawHeader("User-Agent", "KotoSub");
    req.setTransferTimeout(15000);
    QNetworkReply* reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, quiet] {
        m_checking = false;
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 404) { // 还没有发布过版本
            QSettings().setValue(QStringLiteral("update/lastCheck"), QDateTime::currentDateTime());
            if (!quiet)
                emit upToDate();
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            if (!quiet)
                emit failed(reply->errorString());
            return;
        }
        QSettings().setValue(QStringLiteral("update/lastCheck"), QDateTime::currentDateTime());
        const QJsonObject o = QJsonDocument::fromJson(reply->readAll()).object();
        const QString tag = o.value(QStringLiteral("tag_name")).toString();
        if (!tag.isEmpty() && compareVersions(QStringLiteral(APP_VERSION), tag) < 0) {
            QString downloadUrl = o.value(QStringLiteral("html_url")).toString();
            // 优先匹配当前平台的安装包直链，找不到时回退到 Release 页面
            for (const QJsonValue& v : o.value(QStringLiteral("assets")).toArray()) {
                const QJsonObject a = v.toObject();
                const QString name = a.value(QStringLiteral("name")).toString().toLower();
#ifdef Q_OS_MACOS
                const bool match = name.contains(QStringLiteral("macos"))
                                   && (name.endsWith(QStringLiteral(".dmg")) || name.endsWith(QStringLiteral(".zip")));
#elif defined(Q_OS_WIN)
                const bool match = name.contains(QStringLiteral("windows")) && name.endsWith(QStringLiteral(".zip"));
#else
                const bool match = false;
#endif
                if (match && !a.value(QStringLiteral("browser_download_url")).toString().isEmpty()) {
                    downloadUrl = a.value(QStringLiteral("browser_download_url")).toString();
                    break;
                }
            }
            const QString notes = o.value(QStringLiteral("body")).toString().trimmed();
            emit updateAvailable(tag, downloadUrl, notes);
        } else if (!quiet)
            emit upToDate();
    });
}
