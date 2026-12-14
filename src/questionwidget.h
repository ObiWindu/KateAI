/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include <QWidget>

class QLabel;
class QLineEdit;
class QPushButton;
class QResizeEvent;
class QShowEvent;
class QTextBrowser;

namespace KateAi
{

/**
 * The card the `question` tool puts in front of the user.
 *
 * A question is the one tool whose result is the user's own words, so the card
 * is a prompt rather than a log entry: the question, the likely answers as
 * one-tap chips, and a line to type anything else in. Until it is answered the
 * agent turn is stopped, which is why ChatWidget keeps the card in the intent
 * dock above the input instead of letting it scroll away into the transcript.
 * Once answered it becomes a record and is retired into the transcript like any
 * other finished card.
 */
class QuestionWidget : public QWidget
{
    Q_OBJECT

public:
    explicit QuestionWidget(const QString &questionCallId, QWidget *parent = nullptr);
    ~QuestionWidget() override;

    QString questionCallId() const
    {
        return m_questionCallId;
    }

    bool isAnswered() const
    {
        return m_answered;
    }

    // Fills the card. An empty option list, or allowFreeform == false, decides
    // whether the user must pick a chip or may type instead.
    void setQuestion(const QString &questionText, const QStringList &options, bool allowFreeform,
                     bool answerable = true, bool allowSkip = false, bool secret = false, bool multiSelect = false,
                     bool preserveText = false);
    // Turns the card into a record of the answer, with nothing left to press.
    void markAnswered(const QString &answer);

    void reflowNow();
    // Re-applies every theme-derived stylesheet, so a theme change repaints a
    // card that is waiting in the intent dock.
    void applyStyle();

Q_SIGNALS:
    void answered(const QString &questionCallId, const QString &answer);
    void skipped(const QString &questionCallId);

protected:
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;

private:
    void renderBody();

    QString m_questionCallId;
    QString m_text;
    bool m_answered = false;
    bool m_answerable = false;
    bool m_secret = false;
    bool m_multiSelect = false;
    bool m_preserveText = false;
    QStringList m_selected;
    bool m_reflowScheduled = false;

    QLabel *m_badge = nullptr;
    QLabel *m_icon = nullptr;
    QLabel *m_title = nullptr;
    QLabel *m_status = nullptr;
    QTextBrowser *m_question = nullptr;
    QWidget *m_optionsRow = nullptr;
    QLineEdit *m_freeform = nullptr;
    QPushButton *m_submit = nullptr;
    QPushButton *m_skip = nullptr;
};

} // namespace KateAi
