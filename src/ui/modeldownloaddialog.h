#pragma once

#include <QDialog>

class LocalLlmDownloader;
class ModelManager;
class QLabel;
class QProgressBar;

// 下载识别模型：进度、速度、可取消。exec() 返回 Accepted 表示下载完成
class ModelDownloadDialog : public QDialog {
    Q_OBJECT
public:
    ModelDownloadDialog(const QString& modelId, QWidget* parent = nullptr);
    int exec() override;
    void reject() override;

private:
    QString m_modelId;
    ModelManager* m_manager;
    QLabel* m_text;
    QProgressBar* m_bar;
};

// 下载本地翻译模型（GGUF）：进度、速度、可取消
class LocalLlmDownloadDialog : public QDialog {
    Q_OBJECT
public:
    LocalLlmDownloadDialog(const QString& modelId, QWidget* parent = nullptr);
    int exec() override;
    void reject() override;

private:
    QString m_modelId;
    LocalLlmDownloader* m_downloader;
    QLabel* m_text;
    QProgressBar* m_bar;
};
