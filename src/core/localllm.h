#pragma once

#include <QElapsedTimer>
#include <QFile>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QString>
#include <atomic>
#include <memory>

class QNetworkAccessManager;
class QNetworkReply;
class QProcess;
class QThread;

// 内置本地翻译模型（GGUF 格式，由 llama-server 加载运行，走 Metal / Vulkan / CPU）
struct LocalLlmModel {
    QString id;        // qwen2.5-3b / qwen2.5-7b
    QString label;     // 界面显示
    QString fileName;  // qwen2.5-3b-instruct-q4_k_m.gguf
    QString url;       // Hugging Face 直链
    qint64 approxSize; // 字节
};

namespace LocalLlm {

const QList<LocalLlmModel>& models();
LocalLlmModel find(const QString& id);
QString defaultModelId();
QString modelsDir();
QString modelPath(const QString& id);
bool isDownloaded(const QString& id);

// 查找 llama-server 可执行文件：程序同目录 → PATH → Homebrew 常见路径
QString findServerExecutable();

} // namespace LocalLlm

// 下载本地翻译 GGUF 模型（带进度与速度）
class LocalLlmDownloader : public QObject {
    Q_OBJECT
public:
    explicit LocalLlmDownloader(QObject* parent = nullptr);

    void download(const QString& id);
    void cancel();
    bool isBusy() const { return m_reply != nullptr; }

signals:
    void progress(qint64 received, qint64 total, double bytesPerSecond);
    void finished(bool ok, const QString& error);

private:
    QNetworkAccessManager* m_nam;
    QPointer<QNetworkReply> m_reply;
    QFile m_file;
    QElapsedTimer m_timer;
    qint64 m_resumeOffset = 0;
    bool m_opened = false;
    bool m_canceled = false;
};

// 管理后台 llama-server 进程：按需启动，复用已加载的同一模型，退出程序时自动关闭
class LocalLlmServer {
public:
    static LocalLlmServer& instance();
    ~LocalLlmServer();

    LocalLlmServer(const LocalLlmServer&) = delete;
    LocalLlmServer& operator=(const LocalLlmServer&) = delete;

    // 确保 llama-server 已加载指定模型并就绪，返回 OpenAI 兼容的 baseUrl（如 http://127.0.0.1:54321/v1）
    bool ensureRunning(const QString& modelPath, int parallel, QString* baseUrl, QString* error,
                       const std::atomic_bool* cancel = nullptr);
    void stop();

private:
    LocalLlmServer() = default;
    static bool checkHealth(QNetworkAccessManager* nam, int port);
    void ensureThreadLocked();
    void stopProcessLocked();

    mutable QMutex m_mutex;
    std::unique_ptr<QThread> m_procThread;
    std::unique_ptr<QProcess> m_proc;
    QString m_loadedModel;
    int m_port = 0;
};
