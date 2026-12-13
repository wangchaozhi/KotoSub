#include "check.h"
#include "core/translator.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <functional>

namespace {

struct MockReply {
    int status = 200;
    QByteArray body;
    QByteArray extraHeaders;
};

// 本地假接口：收完整 HTTP POST 请求并交给 handler 返回响应（在 Translator::post 的事件循环里驱动）
class MockServer : public QTcpServer {
public:
    std::function<MockReply(const QJsonObject&)> handler;
    int count = 0;

    MockServer()
    {
        listen(QHostAddress::LocalHost, 0);
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* sock = nextPendingConnection()) {
                auto buf = std::make_shared<QByteArray>();
                connect(sock, &QTcpSocket::readyRead, this, [this, sock, buf] {
                    buf->append(sock->readAll());
                    const int sep = buf->indexOf("\r\n\r\n");
                    if (sep < 0)
                        return;
                    int contentLen = 0;
                    for (const QByteArray& line : buf->left(sep).split('\n')) {
                        if (line.toLower().startsWith("content-length:"))
                            contentLen = line.mid(15).trimmed().toInt();
                    }
                    if (buf->size() < sep + 4 + contentLen)
                        return;
                    const QJsonObject req = QJsonDocument::fromJson(buf->mid(sep + 4, contentLen)).object();
                    buf->clear();
                    ++count;
                    const MockReply r = handler(req);
                    QByteArray resp = "HTTP/1.1 " + QByteArray::number(r.status) + " OK\r\n"
                                      "Content-Type: application/json\r\n"
                                      "Content-Length: " + QByteArray::number(r.body.size()) + "\r\n"
                                      "Connection: close\r\n"
                                      + r.extraHeaders + "\r\n" + r.body;
                    sock->write(resp);
                    sock->disconnectFromHost();
                });
                connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            }
        });
    }

    QString baseUrl() const { return QStringLiteral("http://127.0.0.1:%1/v1").arg(serverPort()); }
};

QByteArray chatReply(const QString& content)
{
    const QJsonObject obj{{QStringLiteral("choices"),
                           QJsonArray{QJsonObject{{QStringLiteral("message"), QJsonObject{{QStringLiteral("content"), content}}}}}},
                          {QStringLiteral("usage"), QJsonObject{{QStringLiteral("prompt_tokens"), 10}, {QStringLiteral("completion_tokens"), 5}}}};
    return QJsonDocument(obj).toJson(QJsonDocument::Compact);
}

int requestLineCount(const QJsonObject& req)
{
    const QString user = req.value(QStringLiteral("messages")).toArray().at(1).toObject().value(QStringLiteral("content")).toString();
    return int(QJsonDocument::fromJson(user.toUtf8()).object().value(QStringLiteral("lines")).toArray().size());
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    expectEq("plain object", Translator::parseReply(QStringLiteral("{\"t\":[\"你好\",\"再见\"]}"), 2).join(QLatin1Char('|')),
             QStringLiteral("你好|再见"));
    expectEq("fenced", Translator::parseReply(QStringLiteral("```json\n{\"t\": [\"一\"]}\n```"), 1).join(QLatin1Char('|')),
             QStringLiteral("一"));
    expectEq("bare array with chatter",
             Translator::parseReply(QStringLiteral("好的：[\"甲\", \"乙\"] 以上"), 2).join(QLatin1Char('|')),
             QStringLiteral("甲|乙"));
    expectEq("alt key", Translator::parseReply(QStringLiteral("{\"translations\":[\"a\"]}"), 1).join(QLatin1Char('|')),
             QStringLiteral("a"));
    check("count mismatch rejected", Translator::parseReply(QStringLiteral("{\"t\":[\"a\"]}"), 2).isEmpty());
    check("non-string rejected", Translator::parseReply(QStringLiteral("{\"t\":[1, 2]}"), 2).isEmpty());
    check("garbage rejected", Translator::parseReply(QStringLiteral("抱歉，我无法翻译"), 1).isEmpty());
    check("placeholder rejected", Translator::parseReply(QStringLiteral("{\"t\":[\"第1条译文\",\"第2条译文\"]}"), 2).isEmpty());

    TranslatorConfig cfg;
    cfg.glossary = {{QStringLiteral("XG"), QStringLiteral("XG")}, {QStringLiteral("ジュリン"), QStringLiteral("JURIN")}};
    Translator tr(cfg);
    const QJsonArray msgs = tr.buildMessages({QStringLiteral("こんにちは ジュリン")}, {QStringLiteral("前")}, {});
    const QString system = msgs.at(0).toObject().value(QStringLiteral("content")).toString();
    check("prompt asks for simplified chinese", system.contains(QStringLiteral("简体中文")));
    check("system prompt stays static without glossary", !system.contains(QStringLiteral("JURIN")));
    const QJsonObject user = QJsonDocument::fromJson(msgs.at(1).toObject().value(QStringLiteral("content")).toString().toUtf8()).object();
    expectEq("user payload lines", user.value(QStringLiteral("lines")).toArray().at(0).toString(),
             QStringLiteral("こんにちは ジュリン"));
    expectEq("user payload context", user.value(QStringLiteral("before")).toArray().at(0).toString(), QStringLiteral("前"));
    check("empty after omitted", !user.contains(QStringLiteral("after")));
    expectEq("matched glossary only", int(user.value(QStringLiteral("glossary")).toArray().size()), 1);
    expectEq("matched glossary value", user.value(QStringLiteral("glossary")).toArray().at(0).toArray().at(1).toString(),
             QStringLiteral("JURIN"));

    // 同一句话的几行编同一个句号
    const QList<int> groups = Translator::sentenceGroups({QStringLiteral("なぜ世界から"), QStringLiteral("注目を"), QStringLiteral("浴びているのか?"),
                                                          QStringLiteral("それは"), QStringLiteral("パフォーマンス力!")});
    expectEq("sentence groups", QStringLiteral("%1%2%3%4%5").arg(groups[0]).arg(groups[1]).arg(groups[2]).arg(groups[3]).arg(groups[4]),
             QStringLiteral("00011"));
    const QJsonObject grouped = QJsonDocument::fromJson(
        tr.buildMessages({QStringLiteral("なぜ"), QStringLiteral("世界から?"), QStringLiteral("XG")}, {}, {}).at(1).toObject()
            .value(QStringLiteral("content")).toString().toUtf8()).object();
    expectEq("payload sentence id", grouped.value(QStringLiteral("s")).toArray().at(2).toInt(), 1);

    // 字幕风格
    expectEq("style trailing period", Translator::applySubtitleStyle(QStringLiteral("全体成员都是日本人。")), QStringLiteral("全体成员都是日本人"));
    expectEq("style inner comma", Translator::applySubtitleStyle(QStringLiteral("12月，作为唯一的日本艺人，")), QStringLiteral("12月 作为唯一的日本艺人"));
    expectEq("style keeps question", Translator::applySubtitleStyle(QStringLiteral("为什么呢？")), QStringLiteral("为什么呢？"));
    expectEq("style keeps ellipsis", Translator::applySubtitleStyle(QStringLiteral("如今……")), QStringLiteral("如今……"));

    // 歌词选项写进提示词
    TranslatorConfig lyricsCfg;
    lyricsCfg.translateLyrics = true;
    check("prompt keeps lyrics by default", system.contains(QStringLiteral("保留原文")));
    check("prompt translates lyrics when asked",
          Translator(lyricsCfg).buildMessages({QStringLiteral("a")}, {}, {}).at(0).toObject().value(QStringLiteral("content")).toString()
              .contains(QStringLiteral("也翻译成中文")));

    // 校对回复解析：越界、空修改被丢弃
    const auto review = Translator::parseReview(QStringLiteral(
        "```json\n{\"summary\":\"XG 采访\",\"terms\":[{\"ja\":\"チサ\",\"zh\":\"CHISA\"},{\"ja\":\"\",\"zh\":\"x\"}],"
        "\"fixes\":[{\"i\":11,\"ja\":\"VOGUE\"},{\"i\":12,\"zh\":\"巡演\"},{\"i\":99,\"zh\":\"越界\"},{\"i\":13}]}\n```"), 10, 5);
    check("review parsed", review.ok);
    expectEq("review summary", review.summary, QStringLiteral("XG 采访"));
    expectEq("review terms", int(review.terms.size()), 1);
    expectEq("review fixes", int(review.fixes.size()), 2);
    expectEq("review fix ja", review.fixes.value(0).ja, QStringLiteral("VOGUE"));
    check("review garbage", !Translator::parseReview(QStringLiteral("无法校对"), 0, 5).ok);

    // 识别错误整片统一替换；太短、全是平假名的不换（多半是普通词）
    const auto terms = Translator::parseReview(QStringLiteral(
        "{\"terms\":[],\"asr\":[{\"wrong\":\"dna\",\"right\":\"DeNA\"},{\"wrong\":\"から\",\"right\":\"空\"},"
        "{\"wrong\":\"x\",\"right\":\"X\"},{\"wrong\":\"同じ\",\"right\":\"同じ\"}]}"), 0, 0);
    expectEq("asr parsed", int(terms.asr.size()), 3);
    QList<Segment> segs(3);
    segs[0].ja = QStringLiteral("阪神対dna");
    segs[1].ja = QStringLiteral("dnaが勝ったから");
    segs[2].ja = QStringLiteral("x軸");
    const QList<int> changed = Translator::applyAsrFixes(&segs, terms.asr);
    expectEq("asr changed lines", int(changed.size()), 2);
    expectEq("asr replaced", segs[1].ja, QStringLiteral("DeNAが勝ったから"));
    expectEq("asr keeps original", segs[0].jaOriginal, QStringLiteral("阪神対dna"));
    expectEq("asr skips short", segs[2].ja, QStringLiteral("x軸"));

    // 只出现在一行的不换；是更长的词的一部分时那一处不换
    QList<Segment> more(4);
    more[0].ja = QStringLiteral("ベースが打った");
    more[1].ja = QStringLiteral("ベースは3位");
    more[2].ja = QStringLiteral("ベースボールの話");
    more[3].ja = QStringLiteral("ライチャンと言うかな");
    Translator::applyAsrFixes(&more, {{QStringLiteral("ベース"), QStringLiteral("ベイスターズ")},
                                      {QStringLiteral("ライチャン"), QStringLiteral("広島")}});
    expectEq("asr whole word", more[1].ja, QStringLiteral("ベイスターズは3位"));
    expectEq("asr not inside longer word", more[2].ja, QStringLiteral("ベースボールの話"));
    expectEq("asr skips one-off", more[3].ja, QStringLiteral("ライチャンと言うかな"));

    // Retry-After 与 Gemini retryDelay 解析
    expectEq("retry-after header seconds", Translator::parseRetryAfter("3", {}), 3000);
    expectEq("retry-after gemini retryDelay",
             Translator::parseRetryAfter({}, R"([{"error":{"details":[{"retryDelay":"1.5s"}]}}])"), 1500);
    expectEq("retry-after missing", Translator::parseRetryAfter({}, "{}"), -1);

    // 1. 条数对不上时先整批重试一次，仍不行则对半拆开（4 行 -> 重试 1 次 + 拆成 2 + 2 = 共 4 次请求，不拆到单行）
    {
        MockServer srv;
        srv.handler = [](const QJsonObject& req) -> MockReply {
            const int n = requestLineCount(req);
            if (n > 2)
                return {200, chatReply(QStringLiteral("{\"t\":[\"少了一条\"]}")), {}};
            QJsonArray arr;
            for (int i = 0; i < n; ++i)
                arr.append(QStringLiteral("译%1").arg(i));
            return {200, chatReply(QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("t"), arr}}).toJson(QJsonDocument::Compact))), {}};
        };
        TranslatorConfig c;
        c.baseUrl = srv.baseUrl();
        c.model = QStringLiteral("test");
        c.baseRetryWaitMs = 5;
        Translator t(c);
        const auto out = t.translateLines({QStringLiteral("一。"), QStringLiteral("二。"), QStringLiteral("三。"), QStringLiteral("四。")},
                                          {}, {}, nullptr);
        expectEq("binary split count", int(out.zh.size()), 4);
        expectEq("binary split translated", out.zh.join(QLatin1Char('|')), QStringLiteral("译0|译1|译0|译1"));
        expectEq("binary split requests", srv.count, 4);
    }

    // 2. 429 限速：按上限重试后停止，不拆成单行制造更多请求
    {
        MockServer srv;
        srv.handler = [](const QJsonObject&) -> MockReply {
            return {429, R"([{"error":{"message":"quota exceeded","details":[{"retryDelay":"0.01s"}]}}])", "Retry-After: 0\r\n"};
        };
        TranslatorConfig c;
        c.baseUrl = srv.baseUrl();
        c.model = QStringLiteral("test");
        c.maxRateLimitRetries = 2;
        c.baseRetryWaitMs = 5;
        Translator t(c);
        const auto out = t.translateLines({QStringLiteral("一。"), QStringLiteral("二。"), QStringLiteral("三。"), QStringLiteral("四。")},
                                          {}, {}, nullptr);
        expectEq("429 no split requests", srv.count, 3); // 首次 + 2 次重试
        expectEq("429 rateLimited counter", t.usage().rateLimited, 3);
        check("429 not fatal", !out.fatal);
        check("429 error mentions rate limit", out.error.contains(QStringLiteral("限速")));
    }

    // 3. reasoning_effort 不被服务支持时自动去掉并重发，之后不再带
    {
        MockServer srv;
        int sawReasoning = 0;
        srv.handler = [&](const QJsonObject& req) -> MockReply {
            if (req.contains(QStringLiteral("reasoning_effort"))) {
                ++sawReasoning;
                return {400, R"({"error":{"message":"Unknown parameter: reasoning_effort"}})", {}};
            }
            return {200, chatReply(QStringLiteral("{\"t\":[\"你好\"]}")), {}};
        };
        TranslatorConfig c;
        c.baseUrl = srv.baseUrl();
        c.model = QStringLiteral("test");
        c.reasoningEffort = QStringLiteral("low");
        Translator t(c);
        const auto a = t.translateLines({QStringLiteral("こんにちは")}, {}, {}, nullptr);
        const auto b = t.translateLines({QStringLiteral("さようなら")}, {}, {}, nullptr);
        expectEq("reasoning fallback first", a.zh.value(0), QStringLiteral("你好"));
        expectEq("reasoning fallback second", b.zh.value(0), QStringLiteral("你好"));
        expectEq("reasoning sent only once", sawReasoning, 1);
        expectEq("reasoning total requests", srv.count, 3);
    }

    // 4. Gemini 数组格式 400 API key 无效直接判定 Fatal，不重试
    {
        MockServer srv;
        srv.handler = [](const QJsonObject&) -> MockReply {
            return {400, R"([{"error":{"code":400,"message":"Please pass a valid API key","status":"INVALID_ARGUMENT"}}])", {}};
        };
        TranslatorConfig c;
        c.baseUrl = srv.baseUrl();
        c.model = QStringLiteral("gemini-flash-latest");
        Translator t(c);
        const auto out = t.translateLines({QStringLiteral("こんにちは")}, {}, {}, nullptr);
        check("gemini invalid key fatal", out.fatal);
        expectEq("gemini invalid key no retry", srv.count, 1);
        check("gemini array error message parsed", out.error.contains(QStringLiteral("Please pass a valid API key")));
    }

    // 5. 5xx 服务端错误重试后停止，不拆批制造请求放大
    {
        MockServer srv;
        srv.handler = [](const QJsonObject&) -> MockReply {
            return {502, R"({"error":{"message":"bad gateway"}})", {}};
        };
        TranslatorConfig c;
        c.baseUrl = srv.baseUrl();
        c.model = QStringLiteral("test");
        c.maxRetries = 1;
        c.baseRetryWaitMs = 5;
        Translator t(c);
        const auto out = t.translateLines({QStringLiteral("一。"), QStringLiteral("二。"), QStringLiteral("三。"), QStringLiteral("四。")},
                                          {}, {}, nullptr);
        expectEq("5xx no split requests", srv.count, 2); // 首次 + 1 次重试，不拆批
        check("5xx not fatal", !out.fatal);
    }

    std::printf("%d failure(s)\n", g_failures);
    return g_failures;
}
