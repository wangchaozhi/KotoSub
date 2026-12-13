#include "droppage.h"

#include "core/modelmanager.h"
#include "core/settings.h"
#include "modeldownloaddialog.h"
#include "settingsdialog.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QPainter>
#include <QPalette>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QStyle>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <cmath>

namespace {

QString formatDuration(double seconds)
{
    if (seconds <= 0)
        return {};
    const int s = int(std::round(seconds));
    const int h = s / 3600;
    const int m = (s % 3600) / 60;
    const int r = s % 60;
    return h > 0 ? QStringLiteral("%1:%2:%3").arg(h).arg(m, 2, 10, QLatin1Char('0')).arg(r, 2, 10, QLatin1Char('0'))
                 : QStringLiteral("%1:%2").arg(m, 2, 10, QLatin1Char('0')).arg(r, 2, 10, QLatin1Char('0'));
}

QString formatRelativeTime(const QDateTime& dt)
{
    if (!dt.isValid())
        return {};
    const QDate today = QDate::currentDate();
    if (dt.date() == today)
        return QObject::tr("今天 %1").arg(dt.toString(QStringLiteral("HH:mm")));
    if (dt.date() == today.addDays(-1))
        return QObject::tr("昨天 %1").arg(dt.toString(QStringLiteral("HH:mm")));
    if (dt.date().year() == today.year())
        return dt.toString(QStringLiteral("M月d日 HH:mm"));
    return dt.toString(QStringLiteral("yyyy/M/d"));
}

QLabel* makeBadge(const QString& text, const QString& bgRgba, const QString& fgColor, QWidget* parent)
{
    auto* l = new QLabel(text, parent);
    l->setStyleSheet(QStringLiteral("QLabel { background: %1; color: %2; border-radius: 4px; "
                                    "padding: 1px 6px; font-size: 11px; font-weight: 500; }")
                         .arg(bgRgba, fgColor));
    return l;
}

// 绘制 2x 高分矢量图标（跟随当前主题文字色）
QIcon makeClockIcon(const QColor& color)
{
    QPixmap pm(36, 36);
    pm.setDevicePixelRatio(2.0);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    QPen pen(color, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.drawEllipse(QRectF(2.5, 2.5, 13, 13));
    p.drawLine(QPointF(9, 5.5), QPointF(9, 9.2));
    p.drawLine(QPointF(9, 9.2), QPointF(11.8, 10.8));
    return QIcon(pm);
}

QIcon makeQueueIcon(const QColor& color)
{
    QPixmap pm(36, 36);
    pm.setDevicePixelRatio(2.0);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    QPen pen(color, 1.6, Qt::SolidLine, Qt::RoundCap);
    p.setPen(pen);
    for (qreal y : {4.5, 9.0, 13.5}) {
        p.drawPoint(QPointF(3.2, y));
        p.drawLine(QPointF(6.2, y), QPointF(15.2, y));
    }
    return QIcon(pm);
}

} // namespace

DropPage::DropPage(QWidget* parent)
    : QWidget(parent)
{
    // 1. 右下角两个独立图标按钮（历史记录、任务队列）
    const QColor iconColor = palette().color(QPalette::WindowText);
    auto makeIconBtn = [&](const QIcon& icon, const QString& tip) {
        auto* b = new QToolButton(this);
        b->setIcon(icon);
        b->setIconSize(QSize(18, 18));
        b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        b->setAutoRaise(true);
        b->setCursor(Qt::PointingHandCursor);
        b->setToolTip(tip);
        b->setStyleSheet(QStringLiteral(
            "QToolButton { padding: 4px 8px; border-radius: 6px; }"
            "QToolButton:hover { background: rgba(128, 128, 128, 0.16); }"));
        return b;
    };
    m_historyBtn = makeIconBtn(makeClockIcon(iconColor), tr("历史记录"));
    m_queueBtn = makeIconBtn(makeQueueIcon(iconColor), tr("任务队列"));
    connect(m_historyBtn, &QToolButton::clicked, this, &DropPage::openHistoryDialog);
    connect(m_queueBtn, &QToolButton::clicked, this, &DropPage::openQueueDialog);

    // 2. 正在后台处理任务时的快捷条
    m_activeBanner = new QFrame(this);
    m_activeBanner->setObjectName(QStringLiteral("activeBanner"));
    m_activeBanner->setStyleSheet(QStringLiteral(
        "#activeBanner { background: rgba(59, 130, 246, 0.12); border: 1px solid rgba(59, 130, 246, 0.35); border-radius: 8px; }"));
    m_activeText = new QLabel(m_activeBanner);
    m_activeBar = new QProgressBar(m_activeBanner);
    m_activeBar->setRange(0, 1000);
    m_activeBar->setTextVisible(false);
    m_activeBar->setFixedWidth(130);
    m_activeBar->setFixedHeight(8);
    auto* backToWs = new QPushButton(tr("回到工作台"), m_activeBanner);
    connect(backToWs, &QPushButton::clicked, this, &DropPage::returnToWorkspaceRequested);
    auto* ab = new QHBoxLayout(m_activeBanner);
    ab->setContentsMargins(12, 6, 12, 6);
    ab->setSpacing(10);
    ab->addWidget(m_activeText, 1);
    ab->addWidget(m_activeBar);
    ab->addWidget(backToWs);
    m_activeBanner->hide();

    // 3. 首页主体：保持原本清爽的大拖放区
    m_zone = new QWidget(this);
    m_zone->setObjectName(QStringLiteral("dropZone"));
    m_zone->setAttribute(Qt::WA_StyledBackground);

    auto* title = new QLabel(tr("把日语视频拖到这里"), m_zone);
    QFont f = title->font();
    f.setPointSizeF(f.pointSizeF() * 1.8);
    f.setBold(true);
    title->setFont(f);
    title->setAlignment(Qt::AlignCenter);

    auto* sub = new QLabel(tr("自动识别日语、断句并翻译成中文，生成中日双语字幕（支持多选排队）"), m_zone);
    sub->setAlignment(Qt::AlignCenter);
    sub->setForegroundRole(QPalette::PlaceholderText);

    auto* choose = new QPushButton(tr("选择视频…"), m_zone);
    choose->setDefault(true);
    choose->setMinimumWidth(140);
    connect(choose, &QPushButton::clicked, this, &DropPage::chooseFileRequested);

    auto* importBtn = new QPushButton(tr("导入字幕…"), m_zone);
    connect(importBtn, &QPushButton::clicked, this, &DropPage::importSubtitlesRequested);

    auto* btnRow = new QHBoxLayout;
    btnRow->setSpacing(10);
    btnRow->addStretch();
    btnRow->addWidget(choose);
    btnRow->addWidget(importBtn);
    btnRow->addStretch();

    auto* zoneLayout = new QVBoxLayout(m_zone);
    zoneLayout->addStretch();
    zoneLayout->addWidget(title);
    zoneLayout->addSpacing(6);
    zoneLayout->addWidget(sub);
    zoneLayout->addSpacing(18);
    zoneLayout->addLayout(btnRow);
    zoneLayout->addStretch();

    // 4. 独立的「历史记录」窗口
    m_historyDialog = new QDialog(this);
    m_historyDialog->setWindowTitle(tr("历史记录"));
    m_historyDialog->resize(680, 500);

    m_search = new QLineEdit(m_historyDialog);
    m_search->setPlaceholderText(tr("搜索历史视频文件名…"));
    m_search->setClearButtonEnabled(true);
    auto* searchDebounce = new QTimer(this);
    searchDebounce->setSingleShot(true);
    searchDebounce->setInterval(150);
    connect(searchDebounce, &QTimer::timeout, this, &DropPage::rebuildHistoryList);
    connect(m_search, &QLineEdit::textChanged, searchDebounce, qOverload<>(&QTimer::start));

    m_filterGroup = new QButtonGroup(this);
    auto makeFilter = [&](const QString& label, int id) {
        auto* b = new QPushButton(label, m_historyDialog);
        b->setCheckable(true);
        b->setChecked(id == 0);
        m_filterGroup->addButton(b, id);
        return b;
    };
    auto* fAll = makeFilter(tr("全部"), 0);
    auto* fDone = makeFilter(tr("已完成"), 1);
    auto* fPart = makeFilter(tr("未完成"), 2);
    connect(m_filterGroup, &QButtonGroup::idClicked, this, [this](int id) {
        m_filterMode = id;
        rebuildHistoryList();
    });

    m_historyCount = new QLabel(m_historyDialog);
    m_historyCount->setForegroundRole(QPalette::PlaceholderText);

    m_batchToggle = new QPushButton(tr("批量管理"), m_historyDialog);
    m_batchToggle->setCheckable(true);
    connect(m_batchToggle, &QPushButton::toggled, this, [this](bool on) {
        m_batchSelectMode = on;
        m_checkedFiles.clear();
        m_batchBar->setVisible(on);
        rebuildHistoryList();
    });

    auto* hTop = new QHBoxLayout;
    hTop->setContentsMargins(0, 0, 0, 0);
    hTop->setSpacing(6);
    hTop->addWidget(m_search, 1);
    hTop->addWidget(fAll);
    hTop->addWidget(fDone);
    hTop->addWidget(fPart);
    hTop->addSpacing(4);
    hTop->addWidget(m_historyCount);
    hTop->addWidget(m_batchToggle);

    m_historyList = new QListWidget(m_historyDialog);
    m_historyList->setFrameShape(QFrame::NoFrame);
    m_historyList->setSpacing(5);
    m_historyList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_historyList->setFocusPolicy(Qt::NoFocus);
    m_historyList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_historyList->setStyleSheet(QStringLiteral(
        "QListWidget { background: transparent; outline: none; }"
        "QListWidget::item { background: transparent; border-radius: 8px; }"
        "QListWidget::item:hover { background: transparent; }"
        "QListWidget::item:selected { background: rgba(59, 130, 246, 0.14); border-radius: 8px; }"));
    connect(m_historyList, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        const QString video = item->data(Qt::UserRole).toString();
        const QString model = item->data(Qt::UserRole + 1).toString();
        if (!video.isEmpty()) {
            m_historyDialog->hide();
            emit openHistoryRequested(video, model, false);
        }
    });
    m_historyList->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_historyList, &QListWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        QListWidgetItem* item = m_historyList->itemAt(pos);
        if (!item)
            return;
        const QString video = item->data(Qt::UserRole).toString();
        const QString model = item->data(Qt::UserRole + 1).toString();
        const QString projFile = item->data(Qt::UserRole + 2).toString();
        const bool complete = item->data(Qt::UserRole + 3).toBool();
        if (video.isEmpty())
            return;

        QMenu menu(m_historyDialog);
        menu.addAction(complete ? tr("打开结果") : tr("继续处理"), this, [this, video, model] {
            m_historyDialog->hide();
            emit openHistoryRequested(video, model, false);
        });
        menu.addAction(tr("重新处理（清除旧进度）"), this, [this, video, model] {
            m_historyDialog->hide();
            emit openHistoryRequested(video, model, true);
        });
        if (QFileInfo::exists(video))
            menu.addAction(tr("在文件管理器中显示视频"), this, [this, video] { revealInFileManager(video); });
        menu.addSeparator();
        menu.addAction(tr("删除历史记录"), this, [this, projFile] {
            Project::removeFile(projFile);
            refreshHistory();
        });
        menu.exec(m_historyList->viewport()->mapToGlobal(pos));
    });

    auto* hFoot = new QLabel(tr("双击任意记录可直接打开或续跑，右键或点 ⋯ 查看更多操作"), m_historyDialog);
    hFoot->setForegroundRole(QPalette::PlaceholderText);

    // 批量操作底栏（点「批量管理」后出现）
    m_batchBar = new QFrame(m_historyDialog);
    m_batchBar->setObjectName(QStringLiteral("batchBar"));
    m_batchBar->setStyleSheet(QStringLiteral(
        "#batchBar { background: rgba(128, 128, 128, 0.10); border-radius: 8px; }"));
    m_selectAllBox = new QCheckBox(tr("全选"), m_batchBar);
    connect(m_selectAllBox, &QCheckBox::clicked, this, [this](bool checked) {
        m_checkedFiles.clear();
        if (checked) {
            for (int i = 0; i < m_historyList->count(); ++i) {
                const QString pf = m_historyList->item(i)->data(Qt::UserRole + 2).toString();
                if (!pf.isEmpty())
                    m_checkedFiles.insert(pf);
            }
        }
        rebuildHistoryList();
    });
    m_selectedCount = new QLabel(m_batchBar);
    m_selectedCount->setForegroundRole(QPalette::PlaceholderText);
    m_batchRunBtn = new QPushButton(tr("批量加入队列"), m_batchBar);
    m_batchRunBtn->setToolTip(tr("将选中的视频加入任务队列（未完成的续跑，已完成的重新处理）"));
    connect(m_batchRunBtn, &QPushButton::clicked, this, [this] {
        QStringList videos;
        for (const ProjectSummary& s : m_history) {
            if (m_checkedFiles.contains(s.projectFile) && s.videoExists)
                videos << s.video;
        }
        if (videos.isEmpty()) {
            QMessageBox::information(m_historyDialog, tr("无法加入队列"), tr("选中的记录中没有可用的原视频文件。"));
            return;
        }
        m_batchToggle->setChecked(false);
        m_historyDialog->hide();
        emit batchQueueRequested(videos, false);
    });
    m_batchDelBtn = new QPushButton(tr("批量删除记录"), m_batchBar);
    connect(m_batchDelBtn, &QPushButton::clicked, this, [this] {
        if (m_checkedFiles.isEmpty())
            return;
        if (QMessageBox::question(m_historyDialog, tr("批量删除历史记录"),
                                  tr("确定要删除选中的 %1 条历史记录吗？（仅删除字幕缓存记录，不会删除原视频文件）")
                                      .arg(m_checkedFiles.size()))
            != QMessageBox::Yes)
            return;
        for (const QString& pf : std::as_const(m_checkedFiles))
            Project::removeFile(pf);
        m_checkedFiles.clear();
        refreshHistory();
    });
    auto* bbl = new QHBoxLayout(m_batchBar);
    bbl->setContentsMargins(10, 6, 10, 6);
    bbl->setSpacing(8);
    bbl->addWidget(m_selectAllBox);
    bbl->addWidget(m_selectedCount, 1);
    bbl->addWidget(m_batchRunBtn);
    bbl->addWidget(m_batchDelBtn);
    m_batchBar->hide();

    auto* hl = new QVBoxLayout(m_historyDialog);
    hl->setContentsMargins(16, 14, 16, 12);
    hl->setSpacing(10);
    hl->addLayout(hTop);
    hl->addWidget(m_historyList, 1);
    hl->addWidget(m_batchBar);
    hl->addWidget(hFoot);

    // 5. 独立的「任务队列」窗口
    m_queueDialog = new QDialog(this);
    m_queueDialog->setWindowTitle(tr("任务队列"));
    m_queueDialog->resize(620, 440);

    m_queueSummary = new QLabel(m_queueDialog);
    m_queueSummary->setForegroundRole(QPalette::PlaceholderText);
    auto* addMore = new QPushButton(tr("添加视频…"), m_queueDialog);
    addMore->setDefault(true);
    connect(addMore, &QPushButton::clicked, this, &DropPage::chooseFileRequested);
    m_clearFinishedBtn = new QPushButton(tr("清空已结束"), m_queueDialog);
    connect(m_clearFinishedBtn, &QPushButton::clicked, this, &DropPage::clearFinishedTasksRequested);
    m_clearQueuedBtn = new QPushButton(tr("清空排队"), m_queueDialog);
    connect(m_clearQueuedBtn, &QPushButton::clicked, this, &DropPage::clearQueuedTasksRequested);

    auto* qTop = new QHBoxLayout;
    qTop->setContentsMargins(0, 0, 0, 0);
    qTop->setSpacing(6);
    qTop->addWidget(m_queueSummary, 1);
    qTop->addWidget(m_clearQueuedBtn);
    qTop->addWidget(m_clearFinishedBtn);
    qTop->addWidget(addMore);

    m_queueEmpty = new QWidget(m_queueDialog);
    auto* qeTitle = new QLabel(tr("当前没有进行中或排队中的任务"), m_queueEmpty);
    qeTitle->setAlignment(Qt::AlignCenter);
    QFont qf = qeTitle->font();
    qf.setBold(true);
    qeTitle->setFont(qf);
    auto* qeSub = new QLabel(tr("可以一次选择多个视频自动依次处理，处理过程中也能随时追加新视频"), m_queueEmpty);
    qeSub->setAlignment(Qt::AlignCenter);
    qeSub->setForegroundRole(QPalette::PlaceholderText);
    auto* qeBtn = new QPushButton(tr("添加视频到队列…"), m_queueEmpty);
    connect(qeBtn, &QPushButton::clicked, this, &DropPage::chooseFileRequested);
    auto* qel = new QVBoxLayout(m_queueEmpty);
    qel->addStretch();
    qel->addWidget(qeTitle);
    qel->addSpacing(4);
    qel->addWidget(qeSub);
    qel->addSpacing(14);
    qel->addWidget(qeBtn, 0, Qt::AlignCenter);
    qel->addStretch();

    m_queueList = new QListWidget(m_queueDialog);
    m_queueList->setFrameShape(QFrame::NoFrame);
    m_queueList->setSpacing(5);
    m_queueList->setSelectionMode(QAbstractItemView::NoSelection);
    m_queueList->setFocusPolicy(Qt::NoFocus);
    m_queueList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_queueList->setStyleSheet(QStringLiteral(
        "QListWidget { background: transparent; outline: none; }"
        "QListWidget::item { background: transparent; }"));

    auto* ql = new QVBoxLayout(m_queueDialog);
    ql->setContentsMargins(16, 14, 16, 14);
    ql->setSpacing(10);
    ql->addLayout(qTop);
    ql->addWidget(m_queueEmpty, 1);
    ql->addWidget(m_queueList, 1);

    // 6. 底部状态行（左下角直接下拉切换识别模型和翻译服务，右下角放历史、队列图标与设置）
    auto* asrLbl = new QLabel(tr("识别"), this);
    asrLbl->setForegroundRole(QPalette::PlaceholderText);
    m_asrCombo = new QComboBox(this);
    m_asrCombo->setToolTip(tr("切换语音识别模型"));
    connect(m_asrCombo, &QComboBox::activated, this, [this](int index) {
        const QString id = m_asrCombo->itemData(index).toString();
        if (id.isEmpty())
            return;
        if (!ModelManager::isDownloaded(id)) {
            ModelDownloadDialog dlg(id, this);
            if (dlg.exec() != QDialog::Accepted) {
                refreshSummary();
                return;
            }
        }
        Settings::setAsrModel(id);
        refreshSummary();
        emit modelSettingsChanged();
    });

    auto* provLbl = new QLabel(tr("翻译"), this);
    provLbl->setForegroundRole(QPalette::PlaceholderText);
    m_providerCombo = new QComboBox(this);
    m_providerCombo->setToolTip(tr("切换翻译服务"));
    connect(m_providerCombo, &QComboBox::currentIndexChanged, this, [this] {
        const QString id = m_providerCombo->currentData().toString();
        if (id.isEmpty())
            return;
        const TranslateProvider p = Settings::provider(id);
        if (p.needsKey && !Settings::hasApiKey(id)) {
            ApiKeyDialog dlg(id, this);
            if (dlg.exec() != QDialog::Accepted) {
                refreshSummary(); // 取消时恢复原来的选中项
                return;
            }
            Settings::setProviderId(id);
            refreshSummary();
            emit modelSettingsChanged();
            return;
        }
        Settings::setProviderId(id);
        emit modelSettingsChanged();
    });

    auto* settings = new QPushButton(tr("设置"), this);
    settings->setFlat(true);
    connect(settings, &QPushButton::clicked, this, &DropPage::settingsRequested);

    m_update = new QLabel(this);
    m_update->setOpenExternalLinks(true);
    m_update->hide();
    auto* bottom = new QHBoxLayout;
    bottom->setSpacing(6);
    bottom->addWidget(asrLbl);
    bottom->addWidget(m_asrCombo);
    bottom->addSpacing(8);
    bottom->addWidget(provLbl);
    bottom->addWidget(m_providerCombo);
    bottom->addStretch(1);
    bottom->addWidget(m_update);
    bottom->addWidget(m_historyBtn);
    bottom->addWidget(m_queueBtn);
    bottom->addWidget(settings);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(24, 24, 24, 12);
    layout->setSpacing(10);
    layout->addWidget(m_activeBanner);
    layout->addWidget(m_zone, 1);
    layout->addLayout(bottom);

    setHighlighted(false);
    refreshSummary();
    refreshHistory();
    rebuildTaskList();
}

void DropPage::showDialogCentered(QDialog* dlg)
{
    if (!dlg->isVisible()) {
        if (QWidget* win = window()) {
            const QRect g = win->geometry();
            dlg->move(g.center() - QPoint(dlg->width() / 2, dlg->height() / 2));
        }
        dlg->show();
    }
    dlg->raise();
    dlg->activateWindow();
}

void DropPage::openHistoryDialog()
{
    refreshHistory();
    showDialogCentered(m_historyDialog);
}

void DropPage::openQueueDialog()
{
    showDialogCentered(m_queueDialog);
}

void DropPage::setHighlighted(bool on)
{
    m_zone->setStyleSheet(on ? QStringLiteral("#dropZone { border: 2px dashed palette(highlight); border-radius: 16px;"
                                              " background: palette(alternate-base); }")
                             : QStringLiteral("#dropZone { border: 2px dashed palette(mid); border-radius: 16px; }"));
}

void DropPage::showUpdate(const QString& version, const QString& url)
{
    m_update->setText(tr("<a href=\"%1\">发现新版本 %2，点此下载</a>").arg(url.toHtmlEscaped(), version.toHtmlEscaped()));
    m_update->show();
}

void DropPage::refreshSummary()
{
    const QSignalBlocker b1(m_asrCombo);
    m_asrCombo->clear();
    for (const ModelInfo& m : ModelManager::models()) {
        const bool ok = ModelManager::isDownloaded(m.id);
        const QString text = ok ? m.id : tr("%1（未下载）").arg(m.id);
        m_asrCombo->addItem(text, m.id);
        m_asrCombo->setItemData(m_asrCombo->count() - 1, m.description, Qt::ToolTipRole);
    }
    const QString curAsr = Settings::asrModel();
    const int asrIdx = m_asrCombo->findData(curAsr);
    if (asrIdx >= 0)
        m_asrCombo->setCurrentIndex(asrIdx);
    m_asrCombo->setToolTip(ModelManager::find(curAsr).description);

    const QSignalBlocker b2(m_providerCombo);
    m_providerCombo->clear();
    // 优先级：本地词典直译（开箱即用）→ 已配置好 key 的云端服务 → 其他离线服务 → 未配置 key 的云端服务
    QList<TranslateProvider> ordered = Settings::providers();
    auto tier = [](const TranslateProvider& p) {
        if (p.id == QLatin1String("dict"))
            return 0;
        if (p.needsKey && Settings::hasApiKey(p.id))
            return 1;
        if (!p.needsKey)
            return 2;
        return 3;
    };
    std::stable_sort(ordered.begin(), ordered.end(), [&](const TranslateProvider& a, const TranslateProvider& b) {
        return tier(a) < tier(b);
    });
    for (const TranslateProvider& p : ordered) {
        QString label = p.label;
        if (p.needsKey && !Settings::hasApiKey(p.id))
            label += tr("（未设置 key）");
        m_providerCombo->addItem(label, p.id);
    }
    const int provIdx = m_providerCombo->findData(Settings::providerId());
    if (provIdx >= 0)
        m_providerCombo->setCurrentIndex(provIdx);
}

void DropPage::refreshHistory()
{
    const int gen = ++m_historyGen;
    QPointer<DropPage> guard(this);
    auto* worker = QThread::create([guard, gen] {
        const QList<ProjectSummary> items = Project::listAll();
        QMetaObject::invokeMethod(
            guard,
            [guard, gen, items] {
                if (!guard || guard->m_historyGen != gen)
                    return;
                guard->m_history = items;
                guard->rebuildHistoryList();
            },
            Qt::QueuedConnection);
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void DropPage::setTasks(const QList<TaskItem>& tasks)
{
    m_tasks = tasks;
    rebuildTaskList();
}

void DropPage::updateActiveTask(const QString& stage, double progress)
{
    for (TaskItem& t : m_tasks) {
        if (t.status == TaskItem::Running) {
            t.stage = stage;
            t.progress = progress;
            const int pct = qBound(0, int(std::round(progress * 100)), 100);
            m_activeText->setText(tr("正在处理 %1 · %2 %3%").arg(QFileInfo(t.path).fileName(), stage).arg(pct));
            m_activeBar->setValue(qBound(0, int(std::round(progress * 1000)), 1000));
            if (m_runningStageLabel)
                m_runningStageLabel->setText(QStringLiteral("%1 %2%").arg(stage).arg(pct));
            if (m_runningRowBar)
                m_runningRowBar->setValue(qBound(0, int(std::round(progress * 1000)), 1000));
            break;
        }
    }
}

void DropPage::showQueueTab()
{
    openQueueDialog();
}

void DropPage::rebuildHistoryList()
{
    m_historyList->clear();
    const QString keyword = m_search->text().trimmed().toLower();
    int shown = 0;

    for (const ProjectSummary& s : m_history) {
        if (m_filterMode == 1 && !s.complete)
            continue;
        if (m_filterMode == 2 && s.complete)
            continue;
        const QFileInfo fi(s.video);
        const QString name = fi.fileName();
        if (!keyword.isEmpty() && !name.toLower().contains(keyword) && !s.video.toLower().contains(keyword))
            continue;

        ++shown;
        auto* item = new QListWidgetItem(m_historyList);
        item->setData(Qt::UserRole, s.video);
        item->setData(Qt::UserRole + 1, s.model);
        item->setData(Qt::UserRole + 2, s.projectFile);
        item->setData(Qt::UserRole + 3, s.complete);

        auto* row = new QFrame(m_historyList);
        row->setObjectName(QStringLiteral("histRow"));
        row->setStyleSheet(QStringLiteral(
            "#histRow { background: rgba(128, 128, 128, 0.08); border-radius: 8px; }"
            "#histRow:hover { background: rgba(128, 128, 128, 0.14); }"));

        auto* nameLabel = new QLabel(row);
        QFont nf = nameLabel->font();
        nf.setBold(true);
        nameLabel->setFont(nf);
        nameLabel->setText(QFontMetrics(nf).elidedText(name, Qt::ElideRight, 380));
        nameLabel->setToolTip(name);
        if (!s.videoExists)
            nameLabel->setForegroundRole(QPalette::PlaceholderText);

        QLabel* badge = nullptr;
        if (s.complete) {
            badge = makeBadge(tr("已完成"), QStringLiteral("rgba(34, 197, 94, 0.18)"), QStringLiteral("#15803d"), row);
        } else {
            const int pct = s.duration > 0 ? qBound(0, int(std::round(100.0 * s.coveredSeconds / s.duration)), 99) : 0;
            badge = makeBadge(tr("未完成 %1%").arg(pct), QStringLiteral("rgba(245, 158, 11, 0.2)"), QStringLiteral("#b45309"), row);
        }

        auto* topLine = new QHBoxLayout;
        topLine->setContentsMargins(0, 0, 0, 0);
        topLine->setSpacing(8);
        topLine->addWidget(nameLabel);
        topLine->addWidget(badge);
        if (!s.videoExists)
            topLine->addWidget(makeBadge(tr("原文件不存在"), QStringLiteral("rgba(128, 128, 128, 0.2)"), QStringLiteral("gray"), row));
        topLine->addStretch();

        QStringList meta;
        if (s.segmentCount > 0)
            meta << tr("%1 行").arg(s.segmentCount);
        if (const QString dur = formatDuration(s.duration); !dur.isEmpty())
            meta << dur;
        if (!s.model.isEmpty())
            meta << s.model;
        meta << fi.dir().dirName();
        if (const QString created = formatRelativeTime(s.createdAt); !created.isEmpty())
            meta << tr("创建 %1").arg(created);

        auto* subLabel = new QLabel(meta.join(QStringLiteral(" · ")), row);
        subLabel->setForegroundRole(QPalette::PlaceholderText);
        subLabel->setToolTip(tr("%1\n创建时间：%2\n最近更新：%3")
                                 .arg(s.video,
                                      s.createdAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                                      s.updatedAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))));

        auto* left = new QVBoxLayout;
        left->setContentsMargins(0, 0, 0, 0);
        left->setSpacing(3);
        left->addLayout(topLine);
        left->addWidget(subLabel);

        auto* openBtn = new QPushButton(s.complete ? tr("打开") : tr("继续"), row);
        openBtn->setEnabled(s.videoExists);
        connect(openBtn, &QPushButton::clicked, this, [this, video = s.video, model = s.model] {
            m_historyDialog->hide();
            emit openHistoryRequested(video, model, false);
        });

        auto* moreBtn = new QPushButton(QStringLiteral("⋯"), row);
        moreBtn->setFlat(true);
        moreBtn->setFixedWidth(28);
        moreBtn->setToolTip(tr("更多操作"));
        connect(moreBtn, &QPushButton::clicked, this, [this, moreBtn, s] {
            QMenu menu(m_historyDialog);
            if (s.videoExists) {
                menu.addAction(s.complete ? tr("打开结果") : tr("继续处理"), this, [this, s] {
                    m_historyDialog->hide();
                    emit openHistoryRequested(s.video, s.model, false);
                });
                menu.addAction(tr("重新处理（清除旧进度）"), this, [this, s] {
                    m_historyDialog->hide();
                    emit openHistoryRequested(s.video, s.model, true);
                });
                menu.addAction(tr("在文件管理器中显示视频"), this, [this, s] { revealInFileManager(s.video); });
                menu.addSeparator();
            }
            menu.addAction(tr("删除历史记录"), this, [this, s] {
                Project::removeFile(s.projectFile);
                refreshHistory();
            });
            menu.exec(moreBtn->mapToGlobal(QPoint(0, moreBtn->height())));
        });

        auto* rl = new QHBoxLayout(row);
        rl->setContentsMargins(12, 8, 10, 8);
        rl->setSpacing(8);
        if (m_batchSelectMode) {
            auto* cb = new QCheckBox(row);
            cb->setChecked(m_checkedFiles.contains(s.projectFile));
            connect(cb, &QCheckBox::toggled, this, [this, pf = s.projectFile](bool on) {
                if (on)
                    m_checkedFiles.insert(pf);
                else
                    m_checkedFiles.remove(pf);
                updateBatchBar();
            });
            rl->addWidget(cb);
        }
        rl->addLayout(left, 1);
        if (!m_batchSelectMode) {
            rl->addWidget(openBtn);
            rl->addWidget(moreBtn);
        } else {
            openBtn->hide();
            moreBtn->hide();
        }

        item->setSizeHint(QSize(0, row->sizeHint().height() + 2));
        m_historyList->addItem(item);
        m_historyList->setItemWidget(item, row);
    }

    m_historyCount->setText(tr("共 %1 条").arg(shown));
    m_historyDialog->setWindowTitle(m_history.isEmpty() ? tr("历史记录") : tr("历史记录（%1）").arg(m_history.size()));
    m_historyBtn->setText(m_history.isEmpty() ? QString() : QString::number(m_history.size()));

    if (shown == 0) {
        auto* empty = new QListWidgetItem(
            m_history.isEmpty() ? tr("还没有处理过的视频，拖入视频即可开始") : tr("没有匹配的历史记录"), m_historyList);
        empty->setFlags(Qt::NoItemFlags);
        empty->setTextAlignment(Qt::AlignCenter);
    }
    updateBatchBar();
}

void DropPage::updateBatchBar()
{
    int visibleTotal = 0, visibleChecked = 0;
    for (int i = 0; i < m_historyList->count(); ++i) {
        const QString pf = m_historyList->item(i)->data(Qt::UserRole + 2).toString();
        if (pf.isEmpty())
            continue;
        ++visibleTotal;
        if (m_checkedFiles.contains(pf))
            ++visibleChecked;
    }
    m_selectAllBox->setChecked(visibleTotal > 0 && visibleChecked == visibleTotal);
    m_selectedCount->setText(tr("已选 %1 项").arg(m_checkedFiles.size()));
    m_batchRunBtn->setEnabled(!m_checkedFiles.isEmpty());
    m_batchDelBtn->setEnabled(!m_checkedFiles.isEmpty());
}

void DropPage::rebuildTaskList()
{
    m_queueList->clear();
    m_runningStageLabel = nullptr;
    m_runningRowBar = nullptr;

    int running = 0, queued = 0, finished = 0;
    const TaskItem* activeTask = nullptr;
    for (const TaskItem& t : m_tasks) {
        if (t.status == TaskItem::Running) {
            ++running;
            activeTask = &t;
        } else if (t.status == TaskItem::Queued) {
            ++queued;
        } else {
            ++finished;
        }
    }

    if (activeTask) {
        const int pct = qBound(0, int(std::round(activeTask->progress * 100)), 100);
        m_activeText->setText(tr("正在处理 %1 · %2 %3%")
                                  .arg(QFileInfo(activeTask->path).fileName(), activeTask->stage)
                                  .arg(pct));
        m_activeBar->setValue(qBound(0, int(std::round(activeTask->progress * 1000)), 1000));
        m_activeBanner->show();
    } else {
        m_activeBanner->hide();
    }

    const int activeCount = running + queued;
    m_queueDialog->setWindowTitle(activeCount > 0 ? tr("任务队列（%1）").arg(activeCount) : tr("任务队列"));
    m_queueBtn->setText(activeCount > 0 ? QString::number(activeCount) : QString());
    m_queueSummary->setText(tr("进行中 %1 · 排队 %2 · 已结束 %3").arg(running).arg(queued).arg(finished));
    m_clearFinishedBtn->setEnabled(finished > 0);
    m_clearQueuedBtn->setEnabled(queued > 0);

    const bool empty = m_tasks.isEmpty();
    m_queueEmpty->setVisible(empty);
    m_queueList->setVisible(!empty);
    if (empty)
        return;

    int queueRank = 0;
    for (int i = 0; i < m_tasks.size(); ++i) {
        const TaskItem& t = m_tasks[i];
        auto* item = new QListWidgetItem(m_queueList);
        auto* row = new QFrame(m_queueList);
        row->setObjectName(QStringLiteral("taskRow"));
        row->setStyleSheet(t.status == TaskItem::Running
                               ? QStringLiteral("#taskRow { background: rgba(59, 130, 246, 0.12); border: 1px solid rgba(59, 130, 246, 0.3); border-radius: 8px; }")
                               : QStringLiteral("#taskRow { background: rgba(128, 128, 128, 0.08); border-radius: 8px; }"));

        const QFileInfo fi(t.path);
        auto* nameLabel = new QLabel(fi.fileName(), row);
        QFont nf = nameLabel->font();
        nf.setBold(true);
        nameLabel->setFont(nf);
        nameLabel->setToolTip(t.path);

        QLabel* badge = nullptr;
        switch (t.status) {
        case TaskItem::Running:
            badge = makeBadge(tr("处理中"), QStringLiteral("rgba(59, 130, 246, 0.22)"), QStringLiteral("#1d4ed8"), row);
            break;
        case TaskItem::Queued:
            badge = makeBadge(tr("排队 #%1").arg(++queueRank), QStringLiteral("rgba(128, 128, 128, 0.2)"), QStringLiteral("gray"), row);
            break;
        case TaskItem::Done:
            badge = makeBadge(tr("已完成"), QStringLiteral("rgba(34, 197, 94, 0.18)"), QStringLiteral("#15803d"), row);
            break;
        case TaskItem::Failed:
            badge = makeBadge(tr("失败"), QStringLiteral("rgba(239, 68, 68, 0.2)"), QStringLiteral("#b91c1c"), row);
            break;
        case TaskItem::Canceled:
            badge = makeBadge(tr("已取消"), QStringLiteral("rgba(128, 128, 128, 0.2)"), QStringLiteral("gray"), row);
            break;
        }

        auto* topLine = new QHBoxLayout;
        topLine->setContentsMargins(0, 0, 0, 0);
        topLine->setSpacing(8);
        topLine->addWidget(nameLabel);
        topLine->addWidget(badge);
        topLine->addStretch();
        if (t.createdAt.isValid()) {
            auto* timeLabel = new QLabel(tr("创建 %1").arg(formatRelativeTime(t.createdAt)), row);
            timeLabel->setForegroundRole(QPalette::PlaceholderText);
            timeLabel->setToolTip(t.createdAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
            topLine->addWidget(timeLabel);
        }

        auto* left = new QVBoxLayout;
        left->setContentsMargins(0, 0, 0, 0);
        left->setSpacing(4);
        left->addLayout(topLine);

        if (t.status == TaskItem::Running) {
            const int pct = qBound(0, int(std::round(t.progress * 100)), 100);
            m_runningStageLabel = new QLabel(QStringLiteral("%1 %2%").arg(t.stage).arg(pct), row);
            m_runningStageLabel->setForegroundRole(QPalette::PlaceholderText);
            m_runningRowBar = new QProgressBar(row);
            m_runningRowBar->setRange(0, 1000);
            m_runningRowBar->setValue(qBound(0, int(std::round(t.progress * 1000)), 1000));
            m_runningRowBar->setTextVisible(false);
            m_runningRowBar->setFixedHeight(6);
            auto* pr = new QHBoxLayout;
            pr->setContentsMargins(0, 0, 0, 0);
            pr->setSpacing(8);
            pr->addWidget(m_runningStageLabel);
            pr->addWidget(m_runningRowBar, 1);
            left->addLayout(pr);
        } else {
            const QString sub = t.detail.isEmpty() ? fi.dir().dirName() : t.detail;
            auto* subLabel = new QLabel(sub, row);
            subLabel->setForegroundRole(QPalette::PlaceholderText);
            left->addWidget(subLabel);
        }

        auto* rl = new QHBoxLayout(row);
        rl->setContentsMargins(12, 8, 10, 8);
        rl->setSpacing(6);
        rl->addLayout(left, 1);

        if (t.status == TaskItem::Running) {
            auto* ws = new QPushButton(tr("工作台"), row);
            connect(ws, &QPushButton::clicked, this, [this] {
                m_queueDialog->hide();
                emit returnToWorkspaceRequested();
            });
            auto* cancel = new QPushButton(tr("取消"), row);
            connect(cancel, &QPushButton::clicked, this, &DropPage::cancelActiveTaskRequested);
            rl->addWidget(ws);
            rl->addWidget(cancel);
        } else if (t.status == TaskItem::Queued) {
            auto* topBtn = new QPushButton(tr("置顶"), row);
            connect(topBtn, &QPushButton::clicked, this, [this, i] { emit taskMoveTopRequested(i); });
            auto* rmBtn = new QPushButton(tr("移除"), row);
            connect(rmBtn, &QPushButton::clicked, this, [this, i] { emit taskRemoveRequested(i); });
            rl->addWidget(topBtn);
            rl->addWidget(rmBtn);
        } else if (t.status == TaskItem::Done) {
            auto* openBtn = new QPushButton(tr("打开"), row);
            connect(openBtn, &QPushButton::clicked, this, [this, path = t.path, modelId = t.modelId] {
                m_queueDialog->hide();
                emit openHistoryRequested(path, modelId.isEmpty() ? Settings::asrModel() : modelId, false);
            });
            rl->addWidget(openBtn);
        } else {
            auto* retryBtn = new QPushButton(tr("重试"), row);
            connect(retryBtn, &QPushButton::clicked, this, [this, i] { emit taskRetryRequested(i); });
            auto* rmBtn = new QPushButton(tr("移除"), row);
            connect(rmBtn, &QPushButton::clicked, this, [this, i] { emit taskRemoveRequested(i); });
            rl->addWidget(retryBtn);
            rl->addWidget(rmBtn);
        }

        item->setSizeHint(QSize(0, row->sizeHint().height() + 2));
        m_queueList->addItem(item);
        m_queueList->setItemWidget(item, row);
    }
}

void DropPage::revealInFileManager(const QString& path)
{
#ifdef Q_OS_MACOS
    QProcess::startDetached(QStringLiteral("open"), {QStringLiteral("-R"), path});
#elif defined(Q_OS_WIN)
    QProcess::startDetached(QStringLiteral("explorer"), {QStringLiteral("/select,"), QDir::toNativeSeparators(path)});
#else
    QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
#endif
}
