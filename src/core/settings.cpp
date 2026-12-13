#include "settings.h"

#include "localllm.h"
#include "modelmanager.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>

namespace Settings {

namespace {

QString providerKeyFor(const QString& id, const char* name)
{
    return QStringLiteral("translate/%1/%2").arg(id, QLatin1String(name));
}

} // namespace

const QList<TranslateProvider>& providers()
{
    // 同时请求数：免费额度的服务每分钟请求数有限，本地 Ollama 一次只算得动一两个请求
    // 推理强度：Gemini Flash 默认先长时间思考，翻译字幕用不着；low 在 2.5 / 3 系列都能用
    static const QList<TranslateProvider> list = {
        {QStringLiteral("dict"), QObject::tr("本地词典直译（离线草稿）"), QString(), QString(), false, 1},
        {QStringLiteral("local"), QObject::tr("内置本地模型（llama.cpp 离线）"), QString(), LocalLlm::defaultModelId(), false, 2},
        {QStringLiteral("gemini"), QStringLiteral("Google AI Studio（Gemini）"),
         QStringLiteral("https://generativelanguage.googleapis.com/v1beta/openai"), QStringLiteral("gemini-flash-latest"), true, 2,
         QStringLiteral("low")},
        {QStringLiteral("deepseek"), QStringLiteral("DeepSeek"), QStringLiteral("https://api.deepseek.com/v1"), QStringLiteral("deepseek-chat"), true, 6},
        {QStringLiteral("openai"), QStringLiteral("OpenAI"), QStringLiteral("https://api.openai.com/v1"), QStringLiteral("gpt-4o-mini"), true, 4},
        {QStringLiteral("ollama"), QObject::tr("本地 Ollama（离线）"), QStringLiteral("http://127.0.0.1:11434/v1"), QStringLiteral("qwen2.5:7b"), false, 2},
        {QStringLiteral("custom"), QObject::tr("其他 OpenAI 兼容服务"), QString(), QString(), true, 4},
    };
    return list;
}

TranslateProvider provider(const QString& id)
{
    for (const TranslateProvider& p : providers()) {
        if (p.id == id)
            return p;
    }
    return providers().first();
}

QString providerId()
{
    return provider(QSettings().value(QStringLiteral("translate/provider")).toString()).id;
}

void setProviderId(const QString& id)
{
    QSettings().setValue(QStringLiteral("translate/provider"), id);
}

QString baseUrl(const QString& id)
{
    return QSettings().value(providerKeyFor(id, "baseUrl"), provider(id).baseUrl).toString();
}

QString baseUrl()
{
    return baseUrl(providerId());
}

void setBaseUrl(const QString& id, const QString& url)
{
    QSettings().setValue(providerKeyFor(id, "baseUrl"), url.trimmed());
}

void setBaseUrl(const QString& url)
{
    setBaseUrl(providerId(), url);
}

QString modelName(const QString& id)
{
    return QSettings().value(providerKeyFor(id, "model"), provider(id).model).toString();
}

QString modelName()
{
    return modelName(providerId());
}

void setModelName(const QString& id, const QString& model)
{
    QSettings().setValue(providerKeyFor(id, "model"), model.trimmed());
}

void setModelName(const QString& model)
{
    setModelName(providerId(), model);
}

int parallel(const QString& id)
{
    return qBound(1, QSettings().value(providerKeyFor(id, "parallel"), provider(id).parallel).toInt(), 16);
}

int parallel()
{
    return parallel(providerId());
}

void setParallel(const QString& id, int n)
{
    QSettings().setValue(providerKeyFor(id, "parallel"), qBound(1, n, 16));
}

void setParallel(int n)
{
    setParallel(providerId(), n);
}

QString reasoningEffort(const QString& id)
{
    return QSettings().value(providerKeyFor(id, "reasoning"), provider(id).reasoningEffort).toString();
}

QString reasoningEffort()
{
    return reasoningEffort(providerId());
}

void setReasoningEffort(const QString& id, const QString& effort)
{
    QSettings().setValue(providerKeyFor(id, "reasoning"), effort);
}

void setReasoningEffort(const QString& effort)
{
    setReasoningEffort(providerId(), effort);
}

QString asrModel()
{
    return ModelManager::find(QSettings().value(QStringLiteral("asr/model")).toString()).id;
}

void setAsrModel(const QString& id)
{
    QSettings().setValue(QStringLiteral("asr/model"), id);
}

bool vadEnabled()
{
    return QSettings().value(QStringLiteral("asr/vad"), true).toBool();
}

void setVadEnabled(bool on)
{
    QSettings().setValue(QStringLiteral("asr/vad"), on);
}

SubtitleWriter::Format outputFormat()
{
    return QSettings().value(QStringLiteral("output/format")).toString() == QLatin1String("ass")
               ? SubtitleWriter::Format::Ass
               : SubtitleWriter::Format::Srt;
}

void setOutputFormat(SubtitleWriter::Format format)
{
    QSettings().setValue(QStringLiteral("output/format"),
                         format == SubtitleWriter::Format::Ass ? QStringLiteral("ass") : QStringLiteral("srt"));
}

SubtitleWriter::Layout layout()
{
    const QString v = QSettings().value(QStringLiteral("output/layout")).toString();
    if (v == QLatin1String("zh"))
        return SubtitleWriter::Layout::ChineseOnly;
    if (v == QLatin1String("ja"))
        return SubtitleWriter::Layout::JapaneseOnly;
    return SubtitleWriter::Layout::Bilingual;
}

void setLayout(SubtitleWriter::Layout layout)
{
    const char* v = layout == SubtitleWriter::Layout::ChineseOnly    ? "zh"
                    : layout == SubtitleWriter::Layout::JapaneseOnly ? "ja"
                                                                     : "both";
    QSettings().setValue(QStringLiteral("output/layout"), QLatin1String(v));
}

SubtitleWriter::Appearance appearance()
{
    QSettings s;
    SubtitleWriter::Appearance a;
    a.top = s.value(QStringLiteral("subtitle/top"), false).toBool();
    a.scale = qBound(0.6, s.value(QStringLiteral("subtitle/scale"), 1.0).toDouble(), 2.0);
    return a;
}

void setAppearance(const SubtitleWriter::Appearance& a)
{
    QSettings s;
    s.setValue(QStringLiteral("subtitle/top"), a.top);
    s.setValue(QStringLiteral("subtitle/scale"), a.scale);
}

bool furigana()
{
    return QSettings().value(QStringLiteral("subtitle/furigana"), true).toBool();
}

void setFurigana(bool on)
{
    QSettings().setValue(QStringLiteral("subtitle/furigana"), on);
}

bool subtitleStyle()
{
    return QSettings().value(QStringLiteral("translate/subtitleStyle"), true).toBool();
}

void setSubtitleStyle(bool on)
{
    QSettings().setValue(QStringLiteral("translate/subtitleStyle"), on);
}

bool translateLyrics()
{
    return QSettings().value(QStringLiteral("translate/lyrics"), false).toBool();
}

void setTranslateLyrics(bool on)
{
    QSettings().setValue(QStringLiteral("translate/lyrics"), on);
}

bool reviewEnabled()
{
    return QSettings().value(QStringLiteral("translate/review"), true).toBool();
}

void setReviewEnabled(bool on)
{
    QSettings().setValue(QStringLiteral("translate/review"), on);
}

bool translateAfterAsr()
{
    return QSettings().value(QStringLiteral("translate/afterAsr"), false).toBool();
}

void setTranslateAfterAsr(bool on)
{
    QSettings().setValue(QStringLiteral("translate/afterAsr"), on);
}

QString glossaryText()
{
    return QSettings().value(QStringLiteral("translate/glossary")).toString();
}

void setGlossaryText(const QString& text)
{
    QSettings().setValue(QStringLiteral("translate/glossary"), text);
}

QList<QPair<QString, QString>> parseGlossary(const QString& text)
{
    QList<QPair<QString, QString>> out;
    for (const QString& line : text.split(QLatin1Char('\n'))) {
        const int eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        const QString ja = line.left(eq).trimmed();
        const QString zh = line.mid(eq + 1).trimmed();
        if (!ja.isEmpty() && !zh.isEmpty())
            out.append({ja, zh});
    }
    return out;
}

bool closeToTray()
{
    return QSettings().value(QStringLiteral("app/closeToTray"), true).toBool();
}

void setCloseToTray(bool on)
{
    QSettings().setValue(QStringLiteral("app/closeToTray"), on);
}

#ifdef Q_OS_MACOS
namespace {
QString launchAgentPath()
{
    return QDir::homePath() + QStringLiteral("/Library/LaunchAgents/io.github.wangchaozhi.kotosub.plist");
}
} // namespace

bool autoStart()
{
    return QFileInfo::exists(launchAgentPath());
}

bool setAutoStart(bool on, QString* error)
{
    const QString path = launchAgentPath();
    if (!on) {
        if (QFile::exists(path) && !QFile::remove(path)) {
            if (error)
                *error = QObject::tr("无法删除开机自启配置：%1").arg(path);
            return false;
        }
        return true;
    }
    const QString exe = QCoreApplication::applicationFilePath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    const QString plist = QStringLiteral(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "  <key>Label</key>\n"
        "  <string>io.github.wangchaozhi.kotosub</string>\n"
        "  <key>ProgramArguments</key>\n"
        "  <array>\n"
        "    <string>%1</string>\n"
        "    <string>--minimized</string>\n"
        "  </array>\n"
        "  <key>RunAtLoad</key>\n"
        "  <true/>\n"
        "</dict>\n"
        "</plist>\n").arg(exe.toHtmlEscaped());
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(plist.toUtf8()) < 0 || !f.commit()) {
        if (error)
            *error = QObject::tr("无法写入开机自启配置：%1").arg(f.errorString());
        return false;
    }
    return true;
}
#elif defined(Q_OS_WIN)
bool autoStart()
{
    QSettings run(QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run"),
                  QSettings::NativeFormat);
    return !run.value(QStringLiteral("KotoSub")).toString().isEmpty();
}

bool setAutoStart(bool on, QString* error)
{
    Q_UNUSED(error);
    QSettings run(QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run"),
                  QSettings::NativeFormat);
    if (on)
        run.setValue(QStringLiteral("KotoSub"),
                     QStringLiteral("\"%1\" --minimized").arg(QDir::toNativeSeparators(QCoreApplication::applicationFilePath())));
    else
        run.remove(QStringLiteral("KotoSub"));
    return true;
}
#else
bool autoStart() { return false; }
bool setAutoStart(bool, QString* error)
{
    if (error)
        *error = QObject::tr("当前系统暂不支持开机自启设置");
    return false;
}
#endif

QString keysFilePath()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/keys.json");
}

namespace {

QJsonObject loadKeysObject()
{
    QFile f(keysFilePath());
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

} // namespace

QString apiKey(const QString& providerId)
{
    if (const QString env = qEnvironmentVariable("KOTOSUB_API_KEY"); !env.isEmpty())
        return env;
    if (const QString env = qEnvironmentVariable("JIMAKU_API_KEY"); !env.isEmpty())
        return env;
    return loadKeysObject().value(providerId).toString().trimmed();
}

bool setApiKey(const QString& providerId, const QString& key, QString* error)
{
    QJsonObject obj = loadKeysObject();
    const QString trimmed = key.trimmed();
    if (trimmed.isEmpty())
        obj.remove(providerId);
    else
        obj.insert(providerId, trimmed);

    const QString path = keysFilePath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error)
            *error = QObject::tr("无法保存密钥配置文件：%1").arg(f.errorString());
        return false;
    }
    // 在 commit 之前先收紧权限为仅当前用户可读可写，避免落盘瞬间出现 0644 可读窗口
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    if (f.write(QJsonDocument(obj).toJson(QJsonDocument::Indented)) < 0 || !f.commit()) {
        if (error)
            *error = QObject::tr("无法保存密钥配置文件：%1").arg(f.errorString());
        return false;
    }
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

bool hasApiKey(const QString& providerId)
{
    return !apiKey(providerId).isEmpty();
}

TranslatorConfig translatorConfig()
{
    TranslatorConfig c;
    c.baseUrl = baseUrl();
    c.model = modelName();
    c.apiKey = apiKey(providerId());
    c.glossary = parseGlossary(glossaryText());
    c.subtitleStyle = subtitleStyle();
    c.translateLyrics = translateLyrics();
    c.parallel = parallel();
    c.reasoningEffort = reasoningEffort();
    if (providerId() == QLatin1String("dict")) {
        c.localDictMode = true;
    } else if (providerId() == QLatin1String("local")) {
        c.localLlmModelPath = LocalLlm::modelPath(modelName());
        c.batchSize = 12; // 本地 3B/7B 模型批次不宜过大，避免遗漏或复读占位符
    }
    c.cacheDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/translate");
    return c;
}

} // namespace Settings
