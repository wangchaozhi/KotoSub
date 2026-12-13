#include "dictpopup.h"

#include "core/settings.h"

#include <QApplication>
#include <QFileDialog>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QTextBrowser>
#include <QVBoxLayout>

DictInstallDialog::DictInstallDialog(QWidget* parent)
    : QDialog(parent)
    , m_installer(new DictionaryInstaller(this))
{
    setWindowTitle(tr("安装本地日中词典"));
    setMinimumWidth(420);
    m_status = new QLabel(tr("准备下载 Jitendex 日中辞典（约 35 MB）…"), this);
    m_bar = new QProgressBar(this);
    m_bar->setRange(0, 0);
    m_cancel = new QPushButton(tr("取消"), this);
    connect(m_cancel, &QPushButton::clicked, this, [this] {
        m_installer->cancel();
        reject();
    });

    auto* row = new QHBoxLayout;
    row->addStretch();
    row->addWidget(m_cancel);
    auto* lay = new QVBoxLayout(this);
    lay->addWidget(m_status);
    lay->addWidget(m_bar);
    lay->addLayout(row);

    connect(m_installer, &DictionaryInstaller::progress, this, [this](qint64 cur, qint64 tot, const QString& stage) {
        m_status->setText(stage);
        if (tot > 0) {
            m_bar->setRange(0, 1000);
            m_bar->setValue(int(cur * 1000 / tot));
        } else {
            m_bar->setRange(0, 0);
        }
    });
    connect(m_installer, &DictionaryInstaller::finished, this, [this](bool ok, const QString& error) {
        if (ok) {
            QString openErr;
            Dictionary::instance().open(Dictionary::defaultPath(), &openErr);
            accept();
        } else if (!error.isEmpty()) {
            QMessageBox::warning(this, tr("安装失败"), error);
            reject();
        } else {
            reject();
        }
    });
}

void DictInstallDialog::startDownload()
{
    m_installer->startDownload();
}

void DictInstallDialog::startImport(const QString& zipPath)
{
    m_status->setText(tr("正在导入本地词典…"));
    m_installer->startImport(zipPath);
}

void DictInstallDialog::reject()
{
    m_installer->cancel();
    QDialog::reject();
}

bool DictInstallDialog::ensureInstalled(QWidget* parent)
{
    if (Dictionary::instance().isOpen())
        return true;
    if (Dictionary::isInstalled() && Dictionary::instance().open(Dictionary::defaultPath()))
        return true;
    DictInstallDialog dlg(parent);
    dlg.startDownload();
    return dlg.exec() == QDialog::Accepted;
}

DictPopup::DictPopup(QWidget* parent)
    : QFrame(parent, Qt::Popup | Qt::FramelessWindowHint)
{
    setFrameShape(QFrame::StyledPanel);
    setFrameShadow(QFrame::Raised);
    setMinimumSize(360, 240);
    setMaximumSize(460, 420);

    m_search = new QLineEdit(this);
    m_search->setPlaceholderText(tr("输入日语词回车查询…"));
    m_search->setClearButtonEnabled(true);
    connect(m_search, &QLineEdit::returnPressed, this, [this] {
        const QString q = m_search->text().trimmed();
        if (!q.isEmpty())
            lookup(q, QString(), QString(), QPoint()); // 原地刷新，不重复上移弹窗
    });

    m_view = new QTextBrowser(this);
    m_view->setOpenLinks(false);
    m_view->setFrameShape(QFrame::NoFrame);

    m_installBar = new QWidget(this);
    auto* dl = new QPushButton(tr("下载日中词典（35 MB）"), m_installBar);
    auto* imp = new QPushButton(tr("导入 Yomitan .zip…"), m_installBar);
    connect(dl, &QPushButton::clicked, this, &DictPopup::installOnline);
    connect(imp, &QPushButton::clicked, this, &DictPopup::importLocal);
    auto* il = new QHBoxLayout(m_installBar);
    il->setContentsMargins(0, 0, 0, 0);
    il->addWidget(dl);
    il->addWidget(imp);
    il->addStretch();

    m_addGlossary = new QPushButton(tr("加入术语表"), this);
    m_addGlossary->setToolTip(tr("将当前词条和第一条中文释义加入翻译术语表"));
    connect(m_addGlossary, &QPushButton::clicked, this, &DictPopup::addToGlossary);
    auto* foot = new QHBoxLayout;
    foot->setContentsMargins(0, 0, 0, 0);
    foot->addStretch();
    foot->addWidget(m_addGlossary);

    auto* lay = new QVBoxLayout(this);
    lay->setContentsMargins(10, 10, 10, 10);
    lay->setSpacing(6);
    lay->addWidget(m_search);
    lay->addWidget(m_view, 1);
    lay->addWidget(m_installBar);
    lay->addLayout(foot);
}

void DictPopup::lookup(const QString& surface, const QString& base, const QString& reading, const QPoint& globalAnchor)
{
    m_lastQuery = surface.trimmed();
    m_lastBase = base.trimmed();
    m_lastReading = reading.trimmed();
    m_firstGloss.clear();

    m_search->setText(m_lastBase.isEmpty() ? m_lastQuery : m_lastBase);

    if (!Dictionary::instance().isOpen() && Dictionary::isInstalled())
        Dictionary::instance().open(Dictionary::defaultPath());

    if (!Dictionary::instance().isOpen()) {
        m_installBar->setVisible(true);
        m_addGlossary->setVisible(false);
        m_view->setHtml(tr("<p>尚未安装本地日中词典。</p>"
                           "<p style='color:gray;'>点击下方按钮下载离线 Jitendex 日中辞典（约 21 万词条，仅需下载一次），"
                           "或导入本地已有的 Yomitan 格式 <code>.zip</code> 词典包。</p>"));
    } else {
        m_installBar->setVisible(false);
        const QList<DictEntry> entries = Dictionary::instance().lookup(m_lastQuery, m_lastBase, m_lastReading);
        renderEntries(m_lastQuery, m_lastBase, m_lastReading, entries);
    }

    adjustSize();
    if (!globalAnchor.isNull()) {
        QPoint p = globalAnchor;
        if (QScreen* scr = QGuiApplication::screenAt(p)) {
            const QRect avail = scr->availableGeometry();
            if (p.x() + width() > avail.right())
                p.setX(qMax(avail.left(), avail.right() - width()));
            if (p.y() + height() > avail.bottom())
                p.setY(qMax(avail.top(), globalAnchor.y() - height() - 32));
        }
        move(p);
    }
    show();
    raise();
}

void DictPopup::renderEntries(const QString& surface, const QString& base, const QString& reading,
                              const QList<DictEntry>& entries)
{
    QString html;
    if (!base.isEmpty() && base != surface) {
        html += QStringLiteral("<div style='color:gray;font-size:12px;margin-bottom:4px;'>%1 → %2</div>")
                    .arg(surface.toHtmlEscaped(), base.toHtmlEscaped());
    }
    if (entries.isEmpty()) {
        html += tr("<p style='color:gray;'>词典中未找到「%1」</p>")
                    .arg((base.isEmpty() ? surface : base).toHtmlEscaped());
        if (!reading.isEmpty())
            html += QStringLiteral("<p style='color:gray;'>读音：%1</p>").arg(reading.toHtmlEscaped());
        m_addGlossary->setVisible(false);
        m_view->setHtml(html);
        return;
    }

    // 取第一条释义作为"加入术语表"的默认译文
    if (!entries.first().senses.isEmpty() && !entries.first().senses.first().glosses.isEmpty())
        m_firstGloss = entries.first().senses.first().glosses.first();
    m_addGlossary->setVisible(!m_firstGloss.isEmpty());
    m_addGlossary->setText(tr("加入术语表"));
    m_addGlossary->setEnabled(true);

    for (int i = 0; i < entries.size(); ++i) {
        const DictEntry& e = entries[i];
        if (i > 0)
            html += QStringLiteral("<hr style='border:none;border-top:1px solid rgba(128,128,128,0.25);margin:8px 0;'/>");
        html += QStringLiteral("<div style='margin-bottom:4px;'><b style='font-size:15px;'>%1</b>").arg(e.expr.toHtmlEscaped());
        if (!e.reading.isEmpty() && e.reading != e.expr)
            html += QStringLiteral(" <span style='color:gray;font-size:13px;'>【%1】</span>").arg(e.reading.toHtmlEscaped());
        html += QStringLiteral("</div>");

        int num = 1;
        for (const DictSense& s : e.senses) {
            html += QStringLiteral("<div style='margin:2px 0 3px 0;'>");
            if (!s.pos.isEmpty()) {
                html += QStringLiteral(
                            "<span style='background:rgba(128,128,128,0.18);border-radius:3px;"
                            "padding:1px 5px;font-size:11px;margin-right:5px;'>%1</span>")
                            .arg(s.pos.toHtmlEscaped());
            }
            html += QStringLiteral("<span>%1. %2</span></div>")
                        .arg(num++)
                        .arg(s.glosses.join(QStringLiteral("；")).toHtmlEscaped());
        }
    }
    m_view->setHtml(html);
}

void DictPopup::installOnline()
{
    hide();
    DictInstallDialog dlg(parentWidget());
    dlg.startDownload();
    if (dlg.exec() == QDialog::Accepted) {
        emit dictionaryInstalled();
        lookup(m_lastQuery, m_lastBase, m_lastReading, QPoint());
    }
}

void DictPopup::importLocal()
{
    hide();
    const QString zip = QFileDialog::getOpenFileName(parentWidget(), tr("选择 Yomitan 词典压缩包"), QString(),
                                                     tr("Yomitan 词典 (*.zip)"));
    if (zip.isEmpty())
        return;
    DictInstallDialog dlg(parentWidget());
    dlg.startImport(zip);
    if (dlg.exec() == QDialog::Accepted) {
        emit dictionaryInstalled();
        lookup(m_lastQuery, m_lastBase, m_lastReading, QPoint());
    }
}

void DictPopup::addToGlossary()
{
    const QString term = m_lastBase.isEmpty() ? m_lastQuery : m_lastBase;
    if (term.isEmpty() || m_firstGloss.isEmpty())
        return;
    // 取第一个分号/括号前的简短译法
    QString zh = m_firstGloss.section(QChar(0xFF1B), 0, 0).section(QLatin1Char(';'), 0, 0).trimmed();
    QString existing = Settings::glossaryText();
    const auto parsed = Settings::parseGlossary(existing);
    const bool already = std::any_of(parsed.cbegin(), parsed.cend(), [&](const auto& kv) { return kv.first == term; });
    const QString line = term + QLatin1Char('=') + zh;
    if (!already) {
        if (!existing.isEmpty() && !existing.endsWith(QLatin1Char('\n')))
            existing += QLatin1Char('\n');
        existing += line;
        Settings::setGlossaryText(existing);
    }
    m_addGlossary->setText(tr("已加入 ✓"));
    m_addGlossary->setEnabled(false);
}

DictLookupBar::DictLookupBar(QWidget* parent)
    : QFrame(parent)
    , m_popup(new DictPopup(this))
{
    setFrameShape(QFrame::StyledPanel);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    auto* prefix = new QLabel(tr("查词："), this);
    prefix->setForegroundRole(QPalette::PlaceholderText);

    m_chipsHost = new QWidget(this);
    m_chipsLayout = new QHBoxLayout(m_chipsHost);
    m_chipsLayout->setContentsMargins(0, 0, 0, 0);
    m_chipsLayout->setSpacing(3);
    m_chipsLayout->addStretch();

    m_scroll = new QScrollArea(this);
    m_scroll->setWidget(m_chipsHost);
    m_scroll->setWidgetResizable(true);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_scroll->setFixedHeight(32);

    m_search = new QLineEdit(this);
    m_search->setPlaceholderText(tr("输入日语词…"));
    m_search->setMaximumWidth(150);
    m_search->setClearButtonEnabled(true);
    connect(m_search, &QLineEdit::returnPressed, this, [this] {
        const QString q = m_search->text().trimmed();
        if (!q.isEmpty())
            lookupWord(q, QString(), QString(), m_search);
    });

    auto* closeBtn = new QPushButton(QStringLiteral("×"), this);
    closeBtn->setFlat(true);
    closeBtn->setFixedSize(22, 22);
    closeBtn->setToolTip(tr("关闭查词栏"));
    connect(closeBtn, &QPushButton::clicked, this, [this] {
        hide();
        emit closed();
    });

    auto* lay = new QHBoxLayout(this);
    lay->setContentsMargins(8, 3, 6, 3);
    lay->setSpacing(6);
    lay->addWidget(prefix);
    lay->addWidget(m_scroll, 1);
    lay->addWidget(m_search);
    lay->addWidget(closeBtn);
}

void DictLookupBar::setSentence(const QString& ja)
{
    m_sentence = ja.trimmed();
    while (QLayoutItem* item = m_chipsLayout->takeAt(0)) {
        delete item->widget();
        delete item;
    }

    if (m_sentence.isEmpty()) {
        auto* hint = new QLabel(tr("点击下方字幕行，点击词语即可查本地词典"), m_chipsHost);
        hint->setForegroundRole(QPalette::PlaceholderText);
        m_chipsLayout->addWidget(hint);
        m_chipsLayout->addStretch();
        return;
    }

    if (!FuriganaTagger::instance().isLoaded() && Furigana::dictionaryReady()) {
        QString err;
        FuriganaTagger::instance().load(Furigana::dictionaryDir(), &err);
    }
    const QList<Morpheme> tokens = FuriganaTagger::instance().tokenize(m_sentence);
    if (tokens.isEmpty()) {
        // MeCab 字典尚未下载：提示下载，同时可在右侧输入框手动查词
        auto* hint = new QLabel(tr("尚未下载分词字典（请在设置中开启一次振假名），暂请在右侧输入框查词：%1").arg(m_sentence), m_chipsHost);
        hint->setTextInteractionFlags(Qt::TextSelectableByMouse);
        m_chipsLayout->addWidget(hint);
        m_chipsLayout->addStretch();
        return;
    }

    for (const Morpheme& m : tokens) {
        if (m.pos == QStringLiteral("記号")) {
            auto* sep = new QLabel(m.surface, m_chipsHost);
            sep->setForegroundRole(QPalette::PlaceholderText);
            m_chipsLayout->addWidget(sep);
            continue;
        }
        auto* btn = new QPushButton(m.surface, m_chipsHost);
        btn->setFlat(true);
        btn->setCursor(Qt::PointingHandCursor);
        const bool isAux = (m.pos == QStringLiteral("助詞") || m.pos == QStringLiteral("助動詞"));
        btn->setStyleSheet(isAux
            ? QStringLiteral("QPushButton { padding: 2px 4px; border-radius: 4px; color: palette(placeholder-text); }"
                             "QPushButton:hover { background: rgba(128, 128, 128, 0.22); color: palette(window-text); }")
            : QStringLiteral("QPushButton { padding: 2px 6px; border-radius: 4px; background: rgba(128, 128, 128, 0.14); }"
                             "QPushButton:hover { background: rgba(128, 128, 128, 0.28); }"));
        const QString tip = (m.base != m.surface)
                                ? tr("%1（原形：%2）· %3").arg(m.surface, m.base, m.pos)
                                : tr("%1 · %2").arg(m.surface, m.pos);
        btn->setToolTip(tip);
        connect(btn, &QPushButton::clicked, this, [this, m, btn] { lookupWord(m.surface, m.base, m.reading, btn); });
        m_chipsLayout->addWidget(btn);
    }
    m_chipsLayout->addStretch();
}

void DictLookupBar::focusSearch()
{
    m_search->setFocus();
    m_search->selectAll();
}

void DictLookupBar::lookupWord(const QString& surface, const QString& base, const QString& reading, QWidget* anchor)
{
    const QPoint p = anchor ? anchor->mapToGlobal(QPoint(0, anchor->height() + 4)) : QCursor::pos();
    m_popup->lookup(surface, base, reading, p);
}
