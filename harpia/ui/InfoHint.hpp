#pragma once

// The small ⓘ that replaced the explanatory paragraphs.
//
// Every panel used to open with a few grey lines saying what it was for.
// Read once, they were in the way ever after, and they pushed the controls
// down. The text is still there, word for word -- as the tooltip of a small
// info mark, shown on hover -- and the screen holds only the controls.
//
// Status lines (what just happened, what is selected) are not explanations
// and stay visible; this is for text that never changes.

#include "UiText.hpp"

#include <QLabel>
#include <QString>
#include <QToolButton>
#include <QToolTip>

namespace harpia {

inline QLabel *infoHint(const QString &text, QWidget *parent = nullptr)
{
	auto *l = new QLabel(QStringLiteral("ⓘ"), parent); // ⓘ
	l->setToolTip(text);
	l->setToolTipDuration(-1);
	l->setCursor(Qt::WhatsThisCursor);
	l->setStyleSheet(QStringLiteral("color:#8a9099; font-size:13px; padding:0 2px;"));
	l->setFixedWidth(18);
	l->setAlignment(Qt::AlignCenter);
	return l;
}

inline QToolButton *questionHelp(const QString &accessibleName, const QString &text, QWidget *parent)
{
	auto *help = new QToolButton(parent);
	help->setText(QStringLiteral("?"));
	help->setAccessibleName(accessibleName);
	help->setToolTip(text);
	help->setCursor(Qt::PointingHandCursor);
	help->setFocusPolicy(Qt::TabFocus);
	help->setFixedSize(16, 16);
	help->setStyleSheet(QStringLiteral(
		"QToolButton{color:#b4b9c1;background:transparent;border:1px solid #747b86;"
		"border-radius:8px;padding:0;}"
		"QToolButton:hover,QToolButton:focus{color:#fff;border-color:#b4b9c1;}"));
	QObject::connect(help, &QToolButton::clicked, help, [help]() {
		QToolTip::showText(help->mapToGlobal(help->rect().bottomLeft()), wrappedToolTip(help->toolTip(), help),
				   help, help->rect());
	});
	return help;
}

} // namespace harpia
