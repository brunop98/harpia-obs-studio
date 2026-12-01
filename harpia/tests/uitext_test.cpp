// The app-wide text scale.
//
// Three things can go wrong and none of them are visible in a screenshot of one
// widget: the scale silently does nothing (setting a point size on a
// pixel-sized font, or vice versa), it compounds on a second call until the UI
// is unreadable, or the role sizes stop being ordered so a caption ends up
// larger than the heading it sits under.
#include "ui/UiText.hpp"

#include <QAction>
#include <QApplication>
#include <QFont>
#include <QFontInfo>
#include <QHelpEvent>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QToolTip>

#include <algorithm>
#include <cmath>
#include <cstdio>

using namespace harpia;

static int failures = 0;
static void ok(bool c, const char *w)
{
	std::printf("  %s %s\n", c ? "PASS" : "FAIL", w);
	if (!c)
		++failures;
}

// Compare fonts by the size the platform actually resolved them to: one may be
// specified in points and the other in pixels, and the raw fields would not
// line up even when the rendered text does.
static int px(const QFont &f)
{
	return QFontInfo(f).pixelSize();
}

int main(int argc, char **argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	QApplication app(argc, argv);

	const QFont before = app.font();
	const int beforePx = px(before);
	const int tipBefore = px(QToolTip::font());
	std::printf("\n-- it actually shrinks something --\n");
	std::printf("     platform base: %dpx\n", beforePx);
	ok(beforePx > 0, "the platform gave us a resolvable font");

	applyTextScale(app);
	const int afterPx = px(app.font());
	const int tipPx = px(QToolTip::font());
	std::printf("     after scaling: %dpx, tooltips %dpx (was %dpx)\n", afterPx, tipPx, tipBefore);

	// The whole point. A scale that sets the field the font is not using leaves
	// the size untouched, and everything downstream still "passes".
	ok(afterPx < beforePx, "the base font is smaller than the platform default");
	const QFont tip = QToolTip::font();
	if (before.pointSizeF() > 0.0)
		ok(qFuzzyCompare(tip.pointSizeF(), std::max(6.5, before.pointSizeF() * 0.96)),
		   "tooltip point size uses 96% of the platform font");
	else
		ok(tip.pixelSize() == std::max(9, int(std::lround(before.pixelSize() * 0.96))),
		   "tooltip pixel size uses 96% of the platform font");

	// A QFont carries either a point size or a pixel size; the untouched one
	// reads -1. Scaling must not have swapped which is in use.
	ok((before.pointSizeF() > 0) == (app.font().pointSizeF() > 0),
	   "it stayed in the same unit the platform chose");

	std::printf("\n-- calling it twice does not shrink twice --\n");
	applyTextScale(app);
	std::printf("     after a second call: %dpx\n", px(app.font()));
	ok(px(app.font()) == afterPx, "the second call is a no-op, not another notch down");

	std::printf("\n-- the roles stay in order --\n");
	std::printf("     caption %d  base %d  readout %d  heading %d  timecode %d\n", uiCaptionPx(),
		    uiTextPx(1.0), uiReadoutPx(), uiHeadingPx(), uiTimecodePx());
	ok(uiCaptionPx() < uiTextPx(1.0), "a caption is below body text");
	ok(uiTextPx(1.0) <= uiReadoutPx(), "a readout is at least body text");
	ok(uiReadoutPx() < uiHeadingPx(), "a heading is above a readout");
	ok(uiHeadingPx() < uiTimecodePx(), "and the timecode is the largest thing on screen");

	std::printf("\n-- nothing shrinks into illegibility --\n");
	// Asked for something absurd, the floor holds: a stylesheet with a 1px font
	// renders as an unreadable smear rather than failing loudly.
	std::printf("     uiTextPx(0.01) = %d\n", uiTextPx(0.01));
	ok(uiTextPx(0.01) >= 9, "a tiny scale clamps to a legible floor");

	std::printf("\n-- widgets built after the call inherit it --\n");
	{
		QLabel l(QStringLiteral("x"));
		ok(px(l.font()) == afterPx, "a plain label picks up the scaled base font");
	}

	std::printf("\n-- long tooltips wrap when displayed --\n");
	installToolTipWrapping(app);
	const auto hover = [](QWidget *widget, const QPoint &pos) {
		QHelpEvent help(QEvent::ToolTip, pos, widget->mapToGlobal(pos));
		QApplication::sendEvent(widget, &help);
		return QToolTip::text();
	};
	QLabel label;
	const auto showTip = [&](const QString &text) {
		label.setToolTip(text);
		return hover(&label, QPoint(2, 2));
	};
	const QString shortTip = QStringLiteral("Scroll to zoom");
	ok(showTip(shortTip) == shortTip, "a short tooltip stays on one line");
	const QString richTip = QStringLiteral("<b>Help</b> for the current selection. ").repeated(8);
	ok(showTip(richTip) == richTip, "formatted tooltips keep their markup");
	const QString header = QStringLiteral("Controls\n\n");
	const QString help = QStringLiteral("Drag a clip to move it along the timeline. ").repeated(8);
	const QString shown = showTip(header + help);
	ok(shown.startsWith(header), "an existing paragraph break is preserved");
	QString body = shown.mid(header.size());
	ok(body.contains(QLatin1Char('\n')), "long plain text gains line breaks");
	ok(body.remove(QLatin1Char('\n')) == help, "every character is kept when wrapping");
	ok(label.toolTip() == header + help, "the stored tooltip text is preserved");

	QMenu menu;
	menu.setToolTipsVisible(true);
	QAction *action = menu.addAction(QStringLiteral("Timeline controls"));
	const QString menuTip = QStringLiteral("Menu action\n\n") + help;
	action->setToolTip(menuTip);
	const QString menuShown = hover(&menu, menu.actionGeometry(action).center());
	ok(menuShown != menuTip && menuShown == wrappedToolTip(menuTip, &menu), "a menu action's tooltip wraps");
	QAction *withoutTip = menu.addAction(QStringLiteral("Menu label ").repeated(12));
	const QString withoutTipShown = hover(&menu, menu.actionGeometry(withoutTip).center());
	ok(withoutTipShown.isEmpty() || withoutTipShown == menuShown, "a menu label without a tooltip stays a label");

	QListWidget list;
	auto *item = new QListWidgetItem(QStringLiteral("Clip"), &list);
	const QString itemTip = QStringLiteral("List item\n\n") + help;
	item->setToolTip(itemTip);
	list.doItemsLayout();
	const QString itemShown = hover(list.viewport(), list.visualItemRect(item).center());
	ok(itemShown != itemTip && itemShown == wrappedToolTip(itemTip, list.viewport()), "a list item's tooltip wraps");
	QToolTip::hideText();

	std::printf("\n%s\n", failures ? "FAILURES" : "ALL PASSED (0 failures)");
	return failures ? 1 : 0;
}
