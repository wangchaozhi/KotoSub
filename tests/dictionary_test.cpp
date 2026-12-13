#include "check.h"
#include "core/dictionary.h"
#include "core/furigana.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);

    // 1. 解析 Jitendex structured-content 词条（含词性翻译、多义项、跳过例句与 rt）与普通字符串词条
    const QByteArray sampleBank = R"([
        ["食べる", "たべる", "", "", 200, [{
            "type": "structured-content",
            "content": [{
                "tag": "div", "data": {"content": "sense-group"},
                "content": [
                    {"tag": "span", "data": {"content": "part-of-speech-info"}, "content": "1-dan"},
                    {"tag": "span", "data": {"content": "part-of-speech-info"}, "content": "transitive"},
                    {"tag": "div", "data": {"content": "sense"}, "content": [
                        {"tag": "ul", "data": {"content": "glossary"}, "content": {"tag": "li", "content": "吃"}},
                        {"tag": "div", "data": {"content": "examples"}, "content": "例句不应出现在释义里"}
                    ]},
                    {"tag": "div", "data": {"content": "sense"}, "content": [
                        {"tag": "ul", "data": {"content": "glossary"}, "content": [
                            {"tag": "li", "content": "靠……生活"},
                            {"tag": "li", "content": "以……为生"}
                        ]}
                    ]}
                ]
            }]
        }]],
        ["勉強", "べんきょう", "noun", "", 150, ["学习", "努力"]],
        ["端", "はし", "noun", "", 100, ["边缘"]],
        ["橋", "はし", "noun", "", 180, ["桥"]]
    ])";

    const QList<DictEntry> parsed = Dictionary::parseTermBank(sampleBank);
    expectEq("parsed entry count", int(parsed.size()), 4);
    expectEq("structured expr", parsed[0].expr, QStringLiteral("食べる"));
    expectEq("structured reading", parsed[0].reading, QStringLiteral("たべる"));
    expectEq("structured sense count", int(parsed[0].senses.size()), 2);
    expectEq("structured pos translated", parsed[0].senses[0].pos, QStringLiteral("一段 · 他动"));
    expectEq("structured gloss 1", parsed[0].senses[0].glosses.join(QLatin1Char('|')), QStringLiteral("吃"));
    expectEq("structured gloss 2", parsed[0].senses[1].glosses.join(QLatin1Char('|')), QStringLiteral("靠……生活|以……为生"));
    expectEq("plain glosses", parsed[1].senses[0].glosses.join(QLatin1Char('|')), QStringLiteral("学习|努力"));
    expectEq("plain pos translated", parsed[1].senses[0].pos, QStringLiteral("名词"));

    // 2. 构建 SQLite 词典并查词（原形优先、假名读音查询、常用度排序）
    QTemporaryDir tmp;
    QFile idx(tmp.filePath(QStringLiteral("index.json")));
    idx.open(QIODevice::WriteOnly);
    idx.write(R"({"title":"测试日中词典"})");
    idx.close();
    QFile bank(tmp.filePath(QStringLiteral("term_bank_1.json")));
    bank.open(QIODevice::WriteOnly);
    bank.write(sampleBank);
    bank.close();

    const QString dbPath = tmp.filePath(QStringLiteral("test.sqlite"));
    QString err;
    check("buildDatabase succeeds", Dictionary::buildDatabase(tmp.path(), dbPath, nullptr, nullptr, &err), err);

    Dictionary dict;
    check("open succeeds", dict.open(dbPath, &err), err);
    expectEq("dict title", dict.title(), QStringLiteral("测试日中词典"));
    expectEq("dict entry count", dict.entryCount(), 4);

    // 动词变形 食べ -> 原形 食べる
    const QList<DictEntry> verbHits = dict.lookup(QStringLiteral("食べ"), QStringLiteral("食べる"), QStringLiteral("たべ"));
    check("deinflected verb found", !verbHits.isEmpty() && verbHits[0].expr == QStringLiteral("食べる"));

    // 纯假名查同音词：按常用度排序（橋 180 > 端 100）
    const QList<DictEntry> kanaHits = dict.lookup(QStringLiteral("はし"));
    expectEq("kana lookup count", int(kanaHits.size()), 2);
    expectEq("kana lookup ranked by score", kanaHits[0].expr, QStringLiteral("橋"));

    // 片假名输入也能匹配平假名读音
    const QList<DictEntry> kataHits = dict.lookup(QStringLiteral("ベンキョウ"));
    check("katakana reading lookup", !kataHits.isEmpty() && kataHits[0].expr == QStringLiteral("勉強"));

    // 3. 本地词典直译草稿
    const QString draft = dict.translateSentence(QStringLiteral("勉強"));
    expectEq("dict translate word", draft, QStringLiteral("学习"));

    std::printf("%d failure(s)\n", g_failures);
    return g_failures;
}
