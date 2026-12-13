#include "mainwindow.h"

#include "core/dictionary.h"
#include "core/furigana.h"
#include "core/localllm.h"
#include "core/modelmanager.h"
#include "core/settings.h"
#include "core/subtitlereader.h"
#include "dictpopup.h"
#include "droppage.h"
#include "modeldownloaddialog.h"
#include "settingsdialog.h"
#include "updatechecker.h"
#include "workspacepage.h"

#include <QCloseEvent>
#include <QDesktopServices>
#include <QFileDialog>
#include <QFileInfo>
#include <QInputDialog>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QUndoStack>

namespace {

QStringList localFiles(const QMimeData* mime)
{
    QStringList files;
    if (!mime || !mime->hasUrls())
        return files;
    for (const QUrl& url : mime->urls()) {
        if (url.isLocalFile() && QFileInfo(url.toLocalFile()).isFile())
            files << url.toLocalFile();
    }
    return files;
}

} // namespace

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent)
    , m_pipeline(new Pipeline(this))
{
    setWindowTitle(QStringLiteral("KotoSub"));
    setAcceptDrops(true);
    resize(960, 640);

    m_drop = new DropPage(this);
    m_workspace = new WorkspacePage(this);
    m_pages = new QStackedWidget(this);
    m_pages->addWidget(m_drop);
    m_pages->addWidget(m_workspace);
    setCentralWidget(m_pages);

    auto* file = menuBar()->addMenu(tr("文件"));
    QAction* open = file->addAction(tr("打开视频…"), this, &MainWindow::chooseFile);
    open->setShortcut(QKeySequence::Open);
    file->addAction(tr("导入字幕…"), this, &MainWindow::importSubtitles);
    QAction* prefs = file->addAction(tr("设置…"), this, &MainWindow::openSettings);
    prefs->setShortcut(QKeySequence::Preferences);
    prefs->setMenuRole(QAction::PreferencesRole); // macOS 放到应用菜单里
    QAction* quit = file->addAction(tr("退出 KotoSub"), this, &MainWindow::quitApp);
    quit->setShortcut(QKeySequence::Quit);
    quit->setMenuRole(QAction::QuitRole); // 确保 macOS ⌘Q 走 quitApp() 而非被托盘拦截

    auto* editMenu = menuBar()->addMenu(tr("编辑"));
    QAction* undo = m_workspace->undoStack()->createUndoAction(this, tr("撤销"));
    undo->setShortcut(QKeySequence::Undo);
    QAction* redo = m_workspace->undoStack()->createRedoAction(this, tr("重做"));
    redo->setShortcut(QKeySequence::Redo);
    editMenu->addAction(undo);
    editMenu->addAction(redo);

    // 检查更新：启动时自动（一天一次，静默），菜单栏、托盘、设置里均可手动触发
    m_updates = new UpdateChecker(this);
    connect(m_updates, &UpdateChecker::updateAvailable, this, [this](const QString& v, const QString& url, const QString& notes) {
        m_drop->showUpdate(v, url);
        if (!m_manualUpdatePending)
            return;
        m_manualUpdatePending = false;
        QString msg = tr("发现新版本 %1（当前 %2），是否前往下载？").arg(v, QStringLiteral(APP_VERSION));
        if (!notes.isEmpty())
            msg += QStringLiteral("\n\n") + notes.left(320);
        if (QMessageBox::question(this, tr("检查更新"), msg) == QMessageBox::Yes)
            QDesktopServices::openUrl(QUrl(url));
    });
    connect(m_updates, &UpdateChecker::upToDate, this, [this] {
        if (!m_manualUpdatePending)
            return;
        m_manualUpdatePending = false;
        QMessageBox::information(this, tr("检查更新"), tr("当前已是最新版本（v%1）").arg(QStringLiteral(APP_VERSION)));
    });
    connect(m_updates, &UpdateChecker::failed, this, [this](const QString& e) {
        if (!m_manualUpdatePending)
            return;
        m_manualUpdatePending = false;
        QMessageBox::warning(this, tr("检查更新"), tr("检查失败：%1").arg(e));
    });
    m_queueTimer = new QTimer(this);
    m_queueTimer->setSingleShot(true);
    m_queueTimer->setInterval(1200);
    connect(m_queueTimer, &QTimer::timeout, this, &MainWindow::startNextInQueue);
    auto* help = menuBar()->addMenu(tr("帮助"));
    help->addAction(tr("检查更新…"), this, &MainWindow::checkUpdatesManual);
    QTimer::singleShot(3000, m_updates, [this] { m_updates->check(true); });
    QTimer::singleShot(0, this, &MainWindow::prepareFurigana);
    setupTray();

    connect(m_drop, &DropPage::chooseFileRequested, this, &MainWindow::chooseFile);
    connect(m_drop, &DropPage::importSubtitlesRequested, this, &MainWindow::importSubtitles);
    connect(m_drop, &DropPage::settingsRequested, this, &MainWindow::openSettings);
    connect(m_drop, &DropPage::modelSettingsChanged, m_workspace, &WorkspacePage::applySettings);
    connect(m_drop, &DropPage::openHistoryRequested, this, &MainWindow::openHistory);
    connect(m_drop, &DropPage::batchQueueRequested, this, [this](const QStringList& videos, bool) {
        startFiles(videos);
    });
    connect(m_drop, &DropPage::returnToWorkspaceRequested, this, [this] { m_pages->setCurrentWidget(m_workspace); });
    connect(m_drop, &DropPage::cancelActiveTaskRequested, m_pipeline, &Pipeline::cancel);
    connect(m_drop, &DropPage::taskMoveTopRequested, this, [this](int idx) {
        if (idx < 0 || idx >= m_tasks.size() || m_tasks[idx].status != TaskItem::Queued)
            return;
        int target = 0;
        for (int i = 0; i < m_tasks.size(); ++i) {
            if (m_tasks[i].status == TaskItem::Running) {
                target = i + 1;
                break;
            }
        }
        if (idx != target && target < m_tasks.size()) {
            const TaskItem item = m_tasks.takeAt(idx);
            if (idx < target)
                --target;
            m_tasks.insert(target, item);
            if (m_activeTask >= 0) {
                for (int i = 0; i < m_tasks.size(); ++i)
                    if (m_tasks[i].status == TaskItem::Running)
                        m_activeTask = i;
            }
            syncTasksToUi();
        }
    });
    connect(m_drop, &DropPage::taskRemoveRequested, this, [this](int idx) {
        if (idx < 0 || idx >= m_tasks.size() || m_tasks[idx].status == TaskItem::Running)
            return;
        m_tasks.removeAt(idx);
        if (m_activeTask > idx)
            --m_activeTask;
        syncTasksToUi();
    });
    connect(m_drop, &DropPage::taskRetryRequested, this, [this](int idx) {
        if (idx < 0 || idx >= m_tasks.size())
            return;
        m_tasks[idx].status = TaskItem::Queued;
        m_tasks[idx].detail.clear();
        m_tasks[idx].progress = 0;
        syncTasksToUi();
        if (!m_pipeline->isRunning())
            startNextInQueue();
    });
    connect(m_drop, &DropPage::clearFinishedTasksRequested, this, [this] {
        for (int i = int(m_tasks.size()) - 1; i >= 0; --i) {
            const auto st = m_tasks[i].status;
            if (st == TaskItem::Done || st == TaskItem::Failed || st == TaskItem::Canceled) {
                m_tasks.removeAt(i);
                if (m_activeTask > i)
                    --m_activeTask;
            }
        }
        syncTasksToUi();
    });
    connect(m_drop, &DropPage::clearQueuedTasksRequested, this, [this] {
        for (int i = int(m_tasks.size()) - 1; i >= 0; --i) {
            if (m_tasks[i].status == TaskItem::Queued) {
                m_tasks.removeAt(i);
                if (m_activeTask > i)
                    --m_activeTask;
            }
        }
        syncTasksToUi();
    });
    connect(m_workspace, &WorkspacePage::settingsRequested, this, &MainWindow::openSettings);
    connect(m_workspace, &WorkspacePage::newVideoRequested, this, &MainWindow::showDropPage);
    connect(m_workspace, &WorkspacePage::retranslateRequested, this, &MainWindow::retranslate);
    connect(m_workspace, &WorkspacePage::modelSettingsChanged, m_drop, &DropPage::refreshSummary);
    connect(m_workspace, &WorkspacePage::reRecognizeRequested, this, [this](const QString&) {
        if (m_currentFile.isEmpty())
            return;
        if (m_pipeline->isRunning()) {
            m_pendingRestartVideo = m_currentFile;
            m_pendingClearProject = true;
            m_pendingClearZh = false;
            m_pipeline->cancel();
            return;
        }
        Project::remove(m_currentFile);
        startFile(m_currentFile, false);
    });
    connect(m_workspace, &WorkspacePage::restartWithNewTranslatorRequested, this, [this] {
        if (m_currentFile.isEmpty())
            return;
        if (m_pipeline->isRunning()) {
            m_pendingRestartVideo = m_currentFile;
            m_pendingClearProject = false;
            m_pendingClearZh = true;
            m_pipeline->cancel();
            return;
        }
        retranslate(true);
    });
    connect(m_workspace, &WorkspacePage::cancelRequested, m_pipeline, &Pipeline::cancel);

    // 边处理边推送到工作台与首页任务列表
    connect(m_pipeline, &Pipeline::stageChanged, this, [this](Pipeline::Stage s) {
        if (!m_retranslating) {
            m_activeStage = Pipeline::stageName(s);
            m_workspace->setStage(m_activeStage);
            if (m_activeTask >= 0 && m_activeTask < m_tasks.size()) {
                m_tasks[m_activeTask].stage = m_activeStage;
                m_drop->updateActiveTask(m_activeStage, m_tasks[m_activeTask].progress);
            }
        }
    });
    connect(m_pipeline, &Pipeline::progressChanged, this, [this](double p) {
        if (!m_retranslating && m_activeTask >= 0 && m_activeTask < m_tasks.size()) {
            m_tasks[m_activeTask].progress = p;
            m_drop->updateActiveTask(m_activeStage, p);
            if (m_trayStatus) {
                const int pct = qBound(0, int(p * 100 + 0.5), 100);
                m_trayStatus->setText(tr("处理中：%1 · %2 %3%")
                                          .arg(QFileInfo(m_tasks[m_activeTask].path).fileName(), m_activeStage)
                                          .arg(pct));
            }
        }
    });
    connect(m_pipeline, &Pipeline::linesAdded, m_workspace, &WorkspacePage::addLines);
    connect(m_pipeline, &Pipeline::translated, m_workspace, &WorkspacePage::addTranslations);
    connect(m_pipeline, &Pipeline::coverageChanged, m_workspace, &WorkspacePage::setCoverage);
    connect(m_pipeline, &Pipeline::durationKnown, m_workspace, &WorkspacePage::setDuration);
    connect(m_workspace, &WorkspacePage::priorityRequested, m_pipeline, &Pipeline::prioritize);
    connect(m_pipeline, &Pipeline::segmentsUpdated, m_workspace, &WorkspacePage::updateSegments);
    connect(m_pipeline, &Pipeline::finished, this, [this](const PipelineResult& r) {
        if (m_retranslating) {
            m_retranslating = false;
            m_workspace->setRetranslated(r);
            m_drop->refreshHistory();
            return;
        }
        m_workspace->finish(r);
        if (m_activeTask >= 0 && m_activeTask < m_tasks.size()) {
            m_tasks[m_activeTask].status = TaskItem::Done;
            m_tasks[m_activeTask].progress = 1.0;
            m_tasks[m_activeTask].detail = tr("已完成 · %1 行字幕").arg(r.segments.size());
        }
        m_activeTask = -1;
        syncTasksToUi();
        m_drop->refreshHistory();
        if (m_trayStatus)
            m_trayStatus->setText(tr("空闲"));
        if (m_tray && !isVisible()) {
            m_tray->showMessage(tr("字幕已生成"),
                                tr("%1（%2 行）").arg(QFileInfo(m_currentFile).fileName()).arg(r.segments.size()),
                                QSystemTrayIcon::Information, 4000);
        }
        m_queueTimer->start();
    });
    connect(m_pipeline, &Pipeline::failed, this, [this](const TaskError& e) {
        m_retranslating = false;
        m_workspace->fail(e);
        if (m_activeTask >= 0 && m_activeTask < m_tasks.size()) {
            m_tasks[m_activeTask].status = TaskItem::Failed;
            m_tasks[m_activeTask].detail = e.message;
        }
        m_activeTask = -1;
        syncTasksToUi();
        m_drop->refreshHistory();
        if (m_trayStatus)
            m_trayStatus->setText(tr("空闲"));
        if (m_tray && !isVisible()) {
            m_tray->showMessage(tr("处理失败"),
                                tr("%1：%2").arg(QFileInfo(m_currentFile).fileName(), e.message),
                                QSystemTrayIcon::Warning, 5000);
        }
        m_queueTimer->start();
    });
    connect(m_pipeline, &Pipeline::canceled, this, [this] {
        m_queueTimer->stop();
        if (m_retranslating) {
            m_retranslating = false;
            m_workspace->setRetranslating(false);
            return;
        }
        if (m_activeTask >= 0 && m_activeTask < m_tasks.size()) {
            m_tasks[m_activeTask].status = TaskItem::Canceled;
            m_tasks[m_activeTask].detail = tr("已取消");
        }
        m_activeTask = -1;
        m_batch = false;
        syncTasksToUi();
        m_drop->refreshHistory();
        if (m_trayStatus)
            m_trayStatus->setText(tr("空闲"));
        if (!m_pendingRestartVideo.isEmpty()) {
            const QString video = m_pendingRestartVideo;
            const bool clearProj = m_pendingClearProject;
            const bool clearZh = m_pendingClearZh;
            m_pendingRestartVideo.clear();
            m_pendingClearProject = false;
            m_pendingClearZh = false;
            if (clearProj) {
                Project::remove(video);
            } else if (clearZh) {
                // 保留已识别的日文和覆盖区间，只清空旧译文以便新翻译模型重译
                Project p = Project::load(video, Settings::asrModel());
                if (!p.isEmpty()) {
                    for (Segment& s : p.segments) {
                        s.zh.clear();
                        s.zhOriginal.clear();
                    }
                    p.complete = false;
                    p.save();
                }
            }
            startFile(video, false);
            return;
        }
        showDropPage();
    });
}

void MainWindow::showDropPage()
{
    m_workspace->stopPlayback();
    m_drop->refreshHistory();
    m_pages->setCurrentWidget(m_drop);
}

void MainWindow::dragEnterEvent(QDragEnterEvent* event)
{
    if (!localFiles(event->mimeData()).isEmpty()) {
        event->acceptProposedAction();
        m_pages->setCurrentWidget(m_drop);
        m_drop->setHighlighted(true);
    }
}

void MainWindow::dragLeaveEvent(QDragLeaveEvent*)
{
    m_drop->setHighlighted(false);
}

void MainWindow::dropEvent(QDropEvent* event)
{
    m_drop->setHighlighted(false);
    const QStringList files = localFiles(event->mimeData());
    if (!files.isEmpty()) {
        event->acceptProposedAction();
        startFiles(files);
    }
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    // 开启了"关闭窗口时最小化到托盘"且不是主动点退出：隐藏到托盘，后台任务照常运行
    if (!m_reallyQuit && m_tray && m_tray->isVisible() && Settings::closeToTray()) {
        hide();
        event->ignore();
        return;
    }
    if (m_pipeline->isRunning()
        && QMessageBox::question(this, tr("正在处理"), tr("字幕还没生成完，确定要退出吗？")) != QMessageBox::Yes) {
        m_reallyQuit = false;
        event->ignore();
        return;
    }
    m_pipeline->cancel();
    if (m_tray)
        m_tray->hide();
    event->accept();
    qApp->quit();
}

void MainWindow::setupTray()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable())
        return;
    m_tray = new QSystemTrayIcon(QIcon(QStringLiteral(":/resources/icons/kotosub-256.png")), this);
    m_tray->setToolTip(QStringLiteral("KotoSub"));
    auto* menu = new QMenu(this);
    m_trayStatus = menu->addAction(tr("空闲"));
    m_trayStatus->setEnabled(false);
    menu->addSeparator();
    menu->addAction(tr("显示主窗口"), this, &MainWindow::showMainWindow);
    menu->addAction(tr("历史记录…"), this, [this] {
        showMainWindow();
        m_drop->openHistoryDialog();
    });
    menu->addAction(tr("任务队列…"), this, [this] {
        showMainWindow();
        m_drop->openQueueDialog();
    });
    menu->addSeparator();
    menu->addAction(tr("检查更新…"), this, &MainWindow::checkUpdatesManual);
    menu->addAction(tr("设置…"), this, [this] {
        showMainWindow();
        openSettings();
    });
    menu->addSeparator();
    menu->addAction(tr("退出 KotoSub"), this, &MainWindow::quitApp);
    m_tray->setContextMenu(menu);
    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
            showMainWindow();
    });
    connect(m_tray, &QSystemTrayIcon::messageClicked, this, &MainWindow::showMainWindow);
    m_tray->show();
}

void MainWindow::showMainWindow()
{
    showNormal();
    raise();
    activateWindow();
}

void MainWindow::quitApp()
{
    m_reallyQuit = true;
    close();
    if (!isVisible())
        qApp->quit();
}

void MainWindow::checkUpdatesManual()
{
    m_manualUpdatePending = true;
    m_updates->check(false);
}

void MainWindow::chooseFile()
{
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, tr("选择日语视频（可以多选，依次处理）"), QStandardPaths::writableLocation(QStandardPaths::MoviesLocation),
        tr("视频或音频 (*.mp4 *.mkv *.mov *.avi *.webm *.flv *.ts *.m4v *.mp3 *.m4a *.wav *.flac *.aac *.ogg);;所有文件 (*)"));
    if (!paths.isEmpty())
        startFiles(paths);
}

void MainWindow::syncTasksToUi()
{
    int queued = 0;
    for (const TaskItem& t : m_tasks) {
        if (t.status == TaskItem::Queued)
            ++queued;
    }
    m_workspace->setQueueCount(queued);
    m_drop->setTasks(m_tasks);
}

void MainWindow::startFiles(const QStringList& paths)
{
    if (paths.isEmpty())
        return;
    const bool busy = m_pipeline->isRunning();
    if (!busy && paths.size() == 1) {
        // 单个视频且空闲：如果已处理过，直接弹窗询问打开或重做
        const QString path = paths.first();
        const QString model = Settings::asrModel();
        Project previous = Project::load(path, model);
        if (previous.complete) {
            QMessageBox box(QMessageBox::Question, tr("已经处理过"), tr("这个视频之前已经生成过字幕。"), QMessageBox::NoButton, this);
            QPushButton* open = box.addButton(tr("打开上次的结果"), QMessageBox::AcceptRole);
            QPushButton* redo = box.addButton(tr("重新处理"), QMessageBox::DestructiveRole);
            box.addButton(QMessageBox::Cancel);
            box.setDefaultButton(open);
            box.exec();
            if (box.clickedButton() == open) {
                m_currentFile = path;
                m_workspace->openResult(previous);
                m_pages->setCurrentWidget(m_workspace);
                return;
            }
            if (box.clickedButton() != redo)
                return;
            Project::remove(path);
        }
    }

    for (const QString& p : paths) {
        const bool exists = std::any_of(m_tasks.cbegin(), m_tasks.cend(), [&](const TaskItem& t) {
            return t.path == p && (t.status == TaskItem::Queued || t.status == TaskItem::Running);
        });
        if (!exists)
            m_tasks.append({p, TaskItem::Queued});
    }
    if (paths.size() > 1)
        m_batch = true;
    syncTasksToUi();

    if (busy) {
        m_drop->showQueueTab();
        return;
    }
    startNextInQueue();
}

void MainWindow::openHistory(const QString& video, const QString& modelId, bool forceRestart)
{
    if (!QFileInfo::exists(video)) {
        QMessageBox::warning(this, tr("文件不存在"), tr("原视频文件已不存在或被移动：\n%1").arg(video));
        m_drop->refreshHistory();
        return;
    }
    if (m_pipeline->isRunning()) {
        if (video == m_currentFile) {
            m_pages->setCurrentWidget(m_workspace);
            return;
        }
        const QString model = modelId.isEmpty() ? Settings::asrModel() : modelId;
        const Project p = Project::load(video, model);
        if (!forceRestart && p.complete) {
            QMessageBox::information(this, tr("正在处理中"),
                                     tr("当前有视频正在后台处理，完成后可打开其他历史结果。\n点「回到工作台」可查看当前进度。"));
            return;
        }
        if (forceRestart)
            Project::remove(video);
        startFiles({video});
        return;
    }
    m_queueTimer->stop();
    if (forceRestart) {
        Project::remove(video);
        startFiles({video});
        return;
    }
    const QString model = modelId.isEmpty() ? Settings::asrModel() : modelId;
    const Project p = Project::load(video, model);
    if (p.complete) {
        m_currentFile = video;
        m_workspace->openResult(p);
        m_pages->setCurrentWidget(m_workspace);
        return;
    }
    // 未完成的历史记录：加入任务并从断点续跑
    m_tasks.append({video, TaskItem::Queued});
    syncTasksToUi();
    startNextInQueue();
}

void MainWindow::startNextInQueue()
{
    if (m_pipeline->isRunning())
        return;
    while (true) {
        int nextIdx = -1;
        for (int i = 0; i < m_tasks.size(); ++i) {
            if (m_tasks[i].status == TaskItem::Queued) {
                nextIdx = i;
                break;
            }
        }
        if (nextIdx < 0) {
            m_activeTask = -1;
            m_batch = false;
            syncTasksToUi();
            return;
        }
        const QString path = m_tasks[nextIdx].path;
        const QString curModel = Settings::asrModel();
        if (m_batch && Project::load(path, curModel).complete) {
            m_tasks[nextIdx].modelId = curModel;
            m_tasks[nextIdx].status = TaskItem::Done;
            m_tasks[nextIdx].detail = tr("已处理过（自动跳过）");
            continue;
        }
        m_activeTask = nextIdx;
        m_activeStage = tr("准备中…");
        m_tasks[nextIdx].modelId = curModel;
        m_tasks[nextIdx].status = TaskItem::Running;
        m_tasks[nextIdx].stage = m_activeStage;
        m_tasks[nextIdx].progress = 0;
        syncTasksToUi();
        if (!startFile(path, true)) {
            m_tasks[nextIdx].status = TaskItem::Canceled;
            m_tasks[nextIdx].detail = tr("未开始");
            m_activeTask = -1;
            syncTasksToUi();
        }
        return;
    }
}

void MainWindow::importSubtitles()
{
    if (m_pipeline->isRunning())
        return;
    m_queueTimer->stop();
    const QString srt = QFileDialog::getOpenFileName(this, tr("导入字幕"), QString(), tr("SRT 字幕 (*.srt)"));
    if (srt.isEmpty())
        return;
    QList<Segment> segments;
    QString error;
    if (!SubtitleReader::readFile(srt, &segments, &error)) {
        QMessageBox::warning(this, tr("导入失败"), error);
        return;
    }
    QString video = SubtitleReader::findVideoFor(srt);
    if (video.isEmpty()) {
        video = QFileDialog::getOpenFileName(this, tr("选择这份字幕对应的视频"), QFileInfo(srt).absolutePath(),
                                             tr("视频或音频 (*.mp4 *.mkv *.mov *.avi *.webm *.flv *.ts *.m4v *.mp3 *.m4a *.wav);;所有文件 (*)"));
        if (video.isEmpty())
            return;
    }
    m_currentFile = video;
    m_workspace->openImported(video, Settings::asrModel(), segments);
    m_pages->setCurrentWidget(m_workspace);
}

bool MainWindow::ensureModel()
{
    const QString id = Settings::asrModel();
    if (ModelManager::isDownloaded(id))
        return true;
    return ModelDownloadDialog(id, this).exec() == QDialog::Accepted;
}

bool MainWindow::ensureApiKey()
{
    const TranslateProvider p = Settings::provider(Settings::providerId());
    if (p.id == QLatin1String("dict"))
        return DictInstallDialog::ensureInstalled(this);
    if (p.id == QLatin1String("local")) {
        if (LocalLlm::findServerExecutable().isEmpty()) {
            QMessageBox::warning(this, tr("未找到 llama-server"),
                                 tr("使用内置本地模型翻译需要 llama-server：\n"
                                    "macOS 请在终端运行：brew install llama.cpp\n"
                                    "Windows 请将 llama-server.exe 放到程序同目录。"));
            return false;
        }
        const QString id = Settings::modelName();
        if (!LocalLlm::isDownloaded(id))
            return LocalLlmDownloadDialog(id, this).exec() == QDialog::Accepted;
        return true;
    }
    if (!p.needsKey || Settings::hasApiKey(p.id))
        return true;
    bool ok = false;
    const QString key = QInputDialog::getText(this, tr("需要 API key"),
                                              tr("翻译使用 %1，请粘贴 API key（保存在本地配置文件，可在设置里更换服务）：").arg(p.label),
                                              QLineEdit::Password, QString(), &ok)
                            .trimmed();
    if (!ok || key.isEmpty())
        return false;
    QString error;
    if (!Settings::setApiKey(p.id, key, &error)) {
        QMessageBox::warning(this, tr("保存 key 失败"), error);
        return false;
    }
    m_drop->refreshSummary();
    m_workspace->applySettings();
    return true;
}

bool MainWindow::startFile(const QString& path, bool fromQueue)
{
    if (m_pipeline->isRunning())
        return false;
    const QString model = Settings::asrModel();
    Project previous = Project::load(path, model);
    if (!fromQueue && previous.complete) {
        m_currentFile = path;
        m_workspace->openResult(previous);
        m_pages->setCurrentWidget(m_workspace);
        return true;
    }
    if (!ensureModel() || !ensureApiKey())
        return false;
    m_currentFile = path;
    PipelineOptions o;
    o.input = path;
    o.modelPath = ModelManager::modelPath(model);
    o.vad = Settings::vadEnabled();
    o.translateAfterAsr = Settings::translateAfterAsr();
    o.translator = Settings::translatorConfig();
    o.review = Settings::reviewEnabled();
    // 上次中途退出：接着做（已识别的区间不再识别，已翻译的行不再翻译）
    o.resumeCovered = previous.covered;
    o.resumeSegments = previous.segments;
    m_workspace->begin(path, model, previous);
    // 如果当前就在首页看队列且是多任务批量，不强行切走；单任务或正在工作台时切到工作台
    if (!m_batch || m_pages->currentWidget() == m_workspace || m_tasks.size() <= 1)
        m_pages->setCurrentWidget(m_workspace);
    m_pipeline->start(o);
    return true;
}

void MainWindow::retranslate(bool forceAll)
{
    if (m_pipeline->isRunning() || !ensureApiKey())
        return;
    QList<Segment> segs = m_workspace->segments();
    if (forceAll) {
        for (Segment& s : segs) {
            s.zh.clear();
            s.zhOriginal.clear();
        }
    }
    m_retranslating = true;
    m_workspace->setRetranslating(true);
    m_pipeline->retranslate(segs, Settings::translatorConfig());
}

void MainWindow::openSettings()
{
    SettingsDialog dialog(this);
    connect(&dialog, &SettingsDialog::checkUpdateRequested, this, &MainWindow::checkUpdatesManual);
    if (dialog.exec() == QDialog::Accepted) {
        m_drop->refreshSummary();
        prepareFurigana();
        m_workspace->applySettings();
    }
}

void MainWindow::prepareFurigana()
{
    if (!Dictionary::instance().isOpen() && Dictionary::isInstalled())
        Dictionary::instance().open(Dictionary::defaultPath());
    // 即使关闭了振假名显示，只要本地已有 IPADIC 就加载 MeCab，供查词栏分词使用
    if (!FuriganaTagger::instance().isLoaded() && Furigana::dictionaryReady()) {
        QString error;
        if (FuriganaTagger::instance().load(Furigana::dictionaryDir(), &error))
            m_workspace->applySettings();
        else
            qWarning("furigana: %s", qPrintable(error));
        return;
    }
    if (!Settings::furigana() || FuriganaTagger::instance().isLoaded() || m_dictDownload)
        return;
    // 字典只有 13 MB：后台静默下载，好了就自动显示振假名；失败下次启动再试
    m_dictDownload = new DictionaryDownloader(this);
    connect(m_dictDownload, &DictionaryDownloader::finished, this, [this](bool ok, const QString& error) {
        m_dictDownload->deleteLater();
        m_dictDownload = nullptr;
        if (ok)
            prepareFurigana();
        else if (!error.isEmpty())
            qWarning("furigana dictionary: %s", qPrintable(error));
    });
    m_dictDownload->start();
}
