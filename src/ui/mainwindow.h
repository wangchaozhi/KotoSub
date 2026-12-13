#pragma once

#include "core/pipeline.h"
#include "droppage.h"

#include <QMainWindow>

class QAction;
class QStackedWidget;
class QSystemTrayIcon;
class QTimer;
class UpdateChecker;
class WorkspacePage;

// 两页：拖放 → 工作台（边处理边预览、编辑、导出）
class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);

    void openFile(const QString& path) { startFiles({path}); }

protected:
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragLeaveEvent(QDragLeaveEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private:
    void chooseFile();
    void importSubtitles();
    void openHistory(const QString& video, const QString& modelId, bool forceRestart);
    bool startFile(const QString& path, bool fromQueue);
    // 批量 / 随时追加：拖入或选中单个或多个视频，空闲时立即处理，处理中追加到队列
    void startFiles(const QStringList& paths);
    void startNextInQueue();
    void syncTasksToUi();
    bool ensureModel();
    bool ensureApiKey();
    void openSettings();
    void checkUpdatesManual();
    void setupTray();
    void showMainWindow();
    void quitApp();
    void retranslate(bool forceAll = false);
    void showDropPage();
    void prepareFurigana(); // 开着振假名：加载字典，没有就在后台下载

    Pipeline* m_pipeline;
    QStackedWidget* m_pages;
    DropPage* m_drop;
    WorkspacePage* m_workspace;
    UpdateChecker* m_updates = nullptr;
    QSystemTrayIcon* m_tray = nullptr;
    QAction* m_trayStatus = nullptr;
    bool m_reallyQuit = false;
    QString m_currentFile;
    bool m_retranslating = false;
    QList<TaskItem> m_tasks; // 首页任务队列（含进行中、排队中、已结束）
    int m_activeTask = -1;
    QString m_activeStage;
    bool m_batch = false;
    bool m_manualUpdatePending = false;
    QString m_pendingRestartVideo;
    bool m_pendingClearProject = false;
    bool m_pendingClearZh = false;
    QTimer* m_queueTimer = nullptr;
    class DictionaryDownloader* m_dictDownload = nullptr;
};
