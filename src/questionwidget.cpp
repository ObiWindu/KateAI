/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "questionwidget.h"

#include "agenttext.h"
#include "chattheme.h"

#include <KLocalizedString>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLayout>
#include <QLineEdit>
#include <QPaintEvent>
#include <QPainter>
#include <QPalette>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QShowEvent>
#include <QStyle>
#include <QStyleOptionButton>
#include <QTextBrowser>
#include <QTextDocument>
#include <QTimer>
#include <QVBoxLayout>
#include <QtMath>

using namespace Qt::Literals::StringLiterals;

namespace KateAi
{

namespace
{

QString optionChipStyle()
{
    return QStringLiteral(
               "QPushButton { background-color: %1; color: %2; border: 1px solid %3;"
               " border-radius: 6px; padding: 4px 10px; font-size: 11px; text-align: left; }"
               "QPushButton:hover { background-color: %4; border-color: %5; }"
               "QPushButton:checked { background-color: %4; border: 2px solid %5; }")
        .arg(ChatTheme::panelBg(), ChatTheme::textPrimary(), ChatTheme::border(), ChatTheme::hoverBg(), ChatTheme::accent());
}

// QPushButton only paints a single line of text, so long option labels clip or
// push the card wider than the sidebar. This subclass preserves the standard
// QPushButton API (including text() and clicks) while supporting word-wrapped
// multi-line labels and height-for-width layout.
class WrappingOptionButton final : public QPushButton
{
public:
    explicit WrappingOptionButton(const QString &text, QWidget *parent = nullptr)
        : QPushButton(text, parent)
    {
        setCursor(Qt::PointingHandCursor);
        QSizePolicy policy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        policy.setHeightForWidth(true);
        setSizePolicy(policy);
    }

    bool hasHeightForWidth() const override
    {
        return true;
    }

    int heightForWidth(int width) const override
    {
        const int innerWidth = qMax(24, width - kPadH * 2);
        const QRect bounds = fontMetrics().boundingRect(
            QRect(0, 0, innerWidth, 10000),
            Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWordWrap,
            text());
        const int lineMin = fontMetrics().lineSpacing() + kPadV * 2;
        return qMax(lineMin, bounds.height() + kPadV * 2);
    }

    QSize sizeHint() const override
    {
        const QRect singleLine = fontMetrics().boundingRect(text());
        const int w = singleLine.width() + kPadH * 2 + 4;
        const int h = qMax(fontMetrics().lineSpacing() + kPadV * 2, singleLine.height() + kPadV * 2);
        return QSize(qMax(44, w), h);
    }

    QSize minimumSizeHint() const override
    {
        return QSize(44, fontMetrics().lineSpacing() + kPadV * 2);
    }

protected:
    void paintEvent(QPaintEvent *event) override
    {
        Q_UNUSED(event)
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);

        QStyleOptionButton opt;
        initStyleOption(&opt);
        opt.text.clear();
        opt.icon = QIcon();
        style()->drawControl(QStyle::CE_PushButtonBevel, &opt, &painter, this);

        const QRect textRect = rect().adjusted(kPadH, kPadV, -kPadH, -kPadV);
        painter.setFont(font());
        painter.setPen(isEnabled() ? QColor(ChatTheme::textPrimary()) : QColor(ChatTheme::textMuted()));
        painter.drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWordWrap, text());
    }

private:
    static constexpr int kPadH = 10;
    static constexpr int kPadV = 5;
};

// Responsive wrapping flow layout for answer chips. Short chips sit side by
// side on one row, wrap onto additional rows when the row fills up, and any
// chip wider than the available row is clamped to the row width so its label
// wraps onto multiple lines instead of overflowing.
class WrappingFlowLayout final : public QLayout
{
public:
    explicit WrappingFlowLayout(QWidget *parent = nullptr, int hSpacing = 6, int vSpacing = 6)
        : QLayout(parent)
        , m_hSpace(hSpacing)
        , m_vSpace(vSpacing)
    {
        setContentsMargins(0, 0, 0, 0);
    }

    ~WrappingFlowLayout() override
    {
        clearItems();
    }

    void clearWidgets()
    {
        while (!m_items.isEmpty()) {
            QLayoutItem *item = m_items.takeFirst();
            if (QWidget *w = item->widget()) {
                w->hide();
                w->setParent(nullptr);
                w->deleteLater();
            }
            delete item;
        }
        invalidate();
    }

    void addItem(QLayoutItem *item) override
    {
        m_items.append(item);
    }

    int count() const override
    {
        return m_items.size();
    }

    QLayoutItem *itemAt(int index) const override
    {
        return m_items.value(index, nullptr);
    }

    QLayoutItem *takeAt(int index) override
    {
        if (index >= 0 && index < m_items.size()) {
            return m_items.takeAt(index);
        }
        return nullptr;
    }

    Qt::Orientations expandingDirections() const override
    {
        return {};
    }

    bool hasHeightForWidth() const override
    {
        return true;
    }

    int heightForWidth(int width) const override
    {
        return doLayout(QRect(0, 0, width, 0), true);
    }

    void setGeometry(const QRect &rect) override
    {
        QLayout::setGeometry(rect);
        doLayout(rect, false);
    }

    QSize sizeHint() const override
    {
        int width = 260;
        if (const QWidget *p = parentWidget()) {
            if (p->width() > 40) {
                width = p->width();
            } else if (const QWidget *gp = p->parentWidget(); gp && gp->width() > 40) {
                width = qMax(120, gp->width() - 20);
            }
        }
        return QSize(width, heightForWidth(width));
    }

    QSize minimumSize() const override
    {
        QSize minSize(0, 0);
        for (const QLayoutItem *item : m_items) {
            minSize = minSize.expandedTo(item->minimumSize());
        }
        const QMargins margins = contentsMargins();
        minSize += QSize(margins.left() + margins.right(), margins.top() + margins.bottom());
        return minSize;
    }

private:
    void clearItems()
    {
        while (!m_items.isEmpty()) {
            delete m_items.takeFirst();
        }
    }

    int doLayout(const QRect &rect, bool testOnly) const
    {
        const QMargins margins = contentsMargins();
        const QRect effectiveRect = rect.adjusted(margins.left(), margins.top(), -margins.right(), -margins.bottom());
        const int maxWidth = qMax(60, effectiveRect.width());

        int x = effectiveRect.x();
        int y = effectiveRect.y();
        int lineHeight = 0;

        for (QLayoutItem *item : m_items) {
            const QWidget *w = item->widget();
            if (w && w->isHidden()) {
                continue;
            }
            const QSize hint = item->sizeHint();
            const int itemW = qMin(hint.width(), maxWidth);
            const int itemH = item->hasHeightForWidth() ? item->heightForWidth(itemW) : hint.height();

            if (x > effectiveRect.x() && x + itemW > effectiveRect.right() + 1) {
                x = effectiveRect.x();
                y += lineHeight + m_vSpace;
                lineHeight = 0;
            }

            if (!testOnly) {
                item->setGeometry(QRect(QPoint(x, y), QSize(itemW, itemH)));
            }

            x += itemW + m_hSpace;
            lineHeight = qMax(lineHeight, itemH);
        }

        return (y + lineHeight - rect.y()) + margins.bottom();
    }

    QList<QLayoutItem *> m_items;
    int m_hSpace = 6;
    int m_vSpace = 6;
};

} // namespace

QuestionWidget::QuestionWidget(const QString &questionCallId, QWidget *parent)
    : QWidget(parent)
    , m_questionCallId(questionCallId)
{
    setObjectName(u"questionWidget"_s);
    // A plain QWidget subclass ignores stylesheet background-color unless this
    // attribute is set; without it the card blends invisibly into the dock.
    setAttribute(Qt::WA_StyledBackground, true);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 6, 8, 6);
    root->setSpacing(6);

    auto *header = new QHBoxLayout;
    header->setSpacing(6);

    // Fixed badge so the card stays recognisable after the status dot becomes a check.
    m_badge = new QLabel(u"\u{2753}"_s, this);
    m_badge->setToolTip(i18n("Question from the agent"));
    header->addWidget(m_badge);

    m_icon = new QLabel(u"\u{25CF}"_s, this);
    m_icon->setStyleSheet(u"font-size: 11px;"_s);
    header->addWidget(m_icon);

    m_title = new QLabel(i18n("Question"), this);
    m_title->setTextFormat(Qt::PlainText);
    header->addWidget(m_title);

    m_status = new QLabel(this);
    m_status->setTextFormat(Qt::PlainText);
    header->addWidget(m_status);
    header->addStretch();

    root->addLayout(header);

    // The question itself, rendered as markdown so inline code or a short list
    // reads cleanly. Scrollbars stay off and the widget sizes vertically to fit
    // its document so the question never collapses out of view.
    m_question = new QTextBrowser(this);
    m_question->setOpenExternalLinks(false);
    connect(m_question, &QTextBrowser::anchorClicked, this, [](const QUrl &url) { openSafeExternalUrl(url); });
    m_question->setFrameShape(QFrame::NoFrame);
    m_question->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_question->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_question->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_question->document()->setDocumentMargin(2);
    m_question->setMinimumHeight(0);
    m_question->setVisible(false);
    root->addWidget(m_question);

    // Answer chips wrap across rows and wrap long labels across lines so they
    // never clip or stretch the sidebar.
    m_optionsRow = new QWidget(this);
    QSizePolicy optionsPolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    optionsPolicy.setHeightForWidth(true);
    m_optionsRow->setSizePolicy(optionsPolicy);
    new WrappingFlowLayout(m_optionsRow, 6, 6);
    m_optionsRow->setVisible(false);
    root->addWidget(m_optionsRow);

    // Free-form answer. Enter submits, like the composer, so answering never
    // needs the mouse.
    m_freeform = new QLineEdit(this);
    m_freeform->setPlaceholderText(i18n("Type your answer…"));
    m_freeform->setClearButtonEnabled(true);
    root->addWidget(m_freeform);

    m_submit = new QPushButton(i18n("Answer"), this);
    m_submit->setCursor(Qt::PointingHandCursor);
    m_submit->setFixedHeight(24);
    root->addWidget(m_submit, 0, Qt::AlignRight);
    connect(m_submit, &QPushButton::clicked, this, [this] {
        if (m_answered) {
            return;
        }
        if (!m_answerable) return;
        if (m_multiSelect) {
            const QString answer = QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(m_selected)).toJson(QJsonDocument::Compact));
            const QString display = m_selected.isEmpty() ? i18n("None selected") : m_selected.join(u", "_s);
            markAnswered(display);
            Q_EMIT answered(m_questionCallId, answer);
            return;
        }
        const QString answer = m_preserveText ? m_freeform->text() : m_freeform->text().trimmed();
        if (!m_preserveText && answer.isEmpty()) return;
        markAnswered(answer);
        Q_EMIT answered(m_questionCallId, answer);
    });
    connect(m_freeform, &QLineEdit::returnPressed, m_submit, &QPushButton::click);

    applyStyle();
}

QuestionWidget::~QuestionWidget() = default;

void QuestionWidget::setQuestion(const QString &questionText, const QStringList &options, bool allowFreeform,
                                 bool answerable, bool allowSkip, bool secret, bool multiSelect, bool preserveText)
{
    m_answered = false;
    m_multiSelect = multiSelect;
    m_preserveText = preserveText;
    m_selected.clear();
    m_secret = secret;
    m_freeform->setEchoMode(secret ? QLineEdit::Password : QLineEdit::Normal);
    m_answerable = answerable;
    m_text = questionText;
    m_question->setVisible(true);

    auto *optionsLayout = static_cast<WrappingFlowLayout *>(m_optionsRow->layout());
    optionsLayout->clearWidgets();
    if (answerable) {
        for (const QString &option : options) {
            auto *chip = new WrappingOptionButton(option, m_optionsRow);
            chip->setStyleSheet(optionChipStyle());
            chip->setCheckable(multiSelect);
            connect(chip, &QPushButton::clicked, this, [this, chip, option] {
                if (!m_answerable) return;
                if (m_multiSelect) {
                    if (chip->isChecked()) m_selected.append(option);
                    else m_selected.removeAll(option);
                    return;
                }
                markAnswered(option);
                Q_EMIT answered(m_questionCallId, option);
            });
            optionsLayout->addWidget(chip);
            // When setQuestion() refreshes a card whose options row is already
            // visible, new child widgets start hidden unless shown explicitly.
            chip->show();
        }
    }
    m_optionsRow->setVisible(answerable && !options.isEmpty());

    // allow_freeform == false means the user must pick one of the offered
    // answers, so there is nothing to type and nothing to send.
    m_freeform->setVisible(answerable && allowFreeform && !multiSelect);
    m_submit->setVisible(answerable && (allowFreeform || multiSelect));
    if (allowSkip && !m_skip) {
        m_skip = new QPushButton(i18n("Skip"), this);
        m_skip->setObjectName(u"questionSkip"_s);
        static_cast<QVBoxLayout *>(layout())->addWidget(m_skip, 0, Qt::AlignRight);
        connect(m_skip, &QPushButton::clicked, this, [this] {
            if (!m_answerable) return;
            markAnswered(i18n("Skipped"));
            Q_EMIT skipped(m_questionCallId);
        });
    }
    if (m_skip) m_skip->setVisible(answerable && allowSkip);
    m_status->setText(answerable ? i18n("waiting for your answer") : QString());

    applyStyle();
    reflowNow();
}

void QuestionWidget::markAnswered(const QString &answer)
{
    if (m_answered) {
        return;
    }
    m_answered = true;
    m_answerable = false;
    m_status->setText(answer.isEmpty() ? QString() : m_secret ? i18n("answered") : i18n("answered: %1", answer.left(80)));
    static_cast<WrappingFlowLayout *>(m_optionsRow->layout())->clearWidgets();
    m_optionsRow->setVisible(false);
    m_freeform->clear();
    m_freeform->setVisible(false);
    m_submit->setVisible(false);
    if (m_skip) m_skip->setVisible(false);
    applyStyle();
    reflowNow();
}

void QuestionWidget::renderBody()
{
    if (!m_question) {
        return;
    }
    // The document carries its own colour CSS. The widget stylesheet alone is
    // not enough: a QTextBrowser paints its viewport with its palette, and a
    // palette inherited from a different editor theme can leave the text the
    // same colour as the surface. The body therefore bakes textPrimary into
    // the document and keeps the viewport transparent over the card.
    m_question->document()->setDefaultFont(m_question->font());
    m_question->document()->setDocumentMargin(2);
    setMarkdownContent(m_question, closeMarkdown(m_text), ChatTheme::messageCss());
    QPalette palette = m_question->palette();
    palette.setColor(QPalette::Base, Qt::transparent);
    palette.setColor(QPalette::Text, QColor(ChatTheme::textPrimary()));
    palette.setColor(QPalette::WindowText, QColor(ChatTheme::textPrimary()));
    m_question->setPalette(palette);
    m_question->viewport()->setAutoFillBackground(false);
}

void QuestionWidget::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    // The card has its real width only after the layout ran. Re-measure then
    // instead of locking in the height of a document laid out at construction
    // width.
    if (!m_reflowScheduled) {
        m_reflowScheduled = true;
        QTimer::singleShot(0, this, [weak = QPointer<QuestionWidget>(this)] {
            if (!weak) {
                return;
            }
            weak->m_reflowScheduled = false;
            weak->reflowNow();
        });
    }
}

void QuestionWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    reflowNow();
    if (!m_reflowScheduled) {
        m_reflowScheduled = true;
        QTimer::singleShot(0, this, [weak = QPointer<QuestionWidget>(this)] {
            if (!weak) {
                return;
            }
            weak->m_reflowScheduled = false;
            weak->reflowNow();
        });
    }
}

void QuestionWidget::applyStyle()
{
    const QString border = m_answered ? ChatTheme::success() : ChatTheme::accent();
    m_icon->setText(m_answered ? u"\u{2713}"_s : u"\u{25CF}"_s);
    m_icon->setStyleSheet(QStringLiteral("font-size: 11px; color: %1;").arg(border));

    QString sheet = ChatTheme::agentTaskCard(u"questionWidget"_s);
    sheet += QStringLiteral("QWidget#questionWidget { border-color: %1; }"
                            "QWidget#questionWidget QLabel { background: transparent; }")
                 .arg(border);
    setStyleSheet(sheet);

    m_badge->setStyleSheet(QStringLiteral("font-size: 13px; color: %1;").arg(ChatTheme::accent()));
    m_title->setStyleSheet(QStringLiteral("QLabel { color: %1; font-size: 11px; font-weight: 600; }")
                               .arg(ChatTheme::textPrimary()));
    m_status->setStyleSheet(QStringLiteral("color: %1; font-size: 10px;").arg(ChatTheme::textMuted()));
    m_question->setStyleSheet(
        QStringLiteral("QTextBrowser { background: transparent; border: none; color: %1; font-size: 12px; padding: 0; }")
            .arg(ChatTheme::textPrimary()));
    m_freeform->setStyleSheet(
        QStringLiteral("QLineEdit { background-color: %1; color: %2; border: 1px solid %3;"
                       " border-radius: 6px; padding: 4px 8px; font-size: 12px; }")
            .arg(ChatTheme::inputBg(), ChatTheme::textPrimary(), ChatTheme::border()));
    m_submit->setStyleSheet(
        QStringLiteral(
            "QPushButton { background-color: %1; color: %5; border: none;"
            " border-radius: 5px; padding: 2px 14px; font-size: 11px; font-weight: 600; }"
            "QPushButton:hover { background-color: %2; }"
            "QPushButton:disabled { background-color: %3; color: %4; }")
            .arg(ChatTheme::accent(), ChatTheme::accentHover(), ChatTheme::hoverBg(), ChatTheme::textMuted(),
                 ChatTheme::textOn(ChatTheme::accent())));
    // Answer chips are created per question; re-style the ones on screen.
    for (auto *chip : m_optionsRow->findChildren<QPushButton *>()) {
        chip->setStyleSheet(optionChipStyle());
        chip->update();
    }
    renderBody();
    reflowNow();
}

void QuestionWidget::reflowNow()
{
    if (!m_question || m_question->isHidden()) {
        return;
    }
    int viewportWidth = m_question->viewport()->width();
    bool usedFallback = false;
    if (viewportWidth <= 1) {
        // The card may still be inside a hidden intent dock before show() runs.
        // Measure against an estimated width so the question immediately claims
        // readable height instead of collapsing to 0px, then re-measure once
        // the real viewport geometry settles.
        usedFallback = true;
        int cardWidth = width();
        if (cardWidth <= 20 && parentWidget()) {
            cardWidth = parentWidget()->width();
        }
        if (cardWidth <= 20) {
            cardWidth = 320;
        }
        const QMargins margins = layout() ? layout()->contentsMargins() : QMargins(8, 6, 8, 6);
        viewportWidth = qMax(120, cardWidth - margins.left() - margins.right() - 4);
    }
    m_question->setMinimumHeight(0);
    m_question->setMaximumHeight(QWIDGETSIZE_MAX);
    m_question->document()->setTextWidth(viewportWidth);
    const int docHeight = qCeil(m_question->document()->size().height());
    const int minLineHeight = m_question->fontMetrics().lineSpacing() + 8;
    m_question->setFixedHeight(qMax(minLineHeight, docHeight + 6));
    if (m_optionsRow && !m_optionsRow->isHidden()) {
        if (QLayout *optLayout = m_optionsRow->layout()) {
            optLayout->invalidate();
        }
        m_optionsRow->updateGeometry();
    }
    updateGeometry();
    if (usedFallback && !m_reflowScheduled) {
        m_reflowScheduled = true;
        QTimer::singleShot(0, this, [weak = QPointer<QuestionWidget>(this)] {
            if (!weak) {
                return;
            }
            weak->m_reflowScheduled = false;
            weak->reflowNow();
        });
    }
}

} // namespace KateAi
