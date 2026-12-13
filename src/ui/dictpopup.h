#pragma once

#include "core/dictionary.h"
#include "core/furigana.h"

#include <QDialog>
#include <QFrame>
#include <QWidget>

class QHBoxLayout;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QScrollArea;
class QTextBrowser;

// 下载或导入本地日中词典的进度对话框
class DictInstallDialog : public QDialog {
    Q_OBJECT
public:
    explicit DictInstallDialog(QWidget* parent = nullptr);
    void startDownload();
    void startImport(const QString& zipPath);
    void reject() override;

    static bool ensureInstalled(QWidget* parent);

private:
    DictionaryInstaller* m_installer;
    QLabel* m_status;
    QProgressBar* m_bar;
    QPushButton* m_cancel;
};

// 点词查词典弹窗：显示词头、读音、词原型、词性和中文释义
class DictPopup : public QFrame {
    Q_OBJECT
public:
    explicit DictPopup(QWidget* parent = nullptr);

    void lookup(const QString& surface, const QString& base = QString(), const QString& reading = QString(),
                const QPoint& globalAnchor = QPoint());

signals:
    void dictionaryInstalled();

private:
    void renderEntries(const QString& surface, const QString& base, const QString& reading,
                       const QList<DictEntry>& entries);
    void installOnline();
    void importLocal();
    void addToGlossary();

    QLineEdit* m_search;
    QTextBrowser* m_view;
    QWidget* m_installBar;
    QPushButton* m_addGlossary;
    QString m_lastQuery;
    QString m_lastBase;
    QString m_lastReading;
    QString m_firstGloss;
};

// 字幕表上方的查词条：把当前选中行的日文按 MeCab 分词拆成可点击的词块，点击即弹 DictPopup
class DictLookupBar : public QFrame {
    Q_OBJECT
public:
    explicit DictLookupBar(QWidget* parent = nullptr);

    void setSentence(const QString& ja);
    void focusSearch();

signals:
    void closed();

private:
    void lookupWord(const QString& surface, const QString& base, const QString& reading, QWidget* anchor);

    QScrollArea* m_scroll;
    QWidget* m_chipsHost;
    QHBoxLayout* m_chipsLayout;
    QLineEdit* m_search;
    DictPopup* m_popup;
    QString m_sentence;
};
