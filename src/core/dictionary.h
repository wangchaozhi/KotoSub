#pragma once

#include <QFile>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QReadWriteLock>
#include <QString>
#include <QStringList>
#include <atomic>
#include <memory>

class QNetworkAccessManager;
class QNetworkReply;
class QThread;

// 一条词义：词性 + 中文释义列表
struct DictSense {
    QString pos;
    QStringList glosses;
};

// 一条词典词条
struct DictEntry {
    QString expr;     // 词头（如 食べる）
    QString reading;  // 假名读音（如 たべる）
    int score = 0;    // 常用度分数（越大越常用）
    QList<DictSense> senses;
};

// 本地离线日中词典（SQLite 索引，数据来源为 Jitendex 日中辞典 / 任意 Yomitan .zip 词典）
class Dictionary {
public:
    static Dictionary& instance();

    Dictionary();
    ~Dictionary();
    Dictionary(const Dictionary&) = delete;
    Dictionary& operator=(const Dictionary&) = delete;

    static QString defaultPath(); // AppDataLocation/dict/jmdict-zh.sqlite
    static bool isInstalled();    // 默认路径下词典文件已建好
    static QString defaultDownloadUrl();

    bool open(const QString& dbPath, QString* error = nullptr);
    void close();
    bool isOpen() const;
    QString title() const;
    int entryCount() const;

    // 查词：同时用句中写法、MeCab 还原的原型和读音匹配，按匹配度 + 常用度排序
    QList<DictEntry> lookup(const QString& surface, const QString& base = QString(),
                            const QString& reading = QString(), int limit = 8) const;
    // 本地词典直译（离线草稿）：MeCab 分词还原原形 + 词典首条释义拼接，毫秒级、零依赖
    QString translateSentence(const QString& ja, const QList<QPair<QString, QString>>& glossary = {}) const;

    // —— 供导入器和单元测试使用的纯函数 ——
    static QList<DictEntry> parseTermBank(const QByteArray& json);
    static bool buildDatabase(const QString& extractedDir, const QString& targetDbPath,
                              const std::function<void(int, int)>& progress = nullptr,
                              const std::atomic_bool* cancel = nullptr, QString* error = nullptr);

private:
    mutable QReadWriteLock m_lock;
    QString m_path;
    QString m_title;
    int m_entryCount = 0;
    std::atomic_int m_generation{0};
};

// 下载 Jitendex 日中辞典（约 35 MB）或导入本地 Yomitan .zip，解压并构建 SQLite 索引
class DictionaryInstaller : public QObject {
    Q_OBJECT
public:
    explicit DictionaryInstaller(QObject* parent = nullptr);
    ~DictionaryInstaller() override;

    void startDownload();                  // 从 GitHub Releases 下载并安装
    void startImport(const QString& zip);  // 导入本地 Yomitan .zip 文件
    void cancel();

signals:
    void progress(qint64 current, qint64 total, const QString& stage);
    void finished(bool ok, const QString& error);

private:
    void runBuild(const QString& zipPath, bool removeZipAfter);

    QNetworkAccessManager* m_nam;
    QPointer<QNetworkReply> m_reply;
    QFile m_file;
    QThread* m_worker = nullptr;
    std::atomic_bool m_canceled{false};
};
