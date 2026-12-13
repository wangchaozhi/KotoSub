#pragma once

#include "subtitlewriter.h"
#include "translator.h"

#include <QString>

// 翻译服务预设（都是 OpenAI 兼容接口）
struct TranslateProvider {
    QString id;        // deepseek / openai / gemini / local / dict / ollama / custom
    QString label;
    QString baseUrl;
    QString model;
    bool needsKey;
    int parallel = 4;          // 默认同时请求数
    QString reasoningEffort;   // 默认推理强度（空 = 不发送，用模型自己的默认值）
};

// 用户设置：普通选项存 QSettings；API key 存本地配置文件 AppDataLocation/keys.json（仅当前用户可读）
namespace Settings {

const QList<TranslateProvider>& providers();
TranslateProvider provider(const QString& id); // 找不到时返回 DeepSeek

QString providerId();
void setProviderId(const QString& id);
QString baseUrl();   // 当前服务的接口地址（用户改过就用改过的）
QString baseUrl(const QString& id);
void setBaseUrl(const QString& url);
void setBaseUrl(const QString& id, const QString& url);
QString modelName();
QString modelName(const QString& id);
void setModelName(const QString& model);
void setModelName(const QString& id, const QString& model);
int parallel();                    // 当前服务的同时请求数（1～16）
int parallel(const QString& id);
void setParallel(int n);
void setParallel(const QString& id, int n);
QString reasoningEffort();         // 当前服务的推理强度：空 / minimal / low / none
QString reasoningEffort(const QString& id);
void setReasoningEffort(const QString& effort);
void setReasoningEffort(const QString& id, const QString& effort);

QString asrModel();
void setAsrModel(const QString& id);
bool vadEnabled(); // 开启 Silero VAD（默认开）：过滤静音与 BGM，减少幻觉与复读
void setVadEnabled(bool on);

SubtitleWriter::Format outputFormat();
void setOutputFormat(SubtitleWriter::Format format);
SubtitleWriter::Layout layout();
void setLayout(SubtitleWriter::Layout layout);

// 字幕外观：位置（顶部 / 底部）和字号倍数
SubtitleWriter::Appearance appearance();
void setAppearance(const SubtitleWriter::Appearance& a);

// 日文显示振假名（预览和字幕表）
bool furigana();
void setFurigana(bool on);

// 翻译风格
bool subtitleStyle();   // 句末不加标点、逗号换空格、译文尽量短（默认开）
void setSubtitleStyle(bool on);
bool translateLyrics(); // 英文歌词、口号也翻译（默认保留原文）
void setTranslateLyrics(bool on);
bool reviewEnabled();   // 翻译后全片校对：统一专有名词、纠正识别错误（默认开）
void setReviewEnabled(bool on);
bool translateAfterAsr(); // 等日文全部识别完成后再一次性翻译（更省 token、术语更一致）
void setTranslateAfterAsr(bool on);

// 每行 "日文=中文"
QString glossaryText();
void setGlossaryText(const QString& text);
QList<QPair<QString, QString>> parseGlossary(const QString& text);

bool closeToTray();
void setCloseToTray(bool on);
bool autoStart();
bool setAutoStart(bool on, QString* error = nullptr);

// 本地密钥文件读写（AppDataLocation/keys.json）。环境变量 KOTOSUB_API_KEY / JIMAKU_API_KEY 优先，方便命令行和测试
QString keysFilePath();
QString apiKey(const QString& providerId);
bool setApiKey(const QString& providerId, const QString& key, QString* error);
bool hasApiKey(const QString& providerId);

// 汇总成翻译配置
TranslatorConfig translatorConfig();

} // namespace Settings
