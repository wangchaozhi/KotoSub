#include "translator.h"

#include "dictionary.h"
#include "localllm.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <algorithm>
#include <memory>

namespace {

// 提示词改了就把版本号加一，旧缓存自然失效
const char* kPromptVersion = "v4";

const char* kTranslatePrompt =
    "你是专业的日译中字幕译者。用户发来一个 JSON：lines 是需要逐条翻译的日文字幕字符串数组；"
    "可选字段 s 是与 lines 等长的句号数组（句号相同的连续几条属于同一句话）；"
    "可选字段 before / after 是前后文（只用来理解语境，不要翻译），glossary 是 [[\"日文\",\"中文\"],...] 术语表（必须使用）。\n"
    "要求：\n"
    "1. 译成自然、口语化的简体中文（不要用繁体字），符合字幕阅读习惯，不加任何解释或注释。\n"
    "2. 若提供 s，句号相同的连续几条是同一句话被切成了几段：先把整句理解并翻译成通顺的中文，"
    "再把译文按中文语序分成同样多段，依次对应这几条，每段尽量对应该条日文所说的内容；每段都不能为空。\n"
    "3. 输出条数和顺序必须与 lines 完全一致，不得合并或遗漏。\n"
    "4. 原文来自语音识别，可能有同音错字，请结合上下文按正确的意思翻译；人名、团体名前后保持一致，外来语用通行译名。"
    "听不清或不认识的人名照原文保留，不要编造名字。\n";

const char* kReviewPrompt =
    "你是日语视频字幕的校对。用户发来 JSON：lines 里每项是 \"序号\\t日文\\t中文\"；"
    "可选字段 glossary 是 [[\"日文\",\"中文\"],...] 已确定译法。\n"
    "任务：\n"
    "1. 结合上下文找出明显的语音识别错误（同音错字、外来语听错），给出纠正后的日文。\n"
    "2. 修正受识别错误影响、违反 glossary、或同一专有名词前后译法不一致的中文译文。中文用简体。\n"
    "严格限制：\n"
    "- 只改有把握的地方；拿不准就不改。宁可漏改，不要改错。\n"
    "- 绝不能把一个人的名字换成另一个人的名字；不认识的名字保留原样。\n"
    "- 每行只改这一行自己的内容，不要把相邻行的内容并进来，也不要删掉这一行原有的意思。\n"
    "- 不要为了润色而改写译文。\n"
    "只列出需要修改的行，不需要改的行不要输出。只输出 JSON：\n"
    "{\"fixes\": [{\"i\": 序号, \"ja\": \"纠正后的日文（不改则省略）\", \"zh\": \"修改后的中文（不改则省略）\"}]}";

const char* kTermsPrompt =
    "从下面的日语视频字幕里找出人名、团体名、作品名、地名、品牌等专有名词，给出统一的中文译法，并用一句话概括视频内容。"
    "每条字幕是 \"日文 ｜ 现有中文译文\"（还没翻译时只有日文）。"
    "现有译文里已经有的译法优先沿用其中最常见的一种；不认识的人名照原文保留，不要编造；拿不准的不要列出。"
    "glossary 里已经确定的不用重复。\n"
    "另外列出在好几行里反复出现、被语音识别写错的专有名词（人名、队名、团体名、作品名；同音错字、外来语听错、大小写错，"
    "例如队名 DeNA 被写成 dna 或 DNA）：wrong 必须是字幕日文里原样出现的字符串，right 是正确写法。"
    "同一个名字在日文里出现了几种写法时，每种错误写法各列一条（大小写不同也算不同写法）。"
    "这些会在全片统一替换，所以只列有把握的专有名词；普通词、术语、只出现一次的错误都不要列（逐行校对会处理）。\n"
    "只输出 JSON：{\"summary\": \"一句话概括视频内容\", \"terms\": [{\"ja\": \"日文\", \"zh\": \"中文\"}], "
    "\"asr\": [{\"wrong\": \"错误写法\", \"right\": \"正确写法\"}]}";

// 短且仅由平假名/长音符/标点组成的应答句（如 うん、はい、そう）不可能含专有名词，提取术语时跳过以省 token
bool isTrivialTermLine(const QString& ja)
{
    const QString t = ja.trimmed();
    if (t.isEmpty() || t.size() > 4)
        return false;
    for (QChar c : t) {
        const ushort u = c.unicode();
        const bool hira = (u >= 0x3040 && u <= 0x309F) || u == 0x30FC;
        if (!hira && !c.isPunct() && !c.isSpace())
            return false;
    }
    return true;
}

QJsonArray compactGlossaryFor(const QList<QPair<QString, QString>>& glossary, const QString& haystack)
{
    QJsonArray arr;
    for (const auto& [ja, zh] : glossary) {
        if (!ja.isEmpty() && haystack.contains(ja, Qt::CaseInsensitive))
            arr.append(QJsonArray{ja, zh});
    }
    return arr;
}

constexpr int kReviewChunk = 150; // 校对时每次交给模型的行数
constexpr int kTermsChunk = 600;  // 提取术语时每次交给模型的行数

QStringList toStringList(const QJsonArray& arr)
{
    QStringList out;
    for (const QJsonValue& v : arr) {
        if (!v.isString())
            return {};
        out << v.toString().trimmed();
    }
    return out;
}

// 从回复里取出 JSON 文本：去掉 ``` 外壳和前后多余的说明
QString stripJson(const QString& content, QChar open, QChar close)
{
    QString text = content.trimmed();
    static const QRegularExpression fence(QStringLiteral("```(?:json)?\\s*([\\s\\S]*?)```"));
    const auto m = fence.match(text);
    if (m.hasMatch())
        text = m.captured(1).trimmed();
    const int start = text.indexOf(open);
    const int end = text.lastIndexOf(close);
    return start >= 0 && end > start ? text.mid(start, end - start + 1) : QString();
}

} // namespace

bool Translator::endsSentence(const QString& ja)
{
    const QString t = ja.trimmed();
    static const QString marks = QStringLiteral("。！？!?…♪");
    return !t.isEmpty() && marks.contains(t.back());
}

Translator::Translator(TranslatorConfig config)
    : m_config(std::move(config))
{
    while (m_config.baseUrl.endsWith(QLatin1Char('/')))
        m_config.baseUrl.chop(1);
}

bool Translator::prepare(QString* error, const std::atomic_bool* cancel)
{
    if (m_config.localDictMode) {
        if (!Dictionary::instance().isOpen() && Dictionary::isInstalled())
            Dictionary::instance().open(Dictionary::defaultPath(), error);
        if (!Dictionary::instance().isOpen()) {
            if (error && error->isEmpty())
                *error = tr("本地日中词典尚未安装，请在设置中下载或导入本地词典");
            return false;
        }
        return true;
    }
    if (!m_config.localLlmModelPath.isEmpty()) {
        QString url;
        if (!LocalLlmServer::instance().ensureRunning(m_config.localLlmModelPath, m_config.parallel, &url, error, cancel))
            return false;
        m_config.baseUrl = url;
    }
    return true;
}

TranslateUsage Translator::usage() const
{
    return {m_promptTokens.load(), m_completionTokens.load(), m_cachedTokens.load(),
            m_requests.load(), m_cacheHits.load(), m_rateLimited.load()};
}

QStringList Translator::parseReply(const QString& content, int expected)
{
    QStringList result;
    const QString trimmed = content.trimmed();
    const int objStart = trimmed.indexOf(QLatin1Char('{'));
    const int arrStart = trimmed.indexOf(QLatin1Char('['));
    if (objStart >= 0 && (arrStart < 0 || objStart < arrStart)) {
        const QJsonObject obj = QJsonDocument::fromJson(stripJson(content, QLatin1Char('{'), QLatin1Char('}')).toUtf8()).object();
        for (const char* key : {"t", "translations", "lines"}) {
            if (obj.value(QLatin1String(key)).isArray()) {
                result = toStringList(obj.value(QLatin1String(key)).toArray());
                break;
            }
        }
    } else if (arrStart >= 0) {
        result = toStringList(QJsonDocument::fromJson(stripJson(content, QLatin1Char('['), QLatin1Char(']')).toUtf8()).array());
    }
    if (result.size() != expected)
        return {};
    // 拦截小模型照抄模板占位符（如 "第1条译文"）
    static const QRegularExpression placeholder(QStringLiteral("^第\\s*\\d+\\s*条译文$"));
    int placeholderHits = 0;
    for (const QString& s : result) {
        if (placeholder.match(s).hasMatch())
            ++placeholderHits;
    }
    if (placeholderHits > 0)
        return {};
    return result;
}

QList<int> Translator::sentenceGroups(const QStringList& lines)
{
    QList<int> groups;
    int g = 0;
    for (int i = 0; i < lines.size(); ++i) {
        groups << g;
        if (endsSentence(lines[i]))
            ++g;
    }
    return groups;
}

QString Translator::applySubtitleStyle(const QString& zh)
{
    QString s = zh.trimmed();
    static const QString trailing = QStringLiteral("。，、,.；;：:");
    while (!s.isEmpty() && trailing.contains(s.back()))
        s.chop(1);
    static const QRegularExpression inner(QStringLiteral("\\s*[，、；。]\\s*"));
    s.replace(inner, QStringLiteral(" "));
    static const QRegularExpression spaces(QStringLiteral("\\s{2,}"));
    s.replace(spaces, QStringLiteral(" "));
    return s.trimmed();
}

Translator::ParsedReview Translator::parseReview(const QString& content, int firstIndex, int lineCount)
{
    ParsedReview r;
    const QJsonDocument doc = QJsonDocument::fromJson(stripJson(content, QLatin1Char('{'), QLatin1Char('}')).toUtf8());
    if (!doc.isObject())
        return r;
    const QJsonObject obj = doc.object();
    r.ok = true;
    r.summary = obj.value(QStringLiteral("summary")).toString().trimmed();
    for (const QJsonValue& v : obj.value(QStringLiteral("terms")).toArray()) {
        const QString ja = v.toObject().value(QStringLiteral("ja")).toString().trimmed();
        const QString zh = v.toObject().value(QStringLiteral("zh")).toString().trimmed();
        if (!ja.isEmpty() && !zh.isEmpty())
            r.terms.append({ja, zh});
    }
    for (const QJsonValue& v : obj.value(QStringLiteral("asr")).toArray()) {
        const QString wrong = v.toObject().value(QStringLiteral("wrong")).toString().trimmed();
        const QString right = v.toObject().value(QStringLiteral("right")).toString().trimmed();
        if (!wrong.isEmpty() && !right.isEmpty() && wrong != right)
            r.asr.append({wrong, right});
    }
    for (const QJsonValue& v : obj.value(QStringLiteral("fixes")).toArray()) {
        const QJsonObject f = v.toObject();
        ReviewFix fix;
        fix.index = f.value(QStringLiteral("i")).toInt(-1);
        fix.ja = f.value(QStringLiteral("ja")).toString().trimmed();
        fix.zh = f.value(QStringLiteral("zh")).toString().trimmed();
        if (fix.index < firstIndex || fix.index >= firstIndex + lineCount || (fix.ja.isEmpty() && fix.zh.isEmpty()))
            continue;
        r.fixes.append(fix);
    }
    return r;
}

QJsonArray Translator::buildMessages(const QStringList& lines, const QStringList& before, const QStringList& after) const
{
    // system 保持纯静态以最大化云端 Prefix Prompt Caching 命中率；动态术语表按本批命中过滤后放进 user
    QString system = QString::fromUtf8(kTranslatePrompt);
    system += m_config.translateLyrics ? QStringLiteral("5. 英文歌词、英文口号也翻译成中文。\n")
                                       : QStringLiteral("5. 英文歌词、英文口号保留原文，不翻译。\n");
    system += QStringLiteral("日语的语气词、感叹词、应答（うん、あー、いいね、はい 等）一定要译成对应的中文（嗯、啊、不错、是），不要原样返回日文。\n");
    if (m_config.subtitleStyle)
        system += QStringLiteral("6. 每段译文尽量简短，一般不超过 16 个汉字。\n");
    system += QStringLiteral("只输出 JSON 对象，键为 \"t\"，值为与 lines 等长的中文译文字符串数组，例如 {\"t\": [\"你好\", \"再见\"]}。必须输出真实译文，禁止输出占位符。");

    const QList<int> groups = sentenceGroups(lines);
    bool hasMultiLineSentence = false;
    QJsonArray groupArr;
    for (int k = 0; k < groups.size(); ++k) {
        groupArr.append(groups[k]);
        if (k > 0 && groups[k] == groups[k - 1])
            hasMultiLineSentence = true;
    }
    QString haystack;
    for (const QString& s : lines)
        haystack += s + QLatin1Char('\n');
    for (const QString& s : before)
        haystack += s + QLatin1Char('\n');
    for (const QString& s : after)
        haystack += s + QLatin1Char('\n');

    QJsonObject payload;
    const QJsonArray matchedGlossary = compactGlossaryFor(glossary(), haystack);
    if (!matchedGlossary.isEmpty())
        payload.insert(QStringLiteral("glossary"), matchedGlossary);
    if (!before.isEmpty())
        payload.insert(QStringLiteral("before"), QJsonArray::fromStringList(before));
    payload.insert(QStringLiteral("lines"), QJsonArray::fromStringList(lines));
    if (hasMultiLineSentence)
        payload.insert(QStringLiteral("s"), groupArr);
    if (!after.isEmpty())
        payload.insert(QStringLiteral("after"), QJsonArray::fromStringList(after));
    return QJsonArray{
        QJsonObject{{QStringLiteral("role"), QStringLiteral("system")}, {QStringLiteral("content"), system}},
        QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                    {QStringLiteral("content"), QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact))}},
    };
}

namespace {

// 每个线程复用一个 QNetworkAccessManager：同一服务的 HTTPS 连接保持复用，不用每个请求重新握手。
// 线程结束时释放；程序退出时（QCoreApplication 已经没了）主线程的那个不再析构
QNetworkAccessManager* threadNam()
{
    struct Holder {
        QNetworkAccessManager* nam = nullptr;
        ~Holder()
        {
            if (QCoreApplication::instance())
                delete nam;
        }
    };
    thread_local Holder holder;
    if (!holder.nam)
        holder.nam = new QNetworkAccessManager;
    return holder.nam;
}

} // namespace

int Translator::parseRetryAfter(const QByteArray& header, const QByteArray& body)
{
    bool ok = false;
    const double seconds = header.trimmed().toDouble(&ok);
    if (ok && seconds >= 0)
        return int(seconds * 1000);
    // Gemini：{"@type": "...RetryInfo", "retryDelay": "12s"}（也可能是 "1.5s"）
    static const QRegularExpression delay(QStringLiteral("\"retryDelay\"\\s*:\\s*\"(\\d+(?:\\.\\d+)?)s\""));
    const auto m = delay.match(QString::fromUtf8(body));
    if (m.hasMatch())
        return int(m.captured(1).toDouble() * 1000);
    return -1;
}

void Translator::pauseFor(int ms)
{
    const qint64 until = QDateTime::currentMSecsSinceEpoch() + ms;
    qint64 cur = m_pauseUntil.load();
    while (cur < until && !m_pauseUntil.compare_exchange_weak(cur, until)) {
    }
}

bool Translator::waitUntilAllowed(const std::atomic_bool* cancel)
{
    bool waited = false;
    while (QDateTime::currentMSecsSinceEpoch() < m_pauseUntil.load()) {
        waited = true;
        if (cancel && cancel->load())
            return false;
        QThread::msleep(static_cast<unsigned long>(
            qBound(qint64(1), m_pauseUntil.load() - QDateTime::currentMSecsSinceEpoch(), qint64(100))));
    }
    // 解除全局限速暂停时加入随机抖动，避免多线程同时惊群再次触发 429
    if (waited && !(cancel && cancel->load()))
        QThread::msleep(QRandomGenerator::global()->bounded(30, 300));
    return !(cancel && cancel->load());
}

Translator::Result Translator::post(const QJsonArray& messages, double temperature, QString* content, QString* error,
                                    const std::atomic_bool* cancel, bool fresh)
{
    QJsonObject body{{QStringLiteral("model"), m_config.model},
                     {QStringLiteral("messages"), messages},
                     {QStringLiteral("temperature"), temperature},
                     {QStringLiteral("stream"), false},
                     {QStringLiteral("response_format"), QJsonObject{{QStringLiteral("type"), QStringLiteral("json_object")}}}};
    // 缓存键不含 reasoning_effort：推理强度只影响速度，同样的内容不必因为它重新翻译
    const QByteArray cacheKey = QJsonDocument(body).toJson(QJsonDocument::Compact);
    const bool withReasoning = !m_config.reasoningEffort.isEmpty() && !m_noReasoning.load();
    if (withReasoning)
        body.insert(QStringLiteral("reasoning_effort"), m_config.reasoningEffort);
    const QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);

    // 缓存：同样的请求（同一服务、模型、提示词版本和内容）直接用上次的回复
    // 本地 GGUF 端口每次启动随机变化，用模型文件名作为稳定服务标识以复用缓存
    QString cacheFile;
    if (!m_config.cacheDir.isEmpty()) {
        QCryptographicHash h(QCryptographicHash::Sha1);
        h.addData(kPromptVersion);
        const QString serviceKey = m_config.localLlmModelPath.isEmpty()
                                       ? m_config.baseUrl
                                       : QStringLiteral("local:") + QFileInfo(m_config.localLlmModelPath).fileName();
        h.addData(serviceKey.toUtf8());
        h.addData(cacheKey);
        cacheFile = m_config.cacheDir + QLatin1Char('/') + QString::fromLatin1(h.result().toHex()) + QStringLiteral(".txt");
        QFile f(cacheFile);
        if (!fresh && f.open(QIODevice::ReadOnly)) {
            *content = QString::fromUtf8(f.readAll());
            if (!content->isEmpty()) {
                ++m_cacheHits;
                return Result::Ok;
            }
        }
    }

    if (!waitUntilAllowed(cancel))
        return Result::Canceled;

    QNetworkRequest req(QUrl(m_config.baseUrl + QStringLiteral("/chat/completions")));
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    if (!m_config.apiKey.isEmpty())
        req.setRawHeader("Authorization", "Bearer " + m_config.apiKey.toUtf8());
    req.setTransferTimeout(m_config.timeoutMs);
    std::unique_ptr<QNetworkReply> reply(threadNam()->post(req, payload));
    ++m_requests;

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
        return Result::Canceled;

    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray data = reply->readAll();
    const QNetworkReply::NetworkError netErr = reply->error();
    const QString netErrStr = reply->errorString();
    const QByteArray retryAfterHdr = reply->rawHeader("Retry-After");
    reply.reset();

    if (netErr != QNetworkReply::NoError || status >= 400) {
        // OpenAI 风格是 {"error":{...}}；Gemini 的兼容接口有时返回 [{"error":{...}}]
        const QJsonDocument errDoc = QJsonDocument::fromJson(data);
        const QJsonObject errObj = errDoc.isArray() ? errDoc.array().at(0).toObject() : errDoc.object();
        QString detail = errObj.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString();
        if (detail.isEmpty())
            detail = QString::fromUtf8(data.left(300)).trimmed();
        *error = status > 0 ? QStringLiteral("HTTP %1 %2").arg(status).arg(detail)
                            : QStringLiteral("%1 (%2)").arg(netErrStr, m_config.baseUrl);
        // 服务不认识 reasoning_effort（或这个模型不支持这个取值）：去掉它马上重发，之后都不再带
        if (status == 400 && withReasoning && data.toLower().contains("reasoning")) {
            m_noReasoning = true;
            return post(messages, temperature, content, error, cancel, fresh);
        }
        if (status == 429) {
            ++m_rateLimited;
            const int wait = parseRetryAfter(retryAfterHdr, data);
            if (wait >= 0)
                pauseFor(qMin(wait, m_config.maxRetryWaitMs));
            return Result::RateLimited;
        }
        if (status == 401 || status == 402 || status == 403 || status == 404)
            return Result::Fatal; // key 无效、没余额、模型名或地址写错：重试没有意义
        if (status == 400 && (data.contains("API_KEY_INVALID") || data.contains("valid API key")
                              || data.contains("API key not valid")))
            return Result::Fatal; // Gemini 的 key 无效返回 400
        if (status == 0 && (netErr == QNetworkReply::ConnectionRefusedError
                            || netErr == QNetworkReply::HostNotFoundError))
            return Result::Fatal;
        return Result::Retryable; // 5xx、超时
    }
    const QJsonObject obj = QJsonDocument::fromJson(data).object();
    const QJsonObject usage = obj.value(QStringLiteral("usage")).toObject();
    m_promptTokens += usage.value(QStringLiteral("prompt_tokens")).toInteger();
    m_completionTokens += usage.value(QStringLiteral("completion_tokens")).toInteger();
    // 统计服务端前缀缓存命中 token（OpenAI/Gemini 用 prompt_tokens_details.cached_tokens，DeepSeek 用 prompt_cache_hit_tokens）
    const qint64 cached = usage.value(QStringLiteral("prompt_tokens_details")).toObject().value(QStringLiteral("cached_tokens")).toInteger()
                          + usage.value(QStringLiteral("prompt_cache_hit_tokens")).toInteger();
    m_cachedTokens += cached;
    *content = obj.value(QStringLiteral("choices")).toArray().at(0).toObject().value(QStringLiteral("message"))
                   .toObject().value(QStringLiteral("content")).toString();
    if (content->isEmpty()) {
        *error = QObject::tr("翻译服务返回了空内容");
        return Result::Retryable;
    }
    if (!cacheFile.isEmpty() && QDir().mkpath(m_config.cacheDir)) {
        QSaveFile f(cacheFile);
        if (f.open(QIODevice::WriteOnly)) {
            f.write(content->toUtf8());
            f.commit();
        }
    }
    return Result::Ok;
}

Translator::Result Translator::send(const QJsonArray& messages, double temperature, QString* content, QString* error,
                                    const std::atomic_bool* cancel, bool fresh)
{
    int failures = 0, limited = 0;
    while (true) {
        const Result r = post(messages, temperature, content, error, cancel, fresh);
        if (r == Result::Retryable) {
            if (++failures > m_config.maxRetries)
                return r;
            const int wait = qMin(m_config.baseRetryWaitMs << (failures - 1), m_config.maxRetryWaitMs); // 1s、2s、4s
            for (int t = 0; t < wait; t += 100) {
                if (cancel && cancel->load())
                    return Result::Canceled;
                QThread::msleep(qMin(100, wait - t));
            }
        } else if (r == Result::RateLimited) {
            if (++limited > m_config.maxRateLimitRetries)
                return r;
            // 服务端没给等待时间时自己退避；给了的话 post 已经让所有线程一起暂停
            if (QDateTime::currentMSecsSinceEpoch() >= m_pauseUntil.load())
                pauseFor(qMin(m_config.baseRetryWaitMs << qMin(limited - 1, 6), m_config.maxRetryWaitMs));
        } else {
            return r;
        }
    }
}

QList<QPair<QString, QString>> Translator::glossary() const
{
    QMutexLocker lock(&m_termsMutex);
    return m_config.glossary + m_terms;
}

QList<QPair<QString, QString>> Translator::terms() const
{
    QMutexLocker lock(&m_termsMutex);
    return m_terms;
}

void Translator::addTerms(const QList<QPair<QString, QString>>& terms)
{
    QMutexLocker lock(&m_termsMutex);
    for (const auto& t : terms) {
        const auto same = [&](const QPair<QString, QString>& k) { return k.first == t.first; };
        if (std::none_of(m_config.glossary.cbegin(), m_config.glossary.cend(), same)
            && std::none_of(m_terms.cbegin(), m_terms.cend(), same))
            m_terms.append(t);
    }
}

QString Translator::complete(const QJsonArray& messages, double temperature, QString* error, const std::atomic_bool* cancel,
                             bool* fatal)
{
    QString content;
    const Result r = send(messages, temperature, &content, error, cancel);
    if (fatal)
        *fatal = r == Result::Fatal;
    return r == Result::Ok ? content : QString();
}

QList<int> Translator::applyAsrFixes(QList<Segment>* segments, const QList<QPair<QString, QString>>& fixes)
{
    // 片假名、拉丁字母各算一类：匹配处前后紧挨着同一类的字，说明它只是更长的词的一部分（スタ 在 スタンリー 里）
    const auto script = [](QChar c) {
        if (c.unicode() >= 0x30A0 && c.unicode() <= 0x30FF)
            return 1;
        if (c.isLetter() && c.unicode() < 0x250)
            return 2;
        return 0;
    };
    const auto wholeMatches = [&](const QString& text, const QString& wrong) {
        QList<int> at;
        for (int i = text.indexOf(wrong); i >= 0; i = text.indexOf(wrong, i + wrong.size())) {
            const int end = i + int(wrong.size());
            const bool joinedBefore = i > 0 && script(text[i - 1]) != 0 && script(text[i - 1]) == script(wrong.front());
            const bool joinedAfter = end < text.size() && script(text[end]) != 0 && script(text[end]) == script(wrong.back());
            if (!joinedBefore && !joinedAfter)
                at.append(i);
        }
        return at;
    };

    QList<int> changed;
    for (const auto& [wrong, right] : fixes) {
        const bool allHiragana = std::all_of(wrong.cbegin(), wrong.cend(),
                                             [](QChar c) { return c.unicode() >= 0x3040 && c.unicode() <= 0x309F; });
        if (wrong.size() < 3 || allHiragana || wrong == right)
            continue;
        // 只统一改反复出现的错误；只出现在一行的交给逐行校对，整片替换容易误伤
        QList<QList<int>> hits(segments->size());
        int lines = 0;
        for (int i = 0; i < segments->size(); ++i) {
            hits[i] = wholeMatches((*segments)[i].ja, wrong);
            lines += hits[i].isEmpty() ? 0 : 1;
        }
        if (lines < 2)
            continue;
        for (int i = 0; i < segments->size(); ++i) {
            if (hits[i].isEmpty())
                continue;
            Segment& s = (*segments)[i];
            if (s.jaOriginal.isEmpty())
                s.jaOriginal = s.ja;
            for (auto it = hits[i].crbegin(); it != hits[i].crend(); ++it)
                s.ja.replace(*it, wrong.size(), right);
            if (!changed.contains(i))
                changed.append(i);
        }
    }
    return changed;
}

QList<QPair<QString, QString>> Translator::extractTerms(const QList<Segment>& lines, const std::atomic_bool* cancel,
                                                        QString* error, QList<QPair<QString, QString>>* asr,
                                                        QString* summary, bool* fatalOut)
{
    if (m_config.localDictMode)
        return {};
    QList<QPair<QString, QString>> found;
    // 先过滤短的纯平假名应答句，减少无效输入 token
    QStringList filtered;
    filtered.reserve(lines.size());
    for (const Segment& s : lines) {
        if (isTrivialTermLine(s.ja))
            continue;
        filtered << (s.zh.isEmpty() ? s.ja : s.ja + QStringLiteral(" ｜ ") + s.zh);
    }
    for (int first = 0; first < filtered.size(); first += kTermsChunk) {
        if (cancel && cancel->load())
            break;
        const QStringList text = filtered.mid(first, kTermsChunk);
        QJsonObject payload;
        const auto curGlossary = glossary();
        if (!curGlossary.isEmpty()) {
            QJsonArray known;
            for (const auto& [ja, zh] : curGlossary)
                known.append(QJsonArray{ja, zh});
            payload.insert(QStringLiteral("glossary"), known);
        }
        payload.insert(QStringLiteral("lines"), QJsonArray::fromStringList(text));
        const QJsonArray messages{
            QJsonObject{{QStringLiteral("role"), QStringLiteral("system")}, {QStringLiteral("content"), QString::fromUtf8(kTermsPrompt)}},
            QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                        {QStringLiteral("content"), QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact))}},
        };
        QString err;
        bool fatal = false;
        const QString content = complete(messages, 0.2, &err, cancel, &fatal);
        if (content.isEmpty()) {
            if (error)
                *error = err;
            if (fatal) {
                if (fatalOut)
                    *fatalOut = true;
                break;
            }
            continue;
        }
        const ParsedReview parsed = parseReview(content, 0, 0);
        if (summary && summary->isEmpty() && !parsed.summary.isEmpty())
            *summary = parsed.summary;
        addTerms(parsed.terms);
        found += parsed.terms;
        if (asr)
            *asr += parsed.asr;
    }
    return found;
}

Translator::Result Translator::translateBatch(const QStringList& lines, const QStringList& before,
                                              const QStringList& after, QStringList* out, QString* error,
                                              const std::atomic_bool* cancel)
{
    const QJsonArray messages = buildMessages(lines, before, after);
    // 条数对不上多半是偶然的：先整批重来一次（不读缓存），还不行再交给调用方拆开
    for (int attempt = 0; attempt < 2; ++attempt) {
        QString content;
        const Result r = send(messages, 0.3, &content, error, cancel, attempt > 0);
        if (r != Result::Ok)
            return r;
        *out = parseReply(content, int(lines.size()));
        if (!out->isEmpty())
            return Result::Ok;
        *error = QObject::tr("译文条数与原文不一致");
    }
    return Result::ParseError;
}

QString Translator::finish(const QString& zh) const
{
    return m_config.subtitleStyle ? applySubtitleStyle(zh) : zh.trimmed();
}

void Translator::solveRange(const QStringList& all, int offset, int lo, int hi, BatchOutcome* o, Result* stop,
                            const std::atomic_bool* cancel)
{
    if (*stop != Result::Ok || lo >= hi)
        return;
    const int ctx = m_config.contextLines;
    const int a = offset + lo, b = offset + hi;
    const int from = qMax(0, a - ctx);
    const QStringList lines = all.mid(a, hi - lo);
    QStringList zh;
    QString err;
    const Result r = translateBatch(lines, all.mid(from, a - from), all.mid(b, ctx), &zh, &err, cancel);
    if (r == Result::Fatal || r == Result::Canceled || r == Result::RateLimited || r == Result::Retryable) {
        // 鉴权/限速/5xx超时不再拆分：拆开只会把请求和 token 成倍放大。这几行留空，之后可一键补译
        *stop = r;
        o->error = err;
        return;
    }
    if (r == Result::Ok) {
        QList<int> bad;
        for (int k = 0; k < lines.size(); ++k) {
            Segment probe;
            probe.ja = lines[k];
            probe.zh = finish(zh[k]);
            if (needsTranslation(probe)) { // 空译文，或者模型原样返回了日文
                o->zh[lo + k].clear();
                bad << lo + k;
            } else {
                o->zh[lo + k] = probe.zh;
            }
        }
        if (bad.isEmpty())
            return;
        if (hi - lo == 1) {
            o->error = tr("模型对“%1”返回了空译文").arg(lines.first());
            return;
        }
        if (bad.size() < hi - lo) { // 只重译没翻出来的几段（连续的合成一批）
            for (int i = 0; i < bad.size();) {
                int j = i + 1;
                while (j < bad.size() && bad[j] == bad[j - 1] + 1)
                    ++j;
                solveRange(all, offset, bad[i], bad[j - 1] + 1, o, stop, cancel);
                i = j;
            }
            return;
        }
        err = tr("模型没有翻译这一批");
    }
    if (hi - lo == 1) {
        o->error = err;
        return;
    }
    // 对半拆开重试；尽量在句末切，同一句话留在同一半里
    int mid = (lo + hi) / 2;
    for (int d = 0; d <= (hi - lo) / 4; ++d) {
        if (mid - d > lo && endsSentence(all[offset + mid - d - 1])) {
            mid -= d;
            break;
        }
        if (mid + d < hi && endsSentence(all[offset + mid + d - 1])) {
            mid += d;
            break;
        }
    }
    solveRange(all, offset, lo, mid, o, stop, cancel);
    solveRange(all, offset, mid, hi, o, stop, cancel);
}

Translator::BatchOutcome Translator::translateLines(const QStringList& lines, const QStringList& before,
                                                   const QStringList& after, const std::atomic_bool* cancel)
{
    BatchOutcome o;
    o.zh = QStringList(lines.size(), QString());
    if (m_config.localDictMode) {
        QString err;
        if (!prepare(&err, cancel)) {
            o.fatal = true;
            o.error = err;
            return o;
        }
        const auto gloss = glossary();
        for (int k = 0; k < lines.size(); ++k) {
            if (cancel && cancel->load()) {
                o.canceled = true;
                return o;
            }
            o.zh[k] = finish(Dictionary::instance().translateSentence(lines[k], gloss));
        }
        return o;
    }
    Result stop = Result::Ok;
    solveRange(before + lines + after, int(before.size()), 0, int(lines.size()), &o, &stop, cancel);
    o.fatal = stop == Result::Fatal;
    o.canceled = stop == Result::Canceled;
    if (stop == Result::RateLimited)
        o.error = tr("翻译服务限速（请求太频繁），有 %1 行没有翻译：可以稍后补译，或在设置里调低同时请求数")
                      .arg(std::count(o.zh.cbegin(), o.zh.cend(), QString()));
    return o;
}

ReviewOutcome Translator::review(QList<Segment>* segments, const std::atomic_bool* cancel, bool skipExtractTerms)
{
    ReviewOutcome out;
    if (m_config.localDictMode)
        return out;
    QSet<int> jaChanged;
    if (!skipExtractTerms) {
        // 第一步：整片统一专有名词、收集高频识别错字并顺带生成摘要
        const QList<QPair<QString, QString>> before = terms();
        bool extractFatal = false;
        extractTerms(*segments, cancel, &out.error, &out.asr, &out.summary, &extractFatal);
        for (const auto& t : terms()) {
            if (!before.contains(t))
                out.terms.append(t);
        }
        if (extractFatal || (cancel && cancel->load()))
            return out;
        // 同一个识别错误整片统一改掉（逐行校对只会改它发现的那几行），改完再逐行校对
        for (int i : applyAsrFixes(segments, out.asr))
            jaChanged.insert(i);
    }

    // 第二步：各段并行校对，只输出 fixes（去掉无用的 summary/terms，省输出 token）
    const QList<QPair<QString, QString>> allGlossary = glossary();
    const int chunks = int((segments->size() + kReviewChunk - 1) / kReviewChunk);
    QList<ParsedReview> results(chunks);
    std::atomic_bool stopped{false};
    QMutex mutex;
    auto runChunk = [&](int c) {
        if (stopped || (cancel && cancel->load()))
            return;
        const int first = c * kReviewChunk;
        const int count = qMin(kReviewChunk, int(segments->size()) - first);
        QJsonArray items;
        QString haystack;
        for (int i = first; i < first + count; ++i) {
            const Segment& s = (*segments)[i];
            items.append(QStringLiteral("%1\t%2\t%3").arg(i).arg(s.ja, s.zh));
            haystack += s.ja + QLatin1Char('\n');
        }
        QJsonObject payload;
        const QJsonArray matchedGlossary = compactGlossaryFor(allGlossary, haystack);
        if (!matchedGlossary.isEmpty())
            payload.insert(QStringLiteral("glossary"), matchedGlossary);
        payload.insert(QStringLiteral("lines"), items);
        const QJsonArray messages{
            QJsonObject{{QStringLiteral("role"), QStringLiteral("system")}, {QStringLiteral("content"), QString::fromUtf8(kReviewPrompt)}},
            QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                        {QStringLiteral("content"), QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact))}},
        };
        QString err;
        bool fatal = false;
        const QString content = complete(messages, 0.2, &err, cancel, &fatal);
        const ParsedReview parsed = content.isEmpty() ? ParsedReview{} : parseReview(content, first, count);
        QMutexLocker lock(&mutex);
        if (fatal)
            stopped = true;
        if (!parsed.ok)
            out.error = content.isEmpty() ? err : tr("校对结果无法解析");
        results[c] = parsed;
    };
    QThreadPool pool;
    pool.setMaxThreadCount(qMax(1, m_config.parallel));
    for (int c = 0; c < chunks; ++c)
        pool.start([&runChunk, c] { runChunk(c); });
    pool.waitForDone();

    if (cancel && cancel->load())
        return out;

    for (const ParsedReview& parsed : results) {
        if (out.summary.isEmpty())
            out.summary = parsed.summary;
        for (const ReviewFix& f : parsed.fixes) {
            Segment& s = (*segments)[f.index];
            if (!f.ja.isEmpty() && f.ja != s.ja) {
                if (s.jaOriginal.isEmpty())
                    s.jaOriginal = s.ja;
                s.ja = f.ja;
                jaChanged.insert(f.index);
            }
            const QString zh = finish(f.zh);
            if (!zh.isEmpty() && zh != s.zh) {
                if (s.zhOriginal.isEmpty())
                    s.zhOriginal = s.zh;
                s.zh = zh;
                ++out.zhFixed;
            }
        }
    }
    out.jaFixed = int(jaChanged.size());
    return out;
}

TranslateOutcome Translator::translate(QList<Segment>* segments, const std::function<void(double)>& progress,
                                       const std::atomic_bool* cancel)
{
    TranslateOutcome outcome;
    QString prepErr;
    if (!prepare(&prepErr, cancel)) {
        outcome.fatal = classifyError(prepErr);
        outcome.lastError = prepErr;
        return outcome;
    }
    QList<int> todo;
    for (int i = 0; i < segments->size(); ++i) {
        if (needsTranslation((*segments)[i]))
            todo << i;
    }
    if (todo.isEmpty()) {
        if (progress)
            progress(1.0);
        return outcome;
    }

    auto context = [&](int from, int to) { // [from, to) 的原文
        QStringList out;
        for (int i = qMax(0, from); i < qMin(int(segments->size()), to); ++i)
            out << (*segments)[i].ja;
        return out;
    };

    // 按连续索引分段切批：分散的漏译行不拼进同一批，避免误合并句号和错配前后文
    QList<QList<int>> batches;
    for (int i = 0; i < todo.size();) {
        QList<int> batch{todo[i]};
        ++i;
        while (i < todo.size() && batch.size() < m_config.batchSize && todo[i] == batch.last() + 1) {
            batch << todo[i];
            ++i;
        }
        batches << batch;
    }
    QList<QStringList> results(batches.size());
    std::atomic_bool stopped{false}; // 出现致命错误后不再发新请求
    std::atomic_int done{0};
    QMutex mutex;

    auto runBatch = [&](int bi) {
        if (stopped || (cancel && cancel->load()))
            return;
        const QList<int>& batch = batches[bi];
        QStringList lines;
        for (int i : batch)
            lines << (*segments)[i].ja;
        const BatchOutcome b = translateLines(lines, context(batch.first() - m_config.contextLines, batch.first()),
                                              context(batch.last() + 1, batch.last() + 1 + m_config.contextLines), cancel);
        QMutexLocker lock(&mutex);
        results[bi] = b.zh;
        if (b.fatal && !outcome.fatal.isError()) {
            stopped = true;
            outcome.fatal = classifyError(b.error);
        }
        if (!b.error.isEmpty())
            outcome.lastError = b.error;
        done += int(batch.size());
        if (progress)
            progress(double(done) / todo.size());
    };

    QThreadPool pool;
    pool.setMaxThreadCount(qMax(1, m_config.parallel));
    for (int bi = 0; bi < batches.size(); ++bi)
        pool.start([&runBatch, bi] { runBatch(bi); });
    pool.waitForDone();

    for (int bi = 0; bi < batches.size(); ++bi) {
        for (int k = 0; k < results[bi].size() && k < batches[bi].size(); ++k)
            (*segments)[batches[bi][k]].zh = results[bi][k];
    }

    for (int i : todo) {
        if (needsTranslation((*segments)[i]))
            ++outcome.failed;
    }
    return outcome;
}
