#include "dictionary.h"

#include "furigana.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <algorithm>

namespace {

const char* kJitendexZhUrl =
    "https://github.com/greyindex/jitendex-yomitan-zh/releases/download/v2026.08.11-zh.4/"
    "jitendex-yomitan-zh-full-review-dedup-20260927.zip";

QString translatePos(const QString& tag)
{
    static const QHash<QString, QString> map = {
        {QStringLiteral("noun"), QStringLiteral("名词")},
        {QStringLiteral("1-dan"), QStringLiteral("一段")},
        {QStringLiteral("5-dan"), QStringLiteral("五段")},
        {QStringLiteral("suru"), QStringLiteral("サ变")},
        {QStringLiteral("transitive"), QStringLiteral("他动")},
        {QStringLiteral("intransitive"), QStringLiteral("自动")},
        {QStringLiteral("adjective"), QStringLiteral("形容词")},
        {QStringLiteral("i-adj"), QStringLiteral("形容词")},
        {QStringLiteral("na-adj"), QStringLiteral("形容动词")},
        {QStringLiteral("no-adj"), QStringLiteral("の形容词")},
        {QStringLiteral("adverb"), QStringLiteral("副词")},
        {QStringLiteral("interjection"), QStringLiteral("感叹词")},
        {QStringLiteral("pronoun"), QStringLiteral("代词")},
        {QStringLiteral("particle"), QStringLiteral("助词")},
        {QStringLiteral("conjunction"), QStringLiteral("连词")},
        {QStringLiteral("expression"), QStringLiteral("惯用语")},
        {QStringLiteral("prefix"), QStringLiteral("前缀")},
        {QStringLiteral("suffix"), QStringLiteral("后缀")},
        {QStringLiteral("counter"), QStringLiteral("量词")},
        {QStringLiteral("auxiliary"), QStringLiteral("助动词")},
        {QStringLiteral("aux verb"), QStringLiteral("助动词")},
        {QStringLiteral("numeric"), QStringLiteral("数词")},
        {QStringLiteral("pre-noun"), QStringLiteral("连体词")},
        {QStringLiteral("unclass"), QStringLiteral("其他")},
    };
    const QString key = tag.trimmed().toLower();
    return map.value(key, tag.trimmed());
}

// 从 structured-content 节点提取纯文本（跳过 <rt> 振假名）
QString extractText(const QJsonValue& node)
{
    if (node.isString())
        return node.toString();
    if (node.isArray()) {
        QString out;
        for (const QJsonValue& v : node.toArray())
            out += extractText(v);
        return out;
    }
    if (node.isObject()) {
        const QJsonObject obj = node.toObject();
        if (obj.value(QStringLiteral("tag")).toString() == QLatin1String("rt"))
            return {};
        return extractText(obj.value(QStringLiteral("content")));
    }
    return {};
}

void collectPosTags(const QJsonValue& node, QStringList* tags)
{
    if (node.isArray()) {
        for (const QJsonValue& v : node.toArray())
            collectPosTags(v, tags);
    } else if (node.isObject()) {
        const QJsonObject obj = node.toObject();
        const QString c = obj.value(QStringLiteral("data")).toObject().value(QStringLiteral("content")).toString();
        if (c == QLatin1String("part-of-speech-info")) {
            const QString t = translatePos(extractText(obj.value(QStringLiteral("content"))));
            if (!t.isEmpty() && !tags->contains(t))
                tags->append(t);
        }
    }
}

void walkStructured(const QJsonValue& node, const QString& pos, QList<DictSense>* senses, QList<DictSense>* fallback)
{
    if (node.isArray()) {
        for (const QJsonValue& v : node.toArray())
            walkStructured(v, pos, senses, fallback);
        return;
    }
    if (!node.isObject())
        return;
    const QJsonObject obj = node.toObject();
    if (obj.value(QStringLiteral("type")).toString() == QLatin1String("structured-content")) {
        walkStructured(obj.value(QStringLiteral("content")), pos, senses, fallback);
        return;
    }
    const QString contentType = obj.value(QStringLiteral("data")).toObject().value(QStringLiteral("content")).toString();
    if (contentType == QLatin1String("sense-group")) {
        QStringList tags;
        collectPosTags(obj.value(QStringLiteral("content")), &tags);
        const QString nextPos = tags.isEmpty() ? pos : tags.join(QStringLiteral(" · "));
        walkStructured(obj.value(QStringLiteral("content")), nextPos, senses, fallback);
        return;
    }
    if (contentType == QLatin1String("glossary")) {
        QStringList glosses;
        const QJsonValue c = obj.value(QStringLiteral("content"));
        if (c.isArray()) {
            for (const QJsonValue& li : c.toArray()) {
                const QString t = extractText(li).trimmed();
                if (!t.isEmpty())
                    glosses.append(t);
            }
        } else {
            const QString t = extractText(c).trimmed();
            if (!t.isEmpty())
                glosses.append(t);
        }
        if (!glosses.isEmpty())
            senses->append({pos, glosses});
        return;
    }
    if (contentType == QLatin1String("info-gloss")) {
        // 某些符号或特殊词条没有 glossary，只有 info-gloss 说明
        QStringList notes;
        const QJsonValue c = obj.value(QStringLiteral("content"));
        auto pick = [&](const QJsonValue& item) {
            const QJsonObject o = item.toObject();
            if (o.value(QStringLiteral("data")).toObject().value(QStringLiteral("content")).toString()
                == QLatin1String("info-gloss-label"))
                return;
            const QString t = extractText(item).trimmed();
            if (!t.isEmpty())
                notes.append(t);
        };
        if (c.isArray()) {
            for (const QJsonValue& item : c.toArray())
                pick(item);
        } else {
            pick(c);
        }
        if (!notes.isEmpty())
            fallback->append({pos, notes});
        return;
    }
    // 跳过例句、引用、表单等辅助区块，加快解析并保持弹窗简洁
    if (contentType == QLatin1String("examples") || contentType == QLatin1String("attribution")
        || contentType == QLatin1String("forms"))
        return;
    walkStructured(obj.value(QStringLiteral("content")), pos, senses, fallback);
}

QByteArray serializeSenses(const QList<DictSense>& senses)
{
    QJsonArray arr;
    for (const DictSense& s : senses) {
        QJsonObject o;
        if (!s.pos.isEmpty())
            o.insert(QStringLiteral("p"), s.pos);
        o.insert(QStringLiteral("g"), QJsonArray::fromStringList(s.glosses));
        arr.append(o);
    }
    return QJsonDocument(arr).toJson(QJsonDocument::Compact);
}

QList<DictSense> deserializeSenses(const QByteArray& json)
{
    QList<DictSense> out;
    for (const QJsonValue& v : QJsonDocument::fromJson(json).array()) {
        const QJsonObject o = v.toObject();
        QStringList glosses;
        for (const QJsonValue& g : o.value(QStringLiteral("g")).toArray())
            glosses.append(g.toString());
        if (!glosses.isEmpty())
            out.append({o.value(QStringLiteral("p")).toString(), glosses});
    }
    return out;
}

// 每个线程维护自己的只读 SQLite 连接，满足 Qt QSqlDatabase 的同线程限制
struct ThreadDictHolder {
    QString connName;
    QString path;
    int generation = -1;
    void reset()
    {
        if (!connName.isEmpty() && QCoreApplication::instance() && QSqlDatabase::contains(connName)) {
            {
                QSqlDatabase db = QSqlDatabase::database(connName, false);
                if (db.isOpen())
                    db.close();
            }
            QSqlDatabase::removeDatabase(connName);
        }
        connName.clear();
        path.clear();
        generation = -1;
    }
    ~ThreadDictHolder() { reset(); }
};

ThreadDictHolder& threadDictHolder()
{
    thread_local ThreadDictHolder holder;
    return holder;
}

QSqlDatabase threadDictDb(const QString& path, int generation)
{
    ThreadDictHolder& holder = threadDictHolder();
    if (holder.path != path || holder.generation != generation || holder.connName.isEmpty()
        || !QSqlDatabase::contains(holder.connName)) {
        holder.reset();
        if (path.isEmpty())
            return {};
        holder.connName = QStringLiteral("jimaku_dict_t_%1_%2").arg(quintptr(QThread::currentThreadId())).arg(generation);
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), holder.connName);
        db.setDatabaseName(path);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (!db.open()) {
            holder.reset();
            return {};
        }
        holder.path = path;
        holder.generation = generation;
    }
    return QSqlDatabase::database(holder.connName, false);
}

} // namespace

Dictionary& Dictionary::instance()
{
    static Dictionary dict;
    return dict;
}

Dictionary::Dictionary() = default;

Dictionary::~Dictionary()
{
    if (QCoreApplication::instance())
        close();
}

QString Dictionary::defaultPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/dict/jmdict-zh.sqlite");
}

bool Dictionary::isInstalled()
{
    return QFileInfo(defaultPath()).size() > 64 * 1024;
}

QString Dictionary::defaultDownloadUrl()
{
    return QString::fromLatin1(kJitendexZhUrl);
}

bool Dictionary::open(const QString& dbPath, QString* error)
{
    close();
    if (!QFileInfo::exists(dbPath)) {
        if (error)
            *error = QObject::tr("词典文件不存在：%1").arg(dbPath);
        return false;
    }
    // 临时连接仅用于校验和读取元信息，读完即关，避免跨线程持有 QSqlDatabase
    const QString metaConn
        = QStringLiteral("jimaku_dict_meta_%1_%2").arg(quintptr(this)).arg(quintptr(QThread::currentThreadId()));
    QString title;
    int count = 0;
    bool ok = false;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), metaConn);
        db.setDatabaseName(dbPath);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (!db.open()) {
            if (error)
                *error = db.lastError().text();
        } else {
            ok = true;
            QSqlQuery q(db);
            if (q.exec(QStringLiteral("SELECT value FROM meta WHERE key = 'title'")) && q.next())
                title = q.value(0).toString();
            if (q.exec(QStringLiteral("SELECT COUNT(*) FROM entries")) && q.next())
                count = q.value(0).toInt();
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(metaConn);
    if (!ok)
        return false;
    {
        QWriteLocker lock(&m_lock);
        m_path = dbPath;
        m_title = title;
        m_entryCount = count;
    }
    ++m_generation;
    return true;
}

void Dictionary::close()
{
    {
        QWriteLocker lock(&m_lock);
        m_path.clear();
        m_title.clear();
        m_entryCount = 0;
    }
    ++m_generation;
    // 立刻释放当前线程持有的只读句柄（Windows 上覆盖 SQLite 文件前必须释放）
    threadDictHolder().reset();
}

bool Dictionary::isOpen() const
{
    QReadLocker lock(&m_lock);
    return !m_path.isEmpty();
}

QString Dictionary::title() const
{
    QReadLocker lock(&m_lock);
    return m_title;
}

int Dictionary::entryCount() const
{
    QReadLocker lock(&m_lock);
    return m_entryCount;
}

QList<DictEntry> Dictionary::lookup(const QString& surface, const QString& base, const QString& reading, int limit) const
{
    QString dbPath;
    {
        QReadLocker lock(&m_lock);
        dbPath = m_path;
    }
    if (dbPath.isEmpty())
        return {};
    const QString surf = surface.trimmed();
    const QString lemma = base.trimmed();
    const QString readHira = Furigana::katakanaToHiragana(reading.trimmed());
    if (surf.isEmpty() && lemma.isEmpty())
        return {};

    QStringList keys;
    if (!lemma.isEmpty())
        keys << lemma;
    if (!surf.isEmpty() && !keys.contains(surf))
        keys << surf;
    const QString surfHira = Furigana::katakanaToHiragana(surf);
    if (!surfHira.isEmpty() && !keys.contains(surfHira))
        keys << surfHira;

    QSqlDatabase db = threadDictDb(dbPath, m_generation.load());
    if (!db.isOpen())
        return {};
    struct Candidate {
        DictEntry entry;
        int rank = 0;
    };
    QList<Candidate> found;
    QSet<QString> seen;

    auto runQuery = [&](const QString& sql, const QString& key, int baseRank) {
        QSqlQuery q(db);
        q.prepare(sql);
        q.addBindValue(key);
        if (!q.exec())
            return;
        while (q.next()) {
            const QString expr = q.value(0).toString();
            const QString read = q.value(1).toString();
            const QString dedupKey = expr + QLatin1Char('\t') + read;
            if (seen.contains(dedupKey))
                continue;
            QList<DictSense> senses = deserializeSenses(q.value(3).toByteArray());
            if (senses.isEmpty())
                continue;
            seen.insert(dedupKey);
            DictEntry e;
            e.expr = expr;
            e.reading = read;
            e.score = q.value(2).toInt();
            e.senses = std::move(senses);
            int rank = baseRank;
            const QString entryReadHira = Furigana::katakanaToHiragana(e.reading.isEmpty() ? e.expr : e.reading);
            if (!readHira.isEmpty() && entryReadHira == readHira)
                rank += 20;
            found.append({std::move(e), rank});
        }
    };

    // 1. 词头精确匹配（原型优先，其次句中写法）
    for (int i = 0; i < keys.size(); ++i) {
        const int r = (keys[i] == lemma) ? 100 : (keys[i] == surf ? 90 : 70);
        runQuery(QStringLiteral("SELECT expr, reading, score, senses FROM entries WHERE expr = ? ORDER BY score DESC LIMIT 20"),
                 keys[i], r);
    }
    // 2. 纯假名查询或未命中时按读音查
    for (const QString& k : keys) {
        if (!Furigana::containsKanji(k) || found.isEmpty()) {
            runQuery(QStringLiteral("SELECT expr, reading, score, senses FROM entries WHERE reading = ? ORDER BY score DESC LIMIT 20"),
                     k, 50);
        }
    }

    std::sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) {
        if (a.rank != b.rank)
            return a.rank > b.rank;
        return a.entry.score > b.entry.score;
    });
    QList<DictEntry> out;
    out.reserve(qMin(limit, int(found.size())));
    for (int i = 0; i < found.size() && i < limit; ++i)
        out.append(std::move(found[i].entry));
    return out;
}

namespace {

QString shortGloss(const QString& raw)
{
    QString s = raw.section(QChar(0xFF1B), 0, 0).section(QLatin1Char(';'), 0, 0).trimmed();
    // 去掉释义里的补充括号说明，让直译草稿更紧凑
    static const QRegularExpression parens(QStringLiteral("[（(][^）)]*[）)]"));
    s.remove(parens);
    return s.trimmed();
}

} // namespace

QString Dictionary::translateSentence(const QString& ja, const QList<QPair<QString, QString>>& glossary) const
{
    const QString text = ja.trimmed();
    if (text.isEmpty() || !isOpen())
        return {};
    if (!FuriganaTagger::instance().isLoaded() && Furigana::dictionaryReady()) {
        QString err;
        FuriganaTagger::instance().load(Furigana::dictionaryDir(), &err);
    }
    const QList<Morpheme> tokens = FuriganaTagger::instance().tokenize(text);
    if (tokens.isEmpty()) {
        const QList<DictEntry> hits = lookup(text, QString(), QString(), 1);
        return (!hits.isEmpty() && !hits[0].senses.isEmpty() && !hits[0].senses[0].glosses.isEmpty())
                   ? shortGloss(hits[0].senses[0].glosses[0])
                   : text;
    }

    auto findGlossary = [&](const QString& surface, const QString& base) -> QString {
        for (const auto& [k, v] : glossary) {
            if (k == surface || k == base)
                return v;
        }
        return {};
    };

    QString out;
    auto appendPiece = [&](const QString& piece, bool attach = false) {
        if (piece.isEmpty())
            return;
        if (!out.isEmpty() && !attach)
            out += QLatin1Char(' ');
        out += piece;
    };

    for (int i = 0; i < tokens.size(); ++i) {
        const Morpheme& m = tokens[i];
        if (m.pos == QStringLiteral("記号")) {
            if (m.surface == QLatin1String("?") || m.surface == QStringLiteral("？"))
                appendPiece(QStringLiteral("？"), true);
            else if (m.surface == QLatin1String("!") || m.surface == QStringLiteral("！"))
                appendPiece(QStringLiteral("！"), true);
            else if (m.surface.contains(QStringLiteral("…")))
                appendPiece(QStringLiteral("…"), true);
            continue;
        }
        if (m.pos == QStringLiteral("助動詞")) {
            if (m.base == QStringLiteral("ない") || m.base == QStringLiteral("ぬ") || m.base == QStringLiteral("ん"))
                appendPiece(QStringLiteral("不"));
            continue;
        }
        if (m.pos == QStringLiteral("助詞")) {
            if (m.surface == QStringLiteral("か") && (i + 1 == tokens.size() || tokens[i + 1].pos == QStringLiteral("記号")))
                appendPiece(QStringLiteral("吗"), true);
            else if (m.surface == QStringLiteral("も"))
                appendPiece(QStringLiteral("也"));
            else if (m.surface == QStringLiteral("から") || m.surface == QStringLiteral("ので"))
                appendPiece(QStringLiteral("因为"));
            else if (m.surface == QStringLiteral("けど") || m.surface == QStringLiteral("けれど"))
                appendPiece(QStringLiteral("但是"));
            continue;
        }

        if (const QString g = findGlossary(m.surface, m.base); !g.isEmpty()) {
            appendPiece(g);
            continue;
        }
        const QList<DictEntry> hits = lookup(m.surface, m.base, m.reading, 1);
        if (!hits.isEmpty() && !hits[0].senses.isEmpty() && !hits[0].senses[0].glosses.isEmpty()) {
            const QString g = shortGloss(hits[0].senses[0].glosses[0]);
            appendPiece(g.isEmpty() ? m.surface : g);
        } else {
            appendPiece(m.surface);
        }
    }
    return out.trimmed();
}

QList<DictEntry> Dictionary::parseTermBank(const QByteArray& json)
{
    QList<DictEntry> out;
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    if (!doc.isArray())
        return out;
    const QJsonArray arr = doc.array();
    out.reserve(arr.size());
    for (const QJsonValue& item : arr) {
        const QJsonArray row = item.toArray();
        if (row.size() < 6)
            continue;
        DictEntry e;
        e.expr = row.at(0).toString().trimmed();
        e.reading = row.at(1).toString().trimmed();
        e.score = row.at(4).toInt();
        if (e.expr.isEmpty())
            continue;
        const QString defTags = row.at(2).toString().trimmed();
        QList<DictSense> fallback;
        QStringList plainGlosses;
        for (const QJsonValue& g : row.at(5).toArray()) {
            if (g.isString()) {
                const QString s = g.toString().trimmed();
                if (!s.isEmpty())
                    plainGlosses.append(s);
            } else if (g.isObject()) {
                walkStructured(g, QString(), &e.senses, &fallback);
            }
        }
        if (!plainGlosses.isEmpty())
            e.senses.append({translatePos(defTags), plainGlosses});
        if (e.senses.isEmpty() && !fallback.isEmpty())
            e.senses = std::move(fallback);
        if (!e.senses.isEmpty())
            out.append(std::move(e));
    }
    return out;
}

bool Dictionary::buildDatabase(const QString& extractedDir, const QString& targetDbPath,
                               const std::function<void(int, int)>& progress, const std::atomic_bool* cancel, QString* error)
{
    QDir dir(extractedDir);
    QStringList banks = dir.entryList({QStringLiteral("term_bank_*.json")}, QDir::Files, QDir::Name);
    if (banks.isEmpty()) {
        // 某些 zip 会多包一层子目录
        for (const QString& sub : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            QDir subDir(dir.filePath(sub));
            const QStringList subBanks = subDir.entryList({QStringLiteral("term_bank_*.json")}, QDir::Files, QDir::Name);
            if (!subBanks.isEmpty()) {
                dir = subDir;
                banks = subBanks;
                break;
            }
        }
    }
    if (banks.isEmpty()) {
        if (error)
            *error = QObject::tr("词典压缩包里没有找到 term_bank_*.json（需要 Yomitan 格式词典）");
        return false;
    }

    QString title = QStringLiteral("Jitendex 日中辞典");
    QFile idxFile(dir.filePath(QStringLiteral("index.json")));
    if (idxFile.open(QIODevice::ReadOnly)) {
        const QString t = QJsonDocument::fromJson(idxFile.readAll()).object().value(QStringLiteral("title")).toString().trimmed();
        if (!t.isEmpty())
            title = t;
    }

    QDir().mkpath(QFileInfo(targetDbPath).absolutePath());
    const QString tmpPath = targetDbPath + QStringLiteral(".building");
    QFile::remove(tmpPath);

    const QString connName = QStringLiteral("jimaku_dict_build_%1").arg(quintptr(QThread::currentThreadId()));
    bool ok = false;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
        db.setDatabaseName(tmpPath);
        if (!db.open()) {
            if (error)
                *error = db.lastError().text();
        } else {
            QSqlQuery q(db);
            q.exec(QStringLiteral("PRAGMA synchronous = OFF"));
            q.exec(QStringLiteral("PRAGMA journal_mode = MEMORY"));
            q.exec(QStringLiteral("PRAGMA temp_store = MEMORY"));
            bool dbOk = q.exec(QStringLiteral("CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT)"))
                        && q.exec(QStringLiteral("CREATE TABLE entries (id INTEGER PRIMARY KEY, expr TEXT NOT NULL, "
                                                 "reading TEXT NOT NULL, score INTEGER NOT NULL, senses BLOB NOT NULL)"));
            if (!dbOk && error)
                *error = q.lastError().text();

            if (dbOk) {
                db.transaction();
                q.prepare(QStringLiteral("INSERT INTO meta (key, value) VALUES (?, ?)"));
                q.addBindValue(QStringLiteral("title"));
                q.addBindValue(title);
                dbOk = q.exec();
                if (!dbOk && error)
                    *error = q.lastError().text();
            }

            QSqlQuery ins(db);
            if (dbOk)
                dbOk = ins.prepare(QStringLiteral("INSERT INTO entries (expr, reading, score, senses) VALUES (?, ?, ?, ?)"));

            bool aborted = false;
            for (int i = 0; dbOk && i < banks.size(); ++i) {
                if (cancel && cancel->load()) {
                    aborted = true;
                    break;
                }
                QFile f(dir.filePath(banks[i]));
                if (!f.open(QIODevice::ReadOnly))
                    continue;
                const QList<DictEntry> entries = parseTermBank(f.readAll());
                for (const DictEntry& e : entries) {
                    ins.addBindValue(e.expr);
                    ins.addBindValue(e.reading);
                    ins.addBindValue(e.score);
                    ins.addBindValue(serializeSenses(e.senses));
                    if (!ins.exec()) {
                        dbOk = false;
                        if (error)
                            *error = ins.lastError().text();
                        break;
                    }
                }
                if (progress)
                    progress(i + 1, int(banks.size()));
            }

            if (dbOk && !aborted) {
                if (!db.commit()) {
                    dbOk = false;
                    if (error)
                        *error = db.lastError().text();
                } else if (!q.exec(QStringLiteral("CREATE INDEX idx_expr ON entries(expr, score DESC)"))
                           || !q.exec(QStringLiteral("CREATE INDEX idx_reading ON entries(reading, score DESC)"))) {
                    dbOk = false;
                    if (error)
                        *error = q.lastError().text();
                } else {
                    ok = true;
                }
            } else {
                db.rollback();
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(connName);

    if (!ok) {
        QFile::remove(tmpPath);
        return false;
    }
    const QString backupPath = targetDbPath + QStringLiteral(".bak");
    QFile::remove(backupPath);
    const bool hadOld = QFile::exists(targetDbPath);
    if (hadOld && !QFile::rename(targetDbPath, backupPath)) {
        QFile::remove(tmpPath);
        if (error)
            *error = QObject::tr("无法替换现有词典文件（可能正在被占用）：%1").arg(targetDbPath);
        return false;
    }
    if (!QFile::rename(tmpPath, targetDbPath)) {
        QFile::remove(tmpPath);
        if (hadOld)
            QFile::rename(backupPath, targetDbPath);
        if (error)
            *error = QObject::tr("无法保存词典数据库：%1").arg(targetDbPath);
        return false;
    }
    QFile::remove(backupPath);
    return true;
}

DictionaryInstaller::DictionaryInstaller(QObject* parent)
    : QObject(parent)
    , m_nam(new QNetworkAccessManager(this))
{
}

DictionaryInstaller::~DictionaryInstaller()
{
    cancel();
    if (m_worker) {
        m_worker->wait();
        delete m_worker;
    }
}

void DictionaryInstaller::startDownload()
{
    m_canceled = false;
    const QString dir = QFileInfo(Dictionary::defaultPath()).absolutePath();
    QDir().mkpath(dir);
    m_file.setFileName(dir + QStringLiteral("/jmdict-zh.zip.part"));
    if (!m_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        emit finished(false, tr("无法写入 %1：%2").arg(m_file.fileName(), m_file.errorString()));
        return;
    }
    QNetworkRequest req{QUrl(Dictionary::defaultDownloadUrl())};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setTransferTimeout(60000);
    m_reply = m_nam->get(req);
    connect(m_reply, &QNetworkReply::readyRead, this, [this] {
        const QByteArray chunk = m_reply->readAll();
        if (!chunk.isEmpty() && m_file.write(chunk) != chunk.size()) {
            m_reply->abort();
        }
    });
    connect(m_reply, &QNetworkReply::downloadProgress, this, [this](qint64 rec, qint64 tot) {
        emit progress(rec, tot, tr("正在下载本地词典…"));
    });
    connect(m_reply, &QNetworkReply::finished, this, [this] {
        QNetworkReply* reply = m_reply;
        m_reply = nullptr;
        reply->deleteLater();
        const QByteArray tail = reply->readAll();
        const bool writeOk = tail.isEmpty() || m_file.write(tail) == tail.size();
        m_file.close();
        if (m_canceled || !writeOk || reply->error() != QNetworkReply::NoError) {
            const QString err = m_canceled ? QString()
                                           : (!writeOk ? tr("写入磁盘失败：%1").arg(m_file.errorString())
                                                       : tr("词典下载失败：%1").arg(reply->errorString()));
            m_file.remove();
            emit finished(false, err);
            return;
        }
        runBuild(m_file.fileName(), true);
    });
}

void DictionaryInstaller::startImport(const QString& zip)
{
    m_canceled = false;
    runBuild(zip, false);
}

void DictionaryInstaller::runBuild(const QString& zipPath, bool removeZipAfter)
{
    if (m_worker) {
        m_worker->wait();
        delete m_worker;
        m_worker = nullptr;
    }
    // 构建 SQLite 前先关闭现有只读连接（Windows 上打开的文件不能被覆盖）
    Dictionary::instance().close();
    const QString target = Dictionary::defaultPath();
    m_worker = QThread::create([this, zipPath, removeZipAfter, target] {
        QMetaObject::invokeMethod(this, [this] { emit progress(0, 0, tr("正在解压词典…")); }, Qt::QueuedConnection);
        QTemporaryDir tmp;
        if (!tmp.isValid()) {
            if (removeZipAfter)
                QFile::remove(zipPath);
            QMetaObject::invokeMethod(this, [this] { emit finished(false, tr("无法创建临时解压目录")); }, Qt::QueuedConnection);
            return;
        }
        QProcess tar;
        tar.start(QStringLiteral("tar"), {QStringLiteral("-xf"), zipPath, QStringLiteral("-C"), tmp.path()});
        bool tarDone = false;
        for (int waited = 0; waited < 180000; waited += 200) {
            if (m_canceled) {
                tar.kill();
                tar.waitForFinished(2000);
                break;
            }
            if (tar.waitForFinished(200)) {
                tarDone = true;
                break;
            }
        }
        if (!tarDone && tar.state() != QProcess::NotRunning) {
            tar.kill();
            tar.waitForFinished(2000);
        }
        if (removeZipAfter)
            QFile::remove(zipPath);
        if (m_canceled) {
            QMetaObject::invokeMethod(this, [this] { emit finished(false, QString()); }, Qt::QueuedConnection);
            return;
        }
        if (!tarDone || tar.exitStatus() != QProcess::NormalExit || tar.exitCode() != 0) {
            const QString detail = QString::fromUtf8(tar.readAllStandardError()).trimmed();
            const QString err = tr("词典解压失败：%1").arg(detail.isEmpty() ? tar.errorString() : detail);
            QMetaObject::invokeMethod(this, [this, err] { emit finished(false, err); }, Qt::QueuedConnection);
            return;
        }
        QString err;
        const bool ok = Dictionary::buildDatabase(
            tmp.path(), target,
            [this](int cur, int tot) {
                QMetaObject::invokeMethod(
                    this, [this, cur, tot] { emit progress(cur, tot, tr("正在建立词典索引（%1/%2）…").arg(cur).arg(tot)); },
                    Qt::QueuedConnection);
            },
            &m_canceled, &err);
        QMetaObject::invokeMethod(this, [this, ok, err] { emit finished(ok, err); }, Qt::QueuedConnection);
    });
    m_worker->start();
}

void DictionaryInstaller::cancel()
{
    m_canceled = true;
    if (m_reply)
        m_reply->abort();
}
