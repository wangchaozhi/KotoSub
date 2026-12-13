#include "settingsdialog.h"

#include "core/dictionary.h"
#include "core/localllm.h"
#include "core/modelmanager.h"
#include "core/settings.h"
#include "dictpopup.h"
#include "modeldownloaddialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QMetaObject>
#include <QPointer>
#include <QThread>
#include <QFileDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QStandardPaths>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

namespace {

// 发送一条极简请求验证接口地址、模型名和 API key 是否可用
void testProviderEndpoint(QObject* ctx, const QString& baseUrl, const QString& model, const QString& key,
                          std::function<void(bool ok, const QString& error)> done)
{
    QString url = baseUrl.trimmed();
    while (url.endsWith(QLatin1Char('/')))
        url.chop(1);
    if (url.isEmpty() || model.trimmed().isEmpty()) {
        done(false, QObject::tr("请先填写接口地址和模型名"));
        return;
    }
    auto* nam = new QNetworkAccessManager(ctx);
    QNetworkRequest req{QUrl(url + QStringLiteral("/chat/completions"))};
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    if (!key.isEmpty())
        req.setRawHeader("Authorization", "Bearer " + key.toUtf8());
    req.setTransferTimeout(15000);
    const QJsonObject body{
        {QStringLiteral("model"), model.trimmed()},
        {QStringLiteral("messages"), QJsonArray{QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                                                            {QStringLiteral("content"), QStringLiteral("ok")}}}},
        {QStringLiteral("max_tokens"), 5},
        {QStringLiteral("stream"), false},
    };
    QNetworkReply* reply = nam->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    QObject::connect(reply, &QNetworkReply::finished, ctx, [nam, reply, done = std::move(done)] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        const auto netErr = reply->error();
        const QString errStr = reply->errorString();
        reply->deleteLater();
        nam->deleteLater();
        if (netErr == QNetworkReply::NoError && status >= 200 && status < 300) {
            done(true, {});
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(data);
        const QJsonObject obj = doc.isArray() ? doc.array().at(0).toObject() : doc.object();
        QString detail = obj.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString();
        if (detail.isEmpty())
            detail = QString::fromUtf8(data.left(240)).trimmed();
        done(false, status > 0 ? QStringLiteral("HTTP %1 %2").arg(status).arg(detail) : errStr);
    });
}

} // namespace

ApiKeyDialog::ApiKeyDialog(const QString& providerId, QWidget* parent)
    : QDialog(parent)
    , m_providerId(providerId)
{
    const TranslateProvider p = Settings::provider(providerId);
    setWindowTitle(tr("配置 %1").arg(p.label));
    setMinimumWidth(460);

    const QString curUrl = Settings::baseUrl(providerId);
    const QString curModel = Settings::modelName(providerId);

    m_baseUrl = new QLineEdit(curUrl, this);
    m_baseUrl->setPlaceholderText(p.baseUrl.isEmpty() ? QStringLiteral("https://…/v1") : p.baseUrl);
    m_model = new QLineEdit(curModel, this);
    m_key = new QLineEdit(this);
    m_key->setEchoMode(QLineEdit::Password);
    m_key->setPlaceholderText(tr("粘贴 %1 的 API key").arg(p.label));
    m_key->setFocus();

    m_status = new QLabel(tr("验证通过后将自动保存到本地 keys.json"), this);
    m_status->setWordWrap(true);
    m_status->setForegroundRole(QPalette::PlaceholderText);

    auto* form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->addRow(tr("接口地址"), m_baseUrl);
    form->addRow(tr("模型"), m_model);
    form->addRow(tr("API key"), m_key);
    form->addRow(QString(), m_status);

    auto* cancelBtn = new QPushButton(tr("取消"), this);
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
    m_verifyBtn = new QPushButton(tr("验证并保存"), this);
    m_verifyBtn->setDefault(true);
    connect(m_verifyBtn, &QPushButton::clicked, this, &ApiKeyDialog::verifyAndSave);

    auto* btns = new QHBoxLayout;
    btns->addStretch();
    btns->addWidget(cancelBtn);
    btns->addWidget(m_verifyBtn);

    auto* lay = new QVBoxLayout(this);
    lay->addLayout(form);
    lay->addSpacing(6);
    lay->addLayout(btns);
}

void ApiKeyDialog::verifyAndSave()
{
    const QString key = m_key->text().trimmed();
    if (key.isEmpty()) {
        m_status->setStyleSheet(QStringLiteral("color: #dc2626;"));
        m_status->setText(tr("请先输入 API key"));
        return;
    }
    m_verifyBtn->setEnabled(false);
    m_status->setStyleSheet(QString());
    m_status->setText(tr("正在连接服务验证 key…"));

    testProviderEndpoint(this, m_baseUrl->text(), m_model->text(), key, [this, key](bool ok, const QString& err) {
        m_verifyBtn->setEnabled(true);
        if (!ok) {
            m_status->setStyleSheet(QStringLiteral("color: #dc2626;"));
            m_status->setText(tr("验证失败：%1").arg(err));
            return;
        }
        Settings::setBaseUrl(m_providerId, m_baseUrl->text());
        Settings::setModelName(m_providerId, m_model->text());
        QString saveErr;
        if (!Settings::setApiKey(m_providerId, key, &saveErr)) {
            m_status->setStyleSheet(QStringLiteral("color: #dc2626;"));
            m_status->setText(saveErr);
            return;
        }
        accept();
    });
}

SettingsDialog::SettingsDialog(QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(tr("设置"));

    // 翻译
    m_provider = new QComboBox(this);
    for (const TranslateProvider& p : Settings::providers())
        m_provider->addItem(p.label, p.id);
    m_baseUrl = new QLineEdit(this);
    m_model = new QLineEdit(this);
    m_parallel = new QSpinBox(this);
    m_parallel->setRange(1, 16);
    m_parallel->setToolTip(tr("同时发出的翻译请求数。免费额度的服务经常提示请求太频繁时调小，付费服务可以调大加快速度"));
    m_reasoning = new QComboBox(this);
    m_reasoning->addItem(tr("模型默认"), QString());
    m_reasoning->addItem(tr("低（推荐：更快，翻译字幕足够）"), QStringLiteral("low"));
    m_reasoning->addItem(tr("最低（minimal）"), QStringLiteral("minimal"));
    m_reasoning->addItem(tr("关闭（none，仅部分模型支持）"), QStringLiteral("none"));
    m_reasoning->setToolTip(tr("会思考的模型（Gemini、o 系列等）先推理再回答，翻译字幕用不着太多推理。"
                               "服务不支持这个参数时自动忽略"));
    m_key = new QLineEdit(this);
    m_key->setEchoMode(QLineEdit::Password);
    m_clearKey = new QPushButton(tr("删除"), this);
    connect(m_clearKey, &QPushButton::clicked, this, [this] {
        QString error;
        if (!Settings::setApiKey(m_loadedProvider, QString(), &error))
            QMessageBox::warning(this, tr("删除失败"), error);
        loadProvider(m_loadedProvider);
    });
    auto* verifyKey = new QPushButton(tr("验证"), this);
    verifyKey->setToolTip(tr("测试当前接口地址、模型和 API key 是否可用"));
    connect(verifyKey, &QPushButton::clicked, this, [this, verifyKey] {
        const QString key = m_key->text().trimmed().isEmpty() ? Settings::apiKey(m_loadedProvider) : m_key->text().trimmed();
        if (key.isEmpty() && Settings::provider(m_loadedProvider).needsKey) {
            m_keyStatus->setText(tr("请先填写 API key 再验证"));
            return;
        }
        verifyKey->setEnabled(false);
        m_keyStatus->setText(tr("正在验证…"));
        testProviderEndpoint(this, m_baseUrl->text(), m_model->text(), key, [this, verifyKey](bool ok, const QString& err) {
            verifyKey->setEnabled(true);
            m_keyStatus->setText(ok ? tr("✓ 接口与 key 验证通过") : tr("✕ 验证失败：%1").arg(err));
        });
    });
    m_keyRow = new QWidget(this);
    auto* keyRow = new QHBoxLayout(m_keyRow);
    keyRow->setContentsMargins(0, 0, 0, 0);
    keyRow->addWidget(m_key, 1);
    keyRow->addWidget(verifyKey);
    keyRow->addWidget(m_clearKey);
    // 输入框出于安全总是空的，单独一行明确告诉用户 key 是否已经存好
    m_keyStatus = new QLabel(this);

    m_localLlmModel = new QComboBox(this);
    for (const LocalLlmModel& m : LocalLlm::models())
        m_localLlmModel->addItem(m.label, m.id);
    m_localLlmStatus = new QLabel(this);
    m_localLlmDownload = new QPushButton(tr("下载"), this);
    connect(m_localLlmDownload, &QPushButton::clicked, this, [this] {
        LocalLlmDownloadDialog(m_localLlmModel->currentData().toString(), this).exec();
        refreshLocalLlmStatus();
    });
    connect(m_localLlmModel, &QComboBox::currentIndexChanged, this, &SettingsDialog::refreshLocalLlmStatus);
    m_localLlmRow = new QWidget(this);
    auto* llmStatusRow = new QHBoxLayout(m_localLlmRow);
    llmStatusRow->setContentsMargins(0, 0, 0, 0);
    llmStatusRow->addWidget(m_localLlmStatus, 1);
    llmStatusRow->addWidget(m_localLlmDownload);

    m_dictModeHint = new QLabel(tr("使用本地日中词典逐词直译（毫秒级、完全离线，仅作草稿参考，不进行全片校对）"), this);
    m_dictModeHint->setWordWrap(true);
    m_dictModeHint->setForegroundRole(QPalette::PlaceholderText);
    m_glossary = new QPlainTextEdit(Settings::glossaryText(), this);
    m_glossary->setPlaceholderText(tr("每行一条：日文=中文\n例如：ジュリン=JURIN"));
    m_glossary->setFixedHeight(80);

    m_style = new QCheckBox(tr("字幕风格：句末不加标点，逗号换成空格，译文尽量短"), this);
    m_style->setChecked(Settings::subtitleStyle());
    m_lyrics = new QCheckBox(tr("英文歌词、口号也翻译成中文（默认保留原文）"), this);
    m_lyrics->setChecked(Settings::translateLyrics());
    m_review = new QCheckBox(tr("翻译后全片校对：统一人名等专有名词、纠正识别错误（多 1～2 次请求）"), this);
    m_review->setChecked(Settings::reviewEnabled());
    m_translateAfterAsr = new QCheckBox(tr("识别完成后再统一翻译（更省 API Token，全片术语更一致）"), this);
    m_translateAfterAsr->setToolTip(tr("先等日文全部识别完，集中满批并发翻译，提高云端前缀缓存命中率并提前统一全片术语"));
    m_translateAfterAsr->setChecked(Settings::translateAfterAsr());

    auto* translateBox = new QGroupBox(tr("翻译"), this);
    m_translateForm = new QFormLayout(translateBox);
    auto* tf = m_translateForm;
    tf->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow); // macOS 默认输入框不拉伸，接口地址显示不全
    tf->addRow(tr("服务"), m_provider);
    tf->addRow(tr("接口地址"), m_baseUrl);
    tf->addRow(tr("模型"), m_model);
    tf->addRow(tr("本地模型"), m_localLlmModel);
    tf->addRow(QString(), m_localLlmRow);
    tf->addRow(QString(), m_dictModeHint);
    tf->addRow(tr("同时请求数"), m_parallel);
    tf->addRow(tr("推理强度"), m_reasoning);
    tf->addRow(tr("API key"), m_keyRow);
    tf->addRow(QString(), m_keyStatus);
    tf->addRow(tr("术语表"), m_glossary);
    tf->addRow(QString(), m_style);
    tf->addRow(QString(), m_lyrics);
    tf->addRow(QString(), m_review);
    tf->addRow(QString(), m_translateAfterAsr);

    // 识别
    m_asrModel = new QComboBox(this);
    for (const ModelInfo& m : ModelManager::models()) {
        m_asrModel->addItem(m.label, m.id);
        m_asrModel->setItemData(m_asrModel->count() - 1, m.description, Qt::ToolTipRole);
    }
    m_asrModel->setCurrentIndex(m_asrModel->findData(Settings::asrModel()));
    m_asrDesc = new QLabel(this);
    m_asrDesc->setWordWrap(true);
    m_asrDesc->setForegroundRole(QPalette::PlaceholderText);
    m_asrStatus = new QLabel(this);
    m_download = new QPushButton(tr("下载"), this);
    connect(m_download, &QPushButton::clicked, this, [this] {
        ModelDownloadDialog(m_asrModel->currentData().toString(), this).exec();
        refreshModelStatus();
    });
    connect(m_asrModel, &QComboBox::currentIndexChanged, this, &SettingsDialog::refreshModelStatus);
    connect(m_asrModel, &QComboBox::activated, this, [this](int index) {
        const QString id = m_asrModel->itemData(index).toString();
        if (!id.isEmpty() && !ModelManager::isDownloaded(id)) {
            ModelDownloadDialog(id, this).exec();
            refreshModelStatus();
        }
    });
    auto* statusRow = new QHBoxLayout;
    statusRow->addWidget(m_asrStatus, 1);
    statusRow->addWidget(m_download);
    m_vad = new QCheckBox(tr("开启语音活动检测（Silero VAD，过滤静音与 BGM，减少复读幻觉）"), this);
    m_vad->setChecked(Settings::vadEnabled());
    auto* asrBox = new QGroupBox(tr("识别"), this);
    auto* af = new QFormLayout(asrBox);
    af->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    af->addRow(tr("模型"), m_asrModel);
    af->addRow(QString(), m_asrDesc);
    af->addRow(QString(), statusRow);
    af->addRow(QString(), m_vad);

    // 输出
    m_format = new QComboBox(this);
    m_format->addItem(tr("SRT（通用）"), int(SubtitleWriter::Format::Srt));
    m_format->addItem(tr("ASS（带样式）"), int(SubtitleWriter::Format::Ass));
    m_format->setCurrentIndex(m_format->findData(int(Settings::outputFormat())));
    m_layout = new QComboBox(this);
    m_layout->addItem(tr("中日双语（中文在上）"), int(SubtitleWriter::Layout::Bilingual));
    m_layout->addItem(tr("仅中文"), int(SubtitleWriter::Layout::ChineseOnly));
    m_layout->addItem(tr("仅日文"), int(SubtitleWriter::Layout::JapaneseOnly));
    m_layout->setCurrentIndex(m_layout->findData(int(Settings::layout())));
    const SubtitleWriter::Appearance look = Settings::appearance();
    m_position = new QComboBox(this);
    m_position->addItem(tr("底部"), false);
    m_position->addItem(tr("顶部（视频自带字幕在底部时）"), true);
    m_position->setCurrentIndex(look.top ? 1 : 0);
    m_size = new QComboBox(this);
    m_size->addItem(tr("小"), 0.8);
    m_size->addItem(tr("中"), 1.0);
    m_size->addItem(tr("大"), 1.25);
    m_size->addItem(tr("特大"), 1.5);
    int sizeIndex = 1;
    for (int i = 0; i < m_size->count(); ++i) {
        if (qAbs(m_size->itemData(i).toDouble() - look.scale) < 0.01)
            sizeIndex = i;
    }
    m_size->setCurrentIndex(sizeIndex);
    auto* outBox = new QGroupBox(tr("输出"), this);
    auto* of = new QFormLayout(outBox);
    of->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    of->addRow(tr("格式"), m_format);
    of->addRow(tr("内容"), m_layout);
    of->addRow(tr("字幕位置"), m_position);
    of->addRow(tr("字幕大小"), m_size);
    m_furigana = new QCheckBox(tr("日文显示振假名（预览和字幕表；首次使用下载约 13 MB 字典）"), this);
    m_furigana->setChecked(Settings::furigana());
    of->addRow(QString(), m_furigana);

    m_dictStatus = new QLabel(this);
    m_dictDownload = new QPushButton(tr("下载"), this);
    auto* dictImport = new QPushButton(tr("导入…"), this);
    dictImport->setToolTip(tr("导入本地 Yomitan 格式 .zip 词典包"));
    connect(m_dictDownload, &QPushButton::clicked, this, [this] {
        DictInstallDialog dlg(this);
        dlg.startDownload();
        dlg.exec();
        refreshDictStatus();
    });
    connect(dictImport, &QPushButton::clicked, this, [this] {
        const QString zip = QFileDialog::getOpenFileName(this, tr("选择 Yomitan 词典压缩包"), QString(),
                                                         tr("Yomitan 词典 (*.zip)"));
        if (zip.isEmpty())
            return;
        DictInstallDialog dlg(this);
        dlg.startImport(zip);
        dlg.exec();
        refreshDictStatus();
    });
    auto* dictRow = new QHBoxLayout;
    dictRow->addWidget(m_dictStatus, 1);
    dictRow->addWidget(m_dictDownload);
    dictRow->addWidget(dictImport);
    of->addRow(tr("本地词典"), dictRow);
    refreshDictStatus();

    // 缓存：MKV 等格式的预览副本（和视频一样大）、翻译结果
    m_cacheLabel = new QLabel(this);
    auto* clearCache = new QPushButton(tr("清理"), this);
    connect(clearCache, &QPushButton::clicked, this, [this] {
        const QString root = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
        QDir(root + QStringLiteral("/preview")).removeRecursively();
        QDir(root + QStringLiteral("/translate")).removeRecursively();
        refreshCache();
    });
    auto* cacheRow = new QHBoxLayout;
    cacheRow->addWidget(m_cacheLabel, 1);
    cacheRow->addWidget(clearCache);
    of->addRow(tr("缓存"), cacheRow);
    refreshCache();

    // 通用：开机自启、系统托盘、版本与检查更新
    m_autoStart = new QCheckBox(tr("开机自动启动（静默驻留系统托盘）"), this);
    m_autoStart->setChecked(Settings::autoStart());
    m_closeToTray = new QCheckBox(tr("关闭窗口时最小化到系统托盘（后台任务继续运行）"), this);
    m_closeToTray->setChecked(Settings::closeToTray());
    auto* verLabel = new QLabel(tr("当前版本 v%1").arg(QStringLiteral(APP_VERSION)), this);
    verLabel->setForegroundRole(QPalette::PlaceholderText);
    auto* checkUpd = new QPushButton(tr("检查更新…"), this);
    connect(checkUpd, &QPushButton::clicked, this, &SettingsDialog::checkUpdateRequested);
    auto* verRow = new QHBoxLayout;
    verRow->addWidget(verLabel, 1);
    verRow->addWidget(checkUpd);
    auto* genBox = new QGroupBox(tr("通用"), this);
    auto* gf = new QFormLayout(genBox);
    gf->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    gf->addRow(QString(), m_autoStart);
    gf->addRow(QString(), m_closeToTray);
    gf->addRow(tr("更新"), verRow);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &SettingsDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &SettingsDialog::reject);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(translateBox);
    layout->addWidget(asrBox);
    layout->addWidget(outBox);
    layout->addWidget(genBox);
    layout->addWidget(buttons);
    setMinimumWidth(520);

    connect(m_provider, &QComboBox::currentIndexChanged, this,
            [this] { loadProvider(m_provider->currentData().toString()); });
    m_provider->setCurrentIndex(m_provider->findData(Settings::providerId()));
    loadProvider(Settings::providerId());
    refreshModelStatus();
}

void SettingsDialog::loadProvider(const QString& id)
{
    const TranslateProvider p = Settings::provider(id);
    const bool isLocal = (id == QLatin1String("local"));
    const bool isDict = (id == QLatin1String("dict"));
    const bool isRemote = !isLocal && !isDict;

    m_baseUrl->setText(Settings::baseUrl(id));
    m_baseUrl->setPlaceholderText(p.baseUrl.isEmpty() ? QStringLiteral("https://…/v1") : p.baseUrl);
    const QString curModel = Settings::modelName(id);
    m_model->setText(curModel);
    if (isLocal) {
        const int idx = m_localLlmModel->findData(curModel);
        m_localLlmModel->setCurrentIndex(idx >= 0 ? idx : 0);
    }
    m_parallel->setValue(Settings::parallel(id));
    m_reasoning->setCurrentIndex(qMax(0, m_reasoning->findData(Settings::reasoningEffort(id))));

    m_translateForm->setRowVisible(m_baseUrl, isRemote);
    m_translateForm->setRowVisible(m_model, isRemote);
    m_translateForm->setRowVisible(m_localLlmModel, isLocal);
    m_translateForm->setRowVisible(m_localLlmRow, isLocal);
    m_translateForm->setRowVisible(m_dictModeHint, isDict);
    m_translateForm->setRowVisible(m_parallel, !isDict);
    m_translateForm->setRowVisible(m_reasoning, isRemote);
    m_translateForm->setRowVisible(m_keyRow, isRemote);
    m_translateForm->setRowVisible(m_keyStatus, isRemote);
    if (isLocal)
        refreshLocalLlmStatus();

    const QString savedKey = Settings::apiKey(id);
    const bool hasKey = !savedKey.isEmpty();
    m_key->setEnabled(p.needsKey || id == QLatin1String("custom"));
    m_key->setText(m_key->isEnabled() && hasKey ? savedKey : QString());
    m_key->setPlaceholderText(!m_key->isEnabled() ? tr("本地服务不需要 key")
                                                   : tr("粘贴 API key，保存在本地 keys.json"));
    m_clearKey->setEnabled(hasKey);
    if (!m_key->isEnabled())
        m_keyStatus->clear();
    else if (hasKey) { // 只露出末尾 4 位，方便核对是哪一个 key
        m_keyStatus->setText(tr("✓ 已保存在本地配置（…%1）").arg(savedKey.right(4)));
        m_keyStatus->setToolTip(Settings::keysFilePath());
    } else
        m_keyStatus->setText(tr("还没有保存 key，翻译前需要填写"));
    m_loadedProvider = id;
}

void SettingsDialog::refreshCache()
{
    m_cacheLabel->setText(tr("正在计算缓存大小…"));
    const QString root = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    QPointer<SettingsDialog> guard(this);
    auto* worker = QThread::create([guard, root] {
        auto sizeOf = [](const QString& dir) {
            qint64 total = 0;
            QDirIterator it(dir, QDir::Files, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                it.next();
                total += it.fileInfo().size();
            }
            return total;
        };
        const qint64 previewBytes = sizeOf(root + QStringLiteral("/preview"));
        const qint64 translateBytes = sizeOf(root + QStringLiteral("/translate"));
        QMetaObject::invokeMethod(
            guard,
            [guard, previewBytes, translateBytes] {
                if (!guard)
                    return;
                const QLocale loc;
                guard->m_cacheLabel->setText(tr("预览副本 %1 · 翻译 %2")
                                                 .arg(loc.formattedDataSize(previewBytes), loc.formattedDataSize(translateBytes)));
            },
            Qt::QueuedConnection);
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void SettingsDialog::refreshLocalLlmStatus()
{
    const QString id = m_localLlmModel->currentData().toString();
    const bool downloaded = LocalLlm::isDownloaded(id);
    const bool hasServer = !LocalLlm::findServerExecutable().isEmpty();
    QString text = downloaded
                       ? tr("已下载")
                       : tr("未下载（约 %1）").arg(QLocale().formattedDataSize(LocalLlm::find(id).approxSize));
    if (!hasServer)
        text += tr(" · 未检测到 llama-server（macOS 运行 brew install llama.cpp）");
    m_localLlmStatus->setText(text);
    m_localLlmDownload->setVisible(!downloaded);
}

void SettingsDialog::refreshDictStatus()
{
    if (!Dictionary::instance().isOpen() && Dictionary::isInstalled())
        Dictionary::instance().open(Dictionary::defaultPath());
    if (Dictionary::instance().isOpen()) {
        m_dictStatus->setText(tr("已安装（%1 条）").arg(QLocale().toString(Dictionary::instance().entryCount())));
        m_dictDownload->setText(tr("重新下载"));
    } else {
        m_dictStatus->setText(tr("未安装（Jitendex 日中辞典，约 35 MB）"));
        m_dictDownload->setText(tr("下载"));
    }
}

void SettingsDialog::refreshModelStatus()
{
    const QString id = m_asrModel->currentData().toString();
    const ModelInfo info = ModelManager::find(id);
    const bool ok = ModelManager::isDownloaded(id);
    m_asrDesc->setText(info.description);
    m_asrStatus->setText(ok ? tr("已下载") : tr("未下载（约 %1）").arg(QLocale().formattedDataSize(info.approxSize)));
    m_download->setVisible(!ok);
}

void SettingsDialog::accept()
{
    const QString id = m_provider->currentData().toString();
    Settings::setProviderId(id);
    Settings::setBaseUrl(m_baseUrl->text());
    Settings::setModelName(id == QLatin1String("local") ? m_localLlmModel->currentData().toString() : m_model->text());
    Settings::setParallel(m_parallel->value());
    Settings::setReasoningEffort(m_reasoning->currentData().toString());
    const QString enteredKey = m_key->text().trimmed();
    if (!enteredKey.isEmpty() && enteredKey != Settings::apiKey(id)) {
        QString error;
        if (!Settings::setApiKey(id, enteredKey, &error)) {
            QMessageBox::warning(this, tr("保存 key 失败"), error);
            return;
        }
    }
    Settings::setGlossaryText(m_glossary->toPlainText());
    Settings::setSubtitleStyle(m_style->isChecked());
    Settings::setTranslateLyrics(m_lyrics->isChecked());
    Settings::setReviewEnabled(m_review->isChecked());
    Settings::setTranslateAfterAsr(m_translateAfterAsr->isChecked());
    Settings::setAsrModel(m_asrModel->currentData().toString());
    Settings::setVadEnabled(m_vad->isChecked());
    Settings::setOutputFormat(SubtitleWriter::Format(m_format->currentData().toInt()));
    Settings::setLayout(SubtitleWriter::Layout(m_layout->currentData().toInt()));
    Settings::setAppearance({m_position->currentData().toBool(), m_size->currentData().toDouble()});
    Settings::setFurigana(m_furigana->isChecked());
    Settings::setCloseToTray(m_closeToTray->isChecked());
    if (m_autoStart->isChecked() != Settings::autoStart()) {
        QString err;
        if (!Settings::setAutoStart(m_autoStart->isChecked(), &err))
            QMessageBox::warning(this, tr("开机自启设置失败"), err);
    }
    QDialog::accept();
}
