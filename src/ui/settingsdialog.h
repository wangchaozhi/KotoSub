#pragma once

#include <QDialog>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;

// 首页切换未配置 key 的云端服务时弹出：填写并实测验证通过后再保存
class ApiKeyDialog : public QDialog {
    Q_OBJECT
public:
    explicit ApiKeyDialog(const QString& providerId, QWidget* parent = nullptr);

private:
    void verifyAndSave();

    QString m_providerId;
    QLineEdit* m_baseUrl;
    QLineEdit* m_model;
    QLineEdit* m_key;
    QLabel* m_status;
    QPushButton* m_verifyBtn;
};

// 所有"不常改"的选项都在这里，主界面保持只有拖放和结果
class SettingsDialog : public QDialog {
    Q_OBJECT
public:
    explicit SettingsDialog(QWidget* parent = nullptr);

    void accept() override;

signals:
    void checkUpdateRequested();

private:
    void loadProvider(const QString& id);
    void refreshModelStatus();
    void refreshLocalLlmStatus();
    void refreshDictStatus();
    void refreshCache();

    QComboBox* m_provider;
    QLineEdit* m_baseUrl;
    QSpinBox* m_parallel;
    QComboBox* m_reasoning;
    QLineEdit* m_model;
    QComboBox* m_localLlmModel;
    QLabel* m_localLlmStatus;
    QPushButton* m_localLlmDownload;
    QWidget* m_localLlmRow;
    QLabel* m_dictModeHint;
    QLineEdit* m_key;
    QPushButton* m_clearKey;
    QWidget* m_keyRow;
    QLabel* m_keyStatus;
    class QFormLayout* m_translateForm;
    QComboBox* m_asrModel;
    QLabel* m_asrDesc;
    QLabel* m_asrStatus;
    QPushButton* m_download;
    QCheckBox* m_vad;
    QComboBox* m_format;
    QComboBox* m_layout;
    QLabel* m_cacheLabel;
    QLabel* m_dictStatus;
    QPushButton* m_dictDownload;
    QComboBox* m_position;
    QComboBox* m_size;
    QCheckBox* m_furigana;
    QPlainTextEdit* m_glossary;
    QCheckBox* m_style;
    QCheckBox* m_lyrics;
    QCheckBox* m_review;
    QCheckBox* m_translateAfterAsr;
    QCheckBox* m_autoStart;
    QCheckBox* m_closeToTray;
    QString m_loadedProvider;
};
