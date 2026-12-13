#pragma once

#include "core/project.h"

#include <QList>
#include <QSet>
#include <QWidget>

class QButtonGroup;
class QCheckBox;
class QComboBox;
class QDialog;
class QLabel;
class QLineEdit;
class QListWidget;
class QProgressBar;
class QPushButton;
class QToolButton;

// 首页任务队列中的单条任务状态
struct TaskItem {
    enum Status { Queued, Running, Done, Failed, Canceled };
    QString path;
    Status status = Queued;
    QString stage;
    double progress = 0; // 0..1
    QString detail;      // 失败原因或完成摘要
    QDateTime createdAt = QDateTime::currentDateTime();
    QString modelId;
};

// 首页：自适应拖放区 + 历史记录与任务队列。拖放事件由 MainWindow 统一处理
class DropPage : public QWidget {
    Q_OBJECT
public:
    explicit DropPage(QWidget* parent = nullptr);

    void setHighlighted(bool on); // 拖着文件经过窗口时高亮
    void refreshSummary();        // 底部的"模型 · 翻译服务"一行
    void refreshHistory();        // 重新扫描 AppDataLocation/projects
    void setTasks(const QList<TaskItem>& tasks);
    void updateActiveTask(const QString& stage, double progress);
    void showQueueTab();
    void openHistoryDialog();
    void openQueueDialog();
    void showUpdate(const QString& version, const QString& url);

signals:
    void chooseFileRequested();
    void importSubtitlesRequested();
    void settingsRequested();
    void modelSettingsChanged();
    void openHistoryRequested(const QString& videoPath, const QString& modelId, bool forceRestart);
    void batchQueueRequested(const QStringList& videoPaths, bool forceRestart);
    void returnToWorkspaceRequested();
    void cancelActiveTaskRequested();
    void taskMoveTopRequested(int index);
    void taskRemoveRequested(int index);
    void taskRetryRequested(int index);
    void clearFinishedTasksRequested();
    void clearQueuedTasksRequested();

private:
    void rebuildHistoryList();
    void rebuildTaskList();
    void updateBatchBar();
    void showDialogCentered(QDialog* dlg);
    void revealInFileManager(const QString& path);

    QWidget* m_zone;
    QToolButton* m_historyBtn;
    QToolButton* m_queueBtn;
    QWidget* m_activeBanner;
    QLabel* m_activeText;
    QProgressBar* m_activeBar;
    QDialog* m_historyDialog;
    QDialog* m_queueDialog;

    // 历史记录页
    QLineEdit* m_search;
    QButtonGroup* m_filterGroup;
    int m_filterMode = 0; // 0=全部 1=已完成 2=未完成
    QLabel* m_historyCount;
    QPushButton* m_batchToggle;
    bool m_batchSelectMode = false;
    QSet<QString> m_checkedFiles; // 选中的 projectFile 集合
    QWidget* m_batchBar;
    QCheckBox* m_selectAllBox;
    QLabel* m_selectedCount;
    QPushButton* m_batchRunBtn;
    QPushButton* m_batchDelBtn;
    QListWidget* m_historyList;
    QList<ProjectSummary> m_history;
    int m_historyGen = 0;

    // 任务队列页
    QLabel* m_queueSummary;
    QPushButton* m_clearFinishedBtn;
    QPushButton* m_clearQueuedBtn;
    QWidget* m_queueEmpty;
    QListWidget* m_queueList;
    QList<TaskItem> m_tasks;
    QLabel* m_runningStageLabel = nullptr;
    QProgressBar* m_runningRowBar = nullptr;

    QComboBox* m_asrCombo;
    QComboBox* m_providerCombo;
    QLabel* m_update;
};
